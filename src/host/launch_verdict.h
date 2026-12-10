// tiramisu/src/host/launch_verdict.h
// The pre-launch half of the verdict: will this game boot?
//
// The runtime already answers that at launch time
// (trt_engine_launch_preflight) and writes the answer into
// <game_dir>/.tiramisu/profile.json ("preflight"). This module reads that
// stored answer back for the shelf, so a game can say "may not boot" before
// the user presses Play — and it says it in plain words, not blocker codes.
//
// Warn-only: the badge never blocks a launch. No UI here: ui.cpp draws the
// badge, dashboard_shelf.cpp reads the record once per selection.
#ifndef TIRAMISU_HOST_LAUNCH_VERDICT_H
#define TIRAMISU_HOST_LAUNCH_VERDICT_H

#include <cstdint>
#include <string>

namespace longan {

// What the shelf can say about the selected game. `unknown` is the honest
// answer when no verdict has ever been stored (the game was never launched
// and its profile never checked).
enum class launch_verdict_state { unknown = 0, should_boot = 1, may_not_boot = 2 };

struct launch_verdict {
  launch_verdict_state state = launch_verdict_state::unknown;
  unsigned blockers = 0;  // OR of trt_preflight_blocker, from profile.json
  std::string reason;     // plain words for the first blocker; empty if none
  // The named preflight line (the specific missing piece), e.g.
  // "game-needs database: no provider candidates for required runtimes
  // (d3dx9_41.dll)". Empty when the preflight wrote no lines. The "name: "
  // prefix is stripped; the reason already says which blocker it is.
  std::string detail;
};

// What the shelf knows about this game's own crash history, read once per
// selection from launch_failure.txt (LocalState). Kept separate from
// launch_failure so this module stays UI-free and the decision stays pure.
struct launch_verdict_history {
  bool same_game_failed = false;  // launch_failure.txt names this game, state failed
  uint32_t last_code = 0;         // the code it failed with (0 when none)
};

// One-line plain-words reason for the selected game, from real data only.
// Returns empty when the verdict is unknown (nothing to explain — the badge
// already says Unknown) or should_boot (the badge says Should boot; no extra
// line without evidence). Priority:
//   1. the named preflight line (the specific missing piece), when the
//      verdict is may_not_boot;
//   2. this game's own crash history, when it failed before and the preflight
//      names nothing;
//   3. the honest generic line when neither names a reason.
// Never invents a reason.
std::string launch_verdict_why(const launch_verdict& verdict,
                               const launch_verdict_history& history);

// Plain words for one trt_preflight_blocker flag ("uses anti-cheat the console
// can't run"). nullptr when this build has no words for the flag.
const char* launch_verdict_flag_words(unsigned flag);

// The first blocker in bit order, in plain words. Empty when `blockers` is 0.
std::string launch_verdict_reason(unsigned blockers);

// Read <game_dir>/.tiramisu/profile.json and fill the stored verdict.
// Returns false, leaving *out unknown, when the file is missing or carries no
// "preflight" verdict (a game that was never checked).
bool launch_verdict_read(const std::string& game_dir, launch_verdict* out);

// "should_boot" | "may_not_boot" | "unknown" — the machine name for the
// state, for the dashboard JSON (the page colours the pill from it).
const char* launch_verdict_state_name(launch_verdict_state state);

// The badge line the shelf draws: "Should boot", "May not boot — <reason>",
// "Unknown — not checked yet".
std::string launch_verdict_line(const launch_verdict& v);

}  // namespace longan

#endif
