#include "external_resource.h"

#include <optional>
#include <radray/gpu/external_resource.h>
#include <radray/types.h>
#include <radray/gpu/types.h>
#include <radray/logger.h>

namespace radray::gpu::detail {
std::optional<SubresourceRange> NormalizeExternalTextureRange(
    const TextureDescriptor& desc, SubresourceRange range, const DeviceFeatures& features) noexcept {
    const auto normalized = NormalizeSubresourceRange(desc, range);
    if (!normalized) return std::nullopt;
    const auto aspects = GetTextureFormatAspects(desc.Format);
    if (aspects.HasFlag(TextureAspect::Stencil) && normalized->Aspects != aspects &&
        !features.IndependentDepthStencilTransitions) return std::nullopt;
    return normalized;
}

std::string_view ExternalHandleName(ExternalMemoryHandleType type) noexcept {
    switch (type) {
        case ExternalMemoryHandleType::D3D12Resource: return "D3D12_RESOURCE";
        case ExternalMemoryHandleType::OpaqueFd: return "OPAQUE_FD";
        case ExternalMemoryHandleType::OpaqueWin32: return "OPAQUE_WIN32";
        default: return "unknown";
    }
}
std::string_view ExternalHandleName(ExternalFenceHandleType type) noexcept {
    switch (type) {
        case ExternalFenceHandleType::D3D12Fence: return "D3D12_FENCE";
        case ExternalFenceHandleType::OpaqueFd: return "OPAQUE_FD";
        case ExternalFenceHandleType::OpaqueWin32: return "OPAQUE_WIN32";
        default: return "unknown";
    }
}

string DescribeExternalExport(const ExternalBufferInfo& info) {
    return radray::format("size={} usage={} handleType={}", info.Descriptor.Size, info.Descriptor.Usage, ExternalHandleName(info.HandleType));
}

string DescribeExternalExport(const ExternalTextureInfo& info) {
    const auto& d = info.Descriptor;
    return radray::format("dim={} {}x{} depthOrLayers={} mips={} samples={} format={} usage={} reinterpret={} handleType={}",
                          d.Dim, d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, d.SampleCount, d.Format, d.Usage,
                          info.AllowFormatReinterpretation, ExternalHandleName(info.HandleType));
}

string DescribeExternalExport(const ExternalFenceInfo& info) {
    return radray::format("handleType={}", ExternalHandleName(info.HandleType));
}

ExternalError LogExternalError(std::string_view operation, GpuBackend backend, ExternalError error, std::string_view parameters) noexcept {
    RADRAY_ERR_LOG("External resource {}: backend={} parameters={} error={} nativeApi={} nativeCode={}",
                   operation, backend, parameters, error.Message, static_cast<uint32_t>(error.NativeApi), error.NativeCode);
    return error;
}
}  // namespace radray::gpu::detail
