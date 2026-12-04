> - 适用: 编写、重写或评审 RadRay 的 GTest 单元测试与 GPU 测试
> - 权威: 本文负责测试的取舍、组织与 TDD 流程；构建与运行命令见 build-test
> - 锚点: `modules/*/tests/`, `modules/gpu_impl/tests/gpu_test_fixture.h`, `cmake/TestShaders.cmake`, `tools/compile_test_shaders.py`

# 编写测试

测试描述模块对外承诺的行为。读测试的人应当能从用例名和断言看出“这个模块做什么”，
而不是“这个实现内部怎样走”。构建、夹具准备与 CTest 命令见[构建与测试](build-test.md#测试)。

仓库 GTest 入口通过 `ScopedProfiler` 管理启停。独立替换全局分配函数的 `test_inline_vector` 有自己的链接边界。模块卸载测试覆盖空载卸载和显式分配后的卸载，着色器客户端测试覆盖 worker 断连与 SPIR-V 导入。

## 测什么

- 公共接口的可观察结果：返回值、输出数据、对象状态、GPU 读回内容。
- 文档写明的错误契约：返回错误、空值或 `false` 的输入。只测接口承诺会拒绝的输入，
  不向接口提交违反前置条件的调用，也不断言 Debug 断言或未定义行为。
- 曾经出过错的边界：空输入、容量增长、对齐、首尾元素、跨后端差异。每个边界一条用例。
- 容易回归的组合：只在两个特性确实相互影响时才写组合用例，不做笛卡尔积。

## 不测什么

- 内部计数、调用次数、调用顺序与缓存命中次数，除非它们就是接口契约。
- 原生 API、驱动、编译器或第三方库本身的行为；例如 DXC 的具体输出字节、validation 消息条数。
- 类型系统已经保证的事，例如对显而易见的类型特征逐个 `static_assert`。
- 日志与错误消息的完整文本；需要时只检查关键字段。
- 只为测试才存在的生产代码字段或开关。观测数据由测试自己的 fake、probe 或 fixture 持有（见 AGENTS 硬规则）。

## 用例形态

- 一条用例只验证一个行为。名称写成 `Suite.行为描述`，例如 `SparseSet.EraseKeepsOtherElementsReachable`。
- 按准备、执行、断言三段书写；断言只覆盖该行为需要的事实。
- 前置失败会让后续断言失去意义时用 `ASSERT_*`，其余用 `EXPECT_*`。
- 优先使用内联的小数据；只有输入本身是文件格式（OBJ、PNG、HLSL）时才放到 `tests/data/`。
- 参数化只用于同一行为在多个后端、类型或格式上成立的情况；参数名应能在测试名里读懂。
- 辅助函数服务于可读性。fixture 和工具代码不应比它支撑的用例更复杂。
- 依赖用 fake 替代，直接实现被依赖的接口并记录测试关心的少量事实；不引入 mock 框架。

## GPU 测试

gpu_impl 测试链接进 `test_radray_gpu_impl`，共用 [gpu_test_fixture.h](../../modules/gpu_impl/tests/gpu_test_fixture.h)：

- 每个后端各实例化一次（参数 `D3D12`、`Vulkan`）。后端未编译、所需 validation 环境不可用或没有可用适配器时跳过；
  `RADRAY_TEST_REQUIRED_BACKENDS=d3d12,vulkan` 把跳过变为失败。
- 设备默认开启原生 validation 与 RHI validation，用例结束时出现 validation 错误即失败。
  `RADRAY_TEST_GPU_VALIDATION=1` 额外开启 GPU-assisted validation。
- 结果以读回内容为准：写入已知图案，提交并等待完成，再逐元素比较。
- 可选能力（例如外部资源、特定格式）先查询；查询不支持时跳过，查询支持后任何失败都是失败。
- shader 使用 `RADRAY_TEST_SHADER_DIR` 下预生成的字节码，运行时不依赖 DXC。

Windows 窗口测试使用独立非活动桌面和 `WS_EX_NOACTIVATE`。验证真实呈现时，分别断言 Acquire、Submit 与最终 Present 的结果，并保留原生状态码。故障注入、遮挡重试和离屏读回各自验证对应行为。Runtime 通过 Vulkan 设备函数表模拟呈现结果，在真实交换链实现上验证取帧、提交回执、跨代退休与取消，真实窗口用例使用逐槽围栏覆盖变尺寸、切换 VSync 与关窗，并验证存活的外部后缓冲视图会阻止 resize 或换链，释放视图后可以重试。[Windows 窗口测试命令](build-test.md#windows-窗口测试)

Linux 上设置 `RADRAY_TEST_REQUIRED_BACKENDS=vulkan`。`LinuxSurfacePresenterTest` 覆盖 Xcb 和 Wayland 的取图取消及跨代提交。`LinuxPresentationTest` 测试 acquire、present 和交换链重建。XCB 与 Wayland 用例使用各自的窗口实现，Xlib 用例同时需要 XCB 窗口实现与 Xlib WSI。`LinuxEventPumpTest` 检查多窗口延迟派发及销毁后的事件。运行窗口用例需要可连接的显示端点。离屏测试和窗口用例的运行命令见 [Linux 构建](build-test.md#linux-x86_64)。

## TDD 流程

新功能与缺陷修复按“红—绿—重构”推进：

1. 先写一条描述目标行为的用例，构建并确认它因为目标行为缺失而失败。
   缺陷修复的第一步是写出能复现缺陷的用例。
2. 写出让这条用例通过的最小实现，不顺带实现尚无用例的行为。
3. 在全部用例保持通过的前提下整理实现和测试代码。
4. 重复以上步骤，直到行为完整。提交前运行所属模块的全部用例。

接口尚未稳定时，先用一两条用例确定调用方式，再补边界与错误路径。
发现现有实现与文档不一致时，先核对源码和用户要求：过时文档按现状修正；已确认的代码缺陷按修复要求编写复现用例。
未实施的目标行为不提前写入 architecture/guide，也不为了通过测试修改断言。
