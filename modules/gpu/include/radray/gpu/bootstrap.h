#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

#include <radray/types.h>
#include <radray/gpu/types.h>

namespace radray::gpu {

class DXGIFactory;

class DXGIDiagnosticContext {
public:
    virtual ~DXGIDiagnosticContext() noexcept = default;
    DXGIDiagnosticContext(const DXGIDiagnosticContext&) = delete;
    DXGIDiagnosticContext& operator=(const DXGIDiagnosticContext&) = delete;

protected:
    DXGIDiagnosticContext() noexcept = default;
};

struct VulkanInstanceDescriptor {
    std::string_view AppName{};
    uint32_t AppVersion{0};
    std::string_view EngineName{};
    uint32_t EngineVersion{0};
    bool IsEnableDebugLayer{false};
    bool IsEnableGpuBasedValid{false};
    bool IsEnableSynchronizationValidation{false};
    GpuLogCallback LogCallback{nullptr};
    void* LogUserData{nullptr};
};

struct DXGIFactoryDescriptor {
    bool IsEnableDebugLayer{false};
    bool IsEnableGpuBasedValid{false};
    GpuLogCallback LogCallback{nullptr};
    void* LogUserData{nullptr};
    // Required with the debug layer. All concurrently live debug factories in
    // the process must share this context, including factories retained by devices.
    shared_ptr<DXGIDiagnosticContext> DiagnosticContext;
};

struct VulkanPhysicalDeviceInfo {
    uint32_t Index{0};
    string Name{};
    PhysicalDeviceType Type{PhysicalDeviceType::Other};
    uint32_t VendorId{0};
    uint32_t DeviceId{0};
    uint32_t ApiVersionMajor{0};
    uint32_t ApiVersionMinor{0};
    uint32_t ApiVersionPatch{0};
    uint64_t DeviceLocalMemoryBytes{0};
    bool IsUma{false};
};

struct DXGIAdapterInfo {
    uint32_t Index{0};
    string Name{};
    PhysicalDeviceType Type{PhysicalDeviceType::Other};
    uint32_t VendorId{0};
    uint32_t DeviceId{0};
    uint64_t DedicatedVideoMemoryBytes{0};
    uint64_t DedicatedSystemMemoryBytes{0};
    uint64_t SharedSystemMemoryBytes{0};
    bool IsSoftware{false};
    bool IsD3D12Supported{false};
};

struct D3D12DeviceDescriptor {
    DXGIFactory* Factory{nullptr};
    std::optional<uint32_t> AdapterIndex{};
    array<uint32_t, static_cast<size_t>(QueueType::MAX_COUNT)> QueueCounts{1, 0, 0};
};

struct VulkanCommandQueueDescriptor {
    QueueType Type{QueueType::Direct};
    uint32_t Count{0};
    std::optional<uint32_t> QueueFamilyIndex{};
};

class VulkanDeviceDescriptor {
public:
    std::optional<uint32_t> PhysicalDeviceIndex{};
    std::span<const VulkanCommandQueueDescriptor> Queues{};
};

/// The host keeps the Vulkan 1.2+ loader, instance and device alive through
/// ShutdownVulkanEnv and serializes all access to shared queues with RadRay.
struct VulkanBorrowedInstanceDescriptor {
    void* Instance{};
    void* GetInstanceProcAddr{};
    std::span<const std::string_view> EnabledExtensions{};
    bool ValidationEnabled{};
    GpuLogCallback LogCallback{};
    void* LogUserData{};
};

struct VulkanBorrowedQueueDescriptor {
    QueueType Type{};
    void* Queue{};
    uint32_t FamilyIndex{}, QueueIndex{};
};

/// Only attest features actually enabled at vkCreateDevice. Unlisted optional
/// features stay disabled even when the physical device advertises them.
struct VulkanBorrowedDeviceFeatures {
    bool TimelineSemaphore{}, PresentId{}, PresentId2{};
    bool MultiDrawIndirect{}, DrawIndirectFirstInstance{}, SamplerAnisotropy{}, FillModeNonSolid{};
    bool ShaderDrawParameters{}, HostQueryReset{}, Synchronization2{}, VertexAttributeInstanceRateDivisor{}, MultiDraw{};
};

struct VulkanBorrowedDeviceDescriptor {
    void* PhysicalDevice{};
    void* Device{};
    std::span<const VulkanBorrowedQueueDescriptor> Queues{};
    std::span<const std::string_view> EnabledExtensions{};
    VulkanBorrowedDeviceFeatures Features{};
};

using DeviceDescriptor = std::variant<D3D12DeviceDescriptor, VulkanDeviceDescriptor, VulkanBorrowedDeviceDescriptor>;

class InstanceVulkan : public GpuObject {
public:
    ~InstanceVulkan() noexcept override;

    virtual vector<VulkanPhysicalDeviceInfo> GetPhysicalDevices() const noexcept = 0;

    virtual std::optional<uint32_t> SelectHighPerformancePhysicalDevice() const noexcept = 0;
    virtual bool IsValidationEnabled() const noexcept = 0;
};

class DXGIFactory : public GpuObject {
public:
    ~DXGIFactory() noexcept override;

    virtual vector<DXGIAdapterInfo> GetAdapters() const noexcept = 0;

    virtual std::optional<uint32_t> SelectHighPerformanceAdapter() const noexcept = 0;
    virtual bool IsValidationEnabled() const noexcept = 0;
};

}  // namespace radray::gpu
