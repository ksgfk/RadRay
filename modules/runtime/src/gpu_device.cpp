#include <radray/runtime/gpu_device.h>

#include <algorithm>
#include <radray/gpu/capabilities.h>
#include <radray/gpu_impl/factory.h>
#include <radray/runtime/rdg.h>

#include <radray/logger.h>
#include <radray/runtime/gpu_env.h>

namespace radray {

RDGDeviceConstraints DeviceContext::GetRDGConstraints() const noexcept {
    return detail::QueryRDGDeviceConstraints(*_device);
}

DeviceContext::DeviceContext(
    shared_ptr<gpu::Device> device,
    gpu::CommandQueue* directQueue) noexcept
    : _device(std::move(device)),
      _directQueue(directQueue),
      _pipelineCache(_device ? _device->CreatePipelineCache().Release() : nullptr) {}

DeviceContext::~DeviceContext() noexcept {
    RADRAY_INFO_LOG("DeviceContext: waiting for Direct queue");
    _directQueue->Wait();
    _pipelineCache.reset();
    _device.reset();
}

bool DeviceContext::SupportsIndirect() const noexcept {
    return _device->GetCapability(gpu::capabilities::IndirectDraw) &&
           _device->GetCapability(gpu::capabilities::IndirectFirstInstance);
}

Nullable<unique_ptr<DeviceContext>> DeviceContext::Create(
    Environment& environment, [[maybe_unused]] const gpu::NativeSurfaceHandle& compatibleSurface) noexcept {
    const auto backend = environment.GetBackend();
    shared_ptr<gpu::Device> device;
    RADRAY_INFO_LOG("DeviceContext: creating {}", backend);

    switch (backend) {
#if defined(RADRAY_ENABLE_D3D12)
        case gpu::GpuBackend::D3D12: {
            auto* factory = &environment.GetFactory();
            auto adapter = factory->SelectHighPerformanceAdapter();
            if (!adapter) {
                RADRAY_ERR_LOG("D3D12: no suitable high-performance adapter");
                return nullptr;
            }
            gpu::D3D12DeviceDescriptor desc{};
            desc.Factory = factory;
            desc.AdapterIndex = adapter;
            desc.QueueCounts = {1, 0, 0};
            RADRAY_INFO_LOG("DeviceContext: creating D3D12 device on adapter {}", *adapter);
            auto createdDevice = gpu::CreateDevice(gpu::DeviceDescriptor{desc}, gpu::GpuValidationOptions{.IsEnabled = environment.IsValidationEnabled()});
            if (!createdDevice) {
                RADRAY_ERR_LOG("D3D12: device creation failed; see preceding RadRay diagnostics");
                return nullptr;
            }
            device = createdDevice.Release();
            break;
        }
#endif
#if defined(RADRAY_ENABLE_VULKAN)
        case gpu::GpuBackend::Vulkan: {
            auto* instance = &environment.GetVulkanInstance();
            auto adapter = instance->SelectHighPerformancePhysicalDevice();
            std::optional<uint32_t> family;
            if (compatibleSurface.IsValid()) {
                adapter.reset();
                auto candidates = instance->GetPhysicalDevices();
                const auto priority = [](const gpu::VulkanPhysicalDeviceInfo& info) {
                    int rank{};
                    switch (info.Type) {
                        case gpu::PhysicalDeviceType::DiscreteGpu: rank = 4; break;
                        case gpu::PhysicalDeviceType::IntegratedGpu: rank = 3; break;
                        case gpu::PhysicalDeviceType::VirtualGpu: rank = 2; break;
                        case gpu::PhysicalDeviceType::Cpu: rank = 1; break;
                        default: break;
                    }
                    return std::pair{rank, info.DeviceLocalMemoryBytes};
                };
                std::ranges::stable_sort(candidates, std::greater<>{}, priority);
                for (const auto& candidate : candidates) {
                    if (candidate.ApiVersionMajor < 1 || (candidate.ApiVersionMajor == 1 && candidate.ApiVersionMinor < 2)) continue;
                    family = gpu::FindVulkanPresentQueueFamily(*instance, candidate.Index, compatibleSurface);
                    if (family) {
                        adapter = candidate.Index;
                        break;
                    }
                }
            }
            if (!adapter) {
                RADRAY_ERR_LOG("Vulkan: no suitable high-performance physical device");
                return nullptr;
            }
            const gpu::VulkanCommandQueueDescriptor queues[]{{gpu::QueueType::Direct, 1, family}};
            gpu::VulkanDeviceDescriptor desc{};
            desc.PhysicalDeviceIndex = adapter;
            desc.Queues = queues;
            RADRAY_INFO_LOG("DeviceContext: creating Vulkan device on adapter {}", *adapter);
            auto createdDevice = gpu::CreateDevice(gpu::DeviceDescriptor{desc}, gpu::GpuValidationOptions{.IsEnabled = environment.IsValidationEnabled()});
            if (!createdDevice) {
                RADRAY_ERR_LOG("Vulkan: device creation failed; see preceding RadRay diagnostics");
                return nullptr;
            }
            device = createdDevice.Release();
            break;
        }
#endif
        default:
            RADRAY_ERR_LOG("Unsupported RHI backend");
            return nullptr;
    }

    auto directQueue = device->GetCommandQueue(gpu::QueueType::Direct, 0);
    if (!directQueue) {
        RADRAY_ERR_LOG("RHI Direct queue is unavailable");
        return nullptr;
    }
    auto runtime = make_unique<DeviceContext>(std::move(device), directQueue.Get());
    if (!runtime) {
        RADRAY_ERR_LOG("Cannot allocate DeviceContext");
        return nullptr;
    }
    RADRAY_INFO_LOG("DeviceContext: ready backend={} GPU={} Direct queues=1 validation={}",
                    runtime->_device->GetBackend(), runtime->_device->GetCapabilities().Detail.GpuName,
                    environment.IsValidationEnabled());
    return runtime;
}

bool DeviceContext::IsValid() const noexcept {
    return _device && _device->IsValid() && _directQueue->IsValid();
}

gpu::Device& DeviceContext::GetDevice() noexcept {
    return *_device;
}

gpu::CommandQueue& DeviceContext::GetQueue() noexcept {
    return *_directQueue;
}

Nullable<gpu::PipelineCache*> DeviceContext::GetPipelineCache() const noexcept {
    return _pipelineCache.get();
}

vector<byte> DeviceContext::GetPipelineCacheData() const noexcept {
    return _pipelineCache ? _pipelineCache->GetData() : vector<byte>{};
}

}  // namespace radray
