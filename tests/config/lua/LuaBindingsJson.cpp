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

}
