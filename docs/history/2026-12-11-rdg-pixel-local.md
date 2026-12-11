# 像素局部读取与五步加权 OIT 基线

2026-12-11，在 `develop` 基线 `3347ad18` 上实现并实测。原始 CSV 保留每个计时区间的 GPU 起止 tick、有效位数、tick 周期、GPU 耗时和所在帧的 CPU 录制耗时。[原始采样](2026-12-11-rdg-pixel-local.csv)

## 实测

每组预热 8 帧，再采 32 帧。下表为各组中位数。四个整帧列以毫秒计，末三列取两个 Snapshot 同时启用的配置，以微秒计。单开某一个 Snapshot 的复制数据也包含在 CSV 中。

| 后端 | 分辨率 | 层数 | 全 Ping-Pong | 仅收紧 Snapshot | 仅合成 Snapshot | 双 Snapshot | 收紧复制 µs | 合成复制 µs | CPU 录制 µs |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| D3D12 | 1080p | 4 | 1.657 | 1.712 | 1.677 | 1.714 | 53.2 | 46.1 | 46.1 |
| D3D12 | 1080p | 16 | 6.589 | 6.641 | 6.687 | 6.651 | 50.7 | 44.5 | 64.7 |
| D3D12 | 1440p | 4 | 2.751 | 2.900 | 2.786 | 2.924 | 114.7 | 75.8 | 65.8 |
| D3D12 | 1440p | 16 | 11.501 | 11.652 | 11.625 | 11.769 | 113.7 | 75.8 | 62.2 |
| Vulkan | 1080p | 4 | 1.503 | 1.568 | 1.532 | 1.598 | 63.5 | 42.0 | 34.7 |
| Vulkan | 1080p | 16 | 5.954 | 6.022 | 5.983 | 6.064 | 65.0 | 42.0 | 46.5 |
| Vulkan | 1440p | 4 | 2.669 | 2.783 | 2.719 | 2.832 | 110.6 | 71.7 | 35.2 |
| Vulkan | 1440p | 16 | 11.333 | 11.404 | 11.284 | 11.492 | 111.6 | 71.7 | 52.2 |

整帧包括主深度初始化、背景和五个 OIT 步骤。独立合成输出另画一次相同背景以保留未覆盖区域。复制列覆盖对应 copy pass 和它前面的屏障。各 pass 通过 top/bottom timestamp 标记，GPU 流水线重叠会影响区间，整帧读数单独采样。CPU 取 `CompiledRDG::Record` 调用的墙钟时间，记录于每一行的 `record_us`，同一帧的各行共享该值。每帧提交后等队列完成，结果适用于单帧离屏负载。

## 负载和数值约定

输入为 4 或 16 个全屏三角形实例，各层深度为 `(i + 1) / 32`，主深度为 `14 / 32`。沿 x 方向每 8 个像素重复零层、单层、近零权重及多层场景。颜色依层号循环，未覆盖的最右列保留非均匀背景。

1. `RecordBounds` 对共享的只读主深度做深度测试和片元读取，将 `(z, 1 - z)` 写入 RG32F，用 MIN 混合记录外包络。
2. `TightenBounds` 对跨度至少为 `2 / 32` 的像素剔除两端极值，从 `(1, 1)` 开始重新归约。原地路径先复制、再 Clear。小图测试逐像素检查两个收紧后的边界。
3. `Transmittance` 归约每个保留层的透射率 `0.75`，输出 R32F。
4. `Accumulate` 以 RGBA16F 加法混合累积加权 RGB 与权重。常规权重为 `0.25 + (1 - z) × (1 - T)`。预标记近零条带使用 `1 / 16384`。
5. `Composite` 每个覆盖像素着色一次，关闭硬件混合，使用 `max(权重和, 1 / 1024)` 作分母。原地路径先保存旧 SceneColor，再 Load 原附件。

32×16 正确性负载运行正序、逆序和固定种子置换。置换为 `(5i + 0x9e3779b9) & (层数 - 1)`。最终 RGBA8 的跨后端和 Snapshot/Ping-Pong 差值逐通道 ≤1。顺序置换与 CPU 参考对比仅在预标记近零条带允许 ≤2，零贡献及未覆盖像素要求逐字节相同。[负载着色器](../../benchmarks/bench_rdg_pixel_local/oit.hlsl) · [CPU 参考和基准入口](../../benchmarks/bench_rdg_pixel_local/bench_rdg_pixel_local.cpp)

## 接口与状态交接

Raster setup 在帧槽中的 PassData 保存 `ReadPixelLocal` 或 `ReadPixelLocalSnapshot` 返回的 token。Prepare 与 Raster 回调用同一个 token 解析选定 mip/layer 的视图。数组视图的 shader 层号为 0。Snapshot 目标支持 Load 或 Clear，导入源须有 CopySource。采样数相同的全切片复制保留逐样本值。

`GpuTexture` 与瞬态池按 mip、层、格式平面预分配状态表，前四项内联。原生导入可通过 `RDGTextureImportDescriptor::Subresources` 传入状态表。持久纹理可通过 `ImportPersistentOwned/Borrowed(texture, std::nullopt)` 保留实际分片终态。原有显式统一终态仍适用。提交成功后发布，瞬态纹理重新借出时重新验证内容初始化。

深度/模板共绑由 SRV 和附件范围及各平面权限决定。Vulkan 关闭独立布局时联合转换两个 aspect，采样描述符仍使用仅含深度的视图。规范允许深度描述符按深度 aspect 匹配混合布局。[Vulkan Image Layout Matching Rules](https://docs.vulkan.org/spec/latest/chapters/resources.html#resources-image-layouts-matching-rules) · [D3D12 CopyTextureRegion](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-copytextureregion)

## 验收与复现

- 显卡为 NVIDIA GeForce RTX 3060，Windows 驱动版本 32.0.16.2140，Vulkan 原始驱动版本 2605318144。CPU 为 Intel Core i7-11700F，系统为 Windows 10 Pro 19045，工具链为 MSVC 14.52.37025 x64 Release。
- 计时关闭原生验证、RHI 验证与 profiler。正确性另行运行。硬件矩阵覆盖 D32_FLOAT、D24_UNORM_S8_UINT、D32_FLOAT_S8_UINT 的 1× 与 4×。D3D12 启用 Debug Layer + GBV，Vulkan 使用验证层和同步校验，并额外以关闭独立深度/模板布局的设备重复运行。4× 用例用 `SV_SampleIndex` 写入不同值，经非零数组层 Snapshot 后逐样本展开读回。18 组绘制读回均通过，能力跳过 0 项。
- 本次运行的 RHI 相关 GTest 有 40 项、shader 有 206 项、runtime 相关套件有 204 项、独立分配探针有 9 项。六层轮换用例预热 12 帧，再测 12 帧，每帧涵盖构图、编译、准备、录制、提交与状态发布，用可复用的测试 RHI 命令编码器隔离驱动行为，调用线程累计全局分配与释放均为 0。
- 两个后端的 48 组小图负载通过 CPU、顺序及路径对照，性能 CSV 含 32 组共 1,024 个实测帧。验证和计时均使用同一套 shader 与 RDG 声明。

在已恢复仓库依赖的 x64 VS 开发者 PowerShell 中，从仓库根目录运行以下命令。此机性能配置关闭 NVAPI、mimalloc 和自动优化选项，使用 Release 编译器优化。为复现实验环境，空的隐式 Vulkan 层目录隔离本机失效的第三方 overlay 注册项，显式 Khronos 验证层仍由测试启用。

```powershell
$b = 'build/pixel-local-release'
cmake --preset win-x64-release -B $b -DRADRAY_ENABLE_MIMALLOC=OFF -DRADRAY_ENABLE_PROFILER=OFF -DRADRAY_ENABLE_NVAPI=OFF -DRADRAY_ENABLE_AUTO_OPTIMIZATION=OFF -DRADRAY_BUILD_EXAMPLES=OFF -DRADRAY_BUILD_TESTS=ON -DRADRAY_BUILD_BENCHMARKS=ON
cmake --build $b --target test_radray_gpu_impl test_radray_shader test_radray_runtime test_radray_runtime_allocations bench_rdg_pixel_local
$env:PATH = (Resolve-Path SDKs/radray_dxc/extracted/bin).Path + ';' + $env:PATH
$env:VK_IMPLICIT_LAYER_PATH = (New-Item -ItemType Directory -Force "$b/empty-layers").FullName
$env:RADRAY_TEST_REQUIRED_BACKENDS = 'd3d12,vulkan'
$env:RADRAY_TEST_GPU_VALIDATION = '1'
ctest --test-dir $b -C Release --output-on-failure -R 'PixelLocal.*D3D12'
$env:RADRAY_TEST_GPU_VALIDATION = '0'
ctest --test-dir $b -C Release --output-on-failure -R 'PixelLocal|RDGExecutionTest|RDGPersistentState|RDGTransientPool|RuntimeAllocationsTest|PsoCacheTest|ShaderLib|RenderPassTest|TextureViewTest'
& "$b/_build/Release/bench_rdg_pixel_local.exe" --oit_verify
& "$b/_build/Release/bench_rdg_pixel_local.exe" "--oit_csv=$b/oit-final.csv"
```
