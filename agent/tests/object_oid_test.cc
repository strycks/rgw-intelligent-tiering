// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/object_oid.h"

#include <gtest/gtest.h>

#include <cstdint>

#include "tiering/identity.h"
#include "tiering/rados_names.h"

namespace tiering::agent {
TEST(ObjectOid, KeepsTheWholeInstance) {
  for (const BucketId& id : {BucketId{"", "b"}, BucketId{"", "a.b.c"}, BucketId{"t", "b"},
                             BucketId{"t", "b.c"}, BucketId{"", "b.0.1"}}) {
    auto prefix = control_oid(id.tenant, id.instance);
    EXPECT_EQ(parse_control_oid(prefix), id);
    auto counter = parse_counter_oid(prefix + ".0.1.3");
    if (!counter) {
      FAIL();
    }
    EXPECT_EQ(counter->state.bucket, id);
    EXPECT_EQ(counter->state.shard_version, 0U);
    EXPECT_EQ(counter->ingress, 1U);
    EXPECT_EQ(counter->state.shard, 3U);
    auto state = parse_state_oid(prefix + ".0.3");
    if (!state) {
      FAIL();
    }
    EXPECT_EQ(state->bucket, id);
    EXPECT_EQ(state->shard_version, 0U);
    EXPECT_EQ(state->shard, 3U);
  }
  auto max = parse_counter_oid(".b.18446744073709551615.4294967295.0");
  if (!max) {
    FAIL();
  }
  EXPECT_EQ(max->ingress, UINT32_MAX);
  EXPECT_EQ(max->state.shard_version, UINT64_MAX);
}

TEST(ObjectOid, RejectsMissingFieldsAndNoncanonicalSuffixes) {
  EXPECT_FALSE(parse_control_oid("t."));
  EXPECT_FALSE(parse_control_oid("t"));
  for (auto oid : {"b.0.1.3", ".b.01.1.3", ".b.0.0.3", ".b.0.4294967296.3", "..0.1.3", ".b.0.1.03",
                   ".b.0.01.3"}) {
    EXPECT_FALSE(parse_counter_oid(oid)) << oid;
  }
  for (auto oid : {"b.0.3", "..0.3", ".b.01.3", ".b.0.03", ".b.0.18446744073709551616"}) {
    EXPECT_FALSE(parse_state_oid(oid)) << oid;
  }
}
}  // namespace tiering::agent
