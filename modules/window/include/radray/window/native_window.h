#pragma once

#include <variant>
#include <string_view>
#include <optional>
#include <functional>
#include <cstdint>

#include <Eigen/Core>
#include <sigslot/signal.hpp>

#include <radray/types.h>
#include <radray/nullable.h>
#include <radray/window/input.h>

namespace radray {

class NativeWindow;

enum class NativeWindowType {
    UNKNOWN,
    Win32HWND,
    CocoaNSWindow,
    Xcb,
    Wayland
};

enum class NativeWindowShowMode {
    Default,
    NoActivate
};

enum class NativeCursor : uint8_t {
    Arrow,
    TextInput,
    ResizeAll,
    ResizeNS,
    ResizeEW,
    ResizeNESW,
    ResizeNWSE,
    Hand,
    NotAllowed,
    Wait,
    Progress,
    Hidden
};

struct NativeMonitor {
    Eigen::Vector2i Position{}, Size{}, WorkPosition{}, WorkSize{};
    float DpiScale{1};
    bool Primary{false};
};

struct NativeDesktopCapabilities {
    bool MouseCursors{false}, MousePosition{false}, Clipboard{false}, Ime{false}, Monitors{false}, HoveredWindow{false};
    bool WindowPosition{false};
};

struct Win32WindowCreateDescriptor {
    std::string_view Title{};
    int32_t Width{0};
    int32_t Height{0};
    int32_t X{0};
    int32_t Y{0};
    bool Resizable{false};
    bool StartMaximized{false};
    bool Fullscreen{false};
    bool StartVisible{true};
    Nullable<NativeWindow*> OwnerWindow{nullptr};
    bool Decorated{true};
    bool ShowInTaskbar{true};
    bool TopMost{false};
    bool ActivateOnShow{true};
    bool FocusOnClick{true};
    bool InputPassthrough{false};
};

struct CocoaWindowCreateDescriptor {
    std::string_view Title{};
    int32_t Width{0};
    int32_t Height{0};
    int32_t X{0};
    int32_t Y{0};
    bool Resizable{false};
    bool StartMaximized{false};
    bool Fullscreen{false};
    bool StartVisible{true};
    Nullable<NativeWindow*> OwnerWindow{nullptr};
    bool Decorated{true};
    bool ShowInTaskbar{true};
    bool TopMost{false};
    bool ActivateOnShow{true};
    bool FocusOnClick{true};
    bool InputPassthrough{false};
};

struct XcbWindowCreateDescriptor {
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

using NativeWindowCreateDescriptor = std::variant<Win32WindowCreateDescriptor, CocoaWindowCreateDescriptor, XcbWindowCreateDescriptor, WaylandWindowCreateDescriptor>;

struct NativeWindowHandle {
    NativeWindowType Type{NativeWindowType::UNKNOWN};
    void* Display{nullptr};
    void* Handle{nullptr};

    bool IsValid() const noexcept;
};

class NativeWindow {
public:
    virtual ~NativeWindow() noexcept = default;

    virtual bool IsValid() const noexcept = 0;
    virtual void Destroy() noexcept = 0;
    virtual NativeWindowType GetType() const noexcept = 0;

    virtual void Show() noexcept = 0;
    virtual void Show(NativeWindowShowMode mode) noexcept = 0;
    virtual void Focus() noexcept = 0;

    virtual bool ShouldClose() const noexcept = 0;
    // The underlying objects are borrowed for the lifetime of the native window.
    virtual NativeWindowHandle GetNativeHandler() const noexcept = 0;
    virtual Eigen::Vector2i GetSize() const noexcept = 0;
    virtual Eigen::Vector2i GetPosition() const noexcept = 0;
    virtual float GetDpiScale() const noexcept = 0;
    virtual bool IsMinimized() const noexcept = 0;
    /// Best-effort visibility for frame throttling, including reported occlusion or suspended repainting.
    virtual bool IsVisible() const noexcept;
    virtual bool IsFocused() const noexcept = 0;

    virtual void SetSize(int width, int height) noexcept = 0;
    virtual void SetPosition(int x, int y) noexcept = 0;
    virtual void SetTitle(std::string_view title) noexcept = 0;
    virtual void SetAlpha(float alpha) noexcept = 0;
    virtual void SetOwner(Nullable<NativeWindow*> owner) noexcept = 0;
    virtual void SetDecorated(bool value) noexcept = 0;
    virtual void SetShowInTaskbar(bool value) noexcept = 0;
    virtual void SetTopMost(bool value) noexcept = 0;
    virtual void SetFocusOnClick(bool value) noexcept = 0;
    virtual void SetInputPassthrough(bool value) noexcept = 0;
    virtual Eigen::Vector2i ClientToScreen(Eigen::Vector2i pos) const noexcept = 0;
    virtual Eigen::Vector2i ScreenToClient(Eigen::Vector2i pos) const noexcept = 0;

    virtual NativeDesktopCapabilities GetDesktopCapabilities() const noexcept;
    virtual bool SetCursor(NativeCursor) noexcept;
    virtual std::optional<Eigen::Vector2i> GetDesktopMousePosition() const noexcept;
    virtual bool SetDesktopMousePosition(Eigen::Vector2i) noexcept;
    virtual Nullable<NativeWindow*> GetHoveredWindow() const noexcept;
    virtual vector<NativeMonitor> GetMonitors() const;
    virtual std::optional<string> GetClipboardText();
    virtual bool SetClipboardText(std::string_view);
    virtual bool SetImePosition(Eigen::Vector2i, int, bool) noexcept;
    sigslot::signal<float, float>& EventScroll() noexcept;
    sigslot::signal<>& EventCaptureLost() noexcept;
    sigslot::signal<>& EventDisplayChanged() noexcept;
    /// Fired before destruction or an API mutates HWND/NSWindow geometry, visibility, styles, owner, or alpha.
    sigslot::signal<>& EventBeforeSurfaceChange() noexcept;

    virtual sigslot::signal<int, int>& EventResized() noexcept = 0;
    virtual sigslot::signal<int, int, MouseButton, Action>& EventTouch() noexcept = 0;
    virtual sigslot::signal<KeyCode, Action>& EventKeyboard() noexcept = 0;
    virtual sigslot::signal<int>& EventMouseWheel() noexcept = 0;
    // UTF-8 text input. The string_view is valid and null-terminated only during signal emission.
    virtual sigslot::signal<std::string_view>& EventTextInput() noexcept = 0;
    virtual sigslot::signal<bool>& EventFocused() noexcept = 0;
    virtual sigslot::signal<>& EventCloseRequested() noexcept = 0;
    virtual sigslot::signal<int, int>& EventMoved() noexcept = 0;
    virtual sigslot::signal<>& EventMouseLeave() noexcept = 0;

    static void GlobalInit() noexcept;
    static void GlobalShutdown() noexcept;
    static Nullable<unique_ptr<NativeWindow>> Create(const NativeWindowCreateDescriptor& desc) noexcept;

private:
    sigslot::signal<float, float> _eventScroll;
    sigslot::signal<> _eventCaptureLost;
    sigslot::signal<> _eventDisplayChanged;
    sigslot::signal<> _eventBeforeSurfaceChange;
};

enum class NativeEventDelivery { Immediate,
                                 Deferred };

class NativeEventPump {
public:
    virtual ~NativeEventPump() noexcept = default;

    virtual void DispatchEvents() noexcept = 0;
    virtual bool Register(NativeWindow* window) noexcept = 0;
    virtual void Unregister(NativeWindow* window) noexcept = 0;
    virtual sigslot::signal<NativeWindow*>& EventModalLoopTick() noexcept = 0;

    /// Deferred mode: collect native messages without invoking ordinary application callbacks.
    virtual void PumpNativeEvents(uint32_t limit = 256) noexcept;
    /// Freeze the FIFO boundary; events produced by callbacks belong to the next batch.
    virtual void DispatchPendingEvents(const std::function<bool()>& canDispatch = {}) noexcept;
    virtual void StopEventDelivery() noexcept;
    /// Terminal safe point only; deliver a real close request at most once.
    virtual void DispatchCloseRequest(NativeWindow* window) noexcept;
    /// Wake is a hint, not a completion count.
    virtual void WaitEvents(uint32_t timeoutMs) noexcept;
    virtual void Wake() noexcept;
    virtual bool QuitRequested() const noexcept;

    static Nullable<unique_ptr<NativeEventPump>> Create(NativeWindowType type, NativeEventDelivery delivery = NativeEventDelivery::Immediate) noexcept;
};

std::string_view format_as(NativeWindowType v) noexcept;

}  // namespace radray
