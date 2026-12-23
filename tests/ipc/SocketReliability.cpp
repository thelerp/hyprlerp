#include <Compositor.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s1/S1.hpp>
#include <ipc/s2/S2.hpp>

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

using namespace Hyprutils::OS;

namespace {
    CFileDescriptor connectUnix(const std::string& path) {
        CFileDescriptor fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
        if (!fd.isValid())
            return {};
        sockaddr_un addr = {.sun_family = AF_UNIX};
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (connect(fd.get(), rc<sockaddr*>(&addr), SUN_LEN(&addr)) != 0)
            return {};
        return fd;
    }

    class CSocketReliabilityTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_prevCompositor = std::move(Core::compositor());
            m_prevEventLoop  = std::move(EventLoop::mgr());
            m_prevSock2      = std::move(IPC::Socket2::sock());

            m_tmpDir = std::filesystem::temp_directory_path() / std::format("hyprlerp-ipcrel-{}", std::chrono::steady_clock::now().time_since_epoch().count());
            std::filesystem::create_directories(m_tmpDir);

            Core::compositor()                 = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay    = m_display.get();
            Core::compositor()->m_wlEventLoop  = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_instancePath = m_tmpDir.string();
            EventLoop::mgr()                   = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
        }

        void TearDown() override {
            IPC::Socket2::sock().reset();
            EventLoop::mgr().reset();
            Core::compositor().reset();
            m_display.reset();

            IPC::Socket2::sock() = std::move(m_prevSock2);
            EventLoop::mgr()     = std::move(m_prevEventLoop);
            Core::compositor()   = std::move(m_prevCompositor);

            std::error_code ec;
            std::filesystem::remove_all(m_tmpDir, ec);
        }

        void dispatch() {
            ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        UP<Core::CCompositor>                                      m_prevCompositor;
        UP<EventLoop::CEventLoopManager>                           m_prevEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_prevSock2;
        std::filesystem::path                                      m_tmpDir;
    };

    TEST_F(CSocketReliabilityTest, Socket2AcceptsBurstCapsPeersAndUnlinksOnDestroy) {
        const auto s2Path = std::format("{}/.socket2.sock", m_tmpDir.string());
        {
            IPC::Socket2::CSocket2 sock2;
            ASSERT_TRUE(std::filesystem::exists(s2Path));

            std::vector<CFileDescriptor> peers;
            peers.reserve(132);
            for (int i = 0; i < 132; ++i) {
                auto fd = connectUnix(s2Path);
                ASSERT_TRUE(fd.isValid()) << "connect failed at peer " << i;
                peers.emplace_back(std::move(fd));
                if ((i + 1) % 8 == 0)
                    dispatch();
            }
            dispatch();

            sock2.postEvent({.event = "ping", .data = "ok"});
            dispatch();

            int receivedCount = 0;
            int closedCount   = 0;
            for (auto& fd : peers) {
                std::array<char, 64> buf{};
                const ssize_t        n = recv(fd.get(), buf.data(), buf.size(), MSG_DONTWAIT);
                if (n > 0 && std::string_view(buf.data(), sc<size_t>(n)).contains("ping>>ok\n"))
                    ++receivedCount;
                else if (n == 0)
                    ++closedCount;
            }

            EXPECT_EQ(receivedCount, 128);
            EXPECT_EQ(closedCount, 4);
        }

        EXPECT_FALSE(std::filesystem::exists(s2Path));
    }

    TEST_F(CSocketReliabilityTest, Socket1BatchCapAndTrailingEscape) {
        IPC::Socket1::CSocket1 sock1;

        // 257 commands must be rejected with batch limit error.
        std::string hugeBatch = "[[BATCH]]";
        for (int i = 0; i < 257; ++i) {
            if (i != 0)
                hugeBatch += ';';
            hugeBatch += "version";
        }
        EXPECT_EQ(sock1.invoke(hugeBatch), "too many commands in batch");

        // Trailing backslash in [[BATCH]] must not read past request.size().
        const auto trailingEscapeReply = sock1.invoke("[[BATCH]]unknown\\");
        EXPECT_EQ(trailingEscapeReply, "unknown request");

        // Exactly 2 commands in a batch still work.
        const auto validBatchReply = sock1.invoke("[[BATCH]]unknown1;unknown2");
        EXPECT_EQ(validBatchReply, "unknown request\n\n\nunknown request");
    }

    TEST_F(CSocketReliabilityTest, Socket1CapsConcurrentPeersAndRemainsResponsive) {
        const auto             s1Path = std::format("{}/.socket.sock", m_tmpDir.string());
        IPC::Socket1::CSocket1 sock1;
        ASSERT_TRUE(std::filesystem::exists(s1Path));

        std::vector<CFileDescriptor> peers;
        peers.reserve(132);
        for (int i = 0; i < 132; ++i) {
            auto fd = connectUnix(s1Path);
            ASSERT_TRUE(fd.isValid()) << "connect failed at peer " << i;
            peers.emplace_back(std::move(fd));
            if ((i + 1) % 8 == 0)
                dispatch();
        }
        dispatch();

        int rejected = 0;
        for (size_t i = 128; i < peers.size(); ++i) {
            pollfd pfd = {.fd = peers[i].get(), .events = POLLIN};
            if (poll(&pfd, 1, 50) > 0) {
                char          c = 0;
                const ssize_t n = recv(peers[i].get(), &c, 1, MSG_DONTWAIT);
                if (n == 0)
                    ++rejected;
            }
        }
        EXPECT_EQ(rejected, 4);

        // Drop all idle peers and verify Socket1 still serves a normal request cleanly.
        peers.clear();
        for (int i = 0; i < 4; ++i)
            dispatch();

        auto client = connectUnix(s1Path);
        ASSERT_TRUE(client.isValid());
        const std::string req = "unknowncmd";
        ASSERT_EQ(send(client.get(), req.data(), req.size(), MSG_NOSIGNAL), sc<ssize_t>(req.size()));
        for (int i = 0; i < 4; ++i)
            dispatch();

        pollfd pfd = {.fd = client.get(), .events = POLLIN};
        ASSERT_GT(poll(&pfd, 1, 100), 0);
        std::array<char, 64> reply{};
        const ssize_t        n = recv(client.get(), reply.data(), reply.size(), MSG_DONTWAIT);
        ASSERT_GT(n, 0);
        EXPECT_EQ(std::string_view(reply.data(), sc<size_t>(n)), "unknown request");
    }

    TEST_F(CSocketReliabilityTest, Socket2ByteBoundedBackpressureAllowsBurstAndEvictsOverflow) {
        const auto             s2Path = std::format("{}/.socket2.sock", m_tmpDir.string());
        IPC::Socket2::CSocket2 sock2;
        ASSERT_TRUE(std::filesystem::exists(s2Path));

        auto healthy = connectUnix(s2Path);
        auto slow    = connectUnix(s2Path);
        ASSERT_TRUE(healthy.isValid());
        ASSERT_TRUE(slow.isValid());
        dispatch();

        // Fill kernel send buffer and queue >64 tiny events in userspace deque (< 256 KiB total).
        const std::string padPayload(1000, 'a');
        for (int i = 0; i < 250; ++i)
            sock2.postEvent({.event = "pad", .data = padPayload});

        for (int i = 0; i < 100; ++i)
            sock2.postEvent({.event = "tick", .data = std::to_string(i)});

        std::string healthyReceived;
        for (int iter = 0; iter < 64; ++iter) {
            std::array<char, 16384> buf{};
            for (;;) {
                const ssize_t n = recv(healthy.get(), buf.data(), buf.size(), MSG_DONTWAIT);
                if (n <= 0)
                    break;
                healthyReceived.append(buf.data(), sc<size_t>(n));
            }
            dispatch();
        }

        EXPECT_NE(healthyReceived.find("tick>>0\n"), std::string::npos);
        EXPECT_NE(healthyReceived.find("tick>>99\n"), std::string::npos);

        // Push slow peer past the 256 KiB userspace backlog limit while draining healthy peer.
        const std::string floodPayload(1000, 'x');
        for (int i = 0; i < 700; ++i) {
            sock2.postEvent({.event = "flood", .data = floodPayload});
            if ((i + 1) % 32 == 0) {
                std::array<char, 16384> discard{};
                while (recv(healthy.get(), discard.data(), discard.size(), MSG_DONTWAIT) > 0) {}
                dispatch();
            }
        }
        dispatch();

        // Drain whatever reached the kernel buffer on slow peer; it must hit EOF (evicted).
        bool                    slowHitEof = false;
        std::array<char, 16384> slowBuf{};
        for (int iter = 0; iter < 128; ++iter) {
            const ssize_t n = recv(slow.get(), slowBuf.data(), slowBuf.size(), MSG_DONTWAIT);
            if (n == 0) {
                slowHitEof = true;
                break;
            }
            if (n < 0)
                break;
        }
        EXPECT_TRUE(slowHitEof);

        // Healthy peer stays connected and receives subsequent events.
        while (recv(healthy.get(), slowBuf.data(), slowBuf.size(), MSG_DONTWAIT) > 0) {}
        sock2.postEvent({.event = "alive", .data = "yes"});
        dispatch();
        std::array<char, 64> aliveBuf{};
        const ssize_t        aliveN = recv(healthy.get(), aliveBuf.data(), aliveBuf.size(), MSG_DONTWAIT);
        ASSERT_GT(aliveN, 0);
        EXPECT_NE(std::string_view(aliveBuf.data(), sc<size_t>(aliveN)).find("alive>>yes\n"), std::string_view::npos);
    }

    TEST_F(CSocketReliabilityTest, Socket2DeduplicatesAndCoalescesStateEventsPreservingLifecycle) {
        const auto             s2Path = std::format("{}/.socket2.sock", m_tmpDir.string());
        IPC::Socket2::CSocket2 sock2;
        ASSERT_TRUE(std::filesystem::exists(s2Path));

        auto peer = connectUnix(s2Path);
        ASSERT_TRUE(peer.isValid());
        dispatch();

        auto drainAll = [&](int fd) {
            std::string             out;
            std::array<char, 4096>  buf{};
            for (;;) {
                const ssize_t n = recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
                if (n <= 0)
                    break;
                out.append(buf.data(), sc<size_t>(n));
            }
            return out;
        };

        // Back-to-back duplicate dockbusy and activewindow payloads collapse to a single emission.
        sock2.postEvent({.event = "dockbusy", .data = "DP-1,1"});
        sock2.postEvent({.event = "dockbusy", .data = "DP-1,1"});
        sock2.postEvent({.event = "activewindow", .data = "app,first"});
        sock2.postEvent({.event = "activewindow", .data = "app,second"});
        dispatch();

        const auto firstBatch = drainAll(peer.get());
        EXPECT_EQ(firstBatch, "dockbusy>>DP-1,1\nactivewindow>>app,second\n");

        // Repeating the same state in a later dispatch is suppressed.
        sock2.postEvent({.event = "dockbusy", .data = "DP-1,1"});
        sock2.postEvent({.event = "activewindow", .data = "app,second"});
        dispatch();
        EXPECT_TRUE(drainAll(peer.get()).empty());

        // Distinct monitors keep separate dockbusy keys within the same burst.
        sock2.postEvent({.event = "dockbusy", .data = "DP-1,0"});
        sock2.postEvent({.event = "dockbusy", .data = "HDMI-A-1,1"});
        dispatch();
        const auto multiMon = drainAll(peer.get());
        EXPECT_NE(multiMon.find("dockbusy>>DP-1,0\n"), std::string::npos);
        EXPECT_NE(multiMon.find("dockbusy>>HDMI-A-1,1\n"), std::string::npos);

        // Lifecycle events flush pending coalesced state first and are delivered immediately without dedup.
        sock2.postEvent({.event = "activewindow", .data = "app,before-open"});
        sock2.postEvent({.event = "openwindow", .data = "1,1,app,title"});
        sock2.postEvent({.event = "workspace", .data = "2"});
        sock2.postEvent({.event = "workspace", .data = "2"});

        const auto ordered = drainAll(peer.get());
        EXPECT_EQ(ordered, "activewindow>>app,before-open\nopenwindow>>1,1,app,title\nworkspace>>2\nworkspace>>2\n");
    }

    TEST_F(CSocketReliabilityTest, Socket2OptInFilterDeliversMatchingEventsOnly) {
        const auto             s2Path = std::format("{}/.socket2.sock", m_tmpDir.string());
        IPC::Socket2::CSocket2 sock2;
        ASSERT_TRUE(std::filesystem::exists(s2Path));

        auto filtered   = connectUnix(s2Path);
        auto unfiltered = connectUnix(s2Path);
        ASSERT_TRUE(filtered.isValid());
        ASSERT_TRUE(unfiltered.isValid());
        dispatch();

        const std::string filterCmd = "filter:dockbusy,workspace\n";
        ASSERT_EQ(send(filtered.get(), filterCmd.data(), filterCmd.size(), MSG_NOSIGNAL), sc<ssize_t>(filterCmd.size()));
        dispatch();

        sock2.postEvent({.event = "activewindow", .data = "app,hidden"});
        sock2.postEvent({.event = "dockbusy", .data = "DP-1,1"});
        sock2.postEvent({.event = "workspace", .data = "3"});
        sock2.postEvent({.event = "openwindow", .data = "99,3,app,win"});
        dispatch();

        auto drainAll = [&](int fd) {
            std::string            out;
            std::array<char, 4096> buf{};
            for (;;) {
                const ssize_t n = recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
                if (n <= 0)
                    break;
                out.append(buf.data(), sc<size_t>(n));
            }
            return out;
        };

        const auto filteredOut   = drainAll(filtered.get());
        const auto unfilteredOut = drainAll(unfiltered.get());

        EXPECT_NE(filteredOut.find("dockbusy>>DP-1,1\n"), std::string::npos);
        EXPECT_NE(filteredOut.find("workspace>>3\n"), std::string::npos);
        EXPECT_EQ(filteredOut.find("activewindow>>"), std::string::npos);
        EXPECT_EQ(filteredOut.find("openwindow>>"), std::string::npos);

        EXPECT_NE(unfilteredOut.find("activewindow>>app,hidden\n"), std::string::npos);
        EXPECT_NE(unfilteredOut.find("dockbusy>>DP-1,1\n"), std::string::npos);
        EXPECT_NE(unfilteredOut.find("workspace>>3\n"), std::string::npos);
        EXPECT_NE(unfilteredOut.find("openwindow>>99,3,app,win\n"), std::string::npos);

        // filter:* resets the peer back to the full unfiltered stream.
        const std::string resetCmd = "filter:*\n";
        ASSERT_EQ(send(filtered.get(), resetCmd.data(), resetCmd.size(), MSG_NOSIGNAL), sc<ssize_t>(resetCmd.size()));
        dispatch();

        sock2.postEvent({.event = "openwindow", .data = "100,3,app,win2"});
        dispatch();
        EXPECT_NE(drainAll(filtered.get()).find("openwindow>>100,3,app,win2\n"), std::string::npos);
    }
}
