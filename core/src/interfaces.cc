// SPDX-License-Identifier: LGPL-2.1-or-later
// Compiles the pure interface headers on their own, so that a broken one fails here and not in the
// first component that includes it.
#include "tiering/store.h"       // IWYU pragma: keep
#include "tiering/transition.h"  // IWYU pragma: keep
