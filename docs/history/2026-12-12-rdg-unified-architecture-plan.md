# RadRay RDG 跨平台 TBDR 单轨化、统一同步模型与模块解耦演进计划

- **日期**：2026-12-12
- **基线提交**：`05a96e8d48af996f6068bd524ea804b0f4f3b0be`（已落地子资源状态表、物理状态与内容有效性分离、`ReadPixelLocal` / `Snapshot`、DXC Schema 11 输入附件元数据、以及显式 Vulkan `RenderPass2` 旁路）
- **定位**：下一阶段 RHI（`RadRay::gpu`）与渲染图（`RadRay::runtime`）收敛重构的顶层架构蓝图

---

## 一、 背景复盘与核心矛盾诊断

在 `05a96e8d` 及前序实验中，我们已经用实测数据验证并确立了两条极其关键的架构结论：
1. **绝不在 RDG 编译/录制期隐式拼装 Subpass 并延迟创建 PSO**：Vulkan 传统 Subpass 会同时改变 SPIR-V 指令（`SubpassInput` vs `Texture2D`）、描述符类型（`INPUT_ATTACHMENT` vs `SAMPLED_IMAGE`）以及 PSO 绑定的 `(VkRenderPass, subpassIndex)`。隐式合并不仅导致首帧录制期延迟创建管线卡顿（实测 `97.8 µs -> 394.75 µs`），还会引入难以推理的静默回退悬崖。
2. **子资源级追踪必须将“物理布局状态”与“逻辑内容有效性（`Defined`）”彻底解耦**：瞬态资源池跨帧复用物理纹理时，必须保留真实的物理 `StateBefore` 以发射合法转换屏障，同时重置逻辑 `Defined = false` 以拦截未初始化读取。

然而，为了快速打通 Vulkan 原生 Subpass，`05a96e8d` 将“**初始化期显式静态契约**”直接具象化为了“**向业务层暴露裸 Vulkan `RenderPass2` 接口（`rdg_vulkan.h`）**”。站在跨平台引擎（同时面向**移动端 TBDR** 与**桌面端 IMR**）的全局架构视角，当前形态暴露出 **4 个结构性问题** 与 **3 处具体实现缺陷**：

### 1. 四大结构性架构张力
1. **业务层“双轨构图（Dual Graph Authoring）”撕裂**：
   以五步加权 OIT（`bench_rdg_pixel_local.cpp`）为例，为了让同一算法同时支持桌面 D3D12 与 Vulkan Subpass，业务代码被迫通过 `#ifdef RADRAY_ENABLE_VULKAN` 在**资源创建**（`CreateVulkanTexture` vs `CreateTexture`）、**初始化期管线构建**（手写 `RenderPassDescriptionVulkan` vs 普通 PSO）、**每帧 RDG 构图**（`AddVulkanRenderPass` vs `AddRasterPass`）、**Prepare 视图解析**（`ResolveInputAttachment` vs `ResolvePixelLocal`）四个维度维护两套平行代码。一旦引擎渲染特性增多（Deferred Shading、Decals、OIT、SSR、PostFX），这种双轨构图会让管线维护成本失控。
2. **RDG 内部双轨状态机割裂**：
   因原有 `gpu::TextureState` 表达力不足（例如无法区分“仅作 `InputAttachment` 的只读布局”与“常规 `ShaderRead` 可采样状态”），RDG 被迫引入了第二套并行状态表 `RDGVulkanTextureStateTable` 与 `NativeBoundary` 分支。双真值源不仅增加了状态交接复杂度，也阻碍未来接入新后端（如 Apple Metal TBDR）或升级 64 位同步掩码（`Synchronization2`）。
3. **模块依赖倒置（DIP）失守**：
   `runtime` 公共头文件 `rdg_vulkan.h` 直接包含 `gpu_impl/backend/vulkan_render_pass.h`；`rdg.cpp` 内部直接引入 `vulkan_impl.h`（传递拉入 Volk 与 VMA）及 `rhi_validation.h`，并通过 `UnwrapValidationObject` + `dynamic_cast<ImageVulkan* / QueueVulkan*>` 强转访问后端私有成员，破坏了 `runtime -> gpu <- gpu_impl` 的分层边界。
4. **通用子资源能力未向常规 Pass 闭环，且多切片整图访问存在展开开销**：
   底层已具备子资源级依赖与屏障生成能力，但最需要分片读写的普通 `RDGComputePassBuilder` 与 `RDGRasterPassBuilder` 仍将 `ReadTexture` / `WriteTexture` 写死为整图 `AllSub()`（无法直接声明单纹理 Hi-Z / Bloom Mip 链的“读 Mip $N$、写 Mip $N+1$”）；同时整图访问一律按 `Layers × Mips × Aspects` 逐 cell 展开插入 `RDGAccessTable`，面对大型 `Texture2DArray` / `CubeArray` 时会产生数千次冗余哈希表插入。

### 2. 三处已定位的具体实现缺陷
- **构图期隐式动态创建 `VkRenderPass`**：`RDGVulkanRenderPassBuilder` 构造函数（`rdg.cpp:2786-2804`）在检测到布局含未引用附件槽位时，会在**每帧构图期**现场调用 `RenderPassLayoutVulkan::Create` 创建原生 `VkRenderPass` 并在帧末销毁，违背了帧内零原生管线/Pass 对象创建的原则。
- **阶段切换动态状态隔离不一致**：普通 Raster 合并组在子 Pass 切换前会调用 `SetStencilReference(0)` 隔离状态，而 `NextSubpassVulkan` 切换阶段时遗漏了该重置。
- **容器与均态优化不对称**：`RDGVulkanTextureStateTable` 未复用 `TextureStateTable` 的 `InlineVector<..., 4>` 与均态单元素快照优化。

---

## 二、 硬性工程约束与设计原则

本次演进必须在以下现实约束下完成，不搞推倒重来式的理想化空谈：

1. **一等公民支持移动端 TBDR + 桌面端 IMR**：
   - 必须覆盖存量庞大的 Vulkan 1.1/1.2 移动 TBDR 设备（Mali / Adreno，无 `VK_KHR_dynamic_rendering_local_read`），完整保留原生多阶段 Subpass、片上 `INPUT_ATTACHMENT`、惰性物理内存（`TRANSIENT_ATTACHMENT` + `LAZILY_ALLOCATED`）与片上颜色/深度 MSAA Resolve 能力；同时在桌面 D3D12 / IMR 上高效运行。
2. **D3D12 零 Agility SDK 强依赖（无损回退旧版 `ResourceBarrier`）**：
   - 公共 RHI 与 RDG 状态模型升级为现代正交的 `(Stages, Access, Layout, DiscardContent)` 模型，但 D3D12 后端必须在 Windows 10 原生内置 `d3d12.dll` 上通过确定性查表 **100% 无损回退到旧版 `ID3D12GraphicsCommandList::ResourceBarrier`**，且通过 D3D12 Debug Layer + GBV 零警告验证（未来接入 Agility SDK Enhanced Barriers 时仅需在 D3D12 后端内部增加一条新分支，上层零改动）。
3. **零 DXC 工具链改动**：
   - `RadRayDXC 1.10.2611.radray.3`（Schema 11）与 `shaderlib/core/pixel_local.hlsli` 刚完成大版本升级且元数据完备，本计划**不修改任何编译器、反射协议与 HLSL 宏契约**，仅在 `runtime` 管线缓存与资产层完成双变体自动选路。
4. **坚守零卡顿与零稳态分配**：
   - 所有 PSO 与原生 RenderPass 对象 100% 在初始化/加载期确定性创建；稳态帧（Build $\to$ Compile $\to$ Prepare $\to$ Record $\to$ Commit）调用线程全局堆分配保持为 `0`。

---

## 三、 目标全局架构设计

### 1. 模块依赖倒置重塑（切断 `runtime -> gpu_impl` 穿透）

恢复严格的单向四层依赖拓扑，让 `RadRay::gpu_impl` 退回到纯粹的“设备工厂注入层”：

```text
  [ 渲染特性与业务管线 (Deferred / OIT / PostFX / Benchmarks) ]
        │  100% 单轨跨平台 RDG 声明，零 #ifdef RADRAY_ENABLE_VULKAN
        ▼
  [ RadRay::runtime (RDG / PsoCache / ShaderAsset / FrameScheduler) ]
        │  仅依赖 RadRay::gpu 与 RadRay::shader；零 Volk/VMA/D3D12 头，零 dynamic_cast
        ▼
  [ RadRay::gpu (纯抽象 RHI 契约：现代同步模型、跨平台 TiledPassLayout、正交 DeviceCapabilities) ]
        ▲
        │  实现虚接口；RHI Validation 作为标准透明 Decorator 包裹在外层
  [ RadRay::gpu_impl (D3D12 后端 / Vulkan 后端 / Validation 包装器) ]
```

**关键收敛动作**：
- **正交化硬件能力查询（`gpu::DeviceCapabilities`）**：补齐 `SupportsNativeTiledPass`、`SupportsMemorylessAttachments`、`IndependentDepthStencilTransitions`、`SupportedQueueStages`（按队列暴露合法的 `PipelineStages` 掩码，彻底替代 `dynamic_cast<QueueVulkan*>` 读取 `QueueFlags`）、深度/模板 Resolve 模式掩码与 `MaxMultiviewViewCount`。
- **下沉跨平台 TBDR 资源语义到 `gpu/types.h`**：
  - `TextureUse::PixelLocal`：声明纹理可作为同像素片上输入被读取（Vulkan 映射 `VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT`；不支持原生 TiledPass 的后端在创建纹理或 RDG 降级时自动按片元 `SRV` 处理）。
  - `ResourceHint::Memoryless`：声明附件仅需驻留片上 Tile SRAM、无需持久落盘（仅允许与 `RenderTarget | DepthStencil* | PixelLocal` 组合，禁止与 `Resource | UnorderedAccess | Copy*` 共用；Vulkan 映射 `VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT` 并优先选择 `VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT`；D3D12 忽略该 Hint 走常规瞬态池分配）。
  - 废除 `RDGBuilder::CreateVulkanTexture`，统一回归跨平台的 `RDGBuilder::CreateTexture`。

---

### 2. 单一真值源同步模型（Enhanced Barrier 抽象 + Legacy D3D12 回退）

废除 `RDGVulkanTextureStateTable` 与 `ImportVulkanTexture`，全引擎（持久纹理 `GpuTexture`、瞬态池 `RDGTransientResourcePool`、原生导入 `ImportTexture`、图内 `RDGStateTracker`）统一使用唯一一套状态模型。

#### 2.1 正交状态表达
```cpp
struct TextureSubresourceState {
    gpu::PipelineStages Stages{gpu::PipelineStage::None};
    gpu::AccessFlags Access{gpu::AccessFlag::None};
    gpu::TextureLayout Layout{gpu::TextureLayout::Undefined};
    bool Defined{false};
};

struct BarrierTextureDescriptor {
    gpu::Texture* Target{nullptr};
    gpu::SubresourceRange Range{};
    gpu::PipelineStages BeforeStages{}, AfterStages{};
    gpu::AccessFlags BeforeAccess{}, AfterAccess{};
    gpu::TextureLayout BeforeLayout{gpu::TextureLayout::Undefined};
    gpu::TextureLayout AfterLayout{gpu::TextureLayout::Undefined};
    // 当旧内容逻辑无效（!Defined）或被全量覆写时置为 true；BeforeLayout 仍保留真实物理布局！
    bool DiscardContent{false};
    gpu::ExternalOwnershipTransfer ExternalTransfer{gpu::ExternalOwnershipTransfer::None};
};
```

#### 2.2 跨平台 `TextureLayout` 完备集与双后端映射表

新增独立语义 **`TextureLayout::PixelLocalRead`**，专门表达“仅对同坐标片元开放的只读输入布局”（校验时仅要求 `TextureUse::PixelLocal`，不要求 `TextureUse::Resource`），从而彻底消除“纯 InputAttachment 终态无法用通用枚举表达”的历史痛点：

| `gpu::TextureLayout` | Vulkan 1.2 `VkImageLayout` | Legacy D3D12 `D3D12_RESOURCE_STATES` 回退映射 |
| :--- | :--- | :--- |
| `Undefined` | `VK_IMAGE_LAYOUT_UNDEFINED`（仅初态） | 创建初态记为 `COMMON`（从不作为转换目标） |
| `Common` | `VK_IMAGE_LAYOUT_GENERAL`（跨队列/通用） | `D3D12_RESOURCE_STATE_COMMON` |
| `RenderTarget` | `VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL` | `D3D12_RESOURCE_STATE_RENDER_TARGET` |
| `DepthStencilWrite` | `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`（或按平面分拆） | `D3D12_RESOURCE_STATE_DEPTH_WRITE` |
| `DepthStencilRead` | `DEPTH_STENCIL_READ_ONLY_OPTIMAL`（或按平面分拆） | `DEPTH_READ`（若 `Access` 含 `ShaderRead/PixelLocalRead` 则或上 `PIXEL_SHADER_RESOURCE`） |
| `ShaderRead` | `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL` | 仅 `AfterStages == PixelShader` 时为 `PIXEL_SHADER_RESOURCE`，否则为 `ALL_SHADER_RESOURCE` |
| `PixelLocalRead` | Color: `SHADER_READ_ONLY_OPTIMAL`<br>Depth/Stencil: `DEPTH_STENCIL_READ_ONLY_OPTIMAL` | Color: `PIXEL_SHADER_RESOURCE`<br>Depth: `DEPTH_READ \| PIXEL_SHADER_RESOURCE` |
| `UnorderedAccess` | `VK_IMAGE_LAYOUT_GENERAL` | `D3D12_RESOURCE_STATE_UNORDERED_ACCESS`（前后均为此布局且含写访问时发射 `UAV` Barrier） |
| `CopySource` / `CopyDest` | `TRANSFER_SRC_OPTIMAL` / `TRANSFER_DST_OPTIMAL` | `COPY_SOURCE` / `COPY_DEST` |
| `ResolveSource` / `ResolveDest` | `TRANSFER_SRC` / `COLOR_ATTACHMENT`（按路径） | `RESOLVE_SOURCE` / `RESOLVE_DEST` |
| `Present` | `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` | `D3D12_RESOURCE_STATE_PRESENT` |

#### 2.3 确保 Legacy D3D12 100% 无损回退的三条设计红线
1. **`BeforeLayout` 真实物理布局 + `DiscardContent` 标志分离（核心机制）**：
   - 旧版 D3D12 没有 `UNDEFINED` 状态，若将 `StateBefore` 填错会直接触发 D3D12 Debug Layer 报错。
   - 因此 RDG 始终向 `BeforeLayout` 填入物理资源上一拍的**真实布局**，同时在 `!Defined` 时令 `DiscardContent = true`：
     - **Vulkan 后端**（及未来的 D3D12 Enhanced Barriers）：看到 `DiscardContent == true` 且非跨队列 Acquire 时，直接将原生 `oldLayout` 覆写为 `VK_IMAGE_LAYOUT_UNDEFINED`（触发移动端免 Tile Load、桌面端免 DCC 解压硬件优化）；
     - **Legacy D3D12 后端**：忽略 `DiscardContent`，使用精确翻译出的真实 `StateBefore -> StateAfter` 录制 Transition（若两者翻译后相等且非 UAV 写同步，则安全省略该 Barrier）。
2. **写布局排他约束**：公共校验层禁止同一子资源在同一 Pass 内以 `UnorderedAccess` 同时混绑附件写与 UAV 写；仅允许只读访问组合（如 `DepthStencilRead` + 片元采样，以及 Buffer 的多只读 `AccessFlags` 按位组合），保证合法状态集合与旧版 `D3D12_RESOURCE_STATES` 严格同构。
3. **跨队列边界 `Common` 归一化**：凡声明 `ExternalOwnership{Acquire / Release}` 在 Graphics 与 Compute/Copy 队列间移交的资源，边界 `TextureLayout` 统一要求为 `Common`（满足旧版 D3D12 Copy/Compute 队列仅接受 `COMMON` 状态进出的硬件规范，Vulkan 侧正常发射 Queue Family Ownership Transfer）。

#### 2.4 两级惰性子资源追踪（Two-Tier Lazy Subresource Tracking）
- **Tier 0（Whole-Resource 单槽模式，默认）**：每张纹理在 RDG 编译期默认仅分配 1 个聚合状态槽（`IsSplit == false`）。整图 `ReadTexture` / `WriteTexture` 仅更新该单槽并在 `RDGAccessTable` 中登记 1 条 `Cell = kWholeTextureCell` 记录，时间与空间复杂度恒为 $O(1)$。
- **Tier 1（Split-on-Demand 按需分裂模式）**：一旦图中任意节点对该纹理声明了非全图的 `SubresourceRange`（包括单切片附件绑定、`ReadPixelLocal`、分层上传、或 Compute 逐 Mip 读写），RDG 立即在 `ScratchResource` 上为该纹理分配 `Mips × Layers × Planes` 子槽数组，将当前单槽的 `(LastWriter, Readers, Defined)` 广播至所有子槽并切换为细粒度追踪；发射屏障时仍沿用 2D 矩形合并压缩屏障数。
- **全 Builder 对称开放子资源 API**：
  - 为 `RDGComputePassBuilder` 与 `RDGRasterPassBuilder` 补齐接受 `gpu::SubresourceRange` 的 `ReadTexture`、`WriteTexture`、`ReadWriteTexture` 重载；
  - 为 `AddComputePass` 与 `AddCopyPass` 补齐与 `AddRasterPass` 一致的同步 `Setup(builder, passData&)` 重载。

---

### 3. 跨平台声明式 `TiledPass`：单轨构图与双模编译降级

将“显式静态多阶段契约”从 Vulkan 专属 API 提炼为跨平台契约：**在初始化期消除 PSO 延迟编译，在构图期消除业务双轨 `#ifdef`，在编译期按后端能力自动分流为“原生片上 Subpass”或“多 Pass 展开”。**

```text
                  ┌──────────────────────────────────────────────┐
   初始化期       │   gpu::TiledPassLayoutDesc (纯跨平台描述)     │
  (Load Time)     │  Attachments(格式/采样/Load/Store) + Stages  │
                  └──────────────────────┬───────────────────────┘
                                         │
                    ┌────────────────────┴────────────────────┐
                    ▼ (Vulkan: Native Tiled)                  ▼ (D3D12 / Fallback: Lowered)
       预编译 VkRenderPass2 + ExecutionPass       轻量元数据对象 (仅存各 Stage 格式签名)
       PsoCache 自动选 RR_NATIVE_PIXEL_LOCAL=1    PsoCache 自动选普通 SRV 变体创建常规 PSO
                    │                                         │
  ==================┼=========================================┼==================
                    │   每帧业务构图：100% 同一份 C++ 代码      │
   每帧构图期       │   graph.AddTiledPass("OIT", layout, …)  │
  (Frame RDG)       │   ctx.ResolvePixelLocal(inputSlot)      │
                    └────────────────────┬────────────────────┘
                                         │
                    ┌────────────────────┴────────────────────┐
                    ▼                                         ▼
         单个 RDG Tiled 执行组节点                 RDG 内部原位展开 (Desugar) 为 N 个普通 RasterPass
    BeginTiledPass -> NextStage -> End            自动连 RAW/WAR 边、剥离 Memoryless、插 SRV 屏障
    片上 Tile SRAM 驻留 + Memoryless 生效          支持单 Stage 死代码裁剪与跨 Pass 穿插重排
```

#### 3.1 跨平台 `gpu::TiledPassLayout`（预缓存 `ExecutionPass`）
- 调用方仅用跨平台枚举声明槽位（`Format`、`Samples`、`Load/Store`、`MayAlias`）和阶段引用（`Colors`、`Inputs`、`Resolves`、`DepthStencil`、`DepthStencilResolve`、`ViewMask`）。
- **无需手写内部 `VkImageLayout` 与 `VkSubpassDependency`**：Vulkan 后端在 `device.CreateTiledPassLayout(desc)` 时一次性自动推导最优内部布局、Preserve 列表与内外依赖，**并在创建期一次性预构建好剔除未引用附件转换的兼容 `ExecutionRenderPass`**，彻底根除每帧构图期动态创建 `VkRenderPass` 的问题。
- 新增调试/测试控制项 `TiledPassMode{Auto, ForceMultiPassLowering}`：即使在 Vulkan 后端上，也可强制走多 Pass 降级路径，用于在同一 GPU 上逐字节对拍验证原生 Subpass 与拆解路径的一致性。

#### 3.2 零 DXC 改动的 `PsoCache` 双变体自动选路
- 保持 `pixel_local.hlsli`（`RR_PIXEL_LOCAL` 宏）与 DXC Schema 11 编译产物不变。由于同一份 HLSL 编译出的 **普通 SRV 变体** 与 **`RR_NATIVE_PIXEL_LOCAL=1` 变体** 拥有完全一致的逻辑 `BindingId`：
  - `ShaderAsset`（或 `GraphicsPsoKey`）允许可选关联配对的 `PixelLocalVariant`；
  - 调用 `psoCache.AcquireGraphics(psoKey, TiledStageTarget{tiledLayout, stageIndex})` 时：
    - 若 `tiledLayout->IsNativeTiled()` 为真：`PsoCache` 自动选用 `PixelLocalVariant`（含 `InputAttachmentIndex` 布局）创建绑定 `(tiledLayout, stageIndex)` 的原生 Subpass PSO；
    - 若为假（D3D12 或强制降级模式）：`PsoCache` 自动选用常规 SRV 变体，提取 `stageIndex` 对应的颜色/深度附件格式签名，创建标准单 Pass PSO。

#### 3.3 `RDGBuilder::AddTiledPass` 的双模执行与自动降级规则
业务层只写一套构图与回调代码：
- `group.BindAttachment(slot, textureHandle, slice, clearValue)`
- `group.AddStage(name, data, setup, record, prepare)`
- `prepare` 中统一调用 `ctx.ResolvePixelLocal(inputSlot)` 获取 `gpu::TextureView*`，按**同一个 `BindingId`** 填入 `ShaderParameterSet`。

RDG 内部降级展开器（Multi-Pass Lowering，用于 D3D12 及 Fallback）严格遵循以下语义等价规则：
1. **Load / Store 生命周期还原**：对每个绑定的附件槽，在其**首次被引用**的 Stage 使用 Layout 声明的 `LoadAction`（`Clear` / `Load` / `DontCare`），后续引用 Stage 自动转为 `LoadAction::Load`；在其**末次被引用**的 Stage 使用 Layout 声明的 `StoreAction`（`Store` / `Discard`），中间 Stage 自动转为 `StoreAction::Store`（确保跨 Pass 数据存活）。
2. **瞬态用途自动适配**：对图内创建的 `ResourceHint::Memoryless` / `TextureUse::PixelLocal` 纹理，在降级模式下自动剥离 `Memoryless` Hint 并按实际跨 Stage 读取补齐 `TextureUse::Resource`（若导入的外部纹理缺少 `Resource` 用途，则在 `Compile()` 期明确报错）。
3. **输入视图无缝重映射**：每个 Stage 的 `Inputs[slot]` 自动登记为对应展开 `Raster` Pass 的单切片 `ReadPixelLocal`（颜色或只读深度切片），使 `ctx.ResolvePixelLocal(slot)` 自动返回该单层/单 Mip 的 SRV。
4. **状态隔离对齐**：原生 Tiled 路径在每次 `NextTiledStage` 后自动执行 `encoder.SetStencilReference(0)`，与降级展开后的多 Pass 行为保持 100% 一致。

---

## 四、 分阶段实施路线图（Phased Rollout）

为控制变更半径，按 **4 个可独立编译、独立验收的递进阶段** 落地：

### Phase 1：统一同步模型（`(Stages, Access, Layout, Discard)`）与两级惰性子资源追踪
- **范围**：`modules/gpu`、`modules/gpu_impl`、`modules/runtime`（`texture_state_table`、`gpu_resource`、`rdg`）。
- **动作**：
  1. 在 `gpu/types.h` 引入 `TextureLayout`（含 `PixelLocalRead`）、`AccessFlags` 与带 `DiscardContent` 的 `BarrierTextureDescriptor` / `BarrierBufferDescriptor`。
  2. 实现 Vulkan 后端直接映射与 D3D12 后端向旧版 `ID3D12GraphicsCommandList::ResourceBarrier` 的查表回退器（含 `rhi_validation` 校验规则同步更新）。
  3. 在 `RDGBuilder` 与 `RDGStateTracker` 中落地 **Tier 0 整图单槽 + Tier 1 按需子资源分裂**，移除 `RDGVulkanTextureStateTable` 与 `ImportVulkanTexture`，统一收敛至 `TextureStateTable`。
  4. 为 `RDGComputePassBuilder`、`RDGRasterPassBuilder` 补齐 `SubresourceRange` 读写重载，并为 `AddComputePass`、`AddCopyPass` 补齐同步 `Setup` 重载。

### Phase 2：模块依赖倒置清理与 `TiledPassLayout` RHI 抽象下沉
- **范围**：`modules/gpu`、`modules/gpu_impl`、`modules/runtime/CMakeLists.txt`。
- **动作**：
  1. 将 `TextureUse::PixelLocal`、`ResourceHint::Memoryless`、正交化的 `DeviceCapabilities`（含 `SupportedQueueStages`、`SupportsNativeTiledPass` 等）下沉至 `modules/gpu`。
  2. 在 `modules/gpu` 定义纯跨平台的 `gpu::TiledPassLayout` 接口与描述符；将原 `vulkan_render_pass` 迁移为其 Vulkan 后端实现，并在 `CreateTiledPassLayout` 初始化期**预构建并缓存 `ExecutionRenderPass`**（修复每帧构图动态创建 `VkRenderPass` 的问题）。
  3. 解除 `radrayruntime` 对 `RadRay::gpu_impl` 的 `PUBLIC` 依赖（改为 `PUBLIC RadRay::gpu RadRay::shader`），清零 `runtime` 源码中的所有 `gpu_impl` 头文件包含、`UnwrapValidationObject` 与 `dynamic_cast`（测试可执行文件与示例宿主在各自 `CMakeLists.txt` 中显式链接 `RadRay::gpu_impl` 以组装设备）。

### Phase 3：RDG 跨平台 `AddTiledPass` 单轨构图与双模降级闭环
- **范围**：`modules/runtime`（`pso_cache`、`shader_asset`、`rdg`）、`benchmarks/bench_rdg_pixel_local`。
- **动作**：
  1. 在 `PsoCache` 支持 `TiledStageTarget` 双变体自动选路（Native Subpass 变体 vs 普通 SRV 变体）。
  2. 在 `RDGBuilder` 实现跨平台 `AddTiledPass`，打通 Native Tiled 录制（补齐 `SetStencilReference(0)` 重置）与 Multi-Pass 自动降级展开（Lowering），删除 `rdg_vulkan.h` / `rdg_vulkan.cpp`。
  3. 重构 `bench_rdg_pixel_local` 及相关 GPU 集成测试：**彻底删除业务侧 `#ifdef RADRAY_ENABLE_VULKAN` 双轨构图分支**，以单份跨平台构图代码同时覆盖 D3D12、Vulkan Native Tiled、Vulkan Forced Lowered 三条执行路径。

### Phase 4（远期预留，按需启动）：现代后端透明提速与高层参数人体工学
- **Vulkan 1.4 `VK_KHR_dynamic_rendering_local_read` 后端路径**：在支持该特性的新驱动上，`TiledPassLayout` 可在 Vulkan 后端内部免 `VkRenderPass` 对象直接录制局部读取屏障，上层 RDG 与业务代码零改动。
- **结构化 Pass 参数绑定**：待渲染管线Pass种类丰富后，评估引入声明式 `PassParameters` 结构体，将 RDG 资源依赖登记与 `ShaderParameterSet` 写入进一步合二为一。

---

## 五、 验收门禁（Acceptance Criteria）

1. **头文件与模块物理隔离门禁**：
   - `RadRay::runtime` 的 CMake 目标不再链接 `RadRay::gpu_impl`；在完全无 Vulkan SDK、Volk、VMA、DirectX-Headers 包含路径的编译环境下，`modules/runtime` 全部 `.h` 与 `.cpp` 100% 编译通过。
2. **跨平台单轨正确性与驱动验证层门禁**：
   - `bench_rdg_pixel_local` 仅保留**唯一一套跨平台 `BuildGraph` 代码**（零后端条件编译宏）。
   - 在开启 **D3D12 Debug Layer + GBV**（使用 Win10 原生旧版 `ResourceBarrier`，不依赖 Agility SDK）以及 **Vulkan Validation Layer + Synchronization Validation**（分别覆盖开启/关闭 `separateDepthStencilLayouts`）下：
     - `Vulkan (Native Tiled)` 与 `Vulkan (ForceMultiPassLowering)` 最终像素读回**逐字节 100% 一致**；
     - `D3D12` 与 `Vulkan` 跨后端读回满足既有数值容差（常规像素 $\le 1$ LSB）；
     - 新增 Compute 单纹理逐级 Mip 生成（Hi-Z / Downsample 链）双后端测试通过；
     - 全程零 RHI 校验错误、零 VUID、零 `SYNC-HAZARD`、零 D3D12 `StateBefore` 不匹配警告。
3. **零卡顿、零分配与 CPU 热路径性能门禁**：
   - API Trace / 计数器验证：进入首帧 `CompiledRDG::Record` 及后续稳态帧后，即使 `TiledPassLayout` 含有未引用附件槽位，`vkCreateRenderPass2` 与 `vkCreateGraphicsPipelines` 调用次数严格为 **`0`**。
   - 稳态分配门禁：包含 `256` 层 `Texture2DArray` 整图读取、局部切片交替写入与 `AddTiledPass` 的帧循环在预热后，调用线程全局堆分配与释放次数严格为 **`0`**。
   - 性能基线：多切片大纹理整图读取的 `RDGBuilder::Compile()` 耗时相比 `05a96e8d` 全量 cell 展开基线显著下降；五步 OIT 稳态 CPU `Compile / Prepare / Record` 与 GPU 帧耗时不出现回退。
