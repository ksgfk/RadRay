#include <radray/runtime/frame_pipeline.h>

namespace radray {

FramePipeline::~FramePipeline() noexcept = default;

bool FramePipeline::PreparePresenters(bool& needDrain) noexcept {
    needDrain = false;
    return true;
}
bool FramePipeline::RecreatePresenters() noexcept { return true; }
gpu::SwapChainStatus FramePipeline::AcquirePresenters(FrameSlot&) noexcept { return gpu::SwapChainStatus::Success; }
bool FramePipeline::PresentSubmitted() noexcept { return true; }

void FramePipeline::OnSlotRetired(FrameSlot&, bool) noexcept {}

std::span<const MeshPassRegistration> FramePipeline::GetMeshPassRegistrations() noexcept {
    return {};
}

}  // namespace radray
