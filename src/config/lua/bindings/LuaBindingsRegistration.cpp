#include "LuaBindingsInternal.hpp"

#include "../objects/LuaDevice.hpp"
#include "../objects/LuaEventSubscription.hpp"
#include "../objects/LuaKeybind.hpp"
#include "../objects/LuaLayerRule.hpp"
#include "../objects/LuaNotification.hpp"
#include "../objects/LuaTimer.hpp"
#include "../objects/LuaWindowRule.hpp"
#include "../objects/LuaWorkspaceRule.hpp"
#include "../../../render/decorations/lerp/LerpDecorManager.hpp"

using namespace Config;
using namespace Config::Lua;
using namespace Config::Lua::Bindings;

static int hlPrint(lua_State* L) {
    const int   n = lua_gettop(L);
    std::string out;
    for (int i = 1; i <= n; i++) {
        size_t      len = 0;
        const char* s   = luaL_tolstring(L, i, &len);
        if (i > 1)
            out += '\t';
        out.append(s, len);
        lua_pop(L, 1);
    }
    LOG(Log::INFO, "[Lua] {}", out);
    return 0;
}

void Internal::registerBindingsImpl(lua_State* L, CConfigManager* mgr) {
    Objects::CLuaDevice{}.setup(L);
    Objects::CLuaTimer{}.setup(L);
    Objects::CLuaEventSubscription{}.setup(L);
    Objects::CLuaWindowRule{}.setup(L);
    Objects::CLuaLayerRule{}.setup(L);
    Objects::CLuaWorkspaceRule{}.setup(L);
    Objects::CLuaKeybind{}.setup(L);
    Objects::CLuaNotification{}.setup(L);

    lua_newtable(L);

    Internal::registerConfigRuleBindings(L, mgr);
    Internal::registerToplevelBindings(L, mgr);
    Internal::registerLayoutBindings(L, mgr);
    Internal::registerDecorationBindings(L, mgr);
    Internal::registerQueryBindings(L);
    Internal::registerDispatcherBindings(L);
    Internal::registerNotificationBindings(L);
    Internal::registerJsonBindings(L);

    // Native LERP decoration Lua API under hl.lerp.decor.*
    lua_newtable(L);
    lua_newtable(L);
    lua_pushcfunction(L, LerpDecor::luaHiddenFor);
    lua_setfield(L, -2, "hidden_for");
    lua_pushcfunction(L, LerpDecor::luaForcedFor);
    lua_setfield(L, -2, "forced_for");
    lua_pushcfunction(L, LerpDecor::luaRestyle);
    lua_setfield(L, -2, "restyle");
    lua_pushcfunction(L, LerpDecor::luaToggleMaximize);
    lua_setfield(L, -2, "toggle_maximize");
    lua_pushcfunction(L, LerpDecor::luaToggleWorkspaceMode);
    lua_setfield(L, -2, "toggle_workspace_mode");
    lua_pushcfunction(L, LerpDecor::luaDockTargets);
    lua_setfield(L, -2, "dock_targets");
    lua_setfield(L, -2, "decor");
    lua_setfield(L, -2, "lerp");

    lua_setglobal(L, "hl");

    lua_pushcfunction(L, hlPrint);
    lua_setglobal(L, "print");
}
