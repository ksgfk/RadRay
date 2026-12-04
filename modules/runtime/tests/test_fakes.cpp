#include "test_fakes.h"

namespace radray::test {

FakeMappedBuffer::FakeMappedBuffer(gpu::Device& device, const gpu::BufferDescriptor& desc, std::function<void(gpu::BufferRange)>& onFlush,
                                   std::function<void(gpu::BufferRange)>& onInvalidate, std::function<void(const gpu::BufferDescriptor&)>& onDestroy)
    : FakeBuffer(desc.Size, desc.Usage), Bytes(static_cast<size_t>(desc.Size)), _device(device), _onFlush(onFlush),
      _onInvalidate(onInvalidate), _onDestroy(onDestroy) { Desc = desc; }

FakeMappedBuffer::~FakeMappedBuffer() noexcept {
    if (_onDestroy) _onDestroy(Desc);
}

gpu::BufferMemoryProperties FakeBuffer::GetMemoryProperties() const noexcept {
    return {Desc.Memory == gpu::MemoryType::DeviceLocal || Desc.Memory == gpu::MemoryType::DeviceUpload,
            Desc.Memory != gpu::MemoryType::DeviceLocal, Desc.Memory != gpu::MemoryType::DeviceLocal,
            Desc.Memory == gpu::MemoryType::HostReadBack};
}

Nullable<gpu::DeviceExtension*> FakeDevice::QueryExtension(std::string_view) noexcept { return nullptr; }

gpu::GpuMemoryBudget FakeDevice::QueryMemoryBudget() const noexcept { return Budget; }

}  // namespace radray::test
