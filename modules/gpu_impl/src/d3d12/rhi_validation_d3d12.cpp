#include "rhi_validation_d3d12.h"

#include <algorithm>
#include <cstddef>
#include <string_view>

#include <radray/gpu/types.h>
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <radray/gpu_impl/backend/d3d12_helper.h>
#include <radray/gpu_impl/backend/d3d12_impl.h>
#include <radray/types.h>
#include <directx/d3d12.h>
#include <dxgiformat.h>

namespace radray::gpu::d3d12 {

bool SupportsBarrier(const CmdListD3D12& command, const BarrierBufferDescriptor& barrier) noexcept {
    for (const auto state : {barrier.Before, barrier.After}) {
        if (!AreResourceStatesSupportedD3D12(LegacyBufferStateD3D12(state, command.Type), command.Type)) return false;
    }
    return true;
}

bool SupportsBarrier(const CmdListD3D12& command, const BarrierTextureDescriptor& barrier) noexcept {
    const auto range = ResolveSubresourceRange(barrier.Target->GetDesc(), barrier.Range);
    for (const auto aspect : {TextureAspect::Color, TextureAspect::Depth, TextureAspect::Stencil}) {
        if (!range.Aspects.HasFlag(aspect)) continue;
        for (const auto state : {barrier.Before, barrier.After}) {
            if (!AreResourceStatesSupportedD3D12(LegacyTextureStateD3D12(state, aspect, command.Type), command.Type)) return false;
        }
    }
    return true;
}

bool FitsVertexInputLimits(const VertexInputState& input) noexcept {
    return input.Attributes.size() <= D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT &&
           std::ranges::all_of(input.Buffers, [](const auto& buffer) { return buffer.ArrayStride <= D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES; });
}

namespace {
bool QueryFormatSupport(const DeviceD3D12& device, D3D12_FEATURE_DATA_FORMAT_SUPPORT& support) noexcept {
    return device.Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)) >= 0;
}
}  // namespace

std::string_view TextureViewError(const DeviceD3D12& device, const TextureViewDescriptor& desc) noexcept {
    const auto* texture = static_cast<const TextureD3D12*>(desc.Target);
    const auto& range = desc.Range;
    const auto format = MapTextureViewFormat(desc, range.Aspects);
    const auto resourceFormat = texture->RawDesc.Format;
    const auto family = FormatToTypeless(MapType(desc.Format));
    const bool swapchainSrgb = texture->Hints.HasFlag(ResourceHint::External) && desc.Usage == TextureViewUsage::RenderTarget &&
                               ((resourceFormat == DXGI_FORMAT_R8G8B8A8_UNORM && format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ||
                                (resourceFormat == DXGI_FORMAT_B8G8R8A8_UNORM && format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB));
    if (resourceFormat != format && resourceFormat != family && !swapchainSrgb)
        return "D3D12 view format does not belong to the resource's typed/typeless format family";
    if (desc.Usage != TextureViewUsage::Resource &&
        (range.MipLevelCount != 1 || desc.Dim == TextureDimension::Cube || desc.Dim == TextureDimension::CubeArray))
        return "D3D12 attachment and UAV views require one mip and a non-cube view dimension";
    const auto flags = texture->RawDesc.Flags;
    D3D12_FORMAT_SUPPORT1 required{};
    switch (desc.Usage) {
        case TextureViewUsage::Resource:
            if (flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
                return "D3D12 resource denies shader resource views";
            break;
        case TextureViewUsage::RenderTarget:
            if (!(flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || IsDepthStencilFormat(desc.Format))
                return "D3D12 RTV requires a color format and ALLOW_RENDER_TARGET";
            required = D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
            break;
        case TextureViewUsage::DepthRead:
        case TextureViewUsage::DepthReadStencilWrite:
        case TextureViewUsage::DepthWriteStencilRead:
        case TextureViewUsage::DepthWrite:
            if (!(flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || !IsDepthStencilFormat(desc.Format) || desc.Dim == TextureDimension::Dim3D)
                return "D3D12 DSV requires a depth/stencil format, dimension and resource flag";
            required = D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL;
            break;
        case TextureViewUsage::UnorderedAccess:
            if (!(flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || range.Aspects != TextureAspect::Color)
                return "D3D12 UAV requires a color aspect and ALLOW_UNORDERED_ACCESS";
            required = D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
            break;
        case TextureViewUsage::PixelLocal:
        case TextureViewUsage::UNKNOWN: return "D3D12 view usage is invalid";
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format, {}, {}};
    if (!QueryFormatSupport(device, support))
        return "D3D12 view format support query failed";
    if ((support.Support1 & required) != required)
        return "D3D12 view format does not support the requested usage";
    if (desc.Usage == TextureViewUsage::Resource &&
        ((support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) == 0 ||
         (texture->RawDesc.SampleDesc.Count > 1 && !(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD))))
        return "D3D12 SRV format does not support shader access for the resource's sample count";
    if (desc.Usage == TextureViewUsage::UnorderedAccess &&
        (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) || !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)))
        return "D3D12 UAV format does not support typed load/store";
    return {};
}

bool SupportsTexelBuffer(const DeviceD3D12& device, TextureFormat format, BindingKind kind) noexcept {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    support.Format = MapType(format);
    const auto required = D3D12_FORMAT_SUPPORT1_BUFFER | (kind == BindingKind::RWTypedBuffer ? D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW : D3D12_FORMAT_SUPPORT1_SHADER_LOAD);
    return QueryFormatSupport(device, support) &&
           (support.Support1 & required) == required;
}

bool CompatibleGroups(const BindingGroupLayoutD3D12& destination, const BindingGroupLayoutD3D12& source) noexcept {
    if (destination.Tables.size() != source.Tables.size() || destination.Entries.size() != source.Entries.size() ||
        destination.HasVariableCount != source.HasVariableCount || destination.VariableMaxCount != source.VariableMaxCount) return false;
    // A table can be rebound to a different register space. Its heap, packing and logical slot mapping must agree.
    for (size_t i = 0; i < destination.Tables.size(); ++i) {
        const auto& a = destination.Tables[i];
        const auto& b = source.Tables[i];
        if (a.HeapType != b.HeapType || a.DescriptorCount != b.DescriptorCount || a.Visibility != b.Visibility ||
            a.HasVariableCount != b.HasVariableCount || a.VariableMaxCount != b.VariableMaxCount) return false;
    }
    for (size_t i = 0; i < destination.Entries.size(); ++i) {
        const auto& a = destination.Entries[i];
        const auto& b = source.Entries[i];
        if (a.Binding != b.Binding || a.LogicalKind != b.LogicalKind || a.Count != b.Count || a.Flags != b.Flags ||
            a.Placement != b.Placement || a.RootIndex != b.RootIndex || a.TableIndex != b.TableIndex || a.TableOffset != b.TableOffset ||
            destination.Bindings[i].ImmutableSampler != source.Bindings[i].ImmutableSampler) return false;
    }
    return true;
}

bool ValidRootMappings(const PipelineLayoutDescriptor& layout) {
    struct Range {
        BindingRegisterClass Type;
        uint32_t Space;
        uint32_t Start;
        uint64_t End;
        D3D12_SHADER_VISIBILITY Visibility;
    };
    vector<Range> ranges;
    const auto insert = [&](BindingRegisterClass type, uint32_t space, uint32_t start, uint32_t count, bool unbounded, ShaderStages stages) {
        const auto visibility = MapShaderStages(stages);
        const auto end = unbounded ? std::numeric_limits<uint64_t>::max() : uint64_t{start} + count;
        for (const auto& range : ranges) {
            if (range.Type == type && range.Space == space && start < range.End && range.Start < end &&
                (range.Visibility == visibility || range.Visibility == D3D12_SHADER_VISIBILITY_ALL || visibility == D3D12_SHADER_VISIBILITY_ALL))
                return false;
        }
        ranges.push_back({type, space, start, end, visibility});
        return true;
    };
    for (const auto& push : layout.PushConstants) {
        if (!insert(BindingRegisterClass::CBV, push.D3D12->Space, push.D3D12->Register, 1, false, push.Stages)) return false;
    }
    for (const auto& group : layout.Groups) {
        for (const auto& binding : group.Layout->GetDesc().Bindings) {
            const auto& native = *binding.D3D12;
            if (!insert(native.RegisterType, native.Space, native.Register, binding.Count, binding.Flags.HasFlag(BindingFlag::VariableCount), binding.Stages)) return false;
        }
    }
    return true;
}

}  // namespace radray::gpu::d3d12
