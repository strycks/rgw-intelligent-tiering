// SPDX-License-Identifier: LGPL-2.1-or-later
#include <ctype.h>
#include <errno.h>
#include <lua.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "access_wire.h"

// Keep strings rooted on the Lua stack until encoding finishes. RGW fields
// come from metamethods and need not have any other references.
static struct field read_string(lua_State* state, int table, const char* name) {
  struct field value = {0};
  if (lua_getfield(state, table, name) == LUA_TSTRING) {
    value.data = lua_tolstring(state, -1, &value.size);
  }
  return value;
}

static bool equals(struct field value, const char* literal) {
  return value.size == strlen(literal) && !memcmp(value.data, literal, value.size);
}

static bool eligible(lua_State* state) {
  if (lua_getfield(state, 1, "Bucket") != LUA_TTABLE ||
      lua_getfield(state, 3, "PlacementRule") != LUA_TTABLE ||
      !equals(read_string(state, -1, "Name"), "intelligent-tiering")) {
    return false;
  }
  struct field op = read_string(state, 1, "RGWOp");
  bool get = equals(op, "get_obj");
  bool put = equals(op, "put_obj");
  bool complete = equals(op, "complete_multipart");
  if (!get && !put && !complete && !equals(op, "copy_obj")) {
    return false;
  }
  if (lua_getfield(state, 1, "HTTP") != LUA_TTABLE) {
    return false;
  }
  struct field method = read_string(state, -1, "Method");
  const char* expected = get ? "GET" : complete ? "POST" : "PUT";
  if (method.size != strlen(expected)) {
    return false;
  }
  for (size_t i = 0; i < method.size; ++i) {
    if (toupper((unsigned char)method.data[i]) != expected[i]) {
      return false;
    }
  }
  if (put && lua_getfield(state, -2, "Parameters") == LUA_TTABLE &&
      lua_getfield(state, -1, "uploadId") != LUA_TNIL) {
    return false;
  }
  if (lua_getfield(state, 1, "Response") != LUA_TTABLE) {
    return false;
  }
  lua_getfield(state, -1, "HTTPStatusCode");
  lua_Integer status = lua_tointeger(state, -1);
  return status == 200 || (get && status == 206);
}

static bool read_identity(lua_State* state, struct identity* id) {
  id->tenant = read_string(state, 3, "Tenant");
  if (lua_isnil(state, -1)) {
    id->tenant.data = "";
  } else if (!id->tenant.data) {
    return false;
  }
  id->bucket_id = read_string(state, 3, "Id");
  if (!id->bucket_id.size) {
    id->bucket_id = read_string(state, 3, "Marker");
  }
  if (!id->bucket_id.size) {
    return false;
  }
  id->bucket_name = read_string(state, 3, "Name");
  if (!id->bucket_name.size || lua_getfield(state, 1, "Object") != LUA_TTABLE) {
    return false;
  }
  id->key = read_string(state, -1, "Name");
  if (!id->key.size) {
    return false;
  }
  id->instance = read_string(state, -2, "Instance");
  if (!id->instance.data) {
    return false;
  }
  if (equals(id->instance, "null")) {
    id->instance.size = 0;
  }
  id->kind = id->instance.size ? 'v' : 'u';
  return true;
}

// No Lua API calls here: a Lua error could jump past close().
static const char* dispatch(const struct sockaddr_un* addr, const struct packet* packet,
                            int* error) {
  int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) {
    *error = errno;
    return "socket_error";
  }
  ssize_t sent = sendto(fd, packet->bytes, packet->size, MSG_DONTWAIT, (const struct sockaddr*)addr,
                        sizeof(*addr));
  *error = sent < 0 ? errno : 0;
  close(fd);
  return sent == (ssize_t)packet->size ? "sent" : "send_error";
}

static const char* record(lua_State* state, int* error) {
  if (!lua_istable(state, 1) || !lua_istable(state, 2)) {
    return "invalid_arguments";
  }
  lua_settop(state, 2);
  if (!eligible(state)) {
    return "skipped";
  }
  lua_settop(state, 3);
  struct identity id;
  if (!read_identity(state, &id)) {
    return "skipped";
  }
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  struct field path = read_string(state, 2, "socket_path");
  if (!path.size || path.data[0] != '/' || memchr(path.data, 0, path.size)) {
    return "invalid_socket_path";
  }
  if (path.size >= sizeof(addr.sun_path)) {
    return "socket_path_too_long";
  }
  for (size_t i = 0; i < path.size; ++i) {
    addr.sun_path[i] = path.data[i];
  }
  lua_getfield(state, 2, "max_identity_bytes");
  lua_Integer limit = lua_isinteger(state, -1) ? lua_tointeger(state, -1) : 0;
  struct packet packet;
  *error = (int)encode_packet(&id, limit > 0 ? (size_t)limit : 0, &packet);
  if (*error) {
    return "encode_error";
  }
  return dispatch(&addr, &packet, error);
}

static int record_access(lua_State* state) {
  int error = 0;
  const char* code = record(state, &error);
  lua_pushboolean(state, strcmp(code, "sent") == 0);
  lua_pushstring(state, code);
  lua_pushinteger(state, error);
  return 3;
}

__attribute__((visibility("default"))) int luaopen_rgw_tiering_sender(lua_State* state) {
  lua_newtable(state);
  lua_pushcfunction(state, record_access);
  lua_setfield(state, -2, "record_access");
  return 1;
}
