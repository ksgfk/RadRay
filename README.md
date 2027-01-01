# RadRay

C++20 实时渲染器。Windows 提供 D3D12 和 Vulkan 后端，Linux 使用 Vulkan，提供 XCB 和 Wayland 窗口，支持外部 Xlib 表面和无头构建。macOS 使用 Vulkan-on-Metal。

当前主线提供 `core`、`window`、`gpu` 契约与 `gpu_impl` 双后端、`runtime` 环境/场景/网格绘制接口，以及统一的 `shader` 编译、反射与布局库。

## 快速开始

```powershell
python tools/fetch_third_party.py restore
python tools/fetch_sdks.py restore
python tools/build_third_party.py build --triplet windows-x64-msvc --config Debug --parallel 8
cmake --preset win-x64-debug
python tools/compile_test_shaders.py --build-dir build/windows-x64-msvc/Debug --config Debug
cmake --build --preset win-x64-debug --parallel 24
ctest --preset win-x64-debug
```

二进制输出在 `build/<triplet>/<Config>/_build/<Config>/`。

### 着色器编译器

当前使用 `radray_dxc 1.10.2611.radray.4`（ABI 6，元数据 schema 12）。离线反射和运行时编译只接受 schema 12 的着色器元数据。升级后请从源码重新生成旧版着色器产物、测试数据和编译缓存。运行时编译保留顶点、像素和计算阶段的严格布局约束。Linux 应将 `radray_shader_worker` 与宿主程序放在同一目录。

使用单独解压的 SDK 时，在配置命令中加上 `-DRADRAY_DXC_ROOT=<SDK 根目录>`。测试着色器生成器和 CTest 会使用该配置。直接运行编译工具、示例或基准时，Windows 通过 `. tools/dev_env.ps1 -Triplet windows-x64-msvc -Config Debug -DxcRoot <SDK 根目录>` 设置当前会话，Linux 将 SDK 的 `lib` 目录加入 `LD_LIBRARY_PATH`。

Windows 会优先加载可执行文件旁的 `dxcompiler.dll` 和 `dxil.dll`。如果以前在输出目录部署过这两个文件，升级时应使用同一发布包中的两个 DLL 一起替换。

## 集成测试

Windows 单窗口宿主可参考 [NVIDIA Reflex 下游验收指南](docs/reflex-downstream-testing.md)，分别验证 D3D12 和 Vulkan 的模式切换、限帧、时间戳归属与 PCL Stats。

## License

见 [LICENSE](LICENSE)。
