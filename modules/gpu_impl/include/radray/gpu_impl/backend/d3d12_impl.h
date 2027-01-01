#pragma once

#ifdef RADRAY_ENABLE_D3D12

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <array>

#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/viewport.h>
#include <radray/allocator.h>
#include <radray/hash.h>

#include <radray/gpu_impl/backend/d3d12_helper.h>
#include <radray/gpu/bootstrap.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/external_resource.h>
#include <radray/gpu_impl/sampler_cache.h>
#include <directx/d3d12.h>
#include <directx/d3d12sdklayers.h>

namespace radray::gpu::d3d12 {

class LowLatencyD3D12;
class DeviceD3D12;
class ExternalResourceD3D12;
class SwapChainExtensionD3D12;
class CmdQueueD3D12;
class FenceD3D12;
class TextureD3D12;
class RootSigD3D12;
class GraphicsPsoD3D12;
class ComputePsoD3D12;

namespace detail {
class DiagnosticSession;
class DiagnosticChannel;
}  // namespace detail

class DescriptorHeap {
public:
    DescriptorHeap(
        DeviceD3D12* device,
        D3D12_DESCRIPTOR_HEAP_DESC desc) noexcept;
    DescriptorHeap(const DescriptorHeap&) = delete;
    DescriptorHeap& operator=(const DescriptorHeap&) = delete;
    DescriptorHeap(DescriptorHeap&&) noexcept = default;
    DescriptorHeap& operator=(DescriptorHeap&&) noexcept = default;

    ID3D12DescriptorHeap* Get() const noexcept;

    D3D12_DESCRIPTOR_HEAP_TYPE GetHeapType() const noexcept;

    UINT GetLength() const noexcept;

    bool IsShaderVisible() const noexcept;

    D3D12_GPU_DESCRIPTOR_HANDLE HandleGpu(UINT index) const noexcept;

    D3D12_CPU_DESCRIPTOR_HANDLE HandleCpu(UINT index) const noexcept;

    void Create(ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, UINT index) noexcept;

    void Create(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc, UINT index) noexcept;

    void Create(const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc, UINT index) noexcept;

    void Create(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC& desc, UINT index) noexcept;

    void Create(ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC& desc, UINT index) noexcept;

    void Create(const D3D12_SAMPLER_DESC& desc, UINT index) noexcept;

    void CopyTo(UINT start, UINT count, DescriptorHeap* dst, UINT dstStart) noexcept;

private:
    ID3D12Device* _device;
    ComPtr<ID3D12DescriptorHeap> _heap;
    D3D12_DESCRIPTOR_HEAP_DESC _desc;
    D3D12_CPU_DESCRIPTOR_HANDLE _cpuStart;
    D3D12_GPU_DESCRIPTOR_HANDLE _gpuStart;
    UINT _incrementSize;
};

struct DescriptorHeapView {
    DescriptorHeap* Heap{nullptr};
    UINT Start{0};
    UINT Length{0};

    static constexpr DescriptorHeapView Invalid() noexcept {
        return {nullptr, 0, 0};
    }

    D3D12_GPU_DESCRIPTOR_HANDLE HandleGpu() const noexcept;

    D3D12_CPU_DESCRIPTOR_HANDLE HandleCpu() const noexcept;

    bool IsValid() const noexcept;
};

template <class T>
concept is_desc_heap_view_like = requires(T v) {
    { v.Heap } -> std::convertible_to<DescriptorHeap*>;
    { v.Start } -> std::convertible_to<UINT>;
    { v.Length } -> std::convertible_to<UINT>;
    { T::Invalid() } -> std::same_as<T>;
};

template <class TAllocator, class TAllocation>
requires is_allocator<TAllocator, TAllocation> && is_desc_heap_view_like<TAllocation>
class DescriptorHeapViewRAII {
public:
    DescriptorHeapViewRAII() noexcept
        : _allocator(nullptr),
          _allocation(TAllocation::Invalid()) {}

    DescriptorHeapViewRAII(TAllocator* allocator, const TAllocation& allocation) noexcept
        : _allocator(allocator),
          _allocation(allocation) {}

    DescriptorHeapViewRAII(const DescriptorHeapViewRAII&) = delete;
    DescriptorHeapViewRAII(DescriptorHeapViewRAII&& other) noexcept
        : _allocator(other._allocator),
          _allocation(other._allocation) {
        other._allocation = TAllocation::Invalid();
        other._allocator = nullptr;
    }

    DescriptorHeapViewRAII& operator=(const DescriptorHeapViewRAII&) = delete;
    DescriptorHeapViewRAII& operator=(DescriptorHeapViewRAII&& other) noexcept {
        DescriptorHeapViewRAII tmp{std::move(other)};
        swap(*this, tmp);
        return *this;
    }

    ~DescriptorHeapViewRAII() noexcept { this->Destroy(); }

    bool IsValid() const noexcept {
        return _allocator != nullptr;
    }

    void Destroy() noexcept {
        if (IsValid()) {
            _allocator->Destroy(_allocation);
            _allocation = TAllocation::Invalid();
            _allocator = nullptr;
        }
    }

    D3D12_GPU_DESCRIPTOR_HANDLE HandleGpu() const noexcept {
        DescriptorHeapView view{_allocation.Heap, _allocation.Start, _allocation.Length};
        return view.HandleGpu();
    }

    D3D12_CPU_DESCRIPTOR_HANDLE HandleCpu() const noexcept {
        DescriptorHeapView view{_allocation.Heap, _allocation.Start, _allocation.Length};
        return view.HandleCpu();
    }

    UINT GetStart() const noexcept { return _allocation.Start; }

    UINT GetLength() const noexcept { return _allocation.Length; }

    DescriptorHeap* GetHeap() const noexcept { return _allocation.Heap; }

    template <class T, class U>
    void CopyTo(UINT start, UINT count, DescriptorHeapViewRAII<T, U>& dst, UINT dstStart) noexcept {
        this->GetHeap()->CopyTo(this->GetStart() + start, count, dst.GetHeap(), dst.GetStart() + dstStart);
    }

    friend constexpr void swap(DescriptorHeapViewRAII& lhs, DescriptorHeapViewRAII& rhs) noexcept {
        using std::swap;
        swap(lhs._allocator, rhs._allocator);
        swap(lhs._allocation, rhs._allocation);
    }

private:
    TAllocator* _allocator;
    TAllocation _allocation;
};

class CpuDescriptorAllocator {
public:
    class Page {
    public:
        unique_ptr<DescriptorHeap> Heap;
        ComPtr<D3D12MA::VirtualBlock> Allocator;
        size_t Capacity = 0;
        size_t Used = 0;

        Page(
            unique_ptr<DescriptorHeap> heap,
            ComPtr<D3D12MA::VirtualBlock> allocator,
            size_t capacity) noexcept;
        Page(const Page&) = delete;
        Page(Page&&) noexcept = delete;
        ~Page() noexcept = default;
    };

    struct Allocation {
        DescriptorHeap* Heap{nullptr};
        UINT Start{0};
        UINT Length{0};

        Page* PagePtr = nullptr;
        size_t Offset = 0;
        D3D12MA::VirtualAllocation VirtualAlloc{};

        constexpr static Allocation Invalid() noexcept {
            return {nullptr, 0, 0, nullptr, 0, {}};
        }

        constexpr bool IsValid() const noexcept {
            return Heap != nullptr && Length != 0 && PagePtr != nullptr && VirtualAlloc.AllocHandle != 0;
        }
    };

    static_assert(is_desc_heap_view_like<Allocation>, "CpuDescriptorAllocator::Allocation is not a desc heap view like");

    CpuDescriptorAllocator(
        DeviceD3D12* device,
        D3D12_DESCRIPTOR_HEAP_TYPE type,
        UINT basicSize,
        UINT keepFreePages) noexcept;

    std::optional<Allocation> Allocate(UINT count) noexcept;

    void Destroy(Allocation view) noexcept;

private:
    void TryReleaseFreePages() noexcept;

    DeviceD3D12* _device = nullptr;
    std::mutex _mutex;
    vector<unique_ptr<Page>> _pages;
    size_t _hint = 0;
    D3D12_DESCRIPTOR_HEAP_TYPE _type{};
    UINT _basicSize = 0;
    UINT _freePageKeepCount = 1;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t _allocations{0}, _pageCreates{0}, _pageReleases{0};
#endif
};

static_assert(is_allocator<CpuDescriptorAllocator, CpuDescriptorAllocator::Allocation>, "CpuDescriptorAllocator is not an allocator");

using CpuDescriptorHeapViewRAII = DescriptorHeapViewRAII<CpuDescriptorAllocator, CpuDescriptorAllocator::Allocation>;

class GpuDescriptorAllocator {
public:
    struct Allocation {
        DescriptorHeap* Heap{nullptr};
        UINT Start{0};
        UINT Length{0};

        FirstFitAllocator::Allocation ParentAllocation;

        static constexpr Allocation Invalid() noexcept {
            return {nullptr, 0, 0, FirstFitAllocator::Allocation::Invalid()};
        }
    };

    static_assert(is_desc_heap_view_like<Allocation>, "GpuDescriptorAllocator::Allocation is not a desc heap view like");

    GpuDescriptorAllocator(
        DeviceD3D12* device,
        D3D12_DESCRIPTOR_HEAP_TYPE type,
        UINT size) noexcept;

    std::optional<GpuDescriptorAllocator::Allocation> Allocate(UINT count) noexcept;

    void Destroy(GpuDescriptorAllocator::Allocation allocation) noexcept;

    ID3D12DescriptorHeap* GetNative() const noexcept;
    DescriptorHeap* GetHeap() const noexcept;

private:
    DeviceD3D12* _device;
    unique_ptr<DescriptorHeap> _heap;
    FirstFitAllocator _allocator;
    std::mutex _mutex;
#ifdef RADRAY_ENABLE_PROFILER
    UINT _capacity{};
    UINT _liveDescriptors{};
    UINT _peakDescriptors{};
#endif
};

static_assert(is_allocator<GpuDescriptorAllocator, GpuDescriptorAllocator::Allocation>, "GpuDescriptorAllocator is not an allocator");

using GpuDescriptorHeapViewRAII = DescriptorHeapViewRAII<GpuDescriptorAllocator, GpuDescriptorAllocator::Allocation>;

struct SamplerTableD3D12 {
    GpuDescriptorHeapViewRAII Descriptors;
    size_t Owners{0};
};
using SamplerTablesD3D12 = map<vector<uint64_t>, SamplerTableD3D12>;

class DXGIFactoryImpl final : public DXGIFactory {
public:
    DXGIFactoryImpl(
        ComPtr<IDXGIFactory4> factory,
        DXGIFactoryDescriptor desc,
        shared_ptr<detail::DiagnosticSession> diagnostics) noexcept;

    ~DXGIFactoryImpl() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    vector<DXGIAdapterInfo> GetAdapters() const noexcept override;

    std::optional<uint32_t> SelectHighPerformanceAdapter() const noexcept override;
    bool IsValidationEnabled() const noexcept override;

public:
    void DestroyImpl() noexcept;

    ComPtr<IDXGIFactory4> Factory;
    DXGIFactoryDescriptor Desc;
    bool ValidationEnabled{false};
    shared_ptr<detail::DiagnosticSession> Diagnostics;
};

class TiledPassExtensionD3D12 final : public TiledPassExtension {
public:
    explicit TiledPassExtensionD3D12(Device& owner) noexcept;
    Nullable<shared_ptr<const TiledPassLayout>> CreateTiledPassLayout(const TiledPassLayoutDesc& desc, std::string_view name) override;

private:
    Device& _owner;
};

class DeviceD3D12 final : public Device {
public:
    DeviceD3D12(
        ComPtr<ID3D12Device> device,
        ComPtr<IDXGIFactory4> dxgiFactory,
        ComPtr<IDXGIAdapter1> dxgiAdapter,
        ComPtr<D3D12MA::Allocator> mainAlloc,
        shared_ptr<detail::DiagnosticSession> diagnostics,
        shared_ptr<detail::DiagnosticChannel> diagnosticChannel) noexcept;

    ~DeviceD3D12() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    bool IsDeviceLost() const noexcept override;
    bool MarkDeviceLost(HRESULT result, std::string_view operation) noexcept;
    std::atomic<bool> DeviceLost{false};
    GpuBackend GetBackend() noexcept override;

    Nullable<DeviceExtension*> QueryExtension(std::string_view name) noexcept override;

    CapabilityValue QueryCapability(std::string_view name) const noexcept override;
    const GpuDeviceCapabilities& GetCapabilities() const noexcept override;
    GpuMemoryBudget QueryMemoryBudget() const noexcept override;

    TextureSupport QueryTextureSupport(const TextureSupportQuery& query) const noexcept override;
    TextureSupport QueryTextureSupportWithNativeStatus(const TextureSupportQuery& query, HRESULT& status) const noexcept;

    AttachmentResolveSupport QueryAttachmentResolveSupport(TextureFormat format, uint32_t samples) const noexcept override;

    Nullable<CommandQueue*> GetCommandQueue(QueueType type, uint32_t slot) noexcept override;

    Nullable<unique_ptr<CommandAllocator>> CreateCommandAllocator(CommandQueue* queue) noexcept override;

    Nullable<unique_ptr<CommandBuffer>> CreateCommandBuffer(CommandAllocator* allocator) noexcept override;

    Nullable<unique_ptr<Fence>> CreateFence() noexcept override;

    Nullable<unique_ptr<QueryPool>> CreateQueryPool(const QueryPoolDescriptor& desc) noexcept override;

    Nullable<unique_ptr<Buffer>> CreateBuffer(const BufferDescriptor& desc) noexcept override;

    Nullable<unique_ptr<Texture>> CreateTexture(const TextureDescriptor& desc) noexcept override;

    Nullable<unique_ptr<TextureView>> CreateTextureView(const TextureViewDescriptor& desc) noexcept override;
    Nullable<unique_ptr<TextureView>> CreateTextureView(const TextureViewDescriptor& desc, uint32_t volumeSlices) noexcept;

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
    void DestroyImpl() noexcept;

    Nullable<unique_ptr<FenceD3D12>> CreateFenceD3D12(uint64_t initValue) noexcept;

    bool HasLowLatency() const noexcept;
    bool SetLatencySleepMode(const LatencySleepMode& mode) noexcept;
    SwapChainResultCode LatencySleep(std::optional<uint64_t> timeoutNs = std::nullopt) noexcept;
    void SetLatencyMarker(uint64_t frameId, LatencyMarker marker) noexcept;
    size_t GetLatencyTimings(std::span<LatencyTimingSample> out) noexcept;

    bool CreateQueues(const array<uint32_t, static_cast<size_t>(QueueType::MAX_COUNT)>& counts) noexcept;

    ComPtr<ID3D12Device> Device;
    ComPtr<IDXGIFactory4> DxgiFactory;
    ComPtr<IDXGIAdapter1> DxgiAdapter;
    ComPtr<D3D12MA::Allocator> MainAlloc;
    ComPtr<ID3D12CommandSignature> DrawIndirectSignature;
    ComPtr<ID3D12CommandSignature> DrawIndexedIndirectSignature;
    ComPtr<ID3D12CommandSignature> DispatchIndirectSignature;
    std::array<vector<unique_ptr<CmdQueueD3D12>>, (size_t)QueueType::MAX_COUNT> Queues;
    unique_ptr<CpuDescriptorAllocator> CpuResAlloc;
    unique_ptr<CpuDescriptorAllocator> CpuRtvAlloc;
    unique_ptr<CpuDescriptorAllocator> CpuDsvAlloc;
    unique_ptr<CpuDescriptorAllocator> CpuSamplerAlloc;
    unique_ptr<GpuDescriptorAllocator> GpuResHeap;
    unique_ptr<GpuDescriptorAllocator> GpuSamplerHeap;
    SamplerTablesD3D12 SamplerTables;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t SamplerTableHits{0}, SamplerTableMisses{0}, SamplerTableCreates{0}, SamplerTableReleases{0}, SamplerTableOwnerRefs{0};
#endif
    std::atomic<uint64_t> NextBindingId{1};
    std::mutex SamplerTableMutex;
    SamplerCache SamplerCache;
    GpuDeviceCapabilities Capabilities;
    CD3DX12FeatureSupport Features;
    bool IsAllowTearing = false;
    bool IsDebugLayerEnabled = false;
    bool EmitDebugGroups{};

    shared_ptr<detail::DiagnosticSession> Diagnostics;
    shared_ptr<detail::DiagnosticChannel> DiagnosticChannel;

private:
    TiledPassExtensionD3D12 _tiledPassExtension{*this};
    std::mutex _extensionMutex;
    unique_ptr<ExternalResourceD3D12> _externalResourceExtension;
    friend Nullable<shared_ptr<DeviceD3D12>> CreateDevice(const D3D12DeviceDescriptor& desc);
    unique_ptr<LowLatencyD3D12> _lowLatency;
    unique_ptr<SwapChainExtensionD3D12> _swapChainExtension;
};

class CmdQueueD3D12 final : public CommandQueue {
public:
    CmdQueueD3D12(
        DeviceD3D12* device,
        ComPtr<ID3D12CommandQueue> queue,
        D3D12_COMMAND_LIST_TYPE type,
        unique_ptr<FenceD3D12> fence) noexcept;
    ~CmdQueueD3D12() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    bool Submit(const CommandQueueSubmitDescriptor& desc) noexcept override;

    void Wait() noexcept override;

    QueueType GetQueueType() const noexcept override;
    uint32_t GetTimestampValidBits() const noexcept override;

    TimestampClockCalibrationResult GetTimestampClockCalibration() const noexcept override;

public:
    DeviceD3D12* Device;
    ComPtr<ID3D12CommandQueue> Queue;
    unique_ptr<FenceD3D12> Fence;
    uint64_t WaitValue{0};
    D3D12_COMMAND_LIST_TYPE Type;
#ifdef RADRAY_ENABLE_PROFILER
    // Profiler GPU timestamp context for this queue; null when profiling is disabled or unsupported.
    void* ProfilerContext{nullptr};
#endif
};

class FenceD3D12 final : public Fence {
public:
    FenceD3D12(
        DeviceD3D12* device,
        ComPtr<ID3D12Fence> fence,
        Win32Event event) noexcept;
    virtual ~FenceD3D12() noexcept = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    bool Signal(uint64_t value) noexcept override;
    uint64_t GetCompletedValue() const noexcept override;

    void Wait(uint64_t value) noexcept override;

    FenceStatus WaitForStatus(uint64_t value, uint64_t timeoutNs) noexcept override;

    using RegisterEvent = HRESULT (*)(ID3D12Fence*, uint64_t, HANDLE) noexcept;
    FenceStatus WaitWithEvents(uint64_t value, uint64_t timeoutNs, decltype(&Win32Event::Create) createEvent, RegisterEvent registerEvent) noexcept;

public:
    DeviceD3D12* Device;
    ComPtr<ID3D12Fence> Fence;
    mutable std::atomic<uint64_t> LastCompletedValue{0};
    std::mutex EventPoolMutex;
    size_t EventCount{1};
    struct WaitEvent {
        Win32Event Handle;
        uint64_t ArmedValue{};
    };
    vector<WaitEvent> EventPool;
    std::optional<ExternalFenceInfo> ExternalInfo;
    OwnedExternalHandle ExternalHandle;
};

class CommandAllocatorD3D12 final : public CommandAllocator {
public:
    CommandAllocatorD3D12(DeviceD3D12* device, CmdQueueD3D12* queue, ComPtr<ID3D12CommandAllocator> allocator) noexcept;
    ~CommandAllocatorD3D12() noexcept override;

    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void Reset() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;

public:
    DeviceD3D12* Device;
    CmdQueueD3D12* Queue;
    ComPtr<ID3D12CommandAllocator> Native;
};

class CmdListD3D12 final : public CommandBuffer {
public:
    CmdListD3D12(
        DeviceD3D12* _device,
        CmdQueueD3D12* queue,
        CommandAllocatorD3D12* allocator,
        ComPtr<ID3D12GraphicsCommandList> cmdList,
        D3D12_COMMAND_LIST_TYPE type) noexcept;
    ~CmdListD3D12() noexcept override;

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
    DeviceD3D12* Device;
#ifdef RADRAY_ENABLE_PROFILER
    CmdQueueD3D12* Queue;
#endif
    CommandAllocatorD3D12* Allocator;
    ComPtr<ID3D12GraphicsCommandList> CmdList;
    ComPtr<ID3D12GraphicsCommandList4> RenderPassList;
    D3D12_COMMAND_LIST_TYPE Type;
#ifdef RADRAY_ENABLE_PROFILER
    // Profiler GPU zones opened by PushDebugGroup. D3D12 forbids query resolution inside a render pass, so
    // zones open only outside one, and pops issued while a render pass is recording are deferred to
    // EndRenderPass; a merged raster group therefore reports as a single zone named after its first pass.
    struct ProfilerZoneStack;
    unique_ptr<ProfilerZoneStack> ProfilerZones;
    bool InRenderPass{false};
    uint32_t DeferredZonePops{0};
    uint32_t SuppressedZonePushes{0};
#endif
};

class CmdRenderPassD3D12 final : public GraphicsCommandEncoder {
public:
    explicit CmdRenderPassD3D12(CmdListD3D12* cmdList) noexcept;
    ~CmdRenderPassD3D12() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    CommandBuffer* GetCommandBuffer() const noexcept override;

    void SetViewport(Viewport viewport) noexcept override;

    void SetScissor(Rect scissor) noexcept override;

    void SetStencilReference(uint8_t reference) noexcept override;

    void BindVertexBuffers(std::span<const VertexBufferBinding> bindings) noexcept override;

    void BindIndexBuffer(IndexBufferView ibv) noexcept override;

    void BindGraphicsPipelineState(GraphicsPipelineState* pso) noexcept override;

    void BindShaderParameterSet(uint32_t groupIndex, ShaderParameterSet* set, std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept override;

    bool SetPushConstants(uint32_t pushId, uint32_t byteOffset, std::span<const byte> data) noexcept override;

    void Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) noexcept override;

    void DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) noexcept override;

    void DrawIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept override;

    void DrawIndexedIndirectCount(Buffer* argumentBuffer, uint64_t argumentOffset, Buffer* countBuffer, uint64_t countOffset, uint32_t maxDrawCount) noexcept override;
    void DrawIndexedIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept override;

public:
    CmdListD3D12* CmdList;
    vector<vector<D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS>> ResolveSubresources;
    GraphicsPsoD3D12* BoundPso{nullptr};
    RootSigD3D12* BoundRs{nullptr};
};

class CmdComputePassD3D12 final : public ComputeCommandEncoder {
public:
    explicit CmdComputePassD3D12(CmdListD3D12* cmdList) noexcept;
    ~CmdComputePassD3D12() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    CommandBuffer* GetCommandBuffer() const noexcept override;

    void BindComputePipelineState(ComputePipelineState* pso) noexcept override;

    void BindShaderParameterSet(uint32_t groupIndex, ShaderParameterSet* set, std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept override;

    bool SetPushConstants(uint32_t pushId, uint32_t byteOffset, std::span<const byte> data) noexcept override;

    void Dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) noexcept override;

    void DispatchIndirect(Buffer* argumentBuffer, uint64_t argumentOffset) noexcept override;

public:
    CmdListD3D12* CmdList;
    ComputePsoD3D12* BoundPso{nullptr};
    RootSigD3D12* BoundRs{nullptr};
};

class BufferD3D12 final : public Buffer {
public:
    uint64_t GetBindingIdentity() const noexcept override;
    uint64_t BindingIdentity{};
    BufferD3D12(
        DeviceD3D12* device,
        ComPtr<ID3D12Resource> buf,
        ComPtr<D3D12MA::Allocation> alloc) noexcept;
    ~BufferD3D12() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    BufferMemoryProperties GetMemoryProperties() const noexcept override;
    Nullable<void*> GetMappedData() noexcept override;

    bool FlushMappedRange(BufferRange range) noexcept override;

    bool InvalidateMappedRange(BufferRange range) noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    BufferDescriptor GetDesc() const noexcept override;

public:
    DeviceD3D12* Device;
    ComPtr<ID3D12Resource> Buf;
    ComPtr<D3D12MA::Allocation> Alloc;
    D3D12_RESOURCE_DESC RawDesc;
    D3D12_GPU_VIRTUAL_ADDRESS GpuAddr;
    string Name;
    uint64_t ReqSize{0};
    D3D12_HEAP_TYPE HeapType{D3D12_HEAP_TYPE_DEFAULT};
    BufferMemoryProperties Properties{.IsDeviceLocal = true};
    MemoryType Memory{};
    BufferUses Usage{BufferUse::UNKNOWN};
    ResourceHints Hints{};
    void* MappedData{nullptr};
    std::optional<ExternalBufferInfo> ExternalInfo;
    OwnedExternalHandle ExternalHandle;
};

class QueryPoolD3D12 final : public QueryPool {
public:
    QueryPoolD3D12(
        DeviceD3D12* device,
        ComPtr<ID3D12QueryHeap> heap,
        QueryType type,
        uint32_t count) noexcept;
    ~QueryPoolD3D12() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    QueryType GetType() const noexcept override;

    uint32_t GetCount() const noexcept override;

    TimestampQueryCalibration GetTimestampCalibration(CommandQueue* queue) const noexcept override;

public:
    DeviceD3D12* Device;
    ComPtr<ID3D12QueryHeap> Heap;
    QueryType Type;
    uint32_t Count;
};

class TextureD3D12 final : public Texture {
public:
    TextureD3D12(
        DeviceD3D12* device,
        ComPtr<ID3D12Resource> tex,
        ComPtr<D3D12MA::Allocation> alloc) noexcept;
    ~TextureD3D12() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    TextureDescriptor GetDesc() const noexcept override;

public:
    DeviceD3D12* Device;
    ComPtr<ID3D12Resource> Tex;
    ComPtr<D3D12MA::Allocation> Alloc;
    D3D12_RESOURCE_DESC RawDesc;
    string Name;
    TextureDimension Dimension{TextureDimension::UNKNOWN};
    TextureFormat Format{TextureFormat::UNKNOWN};
    MemoryType Memory{MemoryType::DeviceLocal};
    TextureUses Usage{TextureUse::UNKNOWN};
    ResourceHints Hints{ResourceHint::None};
    std::optional<ExternalTextureInfo> ExternalInfo;
    OwnedExternalHandle ExternalHandle;
};

class TextureViewD3D12 final : public TextureView {
public:
    uint64_t GetBindingIdentity() const noexcept override;
    uint64_t BindingIdentity{};
    TextureViewD3D12(
        DeviceD3D12* device,
        TextureD3D12* texture,
        CpuDescriptorHeapViewRAII heapView) noexcept;
    ~TextureViewD3D12() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    TextureViewDescriptor GetDesc() const noexcept override;

public:
    DeviceD3D12* Device;
    TextureD3D12* Texture;
    CpuDescriptorHeapViewRAII HeapView;
    TextureViewDescriptor Desc;
    DXGI_FORMAT RawFormat;
};

class Dxil final : public Shader {
public:
    Dxil() noexcept = default;
    template <class TIter>
    requires std::is_same_v<typename std::iterator_traits<TIter>::value_type, byte>
    Dxil(
        TIter begin,
        TIter end,
        ShaderStages stages) noexcept
        : Bytecode{begin, end},
          Stages(stages) {}
    ~Dxil() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    ShaderStages GetStages() const noexcept override;

    D3D12_SHADER_BYTECODE ToByteCode() const noexcept;

public:
    vector<byte> Bytecode;
    ShaderStages Stages{ShaderStage::UNKNOWN};
};

// Group-local descriptor storage is independent of pipeline root parameter indices.
struct ShaderParameterSetLayoutEntryD3D12 {
    uint32_t Binding{0};
    BindingKind LogicalKind{BindingKind::CBuffer};
    D3D12BufferPlacement Placement{D3D12BufferPlacement::Table};
    uint32_t Count{0};
    BindingFlags Flags{BindingFlag::None};
    bool Immutable{false};
    uint32_t TableIndex{0};
    uint32_t TableOffset{0};
    uint32_t RootIndex{0};
    bool IsRootDescriptor() const noexcept;
};
struct DescriptorTableBindingD3D12 {
    D3D12_DESCRIPTOR_HEAP_TYPE HeapType{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV};
    D3D12_SHADER_VISIBILITY Visibility{D3D12_SHADER_VISIBILITY_ALL};
    uint32_t DescriptorCount{0};
    bool HasVariableCount{false};
    uint32_t VariableMaxCount{0};
    vector<D3D12_DESCRIPTOR_RANGE1> Ranges;
};
class BindingGroupLayoutD3D12 final : public BindingGroupLayout {
public:
    ~BindingGroupLayoutD3D12() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    BindingGroupLayoutDescriptor GetDesc() const noexcept override;
    DeviceD3D12* Device{nullptr};
    vector<BindingDescriptor> Bindings;
    vector<ShaderParameterSetLayoutEntryD3D12> Entries;
    vector<DescriptorTableBindingD3D12> Tables;
    vector<uint32_t> RootOrder;
    bool HasVariableCount{false};
    uint32_t VariableMaxCount{0};
};
struct ShaderParameterGroupLayoutD3D12 {
    uint32_t GroupSlot{0};
    BindingGroupLayoutD3D12* Layout{nullptr};
    vector<uint32_t> TableRoots;
    vector<uint32_t> BufferRoots;
};

struct DescriptorDirtyRangeD3D12 {
    uint32_t Start{0};
    uint32_t Count{0};
    friend bool operator==(const DescriptorDirtyRangeD3D12&, const DescriptorDirtyRangeD3D12&) noexcept = default;
};

class DescriptorDirtyRangesD3D12 {
public:
    // The caller supplies a nonempty range contained in its table allocation.
    void Add(uint32_t start, uint32_t count = 1) noexcept;
    std::optional<DescriptorDirtyRangeD3D12> GetCopySpan(std::span<const uint8_t> initialized) const noexcept;
    vector<DescriptorDirtyRangeD3D12> Ranges;
};

struct DescriptorTableStorageD3D12 {
    CpuDescriptorHeapViewRAII Mirror;
    GpuDescriptorHeapViewRAII Descriptors;
    vector<uint64_t> SamplerIds;
    std::optional<SamplerTablesD3D12::iterator> SharedTable;
    vector<uint8_t> InitializedSlots;
    DescriptorDirtyRangesD3D12 Dirty;
};

struct PushConstantBindingD3D12 {
    uint32_t PushId{0};
    uint32_t RootParameterIndex{0};
};
class RootSigD3D12 final : public PipelineLayout {
public:
    RootSigD3D12() noexcept = default;
    ID3D12RootSignature* GetNative() const noexcept;
    ~RootSigD3D12() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    PipelineLayoutDescriptor GetDesc() const noexcept override;
    Nullable<const ShaderParameterGroupLayoutD3D12*> FindParameterGroup(uint32_t groupSlot) const noexcept;
    DeviceD3D12* Device{nullptr};
    vector<PipelineLayoutGroupDescriptor> Groups;
    vector<PushConstantDescriptor> Pushes;
    vector<ShaderParameterGroupLayoutD3D12> ParameterGroups;
    vector<PushConstantBindingD3D12> PushConstantBindings;
    ComPtr<ID3D12RootSignature> RootSignature;
    Hash128 SerializedHash{};
};

class ShaderParameterSetD3D12 final : public ShaderParameterSet {
public:
    ShaderParameterSetD3D12() noexcept = default;
    ~ShaderParameterSetD3D12() noexcept override;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    bool Set(uint32_t bindingId, uint32_t arrayElement, ShaderParameterValue value) noexcept override;

    bool FlushWrites() noexcept override;

    void ResetBindingsForReuse() noexcept override;

private:
    bool FlushSamplerTable(DescriptorTableStorageD3D12& storage) noexcept;
    void ReleaseSamplerTableLocked(DescriptorTableStorageD3D12& storage) noexcept;

public:
    DeviceD3D12* Device{nullptr};
    BindingGroupLayoutD3D12* Layout{nullptr};
    uint32_t VariableDescriptorCount{0};
    // root descriptor 的 GPU 地址，与所属组的 _rootOrder 一一对应：
    // 第 i 项对应 _entries[_rootOrder[i]]，不是原生 root parameter 下标。
    // Set 写入 buffer GPU 地址 + BufferRange.Offset；Bind 时再加本次 dynamic offset。
    // 创建时为 0，使用前必须 Set；descriptor table 的参数不存放在这里。
    vector<D3D12_GPU_VIRTUAL_ADDRESS> RootBindings;
    vector<DescriptorTableStorageD3D12> Tables;
    // 以下三个数组是 FlushWrites 稀疏批量复制的临时参数，长度相同，第 i 项对应同一段 dirty range。
    // 每处理一个需要稀疏复制的 table 时重新填充，保留容量复用；不是持久的 dirty 状态。
    // 源区间起点：该 table 的 CPU mirror 中，每段 dirty range 第一个 descriptor 的 CPU handle。
    vector<D3D12_CPU_DESCRIPTOR_HANDLE> CopySources;
    // 目标区间起点：该 table 的 shader-visible 区间中对应位置的 CPU handle。
    // CopyDescriptors 的源和目标均使用 CPU handle；命令绑定 table 时才使用 GPU handle。
    vector<D3D12_CPU_DESCRIPTOR_HANDLE> CopyDestinations;
    // 每段复制的 descriptor 个数，同时用作源区间和目标区间长度；单位不是字节。
    vector<UINT> CopyCounts;
};

class PipelineCacheD3D12 final : public PipelineCache {
public:
    PipelineCacheD3D12(uint64_t adapter, uint64_t driver) noexcept;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    vector<byte> GetData() const noexcept override;

    // The driver borrows these bytes until the library is released.
    vector<byte> InitialData;
    ComPtr<ID3D12PipelineLibrary1> Library;
    mutable std::mutex Mutex;
    bool Live{true};
    uint64_t Adapter, Driver;
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t PipelineLoadAttempts{}, PipelineLoadHits{}, PipelineStores{};
#endif
};

class GraphicsPsoD3D12 final : public GraphicsPipelineState {
public:
    GraphicsPsoD3D12(
        DeviceD3D12* device,
        RootSigD3D12* layout,
        ComPtr<ID3D12PipelineState> pso,
        std::array<std::optional<uint32_t>, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertexStrides,
        D3D12_PRIMITIVE_TOPOLOGY topo) noexcept;
    ~GraphicsPsoD3D12() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    Nullable<PipelineLayout*> GetLayout() const noexcept override;

public:
    DeviceD3D12* Device;
    RootSigD3D12* Layout;
    ComPtr<ID3D12PipelineState> Pso;
    std::array<std::optional<uint32_t>, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> VertexStrides{};
    D3D12_PRIMITIVE_TOPOLOGY Topo;
};

class ComputePsoD3D12 final : public ComputePipelineState {
public:
    ComputePsoD3D12(
        DeviceD3D12* device,
        RootSigD3D12* layout,
        ComPtr<ID3D12PipelineState> pso) noexcept;
    ~ComputePsoD3D12() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

    Nullable<PipelineLayout*> GetLayout() const noexcept override;

public:
    DeviceD3D12* Device;
    RootSigD3D12* Layout;
    ComPtr<ID3D12PipelineState> Pso;
};

class SamplerD3D12 final : public Sampler {
public:
    uint64_t GetBindingIdentity() const noexcept override;
    SamplerD3D12(
        DeviceD3D12* device,
        CpuDescriptorHeapViewRAII heapView) noexcept;
    ~SamplerD3D12() noexcept override = default;

    bool IsValid() const noexcept override;

    void Destroy() noexcept override;

    void SetDebugName(std::string_view name) noexcept override;

public:
    DeviceD3D12* Device;
    CpuDescriptorHeapViewRAII SamplerView;
    const uint64_t SamplerId;
    string Name;
};

Nullable<shared_ptr<DeviceD3D12>> CreateDevice(const D3D12DeviceDescriptor& desc);

Nullable<unique_ptr<DXGIFactory>> CreateDXGIFactory(const DXGIFactoryDescriptor& desc);

constexpr auto CastD3D12Object(Device* v) noexcept { return static_cast<DeviceD3D12*>(v); }
constexpr auto CastD3D12Object(CommandQueue* v) noexcept { return static_cast<CmdQueueD3D12*>(v); }
constexpr auto CastD3D12Object(Buffer* v) noexcept { return static_cast<BufferD3D12*>(v); }
constexpr auto CastD3D12Object(Texture* v) noexcept { return static_cast<TextureD3D12*>(v); }
constexpr auto CastD3D12Object(Fence* v) noexcept { return static_cast<FenceD3D12*>(v); }
constexpr auto CastD3D12Object(CommandAllocator* v) noexcept { return static_cast<CommandAllocatorD3D12*>(v); }
constexpr auto CastD3D12Object(CommandBuffer* v) noexcept { return static_cast<CmdListD3D12*>(v); }
constexpr auto CastD3D12Object(BindingGroupLayout* v) noexcept { return static_cast<BindingGroupLayoutD3D12*>(v); }
constexpr auto CastD3D12Object(PipelineLayout* v) noexcept { return static_cast<RootSigD3D12*>(v); }
constexpr auto CastD3D12Object(ShaderParameterSet* v) noexcept { return static_cast<ShaderParameterSetD3D12*>(v); }
constexpr auto CastD3D12Object(Shader* v) noexcept { return static_cast<Dxil*>(v); }
constexpr auto CastD3D12Object(Sampler* v) noexcept { return static_cast<SamplerD3D12*>(v); }
constexpr auto CastD3D12Object(TextureView* v) noexcept { return static_cast<TextureViewD3D12*>(v); }
constexpr auto CastD3D12Object(GraphicsPipelineState* v) noexcept { return static_cast<GraphicsPsoD3D12*>(v); }
constexpr auto CastD3D12Object(ComputePipelineState* v) noexcept { return static_cast<ComputePsoD3D12*>(v); }
constexpr auto CastD3D12Object(QueryPool* v) noexcept { return static_cast<QueryPoolD3D12*>(v); }
constexpr auto CastD3D12Object(DXGIFactory* v) noexcept { return static_cast<DXGIFactoryImpl*>(v); }

}  // namespace radray::gpu::d3d12

#endif
