#include <radray/runtime/frame_scheduler.h>

#include <limits>

#include <radray/runtime/frame_pipeline.h>
#include <radray/runtime/frame_slot.h>
#include <radray/logger.h>
#include <radray/profiler.h>
#include <radray/scope_guard.h>

namespace radray {

Nullable<unique_ptr<FrameScheduler>> FrameScheduler::Create(DeviceContext& device, unique_ptr<FramePipeline> pipeline, uint32_t slotCount, Nullable<std::pmr::memory_resource*> memoryUpstream) {
    if (!pipeline) {
        RADRAY_ERR_LOG("FrameScheduler: pipeline is null");
        return nullptr;
    }
    if (slotCount == 0) {
        RADRAY_ERR_LOG("FrameScheduler: slot count must be positive");
        return nullptr;
    }
    vector<unique_ptr<FrameSlot>> slots;
    slots.reserve(slotCount);
    for (uint32_t index = 0; index < slotCount; ++index) {
        auto slot = FrameSlot::Create(device, index, memoryUpstream);
        if (!slot) return nullptr;
        slots.push_back(slot.Release());
    }
    return unique_ptr<FrameScheduler>{new FrameScheduler{std::move(pipeline), std::move(slots)}};
}

FrameScheduler::FrameScheduler(unique_ptr<FramePipeline> pipeline, vector<unique_ptr<FrameSlot>> slots) noexcept
    : _pipeline(std::move(pipeline)), _slots(std::move(slots)) {
    for (auto& slot : _slots) slot->_scheduler = this;
}

FrameScheduler::~FrameScheduler() noexcept {
    WaitIdle();
}

uint64_t FrameScheduler::GetNextFrameId() const noexcept { return _nextFrameId; }

uint32_t FrameScheduler::GetSlotCount() const noexcept { return static_cast<uint32_t>(_slots.size()); }

FrameSlot& FrameScheduler::BeginFrame() noexcept {
    if (_running || _transitioning) RADRAY_ABORT("FrameScheduler: reentrant BeginFrame");
    auto& slot = *_slots[_currentSlotIndex];
    if (_slotBegun) return slot;
    _transitioning = true;
    RADRAY_PROFILE_SCOPE_N("RadRay.FrameScheduler.BeginFrame");
    if (_nextFrameId == std::numeric_limits<uint64_t>::max()) {
        RADRAY_ABORT("FrameScheduler: frame IDs exhausted");
    }
    WaitSlot(slot);
    slot._sharedCompletion.reset();
    slot.ResetCommandStorage();
    slot.ResetFrameData();
    slot._frameId = _nextFrameId;
    _slotBegun = true;
#if RADRAY_IS_DEBUG
    slot._inFrameCallback = true;
#endif
    _transitioning = false;
    return slot;
}

Nullable<FrameSlot*> FrameScheduler::GetCurrentSlot() noexcept {
    return _slotBegun ? Nullable<FrameSlot*>{_slots[_currentSlotIndex].get()} : nullptr;
}

FrameRunResult FrameScheduler::RunFrame() noexcept {
    if (_running || _transitioning) RADRAY_ABORT("FrameScheduler: reentrant RunFrame");
    RADRAY_PROFILE_SCOPE_N("RadRay.FrameScheduler.RunFrame");
    RADRAY_PROFILE_PLOT("RadRay.FrameScheduler.Slot", static_cast<int64_t>(_currentSlotIndex));
    auto& device = _slots[_currentSlotIndex]->GetDevice();
    const auto lost = [&]() noexcept {
#if RADRAY_IS_DEBUG
        if (_slotBegun) _slots[_currentSlotIndex]->_inFrameCallback = false;
#endif
        return FrameRunResult::DeviceLost;
    };
    if (device.IsDeviceLost()) return lost();
    auto& slot = BeginFrame();
    if (device.IsDeviceLost()) return lost();
    _running = true;
    const auto finishRun = MakeScopeGuard([this]() noexcept { _running = false; });
#if RADRAY_IS_DEBUG
    const auto closeRegistration = MakeScopeGuard([&slot]() noexcept { slot._inFrameCallback = false; });
#endif
    const auto passes = _pipeline->GetMeshPassRegistrations();
    for (const auto& pass : passes) slot.GetPassDrawList(pass.Pass).SetSortMode(pass.SortMode);
    _pipeline->Extract(slot);
    if (!slot.GetDevice().IsDeviceLost()) _pipeline->Prepare(slot);
    if (!slot.GetDevice().IsDeviceLost()) _pipeline->Record(slot);
    const bool submitted = !slot.GetDevice().IsDeviceLost() && _pipeline->Submit(slot);
    if (!submitted) {
        if (!slot.GetDevice().IsDeviceLost()) RADRAY_ABORT("FrameScheduler: submission rejected on a healthy device");
        return lost();
    }
    FinishSubmission(slot);
    return !device.IsDeviceLost() ? FrameRunResult::Submitted : FrameRunResult::DeviceLost;
}

Nullable<gpu::Fence*> FrameScheduler::EnsureSubmissionFence() noexcept {
    if (!_submissionFence) {
        auto fence = GetDeviceContext().GetDevice().CreateFence();
        if (!fence) return nullptr;
        _submissionFence = fence.Release();
    }
    return _submissionFence.get();
}

std::optional<gpu::FenceSignalDescriptor> FrameScheduler::ReserveFrameCompletion(uint64_t frameId) noexcept {
    auto fence = EnsureSubmissionFence();
    if (!fence) return std::nullopt;
    if (_currentFrameCompletion && _currentFrameCompletion->first == frameId)
        return gpu::FenceSignalDescriptor{fence.Get(), _currentFrameCompletion->second};
    if (_nextSubmissionValue == std::numeric_limits<uint64_t>::max() - 1)
        RADRAY_ABORT("FrameScheduler: submission fence values exhausted");
    const auto value = ++_nextSubmissionValue;
    _currentFrameCompletion = {frameId, value};
    return gpu::FenceSignalDescriptor{fence.Get(), value};
}

std::optional<gpu::FenceSignalDescriptor> FrameScheduler::ReserveStandaloneCompletion() noexcept {
    auto fence = EnsureSubmissionFence();
    if (!fence) return std::nullopt;
    if (_nextSubmissionValue == std::numeric_limits<uint64_t>::max() - 1)
        RADRAY_ABORT("FrameScheduler: submission fence values exhausted");
    _currentFrameCompletion.reset();
    return gpu::FenceSignalDescriptor{fence.Get(), ++_nextSubmissionValue};
}

void FrameScheduler::RegisterSurfaceSubmission(FrameSlot& slot, gpu::FenceSignalDescriptor completion) noexcept {
    if (_running) return;
    // 同一图的多个窗口共用一次提交。任一窗口关闭前都会先退休该槽。
    if (!slot._standaloneCompletion) {
        if (GetCurrentSlot().Get() != &slot) RADRAY_ABORT("FrameScheduler: standalone submission outside the active slot");
        FinishSubmission(slot);
    }
    slot._standaloneCompletion = completion;
}

void FrameScheduler::FinishSubmission(FrameSlot& slot) noexcept {
#if RADRAY_IS_DEBUG
    slot._inFrameCallback = false;
#endif
    slot._inFlight = true;
    _slotBegun = false;
    _currentFrameCompletion.reset();
    ++_nextFrameId;
    _currentSlotIndex = (_currentSlotIndex + 1) % GetSlotCount();
}

DeviceContext& FrameScheduler::GetDeviceContext() const noexcept { return _slots.front()->_device; }

void FrameScheduler::DrainSubmission(uint32_t slotIndex, uint64_t frameId) noexcept {
    if (_running || _transitioning || slotIndex >= _slots.size()) RADRAY_ABORT("FrameScheduler: invalid submission drain");
    auto& slot = *_slots[slotIndex];
    if (slot.GetFrameId() != frameId || !slot._inFlight) return;
    _transitioning = true;
    WaitSlot(slot);
    slot._sharedCompletion.reset();
    slot.ResetCommandStorage();
    _transitioning = false;
}

void FrameScheduler::DrainSubmittedCommands() noexcept {
    if (_running || _transitioning) RADRAY_ABORT("FrameScheduler: reentrant drain");
    _transitioning = true;
    for (auto& slot : _slots) WaitSlot(*slot);
    const bool abandonCurrentCommands = _slots[_currentSlotIndex]->GetDevice().IsDeviceLost();
    for (auto& slot : _slots)
        if (!_slotBegun || slot->GetIndex() != _currentSlotIndex || abandonCurrentCommands) slot->ResetCommandStorage();
    _transitioning = false;
}

void FrameScheduler::WaitIdle() noexcept {
    if (_running || _transitioning) RADRAY_ABORT("FrameScheduler: reentrant WaitIdle");
    _transitioning = true;
    RADRAY_PROFILE_SCOPE_N("RadRay.FrameScheduler.WaitIdle");
    for (const auto& slot : _slots) WaitSlot(*slot);
    for (const auto& slot : _slots) slot->ResetCommandStorage();
    auto index = (_currentSlotIndex + (_slotBegun ? 1u : 0u)) % GetSlotCount();
    _slotBegun = false;
    _currentFrameCompletion.reset();
    // 按帧从旧到新清理；已开始但尚未提交的当前槽最后清理。
    for (uint32_t count = 0; count < GetSlotCount(); ++count) {
        _slots[index]->ResetFrameData();
        index = (index + 1) % GetSlotCount();
    }
    _transitioning = false;
}

void FrameScheduler::WaitSlot(FrameSlot& slot) noexcept {
    if (!slot._inFlight) return;
    RADRAY_PROFILE_SCOPE_N("RadRay.FrameScheduler.WaitSlot");
    if (const auto proof = slot._standaloneCompletion) {
        if (!slot.GetDevice().IsDeviceLost() && proof->Target->GetCompletedValue() < proof->Value)
            proof->Target->Wait(proof->Value);
        slot._standaloneCompletion.reset();
    } else {
        _pipeline->Wait(slot);
        _pipeline->OnSlotRetired(slot, slot.GetDevice().IsDeviceLost());
    }
    slot._sharedCompletion.reset();
    slot._inFlight = false;
}

}  // namespace radray
