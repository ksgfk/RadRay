# RadRay

C++20 实时渲染器，D3D12 + Vulkan 后端。格式化与静态检查分别以 `.clang-format`、`.clang-tidy` 为准。

## 硬规则

- `.h` 与 `.cpp` 同名配对；除模板、`constexpr` 与 `= default` 成员外，普通函数与访问器定义在 `.cpp`（含显式/隐式 `inline`）。偏离命名或配对须先征得用户同意。
- 头文件须自包含（`#pragma once`），遵循 Google C++ Style Guide 前置声明规则；保留 CMake `PRIVATE` 第三方依赖的私有可见性。
- C++ 平台与编译器宏以 `radray/platform.h` 为唯一门控；`<windows.h>` 仅通过 `radray/win32_headers.h` 引入且须排在所有 Windows/DirectX SDK 头之前，Win32 字符串/窗口 API 显式调用 `*W` 后缀版本。
- 普通 STL 容器用 `radray/types.h` 别名，PMR 直接用 `std::pmr`；协程用 `radray/coroutine.h` 别名（禁用 `exec::`/`stdexec::`）；整数边界用 `std::numeric_limits`。
- 可空指针用 `Nullable<T>`，裸指针表示非空；Debug 判断用 `RADRAY_IS_DEBUG`；格式化用 `fmt`；标志枚举用 `enum_flags.h`。
- 性能插桩只用 `radray/profiler.h` 宏，不直接 include `tracy/*`（仅 `gpu_impl` GPU 时间戳例外）。
- 不重命名已有枚举成员（供 `magic_enum` 与序列化消费）。
- 新增全局变量、全局/函数内 `static` 共享状态，或新增 `try`/`catch`/`throw` 前须先征得用户同意；不为保 `noexcept` 加捕获，不用 `catch (...)` 吞错误。
- 不为测试在生产代码添加仅供测试使用的字段或观测状态。
- 不编辑 `third_party/` 与 `SDKs/`；依赖恢复、构建与主工程 `find_package` 分三阶段手动执行，不自动拉取；安装只导出 RadRay 自身。
- 链入动态库的宿主在加载器锁外启停 profiler，销毁借用资源后再卸载；运行时着色器编译的 worker 随宿主部署。
- HLSL include 以 `shaderlib/` 为根使用 `<...>`；`.hlsl` 通过 `[shader("...")]` 声明 entry，`.hlsli` 带 include guard；`shaderlib/core/platform.hlsli` 为唯一 target gate，`VK_BINDING(binding, set)` 直接写数字。
- 测试放 `modules/<module>/tests/`，用 `gtest_discover_tests` 注册，同模块合入单 exe（需独占进程映像的例外）；正确性用 GTest，性能用 Google Benchmark。
- `ctest -R` 匹配 gtest suite 而非 CMake target；构建完成后再跑测试，不并发执行。
