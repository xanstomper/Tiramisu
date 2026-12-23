#pragma once
#include "console_detect.h"
#include <cstdint>

namespace longan {
struct art_budget {
  unsigned covers, heroes, portraits, uploads;
};

// Leave room for two visible rows of Steam portraits and for the outgoing
// hero during a transition. These limits apply only to dashboard GPU copies.
constexpr art_budget dashboard_art_budget(xbox_console_generation generation) {
  using gen = xbox_console_generation;
  switch (generation) {
    case gen::xbox_series_x:
    case gen::pc_desktop: return {96, 10, 72, 6};
    case gen::xbox_series_s: return {64, 7, 48, 4};
    case gen::xbox_one_x: return {48, 5, 40, 3};
    default: return {32, 3, 32, 2};
  }
}

struct art_clock {
  uint64_t frame = 0, now = 0;
  unsigned remaining = 0;
  void begin(uint64_t ms, art_budget budget) {
    ++frame;
    now = ms;
    remaining = budget.uploads;
  }
  bool admit() {
    if (!remaining) return false;
    --remaining;
    return true;
  }
};

// Never retire a bitmap still in use by the current draw. If the visible set
// exceeds the target, reclaim it after navigation instead of thrashing.
template<class Entries, class Release>
void trim_dashboard_art(Entries& entries, unsigned limit, uint64_t frame, Release release) {
  while (entries.size() > limit) {
    auto victim = entries.end();
    for (auto it=entries.begin(); it!=entries.end(); ++it) {
      if (it->second.last_used == frame) continue;
      if (victim == entries.end() || it->second.last_used < victim->second.last_used)
        victim = it;
    }
    if (victim == entries.end()) break;
    release(victim->second);
    entries.erase(victim);
  }
}
} // namespace longan
