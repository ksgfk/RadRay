#include "linux_event_pump.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <utility>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <radray/logger.h>

namespace radray {

LinuxEventPump::LinuxEventPump(NativeWindowType type, NativeEventDelivery delivery)
    : _type(type), _wakeFd(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), _delivery(delivery) {}

LinuxEventPump::~LinuxEventPump() noexcept {
    for (auto& ref : _windows)
        if (auto life = ref.lock()) life->ServicePeers = {};
    if (_wakeFd >= 0) close(_wakeFd);
}

bool LinuxEventPump::Ready() const noexcept { return _wakeFd >= 0; }

sigslot::signal<NativeWindow*>& LinuxEventPump::EventModalLoopTick() noexcept { return _modal; }

bool LinuxEventPump::Register(NativeWindow* window) noexcept {
    auto* w = dynamic_cast<LinuxWindow*>(window);
    if (!w || w->GetType() != _type || !w->IsValid()) return false;
    std::erase_if(_windows, [](auto& ref) { return ref.expired(); });
    for (auto& ref : _windows)
        if (ref.lock() == w->Life) return true;
    if (w->Life->ServicePeers) return false;
    ++w->Life->Registration;
    w->Life->ServicePeers = [this, w] {
        for (const auto& ref : _windows) {
            auto life = ref.lock();
            if (life && life->Window && life->Window != w) life->Window->ReadEvents(32);
        }
    };
    _windows.emplace_back(w->Life);
    return true;
}

void LinuxEventPump::Unregister(NativeWindow* window) noexcept {
    const auto match = [window](const Registration& ref) { auto life = ref.lock(); return !life || life->Window == window; };
    for (auto& ref : _windows) {
        if (auto life = ref.lock(); life && life->Window == window) {
            ++life->Registration;
            life->ServicePeers = {};
            life->Window->Events.clear();
        }
    }
    std::erase_if(_windows, match);
    std::erase_if(_pending, [&](const Event& e) { return match(e.Target); });
}

void LinuxEventPump::PumpNativeEvents(uint32_t limit) noexcept {
    for (auto& ref : _windows) {
        auto life = ref.lock();
        if (!life || !life->Window) continue;
        auto& w = *life->Window;
        w.ReadEvents(limit);
        while (!w.Events.empty() && limit) {
            if (!_stopped) _pending.push_back({ref, life->Registration, std::move(w.Events.front())});
            w.Events.pop_front();
            --limit;
        }
    }
    if (_delivery == NativeEventDelivery::Immediate) DispatchPendingEvents({});
}

void LinuxEventPump::DispatchPendingEvents(const std::function<bool()>& canDispatch) noexcept {
    if (_dispatching || _stopped) return;
    _dispatching = true;
    auto batch = std::move(_pending);
    _pending.clear();
    while (!batch.empty() && !_stopped && (!canDispatch || canDispatch())) {
        auto e = std::move(batch.front());
        batch.pop_front();
        auto life = e.Target.lock();
        if (life && life->Window && life->Registration == e.Generation)
            e.Notify(*life->Window);
    }
    _dispatching = false;
    if (!_stopped) _pending.insert(_pending.begin(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
}

void LinuxEventPump::DispatchEvents() noexcept {
    PumpNativeEvents(_delivery == NativeEventDelivery::Immediate ? std::numeric_limits<uint32_t>::max() : 256);
    if (_delivery == NativeEventDelivery::Deferred) DispatchPendingEvents({});
}

void LinuxEventPump::DispatchCloseRequest(NativeWindow* w) noexcept {
    if (auto* native = dynamic_cast<LinuxWindow*>(w)) native->EmitClose();
}

void LinuxEventPump::StopEventDelivery() noexcept {
    _stopped = true;
    _pending.clear();
}

bool LinuxEventPump::QuitRequested() const noexcept { return false; }

void LinuxEventPump::Wake() noexcept { eventfd_write(_wakeFd, 1); }

void LinuxEventPump::WaitEvents(uint32_t timeout) noexcept {
    if (!_pending.empty()) return;
    vector<pollfd> fds{{_wakeFd, POLLIN, 0}};
    vector<int> writeFds;
    int wait = static_cast<int>(std::min<uint32_t>(timeout, std::numeric_limits<int>::max()));
    for (auto& ref : _windows) {
        auto life = ref.lock();
        if (!life || !life->Window) continue;
        life->Window->ReadEvents(1);
        if (!life->Window->Events.empty()) return;
        fds.push_back({life->Window->FileDescriptor(), POLLIN, 0});
        life->Window->AppendWriteDescriptors(writeFds);
        wait = std::min(wait, life->Window->InputTimeoutMs());
    }
    for (int fd : writeFds) fds.push_back({fd, POLLOUT, 0});
    if (poll(fds.data(), fds.size(), wait) > 0 && fds.front().revents) {
        eventfd_t count;
        eventfd_read(_wakeFd, &count);
    }
}

Nullable<unique_ptr<NativeEventPump>> CreateLinuxEventPump(NativeWindowType type, NativeEventDelivery delivery) noexcept {
    switch (type) {
#ifdef RADRAY_ENABLE_X11
        case NativeWindowType::X11: break;
#endif
#ifdef RADRAY_ENABLE_WAYLAND
        case NativeWindowType::Wayland: break;
#endif
        default:
            RADRAY_ERR_LOG("Window event pump support is disabled for {}", type);
            return nullptr;
    }
    auto pump = make_unique<LinuxEventPump>(type, delivery);
    if (!pump->Ready()) return nullptr;
    return pump;
}
}  // namespace radray
