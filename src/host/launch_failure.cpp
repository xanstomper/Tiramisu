// tiramisu/src/host/launch_failure.cpp
// Failure-card wording and the one-record on-disk history (see the header).
#include "launch_failure.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace longan {
namespace {

#if defined(_WIN32)
constexpr const char* k_sep = "\\";
#else
constexpr const char* k_sep = "/";
#endif

constexpr const char* k_record_name = "launch_failure.txt";

bool detail_mentions(const std::string& detail, const char* needle) {
  return !detail.empty() && detail.find(needle) != std::string::npos;
}

// This detail comes from trt_map_seh_error; keep its code/address unchanged.
bool is_mapping_fault(const std::string& detail) {
  return detail.rfind("host exception 0x", 0) == 0 &&
         detail.ends_with(" during PE mapping");
}

const char* state_name(launch_failure_state state) {
  switch (state) {
    case launch_failure_state::running: return "running";
    case launch_failure_state::failed: return "failed";
    case launch_failure_state::dismissed: return "dismissed";
    case launch_failure_state::clean: return "clean";
    case launch_failure_state::none: break;
  }
  return "none";
}

launch_failure_state state_from_name(const std::string& name) {
  if (name == "running") return launch_failure_state::running;
  if (name == "failed") return launch_failure_state::failed;
  if (name == "dismissed") return launch_failure_state::dismissed;
  if (name == "clean") return launch_failure_state::clean;
  return launch_failure_state::none;
}

std::string record_path(const std::string& local_state) {
  if (local_state.empty()) return std::string();
  return local_state + k_sep + k_record_name;
}

// Values are one line each: a newline in a game name or a detail line would
// split the record, so fold them to spaces.
std::string one_line(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (char c : in) out += (c == '\n' || c == '\r') ? ' ' : c;
  return out;
}

}  // namespace

std::string launch_failure_explanation(const launch_failure& f) {
  // A host fault outranks the code: from the user's side the app vanished.
  if (f.host_fault) return "The game took the whole app down.";
  if (f.code == 7 && f.detail.starts_with("NO_BASE ("))
    return "The game requires a fixed memory address that was unavailable.";
  if (f.code == 6 && f.detail.starts_with("SECTION_BOUNDS ("))
    return "A section of the executable extends outside the file or its mapped image.";
  if (f.code == 19 && f.detail.starts_with("x86 could not call "))
    return "The 32-bit engine stopped at a call it could not handle.";
  if (f.code == 19 && f.detail.starts_with("x86 stopped with status "))
    return "The 32-bit engine stopped while executing game code.";
  if (is_mapping_fault(f.detail))
    return "Tiramisu stopped while loading the executable. The game did not start.";
  if (f.code == 127 || detail_mentions(f.detail, "ExitProcess(127)"))
    return "The game exited with code 127. The code alone cannot identify a missing file or function.";
  if (f.code == 0xC0000005u || detail_mentions(f.detail, "0xc0000005"))
    return "The game crashed while accessing memory.";
  if (f.code == 0xC0000094u || detail_mentions(f.detail, "0xc0000094"))
    return "The game divided by zero.";
  return "Unknown failure — see the log.";
}

std::string launch_failure_advice(const launch_failure& f) {
  if (f.host_fault)
    return "Retry. If the app closes again, check that the game is supported.";
  if (f.code == 7 && f.detail.starts_with("NO_BASE ("))
    return "Keep the launch log. The loader could not move this executable to another address.";
  if (f.code == 6 && f.detail.starts_with("SECTION_BOUNDS ("))
    return "Verify the installation against your original files before retrying.";
  if (f.code == 19 && (f.detail.starts_with("x86 stopped with status ") ||
                       f.detail.starts_with("x86 could not call ")))
    return "Keep the log with the 32-bit stop details and instruction address.";
  if (is_mapping_fault(f.detail))
    return "Save this attempt’s Tiramisu log before trying again.";
  if (f.code == 127 || detail_mentions(f.detail, "ExitProcess(127)"))
    return "Retry. If it stops again, check that the game is supported and read the log.";
  if (f.code == 0xC0000005u || f.code == 0xC0000094u ||
      detail_mentions(f.detail, "0xc0000005") ||
      detail_mentions(f.detail, "0xc0000094"))
    return "Retry. If it keeps crashing, the game is not supported yet.";
  return "Retry, and check that the game is supported. The log names the last thing it asked for.";
}

launch_support_status launch_support_decide(const launch_support_evidence& ev) {
  // A clean run is direct evidence the game can boot; it outranks a stale
  // preflight that says otherwise.
  if (ev.ran_clean_before) return launch_support_status::supported;
  // Not supported: the same fault repeats under a may_not_boot preflight, or
  // the game never ran clean and the crash is a missing-import / engine blocker.
  if (ev.same_fault_before &&
      ev.preflight == launch_verdict_state::may_not_boot)
    return launch_support_status::not_supported;
  if (!ev.ran_clean_before && ev.missing_import)
    return launch_support_status::not_supported;
  // Supported: the preflight says it should boot and this crash is a one-off.
  if (ev.preflight == launch_verdict_state::should_boot && !ev.same_fault_before)
    return launch_support_status::supported;
  // Everything else, including no evidence at all, is probably supported.
  return launch_support_status::probably_supported;
}

std::string launch_support_line(launch_support_status status,
                                const launch_support_evidence& ev) {
  switch (status) {
    case launch_support_status::supported:
      if (ev.ran_clean_before)
        return "Supported — it has booted clean before, this crash looks like a one-off.";
      return "Supported — the preflight says it should boot and this crash is new.";
    case launch_support_status::not_supported:
      if (ev.same_fault_before &&
          ev.preflight == launch_verdict_state::may_not_boot)
        return "Not supported — it has crashed this same way before.";
      return "Not supported — a file it needs isn't here.";
    case launch_support_status::probably_supported:
    default:
      if (ev.preflight == launch_verdict_state::unknown && !ev.ran_clean_before &&
          !ev.same_fault_before && !ev.missing_import)
        return "Probably supported — no history yet.";
      return "Probably supported — no known blocker, this crash isn't a known pattern.";
  }
}

const char* launch_support_name(launch_support_status status) {
  switch (status) {
    case launch_support_status::supported: return "supported";
    case launch_support_status::not_supported: return "not_supported";
    case launch_support_status::probably_supported: break;
  }
  return "probably_supported";
}

launch_support_status launch_support_from_name(const std::string& name) {
  if (name == "supported") return launch_support_status::supported;
  if (name == "not_supported") return launch_support_status::not_supported;
  return launch_support_status::probably_supported;
}

std::string launch_failure_code_line(const launch_failure& f) {
  if (!f.detail.empty()) return f.detail;
  char buf[48];
  if (f.host_fault && f.code == 0) return "host stopped before it could report a code";
  if (f.code == 0) return "no code reported";
  snprintf(buf, sizeof(buf), "code 0x%08x", static_cast<unsigned>(f.code));
  return buf;
}

bool launch_record_return(const std::string& local_state, const std::string& game,
                          uint64_t presents) {
  launch_failure record;
  if (presents && !game.empty()) record.game = game;
  return launch_failure_store(local_state, record.game.empty() ? launch_failure_state::none
                                                               : launch_failure_state::clean, record);
}

bool launch_has_clean_record(const std::string& local_state, const std::string& game) {
  launch_failure_state state = launch_failure_state::none;
  launch_failure prev;
  if (game.empty() || !launch_failure_load(local_state, &state, &prev) ||
      state != launch_failure_state::clean) return false;
#if defined(_WIN32)
  return _stricmp(prev.game.c_str(), game.c_str()) == 0;
#else
  return strcasecmp(prev.game.c_str(), game.c_str()) == 0;
#endif
}

bool launch_failure_store(const std::string& local_state,
                          launch_failure_state state,
                          const launch_failure& failure) {
  const std::string path = record_path(local_state);
  if (path.empty()) return false;
  FILE* file = fopen(path.c_str(), "wb");
  if (!file) return false;
  fprintf(file, "v1\n");
  fprintf(file, "state=%s\n", state_name(state));
  if (failure.host_fault) fprintf(file, "host=1\n");
  fprintf(file, "code=%08x\n", static_cast<unsigned>(failure.code));
  const std::string game = one_line(failure.game);
  if (!game.empty()) fprintf(file, "game=%s\n", game.c_str());
  const std::string detail = one_line(failure.detail);
  if (!detail.empty()) fprintf(file, "detail=%s\n", detail.c_str());
  fprintf(file, "support=%s\n", launch_support_name(failure.support));
  const std::string why = one_line(failure.support_why);
  if (!why.empty()) fprintf(file, "support_why=%s\n", why.c_str());
  const bool ok = fflush(file) == 0 && ferror(file) == 0;
  fclose(file);
  return ok;
}

bool launch_failure_load(const std::string& local_state,
                         launch_failure_state* state, launch_failure* failure) {
  if (state) *state = launch_failure_state::none;
  if (failure) *failure = {};
  const std::string path = record_path(local_state);
  if (path.empty()) return false;
  FILE* file = fopen(path.c_str(), "rb");
  if (!file) return false;
  bool saw_version = false;
  char line[512];
  while (fgets(line, sizeof(line), file)) {
    std::string text(line);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.pop_back();
    if (text == "v1") { saw_version = true; continue; }
    const size_t eq = text.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = text.substr(0, eq);
    const std::string value = text.substr(eq + 1);
    if (key == "state" && state) *state = state_from_name(value);
    else if (key == "host" && failure) failure->host_fault = value != "0";
    else if (key == "code" && failure)
      failure->code = static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 16));
    else if (key == "game" && failure) failure->game = value;
    else if (key == "detail" && failure) failure->detail = value;
    else if (key == "support" && failure)
      failure->support = launch_support_from_name(value);
    else if (key == "support_why" && failure) failure->support_why = value;
  }
  fclose(file);
  return saw_version && state && *state != launch_failure_state::none;
}

}  // namespace longan
