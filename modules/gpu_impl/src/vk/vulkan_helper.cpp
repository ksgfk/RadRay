#include <radray/gpu_impl/backend/vulkan_helper.h>

#include <limits>

#include <radray/platform.h>
#include <radray/utility.h>

#ifdef RADRAY_COMPILER_CLANG
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#endif
#define VOLK_IMPLEMENTATION
#include <volk.h>
#if defined(RADRAY_COMPILER_CLANG)
#pragma clang diagnostic pop
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wunused-variable"
#elif defined(RADRAY_COMPILER_MSVC)
#pragma warning(push)
#pragma warning(disable : 4100)
#pragma warning(disable : 4189)
#pragma warning(disable : 4127)
#pragma warning(disable : 4324)
#endif
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>
#if defined(RADRAY_COMPILER_CLANG)
#pragma clang diagnostic pop
#elif defined(RADRAY_COMPILER_MSVC)
#pragma warning(pop)
#endif

#include <cstring>

namespace radray::gpu::vulkan {

VkImageCreateInfo MakeTextureImageCreateInfo(const TextureDescriptor& desc, bool allowFormatReinterpretation) noexcept {
    VkImageCreateInfo result{};
    result.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    result.flags = allowFormatReinterpretation ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    if (desc.Dim == TextureDimension::Cube || desc.Dim == TextureDimension::CubeArray) result.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    result.imageType = MapType(desc.Dim);
    result.format = MapType(desc.Format);
    const bool is3D = desc.Dim == TextureDimension::Dim3D;
    result.extent = {desc.Width, desc.Height, is3D ? desc.DepthOrArraySize : 1u};
    result.arrayLayers = is3D ? 1u : desc.DepthOrArraySize;
    result.mipLevels = desc.MipLevels;
    result.samples = MapSampleCount(desc.SampleCount);
    result.tiling = VK_IMAGE_TILING_OPTIMAL;
    if (desc.Usage.HasFlag(TextureUse::CopySource)) result.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (desc.Usage.HasFlag(TextureUse::CopyDestination)) result.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (desc.Usage.HasFlag(TextureUse::Resource)) result.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (desc.Usage.HasFlag(TextureUse::UnorderedAccess)) result.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (desc.Usage.HasFlag(TextureUse::RenderTarget)) result.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (desc.Usage & (TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite)) result.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    result.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    result.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return result;
}

VkImageSubresourceRange MakeExternalTextureRange(const TextureDescriptor& desc) noexcept {
    return {GetTextureFormatAspects(desc.Format).value(), 0, desc.MipLevels, 0,
            desc.Dim == TextureDimension::Dim3D ? 1u : desc.DepthOrArraySize};
}

DeviceFeaturesVulkan::DeviceFeaturesVulkan() noexcept {
    Vulkan11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    Vulkan12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
}

bool DeviceFeaturesVulkan::SupportsNarrowQuadrilateralLines(bool strictLines) const noexcept {
    return strictLines || RectangularLines;
}

FeatureChainVulkan::FeatureChainVulkan(const DeviceFeaturesVulkan& features, bool queryLineRasterization) noexcept
    : Vulkan11(features.Vulkan11), Vulkan12(features.Vulkan12) {
    Core.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    Core.features = features.Core;
    Core.pNext = &Vulkan11;
    Vulkan11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    Vulkan11.pNext = &Vulkan12;
    Vulkan12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    Vulkan12.pNext = (queryLineRasterization || features.RectangularLines) ? &LineRasterization : nullptr;
    LineRasterization.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT;
    LineRasterization.rectangularLines = features.RectangularLines;
}

DeviceFeaturesVulkan FeatureChainVulkan::Snapshot() const noexcept {
    DeviceFeaturesVulkan result;
    result.Core = Core.features;
    result.Vulkan11 = Vulkan11;
    result.Vulkan12 = Vulkan12;
    result.Vulkan11.pNext = nullptr;
    result.Vulkan12.pNext = nullptr;
    result.RectangularLines = LineRasterization.rectangularLines;
    return result;
}

void FeatureChainVulkan::ApplyTo(VkDeviceCreateInfo& createInfo) const noexcept {
    createInfo.pNext = &Core;
    createInfo.pEnabledFeatures = nullptr;
}

FeatureRequestsVulkan GetRhiFeatureRequestsVulkan() noexcept {
    using Requirement = FeatureRequirementVulkan;
    return {
        .FullDrawIndexUint32 = Requirement::Optional,
        .ImageCubeArray = Requirement::Optional,
        .TextureCompressionBC = Requirement::Optional,
        .DepthClamp = Requirement::Optional,
        .DepthBiasClamp = Requirement::Optional,
        .FillModeNonSolid = Requirement::Optional,
        .IndependentBlend = Requirement::Optional,
        .DualSrcBlend = Requirement::Optional,
        .SampleRateShading = Requirement::Optional,
        .MultiDrawIndirect = Requirement::Optional,
        .DrawIndirectFirstInstance = Requirement::Optional,
        .SamplerAnisotropy = Requirement::Optional,
        .VertexPipelineStoresAndAtomics = Requirement::Optional,
        .FragmentStoresAndAtomics = Requirement::Optional,
        .ShaderStorageImageWriteWithoutFormat = Requirement::Optional,
        .TimelineSemaphore = Requirement::Required,
        .SamplerMirrorClampToEdge = Requirement::Optional,
        .SamplerFilterMinmax = Requirement::Optional,
        .Multiview = Requirement::Optional,
        .ImagelessFramebuffer = Requirement::Optional,
        .SeparateDepthStencilLayouts = Requirement::Optional,
        .RectangularLines = Requirement::Optional};
}

FeatureSelectionVulkan SelectDeviceFeaturesVulkan(const DeviceFeaturesVulkan& supported, const FeatureRequestsVulkan& requested) {
    FeatureSelectionVulkan result;
    auto select = [&](std::string_view name, FeatureRequirementVulkan requirement, VkBool32 support, VkBool32& enabled) {
        if (requirement == FeatureRequirementVulkan::Disabled) return;
        if (support) {
            enabled = VK_TRUE;
            result.EnabledNames.emplace_back(name);
        } else if (requirement == FeatureRequirementVulkan::Required) {
            result.MissingRequired.emplace_back(name);
        }
    };
    auto& core = result.Enabled.Core;
    auto& vulkan12 = result.Enabled.Vulkan12;
    select("fullDrawIndexUint32", requested.FullDrawIndexUint32, supported.Core.fullDrawIndexUint32, core.fullDrawIndexUint32);
    select("imageCubeArray", requested.ImageCubeArray, supported.Core.imageCubeArray, core.imageCubeArray);
    select("textureCompressionBC", requested.TextureCompressionBC, supported.Core.textureCompressionBC, core.textureCompressionBC);
    select("depthClamp", requested.DepthClamp, supported.Core.depthClamp, core.depthClamp);
    select("depthBiasClamp", requested.DepthBiasClamp, supported.Core.depthBiasClamp, core.depthBiasClamp);
    select("fillModeNonSolid", requested.FillModeNonSolid, supported.Core.fillModeNonSolid, core.fillModeNonSolid);
    select("independentBlend", requested.IndependentBlend, supported.Core.independentBlend, core.independentBlend);
    select("sampleRateShading", requested.SampleRateShading, supported.Core.sampleRateShading, core.sampleRateShading);
    select("dualSrcBlend", requested.DualSrcBlend, supported.Core.dualSrcBlend, core.dualSrcBlend);
    select("multiDrawIndirect", requested.MultiDrawIndirect, supported.Core.multiDrawIndirect, core.multiDrawIndirect);
    select("drawIndirectFirstInstance", requested.DrawIndirectFirstInstance, supported.Core.drawIndirectFirstInstance, core.drawIndirectFirstInstance);
    select("samplerAnisotropy", requested.SamplerAnisotropy, supported.Core.samplerAnisotropy, core.samplerAnisotropy);
    select("vertexPipelineStoresAndAtomics", requested.VertexPipelineStoresAndAtomics, supported.Core.vertexPipelineStoresAndAtomics, core.vertexPipelineStoresAndAtomics);
    select("fragmentStoresAndAtomics", requested.FragmentStoresAndAtomics, supported.Core.fragmentStoresAndAtomics, core.fragmentStoresAndAtomics);
    select("shaderStorageImageWriteWithoutFormat", requested.ShaderStorageImageWriteWithoutFormat, supported.Core.shaderStorageImageWriteWithoutFormat, core.shaderStorageImageWriteWithoutFormat);
    select("timelineSemaphore", requested.TimelineSemaphore, supported.Vulkan12.timelineSemaphore, vulkan12.timelineSemaphore);
    select("samplerMirrorClampToEdge", requested.SamplerMirrorClampToEdge, supported.Vulkan12.samplerMirrorClampToEdge, vulkan12.samplerMirrorClampToEdge);
    select("samplerFilterMinmax", requested.SamplerFilterMinmax, supported.Vulkan12.samplerFilterMinmax, vulkan12.samplerFilterMinmax);
    select("multiview", requested.Multiview, supported.Vulkan11.multiview, result.Enabled.Vulkan11.multiview);
    select("imagelessFramebuffer", requested.ImagelessFramebuffer, supported.Vulkan12.imagelessFramebuffer, vulkan12.imagelessFramebuffer);
    select("separateDepthStencilLayouts", requested.SeparateDepthStencilLayouts, supported.Vulkan12.separateDepthStencilLayouts, vulkan12.separateDepthStencilLayouts);
    select("rectangularLines", requested.RectangularLines, supported.RectangularLines, result.Enabled.RectangularLines);
    return result;
}

std::string_view GetMissingDeviceFunctionVulkan(const VolkDeviceTable& functions) noexcept {
    if (!functions.vkWaitSemaphores) return "vkWaitSemaphores";
    if (!functions.vkGetSemaphoreCounterValue) return "vkGetSemaphoreCounterValue";
    if (!functions.vkGetDescriptorSetLayoutSupport) return "vkGetDescriptorSetLayoutSupport";
    if (!functions.vkGetBufferMemoryRequirements2) return "vkGetBufferMemoryRequirements2";
    if (!functions.vkGetImageMemoryRequirements2) return "vkGetImageMemoryRequirements2";
    if (!functions.vkBindBufferMemory2) return "vkBindBufferMemory2";
    if (!functions.vkBindImageMemory2) return "vkBindImageMemory2";
    if (!functions.vkCreateRenderPass2) return "vkCreateRenderPass2";
    if (!functions.vkCmdBeginRenderPass2) return "vkCmdBeginRenderPass2";
    if (!functions.vkCmdNextSubpass2) return "vkCmdNextSubpass2";
    if (!functions.vkCmdEndRenderPass2) return "vkCmdEndRenderPass2";
    return {};
}

uint32_t ResolveSwapChainImageCount(uint32_t requested, const VkSurfaceCapabilitiesKHR& capabilities) noexcept {
    auto count = std::max(requested, capabilities.minImageCount);
    if (capabilities.maxImageCount != 0) count = std::min(count, capabilities.maxImageCount);
    return count;
}

std::optional<VkExtent2D> ResolveSwapChainExtent(VkExtent2D requested, const VkSurfaceCapabilitiesKHR& capabilities) noexcept {
    const auto min = capabilities.minImageExtent;
    const auto max = capabilities.maxImageExtent;
    if (!max.width || !max.height || min.width > max.width || min.height > max.height) return std::nullopt;
    const auto extent = capabilities.currentExtent.width == std::numeric_limits<uint32_t>::max()
                            ? VkExtent2D{std::clamp(requested.width, min.width, max.width), std::clamp(requested.height, min.height, max.height)}
                            : capabilities.currentExtent;
    if (!extent.width || !extent.height) return std::nullopt;
    return extent;
}

std::optional<std::string_view> GetUnsupportedGraphicsStateVulkan(const GraphicsPipelineStateDescriptor& desc, const DeviceFeaturesVulkan& features, bool conservativeRasterization, bool strictLines) noexcept {
    if (desc.Primitive.LineRasterization != LineRasterizationMode::Default) {
        if (desc.Primitive.LineRasterization != LineRasterizationMode::RectangularNarrow) return "invalid line rasterization mode";
        if (!features.SupportsNarrowQuadrilateralLines(strictLines)) return "narrow quadrilateral line rasterization is unsupported";
    }
    if (desc.Primitive.UnclippedDepth && !features.Core.depthClamp) return "depth clamp is unsupported";
    if (desc.Primitive.Poly != PolygonMode::Fill && !features.Core.fillModeNonSolid) return "non-solid polygon mode is unsupported";
    if (desc.Primitive.Conservative && !conservativeRasterization) return "conservative rasterization is unsupported";
    if (desc.DepthStencil) {
        const auto& bias = desc.DepthStencil->DepthBias;
        if ((bias.Constant != 0 || bias.SlopScale != 0) && bias.Clamp != 0 && !features.Core.depthBiasClamp) return "depth bias clamp is unsupported";
    }
    const auto dualSource = [](BlendFactor factor) {
        return factor == BlendFactor::Src1 || factor == BlendFactor::OneMinusSrc1 || factor == BlendFactor::Src1Alpha || factor == BlendFactor::OneMinusSrc1Alpha;
    };
    for (const auto& target : desc.ColorTargets) {
        if (target.WriteMask.value() & ~uint32_t(ColorWrite::All)) return "invalid color write mask";
        if (!features.Core.independentBlend) {
            const auto& first = desc.ColorTargets.front();
            if (target.Blend != first.Blend || target.WriteMask != first.WriteMask) return "independent blend is unsupported";
        }
        if (target.Blend && !features.Core.dualSrcBlend) {
            const auto& blend = *target.Blend;
            if (dualSource(blend.Color.Src) || dualSource(blend.Color.Dst) || dualSource(blend.Alpha.Src) || dualSource(blend.Alpha.Dst)) return "dual-source blend is unsupported";
        }
    }
    return std::nullopt;
}

uint32_t GetTextureCopyBytesPerPixelVulkan(TextureFormat format, TextureAspects aspects) noexcept {
    const auto block = GetTextureCopyBlockInfoVulkan(format, aspects);
    return block.BlockWidth == 1 ? block.BytesPerBlock : 0;
}

bool IsBufferImageTransferSupported(const TextureDescriptor& texture, const TextureRegion2D& image, uint64_t bufferOffset,
                                    VkQueueFlags flags, VkExtent3D granularity) noexcept {
    if (!(flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) && bufferOffset % 4) return false;
    const auto block = GetTextureFormatBlockInfo(texture.Format);
    const auto fits = [](uint32_t offset, uint32_t extent, uint32_t full, uint64_t step) {
        return step ? offset % step == 0 && (extent % step == 0 || uint64_t{offset} + extent == full)
                    : offset == 0 && extent == full;
    };
    const auto mip = image.MipLevel;
    return mip < 32 &&
        fits(image.X, image.Width, std::max(1u, texture.Width >> mip), uint64_t{granularity.width} * block.BlockWidth) &&
        fits(image.Y, image.Height, std::max(1u, texture.Height >> mip), uint64_t{granularity.height} * block.BlockHeight) &&
        fits(image.Z, image.Depth, texture.Dim == TextureDimension::Dim3D ? std::max(1u, texture.DepthOrArraySize >> mip) : 1u, granularity.depth);
}

TextureFormatBlockInfo GetTextureCopyBlockInfoVulkan(TextureFormat format, TextureAspects aspects) noexcept {
    const auto available = GetTextureFormatAspects(format);
    if (!aspects) aspects = available;
    if (!std::has_single_bit(aspects.value()) || (aspects.value() & ~available.value())) return {1, 1, 0};
    if (aspects == TextureAspect::Stencil) return {1, 1, 1};
    if (aspects == TextureAspect::Depth) return {1, 1, format == TextureFormat::D16_UNORM ? 2u : 4u};
    return GetTextureFormatBlockInfo(format);
}

VkPipelineStageFlags ResolveShaderPipelineStagesVulkan(VkPipelineStageFlags stages, ShaderStages shaders, VkQueueFlags queueFlags) noexcept {
    constexpr VkPipelineStageFlags mask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (!(stages & mask)) return stages;
    VkPipelineStageFlags selected = 0;
    if (shaders) {
        if (shaders.HasFlag(ShaderStage::Vertex)) selected |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        if (shaders.HasFlag(ShaderStage::Pixel)) selected |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        if (shaders.HasFlag(ShaderStage::Compute)) selected |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    } else {
        if (queueFlags & VK_QUEUE_GRAPHICS_BIT) selected |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        if (queueFlags & VK_QUEUE_COMPUTE_BIT) selected |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        selected &= stages;
    }
    return selected ? (stages & ~mask) | selected : 0;
}

bool AreAccessFlagsSupportedVulkan(VkPipelineStageFlags stages, VkAccessFlags access) noexcept {
    // Vulkan 1.2 core stage/access flags. Extension-only bits require a
    // feature contract outside this layout.
    constexpr VkPipelineStageFlags coreStages = (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT << 1) - 1;
    constexpr VkAccessFlags coreAccess = (VK_ACCESS_MEMORY_WRITE_BIT << 1) - 1;
    if (!stages || (stages & ~coreStages) || (access & ~coreAccess)) return false;
    constexpr auto shaders = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                             VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
                             VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    constexpr auto tests = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    if (stages & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) return true;
    VkAccessFlags allowed = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    if (stages & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT)
        stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | tests | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (stages & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT) allowed |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    if (stages & VK_PIPELINE_STAGE_VERTEX_INPUT_BIT) allowed |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
    if (stages & shaders) allowed |= VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    if (stages & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) allowed |= VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
    if (stages & tests) allowed |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    if (stages & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) allowed |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    if (stages & VK_PIPELINE_STAGE_TRANSFER_BIT) allowed |= VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    if (stages & VK_PIPELINE_STAGE_HOST_BIT) allowed |= VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
    return !(access & ~allowed);
}

bool ArePipelineStagesSupportedVulkan(VkPipelineStageFlags stages, VkQueueFlags queueFlags) noexcept {
    VkPipelineStageFlags allowed = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT | VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) allowed |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) allowed |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    if (queueFlags & VK_QUEUE_COMPUTE_BIT) allowed |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (queueFlags & VK_QUEUE_GRAPHICS_BIT) allowed |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    return stages != 0 && (stages & ~allowed) == 0;
}

VkPipelineStageFlagBits MapType(QueryPipelineStage stage) noexcept {
    switch (stage) {
        case QueryPipelineStage::Top: return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        case QueryPipelineStage::Bottom: return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        case QueryPipelineStage::Graphics: return VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
        case QueryPipelineStage::Compute: return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    Unreachable();
}

static uint32_t _ImageFormatCompatibilityClass(TextureFormat format) noexcept {
    switch (format) {
        case TextureFormat::R8_SINT:
        case TextureFormat::R8_UINT:
        case TextureFormat::R8_SNORM:
        case TextureFormat::R8_UNORM: return 8;
        case TextureFormat::R16_SINT:
        case TextureFormat::R16_UINT:
        case TextureFormat::R16_SNORM:
        case TextureFormat::R16_UNORM:
        case TextureFormat::R16_FLOAT:
        case TextureFormat::RG8_SINT:
        case TextureFormat::RG8_UINT:
        case TextureFormat::RG8_SNORM:
        case TextureFormat::RG8_UNORM: return 16;
        case TextureFormat::R32_SINT:
        case TextureFormat::R32_UINT:
        case TextureFormat::R32_FLOAT:
        case TextureFormat::RG16_SINT:
        case TextureFormat::RG16_UINT:
        case TextureFormat::RG16_SNORM:
        case TextureFormat::RG16_UNORM:
        case TextureFormat::RG16_FLOAT:
        case TextureFormat::RGBA8_SINT:
        case TextureFormat::RGBA8_UINT:
        case TextureFormat::RGBA8_SNORM:
        case TextureFormat::RGBA8_UNORM:
        case TextureFormat::RGBA8_UNORM_SRGB:
        case TextureFormat::BGRA8_UNORM:
        case TextureFormat::BGRA8_UNORM_SRGB:
        case TextureFormat::RGB10A2_UINT:
        case TextureFormat::RGB10A2_UNORM:
        case TextureFormat::RG11B10_FLOAT: return 32;
        case TextureFormat::RG32_SINT:
        case TextureFormat::RG32_UINT:
        case TextureFormat::RG32_FLOAT:
        case TextureFormat::RGBA16_SINT:
        case TextureFormat::RGBA16_UINT:
        case TextureFormat::RGBA16_SNORM:
        case TextureFormat::RGBA16_UNORM:
        case TextureFormat::RGBA16_FLOAT: return 64;
        case TextureFormat::RGBA32_SINT:
        case TextureFormat::RGBA32_UINT:
        case TextureFormat::RGBA32_FLOAT: return 128;
        case TextureFormat::D16_UNORM: return 1001;
        case TextureFormat::D32_FLOAT: return 1002;
        case TextureFormat::D24_UNORM_S8_UINT: return 1003;
        case TextureFormat::D32_FLOAT_S8_UINT: return 1004;
        case TextureFormat::BC1_UNORM:
        case TextureFormat::BC1_UNORM_SRGB: return 2001;
        case TextureFormat::BC2_UNORM:
        case TextureFormat::BC2_UNORM_SRGB: return 2002;
        case TextureFormat::BC3_UNORM:
        case TextureFormat::BC3_UNORM_SRGB: return 2003;
        case TextureFormat::BC4_UNORM:
        case TextureFormat::BC4_SNORM: return 2004;
        case TextureFormat::BC5_UNORM:
        case TextureFormat::BC5_SNORM: return 2005;
        case TextureFormat::BC6H_UFLOAT:
        case TextureFormat::BC6H_SFLOAT: return 2006;
        case TextureFormat::BC7_UNORM:
        case TextureFormat::BC7_UNORM_SRGB: return 2007;
        case TextureFormat::UNKNOWN: return 0;
    }
    return 0;
}

bool AreViewFormatsCompatibleVulkan(TextureFormat image, TextureFormat view, VkImageCreateFlags flags) noexcept {
    const auto imageClass = _ImageFormatCompatibilityClass(image);
    if (!imageClass) return false;
    if (!(flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) return image == view;
    return imageClass == _ImageFormatCompatibilityClass(view);
}

VkImageUsageFlags MapImageViewUsageVulkan(TextureViewUsage usage) noexcept {
    switch (usage) {
        case TextureViewUsage::Resource: return VK_IMAGE_USAGE_SAMPLED_BIT;
        case TextureViewUsage::UnorderedAccess: return VK_IMAGE_USAGE_STORAGE_BIT;
        case TextureViewUsage::RenderTarget: return VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        case TextureViewUsage::DepthRead:
        case TextureViewUsage::DepthReadStencilWrite:
        case TextureViewUsage::DepthWriteStencilRead:
        case TextureViewUsage::DepthWrite: return VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        case TextureViewUsage::UNKNOWN: return 0;
    }
    return 0;
}

uint64_t GetPhysicalDeviceMemoryAllSize(const VkPhysicalDeviceMemoryProperties& memory, VkMemoryHeapFlags heapFlags) noexcept {
    uint64_t total = 0;
    for (uint32_t i = 0; i < memory.memoryHeapCount; ++i) {
        if ((memory.memoryHeaps[i].flags & heapFlags) == heapFlags) {
            total += memory.memoryHeaps[i].size;
        }
    }
    return total;
}

bool IsValidateExtensions(std::span<const char*> required, std::span<VkExtensionProperties> available) noexcept {
    bool allFound = true;
    for (const auto* extensionName : required) {
        bool found = false;
        for (const auto& availableExtension : available) {
            if (std::strcmp(availableExtension.extensionName, extensionName) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            allFound = false;
        }
    }
    return allFound;
}

bool IsValidateExtensions(std::string_view required, std::span<VkExtensionProperties> available) noexcept {
    for (const auto& availableExtension : available) {
        if (std::string_view{availableExtension.extensionName} == required) {
            return true;
        }
    }
    return false;
}

bool IsValidateLayers(std::span<const char*> required, std::span<VkLayerProperties> available) noexcept {
    bool allFound = true;
    for (const auto* layerName : required) {
        bool found = false;
        for (const auto& availableLayer : available) {
            if (std::strcmp(availableLayer.layerName, layerName) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            allFound = false;
        }
    }
    return allFound;
}

std::optional<VkSurfaceFormatKHR> SelectSurfaceFormat(VkPhysicalDevice gpu, VkSurfaceKHR surface, std::span<VkFormat> preferred) noexcept {
    vector<VkSurfaceFormatKHR> supported;
    EnumerateVectorFromVkFunc(supported, vkGetPhysicalDeviceSurfaceFormatsKHR, gpu, surface);
    if (supported.empty()) {
        return std::nullopt;
    }

    auto it = std::ranges::find_if(
        supported,
        [&preferred](VkSurfaceFormatKHR surfaceFormat) {
            return std::ranges::any_of(
                preferred,
                [&surfaceFormat](VkFormat format) { return format == surfaceFormat.format; });
        });

    return it != supported.end() ? *it : supported[0];
}

VkImageAspectFlags ImageFormatToAspectFlags(VkFormat v) noexcept {
    switch (v) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        case VK_FORMAT_S8_UINT:
            return VK_IMAGE_ASPECT_STENCIL_BIT;
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

VkPipelineStageFlags PipelineStagesToVulkan(PipelineStages stages) noexcept {
    VkPipelineStageFlags flags = 0;
    if (stages.HasFlag(PipelineStage::TopOfPipe)) flags |= VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    if (stages.HasFlag(PipelineStage::DrawIndirect)) flags |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    if (stages.HasFlag(PipelineStage::VertexInput)) flags |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    if (stages.HasFlag(PipelineStage::VertexShader)) flags |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    if (stages.HasFlag(PipelineStage::PixelShader)) flags |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    if (stages.HasFlag(PipelineStage::DepthStencil)) flags |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    if (stages.HasFlag(PipelineStage::ColorAttachment)) flags |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (stages.HasFlag(PipelineStage::ComputeShader)) flags |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (stages.HasFlag(PipelineStage::Copy)) flags |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (stages.HasFlag(PipelineStage::BottomOfPipe)) flags |= VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    if (stages.HasFlag(PipelineStage::AllGraphics)) flags |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    if (stages.HasFlag(PipelineStage::AllCommands)) flags |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    return flags;
}

VkAccessFlags BufferStateToAccessFlags(BufferStates v) noexcept {
    VkAccessFlags access = 0;
    if (v.HasFlag(BufferState::HostRead)) {
        access |= VK_ACCESS_HOST_READ_BIT;
    }
    if (v.HasFlag(BufferState::HostWrite)) {
        access |= VK_ACCESS_HOST_WRITE_BIT;
    }
    if (v.HasFlag(BufferState::CopySource)) {
        access |= VK_ACCESS_TRANSFER_READ_BIT;
    }
    if (v.HasFlag(BufferState::CopyDestination)) {
        access |= VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    if (v.HasFlag(BufferState::Index)) {
        access |= VK_ACCESS_INDEX_READ_BIT;
    }
    if (v.HasFlag(BufferState::Vertex)) {
        access |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
    }
    if (v.HasFlag(BufferState::CBuffer)) {
        access |= VK_ACCESS_UNIFORM_READ_BIT;
    }
    if (v.HasFlag(BufferState::ShaderRead)) {
        access |= VK_ACCESS_SHADER_READ_BIT;
    }
    if (v.HasFlag(BufferState::UnorderedAccess)) {
        access |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    }
    if (v.HasFlag(BufferState::Indirect)) {
        access |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    }
    return access;
}

VkPipelineStageFlags BufferStateToPipelineStageFlags(BufferStates v) noexcept {
    VkPipelineStageFlags stage = 0;
    if (v.HasFlag(BufferState::Undefined)) {
        stage |= VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    }
    if (v.HasFlag(BufferState::Common)) {
        stage |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }
    if (v.HasFlag(BufferState::HostRead) || v.HasFlag(BufferState::HostWrite)) {
        stage |= VK_PIPELINE_STAGE_HOST_BIT;
    }
    if (v.HasFlag(BufferState::CopySource) || v.HasFlag(BufferState::CopyDestination)) {
        stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    if (v.HasFlag(BufferState::Index) || v.HasFlag(BufferState::Vertex)) {
        stage |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    }
    if (v.HasFlag(BufferState::CBuffer) || v.HasFlag(BufferState::ShaderRead) || v.HasFlag(BufferState::UnorderedAccess)) {
        stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    if (v.HasFlag(BufferState::Indirect)) {
        stage |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    }
    return stage;
}

VkAccessFlags TextureStateToAccessFlags(TextureStates v) noexcept {
    if (v.HasFlag(TextureState::DepthReadStencilWrite) || v.HasFlag(TextureState::DepthWriteStencilRead))
        return TextureStateToAccessFlags(TextureStateForAspect(v, TextureAspect::Depth)) | TextureStateToAccessFlags(TextureStateForAspect(v, TextureAspect::Stencil));
    VkAccessFlags access = 0;
    if (v.HasFlag(TextureState::CopySource) || v.HasFlag(TextureState::ResolveSource)) {
        access |= VK_ACCESS_TRANSFER_READ_BIT;
    }
    if (v.HasFlag(TextureState::CopyDestination) || v.HasFlag(TextureState::ResolveDestination)) {
        access |= VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    if (v.HasFlag(TextureState::ShaderRead)) {
        access |= VK_ACCESS_SHADER_READ_BIT;
    }
    if (v.HasFlag(TextureState::RenderTarget)) {
        access |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (v.HasFlag(TextureState::AttachmentResolveDestination)) access |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    if (v.HasFlag(TextureState::DepthRead) || v.HasFlag(TextureState::DepthWrite)) access |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    if (v.HasFlag(TextureState::DepthRead)) {
        // Traditional read-only attachments still perform store operations with write access.
        access |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if (v.HasFlag(TextureState::DepthWrite)) {
        access |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if (v.HasFlag(TextureState::UnorderedAccess)) {
        access |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    }
    return access;
}

VkPipelineStageFlags TextureStateToPipelineStageFlags(TextureStates v, bool isSrc) noexcept {
    if (v.HasFlag(TextureState::DepthReadStencilWrite) || v.HasFlag(TextureState::DepthWriteStencilRead))
        return TextureStateToPipelineStageFlags(TextureStateForAspect(v, TextureAspect::Depth), isSrc) | TextureStateToPipelineStageFlags(TextureStateForAspect(v, TextureAspect::Stencil), isSrc);
    VkPipelineStageFlags stage = 0;
    if (v.HasFlag(TextureState::CopySource) || v.HasFlag(TextureState::CopyDestination) ||
        v.HasFlag(TextureState::ResolveSource) || v.HasFlag(TextureState::ResolveDestination)) {
        stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    if (v.HasFlag(TextureState::ShaderRead)) {
        stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    if (v.HasFlag(TextureState::AttachmentResolveDestination)) stage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    if (v.HasFlag(TextureState::RenderTarget)) {
        stage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    if (v.HasFlag(TextureState::DepthRead) || v.HasFlag(TextureState::DepthWrite)) {
        stage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    if (v.HasFlag(TextureState::UnorderedAccess)) {
        stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    if (v.HasFlag(TextureState::Present)) {
        stage |= isSrc ? (VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                       : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    }
    if (v.HasFlag(TextureState::Undefined) || v == TextureState::UNKNOWN) {
        if (isSrc) {
            stage |= VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        }
    }
    if (v.HasFlag(TextureState::Common)) {
        stage |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }
    return stage;
}

VkImageLayout TextureStateToLayout(TextureStates v, TextureFormat format, TextureAspect aspect, bool separate) noexcept {
    if (v.HasFlag(TextureState::AttachmentResolveDestination)) v = IsDepthStencilFormat(format) ? TextureStates{TextureState::DepthWrite} : TextureStates{TextureState::RenderTarget};
    if (separate && (aspect == TextureAspect::Depth || aspect == TextureAspect::Stencil)) {
        v = TextureStateForAspect(v, aspect);
        if (v.HasFlag(TextureState::DepthWrite)) return aspect == TextureAspect::Depth ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;
        if (v.HasFlag(TextureState::DepthRead) || v.HasFlag(TextureState::ShaderRead)) return aspect == TextureAspect::Depth ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL;
    }
    if (v.HasFlag(TextureState::DepthReadStencilWrite)) return VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL;
    if (v.HasFlag(TextureState::DepthWriteStencilRead)) return VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL;
    if (v.HasFlag(TextureState::Present)) {
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }
    if (v.HasFlag(TextureState::CopySource) || v.HasFlag(TextureState::ResolveSource)) {
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    if (v.HasFlag(TextureState::CopyDestination) || v.HasFlag(TextureState::ResolveDestination)) {
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    }
    if (v.HasFlag(TextureState::RenderTarget)) {
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    if (v.HasFlag(TextureState::DepthWrite)) {
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }
    if (v.HasFlag(TextureState::DepthRead)) {
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    }
    if (v.HasFlag(TextureState::ShaderRead)) {
        return IsDepthStencilFormat(format) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    if (v.HasFlag(TextureState::UnorderedAccess) || v.HasFlag(TextureState::Common)) {
        return VK_IMAGE_LAYOUT_GENERAL;
    }
    return VK_IMAGE_LAYOUT_UNDEFINED;
}

VkImageLayout TextureViewUsageToLayout(TextureViewUsage v) noexcept {
    switch (v) {
        case TextureViewUsage::Resource: return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        case TextureViewUsage::RenderTarget: return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        case TextureViewUsage::DepthRead: return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        case TextureViewUsage::DepthWrite: return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        case TextureViewUsage::DepthReadStencilWrite: return VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL;
        case TextureViewUsage::DepthWriteStencilRead: return VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL;
        case TextureViewUsage::UnorderedAccess: return VK_IMAGE_LAYOUT_GENERAL;
        case TextureViewUsage::UNKNOWN: return VK_IMAGE_LAYOUT_UNDEFINED;
    }
    return VK_IMAGE_LAYOUT_UNDEFINED;
}

VkQueueFlags MapType(QueueType v) noexcept {
    switch (v) {
        case QueueType::Direct: return VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        case QueueType::Compute: return VK_QUEUE_COMPUTE_BIT;
        case QueueType::Copy: return VK_QUEUE_TRANSFER_BIT;

        case QueueType::MAX_COUNT: return VK_QUEUE_FLAG_BITS_MAX_ENUM;
    }
    Unreachable();
}

VkFormat MapType(TextureFormat v) noexcept {
    switch (v) {
        case TextureFormat::R8_SINT: return VK_FORMAT_R8_SINT;
        case TextureFormat::R8_UINT: return VK_FORMAT_R8_UINT;
        case TextureFormat::R8_SNORM: return VK_FORMAT_R8_SNORM;
        case TextureFormat::R8_UNORM: return VK_FORMAT_R8_UNORM;
        case TextureFormat::R16_SINT: return VK_FORMAT_R16_SINT;
        case TextureFormat::R16_UINT: return VK_FORMAT_R16_UINT;
        case TextureFormat::R16_SNORM: return VK_FORMAT_R16_SNORM;
        case TextureFormat::R16_UNORM: return VK_FORMAT_R16_UNORM;
        case TextureFormat::R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
        case TextureFormat::RG8_SINT: return VK_FORMAT_R8G8_SINT;
        case TextureFormat::RG8_UINT: return VK_FORMAT_R8G8_UINT;
        case TextureFormat::RG8_SNORM: return VK_FORMAT_R8G8_SNORM;
        case TextureFormat::RG8_UNORM: return VK_FORMAT_R8G8_UNORM;
        case TextureFormat::R32_SINT: return VK_FORMAT_R32_SINT;
        case TextureFormat::R32_UINT: return VK_FORMAT_R32_UINT;
        case TextureFormat::R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
        case TextureFormat::RG16_SINT: return VK_FORMAT_R16G16_SINT;
        case TextureFormat::RG16_UINT: return VK_FORMAT_R16G16_UINT;
        case TextureFormat::RG16_SNORM: return VK_FORMAT_R16G16_SNORM;
        case TextureFormat::RG16_UNORM: return VK_FORMAT_R16G16_UNORM;
        case TextureFormat::RG16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
        case TextureFormat::RGBA8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
        case TextureFormat::RGBA8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
        case TextureFormat::RGBA8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case TextureFormat::RGBA8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
        case TextureFormat::BGRA8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
        case TextureFormat::BGRA8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
        case TextureFormat::RGB10A2_UINT: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
        case TextureFormat::RGB10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case TextureFormat::RG11B10_FLOAT: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        case TextureFormat::RG32_SINT: return VK_FORMAT_R32G32_SINT;
        case TextureFormat::RG32_UINT: return VK_FORMAT_R32G32_UINT;
        case TextureFormat::RG32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
        case TextureFormat::RGBA16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
        case TextureFormat::RGBA16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
        case TextureFormat::RGBA16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
        case TextureFormat::RGBA16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
        case TextureFormat::RGBA16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case TextureFormat::RGBA32_SINT: return VK_FORMAT_R32G32B32A32_SINT;
        case TextureFormat::RGBA32_UINT: return VK_FORMAT_R32G32B32A32_UINT;
        case TextureFormat::RGBA32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case TextureFormat::D16_UNORM: return VK_FORMAT_D16_UNORM;
        case TextureFormat::D32_FLOAT: return VK_FORMAT_D32_SFLOAT;
        case TextureFormat::D24_UNORM_S8_UINT: return VK_FORMAT_D24_UNORM_S8_UINT;
        case TextureFormat::D32_FLOAT_S8_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case TextureFormat::BC1_UNORM: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case TextureFormat::BC1_UNORM_SRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case TextureFormat::BC2_UNORM: return VK_FORMAT_BC2_UNORM_BLOCK;
        case TextureFormat::BC2_UNORM_SRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
        case TextureFormat::BC3_UNORM: return VK_FORMAT_BC3_UNORM_BLOCK;
        case TextureFormat::BC3_UNORM_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
        case TextureFormat::BC4_UNORM: return VK_FORMAT_BC4_UNORM_BLOCK;
        case TextureFormat::BC4_SNORM: return VK_FORMAT_BC4_SNORM_BLOCK;
        case TextureFormat::BC5_UNORM: return VK_FORMAT_BC5_UNORM_BLOCK;
        case TextureFormat::BC5_SNORM: return VK_FORMAT_BC5_SNORM_BLOCK;
        case TextureFormat::BC6H_UFLOAT: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case TextureFormat::BC6H_SFLOAT: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        case TextureFormat::BC7_UNORM: return VK_FORMAT_BC7_UNORM_BLOCK;
        case TextureFormat::BC7_UNORM_SRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
        case TextureFormat::RGBA8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
        case TextureFormat::UNKNOWN: return VK_FORMAT_UNDEFINED;
    }
    Unreachable();
}

VkImageType MapType(TextureDimension v) noexcept {
    switch (v) {
        case TextureDimension::Dim1D:
        case TextureDimension::Dim1DArray: return VK_IMAGE_TYPE_1D;
        case TextureDimension::Dim2D:
        case TextureDimension::Dim2DArray:
        case TextureDimension::Cube:
        case TextureDimension::CubeArray: return VK_IMAGE_TYPE_2D;
        case TextureDimension::Dim3D: return VK_IMAGE_TYPE_3D;
        case TextureDimension::UNKNOWN: return VK_IMAGE_TYPE_MAX_ENUM;
    }
    Unreachable();
}

VkSampleCountFlagBits MapSampleCount(uint32_t v) noexcept {
    switch (v) {
        case 1: return VK_SAMPLE_COUNT_1_BIT;
        case 2: return VK_SAMPLE_COUNT_2_BIT;
        case 4: return VK_SAMPLE_COUNT_4_BIT;
        case 8: return VK_SAMPLE_COUNT_8_BIT;
        case 16: return VK_SAMPLE_COUNT_16_BIT;
        case 32: return VK_SAMPLE_COUNT_32_BIT;
        case 64: return VK_SAMPLE_COUNT_64_BIT;
        default: return VK_SAMPLE_COUNT_1_BIT;
    }
}

VkImageViewType MapViewType(TextureDimension v) noexcept {
    switch (v) {
        case TextureDimension::Dim1D: return VK_IMAGE_VIEW_TYPE_1D;
        case TextureDimension::Dim2D: return VK_IMAGE_VIEW_TYPE_2D;
        case TextureDimension::Dim3D: return VK_IMAGE_VIEW_TYPE_3D;
        case TextureDimension::Dim1DArray: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
        case TextureDimension::Dim2DArray: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        case TextureDimension::Cube: return VK_IMAGE_VIEW_TYPE_CUBE;
        case TextureDimension::CubeArray: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
        case TextureDimension::UNKNOWN: return VK_IMAGE_VIEW_TYPE_MAX_ENUM;
    }
    Unreachable();
}

VkAttachmentLoadOp MapType(LoadAction v) noexcept {
    switch (v) {
        case LoadAction::Load: return VK_ATTACHMENT_LOAD_OP_LOAD;
        case LoadAction::Clear: return VK_ATTACHMENT_LOAD_OP_CLEAR;
        case LoadAction::DontCare: return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
    Unreachable();
}

VkAttachmentStoreOp MapType(StoreAction v) noexcept {
    switch (v) {
        case StoreAction::Store: return VK_ATTACHMENT_STORE_OP_STORE;
        case StoreAction::Discard: return VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
    Unreachable();
}

VmaMemoryUsage MapType(MemoryType v) noexcept {
    switch (v) {
        case MemoryType::DeviceLocal: return VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        case MemoryType::DeviceUpload:
        case MemoryType::HostUpload:
        case MemoryType::HostReadBack: return VMA_MEMORY_USAGE_AUTO;
    }
    Unreachable();
}

VkShaderStageFlags MapType(ShaderStages v) noexcept {
    VkShaderStageFlags flags = 0;
    if (v.HasFlag(ShaderStage::Vertex)) flags |= VK_SHADER_STAGE_VERTEX_BIT;
    if (v.HasFlag(ShaderStage::Pixel)) flags |= VK_SHADER_STAGE_FRAGMENT_BIT;
    if (v.HasFlag(ShaderStage::Compute)) flags |= VK_SHADER_STAGE_COMPUTE_BIT;

    return flags;
}

VkVertexInputRate MapType(VertexStepMode v) noexcept {
    switch (v) {
        case VertexStepMode::Vertex: return VK_VERTEX_INPUT_RATE_VERTEX;
        case VertexStepMode::Instance: return VK_VERTEX_INPUT_RATE_INSTANCE;
    }
    Unreachable();
}

VkFormat MapType(VertexFormat v) noexcept {
    switch (v) {
        case VertexFormat::UINT8X2: return VK_FORMAT_R8G8_UINT;
        case VertexFormat::UINT8X4: return VK_FORMAT_R8G8B8A8_UINT;
        case VertexFormat::SINT8X2: return VK_FORMAT_R8G8_SINT;
        case VertexFormat::SINT8X4: return VK_FORMAT_R8G8B8A8_SINT;
        case VertexFormat::UNORM8X2: return VK_FORMAT_R8G8_UNORM;
        case VertexFormat::UNORM8X4: return VK_FORMAT_R8G8B8A8_UNORM;
        case VertexFormat::SNORM8X2: return VK_FORMAT_R8G8_SNORM;
        case VertexFormat::SNORM8X4: return VK_FORMAT_R8G8B8A8_SNORM;
        case VertexFormat::UINT16X2: return VK_FORMAT_R16G16_UINT;
        case VertexFormat::UINT16X4: return VK_FORMAT_R16G16B16A16_UINT;
        case VertexFormat::SINT16X2: return VK_FORMAT_R16G16_SINT;
        case VertexFormat::SINT16X4: return VK_FORMAT_R16G16B16A16_SINT;
        case VertexFormat::UNORM16X2: return VK_FORMAT_R16G16_UNORM;
        case VertexFormat::UNORM16X4: return VK_FORMAT_R16G16B16A16_UNORM;
        case VertexFormat::SNORM16X2: return VK_FORMAT_R16G16_SNORM;
        case VertexFormat::SNORM16X4: return VK_FORMAT_R16G16B16A16_SNORM;
        case VertexFormat::FLOAT16X2: return VK_FORMAT_R16G16_SFLOAT;
        case VertexFormat::FLOAT16X4: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case VertexFormat::UINT32: return VK_FORMAT_R32_UINT;
        case VertexFormat::UINT32X2: return VK_FORMAT_R32G32_UINT;
        case VertexFormat::UINT32X3: return VK_FORMAT_R32G32B32_UINT;
        case VertexFormat::UINT32X4: return VK_FORMAT_R32G32B32A32_UINT;
        case VertexFormat::SINT32: return VK_FORMAT_R32_SINT;
        case VertexFormat::SINT32X2: return VK_FORMAT_R32G32_SINT;
        case VertexFormat::SINT32X3: return VK_FORMAT_R32G32B32_SINT;
        case VertexFormat::SINT32X4: return VK_FORMAT_R32G32B32A32_SINT;
        case VertexFormat::FLOAT32: return VK_FORMAT_R32_SFLOAT;
        case VertexFormat::FLOAT32X2: return VK_FORMAT_R32G32_SFLOAT;
        case VertexFormat::FLOAT32X3: return VK_FORMAT_R32G32B32_SFLOAT;
        case VertexFormat::FLOAT32X4: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case VertexFormat::UNKNOWN: return VK_FORMAT_MAX_ENUM;
    }
    Unreachable();
}

VkPrimitiveTopology MapType(PrimitiveTopology v) noexcept {
    switch (v) {
        case PrimitiveTopology::PointList: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case PrimitiveTopology::LineList: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case PrimitiveTopology::LineStrip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case PrimitiveTopology::TriangleList: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case PrimitiveTopology::TriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    }
    Unreachable();
}

VkPolygonMode MapType(PolygonMode v) noexcept {
    switch (v) {
        case PolygonMode::Fill: return VK_POLYGON_MODE_FILL;
        case PolygonMode::Line: return VK_POLYGON_MODE_LINE;
        case PolygonMode::Point: return VK_POLYGON_MODE_POINT;
    }
    Unreachable();
}

VkCullModeFlags MapType(CullMode v) noexcept {
    switch (v) {
        case CullMode::Front: return VK_CULL_MODE_FRONT_BIT;
        case CullMode::Back: return VK_CULL_MODE_BACK_BIT;
        case CullMode::None: return VK_CULL_MODE_NONE;
    }
    Unreachable();
}

VkFrontFace MapType(FrontFace v) noexcept {
    switch (v) {
        case FrontFace::CCW: return VK_FRONT_FACE_COUNTER_CLOCKWISE;
        case FrontFace::CW: return VK_FRONT_FACE_CLOCKWISE;
    }
    Unreachable();
}

VkCompareOp MapType(CompareFunction v) noexcept {
    switch (v) {
        case CompareFunction::Never: return VK_COMPARE_OP_NEVER;
        case CompareFunction::Less: return VK_COMPARE_OP_LESS;
        case CompareFunction::Equal: return VK_COMPARE_OP_EQUAL;
        case CompareFunction::LessEqual: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case CompareFunction::Greater: return VK_COMPARE_OP_GREATER;
        case CompareFunction::NotEqual: return VK_COMPARE_OP_NOT_EQUAL;
        case CompareFunction::GreaterEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case CompareFunction::Always: return VK_COMPARE_OP_ALWAYS;
    }
    Unreachable();
}

VkStencilOpState MapType(StencilFaceState v, uint32_t readMask, uint32_t writeMask) noexcept {
    return VkStencilOpState{
        MapType(v.FailOp),
        MapType(v.PassOp),
        MapType(v.DepthFailOp),
        MapType(v.Compare),
        readMask,
        writeMask,
        0};
}

VkStencilOp MapType(StencilOperation v) noexcept {
    switch (v) {
        case StencilOperation::Keep: return VK_STENCIL_OP_KEEP;
        case StencilOperation::Zero: return VK_STENCIL_OP_ZERO;
        case StencilOperation::Replace: return VK_STENCIL_OP_REPLACE;
        case StencilOperation::Invert: return VK_STENCIL_OP_INVERT;
        case StencilOperation::IncrementClamp: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case StencilOperation::DecrementClamp: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case StencilOperation::IncrementWrap: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case StencilOperation::DecrementWrap: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    }
    Unreachable();
}

BlendComponentVulkan MapType(BlendComponent v) noexcept {
    return BlendComponentVulkan{
        MapType(v.Op),
        MapType(v.Src),
        MapType(v.Dst)};
}

VkBlendOp MapType(BlendOperation v) noexcept {
    switch (v) {
        case BlendOperation::Add: return VK_BLEND_OP_ADD;
        case BlendOperation::Subtract: return VK_BLEND_OP_SUBTRACT;
        case BlendOperation::ReverseSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case BlendOperation::Min: return VK_BLEND_OP_MIN;
        case BlendOperation::Max: return VK_BLEND_OP_MAX;
    }
    Unreachable();
}

VkBlendFactor MapType(BlendFactor v) noexcept {
    switch (v) {
        case BlendFactor::Zero: return VK_BLEND_FACTOR_ZERO;
        case BlendFactor::One: return VK_BLEND_FACTOR_ONE;
        case BlendFactor::Src: return VK_BLEND_FACTOR_SRC_COLOR;
        case BlendFactor::OneMinusSrc: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case BlendFactor::SrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
        case BlendFactor::OneMinusSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case BlendFactor::Dst: return VK_BLEND_FACTOR_DST_COLOR;
        case BlendFactor::OneMinusDst: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case BlendFactor::DstAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
        case BlendFactor::OneMinusDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case BlendFactor::SrcAlphaSaturated: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case BlendFactor::Constant: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case BlendFactor::OneMinusConstant: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case BlendFactor::Src1: return VK_BLEND_FACTOR_SRC1_COLOR;
        case BlendFactor::OneMinusSrc1: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
        case BlendFactor::Src1Alpha: return VK_BLEND_FACTOR_SRC1_ALPHA;
        case BlendFactor::OneMinusSrc1Alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    }
    Unreachable();
}

VkColorComponentFlags MapType(ColorWrites v) noexcept {
    static_assert(uint32_t(ColorWrite::Red) == VK_COLOR_COMPONENT_R_BIT);
    static_assert(uint32_t(ColorWrite::Green) == VK_COLOR_COMPONENT_G_BIT);
    static_assert(uint32_t(ColorWrite::Blue) == VK_COLOR_COMPONENT_B_BIT);
    static_assert(uint32_t(ColorWrite::Alpha) == VK_COLOR_COMPONENT_A_BIT);
    return static_cast<VkColorComponentFlags>(v.value());
}

VkIndexType MapIndexType(uint32_t v) noexcept {
    switch (v) {
        case 2: return VK_INDEX_TYPE_UINT16;
        case 4: return VK_INDEX_TYPE_UINT32;
        default: return VK_INDEX_TYPE_MAX_ENUM;
    }
}

VkFilter MapTypeFilter(FilterMode v) noexcept {
    switch (v) {
        case FilterMode::Nearest: return VK_FILTER_NEAREST;
        case FilterMode::Linear: return VK_FILTER_LINEAR;
    }
    Unreachable();
}

VkSamplerMipmapMode MapTypeMipmapMode(FilterMode v) noexcept {
    switch (v) {
        case FilterMode::Nearest: return VK_SAMPLER_MIPMAP_MODE_NEAREST;
        case FilterMode::Linear: return VK_SAMPLER_MIPMAP_MODE_LINEAR;
    }
    Unreachable();
}

VkSamplerAddressMode MapType(AddressMode v) noexcept {
    switch (v) {
        case AddressMode::ClampToEdge: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case AddressMode::Repeat: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case AddressMode::Mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case AddressMode::ClampToBorder: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case AddressMode::MirrorClampToEdge: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    }
    Unreachable();
}


}  // namespace radray::gpu::vulkan

std::string_view format_as(VkQueueFlagBits v) noexcept {
    switch (v) {
        case VK_QUEUE_GRAPHICS_BIT: return "Graphics";
        case VK_QUEUE_COMPUTE_BIT: return "Compute";
        case VK_QUEUE_TRANSFER_BIT: return "Transfer";
        case VK_QUEUE_SPARSE_BINDING_BIT: return "SparseBinding";
        case VK_QUEUE_PROTECTED_BIT: return "Protected";
        case VK_QUEUE_VIDEO_DECODE_BIT_KHR: return "VideoDecode";
        case VK_QUEUE_VIDEO_ENCODE_BIT_KHR: return "VideoEncode";
        case VK_QUEUE_OPTICAL_FLOW_BIT_NV: return "OpticalFlow";
        case VK_QUEUE_DATA_GRAPH_BIT_ARM: return "DataGraph";
        case VK_QUEUE_FLAG_BITS_MAX_ENUM: return "UNKNOWN";
    }
    return "UNKNOWN";
}

std::string_view format_as(VkDebugUtilsMessageTypeFlagBitsEXT v) noexcept {
    switch (v) {
        case VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT: return "General";
        case VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT: return "Validation";
        case VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT: return "Performance";
        case VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT: return "DeviceAddressBinding";
        case VK_DEBUG_UTILS_MESSAGE_TYPE_FLAG_BITS_MAX_ENUM_EXT: return "UNKNOWN";
    }
    return "UNKNOWN";
}

std::string_view format_as(VkPhysicalDeviceType v) noexcept {
    switch (v) {
        case VK_PHYSICAL_DEVICE_TYPE_OTHER: return "Other";
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "Integrated";
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "Discrete";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "Virtual";
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU";
        case VK_PHYSICAL_DEVICE_TYPE_MAX_ENUM: return "UNKNOWN";
    }
    return "UNKNOWN";
}

std::string_view format_as(VkResult v) noexcept {
    switch (v) {
        case VK_SUCCESS: return "Success";
        case VK_NOT_READY: return "NotReady";
        case VK_TIMEOUT: return "Timeout";
        case VK_EVENT_SET: return "EventSet";
        case VK_EVENT_RESET: return "EventReset";
        case VK_INCOMPLETE: return "Incomplete";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "ErrorOutOfHostMemory";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "ErrorOutOfDeviceMemory";
        case VK_ERROR_INITIALIZATION_FAILED: return "ErrorInitializationFailed";
        case VK_ERROR_DEVICE_LOST: return "ErrorDeviceLost";
        case VK_ERROR_MEMORY_MAP_FAILED: return "ErrorMemoryMapFailed";
        case VK_ERROR_LAYER_NOT_PRESENT: return "ErrorLayerNotPresent";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "ErrorExtensionNotPresent";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "ErrorFeatureNotPresent";
        case VK_ERROR_INCOMPATIBLE_DRIVER: return "ErrorIncompatibleDriver";
        case VK_ERROR_TOO_MANY_OBJECTS: return "ErrorTooManyObjects";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "ErrorFormatNotSupported";
        case VK_ERROR_FRAGMENTED_POOL: return "ErrorFragmentedPool";
        case VK_ERROR_UNKNOWN: return "ErrorUNKNOWN";
        case VK_ERROR_OUT_OF_POOL_MEMORY: return "ErrorOutOfPoolMemory";
        case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "ErrorInvalidExternalHandle";
        case VK_ERROR_FRAGMENTATION: return "ErrorFragmentation";
        case VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS: return "ErrorInvalidOpaqueCaptureAddress";
        case VK_PIPELINE_COMPILE_REQUIRED: return "PipelineCompileRequired";
        case VK_ERROR_NOT_PERMITTED: return "ErrorNotPermitted";
        case VK_ERROR_SURFACE_LOST_KHR: return "ErrorSurfaceLostKHR";
        case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "ErrorNativeWindowInUseKHR";
        case VK_SUBOPTIMAL_KHR: return "SuboptimalKHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "ErrorOutOfDateKHR";
        case VK_ERROR_INCOMPATIBLE_DISPLAY_KHR: return "ErrorIncompatibleDisplayKHR";
        case VK_ERROR_VALIDATION_FAILED_EXT: return "ErrorValidationFailedEXT";
        case VK_ERROR_INVALID_SHADER_NV: return "ErrorInvalidShaderNV";
        case VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR: return "ErrorImageUsageNotSupportedKHR";
        case VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR: return "ErrorVideoPictureLayoutNotSupportedKHR";
        case VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR: return "ErrorVideoProfileOperationNotSupportedKHR";
        case VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR: return "ErrorVideoProfileFormatNotSupportedKHR";
        case VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR: return "ErrorVideoProfileCodecNotSupportedKHR";
        case VK_ERROR_VIDEO_STD_VERSION_NOT_SUPPORTED_KHR: return "ErrorVideoStdVersionNotSupportedKHR";
        case VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT: return "ErrorInvalidDrmFormatModifierPlaneLayoutEXT";
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: return "ErrorFullScreenExclusiveModeLostEXT";
        case VK_THREAD_IDLE_KHR: return "ThreadIdleKHR";
        case VK_THREAD_DONE_KHR: return "ThreadDoneKHR";
        case VK_OPERATION_DEFERRED_KHR: return "OperationDeferredKHR";
        case VK_OPERATION_NOT_DEFERRED_KHR: return "OperationNotDeferredKHR";
        case VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR: return "ErrorInvalidVideoStdParametersKHR";
        case VK_ERROR_COMPRESSION_EXHAUSTED_EXT: return "ErrorCompressionExhaustedEXT";
        case VK_INCOMPATIBLE_SHADER_BINARY_EXT: return "IncompatibleShaderBinaryEXT";
        case VK_PIPELINE_BINARY_MISSING_KHR: return "PipelineBinaryMissingKHR";
        case VK_ERROR_NOT_ENOUGH_SPACE_KHR: return "ErrorNotEnoughSpaceKHR";
        case VK_ERROR_PRESENT_TIMING_QUEUE_FULL_EXT: return "ErrorPresentTimingQueueFullEXT";
        case VK_RESULT_MAX_ENUM: return "UNKNOWN";
    }
    return "UNKNOWN";
}

std::string_view format_as(VkFormat v) noexcept {
    switch (v) {
        case VK_FORMAT_UNDEFINED: return "UNDEFINED";
        case VK_FORMAT_R4G4_UNORM_PACK8: return "R4G4_UNORM_PACK8";
        case VK_FORMAT_R4G4B4A4_UNORM_PACK16: return "R4G4B4A4_UNORM_PACK16";
        case VK_FORMAT_B4G4R4A4_UNORM_PACK16: return "B4G4R4A4_UNORM_PACK16";
        case VK_FORMAT_R5G6B5_UNORM_PACK16: return "R5G6B5_UNORM_PACK16";
        case VK_FORMAT_B5G6R5_UNORM_PACK16: return "B5G6R5_UNORM_PACK16";
        case VK_FORMAT_R5G5B5A1_UNORM_PACK16: return "R5G5B5A1_UNORM_PACK16";
        case VK_FORMAT_B5G5R5A1_UNORM_PACK16: return "B5G5R5A1_UNORM_PACK16";
        case VK_FORMAT_A1R5G5B5_UNORM_PACK16: return "A1R5G5B5_UNORM_PACK16";
        case VK_FORMAT_R8_UNORM: return "R8_UNORM";
        case VK_FORMAT_R8_SNORM: return "R8_SNORM";
        case VK_FORMAT_R8_USCALED: return "R8_USCALED";
        case VK_FORMAT_R8_SSCALED: return "R8_SSCALED";
        case VK_FORMAT_R8_UINT: return "R8_UINT";
        case VK_FORMAT_R8_SINT: return "R8_SINT";
        case VK_FORMAT_R8_SRGB: return "R8_SRGB";
        case VK_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
        case VK_FORMAT_R8G8_SNORM: return "R8G8_SNORM";
        case VK_FORMAT_R8G8_USCALED: return "R8G8_USCALED";
        case VK_FORMAT_R8G8_SSCALED: return "R8G8_SSCALED";
        case VK_FORMAT_R8G8_UINT: return "R8G8_UINT";
        case VK_FORMAT_R8G8_SINT: return "R8G8_SINT";
        case VK_FORMAT_R8G8_SRGB: return "R8G8_SRGB";
        case VK_FORMAT_R8G8B8_UNORM: return "R8G8B8_UNORM";
        case VK_FORMAT_R8G8B8_SNORM: return "R8G8B8_SNORM";
        case VK_FORMAT_R8G8B8_USCALED: return "R8G8B8_USCALED";
        case VK_FORMAT_R8G8B8_SSCALED: return "R8G8B8_SSCALED";
        case VK_FORMAT_R8G8B8_UINT: return "R8G8B8_UINT";
        case VK_FORMAT_R8G8B8_SINT: return "R8G8B8_SINT";
        case VK_FORMAT_R8G8B8_SRGB: return "R8G8B8_SRGB";
        case VK_FORMAT_B8G8R8_UNORM: return "B8G8R8_UNORM";
        case VK_FORMAT_B8G8R8_SNORM: return "B8G8R8_SNORM";
        case VK_FORMAT_B8G8R8_USCALED: return "B8G8R8_USCALED";
        case VK_FORMAT_B8G8R8_SSCALED: return "B8G8R8_SSCALED";
        case VK_FORMAT_B8G8R8_UINT: return "B8G8R8_UINT";
        case VK_FORMAT_B8G8R8_SINT: return "B8G8R8_SINT";
        case VK_FORMAT_B8G8R8_SRGB: return "B8G8R8_SRGB";
        case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case VK_FORMAT_R8G8B8A8_SNORM: return "R8G8B8A8_SNORM";
        case VK_FORMAT_R8G8B8A8_USCALED: return "R8G8B8A8_USCALED";
        case VK_FORMAT_R8G8B8A8_SSCALED: return "R8G8B8A8_SSCALED";
        case VK_FORMAT_R8G8B8A8_UINT: return "R8G8B8A8_UINT";
        case VK_FORMAT_R8G8B8A8_SINT: return "R8G8B8A8_SINT";
        case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
        case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case VK_FORMAT_B8G8R8A8_SNORM: return "B8G8R8A8_SNORM";
        case VK_FORMAT_B8G8R8A8_USCALED: return "B8G8R8A8_USCALED";
        case VK_FORMAT_B8G8R8A8_SSCALED: return "B8G8R8A8_SSCALED";
        case VK_FORMAT_B8G8R8A8_UINT: return "B8G8R8A8_UINT";
        case VK_FORMAT_B8G8R8A8_SINT: return "B8G8R8A8_SINT";
        case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return "A8B8G8R8_UNORM_PACK32";
        case VK_FORMAT_A8B8G8R8_SNORM_PACK32: return "A8B8G8R8_SNORM_PACK32";
        case VK_FORMAT_A8B8G8R8_USCALED_PACK32: return "A8B8G8R8_USCALED_PACK32";
        case VK_FORMAT_A8B8G8R8_SSCALED_PACK32: return "A8B8G8R8_SSCALED_PACK32";
        case VK_FORMAT_A8B8G8R8_UINT_PACK32: return "A8B8G8R8_UINT_PACK32";
        case VK_FORMAT_A8B8G8R8_SINT_PACK32: return "A8B8G8R8_SINT_PACK32";
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return "A8B8G8R8_SRGB_PACK32";
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "A2R10G10B10_UNORM_PACK32";
        case VK_FORMAT_A2R10G10B10_SNORM_PACK32: return "A2R10G10B10_SNORM_PACK32";
        case VK_FORMAT_A2R10G10B10_USCALED_PACK32: return "A2R10G10B10_USCALED_PACK32";
        case VK_FORMAT_A2R10G10B10_SSCALED_PACK32: return "A2R10G10B10_SSCALED_PACK32";
        case VK_FORMAT_A2R10G10B10_UINT_PACK32: return "A2R10G10B10_UINT_PACK32";
        case VK_FORMAT_A2R10G10B10_SINT_PACK32: return "A2R10G10B10_SINT_PACK32";
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2B10G10R10_UNORM_PACK32";
        case VK_FORMAT_A2B10G10R10_SNORM_PACK32: return "A2B10G10R10_SNORM_PACK32";
        case VK_FORMAT_A2B10G10R10_USCALED_PACK32: return "A2B10G10R10_USCALED_PACK32";
        case VK_FORMAT_A2B10G10R10_SSCALED_PACK32: return "A2B10G10R10_SSCALED_PACK32";
        case VK_FORMAT_A2B10G10R10_UINT_PACK32: return "A2B10G10R10_UINT_PACK32";
        case VK_FORMAT_A2B10G10R10_SINT_PACK32: return "A2B10G10R10_SINT_PACK32";
        case VK_FORMAT_R16_UNORM: return "R16_UNORM";
        case VK_FORMAT_R16_SNORM: return "R16_SNORM";
        case VK_FORMAT_R16_USCALED: return "R16_USCALED";
        case VK_FORMAT_R16_SSCALED: return "R16_SSCALED";
        case VK_FORMAT_R16_UINT: return "R16_UINT";
        case VK_FORMAT_R16_SINT: return "R16_SINT";
        case VK_FORMAT_R16_SFLOAT: return "R16_SFLOAT";
        case VK_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
        case VK_FORMAT_R16G16_SNORM: return "R16G16_SNORM";
        case VK_FORMAT_R16G16_USCALED: return "R16G16_USCALED";
        case VK_FORMAT_R16G16_SSCALED: return "R16G16_SSCALED";
        case VK_FORMAT_R16G16_UINT: return "R16G16_UINT";
        case VK_FORMAT_R16G16_SINT: return "R16G16_SINT";
        case VK_FORMAT_R16G16_SFLOAT: return "R16G16_SFLOAT";
        case VK_FORMAT_R16G16B16_UNORM: return "R16G16B16_UNORM";
        case VK_FORMAT_R16G16B16_SNORM: return "R16G16B16_SNORM";
        case VK_FORMAT_R16G16B16_USCALED: return "R16G16B16_USCALED";
        case VK_FORMAT_R16G16B16_SSCALED: return "R16G16B16_SSCALED";
        case VK_FORMAT_R16G16B16_UINT: return "R16G16B16_UINT";
        case VK_FORMAT_R16G16B16_SINT: return "R16G16B16_SINT";
        case VK_FORMAT_R16G16B16_SFLOAT: return "R16G16B16_SFLOAT";
        case VK_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
        case VK_FORMAT_R16G16B16A16_SNORM: return "R16G16B16A16_SNORM";
        case VK_FORMAT_R16G16B16A16_USCALED: return "R16G16B16A16_USCALED";
        case VK_FORMAT_R16G16B16A16_SSCALED: return "R16G16B16A16_SSCALED";
        case VK_FORMAT_R16G16B16A16_UINT: return "R16G16B16A16_UINT";
        case VK_FORMAT_R16G16B16A16_SINT: return "R16G16B16A16_SINT";
        case VK_FORMAT_R16G16B16A16_SFLOAT: return "R16G16B16A16_SFLOAT";
        case VK_FORMAT_R32_UINT: return "R32_UINT";
        case VK_FORMAT_R32_SINT: return "R32_SINT";
        case VK_FORMAT_R32_SFLOAT: return "R32_SFLOAT";
        case VK_FORMAT_R32G32_UINT: return "R32G32_UINT";
        case VK_FORMAT_R32G32_SINT: return "R32G32_SINT";
        case VK_FORMAT_R32G32_SFLOAT: return "R32G32_SFLOAT";
        case VK_FORMAT_R32G32B32_UINT: return "R32G32B32_UINT";
        case VK_FORMAT_R32G32B32_SINT: return "R32G32B32_SINT";
        case VK_FORMAT_R32G32B32_SFLOAT: return "R32G32B32_SFLOAT";
        case VK_FORMAT_R32G32B32A32_UINT: return "R32G32B32A32_UINT";
        case VK_FORMAT_R32G32B32A32_SINT: return "R32G32B32A32_SINT";
        case VK_FORMAT_R32G32B32A32_SFLOAT: return "R32G32B32A32_SFLOAT";
        case VK_FORMAT_R64_UINT: return "R64_UINT";
        case VK_FORMAT_R64_SINT: return "R64_SINT";
        case VK_FORMAT_R64_SFLOAT: return "R64_SFLOAT";
        case VK_FORMAT_R64G64_UINT: return "R64G64_UINT";
        case VK_FORMAT_R64G64_SINT: return "R64G64_SINT";
        case VK_FORMAT_R64G64_SFLOAT: return "R64G64_SFLOAT";
        case VK_FORMAT_R64G64B64_UINT: return "R64G64B64_UINT";
        case VK_FORMAT_R64G64B64_SINT: return "R64G64B64_SINT";
        case VK_FORMAT_R64G64B64_SFLOAT: return "R64G64B64_SFLOAT";
        case VK_FORMAT_R64G64B64A64_UINT: return "R64G64B64A64_UINT";
        case VK_FORMAT_R64G64B64A64_SINT: return "R64G64B64A64_SINT";
        case VK_FORMAT_R64G64B64A64_SFLOAT: return "R64G64B64A64_SFLOAT";
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "B10G11R11_UFLOAT_PACK32";
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: return "E5B9G9R9_UFLOAT_PACK32";
        case VK_FORMAT_D16_UNORM: return "D16_UNORM";
        case VK_FORMAT_X8_D24_UNORM_PACK32: return "X8_D24_UNORM_PACK32";
        case VK_FORMAT_D32_SFLOAT: return "D32_SFLOAT";
        case VK_FORMAT_S8_UINT: return "S8_UINT";
        case VK_FORMAT_D16_UNORM_S8_UINT: return "D16_UNORM_S8_UINT";
        case VK_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
        case VK_FORMAT_D32_SFLOAT_S8_UINT: return "D32_SFLOAT_S8_UINT";
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return "BC1_RGB_UNORM_BLOCK";
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return "BC1_RGB_SRGB_BLOCK";
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return "BC1_RGBA_UNORM_BLOCK";
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return "BC1_RGBA_SRGB_BLOCK";
        case VK_FORMAT_BC2_UNORM_BLOCK: return "BC2_UNORM_BLOCK";
        case VK_FORMAT_BC2_SRGB_BLOCK: return "BC2_SRGB_BLOCK";
        case VK_FORMAT_BC3_UNORM_BLOCK: return "BC3_UNORM_BLOCK";
        case VK_FORMAT_BC3_SRGB_BLOCK: return "BC3_SRGB_BLOCK";
        case VK_FORMAT_BC4_UNORM_BLOCK: return "BC4_UNORM_BLOCK";
        case VK_FORMAT_BC4_SNORM_BLOCK: return "BC4_SNORM_BLOCK";
        case VK_FORMAT_BC5_UNORM_BLOCK: return "BC5_UNORM_BLOCK";
        case VK_FORMAT_BC5_SNORM_BLOCK: return "BC5_SNORM_BLOCK";
        case VK_FORMAT_BC6H_UFLOAT_BLOCK: return "BC6H_UFLOAT_BLOCK";
        case VK_FORMAT_BC6H_SFLOAT_BLOCK: return "BC6H_SFLOAT_BLOCK";
        case VK_FORMAT_BC7_UNORM_BLOCK: return "BC7_UNORM_BLOCK";
        case VK_FORMAT_BC7_SRGB_BLOCK: return "BC7_SRGB_BLOCK";
        case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK: return "ETC2_R8G8B8_UNORM_BLOCK";
        case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK: return "ETC2_R8G8B8_SRGB_BLOCK";
        case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK: return "ETC2_R8G8B8A1_UNORM_BLOCK";
        case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK: return "ETC2_R8G8B8A1_SRGB_BLOCK";
        case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK: return "ETC2_R8G8B8A8_UNORM_BLOCK";
        case VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK: return "ETC2_R8G8B8A8_SRGB_BLOCK";
        case VK_FORMAT_EAC_R11_UNORM_BLOCK: return "EAC_R11_UNORM_BLOCK";
        case VK_FORMAT_EAC_R11_SNORM_BLOCK: return "EAC_R11_SNORM_BLOCK";
        case VK_FORMAT_EAC_R11G11_UNORM_BLOCK: return "EAC_R11G11_UNORM_BLOCK";
        case VK_FORMAT_EAC_R11G11_SNORM_BLOCK: return "EAC_R11G11_SNORM_BLOCK";
        case VK_FORMAT_ASTC_4x4_UNORM_BLOCK: return "ASTC_4x4_UNORM_BLOCK";
        case VK_FORMAT_ASTC_4x4_SRGB_BLOCK: return "ASTC_4x4_SRGB_BLOCK";
        case VK_FORMAT_ASTC_5x4_UNORM_BLOCK: return "ASTC_5x4_UNORM_BLOCK";
        case VK_FORMAT_ASTC_5x4_SRGB_BLOCK: return "ASTC_5x4_SRGB_BLOCK";
        case VK_FORMAT_ASTC_5x5_UNORM_BLOCK: return "ASTC_5x5_UNORM_BLOCK";
        case VK_FORMAT_ASTC_5x5_SRGB_BLOCK: return "ASTC_5x5_SRGB_BLOCK";
        case VK_FORMAT_ASTC_6x5_UNORM_BLOCK: return "ASTC_6x5_UNORM_BLOCK";
        case VK_FORMAT_ASTC_6x5_SRGB_BLOCK: return "ASTC_6x5_SRGB_BLOCK";
        case VK_FORMAT_ASTC_6x6_UNORM_BLOCK: return "ASTC_6x6_UNORM_BLOCK";
        case VK_FORMAT_ASTC_6x6_SRGB_BLOCK: return "ASTC_6x6_SRGB_BLOCK";
        case VK_FORMAT_ASTC_8x5_UNORM_BLOCK: return "ASTC_8x5_UNORM_BLOCK";
        case VK_FORMAT_ASTC_8x5_SRGB_BLOCK: return "ASTC_8x5_SRGB_BLOCK";
        case VK_FORMAT_ASTC_8x6_UNORM_BLOCK: return "ASTC_8x6_UNORM_BLOCK";
        case VK_FORMAT_ASTC_8x6_SRGB_BLOCK: return "ASTC_8x6_SRGB_BLOCK";
        case VK_FORMAT_ASTC_8x8_UNORM_BLOCK: return "ASTC_8x8_UNORM_BLOCK";
        case VK_FORMAT_ASTC_8x8_SRGB_BLOCK: return "ASTC_8x8_SRGB_BLOCK";
        case VK_FORMAT_ASTC_10x5_UNORM_BLOCK: return "ASTC_10x5_UNORM_BLOCK";
        case VK_FORMAT_ASTC_10x5_SRGB_BLOCK: return "ASTC_10x5_SRGB_BLOCK";
        case VK_FORMAT_ASTC_10x6_UNORM_BLOCK: return "ASTC_10x6_UNORM_BLOCK";
        case VK_FORMAT_ASTC_10x6_SRGB_BLOCK: return "ASTC_10x6_SRGB_BLOCK";
        case VK_FORMAT_ASTC_10x8_UNORM_BLOCK: return "ASTC_10x8_UNORM_BLOCK";
        case VK_FORMAT_ASTC_10x8_SRGB_BLOCK: return "ASTC_10x8_SRGB_BLOCK";
        case VK_FORMAT_ASTC_10x10_UNORM_BLOCK: return "ASTC_10x10_UNORM_BLOCK";
        case VK_FORMAT_ASTC_10x10_SRGB_BLOCK: return "ASTC_10x10_SRGB_BLOCK";
        case VK_FORMAT_ASTC_12x10_UNORM_BLOCK: return "ASTC_12x10_UNORM_BLOCK";
        case VK_FORMAT_ASTC_12x10_SRGB_BLOCK: return "ASTC_12x10_SRGB_BLOCK";
        case VK_FORMAT_ASTC_12x12_UNORM_BLOCK: return "ASTC_12x12_UNORM_BLOCK";
        case VK_FORMAT_ASTC_12x12_SRGB_BLOCK: return "ASTC_12x12_SRGB_BLOCK";
        case VK_FORMAT_G8B8G8R8_422_UNORM: return "G8B8G8R8_422_UNORM";
        case VK_FORMAT_B8G8R8G8_422_UNORM: return "B8G8R8G8_422_UNORM";
        case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM: return "G8_B8_R8_3PLANE_420_UNORM";
        case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM: return "G8_B8R8_2PLANE_420_UNORM";
        case VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM: return "G8_B8_R8_3PLANE_422_UNORM";
        case VK_FORMAT_G8_B8R8_2PLANE_422_UNORM: return "G8_B8R8_2PLANE_422_UNORM";
        case VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM: return "G8_B8_R8_3PLANE_444_UNORM";
        case VK_FORMAT_R10X6_UNORM_PACK16: return "R10X6_UNORM_PACK16";
        case VK_FORMAT_R10X6G10X6_UNORM_2PACK16: return "R10X6G10X6_UNORM_2PACK16";
        case VK_FORMAT_R10X6G10X6B10X6A10X6_UNORM_4PACK16: return "R10X6G10X6B10X6A10X6_UNORM_4PACK16";
        case VK_FORMAT_G10X6B10X6G10X6R10X6_422_UNORM_4PACK16: return "G10X6B10X6G10X6R10X6_422_UNORM_4PACK16";
        case VK_FORMAT_B10X6G10X6R10X6G10X6_422_UNORM_4PACK16: return "B10X6G10X6R10X6G10X6_422_UNORM_4PACK16";
        case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16: return "G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16";
        case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16: return "G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16";
        case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16: return "G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16";
        case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16: return "G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16";
        case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16: return "G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16";
        case VK_FORMAT_R12X4_UNORM_PACK16: return "R12X4_UNORM_PACK16";
        case VK_FORMAT_R12X4G12X4_UNORM_2PACK16: return "R12X4G12X4_UNORM_2PACK16";
        case VK_FORMAT_R12X4G12X4B12X4A12X4_UNORM_4PACK16: return "R12X4G12X4B12X4A12X4_UNORM_4PACK16";
        case VK_FORMAT_G12X4B12X4G12X4R12X4_422_UNORM_4PACK16: return "G12X4B12X4G12X4R12X4_422_UNORM_4PACK16";
        case VK_FORMAT_B12X4G12X4R12X4G12X4_422_UNORM_4PACK16: return "B12X4G12X4R12X4G12X4_422_UNORM_4PACK16";
        case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16: return "G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16";
        case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16: return "G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16";
        case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16: return "G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16";
        case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16: return "G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16";
        case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16: return "G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16";
        case VK_FORMAT_G16B16G16R16_422_UNORM: return "G16B16G16R16_422_UNORM";
        case VK_FORMAT_B16G16R16G16_422_UNORM: return "B16G16R16G16_422_UNORM";
        case VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM: return "G16_B16_R16_3PLANE_420_UNORM";
        case VK_FORMAT_G16_B16R16_2PLANE_420_UNORM: return "G16_B16R16_2PLANE_420_UNORM";
        case VK_FORMAT_G16_B16_R16_3PLANE_422_UNORM: return "G16_B16_R16_3PLANE_422_UNORM";
        case VK_FORMAT_G16_B16R16_2PLANE_422_UNORM: return "G16_B16R16_2PLANE_422_UNORM";
        case VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM: return "G16_B16_R16_3PLANE_444_UNORM";
        case VK_FORMAT_G8_B8R8_2PLANE_444_UNORM: return "G8_B8R8_2PLANE_444_UNORM";
        case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16: return "G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16";
        case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16: return "G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16";
        case VK_FORMAT_G16_B16R16_2PLANE_444_UNORM: return "G16_B16R16_2PLANE_444_UNORM";
        case VK_FORMAT_A4R4G4B4_UNORM_PACK16: return "A4R4G4B4_UNORM_PACK16";
        case VK_FORMAT_A4B4G4R4_UNORM_PACK16: return "A4B4G4R4_UNORM_PACK16";
        case VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK: return "ASTC_4x4_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_5x4_SFLOAT_BLOCK: return "ASTC_5x4_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_5x5_SFLOAT_BLOCK: return "ASTC_5x5_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_6x5_SFLOAT_BLOCK: return "ASTC_6x5_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_6x6_SFLOAT_BLOCK: return "ASTC_6x6_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_8x5_SFLOAT_BLOCK: return "ASTC_8x5_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_8x6_SFLOAT_BLOCK: return "ASTC_8x6_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_8x8_SFLOAT_BLOCK: return "ASTC_8x8_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_10x5_SFLOAT_BLOCK: return "ASTC_10x5_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_10x6_SFLOAT_BLOCK: return "ASTC_10x6_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_10x8_SFLOAT_BLOCK: return "ASTC_10x8_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_10x10_SFLOAT_BLOCK: return "ASTC_10x10_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_12x10_SFLOAT_BLOCK: return "ASTC_12x10_SFLOAT_BLOCK";
        case VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK: return "ASTC_12x12_SFLOAT_BLOCK";
        case VK_FORMAT_A1B5G5R5_UNORM_PACK16: return "A1B5G5R5_UNORM_PACK16";
        case VK_FORMAT_A8_UNORM: return "A8_UNORM";
        default: return "UNKNOWN";
    }
}

std::string_view format_as(VkPresentModeKHR v) noexcept {
    switch (v) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE_KHR";
        case VK_PRESENT_MODE_MAILBOX_KHR: return "MAILBOX_KHR";
        case VK_PRESENT_MODE_FIFO_KHR: return "FIFO_KHR";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED_KHR";
        case VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR: return "SHARED_DEMAND_REFRESH_KHR";
        case VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR: return "SHARED_CONTINUOUS_REFRESH_KHR";
        case VK_PRESENT_MODE_FIFO_LATEST_READY_KHR: return "FIFO_LATEST_READY_KHR";
        case VK_PRESENT_MODE_MAX_ENUM_KHR: return "UNKNOWN";
    }
    return "UNKNOWN";
}

std::string_view format_as(VkDescriptorType v) noexcept {
    switch (v) {
        case VK_DESCRIPTOR_TYPE_SAMPLER: return "SAMPLER";
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: return "COMBINED_IMAGE_SAMPLER";
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: return "SAMPLED_IMAGE";
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return "STORAGE_IMAGE";
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: return "UNIFORM_TEXEL_BUFFER";
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: return "STORAGE_TEXEL_BUFFER";
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return "UNIFORM_BUFFER";
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return "STORAGE_BUFFER";
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: return "UNIFORM_BUFFER_DYNAMIC";
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: return "STORAGE_BUFFER_DYNAMIC";
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: return "INPUT_ATTACHMENT";
        case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: return "INLINE_UNIFORM_BLOCK";
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: return "ACCELERATION_STRUCTURE_KHR";
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_NV: return "ACCELERATION_STRUCTURE_NV";
        case VK_DESCRIPTOR_TYPE_SAMPLE_WEIGHT_IMAGE_QCOM: return "SAMPLE_WEIGHT_IMAGE_QCOM";
        case VK_DESCRIPTOR_TYPE_BLOCK_MATCH_IMAGE_QCOM: return "BLOCK_MATCH_IMAGE_QCOM";
        case VK_DESCRIPTOR_TYPE_TENSOR_ARM: return "TENSOR_ARM";
        case VK_DESCRIPTOR_TYPE_MUTABLE_EXT: return "MUTABLE_EXT";
        case VK_DESCRIPTOR_TYPE_PARTITIONED_ACCELERATION_STRUCTURE_NV: return "PARTITIONED_ACCELERATION_STRUCTURE_NV";
        case VK_DESCRIPTOR_TYPE_MAX_ENUM: return "UNKNOWN";
    }
    return "UNKNOWN";
}
