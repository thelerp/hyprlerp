#include "LuaBindingsInternal.hpp"

#include "../../shared/monitor/Parser.hpp"
#include "../../../input/ShowDesktop.hpp"
#include "../../../output/OutputPreviewManager.hpp"
#include "../../../overview/MissionControl.hpp"
#include "../../../protocols/GlobalShortcuts.hpp"
#include "../../../render/decorations/titlebar/DecorManager.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <expected>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace Config::Lua::Bindings;

namespace {
    int hlGlobalShortcutRegistered(lua_State* L) {
        if (lua_type(L, 1) != LUA_TSTRING)
            return Internal::configError(L, "hl.global_shortcut_registered: bad argument 1: expected string, got {}", luaL_typename(L, 1));

        if (lua_type(L, 2) != LUA_TSTRING)
            return Internal::configError(L, "hl.global_shortcut_registered: bad argument 2: expected string, got {}", luaL_typename(L, 2));

        lua_pushboolean(L, PROTO::globalShortcuts && PROTO::globalShortcuts->isTaken(lua_tostring(L, 1), lua_tostring(L, 2)));
        return 1;
    }

    int hlShowDesktop(lua_State* L) {
        if (lua_type(L, 1) != LUA_TSTRING)
            return Internal::configError(L, "hl.show_desktop: bad argument 1: expected string, got {}", luaL_typename(L, 1));

        const std::string_view cmd = lua_tostring(L, 1);
        if (!g_pShowDesktop) {
            lua_pushboolean(L, false);
            return 1;
        }

        if (cmd == "active") {
            lua_pushboolean(L, g_pShowDesktop->isActive());
            return 1;
        }
        if (cmd == "begin") {
            lua_pushboolean(L, g_pShowDesktop->begin());
            return 1;
        }
        if (cmd == "progress") {
            if (!lua_isnumber(L, 2))
                return Internal::configError(L, "hl.show_desktop: progress expects number");
            g_pShowDesktop->setProgress(sc<float>(lua_tonumber(L, 2)));
            return 0;
        }
        if (cmd == "finish") {
            g_pShowDesktop->finish(lua_toboolean(L, 2) != 0);
            return 0;
        }
        if (cmd == "restore") {
            const bool refocus = lua_isnoneornil(L, 2) ? true : (lua_toboolean(L, 2) != 0);
            g_pShowDesktop->restore(refocus);
            return 0;
        }
        if (cmd == "toggle") {
            g_pShowDesktop->toggle();
            return 0;
        }

        return Internal::configError(L, "hl.show_desktop: unknown command \"{}\"", cmd);
    }

    CMissionControl::eMode parseOverviewMode(lua_State* L, int idx, CMissionControl::eMode fallback) {
        if (lua_isnoneornil(L, idx) || lua_type(L, idx) != LUA_TSTRING)
            return fallback;

        const std::string_view m = lua_tostring(L, idx);
        if (m == "expose" || m == "app_expose" || m == "app-expose")
            return CMissionControl::eMode::EXPOSE;
        if (m == "mission" || m == "mission_control" || m == "mission-control")
            return CMissionControl::eMode::MISSION;
        return fallback;
    }

    int hlMissionControl(lua_State* L) {
        if (lua_type(L, 1) != LUA_TSTRING)
            return Internal::configError(L, "hl.mission_control: bad argument 1: expected string, got {}", luaL_typename(L, 1));

        const std::string_view cmd = lua_tostring(L, 1);
        if (!g_pMissionControl) {
            lua_pushboolean(L, false);
            return 1;
        }

        if (cmd == "active") {
            lua_pushboolean(L, g_pMissionControl->isActive());
            return 1;
        }
        if (cmd == "mode") {
            const auto m = g_pMissionControl->modeString();
            lua_pushlstring(L, m.data(), m.size());
            return 1;
        }
        if (cmd == "begin") {
            const auto mode = parseOverviewMode(L, 2, CMissionControl::eMode::NONE);
            lua_pushboolean(L, g_pMissionControl->begin(mode));
            return 1;
        }
        if (cmd == "progress") {
            if (!lua_isnumber(L, 2))
                return Internal::configError(L, "hl.mission_control: progress expects number");
            g_pMissionControl->setProgress(sc<float>(lua_tonumber(L, 2)));
            return 0;
        }
        if (cmd == "finish") {
            g_pMissionControl->finish(lua_toboolean(L, 2) != 0);
            return 0;
        }
        if (cmd == "open") {
            const auto mode = parseOverviewMode(L, 2, CMissionControl::eMode::MISSION);
            g_pMissionControl->open(mode);
            return 0;
        }
        if (cmd == "close") {
            const bool refocus = lua_isnoneornil(L, 2) ? true : (lua_toboolean(L, 2) != 0);
            g_pMissionControl->close(refocus);
            return 0;
        }
        if (cmd == "toggle") {
            const auto mode = parseOverviewMode(L, 2, CMissionControl::eMode::MISSION);
            g_pMissionControl->toggle(mode);
            return 0;
        }

        return Internal::configError(L, "hl.mission_control: unknown command \"{}\"", cmd);
    }

    std::expected<Config::CMonitorRule, std::string> parseLuaMonitorRuleTable(lua_State* L, int idx) {
        idx = lua_absindex(L, idx);

        std::string output;
        if (auto out = Internal::tableOptStr(L, idx, "output"); out.has_value())
            output = *out;
        else if (auto name = Internal::tableOptStr(L, idx, "name"); name.has_value())
            output = *name;

        Config::CMonitorRuleParser parser(output);

        if (auto disabled = Internal::tableOptBool(L, idx, "disabled"); disabled.has_value() && *disabled)
            parser.setDisabled();

        if (auto mode = Internal::tableOptStr(L, idx, "mode"); mode.has_value()) {
            if (!parser.parseMode(*mode))
                return std::unexpected(std::format("invalid mode '{}'", *mode));
        }

        if (auto pos = Internal::tableOptStr(L, idx, "position"); pos.has_value()) {
            if (!parser.parsePosition(*pos))
                return std::unexpected(std::format("invalid position '{}'", *pos));
        }

        lua_getfield(L, idx, "scale");
        if (!lua_isnil(L, -1)) {
            std::string scaleStr;
            if (lua_type(L, -1) == LUA_TSTRING)
                scaleStr = lua_tostring(L, -1);
            else if (lua_isnumber(L, -1))
                scaleStr = std::format("{}", lua_tonumber(L, -1));
            else {
                lua_pop(L, 1);
                return std::unexpected("scale must be a number or string");
            }
            if (!parser.parseScale(scaleStr)) {
                lua_pop(L, 1);
                return std::unexpected(std::format("invalid scale '{}'", scaleStr));
            }
        }
        lua_pop(L, 1);

        auto readIntOrStrField = [&](const char* key) -> std::expected<std::optional<std::string>, std::string> {
            lua_getfield(L, idx, key);
            if (lua_isnil(L, -1)) {
                lua_pop(L, 1);
                return std::nullopt;
            }
            std::string val;
            if (lua_type(L, -1) == LUA_TSTRING)
                val = lua_tostring(L, -1);
            else if (lua_isinteger(L, -1) || lua_isnumber(L, -1))
                val = std::to_string(lua_tointeger(L, -1));
            else {
                lua_pop(L, 1);
                return std::unexpected(std::format("{} must be an integer or string", key));
            }
            lua_pop(L, 1);
            return val;
        };

        if (auto tr = readIntOrStrField("transform"); !tr)
            return std::unexpected(tr.error());
        else if (tr->has_value() && !parser.parseTransform(**tr))
            return std::unexpected(std::format("invalid transform '{}'", **tr));

        if (auto mirror = Internal::tableOptStr(L, idx, "mirror"); mirror.has_value())
            parser.setMirror(*mirror);

        if (auto bd = readIntOrStrField("bitdepth"); !bd)
            return std::unexpected(bd.error());
        else if (bd->has_value())
            parser.parseBitdepth(**bd);

        if (auto cm = Internal::tableOptStr(L, idx, "cm"); cm.has_value()) {
            if (!parser.parseCM(*cm))
                return std::unexpected(std::format("invalid cm '{}'", *cm));
        }

        if (auto vrr = readIntOrStrField("vrr"); !vrr)
            return std::unexpected(vrr.error());
        else if (vrr->has_value() && !parser.parseVRR(**vrr))
            return std::unexpected(std::format("invalid vrr '{}'", **vrr));

        if (auto icc = Internal::tableOptStr(L, idx, "icc"); icc.has_value()) {
            if (!parser.parseICC(*icc))
                return std::unexpected(std::format("invalid icc '{}'", *icc));
        }

        if (const auto err = parser.getError(); err.has_value())
            return std::unexpected(*err);

        return parser.rule();
    }

    int pushPreviewResultTable(lua_State* L, const Monitor::SPreviewResult& res) {
        lua_createtable(L, 0, 3);
        lua_pushboolean(L, res.ok);
        lua_setfield(L, -2, "ok");
        lua_pushinteger(L, sc<lua_Integer>(res.id));
        lua_setfield(L, -2, "id");
        if (res.error.empty())
            lua_pushnil(L);
        else
            lua_pushlstring(L, res.error.data(), res.error.size());
        lua_setfield(L, -2, "error");
        return 1;
    }

    std::optional<uint64_t> parseLuaPositiveId(lua_State* L, int idx) {
        if (lua_isinteger(L, idx)) {
            const auto id = lua_tointeger(L, idx);
            if (id <= 0)
                return std::nullopt;
            return sc<uint64_t>(id);
        }

        const double num = lua_tonumber(L, idx);
        if (!std::isfinite(num) || num <= 0.0 || std::trunc(num) != num || num >= 9007199254740992.0)
            return std::nullopt;
        return sc<uint64_t>(std::llround(num));
    }

    int hlOutputPreviewBegin(lua_State* L) {
        std::vector<Config::CMonitorRule> rules;

        if (lua_type(L, 1) == LUA_TSTRING) {
            auto parsed = Monitor::parseMonitorRuleList(lua_tostring(L, 1));
            if (!parsed)
                return pushPreviewResultTable(L, {.ok = false, .id = 0, .error = parsed.error()});
            rules = std::move(*parsed);
        } else if (lua_istable(L, 1)) {
            if (Internal::hasTableField(L, 1, "output") || Internal::hasTableField(L, 1, "name")) {
                auto parsed = parseLuaMonitorRuleTable(L, 1);
                if (!parsed)
                    return pushPreviewResultTable(L, {.ok = false, .id = 0, .error = parsed.error()});
                rules.emplace_back(std::move(*parsed));
            } else {
                const lua_Integer len = luaL_len(L, 1);
                for (lua_Integer i = 1; i <= len; ++i) {
                    lua_rawgeti(L, 1, i);
                    if (lua_type(L, -1) == LUA_TSTRING) {
                        auto parsed = Monitor::parseMonitorRuleSpec(lua_tostring(L, -1));
                        lua_pop(L, 1);
                        if (!parsed)
                            return pushPreviewResultTable(L, {.ok = false, .id = 0, .error = parsed.error()});
                        rules.emplace_back(std::move(*parsed));
                    } else if (lua_istable(L, -1)) {
                        auto parsed = parseLuaMonitorRuleTable(L, -1);
                        lua_pop(L, 1);
                        if (!parsed)
                            return pushPreviewResultTable(L, {.ok = false, .id = 0, .error = parsed.error()});
                        rules.emplace_back(std::move(*parsed));
                    } else {
                        const char* tname = luaL_typename(L, -1);
                        lua_pop(L, 1);
                        return Internal::configError(L, "hl.output_preview.begin: rule {} must be a table or string, got {}", i, tname);
                    }
                }
            }
        } else {
            return Internal::configError(L, "hl.output_preview.begin: bad argument 1: expected table or string, got {}", luaL_typename(L, 1));
        }

        auto timeout = Monitor::COutputPreviewManager::DEFAULT_TIMEOUT;
        if (!lua_isnoneornil(L, 2)) {
            if (!lua_isnumber(L, 2))
                return Internal::configError(L, "hl.output_preview.begin: bad argument 2: expected number, got {}", luaL_typename(L, 2));

            constexpr int64_t MAX_MS = Monitor::COutputPreviewManager::MAX_PREVIEW_TIMEOUT.count();
            if (lua_isinteger(L, 2)) {
                const int64_t raw = sc<int64_t>(lua_tointeger(L, 2));
                if (raw <= 0)
                    return pushPreviewResultTable(L, {.ok = false, .id = 0, .error = "preview timeout must be positive"});
                timeout = std::chrono::milliseconds{std::min<int64_t>(raw, MAX_MS)};
            } else {
                const double raw = lua_tonumber(L, 2);
                if (!std::isfinite(raw))
                    return pushPreviewResultTable(L, {.ok = false, .id = 0, .error = "preview timeout must be finite"});
                if (raw <= 0.0)
                    return pushPreviewResultTable(L, {.ok = false, .id = 0, .error = "preview timeout must be positive"});
                const int64_t cappedMs = raw >= static_cast<double>(MAX_MS) ? MAX_MS : std::max<int64_t>(1, sc<int64_t>(std::llround(raw)));
                timeout                = std::chrono::milliseconds{cappedMs};
            }
        }

        const auto res = Monitor::ensureOutputPreviewMgr()->beginPreview(rules, timeout);
        return pushPreviewResultTable(L, res);
    }

    int hlOutputPreviewConfirm(lua_State* L) {
        if (!lua_isnumber(L, 1))
            return Internal::configError(L, "hl.output_preview.confirm: bad argument 1: expected integer, got {}", luaL_typename(L, 1));

        const auto id  = parseLuaPositiveId(L, 1);
        auto*      mgr = Monitor::outputPreviewMgr().get();
        lua_pushboolean(L, mgr && id.has_value() && mgr->confirmPreview(*id));
        return 1;
    }

    int hlOutputPreviewCancel(lua_State* L) {
        auto* mgr = Monitor::outputPreviewMgr().get();

        if (lua_isnoneornil(L, 1)) {
            lua_pushboolean(L, mgr && mgr->cancelActivePreview());
            return 1;
        }

        if (!lua_isnumber(L, 1))
            return Internal::configError(L, "hl.output_preview.cancel: bad argument 1: expected integer or nil, got {}", luaL_typename(L, 1));

        const auto id = parseLuaPositiveId(L, 1);
        lua_pushboolean(L, mgr && id.has_value() && mgr->cancelPreview(*id));
        return 1;
    }

    int hlOutputPreviewStatus(lua_State* L) {
        auto*          mgr         = Monitor::outputPreviewMgr().get();
        const bool     active      = mgr && mgr->active();
        const uint64_t id          = active ? mgr->activePreviewId() : 0;
        const int64_t  remainingMs = active ? mgr->remainingMs() : 0;

        lua_createtable(L, 0, 3);
        lua_pushboolean(L, active);
        lua_setfield(L, -2, "active");
        lua_pushinteger(L, sc<lua_Integer>(id));
        lua_setfield(L, -2, "id");
        lua_pushinteger(L, sc<lua_Integer>(remainingMs));
        lua_setfield(L, -2, "remaining_ms");
        return 1;
    }
}

void Internal::registerExtensionBindings(lua_State* L) {
    Internal::registerJsonBindings(L);
    Internal::setFn(L, "global_shortcut_registered", hlGlobalShortcutRegistered);
    Internal::setFn(L, "show_desktop", hlShowDesktop);
    Internal::setFn(L, "mission_control", hlMissionControl);

    lua_newtable(L);
    Internal::setFn(L, "begin", hlOutputPreviewBegin);
    Internal::setFn(L, "confirm", hlOutputPreviewConfirm);
    Internal::setFn(L, "cancel", hlOutputPreviewCancel);
    Internal::setFn(L, "status", hlOutputPreviewStatus);
    lua_setfield(L, -2, "output_preview");

    // Native LERP decoration Lua API under hl.lerp.decor.*
    lua_newtable(L);
    lua_newtable(L);
    lua_pushcfunction(L, TitleBarDecor::luaHiddenFor);
    lua_setfield(L, -2, "hidden_for");
    lua_pushcfunction(L, TitleBarDecor::luaForcedFor);
    lua_setfield(L, -2, "forced_for");
    lua_pushcfunction(L, TitleBarDecor::luaRestyle);
    lua_setfield(L, -2, "restyle");
    lua_pushcfunction(L, TitleBarDecor::luaToggleMaximize);
    lua_setfield(L, -2, "toggle_maximize");
    lua_pushcfunction(L, TitleBarDecor::luaDockTargets);
    lua_setfield(L, -2, "dock_targets");
    lua_setfield(L, -2, "decor");
    lua_setfield(L, -2, "lerp");
}
