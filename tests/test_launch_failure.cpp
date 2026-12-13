// tiramisu/tests/test_launch_failure.cpp
// Offline checks for the failure card's record: the common codes must map to
// plain words, an unknown code must still print itself, and the on-disk
// record must round-trip so a launch that took the host down can explain
// itself on the next boot.
#include "../src/host/launch_failure.h"

#include <cstdio>
#include <cstdlib>
#include <string>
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

int main() {
  using longan::launch_failure;
  using longan::launch_failure_state;

  // --- code mapping -------------------------------------------------------
  launch_failure exit127;
  exit127.game = "Celeste";
  exit127.code = 127;
  exit127.detail = "guest ExitProcess(127)";
  CHECK(contains(longan::launch_failure_explanation(exit127), "cannot identify") &&
        contains(longan::launch_failure_explanation(exit127), "127"),
        "127 alone does not diagnose a missing file");
  launch_failure mapping;
  mapping.code = 7;
  mapping.detail = "NO_BASE (fixed base required but unavailable)";
  CHECK(contains(longan::launch_failure_explanation(mapping), "fixed memory address"), "fixed address conflict");
  mapping.detail = "guest ExitProcess(7)";
  CHECK(!contains(longan::launch_failure_explanation(mapping), "fixed memory address"), "application exit 7 is not a mapping fault");
  mapping.code = 6;
  mapping.detail = "SECTION_BOUNDS (section points outside file/image)";
  auto x86 = mapping;
  x86.code = 19;
  x86.detail = "x86 stopped with status 2 at EIP 00400100";
  CHECK(contains(longan::launch_failure_explanation(x86), "32-bit") &&
        contains(longan::launch_failure_advice(x86), "instruction"), "PE32 execution stopped");
  x86.detail = "x86 could not call GetMessageA (EIP 00400100)";
  CHECK(contains(longan::launch_failure_explanation(x86), "call"), "PE32 call failure");
  x86.detail = "ExitProcess(19)";
  CHECK(!contains(longan::launch_failure_explanation(x86), "32-bit"), "unrelated game exit");
  CHECK(contains(longan::launch_failure_explanation(mapping), "extends outside"), "section bounds diagnostic");
  CHECK(contains(longan::launch_failure_advice(exit127), "Retry"),
        "127 advice starts with retry");
  CHECK(contains(longan::launch_failure_advice(exit127), "supported"),
        "127 advice points at the support matrix");
  CHECK(longan::launch_failure_code_line(exit127) == "guest ExitProcess(127)",
        "127 keeps the runtime line verbatim");

  launch_failure access;
  access.code = 0xC0000005u;
  access.detail = "guest unhandled exception 0xc0000005";
  CHECK(contains(longan::launch_failure_explanation(access), "memory"),
        "0xC0000005 says the game crashed accessing memory");

  launch_failure divzero;
  divzero.code = 0xC0000094u;
  divzero.detail = "guest unhandled exception 0xc0000094";
  CHECK(contains(longan::launch_failure_explanation(divzero), "divided by zero"),
        "0xC0000094 says the game divided by zero");

  launch_failure unknown;
  unknown.code = 0xDEADBEEFu;
  unknown.detail = "guest raised exception 0xdeadbeef";
  CHECK(contains(longan::launch_failure_explanation(unknown), "Unknown") &&
            contains(longan::launch_failure_explanation(unknown), "log"),
        "an unknown code says unknown and points at the log");
  CHECK(contains(longan::launch_failure_code_line(unknown), "0xdeadbeef"),
        "an unknown code still prints the raw code");

  // The diagnostic payload produced by trt_map_seh_error is preserved.
  launch_failure loader;
  loader.detail = "host exception 0xc0000005 (access violation) at 0x1234 during PE mapping";
  CHECK(contains(longan::launch_failure_explanation(loader), "Tiramisu") &&
            contains(longan::launch_failure_explanation(loader), "executable"),
        "a caught mapper exception is attributed to the host, not the game");
  CHECK(contains(longan::launch_failure_advice(loader), "this attempt") &&
            contains(longan::launch_failure_advice(loader), "Tiramisu log") &&
            !contains(longan::launch_failure_advice(loader), "View log") &&
            !contains(longan::launch_failure_advice(loader), "Retry"),
        "a mapper exception asks for the existing log before a retry");
  CHECK(longan::launch_failure_code_line(loader) == loader.detail,
        "a mapper exception keeps its real exception code and address");

  launch_failure host;
  host.code = 0xC0000005u;
  host.host_fault = true;
  CHECK(contains(longan::launch_failure_explanation(host), "whole app"),
        "a host fault outranks the code: the app went down");
  CHECK(contains(longan::launch_failure_advice(host), "Retry"),
        "a host fault still offers a retry");

  // --- record round-trip --------------------------------------------------
  char root[] = "/tmp/tslf_test_XXXXXX";
  CHECK(mkdtemp(root) != nullptr, "temp LocalState created");
  const std::string local_state = root;

  launch_failure_state state = launch_failure_state::none;
  launch_failure loaded;
  CHECK(!longan::launch_failure_load("", &state, &loaded),
        "no LocalState means no record");
  CHECK(!longan::launch_failure_store("", launch_failure_state::failed, exit127),
        "store refuses an empty LocalState");
  CHECK(!longan::launch_failure_load(local_state, &state, &loaded),
        "a fresh LocalState has no record");

  launch_failure started;
  started.game = "Celeste";  // note_launch_started writes the name only
  CHECK(longan::launch_failure_store(local_state, launch_failure_state::running,
                                     started),
        "store a launch that just started");
  CHECK(longan::launch_failure_load(local_state, &state, &loaded) &&
            state == launch_failure_state::running && loaded.game == "Celeste",
        "the running record names the game");
  CHECK(loaded.detail.empty() && loaded.code == 0,
        "a running record carries no failure detail yet");

  CHECK(longan::launch_failure_store(local_state, launch_failure_state::failed,
                                     divzero),
        "store the failure that ended it");
  CHECK(longan::launch_failure_load(local_state, &state, &loaded) &&
            state == launch_failure_state::failed &&
            loaded.code == 0xC0000094u &&
            loaded.detail == "guest unhandled exception 0xc0000094" &&
            !loaded.host_fault,
        "the failed record round-trips its code and detail");

  launch_failure host_fault = host;
  host_fault.game = "Sekiro";
  host_fault.detail = "host crashed";
  CHECK(longan::launch_failure_store(local_state, launch_failure_state::failed,
                                     host_fault) &&
            longan::launch_failure_load(local_state, &state, &loaded) &&
            loaded.host_fault && loaded.game == "Sekiro",
        "a host-fault record keeps its host flag");

  CHECK(longan::launch_failure_store(local_state, launch_failure_state::dismissed,
                                     {}) &&
            longan::launch_failure_load(local_state, &state, &loaded) &&
            state == launch_failure_state::dismissed,
        "dismissal is its own state");

  // A newline in a value must not split the record into a bogus key.
  launch_failure multiline;
  multiline.game = "Line1\nLine2";
  multiline.code = 127;
  CHECK(longan::launch_failure_store(local_state, launch_failure_state::failed,
                                     multiline) &&
            longan::launch_failure_load(local_state, &state, &loaded) &&
            loaded.game == "Line1 Line2",
        "newlines in a game name are folded to spaces");

  // --- process restart: state survives ------------------------------------
  // The reader is stateless, so loading twice is what a restart does.
  launch_failure_state again = launch_failure_state::none;
  launch_failure reloaded;
  CHECK(longan::launch_failure_load(local_state, &again, &reloaded) &&
            again == longan::launch_failure_state::failed &&
            reloaded.game == "Line1 Line2",
        "the record reads the same after a restart");

  // --- a clean end supersedes the failure / running record ---------------
  // A launch that reached the screen must not be mistaken for a host
  // fault on the next boot: the clean record replaces the running one.
  launch_failure cuphead_failed;
  cuphead_failed.game = "Cuphead";
  cuphead_failed.code = 127;
  cuphead_failed.detail = "guest ExitProcess(127)";
  CHECK(longan::launch_failure_store(local_state, launch_failure_state::failed,
                                     cuphead_failed) &&
            longan::launch_failure_load(local_state, &state, &loaded) &&
            state == launch_failure_state::failed && loaded.game == "Cuphead",
        "store a failed Cuphead record");
  launch_failure cuphead_clean;
  cuphead_clean.game = "Cuphead";
  CHECK(longan::launch_failure_store(local_state, launch_failure_state::clean,
                                     cuphead_clean) &&
            longan::launch_failure_load(local_state, &state, &loaded) &&
            state == launch_failure_state::clean && loaded.game == "Cuphead",
        "a clean end supersedes the failed record for the same game");
  CHECK(longan::launch_failure_load(local_state, &again, &reloaded) &&
            again == launch_failure_state::clean && reloaded.game == "Cuphead",
        "the clean record reads the same after a restart");
  {
    // The file itself must say state=clean: the round-trip goes through
    // state_name()/state_from_name(), so a missing name breaks the load.
    FILE* f = fopen((local_state + "/launch_failure.txt").c_str(), "rb");
    std::string text;
    if (f) {
      char buf[512];
      size_t n;
      while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
      fclose(f);
    }
    CHECK(contains(text, "state=clean"),
          "the record file literally says state=clean");
  }
  launch_failure cuphead_started;
  cuphead_started.game = "Cuphead";
  CHECK(longan::launch_failure_store(local_state, launch_failure_state::running,
                                     cuphead_started) &&
            longan::launch_failure_store(local_state, launch_failure_state::clean,
                                         cuphead_clean) &&
            longan::launch_failure_load(local_state, &state, &loaded) &&
            state == launch_failure_state::clean,
        "clean after running overwrites it, never failed");

  printf("\n%d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
