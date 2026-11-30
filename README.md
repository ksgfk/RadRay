# RadRay

C++20 实时渲染器。D3D12 + Vulkan 后端，Windows 提供两个后端，Linux 使用 Vulkan，可独立启用 X11 与 Wayland，也支持无头构建，macOS 走 Vulkan-on-Metal。

## 文档

| 我要做什么 | 读哪里 |
|---|---|
| 了解仓库结构、定位子系统 | [docs/architecture/overview.md](docs/architecture/overview.md) |
| 配置、构建、跑测试、拉依赖 | [docs/guide/build-test.md](docs/guide/build-test.md) |
| 性能采样、基准对照与历史测量 | [性能测量](docs/guide/performance.md) |
| 配置 IDE / clangd / 调试器 | [docs/guide/dev-env.md](docs/guide/dev-env.md) |
| 当前设计、术语与取舍 | 从[架构地图](docs/architecture/overview.md)进入所属子系统文档 |
| 整理文档、使用项目 doc / grill 技能 | [文档维护](docs/guide/documentation.md) |
| 查阅开发历史、计划与验收记录 | [历史目录](docs/history/README.md) |

[AGENTS.md](AGENTS.md) 也是长期文档，记录仓库级约束与阅读入口。
长期知识集中在它与 `docs/architecture/`、`docs/guide/`，历史版本由 Git 保存。

当前主线提供 core、window、gpu 契约与 gpu_impl 双后端、[runtime 环境、场景与网格绘制接口](docs/architecture/runtime.md)，以及统一的 shader 编译、反射与布局库。

## 快速开始

Ubuntu x86_64 的 GCC、Clang、系统依赖和无头构建见 [Linux 构建](docs/guide/build-test.md#linux-x86_64)。

```powershell
python tools/fetch_third_party.py restore
python tools/fetch_sdks.py restore
python tools/build_third_party.py build --triplet windows-x64-msvc --config Debug --parallel 8
cmake --preset win-x64-debug
python tools/compile_test_shaders.py --build-dir build/windows-x64-msvc/Debug --config Debug
cmake --build --preset win-x64-debug --parallel 24
ctest --preset win-x64-debug
```

二进制在 `build/windows-x64-msvc/Debug/_build/<Config>/`。
需要将 RadRay 静态链接进 native DLL 并启用 mimalloc 静态覆盖时，使用独立的
[`-staticcrt` 构建路线](docs/guide/build-test.md#静态-crt-与-mimalloc)。

## License

见 [LICENSE](LICENSE)。
