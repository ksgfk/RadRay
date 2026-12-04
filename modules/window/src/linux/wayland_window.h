#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include <Eigen/Core>
#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"
#ifdef RADRAY_ENABLE_WAYLAND_XDG_DECORATION
#include "xdg-decoration-client-protocol.h"
#endif

#include <radray/types.h>
#include <radray/nullable.h>
#include <radray/window/native_window.h>

#include "linux_window.h"

namespace radray {

class WaylandWindow final : public LinuxWindow {
    wl_display* _display{};
    wl_registry* _registry{};
    wl_compositor* _compositor{};
    wl_surface* _wlSurface{};
    xdg_wm_base* _shell{};
    xdg_surface* _xdgSurface{};
    xdg_toplevel* _top{};
#ifdef RADRAY_ENABLE_WAYLAND_XDG_DECORATION
    zxdg_decoration_manager_v1* _decorationManager{};
    zxdg_toplevel_decoration_v1* _decoration{};
    zxdg_toplevel_decoration_v1_listener _decorationListener{};
#endif
    wl_seat* _seat{};
    wl_pointer* _mouse{};
    wl_keyboard* _keys{};
    wl_data_device_manager* _manager{};
    wl_data_device* _data{};
    wl_data_source* _source{};
    wl_data_offer* _selection{};
    unordered_map<wl_data_offer*, string> _mimeTypes;
    string _clipboard;
    uint32_t _serial{};
    std::optional<uint32_t> _repeatKey;
    int _repeatRate{}, _repeatDelay{};
    std::chrono::steady_clock::time_point _nextRepeat{};
    void OnKey(uint32_t serial, uint32_t key, bool pressed);
    struct Output {
        uint32_t Name;
        int Scale{1};
        bool Active{};
    };
    unordered_map<wl_output*, Output> _outputs;
    Eigen::Vector2i _logicalSize;
    std::optional<Eigen::Vector2i> _pendingSize;
    bool _configured{};
    bool _pendingSuspended{};
    bool _flushBlocked{};
    struct Write {
        int Fd;
        string Data;
        size_t Offset{};
    };
    vector<Write> _writes;
    void DrainWrites();
    void Scale();
    void ConfigureSize(int width, int height);
    wl_output_listener _outputListener{};
    wl_surface_listener _surfaceListener{};
    wl_pointer_listener _pointerListener{};
    void Keymap(uint32_t format, int fd, uint32_t size);
    wl_keyboard_listener _keyListener{};
    void SeatCapabilities(uint32_t flags);
    wl_seat_listener _seatListener{};
    wl_data_offer_listener _offerListener{};
    void DiscardOffer(wl_data_offer* offer);
    wl_data_device_listener _dataListener{};
    wl_data_source_listener _sourceListener{};
    xdg_wm_base_listener _shellListener{};
    xdg_surface_listener _xdgListener{};
    xdg_toplevel_listener _topListener{};
    void Global(wl_registry* registry, uint32_t name, std::string_view interface, uint32_t version);
    wl_registry_listener _registryListener{};

    void InitListeners() noexcept;

public:
    explicit WaylandWindow(const WaylandWindowCreateDescriptor& desc);
    ~WaylandWindow() noexcept override;
    void Destroy() noexcept override;
    NativeWindowType GetType() const noexcept override;
    int FileDescriptor() const noexcept override;
    void AppendWriteDescriptors(vector<int>& descriptors) const override;
    int InputTimeoutMs() const noexcept override;
    void ReadEvents(uint32_t limit) noexcept override;
    void Focus() noexcept override;
    void SetPosition(int, int) noexcept override;
    using LinuxWindow::Show;
    void Show() noexcept override;
    void SetSize(int width, int height) noexcept override;
    void SetDecorated(bool value) noexcept override;
    void SetTitle(std::string_view title) noexcept override;
    NativeDesktopCapabilities GetDesktopCapabilities() const noexcept override;
    bool SetClipboardText(std::string_view text) override;
    std::optional<string> GetClipboardText() override;
};

Nullable<unique_ptr<NativeWindow>> CreateWaylandWindow(const WaylandWindowCreateDescriptor& desc) noexcept;

}  // namespace radray
