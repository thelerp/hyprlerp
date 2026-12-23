#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WaylandBackend.hpp>
#include <desktop/view/window/Window.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <output/Monitor.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/core/Compositor.hpp>
#include <protocols/core/Subcompositor.hpp>
#include <protocols/types/DMABuffer.hpp>
#include <render/Renderer.hpp>
#include <screenshare/ScreenshareManager.hpp>
#include <state/MonitorState.hpp>

#include <aquamarine/allocator/Swapchain.hpp>
#include <aquamarine/output/Output.hpp>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <vector>

using namespace Hyprutils::OS;

namespace {

    class CPipelineTestTexture : public Render::ITexture {
      public:
        bool m_dma = false;

        bool ok() override {
            return true;
        }
        bool isDMA() override {
            return m_dma;
        }
        void setTexParameter(GLenum, GLint) override {
            ADD_FAILURE() << "Unexpected GPU operation";
        }
        void allocate(const Vector2D&, uint32_t) override {
            ADD_FAILURE() << "Unexpected GPU operation";
        }
        void update(uint32_t, uint8_t*, uint32_t, const CRegion&) override {
            ADD_FAILURE() << "Unexpected GPU operation";
        }
    };

    class CPipelineTestRenderer : public Render::IHyprRenderer {
      public:
        using IHyprRenderer::createTexture;

        SP<Render::ITexture> createTexture(const Aquamarine::SDMABUFAttrs&, bool, const NColorManagement::SColorRepresentation&) override {
            return makeShared<CPipelineTestTexture>();
        }
        std::vector<SDRMFormat> getDRMFormats() override {
            return {};
        }
        eType type() override {
            return RT_GL;
        }
        Render::SRenderResult endRender(const std::function<void()>&) override {
            return {};
        }
        void submitImplicitSync() override {
            ;
        }
        UP<Render::ISyncFDManager> createSyncFDManager() override {
            return nullptr;
        }
        WP<Render::IElementRenderer> elementRenderer() override {
            return {};
        }
        SP<Render::ITexture> createStencilTexture(int, int) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(bool) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(uint32_t, uint8_t*, uint32_t, const Vector2D&, bool, bool) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(int, int, unsigned char*) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(cairo_surface_t*) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(std::span<const float>, size_t) override {
            return nullptr;
        }
        bool explicitSyncSupported() override {
            return false;
        }
        bool fp16Supported() override {
            return false;
        }
        std::vector<uint64_t> getDRMFormatModifiers(DRMFormat) override {
            return {};
        }
        SP<Render::IFramebuffer> createFB(const std::string&) override {
            return nullptr;
        }
        void disableScissor() override {
            ;
        }
        void blend(bool) override {
            ;
        }
        void drawShadow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, float,
                        const Render::SWindowRenderPresentation&) override {
            ;
        }
        void drawShadow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, const Config::CGradientValueData&, float, float,
                        const Render::SWindowRenderPresentation&) override {
            ;
        }
        void drawGlow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, int, float) override {
            ;
        }
        void drawGlow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, const Config::CGradientValueData&, float, int,
                      float) override {
            ;
        }
        void setViewport(int, int, int, int) override {
            ;
        }
        SP<Render::IFramebuffer> blurFramebuffer(Render::CRenderContext&, SP<Render::IFramebuffer>, float, const CRegion&, const Render::SBlurContext&) override {
            return nullptr;
        }
        void refreshBlurProvider() override {
            ;
        }
        void expandBlurDamage(CRegion&, float) const override {
            ;
        }
        bool blurProviderIsAnimated(Render::CRenderContext&) const override {
            return false;
        }
        bool blurProviderRequiresLiveBlur() const override {
            return false;
        }
        bool reloadShaders(const std::string&) override {
            return false;
        }
        void renderOffToMain(Render::CRenderContext&, SP<Render::IFramebuffer>) override {
            ;
        }
        SP<Render::IRenderbuffer> getOrCreateRenderbufferInternal(SP<Aquamarine::IBuffer>, uint32_t) override {
            return nullptr;
        }
    };

    struct SPipeFence {
        CFileDescriptor readEnd;
        CFileDescriptor writeEnd;

        static SPipeFence create() {
            int fds[2] = {-1, -1};
            EXPECT_EQ(pipe2(fds, O_CLOEXEC | O_NONBLOCK), 0);
            return {.readEnd = CFileDescriptor{fds[0]}, .writeEnd = CFileDescriptor{fds[1]}};
        }

        void signal() {
            ASSERT_TRUE(writeEnd.isValid());
            const uint8_t byte = 1;
            ASSERT_EQ(write(writeEnd.get(), &byte, 1), 1);
        }

        // On Linux, polling a pipe's write end sets POLLERR once all read-end copies are closed.
        bool allReadEndsClosed() const {
            if (!writeEnd.isValid())
                return false;
            pollfd pfd = {.fd = writeEnd.get(), .events = 0, .revents = 0};
            if (poll(&pfd, 1, 0) < 0)
                return false;
            return (pfd.revents & POLLERR) != 0;
        }
    };

    class CScanoutFenceTestOutput : public Aquamarine::IOutput {
      public:
        CScanoutFenceTestOutput() {
            swapchain = Aquamarine::CSwapchain::create(nullptr, nullptr);
            state->setEnabled(true);
        }

        bool commit() override {
            ++m_commitCalls;
            return true;
        }
        bool test() override {
            ++m_testCalls;
            return true;
        }
        SP<Aquamarine::IBackendImplementation> getBackend() override {
            return nullptr;
        }
        std::vector<SDRMFormat> getRenderFormats() override {
            return m_formats;
        }
        bool pendingPageFlip() override {
            return false;
        }
        bool pendingIdleFrame() override {
            return false;
        }

        std::vector<SDRMFormat> m_formats = {
            SDRMFormat{.drmFormat = DRM_FORMAT_XRGB8888, .modifiers = {DRM_FORMAT_MOD_LINEAR}},
        };
        int m_commitCalls = 0;
        int m_testCalls   = 0;
    };

}

class DirectScanoutPipelining : public ::testing::Test {
  protected:
    void SetUp() override {
        m_display.reset(wl_display_create());
        ASSERT_TRUE(m_display);

        std::array<int, 2> sockets = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
        CFileDescriptor server{sockets[0]};
        m_socket = CFileDescriptor{sockets[1]};
        m_client = wl_client_create(m_display.get(), server.get());
        ASSERT_NE(m_client, nullptr);
        server.take();

        m_previousCompositor     = std::move(Core::compositor());
        m_previousEventLoop      = std::move(EventLoop::mgr());
        m_previousMonitorState   = std::move(State::monitorState());
        m_previousEventBus       = std::move(Event::bus());
        m_previousPresentation   = std::move(PROTO::presentation);
        m_previousCoreCompositor = std::move(PROTO::compositor);
        m_previousSubcompositor  = std::move(PROTO::subcompositor);
        m_previousRenderer       = std::move(Render::renderer());
        m_installedGlobals       = true;

        Event::bus()                           = makeUnique<Event::CEventBus>();
        State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
        Core::compositor()                     = makeUnique<Core::CCompositor>(true);
        Core::compositor()->m_wlDisplay        = m_display.get();
        Core::compositor()->m_wlEventLoop      = wl_display_get_event_loop(m_display.get());
        Core::compositor()->m_drm.fd           = -1;
        Core::compositor()->m_drmRenderNode.fd = -1;
        Aquamarine::SBackendImplementationOptions backend;
        backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
        Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
        ASSERT_TRUE(Core::compositor()->m_aqBackend);
        EventLoop::mgr()     = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
        PROTO::presentation  = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "ds-pipeline-test");
        PROTO::compositor    = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "ds-pipeline-test-compositor");
        PROTO::subcompositor = makeUnique<CWLSubcompositorProtocol>(&wl_subcompositor_interface, 1, "ds-pipeline-test-subcompositor");
        Render::renderer()   = makeUnique<CPipelineTestRenderer>();
        wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);
    }

    void TearDown() override {
        if (m_display)
            wl_display_destroy_clients(m_display.get());
        if (!m_installedGlobals)
            return;

        Render::renderer()    = std::move(m_previousRenderer);
        PROTO::subcompositor  = std::move(m_previousSubcompositor);
        PROTO::compositor     = std::move(m_previousCoreCompositor);
        PROTO::presentation   = std::move(m_previousPresentation);
        EventLoop::mgr()      = std::move(m_previousEventLoop);
        Core::compositor()    = std::move(m_previousCompositor);
        State::monitorState() = std::move(m_previousMonitorState);
        Event::bus()          = std::move(m_previousEventBus);
    }

    SP<CWLSurfaceResource> createSurface() {
        auto surf          = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client, 6, m_nextID++));
        surf->m_self       = surf;
        surf->m_stateQueue = CSurfaceStateQueue{surf};
        return surf;
    }

    struct SDmaBufferWithFence {
        SP<CDMABuffer> buffer;
        SPipeFence     fence;
    };

    SDmaBufferWithFence createDmaBuffer() {
        auto fence = SPipeFence::create();

        Aquamarine::SDMABUFAttrs attrs;
        attrs.success  = true;
        attrs.size     = {1920, 1080};
        attrs.format   = DRM_FORMAT_XRGB8888;
        attrs.modifier = DRM_FORMAT_MOD_LINEAR;
        attrs.planes   = 1;
        attrs.offsets  = {0, 0, 0, 0};
        attrs.strides  = {1920 * 4, 0, 0, 0};

        std::array<CFileDescriptor, 4> fds;
        fds[0] = std::move(fence.readEnd);

        auto buf = makeShared<CDMABuffer>(m_nextID++, m_client, attrs, std::move(fds));
        EXPECT_TRUE(buf->good());
        buf->m_resource->m_buffer = buf;

        return {.buffer = std::move(buf), .fence = std::move(fence)};
    }

    void dispatchEvents() {
        ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
    }

    void request(uint32_t id, uint32_t opcode, std::initializer_list<uint32_t> args = {}) {
        std::vector<uint32_t> message = {
            id,
            sc<uint32_t>((args.size() + 2) * sizeof(uint32_t) << 16) | opcode,
        };
        message.insert(message.end(), args);
        const auto size = message.size() * sizeof(uint32_t);
        ASSERT_EQ(send(m_socket.get(), message.data(), size, MSG_NOSIGNAL), sc<ssize_t>(size));
        dispatchEvents();
    }

    void attachAndCommit(const SP<CWLSurfaceResource>& surf, const SP<IHLBuffer>& buf = nullptr) {
        const uint32_t bufId = (buf && buf->m_resource) ? wl_resource_get_id(buf->m_resource->getResource()) : 0;
        request(surf->id(), 1, {bufId, 0, 0}); // wl_surface.attach
        request(surf->id(), 6);                // wl_surface.commit
    }

    wl_client* m_client = nullptr;
    uint32_t   m_nextID = 2;

  private:
    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
    CFileDescriptor                                            m_socket;
    bool                                                       m_installedGlobals = false;
    UP<Core::CCompositor>                                      m_previousCompositor;
    UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
    UP<State::CMonitorStateTracker>                            m_previousMonitorState;
    UP<Event::CEventBus>                                       m_previousEventBus;
    UP<CPresentationProtocol>                                  m_previousPresentation;
    UP<CWLCompositorProtocol>                                  m_previousCoreCompositor;
    UP<CWLSubcompositorProtocol>                               m_previousSubcompositor;
    UP<Render::IHyprRenderer>                                  m_previousRenderer;
};

TEST_F(DirectScanoutPipelining, NonPipelinedCommitLocksOnIncomingFence) {
    auto surf = createSurface();
    ASSERT_FALSE(surf->isDirectScanoutPipelined());

    int  commits  = 0;
    auto listener = surf->m_events.commit.listen([&] { ++commits; });

    auto frame1 = createDmaBuffer();
    attachAndCommit(surf, frame1.buffer);

    EXPECT_EQ(commits, 0);
    EXPECT_FALSE(surf->m_current.buffer);
    EXPECT_FALSE(surf->m_current.scanoutInFence.isValid());
    EXPECT_TRUE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));
    EXPECT_TRUE(surf->hasQueuedSelfWait());

    frame1.fence.signal();
    dispatchEvents();

    EXPECT_EQ(commits, 1);
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame1.buffer);
    EXPECT_FALSE(surf->m_current.scanoutInFence.isValid());
    EXPECT_FALSE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));
    EXPECT_FALSE(surf->hasQueuedSelfWait());
}

TEST_F(DirectScanoutPipelining, PipelinedCommitsPassFirstAndBoundDepthToOne) {
    auto surf = createSurface();
    surf->setDirectScanoutPipelined(true);
    ASSERT_TRUE(surf->isDirectScanoutPipelined());

    int  commits  = 0;
    auto listener = surf->m_events.commit.listen([&] { ++commits; });

    // Commit 1 passes through immediately carrying its own unsignaled scanoutInFence.
    auto frame1 = createDmaBuffer();
    attachAndCommit(surf, frame1.buffer);

    EXPECT_EQ(commits, 1);
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame1.buffer);
    ASSERT_TRUE(surf->m_current.scanoutInFence.isValid());
    EXPECT_FALSE(surf->m_current.scanoutInFence.isReadable());
    EXPECT_FALSE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));

    // Commit 2 locks on Commit 1's predecessor fence while carrying Commit 2's scanoutInFence.
    auto frame2 = createDmaBuffer();
    attachAndCommit(surf, frame2.buffer);

    EXPECT_EQ(commits, 1);
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame1.buffer);
    EXPECT_TRUE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));

    // Signaling Commit 1 immediately unlocks Commit 2 even while Commit 2's own fence is still unsignaled.
    frame1.fence.signal();
    dispatchEvents();

    EXPECT_EQ(commits, 2);
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame2.buffer);
    ASSERT_TRUE(surf->m_current.scanoutInFence.isValid());
    EXPECT_FALSE(surf->m_current.scanoutInFence.isReadable());
    EXPECT_FALSE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));

    // Commit 3 locks on Commit 2's fence and stays queued until Commit 2 signals.
    auto frame3 = createDmaBuffer();
    attachAndCommit(surf, frame3.buffer);

    EXPECT_EQ(commits, 2);
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame2.buffer);
    EXPECT_TRUE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));

    frame2.fence.signal();
    dispatchEvents();

    EXPECT_EQ(commits, 3);
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame3.buffer);
    ASSERT_TRUE(surf->m_current.scanoutInFence.isValid());
    EXPECT_FALSE(surf->m_current.scanoutInFence.isReadable());
    EXPECT_FALSE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));
}

TEST_F(DirectScanoutPipelining, QueuedSelfWaitBlocksMidQueueSwitchToPipelining) {
    auto surf = createSurface();

    int  commits  = 0;
    auto listener = surf->m_events.commit.listen([&] { ++commits; });

    // Commit 1 enters while non-pipelined and self-waits on its own fence.
    auto frame1 = createDmaBuffer();
    attachAndCommit(surf, frame1.buffer);
    ASSERT_TRUE(surf->hasQueuedSelfWait());
    ASSERT_EQ(commits, 0);

    // Enabling pipelining while Commit 1 is still self-waiting must not cause Commit 2
    // to wait on Commit 1's fence and merge/drop Commit 1 on unlock.
    surf->setDirectScanoutPipelined(true);
    auto frame2 = createDmaBuffer();
    attachAndCommit(surf, frame2.buffer);
    EXPECT_TRUE(surf->hasQueuedSelfWait());
    EXPECT_EQ(commits, 0);

    frame1.fence.signal();
    dispatchEvents();

    EXPECT_EQ(commits, 1);
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame1.buffer);
    EXPECT_TRUE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));

    frame2.fence.signal();
    dispatchEvents();

    EXPECT_EQ(commits, 2);
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame2.buffer);
    EXPECT_FALSE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));
}

TEST_F(DirectScanoutPipelining, DisablingPipeliningClearsPredecessorWithoutLeakingFDs) {
    auto surf = createSurface();
    surf->setDirectScanoutPipelined(true);

    auto frame1 = createDmaBuffer();
    attachAndCommit(surf, frame1.buffer);
    ASSERT_TRUE(surf->m_current.scanoutInFence.isValid());

    // Disabling pipelining drops predecessor FDs immediately while preserving m_current.scanoutInFence
    // for a potential GL compositing fallback on the already-committed buffer.
    surf->setDirectScanoutPipelined(false);
    EXPECT_FALSE(surf->isDirectScanoutPipelined());
    EXPECT_TRUE(surf->m_current.scanoutInFence.isValid());

    // Simulate GL fallback consuming m_current.scanoutInFence and switching away from frame1.
    surf->m_current.scanoutInFence.reset();
    auto frame2 = createDmaBuffer();
    attachAndCommit(surf, frame2.buffer);
    EXPECT_TRUE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));

    frame2.fence.signal();
    dispatchEvents();
    EXPECT_EQ(surf->m_current.buffer.m_buffer, frame2.buffer);

    // Drop the test's own buffer ref; every duplicated read-end FD for frame1 must now be closed.
    frame1.buffer->events.destroy.emit();
    frame1.buffer.reset();
    EXPECT_TRUE(frame1.fence.allReadEndsClosed());
}

TEST_F(DirectScanoutPipelining, NullBufferCommitClearsPipeliningAndReleasesAllFDs) {
    auto surf = createSurface();
    surf->setDirectScanoutPipelined(true);

    auto frame1 = createDmaBuffer();
    attachAndCommit(surf, frame1.buffer);
    ASSERT_TRUE(surf->m_current.scanoutInFence.isValid());

    auto frame2 = createDmaBuffer();
    attachAndCommit(surf, frame2.buffer);
    ASSERT_TRUE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));

    // Committing a null buffer clears pipelining, queued states, current buffer, and all fence FDs.
    attachAndCommit(surf, nullptr);

    EXPECT_FALSE(surf->isDirectScanoutPipelined());
    EXPECT_FALSE(surf->m_current.buffer);
    EXPECT_FALSE(surf->m_current.scanoutInFence.isValid());
    EXPECT_FALSE(surf->m_stateQueue.hasLocked(LOCK_REASON_FENCE));

    frame1.buffer->events.destroy.emit();
    frame1.buffer.reset();
    frame2.buffer->events.destroy.emit();
    frame2.buffer.reset();

    EXPECT_TRUE(frame1.fence.allReadEndsClosed());
    EXPECT_TRUE(frame2.fence.allReadEndsClosed());
}

TEST_F(DirectScanoutPipelining, SurfaceStateCopyDuplicatesScanoutInFenceIndependently) {
    auto fence = SPipeFence::create();
    {
        SSurfaceState original;
        original.scanoutInFence = std::move(fence.readEnd);
        ASSERT_TRUE(original.scanoutInFence.isValid());

        SSurfaceState copy(original);
        ASSERT_TRUE(copy.scanoutInFence.isValid());
        EXPECT_NE(copy.scanoutInFence.get(), original.scanoutInFence.get());

        original.scanoutInFence.reset();
        EXPECT_TRUE(copy.scanoutInFence.isValid());
        EXPECT_FALSE(fence.allReadEndsClosed());
    }
    EXPECT_TRUE(fence.allReadEndsClosed());
}

TEST_F(DirectScanoutPipelining, AttemptDirectScanoutRejectsWhenScanoutInFenceDuplicateFails) {
    auto prevWatcher     = std::move(Config::watcher());
    auto prevConfig      = std::move(Config::mgr());
    auto prevAnimations  = std::move(Animation::mgr());
    auto prevAnimTree    = std::move(Config::animationTree());
    auto prevWinState    = std::move(Desktop::windowState());
    auto prevScreenshare = std::move(Screenshare::mgr());

    Config::watcher()       = makeUnique<Config::CConfigWatcher>();
    Config::mgr()           = makeUnique<Config::Lua::CConfigManager>();
    CConfigValueBase::flushCaches();
    Animation::mgr()        = makeUnique<Animation::CHyprAnimationManager>();
    Config::animationTree() = makeUnique<Config::CAnimationTreeController>();
    Desktop::windowState()  = makeUnique<Desktop::CWindowState>();
    Screenshare::mgr()      = makeUnique<Screenshare::CScreenshareManager>();

    *CConfigValue<Config::INTEGER>("render:direct_scanout").ptr() = 1;

    auto output              = makeShared<CScanoutFenceTestOutput>();
    output->supportsExplicit = true;

    auto mon               = makeShared<Monitor::CMonitor>(output);
    mon->m_self            = mon;
    mon->m_name            = "TEST-DS-FENCE";
    mon->m_enabled         = true;
    mon->m_dpmsStatus      = true;
    mon->m_position        = {0, 0};
    mon->m_size            = {1920, 1080};
    mon->m_pixelSize       = {1920, 1080};
    mon->m_transformedSize = {1920, 1080};
    mon->m_scale           = 1.F;
    mon->m_drmFormat       = DRM_FORMAT_XRGB8888;

    auto surf                 = createSurface();
    surf->m_mapped            = true;
    auto frame                = createDmaBuffer();
    surf->m_current.buffer    = CHLBufferReference{frame.buffer};
    auto tex                  = makeShared<CPipelineTestTexture>();
    tex->m_dma                = true;
    tex->m_opaque             = true;
    surf->m_current.texture   = tex;
    surf->m_current.size       = {1920, 1080};
    surf->m_current.bufferSize = {1920, 1080};

    // Create a closed fd wrapped in CFileDescriptor so isValid() is true, !isReadable(), and duplicate() fails.
    auto      badPipe  = SPipeFence::create();
    const int closedFd = badPipe.readEnd.take();
    ASSERT_EQ(::close(closedFd), 0);
    surf->m_current.scanoutInFence = CFileDescriptor{closedFd};
    mon->setPipelinedScanoutSurface(surf);
    ASSERT_TRUE(surf->isDirectScanoutPipelined());

    auto win = Desktop::View::CWindow::create(makeUnique<Desktop::View::CWaylandBackend>(nullptr));
    win->wlSurface()->assign(surf, win);
    win->m_monitor = mon;
    win->positionAnimation()->setValueAndWarp({0, 0});
    win->sizeAnimation()->setValueAndWarp({1920, 1080});
    mon->m_solitaryClient = win;

    ASSERT_EQ(mon->isDSBlocked(), 0);
    EXPECT_FALSE(mon->attemptDirectScanout());
    EXPECT_EQ(output->m_testCalls, 1);
    EXPECT_EQ(output->m_commitCalls, 0);
    EXPECT_FALSE(surf->isDirectScanoutPipelined());
    EXPECT_FALSE(mon->m_inFence.isValid());

    // Release closedFd without double-closing it in ~CFileDescriptor.
    (void)surf->m_current.scanoutInFence.take();
    win->wlSurface()->unassign();
    win.reset();
    mon.reset();
    output.reset();

    Screenshare::mgr()      = std::move(prevScreenshare);
    Desktop::windowState()  = std::move(prevWinState);
    Animation::mgr()        = std::move(prevAnimations);
    Config::animationTree() = std::move(prevAnimTree);
    Config::mgr()           = std::move(prevConfig);
    Config::watcher()       = std::move(prevWatcher);
    if (Config::mgr())
        CConfigValueBase::flushCaches();
}
