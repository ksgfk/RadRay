#pragma once

#include <cstdint>
#include <functional>

#include <sigslot/signal.hpp>

#include <radray/types.h>
#include <radray/nullable.h>
#include <radray/window/native_window.h>

#include "linux_window.h"

namespace radray {

class LinuxEventPump final : public NativeEventPump {
    using Registration = weak_ptr<LinuxWindow::Lifetime>;
    struct Event {
        Registration Target;
        uint64_t Generation;
        std::function<void(LinuxWindow&)> Notify;
    };
    vector<Registration> _windows;
    deque<Event> _pending;
    sigslot::signal<NativeWindow*> _modal;
    NativeWindowType _type;
    int _wakeFd;
    NativeEventDelivery _delivery;
    bool _stopped{}, _dispatching{};

public:
    LinuxEventPump(NativeWindowType type, NativeEventDelivery delivery);
    ~LinuxEventPump() noexcept override;
    bool Ready() const noexcept;
    sigslot::signal<NativeWindow*>& EventModalLoopTick() noexcept override;
    bool Register(NativeWindow* window) noexcept override;
    void Unregister(NativeWindow* window) noexcept override;
    void PumpNativeEvents(uint32_t limit) noexcept override;
    void DispatchPendingEvents(const std::function<bool()>& canDispatch) noexcept override;
    void DispatchEvents() noexcept override;
    void DispatchCloseRequest(NativeWindow* w) noexcept override;
    void StopEventDelivery() noexcept override;
    bool QuitRequested() const noexcept override;
    void Wake() noexcept override;
    void WaitEvents(uint32_t timeout) noexcept override;
};

Nullable<unique_ptr<NativeEventPump>> CreateLinuxEventPump(NativeWindowType type, NativeEventDelivery delivery) noexcept;

}  // namespace radray
