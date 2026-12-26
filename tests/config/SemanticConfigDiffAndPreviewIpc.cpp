#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/monitor/MonitorRule.hpp>
#include <config/shared/monitor/MonitorRuleManager.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <config/supplementary/jeremy/Jeremy.hpp>
#include <config/supplementary/propRefresher/PropRefresher.hpp>
#include <errorOverlay/Overlay.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s1/S1.hpp>
#include <keybinds/Manager.hpp>
#include <output/OutputPreviewManager.hpp>
#include <state/MonitorState.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace Config;
using namespace Monitor;
using namespace std::chrono_literals;

namespace {
    CMonitorRule makeRule(const std::string& name, Vector2D res, float hz, bool disabled = false, Vector2D offset = {0, 0}) {
        CMonitorRule rule;
        rule.m_name        = name;
        rule.m_resolution  = res;
        rule.m_refreshRate = hz;
        rule.m_disabled    = disabled;
        rule.m_offset      = offset;
        rule.m_scale       = 1.F;
        return rule;
    }

    SOutputPreviewSnapshot makeSnapshot(const std::string& name, Vector2D res, float hz, bool enabled = true, Vector2D pos = {0, 0}) {
        return SOutputPreviewSnapshot{
            .monitorName = name,
            .rule        = makeRule(name, res, hz, !enabled, pos),
            .enabled     = enabled,
            .position    = pos,
        };
    }

    class CSemanticConfigDiffTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_dir = std::filesystem::temp_directory_path() / std::format("hyprlerp-semantic-diff-{}", std::chrono::steady_clock::now().time_since_epoch().count());
            std::filesystem::create_directories(m_dir);
            m_cfgPath = m_dir / "hyprland.lua";

            m_prevCompositor  = std::move(Core::compositor());
            m_prevEventBus    = std::move(Event::bus());
            m_prevConfig      = std::move(Config::mgr());
            m_prevWatcher     = std::move(Config::watcher());
            m_prevAnimations  = std::move(Animation::mgr());
            m_prevAnimTree    = std::move(Config::animationTree());
            m_prevKeybinds    = std::move(Keybinds::mgr());
            m_prevOverlay     = std::move(ErrorOverlay::overlay());
            m_prevMonitorRule = std::move(Config::monitorRuleMgr());
            m_prevWsRule      = std::move(Config::workspaceRuleMgr());
            m_prevMonitorSt   = std::move(State::monitorState());
            m_prevRefresher   = std::move(Config::Supplementary::refresher());
            m_prevPreview     = std::move(Monitor::outputPreviewMgr());

            Event::bus()                       = makeUnique<Event::CEventBus>();
            Core::compositor()                 = makeUnique<Core::CCompositor>(true);
            Keybinds::mgr()                    = makeUnique<Keybinds::CKeybindManager>();
            Config::watcher()                  = makeUnique<Config::CConfigWatcher>();
            Animation::mgr()                   = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()            = makeUnique<Config::CAnimationTreeController>();
            ErrorOverlay::overlay()            = makeUnique<ErrorOverlay::COverlay>();
            State::monitorState()              = makeUnique<State::CMonitorStateTracker>();
            Config::monitorRuleMgr()           = makeUnique<Config::CMonitorRuleManager>();
            Config::workspaceRuleMgr()         = makeUnique<Config::CWorkspaceRuleManager>();
            Config::Supplementary::refresher() = makeUnique<Config::Supplementary::CPropRefresher>();
        }

        void TearDown() override {
            Monitor::outputPreviewMgr().reset();
            ErrorOverlay::overlay().reset();
            Config::mgr().reset();
            Config::Supplementary::refresher().reset();
            Config::workspaceRuleMgr().reset();
            Config::monitorRuleMgr().reset();
            State::monitorState().reset();
            Keybinds::mgr().reset();
            Animation::mgr().reset();
            Config::animationTree().reset();
            Config::watcher().reset();
            Core::compositor().reset();
            Event::bus().reset();

            Monitor::outputPreviewMgr()        = std::move(m_prevPreview);
            Config::Supplementary::refresher() = std::move(m_prevRefresher);
            State::monitorState()              = std::move(m_prevMonitorSt);
            Config::workspaceRuleMgr()         = std::move(m_prevWsRule);
            Config::monitorRuleMgr()           = std::move(m_prevMonitorRule);
            ErrorOverlay::overlay()            = std::move(m_prevOverlay);
            Keybinds::mgr()                    = std::move(m_prevKeybinds);
            Animation::mgr()                   = std::move(m_prevAnimations);
            Config::animationTree()            = std::move(m_prevAnimTree);
            Config::mgr()                      = std::move(m_prevConfig);
            Config::watcher()                  = std::move(m_prevWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            Core::compositor() = std::move(m_prevCompositor);
            Event::bus()       = std::move(m_prevEventBus);
            Config::Supplementary::Jeremy::flushCachedCfgPath();

            std::error_code ec;
            std::filesystem::remove_all(m_dir, ec);
        }

        void writeConfig(const std::string& content) {
            std::ofstream ofs(m_cfgPath, std::ios::trunc);
            ASSERT_TRUE(ofs.is_open());
            ofs << content;
            ofs.flush();
            ofs.close();
        }

        void initConfig(const std::string& content) {
            writeConfig(content);
            Core::compositor()->m_explicitConfigPath = m_cfgPath.string();
            Config::Supplementary::Jeremy::flushCachedCfgPath();
            Config::mgr() = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Config::mgr()->init();
            ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        }

        std::filesystem::path                     m_dir;
        std::filesystem::path                     m_cfgPath;

        UP<Core::CCompositor>                     m_prevCompositor;
        UP<Event::CEventBus>                      m_prevEventBus;
        UP<Config::IConfigManager>                m_prevConfig;
        UP<Config::CConfigWatcher>                m_prevWatcher;
        UP<Animation::CHyprAnimationManager>      m_prevAnimations;
        UP<Config::CAnimationTreeController>      m_prevAnimTree;
        UP<Keybinds::CKeybindManager>             m_prevKeybinds;
        UP<ErrorOverlay::COverlay>                m_prevOverlay;
        UP<Config::CMonitorRuleManager>           m_prevMonitorRule;
        UP<Config::CWorkspaceRuleManager>         m_prevWsRule;
        UP<State::CMonitorStateTracker>           m_prevMonitorSt;
        UP<Config::Supplementary::CPropRefresher> m_prevRefresher;
        UP<Monitor::COutputPreviewManager>        m_prevPreview;
    };

    class COutputPreviewIpcTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            m_dir = std::filesystem::temp_directory_path() / std::format("hyprlerp-preview-ipc-{}", std::chrono::steady_clock::now().time_since_epoch().count());
            std::filesystem::create_directories(m_dir);

            m_prevCompositor  = std::move(Core::compositor());
            m_prevEventLoop   = std::move(EventLoop::mgr());
            m_prevBus         = std::move(Event::bus());
            m_prevMonitorSt   = std::move(State::monitorState());
            m_prevMonitorRule = std::move(Config::monitorRuleMgr());
            m_prevPreview     = std::move(Monitor::outputPreviewMgr());

            Event::bus()                       = makeUnique<Event::CEventBus>();
            State::monitorState()              = makeUnique<State::CMonitorStateTracker>();
            Config::monitorRuleMgr()           = makeUnique<Config::CMonitorRuleManager>();
            Core::compositor()                 = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay    = m_display.get();
            Core::compositor()->m_wlEventLoop  = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_instancePath = m_dir.string();
            EventLoop::mgr()                   = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);

            m_now                       = Time::steadyNow();
            Monitor::outputPreviewMgr() = makeUnique<COutputPreviewManager>(
                [this](const std::vector<CMonitorRule>& rules) {
                    m_applyLog.push_back(rules);
                    return true;
                },
                []() {
                    return std::vector<SOutputPreviewSnapshot>{
                        makeSnapshot("DP-1", {1920, 1080}, 60.F, true, {0, 0}),
                        makeSnapshot("HDMI-A-1", {1920, 1080}, 60.F, true, {1920, 0}),
                    };
                },
                [this]() { return m_now; });
        }

        void TearDown() override {
            Monitor::outputPreviewMgr().reset();
            Config::monitorRuleMgr().reset();
            EventLoop::mgr().reset();
            Core::compositor().reset();
            State::monitorState().reset();
            Event::bus().reset();
            m_display.reset();

            Monitor::outputPreviewMgr() = std::move(m_prevPreview);
            Config::monitorRuleMgr()    = std::move(m_prevMonitorRule);
            State::monitorState()       = std::move(m_prevMonitorSt);
            EventLoop::mgr()            = std::move(m_prevEventLoop);
            Core::compositor()          = std::move(m_prevCompositor);
            Event::bus()                = std::move(m_prevBus);

            std::error_code ec;
            std::filesystem::remove_all(m_dir, ec);
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        std::filesystem::path                                      m_dir;
        Time::steady_tp                                            m_now{};
        std::vector<std::vector<CMonitorRule>>                     m_applyLog;

        UP<Core::CCompositor>                                      m_prevCompositor;
        UP<EventLoop::CEventLoopManager>                           m_prevEventLoop;
        UP<Event::CEventBus>                                       m_prevBus;
        UP<State::CMonitorStateTracker>                            m_prevMonitorSt;
        UP<Config::CMonitorRuleManager>                            m_prevMonitorRule;
        UP<Monitor::COutputPreviewManager>                         m_prevPreview;
    };

    TEST_F(CSemanticConfigDiffTest, InitialLoadSetsAllAndIdenticalReloadYieldsNone) {
        const std::string cfg = R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.config({
    decoration = {
        rounding = 8,
        blur = { size = 8, passes = 2 },
    },
    input = { sensitivity = 0.0 },
})
)";

        initConfig(cfg);
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_ALL);
        Config::monitorRuleMgr()->ensureMonitorStatus();
        ASSERT_FALSE(Config::monitorRuleMgr()->reloadScheduled());

        int  reloadedCount        = 0;
        int  monitorReloadedCount = 0;
        auto reloadListener       = Event::bus()->m_events.config.reloaded.listen([&] { ++reloadedCount; });
        auto monListener          = Config::monitorRuleMgr()->m_events.stateReloaded.listen([&] { ++monitorReloadedCount; });

        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_NONE);
        EXPECT_EQ(reloadedCount, 1);
        EXPECT_EQ(monitorReloadedCount, 0);
        EXPECT_FALSE(Config::monitorRuleMgr()->reloadScheduled());
    }

    TEST_F(CSemanticConfigDiffTest, BlurAndDecorationChangesAvoidMonitorInputAndXWaylandFlags) {
        initConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.config({
    decoration = {
        rounding = 6,
        blur = { size = 8 },
    },
    input = { sensitivity = 0.0 },
    xwayland = { enabled = true },
})
)");

        int  reloadedCount        = 0;
        int  monitorReloadedCount = 0;
        auto reloadListener       = Event::bus()->m_events.config.reloaded.listen([&] { ++reloadedCount; });
        auto monListener          = Config::monitorRuleMgr()->m_events.stateReloaded.listen([&] { ++monitorReloadedCount; });

        // Blur-only change sets CONFIG_CHANGE_BLUR and skips monitor reload.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.config({
    decoration = {
        rounding = 6,
        blur = { size = 14 },
    },
    input = { sensitivity = 0.0 },
    xwayland = { enabled = true },
})
)");
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_BLUR);
        EXPECT_EQ(Config::mgr()->lastChangeMask() & (CONFIG_CHANGE_MONITORS | CONFIG_CHANGE_INPUT | CONFIG_CHANGE_XWAYLAND), 0u);
        EXPECT_EQ(monitorReloadedCount, 0);
        EXPECT_EQ(reloadedCount, 1);

        // Decoration-only change sets CONFIG_CHANGE_DECORATION only.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.config({
    decoration = {
        rounding = 12,
        blur = { size = 14 },
    },
    input = { sensitivity = 0.0 },
    xwayland = { enabled = true },
})
)");
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_DECORATION);
        EXPECT_EQ(Config::mgr()->lastChangeMask() & (CONFIG_CHANGE_MONITORS | CONFIG_CHANGE_INPUT | CONFIG_CHANGE_XWAYLAND | CONFIG_CHANGE_BLUR), 0u);
        EXPECT_EQ(monitorReloadedCount, 0);
        EXPECT_EQ(reloadedCount, 2);
    }

    TEST_F(CSemanticConfigDiffTest, InputOnlyAndMonitorAndOtherDomainsClassifyCleanly) {
        initConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.config({
    general = { gaps_in = 5 },
    animations = { enabled = true },
    input = { sensitivity = 0.0 },
    xwayland = { enabled = true },
    misc = { vrr = 0 },
})
)");

        int  monitorReloadedCount = 0;
        auto monListener          = Config::monitorRuleMgr()->m_events.stateReloaded.listen([&] { ++monitorReloadedCount; });

        // Input-only change sets CONFIG_CHANGE_INPUT exclusively.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.config({
    general = { gaps_in = 5 },
    animations = { enabled = true },
    input = { sensitivity = 0.45 },
    xwayland = { enabled = true },
    misc = { vrr = 0 },
})
)");
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_INPUT);
        EXPECT_EQ(monitorReloadedCount, 0);

        // Monitor rule change sets CONFIG_CHANGE_MONITORS and triggers monitor reload.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "2560x1440@120", position = "0x0", scale = "1" })
hl.config({
    general = { gaps_in = 5 },
    animations = { enabled = true },
    input = { sensitivity = 0.45 },
    xwayland = { enabled = true },
    misc = { vrr = 0 },
})
)");
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_MONITORS);
        EXPECT_EQ(monitorReloadedCount, 1);

        // misc.vrr change also sets CONFIG_CHANGE_MONITORS.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "2560x1440@120", position = "0x0", scale = "1" })
hl.config({
    general = { gaps_in = 5 },
    animations = { enabled = true },
    input = { sensitivity = 0.45 },
    xwayland = { enabled = true },
    misc = { vrr = 1 },
})
)");
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_MONITORS);
        EXPECT_EQ(monitorReloadedCount, 2);

        // Layout-only change.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "2560x1440@120", position = "0x0", scale = "1" })
hl.config({
    general = { gaps_in = 12 },
    animations = { enabled = true },
    input = { sensitivity = 0.45 },
    xwayland = { enabled = true },
    misc = { vrr = 1 },
})
)");
        Config::mgr()->reload();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_LAYOUT);
        EXPECT_EQ(monitorReloadedCount, 2);

        // XWayland-only change.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "2560x1440@120", position = "0x0", scale = "1" })
hl.config({
    general = { gaps_in = 12 },
    animations = { enabled = true },
    input = { sensitivity = 0.45 },
    xwayland = { enabled = false },
    misc = { vrr = 1 },
})
)");
        Config::mgr()->reload();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_XWAYLAND);

        // Animations-only change.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "2560x1440@120", position = "0x0", scale = "1" })
hl.config({
    general = { gaps_in = 12 },
    animations = { enabled = false },
    input = { sensitivity = 0.45 },
    xwayland = { enabled = false },
    misc = { vrr = 1 },
})
)");
        Config::mgr()->reload();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_ANIMATIONS);
    }

    TEST_F(COutputPreviewIpcTest, PreviewStatusAndConfirmRoundtrip) {
        IPC::Socket1::CSocket1 sock1;

        const auto             idleStatus = sock1.invoke("outputpreviewstatus");
        EXPECT_NE(idleStatus.find("active: no"), std::string::npos);
        EXPECT_NE(idleStatus.find("id: 0"), std::string::npos);
        EXPECT_NE(idleStatus.find("remaining_ms: 0"), std::string::npos);

        const auto idleJson = sock1.invoke("j/outputpreviewstatus");
        EXPECT_NE(idleJson.find("\"active\": false"), std::string::npos);
        EXPECT_NE(idleJson.find("\"id\": 0"), std::string::npos);
        EXPECT_NE(idleJson.find("\"remainingMs\": 0"), std::string::npos);

        const auto beginReply = sock1.invoke("previewoutputs 5000 DP-1,2560x1440@120,0x0,1;HDMI-A-1,1920x1080@60,2560x0,1");
        ASSERT_EQ(beginReply, "ok 1");
        ASSERT_EQ(m_applyLog.size(), 1u);
        ASSERT_EQ(m_applyLog[0].size(), 2u);
        EXPECT_EQ(m_applyLog[0][0].m_name, "DP-1");
        EXPECT_EQ(m_applyLog[0][0].m_resolution, (Vector2D{2560, 1440}));
        EXPECT_FLOAT_EQ(m_applyLog[0][0].m_refreshRate, 120.F);
        EXPECT_EQ(m_applyLog[0][1].m_name, "HDMI-A-1");
        EXPECT_EQ(m_applyLog[0][1].m_offset, (Vector2D{2560, 0}));

        m_now += 1200ms;

        const auto activeStatus = sock1.invoke("outputpreviewstatus");
        EXPECT_NE(activeStatus.find("active: yes"), std::string::npos);
        EXPECT_NE(activeStatus.find("id: 1"), std::string::npos);
        EXPECT_NE(activeStatus.find("remaining_ms: 3800"), std::string::npos);

        const auto activeJson = sock1.invoke("j/outputpreviewstatus");
        EXPECT_NE(activeJson.find("\"active\": true"), std::string::npos);
        EXPECT_NE(activeJson.find("\"id\": 1"), std::string::npos);
        EXPECT_NE(activeJson.find("\"remainingMs\": 3800"), std::string::npos);

        // Wrong ID does not confirm or cancel.
        EXPECT_NE(sock1.invoke("confirmoutputs 999"), "ok");
        EXPECT_TRUE(Monitor::outputPreviewMgr()->active());

        // Matching ID confirms cleanly without rollback.
        EXPECT_EQ(sock1.invoke("confirmoutputs 1"), "ok");
        EXPECT_FALSE(Monitor::outputPreviewMgr()->active());
        EXPECT_EQ(m_applyLog.size(), 1u);

        // Re-confirming already confirmed ID fails.
        EXPECT_NE(sock1.invoke("confirmoutputs 1"), "ok");
    }

    TEST_F(COutputPreviewIpcTest, CancelWithAndWithoutIdRollsBack) {
        IPC::Socket1::CSocket1 sock1;

        ASSERT_EQ(sock1.invoke("previewoutputs 5000 DP-1,3840x2160@60,0x0,1.5"), "ok 1");
        EXPECT_EQ(m_applyLog.size(), 1u);

        // Mismatched ID fails and leaves preview active.
        EXPECT_NE(sock1.invoke("canceloutputs 42"), "ok");
        EXPECT_TRUE(Monitor::outputPreviewMgr()->active());

        // Matching ID cancels and rolls back.
        EXPECT_EQ(sock1.invoke("canceloutputs 1"), "ok");
        EXPECT_FALSE(Monitor::outputPreviewMgr()->active());
        ASSERT_EQ(m_applyLog.size(), 2u);
        EXPECT_EQ(m_applyLog.back()[0].m_resolution, (Vector2D{1920, 1080}));

        // Key-value syntax plus argumentless canceloutputs.
        ASSERT_EQ(sock1.invoke("previewoutputs 5000 output=DP-1,mode=2560x1440@144,position=0x0,scale=1"), "ok 2");
        EXPECT_EQ(m_applyLog.size(), 3u);
        EXPECT_EQ(sock1.invoke("canceloutputs"), "ok");
        EXPECT_FALSE(Monitor::outputPreviewMgr()->active());
        EXPECT_EQ(m_applyLog.size(), 4u);

        // Cancelling when inactive returns an error.
        EXPECT_NE(sock1.invoke("canceloutputs"), "ok");
    }

    TEST_F(COutputPreviewIpcTest, RejectsAllDisabledAndInvalidArguments) {
        IPC::Socket1::CSocket1 sock1;

        const auto             allOff = sock1.invoke("previewoutputs 5000 DP-1,disable;HDMI-A-1,disable");
        EXPECT_NE(allOff.find("at least one display"), std::string::npos);
        EXPECT_FALSE(Monitor::outputPreviewMgr()->active());
        EXPECT_TRUE(m_applyLog.empty());

        const auto wildcardOff = sock1.invoke("previewoutputs 5000 ,disable");
        EXPECT_NE(wildcardOff.find("at least one display"), std::string::npos);
        EXPECT_TRUE(m_applyLog.empty());

        EXPECT_NE(sock1.invoke("previewoutputs"), "ok");
        EXPECT_NE(sock1.invoke("previewoutputs 5000"), "ok");
        EXPECT_NE(sock1.invoke("previewoutputs notanumber DP-1,1920x1080@60,0x0,1"), "ok");
        EXPECT_NE(sock1.invoke("previewoutputs 0 DP-1,1920x1080@60,0x0,1"), "ok");
        EXPECT_NE(sock1.invoke("previewoutputs 5000 DP-1,notamode"), "ok");
        EXPECT_NE(sock1.invoke("confirmoutputs"), "ok");
        EXPECT_NE(sock1.invoke("confirmoutputs 0"), "ok");
        EXPECT_NE(sock1.invoke("confirmoutputs abc"), "ok");
        EXPECT_TRUE(m_applyLog.empty());
    }

    TEST_F(CSemanticConfigDiffTest, LuaOutputPreviewBindingsRoundtrip) {
        std::vector<std::vector<CMonitorRule>> applyLog;
        auto                                   now = Time::steadyNow();
        Monitor::outputPreviewMgr()                = makeUnique<COutputPreviewManager>(
            [&](const std::vector<CMonitorRule>& rules) {
                applyLog.push_back(rules);
                return true;
            },
            []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; }, [&]() { return now; });

        initConfig("");

        auto* const LUA = dc<Config::Lua::CConfigManager*>(Config::mgr().get());
        ASSERT_NE(LUA, nullptr);

        const auto beginOut = LUA->eval(R"(
local r = hl.output_preview.begin({
    { output = "DP-1", mode = "2560x1440@120", position = "0x0", scale = 1 },
}, 5000)
local st = hl.output_preview.status()
return tostring(r.ok) .. ":" .. tostring(r.id) .. ":" .. tostring(st.active) .. ":" .. tostring(st.remaining_ms)
)",
                                        true);
        ASSERT_TRUE(beginOut.has_value());
        EXPECT_EQ(*beginOut, "true:1:true:5000");
        ASSERT_EQ(applyLog.size(), 1u);
        EXPECT_EQ(applyLog[0][0].m_resolution, (Vector2D{2560, 1440}));

        const auto cancelOut = LUA->eval("return tostring(hl.output_preview.cancel(1)) .. ':' .. tostring(hl.output_preview.status().active)", true);
        ASSERT_TRUE(cancelOut.has_value());
        EXPECT_EQ(*cancelOut, "true:false");
        EXPECT_EQ(applyLog.size(), 2u);

        const auto confirmOut = LUA->eval(R"(
local r = hl.output_preview.begin("DP-1,3840x2160@60,0x0,1.5", 4000)
return tostring(r.ok) .. ":" .. tostring(hl.output_preview.confirm(r.id)) .. ":" .. tostring(hl.output_preview.status().active)
)",
                                          true);
        ASSERT_TRUE(confirmOut.has_value());
        EXPECT_EQ(*confirmOut, "true:true:false");
        EXPECT_EQ(applyLog.size(), 3u);
    }

    TEST_F(CSemanticConfigDiffTest, RuleReloadDiffRemovesLastRuleAndGuardsNonDynamicRefreshBits) {
        const std::string fullCfg = R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.device({ name = "test-mouse", sensitivity = 0.25 })
hl.workspace_rule({ workspace = "1", monitor = "DP-1", persistent = true })
hl.window_rule({ name = "term-opacity", match = { class = "^foot$" }, opacity = 0.9 })
hl.layer_rule({ name = "bar-blur", match = { namespace = "^waybar$" }, blur = true })
hl.curve("mycurve", { type = "bezier", points = { { 0.1, 0.2 }, { 0.3, 0.4 } } })
)";

        initConfig(fullCfg);
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_ALL);

        // Identical reload must yield CONFIG_CHANGE_NONE and must not schedule monitor/input/window/rule refreshes.
        Config::Supplementary::refresher() = makeUnique<Config::Supplementary::CPropRefresher>();
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_NONE);
        EXPECT_EQ(Config::Supplementary::refresher()->pendingRefreshBits(), Config::Supplementary::REFRESH_CONFIG_WATCHER);

        // Removing the last window rule sets CONFIG_CHANGE_DECORATION | CONFIG_CHANGE_LAYOUT and schedules REFRESH_WINDOW_STATES.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.device({ name = "test-mouse", sensitivity = 0.25 })
hl.workspace_rule({ workspace = "1", monitor = "DP-1", persistent = true })
hl.layer_rule({ name = "bar-blur", match = { namespace = "^waybar$" }, blur = true })
hl.curve("mycurve", { type = "bezier", points = { { 0.1, 0.2 }, { 0.3, 0.4 } } })
)");
        Config::Supplementary::refresher() = makeUnique<Config::Supplementary::CPropRefresher>();
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_DECORATION | CONFIG_CHANGE_LAYOUT);
        EXPECT_NE(Config::Supplementary::refresher()->pendingRefreshBits() & Config::Supplementary::REFRESH_WINDOW_STATES, 0u);

        // Removing the last layer rule sets CONFIG_CHANGE_DECORATION and schedules REFRESH_WINDOW_STATES.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.device({ name = "test-mouse", sensitivity = 0.25 })
hl.workspace_rule({ workspace = "1", monitor = "DP-1", persistent = true })
hl.curve("mycurve", { type = "bezier", points = { { 0.1, 0.2 }, { 0.3, 0.4 } } })
)");
        Config::Supplementary::refresher() = makeUnique<Config::Supplementary::CPropRefresher>();
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_DECORATION);
        EXPECT_NE(Config::Supplementary::refresher()->pendingRefreshBits() & Config::Supplementary::REFRESH_WINDOW_STATES, 0u);

        // Removing workspace rule sets BOTH CONFIG_CHANGE_MONITORS and CONFIG_CHANGE_LAYOUT and schedules REFRESH_MONITOR_STATES.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.device({ name = "test-mouse", sensitivity = 0.25 })
hl.curve("mycurve", { type = "bezier", points = { { 0.1, 0.2 }, { 0.3, 0.4 } } })
)");
        Config::Supplementary::refresher() = makeUnique<Config::Supplementary::CPropRefresher>();
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_MONITORS | CONFIG_CHANGE_LAYOUT);
        EXPECT_NE(Config::Supplementary::refresher()->pendingRefreshBits() & Config::Supplementary::REFRESH_MONITOR_STATES, 0u);

        // Changing a bezier curve sets CONFIG_CHANGE_ANIMATIONS.
        writeConfig(R"(
hl.monitor({ output = "DP-1", mode = "1920x1080@60", position = "0x0", scale = "1" })
hl.device({ name = "test-mouse", sensitivity = 0.25 })
hl.curve("mycurve", { type = "bezier", points = { { 0.2, 0.8 }, { 0.4, 1.0 } } })
)");
        Config::Supplementary::refresher() = makeUnique<Config::Supplementary::CPropRefresher>();
        Config::mgr()->reload();
        ASSERT_TRUE(Config::mgr()->configVerifPassed()) << Config::mgr()->verify();
        EXPECT_EQ(Config::mgr()->lastChangeMask(), CONFIG_CHANGE_ANIMATIONS);
    }

    TEST_F(COutputPreviewIpcTest, PreviewTimeoutCapAndReentrancyGuard) {
        IPC::Socket1::CSocket1 sock1;

        // Direct manager call caps huge timeout cleanly without signed int64 overflow.
        const auto directRes = Monitor::outputPreviewMgr()->beginPreview({makeRule("DP-1", {2560, 1440}, 60.F)}, std::chrono::milliseconds::max());
        ASSERT_TRUE(directRes.ok);
        EXPECT_EQ(Monitor::outputPreviewMgr()->remainingMs(), COutputPreviewManager::MAX_PREVIEW_TIMEOUT.count());
        ASSERT_TRUE(Monitor::outputPreviewMgr()->cancelPreview(directRes.id));

        // IPC previewoutputs caps huge timeout to MAX_PREVIEW_TIMEOUT (300000 ms).
        const auto ipcReply = sock1.invoke("previewoutputs 999999999 DP-1,2560x1440@60,0x0,1");
        ASSERT_EQ(ipcReply, "ok 2");
        EXPECT_EQ(Monitor::outputPreviewMgr()->remainingMs(), COutputPreviewManager::MAX_PREVIEW_TIMEOUT.count());
        ASSERT_EQ(sock1.invoke("canceloutputs 2"), "ok");

        // Re-entrant beginPreview() from inside applyFn is rejected cleanly.
        bool                   reentrantCalled = false;
        bool                   reentrantOk     = true;
        COutputPreviewManager* reentrantMgrPtr = nullptr;
        auto                   reentrantMgr    = makeUnique<COutputPreviewManager>(
            [&](const std::vector<CMonitorRule>&) {
                if (!reentrantCalled) {
                    reentrantCalled   = true;
                    const auto nested = reentrantMgrPtr->beginPreview({makeRule("DP-1", {1920, 1080}, 60.F)}, 5000ms);
                    reentrantOk       = nested.ok;
                }
                return true;
            },
            []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; }, [this]() { return m_now; });
        reentrantMgrPtr = reentrantMgr.get();

        const auto outer = reentrantMgr->beginPreview({makeRule("DP-1", {2560, 1440}, 60.F)}, 5000ms);
        EXPECT_TRUE(outer.ok);
        EXPECT_TRUE(reentrantCalled);
        EXPECT_FALSE(reentrantOk);
    }

    TEST_F(CSemanticConfigDiffTest, LuaOutputPreviewHandlesFloatsAndCapsTimeout) {
        auto now = Time::steadyNow();
        Monitor::outputPreviewMgr() =
            makeUnique<COutputPreviewManager>([](const std::vector<CMonitorRule>&) { return true; },
                                              []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; }, [&]() { return now; });

        initConfig("");
        auto* const LUA = dc<Config::Lua::CConfigManager*>(Config::mgr().get());
        ASSERT_NE(LUA, nullptr);

        // Non-integral positive float timeout rounds cleanly instead of coercing to 0.
        const auto floatOut = LUA->eval(R"(
local r = hl.output_preview.begin("DP-1,2560x1440@60,0x0,1", 1500.6)
local rem = hl.output_preview.status().remaining_ms
local badConfirm = hl.output_preview.confirm(1.5)
local okConfirm = hl.output_preview.confirm(1.0)
return tostring(r.ok) .. ":" .. tostring(rem) .. ":" .. tostring(badConfirm) .. ":" .. tostring(okConfirm)
)",
                                        true);
        ASSERT_TRUE(floatOut.has_value());
        EXPECT_EQ(*floatOut, "true:1501:false:true");

        // Huge timeout is capped to MAX_PREVIEW_TIMEOUT (300000 ms), and non-finite values are rejected.
        const auto capOut = LUA->eval(R"(
local infRes = hl.output_preview.begin("DP-1,2560x1440@60,0x0,1", 1/0)
local nanRes = hl.output_preview.begin("DP-1,2560x1440@60,0x0,1", 0/0)
local bigRes = hl.output_preview.begin("DP-1,2560x1440@60,0x0,1", 999999999)
local rem = hl.output_preview.status().remaining_ms
local badCancel = hl.output_preview.cancel(2.5)
local okCancel = hl.output_preview.cancel(2.0)
return tostring(infRes.ok) .. ":" .. tostring(nanRes.ok) .. ":" .. tostring(bigRes.ok) .. ":" .. tostring(rem) .. ":" .. tostring(badCancel) .. ":" .. tostring(okCancel)
)",
                                      true);
        ASSERT_TRUE(capOut.has_value());
        EXPECT_EQ(*capOut, "false:false:true:300000:false:true");
    }
}
