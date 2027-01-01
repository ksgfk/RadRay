#pragma once

#include <optional>
#include <span>
#include <string_view>

#include <radray/intrusive_ptr.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/gpu/types.h>

namespace radray::gpu {

/// Keeps a cached render pass alive between preparation and command recording.
class RenderPassReservation {
public:
    virtual void Retain() noexcept = 0;
    virtual void Release() noexcept = 0;

protected:
    virtual ~RenderPassReservation() noexcept = default;
};

class VulkanBinarySemaphore : public GpuObject, public IDebugName {
public:
    ~VulkanBinarySemaphore() noexcept override = default;
};

struct VulkanBinarySemaphoreWaitDescriptor {
    VulkanBinarySemaphore* Target{nullptr};
    PipelineStages DstStages{PipelineStage::AllCommands};
};

struct VulkanSubmitDescriptor {
    std::span<const VulkanBinarySemaphoreWaitDescriptor> WaitSemaphores{};
    std::span<VulkanBinarySemaphore* const> SignalSemaphores{};
    // Optional explicit submission attribution (VK_NV_low_latency2 revision 3+).
    // Supply a nonzero present ID. The first untagged submit clears this queue's ID.
    std::optional<uint64_t> LatencyFrameId{};
};

class VulkanExtension : public DeviceExtension {
public:
    static constexpr std::string_view ExtensionName() noexcept { return "radray.gpu.vulkan"; }

    /// Reserve the execution key for a valid render scope. Validation checks attachments at
    /// preparation and again at consumption. Release reservations before destroying the device.
    virtual Nullable<IntrusivePtr<RenderPassReservation>> PrepareRenderPass(const RenderPassBeginDescriptor& desc) noexcept = 0;

    /// Begin using the supplied pass. A foreign or mismatched reservation fails without creating another pass.
    /// End the returned encoder with CommandBuffer::EndRenderPass.
    virtual Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(
        CommandBuffer* command, const RenderPassBeginDescriptor& desc, RenderPassReservation& reservation) noexcept = 0;

    virtual Nullable<unique_ptr<VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept = 0;

    /// Use a queue and live binary semaphores from this device. Each binary semaphore may
    /// appear at most once in each wait or signal list. Submit only finished commands recorded for the queue.
    virtual bool Submit(
        CommandQueue* queue,
        const CommandQueueSubmitDescriptor& desc,
        const VulkanSubmitDescriptor& vulkan = {}) noexcept = 0;

protected:
    ~VulkanExtension() noexcept override;
};

}  // namespace radray::gpu
