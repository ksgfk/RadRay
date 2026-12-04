#include "xcb_window.h"

#include <chrono>
#include <charconv>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <cstring>
#include <utility>
#include <poll.h>
#include <xcb/xcb.h>
#include <xkbcommon/xkbcommon-x11.h>
#include <radray/logger.h>

namespace radray {
namespace {

bool IsWindowExtentValid(int width, int height) noexcept {
    return width > 0 && height > 0 && std::in_range<uint16_t>(width) && std::in_range<uint16_t>(height);
}

bool IsWindowPositionValid(int x, int y) noexcept {
    return std::in_range<int16_t>(x) && std::in_range<int16_t>(y);
}

}  // namespace

uint32_t XcbWindow::ChunkSize() const {
    return std::min<uint32_t>(64 * 1024, (xcb_get_maximum_request_length(_connection) - 8) * 4);
}

void XcbWindow::ReadSelectionProperty() {
    auto cookie = xcb_get_property(_connection, 1, _id, _property, XCB_GET_PROPERTY_TYPE_ANY, 0, std::numeric_limits<uint32_t>::max());
    auto* reply = xcb_get_property_reply(_connection, cookie, nullptr);
    if (reply && reply->type == _incr && !_incrementalRead) {
        _incrementalRead = true;
        _received.emplace();
    } else if (reply && reply->format == 8 && reply->type == _utf8) {
        auto length = xcb_get_property_value_length(reply);
        if (!_received) _received.emplace();
        if (length) _received->append(static_cast<const char*>(xcb_get_property_value(reply)), length);
        _waiting = _incrementalRead && length > 0;
    } else {
        _received.reset();
        _waiting = false;
    }
    std::free(reply);
    xcb_flush(_connection);
}

void XcbWindow::AdvanceTransfer(xcb_window_t window, xcb_atom_t property) {
    auto i = std::find_if(_transfers.begin(), _transfers.end(), [&](const Transfer& t) { return t.Requestor == window && t.Property == property; });
    if (i == _transfers.end()) return;
    const auto n = std::min<size_t>(ChunkSize(), i->Text.size() - i->Offset);
    xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, window, property, _utf8, 8, n, i->Text.data() + i->Offset);
    i->Offset += n;
    if (n == 0) _transfers.erase(i);
    xcb_flush(_connection);
}

xcb_atom_t XcbWindow::Atom(std::string_view name) {
    auto cookie = xcb_intern_atom(_connection, 0, name.size(), name.data());
    auto* reply = xcb_intern_atom_reply(_connection, cookie, nullptr);
    const xcb_atom_t atom = reply ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
    std::free(reply);
    return atom;
}

void XcbWindow::UpdateScale() {
    auto cookie = xcb_get_property(_connection, 0, _screen->root, XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 0, std::numeric_limits<uint32_t>::max());
    auto* reply = xcb_get_property_reply(_connection, cookie, nullptr);
    float scale = 1;
    if (reply && reply->format == 8) {
        std::string_view resources{static_cast<const char*>(xcb_get_property_value(reply)), static_cast<size_t>(xcb_get_property_value_length(reply))};
        while (!resources.empty()) {
            auto end = resources.find('\n');
            auto line = resources.substr(0, end);
            if (line.starts_with("Xft.dpi:")) {
                auto start = line.find_first_not_of(" \t", 8);
                float dpi{};
                if (start != line.npos && std::from_chars(line.data() + start, line.data() + line.size(), dpi).ec == std::errc{} && std::isfinite(dpi) && dpi > 0)
                    scale = dpi / 96.0f;
                break;
            }
            if (end == resources.npos) break;
            resources.remove_prefix(end + 1);
        }
    }
    std::free(reply);
    if (scale != _scale) {
        _scale = scale;
        Events.emplace_back([](LinuxWindow& w) { w.EventDisplayChanged()(); });
    }
}

void XcbWindow::SelectionRequest(const xcb_selection_request_event_t& req) {
    xcb_selection_notify_event_t reply{};
    reply.response_type = XCB_SELECTION_NOTIFY;
    reply.time = req.time;
    reply.requestor = req.requestor;
    reply.selection = req.selection;
    reply.target = req.target;
    const auto property = req.property ? req.property : req.target;
    if (req.selection == _clipboard && req.target == _targets) {
        const xcb_atom_t types[]{_targets, _utf8};
        xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, req.requestor, property, XCB_ATOM_ATOM, 32, 2, types);
        reply.property = property;
    } else if (req.selection == _clipboard && req.target == _utf8) {
        if (_selection.size() <= ChunkSize()) {
            xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, req.requestor, property, _utf8, 8, _selection.size(), _selection.data());
        } else {
            std::erase_if(_transfers, [&](const Transfer& t) { return t.Requestor == req.requestor && t.Property == property; });
            const uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
            xcb_change_window_attributes(_connection, req.requestor, XCB_CW_EVENT_MASK, &events);
            _transfers.push_back({req.requestor, property, _selection});
            const uint32_t length = std::min<size_t>(_selection.size(), std::numeric_limits<uint32_t>::max());
            xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, req.requestor, property, _incr, 32, 1, &length);
        }
        reply.property = property;
    }
    xcb_generic_event_t event{};
    std::memcpy(&event, &reply, sizeof(reply));
    xcb_send_event(_connection, 0, req.requestor, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&event));
    xcb_flush(_connection);
}

void XcbWindow::OnEvent(const xcb_generic_event_t& event) {
    switch (event.response_type & 0x7f) {
        case XCB_PROPERTY_NOTIFY: {
            const auto& property = reinterpret_cast<const xcb_property_notify_event_t&>(event);
            if (property.state == XCB_PROPERTY_DELETE) AdvanceTransfer(property.window, property.atom);
            if (_waiting && _incrementalRead && property.window == _id && property.atom == _property && property.state == XCB_PROPERTY_NEW_VALUE) ReadSelectionProperty();
            if (property.window == _screen->root && property.atom == XCB_ATOM_RESOURCE_MANAGER) UpdateScale();
            break;
        }
        case XCB_DESTROY_NOTIFY: {
            const auto id = reinterpret_cast<const xcb_destroy_notify_event_t&>(event).window;
            std::erase_if(_transfers, [id](const Transfer& t) { return t.Requestor == id; });
            if (id == _id) CloseRequested();
            break;
        }
        case XCB_CLIENT_MESSAGE: {
            const auto& message = reinterpret_cast<const xcb_client_message_event_t&>(event);
            if (message.type == _protocols && message.data.data32[0] == _delete) CloseRequested();
            break;
        }
        case XCB_CONFIGURE_NOTIFY: {
            const auto& config = reinterpret_cast<const xcb_configure_notify_event_t&>(event);
            if (config.window != _id) break;
            Resize({config.width, config.height});
            auto cookie = xcb_translate_coordinates(_connection, _id, _screen->root, 0, 0);
            auto* pos = xcb_translate_coordinates_reply(_connection, cookie, nullptr);
            if (pos) {
                Eigen::Vector2i coordinates{pos->dst_x, pos->dst_y};
                std::free(pos);
                if (coordinates != _position) {
                    _position = coordinates;
                    Events.emplace_back([coordinates](LinuxWindow& w) { w.EventMoved()(coordinates.x(), coordinates.y()); });
                }
            }
            break;
        }
        case XCB_MAP_NOTIFY:
            if (reinterpret_cast<const xcb_map_notify_event_t&>(event).window == _id) _visible = true;
            break;
        case XCB_UNMAP_NOTIFY:
            if (reinterpret_cast<const xcb_unmap_notify_event_t&>(event).window == _id) {
                _visible = false;
                _occluded = false;
            }
            break;
        case XCB_VISIBILITY_NOTIFY: {
            const auto& visibility = reinterpret_cast<const xcb_visibility_notify_event_t&>(event);
            if (visibility.window == _id) _occluded = visibility.state == XCB_VISIBILITY_FULLY_OBSCURED;
            break;
        }
        case XCB_FOCUS_IN: FocusChanged(true); break;
        case XCB_FOCUS_OUT: FocusChanged(false); break;
        case XCB_LEAVE_NOTIFY: Events.emplace_back([](LinuxWindow& w) { w.EventMouseLeave()(); }); break;
        case XCB_MOTION_NOTIFY: {
            const auto& motion = reinterpret_cast<const xcb_motion_notify_event_t&>(event);
            Motion({motion.event_x, motion.event_y});
            break;
        }
        case XCB_BUTTON_PRESS:
        case XCB_BUTTON_RELEASE: {
            const auto& e = reinterpret_cast<const xcb_button_press_event_t&>(event);
            _pointer = {e.event_x, e.event_y};
            const bool down = (event.response_type & 0x7f) == XCB_BUTTON_PRESS;
            if (e.detail >= 4 && e.detail <= 7) {
                if (down) Scroll(e.detail == 6 ? -1 : e.detail == 7 ? 1
                                                                    : 0,
                                 e.detail == 4 ? 1 : e.detail == 5 ? -1
                                                                   : 0);
            } else {
                const auto button = e.detail == 1 ? MouseButton::BUTTON_LEFT : e.detail == 2 ? MouseButton::BUTTON_MIDDLE
                                                                           : e.detail == 3   ? MouseButton::BUTTON_RIGHT
                                                                           : e.detail == 8   ? MouseButton::BUTTON_4
                                                                           : e.detail == 9   ? MouseButton::BUTTON_5
                                                                                             : MouseButton::UNKNOWN;
                Button(button, down);
            }
            break;
        }
        case XCB_KEY_PRESS:
        case XCB_KEY_RELEASE: {
            const auto& key = reinterpret_cast<const xcb_key_press_event_t&>(event);
            if (_keyboard) xkb_state_update_mask(_keyboard, key.state & 255, 0, 0, 0, 0, (key.state >> 13) & 3);
            Key(key.detail, (event.response_type & 0x7f) == XCB_KEY_PRESS);
            break;
        }
        case XCB_SELECTION_REQUEST: SelectionRequest(reinterpret_cast<const xcb_selection_request_event_t&>(event)); break;
        case XCB_SELECTION_NOTIFY: {
            const auto& notify = reinterpret_cast<const xcb_selection_notify_event_t&>(event);
            if (!_waiting || notify.selection != _clipboard || notify.target != _utf8) break;
            if (notify.property == _property)
                ReadSelectionProperty();
            else
                _waiting = false;
            break;
        }
    }
}

XcbWindow::XcbWindow(const XcbWindowCreateDescriptor& desc) : LinuxWindow(desc.Width, desc.Height) {
    int screenIndex{};
    _position = {desc.X, desc.Y};
    _connection = xcb_connect(nullptr, &screenIndex);
    if (xcb_connection_has_error(_connection)) return;
    auto screens = xcb_setup_roots_iterator(xcb_get_setup(_connection));
    while (screenIndex-- > 0 && screens.rem) xcb_screen_next(&screens);
    if (!screens.rem) return;
    _screen = screens.data;
    const uint32_t rootEvents = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(_connection, _screen->root, XCB_CW_EVENT_MASK, &rootEvents);
    UpdateScale();
    _id = xcb_generate_id(_connection);
    const uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_VISIBILITY_CHANGE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE |
                          XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_FOCUS_CHANGE;
    auto cookie = xcb_create_window_checked(_connection, XCB_COPY_FROM_PARENT, _id, _screen->root, desc.X, desc.Y, _size.x(), _size.y(),
                                            0, XCB_WINDOW_CLASS_INPUT_OUTPUT, _screen->root_visual, XCB_CW_EVENT_MASK, &mask);
    if (auto* error = xcb_request_check(_connection, cookie)) {
        std::free(error);
        _id = 0;
        return;
    }
    _protocols = Atom("WM_PROTOCOLS");
    _delete = Atom("WM_DELETE_WINDOW");
    _utf8 = Atom("UTF8_STRING");
    _title = Atom("_NET_WM_NAME");
    _clipboard = Atom("CLIPBOARD");
    _targets = Atom("TARGETS");
    _incr = Atom("INCR");
    _property = Atom("RADRAY_CLIPBOARD");
    xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, _id, _protocols, XCB_ATOM_ATOM, 32, 1, &_delete);
    if (_context && xkb_x11_setup_xkb_extension(_connection, 1, 0, XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, nullptr, nullptr, nullptr, nullptr)) {
        const auto device = xkb_x11_get_core_keyboard_device_id(_connection);
        _keymap = xkb_x11_keymap_new_from_device(_context, _connection, device, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (_keymap) _keyboard = xkb_x11_state_new_from_device(_keymap, _connection, device);
    }
    _surface = NativeWindowHandle{NativeWindowType::Xcb, _connection, reinterpret_cast<void*>(static_cast<uintptr_t>(_id))};
    SetTitle(desc.Title);
    if (!desc.Decorated) SetDecorated(false);
    if (!desc.Resizable) {
        uint32_t hints[18]{};
        hints[0] = (1u << 4) | (1u << 5);
        hints[5] = hints[7] = desc.Width;
        hints[6] = hints[8] = desc.Height;
        xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, _id, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 32, 18, hints);
    }
    vector<xcb_atom_t> states;
    if (desc.Fullscreen) states.push_back(Atom("_NET_WM_STATE_FULLSCREEN"));
    if (desc.StartMaximized) {
        states.push_back(Atom("_NET_WM_STATE_MAXIMIZED_HORZ"));
        states.push_back(Atom("_NET_WM_STATE_MAXIMIZED_VERT"));
    }
    if (!states.empty()) xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, _id, Atom("_NET_WM_STATE"), XCB_ATOM_ATOM, 32, states.size(), states.data());
    if (desc.StartVisible) Show();
    xcb_flush(_connection);
}

XcbWindow::~XcbWindow() noexcept { Destroy(); }

void XcbWindow::Destroy() noexcept {
    if (!_connection) return;
    if (_id) {
        EventBeforeSurfaceChange()();
        xcb_destroy_window(_connection, _id);
        _id = 0;
    }
    ReleaseNativeState();
    xcb_disconnect(_connection);
    _connection = nullptr;
}

NativeWindowType XcbWindow::GetType() const noexcept { return NativeWindowType::Xcb; }

int XcbWindow::FileDescriptor() const noexcept { return xcb_get_file_descriptor(_connection); }

void XcbWindow::ReadEvents(uint32_t limit) noexcept {
    while (limit--) {
        auto* event = xcb_poll_for_event(_connection);
        if (!event) break;
        OnEvent(*event);
        std::free(event);
    }
    if (xcb_connection_has_error(_connection)) CloseRequested();
}

void XcbWindow::Show() noexcept {
    EventBeforeSurfaceChange()();
    xcb_map_window(_connection, _id);
    xcb_flush(_connection);
}

void XcbWindow::Focus() noexcept {
    xcb_set_input_focus(_connection, XCB_INPUT_FOCUS_PARENT, _id, XCB_CURRENT_TIME);
    xcb_flush(_connection);
}

void XcbWindow::SetSize(int w, int h) noexcept {
    if (!IsWindowExtentValid(w, h)) return;
    EventBeforeSurfaceChange()();
    const uint32_t values[]{uint32_t(w), uint32_t(h)};
    xcb_configure_window(_connection, _id, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, values);
    xcb_flush(_connection);
}

void XcbWindow::SetPosition(int x, int y) noexcept {
    if (!IsWindowPositionValid(x, y)) return;
    EventBeforeSurfaceChange()();
    const uint32_t values[]{uint32_t(x), uint32_t(y)};
    xcb_configure_window(_connection, _id, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, values);
    xcb_flush(_connection);
}

void XcbWindow::SetDecorated(bool value) noexcept {
    const auto hints = Atom("_MOTIF_WM_HINTS");
    const uint32_t properties[]{2, 0, value ? 1u : 0u, 0, 0};
    xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, _id, hints, hints, 32, 5, properties);
    xcb_flush(_connection);
}

void XcbWindow::SetTitle(std::string_view title) noexcept {
    xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, _id, _title, _utf8, 8, title.size(), title.data());
    xcb_change_property(_connection, XCB_PROP_MODE_REPLACE, _id, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, title.size(), title.data());
    xcb_flush(_connection);
}

NativeDesktopCapabilities XcbWindow::GetDesktopCapabilities() const noexcept { return {.MousePosition = true, .Clipboard = true, .WindowPosition = true}; }

std::optional<Eigen::Vector2i> XcbWindow::GetDesktopMousePosition() const noexcept {
    auto* reply = xcb_query_pointer_reply(_connection, xcb_query_pointer(_connection, _screen->root), nullptr);
    if (!reply) return {};
    auto pos = Eigen::Vector2i{reply->root_x, reply->root_y};
    std::free(reply);
    return pos;
}

bool XcbWindow::SetDesktopMousePosition(Eigen::Vector2i pos) noexcept {
    xcb_warp_pointer(_connection, XCB_NONE, _screen->root, 0, 0, 0, 0, pos.x(), pos.y());
    return xcb_flush(_connection) > 0;
}

bool XcbWindow::SetClipboardText(std::string_view text) {
    _selection.assign(text);
    xcb_set_selection_owner(_connection, _id, _clipboard, XCB_CURRENT_TIME);
    auto* reply = xcb_get_selection_owner_reply(_connection, xcb_get_selection_owner(_connection, _clipboard), nullptr);
    const bool success = reply && reply->owner == _id;
    std::free(reply);
    return success;
}

std::optional<string> XcbWindow::GetClipboardText() {
    auto* owner = xcb_get_selection_owner_reply(_connection, xcb_get_selection_owner(_connection, _clipboard), nullptr);
    const auto id = owner ? owner->owner : xcb_window_t{};
    std::free(owner);
    if (!id) return {};
    if (id == _id) return _selection;
    _received.reset();
    _waiting = true;
    _incrementalRead = false;
    xcb_convert_selection(_connection, _id, _clipboard, _utf8, _property, XCB_CURRENT_TIME);
    xcb_flush(_connection);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (_waiting && std::chrono::steady_clock::now() < end) {
        ServiceClipboardPeers();
        ReadEvents(64);
        if (_waiting) {
            pollfd fd{FileDescriptor(), POLLIN, 0};
            poll(&fd, 1, 10);
        }
    }
    if (_waiting || !_received) {
        _waiting = false;
        _received.reset();
        return {};
    }
    auto result = std::move(*_received);
    _received.reset();
    return result;
}

Nullable<unique_ptr<NativeWindow>> CreateXcbWindow(const XcbWindowCreateDescriptor& desc) noexcept {
    if (!IsWindowExtentValid(desc.Width, desc.Height) || !IsWindowPositionValid(desc.X, desc.Y)) {
        RADRAY_ERR_LOG("XCB window dimensions or coordinates are out of range");
        return nullptr;
    }
    auto window = make_unique<XcbWindow>(desc);
    if (window->IsValid()) return window;
    RADRAY_ERR_LOG("Cannot create an XCB window on DISPLAY");
    return nullptr;
}
}  // namespace radray
