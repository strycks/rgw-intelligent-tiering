// SPDX-License-Identifier: LGPL-2.1-or-later
#include <gtest/gtest.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <memory>
#include <span>
#include <string>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include "tiering/access_event.h"

namespace {
struct Memory {
  void* context = nullptr;
  lua_Alloc original = nullptr;
  size_t current = 0;
  size_t peak = 0;
};

void* allocate(void* context, void* ptr, size_t before, size_t after) {
  auto& memory = *static_cast<Memory*>(context);
  size_t next = memory.current - (ptr ? before : 0) + after;
  void* result = memory.original(memory.context, ptr, before, after);
  if (result || !after) {
    memory.current = next;
    if (next > memory.peak) {
      memory.peak = next;
    }
  }
  return result;
}

using State = std::unique_ptr<lua_State, decltype(&lua_close)>;

State measured_state(Memory& memory) {
  State state(luaL_newstate(), lua_close);
  if (state) {
    memory.original = lua_getallocf(state.get(), &memory.context);
    memory.current = static_cast<size_t>(lua_gc(state.get(), LUA_GCCOUNT)) * 1024 +
                     static_cast<size_t>(lua_gc(state.get(), LUA_GCCOUNTB));
    memory.peak = memory.current;
    lua_setallocf(state.get(), allocate, &memory);
  }
  return state;
}

struct Receiver {
  int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  char dir[32] = "/tmp/access-XXXXXX";
  std::string path;
  Receiver() = default;
  Receiver(const Receiver&) = delete;
  Receiver& operator=(const Receiver&) = delete;
  Receiver(Receiver&&) = delete;
  Receiver& operator=(Receiver&&) = delete;

  ~Receiver() {
    close(fd);
    if (!path.empty()) {
      unlink(path.c_str());
      rmdir(dir);
    }
  }
};

int check_packet(lua_State* state) {
  auto* receiver = static_cast<Receiver*>(lua_touserdata(state, lua_upvalueindex(1)));
  std::array<std::byte, tiering::kAccessEventMaxPacketSize + 1> bytes{};
  auto n = recv(receiver->fd, bytes.data(), bytes.size(), 0);
  if (lua_gettop(state) == 0) {
    EXPECT_EQ(n, -1);
    EXPECT_EQ(errno, EAGAIN);
  } else if (n > 0) {
    std::string instance = lua_tostring(state, 2);
    tiering::AccessEvent expected{{lua_tostring(state, 3), "b"},
                                  "n",
                                  lua_tostring(state, 1),
                                  instance.empty() ? 'u' : 'v',
                                  instance};
    EXPECT_EQ(tiering::decode_access_event(std::span(bytes).first(static_cast<size_t>(n))),
              expected);
  } else {
    ADD_FAILURE() << "missing datagram";
  }
  return 0;
}

TEST(Sender, FiltersAndDeliversThroughLua) {
  Receiver receiver;
  ASSERT_NE(mkdtemp(receiver.dir), nullptr);
  receiver.path = std::string(receiver.dir) + "/events";
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  receiver.path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
  ASSERT_EQ(bind(receiver.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  Memory memory;
  auto owner = measured_state(memory);
  auto* state = owner.get();
  ASSERT_NE(state, nullptr);
  luaL_openlibs(state);
  lua_pushlightuserdata(state, &receiver);
  lua_pushcclosure(state, check_packet, 1);
  lua_setglobal(state, "check_packet");
  ASSERT_EQ(luaL_loadfile(state, SENDER_DIR "/tests/contract.lua"), LUA_OK)
      << lua_tostring(state, -1);
  lua_pushstring(state, SENDER_MODULE);
  lua_pushstring(state, receiver.path.c_str());
  lua_pushstring(state, SENDER_DIR "/postrequest.lua");
  ASSERT_EQ(lua_pcall(state, 3, 0, 0), LUA_OK) << lua_tostring(state, -1);
  for (int i = 0; i < 100000; ++i) {
    lua_getglobal(state, "exercise");
    lua_pushinteger(state, i);
    ASSERT_EQ(lua_pcall(state, 1, LUA_MULTRET, 0), LUA_OK) << lua_tostring(state, -1);
    ASSERT_EQ(lua_gettop(state), 0);
  }
  owner.reset();
  EXPECT_EQ(memory.current, 0U);
}

TEST(Sender, LargestIdentityFitsLuaBudget) {
  Memory memory;
  auto owner = measured_state(memory);
  auto* state = owner.get();
  ASSERT_NE(state, nullptr);
  luaL_openlibs(state);
  ASSERT_EQ(luaL_dostring(state, R"(
    Request = {Bucket={PlacementRule={Name="intelligent-tiering"},Id="b",Name="n"},
               RGWOp="put_obj", HTTP={Method="PUT",Parameters={}},
               Response={HTTPStatusCode=200},Object={Name=string.rep("k",4073),Instance=""}}
  )"),
            LUA_OK);
  ASSERT_EQ(luaL_loadfile(state, SENDER_DIR "/postrequest.lua"), LUA_OK);
  lua_setglobal(state, "adapter");
  ASSERT_EQ(luaL_dostring(state, R"(
    local loadlib = package.loadlib
    package.loadlib = function(_, symbol)
      local native = assert(loadlib(")" SENDER_MODULE R"(", symbol))()
      return function()
        return {record_access=function(req, cfg)
          cfg.socket_path = "/dev/null/missing"
          _, result = native.record_access(req, cfg)
        end}
      end
    end
    adapter()
    assert(result=="send_error")
  )"),
            LUA_OK)
      << lua_tostring(state, -1);
  RecordProperty("peak_bytes", std::to_string(memory.peak));
  EXPECT_LT(memory.peak, 128000U);
}
}  // namespace
