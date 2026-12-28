> - 适用: 理解与实施 RadRay 将 SwapChain 拆分为独立 GPU 扩展并在 gpu、gpu_impl 与 runtime 全链路重写呈现子系统的工程计划
> - 权威: 基于 `9399a3fa` 的设计与实施计划，记录目标接口及验收条件。当前已实现行为见 [全局地图](../architecture/overview.md)、[RHI 与后端](../architecture/render-rhi.md)、[Rendering runtime](../architecture/runtime.md) 与 [构建与测试](../guide/build-test.md)
> - 锚点: `modules/gpu/include/radray/gpu/types.h`, `modules/gpu/include/radray/gpu/external_resource.h`, `modules/gpu_impl/include/radray/gpu_impl/factory.h`, `modules/gpu_impl/src/rhi_validation.cpp`, `modules/gpu_impl/src/d3d12/d3d12_impl.cpp`, `modules/gpu_impl/src/vk/vulkan_impl.cpp`, `modules/gpu_impl/src/vk/vulkan_wsi.cpp`, `modules/runtime/include/radray/runtime/gpu_device.h`, `modules/runtime/include/radray/runtime/frame_pipeline.h`, `modules/runtime/include/radray/runtime/frame_scheduler.h`, `modules/runtime/include/radray/runtime/render_graph_pipeline.h`, `modules/runtime/include/radray/runtime/rdg.h`

# RHI 独立交换链扩展与 Runtime 多表面呈现闭环重写计划

## 状态、基线与范围

- 记录日期：`2026-12-03`
- 基线提交：`develop` 分支 `9399a3fa`（`9399a3fa824b3bc7e5a85690838b2ff86e26c6fb`）
- 四层架构已确认。本文记录待实施的接口、生命周期和 W1～W4 验收条件。基线源码尚未采用这些改动，跨平台验证通过后再同步 `docs/architecture/` 与 `docs/guide/`。
- 核心工程目标：
  1. **剥离核心 RHI 的 WSI 耦合，建立独立交换链扩展**：参照 `<radray/gpu/external_resource.h>`（`ExternalResourceExtension`），将全部交换链与原生窗口表面契约从 `<radray/gpu/types.h>` 迁出至独立头文件 `<radray/gpu/swap_chain.h>`（`SwapChainExtension`），并在核心层以显式声明仅限 Vulkan 使用的 `gpu::VulkanBinarySemaphore` 替代原有的 `SwapChainSyncObject` / `WaitToExecute` / `ReadyToPresent`；
  2. **吸收并改进 NRI 交换链模型**：采用**创建后不可变的 `SwapChain` 对象（无原地 `Recreate`，改配置走队列排空后先销毁再创建）+ 呈现缩放（Present Scaling）**消灭残废中间态与多代异步退休器；同时修正 NRI 预取 `GetTextures()` 在原生 Metal `CAMetalLayer::nextDrawable` 下需空壳纹理的缺陷，改为 `AcquireNext` 按帧返回有效 `{ Texture*, BackBufferIndex }`；补齐 5 档语义 `SwapChainFormat`（显式区分 8-bit `UNORM` 与硬件 `SRGB` 并覆盖 2 档 HDR）、`DisplayDescriptor`、`HdrMetadataDescriptor` 以及外部 `presentId` 驱动的 `WaitForPresent`；
  3. **双后端呈现与校验**。Vulkan 在建链时协商二代或一代 present wait，在销毁时优先等待已入队的 present fence。缺少 `swapchainMaintenance1` 的设备仍可建链，按 §3.3 的关闭顺序回收。D3D12 在建链和 `Present` 两端匹配撕裂标志，并从首帧起管理延迟令牌。
  4. **Runtime 多表面帧循环**。`FrameScheduler` 为 0..N 个 `SurfacePresenter` 处理可见性、重建、取帧和呈现，返回 `Submitted`、`Skipped` 或 `DeviceLost`。Presenter 持有按图像分配的呈现信号量及后备缓冲视图。调度器在实际提交前核对当帧获取的所有表面，宿主可在输出能力变化后请求重试被阻塞的建链。

---

## 一、重构前基线快照与问题诊断（基线 `9399a3fa`）

本轮重写将移除 `<radray/gpu/types.h>` 内嵌的旧 `SwapChain` 体系、`d3d12_impl.cpp` / `vulkan_impl.cpp` 内联交换链实现（含 `SwapChainRetirementVulkan`）以及 `RDGBuilder::ImportBackBuffer(const gpu::SwapChainFrame&)` 旧签名。重构前的基线设计与源码可通过以下命令查阅：

```bash
git show 9399a3fa:modules/gpu/include/radray/gpu/types.h
git show 9399a3fa:modules/gpu/src/types.cpp
git show 9399a3fa:modules/gpu_impl/include/radray/gpu_impl/backend/d3d12_impl.h
git show 9399a3fa:modules/gpu_impl/src/d3d12/d3d12_impl.cpp
git show 9399a3fa:modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_impl.h
git show 9399a3fa:modules/gpu_impl/src/vk/vulkan_impl.cpp
git show 9399a3fa:modules/gpu_impl/src/vk/vulkan_wsi.h
git show 9399a3fa:modules/gpu_impl/src/vk/vulkan_wsi.cpp
git show 9399a3fa:modules/gpu_impl/src/rhi_validation.cpp
git show 9399a3fa:modules/runtime/include/radray/runtime/rdg.h
git show 9399a3fa:modules/runtime/src/rdg.cpp
git show 9399a3fa:docs/architecture/render-rhi.md
```

### 1.1 基线职责、所有权与生命周期快照

1. **核心契约耦合**：
   - `modules/gpu/include/radray/gpu/types.h` 直接定义了 `PresentMode`、`SwapChainStatus`、`NativeSurfaceType`、`NativeSurfaceHandle`、`SwapChainDescriptor`、`SwapChainFrame`（move-only 帧令牌，含 owner + token + 借用 `Texture*` + 两个 `SwapChainSyncObject*`）、`SwapChainSyncObject`、`SwapChain`（含 `AcquireNext`、`Present`、`DiscardAcquiredFrame`、`Recreate`）与 `Device::CreateSwapChain`。
   - `CommandQueueSubmitDescriptor` 携带 `WaitToExecute`（`SwapChainWaitDescriptor`）与 `ReadyToPresent`（`SwapChainSyncObject*`）；Vulkan 将其映射为 binary `VkSemaphore`，而 D3D12 `QueueD3D12::Submit` 完全忽略这两个数组，`AcquireNext` 返回空同步指针。
2. **后端所有权与帧回收机制**：
   - `SwapChainD3D12` 持有 `ComPtr<IDXGISwapChain3>`、frame-latency waitable event 与后备缓冲包装数组；使用 `DXGI_PRESENT_DO_NOT_WAIT` 呈现，在 `ResizeBuffers` 或后备缓冲刷新失败时留在待重建残态，依赖后续 `AcquireNext` 返回 `RequireRecreate`。
   - `SwapChainVulkan` 持有 `VkSurfaceKHR`、`VkSwapchainKHR`、信号量池及 `SwapChainRetirementVulkan`；在未启用 `VK_EXT_swapchain_maintenance1` 的前提下，每次 `AcquireNext` 同时传入 binary semaphore 与原生 `VkFence`，靠“后续同 image 的 acquire fence 完成”反证上一轮信号量与退休旧代（`oldSwapchain`）可回收；关闭或重建失败清理时仅调用 `vkQueueWaitIdle`，仍留有 Vulkan 规范层面的退出呈现信号量占用保证缺口。
3. **Runtime 集成现状**：
   - `RadRay::runtime` 仅有 `RDGBuilder::ImportBackBuffer(const gpu::SwapChainFrame&)` 负责提取同步指针填入 `RDGSubmitPlan`；`Environment`、`DeviceContext`、`FrameScheduler` 与 `RenderGraphFramePipeline` 均无表面管理、可见性节流、延迟重建或自动呈现逻辑，每个上层应用/测试都必须自行手写完整的交换链状态机。

### 1.2 核心痛点诊断

1. **职责错位导致复杂度双端溢出**：RHI 层原本不知道多槽帧循环（`FrameSlot`），却试图在 `SwapChain` 内部包办原地 `Recreate` 残态恢复、弃帧令牌 `DiscardAcquiredFrame` 与多代异步退休（`SwapChainRetirementVulkan`）；而真正掌握多槽同步和渲染图的 `runtime` 层却完全缺席，迫使调用方反复处理跨平台窗口边界。
2. **原地 `Recreate` 破坏对象不变量**：允许原地修改尺寸/格式使 `SwapChain` 存在“对象指针存活但内部链已空/半失效”及“旧借用 `Texture*` 与外部 `TextureView` 失效”的脆弱窗口；同时 DXGI `ResizeBuffers` 本身无法修改 `Scaling`、`WAITABLE`、`ALLOW_TEARING` 等创建期标志。
3. **缺少色彩空间/HDR、呈现缩放与显式低延迟等待**：裸 `TextureFormat` 无法表达 HDR（scRGB FP16 / HDR10 PQ），也容易在 Vulkan 不同平台的 `BGRA8`/`RGBA8` 支持差异上踩坑；缺少 `VK_EXT_swapchain_maintenance1` 呈现缩放导致窗口拖拽频繁触发 `OUT_OF_DATE`；帧延迟等待耦合在 D3D12 `AcquireNext` 内，Vulkan 无对等的 `WaitForPresent` 节流能力。
4. **核心同步语义含糊**：`SwapChainSyncObject` 伪装成跨平台抽象，实则在 D3D12 下被静默忽略。

---

## 二、经对齐确认的架构决策与备选取舍

### 2.1 确认决策总表

| 编号 | 决策主题 | 确认方案 |
|---|---|---|
| **D1** | **GPU 扩展拆分边界** | 参照 `<radray/gpu/external_resource.h>`，将交换链从 `<radray/gpu/types.h>` 彻底拆出至 `<radray/gpu/swap_chain.h>`（配对 `modules/gpu/src/swap_chain.cpp`），由 `Device::CreateSwapChainExtension()` 创建 `SwapChainExtension`。`<radray/gpu/types.h>` 彻底移除旧交换链枚举与类，仅保留 `TextureState::Present`、`GpuObjectTag::SwapChain` 位值与扩展前置声明。 |
| **D2** | **不可变 `SwapChain` 与按帧取纹理** | 对齐 NRI 对象不可变原则：**不提供 `Recreate` 与 `DiscardAcquiredFrame`**，`SwapChain` 创建成功后配置恒定有效；改分辨率或配置时由上层排空队列、释放视图后“先销毁旧链、再创建新链”，并配合呈现缩放减少拖拽期重建。同时**不暴露创建期预取 `GetTextures()`**，改为提供 `GetBackBufferCount()` 并由 `AcquireNext` 在当帧成功时返回 `{ Texture* BackBuffer, uint32_t BackBufferIndex }`，天然兼容未来 macOS/iOS 原生 Metal `CAMetalLayer::nextDrawable`。 |
| **D3** | **显式 `VulkanBinarySemaphore`** | 在 `<radray/gpu/types.h>` 新增无主机等待/发信接口的独立对象 `gpu::VulkanBinarySemaphore`（名称直接表明仅限 Vulkan 二进制信号量）。`Device::CreateVulkanBinarySemaphore()` 在非 Vulkan 后端返回 `nullptr`；`CommandQueueSubmitDescriptor` 改为 `VulkanWaitSemaphores` / `VulkanSignalSemaphores`；`AcquireNext` / `Present` 接收 `Nullable<VulkanBinarySemaphore*>`，非 Vulkan 后端传 `nullptr`。 |
| **D4** | **改进版 NRI 描述符与 HDR 契约** | 定义 5 档语义 `SwapChainFormat`（`BT709_G22_8BIT`、`BT709_G22_8BIT_SRGB`、`BT709_G22_10BIT`、`BT709_G10_16BIT`、`BT2020_G2084_10BIT`），后端自动选配表面通道顺序（`BGRA8`/`RGBA8`）并通过后备缓冲 `Texture::GetDesc()` 如实回填；采用正交 `SwapChainFlags{Vsync, AllowTearing, Waitable}`、`SwapChainScaling{Stretch, OneToOne}`、`SwapChainGravity`、`QueuedFrameCount`，并补齐 `GetDisplayDesc()` 与 `SetHdrMetadata()`。 |
| **D5** | **外部 `presentId`、等待与销毁** | `Present` 默认使用 ID `0`。启用 `Waitable` 时，调用方可传本链严格递增的非零 ID。生效的 Vulkan 等待模式将 `0` 用作热身，D3D12 首帧即获取延迟令牌。健康设备上，呈现信号量跟随所属链的寿命。Vulkan 有 `swapchainMaintenance1` 时等待已入队的 present fence。兼容路径先有界等待可用的末次成功 ID，再等待呈现队列空闲。 |
| **D6** | **建设备前表面感知查询与队列族固定** | 保持无窗口创建设备为默认路径；在 `VulkanCommandQueueDescriptor` 增加可选 `QueueFamilyIndex`，在 `<radray/gpu_impl/factory.h>` 提供 `IsVulkanSurfaceSupported(...)` 与 `FindVulkanPresentQueueFamily(...)` 建设备前探测入口，在 `SwapChainExtension` 提供 `QuerySurfaceSupport(...)`，并在 `runtime::DeviceContext::Create` 支持可选传入 `NativeSurfaceHandle` 过滤物理设备并将探测通过的 `QueueFamilyIndex` 显式传给 `CreateDevice`。 |
| **D7** | **`runtime` 解耦 `window` 与 0..N 多表面拓扑** | `RadRay::runtime` 保持不链接 `RadRay::window`，仅接收 `gpu::NativeSurfaceHandle` 与纯值 `SurfaceHostState{Width, Height, Visible}`（兼容 `NativeWindow`、嵌入式外部宿主窗口与无头构建）；提供可实例化 **0..N 个**且与管线双向自动解绑的 `SurfacePresenter` 组件，统一覆盖纯离屏、单窗口与多窗口视口。 |
| **D8** | **三态 `RunFrame` 与多窗口节流** | `FrameScheduler::RunFrame()` 优先返回已锁存的 `DeviceLost`。销毁旧链前排空已提交的命令并释放该 Presenter 的视图，保留槽内 `FrameData` 与普通导入纹理的视图。多窗口取帧共享截止时间并轮转等待，`Stretch` 下尺寸变化与 `Suboptimal` 使用同一防抖规则。实际提交的 `RDGSubmitPlan` 决定本次需要 `Present` 的表面。W2/W3 通过完整 RHI 校验覆盖生命周期错误。 |

### 2.2 已评估并排除的备选方案

1. **保留原地 `SwapChain::Recreate` 或 Vulkan 多代异步退休器（未采纳）**：
   - 排除原因：原地 `Recreate` 会制造“重建失败后对象残废”及外部已建 `TextureView` 静默悬空的状态污染，且 DXGI `ResizeBuffers` 无法覆盖 `Scaling`/`AllowTearing`/`Waitable` 变更。开启呈现缩放（`DXGI_SCALING_STRETCH` / `VK_EXT_swapchain_maintenance1`）并在 `runtime` 做稳定帧防抖后，真正切换后备缓冲分辨率属低频事件，排空后“先销毁再创建”可彻底删除 `SwapChainRetirementVulkan` 等高风险状态机。
2. **完全照搬 NRI 暴露创建期 `GetTextures()` 预取全部后备缓冲（未采纳）**：
   - 排除原因：在 macOS/iOS 原生 Metal（`CAMetalLayer`）与 WebGPU 下，系统不提供创建期枚举全部后备纹理的接口，必须每帧调用 `[layer nextDrawable]` 动态获取当帧纹理；预取 `GetTextures()` 会迫使原生 Metal 后端塞入空壳纹理并在 `Acquire` 时偷换底层句柄。改为 `GetBackBufferCount()` + `AcquireNext` 返回当帧有效 `Texture*` 后，D3D12、Vulkan（含 MoltenVK）与未来原生 Metal 完全同构。
3. **照搬 NRI 用特殊常量复用 `gpu::Fence` 充当交换链二进制信号量（未采纳）**：
   - 排除原因：二进制信号量不支持 `GetCompletedValue()`、主机 `Signal(val)`/`Wait(val)` 与外部时间线导出，混入 `gpu::Fence` 会污染时间线单调递增契约并在校验层与 RDG 中引入大量特判。独立出命名的 `gpu::VulkanBinarySemaphore` 并在非 Vulkan 后端禁用，语义最诚实且零伪对象分配。
4. **让 `RadRay::runtime` 直接链接 `RadRay::window`（未采纳）**：
   - 排除原因：会破坏嵌入式动态库宿主（外部进程自持 `HWND` / Xlib `Window` / `wl_surface*` / `CAMetalLayer*`）与 Linux 无头构建的干净依赖边界。通过 `NativeSurfaceHandle` + 3 字段纯值 `SurfaceHostState` 即可完全解耦。

---

## 三、分模块详细设计契约

### 3.1 `RadRay::gpu` 核心净化与 `VulkanBinarySemaphore`（`modules/gpu`）

1. **`modules/gpu/include/radray/gpu/types.h` 与 `modules/gpu/src/types.cpp` 变更**：
   - 删除类型与函数：`PresentMode`、`SwapChainStatus`、`NativeSurfaceType`、`NativeSurfaceHandle`、`SwapChainDescriptor`、`SwapChainFrame`、`SwapChainAcquireResult`、`SwapChainPresentResult`、`SwapChainSyncObject`、`SwapChainWaitDescriptor`、`SwapChain`、`Device::CreateSwapChain` 及对应的 `format_as` 重载。
   - 保留项：`TextureState::Present`（资源屏障状态）、`GpuObjectTag::SwapChain = PipelineState << 3`（维持后续枚举位值不变）。
   - 新增枚举位与扩展前置声明：
     ```cpp
     // GpuObjectTag 末尾追加：
     VulkanBinarySemaphore = PipelineCache << 1

     class SwapChainExtension;
     class VulkanBinarySemaphore;

     struct VulkanBinarySemaphoreWaitDescriptor {
         VulkanBinarySemaphore* Target{nullptr};
         PipelineStages DstStages{PipelineStage::AllCommands};
     };

     struct CommandQueueSubmitDescriptor {
         std::span<CommandBuffer* const> CmdBuffers{};
         std::span<const FenceWaitDescriptor> WaitFences{};
         std::span<const FenceSignalDescriptor> SignalFences{};
         // 仅限 Vulkan 后端使用；D3D12 等非 Vulkan 后端必须保持为空。
         std::span<const VulkanBinarySemaphoreWaitDescriptor> VulkanWaitSemaphores{};
         std::span<VulkanBinarySemaphore* const> VulkanSignalSemaphores{};
     };

     struct VulkanCommandQueueDescriptor {
         QueueType Type{QueueType::Direct};
         uint32_t Count{0};
         // 可选显式固定队列族（如建设备前表面呈现探测选中的队列族）；为空时保持自动分配。
         std::optional<uint32_t> QueueFamilyIndex{};
     };

     /// 仅用于 Vulkan 队列与交换链之间的 GPU-GPU 二进制信号同步；无主机等待或计数值语义。
     class VulkanBinarySemaphore : public GpuObject, public IDebugName {
     public:
         ~VulkanBinarySemaphore() noexcept override = default;
         GpuObjectTags GetTag() const noexcept final;
     };
     ```
   - `Device` 接口变更及测试/基准桩同步：
     - 移除 `CreateSwapChain`；
     - 新增 `virtual Nullable<unique_ptr<VulkanBinarySemaphore>> CreateVulkanBinarySemaphore() noexcept = 0;`（Vulkan 返回有效二进制信号量，D3D12 返回 `nullptr`）；
     - 新增 `virtual Nullable<unique_ptr<SwapChainExtension>> CreateSwapChainExtension() noexcept = 0;`；
     - 同步更新仓库内全部 `gpu::Device` 派生测试/基准桩（`modules/runtime/tests/test_fakes.h` 的 `test::FakeDevice` 与 `benchmarks/bench_transient_parameter_pool/bench_transient_parameter_pool.cpp` 的 `BenchDevice`）。

### 3.2 `RadRay::gpu` 独立交换链扩展（`modules/gpu/include/radray/gpu/swap_chain.h` & `src/swap_chain.cpp`）

1. **枚举与值类型定义**：
   ```cpp
   namespace radray::gpu {

   enum class NativeSurfaceType : int32_t {
       Unknown,
       Win32,    // Display = nullptr,          Handle = HWND
       Metal,    // Display = NSWindow/UIWindow(可选), Handle = CAMetalLayer* (覆盖 macOS / iOS)
       Xcb,      // Display = xcb_connection_t*, Handle = uintptr_t(xcb_window_t)
       Xlib,     // Display = ::Display*,        Handle = uintptr_t(::Window)
       Wayland   // Display = wl_display*,       Handle = wl_surface*
   };

   struct NativeSurfaceHandle {
       NativeSurfaceType Type{NativeSurfaceType::Unknown};
       const void* Display{nullptr};
       const void* Handle{nullptr};

       bool IsValid() const noexcept;
       friend bool operator==(const NativeSurfaceHandle&, const NativeSurfaceHandle&) noexcept = default;
   };

   enum class SwapChainFormat : uint8_t {
       BT709_G22_8BIT,       // SDR 8-bit 非线性存储与非线性视图（UNORM，由末级 Pass 完成编码）
       BT709_G22_8BIT_SRGB,  // SDR 8-bit 硬件 sRGB 视图自动编码（SRGB RTV）
       BT709_G22_10BIT,      // SDR 10-bit (R10G10B10A2_UNORM + BT.709 G2.2)
       BT709_G10_16BIT,      // HDR 线性扩展 sRGB / scRGB (RGBA16_FLOAT + BT.709 G1.0)
       BT2020_G2084_10BIT    // HDR10 PQ (R10G10B10A2_UNORM + BT.2020 ST.2084)
   };

   enum class SwapChainFlag : uint32_t {
       None         = 0x0,
       Vsync        = 0x1,
       AllowTearing = 0x2,
       Waitable     = 0x4
   };
   }  // namespace radray::gpu

   namespace radray {
   template <>
   struct is_flags<gpu::SwapChainFlag> : std::true_type {};
   }  // namespace radray

   namespace radray::gpu {
   using SwapChainFlags = EnumFlags<SwapChainFlag>;

   enum class SwapChainScaling : uint8_t {
       Stretch,
       OneToOne
   };

   enum class SwapChainGravity : uint8_t {
       Min,
       Centered,
       Max
   };

   // 保持基线枚举成员名与底层数值不变（Error = 0 兜底默认构造），在末尾追加新状态，满足仓库枚举兼容硬规则。
   enum class SwapChainStatus : int32_t {
       Error,
       Success,
       RetryLater,
       RequireRecreate,
       Suboptimal,
       SurfaceLost,
       DeviceLost,
       Unsupported,
       InvalidArgument
   };

   struct ChromaticityCoord {
       float X{0.0f};
       float Y{0.0f};
       friend bool operator==(const ChromaticityCoord&, const ChromaticityCoord&) noexcept = default;
   };

   struct DisplayDescriptor {
       ChromaticityCoord RedPrimary{};
       ChromaticityCoord GreenPrimary{};
       ChromaticityCoord BluePrimary{};
       ChromaticityCoord WhitePoint{};
       float MinLuminance{0.0f};
       float MaxLuminance{0.0f};
       float MaxFullFrameLuminance{0.0f};
       float SdrWhiteLevelNits{80.0f};
       bool HdrSupported{false};  // 当前输出配置可用的 HDR。
   };

   struct HdrMetadataDescriptor {
       ChromaticityCoord RedPrimary{};
       ChromaticityCoord GreenPrimary{};
       ChromaticityCoord BluePrimary{};
       ChromaticityCoord WhitePoint{};
       float MaxMasteringLuminance{0.0f};
       float MinMasteringLuminance{0.0f};
       float MaxContentLightLevel{0.0f};
       float MaxFrameAverageLightLevel{0.0f};
   };

   struct SwapChainDescriptor {
       CommandQueue* PresentQueue{nullptr};
       // 借用原生窗口/层与显示连接，须存活至 SwapChain 销毁之后。
       NativeSurfaceHandle Surface{};
       uint32_t Width{0};
       uint32_t Height{0};
       uint32_t BackBufferCount{3};
       uint32_t QueuedFrameCount{2};
       SwapChainFormat Format{SwapChainFormat::BT709_G22_8BIT};
       SwapChainFlags Flags{SwapChainFlag::Vsync | SwapChainFlag::Waitable};
       SwapChainScaling Scaling{SwapChainScaling::Stretch};
       SwapChainGravity GravityX{SwapChainGravity::Centered};
       SwapChainGravity GravityY{SwapChainGravity::Centered};
       // 启用时，该链后备缓冲的视图只能经 SwapChain::CreateBackBufferView 创建。
       bool RestrictViewCreationToSwapChain{false};
   };
   ```

2. **结果类型与 `SwapChain` / `SwapChainExtension` 接口**：
   ```cpp
   struct SwapChainSurfaceSupport {
       SwapChainStatus Status{SwapChainStatus::Error};
       int64_t NativeStatusCode{0};
       bool CanPresent{false};
   };

   struct SwapChainAcquireResult {
       SwapChainStatus Status{SwapChainStatus::Error};
       int64_t NativeStatusCode{0};
       Nullable<Texture*> BackBuffer{nullptr};
       uint32_t BackBufferIndex{std::numeric_limits<uint32_t>::max()};
   };

   struct SwapChainPresentResult {
       SwapChainStatus Status{SwapChainStatus::Error};
       int64_t NativeStatusCode{0};
   };

   /// 创建后配置不可变。同一原生表面同一时刻最多绑定一条存活的 SwapChain。
   /// 每条 SwapChain 同一时刻至多允许一个尚未 Present 的有效 AcquireNext（Success 或 Suboptimal）。
   /// 销毁前须完成访问后备缓冲的队列工作、重置相关 CommandAllocator 并释放借用纹理的视图。
   /// 健康 Vulkan 设备上，交给 Present 的 releaseSemaphore 须存活到所属 SwapChain 销毁完成。
   class SwapChain : public GpuObject, public IDebugName {
   public:
       ~SwapChain() noexcept override = default;
       GpuObjectTags GetTag() const noexcept final;

       virtual uint32_t GetBackBufferCount() const noexcept = 0;
       /// 宽高、缓冲数和标志反映协商结果。Scaling 和 Gravity 保留创建时的请求策略。
       virtual SwapChainDescriptor GetDesc() const noexcept = 0;
       virtual std::optional<DisplayDescriptor> GetDisplayDesc() const noexcept = 0;
       virtual bool SetHdrMetadata(const HdrMetadataDescriptor& metadata) noexcept = 0;

       /// 为本链当前取得的后备缓冲创建视图。返回的 owner 由调用方在销毁链前释放。
       virtual Nullable<unique_ptr<TextureView>> CreateBackBufferView(const TextureViewDescriptor& desc) noexcept = 0;

       /// Vulkan 的 presentId == 0 直接成功，非零 ID 须属于本链成功入队的 Present。
       /// D3D12 每帧获取或复用延迟令牌。该等待仅用于帧节流，关联信号量的寿命见类契约。
       /// 未开启或当前表面/驱动不支持 Waitable 时返回 Unsupported。
       virtual SwapChainPresentResult WaitForPresent(
           uint64_t presentId,
           uint64_t timeoutMs = std::numeric_limits<uint64_t>::max()) noexcept = 0;

       /// Vulkan 必须传入未发信且无未完成等待的 acquireSemaphore；非 Vulkan 后端必须传 nullptr。
       /// 仅当返回 Success 或 Suboptimal 时 BackBuffer 非空且 acquireSemaphore 入队发信；消费前不得再次调用 AcquireNext。
       virtual SwapChainAcquireResult AcquireNext(
           Nullable<VulkanBinarySemaphore*> acquireSemaphore = nullptr,
           uint64_t timeoutMs = std::numeric_limits<uint64_t>::max()) noexcept = 0;

       /// 每次调用消费一个有效的 RHI Acquire。D3D12 返回 RetryLater 后，下次先重新 AcquireNext。
       /// Vulkan 传入按 BackBufferIndex 绑定且已提交发信的 releaseSemaphore，其他后端传 nullptr。
       /// 开启 Waitable 且 presentId > 0 时，presentId 须在同一 SwapChain 内严格单调递增。
       virtual SwapChainPresentResult Present(
           Nullable<VulkanBinarySemaphore*> releaseSemaphore = nullptr,
           uint64_t presentId = 0) noexcept = 0;
   };

   struct SwapChainCreateResult {
       SwapChainStatus Status{SwapChainStatus::Error};
       int64_t NativeStatusCode{0};
       Nullable<unique_ptr<SwapChain>> Value{nullptr};
   };

   /// 先于所属 Device 销毁；已创建的 SwapChain 可独立于本扩展对象存活（但须先于 Device 销毁）。
   class SwapChainExtension {
   public:
       virtual ~SwapChainExtension() noexcept = default;
       virtual SwapChainSurfaceSupport QuerySurfaceSupport(
           CommandQueue* queue,
           const NativeSurfaceHandle& surface) const noexcept = 0;
       virtual SwapChainCreateResult CreateSwapChain(const SwapChainDescriptor& desc) noexcept = 0;
   };

   }  // namespace radray::gpu
   ```
   - `modules/gpu/CMakeLists.txt`：将 `src/swap_chain.cpp` 加入 `radraygpu` 源列表，实现 `NativeSurfaceHandle::IsValid()`、`SwapChain::GetTag()` 与各枚举的 `format_as`。
   - `RestrictViewCreationToSwapChain` 由建链方选定。`SurfacePresenter` 创建的链始终开启，裸 RHI 链默认关闭。D3D12 和 Vulkan 的 `CreateBackBufferView` 复用各自的设备视图创建逻辑，返回视图的独占所有权。

### 3.3 `RadRay::gpu_impl` 双后端实现、建设备前表面查询与校验层（`modules/gpu_impl`）

1. **文件组织（遵循 `.h` / `.cpp` 同名一一对应硬规则）**：
   - 新增 `modules/gpu_impl/src/swap_chain.h` 与 `src/swap_chain.cpp`：放置跨后端复用的 `SwapChainDescriptor` 基础参数校验、`SwapChainFormat` 属性查询与日志格式化辅助；
   - 新增 `modules/gpu_impl/src/d3d12/swap_chain_d3d12.h` 与 `src/d3d12/swap_chain_d3d12.cpp`：实现 `SwapChainExtensionD3D12` 与 `SwapChainD3D12`，从 `d3d12_impl.h/.cpp` 彻底移除旧 `SwapChainD3D12` 代码；
   - 新增 `modules/gpu_impl/src/vk/swap_chain_vulkan.h` 与 `src/vk/swap_chain_vulkan.cpp`：实现 `SwapChainExtensionVulkan` 与 `SwapChainVulkan`，从 `vulkan_impl.h/.cpp` 彻底移除旧 `SwapChainVulkan`、`SwapChainSyncObjectVulkan` 与 `SwapChainRetirementVulkan` 代码；`vulkan_wsi.h/.cpp` 与 `vulkan_macos_surface.h/.mm` 改包 `<radray/gpu/swap_chain.h>`；
   - 更新 `modules/gpu_impl/include/radray/gpu_impl/factory.h` 与 `src/factory.cpp`：新增建设备前的 Vulkan 表面呈现能力探测与队列族选取函数（前向声明 `struct NativeSurfaceHandle;` 或包含 `<radray/gpu/swap_chain.h>`）：
     ```cpp
     bool IsVulkanSurfaceSupported(
         const InstanceVulkan& instance,
         uint32_t physicalDeviceIndex,
         uint32_t queueFamilyIndex,
         const NativeSurfaceHandle& surface) noexcept;

     std::optional<uint32_t> FindVulkanPresentQueueFamily(
         const InstanceVulkan& instance,
         uint32_t physicalDeviceIndex,
         const NativeSurfaceHandle& surface,
         QueueType queueType = QueueType::Direct) noexcept;
     ```
     内部创建单次临时 `VkSurfaceKHR`，校验物理设备支持 `VK_KHR_swapchain` 且目标队列族同时满足 `queueType` 能力位与 `vkGetPhysicalDeviceSurfaceSupportKHR`，返回首个匹配的 `queueFamilyIndex` 并立即销毁临时表面，零残留状态；`CreateDeviceVulkan` 同步支持读取 `VulkanCommandQueueDescriptor::QueueFamilyIndex` 显式锁定所选队列族。

2. **D3D12 后端契约（`swap_chain_d3d12.h/.cpp`）**：
   - **创建与格式/色彩空间**：
     - 校验 `Surface.Type == NativeSurfaceType::Win32` 且 `IsWindow(hwnd)`；请求宽高为 `0` 返回 `SwapChainStatus::InvalidArgument`，窗口当前客户区为 `0x0`（如最小化）返回 `SwapChainStatus::RetryLater`。
     - 5 档格式映射：
       - `BT709_G22_8BIT` → 存储 `DXGI_FORMAT_R8G8B8A8_UNORM`，借用 `Texture` 逻辑格式 `RGBA8_UNORM`，色彩空间 `DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709`；
       - `BT709_G22_8BIT_SRGB` → 存储 `DXGI_FORMAT_R8G8B8A8_UNORM`，借用 `Texture` 逻辑格式 `RGBA8_UNORM_SRGB`（RTV 自动 sRGB 编码），色彩空间 `DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709`；
       - `BT709_G22_10BIT` → `DXGI_FORMAT_R10G10B10A2_UNORM`（`RGB10A2_UNORM`）+ `DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709`；
       - `BT709_G10_16BIT` → `DXGI_FORMAT_R16G16B16A16_FLOAT`（`RGBA16_FLOAT`）+ `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709`；
       - `BT2020_G2084_10BIT` → `DXGI_FORMAT_R10G10B10A2_UNORM`（`RGB10A2_UNORM`）+ `DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020`。
     - 通过 `IDXGIFactory5::CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING)` 探测撕裂支持。请求 `AllowTearing` 且设备支持时，在 `CreateSwapChainForHwnd` 前向 `DXGI_SWAP_CHAIN_DESC1::Flags` 写入 `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`。缺少支持时清除生效 `GetDesc().Flags` 的 `AllowTearing` 位。`Waitable` 独立设置 `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`，两项同时生效时合并标志。[DXGI Present 标志及创建条件](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-present)
     - `Scaling::Stretch` 映射 `DXGI_SCALING_STRETCH`，`OneToOne` 映射 `DXGI_SCALING_NONE`。后者在 HWND 上沿上边缘对齐，普通布局靠左，`WS_EX_LAYOUTRTL` 布局靠右。DXGI 由窗口布局确定位置，`GravityX/Y` 仅是请求提示。无法创建请求的 `NONE` 模式时返回 `Unsupported`。[Microsoft 的 DXGI 缩放定义](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ne-dxgi1_2-dxgi_scaling)
     - 创建后调用 `MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER)`，升级查询 `IDXGISwapChain4` / `IDXGISwapChain3`，执行 `CheckColorSpaceSupport` + `SetColorSpace1`（色彩空间不支持时返回 `Unsupported`），开启 `Waitable` 时调用 `SetMaximumFrameLatency(QueuedFrameCount)` 并保存 `GetFrameLatencyWaitableObject()`。
   - **`WaitForPresent` 与帧取呈**：
     - `WaitForPresent`：未开启 `Waitable` 返回 `Unsupported`；D3D12 忽略 `presentId` 历史值（**含首帧 `presentId == 0` 在内均不跳过**，遵循 DXGI 预置延迟信号量契约从第一帧起算）：若 `_hasLatencyToken == true` 直接返回 `Success`；否则 `WaitForSingleObjectEx(_waitableObject, timeoutMs, FALSE)`，`WAIT_OBJECT_0` 置 `_hasLatencyToken = true` 并返回 `Success`，`WAIT_TIMEOUT` 返回 `RetryLater`。
     - `AcquireNext`：检查设备未丢失与 `IsWindow(hwnd)`（窗口已销毁返回 `SurfaceLost`，最小化返回 `RetryLater`）；直接读取 `GetCurrentBackBufferIndex()` 返回对应借用 `Texture*` 与索引（不阻塞等待 waitable object，职责已归属 `WaitForPresent`）。
     - `Present` 按 `Vsync` 选择 `syncInterval` 为 1 或 0。窗口模式下，间隔为 0 且建链时已设置撕裂标志才传 `DXGI_PRESENT_ALLOW_TEARING`。间隔为 0 且撕裂未生效时传 `DXGI_PRESENT_DO_NOT_WAIT`。
     - `S_OK` 表示成功入队，清除 `_hasLatencyToken`。`DXGI_ERROR_WAS_STILL_DRAWING` 或 `DXGI_STATUS_OCCLUDED` 返回 `RetryLater`。两种结果都消费本次 RHI Acquire，`RetryLater` 保留已有延迟令牌，下次 `WaitForPresent` 可复用令牌并重新 `AcquireNext`。`DXGI_ERROR_ACCESS_LOST` 返回 `SurfaceLost`，`DXGI_ERROR_INVALID_CALL` 返回 `RequireRecreate`，设备移除经 `MarkDeviceLost` 返回 `DeviceLost`。
   - **显示器描述与 HDR 元数据**：
     - `GetDisplayDesc` 通过 `GetContainingOutput` 和 `IDXGIOutput6::GetDesc1` 读取当前输出的色度、亮度和活动色彩空间。`HdrSupported` 表示当前配置已启用 HDR，`SdrWhiteLevelNits` 缺少系统测量值时保留 `80` 的参考值。建链仍按所请求色彩空间的 `CheckColorSpaceSupport` 结果判定，SDR 输出也可能接收由 DWM 转换的 scRGB 链。[Microsoft 的活动 HDR 与 SDR 输出规则](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range)
     - `SetHdrMetadata` 在持有 `IDXGISwapChain4` 时按 `DXGI_HDR_METADATA_HDR10` 规范精确换算单位：色度坐标乘 `50000` 量化为 `UINT16`；`MaxMasteringLuminance`、`MaxContentLightLevel`、`MaxFrameAverageLightLevel` 按**整 nit**（`1 nit = 1`）量化为 `UINT`/`UINT16`；仅 `MinMasteringLuminance` 按 **`0.0001` nit**（乘 `10000`）量化为 `UINT`，再调用 `SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, ...)`。

3. **Vulkan 后端契约（`swap_chain_vulkan.h/.cpp` & `vulkan_impl.cpp`）**：
   - **Instance 与 Device 扩展协商**：
     - `InitVulkanEnvImpl` 在启用了任一平台表面扩展时，按可用性额外启用 `VK_KHR_get_surface_capabilities2`、`VK_EXT_surface_maintenance1`、`VK_EXT_swapchain_colorspace`；
     - `CreateDeviceVulkan` 使用当前 Instance 下枚举到的设备扩展和相应 feature 建立启用清单。`VK_KHR_swapchain` 依赖已启用的 `VK_KHR_surface`，两项二代 ID/wait 依赖 `VK_KHR_get_surface_capabilities2`，EXT swapchain maintenance 依赖已启用的 EXT surface maintenance。无 WSI 的 Instance 仍可创建离屏设备。[Vulkan 扩展依赖和设备扩展枚举规则](https://docs.vulkan.org/spec/latest/chapters/extensions.html) [二代呈现等待依赖](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_present_wait2.html) [EXT maintenance 依赖](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_swapchain_maintenance1.html)
       - `VK_EXT_swapchain_maintenance1`（`VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT::swapchainMaintenance1`，可选启用，缺失时保留窗口呈现能力并走回退销毁路径）；
       - `VK_KHR_present_id2` + `VK_KHR_present_wait2`（支持时启用二代特性）；
       - `VK_KHR_present_id` + `VK_KHR_present_wait`（支持时同步启用一代特性，供表面级未暴露二代能力时平滑降级）；
       - `VK_EXT_hdr_metadata`。
   - **创建、呈现模式先行、呈现等待协商、格式优选与呈现缩放**：
     - 请求宽高为 `0` 直接返回 `InvalidArgument`（若请求宽高非零而表面当前 `0x0` 最小化导致不可建链则返回 `RetryLater`）。
     - 先选呈现模式。`Vsync` 选择 `FIFO`。关闭 `Vsync` 时，请求撕裂按 `IMMEDIATE → MAILBOX → FIFO` 选择，其余按 `MAILBOX → FIFO` 选择。`GetDesc().Flags` 依据最终模式回填，`IMMEDIATE` 对应 `AllowTearing`，`FIFO` 对应 `Vsync`，`MAILBOX` 的这两位均清除。
     - **创建期 `Waitable` 能力协商**：当请求含 `SwapChainFlag::Waitable` 时，在 `vkCreateSwapchainKHR` 前协商：
       - 若 Instance 已启用 `VK_KHR_get_surface_capabilities2` 且设备已启用二代特性，通过 `vkGetPhysicalDeviceSurfaceCapabilities2KHR` 查询 `VkSurfaceCapabilitiesPresentId2KHR` 与 `VkSurfaceCapabilitiesPresentWait2KHR`；当 `presentId2Supported && presentWait2Supported` 同时为真时，在 `VkSwapchainCreateInfoKHR::flags` 置入 `VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR` 并选定二代等待模式（满足 `VUID-vkWaitForPresent2KHR-None-10815/10816` 与 `10822`）；
       - 否则（含 Instance 未启用 `VK_KHR_get_surface_capabilities2` 或表面不支持二代）若设备已启用一代 `presentId` + `presentWait` 特性，选定一代等待模式；
       - 否则清除生效 `GetDesc().Flags` 中的 `SwapChainFlag::Waitable`（后续 `WaitForPresent` 直接返回 `Unsupported`）。
     - **呈现缩放能力查询**：若 Instance 已启用 `VK_KHR_get_surface_capabilities2` + `VK_EXT_surface_maintenance1` 且设备已启用 `VK_EXT_swapchain_maintenance1`，将前面选定的 `VkPresentModeKHR` 填入 `VkSurfacePresentModeEXT` 链入输入 `VkPhysicalDeviceSurfaceInfo2KHR::pNext`（满足 `VUID-vkGetPhysicalDeviceSurfaceCapabilities2KHR-pNext-07777`），查询输出 `VkSurfacePresentScalingCapabilitiesEXT`：当请求的 `Scaling` 与 `GravityX`/`GravityY` 受表面支持时，按 `minScaledImageExtent` / `maxScaledImageExtent` 校验请求宽高并链入 `VkSwapchainPresentScalingCreateInfoEXT`；否则按未缩放 `currentExtent` / `minImageExtent` / `maxImageExtent` 解析（解析出 `0x0` 时不调用 `vkCreateSwapchainKHR`，直接销毁 `VkSurfaceKHR` 并返回 `RetryLater`）。
     - 5 档 `SwapChainFormat` 按表面支持的 `VkSurfaceFormatKHR` 匹配：
       - `BT709_G22_8BIT` / `BT709_G22_8BIT_SRGB`：按 `B8G8R8A8_{UNORM,SRGB}` → `R8G8B8A8_{UNORM,SRGB}` 顺序优选搭配 `VK_COLOR_SPACE_SRGB_NONLINEAR_KHR`，并将选中的 `BGRA8_UNORM(_SRGB)` 或 `RGBA8_UNORM(_SRGB)` 如实写入借用 `ImageVulkan` 的 `TextureDescriptor::Format`；
       - `BT709_G22_10BIT`：严格匹配 `VK_FORMAT_A2B10G10R10_UNORM_PACK32` + `VK_COLOR_SPACE_SRGB_NONLINEAR_KHR`（对应 `TextureFormat::RGB10A2_UNORM`，与 `DeviceVulkan::ValidateTextureView` 1:1 一致；不接受通道反序的 `A2R10G10B10`，缺失时返回 `Unsupported`）；
       - `BT709_G10_16BIT`：匹配 `VK_FORMAT_R16G16B16A16_SFLOAT` + `VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT`（`RGBA16_FLOAT`）；
       - `BT2020_G2084_10BIT`：严格匹配 `VK_FORMAT_A2B10G10R10_UNORM_PACK32` + `VK_COLOR_SPACE_HDR10_ST2084_EXT`（`RGB10A2_UNORM`；缺失时返回 `Unsupported`）。
     - 常规 Vulkan WSI 未提供当前显示器的完整色度与亮度数据时，`GetDisplayDesc()` 返回 `std::nullopt`。`SetHdrMetadata` 在设备启用 `VK_EXT_hdr_metadata` 且参数有效时，将浮点色度坐标和以 nit 表示的亮度直接填入 `VkHdrMetadataEXT`，调用 `vkSetHdrMetadataEXT` 后返回 `true`。缺少扩展时返回 `false`。[Vulkan HDR 字段与单位](https://docs.vulkan.org/refpages/latest/refpages/source/VkHdrMetadataEXT.html)
   - **同步、`WaitForPresent` 与安全销毁**：
     - `VulkanBinarySemaphoreVulkan` 包装单个 binary `VkSemaphore`；`QueueVulkan::Submit` 将 `VulkanWaitSemaphores` / `VulkanSignalSemaphores` 与 timeline `Fence` 合并至单次 `VkSubmitInfo` 提交。
     - `AcquireNext(acquireSem, timeoutMs)` 调用 `vkAcquireNextImageKHR`（不传 acquire fence，亦**不在 `AcquireNext` 内同步等待旧 present fence**，保持 `timeoutMs = 0` 严格非阻塞；同图像 `releaseSemaphore` 的稳态重发信由后续 `Queue::Submit` 等待本次 `acquireSem` 建立 GPU 顺序）：`VK_SUCCESS` / `VK_SUBOPTIMAL_KHR` 返回对应后备缓冲与索引，并在启用 `swapchainMaintenance1` 时标记该 `imageIndex` 为“已 acquire 未 present”；`VK_TIMEOUT` / `VK_NOT_READY` 返回 `RetryLater`（信号量未发信）；`VK_ERROR_OUT_OF_DATE_KHR` 返回 `RequireRecreate`；`VK_ERROR_SURFACE_LOST_KHR` 返回 `SurfaceLost`。
     - `Present(releaseSem, presentId)`：若启用 `swapchainMaintenance1`，先以 `vkGetFenceStatus == VK_SUCCESS` 非阻塞回收 `_pendingPresentFences` 中已完成的围栏并 `vkResetFences` 取出一个未发信 `presentFence`（无已完成围栏则新建）链入 `VkSwapchainPresentFenceInfoEXT`；若生效 `Waitable` 且 `presentId > 0`，链入 `VkPresentId2KHR` 或 `VkPresentIdKHR`；加呈现队列锁提交 `VkPresentInfoKHR` 后**按返回码精确分流**：
       - 健康设备在创建本次 present fence 时耗尽内存，或 `vkQueuePresentKHR` 返回 `VK_ERROR_OUT_OF_HOST_MEMORY` / `VK_ERROR_OUT_OF_DEVICE_MEMORY` 时，本次呈现等待均未入队。仅将已取得且未提交的 fence 放回空闲池。链进入 OOM 终止态，保留 `imageIndex` 供关闭时回收。
       - **`VK_ERROR_DEVICE_LOST`（同步对象状态不确定）**：调用 `MarkDeviceLost` 进入设备丢失终态，该 `presentFence` **不放回可复用空闲池**，统一交由丢失态析构直接销毁；
       - 对 `VK_SUCCESS`、`VK_SUBOPTIMAL_KHR` 及规范明确仍视作入队的呈现拒绝（本方案涉及 `VK_ERROR_OUT_OF_DATE_KHR` 和 `VK_ERROR_SURFACE_LOST_KHR`），清除图像的 acquire 标记，将本次 fence 放入 `_pendingPresentFences`。遇到未定义入队状态的意外原生错误，沿用健康设备不可恢复错误的诊断终止路径。[Vulkan 对呈现失败与入队的规定](https://docs.vulkan.org/refpages/latest/refpages/source/vkQueuePresentKHR.html)
       - 仅当本次原生呈现附带非零 ID 且返回 `VK_SUCCESS` / `VK_SUBOPTIMAL_KHR` 时，更新链内的 `_lastSuccessfulPresentId`。此值供裸 RHI 链与 Runtime 共用的销毁路径读取，失败调用保留原值。校验层核对可等待 ID 的规则见下节。
     - `WaitForPresent(presentId, timeoutMs)`：未生效 `Waitable` 返回 `Unsupported`；`presentId == 0` 直接返回 `Success`；否则按创建期协商结果调用 `vkWaitForPresent2KHR` 或 `vkWaitForPresentKHR`，`VK_TIMEOUT` 映射 `RetryLater`，`VK_ERROR_OUT_OF_DATE_KHR` 映射 `RequireRecreate`。
     - `SwapChainVulkan::Destroy()` 在调用方已退休图像访问后执行。健康设备启用 `swapchainMaintenance1` 时，释放仍持有的图像，等待 `_pendingPresentFences` 中所有已入队的 fence，再销毁句柄。裸 RHI 调用方若取得图像后直接关闭，可先提交只等待本次 acquire 信号量的空命令批次并等其完成，再释放图像和信号量。[Vulkan 图像释放条件](https://docs.vulkan.org/refpages/latest/refpages/source/VkReleaseSwapchainImagesInfoKHR.html)
     - 缺少 `swapchainMaintenance1` 且已有呈现入队时，若 `Waitable` 生效且保存了非零成功 ID，先用协商的 v1/v2 等待该 ID 一次，预算为 `100 ms`。成功、超时或表面失效后，健康设备均继续对所属呈现队列调用 `vkQueueWaitIdle`。没有可等待 ID 时直接等待队列。该预算只约束 ID 等待，队列等待本身没有超时参数。此兼容路径保留旧驱动支持，规范对呈现信号量退休的显式保证来自 present fence。任一步观察到设备丢失即转入 `EnsureLostDeviceDrained()` 的单次终态清理。[Khronos 对交换链信号量复用与关闭的说明](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html)

4. **RHI 校验层契约（`modules/gpu_impl/src/rhi_validation.cpp`）**：
   - **`VulkanBinarySemaphoreValidation` 的提交状态与寿命**
     - 在非 Vulkan 后端调用 `CreateVulkanBinarySemaphore()` 直接返回 `nullptr`；在非 Vulkan 后端向 `Submit` / `AcquireNext` / `Present` 传入非空信号量直接报错拒绝。
     - 按 `render-rhi.md` 的边界校验 CPU 提交次序。信号量的提交状态包括 `Unsignaled`、`SignaledByAcquire`、`SignaledBySubmit`、`PendingPresentWait` 和 `ReacquirableAfterWait`。另外记录交给 `Present` 的信号量所绑定的活链及 `imageIndex`，供同图复用和销毁检查。
       - `AcquireNext` 接受同设备的 `Unsignaled` 信号量。成功取得图像后，该信号量转为 `SignaledByAcquire`。若同图上次呈现的 `releaseSemaphore` 处于 `PendingPresentWait`，转为 `ReacquirableAfterWait` 并记下本次 `acquireSemaphore`。
       - `Queue::Submit` 成功后才更新状态。等待项须为 `SignaledByAcquire` 或 `SignaledBySubmit`，同批去重，消费后回到 `Unsignaled`。普通发信项须为 `Unsignaled`。重发信 `ReacquirableAfterWait` 须在同批等待其 `requiredAcquireSem`，或已在 GPU 执行顺序上位于该等待之后。两类发信项在提交成功后都转为 `SignaledBySubmit`。跨队列执行次序由调用方建立，GPU 在途竞态交由 VVL 检查。
       - `Present` 接受已提交发信的 `SignaledBySubmit`，在首次有效调用时将它绑定至当前链和图像。健康设备拒绝将仍有绑定的信号量改配给另一条活链或另一图像。已入队的呈现等待转为 `PendingPresentWait`。健康设备 OOM 时保留 `SignaledBySubmit` 和绑定，走该链的 OOM 退出路径。`DeviceLost` 时同步对象状态不确定，设备进入终态，仅作丢失设备清理。
       - 健康设备上，显式 `Destroy()` 与析构均须检查活链绑定。`Queue::Wait()`、任意 ID 的 `WaitForPresent()` 和同图重新取得都保留该绑定。只有所属链的底层 `Destroy()` 完成才解除绑定。已退休的呈现等待可清理，OOM 留下的 `SignaledBySubmit` 仍保留其负载状态，队列排空后可销毁。对未绑定的 `SignaledByAcquire` 仍拒绝提前销毁。设备丢失后允许终态清理，解除双方记录，原生对象按 `EnsureLostDeviceDrained()` 路径释放，覆盖部分窗口已 acquire 的情况。
   - **`SwapChainExtensionValidation` 与 `SwapChainValidation`**：
     - 维护单挂起帧 `_hasAcquiredImage` 与 Vulkan OOM 终止标志 `_presentOomUnconsumed`。重复 `AcquireNext`、无有效图像的 `Present` 以及重试同一个已消费的 RHI Acquire 均报告契约错误。D3D12 `Present` 返回 `RetryLater` 也清除 `_hasAcquiredImage`。Vulkan OOM 保留原生已获取图像供销毁，终止态拒绝继续取帧或呈现。
     - 借用的 `TextureValidation` 记录其所属交换链。`RestrictViewCreationToSwapChain` 开启时，`DeviceValidation::CreateTextureView` 对该链纹理直接报告错误并返回空值。`SwapChainValidation::CreateBackBufferView` 校验 `desc.Target` 属于本链当前取得的图像，复用设备的视图描述符检查、后端创建和视图包装逻辑。普通纹理和未启用该选项的裸 RHI 链继续支持 `Device::CreateTextureView`。
     - 销毁链前，检查所有后备缓冲视图已释放、录制引用已随相关 `CommandAllocator` 重置，并核验挂起图像。启用 `swapchainMaintenance1` 可在销毁时释放图像，Vulkan OOM 或设备丢失按各自终态清理。校验通过且底层链销毁完成后，解除该链的全部呈现信号量绑定。
     - `Waitable` 生效时校验本链非零 `presentId` 严格递增，`0` 保留为无 ID 的呈现。Vulkan 用闭区间 `[first, last]` 记录原生 `Success` / `Suboptimal` 的非零 ID，新 ID 仅在与末段相邻时合并。等待的非零 ID 必须命中一个区间。连续成功时仅保存一段，一般空间为 `O(r)`，`r` 是成功 ID 的连续区间数。D3D12 等待帧延迟令牌时忽略历史 ID。[Vulkan 等待 ID 的有效用法](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresent2KHR.html)

### 3.4 `RadRay::runtime` 多表面全自动呈现闭环（`modules/runtime`）

1. **环境与设备的表面感知扩展（`gpu_device.h/.cpp`）**：
   - `DeviceContext::Create` 增加可选表面参数：
     ```cpp
     [[nodiscard]] static Nullable<unique_ptr<DeviceContext>> Create(
         Environment& environment,
         const gpu::NativeSurfaceHandle& compatibleSurface = {}) noexcept;
     ```
     当 `compatibleSurface.IsValid()` 且后端为 Vulkan 时，按高性能优先级遍历候选物理设备调用 `gpu::FindVulkanPresentQueueFamily(*instance, candidate.Index, compatibleSurface, gpu::QueueType::Direct)` 过滤掉无呈现能力的设备或非呈现图形队列族，并将选中的 `PhysicalDeviceIndex` 与 `VulkanCommandQueueDescriptor{.Type = Direct, .Count = 1, .QueueFamilyIndex = *presentFamily}` 一并传给 `gpu::CreateDevice`，确保建出的 `Direct` 队列与探测通过的呈现队列族严格一致。
   - `DeviceContext` 按需创建并持有 `unique_ptr<gpu::SwapChainExtension>`，公开 `Nullable<gpu::SwapChainExtension*> GetSwapChainExtension() noexcept;`。

2. **RDG 后备缓冲导入解耦（`rdg.h/.cpp`）**：
   - 移除 `rdg.h` 对旧 `gpu::SwapChainFrame` / `gpu::SwapChainSyncObject` 的引用，无需包含 `<radray/gpu/swap_chain.h>`，直接基于 `<radray/gpu/types.h>` 的 `Texture*`、`VulkanBinarySemaphore*` 及可选外部视图缓存回调定义：
     ```cpp
     struct RDGBackBufferImportDescriptor {
         gpu::Texture* Target{nullptr};
         gpu::TextureState InitialState{gpu::TextureState::Undefined};
         Nullable<gpu::VulkanBinarySemaphore*> VulkanAcquireSemaphore{nullptr};
         Nullable<gpu::VulkanBinarySemaphore*> VulkanReleaseSemaphore{nullptr};
         // Presenter 托管导入取当前槽的 FrameId，裸 RHI 导入留空。
         std::optional<uint64_t> AcquiredFrameId{};
         // 可选：由所属 SurfacePresenter 托管后备缓冲 TextureView 缓存，避免落入 RDGExecution::ViewOwners。
         void* ViewCacheContext{nullptr};
         Nullable<gpu::TextureView*> (*ResolveCachedView)(void* context, const gpu::TextureViewDescriptor& desc) noexcept {nullptr};
     };

     // RDGBuilder:
     RDGTextureHandle ImportBackBuffer(const RDGBackBufferImportDescriptor& desc);
     ```
   - `CompiledRDG` 按后备缓冲的首次访问推导 Vulkan 等待阶段（无 Pass 访问时为 `BottomOfPipe`），保留 `MarkOutput` 与 `TextureState::Present` 末态屏障。`RDGSubmitPlan::GetBackBufferImports()` 返回本次编译图去重后的 `std::span<const RDGBackBufferImportDescriptor>`，其有效期覆盖本次提交。Vulkan 的 `Build()` 从同一批导入项生成 `VulkanWaitSemaphores` 和 `VulkanSignalSemaphores`。D3D12 也保留纹理导入项，两组信号量为空。
   - 对 Presenter 托管的后备缓冲，RDG 自动附件和 Pass 显式调用的 `ctx.ResolveView(...)` 均走 `ResolveCachedView`。缓存按本链的图像索引与规范化的视图描述符查找，缺项时经 `SwapChain::CreateBackBufferView` 创建。缓存持有 owner，Pass 借用视图。`ctx.Resolve(...)` 仍可取得纹理用于拷贝等命令。用该纹理直接调用 `Device::CreateTextureView` 违反托管链的创建契约，启用 RHI 校验时在创建处返回空值并给出诊断。普通 `ImportTexture` 视图沿用各自原有的所有权。

3. **多表面呈现器 `SurfacePresenter`（新增 `modules/runtime/include/radray/runtime/surface_presenter.h` & `src/surface_presenter.cpp`）**：
   - **配置与宿主输入（零 `RadRay::window` 依赖）**：
     ```cpp
     struct SurfaceHostState {
         uint32_t Width{0};
         uint32_t Height{0};
         bool Visible{true};
         friend bool operator==(const SurfaceHostState&, const SurfaceHostState&) noexcept = default;
     };

     struct SurfacePresenterConfig {
         gpu::NativeSurfaceHandle Surface{};
         gpu::SwapChainFormat Format{gpu::SwapChainFormat::BT709_G22_8BIT};
         gpu::SwapChainFlags Flags{gpu::SwapChainFlag::Vsync | gpu::SwapChainFlag::Waitable};
         gpu::SwapChainScaling Scaling{gpu::SwapChainScaling::Stretch};
         gpu::SwapChainGravity GravityX{gpu::SwapChainGravity::Centered};
         gpu::SwapChainGravity GravityY{gpu::SwapChainGravity::Centered};
         uint32_t BackBufferCount{3};
         uint32_t QueuedFrameCount{2};
         /// Scaling::Stretch 下宿主尺寸变化或 Suboptimal 后需保持稳定的帧数才触发销毁重建；0 表示下一帧头立即合并重建。
         uint32_t ResizeSettleFrames{3};
         /// 取帧阶段（WaitForPresent + AcquireNext 共享截止时间）等待预算上限（毫秒）；原生 Present 本身按后端契约执行。
         uint64_t PresentWaitTimeoutMs{100};
     };
     ```
   - **核心职责与内部状态**：
     - 宿主在事件泵后用 `UpdateHostState(SurfaceHostState{width, height, visible})` 或 `SetConfig(...)` 更新目标参数。当所在输出或系统 HDR 能力变化时，宿主可调用 `RequestCreateRetry()`。这些入口只更新内存状态，GPU 操作留到 `RunFrame()`。
     - 内部持有：
       - `Nullable<RenderGraphFramePipeline*> _registeredPipeline{nullptr}`（至多注册到一个管线，与管线双向维护解绑防悬空）；
       - `unique_ptr<gpu::SwapChain> _swapChain`；
       - 按当前调度器的 `slotCount` 准备 `_slotAcquireSemaphores`。Vulkan 在首次取帧前须成功创建整组 acquire 信号量。已注销的 Presenter 登记到同设备的另一管线时，按新槽数准备该数组。
       - `_imageReleaseSemaphores` 按 `BackBufferIndex` 分配。`_backBufferViewCache` 持有本链托管视图的 owner，缓存寿命止于本链销毁前。
       - 单调递增的提交序号 `uint64_t _nextPresentId{0}` 与容量为 `QueuedFrameCount` 的**已成功 `presentId` 环形队列 `_successfulPresentIds`**（每次重建归零，消除失败 `Present` 造成的编号空洞，保证传给 `WaitForPresent` 的非零 ID 必属实际成功提交集合）；
       - `_lastStatus` 保存最近一次实际建链或运行状态，`GetLastStatus()` 供宿主读取。`Unsupported` / `InvalidArgument` 置位 `_createBlocked`。配置、尺寸或可见性实际变化，以及宿主显式调用 `RequestCreateRetry()`，均解除相应的建链锁存。相同宿主状态的重复上报保留锁存。
       - 建链成功时保存本次采用的宿主请求宽高。实际后备缓冲尺寸取自 `SwapChain::GetDesc()` 与 `Texture::GetDesc()`，供渲染使用。宿主请求相对上次成功建链发生变化，或本链报告 `Suboptimal`，置位软重建。改配置、`RequireRecreate`、`SurfaceLost` 或需弃链的 `Error` 置位硬重建。
       - 当前帧获取快照包含 `FrameId`、`Texture*`、`BackBufferIndex` 和对应的 Vulkan 信号量。`HasAcquiredFrame()` 表示已有有效 Acquire，实际参与呈现的表面在最终图提交前确定。
     - 对宿主与 `SetupGraph` 暴露简洁接口：
       - `gpu::SwapChainStatus GetLastStatus() const noexcept;`
       - `void RequestCreateRetry() noexcept;` 只解除无链表面的 `_createBlocked`，保留 `_lastStatus` 到下次实际尝试。重复通知合并，下一次表面可见且宽高非零时尝试一次建链。再次返回 `Unsupported` / `InvalidArgument` 时重新锁存。已有健康链继续呈现。
       - `bool HasAcquiredFrame() const noexcept;`
       - `gpu::SwapChainDescriptor GetActiveSwapChainDesc() const noexcept;`
       - `RDGTextureHandle ImportBackBuffer(RDGBuilder& graph, gpu::TextureState initialState = gpu::TextureState::Undefined);` 将快照写入指定图，`AcquiredFrameId` 取当前槽的帧号，`ViewCacheContext` 指向本 Presenter。同图重复导入须具有相同的纹理、初态、帧号、缓存来源与同步对象，才复用原项。临时图或被放弃的图只影响该图自己的导入清单。

4. **`FrameScheduler` 与 `FramePipeline` / `RenderGraphFramePipeline` 全自动编排（`frame_pipeline.h`、`frame_scheduler.h/.cpp`、`render_graph_pipeline.h/.cpp`）**：
   - **`FrameRunResult` 三态升级**：
     ```cpp
     enum class FrameRunResult : uint8_t {
         Submitted,   // 队列已接收本帧提交，个别表面的 Present 可以返回 RetryLater。
         Skipped,     // 所有注册表面均不可见/零尺寸/暂未就绪/建链受阻，且管线本帧无离屏工作，零 GPU 提交
         DeviceLost   // 设备已丢失
     };
     ```
     `FrameScheduler::RunFrame() noexcept` 入口和每个可能返回 `Skipped` 的出口都检查 `Device::IsDeviceLost()`。健康设备跳帧时，保留已开启槽的准备窗口，重复 `BeginFrame()` 仍可向同一槽 `Emplace`。设备丢失的出口关闭已开启槽的登记窗口，保留其数据供 `WaitIdle()` 回收。
   - **`FramePipeline` 生命周期钩子与 `RenderGraphFramePipeline` 内建托管**：
     - `RenderGraphFramePipeline` 提供 `RegisterPresenter(SurfacePresenter&)`、`UnregisterPresenter(SurfacePresenter&)` 和 `virtual bool HasOffscreenWork() const noexcept;`。默认实现在同名 `.cpp` 中返回 `_presenters.empty()`，保持纯离屏管线每帧运行。带窗口的管线若另有后台烘焙或读回，可覆写此函数。
     - `FramePipeline` 增加帧前重建与槽获取钩子，由 `FrameScheduler::RunFrame()` 在安全状态边界依次调用：
       1. **`PreparePresenters(bool& outNeedDrainCommands)`（早于内部自动 `BeginFrame()`，此时 `_running == false`）**：
          - 每次 `RunFrame()` 最多推进一次各 Presenter 的 `stableFrames`。首次软重建请求开始计数，宿主宽高再次变化时重新计数。相同宽高下连续出现的 `Suboptimal` 合并为一次待处理请求。若宿主尺寸变回上次建链采用的请求，撤销单纯由尺寸引起的重建，保留驱动报告的 `Suboptimal`。
            - 若 `!hostState.Visible || hostState.Width == 0 || hostState.Height == 0`：本帧该表面不可呈现（已有链保留不盲目销毁，避免最小化恢复时无谓重绑）；
            - 若可见且宽高非零：
              - 若当前**无链**（`_swapChain == nullptr`）：当 `!_createBlocked` 时标记本帧执行**首次建链**，但**不置位** `outNeedDrainCommands`（无旧链资源在途，即使某一无链子窗口持续返回 `RetryLater` 也绝不排空其他正常渲染窗口）；
              - 若当前**已有旧链**（`_swapChain != nullptr`）：当 `_hardRecreate == true`，或（`_softRecreate == true` 且满足 `Scaling == OneToOne || ResizeSettleFrames == 0 || stableFrames >= ResizeSettleFrames`）时，标记本帧销毁重建并置位 `outNeedDrainCommands = true`（驱动拖拽期连续返回的 `Suboptimal` 归入 `_softRecreate`，在 `Stretch` 模式下遵守 `ResizeSettleFrames` 防抖，不会逐帧排空）。
          - 若没有可见可运行表面且 `!HasOffscreenWork()`，健康设备返回 `Skipped`，已丢失设备返回 `DeviceLost`。保留调用方通过 `BeginFrame()` 准备的数据。
          - 有旧链待销毁时只调用一次 `DrainSubmittedCommands()`。它通过现有 `WaitSlot` 退休所有在途槽并发出各一次 `OnSlotRetired`，随后对各槽执行 `ResetCommandStorage()`，跳过调用方已通过 `BeginFrame()` 重置并开启的当前槽。所有槽的 `FrameData` 和普通导入的 `ViewOwners` 继续按原生命周期保留。对每条待重建的链，依次清空对应 Presenter 的视图缓存、销毁交换链（执行 §3.3 的原生关闭流程）、释放该链的按图像信号量。
          - 为待建链表面启用 `RestrictViewCreationToSwapChain`，记录建链状态。先在局部持有新链和按实际图像数创建的 Vulkan release 信号量，全组就绪后再发布并保存本次宿主请求宽高。中途创建信号量失败时释放这一组临时对象，健康设备记录 `Error` 并留待下一帧重试。`RetryLater` 留待下一帧，`Unsupported` / `InvalidArgument` 置位 `_createBlocked`，`DeviceLost` 立即上报。无链表面的各次尝试均无需排空其他窗口。
       2. **`BeginFrame()` 与 `AcquirePresenters(FrameSlot& slot)`（共享截止时间与轮转多窗口防阻塞）**：
          - 复用调用方已开启的 `slot` 或自动执行 `BeginFrame()` 等待并重置当前 `slot`（确保本槽 `_slotAcquireSemaphores[slot.GetIndex()]` 在上一轮提交中的等待已在 GPU 完成）。
          - `TryAcquire(presenter, deadline)` 在 `Waitable` 关闭时直接按剩余预算调用 `AcquireNext`。在生效 `Waitable` 时读取 `_successfulPresentIds` 的队首，队列未满 `QueuedFrameCount` 时传 `0`。D3D12 每帧获取或复用延迟令牌。`WaitForPresent` 使用距同一 `deadline` 的剩余时间，`RetryLater` 结束本次尝试，`DeviceLost` 立即上报，`RequireRecreate` / `SurfaceLost` 转入硬重建。等待为 `Suboptimal` 时标记软重建。只有等待为 `Success` 或 `Suboptimal` 才继续，其余状态原样返回。调用 `AcquireNext` 前重新计算剩余预算，只有本次 Acquire 返回有效图像才记录快照。
          - **多窗口 / 离屏防阻塞调度策略**：
            - 当仅存在 **1 个**就绪可见表面且 `!HasOffscreenWork()` 时：以 `deadline = now + PresentWaitTimeoutMs`（默认 `100ms`）调用 `TryAcquire`；
            - 当存在 **多个**就绪可见表面或 `HasOffscreenWork() == true` 时：先对全部就绪可见表面以零预算（`0ms`）非阻塞轮询 `TryAcquire`；仅当 `!HasOffscreenWork()` 且本轮非阻塞轮询**没有任何表面**获取到图像时，优先选择最近成功呈现（或按 `_pacingCursor` 轮转跳过上一帧超时的表面）执行一次 `PresentWaitTimeoutMs` 等待（若超时则推进 `_pacingCursor` 避免下一帧继续等同一遮挡窗口），唤醒后再对其余未获取表面补做一次 `0ms` 轮询，避免健康窗口被遮挡窗口反复拖慢。
          - 状态处理：
            - `Success`：记录当帧后备缓冲并标记该表面最近活跃；
            - `Suboptimal`：记录当帧后备缓冲（本帧照常渲染与 `Present`），置位 `_softRecreate = true`；
            - `RequireRecreate` / `SurfaceLost`：本帧跳过该表面（信号量未发信），置位 `_hardRecreate = true`；
            - `RetryLater`：本帧跳过该表面；
            - 取帧前的等待或 `AcquireNext` 返回健康设备 `Error` 时，记录状态，跳过该表面并安排重建。本轮其他表面已经成功的 Acquire 仍进入构图、提交和呈现。契约错误 `InvalidArgument` 走健康设备诊断路径。
            - `DeviceLost`：立即返回 `FrameRunResult::DeviceLost`。
          - 若所有表面均未获取到有效帧且 `!HasOffscreenWork()`，保留 `_slotBegun` 和当前槽已准备的数据。此时已锁存设备丢失则返回 `DeviceLost`，否则返回 `Skipped`。下次可复用该槽，`FrameId` 保持原值。
       3. **`Extract` → `Prepare` → `Record` → `Submit`（由 `Submit` 决定槽入途）**：
          - `SetupGraph` 可用 `presenter.ImportBackBuffer(graph)` 导入当前已获取的表面。进入 `SubmitFrame(slot, plan)` 前，管线将最终 `CompiledRDG::CreateSubmitPlan()` 中带 `AcquiredFrameId` 的项与本次所有获取快照逐一核对。帧号须等于 `slot.GetFrameId()`，纹理 `Target` 与 Presenter 的 `ViewCacheContext` 须对应，双方各出现一次。Vulkan 还核对 `plan.Build()` 里本次 acquire 的等待与该图像 release 的发信各出现一次。D3D12 用帧号、纹理与 Presenter 身份完成核对。
          - 缺项、冲突或过期导入按现有健康设备构图错误路径在提交前报错并终止。核对通过后按注册顺序保存本次要呈现的表面及图像索引，直到呈现结束。覆盖 `SubmitFrame` 的实现可追加 fence，携带 Presenter 时，返回 `true` 表示已成功提交这份核对过的 `plan.Build()`。
          - **槽在途边界由 `Queue::Submit` 唯一决定**：一旦 `Queue::Submit` 返回 `true`，该槽命令与时间线围栏已进入队列，调度器必定将其置为 `slot._inFlight = true`、`_slotBegun = false`、递增 `_nextFrameId` 并轮转 `_currentSlotIndex`（确保后续 `WaitIdle()` 必定触发 `Wait` 与 `OnSlotRetired` 回收该槽）；
          - `Queue::Submit` 成功后，按核对清单逐个调用 `Present`。生效 `Waitable` 的链取下一个非零 ID，其余链传 `0`。
            - `Success` 或 `Suboptimal` 时，将本次非零 ID 推入 `_successfulPresentIds`，满额弹出最旧项。`Suboptimal` 另置位软重建。
            - D3D12 `RetryLater` 消费本次 Acquire，保留已有 latency token 与成功 ID 队列。下次重新 `AcquireNext`，本次继续呈现清单中的其他表面，此状态本身不触发重建。
            - `RequireRecreate` / `SurfaceLost` / `Error` 置位 `_hardRecreate`，本次 ID 跳过。
            - `DeviceLost` 进入设备丢失终态，停止后续呈现并返回 `FrameRunResult::DeviceLost`。已提交的槽仍在途。
          - 处理完清单后，健康设备返回 `FrameRunResult::Submitted`，包括所有表面均返回 D3D12 `RetryLater` 的情况。
     - **双向自动解绑与窗口关闭安全**：
       - 注册、注销和关闭在调度器帧回调之外串行执行。管线在受调度器管理期间借用该调度器。`UnregisterPresenter` 处理已有提交的 Presenter 时，先经调度器执行 `DrainSubmittedCommands()`，再移除登记并清除反向指针。这样显式注销后再析构、以及仍登记时直接析构，都已满足命令分配器和视图的释放条件。尚未参与提交的 Presenter 可直接解绑。
       - `Shutdown()` 与析构共用幂等关闭路径。若仍登记，先注销，再依次清空视图缓存、销毁链、释放按图像及按槽持有的信号量。若调度器先析构，由其现有 `WaitIdle()` 完成退休和槽清理，再解除管线对调度器的借用。管线析构清空各 Presenter 的反向指针。两种析构顺序下，设备与原生窗口都须存活到各自的链释放完毕。
       - 宿主在 `ShouldClose()` 或 `EventCloseRequested` 的帧外关闭路径调用 `presenter.Shutdown()`，随后销毁原生窗口。Win32 普通 `SetSize` 和 `SetPosition` 也触发 `EventBeforeSurfaceChange`，该事件继续用于宿主状态通知。

---

## 四、分阶段实施与多平台验收路线

| 阶段 | 范围与涉及模块 | 验收标准 |
|---|---|---|
| **`W1` `RadRay::gpu` 核心净化与 `<radray/gpu/swap_chain.h>` 契约落地** | 从 `modules/gpu/include/radray/gpu/types.h` 与 `src/types.cpp` 移除全部旧交换链类型，新增 `VulkanBinarySemaphore`、`VulkanCommandQueueDescriptor::QueueFamilyIndex` 与 `Device::CreateSwapChainExtension`；新增 `modules/gpu/include/radray/gpu/swap_chain.h` 与 `src/swap_chain.cpp`；同步更新 `test::FakeDevice` 与 `bench_transient_parameter_pool` 的 `BenchDevice`；更新 `modules/gpu/CMakeLists.txt` 与 `modules/gpu/tests/` | `RadRay::gpu` 编译零警告；`gpu` 契约单测验证：① `<radray/gpu/types.h>` 不包含任何 `SwapChainDescriptor` / `NativeSurfaceHandle` 符号；② `SwapChainStatus` 保持基线枚举成员名与底层数值不变（`Error == 0`、`RetryLater`、`RequireRecreate` 等）并追加 `Unsupported`、`InvalidArgument`；③ 迁移的 `NativeSurfaceType` 仍以 `int32_t` 为底层类型，`NativeSurfaceHandle::IsValid()` 覆盖 `Win32`、`Metal`、`Xcb`、`Xlib`、`Wayland` 及 64 位系统下 32 位 XID 高位非零拒绝；④ 全部新枚举 `format_as` 与标志位运算正确。 |
| **`W2` `RadRay::gpu_impl` 双后端实现拆分与完整校验** | 新增 `src/swap_chain.h/.cpp`、`src/d3d12/swap_chain_d3d12.h/.cpp`、`src/vk/swap_chain_vulkan.h/.cpp`；清理 `d3d12_impl.h/.cpp` 与 `vulkan_impl.h/.cpp` 旧交换链及退休器代码；在 `factory.h/.cpp` 实现 `IsVulkanSurfaceSupported` 与 `FindVulkanPresentQueueFamily` 并在 `CreateDeviceVulkan` 落实 `QueueFamilyIndex`；在 `rhi_validation.cpp` 实现 `VulkanBinarySemaphoreValidation` 与 `SwapChainValidation`；重写 `test_swapchain.cpp` 与 `test_vulkan_swapchain.cpp` | Windows（D3D12、Vulkan）、Linux（XCB、Xlib、Wayland 和无头构建）与 macOS 编译零警告。[W2 后端与 RHI 校验用例](#w2-后端与-rhi-校验用例) |
| **`W3` `RadRay::runtime` 多表面呈现闭环与 RDG 迁移** | 扩展 `DeviceContext::Create` 表面过滤+队列族透传与 `GetSwapChainExtension`；迁移 `rdg.h/.cpp` 至 `RDGBackBufferImportDescriptor`（含外部专属视图缓存回调）与 `VulkanBinarySemaphore`；新增 `surface_presenter.h/.cpp`；升级 `FrameScheduler::RunFrame()` 为 `FrameRunResult`（含不触碰任何槽 `FrameData` 与 `ViewOwners` 的 `DrainSubmittedCommands`）并在 `FramePipeline` / `RenderGraphFramePipeline` 落地 0..N 表面全自动闭环；更新 `modules/runtime/tests/` 并新增 `test_surface_presenter.cpp` | 以 `-DRADRAY_BUILD_BENCHMARKS=ON` 编译全工程及 `bench_transient_parameter_pool`，通过 Runtime 全量单测与真实 GPU 集成测试。`modules/runtime/CMakeLists.txt` 保持零 `RadRay::window` 依赖。[W3 调度器与 RDG 用例](#w3-调度器与-rdg-用例) |
| **`W4` 长期事实文档同步与静态检查** | 在 `W1`～`W3` 代码全部落地验证后，同步更新 `docs/architecture/{overview,render-rhi,runtime}.md` 与 `docs/guide/{build-test,testing}.md` | `python tools/check_docs.py` 与 `git diff --check` 零错误，所有文档准确反映实现后的新扩展架构与三态帧调度契约。 |

### Windows 窗口测试与前台隔离

- W2、W3 真实窗口用例在同一交互窗口站的独立非活动 Win32 桌面或专用图形会话运行。可通过 `CreateDesktopW` 创建测试桌面，用子进程的 `STARTUPINFO.lpDesktop` 指定它。保持用户的输入桌面、前台窗口和显示设置由用户控制，测试结束后关闭子进程与桌面句柄。[Win32 桌面创建](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-createdesktopw) [子进程桌面选择](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/ns-processthreadsapi-startupinfow)
- fixture 创建带 `WS_EX_NOACTIVATE` 的窗口，显示和恢复使用 `SW_SHOWNOACTIVATE`，最小化使用 `SW_SHOWMINNOACTIVE`，调整尺寸使用 `SWP_NOACTIVATE | SWP_NOZORDER`。覆盖创建、最小化、恢复与关闭；窗口始终在测试桌面内，避免 `SW_RESTORE`、请求前台、置顶或切换输入桌面。[Win32 窗口显示状态](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-showwindow)
- 真实呈现验收为 D3D12、Vulkan 各完成至少一次有效 Acquire、Submit 和成功 Present（Vulkan 可返回 `Suboptimal`）。指定所需后端时设置 `RADRAY_TEST_REQUIRED_BACKENDS=d3d12,vulkan`。若隔离桌面的驱动无法建链或呈现，记录后端、原生状态码与未完成用例，留在具备 WSI 的专用会话补验。超时、跳过和故障注入各自单列。DXGI flip model 的遮挡状态使用注入覆盖。[Microsoft 的 DXGI 状态码说明](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-status)

### W2 后端与 RHI 校验用例

- **格式和 HDR。** 覆盖五档语义格式、8-bit UNORM 与 sRGB 编码差异。Vulkan 10-bit 在 `A2B10G10R10` 上能建默认 RTV，仅有反序通道时返回 `Unsupported`。DXGI HDR10 的 `1000 nit` 量化为 `1000`，最小亮度 `0.001 nit` 量化为 `10`，`MaxCLL` / `MaxFALL` 使用整 nit。以 fixture 分别提供输出的活动色彩空间与交换链的色彩空间支持结果，验证 SDR 输出也能接受驱动支持的 scRGB 链。
- **DXGI 创建与取呈。** 请求并支持撕裂时，检查建链的 `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` 和非 VSync 呈现的 `DXGI_PRESENT_ALLOW_TEARING`。缺少支持时检查生效标志已清除，非 VSync 呈现走 `DXGI_PRESENT_DO_NOT_WAIT`。从首帧 ID `0` 起获取延迟令牌。分别注入 `DXGI_ERROR_WAS_STILL_DRAWING`、`DXGI_STATUS_OCCLUDED`，验证 `RetryLater` 消费 RHI Acquire、保留令牌，下一次取帧可复用令牌，重复呈现旧 Acquire 被拒绝。
- **Vulkan 能力协商。** `FindVulkanPresentQueueFamily` 选中的队列族通过 `QueueFamilyIndex` 进入创建设备。缩放能力查询使用已选 `PresentMode` 的 `VkSurfacePresentModeEXT`（VUID `07777`）。分别覆盖 `present_wait2` 建链标志、缺少 `get_surface_capabilities2`、回退一代等待及清除 `Waitable`。
- **Vulkan 信号量复用与销毁。** 同图重获后，等待 acquire 并发信原 release 的批次成功。链仍存活且 `Waitable` 生效时，`Present(S, 0) → WaitForPresent(0)`、`Present(S, 7) → Queue::Wait()` 和 `Present(S, 7) → WaitForPresent(7)` 成功后尝试销毁 `S` 均被拒绝。用尚未发信的 present fence 检查队列等待的反例。原生链销毁完成后才允许释放 `S`。支持 maintenance1 的设备须通过原生验证，缺少扩展的设备能正常建链并执行兼容回退。
- **关闭与终态。** 对缺少 maintenance1 的链，先成功呈现 ID `7`，再以 ID `8` 返回 `OUT_OF_DATE`。关闭时只尝试等待 `7` 一次，注入超时后仍等待呈现队列；无成功 ID 或 `Waitable` 关闭时直接走队列回退。启用 maintenance1 时覆盖取得图像后仅提交 acquire 等待再关闭，以及所有入队 present fence 的退休。分别注入创建 present fence 和调用 `Present` 时的健康 OOM，核对未入队的 fence、图像及信号量归属。`DeviceLost` 另测，覆盖部分窗口已取得图像和本次 fence 状态不确定两种退出路径。
- **可等待 ID。** Vulkan 连续成功的一组非零 ID 合并为一段。成功 ID 为 `2, 4, 6` 时应形成三段，其中 `3` 可由失败呈现产生，`5` 可由调用方跳过。等待 `2/4/6` 通过，等待 `3/5` 被拒绝，覆盖一般空间 `O(r)`。D3D12 等待延迟令牌时接受任意历史 ID。
- **视图与挂起帧。** 对托管链纹理直接调用 `Device::CreateTextureView` 应在创建处给出诊断并返回空值，经所属链的 `CreateBackBufferView` 可成功创建。普通纹理和默认未受限的 RHI 链保留设备入口。仍须拦截重复 Acquire、无 Acquire 或重复 Present，以及有存活视图或 allocator 录制引用时销毁链。

### W3 调度器与 RDG 用例

- **调度结果。** 健康设备零表面且有离屏工作时返回 `Submitted`。全窗口隐藏且无离屏工作时，健康设备返回 `Skipped`，预先锁存设备丢失则返回 `DeviceLost`，均无新增建链、取帧或提交调用。连续两次跳帧后，再次 `BeginFrame().Emplace<T>()` 使用同一帧号，先前登记的对象继续存活。A 已取帧、B 取帧返回健康 `Error` 时，A 仍提交并呈现一次；B 返回 `DeviceLost` 时走终态清理。
- **托管视图的归属。** 在 Pass 中通过 `ctx.ResolveView` 取得显式视图，与 RDG 自动附件共用 Presenter 缓存。另试 `ctx.Resolve(backBuffer) → Device::CreateTextureView`，须在创建处拒绝，槽内不得留下该视图的 owner。重建时确认旧后备缓冲的视图先于链全部释放，当帧 `BeginFrame()` 数据、旧槽中仍被借用的 owner 和普通 `ImportTexture` 视图仍有效。覆盖多个图共享缓存以及放弃其中一图。
- **提交和呈现对应关系。** 在 Vulkan、D3D12 两条路径上，将已获取表面只导入同槽临时图并放弃，提交不含该表面的主图，须在提交前报告缺项，`Queue::Submit` 与 `Present` 调用数均为零。主图补齐后每个表面恰好呈现一次。含两个表面时分别核对各自纹理及同步对象，另测过期帧号和 Vulkan 提交缺少 release 发信。
- **建链重试。** 无链表面返回 `RetryLater` 时下一帧重试，其他窗口零排空。在第二个 release 信号量创建时注入失败，确认该 Presenter 本帧未获取图像，其他窗口继续工作，下次可完整建链。用 fixture 令某 HDR 色彩空间返回 `Unsupported`，连续上报相同状态保持锁存和失败原因。模拟输出能力发生变化，尺寸、可见性和配置保持原值；重复调用 `RequestCreateRetry()` 后下一可运行帧只尝试一次。再次失败重新锁存，成功则恢复呈现。
- **尺寸与缩放。** 让宿主持续请求 `1920×1080`，后端返回有效的 `1280×720`。超过 `ResizeSettleFrames` 后仍应只有一次建链、零次排空，渲染按实际尺寸执行。另测拖拽中连续改宽高，以及相同宽高下驱动连续返回 `Suboptimal`；观察合并后的重建次数，核对视图、链、release 信号量的销毁顺序。
- **等待预算。** 用受控时钟断言 `AcquireNext` 收到的超时不超过 `PresentWaitTimeoutMs` 减去已耗时间。模拟窗口 A 遮挡、窗口 B 在首轮轮询后 `1ms` 就绪，验证轮转、补轮询和离屏工作下的零预算，真实驱动测试留出调度容差。
- **提交后的结果。** D3D12 一个表面返回 `RetryLater` 时仍呈现其他表面，失败 ID 不入成功队列，该表面下帧重新取帧。全部表面均 `RetryLater` 时本帧仍为 `Submitted`。Vulkan 成功 ID 间有失败空洞时，节流只等待实际成功的 ID。`Submit` 成功后才遇 `DeviceLost` 的槽仍在途，并在 `WaitIdle()` 退休。
- **退出顺序。** 两窗口均已提交、槽围栏尚未完成时，在帧外直接析构 A。fixture 记录 A 销毁视图和链之前的槽等待、`OnSlotRetired` 与 allocator reset，验证槽内用户对象保留，B 下一帧仍能呈现。再测显式注销后关闭以及调度器先析构，已退休槽的回调只触发一次，两侧借用均已解除。
