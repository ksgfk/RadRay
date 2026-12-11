# RHI 后端特化剥离、Vulkan 扩展提交与 RDG 队列等待同步精化计划

- **日期**：2026-12-13
- **目标**：净化 `radray/gpu/types.h` 的跨平台核心契约，将 Vulkan 运行期专属同步与提交能力收拢至 `VulkanExtension`，消除 RDG 队列等待后的历史冗余屏障与阶段宽化，并在保持当前 `runtime` 务实边界的前提下维持上层 100% 单轨提交代码。

---

## 一、 核心架构决策对齐

经过对同步规范、双后端回退约束与模块依赖拓扑的完整复盘，锁定以下 5 项设计决策：

### 1. 保留 `DiscardContent` 于纹理屏障顶层，不塞入 `Before / After`
- `TextureSyncState`（`Before` / `After`）代表资源在某一时刻的**持久驻留状态节点**，需要在 `TextureStateTable`、`GpuTexture`、瞬态池和 Pass Builder 中存储并直接通过 `operator==` 判等。
- `DiscardContent` 代表**转换边上的一次性丢弃指令**（与 D3D12 Enhanced Barriers 的 `D3D12_TEXTURE_BARRIER_FLAG_DISCARD` 同构）：
  - `Before.Layout` 始终保留真实物理布局，确保 Win10 原生 Legacy D3D12 `ResourceBarrier` 能无状态表地 100% 精确查表推导 `StateBefore`；
  - Vulkan 后端在非跨队列 `Acquire` 时据 `DiscardContent` 将原生 `oldLayout` 覆写为 `VK_IMAGE_LAYOUT_UNDEFINED`，避免无意义的 Tile Load 与 DCC/HTILE 解压。

### 2. 保留 `AfterQueueWait` 支撑单次提交跨管线重叠，但消除冗余屏障与阶段宽化
- **为什么保留**：为了同时兼容“Legacy D3D12 依赖完整 `Before(Stages, Access, Layout)` 查表推导（不能像 NRI 那样将 `Before.Stages / Access` 清零）”与“Vulkan 单次提交内窄阶段 `FenceWaitDescriptor::DstStages` 重叠（例如后半段 `ComputeShader` 等待外部 Fence 时不阻塞同批次前半段 `AllGraphics`）”，保留 `AfterQueueWait` 是最小且无损的正交锚点。
- **两项精准优化**：
  1. **删除 RDG 同态只读强制补发屏障**：`rdg.cpp` 中在 `before == next` 时仍对 `ShaderRead / ConstantRead / PixelLocalRead` 强制发射 `AfterQueueWait` 屏障，是旧 `BufferState / TextureState`（不含 `Stages`）时代为防跨着色器阶段漏转而留下的历史产物。如今 `BufferSyncState / TextureSyncState` 已内嵌 `Stages` 参与判等：跨阶段天然触发 `before != next`；同阶段同布局只读（`before == next` 且无前序未同步写）在 D3D12 下本就是空操作，在 Vulkan 下 Semaphore Signal + Wait 已按规范保证对 `pWaitDstStageMask` 的缓存可见性，且后续任何新转换的 `Before.Stages` 天然等于 `FirstStages`（`pWaitDstStageMask`），可直接省去该屏障。
  2. **收紧 Vulkan `AfterQueueWait` 的源阶段与源访问掩码**：此前 `vulkan_impl.cpp` 采用 `sourceStages(Before.Stages) | dstStage` 并保留 `Before.Access`，导致外部以 `Common`（`AllCommands`）初态带 `WaitFence` 导入的资源在转换时仍把 `VK_PIPELINE_STAGE_ALL_COMMANDS_BIT` 带入命令缓冲中部，误卡前序无关图形阶段。对于非 `Host` 写、非跨队列所有权 `Acquire` 的纯 GPU 队列等待后首次屏障，应与 Swapchain 取图首次转换统一为 `srcStageMask = dstStage, dstStageMask = dstStage, srcAccessMask = 0`。

### 3. `gpu/types.h` 按生命周期二分剥离后端特有符号，不造空壳 `D3D12Extension`
`gpu/types.h` 中现有的后端命名符号按职责分流处理：
1. **运行期 Vulkan 二进制信号量与扩展提交 $\to$ 新增 `gpu/vulkan_extension.h`（`VulkanExtension`）**：
   - 将 `VulkanBinarySemaphore`、`VulkanBinarySemaphoreWaitDescriptor` 从 `gpu/types.h` 移入 `gpu/vulkan_extension.h`；
   - 从 `gpu::Device` 主接口移除在 D3D12 下恒返回空的 `CreateVulkanBinarySemaphore()`，从通用 `CommandQueueSubmitDescriptor` 移除 `VulkanWaitSemaphores` / `VulkanSignalSemaphores`；
   - 由 `VulkanExtension : public DeviceExtension` 统一提供 `CreateBinarySemaphore()` 与带二进制信号量的 `Submit(CommandQueue*, const CommandQueueSubmitDescriptor&, const VulkanSubmitDescriptor&)`。
2. **Device 创建前的环境与枚举启动类型 $\to$ 抽离至 `gpu/bootstrap.h`**：
   - `InstanceVulkan`、`DXGIFactory`、`DXGIDiagnosticContext`、`*DeviceDescriptor` 等在 `gpu::Device` 诞生前使用，无法挂入 `DeviceExtension`；将其从 `gpu/types.h` 拆入独立的 `gpu/bootstrap.h`，使渲染、资源与管线代码彻底告别启动期后端类型。
3. **保留项与不设 `D3D12Extension` 的原因**：
   - `BindingDescriptor` 与 `PushConstantDescriptor` 中的 `D3D12` / `Vulkan` 映射子结构体是离线跨平台 Shader 反射的纯数据 POD，保留在 `gpu/types.h` 以维持 `ShaderAsset / PsoCache` 单轨构建；
   - `GpuObjectTag` 中的既有枚举成员名（`VkInstance`、`DXGIFactory`、`VulkanBinarySemaphore`）严格保持不变，遵守不重命名已有枚举成员的硬规则；
   - 剥离启动期类型后，D3D12 在运行期没有任何超出通用 RHI 与 `SwapChainExtension` 之外的专有设备原语，因此**不创建空壳 `D3D12Extension`**。

### 4. `RDGSubmitPlan` 内聚跨后端提交，上层管线维持零分支单轨调用
- 在 `RDGSubmitPlan` 上提供 `Submit(gpu::CommandQueue&)` / `Submit()` 方法及供测试观测的 `BuildVulkan()`：
  - 无二进制信号量时直接走 `queue.Submit(Build())`；
  - 含二进制信号量时内部自动通过 `device.GetExtension<gpu::VulkanExtension>()->Submit(...)` 提交。
- `RenderGraphFramePipeline::SubmitFrame` 及业务/测试调用点只需调用 `plan.Submit(...)`，无需手写后端分支。

### 5. `SurfacePresenter` 与 `runtime` 模块边界保持现状
- `SurfacePresenter` 深度耦合 `FrameScheduler` 帧槽排空、信号量代际回收与 `RDGBuilder` 导入，强行下沉至 `gpu` 会制造反向依赖或漏水虚接口。
- 维持 `radrayruntime` 为 `PUBLIC RadRay::gpu RadRay::shader` + `PRIVATE RadRay::gpu_impl`：公共头文件 100% 零 `gpu_impl` 暴露，`surface_presenter.cpp` 保持高内聚单文件实现，内部改为通过 `VulkanExtension` 创建与消费二进制信号量。

---

## 二、 详细接口与实现变更设计

### 1. `modules/gpu`：头文件净化与扩展定义

遵循 `.h` / `.cpp` 同名配对及前置声明规则，新增两对文件并精简 `types.h`：

#### 1.1 新增 `modules/gpu/include/radray/gpu/vulkan_extension.h` 与 `src/vulkan_extension.cpp`
```cpp
#pragma once

#include <span>
#include <string_view>

#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/gpu/types.h>

namespace radray::gpu {

class VulkanBinarySemaphore : public GpuObject, public IDebugName {
public:
    ~VulkanBinarySemaphore() noexcept override = default;
    GpuObjectTags GetTag() const noexcept final;
};

struct VulkanBinarySemaphoreWaitDescriptor {
    VulkanBinarySemaphore* Target{nullptr};
    PipelineStages DstStages{PipelineStage::AllCommands};
};

struct VulkanSubmitDescriptor {
    std::span<const VulkanBinarySemaphoreWaitDescriptor> WaitSemaphores{};
    std::span<VulkanBinarySemaphore* const> SignalSemaphores{};
};

class VulkanExtension : public DeviceExtension {
public:
    static constexpr std::string_view ExtensionName() noexcept { return "radray.gpu.vulkan"; }

    virtual Nullable<unique_ptr<VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept = 0;

    virtual bool Submit(
        CommandQueue* queue,
        const CommandQueueSubmitDescriptor& desc,
        const VulkanSubmitDescriptor& vulkan = {}) noexcept = 0;

protected:
    ~VulkanExtension() noexcept override;
};

}  // namespace radray::gpu
```
- `src/vulkan_extension.cpp` 定义 `VulkanBinarySemaphore::GetTag()` 与 `VulkanExtension::~VulkanExtension() noexcept = default`。

#### 1.2 新增 `modules/gpu/include/radray/gpu/bootstrap.h` 与 `src/bootstrap.cpp`
- 从 `gpu/types.h` 完整迁出以下启动期类型至 `gpu/bootstrap.h`：
  - `DXGIDiagnosticContext`、`DXGIFactoryDescriptor`、`DXGIAdapterInfo`、`DXGIFactory`、`D3D12DeviceDescriptor`
  - `VulkanInstanceDescriptor`、`VulkanPhysicalDeviceInfo`、`VulkanCommandQueueDescriptor`、`VulkanDeviceDescriptor`、`InstanceVulkan`
  - `DeviceDescriptor`（`std::variant<D3D12DeviceDescriptor, VulkanDeviceDescriptor>`）
- `src/bootstrap.cpp` 承接原 `types.cpp` 中的 `InstanceVulkan::GetTag()` 与 `DXGIFactory::GetTag()`。
- 更新 `modules/gpu/CMakeLists.txt` 加入 `src/vulkan_extension.cpp` 与 `src/bootstrap.cpp`。

#### 1.3 `modules/gpu/include/radray/gpu/types.h` 与 `swap_chain.h` 收敛
- **`gpu/types.h`**：
  - 移除上述已迁入 `vulkan_extension.h` 与 `bootstrap.h` 的全部声明，以及 `Device::CreateVulkanBinarySemaphore()`；
  - `CommandQueueSubmitDescriptor` 精简为纯跨平台字段：
    ```cpp
    struct CommandQueueSubmitDescriptor {
        std::span<CommandBuffer* const> CmdBuffers{};
        std::span<const FenceWaitDescriptor> WaitFences{};
        std::span<const FenceSignalDescriptor> SignalFences{};
        std::optional<uint64_t> LatencyFrameId{};
    };
    ```
  - 为 `BarrierBufferDescriptor::AfterQueueWait` 与 `BarrierTextureDescriptor::AfterQueueWait` 补齐明确契约注释：
    ```cpp
    // Chains Vulkan srcStageMask to a submit-level fence/semaphore wait targeting After.Stages.
    // Must only be set on the resource's first barrier in a submission after that queue wait.
    bool AfterQueueWait{false};
    ```
- **`gpu/swap_chain.h`**：
  - 顶部前置声明 `class VulkanBinarySemaphore;`，无需引入 `vulkan_extension.h` 即可满足 `SwapChainAcquireDescriptor::VulkanAcquireSemaphore` 与 `VulkanPresentOptions::WaitSemaphore` 的指针借用声明。

---

### 2. `modules/gpu_impl`：后端实现、同步收紧与 RHI 校验层

#### 2.1 Vulkan 后端（`vulkan_impl.h/.cpp`）
1. **`VulkanExtension` 实现**：
   - 在 `DeviceVulkan` 内部实现并缓存 `VulkanExtensionVulkan final : public VulkanExtension`；
   - `DeviceVulkan::QueryExtension` 匹配 `VulkanExtension::ExtensionName()` 时返回该实例；
   - `CreateBinarySemaphore()` 承接原 `DeviceVulkan::CreateVulkanBinarySemaphore()` 逻辑（移除 `DeviceVulkan` 上的旧虚函数）；
   - 将 `QueueVulkan::Submit` 抽为内部 `QueueVulkan::SubmitImpl(const CommandQueueSubmitDescriptor& desc, const VulkanSubmitDescriptor& vulkan) noexcept`：
     - `QueueVulkan::Submit(desc)` 直接转发 `SubmitImpl(desc, {})`；
     - `VulkanExtensionVulkan::Submit(queue, desc, vulkan)` 校验 `queue` 非空且属于当前 `DeviceVulkan` 后，调用 `CastVkObject(queue)->SubmitImpl(desc, vulkan)`。
2. **`CommandBufferVulkan::ResourceBarrier` 的 `AfterQueueWait` 精确化**：
   - 在跨队列所有权转移分支（`ExternalTransfer != ExternalOwnershipTransfer::None`）中，当 `acquire == true` 时同步将 `local.AfterQueueWait = false`，确保 Queue Family Acquire 屏障（`ALL_COMMANDS`, `MEMORY_READ | MEMORY_WRITE`）之后的伴随 Layout Transition 严格等待该 Acquire 屏障完成，不丢失 `srcAccessMask`；
   - 在常规屏障分支中：
     - **Buffer**：若 `bb->AfterQueueWait && !bb->Before.Stages.HasFlag(PipelineStage::Host)`，令 `bufBarrier.srcAccessMask = 0` 并 `selectStages(dstStage, dstStage)`；若 `Before.Stages` 含 `Host`（即提交前发生了 CPU 映射写入与 `FlushMappedRange`），保留 `AccessToVulkan(bb->Before.Access)` 与 `sourceStages(bb->Before.Stages) | dstStage` 以维持 Host-to-Device 可见性；
     - **Texture**：令 `const bool chainWait = (tb->AfterQueueWait && !tb->Before.Stages.HasFlag(PipelineStage::Host)) || (tex->IsSwapchainImage && (tb->Before.Layout == TextureLayout::Undefined || tb->Before.Layout == TextureLayout::Present));`，当 `chainWait` 为真时统一设置 `imgBarrier.srcAccessMask = 0` 与 `selectStages(dstStage, dstStage)`，彻底消除 `Common` 初态导入时拼入 `ALL_COMMANDS_BIT` 造成的跨管线误阻塞。

#### 2.2 D3D12 后端（`d3d12_impl.h/.cpp`）
- 删除 `DeviceD3D12::CreateVulkanBinarySemaphore()`；
- 删除 `QueueD3D12::Submit` 中对 `VulkanWaitSemaphores / VulkanSignalSemaphores` 非空的判断（类型层面已物理隔离）；
- 按需在 `factory.h`、`d3d12_impl.h`、`d3d12_diagnostics.h`、`vulkan_impl.h` 中包含 `<radray/gpu/bootstrap.h>`。

#### 2.3 RHI 校验层（`rhi_validation.cpp`）
- 移除 `DeviceValidation::CreateVulkanBinarySemaphore()`；
- 将 `QueueValidation::Submit` 的通用校验与提交逻辑提炼为 `QueueValidation::SubmitValidated(const CommandQueueSubmitDescriptor& desc, const VulkanSubmitDescriptor& vulkan) noexcept`：
  - `QueueValidation::Submit(desc)` 调用 `SubmitValidated(desc, {})`；
  - 新增 `VulkanExtensionValidation final : public VulkanExtension`：
    - `CreateBinarySemaphore()` 校验设备就绪后包装返回 `VulkanBinarySemaphoreValidation`；
    - `Submit(queue, desc, vulkan)` 通过 `WrapperOf<QueueValidation>(*_context, queue, "Submit")` 验证队列归属后，调用 `queueWrapper->SubmitValidated(desc, vulkan)`（在内部解包二进制信号量、校验 `DstStages` 合法性并转交底层 `VulkanExtension::Submit`），保证锁序、Fence 单调性检查与 CommandBuffer 状态流转 100% 复用同一套代码。
- 在 `DeviceValidation::QueryExtension` 注册 `VulkanExtension::ExtensionName()` 的包装转发。

---

### 3. `modules/runtime`、测试与 Benchmark 适配

#### 3.1 RDG 状态追踪精简（`modules/runtime/src/rdg.cpp`）
- **`RDGStateTracker::TransitionTexture`**：
  - 将发射条件从：
    `before.Sync != next.Sync || priorWrite || (storage && write) || flags.Acquire || (flags.Wait && (next.Sync.Access & (gpu::AccessFlag::ShaderRead | gpu::AccessFlag::PixelLocalRead)))`
    精简为：
    `before.Sync != next.Sync || priorWrite || (storage && write) || flags.Acquire`；
  - 构造 `BarrierTextureDescriptor` 时，令 `.AfterQueueWait = !flags.Acquire && flags.Wait`（跨队列所有权 Acquire 已在 `PrepareSubmitSync` 中强制按 `AllCommands` 等待，无需叠加 `AfterQueueWait`）。
- **`RDGStateTracker::TransitionBuffer`**：
  - 将发射条件从：
    `acquire || before != next || current.PendingWrite || (write && next.Access.HasFlag(gpu::AccessFlag::ShaderWrite)) || (afterWait && (next.Access & (gpu::AccessFlag::ShaderRead | gpu::AccessFlag::ConstantRead)))`
    精简为：
    `acquire || before != next || current.PendingWrite || (write && next.Access.HasFlag(gpu::AccessFlag::ShaderWrite))`；
  - 传入 `MakeBufferBarrier` 的 `afterWait` 同样限定为 `!acquire && afterWait`。

#### 3.2 `RDGSubmitPlan` 单轨提交封装（`modules/runtime/include/radray/runtime/rdg.h` & `src/rdg.cpp`）
- `rdg.h` 引入 `<radray/gpu/vulkan_extension.h>`；
- `RDGSubmitPlan` 保持对 `FrameSlot& _slot` 的引用，扩展公开接口：
  ```cpp
  gpu::CommandQueueSubmitDescriptor Build() const noexcept;
  gpu::VulkanSubmitDescriptor BuildVulkan() const noexcept;
  bool HasVulkanSemaphores() const noexcept;
  bool Submit(gpu::CommandQueue& queue) const noexcept;
  bool Submit() const noexcept;
  ```
- `RDGSubmitPlan::Submit(gpu::CommandQueue& queue)` 实现：
  - 若 `!HasVulkanSemaphores()`，直接返回 `queue.Submit(Build())`；
  - 否则通过 `_slot.GetDevice().GetExtension<gpu::VulkanExtension>()` 获取扩展并调用 `ext->Submit(&queue, Build(), BuildVulkan())`（扩展不存在时返回 `false`）；
  - `Submit()` 默认转发 `Submit(_slot.GetQueue())`。
- `RenderGraphFramePipeline::SubmitFrame`（`modules/runtime/src/render_graph_pipeline.cpp`）更新为 `return plan.Submit(slot.GetQueue());`。

#### 3.3 `SurfacePresenter` 与 `Environment` 适配
- `modules/runtime/include/radray/runtime/gpu_env.h` 包含 `<radray/gpu/bootstrap.h>`；
- `modules/runtime/src/surface_presenter.cpp`：
  - `VulkanChainState::CreateReleaseSemaphores` 与 `SurfacePresenter::State::AllocateSemaphores` 改为通过 `device.GetExtension<gpu::VulkanExtension>()->CreateBinarySemaphore()` 创建信号量；
  - `SurfacePresenter::State::Cancel` 改为通过 `VulkanExtension::Submit` 提交消费孤立 Acquire / Release 信号量的空批次。

#### 3.4 测试桩与测试集同步更新
- **清理无关 Fake 的冗余虚函数**：从 `test_fakes.h`（`FakeDevice`）与 `bench_transient_parameter_pool.cpp` 中删除被迫实现的 `CreateVulkanBinarySemaphore()`；
- **Vulkan 专项测试与Presenter Fake 接入 `VulkanExtension`**：
  - `test_rdg.cpp`：为测试 BackBuffer 导入的 Fake 设备挂接轻量 `FakeVulkanExtension`（记录扩展 `Submit`），将原 `submit.VulkanWaitSemaphores / VulkanSignalSemaphores` 断言迁至 `plan.BuildVulkan()`，同时新增用例验证“带 `WaitFence` 且 `InitialState == 首次只读 SyncState` 时不产生冗余 Barrier”；
  - `test_surface_presenter.cpp`、`test_runtime_allocations.cpp`、`bench_surface_presenter.cpp`：`SurfaceDevice` 实现 `gpu::VulkanExtension` 并由 `QueryExtension` 返回；
  - `test_swapchain.cpp`、`test_vulkan_swapchain.cpp`、`bench_rdg_pixel_local.cpp`、`gpu_test_fixture.h`：按职责切换至 `VulkanExtension`、`plan.Submit()` 与 `<radray/gpu/bootstrap.h>`。

---

## 三、 分步实施顺序与验证门禁

按以下 3 个可独立编译验证的阶段推进：

1. **阶段 1：RHI 头文件拆分、`VulkanExtension` 落地与双后端/校验层适配**
   - 新增 `gpu/bootstrap.h/.cpp` 与 `gpu/vulkan_extension.h/.cpp`，完成 `gpu/types.h` 与 `gpu/swap_chain.h` 净化；
   - 完成 `DeviceVulkan`、`QueueVulkan`、`CommandBufferVulkan::ResourceBarrier`（`AfterQueueWait` 收紧）、`DeviceD3D12`、`rhi_validation.cpp` 及 `gpu_impl` 测试的迁移；
   - 编译并跑通 `gpu` 与 `gpu_impl` 全量测试（开启 D3D12 Debug Layer + GBV 与 Vulkan Validation + Sync Validation）。
2. **阶段 2：RDG 队列等待屏障优化与 `RDGSubmitPlan::Submit` / `SurfacePresenter` 迁移**
   - 移除 `rdg.cpp` 同态只读冗余 `AfterQueueWait` 屏障，修正 `Acquire` 组合标记；
   - 落地 `RDGSubmitPlan::{BuildVulkan, Submit}`，迁移 `RenderGraphFramePipeline`、`surface_presenter.cpp`、`gpu_env.h`；
   - 迁移 `runtime` 测试与 `benchmarks`，补充 RDG 同态只读零冗余屏障单测。
3. **阶段 3：全量门禁回归**
   - **头文件纯净度检查**：`modules/gpu/include/radray/gpu/types.h` 中零 `DXGI*`、`InstanceVulkan`、`*DeviceDescriptor`、`VulkanBinarySemaphore` 残留；`modules/runtime/include/radray/runtime/*.h` 保持零 `gpu_impl` 头文件包含；
   - **双后端驱动级同步验证**：`gpu_impl`、`runtime` 全量测试（含 `RdgQueueSyncTest`、`SurfacePresenterTest`、`test_runtime_allocations` 稳态零堆分配测试）及 `bench_rdg_pixel_local`、`bench_surface_presenter` 在双后端校验层开启下 100% 通过，零 VUID、零 `SYNC-HAZARD`、零 D3D12 状态不匹配报错。
