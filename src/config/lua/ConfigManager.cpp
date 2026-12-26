#include "ConfigManager.hpp"
#include "LuaCaller.hpp"
#include "LuaToolkit.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"
#include "LuaBindings.hpp"
#include "DefaultConfig.hpp"
#include "Emergency.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <glob.h>
#include <hyprutils/string/String.hpp>
#include <hyprutils/string/Numeric.hpp>

#include "types/LuaConfigUtils.hpp"
#include "types/LuaConfigBool.hpp"
#include "bindings/LuaBindingsInternal.hpp"

#include "../values/ConfigValues.hpp"

#include "../supplementary/jeremy/Jeremy.hpp"
#include "../shared/workspace/WorkspaceRuleManager.hpp"
#include "../shared/monitor/MonitorRuleManager.hpp"
#include "../shared/animation/AnimationTree.hpp"
#include "../shared/inotify/ConfigWatcher.hpp"

#include "../../desktop/rule/Engine.hpp"
#include "../../event/EventBus.hpp"
#include "../../Compositor.hpp"
#include "../../input/InputManager.hpp"
#include "../../keybinds/Manager.hpp"
#include "../../output/Monitor.hpp"
#include "../../state/MonitorState.hpp"
#include "../../layout/space/Space.hpp"
#include "../../layout/supplementary/WorkspaceAlgoMatcher.hpp"
#include "../../render/Renderer.hpp"
#include "../../render/decorations/ToolkitDecorationController.hpp"
#include "../../render/decorations/ToolkitDecorationProvider.hpp"
#include "../../animation/AnimationManager.hpp"
#include "./layout/LuaLayoutProvider.hpp"
#include "../../errorOverlay/Overlay.hpp"
#include "../../xwayland/XWayland.hpp"
#include "../../plugins/PluginSystem.hpp"
#include "../../ipc/s2/S2.hpp"
#include "../../eventLoop/EventLoopManager.hpp"
#include "../../input/trackpad/TrackpadGestures.hpp"
#include "../../notification/NotificationOverlay.hpp"
#include "../../helpers/MiscFunctions.hpp"
#include "../../desktop/view/window/Window.hpp"

using namespace Config;
using namespace Config::Lua;
using namespace Hyprutils::String;

static uint64_t nextPluginLuaFnID = 0x10000;

namespace {
    constexpr uint64_t FNV_OFFSET = 14695981039346656037ULL;
    constexpr uint64_t FNV_PRIME  = 1099511628211ULL;

    void               hashBytes(uint64_t& h, std::string_view sv) {
        for (const unsigned char c : sv) {
            h ^= c;
            h *= FNV_PRIME;
        }
        h ^= 0xffULL;
        h *= FNV_PRIME;
    }

    template <typename T>
    void hashPod(uint64_t& h, const T& value) {
        std::array<char, sizeof(T)> bytes{};
        std::memcpy(bytes.data(), &value, sizeof(T));
        hashBytes(h, std::string_view{bytes.data(), bytes.size()});
    }

    template <typename T>
    void hashOptPod(uint64_t& h, const std::optional<T>& opt) {
        hashPod(h, opt.has_value());
        if (opt.has_value())
            hashPod(h, *opt);
    }

    void hashOptString(uint64_t& h, const std::optional<std::string>& opt) {
        hashPod(h, opt.has_value());
        if (opt.has_value())
            hashBytes(h, *opt);
    }

    void hashOptGap(uint64_t& h, const std::optional<Config::CCssGapData>& opt) {
        hashPod(h, opt.has_value());
        if (opt.has_value())
            hashBytes(h, opt->toString());
    }

    void hashAlphaValue(uint64_t& h, const Desktop::Types::SAlphaValue& v) {
        hashPod(h, v.alpha == 0.F ? 0.F : v.alpha);
        hashPod(h, v.overridden);
    }

    void hashRuleBase(uint64_t& h, const SP<Desktop::Rule::IRule>& rule) {
        hashBytes(h, rule->name());
        hashPod(h, rule->isEnabled());
        hashPod(h, rule->getPropertiesMask());
        const auto& specs = rule->matchSpecs();
        hashPod(h, specs.size());
        for (const auto& [prop, val] : specs) {
            hashPod(h, prop);
            hashBytes(h, val);
        }
    }

    void hashWindowRuleEffect(uint64_t& h, const Desktop::Rule::SWindowRuleEffect& eff) {
        hashPod(h, eff.key);
        hashBytes(h, eff.raw);
        hashPod(h, eff.value.index());
        std::visit(
            [&h](const auto& val) {
                using T = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<T, std::monostate>) {
                    ;
                } else if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, int64_t>) {
                    hashPod(h, val);
                } else if constexpr (std::is_same_v<T, float>) {
                    hashPod(h, val == 0.F ? 0.F : val);
                } else if constexpr (std::is_same_v<T, std::string>) {
                    hashBytes(h, val);
                } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
                    hashPod(h, val.size());
                    for (const auto& s : val)
                        hashBytes(h, s);
                } else if constexpr (std::is_same_v<T, Desktop::Rule::SFullscreenStateRule>) {
                    hashPod(h, val.internal);
                    hashOptPod(h, val.client);
                } else if constexpr (std::is_same_v<T, Desktop::Rule::SOpacityRule>) {
                    hashAlphaValue(h, val.alpha);
                    hashAlphaValue(h, val.alphaInactive);
                    hashAlphaValue(h, val.alphaFullscreen);
                } else if constexpr (std::is_same_v<T, Desktop::Rule::SBorderColorRule>) {
                    hashPod(h, val.active.has_value());
                    if (val.active.has_value())
                        hashBytes(h, val.active->toString());
                    hashPod(h, val.inactive.has_value());
                    if (val.inactive.has_value())
                        hashBytes(h, val.inactive->toString());
                } else if constexpr (std::is_same_v<T, Math::SExpressionVec2> || std::is_same_v<T, Config::CCornersData>) {
                    hashBytes(h, val.toString());
                } else if constexpr (std::is_same_v<T, Desktop::Rule::STypedRuleValue>) {
                    hashPod(h, val.parsed != nullptr);
                    if (val.parsed)
                        hashBytes(h, val.parsed->toString());
                }
            },
            eff.value);
    }

    void hashLayerRuleEffect(uint64_t& h, const Desktop::Rule::SLayerRuleEffect& eff) {
        hashPod(h, eff.key);
        hashBytes(h, eff.raw);
        hashPod(h, eff.value.index());
        std::visit(
            [&h](const auto& val) {
                using T = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<T, std::monostate>) {
                    ;
                } else if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, int64_t>) {
                    hashPod(h, val);
                } else if constexpr (std::is_same_v<T, float>) {
                    hashPod(h, val == 0.F ? 0.F : val);
                } else if constexpr (std::is_same_v<T, std::string>) {
                    hashBytes(h, val);
                } else if constexpr (std::is_same_v<T, Desktop::Rule::STypedRuleValue>) {
                    hashPod(h, val.parsed != nullptr);
                    if (val.parsed)
                        hashBytes(h, val.parsed->toString());
                }
            },
            eff.value);
    }

    eConfigChangeFlags classifyConfigDomain(std::string_view key) {
        if (key == "misc.vrr")
            return CONFIG_CHANGE_MONITORS;

        if (key.starts_with("input.") || key.starts_with("device.") || key.starts_with("gestures.") || key.starts_with("cursor.") || key.starts_with("input_capture."))
            return CONFIG_CHANGE_INPUT;

        if (key.starts_with("decoration.blur.") || key.starts_with("decoration.lerp_liquid."))
            return CONFIG_CHANGE_BLUR;

        if (key.starts_with("decoration.") || key.starts_with("general.border") || key.starts_with("general.col.") || key.starts_with("group.col.") ||
            key.starts_with("group.groupbar."))
            return CONFIG_CHANGE_DECORATION;

        if (key.starts_with("animations."))
            return CONFIG_CHANGE_ANIMATIONS;

        if (key.starts_with("xwayland."))
            return CONFIG_CHANGE_XWAYLAND;

        if (key.starts_with("general.gaps") || key == "general.float_gaps" || key == "general.layout" || key.starts_with("layout.") || key.starts_with("dwindle.") ||
            key.starts_with("master.") || key.starts_with("scrolling."))
            return CONFIG_CHANGE_LAYOUT;

        return CONFIG_CHANGE_MISC;
    }
}

//
static bool isValidLuaIdentifier(const std::string& value) {
    if (value.empty())
        return false;

    if (!std::isalpha(value[0]) && value[0] != '_')
        return false;

    return std::ranges::all_of(value, [](const char& c) { return std::isalnum(c) || c == '_'; });
}

static std::string normalizedConfigPath(const std::string& path) {
    if (path.empty())
        return path;

    return std::filesystem::path(path).lexically_normal().string();
}

static void trackConfigPath(CConfigManager* mgr, const std::string& path) {
    if (!mgr || path.empty())
        return;

    const auto NORMALIZED = normalizedConfigPath(path);
    if (std::ranges::find(mgr->m_configPaths, NORMALIZED) == mgr->m_configPaths.end())
        mgr->m_configPaths.emplace_back(NORMALIZED);
}

static bool isExplicitRequirePath(std::string_view moduleName) {
    return moduleName.starts_with('/') || moduleName.starts_with("./") || moduleName.starts_with("../") || moduleName.starts_with("~/");
}

static bool hasGlobMeta(std::string_view value) {
    return value.find_first_of("*?[") != std::string_view::npos;
}

static std::string resolveRequirePath(CConfigManager* mgr, const std::string& rawPath) {
    if (!mgr)
        return rawPath;

    return absolutePath(rawPath, mgr->getMainConfigPath());
}

static std::optional<std::string> resolveExplicitLuaRequireFile(CConfigManager* mgr, const std::string& moduleName) {
    std::vector<std::string> candidates;

    const auto               BASE = resolveRequirePath(mgr, moduleName);
    candidates.emplace_back(BASE);

    if (!BASE.ends_with(".lua"))
        candidates.emplace_back(std::format("{}.lua", BASE));

    candidates.emplace_back((std::filesystem::path(BASE) / "init.lua").string());

    for (const auto& candidate : candidates) {
        std::error_code ec;
        const auto      STATUS = std::filesystem::status(candidate, ec);
        if (!ec && std::filesystem::is_regular_file(STATUS))
            return normalizedConfigPath(candidate);
    }

    return std::nullopt;
}

static void trackWildcardParentDirectory(CConfigManager* mgr, const std::string& pattern) {
    const auto META = pattern.find_first_of("*?[");
    if (META == std::string::npos)
        return;

    const auto SLASH = pattern.substr(0, META).find_last_of('/');
    if (SLASH == std::string::npos)
        return;

    std::string parent = SLASH == 0 ? "/" : pattern.substr(0, SLASH);
    if (parent.empty())
        parent = ".";

    std::error_code ec;
    const auto      STATUS = std::filesystem::status(parent, ec);
    if (!ec && std::filesystem::is_directory(STATUS))
        trackConfigPath(mgr, parent);
}

static std::expected<std::vector<std::string>, std::string> expandRequireWildcard(CConfigManager* mgr, const std::string& moduleName) {
    const auto PATTERN = resolveRequirePath(mgr, moduleName);
    trackWildcardParentDirectory(mgr, PATTERN);

    glob_t    globBuf    = {};
    const int GLOBRESULT = glob(PATTERN.c_str(), GLOB_TILDE, nullptr, &globBuf);
    if (GLOBRESULT != 0) {
        globfree(&globBuf);
        if (GLOBRESULT == GLOB_NOMATCH)
            return std::unexpected("found no match");
        if (GLOBRESULT == GLOB_ABORTED)
            return std::unexpected("read error");
        return std::unexpected("out of memory");
    }

    std::vector<std::string> paths;
    for (size_t i = 0; i < globBuf.gl_pathc; ++i) {
        std::string     path = globBuf.gl_pathv[i];
        std::error_code ec;
        const auto      STATUS = std::filesystem::status(path, ec);
        if (!ec && std::filesystem::is_regular_file(STATUS))
            paths.emplace_back(normalizedConfigPath(path));
    }

    globfree(&globBuf);

    std::ranges::sort(paths);
    paths.erase(std::ranges::unique(paths).begin(), paths.end());

    if (paths.empty())
        return std::unexpected("found no regular file matches");

    return paths;
}

static bool pushPackageLoaded(lua_State* L, const std::string& moduleName) {
    const int stackTop = lua_gettop(L);

    lua_getglobal(L, "package");
    if (!lua_istable(L, -1)) {
        lua_settop(L, stackTop);
        return false;
    }

    lua_getfield(L, -1, "loaded");
    if (!lua_istable(L, -1)) {
        lua_settop(L, stackTop);
        return false;
    }

    lua_pushstring(L, moduleName.c_str());
    lua_gettable(L, -2);
    if (!lua_toboolean(L, -1)) {
        lua_settop(L, stackTop);
        return false;
    }

    lua_remove(L, stackTop + 2); // loaded
    lua_remove(L, stackTop + 1); // package
    return true;
}

static void setPackageLoaded(lua_State* L, const std::string& moduleName, int valueIdx) {
    const int absValueIdx = lua_absindex(L, valueIdx);

    lua_getglobal(L, "package");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return;
    }

    lua_getfield(L, -1, "loaded");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 2);
        return;
    }

    lua_pushstring(L, moduleName.c_str());
    lua_pushvalue(L, absValueIdx);
    lua_settable(L, -3);
    lua_pop(L, 2);
}

static int requireWildcard(lua_State* L, CConfigManager* mgr, const std::string& moduleName) {
    if (pushPackageLoaded(L, moduleName))
        return 1;

    const auto PATHS = expandRequireWildcard(mgr, moduleName);
    if (!PATHS)
        return luaL_error(L, "module '%s' not found: wildcard %s", moduleName.c_str(), PATHS.error().c_str());

    lua_newtable(L);
    const int resultIdx = lua_gettop(L);
    size_t    resultI   = 1;

    for (const auto& path : *PATHS) {
        trackConfigPath(mgr, path);

        lua_pushvalue(L, lua_upvalueindex(1));
        lua_pushstring(L, path.c_str());

        const int status = lua_pcall(L, 1, LUA_MULTRET, 0);
        if (status == LUA_OK) {
            const int nresults = lua_gettop(L) - resultIdx;
            if (nresults > 0 && !lua_isnil(L, resultIdx + 1))
                lua_pushvalue(L, resultIdx + 1);
            else
                lua_pushboolean(L, true);
            lua_rawseti(L, resultIdx, resultI++);
            lua_pop(L, nresults);
            continue;
        }

        std::string err;
        {
            size_t      len = 0;
            const char* str = luaL_tolstring(L, -1, &len);
            if (str)
                err.assign(str, len);
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // error object

        if (mgr)
            mgr->addError(std::format("require(\"{}\"): {}", path, err));

        lua_newtable(L);
        lua_rawseti(L, resultIdx, resultI++);
    }

    setPackageLoaded(L, moduleName, resultIdx);
    return 1;
}

static int pluginLuaFunctionDispatcher(lua_State* L) {
    auto* mgr = CConfigManager::fromLuaState(L);
    if (!mgr)
        return luaL_error(L, "hl.plugin: internal error: config manager unavailable");

    if (!lua_isinteger(L, lua_upvalueindex(1)))
        return luaL_error(L, "hl.plugin: internal error: invalid callback id");

    const auto id = sc<uint64_t>(lua_tointeger(L, lua_upvalueindex(1)));
    return mgr->invokePluginLuaFunctionByID(id, L);
}

static void trackRequiredLuaModulePath(lua_State* L, CConfigManager* mgr, const std::string& moduleName) {
    if (!L || !mgr || moduleName.empty())
        return;

    const int stackTop = lua_gettop(L);

    lua_getglobal(L, "package");
    if (!lua_istable(L, -1)) {
        lua_settop(L, stackTop);
        return;
    }

    lua_getfield(L, -1, "searchpath");
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, stackTop);
        return;
    }

    lua_pushstring(L, moduleName.c_str());
    lua_getfield(L, -3, "path");
    if (!lua_isstring(L, -1)) {
        lua_settop(L, stackTop);
        return;
    }

    if (lua_pcall(L, 2, 2, 0) == LUA_OK && lua_isstring(L, -2)) {
        const auto* resolvedPath = lua_tostring(L, -2);
        if (resolvedPath)
            trackConfigPath(mgr, resolvedPath);
    }

    lua_settop(L, stackTop);
}

static int safeLuaRequire(lua_State* L) {
    const int   nargs = lua_gettop(L);

    std::string moduleName;
    if (lua_isstring(L, 1))
        moduleName = lua_tostring(L, 1);

    if (isExplicitRequirePath(moduleName) && hasGlobMeta(moduleName))
        return requireWildcard(L, CConfigManager::fromLuaState(L), moduleName);

    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);

    const int status = lua_pcall(L, nargs, LUA_MULTRET, 0);
    if (status == LUA_OK)
        return lua_gettop(L);

    std::string err;
    {
        size_t      len = 0;
        const char* str = luaL_tolstring(L, -1, &len);
        if (str)
            err.assign(str, len);
        lua_pop(L, 1);
    }

    // if we failed to resolve the require'd module, return that as an actual
    // error (so the user can catch it via pcall)
    {
        std::string moduleErrPrefix = std::format("module '{}' not found", moduleName);
        if (err.starts_with(moduleErrPrefix))
            return luaL_error(L, err.c_str());
    }

    // otherwise, throw the error message into the config-errors list, and
    // return an empty table to Lua (weird from a Lua perspective, but
    // hopefully acceptable since the error is directly visible to the user)
    if (auto* mgr = CConfigManager::fromLuaState(L); mgr) {
        if (!moduleName.empty()) {
            trackRequiredLuaModulePath(L, mgr, moduleName);
            mgr->addError(std::format("require(\"{}\"): {}", moduleName, err));
        } else
            mgr->addError(std::format("require: {}", err));
    }

    lua_pop(L, 1); // error object

    lua_newtable(L); // empty table as fallback return
    const int fallbackIdx = lua_gettop(L);

    if (!moduleName.empty()) {
        lua_getglobal(L, "package");
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "loaded");
            if (lua_istable(L, -1)) {
                lua_pushstring(L, moduleName.c_str());
                lua_pushvalue(L, fallbackIdx);
                lua_settable(L, -3);
            }
            lua_pop(L, 1); // loaded
        }
        lua_pop(L, 1); // package
    }

    return 1;
}

WP<CConfigManager> Lua::mgr() {
    auto& mgr = Config::mgr();
    if (!mgr || mgr->type() != CONFIG_LUA)
        return nullptr;

    return dynamicPointerCast<Lua::CConfigManager>(WP<IConfigManager>(mgr));
}

CConfigManager::SDeviceConfig::SDeviceConfig() {
    auto mgr = Lua::mgr();

    for (const auto& valRaw : Values::CONFIG_DEVICE_VALUE_NAMES) {
        auto generic = std::ranges::find_if(Values::CONFIG_VALUES, [&valRaw](const auto& g) { return g->name() == valRaw; });

        RASSERT(generic != Values::CONFIG_VALUES.end(), "Lua: device value has no generic counterpart, what the fuck happened?");

        auto valLua = mgr->luaConfigValueName(valRaw);

        auto valDevice = valLua.contains('.') ? valLua.substr(valLua.find_last_of('.') + 1) : valLua;

        if (values.contains(valDevice))
            continue; // some are duped

        values.emplace(valDevice, fromGenericValue(*generic));
    }

    // emplace the special keybinds one
    values.emplace("keybinds", makeShared<CLuaConfigBool>(true));
}

CConfigManager::CConfigManager() : m_mainConfigPath(Supplementary::Jeremy::getMainConfigPath()->path) {
    for (const auto& v : Values::CONFIG_VALUES) {
        registerValue(luaConfigValueName(v->name()).c_str(), fromGenericValue(v));
    }

    m_configValues["autogenerated"] = fromGenericValue(makeShared<Values::CIntValue>("autogenerated", "whether the config is autogenerated or not", 0));

    Config::watcher()->setOnChange([this](const CConfigWatcher::SConfigWatchEvent& e) {
        LOG(Log::DEBUG, "[lua] file {} modified, reloading", e.file);
        reload();
    });
}

CConfigManager::~CConfigManager() {
    // decorations hold event subscriptions
    clearLuaDecorationProviders();
    m_eventHandler.reset();

    cleanTimers();
    clearLuaLayoutProviders();
    m_toolkit.reset();

    if (m_luaStateLifetime)
        m_luaStateLifetime->state = nullptr;

    m_caller.reset();

    if (m_lua && m_ownsLuaState)
        lua_close(m_lua);
}

SP<SLuaStateLifetime> CConfigManager::luaStateLifetime() const {
    return m_luaStateLifetime;
}

CLuaCaller& CConfigManager::caller() {
    return *m_caller;
}

CConfigManager* CConfigManager::fromLuaState(lua_State* L) {
    if (!L)
        return nullptr;

    lua_getfield(L, LUA_REGISTRYINDEX, "hl_lua_manager");
    auto* mgr = sc<CConfigManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return mgr;
}

eConfigManagerType CConfigManager::type() {
    return CONFIG_LUA;
}

void CConfigManager::registerValue(const char* name, SP<ILuaConfigValue>&& val) {
    m_configValues.emplace(name, std::move(val));
}

void CConfigManager::cleanTimers() {
    for (const auto& t : m_luaTimers) {
        t->cancel();
        EventLoop::mgr()->removeTimer(t);
    }
    m_luaTimers.clear();
}

void CConfigManager::reinitLuaState() {
    // decorations hold event subscriptions
    clearLuaDecorationProviders();
    m_eventHandler.reset();

    cleanTimers();
    clearLuaLayoutProviders();

    // toolkit bindings have to retire before lua_close
    m_toolkit.reset();

    if (m_luaStateLifetime)
        m_luaStateLifetime->state = nullptr;

    m_caller.reset();

    if (m_lua && m_ownsLuaState) {
        lua_close(m_lua);
    }
    m_lua = nullptr;

    m_lua              = luaL_newstate();
    m_ownsLuaState     = true;
    m_luaStateLifetime = makeShared<SLuaStateLifetime>(m_lua);
    m_caller           = makeUnique<CLuaCaller>(m_lua, [this](std::string&& e) { addError(std::move(e)); });
    luaL_openlibs(m_lua);

    lua_getglobal(m_lua, "debug");
    if (lua_istable(m_lua, -1)) {
        lua_pushnil(m_lua);
        lua_setfield(m_lua, -2, "sethook");
        lua_pushnil(m_lua);
        lua_setfield(m_lua, -2, "gethook");
    }
    lua_pop(m_lua, 1);

    lua_pushlightuserdata(m_lua, this);
    lua_setfield(m_lua, LUA_REGISTRYINDEX, "hl_lua_manager");

    std::filesystem::path configDir = std::filesystem::path(m_mainConfigPath).parent_path();
    const std::string     luaPath   = std::format("{};{}", (configDir / "?.lua").string(), (configDir / "?/init.lua").string());
    lua_getglobal(m_lua, "package");
    lua_getfield(m_lua, -1, "path");
    std::string combinedLuaPath = luaPath;
    if (const auto* originalLuaPath = lua_tostring(m_lua, -1); originalLuaPath && *originalLuaPath) {
        combinedLuaPath += ';';
        combinedLuaPath += originalLuaPath;
    }
    lua_pop(m_lua, 1);
    lua_pushlstring(m_lua, combinedLuaPath.data(), combinedLuaPath.size());
    lua_setfield(m_lua, -2, "path");
    lua_pop(m_lua, 1);

    lua_getglobal(m_lua, "require");
    if (lua_isfunction(m_lua, -1)) {
        lua_pushvalue(m_lua, -1);
        lua_setglobal(m_lua, "__require"); // original `require` as `__require`
        lua_pushcclosure(m_lua, safeLuaRequire, 1);
        lua_setglobal(m_lua, "require"); // safe require as `require`
    } else
        lua_pop(m_lua, 1);

    m_toolkit = makeUnique<CLuaToolkit>(m_lua, *m_caller, [this](std::string&& e) { addError(std::move(e)); });

    Bindings::registerBindings(m_lua, this);

    m_eventHandler = makeUnique<CLuaEventHandler>(*m_caller);

    // Hook package.searchers[2] (the Lua file searcher) to track require()'d paths.
    lua_getglobal(m_lua, "package");
    lua_getfield(m_lua, -1, "searchers");
    lua_rawgeti(m_lua, -1, 2); // original file searcher
    lua_pushlightuserdata(m_lua, this);
    lua_pushcclosure(
        m_lua,
        [](lua_State* L) -> int {
            // upvalue 1: original searcher, upvalue 2: CConfigManager*
            auto*       self = sc<CConfigManager*>(lua_touserdata(L, lua_upvalueindex(2)));
            std::string moduleName;
            if (lua_isstring(L, 1))
                moduleName = lua_tostring(L, 1);

            if (isExplicitRequirePath(moduleName) && !hasGlobMeta(moduleName)) {
                const auto resolved = resolveExplicitLuaRequireFile(self, moduleName);
                if (resolved) {
                    trackConfigPath(self, *resolved);

                    if (luaL_loadfile(L, resolved->c_str()) != LUA_OK)
                        return luaL_error(L, "error loading module '%s' from file '%s':\n\t%s", moduleName.c_str(), resolved->c_str(), lua_tostring(L, -1));

                    lua_pushstring(L, resolved->c_str());
                    return 2;
                }
            }

            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushvalue(L, 1); // module name
            lua_call(L, 1, 2);   // -> loader?, filename?
            if (lua_isfunction(L, -2) && lua_isstring(L, -1)) {
                trackConfigPath(self, lua_tostring(L, -1));
            }
            return 2;
        },
        2);
    lua_rawseti(m_lua, -2, 2); // replace package.searchers[2]
    lua_pop(m_lua, 2);         // pop searchers, package

    // hook print function to print to hyprctl repl instead
    lua_getglobal(m_lua, "print");
    lua_pushcclosure(
        m_lua,
        [](lua_State* L) -> int {
            auto* mgr    = CConfigManager::fromLuaState(L);
            int   nstack = lua_gettop(L);
            if (!mgr->isREPL()) {
                // call original print function from upvalue if not repl
                lua_pushvalue(L, lua_upvalueindex(1));
                lua_insert(L, 1);
                lua_call(L, nstack, LUA_MULTRET);
            } else if (nstack > 0) {
                std::string out;
                for (int i = 1; i <= nstack; ++i) {
                    out += std::format("{}\t", luaL_tolstring(L, i, nullptr));
                    lua_pop(L, 1);
                }
                lua_pop(L, nstack);
                if (!out.empty())
                    out.pop_back();
                mgr->m_prints.emplace_back(out);
            }
            return 0;
        },
        1);
    lua_setglobal(m_lua, "print");
}

void CConfigManager::init() {
    reinitLuaState();

    reload();
}

uint32_t CConfigManager::lastChangeMask() const {
    return m_lastChangeMask;
}

CConfigManager::SConfigDomainHashes CConfigManager::computeDomainHashes() const {
    SConfigDomainHashes hashes{
        .monitors   = FNV_OFFSET,
        .input      = FNV_OFFSET,
        .decoration = FNV_OFFSET,
        .blur       = FNV_OFFSET,
        .animations = FNV_OFFSET,
        .xwayland   = FNV_OFFSET,
        .layout     = FNV_OFFSET,
        .misc       = FNV_OFFSET,
    };

    auto hashSlot = [&](eConfigChangeFlags flag) -> uint64_t& {
        switch (flag) {
            case CONFIG_CHANGE_MONITORS: return hashes.monitors;
            case CONFIG_CHANGE_INPUT: return hashes.input;
            case CONFIG_CHANGE_DECORATION: return hashes.decoration;
            case CONFIG_CHANGE_BLUR: return hashes.blur;
            case CONFIG_CHANGE_ANIMATIONS: return hashes.animations;
            case CONFIG_CHANGE_XWAYLAND: return hashes.xwayland;
            case CONFIG_CHANGE_LAYOUT: return hashes.layout;
            default: return hashes.misc;
        }
    };

    std::vector<std::pair<std::string_view, ILuaConfigValue*>> sortedValues;
    sortedValues.reserve(m_configValues.size());
    for (const auto& [key, val] : m_configValues) {
        if (val)
            sortedValues.emplace_back(key, val.get());
    }
    std::ranges::sort(sortedValues, [](const auto& a, const auto& b) { return a.first < b.first; });

    for (const auto& [key, val] : sortedValues) {
        auto& slot = hashSlot(classifyConfigDomain(key));
        hashBytes(slot, key);
        hashBytes(slot, val->toString());
    }

    if (Config::monitorRuleMgr()) {
        const auto& rules = Config::monitorRuleMgr()->all();
        hashPod(hashes.monitors, rules.size());
        for (const auto& rule : rules) {
            hashBytes(hashes.monitors, rule.m_name);
            hashPod(hashes.monitors, rule.m_autoDir);
            hashPod(hashes.monitors, rule.m_resolution.x);
            hashPod(hashes.monitors, rule.m_resolution.y);
            hashPod(hashes.monitors, rule.m_offset.x);
            hashPod(hashes.monitors, rule.m_offset.y);
            hashPod(hashes.monitors, rule.m_scale);
            hashPod(hashes.monitors, rule.m_refreshRate);
            hashPod(hashes.monitors, rule.m_disabled);
            hashPod(hashes.monitors, rule.m_transform);
            hashBytes(hashes.monitors, rule.m_mirrorOf);
            hashPod(hashes.monitors, rule.m_enable10bit);
            hashPod(hashes.monitors, rule.m_cmType);
            hashPod(hashes.monitors, rule.m_sdrEotf);
            hashPod(hashes.monitors, rule.m_sdrSaturation);
            hashPod(hashes.monitors, rule.m_sdrBrightness);
            hashPod(hashes.monitors, rule.m_reservedArea.top());
            hashPod(hashes.monitors, rule.m_reservedArea.right());
            hashPod(hashes.monitors, rule.m_reservedArea.bottom());
            hashPod(hashes.monitors, rule.m_reservedArea.left());
            hashBytes(hashes.monitors, rule.m_iccFile);
            hashPod(hashes.monitors, rule.m_supportsWideColor);
            hashPod(hashes.monitors, rule.m_supportsHDR);
            hashPod(hashes.monitors, rule.m_sdrMinLuminance);
            hashPod(hashes.monitors, rule.m_sdrMaxLuminance);
            hashPod(hashes.monitors, rule.m_minLuminance);
            hashPod(hashes.monitors, rule.m_maxLuminance);
            hashPod(hashes.monitors, rule.m_maxAvgLuminance);
            hashOptPod(hashes.monitors, rule.m_vrr);
            hashPod(hashes.monitors, rule.m_drmMode.clock);
            hashPod(hashes.monitors, rule.m_drmMode.hdisplay);
            hashPod(hashes.monitors, rule.m_drmMode.hsync_start);
            hashPod(hashes.monitors, rule.m_drmMode.hsync_end);
            hashPod(hashes.monitors, rule.m_drmMode.htotal);
            hashPod(hashes.monitors, rule.m_drmMode.hskew);
            hashPod(hashes.monitors, rule.m_drmMode.vdisplay);
            hashPod(hashes.monitors, rule.m_drmMode.vsync_start);
            hashPod(hashes.monitors, rule.m_drmMode.vsync_end);
            hashPod(hashes.monitors, rule.m_drmMode.vtotal);
            hashPod(hashes.monitors, rule.m_drmMode.vscan);
            hashPod(hashes.monitors, rule.m_drmMode.vrefresh);
            hashPod(hashes.monitors, rule.m_drmMode.flags);
            hashPod(hashes.monitors, rule.m_drmMode.type);
            hashBytes(hashes.monitors, std::string_view{rule.m_drmMode.name, strnlen(rule.m_drmMode.name, DRM_DISPLAY_MODE_LEN)});
        }
    }

    if (!m_deviceConfigs.empty()) {
        std::vector<std::string_view> devNames;
        devNames.reserve(m_deviceConfigs.size());
        for (const auto& [devName, _] : m_deviceConfigs)
            devNames.emplace_back(devName);
        std::ranges::sort(devNames);

        for (const auto devName : devNames) {
            hashBytes(hashes.input, devName);
            const auto&                                                devCfg = m_deviceConfigs.at(std::string{devName});
            std::vector<std::pair<std::string_view, ILuaConfigValue*>> fields;
            fields.reserve(devCfg.values.size());
            for (const auto& [fieldName, val] : devCfg.values) {
                if (val)
                    fields.emplace_back(fieldName, val.get());
            }
            std::ranges::sort(fields, [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& [fieldName, val] : fields) {
                hashBytes(hashes.input, fieldName);
                hashPod(hashes.input, val->setByUser());
                hashBytes(hashes.input, val->toString());
            }
        }
    }

    if (Config::animationTree()) {
        const auto&                                                                                     anims = Config::animationTree()->getAnimationConfig();
        std::vector<std::pair<std::string_view, const Hyprutils::Animation::SAnimationPropertyConfig*>> sortedAnims;
        sortedAnims.reserve(anims.size());
        for (const auto& [name, cfg] : anims) {
            if (cfg)
                sortedAnims.emplace_back(name, cfg.get());
        }
        std::ranges::sort(sortedAnims, [](const auto& a, const auto& b) { return a.first < b.first; });

        for (const auto& [name, cfg] : sortedAnims) {
            hashBytes(hashes.animations, name);
            hashPod(hashes.animations, cfg->overridden);
            hashPod(hashes.animations, cfg->internalEnabled);
            hashPod(hashes.animations, cfg->internalSpeed);
            hashBytes(hashes.animations, cfg->internalBezier);
            hashBytes(hashes.animations, cfg->internalStyle);
        }
    }

    if (Animation::mgr()) {
        const auto&                                                                         beziers = Animation::mgr()->getAllBeziers();
        std::vector<std::pair<std::string_view, const Hyprutils::Animation::CBezierCurve*>> sortedBeziers;
        sortedBeziers.reserve(beziers.size());
        for (const auto& [name, curve] : beziers)
            sortedBeziers.emplace_back(name, curve.get());
        std::ranges::sort(sortedBeziers, [](const auto& a, const auto& b) { return a.first < b.first; });

        hashPod(hashes.animations, sortedBeziers.size());
        for (const auto& [name, curve] : sortedBeziers) {
            hashBytes(hashes.animations, name);
            if (!curve) {
                hashPod(hashes.animations, false);
                continue;
            }
            hashPod(hashes.animations, true);
            const auto& pts = curve->getControlPoints();
            hashPod(hashes.animations, pts.size());
            for (const auto& pt : pts) {
                hashPod(hashes.animations, pt.x == 0.0 ? 0.0 : pt.x);
                hashPod(hashes.animations, pt.y == 0.0 ? 0.0 : pt.y);
            }
        }
    }

    if (Config::workspaceRuleMgr()) {
        const auto& wsRules = Config::workspaceRuleMgr()->getAllWorkspaceRules();
        uint64_t    wsHash  = FNV_OFFSET;
        hashPod(wsHash, wsRules.size());
        for (const auto& r : wsRules) {
            if (!r)
                continue;
            hashPod(wsHash, r->isEnabled());
            hashBytes(wsHash, r->m_monitor);
            hashBytes(wsHash, r->m_workspaceString);
            hashOptPod(wsHash, r->m_isDefault);
            hashOptPod(wsHash, r->m_isPersistent);
            hashOptGap(wsHash, r->m_gapsIn);
            hashOptGap(wsHash, r->m_gapsOut);
            hashOptGap(wsHash, r->m_floatGaps);
            hashOptPod(wsHash, r->m_borderSize);
            hashOptPod(wsHash, r->m_decorate);
            hashOptPod(wsHash, r->m_noRounding);
            hashOptPod(wsHash, r->m_noBorder);
            hashOptPod(wsHash, r->m_noShadow);
            hashOptString(wsHash, r->m_onCreatedEmptyRunCmd);
            hashOptString(wsHash, r->m_defaultName);
            hashOptString(wsHash, r->m_layout);
            hashPod(wsHash, r->m_layoutopts.size());
            for (const auto& [k, v] : r->m_layoutopts) {
                hashBytes(wsHash, k);
                hashBytes(wsHash, v);
            }
            hashOptString(wsHash, r->m_animationStyle);
        }
        hashPod(hashes.layout, wsHash);
        hashPod(hashes.monitors, wsHash);
    }

    if (Desktop::Rule::ruleEngine()) {
        uint64_t winRulesHash   = FNV_OFFSET;
        uint64_t layerRulesHash = FNV_OFFSET;
        size_t   winRuleCount   = 0;
        size_t   layerRuleCount = 0;

        for (const auto& rule : Desktop::Rule::ruleEngine()->rules()) {
            if (!rule || rule->isExecRule())
                continue;

            if (rule->type() == Desktop::Rule::RULE_TYPE_WINDOW) {
                ++winRuleCount;
                const auto winRule = reinterpretPointerCast<Desktop::Rule::CWindowRule>(rule);
                hashRuleBase(winRulesHash, rule);
                const auto& effects = winRule->effects();
                hashPod(winRulesHash, effects.size());
                for (const auto& eff : effects)
                    hashWindowRuleEffect(winRulesHash, eff);
            } else if (rule->type() == Desktop::Rule::RULE_TYPE_LAYER) {
                ++layerRuleCount;
                const auto layerRule = reinterpretPointerCast<Desktop::Rule::CLayerRule>(rule);
                hashRuleBase(layerRulesHash, rule);
                const auto& effects = layerRule->effects();
                hashPod(layerRulesHash, effects.size());
                for (const auto& eff : effects)
                    hashLayerRuleEffect(layerRulesHash, eff);
            }
        }

        hashPod(winRulesHash, winRuleCount);
        hashPod(hashes.decoration, winRulesHash);
        hashPod(hashes.layout, winRulesHash);

        hashPod(layerRulesHash, layerRuleCount);
        hashPod(hashes.decoration, layerRulesHash);
    }

    {
        std::vector<std::string_view> decoNames;
        decoNames.reserve(m_luaDecorations.size());
        for (const auto& name : m_luaDecorations)
            decoNames.emplace_back(name);
        std::ranges::sort(decoNames);

        hashPod(hashes.decoration, decoNames.size());
        for (const auto name : decoNames) {
            hashBytes(hashes.decoration, name);
            if (Toolkit::decorations()) {
                if (const auto* prov = Toolkit::decorations()->provider(std::string{name})) {
                    const auto& spec = prov->spec();
                    hashPod(hashes.decoration, spec.edge);
                    hashPod(hashes.decoration, spec.size);
                    hashPod(hashes.decoration, spec.priority);
                    hashPod(hashes.decoration, spec.reserved);
                    hashPod(hashes.decoration, spec.layer);
                    hashPod(hashes.decoration, spec.input);
                }
            }
        }
    }

    {
        std::vector<std::string_view> layoutNames;
        layoutNames.reserve(m_luaLayoutProviders.size());
        for (const auto& prov : m_luaLayoutProviders) {
            if (prov)
                layoutNames.emplace_back(prov->name);
        }
        std::ranges::sort(layoutNames);

        hashPod(hashes.layout, layoutNames.size());
        for (const auto name : layoutNames)
            hashBytes(hashes.layout, name);
    }

    return hashes;
}

uint32_t CConfigManager::diffDomainHashes(const SConfigDomainHashes& prev, const SConfigDomainHashes& next) {
    uint32_t mask = CONFIG_CHANGE_NONE;
    if (prev.monitors != next.monitors)
        mask |= CONFIG_CHANGE_MONITORS;
    if (prev.input != next.input)
        mask |= CONFIG_CHANGE_INPUT;
    if (prev.decoration != next.decoration)
        mask |= CONFIG_CHANGE_DECORATION;
    if (prev.blur != next.blur)
        mask |= CONFIG_CHANGE_BLUR;
    if (prev.animations != next.animations)
        mask |= CONFIG_CHANGE_ANIMATIONS;
    if (prev.xwayland != next.xwayland)
        mask |= CONFIG_CHANGE_XWAYLAND;
    if (prev.layout != next.layout)
        mask |= CONFIG_CHANGE_LAYOUT;
    if (prev.misc != next.misc)
        mask |= CONFIG_CHANGE_MISC;
    return mask;
}

void CConfigManager::reload() {
    Event::bus()->m_events.config.preReload.emit();

    const SConfigDomainHashes     preHashes = m_isFirstLaunch ? SConfigDomainHashes{} : computeDomainHashes();

    Hyprutils::Utils::CScopeGuard x([this] {
        m_isParsingConfig = false;
        m_isFirstLaunch   = false;
    });
    m_isParsingConfig = true;

    m_mainConfigPath = Supplementary::Jeremy::getMainConfigPath()->path;

    // reset tracked paths; the searcher hook will re-populate them as require() runs
    m_configPaths.clear();
    m_configPaths.emplace_back(m_mainConfigPath);

    // phase 1: check syntax before clearing any state, so a broken syntax
    // doesn't entirely fucking nuke the config and leave the user
    // with no binds.
    //
    // this won't help if they are launching hyprland,
    // which will be handled with emergency pcall
    auto phase1Load = [this]() -> bool {
        // clear package.loaded for user modules so require() re-executes them and
        // the searcher hook can re-track their paths.
        lua_getglobal(m_lua, "package");
        lua_getfield(m_lua, -1, "loaded");
        static constexpr std::string_view STDLIB[] = {"_G", "coroutine", "debug", "io", "math", "os", "package", "string", "table", "utf8", "bit32", "jit"};
        lua_pushnil(m_lua);
        while (lua_next(m_lua, -2)) {
            lua_pop(m_lua, 1); // pop value, keep key
            if (lua_isstring(m_lua, -1)) {
                std::string_view mod  = lua_tostring(m_lua, -1);
                bool             skip = false;
                for (const auto& s : STDLIB) {
                    if (mod == s) {
                        skip = true;
                        break;
                    }
                }
                if (!skip) {
                    lua_pushvalue(m_lua, -1); // dup key
                    lua_pushnil(m_lua);
                    lua_settable(m_lua, -4); // package.loaded[key] = nil
                }
            }
        }
        lua_pop(m_lua, 2); // pop loaded, package

        if (luaL_loadfile(m_lua, m_mainConfigPath.c_str()) != LUA_OK) {
            clearDeprecations();
            m_errors.clear();
            addError(lua_tostring(m_lua, -1));
            lua_pop(m_lua, 1);
            return false;
        }

        return true;
    };

    if (!phase1Load()) {
        m_lastConfigVerificationWasSuccessful = false;
        m_lastChangeMask                      = m_isFirstLaunch ? CONFIG_CHANGE_ALL : CONFIG_CHANGE_NONE;
        postConfigReload();
        return;
    }

    // phase 2: syntax is valid, reset and load.
    const bool hadPendingMonitorReload = Config::monitorRuleMgr() && Config::monitorRuleMgr()->reloadScheduled();
    Config::animationTree()->reset();
    Config::workspaceRuleMgr()->clear();
    Config::monitorRuleMgr()->clear();
    Desktop::Rule::ruleEngine()->clearAllRules();
    Input::Trackpad::gestures()->clearGestures();
    cleanTimers();
    clearLuaLayoutProviders();
    clearLuaDecorationProviders();
    clearDeprecations();
    m_luaWindowRules.clear();
    m_luaLayerRules.clear();
    m_errors.clear();
    m_deviceConfigs.clear();
    m_registeredPlugins.clear();
    m_eventHandler->clearEvents();

    if (Keybinds::mgr())
        Keybinds::mgr()->clearBinds();

    // refresh lua state so we get rid of any stale state
    reinitLuaState();

    // restart phase 1 load, because our state is gone now.
    if (!phase1Load()) {
        m_lastConfigVerificationWasSuccessful = false;
        m_lastChangeMask                      = m_isFirstLaunch ? CONFIG_CHANGE_ALL : diffDomainHashes(preHashes, computeDomainHashes());
        postConfigReload();
        return;
    }

    // re-register plugin functions
    reregisterLuaPluginFns();

    for (const auto& v : m_configValues) {
        v.second->reset();
        v.second->resetSetByUser();
    }

    lua_pushcfunction(m_lua, [](lua_State* L) -> int {
        luaL_traceback(L, L, lua_tostring(L, 1), 1);
        return 1;
    });
    lua_insert(m_lua, 1);

    if (m_caller->guardedPCall(m_lua, 0, 0, 1, CLuaCaller::LUA_TIMEOUT_CONFIG_RELOAD_MS, "config reload") != LUA_OK) {
        addError(lua_tostring(m_lua, -1));
        lua_pop(m_lua, 1);
        m_lastConfigVerificationWasSuccessful = false;
    } else
        m_lastConfigVerificationWasSuccessful = m_errors.empty();

    lua_remove(m_lua, 1);

    // collect stale userdata after reload so HL.Notification __gc can
    // promptly release pause leases from dropped references
    lua_gc(m_lua, LUA_GCCOLLECT, 0);

    if (m_isFirstLaunch)
        m_lastChangeMask = CONFIG_CHANGE_ALL;
    else
        m_lastChangeMask = diffDomainHashes(preHashes, computeDomainHashes());

    if (!m_isFirstLaunch && !hadPendingMonitorReload && (m_lastChangeMask & CONFIG_CHANGE_MONITORS) == 0 && Config::monitorRuleMgr())
        Config::monitorRuleMgr()->cancelScheduledReload();

    postConfigReload();
}

void CConfigManager::postConfigReload() {
    static auto PSUPPRESSERRORS = CConfigValue<Config::INTEGER>("debug.suppress_errors");
    static auto PXWAYLAND       = CConfigValue<Config::INTEGER>("xwayland.enabled");
    static auto PMANUALCRASH    = CConfigValue<Config::INTEGER>("debug.manual_crash");
    static auto PENABLESTDOUT   = CConfigValue<Config::INTEGER>("debug.enable_stdout_logs");
    static auto PAUTOGENERATED  = CConfigValue<Config::INTEGER>("autogenerated");

    if ((m_lastChangeMask & (CONFIG_CHANGE_DECORATION | CONFIG_CHANGE_BLUR | CONFIG_CHANGE_LAYOUT | CONFIG_CHANGE_MONITORS)) != 0 && Desktop::windowState()) {
        for (auto const& w : Desktop::windowState()->windows()) {
            w->presentation().uncacheDecorations();
        }
    }

    const bool emergencyModeTripped = !m_errors.empty() && Keybinds::mgr()->registry().empty();

    if (emergencyModeTripped)
        luaL_dostring(m_lua, EMERGENCY_PCALL);

    // parseError will be displayed next frame
    if (!m_errors.empty() && !*PSUPPRESSERRORS) {
        std::string errorStr;

        if (emergencyModeTripped) {
            errorStr = "⚠ Emergency mode tripped: A lua config error resulted in no binds being registered. Emergency binds active: SUPER + Q → any known terminal, SUPER + R "
                       "→ hyprland-run, SUPER + M → Exit\n";
        }

        errorStr += "Your config has errors:\n";

        for (const auto& e : m_errors) {
            errorStr += std::format("{}\n", e);

            if (std::ranges::count(errorStr, '\n') > 15) {
                errorStr += "... more";
                break;
            }
        }

        if (!errorStr.empty() && errorStr.back() == '\n')
            errorStr.pop_back();

        ErrorOverlay::overlay()->queueCreate(errorStr, ErrorOverlay::Colors::ERROR);
    } else if (*PAUTOGENERATED)
        ErrorOverlay::overlay()->queueCreate(
            std::format("Warning: You're using an autogenerated config! Edit the config file to get rid of this message. (config file: {} )\nSUPER+Q -> kitty (if it doesn't "
                        "launch, make sure it's installed or choose a different terminal in the config)\nSUPER+M -> exit Hyprland",
                        getMainConfigPath()),
            ErrorOverlay::Colors::WARNING);
    else
        ErrorOverlay::overlay()->destroy();

    // Set the modes for all monitors as we configured them
    // not on first launch because monitors might not exist yet
    // and they'll be taken care of in the newMonitor event
    if (!m_isFirstLaunch) {
        if ((m_lastChangeMask & CONFIG_CHANGE_MONITORS) != 0 && Config::monitorRuleMgr()) {
            Config::monitorRuleMgr()->scheduleReload();
            Config::monitorRuleMgr()->ensureMonitorStatus();
            Config::monitorRuleMgr()->ensureVRR();
        }

        // splash options can change without a monitor rule change, re-render it lazily
        if ((m_lastChangeMask & (CONFIG_CHANGE_MONITORS | CONFIG_CHANGE_MISC)) != 0 && State::monitorState()) {
            for (const auto& m : State::monitorState()->allMonitors()) {
                if (!m)
                    continue;

                m->m_splash.reset();
            }
        }
    }

#ifndef NO_XWAYLAND
    if (m_isFirstLaunch || (m_lastChangeMask & CONFIG_CHANGE_XWAYLAND) != 0) {
        Core::compositor()->m_wantsXwayland = *PXWAYLAND;
        // enable/disable xwayland usage
        if (!m_isFirstLaunch &&
            XWayland::
                xwayland() /* XWayland has to be initialized by Core::CCompositor::initManagers for this to make sense, and it doesn't have to be (e.g. very early plugin load) */) {
            bool prevEnabledXwayland = XWayland::xwayland()->enabled();
            if (Core::compositor()->m_wantsXwayland != prevEnabledXwayland)
                XWayland::xwayland() = makeUnique<XWayland::CXWayland>(Core::compositor()->m_wantsXwayland);
        } else
            Core::compositor()->m_wantsXwayland = *PXWAYLAND;
    }
#endif

    if (*PMANUALCRASH && !m_manualCrashInitiated) {
        m_manualCrashInitiated = true;
        Notification::overlay()->addNotification("Manual crash has been set up. Set debug.manual_crash back to 0 in order to crash the compositor.", CHyprColor(0), 5000,
                                                 ICON_INFO);
    } else if (m_manualCrashInitiated && !*PMANUALCRASH) {
        // cowabunga it is
        Render::renderer()->initiateManualCrash();
    }

    auto disableStdout = !*PENABLESTDOUT;
    if (disableStdout && m_isFirstLaunch)
        LOG(Log::DEBUG,
            "Disabling stdout logs (debug.enable_stdout_logs = 0). "
            "Further logs will be written to {}",
            Core::compositor()->m_instancePath + (ISDEBUG ? "/hyprlandd.log" : "/hyprland.log"));

    handlePluginLoads();

    if (Config::Supplementary::refresher()) {
        Supplementary::PropRefreshBits refreshBits = Supplementary::REFRESH_CONFIG_WATCHER;
        if (m_isFirstLaunch) {
            refreshBits = Supplementary::REFRESH_ALL;
        } else {
            if (m_lastChangeMask & CONFIG_CHANGE_MONITORS)
                refreshBits |= Supplementary::REFRESH_MONITOR_STATES;
            if (m_lastChangeMask & CONFIG_CHANGE_INPUT)
                refreshBits |= Supplementary::REFRESH_INPUT_DEVICES | Supplementary::REFRESH_CURSOR_ZOOMS;
            if (m_lastChangeMask & CONFIG_CHANGE_BLUR)
                refreshBits |= Supplementary::REFRESH_BLUR_FB;
            if (m_lastChangeMask & CONFIG_CHANGE_DECORATION)
                refreshBits |=
                    Supplementary::REFRESH_WINDOW_STATES | Supplementary::REFRESH_SCREEN_SHADER | Supplementary::REFRESH_GRADIENTS_GROUPBAR | Supplementary::REFRESH_BLUR_FB;
            if (m_lastChangeMask & CONFIG_CHANGE_LAYOUT)
                refreshBits |= Supplementary::REFRESH_LAYOUTS | Supplementary::REFRESH_WINDOW_STATES;
        }
        Config::Supplementary::refresher()->scheduleRefresh(refreshBits);
    }

    Event::bus()->m_events.config.reloaded.emit();
    if (!Core::compositor()->m_onlyConfigVerification && IPC::Socket2::sock())
        IPC::Socket2::sock()->postEvent({"configreloaded", ""});
}

void CConfigManager::addError(std::string&& str) {
    if (m_isParsingConfig) {
        m_errors.emplace_back(std::move(str));
        return;
    }

    if (m_isEvaluating) {
        m_evalErrors.emplace_back(std::move(str));
        return;
    }

    // pop a notification
    Notification::overlay()->addNotification(std::format("Runtime error in lua:\n{}", std::move(str)), 0, 5000, ICON_WARNING);
}

void CConfigManager::addEvalIssue(const Config::SConfigError& err) {
    if (!m_isEvaluating)
        return;

    if (err.level == eConfigErrorLevel::WARNING || err.level == eConfigErrorLevel::INFO)
        m_evalIssues.emplace_back(err);
}

std::optional<std::string> CConfigManager::eval(const std::string& code, bool repl) {
    if (!m_lua)
        return "error: lua state not initialized";

    m_evalErrors.clear();
    m_evalIssues.clear();
    m_prints.clear();
    m_isEvaluating = true;
    m_isREPL       = repl;

    const int                     STACK_BASE = lua_gettop(m_lua);
    Hyprutils::Utils::CScopeGuard x([this, STACK_BASE] {
        lua_settop(m_lua, STACK_BASE);
        m_isEvaluating = false;
        m_isREPL       = false;
    });

    const auto                    errCode = luaL_loadstring(m_lua, code.starts_with("return") ? code.c_str() : std::format("return {};", code).c_str());
    if (errCode != LUA_OK) {
        lua_pop(m_lua, 1);
        if (luaL_loadstring(m_lua, code.c_str()) != LUA_OK) {
            std::string err = lua_tostring(m_lua, -1);
            lua_pop(m_lua, 1);
            return std::format("error: {} {}", errCode, err);
        }
    }

    if (m_caller->guardedPCall(m_lua, 0, LUA_MULTRET, 0, CLuaCaller::LUA_TIMEOUT_EVAL_MS, "hyprctl eval") != LUA_OK) {
        std::string err = m_caller->errorToString(m_lua, -1);
        lua_pop(m_lua, 1);
        return std::format("error: {}", err);
    } else if (lua_gettop(m_lua) > STACK_BASE) {
        // print returned values to repl
        int         nstack = lua_gettop(m_lua);
        std::string out;
        for (int i = STACK_BASE + 1; i <= nstack; ++i) {
            lua_pushcfunction(m_lua, [](lua_State* L) {
                luaL_tolstring(L, 1, nullptr);
                return 1;
            });
            lua_pushvalue(m_lua, i);

            if (m_caller->guardedPCall(m_lua, 1, 1, 0, CLuaCaller::LUA_TIMEOUT_EVAL_MS, "hyprctl eval __tostring") != LUA_OK)
                return std::format("error: {}", m_caller->errorToString(m_lua, -1));

            out += std::format("{}\t", lua_tostring(m_lua, -1));
            lua_pop(m_lua, 1);
        }
        lua_pop(m_lua, nstack - STACK_BASE);
        out.pop_back();
        m_prints.emplace_back(out);
    }

    if (!m_prints.empty() && repl) {
        std::string out;
        for (auto& line : m_prints)
            out += std::format("{}\n", line);
        out.pop_back();
        return out;
    }

    if (!m_evalErrors.empty() || !m_evalIssues.empty()) {
        std::string out;
        out.reserve(256);

        for (size_t i = 0; i < m_evalErrors.size(); ++i) {
            out += "error: ";
            out += m_evalErrors.at(i);
            out += "\n";
        }

        for (const auto& issue : m_evalIssues) {
            out += std::format("{}: {}", Config::toString(issue.level), issue.message);
            out += "\n";
        }

        out.pop_back();

        return out;
    }

    m_evalErrors.clear();
    m_evalIssues.clear();
    m_prints.clear();

    return std::nullopt;
}

std::string CConfigManager::verify() {
    if (m_errors.empty())
        return "config ok";

    std::string fullStr = "";
    for (const auto& e : m_errors) {
        fullStr += e;
        fullStr += "\n";
    }

    fullStr.pop_back();
    return fullStr;
}

static std::string normalizeDeviceName(const std::string& dev) {
    auto copy = dev;
    std::ranges::replace(copy, ' ', '-');
    return copy;
}

ILuaConfigValue* CConfigManager::findDeviceValue(const std::string& dev, const std::string& field) {
    const auto devIt = m_deviceConfigs.find(dev);
    if (devIt == m_deviceConfigs.end())
        return nullptr;
    const auto valIt = devIt->second.values.find(field);
    return valIt != devIt->second.values.end() ? valIt->second.get() : nullptr;
}

int CConfigManager::getDeviceInt(const std::string& dev, const std::string& field, const std::string& fb) {
    std::string fallback = luaConfigValueName(fb);
    if (auto* v = findDeviceValue(normalizeDeviceName(dev), luaConfigValueName(field)); v && v->setByUser())
        return v->asInt();
    if (!fallback.empty() && m_configValues.contains(fallback))
        return m_configValues.at(fallback)->asInt();
    return 0;
}

float CConfigManager::getDeviceFloat(const std::string& dev, const std::string& field, const std::string& fb) {
    std::string fallback = luaConfigValueName(fb);
    if (auto* v = findDeviceValue(normalizeDeviceName(dev), luaConfigValueName(field)); v && v->setByUser())
        return v->asFloat();
    if (!fallback.empty() && m_configValues.contains(fallback))
        return m_configValues.at(fallback)->asFloat();
    return 0.F;
}

Vector2D CConfigManager::getDeviceVec(const std::string& dev, const std::string& field, const std::string& fb) {
    std::string fallback = luaConfigValueName(fb);
    auto        toVec    = [](const Config::VEC2& v) -> Vector2D { return {v.x, v.y}; };
    if (auto* v = findDeviceValue(normalizeDeviceName(dev), luaConfigValueName(field)); v && v->setByUser())
        return toVec(v->asVec2());
    if (!fallback.empty() && m_configValues.contains(fallback))
        return toVec(m_configValues.at(fallback)->asVec2());
    return {0, 0};
}

std::string CConfigManager::getDeviceString(const std::string& dev, const std::string& field, const std::string& fb) {
    std::string fallback = luaConfigValueName(fb);
    auto        clean    = [](const Config::STRING& s) -> std::string { return s == STRVAL_EMPTY ? "" : s; };
    if (auto* v = findDeviceValue(normalizeDeviceName(dev), luaConfigValueName(field)); v && v->setByUser())
        return clean(v->asString());
    if (!fallback.empty() && m_configValues.contains(fallback))
        return clean(m_configValues.at(fallback)->asString());
    return "";
}

bool CConfigManager::deviceConfigExplicitlySet(const std::string& dev, const std::string& field) {
    auto v = findDeviceValue(normalizeDeviceName(dev), luaConfigValueName(field));
    return v && v->setByUser();
}

bool CConfigManager::deviceConfigExists(const std::string& dev) {
    return m_deviceConfigs.contains(normalizeDeviceName(dev));
}

SConfigOptionReply CConfigManager::getConfigValue(const std::string& s) {

    if (m_configValues.contains(s)) {

        auto& cv = m_configValues[s];

        m_configPtrMap[s] = cv->data();

        return SConfigOptionReply{.dataptr = cc<void* const*>(&m_configPtrMap.at(s)), .type = cv->underlying(), .setByUser = cv->setByUserPtr()};
    }

    std::string s2 = luaConfigValueName(s);

    if (!m_configValues.contains(s2))
        return SConfigOptionReply{.dataptr = nullptr};

    auto& cv = m_configValues[s2];

    m_configPtrMap[s2] = cv->data();

    return SConfigOptionReply{.dataptr = cc<void* const*>(&m_configPtrMap.at(s2)), .type = cv->underlying(), .setByUser = cv->setByUserPtr()};
}

std::string CConfigManager::getMainConfigPath() {
    return m_mainConfigPath;
}

std::string CConfigManager::getErrors() {
    std::string errStr;
    for (const auto& e : m_errors) {
        errStr += std::format("{}\n", e);
    }

    if (!errStr.empty())
        errStr.pop_back();

    return errStr;
}

std::string CConfigManager::getConfigString() {
    return "Not supported under lua";
}

std::string CConfigManager::currentConfigPath() {
    return m_mainConfigPath;
}

const std::vector<std::string>& CConfigManager::getConfigPaths() {
    return m_configPaths;
}

std::expected<void, std::string> CConfigManager::generateDefaultConfig(const std::filesystem::path& path, bool safeMode) {
    std::string parentPath = std::filesystem::path(path).parent_path();

    if (!parentPath.empty()) {
        std::error_code ec;
        bool            created = std::filesystem::create_directories(parentPath, ec);
        if (ec) {
            LOG(Log::ERR, "Couldn't create config home directory ({}): {}", ec.message(), parentPath);
            return std::unexpected("Config could not be generated.");
        }
        if (created)
            LOG(Log::WARN, "Creating config home directory");
    }

    LOG(Log::WARN, "No config file found; attempting to generate.");
    std::ofstream ofs;
    ofs.open(path, std::ios::trunc);

    if (!ofs.good())
        return std::unexpected("Config could not be generated.");

    if (!safeMode) {
        ofs << AUTOGENERATED_PREFIX_LUA;
        ofs << EXAMPLE_CONFIG_LUA;
    } else {
        std::string n = std::string{EXAMPLE_CONFIG_LUA};
        replaceInString(n, std::string{SAFE_MODE_MENU_FROM}, std::string{SAFE_MODE_MENU_TO});
        ofs << n;
    }

    ofs.close();

    if (ofs.fail())
        return std::unexpected("Config could not be generated.");

    return {};
}

void CConfigManager::handlePluginLoads() {
    if (!Plugins::system())
        return;

    bool pluginsChanged = false;
    Plugins::system()->updateConfigPlugins(m_registeredPlugins, pluginsChanged);

    if (pluginsChanged) {
        ErrorOverlay::overlay()->destroy();
        reload();
    }
}

bool CConfigManager::configLoaded() {
    return !(m_isFirstLaunch || m_isParsingConfig);
}

bool CConfigManager::configVerifPassed() {
    return m_lastConfigVerificationWasSuccessful;
}

std::string CConfigManager::luaConfigValueName(const std::string& s) {
    std::string cpy = s;
    std::ranges::replace(cpy, ':', '.');
    std::ranges::replace(cpy, '-', '_');
    return cpy;
}

bool CConfigManager::isFirstLaunch() const {
    return m_isFirstLaunch;
}

std::expected<void, std::string> CConfigManager::registerPluginValue(void* handle, SP<Config::Values::IValue> value) {

    const auto NAME = luaConfigValueName(value->name());

    if (m_configValues.contains(NAME))
        return std::unexpected("name collision: already registered");

    auto val = fromGenericValue(value);

    if (!val)
        return std::unexpected("unsupported value type");

    m_configValues.emplace(NAME, std::move(val));

    m_pluginValues[handle].emplace_back(NAME);

    return {};
}

std::expected<void, std::string> CConfigManager::registerPluginLuaFunctionInState(uint64_t id, const std::string& namespace_, const std::string& name) {
    if (!m_lua)
        return std::unexpected("lua state not initialized");

    lua_getglobal(m_lua, "hl");
    if (!lua_istable(m_lua, -1)) {
        lua_pop(m_lua, 1);
        return std::unexpected("missing global table 'hl'");
    }

    lua_getfield(m_lua, -1, "plugin");
    if (!lua_istable(m_lua, -1)) {
        lua_pop(m_lua, 2);
        return std::unexpected("missing global table 'hl.plugin'");
    }

    const int pluginTableIdx = lua_gettop(m_lua);

    lua_getfield(m_lua, pluginTableIdx, namespace_.c_str());
    if (lua_isnil(m_lua, -1)) {
        lua_pop(m_lua, 1);
        lua_newtable(m_lua);
        lua_pushvalue(m_lua, -1);
        lua_setfield(m_lua, pluginTableIdx, namespace_.c_str());
    } else if (!lua_istable(m_lua, -1)) {
        lua_pop(m_lua, 3);
        return std::unexpected(std::format("hl.plugin.{} already exists and is not a namespace table", namespace_));
    }

    const int namespaceTableIdx = lua_gettop(m_lua);

    lua_getfield(m_lua, namespaceTableIdx, name.c_str());
    const bool exists = !lua_isnil(m_lua, -1);
    lua_pop(m_lua, 1);

    if (exists) {
        lua_pop(m_lua, 3);
        return std::unexpected(std::format("hl.plugin.{}.{} already exists", namespace_, name));
    }

    lua_pushinteger(m_lua, sc<lua_Integer>(id));
    lua_pushcclosure(m_lua, pluginLuaFunctionDispatcher, 1);
    lua_setfield(m_lua, namespaceTableIdx, name.c_str());

    lua_pop(m_lua, 3);
    return {};
}

std::expected<void, std::string> CConfigManager::unregisterPluginLuaFunctionInState(const std::string& namespace_, const std::string& name) {
    if (!m_lua)
        return std::unexpected("lua state not initialized");

    lua_getglobal(m_lua, "hl");
    if (!lua_istable(m_lua, -1)) {
        lua_pop(m_lua, 1);
        return {};
    }

    lua_getfield(m_lua, -1, "plugin");
    if (!lua_istable(m_lua, -1)) {
        lua_pop(m_lua, 2);
        return {};
    }

    const int pluginTableIdx = lua_gettop(m_lua);

    lua_getfield(m_lua, pluginTableIdx, namespace_.c_str());
    if (!lua_istable(m_lua, -1)) {
        lua_pop(m_lua, 3);
        return {};
    }

    const int namespaceTableIdx = lua_gettop(m_lua);

    lua_pushnil(m_lua);
    lua_setfield(m_lua, namespaceTableIdx, name.c_str());

    bool isEmpty = true;
    lua_pushnil(m_lua);
    if (lua_next(m_lua, namespaceTableIdx) != 0) {
        isEmpty = false;
        lua_pop(m_lua, 2);
    }

    if (isEmpty) {
        lua_pushnil(m_lua);
        lua_setfield(m_lua, pluginTableIdx, namespace_.c_str());
    }

    lua_pop(m_lua, 3);
    return {};
}

void CConfigManager::erasePluginLuaFunction(uint64_t id) {
    std::erase_if(m_pluginLuaFunctions, [&id](const SPluginLuaFunction& f) { return f.id == id; });
}

int CConfigManager::invokePluginLuaFunctionByID(uint64_t id, lua_State* L) {
    const auto REGIT = std::ranges::find_if(m_pluginLuaFunctions, [&id](const SPluginLuaFunction& r) { return r.id == id; });
    if (REGIT == m_pluginLuaFunctions.end())
        return luaL_error(L, "hl.plugin: this function is no longer available (plugin unloaded)");

    const auto FN = REGIT->fn;
    if (!FN)
        return luaL_error(L, "hl.plugin: this function is not callable");

    return FN(L);
}

std::expected<void, std::string> CConfigManager::registerPluginLuaFunction(void* handle, const std::string& namespace_, const std::string& name, Config::PLUGIN_LUA_FN fn) {
    if (!handle)
        return std::unexpected("invalid handle");

    if (!fn)
        return std::unexpected("function pointer cannot be null");

    if (!isValidLuaIdentifier(namespace_))
        return std::unexpected("namespace must match [A-Za-z_][A-Za-z0-9_]*");

    if (!isValidLuaIdentifier(name))
        return std::unexpected("name must match [A-Za-z_][A-Za-z0-9_]*");

    if (namespace_ == "load")
        return std::unexpected("namespace 'load' is reserved");

    const auto key = std::format("{}.{}", namespace_, name);
    if (std::ranges::find_if(m_pluginLuaFunctions, [&key](const SPluginLuaFunction& r) { return std::format("{}.{}", r.namespace_, r.name) == key; }) != m_pluginLuaFunctions.end())
        return std::unexpected("name collision: already registered");

    const uint64_t id = nextPluginLuaFnID++;
    if (const auto REGISTERED = registerPluginLuaFunctionInState(id, namespace_, name); !REGISTERED)
        return REGISTERED;

    m_pluginLuaFunctions.emplace_back(SPluginLuaFunction{.id = id, .handle = handle, .namespace_ = namespace_, .name = name, .fn = fn});

    return {};
}

std::expected<void, std::string> CConfigManager::unregisterPluginLuaFunction(void* handle, const std::string& namespace_, const std::string& name) {
    if (!handle)
        return std::unexpected("invalid handle");

    const auto key = std::format("{}.{}", namespace_, name);
    auto       it  = std::ranges::find_if(m_pluginLuaFunctions, [&key](const SPluginLuaFunction& r) { return std::format("{}.{}", r.namespace_, r.name) == key; });

    if (it == m_pluginLuaFunctions.end())
        return std::unexpected("no such function");

    if (it->handle != handle)
        return std::unexpected("function belongs to a different plugin");

    const auto removedFromState = unregisterPluginLuaFunctionInState(namespace_, name);
    erasePluginLuaFunction(it->id);

    if (!removedFromState)
        return removedFromState;

    return {};
}

void CConfigManager::onPluginUnload(void* handle) {
    if (!handle)
        return;

    if (const auto it = m_pluginValues.find(handle); it != m_pluginValues.end()) {
        for (const auto& name : it->second) {
            m_configValues.erase(name);
        }

        m_pluginValues.erase(it);
    }

    std::erase_if(m_pluginLuaFunctions, [&handle, this](const SPluginLuaFunction& f) {
        const bool NEEDS_REMOVE = f.handle == handle;

        if (NEEDS_REMOVE) // NOLINTNEXTLINE
            unregisterPluginLuaFunctionInState(f.namespace_, f.name);

        return NEEDS_REMOVE;
    });
}

bool CConfigManager::isDynamicParse() const {
    return !m_isParsingConfig || m_isEvaluating;
}

bool CConfigManager::isREPL() const {
    return m_isREPL;
}

void CConfigManager::reregisterLuaPluginFns() {
    for (auto& fn : m_pluginLuaFunctions) {
        auto ret = registerPluginLuaFunctionInState(fn.id, fn.namespace_, fn.name);
        if (!ret)
            LOG(Log::ERR, "[lua] failed to reregister plugin fn for {}.{}: {}", fn.namespace_, fn.name, ret.error());
    }
}

void CConfigManager::warnDeprecated(std::string what, std::string why) {
    m_extraDeprecations.emplace_back(what, why);
}

void CConfigManager::clearDeprecations() {
    m_extraDeprecations.clear();
}

std::vector<std::string> CConfigManager::deprecationNotices() const {
    std::vector<std::string> accum;

    for (const auto& v : m_configValues) {
        if (!v.second->setByUser())
            continue;

        if (!v.second->deprecationNotice())
            continue;

        accum.emplace_back(std::format("{}: {}", v.first, *v.second->deprecationNotice()));
    }

    for (const auto& v : m_extraDeprecations)
        accum.emplace_back(std::format("{}: {}", v.first, v.second));

    return accum;
}
