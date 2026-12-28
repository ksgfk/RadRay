#include <gtest/gtest.h>

#include <radray/platform.h>

#include <chrono>

#include <radray/logger.h>
#if defined(RADRAY_PLATFORM_WINDOWS)
#include "../src/win32/win32_window.h"

namespace radray {
namespace {

class NativeEventPumpTest : public testing::Test {
protected:
    void SetUp() override {
        NativeWindow::GlobalInit();
        _pump = NativeEventPump::Create(NativeWindowType::Win32HWND, NativeEventDelivery::Deferred).Release();
        ASSERT_TRUE(_pump);
        _window = NativeWindow::Create(Win32WindowCreateDescriptor{.Title = "RadRay event pump test", .Width = 160, .Height = 120, .StartVisible = false}).Release();
        ASSERT_TRUE(_window);
        ASSERT_TRUE(_pump->Register(_window.get()));
        _hwnd = static_cast<HWND>(_window->GetNativeHandler().Handle);
        // Drop creation-time events so each test starts from an empty queue.
        _pump->PumpNativeEvents();
        _pump->DispatchPendingEvents();
    }
    void TearDown() override {
        _window.reset();
        _pump.reset();
        NativeWindow::GlobalShutdown();
    }
    void RecordText() {
        _window->EventTextInput().connect([this](std::string_view text) { _texts.emplace_back(text); });
    }

    unique_ptr<NativeEventPump> _pump;
    unique_ptr<NativeWindow> _window;
    HWND _hwnd{};
    vector<string> _texts;
};

TEST_F(NativeEventPumpTest, CreateRejectsOtherWindowTypes) {
    EXPECT_FALSE(NativeEventPump::Create(NativeWindowType::CocoaNSWindow));
}

TEST_F(NativeEventPumpTest, RegisterRejectsNullWindow) {
    EXPECT_FALSE(_pump->Register(nullptr));
}

TEST_F(NativeEventPumpTest, DeferredEventsWaitForDispatch) {
    RecordText();
    ::SendMessageW(_hwnd, WM_CHAR, 'a', 0);
    EXPECT_TRUE(_texts.empty());
    _pump->DispatchPendingEvents();
    EXPECT_EQ(_texts, (vector<string>{"a"}));
}

TEST_F(NativeEventPumpTest, DispatchPreservesNativeOrder) {
    vector<string> events;
    _window->EventKeyboard().connect([&](KeyCode, Action action) { events.emplace_back(action == Action::RELEASED ? "key up" : "key down"); });
    _window->EventTextInput().connect([&](std::string_view text) { events.emplace_back(text); });
    _window->EventMouseWheel().connect([&](int delta) { events.emplace_back(radray::format("wheel {}", delta)); });
    _window->EventFocused().connect([&](bool focused) { events.emplace_back(focused ? "focus" : "blur"); });
    ::SendMessageW(_hwnd, WM_KEYDOWN, VK_F6, 0);
    ::SendMessageW(_hwnd, WM_CHAR, 'a', 0);
    ::SendMessageW(_hwnd, WM_KEYUP, VK_F6, 0);
    ::SendMessageW(_hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, 120), 0);
    ::SendMessageW(_hwnd, WM_KILLFOCUS, 0, 0);
    _pump->DispatchPendingEvents();
    EXPECT_EQ(events, (vector<string>{"key down", "a", "key up", "wheel 120", "blur"}));
}

TEST_F(NativeEventPumpTest, RepeatedKeyDownReportsRepeat) {
    vector<Action> actions;
    _window->EventKeyboard().connect([&](KeyCode, Action action) { actions.push_back(action); });
    ::SendMessageW(_hwnd, WM_KEYDOWN, VK_F6, 0);
    ::SendMessageW(_hwnd, WM_KEYDOWN, VK_F6, LPARAM{1} << 30);
    _pump->DispatchPendingEvents();
    EXPECT_EQ(actions, (vector<Action>{Action::PRESSED, Action::REPEATED}));
}

TEST_F(NativeEventPumpTest, SurrogatePairBecomesOneUtf8Text) {
    RecordText();
    ::SendMessageW(_hwnd, WM_CHAR, 0xD83D, 0);
    ::SendMessageW(_hwnd, WM_CHAR, 0xDE00, 0);
    _pump->DispatchPendingEvents();
    EXPECT_EQ(_texts, (vector<string>{"\xf0\x9f\x98\x80"}));
}

TEST_F(NativeEventPumpTest, EventsRaisedByCallbacksWaitForNextDispatch) {
    RecordText();
    _window->EventTextInput().connect([this](std::string_view text) {
        if (text == "a") ::SendMessageW(_hwnd, WM_CHAR, 'b', 0);
    });
    ::SendMessageW(_hwnd, WM_CHAR, 'a', 0);
    _pump->DispatchPendingEvents();
    EXPECT_EQ(_texts, (vector<string>{"a"}));
    _pump->DispatchPendingEvents();
    EXPECT_EQ(_texts, (vector<string>{"a", "b"}));
}

TEST_F(NativeEventPumpTest, UnregisterDropsPendingEvents) {
    RecordText();
    ::SendMessageW(_hwnd, WM_CHAR, 'a', 0);
    _pump->Unregister(_window.get());
    ASSERT_TRUE(_pump->Register(_window.get()));
    _pump->DispatchPendingEvents();
    EXPECT_TRUE(_texts.empty());
}

TEST_F(NativeEventPumpTest, PumpNativeEventsCollectsAtMostLimit) {
    RecordText();
    for (int i = 0; i < 10; ++i) ASSERT_TRUE(::PostMessageW(_hwnd, WM_CHAR, 'a', 0));
    _pump->PumpNativeEvents(4);
    _pump->DispatchPendingEvents();
    // Other window messages also count toward the native pump limit.
    EXPECT_LE(_texts.size(), 4u);
    _pump->PumpNativeEvents();
    _pump->DispatchPendingEvents();
    EXPECT_EQ(_texts.size(), 10u);
}

TEST_F(NativeEventPumpTest, CloseRequestIsDeliveredOnce) {
    int closes = 0;
    _window->EventCloseRequested().connect([&] { ++closes; });
    ::SendMessageW(_hwnd, WM_CLOSE, 0, 0);
    EXPECT_TRUE(_window->ShouldClose());
    _pump->DispatchPendingEvents();
    _pump->DispatchCloseRequest(_window.get());
    EXPECT_EQ(closes, 1);
}

TEST_F(NativeEventPumpTest, StopEventDeliveryDiscardsPendingAndLaterEvents) {
    RecordText();
    ::SendMessageW(_hwnd, WM_CHAR, 'a', 0);
    _pump->StopEventDelivery();
    ::SendMessageW(_hwnd, WM_CHAR, 'b', 0);
    _pump->DispatchPendingEvents();
    EXPECT_TRUE(_texts.empty());
}

TEST_F(NativeEventPumpTest, DispatchCloseRequestWorksAfterStop) {
    int closes = 0;
    _window->EventCloseRequested().connect([&] { ++closes; });
    ::SendMessageW(_hwnd, WM_CLOSE, 0, 0);
    _pump->StopEventDelivery();
    _pump->DispatchCloseRequest(_window.get());
    _pump->DispatchCloseRequest(_window.get());
    EXPECT_EQ(closes, 1);
}

TEST_F(NativeEventPumpTest, WakeEndsWaitEarly) {
    _pump->Wake();
    const auto start = std::chrono::steady_clock::now();
    _pump->WaitEvents(5000);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds{2});
}

TEST_F(NativeEventPumpTest, ImmediatePumpDeliversDuringNativeDispatch) {
    _pump->Unregister(_window.get());
    auto immediate = NativeEventPump::Create(NativeWindowType::Win32HWND).Release();
    ASSERT_TRUE(immediate);
    ASSERT_TRUE(immediate->Register(_window.get()));
    RecordText();
    ::SendMessageW(_hwnd, WM_CHAR, 'a', 0);
    EXPECT_EQ(_texts, (vector<string>{"a"}));
    immediate->Unregister(_window.get());
}

}  // namespace
}  // namespace radray
#elif defined(RADRAY_PLATFORM_LINUX)
#ifdef RADRAY_ENABLE_WAYLAND
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include "../src/linux/linux_window.h"
#endif
#ifdef RADRAY_ENABLE_XCB
#include <cstring>
#include <xcb/xcb.h>
#endif
#include <initializer_list>
#include <ostream>
#include <string>
#include <cstdlib>
#include <thread>
#include <radray/window/native_window.h>

namespace radray {

void PrintTo(NativeWindowType type, std::ostream* out) { *out << format_as(type); }

}  // namespace radray

namespace radray {
namespace {
#ifdef RADRAY_ENABLE_WAYLAND
// Keep libwayland's real proxies and event dispatch, and control the wire after initial configuration.
class WaylandTransportTest : public testing::Test {
protected:
    void SetUp() override {
        if (!std::getenv("WAYLAND_DISPLAY") && !std::getenv("WAYLAND_SOCKET")) GTEST_SKIP() << "Wayland display unavailable";
        Window = NativeWindow::Create(WaylandWindowCreateDescriptor{.Width = 96, .Height = 64}).Release();
        ASSERT_TRUE(Window);
        ASSERT_GE(wl_display_roundtrip(Display()), 0);
        ASSERT_GE(wl_display_flush(Display()), 0);
        DisplayFd = Native().FileDescriptor();
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, Sockets), 0);
        Original = fcntl(DisplayFd, F_DUPFD_CLOEXEC, 0);
        ASSERT_GE(Original, 0);
        ASSERT_EQ(dup3(Sockets[0], DisplayFd, O_CLOEXEC), DisplayFd);
    }
    void TearDown() override {
        if (Original >= 0) {
            wl_display_flush(Display());
            EXPECT_EQ(dup3(Original, DisplayFd, O_CLOEXEC), DisplayFd);
            close(Original);
        }
        for (int fd : Sockets)
            if (fd >= 0) close(fd);
    }
    LinuxWindow& Native() { return static_cast<LinuxWindow&>(*Window); }
    wl_display* Display() { return static_cast<wl_display*>(Window->GetNativeHandler().Display); }
    uint32_t ReadRequestObject() {
        uint32_t words[64]{};
        EXPECT_GE(recv(Sockets[1], words, sizeof(words), 0), 8);
        return words[0];
    }
    void Configure(uint32_t object, std::initializer_list<uint32_t> payload) {
        // Both xdg_toplevel.configure and xdg_surface.configure have event opcode zero.
        vector<uint32_t> message{object, static_cast<uint32_t>((2 + payload.size()) * sizeof(uint32_t)) << 16};
        message.insert(message.end(), payload);
        const auto size = message.size() * sizeof(uint32_t);
        ASSERT_EQ(send(Sockets[1], message.data(), size, MSG_NOSIGNAL), static_cast<ssize_t>(size));
        Native().ReadEvents(1);
    }
    unique_ptr<NativeWindow> Window;
    int Sockets[2]{-1, -1};
    int DisplayFd{-1}, Original{-1};
};

TEST_F(WaylandTransportTest, WaitsForDisplayToBecomeWritableAfterBackpressure) {
    char data[4096]{};
    while (send(Sockets[0], data, sizeof(data), MSG_NOSIGNAL) > 0) {}
    ASSERT_EQ(errno, EAGAIN);

    Window->SetTitle("queued");
    Native().ReadEvents(1);
    vector<int> writable;
    Native().AppendWriteDescriptors(writable);
    EXPECT_EQ(writable, (vector<int>{DisplayFd}));

    while (recv(Sockets[1], data, sizeof(data), 0) > 0) {}
    ASSERT_EQ(errno, EAGAIN);
    Native().ReadEvents(1);
    EXPECT_GT(recv(Sockets[1], data, sizeof(data), 0), 0);
    writable.clear();
    Native().AppendWriteDescriptors(writable);
    EXPECT_TRUE(writable.empty());
}

TEST_F(WaylandTransportTest, AppliesLatestToplevelSizeWhenTheSurfaceConfigureArrives) {
    const int scale = static_cast<int>(Window->GetDpiScale());
    Window->SetTitle("toplevel");
    const auto toplevel = ReadRequestObject();
    Window->SetSize(96 * scale, 64 * scale);
    const auto surface = ReadRequestObject();  // xdg_surface.set_window_geometry
    ASSERT_NE(surface, toplevel);

    Configure(toplevel, {110, 80, 0});
    EXPECT_EQ(Window->GetSize(), (Eigen::Vector2i{96, 64} * scale).eval());
    Configure(toplevel, {128, 0, 0});
    Configure(surface, {1});
    EXPECT_EQ(Window->GetSize(), (Eigen::Vector2i{128, 64} * scale).eval());
    Configure(toplevel, {0, 72, 0});
    Configure(surface, {2});
    EXPECT_EQ(Window->GetSize(), (Eigen::Vector2i{128, 72} * scale).eval());
}
#endif
#ifdef RADRAY_ENABLE_XCB
TEST(LinuxEventPumpNativeTest, XcbRejectsSurfaceGeometryOutsideTheProtocolRange) {
    if (!std::getenv("DISPLAY")) GTEST_SKIP() << "XCB display unavailable";
    uint32_t changes = 0;
    auto window = NativeWindow::Create(XcbWindowCreateDescriptor{.Width = 96, .Height = 64, .StartVisible = false}).Release();
    ASSERT_TRUE(window);
    window->EventBeforeSurfaceChange().connect([&] { ++changes; });
    window->SetSize(65537, 64);
    window->SetSize(96, 65537);
    window->SetPosition(-32769, 0);
    window->SetPosition(0, 32768);
    EXPECT_EQ(changes, 0u);
    window->SetSize(97, 65);
    window->SetPosition(-1, 1);
    EXPECT_EQ(changes, 2u);
}

TEST(LinuxEventPumpNativeTest, FullOcclusionPausesVisibilityUntilExposedOnXcb) {
    if (!std::getenv("DISPLAY")) GTEST_SKIP() << "XCB display unavailable";
    auto window = NativeWindow::Create(XcbWindowCreateDescriptor{.Title = "RadRay visibility", .Width = 96, .Height = 64}).Release();
    ASSERT_TRUE(window);
    auto pump = NativeEventPump::Create(window->GetType()).Release();
    ASSERT_TRUE(pump && pump->Register(window.get()));
    for (int i = 0; i < 40 && window->IsMinimized(); ++i) {
        pump->WaitEvents(25);
        pump->DispatchEvents();
    }
    ASSERT_FALSE(window->IsMinimized());
    const auto native = window->GetNativeHandler();
    auto* connection = static_cast<xcb_connection_t*>(native.Display);
    const auto id = static_cast<xcb_window_t>(reinterpret_cast<uintptr_t>(native.Handle));
    auto visibility = [&](xcb_visibility_t state) {
        xcb_visibility_notify_event_t notify{};
        notify.response_type = XCB_VISIBILITY_NOTIFY;
        notify.window = id;
        notify.state = state;
        xcb_generic_event_t event{};
        std::memcpy(&event, &notify, sizeof(notify));
        auto cookie = xcb_send_event_checked(connection, 0, id, XCB_EVENT_MASK_VISIBILITY_CHANGE, reinterpret_cast<const char*>(&event));
        auto* error = xcb_request_check(connection, cookie);
        EXPECT_EQ(error, nullptr);
        std::free(error);
        pump->DispatchEvents();
    };
    visibility(XCB_VISIBILITY_FULLY_OBSCURED);
    EXPECT_FALSE(window->IsVisible());
    EXPECT_FALSE(window->IsMinimized());
    visibility(XCB_VISIBILITY_PARTIALLY_OBSCURED);
    EXPECT_TRUE(window->IsVisible());
}

TEST(LinuxEventPumpNativeTest, DeliversNativeCloseOnceOnXcb) {
    if (!std::getenv("DISPLAY")) GTEST_SKIP() << "XCB display unavailable";
    auto window = NativeWindow::Create(XcbWindowCreateDescriptor{.Title = "RadRay close", .Width = 96, .Height = 64})
                      .Release();
    ASSERT_TRUE(window);
    auto pump = NativeEventPump::Create(window->GetType()).Release();
    ASSERT_TRUE(pump && pump->Register(window.get()));
    int closes = 0;
    window->EventCloseRequested().connect([&] { ++closes; });
    const auto native = window->GetNativeHandler();
    ASSERT_TRUE(native.IsValid());
    auto* connection = static_cast<xcb_connection_t*>(native.Display);
    auto id = static_cast<xcb_window_t>(reinterpret_cast<uintptr_t>(native.Handle));
    const auto getAtom = [&](const char* name) {
        auto* reply = xcb_intern_atom_reply(connection, xcb_intern_atom(connection, 1, std::strlen(name), name), nullptr);
        xcb_atom_t atom = reply ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
        std::free(reply);
        return atom;
    };
    xcb_client_message_event_t message{};
    message.response_type = XCB_CLIENT_MESSAGE;
    message.format = 32;
    message.window = id;
    message.type = getAtom("WM_PROTOCOLS");
    message.data.data32[0] = getAtom("WM_DELETE_WINDOW");
    ASSERT_NE(message.type, XCB_ATOM_NONE);
    ASSERT_NE(message.data.data32[0], XCB_ATOM_NONE);
    xcb_send_event(connection, 0, id, 0, reinterpret_cast<const char*>(&message));
    xcb_flush(connection);
    for (int i = 0; i < 40 && !window->ShouldClose(); ++i) {
        pump->WaitEvents(25);
        pump->PumpNativeEvents();
    }
    EXPECT_TRUE(window->ShouldClose());
    EXPECT_EQ(closes, 1);
    pump->DispatchCloseRequest(window.get());
    EXPECT_EQ(closes, 1);
}

#endif

class LinuxEventPumpTest : public testing::TestWithParam<NativeWindowType> {};

TEST_P(LinuxEventPumpTest, DispatchesOnlyRegisteredLiveWindows) {
    const bool usesXcbWindow = GetParam() == NativeWindowType::Xcb;
    if (!std::getenv(usesXcbWindow ? "DISPLAY" : "WAYLAND_DISPLAY")) GTEST_SKIP() << "Display unavailable";
    const NativeWindowCreateDescriptor desc = usesXcbWindow
        ? NativeWindowCreateDescriptor{XcbWindowCreateDescriptor{.Title = "RadRay event pump", .Width = 128, .Height = 96, .Resizable = true}}
        : NativeWindowCreateDescriptor{WaylandWindowCreateDescriptor{.Title = "RadRay event pump", .Width = 128, .Height = 96, .Resizable = true}};
    auto first = NativeWindow::Create(desc).Release();
    auto second = NativeWindow::Create(desc).Release();
    ASSERT_TRUE(first && second);
    auto pump = NativeEventPump::Create(first->GetType(), NativeEventDelivery::Deferred).Release();
    ASSERT_TRUE(pump);
    ASSERT_TRUE(pump->Register(first.get()));
    ASSERT_TRUE(pump->Register(second.get()));
    auto settle = [&] {
        for (int i = 0; i < 20; ++i) {
            pump->PumpNativeEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };
    settle();
    pump->DispatchPendingEvents();
    int firstEvents = 0, secondEvents = 0;
    first->EventResized().connect([&](int, int) { ++firstEvents; });
    second->EventResized().connect([&](int, int) { ++secondEvents; });
    first->SetSize(144, 112);
    second->SetSize(148, 116);
    settle();
    EXPECT_EQ(firstEvents, 0);
    EXPECT_EQ(secondEvents, 0);
    second.reset();
    pump->DispatchPendingEvents();
    EXPECT_GT(firstEvents, 0);
    EXPECT_EQ(secondEvents, 0);
    pump->Unregister(first.get());
    pump->Wake();
    const auto start = std::chrono::steady_clock::now();
    pump->WaitEvents(500);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(400));
}
INSTANTIATE_TEST_SUITE_P(Protocols, LinuxEventPumpTest,
                         testing::ValuesIn(std::initializer_list<NativeWindowType>{
#ifdef RADRAY_ENABLE_XCB
                             NativeWindowType::Xcb,
#endif
#ifdef RADRAY_ENABLE_WAYLAND
                             NativeWindowType::Wayland,
#endif
                         }),
                         [](const testing::TestParamInfo<NativeWindowType>& param) { return std::string(format_as(param.param)); });
}  // namespace
}  // namespace radray
#endif
