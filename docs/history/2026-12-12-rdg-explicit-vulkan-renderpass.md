# RDG 显式 Vulkan RenderPass 与 Subpass

从 `04f2b786` 开始引入显式的 RDG 图形 Subpass 组，随后以 `d1cc2c86` 为基线分离 Vulkan 专用资源和状态。本文描述重构后的 Vulkan 1.2 核心 RenderPass2 接口。范围限于主命令缓冲内联录制，实际可用特性以逻辑设备已启用的能力为准。[上一轮实验](2026-12-12-rdg-vulkan-subpass-plan.md)保留了当时的合并提示、延迟 PSO 和测量数据。以下接口取代那套提示，普通 Raster 的合并、`ReadPixelLocal` 和 `ReadPixelLocalSnapshot` 继续可用。

## 从声明到提交

1. 在 `RADRAY_ENABLE_VULKAN` 下显式包含 [rdg_vulkan.h](../../modules/runtime/include/radray/runtime/rdg_vulkan.h)，它提供构图接口及 [Vulkan 布局声明](../../modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_render_pass.h)。直接使用 GPU 层时可以只包含 `vulkan_render_pass.h`，无需注册 `DeviceExtension`。先检查实际后端，按需调用 `RenderPassLayoutVulkan::QuerySupport`。它返回支持状态和原因。运行时编译带输入附件的着色器时还要检查 `shader::Client::SupportsInputAttachments()`。普通实现和原生实现由调用方分别构图。布局创建、PSO 创建、绑定或录制失败会向调用者报告失败。
2. 在 `RenderPassDescriptionVulkan` 中定义附件表、各阶段引用、依赖和多视图设置。用 `RenderPassLayoutVulkan::Create` 创建可跨帧共享的不可变布局。布局持有编译后的描述和原生 RenderPass 引用，必须在所属设备销毁前释放。布局不保存帧纹理或 Clear 值。
3. 单独创建每个阶段的 PSO。用 `SubpassTargetVulkan{layout, index}` 指定阶段。直接创建时调用 `gpu::vulkan::CreateGraphicsPipelineStateVulkan(device, desc, target)`，使用 [PsoCache](../../modules/runtime/include/radray/runtime/pso_cache.h) 时调用 `cache.AcquireGraphics(key, target)`。缓存区分普通管线、布局兼容性、阶段索引、深度模板写权限和输入分量。执行用 RenderPass 的键还保留 Load、Store 和布局等信息。
4. 在 [RDG 构图](../../modules/runtime/include/radray/runtime/rdg_vulkan.h) 时用 `AddVulkanRenderPass` 创建一个调度节点，逐槽 `BindAttachment`，按顺序为每个 Subpass 注册一次 `AddSubpass`。支持指定 mip、数组层、导入视图、清除值、尺寸和渲染区域。没有附件时须指定尺寸。导入视图决定附件范围，显式给出的非默认切片须与视图匹配。整组参与裁剪、顺序约束、MeshPass 收集和资源存活分析。
5. Prepare 中用 `ResolveInputAttachment(slot)` 取得该阶段输入视图并写入参数集。这里的 `slot` 索引该阶段的 `Inputs`，与附件表索引、着色器描述符绑定号、引擎 BindingId 分开。绑定时会校验目标图像、视图维度、格式、mip、层、分量和布局。原生管线还校验输入数值类型与多重采样类型。
6. 组内只使用主命令缓冲内联录制。RDG 负责 Begin、Next、End 和各阶段时间戳，切换阶段后重新绑定管线和所需参数。录制失败时补全 Vulkan 结束序列，跳过后续用户回调，向外返回失败。组外按附件的初始和最终状态处理同步，提交成功后发布状态。

普通调用方只需包含 `rdg.h` 或 `pso_cache.h`。这两个头即使开启 Vulkan，也不会传递包含 Vulkan SDK、Volk 或 VMA。显式布局头采用 `VK_NO_PROTOTYPES` 并包含 `vulkan_core.h`，加载器和分配器的定义留在后端。`gpu/types.h` 的通用 Pass 和 PSO 描述符不携带原生对象。着色器反射仍使用不依赖 SDK 的 `VulkanBindingDescriptor::InputAttachmentType`，枚举值和序列化格式不变。跨后端的 `TextureState::AttachmentResolveDestination` 保留。

### 声明附件与跨图交接

```cpp
auto color = graph.CreateVulkanTexture({
    .Texture = {.Dim = gpu::TextureDimension::Dim2D,
                .Width = width, .Height = height, .DepthOrArraySize = 1,
                .MipLevels = 1, .SampleCount = 1,
                .Format = gpu::TextureFormat::RGBA16_FLOAT,
                .Usage = gpu::TextureUse::RenderTarget},
    .ExtraUsage = VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT});
```

`ExtraUsage` 只接受示例中的两个位。纯输入附件可把通用 `Usage` 留空。采样、存储和复制用途写在通用描述中，均不得和 Transient 组合。RDG 延迟分配纹理，池键区分附加用途。池复用保留物理布局和访问范围，重置逻辑内容有效性。快照只在裁剪后仍存活时需要源纹理的复制用途，此时遇到 Transient 会在编译时失败。

`AttachmentVulkan::Initial` 和 `Final` 使用 `VkImageLayout`，默认分别为 `UNDEFINED` 和 `COLOR_ATTACHMENT_OPTIMAL`。深度模板附件应明确指定合法的最终布局。启用独立深度模板布局时可分别设定 `StencilInitial` 和 `StencilFinal`。

- 交接状态可用通用类型表达时，继续调用 `ImportTexture`。例如附件最终回到 `RenderTarget` 时，可显式请求此最终状态。编译器拒绝把只有输入用途的只读布局当成可采样纹理导出。
- 要保留原生布局时，为每个物理纹理持有一张 `RDGVulkanTextureStateTable states{texture->GetDesc()}`，按实际的 mip、数组层和分量用 `SetRange` 写入初始布局、阶段、访问掩码及内容有效性。新分配的未初始化纹理可使用默认表。用 `graph.ImportVulkanTexture({.Target = texture, .Subresources = &states})` 导入，可额外指定最终布局、独立模板布局、Fence 和所有权交接。导入立即快照，状态表须存活到成功提交并调用 `CommitSubmittedStates`。录制或提交失败时不提交状态。下一张图可用同一张表导入。

直接操作后端资源时，显式包含 [vulkan_impl.h](../../modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_impl.h)。通过 `QueryTextureSupportVulkan` 和 `CreateTextureVulkan` 传入额外用途。将编译后阶段引用的 `InputViewLayoutVulkan(ref)` 传给 `CreateInputAttachmentViewVulkan(device, viewDesc, layout)`，以 `GetViewUsageVulkan` 和 `GetInputLayoutVulkan` 查询输入视图。跳过 RDG 直接录制时使用 `gpu::vulkan::BeginRenderPassVulkan(command, desc, instance)`。RDG 按用途、实际布局和范围区分视图。

[五步 OIT](../../benchmarks/bench_rdg_pixel_local/bench_rdg_pixel_local.cpp) 是一处具体用法。独立 bounds 纹理时，记录边界、收紧边界、透射率和累积组成四个 Subpass。需要 bounds 快照时，复制与覆盖留在组外，透射率和累积组成两个 Subpass。最终合成使用普通 Raster。另见[独立于 OIT 的 RDG 用例](../../modules/runtime/tests/test_rdg_upload_gpu.cpp)和[后端用例](../../modules/gpu_impl/tests/test_render_pass.cpp)。

## 从上一版迁移

| 原有调用 | 当前做法 |
| --- | --- |
| `HintSubpassMerge` 和 `DeclarePixelLocalPipeline` | 使用布局和 `AddVulkanRenderPass` 明确分组，阶段顺序就是声明顺序。 |
| `ReadPixelLocal(inputSlot, ...)` 和 `UsesInputAttachments()` | 原生组用布局的 `Inputs` 和 `ResolveInputAttachment`。普通路径沿用无输入槽的 `ReadPixelLocal`。 |
| 一个图形管线携带两套片元着色器和布局 | 每个目标独立创建 PSO。需要输入附件的着色器以 `RR_NATIVE_PIXEL_LOCAL=1` 编译，普通路径使用自己的着色器和参数布局。 |
| 假定每个 Pass 固定使用两个查询槽 | 调用 `CompiledRDG::GetTimestampQueryCount()` 分配查询池，使用 `ResolveTimestamps` 紧密写回整帧和各阶段的时间戳对，按 `GetRecordedPassNames()` 的顺序读取。 |

## 深度与模板如何绑定

[读回测试的着色器](../../modules/runtime/tests/pixel_local_array.hlsl) 从同一个深度模板附件读取两个分量。使用 4× MSAA 时，第 0 阶段把附件 2 的深度和模板分别按 SampleZero 解析到附件 1，第 1 阶段保留结果，第 2 阶段读入并写到颜色附件 0。使用单采样时直接清除附件 1。两条路径都检查深度 0.25 和模板 37 对应的像素。

| 分量 | 附件表下标 | 第 2 阶段输入槽 | Vulkan set / binding | BindingId | 着色器类型 |
| --- | ---: | ---: | --- | ---: | --- |
| 深度 | 1 | 0 | 0 / 3 | 0 | `float` |
| 模板 | 1 | 2 | 0 / 7 | 1 | `uint` |

输入槽 1 留空。Prepare 用 `ResolveInputAttachment(0)` 和 `ResolveInputAttachment(2)` 取得不同的分量视图，然后按 BindingId 写入参数集。每个视图的格式、取样方式和图像布局须与本次绑定的附件和阶段引用相符。交换输入、遗漏参数集或换用同图像的其他 mip 或层都应在发出绘制前失败。

## 同步与资源边界

- 默认模式按已声明的阶段引用计算 Preserve、附件依赖及外部依赖，可补充依赖和自依赖。`DependencyModeVulkan::Manual` 由调用者提供组内 Preserve 和依赖，仍校验引用及依赖覆盖。两种模式都在创建布局时补足组外依赖，保留调用者的补充依赖。仅直接录制可关闭 `AutomaticExternalDependencies`。同布局的读写危险也需要同步。按 [VkSubpassDependency2 的阶段规则](https://docs.vulkan.org/refpages/latest/refpages/source/VkSubpassDependency2.html)，子依赖中的 `ALL_COMMANDS` 按 `ALL_GRAPHICS` 处理，传输和可用的计算阶段另行覆盖。跨阶段的危险访问按直接依赖校验，不尝试证明任意传递链等价。需要手写时可以从已创建布局的 `GetDesc()` 复制一份开始修改。
- 同一阶段内的同步须先声明自依赖，再在两段绘制之间调用 `SubpassBarrierVulkan`。屏障的阶段、访问掩码和依赖标志须受自依赖覆盖。组内非附件的存储资源写后读、写后写和读后写需要显式的覆盖依赖。跨阶段对同一存储纹理的读取可用 `ReadStorageTexture` 保持 GENERAL 布局。写入过的非附件缓冲区也要使用一致的状态，可以用 `ReadBuffer(buffer, gpu::BufferState::UnorderedAccess, stages)` 声明后续只读访问。需要改变此类资源状态时，由调用方在构图时拆组。
- 支持颜色、深度和模板输入、多目标与空槽、颜色及深度模板 Resolve。多视图按每个视图的第一次和最后一次使用处理 Load/Store，按视图掩码跟踪实际图层。深度模板 Resolve 的写入使用颜色附件输出阶段，加载和存储还分别涉及早期和晚期片元测试。相关语义见 [Khronos Render Pass 规范](https://docs.vulkan.org/spec/latest/chapters/renderpass.html)。设备特性、格式、采样数和 Resolve 模式以查询结果为准。
- 每个附件按自身引用的视图计算内容读写。布局转换和 [Framebuffer 层数校验](https://docs.vulkan.org/refpages/latest/refpages/source/VkFramebufferCreateInfo.html) 使用全组视图掩码的并集。稀疏掩码的空洞保持原状。完全未引用的附件由 RDG 在组外执行布局转换，不执行 Load 或 Store。
- `Load` 要求旧内容有效。全幅 Clear 可以建立有效内容，局部 Clear 仅在未覆盖区域已有有效内容时保留整幅有效性。初始布局为 `UNDEFINED`、DontCare 加载和 Discard 存储会丢弃对应旧内容。Resolve 取决于解析发生时源分量是否有效。Preserve 不会初始化内容。
- 只有调用方能保证完整绘制覆盖时，才在对应阶段调用 `subpass.DeclareFullOverwrite(index, gpu::TextureAspect::Color)`。声明要求有写权限和完整渲染区，在该阶段写入之后生效，无法补救更早的未初始化读取。两个 Builder 仅在各自 Setup 期间可用，不能复制、移动或重入追加阶段。
- 同一子资源绑定到多个附件槽时，使用 `MayAlias` 和互不交叉的使用区间，后一个别名以 Undefined 开始。编译按阶段顺序处理别名，同一视图末次使用的布局决定组外状态。瞬态附件只能与附件用途组合，Vulkan 分配器优先选择可延迟分配的内存。是否实际驻留片上由设备决定。
- 计时查询 0、1 留给整帧。组首、组尾在 RenderPass 外写入各一个查询。组内每条时间戳命令为当前视图掩码中的每个有效位预留一个槽，并取首个结果，具体语义见 [Khronos 时间戳查询](https://docs.vulkan.org/spec/latest/chapters/queries.html#queries-timestamps)。这些值不能解释成每个视图的独立耗时。多槽阶段保留调试标签和 RDG 时间戳，停用仅分配单槽的分析器 GPU 区间。
- `ResolveTimestamps` 要求启用计时、传入本次成功录制所用的查询池并提供足够的读回空间。仅计帧时仍可读回前两个查询。
- Vulkan 专用资源入口拒绝 D3D12 设备。RDG 的 Pass 句柄记录所属图和代次，上传、复制、普通渲染和原生组在顺序依赖与顺序屏障处执行同一归属检查。
- 二级命令缓冲与多线程录制留待后续。RDG 通用的局部写入与初始化覆盖范围单列后续项。本轮没有把 Subpass 的选路方式推广成所有 RDG 功能的规则。

## 重构前的录制结果

用 `VK_LAYER_LUNARG_api_dump` 单独捕获 1080p、4 层的三个进程。每个进程预热 8 帧并测量 32 帧。下表按帧统计，阶段数按各个 RenderPass 的执行顺序排列。

| 模式 | 各 RenderPass 阶段数 | Begin / Next / End | Draw | 图像复制 | 6 条 PSO 的 Subpass 下标 |
| --- | --- | --- | ---: | ---: | --- |
| 0，普通 | 1、1、1、1、1、1、1 | 7 / 0 / 7 | 7 | 0 | 0、0、0、0、0、0 |
| 4，显式 | 1、4、1、1 | 4 / 3 / 4 | 7 | 0 | 0、0、1、2、3、0 |
| 5，显式加 bounds 快照 | 1、1、1、2、1、1 | 6 / 1 / 6 | 7 | 1 | 0、0、0、0、1、0 |

三个进程分别录到 280 次绘制，均只调用 6 次 `vkCreateGraphicsPipelines`，全部发生在首帧命令缓冲开始录制之前。OIT 的 RenderPass 内没有复制、显式管线屏障或二级命令缓冲调用。模式 5 的 40 次 `vkCmdCopyImage` 都在 RenderPass 外部。排除设备初始化后，模式 0 和 4 每帧均记录 18 条时间戳命令，模式 5 因快照复制多出 2 条，三种模式都只发出一次查询结果复制。

## 重构前的 RTX 4080 实测

Windows x64、NVIDIA 621.47、ClangCL Release、DXC 1.10.2611.radray.3。计时关闭 API dump、驱动校验和 RHI 校验。两条路径都使用独立的 bounds 和 scene 纹理，按相同顺序发出相同数量的绘制。模式 0 和 4 独立启动进程，四轮交替先后顺序。每项每轮预热 8 帧再测 32 帧，共 [1,024 个稳态帧样本](2026-12-12-rdg-explicit-vulkan-renderpass-frames.csv)。

下表时间单位为微秒，每格依次列出普通路径和显式路径。GPU 时间使用整个图的队列时间戳差。CPU 分别计量图编译、参数与资源准备、命令录制，录制时间不含提交和等待。每个负载每条路径有 128 个稳态样本，P95 取升序序列第 122 项。

| 分辨率与层数 | GPU 中位数 | GPU P95 | CPU 编译中位数 | CPU 准备中位数 | CPU 录制中位数 | CPU 录制 P95 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1080p，4 层 | 423.52 / 424.14 | 478.30 / 429.02 | 6.00 / 5.10 | 7.90 / 7.60 | 29.95 / 33.10 | 54.20 / 58.80 |
| 1080p，16 层 | 1864.90 / 1712.58 | 2570.18 / 2494.27 | 7.60 / 6.70 | 11.55 / 12.05 | 42.20 / 45.10 | 83.50 / 76.60 |
| 1440p，4 层 | 745.41 / 745.87 | 751.30 / 751.42 | 6.40 / 5.40 | 8.55 / 8.60 | 31.15 / 34.60 | 59.10 / 60.60 |
| 1440p，16 层 | 3180.34 / 3408.88 | 3954.30 / 3955.26 | 8.50 / 7.70 | 13.65 / 14.20 | 49.65 / 53.20 | 95.50 / 84.70 |

初始化成本单列。以下各列是四次独立初始化的中位数，单位为微秒。布局列只计显式布局的创建，普通路径记为 0。PSO 列为六次 `CreateGraphicsPipelineState` 的总耗时，不含着色器编译。首帧列取第一次预热的 `CompiledRDG::Record`。未清除驱动缓存。在 CSV 中，`layout_us`、`pso_us`、`first_record_us` 在同一轮同一配置的 32 行中重复，统计时每轮只取一次。

| 分辨率与层数 | 显式布局 | 创建 PSO | 首帧录制 |
| --- | ---: | ---: | ---: |
| 1080p，4 层 | 71.25 | 888.05 / 966.00 | 113.80 / 97.85 |
| 1080p，16 层 | 24.05 | 815.00 / 785.20 | 63.20 / 64.80 |
| 1440p，4 层 | 25.40 | 715.55 / 699.85 | 150.90 / 80.85 |
| 1440p，16 层 | 25.15 | 777.65 / 718.55 | 67.20 / 80.90 |

按每条路径的 128 帧合并计算，显式组相对普通路径的 GPU 中位时间依次变化 +0.15%、−8.17%、+0.06% 和 +7.19%。CPU 录制中位时间分别增加 3.15、2.90、3.45 和 3.55 微秒。

16 层的组内波动较大。为区分不同轮次的影响，下表另列每轮 32 帧的 GPU 中位时间，仍为普通 / 显式，单位为微秒。最后一列先在每轮计算显式时间除以普通时间再减 1，最后对四轮的比值变化取中位数。没有剔除首轮或慢帧。

| 分辨率与层数 | 第 1 轮 | 第 2 轮 | 第 3 轮 | 第 4 轮 | 配对变化中位数 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1080p，4 层 | 476.90 / 424.42 | 423.36 / 423.95 | 423.26 / 424.03 | 423.25 / 424.46 | +0.16% |
| 1080p，16 层 | 2099.97 / 1708.96 | 1707.22 / 1706.43 | 1706.86 / 1872.34 | 1708.24 / 1711.33 | +0.07% |
| 1440p，4 层 | 744.86 / 745.79 | 745.66 / 745.87 | 745.58 / 746.02 | 745.38 / 745.87 | +0.06% |
| 1440p，16 层 | 3176.50 / 3181.17 | 3230.53 / 3181.38 | 3180.66 / 3624.34 | 3180.30 / 3180.88 | +0.08% |

这台 RTX 4080 上未观察到稳定的 GPU 加速。两种 16 层负载在不同轮次中都有正负方向的变化。命令记录能确认分组和创建时机，无法据此判断片上驻留、外部带宽或移动端性能。

## 接口拆分前的验证矩阵

每次 OIT 验证使用 32 × 16 读回，覆盖 4 层与 16 层、bounds 和 scene 的四种快照组合以及三种绘制顺序。每条路径有 24 次读回。每次检查颜色与边界参考值，两个 Vulkan 实现的最终颜色按字节比较。跨后端比较沿用基准的数值容差。验证进程在出现 RHI 报错、VUID 或同步冲突时返回失败。

公开 SDK `1.10.2611.radray.2` 使用 schema 10，测试和基准显式跳过需要输入附件着色器元数据的配置。普通用例与不依赖该元数据的 RenderPass2 功能仍可运行。本机另有 `1.10.2611.radray.3`，使用 schema 11，在独立构建目录中通过 `RadRayDXC_DIR` 和 `RADRAY_DXC_ROOT` 选择。未修改仓库内的 SDK、下载清单或第三方源码。

| 构建 | DXC | CTest 通过 | 跳过 | 失败 | OIT 读回 |
| --- | --- | ---: | ---: | ---: | ---: |
| D3D12 + Vulkan Debug 四模块全量 | .3 | 924 | 5 | 0 | 72 |
| D3D12 Debug 定向 | .2 | 26 | 33 | 0 | 24 |
| Vulkan Debug 定向 | .3 | 78 | 15 | 0 | 48 |
| D3D12 + Vulkan Debug 定向 | .2 | 69 | 24 | 0 | 48 |
| D3D12 + Vulkan Release | .3 | — | — | — | 72 |

**双后端 Debug** 运行 gpu、shader、gpu_impl 和 runtime 四个模块的完整 CTest。gpu 10 项、shader 208 项和 runtime 527 项全部通过。gpu_impl 184 项中通过 179 项。5 个跳过项中，两项仅适用于 D3D12，另外三项依赖本机不支持的 Vulkan 向 D3D12 导出资源或时间线围栏的能力。原生布局、绑定、PSO 缓存、RDG 分组和多视图计时测试均实际执行。

**其他 Debug 配置** 使用相同的定向 CTest 筛选，覆盖 Vulkan RenderPass、设备能力、输入附件绑定、显式 PSO、RDG 组、Pass 归属、像素局部读、着色器布局和 GPU 计时。单后端构建会跳过另一后端的参数化用例。公开版 DXC 的双后端构建另跑完整 shader 模块，207 项通过，1 项输入附件元数据编译与导入测试跳过。

Debug 双后端在 RHI 校验和驱动校验都开启时执行读回，Release 双后端关闭 RHI 校验并保留驱动校验。两种构建的显式 Vulkan 和普通 Vulkan 输出均逐字节一致，均未报告 RHI 校验错误、VUID 或同步冲突。

## 重构前的头文件隔离复测

在 ClangCL 开启 `RADRAY_ENABLE_VULKAN` 的配置中，移除 `gpu_impl`、Vulkan SDK、Volk 和 VMA 的头文件搜索路径后，分别单独编译 `gpu/types.h`、`runtime/rdg.h`、`runtime/pso_cache.h`，三者均通过。单独编译 `vulkan_render_pass.h` 和 `rdg_vulkan.h` 时，Vulkan 相关依赖仅保留 Vulkan-Headers。测试源文件还会检查通用头是否传递引入 SDK 或改变 `VK_NO_PROTOTYPES`。

| Debug 构建 | 定向 CTest 通过 | 跳过 | 失败 | OIT 读回 |
| --- | ---: | ---: | ---: | ---: |
| D3D12 + Vulkan | 215 | 0 | 0 | 72 |
| 仅 D3D12 | 19 | 26 | 0 | 24 |
| 仅 Vulkan | 66 | 8 | 0 | 48 |

三种配置均覆盖适用的 Subpass、PSO 缓存、Pass 归属和像素局部读用例。单后端配置跳过另一后端的参数化用例。双后端额外运行了 141 项普通 RDG、瞬态资源池、渲染管线和队列同步测试。新增用例覆盖同一附件按输入布局缓存视图、绑定布局错误和 D3D12 拒绝原生入口。上方性能数据沿用拆分前的采样，本次仅复测正确性。

## 原生资源和状态交接的回归测试

[VulkanBoundaryTest](../../modules/runtime/tests/test_rdg_upload_gpu.cpp) 的 25 项用例覆盖原 Review 的 15 个场景和新增回归。两个依靠复制 Builder 才能重现的场景改由编译期断言阻止复制和移动，同时测试回调重入及未初始化资源读取。多视图用例分别检查实际引用层、只发生布局转换的层和稀疏掩码中的空洞。跨图用例还检查导入快照、提交状态和像素读回。

在双后端 Debug 构建中可单独运行 `ctest --test-dir build/windows-x64-clangcl/Debug -C Debug -j 1 -R VulkanBoundaryTest --output-on-failure`。在 Windows 上将与该构建匹配的 `dxcompiler.dll` 和 `dxil.dll` 部署到测试程序和基准程序所在目录。各构建目录使用各自的动态库，避免加载到其他版本。

本轮以 `d1cc2c86` 为基线，在 Windows x64 ClangCL Debug 上完成以下验证。双后端覆盖 GPU、GPU 实现、Shader 和 Runtime 的全部 CTest。单后端按套件筛选 Subpass、像素局部读、PSO、Pass 归属、计时和队列同步。OIT 列为 `--oit_verify` 的读回次数。

| 配置 | DXC schema | 通过 | 跳过 | 失败 | OIT 读回 |
| --- | ---: | ---: | ---: | ---: | ---: |
| D3D12 + Vulkan | 11 | 950 | 5 | 0 | 72 |
| 仅 D3D12 | 10 | 22 | 29 | 0 | 24 |
| 仅 Vulkan | 11 | 96 | 11 | 0 | 48 |

Vulkan 的普通路径与显式组逐字节匹配。头文件单独编译与普通头、Vulkan SDK 两种包含顺序共 7 项检查通过。本轮未重新测量 Release 性能。

## 复测

- 在对应的构建目录中依次构建 `test_radray_gpu`、`test_radray_shader`、`test_radray_gpu_impl`、`test_radray_runtime` 和 `bench_rdg_pixel_local`。先配置好对应版本的 DXC，确保加载的动态库与编译时选定的 SDK 一致。GPU 测试先按项目流程生成匹配该工具链的着色器测试资源。
- 构建结束后，逐个运行 `ctest --test-dir <构建目录>/modules/<模块> -C Debug -j 1 --output-on-failure`。单独运行 `bench_rdg_pixel_local --oit_verify` 做读回校验。对 Vulkan 使用 schema 11，显式和普通路径要求逐字节相等。
- Release 计时使用 `bench_rdg_pixel_local "--benchmark_filter=PixelLocal/Vulkan/(1080p|1440p)/(4L|16L)/0/" --oit_csv=ordinary.csv --benchmark_out=ordinary.json --benchmark_out_format=json`。将模式 0 改为 4 并更换输出文件名以测量显式组。按 0、4 和 4、0 交替运行四轮。CSV 只取 `scope=Frame`，从对应的 JSON 取 `FirstRecord_us`。
- 查看命令时单独启用 `VK_LAYER_LUNARG_api_dump`，将过滤器收窄至 `PixelLocal/Vulkan/1080p/4L/<模式>/`，各跑一次 0、4、5。
