#pragma once

#ifdef RADRAY_ENABLE_VULKAN

#include <concepts>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include <span>

#include <radray/enum_flags.h>
#include <radray/platform.h>
#include <radray/types.h>
#include <radray/gpu/types.h>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#include <volk.h>
#if defined(RADRAY_COMPILER_CLANG)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#elif defined(RADRAY_COMPILER_MSVC)
#pragma warning(push, 1)
#endif
#include <vk_mem_alloc.h>
#if defined(RADRAY_COMPILER_CLANG)
#pragma clang diagnostic pop
#elif defined(RADRAY_COMPILER_MSVC)
#pragma warning(pop)
#endif

namespace radray::gpu::vulkan {

VkImageCreateInfo MakeTextureImageCreateInfo(const TextureDescriptor& desc, bool allowFormatReinterpretation) noexcept;
VkImageSubresourceRange MakeExternalTextureRange(const TextureDescriptor& desc) noexcept;

struct DeviceFeaturesVulkan {
    DeviceFeaturesVulkan() noexcept;

    VkPhysicalDeviceFeatures Core{};
    VkPhysicalDeviceVulkan11Features Vulkan11{};
    VkPhysicalDeviceVulkan12Features Vulkan12{};
    VkBool32 RectangularLines{};
    VkBool32 ShaderDemoteToHelperInvocation{};

    bool SupportsNarrowQuadrilateralLines(bool strictLines) const noexcept;
};

enum class FeatureRequirementVulkan {
    Disabled,
    Optional,
    Required
};

struct FeatureRequestsVulkan {
    FeatureRequirementVulkan FullDrawIndexUint32{};
    FeatureRequirementVulkan ImageCubeArray{};
    FeatureRequirementVulkan TextureCompressionBC{};
    FeatureRequirementVulkan DepthClamp{};
    FeatureRequirementVulkan DepthBiasClamp{};
    FeatureRequirementVulkan FillModeNonSolid{};
    FeatureRequirementVulkan IndependentBlend{};
    FeatureRequirementVulkan DualSrcBlend{};
    FeatureRequirementVulkan SampleRateShading{};
    FeatureRequirementVulkan MultiDrawIndirect{};
    FeatureRequirementVulkan DrawIndirectCount{};
    FeatureRequirementVulkan DrawIndirectFirstInstance{};
    FeatureRequirementVulkan SamplerAnisotropy{};
    FeatureRequirementVulkan VertexPipelineStoresAndAtomics{};
    FeatureRequirementVulkan FragmentStoresAndAtomics{};
    FeatureRequirementVulkan ShaderStorageImageWriteWithoutFormat{};
    FeatureRequirementVulkan ShaderInt16{};
    FeatureRequirementVulkan ShaderInt64{};
    FeatureRequirementVulkan ShaderSampledImageArrayDynamicIndexing{};
    FeatureRequirementVulkan ShaderStorageBufferArrayDynamicIndexing{};
    FeatureRequirementVulkan StorageBuffer16BitAccess{};
    FeatureRequirementVulkan TimelineSemaphore{};
    FeatureRequirementVulkan SamplerMirrorClampToEdge{};
    FeatureRequirementVulkan SamplerFilterMinmax{};
    FeatureRequirementVulkan Multiview{};
    FeatureRequirementVulkan ImagelessFramebuffer{};
    FeatureRequirementVulkan SeparateDepthStencilLayouts{};
    FeatureRequirementVulkan ShaderFloat16{};
    FeatureRequirementVulkan ShaderInt8{};
    FeatureRequirementVulkan StorageBuffer8BitAccess{};
    FeatureRequirementVulkan ShaderBufferInt64Atomics{};
    FeatureRequirementVulkan ShaderSharedInt64Atomics{};
    FeatureRequirementVulkan ShaderSampledImageArrayNonUniformIndexing{};
    FeatureRequirementVulkan ShaderStorageBufferArrayNonUniformIndexing{};
    FeatureRequirementVulkan RuntimeDescriptorArray{};
    FeatureRequirementVulkan DescriptorBindingPartiallyBound{};
    FeatureRequirementVulkan DescriptorBindingVariableDescriptorCount{};
    FeatureRequirementVulkan RectangularLines{};
    FeatureRequirementVulkan ShaderDemoteToHelperInvocation{};
};

struct FeatureSelectionVulkan {
    DeviceFeaturesVulkan Enabled;
    vector<std::string_view> MissingRequired;
    vector<std::string_view> EnabledNames;
};

class FeatureChainVulkan {
public:
    explicit FeatureChainVulkan(const DeviceFeaturesVulkan& features = {}, bool queryLineRasterization = false,
                                bool queryDemoteToHelperInvocation = false) noexcept;
    FeatureChainVulkan(const FeatureChainVulkan&) = delete;
    FeatureChainVulkan& operator=(const FeatureChainVulkan&) = delete;

    DeviceFeaturesVulkan Snapshot() const noexcept;

    void ApplyTo(VkDeviceCreateInfo& createInfo) const noexcept;

    VkPhysicalDeviceFeatures2 Core{};
    VkPhysicalDeviceVulkan11Features Vulkan11{};
    VkPhysicalDeviceVulkan12Features Vulkan12{};
    VkPhysicalDeviceLineRasterizationFeaturesEXT LineRasterization{};
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT ShaderDemoteToHelperInvocation{};
};

FeatureRequestsVulkan GetRhiFeatureRequestsVulkan() noexcept;

FeatureSelectionVulkan SelectDeviceFeaturesVulkan(const DeviceFeaturesVulkan& supported, const FeatureRequestsVulkan& requested);

std::string_view GetMissingDeviceFunctionVulkan(const VolkDeviceTable& functions) noexcept;

bool AreViewFormatsCompatibleVulkan(TextureFormat image, TextureFormat view, VkImageCreateFlags flags) noexcept;

VkImageUsageFlags MapImageViewUsageVulkan(TextureViewUsage usage) noexcept;

uint32_t ResolveSwapChainImageCount(uint32_t requested, const VkSurfaceCapabilitiesKHR& capabilities) noexcept;
std::optional<VkExtent2D> ResolveSwapChainExtent(VkExtent2D requested, const VkSurfaceCapabilitiesKHR& capabilities) noexcept;
std::optional<std::string_view> GetUnsupportedGraphicsStateVulkan(const GraphicsPipelineStateDescriptor& desc, const DeviceFeaturesVulkan& features, bool conservativeRasterization, bool strictLines) noexcept;
uint32_t GetTextureCopyBytesPerPixelVulkan(TextureFormat format, TextureAspects aspects) noexcept;
bool IsBufferImageTransferSupported(const TextureDescriptor& texture, const TextureRegion2D& image, uint64_t bufferOffset,
                                    VkQueueFlags flags, VkExtent3D granularity) noexcept;
TextureFormatBlockInfo GetTextureCopyBlockInfoVulkan(TextureFormat format, TextureAspects aspects) noexcept;
bool AreAccessFlagsSupportedVulkan(VkPipelineStageFlags stages, VkAccessFlags access) noexcept;
bool ArePipelineStagesSupportedVulkan(VkPipelineStageFlags stages, VkQueueFlags queueFlags) noexcept;
VkPipelineStageFlagBits MapType(QueryPipelineStage stage) noexcept;

template <class T>
struct VulkanObjectTrait {
    static_assert(false, "unknown vulkan object type");
};

template <class T>
struct VulkanObjectTrait<T const> : VulkanObjectTrait<T> {};
template <class T>
struct VulkanObjectTrait<T volatile> : VulkanObjectTrait<T> {};
template <class T>
struct VulkanObjectTrait<T const volatile> : VulkanObjectTrait<T> {};

template <>
struct VulkanObjectTrait<VkInstance> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_INSTANCE;
};
template <>
struct VulkanObjectTrait<VkPhysicalDevice> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_PHYSICAL_DEVICE;
};
template <>
struct VulkanObjectTrait<VkDevice> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_DEVICE;
};
template <>
struct VulkanObjectTrait<VkQueue> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_QUEUE;
};
template <>
struct VulkanObjectTrait<VkSemaphore> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_SEMAPHORE;
};
template <>
struct VulkanObjectTrait<VkCommandBuffer> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_COMMAND_BUFFER;
};
template <>
struct VulkanObjectTrait<VkFence> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_FENCE;
};
template <>
struct VulkanObjectTrait<VkDeviceMemory> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_DEVICE_MEMORY;
};
template <>
struct VulkanObjectTrait<VkBuffer> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_BUFFER;
};
template <>
struct VulkanObjectTrait<VkImage> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_IMAGE;
};
template <>
struct VulkanObjectTrait<VkEvent> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_EVENT;
};
template <>
struct VulkanObjectTrait<VkQueryPool> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_QUERY_POOL;
};
template <>
struct VulkanObjectTrait<VkBufferView> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_BUFFER_VIEW;
};
template <>
struct VulkanObjectTrait<VkImageView> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_IMAGE_VIEW;
};
template <>
struct VulkanObjectTrait<VkShaderModule> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_SHADER_MODULE;
};
template <>
struct VulkanObjectTrait<VkPipelineCache> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_PIPELINE_CACHE;
};
template <>
struct VulkanObjectTrait<VkDescriptorSetLayout> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT;
};
template <>
struct VulkanObjectTrait<VkPipelineLayout> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_PIPELINE_LAYOUT;
};
template <>
struct VulkanObjectTrait<VkRenderPass> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_RENDER_PASS;
};
template <>
struct VulkanObjectTrait<VkPipeline> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_PIPELINE;
};
template <>
struct VulkanObjectTrait<VkSampler> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_SAMPLER;
};
template <>
struct VulkanObjectTrait<VkFramebuffer> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_FRAMEBUFFER;
};
template <>
struct VulkanObjectTrait<VkCommandPool> {
    static constexpr VkObjectType type = VK_OBJECT_TYPE_COMMAND_POOL;
};

template <typename T, typename TAllocator, typename TFunc, typename... Args>
requires std::invocable<TFunc, const Args&..., uint32_t*, T*> && std::is_same_v<std::invoke_result_t<TFunc, const Args&..., uint32_t*, T*>, void>
auto EnumerateVectorFromVkFunc(std::vector<T, TAllocator>& out, TFunc&& f, const Args&... args) noexcept {
    uint32_t count = 0;
    f(args..., &count, nullptr);
    out.clear();
    if (count == 0) {
        return;
    }
    out.resize(count);
    f(args..., &count, out.data());
    out.resize(count);
    return;
}

template <typename T, typename TAllocator, typename TFunc, typename... Args>
requires std::invocable<TFunc, const Args&..., uint32_t*, T*> && std::is_same_v<std::invoke_result_t<TFunc, const Args&..., uint32_t*, T*>, VkResult>
auto EnumerateVectorFromVkFunc(std::vector<T, TAllocator>& out, TFunc&& f, const Args&... args) noexcept -> VkResult {
    uint32_t count = 0;
    VkResult err;
    do {
        err = f(args..., &count, nullptr);
        if (err != VK_SUCCESS) {
            return err;
        }
        if (count == 0) {
            out.clear();
            return VK_SUCCESS;
        }
        out.resize(count);
        err = f(args..., &count, out.data());
    } while (err == VK_INCOMPLETE);
    if (err == VK_SUCCESS) out.resize(count);
    return err;
}

template <class T, class N>
void AddToHeadVulkanStruct(T& target, N& add) noexcept {
    auto t = target.pNext;
    target.pNext = &add;
    add.pNext = t;
}

uint64_t GetPhysicalDeviceMemoryAllSize(const VkPhysicalDeviceMemoryProperties& memory, VkMemoryHeapFlags heapFlags) noexcept;
bool IsValidateExtensions(std::span<const char*> required, std::span<VkExtensionProperties> available) noexcept;
bool IsValidateExtensions(std::string_view required, std::span<VkExtensionProperties> available) noexcept;
bool IsValidateLayers(std::span<const char*> required, std::span<VkLayerProperties> available) noexcept;
std::optional<VkSurfaceFormatKHR> SelectSurfaceFormat(VkPhysicalDevice gpu, VkSurfaceKHR surface, std::span<VkFormat> preferred) noexcept;

VkImageAspectFlags ImageFormatToAspectFlags(VkFormat v) noexcept;

VkAccessFlags AccessToVulkan(AccessFlags access) noexcept;
VkPipelineStageFlags PipelineStagesToVulkan(PipelineStages stages) noexcept;

VkImageLayout TextureLayoutToVulkan(TextureLayout layout, TextureFormat format, TextureAspect aspect, bool separate) noexcept;
VkImageLayout MapPixelLocalLayout(const TextureViewDescriptor& desc, TextureAspects aspects) noexcept;

VkImageLayout TextureViewUsageToLayout(TextureViewUsage v) noexcept;

VkQueueFlags MapType(QueueType v) noexcept;
VkFormat MapType(TextureFormat v) noexcept;
VkImageType MapType(TextureDimension v) noexcept;
VkSampleCountFlagBits MapSampleCount(uint32_t v) noexcept;
VkImageViewType MapViewType(TextureDimension v) noexcept;
VkAttachmentLoadOp MapType(LoadAction v) noexcept;
VkAttachmentStoreOp MapType(StoreAction v) noexcept;
VmaMemoryUsage MapType(MemoryType v) noexcept;
VkShaderStageFlags MapType(ShaderStages v) noexcept;
VkVertexInputRate MapType(VertexStepMode v) noexcept;
VkFormat MapType(VertexFormat v) noexcept;
VkPrimitiveTopology MapType(PrimitiveTopology v) noexcept;
VkPolygonMode MapType(PolygonMode v) noexcept;
VkCullModeFlags MapType(CullMode v) noexcept;
VkFrontFace MapType(FrontFace v) noexcept;
VkCompareOp MapType(CompareFunction v) noexcept;
VkStencilOpState MapType(StencilFaceState v, uint32_t readMask, uint32_t writeMask) noexcept;
VkStencilOp MapType(StencilOperation v) noexcept;
struct BlendComponentVulkan {
    VkBlendOp Op;
    VkBlendFactor Src;
    VkBlendFactor Dst;
};
BlendComponentVulkan MapType(BlendComponent v) noexcept;
VkBlendOp MapType(BlendOperation v) noexcept;
VkBlendFactor MapType(BlendFactor v) noexcept;
VkColorComponentFlags MapType(ColorWrites v) noexcept;
VkIndexType MapIndexType(uint32_t v) noexcept;
VkFilter MapTypeFilter(FilterMode v) noexcept;
VkSamplerMipmapMode MapTypeMipmapMode(FilterMode v) noexcept;
VkSamplerAddressMode MapType(AddressMode v) noexcept;

}  // namespace radray::gpu::vulkan

namespace radray {
template <>
struct is_flags<VkQueueFlagBits> : std::true_type {};
template <>
struct is_flags<VkDebugUtilsMessageTypeFlagBitsEXT> : std::true_type {};
}  // namespace radray
namespace radray::gpu::vulkan {
using VulkanQueueFlags = radray::EnumFlags<VkQueueFlagBits>;
using VulkanDebugUtilsMessageTypeFlagsEXT = radray::EnumFlags<VkDebugUtilsMessageTypeFlagBitsEXT>;
}  // namespace radray::gpu::vulkan

std::string_view format_as(VkQueueFlagBits v) noexcept;
std::string_view format_as(VkDebugUtilsMessageTypeFlagBitsEXT v) noexcept;
std::string_view format_as(VkPhysicalDeviceType v) noexcept;
std::string_view format_as(VkResult v) noexcept;
std::string_view format_as(VkFormat v) noexcept;
std::string_view format_as(VkPresentModeKHR v) noexcept;
std::string_view format_as(VkDescriptorType v) noexcept;

#endif
