# Luciora 接入 RadRay 后的 NVIDIA Reflex 验收

适用范围：Windows、单窗口、D3D12（NVAPI）和 Vulkan（`VK_NV_low_latency2`）。两个后端分别执行并保存结果。先检查游戏帧循环和限帧，再验证时间戳归属、实际延迟和 PCL Stats。

RadRay 的[实机回归测试](../modules/runtime/tests/test_surface_presenter.cpp)覆盖了模式切换、换链和遥测查询。它只渲染 12 帧，检查计时查询曾返回记录。真实输入时机、有效样本覆盖率和端到端 PC 延迟需要在 Luciora 中验证。

## 1. 准备环境

1. 记录 RadRay 和 Luciora 的提交号。用匹配的头文件和库重新编译宿主，确认运行时加载的是这次构建的产物。记录实际后端、GPU、驱动、系统、显示器刷新率、窗口模式和 Vulkan 扩展修订号。
2. 用支持 Reflex 的 NVIDIA GPU，优先在原问题所用的 RTX 4080 上复测。固定存档、相机路径、分辨率和画质。开始时关闭 VSync、帧生成、游戏限帧和驱动强制限帧，记录 VRR、驱动低延迟与垂直同步覆盖设置。
3. 用带诊断的构建检查调用顺序，用 Release 测性能。逐帧数据先缓冲，采集后写盘。比较两组结果时保持工具、日志和画面设置一致。
4. 只要用过任一 Reflex 档位（含 `ReflexOff`），该原生设备整个生命周期只能向同一窗口呈现，可为此窗口重建交换链。只允许一个 Presenter 控制驱动，不混用其他 NVAPI、Streamline、原生 Vulkan 睡眠或打标逻辑，也不设置显式 Vulkan 提交归属。多窗口呈现时所有窗口均使用 `Disabled`。

## 2. 先验证菜单和帧循环

用 `pacer.IsLowLatencySupported()` 检查设备能力。在支持 Reflex 的设备上，检查恢复默认设置后游戏菜单为 ON。依次切换 `ON → ON + Boost → OFF → ON`，每档稳定运行至少 10 秒。另用调试配置测一次 `Disabled`。在帧间更新 `request.Pacing.LowLatency`，在成功取图后记录 `pacer.GetLowLatencyState()` 和 `pacer.GetEffectiveLowLatencyMode()`。

| 入口 | `LowLatencyMode` | 请求的低延迟 / Boost | 稳态驱动 Sleep 和 Marker | 普通窗口节流 |
| --- | --- | --- | --- | --- |
| 菜单 OFF | `ReflexOff` | 关 / 关 | `Active` 时继续 | `Active` 时停用 |
| 菜单 ON | `Reflex` | 开 / 关 | `Active` 时继续 | `Active` 时停用 |
| 菜单 ON + Boost | `ReflexBoost` | 开 / 开 | `Active` 时继续 | `Active` 时停用 |
| 完全停用，单独做对照 | `Disabled` | 复位 | 停止 | 遵循宿主请求 |

**游戏菜单 OFF 映射到 `ReflexOff`。** 三档切换时保持其他交换链参数不变，应持续 `Active`，交换链无需重建。切换到 `Disabled` 时允许排空、复位和必要的换链。与从未启用 Reflex 的运行结果对照，检查 VSync、窗口节流与游戏限帧行为一致。

### 核对每帧调用顺序

创建 Presenter 后缓存 `auto pacer = presenter->GetPacer()`。模拟、输入和分析线程可持有 [SurfacePacer](../modules/runtime/include/radray/runtime/surface_presenter.h) 副本。每帧把相同的配置快照和逻辑帧号传给渲染线程。帧循环示例（宿主负责处理超时、错误和渲染提交）：

```cpp
const auto id = pacer.NextFrameId();
if (!id) return;
const auto wait = pacer.Wait(request.Pacing, id);
if (wait != SurfacePacingStatus::Ready && wait != SurfacePacingStatus::Skipped) {
    HandleWaitFailure(wait, id);  // 超时续等须沿用 id
    return;
}
pacer.SetMarker(id, gpu::LatencyMarker::SimulationStart);
PollInput();
pacer.SetMarker(id, gpu::LatencyMarker::InputSample);
Simulate();
pacer.SetMarker(id, gpu::LatencyMarker::SimulationEnd);
auto acquired = presenter->AcquireFrame(request, id);
if (!acquired.Frame.HasImage()) return;
pacer.SetMarker(id, gpu::LatencyMarker::RenderSubmitStart);
SubmitGraph(acquired.Frame);
pacer.SetMarker(id, gpu::LatencyMarker::RenderSubmitEnd);
presenter->Present(std::move(acquired.Frame));  // 自动包裹 PresentStart / PresentEnd
```

- 每次独立渲染只分配一个非零、递增的逻辑帧号，包括拖拽重绘。跨线程传递同一个 `id`，不要用帧槽号、交换链图像索引或提交时重新读取的帧号替代。检查真实输入轮询发生在 `Wait()` 之后。
- 三档在 `Active` 时每帧调用一次驱动 Sleep。`TimedOut` 用原 `id` 重试，检查没有重复提交同帧睡眠信号。`Skipped` 可继续建链；记录 `Unsupported` 和 `DeviceLost` 的现场。`WaitTimeoutMs = 0` 只轮询，不启动同步 NVAPI Sleep；非零预算无法中断已启动的 NVAPI Sleep。特殊重绘可直接取图，`AcquireFrame` 不补做驱动 Sleep。
- **保留宿主独立的 PCL Stats 事件。** 驱动 Present 标记由 Presenter 自动发送。取消或未提交的帧不应出现驱动 Present 标记。
- 首次建链、恢复或 Vulkan 换链时，新目标可能错过 `SimulationStart`。此时该目标应丢弃同帧后续驱动标记，包括 `TriggerFlash`。下一完整帧应恢复；检查每个目标的首标记、帧号和 Present 标记次数。

## 3. 两个后端分别执行的测试矩阵

每行都测 OFF、ON、ON + Boost。以下采样长度是项目回归建议：每组预热 200 帧，再采集至少 1,000 个稳定呈现帧；性能比较重复三轮。记录实际 GPU 利用率和 FPS，确认负载符合场景。测 120 FPS 上限时，先确认场景不限帧能稳定超过 120 FPS。

| 场景 | 设置 | 验收重点 |
| --- | --- | --- |
| GPU 满载 | 提高渲染分辨率或画质，关闭 VSync 和限帧 | 比较相同负载下三档的 PCL、FPS 和帧时间分布；ON 相对 OFF 的延迟收益 |
| CPU 瓶颈 | 降低 GPU 负载，关闭 VSync 和限帧 | 检查输入、模拟与提交帧号，记录抖动；单独报告 CPU 瓶颈结果 |
| 宿主限帧 | 游戏上限 120 FPS，`MinimumIntervalUs = 0` | OFF 仍调用 Sleep，游戏上限仍生效；检查无双重等待 |
| 驱动限帧 | 关闭游戏限帧，`MinimumIntervalUs = 8334` | 三档均向驱动传递间隔，帧时间约 8.33 ms；改回 0 后解除上限 |
| VSync | 开启 VSync，关闭额外限帧 | 记录实际同步和呈现模式，检查模式切换、帧时间和重复等待 |

`Wait() == Ready` 只说明等待完成。检查宿主选择限帧器的逻辑，同时核对会话状态、请求间隔和实际 FPS。驱动未接管限帧时，宿主应保留自己的上限。降级时的队列深度限制也不能替代 FPS 上限。

## 4. Vulkan 跨帧归属专项

1. 在同一台机器上复现原来的 120 FPS 场景，保持同一限帧来源。优先对比修复前后两版，并用 D3D12 作参考。单独做一次 API 跟踪，采集性能时关闭跟踪。
2. 普通 RDG 提交的 `VkSubmitInfo::pNext` 中应无 `VkLatencySubmissionPresentIdNV`。低延迟呈现仍须携带取帧时捕获的逻辑 `id`。核对交换链创建标志和实际 `VkPresentIdKHR` / `VkPresentId2KHR` 一致；低延迟扩展 Rev 2 使用 v1，使用 v1 等待时也使用 v1 ID。
3. 包括 Rev 3 在内，所有队列均按 Vulkan 的[隐式帧归属规则](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html#low-latency2-frame-attribution)提交。检查宿主绕过 RDG 的提交路径以及第三方中间件，确认没有设置显式提交 ID。
4. 每帧读取 `pacer.QueryTimings(samples)`，记录返回的 [LatencyTimingSample](../modules/gpu/include/radray/gpu/swap_chain.h)。查询会重复返回历史帧；按运行批次、设备和 `FrameId` 合并，保留完整样本。采集区间结束后继续渲染并查询，等延迟返回的报告到齐或达到预设超时，再统计原区间。

### 数据判定

- 报告覆盖率 = 有非零帧号报告的稳态呈现帧数 / `Active` 下成功呈现的稳态帧数。两者均按帧号去重，分母包含应打标却漏标的帧。单列预热、换链、取消和降级帧数；过滤 `FrameId == 0` 的占位记录。
- 分别统计报告覆盖率、字段缺失数和倒序数。对非零时间戳逐段检查 `DriverStartTimeUs <= DriverEndTimeUs`、`GpuRenderStartTimeUs <= GpuRenderEndTimeUs` 及模拟、提交、呈现各段起止顺序。先比较再做无符号减法。不同阶段可重叠。
- 按 `FrameId` 对齐输入、提交、呈现和报告。结合跟踪核对 GPU 工作是否对应本帧，检查原问题中的 Driver 倒序和稳定多算一帧（120 FPS 时约 8.33 ms）是否消失。单看平均值无法判定帧归属。
- 分组列出缺失 ID，尤其检查 `FrameId % 128 == 0` 的覆盖情况。保留原始帧号和空缺，禁止跳号、插值或填零。若仍有规律性缺失，附驱动版本、后端和复现数据，标为待分析。
- 报告 FPS、帧时间和延迟 P50/P95/P99。可单列 `(GpuRenderEndTimeUs - SimulationStartTimeUs) / 1000`，单位 ms，标明这是模拟开始至 GPU 完成的耗时。PC 延迟使用验证工具给出的 PCL，分开记录。

**通过条件**：两端均能持续取得有效样本，稳态没有重复或缺失的必需驱动标记，非零时间戳无段内倒序，Vulkan 无可复现的跨帧错配。只有占位记录或无法判定归属时，保留为未验证，附上原始数据。

## 5. NVIDIA 工具验收与跨厂商 PCL

参考 NVIDIA [Reflex QA Checklist](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideReflex.md#80-nvidia-reflex-qa-checklist) 和 [Reflex SDK](https://github.com/NVIDIA-RTX/Reflex)。RadRay 使用原生后端。下列步骤核对游戏可观测行为，工具路径和支持范围以所用版本为准。

1. 在测试机安装 FrameView SDK 并重启。在验证工具目录以管理员身份运行 `ReflexTestSetup.bat`。按工具要求使用独占全屏、关闭 VSync、避免混合显卡模式。若不支持某种显示模式或后端，记录限制和替代证据。
2. 恢复游戏默认设置，核对 UI 和 Verification HUD。切换三档，每档确认 HUD 模式匹配、`App_Called_Sleep = 1`，OFF 下时间戳也持续更新。D3D12 可辅助记录 `NvAPI_D3D_GetSleepStatus` 的 `bUseGameSleep`、`bLowLatencyMode`、`bCplVsyncOn`；Vulkan 无对应回读接口。`GetEffectiveLowLatencyMode()` 反映运行时配置，驱动覆盖需另查。
3. 关闭帧生成，分别在 ON 和 ON + Boost 下按 `Alt+T` 运行 ReflexTest，每轮约 5 分钟。每轮单独保存 `ReflexTestResults.txt`。检查 PCL 非零、报告无警告，按 NVIDIA 清单检查 ON 档 FPS 损失是否超过 4%。Boost 单列；若产品支持帧生成，另测开启场景。
4. 验证左键单击触发一次 Flash Indicator，HUD 计数增加 1。运行 `capturePclEtw.bat` 采集 PCL 事件；打开按键绑定界面，确认不会自动绑定 F13。结束或中止测试后退出工具并运行 `ReflexTestCleanUp.bat` 恢复环境。
5. 在 AMD 或 Intel 设备验证：隐藏或禁用 Reflex 设置，Luciora 仍分配逻辑帧号并上报 PCL Stats。用 `PrintPCL.exe` 配合 `Alt+T` 确认游戏运行时 PCL 非零。检查 PCL 初始化和事件发送不依赖 `IsLowLatencySupported()` 或 `Active` 状态。

## 6. 降级与稳定性

- **无扩展或模式被拒绝**：确认进入 `Fallback`，`GetEffectiveLowLatencyMode()` 为 `Disabled`，不调用驱动 Sleep。请求 `ReflexOff` 时分别检查 `Auto + VSync`、`Enabled + 无 VSync` 和 `Disabled`，窗口节流应遵循原请求。请求 ON 或 Boost 时，在有准入能力的交换链上检查一帧队列限制，没有重复等待。
- **窗口及生命周期**：每个后端连续运行至少 30 分钟，反复切档、开关限帧和 VSync、Alt+Tab、最小化恢复、拖拽缩放、切换全屏。检查没有死锁、设备丢失、持续资源增长或同一失败配置逐帧重试。恢复后核对首个完整帧的标记和 Sleep。
- **失败定位**：保存出错帧前后的配置、帧号、线程、时间戳、交换链代次、等待和呈现结果。区分宿主没有发起调用、RadRay 处于过渡或降级状态、驱动拒绝调用和工具缺少观测能力。

## 7. 测试报告模板

复制下表到下游测试报告。每行对应一个后端、场景、模式和轮次。结论填写「通过 / 失败 / 未测 / 不适用」，后两项给出原因。未取得的工具结果和缺少硬件的测试保留为未测。

```text
日期 / 测试人：
Luciora 提交 / RadRay 提交 / 构建配置：
系统 / GPU / 驱动 / Vulkan 扩展修订号 / 验证工具版本：
显示模式 / 分辨率 / 刷新率 / VRR / 驱动覆盖设置：
场景与复现步骤 / 预热帧数 / 采集帧数 / 报告等待超时：
```

| 后端 / 场景 / 轮次 | 请求档位 / 会话状态 / HUD 档位 | VSync / 限帧来源 / 间隔 µs | Sleep / 标记异常数 | 报告覆盖率 / 倒序数 | FPS / 帧时间 P50、P95、P99 ms | PCL 结果 | 结论 / 证据链接 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| D3D12 | | | | | | | 未测 |
| Vulkan | | | | | | | 未测 |

| 专项 | 结论 | 原始数据、截图或报告链接 |
| --- | --- | --- |
| Vulkan 120 FPS 帧归属、缺失帧分布 | 未测 | |
| 完全停用、硬件降级、窗口压力测试 | 未测 | |
| ReflexTest ON / Boost、Flash、F13 | 未测 | |
| AMD / Intel PCL Stats | 未测 | |

归档逐帧日志、HUD 截图、工具原始报告和失败复现步骤。分别给出 RadRay 后端、Luciora 帧循环和 NVIDIA 工具三项结论，明确仍待验证的项目。
