#include "DockTargets.hpp"

#include "../../../desktop/view/window/Window.hpp"
#include "../../../desktop/view/window/WindowMetadata.hpp"
#include "../../../output/Monitor.hpp"

#include <cctype>
#include <charconv>
#include <cmath>
#include <string>
#include <string_view>
#include <unordered_map>

namespace {
    struct STarget {
        CBox box;
        bool pinned = false;
    };

    struct STargets {
        std::unordered_map<uintptr_t, STarget>   windows;
        std::unordered_map<std::string, STarget> apps;
    };

    std::unordered_map<std::string, STargets> g_targets;

    std::string identity(std::string value) {
        for (auto& c : value)
            c = sc<char>(std::tolower(sc<unsigned char>(c)));
        return value;
    }

    constexpr size_t MAX_MONITORS            = 32;
    constexpr size_t MAX_ENTRIES_PER_MONITOR = 512;
    constexpr size_t MAX_TOTAL_ENTRIES       = 1024;
    constexpr size_t MAX_NAME_LEN            = 256;
    constexpr double MAX_COORD               = 65536.0;
    constexpr double MAX_DIM                 = 32768.0;

    void rawGetField(lua_State* L, int tableIdx, const char* key) {
        const int absIdx = lua_absindex(L, tableIdx);
        lua_pushstring(L, key);
        lua_rawget(L, absIdx);
    }
}

int TitleBarDecor::DockTargets::publishLua(lua_State* L) {
    // Return cleanly on bad data so Lua longjmp never skips container destructors.
    if (!lua_istable(L, 1))
        return 0;

    decltype(g_targets) next;
    size_t              totalEntries = 0;
    lua_pushnil(L);
    while (lua_next(L, 1)) {
        if (next.size() >= MAX_MONITORS)
            return 0;
        if (lua_type(L, -2) != LUA_TSTRING || !lua_istable(L, -1))
            return 0;
        size_t      monLen = 0;
        const char* monStr = lua_tolstring(L, -2, &monLen);
        if (!monStr || monLen == 0 || monLen > MAX_NAME_LEN)
            return 0;
        auto&        entries = next[std::string{monStr, monLen}];
        const size_t count   = lua_rawlen(L, -1);
        if (count > MAX_ENTRIES_PER_MONITOR || totalEntries + count > MAX_TOTAL_ENTRIES)
            return 0;
        for (size_t i = 1; i <= count; ++i) {
            lua_rawgeti(L, -1, static_cast<lua_Integer>(i));
            if (!lua_istable(L, -1))
                return 0;
            rawGetField(L, -1, "address");
            uintptr_t  key     = 0;
            const bool ADDRESS = !lua_isnil(L, -1);
            if (ADDRESS) {
                if (lua_type(L, -1) != LUA_TSTRING)
                    return 0;
                size_t      addrLen = 0;
                const char* addrStr = lua_tolstring(L, -1, &addrLen);
                if (!addrStr || addrLen == 0 || addrLen > 32)
                    return 0;
                std::string_view address{addrStr, addrLen};
                if (address.starts_with("0x"))
                    address.remove_prefix(2);
                const auto READ = std::from_chars(address.data(), address.data() + address.size(), key, 16);
                if (!key || READ.ec != std::errc{} || READ.ptr != address.data() + address.size())
                    return 0;
            }
            lua_pop(L, 1);

            std::string app;
            if (!ADDRESS) {
                rawGetField(L, -1, "appId");
                if (lua_type(L, -1) != LUA_TSTRING)
                    return 0;
                size_t      appLen = 0;
                const char* appStr = lua_tolstring(L, -1, &appLen);
                if (!appStr || appLen == 0 || appLen > MAX_NAME_LEN)
                    return 0;
                app = identity(std::string{appStr, appLen});
                lua_pop(L, 1);
                if (app.empty())
                    return 0;
            }

            CBox box;
            for (const auto& [name, out] : {std::pair<const char*, double*>{"x", &box.x}, {"y", &box.y}, {"width", &box.w}, {"height", &box.h}}) {
                rawGetField(L, -1, name);
                const bool NUMBER = lua_type(L, -1) == LUA_TNUMBER;
                *out              = NUMBER ? lua_tonumber(L, -1) : 0.0;
                lua_pop(L, 1);
                if (!NUMBER || !std::isfinite(*out))
                    return 0;
            }
            if (std::abs(box.x) > MAX_COORD || std::abs(box.y) > MAX_COORD || box.w <= 0 || box.h <= 0 || box.w > MAX_DIM || box.h > MAX_DIM)
                return 0;

            rawGetField(L, -1, "pinned");
            if (!lua_isnil(L, -1) && !lua_isboolean(L, -1))
                return 0;
            const bool PINNED = lua_toboolean(L, -1);
            lua_pop(L, 1);

            if (ADDRESS)
                entries.windows.emplace(key, STarget{box, PINNED});
            else
                entries.apps.emplace(app, STarget{box, PINNED});
            ++totalEntries;
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    g_targets = std::move(next);
    return 0;
}

std::optional<CBox> TitleBarDecor::DockTargets::find(PHLWINDOW window, bool pinnedOnly) {
    const auto MONITOR = window ? window->m_monitor.lock() : nullptr;
    if (!MONITOR)
        return std::nullopt;
    const auto SCREEN = g_targets.find(MONITOR->m_name);
    if (SCREEN == g_targets.end())
        return std::nullopt;
    const auto&    ENTRIES = SCREEN->second;
    const STarget* target  = nullptr;
    if (const auto RECT = ENTRIES.windows.find(rc<uintptr_t>(window.get())); RECT != ENTRIES.windows.end())
        target = &RECT->second;
    else if (const auto APP = ENTRIES.apps.find(identity(window->metadata().appID())); APP != ENTRIES.apps.end())
        target = &APP->second;
    return target && (!pinnedOnly || target->pinned) ? std::make_optional(target->box) : std::nullopt;
}

void TitleBarDecor::DockTargets::forget(PHLWINDOW window) {
    if (!window)
        return;
    for (auto& [_, entries] : g_targets)
        entries.windows.erase(rc<uintptr_t>(window.get()));
}

void TitleBarDecor::DockTargets::forget(PHLMONITOR monitor) {
    if (monitor)
        g_targets.erase(monitor->m_name);
}

void TitleBarDecor::DockTargets::clear() {
    g_targets.clear();
}
