#pragma once

// 帧循环与所有权契约见 docs/architecture/runtime.md。

#include <cstdint>
#include <memory_resource>
#include <optional>
#include <utility>

#include <radray/gpu/types.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/runtime/frame_pipeline.h>

namespace radray {

class DeviceContext;
class FrameSlot;

enum class FrameRunResult : uint8_t { Submitted,
                                      Skipped,
                                      DeviceLost };

class FrameScheduler final {
public:
    ~FrameScheduler() noexcept;

    FrameScheduler(const FrameScheduler&) = delete;
    FrameScheduler& operator=(const FrameScheduler&) = delete;
    FrameScheduler(FrameScheduler&&) = delete;
    FrameScheduler& operator=(FrameScheduler&&) = delete;

    // 进入时即接管 pipeline；槽数必须为正数，创建后保持不变。
    // DeviceContext 必须晚于本调度器销毁。
    // 可选 memoryUpstream 被各槽线性存储和临时 pool 借用，必须晚于调度器销毁；空值使用槽内 RadRay 堆适配器。
    static Nullable<unique_ptr<FrameScheduler>> Create(DeviceContext& device, unique_ptr<FramePipeline> pipeline, uint32_t slotCount = 2, Nullable<std::pmr::memory_resource*> memoryUpstream = nullptr);

    DeviceContext& GetDeviceContext() const noexcept;
    // 槽仍持有指定提交时才将其退休，保留已开始帧的数据。
    void DrainSubmission(uint32_t slotIndex, uint64_t frameId) noexcept;
    // 已开始或即将开始的帧号，查询不等待也不打开帧槽。
    uint64_t GetNextFrameId() const noexcept;
    uint32_t GetSlotCount() const noexcept;

    // 在内容更新和上传准备之前，等待并回收下一槽。
    // 重复调用保留全部准备结果，直到提交当前帧或 WaitIdle。
    FrameSlot& BeginFrame() noexcept;
    // 返回已开始的槽。提交成功后清空；设备丢失时保留到 WaitIdle。
    Nullable<FrameSlot*> GetCurrentSlot() noexcept;

    // 串行驱动图提交。Submitted 的 GPU 工作随后由 Wait 退休。
    // RunFrame 期间管线的外部输入必须存活且只读；返回时结束借用。
    // 被引用的 GPU 资源须存活到命令分配器重置，其生命周期独立于 CPU 命令数据。
    FrameRunResult RunFrame() noexcept;
    // 退休已提交槽并重置命令存储，保留全部槽登记的帧数据。
    void DrainSubmittedCommands() noexcept;

    // 等待所有已接收帧完成，再清空命令录制、CPU 数据与槽内对象。
    // 全部命令存储先重置，再按帧从旧到新清理槽；未提交的当前槽最后清理。
    // 不改变下一槽索引；重复调用不会再次等待已完成的帧。
    void WaitIdle() noexcept;

private:
    friend class FrameSlot;
    friend class SurfacePresenter;
    FrameScheduler(unique_ptr<FramePipeline> pipeline, vector<unique_ptr<FrameSlot>> slots) noexcept;

    Nullable<gpu::Fence*> EnsureSubmissionFence() noexcept;
    std::optional<gpu::FenceSignalDescriptor> ReserveFrameCompletion(uint64_t frameId) noexcept;
    std::optional<gpu::FenceSignalDescriptor> ReserveStandaloneCompletion() noexcept;
    void RegisterSurfaceSubmission(FrameSlot& slot, gpu::FenceSignalDescriptor completion) noexcept;
    void FinishSubmission(FrameSlot& slot) noexcept;
    void WaitSlot(FrameSlot& slot) noexcept;

    // 析构时等待并清理全部槽；须先释放各槽的命令录制，再销毁流水线与共享围栏资源。
    unique_ptr<FramePipeline> _pipeline;
    unique_ptr<gpu::Fence> _submissionFence;
    vector<unique_ptr<FrameSlot>> _slots;
    uint64_t _nextFrameId{0};
    uint64_t _nextSubmissionValue{0};
    std::optional<std::pair<uint64_t, uint64_t>> _currentFrameCompletion;
    uint32_t _currentSlotIndex{0};
    bool _slotBegun{false};
    bool _running{false};
    bool _transitioning{false};
};

}  // namespace radray
