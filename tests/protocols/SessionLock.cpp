#include <Compositor.hpp>
#include <config/ConfigManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/actions/ConfigActions.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/state/FocusState.hpp>
#include <event/EventBus.hpp>
#include <ipc/s1/S1.hpp>
#include <ipc/s2/S2.hpp>
#include <managers/SeatManager.hpp>
#include <managers/SessionLockManager.hpp>
#include <managers/eventLoop/EventLoopManager.hpp>
#include <protocols/LockNotify.hpp>
#include <protocols/SessionLock.hpp>
#include <protocols/core/Seat.hpp>
#include <state/MonitorState.hpp>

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

        // Dispatch Wayland loop so child socket EOF tears down unauthorized-before-lock state cleanly.
        dispatch();
        EXPECT_FALSE(g_pSessionLockManager->isManagedLockActive());
        EXPECT_EQ(CSessionLockManagerTestAccessor::authorizedClient(*g_pSessionLockManager), nullptr);

        std::error_code ec;
        std::filesystem::remove_all(tmpDir, ec);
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
        EXPECT_NE(sock1.invoke("j/locked").find("\"locked\": false"), std::string::npos);

        STestClient locker;
        ASSERT_NO_FATAL_FAILURE(locker.create(m_display.get()));
        PROTO::sessionLock->bindManager(locker.client, nullptr, 1, 2);

        ASSERT_NO_FATAL_FAILURE(sendWire(locker.sock.get(), 2, 1, {3}));
        dispatch();

        EXPECT_EQ(sock1.invoke("locked"), "true");
        EXPECT_NE(sock1.invoke("j/locked").find("\"locked\": true"), std::string::npos);
        EXPECT_NE(drainSocket2().find("sessionlock>>1\n"), std::string::npos);

        // `dispatch locksession` while already locked is an idempotent "ok".
        EXPECT_EQ(sock1.invoke("dispatch locksession"), "ok");
        EXPECT_TRUE(Config::Actions::lockSession().has_value());

        // Unlock emits sessionlock>>0 and updates `hyprctl locked`.
        ASSERT_NO_FATAL_FAILURE(sendWire(locker.sock.get(), 3, 2)); // unlock_and_destroy
        dispatch();

        EXPECT_EQ(sock1.invoke("locked"), "false");
        EXPECT_NE(sock1.invoke("j/locked").find("\"locked\": false"), std::string::npos);
        EXPECT_NE(drainSocket2().find("sessionlock>>0\n"), std::string::npos);

        s2Client.reset();
        IPC::Socket2::sock().reset();
        IPC::Socket2::sock() = std::move(prevSock2);

        std::error_code ec;
        std::filesystem::remove_all(tmpDir, ec);
    }
}
