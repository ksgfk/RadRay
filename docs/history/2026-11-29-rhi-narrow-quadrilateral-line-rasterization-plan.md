> - 适用: 理解与实施 RadRay RHI 显式窄四边形线光栅化契约、D3D12 管线状态流与 PipelineLibrary 集成、Vulkan 线光栅特性选择及双后端像素一致性校验计划
> - 权威: 经用户要求保存的设计与实施计划，暂未实施代码修改，不作为当前契约；当前已实现行为见 [RHI 与后端](../architecture/render-rhi.md) 与 [Rendering runtime](../architecture/runtime.md)
> - 锚点: `docs/architecture/render-rhi.md`, `modules/gpu/include/radray/gpu/types.h`, `modules/gpu/src/types.cpp`, `modules/gpu_impl/include/radray/gpu_impl/backend/d3d12_impl.h`, `modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_helper.h`, `modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_impl.h`, `modules/gpu_impl/src/rhi_validation.cpp`, `modules/gpu_impl/src/d3d12/d3d12_impl.cpp`, `modules/gpu_impl/src/vk/vulkan_helper.cpp`, `modules/gpu_impl/src/vk/vulkan_impl.cpp`, `modules/runtime/include/radray/runtime/pso_cache.h`, `modules/gpu_impl/tests/test_vulkan_device_features.cpp`, `modules/gpu_impl/tests/test_render_pass.cpp`, `modules/runtime/tests/test_pso_cache.cpp`

# RHI 显式窄四边形线光栅化与双后端管线契约实施计划

## 状态、基线与范围

- 记录日期：`2026-11-29`
- 基线状态：`develop` 分支当前最新状态（工作树干净）
- 当前状态：**设计方案已确认定稿，暂未修改代码**；实施并通过验收后再同步更新 [RHI 与后端](../architecture/render-rhi.md)。
- 范围：在 `RadRay::gpu` 公开契约补齐显式线光栅化模式 `LineRasterizationMode` 与设备能力位 `DeviceFeatures::NarrowQuadrilateralLines`，消除 D3D12 与 Vulkan 在 `LineList` / `LineStrip` 及 `PolygonMode::Line` 下的硬件覆盖与插值语义分裂，贯通 `DeviceValidation`、`DeviceD3D12`（含 `PipelineCacheD3D12`）、`DeviceVulkan` 与 `PsoCache`，并补齐单测与双后端离屏读回验证。

---

## 一、基线现状与跨后端语义失配诊断

1. **RHI `PrimitiveState` 缺少线光栅化模式抽象**：
   - [`types.h`](../../modules/gpu/include/radray/gpu/types.h) 中的 `PrimitiveState` 仅包含 `Topology`、`FaceClockwise`、`Cull`、`Poly`（`Fill` / `Line` / `Point`）、`StripIndexFormat`、`UnclippedDepth` 与 `Conservative`，没有表达线段的覆盖盒与属性插值规则。
   - 调用方若遵守 [RHI 与后端](../architecture/render-rhi.md)“公共 RHI 调用方不强转后端类型”的边界，无法通过公开接口请求跨 API 一致的 1 像素窄四边形线（Rectangular Narrow Line）规则。

2. **D3D12 与 Vulkan 默认线光栅行为不等价**：
   - **D3D12**（[`d3d12_impl.cpp`](../../modules/gpu_impl/src/d3d12/d3d12_impl.cpp)）：`DeviceD3D12::CreateGraphicsPipelineState` 固定构造旧版 `D3D12_RASTERIZER_DESC`，其中 `MultisampleEnable = desc.MultiSample.Count > 1`、`AntialiasedLineEnable = false`。单采样图形管线下驱动固定执行 Bresenham 菱形退出锯齿线（`D3D12_LINE_RASTERIZATION_MODE_ALIASED`），覆盖像素与沿线透视插值方向均随主轴跳变。DirectX 12 通过 `D3D12_FEATURE_D3D12_OPTIONS19` 与 `D3D12_RASTERIZER_DESC2` 才暴露与 Vulkan 严格矩形线一致的 `D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW`。
   - **Vulkan**（[`vulkan_impl.cpp`](../../modules/gpu_impl/src/vk/vulkan_impl.cpp)）：`DeviceVulkan::CreateGraphicsPipelineState` 仅设置 `lineWidth = 1.0f`，未探测或启用 `VK_EXT_line_rasterization`。在 `VkPhysicalDeviceLimits::strictLines == VK_TRUE` 的设备上核心规范使用 1 像素矩形线规则；而在 `strictLines == VK_FALSE` 的设备上（例如部分核显报告 `nonStrictSinglePixelWideLinesUseParallelogram = true`），即使驱动通过 `VK_EXT_line_rasterization` 支持 `rectangularLines`，未显式挂接状态时仍会退化为平行四边形或非严格线规则。

---

## 二、确认设计契约

### 2.1 `RadRay::gpu` 公开类型与能力位（`modules/gpu`）

1. **新增枚举 `LineRasterizationMode`**：
   - 在 [`types.h`](../../modules/gpu/include/radray/gpu/types.h) 对齐现有非标志 RHI 枚举约定（底层类型 `int32_t`），定义：
     ```cpp
     enum class LineRasterizationMode : int32_t {
         Default,
         RectangularNarrow
     };
     ```
   - 在 [`types.h`](../../modules/gpu/include/radray/gpu/types.h) 声明并在 [`types.cpp`](../../modules/gpu/src/types.cpp) 实现 `std::string_view format_as(LineRasterizationMode v) noexcept`（映射 `"Default"` 与 `"RectangularNarrow"`）。
2. **扩展 `PrimitiveState` 与 `DeviceFeatures`**：
   - `PrimitiveState` 末尾新增字段：
     ```cpp
     LineRasterizationMode LineRasterization{LineRasterizationMode::Default};
     ```
     同步更新 `constexpr PrimitiveState::Default() noexcept` 显式填入 `LineRasterizationMode::Default`；`PrimitiveState::operator==` 与 [`pso_cache.h`](../../modules/runtime/include/radray/runtime/pso_cache.h) `GraphicsPsoKey::operator==` 保持 `= default`，自动将线光栅模式纳入相等比较。
   - `DeviceFeatures` 新增布尔能力字段：
     ```cpp
     bool NarrowQuadrilateralLines{false};
     ```
3. **严格无静默降级契约**：
   - `LineRasterizationMode::Default`：保持各后端既有默认线光栅行为，不要求额外硬件特性或扩展。
   - `LineRasterizationMode::RectangularNarrow`：请求与方向连续对齐的 1 像素宽矩形盒覆盖及沿线段中心轴投影的透视插值（覆盖 `LineList`、`LineStrip` 与 `PolygonMode::Line`）。
   - 当 `GetCapabilities().Features.NarrowQuadrilateralLines == false` 时，显式请求 `RectangularNarrow` 的 `CreateGraphicsPipelineState` 必须失败并返回 `nullptr`，**禁止在 RHI 校验层或原生后端内部静默降级为 `Default`**；是否回退由上层调用方读取 `Features.NarrowQuadrilateralLines` 显式决定。

### 2.2 RHI 校验包装层契约（`modules/gpu_impl/src/rhi_validation.cpp`）

- 在 `DeviceValidation::CreateGraphicsPipelineState` 预检阶段：
  1. 校验 `ValidEnum(desc.Primitive.LineRasterization)`，非法枚举值通过 `_context->Reject("CreateGraphicsPipelineState", ...)` 拒绝并返回 `nullptr`；
  2. 当 `desc.Primitive.LineRasterization == LineRasterizationMode::RectangularNarrow && !GetCapabilities().Features.NarrowQuadrilateralLines` 时，调用 `_context->Reject("CreateGraphicsPipelineState", "narrow quadrilateral line rasterization is unsupported")` 并返回 `nullptr`；
  3. 预检通过后，`converted.Primitive.LineRasterization` 原样透传至 `_context->NativeDevice->CreateGraphicsPipelineState(converted)`，并保存在 `GraphicsPipelineValidation::Primitive` 中，保证开启 RHI 校验包装层与直连原生设备的行为完全一致。

### 2.3 D3D12 后端与 `PipelineCacheD3D12` 实现（`modules/gpu_impl` D3D12）

1. **能力探测**：
   - 在 [`d3d12_impl.h`](../../modules/gpu_impl/include/radray/gpu_impl/backend/d3d12_impl.h) / [`d3d12_impl.cpp`](../../modules/gpu_impl/src/d3d12/d3d12_impl.cpp) 设备创建期查询 `ComPtr<ID3D12Device2>` 与 `D3D12_FEATURE_D3D12_OPTIONS19`：
     - 仅当 `SUCCEEDED(device.As(&device2))`、`SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &options19, sizeof(options19)))` 且 `options19.RasterizerDesc2Supported && options19.NarrowQuadrilateralLinesSupported` 同时成立时，置 `caps.Features.NarrowQuadrilateralLines = true`（保存 `_device2` 成员避免每次创建 PSO 重复 `QueryInterface`），并在初始化特性日志中输出该状态。
2. **PSO 创建双路径与管线库缓存一致性**：
   - **缓存键**：更新 `GraphicsLibraryName`，在哈希输入中追加 `static_cast<uint64_t>(desc.Primitive.LineRasterization)`，确保同一套着色器与输入布局在 `Default` 与 `RectangularNarrow` 下生成互不冲突的 `ID3D12PipelineLibrary1` 条目名，同时维持不含指针与填充字节的跨进程可复现格式。
   - **`Default` 路径**：保持现有 `D3D12_GRAPHICS_PIPELINE_STATE_DESC` + `_library->LoadGraphicsPipeline` + `_device->CreateGraphicsPipelineState` 实现不变，不改变对旧驱动/WARP/低特性级适配器的基线要求。
   - **`RectangularNarrow` 路径**：
     - 入口核对 `_capabilities.Features.NarrowQuadrilateralLines && _device2`（关闭 RHI 校验层时同样守住后端能力边界，不满足返回 `nullptr`）；
     - 基于已填充的 `rawPsoDesc` 构造 `CD3DX12_PIPELINE_STATE_STREAM5 stream(rawPsoDesc)`，将 `static_cast<CD3DX12_RASTERIZER_DESC2&>(stream.RasterizerState).LineRasterizationMode` 设为 `D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW`，生成 `const D3D12_PIPELINE_STATE_STREAM_DESC streamDesc{sizeof(stream), &stream}`；
     - 若存在有效 `PipelineCacheD3D12::_library`，加锁调用 `_library->LoadPipeline(name.c_str(), &streamDesc, IID_PPV_ARGS(pso.GetAddressOf()))`；未命中时调用 `_device2->CreatePipelineState(&streamDesc, IID_PPV_ARGS(pso.GetAddressOf()))`，失败统一经 `MarkDeviceLost(hr, "CreateGraphicsPipelineState")` 处理并返回 `nullptr`，成功后调用 `_library->StorePipeline(name.c_str(), pso.Get())`。

### 2.4 Vulkan 后端与特性链实现（`modules/gpu_impl` Vulkan）

1. **扩展探测与按需特性链（严守 `VUID-VkDeviceCreateInfo-pNext-pNext`）**：
   - 在 [`vulkan_helper.h`](../../modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_helper.h) / [`vulkan_helper.cpp`](../../modules/gpu_impl/src/vk/vulkan_helper.cpp)：
     - `DeviceFeaturesVulkan` 新增 `VkPhysicalDeviceLineRasterizationFeaturesEXT LineRasterization{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT}`（或仅跟踪可选 `rectangularLines` 布尔/结构体），`FeatureRequestsVulkan` 新增 `FeatureRequirementVulkan RectangularLines{FeatureRequirementVulkan::Optional}`；
     - **`FeatureChainVulkan` 链接约束**：由于 RadRay 的 Vulkan API 基线为 1.2，仅当物理设备枚举扩展列表包含 `VK_EXT_line_rasterization` 时，才将 `VkPhysicalDeviceLineRasterizationFeaturesEXT` 链入 `vkGetPhysicalDeviceFeatures2` 查询链与 `VkDeviceCreateInfo::pNext` 启用链，并在 `supportedFeatures.LineRasterization.rectangularLines == VK_TRUE` 且启用它时将 `VK_EXT_line_rasterization` 加入 `needExts`（绝不在不支持该扩展的驱动上向 `VkDeviceCreateInfo` 挂接未声明的扩展结构体）。
   - **能力位汇总**：当 `selectPhyDevice.properties.limits.strictLines == VK_TRUE` **或** `selection.Enabled.LineRasterization.rectangularLines == VK_TRUE` 时，置 `caps.Features.NarrowQuadrilateralLines = true`，并在设备特性日志中记录。
2. **状态校验与 PSO 创建**：
   - 扩展 `GetUnsupportedGraphicsStateVulkan`（同步供 `DeviceVulkan` 与 `rhi_validation.cpp` 调用）：当 `desc.Primitive.LineRasterization == LineRasterizationMode::RectangularNarrow` 且设备既未满足 `strictLines` 也未启用 `rectangularLines` 时，返回 `"narrow quadrilateral line rasterization is unsupported"`。
   - 在 `DeviceVulkan::CreateGraphicsPipelineState`：
     - 当 `desc.Primitive.LineRasterization == LineRasterizationMode::RectangularNarrow` 且 ` _enabledFeatures.LineRasterization.rectangularLines == VK_TRUE` 时，构造 `VkPipelineRasterizationLineStateCreateInfoEXT{.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT, .pNext = nullptr, .lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT, .stippledLineEnable = VK_FALSE}` 并通过 `AddToHeadVulkanStruct(rasterInfo, rasterLineInfo)` 链入光栅状态；
     - 当未启用该扩展但 `strictLines == VK_TRUE` 时，Vulkan 1.2 核心规范对 `lineWidth = 1.0f` 已固定采用相同的 1 像素矩形线规则，无需附加扩展结构体。

---

## 三、分阶段实施与验证清单

| 阶段 | 模块与文件 | 验收标准 |
|---|---|---|
| **`L1` RHI 契约、校验层与 Runtime 缓存键** | `modules/gpu`（`types.h`、`types.cpp`）、`modules/gpu_impl/src/rhi_validation.cpp`、`modules/runtime/tests/test_pso_cache.cpp` | `format_as(LineRasterizationMode)` 覆盖全部枚举值；`PsoCacheTest` 验证同一 `ShaderAsset` 在 `Default` 与 `RectangularNarrow` 下生成独立 PSO 缓存项并将字段透传给 `Device`；RHI 校验在能力位为 `false` 或枚举越界时稳定拒绝创建。 |
| **`L2` D3D12 与 Vulkan 后端落地** | `modules/gpu_impl` D3D12（`d3d12_impl.h/.cpp`）与 Vulkan（`vulkan_helper.h/.cpp`、`vulkan_impl.h/.cpp`）、`modules/gpu_impl/tests/test_vulkan_device_features.cpp` | `VulkanDeviceFeaturePolicy` 覆盖 `rectangularLines` 可选特性筛选、无扩展时不挂接扩展链、以及 `GetUnsupportedGraphicsStateVulkan` 在 `strictLines` / `rectangularLines` 四种组合下的判定；D3D12 验证 `PipelineCacheD3D12` 对 `RectangularNarrow` 管线的序列化与跨实例命中，且 `Default` 与 `RectangularNarrow` 键不串扰。 |
| **`L3` 双后端离屏像素一致性测试与文档同步** | `modules/gpu_impl/tests/test_render_pass.cpp`（及必要测试 shader）、`docs/architecture/render-rhi.md` | 在 `test_radray_gpu_impl` 新增开启与关闭 RHI 校验包装层的双后端离屏光栅测试：绘制多角度斜向 `LineList` 与 `PolygonMode::Line` 三角形（含透视变化顶点属性），当 D3D12 与 Vulkan 设备均报告 `Features.NarrowQuadrilateralLines == true` 时，逐像素断言两后端读回的覆盖掩码与插值输出一致且原生驱动校验零报错；同步 `docs/architecture/render-rhi.md`，通过 `python tools/check_docs.py` 与 `git diff --check`。 |
