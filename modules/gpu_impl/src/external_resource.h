#pragma once

#include <optional>
#include <string_view>
#include <utility>
#include <variant>

#include <radray/gpu/external_resource.h>
#include <radray/gpu/types.h>
#include <radray/types.h>

namespace radray::gpu::detail {
std::optional<SubresourceRange> NormalizeExternalTextureRange(
    const TextureDescriptor& desc, SubresourceRange range, bool independentDepthStencilTransitions) noexcept;
std::string_view ExternalHandleName(ExternalMemoryHandleType type) noexcept;
std::string_view ExternalHandleName(ExternalFenceHandleType type) noexcept;
ExternalError LogExternalError(std::string_view operation, GpuBackend backend, ExternalError error, std::string_view parameters) noexcept;

string DescribeExternalExport(const ExternalBufferInfo& info);
string DescribeExternalExport(const ExternalTextureInfo& info);
string DescribeExternalExport(const ExternalFenceInfo& info);

template <class Native, class Output, class Input>
ExternalResult<Output> ExportExternalObject(Device& device, Input* input, std::string_view operation) noexcept {
    if (device.IsDeviceLost()) return LogExternalError(operation, device.GetBackend(), {"Device lost"}, {});
    const auto* object = static_cast<Native*>(input);
    // Imported objects also have ExternalInfo but do not own an exportable handle.
    if (!object->ExternalInfo || !object->ExternalHandle.IsValid())
        return LogExternalError(operation, device.GetBackend(), {"Object was not created for export"}, {});
    auto result = object->ExternalHandle.Duplicate();
    if (auto* handle = std::get_if<OwnedExternalHandle>(&result))
        return Output{*object->ExternalInfo, std::move(*handle)};
    auto* error = std::get_if<ExternalError>(&result);
    return LogExternalError(operation, device.GetBackend(), error ? std::move(*error) : ExternalError{"Failed to duplicate export handle"},
                            DescribeExternalExport(*object->ExternalInfo));
}
}  // namespace radray::gpu::detail
