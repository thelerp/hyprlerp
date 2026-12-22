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
}
