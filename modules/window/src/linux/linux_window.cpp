#include "linux_window.h"

#include <limits>
#include <utility>
#include <cstdlib>

namespace radray {

LinuxWindow::LinuxWindow(int width, int height)
    : Life(make_shared<Lifetime>(this)), _size{width, height}, _context{xkb_context_new(XKB_CONTEXT_NO_FLAGS)} {
    if (!_context) return;
    const char* locale = std::getenv("LC_ALL");
    if (!locale || !*locale) locale = std::getenv("LC_CTYPE");
    if (!locale || !*locale) locale = std::getenv("LANG");
    auto* table = xkb_compose_table_new_from_locale(_context, locale && *locale ? locale : "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (table) {
        _compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
        xkb_compose_table_unref(table);
    }
}
LinuxWindow::~LinuxWindow() noexcept {
    Life->Window = nullptr;
    xkb_compose_state_unref(_compose);
    xkb_state_unref(_keyboard);
    xkb_keymap_unref(_keymap);
    xkb_context_unref(_context);
}
void LinuxWindow::ReleaseNativeState() noexcept {
    Life->Window = nullptr;
    Life->ServicePeers = {};
    Events.clear();
    _surface = {};
    _visible = false;
}
void LinuxWindow::ServiceClipboardPeers() {
    if (Life->ServicePeers) Life->ServicePeers();
}
int LinuxWindow::InputTimeoutMs() const noexcept { return std::numeric_limits<int>::max(); }
void LinuxWindow::AppendWriteDescriptors(vector<int>&) const {}
NativeWindowHandle LinuxWindow::GetNativeHandler() const noexcept { return _surface; }
bool LinuxWindow::IsValid() const noexcept { return _surface.IsValid(); }
bool LinuxWindow::ShouldClose() const noexcept { return _closing; }
bool LinuxWindow::IsVisible() const noexcept { return _visible && !_occluded; }
bool LinuxWindow::IsFocused() const noexcept { return _focused; }
bool LinuxWindow::IsMinimized() const noexcept { return !_visible; }
float LinuxWindow::GetDpiScale() const noexcept { return _scale; }
Eigen::Vector2i LinuxWindow::GetSize() const noexcept { return _size; }
Eigen::Vector2i LinuxWindow::GetPosition() const noexcept { return _position; }
Eigen::Vector2i LinuxWindow::ClientToScreen(Eigen::Vector2i pos) const noexcept { return pos + _position; }
Eigen::Vector2i LinuxWindow::ScreenToClient(Eigen::Vector2i pos) const noexcept { return pos - _position; }
void LinuxWindow::Show(NativeWindowShowMode) noexcept { Show(); }
void LinuxWindow::SetAlpha(float) noexcept {}
void LinuxWindow::SetOwner(Nullable<NativeWindow*>) noexcept {}
void LinuxWindow::SetDecorated(bool) noexcept {}
void LinuxWindow::SetShowInTaskbar(bool) noexcept {}
void LinuxWindow::SetTopMost(bool) noexcept {}
void LinuxWindow::SetFocusOnClick(bool) noexcept {}
void LinuxWindow::SetInputPassthrough(bool) noexcept {}

sigslot::signal<int, int>& LinuxWindow::EventResized() noexcept { return _eventResized; }
sigslot::signal<int, int, MouseButton, Action>& LinuxWindow::EventTouch() noexcept { return _eventTouch; }
sigslot::signal<KeyCode, Action>& LinuxWindow::EventKeyboard() noexcept { return _eventKeyboard; }
sigslot::signal<int>& LinuxWindow::EventMouseWheel() noexcept { return _eventMouseWheel; }
sigslot::signal<std::string_view>& LinuxWindow::EventTextInput() noexcept { return _eventTextInput; }
sigslot::signal<bool>& LinuxWindow::EventFocused() noexcept { return _eventFocused; }
sigslot::signal<>& LinuxWindow::EventCloseRequested() noexcept { return _eventCloseRequested; }
sigslot::signal<int, int>& LinuxWindow::EventMoved() noexcept { return _eventMoved; }
sigslot::signal<>& LinuxWindow::EventMouseLeave() noexcept { return _eventMouseLeave; }

void LinuxWindow::Resize(Eigen::Vector2i size) {
    if (_size == size || size.minCoeff() <= 0) return;
    _size = size;
    Events.emplace_back([size](LinuxWindow& w) { w.EventResized()(size.x(), size.y()); });
}
void LinuxWindow::FocusChanged(bool focused) {
    if (_focused == focused) return;
    _focused = focused;
    if (!focused) {
        _pressedKeys.clear();
        _pressedButtons.clear();
        if (_compose) xkb_compose_state_reset(_compose);
    }
    Events.emplace_back([focused](LinuxWindow& w) { w.EventFocused()(focused); });
}
void LinuxWindow::CloseRequested() {
    if (_closing) return;
    _closing = true;
    Events.emplace_back([](LinuxWindow& w) { w.EmitClose(); });
}
void LinuxWindow::EmitClose() {
    if (!_closing || _closeDelivered) return;
    _closeDelivered = true;
    EventCloseRequested()();
}
void LinuxWindow::Motion(Eigen::Vector2i position) {
    _pointer = position;
    auto button = _pressedButtons.empty() ? MouseButton::UNKNOWN : *_pressedButtons.begin();
    Events.emplace_back([position, button](LinuxWindow& w) { w.EventTouch()(position.x(), position.y(), button, Action::REPEATED); });
}
void LinuxWindow::Button(MouseButton button, bool pressed) {
    if (pressed)
        _pressedButtons.insert(button);
    else
        _pressedButtons.erase(button);
    Events.emplace_back([pos = _pointer, button, pressed](LinuxWindow& w) {
        w.EventTouch()(pos.x(), pos.y(), button, pressed ? Action::PRESSED : Action::RELEASED);
    });
}
void LinuxWindow::Scroll(float x, float y) {
    Events.emplace_back([x, y](LinuxWindow& w) { w.EventScroll()(x, y); });
    if (y != 0) Events.emplace_back([y](LinuxWindow& w) { w.EventMouseWheel()(y > 0 ? 1 : -1); });
}

static KeyCode TranslateKey(xkb_keysym_t sym) noexcept {
    sym = xkb_keysym_to_lower(sym);
    if (sym >= XKB_KEY_a && sym <= XKB_KEY_z) return static_cast<KeyCode>(int(KeyCode::A) + sym - XKB_KEY_a);
    if (sym >= XKB_KEY_0 && sym <= XKB_KEY_9) return static_cast<KeyCode>(int(KeyCode::NUM0) + sym - XKB_KEY_0);
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F25) return static_cast<KeyCode>(int(KeyCode::F1) + sym - XKB_KEY_F1);
    if (sym >= XKB_KEY_KP_0 && sym <= XKB_KEY_KP_9) return static_cast<KeyCode>(int(KeyCode::KP_0) + sym - XKB_KEY_KP_0);
    switch (sym) {
        case XKB_KEY_space: return KeyCode::SPACE;
        case XKB_KEY_Escape: return KeyCode::ESCAPE;
        case XKB_KEY_Return: return KeyCode::ENTER;
        case XKB_KEY_Tab: return KeyCode::TAB;
        case XKB_KEY_BackSpace: return KeyCode::BACKSPACE;
        case XKB_KEY_Insert: return KeyCode::INSERT;
        case XKB_KEY_Delete: return KeyCode::DELETE;
        case XKB_KEY_Right: return KeyCode::RIGHT;
        case XKB_KEY_Left: return KeyCode::LEFT;
        case XKB_KEY_Down: return KeyCode::DOWN;
        case XKB_KEY_Up: return KeyCode::UP;
        case XKB_KEY_Page_Up: return KeyCode::PAGE_UP;
        case XKB_KEY_Page_Down: return KeyCode::PAGE_DOWN;
        case XKB_KEY_Home: return KeyCode::HOME;
        case XKB_KEY_End: return KeyCode::END;
        case XKB_KEY_Shift_L: return KeyCode::LEFT_SHIFT;
        case XKB_KEY_Shift_R: return KeyCode::RIGHT_SHIFT;
        case XKB_KEY_Control_L: return KeyCode::LEFT_CONTROL;
        case XKB_KEY_Control_R: return KeyCode::RIGHT_CONTROL;
        case XKB_KEY_Alt_L: return KeyCode::LEFT_ALT;
        case XKB_KEY_Alt_R: return KeyCode::RIGHT_ALT;
        case XKB_KEY_Super_L: return KeyCode::LEFT_SUPER;
        case XKB_KEY_Super_R: return KeyCode::RIGHT_SUPER;
        case XKB_KEY_comma: return KeyCode::COMMA;
        case XKB_KEY_period: return KeyCode::PERIOD;
        case XKB_KEY_minus: return KeyCode::MINUS;
        case XKB_KEY_slash: return KeyCode::SLASH;
        case XKB_KEY_semicolon: return KeyCode::SEMICOLON;
        case XKB_KEY_equal: return KeyCode::EQUAL;
        case XKB_KEY_apostrophe: return KeyCode::APOSTROPHE;
        case XKB_KEY_bracketleft: return KeyCode::LEFT_BRACKET;
        case XKB_KEY_bracketright: return KeyCode::RIGHT_BRACKET;
        case XKB_KEY_backslash: return KeyCode::BACKSLASH;
        case XKB_KEY_grave: return KeyCode::GRAVE_ACCENT;
        case XKB_KEY_Caps_Lock: return KeyCode::CAPS_LOCK;
        case XKB_KEY_Num_Lock: return KeyCode::NUM_LOCK;
        case XKB_KEY_Scroll_Lock: return KeyCode::SCROLL_LOCK;
        case XKB_KEY_Print: return KeyCode::PRINT_SCREEN;
        case XKB_KEY_Pause: return KeyCode::PAUSE;
        case XKB_KEY_Menu: return KeyCode::MENU;
        case XKB_KEY_KP_Enter: return KeyCode::KP_ENTER;
        case XKB_KEY_KP_Add: return KeyCode::KP_ADD;
        case XKB_KEY_KP_Subtract: return KeyCode::KP_SUBTRACT;
        case XKB_KEY_KP_Multiply: return KeyCode::KP_MULTIPLY;
        case XKB_KEY_KP_Divide: return KeyCode::KP_DIVIDE;
        case XKB_KEY_KP_Decimal: return KeyCode::KP_DECIMAL;
        case XKB_KEY_KP_Equal: return KeyCode::KP_EQUAL;
        default: return KeyCode::UNKNOWN;
    }
}
void LinuxWindow::Key(uint32_t key, bool pressed) {
    if (!_keyboard) return;
    const xkb_keysym_t* symbols{};
    const auto layout = xkb_state_key_get_layout(_keyboard, key);
    const auto count = xkb_keymap_key_get_syms_by_level(_keymap, key, layout, 0, &symbols);
    const auto code = TranslateKey(count ? symbols[0] : xkb_state_key_get_one_sym(_keyboard, key));
    Action action = Action::RELEASED;
    if (pressed)
        action = _pressedKeys.insert(key).second ? Action::PRESSED : Action::REPEATED;
    else
        _pressedKeys.erase(key);
    Events.emplace_back([code, action](LinuxWindow& w) { w.EventKeyboard()(code, action); });
    if (!pressed) return;
    bool composed = false;
    if (_compose && xkb_compose_state_feed(_compose, xkb_state_key_get_one_sym(_keyboard, key)) == XKB_COMPOSE_FEED_ACCEPTED) {
        auto status = xkb_compose_state_get_status(_compose);
        if (status == XKB_COMPOSE_COMPOSING) return;
        if (status == XKB_COMPOSE_CANCELLED) {
            xkb_compose_state_reset(_compose);
            return;
        }
        composed = status == XKB_COMPOSE_COMPOSED;
    }
    const auto getText = [&](char* buffer, size_t capacity) {
        return composed ? xkb_compose_state_get_utf8(_compose, buffer, capacity) : xkb_state_key_get_utf8(_keyboard, key, buffer, capacity);
    };
    const int length = getText(nullptr, 0);
    if (length <= 0) return;
    string text(static_cast<size_t>(length) + 1, '\0');
    getText(text.data(), text.size());
    if (composed) xkb_compose_state_reset(_compose);
    text.resize(length);
    Events.emplace_back([text = std::move(text)](LinuxWindow& w) { w.EventTextInput()(text); });
}

}  // namespace radray
