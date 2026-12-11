// tiramisu/tests/test_launch_verdict.cpp
// Offline checks for the pre-launch badge: every blocker flag must have plain
// words a player can read, the first blocker must be the one the badge shows,
// and the stored verdict in <game_dir>/.tiramisu/profile.json must be read back
// exactly as launch wrote it (including the "never checked" null case).
#include "../src/host/launch_failure.h"
#include "../src/host/launch_verdict.h"
#include "../src/trt/engine_synthesizer.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                            \
  do {                                                               \
    ++checks;                                                        \
    if (cond) {                                                      \
      printf("PASS %s\n", what);                                     \
    } else {                                                         \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);          \
      ++failures;                                                    \
    }                                                                \
  } while (0)

static bool contains(const std::string& hay, const char* needle) {
  return hay.find(needle) != std::string::npos;
}

// Write a profile.json beside a temp game dir. Returns the dir.
static std::string game_dir_with_profile(const char* body) {
  char root[] = "/tmp/tslv_test_XXXXXX";
  if (!mkdtemp(root)) return std::string();
  const std::string dir = root;
  mkdir((dir + "/.tiramisu").c_str(), 0755);
  const std::string path = dir + "/.tiramisu/profile.json";
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return std::string();
  fputs(body, f);
  fclose(f);
  return dir;
}

// The ran_clean_before predicate from support_evidence_for (main.cpp):
// the on-disk record is a clean end for this same game (case-insensitive,
// like the same-fault check). Exercised here through the portable
// store/load code; support_evidence_for itself lives in main.cpp and is
// not linkable into this test.
static bool record_is_clean_run_for(const std::string& local_state,
                                    const std::string& game) {
  longan::launch_failure_state state = longan::launch_failure_state::none;
  longan::launch_failure f;
  if (!longan::launch_failure_load(local_state, &state, &f)) return false;
  if (state != longan::launch_failure_state::clean) return false;
  if (f.game.empty()) return false;
  return strcasecmp(f.game.c_str(), game.c_str()) == 0;
}

int main() {
  using longan::launch_verdict;
  using longan::launch_verdict_state;

  // --- plain words, one line per flag -------------------------------------
  struct flag_words {
    unsigned flag;
    const char* needle;
  } k_expected[] = {
      {TRT_PRE_NOT_A_PE, "Windows"},
      {TRT_PRE_PAYLOAD_MISSING, "game files"},
      {TRT_PRE_MANAGED_HOST, ".NET"},
      {TRT_PRE_NO_GFX_DEVICE, "graphics"},
      {TRT_PRE_GFX_NOT_EXECUTED, "can't draw yet"},
      {TRT_PRE_NO_COMPOSITOR, "screen"},
      {TRT_PRE_ANTI_CHEAT, "anti-cheat"},
      {TRT_PRE_STUB_MODULES, "stubbed"},
      {TRT_PRE_UNMET_NEEDS, "file that isn't here"},
  };
  for (const auto& e : k_expected) {
    const char* words = longan::launch_verdict_flag_words(e.flag);
    char label[96];
    snprintf(label, sizeof(label), "flag 0x%x has plain words", e.flag);
    CHECK(words != nullptr && contains(words, e.needle), label);
  }
  CHECK(longan::launch_verdict_flag_words(1u << 20) == nullptr,
        "a flag this build does not know has no words");

  // --- the first blocker in bit order is the one shown ---------------------
  CHECK(longan::launch_verdict_reason(TRT_PRE_ANTI_CHEAT) ==
            longan::launch_verdict_flag_words(TRT_PRE_ANTI_CHEAT),
        "a single blocker is its own reason");
  CHECK(longan::launch_verdict_reason(TRT_PRE_ANTI_CHEAT | TRT_PRE_STUB_MODULES) ==
            longan::launch_verdict_flag_words(TRT_PRE_ANTI_CHEAT),
        "the lowest blocker bit wins when several are set");
  CHECK(longan::launch_verdict_reason(TRT_PRE_STUB_MODULES | TRT_PRE_UNMET_NEEDS) ==
            longan::launch_verdict_flag_words(TRT_PRE_STUB_MODULES),
        "bit order, not listing order, decides the reason");
  CHECK(longan::launch_verdict_reason(0).empty(), "no blockers means no reason");
  CHECK(!longan::launch_verdict_reason(1u << 20).empty(),
        "an unknown blocker still says something");

  // --- badge wording ------------------------------------------------------
  launch_verdict boot;
  boot.state = launch_verdict_state::should_boot;
  CHECK(longan::launch_verdict_line(boot) == "Should boot",
        "runnable says Should boot");

  launch_verdict never;
  CHECK(longan::launch_verdict_line(never) == "Unknown \xE2\x80\x94 not checked yet",
        "no stored verdict says Unknown - not checked yet");

  launch_verdict blocked;
  blocked.state = launch_verdict_state::may_not_boot;
  blocked.blockers = TRT_PRE_ANTI_CHEAT;
  blocked.reason = longan::launch_verdict_flag_words(TRT_PRE_ANTI_CHEAT);
  CHECK(longan::launch_verdict_line(blocked) ==
            "May not boot \xE2\x80\x94 uses anti-cheat the console can't run",
        "blocked says May not boot and the reason");

  // --- the stored record --------------------------------------------------
  launch_verdict v;
  CHECK(!longan::launch_verdict_read("", &v),
        "no game directory means no verdict");
  CHECK(v.state == launch_verdict_state::unknown,
        "a missing record leaves the badge unknown");

  char empty_root[] = "/tmp/tslv_empty_XXXXXX";
  CHECK(mkdtemp(empty_root) != nullptr, "temp game dir created");
  CHECK(!longan::launch_verdict_read(empty_root, &v) &&
            v.state == launch_verdict_state::unknown,
        "a game with no profile.json is unknown");
  CHECK(!longan::launch_verdict_read("/nonexistent/tiramisu-game", &v),
        "an unreadable profile is unknown");

  const std::string unchecked = game_dir_with_profile(
      "{\n  \"game\": \"Celeste\",\n  \"preflight\": null\n}\n");
  CHECK(!unchecked.empty() && !longan::launch_verdict_read(unchecked, &v) &&
            v.state == launch_verdict_state::unknown,
        "\"preflight\": null is unknown, not should boot");

  const std::string no_member = game_dir_with_profile(
      "{\n  \"game\": \"Celeste\"\n}\n");
  CHECK(!no_member.empty() && !longan::launch_verdict_read(no_member, &v),
        "a profile without a preflight member is unknown");

  // The shape write_profile_json produces for a launchable title.
  const std::string runnable = game_dir_with_profile(
      "{\n  \"game\": \"Celeste\",\n"
      "  \"preflight\": {\n"
      "    \"runnable\": true,\n"
      "    \"blockers\": 0,\n"
      "    \"codes\": [],\n"
      "    \"lines\": [],\n"
      "    \"notes\": [\"no audio endpoint: the title runs silent (not fatal)\"]\n"
      "  }\n}\n");
  CHECK(!runnable.empty() && longan::launch_verdict_read(runnable, &v) &&
            v.state == launch_verdict_state::should_boot && v.blockers == 0,
        "runnable true reads as should boot");
  CHECK(v.reason.empty(), "should boot carries no reason");

  const unsigned two = TRT_PRE_ANTI_CHEAT | TRT_PRE_UNMET_NEEDS;
  const std::string blocked_body =
      "{\n  \"game\": \"Sekiro\",\n"
      "  \"synthesized_modules\": [\"binkw64.dll\"],\n"
      "  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": " + std::to_string(two) + ",\n"
      "    \"codes\": [\"anti_cheat\", \"unmet_needs\"],\n"
      "    \"lines\": [\"anti_cheat: anti-cheat imported (easyanticheat.dll): a note with a } brace\",\n"
      "               \"unmet_needs: game-needs database: no provider candidates\"],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string blocked_dir = game_dir_with_profile(blocked_body.c_str());
  CHECK(!blocked_dir.empty() && longan::launch_verdict_read(blocked_dir, &v),
        "a stored blocker verdict reads back");
  CHECK(v.state == launch_verdict_state::may_not_boot,
        "blockers read as may not boot");
  CHECK(v.blockers == two, "the blockers bitmask survives the round trip");
  CHECK(v.reason == longan::launch_verdict_flag_words(TRT_PRE_ANTI_CHEAT),
        "the badge shows the first blocker's plain words");
  CHECK(contains(longan::launch_verdict_line(v), "anti-cheat"),
        "the badge line names the reason");
  CHECK(!contains(longan::launch_verdict_line(v), "{"),
        "no raw JSON leaks into the badge line");

  // A blocker bit from a newer build: the badge still says something.
  const std::string future_body =
      "{\n  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": " + std::to_string(1u << 20) + ",\n"
      "    \"codes\": [],\n"
      "    \"lines\": [],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string future_dir = game_dir_with_profile(future_body.c_str());
  CHECK(!future_dir.empty() && longan::launch_verdict_read(future_dir, &v) &&
            v.state == launch_verdict_state::may_not_boot && !v.reason.empty(),
        "an unknown blocker bit still reads as may not boot with words");

  // Verdict with no numeric blockers: the codes array names the reason.
  const std::string codes_body =
      "{\n  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": 0,\n"
      "    \"codes\": [\"gfx_not_executed\"],\n"
      "    \"lines\": [],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string codes_dir = game_dir_with_profile(codes_body.c_str());
  CHECK(!codes_dir.empty() && longan::launch_verdict_read(codes_dir, &v) &&
            v.state == launch_verdict_state::may_not_boot &&
            contains(v.reason, "can't draw yet"),
        "codes name the reason when the bitmask is empty");

  // A verdict with neither member is not a verdict.
  const std::string hollow = game_dir_with_profile(
      "{\n  \"preflight\": {\n    \"notes\": []\n  }\n}\n");
  CHECK(!hollow.empty() && !longan::launch_verdict_read(hollow, &v) &&
            v.state == launch_verdict_state::unknown,
        "an empty preflight object is unknown");

  // --- the reason: named preflight line, crash history, honest generic ---
  using longan::launch_verdict_history;
  const std::string named_body =
      "{\n  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": " + std::to_string(TRT_PRE_UNMET_NEEDS) + ",\n"
      "    \"codes\": [\"unmet_needs\"],\n"
      "    \"lines\": [\"unmet_needs: game-needs database: no provider candidates for required runtimes (d3dx9_41.dll)\"],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string named_dir = game_dir_with_profile(named_body.c_str());
  launch_verdict named;
  CHECK(!named_dir.empty() && longan::launch_verdict_read(named_dir, &named) &&
            named.state == launch_verdict_state::may_not_boot,
        "named-blocker profile reads as may not boot");
  CHECK(contains(named.detail, "d3dx9_41.dll"),
        "the detail names the missing import");
  CHECK(contains(longan::launch_verdict_why(named, launch_verdict_history()),
                 "d3dx9_41.dll"),
        "reason names the missing import from the preflight line");

  // Preflight with a blocker but no lines array: the honest generic line,
  // never a fake specific reason.
  const std::string noline_body =
      "{\n  \"preflight\": {\n"
      "    \"runnable\": false,\n"
      "    \"blockers\": " + std::to_string(TRT_PRE_STUB_MODULES) + ",\n"
      "    \"codes\": [\"stub_modules\"],\n"
      "    \"lines\": [],\n"
      "    \"notes\": []\n"
      "  }\n}\n";
  const std::string noline_dir = game_dir_with_profile(noline_body.c_str());
  launch_verdict noline;
  CHECK(!noline_dir.empty() && longan::launch_verdict_read(noline_dir, &noline) &&
            noline.state == launch_verdict_state::may_not_boot,
        "no-lines profile reads as may not boot");
  CHECK(noline.detail.empty(), "no lines means no named detail");
  CHECK(contains(longan::launch_verdict_why(noline, launch_verdict_history()),
                 "no specific reason recorded yet"),
        "no named blocker gives the honest generic line, never a fake reason");

  // Crash history fills the gap when the preflight names nothing.
  launch_verdict_history crashed;
  crashed.same_game_failed = true;
  crashed.last_code = 127;
  CHECK(contains(longan::launch_verdict_why(noline, crashed),
                 "Crashed on launch the last time here"),
        "crash history is the reason when the preflight names nothing");
  CHECK(contains(longan::launch_verdict_why(noline, crashed), "127"),
        "crash history names the exit code");

  // No profile at all: unknown, and no reason line.
  launch_verdict unk;
  CHECK(!longan::launch_verdict_read(empty_root, &unk) &&
            unk.state == launch_verdict_state::unknown,
        "no profile is unknown (reason setup)");
  CHECK(longan::launch_verdict_why(unk, launch_verdict_history()).empty(),
        "unknown verdict has no reason line");
  CHECK(longan::launch_verdict_why(boot, launch_verdict_history()).empty(),
        "should boot has no reason line without evidence");

  // --- the support status: pure decision, tested directly ------------------
  using longan::launch_support_evidence;
  using longan::launch_support_status;
  {
    launch_support_evidence ev;
    ev.preflight = launch_verdict_state::may_not_boot;
    ev.same_fault_before = true;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::not_supported,
          "may_not_boot + same fault before is NOT SUPPORTED");
    CHECK(contains(longan::launch_support_line(
                       longan::launch_support_decide(ev), ev),
                   "Not supported"),
          "not-supported line says Not supported");
  }
  {
    launch_support_evidence ev;
    ev.ran_clean_before = true;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::supported,
          "prior clean run + one-off fault is SUPPORTED");
    CHECK(contains(longan::launch_support_line(
                       longan::launch_support_decide(ev), ev),
                   "booted clean before"),
          "supported line names the clean run");
  }
  {
    launch_support_evidence ev;
    ev.preflight = launch_verdict_state::should_boot;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::supported,
          "should_boot + one-off fault is SUPPORTED");
  }
  {
    launch_support_evidence ev;
    ev.missing_import = true;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::not_supported,
          "never clean + missing-import fault is NOT SUPPORTED");
  }
  {
    launch_support_evidence ev;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::probably_supported,
          "no evidence is PROBABLY SUPPORTED");
    CHECK(contains(longan::launch_support_line(
                       longan::launch_support_decide(ev), ev),
                   "no history yet"),
          "no-evidence line says no history yet");
  }
  {
    // A clean run outranks a stale may_not_boot preflight: the game can boot.
    launch_support_evidence ev;
    ev.preflight = launch_verdict_state::may_not_boot;
    ev.same_fault_before = true;
    ev.ran_clean_before = true;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::supported,
          "clean run outranks a stale may_not_boot preflight");
  }
  {
    // Probably supported when there is a fault but no known blocker.
    launch_support_evidence ev;
    ev.preflight = launch_verdict_state::may_not_boot;
    CHECK(longan::launch_support_decide(ev) == launch_support_status::probably_supported,
          "may_not_boot alone (new fault, no match) is PROBABLY SUPPORTED");
  }

  // --- the support status survives a round trip through the record --------
  {
    const std::string dir = game_dir_with_profile("{\n}\n");
    CHECK(!dir.empty(), "temp dir for failure record");
    longan::launch_failure f;
    f.game = "Celeste";
    f.detail = "guest ExitProcess(127)";
    f.code = 127;
    f.support = launch_support_status::not_supported;
    f.support_why = "Not supported — a file it needs isn't here.";
    CHECK(longan::launch_failure_store(dir, longan::launch_failure_state::failed, f),
          "failure record with support status stores");
    longan::launch_failure_state st = longan::launch_failure_state::none;
    longan::launch_failure back;
    CHECK(longan::launch_failure_load(dir, &st, &back) &&
              st == longan::launch_failure_state::failed &&
              back.support == launch_support_status::not_supported &&
              back.support_why == f.support_why && back.code == 127,
          "support status and reason survive the on-disk record");
  }

  // --- a clean record is a prior clean run for that game only ------------
  {
    char root[] = "/tmp/tslv_clean_XXXXXX";
    CHECK(mkdtemp(root) != nullptr, "temp LocalState for clean evidence");
    const std::string local_state = root;
    longan::launch_failure clean;
    clean.game = "Cuphead";
    CHECK(longan::launch_failure_store(local_state,
                                       longan::launch_failure_state::clean, clean),
          "store a clean Cuphead record");
    CHECK(record_is_clean_run_for(local_state, "Cuphead"),
          "a clean Cuphead record counts as a prior clean run for Cuphead");
    CHECK(!record_is_clean_run_for(local_state, "Celeste"),
          "a clean Cuphead record does NOT count for Celeste");
    longan::launch_failure failed;
    failed.game = "Cuphead";
    failed.code = 127;
    CHECK(longan::launch_failure_store(local_state,
                                       longan::launch_failure_state::failed, failed),
          "store a failed Cuphead record");
    CHECK(!record_is_clean_run_for(local_state, "Cuphead"),
          "a failed Cuphead record does NOT count as clean");
    longan::launch_failure running;
    running.game = "Cuphead";
    CHECK(longan::launch_failure_store(local_state,
                                       longan::launch_failure_state::clean, clean) &&
              longan::launch_failure_store(local_state,
                                           longan::launch_failure_state::running,
                                           running) &&
              !record_is_clean_run_for(local_state, "Cuphead"),
          "the next launch (running) supersedes the clean record");
  }

  printf("\n%d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
