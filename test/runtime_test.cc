#include <algorithm>
#include <gtest/gtest.h>

#include "lib/lua_templates.h"
#include "system_random.h"

TEST(LuaRuntime, BundledJitAndLibraries) {
  Lua lua;
  lua.to_state([](lua_State* state) {
    const int result = luaL_dostring(state, R"(
      assert(jit.version:match('^LuaJIT 2%.1'))
      assert(jit.status())
      local sum = 0
      for i = 1, 10000 do sum = sum + i end
      assert(sum == 50005000)
      assert(require('jit.util').traceinfo(1))
      assert(require('bit').band(255, 15) == 15)
      assert(require('ffi').sizeof('int32_t') == 4)
      local text = '\xe4\xbd\xa0\xe5\xa5\xbd\xf0\xa0\xae\xb7'
      assert(utf8.len(text) == 3)
      assert(utf8.codepoint(text, 7) == 0x20BB7)
      assert(utf8.offset(text, -1) == 7)
      local codes = {}
      for _, cp in utf8.codes(text) do codes[#codes + 1] = cp end
      assert(utf8.char(table.unpack(codes)) == text)
      local t = setmetatable({}, {
        __pairs = function() return next, {value = 42}, nil end
      })
      local count = 0
      for k, v in pairs(t) do
        assert(k == 'value' and v == 42)
        count = count + 1
      end
      assert(count == 1)
    )");
    ASSERT_EQ(LUA_OK, result) << lua_tostring(state, -1);
  });
}

TEST(LuaRuntime, CoroutineTranslation) {
  Lua lua;
  lua.to_state([](lua_State* state) {
    ASSERT_EQ(LUA_OK, luaL_dostring(state, R"(
      function translate()
        yield('\xe4\xbd\xa0')
        yield('\xe4\xbd\xa0\xe5\xa5\xbd')
        error('translation error')
      end
    )"));
  });
  auto thread = lua.newthread(lua.getglobal("translate"));
  for (const auto& text : {"\xe4\xbd\xa0", "\xe4\xbd\xa0\xe5\xa5\xbd"}) {
    auto result = lua.resume<std::string>(thread);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(text, result.get());
  }
  auto error = lua.resume<std::string>(thread);
  ASSERT_FALSE(error.ok());
  EXPECT_NE(std::string::npos, error.get_err().e.find("translation error"));
}

TEST(LuaRuntime, BindingCallsPaceCollection) {
  Lua lua;
  int baseline_kb = 0;
  lua.to_state([&](lua_State* state) {
    ASSERT_EQ(LUA_OK, luaL_dostring(state, R"(
      function allocate_garbage()
        local batch = {}
        for i = 1, 256 do batch[i] = {i, i + 1, i + 2} end
        return #batch
      end
      jit.off(allocate_garbage)
      collectgarbage('setpause', 10000)
      collectgarbage('collect')
    )"));
    baseline_kb = lua_gc(state, LUA_GCCOUNT, 0);
  });

  auto allocate = lua.getglobal("allocate_garbage");
  int peak_kb = baseline_kb;
  for (int i = 0; i < 128; ++i) {
    auto result = lua.call<int>(allocate);
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(256, result.get());
    lua.to_state([&](lua_State* state) {
      peak_kb = std::max(peak_kb, lua_gc(state, LUA_GCCOUNT, 0));
    });
  }
  EXPECT_LT(peak_kb - baseline_kb, 1024);
}

TEST(LuaRuntime, FinalizerCanCallBindingWhileCollectionIsPaused) {
  Lua lua;
  lua.to_state([](lua_State* state) {
    lua_pushcfunction(state, +[](lua_State* callback_state) -> int {
      auto* binding = Lua::from_state(callback_state);
      auto callback = binding->getglobal("allocate_during_finalizer");
      auto result = binding->void_call(callback);
      lua_pushboolean(callback_state, result.ok() &&
          lua_gc(callback_state, LUA_GCISRUNNING, 0) == 0);
      return 1;
    });
    lua_setglobal(state, "call_binding_during_finalizer");
    ASSERT_EQ(LUA_OK, luaL_dostring(state, R"(
      function allocate_during_finalizer()
        local batch = {}
        for i = 1, 8192 do batch[i] = {i, i + 1, i + 2} end
      end
      jit.off(allocate_during_finalizer)
      function make_finalizer()
        local obj = newproxy(true)
        getmetatable(obj).__gc = function()
          finalizer_ok = call_binding_during_finalizer()
        end
      end
      function check_finalizer() return finalizer_ok == true end
      collectgarbage('setpause', 10000)
      collectgarbage('collect')
    )"));
  });

  ASSERT_TRUE(lua.void_call(lua.getglobal("make_finalizer")).ok());
  lua.to_state([](lua_State* state) { lua_gc(state, LUA_GCCOLLECT, 0); });
  auto result = lua.call<bool>(lua.getglobal("check_finalizer"));
  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(result.get());
}

TEST(LuaRuntime, CandidateLikeUserdataArrayPreservesIdentity) {
  Lua lua;
  lua.to_state([](lua_State* state) {
    C_State call;
    using List = std::vector<std::shared_ptr<int>>;
    List objects{std::make_shared<int>(7), std::make_shared<int>(9)};
    LuaType<List>::pushdata(state, objects);
    const int index = lua_gettop(state);
    const auto& result = LuaType<const List&>::todata(state, index, &call);
    lua_pop(state, 1);
    lua_gc(state, LUA_GCCOLLECT, 0);
    EXPECT_EQ(objects, result);
  });
}

TEST(LuaRuntime, WideIntegerBinding) {
  Lua lua;
  lua.to_state([](lua_State* state) {
    constexpr unsigned long long value = 1700000000000ULL;
    LuaType<unsigned long long>::pushdata(state, value);
    EXPECT_EQ(value, LuaType<unsigned long long>::todata(state, -1));
    lua_pop(state, 1);
  });
}

TEST(LuaRuntime, SystemRandomAndUnixTime) {
  Lua lua;
  lua.to_state([](lua_State* state) {
    lua_pushcfunction(state, rime_lua::SecureRandomBytes);
    lua_setglobal(state, "secure_random_bytes");
    lua_pushcfunction(state, rime_lua::GetUnixTimeMs);
    lua_setglobal(state, "get_unix_time_ms");
    const int result = luaL_dostring(state, R"(
      assert(secure_random_bytes(0) == '')
      local a = secure_random_bytes(32)
      local b = secure_random_bytes(32)
      assert(type(a) == 'string' and #a == 32)
      assert(type(b) == 'string' and #b == 32 and a ~= b)
      assert(#secure_random_bytes(65536) == 65536)
      for _, n in ipairs({-1, 1.5, 65537, math.huge, 0/0}) do
        assert(not pcall(secure_random_bytes, n))
      end
      assert(not pcall(secure_random_bytes))
      assert(math.abs(get_unix_time_ms() - os.time() * 1000) < 2000)
    )");
    ASSERT_EQ(LUA_OK, result) << lua_tostring(state, -1);
  });
}

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
