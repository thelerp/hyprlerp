#include "../../Log.hpp"
#include "../../hyprctlCompat.hpp"
#include "../shared.hpp"
#include "build.hpp"
#include "tests.hpp"

#include <chrono>
#include <format>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

#include <hyprutils/os/Process.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

using namespace Hyprutils::OS;
using namespace Hyprutils::Utils;

static bool sendToplevelRequest(const std::string& appID, const std::string& action) {
    CProcess process(std::format("{}/wlr-foreign-toplevel", binaryDir), {appID, action});
    process.addEnv("WAYLAND_DISPLAY", WLDISPLAY);

    if (!process.runSync()) {
        NLog::log("{}Failed to run wlr-foreign-toplevel helper", Colors::RED);
        return false;
    }

    if (process.exitCode() == 0)
        return true;

    NLog::log("{}wlr-foreign-toplevel helper failed with exit code {}", Colors::RED, process.exitCode());
    return false;
}

TEST_CASE(wlrForeignToplevelMinimizeEvents) {
    constexpr auto APP_ID = "hyprtester-wlr-minimize";

    CScopeGuard    guard = {[&]() {
        getFromSocket("/eval do if _G.hyprtester_minimize_subscription then _G.hyprtester_minimize_subscription:remove() end; "
                      "_G.hyprtester_minimize_subscription = nil; _G.hyprtester_minimize_events = nil end");
        Tests::killAllWindows();
    }};

    OK(getFromSocket("/eval do _G.hyprtester_minimize_events = {}; _G.hyprtester_minimize_subscription = hl.on('window.minimize', function(window, state) "
                     "table.insert(_G.hyprtester_minimize_events, window.pid .. ':' .. tostring(state)) end) end"));

    auto kitty = Tests::spawnKitty(APP_ID);
    if (!kitty)
        FAIL_TEST("Could not spawn kitty with class: {}", APP_ID);

    ASSERT(getFromSocket("/repl return #_G.hyprtester_minimize_events"), "0");

    ASSERT(sendToplevelRequest(APP_ID, "minimize"), true);
    ASSERT(getFromSocket("/repl return table.concat(_G.hyprtester_minimize_events, ',')"), std::format("{}:true", kitty->pid()));

    ASSERT(sendToplevelRequest(APP_ID, "restore"), true);
    ASSERT(getFromSocket("/repl return table.concat(_G.hyprtester_minimize_events, ',')"), std::format("{}:true,{}:false", kitty->pid(), kitty->pid()));
}

// the first monitor: "NAME (ID n):" then "WxH@RATE at XxY"
struct SMon {
    int x = 0, y = 0, w = 0, h = 0;
};

static SMon firstMonitor() {
    const auto MON = getFromSocket("/monitors");
    const auto AT  = MON.find(" at ");
    SMon       m;
    char       c;
    std::istringstream(MON.substr(AT + 4)) >> m.x >> c >> m.y;
    std::istringstream(MON.substr(MON.find('\n') + 1)) >> m.w >> c >> m.h;
    return m;
}

static constexpr auto RECT_APP_ID = "hyprtester-wlr-rect";

static void           rectCaseSetup() {
    // animations on, but only minimize animates: the dock window's own position must be settled when it is read
    getFromSocket("/eval hl.config({ animations = { enabled = true } })");
    getFromSocket("/eval hl.animation({ leaf = 'windowsIn', enabled = false })");
    getFromSocket("/eval hl.animation({ leaf = 'windowsMove', enabled = false })");
    getFromSocket("/eval hl.animation({ leaf = 'fadeIn', enabled = false })");
    getFromSocket("/eval hl.animation({ leaf = 'windowsMinimize', enabled = true, speed = 30, bezier = 'default' })");
    // floating, so minimizing the window does not reflow the dock window (a real dock is a static panel)
    getFromSocket("/eval hl.window_rule({ match = { class = '^(hyprtester-wlr-rect|lerp-dock)$' }, float = true })");
}

static void rectCaseCleanup() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1800)); // the helper keeps its dock up for ~1.5 s
    getFromSocket("/reload");
    Tests::killAllWindows();
}

// Minimize the window to the rectangle (10, RY, 30x15) relative to a dock toplevel and wait until it is minimized.
// Returns the dock's position, or nullopt.
static std::optional<std::pair<int, int>> minimizeToRect(CProcess& process) {
    if (!process.runAsync())
        return std::nullopt;

    bool minimized = false;
    for (int i = 0; i < 40 && !minimized; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const auto ALL = getFromSocket("/clients");
        const auto P   = ALL.find(std::format("class: {}\n", RECT_APP_ID));
        if (P == std::string::npos)
            continue;
        const auto START = ALL.rfind("Window ", P);
        minimized        = Tests::getAttribute(ALL.substr(START, ALL.find("\n\n", P) - START), "minimized") == "1";
    }
    if (!minimized)
        return std::nullopt;

    // where the dock window is now (it stays up)
    const auto ALL = getFromSocket("/clients");
    const auto P   = ALL.find("class: lerp-dock\n");
    if (P == std::string::npos)
        return std::nullopt;
    const auto START = ALL.rfind("Window ", P);
    const auto AT    = Tests::getAttribute(ALL.substr(START, ALL.find("\n\n", P) - START), "at");
    const auto COMMA = AT.find(',');
    return std::pair{std::stoi(AT.substr(0, COMMA)), std::stoi(AT.substr(COMMA + 1))};
}

TEST_CASE(wlrForeignToplevelMinimizeRectangleIsTheTarget) {
    CScopeGuard guard = {rectCaseCleanup};
    rectCaseSetup();

    auto kitty = Tests::spawnKitty(RECT_APP_ID);
    if (!kitty)
        FAIL_TEST("Could not spawn kitty with class: {}", RECT_APP_ID);

    CProcess process(std::format("{}/wlr-foreign-toplevel", binaryDir), {RECT_APP_ID, "minimize-to", "10", "20", "30", "15"});
    process.addEnv("WAYLAND_DISPLAY", WLDISPLAY);
    const auto DOCK = minimizeToRect(process);
    ASSERT(DOCK.has_value(), true);

    OK(getFromSocket(std::format("/eval hl.plugin.test.expect_minimize_ghost('{}', {}, {}, 30, 15, true)", RECT_APP_ID, DOCK->first + 10, DOCK->second + 20)));
}

TEST_CASE(wlrForeignToplevelMinimizeRectangleOffMonitorIsClamped) {
    CScopeGuard guard = {rectCaseCleanup};
    rectCaseSetup();
    const auto MON = firstMonitor();

    auto       kitty = Tests::spawnKitty(RECT_APP_ID);
    if (!kitty)
        FAIL_TEST("Could not spawn kitty with class: {}", RECT_APP_ID);

    CProcess process(std::format("{}/wlr-foreign-toplevel", binaryDir), {RECT_APP_ID, "minimize-to", "10", "5000", "30", "15"});
    process.addEnv("WAYLAND_DISPLAY", WLDISPLAY);
    const auto DOCK = minimizeToRect(process);
    ASSERT(DOCK.has_value(), true);

    OK(getFromSocket(std::format("/eval hl.plugin.test.expect_minimize_ghost('{}', {}, {}, 30, 15, true)", RECT_APP_ID, DOCK->first + 10, MON.y + MON.h - 15)));
}

SUBTEST(foreignToplevelFullscreenMode, pid_t pid, int mode) {
    const auto WINDOW = getFromSocket("/activewindow");
    ASSERT(Tests::getAttribute(WINDOW, "pid"), std::to_string(pid));
    ASSERT(Tests::getAttribute(WINDOW, "fullscreen"), std::to_string(mode));
    ASSERT(Tests::getAttribute(WINDOW, "fullscreenClient"), std::to_string(mode));
}

TEST_CASE(wlrForeignToplevelMaximizeRequests) {
    constexpr auto APP_ID = "hyprtester-wlr-maximize";
    CScopeGuard    guard  = {[]() { Tests::killAllWindows(); }};

    auto           kitty = Tests::spawnKitty(APP_ID);
    if (!kitty)
        FAIL_TEST("Could not spawn kitty with class: {}", APP_ID);

    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ window = 'pid:{}' }})", kitty->pid())));
    OK(getFromSocket(std::format("/dispatch hl.dsp.window.float({{ action = 'enable', window = 'pid:{}' }})", kitty->pid())));
    CALL_SUBTEST(foreignToplevelFullscreenMode, kitty->pid(), 0);

    // Foreign-toplevel requests are explicit state changes, unlike XDG's maximize toggles.
    for (const bool MAXIMIZED : {true, true, false, false}) {
        ASSERT(sendToplevelRequest(APP_ID, MAXIMIZED ? "maximize" : "unmaximize"), true);
        CALL_SUBTEST(foreignToplevelFullscreenMode, kitty->pid(), MAXIMIZED ? 1 : 0);
    }

    OK(getFromSocket(std::format("/dispatch hl.dsp.window.fullscreen({{ mode = 'fullscreen', action = 'set', window = 'pid:{}' }})", kitty->pid())));
    CALL_SUBTEST(foreignToplevelFullscreenMode, kitty->pid(), 2);

    for (const auto ACTION : {"maximize", "unmaximize"}) {
        ASSERT(sendToplevelRequest(APP_ID, ACTION), true);
        CALL_SUBTEST(foreignToplevelFullscreenMode, kitty->pid(), 2);
    }
}
