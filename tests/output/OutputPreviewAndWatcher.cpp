#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/monitor/MonitorRule.hpp>
#include <config/shared/monitor/MonitorRuleManager.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <output/OutputPreviewManager.hpp>
#include <state/MonitorState.hpp>

#include <gtest/gtest.h>
#include <hyprutils/utils/ScopeGuard.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <sys/timerfd.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace Monitor;
using namespace Config;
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

    void writeFileContents(const std::filesystem::path& path, const std::string& content) {
        std::ofstream out(path, std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        out << content;
        out.flush();
        out.close();
    }
}

class COutputPreviewAndWatcherTest : public ::testing::Test {
  protected:
    void SetUp() override {
        m_previousEventLoop    = std::move(EventLoop::mgr());
        m_previousBus          = std::move(Event::bus());
        m_previousMonitorState = std::move(State::monitorState());
        m_previousMonitorRules = std::move(Config::monitorRuleMgr());

        Event::bus()          = makeUnique<Event::CEventBus>();
        State::monitorState() = makeUnique<State::CMonitorStateTracker>();

        m_display.reset(wl_display_create());
        ASSERT_TRUE(m_display);
        m_wlLoop         = wl_display_get_event_loop(m_display.get());
        EventLoop::mgr() = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), m_wlLoop);
    }

    void TearDown() override {
        Config::monitorRuleMgr() = std::move(m_previousMonitorRules);
        EventLoop::mgr()         = std::move(m_previousEventLoop);
        State::monitorState()    = std::move(m_previousMonitorState);
        Event::bus()             = std::move(m_previousBus);
        m_wlLoop                 = nullptr;
        m_display.reset();
    }

    void dispatchIdle() {
        wl_event_loop_dispatch_idle(m_wlLoop);
    }

    bool timerFdArmed() {
        dispatchIdle();
        itimerspec spec{};
        if (timerfd_gettime(EventLoop::mgr()->timerFD(), &spec) != 0)
            return false;
        return spec.it_value.tv_sec > 0 || spec.it_value.tv_nsec > 0;
    }

    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
    wl_event_loop*                                             m_wlLoop = nullptr;

  private:
    UP<EventLoop::CEventLoopManager> m_previousEventLoop;
    UP<Event::CEventBus>             m_previousBus;
    UP<State::CMonitorStateTracker>  m_previousMonitorState;
    UP<Config::CMonitorRuleManager>  m_previousMonitorRules;
};

TEST_F(COutputPreviewAndWatcherTest, ConfirmBeforeDeadlineKeepsCandidateAndDisarmsTimer) {
    std::vector<std::vector<CMonitorRule>> applyLog;
    auto                                   now = Time::steadyNow();

    COutputPreviewManager                  mgr(
        [&](const std::vector<CMonitorRule>& rules) {
            applyLog.push_back(rules);
            return true;
        },
        []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; }, [&]() { return now; });

    const std::vector<CMonitorRule> candidate = {makeRule("DP-1", {2560, 1440}, 120.F)};
    const auto                      res       = mgr.beginPreview(candidate, 5000ms);
    ASSERT_TRUE(res.ok) << res.error;
    EXPECT_EQ(res.id, 1u);
    EXPECT_TRUE(mgr.active());
    EXPECT_EQ(applyLog.size(), 1u);
    EXPECT_EQ(applyLog[0][0].m_resolution, (Vector2D{2560, 1440}));
    EXPECT_TRUE(timerFdArmed());

    now += 1000ms;
    EXPECT_FALSE(mgr.confirmPreview(res.id + 1));
    EXPECT_TRUE(mgr.active());

    EXPECT_TRUE(mgr.confirmPreview(res.id));
    EXPECT_FALSE(mgr.active());
    EXPECT_EQ(applyLog.size(), 1u);
    EXPECT_FALSE(timerFdArmed());
}

TEST_F(COutputPreviewAndWatcherTest, CancelRollsBackToSavedSnapshot) {
    std::vector<std::vector<CMonitorRule>> applyLog;

    COutputPreviewManager                  mgr(
        [&](const std::vector<CMonitorRule>& rules) {
            applyLog.push_back(rules);
            return true;
        },
        []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; });

    const std::vector<CMonitorRule> candidate = {makeRule("DP-1", {3840, 2160}, 60.F)};
    const auto                      res       = mgr.beginPreview(candidate, 5000ms);
    ASSERT_TRUE(res.ok) << res.error;
    EXPECT_TRUE(mgr.active());
    EXPECT_EQ(applyLog.size(), 1u);

    EXPECT_FALSE(mgr.cancelPreview(999u));
    EXPECT_TRUE(mgr.active());

    EXPECT_TRUE(mgr.cancelPreview(res.id));
    EXPECT_FALSE(mgr.active());
    ASSERT_EQ(applyLog.size(), 2u);
    ASSERT_EQ(applyLog.back().size(), 1u);
    EXPECT_EQ(applyLog.back()[0].m_name, "DP-1");
    EXPECT_EQ(applyLog.back()[0].m_resolution, (Vector2D{1920, 1080}));
    EXPECT_FLOAT_EQ(applyLog.back()[0].m_refreshRate, 60.F);
    EXPECT_FALSE(applyLog.back()[0].m_disabled);
    EXPECT_FALSE(timerFdArmed());
}

TEST_F(COutputPreviewAndWatcherTest, TimeoutAutomaticallyRollsBack) {
    std::vector<std::vector<CMonitorRule>> applyLog;

    COutputPreviewManager                  mgr(
        [&](const std::vector<CMonitorRule>& rules) {
            applyLog.push_back(rules);
            return true;
        },
        []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; });

    const std::vector<CMonitorRule> candidate = {makeRule("DP-1", {2560, 1440}, 144.F)};
    const auto                      res       = mgr.beginPreview(candidate, 25ms);
    ASSERT_TRUE(res.ok) << res.error;
    EXPECT_TRUE(mgr.active());
    EXPECT_EQ(applyLog.size(), 1u);

    std::this_thread::sleep_for(35ms);
    EventLoop::mgr()->onTimerFire();

    EXPECT_FALSE(mgr.active());
    ASSERT_EQ(applyLog.size(), 2u);
    EXPECT_EQ(applyLog.back()[0].m_resolution, (Vector2D{1920, 1080}));
    EXPECT_FALSE(mgr.confirmPreview(res.id));
}

TEST_F(COutputPreviewAndWatcherTest, ConfirmAfterDeadlineRejectsAndRollsBack) {
    std::vector<std::vector<CMonitorRule>> applyLog;
    auto                                   now = Time::steadyNow();

    COutputPreviewManager                  mgr(
        [&](const std::vector<CMonitorRule>& rules) {
            applyLog.push_back(rules);
            return true;
        },
        []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; }, [&]() { return now; });

    const std::vector<CMonitorRule> candidate = {makeRule("DP-1", {2560, 1440}, 120.F)};
    const auto                      res       = mgr.beginPreview(candidate, 5000ms);
    ASSERT_TRUE(res.ok) << res.error;
    EXPECT_TRUE(mgr.active());
    EXPECT_EQ(applyLog.size(), 1u);

    // Simulate confirm arriving on the same loop turn as or after deadline expiry.
    now += 5000ms;
    EXPECT_FALSE(mgr.confirmPreview(res.id));
    EXPECT_FALSE(mgr.active());
    ASSERT_EQ(applyLog.size(), 2u);
    EXPECT_EQ(applyLog.back()[0].m_resolution, (Vector2D{1920, 1080}));
    EXPECT_FALSE(timerFdArmed());
}

TEST_F(COutputPreviewAndWatcherTest, RejectsAllDisabledProposal) {
    std::vector<std::vector<CMonitorRule>> applyLog;

    COutputPreviewManager                  mgr(
        [&](const std::vector<CMonitorRule>& rules) {
            applyLog.push_back(rules);
            return true;
        },
        []() {
            return std::vector<SOutputPreviewSnapshot>{
                makeSnapshot("DP-1", {1920, 1080}, 60.F, true),
                makeSnapshot("HDMI-A-1", {1920, 1080}, 60.F, true),
            };
        });

    const auto allOff = mgr.beginPreview({
        makeRule("DP-1", {1920, 1080}, 60.F, true),
        makeRule("HDMI-A-1", {1920, 1080}, 60.F, true),
    });
    EXPECT_FALSE(allOff.ok);
    EXPECT_EQ(allOff.id, 0u);
    EXPECT_FALSE(mgr.active());
    EXPECT_TRUE(applyLog.empty());

    const auto wildcardOff = mgr.beginPreview({makeRule("", {1920, 1080}, 60.F, true)});
    EXPECT_FALSE(wildcardOff.ok);
    EXPECT_FALSE(mgr.active());
    EXPECT_TRUE(applyLog.empty());

    // Disabling one while keeping the other enabled satisfies the invariant.
    const auto oneOn = mgr.beginPreview({
        makeRule("DP-1", {1920, 1080}, 60.F, true),
        makeRule("HDMI-A-1", {1920, 1080}, 60.F, false),
    });
    ASSERT_TRUE(oneOn.ok) << oneOn.error;
    EXPECT_TRUE(mgr.active());
    EXPECT_EQ(applyLog.size(), 1u);
    EXPECT_TRUE(mgr.cancelActivePreview());
    EXPECT_FALSE(mgr.active());
}

TEST_F(COutputPreviewAndWatcherTest, ApplyFailureRollsBackImmediately) {
    std::vector<std::vector<CMonitorRule>> applyLog;
    int                                    call = 0;

    COutputPreviewManager                  mgr(
        [&](const std::vector<CMonitorRule>& rules) {
            applyLog.push_back(rules);
            return ++call > 1;
        },
        []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; });

    const auto res = mgr.beginPreview({makeRule("DP-1", {3840, 2160}, 120.F)});
    EXPECT_FALSE(res.ok);
    EXPECT_FALSE(mgr.active());
    ASSERT_EQ(applyLog.size(), 2u);
    EXPECT_EQ(applyLog[1][0].m_resolution, (Vector2D{1920, 1080}));
    EXPECT_FALSE(timerFdArmed());
}

TEST_F(COutputPreviewAndWatcherTest, HotplugDuringActivePreviewRollsBackSnapshot) {
    std::vector<std::vector<CMonitorRule>> applyLog;

    COutputPreviewManager                  mgr(
        [&](const std::vector<CMonitorRule>& rules) {
            applyLog.push_back(rules);
            return true;
        },
        []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; });

    const auto res = mgr.beginPreview({makeRule("DP-1", {2560, 1440}, 120.F)}, 5000ms);
    ASSERT_TRUE(res.ok) << res.error;
    EXPECT_TRUE(mgr.active());
    EXPECT_EQ(applyLog.size(), 1u);
    EXPECT_TRUE(timerFdArmed());

    mgr.onMonitorTopologyChanged();
    EXPECT_FALSE(mgr.active());
    ASSERT_EQ(applyLog.size(), 2u);
    EXPECT_EQ(applyLog[1][0].m_resolution, (Vector2D{1920, 1080}));
    EXPECT_FALSE(mgr.confirmPreview(res.id));
    EXPECT_FALSE(timerFdArmed());

    // Bus-driven hotplug notification also rolls back cleanly.
    const auto res2 = mgr.beginPreview({makeRule("DP-1", {2560, 1440}, 120.F)}, 5000ms);
    ASSERT_TRUE(res2.ok) << res2.error;
    EXPECT_GT(res2.id, res.id);
    Event::bus()->m_events.monitor.destroyMon.emit(nullptr);
    EXPECT_FALSE(mgr.active());
    ASSERT_EQ(applyLog.size(), 4u);
    EXPECT_EQ(applyLog[3][0].m_resolution, (Vector2D{1920, 1080}));
    EXPECT_FALSE(timerFdArmed());
}

TEST_F(COutputPreviewAndWatcherTest, DestructorCancelsAndRemovesArmedTimer) {
    {
        COutputPreviewManager mgr([](const std::vector<CMonitorRule>&) { return true; },
                                  []() { return std::vector<SOutputPreviewSnapshot>{makeSnapshot("DP-1", {1920, 1080}, 60.F)}; });
        const auto            res = mgr.beginPreview({makeRule("DP-1", {2560, 1440}, 120.F)}, 5000ms);
        ASSERT_TRUE(res.ok);
        EXPECT_TRUE(timerFdArmed());
    }

    EXPECT_FALSE(timerFdArmed());
}

TEST_F(COutputPreviewAndWatcherTest, ConfigWatcherCoalescesRapidWritesAndMutatesWatchesSafely) {
    const auto      tmpDir = std::filesystem::temp_directory_path() / ("hyprlerp-watcher-test-" + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    ASSERT_FALSE(ec);
    const Hyprutils::Utils::CScopeGuard cleanupDir([&] {
        std::error_code rmEc;
        std::filesystem::remove_all(tmpDir, rmEc);
    });

    const auto                          fileA = tmpDir / "hyprland.lua";
    const auto                          fileB = tmpDir / "colors.lua";
    writeFileContents(fileA, "return { a = 1 }\n");
    writeFileContents(fileB, "return { b = 1 }\n");

    CConfigWatcher watcher;
    ASSERT_TRUE(watcher.getInotifyFD().isValid());
    watcher.setDebounceDelay(30ms);
    watcher.setWatchList({fileA.string(), fileB.string()});

    int         callbackCount = 0;
    std::string lastTriggered;
    watcher.setOnChange([&](const CConfigWatcher::SConfigWatchEvent& ev) {
        ++callbackCount;
        lastTriggered = ev.file;
        // Simulate ConfigManager::reload() rebuilding the watch list from inside the callback.
        watcher.setWatchList({fileA.string(), fileB.string()});
    });

    // Rapid burst of writes across both watched files.
    for (int i = 0; i < 4; ++i) {
        writeFileContents(fileA, "return { a = " + std::to_string(i + 2) + " }\n");
        writeFileContents(fileB, "return { b = " + std::to_string(i + 2) + " }\n");
        watcher.onInotifyEvent();
    }

    // Must not have fired synchronously during the burst.
    EXPECT_EQ(callbackCount, 0);
    EXPECT_TRUE(timerFdArmed());

    std::this_thread::sleep_for(45ms);
    EventLoop::mgr()->onTimerFire();

    EXPECT_EQ(callbackCount, 1);
    EXPECT_FALSE(lastTriggered.empty());
    EXPECT_FALSE(timerFdArmed());
}

TEST_F(COutputPreviewAndWatcherTest, ConfigWatcherHeadlessFallbackCoalescesBufferedEvents) {
    // Drop EventLoop::mgr() to test headless / unit-test fallback path.
    EventLoop::mgr().reset();

    const auto      tmpDir = std::filesystem::temp_directory_path() / ("hyprlerp-watcher-headless-" + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    ASSERT_FALSE(ec);
    const Hyprutils::Utils::CScopeGuard cleanupDir([&] {
        std::error_code rmEc;
        std::filesystem::remove_all(tmpDir, rmEc);
    });

    const auto                          fileA = tmpDir / "hyprland.lua";
    writeFileContents(fileA, "return { v = 1 }\n");

    CConfigWatcher watcher;
    ASSERT_TRUE(watcher.getInotifyFD().isValid());
    watcher.setWatchList({fileA.string()});

    int callbackCount = 0;
    watcher.setOnChange([&](const CConfigWatcher::SConfigWatchEvent&) {
        ++callbackCount;
        watcher.setWatchList({fileA.string()});
    });

    // Queue multiple events before reading once.
    writeFileContents(fileA, "return { v = 2 }\n");
    writeFileContents(fileA, "return { v = 3 }\n");
    writeFileContents(fileA, "return { v = 4 }\n");

    watcher.onInotifyEvent();
    EXPECT_EQ(callbackCount, 1);
}

TEST_F(COutputPreviewAndWatcherTest, MonitorRuleManagerDecoupledFromRenderPreChecks) {
    Config::monitorRuleMgr() = makeUnique<CMonitorRuleManager>();

    int  reloadedCount = 0;
    auto listener      = Config::monitorRuleMgr()->m_events.stateReloaded.listen([&] { ++reloadedCount; });

    Config::monitorRuleMgr()->scheduleReload();
    EXPECT_TRUE(Config::monitorRuleMgr()->reloadScheduled());

    // Emitting render.preChecks must not synchronously trigger ensureMonitorStatus().
    Event::bus()->m_events.render.preChecks.emit(nullptr);
    EXPECT_EQ(reloadedCount, 0);
    EXPECT_TRUE(Config::monitorRuleMgr()->reloadScheduled());

    // Idle dispatch outside render executes ensureMonitorStatus() once.
    dispatchIdle();
    EXPECT_EQ(reloadedCount, 1);
    EXPECT_FALSE(Config::monitorRuleMgr()->reloadScheduled());
}
