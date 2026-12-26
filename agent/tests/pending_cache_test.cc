// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/agent/pending_cache.h"

#include <gtest/gtest.h>

#include "tiering/agent/closed_day.h"

namespace tiering::agent {
TEST(ClosedDay, TruncatesGraceToWholeSecondsBeforeFindingPreviousDay) {
  EXPECT_EQ(closed_day(10, 1999, 10), -1);
  EXPECT_EQ(closed_day(11, 1999, 10), 0);
  EXPECT_FALSE(closed_day(0, 1000, 10));
  EXPECT_FALSE(closed_day(10, 0, 0));
}

TEST(PendingCache, FullCacheAcceptsShorterLeaseButRejectsNewKeyUntilExpiry) {
  PendingCache cache(2);
  cache.put("a", 30, 0);
  cache.put("b", 20, 0);
  cache.put("a", 10, 1);
  cache.put("c", 40, 1);
  EXPECT_FALSE(cache.get("c", 1));
  EXPECT_EQ(cache.get("a", 9), 10U);
  cache.put("c", 40, 10);
  EXPECT_EQ(cache.get("c", 10), 40U);
  EXPECT_FALSE(cache.get("a", 9));
  EXPECT_FALSE(cache.get("b", 20));
  EXPECT_FALSE(cache.get("b", 19));
  cache.erase("c");
  EXPECT_FALSE(cache.get("c", 10));
}

TEST(PendingCache, ExpiredPutRemovesOldValue) {
  PendingCache cache;
  for (auto lease : {9U, 10U}) {
    cache.put("k", 20, 1);
    cache.put("k", lease, 10);
    EXPECT_FALSE(cache.get("k", 1));
  }
}
}  // namespace tiering::agent
