#include <Compositor.hpp>
#include <config/ConfigManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <event/EventBus.hpp>
#include <protocols/VirtualKeyboard.hpp>
#include <protocols/VirtualPointer.hpp>
#include <protocols/core/Seat.hpp>
#include <seat/SeatManager.hpp>

#include <virtual-keyboard-unstable-v1.hpp>
#include <wlr-virtual-pointer-unstable-v1.hpp>
#include <wayland.hpp>

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>
#include <xkbcommon/xkbcommon.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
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

    CFileDescriptor makeMemfdWithContents(const std::string& data) {
        CFileDescriptor fd{memfd_create("vkb-test", MFD_CLOEXEC)};
        if (!fd.isValid())
            return {};
        if (!data.empty()) {
            const ssize_t w = write(fd.get(), data.data(), data.size());
            if (w != sc<ssize_t>(data.size()))
                return {};
            lseek(fd.get(), 0, SEEK_SET);
        }
        return fd;
    }

    class CVirtualInputProtocolTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_prevEventBus   = std::move(Event::bus());
            m_prevWatcher    = std::move(Config::watcher());
            m_prevConfig     = std::move(Config::mgr());
            m_prevCompositor = std::move(Core::compositor());
            m_prevSeat       = std::move(PROTO::seat);
            m_prevSeatMgr    = std::move(Seat::mgr());
            m_prevVirtKB     = std::move(PROTO::virtualKeyboard);
            m_prevVirtPtr    = std::move(PROTO::virtualPointer);

            Event::bus()                      = makeUnique<Event::CEventBus>();
            Core::compositor()                = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay   = m_display.get();
            Core::compositor()->m_wlEventLoop = wl_display_get_event_loop(m_display.get());
            Config::watcher()                 = makeUnique<Config::CConfigWatcher>();
            Config::mgr()                     = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            PROTO::seat            = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "seat-vinput-test");
            Seat::mgr()            = makeUnique<Seat::CSeatManager>();
            PROTO::virtualKeyboard = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "vkb-test");
            PROTO::virtualPointer  = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 2, "vptr-test");
        }

        void TearDown() override {
            if (m_display)
                wl_display_destroy_clients(m_display.get());

            PROTO::virtualPointer.reset();
            PROTO::virtualKeyboard.reset();
            Seat::mgr().reset();
            PROTO::seat.reset();
            Core::compositor().reset();
            Config::mgr().reset();
            Config::watcher().reset();
            Event::bus().reset();
            m_display.reset();

            PROTO::virtualPointer  = std::move(m_prevVirtPtr);
            PROTO::virtualKeyboard = std::move(m_prevVirtKB);
            Seat::mgr()            = std::move(m_prevSeatMgr);
            PROTO::seat            = std::move(m_prevSeat);
            Core::compositor()     = std::move(m_prevCompositor);
            Config::mgr()          = std::move(m_prevConfig);
            Config::watcher()      = std::move(m_prevWatcher);
            Event::bus()           = std::move(m_prevEventBus);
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
        UP<Core::CCompositor>                                      m_prevCompositor;
        UP<CWLSeatProtocol>                                        m_prevSeat;
        UP<Seat::CSeatManager>                                     m_prevSeatMgr;
        UP<CVirtualKeyboardProtocol>                               m_prevVirtKB;
        UP<CVirtualPointerProtocol>                                m_prevVirtPtr;
    };

    TEST_F(CVirtualInputProtocolTest, VirtualKeyboardRejectsTruncatedOversizedAndInvalidFormatKeymaps) {
        // 1. Truncated 0-byte fd with non-zero length must not SIGBUS/crash and must post error.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::seat->bindManager(client.client, nullptr, 1, 2);
            PROTO::virtualKeyboard->bindManager(client.client, nullptr, 1, 3);
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {2, 4}));
            dispatch();

            CFileDescriptor emptyFd = makeMemfdWithContents("");
            ASSERT_TRUE(emptyFd.isValid());
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 0, {WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, 4096}, emptyFd.get()));
            dispatch();

            EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 4, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP));
        }

        // 2. Oversized length (> 1 MiB) must be rejected without allocating/mapping.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::seat->bindManager(client.client, nullptr, 1, 2);
            PROTO::virtualKeyboard->bindManager(client.client, nullptr, 1, 3);
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {2, 4}));
            dispatch();

            CFileDescriptor fd = makeMemfdWithContents("x");
            ASSERT_TRUE(fd.isValid());
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 0, {WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, 2U * 1024U * 1024U}, fd.get()));
            dispatch();

            EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 4, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP));
        }

        // 3. Invalid keymap format must be rejected.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::seat->bindManager(client.client, nullptr, 1, 2);
            PROTO::virtualKeyboard->bindManager(client.client, nullptr, 1, 3);
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {2, 4}));
            dispatch();

            CFileDescriptor fd = makeMemfdWithContents("x");
            ASSERT_TRUE(fd.isValid());
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 0, {99, 1}, fd.get()));
            dispatch();

            EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 4, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP));
        }

        // 4. Non-regular FD (pipe read-end) must be rejected immediately without blocking.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::seat->bindManager(client.client, nullptr, 1, 2);
            PROTO::virtualKeyboard->bindManager(client.client, nullptr, 1, 3);
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {2, 4}));
            dispatch();

            std::array<int, 2> pipeFds = {-1, -1};
            ASSERT_EQ(pipe2(pipeFds.data(), O_CLOEXEC), 0);
            CFileDescriptor pipeRead{pipeFds[0]};
            CFileDescriptor pipeWrite{pipeFds[1]};
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 0, {WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, 64}, pipeRead.get()));
            dispatch();

            EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 4, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP));
        }
    }

    TEST_F(CVirtualInputProtocolTest, VirtualKeyboardCompilesNonNulKeymapAndValidatesKeyState) {
        auto* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        ASSERT_NE(ctx, nullptr);
        auto* km = xkb_keymap_new_from_names(ctx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
        ASSERT_NE(km, nullptr);
        char* kmStr = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
        ASSERT_NE(kmStr, nullptr);
        std::string keymapText{kmStr}; // intentionally excludes trailing NUL byte
        free(kmStr);
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);

        int                             keymapEvents = 0;
        int                             keyEvents    = 0;
        CHyprSignalListener             newKbListener;
        CHyprSignalListener             keymapListener;
        CHyprSignalListener             keyListener;
        SP<CVirtualKeyboardV1Resource>  createdKb;

        newKbListener = PROTO::virtualKeyboard->m_events.newKeyboard.listen([&](SP<CVirtualKeyboardV1Resource> kb) {
            createdKb      = kb;
            keymapListener = kb->m_events.keymap.listen([&](const IKeyboard::SKeymapEvent&) { ++keymapEvents; });
            keyListener    = kb->m_events.key.listen([&](const IKeyboard::SKeyEvent&) { ++keyEvents; });
        });

        STestClient client;
        ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
        PROTO::seat->bindManager(client.client, nullptr, 1, 2);
        PROTO::virtualKeyboard->bindManager(client.client, nullptr, 1, 3);
        ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {2, 4}));
        dispatch();
        ASSERT_NE(createdKb, nullptr);

        CFileDescriptor kmFd = makeMemfdWithContents(keymapText);
        ASSERT_TRUE(kmFd.isValid());
        // Seek to EOF to ensure compositor uses pread(offset=0) rather than the client's file offset.
        ASSERT_EQ(lseek(kmFd.get(), 0, SEEK_END), sc<off_t>(keymapText.size()));
        ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 0, {WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, sc<uint32_t>(keymapText.size())}, kmFd.get()));
        dispatch();
        EXPECT_EQ(keymapEvents, 1);

        // Valid key press (state=1) succeeds.
        ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 1, {10, 30, WL_KEYBOARD_KEY_STATE_PRESSED}));
        dispatch();
        EXPECT_EQ(keyEvents, 1);

        // Invalid key state (> 1) posts error and does not emit key event.
        ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 1, {11, 30, 7}));
        dispatch();
        EXPECT_EQ(keyEvents, 1);
        EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 4, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP));
    }

    TEST_F(CVirtualInputProtocolTest, VirtualPointerValidatesAxisSourceAndClampsDiscreteOverflow) {
        std::vector<IPointer::SAxisEvent> axisEvents;
        CHyprSignalListener               newPtrListener;
        CHyprSignalListener               axisListener;

        newPtrListener = PROTO::virtualPointer->m_events.newPointer.listen([&](SP<CVirtualPointerV1Resource> ptr) {
            axisListener = ptr->m_events.axis.listen([&](const IPointer::SAxisEvent& ev) { axisEvents.push_back(ev); });
        });

        // 1. Extreme discrete values clamp safely without signed overflow UB.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::seat->bindManager(client.client, nullptr, 1, 2);
            PROTO::virtualPointer->bindManager(client.client, nullptr, 2, 3);
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {2, 4}));
            dispatch();

            // axis_discrete(time=1, axis=0, value=0, discrete=INT32_MAX) + frame()
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 7, {1, 0, 0, sc<uint32_t>(std::numeric_limits<int32_t>::max())}));
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 4));
            dispatch();

            ASSERT_EQ(axisEvents.size(), 1U);
            EXPECT_EQ(axisEvents[0].deltaDiscrete, std::numeric_limits<int32_t>::max());

            // axis_discrete(time=2, axis=0, value=0, discrete=INT32_MIN) + frame()
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 7, {2, 0, 0, sc<uint32_t>(std::numeric_limits<int32_t>::min())}));
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 4));
            dispatch();

            ASSERT_EQ(axisEvents.size(), 2U);
            EXPECT_EQ(axisEvents[1].deltaDiscrete, std::numeric_limits<int32_t>::min());
        }

        // 2. Invalid axis_source posts ZWLR_VIRTUAL_POINTER_V1_ERROR_INVALID_AXIS_SOURCE.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::seat->bindManager(client.client, nullptr, 1, 2);
            PROTO::virtualPointer->bindManager(client.client, nullptr, 2, 3);
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {2, 4}));
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 5, {99}));
            dispatch();

            EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 4, ZWLR_VIRTUAL_POINTER_V1_ERROR_INVALID_AXIS_SOURCE));
        }

        // 3. Invalid axis (>= 2) posts ZWLR_VIRTUAL_POINTER_V1_ERROR_INVALID_AXIS.
        {
            STestClient client;
            ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));
            PROTO::seat->bindManager(client.client, nullptr, 1, 2);
            PROTO::virtualPointer->bindManager(client.client, nullptr, 2, 3);
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {2, 4}));
            ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 4, 3, {1, 2, 0}));
            dispatch();

            EXPECT_TRUE(hasDisplayError(readWire(client.sock.get()), 4, ZWLR_VIRTUAL_POINTER_V1_ERROR_INVALID_AXIS));
        }
    }
}
