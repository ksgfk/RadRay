#pragma once

#ifdef RADRAY_ENABLE_VULKAN

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <array>
#include <mutex>

#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/viewport.h>
#include <radray/allocator.h>
#include <radray/intrusive_ptr.h>
#include <radray/gpu_impl/backend/vulkan_helper.h>
#include <radray/gpu_impl/backend/vulkan_render_pass.h>
#include <radray/gpu_impl/sampler_cache.h>
#include <radray/gpu/bootstrap.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu/external_resource.h>

namespace radray::gpu::vulkan {

using DeviceFuncTable = VolkDeviceTable;

class DeviceVulkan;
class ExternalResourceVulkan;
class SwapChainExtensionVulkan;
class LowLatencyVulkan;
class QueueVulkan;
class CommandBufferVulkan;
class LegacyFenceVulkan;
class LegacySemaphoreVulkan;
class TimelineSemaphoreVulkan;
class BufferViewVulkan;
class ImageVulkan;
class ImageViewVulkan;
class PipelineLayoutVulkan;
class GraphicsPipelineVulkan;
struct NativePipelineCacheVulkan;
class ComputePipelineVulkan;
class SamplerVulkan;

struct QueueIndexInFamily {
    uint32_t Family;
    uint32_t IndexInFamily;
};

// Updates usedCounts; a partial result means the requested queue count is unavailable.
vector<QueueIndexInFamily> AllocateQueueIndicesVulkan(QueueType type, uint32_t count, std::span<const VkQueueFamilyProperties> families, std::span<uint32_t> usedCounts, std::optional<uint32_t> requiredFamily = std::nullopt);

struct ExtPropertiesVulkan {
    VkPhysicalDeviceVulkan11Properties Vulkan11{};
    VkPhysicalDeviceVulkan12Properties Vulkan12{};
    std::optional<VkPhysicalDeviceConservativeRasterizationPropertiesEXT> ConservativeRasterization;
};

class InstanceVulkanImpl final : public InstanceVulkan {
public:
    InstanceVulkanImpl(
        VkInstance instance,
        std::optional<VkAllocationCallbacks> allocCb,
        vector<string> exts,
        vector<string> layers) noexcept;

    ~InstanceVulkanImpl() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    vector<VulkanPhysicalDeviceInfo> GetPhysicalDevices() const noexcept override;
    VkPhysicalDevice GetPhysicalDeviceHandle(uint32_t index) const noexcept;

    std::optional<uint32_t> SelectHighPerformancePhysicalDevice() const noexcept override;

    bool IsValidationEnabled() const noexcept override;

    const VkAllocationCallbacks* GetAllocationCallbacks() const noexcept;

public:
    void DestroyImpl() noexcept;

    VkInstance Instance;
    bool OwnsNative{true};
    bool BorrowedDeviceActive{};
    std::optional<VkAllocationCallbacks> AllocCb;
    vector<string> Exts;
    vector<string> Layers;

    GpuLogCallback LogCallback{nullptr};
    void* LogUserData{nullptr};
    VkDebugUtilsMessengerEXT DebugMessenger{VK_NULL_HANDLE};
};

class VMA final : public GpuObject {
public:
    explicit VMA(VmaAllocator vma) noexcept;

    ~VMA() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    void DestroyImpl() noexcept;

    VmaAllocator Vma;
};

class DescriptorSetAllocatorVulkan final {
public:
    struct Page;

    struct Request {
        VkDescriptorSetLayout Layout{VK_NULL_HANDLE};
        std::span<const VkDescriptorPoolSize> DescriptorCounts;
        std::optional<uint32_t> VariableDescriptorCount{};
    };

    struct Allocation {
        Page* PagePtr{nullptr};
        VkDescriptorPool Pool{VK_NULL_HANDLE};
        VkDescriptorSet Set{VK_NULL_HANDLE};

        static constexpr Allocation Invalid() noexcept { return {}; }

        constexpr bool IsValid() const noexcept {
            return PagePtr != nullptr &&
                   Pool != VK_NULL_HANDLE &&
                   Set != VK_NULL_HANDLE;
        }
    };

    explicit DescriptorSetAllocatorVulkan(DeviceVulkan* device) noexcept;

    ~DescriptorSetAllocatorVulkan() noexcept;

    std::optional<Allocation> Allocate(Request request) noexcept;

    void Destroy(Allocation allocation) noexcept;

    void Clear() noexcept;

private:
    DeviceVulkan* _device;
    std::mutex _mutex;
    vector<unique_ptr<Page>> _pages;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t _allocations{0}, _pageCreates{0}, _failedPageAllocations{0};
#endif
};

static_assert(
    is_allocator<
        DescriptorSetAllocatorVulkan,
        DescriptorSetAllocatorVulkan::Allocation,
        DescriptorSetAllocatorVulkan::Request>,
    "DescriptorSetAllocatorVulkan is not an allocator");

class VulkanRenderPassCache;

struct RenderPassColorAttachmentDescriptor {
    TextureFormat Format{TextureFormat::UNKNOWN};
    uint32_t SampleCount{1};
    LoadAction Load{LoadAction::DontCare};
    StoreAction Store{StoreAction::Store};

    bool Resolve{false};
    friend bool operator==(const RenderPassColorAttachmentDescriptor&, const RenderPassColorAttachmentDescriptor&) noexcept = default;
};

struct RenderPassDepthStencilAttachmentDescriptor {
    TextureFormat Format{TextureFormat::UNKNOWN};
    uint32_t SampleCount{1};
    LoadAction DepthLoad{};
    StoreAction DepthStore{};
    LoadAction StencilLoad{};
    StoreAction StencilStore{};
    TextureViewUsage Usage{TextureViewUsage::DepthWrite};
    ResolveMode DepthResolve{ResolveMode::None}, StencilResolve{ResolveMode::None};

    friend bool operator==(const RenderPassDepthStencilAttachmentDescriptor&, const RenderPassDepthStencilAttachmentDescriptor&) noexcept = default;
};

struct RenderPassExecutionKeyVulkan {
    InlineVector<RenderPassColorAttachmentDescriptor, 8> ColorAttachments;
    std::optional<RenderPassDepthStencilAttachmentDescriptor> DepthStencilAttachment;
    LayoutKeyVulkan Layout{};
    static RenderPassExecutionKeyVulkan Build(const RenderPassBeginDescriptor& scope, const AttachmentSignature& signature);
    static RenderPassExecutionKeyVulkan Representative(const AttachmentSignature& signature);
    friend bool operator==(const RenderPassExecutionKeyVulkan&, const RenderPassExecutionKeyVulkan&) noexcept = default;
};

enum class FramebufferModeVulkan {
    Traditional,
    Imageless
};

struct FramebufferAttachmentVulkan {
    VkImageCreateFlags Flags{0};
    VkImageUsageFlags Usage{0};
    uint32_t Width{0}, Height{0}, Layers{0};
    friend bool operator==(const FramebufferAttachmentVulkan&, const FramebufferAttachmentVulkan&) noexcept = default;
};

struct FramebufferKeyVulkan {
    AttachmentSignature Signature;
    InlineVector<uint64_t, 8> Views;
    uint32_t Width, Height, Layers;
    InlineVector<FramebufferAttachmentVulkan, 8> Attachments;
    InlineVector<TextureFormat, 8> Formats;
    LayoutKeyVulkan Layout{};
    friend bool operator==(const FramebufferKeyVulkan&, const FramebufferKeyVulkan&) noexcept = default;
};

struct RenderPassKeyHashVulkan {
    size_t operator()(const RenderPassExecutionKeyVulkan& key) const noexcept;
};

struct FramebufferKeyHashVulkan {
    size_t operator()(const FramebufferKeyVulkan& key) const noexcept;
};

bool SupportsLayoutVulkan(VkImageLayout layout, VkImageUsageFlags usage, TextureAspects aspects, bool separate) noexcept;
VkImageUsageFlags TextureUsageFlagsVulkan(TextureUses usage) noexcept;
VkImageUsageFlags GetTextureUsageVulkan(Texture& texture) noexcept;
VkImageUsageFlags GetViewUsageVulkan(TextureView& view) noexcept;
VkImageLayout GetInputLayoutVulkan(TextureView& view) noexcept;

VkRenderPass CreateNativeRenderPassVulkan(DeviceVulkan& device, const RenderPassDescriptionVulkan& desc);
TextureViewUsage DepthViewUsageVulkan(const AttachmentReferenceVulkan& reference) noexcept;

struct NativeRenderPassVulkan final : RenderPassReservation {
    void Retain() noexcept override;
    void Release() noexcept override;

    VulkanRenderPassCache* Cache;
    RenderPassExecutionKeyVulkan Key;
    VkRenderPass Native{VK_NULL_HANDLE};
    string Name;
    uint32_t Uses{0};
    list<NativeRenderPassVulkan*>::iterator Position;
};

struct NativeFramebufferVulkan {
    void Retain() noexcept;
    void Release() noexcept;

    VulkanRenderPassCache* Cache;
    FramebufferKeyVulkan Key;
    VkFramebuffer Native{VK_NULL_HANDLE};
    string Name;
    uint32_t Uses{0};
    list<NativeFramebufferVulkan*>::iterator Position;
};

/// Owns native storage; command references count use, independently of cache residency.
class VulkanRenderPassCache {
public:
    struct Budget {
        size_t RenderPasses{256}, Framebuffers{1024};
        size_t IdleRenderPasses{128}, IdleFramebuffers{256};
    };
    explicit VulkanRenderPassCache(DeviceVulkan* device, FramebufferModeVulkan mode = FramebufferModeVulkan::Traditional) noexcept;
    ~VulkanRenderPassCache() noexcept;
    IntrusivePtr<NativeRenderPassVulkan> Acquire(const RenderPassExecutionKeyVulkan& key, std::string_view name = {});
    IntrusivePtr<NativeFramebufferVulkan> Acquire(const FramebufferKeyVulkan& key, VkRenderPass pass, std::span<const VkImageView> views, std::string_view name = {});
    std::pair<IntrusivePtr<NativeRenderPassVulkan>, IntrusivePtr<NativeFramebufferVulkan>> AcquireScope(
        const RenderPassExecutionKeyVulkan& pass, Nullable<NativeRenderPassVulkan*> reserved, const FramebufferKeyVulkan& framebuffer,
        std::span<const VkImageView> views, std::span<const uint64_t> pins, std::string_view name);
    uint64_t AllocateViewId();
    bool IsImageless() const noexcept;
    void PinViews(std::span<const uint64_t> views);
    void UnpinViews(std::span<const uint64_t> views) noexcept;
    /// Called before native view destruction; rejects outstanding command references.
    void InvalidateView(uint64_t id);
    void SetBudget(Budget budget);
    void Trim();
    void Clear();
    void AddRef(NativeRenderPassVulkan* entry) noexcept;
    void AddRef(NativeFramebufferVulkan* entry) noexcept;
    void Release(NativeRenderPassVulkan* entry) noexcept;
    void Release(NativeFramebufferVulkan* entry) noexcept;

private:
    IntrusivePtr<NativeRenderPassVulkan> AcquireLocked(const RenderPassExecutionKeyVulkan& key, std::string_view name = {});
    IntrusivePtr<NativeFramebufferVulkan> AcquireLocked(const FramebufferKeyVulkan& key, VkRenderPass pass, std::span<const VkImageView> views, std::string_view name = {});
    VkRenderPass CreatePass(const RenderPassExecutionKeyVulkan& desc);
    void ErasePass(NativeRenderPassVulkan* entry);
    void EraseFramebuffer(NativeFramebufferVulkan* entry);
    void TrimLocked();
    DeviceVulkan* _device;
    const FramebufferModeVulkan _mode;
    std::mutex _mutex;
    Budget _budget;
    uint64_t _nextViewId{1};
    unordered_map<RenderPassExecutionKeyVulkan, unique_ptr<NativeRenderPassVulkan>, RenderPassKeyHashVulkan> _passes;
    unordered_map<FramebufferKeyVulkan, unique_ptr<NativeFramebufferVulkan>, FramebufferKeyHashVulkan> _framebuffers;
    unordered_map<uint64_t, unordered_set<NativeFramebufferVulkan*>> _byView;
    unordered_map<uint64_t, uint32_t> _viewCommandUses;
    // One list node per cache entry. Changing residency must not allocate on a cache hit.
    list<NativeRenderPassVulkan*> _activePasses, _idlePasses;
    list<NativeFramebufferVulkan*> _activeFramebuffers, _idleFramebuffers;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t _passHits{0}, _passMisses{0}, _passCreates{0};
    uint64_t _framebufferHits{0}, _framebufferMisses{0}, _framebufferCreates{0};
    uint64_t _passEvictions{0}, _framebufferEvictions{0};
#endif
};

class VulkanExtensionVulkan final : public VulkanExtension {
public:
    explicit VulkanExtensionVulkan(DeviceVulkan& device) noexcept;

    Nullable<IntrusivePtr<RenderPassReservation>> PrepareRenderPass(const RenderPassBeginDescriptor& desc) noexcept override;
    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(
        CommandBuffer* command, const RenderPassBeginDescriptor& desc, RenderPassReservation& reservation) noexcept override;

    Nullable<unique_ptr<VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept override;

    bool Submit(CommandQueue* queue, const CommandQueueSubmitDescriptor& desc, const VulkanSubmitDescriptor& vulkan) noexcept override;

private:
    DeviceVulkan& _device;
};

class TiledPassExtensionVulkan final : public TiledPassExtension {
public:
    explicit TiledPassExtensionVulkan(Device& owner) noexcept;
    Nullable<shared_ptr<const TiledPassLayout>> CreateTiledPassLayout(const TiledPassLayoutDesc& desc, std::string_view name) override;

private:
    Device& _owner;
};

class DeviceVulkan final : public Device {
public:
    DeviceVulkan(
        InstanceVulkanImpl* instance,
        VkPhysicalDevice physicalDevice,
        VkDevice device) noexcept;

    ~DeviceVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    bool IsDeviceLost() const noexcept override;
    bool MarkDeviceLost(VkResult result, std::string_view operation) noexcept;
    template <class Handle, class DestroyFn>
    void DestroyNative(Handle handle, DestroyFn destroy) noexcept {
        EnsureLostDeviceDrained();
        destroy(Device, handle, GetAllocationCallbacks());
    }
    void DestroyBuffer(VkBuffer buffer, VmaAllocation allocation) noexcept;
    void DestroyImage(VkImage image, VmaAllocation allocation) noexcept;
    void ResetCommandPool(VkCommandPool pool, bool used) noexcept;
    VkResult FreeDescriptorSet(VkDescriptorPool pool, VkDescriptorSet set) noexcept;
    void FreeCommandBuffer(VkCommandPool pool, VkCommandBuffer buffer) noexcept;
    void DestroySurface(VkSurfaceKHR surface) noexcept;
#ifdef RADRAY_ENABLE_PROFILER
    void DestroyProfilerContext(void* context) noexcept;
#endif
    VkResult WaitPresentationIdle(QueueVulkan& queue) noexcept;
    VkResult WaitDeviceIdleSerialized() noexcept;
    std::mutex LostDrainMutex;
    std::atomic<bool> LostDrained{false};
    std::atomic<bool> DeviceLost{false};
    GpuBackend GetBackend() noexcept override;

    Nullable<DeviceExtension*> QueryExtension(std::string_view name) noexcept override;

    CapabilityValue QueryCapability(std::string_view name) const noexcept override;
    const GpuDeviceCapabilities& GetCapabilities() const noexcept override;
    GpuMemoryBudget QueryMemoryBudget() const noexcept override;

    TextureSupport QueryTextureSupport(const TextureSupportQuery& query) const noexcept override;
    AttachmentResolveSupport QueryAttachmentResolveSupport(TextureFormat format, uint32_t samples) const noexcept override;

    Nullable<CommandQueue*> GetCommandQueue(QueueType type, uint32_t slot) noexcept override;

    Nullable<unique_ptr<CommandAllocator>> CreateCommandAllocator(CommandQueue* queue) noexcept override;

    Nullable<unique_ptr<CommandBuffer>> CreateCommandBuffer(CommandAllocator* allocator) noexcept override;

    Nullable<unique_ptr<Fence>> CreateFence() noexcept override;

    Nullable<unique_ptr<QueryPool>> CreateQueryPool(const QueryPoolDescriptor& desc) noexcept override;

    Nullable<unique_ptr<Buffer>> CreateBuffer(const BufferDescriptor& desc) noexcept override;

    Nullable<unique_ptr<Texture>> CreateTexture(const TextureDescriptor& desc) noexcept override;

    Nullable<unique_ptr<TextureView>> CreateTextureView(const TextureViewDescriptor& desc) noexcept override;

    Nullable<unique_ptr<Shader>> CreateShader(const ShaderDescriptor& desc) noexcept override;

    Nullable<unique_ptr<BindingGroupLayout>> CreateBindingGroupLayout(const BindingGroupLayoutDescriptor& desc) noexcept override;

    Nullable<unique_ptr<PipelineLayout>> CreatePipelineLayout(const PipelineLayoutDescriptor& desc) noexcept override;

    Nullable<unique_ptr<ShaderParameterSet>> CreateShaderParameterSet(const ShaderParameterSetDescriptor& desc) noexcept override;

    Nullable<unique_ptr<GraphicsPipelineState>> CreateGraphicsPipelineState(const GraphicsPipelineStateDescriptor& desc) noexcept override;
    Nullable<unique_ptr<GraphicsPipelineState>> CreateGraphicsPipelineState(const GraphicsPipelineStateDescriptor& desc, Nullable<const SubpassTargetVulkan*> target, Nullable<std::string_view*> unsupported = nullptr) noexcept;
    VkPipeline CreateSubpassPipeline(const GraphicsPipelineStateDescriptor& desc, VkRenderPass pass, uint32_t subpass,
                                     VkShaderModule vs, VkShaderModule ps, Nullable<NativePipelineCacheVulkan*> cache) noexcept;
    Nullable<unique_ptr<PipelineCache>> CreatePipelineCache(std::span<const byte> initialData) noexcept override;

    Nullable<unique_ptr<ComputePipelineState>> CreateComputePipelineState(const ComputePipelineStateDescriptor& desc) noexcept override;

    Nullable<unique_ptr<Sampler>> CreateSampler(const SamplerDescriptor& desc) noexcept override;

    Nullable<Sampler*> GetOrCreateSampler(const SamplerDescriptor& desc) noexcept override;

public:
    Nullable<unique_ptr<LegacyFenceVulkan>> CreateLegacyFence(VkFenceCreateFlags flags) noexcept;

    Nullable<unique_ptr<LegacySemaphoreVulkan>> CreateLegacySemaphore(VkSemaphoreCreateFlags flags) noexcept;

    Nullable<unique_ptr<TimelineSemaphoreVulkan>> CreateTimelineSemaphore(uint64_t initValue) noexcept;

    Nullable<unique_ptr<BufferViewVulkan>> CreateBufferView(const VkBufferViewCreateInfo& info) noexcept;

    Nullable<unique_ptr<SamplerVulkan>> CreateSamplerInternal(const SamplerDescriptor& desc) noexcept;

    Nullable<SamplerVulkan*> GetOrCreateSamplerInternal(const SamplerDescriptor& state) noexcept;

    const VkAllocationCallbacks* GetAllocationCallbacks() const noexcept;

    void SetObjectName(std::string_view name, VkObjectType type, void* vkObject) const noexcept;
    template <class T>
    void SetObjectName(std::string_view name, T vkObject) const noexcept {
        SetObjectName(name, VulkanObjectTrait<T>::type, vkObject);
    }

    void DestroyImpl() noexcept;
    SwapChainResultCode LatencySleep(VkSwapchainKHR chain, uint64_t frameId, std::optional<uint64_t> timeoutNs = std::nullopt) noexcept;
    bool DrainLatencySleep() noexcept;
    void ResetLatencyFrameHistory() noexcept;

    InstanceVulkanImpl* Instance;
    VkPhysicalDevice PhysicalDevice;
    VkDevice Device;
    std::unique_ptr<VMA> Vma;
    bool OwnsNative{true};
    VulkanBorrowedDeviceFeatures HostFeatures{};
    uint32_t LowLatencyRevision{};
    uint32_t HostOnlyMemoryTypeBits{0};
    uint32_t UploadHeapBits{0};
    uint32_t LocalHeapBits{0};
    std::array<vector<unique_ptr<QueueVulkan>>, (size_t)QueueType::MAX_COUNT> Queues;
    DeviceFuncTable Ftb;
    Nullable<PFN_vkGetCalibratedTimestampsKHR> GetCalibratedTimestamps{nullptr};
    VkResult TimestampDomainResult{VK_SUCCESS};
    unique_ptr<VulkanRenderPassCache> RenderPassCache;
    DescriptorSetAllocatorVulkan DescriptorSetAllocator;
    std::mutex SamplerMutex;
    unordered_map<SamplerDescriptor, unique_ptr<SamplerVulkan>> SamplerCache;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t SamplerCacheHits{0}, SamplerCacheMisses{0}, SamplerCacheCreates{0};
#endif
    DeviceFeaturesVulkan SupportedFeatures;
    DeviceFeaturesVulkan EnabledFeatures;
    VkPhysicalDeviceProperties Properties;
    ExtPropertiesVulkan ExtProperties;
    GpuDeviceCapabilities Capabilities;
    bool ExternalMemory{false};
    bool ExternalSemaphore{false};
    bool HasSwapChain{false};
    bool SwapChainMaintenance{false};
    bool LowLatency{}, PresentId{}, PresentId2{};
    bool PresentWait{false};
    bool PresentWait2{false};
    bool HdrMetadata{false};

    void EnsureLostDeviceDrained() noexcept;

private:
    TextureSupport QueryImageSupport(const TextureSupportQuery& query, bool memoryless) const noexcept;
    VulkanExtensionVulkan _vulkanExtension;
    TiledPassExtensionVulkan _tiledPassExtension{*this};
    std::mutex _extensionMutex;
    unique_ptr<ExternalResourceVulkan> _externalResourceExtension;
    friend class SwapChainVulkan;
    unique_ptr<LowLatencyVulkan> _lowLatency;
    unique_ptr<SwapChainExtensionVulkan> _swapChainExtension;
};

class QueueVulkan final : public CommandQueue {
public:
    QueueVulkan(
        DeviceVulkan* device,
        VkQueue queue,
        QueueIndexInFamily family,
        QueueType type,
        VkQueueFlags queueFlags,
        VkExtent3D minImageTransferGranularity,
        uint32_t timestampValidBits = 0) noexcept;

    ~QueueVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    bool Submit(const CommandQueueSubmitDescriptor& desc) noexcept override;

    void Wait() noexcept override;

    QueueType GetQueueType() const noexcept override;
    uint32_t GetTimestampValidBits() const noexcept override;

    TimestampClockCalibrationResult GetTimestampClockCalibration() const noexcept override;

public:
    void DestroyImpl() noexcept;

    // Borrowed queues of different types may refer to the same VkQueue.
    struct SharedState {
        std::mutex Mutex;
    };
    DeviceVulkan* Device;
    shared_ptr<SharedState> Shared{make_shared<SharedState>()};
    VkQueue Queue;
    QueueIndexInFamily Family;
    QueueType Type;
    VkQueueFlags QueueFlags{0};
    VkExtent3D MinImageTransferGranularity{};
    uint32_t TimestampValidBits{0};
#ifdef RADRAY_ENABLE_PROFILER
    // Profiler GPU timestamp context for this queue; null when unavailable.
    void* ProfilerContext{nullptr};
#endif

private:
    friend class VulkanExtensionVulkan;
    bool SubmitImpl(const CommandQueueSubmitDescriptor& desc, const VulkanSubmitDescriptor& vulkan) noexcept;
};

class CommandAllocatorVulkan final : public CommandAllocator {
public:
    CommandAllocatorVulkan(
        DeviceVulkan* device,
        QueueVulkan* queue,
        VkCommandPool cmdPool) noexcept;

    ~CommandAllocatorVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void Reset() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    QueueVulkan* Queue;
    VkCommandPool CmdPool;
    vector<CommandBufferVulkan*> Children;
    bool Used{false};
    bool HasRenderScopes{false};
};

class CommandBufferVulkan final : public CommandBuffer {
public:
    CommandBufferVulkan(
        DeviceVulkan* device,
        QueueVulkan* queue,
        CommandAllocatorVulkan* cmdPool,
        VkCommandBuffer cmdBuffer) noexcept;

    ~CommandBufferVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    void Begin() noexcept override;

    void End() noexcept override;

    void ResourceBarrier(std::span<const ResourceBarrierDescriptor> barriers) noexcept override;

    void PushDebugGroup(std::string_view name) noexcept override;

    void PopDebugGroup() noexcept override;

    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(const RenderPassBeginDescriptor& desc) noexcept override;
    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(
        const RenderPassBeginDescriptor& desc, Nullable<const RenderPassInstanceVulkan*> instance,
        Nullable<NativeRenderPassVulkan*> reserved = nullptr) noexcept;

    void EndRenderPass(unique_ptr<GraphicsCommandEncoder> encoder) noexcept override;

    Nullable<unique_ptr<ComputeCommandEncoder>> BeginComputePass() noexcept override;

    void EndComputePass(unique_ptr<ComputeCommandEncoder> encoder) noexcept override;

    void CopyBufferToBuffer(Buffer* dst, uint64_t dstOffset, Buffer* src, uint64_t srcOffset, uint64_t size) noexcept override;

    void CopyBufferToTexture(Texture* dst, SubresourceRange dstRange, Buffer* src, uint64_t srcOffset) noexcept override;

    bool CopyTextureToBufferRegion(const TextureToBufferCopyDescriptor& desc) noexcept override;
    bool CopyBufferToTextureRegion(const BufferToTextureCopyDescriptor& desc) noexcept override;

    void CopyTextureToBuffer(Buffer* dst, uint64_t dstOffset, Texture* src, SubresourceRange srcRange) noexcept override;

    void CopyTextureToTexture(const TextureCopyDescriptor& desc) noexcept override;

    void ResolveTexture(const TextureResolveDescriptor& desc) noexcept override;

    void ResetQueryPool(QueryPool* pool, uint32_t firstIndex, uint32_t count) noexcept override;

    void WriteTimestamp(const QueryTimestampDescriptor& desc) noexcept override;

    void ResolveQueryData(const QueryResolveDescriptor& desc) noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
#ifdef RADRAY_ENABLE_PROFILER
    QueueVulkan* Queue;
#endif
    CommandAllocatorVulkan* CmdPool;
    VkCommandBuffer CmdBuffer;
#ifdef RADRAY_ENABLE_PROFILER
    // Keep debug groups balanced even where a timestamp needs more than one slot.
    struct ProfilerZoneStack;
    unique_ptr<ProfilerZoneStack> ProfilerZones;
    uint32_t TimestampQueryWidth{1};
#endif
    vector<IntrusivePtr<NativeRenderPassVulkan>> PassPins;
    vector<IntrusivePtr<NativeFramebufferVulkan>> FramebufferPins;
    vector<uint64_t> AttachmentViewPins;
    void ReleaseRenderScopeReferences() noexcept;
};

class SimulateCommandEncoderVulkan final : public GraphicsCommandEncoder {
public:
    SimulateCommandEncoderVulkan(
        DeviceVulkan* device,
        CommandBufferVulkan* cmdBuffer) noexcept;

    ~SimulateCommandEncoderVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    CommandBuffer* GetCommandBuffer() const noexcept override;

    bool NextSubpass() noexcept;
    bool SubpassBarrier(const SubpassDependencyVulkan& barrier) noexcept;
    shared_ptr<const RenderPassLayoutVulkan> RenderLayout;
    uint32_t SubpassIndex{};

    void SetViewport(Viewport vp) noexcept override;

    void SetScissor(Rect rect) noexcept override;

    void SetStencilReference(uint8_t reference) noexcept override;

    void BindVertexBuffers(std::span<const VertexBufferBinding> bindings) noexcept override;

    void BindIndexBuffer(IndexBufferView ibv) noexcept override;

    void BindGraphicsPipelineState(GraphicsPipelineState* pso) noexcept override;

    void BindShaderParameterSet(
        uint32_t groupIndex,
        ShaderParameterSet* set,
        std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept override;

    bool SetPushConstants(
        uint32_t pushId,
        uint32_t byteOffset,
        std::span<const byte> data) noexcept override;

    void Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) noexcept override;

    void DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) noexcept override;

    void DrawIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept override;

    void DrawIndexedIndirectCount(Buffer* argumentBuffer, uint64_t argumentOffset, Buffer* countBuffer, uint64_t countOffset, uint32_t maxDrawCount) noexcept override;
    void DrawIndexedIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    CommandBufferVulkan* CmdBuffer;
    Nullable<NativeFramebufferVulkan*> Framebuffer{nullptr};
    GraphicsPipelineVulkan* BoundPso{nullptr};
    PipelineLayoutVulkan* BoundLayout{nullptr};
};

class SimulateComputeEncoderVulkan final : public ComputeCommandEncoder {
public:
    SimulateComputeEncoderVulkan(
        DeviceVulkan* device,
        CommandBufferVulkan* cmdBuffer) noexcept;

    ~SimulateComputeEncoderVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    CommandBuffer* GetCommandBuffer() const noexcept override;

    void BindComputePipelineState(ComputePipelineState* pso) noexcept override;

    void BindShaderParameterSet(uint32_t groupIndex, ShaderParameterSet* set, std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept override;

    bool SetPushConstants(uint32_t pushId, uint32_t byteOffset, std::span<const byte> data) noexcept override;

    void Dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) noexcept override;

    void DispatchIndirect(Buffer* argumentBuffer, uint64_t argumentOffset) noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    CommandBufferVulkan* CmdBuffer;
    ComputePipelineVulkan* BoundPso{nullptr};
    PipelineLayoutVulkan* BoundLayout{nullptr};
};

class LegacyFenceVulkan final : public GpuObject {
public:
    LegacyFenceVulkan(
        DeviceVulkan* device,
        VkFence fence) noexcept;

    ~LegacyFenceVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void Wait() noexcept;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkFence Fence;
};

class LegacySemaphoreVulkan final : public GpuObject {
public:
    LegacySemaphoreVulkan(
        DeviceVulkan* device,
        VkSemaphore semaphore) noexcept;

    ~LegacySemaphoreVulkan() noexcept;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkSemaphore Semaphore;
};

class FenceVulkan final : public Fence {
public:
    FenceVulkan(
        DeviceVulkan* device,
        unique_ptr<TimelineSemaphoreVulkan> timelineSemaphore) noexcept;

    ~FenceVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    bool Signal(uint64_t value) noexcept override;
    uint64_t GetCompletedValue() const noexcept override;

    void Wait(uint64_t value) noexcept override;

    FenceStatus WaitForStatus(uint64_t value, uint64_t timeoutNs) noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    unique_ptr<TimelineSemaphoreVulkan> Fence;
    std::optional<ExternalFenceInfo> ExternalInfo;
    OwnedExternalHandle ExternalHandle;
};

class TimelineSemaphoreVulkan final : public GpuObject {
public:
    TimelineSemaphoreVulkan(
        DeviceVulkan* device,
        VkSemaphore semaphore) noexcept;

    ~TimelineSemaphoreVulkan() noexcept;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    bool Signal(uint64_t value) noexcept;
    uint64_t GetCompletedValue() const noexcept;
    mutable std::atomic<uint64_t> LastCompletedValue{0};

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkSemaphore Semaphore;
};

class SurfaceVulkan final : public GpuObject {
public:
    SurfaceVulkan(
        DeviceVulkan* device,
        VkSurfaceKHR surface) noexcept;

    ~SurfaceVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkSurfaceKHR Surface;
};

class QueryPoolVulkan final : public QueryPool {
public:
    QueryPoolVulkan(
        DeviceVulkan* device,
        VkQueryPool pool,
        QueryType type,
        uint32_t count) noexcept;
    ~QueryPoolVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    QueryType GetType() const noexcept override;

    uint32_t GetCount() const noexcept override;

    TimestampQueryCalibration GetTimestampCalibration(CommandQueue* queue) const noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkQueryPool Pool{VK_NULL_HANDLE};
    QueryType Type;
    uint32_t Count;
};

class BufferVulkan final : public Buffer {
public:
    uint64_t GetBindingIdentity() const noexcept override;
    BufferVulkan(
        DeviceVulkan* device,
        VkBuffer buffer,
        VmaAllocation allocation,
        VmaAllocationInfo allocInfo) noexcept;

    ~BufferVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    BufferMemoryProperties GetMemoryProperties() const noexcept override;
    Nullable<void*> GetMappedData() noexcept override;

    bool FlushMappedRange(BufferRange range) noexcept override;

    bool InvalidateMappedRange(BufferRange range) noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    BufferDescriptor GetDesc() const noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkBuffer Buffer;
    VmaAllocation Allocation;
    VmaAllocationInfo AllocInfo;
    VkDeviceSize ReqSize;
    string Name;
    uint64_t ReqSizeLogical{0};
    BufferMemoryProperties Properties{};
    MemoryType Memory{};
    BufferUses Usage{BufferUse::UNKNOWN};
    ResourceHints Hints{};
    std::optional<ExternalBufferInfo> ExternalInfo;
    OwnedExternalHandle ExternalHandle;
};

class BufferViewVulkan final : public GpuObject {
public:
    BufferViewVulkan(
        DeviceVulkan* device,
        VkBufferView view) noexcept;

    ~BufferViewVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkBufferView BufferView;
};

class ImageVulkan final : public Texture {
public:
    ImageVulkan(
        DeviceVulkan* device,
        VkImage image,
        VmaAllocation allocation,
        VmaAllocationInfo allocInfo) noexcept;

    ~ImageVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    TextureDescriptor GetDesc() const noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkImage Image;
    VmaAllocation Allocation;
    VmaAllocationInfo AllocInfo;
    string Name;
    VkFormat RawFormat;
    TextureDimension Dim{TextureDimension::UNKNOWN};
    uint32_t Width{0};
    uint32_t Height{0};
    uint32_t DepthOrArraySize{0};
    uint32_t MipLevels{0};
    uint32_t SampleCount{0};
    TextureFormat Format{TextureFormat::UNKNOWN};
    MemoryType Memory{MemoryType::DeviceLocal};
    TextureUses Usage{TextureUse::UNKNOWN};
    ResourceHints Hints{ResourceHint::None};
    bool IsSwapchainImage{false};
    VkImageCreateFlags CreateFlags{0};
    VkImageUsageFlags NativeUsage{0};
    std::optional<ExternalTextureInfo> ExternalInfo;
    OwnedExternalHandle ExternalHandle;
};

class ImageViewVulkan final : public TextureView {
public:
    uint64_t GetBindingIdentity() const noexcept override;
    ImageViewVulkan(
        DeviceVulkan* device,
        ImageVulkan* image,
        VkImageView view) noexcept;

    ~ImageViewVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    TextureViewDescriptor GetDesc() const noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    ImageVulkan* Image;
    VkImageView ImageView;
    uint64_t ViewId{0};
    TextureViewDescriptor Mdesc;
    SubresourceRange NativeRange{};
    VkFormat RawFormat{VK_FORMAT_UNDEFINED};
    VkImageUsageFlags NativeUsage{0};
    // Immutable descriptor layout for this input view, independent of the image's boundary state.
    VkImageLayout InputLayout{VK_IMAGE_LAYOUT_UNDEFINED};
};

struct ShaderParameterSetLayoutEntryVulkan {
    uint32_t BindingId{0};
    uint32_t Binding{0};
    BindingKind LogicalKind{BindingKind::CBuffer};
    VulkanBufferDescriptorPlacement Placement{VulkanBufferDescriptorPlacement::Regular};
    uint32_t Count{0};
    BindingFlags Flags{BindingFlag::None};
    VkDescriptorType DescriptorType{VK_DESCRIPTOR_TYPE_MAX_ENUM};
    size_t TexelBufferViewOffset{0};
};
class BindingGroupLayoutVulkan final : public BindingGroupLayout {
public:
    ~BindingGroupLayoutVulkan() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    BindingGroupLayoutDescriptor GetDesc() const noexcept override;
    DeviceVulkan* Device{nullptr};
    VkDescriptorSetLayout Layout{VK_NULL_HANDLE};
    uint32_t Set{0};
    vector<BindingDescriptor> Bindings;
    vector<ShaderParameterSetLayoutEntryVulkan> Entries;
    vector<uint32_t> DynamicOrder;
    vector<VkDescriptorPoolSize> PoolSizes;
    size_t TexelViewCount{};
    bool HasVariableCount{false};
    uint32_t VariableMaxCount{0};
    VkDescriptorType VariableDescriptorType{VK_DESCRIPTOR_TYPE_MAX_ENUM};
};
class PipelineLayoutVulkan final : public PipelineLayout {
public:
    explicit PipelineLayoutVulkan(DeviceVulkan* device) noexcept;
    VkPipelineLayout GetNative() const noexcept;
    ~PipelineLayoutVulkan() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    PipelineLayoutDescriptor GetDesc() const noexcept override;
    void DestroyImpl() noexcept;
    DeviceVulkan* Device;
    VkPipelineLayout Layout{VK_NULL_HANDLE};
    VkDescriptorSetLayout EmptySetLayout{VK_NULL_HANDLE};
    vector<PipelineLayoutGroupDescriptor> Groups;
    vector<PushConstantDescriptor> Pushes;
};

class ShaderParameterSetVulkan final : public ShaderParameterSet {
public:
    ShaderParameterSetVulkan() noexcept = default;
    ~ShaderParameterSetVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    bool Set(
        uint32_t bindingId,
        uint32_t arrayElement,
        ShaderParameterValue value) noexcept override;

    bool FlushWrites() noexcept override;

    void ResetBindingsForReuse() noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device{nullptr};
    BindingGroupLayoutVulkan* Layout{nullptr};
    uint32_t VariableDescriptorCount{0};
    DescriptorSetAllocatorVulkan::Allocation Allocation;
    // 仅持有 typed buffer descriptor 引用的原生 view；普通 buffer、texture、sampler 不占此数组。
    struct PendingWrite {
        VkWriteDescriptorSet Write;
        VkDescriptorBufferInfo Buffer;
        VkDescriptorImageInfo Image;
        VkBufferView Texel;
        size_t ViewIndex;
        unique_ptr<BufferViewVulkan> Owner;
    };
    vector<PendingWrite> Pending;
    // Only allocated for sets containing input attachments.
    vector<unique_ptr<BufferViewVulkan>> TexelBufferViews;
};

struct NativePipelineCacheVulkan {
    NativePipelineCacheVulkan(DeviceVulkan& device, VkPipelineCache cache) noexcept;
    ~NativePipelineCacheVulkan() noexcept;
    DeviceVulkan& Device;
    VkPipelineCache Cache;
    mutable std::mutex Mutex;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t GraphicsPipelineCalls{}, ComputePipelineCalls{};
#endif
};

class PipelineCacheVulkan final : public PipelineCache {
public:
    PipelineCacheVulkan(DeviceVulkan& device, VkPipelineCache cache) noexcept;
    ~PipelineCacheVulkan() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    vector<byte> GetData() const noexcept override;

    shared_ptr<NativePipelineCacheVulkan> Native;
};

class GraphicsPipelineVulkan final : public GraphicsPipelineState {
public:
    GraphicsPipelineVulkan(
        DeviceVulkan* device,
        PipelineLayoutVulkan* layout,
        VkPipeline pipeline) noexcept;

    ~GraphicsPipelineVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    Nullable<PipelineLayout*> GetLayout() const noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    PipelineLayoutVulkan* Layout;
    VkPipeline Pipeline;
};

class ComputePipelineVulkan final : public ComputePipelineState {
public:
    ComputePipelineVulkan(
        DeviceVulkan* device,
        PipelineLayoutVulkan* layout,
        VkPipeline pipeline) noexcept;

    ~ComputePipelineVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    Nullable<PipelineLayout*> GetLayout() const noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    PipelineLayoutVulkan* Layout;
    VkPipeline Pipeline;
};

class ShaderModuleVulkan final : public Shader {
public:
    ShaderModuleVulkan(
        DeviceVulkan* device,
        VkShaderModule shaderModule,
        ShaderStages stages) noexcept;

    ~ShaderModuleVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    ShaderStages GetStages() const noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkShaderModule ShaderModule;
    ShaderStages Stages{ShaderStage::UNKNOWN};
};

class SamplerVulkan final : public Sampler {
public:
    uint64_t GetBindingIdentity() const noexcept override;
    SamplerVulkan(
        DeviceVulkan* device,
        VkSampler sampler) noexcept;
    ~SamplerVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* Device;
    VkSampler Sampler;
};

Nullable<shared_ptr<DeviceVulkan>> CreateDeviceVulkan(const VulkanDeviceDescriptor& desc, const FeatureRequestsVulkan& requestedFeatures = GetRhiFeatureRequestsVulkan());

Nullable<InstanceVulkanImpl*> InitVulkanEnvImpl(const VulkanInstanceDescriptor& desc);
Nullable<InstanceVulkanImpl*> BorrowVulkanEnvImpl(const VulkanBorrowedInstanceDescriptor& desc);
Nullable<shared_ptr<DeviceVulkan>> BorrowDeviceVulkan(const VulkanBorrowedDeviceDescriptor& desc);

void ShutdownVulkanEnvImpl() noexcept;

constexpr auto CastVkObject(CommandQueue* p) noexcept { return static_cast<QueueVulkan*>(p); }
constexpr auto CastVkObject(CommandAllocator* p) noexcept { return static_cast<CommandAllocatorVulkan*>(p); }
constexpr auto CastVkObject(CommandBuffer* p) noexcept { return static_cast<CommandBufferVulkan*>(p); }
constexpr auto CastVkObject(Fence* p) noexcept { return static_cast<FenceVulkan*>(p); }
constexpr auto CastVkObject(Buffer* p) noexcept { return static_cast<BufferVulkan*>(p); }
constexpr auto CastVkObject(Texture* p) noexcept { return static_cast<ImageVulkan*>(p); }
constexpr auto CastVkObject(TextureView* p) noexcept { return static_cast<ImageViewVulkan*>(p); }
constexpr auto CastVkObject(Sampler* p) noexcept { return static_cast<SamplerVulkan*>(p); }
constexpr auto CastVkObject(Shader* p) noexcept { return static_cast<ShaderModuleVulkan*>(p); }
constexpr auto CastVkObject(BindingGroupLayout* p) noexcept { return static_cast<BindingGroupLayoutVulkan*>(p); }
constexpr auto CastVkObject(PipelineLayout* p) noexcept { return static_cast<PipelineLayoutVulkan*>(p); }
constexpr auto CastVkObject(ShaderParameterSet* p) noexcept { return static_cast<ShaderParameterSetVulkan*>(p); }
constexpr auto CastVkObject(GraphicsPipelineState* p) noexcept { return static_cast<GraphicsPipelineVulkan*>(p); }
constexpr auto CastVkObject(ComputePipelineState* p) noexcept { return static_cast<ComputePipelineVulkan*>(p); }
constexpr auto CastVkObject(QueryPool* p) noexcept { return static_cast<QueryPoolVulkan*>(p); }

}  // namespace radray::gpu::vulkan

#endif
