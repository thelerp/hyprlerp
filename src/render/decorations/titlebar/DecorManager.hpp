#pragma once

#include <lua.hpp>

namespace TitleBarDecor {
    void init();
    void exit();

    // Native Lua C callbacks exposed under hl.lerp.decor.*
    int luaHiddenFor(lua_State* L);
    int luaForcedFor(lua_State* L);
    int luaRestyle(lua_State* L);
    int luaToggleMaximize(lua_State* L);
    int luaToggleWorkspaceMode(lua_State* L);
    int luaDockTargets(lua_State* L);
}
