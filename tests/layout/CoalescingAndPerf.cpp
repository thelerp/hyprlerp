#include <includes.hpp>
#include <gtest/gtest.h>

#define private public
#include <desktop/state/WindowFadeout.hpp>
#include <desktop/view/window/Window.hpp>
#undef private

#include "../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/state/FadingOutState.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <ipc/s2/S2.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/floating/default/FloatingSizeStore.hpp>
#include <output/Monitor.hpp>
#include <output/MonitorWindowTransaction.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Framebuffer.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <state/MonitorState.hpp>
#include <workspace/RegularWorkspace.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>

using namespace Desktop;
using namespace Desktop::View;
using namespace Layout::Floating::Detail;
using namespace Monitor;
using namespace Render;

namespace {
    class CPerfTestOutput : public Aquamarine::IOutput {
      public:
        bool commit() override {
            return false;
        }
        bool test() override {
            return false;
        }
        SP<Aquamarine::IBackendImplementation> getBackend() override {
            return nullptr;
        }
        std::vector<SDRMFormat> getRenderFormats() override {
            return {};
        }
        bool pendingPageFlip() override {
            return false;
        }
        bool pendingIdleFrame() override {
            return false;
        }
    };

    class CPerfTestFB : public IFramebuffer {
      public:
        void release() override {}
        bool readPixels(CHLBufferReference, uint32_t, uint32_t, uint32_t, uint32_t) override {
            return false;
        }
        void bind() override {}
        void addStencil(SP<ITexture>) override {}

      private:
        bool internalAlloc(int w, int h, DRMFormat) override {
            m_size = {w, h};
            return true;
        }
    };

    class CPerfTestBackend : public TestMocks::CStubWindowBackend {
      public:
        pid_t pid() const override {
            return 3030;
        }
        SBackendClientID clientID() const override {
            return {.type = eBackendType::WINDOW_BACKEND_WAYLAND, .id = 7};
        }
    };

    std::string hexEncode(const std::string& app) {
        std::string out;
        out.reserve(app.size() * 2);
        for (const unsigned char c : app)
            out += std::format("{:02x}", c);
        return out;
    }

    class RememberedSizeCacheTest : public ::testing::Test {
      protected:
        void SetUp() override {
            if (const char* prev = std::getenv("XDG_STATE_HOME")) {
                m_hadPrevXdgState = true;
                m_prevXdgState    = prev;
            }
            std::string tmpl = (std::filesystem::temp_directory_path() / "hl-size-cache-test-XXXXXX").string();
            ASSERT_NE(mkdtemp(tmpl.data()), nullptr);
            m_tempStateDir = tmpl;
            setenv("XDG_STATE_HOME", m_tempStateDir.c_str(), 1);
            clearRememberedSizeCache();
        }

        void TearDown() override {
            flushRememberedSizes();
            clearRememberedSizeCache();

            if (m_hadPrevXdgState)
                setenv("XDG_STATE_HOME", m_prevXdgState.c_str(), 1);
            else
                unsetenv("XDG_STATE_HOME");

            std::error_code ec;
            if (!m_tempStateDir.empty())
                std::filesystem::remove_all(m_tempStateDir, ec);
        }

        bool                  m_hadPrevXdgState = false;
        std::string           m_prevXdgState;
        std::filesystem::path m_tempStateDir;
    };

    class CoalescingAndPerfEnvTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor     = std::move(Core::compositor());
            m_previousEventLoop      = std::move(EventLoop::mgr());
            m_previousSocket2        = std::move(IPC::Socket2::sock());
            m_previousRenderer       = std::move(Render::renderer());
            m_previousDecoPositioner = std::move(Render::decorationPositioner());
            m_previousWindows        = std::move(Desktop::windowState());
            m_previousFadingOut      = std::move(Desktop::fadingOutState());
            m_previousFullscreen     = std::move(Fullscreen::controller());
            m_previousMonitors       = std::move(State::monitorState());
            m_previousEventBus       = std::move(Event::bus());
            m_previousWatcher        = std::move(Config::watcher());
            m_previousConfig         = std::move(Config::mgr());
            m_previousAnimations     = std::move(Animation::mgr());
            m_previousTree           = std::move(Config::animationTree());
            m_previousWorkspaceRules = std::move(Config::workspaceRuleMgr());
            m_previousLayout         = std::move(Layout::mgr());
            m_previousPresentation   = std::move(PROTO::presentation);
            m_previousCoreCompositor = std::move(PROTO::compositor);
            m_previousXdgShell       = std::move(PROTO::xdgShell);
            m_installedGlobals       = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Desktop::fadingOutState()              = makeUnique<Desktop::CFadingOutState>();
            Fullscreen::controller()               = makeUnique<Fullscreen::CFullscreenController>();
            State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
            Core::compositor()                     = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay        = m_display.get();
            Core::compositor()->m_wlEventLoop      = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_drm.fd           = -1;
            Core::compositor()->m_drmRenderNode.fd = -1;
            Core::compositor()->m_instancePath     = std::string(128, 'x');
            Aquamarine::SBackendImplementationOptions backendOpts;
            backendOpts.backendType         = Aquamarine::AQ_BACKEND_NULL;
            Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backendOpts}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(Core::compositor()->m_aqBackend);
            EventLoop::mgr()     = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            IPC::Socket2::sock() = makeUnique<IPC::Socket2::CSocket2>();
            Config::watcher()    = makeUnique<Config::CConfigWatcher>();
            Config::mgr()        = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
            Config::workspaceRuleMgr()     = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<TestMocks::CNullRenderer>();
            if (Render::renderer()->m_cursorTicker)
                wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

            PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "perf-test-pres");
            PROTO::compositor   = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "perf-test-comp");
            PROTO::xdgShell     = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "perf-test-xdg");

            auto output                  = makeShared<CPerfTestOutput>();
            output->name                 = "perf-test-mon";
            m_monitor                    = makeShared<CMonitor>(output);
            m_monitor->m_self            = m_monitor;
            m_monitor->m_enabled         = true;
            m_monitor->m_position        = {0, 0};
            m_monitor->m_size            = {1920, 1080};
            m_monitor->m_pixelSize       = {1920, 1080};
            m_monitor->m_transformedSize = {1920, 1080};
            m_monitor->m_windowTransaction = makeUnique<CMonitorWindowTransaction>(m_monitor);

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "1");
            ASSERT_TRUE(m_workspace);
            m_workspace->setVisible(true);
        }

        void TearDown() override {
            if (Desktop::fadingOutState())
                Desktop::fadingOutState()->clear();
            if (Desktop::windowState())
                Desktop::windowState()->clear();
            m_workspace.reset();
            m_monitor.reset();
            if (m_display)
                wl_display_destroy_clients(m_display.get());
            if (!m_installedGlobals)
                return;

            PROTO::xdgShell                = std::move(m_previousXdgShell);
            PROTO::compositor              = std::move(m_previousCoreCompositor);
            PROTO::presentation            = std::move(m_previousPresentation);
            Layout::mgr()                  = std::move(m_previousLayout);
            Config::workspaceRuleMgr()     = std::move(m_previousWorkspaceRules);
            Render::decorationPositioner() = std::move(m_previousDecoPositioner);
            Render::renderer()             = std::move(m_previousRenderer);
            Animation::mgr()               = std::move(m_previousAnimations);
            Config::animationTree()        = std::move(m_previousTree);
            Config::mgr()                  = std::move(m_previousConfig);
            Config::watcher()              = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            IPC::Socket2::sock()      = std::move(m_previousSocket2);
            EventLoop::mgr()          = std::move(m_previousEventLoop);
            Core::compositor()        = std::move(m_previousCompositor);
            State::monitorState()     = std::move(m_previousMonitors);
            Fullscreen::controller()  = std::move(m_previousFullscreen);
            Desktop::fadingOutState() = std::move(m_previousFadingOut);
            Desktop::windowState()    = std::move(m_previousWindows);
            Event::bus()              = std::move(m_previousEventBus);
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        PHLMONITOR                                                 m_monitor;
        PHLWORKSPACE                                               m_workspace;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<IHyprRenderer>                                          m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        UP<Desktop::CFadingOutState>                               m_previousFadingOut;
        UP<Fullscreen::CFullscreenController>                      m_previousFullscreen;
        UP<State::CMonitorStateTracker>                            m_previousMonitors;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Animation::CHyprAnimationManager>                       m_previousAnimations;
        UP<Config::CAnimationTreeController>                       m_previousTree;
        UP<Config::CWorkspaceRuleManager>                          m_previousWorkspaceRules;
        UP<Layout::CLayoutManager>                                 m_previousLayout;
        UP<CPresentationProtocol>                                  m_previousPresentation;
        UP<CWLCompositorProtocol>                                  m_previousCoreCompositor;
        UP<CXDGShellProtocol>                                      m_previousXdgShell;
    };
}

TEST(CoalescingAndPerf, ConfigureAckTrackerCapsAt256DroppingOldest) {
    CWindowConfigureAckTracker tracker;
    for (uint32_t serial = 1; serial <= 300; ++serial)
        tracker.add(serial, {static_cast<double>(serial), static_cast<double>(serial)});

    EXPECT_EQ(tracker.size(), CWindowConfigureAckTracker::MAX_PENDING);
    EXPECT_EQ(tracker.size(), 256U);

    // Serials 1..44 were evicted as oldest; 45 is the earliest retained entry.
    EXPECT_EQ(tracker.acknowledge(44), std::nullopt);
    EXPECT_EQ(tracker.size(), 256U);

    EXPECT_EQ(tracker.acknowledge(45), Vector2D(45, 45));
    EXPECT_EQ(tracker.size(), 255U);

    EXPECT_EQ(tracker.acknowledge(300), Vector2D(300, 300));
    EXPECT_TRUE(tracker.empty());
}

TEST(CoalescingAndPerf, ConfigureAckTrackerWrapAroundSerialComparison) {
    constexpr uint32_t MAX_U32 = std::numeric_limits<uint32_t>::max();

    {
        CWindowConfigureAckTracker tracker;
        tracker.add(MAX_U32 - 1, {100, 100});
        tracker.add(MAX_U32, {200, 200});
        tracker.add(0, {300, 300});
        tracker.add(1, {400, 400});

        EXPECT_EQ(tracker.acknowledge(0), Vector2D(300, 300));
        EXPECT_EQ(tracker.size(), 1U);

        // UINT32_MAX is older than pending serial 1 across uint32 wrap-around.
        EXPECT_EQ(tracker.acknowledge(MAX_U32), std::nullopt);
        EXPECT_EQ(tracker.size(), 1U);

        EXPECT_EQ(tracker.acknowledge(1), Vector2D(400, 400));
        EXPECT_TRUE(tracker.empty());
    }

    {
        CWindowConfigureAckTracker tracker;
        tracker.add(MAX_U32, {500, 400});
        tracker.add(1, {800, 600});

        EXPECT_EQ(tracker.acknowledge(1), Vector2D(800, 600));
        EXPECT_TRUE(tracker.empty());
    }
}

TEST_F(RememberedSizeCacheTest, ReadPopulatesCacheAndSurvivesDiskUnlink) {
    const std::string APP = "org.test.cached.app";
    const auto        DIR = m_tempStateDir / "hyprlerp" / "floating-sizes";
    std::filesystem::create_directories(DIR);
    const auto FILE_PATH = DIR / hexEncode(APP);

    {
        std::ofstream out(FILE_PATH, std::ios::trunc);
        out << "720 480\n";
    }

    ASSERT_EQ(readRememberedSize(APP), Vector2D(720, 480));
    EXPECT_EQ(rememberedSizeCacheSize(), 1U);

    // Unlink file on disk; second read must still return the cached value without hitting disk.
    ASSERT_TRUE(std::filesystem::remove(FILE_PATH));
    ASSERT_FALSE(std::filesystem::exists(FILE_PATH));

    EXPECT_EQ(readRememberedSize(APP), Vector2D(720, 480));
}

TEST_F(RememberedSizeCacheTest, CacheIsBoundedAt256Entries) {
    for (size_t i = 0; i < 300; ++i)
        readRememberedSize(std::format("org.test.cap.app.{}", i));

    EXPECT_EQ(rememberedSizeCacheSize(), REMEMBERED_SIZE_CACHE_CAPACITY);
    EXPECT_EQ(rememberedSizeCacheSize(), 256U);

    clearRememberedSizeCache();
    EXPECT_EQ(rememberedSizeCacheSize(), 0U);
}

TEST_F(CoalescingAndPerfEnvTest, SizeChangeFadeoutAllocatesOnlyAlphaAndHandlesNullGeometryAnimVars) {
    Config::animationTree()->setConfigForNode("windowsMove", true, 10.F, "default");

    auto win         = CWindow::create(makeUnique<CPerfTestBackend>());
    win->m_isMapped  = true;
    win->m_workspace = m_workspace;
    win->m_monitor   = m_monitor;
    win->positionAnimation()->setValueAndWarp({100, 100});
    win->sizeAnimation()->setValueAndWarp({400, 300});

    auto snapshot = makeShared<CPerfTestFB>();
    auto fadeout  = CWindowFadeout::createForSizeChange(win, snapshot, {100, 100, 400, 300});
    ASSERT_TRUE(fadeout);

    struct CFadeoutGeomProbe : Desktop::View::CGeometricAnimated {
        static auto& realPos(Desktop::View::CGeometricAnimated& f) {
            return static_cast<CFadeoutGeomProbe&>(f).m_realPosition;
        }
        static auto& realSize(Desktop::View::CGeometricAnimated& f) {
            return static_cast<CFadeoutGeomProbe&>(f).m_realSize;
        }
    };

    EXPECT_NE(fadeout->m_alpha, nullptr);
    EXPECT_EQ(CFadeoutGeomProbe::realPos(*fadeout), nullptr);
    EXPECT_EQ(CFadeoutGeomProbe::realSize(*fadeout), nullptr);

    EXPECT_FALSE(fadeout->done());
    fadeout->startSizeChange();
    EXPECT_FALSE(fadeout->done());

    fadeout->m_alpha->warp();
    EXPECT_TRUE(fadeout->done());

    // Dropping the followed window must still allow renderBox() and cancel() safely.
    fadeout->m_window.reset();
    EXPECT_NO_THROW(fadeout->renderBox());
    EXPECT_NO_THROW(fadeout->cancel());
    EXPECT_TRUE(fadeout->done());
}

TEST_F(CoalescingAndPerfEnvTest, LayoutTransactionScopeManagesDepthViaRAII) {
    ASSERT_TRUE(m_monitor->m_windowTransaction);
    EXPECT_EQ(m_monitor->m_windowTransaction->layoutUpdateDepth(), 0U);

    {
        CLayoutTransactionScope outer(m_monitor);
        EXPECT_EQ(m_monitor->m_windowTransaction->layoutUpdateDepth(), 1U);

        {
            CLayoutTransactionScope inner(WP<CMonitorWindowTransaction>(m_monitor->m_windowTransaction));
            EXPECT_EQ(m_monitor->m_windowTransaction->layoutUpdateDepth(), 2U);

            CLayoutTransactionScope moved(std::move(inner));
            EXPECT_EQ(m_monitor->m_windowTransaction->layoutUpdateDepth(), 2U);
        }

        EXPECT_EQ(m_monitor->m_windowTransaction->layoutUpdateDepth(), 1U);
    }

    EXPECT_EQ(m_monitor->m_windowTransaction->layoutUpdateDepth(), 0U);

    // Null monitor and empty weak transaction scopes are safe no-ops.
    {
        CLayoutTransactionScope nullMon(PHLMONITOR{});
        CLayoutTransactionScope nullTx(WP<CMonitorWindowTransaction>{});
        EXPECT_EQ(m_monitor->m_windowTransaction->layoutUpdateDepth(), 0U);
    }
}
