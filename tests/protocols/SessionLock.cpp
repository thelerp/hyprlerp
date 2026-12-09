#include <Compositor.hpp>
#include <config/ConfigManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/lua/bindings/LuaBindingsInternal.hpp>
#include <config/shared/actions/ConfigActions.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/state/FocusState.hpp>
#include <event/EventBus.hpp>
#include <ipc/s1/S1.hpp>
#include <ipc/s2/S2.hpp>
#include <managers/SeatManager.hpp>
#include <managers/SessionLockManager.hpp>
#include <managers/eventLoop/EventLoopManager.hpp>
#include <managers/input/InputManager.hpp>
#include <managers/input/ShowDesktop.hpp>
#include <managers/input/trackpad/TrackpadGestures.hpp>
#include <managers/overview/MissionControl.hpp>
#include <render/decorations/titlebar/TitleBar.hpp>
#include <protocols/CursorShape.hpp>
#include <protocols/IdleInhibit.hpp>
#include <protocols/InputMethodV2.hpp>
#include <protocols/LockNotify.hpp>
#include <protocols/PointerGestures.hpp>
#include <protocols/SessionLock.hpp>
#include <protocols/ShortcutsInhibit.hpp>
#include <protocols/TextInputV1.hpp>
#include <protocols/TextInputV3.hpp>
#include <protocols/VirtualKeyboard.hpp>
#include <protocols/VirtualPointer.hpp>
#include <protocols/core/DataDevice.hpp>
#include <protocols/core/Seat.hpp>
#include <state/MonitorState.hpp>

#include <cursor-shape-v1.hpp>
#include <idle-inhibit-unstable-v1.hpp>
#include <input-method-unstable-v2.hpp>
#include <keyboard-shortcuts-inhibit-unstable-v1.hpp>
#include <pointer-gestures-unstable-v1.hpp>
#include <text-input-unstable-v1.hpp>
#include <text-input-unstable-v3.hpp>
#include <virtual-keyboard-unstable-v1.hpp>
#include <wlr-virtual-pointer-unstable-v1.hpp>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
}

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include <ext-session-lock-v1.hpp>
#include <hyprland-lock-notify-v1.hpp>
#include <wayland.hpp>

using namespace Hyprutils::OS;

class CSessionLockManagerTestAccessor {
  public:
    static void beginManagedAuth(CSessionLockManager& mgr, wl_client* client) {
        mgr.m_managedLockActive = true;
        mgr.attachAuthorizedClient(client);
    }

    static wl_client* authorizedClient(const CSessionLockManager& mgr) {
        return mgr.m_pAuthorizedLockClient;
    }

    static pid_t managedPid(const CSessionLockManager& mgr) {
        return mgr.m_managedLockPid;
    }

    static bool hasRespawnTimer(const CSessionLockManager& mgr) {
        return mgr.m_respawnTimer != nullptr && !mgr.m_respawnTimer->cancelled();
    }

    static size_t crashCount(const CSessionLockManager& mgr) {
        return mgr.m_crashTimestamps.size();
    }

    static bool scheduleRespawnAt(CSessionLockManager& mgr, Time::steady_tp now) {
        return mgr.scheduleManagedRespawn(now);
    }

    static std::chrono::milliseconds backoffForAttempt(size_t attempt) {
        return CSessionLockManager::respawnBackoffForAttempt(attempt);
    }
};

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

    struct STestClient {
        wl_client*      client = nullptr;
        CFileDescriptor sock;

        void            create(wl_display* display) {
            std::array<int, 2> fds = {-1, -1};
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data()), 0);
            CFileDescriptor server{fds[0]};
            sock   = CFileDescriptor{fds[1]};
            client = wl_client_create(display, server.get());
            ASSERT_NE(client, nullptr);
            server.take();
        }
    };

    bool hasEvent(const std::vector<SWireMsg>& msgs, uint32_t objectID, uint32_t opcode) {
        for (const auto& m : msgs) {
            if (m.objectID == objectID && m.opcode == opcode)
                return true;
        }
        return false;
    }

    class CSessionLockProtocolTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_prevEventBus    = std::move(Event::bus());
            m_prevWatcher     = std::move(Config::watcher());
            m_prevConfig      = std::move(Config::mgr());
            m_prevFocusState  = std::move(Desktop::focusState());
            m_prevCompositor  = std::move(g_pCompositor);
            m_prevSeatMgr     = std::move(g_pSeatManager);
            m_prevLockMgr     = std::move(g_pSessionLockManager);
            m_prevEventLoop   = std::move(g_pEventLoopManager);
            m_prevSeat        = std::move(PROTO::seat);
            m_prevSessionLock = std::move(PROTO::sessionLock);
            m_prevLockNotify  = std::move(PROTO::lockNotify);

            Event::bus()                 = makeUnique<Event::CEventBus>();
            m_prevMonState               = std::move(State::monitorState());
            State::monitorState()        = makeUnique<State::CMonitorStateTracker>();
            Desktop::focusState()        = makeShared<Desktop::CFocusState>();
            g_pCompositor                = makeUnique<CCompositor>(true);
            g_pCompositor->m_wlDisplay   = m_display.get();
            g_pCompositor->m_wlEventLoop = wl_display_get_event_loop(m_display.get());
            g_pEventLoopManager          = makeUnique<CEventLoopManager>(m_display.get(), g_pCompositor->m_wlEventLoop);
            Config::watcher()            = makeUnique<Config::CConfigWatcher>();
            Config::mgr()                = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            PROTO::seat           = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "seat-lock-test");
            g_pSeatManager        = makeUnique<CSeatManager>();
            PROTO::lockNotify     = makeUnique<CLockNotifyProtocol>(&hyprland_lock_notifier_v1_interface, 1, "lock-notify-test");
            PROTO::sessionLock    = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "session-lock-test");
            g_pSessionLockManager = makeUnique<CSessionLockManager>();
        }

        void TearDown() override {
            if (m_display)
                wl_display_destroy_clients(m_display.get());

            g_pSessionLockManager.reset();
            PROTO::sessionLock.reset();
            PROTO::lockNotify.reset();
            g_pSeatManager.reset();
            PROTO::seat.reset();
            g_pEventLoopManager.reset();
            g_pCompositor.reset();
            State::monitorState().reset();
            Desktop::focusState().reset();
            Config::mgr().reset();
            Config::watcher().reset();
            Event::bus().reset();
            m_display.reset();

            PROTO::lockNotify     = std::move(m_prevLockNotify);
            PROTO::sessionLock    = std::move(m_prevSessionLock);
            PROTO::seat           = std::move(m_prevSeat);
            g_pEventLoopManager   = std::move(m_prevEventLoop);
            g_pSessionLockManager = std::move(m_prevLockMgr);
            g_pSeatManager        = std::move(m_prevSeatMgr);
            g_pCompositor         = std::move(m_prevCompositor);
            State::monitorState() = std::move(m_prevMonState);
            Desktop::focusState() = std::move(m_prevFocusState);
            Config::mgr()         = std::move(m_prevConfig);
            Config::watcher()     = std::move(m_prevWatcher);
            Event::bus()          = std::move(m_prevEventBus);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
        }

        void dispatch() {
            ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
            wl_display_flush_clients(m_display.get());
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        UP<Event::CEventBus>                                       m_prevEventBus;
        UP<Config::CConfigWatcher>                                 m_prevWatcher;
        UP<Config::IConfigManager>                                 m_prevConfig;
        SP<Desktop::CFocusState>                                   m_prevFocusState;
        UP<State::CMonitorStateTracker>                            m_prevMonState;
        UP<CCompositor>                                            m_prevCompositor;
        UP<CSeatManager>                                           m_prevSeatMgr;
        UP<CSessionLockManager>                                    m_prevLockMgr;
        UP<CEventLoopManager>                                      m_prevEventLoop;
        UP<CWLSeatProtocol>                                        m_prevSeat;
        UP<CSessionLockProtocol>                                   m_prevSessionLock;
        UP<CLockNotifyProtocol>                                    m_prevLockNotify;
    };

    TEST_F(CSessionLockProtocolTest, LiveLockCannotBeSupersededEvenWhenRestoreEnabled) {
        *CConfigValue<Config::INTEGER>("misc:allow_session_lock_restore").ptr() = 1;

        STestClient legit, second;
        ASSERT_NO_FATAL_FAILURE(legit.create(m_display.get()));
        ASSERT_NO_FATAL_FAILURE(second.create(m_display.get()));

        PROTO::sessionLock->bindManager(legit.client, nullptr, 1, 2);
        PROTO::sessionLock->bindManager(second.client, nullptr, 1, 2);

        ASSERT_NO_FATAL_FAILURE(sendWire(legit.sock.get(), 2, 1, {3}));
        dispatch();

        EXPECT_TRUE(PROTO::sessionLock->isLocked());
        EXPECT_TRUE(g_pSessionLockManager->clientLocked());
        EXPECT_TRUE(hasEvent(readWire(legit.sock.get()), 3, 0)); // locked

        ASSERT_NO_FATAL_FAILURE(sendWire(second.sock.get(), 2, 1, {3}));
        dispatch();

        const auto secondEvents = readWire(second.sock.get());
        EXPECT_TRUE(hasEvent(secondEvents, 3, 1));  // finished
        EXPECT_FALSE(hasEvent(secondEvents, 3, 0)); // must not receive locked

        ASSERT_NO_FATAL_FAILURE(sendWire(second.sock.get(), 3, 2)); // unlock_and_destroy
        dispatch();

        EXPECT_TRUE(PROTO::sessionLock->isLocked());
        EXPECT_TRUE(g_pSessionLockManager->clientLocked());
    }

    TEST_F(CSessionLockProtocolTest, AbandonedLockAllowsRecoveryWhenPermitted) {
        STestClient crashed, denied, recovered;
        ASSERT_NO_FATAL_FAILURE(crashed.create(m_display.get()));
        ASSERT_NO_FATAL_FAILURE(denied.create(m_display.get()));
        ASSERT_NO_FATAL_FAILURE(recovered.create(m_display.get()));

        PROTO::sessionLock->bindManager(crashed.client, nullptr, 1, 2);
        PROTO::sessionLock->bindManager(denied.client, nullptr, 1, 2);
        PROTO::sessionLock->bindManager(recovered.client, nullptr, 1, 2);

        ASSERT_NO_FATAL_FAILURE(sendWire(crashed.sock.get(), 2, 1, {3}));
        dispatch();
        ASSERT_TRUE(PROTO::sessionLock->isLocked());
        ASSERT_TRUE(g_pSessionLockManager->clientLocked());

        wl_client_destroy(crashed.client);
        crashed.client = nullptr;
        crashed.sock.reset();
        dispatch();

        EXPECT_TRUE(PROTO::sessionLock->isLocked());
        EXPECT_FALSE(g_pSessionLockManager->clientLocked());

        *CConfigValue<Config::INTEGER>("misc:allow_session_lock_restore").ptr() = 0;
        g_pCompositor->m_startLocked                                            = false;
        ASSERT_NO_FATAL_FAILURE(sendWire(denied.sock.get(), 2, 1, {3}));
        dispatch();
        EXPECT_TRUE(hasEvent(readWire(denied.sock.get()), 3, 1)); // finished

        *CConfigValue<Config::INTEGER>("misc:allow_session_lock_restore").ptr() = 1;
        ASSERT_NO_FATAL_FAILURE(sendWire(recovered.sock.get(), 2, 1, {3}));
        dispatch();
        EXPECT_TRUE(hasEvent(readWire(recovered.sock.get()), 3, 0)); // locked
        EXPECT_TRUE(PROTO::sessionLock->isLocked());
        EXPECT_TRUE(g_pSessionLockManager->clientLocked());
    }

    TEST_F(CSessionLockProtocolTest, MiscLockscreenCmdHasExpectedDefault) {
        const auto defaultCmd = *CConfigValue<std::string>("misc:lockscreen_cmd");
        EXPECT_EQ(defaultCmd, "qs -c LerpLock");
    }

    TEST_F(CSessionLockProtocolTest, ManagedLockAcceptsAuthorizedAndRejectsUnauthorized) {
        STestClient authorized, unauthorizedBefore, unauthorizedWhileLocked;
        ASSERT_NO_FATAL_FAILURE(authorized.create(m_display.get()));
        ASSERT_NO_FATAL_FAILURE(unauthorizedBefore.create(m_display.get()));
        ASSERT_NO_FATAL_FAILURE(unauthorizedWhileLocked.create(m_display.get()));

        PROTO::sessionLock->bindManager(authorized.client, nullptr, 1, 2);
        PROTO::sessionLock->bindManager(unauthorizedBefore.client, nullptr, 1, 2);
        PROTO::sessionLock->bindManager(unauthorizedWhileLocked.client, nullptr, 1, 2);

        CSessionLockManagerTestAccessor::beginManagedAuth(*g_pSessionLockManager, authorized.client);
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());
        EXPECT_FALSE(g_pSessionLockManager->isSessionLocked());

        // Unauthorized client attempting to lock before authorized client connects must be denied without locking.
        ASSERT_NO_FATAL_FAILURE(sendWire(unauthorizedBefore.sock.get(), 2, 1, {3}));
        dispatch();
        const auto beforeEvents = readWire(unauthorizedBefore.sock.get());
        EXPECT_TRUE(hasEvent(beforeEvents, 3, 1));  // finished
        EXPECT_FALSE(hasEvent(beforeEvents, 3, 0)); // must not receive locked
        EXPECT_FALSE(g_pSessionLockManager->isSessionLocked());
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());

        // Authorized client acquires the session lock.
        ASSERT_NO_FATAL_FAILURE(sendWire(authorized.sock.get(), 2, 1, {3}));
        dispatch();
        const auto authEvents = readWire(authorized.sock.get());
        EXPECT_TRUE(hasEvent(authEvents, 3, 0));  // locked
        EXPECT_FALSE(hasEvent(authEvents, 3, 1)); // not finished
        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_TRUE(g_pSessionLockManager->clientLocked());
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());

        // Unauthorized client attempting to lock while active must be denied.
        ASSERT_NO_FATAL_FAILURE(sendWire(unauthorizedWhileLocked.sock.get(), 2, 1, {3}));
        dispatch();
        const auto whileEvents = readWire(unauthorizedWhileLocked.sock.get());
        EXPECT_TRUE(hasEvent(whileEvents, 3, 1));  // finished
        EXPECT_FALSE(hasEvent(whileEvents, 3, 0)); // must not receive locked
    }

    TEST_F(CSessionLockProtocolTest, ManagedLockCleanUnlockResetsState) {
        STestClient authorized, standalone;
        ASSERT_NO_FATAL_FAILURE(authorized.create(m_display.get()));
        ASSERT_NO_FATAL_FAILURE(standalone.create(m_display.get()));

        PROTO::sessionLock->bindManager(authorized.client, nullptr, 1, 2);
        PROTO::sessionLock->bindManager(standalone.client, nullptr, 1, 2);

        CSessionLockManagerTestAccessor::beginManagedAuth(*g_pSessionLockManager, authorized.client);
        ASSERT_NO_FATAL_FAILURE(sendWire(authorized.sock.get(), 2, 1, {3}));
        dispatch();
        ASSERT_TRUE(g_pSessionLockManager->isSessionLocked());
        ASSERT_TRUE(g_pSessionLockManager->isManagedLockActive());

        // Seed a crash timestamp and verify legitimate unlock_and_destroy resets everything.
        const auto baseNow = Time::steadyNow();
        ASSERT_TRUE(CSessionLockManagerTestAccessor::scheduleRespawnAt(*g_pSessionLockManager, baseNow));
        ASSERT_EQ(CSessionLockManagerTestAccessor::crashCount(*g_pSessionLockManager), 1U);

        ASSERT_NO_FATAL_FAILURE(sendWire(authorized.sock.get(), 3, 2)); // unlock_and_destroy
        dispatch();

        EXPECT_FALSE(g_pSessionLockManager->isSessionLocked());
        EXPECT_FALSE(g_pSessionLockManager->clientLocked());
        EXPECT_FALSE(g_pSessionLockManager->isManagedLockActive());
        EXPECT_EQ(CSessionLockManagerTestAccessor::authorizedClient(*g_pSessionLockManager), nullptr);
        EXPECT_EQ(CSessionLockManagerTestAccessor::crashCount(*g_pSessionLockManager), 0U);
        EXPECT_FALSE(CSessionLockManagerTestAccessor::hasRespawnTimer(*g_pSessionLockManager));

        // After clean unlock, standard unmanaged ext_session_lock_v1 client works normally.
        ASSERT_NO_FATAL_FAILURE(sendWire(standalone.sock.get(), 2, 1, {3}));
        dispatch();
        EXPECT_TRUE(hasEvent(readWire(standalone.sock.get()), 3, 0)); // locked
        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_FALSE(g_pSessionLockManager->isManagedLockActive());
    }

    TEST_F(CSessionLockProtocolTest, ManagedLockCrashRecoveryBackoffAndCap) {
        *CConfigValue<Config::INTEGER>("misc:allow_session_lock_restore").ptr() = 0;

        STestClient auth1, auth2, rogue;
        ASSERT_NO_FATAL_FAILURE(auth1.create(m_display.get()));
        ASSERT_NO_FATAL_FAILURE(auth2.create(m_display.get()));
        ASSERT_NO_FATAL_FAILURE(rogue.create(m_display.get()));

        PROTO::sessionLock->bindManager(auth1.client, nullptr, 1, 2);
        PROTO::sessionLock->bindManager(auth2.client, nullptr, 1, 2);
        PROTO::sessionLock->bindManager(rogue.client, nullptr, 1, 2);

        CSessionLockManagerTestAccessor::beginManagedAuth(*g_pSessionLockManager, auth1.client);
        ASSERT_NO_FATAL_FAILURE(sendWire(auth1.sock.get(), 2, 1, {3}));
        dispatch();
        ASSERT_TRUE(g_pSessionLockManager->isSessionLocked());
        ASSERT_TRUE(g_pSessionLockManager->clientLocked());

        // Authorized client crashes without calling unlock_and_destroy.
        wl_client_destroy(auth1.client);
        auth1.client = nullptr;
        auth1.sock.reset();
        dispatch();

        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_FALSE(g_pSessionLockManager->clientLocked());
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());
        EXPECT_EQ(CSessionLockManagerTestAccessor::authorizedClient(*g_pSessionLockManager), nullptr);
        EXPECT_TRUE(CSessionLockManagerTestAccessor::hasRespawnTimer(*g_pSessionLockManager));
        EXPECT_EQ(CSessionLockManagerTestAccessor::crashCount(*g_pSessionLockManager), 1U);

        // Unauthorized client cannot hijack the lock during crash recovery.
        ASSERT_NO_FATAL_FAILURE(sendWire(rogue.sock.get(), 2, 1, {3}));
        dispatch();
        EXPECT_TRUE(hasEvent(readWire(rogue.sock.get()), 3, 1));  // finished
        EXPECT_FALSE(hasEvent(readWire(rogue.sock.get()), 3, 0)); // not locked

        // Respawned authorized client is allowed to re-lock even when misc:allow_session_lock_restore == 0.
        CSessionLockManagerTestAccessor::beginManagedAuth(*g_pSessionLockManager, auth2.client);
        ASSERT_NO_FATAL_FAILURE(sendWire(auth2.sock.get(), 2, 1, {3}));
        dispatch();
        EXPECT_TRUE(hasEvent(readWire(auth2.sock.get()), 3, 0)); // locked
        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_TRUE(g_pSessionLockManager->clientLocked());

        // Verify exponential backoff curve.
        EXPECT_EQ(CSessionLockManagerTestAccessor::backoffForAttempt(1), std::chrono::milliseconds(100));
        EXPECT_EQ(CSessionLockManagerTestAccessor::backoffForAttempt(2), std::chrono::milliseconds(200));
        EXPECT_EQ(CSessionLockManagerTestAccessor::backoffForAttempt(3), std::chrono::milliseconds(400));
        EXPECT_EQ(CSessionLockManagerTestAccessor::backoffForAttempt(4), std::chrono::milliseconds(800));
        EXPECT_EQ(CSessionLockManagerTestAccessor::backoffForAttempt(5), std::chrono::milliseconds(1600));

        // Verify cap of 5 rapid retries in 30s; 6th crash halts respawn while keeping session locked.
        const auto t0 = Time::steadyNow();
        // crashCount is currently 1 (from auth1 crash at ~t0). Add 4 more crashes to reach cap of 5.
        for (int i = 1; i <= 4; ++i) {
            EXPECT_TRUE(CSessionLockManagerTestAccessor::scheduleRespawnAt(*g_pSessionLockManager, t0 + std::chrono::seconds(i)));
        }
        EXPECT_EQ(CSessionLockManagerTestAccessor::crashCount(*g_pSessionLockManager), 5U);
        EXPECT_TRUE(CSessionLockManagerTestAccessor::hasRespawnTimer(*g_pSessionLockManager));

        // 6th crash within 30s must be rejected (exhausted) while keeping session safely locked!
        EXPECT_FALSE(CSessionLockManagerTestAccessor::scheduleRespawnAt(*g_pSessionLockManager, t0 + std::chrono::seconds(5)));
        EXPECT_FALSE(CSessionLockManagerTestAccessor::hasRespawnTimer(*g_pSessionLockManager));
        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());

        // Once the 30s window elapses, retries are allowed again.
        EXPECT_TRUE(CSessionLockManagerTestAccessor::scheduleRespawnAt(*g_pSessionLockManager, t0 + std::chrono::seconds(36)));
        EXPECT_EQ(CSessionLockManagerTestAccessor::crashCount(*g_pSessionLockManager), 1U);
        EXPECT_TRUE(CSessionLockManagerTestAccessor::hasRespawnTimer(*g_pSessionLockManager));
    }

    TEST_F(CSessionLockProtocolTest, LaunchLockscreenUsesPrivateSocketpairEnvAndIsIdempotent) {
        const auto tmpDir = std::filesystem::temp_directory_path() / std::format("hyprlerp-locktest-{}", std::chrono::steady_clock::now().time_since_epoch().count());
        std::filesystem::create_directories(tmpDir);
        const auto envFile = tmpDir / "env.txt";

        const auto cmd   = std::format("printf 'WS=%s\\nAUTH=%s\\nWD=%s\\n' \"$WAYLAND_SOCKET\" \"$LERP_LOCK_COMPOSITOR_AUTH\" \"${{WAYLAND_DISPLAY:-UNSET}}\" > \"{}\"", envFile.string());
        const auto reply = Config::mgr()->getConfigValue("misc:lockscreen_cmd");
        ASSERT_NE(reply.dataptr, nullptr);
        **rc<std::string* const*>(reply.dataptr) = cmd;

        // Set WAYLAND_DISPLAY in parent to confirm child unsets it.
        const char* prevWD = getenv("WAYLAND_DISPLAY");
        const std::string savedWD = prevWD ? prevWD : "";
        const bool hadWD = prevWD != nullptr;
        setenv("WAYLAND_DISPLAY", "wayland-should-be-unset", 1);

        ASSERT_TRUE(g_pSessionLockManager->launchLockscreen());
        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());

        wl_client* const firstClient = CSessionLockManagerTestAccessor::authorizedClient(*g_pSessionLockManager);
        const pid_t      firstPid    = CSessionLockManagerTestAccessor::managedPid(*g_pSessionLockManager);
        ASSERT_NE(firstClient, nullptr);
        ASSERT_GT(firstPid, 0);

        // Second call while managed lock is launching/active must be an idempotent no-op.
        EXPECT_TRUE(g_pSessionLockManager->launchLockscreen());
        EXPECT_EQ(CSessionLockManagerTestAccessor::authorizedClient(*g_pSessionLockManager), firstClient);
        EXPECT_EQ(CSessionLockManagerTestAccessor::managedPid(*g_pSessionLockManager), firstPid);

        int status = 0;
        ASSERT_EQ(waitpid(firstPid, &status, 0), firstPid);
        EXPECT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);

        if (hadWD)
            setenv("WAYLAND_DISPLAY", savedWD.c_str(), 1);
        else
            unsetenv("WAYLAND_DISPLAY");

        std::ifstream in(envFile);
        ASSERT_TRUE(in.good());
        std::string lineWS, lineAUTH, lineWD;
        std::getline(in, lineWS);
        std::getline(in, lineAUTH);
        std::getline(in, lineWD);

        ASSERT_TRUE(lineWS.starts_with("WS="));
        EXPECT_GT(std::stoi(lineWS.substr(3)), 2);
        EXPECT_EQ(lineAUTH, "AUTH=1");
        EXPECT_EQ(lineWD, "WD=UNSET");

        // Dispatch Wayland loop: premature exit before lock() MUST keep session locked and schedule respawn.
        dispatch();
        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());
        EXPECT_EQ(CSessionLockManagerTestAccessor::authorizedClient(*g_pSessionLockManager), nullptr);
        EXPECT_TRUE(CSessionLockManagerTestAccessor::hasRespawnTimer(*g_pSessionLockManager));
        EXPECT_EQ(CSessionLockManagerTestAccessor::crashCount(*g_pSessionLockManager), 1U);

        g_pSessionLockManager->forceUnlock();
        EXPECT_FALSE(g_pSessionLockManager->isSessionLocked());
        EXPECT_FALSE(g_pSessionLockManager->isManagedLockActive());

        std::error_code ec;
        std::filesystem::remove_all(tmpDir, ec);
    }

    TEST_F(CSessionLockProtocolTest, ForceUnlockTerminatesManagedChildAndClient) {
        const auto reply = Config::mgr()->getConfigValue("misc:lockscreen_cmd");
        ASSERT_NE(reply.dataptr, nullptr);
        **rc<std::string* const*>(reply.dataptr) = "sleep 30";

        ASSERT_TRUE(g_pSessionLockManager->launchLockscreen());
        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());

        const pid_t pid = CSessionLockManagerTestAccessor::managedPid(*g_pSessionLockManager);
        ASSERT_GT(pid, 0);
        ASSERT_NE(CSessionLockManagerTestAccessor::authorizedClient(*g_pSessionLockManager), nullptr);

        g_pSessionLockManager->forceUnlock();

        EXPECT_FALSE(g_pSessionLockManager->isSessionLocked());
        EXPECT_FALSE(g_pSessionLockManager->isManagedLockActive());
        EXPECT_EQ(CSessionLockManagerTestAccessor::authorizedClient(*g_pSessionLockManager), nullptr);
        EXPECT_EQ(CSessionLockManagerTestAccessor::managedPid(*g_pSessionLockManager), -1);

        // Confirm child was signalled and exits promptly without lingering.
        int   status = 0;
        pid_t res    = 0;
        for (int i = 0; i < 50; ++i) {
            res = waitpid(pid, &status, WNOHANG);
            if (res == pid || (res < 0 && errno == ECHILD))
                break;
            usleep(10000);
        }
        EXPECT_TRUE(res == pid || (res < 0 && errno == ECHILD));
    }

    TEST_F(CSessionLockProtocolTest, ClearCrashedLockscreenRefusesUnderManagedLockAndAllowsUnmanagedCrash) {
        lua_State* L = luaL_newstate();
        ASSERT_NE(L, nullptr);
        luaL_openlibs(L);
        auto* luaMgr = dynamic_cast<Config::Lua::CConfigManager*>(Config::mgr().get());
        ASSERT_NE(luaMgr, nullptr);

        lua_pushlightuserdata(L, luaMgr);
        lua_setfield(L, LUA_REGISTRYINDEX, "hl_lua_manager");

        lua_newtable(L);
        Config::Lua::Bindings::Internal::registerToplevelBindings(L, luaMgr);
        lua_setglobal(L, "hl");

        auto callClear = [&]() {
            const int rc = luaL_dostring(L, "hl.clear_crashed_lockscreen()");
            EXPECT_EQ(rc, LUA_OK) << (lua_tostring(L, -1) ? lua_tostring(L, -1) : "");
            lua_settop(L, 0);
        };

        // 1. Managed lock active and crashed (no clientLocked, respawn pending): MUST refuse to unlock.
        STestClient auth;
        ASSERT_NO_FATAL_FAILURE(auth.create(m_display.get()));
        PROTO::sessionLock->bindManager(auth.client, nullptr, 1, 2);
        CSessionLockManagerTestAccessor::beginManagedAuth(*g_pSessionLockManager, auth.client);
        g_pSessionLockManager->forceLock();
        wl_client_destroy(auth.client);
        auth.client = nullptr;
        auth.sock.reset();
        dispatch();

        ASSERT_TRUE(g_pSessionLockManager->isSessionLocked());
        ASSERT_FALSE(g_pSessionLockManager->clientLocked());
        ASSERT_TRUE(g_pSessionLockManager->isManagedLockActive());
        ASSERT_TRUE(g_pSessionLockManager->hasPendingManagedRespawn());

        callClear();
        EXPECT_TRUE(g_pSessionLockManager->isSessionLocked());
        EXPECT_TRUE(g_pSessionLockManager->isManagedLockActive());

        g_pSessionLockManager->forceUnlock();
        ASSERT_FALSE(g_pSessionLockManager->isSessionLocked());

        // 2. Unmanaged lock crashed (not managed, no respawn pending, !clientLocked): allowed to clear.
        STestClient unmanaged;
        ASSERT_NO_FATAL_FAILURE(unmanaged.create(m_display.get()));
        PROTO::sessionLock->bindManager(unmanaged.client, nullptr, 1, 2);
        ASSERT_NO_FATAL_FAILURE(sendWire(unmanaged.sock.get(), 2, 1, {3}));
        dispatch();
        ASSERT_TRUE(g_pSessionLockManager->isSessionLocked());
        ASSERT_TRUE(g_pSessionLockManager->clientLocked());

        wl_client_destroy(unmanaged.client);
        unmanaged.client = nullptr;
        unmanaged.sock.reset();
        dispatch();

        ASSERT_TRUE(g_pSessionLockManager->isSessionLocked());
        ASSERT_FALSE(g_pSessionLockManager->clientLocked());
        ASSERT_FALSE(g_pSessionLockManager->isManagedLockActive());

        callClear();
        EXPECT_FALSE(g_pSessionLockManager->isSessionLocked());

        lua_close(L);
    }

    struct SMockTrackpadGesture : ITrackpadGesture {
        int* begins  = nullptr;
        int* updates = nullptr;
        int* ends    = nullptr;
        int* cancels = nullptr;

        SMockTrackpadGesture(int* b, int* u, int* e, int* c) : begins(b), updates(u), ends(e), cancels(c) {}

        void begin(const STrackpadGestureBegin& e) override {
            ITrackpadGesture::begin(e);
            ++(*begins);
        }
        void update(const STrackpadGestureUpdate&) override {
            ++(*updates);
        }
        void end(const STrackpadGestureEnd&) override {
            ++(*ends);
        }
        void cancel() override {
            ++(*cancels);
        }
    };

    TEST_F(CSessionLockProtocolTest, TrackpadGesturesBlockedAndCancelledWhenLocked) {
        auto prevCursorShape = std::move(PROTO::cursorShape);
        auto prevIdleInhibit = std::move(PROTO::idleInhibit);
        auto prevVirtKB      = std::move(PROTO::virtualKeyboard);
        auto prevVirtPtr     = std::move(PROTO::virtualPointer);
        auto prevTIV1        = std::move(PROTO::textInputV1);
        auto prevTIV3        = std::move(PROTO::textInputV3);
        auto prevIME         = std::move(PROTO::ime);
        auto prevData        = std::move(PROTO::data);
        auto prevInputMgr    = std::move(g_pInputManager);
        auto prevGestures    = std::move(g_pTrackpadGestures);
        auto prevPG          = std::move(PROTO::pointerGestures);
        auto prevInhibit     = std::move(PROTO::shortcutsInhibit);

        PROTO::cursorShape      = makeUnique<CCursorShapeProtocol>(&wp_cursor_shape_manager_v1_interface, 1, "cursor-lock-test");
        PROTO::idleInhibit      = makeUnique<CIdleInhibitProtocol>(&zwp_idle_inhibit_manager_v1_interface, 1, "idle-lock-test");
        PROTO::virtualKeyboard  = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "vkb-lock-test");
        PROTO::virtualPointer   = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 1, "vptr-lock-test");
        PROTO::textInputV1      = makeUnique<CTextInputV1Protocol>(&zwp_text_input_manager_v1_interface, 1, "ti1-lock-test");
        PROTO::textInputV3      = makeUnique<CTextInputV3Protocol>(&zwp_text_input_manager_v3_interface, 1, "ti3-lock-test");
        PROTO::ime              = makeUnique<CInputMethodV2Protocol>(&zwp_input_method_manager_v2_interface, 1, "ime-lock-test");
        PROTO::data             = makeUnique<CWLDataDeviceProtocol>(&wl_data_device_manager_interface, 3, "data-lock-test");
        PROTO::shortcutsInhibit = makeUnique<CKeyboardShortcutsInhibitProtocol>(&zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1, "inhibit-lock-test");
        PROTO::pointerGestures  = makeUnique<CPointerGesturesProtocol>(&zwp_pointer_gestures_v1_interface, 3, "pg-lock-test");
        g_pInputManager         = makeUnique<CInputManager>();
        g_pTrackpadGestures     = makeUnique<CTrackpadGestures>();

        int swipeBegins = 0, swipeUpdates = 0, swipeEnds = 0, swipeCancels = 0;
        int pinchBegins = 0, pinchUpdates = 0, pinchEnds = 0, pinchCancels = 0;
        int holdBegins = 0, holdUpdates = 0, holdEnds = 0, holdCancels = 0;

        ASSERT_TRUE(g_pTrackpadGestures->addGesture(makeUnique<SMockTrackpadGesture>(&swipeBegins, &swipeUpdates, &swipeEnds, &swipeCancels), 3, TRACKPAD_GESTURE_DIR_HORIZONTAL,
                                                    Input::HL_MODIFIER_NONE, 1.F, false)
                        .has_value());
        ASSERT_TRUE(g_pTrackpadGestures->addGesture(makeUnique<SMockTrackpadGesture>(&pinchBegins, &pinchUpdates, &pinchEnds, &pinchCancels), 2, TRACKPAD_GESTURE_DIR_PINCH,
                                                    Input::HL_MODIFIER_NONE, 1.F, false)
                        .has_value());
        ASSERT_TRUE(g_pTrackpadGestures->addGesture(makeUnique<SMockTrackpadGesture>(&holdBegins, &holdUpdates, &holdEnds, &holdCancels), 3, TRACKPAD_GESTURE_DIR_HOLD,
                                                    Input::HL_MODIFIER_NONE, 1.F, false)
                        .has_value());

        // Start a swipe and hold while unlocked, then lock mid-gesture: cancel() must fire, end() must not.
        g_pInputManager->onSwipeBegin(IPointer::SSwipeBeginEvent{.timeMs = 1, .fingers = 3});
        g_pInputManager->onSwipeUpdate(IPointer::SSwipeUpdateEvent{.timeMs = 2, .fingers = 3, .delta = {20.0, 0.0}});
        ASSERT_EQ(swipeBegins, 1);
        ASSERT_EQ(swipeUpdates, 1);
        ASSERT_TRUE(g_pTrackpadGestures->isActive());

        g_pInputManager->onHoldBegin(IPointer::SHoldBeginEvent{.timeMs = 3, .fingers = 3});
        ASSERT_EQ(holdBegins, 1);
        ASSERT_TRUE(g_pTrackpadGestures->isHoldActive());

        g_pSessionLockManager->forceLock();
        EXPECT_FALSE(g_pTrackpadGestures->isActive());
        EXPECT_FALSE(g_pTrackpadGestures->isHoldActive());
        EXPECT_EQ(swipeCancels, 1);
        EXPECT_EQ(holdCancels, 1);
        EXPECT_EQ(swipeEnds, 0);
        EXPECT_EQ(holdEnds, 0);

        // All swipe/pinch/hold events while locked must be completely dropped.
        g_pInputManager->onSwipeBegin(IPointer::SSwipeBeginEvent{.timeMs = 10, .fingers = 3});
        g_pInputManager->onSwipeUpdate(IPointer::SSwipeUpdateEvent{.timeMs = 11, .fingers = 3, .delta = {40.0, 0.0}});
        g_pInputManager->onSwipeEnd(IPointer::SSwipeEndEvent{.timeMs = 12, .cancelled = false});

        g_pInputManager->onPinchBegin(IPointer::SPinchBeginEvent{.timeMs = 20, .fingers = 2});
        g_pInputManager->onPinchUpdate(IPointer::SPinchUpdateEvent{.timeMs = 21, .fingers = 2, .delta = {0.0, 0.0}, .scale = 1.5, .rotation = 0.0});
        g_pInputManager->onPinchEnd(IPointer::SPinchEndEvent{.timeMs = 22, .cancelled = false});

        g_pInputManager->onHoldBegin(IPointer::SHoldBeginEvent{.timeMs = 30, .fingers = 3});
        g_pInputManager->onHoldEnd(IPointer::SHoldEndEvent{.timeMs = 31, .cancelled = false});

        EXPECT_EQ(swipeBegins, 1);
        EXPECT_EQ(swipeUpdates, 1);
        EXPECT_EQ(swipeEnds, 0);
        EXPECT_EQ(pinchBegins, 0);
        EXPECT_EQ(pinchUpdates, 0);
        EXPECT_EQ(pinchEnds, 0);
        EXPECT_EQ(holdBegins, 1);
        EXPECT_EQ(holdEnds, 0);

        g_pSessionLockManager->forceUnlock();

        g_pTrackpadGestures     = std::move(prevGestures);
        g_pInputManager         = std::move(prevInputMgr);
        PROTO::pointerGestures  = std::move(prevPG);
        PROTO::shortcutsInhibit = std::move(prevInhibit);
        PROTO::data             = std::move(prevData);
        PROTO::ime              = std::move(prevIME);
        PROTO::textInputV3      = std::move(prevTIV3);
        PROTO::textInputV1      = std::move(prevTIV1);
        PROTO::virtualPointer   = std::move(prevVirtPtr);
        PROTO::virtualKeyboard  = std::move(prevVirtKB);
        PROTO::idleInhibit      = std::move(prevIdleInhibit);
        PROTO::cursorShape      = std::move(prevCursorShape);
    }

    TEST_F(CSessionLockProtocolTest, HyprctlLockedDispatchAndSocket2Events) {
        auto prevSock2 = std::move(IPC::Socket2::sock());

        const auto tmpDir = std::filesystem::temp_directory_path() / std::format("hyprlerp-lockipc-{}", std::chrono::steady_clock::now().time_since_epoch().count());
        std::filesystem::create_directories(tmpDir);
        g_pCompositor->m_instancePath = tmpDir.string();

        IPC::Socket2::sock() = makeUnique<IPC::Socket2::CSocket2>();
        IPC::Socket1::CSocket1 sock1;

        // Connect a Unix client to Socket2 to verify sessionlock>>1 / sessionlock>>0 events.
        CFileDescriptor s2Client{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
        ASSERT_TRUE(s2Client.isValid());
        sockaddr_un addr = {.sun_family = AF_UNIX};
        const auto  s2Path = std::format("{}/.socket2.sock", tmpDir.string());
        std::strncpy(addr.sun_path, s2Path.c_str(), sizeof(addr.sun_path) - 1);
        ASSERT_EQ(connect(s2Client.get(), rc<sockaddr*>(&addr), SUN_LEN(&addr)), 0);
        dispatch();

        auto drainSocket2 = [&]() {
            std::string           out;
            std::array<char, 512> buf{};
            for (;;) {
                const ssize_t n = recv(s2Client.get(), buf.data(), buf.size(), MSG_DONTWAIT);
                if (n <= 0)
                    break;
                out.append(buf.data(), sc<size_t>(n));
            }
            return out;
        };

        EXPECT_EQ(sock1.invoke("locked"), "false");
        const auto unlockedJson = sock1.invoke("j/locked");
        EXPECT_NE(unlockedJson.find("\"locked\": false"), std::string::npos);
        EXPECT_NE(unlockedJson.find("\"clientLocked\": false"), std::string::npos);
        EXPECT_NE(unlockedJson.find("\"rendered\": false"), std::string::npos);
        EXPECT_NE(unlockedJson.find("\"managed\": false"), std::string::npos);
        EXPECT_NE(unlockedJson.find("\"surfaces\": 0"), std::string::npos);

        STestClient locker;
        ASSERT_NO_FATAL_FAILURE(locker.create(m_display.get()));
        PROTO::sessionLock->bindManager(locker.client, nullptr, 1, 2);

        ASSERT_NO_FATAL_FAILURE(sendWire(locker.sock.get(), 2, 1, {3}));
        dispatch();

        EXPECT_EQ(sock1.invoke("locked"), "true");
        const auto lockedJson = sock1.invoke("j/locked");
        EXPECT_NE(lockedJson.find("\"locked\": true"), std::string::npos);
        EXPECT_NE(lockedJson.find("\"clientLocked\": true"), std::string::npos);
        EXPECT_NE(lockedJson.find("\"rendered\": true"), std::string::npos);
        EXPECT_NE(lockedJson.find("\"managed\": false"), std::string::npos);
        EXPECT_NE(lockedJson.find("\"surfaces\": 0"), std::string::npos);
        EXPECT_NE(drainSocket2().find("sessionlock>>1\n"), std::string::npos);

        // `dispatch locksession` while already locked is an idempotent "ok".
        EXPECT_EQ(sock1.invoke("dispatch locksession"), "ok");
        EXPECT_TRUE(Config::Actions::lockSession().has_value());

        // Unlock emits sessionlock>>0 and updates `hyprctl locked`.
        ASSERT_NO_FATAL_FAILURE(sendWire(locker.sock.get(), 3, 2)); // unlock_and_destroy
        dispatch();

        EXPECT_EQ(sock1.invoke("locked"), "false");
        const auto relockedJson = sock1.invoke("j/locked");
        EXPECT_NE(relockedJson.find("\"locked\": false"), std::string::npos);
        EXPECT_NE(relockedJson.find("\"rendered\": false"), std::string::npos);
        EXPECT_NE(drainSocket2().find("sessionlock>>0\n"), std::string::npos);

        s2Client.reset();
        IPC::Socket2::sock().reset();
        IPC::Socket2::sock() = std::move(prevSock2);

        std::error_code ec;
        std::filesystem::remove_all(tmpDir, ec);
    }

    TEST_F(CSessionLockProtocolTest, LockClearsTitleBarDecorPointerAndBlocksMissionControlGrab) {
        auto prevMC = std::move(g_pMissionControl);
        auto prevSD = std::move(g_pShowDesktop);
        g_pMissionControl = makeUnique<CMissionControl>();
        g_pShowDesktop    = makeUnique<CShowDesktopController>();

        // Calling finish(true) without a prepared session must NOT activate MissionControl or grab input.
        g_pMissionControl->finish(true);
        EXPECT_FALSE(g_pMissionControl->isActive());
        EXPECT_FALSE(g_pMissionControl->handlesInput());

        // Populate TitleBarDecor pointer state before lock.
        auto& decorState = TitleBarDecor::state();
        decorState.held.push_back(272);
        decorState.armed       = 1;
        decorState.overButtons = true;

        g_pSessionLockManager->forceLock();

        // Session lock resets TitleBarDecor pointer state immediately.
        EXPECT_TRUE(decorState.held.empty());
        EXPECT_EQ(decorState.armed, -1);
        EXPECT_FALSE(decorState.overButtons);

        // Pointer button & move events while locked must be ignored by TitleBarDecor.
        Event::SCallbackInfo cbInfo{};
        TitleBarDecor::Pointer::button(IPointer::SButtonEvent{.button = 272, .state = WL_POINTER_BUTTON_STATE_PRESSED}, cbInfo);
        TitleBarDecor::Pointer::move({100.0, 2.0}, cbInfo);
        EXPECT_TRUE(decorState.held.empty());
        EXPECT_EQ(decorState.armed, -1);

        // MissionControl & ShowDesktop operations while locked must be rejected cleanly.
        EXPECT_FALSE(g_pMissionControl->begin(CMissionControl::eMode::MISSION));
        g_pMissionControl->setProgress(0.8F);
        g_pMissionControl->finish(true);
        g_pMissionControl->open(CMissionControl::eMode::MISSION);
        g_pMissionControl->toggle(CMissionControl::eMode::MISSION);
        EXPECT_FALSE(g_pMissionControl->isActive());
        EXPECT_FALSE(g_pMissionControl->handlesInput());

        EXPECT_FALSE(g_pShowDesktop->begin());
        g_pShowDesktop->setProgress(0.5F);
        g_pShowDesktop->finish(true);
        g_pShowDesktop->toggle();
        EXPECT_FALSE(g_pShowDesktop->isActive());

        g_pSessionLockManager->forceUnlock();

        // After unlock, MissionControl must remain inactive (no invisible input grab).
        EXPECT_FALSE(g_pMissionControl->isActive());
        EXPECT_FALSE(g_pMissionControl->handlesInput());

        g_pMissionControl = std::move(prevMC);
        g_pShowDesktop    = std::move(prevSD);
    }
}
