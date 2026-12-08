#include "LuaBindingsInternal.hpp"

#include <glaze/glaze.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

using namespace Config::Lua::Bindings;

namespace {
    using GenericJson = glz::generic_json<glz::num_mode::i64>;

    constexpr size_t MAX_JSON_DECODE_DEPTH = 256;
    constexpr size_t MAX_JSON_DECODE_BYTES = 16ULL * 1024ULL * 1024ULL;

    bool validateJsonLimits(std::string_view sv, std::string& err) {
        if (sv.size() > MAX_JSON_DECODE_BYTES) {
            err = "JSON payload exceeds maximum size of 16 MiB";
            return false;
        }

        size_t depth    = 0;
        bool   inString = false;
        bool   escaped  = false;

        for (const char c : sv) {
            if (inString) {
                if (escaped)
                    escaped = false;
                else if (c == '\\')
                    escaped = true;
                else if (c == '"')
                    inString = false;
                continue;
            }

            if (c == '"') {
                inString = true;
            } else if (c == '{' || c == '[') {
                ++depth;
                if (depth > MAX_JSON_DECODE_DEPTH) {
                    err = "maximum JSON nesting depth exceeded";
                    return false;
                }
            } else if (c == '}' || c == ']') {
                if (depth > 0)
                    --depth;
            }
        }

        return true;
    }

    bool pushJsonValue(lua_State* L, const GenericJson& value, size_t depth, std::string& err) {
        if (depth > MAX_JSON_DECODE_DEPTH) {
            err = "maximum JSON nesting depth exceeded";
            return false;
        }

        if (!lua_checkstack(L, 4)) {
            err = "Lua stack overflow while decoding JSON";
            return false;
        }

        return std::visit(
            [&](const auto& v) -> bool {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::nullptr_t>) {
                    lua_pushnil(L);
                    return true;
                } else if constexpr (std::is_same_v<T, bool>) {
                    lua_pushboolean(L, v ? 1 : 0);
                    return true;
                } else if constexpr (std::is_same_v<T, int64_t>) {
                    lua_pushinteger(L, sc<lua_Integer>(v));
                    return true;
                } else if constexpr (std::is_same_v<T, double>) {
                    lua_pushnumber(L, sc<lua_Number>(v));
                    return true;
                } else if constexpr (std::is_same_v<T, std::string>) {
                    lua_pushlstring(L, v.data(), v.size());
                    return true;
                } else if constexpr (std::is_same_v<T, GenericJson::array_t>) {
                    lua_createtable(L, sc<int>(v.size()), 0);
                    for (size_t i = 0; i < v.size(); ++i) {
                        if (!pushJsonValue(L, v[i], depth + 1, err)) {
                            lua_pop(L, 1);
                            return false;
                        }
                        lua_rawseti(L, -2, sc<lua_Integer>(i + 1));
                    }
                    return true;
                } else if constexpr (std::is_same_v<T, GenericJson::object_t>) {
                    lua_createtable(L, 0, sc<int>(v.size()));
                    for (const auto& [k, elem] : v) {
                        lua_pushlstring(L, k.data(), k.size());
                        if (!pushJsonValue(L, elem, depth + 1, err)) {
                            lua_pop(L, 2);
                            return false;
                        }
                        lua_rawset(L, -3);
                    }
                    return true;
                }
            },
            value.data);
    }

    int hlJsonDecode(lua_State* L) {
        if (lua_type(L, 1) != LUA_TSTRING) {
            lua_pushnil(L);
            lua_pushliteral(L, "hl.json.decode: expected string");
            return 2;
        }

        size_t      len = 0;
        const char* raw = lua_tolstring(L, 1, &len);
        const auto  sv  = std::string_view{raw, len};

        std::string limitErr;
        if (!validateJsonLimits(sv, limitErr)) {
            lua_pushnil(L);
            lua_pushlstring(L, limitErr.data(), limitErr.size());
            return 2;
        }

        GenericJson  parsed{};
        glz::context ctx{};
        const auto   ec = glz::read<glz::opts_validate{}>(parsed, sv, ctx);
        if (ec) {
            const auto errMsg = glz::format_error(ec, sv);
            lua_pushnil(L);
            lua_pushlstring(L, errMsg.data(), errMsg.size());
            return 2;
        }

        std::string pushErr;
        if (!pushJsonValue(L, parsed, 0, pushErr)) {
            lua_pushnil(L);
            lua_pushlstring(L, pushErr.data(), pushErr.size());
            return 2;
        }

        return 1;
    }
}

void Internal::registerJsonBindings(lua_State* L) {
    lua_newtable(L);
    Internal::setFn(L, "decode", hlJsonDecode);
    lua_setfield(L, -2, "json");
}
