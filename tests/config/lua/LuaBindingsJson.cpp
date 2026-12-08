#include <config/lua/bindings/LuaBindingsInternal.hpp>

#include <gtest/gtest.h>
#include <string>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
}

using namespace Config::Lua::Bindings;

namespace {

    class CLuaJsonTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_lua = luaL_newstate();
            ASSERT_NE(m_lua, nullptr);
            luaL_openlibs(m_lua);

            lua_newtable(m_lua);
            Internal::registerJsonBindings(m_lua);
            lua_setglobal(m_lua, "hl");
        }

        void TearDown() override {
            if (m_lua) {
                lua_close(m_lua);
                m_lua = nullptr;
            }
        }

        void runLua(const std::string& code) {
            if (luaL_dostring(m_lua, code.c_str()) != LUA_OK) {
                const char* err = lua_tostring(m_lua, -1);
                FAIL() << "Lua error: " << (err ? err : "<unknown>");
            }
        }

        lua_State* m_lua = nullptr;
    };

    TEST_F(CLuaJsonTest, DecodesObjectsArraysAndNesting) {
        runLua(R"lua(
            local v, err = hl.json.decode('{"name":"lerp","version":3,"ratio":1.5,"enabled":true,"disabled":false,"empty":null,"tags":["a","b",42],"nested":{"arr":[{"x":1},{"y":2}]}}')
            assert(err == nil, "unexpected error: " .. tostring(err))
            assert(type(v) == "table")
            assert(v.name == "lerp")
            assert(v.version == 3 and math.type(v.version) == "integer")
            assert(v.ratio == 1.5 and math.type(v.ratio) == "float")
            assert(v.enabled == true)
            assert(v.disabled == false)
            assert(v.empty == nil)
            assert(#v.tags == 3)
            assert(v.tags[1] == "a" and v.tags[2] == "b" and v.tags[3] == 42)
            assert(v.nested.arr[1].x == 1 and v.nested.arr[2].y == 2)
        )lua");
    }

    TEST_F(CLuaJsonTest, DecodesPrimitivesAndEmptyContainers) {
        runLua(R"lua(
            local v, err = hl.json.decode('null')
            assert(v == nil and err == nil)

            v, err = hl.json.decode('true')
            assert(v == true and err == nil)

            v, err = hl.json.decode('false')
            assert(v == false and err == nil)

            v, err = hl.json.decode('-1234567890123')
            assert(v == -1234567890123 and math.type(v) == "integer" and err == nil)

            v, err = hl.json.decode('3.14159e2')
            assert(math.abs(v - 314.159) < 1e-9 and err == nil)

            v, err = hl.json.decode('"hello"')
            assert(v == "hello" and err == nil)

            v, err = hl.json.decode('{}')
            assert(type(v) == "table" and next(v) == nil and err == nil)

            v, err = hl.json.decode('[]')
            assert(type(v) == "table" and #v == 0 and next(v) == nil and err == nil)
        )lua");
    }

    TEST_F(CLuaJsonTest, DecodesUnicodeAndEscapes) {
        runLua(R"lua(
            local v, err = hl.json.decode('{"esc":"line1\\nline2\\t\\"q\\"\\\\slash\\/","bmp":"\\u00e9\\u2603","surrogate":"\\uD83D\\uDE80","nul":"a\\u0000b"}')
            assert(err == nil, "unexpected error: " .. tostring(err))
            assert(v.esc == 'line1\nline2\t"q"\\slash/')
            assert(v.bmp == "\xC3\xA9\xE2\x98\x83")
            assert(v.surrogate == "\xF0\x9F\x9A\x80")
            assert(#v.nul == 3 and v.nul == "a\0b")
        )lua");
    }

    TEST_F(CLuaJsonTest, RejectsInvalidJsonAndNonStrings) {
        runLua(R"lua(
            local cases = {
                "",
                "   ",
                "{",
                "[1, 2,]",
                '{"a": tru}',
                '{"a": 1} trailing',
                "undefined",
            }
            for _, input in ipairs(cases) do
                local v, err = hl.json.decode(input)
                assert(v == nil, "expected nil for: " .. input)
                assert(type(err) == "string" and #err > 0, "expected error message for: " .. input)
            end

            local v, err = hl.json.decode(nil)
            assert(v == nil and type(err) == "string" and #err > 0)

            v, err = hl.json.decode(123)
            assert(v == nil and type(err) == "string" and #err > 0)

            v, err = hl.json.decode({})
            assert(v == nil and type(err) == "string" and #err > 0)
        )lua");
    }

    TEST_F(CLuaJsonTest, RejectsDeepNestingAndOversizedPayload) {
        runLua(R"lua(
            -- 50000-deep array nesting bomb must be rejected cleanly before glaze recursion.
            local bomb = string.rep("[", 50000) .. string.rep("]", 50000)
            local v, err = hl.json.decode(bomb)
            assert(v == nil, "expected nil for 50000-deep array")
            assert(type(err) == "string" and err:find("depth", 1, true) ~= nil, "expected depth error, got: " .. tostring(err))

            -- 257-deep object nesting exceeds MAX_JSON_DECODE_DEPTH (256).
            local deepObj = string.rep('{"a":', 257) .. '1' .. string.rep('}', 257)
            v, err = hl.json.decode(deepObj)
            assert(v == nil, "expected nil for 257-deep object")
            assert(type(err) == "string" and err:find("depth", 1, true) ~= nil, "expected depth error, got: " .. tostring(err))

            -- Exactly 256-deep array nesting is allowed.
            local ok256 = string.rep("[", 256) .. "42" .. string.rep("]", 256)
            v, err = hl.json.decode(ok256)
            assert(err == nil, "expected 256-deep array to succeed, got: " .. tostring(err))
            local cur = v
            for _ = 1, 256 do
                cur = cur[1]
            end
            assert(cur == 42)

            -- Brackets/braces inside quoted JSON strings (with escaped quotes and backslashes) do not count toward depth.
            local strPayload = '{"s":"' .. string.rep("[", 400) .. '\\"\\\\\\"{{{{' .. '"}'
            v, err = hl.json.decode(strPayload)
            assert(err == nil, "expected brackets inside string to succeed, got: " .. tostring(err))
            assert(type(v) == "table" and type(v.s) == "string" and #v.s > 400)

            -- Payload exceeding 16 MiB must be rejected before parsing.
            local huge = '"' .. string.rep("a", 16 * 1024 * 1024) .. '"'
            v, err = hl.json.decode(huge)
            assert(v == nil, "expected nil for oversized payload")
            assert(type(err) == "string" and err:find("16 MiB", 1, true) ~= nil, "expected size error, got: " .. tostring(err))
        )lua");
    }

}
