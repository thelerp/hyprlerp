#include <Compositor.hpp>
#include <config/ConfigManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <permissions/DynamicPermissionManager.hpp>
#include <protocols/ImageCaptureSource.hpp>
#include <protocols/ImageCopyCapture.hpp>
#include <protocols/LockNotify.hpp>
#include <protocols/Screencopy.hpp>
#include <protocols/SessionLock.hpp>
#include <protocols/core/Output.hpp>
#include <protocols/core/Seat.hpp>
#include <render/Context.hpp>
#include <render/Framebuffer.hpp>
#include <render/SceneResources.hpp>
#include <seat/SeatManager.hpp>
#include <sessionLock/SessionLockManager.hpp>
#include <state/MonitorState.hpp>

#include <ext-image-capture-source-v1.hpp>
#include <ext-image-copy-capture-v1.hpp>
#include <ext-session-lock-v1.hpp>
#include <hyprland-lock-notify-v1.hpp>
#include <wayland.hpp>
#include <wlr-screencopy-unstable-v1.hpp>

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <sys/socket.h>
#include <vector>

using namespace Render;
using namespace Hyprutils::OS;

namespace {
    struct SWireMsg {
        uint32_t              objectID = 0;
        uint32_t              opcode   = 0;
        std::vector<uint32_t> payload;
    };

    void sendWire(int fd, uint32_t objectID, uint32_t opcode, const std::vector<uint32_t>& payload = {}) {
        std::vector<uint32_t> msg;
        msg.reserve(2 + payload.size());
        const uint32_t sizeBytes = sc<uint32_t>((2 + payload.size()) * sizeof(uint32_t));
        msg.push_back(objectID);
        msg.push_back((sizeBytes << 16) | opcode);
        msg.insert(msg.end(), payload.begin(), payload.end());
        const ssize_t bytes = sc<ssize_t>(msg.size() * sizeof(uint32_t));
        ASSERT_EQ(send(fd, msg.data(), bytes, MSG_NOSIGNAL), bytes);
    }

    std::vector<SWireMsg> readWire(int fd) {
        std::vector<uint8_t>      raw;
        std::array<uint8_t, 4096> buf{};
        for (;;) {
            const ssize_t n = recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
            if (n <= 0)
                break;
            raw.insert(raw.end(), buf.data(), buf.data() + n);
        }

        std::vector<SWireMsg> out;
        size_t                off = 0;
        while (off + 8 <= raw.size()) {
            uint32_t obj = 0, hdr = 0;
            std::memcpy(&obj, raw.data() + off, 4);
            std::memcpy(&hdr, raw.data() + off + 4, 4);
            const uint32_t sizeBytes = hdr >> 16;
            const uint32_t opcode    = hdr & 0xFFFF;
            if (sizeBytes < 8 || off + sizeBytes > raw.size())
                break;
            SWireMsg     m{.objectID = obj, .opcode = opcode};
            const size_t words = (sizeBytes - 8) / 4;
            m.payload.resize(words);
            if (words > 0)
                std::memcpy(m.payload.data(), raw.data() + off + 8, words * 4);
            out.push_back(std::move(m));
            off += sizeBytes;
        }
        return out;
    }

    bool hasEvent(const std::vector<SWireMsg>& msgs, uint32_t objectID, uint32_t opcode) {
        for (const auto& m : msgs) {
            if (m.objectID == objectID && m.opcode == opcode)
                return true;
        }
        return false;
    }
}

TEST(CapturePrivacy, OnlyExplicitCaptureSessionsFilterPrivateContent) {
    for (const bool isolated : {false, true}) {
        CRenderContext ctx;
        auto           resources = isolated ? makeShared<CSceneResources>(SP<IFramebuffer>{}) : makeShared<CSceneResources>(PHLMONITORREF{});
        ASSERT_TRUE(ctx.begin(resources));
        EXPECT_EQ(ctx.readOnlyEffects(), isolated);
        EXPECT_FALSE(ctx.m_renderingCapture);

        for (const bool capture : {false, true}) {
            for (const bool snapshot : {false, true}) {
                for (const bool feedbackBlocked : {false, true}) {
                    ctx.m_renderingCapture     = capture;
                    ctx.m_renderingSnapshot    = snapshot;
                    ctx.m_blockSurfaceFeedback = feedbackBlocked;
                    EXPECT_TRUE(ctx.shouldRenderContent(false));
                    EXPECT_EQ(ctx.shouldRenderContent(true), !capture);
                }
            }
        }
    }
}

TEST(CapturePrivacy, ResetAndReuseDoNotInheritCapturePrivacy) {
    CRenderContext ctx;
    EXPECT_FALSE(ctx.m_renderingCapture);
    ASSERT_TRUE(ctx.begin());
    ctx.m_renderingCapture = true;
    EXPECT_FALSE(ctx.shouldRenderContent(true));
    ctx.reset();
    EXPECT_FALSE(ctx.m_renderingCapture);
    EXPECT_TRUE(ctx.shouldRenderContent(true));
    ASSERT_TRUE(ctx.begin());
    EXPECT_FALSE(ctx.m_renderingCapture);
    EXPECT_TRUE(ctx.shouldRenderContent(true));
}

TEST(CapturePrivacy, DeniedCursorCaptureSessionCreatesResourceAndScreencopyFailsDefunctOutput) {
    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> display{wl_display_create(), &wl_display_destroy};
    ASSERT_NE(display, nullptr);

    auto prevEventBus   = std::move(Event::bus());
    auto prevWatcher    = std::move(Config::watcher());
    auto prevConfig     = std::move(Config::mgr());
    auto prevCompositor = std::move(Core::compositor());
    auto prevMonState   = std::move(State::monitorState());
    auto prevEventLoop  = std::move(EventLoop::mgr());
    auto prevPerms      = std::move(Permissions::mgr());
    auto prevSeat       = std::move(PROTO::seat);
    auto prevSeatMgr    = std::move(Seat::mgr());
    auto prevLockNotify = std::move(PROTO::lockNotify);
    auto prevLockProto  = std::move(PROTO::sessionLock);
    auto prevLockMgr    = std::move(SessionLock::mgr());
    auto prevSource     = std::move(PROTO::imageCaptureSource);
    auto prevCopy       = std::move(PROTO::imageCopyCapture);
    auto prevScreencopy = std::move(PROTO::screencopy);

    Event::bus()                      = makeUnique<Event::CEventBus>();
    State::monitorState()             = makeUnique<State::CMonitorStateTracker>();
    Core::compositor()                = makeUnique<Core::CCompositor>(true);
    Core::compositor()->m_wlDisplay   = display.get();
    Core::compositor()->m_wlEventLoop = wl_display_get_event_loop(display.get());
    EventLoop::mgr()                  = makeUnique<EventLoop::CEventLoopManager>(display.get(), Core::compositor()->m_wlEventLoop);
    Config::watcher()                 = makeUnique<Config::CConfigWatcher>();
    Config::mgr()                     = makeUnique<Config::Lua::CConfigManager>();
    CConfigValueBase::flushCaches();
    Permissions::mgr()        = makeUnique<Permissions::CDynamicPermissionManager>();
    PROTO::seat               = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "seat-cap-test");
    Seat::mgr()               = makeUnique<Seat::CSeatManager>();
    PROTO::lockNotify         = makeUnique<CLockNotifyProtocol>(&hyprland_lock_notifier_v1_interface, 1, "ln-cap-test");
    PROTO::sessionLock        = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "sl-cap-test");
    SessionLock::mgr()        = makeUnique<SessionLock::CSessionLockManager>();
    PROTO::imageCaptureSource = makeUnique<CImageCaptureSourceProtocol>();
    PROTO::imageCopyCapture   = makeUnique<CImageCopyCaptureProtocol>(&ext_image_copy_capture_manager_v1_interface, 1, "icc-cap-test");
    PROTO::screencopy         = makeUnique<CScreencopyProtocol>(&zwlr_screencopy_manager_v1_interface, 3, "sc-cap-test");

    *CConfigValue<Config::INTEGER>("ecosystem:enforce_permissions").ptr() = 1;
    Permissions::mgr()->addConfigPermissionRule(".*", PERMISSION_TYPE_CURSOR_POS, PERMISSION_RULE_ALLOW_MODE_DENY);

    std::array<int, 2> fds = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data()), 0);
    CFileDescriptor server{fds[0]};
    CFileDescriptor sock{fds[1]};
    wl_client*      client = wl_client_create(display.get(), server.get());
    ASSERT_NE(client, nullptr);
    server.take();

    auto dispatch = [&]() {
        ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(display.get()), 0), 0);
        wl_display_flush_clients(display.get());
    };

    // Bind seat (id=2), image_copy_capture_manager (id=3), screencopy_manager (id=4), then get_pointer (id=5).
    PROTO::seat->bindManager(client, nullptr, 7, 2);
    PROTO::imageCopyCapture->bindManager(client, nullptr, 1, 3);
    PROTO::screencopy->bindManager(client, nullptr, 3, 4);
    ASSERT_NO_FATAL_FAILURE(sendWire(sock.get(), 2, 0, {5})); // wl_seat.get_pointer
    dispatch();

    // Create a defunct wl_output (id=6) and a capture source (id=7) referencing no live monitor.
    auto defunctOut    = makeShared<CWLOutputResource>(makeShared<CWlOutput>(client, 1, 6), nullptr, WP<CWLOutputProtocol>{});
    defunctOut->m_self = defunctOut;
    auto capSource     = makeShared<CImageCaptureSource>(makeShared<CExtImageCaptureSourceV1>(client, 1, 7), PHLMONITOR{});
    capSource->m_self  = capSource;
    dispatch();
    (void)readWire(sock.get());

    // 1. Even with CURSOR_POS denied, create_pointer_cursor_session (opcode 1, id=8) MUST create the object
    // so get_capture_session (opcode 1 on id=8, new_id=9) sends stopped (opcode 5 on id=9) instead of invalid object.
    ASSERT_NO_FATAL_FAILURE(sendWire(sock.get(), 3, 1, {8, 7, 5}));
    ASSERT_NO_FATAL_FAILURE(sendWire(sock.get(), 8, 1, {9}));
    dispatch();

    const auto iccEvents = readWire(sock.get());
    EXPECT_FALSE(hasEvent(iccEvents, 1, 0)); // no wl_display.error
    EXPECT_TRUE(hasEvent(iccEvents, 9, 5));  // ext_image_copy_capture_session_v1.stopped

    // 2. Screencopy capture_output (opcode 0, frame_id=10, overlay_cursor=0, output=6) on defunct output
    // must create the frame and send failed (opcode 3) instead of posting error -1.
    ASSERT_NO_FATAL_FAILURE(sendWire(sock.get(), 4, 0, {10, 0, 6}));
    dispatch();

    const auto scEvents = readWire(sock.get());
    EXPECT_FALSE(hasEvent(scEvents, 1, 0));  // no wl_display.error
    EXPECT_TRUE(hasEvent(scEvents, 10, 3));  // zwlr_screencopy_frame_v1.failed

    wl_display_destroy_clients(display.get());
    capSource.reset();
    defunctOut.reset();
    PROTO::screencopy.reset();
    PROTO::imageCopyCapture.reset();
    PROTO::imageCaptureSource.reset();
    SessionLock::mgr().reset();
    PROTO::sessionLock.reset();
    PROTO::lockNotify.reset();
    Seat::mgr().reset();
    PROTO::seat.reset();
    Permissions::mgr().reset();
    EventLoop::mgr().reset();
    Core::compositor().reset();
    State::monitorState().reset();
    Config::mgr().reset();
    Config::watcher().reset();
    Event::bus().reset();
    display.reset();

    PROTO::screencopy         = std::move(prevScreencopy);
    PROTO::imageCopyCapture   = std::move(prevCopy);
    PROTO::imageCaptureSource = std::move(prevSource);
    SessionLock::mgr()        = std::move(prevLockMgr);
    PROTO::sessionLock        = std::move(prevLockProto);
    PROTO::lockNotify         = std::move(prevLockNotify);
    Seat::mgr()               = std::move(prevSeatMgr);
    PROTO::seat               = std::move(prevSeat);
    Permissions::mgr()        = std::move(prevPerms);
    EventLoop::mgr()          = std::move(prevEventLoop);
    State::monitorState()     = std::move(prevMonState);
    Core::compositor()        = std::move(prevCompositor);
    Config::mgr()             = std::move(prevConfig);
    Config::watcher()         = std::move(prevWatcher);
    Event::bus()              = std::move(prevEventBus);
    if (Config::mgr())
        CConfigValueBase::flushCaches();
}
