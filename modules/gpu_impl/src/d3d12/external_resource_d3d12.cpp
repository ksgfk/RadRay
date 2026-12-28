#include "external_resource_d3d12.h"
#include "../external_resource.h"
#include <radray/gpu/capabilities.h>

#include <radray/logger.h>
#include <radray/gpu/external_resource.h>
#include <radray/gpu/types.h>
#include <radray/gpu/validation.h>

#include <limits>
#include <span>
#include <utility>
#include <variant>

#include <cstring>
#include <radray/gpu_impl/backend/d3d12_impl.h>

namespace radray::gpu::d3d12 {
namespace {
ExternalError Fail(std::string_view op, ExternalError e, std::string_view parameters = {}) noexcept {
    return radray::gpu::detail::LogExternalError(op, GpuBackend::D3D12, std::move(e), parameters);
}
ExternalError NativeError(HRESULT hr, std::string_view operation) noexcept { return {radray::format("{} failed: {} ({:#x})", operation, GetErrorName(hr), uint32_t(hr)), ExternalNativeApi::D3D12, hr}; }
ExternalResult<OwnedExternalHandle> Share(DeviceD3D12* device, ID3D12DeviceChild* object) noexcept {
    HANDLE handle = nullptr;
    const HRESULT hr = device->Device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(hr)) return NativeError(hr, "ID3D12Device::CreateSharedHandle");
    return OwnedExternalHandle{BorrowedExternalHandle::Win32(handle)};
}
D3D12_RESOURCE_DESC BufferDesc(const BufferDescriptor& desc, uint64_t size) noexcept {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (desc.Usage.HasFlag(BufferUse::UnorderedAccess)) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return d;
}
bool Matches(const D3D12_RESOURCE_DESC& actual, const D3D12_RESOURCE_DESC& expected, bool sampled = true) noexcept {
    return actual.Dimension == expected.Dimension && actual.Width == expected.Width && actual.Height == expected.Height &&
           actual.DepthOrArraySize == expected.DepthOrArraySize && actual.MipLevels == expected.MipLevels && actual.Format == expected.Format &&
           actual.SampleDesc.Count == expected.SampleDesc.Count && actual.SampleDesc.Quality == 0 && actual.Layout == expected.Layout &&
           (actual.Flags & expected.Flags) == expected.Flags && (!sampled || !(actual.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
}
bool SharedDefaultResource(ID3D12Resource* resource) noexcept {
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_HEAP_FLAGS flags{};
    return SUCCEEDED(resource->GetHeapProperties(&heap, &flags)) && heap.Type == D3D12_HEAP_TYPE_DEFAULT &&
           heap.CreationNodeMask == 1 && heap.VisibleNodeMask == 1 && (flags & D3D12_HEAP_FLAG_SHARED) && !(flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER);
}
}  // namespace

ExternalResourceD3D12::ExternalResourceD3D12(DeviceD3D12* device) noexcept : _device(device) {}

// D3D12 has no queue-family transfer. The caller records state transitions to/from COMMON separately.
bool ExternalResourceD3D12::AcquireOwnership(CommandBuffer*, std::span<const ExternalResourceBarrier> barriers) noexcept {
    return barriers.empty() || !_device->IsDeviceLost();
}

bool ExternalResourceD3D12::ReleaseOwnership(CommandBuffer*, std::span<const ExternalResourceBarrier> barriers) noexcept {
    return barriers.empty() || !_device->IsDeviceLost();
}

ExternalResult<ExternalDeviceIdentity> ExternalResourceD3D12::GetDeviceIdentity() const noexcept {
    if (_device->IsDeviceLost()) return ExternalError{"Device lost"};
    ExternalDeviceIdentity result;
    const auto nodes = _device->Device->GetNodeCount();
    if (nodes != 1) return ExternalError{radray::format("External resources require one D3D12 node; device has {} nodes", nodes)};
    const auto luid = _device->Device->GetAdapterLuid();
    std::memcpy(result.Luid.data(), &luid, result.Luid.size());
    result.NodeMask = 1;
    return result;
}
ExternalSupport ExternalResourceD3D12::QueryBufferSupport(const BufferDescriptor& d, const ExternalResourceDescriptor& e) const noexcept {
    if (d.Memory != MemoryType::DeviceLocal || !IsValidBufferDescriptor(d, _device->GetCapability(capabilities::MaxBufferSize))) return {false, false, {"External buffers require valid DeviceLocal usage"}};
    if (e.HandleType != ExternalMemoryHandleType::D3D12Resource) return {false, false, {"D3D12 supports only D3D12_RESOURCE memory handles"}};
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return {false, false, *error};
    return {true, true, {}};
}
ExternalSupport ExternalResourceD3D12::QueryTextureSupport(const TextureDescriptor& d, const ExternalTextureDescriptor& e) const noexcept {
    if (d.Hints.HasFlag(ResourceHint::Memoryless)) return {false, false, {"Memoryless textures cannot be shared"}};
    auto [valid, reason] = ValidateTextureDescriptor(
        d, D3D12_REQ_TEXTURE1D_U_DIMENSION, D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION,
        D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION, D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION);
    if (!valid) return {false, false, {std::move(reason)}};
    if (e.HandleType != ExternalMemoryHandleType::D3D12Resource) return {false, false, {"D3D12 supports only D3D12_RESOURCE memory handles"}};
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return {false, false, *error};
    if (!e.AllowFormatReinterpretation && IsDepthStencilFormat(d.Format) && d.Usage.HasFlag(TextureUse::Resource))
        return {false, false, {"D3D12 sampled depth/stencil textures require AllowFormatReinterpretation"}};
    HRESULT status = S_OK;
    const auto support = _device->QueryTextureSupportWithNativeStatus({d.Dim, d.Format, d.Usage}, status);
    if (FAILED(status)) return {false, false, NativeError(status, "ID3D12Device::CheckFeatureSupport(texture)")};
    if (!support.Supported || !support.SampleCounts.HasFlag(static_cast<SampleCount>(d.SampleCount)))
        return {false, false, {radray::format("D3D12 does not support texture format={} usage={} samples={}", d.Format, d.Usage, d.SampleCount)}};
    if (d.Width > support.MaxWidth || d.Height > support.MaxHeight || d.MipLevels > support.MaxMipLevels ||
        d.DepthOrArraySize > (d.Dim == TextureDimension::Dim3D ? support.MaxDepth : support.MaxArrayLayers))
        return {false, false, {"Texture dimensions, mip count or layer count exceed the D3D12 image limits"}};
    const auto native = MakeTextureResourceDesc(d, e.AllowFormatReinterpretation);
    if (native.Format == DXGI_FORMAT_UNKNOWN) return {false, false, {"D3D12 has no compatible resource format"}};
    return {true, true, {}};
}
ExternalSupport ExternalResourceD3D12::QueryFenceSupport(ExternalFenceHandleType type) const noexcept {
    if (type != ExternalFenceHandleType::D3D12Fence) return {false, false, {"D3D12 supports only D3D12_FENCE synchronization handles"}};
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return {false, false, *error};
    return {true, true, {}};
}

ExternalResult<unique_ptr<Buffer>> ExternalResourceD3D12::CreateExportableBuffer(const BufferDescriptor& desc, const ExternalResourceDescriptor& external) noexcept {
    const auto params = radray::format("handleType={} size={} usage={}", radray::gpu::detail::ExternalHandleName(external.HandleType), desc.Size, desc.Usage);
    const auto support = QueryBufferSupport(desc, external);
    if (!support.CanCreateExportable) return Fail("CreateExportableBuffer", support.Reason, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("CreateExportableBuffer", *error, params);
    uint64_t nativeSize = desc.Size;
    if (desc.Usage.HasFlag(BufferUse::CBuffer)) {
        if (nativeSize > std::numeric_limits<uint64_t>::max() - 255) return Fail("CreateExportableBuffer", {"Aligned buffer size would overflow uint64_t"}, params);
        nativeSize = (nativeSize + 255) & ~uint64_t(255);
    }
    auto d = BufferDesc(desc, nativeSize);
    UINT64 padded = 0;
    _device->Device->GetCopyableFootprints(&d, 0, 1, 0, nullptr, nullptr, nullptr, &padded);
    if (padded == std::numeric_limits<uint64_t>::max()) return Fail("CreateExportableBuffer", {"GetCopyableFootprints rejected the shared buffer descriptor"}, params);
    nativeSize = std::max(nativeSize, padded);
    d.Width = nativeSize;
    const auto allocation = _device->Device->GetResourceAllocationInfo(0, 1, &d);
    if (allocation.SizeInBytes == std::numeric_limits<uint64_t>::max()) return Fail("CreateExportableBuffer", {"GetResourceAllocationInfo rejected the shared resource descriptor"}, params);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> native;
    const auto hr = _device->Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&native));
    if (FAILED(hr)) return Fail("CreateExportableBuffer", NativeError(hr, "ID3D12Device::CreateCommittedResource"), params);
    auto handle = Share(_device, native.Get());
    if (auto* error = std::get_if<ExternalError>(&handle)) return Fail("CreateExportableBuffer", *error, params);
    auto result = make_unique<BufferD3D12>(_device, std::move(native), ComPtr<D3D12MA::Allocation>{});
    result->ReqSize = desc.Size;
    result->Memory = desc.Memory;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints | ResourceHint::Dedicated;
    result->ExternalInfo = ExternalBufferInfo{external.HandleType, std::get<ExternalDeviceIdentity>(identity), GpuBackend::D3D12, result->GetDesc(), nativeSize, uint32_t(d.Flags), 0, {allocation.SizeInBytes, 0, true}, std::nullopt};
    result->ExternalHandle = std::get<OwnedExternalHandle>(std::move(handle));
    return unique_ptr<Buffer>{std::move(result)};
}
ExternalResult<unique_ptr<Texture>> ExternalResourceD3D12::CreateExportableTexture(const TextureDescriptor& desc, const ExternalTextureDescriptor& external) noexcept {
    const auto params = radray::format("handleType={} dim={} {}x{} depthOrLayers={} mips={} samples={} format={} usage={} reinterpret={}", radray::gpu::detail::ExternalHandleName(external.HandleType), desc.Dim, desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels, desc.SampleCount, desc.Format, desc.Usage, external.AllowFormatReinterpretation);
    const auto support = QueryTextureSupport(desc, external);
    if (!support.CanCreateExportable) return Fail("CreateExportableTexture", support.Reason, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("CreateExportableTexture", *error, params);
    const auto d = MakeTextureResourceDesc(desc, external.AllowFormatReinterpretation);
    const auto allocation = _device->Device->GetResourceAllocationInfo(0, 1, &d);
    if (allocation.SizeInBytes == std::numeric_limits<uint64_t>::max()) return Fail("CreateExportableTexture", {"GetResourceAllocationInfo rejected the shared resource descriptor"}, params);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> native;
    const auto hr = _device->Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&native));
    if (FAILED(hr)) return Fail("CreateExportableTexture", NativeError(hr, "ID3D12Device::CreateCommittedResource"), params);
    auto handle = Share(_device, native.Get());
    if (auto* error = std::get_if<ExternalError>(&handle)) return Fail("CreateExportableTexture", *error, params);
    auto result = make_unique<TextureD3D12>(_device, std::move(native), ComPtr<D3D12MA::Allocation>{});
    result->Dimension = desc.Dim;
    result->Format = desc.Format;
    result->Memory = desc.Memory;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints | ResourceHint::Dedicated;
    result->ExternalInfo = ExternalTextureInfo{external.HandleType, std::get<ExternalDeviceIdentity>(identity), GpuBackend::D3D12, result->GetDesc(), uint32_t(d.Format), uint32_t(d.Flags), 0, uint32_t(d.Layout), {allocation.SizeInBytes, 0, true}, std::nullopt};
    result->ExternalInfo->AllowFormatReinterpretation = external.AllowFormatReinterpretation;
    result->ExternalHandle = std::get<OwnedExternalHandle>(std::move(handle));
    return unique_ptr<Texture>{std::move(result)};
}
ExternalResult<unique_ptr<Fence>> ExternalResourceD3D12::CreateExportableFence(const ExternalFenceDescriptor& desc) noexcept {
    const auto params = radray::format("handleType={} initialValue={}", radray::gpu::detail::ExternalHandleName(desc.HandleType), desc.InitialValue);
    const auto support = QueryFenceSupport(desc.HandleType);
    if (!support.CanCreateExportable) return Fail("CreateExportableFence", support.Reason, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("CreateExportableFence", *error, params);
    ComPtr<ID3D12Fence> native;
    const auto hr = _device->Device->CreateFence(desc.InitialValue, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&native));
    if (FAILED(hr)) return Fail("CreateExportableFence", NativeError(hr, "ID3D12Device::CreateFence"), params);
    auto handle = Share(_device, native.Get());
    if (auto* error = std::get_if<ExternalError>(&handle)) return Fail("CreateExportableFence", *error, params);
    auto event = Win32Event::Create(false);
    if (!event) {
        const auto error = GetLastError();
        return Fail("CreateExportableFence", {"CreateEvent failed for the shared fence", ExternalNativeApi::Win32, error}, params);
    }
    auto result = make_unique<FenceD3D12>(_device, std::move(native), std::move(*event));
    result->ExternalInfo = ExternalFenceInfo{desc.HandleType, std::get<ExternalDeviceIdentity>(identity), std::nullopt};
    result->ExternalHandle = std::get<OwnedExternalHandle>(std::move(handle));
    return unique_ptr<Fence>{std::move(result)};
}
ExternalResult<ExternalBufferExport> ExternalResourceD3D12::ExportBuffer(Buffer* b) noexcept {
    return gpu::detail::ExportExternalObject<BufferD3D12, ExternalBufferExport>(*_device, b, "ExportBuffer");
}
ExternalResult<ExternalTextureExport> ExternalResourceD3D12::ExportTexture(Texture* t) noexcept {
    return gpu::detail::ExportExternalObject<TextureD3D12, ExternalTextureExport>(*_device, t, "ExportTexture");
}
ExternalResult<ExternalFenceExport> ExternalResourceD3D12::ExportFence(Fence* f) noexcept {
    return gpu::detail::ExportExternalObject<FenceD3D12, ExternalFenceExport>(*_device, f, "ExportFence");
}

ExternalResult<unique_ptr<Buffer>> ExternalResourceD3D12::ImportBuffer(BorrowedExternalHandle handle, const ExternalBufferInfo& info) noexcept {
    const auto params = radray::format("handleType={} size={} nativeSize={} usage={}", radray::gpu::detail::ExternalHandleName(info.HandleType), info.Descriptor.Size, info.NativeSize, info.Descriptor.Usage);
    const uint64_t maxBufferSize = _device->GetCapability(capabilities::MaxBufferSize);
    if (info.NativeSize < info.Descriptor.Size ||
        (maxBufferSize && info.NativeSize > maxBufferSize))
        return Fail("ImportBuffer", {"Invalid exported native buffer size"}, params);
    if (info.HandleType != ExternalMemoryHandleType::D3D12Resource) return Fail("ImportBuffer", {"D3D12 does not support the requested external handle type"}, params);
    if (handle.Kind != ExternalSystemHandleKind::Win32Handle || !handle.IsValid())
        return Fail("ImportBuffer", {"Invalid Win32 handle", ExternalNativeApi::Win32, ERROR_INVALID_HANDLE}, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("ImportBuffer", *error, params);
    if (info.Device != std::get<ExternalDeviceIdentity>(identity)) return Fail("ImportBuffer", {"Exported device LUID or node mask does not match the importing device"}, params);
    const auto support = QueryBufferSupport(info.Descriptor, {info.HandleType});
    if (!support.CanImport) return Fail("ImportBuffer", support.Reason, params);
    ComPtr<ID3D12Resource> native;
    const auto hr = _device->Device->OpenSharedHandle(reinterpret_cast<HANDLE>(handle.Value), IID_PPV_ARGS(&native));
    if (FAILED(hr)) return Fail("ImportBuffer", NativeError(hr, "ID3D12Device::OpenSharedHandle"), params);
    const auto d = native->GetDesc();
    if (!Matches(d, BufferDesc(info.Descriptor, info.NativeSize)) || !SharedDefaultResource(native.Get())) return Fail("ImportBuffer", {"Exported buffer metadata or native resource parameters do not match"}, params);
    if (info.SourceBackend == GpuBackend::D3D12 && (info.NativeFlags != uint32_t(d.Flags) || info.Allocation.Size != _device->Device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes))
        return Fail("ImportBuffer", {"Exported buffer metadata or native resource parameters do not match"}, params);
    auto result = make_unique<BufferD3D12>(_device, std::move(native), ComPtr<D3D12MA::Allocation>{});
    result->ReqSize = info.Descriptor.Size;
    result->Memory = MemoryType::DeviceLocal;
    result->Usage = info.Descriptor.Usage;
    result->Hints = info.Descriptor.Hints | ResourceHint::Dedicated;
    result->ExternalInfo = info;
    return unique_ptr<Buffer>{std::move(result)};
}
ExternalResult<unique_ptr<Texture>> ExternalResourceD3D12::ImportTexture(BorrowedExternalHandle handle, const ExternalTextureInfo& info) noexcept {
    const auto& desc = info.Descriptor;
    const auto params = radray::format("handleType={} dim={} {}x{} depthOrLayers={} mips={} samples={} format={} usage={} reinterpret={}", radray::gpu::detail::ExternalHandleName(info.HandleType), desc.Dim, desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels, desc.SampleCount, desc.Format, desc.Usage, info.AllowFormatReinterpretation);
    if (info.HandleType != ExternalMemoryHandleType::D3D12Resource) return Fail("ImportTexture", {"D3D12 does not support the requested external handle type"}, params);
    if (handle.Kind != ExternalSystemHandleKind::Win32Handle || !handle.IsValid())
        return Fail("ImportTexture", {"Invalid Win32 handle", ExternalNativeApi::Win32, ERROR_INVALID_HANDLE}, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("ImportTexture", *error, params);
    if (info.Device != std::get<ExternalDeviceIdentity>(identity)) return Fail("ImportTexture", {"Exported device LUID or node mask does not match the importing device"}, params);
    const auto support = QueryTextureSupport(desc, {info.HandleType, info.AllowFormatReinterpretation});
    if (!support.CanImport) return Fail("ImportTexture", support.Reason, params);
    ComPtr<ID3D12Resource> native;
    const auto hr = _device->Device->OpenSharedHandle(reinterpret_cast<HANDLE>(handle.Value), IID_PPV_ARGS(&native));
    if (FAILED(hr)) return Fail("ImportTexture", NativeError(hr, "ID3D12Device::OpenSharedHandle"), params);
    const auto d = native->GetDesc();
    if (!Matches(d, MakeTextureResourceDesc(desc, info.AllowFormatReinterpretation), desc.Usage.HasFlag(TextureUse::Resource)) || !SharedDefaultResource(native.Get())) return Fail("ImportTexture", {"Exported texture metadata or native resource parameters do not match"}, params);
    if (info.SourceBackend == GpuBackend::D3D12 && (info.NativeFormat != uint32_t(d.Format) || info.NativeFlags != uint32_t(d.Flags) || info.NativeTiling != uint32_t(d.Layout) || info.Allocation.Size != _device->Device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes))
        return Fail("ImportTexture", {"Exported texture metadata or native resource parameters do not match"}, params);
    auto result = make_unique<TextureD3D12>(_device, std::move(native), ComPtr<D3D12MA::Allocation>{});
    result->Dimension = desc.Dim;
    result->Format = desc.Format;
    result->Memory = MemoryType::DeviceLocal;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints | ResourceHint::Dedicated;
    result->ExternalInfo = info;
    return unique_ptr<Texture>{std::move(result)};
}
ExternalResult<unique_ptr<Fence>> ExternalResourceD3D12::ImportFence(BorrowedExternalHandle handle, const ExternalFenceInfo& info) noexcept {
    const auto params = radray::format("handleType={} nodeMask={} handle={:#x}", radray::gpu::detail::ExternalHandleName(info.HandleType), info.Device.NodeMask, handle.Value);
    if (info.HandleType != ExternalFenceHandleType::D3D12Fence) return Fail("ImportFence", {"D3D12 does not support the requested external handle type"}, params);
    if (handle.Kind != ExternalSystemHandleKind::Win32Handle || !handle.IsValid())
        return Fail("ImportFence", {"Invalid Win32 handle", ExternalNativeApi::Win32, ERROR_INVALID_HANDLE}, params);
    const auto identity = GetDeviceIdentity();
    if (const auto* error = std::get_if<ExternalError>(&identity)) return Fail("ImportFence", *error, params);
    if (info.Device != std::get<ExternalDeviceIdentity>(identity)) return Fail("ImportFence", {"Exported device LUID or node mask does not match the importing device"}, params);
    ComPtr<ID3D12Fence> native;
    const auto hr = _device->Device->OpenSharedHandle(reinterpret_cast<HANDLE>(handle.Value), IID_PPV_ARGS(&native));
    if (FAILED(hr)) return Fail("ImportFence", NativeError(hr, "ID3D12Device::OpenSharedHandle"), params);
    auto event = Win32Event::Create(false);
    if (!event) {
        const auto error = GetLastError();
        return Fail("ImportFence", {"CreateEvent failed for the shared fence", ExternalNativeApi::Win32, error}, params);
    }
    auto result = make_unique<FenceD3D12>(_device, std::move(native), std::move(*event));
    result->ExternalInfo = info;
    return unique_ptr<Fence>{std::move(result)};
}
}  // namespace radray::gpu::d3d12
