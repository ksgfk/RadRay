#pragma once

#include <cstdint>
#include <functional>
#include <string_view>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>

#include <Eigen/Core>
#include <sigslot/signal.hpp>

#include <radray/types.h>
#include <radray/nullable.h>
#include <radray/window/input.h>
#include <radray/window/native_window.h>

namespace radray {

class LinuxWindow : public NativeWindow {
public:
    struct Lifetime {
        LinuxWindow* Window{};
        uint64_t Registration{};
        std::function<void()> ServicePeers;
    };
    explicit LinuxWindow(int width, int height);
    ~LinuxWindow() noexcept override;
    virtual int FileDescriptor() const noexcept = 0;
    virtual void ReadEvents(uint32_t limit) noexcept = 0;
    NativeWindowHandle GetNativeHandler() const noexcept override;
    bool ShouldClose() const noexcept override;
    bool IsValid() const noexcept override;
    bool IsVisible() const noexcept override;
    bool IsFocused() const noexcept override;
    bool IsMinimized() const noexcept override;
    Eigen::Vector2i GetSize() const noexcept override;
    Eigen::Vector2i GetPosition() const noexcept override;
    float GetDpiScale() const noexcept override;
    Eigen::Vector2i ClientToScreen(Eigen::Vector2i pos) const noexcept override;
    Eigen::Vector2i ScreenToClient(Eigen::Vector2i pos) const noexcept override;
    void Show(NativeWindowShowMode mode) noexcept override;
    using NativeWindow::Show;
    void SetAlpha(float alpha) noexcept override;
    void SetOwner(Nullable<NativeWindow*> owner) noexcept override;
    void SetDecorated(bool value) noexcept override;
    void SetShowInTaskbar(bool value) noexcept override;
    void SetTopMost(bool value) noexcept override;
    void SetFocusOnClick(bool value) noexcept override;
    void SetInputPassthrough(bool value) noexcept override;
    sigslot::signal<int, int>& EventResized() noexcept override;
    sigslot::signal<int, int, MouseButton, Action>& EventTouch() noexcept override;
    sigslot::signal<KeyCode, Action>& EventKeyboard() noexcept override;
    sigslot::signal<int>& EventMouseWheel() noexcept override;
    sigslot::signal<std::string_view>& EventTextInput() noexcept override;
    sigslot::signal<bool>& EventFocused() noexcept override;
    sigslot::signal<>& EventCloseRequested() noexcept override;
    sigslot::signal<int, int>& EventMoved() noexcept override;
    sigslot::signal<>& EventMouseLeave() noexcept override;

    void Resize(Eigen::Vector2i size);
    void FocusChanged(bool focused);
    void CloseRequested();
    void EmitClose();
    void Key(uint32_t key, bool pressed);
    void Motion(Eigen::Vector2i position);
    void Button(MouseButton button, bool pressed);
    void Scroll(float x, float y);
    void ReleaseNativeState() noexcept;
    void ServiceClipboardPeers();
    virtual int InputTimeoutMs() const noexcept;
    virtual void AppendWriteDescriptors(vector<int>& descriptors) const;

    shared_ptr<Lifetime> Life;
    deque<std::function<void(LinuxWindow&)>> Events;

protected:
    NativeWindowHandle _surface{};
    Eigen::Vector2i _size, _position{}, _pointer{};
    float _scale{1};
    bool _visible{}, _occluded{}, _focused{}, _closing{}, _closeDelivered{};
    xkb_context* _context{};
    xkb_keymap* _keymap{};
    xkb_state* _keyboard{};
    xkb_compose_state* _compose{};

private:
    set<uint32_t> _pressedKeys;
    set<MouseButton> _pressedButtons;
    sigslot::signal<int, int> _eventResized;
    sigslot::signal<int, int, MouseButton, Action> _eventTouch;
    sigslot::signal<KeyCode, Action> _eventKeyboard;
    sigslot::signal<int> _eventMouseWheel;
    sigslot::signal<std::string_view> _eventTextInput;
    sigslot::signal<bool> _eventFocused;
    sigslot::signal<> _eventCloseRequested;
    sigslot::signal<int, int> _eventMoved;
    sigslot::signal<> _eventMouseLeave;
};

}  // namespace radray
