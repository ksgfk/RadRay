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
    : _pipeline(std::move(pipeline)), _slots(std::move(slots)) { _pipeline->_scheduler = this; }

FrameScheduler::~FrameScheduler() noexcept {
    WaitIdle();
    _pipeline->_scheduler = nullptr;
}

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
    const auto lost = [this]() noexcept {
#if RADRAY_IS_DEBUG
        if (_slotBegun) _slots[_currentSlotIndex]->_inFrameCallback = false;
#endif
        return FrameRunResult::DeviceLost;
    };
    if (device.IsDeviceLost()) return lost();
    _transitioning = true;
    bool needDrain = false;
    const bool runnable = _pipeline->PreparePresenters(needDrain);
    _transitioning = false;
    if (!runnable) return device.IsDeviceLost() ? lost() : FrameRunResult::Skipped;
    if (needDrain) DrainSubmittedCommands();
    if (device.IsDeviceLost()) return lost();
    _transitioning = true;
    const bool healthy = _pipeline->RecreatePresenters();
    _transitioning = false;
    if (!healthy || device.IsDeviceLost()) return lost();
    auto& slot = BeginFrame();
    if (device.IsDeviceLost()) return lost();
    _running = true;
    const auto finishRun = MakeScopeGuard([this]() noexcept { _running = false; });
    const auto acquire = _pipeline->AcquirePresenters(slot);
    if (device.IsDeviceLost() || acquire == gpu::SwapChainStatus::DeviceLost) return lost();
    if (acquire == gpu::SwapChainStatus::RetryLater) return FrameRunResult::Skipped;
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
    slot._inFlight = true;
    _slotBegun = false;
    ++_nextFrameId;
    _currentSlotIndex = (_currentSlotIndex + 1) % GetSlotCount();
    return _pipeline->PresentSubmitted() && !device.IsDeviceLost() ? FrameRunResult::Submitted : FrameRunResult::DeviceLost;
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
    _pipeline->Wait(slot);
    _pipeline->OnSlotRetired(slot, slot.GetDevice().IsDeviceLost());
    slot._inFlight = false;
}

}  // namespace radray
