> - 适用: 查阅与实施 RadRay 低层 `gpu::SwapChain` 去契约极简化、帧调度器呈现解耦及 `SurfacePresenter` 基于各平台 WSI 规范从头重设计的方案
> - 权威: 基于 `develop` 分支 `6e01d00b` 经 `/grill-me` 架构重对齐与多平台 WSI 规范核查定稿的实施计划，不作为当前契约；落地后同步 [全局地图](../architecture/overview.md)、[RHI 与后端](../architecture/render-rhi.md) 与 [Rendering runtime](../architecture/runtime.md)
> - 锚点: `modules/gpu/include/radray/gpu/swap_chain.h`, `modules/gpu/src/swap_chain.cpp`, `modules/gpu_impl/src/rhi_validation.cpp`, `modules/gpu_impl/src/d3d12/swap_chain_d3d12.h`, `modules/gpu_impl/src/d3d12/swap_chain_d3d12.cpp`, `modules/gpu_impl/src/vk/swap_chain_vulkan.h`, `modules/gpu_impl/src/vk/swap_chain_vulkan.cpp`, `modules/runtime/include/radray/runtime/frame_pipeline.h`, `modules/runtime/include/radray/runtime/frame_scheduler.h`, `modules/runtime/include/radray/runtime/render_graph_pipeline.h`, `modules/runtime/include/radray/runtime/rdg.h`, `modules/runtime/include/radray/runtime/surface_presenter.h`, `modules/runtime/src/surface_presenter.cpp`

# 低层 `gpu::SwapChain` 去契约化与 `SurfacePresenter` 跨平台帧事务重设计计划

## 状态、基线与范围

- 记录日期：`2026-12-04`
- 基线提交：`develop` 分支 `6e01d00b`（`6e01d00bce4768c47ca8411406b3b8be9a7b670d`）
- 基线保留范围：`6e01d00b` 中已落地的 **`AsyncReadbackQueue` 8 帧空闲淘汰与桶上限复用**（`readback_queue.h/.cpp`）及 **`VertexBufferPool` / `IndexBufferPool` 指数阶梯扩页**（`geometry_buffer_pool.h/.cpp`）保持不变。
- 状态：已完成 `/grill-me` 全部设计决策对齐及 `Win32+D3D12`、`Vulkan (Win32/X11/Wayland)`、`CAMetalLayer` 官方规范与驱动行为核查（完整核查矩阵与伪代码见配套调研报告 [2026-12-04-surface-presenter-wsi-research.md](2026-12-04-surface-presenter-wsi-research.md) 及 [HTML 排版版](2026-12-04-surface-presenter-wsi-research.html)），归档时尚未修改本轮源码；实施并通过全套门禁后再同步更新 `docs/architecture/`。
- 重设计动机：
  1. **低层 RHI 无法用单一状态契约抹平「操作系统合成器 × 窗口协议 × 图形 API」三维差异**：DXGI（呈现前帧延迟内核令牌、队列顺序执行、`SUCCEEDED(DXGI_STATUS_OCCLUDED)` 与队列尾引用、原地 `ResizeBuffers`）、Vulkan（二进制 `acquire`/`release` 信号量、`Acquire` 与 `Present` 在 `OUT_OF_DATE` 上相反的入队语义、`VK_KHR_swapchain_maintenance1` 逐次呈现 `VkFence`、`Win32/X11` 固定 `currentExtent` vs `Wayland` 客户端尺寸主权）以及未来 Metal（`CAMetalLayer` 无固定后备索引环、`presentDrawable:` 须先于 `commit` 注册）在同步时机与生命周期上根本不同构。将它们强行压入 9 态 `SwapChainStatus` 与数百行 `rhi_validation` 呈现世代/信号量状态机，既制造有损状态翻译（如 `RetryLater` 掩盖队列尾同步义务），又把本应完整的窗口呈现状态机割裂在 `gpu_impl` 与 `runtime` 两层之间。
  2. **旧 `SurfacePresenter` 与 `FrameScheduler` / `FramePipeline` 反向耦合**：`FramePipeline` 被迫承载 `PreparePresenters` / `RecreatePresenters` / `AcquirePresenters` / `PresentSubmitted` 4 个窗口虚函数，`RenderGraphFramePipeline` 依赖 `HasOffscreenWork()` / `AllowPresentWait()` 控制流反转与 `friend` 访问私有字段，宿主跑纯离屏批次时还需伪造 `Visible = false` 状态。

---

## 一、已确认的核心架构决策

| 编号 | 决策域 | 已确认方案与设计理由 |
|---|---|---|
| **P1** | **`gpu::SwapChain` 回退为无契约最小公共子集** | 保留 `gpu::SwapChain` 与 `SwapChainExtension`，但彻底剥离跨平台节流、等待与校验契约：① 创建接口统一接收「公共参数 + 平台/后端专属子 descriptor」；② 核心操作仅保留 `GetDesc`、`GetBackBufferCount`、`GetBackBuffer(index)`、`Acquire(desc)` 与 `Present(desc)`（移除 `WaitForPresent`、`CreateBackBufferView`、`RestrictViewCreationToSwapChain`）；③ 返回值使用客观极简结果枚举 + 原生 `NativeStatusCode`（`HRESULT` / `VkResult`），不再承诺跨 API 等价语义；④ `Destroy()` 仅做原生对象释放，零隐式队列等待、零内部 `VkFence` 池；⑤ `rhi_validation` 删除全部交换链世代、表面唯一性与 WSI 信号量状态机，退化为与 `ExternalResourceValidation` 一致的轻量句柄/纹理包装转发。 |
| **P2** | **显式 `SurfaceFrame` 帧令牌流，彻底解耦 `FrameScheduler`** | 删除 `FramePipeline`、`FrameScheduler::RunFrame()` 与 `RenderGraphFramePipeline` 中的全部 Presenter 钩子与状态（删除 `PreparePresenters`、`RecreatePresenters`、`AcquirePresenters`、`PresentSubmitted`、`RegisterPresenter`、`UnregisterPresenter`、`HasOffscreenWork`、`AllowPresentWait` 及 `friend` 关系）。`SurfacePresenter` 作为独立自治对象，对外提供四步显式事务流：**`AcquireFrame` → `SurfaceFrame::ImportToGraph` → `FrameScheduler::RunFrame`（提交 RDG） → `Present`（或 `AbortFrame`） → 幂等自包含 `Shutdown`**。 |
| **P3** | **构造绑定 `(DeviceContext&, FrameScheduler&, NativeSurfaceHandle)` + 单入口 `AcquireFrame`** | 一个 `SurfacePresenter` 终身绑定一个不可变原生表面与所属帧调度器；每帧需要上屏时仅调用一次 `AcquireFrame(const SurfaceFrameRequest&)` 传入当帧目标宽高与呈现参数（内部自动对比生效配置决定直接取图、防抖原地 `ResizeBuffers` 或重建），窗口隐藏调用 `NotifyHidden()`，纯离屏批次不调用 Presenter 任何入口；`Shutdown()` 与析构函数自动按需排空关联槽、等待呈现完成并释放资源，宿主零手动同步。 |
| **P4** | **按笔事务记账与「平台 + 图形 API」自治后端** | `SurfacePresenter` 内部直接驱动 `gpu_impl` 平台后端（`DxgiWin32PresenterBackend`、`VulkanPresenterBackend` 含 `Win32 / X11 / Wayland` 协议策略），按交换链代数（`Generation`）和每笔帧事务分别追踪 **① 已取图像与 `acquire` 同步义务**、**② 最后使用该代图像的 RDG 槽提交凭据**、**③ 呈现引擎在途使用凭据**，使中途取消（`AbortFrame`）、`Present` 报错与 `Shutdown()` 均具备确定性的等待与回收依据，并在接口契约上无冲突兼容未来原生 `CAMetalLayer`。 |

---

## 二、跨平台 WSI 规范核查基线与状态转移表

以下规则基于 Microsoft DXGI / Direct3D 12 文档、DirectX-Specs、Khronos Vulkan 1.2+ WSI 规范（含 `VK_KHR_swapchain_maintenance1` / `VK_EXT_swapchain_maintenance1`、`VK_KHR_present_id2`、`VK_KHR_present_wait2`）及 `xdg-shell` 协议核定，直接指导内部平台后端编码（注：遵守仓库枚举约束，已有枚举成员名不重命名，新结果类型使用独立新枚举）：

### 1. `Win32 + D3D12`（`DXGI_SWAP_EFFECT_FLIP_DISCARD`）

1. **`Present` 返回码与呈现队列尾围栏（根治 D3D12 Debug Error #921）**：
   - `CreateSwapChainForHwnd` 绑定 Direct 命令队列；仅等待最后一次应用 `ExecuteCommandLists` 围栏就释放后备缓冲或交换链会触发 `#921 OBJECT_DELETED_WHILE_STILL_IN_USE`（参见 Microsoft DirectX-Graphics-Samples #261）。
   - 注意 `SUCCEEDED(DXGI_STATUS_OCCLUDED)`（`0x087A0001`）与 `SUCCEEDED(DXGI_STATUS_MODE_CHANGED)`（`0x087A0007`）均为真，必须先精确匹配具体 `HRESULT`。
   - **确定性同步规则**：后端持有专用 `gpu::Fence`（`_presentFence`）与单调计数 `_lastPresentFenceValue`。每次执行非 `DXGI_PRESENT_TEST` 的原生 `Present` 返回后，只要设备未移除，立即在呈现队列执行 `Signal(_presentFence, ++_lastPresentFenceValue)`（覆盖 `S_OK`、`DXGI_STATUS_OCCLUDED`、`DXGI_STATUS_MODE_CHANGED`、`DXGI_ERROR_WAS_STILL_DRAWING`）。在 `ResizeBuffers` 或销毁交换链前：先排空使用过该代缓冲的 RDG 槽并重置其 `CommandAllocator`、清空缓存视图与 `TextureD3D12` 包装（释放全部 `GetBuffer` COM 引用），再等待 `_presentFence` 到达 `_lastPresentFenceValue`（等待前与返回后先判 `GetCompletedValue() == UINT64_MAX` 或 `IsDeviceLost()` 转设备丢失清理，不死等）。
2. **遮挡（`DXGI_STATUS_OCCLUDED`）、最小化与 `DXGI_PRESENT_TEST` 状态机**：
   - 帧头先检查 `!IsWindow(hwnd)`（转表面失效）与 `IsIconic(hwnd)` / 客户区任一维为 `0`（转 `Suspended`，直接返回 `Skipped`，**不等待**延迟句柄、不调 `Present`）。
   - 真实 `Present` 返回 `DXGI_STATUS_OCCLUDED` 时：登记上述队尾 `_presentFence`、清除本地已持延迟准入标记、置 `_occluded = true`，本次返回 `SurfacePresentStatus::Skipped`。
   - 当 `_occluded == true` 且窗口有非零可绘制客户区时：`AcquireFrame` **先不等待延迟句柄**，直接调用 `Present(0, DXGI_PRESENT_TEST)`（不改动索引、不登记新准入）；若仍返回 `DXGI_STATUS_OCCLUDED` 则保持 `Skipped`；返回 `S_OK` 则清除 `_occluded = false`，复核尺寸/重配后进入正常准入等待与取图。
3. **Frame Latency Waitable Object（`DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`）账本**：
   - 建链后获取 `_frameLatencyEvent` 并调用 `SetMaximumFrameLatency`。**包括首帧在内**，每次真实取图前在全部前置跳过检查通过后调用 `WaitForSingleObjectEx(_frameLatencyEvent, timeoutMs, FALSE)`（处理 `WAIT_OBJECT_0` 置 `_holdsLatencyToken = true`；`WAIT_TIMEOUT` 返回 `Skipped`）。
   - **令牌守恒**：① `Present` 返回 `S_OK` 或真实 `DXGI_STATUS_OCCLUDED` 时清零 `_holdsLatencyToken = false`；② `Present(0, DXGI_PRESENT_DO_NOT_WAIT)` 返回 `DXGI_ERROR_WAS_STILL_DRAWING`、或取得令牌后本帧 `AbortFrame` 未调 `Present`、或同链执行原地 `ResizeBuffers` 时，**保留 `_holdsLatencyToken = true` 供同链下一帧直接复用**，且 `ResizeBuffers` 沿用原 `_frameLatencyEvent` 句柄不关闭重取；③ 仅在销毁旧链创建新链或 `Shutdown` 时 `CloseHandle` 并清零 `_holdsLatencyToken`。
4. **原地 `ResizeBuffers` vs 销毁重建与动态 VSync**：
   - 建链时若 `IDXGIFactory5` 支持 `DXGI_FEATURE_PRESENT_ALLOW_TEARING`，默认附带 `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` 创建标志：VSync 开启时调 `Present(1, 0)`（严禁带 `DXGI_PRESENT_ALLOW_TEARING`），非 VSync 且请求撕裂时调 `Present(0, DXGI_PRESENT_ALLOW_TEARING)`，非 VSync 不撕裂时调 `Present(0, DXGI_PRESENT_DO_NOT_WAIT)`——**运行期切换 VSync 零交换链重建**。
   - 仅宽高、缓冲数（`2..16`）或支持的像素格式变化，且 `ALLOW_TEARING` / `WAITABLE_OBJECT` / `DXGI_SCALING` 未变时：排空并释放全部缓冲包装与视图后，直接调用 `IDXGISwapChain3::ResizeBuffers(count, width, height, format, effectiveCreateFlags)`（**显式传入建链生效标志，严禁传 `0`**），仅 `MaxFrameLatency` 变化直接调 `SetMaximumFrameLatency`。
   - 仅当 `ALLOW_TEARING`、`WAITABLE_OBJECT` 或 `DXGI_SCALING` 变化时，按单 `HWND` 单 flip 链规则彻底排空并销毁旧链后再 `CreateSwapChainForHwnd`。

### 2. `Vulkan 1.2+`（`Win32` / `Xcb` / `Xlib` / `Wayland`）

1. **`Acquire` 与 `Present` 的关键规范不对称**：
   - `vkAcquireNextImageKHR`（始终传入有限 `timeoutNs`，禁止在不确定前进时传 `UINT64_MAX`，遵守 `VUID-vkAcquireNextImageKHR-surface-07783`）：
     - 返回 `VK_SUCCESS` / `VK_SUBOPTIMAL_KHR`：取得 `imageIndex`，槽级 `acquireSemaphore` 已提交发信义务；
     - 返回 `VK_NOT_READY` / `VK_TIMEOUT` / `VK_ERROR_OUT_OF_DATE_KHR` / `VK_ERROR_SURFACE_LOST_KHR`：规范明文保证**未取得图像且 `acquireSemaphore` 状态不变**，可直接复用于重试或新链。
   - `vkQueuePresentKHR`（按图像索引 `imageIndex` 使用 `releaseSemaphores[imageIndex]`）：
     - 返回 `VK_SUCCESS` / `VK_SUBOPTIMAL_KHR`：呈现已入队，登记 `presentFence`（启用 `maintenance1` 时），且非零 `presentId` 可加入 `vkWaitForPresent(2)KHR` 等待环；
     - 返回 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_ERROR_SURFACE_LOST_KHR`：**规范明文规定队列呈现操作仍视为已入队**，`releaseSemaphores[imageIndex]` 的等待仍会执行，启用 `maintenance1` 时传入的 `presentFence` **必须按已入队操作保留并等待发信**（严禁当作未提交直接 reset 或销毁）；但该次失败请求的 `presentId` **严禁**传给 `vkWaitForPresent2KHR`（遵守 `VUID-vkWaitForPresent2KHR-presentId-10817`）；
     - 返回 `VK_ERROR_OUT_OF_HOST_MEMORY` / `VK_ERROR_OUT_OF_DEVICE_MEMORY`：未入队，资源与同步原语保持原状，回收本次未提交的 `presentFence`。
2. **`Acquire` 成功后、RDG 未提交前的取消收尾（`AbortFrame`）**：
   - 若健康设备上 `SurfaceFrame` 已取得图像但未完成 RDG `Queue::Submit` 即被取消或遇 `Shutdown()`：
     1. 在呈现队列提交一笔带 1 个等待项的空工作批次（`VulkanWaitSemaphores = {{acquireSemaphore, PipelineStage::AllCommands}}`, `CmdBuffers = {}`, `SignalFences = {{_abortFence, nextAbortVal}}`）并等待 `_abortFence`，合法消费 `acquireSemaphore` 的待定信号使其恢复可复用/可销毁态（遵守 `VUID-vkDestroySemaphore-semaphore-05149`）；
     2. 若启用 `maintenance1` 且保留当前链，调用 `vkReleaseSwapchainImagesEXT` 归还 `imageIndex`（`VUID-07785/07786` 允许从未提交图像使用时归还）；否则将该链标记退役并在排空前序工作后销毁（`VUID-01282` 不要求销毁前每张已取图像都必须 `Present`）。
3. **`oldSwapchain` 一次性退役与安全销毁判据**：
   - 同一有效 `VkSurfaceKHR` 上因尺寸/配置变更、`SUBOPTIMAL` 或 `OUT_OF_DATE` 换链时传入 `oldSwapchain`：**一旦调用 `vkCreateSwapchainKHR`，无论创建成功或失败，`oldSwapchain` 均立即标记为 `retired`**（严禁再次 Acquire 或二次作为 `oldSwapchain` 传入，遵守 `VUID-01933` / `VUID-01285`）。遇 `VK_ERROR_SURFACE_LOST_KHR` 时先排空销毁全部交换链，再销毁并重建 `VkSurfaceKHR`，以 `VK_NULL_HANDLE` 建新链（遵守 `VUID-01266`）。
   - **代数退役清理**：
     - 启用 `maintenance1` 时：排空引用过该代图像的 RDG 槽并释放视图后，等待该代全部已入队 `presentFences` 完成，即可零 `vkQueueWaitIdle` 销毁该代 `releaseSemaphores`、`VkSwapchainKHR` 与 `VkFence`；
     - 未启用 `maintenance1` 时：绝不单靠 `vkWaitForPresentKHR` 作为销毁证明；在 `Shutdown()` 或回收旧代时，先结清未消费 `acquire` 与 RDG 槽，再调用 `WaitPresentationIdle`（`vkQueueWaitIdle`）后销毁旧链与信号量。
   - 支持 `surface_maintenance1` + `swapchain_maintenance1` 时，查询 `VkSurfacePresentModeCompatibilityEXT` 兼容集并通过 `VkSwapchainPresentModesCreateInfoEXT` / `VkSwapchainPresentModeInfoEXT` 原地切换兼容呈现模式（如 `FIFO` 与 `IMMEDIATE`/`MAILBOX`）；不兼容时平滑回退重建。
4. **桌面窗口协议策略分流（`Win32` / `X11` / `Wayland`）**：
   - **`Win32` 与 `X11 (Xcb / Xlib)`**：每次建链前实时重查 `vkGetPhysicalDeviceSurfaceCapabilitiesKHR`；若 `currentExtent` 任一维为 `0` 则返回 `Skipped` 暂停建链（禁止传 `0` 触犯 VUID），确定值时采用 `caps.currentExtent`；`Acquire` 首次遇到 `OUT_OF_DATE` 时在同一次 `AcquireFrame` 内当场退役重建并重取一次。
   - **`Wayland`**：`caps.currentExtent == {UINT32_MAX, UINT32_MAX}` 时以宿主请求的非零像素尺寸夹紧至 `minImageExtent..maxImageExtent` 为准；**抑制连续 `SUBOPTIMAL` 死循环**——构建包含 `(extent, format, colorSpace, preTransform, compositeAlpha, imageCount, presentMode)` 的配置比较键，若收到 `VK_SUBOPTIMAL_KHR` 但重评估的目标配置与当前活跃链完全一致（如分数缩放或合成器固定变换），继续正常呈现并抑制重复重建；仅在配置键变化、收到 `OUT_OF_DATE` 或宿主显式传入 `ForceRecreate = true`（如应用主动 unmap 重映射握手完成后）时重建交换链，不无故销毁健康 `VkSurfaceKHR`。

### 3. `macOS / iOS + CAMetalLayer` 前瞻接口验证

- `SurfaceFrame` 不向调用方暴露预固定 `0..N-1` 后备索引，仅暴露本帧取得的 `Texture*`、实际像素尺寸与 `ImportToGraph`；
- RDG 保持“`Submit` 返回时所有 RDG 命令缓冲均已提交”的语义：未来接入原生 Metal 时，`Present(SurfaceFrame&&)` 可在同一 `MTLCommandQueue` 上创建有序轻量终端 `MTLCommandBuffer` 注册 `presentDrawable:` 并 `commit`，与本计划四步接口完全自洽。

---

## 三、分模块详细接口与实现规格

### 1. `modules/gpu` & `modules/gpu_impl`：去契约化极简 `SwapChain`

1. **`modules/gpu/include/radray/gpu/swap_chain.h`**：
   - 新增独立结果枚举（不重命名旧枚举成员）：
     ```cpp
     enum class SwapChainResultCode : int32_t {
         Ok,
         Suboptimal,
         NotReady,
         OutOfDate,
         SurfaceLost,
         DeviceLost,
         Unsupported,
         InvalidArgument,
         Error
     };
     ```
   - 拆分公共创建参数与后端专属子描述：
     ```cpp
     struct D3D12SwapChainDescriptor {
         bool AllowTearing{false};
         bool FrameLatencyWaitable{false};
         uint32_t MaxFrameLatency{2};
         SwapChainScaling Scaling{SwapChainScaling::Stretch};
     };

     struct VulkanSwapChainDescriptor {
         SwapChainScaling Scaling{SwapChainScaling::Stretch};
         SwapChainGravity GravityX{SwapChainGravity::Centered};
         SwapChainGravity GravityY{SwapChainGravity::Centered};
         Nullable<SwapChain*> OldSwapChain{nullptr};
     };

     struct SwapChainDescriptor {
         CommandQueue* PresentQueue{nullptr};
         NativeSurfaceHandle Surface{};
         uint32_t Width{0};
         uint32_t Height{0};
         uint32_t BackBufferCount{3};
         SwapChainFormat Format{SwapChainFormat::BT709_G22_8BIT};
         bool Vsync{true};
         std::optional<D3D12SwapChainDescriptor> D3D12{};
         std::optional<VulkanSwapChainDescriptor> Vulkan{};
     };
     ```
   - 精简 `Acquire` / `Present` 描述符与 `SwapChain` 接口：
     ```cpp
     struct SwapChainAcquireDescriptor {
         uint64_t TimeoutMs{0};
         Nullable<VulkanBinarySemaphore*> VulkanAcquireSemaphore{nullptr};
     };

     struct D3D12PresentOptions {
         bool TestOnly{false};
         bool AllowTearing{false};
         bool DoNotWait{false};
     };

     struct VulkanPresentOptions {
         Nullable<VulkanBinarySemaphore*> WaitSemaphore{nullptr};
         uint64_t PresentId{0};
     };

     struct SwapChainPresentDescriptor {
         std::optional<D3D12PresentOptions> D3D12{};
         std::optional<VulkanPresentOptions> Vulkan{};
     };

     class SwapChain : public GpuObject, public IDebugName {
     public:
         ~SwapChain() noexcept override = default;
         GpuObjectTags GetTag() const noexcept final;

         virtual uint32_t GetBackBufferCount() const noexcept = 0;
         virtual Nullable<Texture*> GetBackBuffer(uint32_t index) const noexcept = 0;
         virtual SwapChainDescriptor GetDesc() const noexcept = 0;
         virtual std::optional<DisplayDescriptor> GetDisplayDesc() const noexcept = 0;
         virtual bool SetHdrMetadata(const HdrMetadataDescriptor& metadata) noexcept = 0;
         virtual SwapChainAcquireResult Acquire(const SwapChainAcquireDescriptor& desc = {}) noexcept = 0;
         virtual SwapChainPresentResult Present(const SwapChainPresentDescriptor& desc = {}) noexcept = 0;
     };
     ```
2. **`modules/gpu_impl` 后端与内部桥接**：
   - `SwapChainD3D12` 与 `SwapChainVulkan` 实现上述薄接口，`Destroy()` 仅释放自身原生句柄与图像包装，移除 `SwapChainVulkan` 内部原有的 `VkFence` 池与隐式 `WaitPresentationIdle`；
   - 提供 `gpu_impl` 内部方法/穿透辅助（处理 `DeviceValidation` / `QueueValidation` / `VulkanBinarySemaphoreValidation` 解包，并将原生后备缓冲包装为受托管的 `gpu::Texture*`），供 `SurfacePresenter` 的 D3D12/Vulkan 内部平台后端直接执行 `ResizeBuffers`、`GetFrameLatencyWaitableObject`、`VK_KHR_swapchain_maintenance1` `VkFence` 挂载、`vkReleaseSwapchainImagesEXT`、`VkSwapchainPresentModesCreateInfoEXT` 与 `vkWaitForPresent(2)KHR`；
   - `rhi_validation.cpp`：删除 `PendingGpuSignals`、`SwapChainSurfaces`、`BinarySemaphoreState` WSI 校验状态机及复杂 `SwapChainValidation`；`VulkanBinarySemaphoreValidation` 仅验存活与设备归属，`SwapChainValidation` 仅解包转发并以普通 `TextureValidation` 包装 `GetBackBuffer(index)`。

### 2. `modules/runtime`：帧调度解耦与 RDG 提交回执

1. **`frame_pipeline.h/.cpp` & `frame_scheduler.h/.cpp`**：
   - 从 `FramePipeline` 删除 `PreparePresenters`、`RecreatePresenters`、`AcquirePresenters`、`PresentSubmitted` 四个虚函数及 `<radray/gpu/swap_chain.h>` 头文件依赖；
   - `FrameScheduler::RunFrame()` 移除窗口准备/重建/取图/呈现分支，专注执行 `BeginFrame -> Extract -> Prepare -> Record -> Submit -> 槽轮转`。
2. **`rdg.h` & `render_graph_pipeline.h/.cpp`**：
   - `RDGBackBufferImportDescriptor` 增加轻量无耦合提交回执字段（如 `void* SubmissionContext{nullptr}` 与 `void (*OnSubmitted)(void* context, uint64_t slotIndex) noexcept {nullptr}`）；
   - `RenderGraphFramePipeline::Submit(FrameSlot& slot)` 在 `SubmitFrame(slot, plan)` 返回 `true` 后，遍历 `plan.GetBackBufferImports()` 触发 `OnSubmitted(item.SubmissionContext, slot.GetIndex())`；
   - 从 `RenderGraphFramePipeline` 删除 `RegisterPresenter`、`UnregisterPresenter`、`HasOffscreenWork`、`AllowPresentWait`、`ValidateAcquiredImports`、`_presenters`、`_submittedPresenters`、`_pacingCursor` 及 `friend` 声明。

### 3. `modules/runtime`：全新 `SurfacePresenter`

1. **公开头文件 `modules/runtime/include/radray/runtime/surface_presenter.h`**：
   - 定义 `SurfaceAcquireStatus`（`Acquired`, `Skipped`, `Unsupported`, `DeviceLost`）与 `SurfacePresentStatus`（`Presented`, `Skipped`, `DeviceLost`）；
   - 定义 `SurfaceFrameRequest`（含 `Width`, `Height`, `Format`, `Scaling`, `GravityX`, `GravityY`, `BackBufferCount`, `MaxFrameLatency`, `ResizeSettleFrames`, `WaitTimeoutMs`, `Vsync`, `AllowTearing`, `ForceRecreate`）；
   - 定义移动独占的 `SurfaceFrame`（含 `HasImage()`, `GetWidth()`, `GetHeight()`, `GetFormat()`, `ImportToGraph(RDGBuilder&, gpu::TextureState = Undefined)`，析构未结清时自动调 `AbortFrame`）；
   - 定义 `SurfacePresenter`：
     - `static Nullable<unique_ptr<SurfacePresenter>> Create(DeviceContext& device, FrameScheduler& scheduler, const gpu::NativeSurfaceHandle& surface);`（外加供纯 CPU 单测注入虚拟平台后端的内部测试构造入口，不在生产对象塞测试统计字段）；
     - `SurfaceAcquireResult AcquireFrame(const SurfaceFrameRequest& request) noexcept;`
     - `SurfacePresentStatus Present(SurfaceFrame&& frame) noexcept;`
     - `void AbortFrame(SurfaceFrame&& frame) noexcept;`
     - `void NotifyHidden() noexcept;`
     - `std::optional<gpu::DisplayDescriptor> GetDisplayDesc() const noexcept;`
     - `bool SetHdrMetadata(const gpu::HdrMetadataDescriptor& metadata) noexcept;`
     - `void Shutdown() noexcept;`（幂等，析构自动调用）。
2. **内部多平台状态机实现（`modules/runtime/src/surface_presenter.cpp` 及内部平台后端）**：
   - 严格落实第二节核定的 `DxgiWin32PresenterBackend` 与 `VulkanPresenterBackend`（含 `Win32 / X11 / Wayland` 窗口协议策略、代数账本、未提交 `AbortFrame` 收尾、动态呈现模式切换、连续 `SUBOPTIMAL` 防死循环与 `Shutdown` 确定性退役）。

---

## 四、测试与验收条件（TDD 门禁）

1. **极简 `gpu::SwapChain` 测试（`modules/gpu_impl/tests/test_swapchain.cpp`）**：
   - 验证公共参数 + `D3D12` / `Vulkan` 平台子 descriptor 创建、`GetBackBuffer(i)` 标准 `CreateTextureView` 渲染、极简 `Acquire` / `Present` 往返及开启 RHI Validation 下的透传渲染（确认已移除人为呈现世代拦截负担）。
2. **`SurfacePresenter` 单元与双后端窗口实机测试（`modules/runtime/tests/test_surface_presenter.cpp`）**：
   - **帧事务状态机矩阵（虚拟后端单测）**：覆盖正常四步提交、取图 `Skipped` 时单趟继续执行离屏 RDG、取得 `SurfaceFrame` 后未提交直接析构/`AbortFrame`（验证 Vulkan 空提交等待消费 `acquire` 信号量 + `maintenance1` `release` 或退役）、`Present` 返回 `OUT_OF_DATE` 仍保留并等待 `presentFence` 且不把失败 `presentId` 送入 `present_wait2`、Wayland 同配置连续 `SUBOPTIMAL` 不触发无限重建死循环、以及 `Win32/X11` `Acquire` 遇 `OUT_OF_DATE` 同帧当场重建重取。
   - **真实按槽围栏的 Win32 双后端 GPU 实机测试**：使用仅等待按槽 `gpu::Fence` 的管线，在真实双窗口上覆盖：
     1. D3D12 同标志连续改变窗口尺寸走原地 `ResizeBuffers`（保留延迟句柄、零 `#921` 调试层错误）及 VSync 动态切换零重建；
     2. D3D12 遮挡探测路径（模拟或触发 `OCCLUDED` 后 `DXGI_PRESENT_TEST` 探测与立即 `Shutdown()` 零 `#921` 错误）；
     3. Vulkan `oldSwapchain` 重建、槽级 `acquire` 信号量跨代复用、未提交 `SurfaceFrame` 取消后继续下一帧呈现及窗口中途关闭 `Shutdown()` 零验证层错误。
3. **保留基线回归与全仓门禁**：
   - `test_readback_queue`（8 帧淘汰与大缓冲桶隔离）、`test_geometry_buffer_pool`（指数阶梯扩页与三时点记账）、`test_frame_scheduler`、`test_rdg` 在 Windows（D3D12 + Vulkan）与 Linux（Vulkan X11/Wayland）Debug/Release 下全绿；
   - 代码完成后同步更新 `docs/architecture/overview.md`、`docs/architecture/render-rhi.md`、`docs/architecture/runtime.md`，运行 `python tools/check_docs.py` 与 `git diff --check` 零错误。
