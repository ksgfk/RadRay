#include <radray/gpu_impl/backend/swap_chain_vulkan.h>

#include <algorithm>
#include <limits>
#include <mutex>
#include <typeinfo>
#include <utility>
#include <radray/scope_guard.h>
#include <radray/gpu_impl/backend/vulkan_helper.h>
#include <volk.h>
#include "../swap_chain.h"
#include "vulkan_wsi.h"

namespace radray::gpu::vulkan {

SwapChainResultCode GetPresentStatus(VkResult result) noexcept {
    switch (result) {
        case VK_SUCCESS: return SwapChainResultCode::Ok;
        case VK_SUBOPTIMAL_KHR: return SwapChainResultCode::Suboptimal;
        case VK_TIMEOUT:
        case VK_NOT_READY: return SwapChainResultCode::NotReady;
        case VK_ERROR_OUT_OF_DATE_KHR: return SwapChainResultCode::OutOfDate;
        case VK_ERROR_SURFACE_LOST_KHR: return SwapChainResultCode::SurfaceLost;
        case VK_ERROR_DEVICE_LOST: return SwapChainResultCode::DeviceLost;
        case VK_ERROR_EXTENSION_NOT_PRESENT:
        case VK_ERROR_FEATURE_NOT_PRESENT:
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return SwapChainResultCode::Unsupported;
        default: return SwapChainResultCode::Error;
    }
}

uint64_t GetFiniteTimeoutNs(uint64_t ms) noexcept {
    return std::min(ms, (std::numeric_limits<uint64_t>::max() - 1) / uint64_t{1000000}) * uint64_t{1000000};
}

namespace {

VkColorSpaceKHR ColorSpace(SwapChainFormat format) noexcept {
    switch (format) {
        case SwapChainFormat::BT709_G10_16BIT: return VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
        case SwapChainFormat::BT2020_G2084_10BIT: return VK_COLOR_SPACE_HDR10_ST2084_EXT;
        default: return VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    }
}

VkPresentGravityFlagBitsEXT Gravity(SwapChainGravity gravity) noexcept {
    switch (gravity) {
        case SwapChainGravity::Min: return VK_PRESENT_GRAVITY_MIN_BIT_EXT;
        case SwapChainGravity::Max: return VK_PRESENT_GRAVITY_MAX_BIT_EXT;
        default: return VK_PRESENT_GRAVITY_CENTERED_BIT_EXT;
    }
}

VkPresentModeKHR SelectMode(const SwapChainDescriptor& desc, std::span<const VkPresentModeKHR> modes) noexcept {
    if (!desc.Vsync && desc.Vulkan && desc.Vulkan->AllowTearing &&
        std::ranges::find(modes, VK_PRESENT_MODE_IMMEDIATE_KHR) != modes.end()) return VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (!desc.Vsync && std::ranges::find(modes, VK_PRESENT_MODE_MAILBOX_KHR) != modes.end())
        return VK_PRESENT_MODE_MAILBOX_KHR;
    return VK_PRESENT_MODE_FIFO_KHR;
}

VkResult MakeSurface(DeviceVulkan& device, const NativeSurfaceHandle& handle, shared_ptr<SurfaceVulkan>& surface) noexcept {
    VkSurfaceKHR native{};
    const auto result = CreateVulkanSurface(device.Instance->Instance, device.Instance->Exts, handle, device.GetAllocationCallbacks(), &native);
    if (result == VK_SUCCESS) surface = make_shared<SurfaceVulkan>(&device, native);
    return result;
}

VkResult QueueSupportsSurface(DeviceVulkan& device, QueueVulkan& queue, VkSurfaceKHR surface) noexcept {
    VkBool32 supported{};
    const auto result = vkGetPhysicalDeviceSurfaceSupportKHR(device.PhysicalDevice, queue.Family.Family, surface, &supported);
    return result == VK_SUCCESS && !supported ? VK_ERROR_FEATURE_NOT_PRESENT : result;
}

VkResult ResolveImageUsage(VkPhysicalDevice device, TextureFormat format, VkExtent2D extent,
                           VkImageUsageFlags supported, VkImageUsageFlags& usage) noexcept {
    constexpr VkImageUsageFlags src = VK_IMAGE_USAGE_TRANSFER_SRC_BIT, dst = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const auto texels = uint64_t{extent.width} * extent.height;
    const auto bytesPerTexel = GetTextureFormatBlockInfo(format).BytesPerBlock;
    for (const auto copies : {src | dst, src, dst, 0u}) {
        if ((supported & copies) != copies) continue;
        const auto candidate = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | copies;
        VkImageFormatProperties limits{};
        const auto vr = vkGetPhysicalDeviceImageFormatProperties(device, MapType(format), VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, candidate, 0, &limits);
        if (vr == VK_ERROR_FORMAT_NOT_SUPPORTED) continue;
        if (vr != VK_SUCCESS) return vr;
        if (extent.width > limits.maxExtent.width || extent.height > limits.maxExtent.height ||
            !(limits.sampleCounts & VK_SAMPLE_COUNT_1_BIT) || texels > limits.maxResourceSize / bytesPerTexel) continue;
        usage = candidate;
        return VK_SUCCESS;
    }
    return VK_ERROR_FORMAT_NOT_SUPPORTED;
}

}  // namespace

std::optional<TextureFormat> SelectSwapChainFormat(SwapChainFormat format, std::span<const VkSurfaceFormatKHR> supported) noexcept {
    const auto color = ColorSpace(format);
    const auto available = [&](TextureFormat candidate) {
        return std::ranges::any_of(supported, [&](const auto& entry) {
            return entry.colorSpace == color && (entry.format == MapType(candidate) || entry.format == VK_FORMAT_UNDEFINED);
        });
    };
    if (format == SwapChainFormat::BT709_G22_8BIT && available(TextureFormat::BGRA8_UNORM)) return TextureFormat::BGRA8_UNORM;
    if (format == SwapChainFormat::BT709_G22_8BIT_SRGB && available(TextureFormat::BGRA8_UNORM_SRGB)) return TextureFormat::BGRA8_UNORM_SRGB;
    const auto candidate = gpu::detail::GetSwapChainTextureFormat(format);
    return available(candidate) ? std::optional{candidate} : std::nullopt;
}

void PresentationFeaturesVulkan::Enable(VkPhysicalDevice physical, std::span<VkExtensionProperties> available, std::span<const string> instanceExtensions,
                                        unordered_set<string>& extensions, VkPhysicalDeviceFeatures2& enabled) noexcept {
    VkPhysicalDeviceFeatures2 query{};
    query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    const auto instanceHas = [&](const char* extension) {
        return std::ranges::find(instanceExtensions, extension) != instanceExtensions.end();
    };
    const bool caps2 = instanceHas(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    const bool khrMaintenance = caps2 && instanceHas(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME) &&
                                IsValidateExtensions(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, available);
    const bool extMaintenance = caps2 && instanceHas(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME) &&
                                IsValidateExtensions(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, available);
    if (khrMaintenance || extMaintenance) AddToHeadVulkanStruct(query, Maintenance);
    if (IsValidateExtensions(VK_KHR_PRESENT_ID_EXTENSION_NAME, available)) {
        AddToHeadVulkanStruct(query, Id);
        if (IsValidateExtensions(VK_KHR_PRESENT_WAIT_EXTENSION_NAME, available)) AddToHeadVulkanStruct(query, Wait);
    }
    if (caps2 && IsValidateExtensions(VK_KHR_PRESENT_ID_2_EXTENSION_NAME, available)) {
        AddToHeadVulkanStruct(query, Id2);
        if (IsValidateExtensions(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME, available)) AddToHeadVulkanStruct(query, Wait2);
    }
    vkGetPhysicalDeviceFeatures2(physical, &query);
    if (Maintenance.swapchainMaintenance1) {
        extensions.emplace(khrMaintenance ? VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME : VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
        AddToHeadVulkanStruct(enabled, Maintenance);
    }
    if (Id.presentId) {
        extensions.emplace(VK_KHR_PRESENT_ID_EXTENSION_NAME);
        AddToHeadVulkanStruct(enabled, Id);
        if (Wait.presentWait) {
            extensions.emplace(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
            AddToHeadVulkanStruct(enabled, Wait);
        }
    }
    if (Id2.presentId2) {
        extensions.emplace(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
        AddToHeadVulkanStruct(enabled, Id2);
        if (Wait2.presentWait2) {
            extensions.emplace(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
            AddToHeadVulkanStruct(enabled, Wait2);
        }
    }
    const auto lowLatency = std::ranges::find_if(available, [](const auto& ext) {
        return std::string_view{ext.extensionName} == VK_NV_LOW_LATENCY_2_EXTENSION_NAME;
    });
    if (caps2 && lowLatency != available.end() && (Id.presentId || (Id2.presentId2 && lowLatency->specVersion >= 3)))
        extensions.emplace(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
    if (IsValidateExtensions(VK_EXT_HDR_METADATA_EXTENSION_NAME, available)) extensions.emplace(VK_EXT_HDR_METADATA_EXTENSION_NAME);
}

std::optional<uint32_t> FindPresentFamilyVulkan(const InstanceVulkan& instance, uint32_t physicalIndex, const NativeSurfaceHandle& handle,
                                                std::optional<QueueType> type, std::optional<uint32_t> requiredFamily) noexcept {
    if (!handle.IsValid() || (type && *type >= QueueType::MAX_COUNT)) return std::nullopt;
    const auto& native = static_cast<const InstanceVulkanImpl&>(instance);
    const auto physical = native.GetPhysicalDeviceHandle(physicalIndex);
    vector<VkExtensionProperties> extensions;
    if (!physical || EnumerateVectorFromVkFunc(extensions, vkEnumerateDeviceExtensionProperties, physical, nullptr) != VK_SUCCESS ||
        !IsValidateExtensions(VK_KHR_SWAPCHAIN_EXTENSION_NAME, extensions)) return std::nullopt;
    VkSurfaceKHR surface{};
    if (CreateVulkanSurface(native.Instance, native.Exts, handle, native.GetAllocationCallbacks(), &surface) != VK_SUCCESS) return std::nullopt;
    auto cleanup = MakeScopeGuard([&] { vkDestroySurfaceKHR(native.Instance, surface, native.GetAllocationCallbacks()); });
    vector<VkQueueFamilyProperties> families;
    EnumerateVectorFromVkFunc(families, vkGetPhysicalDeviceQueueFamilyProperties, physical);
    const auto required = type ? MapType(*type) : VkQueueFlags{};
    for (uint32_t i = 0; i < families.size(); ++i) {
        auto flags = families[i].queueFlags;
        if (flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) flags |= VK_QUEUE_TRANSFER_BIT;
        if ((requiredFamily && *requiredFamily != i) || !families[i].queueCount || (flags & required) != required) continue;
        VkBool32 supported{};
        if (vkGetPhysicalDeviceSurfaceSupportKHR(physical, i, surface, &supported) == VK_SUCCESS && supported) return i;
    }
    return std::nullopt;
}

Nullable<VulkanBinarySemaphoreVulkan*> VulkanBinarySemaphoreVulkan::From(VulkanBinarySemaphore& semaphore) noexcept {
    return typeid(semaphore) == typeid(VulkanBinarySemaphoreVulkan) ? static_cast<VulkanBinarySemaphoreVulkan*>(&semaphore) : nullptr;
}

VulkanBinarySemaphoreVulkan::VulkanBinarySemaphoreVulkan(unique_ptr<LegacySemaphoreVulkan> native) noexcept : Native(std::move(native)) {}
bool VulkanBinarySemaphoreVulkan::IsValid() const noexcept { return Native && Native->IsValid(); }
void VulkanBinarySemaphoreVulkan::Destroy() noexcept { Native.reset(); }
void VulkanBinarySemaphoreVulkan::SetDebugName(std::string_view name) noexcept { Native->Device->SetObjectName(name, Native->Semaphore); }

SwapChainExtensionVulkan::SwapChainExtensionVulkan(DeviceVulkan* device) noexcept : _device(device) {}
SwapChainSurfaceSupport SwapChainExtensionVulkan::QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& handle) const noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
    auto* nativeQueue = dynamic_cast<QueueVulkan*>(queue);
    if (!nativeQueue || !nativeQueue->IsValid() || nativeQueue->Device != _device || !handle.IsValid()) return {.Status = SwapChainResultCode::InvalidArgument};
    shared_ptr<SurfaceVulkan> surface;
    auto vr = MakeSurface(*_device, handle, surface);
    if (vr == VK_SUCCESS) vr = QueueSupportsSurface(*_device, *nativeQueue, surface->Surface);
    _device->MarkDeviceLost(vr, "QuerySurfaceSupport");
    return {.Status = GetPresentStatus(vr), .NativeStatusCode = vr, .CanPresent = vr == VK_SUCCESS};
}

SwapChainCreateResult SwapChainExtensionVulkan::CreateSwapChain(const SwapChainDescriptor& desc) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
    if (desc.D3D12 || !gpu::detail::IsSwapChainDescriptorValid(desc)) return {.Status = SwapChainResultCode::InvalidArgument};
    auto* queue = dynamic_cast<QueueVulkan*>(desc.PresentQueue);
    if (!queue || !queue->IsValid() || queue->Device != _device) return {.Status = SwapChainResultCode::InvalidArgument};
    shared_ptr<SurfaceVulkan> surface;
    VkResult vr = VK_SUCCESS;
    if (desc.Vulkan && desc.Vulkan->OldSwapChain) {
        auto* old = dynamic_cast<SwapChainVulkan*>(desc.Vulkan->OldSwapChain.Get());
        if (!old || !old->IsValid() || old->_retired || old->Device != _device || old->Desc.Surface != desc.Surface)
            return {.Status = SwapChainResultCode::InvalidArgument};
        surface = old->_surface;
    } else {
        vr = MakeSurface(*_device, desc.Surface, surface);
    }
    if (vr == VK_SUCCESS) vr = QueueSupportsSurface(*_device, *queue, surface->Surface);
    if (vr == VK_SUCCESS) {
        auto result = make_unique<SwapChainVulkan>(_device, std::move(surface), desc);
        vr = result->Initialize();
        if (vr == VK_SUCCESS) return {.Status = SwapChainResultCode::Ok, .Value = std::move(result)};
        _device->MarkDeviceLost(vr, "CreateSwapChain");
    } else {
        _device->MarkDeviceLost(vr, "CreateSurface");
    }
    return {.Status = GetPresentStatus(vr), .NativeStatusCode = vr};
}

SwapChainVulkan::SwapChainVulkan(DeviceVulkan* device, shared_ptr<SurfaceVulkan> surface, const SwapChainDescriptor& desc) noexcept
    : Device(device), Desc(desc), _surface(std::move(surface)) {
    if (!Desc.Vulkan) Desc.Vulkan.emplace();
}

std::optional<bool> SwapChainVulkan::QueryHdrSupport(DeviceVulkan& device, const NativeSurfaceHandle& handle,
                                                     Nullable<const SwapChainVulkan*> active) noexcept {
    shared_ptr<SurfaceVulkan> probe;
    if (active)
        probe = active->_surface;
    else if (MakeSurface(device, handle, probe) != VK_SUCCESS)
        return std::nullopt;
    vector<VkSurfaceFormatKHR> formats;
    if (EnumerateVectorFromVkFunc(formats, vkGetPhysicalDeviceSurfaceFormatsKHR, device.PhysicalDevice, probe->Surface) != VK_SUCCESS)
        return std::nullopt;
    return SelectSwapChainFormat(SwapChainFormat::BT709_G10_16BIT, formats).has_value() ||
           SelectSwapChainFormat(SwapChainFormat::BT2020_G2084_10BIT, formats).has_value();
}

VkResult SwapChainVulkan::Resolve(const SwapChainDescriptor& desc, SwapChainConfigVulkan& config, VkPresentModeKHR& presentMode, SwapChainImageCountRangeVulkan& counts,
                                  Nullable<vector<VkPresentModeKHR>*> compatible) const noexcept {
    const auto physical = Device->PhysicalDevice;
    const auto surface = _surface->Surface;
    vector<VkPresentModeKHR> modes;
    auto vr = EnumerateVectorFromVkFunc(modes, vkGetPhysicalDeviceSurfacePresentModesKHR, physical, surface);
    if (vr != VK_SUCCESS) return vr;
    vector<VkSurfaceFormatKHR> formats;
    vr = EnumerateVectorFromVkFunc(formats, vkGetPhysicalDeviceSurfaceFormatsKHR, physical, surface);
    if (vr != VK_SUCCESS) return vr;
    const auto logicalFormat = SelectSwapChainFormat(desc.Format, formats);
    if (!logicalFormat) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    presentMode = SelectMode(desc, modes);
    config.Format = *logicalFormat;
    config.ColorSpace = ColorSpace(desc.Format);

    VkSurfaceCapabilities2KHR caps{};
    caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
    const bool canQuery2 = std::ranges::find(Device->Instance->Exts, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) != Device->Instance->Exts.end();
    const bool queryScaling = canQuery2 && Device->SwapChainMaintenance;
    const bool queryId2 = canQuery2 && Device->PresentId2;
    config.LowLatency = desc.Vulkan && desc.Vulkan->EnableLowLatency;
    if (config.LowLatency && (!canQuery2 || !Device->LowLatency)) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkLatencySurfaceCapabilitiesNV latencyModes{VK_STRUCTURE_TYPE_LATENCY_SURFACE_CAPABILITIES_NV, nullptr, 0, nullptr};
    // All optimized modes are also supported modes, so one query suffices.
    vector<VkPresentModeKHR> optimized;
    if (config.LowLatency) {
        optimized.resize(modes.size());
        latencyModes.presentModeCount = static_cast<uint32_t>(optimized.size());
        latencyModes.pPresentModes = optimized.data();
        AddToHeadVulkanStruct(caps, latencyModes);
    }
    VkSurfacePresentScalingCapabilitiesEXT scaling{};
    scaling.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_EXT;
    VkSurfaceCapabilitiesPresentWait2KHR wait{};
    wait.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR;
    VkSurfaceCapabilitiesPresentId2KHR id{};
    id.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR;
    VkSurfacePresentModeCompatibilityEXT compatibility{};
    compatibility.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT;
    if (queryScaling || queryId2 || config.LowLatency) {
        VkPhysicalDeviceSurfaceInfo2KHR surfaceInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, nullptr, surface};
        VkSurfacePresentModeEXT mode{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT, nullptr, presentMode};
        if (queryScaling) {
            surfaceInfo.pNext = &mode;
            AddToHeadVulkanStruct(caps, scaling);
            if (compatible) AddToHeadVulkanStruct(caps, compatibility);
        }
        if (queryId2) {
            AddToHeadVulkanStruct(caps, id);
            if (Device->PresentWait2) AddToHeadVulkanStruct(caps, wait);
        }
        vr = vkGetPhysicalDeviceSurfaceCapabilities2KHR(physical, &surfaceInfo, &caps);
        if (vr == VK_SUCCESS && compatible && compatibility.presentModeCount) {
            vector<VkPresentModeKHR> reported(compatibility.presentModeCount);
            compatibility.pPresentModes = reported.data();
            vr = vkGetPhysicalDeviceSurfaceCapabilities2KHR(physical, &surfaceInfo, &caps);
            if (vr != VK_SUCCESS) return vr;
            reported.resize(compatibility.presentModeCount);
            *compatible = std::move(reported);
        }
    } else {
        vr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps.surfaceCapabilities);
    }
    if (vr != VK_SUCCESS) return vr;
    const auto& limits = caps.surfaceCapabilities;
    config.Id2 = queryId2 && id.presentId2Supported;
    config.Wait2 = config.Id2 && Device->PresentWait2 && wait.presentWait2Supported;
    if (config.LowLatency) {
        optimized.resize(latencyModes.presentModeCount);
        if ((!Device->PresentId && !config.Id2) || std::ranges::find(optimized, presentMode) == optimized.end())
            return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (!(limits.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    counts.Min = ResolveSwapChainImageCount(desc.BackBufferCount, limits);
    counts.Max = limits.maxImageCount ? limits.maxImageCount : std::numeric_limits<uint32_t>::max();
    config.Transform = (limits.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : limits.currentTransform;
    for (auto alpha : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR}) {
        if (limits.supportedCompositeAlpha & alpha) {
            config.Alpha = alpha;
            break;
        }
    }
    VkSwapchainPresentScalingCreateInfoEXT scale{};
    scale.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_EXT;
    const auto options = desc.Vulkan.value_or(VulkanSwapChainDescriptor{});
    scale.scalingBehavior = options.Scaling == SwapChainScaling::Stretch ? VK_PRESENT_SCALING_STRETCH_BIT_EXT : VK_PRESENT_SCALING_ONE_TO_ONE_BIT_EXT;
    scale.presentGravityX = Gravity(options.GravityX);
    scale.presentGravityY = Gravity(options.GravityY);
    const auto extent = ResolveSwapChainExtent({desc.Width, desc.Height}, limits);
    if (!extent) return VK_NOT_READY;
    vr = ResolveImageUsage(physical, config.Format, *extent, limits.supportedUsageFlags, config.Usage);
    if (vr != VK_SUCCESS) return vr;
    if (queryScaling && (scaling.supportedPresentScaling & scale.scalingBehavior) &&
        (scaling.supportedPresentGravityX & scale.presentGravityX) && (scaling.supportedPresentGravityY & scale.presentGravityY) &&
        extent->width >= scaling.minScaledImageExtent.width && extent->width <= scaling.maxScaledImageExtent.width &&
        extent->height >= scaling.minScaledImageExtent.height && extent->height <= scaling.maxScaledImageExtent.height) {
        config.Scaling = scale.scalingBehavior;
        config.GravityX = scale.presentGravityX;
        config.GravityY = scale.presentGravityY;
    }
    if (options.Scaling == SwapChainScaling::OneToOne && !config.Scaling)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    config.Width = extent->width;
    config.Height = extent->height;
    return VK_SUCCESS;
}

VkResult SwapChainVulkan::Initialize() noexcept {
    vector<VkPresentModeKHR> compatible;
    SwapChainImageCountRangeVulkan counts{};
    auto vr = Resolve(Desc, Config, Mode, counts, &compatible);
    if (vr != VK_SUCCESS) return vr;
    Modes.push_back(Mode);
    // A mode must be declared at creation and its capabilities must admit the same buffers.
    if (compatible.size() > 1) {
        for (auto [vsync, tearing] : {std::pair{true, false}, std::pair{false, true}, std::pair{false, false}}) {
            auto alternate = Desc;
            alternate.Vsync = vsync;
            alternate.Vulkan->AllowTearing = tearing;
            VkPresentModeKHR mode{};
            SwapChainConfigVulkan config{};
            SwapChainImageCountRangeVulkan candidate{};
            vr = Resolve(alternate, config, mode, candidate, nullptr);
            if (vr == VK_ERROR_DEVICE_LOST || vr == VK_ERROR_SURFACE_LOST_KHR) return vr;
            if (vr != VK_SUCCESS || std::ranges::find(compatible, mode) == compatible.end() ||
                std::ranges::find(Modes, mode) != Modes.end()) continue;
            const SwapChainImageCountRangeVulkan common{std::max(counts.Min, candidate.Min), std::min(counts.Max, candidate.Max)};
            if (config != Config || common.Min > common.Max) continue;
            counts = common;
            Modes.push_back(mode);
        }
    }
    VkSwapchainCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = _surface->Surface;
    info.presentMode = Mode;
    info.imageFormat = MapType(Config.Format);
    info.imageColorSpace = Config.ColorSpace;
    info.imageExtent = {Config.Width, Config.Height};
    MinImageCount = counts.Min;
    info.minImageCount = MinImageCount;
    info.imageArrayLayers = 1;
    info.imageUsage = Config.Usage;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = Config.Transform;
    info.compositeAlpha = Config.Alpha;
    info.clipped = (Config.Usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ? VK_FALSE : VK_TRUE;
    if (Config.Id2) info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
    if (Config.Wait2) info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
    VkSwapchainLatencyCreateInfoNV latency{VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV, nullptr, VK_TRUE};
    VkSwapchainPresentScalingCreateInfoEXT scaling{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_EXT, nullptr,
                                                   Config.Scaling, Config.GravityX, Config.GravityY};
    if (Config.Scaling) info.pNext = &scaling;
    VkSwapchainPresentModesCreateInfoEXT modes{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT, info.pNext,
                                               static_cast<uint32_t>(Modes.size()), Modes.data()};
    if (Modes.size() > 1) info.pNext = &modes;
    if (Config.LowLatency) {
        auto semaphore = Device->CreateTimelineSemaphore(0);
        if (!semaphore) return VK_ERROR_INITIALIZATION_FAILED;
        SleepSemaphore = semaphore.Release();
        latency.pNext = info.pNext;
        info.pNext = &latency;
    }
    if (auto* old = static_cast<SwapChainVulkan*>(Desc.Vulkan->OldSwapChain.Get())) {
        // The create call retires oldSwapchain even if allocation of its replacement fails.
        old->Retire();
        info.oldSwapchain = old->Chain;
        Desc.Vulkan->OldSwapChain = nullptr;
    }
    VkSwapchainKHR chain{};
    vr = Device->Ftb.vkCreateSwapchainKHR(Device->Device, &info, Device->GetAllocationCallbacks(), &chain);
    if (vr != VK_SUCCESS) return vr;
    Chain = chain;
    if (Desc.HdrMetadata && Device->HdrMetadata) ApplyHdrMetadata(*Desc.HdrMetadata);
    Desc.Width = info.imageExtent.width;
    Desc.Height = info.imageExtent.height;
    return CreateImages(info.imageFormat, Config.Format, info.imageUsage);
}

VkResult SwapChainVulkan::CreateImages(VkFormat format, TextureFormat logicalFormat, VkImageUsageFlags usage) noexcept {
    vector<VkImage> images;
    const auto vr = EnumerateVectorFromVkFunc(images, Device->Ftb.vkGetSwapchainImagesKHR, Device->Device, Chain);
    if (vr != VK_SUCCESS) return vr;
    _images.reserve(images.size());
    for (auto handle : images) {
        auto image = make_unique<ImageVulkan>(Device, handle, VK_NULL_HANDLE, VmaAllocationInfo{});
        image->Hints = ResourceHint::External;
        image->IsSwapchainImage = true;
        image->Dim = TextureDimension::Dim2D;
        image->Width = Desc.Width;
        image->Height = Desc.Height;
        image->DepthOrArraySize = 1;
        image->MipLevels = 1;
        image->SampleCount = 1;
        image->RawFormat = format;
        image->Format = logicalFormat;
        image->Memory = MemoryType::DeviceLocal;
        image->Usage = TextureUse::RenderTarget;
        if (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) image->Usage |= TextureUse::CopySource;
        if (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) image->Usage |= TextureUse::CopyDestination;
        image->NativeUsage = usage;
        image->SetDebugName(radray::format("SwapChain_BackBuffer_{}", _images.size()));
        _images.emplace_back(std::move(image));
    }
    return VK_SUCCESS;
}

SwapChainVulkan::~SwapChainVulkan() noexcept { Destroy(); }
bool SwapChainVulkan::IsValid() const noexcept { return Chain != VK_NULL_HANDLE; }
uint32_t SwapChainVulkan::GetBackBufferCount() const noexcept { return static_cast<uint32_t>(_images.size()); }
void SwapChainVulkan::SetDebugName(std::string_view name) noexcept { Device->SetObjectName(name, VK_OBJECT_TYPE_SWAPCHAIN_KHR, Chain); }

void SwapChainVulkan::ApplyHdrMetadata(const HdrMetadataDescriptor& metadata) noexcept {
    VkHdrMetadataEXT hdr{};
    hdr.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
    hdr.displayPrimaryRed = {metadata.RedPrimary.X, metadata.RedPrimary.Y};
    hdr.displayPrimaryGreen = {metadata.GreenPrimary.X, metadata.GreenPrimary.Y};
    hdr.displayPrimaryBlue = {metadata.BluePrimary.X, metadata.BluePrimary.Y};
    hdr.whitePoint = {metadata.WhitePoint.X, metadata.WhitePoint.Y};
    hdr.minLuminance = metadata.MinMasteringLuminance;
    hdr.maxLuminance = metadata.MaxMasteringLuminance;
    hdr.maxContentLightLevel = metadata.MaxContentLightLevel;
    hdr.maxFrameAverageLightLevel = metadata.MaxFrameAverageLightLevel;
    Device->Ftb.vkSetHdrMetadataEXT(Device->Device, 1, &Chain, &hdr);
}

Nullable<Texture*> SwapChainVulkan::GetCurrentBackBuffer() const noexcept {
    if (!IsValid() || !_acquired || *_acquired >= _images.size()) return nullptr;
    return _images[*_acquired]->IsValid() ? _images[*_acquired].get() : nullptr;
}

void SwapChainVulkan::Retire() noexcept {
    _retired = true;
    for (uint32_t i = 0; i < _images.size(); ++i) {
        if (_acquired != i) _images[i]->Destroy();
    }
}

void SwapChainVulkan::ClearAcquiredImage() noexcept {
    if (_retired && _acquired) _images[*_acquired]->Destroy();
    _acquired.reset();
}

bool SwapChainVulkan::ReleaseAcquiredImage() noexcept {
    if (!_acquired || !Device->SwapChainMaintenance || Device->IsDeviceLost()) return false;
    const VkReleaseSwapchainImagesInfoEXT info{VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT, nullptr, Chain, 1, &*_acquired};
    const auto vr = Device->Ftb.vkReleaseSwapchainImagesEXT(Device->Device, &info);
    Device->MarkDeviceLost(vr, "ReleaseSwapchainImages");
    if (vr != VK_SUCCESS) return false;
    ClearAcquiredImage();
    return true;
}

SwapChainAcquireResult SwapChainVulkan::Acquire(const SwapChainAcquireDescriptor& desc) noexcept {
    if (Device->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
    if (_retired) return {.Status = SwapChainResultCode::OutOfDate};
    if (!desc.VulkanAcquireSemaphore || _acquired) return {.Status = SwapChainResultCode::InvalidArgument};
    auto wrapper = VulkanBinarySemaphoreVulkan::From(*desc.VulkanAcquireSemaphore);
    if (!IsValid() || !wrapper || !wrapper->IsValid()) return {.Status = SwapChainResultCode::InvalidArgument};
    auto& semaphore = *wrapper->Native;
    if (semaphore.Device != Device) return {.Status = SwapChainResultCode::InvalidArgument};
    uint32_t index{};
    // Forward progress is surface-dependent, so saturate to a finite timeout (VUID-07783).
    const auto timeoutNs = desc.TimeoutNs ? std::min(*desc.TimeoutNs, std::numeric_limits<uint64_t>::max() - 1) : GetFiniteTimeoutNs(desc.TimeoutMs);
    const auto vr = Device->Ftb.vkAcquireNextImageKHR(Device->Device, Chain, timeoutNs, semaphore.Semaphore, VK_NULL_HANDLE, &index);
    Device->MarkDeviceLost(vr, "vkAcquireNextImageKHR");
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) return {.Status = GetPresentStatus(vr), .NativeStatusCode = vr};
    if (index >= _images.size()) return {.Status = SwapChainResultCode::Error, .NativeStatusCode = vr};
    _acquired = index;
    return {.Status = GetPresentStatus(vr), .NativeStatusCode = vr, .BackBuffer = GetCurrentBackBuffer(), .BackBufferIndex = index};
}

SwapChainPresentResult SwapChainVulkan::Present(const SwapChainPresentDescriptor& desc) noexcept {
    if (desc.D3D12) return {.Status = SwapChainResultCode::InvalidArgument};
    const auto options = desc.Vulkan.value_or(VulkanPresentOptions{});
    Nullable<VulkanBinarySemaphoreVulkan*> wait{nullptr};
    if (options.WaitSemaphore) {
        wait = VulkanBinarySemaphoreVulkan::From(*options.WaitSemaphore);
        if (!wait) return {.Status = Device->IsDeviceLost() ? SwapChainResultCode::DeviceLost : SwapChainResultCode::InvalidArgument};
    }
    return PresentNative(wait, options.PresentId, VK_NULL_HANDLE);
}

SwapChainPresentResult SwapChainVulkan::PresentNative(Nullable<VulkanBinarySemaphoreVulkan*> waitSemaphore, uint64_t presentId, VkFence fence) noexcept {
    if (Device->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
    if (!IsValid() || !_acquired) return {.Status = SwapChainResultCode::InvalidArgument};
    if (presentId && presentId <= _lastPresentId) return {.Status = SwapChainResultCode::InvalidArgument};
    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    if (waitSemaphore) {
        if (!waitSemaphore->IsValid() || waitSemaphore->Native->Device != Device) return {.Status = SwapChainResultCode::InvalidArgument};
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &waitSemaphore->Native->Semaphore;
    }
    present.swapchainCount = 1;
    present.pSwapchains = &Chain;
    present.pImageIndices = &*_acquired;
    VkPresentIdKHR id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &presentId};
    VkPresentId2KHR id2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, nullptr, 1, &presentId};
    if (presentId && !Config.Id2 && !Device->PresentId && !Device->PresentWait && !Config.Wait2) return {.Status = SwapChainResultCode::Unsupported};
    if (presentId)
        present.pNext = (Config.Wait2 || (!Device->PresentWait && Config.Id2)) ? static_cast<const void*>(&id2) : static_cast<const void*>(&id);
    VkSwapchainPresentModeInfoEXT mode{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_EXT, present.pNext, 1, &Mode};
    if (Modes.size() > 1) present.pNext = &mode;
    VkSwapchainPresentFenceInfoEXT proof{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT, present.pNext, 1, &fence};
    if (fence) present.pNext = &proof;
    auto& queue = *CastVkObject(Desc.PresentQueue);
    VkResult vr;
    {
        std::lock_guard lock{queue.Mutex};
        vr = Device->Ftb.vkQueuePresentKHR(queue.Queue, &present);
    }
    Device->MarkDeviceLost(vr, "vkQueuePresentKHR");
    if (vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR || vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_ERROR_SURFACE_LOST_KHR) {
        if (presentId) _lastPresentId = presentId;
        ClearAcquiredImage();
    }
    return {.Status = GetPresentStatus(vr), .NativeStatusCode = vr};
}

void SwapChainVulkan::Destroy() noexcept {
    _acquired.reset();
    _images.clear();
    if (SleepSemaphore && SleepValue && !Device->IsDeviceLost()) {
        // A bounded host wait can return before the driver's last signal.
        VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &SleepSemaphore->Semaphore, &SleepValue};
        Device->MarkDeviceLost(Device->Ftb.vkWaitSemaphores(Device->Device, &wait, std::numeric_limits<uint64_t>::max()), "Retire latency semaphore");
    }
    SleepSemaphore.reset();
    if (Chain) Device->DestroyNative(std::exchange(Chain, VK_NULL_HANDLE), Device->Ftb.vkDestroySwapchainKHR);
    _surface.reset();
}

}  // namespace radray::gpu::vulkan
