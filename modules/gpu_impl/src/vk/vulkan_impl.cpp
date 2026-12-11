#include <radray/gpu_impl/backend/vulkan_impl.h>
#include "low_latency_vulkan.h"

#include <radray/platform.h>
#include <radray/utility.h>
#include <radray/gpu_impl/validation.h>
#include <radray/gpu_impl/rhi_validation.h>
#include "external_resource_vulkan.h"
#include <radray/profiler.h>
#include "vulkan_wsi.h"
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>

#if RADRAY_ENABLE_MIMALLOC
#include <mimalloc.h>
#endif

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <type_traits>

#include <fmt/ranges.h>

#include <radray/basic_math.h>
#include <radray/hash.h>
#include <radray/logger.h>
#include <radray/scope_guard.h>

#ifdef RADRAY_ENABLE_PROFILER
// volk dispatches through a device table, so Tracy must load its own symbols instead of linking prototypes.
#define TRACY_VK_USE_SYMBOL_TABLE
#include <tracy/TracyVulkan.hpp>
#endif

#if defined(RADRAY_COMPILER_MSVC_SEH)
#include <excpt.h>
#endif

namespace radray::gpu::vulkan {

static Nullable<unique_ptr<InstanceVulkanImpl>> g_vkInstance = nullptr;

// 章节索引。跳转: Grep "^// ==" 本文件。
//
//   == swapchain 创建辅助 ==
//   == instance / 物理设备 / device 创建辅助 ==
//   == 验证消息回调与 InstanceVulkan ==
//   == 描述符集 layout 缓存与分配器 ==
//   == Device: queue / cmdbuffer / fence / query / swapchain ==
//   == Device: buffer / texture / texture view ==
//   == Device: shader 与布局映射校验 ==
//   == Device: pipeline layout 与 parameter set ==
//   == ShaderParameterSet 写入 ==
//   == Device: PSO / sampler / 同步原语 ==
//   == Device: render pass / framebuffer / 杂项 ==
//   == 环境初始化与 CreateDeviceVulkan ==
//   == Queue / CommandPool / CommandBuffer 与 barrier ==
//   == 编码器 / RenderPass / Framebuffer ==
//   == 同步原语与 Surface ==
//   == SwapChain 与 QueryPool ==
//   == Buffer / Image 与其 view ==
//   == PipelineLayout / Pipeline / ShaderModule / Sampler ==

// == instance / 物理设备 / device 创建辅助 ==

static bool _TryCreateVkInstance(
    const VkInstanceCreateInfo* createInfo,
    const VkAllocationCallbacks* allocator,
    VkInstance* instance,
    VkResult& result,
    uint32_t& exceptionCode) noexcept {
#if defined(RADRAY_COMPILER_MSVC_SEH)
    exceptionCode = 0;
    __try {
        result = vkCreateInstance(createInfo, allocator, instance);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        exceptionCode = static_cast<uint32_t>(GetExceptionCode());
        result = VK_ERROR_UNKNOWN;
        *instance = VK_NULL_HANDLE;
        return false;
    }
#else
    exceptionCode = 0;
    result = vkCreateInstance(createInfo, allocator, instance);
    return true;
#endif
}

static bool _TryCreateVkDebugUtilsMessenger(
    VkInstance instance,
    const VkDebugUtilsMessengerCreateInfoEXT* createInfo,
    const VkAllocationCallbacks* allocator,
    VkDebugUtilsMessengerEXT* messenger,
    VkResult& result,
    uint32_t& exceptionCode) noexcept {
#if defined(RADRAY_COMPILER_MSVC_SEH)
    exceptionCode = 0;
    __try {
        result = vkCreateDebugUtilsMessengerEXT(instance, createInfo, allocator, messenger);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        exceptionCode = static_cast<uint32_t>(GetExceptionCode());
        result = VK_ERROR_UNKNOWN;
        *messenger = VK_NULL_HANDLE;
        return false;
    }
#else
    exceptionCode = 0;
    result = vkCreateDebugUtilsMessengerEXT(instance, createInfo, allocator, messenger);
    return true;
#endif
}

static VkResult _EnumeratePhysicalDevicesSafe(
    VkInstance instance,
    uint32_t* count,
    VkPhysicalDevice* physicalDevices) noexcept {
#if defined(RADRAY_COMPILER_MSVC_SEH)
    __try {
        return vkEnumeratePhysicalDevices(instance, count, physicalDevices);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return VK_ERROR_UNKNOWN;
    }
#else
    return vkEnumeratePhysicalDevices(instance, count, physicalDevices);
#endif
}

struct PhysicalDeviceInfoVulkan {
    VkPhysicalDevice Device;
    VkPhysicalDeviceProperties Properties;
    VkPhysicalDeviceMemoryProperties Memory;
    VulkanPhysicalDeviceInfo PublicInfo;
};

static PhysicalDeviceType _MapPhysicalDeviceType(VkPhysicalDeviceType type) noexcept {
    switch (type) {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return PhysicalDeviceType::IntegratedGpu;
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return PhysicalDeviceType::DiscreteGpu;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return PhysicalDeviceType::VirtualGpu;
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return PhysicalDeviceType::Cpu;
        default: return PhysicalDeviceType::Other;
    }
}

static int _GetPhysicalDeviceTypeScore(VkPhysicalDeviceType type) noexcept {
    switch (type) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 4;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return 1;
        default: return 0;
    }
}

static std::optional<vector<PhysicalDeviceInfoVulkan>> _EnumeratePhysicalDeviceInfos(VkInstance instance, bool logDevices) noexcept {
    vector<VkPhysicalDevice> physicalDevices;
    if (EnumerateVectorFromVkFunc(physicalDevices, _EnumeratePhysicalDevicesSafe, instance) != VK_SUCCESS) {
        RADRAY_ERR_LOG("vkEnumeratePhysicalDevices failed");
        return std::nullopt;
    }
    if (physicalDevices.empty()) {
        RADRAY_ERR_LOG("vk no physical device found");
        return std::nullopt;
    }

    vector<PhysicalDeviceInfoVulkan> result;
    result.reserve(physicalDevices.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(physicalDevices.size()); ++i) {
        const auto& physicalDevice = physicalDevices[i];
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(physicalDevice, &properties);
        VkPhysicalDeviceMemoryProperties memory;
        vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memory);

        const uint64_t deviceLocalMemory = GetPhysicalDeviceMemoryAllSize(memory, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
        if (logDevices) {
            RADRAY_INFO_LOG("vk find physical device: {}, heap memory: {}MB", properties.deviceName, deviceLocalMemory / (1024 * 1024));
        }

        VulkanPhysicalDeviceInfo publicInfo{};
        publicInfo.Index = i;
        publicInfo.Name = properties.deviceName;
        publicInfo.Type = _MapPhysicalDeviceType(properties.deviceType);
        publicInfo.VendorId = properties.vendorID;
        publicInfo.DeviceId = properties.deviceID;
        publicInfo.ApiVersionMajor = VK_VERSION_MAJOR(properties.apiVersion);
        publicInfo.ApiVersionMinor = VK_VERSION_MINOR(properties.apiVersion);
        publicInfo.ApiVersionPatch = VK_VERSION_PATCH(properties.apiVersion);
        publicInfo.DeviceLocalMemoryBytes = deviceLocalMemory;
        publicInfo.IsUma = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;

        result.emplace_back(PhysicalDeviceInfoVulkan{physicalDevice, properties, memory, std::move(publicInfo)});
    }
    return result;
}

static std::optional<size_t> _SelectHighPerformancePhysicalDeviceArrayIndex(std::span<const PhysicalDeviceInfoVulkan> physicalDevices) noexcept {
    if (physicalDevices.empty()) {
        return std::nullopt;
    }

    vector<size_t> indices;
    indices.reserve(physicalDevices.size());
    for (size_t i = 0; i < physicalDevices.size(); ++i) {
        if (physicalDevices[i].Properties.apiVersion >= VK_API_VERSION_1_2) indices.emplace_back(i);
    }
    if (indices.empty()) return std::nullopt;

    std::stable_sort(indices.begin(), indices.end(), [&physicalDevices](size_t lhsIndex, size_t rhsIndex) noexcept {
        const auto& lhs = physicalDevices[lhsIndex];
        const auto& rhs = physicalDevices[rhsIndex];
        const int lscore = _GetPhysicalDeviceTypeScore(lhs.Properties.deviceType);
        const int rscore = _GetPhysicalDeviceTypeScore(rhs.Properties.deviceType);
        if (lscore != rscore) {
            return lscore > rscore;
        }
        if (lhs.Properties.apiVersion != rhs.Properties.apiVersion) {
            return lhs.Properties.apiVersion > rhs.Properties.apiVersion;
        }
        return lhs.PublicInfo.DeviceLocalMemoryBytes > rhs.PublicInfo.DeviceLocalMemoryBytes;
    });

    return indices[0];
}

static bool _TryCreateVkDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo* createInfo,
    const VkAllocationCallbacks* allocator,
    VkDevice* device,
    VkResult& result,
    uint32_t& exceptionCode) noexcept {
#if defined(RADRAY_COMPILER_MSVC_SEH)
    exceptionCode = 0;
    __try {
        result = vkCreateDevice(physicalDevice, createInfo, allocator, device);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        exceptionCode = static_cast<uint32_t>(GetExceptionCode());
        result = VK_ERROR_UNKNOWN;
        *device = VK_NULL_HANDLE;
        return false;
    }
#else
    exceptionCode = 0;
    result = vkCreateDevice(physicalDevice, createInfo, allocator, device);
    return true;
#endif
}

// == 验证消息回调与 InstanceVulkan ==

static VKAPI_ATTR VkBool32 VKAPI_CALL VKDebugUtilsMessengerCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
    VkDebugUtilsMessageTypeFlagsEXT messageType,
    const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
    void* pUserData) noexcept {
    auto* instance = static_cast<InstanceVulkanImpl*>(pUserData);
    try {
        LogLevel lvl = LogLevel::Info;
        if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
            lvl = LogLevel::Err;
        } else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
            lvl = LogLevel::Warn;
        } else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT) {
            lvl = LogLevel::Info;
        } else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT) {
            lvl = LogLevel::Debug;
        }
        const auto msg = radray::format(
            "type={} id={} {}: {}",
            VulkanDebugUtilsMessageTypeFlagsEXT{static_cast<std::underlying_type_t<VkDebugUtilsMessageTypeFlagBitsEXT>>(messageType)},
            pCallbackData->messageIdNumber,
            pCallbackData->pMessageIdName == nullptr ? "" : pCallbackData->pMessageIdName,
            pCallbackData->pMessage == nullptr ? "" : pCallbackData->pMessage);
        if (instance != nullptr && instance->LogCallback != nullptr) {
            instance->LogCallback(lvl, msg, instance->LogUserData);
        } else {
            switch (lvl) {
                case LogLevel::Critical: RADRAY_ERR_LOG("vk Validation Layer\n{}", msg); break;
                case LogLevel::Err: RADRAY_ERR_LOG("vk Validation Layer\n{}", msg); break;
                case LogLevel::Warn: RADRAY_WARN_LOG("vk Validation Layer\n{}", msg); break;
                case LogLevel::Info: RADRAY_INFO_LOG("vk Validation Layer\n{}", msg); break;
                case LogLevel::Debug: RADRAY_DEBUG_LOG("vk Validation Layer\n{}", msg); break;
                case LogLevel::Trace: RADRAY_DEBUG_LOG("vk Validation Layer\n{}", msg); break;
            }
        }
    } catch (...) {
    }
    return VK_FALSE;
}

InstanceVulkanImpl::InstanceVulkanImpl(
    VkInstance instance,
    std::optional<VkAllocationCallbacks> allocCb,
    vector<string> exts,
    vector<string> layers) noexcept
    : Instance(instance),
      AllocCb(allocCb),
      Exts(std::move(exts)),
      Layers(std::move(layers)) {}

InstanceVulkanImpl::~InstanceVulkanImpl() noexcept {
    this->DestroyImpl();
}

bool InstanceVulkanImpl::IsValid() const noexcept {
    return Instance != VK_NULL_HANDLE;
}

void InstanceVulkanImpl::Destroy() noexcept {
    this->DestroyImpl();
}

VkPhysicalDevice InstanceVulkanImpl::GetPhysicalDeviceHandle(uint32_t index) const noexcept {
    auto devices = _EnumeratePhysicalDeviceInfos(Instance, false);
    return devices && index < devices->size() ? (*devices)[index].Device : VK_NULL_HANDLE;
}

vector<VulkanPhysicalDeviceInfo> InstanceVulkanImpl::GetPhysicalDevices() const noexcept {
    auto physicalDevices = _EnumeratePhysicalDeviceInfos(Instance, false);
    if (!physicalDevices.has_value()) {
        return {};
    }

    vector<VulkanPhysicalDeviceInfo> result;
    result.reserve(physicalDevices->size());
    for (const auto& physicalDevice : physicalDevices.value()) {
        result.emplace_back(physicalDevice.PublicInfo);
    }
    return result;
}

std::optional<uint32_t> InstanceVulkanImpl::SelectHighPerformancePhysicalDevice() const noexcept {
    auto physicalDevices = _EnumeratePhysicalDeviceInfos(Instance, false);
    if (!physicalDevices.has_value()) {
        return std::nullopt;
    }
    auto selectedIndex = _SelectHighPerformancePhysicalDeviceArrayIndex(physicalDevices.value());
    if (!selectedIndex.has_value()) {
        return std::nullopt;
    }
    return physicalDevices.value()[selectedIndex.value()].PublicInfo.Index;
}

bool InstanceVulkanImpl::IsValidationEnabled() const noexcept {
    return DebugMessenger != VK_NULL_HANDLE && std::find(Layers.begin(), Layers.end(), "VK_LAYER_KHRONOS_validation") != Layers.end();
}

const VkAllocationCallbacks* InstanceVulkanImpl::GetAllocationCallbacks() const noexcept {
    return AllocCb.has_value() ? &AllocCb.value() : nullptr;
}

void InstanceVulkanImpl::DestroyImpl() noexcept {
    if (DebugMessenger != VK_NULL_HANDLE) {
        if (vkDestroyDebugUtilsMessengerEXT != nullptr) {
            vkDestroyDebugUtilsMessengerEXT(Instance, DebugMessenger, this->GetAllocationCallbacks());
        }
        DebugMessenger = VK_NULL_HANDLE;
    }
    LogCallback = nullptr;
    LogUserData = nullptr;
    if (Instance != nullptr) {
        const VkAllocationCallbacks* allocCbPtr = this->GetAllocationCallbacks();
        vkDestroyInstance(Instance, allocCbPtr);
        Instance = nullptr;
    }
}

VMA::VMA(VmaAllocator vma) noexcept
    : Vma(vma) {}

VMA::~VMA() noexcept {
    this->DestroyImpl();
}

bool VMA::IsValid() const noexcept {
    return Vma != VK_NULL_HANDLE;
}

void VMA::Destroy() noexcept {
    this->DestroyImpl();
}

void VMA::DestroyImpl() noexcept {
    if (Vma != VK_NULL_HANDLE) {
        vmaDestroyAllocator(Vma);
        Vma = VK_NULL_HANDLE;
    }
}

// == 描述符集 layout 缓存与分配器 ==

struct DescriptorSetAllocatorVulkan::Page {
    VkDescriptorPool Pool{VK_NULL_HANDLE};
    vector<VkDescriptorPoolSize> DescriptorCounts;
    uint32_t Capacity{0};
    uint32_t AllocatedSetCount{0};
    bool AllocationFailed{false};
};

DescriptorSetAllocatorVulkan::DescriptorSetAllocatorVulkan(
    DeviceVulkan* device) noexcept
    : _device(device) {}

DescriptorSetAllocatorVulkan::~DescriptorSetAllocatorVulkan() noexcept {
    Clear();
}

static bool AreDescriptorCountsEqualVulkan(
    std::span<const VkDescriptorPoolSize> lhs,
    std::span<const VkDescriptorPoolSize> rhs) noexcept {
    return std::equal(
        lhs.begin(),
        lhs.end(),
        rhs.begin(),
        rhs.end(),
        [](const VkDescriptorPoolSize& a, const VkDescriptorPoolSize& b) noexcept {
            return a.type == b.type && a.descriptorCount == b.descriptorCount;
        });
}

std::optional<DescriptorSetAllocatorVulkan::Allocation> DescriptorSetAllocatorVulkan::Allocate(
    Request request) noexcept {
    std::lock_guard lock{_mutex};
    vector<VkDescriptorPoolSize> sortedCounts;
    sortedCounts.reserve(request.DescriptorCounts.size());
    for (const VkDescriptorPoolSize& count : request.DescriptorCounts) {
        if (count.descriptorCount != 0) {
            sortedCounts.push_back(count);
        }
    }
    std::sort(
        sortedCounts.begin(),
        sortedCounts.end(),
        [](const VkDescriptorPoolSize& lhs, const VkDescriptorPoolSize& rhs) noexcept {
            return lhs.type < rhs.type;
        });

    vector<VkDescriptorPoolSize> normalizedCounts;
    normalizedCounts.reserve(sortedCounts.size());
    for (const VkDescriptorPoolSize& count : sortedCounts) {
        if (normalizedCounts.empty() || normalizedCounts.back().type != count.type) {
            normalizedCounts.push_back(count);
            continue;
        }
        if (count.descriptorCount >
            std::numeric_limits<uint32_t>::max() - normalizedCounts.back().descriptorCount) {
            RADRAY_ERR_LOG("vk descriptor set allocation descriptor count overflows");
            return std::nullopt;
        }
        normalizedCounts.back().descriptorCount += count.descriptorCount;
    }

    VkDescriptorSetAllocateInfo allocateInfo{};
    allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocateInfo.descriptorSetCount = 1;
    allocateInfo.pSetLayouts = &request.Layout;

    for (const unique_ptr<Page>& pagePtr : _pages) {
        Page& page = *pagePtr;
        if (page.AllocationFailed ||
            page.AllocatedSetCount >= page.Capacity ||
            !AreDescriptorCountsEqualVulkan(page.DescriptorCounts, normalizedCounts)) {
            continue;
        }

        VkDescriptorSet set = VK_NULL_HANDLE;
        allocateInfo.descriptorPool = page.Pool;
        const VkResult vr = _device->Ftb.vkAllocateDescriptorSets(
            _device->Device,
            &allocateInfo,
            &set);
        if (vr == VK_SUCCESS) {
            ++page.AllocatedSetCount;
            RADRAY_PROFILE_COUNTER_INC(_allocations);
            RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Allocations", static_cast<int64_t>(_allocations));
            RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Pages", static_cast<int64_t>(_pages.size()));
#ifdef RADRAY_ENABLE_PROFILER
            uint64_t allocated = 0, capacity = 0;
            for (const auto& item : _pages) {
                allocated += item->AllocatedSetCount;
                capacity += item->Capacity;
            }
            RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Live", static_cast<int64_t>(allocated));
            RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Capacity", static_cast<int64_t>(capacity));
#endif
            return Allocation{&page, page.Pool, set};
        }
        if (vr == VK_ERROR_OUT_OF_POOL_MEMORY || vr == VK_ERROR_FRAGMENTED_POOL) {
            page.AllocationFailed = true;
            continue;
        }
        if (!_device->MarkDeviceLost(vr, "vkAllocateDescriptorSets")) RADRAY_ERR_LOG("vkAllocateDescriptorSets failed: {}", vr);
        return std::nullopt;
    }

    constexpr uint32_t maxSetsPerPage = 64;
    constexpr uint64_t targetDescriptorsPerPage = 1024;
    uint64_t descriptorsPerSet = 0;
    for (const VkDescriptorPoolSize& count : normalizedCounts) {
        descriptorsPerSet += count.descriptorCount;
    }
    uint32_t pageCapacity = maxSetsPerPage;
    if (descriptorsPerSet != 0) {
        pageCapacity = static_cast<uint32_t>(std::min<uint64_t>(
            maxSetsPerPage,
            std::max<uint64_t>(1, targetDescriptorsPerPage / descriptorsPerSet)));
    }

    vector<VkDescriptorPoolSize> pagePoolSizes = normalizedCounts;
    for (VkDescriptorPoolSize& count : pagePoolSizes) {
        count.descriptorCount *= pageCapacity;
    }

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = pageCapacity;
    poolInfo.poolSizeCount = static_cast<uint32_t>(pagePoolSizes.size());
    poolInfo.pPoolSizes = pagePoolSizes.empty() ? nullptr : pagePoolSizes.data();

    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (const VkResult vr = _device->Ftb.vkCreateDescriptorPool(
            _device->Device,
            &poolInfo,
            _device->GetAllocationCallbacks(),
            &pool);
        vr != VK_SUCCESS) {
        if (!_device->MarkDeviceLost(vr, "vkCreateDescriptorPool")) RADRAY_ERR_LOG("vkCreateDescriptorPool failed: {}", vr);
        return std::nullopt;
    }

    VkDescriptorSet set = VK_NULL_HANDLE;
    allocateInfo.descriptorPool = pool;
    if (const VkResult vr = _device->Ftb.vkAllocateDescriptorSets(
            _device->Device,
            &allocateInfo,
            &set);
        vr != VK_SUCCESS) {
        if (!_device->MarkDeviceLost(vr, "vkAllocateDescriptorSets")) RADRAY_ERR_LOG("vkAllocateDescriptorSets failed: {}", vr);
        _device->DestroyNative(pool, _device->Ftb.vkDestroyDescriptorPool);
        RADRAY_PROFILE_COUNTER_INC(_failedPageAllocations);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.FailedPageAllocations", static_cast<int64_t>(_failedPageAllocations));
        return std::nullopt;
    }

    auto page = make_unique<Page>();
    Page* pagePtr = page.get();
    page->Pool = pool;
    page->DescriptorCounts = std::move(normalizedCounts);
    page->Capacity = pageCapacity;
    page->AllocatedSetCount = 1;
    _pages.push_back(std::move(page));
    RADRAY_PROFILE_COUNTER_INC(_pageCreates);
    RADRAY_PROFILE_COUNTER_INC(_allocations);
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.PageCreates", static_cast<int64_t>(_pageCreates));
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Allocations", static_cast<int64_t>(_allocations));
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Pages", static_cast<int64_t>(_pages.size()));
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t allocated = 0, capacity = 0;
    for (const auto& item : _pages) {
        allocated += item->AllocatedSetCount;
        capacity += item->Capacity;
    }
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Live", static_cast<int64_t>(allocated));
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Capacity", static_cast<int64_t>(capacity));
#endif
    return Allocation{pagePtr, pool, set};
}

void DescriptorSetAllocatorVulkan::Destroy(Allocation allocation) noexcept {
    std::lock_guard lock{_mutex};
    if (!allocation.IsValid()) {
        return;
    }
    Page& page = *allocation.PagePtr;
    RADRAY_ASSERT(page.Pool == allocation.Pool);

    if (const VkResult vr = _device->FreeDescriptorSet(allocation.Pool, allocation.Set);
        vr != VK_SUCCESS) {
        if (!_device->MarkDeviceLost(vr, "vkFreeDescriptorSets")) RADRAY_ERR_LOG("vkFreeDescriptorSets failed: {}", vr);
        return;
    }

    RADRAY_ASSERT(page.AllocatedSetCount != 0);
    --page.AllocatedSetCount;
    page.AllocationFailed = false;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t allocated = 0;
    for (const auto& item : _pages) allocated += item->AllocatedSetCount;
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Live", static_cast<int64_t>(allocated));
#endif
}

void DescriptorSetAllocatorVulkan::Clear() noexcept {
    std::lock_guard lock{_mutex};
    for (const unique_ptr<Page>& page : _pages) {
        _device->DestroyNative(page->Pool, _device->Ftb.vkDestroyDescriptorPool);
    }
    _pages.clear();
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Pages", int64_t{0});
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Live", int64_t{0});
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.DescriptorSets.Capacity", int64_t{0});
    _device = nullptr;
}

RenderPassExecutionKeyVulkan RenderPassExecutionKeyVulkan::Build(const RenderPassBeginDescriptor& scope, const AttachmentSignature& signature) {
    auto key = Representative(signature);
    for (size_t i = 0; i < scope.Colors.size(); ++i) {
        key.ColorAttachments[i].Load = scope.Colors[i].Load;
        key.ColorAttachments[i].Store = scope.Colors[i].Store;
        key.ColorAttachments[i].Resolve = bool(scope.Colors[i].ResolveTarget);
    }
    if (scope.DepthStencil) {
        const auto& depth = *scope.DepthStencil;
        auto& d = *key.DepthStencilAttachment;
        d.DepthLoad = depth.DepthLoad;
        d.DepthStore = depth.DepthStore;
        const bool stencil = d.Format == TextureFormat::D24_UNORM_S8_UINT || d.Format == TextureFormat::D32_FLOAT_S8_UINT;
        d.StencilLoad = stencil ? depth.StencilLoad : LoadAction::DontCare;
        d.StencilStore = stencil ? depth.StencilStore : StoreAction::Discard;
        d.Usage = depth.View->GetDesc().Usage;
        if (depth.Resolve) {
            d.DepthResolve = depth.Resolve->DepthMode;
            d.StencilResolve = depth.Resolve->StencilMode;
        }
    }
    return key;
}
RenderPassExecutionKeyVulkan RenderPassExecutionKeyVulkan::Representative(const AttachmentSignature& signature) {
    RenderPassExecutionKeyVulkan key;
    for (auto format : signature.Colors) key.ColorAttachments.push_back({format, signature.Samples, LoadAction::DontCare, StoreAction::Store});
    if (signature.DepthStencil) key.DepthStencilAttachment = RenderPassDepthStencilAttachmentDescriptor{*signature.DepthStencil, signature.Samples, LoadAction::DontCare, StoreAction::Store, LoadAction::DontCare, StoreAction::Discard};
    return key;
}
size_t RenderPassKeyHashVulkan::operator()(const RenderPassExecutionKeyVulkan& key) const noexcept {
    HashCode h;
    h.Add(key.Layout.Hash);
    h.Add(key.ColorAttachments.size());
    for (const auto& c : key.ColorAttachments) {
        h.Add(c.Format);
        h.Add(c.SampleCount);
        h.Add(c.Load);
        h.Add(c.Store);
        h.Add(c.Resolve);
    }
    h.Add(key.DepthStencilAttachment.has_value());
    if (key.DepthStencilAttachment) {
        const auto& d = *key.DepthStencilAttachment;
        h.Add(d.Format);
        h.Add(d.SampleCount);
        h.Add(d.DepthLoad);
        h.Add(d.DepthStore);
        h.Add(d.StencilLoad);
        h.Add(d.StencilStore);
        h.Add(d.Usage);
        h.Add(d.DepthResolve);
        h.Add(d.StencilResolve);
    }
    return h.ToHashCode();
}
size_t FramebufferKeyHashVulkan::operator()(const FramebufferKeyVulkan& key) const noexcept {
    HashCode h;
    h.Add(key.Layout.Hash);
    h.Add(key.Signature.Colors.size());
    for (auto f : key.Signature.Colors) h.Add(f);
    h.Add(key.Signature.DepthStencil.has_value());
    if (key.Signature.DepthStencil) h.Add(*key.Signature.DepthStencil);
    h.Add(key.Signature.Samples);
    h.Add(key.Formats.size());
    for (auto f : key.Formats) h.Add(f);
    h.Add(key.Views.size());
    for (auto id : key.Views) h.Add(id);
    h.Add(key.Attachments.size());
    for (const auto& attachment : key.Attachments) {
        h.Add(attachment.Flags);
        h.Add(attachment.Usage);
        h.Add(attachment.Width);
        h.Add(attachment.Height);
        h.Add(attachment.Layers);
    }
    h.Add(key.Width);
    h.Add(key.Height);
    h.Add(key.Layers);
    return h.ToHashCode();
}
VulkanRenderPassCache::VulkanRenderPassCache(DeviceVulkan* device, FramebufferModeVulkan mode) noexcept : _device(device), _mode(mode) {}
VulkanRenderPassCache::~VulkanRenderPassCache() noexcept { Clear(); }
uint64_t VulkanRenderPassCache::AllocateViewId() {
    std::lock_guard lock{_mutex};
    if (_nextViewId == std::numeric_limits<uint64_t>::max()) RADRAY_ABORT("Vulkan view identity exhausted");
    return _nextViewId++;
}
void VulkanRenderPassCache::PinViews(std::span<const uint64_t> views) {
    std::lock_guard lock{_mutex};
    for (auto id : views) ++_viewCommandUses[id];
}
void VulkanRenderPassCache::UnpinViews(std::span<const uint64_t> views) noexcept {
    std::lock_guard lock{_mutex};
    for (auto id : views) {
        const auto found = _viewCommandUses.find(id);
        if (found == _viewCommandUses.end() || !found->second) RADRAY_ABORT("invalid Vulkan attachment view use count");
        if (--found->second == 0) _viewCommandUses.erase(found);
    }
}
IntrusivePtr<NativeRenderPassVulkan> VulkanRenderPassCache::Acquire(const RenderPassExecutionKeyVulkan& key, std::string_view name) {
    std::lock_guard lock{_mutex};
    return AcquireLocked(key, name);
}
IntrusivePtr<NativeRenderPassVulkan> VulkanRenderPassCache::AcquireLocked(const RenderPassExecutionKeyVulkan& key, std::string_view name) {
    auto found = _passes.find(key);
    if (found == _passes.end()) {
        RADRAY_PROFILE_COUNTER_INC(_passMisses);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.PassMisses", static_cast<int64_t>(_passMisses));
        while (_passes.size() >= _budget.RenderPasses && !_idlePasses.empty()) ErasePass(_idlePasses.front());
        if (_passes.size() >= _budget.RenderPasses) return {};
        auto native = CreatePass(key);
        if (!native) return {};
        auto entry = make_unique<NativeRenderPassVulkan>();
        entry->Cache = this;
        entry->Key = key;
        entry->Native = native;
        found = _passes.emplace(key, std::move(entry)).first;
        RADRAY_PROFILE_COUNTER_INC(_passCreates);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.PassCreates", static_cast<int64_t>(_passCreates));
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.Passes", static_cast<int64_t>(_passes.size()));
    } else {
        RADRAY_PROFILE_COUNTER_INC(_passHits);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.PassHits", static_cast<int64_t>(_passHits));
    }
    auto* entry = found->second.get();
    if (!name.empty() && entry->Name.empty()) {
        entry->Name = name;
        _device->SetObjectName(entry->Name, entry->Native);
    }
    if (entry->Idle) {
        _idlePasses.erase(*entry->Idle);
        entry->Idle.reset();
    }
    ++entry->Uses;
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.PassEntries", static_cast<int64_t>(_passes.size()));
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.IdlePasses", static_cast<int64_t>(_idlePasses.size()));
    auto owner = IntrusivePtr<NativeRenderPassVulkan>::Adopt(entry);
    return owner;
}
IntrusivePtr<NativeFramebufferVulkan> VulkanRenderPassCache::Acquire(const FramebufferKeyVulkan& key, VkRenderPass pass, std::span<const VkImageView> views, std::string_view name) {
    std::lock_guard lock{_mutex};
    return AcquireLocked(key, pass, views, name);
}
IntrusivePtr<NativeFramebufferVulkan> VulkanRenderPassCache::AcquireLocked(const FramebufferKeyVulkan& key, VkRenderPass pass, std::span<const VkImageView> views, std::string_view name) {
    auto found = _framebuffers.find(key);
    if (found == _framebuffers.end()) {
        RADRAY_PROFILE_COUNTER_INC(_framebufferMisses);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.FramebufferMisses", static_cast<int64_t>(_framebufferMisses));
        while (_framebuffers.size() >= _budget.Framebuffers && !_idleFramebuffers.empty()) EraseFramebuffer(_idleFramebuffers.front());
        if (_framebuffers.size() >= _budget.Framebuffers) return {};
        RADRAY_PROFILE_SCOPE_N("VulkanRenderPassCache::CreateFramebuffer");
        VkFramebufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        info.renderPass = pass;
        info.attachmentCount = static_cast<uint32_t>(views.size());
        info.pAttachments = views.data();
        info.width = key.Width;
        info.height = key.Height;
        info.layers = key.Layers;
        vector<VkFormat> formats;
        vector<VkFramebufferAttachmentImageInfo> attachments;
        VkFramebufferAttachmentsCreateInfo attachmentInfo{};
        attachmentInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO;
        if (IsImageless()) {
            formats.reserve(key.Attachments.size());
            attachments.reserve(key.Attachments.size());
            for (size_t i = 0; i < key.Attachments.size(); ++i) {
                const auto& source = key.Attachments[i];
                formats.push_back(MapType(key.Formats[i]));
                attachments.push_back({VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO, nullptr,
                                       source.Flags, source.Usage, source.Width, source.Height, source.Layers,
                                       1, &formats.back()});
            }
            attachmentInfo.attachmentImageInfoCount = static_cast<uint32_t>(attachments.size());
            attachmentInfo.pAttachmentImageInfos = attachments.data();
            info.pNext = &attachmentInfo;
            info.flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT;
            info.pAttachments = nullptr;
        }
        VkFramebuffer native{};
        const auto result = _device->Ftb.vkCreateFramebuffer(_device->Device, &info, _device->GetAllocationCallbacks(), &native);
        if (result != VK_SUCCESS) {
            RADRAY_ERR_LOG("vkCreateFramebuffer failed: {}", result);
            return {};
        }
        auto entry = make_unique<NativeFramebufferVulkan>();
        entry->Cache = this;
        entry->Key = key;
        entry->Native = native;
        auto* ptr = entry.get();
        found = _framebuffers.emplace(key, std::move(entry)).first;
        RADRAY_PROFILE_COUNTER_INC(_framebufferCreates);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.FramebufferCreates", static_cast<int64_t>(_framebufferCreates));
        for (auto id : key.Views) _byView[id].insert(ptr);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.Framebuffers", static_cast<int64_t>(_framebuffers.size()));
    } else {
        RADRAY_PROFILE_COUNTER_INC(_framebufferHits);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.FramebufferHits", static_cast<int64_t>(_framebufferHits));
    }
    auto* entry = found->second.get();
    if (!name.empty() && entry->Name.empty()) {
        entry->Name = name;
        _device->SetObjectName(entry->Name, entry->Native);
    }
    if (entry->Idle) {
        _idleFramebuffers.erase(*entry->Idle);
        entry->Idle.reset();
    }
    ++entry->Uses;
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.FramebufferEntries", static_cast<int64_t>(_framebuffers.size()));
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.IdleFramebuffers", static_cast<int64_t>(_idleFramebuffers.size()));
    auto owner = IntrusivePtr<NativeFramebufferVulkan>::Adopt(entry);
    return owner;
}
std::pair<IntrusivePtr<NativeRenderPassVulkan>, IntrusivePtr<NativeFramebufferVulkan>> VulkanRenderPassCache::AcquireScope(
    const RenderPassExecutionKeyVulkan& pass, const FramebufferKeyVulkan& framebuffer,
    std::span<const VkImageView> views, std::span<const uint64_t> pins, std::string_view name) {
    std::lock_guard lock{_mutex};
    auto p = AcquireLocked(pass, name);
    if (!p) return {};
    auto f = AcquireLocked(framebuffer, p->Native, views, name);
    if (f)
        for (const auto id : pins) ++_viewCommandUses[id];
    return {std::move(p), std::move(f)};
}
void VulkanRenderPassCache::AddRef(NativeRenderPassVulkan* entry) noexcept {
    std::lock_guard lock{_mutex};
    ++entry->Uses;
}
void VulkanRenderPassCache::AddRef(NativeFramebufferVulkan* entry) noexcept {
    std::lock_guard lock{_mutex};
    ++entry->Uses;
}
void VulkanRenderPassCache::Release(NativeRenderPassVulkan* entry) noexcept {
    std::lock_guard lock{_mutex};
    if (!entry->Uses) RADRAY_ABORT("invalid render pass use count");
    if (--entry->Uses == 0) {
        _idlePasses.push_back(entry);
        entry->Idle = std::prev(_idlePasses.end());
    }
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.IdlePasses", static_cast<int64_t>(_idlePasses.size()));
    TrimLocked();
}
void VulkanRenderPassCache::Release(NativeFramebufferVulkan* entry) noexcept {
    std::lock_guard lock{_mutex};
    if (!entry->Uses) RADRAY_ABORT("invalid framebuffer use count");
    if (--entry->Uses == 0) {
        _idleFramebuffers.push_back(entry);
        entry->Idle = std::prev(_idleFramebuffers.end());
    }
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.IdleFramebuffers", static_cast<int64_t>(_idleFramebuffers.size()));
    TrimLocked();
}
void NativeRenderPassVulkan::Retain() noexcept { Cache->AddRef(this); }
void NativeRenderPassVulkan::Release() noexcept { Cache->Release(this); }
void NativeFramebufferVulkan::Retain() noexcept { Cache->AddRef(this); }
void NativeFramebufferVulkan::Release() noexcept { Cache->Release(this); }
void VulkanRenderPassCache::ErasePass(NativeRenderPassVulkan* entry) {
    if (entry->Uses) RADRAY_ABORT("cannot evict a pinned Vulkan render pass");
    if (entry->Idle) _idlePasses.erase(*entry->Idle);
    _device->DestroyNative(entry->Native, _device->Ftb.vkDestroyRenderPass);
    _passes.erase(entry->Key);
    RADRAY_PROFILE_COUNTER_INC(_passEvictions);
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.PassEvictions", static_cast<int64_t>(_passEvictions));
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.Passes", static_cast<int64_t>(_passes.size()));
}
void VulkanRenderPassCache::EraseFramebuffer(NativeFramebufferVulkan* entry) {
    if (entry->Uses) RADRAY_ABORT("cannot destroy a view with command framebuffer references");
    for (auto id : entry->Key.Views) {
        auto it = _byView.find(id);
        it->second.erase(entry);
        if (it->second.empty()) _byView.erase(it);
    }
    if (entry->Idle) _idleFramebuffers.erase(*entry->Idle);
    _device->DestroyNative(entry->Native, _device->Ftb.vkDestroyFramebuffer);
    _framebuffers.erase(entry->Key);
    RADRAY_PROFILE_COUNTER_INC(_framebufferEvictions);
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.FramebufferEvictions", static_cast<int64_t>(_framebufferEvictions));
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.RenderPassCache.Framebuffers", static_cast<int64_t>(_framebuffers.size()));
}
void VulkanRenderPassCache::InvalidateView(uint64_t id) {
    std::lock_guard lock{_mutex};
    if (_viewCommandUses.contains(id)) RADRAY_ABORT("Vulkan view destruction precedes command epoch completion");
    auto found = _byView.find(id);
    if (found == _byView.end()) return;
    for (auto* entry : found->second)
        if (entry->Uses) RADRAY_ABORT("Vulkan view destruction precedes command epoch completion");
    while ((found = _byView.find(id)) != _byView.end()) EraseFramebuffer(*found->second.begin());
}
void VulkanRenderPassCache::TrimLocked() {
    while (!_idleFramebuffers.empty() && (_idleFramebuffers.size() > _budget.IdleFramebuffers || _framebuffers.size() > _budget.Framebuffers)) EraseFramebuffer(_idleFramebuffers.front());
    while (!_idlePasses.empty() && (_idlePasses.size() > _budget.IdleRenderPasses || _passes.size() > _budget.RenderPasses)) ErasePass(_idlePasses.front());
}
void VulkanRenderPassCache::SetBudget(Budget budget) {
    std::lock_guard lock{_mutex};
    _budget = budget;
    TrimLocked();
}
void VulkanRenderPassCache::Trim() {
    std::lock_guard lock{_mutex};
    TrimLocked();
}
void VulkanRenderPassCache::Clear() {
    std::lock_guard lock{_mutex};
    if (!_viewCommandUses.empty() || _idlePasses.size() != _passes.size() || _idleFramebuffers.size() != _framebuffers.size()) RADRAY_ABORT("Vulkan device closes with command render pass/framebuffer pins");
    while (!_idleFramebuffers.empty()) EraseFramebuffer(_idleFramebuffers.front());
    while (!_idlePasses.empty()) ErasePass(_idlePasses.front());
}

VkRenderPass VulkanRenderPassCache::CreatePass(const RenderPassExecutionKeyVulkan& desc) {
    RADRAY_PROFILE_SCOPE_N("VulkanRenderPassCache::CreateRenderPass");
    if (desc.Layout.Description) return CreateNativeRenderPassVulkan(*_device, *desc.Layout.Description);
    if (desc.ColorAttachments.empty() && !desc.DepthStencilAttachment.has_value()) {
        RADRAY_ERR_LOG("vk render pass must have at least one attachment");
        return VK_NULL_HANDLE;
    }

    vector<VkAttachmentDescription2> attachments;
    vector<VkAttachmentReference2> colorReferences;
    attachments.reserve(desc.ColorAttachments.size() + (desc.DepthStencilAttachment.has_value() ? 1u : 0u));
    colorReferences.reserve(desc.ColorAttachments.size());
    for (const RenderPassColorAttachmentDescriptor& color : desc.ColorAttachments) {
        if (color.Format == TextureFormat::UNKNOWN || color.SampleCount == 0) {
            RADRAY_ERR_LOG("vk render pass has invalid color attachment format or sample count");
            return VK_NULL_HANDLE;
        }
        attachments.push_back(VkAttachmentDescription2{
            .sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2,
            .pNext = nullptr,
            .flags = 0,
            .format = MapType(color.Format),
            .samples = MapSampleCount(color.SampleCount),
            .loadOp = MapType(color.Load),
            .storeOp = MapType(color.Store),
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
        colorReferences.push_back(VkAttachmentReference2{
            .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2,
            .pNext = nullptr,
            .attachment = static_cast<uint32_t>(attachments.size() - 1),
            .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT});
    }

    VkAttachmentReference2 depthReference{};
    VkAttachmentDescriptionStencilLayout stencilDescription{};
    stencilDescription.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT;
    VkAttachmentReferenceStencilLayout stencilReference{};
    stencilReference.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT;
    if (desc.DepthStencilAttachment.has_value()) {
        const RenderPassDepthStencilAttachmentDescriptor& depth = desc.DepthStencilAttachment.value();
        if (!IsDepthStencilFormat(depth.Format) || depth.SampleCount == 0) {
            RADRAY_ERR_LOG("vk render pass has invalid depth attachment format or sample count");
            return VK_NULL_HANDLE;
        }
        const bool hasStencil = depth.Format == TextureFormat::D24_UNORM_S8_UINT ||
                                depth.Format == TextureFormat::D32_FLOAT_S8_UINT;
        if ((IsDepthReadOnly(depth.Usage) && (depth.DepthLoad != LoadAction::Load || depth.DepthStore != StoreAction::Store)) ||
            (hasStencil && IsStencilReadOnly(depth.Usage) && (depth.StencilLoad != LoadAction::Load || depth.StencilStore != StoreAction::Store))) {
            RADRAY_ERR_LOG("vk read-only depth/stencil attachment must preserve its contents");
            return VK_NULL_HANDLE;
        }
        const bool separate = _device->EnabledFeatures.Vulkan12.separateDepthStencilLayouts != 0;
        const VkImageLayout layout = separate ? TextureStateToLayout(IsDepthReadOnly(depth.Usage) ? TextureState::DepthRead : TextureState::DepthWrite, depth.Format, TextureAspect::Depth, true) : TextureViewUsageToLayout(depth.Usage);
        if (separate && hasStencil) {
            stencilDescription.stencilInitialLayout = stencilDescription.stencilFinalLayout = TextureStateToLayout(IsStencilReadOnly(depth.Usage) ? TextureState::DepthRead : TextureState::DepthWrite, depth.Format, TextureAspect::Stencil, true);
            stencilReference.stencilLayout = stencilDescription.stencilInitialLayout;
        }
        attachments.push_back(VkAttachmentDescription2{
            .sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2,
            .pNext = nullptr,
            .flags = 0,
            .format = MapType(depth.Format),
            .samples = MapSampleCount(depth.SampleCount),
            .loadOp = MapType(depth.DepthLoad),
            .storeOp = MapType(depth.DepthStore),
            .stencilLoadOp = hasStencil ? MapType(depth.StencilLoad) : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = hasStencil ? MapType(depth.StencilStore) : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = layout,
            .finalLayout = layout});
        depthReference = VkAttachmentReference2{
            .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2,
            .pNext = nullptr,
            .attachment = static_cast<uint32_t>(attachments.size() - 1),
            .layout = layout,
            .aspectMask = static_cast<VkImageAspectFlags>(GetTextureFormatAspects(depth.Format).value())};
        if (separate && hasStencil) {
            attachments.back().pNext = &stencilDescription;
            depthReference.pNext = &stencilReference;
        }
    }

    vector<VkAttachmentReference2> resolveReferences;
    bool hasColorResolve = false;
    for (const auto& color : desc.ColorAttachments) {
        VkAttachmentReference2 ref{VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, nullptr, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT};
        if (color.Resolve) {
            hasColorResolve = true;
            ref.attachment = static_cast<uint32_t>(attachments.size());
            attachments.push_back({VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, nullptr, 0, MapType(color.Format), VK_SAMPLE_COUNT_1_BIT,
                                   VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
        }
        resolveReferences.push_back(ref);
    }
    VkSubpassDescriptionDepthStencilResolve dsResolve{};
    dsResolve.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE;
    VkAttachmentReference2 dsResolveReference{};
    dsResolveReference.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
    VkAttachmentDescriptionStencilLayout resolveStencilDesc{};
    resolveStencilDesc.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT;
    VkAttachmentReferenceStencilLayout resolveStencilRef{};
    resolveStencilRef.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT;
    if (desc.DepthStencilAttachment && (desc.DepthStencilAttachment->DepthResolve != ResolveMode::None || desc.DepthStencilAttachment->StencilResolve != ResolveMode::None)) {
        const auto& ds = *desc.DepthStencilAttachment;
        const bool stencil = GetTextureFormatAspects(ds.Format).HasFlag(TextureAspect::Stencil);
        const bool separate = _device->EnabledFeatures.Vulkan12.separateDepthStencilLayouts != 0;
        const auto layout = TextureStateToLayout(TextureState::AttachmentResolveDestination, ds.Format, TextureAspect::Depth, separate);
        dsResolveReference.attachment = static_cast<uint32_t>(attachments.size());
        dsResolveReference.layout = layout;
        dsResolveReference.aspectMask = GetTextureFormatAspects(ds.Format).value();
        attachments.push_back({VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, nullptr, 0, MapType(ds.Format), VK_SAMPLE_COUNT_1_BIT,
                               VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                               stencil ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                               stencil ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE, layout, layout});
        if (separate && stencil) {
            resolveStencilDesc.stencilInitialLayout = resolveStencilDesc.stencilFinalLayout = VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;
            resolveStencilRef.stencilLayout = VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;
            attachments.back().pNext = &resolveStencilDesc;
            dsResolveReference.pNext = &resolveStencilRef;
        }
        dsResolve.depthResolveMode = static_cast<VkResolveModeFlagBits>(ds.DepthResolve);
        dsResolve.stencilResolveMode = static_cast<VkResolveModeFlagBits>(ds.StencilResolve);
        dsResolve.pDepthStencilResolveAttachment = &dsResolveReference;
    }
    VkSubpassDescription2 subpass{};
    subpass.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
    subpass.pNext = dsResolve.pDepthStencilResolveAttachment ? &dsResolve : nullptr;
    subpass.pResolveAttachments = hasColorResolve ? resolveReferences.data() : nullptr;
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = static_cast<uint32_t>(colorReferences.size());
    subpass.pColorAttachments = colorReferences.empty() ? nullptr : colorReferences.data();
    subpass.pDepthStencilAttachment = desc.DepthStencilAttachment.has_value() ? &depthReference : nullptr;

    VkRenderPassCreateInfo2 info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
    info.attachmentCount = static_cast<uint32_t>(attachments.size());
    info.pAttachments = attachments.data();
    info.subpassCount = 1;
    info.pSubpasses = &subpass;

    VkRenderPass pass = VK_NULL_HANDLE;
    if (auto vr = _device->Ftb.vkCreateRenderPass2(_device->Device, &info, _device->GetAllocationCallbacks(), &pass);
        vr != VK_SUCCESS) {
        RADRAY_ERR_LOG("vkCreateRenderPass2 failed: {}", vr);
        return VK_NULL_HANDLE;
    }
    return pass;
}

DeviceVulkan::DeviceVulkan(
    InstanceVulkanImpl* instance,
    VkPhysicalDevice physicalDevice,
    VkDevice device) noexcept
    : Instance(instance),
      PhysicalDevice(physicalDevice),
      Device(device),
      RenderPassCache(make_unique<VulkanRenderPassCache>(this)),
      DescriptorSetAllocator(this) {}

DeviceVulkan::~DeviceVulkan() noexcept {
    this->DestroyImpl();
}

// == Device: queue / cmdbuffer / fence / query / swapchain ==

bool DeviceVulkan::IsValid() const noexcept {
    return Device != VK_NULL_HANDLE && Vma != nullptr;
}

void DeviceVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

VkImageUsageFlags TextureUsageFlagsVulkan(TextureUses usage) noexcept {
    VkImageUsageFlags result = 0;
    if (usage.HasFlag(TextureUse::CopySource)) result |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (usage.HasFlag(TextureUse::CopyDestination)) result |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (usage.HasFlag(TextureUse::Resource)) result |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (usage.HasFlag(TextureUse::RenderTarget)) result |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (usage & (TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite)) result |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (usage.HasFlag(TextureUse::UnorderedAccess)) result |= VK_IMAGE_USAGE_STORAGE_BIT;
    return result;
}

AttachmentResolveSupport DeviceVulkan::QueryAttachmentResolveSupport(TextureFormat format, uint32_t samples) const noexcept {
    if (samples <= 1 || (samples & (samples - 1))) return {};
    const bool depth = IsDepthStencilFormat(format);
    const auto support = QueryTextureSupport({TextureDimension::Dim2D, format, depth ? TextureUse::DepthStencilWrite : TextureUse::RenderTarget});
    if (!support.Supported || !(support.SampleCounts.value() & samples) || !support.SampleCounts.HasFlag(SampleCount::X1)) return {};
    AttachmentResolveSupport result;
    if (!depth)
        result.ColorAverage = !IsUintFormat(format) && !IsSintFormat(format);
    else {
        const auto& props = ExtProperties.Vulkan12;
        result.DepthModes = ResolveModes{props.supportedDepthResolveModes};
        if (GetTextureFormatAspects(format).HasFlag(TextureAspect::Stencil)) result.StencilModes = ResolveModes{props.supportedStencilResolveModes};
        result.IndependentResolve = props.independentResolve != 0;
        result.IndependentResolveNone = props.independentResolveNone != 0;
    }
    return result;
}

TextureSupport DeviceVulkan::QueryTextureSupport(const TextureSupportQuery& query) const noexcept {
    return QueryTextureSupport(query, 0);
}

bool ValidTextureUsageVulkan(const TextureSupportQuery& query, VkImageUsageFlags extra) noexcept {
    constexpr VkImageUsageFlags input = VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    constexpr VkImageUsageFlags transient = VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    if ((extra & ~(input | transient)) || !AreTexturePropertiesCompatible(query)) return false;
    if (!query.Usage && !(extra & input)) return false;
    if ((extra & input) && IsBlockCompressedFormat(query.Format)) return false;
    constexpr auto attachments = TextureUse::RenderTarget | TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite;
    return !(extra & transient) || !(query.Usage & ~attachments);
}

TextureSupport QueryTextureSupportVulkan(Device& device, const TextureSupportQuery& query, VkImageUsageFlags extra) noexcept {
    if (device.GetBackend() != GpuBackend::Vulkan || device.IsDeviceLost()) return {};
    auto* native = dynamic_cast<DeviceVulkan*>(detail::UnwrapValidationObject(&device).Get());
    return native ? native->QueryTextureSupport(query, extra) : TextureSupport{};
}

Nullable<unique_ptr<Texture>> CreateTextureVulkan(Device& device, const TextureDescriptor& desc, VkImageUsageFlags extra) noexcept {
    if (device.GetBackend() != GpuBackend::Vulkan || device.IsDeviceLost()) return nullptr;
    if (!extra) return device.CreateTexture(desc);
    if (auto* native = dynamic_cast<DeviceVulkan*>(&device)) return native->CreateTexture(desc, extra);
    return detail::CreateValidationTextureVulkan(device, desc, extra);
}

VkImageUsageFlags GetTextureUsageVulkan(Texture& texture) noexcept {
    const auto* image = dynamic_cast<ImageVulkan*>(detail::UnwrapValidationObject(&texture).Get());
    return image && image->IsValid() ? image->NativeUsage : 0;
}

VkImageUsageFlags GetViewUsageVulkan(TextureView& view) noexcept {
    const auto* native = dynamic_cast<ImageViewVulkan*>(detail::UnwrapValidationObject(&view).Get());
    return native && native->IsValid() ? native->NativeUsage : 0;
}

VkImageLayout GetInputLayoutVulkan(TextureView& view) noexcept {
    const auto* native = dynamic_cast<ImageViewVulkan*>(detail::UnwrapValidationObject(&view).Get());
    return native && native->IsValid() ? native->InputLayout : VK_IMAGE_LAYOUT_UNDEFINED;
}

TextureSupport DeviceVulkan::QueryTextureSupport(const TextureSupportQuery& query, VkImageUsageFlags extra) const noexcept {
    if (IsDeviceLost() || !ValidTextureUsageVulkan(query, extra)) return {};
    if (IsBlockCompressedFormat(query.Format) && !EnabledFeatures.Core.textureCompressionBC) return {};
    VkPhysicalDeviceImageFormatInfo2 info{};
    info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
    info.format = MapType(query.Format);
    info.type = MapType(query.Dimension);
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = TextureUsageFlagsVulkan(query.Usage) | extra;
    info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (query.Dimension == TextureDimension::Dim3D && query.Usage.HasFlag(TextureUse::RenderTarget)) info.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    if (query.Dimension == TextureDimension::Cube || query.Dimension == TextureDimension::CubeArray) info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    VkImageFormatProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    const VkResult status = vkGetPhysicalDeviceImageFormatProperties2(PhysicalDevice, &info, &properties);
    if (status != VK_SUCCESS) return {};
    VkFormatProperties2 format{};
    format.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    vkGetPhysicalDeviceFormatProperties2(PhysicalDevice, info.format, &format);
    const auto flags = format.formatProperties.optimalTilingFeatures;
    const auto& limits = properties.imageFormatProperties;
    TextureSupport result{};
    result.SampleCounts = SampleCountMask{limits.sampleCounts & uint32_t{31}};
    if (query.Usage.HasFlag(TextureUse::UnorderedAccess) ||
        (query.Dimension != TextureDimension::Dim2D && query.Dimension != TextureDimension::Dim2DArray)) {
        result.SampleCounts &= SampleCount::X1;
    }
    result.Supported = bool(result.SampleCounts);
    result.LinearFiltering = (flags & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    result.MinMaxFiltering = EnabledFeatures.Vulkan12.samplerFilterMinmax && (flags & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT) != 0;
    result.Blending = (flags & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
    result.MaxWidth = limits.maxExtent.width;
    result.MaxHeight = limits.maxExtent.height;
    result.MaxDepth = limits.maxExtent.depth;
    result.MaxArrayLayers = limits.maxArrayLayers;
    result.MaxMipLevels = limits.maxMipLevels;
    result.MaxResourceSize = limits.maxResourceSize;
    return result;
}

Nullable<CommandQueue*> DeviceVulkan::GetCommandQueue(QueueType type, uint32_t slot) noexcept {
    auto index = static_cast<std::underlying_type_t<QueueType>>(type);
    if (index >= static_cast<std::underlying_type_t<QueueType>>(QueueType::MAX_COUNT)) {
        return nullptr;
    }
    auto& queues = Queues[index];
    if (slot >= queues.size()) {
        return nullptr;
    }
    return queues[slot].get();
}

Nullable<unique_ptr<CommandAllocator>> DeviceVulkan::CreateCommandAllocator(CommandQueue* queue_) noexcept {
    if (IsDeviceLost()) return nullptr;
    Nullable<QueueVulkan*> queue = static_cast<QueueVulkan*>(queue_);
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.pNext = nullptr;
    poolInfo.flags = 0;
    poolInfo.queueFamilyIndex = queue->Family.Family;
    VkCommandPool pool{VK_NULL_HANDLE};
    if (auto vr = Ftb.vkCreateCommandPool(Device, &poolInfo, this->GetAllocationCallbacks(), &pool);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateCommandAllocator")) RADRAY_ERR_LOG("vkCreateCommandPool failed: {}", vr);
        return nullptr;
    }
    return make_unique<CommandAllocatorVulkan>(this, queue.Get(), pool);
}

Nullable<unique_ptr<CommandBuffer>> DeviceVulkan::CreateCommandBuffer(CommandAllocator* allocator) noexcept {
    if (IsDeviceLost()) return nullptr;
    Nullable<CommandAllocatorVulkan*> cmdPool = static_cast<CommandAllocatorVulkan*>(allocator);
    VkCommandBufferAllocateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    bufferInfo.pNext = nullptr;
    bufferInfo.commandPool = cmdPool->CmdPool;
    bufferInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    bufferInfo.commandBufferCount = 1;
    VkCommandBuffer cmdBuf{VK_NULL_HANDLE};
    if (auto vr = Ftb.vkAllocateCommandBuffers(Device, &bufferInfo, &cmdBuf);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateCommandBuffer")) RADRAY_ERR_LOG("vkAllocateCommandBuffers failed: {}", vr);
        return nullptr;
    }
    return make_unique<CommandBufferVulkan>(this, cmdPool->Queue, cmdPool.Get(), cmdBuf);
}

Nullable<DeviceExtension*> DeviceVulkan::QueryExtension(std::string_view name) noexcept {
    if (!IsValid() || IsDeviceLost()) return nullptr;
    std::lock_guard lock{_extensionMutex};
#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_PLATFORM_LINUX)
    if (name == ExternalResourceExtension::ExtensionName()) {
        if (!_externalResourceExtension) _externalResourceExtension = make_unique<ExternalResourceVulkan>(this);
        return _externalResourceExtension.get();
    }
#endif
    if (name == LowLatencyExtension::ExtensionName() && LowLatency) {
        if (!_lowLatency) _lowLatency = make_unique<LowLatencyVulkan>(this);
        return _lowLatency.get();
    }
    if (name == SwapChainExtension::ExtensionName() && HasSwapChain) {
        if (!_swapChainExtension) _swapChainExtension = make_unique<SwapChainExtensionVulkan>(this);
        return _swapChainExtension.get();
    }
    return nullptr;
}

Nullable<unique_ptr<Fence>> DeviceVulkan::CreateFence() noexcept {
    if (IsDeviceLost()) return nullptr;
    unique_ptr<FenceVulkan> result;
    if (EnabledFeatures.Vulkan12.timelineSemaphore) {
        auto timeline = this->CreateTimelineSemaphore(0);
        if (timeline.HasValue()) {
            result = make_unique<FenceVulkan>(this, timeline.Release());
        }
    } else {
        RADRAY_ABORT("vulkan unsupport timelineSemaphore");
    }
    return result;
}

Nullable<unique_ptr<QueryPool>> DeviceVulkan::CreateQueryPool(const QueryPoolDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    VkQueryPoolCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    createInfo.pNext = nullptr;
    createInfo.flags = 0;
    createInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    createInfo.queryCount = desc.Count;
    createInfo.pipelineStatistics = 0;

    VkQueryPool pool{VK_NULL_HANDLE};
    if (auto vr = Ftb.vkCreateQueryPool(Device, &createInfo, this->GetAllocationCallbacks(), &pool);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateQueryPool")) RADRAY_ERR_LOG("vkCreateQueryPool failed: {}", vr);
        return nullptr;
    }

    auto result = make_unique<QueryPoolVulkan>(this, pool, desc.Type, desc.Count);
    if (!desc.DebugName.empty()) {
        result->SetDebugName(desc.DebugName);
    }
    return result;
}

Nullable<unique_ptr<VulkanBinarySemaphore>> DeviceVulkan::CreateVulkanBinarySemaphore() noexcept {
    if (IsDeviceLost()) return nullptr;
    auto native = CreateLegacySemaphore(0);
    if (!native) return nullptr;
    return make_unique<VulkanBinarySemaphoreVulkan>(native.Release());
}

// == Device: buffer / texture / texture view ==

Nullable<unique_ptr<Buffer>> DeviceVulkan::CreateBuffer(const BufferDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    if (!IsBufferMemoryUsageValid(desc)) {
        RADRAY_ERR_LOG("CreateBuffer: invalid memory, mapping usage or hints");
        return nullptr;
    }
    const uint64_t logicalSize = desc.Size;
    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.pNext = nullptr;
    bufInfo.flags = 0;
    uint64_t allocSize = desc.Size;
    if (desc.Usage.HasFlag(BufferUse::CBuffer)) {
        const uint64_t align = std::max<uint64_t>(1, Capabilities.Limits.CBufferOffsetAlignment);
        allocSize = Align(allocSize, align);
    }
    bufInfo.size = allocSize;
    bufInfo.usage = 0;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    bufInfo.queueFamilyIndexCount = 0;
    bufInfo.pQueueFamilyIndices = nullptr;
    if (desc.Usage.HasFlag(BufferUse::CopySource)) {
        bufInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    }
    if (desc.Usage.HasFlag(BufferUse::CopyDestination)) {
        bufInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    }
    if (desc.Usage.HasFlag(BufferUse::Index)) {
        bufInfo.usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    }
    if (desc.Usage.HasFlag(BufferUse::Vertex)) {
        bufInfo.usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    }
    if (desc.Usage.HasFlag(BufferUse::CBuffer)) {
        bufInfo.usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    }
    if (desc.Usage.HasFlag(BufferUse::Resource)) {
        bufInfo.usage |= VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    }
    if (desc.Usage.HasFlag(BufferUse::UnorderedAccess)) {
        bufInfo.usage |= VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    }
    if (desc.Usage.HasFlag(BufferUse::Indirect)) {
        bufInfo.usage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    }
    VmaAllocationCreateInfo vmaInfo{};
    vmaInfo.flags = 0;
    if (desc.Hints.HasFlag(ResourceHint::Dedicated)) {
        vmaInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }
    if (desc.Memory == MemoryType::DeviceUpload && !Capabilities.Memory.HostVisibleDeviceLocalBytes) return nullptr;
    const auto arch = Capabilities.Memory.Architecture;
    const bool uma = arch == MemoryArchitecture::IntegratedUMA || arch == MemoryArchitecture::CacheCoherentUMA;
    if (desc.Memory == MemoryType::DeviceLocal) {
        vmaInfo.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        // With no host access requested, equally ranked types use Vulkan's order: pure DEVICE_LOCAL precedes its host-visible supersets.
    } else {
        vmaInfo.flags |= VMA_ALLOCATION_CREATE_MAPPED_BIT;
        vmaInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        if (desc.Memory == MemoryType::DeviceUpload || uma) {
            vmaInfo.requiredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        } else {
            if (!HostOnlyMemoryTypeBits) return nullptr;
            vmaInfo.memoryTypeBits = HostOnlyMemoryTypeBits;
        }
        if (desc.Memory == MemoryType::HostReadBack || arch == MemoryArchitecture::CacheCoherentUMA) {
            vmaInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            if (arch == MemoryArchitecture::CacheCoherentUMA) vmaInfo.preferredFlags |= VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        } else {
            vmaInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        }
    }
    if (!bufInfo.usage) bufInfo.usage = desc.Memory == MemoryType::HostReadBack ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    vmaInfo.usage = MapType(desc.Memory);
    VkBuffer vkBuf = VK_NULL_HANDLE;
    VmaAllocation vmaAlloc = VK_NULL_HANDLE;
    VmaAllocationInfo vmaAllocInfo{};
    const auto vr = vmaCreateBuffer(Vma->Vma, &bufInfo, &vmaInfo, &vkBuf, &vmaAlloc, &vmaAllocInfo);
    if (vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateBuffer")) RADRAY_ERR_LOG("vmaCreateBuffer failed: {}", vr);
        return nullptr;
    }
    auto result = make_unique<BufferVulkan>(this, vkBuf, vmaAlloc, vmaAllocInfo);
    if (desc.Memory != MemoryType::DeviceLocal && !vmaAllocInfo.pMappedData) {
        RADRAY_ERR_LOG("CreateBuffer: host-visible allocation has no mapped address");
        return nullptr;
    }
    result->ReqSize = bufInfo.size;
    result->ReqSizeLogical = logicalSize;
    result->Memory = desc.Memory;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints;
    return result;
}

Nullable<unique_ptr<Texture>> DeviceVulkan::CreateTexture(const TextureDescriptor& desc) noexcept {
    return CreateTexture(desc, 0);
}

Nullable<unique_ptr<Texture>> DeviceVulkan::CreateTexture(const TextureDescriptor& desc, VkImageUsageFlags extra) noexcept {
    const TextureSupportQuery query{desc.Dim, desc.Format, desc.Usage};
    if (IsDeviceLost() || desc.Memory != MemoryType::DeviceLocal || !ValidTextureUsageVulkan(query, extra)) return nullptr;
    if (extra && !ValidateTextureAllocation(desc, GetCapabilities(), QueryTextureSupport(query, extra)).first) return nullptr;
    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.pNext = nullptr;
    imgInfo.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    imgInfo.imageType = MapType(desc.Dim);
    imgInfo.format = MapType(desc.Format);
    imgInfo.extent.width = static_cast<uint32_t>(desc.Width);
    imgInfo.extent.height = static_cast<uint32_t>(desc.Height);
    // 仅 3D 纹理把 DepthOrArraySize 当作 extent.depth；2D/2DArray/Cube 等映射到 VK_IMAGE_TYPE_2D，
    // 其 extent.depth 必须为 1，层数只通过 arrayLayers 表达（否则触发 VUID-VkImageCreateInfo-extent-02254）。
    if (desc.Dim == TextureDimension::Dim3D) {
        imgInfo.extent.depth = static_cast<uint32_t>(desc.DepthOrArraySize);
        if (desc.Usage.HasFlag(TextureUse::RenderTarget)) imgInfo.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    } else {
        imgInfo.extent.depth = 1;
    }
    imgInfo.mipLevels = desc.MipLevels;
    if (desc.Dim == TextureDimension::Dim1D || desc.Dim == TextureDimension::Dim3D) {
        imgInfo.arrayLayers = 1;
    } else {
        imgInfo.arrayLayers = desc.DepthOrArraySize;
    }
    imgInfo.samples = MapSampleCount(desc.SampleCount);
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = TextureUsageFlagsVulkan(desc.Usage) | extra;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.queueFamilyIndexCount = 0;
    imgInfo.pQueueFamilyIndices = nullptr;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (desc.Dim == TextureDimension::Cube || desc.Dim == TextureDimension::CubeArray) {
        imgInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    VmaAllocationCreateInfo vmaInfo{};
    vmaInfo.flags = 0;
    if (desc.Hints.HasFlag(ResourceHint::Dedicated)) {
        vmaInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }
    vmaInfo.usage = MapType(desc.Memory);
    vmaInfo.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    vmaInfo.preferredFlags = (extra & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) ? VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT : 0;
    vmaInfo.memoryTypeBits = 0;
    vmaInfo.pool = VK_NULL_HANDLE;
    vmaInfo.pUserData = nullptr;
    vmaInfo.priority = 0;
    VkImage vkImg = VK_NULL_HANDLE;
    VmaAllocation vmaAlloc = VK_NULL_HANDLE;
    VmaAllocationInfo vmaAllocInfo{};
    if (auto vr = vmaCreateImage(Vma->Vma, &imgInfo, &vmaInfo, &vkImg, &vmaAlloc, &vmaAllocInfo);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateTexture")) RADRAY_ERR_LOG("vmaCreateImage failed: {}", vr);
        return nullptr;
    }
    auto result = make_unique<ImageVulkan>(this, vkImg, vmaAlloc, vmaAllocInfo);
    result->RawFormat = imgInfo.format;
    result->CreateFlags = imgInfo.flags;
    result->NativeUsage = imgInfo.usage;
    result->Dim = desc.Dim;
    result->Width = desc.Width;
    result->Height = desc.Height;
    result->DepthOrArraySize = desc.DepthOrArraySize;
    result->MipLevels = desc.MipLevels;
    result->SampleCount = desc.SampleCount;
    result->Format = desc.Format;
    result->Memory = desc.Memory;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints;
    return result;
}

std::pair<bool, string> DeviceVulkan::ValidateTextureView(const TextureViewDescriptor& desc, bool input) const {
    const auto* image = static_cast<const ImageVulkan*>(desc.Target);
    if (!(image->CreateFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)
            ? image->RawFormat != MapType(desc.Format)
            : !AreViewFormatsCompatibleVulkan(image->Format, desc.Format, image->CreateFlags))
        return {false, "Vulkan image and view formats are not compatible with the image creation flags"};
    const auto usage = input ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : MapImageViewUsageVulkan(desc.Usage);
    if (!usage || (image->NativeUsage & usage) != usage)
        return {false, "Vulkan image was not created with the requested view usage"};
    if (desc.Dim == TextureDimension::CubeArray && !EnabledFeatures.Core.imageCubeArray)
        return {false, "Vulkan imageCubeArray is not enabled"};
    const auto range = ResolveSubresourceRange(image->GetDesc(), desc.Range);
    if (desc.Usage != TextureViewUsage::Resource && range.MipLevelCount != 1)
        return {false, "Vulkan attachment and storage views must select one mip level"};
    if (desc.Usage == TextureViewUsage::RenderTarget && IsDepthStencilFormat(desc.Format))
        return {false, "Vulkan color attachment view requires a color format"};
    VkFormatFeatureFlags required{};
    if (input)
        required = IsDepthStencilFormat(desc.Format) ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    else
        switch (desc.Usage) {
            case TextureViewUsage::Resource: required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT; break;
            case TextureViewUsage::UnorderedAccess: required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT; break;
            case TextureViewUsage::RenderTarget: required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT; break;
            case TextureViewUsage::DepthRead:
            case TextureViewUsage::DepthReadStencilWrite:
            case TextureViewUsage::DepthWriteStencilRead:
            case TextureViewUsage::DepthWrite: required = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT; break;
            case TextureViewUsage::UNKNOWN: return {false, "Vulkan view usage is invalid"};
        }
    VkFormatProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    vkGetPhysicalDeviceFormatProperties2(PhysicalDevice, MapType(desc.Format), &properties);
    if ((properties.formatProperties.optimalTilingFeatures & required) != required)
        return {false, "Vulkan view format does not support the requested usage"};
    return {true, {}};
}

Nullable<unique_ptr<TextureView>> DeviceVulkan::CreateTextureView(const TextureViewDescriptor& desc) noexcept {
    return CreateTextureView(desc, VK_IMAGE_LAYOUT_UNDEFINED);
}

Nullable<unique_ptr<TextureView>> DeviceVulkan::CreateTextureView(const TextureViewDescriptor& desc, VkImageLayout inputLayout) noexcept {
    if (IsDeviceLost() || !desc.Target) return nullptr;
    auto* image = dynamic_cast<ImageVulkan*>(desc.Target);
    if (!image || !image->IsValid() || image->Device != this) return nullptr;
    const bool input = inputLayout != VK_IMAGE_LAYOUT_UNDEFINED;
    auto requestedRange = desc.Range;
    if ((desc.Dim == TextureDimension::Dim1D || desc.Dim == TextureDimension::Dim2D || desc.Dim == TextureDimension::Dim3D) && requestedRange.ArrayLayerCount == SubresourceRange::All) requestedRange.ArrayLayerCount = 1;
    if (input) {
        const auto range = NormalizeSubresourceRange(image->GetDesc(), requestedRange);
        if (!range || range->MipLevelCount != 1 || (desc.Dim != TextureDimension::Dim2D && desc.Dim != TextureDimension::Dim2DArray) ||
            (desc.Dim == TextureDimension::Dim2D && range->ArrayLayerCount != 1) || MapType(image->GetDesc().Dim) != VK_IMAGE_TYPE_2D ||
            !SupportsLayoutVulkan(inputLayout, image->NativeUsage, range->Aspects, EnabledFeatures.Vulkan12.separateDepthStencilLayouts) ||
            !ValidateTextureView(desc, true).first) return nullptr;
    } else if (!MapImageViewUsageVulkan(desc.Usage)) {
        return nullptr;
    }
    if (!requestedRange.Aspects && desc.Usage == TextureViewUsage::Resource && IsDepthStencilFormat(image->Format)) requestedRange.Aspects = TextureAspect::Depth;
    const auto range = ResolveSubresourceRange(image->GetDesc(), requestedRange);
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, nullptr, input ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : MapImageViewUsageVulkan(desc.Usage)};
    // Framebuffer validation checks the view usage for the initial/final
    // layouts as well as for the roles used by subpasses.
    if (desc.Usage == TextureViewUsage::RenderTarget || IsDepthStencilViewUsage(desc.Usage) || input) {
        constexpr auto boundary = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        usage.usage |= image->NativeUsage & boundary;
        if (input)
            usage.usage |= image->NativeUsage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    }
    VkImageViewCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    createInfo.pNext = &usage;
    createInfo.flags = 0;
    createInfo.image = image->Image;
    createInfo.viewType = MapViewType(desc.Dim);
    createInfo.format = MapType(desc.Format);
    createInfo.components = VkComponentMapping{
        VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_G,
        VK_COMPONENT_SWIZZLE_B,
        VK_COMPONENT_SWIZZLE_A};
    createInfo.subresourceRange = {
        static_cast<VkImageAspectFlags>(range.Aspects.value()),
        desc.Range.BaseMipLevel,
        desc.Range.MipLevelCount == SubresourceRange::All ? VK_REMAINING_MIP_LEVELS : desc.Range.MipLevelCount,
        range.BaseArrayLayer,
        range.ArrayLayerCount};
    if (desc.Dim == TextureDimension::Dim3D && desc.Usage == TextureViewUsage::RenderTarget) {
        createInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        createInfo.subresourceRange.layerCount = std::max(1u, image->DepthOrArraySize >> range.BaseMipLevel);
    }
    VkImageView imageView = VK_NULL_HANDLE;
    if (auto vr = Ftb.vkCreateImageView(Device, &createInfo, this->GetAllocationCallbacks(), &imageView);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateTextureView")) RADRAY_ERR_LOG("vkCreateImageView failed: {}", vr);
        return nullptr;
    }
    auto result = make_unique<ImageViewVulkan>(this, image, imageView);
    result->Mdesc = desc;
    result->Mdesc.Range = range;
    result->NativeRange = range;
    result->NativeRange.ArrayLayerCount = createInfo.subresourceRange.layerCount;
    result->RawFormat = createInfo.format;
    result->NativeUsage = usage.usage;
    result->InputLayout = inputLayout;
    return result;
}

// == Device: shader 与布局映射校验 ==

Nullable<unique_ptr<Shader>> DeviceVulkan::CreateShader(const ShaderDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    static_assert(sizeof(uint32_t) == (sizeof(byte) * 4), "byte size mismatch");
    size_t realSize = desc.Source.size();
    vector<uint32_t> alignedCode;
    const uint32_t* code = reinterpret_cast<const uint32_t*>(desc.Source.data());
    if (reinterpret_cast<uintptr_t>(desc.Source.data()) % alignof(uint32_t)) {
        alignedCode.resize(realSize / sizeof(uint32_t));
        std::memcpy(alignedCode.data(), desc.Source.data(), realSize);
        code = alignedCode.data();
    }
    VkShaderModuleCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    createInfo.pNext = nullptr;
    createInfo.flags = 0;
    createInfo.codeSize = realSize;
    createInfo.pCode = code;
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    if (auto vr = Ftb.vkCreateShaderModule(Device, &createInfo, this->GetAllocationCallbacks(), &shaderModule);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateShader")) RADRAY_ERR_LOG("vkCreateShaderModule failed: {}", vr);
        return nullptr;
    }
    return make_unique<ShaderModuleVulkan>(this, shaderModule, desc.Stages);
}

static std::optional<VkDescriptorType> MapPipelineLayoutDescriptorTypeVulkan(
    BindingKind kind,
    VulkanBufferDescriptorPlacement placement) noexcept {
    const bool dynamic = placement == VulkanBufferDescriptorPlacement::Dynamic;
    switch (kind) {
        case BindingKind::CBuffer:
            if (dynamic) {
                return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            }
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case BindingKind::StructuredBuffer:
        case BindingKind::RWStructuredBuffer:
        case BindingKind::RawBuffer:
        case BindingKind::RWRawBuffer:
            if (dynamic) {
                return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
            }
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case BindingKind::TypedBuffer:
            if (dynamic) {
                return std::nullopt;
            }
            return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        case BindingKind::RWTypedBuffer:
            if (dynamic) {
                return std::nullopt;
            }
            return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        case BindingKind::Texture:
            if (dynamic) {
                return std::nullopt;
            }
            return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case BindingKind::RWTexture:
            if (dynamic) {
                return std::nullopt;
            }
            return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case BindingKind::Sampler:
            if (dynamic) {
                return std::nullopt;
            }
            return VK_DESCRIPTOR_TYPE_SAMPLER;
    }
    return std::nullopt;
}

// == Device: pipeline layout and parameter set ==

Nullable<unique_ptr<SamplerVulkan>> DeviceVulkan::CreateSamplerInternal(const SamplerDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    const auto& limits = Properties.limits;
    if (desc.MipLodBias < Capabilities.Limits.MinSamplerLodBias || desc.MipLodBias > Capabilities.Limits.MaxSamplerLodBias ||
        (desc.AnisotropyClamp > 1 && (!EnabledFeatures.Core.samplerAnisotropy || desc.AnisotropyClamp > limits.maxSamplerAnisotropy)) ||
        (desc.Reduction != SamplerReductionMode::WeightedAverage && (!EnabledFeatures.Vulkan12.samplerFilterMinmax || desc.Compare)) ||
        ((desc.AddressS == AddressMode::MirrorClampToEdge || desc.AddressT == AddressMode::MirrorClampToEdge || desc.AddressR == AddressMode::MirrorClampToEdge) && !EnabledFeatures.Vulkan12.samplerMirrorClampToEdge)) {
        RADRAY_ERR_LOG("sampler exceeds Vulkan device capabilities");
        return nullptr;
    }
    VkSamplerCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter = MapTypeFilter(desc.MagFilter);
    info.minFilter = MapTypeFilter(desc.MinFilter);
    info.mipmapMode = MapTypeMipmapMode(desc.MipmapFilter);
    info.addressModeU = MapType(desc.AddressS);
    info.addressModeV = MapType(desc.AddressT);
    info.addressModeW = MapType(desc.AddressR);
    info.mipLodBias = desc.MipLodBias;
    info.anisotropyEnable = desc.AnisotropyClamp > 1;
    info.maxAnisotropy = static_cast<float>(std::max(1u, desc.AnisotropyClamp));
    info.compareEnable = desc.Compare.has_value();
    info.compareOp = desc.Compare ? MapType(*desc.Compare) : VK_COMPARE_OP_NEVER;
    info.minLod = desc.LodMin;
    info.maxLod = desc.LodMax;
    info.borderColor = static_cast<VkBorderColor>(desc.BorderColor);
    info.unnormalizedCoordinates = desc.UnnormalizedCoordinates;
    VkSamplerReductionModeCreateInfo reduction{};
    reduction.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO;
    reduction.reductionMode = static_cast<VkSamplerReductionMode>(desc.Reduction);
    if (desc.Reduction != SamplerReductionMode::WeightedAverage) info.pNext = &reduction;
    VkSampler sampler = VK_NULL_HANDLE;
    const auto vr = Ftb.vkCreateSampler(Device, &info, GetAllocationCallbacks(), &sampler);
    if (vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateSamplerInternal")) RADRAY_ERR_LOG("vkCreateSampler failed: {}", vr);
        return nullptr;
    }
    return make_unique<SamplerVulkan>(this, sampler);
}

Nullable<unique_ptr<BindingGroupLayout>> DeviceVulkan::CreateBindingGroupLayout(const BindingGroupLayoutDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    auto result = make_unique<BindingGroupLayoutVulkan>();
    result->Device = this;
    result->Bindings.assign(desc.Bindings.begin(), desc.Bindings.end());
    for (const auto& binding : result->Bindings) {
        if (!binding.Vulkan || !binding.Count) {
            RADRAY_ERR_LOG("Vulkan binding mapping is missing or empty");
            return nullptr;
        }
    }
    std::sort(result->Bindings.begin(), result->Bindings.end(), [](const auto& a, const auto& b) { return a.Vulkan->Binding < b.Vulkan->Binding; });
    if (!result->Bindings.empty()) result->Set = result->Bindings.front().Vulkan->Set;
    vector<VkDescriptorSetLayoutBinding> native;
    vector<VkSampler> samplers;
    samplers.reserve(result->Bindings.size());
    size_t texelOffset = 0;
    for (const auto& binding : result->Bindings) {
        const auto& location = *binding.Vulkan;
        auto type = MapPipelineLayoutDescriptorTypeVulkan(binding.Kind, location.Placement);
        if (location.InputAttachmentIndex) {
            if (binding.Kind != BindingKind::Texture || binding.Stages != ShaderStage::Pixel ||
                binding.Count != 1 || location.Placement != VulkanBufferDescriptorPlacement::Regular ||
                *location.InputAttachmentIndex >= Properties.limits.maxPerStageDescriptorInputAttachments) return nullptr;
            type = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        }
        if (!type || location.Set != result->Set || (location.Placement == VulkanBufferDescriptorPlacement::Dynamic && binding.Count != 1)) return nullptr;
        ShaderParameterSetLayoutEntryVulkan entry{binding.BindingId, location.Binding, binding.Kind, location.Placement, binding.Count, *type, texelOffset};
        if (binding.Kind == BindingKind::TypedBuffer || binding.Kind == BindingKind::RWTypedBuffer) texelOffset += binding.Count;
        if (location.Placement == VulkanBufferDescriptorPlacement::Dynamic) result->DynamicOrder.push_back(static_cast<uint32_t>(result->Entries.size()));
        result->Entries.push_back(entry);
        VkDescriptorSetLayoutBinding item{location.Binding, *type, binding.Count, MapType(binding.Stages), nullptr};
        if (binding.ImmutableSampler) {
            if (binding.Kind != BindingKind::Sampler || binding.Count != 1) return nullptr;
            const auto sampler = GetOrCreateSamplerInternal(*binding.ImmutableSampler);
            if (!sampler) return nullptr;
            samplers.push_back(sampler.Get()->Sampler);
            item.pImmutableSamplers = &samplers.back();
        }
        native.push_back(item);
        auto pool = std::find_if(result->PoolSizes.begin(), result->PoolSizes.end(), [&](const auto& p) { return p.type == *type; });
        if (pool == result->PoolSizes.end())
            result->PoolSizes.push_back({*type, binding.Count});
        else {
            if (binding.Count > std::numeric_limits<uint32_t>::max() - pool->descriptorCount) return nullptr;
            pool->descriptorCount += binding.Count;
        }
    }
    VkDescriptorSetLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.bindingCount = static_cast<uint32_t>(native.size());
    info.pBindings = native.data();
    VkDescriptorSetLayoutSupport support{};
    support.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT;
    Ftb.vkGetDescriptorSetLayoutSupport(Device, &info, &support);
    if (!support.supported) {
        RADRAY_ERR_LOG("Vulkan descriptor set layout is unsupported");
        return nullptr;
    }
    const auto vr = Ftb.vkCreateDescriptorSetLayout(Device, &info, GetAllocationCallbacks(), &result->Layout);
    if (vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateBindingGroupLayout")) RADRAY_ERR_LOG("vkCreateDescriptorSetLayout failed: {}", vr);
        return nullptr;
    }
    return result;
}

Nullable<unique_ptr<PipelineLayout>> DeviceVulkan::CreatePipelineLayout(const PipelineLayoutDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    auto result = make_unique<PipelineLayoutVulkan>(this);
    result->Groups.assign(desc.Groups.begin(), desc.Groups.end());
    result->Pushes.assign(desc.PushConstants.begin(), desc.PushConstants.end());
    uint32_t setCount = 0;
    for (const auto& slot : desc.Groups) {
        const auto index = CastVkObject(slot.Layout)->Set;
        if (index >= Properties.limits.maxBoundDescriptorSets) {
            RADRAY_ERR_LOG("Vulkan descriptor set index exceeds device limit");
            return nullptr;
        }
        setCount = std::max(setCount, index + 1);
    }
    vector<VkDescriptorSetLayout> handles(setCount, VK_NULL_HANDLE);
    for (const auto& slot : desc.Groups) {
        const auto* group = CastVkObject(slot.Layout);
        if (handles[group->Set] != VK_NULL_HANDLE) {
            RADRAY_ERR_LOG("Vulkan descriptor set indices overlap");
            return nullptr;
        }
        handles[group->Set] = group->Layout;
        if (std::ranges::any_of(group->Bindings, [](const auto& binding) { return binding.Vulkan && binding.Vulkan->InputAttachmentIndex; }))
            result->InputGroups.push_back(slot.GroupSlot);
    }
    if (std::find(handles.begin(), handles.end(), VK_NULL_HANDLE) != handles.end()) {
        VkDescriptorSetLayoutCreateInfo empty{};
        empty.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        const auto vr = Ftb.vkCreateDescriptorSetLayout(Device, &empty, GetAllocationCallbacks(), &result->EmptySetLayout);
        if (vr != VK_SUCCESS) {
            if (!MarkDeviceLost(vr, "CreatePipelineLayout")) RADRAY_ERR_LOG("vkCreateDescriptorSetLayout (hole) failed: {}", vr);
            return nullptr;
        }
        for (auto& handle : handles)
            if (handle == VK_NULL_HANDLE) handle = result->EmptySetLayout;
    }
    if (desc.PushConstants.size() > 1) return nullptr;
    vector<VkPushConstantRange> pushes;
    for (const auto& push : desc.PushConstants) {
        if (!push.Vulkan || !push.Size || push.Size % 4 || push.Vulkan->Offset % 4 ||
            uint64_t(push.Vulkan->Offset) + push.Size > Properties.limits.maxPushConstantsSize) return nullptr;
        pushes.push_back({MapType(push.Stages), push.Vulkan->Offset, push.Size});
    }
    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = static_cast<uint32_t>(handles.size());
    info.pSetLayouts = handles.data();
    info.pushConstantRangeCount = static_cast<uint32_t>(pushes.size());
    info.pPushConstantRanges = pushes.data();
    const auto vr = Ftb.vkCreatePipelineLayout(Device, &info, GetAllocationCallbacks(), &result->Layout);
    if (vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreatePipelineLayout")) RADRAY_ERR_LOG("vkCreatePipelineLayout failed: {}", vr);
        return nullptr;
    }
    return result;
}

Nullable<unique_ptr<ShaderParameterSet>> DeviceVulkan::CreateShaderParameterSet(
    const ShaderParameterSetDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    auto* layout = CastVkObject(desc.Layout);

    const auto& entries = layout->Entries;
    auto result = make_unique<ShaderParameterSetVulkan>();
    result->Device = this;
    result->Layout = layout;
    size_t texelViewCount = 0;
    for (const auto& entry : entries) {
        if (entry.LogicalKind == BindingKind::TypedBuffer ||
            entry.LogicalKind == BindingKind::RWTypedBuffer) {
            texelViewCount += entry.Count;
        }
    }
    result->TexelBufferViews.resize(texelViewCount);

    const VkDescriptorSetLayout setLayout = layout->Layout;
    const auto allocation = DescriptorSetAllocator.Allocate(
        DescriptorSetAllocatorVulkan::Request{setLayout, layout->PoolSizes});
    if (!allocation.has_value()) {
        return nullptr;
    }
    result->Allocation = allocation.value();
    return result;
}

ShaderParameterSetVulkan::~ShaderParameterSetVulkan() noexcept {
    DestroyImpl();
}

// == ShaderParameterSet 写入 ==

bool ShaderParameterSetVulkan::IsValid() const noexcept {
    return Device != nullptr && Layout != nullptr && Layout->IsValid() &&
           Allocation.IsValid();
}

void ShaderParameterSetVulkan::Destroy() noexcept {
    DestroyImpl();
}

void ShaderParameterSetVulkan::DestroyImpl() noexcept {
    Pending.clear();
    TexelBufferViews.clear();
    if (Allocation.IsValid()) {
        Device->DescriptorSetAllocator.Destroy(Allocation);
    }
    Allocation = DescriptorSetAllocatorVulkan::Allocation::Invalid();
    Layout = nullptr;
    Device = nullptr;
}

void ShaderParameterSetVulkan::ResetBindingsForReuse() noexcept {
    InputViews.clear();
    Pending.clear();
    for (auto& view : TexelBufferViews) view.reset();
}

bool ShaderParameterSetVulkan::Set(
    uint32_t bindingId,
    uint32_t arrayElement,
    ShaderParameterValue value) noexcept {
    const auto& entries = Layout->Entries;
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.BindingId == bindingId; });
    if (entry == entries.end() || arrayElement >= entry->Count) return false;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = Allocation.Set;
    write.dstBinding = entry->Binding;
    write.dstArrayElement = arrayElement;
    write.descriptorCount = 1;
    write.descriptorType = entry->DescriptorType;
    VkDescriptorBufferInfo bufferInfo{};
    VkDescriptorImageInfo imageInfo{};
    VkBufferView nativeBufferView = VK_NULL_HANDLE;
    unique_ptr<BufferViewVulkan> texelView;
    switch (entry->LogicalKind) {
        case BindingKind::CBuffer:
        case BindingKind::StructuredBuffer:
        case BindingKind::RWStructuredBuffer:
        case BindingKind::RawBuffer:
        case BindingKind::RWRawBuffer: {
            const auto& buffer = std::get<ShaderBufferBinding>(value);
            const auto* native = CastVkObject(buffer.Target);
            bufferInfo.buffer = native->Buffer;
            bufferInfo.offset = buffer.Range.Offset;
            bufferInfo.range = buffer.Range.Size == BufferRange::All()
                                   ? native->ReqSizeLogical - buffer.Range.Offset
                                   : buffer.Range.Size;
            break;
        }
        case BindingKind::TypedBuffer:
        case BindingKind::RWTypedBuffer: {
            const auto& buffer = std::get<ShaderTexelBufferBinding>(value);
            if (!GetTextureFormatBytesPerPixel(buffer.Format)) return false;
            const auto* native = CastVkObject(buffer.Target);
            VkBufferViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
            viewInfo.buffer = native->Buffer;
            viewInfo.format = MapType(buffer.Format);
            viewInfo.offset = buffer.Range.Offset;
            viewInfo.range = buffer.Range.Size == BufferRange::All()
                                 ? native->ReqSizeLogical - buffer.Range.Offset
                                 : buffer.Range.Size;
            auto created = Device->CreateBufferView(viewInfo);
            if (!created.HasValue()) {
                return false;
            }
            texelView = created.Release();
            nativeBufferView = texelView->BufferView;
            break;
        }
        case BindingKind::Texture:
        case BindingKind::RWTexture: {
            const auto* view = CastVkObject(std::get<TextureView*>(value));
            if (entry->DescriptorType != VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT && view->InputLayout != VK_IMAGE_LAYOUT_UNDEFINED) return false;
            if (entry->DescriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
                if (view->Device != Device || !(view->NativeUsage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) ||
                    view->InputLayout == VK_IMAGE_LAYOUT_UNDEFINED) return false;
                auto it = std::ranges::find_if(InputViews, [&](const auto& pair) { return pair.first == entry->Binding; });
                if (it == InputViews.end())
                    InputViews.emplace_back(entry->Binding, std::get<TextureView*>(value));
                else
                    it->second = std::get<TextureView*>(value);
            }
            imageInfo.imageView = view->ImageView;
            if (entry->LogicalKind == BindingKind::RWTexture)
                imageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            else if (entry->DescriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)
                imageInfo.imageLayout = view->InputLayout;
            else
                imageInfo.imageLayout = TextureStateToLayout(TextureState::ShaderRead, view->Image->Format, static_cast<TextureAspect>(view->NativeRange.Aspects.value()), Device->EnabledFeatures.Vulkan12.separateDepthStencilLayouts != 0);
            break;
        }
        case BindingKind::Sampler: {
            const auto* sampler = CastVkObject(std::get<Sampler*>(value));
            imageInfo.sampler = sampler->Sampler;
            break;
        }
    }
    auto found = std::find_if(Pending.begin(), Pending.end(), [&](const auto& p) {
        return p.Write.dstBinding == write.dstBinding && p.Write.dstArrayElement == arrayElement;
    });
    auto& pending = found == Pending.end() ? Pending.emplace_back() : *found;
    pending = {write, bufferInfo, imageInfo, nativeBufferView, entry->TexelBufferViewOffset + arrayElement, std::move(texelView)};
    return true;
}

bool ShaderParameterSetVulkan::FlushWrites() noexcept {
    if (Pending.empty()) return true;
    InlineVector<VkWriteDescriptorSet, 16> writes;
    writes.reserve(Pending.size());
    for (auto& p : Pending) {
        if (p.Texel)
            p.Write.pTexelBufferView = &p.Texel;
        else if (p.Buffer.buffer)
            p.Write.pBufferInfo = &p.Buffer;
        else
            p.Write.pImageInfo = &p.Image;
        writes.push_back(p.Write);
    }
    Device->Ftb.vkUpdateDescriptorSets(Device->Device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    for (auto& p : Pending)
        if (p.Owner) TexelBufferViews[p.ViewIndex] = std::move(p.Owner);
    Pending.clear();
    return true;
}

// == Device: PSO / sampler / 同步原语 ==

NativePipelineCacheVulkan::NativePipelineCacheVulkan(DeviceVulkan& device, VkPipelineCache cache) noexcept : Device(device), Cache(cache) {}
NativePipelineCacheVulkan::~NativePipelineCacheVulkan() noexcept { Device.DestroyNative(Cache, Device.Ftb.vkDestroyPipelineCache); }
PipelineCacheVulkan::PipelineCacheVulkan(DeviceVulkan& device, VkPipelineCache cache) noexcept : Native(radray::make_shared<NativePipelineCacheVulkan>(device, cache)) {}
PipelineCacheVulkan::~PipelineCacheVulkan() noexcept { Destroy(); }
bool PipelineCacheVulkan::IsValid() const noexcept { return bool(Native); }
void PipelineCacheVulkan::Destroy() noexcept {
    Native.reset();
}
vector<byte> PipelineCacheVulkan::GetData() const noexcept {
    if (!Native) return {};
    auto& device = Native->Device;
    std::lock_guard lock{Native->Mutex};
    size_t size{};
    if (device.Ftb.vkGetPipelineCacheData(device.Device, Native->Cache, &size, nullptr) != VK_SUCCESS) return {};
    vector<byte> bytes(size);
    if (device.Ftb.vkGetPipelineCacheData(device.Device, Native->Cache, &size, bytes.data()) != VK_SUCCESS) return {};
    bytes.resize(size);
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.PipelineCache.SerializedBytes", static_cast<int64_t>(bytes.size()));
    return bytes;
}

Nullable<unique_ptr<PipelineCache>> DeviceVulkan::CreatePipelineCache(std::span<const byte> initialData) noexcept {
    if (IsDeviceLost()) return nullptr;
    VkPipelineCacheCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    VkPipelineCacheHeaderVersionOne header{};
    if (initialData.size() >= sizeof(header)) {
        std::memcpy(&header, initialData.data(), sizeof(header));
        if (header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && header.headerSize == sizeof(header) &&
            header.vendorID == Properties.vendorID && header.deviceID == Properties.deviceID &&
            std::memcmp(header.pipelineCacheUUID, Properties.pipelineCacheUUID, VK_UUID_SIZE) == 0) {
            info.initialDataSize = initialData.size();
            info.pInitialData = initialData.data();
        }
    }
    VkPipelineCache cache{};
    auto result = Ftb.vkCreatePipelineCache(Device, &info, GetAllocationCallbacks(), &cache);
    if (result != VK_SUCCESS && info.initialDataSize) {
        info.initialDataSize = 0;
        info.pInitialData = nullptr;
        result = Ftb.vkCreatePipelineCache(Device, &info, GetAllocationCallbacks(), &cache);
    }
    if (result != VK_SUCCESS) return nullptr;
    return make_unique<PipelineCacheVulkan>(*this, cache);
}

Nullable<unique_ptr<GraphicsPipelineState>> DeviceVulkan::CreateGraphicsPipelineState(const GraphicsPipelineStateDescriptor& desc) noexcept {
    return CreateGraphicsPipelineState(desc, nullptr);
}

Nullable<unique_ptr<GraphicsPipelineState>> DeviceVulkan::CreateGraphicsPipelineState(const GraphicsPipelineStateDescriptor& desc, Nullable<const SubpassTargetVulkan*> target) noexcept {
    if (IsDeviceLost() || !ValidateSubpassPipelineVulkan(desc, target, *this)) return nullptr;
    IntrusivePtr<NativeRenderPassVulkan> representative;
    if (!target) {
        representative = RenderPassCache->Acquire(RenderPassExecutionKeyVulkan::Representative(GetAttachmentSignature(desc)));
        if (!representative) return nullptr;
    }
    const auto pass = target ? target.Get()->Layout->GetPass().Native : representative->Native;
    const auto module = [](const std::optional<ShaderEntry>& stage) -> VkShaderModule {
        return stage ? CastVkObject(stage->Target)->ShaderModule : VK_NULL_HANDLE;
    };
    const auto pipeline = CreateSubpassPipeline(desc, pass, target ? target.Get()->Index : 0, module(desc.VS), module(desc.PS),
                                                desc.Cache ? static_cast<PipelineCacheVulkan*>(desc.Cache.Get())->Native.get() : nullptr);
    if (!pipeline) return nullptr;
    auto result = make_unique<GraphicsPipelineVulkan>(this, CastVkObject(desc.PipelineLayout), pipeline);
    if (target) result->Target = *target.Get();
    return result;
}

VkPipeline DeviceVulkan::CreateSubpassPipeline(const GraphicsPipelineStateDescriptor& desc, VkRenderPass pass, uint32_t subpass,
                                               VkShaderModule vs, VkShaderModule ps, Nullable<NativePipelineCacheVulkan*> cache) noexcept {
    if (IsDeviceLost()) return nullptr;
    if (const auto unsupported = GetUnsupportedGraphicsStateVulkan(desc, EnabledFeatures, ExtProperties.ConservativeRasterization.has_value(), Properties.limits.strictLines)) {
        RADRAY_ERR_LOG("Cannot create Vulkan graphics pipeline: {}", *unsupported);
        return nullptr;
    }
    vector<VkPipelineShaderStageCreateInfo> shaderStages;
    vector<string> entryPointsOwned;
    {
        struct ShaderWithStage {
            std::optional<ShaderEntry> Shader;
            VkShaderStageFlagBits Stage;
        };
        ShaderWithStage ss[] = {
            {desc.VS, VK_SHADER_STAGE_VERTEX_BIT},
            {desc.PS, VK_SHADER_STAGE_FRAGMENT_BIT}};
        size_t cnt = 0;
        for (const auto& i : ss) {
            if (i.Shader.has_value()) cnt++;
        }
        shaderStages.reserve(cnt);
        entryPointsOwned.reserve(cnt);
        for (const auto& i : ss) {
            if (!i.Shader.has_value()) continue;
            const auto& src = i.Shader.value();
            entryPointsOwned.emplace_back(src.EntryPoint);
            auto& stage = shaderStages.emplace_back();
            stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.pNext = nullptr;
            stage.flags = 0;
            stage.stage = i.Stage;
            stage.module = i.Stage == VK_SHADER_STAGE_VERTEX_BIT ? vs : ps;
            stage.pName = entryPointsOwned.back().c_str();
            stage.pSpecializationInfo = nullptr;
        }
    }
    vector<VkVertexInputBindingDescription> vertexInputBindings;
    vector<VkVertexInputAttributeDescription> vertexInputAttributes;
    {
        vertexInputBindings.reserve(desc.VertexInput.Buffers.size());
        for (const VertexBufferLayout& buffer : desc.VertexInput.Buffers) {
            auto& bindingDesc = vertexInputBindings.emplace_back();
            bindingDesc.binding = buffer.Binding;
            bindingDesc.stride = buffer.ArrayStride;
            bindingDesc.inputRate = MapType(buffer.StepMode);
        }
        vertexInputAttributes.reserve(desc.VertexInput.Attributes.size());
        for (const VertexAttribute& attribute : desc.VertexInput.Attributes) {
            auto& attributeDesc = vertexInputAttributes.emplace_back();
            attributeDesc.location = attribute.Location;
            attributeDesc.binding = attribute.BufferBinding;
            attributeDesc.format = MapType(attribute.Format);
            attributeDesc.offset = attribute.Offset;
        }
    }
    VkPipelineVertexInputStateCreateInfo vertexInputInfo{};
    vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInputInfo.pNext = nullptr;
    vertexInputInfo.flags = 0;
    vertexInputInfo.vertexBindingDescriptionCount = static_cast<uint32_t>(vertexInputBindings.size());
    vertexInputInfo.pVertexBindingDescriptions = vertexInputBindings.empty() ? nullptr : vertexInputBindings.data();
    vertexInputInfo.vertexAttributeDescriptionCount = static_cast<uint32_t>(vertexInputAttributes.size());
    vertexInputInfo.pVertexAttributeDescriptions = vertexInputAttributes.empty() ? nullptr : vertexInputAttributes.data();
    VkPipelineInputAssemblyStateCreateInfo inputAssemblyInfo{};
    inputAssemblyInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssemblyInfo.pNext = nullptr;
    inputAssemblyInfo.flags = 0;
    inputAssemblyInfo.topology = MapType(desc.Primitive.Topology);
    inputAssemblyInfo.primitiveRestartEnable = desc.Primitive.StripIndexFormat.has_value() ? VK_TRUE : VK_FALSE;
    VkPipelineViewportStateCreateInfo viewportInfo{};
    viewportInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportInfo.pNext = nullptr;
    viewportInfo.flags = 0;
    viewportInfo.viewportCount = 1;
    viewportInfo.pViewports = nullptr;
    viewportInfo.scissorCount = 1;
    viewportInfo.pScissors = nullptr;
    VkPipelineRasterizationStateCreateInfo rasterInfo{};
    rasterInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterInfo.pNext = nullptr;
    rasterInfo.flags = 0;
    rasterInfo.depthClampEnable = desc.Primitive.UnclippedDepth;
    rasterInfo.rasterizerDiscardEnable = VK_FALSE;
    rasterInfo.polygonMode = MapType(desc.Primitive.Poly);
    rasterInfo.cullMode = MapType(desc.Primitive.Cull);
    rasterInfo.frontFace = MapType(desc.Primitive.FaceClockwise);
    rasterInfo.depthBiasEnable = VK_FALSE;
    rasterInfo.depthBiasConstantFactor = 0.0f;
    rasterInfo.depthBiasClamp = 0.0f;
    rasterInfo.depthBiasSlopeFactor = 0.0f;
    rasterInfo.lineWidth = 1.0f;
    VkPipelineRasterizationLineStateCreateInfoEXT lineInfo{};
    if (desc.Primitive.LineRasterization == LineRasterizationMode::RectangularNarrow && EnabledFeatures.RectangularLines) {
        lineInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT;
        lineInfo.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT;
        AddToHeadVulkanStruct(rasterInfo, lineInfo);
    }
    VkPipelineRasterizationConservativeStateCreateInfoEXT rasterConservativeInfo{};
    if (desc.Primitive.Conservative && ExtProperties.ConservativeRasterization.has_value()) {
        rasterConservativeInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT;
        rasterConservativeInfo.pNext = nullptr;
        rasterConservativeInfo.flags = 0;
        rasterConservativeInfo.conservativeRasterizationMode = VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT;
        rasterConservativeInfo.extraPrimitiveOverestimationSize = 0.0f;
        AddToHeadVulkanStruct(rasterInfo, rasterConservativeInfo);
    }
    VkPipelineDepthStencilStateCreateInfo depthStencilInfo{};
    depthStencilInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencilInfo.pNext = nullptr;
    depthStencilInfo.flags = 0;
    depthStencilInfo.depthTestEnable = VK_FALSE;
    depthStencilInfo.stencilTestEnable = VK_FALSE;
    if (desc.DepthStencil.has_value()) {
        const auto& ds = desc.DepthStencil.value();
        if (ds.DepthBias.Constant != 0.0f || ds.DepthBias.SlopScale != 0.0f) {
            rasterInfo.depthBiasEnable = VK_TRUE;
            rasterInfo.depthBiasConstantFactor = (float)ds.DepthBias.Constant;
            rasterInfo.depthBiasClamp = ds.DepthBias.Clamp;
            rasterInfo.depthBiasSlopeFactor = ds.DepthBias.SlopScale;
        }
        const bool hardwareDepthEnable = ds.DepthTestEnable || ds.DepthWriteEnable;
        depthStencilInfo.depthTestEnable = hardwareDepthEnable ? VK_TRUE : VK_FALSE;
        depthStencilInfo.depthWriteEnable = ds.DepthWriteEnable ? VK_TRUE : VK_FALSE;
        depthStencilInfo.depthCompareOp = ds.DepthTestEnable ? MapType(ds.DepthCompare) : VK_COMPARE_OP_ALWAYS;
        depthStencilInfo.depthBoundsTestEnable = VK_FALSE;
        depthStencilInfo.minDepthBounds = 0.0f;
        depthStencilInfo.maxDepthBounds = 0.0f;
        if (ds.Stencil.has_value()) {
            const auto& stencil = ds.Stencil.value();
            depthStencilInfo.stencilTestEnable = VK_TRUE;
            depthStencilInfo.front = MapType(stencil.Front, stencil.ReadMask, stencil.WriteMask);
            depthStencilInfo.back = MapType(stencil.Back, stencil.ReadMask, stencil.WriteMask);
        }
    }
    VkSampleMask sampleMask[2] = {
        static_cast<VkSampleMask>(desc.MultiSample.Mask & 0xFFFFFFFF),
        static_cast<VkSampleMask>((desc.MultiSample.Mask >> 32) & 0xFFFFFFFF)};
    VkPipelineMultisampleStateCreateInfo multisampleInfo{};
    multisampleInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampleInfo.pNext = nullptr;
    multisampleInfo.flags = 0;
    multisampleInfo.rasterizationSamples = MapSampleCount(desc.MultiSample.Count);
    multisampleInfo.sampleShadingEnable = VK_FALSE;
    multisampleInfo.minSampleShading = 0.0f;
    multisampleInfo.pSampleMask = sampleMask;
    multisampleInfo.alphaToCoverageEnable = desc.MultiSample.AlphaToCoverageEnable ? VK_TRUE : VK_FALSE;
    multisampleInfo.alphaToOneEnable = VK_FALSE;
    vector<VkPipelineColorBlendAttachmentState> blendAttachments;
    for (const auto& target : desc.ColorTargets) {
        auto& blend = blendAttachments.emplace_back();
        blend.blendEnable = target.Blend.has_value() ? VK_TRUE : VK_FALSE;
        blend.colorWriteMask = MapType(target.WriteMask);
        if (target.Blend.has_value()) {
            const auto& b = target.Blend.value();
            auto [colorOp, colorSrc, colorDst] = MapType(b.Color);
            auto [alphaOp, alphaSrc, alphaDst] = MapType(b.Alpha);
            blend.colorBlendOp = colorOp;
            blend.srcColorBlendFactor = colorSrc;
            blend.dstColorBlendFactor = colorDst;
            blend.alphaBlendOp = alphaOp;
            blend.srcAlphaBlendFactor = alphaSrc;
            blend.dstAlphaBlendFactor = alphaDst;
        }
    }
    VkPipelineColorBlendStateCreateInfo blendInfo{};
    blendInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blendInfo.pNext = nullptr;
    blendInfo.flags = 0;
    blendInfo.logicOpEnable = VK_FALSE;
    blendInfo.logicOp = VK_LOGIC_OP_COPY;
    blendInfo.attachmentCount = static_cast<uint32_t>(blendAttachments.size());
    blendInfo.pAttachments = blendAttachments.empty() ? nullptr : blendAttachments.data();
    blendInfo.blendConstants[0] = 0.0f;
    blendInfo.blendConstants[1] = 0.0f;
    blendInfo.blendConstants[2] = 0.0f;
    blendInfo.blendConstants[3] = 0.0f;
    vector<VkDynamicState> dynStates;
    dynStates.emplace_back(VK_DYNAMIC_STATE_VIEWPORT);
    dynStates.emplace_back(VK_DYNAMIC_STATE_SCISSOR);
    dynStates.emplace_back(VK_DYNAMIC_STATE_STENCIL_REFERENCE);
    VkPipelineDynamicStateCreateInfo dynStateInfo{};
    dynStateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynStateInfo.pNext = nullptr;
    dynStateInfo.flags = 0;
    dynStateInfo.dynamicStateCount = static_cast<uint32_t>(dynStates.size());
    dynStateInfo.pDynamicStates = dynStates.empty() ? nullptr : dynStates.data();
    auto rs = CastVkObject(desc.PipelineLayout);
    VkGraphicsPipelineCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    createInfo.pNext = nullptr;
    createInfo.flags = 0;
    createInfo.stageCount = static_cast<uint32_t>(shaderStages.size());
    createInfo.pStages = shaderStages.empty() ? nullptr : shaderStages.data();
    createInfo.pVertexInputState = &vertexInputInfo;
    createInfo.pInputAssemblyState = &inputAssemblyInfo;
    createInfo.pTessellationState = nullptr;
    createInfo.pViewportState = &viewportInfo;
    createInfo.pRasterizationState = &rasterInfo;
    createInfo.pMultisampleState = &multisampleInfo;
    createInfo.pDepthStencilState = &depthStencilInfo;
    createInfo.pColorBlendState = &blendInfo;
    createInfo.pDynamicState = &dynStateInfo;
    createInfo.layout = rs->GetNative();
    createInfo.renderPass = pass;
    createInfo.subpass = subpass;
    createInfo.basePipelineHandle = VK_NULL_HANDLE;
    createInfo.basePipelineIndex = 0;
    VkPipeline pipeline = VK_NULL_HANDLE;

    std::unique_lock<std::mutex> lock;
    if (cache) lock = std::unique_lock{cache->Mutex};
    if (cache) {
        RADRAY_PROFILE_COUNTER_INC(cache->GraphicsPipelineCalls);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.PipelineCache.GraphicsCalls", static_cast<int64_t>(cache->GraphicsPipelineCalls));
    }
    if (auto vr = Ftb.vkCreateGraphicsPipelines(Device, cache ? cache->Cache : VK_NULL_HANDLE, 1, &createInfo, this->GetAllocationCallbacks(), &pipeline);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateGraphicsPipelineState")) RADRAY_ERR_LOG("vkCreateGraphicsPipelines failed: {}", vr);
        return nullptr;
    }
    return pipeline;
}

Nullable<unique_ptr<ComputePipelineState>> DeviceVulkan::CreateComputePipelineState(const ComputePipelineStateDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    auto rs = CastVkObject(desc.PipelineLayout);
    auto cs = CastVkObject(desc.CS.Target);
    VkPipelineShaderStageCreateInfo stageInfo{};
    stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stageInfo.module = cs->ShaderModule;
    string entryPoint{desc.CS.EntryPoint};
    stageInfo.pName = entryPoint.c_str();
    VkComputePipelineCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    createInfo.stage = stageInfo;
    createInfo.layout = rs->GetNative();
    VkPipeline pipeline = VK_NULL_HANDLE;
    auto* cache = desc.Cache ? static_cast<PipelineCacheVulkan*>(desc.Cache.Get())->Native.get() : nullptr;
    std::unique_lock<std::mutex> lock;
    if (cache) lock = std::unique_lock{cache->Mutex};
    if (cache) {
        RADRAY_PROFILE_COUNTER_INC(cache->ComputePipelineCalls);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.PipelineCache.ComputeCalls", static_cast<int64_t>(cache->ComputePipelineCalls));
    }
    if (auto vr = Ftb.vkCreateComputePipelines(Device, cache ? cache->Cache : VK_NULL_HANDLE, 1, &createInfo, this->GetAllocationCallbacks(), &pipeline);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateComputePipelineState")) RADRAY_ERR_LOG("vkCreateComputePipelines failed: {}", vr);
        return nullptr;
    }
    return make_unique<ComputePipelineVulkan>(this, rs, pipeline);
}

Nullable<SamplerVulkan*> DeviceVulkan::GetOrCreateSamplerInternal(
    const SamplerDescriptor& state) noexcept {
    std::lock_guard lock{SamplerMutex};
    if (const auto it = SamplerCache.find(state); it != SamplerCache.end()) {
        RADRAY_PROFILE_COUNTER_INC(SamplerCacheHits);
        RADRAY_PROFILE_PLOT("RadRay.Vulkan.SamplerCache.Hits", static_cast<int64_t>(SamplerCacheHits));
        return it->second.get();
    }
    RADRAY_PROFILE_COUNTER_INC(SamplerCacheMisses);
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.SamplerCache.Misses", static_cast<int64_t>(SamplerCacheMisses));
    auto sampler = CreateSamplerInternal(state);
    if (!sampler.HasValue()) {
        return nullptr;
    }
    SamplerVulkan* result = sampler.Get();
    SamplerCache.emplace(state, sampler.Release());
    RADRAY_PROFILE_COUNTER_INC(SamplerCacheCreates);
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.SamplerCache.Creates", static_cast<int64_t>(SamplerCacheCreates));
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.SamplerCache.Entries", static_cast<int64_t>(SamplerCache.size()));
    return result;
}

Nullable<unique_ptr<Sampler>> DeviceVulkan::CreateSampler(
    const SamplerDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    auto sampler = CreateSamplerInternal(desc);
    if (!sampler.HasValue()) {
        return nullptr;
    }
    return unique_ptr<Sampler>{sampler.Release()};
}

Nullable<Sampler*> DeviceVulkan::GetOrCreateSampler(
    const SamplerDescriptor& desc) noexcept {
    return GetOrCreateSamplerInternal(desc);
}

Nullable<unique_ptr<LegacyFenceVulkan>> DeviceVulkan::CreateLegacyFence(VkFenceCreateFlags flags) noexcept {
    if (IsDeviceLost()) return nullptr;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.pNext = nullptr;
    fenceInfo.flags = flags;
    VkFence fence = VK_NULL_HANDLE;
    if (auto vr = Ftb.vkCreateFence(Device, &fenceInfo, this->GetAllocationCallbacks(), &fence);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateLegacyFence")) RADRAY_ERR_LOG("vkCreateFence failed: {}", vr);
        return nullptr;
    }
    return make_unique<LegacyFenceVulkan>(this, fence);
}

Nullable<unique_ptr<LegacySemaphoreVulkan>> DeviceVulkan::CreateLegacySemaphore(VkSemaphoreCreateFlags flags) noexcept {
    if (IsDeviceLost()) return nullptr;
    VkSemaphoreCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    info.pNext = nullptr;
    info.flags = flags;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    if (auto vr = Ftb.vkCreateSemaphore(Device, &info, this->GetAllocationCallbacks(), &semaphore);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateLegacySemaphore")) RADRAY_ERR_LOG("vkCreateSemaphore failed: {}", vr);
        return nullptr;
    }
    return make_unique<LegacySemaphoreVulkan>(this, semaphore);
}

Nullable<unique_ptr<TimelineSemaphoreVulkan>> DeviceVulkan::CreateTimelineSemaphore(uint64_t initValue) noexcept {
    if (IsDeviceLost()) return nullptr;
    if (!EnabledFeatures.Vulkan12.timelineSemaphore) {
        RADRAY_ERR_LOG("vk feature timeline semaphore not supported");
        return nullptr;
    }
    VkSemaphoreTypeCreateInfo timelineCreateInfo{};
    timelineCreateInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    timelineCreateInfo.pNext = nullptr;
    timelineCreateInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    timelineCreateInfo.initialValue = initValue;
    VkSemaphoreCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    createInfo.pNext = &timelineCreateInfo;
    createInfo.flags = 0;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    if (auto vr = Ftb.vkCreateSemaphore(Device, &createInfo, this->GetAllocationCallbacks(), &semaphore);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateTimelineSemaphore")) RADRAY_ERR_LOG("vkCreateSemaphore failed: {}", vr);
        return nullptr;
    }
    auto timeline = make_unique<TimelineSemaphoreVulkan>(this, semaphore);
    timeline->LastCompletedValue = initValue;
    return timeline;
}

Nullable<unique_ptr<BufferViewVulkan>> DeviceVulkan::CreateBufferView(const VkBufferViewCreateInfo& info) noexcept {
    if (IsDeviceLost()) return nullptr;
    VkBufferView bufferView = VK_NULL_HANDLE;
    if (auto vr = Ftb.vkCreateBufferView(Device, &info, this->GetAllocationCallbacks(), &bufferView);
        vr != VK_SUCCESS) {
        if (!MarkDeviceLost(vr, "CreateBufferView")) RADRAY_ERR_LOG("vkCreateBufferView failed: {}", vr);
        return nullptr;
    }
    auto result = make_unique<BufferViewVulkan>(this, bufferView);
    return result;
}

// == Device: render pass / framebuffer / 杂项 ==

const VkAllocationCallbacks* DeviceVulkan::GetAllocationCallbacks() const noexcept {
    return Instance->GetAllocationCallbacks();
}

void DeviceVulkan::SetObjectName(std::string_view name, VkObjectType type, void* vkObject) const noexcept {
    bool hasDebugUtils = false;
    for (const string& ext : Instance->Exts) {
        if (ext == VK_EXT_DEBUG_UTILS_EXTENSION_NAME) {
            hasDebugUtils = true;
            break;
        }
    }
    if (!hasDebugUtils) {
        return;
    }
    if (vkSetDebugUtilsObjectNameEXT == nullptr) {
        return;
    }
    string cpyName{name};
    VkDebugUtilsObjectNameInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
    info.pNext = nullptr;
    info.objectType = type;
    info.objectHandle = std::bit_cast<uint64_t>(vkObject);
    info.pObjectName = cpyName.c_str();
    vkSetDebugUtilsObjectNameEXT(Device, &info);
}

// == 环境初始化与 CreateDeviceVulkan ==

void DeviceVulkan::DestroyImpl() noexcept {
    if (Device) EnsureLostDeviceDrained();
    _lowLatency.reset();
    _swapChainExtension.reset();
    _externalResourceExtension.reset();
    RenderPassCache.reset();
    DescriptorSetAllocator.Clear();
    SamplerCache.clear();
    RADRAY_PROFILE_PLOT("RadRay.Vulkan.SamplerCache.Entries", int64_t{0});
    Vma.reset();
    for (auto&& i : Queues) {
        i.clear();
    }
    if (Device != VK_NULL_HANDLE) {
        Ftb.vkDestroyDevice(Device, this->GetAllocationCallbacks());
        Device = VK_NULL_HANDLE;
    }
    PhysicalDevice = VK_NULL_HANDLE;
    Instance = nullptr;
}

Nullable<InstanceVulkanImpl*> InitVulkanEnvImpl(const VulkanInstanceDescriptor& desc) {
    if (g_vkInstance.HasValue()) {
        RADRAY_ERR_LOG("vk has actived VkInstance");
        return nullptr;
    }
    if (volkInitialize() != VK_SUCCESS) {
        RADRAY_ERR_LOG("volkInitialize failed");
        return nullptr;
    }
    auto loaderCleanup = MakeScopeGuard([] { volkFinalize(); });
    uint32_t version = 0;
    if (!vkEnumerateInstanceVersion || vkEnumerateInstanceVersion(&version) != VK_SUCCESS || version < VK_API_VERSION_1_2) {
        RADRAY_ERR_LOG("Vulkan 1.2 loader is required");
        return nullptr;
    }
    RADRAY_INFO_LOG("vk instance version: {}.{}.{}", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version), VK_VERSION_PATCH(version));
    vector<VkExtensionProperties> extProps;
    if (EnumerateVectorFromVkFunc(extProps, vkEnumerateInstanceExtensionProperties, nullptr) != VK_SUCCESS) {
        RADRAY_ERR_LOG("vkEnumerateInstanceExtensionProperties failed");
        return nullptr;
    }
    vector<VkLayerProperties> layerProps;
    if (EnumerateVectorFromVkFunc(layerProps, vkEnumerateInstanceLayerProperties) != VK_SUCCESS) {
        RADRAY_ERR_LOG("vkEnumerateInstanceLayerProperties failed");
        return nullptr;
    }
#if defined(RADRAY_IS_DEBUG)
    for (auto& i : extProps) {
        RADRAY_DEBUG_LOG("vk instance extension: {} version: {}", i.extensionName, i.specVersion);
    }
    for (auto& i : layerProps) {
        RADRAY_DEBUG_LOG("vk instance layer: {} version: {}", i.layerName, i.specVersion);
    }
#endif

    unordered_set<string> needExts;
    unordered_set<string> needLayers;
    bool isValidFeatureExtEnable = false;
    for (const char* extension : GetSupportedVulkanSurfaceExtensions(extProps))
        needExts.emplace(extension);
#ifdef RADRAY_PLATFORM_MACOS
    if (IsValidateExtensions(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME, extProps))
        needExts.emplace(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
#endif
    if (desc.IsEnableDebugLayer) {
        const auto requireExt = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        const char* requireExts[] = {requireExt};
        if (IsValidateExtensions(requireExts, extProps)) {
            needExts.emplace(requireExt);
        } else {
            RADRAY_WARN_LOG("vk unsupported ext: {}", requireExt);
        }
        const auto validName = "VK_LAYER_KHRONOS_validation";
        const char* requireLayer[] = {validName};
        if (IsValidateLayers(requireLayer, layerProps)) {
            needLayers.emplace(validName);
            vector<VkExtensionProperties> layerExtProps;
            if (EnumerateVectorFromVkFunc(layerExtProps, vkEnumerateInstanceExtensionProperties, validName) != VK_SUCCESS) {
                RADRAY_ERR_LOG("vkEnumerateInstanceExtensionProperties failed for {}", validName);
                return nullptr;
            }
            extProps.insert(extProps.end(), layerExtProps.begin(), layerExtProps.end());
            if (desc.IsEnableSynchronizationValidation || desc.IsEnableGpuBasedValid) {
                if (IsValidateExtensions(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME, extProps)) {
                    needExts.emplace(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
                    isValidFeatureExtEnable = true;
                } else {
                    RADRAY_ERR_LOG("vk requested validation features require {}", VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
                    return nullptr;
                }
            }
        } else {
            RADRAY_WARN_LOG("vk unsupported layer: {}", validName);
        }
    }
    for (const auto& i : needLayers) {
        const char* require[] = {i.c_str()};
        if (!IsValidateLayers(require, layerProps)) {
            RADRAY_ERR_LOG("vk unsupported layer: {}", i);
            return nullptr;
        }
    }
    for (const auto& i : needExts) {
        const char* require[] = {i.c_str()};
        if (!IsValidateExtensions(require, extProps)) {
            RADRAY_ERR_LOG("vk unsupported ext: {}", i);
            return nullptr;
        }
    }

    vector<const char*> needExtsCStr;
    vector<const char*> needLayersCStr;
    needExtsCStr.reserve(needExts.size());
    needLayersCStr.reserve(needLayers.size());
    for (const auto& i : needExts) {
        needExtsCStr.emplace_back(i.c_str());
    }
    for (const auto& i : needLayers) {
        needLayersCStr.emplace_back(i.c_str());
    }
    const bool hasDebugUtilsExt = needExts.contains(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

    VkAllocationCallbacks* allocCbPtr = nullptr;
#if RADRAY_ENABLE_MIMALLOC
    VkAllocationCallbacks allocCb{
        nullptr,
        [](void* pUserData, size_t size, size_t alignment, VkSystemAllocationScope allocationScope) -> void* {
            RADRAY_UNUSED(pUserData);
            RADRAY_UNUSED(allocationScope);
            return mi_malloc_aligned(size, alignment);
        },
        [](void* pUserData, void* pOriginal, size_t size, size_t alignment, VkSystemAllocationScope allocationScope) -> void* {
            RADRAY_UNUSED(pUserData);
            RADRAY_UNUSED(allocationScope);
            if (size == 0) {
                mi_free(pOriginal);
                return nullptr;
            }
            return mi_realloc_aligned(pOriginal, size, alignment);
        },
        [](void* pUserData, void* pMemory) { RADRAY_UNUSED(pUserData); mi_free(pMemory); },
        nullptr,
        nullptr};
    allocCbPtr = &allocCb;
#endif

    vector<VkValidationFeatureEnableEXT> validEnables{};
    VkValidationFeaturesEXT validFeature{};
    validFeature.sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT;
    validFeature.pNext = nullptr;
    if (isValidFeatureExtEnable) {
        if (desc.IsEnableSynchronizationValidation) {
            validEnables.emplace_back(VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
        }
        // Extra validation features are unstable on some Windows driver/SDK setups
        // and can crash before device creation. Keep the validation layer enabled,
        // but avoid opting into these non-essential feature toggles by default.
        if (desc.IsEnableGpuBasedValid) {  // vk 1.4.321.0 开这两个校验层内存会持续增长 :) :) :)
            validEnables.emplace_back(VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT);
            validEnables.emplace_back(VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_RESERVE_BINDING_SLOT_EXT);
        }
    }
    validFeature.enabledValidationFeatureCount = static_cast<uint32_t>(validEnables.size());
    validFeature.pEnabledValidationFeatures = validEnables.data();
    validFeature.disabledValidationFeatureCount = 0;
    validFeature.pDisabledValidationFeatures = nullptr;

    VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo{};
    debugCreateInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    debugCreateInfo.pNext = nullptr;
    debugCreateInfo.flags = 0;
    debugCreateInfo.messageSeverity =
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    debugCreateInfo.messageType =
        VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    debugCreateInfo.pfnUserCallback = VKDebugUtilsMessengerCallback;
    debugCreateInfo.pUserData = nullptr;

    const string appName{desc.AppName};
    const string engineName{desc.EngineName};
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = appName.c_str();
    appInfo.applicationVersion = desc.AppVersion;
    appInfo.pEngineName = engineName.c_str();
    appInfo.engineVersion = desc.EngineVersion;
    appInfo.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pNext = nullptr;
    createInfo.flags = 0;
    if (needExts.contains(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
        createInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    createInfo.pApplicationInfo = &appInfo;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(needExtsCStr.size());
    createInfo.ppEnabledExtensionNames = needExtsCStr.empty() ? nullptr : needExtsCStr.data();
    createInfo.enabledLayerCount = static_cast<uint32_t>(needLayersCStr.size());
    createInfo.ppEnabledLayerNames = needLayersCStr.empty() ? nullptr : needLayersCStr.data();
    if (isValidFeatureExtEnable) {
        createInfo.pNext = &validFeature;
        validFeature.pNext = hasDebugUtilsExt ? &debugCreateInfo : nullptr;
    } else if (hasDebugUtilsExt) {
        createInfo.pNext = &debugCreateInfo;
    }
    VkInstance instance = VK_NULL_HANDLE;
    VkResult instanceCreateResult = VK_ERROR_UNKNOWN;
    uint32_t instanceExceptionCode = 0;
    if (!_TryCreateVkInstance(&createInfo, allocCbPtr, &instance, instanceCreateResult, instanceExceptionCode)) {
        RADRAY_ERR_LOG("vkCreateInstance raised structured exception 0x{:08X}", instanceExceptionCode);
        return nullptr;
    }
    if (instanceCreateResult != VK_SUCCESS) {
        RADRAY_ERR_LOG("vkCreateInstance failed: {}", instanceCreateResult);
        return nullptr;
    }
    volkLoadInstanceOnly(instance);
    auto result = make_unique<InstanceVulkanImpl>(
        instance,
        allocCbPtr ? std::make_optional(*allocCbPtr) : std::nullopt,
        vector<string>{needExts.begin(), needExts.end()},
        vector<string>{needLayers.begin(), needLayers.end()});
    result->LogCallback = desc.LogCallback;
    result->LogUserData = desc.LogUserData;
    if (!vkGetPhysicalDeviceFeatures2 || !vkGetPhysicalDeviceProperties2 || !vkGetPhysicalDeviceMemoryProperties2 ||
        !vkGetPhysicalDeviceFormatProperties2 || !vkGetPhysicalDeviceImageFormatProperties2) {
        RADRAY_ERR_LOG("Vulkan 1.2 core physical device query entry points are required");
        return nullptr;
    }
    if (hasDebugUtilsExt) {
        debugCreateInfo.pUserData = result.get();
        if (vkCreateDebugUtilsMessengerEXT != nullptr) {
            VkResult vr = VK_ERROR_UNKNOWN;
            uint32_t exceptionCode = 0;
            if (!_TryCreateVkDebugUtilsMessenger(
                    instance,
                    &debugCreateInfo,
                    result->GetAllocationCallbacks(),
                    &result->DebugMessenger,
                    vr,
                    exceptionCode)) {
                RADRAY_WARN_LOG("vkCreateDebugUtilsMessengerEXT raised SEH 0x{:08X}", exceptionCode);
            } else if (vr != VK_SUCCESS) {
                RADRAY_WARN_LOG("vkCreateDebugUtilsMessengerEXT failed: {}", vr);
            }
        } else {
            RADRAY_WARN_LOG("vkCreateDebugUtilsMessengerEXT is null");
        }
    }
    g_vkInstance = std::move(result);
    loaderCleanup.Dismiss();
    return g_vkInstance.Get();
}

void ShutdownVulkanEnvImpl() noexcept {
    g_vkInstance = nullptr;
    volkFinalize();
}

vector<QueueIndexInFamily> AllocateQueueIndicesVulkan(
    QueueType type,
    uint32_t count,
    std::span<const VkQueueFamilyProperties> families,
    std::span<uint32_t> usedCounts, std::optional<uint32_t> requiredFamily) {
    vector<QueueIndexInFamily> result;
    if (families.size() != usedCounts.size() || type >= QueueType::MAX_COUNT) return result;
    const auto requiredFlags = MapType(type);
    for (uint32_t family = 0; family < families.size() && result.size() < count; ++family) {
        if (requiredFamily && family != *requiredFamily) continue;
        auto flags = families[family].queueFlags;
        if (flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) flags |= VK_QUEUE_TRANSFER_BIT;
        if ((flags & requiredFlags) != requiredFlags) continue;
        while (usedCounts[family] < families[family].queueCount && result.size() < count) {
            result.push_back({family, usedCounts[family]++});
        }
    }
    return result;
}

Nullable<shared_ptr<DeviceVulkan>> CreateDeviceVulkan(const VulkanDeviceDescriptor& desc, const FeatureRequestsVulkan& requestedFeatures) {
    if (!g_vkInstance.HasValue()) {
        RADRAY_ERR_LOG("vk env not init");
        return nullptr;
    }

    auto physicalDevices = _EnumeratePhysicalDeviceInfos(g_vkInstance->Instance, true);
    if (!physicalDevices.has_value()) {
        return nullptr;
    }

    size_t selectPhysicalDeviceIndex = std::numeric_limits<size_t>::max();
    if (desc.PhysicalDeviceIndex.has_value()) {
        uint32_t index = desc.PhysicalDeviceIndex.value();
        if (index >= physicalDevices->size()) {
            RADRAY_ERR_LOG("argument out of range '{}' expected: {}, actual: {}", "PhysicalDeviceIndex", physicalDevices->size(), index);
            return nullptr;
        }
        selectPhysicalDeviceIndex = index;
    } else {
        auto selectedIndex = _SelectHighPerformancePhysicalDeviceArrayIndex(physicalDevices.value());
        if (!selectedIndex.has_value()) {
            RADRAY_ERR_LOG("vk no physical device found");
            return nullptr;
        }
        selectPhysicalDeviceIndex = selectedIndex.value();
    }

    const auto& selectPhyDevice = physicalDevices.value()[selectPhysicalDeviceIndex];
    RADRAY_INFO_LOG("vk select physical device: {}", selectPhyDevice.Properties.deviceName);
    if (selectPhyDevice.Properties.apiVersion < VK_API_VERSION_1_2) {
        RADRAY_ERR_LOG("Vulkan 1.2 physical device is required");
        return nullptr;
    }

    struct QueueRequest {
        QueueType RawType;
        uint32_t RequiredCount;
        std::optional<uint32_t> Family;
        vector<QueueIndexInFamily> QueueIndices;
    };
    vector<VkDeviceQueueCreateInfo> queueInfos;
    vector<float> queuePriorities;
    vector<QueueRequest> queueRequests;
    vector<VkQueueFamilyProperties> queueFamilyProps;
    {
        EnumerateVectorFromVkFunc(queueFamilyProps, vkGetPhysicalDeviceQueueFamilyProperties, selectPhyDevice.Device);
        if (queueFamilyProps.empty()) {
            RADRAY_ERR_LOG("vk no queue family found");
            return nullptr;
        }
        vector<uint32_t> usedCounts(queueFamilyProps.size(), 0);
        for (const auto& i : desc.Queues) {
            if (i.Type >= QueueType::MAX_COUNT) {
                RADRAY_ERR_LOG("vk invalid queue type: {}", i.Type);
                return nullptr;
            }
            auto& r = queueRequests.emplace_back();
            r.RawType = i.Type;
            r.RequiredCount = i.Count;
            r.Family = i.QueueFamilyIndex;
        }
        // Reserve explicitly pinned queues before automatic requests consume their capacity.
        for (bool pinned : {true, false}) {
            for (auto& req : queueRequests) {
                if (req.Family.has_value() == pinned)
                    req.QueueIndices = AllocateQueueIndicesVulkan(req.RawType, req.RequiredCount, queueFamilyProps, usedCounts, req.Family);
            }
        }
        for (const auto& i : queueRequests) {
            if (i.QueueIndices.size() < i.RequiredCount) {
                RADRAY_ERR_LOG("vk not enough queues for type: {}", i.RawType);
                return nullptr;
            }
        }
        unordered_map<uint32_t, uint32_t> familyQueueCounts;
        for (const auto& i : queueRequests) {
            for (const auto& j : i.QueueIndices) {
                if (familyQueueCounts.contains(j.Family)) {
                    familyQueueCounts[j.Family]++;
                } else {
                    familyQueueCounts[j.Family] = 1;
                }
            }
        }
        size_t all = 0;
        for (const auto& i : familyQueueCounts) {
            all += i.second;
        }
        if (all == 0) {
            RADRAY_ERR_LOG("vk at least one queue is required");
            return nullptr;
        }
        queuePriorities.resize(all, 1.0f);
        all = 0;
        for (const auto& [family, count] : familyQueueCounts) {
            VkDeviceQueueCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            info.pNext = nullptr;
            info.flags = 0;
            info.queueFamilyIndex = family;
            info.queueCount = count;
            info.pQueuePriorities = queuePriorities.data() + all;
            all += count;
            queueInfos.push_back(info);
        }
    }

    auto extProperties = make_unique<ExtPropertiesVulkan>();
    unordered_set<string> needExts;
    vector<VkExtensionProperties> deviceExtsAvailable;
    if (auto vr = EnumerateVectorFromVkFunc(deviceExtsAvailable, vkEnumerateDeviceExtensionProperties, selectPhyDevice.Device, nullptr);
        vr != VK_SUCCESS) {
        RADRAY_ERR_LOG("vkEnumerateDeviceExtensionProperties failed: {}", vr);
        return nullptr;
    }
    const auto& instanceExtensions = g_vkInstance.Get()->Exts;
    if (std::ranges::find(instanceExtensions, VK_KHR_SURFACE_EXTENSION_NAME) != instanceExtensions.end() &&
        IsValidateExtensions(VK_KHR_SWAPCHAIN_EXTENSION_NAME, deviceExtsAvailable))
        needExts.emplace(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (IsValidateExtensions("VK_KHR_portability_subset", deviceExtsAvailable)) {
        needExts.emplace("VK_KHR_portability_subset");
    }
    VkPhysicalDeviceProperties2 deviceProperties2{};
    deviceProperties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    deviceProperties2.pNext = nullptr;
    extProperties->Vulkan11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
    extProperties->Vulkan12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
    AddToHeadVulkanStruct(deviceProperties2, extProperties->Vulkan11);
    AddToHeadVulkanStruct(deviceProperties2, extProperties->Vulkan12);
    if (IsValidateExtensions(VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME, deviceExtsAvailable)) {
        needExts.emplace(VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME);
        extProperties->ConservativeRasterization = VkPhysicalDeviceConservativeRasterizationPropertiesEXT{};
        auto& cr = extProperties->ConservativeRasterization.value();
        cr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONSERVATIVE_RASTERIZATION_PROPERTIES_EXT;
        cr.pNext = nullptr;
        AddToHeadVulkanStruct(deviceProperties2, cr);
    }
    for (const auto& ext : needExts) {
        const char* exts[] = {ext.c_str()};
        if (!IsValidateExtensions(exts, deviceExtsAvailable)) {
            RADRAY_ERR_LOG("vk device extension not supported: {}", ext);
            return nullptr;
        }
    }
    vkGetPhysicalDeviceProperties2(selectPhyDevice.Device, &deviceProperties2);
    extProperties->Vulkan11.pNext = nullptr;
    extProperties->Vulkan12.pNext = nullptr;
    if (extProperties->ConservativeRasterization) extProperties->ConservativeRasterization->pNext = nullptr;

    const bool memoryBudget = IsValidateExtensions(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME, deviceExtsAvailable);
    if (memoryBudget) needExts.emplace(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    const auto externalExtensions = GetVulkanExternalExtensions(deviceExtsAvailable);
    for (const char* extension : externalExtensions) needExts.emplace(extension);
    const bool hasLineRasterization = IsValidateExtensions(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME, deviceExtsAvailable);
    FeatureChainVulkan supportedChain{{}, hasLineRasterization};
    vkGetPhysicalDeviceFeatures2(selectPhyDevice.Device, &supportedChain.Core);
    const auto supportedFeatures = supportedChain.Snapshot();
    const auto selection = SelectDeviceFeaturesVulkan(supportedFeatures, requestedFeatures);
    if (!selection.MissingRequired.empty()) {
        RADRAY_ERR_LOG("Vulkan required features are unsupported: {}", fmt::join(selection.MissingRequired, ", "));
        return nullptr;
    }
    if (selection.Enabled.RectangularLines) needExts.emplace(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME);
    FeatureChainVulkan enabledChain{selection.Enabled};
    PresentationFeaturesVulkan presentation;
    if (needExts.contains(VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        presentation.Enable(selectPhyDevice.Device, deviceExtsAvailable, instanceExtensions, needExts, enabledChain.Core);
    }
    vector<const char*> deviceExts;
    deviceExts.reserve(needExts.size());
    for (const auto& ext : needExts) deviceExts.emplace_back(ext.c_str());
    VkDeviceCreateInfo deviceInfo{};
    deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    deviceInfo.flags = 0;
    deviceInfo.queueCreateInfoCount = static_cast<uint32_t>(queueInfos.size());
    deviceInfo.pQueueCreateInfos = queueInfos.data();
    deviceInfo.enabledLayerCount = 0;
    deviceInfo.ppEnabledLayerNames = nullptr;
    deviceInfo.enabledExtensionCount = static_cast<uint32_t>(deviceExts.size());
    deviceInfo.ppEnabledExtensionNames = deviceExts.data();
    enabledChain.ApplyTo(deviceInfo);

    VkDevice device = VK_NULL_HANDLE;
    VkResult deviceCreateResult = VK_ERROR_UNKNOWN;
    uint32_t exceptionCode = 0;
    if (!_TryCreateVkDevice(
            selectPhyDevice.Device,
            &deviceInfo,
            g_vkInstance->GetAllocationCallbacks(),
            &device,
            deviceCreateResult,
            exceptionCode)) {
        RADRAY_ERR_LOG("vkCreateDevice raised structured exception 0x{:08X}", exceptionCode);
        return nullptr;
    }
    if (deviceCreateResult != VK_SUCCESS) {
        RADRAY_ERR_LOG("vkCreateDevice failed: {}", deviceCreateResult);
        return nullptr;
    }
    auto deviceR = make_shared<DeviceVulkan>(
        g_vkInstance.Get(),
        selectPhyDevice.Device,
        device);
    volkLoadDeviceTable(&deviceR->Ftb, deviceR->Device);
    if (needExts.contains(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
        deviceR->Ftb.vkReleaseSwapchainImagesEXT = deviceR->Ftb.vkReleaseSwapchainImagesKHR;
    deviceR->HasSwapChain = needExts.contains(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    deviceR->SwapChainMaintenance = presentation.Maintenance.swapchainMaintenance1 == VK_TRUE;
    deviceR->LowLatency = needExts.contains(VK_NV_LOW_LATENCY_2_EXTENSION_NAME) && selection.Enabled.Vulkan12.timelineSemaphore &&
                          deviceR->Ftb.vkSetLatencySleepModeNV && deviceR->Ftb.vkLatencySleepNV && deviceR->Ftb.vkSetLatencyMarkerNV && deviceR->Ftb.vkGetLatencyTimingsNV;
    deviceR->PresentId = presentation.Id.presentId;
    deviceR->PresentId2 = presentation.Id2.presentId2;
    deviceR->PresentWait = presentation.Wait.presentWait && presentation.Id.presentId;
    deviceR->PresentWait2 = presentation.Wait2.presentWait2 && presentation.Id2.presentId2;
    deviceR->HdrMetadata = needExts.contains(VK_EXT_HDR_METADATA_EXTENSION_NAME);
    InitializeVulkanExternalFunctions(deviceR.get(), externalExtensions);
    if (const auto missing = GetMissingDeviceFunctionVulkan(deviceR->Ftb); !missing.empty()) {
        RADRAY_ERR_LOG("Vulkan required core device entry point is missing: {}", missing);
        return nullptr;
    }
    VmaVulkanFunctions vmaFunctions{};
    VmaAllocatorCreateInfo vmaCreateInfo{};
    vmaCreateInfo.flags = memoryBudget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0;
    vmaCreateInfo.physicalDevice = deviceR->PhysicalDevice;
    vmaCreateInfo.device = deviceR->Device;
    vmaCreateInfo.preferredLargeHeapBlockSize = 0;
    vmaCreateInfo.pAllocationCallbacks = deviceR->GetAllocationCallbacks();
    vmaCreateInfo.pDeviceMemoryCallbacks = nullptr;
    vmaCreateInfo.pHeapSizeLimit = nullptr;
    vmaCreateInfo.pVulkanFunctions = &vmaFunctions;
    vmaCreateInfo.instance = deviceR->Instance->Instance;
    vmaCreateInfo.vulkanApiVersion = VK_API_VERSION_1_2;
#if VMA_EXTERNAL_MEMORY
    vmaCreateInfo.pTypeExternalMemoryHandleTypes = nullptr;
#endif
    if (auto vr = vmaImportVulkanFunctionsFromVolk(&vmaCreateInfo, &vmaFunctions);
        vr != VK_SUCCESS) {
        RADRAY_ERR_LOG("vmaImportVulkanFunctionsFromVolk failed: {}", vr);
        return nullptr;
    }
    VmaAllocator vma;
    if (auto vr = vmaCreateAllocator(&vmaCreateInfo, &vma);
        vr != VK_SUCCESS) {
        RADRAY_ERR_LOG("vmaCreateAllocator failed: {}", vr);
        return nullptr;
    }
    deviceR->Vma = make_unique<VMA>(vma);
    auto& topology = deviceR->Capabilities.Memory;
    const auto& physical = selectPhyDevice.Memory;
    bool cachedUnified = false;
    for (uint32_t i = 0; i < physical.memoryTypeCount; ++i) {
        const auto& type = physical.memoryTypes[i];
        const auto flags = type.propertyFlags;
        if (!(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) deviceR->HostOnlyMemoryTypeBits |= 1u << i;
        } else if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            deviceR->UploadHeapBits |= 1u << type.heapIndex;
            constexpr auto cached = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
            cachedUnified |= (flags & cached) == cached;
        }
    }
    for (uint32_t i = 0; i < physical.memoryHeapCount; ++i) {
        const auto& heap = physical.memoryHeaps[i];
        if (heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            deviceR->LocalHeapBits |= 1u << i;
            topology.DeviceLocalBytes += heap.size;
        } else {
            topology.HostSharedBytes += heap.size;
        }
        if (deviceR->UploadHeapBits & (1u << i)) topology.HostVisibleDeviceLocalBytes += heap.size;
    }
    if (selectPhyDevice.Properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU || !topology.HostSharedBytes) {
        topology.Architecture = cachedUnified ? MemoryArchitecture::CacheCoherentUMA : MemoryArchitecture::IntegratedUMA;
        topology.HostSharedBytes = 0;
    } else if (topology.HostVisibleDeviceLocalBytes > 512ull * 1024 * 1024 ||
               topology.HostVisibleDeviceLocalBytes >= (topology.DeviceLocalBytes + 1) / 2) {
        topology.Architecture = MemoryArchitecture::DiscreteResizableBar;
    } else {
        deviceR->LocalHeapBits &= ~deviceR->UploadHeapBits;
    }
    for (const auto& i : queueRequests) {
        for (const auto& j : i.QueueIndices) {
            VkQueue queuePtr = VK_NULL_HANDLE;
            deviceR->Ftb.vkGetDeviceQueue(deviceR->Device, j.Family, j.IndexInFamily, &queuePtr);
            auto queue = make_unique<QueueVulkan>(
                deviceR.get(),
                queuePtr,
                j,
                i.RawType,
                queueFamilyProps[j.Family].queueFlags,
                queueFamilyProps[j.Family].minImageTransferGranularity,
                queueFamilyProps[j.Family].timestampValidBits);
            if (deviceR->IsDeviceLost()) return nullptr;
            deviceR->Queues[(size_t)i.RawType].emplace_back(std::move(queue));
        }
    }
    deviceR->SupportedFeatures = supportedFeatures;
    deviceR->EnabledFeatures = enabledChain.Snapshot();
    deviceR->RenderPassCache = make_unique<VulkanRenderPassCache>(deviceR.get(),
                                                                   deviceR->EnabledFeatures.Vulkan12.imagelessFramebuffer ? FramebufferModeVulkan::Imageless : FramebufferModeVulkan::Traditional);
    deviceR->Properties = deviceProperties2.properties;
    deviceR->ExtProperties = *extProperties;
    {
        auto& caps = deviceR->Capabilities;
        const auto& limits = deviceR->Properties.limits;
        caps.Limits = {
            .MaxDrawIndirectCount = deviceR->EnabledFeatures.Core.multiDrawIndirect ? limits.maxDrawIndirectCount : 1u,
            .MaxColorAttachments = limits.maxColorAttachments,
            .MaxVertexInputBindings = limits.maxVertexInputBindings,
            .MaxTexture1DDimension = limits.maxImageDimension1D,
            .MaxTexture2DDimension = limits.maxImageDimension2D,
            .MaxTexture3DDimension = limits.maxImageDimension3D,
            .MaxTextureArrayLayers = limits.maxImageArrayLayers,
            .MaxBufferSize = extProperties->Vulkan11.maxMemoryAllocationSize,
            .MaxUniformBufferRange = limits.maxUniformBufferRange,
            .MaxStorageBufferRange = limits.maxStorageBufferRange,
            .MaxPushConstantBytes = limits.maxPushConstantsSize,
            .BufferCopyOffsetAlignment = 1,
            .TextureDataPlacementAlignment = limits.optimalBufferCopyOffsetAlignment,
            .TextureDataPitchAlignment = static_cast<uint32_t>(limits.optimalBufferCopyRowPitchAlignment),
            .CBufferOffsetAlignment = limits.minUniformBufferOffsetAlignment,
            .StorageBufferOffsetAlignment = limits.minStorageBufferOffsetAlignment,
            .TexelBufferOffsetAlignment = limits.minTexelBufferOffsetAlignment,
            .HostCoherentAtomSize = std::max<uint64_t>(1, limits.nonCoherentAtomSize)};
        caps.Features = {
            .TimestampQueries = false,
            .IndirectDraw = true,
            .IndirectFirstInstance = deviceR->EnabledFeatures.Core.drawIndirectFirstInstance == VK_TRUE,
            .IndirectDispatch = true,
            .SubresourceBarriers = true,
            .IndependentDepthStencilTransitions = deviceR->EnabledFeatures.Vulkan12.separateDepthStencilLayouts != 0,
            .SampleRateShading = deviceR->EnabledFeatures.Core.sampleRateShading != 0,
            .UavMemoryBarrier = true,
            .UavWriteStages = gpu::ShaderStage::Compute,
            .IsLayeredRenderingFromVertexShaderSupported = false};
        caps.Features.SamplerAnisotropy = deviceR->EnabledFeatures.Core.samplerAnisotropy != 0;
        caps.Features.SamplerAnisotropyPointMip = caps.Features.SamplerAnisotropy;
        caps.Features.SamplerMirrorClampToEdge = deviceR->EnabledFeatures.Vulkan12.samplerMirrorClampToEdge != 0;
        caps.Features.SamplerFilterMinmax = deviceR->EnabledFeatures.Vulkan12.samplerFilterMinmax != 0;
        caps.Features.SamplerUnnormalizedCoordinates = caps.Features.SamplerIntegerBorderColor = true;
        caps.Features.NarrowQuadrilateralLines = deviceR->EnabledFeatures.SupportsNarrowQuadrilateralLines(limits.strictLines);
        caps.Limits.MaxSamplerAnisotropy = caps.Features.SamplerAnisotropy ? limits.maxSamplerAnisotropy : 1.0f;
        const float maxSamplerLodBias = needExts.contains("VK_KHR_portability_subset") ? 0.0f : limits.maxSamplerLodBias;
        caps.Limits.MinSamplerLodBias = -maxSamplerLodBias;
        caps.Limits.MaxSamplerLodBias = maxSamplerLodBias;
        if (deviceR->EnabledFeatures.Core.fragmentStoresAndAtomics) {
            caps.Features.UavWriteStages |= gpu::ShaderStage::Pixel;
        }
        if (deviceR->EnabledFeatures.Core.vertexPipelineStoresAndAtomics) {
            caps.Features.UavWriteStages |= gpu::ShaderStage::Vertex;
        }
        for (size_t index = 0; index < deviceR->Queues.size(); ++index) {
            const auto& queues = deviceR->Queues[index];
            auto& queueCaps = caps.Queues[index];
            queueCaps.CreatedCount = static_cast<uint32_t>(queues.size());
            queueCaps.Dedicated = !queues.empty() && index != static_cast<size_t>(QueueType::Direct);
            for (const auto& queue : queues) {
                const auto& family = queueFamilyProps[queue->Family.Family];
                const VkQueueFlags unwanted = index == static_cast<size_t>(QueueType::Copy)
                                                  ? uint32_t{VK_QUEUE_GRAPHICS_BIT} | uint32_t{VK_QUEUE_COMPUTE_BIT}
                                                  : uint32_t{VK_QUEUE_GRAPHICS_BIT};
                queueCaps.Dedicated &= (family.queueFlags & unwanted) == 0;
                if (family.timestampValidBits > 0) caps.Features.TimestampQueries = true;
            }
        }
    }
    {
        DeviceDetail& detail = deviceR->Capabilities.Detail;
        const auto& props = selectPhyDevice.Properties;
        detail.GpuName = props.deviceName;
        detail.VendorId = props.vendorID;
        detail.DriverVersion = fmt::format("{}", props.driverVersion);
        detail.IsSoftware = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    }
    RADRAY_INFO_LOG("========== Feature ==========");
    {
        auto apiVersion = selectPhyDevice.Properties.apiVersion;
        RADRAY_INFO_LOG("Vulkan API Version: {}.{}.{}", VK_API_VERSION_MAJOR(apiVersion), VK_API_VERSION_MINOR(apiVersion), VK_API_VERSION_PATCH(apiVersion));
    }
    {
        const auto& driver = extProperties->Vulkan12;
        const auto& conformance = driver.conformanceVersion;
        RADRAY_INFO_LOG("Driver: id={}, name={}, info={}", static_cast<uint32_t>(driver.driverID), driver.driverName, driver.driverInfo);
        RADRAY_INFO_LOG("Driver Version (raw): {}", deviceR->Properties.driverVersion);
        RADRAY_INFO_LOG("Conformance Version: {}.{}.{}.{}", conformance.major, conformance.minor, conformance.subminor, conformance.patch);
    }
    RADRAY_INFO_LOG("Enabled Features (API baseline 1.2): {}", fmt::join(selection.EnabledNames, ", "));
    RADRAY_INFO_LOG("Narrow Quadrilateral Lines: {}", deviceR->Capabilities.Features.NarrowQuadrilateralLines);
    RADRAY_INFO_LOG("Physical Device Type: {}", selectPhyDevice.Properties.deviceType);
    RADRAY_INFO_LOG("Queue:");
    for (size_t i = 0; i < deviceR->Queues.size(); ++i) {
        const auto& queues = deviceR->Queues[i];
        QueueType type = static_cast<QueueType>(i);
        if (!queues.empty()) {
            RADRAY_INFO_LOG("\t{}: {}", type, queues.size());
        }
    }
    RADRAY_INFO_LOG("Conservative Rasterization: {}", deviceR->ExtProperties.ConservativeRasterization.has_value() ? true : false);
    RADRAY_INFO_LOG(
        "Layered Rendering From Vertex Shader: {}",
        deviceR->Capabilities.Features.IsLayeredRenderingFromVertexShaderSupported);
    RADRAY_INFO_LOG("=============================");
    return deviceR;
}

// == Queue / CommandPool / CommandBuffer 与 barrier ==

#ifdef RADRAY_ENABLE_PROFILER
struct CommandBufferVulkan::ProfilerZoneStack {
    // VkCtxScope is not movable; keep them in a deque so pushes never relocate open zones.
    deque<tracy::VkCtxScope> Zones;
};
#endif

QueueVulkan::QueueVulkan(
    DeviceVulkan* device,
    VkQueue queue,
    QueueIndexInFamily family,
    QueueType type,
    VkQueueFlags queueFlags,
    VkExtent3D minImageTransferGranularity,
    uint32_t timestampValidBits) noexcept
    : Device(device),
      Queue(queue),
      Family(family),
      Type(type),
      QueueFlags(queueFlags),
      MinImageTransferGranularity(minImageTransferGranularity),
      TimestampValidBits(timestampValidBits) {
#ifdef RADRAY_ENABLE_PROFILER
    // Context creation records a calibration command buffer several times (implicit resets) and waits for
    // the queue; a transient, resettable pool is enough.
    if (Type == QueueType::Copy || timestampValidBits == 0 || (QueueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == 0) return;
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = Family.Family;
    VkCommandPool pool{VK_NULL_HANDLE};
    const auto poolResult = Device->Ftb.vkCreateCommandPool(Device->Device, &poolInfo, Device->GetAllocationCallbacks(), &pool);
    if (poolResult != VK_SUCCESS) {
        Device->MarkDeviceLost(poolResult, "profiler vkCreateCommandPool");
        return;
    }
    VkCommandBufferAllocateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    bufferInfo.commandPool = pool;
    bufferInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    bufferInfo.commandBufferCount = 1;
    VkCommandBuffer cmdBuf{VK_NULL_HANDLE};
    const auto bufferResult = Device->Ftb.vkAllocateCommandBuffers(Device->Device, &bufferInfo, &cmdBuf);
    if (bufferResult == VK_SUCCESS) {
        ProfilerContext = TracyVkContext(Device->Instance->Instance, Device->PhysicalDevice, Device->Device, Queue, cmdBuf,
                                          vkGetInstanceProcAddr, vkGetDeviceProcAddr);
        const auto name = radray::format("Vulkan {}", Type);
        TracyVkContextName(static_cast<TracyVkCtx>(ProfilerContext), name.c_str(), static_cast<uint16_t>(name.size()));
    } else {
        Device->MarkDeviceLost(bufferResult, "profiler vkAllocateCommandBuffers");
    }
    Device->DestroyNative(pool, Device->Ftb.vkDestroyCommandPool);
#else
    RADRAY_UNUSED(timestampValidBits);
#endif
}

QueueVulkan::~QueueVulkan() noexcept {
    this->DestroyImpl();
}

bool QueueVulkan::IsValid() const noexcept {
    return Queue != VK_NULL_HANDLE;
}

void QueueVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

bool QueueVulkan::Submit(const CommandQueueSubmitDescriptor& desc) noexcept {
    RADRAY_PROFILE_SCOPE_N("QueueVulkan::Submit");
    if (Device->IsDeviceLost()) return false;
    InlineVector<VkCommandBuffer, 8> cmdBufs;
    cmdBufs.reserve(desc.CmdBuffers.size());
    for (auto i : desc.CmdBuffers) {
        auto* cmdBuffer = static_cast<CommandBufferVulkan*>(i);
        cmdBufs.emplace_back(cmdBuffer->CmdBuffer);
    }

    InlineVector<VkSemaphore, 8> waitSemaphores;
    InlineVector<VkSemaphore, 8> signalSemaphores;
    InlineVector<uint64_t, 8> waitValues;
    InlineVector<uint64_t, 8> signalValues;
    InlineVector<VkPipelineStageFlags, 8> waitStages;
    bool useTimelineSubmit = false;

    for (const auto& wait : desc.VulkanWaitSemaphores) {
        auto* waitSync = static_cast<VulkanBinarySemaphoreVulkan*>(wait.Target);
        waitSemaphores.emplace_back(waitSync->Native->Semaphore);
        waitStages.emplace_back(PipelineStagesToVulkan(wait.DstStages));
        waitValues.emplace_back(0);
    }

    for (const auto& wait : desc.WaitFences) {
        auto* fenceObj = CastVkObject(wait.Target);
        useTimelineSubmit = true;
        waitSemaphores.emplace_back(fenceObj->Fence->Semaphore);
        waitValues.emplace_back(wait.Value);
        waitStages.emplace_back(PipelineStagesToVulkan(wait.DstStages));
    }

    for (auto* syncObj : desc.VulkanSignalSemaphores) {
        auto* signalSync = static_cast<VulkanBinarySemaphoreVulkan*>(syncObj);
        signalSemaphores.emplace_back(signalSync->Native->Semaphore);
        signalValues.emplace_back(0);
    }

    VkFence submitFence = VK_NULL_HANDLE;
    for (const auto& signal : desc.SignalFences) {
        auto* fenceObj = CastVkObject(signal.Target);
        useTimelineSubmit = true;
        signalSemaphores.emplace_back(fenceObj->Fence->Semaphore);
        signalValues.emplace_back(signal.Value);
    }

    VkTimelineSemaphoreSubmitInfo timelineInfo{};
    if (useTimelineSubmit) {
        timelineInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        timelineInfo.pNext = nullptr;
        timelineInfo.waitSemaphoreValueCount = static_cast<uint32_t>(waitValues.size());
        timelineInfo.pWaitSemaphoreValues = waitValues.empty() ? nullptr : waitValues.data();
        timelineInfo.signalSemaphoreValueCount = static_cast<uint32_t>(signalValues.size());
        timelineInfo.pSignalSemaphoreValues = signalValues.empty() ? nullptr : signalValues.data();
    }

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.pNext = useTimelineSubmit ? &timelineInfo : nullptr;
    VkLatencySubmissionPresentIdNV latency{VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV, submitInfo.pNext, desc.LatencyFrameId.value_or(0)};
    if (latency.presentID && Device->LowLatency) submitInfo.pNext = &latency;
    submitInfo.waitSemaphoreCount = static_cast<uint32_t>(waitSemaphores.size());
    submitInfo.pWaitSemaphores = waitSemaphores.empty() ? nullptr : waitSemaphores.data();
    submitInfo.pWaitDstStageMask = waitStages.empty() ? nullptr : waitStages.data();
    submitInfo.commandBufferCount = static_cast<uint32_t>(cmdBufs.size());
    submitInfo.pCommandBuffers = cmdBufs.empty() ? nullptr : cmdBufs.data();
    submitInfo.signalSemaphoreCount = static_cast<uint32_t>(signalSemaphores.size());
    submitInfo.pSignalSemaphores = signalSemaphores.empty() ? nullptr : signalSemaphores.data();

    std::lock_guard lock{Mutex};
    if (Device->IsDeviceLost()) return false;
    if (auto vr = Device->Ftb.vkQueueSubmit(Queue, 1, &submitInfo, submitFence);
        vr != VK_SUCCESS) {
        if (Device->MarkDeviceLost(vr, "vkQueueSubmit")) return false;
        RADRAY_ABORT("vkQueueSubmit failed: {}", vr);
    }
    return true;
}

void QueueVulkan::Wait() noexcept {
    std::lock_guard lock{Mutex};
    if (Device->IsDeviceLost()) return;
    if (auto vr = Device->Ftb.vkQueueWaitIdle(Queue);
        vr != VK_SUCCESS) {
        if (Device->MarkDeviceLost(vr, "vkQueueWaitIdle")) return;
        RADRAY_ABORT("vkQueueWaitIdle failed: {}", vr);
    }
}

QueueType QueueVulkan::GetQueueType() const noexcept {
    return Type;
}

uint32_t QueueVulkan::GetTimestampValidBits() const noexcept {
    return TimestampValidBits;
}

TimestampClockCalibrationResult QueueVulkan::GetTimestampClockCalibration() const noexcept {
    return {.Status = TimestampClockCalibrationStatus::Unsupported};
}

void QueueVulkan::DestroyImpl() noexcept {
#ifdef RADRAY_ENABLE_PROFILER
    if (ProfilerContext != nullptr) {
        Device->DestroyProfilerContext(ProfilerContext);
        ProfilerContext = nullptr;
    }
#endif
    Queue = VK_NULL_HANDLE;
}

CommandAllocatorVulkan::CommandAllocatorVulkan(
    DeviceVulkan* device,
    QueueVulkan* queue,
    VkCommandPool cmdPool) noexcept
    : Device(device), Queue(queue),
      CmdPool(cmdPool) {}

CommandAllocatorVulkan::~CommandAllocatorVulkan() noexcept {
    this->DestroyImpl();
}

bool CommandAllocatorVulkan::IsValid() const noexcept {
    return CmdPool != VK_NULL_HANDLE;
}

void CommandAllocatorVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void CommandAllocatorVulkan::SetDebugName(std::string_view name) noexcept {
    Device->SetObjectName(name, CmdPool);
}

void CommandAllocatorVulkan::Reset() noexcept {
    RADRAY_PROFILE_SCOPE_N("CommandAllocatorVulkan::Reset");
    Device->ResetCommandPool(CmdPool, Used);
    Used = false;
    if (HasRenderScopes) {
        for (auto* child : Children) {
            child->ReleaseRenderScopeReferences();
        }
        HasRenderScopes = false;
    }
}

void CommandAllocatorVulkan::DestroyImpl() noexcept {
    if (CmdPool != VK_NULL_HANDLE) {
        Device->DestroyNative(CmdPool, Device->Ftb.vkDestroyCommandPool);
        CmdPool = VK_NULL_HANDLE;
    }
}

CommandBufferVulkan::CommandBufferVulkan(
    DeviceVulkan* device,
    QueueVulkan* queue,
    CommandAllocatorVulkan* cmdPool,
    VkCommandBuffer cmdBuffer) noexcept
    : Device(device),
#ifdef RADRAY_ENABLE_PROFILER
      Queue(queue),
#endif
      CmdPool(cmdPool),
      CmdBuffer(cmdBuffer) {
    CmdPool->Children.push_back(this);
#ifdef RADRAY_ENABLE_PROFILER
    ProfilerZones = make_unique<ProfilerZoneStack>();
#else
    (void)queue;
#endif
}

CommandBufferVulkan::~CommandBufferVulkan() noexcept {
    this->DestroyImpl();
}

bool CommandBufferVulkan::IsValid() const noexcept {
    return CmdBuffer != VK_NULL_HANDLE;
}

void CommandBufferVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void CommandBufferVulkan::SetDebugName(std::string_view name) noexcept {
    Device->SetObjectName(name, CmdBuffer);
}

void CommandBufferVulkan::DestroyImpl() noexcept {
    if (CmdBuffer == VK_NULL_HANDLE) return;
    std::erase(CmdPool->Children, this);
#ifdef RADRAY_ENABLE_PROFILER
    // Open zones would record end timestamps into a buffer that is being freed; drop them.
    if (!ProfilerZones->Zones.empty()) {
        RADRAY_WARN_LOG("vk command buffer destroyed with {} open profiler zones", ProfilerZones->Zones.size());
        ProfilerZones->Zones.clear();
    }
#endif
    Device->FreeCommandBuffer(CmdPool->CmdPool, CmdBuffer);
    CmdBuffer = VK_NULL_HANDLE;
    ReleaseRenderScopeReferences();
}

void CommandBufferVulkan::ReleaseRenderScopeReferences() noexcept {
    FramebufferPins.clear();
    PassPins.clear();
    Device->RenderPassCache->UnpinViews(AttachmentViewPins);
    AttachmentViewPins.clear();
}

void CommandBufferVulkan::Begin() noexcept {
    if (Device->IsDeviceLost()) return;
    CmdPool->Used = true;
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.pNext = nullptr;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    beginInfo.pInheritanceInfo = nullptr;
    if (auto vr = Device->Ftb.vkBeginCommandBuffer(CmdBuffer, &beginInfo);
        vr != VK_SUCCESS) {
        if (Device->MarkDeviceLost(vr, "vkBeginCommandBuffer")) return;
        RADRAY_ABORT("vkBeginCommandBuffer failed: {}", vr);
    }
#ifdef RADRAY_ENABLE_PROFILER
    // Collect finished timestamps and recycle query slots; the reset must be recorded into a live command buffer.
    if (Queue->ProfilerContext != nullptr) TracyVkCollect(static_cast<TracyVkCtx>(Queue->ProfilerContext), CmdBuffer);
#endif
}

void CommandBufferVulkan::End() noexcept {
    if (Device->IsDeviceLost()) return;
#ifdef RADRAY_ENABLE_PROFILER
    // Zone end timestamps must be recorded before vkEndCommandBuffer; unbalanced groups are closed here.
    ProfilerZones->Zones.clear();
#endif
    if (auto vr = Device->Ftb.vkEndCommandBuffer(CmdBuffer);
        vr != VK_SUCCESS) {
        if (Device->MarkDeviceLost(vr, "vkEndCommandBuffer")) return;
        RADRAY_ABORT("vkEndCommandBuffer failed: {}", vr);
    }
}

bool SupportsLayoutVulkan(VkImageLayout layout, VkImageUsageFlags usage, TextureAspects aspects, bool separate) noexcept {
    const bool color = aspects == TextureAspect::Color;
    const bool depth = (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && !color;
    switch (layout) {
        case VK_IMAGE_LAYOUT_GENERAL:
        case VK_IMAGE_LAYOUT_UNDEFINED: return true;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return color;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return color && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL: return separate && depth && aspects == TextureAspect::Depth;
        case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL: return separate && depth && aspects == TextureAspect::Stencil;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL: return depth;
        default: return false;
    }
}

bool TextureBarrierCommandVulkan(CommandBuffer& command, const TextureBarrierVulkan& b) noexcept {
    auto* cmd = dynamic_cast<CommandBufferVulkan*>(&command);
    if (!cmd) return detail::RecordValidationTextureBarrier(command, b);
    auto* image = dynamic_cast<ImageVulkan*>(b.Target);
    if (!image || image->Device != cmd->Device || !image->IsValid() || cmd->Device->IsDeviceLost() ||
        !b.SrcStages || !b.DstStages || b.After == VK_IMAGE_LAYOUT_UNDEFINED) return false;
    if (!ArePipelineStagesSupportedVulkan(b.SrcStages | b.DstStages, cmd->CmdPool->Queue->QueueFlags) ||
        !AreAccessFlagsSupportedVulkan(b.SrcStages, b.SrcAccess) || !AreAccessFlagsSupportedVulkan(b.DstStages, b.DstAccess)) return false;
    const auto range = NormalizeSubresourceRange(image->GetDesc(), b.Range);
    const bool separate = cmd->Device->EnabledFeatures.Vulkan12.separateDepthStencilLayouts != 0;
    if (!range || (!separate && range->Aspects != GetTextureFormatAspects(image->Format)) ||
        !SupportsLayoutVulkan(b.Before, image->NativeUsage, range->Aspects, separate) ||
        !SupportsLayoutVulkan(b.After, image->NativeUsage, range->Aspects, separate)) return false;
    const bool acquire = b.Ownership == ExternalOwnershipTransfer::Acquire;
    const bool release = b.Ownership == ExternalOwnershipTransfer::Release;
    if (b.Ownership != ExternalOwnershipTransfer::None &&
        ((!acquire && !release) || b.Before != VK_IMAGE_LAYOUT_GENERAL || b.After != VK_IMAGE_LAYOUT_GENERAL)) return false;
    const auto family = cmd->CmdPool->Queue->Family.Family;
    const auto source = acquire ? VK_QUEUE_FAMILY_EXTERNAL : (release ? family : VK_QUEUE_FAMILY_IGNORED);
    const auto destination = release ? VK_QUEUE_FAMILY_EXTERNAL : (acquire ? family : VK_QUEUE_FAMILY_IGNORED);
    const VkImageMemoryBarrier native{
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, b.SrcAccess, b.DstAccess, b.Before, b.After, source, destination, image->Image, {range->Aspects.value(), range->BaseMipLevel, range->MipLevelCount, range->BaseArrayLayer, range->ArrayLayerCount}};
    cmd->Device->Ftb.vkCmdPipelineBarrier(cmd->CmdBuffer, b.SrcStages, b.DstStages, 0, 0, nullptr, 0, nullptr, 1, &native);
    return true;
}

void CommandBufferVulkan::ResourceBarrier(std::span<const ResourceBarrierDescriptor> barriers) noexcept {
    const auto externalTransfer = [](const ResourceBarrierDescriptor& b) {
        return std::visit([](const auto& value) {
            if constexpr (requires { value.ExternalTransfer; })
                return value.ExternalTransfer != ExternalOwnershipTransfer::None;
            else
                return false;
        },
                          b);
    };
    if (std::any_of(barriers.begin(), barriers.end(), externalTransfer)) {
        for (const auto& b : barriers) {
            if (!externalTransfer(b)) {
                ResourceBarrier({&b, 1});
                continue;
            }
            std::visit([&](const auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (!std::is_same_v<T, BarrierUavDescriptor>) {
                    const bool acquire = value.ExternalTransfer == ExternalOwnershipTransfer::Acquire;
                    auto local = value;
                    local.ExternalTransfer = ExternalOwnershipTransfer::None;
                    const ResourceBarrierDescriptor localBarrier = local;
                    const auto transition = [&] { if (local.Before != local.After) ResourceBarrier({&localBarrier, 1}); };
                    if (!acquire) transition();
                    const auto source = acquire ? VK_QUEUE_FAMILY_EXTERNAL : CmdPool->Queue->Family.Family;
                    const auto destination = acquire ? CmdPool->Queue->Family.Family : VK_QUEUE_FAMILY_EXTERNAL;
                    const VkAccessFlags access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                    if constexpr (std::is_same_v<T, BarrierBufferDescriptor>) {
                        const auto* buffer = CastVkObject(value.Target);
                        const VkBufferMemoryBarrier native{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, acquire ? 0u : access, acquire ? access : 0u,
                                                           source, destination, buffer->Buffer, 0, buffer->ReqSize};
                        Device->Ftb.vkCmdPipelineBarrier(CmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 1, &native, 0, nullptr);
                    } else {
                        const auto* image = CastVkObject(value.Target);
                        const auto range = ResolveSubresourceRange(image->GetDesc(), value.Range);
                        const VkImageMemoryBarrier native{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, acquire ? 0u : access, acquire ? access : 0u, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, source, destination, image->Image, {range.Aspects.value(), range.BaseMipLevel, range.MipLevelCount, range.BaseArrayLayer, range.ArrayLayerCount}};
                        Device->Ftb.vkCmdPipelineBarrier(CmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &native);
                    }
                    if (acquire) transition();
                }
            },
                       b);
        }
        return;
    }
    const auto shaderStages = [this](VkPipelineStageFlags native, ShaderStages stages) {
        return ResolveShaderPipelineStagesVulkan(native, stages, CmdPool->Queue->QueueFlags);
    };
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;
    InlineVector<VkBufferMemoryBarrier, 8> bufferBarriers;
    InlineVector<VkImageMemoryBarrier, 8> imageBarriers;
    bool uavMemoryBarrier = false;
    bufferBarriers.reserve(barriers.size());
    imageBarriers.reserve(barriers.size());
    for (const auto& v : barriers) {
        if (const auto* bb = std::get_if<BarrierBufferDescriptor>(&v)) {
            auto buf = CastVkObject(bb->Target);
            auto& bufBarrier = bufferBarriers.emplace_back();
            bufBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            bufBarrier.pNext = nullptr;
            bufBarrier.srcAccessMask = BufferStateToAccessFlags(bb->Before);
            bufBarrier.dstAccessMask = BufferStateToAccessFlags(bb->After);
            bufBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bufBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bufBarrier.buffer = buf->Buffer;
            bufBarrier.offset = bb->Range.Offset;
            bufBarrier.size = bb->Range.Size == BufferRange::All() ? buf->ReqSize - bb->Range.Offset : bb->Range.Size;

            auto srcStage = shaderStages(BufferStateToPipelineStageFlags(bb->Before), bb->BeforeStages);
            auto dstStage = shaderStages(BufferStateToPipelineStageFlags(bb->After), bb->AfterStages);
            srcStageMask |= bb->AfterQueueWait ? srcStage | dstStage : srcStage;
            dstStageMask |= dstStage;
        } else if (const auto* tb = std::get_if<BarrierTextureDescriptor>(&v)) {
            auto tex = CastVkObject(tb->Target);
            const auto normalized = ResolveSubresourceRange(tex->GetDesc(), tb->Range);
            const bool separate = Device->EnabledFeatures.Vulkan12.separateDepthStencilLayouts != 0;
            const auto allAspects = GetTextureFormatAspects(tex->Format);
            if (!separate && allAspects.HasFlag(TextureAspect::Stencil) && normalized.Aspects != allAspects) {
                RADRAY_ERR_LOG("Independent depth/stencil transition requires separateDepthStencilLayouts");
                return;
            }
            const auto add = [&](TextureAspects aspects, TextureStates before, TextureStates after) {
                VkImageMemoryBarrier imgBarrier{};
                imgBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                imgBarrier.srcAccessMask = TextureStateToAccessFlags(before);
                imgBarrier.dstAccessMask = TextureStateToAccessFlags(after);
                const auto aspect = static_cast<TextureAspect>(aspects.value());
                imgBarrier.oldLayout = TextureStateToLayout(before, tex->Format, aspect, separate);
                imgBarrier.newLayout = TextureStateToLayout(after, tex->Format, aspect, separate);
                imgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                imgBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                imgBarrier.image = tex->Image;
                imgBarrier.subresourceRange = {aspects.value(), normalized.BaseMipLevel, normalized.MipLevelCount, normalized.BaseArrayLayer, normalized.ArrayLayerCount};
                const auto dstStage = shaderStages(TextureStateToPipelineStageFlags(after, false), tb->AfterStages);
                if (tex->IsSwapchainImage && (before == TextureState::Undefined || before == TextureState::Present)) {
                    // Chain the acquire wait to the layout transition at the image's first use.
                    imgBarrier.srcAccessMask = 0;
                    Device->Ftb.vkCmdPipelineBarrier(CmdBuffer, dstStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &imgBarrier);
                    return;
                }
                imageBarriers.push_back(imgBarrier);
                if (tb->AfterQueueWait) srcStageMask |= dstStage;
                srcStageMask |= shaderStages(TextureStateToPipelineStageFlags(before, true), tb->BeforeStages);
                dstStageMask |= dstStage;
            };
            if (separate && IsDepthStencilFormat(tex->Format)) {
                for (auto aspect : {TextureAspect::Depth, TextureAspect::Stencil}) {
                    if (normalized.Aspects.HasFlag(aspect)) add(aspect, TextureStateForAspect(tb->Before, aspect), TextureStateForAspect(tb->After, aspect));
                }
            } else
                add(normalized.Aspects, tb->Before, tb->After);
        } else if (const auto* uav = std::get_if<BarrierUavDescriptor>(&v); uav != nullptr) {
            uavMemoryBarrier = true;
            srcStageMask |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            dstStageMask |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
    }
    if (!bufferBarriers.empty() || !imageBarriers.empty() || uavMemoryBarrier) {
        const VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
        Device->Ftb.vkCmdPipelineBarrier(
            CmdBuffer,
            srcStageMask,
            dstStageMask,
            0,
            uavMemoryBarrier ? 1u : 0u, uavMemoryBarrier ? &memory : nullptr,
            static_cast<uint32_t>(bufferBarriers.size()), bufferBarriers.empty() ? nullptr : bufferBarriers.data(),
            static_cast<uint32_t>(imageBarriers.size()), imageBarriers.empty() ? nullptr : imageBarriers.data());
    }
}

void CommandBufferVulkan::PushDebugGroup(std::string_view name) noexcept {
#ifdef RADRAY_ENABLE_PROFILER
    if (Queue->ProfilerContext != nullptr) {
        ProfilerZones->Zones.emplace_back(
            static_cast<TracyVkCtx>(Queue->ProfilerContext), TracyLine, TracyFile, strlen(TracyFile), TracyFunction, strlen(TracyFunction),
            name.data(), name.size(), CmdBuffer, TimestampQueryWidth == 1);
    }
#endif
    const auto& extensions = Device->Instance->Exts;
    if (!vkCmdBeginDebugUtilsLabelEXT ||
        std::find(extensions.begin(), extensions.end(), VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == extensions.end()) return;
    const string ownedName{name};
    const VkDebugUtilsLabelEXT label{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT, nullptr, ownedName.c_str(), {0.2f, 0.5f, 0.8f, 1.0f}};
    vkCmdBeginDebugUtilsLabelEXT(CmdBuffer, &label);
}

void CommandBufferVulkan::PopDebugGroup() noexcept {
#ifdef RADRAY_ENABLE_PROFILER
    if (!ProfilerZones->Zones.empty()) ProfilerZones->Zones.pop_back();
#endif
    const auto& extensions = Device->Instance->Exts;
    if (!vkCmdEndDebugUtilsLabelEXT ||
        std::find(extensions.begin(), extensions.end(), VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == extensions.end()) return;
    vkCmdEndDebugUtilsLabelEXT(CmdBuffer);
}

// == 编码器 / RenderPass / Framebuffer ==

Nullable<unique_ptr<GraphicsCommandEncoder>> CommandBufferVulkan::BeginRenderPass(const RenderPassBeginDescriptor& desc) noexcept {
    return BeginRenderPass(desc, nullptr);
}

Nullable<unique_ptr<GraphicsCommandEncoder>> CommandBufferVulkan::BeginRenderPass(const RenderPassBeginDescriptor& desc, Nullable<const RenderPassInstanceVulkan*> instance) noexcept {
    AttachmentSignature signature;
    if (instance) {
        if (!ValidateRenderPassInstanceVulkan(desc, *instance.Get(), *Device)) return nullptr;
    } else {
        if (desc.Colors.empty() && !desc.DepthStencil) return nullptr;
        for (const auto& color : desc.Colors) signature.Colors.push_back(color.View->GetDesc().Format);
        if (desc.DepthStencil) signature.DepthStencil = desc.DepthStencil->View->GetDesc().Format;
        signature.Samples = (desc.Colors.empty() ? desc.DepthStencil->View : desc.Colors.front().View)->GetDesc().Target->GetDesc().SampleCount;
    }
    FramebufferKeyVulkan key{signature, {}, desc.Width, desc.Height, desc.Layers, {}, {}, {}};
    InlineVector<VkImageView, 8> views;
    InlineVector<uint64_t, 8> newViewPins;
    const bool imageless = Device->RenderPassCache->IsImageless();
    const auto addView = [&](TextureView* raw) {
        auto* view = static_cast<ImageViewVulkan*>(raw);
        views.push_back(view->ImageView);
        key.Formats.push_back(view->Mdesc.Format);
        if (std::find(AttachmentViewPins.begin(), AttachmentViewPins.end(), view->ViewId) == AttachmentViewPins.end() &&
            std::find(newViewPins.begin(), newViewPins.end(), view->ViewId) == newViewPins.end()) newViewPins.push_back(view->ViewId);
        if (imageless) {
            const auto* image = view->Image;
            const auto& range = view->NativeRange;
            key.Attachments.push_back({image->CreateFlags, view->NativeUsage,
                                       std::max(1u, image->Width >> range.BaseMipLevel),
                                       std::max(1u, image->Height >> range.BaseMipLevel), range.ArrayLayerCount});
        } else {
            key.Views.push_back(view->ViewId);
        }
    };
    InlineVector<VkClearValue, 8> clears;
    RenderPassExecutionKeyVulkan ordinary;
    if (instance) {
        key.Layout = instance.Get()->Layout->GetCompatibilityKey();
        for (const auto& a : instance.Get()->Attachments) {
            addView(a.View);
            clears.push_back(a.Clear);
        }
    } else {
        for (const auto& color : desc.Colors) addView(color.View);
        if (desc.DepthStencil) addView(desc.DepthStencil->View);
        for (const auto& color : desc.Colors)
            if (color.ResolveTarget) addView(color.ResolveTarget.Get());
        if (desc.DepthStencil && desc.DepthStencil->Resolve) addView(desc.DepthStencil->Resolve->Target);
        ordinary = RenderPassExecutionKeyVulkan::Build(desc, signature);
    }
    const auto& passKey = instance ? instance.Get()->Layout->GetPass().Key : ordinary;
    auto [pass, framebuffer] = Device->RenderPassCache->AcquireScope(passKey, key, views, newViewPins, desc.Name);
    if (!framebuffer) return nullptr;
    for (size_t i = 0; i < desc.Colors.size(); ++i) {
        const auto& value = desc.Colors[i].Clear;
        VkClearValue clear{};
        for (uint32_t c = 0; c < 4; ++c) {
            if (IsUintFormat(signature.Colors[i]))
                clear.color.uint32[c] = static_cast<uint32_t>(value.Value[c]);
            else if (IsSintFormat(signature.Colors[i]))
                clear.color.int32[c] = static_cast<int32_t>(value.Value[c]);
            else
                clear.color.float32[c] = value.Value[c];
        }
        clears.push_back(clear);
    }
    if (desc.DepthStencil) {
        VkClearValue clear{};
        clear.depthStencil = {desc.DepthStencil->Clear.Depth, desc.DepthStencil->Clear.Stencil};
        clears.push_back(clear);
    }
    const auto area = desc.RenderArea.value_or(Rect{0, 0, desc.Width, desc.Height});
    auto encoder = make_unique<SimulateCommandEncoderVulkan>(Device, this);
    encoder->Framebuffer = framebuffer.Get();
    if (instance) {
        encoder->RenderLayout = instance.Get()->Layout;
        TimestampQueryWidth = encoder->RenderLayout->GetDesc().Subpasses.front().GetTimestampQueryWidth();
        for (const auto& a : instance.Get()->Attachments) encoder->Attachments.push_back(a.View);
    }
    const auto nativePass = pass->Native;
    const auto nativeFramebuffer = framebuffer->Native;
    AttachmentViewPins.insert(AttachmentViewPins.end(), newViewPins.begin(), newViewPins.end());
    if (std::none_of(PassPins.begin(), PassPins.end(), [&](const auto& pin) { return pin.Get() == pass.Get(); })) PassPins.push_back(std::move(pass));
    if (std::none_of(FramebufferPins.begin(), FramebufferPins.end(), [&](const auto& pin) { return pin.Get() == framebuffer.Get(); })) FramebufferPins.push_back(std::move(framebuffer));
    CmdPool->HasRenderScopes = true;
    VkRenderPassBeginInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    const VkRenderPassAttachmentBeginInfo attachmentInfo{VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO, nullptr,
                                                         static_cast<uint32_t>(views.size()), views.data()};
    if (imageless) info.pNext = &attachmentInfo;
    info.renderPass = nativePass;
    info.framebuffer = nativeFramebuffer;
    info.renderArea = {{area.X, area.Y}, {area.Width, area.Height}};
    info.clearValueCount = static_cast<uint32_t>(clears.size());
    info.pClearValues = clears.data();
    const VkSubpassBeginInfo begin{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO, nullptr, VK_SUBPASS_CONTENTS_INLINE};
    Device->Ftb.vkCmdBeginRenderPass2(CmdBuffer, &info, &begin);
    encoder->SetStencilReference(0);
    return encoder;
}

void CommandBufferVulkan::EndRenderPass(unique_ptr<GraphicsCommandEncoder> encoder) noexcept {
    // A failed callback still has to close the native render pass at its last subpass.
    auto& native = *static_cast<SimulateCommandEncoderVulkan*>(encoder.get());
    while (native.RenderLayout && native.SubpassIndex + 1 < native.RenderLayout->GetDesc().Subpasses.size()) native.NextSubpass();
    const VkSubpassEndInfo end{VK_STRUCTURE_TYPE_SUBPASS_END_INFO, nullptr};
    Device->Ftb.vkCmdEndRenderPass2(CmdBuffer, &end);
    TimestampQueryWidth = 1;
    encoder.reset();
}

Nullable<unique_ptr<ComputeCommandEncoder>> CommandBufferVulkan::BeginComputePass() noexcept {
    auto encoder = make_unique<SimulateComputeEncoderVulkan>(Device, this);
    return encoder;
}

void CommandBufferVulkan::EndComputePass(unique_ptr<ComputeCommandEncoder> encoder) noexcept {
    encoder.reset();
}

void CommandBufferVulkan::CopyBufferToBuffer(Buffer* dst_, uint64_t dstOffset, Buffer* src_, uint64_t srcOffset, uint64_t size) noexcept {
    auto dst = CastVkObject(dst_);
    auto src = CastVkObject(src_);
    VkBufferCopy copyInfo{};
    copyInfo.srcOffset = srcOffset;
    copyInfo.dstOffset = dstOffset;
    copyInfo.size = size;
    Device->Ftb.vkCmdCopyBuffer(CmdBuffer, src->Buffer, dst->Buffer, 1, &copyInfo);
}

bool CommandBufferVulkan::CopyBufferToTextureRegion(const BufferToTextureCopyDescriptor& desc) noexcept {
    auto src = CastVkObject(desc.Source);
    auto dst = CastVkObject(desc.Destination);
    const auto& r = desc.Region;
    const auto& target = r.Destination;
    VkBufferImageCopy copy{};
    copy.bufferOffset = r.SourceOffset;
    const auto block = GetTextureFormatBlockInfo(dst->Format);
    copy.bufferRowLength = r.RowPitch / block.BytesPerBlock * block.BlockWidth;
    copy.bufferImageHeight = r.RowsPerImage * block.BlockHeight;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, target.MipLevel, target.ArrayLayer, 1};
    copy.imageOffset = {static_cast<int32_t>(target.X), static_cast<int32_t>(target.Y), static_cast<int32_t>(target.Z)};
    copy.imageExtent = {target.Width, target.Height, target.Depth};
    Device->Ftb.vkCmdCopyBufferToImage(CmdBuffer, src->Buffer, dst->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    return true;
}

bool CommandBufferVulkan::CopyTextureToBufferRegion(const TextureToBufferCopyDescriptor& desc) noexcept {
    auto* source = CastVkObject(desc.Source);
    auto* destination = CastVkObject(desc.Destination);
    const auto& region = desc.Region;
    const auto& image = region.Source;
    const auto block = GetTextureFormatBlockInfo(source->Format);
    VkBufferImageCopy copy{};
    copy.bufferOffset = region.DestinationOffset;
    copy.bufferRowLength = region.RowPitch / block.BytesPerBlock * block.BlockWidth;
    copy.bufferImageHeight = region.RowsPerImage * block.BlockHeight;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, image.MipLevel, image.ArrayLayer, 1};
    copy.imageOffset = {static_cast<int32_t>(image.X), static_cast<int32_t>(image.Y), static_cast<int32_t>(image.Z)};
    copy.imageExtent = {image.Width, image.Height, image.Depth};
    Device->Ftb.vkCmdCopyImageToBuffer(CmdBuffer, source->Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination->Buffer, 1, &copy);
    return true;
}

void CommandBufferVulkan::CopyBufferToTexture(Texture* dst_, SubresourceRange dstRange, Buffer* src_, uint64_t srcOffset) noexcept {
    auto dst = CastVkObject(dst_);
    auto src = CastVkObject(src_);
    dstRange = ResolveSubresourceRange(dst->GetDesc(), dstRange);
    const auto block = GetTextureCopyBlockInfoVulkan(dst->Format, dstRange.Aspects);
    uint32_t mipLevels = dstRange.MipLevelCount;
    uint32_t layerCount = dstRange.ArrayLayerCount;
    bool is3D = dst->Dim == TextureDimension::Dim3D;
    const uint64_t rowPitchAlignment = std::max<uint64_t>(IsDepthStencilFormat(dst->Format) ? 4 : 1, Device->Capabilities.Limits.TextureDataPitchAlignment);
    const VkImageAspectFlags aspectMask = dstRange.Aspects.value();
    uint64_t bufferOffset = srcOffset;
    for (uint32_t mip = 0; mip < mipLevels; mip++) {
        uint32_t mipLevel = dstRange.BaseMipLevel + mip;
        uint32_t mipWidth = std::max(dst->Width >> mipLevel, 1u);
        uint32_t mipHeight = std::max(dst->Height >> mipLevel, 1u);
        uint32_t mipDepth = is3D ? std::max(dst->DepthOrArraySize >> mipLevel, 1u) : 1u;
        uint64_t tightBytesPerRow = static_cast<uint64_t>(block.Columns(mipWidth)) * block.BytesPerBlock;
        uint64_t alignedBytesPerRow = Align(tightBytesPerRow, rowPitchAlignment);
        uint32_t bufferRowLength = static_cast<uint32_t>(alignedBytesPerRow / block.BytesPerBlock * block.BlockWidth);
        uint64_t bytesPerImage = alignedBytesPerRow * block.Rows(mipHeight);
        for (uint32_t layer = 0; layer < layerCount; layer++) {
            uint32_t arrayLayer = dstRange.BaseArrayLayer + layer;
            VkBufferImageCopy copyInfo{};
            copyInfo.bufferOffset = bufferOffset;
            copyInfo.bufferRowLength = bufferRowLength;
            copyInfo.bufferImageHeight = 0;
            copyInfo.imageSubresource.aspectMask = aspectMask;
            copyInfo.imageSubresource.mipLevel = mipLevel;
            copyInfo.imageSubresource.baseArrayLayer = arrayLayer;
            copyInfo.imageSubresource.layerCount = 1;
            copyInfo.imageOffset = {0, 0, 0};
            copyInfo.imageExtent = {mipWidth, mipHeight, mipDepth};
            Device->Ftb.vkCmdCopyBufferToImage(CmdBuffer, src->Buffer, dst->Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyInfo);
            bufferOffset += bytesPerImage * mipDepth;
        }
    }
}

void CommandBufferVulkan::CopyTextureToBuffer(Buffer* dst_, uint64_t dstOffset, Texture* src_, SubresourceRange srcRange) noexcept {
    auto dst = CastVkObject(dst_);
    auto src = CastVkObject(src_);
    srcRange = ResolveSubresourceRange(src->GetDesc(), srcRange);
    const auto block = GetTextureCopyBlockInfoVulkan(src->Format, srcRange.Aspects);
    uint32_t mipLevels = srcRange.MipLevelCount;
    uint32_t layerCount = srcRange.ArrayLayerCount;
    bool is3D = src->Dim == TextureDimension::Dim3D;
    const uint64_t rowPitchAlignment = std::max<uint64_t>(IsDepthStencilFormat(src->Format) ? 4 : 1, Device->Capabilities.Limits.TextureDataPitchAlignment);
    const VkImageAspectFlags aspectMask = srcRange.Aspects.value();
    uint64_t bufferOffset = dstOffset;
    for (uint32_t mip = 0; mip < mipLevels; mip++) {
        uint32_t mipLevel = srcRange.BaseMipLevel + mip;
        uint32_t mipWidth = std::max(src->Width >> mipLevel, 1u);
        uint32_t mipHeight = std::max(src->Height >> mipLevel, 1u);
        uint32_t mipDepth = is3D ? std::max(src->DepthOrArraySize >> mipLevel, 1u) : 1u;
        uint64_t tightBytesPerRow = static_cast<uint64_t>(block.Columns(mipWidth)) * block.BytesPerBlock;
        uint64_t alignedBytesPerRow = Align(tightBytesPerRow, rowPitchAlignment);
        uint32_t bufferRowLength = static_cast<uint32_t>(alignedBytesPerRow / block.BytesPerBlock * block.BlockWidth);
        uint64_t bytesPerImage = alignedBytesPerRow * block.Rows(mipHeight);
        for (uint32_t layer = 0; layer < layerCount; layer++) {
            uint32_t arrayLayer = srcRange.BaseArrayLayer + layer;
            VkBufferImageCopy copyInfo{};
            copyInfo.bufferOffset = bufferOffset;
            copyInfo.bufferRowLength = bufferRowLength;
            copyInfo.bufferImageHeight = 0;
            copyInfo.imageSubresource.aspectMask = aspectMask;
            copyInfo.imageSubresource.mipLevel = mipLevel;
            copyInfo.imageSubresource.baseArrayLayer = arrayLayer;
            copyInfo.imageSubresource.layerCount = 1;
            copyInfo.imageOffset = {0, 0, 0};
            copyInfo.imageExtent = {mipWidth, mipHeight, mipDepth};
            Device->Ftb.vkCmdCopyImageToBuffer(CmdBuffer, src->Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->Buffer, 1, &copyInfo);
            bufferOffset += bytesPerImage * mipDepth;
        }
    }
}

void CommandBufferVulkan::CopyTextureToTexture(const TextureCopyDescriptor& desc) noexcept {
    auto* src = CastVkObject(desc.Source);
    auto* dst = CastVkObject(desc.Destination);
    const bool is3D = src->Dim == TextureDimension::Dim3D;

    VkImageCopy region{};
    region.srcSubresource.aspectMask = IsDepthStencilFormat(src->Format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.mipLevel = desc.SourceMipLevel;
    region.srcSubresource.baseArrayLayer = desc.SourceArrayLayer;
    region.srcSubresource.layerCount = is3D ? 1u : desc.ArrayLayerCount;
    region.srcOffset = {
        static_cast<int32_t>(desc.SourceX),
        static_cast<int32_t>(desc.SourceY),
        static_cast<int32_t>(desc.SourceZ)};
    region.dstSubresource.aspectMask = region.srcSubresource.aspectMask;
    region.dstSubresource.mipLevel = desc.DestinationMipLevel;
    region.dstSubresource.baseArrayLayer = desc.DestinationArrayLayer;
    region.dstSubresource.layerCount = is3D ? 1u : desc.ArrayLayerCount;
    region.dstOffset = {
        static_cast<int32_t>(desc.DestinationX),
        static_cast<int32_t>(desc.DestinationY),
        static_cast<int32_t>(desc.DestinationZ)};
    region.extent = {desc.Width, desc.Height, desc.Depth};
    Device->Ftb.vkCmdCopyImage(
        CmdBuffer,
        src->Image,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        dst->Image,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1,
        &region);
}

void CommandBufferVulkan::ResolveTexture(const TextureResolveDescriptor& desc) noexcept {
    auto* src = CastVkObject(desc.Source);
    auto* dst = CastVkObject(desc.Destination);
    const uint32_t srcWidth = std::max(src->Width >> desc.SourceMipLevel, 1u);
    const uint32_t srcHeight = std::max(src->Height >> desc.SourceMipLevel, 1u);

    VkImageResolve region{};
    region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.mipLevel = desc.SourceMipLevel;
    region.srcSubresource.baseArrayLayer = desc.SourceArrayLayer;
    region.srcSubresource.layerCount = desc.ArrayLayerCount;
    region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.dstSubresource.mipLevel = desc.DestinationMipLevel;
    region.dstSubresource.baseArrayLayer = desc.DestinationArrayLayer;
    region.dstSubresource.layerCount = desc.ArrayLayerCount;
    region.extent = {srcWidth, srcHeight, 1};
    Device->Ftb.vkCmdResolveImage(
        CmdBuffer,
        src->Image,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        dst->Image,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1,
        &region);
}

void CommandBufferVulkan::ResetQueryPool(QueryPool* pool_, uint32_t firstIndex, uint32_t count) noexcept {
    auto pool = CastVkObject(pool_);
    Device->Ftb.vkCmdResetQueryPool(CmdBuffer, pool->Pool, firstIndex, count);
}

void CommandBufferVulkan::WriteTimestamp(const QueryTimestampDescriptor& desc) noexcept {
    auto pool = CastVkObject(desc.Pool);
    if (uint64_t{desc.Index} + TimestampQueryWidth > pool->GetCount()) {
        RADRAY_ERR_LOG("Vulkan timestamp exceeds the query pool range");
        return;
    }
    const auto stage = MapType(desc.Stage);
    Device->Ftb.vkCmdWriteTimestamp(CmdBuffer, stage, pool->Pool, desc.Index);
}

void CommandBufferVulkan::ResolveQueryData(const QueryResolveDescriptor& desc) noexcept {
    auto pool = CastVkObject(desc.Pool);
    auto dst = CastVkObject(desc.Destination);
    Device->Ftb.vkCmdCopyQueryPoolResults(
        CmdBuffer,
        pool->Pool,
        desc.FirstIndex,
        desc.Count,
        dst->Buffer,
        desc.DestinationOffset,
        sizeof(uint64_t),
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
}

SimulateCommandEncoderVulkan::SimulateCommandEncoderVulkan(
    DeviceVulkan* device,
    CommandBufferVulkan* cmdBuffer) noexcept
    : Device(device),
      CmdBuffer(cmdBuffer) {}

SimulateCommandEncoderVulkan::~SimulateCommandEncoderVulkan() noexcept {
    this->DestroyImpl();
}

bool SimulateCommandEncoderVulkan::IsValid() const noexcept {
    return Device != nullptr && CmdBuffer != nullptr && Framebuffer != nullptr;
}

void SimulateCommandEncoderVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

CommandBuffer* SimulateCommandEncoderVulkan::GetCommandBuffer() const noexcept {
    return CmdBuffer;
}

void SimulateCommandEncoderVulkan::DestroyImpl() noexcept {
    Framebuffer = nullptr;
    BoundLayout = nullptr;
    BoundPso = nullptr;
}

void SimulateCommandEncoderVulkan::SetViewport(Viewport vp) noexcept {
    VkViewport v{
        vp.X,
        vp.Y,
        vp.Width,
        vp.Height,
        vp.MinDepth,
        vp.MaxDepth};
    Device->Ftb.vkCmdSetViewport(CmdBuffer->CmdBuffer, 0, 1, &v);
}

void SimulateCommandEncoderVulkan::SetScissor(Rect rect) noexcept {
    VkRect2D s{
        {rect.X,
         rect.Y},
        {rect.Width,
         rect.Height}};
    Device->Ftb.vkCmdSetScissor(CmdBuffer->CmdBuffer, 0, 1, &s);
}

void SimulateCommandEncoderVulkan::SetStencilReference(uint8_t reference) noexcept {
    Device->Ftb.vkCmdSetStencilReference(CmdBuffer->CmdBuffer, VK_STENCIL_FACE_FRONT_AND_BACK, reference);
}

void SimulateCommandEncoderVulkan::BindVertexBuffers(std::span<const VertexBufferBinding> bindings) noexcept {
    if (bindings.empty()) return;
    uint32_t lowest = std::numeric_limits<uint32_t>::max(), highest = 0;
    for (const auto& binding : bindings) {
        lowest = std::min(lowest, binding.Binding);
        highest = std::max(highest, binding.Binding);
    }
    const uint32_t bindingCount = highest - lowest + 1;
    constexpr uint32_t kInlineBindings = 16;
    std::array<VkBuffer, kInlineBindings> inlineBuffers{};
    std::array<VkDeviceSize, kInlineBindings> inlineOffsets{};
    vector<VkBuffer> heapBuffers;
    vector<VkDeviceSize> heapOffsets;
    VkBuffer* buffers = inlineBuffers.data();
    VkDeviceSize* offsets = inlineOffsets.data();
    if (bindingCount > kInlineBindings) {
        heapBuffers.assign(bindingCount, VkBuffer{VK_NULL_HANDLE});
        heapOffsets.assign(bindingCount, VkDeviceSize{0});
        buffers = heapBuffers.data();
        offsets = heapOffsets.data();
    }
    for (const VertexBufferBinding& binding : bindings) {
        const uint32_t index = binding.Binding - lowest;
        buffers[index] = CastVkObject(binding.View.Target)->Buffer;
        offsets[index] = binding.View.Offset;
    }
    Device->Ftb.vkCmdBindVertexBuffers(
        CmdBuffer->CmdBuffer,
        lowest,
        bindingCount,
        buffers,
        offsets);
}

void SimulateCommandEncoderVulkan::BindIndexBuffer(IndexBufferView ibv) noexcept {
    auto buffer = CastVkObject(ibv.Target);
    auto indexType = MapIndexType(ibv.Stride);
    Device->Ftb.vkCmdBindIndexBuffer(CmdBuffer->CmdBuffer, buffer->Buffer, ibv.Offset, indexType);
}

void SimulateCommandEncoderVulkan::BindGraphicsPipelineState(GraphicsPipelineState* pso) noexcept {
    auto p = CastVkObject(pso);
    if (BoundPso == p) {
        return;
    }
    if (Failed || p->Device != Device || p->Target.Index != SubpassIndex || bool(p->Target.Layout) != bool(RenderLayout) ||
        (RenderLayout && p->Target.Layout != RenderLayout && p->Target != SubpassTargetVulkan{RenderLayout, SubpassIndex})) {
        Failed = true;
        return;
    }
    Device->Ftb.vkCmdBindPipeline(CmdBuffer->CmdBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, p->Pipeline);
    BoundPso = p;
    if (RenderLayout && BoundLayout != p->Layout) MissingInputGroups = p->Layout->InputGroups;
    BoundLayout = p->Layout;
}

bool SimulateCommandEncoderVulkan::NextSubpass() noexcept {
    if (!RenderLayout || SubpassIndex + 1 >= RenderLayout->GetDesc().Subpasses.size()) return false;
    const VkSubpassBeginInfo begin{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO, nullptr, VK_SUBPASS_CONTENTS_INLINE};
    const VkSubpassEndInfo end{VK_STRUCTURE_TYPE_SUBPASS_END_INFO, nullptr};
    Device->Ftb.vkCmdNextSubpass2(CmdBuffer->CmdBuffer, &begin, &end);
    ++SubpassIndex;
    CmdBuffer->TimestampQueryWidth = RenderLayout->GetDesc().Subpasses[SubpassIndex].GetTimestampQueryWidth();
    MissingInputGroups.clear();
    BoundPso = nullptr;
    BoundLayout = nullptr;
    SetStencilReference(0);
    return !Failed;
}

bool SimulateCommandEncoderVulkan::SubpassBarrier(const SubpassDependencyVulkan& barrier) noexcept {
    if (!RenderLayout || barrier.Source != SubpassIndex || barrier.Destination != SubpassIndex ||
        !RenderLayout->CoversDependency(barrier)) return false;
    const VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, barrier.SrcAccess, barrier.DstAccess};
    Device->Ftb.vkCmdPipelineBarrier(CmdBuffer->CmdBuffer, barrier.SrcStages, barrier.DstStages, barrier.Flags, 1, &memory, 0, nullptr, 0, nullptr);
    return true;
}

bool SimulateCommandEncoderVulkan::CheckInputs(uint32_t groupIndex, ShaderParameterSet* set) const noexcept {
    if (!RenderLayout || !BoundLayout || !set) return false;
    const auto* params = static_cast<ShaderParameterSetVulkan*>(set);
    if (params->Device != Device || !params->IsValid()) return false;
    const auto group = std::ranges::find_if(BoundLayout->Groups, [&](const auto& g) { return g.GroupSlot == groupIndex; });
    if (group == BoundLayout->Groups.end()) return false;
    for (const auto& binding : CastVkObject(group->Layout)->Bindings) {
        if (!binding.Vulkan->InputAttachmentIndex) continue;
        const auto slot = *binding.Vulkan->InputAttachmentIndex;
        const auto& inputs = RenderLayout->GetDesc().Subpasses[SubpassIndex].Inputs;
        if (slot >= inputs.size() || inputs[slot].Attachment >= Attachments.size()) return false;
        const auto it = std::ranges::find_if(params->InputViews, [&](const auto& pair) { return pair.first == binding.Vulkan->Binding; });
        if (it == params->InputViews.end() || !MatchesInputAttachmentVulkan(
                                                  *CastVkObject(it->second), Attachments[inputs[slot].Attachment]->GetDesc(), inputs[slot])) return false;
    }
    return true;
}

static bool BindShaderParameterSetVulkan(
    DeviceVulkan* device,
    CommandBufferVulkan* commandBuffer,
    PipelineLayoutVulkan* destinationLayout,
    VkPipelineBindPoint bindPoint,
    uint32_t groupIndex,
    ShaderParameterSet* parameterSet,
    std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept {
    auto* set = static_cast<ShaderParameterSetVulkan*>(parameterSet);
    if (!set->FlushWrites()) return false;
    const auto slot = std::find_if(destinationLayout->Groups.begin(), destinationLayout->Groups.end(), [&](const auto& g) { return g.GroupSlot == groupIndex; });
    if (slot == destinationLayout->Groups.end()) return false;
    const auto* group = CastVkObject(slot->Layout);
    if (group != set->Layout &&
        !std::ranges::equal(group->Entries, set->Layout->Entries, [](const auto& lhs, const auto& rhs) {
            return lhs.Binding == rhs.Binding && lhs.DescriptorType == rhs.DescriptorType && lhs.Count == rhs.Count;
        })) return false;
    const auto& destinationEntries = group->Entries;
    const auto& dynamicEntryOrder = group->DynamicOrder;

    constexpr size_t kInlinePackedOffsets = 16;
    std::array<uint32_t, kInlinePackedOffsets> inlinePacked{};
    vector<uint32_t> heapPacked;
    uint32_t* packedDynamicOffsets = inlinePacked.data();
    if (dynamicEntryOrder.size() > kInlinePackedOffsets) {
        heapPacked.resize(dynamicEntryOrder.size());
        packedDynamicOffsets = heapPacked.data();
    }
    // 原生 offsets 必须按 layout 的 dynamic descriptor 顺序排列；调用方保证每项恰好提供一次。
    for (const auto& dynamicOffset : dynamicOffsets) {
        const auto offsetSlot = std::find_if(dynamicEntryOrder.begin(), dynamicEntryOrder.end(), [&](uint32_t index) { return destinationEntries[index].BindingId == dynamicOffset.BindingId; });
        packedDynamicOffsets[static_cast<size_t>(offsetSlot - dynamicEntryOrder.begin())] = dynamicOffset.Offset;
    }
    device->Ftb.vkCmdBindDescriptorSets(
        commandBuffer->CmdBuffer,
        bindPoint,
        destinationLayout->GetNative(),
        group->Set,
        1,
        &set->Allocation.Set,
        static_cast<uint32_t>(dynamicEntryOrder.size()),
        dynamicEntryOrder.empty() ? nullptr : packedDynamicOffsets);
    return true;
}

void SimulateCommandEncoderVulkan::BindShaderParameterSet(
    uint32_t groupIndex,
    ShaderParameterSet* set,
    std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept {
    if (Failed || (RenderLayout && !CheckInputs(groupIndex, set))) {
        Failed = true;
        return;
    }
    const bool bound = BindShaderParameterSetVulkan(
        Device,
        CmdBuffer,
        BoundLayout,
        VK_PIPELINE_BIND_POINT_GRAPHICS,
        groupIndex,
        set,
        dynamicOffsets);
    if (!RenderLayout) return;
    if (!bound) {
        Failed = true;
        return;
    }
    const auto it = std::ranges::find(MissingInputGroups, groupIndex);
    if (it != MissingInputGroups.end()) {
        *it = MissingInputGroups.back();
        MissingInputGroups.pop_back();
    }
}

static bool SetPushConstantsVulkan(DeviceVulkan* device, CommandBufferVulkan* commandBuffer,
                                   PipelineLayoutVulkan* boundLayout, uint32_t pushId, uint32_t byteOffset, std::span<const byte> data) noexcept {
    const auto push = std::find_if(boundLayout->Pushes.begin(), boundLayout->Pushes.end(), [&](const auto& p) { return p.PushId == pushId; });
    device->Ftb.vkCmdPushConstants(commandBuffer->CmdBuffer, boundLayout->GetNative(), MapType(push->Stages),
                                    push->Vulkan->Offset + byteOffset, static_cast<uint32_t>(data.size()), data.data());
    return true;
}

bool SimulateCommandEncoderVulkan::SetPushConstants(
    uint32_t pushId, uint32_t byteOffset,
    std::span<const byte> data) noexcept {
    if (Failed) return false;
    return SetPushConstantsVulkan(
        Device,
        CmdBuffer,
        BoundLayout,
        pushId, byteOffset,
        data);
}

bool SimulateCommandEncoderVulkan::InputsReady() noexcept {
    if (RenderLayout && (!BoundPso || !MissingInputGroups.empty())) Failed = true;
    return !Failed;
}

void SimulateCommandEncoderVulkan::Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) noexcept {
    if (!InputsReady()) return;
    Device->Ftb.vkCmdDraw(CmdBuffer->CmdBuffer, vertexCount, instanceCount, firstVertex, firstInstance);
}

void SimulateCommandEncoderVulkan::DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) noexcept {
    if (!InputsReady()) return;
    Device->Ftb.vkCmdDrawIndexed(CmdBuffer->CmdBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

void SimulateCommandEncoderVulkan::DrawIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept {
    if (!InputsReady()) return;
    auto* buffer = CastVkObject(argumentBuffer);
    const uint32_t maxBatchSize = Device->EnabledFeatures.Core.multiDrawIndirect
                                      ? std::max(Device->Properties.limits.maxDrawIndirectCount, 1u)
                                      : 1u;
    for (uint32_t firstDraw = 0; firstDraw < drawCount;) {
        const uint32_t batchSize = std::min(drawCount - firstDraw, maxBatchSize);
        Device->Ftb.vkCmdDrawIndirect(
            CmdBuffer->CmdBuffer,
            buffer->Buffer,
            argumentOffset + static_cast<uint64_t>(firstDraw) * sizeof(DrawIndirectArguments),
            batchSize,
            sizeof(DrawIndirectArguments));
        firstDraw += batchSize;
    }
}

void SimulateCommandEncoderVulkan::DrawIndexedIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept {
    if (!InputsReady()) return;
    auto* buffer = CastVkObject(argumentBuffer);
    const uint32_t maxBatchSize = Device->EnabledFeatures.Core.multiDrawIndirect
                                      ? std::max(Device->Properties.limits.maxDrawIndirectCount, 1u)
                                      : 1u;
    for (uint32_t firstDraw = 0; firstDraw < drawCount;) {
        const uint32_t batchSize = std::min(drawCount - firstDraw, maxBatchSize);
        Device->Ftb.vkCmdDrawIndexedIndirect(
            CmdBuffer->CmdBuffer,
            buffer->Buffer,
            argumentOffset + static_cast<uint64_t>(firstDraw) * sizeof(DrawIndexedIndirectArguments),
            batchSize,
            sizeof(DrawIndexedIndirectArguments));
        firstDraw += batchSize;
    }
}

SimulateComputeEncoderVulkan::SimulateComputeEncoderVulkan(
    DeviceVulkan* device,
    CommandBufferVulkan* cmdBuffer) noexcept
    : Device(device),
      CmdBuffer(cmdBuffer) {}

SimulateComputeEncoderVulkan::~SimulateComputeEncoderVulkan() noexcept {
    DestroyImpl();
}

bool SimulateComputeEncoderVulkan::IsValid() const noexcept {
    return Device != nullptr;
}

void SimulateComputeEncoderVulkan::Destroy() noexcept {
    DestroyImpl();
}

void SimulateComputeEncoderVulkan::DestroyImpl() noexcept {
    BoundLayout = nullptr;
    BoundPso = nullptr;
    Device = nullptr;
    CmdBuffer = nullptr;
}

CommandBuffer* SimulateComputeEncoderVulkan::GetCommandBuffer() const noexcept {
    return CmdBuffer;
}

void SimulateComputeEncoderVulkan::BindComputePipelineState(ComputePipelineState* pso) noexcept {
    auto p = CastVkObject(pso);
    if (BoundPso == p) {
        return;
    }
    Device->Ftb.vkCmdBindPipeline(CmdBuffer->CmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, p->Pipeline);
    BoundPso = p;
    BoundLayout = p->Layout;
}

void SimulateComputeEncoderVulkan::BindShaderParameterSet(
    uint32_t groupIndex,
    ShaderParameterSet* set,
    std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept {
    BindShaderParameterSetVulkan(
        Device,
        CmdBuffer,
        BoundLayout,
        VK_PIPELINE_BIND_POINT_COMPUTE,
        groupIndex,
        set,
        dynamicOffsets);
}

bool SimulateComputeEncoderVulkan::SetPushConstants(
    uint32_t pushId, uint32_t byteOffset,
    std::span<const byte> data) noexcept {
    return SetPushConstantsVulkan(
        Device,
        CmdBuffer,
        BoundLayout,
        pushId, byteOffset,
        data);
}

void SimulateComputeEncoderVulkan::Dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) noexcept {
    Device->Ftb.vkCmdDispatch(CmdBuffer->CmdBuffer, groupCountX, groupCountY, groupCountZ);
}

void SimulateComputeEncoderVulkan::DispatchIndirect(Buffer* argumentBuffer, uint64_t argumentOffset) noexcept {
    auto* buffer = CastVkObject(argumentBuffer);
    Device->Ftb.vkCmdDispatchIndirect(
        CmdBuffer->CmdBuffer,
        buffer->Buffer,
        argumentOffset);
}

// == 同步原语与 Surface ==

LegacyFenceVulkan::LegacyFenceVulkan(
    DeviceVulkan* device,
    VkFence fence) noexcept
    : Device(device),
      Fence(fence) {}

LegacyFenceVulkan::~LegacyFenceVulkan() noexcept {
    this->DestroyImpl();
}

bool LegacyFenceVulkan::IsValid() const noexcept {
    return Fence != VK_NULL_HANDLE;
}

void LegacyFenceVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void LegacyFenceVulkan::Wait() noexcept {
    if (auto vr = Device->Ftb.vkWaitForFences(Device->Device, 1, &Fence, VK_TRUE, std::numeric_limits<uint64_t>::max());
        vr != VK_SUCCESS) {
        RADRAY_ABORT("vkWaitForFences failed: {}", vr);
    }
    if (auto vr = Device->Ftb.vkResetFences(Device->Device, 1, &Fence); vr != VK_SUCCESS) {
        RADRAY_ABORT("vkResetFences failed: {}", vr);
    }
}

void LegacyFenceVulkan::DestroyImpl() noexcept {
    if (Fence != VK_NULL_HANDLE) {
        Device->DestroyNative(Fence, Device->Ftb.vkDestroyFence);
        Fence = VK_NULL_HANDLE;
    }
}

LegacySemaphoreVulkan::LegacySemaphoreVulkan(
    DeviceVulkan* device,
    VkSemaphore semaphore) noexcept
    : Device(device),
      Semaphore(semaphore) {}

LegacySemaphoreVulkan::~LegacySemaphoreVulkan() noexcept {
    this->DestroyImpl();
}

bool LegacySemaphoreVulkan::IsValid() const noexcept {
    return Semaphore != VK_NULL_HANDLE;
}

void LegacySemaphoreVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void LegacySemaphoreVulkan::DestroyImpl() noexcept {
    if (Semaphore != VK_NULL_HANDLE) {
        Device->DestroyNative(Semaphore, Device->Ftb.vkDestroySemaphore);
        Semaphore = VK_NULL_HANDLE;
    }
}

FenceVulkan::FenceVulkan(
    DeviceVulkan* device,
    unique_ptr<TimelineSemaphoreVulkan> timelineSemaphore) noexcept
    : Device(device),
      Fence(std::move(timelineSemaphore)) {}

FenceVulkan::~FenceVulkan() noexcept {
    this->DestroyImpl();
}

void FenceVulkan::DestroyImpl() noexcept {
    ExternalHandle.Reset();
    ExternalInfo.reset();
    Fence.reset();
}

bool FenceVulkan::IsValid() const noexcept {
    return Fence != nullptr && Fence->IsValid();
}

void FenceVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void FenceVulkan::SetDebugName(std::string_view name) noexcept {
    Device->SetObjectName(radray::format("FenceTimeline_{}", name), Fence->Semaphore);
}

bool FenceVulkan::Signal(uint64_t value) noexcept {
    return Fence->Signal(value);
}

uint64_t FenceVulkan::GetCompletedValue() const noexcept {
    return Fence->GetCompletedValue();
}

void FenceVulkan::Wait(uint64_t value) noexcept {
    if (WaitForStatus(value, 30'000'000'000) == FenceStatus::Timeout) RADRAY_ABORT("Vulkan fence value {} did not complete within 30 seconds", value);
}

FenceStatus FenceVulkan::WaitForStatus(uint64_t value, uint64_t timeoutNs) noexcept {
    const auto check = [&]() noexcept {
        const auto completed = GetCompletedValue();
        if (Device->IsDeviceLost()) return FenceStatus::DeviceLost;
        return completed >= value ? FenceStatus::Completed : FenceStatus::NotReady;
    };
    const auto initial = check();
    if (initial != FenceStatus::NotReady || !timeoutNs) return initial;
    VkSemaphoreWaitInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    info.semaphoreCount = 1;
    info.pSemaphores = &Fence->Semaphore;
    info.pValues = &value;
    const auto result = Device->Ftb.vkWaitSemaphores(Device->Device, &info, timeoutNs);
    if (result != VK_SUCCESS && result != VK_TIMEOUT) {
        if (Device->MarkDeviceLost(result, "vkWaitSemaphores")) return FenceStatus::DeviceLost;
        RADRAY_ABORT("vkWaitSemaphores failed: {}", result);
    }
    const auto status = check();
    return status == FenceStatus::NotReady ? FenceStatus::Timeout : status;
}

TimelineSemaphoreVulkan::TimelineSemaphoreVulkan(
    DeviceVulkan* device,
    VkSemaphore semaphore) noexcept
    : Device(device),
      Semaphore(semaphore) {}

TimelineSemaphoreVulkan::~TimelineSemaphoreVulkan() noexcept {
    this->DestroyImpl();
}

bool TimelineSemaphoreVulkan::IsValid() const noexcept {
    return Semaphore != VK_NULL_HANDLE;
}

void TimelineSemaphoreVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void TimelineSemaphoreVulkan::DestroyImpl() noexcept {
    if (Semaphore != VK_NULL_HANDLE) {
        Device->DestroyNative(Semaphore, Device->Ftb.vkDestroySemaphore);
        Semaphore = VK_NULL_HANDLE;
    }
}

bool TimelineSemaphoreVulkan::Signal(uint64_t value) noexcept {
    if (Device->IsDeviceLost()) return false;
    const auto completed = GetCompletedValue();
    if (value <= completed) return value == completed && !Device->IsDeviceLost();
    const VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, Semaphore, value};
    const auto vr = Device->Ftb.vkSignalSemaphore(Device->Device, &info);
    if (vr == VK_SUCCESS) return true;
    Device->MarkDeviceLost(vr, "vkSignalSemaphore");
    RADRAY_ERR_LOG("vkSignalSemaphore failed: {}", vr);
    return false;
}

uint64_t TimelineSemaphoreVulkan::GetCompletedValue() const noexcept {
    auto previous = LastCompletedValue.load();
    if (Device->IsDeviceLost()) return previous;
    uint64_t result;
    if (auto vr = Device->Ftb.vkGetSemaphoreCounterValue(Device->Device, Semaphore, &result);
        vr != VK_SUCCESS) {
        if (Device->MarkDeviceLost(vr, "vkGetSemaphoreCounterValue")) return LastCompletedValue.load();
        RADRAY_ABORT("vkGetSemaphoreCounterValue failed: {}", vr);
    }
    while (previous < result && !LastCompletedValue.compare_exchange_weak(previous, result)) {}
    return std::max(previous, result);
}

SurfaceVulkan::SurfaceVulkan(
    DeviceVulkan* device,
    VkSurfaceKHR surface) noexcept
    : Device(device),
      Surface(surface) {}

SurfaceVulkan::~SurfaceVulkan() noexcept {
    this->DestroyImpl();
}

bool SurfaceVulkan::IsValid() const noexcept {
    return Surface != VK_NULL_HANDLE;
}

void SurfaceVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void SurfaceVulkan::DestroyImpl() noexcept {
    if (Surface != VK_NULL_HANDLE) {
        Device->DestroySurface(Surface);
        Surface = VK_NULL_HANDLE;
    }
}

QueryPoolVulkan::QueryPoolVulkan(
    DeviceVulkan* device,
    VkQueryPool pool,
    QueryType type,
    uint32_t count) noexcept
    : Device(device),
      Pool(pool),
      Type(type),
      Count(count) {}

QueryPoolVulkan::~QueryPoolVulkan() noexcept {
    this->DestroyImpl();
}

bool QueryPoolVulkan::IsValid() const noexcept {
    return Pool != VK_NULL_HANDLE;
}

void QueryPoolVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void QueryPoolVulkan::DestroyImpl() noexcept {
    if (Pool != VK_NULL_HANDLE) {
        Device->DestroyNative(Pool, Device->Ftb.vkDestroyQueryPool);
        Pool = VK_NULL_HANDLE;
    }
}

void QueryPoolVulkan::SetDebugName(std::string_view name) noexcept {
    Device->SetObjectName(name, Pool);
}

QueryType QueryPoolVulkan::GetType() const noexcept {
    return Type;
}

uint32_t QueryPoolVulkan::GetCount() const noexcept {
    return Count;
}

TimestampQueryCalibration QueryPoolVulkan::GetTimestampCalibration(CommandQueue*) const noexcept {
    const double periodNs = static_cast<double>(Device->Properties.limits.timestampPeriod);
    if (periodNs <= 0.0) {
        return {};
    }
    return TimestampQueryCalibration{
        .FrequencyHz = static_cast<uint64_t>(1'000'000'000.0 / periodNs),
        .TickPeriodNs = periodNs};
}

// == Buffer / Image 与其 view ==

BufferVulkan::BufferVulkan(
    DeviceVulkan* device,
    VkBuffer buffer,
    VmaAllocation allocation,
    VmaAllocationInfo allocInfo) noexcept
    : Device(device),
      Buffer(buffer),
      Allocation(allocation),
      AllocInfo(allocInfo) {
    VkMemoryPropertyFlags flags{};
    vmaGetMemoryTypeProperties(device->Vma->Vma, allocInfo.memoryType, &flags);
    Properties = {bool(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), bool(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT),
                   bool(flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT), bool(flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)};
}

BufferVulkan::~BufferVulkan() noexcept {
    this->DestroyImpl();
}

bool BufferVulkan::IsValid() const noexcept {
    return Buffer != VK_NULL_HANDLE;
}

void BufferVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void BufferVulkan::DestroyImpl() noexcept {
    ExternalHandle.Reset();
    ExternalInfo.reset();
    if (Buffer != VK_NULL_HANDLE) {
        Device->DestroyBuffer(Buffer, Allocation);
        Buffer = VK_NULL_HANDLE;
        Allocation = VK_NULL_HANDLE;
    }
}

BufferMemoryProperties BufferVulkan::GetMemoryProperties() const noexcept { return Properties; }

Nullable<void*> BufferVulkan::GetMappedData() noexcept {
    return Buffer && Memory != MemoryType::DeviceLocal ? AllocInfo.pMappedData : nullptr;
}

bool BufferVulkan::FlushMappedRange(BufferRange range) noexcept {
    if (!Buffer || !Usage.HasFlag(BufferUse::MapWrite) || !BufferRangeFits(ReqSizeLogical, range) || Device->IsDeviceLost()) return false;
    const uint64_t offset = range.Offset;
    const uint64_t size = range.Size == BufferRange::All()
                              ? ReqSizeLogical - offset
                              : range.Size;
    if (Allocation != VK_NULL_HANDLE && !Properties.IsHostCoherent) {
        if (auto vr = vmaFlushAllocation(Device->Vma->Vma, Allocation, offset, size);
            vr != VK_SUCCESS) {
            if (Device->MarkDeviceLost(vr, "vmaFlushAllocation")) return false;
            RADRAY_ABORT("vmaFlushAllocation failed: {}", vr);
        }
    }
    return true;
}

bool BufferVulkan::InvalidateMappedRange(BufferRange range) noexcept {
    if (!Buffer || Memory != MemoryType::HostReadBack || !BufferRangeFits(ReqSizeLogical, range) || Device->IsDeviceLost()) return false;
    const uint64_t offset = range.Offset;
    const uint64_t size = range.Size == BufferRange::All()
                              ? ReqSizeLogical - offset
                              : range.Size;
    if (Allocation != VK_NULL_HANDLE && !Properties.IsHostCoherent) {
        if (auto vr = vmaInvalidateAllocation(Device->Vma->Vma, Allocation, offset, size);
            vr != VK_SUCCESS) {
            if (Device->MarkDeviceLost(vr, "vmaInvalidateAllocation")) return false;
            RADRAY_ABORT("vmaInvalidateAllocation failed: {}", vr);
        }
    }
    return true;
}

void BufferVulkan::SetDebugName(std::string_view name) noexcept {
    Name = string(name);
    Device->SetObjectName(name, Buffer);
}

BufferDescriptor BufferVulkan::GetDesc() const noexcept {
    return BufferDescriptor{
        .Size = ReqSizeLogical,
        .Memory = Memory,
        .Usage = Usage,
        .Hints = Hints};
}

BufferViewVulkan::BufferViewVulkan(
    DeviceVulkan* device,
    VkBufferView view) noexcept
    : Device(device),
      BufferView(view) {}

BufferViewVulkan::~BufferViewVulkan() noexcept {
    this->DestroyImpl();
}

bool BufferViewVulkan::IsValid() const noexcept {
    return BufferView != VK_NULL_HANDLE;
}

void BufferViewVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void BufferViewVulkan::DestroyImpl() noexcept {
    if (BufferView != VK_NULL_HANDLE) {
        Device->DestroyNative(BufferView, Device->Ftb.vkDestroyBufferView);
        BufferView = VK_NULL_HANDLE;
    }
}

ImageVulkan::ImageVulkan(
    DeviceVulkan* device,
    VkImage image,
    VmaAllocation allocation,
    VmaAllocationInfo allocInfo) noexcept
    : Device(device),
      Image(image),
      Allocation(allocation),
      AllocInfo(allocInfo) {}

ImageVulkan::~ImageVulkan() noexcept {
    this->DestroyImpl();
}

bool ImageVulkan::IsValid() const noexcept {
    return Image != VK_NULL_HANDLE;
}

void ImageVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void ImageVulkan::SetDebugName(std::string_view name) noexcept {
    Name = string(name);
    Device->SetObjectName(name, Image);
}

TextureDescriptor ImageVulkan::GetDesc() const noexcept {
    return TextureDescriptor{
        Dim,
        Width,
        Height,
        DepthOrArraySize,
        MipLevels,
        SampleCount,
        Format,
        Memory,
        Usage,
        Hints};
}

void ImageVulkan::DestroyImpl() noexcept {
    ExternalHandle.Reset();
    ExternalInfo.reset();
    if (Image != VK_NULL_HANDLE) {
        if (!Hints.HasFlag(ResourceHint::External)) Device->DestroyImage(Image, Allocation);
        Image = VK_NULL_HANDLE;
        Allocation = VK_NULL_HANDLE;
    }
}

ImageViewVulkan::ImageViewVulkan(
    DeviceVulkan* device,
    ImageVulkan* image,
    VkImageView view) noexcept
    : Device(device),
      Image(image),
      ImageView(view),
      ViewId(device->RenderPassCache->AllocateViewId()) {}

ImageViewVulkan::~ImageViewVulkan() noexcept {
    this->DestroyImpl();
}

bool ImageViewVulkan::IsValid() const noexcept {
    return ImageView != VK_NULL_HANDLE;
}

void ImageViewVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void ImageViewVulkan::SetDebugName(std::string_view name) noexcept {
    Device->SetObjectName(name, ImageView);
}

void ImageViewVulkan::DestroyImpl() noexcept {
    if (ImageView != VK_NULL_HANDLE) {
        Device->RenderPassCache->InvalidateView(ViewId);
        Device->DestroyNative(ImageView, Device->Ftb.vkDestroyImageView);
        ImageView = VK_NULL_HANDLE;
    }
}

// == PipelineLayout / Pipeline / ShaderModule / Sampler ==

BindingGroupLayoutVulkan::~BindingGroupLayoutVulkan() noexcept { Destroy(); }
bool BindingGroupLayoutVulkan::IsValid() const noexcept { return Layout != VK_NULL_HANDLE; }
void BindingGroupLayoutVulkan::Destroy() noexcept {
    if (Layout != VK_NULL_HANDLE) Device->DestroyNative(Layout, Device->Ftb.vkDestroyDescriptorSetLayout);
    Layout = VK_NULL_HANDLE;
    Bindings.clear();
    Entries.clear();
    DynamicOrder.clear();
    PoolSizes.clear();
    Device = nullptr;
}
void BindingGroupLayoutVulkan::SetDebugName(std::string_view name) noexcept { Device->SetObjectName(name, Layout); }
BindingGroupLayoutDescriptor BindingGroupLayoutVulkan::GetDesc() const noexcept { return {Bindings}; }
PipelineLayoutVulkan::PipelineLayoutVulkan(DeviceVulkan* device) noexcept : Device(device) {}
PipelineLayoutVulkan::~PipelineLayoutVulkan() noexcept { DestroyImpl(); }
VkPipelineLayout PipelineLayoutVulkan::GetNative() const noexcept { return Layout; }
bool PipelineLayoutVulkan::IsValid() const noexcept { return Layout != VK_NULL_HANDLE; }
void PipelineLayoutVulkan::Destroy() noexcept { DestroyImpl(); }
void PipelineLayoutVulkan::SetDebugName(std::string_view name) noexcept { Device->SetObjectName(name, Layout); }
PipelineLayoutDescriptor PipelineLayoutVulkan::GetDesc() const noexcept { return {Groups, Pushes}; }
void PipelineLayoutVulkan::DestroyImpl() noexcept {
    if (Layout != VK_NULL_HANDLE) Device->DestroyNative(Layout, Device->Ftb.vkDestroyPipelineLayout);
    if (EmptySetLayout != VK_NULL_HANDLE) Device->DestroyNative(EmptySetLayout, Device->Ftb.vkDestroyDescriptorSetLayout);
    Layout = VK_NULL_HANDLE;
    EmptySetLayout = VK_NULL_HANDLE;
    Groups.clear();
    Pushes.clear();
    Device = nullptr;
}

GraphicsPipelineVulkan::GraphicsPipelineVulkan(
    DeviceVulkan* device,
    PipelineLayoutVulkan* layout,
    VkPipeline pipeline) noexcept
    : Device(device),
      Layout(layout),
      Pipeline(pipeline) {}

GraphicsPipelineVulkan::~GraphicsPipelineVulkan() noexcept {
    DestroyImpl();
}

bool GraphicsPipelineVulkan::IsValid() const noexcept {
    return Pipeline != VK_NULL_HANDLE;
}

void GraphicsPipelineVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void GraphicsPipelineVulkan::SetDebugName(std::string_view name) noexcept {
    Device->SetObjectName(name, Pipeline);
}

Nullable<PipelineLayout*> GraphicsPipelineVulkan::GetLayout() const noexcept {
    return IsValid() ? Layout : nullptr;
}

void GraphicsPipelineVulkan::DestroyImpl() noexcept {
    Target = {};
    if (Pipeline != VK_NULL_HANDLE) {
        Device->DestroyNative(Pipeline, Device->Ftb.vkDestroyPipeline);
        Pipeline = VK_NULL_HANDLE;
    }
    Layout = nullptr;
}

ComputePipelineVulkan::ComputePipelineVulkan(
    DeviceVulkan* device,
    PipelineLayoutVulkan* layout,
    VkPipeline pipeline) noexcept
    : Device(device),
      Layout(layout),
      Pipeline(pipeline) {}

ComputePipelineVulkan::~ComputePipelineVulkan() noexcept {
    this->DestroyImpl();
}

bool ComputePipelineVulkan::IsValid() const noexcept {
    return Pipeline != VK_NULL_HANDLE;
}

void ComputePipelineVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void ComputePipelineVulkan::SetDebugName(std::string_view name) noexcept {
    Device->SetObjectName(name, Pipeline);
}

Nullable<PipelineLayout*> ComputePipelineVulkan::GetLayout() const noexcept {
    return IsValid() ? Layout : nullptr;
}

void ComputePipelineVulkan::DestroyImpl() noexcept {
    if (Pipeline != VK_NULL_HANDLE) {
        Device->DestroyNative(Pipeline, Device->Ftb.vkDestroyPipeline);
        Pipeline = VK_NULL_HANDLE;
    }
    Layout = nullptr;
}

ShaderModuleVulkan::ShaderModuleVulkan(
    DeviceVulkan* device,
    VkShaderModule shaderModule,
    ShaderStages stages) noexcept
    : Device(device),
      ShaderModule(shaderModule),
      Stages(stages) {}

ShaderModuleVulkan::~ShaderModuleVulkan() noexcept {
    this->DestroyImpl();
}

bool ShaderModuleVulkan::IsValid() const noexcept {
    return ShaderModule != VK_NULL_HANDLE;
}

void ShaderModuleVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void ShaderModuleVulkan::DestroyImpl() noexcept {
    if (ShaderModule != VK_NULL_HANDLE) {
        Device->DestroyNative(ShaderModule, Device->Ftb.vkDestroyShaderModule);
        ShaderModule = VK_NULL_HANDLE;
    }
    Stages = ShaderStage::UNKNOWN;
}

SamplerVulkan::SamplerVulkan(
    DeviceVulkan* device,
    VkSampler sampler) noexcept
    : Device(device),
      Sampler(sampler) {}

SamplerVulkan::~SamplerVulkan() noexcept {
    this->DestroyImpl();
}

bool SamplerVulkan::IsValid() const noexcept {
    return Sampler != VK_NULL_HANDLE;
}

void SamplerVulkan::Destroy() noexcept {
    this->DestroyImpl();
}

void SamplerVulkan::SetDebugName(std::string_view name) noexcept {
    Device->SetObjectName(name, Sampler);
}

void SamplerVulkan::DestroyImpl() noexcept {
    if (Sampler != VK_NULL_HANDLE) {
        Device->DestroyNative(Sampler, Device->Ftb.vkDestroySampler);
        Sampler = VK_NULL_HANDLE;
    }
}

GpuObjectTags VMA::GetTag() const noexcept {
    return GpuObjectTag::UNKNOWN;
}

bool VulkanRenderPassCache::IsImageless() const noexcept {
    return _mode == FramebufferModeVulkan::Imageless;
}

bool DeviceVulkan::IsDeviceLost() const noexcept {
    return DeviceLost.load();
}

bool DeviceVulkan::MarkDeviceLost(VkResult result, std::string_view operation) noexcept {
    if (result != VK_ERROR_DEVICE_LOST) return false;
    if (!DeviceLost.exchange(true)) RADRAY_ERR_LOG("{}: device lost ({})", operation, result);
    return true;
}

VkResult DeviceVulkan::WaitDeviceIdleSerialized() noexcept {
    vector<std::unique_lock<std::mutex>> locks;
    for (const auto& type : Queues)
        for (const auto& queue : type) locks.emplace_back(queue->Mutex);
    return Ftb.vkDeviceWaitIdle(Device);
}

void DeviceVulkan::DestroyBuffer(VkBuffer buffer, VmaAllocation allocation) noexcept {
    EnsureLostDeviceDrained();
    if (allocation) vmaDestroyBuffer(Vma->Vma, buffer, allocation);
    else Ftb.vkDestroyBuffer(Device, buffer, GetAllocationCallbacks());
}

void DeviceVulkan::DestroyImage(VkImage image, VmaAllocation allocation) noexcept {
    EnsureLostDeviceDrained();
    if (allocation) vmaDestroyImage(Vma->Vma, image, allocation);
    else Ftb.vkDestroyImage(Device, image, GetAllocationCallbacks());
}

void DeviceVulkan::ResetCommandPool(VkCommandPool pool, bool used) noexcept {
    if (used && !IsDeviceLost()) {
        const VkResult result = Ftb.vkResetCommandPool(Device, pool, 0);
        if (result != VK_SUCCESS && !MarkDeviceLost(result, "vkResetCommandPool")) RADRAY_ABORT("vkResetCommandPool failed: {}", result);
    }
    EnsureLostDeviceDrained();
}

VkResult DeviceVulkan::FreeDescriptorSet(VkDescriptorPool pool, VkDescriptorSet set) noexcept {
    EnsureLostDeviceDrained();
    return Ftb.vkFreeDescriptorSets(Device, pool, 1, &set);
}

void DeviceVulkan::FreeCommandBuffer(VkCommandPool pool, VkCommandBuffer buffer) noexcept {
    EnsureLostDeviceDrained();
    Ftb.vkFreeCommandBuffers(Device, pool, 1, &buffer);
}

void DeviceVulkan::DestroySurface(VkSurfaceKHR surface) noexcept {
    EnsureLostDeviceDrained();
    vkDestroySurfaceKHR(Instance->Instance, surface, GetAllocationCallbacks());
}

#ifdef RADRAY_ENABLE_PROFILER
void DeviceVulkan::DestroyProfilerContext(void* context) noexcept {
    EnsureLostDeviceDrained();
    TracyVkDestroy(static_cast<TracyVkCtx>(context));
}
#endif

void DeviceVulkan::EnsureLostDeviceDrained() noexcept {
    if (!IsDeviceLost() || LostDrained.load(std::memory_order_acquire)) return;
    std::lock_guard lock{LostDrainMutex};
    if (LostDrained.load(std::memory_order_relaxed)) return;
    const auto result = WaitDeviceIdleSerialized();
    if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) RADRAY_ABORT("vkDeviceWaitIdle after loss failed: {}", result);
    LostDrained.store(true, std::memory_order_release);
}

VkResult DeviceVulkan::WaitPresentationIdle(QueueVulkan& queue) noexcept {
    // Other queues may still need to submit timeline signals that unblock presentation.
    std::lock_guard lock{queue.Mutex};
    if (IsDeviceLost()) return VK_ERROR_DEVICE_LOST;
    return Ftb.vkQueueWaitIdle(queue.Queue);
}

GpuBackend DeviceVulkan::GetBackend() noexcept {
    return GpuBackend::Vulkan;
}

GpuMemoryBudget DeviceVulkan::QueryMemoryBudget() const noexcept {
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(Vma->Vma, budgets);
    const VkPhysicalDeviceMemoryProperties* physical{};
    vmaGetMemoryProperties(Vma->Vma, &physical);
    GpuMemoryBudget result{};
    const auto arch = Capabilities.Memory.Architecture;
    const bool uma = arch == MemoryArchitecture::IntegratedUMA || arch == MemoryArchitecture::CacheCoherentUMA;
    for (uint32_t i = 0; i < physical->memoryHeapCount; ++i) {
        const auto add = [&](MemorySegmentBudget& segment) {
            segment.BudgetBytes += budgets[i].budget;
            segment.UsageBytes += budgets[i].usage;
        };
        if (LocalHeapBits & (1u << i)) add(result.DeviceLocal);
        if (UploadHeapBits & (1u << i)) add(result.DeviceUpload);
        if (!uma && !(physical->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) add(result.HostShared);
    }
    if (uma) result.DeviceUpload = result.DeviceLocal;
    return result;
}

const GpuDeviceCapabilities& DeviceVulkan::GetCapabilities() const noexcept {
    return Capabilities;
}

GpuObjectTags LegacyFenceVulkan::GetTag() const noexcept {
    return GpuObjectTag::UNKNOWN;
}

GpuObjectTags LegacySemaphoreVulkan::GetTag() const noexcept {
    return GpuObjectTag::UNKNOWN;
}

GpuObjectTags TimelineSemaphoreVulkan::GetTag() const noexcept {
    return GpuObjectTag::UNKNOWN;
}

GpuObjectTags SurfaceVulkan::GetTag() const noexcept {
    return GpuObjectTag::UNKNOWN;
}

GpuObjectTags BufferViewVulkan::GetTag() const noexcept {
    return GpuObjectTag::UNKNOWN;
}

TextureViewDescriptor ImageViewVulkan::GetDesc() const noexcept {
    return Mdesc;
}

ShaderStages ShaderModuleVulkan::GetStages() const noexcept {
    return Stages;
}

}  // namespace radray::gpu::vulkan
