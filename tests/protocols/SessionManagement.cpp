#include <Compositor.hpp>
#include <event/EventBus.hpp>
#include <managers/eventLoop/EventLoopManager.hpp>
#include <protocols/SessionManagement.hpp>

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <xdg-session-management-v1.hpp>

using namespace Hyprutils::OS;
namespace fs = std::filesystem;

namespace {
    struct SWireMsg {
        uint32_t              objectID = 0;
        uint32_t              opcode   = 0;
        std::vector<uint32_t> payload;
    };

    void appendString(std::vector<uint32_t>& payload, const std::string* s) {
        if (!s) {
            payload.push_back(0);
            return;
        }
        const uint32_t len   = sc<uint32_t>(s->size() + 1);
        const size_t   words = (len + 3) / 4;
        payload.push_back(len);
        const size_t base = payload.size();
        payload.resize(base + words, 0);
        std::memcpy(payload.data() + base, s->c_str(), len);
    }

    std::string decodeString(const std::vector<uint32_t>& payload, size_t wordOffset = 0) {
        if (wordOffset >= payload.size())
            return {};
        const uint32_t len = payload[wordOffset];
        if (len <= 1)
            return {};
        const size_t availBytes = (payload.size() - wordOffset - 1) * 4;
        if (len > availBytes)
            return {};
        const char* ptr = rc<const char*>(payload.data() + wordOffset + 1);
        return std::string{ptr, len - 1};
    }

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

    const SWireMsg* findEvent(const std::vector<SWireMsg>& msgs, uint32_t objectID, uint32_t opcode) {
        for (const auto& m : msgs) {
            if (m.objectID == objectID && m.opcode == opcode)
                return &m;
        }
        return nullptr;
    }

    bool hasProtocolError(const std::vector<SWireMsg>& msgs, uint32_t targetObjectID, uint32_t code) {
        for (const auto& m : msgs) {
            // wl_display.error is object 1, opcode 0: payload = [object_id, code, string...]
            if (m.objectID == 1 && m.opcode == 0 && m.payload.size() >= 2 && m.payload[0] == targetObjectID && m.payload[1] == code)
                return true;
        }
        return false;
    }

    class CXDGSessionManagementTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_storageDir = fs::temp_directory_path() / ("hyprlerp-session-test-" + std::to_string(::getpid()));
            std::error_code ec;
            fs::remove_all(m_storageDir, ec);

            m_prevEventBus   = std::move(Event::bus());
            m_prevCompositor = std::move(g_pCompositor);
            m_prevEventLoop  = std::move(g_pEventLoopManager);
            m_prevSession    = std::move(PROTO::sessionManagement);

            Event::bus()                 = makeUnique<Event::CEventBus>();
            g_pCompositor                = makeUnique<CCompositor>(true);
            g_pCompositor->m_wlDisplay   = m_display.get();
            g_pCompositor->m_wlEventLoop = wl_display_get_event_loop(m_display.get());
            g_pEventLoopManager          = makeUnique<CEventLoopManager>(m_display.get(), g_pCompositor->m_wlEventLoop);
            PROTO::sessionManagement     = makeUnique<CXDGSessionManagementProtocol>(&xdg_session_manager_v1_interface, 1, "session-mgmt-test");
            PROTO::sessionManagement->setStorageDirForTesting(m_storageDir);
        }

        void TearDown() override {
            if (m_display)
                wl_display_destroy_clients(m_display.get());

            PROTO::sessionManagement.reset();
            g_pEventLoopManager.reset();
            g_pCompositor.reset();
            Event::bus().reset();
            m_display.reset();

            PROTO::sessionManagement = std::move(m_prevSession);
            g_pEventLoopManager      = std::move(m_prevEventLoop);
            g_pCompositor            = std::move(m_prevCompositor);
            Event::bus()             = std::move(m_prevEventBus);

            std::error_code ec;
            fs::remove_all(m_storageDir, ec);
        }

        void dispatch() {
            ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
            wl_display_flush_clients(m_display.get());
        }

        void sendGetSession(STestClient& c, uint32_t mgrId, uint32_t sessionId, uint32_t reason, const std::string* token) {
            std::vector<uint32_t> payload{sessionId, reason};
            appendString(payload, token);
            sendWire(c.sock.get(), mgrId, 1, payload);
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        fs::path                                                   m_storageDir;
        UP<Event::CEventBus>                                       m_prevEventBus;
        UP<CCompositor>                                            m_prevCompositor;
        UP<CEventLoopManager>                                      m_prevEventLoop;
        UP<CXDGSessionManagementProtocol>                          m_prevSession;
    };

    std::string hexEncode(std::string_view input) {
        static constexpr char HEX[] = "0123456789abcdef";
        std::string           out;
        out.reserve(input.size() * 2);
        for (unsigned char c : input) {
            out.push_back(HEX[c >> 4]);
            out.push_back(HEX[c & 0x0F]);
        }
        return out;
    }

    TEST_F(CXDGSessionManagementTest, EmptySessionIsNotPersisted) {
        STestClient c1;
        c1.create(m_display.get());
        PROTO::sessionManagement->bindManager(c1.client, nullptr, 1, 2);

        sendGetSession(c1, 2, 3, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
        dispatch();

        const auto  MSGS1   = readWire(c1.sock.get());
        const auto* created = findEvent(MSGS1, 3, 0);
        ASSERT_NE(created, nullptr);
        const std::string sessionId = decodeString(created->payload);
        ASSERT_EQ(sessionId.size(), 32u);

        sendWire(c1.sock.get(), 3, 0);
        dispatch();
        PROTO::sessionManagement->flush();

        EXPECT_FALSE(fs::exists(m_storageDir / (hexEncode(sessionId) + ".session")));

        wl_display_destroy_clients(m_display.get());
        PROTO::sessionManagement.reset();
        PROTO::sessionManagement = makeUnique<CXDGSessionManagementProtocol>(&xdg_session_manager_v1_interface, 1, "session-mgmt-test-2");
        PROTO::sessionManagement->setStorageDirForTesting(m_storageDir);

        STestClient c2;
        c2.create(m_display.get());
        PROTO::sessionManagement->bindManager(c2.client, nullptr, 1, 2);

        sendGetSession(c2, 2, 3, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, &sessionId);
        dispatch();

        const auto MSGS2 = readWire(c2.sock.get());
        EXPECT_NE(findEvent(MSGS2, 3, 0), nullptr); // created
        EXPECT_EQ(findEvent(MSGS2, 3, 1), nullptr); // restored
    }

    TEST_F(CXDGSessionManagementTest, PopulatedSessionPersistsAndRestoresAcrossProtocolRestart) {
        const std::string sessionId = "0123456789abcdef0123456789abcdef";
        const fs::path    filePath  = m_storageDir / (hexEncode(sessionId) + ".session");
        fs::create_directories(m_storageDir);
        {
            std::ofstream out(filePath);
            out << "v1\n";
            out << "t " << hexEncode("win1") << " " << hexEncode("DP-1") << " " << hexEncode("1") << " 1 100 200 800 600 1 1 0 0 0\n";
            out << "t " << hexEncode("win2") << " " << hexEncode("DP-1") << " " << hexEncode("1") << " 1 90000 200 800 600 1 1 0 0 0\n";
        }

        STestClient c1;
        c1.create(m_display.get());
        PROTO::sessionManagement->bindManager(c1.client, nullptr, 1, 2);

        sendGetSession(c1, 2, 3, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, &sessionId);
        dispatch();
        const auto MSGS1 = readWire(c1.sock.get());
        ASSERT_NE(findEvent(MSGS1, 3, 1), nullptr);

        std::vector<uint32_t> removePayload;
        const std::string     win2 = "win2";
        appendString(removePayload, &win2);
        sendWire(c1.sock.get(), 3, 4, removePayload);
        dispatch();
        PROTO::sessionManagement->flush();

        struct stat sb{};
        ASSERT_EQ(::stat(filePath.c_str(), &sb), 0);
        EXPECT_EQ(sb.st_mode & 0777, 0600);

        wl_display_destroy_clients(m_display.get());
        PROTO::sessionManagement.reset();
        PROTO::sessionManagement = makeUnique<CXDGSessionManagementProtocol>(&xdg_session_manager_v1_interface, 1, "session-mgmt-test-2");
        PROTO::sessionManagement->setStorageDirForTesting(m_storageDir);

        STestClient c2;
        c2.create(m_display.get());
        PROTO::sessionManagement->bindManager(c2.client, nullptr, 1, 2);

        sendGetSession(c2, 2, 3, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, &sessionId);
        dispatch();
        const auto MSGS2 = readWire(c2.sock.get());
        EXPECT_NE(findEvent(MSGS2, 3, 1), nullptr);
        EXPECT_EQ(findEvent(MSGS2, 3, 0), nullptr);

        std::vector<uint32_t> removeWin1;
        const std::string     win1 = "win1";
        appendString(removeWin1, &win1);
        sendWire(c2.sock.get(), 3, 4, removeWin1);
        dispatch();
        PROTO::sessionManagement->flush();
        EXPECT_FALSE(fs::exists(filePath));
    }

    TEST_F(CXDGSessionManagementTest, RejectsSymlinkAndOversizedSessionFiles) {
        fs::create_directories(m_storageDir);

        const std::string symId      = "sym-session-id";
        const fs::path    targetFile = m_storageDir / "target.txt";
        const fs::path    symPath    = m_storageDir / (hexEncode(symId) + ".session");
        {
            std::ofstream out(targetFile);
            out << "v1\nt " << hexEncode("w") << " - - 0 0 0 0 0 0 0 0 0 0\n";
        }
        fs::create_symlink(targetFile, symPath);

        const std::string bigId   = "big-session-id";
        const fs::path    bigPath = m_storageDir / (hexEncode(bigId) + ".session");
        {
            std::ofstream out(bigPath);
            out << "v1\n";
            std::string pad(1024, ' ');
            for (int i = 0; i < 270; ++i)
                out << pad << '\n';
        }

        STestClient c;
        c.create(m_display.get());
        PROTO::sessionManagement->bindManager(c.client, nullptr, 1, 2);

        sendGetSession(c, 2, 3, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, &symId);
        sendGetSession(c, 2, 4, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, &bigId);
        dispatch();

        const auto MSGS = readWire(c.sock.get());
        EXPECT_NE(findEvent(MSGS, 3, 0), nullptr);
        EXPECT_EQ(findEvent(MSGS, 3, 1), nullptr);
        EXPECT_NE(findEvent(MSGS, 4, 0), nullptr);
        EXPECT_EQ(findEvent(MSGS, 4, 1), nullptr);
    }

    TEST_F(CXDGSessionManagementTest, EnforcesPerClientSessionCap) {
        STestClient c;
        c.create(m_display.get());
        PROTO::sessionManagement->bindManager(c.client, nullptr, 1, 2);

        for (uint32_t i = 0; i < 32; ++i)
            sendGetSession(c, 2, 3 + i, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
        dispatch();
        const auto MSGS_OK = readWire(c.sock.get());
        EXPECT_NE(findEvent(MSGS_OK, 34, 0), nullptr);

        sendGetSession(c, 2, 35, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
        dispatch();
        const auto MSGS_ERR = readWire(c.sock.get());
        EXPECT_TRUE(hasProtocolError(MSGS_ERR, 1, WL_DISPLAY_ERROR_NO_MEMORY));
    }

    TEST_F(CXDGSessionManagementTest, UnknownSessionIdCreatesFreshSession) {
        STestClient c;
        c.create(m_display.get());
        PROTO::sessionManagement->bindManager(c.client, nullptr, 1, 2);

        const std::string bogus = "does-not-exist-yet";
        sendGetSession(c, 2, 3, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, &bogus);
        dispatch();

        const auto  MSGS    = readWire(c.sock.get());
        const auto* created = findEvent(MSGS, 3, 0);
        ASSERT_NE(created, nullptr);
        const std::string newId = decodeString(created->payload);
        EXPECT_FALSE(newId.empty());
        EXPECT_NE(newId, bogus);
    }

    TEST_F(CXDGSessionManagementTest, RejectsInvalidReasonAndInvalidSessionId) {
        {
            STestClient c;
            c.create(m_display.get());
            PROTO::sessionManagement->bindManager(c.client, nullptr, 1, 2);
            sendGetSession(c, 2, 3, 99, nullptr);
            dispatch();
            const auto MSGS = readWire(c.sock.get());
            EXPECT_TRUE(hasProtocolError(MSGS, 2, XDG_SESSION_MANAGER_V1_ERROR_INVALID_REASON));
        }

        {
            STestClient c;
            c.create(m_display.get());
            PROTO::sessionManagement->bindManager(c.client, nullptr, 1, 2);
            const std::string empty;
            sendGetSession(c, 2, 3, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, &empty);
            dispatch();
            const auto MSGS = readWire(c.sock.get());
            EXPECT_TRUE(hasProtocolError(MSGS, 2, XDG_SESSION_MANAGER_V1_ERROR_INVALID_SESSION_ID));
        }

        {
            STestClient c;
            c.create(m_display.get());
            PROTO::sessionManagement->bindManager(c.client, nullptr, 1, 2);
            const std::string badUtf8 = "\xFF\xFE";
            sendGetSession(c, 2, 3, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, &badUtf8);
            dispatch();
            const auto MSGS = readWire(c.sock.get());
            EXPECT_TRUE(hasProtocolError(MSGS, 2, XDG_SESSION_MANAGER_V1_ERROR_INVALID_SESSION_ID));
        }
    }

    TEST_F(CXDGSessionManagementTest, SameClientInUseErrorsAndOtherClientReplaces) {
        STestClient c1;
        c1.create(m_display.get());
        PROTO::sessionManagement->bindManager(c1.client, nullptr, 1, 2);

        sendGetSession(c1, 2, 3, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
        dispatch();
        const auto  MSGS1   = readWire(c1.sock.get());
        const auto* created = findEvent(MSGS1, 3, 0);
        ASSERT_NE(created, nullptr);
        const std::string sessionId = decodeString(created->payload);

        // second client taking over the same session replaces c1
        STestClient c2;
        c2.create(m_display.get());
        PROTO::sessionManagement->bindManager(c2.client, nullptr, 1, 2);
        sendGetSession(c2, 2, 3, XDG_SESSION_MANAGER_V1_REASON_RECOVER, &sessionId);
        dispatch();

        const auto MSGS1_AFTER = readWire(c1.sock.get());
        const auto MSGS2       = readWire(c2.sock.get());
        EXPECT_NE(findEvent(MSGS1_AFTER, 3, 2), nullptr); // replaced
        EXPECT_NE(findEvent(MSGS2, 3, 1), nullptr);       // restored

        // same client requesting a session it already holds gets in_use
        sendGetSession(c2, 2, 4, XDG_SESSION_MANAGER_V1_REASON_RECOVER, &sessionId);
        dispatch();
        const auto MSGS2_ERR = readWire(c2.sock.get());
        EXPECT_TRUE(hasProtocolError(MSGS2_ERR, 2, XDG_SESSION_MANAGER_V1_ERROR_IN_USE));
    }

    TEST_F(CXDGSessionManagementTest, RemoveDeletesPersistedSession) {
        STestClient c;
        c.create(m_display.get());
        PROTO::sessionManagement->bindManager(c.client, nullptr, 1, 2);

        sendGetSession(c, 2, 3, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
        dispatch();
        const auto  MSGS1   = readWire(c.sock.get());
        const auto* created = findEvent(MSGS1, 3, 0);
        ASSERT_NE(created, nullptr);
        const std::string sessionId = decodeString(created->payload);
        PROTO::sessionManagement->flush();

        // remove the session (opcode 1)
        sendWire(c.sock.get(), 3, 1);
        dispatch();

        // requesting the removed id now creates a new session
        sendGetSession(c, 2, 4, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, &sessionId);
        dispatch();
        const auto  MSGS2    = readWire(c.sock.get());
        const auto* created2 = findEvent(MSGS2, 4, 0);
        ASSERT_NE(created2, nullptr);
        EXPECT_NE(decodeString(created2->payload), sessionId);
    }
}
