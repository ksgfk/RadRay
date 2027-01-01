#include <gtest/gtest.h>

#include <radray/gpu/low_latency.h>
#include <radray/gpu/swap_chain.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/low_latency_session.h>
#include <radray/runtime/surface_presenter.h>
#include <radray/types.h>
#include "test_fakes.h"

namespace radray {
namespace {

class LowLatencySessionTest : public testing::Test {
protected:
    test::FakeGpu _gpu;
    unique_ptr<FrameScheduler> _scheduler{FrameScheduler::Create(_gpu.Context, make_unique<test::CallbackPipeline>(), 2).Unwrap()};
    unique_ptr<SurfacePresenter> _presenter{SurfacePresenter::Create(_gpu.Context, *_scheduler, {gpu::NativeSurfaceType::Win32, nullptr, this}).Unwrap()};
};

TEST_F(LowLatencySessionTest, PresenterOwnsOneSessionEvenWithoutHardwareSupport) {
    auto session = _presenter->GetOrCreateLowLatencySession().Unwrap();
    EXPECT_FALSE(session->IsSupported());
    EXPECT_FALSE(session->IsActive());
    EXPECT_EQ(session->BeginFrame(), 1u);
    EXPECT_EQ(session->BeginFrame(), 2u);
    EXPECT_EQ(session, _presenter->GetOrCreateLowLatencySession().Get());
    _presenter->Shutdown();
    EXPECT_EQ(session->BeginFrame(), 0u);
    EXPECT_FALSE(session->Configure({LowLatencyMode::Reflex}));
    EXPECT_FALSE(_presenter->GetOrCreateLowLatencySession());
}

TEST_F(LowLatencySessionTest, ReflexIntervalIsIndependentOfLowLatencyAndBoost) {
    EXPECT_EQ((LowLatencyConfig{LowLatencyMode::Disabled, 8334}.GetSleepMode()), gpu::LatencySleepMode{});
    EXPECT_EQ((LowLatencyConfig{LowLatencyMode::ReflexOff, 8334}.GetSleepMode()), (gpu::LatencySleepMode{false, false, 8334}));
    EXPECT_EQ((LowLatencyConfig{LowLatencyMode::Reflex, 8334}.GetSleepMode()), (gpu::LatencySleepMode{true, false, 8334}));
    EXPECT_EQ((LowLatencyConfig{LowLatencyMode::ReflexBoost, 8334}.GetSleepMode()), (gpu::LatencySleepMode{true, true, 8334}));
}

TEST_F(LowLatencySessionTest, LogicalFramesAndSuspensionPreserveConfiguration) {
    auto session = _presenter->GetOrCreateLowLatencySession().Unwrap();
    EXPECT_EQ(session->GetState(), LowLatencySessionState::Disabled);
    EXPECT_EQ(session->GetCurrentFrameId(), 0u);
    EXPECT_EQ(session->Wait(0), LowLatencyWaitStatus::Unsupported);
    EXPECT_EQ(session->Wait(1), LowLatencyWaitStatus::Unsupported);
    EXPECT_EQ(session->BeginFrame(), 1u);
    EXPECT_EQ(session->Wait(1), LowLatencyWaitStatus::Skipped);
    EXPECT_TRUE(session->Configure({LowLatencyMode::ReflexBoost, 8334}));
    EXPECT_EQ(session->GetState(), LowLatencySessionState::PendingSwapChain);
    _presenter->NotifyHidden();
    EXPECT_EQ(session->GetState(), LowLatencySessionState::Suspended);
    EXPECT_FALSE(session->Configure({static_cast<LowLatencyMode>(100)}));
    EXPECT_EQ(session->GetRequestedConfig().Mode, LowLatencyMode::ReflexBoost);
    EXPECT_EQ(session->GetRequestedConfig().MinimumIntervalUs, 8334u);
    EXPECT_EQ(session->GetEffectiveMode(), LowLatencyMode::Disabled);
    EXPECT_EQ(session->Wait(1, 0), LowLatencyWaitStatus::Skipped);
    EXPECT_EQ(session->BeginFrame(), 2u);
    EXPECT_EQ(session->Wait(1), LowLatencyWaitStatus::Unsupported);
    EXPECT_EQ(session->Wait(3), LowLatencyWaitStatus::Unsupported);
    EXPECT_FALSE(session->QueryTiming(2));
    EXPECT_TRUE(session->Configure({}));
    EXPECT_EQ(session->GetState(), LowLatencySessionState::Disabled);
    EXPECT_EQ(session->GetCurrentFrameId(), 2u);
    EXPECT_EQ(session->BeginFrame(), 3u);
}

TEST_F(LowLatencySessionTest, DeviceLostIsTerminal) {
    _gpu.Device->Lost = true;
    EXPECT_FALSE(_presenter->GetOrCreateLowLatencySession());
    _gpu.Device->Lost = false;
    auto session = _presenter->GetOrCreateLowLatencySession().Unwrap();
    const auto frame = session->BeginFrame();
    _gpu.Device->Lost = true;
    EXPECT_EQ(session->Wait(frame), LowLatencyWaitStatus::DeviceLost);
    _gpu.Device->Lost = false;
    EXPECT_FALSE(session->Configure({LowLatencyMode::Reflex}));
    EXPECT_EQ(session->GetState(), LowLatencySessionState::DeviceLost);
    EXPECT_EQ(session->Wait(frame), LowLatencyWaitStatus::DeviceLost);
    _presenter->Shutdown();
    EXPECT_EQ(session->GetState(), LowLatencySessionState::DeviceLost);
}

}  // namespace
}  // namespace radray
