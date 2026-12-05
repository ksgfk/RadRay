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

## License

见 [LICENSE](LICENSE)。
