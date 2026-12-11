#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <limits>

#include <radray/types.h>
#include <radray/gpu/types.h>

namespace radray::gpu {

enum class ExternalMemoryHandleType : uint32_t {
    D3D12Resource,
    OpaqueWin32,
    OpaqueFd
};

enum class ExternalFenceHandleType : uint32_t {
    D3D12Fence,
    OpaqueWin32,
    OpaqueFd
};

enum class ExternalNativeApi : uint32_t {
    None,
    Win32,
    D3D12,
    Vulkan,
    Posix
};

struct ExternalError {
    string Message;
    ExternalNativeApi NativeApi{ExternalNativeApi::None};
    int64_t NativeCode{0};
};

template <class T>
using ExternalResult = std::variant<T, ExternalError>;

enum class ExternalSystemHandleKind : uint8_t {
    None,
    Win32Handle,
    PosixFd
};

struct BorrowedExternalHandle {
    ExternalSystemHandleKind Kind{ExternalSystemHandleKind::None};
    uintptr_t Value{0};

    static BorrowedExternalHandle Win32(void* handle) noexcept;
    static BorrowedExternalHandle Fd(int fd) noexcept;
    bool IsValid() const noexcept;
};

class OwnedExternalHandle {
public:
    OwnedExternalHandle() noexcept = default;
    explicit OwnedExternalHandle(BorrowedExternalHandle handle) noexcept;
    ~OwnedExternalHandle() noexcept;
    OwnedExternalHandle(const OwnedExternalHandle&) = delete;
    OwnedExternalHandle& operator=(const OwnedExternalHandle&) = delete;
    OwnedExternalHandle(OwnedExternalHandle&& other) noexcept;
    OwnedExternalHandle& operator=(OwnedExternalHandle&& other) noexcept;
    BorrowedExternalHandle Borrow() const noexcept;
    bool IsValid() const noexcept;
    void Reset() noexcept;
    ExternalResult<OwnedExternalHandle> Duplicate() const noexcept;

private:
    BorrowedExternalHandle _handle;
};

struct ExternalDeviceIdentity {
    array<uint8_t, 8> Luid{};
    uint32_t NodeMask{0};
    array<uint8_t, 16> DeviceUuid{};
    friend bool operator==(const ExternalDeviceIdentity&, const ExternalDeviceIdentity&) noexcept = default;
};

struct ExternalVulkanIdentity {
    array<uint8_t, 16> DeviceUuid{};
    array<uint8_t, 16> DriverUuid{};
    friend bool operator==(const ExternalVulkanIdentity&, const ExternalVulkanIdentity&) noexcept = default;
};

struct ExternalVulkanMemoryInfo {
    ExternalVulkanIdentity Device;
    uint32_t MemoryTypeIndex{std::numeric_limits<uint32_t>::max()};
};

struct ExternalResourceDescriptor {
    ExternalMemoryHandleType HandleType{ExternalMemoryHandleType::D3D12Resource};
};

struct ExternalTextureDescriptor {
    ExternalMemoryHandleType HandleType{ExternalMemoryHandleType::D3D12Resource};
    bool AllowFormatReinterpretation{false};
};

struct ExternalFenceDescriptor {
    ExternalFenceHandleType HandleType{ExternalFenceHandleType::D3D12Fence};
    uint64_t InitialValue{0};
};

struct ExternalSupport {
    bool CanCreateExportable{false};
    bool CanImport{false};
    ExternalError Reason{};
};

struct ExternalAllocationInfo {
    uint64_t Size{0};
    uint64_t Offset{0};
    bool Dedicated{true};
};

struct ExternalBufferInfo {
    ExternalMemoryHandleType HandleType{ExternalMemoryHandleType::D3D12Resource};
    ExternalDeviceIdentity Device;
    GpuBackend SourceBackend{GpuBackend::D3D12};
    BufferDescriptor Descriptor;
    uint64_t NativeSize{0};
    uint32_t NativeFlags{0};
    uint32_t NativeUsage{0};
    ExternalAllocationInfo Allocation;
    // Required for OpaqueWin32; absent for D3D12Resource. Preserve the exported allocation parameters.
    std::optional<ExternalVulkanMemoryInfo> VulkanMemory;
};

struct ExternalTextureInfo {
    ExternalMemoryHandleType HandleType{ExternalMemoryHandleType::D3D12Resource};
    ExternalDeviceIdentity Device;
    GpuBackend SourceBackend{GpuBackend::D3D12};
    TextureDescriptor Descriptor;
    uint32_t NativeFormat{0};
    uint32_t NativeFlags{0};
    uint32_t NativeUsage{0};
    uint32_t NativeTiling{0};
    ExternalAllocationInfo Allocation;
    // Required for OpaqueWin32; absent for D3D12Resource. Preserve the exported allocation parameters.
    std::optional<ExternalVulkanMemoryInfo> VulkanMemory;
    bool AllowFormatReinterpretation{false};
};

struct ExternalFenceInfo {
    ExternalFenceHandleType HandleType{ExternalFenceHandleType::D3D12Fence};
    ExternalDeviceIdentity Device;
    // Required for OpaqueWin32; absent for D3D12Fence.
    std::optional<ExternalVulkanIdentity> VulkanIdentity;
};

struct ExternalBufferExport {
    ExternalBufferInfo Info;
    OwnedExternalHandle Handle;
};

struct ExternalTextureExport {
    ExternalTextureInfo Info;
    OwnedExternalHandle Handle;
};

struct ExternalFenceExport {
    ExternalFenceInfo Info;
    OwnedExternalHandle Handle;
};

struct ExternalBufferBarrier {
    Buffer* Target{nullptr};
    BufferRange Range{BufferRange::AllRange()};
};

struct ExternalTextureBarrier {
    Texture* Target{nullptr};
    SubresourceRange Range{SubresourceRange::AllSub()};
};

using ExternalResourceBarrier = std::variant<ExternalBufferBarrier, ExternalTextureBarrier>;

/// Import borrows the handle on both success and failure and never submits or waits.
/// The caller provides a valid handle and matching import metadata.
/// Export requires a live object created by the corresponding CreateExportable call on this device.
/// Imported objects have no export handle. Native handle and import metadata compatibility
/// checks apply even with RHI validation disabled. Export failures return ExternalError.
class ExternalResourceExtension : public DeviceExtension {
public:
    static constexpr std::string_view ExtensionName() noexcept { return "radray.gpu.external_resource"; }

    /// Record a batch at the Common state boundary, outside any encoder. An empty batch succeeds.
    /// The caller supplies any fence wait before acquire, local transitions, and signal after release.
    /// Use a recording command and live resources from this device with valid ranges and planes.
    /// Validation rejects an invalid batch before recording any barrier. No submission or wait is implied.
    virtual bool AcquireOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers) noexcept = 0;
    virtual bool ReleaseOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers) noexcept = 0;

    /// Returns an identity or its unavailability reason; queries never log an error.
    virtual ExternalResult<ExternalDeviceIdentity> GetDeviceIdentity() const noexcept = 0;
    virtual ExternalSupport QueryBufferSupport(const BufferDescriptor& desc, const ExternalResourceDescriptor& external = {}) const noexcept = 0;
    virtual ExternalSupport QueryTextureSupport(const TextureDescriptor& desc, const ExternalTextureDescriptor& external = {}) const noexcept = 0;
    virtual ExternalSupport QueryFenceSupport(ExternalFenceHandleType type) const noexcept = 0;
    virtual ExternalResult<unique_ptr<Buffer>> CreateExportableBuffer(const BufferDescriptor& desc, const ExternalResourceDescriptor& external = {}) noexcept = 0;
    virtual ExternalResult<unique_ptr<Texture>> CreateExportableTexture(const TextureDescriptor& desc, const ExternalTextureDescriptor& external = {}) noexcept = 0;
    virtual ExternalResult<unique_ptr<Fence>> CreateExportableFence(const ExternalFenceDescriptor& desc = {}) noexcept = 0;
    virtual ExternalResult<ExternalBufferExport> ExportBuffer(Buffer* buffer) noexcept = 0;
    virtual ExternalResult<ExternalTextureExport> ExportTexture(Texture* texture) noexcept = 0;
    virtual ExternalResult<ExternalFenceExport> ExportFence(Fence* fence) noexcept = 0;
    virtual ExternalResult<unique_ptr<Buffer>> ImportBuffer(BorrowedExternalHandle handle, const ExternalBufferInfo& info) noexcept = 0;
    virtual ExternalResult<unique_ptr<Texture>> ImportTexture(BorrowedExternalHandle handle, const ExternalTextureInfo& info) noexcept = 0;
    virtual ExternalResult<unique_ptr<Fence>> ImportFence(BorrowedExternalHandle handle, const ExternalFenceInfo& info) noexcept = 0;

protected:
    ~ExternalResourceExtension() noexcept override = default;
};

}  // namespace radray::gpu
