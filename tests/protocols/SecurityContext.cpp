#include <Compositor.hpp>
#include <protocols/SecurityContext.hpp>

#include <security-context-v1.hpp>
#include <wayland.hpp>

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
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
    struct SWireMsg {
        uint32_t              objectID = 0;
        uint32_t              opcode   = 0;
        std::vector<uint32_t> payload;
    };

    void sendWireWithFds(int sockFd, uint32_t objectID, uint32_t opcode, const std::vector<uint32_t>& payload = {}, const std::vector<int>& fds = {}) {
        std::vector<uint32_t> msg;
        msg.reserve(2 + payload.size());
        const uint32_t sizeBytes = sc<uint32_t>((2 + payload.size()) * sizeof(uint32_t));
        msg.push_back(objectID);
        msg.push_back((sizeBytes << 16) | opcode);
        msg.insert(msg.end(), payload.begin(), payload.end());

        iovec                  iov  = {.iov_base = msg.data(), .iov_len = msg.size() * sizeof(uint32_t)};
        msghdr                 mhdr = {.msg_iov = &iov, .msg_iovlen = 1};

        std::vector<std::byte> control;
        if (!fds.empty()) {
            control.resize(CMSG_SPACE(fds.size() * sizeof(int)));
            mhdr.msg_control    = control.data();
            mhdr.msg_controllen = control.size();
            auto* cmsg          = CMSG_FIRSTHDR(&mhdr);
            cmsg->cmsg_level    = SOL_SOCKET;
            cmsg->cmsg_type     = SCM_RIGHTS;
            cmsg->cmsg_len      = CMSG_LEN(fds.size() * sizeof(int));
            std::memcpy(CMSG_DATA(cmsg), fds.data(), fds.size() * sizeof(int));
        }

        ASSERT_EQ(sendmsg(sockFd, &mhdr, MSG_NOSIGNAL), sc<ssize_t>(iov.iov_len));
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

    bool hasDisplayError(const std::vector<SWireMsg>& msgs, uint32_t objectID, uint32_t code) {
        for (const auto& m : msgs) {
            if (m.objectID == 1 && m.opcode == 0 && m.payload.size() >= 2 && m.payload[0] == objectID && m.payload[1] == code)
                return true;
        }
        return false;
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

    CFileDescriptor createListeningUnixSocket(const std::filesystem::path& path) {
        CFileDescriptor fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
        if (!fd.isValid())
            return {};
        sockaddr_un addr = {.sun_family = AF_UNIX};
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (bind(fd.get(), rc<sockaddr*>(&addr), SUN_LEN(&addr)) != 0)
            return {};
        if (listen(fd.get(), 4) != 0)
            return {};
        return fd;
    }

    class CSecurityContextProtocolTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_prevCompositor = std::move(Core::compositor());
            m_prevSecCtx     = std::move(PROTO::securityContext);

            Core::compositor()                = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay   = m_display.get();
            Core::compositor()->m_wlEventLoop = wl_display_get_event_loop(m_display.get());
            PROTO::securityContext            = makeUnique<CSecurityContextProtocol>(&wp_security_context_manager_v1_interface, 1, "sec-ctx-test");

            m_tmpDir = std::filesystem::temp_directory_path() / std::format("hyprlerp-secctx-{}", std::chrono::steady_clock::now().time_since_epoch().count());
            std::filesystem::create_directories(m_tmpDir);
        }

        void TearDown() override {
            if (m_display)
                wl_display_destroy_clients(m_display.get());

            PROTO::securityContext.reset();
            Core::compositor().reset();
            m_display.reset();

            PROTO::securityContext = std::move(m_prevSecCtx);
            Core::compositor()     = std::move(m_prevCompositor);

            std::error_code ec;
            std::filesystem::remove_all(m_tmpDir, ec);
        }

        void dispatch() {
            ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
            wl_display_flush_clients(m_display.get());
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        UP<Core::CCompositor>                                      m_prevCompositor;
        UP<CSecurityContextProtocol>                               m_prevSecCtx;
        std::filesystem::path                                      m_tmpDir;
    };

    TEST_F(CSecurityContextProtocolTest, SandboxedClientDisconnectDoesNotDoubleCloseFd) {
        STestClient host;
        ASSERT_NO_FATAL_FAILURE(host.create(m_display.get()));
        PROTO::securityContext->bindManager(host.client, nullptr, 1, 2);

        const auto      sockPath = m_tmpDir / "sandbox.sock";
        CFileDescriptor listenFd = createListeningUnixSocket(sockPath);
        ASSERT_TRUE(listenFd.isValid());

        std::array<int, 2> closePipe = {-1, -1};
        ASSERT_EQ(pipe2(closePipe.data(), O_CLOEXEC), 0);
        CFileDescriptor closeRead{closePipe[0]};
        CFileDescriptor closeWrite{closePipe[1]};

        // create_listener(id=3, listen_fd, close_fd) and commit()
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(host.sock.get(), 2, 1, {3}, {listenFd.get(), closeRead.get()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(host.sock.get(), 3, 4));
        dispatch();

        // Connect a sandboxed client to the listening socket.
        CFileDescriptor peer{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
        ASSERT_TRUE(peer.isValid());
        sockaddr_un addr = {.sun_family = AF_UNIX};
        std::strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
        ASSERT_EQ(connect(peer.get(), rc<sockaddr*>(&addr), SUN_LEN(&addr)), 0);
        dispatch();

        // Open a probe pipe so if a double-close occurred during client teardown, it would clobber an active FD.
        std::array<int, 2> probePipe = {-1, -1};
        ASSERT_EQ(pipe2(probePipe.data(), O_CLOEXEC), 0);
        CFileDescriptor probeRead{probePipe[0]};
        CFileDescriptor probeWrite{probePipe[1]};

        // Disconnect sandboxed client; wl_client_destroy closes its socket once, not twice.
        peer.reset();
        dispatch();

        EXPECT_NE(fcntl(probeRead.get(), F_GETFD), -1);
        EXPECT_NE(fcntl(probeWrite.get(), F_GETFD), -1);

        // Hanging up close_fd destroys the security context cleanly.
        closeWrite.reset();
        closeRead.reset();
        dispatch();
        EXPECT_NE(fcntl(probeRead.get(), F_GETFD), -1);
    }

    TEST_F(CSecurityContextProtocolTest, RejectsNonSocketAndNonListeningListenFd) {
        // 1. Passing a pipe as listen_fd must return INVALID_LISTEN_FD.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::securityContext->bindManager(client.client, nullptr, 1, 2);

            std::array<int, 2> p1 = {-1, -1};
            std::array<int, 2> p2 = {-1, -1};
            ASSERT_EQ(pipe2(p1.data(), O_CLOEXEC), 0);
            ASSERT_EQ(pipe2(p2.data(), O_CLOEXEC), 0);
            CFileDescriptor p1r{p1[0]}, p1w{p1[1]}, p2r{p2[0]}, p2w{p2[1]};

            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(client.sock.get(), 2, 1, {3}, {p1r.get(), p2r.get()}));
            dispatch();

            EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 2, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_INVALID_LISTEN_FD));
        }

        // 2. Passing an unbound/non-listening AF_UNIX socket must return INVALID_LISTEN_FD.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::securityContext->bindManager(client.client, nullptr, 1, 2);

            CFileDescriptor    nonListenSock{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
            std::array<int, 2> closePipe = {-1, -1};
            ASSERT_EQ(pipe2(closePipe.data(), O_CLOEXEC), 0);
            CFileDescriptor closeR{closePipe[0]}, closeW{closePipe[1]};

            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(client.sock.get(), 2, 1, {3}, {nonListenSock.get(), closeR.get()}));
            dispatch();

            EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 2, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_INVALID_LISTEN_FD));
        }
    }

    TEST_F(CSecurityContextProtocolTest, DoubleCommitPostsAlreadyUsedError) {
        STestClient client;
        ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
        PROTO::securityContext->bindManager(client.client, nullptr, 1, 2);

        CFileDescriptor listenFd = createListeningUnixSocket(m_tmpDir / "double.sock");
        ASSERT_TRUE(listenFd.isValid());
        std::array<int, 2> closePipe = {-1, -1};
        ASSERT_EQ(pipe2(closePipe.data(), O_CLOEXEC), 0);
        CFileDescriptor closeR{closePipe[0]}, closeW{closePipe[1]};

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(client.sock.get(), 2, 1, {3}, {listenFd.get(), closeR.get()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(client.sock.get(), 3, 4)); // first commit
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(client.sock.get(), 3, 4)); // second commit -> ALREADY_USED
        dispatch();

        EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 3, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED));
    }

    TEST_F(CSecurityContextProtocolTest, UncommittedContextDestroyCleansUpWithoutLeakingFds) {
        STestClient client;
        ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
        PROTO::securityContext->bindManager(client.client, nullptr, 1, 2);

        CFileDescriptor listenFd = createListeningUnixSocket(m_tmpDir / "uncommitted.sock");
        ASSERT_TRUE(listenFd.isValid());
        std::array<int, 2> closePipe = {-1, -1};
        ASSERT_EQ(pipe2(closePipe.data(), O_CLOEXEC), 0);
        CFileDescriptor closeR{closePipe[0]}, closeW{closePipe[1]};

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(client.sock.get(), 2, 1, {3}, {listenFd.get(), closeR.get()}));
        dispatch();
        // Drop our local copy of the read end; only the compositor context holds it.
        closeR.reset();

        // Destroy uncommitted security_context: compositor must immediately free the context and close its copy of closeR.
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(client.sock.get(), 3, 0));
        dispatch();

        // Poll closeW: with all read ends closed by the compositor, Linux reports POLLERR without risking SIGPIPE.
        pollfd pfd = {.fd = closeW.get(), .events = POLLOUT};
        ASSERT_EQ(poll(&pfd, 1, 50), 1);
        EXPECT_NE(pfd.revents & POLLERR, 0);
    }

    TEST_F(CSecurityContextProtocolTest, RejectsNestedSandboxedClient) {
        STestClient host;
        ASSERT_NO_FATAL_FAILURE(host.create(m_display.get()));
        PROTO::securityContext->bindManager(host.client, nullptr, 1, 2);

        const auto      sockPath = m_tmpDir / "outer.sock";
        CFileDescriptor listenFd = createListeningUnixSocket(sockPath);
        ASSERT_TRUE(listenFd.isValid());
        std::array<int, 2> closePipe = {-1, -1};
        ASSERT_EQ(pipe2(closePipe.data(), O_CLOEXEC), 0);
        CFileDescriptor closeR{closePipe[0]}, closeW{closePipe[1]};

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(host.sock.get(), 2, 1, {3}, {listenFd.get(), closeR.get()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(host.sock.get(), 3, 4));
        dispatch();

        CFileDescriptor sandboxSock{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
        ASSERT_TRUE(sandboxSock.isValid());
        sockaddr_un addr = {.sun_family = AF_UNIX};
        std::strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
        ASSERT_EQ(connect(sandboxSock.get(), rc<sockaddr*>(&addr), SUN_LEN(&addr)), 0);
        dispatch();

        // Find the newly created sandboxed wl_client on the display and bind security_context_manager to it.
        wl_list*   clientList      = wl_display_get_client_list(m_display.get());
        wl_client* sandboxedClient = nullptr;
        wl_client* iter            = nullptr;
        wl_client_for_each(iter, clientList) {
            if (PROTO::securityContext->isClientSandboxed(iter)) {
                sandboxedClient = iter;
                break;
            }
        }
        ASSERT_NE(sandboxedClient, nullptr);

        PROTO::securityContext->bindManager(sandboxedClient, nullptr, 1, 2);

        CFileDescriptor    innerListen = createListeningUnixSocket(m_tmpDir / "inner.sock");
        std::array<int, 2> innerClose  = {-1, -1};
        ASSERT_EQ(pipe2(innerClose.data(), O_CLOEXEC), 0);
        CFileDescriptor innerCloseR{innerClose[0]}, innerCloseW{innerClose[1]};

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxSock.get(), 2, 1, {3}, {innerListen.get(), innerCloseR.get()}));
        dispatch();

        EXPECT_TRUE(hasDisplayError(readWire(sandboxSock.get()), 2, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_NESTED));
    }
}
