#include "swap_chain_vulkan.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <utility>
#include <radray/scope_guard.h>
#include "../swap_chain.h"
#include "vulkan_wsi.h"

namespace radray::gpu::vulkan {
namespace {

SwapChainStatus Status(VkResult result) noexcept {
    switch (result) {
        case VK_SUCCESS: return SwapChainStatus::Success;
        case VK_SUBOPTIMAL_KHR: return SwapChainStatus::Suboptimal;
        case VK_TIMEOUT:
        case VK_NOT_READY: return SwapChainStatus::RetryLater;
        case VK_ERROR_OUT_OF_DATE_KHR: return SwapChainStatus::RequireRecreate;
        case VK_ERROR_SURFACE_LOST_KHR: return SwapChainStatus::SurfaceLost;
        case VK_ERROR_DEVICE_LOST: return SwapChainStatus::DeviceLost;
        case VK_ERROR_EXTENSION_NOT_PRESENT:
        case VK_ERROR_FEATURE_NOT_PRESENT:
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return SwapChainStatus::Unsupported;
        default: return SwapChainStatus::Error;
    }
}

uint64_t TimeoutNs(uint64_t ms) noexcept {
    if (ms == UINT64_MAX) return UINT64_MAX;
    return std::min(ms, (UINT64_MAX - 1) / uint64_t{1000000}) * uint64_t{1000000};
}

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

VkPresentModeKHR SelectMode(SwapChainFlags& flags, std::span<const VkPresentModeKHR> modes) noexcept {
    if (!flags.HasFlag(SwapChainFlag::Vsync) && flags.HasFlag(SwapChainFlag::AllowTearing) &&
        std::ranges::find(modes, VK_PRESENT_MODE_IMMEDIATE_KHR) != modes.end()) return VK_PRESENT_MODE_IMMEDIATE_KHR;
    flags &= ~SwapChainFlags{SwapChainFlag::AllowTearing};
    if (!flags.HasFlag(SwapChainFlag::Vsync) && std::ranges::find(modes, VK_PRESENT_MODE_MAILBOX_KHR) != modes.end())
        return VK_PRESENT_MODE_MAILBOX_KHR;
    flags |= SwapChainFlag::Vsync;
    return VK_PRESENT_MODE_FIFO_KHR;
}

VkResult MakeSurface(DeviceVulkan& device, const NativeSurfaceHandle& handle, unique_ptr<SurfaceVulkan>& surface) noexcept {
    VkSurfaceKHR native{};
    const auto result = CreateVulkanSurface(device._instance->_instance, device._instance->_exts, handle, device.GetAllocationCallbacks(), &native);
    if (result == VK_SUCCESS) surface = make_unique<SurfaceVulkan>(&device, native);
    return result;
}

VkResult QueueSupportsSurface(DeviceVulkan& device, QueueVulkan& queue, VkSurfaceKHR surface) noexcept {
    if (queue._device != &device) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkBool32 supported{};
    const auto result = vkGetPhysicalDeviceSurfaceSupportKHR(device._physicalDevice, queue._family.Family, surface, &supported);
    return result == VK_SUCCESS && !supported ? VK_ERROR_FEATURE_NOT_PRESENT : result;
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
    if (IsValidateExtensions(VK_KHR_PRESENT_ID_EXTENSION_NAME, available) && IsValidateExtensions(VK_KHR_PRESENT_WAIT_EXTENSION_NAME, available)) {
        AddToHeadVulkanStruct(query, Id);
        AddToHeadVulkanStruct(query, Wait);
    }
    if (caps2 && IsValidateExtensions(VK_KHR_PRESENT_ID_2_EXTENSION_NAME, available) && IsValidateExtensions(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME, available)) {
        AddToHeadVulkanStruct(query, Id2);
        AddToHeadVulkanStruct(query, Wait2);
    }
    vkGetPhysicalDeviceFeatures2(physical, &query);
    if (Maintenance.swapchainMaintenance1) {
        extensions.emplace(khrMaintenance ? VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME : VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
        AddToHeadVulkanStruct(enabled, Maintenance);
    }
    if (Id.presentId && Wait.presentWait) {
        extensions.emplace(VK_KHR_PRESENT_ID_EXTENSION_NAME);
        extensions.emplace(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        AddToHeadVulkanStruct(enabled, Id);
        AddToHeadVulkanStruct(enabled, Wait);
    }
    if (Id2.presentId2 && Wait2.presentWait2) {
        extensions.emplace(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
        extensions.emplace(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
        AddToHeadVulkanStruct(enabled, Id2);
        AddToHeadVulkanStruct(enabled, Wait2);
    }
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
    if (CreateVulkanSurface(native._instance, native._exts, handle, native.GetAllocationCallbacks(), &surface) != VK_SUCCESS) return std::nullopt;
    auto cleanup = MakeScopeGuard([&] { vkDestroySurfaceKHR(native._instance, surface, native.GetAllocationCallbacks()); });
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

VulkanBinarySemaphoreVulkan::VulkanBinarySemaphoreVulkan(unique_ptr<LegacySemaphoreVulkan> native) noexcept : Native(std::move(native)) {}
bool VulkanBinarySemaphoreVulkan::IsValid() const noexcept { return Native && Native->IsValid(); }
void VulkanBinarySemaphoreVulkan::Destroy() noexcept { Native.reset(); }
void VulkanBinarySemaphoreVulkan::SetDebugName(std::string_view name) noexcept { Native->_device->SetObjectName(name, Native->_semaphore); }

SwapChainExtensionVulkan::SwapChainExtensionVulkan(DeviceVulkan* device) noexcept : _device(device) {}
SwapChainSurfaceSupport SwapChainExtensionVulkan::QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& handle) const noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    if (!queue || !handle.IsValid()) return {.Status = SwapChainStatus::InvalidArgument};
    unique_ptr<SurfaceVulkan> surface;
    auto vr = MakeSurface(*_device, handle, surface);
    if (vr == VK_SUCCESS) vr = QueueSupportsSurface(*_device, *CastVkObject(queue), surface->_surface);
    _device->MarkDeviceLost(vr, "QuerySurfaceSupport");
    return {.Status = Status(vr), .NativeStatusCode = vr, .CanPresent = vr == VK_SUCCESS};
}

SwapChainCreateResult SwapChainExtensionVulkan::CreateSwapChain(const SwapChainDescriptor& desc) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    if (!gpu::detail::IsSwapChainDescriptorValid(desc)) return {.Status = SwapChainStatus::InvalidArgument};
    unique_ptr<SurfaceVulkan> surface;
    auto vr = MakeSurface(*_device, desc.Surface, surface);
    if (vr == VK_SUCCESS) vr = QueueSupportsSurface(*_device, *CastVkObject(desc.PresentQueue), surface->_surface);
    if (vr == VK_SUCCESS) {
        auto result = make_unique<SwapChainVulkan>(_device, std::move(surface), desc);
        vr = result->Initialize();
        if (vr == VK_SUCCESS) return {.Status = SwapChainStatus::Success, .Value = std::move(result)};
        _device->MarkDeviceLost(vr, "CreateSwapChain");
    } else {
        _device->MarkDeviceLost(vr, "CreateSurface");
    }
    return {.Status = Status(vr), .NativeStatusCode = vr};
}

SwapChainVulkan::SwapChainVulkan(DeviceVulkan* device, unique_ptr<SurfaceVulkan> surface, const SwapChainDescriptor& desc) noexcept
    : _device(device), _surface(std::move(surface)), _desc(desc) {}

VkResult SwapChainVulkan::Initialize() noexcept {
    const auto physical = _device->_physicalDevice;
    const auto surface = _surface->_surface;
    vector<VkPresentModeKHR> modes;
    auto vr = EnumerateVectorFromVkFunc(modes, vkGetPhysicalDeviceSurfacePresentModesKHR, physical, surface);
    if (vr != VK_SUCCESS) return vr;
    vector<VkSurfaceFormatKHR> formats;
    vr = EnumerateVectorFromVkFunc(formats, vkGetPhysicalDeviceSurfaceFormatsKHR, physical, surface);
    if (vr != VK_SUCCESS) return vr;
    const auto logicalFormat = SelectSwapChainFormat(_desc.Format, formats);
    if (!logicalFormat) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkSwapchainCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = surface;
    info.presentMode = SelectMode(_desc.Flags, modes);
    info.imageFormat = MapType(*logicalFormat);
    info.imageColorSpace = ColorSpace(_desc.Format);
    info.imageArrayLayers = 1;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.clipped = VK_TRUE;

    VkSurfaceCapabilities2KHR caps{};
    caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
    const bool canQuery2 = std::ranges::find(_device->_instance->_exts, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) != _device->_instance->_exts.end();
    const bool queryScaling = canQuery2 && _device->_swapChainMaintenance;
    const bool queryWait2 = canQuery2 && _device->_presentWait2 && _desc.Flags.HasFlag(SwapChainFlag::Waitable);
    VkSurfacePresentScalingCapabilitiesEXT scaling{};
    scaling.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_EXT;
    VkSurfaceCapabilitiesPresentWait2KHR wait{};
    wait.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR;
    VkSurfaceCapabilitiesPresentId2KHR id{};
    id.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR;
    if (queryScaling || queryWait2) {
        VkPhysicalDeviceSurfaceInfo2KHR surfaceInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, nullptr, surface};
        VkSurfacePresentModeEXT mode{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT, nullptr, info.presentMode};
        if (queryScaling) {
            surfaceInfo.pNext = &mode;
            AddToHeadVulkanStruct(caps, scaling);
        }
        if (queryWait2) {
            AddToHeadVulkanStruct(caps, id);
            AddToHeadVulkanStruct(caps, wait);
        }
        vr = vkGetPhysicalDeviceSurfaceCapabilities2KHR(physical, &surfaceInfo, &caps);
    } else {
        vr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps.surfaceCapabilities);
    }
    if (vr != VK_SUCCESS) return vr;
    const auto& limits = caps.surfaceCapabilities;
    if (_desc.Flags.HasFlag(SwapChainFlag::Waitable)) {
        _usesWait2 = queryWait2 && id.presentId2Supported && wait.presentWait2Supported;
        if (_usesWait2)
            info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
        else if (!_device->_presentWait)
            _desc.Flags &= ~SwapChainFlags{SwapChainFlag::Waitable};
    }
    if (!(limits.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    info.imageUsage = limits.supportedUsageFlags & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    info.minImageCount = ResolveSwapChainImageCount(_desc.BackBufferCount, limits);
    info.preTransform = (limits.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : limits.currentTransform;
    for (auto alpha : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR}) {
        if (limits.supportedCompositeAlpha & alpha) {
            info.compositeAlpha = alpha;
            break;
        }
    }
    VkSwapchainPresentScalingCreateInfoEXT scale{};
    scale.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_EXT;
    scale.scalingBehavior = _desc.Scaling == SwapChainScaling::Stretch ? VK_PRESENT_SCALING_STRETCH_BIT_EXT : VK_PRESENT_SCALING_ONE_TO_ONE_BIT_EXT;
    scale.presentGravityX = Gravity(_desc.GravityX);
    scale.presentGravityY = Gravity(_desc.GravityY);
    if (queryScaling && (scaling.supportedPresentScaling & scale.scalingBehavior) &&
        (scaling.supportedPresentGravityX & scale.presentGravityX) && (scaling.supportedPresentGravityY & scale.presentGravityY) &&
        _desc.Width >= scaling.minScaledImageExtent.width && _desc.Width <= scaling.maxScaledImageExtent.width &&
        _desc.Height >= scaling.minScaledImageExtent.height && _desc.Height <= scaling.maxScaledImageExtent.height) {
        info.imageExtent = {_desc.Width, _desc.Height};
        info.pNext = &scale;
    } else {
        const auto extent = ResolveSwapChainExtent({_desc.Width, _desc.Height}, limits);
        if (!extent) return VK_NOT_READY;
        info.imageExtent = *extent;
    }
    vr = _device->_ftb.vkCreateSwapchainKHR(_device->_device, &info, _device->GetAllocationCallbacks(), &_chain);
    if (vr != VK_SUCCESS) return vr;
    _desc.Width = info.imageExtent.width;
    _desc.Height = info.imageExtent.height;
    return CreateImages(info.imageFormat, *logicalFormat, info.imageUsage);
}

VkResult SwapChainVulkan::CreateImages(VkFormat format, TextureFormat logicalFormat, VkImageUsageFlags usage) noexcept {
    vector<VkImage> images;
    const auto vr = EnumerateVectorFromVkFunc(images, _device->_ftb.vkGetSwapchainImagesKHR, _device->_device, _chain);
    if (vr != VK_SUCCESS) return vr;
    _images.reserve(images.size());
    for (auto handle : images) {
        auto image = make_unique<ImageVulkan>(_device, handle, VK_NULL_HANDLE, VmaAllocationInfo{});
        image->_hints = ResourceHint::External;
        image->_isSwapchainImage = true;
        image->_dim = TextureDimension::Dim2D;
        image->_width = _desc.Width;
        image->_height = _desc.Height;
        image->_depthOrArraySize = 1;
        image->_mipLevels = 1;
        image->_sampleCount = 1;
        image->_rawFormat = format;
        image->_format = logicalFormat;
        image->_memory = MemoryType::DeviceLocal;
        image->_usage = TextureUse::RenderTarget;
        if (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) image->_usage |= TextureUse::CopySource;
        if (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) image->_usage |= TextureUse::CopyDestination;
        image->_nativeUsage = usage;
        image->SetDebugName(radray::format("SwapChain_BackBuffer_{}", _images.size()));
        _images.emplace_back(std::move(image));
    }
    _desc.BackBufferCount = GetBackBufferCount();
    return VK_SUCCESS;
}

SwapChainVulkan::~SwapChainVulkan() noexcept { Destroy(); }
bool SwapChainVulkan::IsValid() const noexcept { return _chain != VK_NULL_HANDLE; }
uint32_t SwapChainVulkan::GetBackBufferCount() const noexcept { return static_cast<uint32_t>(_images.size()); }
SwapChainDescriptor SwapChainVulkan::GetDesc() const noexcept { return _desc; }
void SwapChainVulkan::SetDebugName(std::string_view name) noexcept { _device->SetObjectName(name, VK_OBJECT_TYPE_SWAPCHAIN_KHR, _chain); }

std::optional<DisplayDescriptor> SwapChainVulkan::GetDisplayDesc() const noexcept {
    // Core window-system integration does not expose mastering properties of the active display.
    return std::nullopt;
}

bool SwapChainVulkan::SetHdrMetadata(const HdrMetadataDescriptor& metadata) noexcept {
    if (!_device->_hdrMetadata || _device->IsDeviceLost() || !gpu::detail::IsHdrMetadataValid(metadata)) return false;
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
    _device->_ftb.vkSetHdrMetadataEXT(_device->_device, 1, &_chain, &hdr);
    return true;
}

Nullable<unique_ptr<TextureView>> SwapChainVulkan::CreateBackBufferView(const TextureViewDescriptor& desc) noexcept {
    if (!_acquired || desc.Target != _images[*_acquired].get()) return nullptr;
    return _device->CreateTextureView(desc);
}

SwapChainPresentResult SwapChainVulkan::WaitForPresent(uint64_t presentId, uint64_t timeoutMs) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    if (!_desc.Flags.HasFlag(SwapChainFlag::Waitable)) return {.Status = SwapChainStatus::Unsupported};
    if (presentId == 0) return {.Status = SwapChainStatus::Success};
    const VkPresentWait2InfoKHR wait{VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR, nullptr, presentId, TimeoutNs(timeoutMs)};
    const auto vr = _usesWait2 ? _device->_ftb.vkWaitForPresent2KHR(_device->_device, _chain, &wait)
                               : _device->_ftb.vkWaitForPresentKHR(_device->_device, _chain, presentId, wait.timeout);
    _device->MarkDeviceLost(vr, "WaitForPresent");
    return {.Status = Status(vr), .NativeStatusCode = vr};
}

SwapChainAcquireResult SwapChainVulkan::AcquireNext(Nullable<VulkanBinarySemaphore*> semaphore, uint64_t timeoutMs) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    if (_terminal != VK_SUCCESS) return {.Status = Status(_terminal), .NativeStatusCode = _terminal};
    if (!semaphore || _acquired) return {.Status = SwapChainStatus::InvalidArgument};
    auto& native = *static_cast<VulkanBinarySemaphoreVulkan*>(semaphore.Get())->Native;
    if (native._device != _device) return {.Status = SwapChainStatus::InvalidArgument};
    uint32_t index{};
    const auto vr = _device->_ftb.vkAcquireNextImageKHR(_device->_device, _chain, TimeoutNs(timeoutMs), native._semaphore, VK_NULL_HANDLE, &index);
    _device->MarkDeviceLost(vr, "AcquireNext");
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) return {.Status = Status(vr), .NativeStatusCode = vr};
    _acquired = index;
    return {.Status = Status(vr), .NativeStatusCode = vr, .BackBuffer = _images[index].get(), .BackBufferIndex = index};
}

VkResult SwapChainVulkan::AcquirePresentFence(VkFence& fence) noexcept {
    if (!_freeFences.empty()) {
        fence = _freeFences.back();
        _freeFences.pop_back();
        return VK_SUCCESS;
    }
    for (auto it = _pendingFences.begin(); it != _pendingFences.end(); ++it) {
        const auto status = _device->_ftb.vkGetFenceStatus(_device->_device, *it);
        if (status == VK_NOT_READY) continue;
        if (status != VK_SUCCESS) return status;
        const auto reset = _device->_ftb.vkResetFences(_device->_device, 1, &*it);
        if (reset != VK_SUCCESS) return reset;
        fence = *it;
        _pendingFences.erase(it);
        return VK_SUCCESS;
    }
    const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    return _device->_ftb.vkCreateFence(_device->_device, &info, _device->GetAllocationCallbacks(), &fence);
}

SwapChainPresentResult SwapChainVulkan::Present(Nullable<VulkanBinarySemaphore*> semaphore, uint64_t presentId) noexcept {
    if (_device->IsDeviceLost()) return {.Status = SwapChainStatus::DeviceLost};
    if (_terminal != VK_SUCCESS) return {.Status = Status(_terminal), .NativeStatusCode = _terminal};
    if (!_acquired || !semaphore) return {.Status = SwapChainStatus::InvalidArgument};
    auto& release = *static_cast<VulkanBinarySemaphoreVulkan*>(semaphore.Get())->Native;
    if (release._device != _device) return {.Status = SwapChainStatus::InvalidArgument};
    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &release._semaphore;
    present.swapchainCount = 1;
    present.pSwapchains = &_chain;
    present.pImageIndices = &*_acquired;
    VkPresentIdKHR id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &presentId};
    VkPresentId2KHR id2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, nullptr, 1, &presentId};
    if (_desc.Flags.HasFlag(SwapChainFlag::Waitable) && presentId)
        present.pNext = _usesWait2 ? static_cast<const void*>(&id2) : static_cast<const void*>(&id);
    VkFence fence{};
    VkSwapchainPresentFenceInfoEXT fenceInfo{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT, present.pNext, 1, &fence};
    if (_device->_swapChainMaintenance) {
        _terminal = AcquirePresentFence(fence);
        if (_terminal != VK_SUCCESS) {
            _device->MarkDeviceLost(_terminal, "AcquirePresentFence");
            return {.Status = Status(_terminal), .NativeStatusCode = _terminal};
        }
        present.pNext = &fenceInfo;
    }
    auto& queue = *CastVkObject(_desc.PresentQueue);
    VkResult vr;
    {
        std::lock_guard lock{queue._mutex};
        vr = _device->_ftb.vkQueuePresentKHR(queue._queue, &present);
    }
    if (vr == VK_ERROR_DEVICE_LOST) {
        _terminal = vr;
        _lostFence = fence;
        _device->MarkDeviceLost(vr, "vkQueuePresentKHR");
    } else if (vr == VK_ERROR_OUT_OF_DEVICE_MEMORY || vr == VK_ERROR_OUT_OF_HOST_MEMORY) {
        _terminal = vr;
        if (fence) _freeFences.push_back(fence);
    } else if (vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR || vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_ERROR_SURFACE_LOST_KHR) {
        if ((vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR) && presentId && _desc.Flags.HasFlag(SwapChainFlag::Waitable))
            _lastSuccessfulPresentId = presentId;
        _acquired.reset();
        _hadQueuedPresent = true;
        if (fence) _pendingFences.push_back(fence);
    } else {
        RADRAY_ABORT("Unexpected vkQueuePresentKHR result: {}", vr);
    }
    return {.Status = Status(vr), .NativeStatusCode = vr};
}

void SwapChainVulkan::Destroy() noexcept {
    if (!_chain) return;
    auto& api = _device->_ftb;
    const auto device = _device->_device;
    if (!_device->IsDeviceLost() && _device->_swapChainMaintenance) {
        if (_acquired) {
            const VkReleaseSwapchainImagesInfoEXT release{VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT, nullptr, _chain, 1, &*_acquired};
            const auto result = api.vkReleaseSwapchainImagesEXT(device, &release);
            _device->MarkDeviceLost(result, "vkReleaseSwapchainImagesEXT");
        }
        if (!_device->IsDeviceLost() && !_pendingFences.empty()) {
            const auto result = api.vkWaitForFences(device, static_cast<uint32_t>(_pendingFences.size()), _pendingFences.data(), VK_TRUE, UINT64_MAX);
            if (result != VK_SUCCESS && !_device->MarkDeviceLost(result, "vkWaitForFences"))
                RADRAY_ABORT("Waiting for presentation fences failed: {}", result);
        }
    } else if (!_device->IsDeviceLost() && _hadQueuedPresent) {
        if (_lastSuccessfulPresentId) WaitForPresent(_lastSuccessfulPresentId, 100);
        if (!_device->IsDeviceLost()) {
            const auto result = _device->WaitPresentationIdle(*CastVkObject(_desc.PresentQueue));
            if (result != VK_SUCCESS && !_device->MarkDeviceLost(result, "vkQueueWaitIdle"))
                RADRAY_ABORT("Waiting for presentation queue failed: {}", result);
        }
    }
    _device->EnsureLostDeviceDrained();
    for (auto fence : _pendingFences) api.vkDestroyFence(device, fence, _device->GetAllocationCallbacks());
    for (auto fence : _freeFences) api.vkDestroyFence(device, fence, _device->GetAllocationCallbacks());
    if (_lostFence) api.vkDestroyFence(device, _lostFence, _device->GetAllocationCallbacks());
    _pendingFences.clear();
    _freeFences.clear();
    _acquired.reset();
    _images.clear();
    api.vkDestroySwapchainKHR(device, std::exchange(_chain, VK_NULL_HANDLE), _device->GetAllocationCallbacks());
    _surface.reset();
}

}  // namespace radray::gpu::vulkan
