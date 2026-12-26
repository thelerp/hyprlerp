#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/WLSurface.hpp>
#include <desktop/view/window/WaylandBackend.hpp>
#include <desktop/view/window/Window.hpp>
#include <desktop/view/window/WindowPresentation.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <layout/LayoutManager.hpp>
#include <protocols/LerpBlur.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/SecurityContext.hpp>
#include <protocols/XDGDecoration.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <render/gl/SelfFramedProbe.hpp>
#include <state/MonitorState.hpp>

#include <lerp-blur-v1.hpp>
#include <security-context-v1.hpp>
#include <wayland.hpp>

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>
#include "../helpers/TestMocks.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

using namespace Hyprutils::OS;

namespace {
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

    uint32_t fixedWord(double v) {
        return sc<uint32_t>(wl_fixed_from_double(v));
    }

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

    struct STestClient {
        wl_client*      client = nullptr;
        CFileDescriptor sock;
        uint32_t        nextID = 2;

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

    class CLerpBlurTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_prevCompositor     = std::move(Core::compositor());
            m_prevEventLoop      = std::move(EventLoop::mgr());
            m_prevMonitorState   = std::move(State::monitorState());
            m_prevEventBus       = std::move(Event::bus());
            m_prevPresentation   = std::move(PROTO::presentation);
            m_prevCoreCompositor = std::move(PROTO::compositor);
            m_prevSecCtx         = std::move(PROTO::securityContext);
            m_prevLerpBlur       = std::move(PROTO::lerpBlur);
            m_installedGlobals   = true;

            Event::bus()                      = makeUnique<Event::CEventBus>();
            State::monitorState()             = makeUnique<State::CMonitorStateTracker>();
            Core::compositor()                = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay   = m_display.get();
            Core::compositor()->m_wlEventLoop = wl_display_get_event_loop(m_display.get());
            EventLoop::mgr()                  = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);

            PROTO::presentation    = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "lerp-blur-test-presentation");
            PROTO::compositor      = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "lerp-blur-test-compositor");
            PROTO::securityContext = makeUnique<CSecurityContextProtocol>(&wp_security_context_manager_v1_interface, 1, "lerp-blur-test-secctx");
            PROTO::lerpBlur        = makeUnique<CLerpBlurProtocol>(&lerp_blur_manager_v1_interface, 1, "lerp-blur-test");

            m_tmpDir = std::filesystem::temp_directory_path() / std::format("hyprlerp-lerpblur-{}", std::chrono::steady_clock::now().time_since_epoch().count());
            std::filesystem::create_directories(m_tmpDir);
        }

        void TearDown() override {
            if (m_display)
                wl_display_destroy_clients(m_display.get());

            if (m_installedGlobals) {
                PROTO::lerpBlur.reset();
                PROTO::securityContext.reset();
                PROTO::compositor.reset();
                PROTO::presentation.reset();
                EventLoop::mgr().reset();
                Core::compositor().reset();
                State::monitorState().reset();
                Event::bus().reset();

                PROTO::lerpBlur        = std::move(m_prevLerpBlur);
                PROTO::securityContext = std::move(m_prevSecCtx);
                PROTO::compositor      = std::move(m_prevCoreCompositor);
                PROTO::presentation    = std::move(m_prevPresentation);
                EventLoop::mgr()       = std::move(m_prevEventLoop);
                Core::compositor()     = std::move(m_prevCompositor);
                State::monitorState()  = std::move(m_prevMonitorState);
                Event::bus()           = std::move(m_prevEventBus);
            }

            m_display.reset();
            std::error_code ec;
            std::filesystem::remove_all(m_tmpDir, ec);
        }

        void dispatch() {
            ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
            wl_display_flush_clients(m_display.get());
        }

        SP<CWLSurfaceResource> makeSurface(STestClient& c, SP<Desktop::View::CWLSurface>* outHlSurface = nullptr) {
            auto surf          = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(c.client, 6, c.nextID++));
            surf->m_self       = surf;
            surf->m_stateQueue = CSurfaceStateQueue{surf};
            if (outHlSurface) {
                *outHlSurface = Desktop::View::CWLSurface::create();
                (*outHlSurface)->assign(surf);
            }
            return surf;
        }

        void commitSurface(STestClient& c, const SP<CWLSurfaceResource>& surf) {
            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), surf->id(), 6)); // wl_surface.commit
            ASSERT_NO_FATAL_FAILURE(dispatch());
        }

        void destroySurface(STestClient& c, const SP<CWLSurfaceResource>& surf) {
            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), surf->id(), 0)); // wl_surface.destroy
            ASSERT_NO_FATAL_FAILURE(dispatch());
        }

        STestClient createSandboxedClient(const std::string& sockName, CFileDescriptor& outCloseWrite) {
            STestClient host;
            host.create(m_display.get());
            const uint32_t secMgrID = host.nextID++;
            PROTO::securityContext->bindManager(host.client, nullptr, 1, secMgrID);

            const auto      sockPath = m_tmpDir / sockName;
            CFileDescriptor listenFd = createListeningUnixSocket(sockPath);
            EXPECT_TRUE(listenFd.isValid());

            std::array<int, 2> closePipe = {-1, -1};
            EXPECT_EQ(pipe2(closePipe.data(), O_CLOEXEC), 0);
            CFileDescriptor closeRead{closePipe[0]};
            outCloseWrite = CFileDescriptor{closePipe[1]};

            const uint32_t ctxID = host.nextID++;
            sendWireWithFds(host.sock.get(), secMgrID, 1, {ctxID}, {listenFd.get(), closeRead.get()});
            sendWireWithFds(host.sock.get(), ctxID, 4); // commit
            dispatch();

            CFileDescriptor peer{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
            EXPECT_TRUE(peer.isValid());
            sockaddr_un addr = {.sun_family = AF_UNIX};
            std::strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
            EXPECT_EQ(connect(peer.get(), rc<sockaddr*>(&addr), SUN_LEN(&addr)), 0);
            dispatch();

            wl_client* sandboxed = nullptr;
            wl_list*   list      = wl_display_get_client_list(m_display.get());
            wl_client* iter      = nullptr;
            wl_client_for_each(iter, list) {
                if (PROTO::securityContext->isClientSandboxed(iter))
                    sandboxed = iter;
            }
            EXPECT_NE(sandboxed, nullptr);

            STestClient result;
            result.client = sandboxed;
            result.sock   = std::move(peer);
            return result;
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        std::filesystem::path                                      m_tmpDir;
        bool                                                       m_installedGlobals = false;

        UP<Core::CCompositor>                                      m_prevCompositor;
        UP<EventLoop::CEventLoopManager>                           m_prevEventLoop;
        UP<State::CMonitorStateTracker>                            m_prevMonitorState;
        UP<Event::CEventBus>                                       m_prevEventBus;
        UP<CPresentationProtocol>                                  m_prevPresentation;
        UP<CWLCompositorProtocol>                                  m_prevCoreCompositor;
        UP<CSecurityContextProtocol>                               m_prevSecCtx;
        UP<CLerpBlurProtocol>                                      m_prevLerpBlur;
    };

    class CLerpBlurWindowTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_client.create(m_display.get());

            m_prevCompositor     = std::move(Core::compositor());
            m_prevEventLoop      = std::move(EventLoop::mgr());
            m_prevMonitorState   = std::move(State::monitorState());
            m_prevRenderer       = std::move(Render::renderer());
            m_prevDecoPositioner = std::move(Render::decorationPositioner());
            m_prevWindows        = std::move(Desktop::windowState());
            m_prevEventBus       = std::move(Event::bus());
            m_prevWatcher        = std::move(Config::watcher());
            m_prevConfig         = std::move(Config::mgr());
            m_prevAnimations     = std::move(Animation::mgr());
            m_prevTree           = std::move(Config::animationTree());
            m_prevLayout         = std::move(Layout::mgr());
            m_prevFullscreen     = std::move(Fullscreen::controller());
            m_prevPresentation   = std::move(PROTO::presentation);
            m_prevCoreCompositor = std::move(PROTO::compositor);
            m_prevXdgShell       = std::move(PROTO::xdgShell);
            m_prevXdgDecoration  = std::move(PROTO::xdgDecoration);
            m_prevLerpBlur       = std::move(PROTO::lerpBlur);
            m_installedGlobals   = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
            State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Core::compositor()                     = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay        = m_display.get();
            Core::compositor()->m_wlEventLoop      = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_drm.fd           = -1;
            Core::compositor()->m_drmRenderNode.fd = -1;
            Core::compositor()->m_instancePath     = std::string(128, 'x');
            Aquamarine::SBackendImplementationOptions backend;
            backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
            Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(Core::compositor()->m_aqBackend);

            EventLoop::mgr()  = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            Config::watcher() = makeUnique<Config::CConfigWatcher>();
            Config::mgr()     = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Fullscreen::controller()       = makeUnique<Fullscreen::CFullscreenController>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<TestMocks::CNullRenderer>(nullptr);

            PROTO::presentation  = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "blur-win-presentation");
            PROTO::compositor    = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "blur-win-compositor");
            PROTO::xdgShell      = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "blur-win-xdg-shell");
            PROTO::xdgDecoration = makeUnique<CXDGDecorationProtocol>(&zxdg_decoration_manager_v1_interface, 2, "blur-win-xdg-deco");
            PROTO::lerpBlur      = makeUnique<CLerpBlurProtocol>(&lerp_blur_manager_v1_interface, 1, "blur-win-lerp-blur");

            m_wmBase                  = makeShared<CXDGWMBase>(makeShared<CXdgWmBase>(m_client.client, 6, m_client.nextID++));
            m_wmBase->m_self          = m_wmBase;
            m_wlSurface               = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client.client, 6, m_client.nextID++));
            m_wlSurface->m_self       = m_wlSurface;
            m_wlSurface->m_stateQueue = CSurfaceStateQueue{m_wlSurface};
            m_xdgSurface              = makeShared<CXDGSurfaceResource>(makeShared<CXdgSurface>(m_client.client, 6, m_client.nextID++), m_wmBase, m_wlSurface);
            m_xdgSurface->m_self      = m_xdgSurface;
            m_toplevel                = makeShared<CXDGToplevelResource>(makeShared<CXdgToplevel>(m_client.client, 6, m_client.nextID++), m_xdgSurface);
            m_toplevel->m_self        = m_toplevel;
            m_xdgSurface->m_toplevel  = m_toplevel;

            m_window = Desktop::View::CWindow::create(makeUnique<Desktop::View::CWaylandBackend>(m_xdgSurface));
            Desktop::windowState()->removeSafe(m_window);
        }

        void TearDown() override {
            m_window.reset();
            m_toplevel.reset();
            m_xdgSurface.reset();
            m_wlSurface.reset();
            m_wmBase.reset();
            if (m_display)
                wl_display_destroy_clients(m_display.get());
            if (m_installedGlobals) {
                PROTO::lerpBlur                = std::move(m_prevLerpBlur);
                PROTO::xdgDecoration           = std::move(m_prevXdgDecoration);
                PROTO::xdgShell                = std::move(m_prevXdgShell);
                PROTO::compositor              = std::move(m_prevCoreCompositor);
                PROTO::presentation            = std::move(m_prevPresentation);
                Fullscreen::controller()       = std::move(m_prevFullscreen);
                Layout::mgr()                  = std::move(m_prevLayout);
                Render::renderer()             = std::move(m_prevRenderer);
                Render::decorationPositioner() = std::move(m_prevDecoPositioner);
                Animation::mgr()               = std::move(m_prevAnimations);
                Config::animationTree()        = std::move(m_prevTree);
                Config::mgr()                  = std::move(m_prevConfig);
                Config::watcher()              = std::move(m_prevWatcher);
                if (Config::mgr())
                    CConfigValueBase::flushCaches();
                EventLoop::mgr()       = std::move(m_prevEventLoop);
                Core::compositor()     = std::move(m_prevCompositor);
                State::monitorState()  = std::move(m_prevMonitorState);
                Desktop::windowState() = std::move(m_prevWindows);
                Event::bus()           = std::move(m_prevEventBus);
            }
            m_display.reset();
        }

        void dispatch() {
            ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
            wl_display_flush_clients(m_display.get());
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        STestClient                                                m_client;
        SP<CXDGWMBase>                                             m_wmBase;
        SP<CWLSurfaceResource>                                     m_wlSurface;
        SP<CXDGSurfaceResource>                                    m_xdgSurface;
        SP<CXDGToplevelResource>                                   m_toplevel;
        PHLWINDOW                                                  m_window;
        bool                                                       m_installedGlobals = false;

      private:
        UP<Core::CCompositor>                 m_prevCompositor;
        UP<EventLoop::CEventLoopManager>      m_prevEventLoop;
        UP<State::CMonitorStateTracker>       m_prevMonitorState;
        UP<Render::IHyprRenderer>             m_prevRenderer;
        UP<Render::CDecorationPositioner>     m_prevDecoPositioner;
        UP<Desktop::CWindowState>             m_prevWindows;
        UP<Event::CEventBus>                  m_prevEventBus;
        UP<Config::CConfigWatcher>            m_prevWatcher;
        UP<Config::IConfigManager>            m_prevConfig;
        UP<Animation::CHyprAnimationManager>  m_prevAnimations;
        UP<Config::CAnimationTreeController>  m_prevTree;
        UP<Layout::CLayoutManager>            m_prevLayout;
        UP<Fullscreen::CFullscreenController> m_prevFullscreen;
        UP<CPresentationProtocol>             m_prevPresentation;
        UP<CWLCompositorProtocol>             m_prevCoreCompositor;
        UP<CXDGShellProtocol>                 m_prevXdgShell;
        UP<CXDGDecorationProtocol>            m_prevXdgDecoration;
        UP<CLerpBlurProtocol>                 m_prevLerpBlur;
    };

    TEST_F(CLerpBlurTest, BlurStateAndShapesAreDoubleBuffered) {
        STestClient c;
        ASSERT_NO_FATAL_FAILURE(c.create(m_display.get()));

        const uint32_t mgrID = c.nextID++;
        PROTO::lerpBlur->bindManager(c.client, nullptr, 1, mgrID);

        SP<Desktop::View::CWLSurface> hlSurf;
        auto                          surf   = makeSurface(c, &hlSurf);
        const uint32_t                blurID = c.nextID++;

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), mgrID, 1, {blurID, surf->id()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 1, {LERP_BLUR_SURFACE_V1_VARIANT_FROST}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 2, {LERP_BLUR_SURFACE_V1_MODE_SHAPES}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 3, {fixedWord(0.65)}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 4)); // clear_shapes
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 5, {fixedWord(10.0), fixedWord(12.0), fixedWord(100.0), fixedWord(40.0), fixedWord(8.0), fixedWord(0.9)}));
        ASSERT_NO_FATAL_FAILURE(dispatch());

        // Double-buffered: nothing applied before commit.
        EXPECT_FALSE(hlSurf->m_backdrop.active);
        EXPECT_EQ(PROTO::lerpBlur->stateFor(surf), std::nullopt);

        ASSERT_NO_FATAL_FAILURE(commitSurface(c, surf));

        EXPECT_TRUE(hlSurf->m_backdrop.active);
        EXPECT_FALSE(hlSurf->m_backdrop.disabled);
        EXPECT_EQ(hlSurf->m_backdrop.variant, Render::eBlurType::BLUR_FROST);
        EXPECT_EQ(hlSurf->m_backdrop.mode, Render::eBlurMode::BLUR_MODE_SHAPES);
        EXPECT_NEAR(hlSurf->m_backdrop.strength, 0.65F, 1e-2F);
        ASSERT_EQ(hlSurf->m_backdrop.shapes.size(), 1U);
        EXPECT_FALSE(hlSurf->m_backdrop.hasCornerRadii);
        EXPECT_FALSE(hlSurf->m_backdrop.hasCsdPadding);
        EXPECT_EQ(PROTO::lerpBlur->cornerRadiiFor(surf), std::nullopt);
        EXPECT_EQ(PROTO::lerpBlur->csdPaddingFor(surf), std::nullopt);
    }

    TEST_F(CLerpBlurTest, CornerRadiiAndCsdPaddingDoubleBufferedAndClamped) {
        STestClient c;
        ASSERT_NO_FATAL_FAILURE(c.create(m_display.get()));

        const uint32_t mgrID = c.nextID++;
        PROTO::lerpBlur->bindManager(c.client, nullptr, 1, mgrID);

        SP<Desktop::View::CWLSurface> hlSurf;
        auto                          surf   = makeSurface(c, &hlSurf);
        const uint32_t                blurID = c.nextID++;

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), mgrID, 1, {blurID, surf->id()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 6, {16, 20, 8, 12}));  // set_corner_radii(tl, tr, br, bl)
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 7, {24, 10, 14, 10})); // set_csd_padding(t, r, b, l)
        ASSERT_NO_FATAL_FAILURE(dispatch());

        // Pending until wl_surface.commit.
        EXPECT_FALSE(hlSurf->m_backdrop.hasCornerRadii);
        EXPECT_FALSE(hlSurf->m_backdrop.hasCsdPadding);
        EXPECT_EQ(PROTO::lerpBlur->cornerRadiiFor(surf), std::nullopt);
        EXPECT_EQ(PROTO::lerpBlur->csdPaddingFor(surf), std::nullopt);

        ASSERT_NO_FATAL_FAILURE(commitSurface(c, surf));

        const std::array<uint32_t, 4> expectedRadii{16, 20, 8, 12};
        const std::array<uint32_t, 4> expectedPadding{24, 10, 14, 10};
        EXPECT_TRUE(hlSurf->m_backdrop.hasCornerRadii);
        EXPECT_EQ(hlSurf->m_backdrop.cornerRadii, expectedRadii);
        EXPECT_TRUE(hlSurf->m_backdrop.hasCsdPadding);
        EXPECT_EQ(hlSurf->m_backdrop.csdPadding, expectedPadding);
        EXPECT_EQ(PROTO::lerpBlur->cornerRadiiFor(surf), expectedRadii);
        EXPECT_EQ(PROTO::lerpBlur->csdPaddingFor(surf), expectedPadding);
        EXPECT_EQ(hlSurf->declaredCornerRadii(), (Math::SCornerRadii{16.F, 20.F, 8.F, 12.F}));
        EXPECT_EQ(hlSurf->declaredCsdPadding(), expectedPadding);

        // Oversized values clamp to 1024 (radii) and 512 (padding) on commit.
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 6, {5000, 1025, 0, 1024}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 7, {999, 513, 0, 512}));
        ASSERT_NO_FATAL_FAILURE(dispatch());

        // Still previous committed values until commit.
        EXPECT_EQ(hlSurf->m_backdrop.cornerRadii, expectedRadii);
        EXPECT_EQ(hlSurf->m_backdrop.csdPadding, expectedPadding);

        ASSERT_NO_FATAL_FAILURE(commitSurface(c, surf));

        EXPECT_EQ(hlSurf->m_backdrop.cornerRadii, (std::array<uint32_t, 4>{1024, 1024, 0, 1024}));
        EXPECT_EQ(hlSurf->m_backdrop.csdPadding, (std::array<uint32_t, 4>{512, 512, 0, 512}));

        // Explicit (0, 0, 0, 0) sets square corners and zero padding while keeping has* == true.
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 6, {0, 0, 0, 0}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 7, {0, 0, 0, 0}));
        ASSERT_NO_FATAL_FAILURE(commitSurface(c, surf));

        EXPECT_TRUE(hlSurf->m_backdrop.hasCornerRadii);
        EXPECT_EQ(hlSurf->m_backdrop.cornerRadii, (std::array<uint32_t, 4>{0, 0, 0, 0}));
        EXPECT_TRUE(hlSurf->m_backdrop.hasCsdPadding);
        EXPECT_EQ(hlSurf->m_backdrop.csdPadding, (std::array<uint32_t, 4>{0, 0, 0, 0}));

        // Destroying lerp_blur_surface_v1 clears hints on next commit.
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(c.sock.get(), blurID, 0)); // destroy
        ASSERT_NO_FATAL_FAILURE(commitSurface(c, surf));

        EXPECT_FALSE(hlSurf->m_backdrop.active);
        EXPECT_FALSE(hlSurf->m_backdrop.hasCornerRadii);
        EXPECT_FALSE(hlSurf->m_backdrop.hasCsdPadding);
        EXPECT_EQ(PROTO::lerpBlur->cornerRadiiFor(surf), std::nullopt);
        EXPECT_EQ(PROTO::lerpBlur->csdPaddingFor(surf), std::nullopt);
    }

    TEST_F(CLerpBlurTest, SandboxedLiquidKeyCapEnforcedAndReclaimed) {
        CFileDescriptor closeWrite;
        STestClient     sandboxed = createSandboxedClient("lerpblur-cap.sock", closeWrite);
        ASSERT_NE(sandboxed.client, nullptr);
        ASSERT_TRUE(PROTO::securityContext->isClientSandboxed(sandboxed.client));

        const uint32_t mgrID = sandboxed.nextID++;
        PROTO::lerpBlur->bindManager(sandboxed.client, nullptr, 1, mgrID);

        constexpr size_t                           CAP = CLerpBlurProtocol::MAX_SANDBOXED_LIQUID_KEY_SURFACES;
        std::vector<SP<CWLSurfaceResource>>        surfs;
        std::vector<SP<Desktop::View::CWLSurface>> hlSurfs;
        std::vector<uint32_t>                      blurIDs;

        // First CAP (4) liquid_key surfaces are accepted.
        for (size_t i = 0; i < CAP; ++i) {
            SP<Desktop::View::CWLSurface> hl;
            auto                          surf   = makeSurface(sandboxed, &hl);
            const uint32_t                blurID = sandboxed.nextID++;
            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), mgrID, 1, {blurID, surf->id()}));
            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), blurID, 1, {LERP_BLUR_SURFACE_V1_VARIANT_LIQUID}));
            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), blurID, 2, {LERP_BLUR_SURFACE_V1_MODE_LIQUID_KEY}));
            ASSERT_NO_FATAL_FAILURE(commitSurface(sandboxed, surf));

            EXPECT_EQ(hl->m_backdrop.mode, Render::eBlurMode::BLUR_MODE_LIQUID_KEY);
            EXPECT_NE(hl->m_backdrop.liquidMaskCache, nullptr);
            surfs.push_back(surf);
            hlSurfs.push_back(hl);
            blurIDs.push_back(blurID);
        }
        EXPECT_EQ(PROTO::lerpBlur->liquidKeyCountForClient(sandboxed.client), CAP);

        // 5th surface from the same sandboxed client is downgraded to BLUR_MODE_NORMAL without allocating liquidMaskCache.
        SP<Desktop::View::CWLSurface> fifthHl;
        auto                          fifthSurf   = makeSurface(sandboxed, &fifthHl);
        const uint32_t                fifthBlurID = sandboxed.nextID++;
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), mgrID, 1, {fifthBlurID, fifthSurf->id()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), fifthBlurID, 1, {LERP_BLUR_SURFACE_V1_VARIANT_LIQUID}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), fifthBlurID, 2, {LERP_BLUR_SURFACE_V1_MODE_LIQUID_KEY}));
        ASSERT_NO_FATAL_FAILURE(commitSurface(sandboxed, fifthSurf));

        EXPECT_EQ(fifthHl->m_backdrop.mode, Render::eBlurMode::BLUR_MODE_NORMAL);
        EXPECT_EQ(fifthHl->m_backdrop.liquidMaskCache, nullptr);
        EXPECT_EQ(PROTO::lerpBlur->liquidKeyCountForClient(sandboxed.client), CAP);

        // Switching surface 0 away from LIQUID_KEY decrements the count and lets surface 5 acquire a slot.
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), blurIDs[0], 2, {LERP_BLUR_SURFACE_V1_MODE_NORMAL}));
        ASSERT_NO_FATAL_FAILURE(commitSurface(sandboxed, surfs[0]));
        EXPECT_EQ(hlSurfs[0]->m_backdrop.mode, Render::eBlurMode::BLUR_MODE_NORMAL);
        EXPECT_EQ(hlSurfs[0]->m_backdrop.liquidMaskCache, nullptr);
        EXPECT_EQ(PROTO::lerpBlur->liquidKeyCountForClient(sandboxed.client), CAP - 1);

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), fifthBlurID, 2, {LERP_BLUR_SURFACE_V1_MODE_LIQUID_KEY}));
        ASSERT_NO_FATAL_FAILURE(commitSurface(sandboxed, fifthSurf));
        EXPECT_EQ(fifthHl->m_backdrop.mode, Render::eBlurMode::BLUR_MODE_LIQUID_KEY);
        EXPECT_NE(fifthHl->m_backdrop.liquidMaskCache, nullptr);
        EXPECT_EQ(PROTO::lerpBlur->liquidKeyCountForClient(sandboxed.client), CAP);

        // Destroying surface 1 reclaims its slot immediately so a 6th surface can use LIQUID_KEY.
        ASSERT_NO_FATAL_FAILURE(destroySurface(sandboxed, surfs[1]));
        surfs[1].reset();
        hlSurfs[1].reset();
        EXPECT_EQ(PROTO::lerpBlur->liquidKeyCountForClient(sandboxed.client), CAP - 1);

        SP<Desktop::View::CWLSurface> sixthHl;
        auto                          sixthSurf   = makeSurface(sandboxed, &sixthHl);
        const uint32_t                sixthBlurID = sandboxed.nextID++;
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), mgrID, 1, {sixthBlurID, sixthSurf->id()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(sandboxed.sock.get(), sixthBlurID, 2, {LERP_BLUR_SURFACE_V1_MODE_LIQUID_KEY}));
        ASSERT_NO_FATAL_FAILURE(commitSurface(sandboxed, sixthSurf));
        EXPECT_EQ(sixthHl->m_backdrop.mode, Render::eBlurMode::BLUR_MODE_LIQUID_KEY);
        EXPECT_NE(sixthHl->m_backdrop.liquidMaskCache, nullptr);
        EXPECT_EQ(PROTO::lerpBlur->liquidKeyCountForClient(sandboxed.client), CAP);

        // Unsandboxed clients are not restricted by the sandboxed cap.
        STestClient trusted;
        ASSERT_NO_FATAL_FAILURE(trusted.create(m_display.get()));
        ASSERT_FALSE(PROTO::securityContext->isClientSandboxed(trusted.client));
        const uint32_t trustedMgrID = trusted.nextID++;
        PROTO::lerpBlur->bindManager(trusted.client, nullptr, 1, trustedMgrID);

        std::vector<SP<CWLSurfaceResource>>        trustedSurfs;
        std::vector<SP<Desktop::View::CWLSurface>> trustedHls;
        for (size_t i = 0; i < CAP + 2; ++i) {
            SP<Desktop::View::CWLSurface> hl;
            auto                          surf   = makeSurface(trusted, &hl);
            const uint32_t                blurID = trusted.nextID++;
            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(trusted.sock.get(), trustedMgrID, 1, {blurID, surf->id()}));
            ASSERT_NO_FATAL_FAILURE(sendWireWithFds(trusted.sock.get(), blurID, 2, {LERP_BLUR_SURFACE_V1_MODE_LIQUID_KEY}));
            ASSERT_NO_FATAL_FAILURE(commitSurface(trusted, surf));
            EXPECT_EQ(hl->m_backdrop.mode, Render::eBlurMode::BLUR_MODE_LIQUID_KEY);
            trustedSurfs.push_back(std::move(surf));
            trustedHls.push_back(std::move(hl));
        }
        EXPECT_EQ(PROTO::lerpBlur->liquidKeyCountForClient(trusted.client), CAP + 2);
    }

    TEST_F(CLerpBlurWindowTest, CsdPaddingPopulatesWindowInsetAndBypassesSelfFramedProbe) {
        const uint32_t mgrID  = m_client.nextID++;
        const uint32_t blurID = m_client.nextID++;
        PROTO::lerpBlur->bindManager(m_client.client, nullptr, 1, mgrID);

        EXPECT_TRUE(m_window->csdContentInset().empty());

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), mgrID, 1, {blurID, m_wlSurface->id()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), blurID, 6, {14, 14, 10, 10})); // set_corner_radii
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), blurID, 7, {24, 12, 16, 12})); // set_csd_padding(t, r, b, l)
        ASSERT_NO_FATAL_FAILURE(dispatch());

        // Still empty prior to commit.
        EXPECT_TRUE(m_window->csdContentInset().empty());

        // Commit the surface; window receives exact SCsdContentInset directly.
        m_wlSurface->m_current.size       = {424, 340};
        m_wlSurface->m_current.bufferSize = {424, 340};
        m_wlSurface->m_pending.bufferSize = {424, 340};
        m_wlSurface->m_current.transform  = WL_OUTPUT_TRANSFORM_NORMAL;
        m_xdgSurface->m_current.geometry  = {0, 0, 424, 340};

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), m_wlSurface->id(), 6)); // wl_surface.commit
        ASSERT_NO_FATAL_FAILURE(dispatch());

        const Desktop::View::CWindow::SCsdContentInset expectedInset{.left = 12.0, .top = 24.0, .right = 12.0, .bottom = 16.0};
        EXPECT_EQ(m_window->csdContentInset(), expectedInset);
        EXPECT_FALSE(m_window->isSelfFramedCSD());
        EXPECT_EQ(m_window->wlSurface()->declaredCornerRadii(), (Math::SCornerRadii{14.F, 14.F, 10.F, 10.F}));
        EXPECT_EQ(m_window->clientGeometryCrop(), std::optional<CBox>(CBox{12.0, 24.0, 400.0, 300.0}));

        // Running SelfFramedProbe::update without GL preserves and restores declared insets without scheduling GPU readbacks.
        m_window->m_csdContentInset = {};
        m_window->m_selfFramedCSD   = true;
        Render::GL::SelfFramedProbe::update(m_window);
        EXPECT_EQ(m_window->csdContentInset(), expectedInset);
        EXPECT_FALSE(m_window->isSelfFramedCSD());

        // Destroying the blur controller and committing clears the declared inset.
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), blurID, 0));            // destroy
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), m_wlSurface->id(), 6)); // wl_surface.commit
        ASSERT_NO_FATAL_FAILURE(dispatch());

        EXPECT_TRUE(m_window->csdContentInset().empty());
        EXPECT_FALSE(m_window->wlSurface()->m_backdrop.hasCsdPadding);
        EXPECT_FALSE(m_window->wlSurface()->m_backdrop.hasCornerRadii);
    }

    TEST_F(CLerpBlurWindowTest, DeclaredCornerRadiiPrecedenceAndRoundingPower) {
        m_window->setBox({0, 0, 400, 300});
        m_window->finishAnimation();

        *sc<Config::CCornersData*>(CConfigValue<Config::IComplexConfigValue>("decoration:rounding").ptr()) = Config::CCornersData{12};
        *CConfigValue<Config::FLOAT>("decoration:rounding_power").ptr()                                    = 3.0F;

        // Global config fallback applies when no rule, no declared radii, and not self-framed CSD.
        EXPECT_FLOAT_EQ(m_window->presentation().roundingPower(), 3.0F);
        EXPECT_EQ(m_window->presentation().rounding(), Math::SCornerRadii{18.F});

        // Self-framed CSD squares corners when no rule or declared radii are present.
        m_window->setSelfFramedCSD(true);
        EXPECT_EQ(m_window->presentation().rounding(), Math::SCornerRadii{});

        // Client-declared radii override self-framed CSD and default roundingPower to 2.0F so pixel radii apply verbatim.
        const uint32_t mgrID  = m_client.nextID++;
        const uint32_t blurID = m_client.nextID++;
        PROTO::lerpBlur->bindManager(m_client.client, nullptr, 1, mgrID);

        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), mgrID, 1, {blurID, m_wlSurface->id()}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), blurID, 6, {16, 16, 0, 0})); // set_corner_radii
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), m_wlSurface->id(), 6));      // wl_surface.commit
        ASSERT_NO_FATAL_FAILURE(dispatch());

        EXPECT_TRUE(m_window->isSelfFramedCSD());
        EXPECT_FLOAT_EQ(m_window->presentation().roundingPower(), 2.0F);
        EXPECT_EQ(m_window->presentation().rounding(), (Math::SCornerRadii{16.F, 16.F, 0.F, 0.F}));

        // Clamping to current window size still applies to declared radii.
        m_window->setBox({0, 0, 20, 20});
        m_window->finishAnimation();
        EXPECT_EQ(m_window->presentation().rounding(), (Math::SCornerRadii{10.F, 10.F, 0.F, 0.F}));

        m_window->setBox({0, 0, 400, 300});
        m_window->finishAnimation();

        // Explicit (0, 0, 0, 0) declares square corners rather than falling back to global config.
        m_window->setSelfFramedCSD(false);
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), blurID, 6, {0, 0, 0, 0}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), m_wlSurface->id(), 6));
        ASSERT_NO_FATAL_FAILURE(dispatch());

        EXPECT_FLOAT_EQ(m_window->presentation().roundingPower(), 2.0F);
        EXPECT_EQ(m_window->presentation().rounding(), Math::SCornerRadii{});

        // Explicit rule override beats client-declared radii and restores configured roundingPower.
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), blurID, 6, {16, 16, 0, 0}));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), m_wlSurface->id(), 6));
        ASSERT_NO_FATAL_FAILURE(dispatch());

        m_window->m_ruleApplicator->rounding().set(Config::CCornersData{4, 6, 8, 10}, Desktop::Types::PRIORITY_WINDOW_RULE);
        EXPECT_FLOAT_EQ(m_window->presentation().roundingPower(), 3.0F);
        EXPECT_EQ(m_window->presentation().rounding(), (Math::SCornerRadii{6.F, 9.F, 12.F, 15.F}));

        // Explicit roundingPower rule still applies over declared radii when rounding rule is unset.
        m_window->m_ruleApplicator->rounding().unset(Desktop::Types::PRIORITY_WINDOW_RULE);
        m_window->m_ruleApplicator->roundingPower().set(4.0F, Desktop::Types::PRIORITY_WINDOW_RULE);
        EXPECT_FLOAT_EQ(m_window->presentation().roundingPower(), 4.0F);
        EXPECT_EQ(m_window->presentation().rounding(), (Math::SCornerRadii{32.F, 32.F, 0.F, 0.F}));

        m_window->m_ruleApplicator->roundingPower().unset(Desktop::Types::PRIORITY_WINDOW_RULE);
        EXPECT_FLOAT_EQ(m_window->presentation().roundingPower(), 2.0F);
        EXPECT_EQ(m_window->presentation().rounding(), (Math::SCornerRadii{16.F, 16.F, 0.F, 0.F}));

        // Destroying the blur controller reverts to global config or self-framed CSD fallback.
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), blurID, 0));
        ASSERT_NO_FATAL_FAILURE(sendWireWithFds(m_client.sock.get(), m_wlSurface->id(), 6));
        ASSERT_NO_FATAL_FAILURE(dispatch());

        EXPECT_FLOAT_EQ(m_window->presentation().roundingPower(), 3.0F);
        EXPECT_EQ(m_window->presentation().rounding(), Math::SCornerRadii{18.F});

        m_window->setSelfFramedCSD(true);
        EXPECT_EQ(m_window->presentation().rounding(), Math::SCornerRadii{});
    }
}
