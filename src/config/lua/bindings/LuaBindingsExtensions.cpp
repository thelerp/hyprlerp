#include "LuaBindingsInternal.hpp"

#include "../../../managers/input/ShowDesktop.hpp"
#include "../../../managers/overview/MissionControl.hpp"
#include "../../../protocols/GlobalShortcuts.hpp"
#include "../../../render/decorations/titlebar/DecorManager.hpp"

#include <string_view>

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
}

void Internal::registerExtensionBindings(lua_State* L) {
    Internal::registerJsonBindings(L);
    Internal::setFn(L, "global_shortcut_registered", hlGlobalShortcutRegistered);
    Internal::setFn(L, "show_desktop", hlShowDesktop);
    Internal::setFn(L, "mission_control", hlMissionControl);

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
    lua_pushcfunction(L, TitleBarDecor::luaToggleWorkspaceMode);
    lua_setfield(L, -2, "toggle_workspace_mode");
    lua_pushcfunction(L, TitleBarDecor::luaDockTargets);
    lua_setfield(L, -2, "dock_targets");
    lua_setfield(L, -2, "decor");
    lua_setfield(L, -2, "lerp");
}
