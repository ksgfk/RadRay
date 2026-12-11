#include <radray/gpu/validation.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>

#include <radray/gpu/types.h>
#include <radray/inline_vector.h>
#include <radray/types.h>
#include <radray/logger.h>

namespace radray::gpu {

bool ValidBarrierScope(PipelineStages stages, AccessFlags access, PipelineStages queueStages) noexcept {
    using A = AccessFlag;
    using P = PipelineStage;
    if (stages & ~(queueStages | P::Host)) return false;
    if (!stages) return !access;
    AccessFlags allowed = A::MemoryRead | A::MemoryWrite;
    if (stages.HasFlag(P::AllCommands)) stages |= queueStages;
    if (stages.HasFlag(P::AllGraphics)) stages |= P::DrawIndirect | P::VertexInput | P::VertexShader | P::PixelShader | P::DepthStencil | P::ColorAttachment;
    if (stages.HasFlag(P::VertexInput)) allowed |= A::VertexRead | A::IndexRead;
    if (stages.HasFlag(P::DrawIndirect)) allowed |= A::IndirectRead;
    if (stages & (P::VertexShader | P::PixelShader | P::ComputeShader)) allowed |= A::ConstantRead | A::ShaderRead | A::StorageRead | A::ShaderWrite;
    if (stages.HasFlag(P::PixelShader)) allowed |= A::PixelLocalRead;
    if (stages.HasFlag(P::DepthStencil)) allowed |= A::DepthStencilRead | A::DepthStencilWrite;
    if (stages.HasFlag(P::ColorAttachment)) allowed |= A::ColorRead | A::ColorWrite;
    if (stages.HasFlag(P::Copy)) allowed |= A::CopyRead | A::CopyWrite;
    if (stages.HasFlag(P::Host)) allowed |= A::HostRead | A::HostWrite;
    return !(access & ~allowed);
}

bool BufferAccessMatchesUsage(AccessFlags access, BufferUses usage) noexcept {
    using enum AccessFlag;
    using U = BufferUse;
    if (access & (StorageRead | ShaderWrite)) return !(access & ~(StorageRead | ShaderWrite)) && usage.HasFlag(U::UnorderedAccess);
    if (access & (MemoryRead | MemoryWrite)) return !(access & ~(MemoryRead | MemoryWrite));
    if (access.HasFlag(CopyWrite)) return access == CopyWrite && usage.HasFlag(U::CopyDestination);
    if (access.HasFlag(HostWrite)) return access == HostWrite && usage.HasFlag(U::MapWrite);
    if (access.HasFlag(HostRead)) return access == HostRead && usage.HasFlag(U::MapRead);
    if (access & ~(CopyRead | VertexRead | IndexRead | ConstantRead | IndirectRead | ShaderRead)) return false;
    return (!access.HasFlag(CopyRead) || usage.HasFlag(U::CopySource)) &&
           (!access.HasFlag(VertexRead) || usage.HasFlag(U::Vertex)) &&
           (!access.HasFlag(IndexRead) || usage.HasFlag(U::Index)) &&
           (!access.HasFlag(ConstantRead) || usage.HasFlag(U::CBuffer)) &&
           (!access.HasFlag(IndirectRead) || usage.HasFlag(U::Indirect)) &&
           (!access.HasFlag(ShaderRead) || usage.HasFlag(U::Resource));
}

bool TextureSyncMatchesUsage(TextureSyncState state, TextureUses usage, bool source) noexcept {
    using enum TextureLayout;
    using A = AccessFlag;
    using U = TextureUse;
    const auto access = state.Access;
    AccessFlags allowed{};
    TextureUses required{};
    switch (state.Layout) {
        case Undefined: return !access;
        case Common: allowed = A::MemoryRead | A::MemoryWrite; break;
        case Present: break;
        case CopySource:
        case ResolveSource:
            required = U::CopySource;
            allowed = A::CopyRead;
            break;
        case CopyDest:
        case ResolveDest:
            required = U::CopyDestination;
            allowed = A::CopyWrite;
            break;
        case AttachmentResolveDest:
            if (!(usage & (U::RenderTarget | U::DepthStencilWrite))) return false;
            allowed = A::ColorWrite | A::DepthStencilWrite;
            break;
        case RenderTarget:
            required = U::RenderTarget;
            allowed = A::ColorRead | A::ColorWrite;
            break;
        case UnorderedAccess:
            required = U::UnorderedAccess;
            allowed = A::StorageRead | A::ShaderWrite;
            break;
        case ShaderRead:
            required = U::Resource;
            allowed = A::ShaderRead;
            break;
        case PixelLocalRead:
            required = U::PixelLocal;
            allowed = A::PixelLocalRead;
            break;
        case DepthStencilWrite:
            required = U::DepthStencilWrite;
            allowed = A::DepthStencilRead | A::DepthStencilWrite;
            break;
        case DepthReadStencilWrite:
        case DepthWriteStencilRead:
            required |= U::DepthStencilWrite;
            allowed |= A::DepthStencilWrite;
            [[fallthrough]];
        case DepthStencilRead:
            required |= U::DepthStencilRead;
            allowed |= A::DepthStencilRead | A::ShaderRead | A::PixelLocalRead;
            break;
        default: return false;
    }
    if ((required & ~usage) || (access.HasFlag(A::ShaderRead) && !usage.HasFlag(U::Resource)) ||
        (access.HasFlag(A::PixelLocalRead) && !usage.HasFlag(U::PixelLocal))) return false;
    if (access & (A::MemoryRead | A::MemoryWrite)) return !(access & ~(A::MemoryRead | A::MemoryWrite));
    if (!(access & ~allowed)) return true;
    // The source scope of a native pass describes its attachment accesses,
    // independently of the final layout transition performed by the pass.
    if (!source) return false;
    // Input-only attachments also perform implicit loads and stores.
    const bool input = access.HasFlag(A::PixelLocalRead);
    if (access & (A::ColorRead | A::ColorWrite))
        return (input || usage.HasFlag(U::RenderTarget)) && !(access & ~(A::ColorRead | A::ColorWrite | A::PixelLocalRead));
    if (!input && !(usage & (U::DepthStencilRead | U::DepthStencilWrite))) return false;
    return !(access & ~(A::DepthStencilRead | A::DepthStencilWrite | A::PixelLocalRead));
}

std::optional<AttachmentSignature> ValidateRenderScope(const RenderPassBeginDescriptor& desc, Device& device) noexcept {
    if ((desc.Colors.empty() && !desc.DepthStencil) || !desc.Width || !desc.Height || !desc.Layers ||
        desc.Colors.size() > device.GetCapabilities().Limits.MaxColorAttachments) return std::nullopt;
    const auto area = desc.RenderArea.value_or(Rect{0, 0, desc.Width, desc.Height});
    if (area.X < 0 || area.Y < 0 || !area.Width || !area.Height || uint64_t(area.X) + area.Width > desc.Width || uint64_t(area.Y) + area.Height > desc.Height) return std::nullopt;
    const auto validLoad = [](LoadAction value) { return value == LoadAction::DontCare || value == LoadAction::Load || value == LoadAction::Clear; };
    const auto validStore = [](StoreAction value) { return value == StoreAction::Store || value == StoreAction::Discard; };
    AttachmentSignature signature;
    uint32_t samples = 0;
    // Keep one snapshot per attachment, including all eight colors, depth/stencil and resolves.
    InlineVector<TextureViewDescriptor, 18> attachments;
    const auto append = [&](const TextureViewDescriptor& view) {
        for (const auto& old : attachments) {
            if (old.Target == view.Target && old.Range.BaseMipLevel == view.Range.BaseMipLevel &&
                old.Range.BaseArrayLayer < view.Range.BaseArrayLayer + view.Range.ArrayLayerCount &&
                view.Range.BaseArrayLayer < old.Range.BaseArrayLayer + old.Range.ArrayLayerCount) return false;
        }
        attachments.push_back(view);
        return true;
    };
    const auto validate = [&](TextureView* view, bool depth) {
        if (!view || !view->IsValid()) return false;
        const auto v = view->GetDesc();
        if (!v.Target || !v.Target->IsValid() || IsDepthStencilFormat(v.Format) != depth || v.Format == TextureFormat::UNKNOWN) return false;
        if (depth ? !IsDepthStencilViewUsage(v.Usage) : v.Usage != TextureViewUsage::RenderTarget) return false;
        const auto t = v.Target->GetDesc();
        if (v.Range.BaseMipLevel >= 32 || v.Range.BaseMipLevel >= t.MipLevels) return false;
        const auto layers = t.Dim == TextureDimension::Dim3D ? std::max(1u, t.DepthOrArraySize >> v.Range.BaseMipLevel) : v.Range.ArrayLayerCount;
        if (v.Range.MipLevelCount != 1 || layers < desc.Layers ||
            v.Range.BaseArrayLayer >= t.DepthOrArraySize || v.Range.ArrayLayerCount > t.DepthOrArraySize - v.Range.BaseArrayLayer ||
            std::max(1u, t.Width >> v.Range.BaseMipLevel) < desc.Width || std::max(1u, t.Height >> v.Range.BaseMipLevel) < desc.Height || !t.SampleCount) return false;
        if ((t.SampleCount & (t.SampleCount - 1)) || t.SampleCount > 64 || (samples && samples != t.SampleCount)) return false;
        samples = t.SampleCount;
        return append(v);
    };
    for (const auto& color : desc.Colors) {
        if (!validLoad(color.Load) || !validStore(color.Store) || !validate(color.View, false)) return std::nullopt;
        signature.Colors.push_back(attachments.back().Format);
    }
    if (desc.DepthStencil) {
        const auto& d = *desc.DepthStencil;
        if (!validLoad(d.DepthLoad) || !validStore(d.DepthStore) || !validate(d.View, true)) return std::nullopt;
        const auto& view = attachments.back();
        const auto format = view.Format;
        const bool stencil = format == TextureFormat::D24_UNORM_S8_UINT || format == TextureFormat::D32_FLOAT_S8_UINT;
        if (stencil && (!validLoad(d.StencilLoad) || !validStore(d.StencilStore))) return std::nullopt;
        if ((IsDepthReadOnly(view.Usage) && (d.DepthLoad != LoadAction::Load || d.DepthStore != StoreAction::Store)) ||
            (stencil && IsStencilReadOnly(view.Usage) && (d.StencilLoad != LoadAction::Load || d.StencilStore != StoreAction::Store))) return std::nullopt;
        signature.DepthStencil = format;
    }
    const auto validateResolve = [&](const TextureViewDescriptor& src, TextureView* target, ResolveMode depthMode, ResolveMode stencilMode) {
        if (!target || !target->IsValid()) return false;
        const auto dst = target->GetDesc();
        if (!dst.Target || !dst.Target->IsValid() || dst.Format != src.Format) return false;
        const auto st = src.Target->GetDesc(), dt = dst.Target->GetDesc();
        const bool depth = IsDepthStencilFormat(src.Format);
        if (dst.Usage != (depth ? TextureViewUsage::DepthWrite : TextureViewUsage::RenderTarget) ||
            st.SampleCount <= 1 || dt.SampleCount != 1 || dst.Range.MipLevelCount != 1 || dst.Range.BaseMipLevel >= dt.MipLevels || dst.Range.BaseMipLevel >= 32 ||
            dst.Range.ArrayLayerCount != src.Range.ArrayLayerCount || dst.Range.BaseArrayLayer >= dt.DepthOrArraySize || dst.Range.ArrayLayerCount > dt.DepthOrArraySize - dst.Range.BaseArrayLayer ||
            std::max(1u, st.Width >> src.Range.BaseMipLevel) != std::max(1u, dt.Width >> dst.Range.BaseMipLevel) ||
            std::max(1u, st.Height >> src.Range.BaseMipLevel) != std::max(1u, dt.Height >> dst.Range.BaseMipLevel) ||
            ResolveSubresourceRange(dt, dst.Range).Aspects != GetTextureFormatAspects(dst.Format)) return false;
        const auto support = device.QueryAttachmentResolveSupport(src.Format, st.SampleCount);
        if (!depth) {
            if (!support.ColorAverage) return false;
        } else {
            const auto validMode = [](ResolveMode mode, ResolveModes modes) {
                const auto bits = uint32_t(mode);
                return mode == ResolveMode::None || (!(bits & (bits - 1)) && modes.HasFlag(mode));
            };
            if (!validMode(depthMode, support.DepthModes) || !validMode(stencilMode, support.StencilModes) ||
                (depthMode == ResolveMode::None && stencilMode == ResolveMode::None)) return false;
            if (GetTextureFormatAspects(src.Format).HasFlag(TextureAspect::Stencil) && depthMode != stencilMode) {
                if ((depthMode == ResolveMode::None || stencilMode == ResolveMode::None) ? !support.IndependentResolveNone : !support.IndependentResolve) return false;
            }
        }
        return append(dst);
    };
    for (size_t i = 0; i < desc.Colors.size(); ++i) {
        const auto target = desc.Colors[i].ResolveTarget;
        if (target && !validateResolve(attachments[i], target.Get(), ResolveMode::None, ResolveMode::None)) return std::nullopt;
    }
    if (desc.DepthStencil && desc.DepthStencil->Resolve) {
        const auto& resolve = *desc.DepthStencil->Resolve;
        if (!validateResolve(attachments[desc.Colors.size()], resolve.Target, resolve.DepthMode, resolve.StencilMode)) return std::nullopt;
    }
    signature.Samples = samples;
    return signature;
}

bool ValidateVertexInputState(const VertexInputState& state) noexcept {
    for (size_t index = 0; index < state.Buffers.size(); ++index) {
        const VertexBufferLayout& buffer = state.Buffers[index];
        if (buffer.ArrayStride == 0) {
            return false;
        }
        for (size_t previous = 0; previous < index; ++previous) {
            if (state.Buffers[previous].Binding == buffer.Binding) {
                return false;
            }
        }
    }

    for (size_t index = 0; index < state.Attributes.size(); ++index) {
        const VertexAttribute& attribute = state.Attributes[index];
        if (attribute.Semantic.empty()) {
            return false;
        }
        const uint32_t formatSize = GetVertexFormatSizeInBytes(attribute.Format);
        if (formatSize == 0) {
            return false;
        }
        const auto buffer = std::find_if(
            state.Buffers.begin(),
            state.Buffers.end(),
            [&](const VertexBufferLayout& value) noexcept {
                return value.Binding == attribute.BufferBinding;
            });
        if (buffer == state.Buffers.end() ||
            attribute.Offset > buffer->ArrayStride ||
            formatSize > buffer->ArrayStride - attribute.Offset) {
            return false;
        }
        for (size_t previous = 0; previous < index; ++previous) {
            const VertexAttribute& old = state.Attributes[previous];
            if (old.Location == attribute.Location ||
                (old.Semantic == attribute.Semantic && old.SemanticIndex == attribute.SemanticIndex)) {
                return false;
            }
        }
    }
    return true;
}

namespace {
std::pair<bool, std::string_view> ValidateTextureRegion(const TextureDescriptor& texture, const TextureRegion2D& target, TextureUse usage) {
    const auto block = GetTextureFormatBlockInfo(texture.Format);
    if (texture.Dim == TextureDimension::UNKNOWN || texture.SampleCount != 1 || block.BytesPerBlock == 0 ||
        IsDepthStencilFormat(texture.Format) ||
        !texture.Usage.HasFlag(usage))
        return {false, "Texture transfer requires a color texture, single sample and copy usages"};
    if (target.MipLevel >= texture.MipLevels || target.MipLevel >= 32 || !target.Width || !target.Height || !target.Depth)
        return {false, "Texture transfer subresource or extent is invalid"};
    const auto width = std::max(1u, texture.Width >> target.MipLevel);
    const auto height = std::max(1u, texture.Height >> target.MipLevel);
    const bool volume = texture.Dim == TextureDimension::Dim3D;
    const auto depth = volume ? std::max(1u, texture.DepthOrArraySize >> target.MipLevel) : 1u;
    if (target.ArrayLayer >= (volume ? 1u : texture.DepthOrArraySize) || target.Z > depth || target.Depth > depth - target.Z)
        return {false, "Texture transfer exceeds the texture layers or slices"};
    if (target.X > width || target.Width > width - target.X || target.Y > height || target.Height > height - target.Y)
        return {false, "Texture transfer exceeds the texture mip"};
    if (target.X % block.BlockWidth || target.Y % block.BlockHeight ||
        (target.Width % block.BlockWidth && target.Width != width - target.X) ||
        (target.Height % block.BlockHeight && target.Height != height - target.Y))
        return {false, "Partial format blocks are only valid at the mip edge"};
    return {true, {}};
}

std::pair<bool, std::string_view> ValidateTransferLayout(
    const TextureDescriptor& texture, const TextureRegion2D& target, uint64_t capacity,
    uint64_t offset, uint32_t rowPitch, uint32_t rowsPerImage, const DeviceLimits& limits) {
    const auto block = GetTextureFormatBlockInfo(texture.Format);
    const uint64_t rowBytes = uint64_t{block.Columns(target.Width)} * block.BytesPerBlock;
    if (offset % std::max(uint64_t{1}, limits.TextureDataPlacementAlignment) != 0 ||
        offset % block.BytesPerBlock != 0 || rowPitch < rowBytes || rowPitch % block.BytesPerBlock != 0 ||
        rowPitch % std::max(1u, limits.TextureDataPitchAlignment) != 0)
        return {false, "Texture transfer buffer offset or row pitch is not aligned"};
    const uint32_t rows = block.Rows(target.Height);
    const uint32_t imageRows = rowsPerImage ? rowsPerImage : rows;
    if (imageRows < rows || imageRows > std::numeric_limits<uint32_t>::max() / block.BlockHeight ||
        rowPitch / block.BytesPerBlock > std::numeric_limits<uint32_t>::max() / block.BlockWidth)
        return {false, "Texture transfer strides cannot represent this copy extent"};
    const uint64_t lastRow = uint64_t{target.Depth - 1} * imageRows + rows - 1;
    if (offset > capacity || rowBytes > capacity - offset ||
        lastRow > (capacity - offset - rowBytes) / rowPitch)
        return {false, "Texture transfer exceeds the buffer"};
    return {true, {}};
}
}  // namespace

std::pair<bool, std::string_view> ValidateTextureUploadRegion(const TextureDescriptor& destination, const TextureRegion2D& target) {
    return ValidateTextureRegion(destination, target, TextureUse::CopyDestination);
}

std::pair<bool, std::string_view> ValidateBufferTextureCopyRegion(
    const BufferDescriptor& source, const TextureDescriptor& destination,
    const BufferTextureCopyRegion& r, const DeviceLimits& limits) {
    if (!source.Usage.HasFlag(BufferUse::CopySource)) return {false, "Region upload requires a copy source buffer"};
    auto status = ValidateTextureUploadRegion(destination, r.Destination);
    if (!status.first) return status;
    return ValidateTransferLayout(destination, r.Destination, source.Size, r.SourceOffset, r.RowPitch, r.RowsPerImage, limits);
}

std::pair<bool, std::string_view> ValidateTextureReadbackRegion(const TextureDescriptor& source, const TextureRegion2D& region) {
    return ValidateTextureRegion(source, region, TextureUse::CopySource);
}

std::pair<bool, std::string_view> ValidateTextureReadbackRegion(
    const TextureDescriptor& source, const BufferDescriptor& destination,
    const TextureBufferCopyRegion& r, const DeviceLimits& limits) {
    if (!destination.Usage.HasFlag(BufferUse::CopyDestination)) return {false, "Region readback requires a copy destination buffer"};
    auto status = ValidateTextureReadbackRegion(source, r.Source);
    if (!status.first) return status;
    return ValidateTransferLayout(source, r.Source, destination.Size, r.DestinationOffset, r.RowPitch, r.RowsPerImage, limits);
}

bool IsValidTextureSupportQuery(const TextureSupportQuery& query) noexcept {
    return query.Usage && AreTexturePropertiesCompatible(query);
}

bool AreTexturePropertiesCompatible(const TextureSupportQuery& query) noexcept {
    if (!EnumContains(query.Dimension) || query.Dimension == TextureDimension::UNKNOWN ||
        !EnumContains(query.Format) || query.Format == TextureFormat::UNKNOWN ||
        (query.Usage.value() & ~((static_cast<uint32_t>(TextureUse::PixelLocal) << 1) - 1)) != 0) {
        return false;
    }
    const bool depthUsage = bool(query.Usage & (TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite));
    const bool depthFormat = IsDepthStencilFormat(query.Format);
    if (depthUsage && !depthFormat) return false;
    if (IsBlockCompressedFormat(query.Format) && (query.Usage.HasFlag(TextureUse::PixelLocal) || depthUsage || (query.Usage & (TextureUse::RenderTarget | TextureUse::UnorderedAccess)))) return false;
    if (depthFormat && (query.Usage & (TextureUse::RenderTarget | TextureUse::UnorderedAccess))) return false;
    if (depthUsage && query.Dimension == TextureDimension::Dim3D) return false;
    return true;
}

bool BufferRangeFits(uint64_t bufferSize, BufferRange range) noexcept {
    return range.Offset < bufferSize && range.Size != 0 &&
           (range.Size == BufferRange::All() || range.Size <= bufferSize - range.Offset);
}

bool IsValidBufferDescriptor(const BufferDescriptor& desc, const DeviceLimits& limits) noexcept {
    return desc.Size && (!limits.MaxBufferSize || desc.Size <= limits.MaxBufferSize) && IsBufferMemoryUsageValid(desc);
}

bool IsBufferMemoryUsageValid(const BufferDescriptor& desc) noexcept {
    constexpr auto reads = BufferUse::CopySource | BufferUse::Index | BufferUse::Vertex | BufferUse::CBuffer | BufferUse::Resource | BufferUse::Indirect;
    if (!desc.Usage || (desc.Hints & ~ResourceHints{ResourceHint::Dedicated})) return false;
    switch (desc.Memory) {
        case MemoryType::DeviceLocal:
            return !(desc.Usage & ~(reads | BufferUse::Common | BufferUse::CopyDestination | BufferUse::UnorderedAccess));
        case MemoryType::DeviceUpload:
        case MemoryType::HostUpload:
            return desc.Usage.HasFlag(BufferUse::MapWrite) && !(desc.Usage & ~(reads | BufferUse::MapWrite));
        case MemoryType::HostReadBack:
            return desc.Usage.HasFlag(BufferUse::MapRead) && !(desc.Usage & ~(BufferUse::MapRead | BufferUse::CopyDestination));
    }
    return false;
}

namespace {
std::pair<bool, string> ValidateTextureShape(const TextureDescriptor& desc, const DeviceLimits& limits) {
    if (desc.Memory != MemoryType::DeviceLocal || !ValidTextureHints(desc) || (desc.Hints & ~(ResourceHint::Dedicated | ResourceHint::Memoryless))) {
        return {false, "Incompatible texture memory, usage or allocation hint"};
    }
    if (desc.Width == 0 || desc.Height == 0 || desc.DepthOrArraySize == 0 || desc.MipLevels == 0) {
        return {false, "Width, Height, DepthOrArraySize and MipLevels must be nonzero"};
    }
    if (!EnumContains(static_cast<SampleCount>(desc.SampleCount))) {
        return {false, "SampleCount must be 1, 2, 4, 8 or 16"};
    }
    const bool is1D = desc.Dim == TextureDimension::Dim1D || desc.Dim == TextureDimension::Dim1DArray;
    const bool is3D = desc.Dim == TextureDimension::Dim3D;
    const bool isCube = desc.Dim == TextureDimension::Cube || desc.Dim == TextureDimension::CubeArray;
    if ((is1D && desc.Height != 1) ||
        ((desc.Dim == TextureDimension::Dim1D || desc.Dim == TextureDimension::Dim2D) && desc.DepthOrArraySize != 1) ||
        (isCube && (desc.Width != desc.Height || desc.DepthOrArraySize % 6 != 0)) ||
        (desc.Dim == TextureDimension::Cube && desc.DepthOrArraySize != 6)) {
        return {false, "Extent or array layer count is incompatible with Dimension"};
    }
    if (desc.SampleCount > 1 &&
        (desc.MipLevels != 1 || (desc.Dim != TextureDimension::Dim2D && desc.Dim != TextureDimension::Dim2DArray) ||
         desc.Usage.HasFlag(TextureUse::UnorderedAccess))) {
        return {false, "MSAA requires 2D/2DArray, MipLevels=1 and no UnorderedAccess usage"};
    }
    const uint32_t dimensionLimit = is1D ? limits.MaxTexture1DDimension : is3D ? limits.MaxTexture3DDimension
                                                                               : limits.MaxTexture2DDimension;
    if (desc.Width > dimensionLimit || desc.Height > dimensionLimit ||
        desc.DepthOrArraySize > (is3D ? limits.MaxTexture3DDimension : limits.MaxTextureArrayLayers)) {
        return {false, "Extent or array layer count exceeds DeviceLimits"};
    }
    const uint32_t maxDimension = std::max({desc.Width, desc.Height, is3D ? desc.DepthOrArraySize : 1u});
    if (desc.MipLevels > static_cast<uint32_t>(std::bit_width(maxDimension))) {
        return {false, "MipLevels exceeds the complete mip chain for this extent"};
    }
    return {true, {}};
}
}  // namespace

std::pair<bool, string> ValidateTextureAllocation(
    const TextureDescriptor& desc, const GpuDeviceCapabilities& capabilities, const TextureSupport& support) {
    auto result = ValidateTextureShape(desc, capabilities.Limits);
    if (!result.first) return result;
    return ValidateTextureSupportLimits(desc, support);
}

std::pair<bool, string> ValidateTextureDescriptor(const TextureDescriptor& desc, const DeviceLimits& limits) {
    if (!IsValidTextureSupportQuery({desc.Dim, desc.Format, desc.Usage})) {
        return {false, "Dimension, Format or Usage is invalid or incompatible"};
    }
    return ValidateTextureShape(desc, limits);
}

std::pair<bool, string> ValidateTextureDescriptor(
    const TextureDescriptor& desc, const GpuDeviceCapabilities& capabilities, const TextureSupport& support) {
    auto result = ValidateTextureDescriptor(desc, capabilities.Limits);
    if (!result.first) return result;
    return ValidateTextureSupportLimits(desc, support);
}

std::pair<bool, string> ValidateTextureSupportLimits(const TextureDescriptor& desc, const TextureSupport& support) {
    const bool is3D = desc.Dim == TextureDimension::Dim3D;
    if (!support.Supported || !support.SampleCounts.HasFlag(static_cast<SampleCount>(desc.SampleCount))) {
        return {false, "Dimension/Format/Usage/SampleCount is not supported by the device"};
    }
    if (desc.Width > support.MaxWidth || desc.Height > support.MaxHeight ||
        (is3D ? desc.DepthOrArraySize > support.MaxDepth : desc.DepthOrArraySize > support.MaxArrayLayers) ||
        desc.MipLevels > support.MaxMipLevels || desc.MipLevels > std::numeric_limits<uint32_t>::digits) {
        return {false, "Extent, layers or mip count exceeds the format/usage support limits"};
    }
    uint64_t bytes = 0;
    const auto block = GetTextureFormatBlockInfo(desc.Format);
    for (uint32_t mip = 0; mip < desc.MipLevels; ++mip) {
        uint64_t mipBytes = block.BytesPerBlock;
        const uint32_t factors[]{block.Columns(std::max(1u, desc.Width >> mip)), block.Rows(std::max(1u, desc.Height >> mip)),
                                 is3D ? std::max(1u, desc.DepthOrArraySize >> mip) : desc.DepthOrArraySize, desc.SampleCount};
        for (const auto factor : factors) {
            if (!factor || mipBytes > std::numeric_limits<uint64_t>::max() / factor) return {false, "Texture size overflows uint64_t"};
            mipBytes *= factor;
        }
        if (mipBytes > support.MaxResourceSize || bytes > support.MaxResourceSize - mipBytes) {
            return {false, "Texture size exceeds format/usage MaxResourceSize"};
        }
        bytes += mipBytes;
    }
    return {true, {}};
}

std::pair<bool, string> ValidateTextureDescriptor(const TextureDescriptor& desc, const Device& device) {
    auto result = ValidateTextureDescriptor(desc, device.GetCapabilities().Limits);
    if (!result.first) return result;
    return ValidateTextureSupportLimits(desc, device.QueryTextureSupport({desc.Dim, desc.Format, desc.Usage}));
}

}  // namespace radray::gpu
