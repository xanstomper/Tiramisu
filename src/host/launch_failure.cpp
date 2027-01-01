// tiramisu/src/host/launch_failure.cpp
// Failure-card wording and the one-record on-disk history (see the header).
#include "launch_failure.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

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

std::string sanitize_subject(const std::string& in, size_t max_len = 96) {
  std::string out;
  out.reserve(in.size() < max_len ? in.size() : max_len);
  for (unsigned char c : in) {
    if (out.size() >= max_len) break;
    if (c >= 0x20 && c < 0x7f) {
      out.push_back(static_cast<char>(c));
    } else if (c == '\n' || c == '\r' || c == '\t') {
      if (!out.empty() && out.back() != ' ') out.push_back(' ');
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

bool starts_with_ci(const std::string& s, const char* prefix) {
  for (size_t i = 0; prefix[i]; ++i) {
    if (i >= s.size()) return false;
    if (std::tolower(static_cast<unsigned char>(s[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

bool is_vc_runtime_dll(const std::string& dll) {
  return starts_with_ci(dll, "msvcp140") ||
         starts_with_ci(dll, "vcruntime140") ||
         starts_with_ci(dll, "concrt140") ||
         starts_with_ci(dll, "vcomp140") ||
         starts_with_ci(dll, "msvcr") ||
         starts_with_ci(dll, "ucrtbase");
}

bool parse_enriched_exit_127(const std::string& detail,
                             exit_127_kind* kind_out,
                             std::string* subject_out) {
  if (!kind_out || !subject_out) return false;
  *kind_out = exit_127_kind::unknown;
  subject_out->clear();
  const size_t pos = detail.find(" - ");
  if (pos == std::string::npos) return false;
  const std::string rest = detail.substr(pos + 3);
  if (rest.starts_with("missing DLL: ")) {
    *kind_out = exit_127_kind::missing_dll;
    std::string subj = rest.substr(13);
    const size_t err_pos = subj.find(" (err ");
    if (err_pos != std::string::npos) subj.resize(err_pos);
    *subject_out = subj;
    return !subject_out->empty();
  }
  if (rest.starts_with("missing export: ")) {
    *kind_out = exit_127_kind::missing_export;
    *subject_out = rest.substr(16);
    return !subject_out->empty();
  }
  if (rest.starts_with("module not loaded: ")) {
    *kind_out = exit_127_kind::module_not_loaded;
    *subject_out = rest.substr(19);
    return !subject_out->empty();
  }
  if (rest.starts_with("unimplemented API: ")) {
    *kind_out = exit_127_kind::unimplemented_api;
    *subject_out = rest.substr(19);
    return !subject_out->empty();
  }
  if (!rest.empty()) {
    *kind_out = exit_127_kind::guest_message;
    *subject_out = rest;
    return true;
  }
  return false;
}

}  // namespace

exit_127_diagnosis launch_failure_classify_exit_127(
    const char* failed_gpa_tail, const char* last_guest_dbg,
    const char* last_api) {
  (void)last_api;
  exit_127_diagnosis out;
  std::vector<std::string> entries;
  if (failed_gpa_tail && failed_gpa_tail[0]) {
    const char* p = failed_gpa_tail;
    while (*p) {
      const char* nl = std::strchr(p, '\n');
      const size_t len = nl ? static_cast<size_t>(nl - p) : std::strlen(p);
      if (len > 0) entries.emplace_back(p, len);
      if (!nl) break;
      p = nl + 1;
    }
  }

  int best_prio = 99;
  for (size_t idx = entries.size(); idx > 0; --idx) {
    const std::string& e = entries[idx - 1];
    if (e.starts_with("exit:") || e.starts_with("synth-load:")) continue;

    if (e.starts_with("load:")) {
      if (best_prio <= 1) continue;
      const size_t err_pos = e.rfind(":err=");
      std::string dll = (err_pos != std::string::npos && err_pos > 5)
                            ? e.substr(5, err_pos - 5)
                            : e.substr(5);
      uint32_t err = 0;
      if (err_pos != std::string::npos) {
        err = static_cast<uint32_t>(
            std::strtoul(e.c_str() + err_pos + 5, nullptr, 10));
      }
      dll = sanitize_subject(dll);
      if (!dll.empty()) {
        out.kind = exit_127_kind::missing_dll;
        out.subject = dll;
        out.raw_entry = e;
        out.win32_err = err;
        best_prio = 1;
      }
      continue;
    }
    if (e.starts_with("import:") || e.starts_with("delay:")) {
      if (best_prio <= 1) continue;
      const size_t colon = e.find(':');
      std::string sym = sanitize_subject(e.substr(colon + 1));
      if (!sym.empty()) {
        out.kind = exit_127_kind::missing_export;
        out.subject = sym;
        out.raw_entry = e;
        out.win32_err = 127;
        best_prio = 1;
      }
      continue;
    }
    if (e.starts_with("gmh-fail:")) {
      if (best_prio <= 2) continue;
      std::string dll = sanitize_subject(e.substr(9));
      if (!dll.empty()) {
        out.kind = exit_127_kind::module_not_loaded;
        out.subject = dll;
        out.raw_entry = e;
        out.win32_err = 126;
        best_prio = 2;
      }
      continue;
    }
    if (e.starts_with("stub:")) {
      if (best_prio <= 3) continue;
      std::string sym = sanitize_subject(e.substr(5));
      if (!sym.empty()) {
        out.kind = exit_127_kind::unimplemented_api;
        out.subject = sym;
        out.raw_entry = e;
        out.win32_err = 0;
        best_prio = 3;
      }
      continue;
    }
    if (e.find('!') != std::string::npos) {
      if (best_prio <= 1) continue;
      std::string sym = sanitize_subject(e);
      if (!sym.empty()) {
        out.kind = exit_127_kind::missing_export;
        out.subject = sym;
        out.raw_entry = e;
        out.win32_err = 127;
        best_prio = 1;
      }
    }
  }

  if (out.kind == exit_127_kind::unknown && last_guest_dbg && last_guest_dbg[0]) {
    std::string msg = sanitize_subject(last_guest_dbg, 96);
    if (!msg.empty()) {
      out.kind = exit_127_kind::guest_message;
      out.subject = msg;
      out.raw_entry = msg;
    }
  }
  return out;
}

std::string launch_failure_enrich_exit_detail(
    uint32_t exit_code, const char* base_detail, const char* failed_gpa_tail,
    const char* last_guest_dbg, const char* last_api) {
  const std::string base = base_detail ? base_detail : "";
  if (exit_code != 127) return base;
  const exit_127_diagnosis d =
      launch_failure_classify_exit_127(failed_gpa_tail, last_guest_dbg, last_api);
  switch (d.kind) {
    case exit_127_kind::missing_dll: {
      std::string s = base + " - missing DLL: " + d.subject;
      if (d.win32_err != 0) {
        char ebuf[24];
        snprintf(ebuf, sizeof(ebuf), " (err %u)", static_cast<unsigned>(d.win32_err));
        s += ebuf;
      }
      return s;
    }
    case exit_127_kind::missing_export:
      return base + " - missing export: " + d.subject;
    case exit_127_kind::module_not_loaded:
      return base + " - module not loaded: " + d.subject;
    case exit_127_kind::unimplemented_api:
      return base + " - unimplemented API: " + d.subject;
    case exit_127_kind::guest_message:
      return base + " - " + d.subject;
    case exit_127_kind::unknown:
      break;
  }
  return base;
}

bool launch_failure_is_missing_dependency(const std::string& detail) {
  exit_127_kind kind = exit_127_kind::unknown;
  std::string subj;
  if (!parse_enriched_exit_127(detail, &kind, &subj)) return false;
  return kind == exit_127_kind::missing_dll ||
         kind == exit_127_kind::missing_export ||
         kind == exit_127_kind::unimplemented_api;
}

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
  if (f.code == 127 || detail_mentions(f.detail, "ExitProcess(127)")) {
    exit_127_kind kind = exit_127_kind::unknown;
    std::string subj;
    if (parse_enriched_exit_127(f.detail, &kind, &subj)) {
      switch (kind) {
        case exit_127_kind::missing_dll:
          return "The game exited (127) because a required DLL could not be loaded: " + subj + ".";
        case exit_127_kind::missing_export:
          return "The game exited (127) because a required function is missing: " + subj + ".";
        case exit_127_kind::module_not_loaded:
          return "The game exited (127) because a required module was not loaded: " + subj + ".";
        case exit_127_kind::unimplemented_api:
          return "The game exited (127) after calling an unimplemented API: " + subj + ".";
        case exit_127_kind::guest_message:
          return "The game exited with code 127: " + subj + ".";
        case exit_127_kind::unknown:
          break;
      }
    }
    return "The game exited with code 127. The code alone cannot identify a missing file or function.";
  }
  if (f.code == 0xC0000005u || detail_mentions(f.detail, "0xc0000005"))
    return "The game crashed while accessing memory.";
  if (f.code == 0xC0000094u || detail_mentions(f.detail, "0xc0000094"))
    return "The game divided by zero.";
  return "Unknown failure — see the log.";
}

std::string launch_failure_advice(const launch_failure& f) {
  // Crash-loop guard wording outranks the generic retry advice: the card's
  // Retry button is a safe-mode retry when offered, and the user should
  // know what that turns off before pressing it.
  if (f.safe_mode_offered && f.safe_mode_used)
    return "Safe mode didn't fix this crash. The per-game log has this title's lines only.";
  if (f.safe_mode_offered)
    return "This game crashed the same way repeatedly. Retry in safe mode (TFX and mods off, default profile).";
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
  if (f.code == 127 || detail_mentions(f.detail, "ExitProcess(127)")) {
    exit_127_kind kind = exit_127_kind::unknown;
    std::string subj;
    if (parse_enriched_exit_127(f.detail, &kind, &subj)) {
      switch (kind) {
        case exit_127_kind::missing_dll:
          if (is_vc_runtime_dll(subj))
            return "Install or verify the Visual C++ runtime depot for " + subj + " and check the per-game log.";
          return "Verify that " + subj + " is present in the game folder and check the per-game log.";
        case exit_127_kind::missing_export:
          return "This game needs an unimplemented Windows export (" + subj + "). Keep the per-game log for a compatibility report.";
        case exit_127_kind::module_not_loaded:
          return "Check that all game files and " + subj + " are present, then review the per-game log.";
        case exit_127_kind::unimplemented_api:
          return "This game called an unimplemented API (" + subj + "). Keep the per-game log for a compatibility report.";
        case exit_127_kind::guest_message:
          return "Read the per-game log for the full message before retrying.";
        case exit_127_kind::unknown:
          break;
      }
    }
    return "Retry. If it stops again, check that the game is supported and read the log.";
  }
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
  if (failure.streak_count > 0)
    fprintf(file, "streak=%d\n", failure.streak_count);
  const std::string streak_key = one_line(failure.streak_key);
  if (!streak_key.empty())
    fprintf(file, "streak_key=%s\n", streak_key.c_str());
  if (failure.safe_mode_offered) fprintf(file, "safe_offer=1\n");
  if (failure.safe_mode_used) fprintf(file, "safe_used=1\n");
  const std::string game_log = one_line(failure.game_log);
  if (!game_log.empty()) fprintf(file, "game_log=%s\n", game_log.c_str());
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
    else if (key == "streak" && failure)
      failure->streak_count = atoi(value.c_str());
    else if (key == "streak_key" && failure) failure->streak_key = value;
    else if (key == "safe_offer" && failure)
      failure->safe_mode_offered = value != "0";
    else if (key == "safe_used" && failure)
      failure->safe_mode_used = value != "0";
    else if (key == "game_log" && failure) failure->game_log = value;
  }
  fclose(file);
  return saw_version && state && *state != launch_failure_state::none;
}

}  // namespace longan
