#include <includes.hpp>
#include <gtest/gtest.h>

#define private   public
#define protected public
#include <config/lua/ConfigManager.hpp>
#include <desktop/view/window/Window.hpp>
#include <desktop/view/window/WindowPresentation.hpp>
#include <desktop/view/window/WindowMetadata.hpp>
#include <layout/algorithm/floating/default/DefaultFloatingAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <layout/target/Target.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s2/S2.hpp>
#undef protected
#undef private
#include "../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/types/LuaConfigFloat.hpp>
#include <config/lua/types/LuaConfigString.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/TiledAlgorithm.hpp>
#include <layout/target/WindowTarget.hpp>
#include <output/Monitor.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/ElementRenderer.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <render/decorations/IHyprWindowDecoration.hpp>
#include <workspace/RegularWorkspace.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace Desktop::View;
using namespace Hyprutils::OS;
using namespace Layout;
using namespace Layout::Floating;
using namespace Render;

namespace {
    class CPlacementTestOutput : public Aquamarine::IOutput {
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

    class CPlacementStubBackend : public TestMocks::CStubWindowBackend {
      public:
        pid_t pid() const override {
            return 2000;
        }
        PHLWINDOW parent() const override {
            return m_parent.lock();
        }
        SGeometryHints geometryHints(eBackendState) const override {
            return m_hints;
        }
        SBackendTraits traits() const override {
            return m_traits;
        }

        PHLWINDOWREF   m_parent;
        SGeometryHints m_hints;
        SBackendTraits m_traits;
    };

    class CNullTiledAlgorithm : public ITiledAlgorithm {
      public:
        void        newTarget(SP<ITarget>) override {}
        void        movedTarget(SP<ITarget>, std::optional<Vector2D>) override {}
        void        removeTarget(SP<ITarget>) override {}
        void        resizeTarget(const Vector2D&, SP<ITarget>, eRectCorner) override {}
        void        recalculate(eRecalculateReason) override {}
        void        swapTargets(SP<ITarget>, SP<ITarget>) override {}
        void        moveTargetInDirection(SP<ITarget>, Math::eDirection, bool) override {}
        SP<ITarget> getNextCandidate(SP<ITarget>) override {
            return nullptr;
        }
    };

    using CNullRenderer = TestMocks::CNullRenderer;

    class DefaultFloatingPlacementUnit : public ::testing::Test {
      protected:
        void SetUp() override {
            if (const char* prev = std::getenv("XDG_STATE_HOME")) {
                m_hadPrevXdgState = true;
                m_prevXdgState    = prev;
            }
            std::string tmpl = (std::filesystem::temp_directory_path() / "hl-placement-test-XXXXXX").string();
            ASSERT_NE(mkdtemp(tmpl.data()), nullptr);
            m_tempStateDir = tmpl;
            setenv("XDG_STATE_HOME", m_tempStateDir.c_str(), 1);

            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor     = std::move(Core::compositor());
            m_previousEventLoop      = std::move(EventLoop::mgr());
            m_previousSocket2        = std::move(IPC::Socket2::sock());
            m_previousRenderer       = std::move(Render::renderer());
            m_previousDecoPositioner = std::move(Render::decorationPositioner());
            m_previousWindows        = std::move(Desktop::windowState());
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
            auto cfgMgr          = makeUnique<Config::Lua::CConfigManager>();
            m_cfgMgr             = cfgMgr.get();
            Config::mgr()        = std::move(cfgMgr);
            CConfigValueBase::flushCaches();
            Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
            Config::workspaceRuleMgr()     = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<CNullRenderer>();
            if (Render::renderer()->m_cursorTicker)
                wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

            PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "placement-test-presentation");
            PROTO::compositor   = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "placement-test-compositor");
            PROTO::xdgShell     = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "placement-test-shell");

            auto output            = makeShared<CPlacementTestOutput>();
            output->name           = "placement-test-mon";
            m_monitor              = makeShared<Monitor::CMonitor>(output);
            m_monitor->m_self      = m_monitor;
            m_monitor->m_enabled   = true;
            m_monitor->m_position  = {100, 50};
            m_monitor->m_size      = {1000, 800};
            m_monitor->m_pixelSize = m_monitor->m_transformedSize = {1000, 800};

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "1");
            ASSERT_TRUE(m_workspace);
            m_space = m_workspace->space();
            ASSERT_TRUE(m_space);
            m_space->m_workArea         = {100, 50, 1000, 800};
            m_space->m_floatingWorkArea = {100, 50, 1000, 800};

            auto tiled    = makeUnique<CNullTiledAlgorithm>();
            auto floating = makeUnique<CDefaultFloatingAlgorithm>();
            m_floating    = floating.get();
            m_algo        = CAlgorithm::create(std::move(tiled), std::move(floating), m_space);
            m_space->setAlgorithmProvider(m_algo);
        }

        void TearDown() override {
            // Flush any pending remembered sizes into the temporary dir before removing it.
            if (Event::bus())
                Event::bus()->m_events.exit.emit();

            m_windows.clear();
            m_algo.reset();
            m_space.reset();
            m_workspace.reset();
            m_monitor.reset();

            if (m_installedGlobals) {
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
                IPC::Socket2::sock()   = std::move(m_previousSocket2);
                EventLoop::mgr()       = std::move(m_previousEventLoop);
                Core::compositor()     = std::move(m_previousCompositor);
                Desktop::windowState() = std::move(m_previousWindows);
                Event::bus()           = std::move(m_previousEventBus);
            }

            if (m_hadPrevXdgState)
                setenv("XDG_STATE_HOME", m_prevXdgState.c_str(), 1);
            else
                unsetenv("XDG_STATE_HOME");

            std::error_code ec;
            if (!m_tempStateDir.empty())
                std::filesystem::remove_all(m_tempStateDir, ec);
        }

        void setPlacementConfig(const std::string& mode, float widthCap, float heightCap) {
            m_cfgMgr->m_configValues["general:floating_placement"]  = makeShared<Config::Lua::CLuaConfigString>(mode);
            m_cfgMgr->m_configValues["general:floating_width_cap"]  = makeShared<Config::Lua::CLuaConfigFloat>(widthCap, 0.05F, 1.0F);
            m_cfgMgr->m_configValues["general:floating_height_cap"] = makeShared<Config::Lua::CLuaConfigFloat>(heightCap, 0.05F, 1.0F);
            CConfigValueBase::flushCaches();
        }

        PHLWINDOW makeWindow(const std::string& appId, CPlacementStubBackend** outBackend = nullptr) {
            auto  backendPtr = makeUnique<CPlacementStubBackend>();
            auto* raw        = backendPtr.get();
            auto  w          = CWindow::create(std::move(backendPtr));
            Desktop::windowState()->removeSafe(w);
            w->m_isMapped  = true;
            w->m_workspace = m_workspace;
            w->m_monitor   = m_monitor;
            w->m_state |= WINDOW_STATE_FIRST_MAP;
            w->m_metadata->initializeOnFirstMap(appId, appId);
            w->layoutTarget()->setFloating(true);
            w->layoutTarget()->m_space = m_space;
            m_windows.emplace_back(w);
            if (outBackend)
                *outBackend = raw;
            return w;
        }

        void registerSibling(const PHLWINDOW& w, const CBox& box) {
            auto t = w->layoutTarget();
            m_space->m_targets.emplace_back(t);
            t->m_box.logicalBox = box;
            t->m_box.visualBox  = box;
        }

        bool                                                       m_hadPrevXdgState = false;
        std::string                                                m_prevXdgState;
        std::filesystem::path                                      m_tempStateDir;
        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        Config::Lua::CConfigManager*                               m_cfgMgr = nullptr;
        PHLMONITOR                                                 m_monitor;
        PHLWORKSPACE                                               m_workspace;
        SP<CSpace>                                                 m_space;
        SP<CAlgorithm>                                             m_algo;
        CDefaultFloatingAlgorithm*                                 m_floating = nullptr;
        std::vector<PHLWINDOW>                                     m_windows;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<IHyprRenderer>                                          m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<Desktop::CWindowState>                                  m_previousWindows;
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

TEST_F(DefaultFloatingPlacementUnit, SizingFormulasCapsMinMaxAndRoomClamping) {
    setPlacementConfig("center", 0.5F, 0.25F);

    // Work area is {100, 50, 1000, 800} -> CAP = {500, 200}.
    CPlacementStubBackend* backend = nullptr;
    auto                   w       = makeWindow("app.sizing", &backend);

    // No desiredSize -> uses CAP centered in work area: pos = (100 + 250, 50 + 300) = (350, 350).
    auto box = m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(box.has_value());
    EXPECT_EQ(*box, CBox(350, 350, 500, 200));

    // Desired size within CAP is preserved.
    box = m_floating->placeNewTarget(w->layoutTarget(), Vector2D{300, 150}, false, false);
    ASSERT_TRUE(box.has_value());
    EXPECT_EQ(*box, CBox(450, 375, 300, 150));

    // Desired size larger than CAP is capped at CAP.
    box = m_floating->placeNewTarget(w->layoutTarget(), Vector2D{900, 700}, false, false);
    ASSERT_TRUE(box.has_value());
    EXPECT_EQ(*box, CBox(350, 350, 500, 200));

    // minSize > CAP expands SIZE to minSize (clamped to ROOM).
    backend->m_hints.minSize = Vector2D{600, 250};
    box                      = m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(box.has_value());
    EXPECT_EQ(*box, CBox(300, 325, 600, 250));

    // maxSize < CAP shrinks SIZE to maxSize.
    backend->m_hints.minSize.reset();
    backend->m_hints.maxSize = Vector2D{400, 120};
    box                      = m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(box.has_value());
    EXPECT_EQ(*box, CBox(400, 390, 400, 120));

    // minSize > ROOM wins over ROOM (LIMIT = max(clamp(MAX, 1, ROOM), MIN_HINT)).
    backend->m_hints.maxSize.reset();
    backend->m_hints.minSize = Vector2D{1200, 900};
    box                      = m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(box.has_value());
    EXPECT_EQ(*box, CBox(100, 50, 1200, 900));
}

TEST_F(DefaultFloatingPlacementUnit, EligibilityExclusions) {
    setPlacementConfig("center", 0.5F, 0.5F);

    CPlacementStubBackend* backend = nullptr;
    auto                   w       = makeWindow("app.eligible", &backend);

    // Client-requested pos or rule-overridden pos skips automatic placement.
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, true, false).has_value());
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, true).has_value());

    // Not first map.
    w->m_state &= ~WINDOW_STATE_FIRST_MAP;
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
    w->m_state |= WINDOW_STATE_FIRST_MAP;

    // Empty initialAppID.
    w->m_metadata->m_initialAppID.clear();
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
    w->m_metadata->m_initialAppID = "app.eligible";

    // Fixed-size / dialog suggestsFloat.
    backend->m_traits.suggestsFloat = true;
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
    backend->m_traits.suggestsFloat = false;

    // Transient child.
    auto parent       = makeWindow("app.parent");
    backend->m_parent = parent;
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
    backend->m_parent.reset();

    // Override-redirect / fullscreen trait.
    backend->m_traits.overrideRedirect = true;
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
    backend->m_traits.overrideRedirect = false;

    backend->m_traits.fullscreen = true;
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
    backend->m_traits.fullscreen = false;

    // Static rule fields exclude automatic placement.
    w->m_ruleApplicator->static_.center = true;
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
    w->m_ruleApplicator->static_.center.reset();

    w->m_ruleApplicator->static_.maximize = true;
    EXPECT_FALSE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
    w->m_ruleApplicator->static_.maximize.reset();

    // Sanity: eligible again.
    EXPECT_TRUE(m_floating->placeNewTarget(w->layoutTarget(), std::nullopt, false, false).has_value());
}

TEST_F(DefaultFloatingPlacementUnit, SmartPlacementAvoidsOverlapAndIgnoresHiddenSiblings) {
    m_space->m_workArea         = {0, 0, 1000, 800};
    m_space->m_floatingWorkArea = {0, 0, 1000, 800};
    setPlacementConfig("smart", 0.3F, 0.3F);

    // SIZE = (300, 240), TRAVEL = (700, 560), CENTER = (350, 280).
    auto first = makeWindow("app.smart.1");
    auto b1    = m_floating->placeNewTarget(first->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(b1.has_value());
    EXPECT_EQ(*b1, CBox(350, 280, 300, 240));
    registerSibling(first, *b1);

    // With first visible at center (350..650, 280..520):
    // Edge-aligned search prefers the closest non-overlapping edge slot to CENTER: (350, 40).
    auto second = makeWindow("app.smart.2");
    auto b2     = m_floating->placeNewTarget(second->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(b2.has_value());
    EXPECT_EQ(*b2, CBox(350, 40, 300, 240));
    EXPECT_TRUE(b2->intersection(*b1).empty());

    // Hidden (e.g. minimized) sibling is excluded from occupied boxes, so center is chosen again.
    first->setHidden(true);
    auto b2Hidden = m_floating->placeNewTarget(second->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(b2Hidden.has_value());
    EXPECT_EQ(*b2Hidden, CBox(350, 280, 300, 240));

    // Unrecognized placement mode falls back to "smart".
    first->setHidden(false);
    setPlacementConfig("nonexistent-mode", 0.3F, 0.3F);
    auto b2Fallback = m_floating->placeNewTarget(second->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(b2Fallback.has_value());
    EXPECT_EQ(*b2Fallback, *b2);
}

TEST_F(DefaultFloatingPlacementUnit, CascadePlacementForwardBackwardAndFallback) {
    m_space->m_workArea         = {0, 0, 1000, 800};
    m_space->m_floatingWorkArea = {0, 0, 1000, 800};
    setPlacementConfig("cascade", 0.3F, 0.3F);

    // First window at CENTER = (350, 280).
    auto first = makeWindow("app.cascade.1");
    auto b1    = m_floating->placeNewTarget(first->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(b1.has_value());
    EXPECT_EQ(*b1, CBox(350, 280, 300, 240));
    registerSibling(first, *b1);

    // Second window steps +32,+32.
    auto second = makeWindow("app.cascade.2");
    auto b2     = m_floating->placeNewTarget(second->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(b2.has_value());
    EXPECT_EQ(*b2, CBox(382, 312, 300, 240));

    // Tight travel (40x40): SIZE = (960, 760), CENTER = (20, 20), MAX_STEPS = 1.
    // Forward positions are (20, 20) and clamped (40, 40); if both are occupied, backward step picks (0, 0).
    setPlacementConfig("cascade", 0.96F, 0.95F);
    first->layoutTarget()->m_box.logicalBox  = {20, 20, 960, 760};
    second->layoutTarget()->m_box.logicalBox = {40, 40, 960, 760};
    m_space->m_targets.emplace_back(second->layoutTarget());

    auto third = makeWindow("app.cascade.3");
    auto b3    = m_floating->placeNewTarget(third->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(b3.has_value());
    EXPECT_EQ(*b3, CBox(0, 0, 960, 760));
}

TEST_F(DefaultFloatingPlacementUnit, RememberedSizeStoreHexDebouncePendingAndExitFlush) {
    setPlacementConfig("center", 0.5F, 0.5F);

    const std::string APP_ID  = "org.test/app:1";
    const std::string HEX_ID  = "6f72672e746573742f6170703a31";
    const auto        FILE_AT = m_tempStateDir / "hyprlerp" / "floating-sizes" / HEX_ID;

    auto              w1 = makeWindow(APP_ID);
    w1->layoutTarget()->setPositionGlobal(CBox{120, 80, 720, 480}, TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    Event::bus()->m_events.window.close.emit(w1);

    // Within the 1000 ms quiet period, nothing is written to disk yet, and a debounce timer is armed.
    EXPECT_FALSE(std::filesystem::exists(FILE_AT));
    ASSERT_FALSE(EventLoop::mgr()->m_timers.timers.empty());
    bool foundDebounce = false;
    for (const auto& t : EventLoop::mgr()->m_timers.timers) {
        if (t && !t->cancelled() && t->leftUs() > 500'000 && t->leftUs() <= 1'050'000)
            foundDebounce = true;
    }
    EXPECT_TRUE(foundDebounce);

    // Reopening within the debounce window reads the in-memory pending map before disk.
    auto w2  = makeWindow(APP_ID);
    auto box = m_floating->placeNewTarget(w2->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(box.has_value());
    EXPECT_EQ(box->size(), Vector2D(720, 480));

    // Wait past the 1000 ms quiet period and fire timers -> atomic flush to disk under hex-encoded filename.
    std::this_thread::sleep_for(std::chrono::milliseconds(1050));
    EventLoop::mgr()->onTimerFire();
    ASSERT_TRUE(std::filesystem::exists(FILE_AT));

    std::ifstream in(FILE_AT);
    double        rw = 0, rh = 0;
    ASSERT_TRUE(in >> rw >> rh);
    EXPECT_EQ(rw, 720.0);
    EXPECT_EQ(rh, 480.0);

    // Reading after flush reads from the flushed disk file.
    auto w3   = makeWindow(APP_ID);
    auto box3 = m_floating->placeNewTarget(w3->layoutTarget(), std::nullopt, false, false);
    ASSERT_TRUE(box3.has_value());
    EXPECT_EQ(box3->size(), Vector2D(720, 480));

    // Exit event flushes floating targets in space immediately even before the debounce timer fires.
    const std::string EXIT_APP  = "org.test/exit";
    const std::string EXIT_HEX  = "6f72672e746573742f65786974";
    const auto        EXIT_FILE = m_tempStateDir / "hyprlerp" / "floating-sizes" / EXIT_HEX;
    auto              wExit     = makeWindow(EXIT_APP);
    wExit->layoutTarget()->setPositionGlobal(CBox{100, 50, 640, 360}, TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    m_space->m_targets.emplace_back(wExit->layoutTarget());
    Event::bus()->m_events.exit.emit();
    ASSERT_TRUE(std::filesystem::exists(EXIT_FILE));
}

TEST_F(DefaultFloatingPlacementUnit, RecalculateRestoresGeometryWhenWorkAreaReturnsAndClearsOnManualMove) {
    // Initial work-area on an external 2560x1440 monitor offset at x=1920.
    m_monitor->m_position       = {1920, 0};
    m_space->m_workArea         = {1920, 0, 2560, 1440};
    m_space->m_floatingWorkArea = {1920, 0, 2560, 1440};
    m_floating->recalculate();

    auto       w1 = makeWindow("org.test.multimon.restore");
    const CBox ORIG_BOX{3400, 500, 1000, 800}; // monitor-local (1480, 500), fully inside [1920, 4480] x [0, 1440]
    m_space->m_targets.emplace_back(w1->layoutTarget());
    m_floating->setTargetGeom(ORIG_BOX, w1->layoutTarget());
    EXPECT_EQ(w1->layoutTarget()->position(), ORIG_BOX);

    // Simulate external monitor disconnect: moveWorkspaceToMonitor translates floating windows
    // by (-oldMon.pos + newMon.pos) before recalculate() clamps to the smaller backup monitor (0, 0, 1920, 1080).
    m_monitor->m_position       = {0, 0};
    m_space->m_workArea         = {0, 0, 1920, 1080};
    m_space->m_floatingWorkArea = {0, 0, 1920, 1080};
    w1->layoutTarget()->setPositionGlobal(w1->layoutTarget()->position().translate({-1920, 0}), TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    m_floating->recalculate();
    EXPECT_EQ(w1->layoutTarget()->position(), CBox(920, 280, 1000, 800));

    // Reconnecting the external monitor translates back and restores the exact original pre-clamp box.
    m_monitor->m_position       = {1920, 0};
    m_space->m_workArea         = {1920, 0, 2560, 1440};
    m_space->m_floatingWorkArea = {1920, 0, 2560, 1440};
    w1->layoutTarget()->setPositionGlobal(w1->layoutTarget()->position().translate({1920, 0}), TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    m_floating->recalculate();
    EXPECT_EQ(w1->layoutTarget()->position(), ORIG_BOX);

    // Same-monitor reserved-area shrink (e.g. dock/bar appears) and expand also restores original position.
    const CBox TOP_EDGE_BOX{2020, 20, 600, 400};
    m_floating->setTargetGeom(TOP_EDGE_BOX, w1->layoutTarget());
    EXPECT_EQ(w1->layoutTarget()->position(), TOP_EDGE_BOX);
    m_space->m_workArea         = {1920, 60, 2560, 1380};
    m_space->m_floatingWorkArea = {1920, 60, 2560, 1380};
    m_floating->recalculate();
    EXPECT_EQ(w1->layoutTarget()->position(), CBox(2020, 60, 600, 400));
    m_space->m_workArea         = {1920, 0, 2560, 1440};
    m_space->m_floatingWorkArea = {1920, 0, 2560, 1440};
    m_floating->recalculate();
    EXPECT_EQ(w1->layoutTarget()->position(), TOP_EDGE_BOX);

    // If the user manually moves the window while clamped on the backup monitor, do not snap back.
    m_floating->setTargetGeom(ORIG_BOX, w1->layoutTarget());
    m_monitor->m_position       = {0, 0};
    m_space->m_workArea         = {0, 0, 1920, 1080};
    m_space->m_floatingWorkArea = {0, 0, 1920, 1080};
    w1->layoutTarget()->setPositionGlobal(w1->layoutTarget()->position().translate({-1920, 0}), TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    m_floating->recalculate();
    m_floating->moveTarget({-200, -100}, w1->layoutTarget());
    const CBox MOVED_BOX = w1->layoutTarget()->position();
    EXPECT_EQ(MOVED_BOX, CBox(720, 180, 1000, 800));

    m_monitor->m_position       = {1920, 0};
    m_space->m_workArea         = {1920, 0, 2560, 1440};
    m_space->m_floatingWorkArea = {1920, 0, 2560, 1440};
    w1->layoutTarget()->setPositionGlobal(w1->layoutTarget()->position().translate({1920, 0}), TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    m_floating->recalculate();
    EXPECT_EQ(w1->layoutTarget()->position(), CBox(2640, 180, 1000, 800));
}

TEST_F(DefaultFloatingPlacementUnit, RestoresFloatingPositionAndSizeAcrossTilingRoundTrip) {
    m_monitor->m_position       = {100, 50};
    m_space->m_workArea         = {100, 50, 1600, 900};
    m_space->m_floatingWorkArea = {100, 50, 1600, 900};

    auto       w1 = makeWindow("app.roundtrip.1");
    auto       w2 = makeWindow("app.roundtrip.2");
    const CBox B1{140, 110, 620, 440};
    const CBox B2{820, 210, 740, 520};

    registerSibling(w1, B1);
    registerSibling(w2, B2);

    // Tile both windows (w2 keeps the same dimensions as its floating box).
    m_floating->removeTarget(w1->layoutTarget());
    m_floating->removeTarget(w2->layoutTarget());
    w1->layoutTarget()->setWasTiling(true);
    w2->layoutTarget()->setWasTiling(true);
    w1->layoutTarget()->setPositionGlobal(CBox{100, 50, 800, 900}, TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    w2->layoutTarget()->setPositionGlobal(CBox{900, 50, 740, 520}, TARGET_UPDATE_NO_CLIENT_CONFIGURE);

    // Returning to floating restores both windows to their exact pre-tiling boxes.
    m_floating->movedTarget(w1->layoutTarget());
    m_floating->movedTarget(w2->layoutTarget());
    EXPECT_EQ(w1->layoutTarget()->position(), B1);
    EXPECT_EQ(w2->layoutTarget()->position(), B2);

    // Windows opened directly in tiling still float around their tile midpoint.
    auto wNew = makeWindow("app.roundtrip.new");
    wNew->layoutTarget()->setWasTiling(true);
    wNew->layoutTarget()->rememberFloatingSize({500, 300});
    wNew->layoutTarget()->setPositionGlobal(CBox{100, 50, 800, 900}, TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    m_floating->movedTarget(wNew->layoutTarget());
    EXPECT_EQ(wNew->layoutTarget()->position(), CBox(250, 350, 500, 300));
}

namespace {
    class CPlacementTopDecoStub final : public IHyprWindowDecoration {
      public:
        CPlacementTopDecoStub(PHLWINDOW w, double topH) : IHyprWindowDecoration(w), m_topH(topH) {}

        SDecorationPositioningInfo getPositioningInfo() override {
            SDecorationPositioningInfo info;
            info.policy         = DECORATION_POSITION_STICKY;
            info.edges          = DECORATION_EDGE_TOP;
            info.reserved       = true;
            info.desiredExtents = {{0.0, m_topH}, {0.0, 0.0}};
            return info;
        }
        void            onPositioningReply(const SDecorationPositioningReply&) override {}
        void            draw(Render::CRenderContext&, PHLMONITOR, float const&, const Render::SWindowRenderPresentation&) override {}
        eDecorationType getDecorationType() override {
            return DECORATION_CUSTOM;
        }
        void updateWindow(PHLWINDOW) override {}
        void damageEntire() override {}

      private:
        double m_topH = 0.0;
    };
}

TEST_F(DefaultFloatingPlacementUnit, SmartPlacementRespectsDecorationExtentsAndEdgeAlignedSlots) {
    m_space->m_workArea         = {0, 0, 1000, 800};
    m_space->m_floatingWorkArea = {0, 0, 1000, 800};
    setPlacementConfig("smart", 0.45F, 0.45F);

    constexpr double TITLEBAR_H = 36.0;

    // First window placed near the top-left with a 36px top titlebar.
    auto w1    = makeWindow("app.deco.1");
    auto deco1 = makeShared<CPlacementTopDecoStub>(w1, TITLEBAR_H);
    w1->presentation().addDecoration(deco1);
    Event::bus()->m_events.window.open.emit(w1);
    Render::decorationPositioner()->onWindowUpdate(w1);
    Render::decorationPositioner()->forceRecalcFor(w1);

    const auto EXT1 = w1->getWindowExtentsUnified(RESERVED_EXTENTS | INPUT_EXTENTS);
    ASSERT_GE(EXT1.topLeft.y, TITLEBAR_H);
    const CBox W1_CLIENT{0, EXT1.topLeft.y, 450, 340};
    registerSibling(w1, W1_CLIENT);
    const CBox W1_OUTER = W1_CLIENT.copy().addExtents(EXT1);

    // Second 450x340 window with its own 36px titlebar should land with zero outer-frame overlap.
    auto w2    = makeWindow("app.deco.2");
    auto deco2 = makeShared<CPlacementTopDecoStub>(w2, TITLEBAR_H);
    w2->presentation().addDecoration(deco2);
    Event::bus()->m_events.window.open.emit(w2);
    Render::decorationPositioner()->onWindowUpdate(w2);
    Render::decorationPositioner()->forceRecalcFor(w2);

    const auto EXT2 = w2->getWindowExtentsUnified(RESERVED_EXTENTS | INPUT_EXTENTS);
    const auto B2   = m_floating->placeNewTarget(w2->layoutTarget(), Vector2D{450, 340}, false, false);
    ASSERT_TRUE(B2.has_value());
    const CBox B2_OUTER = B2->copy().addExtents(EXT2);
    EXPECT_TRUE(B2_OUTER.intersection(W1_OUTER).empty());
    registerSibling(w2, *B2);

    // Third window also avoids both existing windows' client bodies and titlebars.
    auto w3    = makeWindow("app.deco.3");
    auto deco3 = makeShared<CPlacementTopDecoStub>(w3, TITLEBAR_H);
    w3->presentation().addDecoration(deco3);
    Event::bus()->m_events.window.open.emit(w3);
    Render::decorationPositioner()->onWindowUpdate(w3);
    Render::decorationPositioner()->forceRecalcFor(w3);

    const auto EXT3 = w3->getWindowExtentsUnified(RESERVED_EXTENTS | INPUT_EXTENTS);
    const auto B3   = m_floating->placeNewTarget(w3->layoutTarget(), Vector2D{450, 340}, false, false);
    ASSERT_TRUE(B3.has_value());
    const CBox B3_OUTER = B3->copy().addExtents(EXT3);
    EXPECT_TRUE(B3_OUTER.intersection(W1_OUTER).empty());
    EXPECT_TRUE(B3_OUTER.intersection(B2_OUTER).empty());
}

TEST_F(DefaultFloatingPlacementUnit, FractionalRestoreAcross4KAnd1080pRoundTrip) {
    // Start on a 4K display.
    m_monitor->m_position       = {0, 0};
    m_space->m_workArea         = {0, 0, 3840, 2160};
    m_space->m_floatingWorkArea = {0, 0, 3840, 2160};
    m_floating->recalculate();

    auto       w1 = makeWindow("app.frac.1");
    auto       w2 = makeWindow("app.frac.2");
    const CBox ORIG1{1920, 1080, 600, 400}; // 50.0% X, 50.0% Y
    const CBox ORIG2{2400, 1200, 600, 400}; // 62.5% X, 55.6% Y
    m_space->m_targets.emplace_back(w1->layoutTarget());
    m_space->m_targets.emplace_back(w2->layoutTarget());
    m_floating->setTargetGeom(ORIG1, w1->layoutTarget());
    m_floating->setTargetGeom(ORIG2, w2->layoutTarget());

    // Migrate to a 1080p display: both windows scale proportionally instead of stacking in the bottom-right corner.
    m_space->m_workArea         = {0, 0, 1920, 1080};
    m_space->m_floatingWorkArea = {0, 0, 1920, 1080};
    m_floating->recalculate();

    EXPECT_EQ(w1->layoutTarget()->position(), CBox(960, 540, 600, 400));
    EXPECT_EQ(w2->layoutTarget()->position(), CBox(1200, 600, 600, 400));
    EXPECT_NE(w1->layoutTarget()->position().pos(), w2->layoutTarget()->position().pos());

    // Migrate to an intermediate 1440p display: fractional ratios continue to hold.
    m_space->m_workArea         = {0, 0, 2560, 1440};
    m_space->m_floatingWorkArea = {0, 0, 2560, 1440};
    m_floating->recalculate();
    EXPECT_EQ(w1->layoutTarget()->position(), CBox(1280, 720, 600, 400));

    // Return to 4K: exact original boxes are restored.
    m_space->m_workArea         = {0, 0, 3840, 2160};
    m_space->m_floatingWorkArea = {0, 0, 3840, 2160};
    m_floating->recalculate();

    EXPECT_EQ(w1->layoutTarget()->position(), ORIG1);
    EXPECT_EQ(w2->layoutTarget()->position(), ORIG2);
}
