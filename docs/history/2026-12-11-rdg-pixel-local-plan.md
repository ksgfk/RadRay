# RadRay 像素局部读取与五步 OIT 基线实施计划

2026-12-11 定稿，实施前的 `develop` 基线为 `3347ad18`。实际运行配置、验收范围与计时数据见[验收记录](2026-12-11-rdg-pixel-local.md)和[原始 CSV](2026-12-11-rdg-pixel-local.csv)。

首版交付 `ReadPixelLocal`、颜色附件 Snapshot、跨图子资源状态交接，以及 RTX 3060 上的 D3D12 / Vulkan 基线。`modules/gpu` 沿用单 Pass 模型，PSO 缓存沿用现有完整键。本轮性能交付为实测数据与可复现负载，Vulkan 局部合并另行立项。

## 1. 深度共绑与 Shader 契约

- RHI 按纹理、mip、layer、aspect 判断附件与 SRV/UAV 的实际重叠。允许只读深度测试与片元深度 SRV 共绑，拒绝对同一 aspect 的写入冲突。D3D12 分别跟踪 depth plane 0 与 stencil plane 1，覆盖“深度只读并采样、模板仍可写”的组合，DSV 标志与各平面权限一致。
- Vulkan 开启 `separateDepthStencilLayouts` 时分别转换两个 aspect；关闭时对同一 mip/layer 的深度模板联合发出布局转换。两条路径都使用仅含 depth aspect 的采样视图，并校验屏障、附件引用与采样描述符的布局相容。
- `shaderlib/core` 提供 2D、2DArray 及各自 MSAA 形式的无采样器 `.Load`。坐标来自 `SV_Position.xy`，单层数组视图内读相对层 0，MSAA 显式传 sample index。调用处沿用数字字面的 `VK_BINDING`。双目标验证独立纹理绑定，并在 RadRay 的 SPIR-V 编译产物与导入入口对 `SubpassData` 返回明确诊断。

## 2. RDG 子资源状态与跨图交接

- `GpuTexture` 和瞬态池的每个物理纹理条目使用 **uniform 标志 + `InlineVector<SubresourceState, 4>` 定长扁平表**。在创建物理资源时按实际 mip 数、数组层数和格式平面数一次建表。整图同态走快速路径，分片按整数索引访问；发射屏障时才合并相邻且前后状态、阶段及所有权相同的范围。图内临时表使用帧槽 PMR，提交时原位更新持久表。
- **物理状态与内容有效性分别跟踪。** 物理表记录下一次屏障需要的 `TextureStates` 和着色器阶段。每个新建 RDG 瞬态句柄的所有切片都从逻辑未初始化开始，即使物理纹理命中上一帧的池条目。`StoreAction::Discard` 使对应内容失效；后续 `Load`、局部读取或快照复制都要校验旧内容有效。
- 依赖分析、裁剪、Pass 合并、首次等待阶段和屏障生成统一使用子资源范围。同纹理的不同切片可独立读写；颜色写入到局部读取收窄至片元阶段，深度共绑保留深度测试阶段。在满足依赖及显式顺序约束的就绪 Pass 中，优先安排相邻的生产者和局部读取者。
- 新增按范围导入、查询和发布状态的路径，覆盖原生导入、持久纹理和瞬态池。保留现有整图导入与显式统一终态的行为。分片路径只在成功提交后发布各切片终态，录制或提交失败时沿用上一次已发布状态。

## 3. PixelLocal 与 Snapshot 接口

- 仅 Raster builder 提供 `ReadPixelLocal(texture, slice)` 和 `ReadPixelLocalSnapshot(texture, slice)`，均返回轻量的 `RDGPixelLocalToken`。声明固定一个 mip、一个 layer，默认均为 0，并校验有效宽高及采样数与光栅附件匹配。Prepare 和 Raster 回调统一调用 `ResolvePixelLocal(token)`；无效、跨 Pass 或跨图的 token 解析失败。
- 给 `AddRasterPass` 增加同步 setup 重载。setup 接收 builder 和**已保存在帧槽中的 PassData**，可直接将返回的 token 写入 PassData。这样切片只声明一次，回调也无需借用构图函数的栈变量。[回调数据保存位置](../../modules/runtime/include/radray/runtime/rdg.h)
- **Snapshot 保存 Pass 开始前的旧值，颜色附件自行决定如何初始化。** `WriteColor(slot, snapshotToken, load = Load, store = Store, clear = {})` 复用 token 中的原纹理和切片；现有显式 `WriteColor` 重载也可匹配同一切片。支持 `Load` 和 `Clear`，对 Snapshot 目标的 `DontCare` 报构图错误。复制节点排在附件清除之前，即使选择 `Clear`，源切片也必须已初始化。图内源纹理补齐 `CopySource`，导入纹理缺少该用途时在 `Compile()` 报错。
- **SRV 维度由原纹理的声明决定。** 数组源始终得到单层数组 SRV，普通 2D 源得到非数组 SRV，采样数保持一致。快照把所选源 mip/layer 复制到目标 mip 0、layer 0；即使快照只有一层，数组源仍绑定 `Texture2DArray` 或 `Texture2DMSArray`。
- 4× MSAA 使用等采样数、零偏移的整子资源复制。已核实 D3D12 实现在完整源切片时传入 `pSrcBox = nullptr`；此项以非零数组层的逐样本读回锁定现有行为。[RadRay 拷贝实现](../../modules/gpu_impl/src/d3d12/d3d12_impl.cpp) · [Microsoft API 约束](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-copytextureregion)

## 4. 五步负载与数值验收

| 步骤 | 负载及验收重点 |
|---|---|
| `RecordBounds` | 对固定透明层做只读主深度测试，归约每像素的前后深度极值。 |
| `TightenBounds` | 比较 Ping-Pong 与 **Snapshot + Clear**。两者从同一旧范围读取，输出都清到相同的 MIN/MAX 单位元。固定输入中包含确实能够收紧的像素，直接检查中间范围。 |
| `Transmittance` | 按收紧后的范围累计透射率，覆盖零层、单层及多层重叠像素。 |
| `Accumulate` | 读取范围和透射率，做加权颜色累积。固定几何、颜色、权重公式与绘制顺序种子，供 CPU 参考复现。 |
| `Composite` | 比较独立输出与 **Snapshot + Load** 的 `SceneColor` 写回。每个覆盖样本只合成一次，关闭硬件混合。局部覆盖用例从同一非均匀背景开始，未覆盖像素要求逐字节保持原值。 |

正确性统一在最终 `RGBA8` 上按通道比较。双后端差值 ≤1；Ping-Pong 与 Snapshot、绘制顺序置换及 CPU 参考的常规样本也要求 ≤1。仅对**预先标记的近零分母夹取用例**，CPU 参考和顺序置换比较放宽至 ≤2。零贡献像素按背景值精确验收。两处 Snapshot 可独立切换，以便把收紧阶段和合成阶段的复制成本分别计时。

## 5. 合入门禁与基准归档

- **后端与着色器。** 在支持的 `D32_FLOAT`、`D24_UNORM_S8_UINT`、`D32_FLOAT_S8_UINT` 上跑 1×/4× 实际绘制读回。覆盖混合深度模板权限、非零数组层、普通与快照 SRV，以及不同 sample 具有不同值的 MSAA 输入。合法用例在 D3D12 Debug Layer + GBV、Vulkan 验证层 + 同步校验下零警告、零错误；能力跳过项单列。
- **RDG 与分配。** 覆盖同图异层、重叠冲突、尺寸及采样数错误、Discard 后读取、快照复制顺序及裁剪、跨图分片接续和失败提交。专设两帧池复用用例，同时验证第二帧屏障使用真实 `StateBefore`、首次逻辑读取被拒绝。零分配测试覆盖超过四个子资源的纹理，在预热后交替修改不同切片，检查 Build、Compile、Prepare、Record 与发布状态的完整循环。相同完整 PSO 键只创建一次管线。
- **实测与归档。** 按 RHI、Shader、RDG 分片状态、Snapshot、基准的顺序实施，每阶段构建完成后运行对应 GTest suite。RTX 3060 基准覆盖 1080p / 1440p、4 / 16 层，性能采样与验证层运行分开。归档 CPU 录制时间、整帧及各 Pass GPU timestamp、独立快照复制时间、原始 CSV、驱动版本和复现参数，并更新 `docs/history/README.md`。
