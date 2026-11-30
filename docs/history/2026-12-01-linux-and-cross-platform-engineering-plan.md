> - 适用: 理解与实施 RadRay Linux 接入后的全局跨平台工程化重构（模块解耦、表面句柄契约、窗口协议静态选型与编译期拆分、DXC 纯头文件编译边界、平台宏统一及双工具链构建）
> - 权威: 经用户要求保存的设计与实施计划，暂未实施代码修改，不作为当前契约；当前已实现行为见 [架构地图](../architecture/overview.md)、[Core 基础设施](../architecture/core-facilities.md)、[RHI 与后端](../architecture/render-rhi.md)、[Shader pipeline](../architecture/shader-pipeline.md) 与 [构建与测试](../guide/build-test.md)
> - 锚点: `CMakeLists.txt`, `CMakePresets.json`, `cmake/Options.cmake`, `cmake/Dependencies.cmake`, `cmake/DependencyCatalog.json`, `cmake/RadRayPackageChecks.cmake`, `cmake/RadRayConfig.cmake.in`, `cmake/Utility.cmake`, `modules/core/CMakeLists.txt`, `modules/core/include/radray/platform/linux_surface.h`, `modules/window/CMakeLists.txt`, `modules/window/include/radray/window/native_window.h`, `modules/gpu/include/radray/gpu/types.h`, `modules/gpu/include/radray/gpu/external_resource.h`, `modules/gpu_impl/CMakeLists.txt`, `modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_helper.h`, `modules/gpu_impl/src/vk/vulkan_impl.cpp`, `modules/gpu_impl/src/vk/external_resource_vulkan.cpp`, `modules/shader/CMakeLists.txt`, `modules/shader/src/client.cpp`, `tools/build_third_party.py`

# Linux 与跨平台全局工程化重构计划

## 状态、基线与范围

- 记录日期：`2026-12-01`
- 基线提交：`develop` 分支 `dbac21ab`（`dbac21aba1b58ec6622660a2b6cd4978a80f754a`，初步打通 Linux 构建、X11/Wayland 窗口、Vulkan WSI 与 FD 外部资源）
- 当前状态：**设计方案已与用户逐项确认定稿，暂未修改代码**；实施并通过 Windows + WSL Linux 双端验证后，再同步更新 `docs/architecture/` 与 `docs/guide/` 对应事实文档。
- 核心工程目标：
  1. **严守模块职责与依赖单向性**：彻底清除 `core` 中的窗口协议侵入（`linux_surface`），消除跨模块 `void*` 指向内部 `std::variant` 成员的耦合与生命周期隐患；
  2. **统一静态描述符分派与编译期可选开关**：移除 `window` 的运行期 `Auto` 协议探测，改为创建窗口即静态定死协议；支持 Linux 编译期独立启闭 `X11` / `Wayland` 以及零桌面依赖的纯无头（Headless Vulkan）构建；
  3. **消除硬编码平台宏与公开头污染**：建立自包含 `<radray/platform.h>`，严格区分 OS 宏（`RADRAY_PLATFORM_*`）、编译器能力宏与构建开关宏（`RADRAY_ENABLE_*`）；将 `window` 与 `gpu_impl` 公开头中泄露的原生平台头（`<windows.h>`、Objective-C、`VK_USE_PLATFORM_*`、`<xcb/xcb.h>`、`<wayland-client.h>`）全部收拢至实现侧；
  4. **收敛 DXC 编译期仅头文件依赖契约**：利用 `RadRay::shader` 动态加载 `dxcompiler` 的架构特性，解除构建与打包阶段对 DXC 运行库二进制的强绑定，消除 `client.cpp` 的 `#if defined(_WIN32) || defined(__linux__)` 拼凑；
  5. **补齐代码规范与双编译器工具链**：按 `AGENTS.md` 硬规则重整 Linux 窗口源码文件组织与类外定义，补齐 `linux-x64-clang` 工具链三元组及 GCC/Clang 编译警告基线。

---

## 一、基线快照与全局非工程化问题诊断（基线 `dbac21ab`）

后续重构将删除 `linux_surface.h/.cpp`、`LinuxWindowBackend` / `LinuxWindowCreateDescriptor`，并将 `modules/window/include/radray/window/win32/` 与 `cocoa/` 私有化迁入 `src/`。删除与迁移前的基线实现可通过以下命令查阅：

```bash
git show dbac21ab:modules/core/include/radray/platform/linux_surface.h
git show dbac21ab:modules/core/src/linux_surface.cpp
git show dbac21ab:modules/window/include/radray/window/native_window.h
git show dbac21ab:modules/window/include/radray/window/win32/win32_window.h
git show dbac21ab:modules/window/include/radray/window/cocoa/cocoa_window.h
git show dbac21ab:modules/window/src/linux/linux_window.h
git show dbac21ab:modules/window/src/linux/linux_window.cpp
git show dbac21ab:modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_helper.h
git show dbac21ab:modules/gpu_impl/src/vk/vulkan_impl.cpp
git show dbac21ab:modules/shader/src/client.cpp
```

### 1.1 模块边界与生命周期侵入

1. **桌面显示协议侵入 `RadRay::core`**：
   - 由于模块依赖图为 `window → core`、`gpu → core`（两者互不依赖），而 `NativeWindow::GetNativeHandler()` 与 `gpu::SwapChainDescriptor::NativeHandler` 均只提供单个 `void*` 槽位，无法按值容纳 XCB 的 `(xcb_connection_t*, uint32_t)` 或 Wayland 的 `(wl_display*, wl_surface*)` 双句柄。
   - 基线为绕过单指针限制，在 [`linux_surface.h`](../../modules/core/include/radray/platform/linux_surface.h) 中前置声明 `xcb_connection_t`、`wl_display`、`wl_surface` 并定义 `LinuxSurfaceHandle = std::variant<XcbSurfaceHandle, WaylandSurfaceHandle>`；`LinuxWindow` 内部持有 `_surface` 成员，`GetNativeHandler()` 返回 `const_cast<LinuxSurfaceHandle*>(&_surface)`，`vulkan_impl.cpp` 再强转为 `const LinuxSurfaceHandle*` 解引用。
   - **危害**：基础库 `core` 被窗口协议类型污染；`SwapChainDescriptor::NativeHandler` 在不同 OS 上语义分裂（Win32 为 `HWND` 值本身，macOS 为 `CAMetalLayer*` 而 `CocoaWindow::GetNativeHandler()` 实际返回 `NSWindow*`，Linux 则是**指向窗口内部 C++ `std::variant` 成员的裸指针**）。任何第三方窗口库（SDL/GLFW/Qt）若按常规传入原生窗口句柄，Vulkan 后端将其按 `std::variant` 解引用会直接触发未定义行为；且 `SwapChainVulkan` 缓存该裸指针产生了对窗口对象内部成员地址的借用耦合。

2. **公开头文件泄露平台原生 SDK 与构建依赖**：
   - [`vulkan_helper.h`](../../modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_helper.h) 作为 `RadRay::gpu_impl` 的公开头文件，在 `#include <vulkan/vulkan.h>` 前无条件定义了 `VK_USE_PLATFORM_WIN32_KHR`、`VK_USE_PLATFORM_XCB_KHR`、`VK_USE_PLATFORM_WAYLAND_KHR`、`VK_USE_PLATFORM_METAL_EXT`。但核查整个 `modules/gpu_impl/include/`，没有任何公开接口使用过平台专属 Vulkan WSI 结构体。这导致所有包含 `vulkan_helper.h` / `vulkan_impl.h` 的翻译单元及下游包消费者被迫依赖 `<xcb/xcb.h>` 与 `<wayland-client.h>`，[`modules/gpu_impl/CMakeLists.txt`](../../modules/gpu_impl/CMakeLists.txt) 甚至把同一段 `pkg_check_modules(RadRayXcb ... PUBLIC)` 重复粘贴了两次（第 32–37 行与第 52–57 行），并传染至 [`RadRayConfig.cmake.in`](../../cmake/RadRayConfig.cmake.in)。
   - `modules/window/include/radray/window/win32/win32_window.h` 与 `cocoa/cocoa_window*.h` 暴露在公开 `include/` 目录并随 `RADRAY_INSTALL` 安装，将 `<windows.h>`、Objective-C 头及内部状态字段直接暴露给外部，与 `src/linux/` 的私有实现组织不一致。

### 1.2 窗口协议模型与编译期开关缺失

1. **违背显式描述符原则的 `LinuxWindowBackend::Auto`**：
   - RadRay 在 RHI 层坚持“传哪个描述符就创建哪个后端，不做黑盒自动回退”，但 [`native_window.h`](../../modules/window/include/radray/window/native_window.h) 却引入了 `LinuxWindowBackend{Auto, X11, Wayland}`，默认先连 Wayland 失败再静默回退 X11，且用单一 `LinuxWindowCreateDescriptor` 抹平了 X11（支持全局窗口坐标、装饰开关）与 Wayland（合成器管理位置、禁止客户端指定全局坐标）的能力差异。
2. **X11 与 Wayland 编译期强绑定且不支持无头 Linux 构建**：
   - [`modules/window/CMakeLists.txt`](../../modules/window/CMakeLists.txt) 在 Linux 下无条件 `REQUIRED` 全套 `xcb xkbcommon xkbcommon-x11 wayland-client`、`wayland-protocols` 与 `wayland-scanner`；无法在纯 X11 或纯 Wayland 环境单独编译，也无法在无桌面包的服务器/容器上执行纯无头（Headless Vulkan）构建。
3. **违反 `AGENTS.md` 硬规则的实现写法**：
   - `linux_window.cpp`（`LinuxEventPump`）、`xcb_window.cpp`（`XcbWindow`）、`wayland_window.cpp`（`WaylandWindow`）在 `.cpp` 匿名命名空间内直接编写数百行类内隐式 `inline` 成员函数，同名 `.h` 仅剩 6 行工厂声明，违反“`h`/`.cpp` 一一对应、成员函数优先在同名 `.cpp` 类外定义”的硬规则；
   - `GetClipboardText() const` 内使用 `const_cast<this>` 修改成员状态；`wayland_window.cpp` 每次剪贴板管道写操作都调用 `pthread_sigmask` + `sigtimedwait` 修改线程信号掩码；
   - `NativeEventPump::WaitEvents` 保留了全仓零调用的废弃参数 `std::span<void* const> threadHandles`，Linux 实现甚至将 `void*` 强转为 `int` 塞进 `pollfd` 伪装成文件描述符。

### 1.3 硬编码平台宏、Shader 编译边界与底层设施缺陷

1. **全仓混用原生编译器宏与功能猜测**：
   - [`modules/shader/src/client.cpp`](../../modules/shader/src/client.cpp) 硬编码 `#if defined(_WIN32) || defined(__linux__)`、裸 `#include <windows.h>`，并在非 Windows 分支为了验证路径是合法 UTF-8 而调用 `ToWideChar(path.native())` 触发 `iconv` 转换与临时内存分配；同时 [`Dependencies.cmake`](../../cmake/Dependencies.cmake) 与 [`RadRayPackageChecks.cmake`](../../cmake/RadRayPackageChecks.cmake) 在配置期强行检查 `RadRayDXC::Compiler` / `Validator` 动态库二进制存在性，违背了“编译期仅需 DXC 头文件、运行期按需动态拉起”的解耦设计。
   - `guid.cpp`、`logger.h/.cpp`、`uri.cpp`、`vulkan_impl.cpp`、`sample.cpp`、`bench_rdg_upload_gpu.cpp` 等多处混用 `_WIN32`、`__linux__`、`__APPLE__`；其中 `vulkan_impl.cpp` 把 MSVC/ClangCL 编译器扩展 `__try/__except` 绑在 `_WIN32` 上，`sample.cpp` 与 `bench_rdg_upload_gpu.cpp` 用 OS 宏而非 `RADRAY_ENABLE_D3D12` 决定默认后端。
   - `vulkan_impl.cpp` 中 WSI 实例/设备扩展选择用 `#if defined(RADRAY_PLATFORM_LINUX) ... #else ...` 双轨分叉；`external_resource.h` 的 `BorrowedExternalHandle` 用 `#if defined(RADRAY_PLATFORM_LINUX)` 改变公开结构体默认初始值，`external_resource_vulkan.cpp` 交错穿插 18 处 `#ifdef`。
2. **`core` 编码与动态库加载缺陷**：
   - `text_encoding.cpp` 在 Linux 下每次转换都执行 `iconv_open` / `iconv_close`，macOS `#else` 分支仍使用受全局 C locale 影响的 `mbsrtowcs` / `wcstombs` 且含错误的长度断言 `RADRAY_ASSERT(result == str.size())`；
   - `dynamic_library.cpp` 在 POSIX 下未检查 `"lib"` 前缀（传入 `"libfoo"` 会拼成 `"liblibfoo.so"`），两处 `dlopen` 的 `RTLD_LOCAL` 标志不一致，`dlsym` 前未按 POSIX 要求清空 `dlerror()`。
3. **Linux 工具链与编译警告缺失**：
   - 仅支持 `linux-x64-gcc`，缺少与 Windows `msvc`/`clangcl` 对齐的 `linux-x64-clang` 三元组；
   - `cmake/Utility.cmake` 对非 MSVC 编译器未开启 `-Wall -Wextra`，且 SIMD 自动探测掺入了平台名称硬判断。

---

## 二、已确认的架构决策与备选方案取舍

### 2.1 核心设计决策汇总

| 编号 | 决策域 | 已确认结论 |
|---|---|---|
| `D1` | 窗口与 RHI 原生表面句柄边界 | 彻底删除 `core` 的 `linux_surface.h/.cpp`；`window` 与 `gpu` 保持互不依赖（`window → core`，`gpu → core`）。`gpu::SwapChainDescriptor` 采用纯 POD 值语义的 **`void*` + 类型枚举**（`NativeSurfaceHandle{Type, Display, Handle}`），`window::NativeWindow` 同样按值返回 `NativeWindowHandle{Type, Display, Handle}`，零 `std::variant`、零 OS 头依赖、零内部成员裸指针借用。 |
| `D2` | 窗口协议选型与 Linux WSI 编译开关 | 移除 `LinuxWindowBackend`（含 `Auto`）与 `LinuxWindowCreateDescriptor`，拆分为显式 `X11WindowCreateDescriptor` 与 `WaylandWindowCreateDescriptor`，创建窗口即定死协议。CMake 新增独立 `RADRAY_ENABLE_X11` 与 `RADRAY_ENABLE_WAYLAND`（Linux 默认均 `ON`）：当 `RADRAY_BUILD_WINDOW=ON` 且两者全关时配置期显式 `FATAL_ERROR`；显式设 `RADRAY_BUILD_WINDOW=OFF` 且两者全关时支持零桌面包依赖的纯无头 Vulkan 构建。 |
| `D3` | Shader 与 DXC 依赖边界 | `RadRay::shader` 保持编译期强依赖 `RadRayDXC::Headers`（头文件恒存在、全平台可编译），运行期通过 `DynamicLibrary` 动态加载 `dxcompiler`，配置与打包阶段不再要求 `dxcompiler` / `dxil` 运行库二进制必须存在；彻底删除 `client.cpp` 的 `#if defined(_WIN32) || defined(__linux__)` 与 `#else` 死分支。 |
| `D4` | 接口兼容与 Linux 工具链矩阵 | 不保留过渡期兼容包装，一步到位替换旧句柄字段、私有化 `win32`/`cocoa` 实现头、移除 `WaitEvents` 废弃线程句柄参数；同时在构建系统与依赖脚本中完整补齐 `linux-x64-clang` 三元组及预设，与 `linux-x64-gcc` 并列。 |

### 2.2 已评估并排除的备选方案

1. **让 `window` 依赖 `gpu` 共享表面描述符（未采纳）**：
   - 排除原因：会使纯窗口层被迫传递包含约 1800 行 RHI 类型定义，破坏 `window → core` 的最小独立边界；采用双端对称的轻量 `void* + enum` POD 结构无需额外依赖即可零成本对接。
2. **在 `gpu::SwapChainDescriptor` 使用 `std::variant` 包装多平台表面结构体（未采纳）**：
   - 排除原因：RHI 交换链入口只需要传递底层显示连接与窗口/图层不透明指针，使用 `NativeSurfaceType` 枚举配合 `Display`（`const void*`）与 `Handle`（`const void*`）双指针值结构最直接、ABI 最简单，且天然契合 C/C++ 跨库互操作习惯（类似 `bgfx::PlatformData` 的 `type + ndt + nwh`）。
3. **Linux 下 `X11` 与 `Wayland` 全关时用 `cmake_dependent_option` 静默折叠关闭 `RADRAY_BUILD_WINDOW`（未采纳）**：
   - 排除原因：用户显式请求构建 `window`（默认 `ON`）却关闭全部后端属于配置冲突，静默把 `radraywindow` 目标变没会导致下游链接或安装组件缺失难以排查；配置期直接 `FATAL_ERROR` 并提示无头构建应显式传 `-DRADRAY_BUILD_WINDOW=OFF` 更符合显式工程原则。
4. **为无编译器平台新增 `RADRAY_ENABLE_DXC` 条件编译开关切分 `client.cpp`（未采纳）**：
   - 排除原因：`RadRay::shader` 本就不在链接期绑定 `dxcompiler`，`<dxc/dxcapi.h>` 配合内置 `WinAdapter.h` 在所有平台上均可纯头文件编译；保留两套编译分支反而制造编译死角。只需放宽 CMake 包校验为仅要求 `RadRayDXC::Headers`，运行库缺失由 `DynamicLibrary` 在运行期自然反映为 `Client::IsAvailable() == false` 即可。

---

## 三、分模块详细设计契约

### 3.1 平台宏体系与 `RadRay::core` 净化（`modules/core`）

1. **自包含平台与编译器特征头 `modules/core/include/radray/platform.h`**：
   - 新增 `<radray/platform.h>`，作为全仓唯一允许读取编译器原生 OS 预定义宏（`_WIN32`、`__linux__`、`__APPLE__` + `<TargetConditionals.h>`）的入口（`win32_headers.h` 内部自检除外）：
     - OS 平台宏：`RADRAY_PLATFORM_WINDOWS`、`RADRAY_PLATFORM_LINUX`、`RADRAY_PLATFORM_APPLE`、`RADRAY_PLATFORM_MACOS`、`RADRAY_PLATFORM_IOS`、`RADRAY_PLATFORM_POSIX`（当 `LINUX` 或 `APPLE` 时定义）；
     - 编译器能力宏：`RADRAY_COMPILER_MSVC_SEH`（当 `defined(RADRAY_PLATFORM_WINDOWS) && defined(_MSC_VER)` 时定义，覆盖 MSVC 与 ClangCL 的 `__try / __except` 能力）。
   - `modules/core/CMakeLists.txt` 保持 `PUBLIC` 定义一致，所有使用 `RADRAY_PLATFORM_*` 的头文件与源文件直接 `#include <radray/platform.h>`，确保单文件自包含及不链接 `radraycore` 的独立测试（如 `test_inline_vector`）行为一致。
   - **全仓宏门控铁律**：
     - 调 OS 原生 API 用 `RADRAY_PLATFORM_*`；
     - 调编译器专属语法扩展用 `RADRAY_COMPILER_*`；
     - 判断图形后端、窗口协议或可选编解码特性是否参与编译，**一律用 CMake 生成的 `RADRAY_ENABLE_*` 宏**，全仓清零业务代码中的 `_WIN32`、`__linux__`、`__APPLE__`。

2. **移除 `linux_surface` 并修复 `core` 跨平台组件**：
   - 删除 `modules/core/include/radray/platform/linux_surface.h` 与 `modules/core/src/linux_surface.cpp`。
   - **重构 `text_encoding.h/.cpp`**：
     - 移除 Linux 对 `<iconv.h>`（`iconv_open`/`iconv`/`iconv_close`）的调用及 `#else` 分支对 C locale `mbsrtowcs`/`wcstombs` 的依赖；
     - 在 `text_encoding.cpp` 实现无状态、零系统调用、严格遵守 RFC 3629 的 UTF-8 ↔ UTF-16（当 `sizeof(wchar_t) == 2`）/ UTF-32（当 `sizeof(wchar_t) == 4`）双向转换，拒绝超范围码点、过长编码与孤立 UTF-16 代理项，保证 Windows / Linux / macOS 行为与错误返回完全一致；
     - 在 `text_encoding.h/.cpp` 新增零分配校验函数 `bool IsValidUtf8(std::string_view str) noexcept`，并补齐单测（含合法多字节序列、代理项边界、截断序列、过长编码与空字符场景）。
   - **修复 `dynamic_library.cpp`**：
     - 规范化无目录裸库名解析：Windows 下若不以 `.dll` 结尾则追加 `.dll`；POSIX 下仅当文件名不以 `"lib"` 开头时前置 `"lib"`，仅当不含 `.so`（含 `.so.` 版本号）或 `.dylib` 时追加平台动态库后缀；
     - 统一 POSIX `dlopen` 标志为 `RTLD_LAZY | RTLD_LOCAL`；`GetSymbol` 调用 `dlsym` 前先调用 `dlerror()` 清空旧错误，仅在 `dlerror()` 返回非空错误字符串时记录错误日志。
   - **清理 `guid.cpp`、`logger.h/.cpp`、`uri.cpp`**：全部迁移至 `<radray/platform.h>` 的 `RADRAY_PLATFORM_*` 宏。

---

### 3.2 `RadRay::window` 协议静态化、可选构建与实现封装（`modules/window`）

1. **创建描述符静态分派与值语义原生句柄（[`native_window.h`](../../modules/window/include/radray/window/native_window.h)）**：
   - 移除 `enum class LinuxWindowBackend` 与 `struct LinuxWindowCreateDescriptor`。
   - 保留既有 `NativeWindowType` 枚举成员名不变（`UNKNOWN`、`Win32HWND`、`CocoaNSWindow`、`X11`、`Wayland`，严守 `AGENTS.md` 不重命名已有枚举成员规则），新增两个显式窗口创建描述符：
     ```cpp
     struct X11WindowCreateDescriptor {
         std::string_view Title{};
         int32_t Width{0};
         int32_t Height{0};
         int32_t X{0};
         int32_t Y{0};
         bool Resizable{false};
         bool StartMaximized{false};
         bool Fullscreen{false};
         bool StartVisible{true};
         bool Decorated{true};
     };

     struct WaylandWindowCreateDescriptor {
         std::string_view Title{};
         std::string_view AppId{};
         int32_t Width{0};
         int32_t Height{0};
         bool Resizable{false};
         bool StartMaximized{false};
         bool Fullscreen{false};
         bool StartVisible{true};
         bool Decorated{true};
     };

     using NativeWindowCreateDescriptor = std::variant<
         Win32WindowCreateDescriptor,
         CocoaWindowCreateDescriptor,
         X11WindowCreateDescriptor,
         WaylandWindowCreateDescriptor>;
     ```
   - 新增纯值语义 POD 句柄结构并替换 `NativeWindow::GetNativeHandler()` 返回类型：
     ```cpp
     struct NativeWindowHandle {
         NativeWindowType Type{NativeWindowType::UNKNOWN};
         void* Display{nullptr};
         void* Handle{nullptr};

         bool IsValid() const noexcept;
     };
     ```
     各平台填充契约（均在窗口有效期内借用底层原生句柄，按值拷贝无悬垂容器指针）：
     - `Win32HWND`：`Display = nullptr`，`Handle = HWND`；
     - `CocoaNSWindow`：`RadrayCocoaContentView` 启用 `CAMetalLayer` 作为 backing layer（`wantsLayer = YES` + `makeBackingLayer`），`Display = (__bridge void*)nsWindow`，`Handle = (__bridge void*)contentView.layer`（`CAMetalLayer*`）；
     - `X11`：`Display = xcb_connection_t*`，`Handle = reinterpret_cast<void*>(static_cast<uintptr_t>(xcb_window_t))`；
     - `Wayland`：`Display = wl_display*`，`Handle = wl_surface*`。
   - 移除 `NativeEventPump::WaitEvents` 的废弃线程句柄参数，统一签名为 `virtual void WaitEvents(uint32_t timeoutMs) noexcept;`。

2. **CMake 编译期独立开关与包导出（`cmake/Options.cmake`、`modules/window/CMakeLists.txt`、`cmake/RadRayConfig.cmake.in`）**：
   - `cmake/Options.cmake` 新增：
     ```cmake
     cmake_dependent_option(RADRAY_ENABLE_X11 "Enable X11 (XCB) windowing and WSI support" ON "CMAKE_SYSTEM_NAME STREQUAL Linux" OFF)
     cmake_dependent_option(RADRAY_ENABLE_WAYLAND "Enable Wayland windowing and WSI support" ON "CMAKE_SYSTEM_NAME STREQUAL Linux" OFF)
     ```
   - `modules/window/CMakeLists.txt` Linux 分支：
     - 若 `NOT RADRAY_ENABLE_X11 AND NOT RADRAY_ENABLE_WAYLAND`：直接 `message(FATAL_ERROR "RADRAY_BUILD_WINDOW on Linux requires RADRAY_ENABLE_X11 or RADRAY_ENABLE_WAYLAND; set RADRAY_BUILD_WINDOW=OFF for headless builds")`；
     - 公共依赖：`pkg_check_modules(RadRayXkbCommon REQUIRED IMPORTED_TARGET xkbcommon)`，编译 `src/linux/linux_window.cpp` 与 `src/linux/linux_event_pump.cpp`；
     - 当 `RADRAY_ENABLE_X11` 开启：`pkg_check_modules(RadRayX11 REQUIRED IMPORTED_TARGET xcb xkbcommon-x11)`，追加 `src/linux/xcb_window.cpp`，定义 `PRIVATE RADRAY_ENABLE_X11`；
     - 当 `RADRAY_ENABLE_WAYLAND` 开启：`pkg_check_modules(RadRayWayland REQUIRED IMPORTED_TARGET wayland-client)`，查找 `wayland-protocols`（含 `xdg-shell` 与可选 `xdg-decoration`）及 `wayland-scanner` 生成协议代码，追加 `src/linux/wayland_window.cpp`，定义 `PRIVATE RADRAY_ENABLE_WAYLAND`。
   - `cmake/RadRayConfig.cmake.in`：在加载 `window` 组件时，严格按构建时固化的 `@RADRAY_ENABLE_X11@` 与 `@RADRAY_ENABLE_WAYLAND@` 分别查找对应的 `PkgConfig` 模块（`RadRayXkbCommon`、`RadRayX11`、`RadRayWayland`）。

3. **平台头私有化与 `AGENTS.md` 文件/函数定义规范化**：
   - 将 `modules/window/include/radray/window/win32/win32_window.h` 移至 `modules/window/src/win32/win32_window.h`；将 `modules/window/include/radray/window/cocoa/cocoa_window.h` 与 `cocoa_window_objc.h` 移至 `modules/window/src/cocoa/`。`modules/window/include/radray/window/` 仅公开 `native_window.h` 与 `input.h`。
   - 重组 `modules/window/src/linux/` 为严格一一对应的 4 对文件：
     - `linux_window.h` / `linux_window.cpp`（`LinuxWindow` 基类）；
     - `linux_event_pump.h` / `linux_event_pump.cpp`（`LinuxEventPump` 类声明与类外成员实现）；
     - `xcb_window.h` / `xcb_window.cpp`（`XcbWindow` 类声明与类外成员实现，仅在 `RADRAY_ENABLE_X11` 下编译）；
     - `wayland_window.h` / `wayland_window.cpp`（`WaylandWindow` 类声明与类外成员实现，仅在 `RADRAY_ENABLE_WAYLAND` 下编译）。
   - 清除全部类内隐式 `inline` 函数体；将剪贴板读取涉及的事件轮询状态设为显式内部可变传输上下文或调整接口，消除 `const_cast<this>`；将 Wayland 剪贴板管道写改为无 `pthread_sigmask` 篡改的非阻塞管道安全写路径。

---

### 3.3 `RadRay::gpu` 与 `RadRay::gpu_impl` WSI 及外部资源工程化（`modules/gpu`、`modules/gpu_impl`）

1. **RHI 表面句柄契约（`modules/gpu/include/radray/gpu/types.h`、`modules/gpu/src/types.cpp`）**：
   - 定义 `NativeSurfaceType` 与纯值 POD 结构 `NativeSurfaceHandle`：
     ```cpp
     enum class NativeSurfaceType : int32_t {
         Unknown,
         Win32,
         Metal,
         X11,
         Wayland
     };

     struct NativeSurfaceHandle {
         NativeSurfaceType Type{NativeSurfaceType::Unknown};
         const void* Display{nullptr};
         const void* Handle{nullptr};

         bool IsValid() const noexcept;
         friend bool operator==(const NativeSurfaceHandle&, const NativeSurfaceHandle&) noexcept = default;
     };
     ```
   - `SwapChainDescriptor` 将 `const void* NativeHandler{nullptr}` 替换为 `NativeSurfaceHandle Surface{}`；补充 `format_as(NativeSurfaceType)`。
   - `rhi_validation.cpp` 校验 `ValidEnum(desc.Surface.Type)` 与 `desc.Surface.IsValid()`（`Win32` / `Metal` 要求 `Handle != nullptr`；`X11` 要求 `Display != nullptr` 且 `Handle` 对应的 `xcb_window_t` 非零且未发生高 32 位截断；`Wayland` 要求 `Display != nullptr && Handle != nullptr`），并在 D3D12 后端校验 `desc.Surface.Type == NativeSurfaceType::Win32`。

2. **Vulkan WSI 平台头完全私有化与全平台统一扩展协商（`modules/gpu_impl`）**：
   - 从公开头 [`vulkan_helper.h`](../../modules/gpu_impl/include/radray/gpu_impl/backend/vulkan_helper.h) 中移除全部 `VK_USE_PLATFORM_*` 宏定义与 `<radray/platform/win32_headers.h>` 包含。
   - 新增私有模块 `modules/gpu_impl/src/vk/vulkan_wsi.h` 与 `vulkan_wsi.cpp`（macOS 配合 `vulkan_macos_surface.mm`）：
     - 仅在 `vulkan_wsi.cpp` 内部根据 `RADRAY_PLATFORM_WINDOWS`、`RADRAY_ENABLE_X11`、`RADRAY_ENABLE_WAYLAND`、`RADRAY_PLATFORM_APPLE` 定义对应 `VK_USE_PLATFORM_*` 或直接包含 `<vulkan/vulkan_win32.h>`、`<vulkan/vulkan_xcb.h>`、`<vulkan/vulkan_wayland.h>`，通过 `vkGetInstanceProcAddr` 解析 `PFN_vkCreate*SurfaceKHR` 创建 `VkSurfaceKHR`；
     - 提供 `GetSupportedVulkanSurfaceExtensions(std::span<const VkExtensionProperties> available)`：汇总当前编译配置启用的平台表面扩展（Win32 / Metal / XCB / Wayland），当实例支持 `VK_KHR_surface` 时返回 `VK_KHR_surface` 与受支持的平台表面扩展集合；全平台统一处理，移除 `vulkan_impl.cpp` 中 `#if defined(RADRAY_PLATFORM_LINUX) ... #else ...` 分叉；
     - `CreateDeviceVulkan` 统一在“实例已启用 `VK_KHR_surface` 且物理设备支持 `VK_KHR_swapchain`”时启用 `VK_KHR_swapchain`，确保 Windows / Linux / macOS 在无显示或纯计算驱动下均可正常创建离屏 `DeviceVulkan`。
   - **CMake 依赖瘦身**：
     - 删除 `modules/gpu_impl/CMakeLists.txt` 中的重复 `RadRayXcb` 代码块；
     - Linux Vulkan 下仅在 `RADRAY_ENABLE_X11=ON` 时以 `PRIVATE` 引入 `xcb` 头目录，仅在 `RADRAY_ENABLE_WAYLAND=ON` 时以 `PRIVATE` 引入 `wayland-client` 头目录；两者全关（无头构建）时不调用 `PkgConfig`；
     - 从 `cmake/RadRayConfig.cmake.in` 的 `gpu_impl` 组件中移除 `pkg_check_modules(RadRayXcb ...)`，使安装的 `RadRay::gpu_impl` 对下游零桌面库暴露。
   - 修正 `vulkan_impl.cpp` 中 5 处 `#if defined(_WIN32)` SEH 保护宏为 `#if defined(RADRAY_COMPILER_MSVC_SEH)`。

3. **外部资源句柄去平台条件编译与 Vulkan 适配解耦（`external_resource.h/.cpp`、`external_resource_vulkan.cpp`）**：
   - 在 `modules/gpu/include/radray/gpu/external_resource.h` 中消除 `BorrowedExternalHandle` 的 `#if defined(RADRAY_PLATFORM_LINUX)` 成员初始值分叉：
     - 引入 `enum class ExternalSystemHandleKind : uint8_t { None, Win32Handle, PosixFd }`（或等价显式标签），`BorrowedExternalHandle` 固定默认构造为空态 `{ExternalSystemHandleKind::None, 0}`，提供 `BorrowedExternalHandle::Win32(void* handle)`、`BorrowedExternalHandle::Fd(int fd)` 与 `IsValid()`；`OwnedExternalHandle` 内部同构持有并按 `Kind` 分派关闭/复制逻辑（Windows 走 `CloseHandle`/`DuplicateHandle`，POSIX 走 `close`/`fcntl(F_DUPFD_CLOEXEC)`），保证 `fd == 0` 合法且空句柄在全平台表现一致。
   - 重构 `modules/gpu_impl/src/vk/external_resource_vulkan.cpp`：
     - 将 Win32 KHR 外部内存/信号量操作（仅在 `RADRAY_PLATFORM_WINDOWS` 下局部包含 `<vulkan/vulkan_win32.h>` 并经 `vkGetDeviceProcAddr` / 设备表调用）与 POSIX FD KHR 操作收敛到文件内独立的平台后端原语结构（`VulkanExternalPlatformOps`），使 `CreateExportable*`、`Export*`、`Import*` 主体流程消除 18 处交错 `#ifdef`。

---

### 3.4 `RadRay::shader` 编译期纯头文件依赖与客户端净化（`modules/shader`、`cmake/`）

1. **解除配置与打包期对 DXC 运行库二进制的强绑定**：
   - [`cmake/Dependencies.cmake`](../../cmake/Dependencies.cmake)：将 `find_package(RadRayDXC CONFIG REQUIRED GLOBAL COMPONENTS Headers Compiler)` 改为 `find_package(RadRayDXC CONFIG REQUIRED GLOBAL COMPONENTS Headers)`；
   - [`cmake/RadRayPackageChecks.cmake`](../../cmake/RadRayPackageChecks.cmake)：`radray_check_dxc_package()` 仅校验 `RadRayDXC_VERSION` 版本号、`RadRayDXC::Headers` 目标存在性及其头文件路径下的 `dxc/dxcapi_radrayext.h` 文件，不再检查 `RadRayDXC::Compiler` 与 `RadRayDXC::Validator` 的 `.dll`/`.so` 文件是否存在；
   - [`cmake/DependencyCatalog.json`](../../cmake/DependencyCatalog.json)：将 `DirectX-Headers` 的 `"when"` 条件从 `"RADRAY_ENABLE_D3D12 OR ( WIN32 AND RADRAY_BUILD_SHADER )"` 修正为 `"RADRAY_ENABLE_D3D12"`。

2. **净化 [`modules/shader/src/client.cpp`](../../modules/shader/src/client.cpp)**：
   - 删除全部 `#if defined(_WIN32) || defined(__linux__)` 预处理器门控与文件末尾的 `#else` 桩实现；移除 `modules/shader/CMakeLists.txt` 中冗余的 `RADRAY_SHADER_COMPILER_FORK` 定义；
   - 使用 `<radray/platform.h>`：在 `RADRAY_PLATFORM_WINDOWS` 下包含 `<radray/platform/win32_headers.h>` 与 `<unknwn.h>`，其余平台由 `<dxc/dxcapi.h>` 引入 `WinAdapter.h`；
   - 在 `client.cpp` 匿名命名空间内定义约 25 行的零平台宏 RAII 包装 `DxcComPtr<T>`（封装 `IUnknown::Release()`、`Get()`、`Put()`），彻底移除 `<wrl/client.h>`、`CComPtr` 与 `ReceiveInterface` 的平台分支；
   - `MarshalIncludePaths` 在 `RADRAY_PLATFORM_WINDOWS` 下使用 `ToMultiByte(path.native())`，在非 Windows 平台直接使用 `IsValidUtf8(path.native())` 校验并拷贝 `path.native()`，消除无谓的 `ToWideChar` 转换分配；
   - `modules/shader/tests/` 中需要真实加载 `dxcompiler` 执行在线编译的测试用例，在运行环境显式声明无编译器运行库时优雅跳过或与离线解码/反射测试分层，而默认开发预设下继续严格断言 `Client::IsAvailable() == true`。

---

### 3.5 Linux 双工具链（GCC + Clang）、构建预设与测试收敛（`cmake/`、`CMakePresets.json`、`tools/`）

1. **新增 `linux-x64-clang` 工具链三元组**：
   - [`CMakePresets.json`](../../CMakePresets.json)：新增 `linux-x64-clang` 隐藏基类预设（`CMAKE_C_COMPILER=clang`、`CMAKE_CXX_COMPILER=clang++`、`RADRAY_DEPENDENCY_TRIPLET=linux-x64-clang`），派生 `linux-x64-debug-clang` 与 `linux-x64-release-clang` 的 configure / build / test 预设（构建目录 `build/linux-x64-clang/Debug` 与 `Release`）；
   - [`cmake/Dependencies.cmake`](../../cmake/Dependencies.cmake)：允许 `linux-x64-gcc` 与 `linux-x64-clang`；
   - [`cmake/dependencies/CMakeLists.txt`](../../cmake/dependencies/CMakeLists.txt)：新增 `linux-x64-clang` 编译器 ID（`Clang`）与目标架构（`x86_64|amd64`）一致性检查；
   - [`tools/build_third_party.py`](../../tools/build_third_party.py)：在 `triplets()`、`toolchain_arguments()` 与预设映射表中加入 `linux-x64-clang`；
   - [`examples/mesh_drawing_pipeline/compile_shaders.py`](../../examples/mesh_drawing_pipeline/compile_shaders.py) 与 `benchmarks/bench_rdg_upload/bench_rdg_upload_gpu.cpp`、`examples/mesh_drawing_pipeline/sample.cpp`：样例与基准默认后端选择统一改为 `#if defined(RADRAY_ENABLE_D3D12)` 选 `D3D12`、否则选 `Vulkan`。

2. **编译警告与测试发现规范化**：
   - [`cmake/Utility.cmake`](../../cmake/Utility.cmake)：在 `radray_default_compile_flags` 的非 MSVC 分支增加 `-Wall -Wextra`（配合必要的第三方头抑制，确保自有代码在 GCC / Clang 下零警告通过）；移除 SIMD 自动探测中的 `CMAKE_SYSTEM_NAME STREQUAL "Linux"` 特判，按统一候选标志列表顺序调用 `check_cxx_compiler_flag`（`"/arch:AVX2"` `"/arch:AVX"` `"/arch:SSE2"` `"-march=native"` `"-mcpu=native"`）。
   - `modules/window/tests/CMakeLists.txt` 与 `modules/gpu_impl/tests/CMakeLists.txt`：
     - 移除 `NO_PRETTY_VALUES` 特判，为 GTest 参数化测试类型补齐清晰的参数命名与打印支持；
     - `test_event_pump.cpp` 与 `test_swapchain.cpp` 按编译期宏 `RADRAY_ENABLE_X11` / `RADRAY_ENABLE_WAYLAND` 条件注册对应协议测试实例，确保全开、仅 X11、仅 Wayland、纯无头四种配置下编译与测试发现均零报错。

---

## 四、分阶段实施与双端（Windows + WSL）验收路线图

| 阶段 | 范围与涉及文件 | 验收标准 |
|---|---|---|
| **`E1` 平台宏基础设施与 `core` 去污染** | `modules/core/include/radray/platform.h`（新增），删除 `linux_surface.h/.cpp`（暂以最小过渡或与 `E2`/`E3` 联编），重构 `text_encoding.h/.cpp`、`dynamic_library.cpp`、`guid.cpp`、`logger.h/.cpp`、`uri.cpp` 及 `modules/core/tests/*` | 全仓源码（除 `platform.h` 与 `win32_headers.h` 外）零 `_WIN32`/`__linux__`/`__APPLE__`；`test_radray_core` 与 `test_inline_vector` 在 Windows（MSVC/ClangCL）与 WSL（GCC/Clang）下全部通过，覆盖 `IsValidUtf8`、UTF-8 ↔ `wchar_t` 边界及 POSIX `"lib"` 前缀动态库名解析。 |
| **`E2` RHI 表面句柄、Vulkan WSI 私有化与外部句柄净化** | `modules/gpu/include/radray/gpu/types.h`、`external_resource.h` 及对应 `.cpp`，`modules/gpu_impl/CMakeLists.txt`、`vulkan_helper.h`、`src/vk/vulkan_wsi.h/.cpp`、`vulkan_impl.cpp`、`external_resource_vulkan.cpp`、`rhi_validation.cpp`、`d3d12_impl.cpp`、`RadRayConfig.cmake.in` | `vulkan_helper.h` 零 `VK_USE_PLATFORM_*`；`gpu_impl/CMakeLists.txt` 消除重复块且 WSI 头包含改为 `PRIVATE`；`SwapChainDescriptor` 使用 `NativeSurfaceHandle{Type, Display, Handle}` 并由 `rhi_validation` 严格校验类型与非空约束；`BorrowedExternalHandle` 公开头无平台 `#ifdef` 且 `external_resource_vulkan.cpp` 主流程无交错 `#ifdef`；`test_radray_gpu` 与离屏 `test_radray_gpu_impl` 双端通过。 |
| **`E3` `window` 协议静态化、可选编译与规范重构** | `cmake/Options.cmake`、`modules/window/CMakeLists.txt`、`native_window.h/.cpp`，迁移 `win32/` 与 `cocoa/` 头至 `src/`，重整 `src/linux/{linux_window,linux_event_pump,xcb_window,wayland_window}.{h,cpp}`，更新 `test_event_pump.cpp` 与 `test_swapchain.cpp` | 移除 `LinuxWindowBackend::Auto`，`X11WindowCreateDescriptor` 与 `WaylandWindowCreateDescriptor` 静态分派；`modules/window/include/` 仅存 `native_window.h` 与 `input.h`；`src/linux/` 严格满足 `.h`/`.cpp` 一一对应与类外函数定义规则；WSL 下验证四组构建矩阵：① 默认 `X11+Wayland`、② `X11=ON, Wayland=OFF`、③ `X11=OFF, Wayland=ON`、④ `BUILD_WINDOW=OFF, X11=OFF, Wayland=OFF`（纯无头）均通过构建与对应 WSI / 事件泵测试，且 `BUILD_WINDOW=ON, X11=OFF, Wayland=OFF` 配置期准确报错。 |
| **`E4` `shader` 纯头文件 DXC 契约与客户端净化** | `cmake/Dependencies.cmake`、`cmake/RadRayPackageChecks.cmake`、`cmake/DependencyCatalog.json`、`modules/shader/CMakeLists.txt`、`modules/shader/src/client.cpp`、`modules/shader/tests/*` | `client.cpp` 零平台编译门控与死分支，使用 `DxcComPtr` 与 `IsValidUtf8`；临时移走或隐藏 DXC 运行库（仅保留 `SDKs/radray_dxc/extracted/include` 与 CMake 配置）时，完整工程仍可成功配置与编译，运行期 `Client::IsAvailable()` 返回 `false` 且离线解码/布局/反射测试全部通过；恢复运行库后 `test_radray_shader` 全量通过。 |
| **`E5` Linux Clang 工具链、`-Wall -Wextra` 清零与安装消费验证** | `CMakePresets.json`、`cmake/Utility.cmake`、`cmake/dependencies/CMakeLists.txt`、`tools/build_third_party.py`、`examples/`、`benchmarks/` | WSL 下 `linux-x64-gcc` 与 `linux-x64-clang` 双三元组完成第三方构建、主工程 Debug/Release 构建、`-Wall -Wextra` 零警告、`RADRAY_INSTALL=ON` 独立前缀安装与外部消费者 `find_package(RadRay)` 验证；Windows `win-x64-debug` / `clangcl` 回归全绿。 |
| **`E6` 长期事实文档同步与文档检查** | `README.md`、`docs/architecture/overview.md`、`core-facilities.md`、`render-rhi.md`、`shader-pipeline.md`、`docs/guide/build-test.md` | 按实际落地代码同步全部长期文档，确保无过时 `LinuxWindowBackend` / `linux_surface` / `NativeHandler` 描述；`python tools/check_docs.py` 与 `git diff --check` 零错误。 |
