> - 适用: 理解与实施 RadRay 面向动态可卸载宿主、进程隔离着色器编译、DXC 内置 SPIR-V 导入及跨平台 WSI/同步收敛的全局工程计划
> - 权威: 经用户要求保存的设计与实施计划，归档时尚未修改源码，不作为当前契约；当前已实现行为见 [全局地图](../architecture/overview.md)、[Core 基础设施](../architecture/core-facilities.md)、[RHI 与后端](../architecture/render-rhi.md)、[Shader pipeline](../architecture/shader-pipeline.md) 与 [构建与测试](../guide/build-test.md)
> - 锚点: `CMakeLists.txt`, `CMakePresets.json`, `cmake/Options.cmake`, `cmake/Dependencies.cmake`, `cmake/DependencyCatalog.json`, `cmake/RuntimeLibrary.cmake`, `cmake/dependencies/CMakeLists.txt`, `tools/build_third_party.py`, `tools/CMakeLists.txt`, `modules/core/CMakeLists.txt`, `modules/core/include/radray/memory.h`, `modules/core/include/radray/profiler.h`, `modules/core/include/radray/file.h`, `modules/core/include/radray/text_encoding.h`, `modules/core/tests/test_memory_override.cpp`, `modules/gpu/include/radray/gpu/types.h`, `modules/gpu_impl/CMakeLists.txt`, `modules/gpu_impl/src/rhi_validation.cpp`, `modules/gpu_impl/src/d3d12/d3d12_impl.cpp`, `modules/gpu_impl/src/vk/vulkan_wsi.cpp`, `modules/gpu_impl/src/vk/vulkan_impl.cpp`, `modules/shader/CMakeLists.txt`, `modules/shader/include/radray/shader/client.h`, `modules/shader/include/radray/shader/shader_compiler_contract.h`, `modules/shader/src/client.cpp`

# 嵌入式宿主支持、子进程着色器编译与跨平台 RHI 收敛计划

## 状态、基线与范围

- 记录日期：`2026-12-01`
- 基线提交：`develop` 分支 `0f803618`（`0f803618e934ffa7c591c6874adc10d921fccffa`）
- 当前状态：**全部架构取舍与接口契约已与用户逐项确认定稿，归档时尚未修改源码**；待按本计划完成 `radray_dxc` 工具链升级与本仓实施并通过 Windows + Linux 双端验证后，同步更新 `AGENTS.md`、`docs/architecture/` 与 `docs/guide/` 对应当前事实文档。
- 核心工程目标：
  1. **统一可嵌入、可动态卸载的构建与内存/剖析生命周期**：全仓第三方包与静态目标统一收敛为无全局分配器劫持（`MI_OVERRIDE=OFF`）的静态 `mimalloc` + 系统动态运行库（Windows `/MD` + `/MDd`，移除冗余 `-staticcrt` 三元组；Linux 全量 `-fPIC`、GCC `-fno-gnu-unique`、`MI_TLS_MODEL=LOCAL_DYNAMIC`），由 `RadRay::core` 在被链接入动态共享库（`.dll`/`.so`/`.dylib`）时自动开启 `mi_option_destroy_on_exit` 释放预留 `page_map` 与 Arena，并通过加载器锁外的显式全局函数管理 `Tracy` 启停；
  2. **着色器编译器全进程隔离（`radray_shader_worker`）**：新增独立工具进程承载 `dxcompiler` 动态加载与编译执行，`RadRay::shader::Client` 改走长驻匿名管道子进程通信，彻底根绝进程内加载 LLVM 编译器带来的信号处理器覆盖、ELF `STB_GNU_UNIQUE` 无法卸载及宿主地址空间驻留膨胀；
  3. **升级 `radray_dxc`（ABI 6）内置预编译 SPIR-V 导入并复用布局合并管线**：在编译器 fork 内直接调用内置 `SPIRV-Tools`（`Validator` + `opt::IRContext`）提取通用类型树与资源接口，100% 复用现有多阶段合并与 Schema 10 `WireMetadataEnvelope` 序列化管线，使外部预编译 SPIR-V 与 HLSL 编译产物在 `ReflectShaderFamily` 中完全同构；
  4. **补齐 Xlib WSI 表面支持与统一跨平台 `SwapChain` 可见性状态机**：在保留 `NativeSurfaceType::X11`（XCB）与编译期协议开关的前提下新增 `NativeSurfaceType::Xlib`，并在 `SwapChain` 层引入 `SetPresentable(bool)` 与 Vulkan 零尺寸/隐藏恢复内聚状态机，对齐 Win32、XCB、Xlib、Wayland 呈现状态转换；
  5. **补齐主机端 `Fence::Signal` 与 `RadRay::core` 宿主基础原语**：在 RHI `Fence` 暴露跨后端主机侧时间线信号，并在 `core` 补齐 UTF-8 路径互转、当前模块路径定位与跨平台线程命名。

---

## 一、重构前基线快照与问题诊断（基线 `0f803618`）

后续实施将移除 `-staticcrt` 三元组预设与 `radray_load_mimalloc_early`，改写 `test_memory_override.cpp` 与 `RadRay::shader::Client` 进程内动态库加载逻辑。重构前的基线代码可通过以下命令查阅：

```bash
git show 0f803618:cmake/DependencyCatalog.json
git show 0f803618:cmake/RuntimeLibrary.cmake
git show 0f803618:cmake/dependencies/CMakeLists.txt
git show 0f803618:CMakePresets.json
git show 0f803618:tools/build_third_party.py
git show 0f803618:modules/core/tests/test_memory_override.cpp
git show 0f803618:modules/shader/include/radray/shader/client.h
git show 0f803618:modules/shader/src/client.cpp
git show 0f803618:modules/gpu_impl/src/vk/vulkan_wsi.cpp
git show 0f803618:modules/gpu_impl/src/vk/vulkan_impl.cpp
```

### 1.1 独立进程假设导致的动态库宿主兼容障碍

1. **分配器全局符号劫持、静态 TLS 与 Windows CRT 分裂**：
   - `DependencyCatalog.json` 默认启用 `mimalloc` 的 `MI_OVERRIDE=ON`，Windows 动态 CRT 下额外构建 `mimalloc.dll` + `mimalloc-redirect` 并依赖可执行文件导入表排序（`radray_load_mimalloc_early`），而静态 CRT（`-staticcrt`）因 `mimalloc` 静态重定向限制被迫在 Debug 下也锁死 `/MT`（无法使用 `/MTd` 调试运行库）。
   - Linux 下 `build_third_party.py` 构建的静态依赖未开启 `CMAKE_POSITION_INDEPENDENT_CODE=ON`、GCC 未传 `-fno-gnu-unique`、`mimalloc` 默认使用 `initial-exec` TLS 且未开启退出销毁。当下游把 `RadRay::*` 静态链入需要 `dlopen` / `dlclose` 的共享库时，既无法通过 PIC 重定位链接，也会因 `STB_GNU_UNIQUE` 符号导致模块被 glibc 永久钉死在进程中，或每次卸载泄漏保留的 1 GiB Arena 虚拟地址空间。
2. **Profiler 静态生命周期与 Loader Lock 冲突**：
   - `Tracy` 默认未开启 `TRACY_MANUAL_LIFETIME=ON`，在动态库加载/卸载期间若触发静态构造或析构，容易与 Windows `DllMain` Loader Lock 或线程退出次序发生死锁；且 `RadRay::core` 未在 `<radray/profiler.h>` 封装启停函数，迫使外部宿主直接包含并调用底层 `tracy::*` 符号。

### 1.2 进程内加载 `dxcompiler` 的副作用与外部 SPIR-V 反射缺口

1. **进程内编译器污染宿主运行环境**：
   - `RadRay::shader::Client` 在调用进程内直接 `dlopen` / `LoadLibrary` 加载 `dxcompiler`。Linux 下编译器内部 LLVM 初始化路径会调用 `sigaction` 注册进程级崩溃信号处理器（覆盖宿主原本依赖的 `SIGSEGV` / `SIGBUS` 处理器），且 `libdxcompiler.so` 含 `STB_GNU_UNIQUE` 符号无法在编译结束后卸载，长期占用宿主虚拟内存。
2. **外部预编译 SPIR-V 无法复用 Schema 10 反射与家族合并管线**：
   - 当前 `radray_dxc`（ABI 5）仅支持从 HLSL 源码编译生成 Schema 10 `WireMetadataEnvelope`。当外部管线持有合法 Vulkan 1.2 预编译 SPIR-V 阶段字节码并希望与 HLSL 编译出的 DXIL 车道合并为同一 `ShaderFamilyLayoutDesc` 时，缺少从 SPIR-V 阶段直接生成同构 Schema 10 产物的编译器入口。

### 1.3 WSI 表面协议覆盖不全与交换链可见性状态分裂

1. **X11 仅支持 XCB，缺少 Xlib 直连接口**：
   - `NativeSurfaceType::X11` 仅接收 `xcb_connection_t*`（`VK_KHR_xcb_surface`）。大量跨平台窗口工具包在 X11 会话下仅暴露 Xlib `Display*` 与 `Window`，调用方不得不自行额外动态加载 `libX11-xcb.so.1` 做连接转换。
2. **D3D12 与 Vulkan（Win32 / X11 / Wayland）对不可呈现窗口的状态转换不一致**：
   - `SwapChainD3D12` 在 `AcquireNext` / `Present` 内部检查了 `IsWindow` / `IsIconic` / `IsWindowVisible` 并返回 `RetryLater`，但 `SwapChainVulkan` 未对 Win32 最小化/`0x0` 客户区或 `currentExtent == {0, 0}` 做对等拦截；且在 Wayland 下窗口隐藏（unmapped）后 RHI 无法从 `wl_surface*` 反查可见性，`FIFO` 呈现会挂起等待永不到来的帧回调，恢复显示时的重建时机也没有收口在 `SwapChain` 内部。
3. **缺少主机侧 `Fence::Signal` 与模块级路径/线程基础函数**：
   - `radray::gpu::Fence` 仅支持等待与查询完成值，缺少 D3D12 `ID3D12Fence::Signal` 与 Vulkan `vkSignalSemaphore` 原生均支持的主机端信号接口；`RadRay::core` 仅有 `GetExecutableDirectory()`，在动态库宿主场景下无法定位当前共享库自身所在目录，也缺少统一的 UTF-8 `std::filesystem::path` 互转与线程命名接口。

---

## 二、经对齐确认的架构决策与备选取舍

### 2.1 确认决策总表

| 编号 | 决策主题 | 确认方案 |
|---|---|---|
| **D1** | **`mimalloc` 模式与 Windows CRT / 三元组** | 全仓统一设置 `MI_OVERRIDE=OFF`、`MI_BUILD_SHARED=OFF`、`MI_BUILD_STATIC=ON`、`MI_WIN_REDIRECT=OFF`（自有 `radray::Malloc`、`HeapMemoryResource` 与 `mi_stl_allocator` 容器继续走 `mimalloc`，不再劫持全局 `malloc`/`operator new`）。Windows 全面采用动态运行库（Debug `/MDd`、Release `/MD`），**彻底移除 `windows-x64-*-staticcrt` 三元组、预设及 `radray_load_mimalloc_early`**；Linux 静态依赖与 `RadRay::*` 目标统一开启 `-fPIC`、GCC `-fno-gnu-unique` 与 `MI_TLS_MODEL=LOCAL_DYNAMIC`。 |
| **D2** | **Profiler 显式启停与动态库分配器自动回收契约** | `Tracy` 依赖统一开启 `TRACY_MANUAL_LIFETIME=ON`（自动启用 `TRACY_DELAYED_INIT`）。因 Win32 `DllMain` 持有 Loader Lock 禁止在其中启停线程，不在库内隐式挂接 `DllMain` 启停 Profiler，而是在 `<radray/profiler.h>` 暴露 `StartupProfiler()` / `ShutdownProfiler()` / `IsProfilerStarted()` 由链接方在普通运行期入口显式调用；而 `mimalloc` 因在 `LoadLibrary`/`dlopen` 瞬间即预留 2 GiB `page_map` 且选项设置无锁无线程，直接在 `RadRay::core`（`memory.cpp` + `SHARED_LIBRARY`/`MODULE_LIBRARY` 链接接口）内检测自身位于动态库时自动调用 `mi_option_enable(mi_option_destroy_on_exit)`，无需下游暴露或调用额外开关即可保证任意加载/卸载路径（含未调用业务初始化即卸载）100% 释放地址空间。 |
| **D3** | **子进程隔离着色器编译载体** | 在 RadRay 仓库内构建独立轻量可执行文件 **`radray_shader_worker`**（由它子进程内 `DynamicLibrary` 加载 `dxcompiler`）；`RadRay::shader::Client` 接收 worker 可执行文件路径（及可选编译器库路径），维持与 `Client` 同寿命的长驻匿名管道子进程（Windows 绑定 `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` 防孤儿进程），宿主进程零加载 `dxcompiler`。 |
| **D4** | **`radray_dxc` ABI 6 预编译 SPIR-V 导入** | 升级 `dxcapi_radrayext.h` 至 `kRadRayDxcAbiVersion = 6`（保持 Schema 10 `WireMetadataEnvelope` 不变）。在 `dxc` fork 内直接复用其内置 `SPIRV-Tools`（`spvtools::Validator` + `spvtools::opt::IRContext`）提取通用递归类型树、资源绑定（`CBuffer`/`PushConstant` 优先取 Block 类型名回退变量名）、PushConstant 与顶点输入（默认 `"TEXCOORD"` + `Location`，支持可选传入 location 语义映射），100% 复用编译器现有多阶段合并与 Schema 10 序列化函数输出标准 `SpirvShaderArtifact`。 |
| **D5** | **WSI `Xlib` 扩展与交换链状态机** | 遵守枚举不重命名规则保留 `NativeSurfaceType::X11`（XCB），新增 `NativeSurfaceType::Xlib`（`Display*` + `Window`，`VK_KHR_xlib_surface`），保留 `RADRAY_ENABLE_X11` / `RADRAY_ENABLE_WAYLAND` 编译期开关（`RADRAY_ENABLE_X11=ON` 同时覆盖 XCB 与 Xlib）。`radray::gpu::SwapChain` 新增 `SetPresentable(bool)`，`SwapChainVulkan` 内聚 `0x0` 尺寸保护、Win32 窗口可呈现检查及 Wayland 隐藏恢复 `RequireRecreate` 状态转换。 |
| **D6** | **主机侧 `Fence::Signal` 与 `core` 原语** | `radray::gpu::Fence` 新增 `bool Signal(uint64_t value) noexcept`（覆盖 D3D12 与 Vulkan 1.2 Timeline Semaphore 含软件光栅驱动）；`RadRay::core` 新增 `Utf8ToPath` / `PathToUtf8`、`GetCurrentModulePath` / `GetCurrentModuleDirectory` 与 `SetCurrentThreadName`。 |

### 2.2 已评估并排除的备选方案

1. **新增独立的 `*-embedded` 三元组后缀（未采纳）**：
   - 排除原因：确认放弃 `MI_OVERRIDE=ON` 全局劫持并统一回 `/MD` + `/MDd` 后，同一套常规三元组（`windows-x64-msvc`、`windows-x64-clangcl`、`linux-x64-gcc`、`linux-x64-clang`、`macos-arm64-appleclang`）已天然同时满足独立可执行程序与可动态卸载共享库的全部链接要求，无需让构建矩阵翻倍。
2. **在 Win32 `DllMain` 中自动启停 `Tracy` Profiler（未采纳）**：
   - 排除原因：`tracy::StartupProfiler()` 会创建工作线程并初始化套接字，`ShutdownProfiler()` 会阻塞 `join` 后台线程；在 `DllMain`（持有 OS Loader Lock）中执行会导致死锁。改为提供 `radray::StartupProfiler()` / `ShutdownProfiler()` 显式全局函数由宿主在加载器锁外调用最安全且跨平台一致。
3. **继续在宿主进程内加载 `dxcompiler` 并用线程级 `seccomp` 屏蔽 `rt_sigaction`（未采纳）**：
   - 排除原因：受沙箱/容器内核策略限制大，无法解决 `libdxcompiler.so` 含 `STB_GNU_UNIQUE` 无法卸载及 LLVM 内存驻留问题；子进程 `radray_shader_worker` 从根源实现地址空间、信号处理器与崩溃隔离。
4. **在 `RadRay::shader` 额外引入第三方反射库手工拼装 `ShaderFamilyLayoutDesc`（未采纳）**：
   - 排除原因：会产生独立于 Schema 10 的第二套布局构造路径；直接在 `radray_dxc` fork 内复用已内置的 `SPIRV-Tools` `IRContext` 与现有 Schema 10 多阶段序列化管线，无需新增仓库外部依赖即可保证产物格式与哈希规则严格单一。

---

## 三、分模块详细设计契约

### 3.1 构建系统、三元组收敛与依赖配置（`cmake/`、`tools/build_third_party.py`、`CMakePresets.json`）

1. **精简三元组与 CRT 规则**：
   - `tools/build_third_party.py`、`cmake/Dependencies.cmake`、`cmake/RuntimeLibrary.cmake` 与 `CMakePresets.json` 移除 `windows-x64-msvc-staticcrt`、`windows-x64-clangcl-staticcrt` 及全部 `*-staticcrt` 预设；全仓正式三元组收敛为 5 个：
     - `windows-x64-msvc`、`windows-x64-clangcl`（统一校验 `CMAKE_MSVC_RUNTIME_LIBRARY` 为 `MultiThreaded$<$<CONFIG:Debug>:Debug>DLL` 或对应单配置 `MultiThreadedDebugDLL` / `MultiThreadedDLL`）；
     - `linux-x64-gcc`、`linux-x64-clang`；
     - `macos-arm64-appleclang`。
   - 移除 `RuntimeLibrary.cmake` 中的 `radray_load_mimalloc_early`、动态 `mimalloc` 目标分支以及 `CMakePresets.json` 中拼接 `SDKs/mimalloc/.../bin` 的 `PATH` 注入；因关闭全局 `malloc`/`free` 劫持后所有自有分配均显式引用 `mi_*` 符号，`radray_get_mimalloc_linkage` 在全平台直接链接 `mimalloc-static`（无需 `WHOLE_ARCHIVE`，并通过隐藏可见性避免向共享库动态符号表泄露 `mi_*` 导出）。
2. **PIC、零 `STB_GNU_UNIQUE` 与第三方包选项**：
   - `cmake/dependencies/CMakeLists.txt` 与 `cmake/Utility.cmake`（`radray_default_compile_flags`）：
     - 非 Windows 平台统一开启 `CMAKE_POSITION_INDEPENDENT_CODE=ON`；
     - 当编译器为 GNU（`CMAKE_C_COMPILER_ID STREQUAL "GNU"` / `CMAKE_CXX_COMPILER_ID STREQUAL "GNU"`）时，统一追加 `-fno-gnu-unique`，确保第三方 `.a` 与 `RadRay::*` `.a` 均不含 `STB_GNU_UNIQUE` 符号。
   - `cmake/DependencyCatalog.json`：
     - `mimalloc` 选项更新为 `"MI_BUILD_OBJECT": "OFF"`, `"MI_BUILD_SHARED": "OFF"`, `"MI_BUILD_STATIC": "ON"`, `"MI_BUILD_TESTS": "OFF"`, `"MI_XMALLOC": "ON"`, `"MI_OVERRIDE": "OFF"`, `"MI_WIN_REDIRECT": "OFF"`, `"MI_OPT_ARCH": "OFF"`, `"MI_INSTALL_TOPLEVEL": "ON"`，并在 Linux/POSIX 下传入 `"MI_TLS_MODEL": "LOCAL_DYNAMIC"`；
     - `tracy` 选项新增 `"TRACY_MANUAL_LIFETIME": "ON"`（Tracy v0.15.0 内部 `TracyMangle.hpp` 自动启用 `TRACY_DELAYED_INIT`）。

### 3.2 `RadRay::core` 内存、Profiler 显式启停与宿主基础原语（`modules/core`）

1. **动态库分配器卸载自动回收与单测更新**：
   - 因 `mimalloc` v3 在 `LoadLibrary` / `dlopen` 加载瞬间即通过 `_mi_auto_process_init()` 预留 2 GiB `_mi_page_map`（早于任何业务初始化调用），若仅靠外部手动开关，在未执行业务初始化即卸载的分支下仍会残留虚拟地址空间；因此在 `modules/core/src/memory.cpp`（配合 `radraycore` 对 `SHARED_LIBRARY;MODULE_LIBRARY` 目标的 `INTERFACE` 符号保活链接项 `/INCLUDE:` / `-Wl,-u,`）注册模块级初始化回调（Windows `.CRT$XIB` 常量函数表项检测当前模块含 `IMAGE_FILE_DLL` 特征，POSIX `__attribute__((constructor))` 检测自身位于共享库），在 `RADRAY_ENABLE_MIMALLOC` 下自动调用无锁无分配的 `mi_option_enable(mi_option_destroy_on_exit)`，无需在 `<radray/memory.h>` 额外暴露手动开关，即可确保任何链接 `RadRay::core` 的动态库在 `FreeLibrary` / `dlclose` 时自动释放 2 GiB `page_map` 与全部 OS Arena（独立可执行程序保持默认退出快轨）。
   - 更新 `modules/core/tests/test_memory_override.cpp`（重命名测试套件聚焦非劫持契约）：验证 `radray::Malloc`、`radray::AlignedAlloc`、`radray::HeapMemoryResource` 以及 `radray::vector` / `radray::string` 分配位于 `mimalloc` 堆（`mi_any_heap_contains == true`），同时验证标准 `std::malloc` 与全局 `::operator new` 未被劫持（`mi_any_heap_contains == false`）。
2. **Profiler 显式生命周期接口**：
   - `<radray/profiler.h>` 新增对应的 `src/profiler.cpp`（严格遵守 `.h`/`.cpp` 一一对应与非内联实现外置规则），声明并实现：
     - `void StartupProfiler() noexcept;`
     - `void ShutdownProfiler() noexcept;`
     - `bool IsProfilerStarted() noexcept;`
   - 当未定义 `RADRAY_ENABLE_PROFILER` 时为空操作 / 返回 `false`；启用时在 `profiler.cpp` 内调用 `tracy::StartupProfiler()` / `tracy::ShutdownProfiler()` / `___tracy_profiler_started()`，并同步更新本仓独立可执行文件（测试 `main`、基准与 `examples`）在进程入口/出口成对调用（或提供 `ScopedProfiler` RAII 封装）。调用方契约明确注明：**严禁在 Windows `DllMain` 或持有加载器锁的回调内调用**。
3. **UTF-8 路径、模块自身定位与线程命名**：
   - `<radray/file.h>` / `src/file.cpp` 新增：
     - `std::optional<std::filesystem::path> Utf8ToPath(std::string_view utf8Text) noexcept;`（拒绝含 `'\0'` 或非法 UTF-8 序列；Windows 经 `ToWideChar` 构造 `std::filesystem::path`，POSIX 直接从校验后的 UTF-8 构造，杜绝 Windows ANSI 代码页污染）；
     - `std::optional<string> PathToUtf8(const std::filesystem::path& path) noexcept;`（Windows 经 `ToMultiByte(path.native())`，POSIX 校验 `IsValidUtf8(path.native())`）；
     - `std::filesystem::path GetCurrentModulePath() noexcept;` 与 `std::filesystem::path GetCurrentModuleDirectory() noexcept;`（Windows 使用 `GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, ...)` + 扩容 `GetModuleFileNameW`；POSIX 使用 `dladdr` 读取 `dli_fname` 并规范化）。
   - 新增 `<radray/thread.h>` / `src/thread.cpp`：
     - `void SetCurrentThreadName(std::string_view name) noexcept;`（Windows 调用 `SetThreadDescription`；Linux 截断至 15 字节加 `'\0'` 调用 `pthread_setname_np(pthread_self(), ...)`；Apple 调用 `pthread_setname_np(const char*)`）。

### 3.3 `radray_dxc` ABI 6 预编译 SPIR-V 导入与 `radray_shader_worker` 子进程编译（`modules/shader`、`tools/`）

1. **`radray_dxc` 工具链升级契约（ABI 6，Schema 10 产物不变）**：
   - 更新 `dxcapi_radrayext.h`：
     - `kRadRayDxcAbiVersion` 升至 `6`（`kRadRayDxcMetadataSchemaVersion = 10` 保持不变）；
     - 新增预编译 SPIR-V 导入请求 wire 魔数 `kRadRayDxcSpirvImportWireMagic = 0x56505352u`（`"RSPV"`）与 `kRadRayDxcSpirvImportWireSchemaVersion = 1`；
     - `IRadRayDxcCompiler` 新增虚方法：
       ```cpp
       virtual HRESULT STDMETHODCALLTYPE ImportSpirv(
           _In_ RadRayDxcBlobView request,
           _COM_Outptr_ IRadRayDxcResult **result) = 0;
       ```
   - `dxc` fork 内部实现路径：
     - **阶段校验与解析（零手写 SPIR-V 解码器）**：直接调用 DXC 源码树已内置的 `SPIRV-Tools`：先以 `spvtools::Validator`（`SPV_ENV_VULKAN_1_2`）校验每个输入 stage 的 SPIR-V 字节码，显式拒绝任何声明 `SPV_GOOGLE_*` 非标准扩展或非法执行模型的模块；再调用 `spvtools::opt::BuildModule` 构建 `IRContext`，通过其 `module()`、`get_type_mgr()`、`get_decoration_mgr()` 与 `get_def_use_mgr()` 遍历指定（或唯一）入口点静态可达的接口变量；
     - **通用类型与资源映射**：
       - 递归提取 `Uniform`（`CBuffer`）、`StorageBuffer`（只读 `RawBuffer`/`StructuredBuffer` 与可写 `RWRawBuffer`/`RWStructuredBuffer`）、`UniformConstant`（`Texture`、`RWTexture`、`Sampler`、`TypedBuffer`、`RWTypedBuffer`）及 `PushConstant`，完整支持嵌套 `Struct`、`Array`（含 `ArrayStride`）、`Matrix`（含 `RowMajor`/`ColMajor` 与 `MatrixStride`）、`Vector`、`Scalar`；
       - 命名对齐规则：为确保与 HLSL `cbuffer Name` / `ConstantBuffer<Name>` 编译出的 DXIL 车道在 `ReflectShaderFamily` 中同名合并，`CBuffer` 与 `PushConstant` 优先采用 Block 结构体 `OpName`（非空时），若结构体匿名再回退至变量 `OpName`；其余纹理、采样器、缓冲绑定采用变量 `OpName`（缺失名称报错返回诊断）；
       - 顶点阶段输入（`Input` storage class，过滤 `BuiltIn`）：读取 `Location`、标量类型与向量维数；若请求携带可选的 `location -> {semantic, semanticIndex}` 映射表则采用映射值，否则默认生成 `Semantic = "TEXCOORD"`、`SemanticIndex = Location`；
     - **复用编译器既有合并与 Schema 10 写出**：将各 stage 提取出的中间接口结构直接送入 `radray_dxc` 现有的多阶段布局合并器、类型去重表、Schema 10 记录编码器与规范哈希计算器，产出标准 `RadRayDxcLaneView`（`Target = RadRayDxcTarget::SPIRV`，`Metadata` 为完整的 Schema 10 `WireMetadataEnvelope`，`Bytecode` 为拼接后的 stage 字节码）。
   - 更新 `project_manifest.json` 中 Windows / Linux `radray_dxc` 新版本包 URL 与 SHA-256 校验值。

2. **独立编译工作进程 `radray_shader_worker`（`tools/shader_worker/`）**：
   - 在 `cmake/Options.cmake` 新增 `cmake_dependent_option(RADRAY_BUILD_SHADER_WORKER "Build out-of-process shader compiler worker" ON "RADRAY_BUILD_SHADER" OFF)`，并在 `tools/CMakeLists.txt` 注册 `radray_shader_worker`。
   - 职责与协议：
     - 启动参数接收 `--compiler-library <path>`（未指定时默认从 `GetCurrentModuleDirectory()` 或系统默认路径按 `DynamicLibrary("dxcompiler")` 加载）；将标准输入/输出设为二进制模式；
     - 采用定长帧头 `[uint32_t op, uint32_t payloadByteSize]` + `payload` 的请求/响应循环（上限校验防畸形长度分配），支持四类操作：`QueryAbi`、`DiscoverContract`、`CompileVariant`（附带 UTF-8 include 路径列表）、`ImportSpirv`；
     - 每次调用把 `IRadRayDxcResult` 的状态码、诊断列表、契约字节或各 Target Lane 的 `Bytecode`/`Metadata` 编码回写 `stdout` 并 `fflush`；父进程关闭 `stdin`（读到 EOF）时立即有序释放 COM 实例并退出进程。

3. **`RadRay::shader::Client` 进程外通信改造（`modules/shader`）**：
   - 升级 `Client` 构造配置：
     ```cpp
     struct ClientOptions {
         std::filesystem::path WorkerExecutablePath{};   // 为空时默认定位 GetCurrentModuleDirectory() 下的 radray_shader_worker
         std::filesystem::path CompilerLibraryPath{};    // 可选，透传给 worker 的 --compiler-library
     };
     ```
     保留兼容的字符串路径便捷构造，内部统一解析为 `ClientOptions`（不再在调用进程内持有 `DynamicLibrary _compilerLibrary`）。
   - 进程寿命与异常安全：
     - 构造时拉起 `radray_shader_worker` 并执行一次 `QueryAbi` 握手缓存 `_toolchainIdentity`；若可执行文件缺失、编译器库不可用或 ABI 不匹配，`IsAvailable()` 返回 `false`；
     - Windows 使用 `CreatePipe`（仅子端句柄可继承）+ `CreateProcessW`（`CREATE_NO_WINDOW`）并绑定匿名 Job Object（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`）；POSIX 使用 `pipe` / `pipe2(O_CLOEXEC)` + `posix_spawn`（或 `fork`+`execv`，屏蔽 `SIGPIPE` 以防写断开管道触发宿主信号）；
     - 内部以互斥锁串行化同实例管道读写，整包连续编译复用同一驻留 worker；若子进程中途崩溃（管道 EOF / 读写失败），标记会话失效并返回带明确上下文的失败 `DiagnosticResult`，绝不影响宿主进程；析构时关闭写端管道、等待退出（超时则终止回收）并关闭全部系统句柄。
   - 新增公共 API：
     - 在 `<radray/shader/shader_compiler_contract.h>` 定义 `SpirvStageInput`、`SpirvVertexSemanticMapping`、`SpirvImportRequest` 及请求编码函数 `EncodeSpirvImportRequest`；
     - 在 `<radray/shader/client.h>` 新增 `DiagnosticResult<CompileTargetLane> ImportSpirv(const SpirvImportRequest& request) const;`。

### 3.4 Vulkan WSI `Xlib` 扩展与 `SwapChain` 可见性状态机（`modules/gpu`、`modules/gpu_impl`）

1. **新增 `NativeSurfaceType::Xlib`（保持 `X11` 枚举兼容）**：
   - `<radray/gpu/types.h>`：保留现有枚举成员名称与顺序不变，在末尾追加 `Xlib`：
     ```cpp
     enum class NativeSurfaceType : int32_t {
         Unknown,
         Win32,
         Metal,
         X11,      // XCB: Display = xcb_connection_t*, Handle = uintptr_t(xcb_window_t)
         Wayland,  // Display = wl_display*, Handle = wl_surface*
         Xlib      // Xlib: Display = ::Display*, Handle = uintptr_t(::Window)
     };
     ```
   - `NativeSurfaceHandle::IsValid()`：为 `NativeSurfaceType::Xlib` 校验 `Display != nullptr && Handle != nullptr`（`Window` 非零）。
   - `modules/gpu_impl/CMakeLists.txt` 与 `src/vk/vulkan_wsi.cpp`：
     - 保留 `RADRAY_ENABLE_X11` 与 `RADRAY_ENABLE_WAYLAND` 编译期开关；
     - 当 `RADRAY_ENABLE_X11=ON` 时，`pkg_check_modules(RadRayVulkanX11 REQUIRED xcb x11)`，在 `vulkan_wsi.cpp` 同时包含 `<xcb/xcb.h>` + `<vulkan/vulkan_xcb.h>` 与 `<X11/Xlib.h>` + `<vulkan/vulkan_xlib.h>`（注意清理 `<X11/Xlib.h>` 宏污染如 `#undef None` / `#undef Status` / `#undef Success` / `#undef Bool`），使 `GetSupportedVulkanSurfaceExtensions` 与 `CreateVulkanSurface` 同时支持 `VK_KHR_xcb_surface`（`X11`）和 `VK_KHR_xlib_surface`（`Xlib`）。

2. **统一 `SwapChain::SetPresentable(bool)` 与后端不可呈现状态机**：
   - `<radray/gpu/types.h>` 的 `SwapChain` 接口新增：
     ```cpp
     // 通知交换链当前宿主表面是否处于可呈现状态（默认创建后为 true）。
     // 调用方须与该交换链所属队列的 AcquireNext / Present / Recreate 串行调用。
     virtual void SetPresentable(bool presentable) noexcept = 0;
     ```
   - `rhi_validation.cpp`：在 `ValidatedSwapChain::SetPresentable` 校验对象有效性与无未决 acquired frame（若有未提交/未呈现的 outstanding frame 则记录诊断拒绝），转发至底层实现。
   - **D3D12 与 Vulkan 对齐行为**：
     - 当 `presentable == false` 时：两个后端 `AcquireNext` 直接返回 `SwapChainStatus::RetryLater`（不调用原生 acquire）；`Recreate` 更新持久化期望尺寸/模式，成功后重置待重建标志（若 `presentable` 仍为 `false`，下次 `AcquireNext` 继续返回 `RetryLater` 直至恢复 `true`）。
     - **Win32 原生表面统一检查**：`SwapChainVulkan` 在 `RADRAY_PLATFORM_WINDOWS` 且 `_nativeSurface.Type == NativeSurfaceType::Win32` 时，对齐 `SwapChainD3D12`：若 `!IsWindow(hwnd)` 则标记并返回 `SwapChainStatus::SurfaceLost`；若 `IsIconic(hwnd) || !IsWindowVisible(hwnd)` 或客户区宽高为 0 则返回 `SwapChainStatus::RetryLater`。
     - **Vulkan `0x0` 表面范围保护**：`_CreateVkSwapChain` 与 `AcquireNext` 检查 `vkGetPhysicalDeviceSurfaceCapabilitiesKHR`——当 `currentExtent.width == 0 || currentExtent.height == 0` 时绝不调用 `vkCreateSwapchainKHR`（避免触发 `VUID-VkSwapchainCreateInfoKHR-imageExtent-01689`），`AcquireNext` 返回 `SwapChainStatus::RetryLater`。
     - **Wayland 隐藏恢复内聚处理**：在 `SwapChainVulkan` 内部记录 `_skippedWhileHidden`；当 `_nativeSurface.Type == NativeSurfaceType::Wayland` 且在 `presentable == false` 期间跳过过呈现（或刚刚从 `true` 切入 `false`），一旦后续 `SetPresentable(true)` 恢复可呈现，自动置 `_requiresRecreate = true`，使下一次 `AcquireNext` 确定性返回 `SwapChainStatus::RequireRecreate` 直至 `Recreate` 完成，避免 `FIFO` 在 unmapped Wayland 表面上死等帧回调。

### 3.5 主机端 `Fence::Signal` 原语（`modules/gpu`、`modules/gpu_impl`）

1. **RHI 契约**：
   - `<radray/gpu/types.h>` 的 `Fence` 新增：
     ```cpp
     // 从主机 CPU 直接将时间线推进到 value（须严格单调递增或大于等于当前值，遵循原生后端规则）。
     // 设备已丢失或原生调用失败时返回 false。
     virtual bool Signal(uint64_t value) noexcept = 0;
     ```
2. **校验层与双后端实现**：
   - `rhi_validation.cpp`：校验 `Fence` 存活；若设备未丢失且 `value < GetCompletedValue()`，记录单调性误用诊断并返回 `false`；
   - `FenceD3D12::Signal(uint64_t value)`：若设备已丢失返回 `false`；调用 `_fence->Signal(value)`，失败时走 `MarkDeviceLost` / 错误日志并返回 `false`；
   - `TimelineSemaphoreVulkan::Signal(uint64_t value)` / `FenceVulkan::Signal(uint64_t value)`：若设备已丢失返回 `false`；构造 `VkSemaphoreSignalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, _semaphore, value}` 调用 `_device->_ftb.vkSignalSemaphore`，非 `VK_SUCCESS` 时调用 `MarkDeviceLost` 并返回 `false`。

---

## 四、分阶段实施与双端验收路线

| 阶段 | 范围与涉及模块 | 验收标准 |
|---|---|---|
| **`S1` 构建三元组收敛、`core` 生命周期与宿主原语** | 移除 `-staticcrt` 三元组与预设，更新 `DependencyCatalog.json`、`RuntimeLibrary.cmake`、`cmake/dependencies/CMakeLists.txt`、`Utility.cmake`、`build_third_party.py`；在 `modules/core` 实现动态库自动开启 `mi_option_destroy_on_exit`、`StartupProfiler`/`ShutdownProfiler`、`Utf8ToPath`/`PathToUtf8`、`GetCurrentModulePath`/`Directory` 与 `SetCurrentThreadName`；更新 `test_memory_override.cpp` 并新增 `core` 单测 | Windows（MSVC / ClangCL，Debug `/MDd` + Release `/MD`）与 Linux（GCC / Clang，Debug + Release）完成第三方包重建；Linux 全部 `.a` 经 `readelf` 核验含 PIC 且零 `STB_GNU_UNIQUE`；`core` 单测验证 `radray` 容器走 `mimalloc`、全局 `malloc`/`new` 未被劫持、动态库测试夹具（含零业务调用直接加载/卸载及分配后卸载循环）可完整 `FreeLibrary`/`dlclose` 且无 `page_map`/Arena 虚拟内存残留、UTF-8 路径与模块目录定位准确。 |
| **`S2` `radray_dxc` ABI 6 升级、`radray_shader_worker` 与子进程 `Client`** | 升级 `radray_dxc` 包（内置 `SPIRV-Tools` `IRContext` 导入 + Schema 10 复用合并）并更新 `project_manifest.json`；新增 `tools/shader_worker`；改造 `RadRay::shader::Client` 为驻留管道子进程通信并暴露 `ImportSpirv`；同步更新 `tools/shader_compile` 与 `modules/shader/tests/` | `shader` 全量单测双端通过；新增用例验证：① Linux 下调用 `DiscoverSourceContract` / `CompileVariant` / `ImportSpirv` 前后宿主进程 `SIGSEGV`/`SIGBUS`/`SIGFPE` `sigaction` 处理器地址零变化，且宿主 `/proc/self/maps` 未映射 `libdxcompiler.so`；② 预编译 SPIR-V 阶段导入生成的 `SpirvShaderArtifact` 与 DXIL 车道经 `ReflectShaderFamily` 成功合并（覆盖嵌套 struct/matrix/array、push constant 与顶点语义映射），拒绝 `SPV_GOOGLE_*` 扩展；③ worker 异常退出时 `Client` 返回失败诊断且不挂起、不残留孤儿进程。 |
| **`S3` RHI `Fence::Signal`、WSI `Xlib` 与 `SwapChain` 状态机** | 在 `modules/gpu` 与 `modules/gpu_impl` 落地 `Fence::Signal`、`NativeSurfaceType::Xlib`、`SwapChain::SetPresentable`、Vulkan `0x0` 保护、Win32 表面状态对齐及 Wayland 隐藏恢复状态机；补充 `modules/gpu_impl/tests/` | Windows（D3D12 + Vulkan）与 Linux（XCB、Xlib、Wayland 及关闭双协议的无头构建，含硬件驱动与 `llvmpipe`）编译零警告；GPU 单测验证：① `Fence::Signal` 可在 CPU 唤醒挂起的 GPU 队列提交；② Xlib `Display* + Window` 成功创建交换链并呈现；③ `SetPresentable(false -> true)` 在 Win32、X11、Wayland 下返回确定性 `RetryLater` 与恢复状态，全程零驱动 Validation Error。 |
| **`S4` 长期事实文档同步与静态检查** | 同步更新 `AGENTS.md`、`docs/architecture/{overview,core-facilities,render-rhi,shader-pipeline}.md` 与 `docs/guide/{build-test,testing}.md` | `python tools/check_docs.py` 与 `git diff --check` 零错误，当前文档不含未实现提案或已删除的 `-staticcrt` / `MI_OVERRIDE=ON` 描述。 |
