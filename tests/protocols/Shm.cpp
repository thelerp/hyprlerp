#include <Compositor.hpp>
#include <protocols/core/Shm.hpp>

#include <wayland.hpp>

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace Hyprutils::OS;

namespace {
    struct SWireMsg {
        uint32_t              objectID = 0;
        uint32_t              opcode   = 0;
        std::vector<uint32_t> payload;
    };

    void sendWire(int sockFd, uint32_t objectID, uint32_t opcode, const std::vector<uint32_t>& payload = {}, int fd = -1) {
        std::vector<uint32_t> msg;
        msg.reserve(2 + payload.size());
        const uint32_t sizeBytes = sc<uint32_t>((2 + payload.size()) * sizeof(uint32_t));
        msg.push_back(objectID);
        msg.push_back((sizeBytes << 16) | opcode);
        msg.insert(msg.end(), payload.begin(), payload.end());

        iovec                                                           iov     = {.iov_base = msg.data(), .iov_len = msg.size() * sizeof(uint32_t)};
        msghdr                                                          mhdr    = {.msg_iov = &iov, .msg_iovlen = 1};
        alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(int))> control = {};
        if (fd >= 0) {
            mhdr.msg_control    = control.data();
            mhdr.msg_controllen = control.size();
            auto* cmsg          = CMSG_FIRSTHDR(&mhdr);
            cmsg->cmsg_level    = SOL_SOCKET;
            cmsg->cmsg_type     = SCM_RIGHTS;
            cmsg->cmsg_len      = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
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

    class CShmProtocolTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_prevCompositor = std::move(Core::compositor());
            m_prevShm        = std::move(PROTO::shm);

            Core::compositor()                = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay   = m_display.get();
            Core::compositor()->m_wlEventLoop = wl_display_get_event_loop(m_display.get());
            PROTO::shm                        = makeUnique<CWLSHMProtocol>(&wl_shm_interface, 2, "shm-test");
        }

        void TearDown() override {
            if (m_display)
                wl_display_destroy_clients(m_display.get());

            PROTO::shm.reset();
            Core::compositor().reset();
            m_display.reset();

            PROTO::shm         = std::move(m_prevShm);
            Core::compositor() = std::move(m_prevCompositor);
        }

        void dispatch() {
            ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
            wl_display_flush_clients(m_display.get());
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        UP<Core::CCompositor>                                      m_prevCompositor;
        UP<CWLSHMProtocol>                                         m_prevShm;
    };

    TEST_F(CShmProtocolTest, DetectsSealShrinkFastPath) {
        CFileDescriptor unsealed{memfd_create("shm-unsealed", MFD_CLOEXEC)};
        ASSERT_TRUE(unsealed.isValid());
        ASSERT_EQ(ftruncate(unsealed.get(), 4096), 0);
        auto unsealedPool = makeShared<CSHMPool>(std::move(unsealed), 4096);
        EXPECT_NE(unsealedPool->m_data, MAP_FAILED);
        EXPECT_FALSE(unsealedPool->m_sealedShrink);

#ifdef F_SEAL_SHRINK
        CFileDescriptor sealed{memfd_create("shm-sealed", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
        ASSERT_TRUE(sealed.isValid());
        ASSERT_EQ(ftruncate(sealed.get(), 4096), 0);
        ASSERT_EQ(fcntl(sealed.get(), F_ADD_SEALS, F_SEAL_SHRINK), 0);
        auto sealedPool = makeShared<CSHMPool>(std::move(sealed), 4096);
        EXPECT_NE(sealedPool->m_data, MAP_FAILED);
        EXPECT_TRUE(sealedPool->m_sealedShrink);
#endif
    }

    TEST_F(CShmProtocolTest, ResizeFailurePreservesPreviousMapping) {
        CFileDescriptor fd{memfd_create("shm-resize", MFD_CLOEXEC)};
        ASSERT_TRUE(fd.isValid());
        ASSERT_EQ(ftruncate(fd.get(), 4096), 0);

        auto pool = makeShared<CSHMPool>(std::move(fd), 4096);
        ASSERT_NE(pool->m_data, MAP_FAILED);

        constexpr uint32_t MAGIC = 0xDEADBEEFU;
        std::memcpy(pool->m_data, &MAGIC, sizeof(MAGIC));

        void* const oldPtr = pool->m_data;
        EXPECT_FALSE(pool->resize(std::numeric_limits<size_t>::max()));
        EXPECT_EQ(pool->m_data, oldPtr);
        EXPECT_EQ(pool->m_size, 4096U);

        uint32_t readBack = 0;
        std::memcpy(&readBack, pool->m_data, sizeof(readBack));
        EXPECT_EQ(readBack, MAGIC);
    }

    TEST_F(CShmProtocolTest, TruncatedPoolSurvivesSigbusAndPostsInvalidFdError) {
        std::array<int, 2> fds = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data()), 0);
        CFileDescriptor server{fds[0]};
        CFileDescriptor clientSock{fds[1]};
        wl_client*      client = wl_client_create(m_display.get(), server.get());
        ASSERT_NE(client, nullptr);
        server.take();

        PROTO::shm->bindManager(client, nullptr, 1, 2);

        CFileDescriptor memfd{memfd_create("shm-sigbus", MFD_CLOEXEC)};
        ASSERT_TRUE(memfd.isValid());
        ASSERT_EQ(ftruncate(memfd.get(), 4096), 0);

        // wl_shm.create_pool(id=3, fd, size=4096)
        ASSERT_NO_FATAL_FAILURE(sendWire(clientSock.get(), 2, 0, {3, 4096}, memfd.get()));
        // wl_shm_pool.create_buffer(id=4, offset=0, width=16, height=16, stride=64, format=ARGB8888)
        ASSERT_NO_FATAL_FAILURE(sendWire(clientSock.get(), 3, 0, {4, 0, 16, 16, 64, WL_SHM_FORMAT_ARGB8888}));
        dispatch();

        wl_resource* bufRes = wl_client_get_object(client, 4);
        ASSERT_NE(bufRes, nullptr);
        auto hlBufRes = CWLBufferResource::fromResource(bufRes);
        ASSERT_NE(hlBufRes, nullptr);
        auto hlBuf = hlBufRes->m_buffer.lock();
        ASSERT_NE(hlBuf, nullptr);

        // Client maliciously truncates the backing memfd to 0 after creating the buffer.
        ASSERT_EQ(ftruncate(memfd.get(), 0), 0);

        auto [ptr, fmt, len] = hlBuf->beginDataPtr(0);
        ASSERT_NE(ptr, nullptr);
        EXPECT_EQ(len, 16U * 64U);

        // Reading from the truncated mapping triggers SIGBUS, which must be caught and remapped to zeroed anonymous memory.
        volatile uint8_t sample = ptr[0];
        EXPECT_EQ(sample, 0U);

        hlBuf->endDataPtr();
        dispatch();

        EXPECT_TRUE(hasDisplayError(readWire(clientSock.get()), 4, WL_SHM_ERROR_INVALID_FD));
    }
}
