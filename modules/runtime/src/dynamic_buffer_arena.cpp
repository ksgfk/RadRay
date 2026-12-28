#include <radray/runtime/dynamic_buffer_arena.h>

#include <radray/gpu/capabilities.h>

namespace radray {

DynamicBufferArena::DynamicBufferArena(gpu::Device& device, uint64_t pageSize) noexcept
    : MappedBufferPages(device, pageSize, gpu::BufferUse::MapWrite | gpu::BufferUse::CopySource | gpu::BufferUse::Vertex | gpu::BufferUse::Index | gpu::BufferUse::CBuffer | gpu::BufferUse::Resource | gpu::BufferUse::Indirect,
                        IdlePagePolicy::KeepOneStandardPagePerMemoryType),
      _maxUniformBufferRange(device.GetCapability(gpu::capabilities::MaxUniformBufferRange)),
      _cbufferOffsetAlignment(device.GetCapability(gpu::capabilities::CBufferOffsetAlignment)) {}

uint64_t DynamicBufferArena::GetMaxUniformBufferRange() const noexcept { return _maxUniformBufferRange; }
uint64_t DynamicBufferArena::GetCBufferOffsetAlignment() const noexcept { return _cbufferOffsetAlignment; }

std::optional<UploadAllocation> DynamicBufferArena::Allocate(uint64_t size, uint64_t alignment, uint64_t reservedSize, gpu::BufferSyncState reads,
                                                             DynamicBufferResidency residency) {
    if (residency == DynamicBufferResidency::PreferDevice) {
        if (auto slice = AllocateInDomain(gpu::MemoryType::DeviceUpload, size, alignment, reservedSize, reads)) return slice;
    }
    return AllocateInDomain(gpu::MemoryType::HostUpload, size, alignment, reservedSize, reads);
}

}  // namespace radray
