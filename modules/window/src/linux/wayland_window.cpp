#include "wayland_window.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <limits>
#include <cstring>
#include <span>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include <radray/logger.h>
#include <radray/scope_guard.h>

namespace radray {

void WaylandWindow::InitListeners() noexcept {
    _outputListener.geometry =
        +[](void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {};
    _outputListener.mode = +[](void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {};
    _outputListener.done = +[](void* data, wl_output*) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self.Scale();
    };
    _outputListener.scale = +[](void* data, wl_output* out, int32_t scale) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self._outputs.at(out).Scale = scale;
    };

    _surfaceListener.enter = +[](void* data, wl_surface*, wl_output* out) {
        auto& self = *static_cast<WaylandWindow*>(data);
        if (auto it = self._outputs.find(out); it != self._outputs.end()) {
            it->second.Active = true;
            self.Scale();
        }
    };
    _surfaceListener.leave = +[](void* data, wl_surface*, wl_output* out) {
        auto& self = *static_cast<WaylandWindow*>(data);
        if (auto it = self._outputs.find(out); it != self._outputs.end()) {
            it->second.Active = false;
            self.Scale();
        }
    };

    _pointerListener.enter =
        +[](void* data, wl_pointer*, uint32_t serial, wl_surface*, wl_fixed_t x, wl_fixed_t y) {
            auto& self = *static_cast<WaylandWindow*>(data);
            self._serial = serial;
            self._pointer = Eigen::Vector2i{wl_fixed_to_int(x), wl_fixed_to_int(y)} * int(self._scale);
        };
    _pointerListener.leave = +[](void* data, wl_pointer*, uint32_t, wl_surface*) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self.Events.emplace_back([](LinuxWindow& w) {
            w.EventMouseLeave()();
        });
    };
    _pointerListener.motion = +[](void* data, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self.Motion(Eigen::Vector2i{wl_fixed_to_int(x), wl_fixed_to_int(y)} * int(self._scale));
    };
    _pointerListener.button =
        +[](void* data, wl_pointer*, uint32_t serial, uint32_t, uint32_t button, uint32_t state) {
            auto& self = *static_cast<WaylandWindow*>(data);
            self._serial = serial;
            const auto key = button == BTN_LEFT     ? MouseButton::BUTTON_LEFT
                             : button == BTN_RIGHT  ? MouseButton::BUTTON_RIGHT
                             : button == BTN_MIDDLE ? MouseButton::BUTTON_MIDDLE
                             : button == BTN_SIDE   ? MouseButton::BUTTON_4
                             : button == BTN_EXTRA  ? MouseButton::BUTTON_5
                                                    : MouseButton::UNKNOWN;
            self.Button(key, state == WL_POINTER_BUTTON_STATE_PRESSED);
        };
    _pointerListener.axis = +[](void* data, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
        auto& self = *static_cast<WaylandWindow*>(data);
        const float delta = float(wl_fixed_to_double(value) / 10.0);
        self.Scroll(axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL ? delta : 0,
                    axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? -delta : 0);
    };

    _keyListener.keymap = +[](void* data, wl_keyboard*, uint32_t format, int fd, uint32_t size) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self.Keymap(format, fd, size);
    };
    _keyListener.enter = +[](void* data, wl_keyboard*, uint32_t serial, wl_surface*, wl_array*) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self._serial = serial;
        self.FocusChanged(true);
    };
    _keyListener.leave = +[](void* data, wl_keyboard*, uint32_t, wl_surface*) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self._repeatKey.reset();
        self.FocusChanged(false);
    };
    _keyListener.key = +[](void* data, wl_keyboard*, uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self.OnKey(serial, key + 8, state == WL_KEYBOARD_KEY_STATE_PRESSED);
    };
    _keyListener.modifiers = +[](void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched,
                                 uint32_t locked, uint32_t group) {
        auto& self = *static_cast<WaylandWindow*>(data);
        if (self._keyboard)
            xkb_state_update_mask(self._keyboard, depressed, latched, locked, 0, 0, group);
    };
    _keyListener.repeat_info = +[](void* data, wl_keyboard*, int32_t rate, int32_t delay) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self._repeatRate = rate;
        self._repeatDelay = std::max(0, delay);
        if (rate <= 0)
            self._repeatKey.reset();
    };

    _seatListener.capabilities = +[](void* data, wl_seat*, uint32_t caps) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self.SeatCapabilities(caps);
    };
    _seatListener.name = +[](void*, wl_seat*, const char*) {};

    _offerListener.offer = +[](void* data, wl_data_offer* offer, const char* mime) {
        auto& self = *static_cast<WaylandWindow*>(data);
        auto& selected = self._mimeTypes.at(offer);
        if (std::strcmp(mime, "text/plain;charset=utf-8") == 0 ||
            (selected.empty() && std::strcmp(mime, "text/plain") == 0))
            selected = mime;
    };

    _dataListener.data_offer = +[](void* data, wl_data_device*, wl_data_offer* offer) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self._mimeTypes.emplace(offer, string{});
        wl_data_offer_add_listener(offer, &self._offerListener, &self);
    };
    _dataListener.enter =
        +[](void* data, wl_data_device*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer* offer) {
            auto& self = *static_cast<WaylandWindow*>(data);
            self.DiscardOffer(offer);
        };
    _dataListener.leave = +[](void*, wl_data_device*) {};
    _dataListener.motion = +[](void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {};
    _dataListener.drop = +[](void*, wl_data_device*) {};
    _dataListener.selection = +[](void* data, wl_data_device*, wl_data_offer* offer) {
        auto& self = *static_cast<WaylandWindow*>(data);
        if (offer != self._selection)
            self.DiscardOffer(self._selection);
        self._selection = offer;
    };

    _sourceListener.target = +[](void*, wl_data_source*, const char*) {};
    _sourceListener.send = +[](void* data, wl_data_source*, const char*, int fd) {
        auto& self = *static_cast<WaylandWindow*>(data);
        const int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            return;
        }
        self._writes.push_back({fd, self._clipboard});
        self.DrainWrites();
    };
    _sourceListener.cancelled = +[](void* data, wl_data_source* source) {
        auto& self = *static_cast<WaylandWindow*>(data);
        if (self._source == source)
            self._source = nullptr;
        wl_data_source_destroy(source);
    };
#ifdef RADRAY_ENABLE_WAYLAND_XDG_DECORATION
    _decorationListener.configure = +[](void*, zxdg_toplevel_decoration_v1*, uint32_t) {};
#endif
    _shellListener.ping = +[](void*, xdg_wm_base* shell, uint32_t serial) {
        xdg_wm_base_pong(shell, serial);
    };
    _xdgListener.configure = +[](void* data, xdg_surface* surface, uint32_t serial) {
        auto& self = *static_cast<WaylandWindow*>(data);
        if (self._pendingSize) {
            self.ConfigureSize(self._pendingSize->x(), self._pendingSize->y());
            self._pendingSize.reset();
        }
        xdg_surface_ack_configure(surface, serial);
        self._occluded = self._pendingSuspended;
        self._configured = true;
    };

    _topListener.configure = +[](void* data, xdg_toplevel*, int32_t w, int32_t h, [[maybe_unused]] wl_array* states) {
        auto& self = *static_cast<WaylandWindow*>(data);
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
        const std::span values{static_cast<const uint32_t*>(states->data), states->size / sizeof(uint32_t)};
        self._pendingSuspended = std::ranges::find(values, XDG_TOPLEVEL_STATE_SUSPENDED) != values.end();
#endif
        self._pendingSize.emplace(w, h);
    };
    _topListener.close = +[](void* data, xdg_toplevel*) {
        auto& self = *static_cast<WaylandWindow*>(data);
        self.CloseRequested();
    };
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
    _topListener.configure_bounds = +[](void*, xdg_toplevel*, int32_t, int32_t) {};
    _topListener.wm_capabilities = +[](void*, xdg_toplevel*, wl_array*) {};
#endif

    _registryListener.global =
        +[](void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
            auto& self = *static_cast<WaylandWindow*>(data);
            self.Global(registry, name, interface, version);
        };
    _registryListener.global_remove = +[](void* data, wl_registry*, uint32_t name) {
        auto& self = *static_cast<WaylandWindow*>(data);
        std::erase_if(self._outputs, [name](auto& item) {
            if (item.second.Name != name)
                return false;
            wl_output_destroy(item.first);
            return true;
        });
        self.Scale();
    };
}

void WaylandWindow::OnKey(uint32_t serial, uint32_t key, bool pressed) {
    _serial = serial;
    Key(key, pressed);
    if (pressed && _repeatRate > 0 && _keymap && xkb_keymap_key_repeats(_keymap, key)) {
        _repeatKey = key;
        _nextRepeat = std::chrono::steady_clock::now() + std::chrono::milliseconds(_repeatDelay);
    } else if (_repeatKey == key)
        _repeatKey.reset();
}

namespace {

ssize_t WriteClipboardData(int fd, const char* data, size_t size) {
    const auto sent = send(fd, data, size, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent >= 0 || errno != ENOTSOCK) return sent;

    struct stat info{};
    if (fstat(fd, &info) < 0) return -1;
    if (S_ISREG(info.st_mode)) return write(fd, data, size);
    if (!S_ISFIFO(info.st_mode)) {
        errno = EINVAL;
        return -1;
    }

    pollfd target{fd, POLLOUT, 0};
    const int ready = poll(&target, 1, 0);
    if (ready < 0) return -1;
    if (ready == 0 || !(target.revents & POLLOUT) || (target.revents & POLLERR)) {
        errno = (target.revents & POLLERR) ? EPIPE : EAGAIN;
        return -1;
    }

    // A pipe has no MSG_NOSIGNAL equivalent. Keep a reader open only across the nonblocking write.
    const auto path = radray::format("/proc/self/fd/{}", fd);
    const int reader = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (reader < 0) return -1;
    const auto written = write(fd, data, size);
    const int writeError = errno;
    close(reader);
    errno = writeError;
    return written;
}

}  // namespace

void WaylandWindow::DrainWrites() {
    std::erase_if(_writes, [](Write& w) {
        while (w.Offset < w.Data.size()) {
            const auto n = WriteClipboardData(w.Fd, w.Data.data() + w.Offset, w.Data.size() - w.Offset);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) return false;
            if (n <= 0) break;
            w.Offset += static_cast<size_t>(n);
        }
        close(w.Fd);
        return true;
    });
}

void WaylandWindow::Scale() {
    int scale = 1;
    for (const auto& [output, state] : _outputs)
        if (state.Active) scale = std::max(scale, state.Scale);
    if (scale == int(_scale)) return;
    _scale = float(scale);
    if (_wlSurface && wl_surface_get_version(_wlSurface) >= 3) wl_surface_set_buffer_scale(_wlSurface, scale);
    Resize(_logicalSize * scale);
    Events.emplace_back([](LinuxWindow& w) { w.EventDisplayChanged()(); });
}

void WaylandWindow::ConfigureSize(int width, int height) {
    if (width > 0) _logicalSize.x() = width;
    if (height > 0) _logicalSize.y() = height;
    xdg_surface_set_window_geometry(_xdgSurface, 0, 0, _logicalSize.x(), _logicalSize.y());
    Resize(_logicalSize * int(_scale));
}

void WaylandWindow::Keymap(uint32_t format, int fd, uint32_t size) {
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size && _context) {
        auto* bytes = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (bytes != MAP_FAILED) {
            const auto* text = static_cast<const char*>(bytes);
            auto* map = xkb_keymap_new_from_buffer(_context, text, size - (text[size - 1] == '\0'), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
            munmap(bytes, size);
            if (map) {
                xkb_state_unref(_keyboard);
                xkb_keymap_unref(_keymap);
                _keymap = map;
                _keyboard = xkb_state_new(map);
            }
        }
    }
    close(fd);
}

void WaylandWindow::SeatCapabilities(uint32_t flags) {
    if ((flags & WL_SEAT_CAPABILITY_KEYBOARD) && !_keys) {
        _keys = wl_seat_get_keyboard(_seat);
        wl_keyboard_add_listener(_keys, &_keyListener, this);
    } else if (!(flags & WL_SEAT_CAPABILITY_KEYBOARD) && _keys) {
        wl_keyboard_destroy(_keys);
        _keys = nullptr;
        FocusChanged(false);
    }
    if ((flags & WL_SEAT_CAPABILITY_POINTER) && !_mouse) {
        _mouse = wl_seat_get_pointer(_seat);
        wl_pointer_add_listener(_mouse, &_pointerListener, this);
    } else if (!(flags & WL_SEAT_CAPABILITY_POINTER) && _mouse) {
        wl_pointer_destroy(_mouse);
        _mouse = nullptr;
    }
}

void WaylandWindow::DiscardOffer(wl_data_offer* offer) {
    if (offer && _mimeTypes.erase(offer)) wl_data_offer_destroy(offer);
}

void WaylandWindow::Global(wl_registry* registry, uint32_t name, std::string_view interface, uint32_t version) {
    if (!_compositor && interface == wl_compositor_interface.name) {
        _compositor = static_cast<wl_compositor*>(wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 4u)));
    } else if (!_shell && interface == xdg_wm_base_interface.name) {
        uint32_t shellVersion = 1;
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
        shellVersion = std::min<uint32_t>(version, XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION);
#endif
        _shell = static_cast<xdg_wm_base*>(wl_registry_bind(registry, name, &xdg_wm_base_interface, shellVersion));
        xdg_wm_base_add_listener(_shell, &_shellListener, this);
    } else if (!_seat && interface == wl_seat_interface.name) {
        _seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 4u)));
        wl_seat_add_listener(_seat, &_seatListener, this);
    } else if (!_manager && interface == wl_data_device_manager_interface.name) {
        _manager = static_cast<wl_data_device_manager*>(wl_registry_bind(registry, name, &wl_data_device_manager_interface, 1));
#ifdef RADRAY_ENABLE_WAYLAND_XDG_DECORATION
    } else if (!_decorationManager && interface == zxdg_decoration_manager_v1_interface.name) {
        _decorationManager = static_cast<zxdg_decoration_manager_v1*>(
            wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1));
#endif
    } else if (interface == wl_output_interface.name) {
        auto* out = static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 2u)));
        _outputs.emplace(out, Output{name});
        wl_output_add_listener(out, &_outputListener, this);
    }
}

WaylandWindow::WaylandWindow(const WaylandWindowCreateDescriptor& desc) : LinuxWindow(desc.Width, desc.Height), _logicalSize(_size) {
    InitListeners();
    _display = wl_display_connect(nullptr);
    if (!_display) return;
    _registry = wl_display_get_registry(_display);
    wl_registry_add_listener(_registry, &_registryListener, this);
    if (wl_display_roundtrip(_display) < 0 || !_shell || !_compositor) return;
    if (_seat && _manager) {
        _data = wl_data_device_manager_get_data_device(_manager, _seat);
        wl_data_device_add_listener(_data, &_dataListener, this);
    }
    _wlSurface = wl_compositor_create_surface(_compositor);
    wl_surface_add_listener(_wlSurface, &_surfaceListener, this);
    _xdgSurface = xdg_wm_base_get_xdg_surface(_shell, _wlSurface);
    xdg_surface_add_listener(_xdgSurface, &_xdgListener, this);
    _top = xdg_surface_get_toplevel(_xdgSurface);
    xdg_toplevel_add_listener(_top, &_topListener, this);
#ifdef RADRAY_ENABLE_WAYLAND_XDG_DECORATION
    if (_decorationManager) {
        _decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(_decorationManager, _top);
        zxdg_toplevel_decoration_v1_add_listener(_decoration, &_decorationListener, this);
        SetDecorated(desc.Decorated);
    }
#endif
    const string appId = desc.AppId.empty() ? string{"RadRay"} : string{desc.AppId};
    xdg_toplevel_set_app_id(_top, appId.c_str());
    SetTitle(desc.Title);
    if (!desc.Resizable) {
        xdg_toplevel_set_min_size(_top, desc.Width, desc.Height);
        xdg_toplevel_set_max_size(_top, desc.Width, desc.Height);
    }
    if (desc.Fullscreen) xdg_toplevel_set_fullscreen(_top, nullptr);
    if (desc.StartMaximized) xdg_toplevel_set_maximized(_top);
    wl_surface_commit(_wlSurface);
    while (!_configured)
        if (wl_display_dispatch(_display) < 0) return;
    _surface = NativeWindowHandle{NativeWindowType::Wayland, _display, _wlSurface};
    _visible = desc.StartVisible;
}

WaylandWindow::~WaylandWindow() noexcept { Destroy(); }

void WaylandWindow::Destroy() noexcept {
    if (!_display) return;
    if (IsValid()) EventBeforeSurfaceChange()();
    ReleaseNativeState();
    for (auto& w : _writes) close(w.Fd);
    _writes.clear();
    for (auto& [offer, mime] : _mimeTypes) wl_data_offer_destroy(offer);
    if (_source) wl_data_source_destroy(_source);
    if (_data) wl_data_device_destroy(_data);
    if (_manager) wl_data_device_manager_destroy(_manager);
    if (_mouse) wl_pointer_destroy(_mouse);
    if (_keys) wl_keyboard_destroy(_keys);
    if (_seat) wl_seat_destroy(_seat);
#ifdef RADRAY_ENABLE_WAYLAND_XDG_DECORATION
    if (_decoration) zxdg_toplevel_decoration_v1_destroy(_decoration);
    if (_decorationManager) zxdg_decoration_manager_v1_destroy(_decorationManager);
#endif
    if (_top) xdg_toplevel_destroy(_top);
    if (_xdgSurface) xdg_surface_destroy(_xdgSurface);
    if (_wlSurface) wl_surface_destroy(_wlSurface);
    for (auto& [out, state] : _outputs) wl_output_destroy(out);
    if (_shell) xdg_wm_base_destroy(_shell);
    if (_compositor) wl_compositor_destroy(_compositor);
    if (_registry) wl_registry_destroy(_registry);
    wl_display_flush(_display);
    wl_display_disconnect(_display);
    _display = nullptr;
}

NativeWindowType WaylandWindow::GetType() const noexcept { return NativeWindowType::Wayland; }

int WaylandWindow::FileDescriptor() const noexcept { return wl_display_get_fd(_display); }

void WaylandWindow::AppendWriteDescriptors(vector<int>& descriptors) const {
    if (_flushBlocked) descriptors.push_back(FileDescriptor());
    for (const auto& item : _writes) descriptors.push_back(item.Fd);
}

int WaylandWindow::InputTimeoutMs() const noexcept {
    if (!_repeatKey) return std::numeric_limits<int>::max();
    return static_cast<int>(std::clamp<int64_t>(std::chrono::ceil<std::chrono::milliseconds>(_nextRepeat - std::chrono::steady_clock::now()).count(), 0, std::numeric_limits<int>::max()));
}

void WaylandWindow::ReadEvents(uint32_t limit) noexcept {
    if (!limit || !_display) return;
    if (_repeatKey && InputTimeoutMs() == 0) {
        Key(*_repeatKey, true);
        _nextRepeat = std::chrono::steady_clock::now() + std::chrono::microseconds(std::max(1, 1000000 / _repeatRate));
    }
    DrainWrites();
    while (wl_display_prepare_read(_display) != 0)
        if (wl_display_dispatch_pending(_display) < 0) {
            CloseRequested();
            return;
        }
    const auto sent = wl_display_flush(_display);
    _flushBlocked = sent < 0 && errno == EAGAIN;
    if (sent < 0 && !_flushBlocked) {
        wl_display_cancel_read(_display);
        CloseRequested();
        return;
    }
    pollfd file{FileDescriptor(), POLLIN, 0};
    if (poll(&file, 1, 0) <= 0) {
        wl_display_cancel_read(_display);
        return;
    }
    if (wl_display_read_events(_display) < 0 || wl_display_dispatch_pending(_display) < 0) CloseRequested();
}

void WaylandWindow::Focus() noexcept {}

void WaylandWindow::SetPosition(int, int) noexcept {}

void WaylandWindow::Show() noexcept {
    EventBeforeSurfaceChange()();
    _visible = true;
}

void WaylandWindow::SetSize(int width, int height) noexcept {
    if (width <= 0 || height <= 0) return;
    EventBeforeSurfaceChange()();
    ConfigureSize(std::max(1, width / int(_scale)), std::max(1, height / int(_scale)));
    wl_surface_commit(_wlSurface);
    wl_display_flush(_display);
}

void WaylandWindow::SetDecorated(bool value) noexcept {
#ifdef RADRAY_ENABLE_WAYLAND_XDG_DECORATION
    if (!_display || !_decoration) return;
    zxdg_toplevel_decoration_v1_set_mode(_decoration, value ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                                                            : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    wl_display_flush(_display);
#else
    (void)value;
#endif
}

void WaylandWindow::SetTitle(std::string_view title) noexcept {
    xdg_toplevel_set_title(_top, string(title).c_str());
    wl_display_flush(_display);
}

NativeDesktopCapabilities WaylandWindow::GetDesktopCapabilities() const noexcept { return {.Clipboard = _data != nullptr}; }

bool WaylandWindow::SetClipboardText(std::string_view text) {
    if (!_data || !_serial) return false;
    if (_source) wl_data_source_destroy(_source);
    _source = wl_data_device_manager_create_data_source(_manager);
    wl_data_source_add_listener(_source, &_sourceListener, this);
    wl_data_source_offer(_source, "text/plain;charset=utf-8");
    wl_data_source_offer(_source, "text/plain");
    _clipboard.assign(text);
    wl_data_device_set_selection(_data, _source, _serial);
    return wl_display_flush(_display) >= 0 || errno == EAGAIN;
}

std::optional<string> WaylandWindow::GetClipboardText() {
    if (_source) return _clipboard;
    auto mime = _mimeTypes.find(_selection);
    if (mime == _mimeTypes.end() || mime->second.empty()) return {};
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) return {};
    auto closeRead = MakeScopeGuard([&] { close(fds[0]); });
    if (fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0) {
        close(fds[1]);
        return {};
    }
    wl_data_offer_receive(_selection, mime->second.c_str(), fds[1]);
    close(fds[1]);
    wl_display_flush(_display);
    string text;
    char chunk[4096];
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < end) {
        auto count = read(fds[0], chunk, sizeof(chunk));
        if (count > 0) {
            text.append(chunk, count);
            continue;
        }
        if (count == 0) return text;
        if (errno == EINTR) continue;
        if (errno != EAGAIN) break;
        pollfd file{fds[0], POLLIN, 0};
        poll(&file, 1, 10);
        ServiceClipboardPeers();
        ReadEvents(1);
    }
    return {};
}

Nullable<unique_ptr<NativeWindow>> CreateWaylandWindow(const WaylandWindowCreateDescriptor& desc) noexcept {
    if (desc.Width <= 0 || desc.Height <= 0) return nullptr;
    auto window = make_unique<WaylandWindow>(desc);
    if (window->IsValid()) return window;
    RADRAY_ERR_LOG("Cannot create a Wayland xdg-shell window");
    return nullptr;
}
}  // namespace radray
