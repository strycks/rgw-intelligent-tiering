// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { MAX_IDENTITY = 4096, HEADER_SIZE = 12 };

struct field {
  const char* data;
  size_t size;
};

struct identity {
  struct field tenant, bucket_id, bucket_name, key;
  char kind;
  struct field instance;
};

struct packet {
  uint8_t bytes[HEADER_SIZE + MAX_IDENTITY];
  size_t size;
};

// Numeric values are returned to Lua on encoding errors.
enum wire_status {
  WIRE_OK = 0,
  EMBEDDED_NUL = 4,
  EMPTY_REQUIRED = 5,
  INVALID_KIND = 6,
  INVALID_INSTANCE = 7,
  IDENTITY_TOO_LARGE = 8,
  RAW_FF = 15,
  INVALID_UTF8 = 16
};

enum wire_status encode_packet(const struct identity* id, size_t limit, struct packet* out);

#ifdef __cplusplus
}
#endif
