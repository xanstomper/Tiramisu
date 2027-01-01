// tiramisu/src/host/launch_failure.h
// The persistent half of a failed launch.
//
// Today a failed launch explains itself in a 3.6 s toast ("guest
// ExitProcess(127)") and then the dashboard is just a shelf again. This module
// owns the record behind the failure card: plain words for the codes the
// runtime produces, the advice line, and the small on-disk record that lets a
// launch which took the whole host down explain itself on the next boot.
//
// No UI here: ui.cpp draws the card, main.cpp decides when a session failed.
#ifndef TIRAMISU_HOST_LAUNCH_FAILURE_H
#define TIRAMISU_HOST_LAUNCH_FAILURE_H

#include <cstdint>
#include <string>

#include "launch_verdict.h"

namespace longan {

// Whether the game is supported, from real evidence only (see
// launch_support_decide). Stored in the on-disk record so the card shows it
// after a reboot.
enum class launch_support_status { supported = 0, probably_supported = 1, not_supported = 2 };

// The evidence the support decision reads. The caller gathers these from
// disk (preflight verdict, the previous failure record, the crash itself);
// this struct is only the inputs, so the decision stays a pure function.
struct launch_support_evidence {
  launch_verdict_state preflight = launch_verdict_state::unknown;
  bool ran_clean_before = false;   // this game returned clean on this console before
  bool same_fault_before = false;  // this exact fault recorded for this game before
  bool missing_import = false;     // the crash is a missing-import / engine-blocker fault
};

// Pure decision. No I/O, no UI.
//   NOT SUPPORTED: preflight may_not_boot AND the same fault before, or the
//     game never ran clean and the crash is a missing-import / engine blocker.
//   SUPPORTED: it ran clean before, or preflight should_boot and the crash is
//     a one-off (different fault than any prior record).
//   PROBABLY SUPPORTED: everything else, including no evidence at all.
// A game that ran clean before is SUPPORTED even when the preflight disagrees:
// a clean run is direct evidence it can boot.
launch_support_status launch_support_decide(const launch_support_evidence& ev);

// One line for the card: "Supported — ...", "Probably supported — ...",
// "Not supported — ...". The clause names the evidence. Never claims more
// than the evidence supports.
std::string launch_support_line(launch_support_status status,
                                const launch_support_evidence& ev);

struct launch_failure {
  std::string game;         // title name as the shelf shows it
  std::string detail;       // raw detail line the runtime produced
  uint32_t code = 0;        // guest/host code; 0 when the runtime gave none
  bool host_fault = false;  // the whole app died, not only the guest
  launch_support_status support = launch_support_status::probably_supported;
  std::string support_why;  // the clause for the card, e.g. "needs d3dx9_41.dll"
  // Crash-loop guard (launch_guard.h): consecutive identical failures of
  // this title, whether the card offers a safe-mode retry, and whether
  // this launch itself ran in safe mode.
  int streak_count = 0;
  std::string streak_key;  // fault identity the streak counts (launch_guard)
  bool safe_mode_offered = false;
  bool safe_mode_used = false;
  std::string game_log;  // LocalState-relative per-game log, e.g. logs/celeste-1a2b3c.log
};

// Structured root-cause bucket for ExitProcess(127) failures, derived from
// the runtime's e127log resolution ring and captured guest debug output.
enum class exit_127_kind {
  unknown = 0,
  missing_dll,
  missing_export,
  module_not_loaded,
  unimplemented_api,
  guest_message,
};

struct exit_127_diagnosis {
  exit_127_kind kind = exit_127_kind::unknown;
  std::string subject;     // leaf DLL, mod!sym, or sanitized guest message
  std::string raw_entry;   // raw ring entry (or guest dbg) that matched
  uint32_t win32_err = 0;  // LoadLibrary error code when kind == missing_dll
};

// Pure classifier over the e127log ring (newline-separated, oldest-first) and
// optional guest debug string. Scans newest-first so the failure closest to
// ExitProcess(127) wins, ignoring metadata entries (exit:via=, synth-load:).
exit_127_diagnosis launch_failure_classify_exit_127(
    const char* failed_gpa_tail, const char* last_guest_dbg = nullptr,
    const char* last_api = nullptr);

// Enrich a raw exit detail string ("guest ExitProcess(127)") with the specific
// exit-127 root cause when available. Non-127 exits and empty rings return
// base_detail unchanged.
std::string launch_failure_enrich_exit_detail(
    uint32_t exit_code, const char* base_detail, const char* failed_gpa_tail,
    const char* last_guest_dbg = nullptr, const char* last_api = nullptr);

// True when detail carries a runtime-observed missing DLL, missing export, or
// unimplemented API cause (direct evidence for launch_support_evidence).
bool launch_failure_is_missing_dependency(const std::string& detail);

// Plain words: what happened in this session.
std::string launch_failure_explanation(const launch_failure& f);
// One line: what to try next.
std::string launch_failure_advice(const launch_failure& f);
// The raw code line under the explanation ("guest ExitProcess(127)",
// "0xC0000005", ...). Never empty: an unknown code still prints itself so a
// report can quote it.
std::string launch_failure_code_line(const launch_failure& f);

// What the on-disk record says about the last launch. `running` without a
// concluded launch means the host died mid-session (a host fault).
enum class launch_failure_state { none, running, failed, dismissed, clean };

// LocalState\launch_failure.txt keeps one record: the launch that just
// started (running), the failure that ended it (failed), or the user having
// dismissed that failure (dismissed), or the clean end of a launch that
// reached the screen (clean). Written on the launcher thread only.
// Resolve the in-progress marker even when no present was observed.
// A normal return without a frame is neither a host fault nor clean evidence.
bool launch_record_return(const std::string& local_state, const std::string& game,
                          uint64_t presents);
bool launch_has_clean_record(const std::string& local_state, const std::string& game);
bool launch_failure_store(const std::string& local_state,
                          launch_failure_state state,
                          const launch_failure& failure);
bool launch_failure_load(const std::string& local_state,
                         launch_failure_state* state, launch_failure* failure);

}  // namespace longan

#endif
