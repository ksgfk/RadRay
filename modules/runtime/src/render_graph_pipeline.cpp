#include <radray/runtime/render_graph_pipeline.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <radray/runtime/frame_scheduler.h>
#include <limits>
#include <radray/logger.h>
#include <radray/profiler.h>
#include <radray/runtime/gpu_device.h>

namespace radray {

class RenderGraphFramePipeline::SlotState {
public:
    SlotState(gpu::Device& device, uint64_t pageSize) noexcept : TransientPool(device), Staging(device, pageSize), Dynamic(device, pageSize) {}
    RDGTransientResourcePool TransientPool;
    StagingBufferPool Staging;
    DynamicBufferArena Dynamic;
    Nullable<gpu::CommandBuffer*> Command{nullptr};
    Nullable<CompiledRDG*> CompiledGraph{nullptr};
    class ProfilingResetGuard {
    public:
        explicit ProfilingResetGuard(SlotState& state) noexcept : Target(&state) {}
        ~ProfilingResetGuard() noexcept { if (Target) Target->ClearPending(); }
        Nullable<SlotState*> Target;
    };
    Nullable<ProfilingResetGuard*> PendingGuard{nullptr};
    void BindFrame(FrameSlot& slot) {
        if (!PendingGuard) PendingGuard = slot.Emplace<ProfilingResetGuard>(*this);
    }
    void ClearPending() noexcept {
        CompiledGraph = nullptr;
        Command = nullptr;
        if (PendingGuard) PendingGuard->Target = nullptr;
        PendingGuard = nullptr;
        PendingProfiling = RDGGpuProfilingMode::Off;
        PendingUserSequence = 0;
    }
    RDGGpuProfilingMode PendingProfiling{RDGGpuProfilingMode::Off};
    uint64_t PendingUserSequence{};
    uint32_t QueryCount{};
    unique_ptr<gpu::QueryPool> Queries;
    unique_ptr<gpu::Buffer> Readback;
    Nullable<const uint64_t*> MappedTicks{nullptr};
    ~SlotState() noexcept { ClearPending(); }
    gpu::BufferState ReadbackState{gpu::BufferState::Undefined};
    RDGGpuTimingSnapshot Timing;
    bool TimingReady{};
    bool AbandonIfLost(FrameSlot& slot) noexcept;
    void PrepareTiming(FrameSlot& slot);
    void ReadTiming(FrameSlot& slot) noexcept;
};

bool RenderGraphFramePipeline::SlotState::AbandonIfLost(FrameSlot& slot) noexcept {
    if (!slot.GetDevice().IsDeviceLost()) return false;
    CompiledGraph = nullptr;
    Command = nullptr;
    QueryCount = 0;
    TimingReady = false;
    return true;
}

void RenderGraphFramePipeline::SlotState::PrepareTiming(FrameSlot& slot) {
    TimingReady = false;
    QueryCount = 0;
    Timing.Passes.clear();
    Timing.TotalNanoseconds = 0;
    Timing.FrameId = slot.GetFrameId();

    Timing.Status = PendingProfiling == RDGGpuProfilingMode::Off ? RDGGpuTimingStatus::Off : RDGGpuTimingStatus::Unavailable;
    auto& device = slot.GetDevice();
    if (PendingProfiling == RDGGpuProfilingMode::Off || !device.GetCapabilities().Features.TimestampQueries ||
        !slot.GetQueue().GetTimestampValidBits()) return;
    if (PendingProfiling == RDGGpuProfilingMode::FrameAndPasses) {
        auto names = CompiledGraph->GetRecordedPassNames();
        if (names.size() > (std::numeric_limits<uint32_t>::max() - 2u) / 2u) return;
        Timing.Passes.reserve(names.size());
        for (auto& name : names) Timing.Passes.push_back({std::move(name), 0});
    }
    const auto count = 2u + 2u * static_cast<uint32_t>(Timing.Passes.size());
    if (!Queries || Queries->GetCount() < count) {
        auto queries = device.CreateQueryPool({gpu::QueryType::Timestamp, count, "RDG GPU timings"});
        auto buffer = device.CreateBuffer({.Size = uint64_t{count} * sizeof(uint64_t), .Memory = gpu::MemoryType::HostReadBack,
                                           .Usage = gpu::BufferUse::CopyDestination | gpu::BufferUse::MapRead});
        auto* ticks = queries && buffer ? static_cast<const uint64_t*>(buffer->GetMappedData().Get()) : nullptr;
        if (!ticks) {
            Timing.Status = RDGGpuTimingStatus::AllocationFailed;
            RADRAY_WARN_LOG("RDG: cannot allocate timestamp resources for {} queries", count);
            return;
        }
        MappedTicks = ticks;
        Queries = queries.Release();
        Readback = buffer.Release();
        ReadbackState = gpu::BufferState::Undefined;
    }
    QueryCount = count;
}

RenderGraphFramePipeline::UploadPageUsage RenderGraphFramePipeline::GetUploadPageUsage(const FrameSlot& slot) const noexcept {
    const auto& state = *_slotStates[slot.GetIndex()];
    return {state.Staging.GetUsedBytes(), state.Staging.GetCapacity(), state.Dynamic.GetUsedBytes(), state.Dynamic.GetCapacity()};
}

void RenderGraphFramePipeline::SetGpuProfiling(FrameSlot& slot, RDGGpuProfilingMode mode, uint64_t sequence) noexcept {
    auto& state = *_slotStates.at(slot.GetIndex());
    state.BindFrame(slot);
    state.PendingProfiling = mode;
    state.PendingUserSequence = sequence;
}

Nullable<const RDGGpuTimingSnapshot*> RenderGraphFramePipeline::GetCompletedGpuTiming(const FrameSlot& slot) const noexcept {
    const auto& state = *_slotStates.at(slot.GetIndex());
    return state.TimingReady ? &state.Timing : nullptr;
}

void RenderGraphFramePipeline::SlotState::ReadTiming(FrameSlot& slot) noexcept {
    if (!QueryCount) return;
    const auto size = uint64_t{QueryCount} * sizeof(uint64_t);
    QueryCount = 0;
    const auto bits = slot.GetQueue().GetTimestampValidBits();
    const auto period = Queries->GetTimestampCalibration(&slot.GetQueue()).TickPeriodNs;
    if (!bits || bits > 64 || !std::isfinite(period) || period <= 0) return;
    if (!Readback->InvalidateMappedRange({0, size})) return;
    const auto* ticks = MappedTicks.Get();
    const uint64_t mask = std::numeric_limits<uint64_t>::max() >> (64 - bits);
    const auto elapsed = [&](size_t first) {
        const double ns = static_cast<double>((ticks[first + 1] - ticks[first]) & mask) * period;
        return ns >= static_cast<double>(std::numeric_limits<uint64_t>::max()) ? std::numeric_limits<uint64_t>::max() : static_cast<uint64_t>(ns);
    };
    Timing.TotalNanoseconds = elapsed(0);
    for (size_t i = 0; i < Timing.Passes.size(); ++i) Timing.Passes[i].Nanoseconds = elapsed(2 + 2 * i);
    Timing.Status = RDGGpuTimingStatus::Valid;
    TimingReady = true;
    RADRAY_PROFILE_PLOT("RadRay.RDG.GpuNanoseconds", static_cast<double>(Timing.TotalNanoseconds));
}

void RenderGraphFramePipeline::OnFrameSlotRetired(FrameSlot&, const RDGGpuTimingSnapshot&) noexcept {}

void RenderGraphFramePipeline::OnSlotRetired(FrameSlot& slot, bool deviceLost) noexcept {
    auto& state = *_slotStates[slot.GetIndex()];
    if (!deviceLost) state.ReadTiming(slot);
    if (deviceLost || slot.GetDevice().IsDeviceLost()) {
        state.Timing.Status = RDGGpuTimingStatus::DeviceLost;
        state.TimingReady = false;
    }
    if (!state.TimingReady) {
        state.Timing.TotalNanoseconds = 0;
        state.Timing.Passes.clear();
    }
    state.QueryCount = 0;
    OnFrameSlotRetired(slot, state.Timing);
}

RenderGraphFramePipeline::RenderGraphFramePipeline(DeviceContext& device, uint32_t slotCount, uint64_t uploadPageSize) : _device(device), _constraints(device.GetRDGConstraints()) {
    if (slotCount == 0 || uploadPageSize == 0) RADRAY_ABORT("RenderGraphFramePipeline: slot count and upload page size must be positive");
    _slotStates.reserve(slotCount);
    for (uint32_t index = 0; index < slotCount; ++index) {
        _slotStates.push_back(make_unique<SlotState>(device.GetDevice(), uploadPageSize));
    }
}

RenderGraphFramePipeline::~RenderGraphFramePipeline() noexcept {
    for (auto* presenter : _presenters) presenter->_registeredPipeline = nullptr;
}

void RenderGraphFramePipeline::RegisterPresenter(SurfacePresenter& presenter) {
    if (presenter._registeredPipeline.Get() == this) return;
    if (presenter._registeredPipeline || &presenter._device != &_device ||
        (_scheduler && (_scheduler.Get()->_running || _scheduler.Get()->_transitioning)))
        RADRAY_ABORT("RenderGraphFramePipeline: invalid presenter registration or frame reentry");
    if (presenter._swapChain && !presenter._slotAcquireSemaphores.empty() && presenter._slotAcquireSemaphores.size() != _slotStates.size())
        presenter._hardRecreate = true;
    _presenters.push_back(&presenter);
    presenter._registeredPipeline = this;
}

void RenderGraphFramePipeline::UnregisterPresenter(SurfacePresenter& presenter) noexcept {
    if (presenter._registeredPipeline.Get() != this) return;
    if (_scheduler && (_scheduler.Get()->_running || _scheduler.Get()->_transitioning))
        RADRAY_ABORT("RenderGraphFramePipeline: unregister presenters outside frame callbacks");
    if (_scheduler && (presenter._submitted || presenter._hasQueuedPresent || (presenter.HasAcquiredFrame() && _device.GetDevice().IsDeviceLost())))
        _scheduler.Get()->DrainSubmittedCommands();
    presenter._submitted = false;
    std::erase(_presenters, &presenter);
    presenter._registeredPipeline = nullptr;
}

bool RenderGraphFramePipeline::HasOffscreenWork() const noexcept { return _presenters.empty(); }
bool RenderGraphFramePipeline::AllowPresentWait() const noexcept { return !HasOffscreenWork(); }

bool RenderGraphFramePipeline::PreparePresenters(bool& needDrain) noexcept {
    needDrain = false;
    bool runnable = HasOffscreenWork();
    for (auto* presenter : _presenters)
        if (presenter->PrepareSurface(needDrain)) runnable = true;
    return runnable;
}

bool RenderGraphFramePipeline::RecreatePresenters() noexcept {
    for (auto* presenter : _presenters)
        if (!presenter->BuildSwapChain(static_cast<uint32_t>(_slotStates.size()))) return false;
    return true;
}

gpu::SwapChainStatus RenderGraphFramePipeline::AcquirePresenters(FrameSlot& slot) noexcept {
    using Clock = std::chrono::steady_clock;
    using Status = gpu::SwapChainStatus;
    if (slot.GetIndex() >= _slotStates.size()) RADRAY_ABORT("RenderGraphFramePipeline: invalid slot index");
    const bool offscreen = HasOffscreenWork();
    const bool allowWait = AllowPresentWait();
    const auto visible = std::ranges::count_if(_presenters, [](auto* presenter) { return presenter->CanAcquire(); });
    const auto bounded = [&slot](SurfacePresenter& presenter) {
        const auto now = Clock::now();
        const auto capacity = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now).count();
        const auto budget = std::min<uint64_t>(presenter._config.PresentWaitTimeoutMs, static_cast<uint64_t>(capacity));
        return presenter.TryAcquire(slot, now + std::chrono::milliseconds{static_cast<int64_t>(budget)});
    };
    bool acquired = false;
    for (auto* presenter : _presenters) {
        if (!presenter->CanAcquire()) continue;
        const auto result = visible == 1 && allowWait ? bounded(*presenter) : presenter->TryAcquire(slot, Clock::now());
        if (result == Status::DeviceLost) return result;
        acquired |= presenter->HasAcquiredFrame();
    }
    if (allowWait && !acquired && visible > 1) {
        for (size_t offset = 0; offset < _presenters.size(); ++offset) {
            const auto index = (_pacingCursor + offset) % _presenters.size();
            if (!_presenters[index]->CanAcquire()) continue;
            auto& selected = *_presenters[index];
            _pacingCursor = (index + 1) % _presenters.size();
            if (bounded(selected) == Status::DeviceLost) return Status::DeviceLost;
            acquired = selected.HasAcquiredFrame();
            for (auto* other : _presenters) {
                if (other == &selected || !other->CanAcquire()) continue;
                if (other->TryAcquire(slot, Clock::now()) == Status::DeviceLost) return Status::DeviceLost;
                acquired |= other->HasAcquiredFrame();
            }
            break;
        }
    }
    return acquired || offscreen ? Status::Success : Status::RetryLater;
}

void RenderGraphFramePipeline::ValidateAcquiredImports(FrameSlot& slot, RDGSubmitPlan& plan) {
    const auto imports = plan.GetBackBufferImports();
    const auto submit = plan.Build();
    _submittedPresenters.clear();
    for (auto* presenter : _presenters) {
        if (!presenter->_frame) continue;
        const auto& frame = presenter->_frame->Import;
        const auto matching = std::ranges::count_if(imports, [&](const auto& item) {
            return item.ViewCacheContext == presenter && item.ResolveCachedView == frame.ResolveCachedView &&
                   item.AcquiredFrameId == slot.GetFrameId() && item.Target == frame.Target &&
                   item.VulkanAcquireSemaphore == frame.VulkanAcquireSemaphore && item.VulkanReleaseSemaphore == frame.VulkanReleaseSemaphore;
        });
        if (matching != 1 || (frame.VulkanAcquireSemaphore &&
                              (std::ranges::count(submit.VulkanWaitSemaphores, frame.VulkanAcquireSemaphore.Get(), &gpu::VulkanBinarySemaphoreWaitDescriptor::Target) != 1 ||
                               std::ranges::count(submit.VulkanSignalSemaphores, frame.VulkanReleaseSemaphore.Get()) != 1)))
            RADRAY_ABORT("RenderGraphFramePipeline: final submission must import every acquired surface exactly once");
        _submittedPresenters.push_back(presenter);
    }
    const auto managed = std::ranges::count_if(imports, [](const auto& item) { return item.AcquiredFrameId.has_value(); });
    if (static_cast<size_t>(managed) != _submittedPresenters.size())
        RADRAY_ABORT("RenderGraphFramePipeline: final submission contains a stale or foreign surface");
}

bool RenderGraphFramePipeline::PresentSubmitted() noexcept {
    for (auto* presenter : _submittedPresenters)
        if (presenter->PresentFrame() == gpu::SwapChainStatus::DeviceLost) {
            _submittedPresenters.clear();
            return false;
        }
    _submittedPresenters.clear();
    return true;
}

void RenderGraphFramePipeline::Extract(FrameSlot& slot) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.FramePipeline.Extract");
    if (slot.GetIndex() >= _slotStates.size()) RADRAY_ABORT("RenderGraphFramePipeline: invalid slot index");
    auto& state = *_slotStates[slot.GetIndex()];
    state.BindFrame(slot);
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.FramePipeline.ExtractFrameData");
        ExtractFrameData(slot);
    }
    RDGBuilder graph{slot, _constraints};
    {
        RADRAY_PROFILE_SCOPE_N("RadRay.FramePipeline.SetupGraph");
        SetupGraph(graph, slot);
    }
    state.CompiledGraph = graph.Compile();
    if (!state.CompiledGraph) RADRAY_ABORT("RenderGraphFramePipeline: RDG compile failed");
    for (const auto pass : state.CompiledGraph->GetAliveMeshPasses()) {
        RADRAY_PROFILE_SCOPE_N("RadRay.FramePipeline.ExtractMeshPass");
        RADRAY_PROFILE_PLOT("RadRay.FramePipeline.MeshPassId", static_cast<int64_t>(pass.Value));
        ExtractMeshPass(pass, slot, slot.GetPassDrawList(pass));
    }
}

void RenderGraphFramePipeline::ExtractMeshPass(MeshPassId pass, FrameSlot&, MeshPassFrameDrawList&) noexcept {
    RADRAY_ABORT("RenderGraphFramePipeline: alive mesh pass {} requires an ExtractMeshPass implementation", pass.Value);
}

void RenderGraphFramePipeline::Prepare(FrameSlot& slot) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.FramePipeline.Prepare");
    auto& state = *_slotStates[slot.GetIndex()];
    if (state.AbandonIfLost(slot)) return;
    if (!state.CompiledGraph) RADRAY_ABORT("RenderGraphFramePipeline: no extracted graph");
    for (const auto pass : state.CompiledGraph->GetAliveMeshPasses()) slot.GetPassDrawList(pass).SortVisibleCommands();
    state.TransientPool.BeginFrame();
    state.Staging.BeginFrame();
    state.Dynamic.BeginFrame();
    const bool prepared = state.CompiledGraph->Prepare(slot, state.TransientPool, state.Staging, state.Dynamic);
    if (state.AbandonIfLost(slot)) return;
    if (!prepared) RADRAY_ABORT("RenderGraphFramePipeline: RDG Prepare failed");
    state.PrepareTiming(slot);
    if (state.AbandonIfLost(slot)) return;
    state.Command = slot.AcquireCommandBuffer();
    if (state.AbandonIfLost(slot)) return;
    if (!state.Command) RADRAY_ABORT("RenderGraphFramePipeline: cannot acquire command buffer");
}

void RenderGraphFramePipeline::Record(FrameSlot& slot) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.FramePipeline.Record");
    auto& state = *_slotStates[slot.GetIndex()];
    if (state.AbandonIfLost(slot)) return;
    if (!state.Command || !state.CompiledGraph) RADRAY_ABORT("RenderGraphFramePipeline: graph not prepared");
    state.Command->Begin();
    if (state.AbandonIfLost(slot)) return;
    if (state.QueryCount) {
        state.Command->ResetQueryPool(state.Queries.get(), 0, state.QueryCount);
        state.Command->WriteTimestamp({state.Queries.get(), gpu::QueryPipelineStage::Top, 0});
    }
    const bool recorded = state.CompiledGraph->Record(*state.Command, state.QueryCount > 2 ? state.Queries.get() : nullptr);
    if (!recorded && !slot.GetDevice().IsDeviceLost()) RADRAY_ABORT("RenderGraphFramePipeline: RDG Record failed");
    if (recorded && state.QueryCount && !slot.GetDevice().IsDeviceLost()) {
        state.Command->WriteTimestamp({state.Queries.get(), gpu::QueryPipelineStage::Bottom, 1});
        const gpu::ResourceBarrierDescriptor before = gpu::BarrierBufferDescriptor{state.Readback.get(), state.ReadbackState, gpu::BufferState::CopyDestination};
        state.Command->ResourceBarrier(std::span{&before, 1});
        state.Command->ResolveQueryData({state.Queries.get(), 0, state.QueryCount, state.Readback.get(), 0});
        const gpu::ResourceBarrierDescriptor after = gpu::BarrierBufferDescriptor{state.Readback.get(), gpu::BufferState::CopyDestination, gpu::BufferState::HostRead};
        state.Command->ResourceBarrier(std::span{&after, 1});
    }
    state.Command->End();
    state.AbandonIfLost(slot);
}

bool RenderGraphFramePipeline::SubmitFrame(FrameSlot& slot, RDGSubmitPlan& plan) noexcept {
    return slot.GetQueue().Submit(plan.Build());
}

bool RenderGraphFramePipeline::Submit(FrameSlot& slot) noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.FramePipeline.Submit");
    auto& state = *_slotStates[slot.GetIndex()];
    gpu::CommandBuffer* commands[]{state.Command.Get()};
    auto plan = state.CompiledGraph->CreateSubmitPlan(commands);
    ValidateAcquiredImports(slot, plan);
    const bool submitted = SubmitFrame(slot, plan);
    if (submitted) {
        for (auto* presenter : _submittedPresenters) presenter->_submitted = true;
        if (state.QueryCount) state.ReadbackState = gpu::BufferState::HostRead;
        state.CompiledGraph->CommitSubmittedStates();
        state.Timing.UserSequence = state.PendingUserSequence;
        state.ClearPending();
    } else {
        state.CompiledGraph = nullptr;
        state.Command = nullptr;
    }
    return submitted;
}

}  // namespace radray
