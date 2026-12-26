// SPDX-License-Identifier: LGPL-2.1-or-later
#include "tiering/text.h"

#include <array>
#include <cstddef>
#include <string_view>

namespace tiering {

std::string_view trim_space(std::string_view text) noexcept {
  constexpr std::array<std::string_view, 25> kSpaces{{
      " ",      "\t",     "\n",     "\r",     "\v",     "\f",     "\u0085", "\u00a0", "\u1680",
      "\u2000", "\u2001", "\u2002", "\u2003", "\u2004", "\u2005", "\u2006", "\u2007", "\u2008",
      "\u2009", "\u200a", "\u2028", "\u2029", "\u202f", "\u205f", "\u3000",
  }};
  std::size_t before = 0;
  do {
    before = text.size();
    for (const std::string_view space : kSpaces) {
      while (text.starts_with(space)) {
        text.remove_prefix(space.size());
      }
      while (text.ends_with(space)) {
        text.remove_suffix(space.size());
      }
    }
  } while (text.size() != before);
  return text;
}

}  // namespace tiering
