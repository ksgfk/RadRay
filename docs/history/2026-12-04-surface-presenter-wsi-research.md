> - 适用: 查阅 SurfacePresenter 跨平台 WSI（Win32+D3D12、Vulkan 1.2+、Win32/X11/Wayland 窗口协议及 CAMetalLayer）帧事务、同步与安全退役的规范核查依据
> - 权威: 2026-12-04 外部规范与主流引擎实现调研报告归档（基线 6e01d00b，配套重设计计划见 [2026-12-04-minimal-swapchain-and-surface-presenter-redesign-plan.md](2026-12-04-minimal-swapchain-and-surface-presenter-redesign-plan.md)，原版排版附件见 [2026-12-04-surface-presenter-wsi-research.html](2026-12-04-surface-presenter-wsi-research.html)），不直接作为当前代码契约
> - 锚点: modules/gpu/include/radray/gpu/swap_chain.h, modules/runtime/include/radray/runtime/surface_presenter.h, docs/history/2026-12-04-minimal-swapchain-and-surface-presenter-redesign-plan.md

# SurfacePresenter 的帧事务与安全退役

适用范围为 C++20 实时渲染器、Win32 HWND 的 D3D12 flip-discard 交换链、桌面 Vulkan 1.2+ 的普通非共享交换链，以及原生 CAMetalLayer。核对日期为 2026-12-04。下文的 **契约** 指规范或平台文档给出的保证，**实现证据** 指可定位的源码、测试或有条件的现场报告，**策略** 指本报告给出的后端决策。未经现场复现的驱动行为单独标明。

建议为每笔帧事务分别记录取得的图像、最后一次使用它的 GPU 提交，以及呈现系统对图像和同步对象的使用。以交换链代数标记导入 RDG 的外部纹理。这样，即使 Present 返回错误，Shutdown 仍能从实际发生过的操作找到该等的对象。以下状态表按每个 Presenter 同时至多一笔宿主帧事务、一次 Vulkan Present 调用只交一条链来写。GPU 仍可有多帧在途。

## 一、Win32 · D3D12 · DXGI flip-discard

### 1. Present 返回值能证明什么

**契约**　 `CreateSwapChainForHwnd` 的 D3D12 参数是 DIRECT 命令队列。Present 操作在该呈现队列上发生。每帧 Present 前，当前后备缓冲必须在 `D3D12_RESOURCE_STATE_PRESENT`（与 COMMON 数值相同）。`GetBuffer(i)` 在一次缓冲代数内的编号稳定，当前可写缓冲用 `GetCurrentBackBufferIndex()` 读取。Microsoft 没有公开逐 HRESULT 的「驱动是否插入内部命令、持有哪一个资源」矩阵。成功的 flip 提交也不承诺该帧一定扫描到屏幕，尤其在 interval 0 的队列中，后帧可以替换早帧。[D3D12 Swap Chains](https://learn.microsoft.com/en-us/windows/win32/direct3d12/swap-chains) · [Present](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-present) · [DirectX-Specs 的前缓冲校验与后缓冲同步](https://microsoft.github.io/DirectX-Specs/d3d/ResourceHeaps.html)

以下是正常、非 TEST、未使用 DO_NOT_SEQUENCE 的调用。「准入」指引擎成功等到一次 latency handle 后的本地记账。表中“未规定”表示程序必须允许存在旧引用。它既不证明这次入队，也不证明这次没有入队。每一行仍须保留调用之前 RDG 已提交工作的 fence。

| Present 结果 | 当前调用与队列引用 | 当前后备索引 | 准入与下一步 |
|---|---|---|---|
| `S_OK` · 0 | 呈现请求成功，按呈现队列可能仍在使用旧缓冲处理。 | 正常 flip 轮转。在下次获取时重读。 | 结束本帧。下一帧重新等准入。 |
| `DXGI_STATUS_OCCLUDED` · 0x087A0001 | 表示内容不可见。状态表明文称 flip model 不会返回它。实际收到时，内部工作或旧缓冲引用未规定。 | 无可移植的前进或保持保证。 | 结束此次调用，保留队尾 fence，进入 Occluded。恢复后有限等待下一次准入。 |
| `DXGI_STATUS_MODE_CHANGED` · 0x087A0007 | 桌面显示模式改变，可能出现色彩转换或拉伸。DXGI 建议按新模式 ResizeBuffers。一般状态表未规定本组合必然报告它。 | 未规定。 | 标记重配。查询客户区、输出、格式与色彩空间，回收后重读索引。令牌余额未知。 |
| `DXGI_ERROR_WAS_STILL_DRAWING` · 0x887A000A | DO_NOT_WAIT 遇到本来会阻塞的依赖，本次呈现失败。没有可记作成功的 flip。文档未保证驱动内部完全无工作。 | 正常重试同一当前缓冲。查询确认，禁止自行加一。 | 保留同一笔已录制帧及本地准入，退避后重试 Present，不重跑 RDG、不重复等待。 |
| `DXGI_ERROR_INVALID_CALL` · 0x887A0001 | 无效参数、标志组合或资源状态等程序错误。无法据此推断 GPU 已空闲。 | 无成功轮转可记账。 | 记录原始参数、状态及 debug layer。停止该事务并修正原因。无文档退款规则。 |
| `DXGI_ERROR_ACCESS_LOST` · 0x887A0026 | 官方定义针对失效的 **Desktop Duplication** 接口，不是普通 HWND Present 的约定失面通知。若实际从本调用收到，归入意外错误。 | 未规定。 | 记录调用来源、桌面/窗口代数，查设备移除原因。设备健康时重新验证呈现目标。不要仅凭此码断言 GPU 丢失。 |
| `DXGI_ERROR_DEVICE_REMOVED` · 0x887A0005 | 设备被移除或驱动改变。Present 也可能报告 D3DDDIERR_DEVICEREMOVED。旧设备上的工作不可按成功完成推断。 | 停用旧索引。 | 进入 DeviceLost，读取 GetDeviceRemovedReason、采集 DRED，重建设备及子对象。 |
| `DXGI_ERROR_DEVICE_RESET` · 0x887A0007 | 设备因运行时命令问题被重置，应用须重建设备。 | 停用旧索引。 | 同上。关闭旧链准入，不在旧设备上普通重试。 |
| `DXGI_ERROR_DEVICE_HUNG` · 0x887A0006 | DXGI 将其定义为设备因应用发送的错误命令而挂起，属于应调查的错误。常作为 removed reason 出现。 | 停用旧索引。 | 同上。保留面包屑和原始 HRESULT，避免反复提交同一命令。 |

状态码的高位有意义：`SUCCEEDED(OCCLUDED)` 和 `SUCCEEDED(MODE_CHANGED)` 都为真。先匹配具体值，再处理未知成功状态或失败。Microsoft 的 Present 页面直接列出部分返回值，整个 DXGI 错误枚举并非此调用的逐项承诺。[DXGI_STATUS](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-status) · [DXGI_ERROR](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-error) · [Present flags](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-present)

**关于 NVIDIA、锁屏/UAC 和 #921。** Microsoft 的 MiniEngine 曾在只等待最后一次应用提交的 fence 后释放队列，触发了 #921。修复在最后一次 Present 之后向队列发一个新的 fence 值再等。Dawn 的 D3D12 实现显式接受 OCCLUDED，随后仍推进提交序号并跟踪缓冲。这两项支持「把 Present 纳入队列生命周期」，均不能证明某一 NVIDIA 驱动在非活动桌面返回 OCCLUDED 时一定额外提交了引用特定后备缓冲的包。Wine 测试也区分 Windows 版本和 TEST 路径。**该 NVIDIA 特定因果链未经本报告实机验证。** 要归因，记录前后索引、HRESULT、窗口/桌面状态、队列身份、最后的 RDG 与 Present 后 fence 值、被删对象名称，同一轨迹对照 debug layer 与 PIX/GPUView 队列时间线。[Microsoft 样例 #261 与维护者修复](https://github.com/microsoft/DirectX-Graphics-Samples/issues/261) · [Dawn 固定版本的 Present 和退役代码](https://dawn.googlesource.com/dawn/+/41e4d9a34c1d9dcb2eef3ff39ff9c1f987bfa02a/src/dawn/native/d3d12/SwapChainD3D12.cpp) · [Wine 的 DXGI 测试](https://github.com/wine-mirror/wine/blob/af38a86cfa3d223c22a49fb57ab9f6b764d2612b/dlls/dxgi/tests/dxgi.c#L7936-L7959)

**策略**　 对仍健康的设备，串行化真实 Present 与退役操作，在最后一次可能使用旧缓冲的调用之后向实际呈现队列发新的单调 fence。逐次非 TEST 都 Signal 便于记账。只为 Resize/Shutdown 建立队尾边界时，停止新提交后 Signal 一次也可以。该 fence 证明本队列到该位置为止的工作完成。若其它 direct/compute/copy 队列或 ResizeBuffers1 的每缓冲呈现队列参与，分别等其最后使用，或先以 queue Wait 将依赖汇入最终 Signal。CPU 的 `ID3D12Fence::Signal` 不能作队尾标记。DWM 扫描输出结束、应用 COM 引用释放、未来不会再提交旧命令，均须另行处理。[Queue::Signal](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-signal) · [ResizeBuffers1 的逐缓冲队列](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiswapchain3-resizebuffers1) · [wgpu 配置前单独等待呈现队列](https://github.com/gfx-rs/wgpu/blob/1eaa269dd4d96049b04c705519f678e7be2b0afc/wgpu-hal/src/dx12/mod.rs#L1134-L1148)

```text
停止发放旧代数 Frame；禁止旧 RDG 再提交；等已经进入的 Present 返回
若设备健康，在所有相关队列的最后一次使用之后建立 fence 边界
    检查 Queue.Signal、SetEventOnCompletion 和系统等待结果
    GetCompletedValue == UINT64_MAX → DeviceLost（在 >= target 判断之前）
    超时 → 继续驱动消息与诊断；不释放尚在使用的对象
    所有依赖完成 → 清理命令记录和外部图像引用 → Resize 或 Release
若设备已移除，转设备丢失析构；不等待一个可能永远达不到的普通目标值
```

因此，题设的 Signal + 等待对健康设备的**已覆盖队列工作**充分。若只覆盖一个队列、尚有线程能提交、遗漏引用，或 Signal/等待失败，则不充分。每帧等待 fence、重置所有 allocator、等待扫描结束都不是 Resize 的通用必要条件。allocator 只能在对应 GPU 工作完成后重置。重置动作自身不排空队列。D3D12 RTV 是描述符槽位，应作废并在新资源上重写。它没有独立 RTV COM 对象可供 Release。[Allocator::Reset](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset) · [Fence::GetCompletedValue](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-getcompletedvalue) · [ResizeBuffers](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-resizebuffers)

### 2. Occluded、最小化与 TEST

| 当前状态与输入 | 调用与下一状态 |
|---|---|
| Ready。真实 Present 返回 OCCLUDED | 保存上次队列使用，停止绘制，进入 Occluded。可注册遮挡状态通知或用低频定时器唤醒。 |
| 任意状态。IsIconic、明确隐藏、SIZE_MINIMIZED 或客户区任一维为零 | 转 Suspended，跳过 Acquire、latency wait 和逐帧 Present。继续 Win32 消息泵。不要以「完全被别窗覆盖」推导 IsIconic。 |
| Occluded。收到通知/定时器，窗口有可绘制尺寸 | 调 `Present(0, DXGI_PRESENT_TEST)`。仍 OCCLUDED 则继续等待。S_OK 则复核尺寸、按需重配、回 Ready。设备丢失走独立分支。 |
| Suspended。恢复或显示 | 重读 GetClientRect 和输出配置。只有先前确实处于遮挡探测状态才需要 TEST。下一次真实 Present 仍可再次报告遮挡。 |

TEST 的契约是检测状态、不给输出呈现该帧。Microsoft 要求仅用于退出 idle 的探测。没有真实 flip 可推进，应用不改索引、不发放或结算准入，也不先等 latency handle 再做 TEST。Wine 的测试在耗空令牌后执行 TEST，没有随之出现新的信号。API 未承诺驱动执行零条内部 GPU 命令，也没有给 TEST 定义内核计数增减。它无法用作 fence 或资源退役证明。恢复、状态探测和 Present 期间保持消息泵可运行，避免 UI 线程与渲染线程互等。[DXGI_PRESENT_TEST](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-present) · [官方遮挡等待流程](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/waiting-when-occluded) · [RegisterOcclusionStatusWindow](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgifactory2-registerocclusionstatuswindow)

### 3. Frame Latency Waitable Object 的可实现账本

**契约**　 在带 `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` 的链上获取 HANDLE，用链自己的 SetMaximumFrameLatency 配置排队深度，默认 1。采用这套节流机制时，**包括首帧**，在开始为该帧渲染前等待。系统随呈现管线进展重新给出准入。HANDLE 控制 CPU 提前渲染的程度，不表示某个 GPU allocator 可重置。用完 CloseHandle。最大延迟是 API 参数，不能从它推出运行中某一时刻内核对象的确切计数。[GetFrameLatencyWaitableObject](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-getframelatencywaitableobject) · [SetMaximumFrameLatency](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-setmaximumframelatency) · [Microsoft 低延迟指南](https://learn.microsoft.com/en-us/windows/uwp/gaming/reduce-latency-with-dxgi-1-3-swap-chains)

**实现证据**　 Wine 的 FLIP_DISCARD 测试覆盖 D3D12。新链默认配置下，零超时等待第一次成功、第二次超时。上限由 1 调到 3 后可再成功两次。正常真实 Present 对应后续发信，阻塞 GPU 队列可把发信推迟到调用返回之后。最小化用例中真实 OCCLUDED 也预期重新发信，TEST 则不会。测试显式标有早期 Windows 的不同结果。wgpu D3D12 为成功等待和实际 Present 分别记数，discard 有独立路径。这是可核查的行为依据。Microsoft 公共 API 没有提供按 HRESULT 查询、返还或重建内核令牌的操作。[Wine 的初值、遮挡与队列阻塞用例](https://github.com/wine-mirror/wine/blob/af38a86cfa3d223c22a49fb57ab9f6b764d2612b/dlls/dxgi/tests/dxgi.c#L7848-L8007) · [wgpu 的获取与丢帧](https://github.com/gfx-rs/wgpu/blob/1eaa269dd4d96049b04c705519f678e7be2b0afc/wgpu-hal/src/dx12/mod.rs#L1383-L1421)

| 已成功等待之后 | 内核侧能依赖的事实 | 本后端的下一步 |
|---|---|---|
| 正常 S_OK | 该次 wait 已经完成。下一次准入取决于 DXGI 的进展。Present 返回时没有同步退款保证。 | 清除本地 held。下一帧正常等。 |
| WAS_STILL_DRAWING | 此次呈现失败。没有该错误对应的通知或补发令牌契约。 | 保留 held 和同一帧，确认当前索引后有限退避重试。如索引改变则终止旧帧并重配。 |
| 真实 OCCLUDED | 没有公布逐驱动的补发时间或计数。存在真实调用重新发信的对照测试。 | 关闭旧帧、转 idle。恢复后有限等一次。持续无进展时诊断，必要时受控重建链。不要既永久复用 held，又不断消耗补发信号。 |
| 决定跳帧，完全没调 Present | wait 已发生。没有新呈现驱动补发。 | 优先把取消判定放在 wait 之前。已经等待则保留一个本地 held 给同链下一次真实帧，重查索引与代数。已做的 GPU 工作照常退役。 |
| 随后同链 ResizeBuffers | HANDLE 属于同一交换链。Microsoft 样例在建链分支取柄、在 resize 分支沿用。没有「resize 自动补令牌」契约。 | 停用旧图像，保留同链已取得的未用准入。不要求 Close/Get。也可有序更换自有 HANDLE，但重新 Get 不会重置底层节流状态。 |
| Release 旧链并创建新链 | 两条链的准入独立。 | 先通知并退出等待者，关闭旧 HANDLE，清除 held。获取新 HANDLE，按首帧规则开始。 |

等待器只在 `WAIT_OBJECT_0` 时置 held。超时交还给调度器，alertable wait 的 `WAIT_IO_COMPLETION` 继续按剩余期限等，`WAIT_FAILED` 记录 GetLastError。消息、停机事件、交换链代数变化都可唤醒调度器。不要用 ReleaseSemaphore 人工补计数，不要把探测用的零超时成功等待当作无副作用查询，也不要从另一线程 CloseHandle 来中断等待。对余额未知的恢复路径用有限等待和设备健康检查。可在安全边界换链，重新获得已知的首帧状态。[Windows 等待契约](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitforsingleobjectex) · [Microsoft 样例的 resize 与建链分支](https://github.com/microsoft/Windows-universal-samples/blob/main/Samples/LowLatencyInput/cpp/Common/DeviceResources.cpp)

### 4. ResizeBuffers、重建与呈现模式

| 变化 | 实现动作与前置条件 |
|---|---|
| 宽、高、缓冲数、支持的像素格式 | 可原地 ResizeBuffers。BufferCount=0 保留数量，DXGI_FORMAT_UNKNOWN 保留格式。flip 的缓冲数 2–16，单采样、Quality=0。新格式须是 flip 支持的格式，例如 R8G8B8A8_UNORM、B8G8R8A8_UNORM、R10G10B10A2_UNORM、R16G16B16A16_FLOAT。HWND 宽或高参数 0 表示让 DXGI 取客户区对应尺寸。窗口真实零尺寸时策略为暂停。 |
| SwapChainFlags | 参数给出希望生效的位集合，0 没有「保留原标志」的通用含义。默认传 GetDesc1 生效 flags。可变标志按各自规则处理。并非全部按位相同才合法。 |
| 增删 ALLOW_TEARING 或 FRAME_LATENCY_WAITABLE_OBJECT | 两者均应销毁重建。微软低延迟指南明确 waitable 位与创建时不同会报错，VRR 指南也要求在 resize 保留 tearing 位。仅改变最大帧延迟可调用 SetMaximumFrameLatency。 |
| DXGI_SCALING、SwapEffect、AlphaMode、目标 HWND | 属于创建描述/目标，ResizeBuffers 没有这些参数。要改变它们需重建。 |
| 色彩空间、HDR 输出 | 当前链与格式支持时，CheckColorSpaceSupport 检查 PRESENT 位后 SetColorSpace1 即可。需要 HDR10/scRGB 等另一种格式时可先原地改格式，再检查/设置色彩空间及所需元数据，重建 RTV/渲染目标格式相关 PSO。移动到另一显示器或重配后重查支持。 |

**执行顺序。** (1) 串行化该窗口呈现、取消或收回旧帧和 RDG 借用，等各队列最后使用完成。(2) 释放 GetBuffer 得到的所有接口、视图包装、图缓存、待销毁列表、可能保存旧资源的互操作对象。丢弃会再提交旧资源的命令列表。纯 D3D12 作废旧 RTV 描述符，互操作 D3D11/D2D 时解除绑定，按需 ClearState/Flush。适用 GDI 兼容链时归还未释放的 DC。(3) 调 ResizeBuffers 并检查 HRESULT。失败时保持重配状态，重新查询仍有效的链，不能发布半更新的图像数组。(4) 成功后重新 GetBuffer、生成 RTV、读当前索引，更新尺寸依赖资源，再发布新代数。改变真正的 DXGI 全屏状态后须在下一次 Present 前 ResizeBuffers。单纯改窗口样式的无边框策略按实际尺寸事件处理。[ResizeBuffers 前置条件](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-resizebuffers) · [DXGI_SWAP_CHAIN_DESC1](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ns-dxgi1_2-dxgi_swap_chain_desc1) · [标志的逐项限制](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/ne-dxgi-dxgi_swap_chain_flag) · [waitable 位不可改](https://learn.microsoft.com/en-us/windows/uwp/gaming/reduce-latency-with-dxgi-1-3-swap-chains) · [SetColorSpace1](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiswapchain3-setcolorspace1)

**同一 HWND 换链。** 一个 HWND 同时只允许一个 flip 模型链。停止生产者，若处于 DXGI 全屏先 SetFullscreenState(FALSE, nullptr)，把其后可能的队列工作也纳入最后的排空，释放所有后备缓冲及所有版本的链接口/持有者，再 CreateSwapChainForHwnd。微软专门提示的延迟销毁陷阱指 **D3D11**，其同步强制销毁顺序涉及释放引用、ClearState、Flush。D3D12 使用实际队列 fence 和 COM 生命周期，没有对应的 D3D12 immediate-context Flush。失败时记录具体 HRESULT，检查旧链引用、窗口有效性及线程、设备原因。INVALID_CALL 或 E_ACCESSDENIED 不能单独诊断出延迟销毁。不要靠固定 sleep 或销毁 HWND 来代替排空。[CreateSwapChainForHwnd 的单链限制](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgifactory2-createswapchainforhwnd) · [D3D11 延迟销毁](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-flush) · [D3D12 全屏最终释放](https://learn.microsoft.com/en-us/windows/win32/direct3d12/swap-chains)

| 窗口化或无边框模式 | 合法调用与显示含义 |
|---|---|
| VSync | `Present(1, 0)`。不得带 PRESENT_ALLOW_TEARING。即使创建链时已允许 tearing，也可逐帧关掉。 |
| interval 0，不请求 tearing | `Present(0, 0)` 或 `Present(0, DO_NOT_WAIT)`。后者只改变 CPU 遇阻时的返回行为。DWM 仍可能按刷新节奏合成，旧帧可被替换。所谓「非 VSync」在这里表示应用没请求等待一个垂直间隔。 |
| interval 0，允许 tearing / VRR | 先经 IDXGIFactory5::CheckFeatureSupport 查询 DXGI_FEATURE_PRESENT_ALLOW_TEARING，再用 SWAP_CHAIN_FLAG_ALLOW_TEARING 建 flip 链。调用 `Present(0, PRESENT_ALLOW_TEARING)`，可按需要再 OR DO_NOT_WAIT。只用于窗口化/无边框，DXGI 全屏状态禁止。interval 非零也禁止。合法性不保证面板此时启用 VRR 或一定出现撕裂。 |

DXGI 1.4 路径须能在不支持 Factory5 特性查询时关闭 tearing。若用无边框实现全屏，管理好 Alt+Enter，避免意外进入 DXGI 全屏状态再使用 tearing。[DXGI_PRESENT 组合条件](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-present) · [Microsoft VRR 指南](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/variable-refresh-rate-displays)

## 二、Vulkan 1.2+ · 获取、呈现与退役

基础路径假定已启用相应平台 surface 扩展和设备扩展 VK_KHR_swapchain。maintenance1、present_id/wait 及其第 2 版均要分别检查扩展、依赖及 feature，不能从 Vulkan 1.2 或更高版本号推断支持。以下使用当前生成规范的 **KHR 拼写**列出已提升结构的 VUID。对应 EXT 结构/命令是别名，老 SDK 的报错前缀可能显示 EXT。[KHR maintenance1](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_swapchain_maintenance1.html) · [EXT maintenance1](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_swapchain_maintenance1.html)

### 1. 两种二进制信号量的复用条件

| 对象 | 尺寸与归属 | 再使用的证明 |
|---|---|---|
| imageAvailable，即 acquire semaphore | 每个在途帧槽一个。 | 槽上一次等待此 semaphore 的提交已完成，例如 slot.submitFence 已发信。此时二进制 wait 已消费 signal，可再交给 Acquire。若上一次成功 acquire 被取消，则必须先处理那个尚未消费的 signal。 |
| renderFinished，即 release / present-wait semaphore | 每条链按 vkGetSwapchainImagesKHR 返回的**实际**图像数分配，选择 `renderFinished[imageIndex]`。 | 再取得同一 index，且本次 acquire 的 fence 已等到，或本次图形提交先 wait acquire 再 signal renderFinished，使新 signal 在旧 present wait 完成后执行。单有 CPU 上返回的 index 不够。 |
| submitFence 与 presentFence | 前者跟踪渲染提交，后者在 maintenance1 下跟踪呈现资源。 | 前者可回收帧槽。后者可回收与该呈现相关的资源。把 CPU 帧号用作两个 semaphore 的共同索引缺少后者的完成证明。 |

这是一种满足有效用法的分配方案。规范要求的是同步条件，允许用有完成证明的对象池等其它方案。Acquire 的 semaphore 须未发信且没有未完成的 signal/wait，且为 binary。Present 等待的也是 binary，其来源 signal 与依赖必须已提交。可在内部 RDG 用 timeline semaphore，再通过最终提交衔接 WSI binary。[Acquire 的 VUID 01286、01779、01780、03265](https://docs.vulkan.org/refpages/latest/refpages/source/vkAcquireNextImageKHR.html) · [Present 的 VUID 01294、03267、03268](https://docs.vulkan.org/refpages/latest/refpages/source/vkQueuePresentKHR.html) · [VUID-vkQueueSubmit-pSignalSemaphores-00067 与 Khronos WSI 指南](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html)

```text
等 slot 上次实际提交完成；acquire 使用已清洁的 slot.imageAvailable
acquire 返回 SUCCESS 或 SUBOPTIMAL → 记录 (generation, index, acquirePending)
RDG 第一次用图像前安排 acquire wait；wait stage 覆盖最早访问及布局转换
    做所需的布局、访问和跨队列依赖；若独占共享且队列族不同，做所有权移交
最后一次写入后转 PRESENT_SRC_KHR，signal renderFinished[index]
在确定要提交时才 reset slot.submitFence；成功提交后把该 fence 记为在途
在支持此 surface 的队列 Present，wait renderFinished[index]；单独登记呈现结果
```

不可在 Acquire 前无条件 reset 槽 fence 后因 OUT_OF_DATE 提前返回，否则下次会等待一个从未送进队列的 fence。Submit 自身若失败，也不能把已 reset 的 fence 记作在途。恢复时按实际已提交的操作处理 acquire。首次使用的新图像不要假定已有 PRESENT_SRC_KHR 布局。跨队列族也可以创建并正确使用 CONCURRENT 共享模式。[VkPresentInfoKHR 的图像与布局 VUID 01430](https://docs.vulkan.org/refpages/latest/refpages/source/VkPresentInfoKHR.html) · [Khronos 重建教程的 fence 死等示例](https://docs.vulkan.org/tutorial/latest/03_Drawing_a_triangle/04_Swap_chain_recreation.html)

| vkAcquireNextImageKHR | 是否取得 image。传入的 semaphore / fence | 下一步 |
|---|---|---|
| VK_SUCCESS | 是。非空同步对象的发信操作已提交，宿主返回时可能尚未发信。 | 记录 index，提交消费 acquire 的工作。 |
| VK_SUBOPTIMAL_KHR | 是。与 SUCCESS 同样产生发信义务。 | 正常完成或显式取消此帧，再评估重配。 |
| VK_NOT_READY | 否。timeout=0 时暂无可用图像，同步对象保持调用前状态。 | 不读取输出 index。稍后用同一干净 semaphore 重试。 |
| VK_TIMEOUT | 否。期限内未取得图像，同步对象不变。 | 保持槽空闲，泵事件，有限退避。 |
| VK_ERROR_OUT_OF_DATE_KHR | 否。同步对象不变。 | 停止从该链获取。同一设备上可把该 semaphore 用于新有效链。 |
| VK_ERROR_SURFACE_LOST_KHR | 否。同步对象不变。 | 退役旧链并重建 surface。若继续使用同一健康设备，该 semaphore 可复用。 |

WSI 正文明文规定，未成功取得图像时，传入的 semaphore 和 fence 均不受影响。只有 SUCCESS、SUBOPTIMAL 取得了图像。它不替调用者修复原本就非法的同步对象，也不适用于拿旧设备的句柄到新设备上使用。[WSI 的 Acquiring Presentable Images 正文](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html#vkAcquireNextImageKHR)

### 2. 成功获取后，RDG 尚未提交就取消

| 后续目的 | 归还或终止 image 的方式 | acquire semaphore 的处理 |
|---|---|---|
| 有 maintenance1，继续用原链 | feature 已启用、index 仍是 acquired 且设备对 image 的使用全部完成时，调用 vkReleaseSwapchainImagesEXT/KHR。**从未提交任何 image 使用时，即使 acquire semaphore 还没有被队列 wait，也可 release。** 不需布局转换。 | release 没有 semaphore 参数，不会消费或取消 acquire signal。复用前在可用队列提交一次确实含该 wait 的空工作批次，并等其 fence。随后可复用原对象。 |
| 无 maintenance1，继续用原链 | 核心 WSI 没有 release-only 操作。可保留这一笔 acquisition 留给后续帧，或提交最小工作并合法 Present 归还。新图像或布局未知时必须建立 PRESENT_SRC_KHR 及必要的队列族所有权，不能直接假呈现。 | 最小提交 wait acquire，完成必要转换，signal renderFinished[index]，再 Present 等后者。若已经能证明布局和所有权正确，也可由 Present 直接 wait acquire，此时须按 **present-wait** 的生命周期跟踪它，不能照常按帧槽立即复用。 |
| 任一配置，确定弃用整条链 | 原链可带着 acquired 但无未完成使用的图像退役、最终销毁。规范没有「销毁前每张 acquired image 都必须再 Present」的条件。要等此前所有图像工作与呈现资源完成。 | 用带 fence 的 wait-only 提交单独消费 semaphore 后，可复用也可销毁。若另有证据证明所有引用及发信操作都已完成，已发信的 binary 也可直接销毁。其发信状态本身不妨碍销毁。要**复用**它则仍须消费 signal。 |

实现中最简单的一条保守路径是 `submit(wait=acquire, stages=ALL_COMMANDS, commandBufferCount=0, fence=drained)` → 等 drained → release 或销毁。这里是有一个提交批次且带一个 wait，不能用 submitCount=0 的纯 fence 代替。直接 release 必须能证明该 index 的设备使用已完成，检查时也包括以前帧的工作。刚返回 index 本身不能提供这项证明。如先 release，须把未消费的 semaphore 移出可复用池。禁止把仍可能被 WSI 发信的 semaphore 直接销毁。仅等渲染队列 idle 也不能代替从未接入该队列的 acquire signal。设备丢失单独处理。[vkReleaseSwapchainImagesKHR](https://docs.vulkan.org/refpages/latest/refpages/source/vkReleaseSwapchainImagesKHR.html) · [VUID-VkReleaseSwapchainImagesInfoKHR-pImageIndices-07785 / 07786](https://docs.vulkan.org/refpages/latest/refpages/source/VkReleaseSwapchainImagesInfoKHR.html) · [VUID-vkDestroySemaphore-semaphore-05149](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroySemaphore.html) · [销毁交换链 VUID 01282](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroySwapchainKHR.html)

### 3. oldSwapchain 与呈现 fence

| 旧链状态 | 创建下一条链 |
|---|---|
| 同设备、同一有效 surface/原生窗口、旧链未 retired。尺寸/配置改变、SUBOPTIMAL 或 OUT_OF_DATE | 可以传 oldSwapchain。OUT_OF_DATE 只表示该链已不适用于当前 surface 配置，与 retired 是两个状态。重新查询 capabilities、格式及模式。 |
| 已用作 oldSwapchain，或刚刚带它创建新链失败 | **调用创建就使旧链 retired，即使新链创建失败。** 不得再 acquire，不得作为下一次的 oldSwapchain 重传。收尾并销毁残存代数，再以适当的空 oldSwapchain 重试。已 acquired 的旧图仍可在有效时呈现。若旧链已 OUT_OF_DATE，这条路也会失败。 |
| SURFACE_LOST、新原生窗口、换设备 | 终止旧目标，先清理其全部链，再销毁旧 surface。重建后复核队列族对新 surface 的支持，以 VK_NULL_HANDLE 建链。禁止把另一设备/另一窗口的旧链接过来。旧 native window 有时仍能创建新 surface，能否成功取决于失效原因。 |

VUID 01933 的字面条件是“与 surface 指向的原生窗口关联的未退役链”。字段正文描述的是当前关联于 surface 的旧链。上表选择在 surface 代数更换时切断交接，尤其不能用重新创建的 VkSurfaceKHR 复活 lost 链。销毁 surface 前必须销毁其所有 swapchains。[VkSwapchainCreateInfoKHR 的 oldSwapchain 正文及 VUID 01933](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainCreateInfoKHR.html) · [Acquire VUID 01285](https://docs.vulkan.org/refpages/latest/refpages/source/vkAcquireNextImageKHR.html) · [vkDestroySurfaceKHR，VUID 01266](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroySurfaceKHR.html)

**有 maintenance1 的 Present。** 每次为该链提供一个未发信、未关联未完成命令的 presentFence，保存到该代数的退役记录。其发信点覆盖本次呈现的队列操作，以及呈现引擎取得所需对象载荷引用的时刻。它可能早于实际显示。它与 RDG submitFence、presentId 分开管理。[VkSwapchainPresentFenceInfoKHR 的完整保证及 VUID 07757、07758、07759](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainPresentFenceInfoKHR.html)

| 单链 vkQueuePresentKHR 结果 | renderFinished 的 wait / presentFence | 事务处理 |
|---|---|---|
| SUCCESS / SUBOPTIMAL | 呈现已排队。登记 wait 和有效的 presentFence，之后等它发信。 | 释放本次 acquisition 的宿主所有权。SUBOPTIMAL 另触发配置复核。 |
| OUT_OF_DATE / SURFACE_LOST | **规范明文规定队列操作仍视为已入队**，指定的 binary wait 仍会执行。对已提供的有效 presentFence，按已入队的呈现操作跟踪，它应在规定的资源安全点发信。允许 vkWaitForFences。不要当作“未提交”reset、重用、销毁，也不能另交第二个 wait 消费同一个 semaphore。 | 该帧无可等待的成功显示 ID，但保留 fence 并分别触发换链/换面。用有限等待监控异常。 |
| 因未能入队返回 OUT_OF_HOST_MEMORY / OUT_OF_DEVICE_MEMORY | 规范要求调用引用的资源、同步原语状态不变。此时没有新 fence signal，也没有消费 renderFinished。 | 保留 acquired image 与未消费的依赖。可修复后重试同一事务，或 drain 后释放/退役。不要等待这次未提交的 fence。 |
| DEVICE_LOST | 不能按正常在途完成推理。 | 停止发新工作，执行设备丢失收尾，避免永久等待。 |

队列操作仍入队是 vkQueuePresentKHR 的明文。错误路径的 fence 结论来自将这一条与 present-fence 的发信定义合读。多链调用有整体返回码和 `pResults[i]`，要逐链保存结果和 fence。按单链发起可消除成功 ID 归属的歧义。**驱动反例。** 有开发者在 Linux、RTX 4070、驱动 610.57.04 上报告，先获取多张图再逐张提交，连续 OUT_OF_DATE 后并非每个 fence 都发信。这是特定复现报告。工程上可限制同一链未交还的 acquisition 数、停止对过期链追加呈现。等待超时保留对象并输出设备/驱动/代数轨迹，不能把超时视为销毁许可。[vkQueuePresentKHR 的失败与入队条款](https://docs.vulkan.org/refpages/latest/refpages/source/vkQueuePresentKHR.html) · [present fence](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainPresentFenceInfoKHR.html) · [NVIDIA 论坛的复现程序与环境](https://forums.developer.nvidia.com/t/vk-khr-swapchain-maintainance1-present-fences-dont-get-signaled-after-multiple-out-of-date/382630)

**退役判据。** 对某次 present 的 wait semaphores，规范允许在该次调用**至少一个关联 fence** 发信后销毁。若 semaphore 还有其他提交使用，另须覆盖它们。对旧链，若每笔已入队 present 都挂了 fence，等引用该链的**全部**过去呈现 fence，再确认所有 acquired images 的图形/拷贝/跨队列使用完成、acquire 义务已结清、没有宿主线程再用对象，即可销毁视图/帧缓冲、该代 semaphore、swapchain 和相应 fence。相同队列对同一链的 present fence 按序发信，所以可用最后一个证明此前都已发信。多队列、漏挂 fence 或跨链不能机械照搬。只有在使用这种逐笔 fence 方案时才需要这组证据，等到扫描结束或整个设备空闲并非必要条件。实现可继续保有正在显示的图像内存。[present fence 的顺序与销毁条款](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainPresentFenceInfoKHR.html) · [旧链销毁的 VUID 01282](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroySwapchainKHR.html) · [销毁 semaphore](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroySemaphore.html)

### 4. 无 maintenance1 时，present_wait 与 WaitIdle 各能证明什么

**单靠 vkWaitForPresentKHR 不是任意 Shutdown 的证明。销毁 VUID 也没有强制必须调用某个 WaitIdle 函数。** VUID-vkDestroySwapchainKHR-swapchain-01282 要求已取得图像的使用完成。VUID-vkDestroySemaphore-semaphore-05149 要求引用它的已提交批次完成。present_wait 追踪显示进度，旧版还禁止在 retired 链上等待。末帧可能被替换、可能 OUT_OF_DATE、可能有未呈现的 acquisition 或其他队列工作。不能只等一个最终 ID 就释放整条链及其所有同步对象。[vkWaitForPresentKHR](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresentKHR.html) · [vkDestroySwapchainKHR](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroySwapchainKHR.html) · [vkDestroySemaphore](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroySemaphore.html)

| 场景 | 可以实现的路径 |
|---|---|
| 正常帧，链仍活跃 | 按 image 分配 release semaphore，以同图重新 acquire **并等待**作为上次呈现使用完成的证明。无需 idle。 |
| 同一 surface 换链，未来仍会输出 | Khronos 样例让旧代与未决 present semaphores 留在退役队列，直到能用新链同图的后续 acquire fence 证明**新链首个 present**完成，再清理旧代。连续换链时保留整批旧代。新链首次 Present 返回、首次 Submit 完成，都还不够。 |
| 窗口关闭，未来没有新帧 | 停止提交，先 drain 未消费的 acquire，再对实际呈现队列及所有使用图像的队列 WaitIdle，或使用 vkDeviceWaitIdle 作为粗粒度收尾。无需依赖未来再显示一帧。区分以下规范版本和指南措辞。 |

**一个容易漏掉的规范差异。** Khronos Guide 明说传统 unextended Vulkan 的 WaitIdle 用法存在理论证明缺口，实际应用普遍采用。同一 Guide 推荐用显式 present fence。另一方面，当前 Vulkan-Docs 的 WSI **在编译成不含 EXT maintenance1 的文本时**，明确将 vkQueuePresentKHR 对 vkQueueWaitIdle 的行为定义为隐式、由实现管理的 fence payload，覆盖 present 队列操作和呈现引擎取得引用。维护者也确认这段文字旨在覆盖无扩展的旧式 WaitIdle 后销毁。全扩展版 vkQueueWaitIdle 页面按“接受 fence 的提交”定义，且注明 Present 能通过 pNext 接收 fence。当前无扩展文字给上述 idle 兜底提供依据，后端注释宜标明采用的规范版本。面向历史 Vulkan 1.2 实现，不宜把 Guide 所说的实践或某版验证层未报警说成所有旧文本的一致保证。启用 maintenance1 的路径直接逐笔等 fence。无论哪条路径，不能用随后任意一次普通 queue submit 的 fence 代替呈现资源完成证明。[Khronos Guide 的 Shutdown 说明](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html) · [固定版本 WSI 中的条件文本](https://github.com/KhronosGroup/Vulkan-Docs/blob/33d3353757d83d6aca683120114fe74cc4eaf8fb/chapters/VK_KHR_surface/wsi.adoc#L7496-L7532) · [规范维护者对隐式 fence 的解释](https://github.com/KhronosGroup/Vulkan-Docs/issues/2838) · [vkQueueWaitIdle](https://docs.vulkan.org/refpages/latest/refpages/source/vkQueueWaitIdle.html) · [重建样例](https://docs.vulkan.org/samples/latest/samples/api/swapchain_recreation/README.html)

### 5. 动态 VSync 与 present ID

**按模式切换的前置条件。** 使用匹配的 surface_maintenance1 实例扩展及 get_surface_capabilities2 查询路径，启用 swapchain_maintenance1 设备扩展和 feature。枚举目标 surface 的模式。在 VkPhysicalDeviceSurfaceInfo2KHR 输入链挂 VkSurfacePresentModeEXT，以起始 presentMode 查询输出 VkSurfacePresentModeCompatibilityEXT，按返回数量取兼容列表。分别查候选模式的图像数、必要的 scaling 限制，选择共同可用的配置。建链时挂 VkSwapchainPresentModesCreateInfoEXT，含默认模式，且列表是上述兼容集的子集。Present 时挂 VkSwapchainPresentModeInfoEXT，为每条链选择其创建列表中的一个模式。省略时沿用当前模式。FIFO 必备。Wayland 还要求提供 MAILBOX。能分别枚举到两种模式仍不足以保证可原地互切。目标不兼容时重建。FIFO 转 MAILBOX/IMMEDIATE 时已排队的 FIFO 图像可能仍须按原节奏呈现。MAILBOX 可替换排队帧但保持垂直消隐更新，IMMEDIATE 则允许撕裂。[兼容性查询与 EXT 设计](https://docs.vulkan.org/features/latest/features/proposals/VK_EXT_swapchain_maintenance1.html) · [建链 VUID 07762、07763、07764](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainPresentModesCreateInfoKHR.html) · [每次呈现 VUID 07760、07761](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainPresentModeInfoKHR.html)

| ID 问题 | KHR_present_id + KHR_present_wait | KHR_present_id2 + KHR_present_wait2 |
|---|---|---|
| 作用域 | 每个 VkSwapchainKHR 初始关联值为 0。每个新提交的非零 ID 必须大于同链此前传入的非零 ID。0 表示此帧无 ID。 | 同样按链。同一链上两代扩展共享 64 位 ID 命名空间。新 swapchain 即使传 oldSwapchain 也可从 1 开始。建议按尝试递增，失败不回退。 |
| 启用条件 | 启用相应设备扩展与 presentId/presentWait features，Present 的 pNext 关联非零 ID。 | 除设备扩展和 presentId2/presentWait2 features，还要为该 surface 查询 presentId2Supported 和 presentWait2Supported。建链 opt-in 对应 PRESENT_ID_2_BIT_KHR 和 PRESENT_WAIT_2_BIT_KHR。 |
| 单链 Present 返回 SUCCESS / SUBOPTIMAL | 呈现已接受，可在未 retired 的链上等待该 ID。旧版等待的是链的关联值 ≥ 目标。 | 可等待该请求。VUID-vkWaitForPresent2KHR-presentId-10817 明确要求原请求返回非错误值，SUBOPTIMAL 属于非错误。 |
| 单链 Present 本次返回 OUT_OF_DATE | 没有可依赖的成功显示记录。旧版没有 10817 这条 VUID，不能指望等失败 ID 会成功或准确反映本帧。实现策略是不入可等待 ID 表。 | 不得以该失败请求的 ID 调用 wait2，触犯 10817。即便其 presentFence 最终发信，这个规则仍成立。 |
| 已成功登记的请求，等待前或期间才变 OUT_OF_DATE | 等待可返回 SUCCESS（已交给呈现引擎）或 OUT_OF_DATE。超时也要单独处理。旧版 VUID 04997 禁止对 retired 链发起等待。 | 也可返回 SUCCESS / OUT_OF_DATE 或 TIMEOUT。目标是呈现引擎开始生效或请求被替代。参数描述为未 retired 的链。收尾时先停止发起新 wait，再 retire，建新链可能等待已在进行的 wait2。 |

ID 可用于 pacing、限延迟和统计。对可替换的呈现模式，wait 完成也不证明每一帧真的被用户看见。源码中宜以 `(generation, presentId)` 为键，只有 API 接受的请求才能进入可等待表。[VkPresentIdKHR，VUID 04999](https://docs.vulkan.org/refpages/latest/refpages/source/VkPresentIdKHR.html) · [VkPresentId2KHR，VUID 10819、10820](https://docs.vulkan.org/refpages/latest/refpages/source/VkPresentId2KHR.html) · [旧版 wait](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresentKHR.html) · [wait2，VUID 10814–10817](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresent2KHR.html)

## 三、Vulkan 桌面协议 · Win32、X11 与 Wayland

### 1. 谁决定下一条链的尺寸

| 行为 | Win32 Vulkan | X11 Vulkan（Xcb / Xlib） | Wayland Vulkan（xdg_toplevel） |
|---|---|---|---|
| 创建时的普通 surface caps | minImageExtent、maxImageExtent、currentExtent 均等于窗口尺寸，可能为 (0,0)。 | Xcb 与 Xlib 各有同样的规范条款。Unmap 时窗口可能仍保有非零几何尺寸。 | currentExtent 固定为 (UINT32_MAX, UINT32_MAX)，min 为 (1,1)。应用决定 imageExtent。WSI 没有可读的“合成器当前像素宽高”。 |
| 宿主事件 | WM_SIZE、WM_DPICHANGED、显示器/全屏变化只标记需复核。在 DPI 一致的上下文读客户区物理像素。 | 合并 ConfigureNotify，按需查实际 geometry。MapNotify / UnmapNotify 单独管理映射。不要把旧 ConfigureNotify 的尺寸硬塞给新链。 | 合并 xdg_toplevel.configure 的建议尺寸与状态，在 xdg_surface.configure(serial) 形成配置。按状态约束选择逻辑宽高，分量 0 表示该维由客户端决定。 |
| 选 imageExtent | 确认窗口可绘制，创建前重查 capabilities，使用其非零 currentExtent。 | 同左，额外要求窗口仍可映射/呈现，维持正确连接与 Window/XID 生命周期。 | 将选定的逻辑表面尺寸按 buffer scale、变换和 viewport 换算为像素。按能力范围夹紧并保持协议几何一致。第一张图像呈现时，buffer 与表面状态共同确定可见尺寸。 |
| 隐藏、完全遮挡、重显 | 最小化和隐藏通过窗口事件判断。完全被别窗盖住不等于最小化。不假设 Vulkan 会给 DXGI 的遮挡状态。 | 窗口管理器可在最小化、重设父窗口或全屏切换时产生 Unmap/Map。遮挡也可能只产生 VisibilityNotify。 | 切工作区、遮挡、请求最小化都不必然发生 unmap。客户端提交空 buffer 导致的真正 unmap 则需完整 remap 握手。 |
| 必须换链/换面 | 配置已不兼容或 OUT_OF_DATE 换链。HWND 被替换或 SURFACE_LOST 换面。 | 尺寸/格式等需换链时基于 caps 建链。仅同一 XID 的 Unmap→Map 无强制换面要求。实际窗口/连接已替换或 SURFACE_LOST 则重建相应对象。 | 同一有效 wl_surface 重新可见本身不强制换链。需变更的 buffer 像素配置、OUT_OF_DATE 要换链。wl_surface / wl_display 被替换或 SURFACE_LOST 要换面。 |

以上尺寸规则针对常规创建。若启用 maintenance1 且显式请求非零 present scaling，允许的范围改由查询到的 minScaledImageExtent / maxScaledImageExtent 决定。仍必须非零。Win32 / X11 普通路径对旧窗口事件尺寸做 clamp 至多得到 **本次 caps 的 fixed extent**，无法消除查询与创建之间的竞态。遇不兼容就重查，避免无事件忙循环。[WSI 各平台的逐项约束](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html) · [VkSwapchainCreateInfoKHR 的 VUID 07781、07782、01689](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainCreateInfoKHR.html) · [Win32 WM_SIZE](https://learn.microsoft.com/en-us/windows/win32/winmsg/wm-size) · [X11 的窗口与事件](https://www.x.org/releases/current/doc/libX11/libX11/libX11.html)

**Wayland 像素示例。** 选定逻辑内容为 801×600，preferred_scale=150（单位是 1/120），即 1.25×。使用 fractional-scale + viewporter 时，协议建议 buffer_scale 保持 1，toplevel 的 buffer 尺寸按最接近整数、正半数向上取整，得到 **1001×750**。viewport destination 用 801×600。纯整数路径使用协商的整数 buffer_scale。若实际采用 90°/270° buffer transform，换算需考虑交换轴。不能把 wl_output 的 transform 无条件再施加一次。客户端决定提交的 buffer 像素尺寸，同时须遵守 xdg 的状态约束，例如 maximized 的窗口几何与装饰边界。sentinel 和 configure 的 0 都不能传给 vkCreateSwapchainKHR 当像素尺寸。[Wayland 平台 WSI](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html#platformCreateSurface_wayland) · [fractional-scale 协议原文](https://raw.githubusercontent.com/wayland-mirror/wayland-protocols/main/staging/fractional-scale/fractional-scale-v1.xml) · [viewporter 协议原文](https://raw.githubusercontent.com/wayland-mirror/wayland-protocols/main/stable/viewporter/viewporter.xml) · [xdg-shell 协议原文](https://raw.githubusercontent.com/wayland-mirror/wayland-protocols/main/stable/xdg-shell/xdg-shell.xml)

```text
在窗口事件/锁保护下取得同一代窗口的配置快照；快照中包含是否可提交 buffer
若隐藏、未完成初始 configure、或应暂停 → Suspended，继续分发事件
查询 surface caps；SURFACE_LOST → 退役并换面
若 caps.currentExtent 为确定值：
    任一维为 0 或 max 不可用 → 暂停；否则用本次 caps.currentExtent
若为 Wayland sentinel：
    从已协商的逻辑尺寸与缩放策略算 bufferPixels；只在合法非零范围内选取
    若范围放不下理想尺寸，重算 buffer / viewport 方案，维持逻辑几何
创建前后检查代数；过时结果不交给新 RDG 事务；下次事件或有限退避后重查
```

### 2. SUBOPTIMAL 与 OUT_OF_DATE 要触发不同动作

| 输入 | 所有后端的确定转移 | 平台侧决策依据 |
|---|---|---|
| acquire 或 present 的 SUBOPTIMAL | 这一次动作仍成功。完成已取得/已交付帧的同步义务，设置“需复核”。 | Win32/X11 比较最新 fixed extent、所选格式/色域、变换及模式。Wayland 比较已协商逻辑尺寸、有效像素尺寸、scale、transform、viewport 和所选 surface 配置。只需更新 Wayland 表面状态的变化可随下一帧提交。 |
| 最新可用配置与现有链相同，连续 SUBOPTIMAL | 继续呈现，记录已评估的配置。只在新的事件代数、能力变化或退避到期时再查。可按一次显示环境变化尝试一次重建，同配置持续返回则抑制再次重建。 | 同一分数缩放、变换或显示环境可长期存在。规范不保证某个合成器或驱动会因这类事件返回某个特定码，也不保证重建后消失。 |
| OUT_OF_DATE | 停止在该链开始新帧。即使当前尺寸数值相同也要安排重建。零尺寸/未配置时先暂停。 | 合并拖动产生的事件。下次安全点重查全套能力。若创建后立即再次过期，等待更新或有限退避后重试。不能靠吞掉此错误继续使用旧链。 |
| SURFACE_LOST / DEVICE_LOST | 分别进入“换面”或“换设备”。 | 窗口仍在不代表旧 surface 可复活。新 surface 上重新验证 present 支持及配置。 |

配置比较键建议包括 native/surface 代数、像素尺寸、选定格式与色彩空间、preTransform、compositeAlpha、图像数、usage 和 presentMode。Wayland 的 configure serial 适合用于握手与合并事件。把每一个新 serial 都当作不同的交换链配置，会重新制造无限重建。[Acquire / Present 返回值语义](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html#swapchain-acquire-forward-progress) · [Khronos 重建样例](https://docs.vulkan.org/samples/latest/samples/api/swapchain_recreation/README.html)

### 3. 隐藏、FIFO 阻塞与恢复

**契约**　 wl_surface.frame 是节奏提示，协议建议不可见时不发送 frame callback。它不是关闭事件、显示完成 fence 或重新映射许可。旧版 xdg-shell 没有可移植的“已最小化”确认，较新版本可通过 xdg_toplevel 的 suspended 状态提示暂停绘制，其含义也不限于最小化。Vulkan 允许 vkQueuePresentKHR 阻塞，但要求在有限时间内返回，且该 API 没有宿主传入的 timeout。FIFO 的呈现进度和 image 回收可能拖慢 acquire 或 present，两者都不能当作“必定立即返回”或“必定等一帧”的时钟。[wl_surface.frame](https://wayland.freedesktop.org/docs/html/apa.html#protocol-spec-wl_surface-request-frame) · [xdg-shell](https://raw.githubusercontent.com/wayland-mirror/wayland-protocols/main/stable/xdg-shell/xdg-shell.xml) · [vkQueuePresentKHR](https://docs.vulkan.org/refpages/latest/refpages/source/vkQueuePresentKHR.html)

**前进条件。** 记 S 为实际图像数，M 为规范定义的 minImageCount（按多模式创建时取候选模式的最大 minImageCount）。调用前若应用持有量 ≤ S−M，规范要求 acquire 在有限时间内给出允许的结果。持有过多图像可能无限阻塞。不能保证 surface 前进时禁止 timeout=UINT64_MAX，见 VUID-vkAcquireNextImageKHR-surface-07783。使用有限 timeout 或 0 轮询配事件退避。不能用 acquire 的 timeout 去约束随后无 timeout 参数的 Present。UI 线程持续 dispatch，呈现线程不持有 UI 锁做阻塞调用。禁止在途调用尚未返回时从另一线程销毁它正在使用的对象。[WSI 的前进条件](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html#swapchain-acquire-forward-progress) · [wgpu 对 FIFO 不能充当固定节拍的讨论](https://github.com/gfx-rs/wgpu/issues/9019)

| 恢复情形 | 必须执行的动作 |
|---|---|
| Wayland 仍 mapped，仅被合成器隐藏/suspended | 暂停不必要渲染，保持 dispatch。恢复提示、配置或需要重绘时重新驱动一帧。复核目标尺寸与 surface。仍兼容时继续用原链。不能只等待隐藏前挂起的 frame callback 才允许恢复。 |
| 应用主动 unmap 同一 xdg_toplevel | 将最后的 WSI Present 与 unmap 串行化，避免旧帧稍后 attach 回去。用 wl_surface.attach(NULL) + commit 解除映射。重显时重设所需角色属性，以**无 buffer 的初始 commit → 收到初始 configure → ack_configure(serial) → 首个带 buffer 的 commit**完成握手。WSI 在 vkQueuePresentKHR 调用内发送 attach/damage/commit。在它之前发送本帧要生效的 scale、viewport 和 ack。不要直接在未配置 surface 上 Present，也不要把首帧门控在旧 frame callback 上。 |
| Wayland 同一 wl_surface，但旧 FIFO 路径在 remap 后持续不前进 | 先核对握手、协议错误和事件分发。如果只剩实现相关的旧链节流状态，安全退役后以新 swapchain 重新首帧是可用的规避策略。仅有重显事件本身无需重建 VkSurfaceKHR。若协议连接已被 fatal error 断开，须重建连接、原生窗口及 Vulkan surface。 |
| X11 同一 XID 重显/切全屏 | Unmap→暂停，Map/Configure→更新 geometry 和 caps 后恢复。切全屏通常经 WM 改变状态/尺寸，按实际事件和 WSI 结果决策。Xlib 后端在任何其他 Xlib 调用前执行 XInitThreads。Xcb/Xlib 都应避免持有 server grab 等另一连接上的 WSI 工作。 |
| Win32 同一 HWND 重显/切全屏 | 用 WM_SIZE、IsIconic 和显示状态门控，重显时重新查询 caps/输出。无边框切换可产生多次尺寸或 DPI 事件。显式使用 VK_EXT_full_screen_exclusive 的实现还须单独处理 FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT，恢复所需独占状态或回退窗口化。 |

**实现证据**　 SDL3 GPU #13295 记录了 Wayland 隐藏后重现时在不同 GPU/合成器下的不同表现，包括 vsync 阻塞与协议错误。SDL 的合入修复 #13326 确保新建 xdg_surface 总能完成初始 configure。该案例不能推出“每次 Map 都必须重建 Vulkan surface”。正常 Shutdown 由 Presenter 停止帧源、先收束宿主调用，再按第二章退役。永久卡在违反前进保证的驱动调用时，不能同时承诺在固定时限内返回且安全释放其在用句柄。需要严格关闭时限的产品可将该情形上报给设备/进程级恢复机制。[SDL 复现与维护者讨论](https://github.com/libsdl-org/SDL/issues/13295) · [SDL 已合入的修复](https://github.com/libsdl-org/SDL/pull/13326) · [Vulkan 平台生命周期与 Wayland commit 时序](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html)

## 四、macOS / iOS · CAMetalLayer 与上层接口

| 事务边界 | Metal 契约 | SurfacePresenter 的实现约束 |
|---|---|---|
| AcquireFrame | nextDrawable 从 Core Animation 的有限池借 drawable。池耗尽时可阻塞。allowsNextDrawableTimeout 为 true 时，约一秒拿不到可返回 nil。为 false 可无限等待。 | 返回可重试的 NoFrame/Unavailable。不要公开“所有后端都能按任意纳秒期限返回”的保证。跳过已隐藏/无可渲染尺寸的窗口，尽晚获取 drawable。每帧用 autoreleasepool，尽快释放额外的强引用。 |
| ImportToGraph | 本次取得的 drawable.texture 才是实际目标。drawableSize 以像素为单位，随窗口大小、屏幕 scale 等变化。池大小不提供应用可枚举、预先固定的后备索引环。 | 用不可复制、可移动的 FrameLease 持有 drawable 和此帧真实纹理/尺寸/格式。按纹理实际宽高建 RDG viewport、深度附件。新尺寸应用到新取得的帧。图依赖不能保留跨代 drawable。若 layer.framebufferOnly 限制了用途，向 RDG 暴露真实 usage。 |
| Submit → Present | 对某个 MTLCommandBuffer 的 presentDrawable: 必须在其 commit 前注册。Metal 在恰当的调度时机发起呈现，待所需 GPU 写入完成后显示。 | 若 Submit 已经无条件 commit 所有 command buffers，随后再对最后一个 buffer 调 presentDrawable:，这个接口有结构性冲突。可保留终端 command buffer 到 Present，或在排好序的独立终端 command buffer 上注册呈现并 commit。 |
| Abort / Shutdown | 未提交且决定放弃的 drawable 可释放。已提交引用它的 GPU 工作仍有生命周期。已 commit 的 presentation 也不能撤销。 | Abort 在提交前释放借用。已有 GPU 工作时结清提交并留足所需引用。Shutdown 停止取得 drawable，结束或取消所有事务，等待本 Presenter 涉及的 command buffer 完成并检查错误，释放 layer/drawable 引用。屏幕扫描结束无需作为这一层的跨平台回调。 |

资料见 [Apple 的 nextDrawable 与池行为](https://developer.apple.com/documentation/quartzcore/cametallayer/nextdrawable%28%29) · [allowsNextDrawableTimeout](https://developer.apple.com/documentation/quartzcore/cametallayer/allowsnextdrawabletimeout) · [drawableSize](https://developer.apple.com/documentation/quartzcore/cametallayer/drawablesize) · [framebufferOnly](https://developer.apple.com/documentation/quartzcore/cametallayer/framebufferonly) · [Apple 的 drawables 指南与 commit 顺序](https://developer.apple.com/library/archive/documentation/3DDrawing/Conceptual/MTLBestPracticesGuide/Drawables.html)。

**可同时保留四步接口和真实 Submit 语义的选项。** 若上层明确要求 Submit 返回时所有 RDG 工作都已经交给 GPU，Metal 的 Present 可创建一个轻量终端 command buffer，使它在同一 MTLCommandQueue 中排到最后一个写 drawable 的提交之后，在它上面调用 presentDrawable: 后 commit。跨队列时先以适当的 Metal 同步明确汇合所有写入。若希望省掉该额外提交，则把 Submit 契约定为“提交 RDG 并允许后端保留最后一批”，在 Present 中完成最后一次 commit。两种方式都要求 FrameLease 在 Present 前继续持有 drawable。引擎应公开所选语义，以免调用方在 Submit 与 Present 之间等待一个尚未 commit 的终端批次。[Apple 的 command buffer 呈现模型](https://developer.apple.com/documentation/metal/mtlcommandbuffer/present%28_%3A%29) · [Apple 的调用顺序示例](https://developer.apple.com/library/archive/documentation/3DDrawing/Conceptual/MTLBestPracticesGuide/Drawables.html)

```text
AcquireFrame() → FrameLease | NoFrame | NeedsReconfigure | SurfaceLost | DeviceLost
ImportToGraph(lease) → 本帧外部纹理及其真实尺寸、格式、用途
Submit(graph, lease) → Submission；由后端保管 GPU 依赖与在途资源
Present(lease, submission) → 已交付 | 可重试同帧 | 已暂停 | 需重配 | 丢面/丢设备
Abort(lease) → 由 Presenter 结清实际发生的 acquire、准入和 GPU 提交
Shutdown() → 禁止新帧并唤醒等待者 → 收束所有在途调用/事务
           → 按各后端完成证明退役所有代数 → 释放拥有的句柄 → Closed
```

**接口结论。** 四步流程可保留。Acquire 应允许在暂时拿不到帧时返回。可重试 Present 的旧帧仍由 Presenter 持有。Submit 的物理提交边界必须允许 Metal 在适当的 command buffer 上先注册呈现。借用原生窗口或共享设备时，宿主只需保证借用对象活到 Shutdown 完成，队列排空、旧链回收、待消费的同步对象均由 Presenter 自行负责。

Shutdown 宜可重复调用。正常结束进入 Closed。可恢复的等待超时保留 Draining 和对象所有权，继续检查已登记的工作。已确认设备丢失则进入 DeviceLost 清理。释放最后一份引用后才发布 Closed。这样外部无需猜测一次失败的 Present 是否还留下队列工作。
