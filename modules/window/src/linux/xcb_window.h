#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include <Eigen/Core>
#include <xcb/xcb.h>

#include <radray/types.h>
#include <radray/nullable.h>
#include <radray/window/native_window.h>

#include "linux_window.h"

namespace radray {

class XcbWindow final : public LinuxWindow {
    xcb_connection_t* _connection{};
    xcb_screen_t* _screen{};
    xcb_window_t _id{};
    xcb_atom_t _protocols{}, _delete{}, _utf8{}, _title{}, _clipboard{}, _targets{}, _property{};
    string _selection;
    std::optional<string> _received;
    bool _waiting{}, _incrementalRead{};
    xcb_atom_t _incr{};
    struct Transfer {
        xcb_window_t Requestor;
        xcb_atom_t Property;
        string Text;
        size_t Offset{};
    };
    vector<Transfer> _transfers;
    uint32_t ChunkSize() const;
    void ReadSelectionProperty();
    void AdvanceTransfer(xcb_window_t window, xcb_atom_t property);
    xcb_atom_t Atom(std::string_view name);
    void UpdateScale();
    void SelectionRequest(const xcb_selection_request_event_t& req);
    void OnEvent(const xcb_generic_event_t& event);

public:
    explicit XcbWindow(const X11WindowCreateDescriptor& desc);
    ~XcbWindow() noexcept override;
    void Destroy() noexcept override;
    NativeWindowType GetType() const noexcept override;
    int FileDescriptor() const noexcept override;
    void ReadEvents(uint32_t limit) noexcept override;
    using LinuxWindow::Show;
    void Show() noexcept override;
    void Focus() noexcept override;
    void SetSize(int w, int h) noexcept override;
    void SetPosition(int x, int y) noexcept override;
    void SetDecorated(bool value) noexcept override;
    void SetTitle(std::string_view title) noexcept override;
    NativeDesktopCapabilities GetDesktopCapabilities() const noexcept override;
    std::optional<Eigen::Vector2i> GetDesktopMousePosition() const noexcept override;
    bool SetDesktopMousePosition(Eigen::Vector2i pos) noexcept override;
    bool SetClipboardText(std::string_view text) override;
    std::optional<string> GetClipboardText() override;
};

Nullable<unique_ptr<NativeWindow>> CreateXcbWindow(const X11WindowCreateDescriptor& desc) noexcept;

}  // namespace radray
