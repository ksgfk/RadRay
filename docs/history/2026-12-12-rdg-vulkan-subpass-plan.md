# RDG 的 Vulkan 原生 subpass

2026-12-12。目标是在同一个 Vulkan render pass 内完成附件写入和后续片元读取，并测出这个选择在实际设备上的成本。

## 作者声明什么

Raster pass 作者通过 `HintSubpassMerge` 指定同一张图中的候选 pass，通过带输入槽的 `ReadPixelLocal` 声明读取的纹理切片。提示仅允许图编译器尝试合并。已有依赖决定执行顺序。读取相邻像素仍用普通纹理，快照仍产生副本。

## 图编译器如何选择

裁剪和排序后，从相邻候选组中选取可合法执行的最长前缀。检查实际生产者与消费者的资源版本、切片、用途、采样数、render area、设备限制和同步。保留中间未引用但以后仍使用的附件。遇到复制、反馈读写或无法表达为 subpass dependency 的屏障就拆组。同一消费者的局部输入统一选择原生或普通读取。

## 从 shader 到命令流

由同一份 HLSL 生成普通纹理和 Vulkan input attachment 两种片元变体。输入槽独立于描述符 binding 和 subpass 下标。准备参数集时按选择写入匹配的描述符。逻辑 PSO 保留变体与创建信息。按兼容 render pass、下标和读取模式缓存原生管线。

Vulkan 专用录制路径复用后端设备、命令表和资源生命周期管理。每组发出一次 Begin，subpass 边界发出 Next，组末发出 End。组内的布局转换与依赖由 render pass 描述，RDG 负责组外屏障和最终状态。其他后端和未合并组沿用普通纹理路径。

## 如何验收

1. 查看 Vulkan 命令流，确认两个或三个阶段的 attachment 引用、PSO 下标和 Next 次数。
2. 用读回比较有无合并时的颜色、深度、非零数组层和 MSAA 样本。覆盖部分合并、快照、缺少用途和不可移动屏障，开启 Vulkan 校验。
3. 在相同设备、构建、分辨率和 draw 负载下比较有无提示两组。先确认输出一致及开关改变了原生命令，再使用 GPU timestamp 和 CPU 录制计时。分别报告首次管线创建和稳态分布，保留运行参数、样本数及原始结果。性能结论限于实测配置。

## 已实现的调用方式

生产者照常调用 `WriteColor`。消费者通过 `ReadPixelLocal(inputSlot, texture, slice)` 声明片元输入，并用 `DeclarePixelLocalPipeline` 列出回调可能绑定的逻辑 PSO。图作者把这些 pass 的 handle 一起交给 `HintSubpassMerge`。编译器按调度结果检查中间屏障、输出切片、采样数、槽号以及 shader 输入的数值类型。参数准备回调用 `UsesInputAttachments()` 选择对应的参数布局。绘制回调始终绑定原来的逻辑 PSO。

HLSL 使用 `RR_PIXEL_LOCAL` 系列声明。以同一份源代码编译 Vulkan 片元变体时增加 `RR_NATIVE_PIXEL_LOCAL=1`。后端只在首次遇到兼容性键和 subpass 下标组合时创建该原生管线，后续绘制复用它。通过运行时资产接入时，可以把另行编译的原生 shader 资产和变体索引传给 `GraphicsPsoKey.InputAttachmentShader` 和 `InputAttachmentVariant`。调用方提供的 Vulkan pipeline cache 同样用于延迟创建的管线。

当前合并范围是 RDG 创建的二维颜色纹理，包括二维数组的单层、选定 mip 和 MSAA。同一组内每个颜色纹理只作为输出写一次。首个 pass 可以绑定深度附件。作为局部输入读取深度、导入颜色附件、显式 render area、快照复制以及无法移到组首的其他访问都会限制合并。缺少兼容变体或未声明管线的消费者使用普通纹理路径。

## RTX 4080 实测

在 Windows、ClangCL Release、NVIDIA 621.47 上执行 `bench_rdg_pixel_local` 的 OIT 负载，使用独立的 bounds 和 scene 纹理。API dump 在 1080p、4 层下记录 40 帧。关闭提示时每帧 7 次 Begin、0 次 Next、7 次 End。开启后每帧 4 次 Begin、3 次 Next、4 次 End，其中 RecordBounds、TightenBounds、Transmittance、Accumulate 组成含 4 个原生 subpass 的 render pass。两组都录到 280 次 draw。开启组一共调用 10 次 `vkCreateGraphicsPipelines`，其中新增的 4 条管线分别使用 subpass 下标 0、1、2、3，后续帧复用。

计时单独运行，关闭 API dump、驱动校验和 RHI 校验。每次初始化设备和逻辑管线，预热 8 帧再测 32 帧。共跑 4 轮，交替开关顺序。每项稳态数据包含 128 帧。GPU 时间取整张图的队列时间戳差值。CPU 时间只覆盖 `CompiledRDG::Record`，不包含图编译、准备参数、提交和等待。首帧时间包含延迟 PSO 创建等所有录制工作，未清理驱动缓存。

下表时间单位均为微秒，每格依次列出关闭提示和开启提示的结果。

| 负载 | GPU 中位数 | GPU P95 | CPU 录制中位数 | 首帧 CPU 录制中位数 |
| --- | ---: | ---: | ---: | ---: |
| 1080p，4 层 | 420.77 / 423.23 | 477.41 / 425.79 | 20.10 / 26.65 | 97.80 / 394.75 |
| 1080p，16 层 | 1696.14 / 1698.59 | 2198.30 / 1976.86 | 29.85 / 32.80 | 59.60 / 257.80 |
| 1440p，4 层 | 742.13 / 745.20 | 743.46 / 746.43 | 22.80 / 25.20 | 67.65 / 276.60 |
| 1440p，16 层 | 3006.29 / 3009.12 | 3476.64 / 3518.59 | 33.40 / 36.95 | 59.85 / 259.35 |

四种负载的 GPU 中位数均相差不到 0.6%，本机未观察到稳态 GPU 加速。CPU 录制中位数增加 2.4 至 6.55 微秒。首帧录制差异更大。这组数据只覆盖一块桌面独显。[逐帧时间戳与录制时间](2026-12-12-rdg-vulkan-subpass-frames.csv)

复测时以 `--benchmark_filter=PixelLocal/Vulkan/(1080p|1440p)/(4L|16L)/[04]/` 选择上述配置，模式 0 关闭提示，模式 4 开启提示。通过 `--oit_csv=<文件名>` 保存时间戳。使用 `--oit_verify` 单独验证渲染结果。

最终构建另跑了一次 1080p、4 层的 32 帧冒烟测试，GPU 平均值为关闭 477 微秒、开启 481 微秒。该次采样独立于上表四轮稳态统计。

## 正确性验收

Debug 构建中，376 项相关 CTest 用例全部通过。原生读取覆盖二维数组的第二层、逐样本读取 4× MSAA，以及由前一阶段写入的颜色附件。未声明原生管线的消费者在同一组测试中走回退路径。Release 下的 OIT 读回覆盖 24 种层数、快照和绘制顺序组合，Vulkan 两条路径的最终颜色逐字节一致。D3D12 和 Vulkan 均通过参考结果检查，开启 Vulkan 驱动校验时未报告 VUID 或同步冲突。

## 本地 DXC SDK

DXC 改动基于 1.10.2611 的 RadRay 分支。1.10.2611.radray.3 使用 schema 11 记录 input attachment 的槽号、数值类型及 MSAA 标记，源代码编译和 SPIR-V 导入都提供这些字段。Windows x64 SDK 已在本地构建，包的 SHA-256 为 `8299b4909ab9a55b73d07d7704e25ba66bced23a624a7532cffaea3bed6719ca`。本机 CMake 通过 `RadRayDXC_DIR` 和 `RADRAY_DXC_ROOT` 选择解包后的 SDK。公开下载清单仍指向已发布的 .2。
