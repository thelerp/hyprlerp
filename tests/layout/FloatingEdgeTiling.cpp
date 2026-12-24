#include <includes.hpp>
#include <gtest/gtest.h>

#define private   public
#define protected public
#include <desktop/view/window/Window.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/floating/default/DefaultFloatingAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <layout/supplementary/DragController.hpp>
#include <output/Monitor.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <state/MonitorState.hpp>
#undef protected
#undef private
#include "../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/monitor/MonitorRuleManager.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/state/FocusState.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <desktop/view/window/WindowPresentation.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/TiledAlgorithm.hpp>
#include <layout/target/WindowTarget.hpp>
#include <sessionLock/SessionLockManager.hpp>
#include <seat/SeatManager.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s2/S2.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <input/InputManager.hpp>
#include <pointer/PointerManager.hpp>
#include <protocols/CursorShape.hpp>
#include <protocols/IdleInhibit.hpp>
#include <protocols/IdleNotify.hpp>
#include <protocols/InputMethodV2.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/SessionLock.hpp>
#include <protocols/TextInputV1.hpp>
#include <protocols/TextInputV3.hpp>
#include <protocols/VirtualKeyboard.hpp>
#include <protocols/VirtualPointer.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <protocols/core/Seat.hpp>
#include <render/ElementRenderer.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/IHyprWindowDecoration.hpp>
#include <workspace/RegularWorkspace.hpp>

#include <chrono>
#include <thread>
#include <vector>

using namespace Desktop::View;
using namespace Fullscreen;
using namespace Layout;
using namespace Layout::Floating;
using namespace Render;

namespace {
    class CEdgeTileTestOutput : public Aquamarine::IOutput {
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

    class CEdgeTileStubBackend : public TestMocks::CStubWindowBackend {
      public:
        pid_t pid() const override {
            return 4000;
        }
        SGeometryHints geometryHints(eBackendState) const override {
            return m_hints;
        }
        Vector2D reportedSize() const override {
            return {500, 400};
        }

        SGeometryHints m_hints;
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

    class FloatingEdgeTilingUnit : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor      = std::move(Core::compositor());
            m_previousEventLoop       = std::move(EventLoop::mgr());
            m_previousSocket2         = std::move(IPC::Socket2::sock());
            m_previousRenderer        = std::move(Render::renderer());
            m_previousDecoPositioner  = std::move(Render::decorationPositioner());
            m_previousWindows         = std::move(Desktop::windowState());
            m_previousFocus           = std::move(Desktop::focusState());
            m_previousFullscreen      = std::move(Fullscreen::controller());
            m_previousMonitorState    = std::move(State::monitorState());
            m_previousEventBus        = std::move(Event::bus());
            Event::bus()              = makeUnique<Event::CEventBus>();
            m_previousWatcher         = std::move(Config::watcher());
            m_previousConfig          = std::move(Config::mgr());
            m_previousAnimations      = std::move(Animation::mgr());
            m_previousTree            = std::move(Config::animationTree());
            m_previousMonitorRules    = std::move(Config::monitorRuleMgr());
            m_previousWorkspaceRules  = std::move(Config::workspaceRuleMgr());
            m_previousLayout          = std::move(Layout::mgr());
            m_previousSeatMgr         = std::move(Seat::mgr());
            m_previousInputMgr        = std::move(Input::mgr());
            m_previousSessionLockMgr  = std::move(SessionLock::mgr());
            m_previousPointerMgr      = std::move(Pointer::mgr());
            m_previousSeat            = std::move(PROTO::seat);
            m_previousCursorShape     = std::move(PROTO::cursorShape);
            m_previousIdleInhibit     = std::move(PROTO::idleInhibit);
            m_previousIdle            = std::move(PROTO::idle);
            m_previousSessionLock     = std::move(PROTO::sessionLock);
            m_previousVirtualKeyboard = std::move(PROTO::virtualKeyboard);
            m_previousVirtualPointer  = std::move(PROTO::virtualPointer);
            m_previousTextInputV1     = std::move(PROTO::textInputV1);
            m_previousTextInputV3     = std::move(PROTO::textInputV3);
            m_previousIme             = std::move(PROTO::ime);
            m_previousPresentation    = std::move(PROTO::presentation);
            m_previousCoreCompositor  = std::move(PROTO::compositor);
            m_previousXdgShell        = std::move(PROTO::xdgShell);
            m_installedGlobals        = true;

            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Desktop::focusState()                  = makeUnique<Desktop::CFocusState>();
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
            Config::monitorRuleMgr()       = makeUnique<Config::CMonitorRuleManager>();
            Config::workspaceRuleMgr()     = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<CNullRenderer>();

            PROTO::presentation    = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "edge-tile-test-presentation");
            PROTO::compositor      = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "edge-tile-test-compositor");
            PROTO::xdgShell        = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "edge-tile-test-shell");
            PROTO::seat            = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "edge-tile-test-seat");
            PROTO::cursorShape     = makeUnique<CCursorShapeProtocol>(&wp_cursor_shape_manager_v1_interface, 2, "edge-tile-test-cursor-shape");
            PROTO::idleInhibit     = makeUnique<CIdleInhibitProtocol>(&zwp_idle_inhibit_manager_v1_interface, 1, "edge-tile-test-idle-inhibit");
            PROTO::idle            = makeUnique<CIdleNotifyProtocol>(&ext_idle_notifier_v1_interface, 2, "edge-tile-test-idle");
            PROTO::sessionLock     = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "edge-tile-test-session-lock");
            PROTO::virtualKeyboard = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "edge-tile-test-vkb");
            PROTO::virtualPointer  = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 2, "edge-tile-test-vp");
            PROTO::textInputV1     = makeUnique<CTextInputV1Protocol>(&zwp_text_input_manager_v1_interface, 1, "edge-tile-test-ti1");
            PROTO::textInputV3     = makeUnique<CTextInputV3Protocol>(&zwp_text_input_manager_v3_interface, 1, "edge-tile-test-ti3");
            PROTO::ime             = makeUnique<CInputMethodV2Protocol>(&zwp_input_method_manager_v2_interface, 1, "edge-tile-test-ime");

            Seat::mgr()        = makeUnique<Seat::CSeatManager>();
            Input::mgr()       = makeUnique<Input::CInputManager>();
            SessionLock::mgr() = makeUnique<SessionLock::CSessionLockManager>();
            Pointer::mgr()     = makeUnique<Pointer::CPointerManager>();

            m_monitor = makeMonitor("edge-mon-1", {0, 0}, {1920, 1080});
            State::monitorState()->m_monitors.push_back(m_monitor);

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "1");
            ASSERT_TRUE(m_workspace);
            m_monitor->m_activeWorkspace = m_workspace;
            m_workspace->setVisible(true);
            m_space = m_workspace->space();
            ASSERT_TRUE(m_space);
            m_space->m_workArea         = {0, 0, 1920, 1080};
            m_space->m_floatingWorkArea = {0, 0, 1920, 1080};

            auto tiled    = makeUnique<CNullTiledAlgorithm>();
            auto floating = makeUnique<CDefaultFloatingAlgorithm>();
            m_floating    = floating.get();
            m_algo        = CAlgorithm::create(std::move(tiled), std::move(floating), m_space);
            m_space->setAlgorithmProvider(m_algo);

            setEdgeTilingConfig(true, 8);
            setAnimationsConfig(false);
        }

        void TearDown() override {
            if (Layout::mgr() && Layout::mgr()->dragController()) {
                Layout::mgr()->dragController()->m_target.reset();
                Layout::mgr()->dragController()->m_dragMode = MBIND_INVALID;
            }
            if (Desktop::windowState())
                Desktop::windowState()->clear();
            m_windows.clear();
            m_algo.reset();
            m_space.reset();
            m_workspace.reset();
            m_monitor.reset();
            if (!m_installedGlobals)
                return;

            Pointer::mgr()                 = std::move(m_previousPointerMgr);
            SessionLock::mgr()             = std::move(m_previousSessionLockMgr);
            Input::mgr()                   = std::move(m_previousInputMgr);
            Seat::mgr()                    = std::move(m_previousSeatMgr);
            PROTO::ime                     = std::move(m_previousIme);
            PROTO::textInputV3             = std::move(m_previousTextInputV3);
            PROTO::textInputV1             = std::move(m_previousTextInputV1);
            PROTO::virtualPointer          = std::move(m_previousVirtualPointer);
            PROTO::virtualKeyboard         = std::move(m_previousVirtualKeyboard);
            PROTO::sessionLock             = std::move(m_previousSessionLock);
            PROTO::idle                    = std::move(m_previousIdle);
            PROTO::idleInhibit             = std::move(m_previousIdleInhibit);
            PROTO::cursorShape             = std::move(m_previousCursorShape);
            PROTO::seat                    = std::move(m_previousSeat);
            PROTO::xdgShell                = std::move(m_previousXdgShell);
            PROTO::compositor              = std::move(m_previousCoreCompositor);
            PROTO::presentation            = std::move(m_previousPresentation);
            Layout::mgr()                  = std::move(m_previousLayout);
            Config::workspaceRuleMgr()     = std::move(m_previousWorkspaceRules);
            Config::monitorRuleMgr()       = std::move(m_previousMonitorRules);
            Render::decorationPositioner() = std::move(m_previousDecoPositioner);
            Render::renderer()             = std::move(m_previousRenderer);
            Animation::mgr()               = std::move(m_previousAnimations);
            Config::animationTree()        = std::move(m_previousTree);
            Config::mgr()                  = std::move(m_previousConfig);
            Config::watcher()              = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            IPC::Socket2::sock()     = std::move(m_previousSocket2);
            EventLoop::mgr()         = std::move(m_previousEventLoop);
            Core::compositor()       = std::move(m_previousCompositor);
            Event::bus()             = std::move(m_previousEventBus);
            State::monitorState()    = std::move(m_previousMonitorState);
            Fullscreen::controller() = std::move(m_previousFullscreen);
            Desktop::focusState()    = std::move(m_previousFocus);
            Desktop::windowState()   = std::move(m_previousWindows);
        }

        static void setEdgeTilingConfig(bool enabled, int threshold) {
            *CConfigValue<Config::BOOL>("general:floating_edge_tiling").ptr()       = enabled;
            *CConfigValue<Config::INTEGER>("general:floating_edge_threshold").ptr() = threshold;
        }

        static void setAnimationsConfig(bool enabled) {
            *CConfigValue<Config::BOOL>("animations:enabled").ptr() = enabled;
            Config::animationTree()->setConfigForNode("windowsMove", enabled, 10.F, "default");
            Config::animationTree()->setConfigForNode("fadeIn", enabled, 10.F, "default");
            Config::animationTree()->setConfigForNode("fadeOut", enabled, 10.F, "default");
        }

        PHLMONITOR makeMonitor(const std::string& name, const Vector2D& pos, const Vector2D& size) {
            auto output      = makeShared<CEdgeTileTestOutput>();
            output->name     = name;
            auto mon         = makeShared<Monitor::CMonitor>(output);
            mon->m_self      = mon;
            mon->m_enabled   = true;
            mon->m_position  = pos;
            mon->m_size      = size;
            mon->m_pixelSize = mon->m_transformedSize = size;
            mon->m_damage.setSize(size);
            mon->m_damage.m_current.clear();
            return mon;
        }

        PHLWINDOW makeWindow(const CBox& box = {400, 300, 500, 400}, bool floating = true, CEdgeTileStubBackend** outBackend = nullptr) {
            auto  backendPtr = makeUnique<CEdgeTileStubBackend>();
            auto* raw        = backendPtr.get();
            auto  w          = CWindow::create(std::move(backendPtr));
            w->m_isMapped    = true;
            w->m_workspace   = m_workspace;
            w->m_monitor     = m_monitor;
            w->layoutTarget()->setFloating(floating);
            w->layoutTarget()->m_space = m_space;
            m_space->m_targets.emplace_back(w->layoutTarget());
            if (floating)
                m_algo->m_floatingTargets.emplace_back(w->layoutTarget());
            m_floating->setTargetGeom(box, w->layoutTarget());
            w->layoutTarget()->warpPositionSize();
            m_windows.emplace_back(w);
            if (outBackend)
                *outBackend = raw;
            return w;
        }

        void tileTargetAt(const SP<ITarget>& target, const Vector2D& pointer) {
            m_floating->dragBegan(target, target->position().middle());
            m_floating->dragMoved(target, pointer);
            m_floating->dragEnded(target, pointer);
            target->warpPositionSize();
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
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
        UP<Desktop::CFocusState>                                   m_previousFocus;
        UP<Fullscreen::CFullscreenController>                      m_previousFullscreen;
        UP<State::CMonitorStateTracker>                            m_previousMonitorState;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Animation::CHyprAnimationManager>                       m_previousAnimations;
        UP<Config::CAnimationTreeController>                       m_previousTree;
        UP<Config::CMonitorRuleManager>                            m_previousMonitorRules;
        UP<Config::CWorkspaceRuleManager>                          m_previousWorkspaceRules;
        UP<Layout::CLayoutManager>                                 m_previousLayout;
        UP<Seat::CSeatManager>                                     m_previousSeatMgr;
        UP<Input::CInputManager>                                   m_previousInputMgr;
        UP<SessionLock::CSessionLockManager>                       m_previousSessionLockMgr;
        UP<Pointer::CPointerManager>                               m_previousPointerMgr;
        UP<CWLSeatProtocol>                                        m_previousSeat;
        UP<CCursorShapeProtocol>                                   m_previousCursorShape;
        UP<CIdleInhibitProtocol>                                   m_previousIdleInhibit;
        UP<CIdleNotifyProtocol>                                    m_previousIdle;
        UP<CSessionLockProtocol>                                   m_previousSessionLock;
        UP<CVirtualKeyboardProtocol>                               m_previousVirtualKeyboard;
        UP<CVirtualPointerProtocol>                                m_previousVirtualPointer;
        UP<CTextInputV1Protocol>                                   m_previousTextInputV1;
        UP<CTextInputV3Protocol>                                   m_previousTextInputV3;
        UP<CInputMethodV2Protocol>                                 m_previousIme;
        UP<CPresentationProtocol>                                  m_previousPresentation;
        UP<CWLCompositorProtocol>                                  m_previousCoreCompositor;
        UP<CXDGShellProtocol>                                      m_previousXdgShell;
    };
}

TEST_F(FloatingEdgeTilingUnit, ZoneDetectionAndPrecedence) {
    CEdgeTileStubBackend* backend = nullptr;
    auto                  w       = makeWindow({400, 300, 500, 400}, true, &backend);
    const auto            T       = w->layoutTarget();

    // Default threshold = 8, corner = 48, MON = {0,0,1920,1080}, AREA = {0,0,1920,1080}.
    auto leftHalf = m_floating->evaluateEdgeZone(T, {8, 540});
    ASSERT_TRUE(leftHalf.box.has_value());
    EXPECT_FALSE(leftHalf.maximize);
    EXPECT_EQ(*leftHalf.box, CBox(0, 0, 960, 1080));

    auto rightHalf = m_floating->evaluateEdgeZone(T, {1912, 540});
    ASSERT_TRUE(rightHalf.box.has_value());
    EXPECT_FALSE(rightHalf.maximize);
    EXPECT_EQ(*rightHalf.box, CBox(960, 0, 960, 1080));

    // All 4 corners (6 * threshold = 48px band along vertical edges).
    auto topLeft = m_floating->evaluateEdgeZone(T, {1, 48});
    ASSERT_TRUE(topLeft.box.has_value());
    EXPECT_FALSE(topLeft.maximize);
    EXPECT_EQ(*topLeft.box, CBox(0, 0, 960, 540));

    auto botLeft = m_floating->evaluateEdgeZone(T, {1, 1032});
    ASSERT_TRUE(botLeft.box.has_value());
    EXPECT_FALSE(botLeft.maximize);
    EXPECT_EQ(*botLeft.box, CBox(0, 540, 960, 540));

    auto topRight = m_floating->evaluateEdgeZone(T, {1918, 48});
    ASSERT_TRUE(topRight.box.has_value());
    EXPECT_FALSE(topRight.maximize);
    EXPECT_EQ(*topRight.box, CBox(960, 0, 960, 540));

    auto botRight = m_floating->evaluateEdgeZone(T, {1918, 1032});
    ASSERT_TRUE(botRight.box.has_value());
    EXPECT_FALSE(botRight.maximize);
    EXPECT_EQ(*botRight.box, CBox(960, 540, 960, 540));

    // Corner precedence over top maximize: (1, 1) and (1918, 1) are top quarters, not maximize.
    auto cornerOverTopLeft = m_floating->evaluateEdgeZone(T, {1, 1});
    ASSERT_TRUE(cornerOverTopLeft.box.has_value());
    EXPECT_FALSE(cornerOverTopLeft.maximize);
    EXPECT_EQ(*cornerOverTopLeft.box, CBox(0, 0, 960, 540));

    auto cornerOverTopRight = m_floating->evaluateEdgeZone(T, {1918, 1});
    ASSERT_TRUE(cornerOverTopRight.box.has_value());
    EXPECT_FALSE(cornerOverTopRight.maximize);
    EXPECT_EQ(*cornerOverTopRight.box, CBox(960, 0, 960, 540));

    // Top edge outside corner bands maximizes.
    auto topMax = m_floating->evaluateEdgeZone(T, {960, 8});
    ASSERT_TRUE(topMax.box.has_value());
    EXPECT_TRUE(topMax.maximize);
    EXPECT_EQ(*topMax.box, CBox(0, 0, 1920, 1080));

    // Bottom edge outside corner bands and interior points offer no zone.
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {960, 1079}).box.has_value());
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {960, 540}).box.has_value());

    // Out-of-monitor pointer rejection.
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {-1, 540}).box.has_value());
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {1920, 540}).box.has_value());
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {960, -1}).box.has_value());

    // Hit-testing still uses monitor logicalBox while geometry uses reserved-adjusted workArea.
    m_space->m_floatingWorkArea = {20, 60, 1900, 1020};
    auto reservedTopLeft        = m_floating->evaluateEdgeZone(T, {1, 1});
    ASSERT_TRUE(reservedTopLeft.box.has_value());
    EXPECT_EQ(*reservedTopLeft.box, CBox(20, 60, 950, 510));
    m_space->m_floatingWorkArea = {0, 0, 1920, 1080};

    // Threshold < 1 clamps to 1.
    setEdgeTilingConfig(true, 0);
    EXPECT_TRUE(m_floating->evaluateEdgeZone(T, {1, 540}).box.has_value());
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {2, 540}).box.has_value());

    // Disabling floating_edge_tiling rejects all zones.
    setEdgeTilingConfig(false, 8);
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {1, 540}).box.has_value());
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {960, 1}).box.has_value());
    setEdgeTilingConfig(true, 8);

    // Fixed-size exclusion (min == max on both axes).
    backend->m_hints.minSize = Vector2D{500, 400};
    backend->m_hints.maxSize = Vector2D{500, 400};
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {1, 540}).box.has_value());

    // minSize / maxSize rejection with 1 px rounding tolerance (left half is 960x1080).
    backend->m_hints.maxSize.reset();
    backend->m_hints.minSize = Vector2D{961, 100};
    EXPECT_TRUE(m_floating->evaluateEdgeZone(T, {1, 540}).box.has_value());
    backend->m_hints.minSize = Vector2D{962, 100};
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {1, 540}).box.has_value());

    backend->m_hints.minSize.reset();
    backend->m_hints.maxSize = Vector2D{959, 1080};
    EXPECT_TRUE(m_floating->evaluateEdgeZone(T, {1, 540}).box.has_value());
    backend->m_hints.maxSize = Vector2D{958, 1080};
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {1, 540}).box.has_value());
}

TEST_F(FloatingEdgeTilingUnit, DragLifecycleAndBookkeeping) {
    auto       w = makeWindow({300, 200, 500, 400});
    const auto T = w->layoutTarget();

    // dragMoved tracks zone transitions.
    m_floating->dragBegan(T, {550, 400});
    m_floating->dragMoved(T, {960, 540});
    EXPECT_FALSE(m_floating->dragPreview().has_value());
    m_floating->dragMoved(T, {2, 540});
    ASSERT_TRUE(m_floating->dragPreview().has_value());
    EXPECT_EQ(*m_floating->dragPreview(), CBox(0, 0, 960, 1080));
    m_floating->dragMoved(T, {960, 540});
    EXPECT_FALSE(m_floating->dragPreview().has_value());

    // dragEnded on left half records preTileBox, tiledBox, and relative work-area fractions.
    m_floating->dragMoved(T, {2, 540});
    m_floating->dragEnded(T, {2, 540});
    EXPECT_FALSE(m_floating->dragPreview().has_value());
    EXPECT_EQ(T->position(), CBox(0, 0, 960, 1080));
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(T));
    const auto RECORD = m_floating->m_tiledTargets.at(T);
    EXPECT_EQ(RECORD.preTileBox, CBox(300, 200, 500, 400));
    EXPECT_EQ(RECORD.tiledBox, CBox(0, 0, 960, 1080));
    EXPECT_DOUBLE_EQ(RECORD.relArea.x, 0.0);
    EXPECT_DOUBLE_EQ(RECORD.relArea.y, 0.0);
    EXPECT_DOUBLE_EQ(RECORD.relArea.w, 0.5);
    EXPECT_DOUBLE_EQ(RECORD.relArea.h, 1.0);

    // dragBegan on untouched tiled box (< 3 px tolerance) erases record and restores pre-tile size proportionally under pointer.
    // Pointer at (240, 540) = 25% across, 50% down -> pos = (240 - 125, 540 - 200) = (115, 340).
    m_floating->dragBegan(T, {240, 540});
    EXPECT_FALSE(m_floating->m_tiledTargets.contains(T));
    EXPECT_EQ(T->position(), CBox(115, 340, 500, 400));

    // Re-tile to right half, then simulate external move/resize (>= 3 px): dragBegan erases record without resizing.
    m_floating->dragMoved(T, {1918, 540});
    m_floating->dragEnded(T, {1918, 540});
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(T));
    const CBox EXTERNALLY_CHANGED{964, 10, 900, 900};
    m_floating->setTargetGeom(EXTERNALLY_CHANGED, T);
    m_floating->dragBegan(T, {1200, 400});
    EXPECT_FALSE(m_floating->m_tiledTargets.contains(T));
    EXPECT_EQ(T->position(), EXTERNALLY_CHANGED);

    // Top-edge drop restores pre-drag box before invoking FSMODE_MAXIMIZED and creates no tile record.
    m_floating->dragMoved(T, {960, 2});
    m_floating->dragEnded(T, {960, 2});
    EXPECT_FALSE(m_floating->m_tiledTargets.contains(T));
    EXPECT_TRUE(Fullscreen::controller()->isFullscreen(w, FSMODE_MAXIMIZED));
    ASSERT_TRUE(m_floating->m_datas.contains(T));
    EXPECT_EQ(m_floating->m_datas.at(T).lastBox, EXTERNALLY_CHANGED);

    Fullscreen::controller()->setFullscreenMode(w, FSMODE_NONE);
    EXPECT_EQ(T->position(), EXTERNALLY_CHANGED);
}

TEST_F(FloatingEdgeTilingUnit, RemoveTargetDropsTileRecord) {
    auto       w = makeWindow({400, 300, 500, 400});
    const auto T = w->layoutTarget();

    tileTargetAt(T, {2, 540});
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(T));
    EXPECT_EQ(T->position(), CBox(0, 0, 960, 1080));

    // Initialize m_area before removing target.
    m_floating->recalculate();
    m_floating->removeTarget(T);
    EXPECT_FALSE(m_floating->m_tiledTargets.contains(T));

    // Returning to the space and changing work area must treat the window as a plain float, not refit as a 50% tile.
    m_space->m_floatingWorkArea = {0, 60, 1600, 900};
    m_floating->recalculate();
    EXPECT_EQ(T->position(), CBox(0, 60, 960, 900));
}

TEST_F(FloatingEdgeTilingUnit, RecalculateRefitsEdgeTiledAndDropsStale) {
    auto wFit    = makeWindow({100, 100, 500, 400});
    auto wStale  = makeWindow({200, 100, 500, 400});
    auto wPinned = makeWindow({300, 100, 500, 400});
    auto wHidden = makeWindow({400, 100, 500, 400});
    auto wMax    = makeWindow({500, 100, 500, 400});
    auto wDrag   = makeWindow({600, 100, 500, 400});

    tileTargetAt(wFit->layoutTarget(), {2, 540});     // left half
    tileTargetAt(wStale->layoutTarget(), {2, 540});   // left half, then resized >= 3px
    tileTargetAt(wPinned->layoutTarget(), {2, 540});  // left half, then pinned
    tileTargetAt(wHidden->layoutTarget(), {2, 540});  // left half, then hidden
    tileTargetAt(wMax->layoutTarget(), {1918, 540});  // right half, then maximized
    tileTargetAt(wDrag->layoutTarget(), {1918, 540}); // right half, then actively dragged

    // Initialize m_area while all windows are at baseline geometry.
    m_floating->recalculate();

    // Mutate states before changing work area.
    m_floating->setTargetGeom({50, 50, 700, 600}, wStale->layoutTarget());
    wPinned->m_state |= WINDOW_STATE_PINNED;
    wHidden->setHidden(true);
    Fullscreen::controller()->setFullscreenMode(wMax, FSMODE_MAXIMIZED);
    Layout::mgr()->dragController()->m_target = wDrag->layoutTarget();

    const CBox PINNED_POS = wPinned->layoutTarget()->position();
    const CBox HIDDEN_POS = wHidden->layoutTarget()->position();
    const CBox DRAG_POS   = wDrag->layoutTarget()->position();

    m_space->m_floatingWorkArea = {40, 60, 1600, 900};
    m_floating->recalculate();

    // Matching edge-tiled target proportionally refits (rel {0, 0, 0.5, 1} * {40, 60, 1600, 900}) and updates tiledBox.
    const CBox EXPECTED_REFIT{40, 60, 800, 900};
    EXPECT_EQ(wFit->layoutTarget()->position(), EXPECTED_REFIT);
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(wFit->layoutTarget()));
    EXPECT_EQ(m_floating->m_tiledTargets.at(wFit->layoutTarget()).tiledBox, EXPECTED_REFIT);

    // Stale tile record is dropped and falls through to plain-float clamping inside {40, 60, 1600, 900}.
    EXPECT_FALSE(m_floating->m_tiledTargets.contains(wStale->layoutTarget()));
    EXPECT_EQ(wStale->layoutTarget()->position(), CBox(50, 60, 700, 600));

    // Pinned, hidden, maximized, and actively dragged targets are skipped by the tile-refit / plain-float loop.
    EXPECT_EQ(wPinned->layoutTarget()->position(), PINNED_POS);
    EXPECT_EQ(wHidden->layoutTarget()->position(), HIDDEN_POS);
    EXPECT_EQ(wDrag->layoutTarget()->position(), DRAG_POS);
    EXPECT_EQ(wMax->layoutTarget()->position(), CBox(40, 60, 1600, 900));
}

TEST_F(FloatingEdgeTilingUnit, PreviewAnimationStateAndDamage) {
    setAnimationsConfig(true);
    auto       w = makeWindow({400, 300, 500, 400});
    const auto T = w->layoutTarget();

    EXPECT_FALSE(m_floating->dragPreviewState().has_value());
    m_monitor->m_damage.m_current.clear();

    // Entering from alpha <= 0 warps preview box to window's position/size and starts fadeIn (no damage until alpha > 0).
    m_floating->dragMoved(T, {2, 540});
    auto st = m_floating->dragPreviewState();
    ASSERT_TRUE(st.has_value());
    EXPECT_FLOAT_EQ(st->goalAlpha, 1.F);
    EXPECT_EQ(st->goalBox, CBox(0, 0, 960, 1080));
    EXPECT_EQ(st->box, CBox(400, 300, 500, 400));
    EXPECT_FALSE(m_monitor->m_damage.hasChanged());

    // Advance animations slightly so alpha > 0 and box is mid-flight, emitting damage updates.
    m_monitor->m_damage.m_current.clear();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    Animation::mgr()->tick();
    st = m_floating->dragPreviewState();
    ASSERT_TRUE(st.has_value());
    EXPECT_GT(st->alpha, 0.F);
    EXPECT_NE(st->box, CBox(400, 300, 500, 400));
    EXPECT_TRUE(m_monitor->m_damage.hasChanged());

    // Switching to another zone while alpha > 0 slides from current box (does not snap back to window box).
    const CBox MID_BOX = st->box;
    m_monitor->m_damage.m_current.clear();
    m_floating->dragMoved(T, {1918, 540});
    st = m_floating->dragPreviewState();
    ASSERT_TRUE(st.has_value());
    EXPECT_FLOAT_EQ(st->goalAlpha, 1.F);
    EXPECT_EQ(st->goalBox, CBox(960, 0, 960, 1080));
    EXPECT_EQ(st->box, MID_BOX);
    EXPECT_TRUE(m_monitor->m_damage.hasChanged());

    // Exiting zone switches to fadeOut (goalAlpha = 0) while keeping dragPreviewState() non-null until alpha <= 0.
    m_monitor->m_damage.m_current.clear();
    m_floating->dragMoved(T, {960, 540});
    st = m_floating->dragPreviewState();
    ASSERT_TRUE(st.has_value());
    EXPECT_FLOAT_EQ(st->goalAlpha, 0.F);
    EXPECT_GT(st->alpha, 0.F);
    EXPECT_EQ(st->goalBox, CBox(960, 0, 960, 1080));
    EXPECT_TRUE(m_monitor->m_damage.hasChanged());

    // Once alpha reaches 0, dragPreviewState() returns std::nullopt.
    m_monitor->m_damage.m_current.clear();
    m_floating->m_previewAlpha->warp();
    EXPECT_FALSE(m_floating->dragPreviewState().has_value());
    EXPECT_TRUE(m_monitor->m_damage.hasChanged());

    // With animations disabled, enter and exit warp immediately and emit damage.
    setAnimationsConfig(false);
    m_monitor->m_damage.m_current.clear();
    m_floating->dragMoved(T, {2, 540});
    st = m_floating->dragPreviewState();
    ASSERT_TRUE(st.has_value());
    EXPECT_FLOAT_EQ(st->alpha, 1.F);
    EXPECT_FLOAT_EQ(st->goalAlpha, 1.F);
    EXPECT_EQ(st->box, CBox(0, 0, 960, 1080));
    EXPECT_EQ(st->goalBox, CBox(0, 0, 960, 1080));
    EXPECT_TRUE(m_monitor->m_damage.hasChanged());

    m_monitor->m_damage.m_current.clear();
    m_floating->dragMoved(T, {960, 540});
    EXPECT_FALSE(m_floating->dragPreviewState().has_value());
    EXPECT_TRUE(m_monitor->m_damage.hasChanged());
}

namespace {
    class CReservedTopDecoStub final : public IHyprWindowDecoration {
      public:
        CReservedTopDecoStub(PHLWINDOW w, double topH) : IHyprWindowDecoration(w), m_topH(topH) {}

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

TEST_F(FloatingEdgeTilingUnit, ReservedDecorationExtentsAvoidWorkAreaOverlap) {
    // 36px top bar leaves floating work area y=[36, 1080], h=1044.
    m_space->m_floatingWorkArea = {0, 36, 1920, 1044};

    CEdgeTileStubBackend* backend = nullptr;
    auto                  w       = makeWindow({400, 300, 500, 400}, true, &backend);
    const auto            T       = w->layoutTarget();

    // Attach a 32px top reserved decoration (like hyprdecor's titlebar).
    constexpr double BAR_H = 32.0;
    auto             deco  = makeShared<CReservedTopDecoStub>(w, BAR_H);
    w->presentation().addDecoration(deco);
    Render::decorationPositioner()->onWindowMap(w);
    Render::decorationPositioner()->onWindowUpdate(w);

    const auto RESERVED = w->getFullWindowReservedArea();
    ASSERT_GE(RESERVED.topLeft.y, BAR_H);
    const double L   = RESERVED.topLeft.x;
    const double R   = RESERVED.bottomRight.x;
    const double TOP = RESERVED.topLeft.y;
    const double BOT = RESERVED.bottomRight.y;

    // Preview spans the full outer half flush under the top bar; snapped client is inset by RESERVED.
    m_floating->dragBegan(T, T->position().middle());
    m_floating->dragMoved(T, {2, 540});
    ASSERT_TRUE(m_floating->dragPreview().has_value());
    EXPECT_EQ(*m_floating->dragPreview(), CBox(0, 36, 960, 1044));

    m_floating->dragEnded(T, {2, 540});
    T->warpPositionSize();
    EXPECT_EQ(T->position(), CBox(L, 36 + TOP, 960 - L - R, 1044 - TOP - BOT));
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(T));
    EXPECT_DOUBLE_EQ(m_floating->m_tiledTargets.at(T).relArea.x, 0.0);
    EXPECT_DOUBLE_EQ(m_floating->m_tiledTargets.at(T).relArea.y, 0.0);
    EXPECT_DOUBLE_EQ(m_floating->m_tiledTargets.at(T).relArea.w, 0.5);
    EXPECT_DOUBLE_EQ(m_floating->m_tiledTargets.at(T).relArea.h, 1.0);

    // Snapping right also keeps the titlebar below the top bar.
    tileTargetAt(T, {1918, 540});
    EXPECT_EQ(T->position(), CBox(960 + L, 36 + TOP, 960 - L - R, 1044 - TOP - BOT));

    // Top-left and bottom-left quarters inset by RESERVED without overlapping the top bar or each other.
    tileTargetAt(T, {2, 2});
    EXPECT_EQ(T->position(), CBox(L, 36 + TOP, 960 - L - R, 522 - TOP - BOT));
    tileTargetAt(T, {2, 1078});
    EXPECT_EQ(T->position(), CBox(L, 558 + TOP, 960 - L - R, 522 - TOP - BOT));

    // Work-area resize refits proportionally while keeping the reserved inset.
    tileTargetAt(T, {2, 540});
    m_floating->recalculate();
    m_space->m_floatingWorkArea = {0, 48, 1920, 1032};
    m_floating->recalculate();
    EXPECT_EQ(T->position(), CBox(L, 48 + TOP, 960 - L - R, 1032 - TOP - BOT));

    // minSize hint checks against the inset client height, not the outer zone height.
    const double INSET_H     = 1032.0 - TOP - BOT;
    backend->m_hints.minSize = Vector2D{100.0, INSET_H + 10.0};
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {2, 540}).box.has_value());
    backend->m_hints.minSize = Vector2D{100.0, INSET_H};
    EXPECT_TRUE(m_floating->evaluateEdgeZone(T, {2, 540}).box.has_value());
    backend->m_hints.minSize.reset();

    // Plain floating clamp in recalculate() also keeps the titlebar below the top bar.
    auto wFloat = makeWindow({200, 50, 500, 400});
    auto deco2  = makeShared<CReservedTopDecoStub>(wFloat, BAR_H);
    wFloat->presentation().addDecoration(deco2);
    Render::decorationPositioner()->onWindowMap(wFloat);
    Render::decorationPositioner()->onWindowUpdate(wFloat);
    m_space->m_floatingWorkArea = {0, 60, 1920, 1020};
    m_floating->recalculate();
    EXPECT_GE(wFloat->layoutTarget()->position().y, 60.0 + TOP);
}

TEST_F(FloatingEdgeTilingUnit, PairedSplitResizeBetweenSnappedWindows) {
    m_space->m_floatingWorkArea = {0, 36, 1920, 1044};

    CEdgeTileStubBackend* leftBackend  = nullptr;
    CEdgeTileStubBackend* rightBackend = nullptr;
    auto                  wLeft        = makeWindow({200, 200, 500, 400}, true, &leftBackend);
    auto                  wRight       = makeWindow({700, 200, 500, 400}, true, &rightBackend);
    const auto            TL           = wLeft->layoutTarget();
    const auto            TR           = wRight->layoutTarget();

    // Attach 32px top titlebars to both windows so reserved extents are exercised during split resize.
    constexpr double BAR_H = 32.0;
    auto             decoL = makeShared<CReservedTopDecoStub>(wLeft, BAR_H);
    auto             decoR = makeShared<CReservedTopDecoStub>(wRight, BAR_H);
    wLeft->presentation().addDecoration(decoL);
    wRight->presentation().addDecoration(decoR);
    Render::decorationPositioner()->onWindowMap(wLeft);
    Render::decorationPositioner()->onWindowUpdate(wLeft);
    Render::decorationPositioner()->onWindowMap(wRight);
    Render::decorationPositioner()->onWindowUpdate(wRight);

    const auto   RES_L = wLeft->getFullWindowReservedArea();
    const auto   RES_R = wRight->getFullWindowReservedArea();
    const double PAD_L = RES_L.topLeft.x + RES_L.bottomRight.x;
    const double PAD_R = RES_R.topLeft.x + RES_R.bottomRight.x;

    tileTargetAt(TL, {2, 540});
    tileTargetAt(TR, {1918, 540});
    ASSERT_EQ(TL->position().addExtents(RES_L), CBox(0, 36, 960, 1044));
    ASSERT_EQ(TR->position().addExtents(RES_R), CBox(960, 36, 960, 1044));

    // Clicking the outer left edge must not start a paired split resize.
    EXPECT_EQ(m_floating->resizeDragBegan(TL, CORNER_TOPLEFT, {2, 540}, false), 0);

    // Clicking the bottom border far from the vertical seam must not start a paired split resize.
    EXPECT_EQ(m_floating->resizeDragBegan(TL, CORNER_BOTTOMRIGHT, {500, 1078}, false), 0);

    // Grabbing the shared vertical seam on Left (even via diagonal resize_on_border corner) activates X-only split resize.
    EXPECT_EQ(m_floating->resizeDragBegan(TL, CORNER_TOPRIGHT, {959, 500}, false), 1);
    EXPECT_TRUE(m_floating->resizeDragMoved(TL, {140, 80}, CORNER_TOPRIGHT));
    EXPECT_EQ(TL->position().addExtents(RES_L), CBox(0, 36, 1100, 1044));
    EXPECT_EQ(TR->position().addExtents(RES_R), CBox(1100, 36, 820, 1044));
    m_floating->resizeDragEnded(TL);

    // Grabbing the seam from Right's left side moves both windows back together.
    EXPECT_EQ(m_floating->resizeDragBegan(TR, CORNER_BOTTOMLEFT, {1101, 600}, false), 1);
    EXPECT_TRUE(m_floating->resizeDragMoved(TR, {-200, -50}, CORNER_BOTTOMLEFT));
    EXPECT_EQ(TL->position().addExtents(RES_L), CBox(0, 36, 900, 1044));
    EXPECT_EQ(TR->position().addExtents(RES_R), CBox(900, 36, 1020, 1044));
    m_floating->resizeDragEnded(TR);

    // minSize clamping stops both windows together with zero gap or overlap.
    rightBackend->m_hints.minSize = Vector2D{700.0, 100.0};
    EXPECT_EQ(m_floating->resizeDragBegan(TL, CORNER_RIGHT, {900, 500}, true), 1);
    EXPECT_TRUE(m_floating->resizeDragMoved(TL, {800, 0}, CORNER_RIGHT));
    const double MAX_SEAM_X = 1920.0 - (700.0 + PAD_R);
    EXPECT_EQ(TL->position().addExtents(RES_L), CBox(0, 36, MAX_SEAM_X, 1044));
    EXPECT_EQ(TR->position().addExtents(RES_R), CBox(MAX_SEAM_X, 36, 1920.0 - MAX_SEAM_X, 1044));
    EXPECT_DOUBLE_EQ(TR->position().w, 700.0);
    m_floating->resizeDragEnded(TL);
    rightBackend->m_hints.minSize.reset();

    // Resizing the work area proportionally preserves the user-adjusted split.
    m_floating->recalculate();
    const double RATIO_L        = MAX_SEAM_X / 1920.0;
    m_space->m_floatingWorkArea = {0, 48, 1600, 1000};
    m_floating->recalculate();
    const double EXPECTED_W_L = std::round(RATIO_L * 1600.0);
    EXPECT_DOUBLE_EQ(TL->position().w, EXPECTED_W_L - PAD_L);
    EXPECT_DOUBLE_EQ(TR->position().addExtents(RES_R).x, EXPECTED_W_L);
    EXPECT_DOUBLE_EQ(TR->position().addExtents(RES_R).w, 1600.0 - EXPECTED_W_L);

    // 3-window split: Left half + Top-Right + Bottom-Right all resize cleanly across the shared vertical seam.
    m_space->m_floatingWorkArea = {0, 0, 1920, 1080};
    auto       wBotRight        = makeWindow({800, 600, 400, 300});
    const auto TBR              = wBotRight->layoutTarget();
    tileTargetAt(TL, {2, 540});
    tileTargetAt(TR, {1918, 2});
    tileTargetAt(TBR, {1918, 1078});

    EXPECT_EQ(m_floating->resizeDragBegan(TL, CORNER_RIGHT, {960, 540}, true), 1);
    EXPECT_TRUE(m_floating->resizeDragMoved(TL, {100, 0}, CORNER_RIGHT));
    EXPECT_EQ(TL->position().addExtents(RES_L), CBox(0, 0, 1060, 1080));
    EXPECT_EQ(TR->position().addExtents(RES_R), CBox(1060, 0, 860, 540));
    EXPECT_EQ(TBR->position(), CBox(1060, 540, 860, 540));
    m_floating->resizeDragEnded(TL);

    // Vertical seam between Top-Right and Bottom-Right moves both vertically.
    EXPECT_EQ(m_floating->resizeDragBegan(TR, CORNER_BOTTOM, {1500, 540}, true), 2);
    EXPECT_TRUE(m_floating->resizeDragMoved(TR, {0, 120}, CORNER_BOTTOM));
    EXPECT_EQ(TR->position().addExtents(RES_R), CBox(1060, 0, 860, 660));
    EXPECT_EQ(TBR->position(), CBox(1060, 660, 860, 420));
    m_floating->resizeDragEnded(TR);
}

TEST_F(FloatingEdgeTilingUnit, ThirdWindowSnapSubdividesExistingHalf) {
    m_space->m_floatingWorkArea = {0, 36, 1920, 1044};

    auto       wLeft  = makeWindow({200, 200, 500, 400});
    auto       wRight = makeWindow({700, 200, 500, 400});
    auto       wThird = makeWindow({400, 300, 450, 350});
    const auto TL     = wLeft->layoutTarget();
    const auto TR     = wRight->layoutTarget();
    const auto T3     = wThird->layoutTarget();

    // Snap two windows side-by-side covering the full work area.
    tileTargetAt(TL, {2, 540});
    tileTargetAt(TR, {1918, 540});
    ASSERT_EQ(TL->position(), CBox(0, 36, 960, 1044));
    ASSERT_EQ(TR->position(), CBox(960, 36, 960, 1044));

    // Snapping a third window to bottom-left automatically shrinks the left-half window into top-left.
    tileTargetAt(T3, {2, 1078});
    EXPECT_EQ(T3->position(), CBox(0, 558, 960, 522));
    EXPECT_EQ(TL->position(), CBox(0, 36, 960, 522));
    EXPECT_EQ(TR->position(), CBox(960, 36, 960, 1044));

    // Paired resize immediately works between the newly subdivided top-left and bottom-left windows.
    EXPECT_EQ(m_floating->resizeDragBegan(TL, CORNER_BOTTOM, {400, 558}, true), 2);
    EXPECT_TRUE(m_floating->resizeDragMoved(TL, {0, 80}, CORNER_BOTTOM));
    EXPECT_EQ(TL->position(), CBox(0, 36, 960, 602));
    EXPECT_EQ(T3->position(), CBox(0, 638, 960, 442));
    m_floating->resizeDragEnded(TL);

    // Also works when the left/right split was already resized (e.g. 1100 / 820) and a fourth window snaps top-right.
    auto       wFourth = makeWindow({500, 300, 400, 300});
    const auto T4      = wFourth->layoutTarget();
    EXPECT_EQ(m_floating->resizeDragBegan(TR, CORNER_LEFT, {960, 540}, true), 1);
    EXPECT_TRUE(m_floating->resizeDragMoved(TR, {140, 0}, CORNER_LEFT));
    m_floating->resizeDragEnded(TR);
    ASSERT_EQ(TR->position(), CBox(1100, 36, 820, 1044));

    tileTargetAt(T4, {1918, 2});
    EXPECT_EQ(T4->position(), CBox(1100, 36, 820, 522));
    EXPECT_EQ(TR->position(), CBox(1100, 558, 820, 522));

    // Dragging the bottom-left quarter away expands the top-left partner back into the full left column.
    m_floating->dragBegan(T3, {400, 800});
    EXPECT_EQ(TL->position(), CBox(0, 36, 1100, 1044));

    // Closing the top-right quarter expands the bottom-right partner back into the full right column.
    m_floating->removeTarget(T4);
    EXPECT_EQ(TR->position(), CBox(1100, 36, 820, 1044));

    // Closing a full-height half must NOT blow up the opposite half into full screen.
    m_floating->removeTarget(TR);
    EXPECT_EQ(TL->position(), CBox(0, 36, 1100, 1044));
}

TEST_F(FloatingEdgeTilingUnit, ManualDropClampsTitlebarBelowTopBar) {
    m_space->m_floatingWorkArea = {0, 36, 1920, 1044};

    auto             w = makeWindow({300, 200, 500, 400});
    const auto       T = w->layoutTarget();

    constexpr double BAR_H = 32.0;
    auto             deco  = makeShared<CReservedTopDecoStub>(w, BAR_H);
    w->presentation().addDecoration(deco);
    Render::decorationPositioner()->onWindowMap(w);
    Render::decorationPositioner()->onWindowUpdate(w);
    const auto RES = w->getFullWindowReservedArea();

    // Pushing window upward during drag clamps live so the 32px titlebar never overlaps the 36px top bar.
    m_monitor->m_reservedArea = Desktop::CReservedArea{36, 0, 0, 0};
    m_floating->dragBegan(T, {550, 400});
    m_floating->setTargetGeom({300, 40, 500, 400}, T);
    EXPECT_DOUBLE_EQ(T->position().y, 36.0 + RES.topLeft.y);
    m_floating->dragEnded(T, {550, 200});
    EXPECT_DOUBLE_EQ(T->position().y, 36.0 + RES.topLeft.y);
    m_monitor->m_reservedArea = {};
}

TEST_F(FloatingEdgeTilingUnit, SnapOverMaximizedSplitsAvailableSpace) {
    auto       wMax   = makeWindow({200, 150, 600, 450});
    auto       wOther = makeWindow({350, 220, 500, 400});
    const auto TMAX   = wMax->layoutTarget();
    const auto TOTHER = wOther->layoutTarget();

    Fullscreen::controller()->setFullscreenMode(wMax, FSMODE_MAXIMIZED);
    ASSERT_TRUE(Fullscreen::controller()->isFullscreen(wMax, FSMODE_MAXIMIZED));

    // Snapping a second window to the left half unmaximizes the maximized sibling into the right half.
    tileTargetAt(TOTHER, {2, 540});
    EXPECT_FALSE(Fullscreen::controller()->isFullscreen(wMax));
    EXPECT_EQ(TOTHER->position(), CBox(0, 0, 960, 1080));
    EXPECT_EQ(TMAX->position(), CBox(960, 0, 960, 1080));
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(TMAX));
    EXPECT_EQ(m_floating->m_tiledTargets.at(TMAX).preTileBox, CBox(200, 150, 600, 450));

    // Both halves share a live resizable split seam immediately.
    EXPECT_EQ(m_floating->resizeDragBegan(TOTHER, CORNER_RIGHT, {960, 540}, true), 1);
    EXPECT_TRUE(m_floating->resizeDragMoved(TOTHER, {140, 0}, CORNER_RIGHT));
    EXPECT_EQ(TOTHER->position(), CBox(0, 0, 1100, 1080));
    EXPECT_EQ(TMAX->position(), CBox(1100, 0, 820, 1080));
    m_floating->resizeDragEnded(TOTHER);

    // True fullscreen (FSMODE_FULLSCREEN) must not be disturbed when another window snaps.
    auto wFull = makeWindow({100, 100, 400, 300});
    Fullscreen::controller()->setFullscreenMode(wFull, FSMODE_FULLSCREEN);
    EXPECT_TRUE(m_floating->snapTarget(TOTHER, FLOATING_SNAP_RIGHT));
    EXPECT_TRUE(Fullscreen::controller()->isFullscreen(wFull, FSMODE_FULLSCREEN));
}

TEST_F(FloatingEdgeTilingUnit, KeyboardSnapActions) {
    auto       w = makeWindow({300, 200, 500, 400});
    const auto T = w->layoutTarget();

    // Up maximizes; Left unmaximizes self and snaps left while preserving original preTileBox.
    EXPECT_TRUE(m_floating->snapTarget(T, FLOATING_SNAP_UP));
    EXPECT_TRUE(Fullscreen::controller()->isFullscreen(w, FSMODE_MAXIMIZED));

    EXPECT_TRUE(m_floating->snapTarget(T, FLOATING_SNAP_LEFT));
    EXPECT_FALSE(Fullscreen::controller()->isFullscreen(w));
    EXPECT_EQ(T->position(), CBox(0, 0, 960, 1080));
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(T));
    EXPECT_EQ(m_floating->m_tiledTargets.at(T).preTileBox, CBox(300, 200, 500, 400));

    // Right moves straight to the right half without losing original preTileBox.
    EXPECT_TRUE(m_floating->snapTarget(T, FLOATING_SNAP_RIGHT));
    EXPECT_EQ(T->position(), CBox(960, 0, 960, 1080));
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(T));
    EXPECT_EQ(m_floating->m_tiledTargets.at(T).preTileBox, CBox(300, 200, 500, 400));

    // First Down restores from snapped half back to preTileBox; second Down minimizes.
    EXPECT_TRUE(m_floating->snapTarget(T, FLOATING_SNAP_DOWN));
    EXPECT_FALSE(m_floating->m_tiledTargets.contains(T));
    EXPECT_EQ(T->position(), CBox(300, 200, 500, 400));
    EXPECT_FALSE(w->isMinimized());

    EXPECT_TRUE(m_floating->snapTarget(T, FLOATING_SNAP_DOWN));
    EXPECT_TRUE(w->isMinimized());
}

TEST_F(FloatingEdgeTilingUnit, KeyboardSnapSwapsOppositeHalfAndLeavesThirdWindowIndependent) {
    auto       wLeft  = makeWindow({100, 120, 500, 400});
    auto       wRight = makeWindow({700, 160, 450, 380});
    const auto TL     = wLeft->layoutTarget();
    const auto TR     = wRight->layoutTarget();

    ASSERT_TRUE(m_floating->snapTarget(TL, FLOATING_SNAP_LEFT));
    ASSERT_TRUE(m_floating->snapTarget(TR, FLOATING_SNAP_RIGHT));
    EXPECT_EQ(TL->position(), CBox(0, 0, 960, 1080));
    EXPECT_EQ(TR->position(), CBox(960, 0, 960, 1080));

    // Resize split to 1200 / 720, then press Super+Right on the left window -> swaps sides and mirrors widths.
    EXPECT_EQ(m_floating->resizeDragBegan(TL, CORNER_RIGHT, {960, 540}, true), 1);
    EXPECT_TRUE(m_floating->resizeDragMoved(TL, {240, 0}, CORNER_RIGHT));
    m_floating->resizeDragEnded(TL);
    ASSERT_EQ(TL->position(), CBox(0, 0, 1200, 1080));
    ASSERT_EQ(TR->position(), CBox(1200, 0, 720, 1080));

    EXPECT_TRUE(m_floating->snapTarget(TL, FLOATING_SNAP_RIGHT));
    EXPECT_EQ(TL->position(), CBox(720, 0, 1200, 1080));
    EXPECT_EQ(TR->position(), CBox(0, 0, 720, 1080));
    EXPECT_EQ(m_floating->m_tiledTargets.at(TL).preTileBox, CBox(100, 120, 500, 400));
    EXPECT_EQ(m_floating->m_tiledTargets.at(TR).preTileBox, CBox(700, 160, 450, 380));

    // Swap back with Super+Left on TL -> returns to 1200 / 720.
    EXPECT_TRUE(m_floating->snapTarget(TL, FLOATING_SNAP_LEFT));
    EXPECT_EQ(TL->position(), CBox(0, 0, 1200, 1080));
    EXPECT_EQ(TR->position(), CBox(1200, 0, 720, 1080));

    // A 3rd un-snapped floating window snapping Left claims the Left half on top without moving the Right sibling.
    auto       wThird = makeWindow({400, 300, 500, 400});
    const auto T3     = wThird->layoutTarget();
    EXPECT_TRUE(m_floating->snapTarget(T3, FLOATING_SNAP_LEFT));
    EXPECT_EQ(T3->position(), CBox(0, 0, 960, 1080));
    EXPECT_EQ(TR->position(), CBox(1200, 0, 720, 1080));
}

TEST_F(FloatingEdgeTilingUnit, SwapRaisesPartnerAboveBuriedSibling) {
    auto       wA = makeWindow({100, 100, 500, 400});
    auto       wB = makeWindow({200, 100, 500, 400});
    auto       wC = makeWindow({300, 100, 500, 400});
    const auto TA = wA->layoutTarget();
    const auto TB = wB->layoutTarget();
    const auto TC = wC->layoutTarget();

    // CWindow::create registers windows in stacking order: A (bottom), B (middle), C (top).
    const auto& wins = Desktop::windowState()->windows();

    // A | B, then C snaps Right over B -> visually A | C.
    ASSERT_TRUE(m_floating->snapTarget(TA, FLOATING_SNAP_LEFT));
    ASSERT_TRUE(m_floating->snapTarget(TB, FLOATING_SNAP_RIGHT));
    ASSERT_TRUE(m_floating->snapTarget(TC, FLOATING_SNAP_RIGHT));

    // Swap C (Right) -> Left: C swaps with A, and A must be raised above buried B.
    ASSERT_TRUE(m_floating->snapTarget(TC, FLOATING_SNAP_LEFT));
    EXPECT_EQ(TC->position(), CBox(0, 0, 960, 1080));
    EXPECT_EQ(TA->position(), CBox(960, 0, 960, 1080));
    EXPECT_EQ(TB->position(), CBox(960, 0, 960, 1080));
    const auto posA = std::ranges::find(wins, wA) - wins.begin();
    const auto posB = std::ranges::find(wins, wB) - wins.begin();
    const auto posC = std::ranges::find(wins, wC) - wins.begin();
    EXPECT_GT(posA, posB);
    EXPECT_GT(posC, posA);

    // Next swap on C (Left -> Right) must keep swapping with A, not B.
    ASSERT_TRUE(m_floating->snapTarget(TC, FLOATING_SNAP_RIGHT));
    EXPECT_EQ(TC->position(), CBox(960, 0, 960, 1080));
    EXPECT_EQ(TA->position(), CBox(0, 0, 960, 1080));
    EXPECT_EQ(TB->position(), CBox(960, 0, 960, 1080));
}

TEST_F(FloatingEdgeTilingUnit, SnapOverMultipleMaximizedSplitsHighestZOrderOnly) {
    auto       wLow  = makeWindow({100, 100, 500, 400});
    auto       wHigh = makeWindow({200, 150, 600, 450});
    auto       wSnap = makeWindow({300, 200, 500, 400});
    const auto TLOW  = wLow->layoutTarget();
    const auto THIGH = wHigh->layoutTarget();
    const auto TSNAP = wSnap->layoutTarget();

    ASSERT_TRUE(m_floating->snapTarget(TLOW, FLOATING_SNAP_UP));
    ASSERT_TRUE(m_floating->snapTarget(THIGH, FLOATING_SNAP_UP));
    ASSERT_EQ(Fullscreen::controller()->getFullscreenModes(wLow).internal, FSMODE_MAXIMIZED);
    ASSERT_EQ(Fullscreen::controller()->getFullscreenModes(wHigh).internal, FSMODE_MAXIMIZED);

    // Stacking order puts wHigh above wLow; snapping wSnap Left must only un-maximize wHigh.
    ASSERT_TRUE(m_floating->snapTarget(TSNAP, FLOATING_SNAP_LEFT));
    EXPECT_EQ(TSNAP->position(), CBox(0, 0, 960, 1080));
    EXPECT_EQ(Fullscreen::controller()->getFullscreenModes(wHigh).internal, FSMODE_NONE);
    EXPECT_EQ(THIGH->position(), CBox(960, 0, 960, 1080));
    EXPECT_TRUE(m_floating->m_tiledTargets.contains(THIGH));

    // Lower maximized sibling must stay untouched and maximized.
    EXPECT_EQ(Fullscreen::controller()->getFullscreenModes(wLow).internal, FSMODE_MAXIMIZED);
    EXPECT_FALSE(m_floating->m_tiledTargets.contains(TLOW));
}

TEST_F(FloatingEdgeTilingUnit, SnapDownRestoresResizedTiledWindowWithoutMinimizing) {
    auto       w = makeWindow({300, 200, 500, 400});
    const auto T = w->layoutTarget();

    ASSERT_TRUE(m_floating->snapTarget(T, FLOATING_SNAP_LEFT));
    EXPECT_EQ(T->position(), CBox(0, 0, 960, 1080));
    ASSERT_TRUE(m_floating->m_tiledTargets.contains(T));

    // Manually resize past EDGE_TILE_MATCH_TOLERANCE while keeping the window in m_tiledTargets.
    m_floating->setTargetGeom({0, 0, 1100, 900}, T);
    T->warpPositionSize();

    // First Down must restore preTileBox and untile cleanly rather than minimizing.
    ASSERT_TRUE(m_floating->snapTarget(T, FLOATING_SNAP_DOWN));
    EXPECT_FALSE(w->isMinimized());
    EXPECT_FALSE(m_floating->m_tiledTargets.contains(T));
    EXPECT_EQ(T->position(), CBox(300, 200, 500, 400));

    // Second Down now minimizes as usual.
    ASSERT_TRUE(m_floating->snapTarget(T, FLOATING_SNAP_DOWN));
    EXPECT_TRUE(w->isMinimized());
}

TEST_F(FloatingEdgeTilingUnit, StaggeredMultiMonitorAllowsSnapOnExposedSegmentOnly) {
    m_monitor->m_size      = {1920, 1440};
    m_monitor->m_pixelSize = m_monitor->m_transformedSize = {1920, 1440};
    m_space->m_workArea                                   = {0, 0, 1920, 1440};
    m_space->m_floatingWorkArea                           = {0, 0, 1920, 1440};

    // Shorter monitor adjacent on the right covering y in [0, 1080).
    auto rightMon = makeMonitor("edge-mon-2", {1920, 0}, {1920, 1080});
    State::monitorState()->m_monitors.push_back(rightMon);

    auto       w = makeWindow({300, 200, 500, 400});
    const auto T = w->layoutTarget();

    // Shared seam segment (y = 540) must NOT trigger right-edge snap so drags cross monitors smoothly.
    EXPECT_FALSE(m_floating->evaluateEdgeZone(T, {1918, 540}).box.has_value());

    // Exposed right-edge segment below the shorter monitor (y = 1200) MUST still snap!
    auto exposedRight = m_floating->evaluateEdgeZone(T, {1918, 1200});
    ASSERT_TRUE(exposedRight.box.has_value());
    EXPECT_EQ(*exposedRight.box, CBox(960, 0, 960, 1440));

    // Bottom-right corner on the exposed segment snaps to bottom-right quarter.
    auto exposedCorner = m_floating->evaluateEdgeZone(T, {1918, 1420});
    ASSERT_TRUE(exposedCorner.box.has_value());
    EXPECT_EQ(*exposedCorner.box, CBox(960, 720, 960, 720));
}
