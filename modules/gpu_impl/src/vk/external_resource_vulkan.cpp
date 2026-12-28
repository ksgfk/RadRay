#include "external_resource_vulkan.h"

#include <radray/platform.h>
#include "../external_resource.h"

#include <radray/logger.h>
#include <radray/inline_vector.h>
#include <radray/gpu/external_resource.h>
#include <radray/gpu/types.h>
#include <radray/gpu/validation.h>

#include <algorithm>
#include <limits>
#include <span>
#include <variant>
#include <utility>

#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <vulkan/vulkan_core.h>

#if defined(RADRAY_PLATFORM_LINUX)
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#elif defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/win32_headers.h>
#include <vulkan/vulkan_win32.h>
#endif

namespace radray::gpu::vulkan {
namespace {

#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_PLATFORM_LINUX)
enum class VulkanExternalExtension { Memory, Semaphore };

const char* GetExternalExtensionName(VulkanExternalExtension extension) noexcept {
#ifdef RADRAY_PLATFORM_WINDOWS
    return extension == VulkanExternalExtension::Memory ? VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME
                                                        : VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME;
#else
    return extension == VulkanExternalExtension::Memory ? VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME
                                                        : VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
#endif
}
#endif

#ifdef RADRAY_PLATFORM_WINDOWS
template <class Function>
Function LoadDeviceFunction(DeviceVulkan* device, const char* name) noexcept {
    return reinterpret_cast<Function>(vkGetDeviceProcAddr(device->Device, name));
}
#endif

}  // namespace

vector<const char*> GetVulkanExternalExtensions([[maybe_unused]] std::span<VkExtensionProperties> available) {
    vector<const char*> result;
#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_PLATFORM_LINUX)
    for (const auto kind : {VulkanExternalExtension::Memory, VulkanExternalExtension::Semaphore}) {
        const auto* name = GetExternalExtensionName(kind);
        if (IsValidateExtensions(name, available)) result.push_back(name);
    }
#endif
    return result;
}

void InitializeVulkanExternalFunctions([[maybe_unused]] DeviceVulkan* device,
                                       [[maybe_unused]] std::span<const char* const> enabled) noexcept {
#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_PLATFORM_LINUX)
    const auto isEnabled = [enabled](VulkanExternalExtension extension) {
        const std::string_view name = GetExternalExtensionName(extension);
        return std::ranges::find(enabled, name) != enabled.end();
    };
#if defined(RADRAY_PLATFORM_WINDOWS)
    device->ExternalMemory = isEnabled(VulkanExternalExtension::Memory) &&
        LoadDeviceFunction<PFN_vkGetMemoryWin32HandleKHR>(device, "vkGetMemoryWin32HandleKHR") &&
        LoadDeviceFunction<PFN_vkGetMemoryWin32HandlePropertiesKHR>(device, "vkGetMemoryWin32HandlePropertiesKHR");
    device->ExternalSemaphore = isEnabled(VulkanExternalExtension::Semaphore) &&
        LoadDeviceFunction<PFN_vkGetSemaphoreWin32HandleKHR>(device, "vkGetSemaphoreWin32HandleKHR") &&
        LoadDeviceFunction<PFN_vkImportSemaphoreWin32HandleKHR>(device, "vkImportSemaphoreWin32HandleKHR");
#else
    device->ExternalMemory = isEnabled(VulkanExternalExtension::Memory) && device->Ftb.vkGetMemoryFdKHR;
    device->ExternalSemaphore = isEnabled(VulkanExternalExtension::Semaphore) &&
        device->Ftb.vkGetSemaphoreFdKHR && device->Ftb.vkImportSemaphoreFdKHR;
#endif
#endif
}

#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_PLATFORM_LINUX)
namespace {

ExternalError Fail(std::string_view op, ExternalError error, std::string_view parameters = {}) noexcept {
    return detail::LogExternalError(op, GpuBackend::Vulkan, std::move(error), parameters);
}

ExternalError NativeError(DeviceVulkan* device, VkResult r, std::string_view operation) noexcept {
    device->MarkDeviceLost(r, operation);
    return {radray::format("{} failed: {}", operation, r), ExternalNativeApi::Vulkan, r};
}

struct VulkanExternalPlatformOps {
#ifdef RADRAY_PLATFORM_WINDOWS
    using MemoryImport = VkImportMemoryWin32HandleInfoKHR;
#else
    using MemoryImport = VkImportMemoryFdInfoKHR;
#endif

    static VkExternalMemoryHandleTypeFlagBits MemoryHandleType(ExternalMemoryHandleType type) noexcept;
    static VkExternalSemaphoreHandleTypeFlagBits FenceHandleType(ExternalFenceHandleType type) noexcept;
    static ExternalResult<ExternalDeviceIdentity> Identity(DeviceVulkan* device) noexcept;
    static std::optional<ExternalError> ValidateHandle(BorrowedExternalHandle handle) noexcept;
    static ExternalResult<OwnedExternalHandle> ExportMemory(DeviceVulkan* device, VkDeviceMemory memory, ExternalMemoryHandleType type) noexcept;
    static ExternalResult<OwnedExternalHandle> ExportSemaphore(DeviceVulkan* device, VkSemaphore semaphore, ExternalFenceHandleType type) noexcept;
    static std::optional<ExternalError> ImportSemaphore(DeviceVulkan* device, VkSemaphore semaphore, BorrowedExternalHandle handle, ExternalFenceHandleType type) noexcept;
    static ExternalResult<uint32_t> ImportMemoryTypes(DeviceVulkan* device, BorrowedExternalHandle handle, ExternalMemoryHandleType type) noexcept;
    static MemoryImport MakeImportInfo(BorrowedExternalHandle handle, ExternalMemoryHandleType type) noexcept;
    static std::optional<ExternalError> AllocateImportedMemory(DeviceVulkan* device, const VkMemoryRequirements& requirements,
                                                               const VmaAllocationCreateInfo& create, VkMemoryDedicatedAllocateInfo& dedicated,
                                                               VmaAllocation* allocation, VmaAllocationInfo* info) noexcept;
};

#ifdef RADRAY_PLATFORM_WINDOWS
VkExternalMemoryHandleTypeFlagBits VulkanExternalPlatformOps::MemoryHandleType(ExternalMemoryHandleType type) noexcept {
    switch (type) {
        case ExternalMemoryHandleType::D3D12Resource: return VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        case ExternalMemoryHandleType::OpaqueWin32: return VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        default: return static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    }
}

VkExternalSemaphoreHandleTypeFlagBits VulkanExternalPlatformOps::FenceHandleType(ExternalFenceHandleType type) noexcept {
    switch (type) {
        case ExternalFenceHandleType::D3D12Fence: return VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        case ExternalFenceHandleType::OpaqueWin32: return VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        default: return static_cast<VkExternalSemaphoreHandleTypeFlagBits>(0);
    }
}

ExternalResult<ExternalDeviceIdentity> VulkanExternalPlatformOps::Identity(DeviceVulkan* device) noexcept {
    ExternalDeviceIdentity result;
    const auto& id = device->ExtProperties.Vulkan11;
    if (!id.deviceLUIDValid) return ExternalError{"Vulkan device does not provide a valid LUID"};
    if (id.deviceNodeMask != 1) return ExternalError{radray::format("External resources require Vulkan node mask 1; device reports {:#x}", id.deviceNodeMask)};
    std::copy_n(id.deviceLUID, result.Luid.size(), result.Luid.begin());
    result.NodeMask = id.deviceNodeMask;
    return result;
}

std::optional<ExternalError> VulkanExternalPlatformOps::ValidateHandle(BorrowedExternalHandle handle) noexcept {
    if (handle.Kind != ExternalSystemHandleKind::Win32Handle || !handle.IsValid())
        return ExternalError{"Invalid Win32 handle", ExternalNativeApi::Win32, ERROR_INVALID_HANDLE};
    return std::nullopt;
}

ExternalResult<OwnedExternalHandle> VulkanExternalPlatformOps::ExportMemory(DeviceVulkan* device, VkDeviceMemory memory, ExternalMemoryHandleType type) noexcept {
    const VkMemoryGetWin32HandleInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, nullptr, memory, MemoryHandleType(type)};
    HANDLE handle = nullptr;
    const auto get = LoadDeviceFunction<PFN_vkGetMemoryWin32HandleKHR>(device, "vkGetMemoryWin32HandleKHR");
    const auto r = get(device->Device, &info, &handle);
    if (r != VK_SUCCESS) return NativeError(device, r, "vkGetMemoryWin32HandleKHR");
    return OwnedExternalHandle{BorrowedExternalHandle::Win32(handle)};
}

ExternalResult<OwnedExternalHandle> VulkanExternalPlatformOps::ExportSemaphore(DeviceVulkan* device, VkSemaphore semaphore, ExternalFenceHandleType type) noexcept {
    const VkSemaphoreGetWin32HandleInfoKHR info{VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR, nullptr, semaphore, FenceHandleType(type)};
    HANDLE handle = nullptr;
    const auto get = LoadDeviceFunction<PFN_vkGetSemaphoreWin32HandleKHR>(device, "vkGetSemaphoreWin32HandleKHR");
    const auto r = get(device->Device, &info, &handle);
    if (r != VK_SUCCESS) return NativeError(device, r, "vkGetSemaphoreWin32HandleKHR");
    return OwnedExternalHandle{BorrowedExternalHandle::Win32(handle)};
}

std::optional<ExternalError> VulkanExternalPlatformOps::ImportSemaphore(DeviceVulkan* device, VkSemaphore semaphore, BorrowedExternalHandle handle, ExternalFenceHandleType type) noexcept {
    const VkImportSemaphoreWin32HandleInfoKHR info{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR, nullptr, semaphore, 0, FenceHandleType(type), reinterpret_cast<HANDLE>(handle.Value), nullptr};
    const auto import = LoadDeviceFunction<PFN_vkImportSemaphoreWin32HandleKHR>(device, "vkImportSemaphoreWin32HandleKHR");
    const auto r = import(device->Device, &info);
    if (r != VK_SUCCESS) return NativeError(device, r, "vkImportSemaphoreWin32HandleKHR");
    return std::nullopt;
}

ExternalResult<uint32_t> VulkanExternalPlatformOps::ImportMemoryTypes(DeviceVulkan* device, BorrowedExternalHandle handle, ExternalMemoryHandleType type) noexcept {
    if (type != ExternalMemoryHandleType::D3D12Resource) return std::numeric_limits<uint32_t>::max();
    VkMemoryWin32HandlePropertiesKHR properties{};
    properties.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
    const auto get = LoadDeviceFunction<PFN_vkGetMemoryWin32HandlePropertiesKHR>(device, "vkGetMemoryWin32HandlePropertiesKHR");
    const auto r = get(device->Device, MemoryHandleType(type), reinterpret_cast<HANDLE>(handle.Value), &properties);
    if (r != VK_SUCCESS) return NativeError(device, r, "vkGetMemoryWin32HandlePropertiesKHR");
    if (properties.memoryTypeBits == 0) return ExternalError{"External memory handle has no compatible Vulkan memory types"};
    return properties.memoryTypeBits;
}

VulkanExternalPlatformOps::MemoryImport VulkanExternalPlatformOps::MakeImportInfo(BorrowedExternalHandle handle, ExternalMemoryHandleType type) noexcept {
    return {VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, nullptr, MemoryHandleType(type), reinterpret_cast<HANDLE>(handle.Value), nullptr};
}

std::optional<ExternalError> VulkanExternalPlatformOps::AllocateImportedMemory(DeviceVulkan* device, const VkMemoryRequirements& requirements,
                                                                              const VmaAllocationCreateInfo& create, VkMemoryDedicatedAllocateInfo& dedicated,
                                                                              VmaAllocation* allocation, VmaAllocationInfo* info) noexcept {
    const auto r = vmaAllocateDedicatedMemory(device->Vma->Vma, &requirements, &create, &dedicated, allocation, info);
    if (r != VK_SUCCESS) return NativeError(device, r, "vmaAllocateDedicatedMemory (opaque import)");
    return std::nullopt;
}
#else

VkExternalMemoryHandleTypeFlagBits VulkanExternalPlatformOps::MemoryHandleType(ExternalMemoryHandleType type) noexcept {
    return type == ExternalMemoryHandleType::OpaqueFd ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
                                                     : static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
}

VkExternalSemaphoreHandleTypeFlagBits VulkanExternalPlatformOps::FenceHandleType(ExternalFenceHandleType type) noexcept {
    return type == ExternalFenceHandleType::OpaqueFd ? VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
                                                    : static_cast<VkExternalSemaphoreHandleTypeFlagBits>(0);
}

ExternalResult<ExternalDeviceIdentity> VulkanExternalPlatformOps::Identity(DeviceVulkan* device) noexcept {
    ExternalDeviceIdentity result;
    const auto& id = device->ExtProperties.Vulkan11;
    std::copy_n(id.deviceUUID, result.DeviceUuid.size(), result.DeviceUuid.begin());
    return result;
}

std::optional<ExternalError> VulkanExternalPlatformOps::ValidateHandle(BorrowedExternalHandle handle) noexcept {
    if (handle.Kind != ExternalSystemHandleKind::PosixFd || !handle.IsValid())
        return ExternalError{"Invalid file descriptor", ExternalNativeApi::Posix, EBADF};
    return std::nullopt;
}

ExternalResult<OwnedExternalHandle> VulkanExternalPlatformOps::ExportMemory(DeviceVulkan* device, VkDeviceMemory memory, ExternalMemoryHandleType type) noexcept {
    const VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, memory, MemoryHandleType(type)};
    int fd = -1;
    const auto r = device->Ftb.vkGetMemoryFdKHR(device->Device, &info, &fd);
    if (r != VK_SUCCESS) return NativeError(device, r, "vkGetMemoryFdKHR");
    return OwnedExternalHandle{BorrowedExternalHandle::Fd(fd)};
}

ExternalResult<OwnedExternalHandle> VulkanExternalPlatformOps::ExportSemaphore(DeviceVulkan* device, VkSemaphore semaphore, ExternalFenceHandleType type) noexcept {
    const VkSemaphoreGetFdInfoKHR info{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr, semaphore, FenceHandleType(type)};
    int fd = -1;
    const auto r = device->Ftb.vkGetSemaphoreFdKHR(device->Device, &info, &fd);
    if (r != VK_SUCCESS) return NativeError(device, r, "vkGetSemaphoreFdKHR");
    return OwnedExternalHandle{BorrowedExternalHandle::Fd(fd)};
}

std::optional<ExternalError> VulkanExternalPlatformOps::ImportSemaphore(DeviceVulkan* device, VkSemaphore semaphore, BorrowedExternalHandle handle, ExternalFenceHandleType type) noexcept {
    const int duplicate = fcntl(static_cast<int>(handle.Value), F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) return ExternalError{"Duplicating Vulkan semaphore FD failed", ExternalNativeApi::Posix, errno};
    const VkImportSemaphoreFdInfoKHR info{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR, nullptr, semaphore, 0, FenceHandleType(type), duplicate};
    const auto r = device->Ftb.vkImportSemaphoreFdKHR(device->Device, &info);
    if (r == VK_SUCCESS) return std::nullopt;
    close(duplicate);
    return NativeError(device, r, "vkImportSemaphoreFdKHR");
}

ExternalResult<uint32_t> VulkanExternalPlatformOps::ImportMemoryTypes(DeviceVulkan*, BorrowedExternalHandle, ExternalMemoryHandleType) noexcept {
    return std::numeric_limits<uint32_t>::max();
}

VulkanExternalPlatformOps::MemoryImport VulkanExternalPlatformOps::MakeImportInfo(BorrowedExternalHandle handle, ExternalMemoryHandleType type) noexcept {
    return {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr, MemoryHandleType(type), static_cast<int>(handle.Value)};
}

std::optional<ExternalError> VulkanExternalPlatformOps::AllocateImportedMemory(DeviceVulkan* device, const VkMemoryRequirements& requirements,
                                                                              const VmaAllocationCreateInfo& create, VkMemoryDedicatedAllocateInfo& dedicated,
                                                                              VmaAllocation* allocation, VmaAllocationInfo* info) noexcept {
    auto import = *static_cast<const MemoryImport*>(dedicated.pNext);
    const int duplicate = fcntl(import.fd, F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) return ExternalError{"Duplicating Vulkan memory FD failed", ExternalNativeApi::Posix, errno};
    import.fd = duplicate;
    auto allocationInfo = dedicated;
    allocationInfo.pNext = &import;
    const auto r = vmaAllocateDedicatedMemory(device->Vma->Vma, &requirements, &create, &allocationInfo, allocation, info);
    if (r == VK_SUCCESS) return std::nullopt;
    close(duplicate);
    return NativeError(device, r, "vmaAllocateDedicatedMemory (opaque import)");
}
#endif

ExternalVulkanIdentity VulkanIdentity(DeviceVulkan* device) noexcept {
    ExternalVulkanIdentity result;
    const auto& id = device->ExtProperties.Vulkan11;
    std::copy_n(id.deviceUUID, result.DeviceUuid.size(), result.DeviceUuid.begin());
    std::copy_n(id.driverUUID, result.DriverUuid.size(), result.DriverUuid.begin());
    return result;
}
std::optional<ExternalError> AllocateOpaque(DeviceVulkan* device, VkMemoryRequirements requirements,
                                            const ExternalAllocationInfo& exported, const ExternalVulkanMemoryInfo& memory,
                                            void* import, VkBuffer buffer, VkImage image,
                                            VmaAllocation* allocation, VmaAllocationInfo* info) noexcept {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(device->PhysicalDevice, &properties);
    const auto index = memory.MemoryTypeIndex;
    if (index >= properties.memoryTypeCount || !(requirements.memoryTypeBits & (uint32_t{1} << index)) ||
        !(properties.memoryTypes[index].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        return ExternalError{"Exported memory type index is incompatible with the importing resource"};
    if (exported.Size < requirements.size) return ExternalError{"Exported allocation size is smaller than the importing resource requirements"};
    requirements.size = exported.Size;
    requirements.memoryTypeBits = uint32_t{1} << index;
    VmaAllocationCreateInfo create{};
    create.usage = VMA_MEMORY_USAGE_UNKNOWN;
    create.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    create.memoryTypeBits = requirements.memoryTypeBits;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, import, image, buffer};
    return VulkanExternalPlatformOps::AllocateImportedMemory(device, requirements, create, dedicated, allocation, info);
}
VkBufferUsageFlags BufferUsage(BufferUses u) noexcept {
    VkBufferUsageFlags result = 0;
    if (u.HasFlag(BufferUse::CopySource)) result |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (u.HasFlag(BufferUse::CopyDestination)) result |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (u.HasFlag(BufferUse::Index)) result |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if (u.HasFlag(BufferUse::Vertex)) result |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if (u.HasFlag(BufferUse::CBuffer)) result |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (u.HasFlag(BufferUse::Resource)) result |= VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (u.HasFlag(BufferUse::UnorderedAccess)) result |= VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (u.HasFlag(BufferUse::Indirect)) result |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    return result;
}
ExternalSupport DirectionSupport(bool exportable, bool importable, std::string_view handleType) noexcept {
    ExternalSupport result{exportable, importable, {}};
    if (!exportable || !importable)
        result.Reason.Message = radray::format("Vulkan does not support {} {} for the requested resource", handleType, !exportable && !importable ? "export or import" : !exportable ? "export"
                                                                                                                                                                                  : "import");
    return result;
}
ExternalSupport MemorySupport(VkExternalMemoryFeatureFlags flags, ExternalMemoryHandleType type) noexcept {
    return DirectionSupport((flags & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0, (flags & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0, detail::ExternalHandleName(type));
}
ExternalResult<unique_ptr<BufferVulkan>> MakeBuffer(DeviceVulkan* device, const BufferDescriptor& desc, uint64_t nativeSize, ExternalMemoryHandleType type, void* next, uint32_t types, Nullable<const ExternalBufferInfo*> opaque = nullptr) noexcept {
    const VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, VkExternalMemoryHandleTypeFlags(VulkanExternalPlatformOps::MemoryHandleType(type))};
    VkBufferCreateInfo create{};
    create.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    create.pNext = &external;
    create.size = nativeSize;
    create.usage = BufferUsage(desc.Usage);
    create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    alloc.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    alloc.memoryTypeBits = types;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VmaAllocationInfo info{};
    if (opaque) {
        auto r = device->Ftb.vkCreateBuffer(device->Device, &create, device->GetAllocationCallbacks(), &buffer);
        if (r != VK_SUCCESS) return NativeError(device, r, "vkCreateBuffer");
        VkMemoryRequirements requirements{};
        device->Ftb.vkGetBufferMemoryRequirements(device->Device, buffer, &requirements);
        if (const auto error = AllocateOpaque(device, requirements, opaque.Get()->Allocation, *opaque.Get()->VulkanMemory,
                                              next, buffer, VK_NULL_HANDLE, &allocation, &info)) {
            device->DestroyBuffer(buffer, VK_NULL_HANDLE);
            return *error;
        }
        r = vmaBindBufferMemory(device->Vma->Vma, allocation, buffer);
        if (r != VK_SUCCESS) {
            auto error = NativeError(device, r, "vmaBindBufferMemory");

            device->DestroyBuffer(buffer, allocation);
            return error;
        }
    } else {
        const auto r = vmaCreateDedicatedBuffer(device->Vma->Vma, &create, &alloc, next, &buffer, &allocation, &info);
        if (r != VK_SUCCESS) return NativeError(device, r, "vmaCreateDedicatedBuffer");
    }
    auto result = make_unique<BufferVulkan>(device, buffer, allocation, info);
    result->ReqSize = nativeSize;
    result->ReqSizeLogical = desc.Size;
    result->Memory = MemoryType::DeviceLocal;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints | ResourceHint::Dedicated;
    return result;
}
ExternalResult<unique_ptr<ImageVulkan>> MakeImage(DeviceVulkan* device, const TextureDescriptor& desc, const ExternalTextureDescriptor& options, void* next, uint32_t types, Nullable<const ExternalTextureInfo*> imported = nullptr) noexcept {
    const VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, nullptr, VkExternalMemoryHandleTypeFlags(VulkanExternalPlatformOps::MemoryHandleType(options.HandleType))};
    auto create = MakeTextureImageCreateInfo(desc, options.AllowFormatReinterpretation);
    create.pNext = &external;
    if (imported && imported->SourceBackend == GpuBackend::Vulkan) {
        create.format = static_cast<VkFormat>(imported->NativeFormat);
        create.flags = imported->NativeFlags;
        create.usage = imported->NativeUsage;
        create.tiling = static_cast<VkImageTiling>(imported->NativeTiling);
    }
    const auto opaque = options.HandleType != ExternalMemoryHandleType::D3D12Resource ? imported : nullptr;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    alloc.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    alloc.memoryTypeBits = types;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VmaAllocationInfo info{};
    if (opaque) {
        auto r = device->Ftb.vkCreateImage(device->Device, &create, device->GetAllocationCallbacks(), &image);
        if (r != VK_SUCCESS) return NativeError(device, r, "vkCreateImage");
        VkMemoryRequirements requirements{};
        device->Ftb.vkGetImageMemoryRequirements(device->Device, image, &requirements);
        if (const auto error = AllocateOpaque(device, requirements, opaque.Get()->Allocation, *opaque.Get()->VulkanMemory,
                                              next, VK_NULL_HANDLE, image, &allocation, &info)) {
            device->DestroyImage(image, VK_NULL_HANDLE);
            return *error;
        }
        r = vmaBindImageMemory(device->Vma->Vma, allocation, image);
        if (r != VK_SUCCESS) {
            auto error = NativeError(device, r, "vmaBindImageMemory");

            device->DestroyImage(image, allocation);
            return error;
        }
    } else {
        const auto r = vmaCreateDedicatedImage(device->Vma->Vma, &create, &alloc, next, &image, &allocation, &info);
        if (r != VK_SUCCESS) return NativeError(device, r, "vmaCreateDedicatedImage");
    }
    auto result = make_unique<ImageVulkan>(device, image, allocation, info);
    result->RawFormat = create.format;
    result->Dim = desc.Dim;
    result->Width = desc.Width;
    result->Height = desc.Height;
    result->DepthOrArraySize = desc.DepthOrArraySize;
    result->MipLevels = desc.MipLevels;
    result->SampleCount = desc.SampleCount;
    result->Format = desc.Format;
    result->Memory = MemoryType::DeviceLocal;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints | ResourceHint::Dedicated;
    result->CreateFlags = create.flags;
    result->NativeUsage = create.usage;
    return result;
}
}  // namespace

ExternalResourceVulkan::ExternalResourceVulkan(DeviceVulkan* device) noexcept : _device(device) {}

bool ExternalResourceVulkan::AcquireOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers) noexcept {
    return RecordOwnership(command, barriers, true);
}

bool ExternalResourceVulkan::ReleaseOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers) noexcept {
    return RecordOwnership(command, barriers, false);
}

bool ExternalResourceVulkan::RecordOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers, bool acquire) noexcept {
    if (barriers.empty()) return true;
    if (_device->IsDeviceLost()) return false;
    const auto* cmd = CastVkObject(command);
    const uint32_t family = cmd->CmdPool->Queue->Family.Family;
    const uint32_t source = acquire ? VK_QUEUE_FAMILY_EXTERNAL : family;
    const uint32_t destination = acquire ? family : VK_QUEUE_FAMILY_EXTERNAL;
    constexpr VkAccessFlags access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    const VkAccessFlags srcAccess = acquire ? 0u : access;
    const VkAccessFlags dstAccess = acquire ? access : 0u;
    InlineVector<VkBufferMemoryBarrier, 8> buffers;
    InlineVector<VkImageMemoryBarrier, 8> images;
    for (const auto& barrier : barriers) {
        if (const auto* b = std::get_if<ExternalBufferBarrier>(&barrier)) {
            const auto* buffer = CastVkObject(b->Target);
            const auto size = b->Range.Size == BufferRange::All() ? buffer->ReqSize - b->Range.Offset : b->Range.Size;
            buffers.push_back({VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, srcAccess, dstAccess,
                               source, destination, buffer->Buffer, b->Range.Offset, size});
        } else if (const auto* texture = std::get_if<ExternalTextureBarrier>(&barrier)) {
            const auto* image = CastVkObject(texture->Target);
            const auto range = ResolveSubresourceRange(image->GetDesc(), texture->Range);
            images.push_back({VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, srcAccess, dstAccess, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, source, destination, image->Image, {range.Aspects.value(), range.BaseMipLevel, range.MipLevelCount, range.BaseArrayLayer, range.ArrayLayerCount}});
        }
    }
    _device->Ftb.vkCmdPipelineBarrier(
        cmd->CmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
        static_cast<uint32_t>(buffers.size()), buffers.data(), static_cast<uint32_t>(images.size()), images.data());
    return true;
}

ExternalResult<ExternalDeviceIdentity> ExternalResourceVulkan::GetDeviceIdentity() const noexcept {
    if (_device->IsDeviceLost()) return ExternalError{"Device lost"};
    return VulkanExternalPlatformOps::Identity(_device);
}
ExternalSupport ExternalResourceVulkan::QueryBufferSupport(const BufferDescriptor& desc, const ExternalResourceDescriptor& external) const noexcept {
    if (desc.Memory != MemoryType::DeviceLocal || !IsValidBufferDescriptor(desc, _device->ExtProperties.Vulkan11.maxMemoryAllocationSize)) return {false, false, {"External buffers require valid DeviceLocal usage"}};
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return {false, false, *error};
    if (!VulkanExternalPlatformOps::MemoryHandleType(external.HandleType) || !_device->ExternalMemory)
        return {false, false, {"External memory handle type or Vulkan entry points unavailable"}};
    const VkPhysicalDeviceExternalBufferInfo input{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, nullptr, 0, BufferUsage(desc.Usage), VulkanExternalPlatformOps::MemoryHandleType(external.HandleType)};
    VkExternalBufferProperties output{};
    output.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
    vkGetPhysicalDeviceExternalBufferProperties(_device->PhysicalDevice, &input, &output);
    return MemorySupport(output.externalMemoryProperties.externalMemoryFeatures, external.HandleType);
}
ExternalSupport ExternalResourceVulkan::QueryTextureSupport(const TextureDescriptor& desc, const ExternalTextureDescriptor& external) const noexcept {
    if (desc.Hints.HasFlag(ResourceHint::Memoryless)) return {false, false, {"Memoryless textures cannot be shared"}};
    const auto& limits = _device->Properties.limits;
    auto [valid, reason] = ValidateTextureDescriptor(
        desc, limits.maxImageDimension1D, limits.maxImageDimension2D,
        limits.maxImageDimension3D, limits.maxImageArrayLayers);
    if (!valid) return {false, false, {std::move(reason)}};
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return {false, false, *error};
    if (!VulkanExternalPlatformOps::MemoryHandleType(external.HandleType) || !_device->ExternalMemory)
        return {false, false, {"External memory handle type or Vulkan entry points unavailable"}};
    const VkPhysicalDeviceExternalImageFormatInfo externalInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, nullptr, VulkanExternalPlatformOps::MemoryHandleType(external.HandleType)};
    const auto native = MakeTextureImageCreateInfo(desc, external.AllowFormatReinterpretation);
    if ((native.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) &&
        (native.extent.width > _device->Properties.limits.maxFramebufferWidth || native.extent.height > _device->Properties.limits.maxFramebufferHeight))
        return {false, false, {"Texture attachment dimensions exceed the Vulkan framebuffer limits"}};
    const VkPhysicalDeviceImageFormatInfo2 input{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &externalInfo, native.format, native.imageType, native.tiling, native.usage, native.flags};
    VkExternalImageFormatProperties externalProperties{};
    externalProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    VkImageFormatProperties2 output{};
    output.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    output.pNext = &externalProperties;
    const auto r = vkGetPhysicalDeviceImageFormatProperties2(_device->PhysicalDevice, &input, &output);
    if (r != VK_SUCCESS) return {false, false, NativeError(_device, r, radray::format("vkGetPhysicalDeviceImageFormatProperties2 for {}", detail::ExternalHandleName(external.HandleType)))};
    const auto& p = output.imageFormatProperties;
    if (native.extent.width > p.maxExtent.width || native.extent.height > p.maxExtent.height || native.extent.depth > p.maxExtent.depth ||
        native.mipLevels > p.maxMipLevels || native.arrayLayers > p.maxArrayLayers || !(p.sampleCounts & native.samples)) return {false, false, {"Texture dimensions, mip count, layer count or sample count exceed the Vulkan external image limits"}};
    return MemorySupport(externalProperties.externalMemoryProperties.externalMemoryFeatures, external.HandleType);
}
ExternalSupport ExternalResourceVulkan::QueryFenceSupport(ExternalFenceHandleType type) const noexcept {
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return {false, false, *error};
    if (!VulkanExternalPlatformOps::FenceHandleType(type) || !_device->ExternalSemaphore)
        return {false, false, {"External semaphore handle type or Vulkan entry points unavailable"}};
    const VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    const VkPhysicalDeviceExternalSemaphoreInfo input{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, &timeline, VulkanExternalPlatformOps::FenceHandleType(type)};
    VkExternalSemaphoreProperties output{};
    output.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
    vkGetPhysicalDeviceExternalSemaphoreProperties(_device->PhysicalDevice, &input, &output);
    return DirectionSupport((output.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0, (output.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0, radray::format("timeline {}", detail::ExternalHandleName(type)));
}
ExternalResult<unique_ptr<Buffer>> ExternalResourceVulkan::CreateExportableBuffer(const BufferDescriptor& desc, const ExternalResourceDescriptor& external) noexcept {
    const auto params = radray::format("handleType={} size={} usage={}", radray::gpu::detail::ExternalHandleName(external.HandleType), desc.Size, desc.Usage);
    const auto support = QueryBufferSupport(desc, external);
    if (!support.CanCreateExportable) return Fail("CreateExportableBuffer", support.Reason, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("CreateExportableBuffer", *error, params);
    uint64_t size = desc.Size;
    if (desc.Usage.HasFlag(BufferUse::CBuffer)) {
        const uint64_t alignment = std::max<uint64_t>(256, _device->Properties.limits.minUniformBufferOffsetAlignment);
        if (size > std::numeric_limits<uint64_t>::max() - (alignment - 1)) return Fail("CreateExportableBuffer", {"Aligned buffer size would overflow uint64_t"}, params);
        size = (size + alignment - 1) / alignment * alignment;
    }
    VkExportMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, VkExternalMemoryHandleTypeFlags(VulkanExternalPlatformOps::MemoryHandleType(external.HandleType))};
    auto created = MakeBuffer(_device, desc, size, external.HandleType, &allocation, std::numeric_limits<uint32_t>::max());
    if (auto* error = std::get_if<ExternalError>(&created)) return Fail("CreateExportableBuffer", *error, params);
    auto result = std::get<unique_ptr<BufferVulkan>>(std::move(created));
    auto handle = VulkanExternalPlatformOps::ExportMemory(_device, result->AllocInfo.deviceMemory, external.HandleType);
    if (auto* error = std::get_if<ExternalError>(&handle)) return Fail("CreateExportableBuffer", *error, params);
    result->ExternalInfo = ExternalBufferInfo{external.HandleType, std::get<ExternalDeviceIdentity>(identity), GpuBackend::Vulkan, result->GetDesc(), size, 0, BufferUsage(desc.Usage), {result->AllocInfo.size, 0, true}, std::nullopt};
    if (external.HandleType != ExternalMemoryHandleType::D3D12Resource)
        result->ExternalInfo->VulkanMemory = ExternalVulkanMemoryInfo{VulkanIdentity(_device), result->AllocInfo.memoryType};
    result->ExternalHandle = std::get<OwnedExternalHandle>(std::move(handle));
    return unique_ptr<Buffer>{std::move(result)};
}
ExternalResult<unique_ptr<Texture>> ExternalResourceVulkan::CreateExportableTexture(const TextureDescriptor& desc, const ExternalTextureDescriptor& external) noexcept {
    const auto params = radray::format("handleType={} dim={} {}x{} depthOrLayers={} mips={} samples={} format={} usage={} reinterpret={}", radray::gpu::detail::ExternalHandleName(external.HandleType), desc.Dim, desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels, desc.SampleCount, desc.Format, desc.Usage, external.AllowFormatReinterpretation);
    const auto support = QueryTextureSupport(desc, external);
    if (!support.CanCreateExportable) return Fail("CreateExportableTexture", support.Reason, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("CreateExportableTexture", *error, params);
    VkExportMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, VkExternalMemoryHandleTypeFlags(VulkanExternalPlatformOps::MemoryHandleType(external.HandleType))};
    auto created = MakeImage(_device, desc, external, &allocation, std::numeric_limits<uint32_t>::max());
    if (auto* error = std::get_if<ExternalError>(&created)) return Fail("CreateExportableTexture", *error, params);
    auto result = std::get<unique_ptr<ImageVulkan>>(std::move(created));
    auto handle = VulkanExternalPlatformOps::ExportMemory(_device, result->AllocInfo.deviceMemory, external.HandleType);
    if (auto* error = std::get_if<ExternalError>(&handle)) return Fail("CreateExportableTexture", *error, params);
    result->ExternalInfo = ExternalTextureInfo{external.HandleType, std::get<ExternalDeviceIdentity>(identity), GpuBackend::Vulkan, result->GetDesc(), uint32_t(result->RawFormat), result->CreateFlags, result->NativeUsage, uint32_t(VK_IMAGE_TILING_OPTIMAL), {result->AllocInfo.size, 0, true}, std::nullopt};
    if (external.HandleType != ExternalMemoryHandleType::D3D12Resource)
        result->ExternalInfo->VulkanMemory = ExternalVulkanMemoryInfo{VulkanIdentity(_device), result->AllocInfo.memoryType};
    result->ExternalInfo->AllowFormatReinterpretation = external.AllowFormatReinterpretation;
    result->ExternalHandle = std::get<OwnedExternalHandle>(std::move(handle));
    return unique_ptr<Texture>{std::move(result)};
}
ExternalResult<unique_ptr<Fence>> ExternalResourceVulkan::CreateExportableFence(const ExternalFenceDescriptor& desc) noexcept {
    const auto params = radray::format("handleType={} initialValue={}", radray::gpu::detail::ExternalHandleName(desc.HandleType), desc.InitialValue);
    const auto support = QueryFenceSupport(desc.HandleType);
    if (!support.CanCreateExportable) return Fail("CreateExportableFence", support.Reason, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("CreateExportableFence", *error, params);
    const VkExportSemaphoreCreateInfo external{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr, VkExternalSemaphoreHandleTypeFlags(VulkanExternalPlatformOps::FenceHandleType(desc.HandleType))};
    const VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, &external, VK_SEMAPHORE_TYPE_TIMELINE, desc.InitialValue};
    const VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline, 0};
    VkSemaphore semaphore = VK_NULL_HANDLE;
    auto r = _device->Ftb.vkCreateSemaphore(_device->Device, &create, _device->GetAllocationCallbacks(), &semaphore);
    if (r != VK_SUCCESS) return Fail("CreateExportableFence", NativeError(_device, r, "vkCreateSemaphore"), params);
    auto owned = make_unique<TimelineSemaphoreVulkan>(_device, semaphore);
    auto exported = VulkanExternalPlatformOps::ExportSemaphore(_device, semaphore, desc.HandleType);
    if (auto* error = std::get_if<ExternalError>(&exported)) return Fail("CreateExportableFence", *error, params);
    auto result = make_unique<FenceVulkan>(_device, std::move(owned));
    result->ExternalInfo = ExternalFenceInfo{desc.HandleType, std::get<ExternalDeviceIdentity>(identity), std::nullopt};
    if (desc.HandleType != ExternalFenceHandleType::D3D12Fence) result->ExternalInfo->VulkanIdentity = VulkanIdentity(_device);
    result->ExternalHandle = std::get<OwnedExternalHandle>(std::move(exported));
    return unique_ptr<Fence>{std::move(result)};
}
ExternalResult<ExternalBufferExport> ExternalResourceVulkan::ExportBuffer(Buffer* b) noexcept {
    return gpu::detail::ExportExternalObject<BufferVulkan, ExternalBufferExport>(*_device, b, "ExportBuffer");
}
ExternalResult<ExternalTextureExport> ExternalResourceVulkan::ExportTexture(Texture* t) noexcept {
    return gpu::detail::ExportExternalObject<ImageVulkan, ExternalTextureExport>(*_device, t, "ExportTexture");
}
ExternalResult<ExternalFenceExport> ExternalResourceVulkan::ExportFence(Fence* f) noexcept {
    return gpu::detail::ExportExternalObject<FenceVulkan, ExternalFenceExport>(*_device, f, "ExportFence");
}
ExternalResult<unique_ptr<Buffer>> ExternalResourceVulkan::ImportBuffer(BorrowedExternalHandle handle, const ExternalBufferInfo& info) noexcept {
    const auto params = radray::format("handleType={} size={} nativeSize={} usage={}", radray::gpu::detail::ExternalHandleName(info.HandleType), info.Descriptor.Size, info.NativeSize, info.Descriptor.Usage);
    const uint64_t maxBufferSize = _device->ExtProperties.Vulkan11.maxMemoryAllocationSize;
    if (info.NativeSize < info.Descriptor.Size ||
        (maxBufferSize && info.NativeSize > maxBufferSize))
        return Fail("ImportBuffer", {"Invalid exported native buffer size"}, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("ImportBuffer", *error, params);
    if (info.Device != std::get<ExternalDeviceIdentity>(identity)) return Fail("ImportBuffer", {"Exported device identity does not match the importing device"}, params);
    const auto support = QueryBufferSupport(info.Descriptor, {info.HandleType});
    if (!support.CanImport) return Fail("ImportBuffer", support.Reason, params);
    if (const auto error = VulkanExternalPlatformOps::ValidateHandle(handle)) return Fail("ImportBuffer", *error, params);
    if (info.HandleType != ExternalMemoryHandleType::D3D12Resource && (!info.VulkanMemory || info.VulkanMemory->Device != VulkanIdentity(_device)))
        return Fail("ImportBuffer", {"Missing or incompatible exported Vulkan device or driver UUID"}, params);
    if (info.HandleType != ExternalMemoryHandleType::D3D12Resource && (!info.Allocation.Dedicated || info.Allocation.Offset != 0))
        return Fail("ImportBuffer", {"Opaque memory import requires a dedicated allocation at offset zero"}, params);
    auto queried = VulkanExternalPlatformOps::ImportMemoryTypes(_device, handle, info.HandleType);
    if (auto* error = std::get_if<ExternalError>(&queried)) return Fail("ImportBuffer", *error, params);
    const auto types = std::get<uint32_t>(queried);
    auto import = VulkanExternalPlatformOps::MakeImportInfo(handle, info.HandleType);
    auto created = MakeBuffer(_device, info.Descriptor, info.NativeSize, info.HandleType, &import, types, info.HandleType != ExternalMemoryHandleType::D3D12Resource ? &info : nullptr);
    if (auto* error = std::get_if<ExternalError>(&created)) return Fail("ImportBuffer", *error, params);
    auto result = std::get<unique_ptr<BufferVulkan>>(std::move(created));
    result->ExternalInfo = info;
    return unique_ptr<Buffer>{std::move(result)};
}
ExternalResult<unique_ptr<Texture>> ExternalResourceVulkan::ImportTexture(BorrowedExternalHandle handle, const ExternalTextureInfo& info) noexcept {
    const auto& desc = info.Descriptor;
    const auto params = radray::format("handleType={} dim={} {}x{} depthOrLayers={} mips={} samples={} format={} usage={} reinterpret={}", radray::gpu::detail::ExternalHandleName(info.HandleType), desc.Dim, desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels, desc.SampleCount, desc.Format, desc.Usage, info.AllowFormatReinterpretation);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("ImportTexture", *error, params);
    if (info.Device != std::get<ExternalDeviceIdentity>(identity)) return Fail("ImportTexture", {"Exported device identity does not match the importing device"}, params);
    const auto support = QueryTextureSupport(desc, {info.HandleType, info.AllowFormatReinterpretation});
    if (!support.CanImport) return Fail("ImportTexture", support.Reason, params);
    if (const auto error = VulkanExternalPlatformOps::ValidateHandle(handle)) return Fail("ImportTexture", *error, params);
    if (info.HandleType != ExternalMemoryHandleType::D3D12Resource && (!info.VulkanMemory || info.VulkanMemory->Device != VulkanIdentity(_device)))
        return Fail("ImportTexture", {"Missing or incompatible exported Vulkan device or driver UUID"}, params);
    if (info.HandleType != ExternalMemoryHandleType::D3D12Resource && (!info.Allocation.Dedicated || info.Allocation.Offset != 0))
        return Fail("ImportTexture", {"Opaque memory import requires a dedicated allocation at offset zero"}, params);
    auto queried = VulkanExternalPlatformOps::ImportMemoryTypes(_device, handle, info.HandleType);
    if (auto* error = std::get_if<ExternalError>(&queried)) return Fail("ImportTexture", *error, params);
    const auto types = std::get<uint32_t>(queried);
    auto import = VulkanExternalPlatformOps::MakeImportInfo(handle, info.HandleType);
    auto created = MakeImage(_device, desc, {info.HandleType, info.AllowFormatReinterpretation}, &import, types, &info);
    if (auto* error = std::get_if<ExternalError>(&created)) return Fail("ImportTexture", *error, params);
    auto result = std::get<unique_ptr<ImageVulkan>>(std::move(created));
    result->ExternalInfo = info;
    return unique_ptr<Texture>{std::move(result)};
}
ExternalResult<unique_ptr<Fence>> ExternalResourceVulkan::ImportFence(BorrowedExternalHandle handle, const ExternalFenceInfo& info) noexcept {
    const auto params = radray::format("handleType={} nodeMask={} handle={:#x}", radray::gpu::detail::ExternalHandleName(info.HandleType), info.Device.NodeMask, handle.Value);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("ImportFence", *error, params);
    if (info.Device != std::get<ExternalDeviceIdentity>(identity)) return Fail("ImportFence", {"Exported device identity does not match the importing device"}, params);
    const auto support = QueryFenceSupport(info.HandleType);
    if (!support.CanImport) return Fail("ImportFence", support.Reason, params);
    if (const auto error = VulkanExternalPlatformOps::ValidateHandle(handle)) return Fail("ImportFence", *error, params);
    if (info.HandleType != ExternalFenceHandleType::D3D12Fence && (!info.VulkanIdentity || *info.VulkanIdentity != VulkanIdentity(_device)))
        return Fail("ImportFence", {"Missing or incompatible exported Vulkan device or driver UUID"}, params);
    const VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    const VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline, 0};
    VkSemaphore semaphore = VK_NULL_HANDLE;
    const auto created = _device->Ftb.vkCreateSemaphore(_device->Device, &create, _device->GetAllocationCallbacks(), &semaphore);
    if (created != VK_SUCCESS) return Fail("ImportFence", NativeError(_device, created, "vkCreateSemaphore"), params);
    auto owned = make_unique<TimelineSemaphoreVulkan>(_device, semaphore);
    if (const auto error = VulkanExternalPlatformOps::ImportSemaphore(_device, semaphore, handle, info.HandleType))
        return Fail("ImportFence", *error, params);
    auto result = make_unique<FenceVulkan>(_device, std::move(owned));
    result->ExternalInfo = info;
    return unique_ptr<Fence>{std::move(result)};
}
#endif

}  // namespace radray::gpu::vulkan
