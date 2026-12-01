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
#include <radray/gpu_impl/sampler_cache.h>
#include <radray/gpu/types.h>
#include <radray/gpu/external_resource.h>

namespace radray::gpu::vulkan {

using DeviceFuncTable = VolkDeviceTable;

class DeviceVulkan;
class QueueVulkan;
class CommandBufferVulkan;
class LegacyFenceVulkan;
class LegacySemaphoreVulkan;
class TimelineSemaphoreVulkan;
class BufferViewVulkan;
class ImageVulkan;
class PipelineLayoutVulkan;
class GraphicsPipelineVulkan;
class ComputePipelineVulkan;
class SamplerVulkan;

struct QueueIndexInFamily {
    uint32_t Family;
    uint32_t IndexInFamily;
};

// Updates usedCounts; a partial result means the requested queue count is unavailable.
vector<QueueIndexInFamily> AllocateQueueIndicesVulkan(QueueType type, uint32_t count, std::span<const VkQueueFamilyProperties> families, std::span<uint32_t> usedCounts);

struct ExtPropertiesVulkan {
    VkPhysicalDeviceVulkan11Properties Vulkan11{};
    VkPhysicalDeviceVulkan12Properties Vulkan12{};
    std::optional<VkPhysicalDeviceConservativeRasterizationPropertiesEXT> conservativeRasterization;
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

    std::optional<uint32_t> SelectHighPerformancePhysicalDevice() const noexcept override;

    bool IsValidationEnabled() const noexcept override;

    const VkAllocationCallbacks* GetAllocationCallbacks() const noexcept;

public:
    void DestroyImpl() noexcept;

    VkInstance _instance;
    std::optional<VkAllocationCallbacks> _allocCb;
    vector<string> _exts;
    vector<string> _layers;

    GpuLogCallback _logCallback{nullptr};
    void* _logUserData{nullptr};
    VkDebugUtilsMessengerEXT _debugMessenger{VK_NULL_HANDLE};
};

class VMA final : public GpuObject {
public:
    explicit VMA(VmaAllocator alloc) noexcept;

    ~VMA() noexcept override;

    GpuObjectTags GetTag() const noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    void DestroyImpl() noexcept;

    VmaAllocator _vma;
};

class DescriptorSetAllocatorVulkan final {
public:
    struct Page;

    struct Request {
        VkDescriptorSetLayout Layout{VK_NULL_HANDLE};
        std::span<const VkDescriptorPoolSize> DescriptorCounts;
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
    vector<RenderPassColorAttachmentDescriptor> ColorAttachments;
    std::optional<RenderPassDepthStencilAttachmentDescriptor> DepthStencilAttachment;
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
    vector<uint64_t> Views;
    uint32_t Width, Height, Layers;
    vector<FramebufferAttachmentVulkan> Attachments;
    vector<TextureFormat> Formats;
    friend bool operator==(const FramebufferKeyVulkan&, const FramebufferKeyVulkan&) noexcept = default;
};

struct RenderPassKeyHashVulkan {
    size_t operator()(const RenderPassExecutionKeyVulkan& key) const noexcept;
};

struct FramebufferKeyHashVulkan {
    size_t operator()(const FramebufferKeyVulkan& key) const noexcept;
};

struct NativeRenderPassVulkan {
    void Retain() noexcept;
    void Release() noexcept;

    VulkanRenderPassCache* Cache;
    RenderPassExecutionKeyVulkan Key;
    VkRenderPass Native{VK_NULL_HANDLE};
    string Name;
    uint32_t Uses{0};
    std::optional<list<NativeRenderPassVulkan*>::iterator> Idle;
};

struct NativeFramebufferVulkan {
    void Retain() noexcept;
    void Release() noexcept;

    VulkanRenderPassCache* Cache;
    FramebufferKeyVulkan Key;
    VkFramebuffer Native{VK_NULL_HANDLE};
    string Name;
    uint32_t Uses{0};
    std::optional<list<NativeFramebufferVulkan*>::iterator> Idle;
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
    VkRenderPass CreatePass(const RenderPassExecutionKeyVulkan& key);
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
    list<NativeRenderPassVulkan*> _idlePasses;
    list<NativeFramebufferVulkan*> _idleFramebuffers;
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
        destroy(_device, handle, GetAllocationCallbacks());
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
    std::mutex _lostDrainMutex;
    std::atomic<bool> _lostDrained{false};
    std::atomic<bool> _deviceLost{false};
    GpuBackend GetBackend() noexcept override;

    Nullable<unique_ptr<ExternalResourceExtension>> CreateExternalResourceExtension() noexcept override;

    const GpuDeviceCapabilities& GetCapabilities() const noexcept override;
    GpuMemoryBudget QueryMemoryBudget() const noexcept override;

    TextureSupport QueryTextureSupport(const TextureSupportQuery& query) const noexcept override;
    AttachmentResolveSupport QueryAttachmentResolveSupport(TextureFormat format, uint32_t samples) const noexcept override;

    Nullable<CommandQueue*> GetCommandQueue(QueueType type, uint32_t slot) noexcept override;

    Nullable<unique_ptr<CommandAllocator>> CreateCommandAllocator(CommandQueue* queue) noexcept override;

    Nullable<unique_ptr<CommandBuffer>> CreateCommandBuffer(CommandAllocator* allocator) noexcept override;

    Nullable<unique_ptr<Fence>> CreateFence() noexcept override;

    Nullable<unique_ptr<QueryPool>> CreateQueryPool(const QueryPoolDescriptor& desc) noexcept override;

    Nullable<unique_ptr<SwapChain>> CreateSwapChain(const SwapChainDescriptor& desc) noexcept override;

    Nullable<unique_ptr<Buffer>> CreateBuffer(const BufferDescriptor& desc) noexcept override;

    Nullable<unique_ptr<Texture>> CreateTexture(const TextureDescriptor& desc) noexcept override;

    Nullable<unique_ptr<TextureView>> CreateTextureView(const TextureViewDescriptor& desc) noexcept override;

    std::pair<bool, string> ValidateTextureView(const TextureViewDescriptor& desc) const;

    Nullable<unique_ptr<Shader>> CreateShader(const ShaderDescriptor& desc) noexcept override;

    Nullable<unique_ptr<BindingGroupLayout>> CreateBindingGroupLayout(const BindingGroupLayoutDescriptor& desc) noexcept override;

    Nullable<unique_ptr<PipelineLayout>> CreatePipelineLayout(const PipelineLayoutDescriptor& desc) noexcept override;

    Nullable<unique_ptr<ShaderParameterSet>> CreateShaderParameterSet(const ShaderParameterSetDescriptor& desc) noexcept override;

    Nullable<unique_ptr<GraphicsPipelineState>> CreateGraphicsPipelineState(const GraphicsPipelineStateDescriptor& desc) noexcept override;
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

    Nullable<SamplerVulkan*> GetOrCreateSamplerInternal(const SamplerDescriptor& desc) noexcept;

    const VkAllocationCallbacks* GetAllocationCallbacks() const noexcept;

    void SetObjectName(std::string_view name, VkObjectType type, void* vkObject) const noexcept;
    template <class T>
    void SetObjectName(std::string_view name, T vkObject) const noexcept {
        SetObjectName(name, VulkanObjectTrait<T>::type, vkObject);
    }

    void DestroyImpl() noexcept;

    InstanceVulkanImpl* _instance;
    VkPhysicalDevice _physicalDevice;
    VkDevice _device;
    std::unique_ptr<VMA> _vma;
    uint32_t _hostOnlyMemoryTypeBits{0};
    uint32_t _uploadHeapBits{0};
    uint32_t _localHeapBits{0};
    std::array<vector<unique_ptr<QueueVulkan>>, (size_t)QueueType::MAX_COUNT> _queues;
    DeviceFuncTable _ftb;
    unique_ptr<VulkanRenderPassCache> _renderPassCache;
    DescriptorSetAllocatorVulkan _descriptorSetAllocator;
    std::mutex _samplerMutex;
    unordered_map<SamplerDescriptor, unique_ptr<SamplerVulkan>> _samplerCache;
    DeviceFeaturesVulkan _supportedFeatures;
    DeviceFeaturesVulkan _enabledFeatures;
    VkPhysicalDeviceProperties _properties;
    ExtPropertiesVulkan _extProperties;
    GpuDeviceCapabilities _capabilities;
    bool _externalMemory{false};
    bool _externalSemaphore{false};

private:
    void EnsureLostDeviceDrained() noexcept;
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

    DeviceVulkan* _device;
    std::mutex _mutex;
    VkQueue _queue;
    QueueIndexInFamily _family;
    QueueType _type;
    VkQueueFlags _queueFlags{0};
    VkExtent3D _minImageTransferGranularity{};
    uint32_t _timestampValidBits{0};
#ifdef RADRAY_ENABLE_PROFILER
    // Profiler GPU timestamp context for this queue; null when unavailable.
    void* _profilerContext{nullptr};
#endif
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

    DeviceVulkan* _device;
    QueueVulkan* _queue;
    VkCommandPool _cmdPool;
    vector<CommandBufferVulkan*> _children;
    bool _used{false};
    bool _hasRenderScopes{false};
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

    DeviceVulkan* _device;
#ifdef RADRAY_ENABLE_PROFILER
    QueueVulkan* _queue;
#endif
    CommandAllocatorVulkan* _cmdPool;
    VkCommandBuffer _cmdBuffer;
#ifdef RADRAY_ENABLE_PROFILER
    // Profiler GPU zones opened by PushDebugGroup; timestamps are legal inside Vulkan render passes,
    // so every debug group maps to one zone.
    struct ProfilerZoneStack;
    unique_ptr<ProfilerZoneStack> _profilerZones;
#endif
    vector<IntrusivePtr<NativeRenderPassVulkan>> _passPins;
    vector<IntrusivePtr<NativeFramebufferVulkan>> _framebufferPins;
    vector<uint64_t> _attachmentViewPins;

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

    void DrawIndexedIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* _device;
    CommandBufferVulkan* _cmdBuffer;
    Nullable<NativeFramebufferVulkan*> _framebuffer{nullptr};
    GraphicsPipelineVulkan* _boundPso{nullptr};
    PipelineLayoutVulkan* _boundLayout{nullptr};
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

    DeviceVulkan* _device;
    CommandBufferVulkan* _cmdBuffer;
    ComputePipelineVulkan* _boundPso{nullptr};
    PipelineLayoutVulkan* _boundLayout{nullptr};
};

class LegacyFenceVulkan final : public GpuObject {
public:
    LegacyFenceVulkan(
        DeviceVulkan* device,
        VkFence fence) noexcept;

    ~LegacyFenceVulkan() noexcept override;

    GpuObjectTags GetTag() const noexcept final;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void Wait() noexcept;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* _device;
    VkFence _fence;
};

class LegacySemaphoreVulkan final : public GpuObject {
public:
    LegacySemaphoreVulkan(
        DeviceVulkan* device,
        VkSemaphore semaphore) noexcept;

    ~LegacySemaphoreVulkan() noexcept;

    GpuObjectTags GetTag() const noexcept final;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* _device;
    VkSemaphore _semaphore;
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

    DeviceVulkan* _device;
    unique_ptr<TimelineSemaphoreVulkan> _fence;
    std::optional<ExternalFenceInfo> _externalInfo;
    OwnedExternalHandle _externalHandle;
};

class TimelineSemaphoreVulkan final : public GpuObject {
public:
    TimelineSemaphoreVulkan(
        DeviceVulkan* device,
        VkSemaphore semaphore) noexcept;

    ~TimelineSemaphoreVulkan() noexcept;

    GpuObjectTags GetTag() const noexcept final;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    bool Signal(uint64_t value) noexcept;
    uint64_t GetCompletedValue() const noexcept;
    mutable std::atomic<uint64_t> _lastCompletedValue{0};

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* _device;
    VkSemaphore _semaphore;
};

class SurfaceVulkan final : public GpuObject {
public:
    SurfaceVulkan(
        DeviceVulkan* device,
        VkSurfaceKHR surface) noexcept;

    ~SurfaceVulkan() noexcept override;

    GpuObjectTags GetTag() const noexcept final;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* _device;
    VkSurfaceKHR _surface;
};

class SwapChainSyncObjectVulkan final : public SwapChainSyncObject {
public:
    explicit SwapChainSyncObjectVulkan(unique_ptr<LegacySemaphoreVulkan> semaphore) noexcept;

    ~SwapChainSyncObjectVulkan() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    unique_ptr<LegacySemaphoreVulkan> _semaphore{nullptr};
};

// Tracks one surface's serially replaced swapchains on one present queue.
class SwapChainRetirementVulkan {
public:
    uint64_t BeginGeneration();
    void Acquire(uint64_t generation) noexcept;
    void CompleteAcquire(uint64_t generation, bool provesSuccessfulPresent) noexcept;
    void QueuePresent(uint64_t generation) noexcept;
    // The caller has completed all application GPU uses of this generation.
    void Retire(uint64_t generation) noexcept;
    vector<uint64_t> Collect();
    void Clear() noexcept;

private:
    struct Generation {
        uint64_t Id;
        size_t PendingAcquires{0};
        bool Presented{false};
        bool Retired{false};
    };
    Generation& Find(uint64_t generation) noexcept;
    vector<Generation> _generations;
    uint64_t _nextGeneration{0};
    uint64_t _completedPresentGeneration{0};
};

/// 同 image 的后续 acquire fence 完成后回收上一轮 acquire 信号量。
/// Present 信号量按 image 保存；退休代必须等后继代的呈现完成证明。
class SwapChainVulkan final : public SwapChain {
public:
    SwapChainVulkan(
        DeviceVulkan* device,
        QueueVulkan* queue,
        unique_ptr<SurfaceVulkan> surface,
        VkSwapchainKHR swapchain,
        const SwapChainDescriptor& desc) noexcept;

    ~SwapChainVulkan() noexcept;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    SwapChainAcquireResult AcquireNext(uint64_t timeoutMs) noexcept override;

    SwapChainPresentResult Present(SwapChainFrame frame) noexcept override;

    SwapChainPresentResult DiscardAcquiredFrame(SwapChainFrame frame) noexcept override;

    bool Recreate(uint32_t width, uint32_t height, TextureFormat format, PresentMode presentMode) noexcept override;

    uint32_t GetBackBufferCount() const noexcept override;

    SwapChainDescriptor GetDesc() const noexcept override;

public:
    void DestroyImpl() noexcept;
    Nullable<unique_ptr<SwapChainSyncObjectVulkan>> AcquireSyncObjectFromPool() noexcept;
    void RecycleSyncObject(unique_ptr<SwapChainSyncObjectVulkan> syncObject) noexcept;
    Nullable<unique_ptr<LegacyFenceVulkan>> AcquireFenceFromPool() noexcept;
    void CollectRetired() noexcept;
    void DrainAndClear() noexcept;
    void RecordFailure(VkResult result) noexcept;

    class Frame {
    public:
        unique_ptr<ImageVulkan> image;
        unique_ptr<SwapChainSyncObjectVulkan> acquireSyncObject;
        unique_ptr<SwapChainSyncObjectVulkan> readyToPresent;
        bool successfulPresent{false};
    };

    struct PendingAcquire {
        uint64_t Generation;
        unique_ptr<LegacyFenceVulkan> Fence;
        unique_ptr<SwapChainSyncObjectVulkan> PreviousAcquire;
        bool ProvesSuccessfulPresent;
    };

    struct RetiredGeneration {
        uint64_t Generation;
        VkSwapchainKHR Swapchain;
        vector<Frame> Frames;
    };

    class OutstandingAcquire {
    public:
        uint32_t imageIndex{std::numeric_limits<uint32_t>::max()};
        SwapChainSyncObjectVulkan* waitToDraw{nullptr};
        SwapChainSyncObjectVulkan* readyToPresent{nullptr};

        bool IsValid() const noexcept;

        void Reset() noexcept;
    };

    DeviceVulkan* _device;
    QueueVulkan* _queue;
    unique_ptr<SurfaceVulkan> _surface;
    VkSwapchainKHR _swapchain;
    NativeSurfaceHandle _nativeSurface;
    vector<Frame> _frames;
    vector<unique_ptr<SwapChainSyncObjectVulkan>> _recycledSyncObjects;
    vector<unique_ptr<LegacyFenceVulkan>> _recycledAcquireFences;
    vector<PendingAcquire> _pendingAcquires;
    vector<RetiredGeneration> _retiredGenerations;
    unique_ptr<SwapChainRetirementVulkan> _retirement;
    uint64_t _generation{0};
    VkResult _terminalResult{VK_SUCCESS};
    bool _requiresRecreate{false};
    OutstandingAcquire _outstandingAcquire{};
    uint64_t _outstandingFrameToken{0};
    uint32_t _width{0};
    uint32_t _height{0};
    uint32_t _backBufferCount{0};
    TextureFormat _reqFormat{TextureFormat::UNKNOWN};
    PresentMode _mode{PresentMode::FIFO};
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

    DeviceVulkan* _device;
    VkQueryPool _pool{VK_NULL_HANDLE};
    QueryType _type;
    uint32_t _count;
};

class BufferVulkan final : public Buffer {
public:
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

    DeviceVulkan* _device;
    VkBuffer _buffer;
    VmaAllocation _allocation;
    VmaAllocationInfo _allocInfo;
    VkDeviceSize _reqSize;
    string _name;
    uint64_t _reqSizeLogical{0};
    BufferMemoryProperties _properties{};
    MemoryType _memory{};
    BufferUses _usage{BufferUse::UNKNOWN};
    ResourceHints _hints{};
    std::optional<ExternalBufferInfo> _externalInfo;
    OwnedExternalHandle _externalHandle;
};

class BufferViewVulkan final : public GpuObject {
public:
    BufferViewVulkan(
        DeviceVulkan* device,
        VkBufferView view) noexcept;

    ~BufferViewVulkan() noexcept override;

    GpuObjectTags GetTag() const noexcept final;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* _device;
    VkBufferView _bufferView;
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

    DeviceVulkan* _device;
    VkImage _image;
    VmaAllocation _allocation;
    VmaAllocationInfo _allocInfo;
    string _name;
    VkFormat _rawFormat;
    TextureDimension _dim{TextureDimension::UNKNOWN};
    uint32_t _width{0};
    uint32_t _height{0};
    uint32_t _depthOrArraySize{0};
    uint32_t _mipLevels{0};
    uint32_t _sampleCount{0};
    TextureFormat _format{TextureFormat::UNKNOWN};
    MemoryType _memory{MemoryType::DeviceLocal};
    TextureUses _usage{TextureUse::UNKNOWN};
    ResourceHints _hints{ResourceHint::None};
    bool _isSwapchainImage{false};
    VkImageCreateFlags _createFlags{0};
    VkImageUsageFlags _nativeUsage{0};
    std::optional<ExternalTextureInfo> _externalInfo;
    OwnedExternalHandle _externalHandle;
};

class ImageViewVulkan final : public TextureView {
public:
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

    DeviceVulkan* _device;
    ImageVulkan* _image;
    VkImageView _imageView;
    uint64_t _viewId{0};
    TextureViewDescriptor _mdesc;
    SubresourceRange _nativeRange{};
    VkFormat _rawFormat{VK_FORMAT_UNDEFINED};
    VkImageUsageFlags _nativeUsage{0};
};

struct ShaderParameterSetLayoutEntryVulkan {
    uint32_t BindingId{0};
    uint32_t Binding{0};
    BindingKind LogicalKind{BindingKind::CBuffer};
    VulkanBufferDescriptorPlacement Placement{VulkanBufferDescriptorPlacement::Regular};
    uint32_t Count{0};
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
    DeviceVulkan* _device{nullptr};
    VkDescriptorSetLayout _layout{VK_NULL_HANDLE};
    uint32_t _set{0};
    vector<BindingDescriptor> _bindings;
    vector<ShaderParameterSetLayoutEntryVulkan> _entries;
    vector<uint32_t> _dynamicOrder;
    vector<VkDescriptorPoolSize> _poolSizes;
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
    DeviceVulkan* _device;
    VkPipelineLayout _layout{VK_NULL_HANDLE};
    VkDescriptorSetLayout _emptySetLayout{VK_NULL_HANDLE};
    vector<PipelineLayoutGroupDescriptor> _groups;
    vector<PushConstantDescriptor> _pushes;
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

    DeviceVulkan* _device{nullptr};
    BindingGroupLayoutVulkan* _layout{nullptr};
    DescriptorSetAllocatorVulkan::Allocation _allocation;
    // 仅持有 typed buffer descriptor 引用的原生 view；普通 buffer、texture、sampler 不占此数组。
    vector<unique_ptr<BufferViewVulkan>> _texelBufferViews;
};

class PipelineCacheVulkan final : public PipelineCache {
public:
    PipelineCacheVulkan(DeviceVulkan& device, VkPipelineCache cache) noexcept;
    ~PipelineCacheVulkan() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    vector<byte> GetData() const noexcept override;

    DeviceVulkan& _device;
    VkPipelineCache _cache;
    mutable std::mutex _mutex;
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

    DeviceVulkan* _device;
    PipelineLayoutVulkan* _layout;
    VkPipeline _pipeline;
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

    DeviceVulkan* _device;
    PipelineLayoutVulkan* _layout;
    VkPipeline _pipeline;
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

    DeviceVulkan* _device;
    VkShaderModule _shaderModule;
    ShaderStages _stages{ShaderStage::UNKNOWN};
};

class SamplerVulkan final : public Sampler {
public:
    SamplerVulkan(
        DeviceVulkan* device,
        VkSampler sampler) noexcept;
    ~SamplerVulkan() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

public:
    void DestroyImpl() noexcept;

    DeviceVulkan* _device;
    VkSampler _sampler;
};

Nullable<shared_ptr<DeviceVulkan>> CreateDeviceVulkan(const VulkanDeviceDescriptor& desc, const FeatureRequestsVulkan& requestedFeatures = GetRhiFeatureRequestsVulkan());

Nullable<InstanceVulkanImpl*> InitVulkanEnvImpl(const VulkanInstanceDescriptor& desc);

void ShutdownVulkanEnvImpl() noexcept;

constexpr auto CastVkObject(CommandQueue* p) noexcept { return static_cast<QueueVulkan*>(p); }
constexpr auto CastVkObject(CommandAllocator* p) noexcept { return static_cast<CommandAllocatorVulkan*>(p); }
constexpr auto CastVkObject(CommandBuffer* p) noexcept { return static_cast<CommandBufferVulkan*>(p); }
constexpr auto CastVkObject(SwapChain* p) noexcept { return static_cast<SwapChainVulkan*>(p); }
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
constexpr auto CastVkObject(SwapChainSyncObject* p) noexcept { return static_cast<SwapChainSyncObjectVulkan*>(p); }
constexpr auto CastVkObject(QueryPool* p) noexcept { return static_cast<QueryPoolVulkan*>(p); }

}  // namespace radray::gpu::vulkan

#endif
