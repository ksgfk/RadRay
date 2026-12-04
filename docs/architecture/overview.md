> - 适用: 不知道从哪开始；定位某个功能所属的模块与文档
> - 权威: 本文是仓库地图与当前文档入口，子系统契约在对应页面维护
> - 锚点: `CMakeLists.txt`, `modules/CMakeLists.txt`, `cmake/Utility.cmake`, `AGENTS.md`, `.agents/skills/`

# 全局地图

RadRay 是 C++20 实时渲染器，提供 D3D12 与 Vulkan 后端。仓库工作规则见
[AGENTS.md](../../AGENTS.md)，操作入口见[构建与测试](../guide/build-test.md)。

## 目录职责

| 目录 | 内容 |
|---|---|
| `modules/` | core、gpu 契约、gpu_impl 后端、统一 shader、window 和 runtime |
| `shaderlib/` | HLSL 数学、BSDF、光照共享库，目录本身是 include 根 |
| `tools/` | 依赖恢复与手动包准备、文档检查、编译数据库脚本和 shader compile / reflect CLI |
| `benchmarks/` | OBJ 解析、SparseSet 压力与 RDG 上传及帧回收基准 |
| `examples/` | 独立教学程序；[Mesh Drawing Pipeline 样例](../guide/build-test.md#mesh-drawing-pipeline-教学样例) 展示 Scene 输入到离屏 GPU 绘制与 PNG 读回 |
| `cmake/` | 功能与依赖清单、包发现、独立依赖适配、安装导出与构建辅助 |
| `docs/architecture/` | 当前设计、接口边界、术语及必要的设计理由 |
| `docs/guide/` | 使用、开发、验证和文档维护方法 |
| `docs/history/` | 经用户授权保留的计划与开发历史；独立[历史目录](../history/README.md)按需读取 |
| `.agents/skills/` | 随仓库维护的 RadRay doc 与 grill 技能 |
| `assets/` | 被忽略的本地资产根；样例和测试资产通过仓库外渠道分发 |
| `third_party/` | 恢复脚本填充的第三方源码，不手动编辑 |
| `SDKs/` | 依赖准备脚本安装的包与恢复脚本解包的 SDK，不手动编辑 |
| `build*/` | 本机构建产物 |

嵌入式宿主的分配器、模块路径与 profiler 生命周期见 [Core 基础设施](core-facilities.md)。在线编译通过 [Shader pipeline](shader-pipeline.md) 的独立 worker 完成。

## 模块依赖

箭头表示依赖方向，只列自有 target：

```text
gpu       → core                              静态库
gpu_impl  → gpu
shader    → gpu
window    → core
runtime   → gpu_impl, shader
```

`RadRay::gpu` 提供枚举、描述符与抽象接口；`RadRay::gpu_impl` 提供设备工厂、校验层和后端实现。
统一的 `RadRay::shader` 包含编译 client、wire contract、artifact decoder、类型树、布局序列化和家族反射，
不依赖 gpu_impl 或 runtime。shader 的私有实现只在编译时使用 DXC 头文件，构造 client 时才尝试加载编译器运行库。
gpu_impl 接收原始字节码与显式布局，不依赖 shader。发布边界见 [Shader pipeline](shader-pipeline.md)。

交换链与原生表面由 `RadRay::gpu` 的独立扩展声明。Runtime 宿主为每个窗口持有独立的 `SurfacePresenter`，将取得的帧令牌导入同一次 RDG 提交，提交后逐窗呈现。离屏提交可直接运行帧调度器。[交换链与呈现同步](render-rhi.md#交换链与呈现同步) · [多窗口呈现](runtime.md#多窗口呈现)

## Linux 窗口

传给 `NativeWindow::Create` 的 `XcbWindowCreateDescriptor` 或 `WaylandWindowCreateDescriptor`
决定所用窗口实现。实现未编译或连接失败时，工厂返回空值并记录诊断。XCB 描述符提供窗口起始坐标，
Wayland 描述符提供应用 ID，并由合成器决定窗口位置。Wayland 在合成器提供 xdg-decoration 时
按 `Decorated` 请求装饰模式。XCB 窗口宽高范围为 1–65535，坐标范围为 −32768–32767。创建时越界返回空值，后续越界的尺寸或位置请求在通知表面变化前丢弃。[X11 ConfigureWindow](https://www.x.org/releases/current/doc/xproto/x11protocol.pdf#page=152)

`GetNativeHandler()` 按值返回 `NativeWindowHandle`。`NativeWindowType::Xcb` 的 `Display` 是 `xcb_connection_t*`，
`Handle` 编码 32 位 `xcb_window_t`。Wayland 对应 display 和 surface。Windows 的 `Handle` 是 HWND，
Cocoa 的 `Display` 和 `Handle` 分别是 NSWindow 和 content view 的 CAMetalLayer。
这些字段借用原生对象。使用它们创建交换链时，应用按 RHI 约定填入表面类型，并让原生对象活到交换链释放。
见 [RHI 呈现契约](render-rhi.md#原生表面) 和 [Linux 构建](../guide/build-test.md#linux-x86_64)。

宿主派发窗口事件后，可在帧头检查 `!IsVisible() || IsMinimized()`，跳过本帧取帧与呈现，宽高为零时推迟重建。
Win32 使用窗口显示状态与 `IsIconic`。XCB 根据映射状态及 `VisibilityNotify` 报告的完全遮挡更新可见性。
Wayland 在构建用的 xdg-shell 协议和合成器都支持 v6 时，从 configure 读取 `suspended`，合成器恢复重绘后可见性随之恢复。
更早的协议缺少这项通知，FIFO 呈现可能等待合成器恢复重绘。这些查询只反映宿主帧头已知的状态。

Wayland 窗口在 `xdg_surface.configure` 到达时一并应用最新的顶层窗口尺寸和挂起状态。合成器给出的宽或高为零时，该维保留当前逻辑尺寸。显示连接的发送缓冲区写满时，事件泵监听可写事件，恢复后继续发送待处理请求。[xdg-shell 协议](https://gitlab.freedesktop.org/wayland/wayland-protocols/-/blob/main/stable/xdg-shell/xdg-shell.xml) · [Wayland 客户端 API](https://wayland.freedesktop.org/docs/html/apb.html)

窗口事件泵按窗口类型注册窗口。立即模式派发当前事件，延迟模式将应用回调排入队列，派发时检查窗口注册与生存期。Linux 的等待使用显示连接与可唤醒的 eventfd。键盘使用 xkbcommon，文本回调提供 UTF-8。XCB 通过 selection 交换剪贴板文字，Wayland 的 data device 需要合成器提供输入序列号才能设置 selection。XCB 支持全局窗口位置与指针定位，Wayland 由合成器管理位置。应用通过 `GetDesktopCapabilities()` 查询。`GetDpiScale()` 在 Wayland 反映窗口所在输出的整数缩放，在 XCB 读取 Xft.dpi，缺省值为 1。

## 文档索引

| 主题 | 文档 |
|---|---|
| 配置、恢复依赖、构建、测试、编译数据库 | [构建与测试](../guide/build-test.md) |
| 测试取舍、用例形态、GPU 测试约定与 TDD 流程 | [编写测试](../guide/testing.md) |
| 选择基准、Tracy、配对测量、CPU/GPU 与内存口径 | [性能测量](../guide/performance.md) |
| 命名、接口、异常、测试和注释约定 | [C++ 约定](../guide/cpp-conventions.md) |
| IDE、clangd、调试器 | [开发环境](../guide/dev-env.md) |
| 写 HLSL pass、keyword、binding 与 target gate | [Shader authoring](../guide/shader-authoring.md) |
| 文档归属、格式、项目技能与检查 | [文档维护](../guide/documentation.md) |
| 容器、协程、日志、RTTI、数学和 IO | [Core 基础设施](core-facilities.md) |
| HLSL 共享库导航 | [Shaderlib](shaderlib.md) |
| Source contract、wire、target layout 与 compiler 发布边界 | [Shader pipeline](shader-pipeline.md) |
| RHI、后端、barrier 与同步 | [RHI 与后端](render-rhi.md) |
| Runtime 环境、设备、材质核心、Scene 输入、网格命令与多槽帧循环 | [Rendering runtime](runtime.md) |

## 关键代码入口

| 关注点 | 文件 |
|---|---|
| Runtime 后端环境 | `modules/runtime/include/radray/runtime/gpu_env.h` |
| Runtime 设备与队列 | `modules/runtime/include/radray/runtime/gpu_device.h` |
| Runtime 多槽帧循环、RDG、GPU 计时与异步读回 | `modules/runtime/include/radray/runtime/frame_scheduler.h`、`frame_pipeline.h`、`frame_slot.h`、`render_graph_pipeline.h`、`rdg.h`、`readback_queue.h` |
| Runtime 场景存储 | `modules/runtime/include/radray/runtime/scene.h` |
| Runtime 材质资产、实例与渲染快照 | `modules/runtime/include/radray/runtime/material.h` |
| Runtime 材质标签表 / 集合 | `modules/runtime/include/radray/runtime/material_tag.h` |
| Runtime Primitive、MeshBatch 与顶点输入 | `modules/runtime/include/radray/runtime/mesh_batch.h`、`vertex_input.h` |
| Runtime 绘制命令数据 | `modules/runtime/include/radray/runtime/mesh_draw_command.h` |
| Runtime Pass Processor 与命令输出 Context | `modules/runtime/include/radray/runtime/mesh_pass_processor.h` |
| Mesh Drawing Pipeline 教学主流程 | `examples/mesh_drawing_pipeline/sample.cpp` |
| GPU 契约与设备工厂 | `modules/gpu/include/radray/gpu/types.h`、`modules/gpu_impl/include/radray/gpu_impl/factory.h` |
| Shader artifact 解码 | `modules/shader/include/radray/shader/shader_artifact.h` |
| Shader 家族反射 | `modules/shader/include/radray/shader/shader_reflector.h` |
| Shader 布局文件、类型树与成员寻址 | `modules/shader/include/radray/shader/shader_layout.h` |
| Runtime Shader 资产与布局注册表 | `modules/runtime/include/radray/runtime/shader_asset.h`、`modules/runtime/include/radray/runtime/gpu_pipeline_layout.h`、`modules/runtime/include/radray/runtime/pipeline_layout_registry.h` |
| Runtime 资产句柄、事务热替换与帧槽退役 | `modules/runtime/include/radray/runtime/asset_handle.h`、`asset_manager.h` |
| Compiler client | `modules/shader/include/radray/shader/client.h` |

当前能力与限制在各子系统页面说明。
