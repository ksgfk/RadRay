#pragma once

// 帧循环与所有权契约见 docs/architecture/runtime.md。

#include <span>
#include <radray/gpu/swap_chain.h>
#include <radray/nullable.h>

namespace radray {

class FrameSlot;
class FrameScheduler;
struct MeshPassRegistration;

class FramePipeline {
public:
    virtual ~FramePipeline() noexcept;

    // A pipeline without presenters runs offscreen by default.
    virtual bool PreparePresenters(bool& needDrain) noexcept;
    virtual bool RecreatePresenters() noexcept;
    virtual gpu::SwapChainStatus AcquirePresenters(FrameSlot& slot) noexcept;
    virtual bool PresentSubmitted() noexcept;

    // 同步更新缓存期间持续借用登记项与处理器。
    virtual std::span<const MeshPassRegistration> GetMeshPassRegistrations() noexcept;

    // 阶段串行执行，不得重入调度器；输入借用保持到 Submit 返回。
    // 帧错误不可恢复；正常返回表示该阶段全部完成。
    virtual void Extract(FrameSlot& slot) noexcept = 0;
    virtual void Prepare(FrameSlot& slot) noexcept = 0;
    // 仅录制已准备的数据；返回前关闭 encoder 并 End command buffer。
    virtual void Record(FrameSlot& slot) noexcept = 0;
    // 正常提交后才发布状态；保存本槽完成信息供 Wait 使用。
    virtual bool Submit(FrameSlot& slot) noexcept = 0;
    // 等待实际提交完成；返回后仍须重置命令存储才能释放帧内对象。
    virtual void Wait(FrameSlot& slot) noexcept = 0;
    // 调度器在 Wait 返回后、命令与帧对象回收前发布本槽的完成结果。
    virtual void OnSlotRetired(FrameSlot& slot, bool deviceLost) noexcept;

protected:
    friend class FrameScheduler;
    Nullable<FrameScheduler*> _scheduler{nullptr};
};

}  // namespace radray
