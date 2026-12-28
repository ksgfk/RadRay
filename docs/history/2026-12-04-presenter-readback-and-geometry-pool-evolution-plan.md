> - 适用: 查阅与实施 RadRay 在 RHI 呈现队列世代校验、Runtime 表面呈现解耦收口、异步读回暂存淘汰及几何池阶梯扩容上的演进计划
> - 权威: 基于 `25198fb7` 经 `/grill-me` 逐项对齐与静态边界复审定稿的设计与实施计划，不作为当前契约；落地后同步 [RHI 与后端](../architecture/render-rhi.md) 与 [Rendering runtime](../architecture/runtime.md)
> - 锚点: `modules/gpu/include/radray/gpu/swap_chain.h`, `modules/gpu_impl/src/rhi_validation.cpp`, `modules/runtime/include/radray/runtime/surface_presenter.h`, `modules/runtime/src/surface_presenter.cpp`, `modules/runtime/include/radray/runtime/render_graph_pipeline.h`, `modules/runtime/src/render_graph_pipeline.cpp`, `modules/runtime/include/radray/runtime/readback_queue.h`, `modules/runtime/src/readback_queue.cpp`, `modules/runtime/include/radray/runtime/geometry_buffer_pool.h`, `modules/runtime/src/geometry_buffer_pool.cpp`

# RHI 呈现队列世代校验与 Runtime 呈现、读回及几何池收敛演进计划

## 状态、基线与范围

- 记录日期：`2026-12-04`
- 基线提交：`develop` 分支 `25198fb7`（`25198fb798de0eda5915444b012e9ba9312612be`）
- 状态：已完成 `/grill-me` 全部分支对齐及静态边界复审，归档时尚未修改源码；代码落地并通过全套测试后再同步更新 `docs/architecture/`。
- 背景与动机：下游嵌入式宿主在接入 `237dcdbc` 落地的独立交换链扩展与 `SurfacePresenter` 时，暴露出四处上下游契约摩擦与内存驻留问题：
  1. **D3D12 交换链销毁的呈现队列尾同步归属缺失**：RHI `SwapChain` 采用显式零等待的不可变契约，要求调用方在销毁前完成访问后备缓冲的全部队列工作。然而在 Runtime `FrameScheduler::RunFrame()` 中，槽完成围栏在 `Submit(slot)` 发出，而 `PresentSubmitted()` 随后才调用 `SwapChain::Present()`；在 D3D12 下 DXGI 会向 `PresentQueue` 追加翻页命令。`SurfacePresenter` 重建或注销时仅调用 `DrainSubmittedCommands()` 等待槽完成围栏，未等待 `Present()` 入队工作，导致连续改变窗口尺寸时 D3D12 调试层报告旧后备缓冲仍被 Direct 队列引用，且 `rhi_validation` 未拦截该违规。
  2. **VSync 呈现等待预算与离屏兜底执行耦合**：`RenderGraphFramePipeline::AcquirePresenters` 将单布尔虚函数 `HasOffscreenWork()` 同时用于“取图未就绪时是否继续执行离屏图”与“是否禁用 `PresentWaitTimeoutMs` 退化为 `0 ms` 轮询”。同时具备前台 VSync 呈现与常驻离屏渲染任务的宿主无法在单趟 `RunFrame()` 内兼顾二者，被迫以假状态调用两遍 `RunFrame()`。
  3. **缺少保留信号量的显式强制重建入口**：Wayland 窗口隐藏重显等场景需强制重建底层交换链；`SurfacePresenter` 内部虽有 `_hardRecreate`，却只公开了仅在无链时生效的 `RequestCreateRetry()`，迫使宿主在帧中整对象销毁重建 `SurfacePresenter`。
  4. **异步读回池与常驻几何池的内存水位刚性**：`AsyncReadbackQueue` 的 `_free` 暂存池缺少类似 `StagingBufferPool` / `RDGTransientResourcePool` 的 8 帧滑动窗口空闲淘汰与过大缓冲桶边界，单次高分辨率截图会永久滞留大块 `HostReadBack` 内存；`VertexBufferPool` / `IndexBufferPool` 仅支持固定单页容量，大页配置在小场景下产生百兆至 GiB 级的首帧显存提交尖峰。

---

## 一、已确认的架构决策与取舍

| 编号 | 主题 | 已确认结论与理由 |
|---|---|---|
| **R1** | **RHI 维持显式契约 + 校验层呈现队列世代拦截** | **不在 `SwapChainD3D12::Destroy()` 内暗藏 `CommandQueue::Wait()`**，严格维持 `<radray/gpu/swap_chain.h>`“销毁前由上层完成访问后备缓冲的全部队列工作（含实际入队在 `PresentQueue` 上的 `Present` 操作）”的显式 RHI 原则。同步增强 `rhi_validation.cpp`：为 `QueueValidation`、`FenceValidation` 与 `SwapChainValidation` 增加精确的队列提交/呈现世代（epoch）追踪（仅对 `Success`/`Suboptimal` 的已入队 `Present` 记世代，剔除 CPU `Fence::Signal` 覆盖的未定信号并支持跨队列 `WaitFences` 传递完成水位）；非 Vulkan 后端在未观察到 `PresentQueue` 越过末次已入队 `Present` 世代前销毁健康 `SwapChain`，由校验层确定性 `Reject` 报错。 |
| **R2** | **Runtime `SurfacePresenter::DropSwapChain()` 呈现队列收口** | 由真正持有交换链与驱动 `PresentFrame()` 的上层 `SurfacePresenter` 负责履行 RHI 销毁前置条件。`SurfacePresenter` 记录 `bool _hasQueuedPresent{false}`（仅当设备未丢失且 `Present` 返回 `Success` 或 `Suboptimal` 时置 `true`，`RetryLater` 等未入队状态保持原值）；在 `BuildSwapChain()` 重建与 `Shutdown()` 关闭调用 `DropSwapChain()` 时，沿用现有 `DrainSubmittedCommands()` 排空已提交在途槽（保留健康设备上已 `BeginFrame` 当前槽的预录制命令），先清空 `_views` 释放全部后备缓冲视图，随后若 `!_device.GetDevice().IsDeviceLost() && _device.GetDevice().GetBackend() == gpu::GpuBackend::D3D12 && _hasQueuedPresent` 则执行一次 `_device.GetQueue().Wait()` 并清零标志，最后销毁 `_swapChain`。稳态每帧**零额外 `Fence::Signal` 开销**，同时完整保留 Vulkan `VK_EXT_swapchain_maintenance1` 零队列空闲重建路径。 |
| **R3** | **正交拆分无参 `AllowPresentWait()` 与 `HasOffscreenWork()`，补齐 `RequestRecreate()`** | ① `RenderGraphFramePipeline` 新增无参虚函数 `virtual bool AllowPresentWait() const noexcept`（默认返回 `!HasOffscreenWork()`，100% 兼容现有后台离线计算不阻塞窗口等待的契约与单测；保持无参签名，不把 `offscreen` 塞入参数以维持概念正交）。交互式渲染宿主可同时覆写 `HasOffscreenWork()`（按当批是否存在非上屏任务返回）与 `AllowPresentWait() { return true; }`，使单趟 `RunFrame()` 正常享受 `PresentWaitTimeoutMs` 预算，且在 `RetryLater`/`SurfaceLost`/`RequireRecreate` 未取到图时原地跳过后备缓冲导入、单趟跑完离屏 RDG。② `SurfacePresenter` 新增公开方法 `void RequestRecreate() noexcept`（若 `_swapChain` 存在则置 `_hardRecreate = true`，同时置 `_createBlocked = false`），供宿主在 Wayland 重显等时机请求下一次 `RunFrame()` 按标准排空流程重建交换链并复用槽级 `acquire` 信号量。 |
| **R4** | **`AsyncReadbackQueue` 独立 8 帧空闲淘汰与桶上限复用** | **保持 `AsyncReadbackQueue` 与 `RenderGraphFramePipeline` 完全解耦**（不在帧管线内增加读回队列注册或耦合钩子）。对齐 `RDGTransientResourcePool` 的 8 帧窗口与容量桶上限策略：① 在 `AsyncReadbackQueue::Storage` 中记录 `uint32_t IdleFrames{0}`，新增 `void BeginFrame() noexcept`，由持有该队列的宿主在每帧实际建图阶段（如 `ExtractFrameData` / `SetupGraph`，`RunFrame()` 因 `RetryLater` 返回 `Skipped` 时天然不触发）调用一次，递增 `_free` 项的 `IdleFrames` 并移除 `>= 8` 的缓冲；② `Reserve` 仅复用不超过请求容量桶上限的空闲缓冲（避免后续 4 字节小读回反复借用单次截图留下的数十 MiB 大缓冲而使其永不淘汰），并移除未命中时盲删 `_free.back()` 的旧逻辑。 |
| **R5** | **几何子分配池可选指数阶梯页容量** | 在 `VertexBufferPoolDescriptor` 与 `IndexBufferPoolDescriptor` 中分别新增可选上限字段 `uint32_t MaxPageVertexCapacity{0}` 与 `uint32_t MaxPageIndexCapacity{0}`。`0` 或等于初始 `Page*Capacity` 时保持原有固定单页容量行为不变；显式传入非零且小于 `Page*Capacity` 的值时 `Create` 直接校验失败返回 `nullptr`。当 `MaxPage*Capacity > Page*Capacity` 时，槽位 `slot` 新建提交页的目标元素容量在 **`uint64_t`** 域按指数倍增并提前饱和截断至 `MaxPageCapacity`（防 `uint32_t` 左移溢出回绕），再受大单次请求 `std::max(..., count)`、设备非零 `MaxBufferSize` 及顶点流 `uint32_t` 字节上限约束。`GeometryPage` 与 `TrimEmptyPages()` 按单页实际 `Allocator.GetCapacity()` 独立核账，对 `O(1)` 容量统计与空页回收完全透明。 |

---

## 二、分模块详细接口与实现规格

### 1. RHI 契约注释与校验层（`modules/gpu` & `modules/gpu_impl`）

1. **`modules/gpu/include/radray/gpu/swap_chain.h`**：
   - 在 `SwapChain` 类契约注释中明确：非 Vulkan 后端返回 `Success` 或 `Suboptimal` 的 `Present` 会向 `PresentQueue` 入队访问当前后备缓冲的呈现操作；健康设备销毁 `SwapChain` 前，调用方须确保 `PresentQueue` 已完成最后一次已入队 `Present` 及其前的相关提交（通过 `PresentQueue->Wait()`，或等待在末次 `Present` 之后由 GPU 队列直接或经跨队列 `WaitFences` 传递发信完成的 `Fence`）。
2. **`modules/gpu_impl/src/rhi_validation.cpp`**：
   - `QueueValidation` 新增原子单调计数 `SubmittedEpoch{0}` 与已完成水位 `CompletedEpoch{0}`。
   - `FenceValidation` 在 `SignalMutex` 保护下维护待确认的 GPU 队列信号表 `PendingGpuSignals`（每项含 `uint64_t Value` 与传递队列世代集 `vector<pair<QueueValidation*, uint64_t>> QueueEpochs`，同一设备队列数极少，按队列指针去重取最大世代）：
     - **`QueueValidation::Submit`**：先在锁下收集 `desc.WaitFences` 中满足 `record.Value <= wait.Value` 的全部有效 GPU 信号所携带的 `QueueEpochs`（支持队列 A 发信 `F` → 队列 B 等 `F` 后发信 `G` → CPU 等 `G` 的跨队列传递同步）；原生 `Real()->Submit` 成功后推进 `const uint64_t epoch = ++SubmittedEpoch;`，将 `{this, epoch}` 并入传递集合，并为 `desc.SignalFences` 中的每个目标围栏登记 `{signal.Value, queueEpochs}`；
     - **`FenceValidation::Signal(uint64_t value)`（CPU 端发信）**：原生 `Real()->Signal(value)` 成功后，**移除 `PendingGpuSignals` 中所有 `record.Value <= value` 的条目而不推进任何队列的 `CompletedEpoch`**，防止宿主 CPU 写围栏被误判为 GPU 呈现队列已执行完毕；
     - **`QueueValidation::Wait()`**：原生调用成功后，将自身 `CompletedEpoch` 原子推进（取 `max`）至当前 `SubmittedEpoch`；
     - **`FenceValidation` 完成观测**（`GetCompletedValue()`、`Wait()`、`WaitForStatus()`）：查询原生完成值 `completed` 后，在 `SignalMutex` 下遍历 `PendingGpuSignals`；对所有 `record.Value <= completed` 的条目，将其 `QueueEpochs` 中各队列的 `CompletedEpoch` 原子推进至 `max(CompletedEpoch, qEpoch)` 并移除该已退休条目。
   - `SwapChainValidation` 保存 `QueueValidation* PresentQueueWrapper` 与 `uint64_t LastPresentEpoch{0}`：
     - 非 Vulkan 后端在 `Present` 调用原生呈现后，若设备未丢失且 `result.Status == SwapChainStatus::Success || result.Status == SwapChainStatus::Suboptimal`（排除 `RetryLater` 等未实际入队的返回状态），推进 `LastPresentEpoch = ++PresentQueueWrapper->SubmittedEpoch`；
     - `Destroy()` 在 `!Vulkan && !Context->NativeDevice->IsDeviceLost() && LastPresentEpoch > PresentQueueWrapper->CompletedEpoch.load()` 时先触发关联围栏状态刷新或直接基于已观测水位判定：若仍未越过 `LastPresentEpoch`，调用 `Context->Reject("Destroy", "swapchain still has unretired presentation work on its present queue")` 并中止销毁（注：调用方须显式执行 `Queue::Wait()` 或围栏等待/查询以建立 happens-before 同步，不替未等待的调用方隐式轮询围栏）。

### 2. Runtime 表面呈现与帧管线（`modules/runtime`）

1. **`SurfacePresenter`（`surface_presenter.h/.cpp`）**：
   - 新增公开接口：
     ```cpp
     void RequestRecreate() noexcept;
     ```
     实现：若 `_swapChain` 非空则置 `_hardRecreate = true`；无论是否有链均置 `_createBlocked = false`。
   - 新增私有成员 `bool _hasQueuedPresent{false}`：
     - `PresentFrame()` 在调用 `_swapChain->Present(...)` 后，若 `!_device.GetDevice().IsDeviceLost()` 且 `result.Status == gpu::SwapChainStatus::Success || result.Status == gpu::SwapChainStatus::Suboptimal`，置 `_hasQueuedPresent = true`（`RetryLater` 等未入队返回保留原 `_hasQueuedPresent` 值不覆盖）；
     - `UnregisterPresenter` 触发 `_scheduler.Get()->DrainSubmittedCommands()` 的条件同步覆盖 `presenter._submitted || presenter._hasQueuedPresent || ...`（`FrameScheduler::DrainSubmittedCommands()` 保持现有实现不变，继续保护健康设备上已 `BeginFrame` 当前槽中的预录制命令）；
     - `DropSwapChain()` 按严格顺序执行：
       1. `_views.clear();`（先释放借用后备缓冲的全部视图）；
       2. 若 `_swapChain && _hasQueuedPresent && !_device.GetDevice().IsDeviceLost() && _device.GetDevice().GetBackend() == gpu::GpuBackend::D3D12`，执行 `_device.GetQueue().Wait();`；
       3. `_hasQueuedPresent = false; _swapChain.reset();` 并清理其余信号量与状态。
2. **`RenderGraphFramePipeline`（`render_graph_pipeline.h/.cpp`）**：
   - 新增无参虚函数：
     ```cpp
     virtual bool AllowPresentWait() const noexcept;
     ```
     默认实现外提至 `render_graph_pipeline.cpp`：
     ```cpp
     bool RenderGraphFramePipeline::AllowPresentWait() const noexcept { return !HasOffscreenWork(); }
     ```
   - `AcquirePresenters(FrameSlot& slot)` 读取 `const bool offscreen = HasOffscreenWork();` 与 `const bool allowWait = AllowPresentWait();`：
     - 单可见窗口分支条件由 `visible == 1 && !offscreen` 改为 `visible == 1 && allowWait`；
     - 多可见窗口轮转等待分支条件由 `!offscreen && !acquired && visible > 1` 改为 `allowWait && !acquired && visible > 1`；
     - 末尾返回保持 `return acquired || offscreen ? Status::Success : Status::RetryLater;`。

### 3. Runtime 异步读回与几何池（`modules/runtime`）

1. **`AsyncReadbackQueue`（`readback_queue.h/.cpp`）**：
   - 新增公开方法 `void BeginFrame() noexcept;`（头文件中注释说明：由持有该队列的宿主在每帧实际建图阶段调用一次以推进空闲淘汰窗口；`AsyncReadbackQueue` 不绑定 `RenderGraphFramePipeline`）；
   - `Storage` 增加 `uint32_t IdleFrames{0};`；
   - `Reserve` 复用策略对齐 `RDGTransientResourcePool::AcquireBuffer`：
     - 计算请求 `size` 对应的复用上限 `maxReusable`（`size <= 4096` 时按 `256` 字节向上取整，否则取 `std::bit_ceil(size)`；若溢出或超过非零设备 `Limits.MaxBufferSize` 则饱和至上限）；
     - 仅在 `available >= size && available <= maxReusable` 的空闲项中选择最小缓冲复用并置 `IdleFrames = 0`；
     - 未命中新建缓冲时，**删除原有的 `if (!_free.empty()) _free.pop_back();`**，统一交由 `BeginFrame()` 按滑动窗口淘汰；
   - `ReleaseReservation` / `CancelUnsubmitted` / `Poll` 归还缓冲入 `_free` 时置 `IdleFrames = 0`；
   - `BeginFrame()` 遍历 `_free`：递增 `IdleFrames`，移除 `IdleFrames >= 8` 的项。
2. **`VertexBufferPool` / `IndexBufferPool`（`geometry_buffer_pool.h/.cpp`）**：
   - `VertexBufferPoolDescriptor` 新增 `uint32_t MaxPageVertexCapacity{0};`；
   - `IndexBufferPoolDescriptor` 新增 `uint32_t MaxPageIndexCapacity{0};`；
   - `Create` 参数校验：若 `desc.MaxPage*Capacity != 0 && desc.MaxPage*Capacity < desc.Page*Capacity`，记录错误日志并返回 `nullptr`；
   - `GeometryPoolStorage` 保存 `uint32_t MaxPageCapacity`（构造时将 `0` 归一化为 `PageCapacity`），新增辅助函数 `TargetPageCapacity(uint32_t slot)`：
     - 当 `MaxPageCapacity == PageCapacity` 时直接返回 `PageCapacity`；
     - 否则在 **`uint64_t`** 域计算阶梯容量：若 `slot >= 63` 直接取 `MaxPageCapacity`；否则以 `uint64_t cap = PageCapacity` 按槽位移/倍增并在每步或移位前与 `uint64_t{MaxPageCapacity}` 比较饱和截断，彻底杜绝 `uint32_t` 左移回绕；
     - 随后再与单次分配请求 `count` 取 `std::max`，并按既有规则夹紧至非零 `Limits.MaxBufferSize / Stride` 与带 `VertexInput` 顶点池的 `UINT32_MAX / Stride`。

---

## 三、测试与验收条件（TDD 门禁）

所有测试按仓库规则归入对应模块的既有 GTest 可执行文件，生产代码不添加测试专用统计字段：

1. **`modules/gpu_impl/tests/test_swapchain.cpp`**：
   - **未同步销毁拦截与队列/围栏正反例**：在开启 RHI Validation 的 D3D12 设备上：
     1. `AcquireNext` → 提交渲染并等待渲染围栏 → `Present()`（返回 `Success`）→ **不等待呈现队列**直接 `Destroy()`，断言校验层 `Reject`；
     2. 在 `Present()` 后向 `PresentQueue` 提交 `Signal(fence, 2)`，但宿主直接从 CPU 调用 `fence->Signal(2)` 覆盖该值并 `WaitForStatus(2, 0)` 后调 `Destroy()`，断言校验层仍 `Reject`（CPU 发信不能冒充呈现队列完成）；
     3. 在 `Present()` 后由 `PresentQueue` 提交 `Signal(fence, 3)` 并由 CPU 等待 GPU 完成 `fence == 3`（不调 `PresentQueue->Wait()`），断言 `Destroy()` 成功；
     4. **跨队列传递同步正例**：`PresentQueue` 在 `Present()` 后 `Submit(Signal(fenceA, 1))`，Compute/Copy 队列 `Submit(Wait(fenceA, 1), Signal(fenceB, 1))`，CPU 仅 `fenceB->Wait(1)` 后调用 `Destroy()`，断言合法放行且零调试层错误；
     5. 未入队返回状态（如最小化窗口或模拟 `RetryLater`）不阻塞已同步渲染提交后的 `Destroy()`。
2. **`modules/runtime/tests/test_surface_presenter.cpp`**：
   - **基于真实按槽围栏的 D3D12 连续尺寸变更与立即注销实机回归**：构建在 `SubmitFrame` 发按槽 `gpu::Fence`、`Wait(FrameSlot&)` **仅等待该槽围栏值**（禁止调 `slot.GetQueue().Wait()` 掩盖呈现尾同步）的真实 Win32 双后端测试管线；提交呈现帧后连续修改宿主尺寸跨过 `ResizeSettleFrames` 触发多次重建，随后立即 `Shutdown()`，断言 D3D12 与 Vulkan 全程零 RHI 校验及驱动调试层报错（并验证若临时注释 `DropSwapChain` 队列等待则 D3D12 校验确定性失败）。
   - **已开启帧槽预录制保留**：先调用 `scheduler->BeginFrame()` 在当前槽获取命令缓冲录制非交换链命令，再调用 `presenter.RequestRecreate()` 并执行 `RunFrame()`，断言 `DrainSubmittedCommands()` 重建旧链期间保留当前已开启槽的录制不失效并正常提交。
   - **`AllowPresentWait` 与 `HasOffscreenWork` 正交矩阵**：覆盖 `(HasOffscreenWork=true, AllowPresentWait=false)`（维持 `0 ms` 轮询兼容）、`(HasOffscreenWork=true, AllowPresentWait=true)` 且窗口正常取图（享有非零等待预算并上屏）、以及 `(HasOffscreenWork=true, AllowPresentWait=true)` 且窗口 `AcquireNext` 返回 `RetryLater`（享有非零等待预算后**单趟** `RunFrame()` 返回 `Submitted`、跳过 `Present` 并完整执行离屏 RDG Pass）。
   - **`RequestRecreate()` 显式重建**：在已建链稳态下调用 `presenter.RequestRecreate()`，断言下一帧重建新链且 Vulkan 槽级 `acquire` 信号量保持复用不重分配。
3. **`modules/runtime/tests/test_readback_queue.cpp`**：
   - **帧循环驱动的 8 帧淘汰、跳过帧不误计与大截图后小读回淘汰**：通过测试 `Pipeline::SetupGraph` 调用 `reads.BeginFrame()` 接入 `FrameScheduler::RunFrame()`：
     1. 验证窗口 `Skipped` 重试帧不推进 `IdleFrames`，满 7 个实际建图帧仍复用原缓冲，第 8 个建图帧精确释放底层缓冲；
     2. 先完成一次大尺寸读回（如 `1 MiB`）使其进入 `_free`，随后连续 8 帧每帧执行一次 `4 B` 小读回并消费，断言 `4 B` 请求不会借用 `1 MiB` 缓冲续命，`1 MiB` 大缓冲在第 8 帧准时析构回收。
4. **`modules/runtime/tests/test_geometry_buffer_pool.cpp`**：
   - **指数阶梯扩页、三时点记账与高槽位防回绕**：
     1. 配置 `PageVertexCapacity = 64, MaxPageVertexCapacity = 256`，依次填满第 0、1、2、3 页，断言各页容量依次为 `64, 128, 256, 256`，此时 `(GetCapacityBytes, GetFreeBytes, GetAllocatedBytes)` 为 `(704, 0, 704) * Stride`；释放中间第 1 页全部子分配后断言变为 `(704, 128, 576) * Stride`；调用 `TrimEmptyPages()` 后断言变为 `(576, 0, 576) * Stride`，再次触发空槽重提交仍按槽号建页；
     2. 配置 `PageIndexCapacity = 65536, MaxPageIndexCapacity = 100000`，推进至高槽位（如 `slot >= 16`），断言新建页容量稳定饱和于 `100000` 而未发生 `uint32_t` 左移归零；
     3. 验证 `MaxPage*Capacity == Page*Capacity` 正常创建固定页，非零 `MaxPage*Capacity < Page*Capacity` 创建失败返回 `nullptr`。
5. **全仓构建与文档门禁**：
   - Windows（D3D12 + Vulkan）与 Linux（Vulkan）Debug/Release 构建及 `ctest` 相关模块套件全绿；
   - 实施完成后同步更新 `docs/architecture/render-rhi.md` 与 `docs/architecture/runtime.md`，运行 `python tools/check_docs.py` 与 `git diff --check` 零错误。
