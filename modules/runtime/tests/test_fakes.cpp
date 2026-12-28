#include "test_fakes.h"

#include <string_view>

#include <radray/gpu/external_resource.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/intrusive_ptr.h>
#include <radray/nullable.h>
#include <radray/types.h>

namespace radray::test {

FakeMappedBuffer::FakeMappedBuffer(gpu::Device& device, const gpu::BufferDescriptor& desc, std::function<void(gpu::BufferRange)>& onFlush,
                                   std::function<void(gpu::BufferRange)>& onInvalidate, std::function<void(const gpu::BufferDescriptor&)>& onDestroy)
    : FakeBuffer(desc.Size, desc.Usage), Bytes(static_cast<size_t>(desc.Size)), _device(device), _onFlush(onFlush),
      _onInvalidate(onInvalidate), _onDestroy(onDestroy) { Desc = desc; }

FakeMappedBuffer::~FakeMappedBuffer() noexcept {
    if (_onDestroy) _onDestroy(Desc);
}

uint64_t FakeBuffer::GetBindingIdentity() const noexcept { return 0; }
uint64_t FakeTextureView::GetBindingIdentity() const noexcept { return 0; }

gpu::BufferMemoryProperties FakeBuffer::GetMemoryProperties() const noexcept {
    return {Desc.Memory == gpu::MemoryType::DeviceLocal || Desc.Memory == gpu::MemoryType::DeviceUpload,
            Desc.Memory != gpu::MemoryType::DeviceLocal, Desc.Memory != gpu::MemoryType::DeviceLocal,
            Desc.Memory == gpu::MemoryType::HostReadBack};
}

FakeTiledPassExtension::FakeTiledPassExtension(gpu::Device& owner) noexcept : _owner(owner) {}

Nullable<shared_ptr<const gpu::TiledPassLayout>> FakeTiledPassExtension::CreateTiledPassLayout(
    const gpu::TiledPassLayoutDesc& desc, std::string_view name) {
    return CreateLoweredLayout(_owner, desc, name);
}

gpu::ExternalResult<gpu::ExternalDeviceIdentity> FakeExternalResourceExtensionBase::GetDeviceIdentity() const noexcept { return gpu::ExternalError{}; }
gpu::ExternalSupport FakeExternalResourceExtensionBase::QueryBufferSupport(const gpu::BufferDescriptor&, const gpu::ExternalResourceDescriptor&) const noexcept { return {}; }
gpu::ExternalSupport FakeExternalResourceExtensionBase::QueryTextureSupport(const gpu::TextureDescriptor&, const gpu::ExternalTextureDescriptor&) const noexcept { return {}; }
gpu::ExternalSupport FakeExternalResourceExtensionBase::QueryFenceSupport(gpu::ExternalFenceHandleType) const noexcept { return {}; }
gpu::ExternalResult<unique_ptr<gpu::Buffer>> FakeExternalResourceExtensionBase::CreateExportableBuffer(const gpu::BufferDescriptor&, const gpu::ExternalResourceDescriptor&) noexcept { return gpu::ExternalError{}; }
gpu::ExternalResult<unique_ptr<gpu::Texture>> FakeExternalResourceExtensionBase::CreateExportableTexture(const gpu::TextureDescriptor&, const gpu::ExternalTextureDescriptor&) noexcept { return gpu::ExternalError{}; }
gpu::ExternalResult<unique_ptr<gpu::Fence>> FakeExternalResourceExtensionBase::CreateExportableFence(const gpu::ExternalFenceDescriptor&) noexcept { return gpu::ExternalError{}; }
gpu::ExternalResult<gpu::ExternalBufferExport> FakeExternalResourceExtensionBase::ExportBuffer(gpu::Buffer*) noexcept { return gpu::ExternalError{}; }
gpu::ExternalResult<gpu::ExternalTextureExport> FakeExternalResourceExtensionBase::ExportTexture(gpu::Texture*) noexcept { return gpu::ExternalError{}; }
gpu::ExternalResult<gpu::ExternalFenceExport> FakeExternalResourceExtensionBase::ExportFence(gpu::Fence*) noexcept { return gpu::ExternalError{}; }
gpu::ExternalResult<unique_ptr<gpu::Buffer>> FakeExternalResourceExtensionBase::ImportBuffer(gpu::BorrowedExternalHandle, const gpu::ExternalBufferInfo&) noexcept { return gpu::ExternalError{}; }
gpu::ExternalResult<unique_ptr<gpu::Texture>> FakeExternalResourceExtensionBase::ImportTexture(gpu::BorrowedExternalHandle, const gpu::ExternalTextureInfo&) noexcept { return gpu::ExternalError{}; }
gpu::ExternalResult<unique_ptr<gpu::Fence>> FakeExternalResourceExtensionBase::ImportFence(gpu::BorrowedExternalHandle, const gpu::ExternalFenceInfo&) noexcept { return gpu::ExternalError{}; }

void FakeVulkanExtensionBase::Reservation::Retain() noexcept { ++References; }
void FakeVulkanExtensionBase::Reservation::Release() noexcept { --References; }

Nullable<IntrusivePtr<gpu::RenderPassReservation>> FakeVulkanExtensionBase::PrepareRenderPass(const gpu::RenderPassBeginDescriptor&) noexcept {
    return IntrusivePtr<gpu::RenderPassReservation>{&_reservation};
}

Nullable<unique_ptr<gpu::GraphicsCommandEncoder>> FakeVulkanExtensionBase::BeginRenderPass(
    gpu::CommandBuffer* command, const gpu::RenderPassBeginDescriptor& desc, gpu::RenderPassReservation& reservation) noexcept {
    if (!command || &reservation != &_reservation || !_reservation.References) return nullptr;
    return command->BeginRenderPass(desc);
}

FakeDevice::FakeDevice() noexcept { CapabilitiesTable.Set(gpu::capabilities::MaxColorAttachments, 8); }

Nullable<gpu::DeviceExtension*> FakeDevice::QueryExtension(std::string_view name) noexcept {
    return !Lost && name == gpu::TiledPassExtension::ExtensionName() ? &Tiled : nullptr;
}

gpu::GpuMemoryBudget FakeDevice::QueryMemoryBudget() const noexcept { return Budget; }

}  // namespace radray::test
