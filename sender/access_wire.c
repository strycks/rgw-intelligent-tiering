// SPDX-License-Identifier: LGPL-2.1-or-later
#include "access_wire.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static bool valid_utf8(struct field key) {
  const unsigned char* p = (const unsigned char*)key.data;
  const unsigned char* end = p + key.size;
  while (p < end) {
    unsigned char lead = *p++;
    if (lead < 0x80) {
      continue;
    }
    if (lead < 0xc2 || lead > 0xf4) {
      return false;
    }
    int extra = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    // Exclude overlong encodings, surrogates and values above U+10FFFF.
    if (end - p < extra || (lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
        (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90)) {
      return false;
    }
    while (extra-- > 0) {
      if ((*p++ & 0xc0) != 0x80) {
        return false;
      }
    }
  }
  return true;
}

static void put_length(uint8_t* dest, size_t size) {
  dest[0] = (uint8_t)(size >> 24);
  dest[1] = (uint8_t)(size >> 16);
  dest[2] = (uint8_t)(size >> 8);
  dest[3] = (uint8_t)size;
}

enum wire_status encode_packet(const struct identity* id, size_t limit, struct packet* out) {
  if (!id->bucket_id.size || !id->bucket_name.size || !id->key.size) {
    return EMPTY_REQUIRED;
  }
  const struct field fields[] = {id->tenant, id->bucket_id, id->bucket_name, id->key, id->instance};
  const size_t count = sizeof(fields) / sizeof(fields[0]);
  bool nul = false;
  for (size_t i = 0; i < count; ++i) {
    struct field f = fields[i];
    if (f.size && memchr(f.data, 0xff, f.size)) {
      return RAW_FF;
    }
    nul |= f.size && memchr(f.data, 0, f.size);
  }
  if (!valid_utf8(id->key)) {
    return INVALID_UTF8;
  }
  if (nul) {
    return EMBEDDED_NUL;
  }
  if (id->kind != 'u' && id->kind != 'v') {
    return INVALID_KIND;
  }
  if ((id->kind == 'u') != (id->instance.size == 0) ||
      (id->instance.size == 4 && !memcmp(id->instance.data, "null", 4))) {
    return INVALID_INSTANCE;
  }
  // Report malformed identities before size errors, in the same order as core.
  size_t size = 4 * count + 1;
  for (size_t i = 0; i < count; ++i) {
    if (fields[i].size > MAX_IDENTITY - size) {
      return IDENTITY_TOO_LARGE;
    }
    size += fields[i].size;
  }
  if (limit && size > limit) {
    return IDENTITY_TOO_LARGE;
  }
  static const uint8_t prefix[] = {'R', 'G', 'W', 'A', 1, 0, 0, 0};
  for (size_t i = 0; i < sizeof(prefix); ++i) {
    out->bytes[i] = prefix[i];
  }
  put_length(out->bytes + 8, size);
  uint8_t* p = out->bytes + HEADER_SIZE;
  for (size_t i = 0; i < count; ++i) {
    if (i == count - 1) {
      *p++ = (uint8_t)id->kind;
    }
    put_length(p, fields[i].size);
    p += 4;
    for (size_t j = 0; j < fields[i].size; ++j) {
      *p++ = (uint8_t)fields[i].data[j];
    }
  }
  out->size = HEADER_SIZE + size;
  return WIRE_OK;
}
