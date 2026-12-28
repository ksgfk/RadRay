# RDG 同步模型单轨收拢、视图契约统一与 WSI 边界还原计划

## 1. 目标与核心决策总览

在前一轮跨平台 `TiledPass` 与子资源追踪落地后，当前工作区仍留有一层过渡期的“新旧双轨状态兼容层”以及为强行切断 `runtime -> gpu_impl` 而拆裂的 WSI 胶水接口。经人工 Review 与逐项对齐，本计划锁定以下 **6 项核心决策**，一次性完成收拢：

1. **彻底移除 `BufferState`、`TextureState` 与 `BarrierUavDescriptor`，全栈直接传 `BufferSyncState` / `TextureSyncState`**：
   - Buffer 唯一状态表达为 `BufferSyncState { PipelineStages Stages; AccessFlags Access; }`；
   - Texture 唯一状态表达为 `TextureSyncState { PipelineStages Stages; AccessFlags Access; TextureLayout Layout; }`；
   - 包括 RHI 屏障、持久资源状态表、瞬态池、上传页池、资源导入导出、以及 **所有 RDG Pass Builder（`Raster` / `Compute` / `TiledStage`）** 在内，全部直接接收 `BufferSyncState` / `TextureSyncState`（配合结构体上的 `constexpr` 静态预设工厂保证调用简洁度），删除一切旧状态枚举与往返折算函数。
2. **屏障描述符与 UAV 同步统一**：
   - `BarrierBufferDescriptor` 与 `BarrierTextureDescriptor` 直接内嵌 `Before` / `After`（`BufferSyncState` / `TextureSyncState`），删除 `BarrierBufferDescriptor::DiscardContent` 与兼容访问器 `Before()/After()`；
   - 删除 `BarrierUavDescriptor`：`UAV -> UAV` 写依赖直接发带精确阶段与范围的 `BarrierBufferDescriptor` / `BarrierTextureDescriptor`。D3D12 后端识别后照常发射 `D3D12_RESOURCE_BARRIER_TYPE_UAV`；Vulkan 后端直接发射单资源精确阶段屏障，消除此前被迫退化为 `ALL_COMMANDS -> ALL_COMMANDS` 全局内存屏障的性能损失。
3. **`CreatePixelLocalView` 合并入 `CreateTextureView`，保留 `TiledPassMode`、`PrepareRenderPass` 与 `CanRetainParameterBindings`**：
   - `TextureViewUsage` 新增 `PixelLocal`，`TextureViewDescriptor`（及 `GpuTextureViewKey`）携带 `PixelLocalLayout`，统一由 `Device::CreateTextureView` 创建，删除 `Device::CreatePixelLocalView`；
   - 保留 `TiledPassMode{Auto, ForceMultiPassLowering}` 供同 GPU 逐字节对拍与 IMR/TBDR A/B 基准测试使用；
   - 保留 `PrepareRenderPass` + `RenderPassReservation`（确保 `CompiledRDG::Record` 期零 `vkCreateRenderPass2` 且防缓存驱逐）与 `CanRetainParameterBindings`（补齐注释说明 Validation 包装器因引用追踪必须返回 `false`）。
4. **务实的模块边界：`runtime` 保持单模块并 `PRIVATE` 依赖 `gpu_impl`，100% 还原内聚版 `SurfacePresenter`**：
   - 承认 WSI（DXGI Waitable / 原地 `ResizeBuffers` vs Vulkan 跨代信号量 / `PresentWait` / Wayland 退避）无法在不漏水的前提下强行塞进通用 RHI 虚接口；
   - `radrayruntime` 采用 `PUBLIC RadRay::gpu RadRay::shader` + `PRIVATE RadRay::gpu_impl`：**公共头文件保持 100% 纯净（零 `gpu_impl`/Volk/VMA/D3D12/Win32 头文件泄漏）**，RDG 与 `PsoCache` 内部保持 100% 纯 `gpu` 抽象，而 `surface_presenter.cpp` 完整还原 `05a96e8d` 的单文件内聚实现；
   - 彻底删除 `gpu/swap_chain.h` 中生造的 `PresentationSession`、`FrameAdmission`、`PresentationResources`、`OpenPresentation`、`ReleaseBackBuffers`、`QueryDisplay` 以及 `gpu_impl/presentation.h/.cpp`；
   - 一并删除 `gpu/factory.h/.cpp`（消除 `gpu` 声明、`gpu_impl` 定义的 `GetDeviceFactory()` 反向未定义符号），`gpu_env.cpp` / `gpu_device.cpp` 在实现层 `PRIVATE` 包含 `gpu_impl/factory.h`，并**修复 `DeviceContext::Create` 忽略 `environment.IsValidationEnabled()` 的 Bug**。
5. **环形队列正式收进 `core`（`radray/ring_buffer.h`）**：
   - 移除 `gpu::detail::SmallRing`，新增纯头文件模板 `modules/core/include/radray/ring_buffer.h`（按 `inline_vector.h` 同惯例无配对 `.cpp`），改用未初始化原始内存 + `placement new` / `std::destroy_at`，修复弹出与清空时不析构元素及强依赖默认构造的隐患，补齐越界断言与 `core` 单元测试。
6. **清理 Vulkan 过渡测试后门与 RDG 内部重复代码**：
   - 测试全面改用 `TextureUse::PixelLocal` 与 `ResourceHint::Memoryless`，删除 `CreateTextureVulkan`、`QueryTextureSupportVulkan`、`CreateValidationTextureVulkan`、`TextureBarrierCommandVulkan`、`RecordValidationTextureBarrier` 及 `vulkan_helper` 中 0 调用的 `*StateTo*` 死代码；
   - 统一 `RDGBuilder` 各 `Add*Pass` 与 `RDGTiledPassBuilder::AddStage` 的回调生命周期托管（统一走 `FrameSlot::Emplace`），并为 `RDGCopyPassBuilder` 补齐 `WriteTexture(handle, SubresourceRange)`。

---

## 2. 详细架构与接口设计

### 2.1 `core` 层：`radray::RingBuffer<T>`

新增纯头文件模板 `modules/core/include/radray/ring_buffer.h`：
- **存储模型**：维护 2 的幂容量原始未初始化内存块（空容器 `0` 分配，首次扩容至 `8`，满载倍增），仅在活跃区间 `[0, _count)`（物理下标 `(_head + i) & (_capacity - 1)`）上构造对象。
- **生命周期正确性**：
  - `PushBack(const T&)` / `PushBack(T&&)` / `EmplaceBack(Args&&...)`：容量不足时分配新块并对旧活跃元素执行 `std::nothrow` 移动构造（或拷贝回退）后逐个 `std::destroy_at` 旧槽位；
  - `PopFront()` / `PopFrontN(size_t n)` / `Clear()` / `~RingBuffer()`：对被移除槽位立即调用 `std::destroy_at`，绝不滞留 `IntrusivePtr`、`unique_ptr` 等所有权引用，也不要求 `T` 可默认构造。
- **核心接口**：`Empty()`、`Size()`、`Capacity()`、`Front()`、`Back()`、`operator[]`（含 `RADRAY_ASSERT` 边界检查），以及零拷贝双段连续切片遍历 `ForEachSpan(Fn&&)`（供 Vulkan `vkWaitForFences` 等批量原生 API 直接消费连续 `std::span<const T>`）。

---

### 2.2 `gpu` 与 `gpu_impl` 层：正交同步模型与屏障收敛

#### 2.2.1 唯一状态类型与 `constexpr` 预设工厂（`modules/gpu/include/radray/gpu/types.h`）

彻底删除 `BufferState` / `BufferStates`、`TextureState` / `TextureStates` 及所有转换桥接函数，保留并扩展：

```cpp
struct BufferSyncState {
    PipelineStages Stages{PipelineStage::NONE};
    AccessFlags Access{AccessFlag::None};

    constexpr bool IsDefined() const noexcept { return bool(Stages) || bool(Access); }
    friend constexpr bool operator==(const BufferSyncState&, const BufferSyncState&) noexcept = default;

    // 常用单角色预设工厂（全部返回 BufferSyncState 自身）
    static constexpr BufferSyncState Undefined() noexcept;
    static constexpr BufferSyncState Common() noexcept;
    static constexpr BufferSyncState HostRead() noexcept;
    static constexpr BufferSyncState HostWrite() noexcept;
    static constexpr BufferSyncState CopySource() noexcept;
    static constexpr BufferSyncState CopyDest() noexcept;
    static constexpr BufferSyncState Vertex() noexcept;
    static constexpr BufferSyncState Index() noexcept;
    static constexpr BufferSyncState Indirect() noexcept;
    static constexpr BufferSyncState CBuffer(PipelineStages stages = PipelineStage::AllCommands) noexcept;
    static constexpr BufferSyncState ShaderRead(PipelineStages stages = PipelineStage::AllCommands) noexcept;
    static constexpr BufferSyncState StorageRead(PipelineStages stages = PipelineStage::AllCommands) noexcept;
    static constexpr BufferSyncState StorageWrite(PipelineStages stages = PipelineStage::AllCommands) noexcept;
    static constexpr BufferSyncState StorageReadWrite(PipelineStages stages = PipelineStage::AllCommands) noexcept;
};

struct TextureSyncState {
    PipelineStages Stages{PipelineStage::NONE};
    AccessFlags Access{AccessFlag::None};
    TextureLayout Layout{TextureLayout::Undefined};

    friend constexpr bool operator==(const TextureSyncState&, const TextureSyncState&) noexcept = default;

    static constexpr TextureSyncState Undefined() noexcept;
    static constexpr TextureSyncState Common() noexcept;
    static constexpr TextureSyncState Present() noexcept;
    static constexpr TextureSyncState CopySource() noexcept;
    static constexpr TextureSyncState CopyDest() noexcept;
    static constexpr TextureSyncState ResolveSource() noexcept;
    static constexpr TextureSyncState ResolveDest() noexcept;
    static constexpr TextureSyncState AttachmentResolveDest() noexcept;
    static constexpr TextureSyncState RenderTarget() noexcept;
    static constexpr TextureSyncState ShaderRead(PipelineStages stages = PipelineStage::AllCommands) noexcept;
    static constexpr TextureSyncState PixelLocalRead() noexcept;
    static constexpr TextureSyncState DepthStencilWrite() noexcept;
    static constexpr TextureSyncState DepthStencilRead(PipelineStages sampledStages = {}) noexcept;
    static constexpr TextureSyncState DepthReadStencilWrite(PipelineStages sampledStages = {}) noexcept;
    static constexpr TextureSyncState DepthWriteStencilRead(PipelineStages sampledStages = {}) noexcept;
    static constexpr TextureSyncState StorageRead(PipelineStages stages = PipelineStage::AllCommands) noexcept;
    static constexpr TextureSyncState StorageWrite(PipelineStages stages = PipelineStage::AllCommands) noexcept;
    static constexpr TextureSyncState StorageReadWrite(PipelineStages stages = PipelineStage::AllCommands) noexcept;
};
```

同时为 `BufferSyncState` 提供按位合并只读访问的显式辅助（或 `MergeReadOnlyBufferSync`），并补齐 `format_as(TextureLayout)` 与 `format_as(AccessFlag)`。

#### 2.2.2 屏障描述符与双后端直接映射

```cpp
struct BarrierBufferDescriptor {
    Buffer* Target{nullptr};
    // Legacy D3D12 资源转换覆盖整块缓冲；Vulkan 按字节区间发屏障。
    BufferRange Range{BufferRange::AllRange()};
    BufferSyncState Before{};
    BufferSyncState After{};
    ExternalOwnershipTransfer ExternalTransfer{ExternalOwnershipTransfer::None};
    bool AfterQueueWait{false};
};

struct BarrierTextureDescriptor {
    Texture* Target{nullptr};
    SubresourceRange Range{SubresourceRange::AllSub()};
    TextureSyncState Before{};
    TextureSyncState After{};
    // 逻辑旧内容可丢弃时置为 true；Before.Layout 始终保留真实物理布局。
    bool DiscardContent{false};
    ExternalOwnershipTransfer ExternalTransfer{ExternalOwnershipTransfer::None};
    bool AfterQueueWait{false};
};

using ResourceBarrierDescriptor = std::variant<BarrierBufferDescriptor, BarrierTextureDescriptor>;

BarrierBufferDescriptor MakeBufferBarrier(
    Buffer* target, BufferSyncState before, BufferSyncState after,
    BufferRange range = BufferRange::AllRange(),
    ExternalOwnershipTransfer transfer = ExternalOwnershipTransfer::None,
    bool afterWait = false) noexcept;

BarrierTextureDescriptor MakeTextureBarrier(
    Texture* target, TextureSyncState before, TextureSyncState after,
    SubresourceRange range = SubresourceRange::AllSub(),
    bool discardContent = false,
    ExternalOwnershipTransfer transfer = ExternalOwnershipTransfer::None,
    bool afterWait = false) noexcept;
```

**双后端与校验层直接映射规则（零往返折算）**：
1. **Vulkan 后端（`vulkan_impl.cpp`）**：
   - `BarrierBufferDescriptor` 直接生成 `VkBufferMemoryBarrier`（`Before.Stages -> After.Stages`、`Before.Access -> After.Access`），包含 `StorageWrite -> StorageRead/Write` 在内的 UAV 同步均走精确阶段与范围，不再退化为 `ALL_COMMANDS` 全局 `VkMemoryBarrier`。
   - `BarrierTextureDescriptor` 在 `DiscardContent && ExternalTransfer != Acquire` 时令 `oldLayout = VK_IMAGE_LAYOUT_UNDEFINED`，否则直接查表 `TextureLayoutToVulkan(Before.Layout, ...)`；`UnorderedAccess -> UnorderedAccess` 的 UAV 写同步同样直接走该图像的 `VkImageMemoryBarrier`（`GENERAL -> GENERAL` + 精确阶段/访问掩码）。
2. **Legacy D3D12 后端（`d3d12_impl.cpp` & `d3d12_helper.cpp`）**：
   - **Buffer 直接映射 `LegacyBufferStateD3D12(BufferSyncState, D3D12_COMMAND_LIST_TYPE)`**：
     - `UPLOAD` / `READBACK` 堆一如既往直接跳过屏障；
     - `Access` 含 `StorageRead | ShaderWrite` $\to$ `D3D12_RESOURCE_STATE_UNORDERED_ACCESS`（与只读访问互斥）；
     - `CopyWrite`或`HostRead` $\to$ `D3D12_RESOURCE_STATE_COPY_DEST`；
     - 只读位按 `CopyRead -> COPY_SOURCE`、`IndexRead -> INDEX_BUFFER`、`VertexRead | ConstantRead -> VERTEX_AND_CONSTANT_BUFFER`、`IndirectRead -> INDIRECT_ARGUMENT`、`ShaderRead -> 按 Stages 与命令列表类型选择 PIXEL_SHADER_RESOURCE / NON_PIXEL_SHADER_RESOURCE / ALL_SHADER_RESOURCE` 按位组合；无特定角色位时为 `D3D12_RESOURCE_STATE_COMMON`；
     - 当前后均映射为 `UNORDERED_ACCESS` 且 `(Before.Access | After.Access)` 含 `AccessFlag::ShaderWrite` 时，发射 `D3D12_RESOURCE_BARRIER_TYPE_UAV`；否则发射 `TYPE_TRANSITION`（前后 `D3D12_RESOURCE_STATES` 相等则省略）。
   - **Texture 直接映射 `LegacyTextureStateD3D12(TextureSyncState, TextureAspect, D3D12_COMMAND_LIST_TYPE)`**：
     - 直接按 `(Layout, Access, Stages, Aspect)` 查表（处理 `DepthReadStencilWrite` / `DepthWriteStencilRead` 按平面拆分、`DepthStencilRead` 叠加 `ShaderRead/PixelLocalRead` 时或上 `PIXEL_SHADER_RESOURCE`、`PixelLocalRead` 颜色/深度映射）；
     - 当前后 `Layout == TextureLayout::UnorderedAccess` 且 `(Before.Access | After.Access)` 含 `AccessFlag::ShaderWrite` 时，发射 `D3D12_RESOURCE_BARRIER_TYPE_UAV`；否则忽略 `DiscardContent`，按真实 `Before.Layout -> After.Layout` 逐平面/子资源发射 `TYPE_TRANSITION`。
3. **RHI 校验层（`rhi_validation.cpp`）**：
   - 直接校验 `ValidBarrierScope(Stages, Access)`、`BufferAccessMatchesUsage(Access, BufferUses)`、`TextureSyncMatchesUsage(TextureSyncState, TextureUses)`、写访问排他性、跨队列 `Acquire/Release` 边界必须为 `Common`、以及队列支持的 `PipelineStages`（通过 `DeviceCapabilities` / 队列能力校验）。
   - `DeviceCapabilities::Features.UavMemoryBarrier` 如仅服务于已移除的 `BarrierUavDescriptor`，核查无其它消费者后一并清理。

#### 2.2.3 `PixelLocal` 视图并入 `CreateTextureView`

- `enum class TextureViewUsage` 新增 `PixelLocal`；
- `TextureViewDescriptor`（以及 `runtime::GpuTextureViewKey`）新增字段：
  ```cpp
  TextureLayout PixelLocalLayout{TextureLayout::Undefined};
  ```
- **契约与校验**：
  - 当 `Usage != TextureViewUsage::PixelLocal` 时，`PixelLocalLayout` 必须为 `TextureLayout::Undefined`；
  - 当 `Usage == TextureViewUsage::PixelLocal` 时：目标纹理必须具备 `TextureUse::PixelLocal`，`Range` 必须指向单 Mip 且单一 Aspect，`PixelLocalLayout` 必须为合法片上输入布局（`PixelLocalRead`、`ShaderRead`、`DepthStencilRead`、`DepthReadStencilWrite`、`DepthWriteStencilRead`、`Common` 等）；
  - Vulkan 后端在 `DeviceVulkan::CreateTextureView` 内部分支创建带 `VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT` 视图用途限制与 `InputLayout` 记录的 `ImageViewVulkan`；不支持原生 `TiledPass` 的后端（如 D3D12）在校验或调用 `Usage == PixelLocal` 时直接拒绝返回 `nullptr`（降级路径在 RDG 中使用常规 `TextureViewUsage::Resource`）。
- 删除 `Device::CreatePixelLocalView`、`DeviceVulkan::CreatePixelLocalView`、`DeviceValidation::CreatePixelLocalView` 与 `CreatePixelLocalViewVulkan`。

---

### 2.3 `runtime` 层：全接口 `SyncState` 化、WSI 还原与 Bug 修复

#### 2.3.1 资源包装、状态表与缓冲池

- **`TextureSubresourceState`（`texture_state_table.h`）**：
  ```cpp
  struct TextureSubresourceState {
      gpu::TextureSyncState Sync{};
      bool Defined{false};
      friend constexpr bool operator==(const TextureSubresourceState&, const TextureSubresourceState&) noexcept = default;
  };
  ```
  `TextureStateTable::UniformState()` 与 `GpuTexture::GetSubmittedState()` 改为返回 `std::optional<gpu::TextureSyncState>`；`GpuTexture::CommitSubmittedState(gpu::TextureSyncState)`。
- **`GpuBuffer`（`gpu_resource.h`）**：`_submittedState`、`GetSubmittedState()`、`CommitSubmittedState(...)` 全部改为 `gpu::BufferSyncState`（可映射缓冲初态为 `BufferSyncState::HostWrite()`，设备本地缓冲初态为 `BufferSyncState::Common()`）。
- **`RDGTransientResourcePool` / `MappedBufferPages` / `DynamicBufferArena` / `StagingBufferPool` / `AllocateDynamicUniform`**：全部接收并记录 `gpu::BufferSyncState` 与 `gpu::TextureSyncState`（`MappedBufferPages` 聚合同一页多次切片读取时，直接按位合并只读 `Stages` 与 `Access`）。

#### 2.3.2 RDG 导入与全 Pass Builder 接口

- **导入描述符**：
  - `RDGBufferImportDescriptor`：`InitialState` 改为 `gpu::BufferSyncState`（默认 `Undefined()`），`FinalState` 改为 `std::optional<gpu::BufferSyncState>`；
  - `RDGTextureImportDescriptor`：`InitialState` 改为 `gpu::TextureSyncState`（默认 `Undefined()`），`FinalState` 改为 `std::optional<gpu::TextureSyncState>`；
  - `RDGBackBufferImportDescriptor` 与 `SurfaceFrame::ImportToGraph`：`InitialState` 改为 `gpu::TextureSyncState`（默认 `Undefined()`）；
  - `ImportPersistentBorrowed` / `ImportPersistentOwned` 的可选 `finalState` 参数改为 `std::optional<gpu::TextureSyncState>`。
- **Pass Builders（全接口统一直接传 `BufferSyncState` / `TextureSyncState`）**：
  - **`RDGRasterPassBuilder`**：
    - `ReadBuffer(RDGBufferHandle, gpu::BufferSyncState state)`
    - `WriteBuffer(RDGBufferHandle, gpu::BufferSyncState state = gpu::BufferSyncState::StorageWrite(gpu::PipelineStage::PixelShader))`
    - `ReadWriteBuffer(RDGBufferHandle, gpu::BufferSyncState state = gpu::BufferSyncState::StorageReadWrite(gpu::PipelineStage::PixelShader))`
    - `ReadTexture(RDGTextureHandle, [gpu::SubresourceRange,] gpu::TextureSyncState state = gpu::TextureSyncState::ShaderRead(gpu::PipelineStage::VertexShader | gpu::PipelineStage::PixelShader))`
    - `WriteTexture(RDGTextureHandle, [gpu::SubresourceRange,] gpu::TextureSyncState state = gpu::TextureSyncState::StorageWrite(gpu::PipelineStage::PixelShader))`
    - `ReadWriteTexture(RDGTextureHandle, [gpu::SubresourceRange,] gpu::TextureSyncState state = gpu::TextureSyncState::StorageReadWrite(gpu::PipelineStage::PixelShader))`
    - `SetDepthStencil(RDGTextureHandle, gpu::TextureSyncState state, LoadAction depthLoad, StoreAction depthStore, ...)`（校验 `state.Layout` 必须为四种深度/模板附件布局之一，且 `state.Stages` / `state.Access` 与只读采样或深度写入契约合法匹配）。
  - **`RDGComputePassBuilder`**：
    - `ReadBuffer` / `WriteBuffer` / `ReadWriteBuffer` 直接接收 `gpu::BufferSyncState`（默认值阶段均为 `PipelineStage::ComputeShader`）；
    - `ReadTexture` / `WriteTexture` / `ReadWriteTexture`（含整图与 `SubresourceRange` 重载）直接接收 `gpu::TextureSyncState`（默认值阶段均为 `PipelineStage::ComputeShader`）。
  - **`RDGTiledStageBuilder`**：
    - 与 `RDGRasterPassBuilder` 完全对称：`ReadBuffer`、`WriteBuffer`、`ReadWriteBuffer` 接收 `gpu::BufferSyncState`；`ReadTexture`、`WriteTexture`、`ReadWriteTexture` 接收 `gpu::SubresourceRange` 与 `gpu::TextureSyncState`（移除单独的 `ReadStorageTexture`，传 `TextureSyncState::StorageRead(...)` 给 `ReadTexture` 即可）。
  - **`RDGCopyPassBuilder`**：
    - 补齐 `WriteTexture(RDGTextureHandle, gpu::SubresourceRange)` 重载，与 `ReadTexture(RDGTextureHandle, gpu::SubresourceRange)` 对称。
- **RDG 内部收拢**：
  - `detail::RDGAccess` 删除无类型 `uint32_t State` 与 `ShaderStages Stages`，直接存储 `gpu::PipelineStages Stages`、`gpu::AccessFlags Access`、`gpu::TextureLayout Layout`；
  - `RDGViewKey` 直接简化为对 `GpuTextureViewKey` 的统一封装；
  - 抽取统一私有辅助模板托管 `AddRasterPass`、`AddComputePass`、`AddCopyPass` 与 `RDGTiledPassBuilder::AddStage` 的回调存储（统一使用 `_slot.Emplace<Callback>(...)`），消除三段重复模板代码与 `LowerTiledPass` 中的空析构器桥接。

#### 2.3.3 WSI 边界还原、工厂清理与 `DeviceContext` 校验修复

1. **CMake 可见性收敛（`modules/runtime/CMakeLists.txt`）**：
   ```cmake
   target_link_libraries(radrayruntime
       PUBLIC RadRay::gpu RadRay::shader
       PRIVATE RadRay::gpu_impl $<$<PLATFORM_ID:Windows>:dxgi;user32>)
   ```
   确保 `modules/runtime/include/radray/runtime/*.h` 零 `gpu_impl` 头文件包含，外部依赖 `RadRay::runtime` 的目标不会传递暴露任何后端私有头与第三方 SDK 头。
2. **还原内聚版 `SurfacePresenter`**：
   - 将 `modules/runtime/src/surface_presenter.cpp` 还原为 `05a96e8d` 的单文件完整实现（保留跨代信号量、Wayland 退避、DXGI Waitable 准入、原地 `ResizeBuffers` 失败回滚与 `ReleaseValidationSwapChainBackBuffers` 原位前置校验的全部既有语义）；
   - 将内部环形队列替换为 `<radray/ring_buffer.h>` 的 `RingBuffer`，`SurfaceFrame::ImportToGraph` 改为接收 `gpu::TextureSyncState`；
   - 删除 `modules/gpu_impl/include/radray/gpu_impl/presentation.h` 与 `modules/gpu_impl/src/presentation.cpp`；
   - 从 `modules/gpu/include/radray/gpu/swap_chain.h` 与 `modules/gpu/src/swap_chain.cpp` 删除 `FrameAdmission`、`PresentationResult`、`PresentationSession`、`PresentationResources`、`SwapChainExtension::{OpenPresentation, ReleaseBackBuffers, QueryDisplay}`、`detail::SmallRing` 及顶部多余的 `<algorithm>`、`<span>`、`<utility>`；
   - `rhi_validation.cpp` 中的 `SwapChainExtensionValidation` 与 `test_surface_presenter.cpp` 中的 `TestExtension` 恢复直接继承 `gpu::SwapChainExtension`。
3. **工厂接口去重与 `DeviceContext::Create` 修复**：
   - 删除 `modules/gpu/include/radray/gpu/factory.h` 与 `modules/gpu/src/factory.cpp`（并从 `modules/gpu/CMakeLists.txt` 移除 `src/factory.cpp`）；
   - `modules/runtime/include/radray/runtime/gpu_env.h` 移除 `<radray/gpu/factory.h>` 与 `DeviceFactory` 参数，恢复 `Environment::Create(gpu::GpuBackend backend, bool validation, std::string_view appName = "RadRay", bool gpuBasedValidation = false) noexcept`；
   - `modules/runtime/src/gpu_env.cpp` 与 `modules/runtime/src/gpu_device.cpp` 在 `.cpp` 内私有包含 `<radray/gpu_impl/factory.h>`；
   - **修复 `modules/runtime/src/gpu_device.cpp`**：D3D12 与 Vulkan 两处 `gpu::CreateDevice(...)` 显式传入 `gpu::GpuValidationOptions{.IsEnabled = environment.IsValidationEnabled()}`，使 RHI 校验层启停严格服从 `Environment` 配置。

---

## 3. 分步执行顺序

按以下 4 个原子步骤依次实施，每步保持可编译验证：

1. **Step 1：`core` 环形队列与 WSI / 工厂边界还原**
   - 实现 `modules/core/include/radray/ring_buffer.h` 并在 `modules/core/tests/` 增加 `RingBuffer` 单元测试；
   - 更新 `modules/runtime/CMakeLists.txt` 为 `PUBLIC RadRay::gpu RadRay::shader` + `PRIVATE RadRay::gpu_impl`；
   - 还原单文件内聚版 `surface_presenter.cpp`（接入 `RingBuffer`），删除 `gpu_impl/presentation.h/.cpp`、`gpu/swap_chain.h` 中的 `PresentationSession` 系列接口及 `gpu/factory.h/.cpp`；
   - 修复 `DeviceContext::Create` 的 `GpuValidationOptions` 透传，跑通 `core` 与 `test_surface_presenter` / `test_gpu_device` 测试。
2. **Step 2：RHI 视图合并与 Vulkan 过渡后门清理**
   - 在 `TextureViewUsage` 增加 `PixelLocal`，`TextureViewDescriptor` 与 `GpuTextureViewKey` 增加 `PixelLocalLayout`，将输入附件视图构建并入 `DeviceVulkan::CreateTextureView` 与 `rhi_validation.cpp`，删除 `Device::CreatePixelLocalView`；
   - 为 `Device::CanRetainParameterBindings` 补齐 Validation 契约注释；
   - 将测试中的 `CreateTextureVulkan` / `QueryTextureSupportVulkan` 迁移至 `TextureUse::PixelLocal` 与 `ResourceHint::Memoryless`，删除 `CreateTextureVulkan`、`QueryTextureSupportVulkan`、`CreateValidationTextureVulkan`、`TextureBarrierCommandVulkan`、`RecordValidationTextureBarrier`。
3. **Step 3：RHI 单轨同步模型（移除 `BufferState` / `TextureState` / `BarrierUavDescriptor`）**
   - 在 `gpu/types.h` 与 `types.cpp` 落地带 `constexpr` 预设工厂的 `BufferSyncState` / `TextureSyncState`、收拢后的 `BarrierBufferDescriptor` / `BarrierTextureDescriptor`、双变体 `ResourceBarrierDescriptor` 以及 `format_as(TextureLayout / AccessFlag)`，删除 `BufferState`、`TextureState`、`BarrierUavDescriptor` 及所有角色往返转换函数；
   - 更新 `vulkan_impl.cpp`、`vulkan_helper.cpp`（删除 0 调用 `*StateTo*`）、`d3d12_impl.cpp`、`d3d12_helper.cpp` 与 `rhi_validation.cpp` 为直接基于 `SyncState` 映射与校验；
   - 迁移 `modules/gpu_impl/tests/` 全部测试并通过双后端校验。
4. **Step 4：`runtime` 与 RDG 全栈 `SyncState` 化及内部去重**
   - 迁移 `TextureStateTable`、`GpuBuffer`、`GpuTexture`、`RDGTransientResourcePool`、`MappedBufferPages` / `DynamicBufferArena`、`StagingBufferPool`、`TransientParameterSetPool` 至 `BufferSyncState` / `TextureSyncState`；
   - 迁移 `RDGBuilder` 导入接口、四大 Pass Builder（含 `RDGCopyPassBuilder::WriteTexture(handle, range)`）、`detail::RDGAccess` 与 `RDGStateTracker`（UAV 写同步直接发带精确阶段的 Buffer/Texture Barrier），统一 Pass 回调 `_slot.Emplace` 托管；
   - 迁移 `modules/runtime/tests/`、`benchmarks/` 与 `examples/` 全部调用点。

---

## 4. 验收标准

1. **类型与死代码净空**：
   - 全仓库零 `BufferState`、`BufferStates`、`TextureState`、`TextureStates`、`BarrierUavDescriptor`、`CreatePixelLocalView`、`PresentationSession`、`ReleaseBackBuffers`、`DeviceFactory`、`SmallRing`、`CreateTextureVulkan`、`TextureBarrierCommandVulkan` 残留。
2. **头文件可见性隔离**：
   - `modules/runtime/include/radray/runtime/` 下全部公共头文件不包含任何 `radray/gpu_impl/*`、Volk、VMA、DirectX-Headers 或 `<windows.h>`。
3. **功能、驱动校验层与同步精度验证**：
   - `core` 新增 `RingBuffer` 单测覆盖非平凡对象析构计数（`PopFront` / `PopFrontN` / `Clear` / 扩容绕回 / 析构零泄漏）与 `ForEachSpan` 双段遍历；
   - `DeviceContext::Create` 在 Debug（`validation = false`）与 Release（`validation = true`）下均严格按 `Environment::IsValidationEnabled()` 启停 `DeviceValidation`；
   - 在开启 D3D12 Debug Layer + GBV（旧版 `ResourceBarrier` 回退）与 Vulkan Validation + Synchronization Validation 下：`gpu_impl` 全量测试、`runtime` 全量测试（含 `test_surface_presenter` 换链前置外部视图拦截恢复、`test_rdg`、单纹理 Compute Mip 链、Native Tiled vs `ForceMultiPassLowering` 逐字节一致对拍）及 `bench_rdg_pixel_local` 100% 通过，零校验错误与同步告警；
   - Vulkan 下 RDG `UAV -> UAV` 屏障不再产生 `VK_PIPELINE_STAGE_ALL_COMMANDS_BIT` 全局内存屏障。
4. **热路径零创建与零稳态分配**：
   - 进入首帧及稳态帧 `CompiledRDG::Record` 后，`vkCreateRenderPass2` 与 `vkCreateGraphicsPipelines` 调用次数保持为 `0`；
   - `test_runtime_allocations`（含 RDG 稳态构图执行与 `SurfacePresenter` 稳态帧循环）主线程全局堆分配保持为 `0`。
