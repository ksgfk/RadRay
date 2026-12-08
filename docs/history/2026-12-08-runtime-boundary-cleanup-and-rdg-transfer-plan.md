> - 适用: 查阅与复盘 RadRay 移除领域特化几何池、补齐 RDG 一等缓冲拷贝与多目标打包上传原语，以及将 `MeshBatch` / `MeshDrawCommand` / `Scene` 收敛为纯单元素模型的重构计划
> - 权威: 基于 `develop` 基线 `34081d8b` 经 `/grill-me` 逐项对齐定稿的设计与实施计划，作为本轮改动历史归档；当前实现契约以源码及 `docs/architecture/` 为准
> - 锚点: `modules/runtime/include/radray/runtime/rdg.h`, `modules/runtime/src/rdg.cpp`, `modules/runtime/include/radray/runtime/mesh_batch.h`, `modules/runtime/include/radray/runtime/mesh_draw_command.h`, `modules/runtime/src/mesh_draw_command.cpp`, `modules/runtime/include/radray/runtime/mesh_pass_processor.h`, `modules/runtime/src/mesh_pass_processor.cpp`, `modules/runtime/include/radray/runtime/scene.h`, `modules/runtime/src/scene.cpp`, `modules/runtime/include/radray/runtime/frame_slot.h`, `modules/runtime/src/frame_slot.cpp`

# Runtime 职责边界清理、RDG 传输原语补齐与单元素绘制收敛计划

## 状态、基线与背景

- 记录日期：`2026-12-08`
- 基线提交：`develop` 分支 `34081d8b`（`34081d8baa22b96a8b9d64f30d055ff20f1b2fa3`）
- 状态：已完成 `/grill-me` 边界对齐、源码落地及 Windows MSVC Debug 构建与测试验证。
- 背景与动机：
  - 随着下游 Minecraft 渲染模组 `Luciora` 发布首个 Release 版本，复盘上游 `RadRay::runtime` 发现多项本属于下游领域的特化策略已反向侵入通用基础设施层：
    1. **`geometry_buffer_pool` 高度特化**：`VertexBufferPool` / `IndexBufferPool` 在演进中陆续叠加了固定 `VertexInput` 绑定、单页原地 2x 扩容与 1/4 缩容、按页槽指数倍增、跨页迁移与 `AddPassReadAccess` 整池读声明，已成为面向 Minecraft 区块地形驻留定制的策略组件，而非正交的通用底层设施。
    2. **RDG 缺少一等设备拷贝与多目标打包上传原语**：下游为了执行池扩容重定位与批量网格合并上传，不得不手写 `AddCopyPass` 回调或借道 `CreateDynamicBuffer(HostOnly)` 再手动分段拷贝，绕过了 `StagingBufferPool` 统一上传管线。
    3. **`MeshBatch` / `MeshDrawCommand` / `Scene` 残留 7 面多元素与 CPU Indirect 辅助**：7 面体素可见性扩展（`ExtraElements` / `ElementMask` / `ContiguousMergeMask`）、延迟实例流（`AllowDeferredInstanceStream` / `InstanceStream`）与 CPU 侧 Indirect 打包/提交辅助（`PreparedMeshPassIndirectDraws` / `SubmitMeshPassIndirectDraws`）显著抬高了通用场景提交层的复杂度，但并未给通用引擎带来正交价值。
  - 本轮重构明确确立**上游只提供正交通用基础设施、下游按业务场景自行封装专用设施**的边界原则，允许破坏性 API 清理，不背负外部兼容包袱。

---

## 一、已确认的架构决策与取舍

| 编号 | 主题 | 已确认结论与理由 |
| --- | --- | --- |
| **B1** | **彻底移除 `geometry_buffer_pool`，保留底层原语** | 从 `RadRay::runtime` 完整删除 `VertexBufferPool` / `IndexBufferPool` 及其专属测试；保留 `RadRay::core` 的 `BestFitAllocator`（含 `Expand` / `Shrink` / `GetAllocatedExtent`）与 `RadRay::runtime` 的 `GpuBuffer` 作为通用基础设施，由下游按需自行组合多页/弹性几何池。 |
| **B2** | **在 `RDGBuilder` 补齐 `CopyBuffer` 与 `UploadBuffers`** | 新增一等设备缓冲间拷贝 `CopyBuffer(src, srcOffset, dst, dstOffset, size)` 与基于 `StagingBufferPool` 的单源多目标区间打包上传 `UploadBuffers(destinations, source)`，统一纳入 RDG 校验、区间重叠屏障追踪、上传批次合并与 Staging 内存管理，替代下游手写 `HostOnly` 动态缓冲 + `AddCopyPass` 绕行。 |
| **B3** | **`MeshBatch` / `MeshDrawCommand` / `Scene` 回归纯单元素模型** | 收敛为严格的 **`1 MeshBatch = 1 MeshDrawCommand = 1 Draw`**：移除 7 面多元素数组与掩码合并路径、移除延迟实例流绑定覆写、彻底移除 CPU 侧 `Count/Build/SubmitMeshPassIndirectDraws` 及相关类型（不在 RadRay 保留 Indirect 分块/回退辅助），保持 `MeshDrawCommand` 64 字节对齐且 `VisibleMeshDrawCommand` 精简至 24 字节。 |

---

## 二、分模块改动规格

### 1. 移除 `geometry_buffer_pool`
- 删除文件：
  - `modules/runtime/include/radray/runtime/geometry_buffer_pool.h`
  - `modules/runtime/src/geometry_buffer_pool.cpp`
  - `modules/runtime/tests/test_geometry_buffer_pool.cpp`
  - `modules/runtime/tests/test_geometry_upload_gpu.cpp`
- 清理依赖：更新 `modules/runtime/tests/CMakeLists.txt`、`modules/runtime/tests/test_rdg.cpp` 与 `benchmarks/bench_rdg_upload/bench_rdg_upload.cpp`，改为直接使用 `IntrusivePtr<GpuBuffer>`。

### 2. `RDGBuilder` 传输原语补齐（`rdg.h` / `rdg.cpp`）
- 将 `RDGBufferSlice` 归位至 `rdg.h`，新增 `RDGBufferUploadDestination{RDGBufferHandle Buffer; std::span<const gpu::BufferRange> Ranges;}`。
- **`RDGBuilder::CopyBuffer(src, srcOffset, dst, dstOffset, size)`**：
  - 校验源/目标句柄有效、`src != dst`、`CopySource` / `CopyDestination` 用途、`BufferCopyAlignment` 与范围不越界；`size == 0` 在校验通过后返回无效句柄空操作。
  - 通过内部 `AddCopyPass` 声明 `ReadBuffer(src)` / `WriteBuffer(dst)` 并在 `Record` 期二次校验运行时切片边界后发出 `CopyBufferToBuffer`。
- **`RDGBuilder::UploadBuffers(destinations, source)`**：
  - 校验各目标均为 `DeviceLocal` 且具备 `CopyDestination`、各区间对齐且不越界、总字节数不溢出且不超过 `source.GetMaxSize()`；作为单个 `RDGPassKind::Upload` 节点参与上传合并。
  - 扩展 `RDGUpload` 支持 PMR `ScatterAccesses` / `ScatterRanges` / `TotalBytes`，在 `RDGStateTracker::PrepareBarriers` 中按区间追踪写重叠，在 `CompiledRDG::Prepare` 从 `StagingBufferPool` 单次分配连续暂存块并调用一次 `source.Write`，在 `CompiledRDG::Record` 按序对各目标区间发出 `CopyBufferToBuffer`。
- 在 `test_rdg.cpp` 与 `test_rdg_upload_gpu.cpp` 补齐越界/对齐/用途校验单测与 D3D12/Vulkan 双后端 GPU 读写闭环单测。

### 3. `MeshBatch` / `MeshDrawCommand` / `Scene` 单元素瘦身
- **`mesh_batch.h`**：`MeshBatch` 将 `InlineVector<MeshBatchElement, 8> Elements` 替换为单值 `MeshBatchElement Element{}`。
- **`mesh_draw_command.h/.cpp`**：
  - 删除 `MeshDrawElement`、`MeshDrawElementInstances`、`MeshDrawCommandElements`、`ExtraElements`、`ElementInstances`、`ContiguousMergeMask`、`AllElementsSharePrimaryIndexBuffer`、`ValidElementMask`、`ExtraElementsIndex` 及 `MeshDrawCommandBindingStorage::_elements`；
  - 删除 `allowDeferredInstanceStream`、`InstanceStreamBinding` 与 `MeshPassSubmitArgs::InstanceStream`；
  - `VisibleMeshDrawCommand` 精简为 `{SortKey, CachedCommand, FirstInstance, InstanceCount}`；
  - 删除 `CountMeshPassIndirectDraws`、`BuildMeshPassIndirectDraws`、`SubmitMeshPassIndirectDraws`、`PreparedMeshPassIndirectDraws`、`MeshPassIndirectBatch`、`MeshPassIndirectDrawCounts` 及 `modules/runtime/tests/test_mdi_gpu.cpp`。
- **`mesh_pass_processor.h/.cpp`、`scene.h/.cpp`、`frame_slot.h/.cpp`**：
  - 移除 `AllowDeferredInstanceStream`、`AllowElementMerging`、`primaryElementIndex`、`VisibleMeshBatch::ElementMask`、`MaskForElement` 与 `MeshPassFrameDrawList::IndirectDraws`。
- **示例与测试同步**：
  - `examples/mesh_drawing_pipeline` 改用持久 `DeviceLocal` 实例缓冲绑定槽位 1 并通过 `graph.UploadBuffer` 更新；
  - 同步精简 `test_mesh_draw_command.cpp`、`test_mesh_pass_processor.cpp`、`test_scene.cpp`、`test_frame_slot.cpp`、`test_shader_publish.cpp` 与 `bench_rdg_upload.cpp`。

---

## 三、验证记录

- **构建（Windows x64 MSVC Debug，Ninja）**：`radrayruntime`、`test_radray_runtime`、`radray_mesh_drawing_sample`、`bench_rdg_upload`、`bench_rdg_upload_gpu` 全部零错误零警告通过。
- **测试**：
  - `test_radray_runtime.exe` 涉及改动的 8 个测试套件 **152 / 152 全部通过**（含 `RDG`、D3D12/Vulkan 双后端 `BufferUploadGpuTest` 含 `ScatterUploadBuffersAndCopyBufferUseStagingPoolAndReadBack`、`VertexInputTest`、`MeshDrawCommandTest`、`MeshPassProcessorTest`、`Scene*`、`MeshPassFrameDrawList*`、`ShaderPublish*`、`MeshDrawingPipeline*`）。
  - 配置 DXC PATH 后全量 462 项中仅 1 项未触及的窗口测试 `DxgiPresenterWindowTest.LatencyPacingToggleAndWaitForPacingStayValidationClean` 因当前后台桌面会话 DXGI 交换链无法获取图像（`frame.HasImage() == false`）而失败。
  - `test_radray_runtime_allocations` 仅在 `RADRAY_ENABLE_MIMALLOC=OFF` 下构建，本轮未单独运行；已静态核对 `test_runtime_allocations.cpp` 兼容单元素接口。
