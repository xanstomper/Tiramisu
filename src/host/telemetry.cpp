// tiramisu/src/host/telemetry.cpp
// Opt-in anonymous crash and launch telemetry (see telemetry.h).
#include "telemetry.h"

#if defined(_WIN32)
#include "host_log.h"
#endif
#include "settings.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <bcrypt.h>
#include <direct.h>
#include <io.h>
#include <unknwn.h>
#include <windows.h>
#include <winrt/base.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.System.Profile.h>
#include <winrt/Windows.Web.Http.h>
#include <Windows.Web.Http.Filters.h>
#else
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

extern "C" uint64_t trt_video_app_mem_mb(void);
extern "C" uint64_t trt_telemetry_presents(void);
extern "C" const char* trt_telemetry_last_api(void);
extern "C" int trt_telemetry_loaded_modules(char* buf, int cap);
extern "C" int trt_telemetry_failed_gpa_tail(char* buf, int cap);  // e127log

namespace longan {
namespace {

#if defined(_WIN32)
constexpr const char* k_sep = "\\";
#else
constexpr const char* k_sep = "/";
#endif

constexpr const char* k_fallback_app_version = "0.2.6.1";

struct gfx_error_entry {
  std::string key;
  bool counted = false;
  uint32_t count = 0;
};

std::mutex g_session_mu;
std::string g_session_game;
std::string g_session_exe;
std::string g_session_engine;
std::string g_session_id;
bool g_session_report_queued = false;
std::chrono::steady_clock::time_point g_session_start;
bool g_session_started = false;
std::unordered_map<std::string, uint32_t> g_session_missing_apis;
std::vector<std::string> g_session_missing_imports;
std::unordered_set<std::string> g_session_missing_imports_seen;
std::vector<std::string> g_session_failed_loads;
std::unordered_set<std::string> g_session_failed_loads_seen;
std::vector<gfx_error_entry> g_session_gfx_errors;
std::unordered_map<std::string, size_t> g_session_gfx_errors_idx;
std::vector<std::string> g_session_progress;
std::unordered_set<std::string> g_session_progress_seen;
std::deque<std::string> g_session_events;

// Diagnostic events that name WHY a launch died. Ordinary api:/ms: noise
// must never evict these from the 10-event record tail: the Mono (36),
// invalid-handle (69) and x86 host-fault clusters shipped detail-free
// records because the naming event fell out of the tail before the
// outcome was recorded. Priority events are capped at 72 chars so the
// server's per-event cap cannot truncate them either.
unsigned diagnostic_kind(const std::string& e) {
  if (e.rfind("mono:", 0) == 0) return 1;
  if (e.rfind("mapfail:", 0) == 0) return 2;
  if (e.rfind("fault:", 0) == 0) return 4;
  return 0;
}
bool is_priority_event(const std::string& e) { return diagnostic_kind(e) != 0; }
std::vector<std::pair<uint32_t, uint32_t>> g_session_exc;
uint64_t g_session_peak_mem_mb = 0;
std::string g_session_guard_hit;
std::atomic<uint32_t> g_session_launches{0};
std::atomic<uint64_t> g_queue_seq{0};
std::mutex g_io_mu;
std::atomic<bool> g_upload_running{false};
std::atomic<feedback_status> g_feedback_status{feedback_status::idle};

bool make_dirs(const std::string& path) {
  if (path.empty()) return false;
  std::string sofar;
  for (size_t i = 0; i <= path.size(); ++i) {
    const bool end = (i == path.size());
    if (!end && path[i] != '/' && path[i] != '\\') continue;
    sofar = path.substr(0, i);
    if (sofar.empty()) continue;
#if defined(_WIN32)
    if (sofar.size() == 2 && sofar[1] == ':') continue;
    if (_mkdir(sofar.c_str()) != 0 && errno != EEXIST) return false;
#else
    if (mkdir(sofar.c_str(), 0755) != 0 && errno != EEXIST) return false;
#endif
  }
  return true;
}

bool write_text_atomic(const std::string& path, const std::string& text) {
  const std::string tmp = path + ".tmp";
  FILE* f = fopen(tmp.c_str(), "wb");
  if (!f) return false;
  const bool ok_w = fwrite(text.data(), 1, text.size(), f) == text.size();
  const bool ok_c = fclose(f) == 0;
  if (ok_w && ok_c) {
#if defined(_WIN32)
    if (MoveFileExA(tmp.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
      return true;
    }
#else
    if (rename(tmp.c_str(), path.c_str()) == 0) return true;
#endif
  }
  remove(tmp.c_str());
  return false;
}

bool read_text_file(const std::string& path, size_t max_bytes, std::string* out) {
  if (!out) return false;
  out->clear();
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  char buf[4096];
  while (out->size() < max_bytes) {
    const size_t want = std::min(sizeof(buf), max_bytes - out->size());
    const size_t n = fread(buf, 1, want, f);
    if (n == 0) break;
    out->append(buf, n);
  }
  const bool err = ferror(f) != 0;
  fclose(f);
  return !err;
}

bool is_valid_uuid(std::string_view s) {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < s.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (s[i] != '-') return false;
    } else {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      if (!std::isxdigit(c)) return false;
    }
  }
  return true;
}

std::string trim_ascii(std::string s) {
  while (!s.empty() && static_cast<unsigned char>(s.back()) <= ' ') s.pop_back();
  size_t a = 0;
  while (a < s.size() && static_cast<unsigned char>(s[a]) <= ' ') ++a;
  return a ? s.substr(a) : s;
}

bool fill_random_bytes(uint8_t* dst, size_t len) {
#if defined(_WIN32)
  if (BCryptGenRandom(nullptr, dst, static_cast<ULONG>(len),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
    return true;
  }
#else
  FILE* f = fopen("/dev/urandom", "rb");
  if (f) {
    const size_t got = fread(dst, 1, len, f);
    fclose(f);
    if (got == len) return true;
  }
#endif
  try {
    std::random_device rd;
    std::mt19937_64 rng((static_cast<uint64_t>(rd()) << 32) ^
                        static_cast<uint64_t>(rd()) ^
                        static_cast<uint64_t>(std::time(nullptr)));
    size_t i = 0;
    while (i < len) {
      const uint64_t v = rng();
      const size_t chunk = std::min(sizeof(v), len - i);
      memcpy(dst + i, &v, chunk);
      i += chunk;
    }
    return true;
  } catch (...) {
    return false;
  }
}

std::string generate_uuid_v4() {
  uint8_t b[16]{};
  if (!fill_random_bytes(b, sizeof(b))) return {};
  b[6] = static_cast<uint8_t>((b[6] & 0x0Fu) | 0x40u);
  b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);
  char out[40];
  snprintf(out, sizeof(out),
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
           b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  return out;
}

std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char esc[8];
          snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(c));
          out += esc;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

bool ends_with_json(std::string_view name) {
  return name.size() > 5 && name.substr(name.size() - 5) == ".json";
}

std::vector<std::string> list_queue_names_locked(const std::string& dir) {
  std::vector<std::string> names;
  if (dir.empty()) return names;
#if defined(_WIN32)
  const std::string pattern = dir + k_sep + "*.json";
  struct _finddata_t fd;
  intptr_t h = _findfirst(pattern.c_str(), &fd);
  if (h == -1) return names;
  do {
    if (ends_with_json(fd.name)) names.emplace_back(fd.name);
  } while (_findnext(h, &fd) == 0);
  _findclose(h);
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return names;
  while (struct dirent* e = readdir(d)) {
    if (ends_with_json(e->d_name)) names.emplace_back(e->d_name);
  }
  closedir(d);
#endif
  std::sort(names.begin(), names.end());
  return names;
}

void trim_queue_locked(const std::string& dir, size_t max_keep) {
  const std::vector<std::string> names = list_queue_names_locked(dir);
  if (names.size() <= max_keep) return;
  const size_t drop = names.size() - max_keep;
  for (size_t i = 0; i < drop; ++i) {
    remove((dir + k_sep + names[i]).c_str());
  }
}

struct telemetry_record_fields {
  std::string kind;
  std::string launch_id;
  std::string anon_id;
  std::string app_version;
  std::string console;
  int os_build = 0;
  std::string game;
  std::string exe;
  std::string engine;
  int64_t session_secs = 0;
  uint64_t app_mem_mb = 0;
  std::string settings;
  std::string fault_code;
  std::string fault_module;
  std::string fault_offset;
  std::string phase;
  std::string outcome;
  uint32_t code = 0;
  std::vector<std::string> missing_apis;
  std::vector<std::string> missing_imports;
  std::vector<std::string> failed_loads;
  std::vector<std::string> gfx_errors;
  uint64_t peak_mem_mb = 0;
  uint64_t presents = 0;
  std::vector<std::string> progress;
  std::vector<std::string> last_events;
  std::vector<std::string> exc_seen;
  std::string last_api;
  std::string guard_hit;
  std::string exit_caller;
  std::vector<std::string> exit_gpa;  // e127log: failed GPA tail at exit
  std::string fault_addr;
  std::string fault_thread;
  uint32_t thread_id = 0;
  std::vector<std::string> loaded_modules;
  bool include_backtrace = false;
  std::vector<std::string> backtrace;
  uint32_t session_launches = 0;
  int64_t ts = 0;
};

void append_json_string_array(std::string& json, const char* key,
                              const std::vector<std::string>& items) {
  json += ",\"";
  json += key;
  json += "\":[";
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) json += ',';
    json += '"';
    json += json_escape(items[i]);
    json += '"';
  }
  json += ']';
}

std::string clamp_settings_snapshot(std::string_view raw) {
  std::string out;
  out.reserve(std::min<size_t>(raw.size(), k_telemetry_max_settings_bytes));
  for (unsigned char c : raw) {
    if (c >= 0x20 && c < 0x7F) out.push_back(static_cast<char>(c));
  }
  if (out.size() > k_telemetry_max_settings_bytes) {
    const size_t semi = out.rfind(';', k_telemetry_max_settings_bytes);
    if (semi != std::string::npos && semi > 0) {
      out.resize(semi);
    } else {
      out.resize(k_telemetry_max_settings_bytes);
    }
  }
  return out;
}

std::string sanitize_short_field(std::string_view raw, size_t max_len) {
  while (!raw.empty() && static_cast<unsigned char>(raw.front()) <= ' ') {
    raw.remove_prefix(1);
  }
  while (!raw.empty() && static_cast<unsigned char>(raw.back()) <= ' ') {
    raw.remove_suffix(1);
  }
  std::string out;
  out.reserve(std::min(raw.size(), max_len));
  for (size_t i = 0; i < raw.size() && out.size() < max_len; ++i) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    if (c >= 0x20 && c < 0x7F) out.push_back(static_cast<char>(c));
  }
  return out;
}

// FIELD CONTRACT: every key serialized below MUST also exist in the ingest
// server's field allowlist; the server silently drops keys it does not know.
// The server now accepts exit_gpa and launch_id. Older reports can lack
// either field. Coordinate future key changes with the ingest allowlist.
std::string serialize_record_raw(const telemetry_record_fields& r) {
  std::string json;
  json.reserve(768 + (r.missing_apis.size() + r.missing_imports.size() +
                      r.failed_loads.size() + r.gfx_errors.size() +
                      r.backtrace.size()) * 32);
  json += "{\"v\":3";
  json += ",\"kind\":\"";         json += json_escape(r.kind);         json += '"';
  if (!r.launch_id.empty()) {
    json += ",\"launch_id\":\"" + json_escape(r.launch_id) + '"';
  }
  json += ",\"anon_id\":\"";      json += json_escape(r.anon_id);      json += '"';
  json += ",\"app_version\":\"";  json += json_escape(r.app_version);  json += '"';
  json += ",\"console\":\"";      json += json_escape(r.console);      json += '"';
  json += ",\"os_build\":";       json += std::to_string(r.os_build);
  json += ",\"game\":\"";         json += json_escape(r.game);         json += '"';
  json += ",\"exe\":\"";          json += json_escape(r.exe);          json += '"';
  json += ",\"engine\":\"";       json += json_escape(r.engine);       json += '"';
  json += ",\"session_secs\":";   json += std::to_string(r.session_secs);
  json += ",\"app_mem_mb\":";     json += std::to_string(r.app_mem_mb);
  json += ",\"peak_mem_mb\":";    json += std::to_string(r.peak_mem_mb);
  json += ",\"presents\":";       json += std::to_string(r.presents);
  json += ",\"settings\":\"";     json += json_escape(r.settings);     json += '"';
  json += ",\"fault_code\":\"";   json += json_escape(r.fault_code);   json += '"';
  json += ",\"fault_module\":\""; json += json_escape(r.fault_module); json += '"';
  json += ",\"fault_offset\":\""; json += json_escape(r.fault_offset); json += '"';
  json += ",\"fault_addr\":\"";   json += json_escape(r.fault_addr);   json += '"';
  json += ",\"fault_thread\":\""; json += json_escape(r.fault_thread); json += '"';
  json += ",\"last_api\":\"";     json += json_escape(r.last_api);     json += '"';
  json += ",\"guard_hit\":\"";    json += json_escape(r.guard_hit);    json += '"';
  json += ",\"exit_caller\":\"";  json += json_escape(r.exit_caller);  json += '"';
  append_json_string_array(json, "exit_gpa", r.exit_gpa);
  json += ",\"phase\":\"";        json += json_escape(r.phase);        json += '"';
  json += ",\"outcome\":\"";      json += json_escape(r.outcome);      json += '"';
  json += ",\"code\":";           json += std::to_string(r.code);
  json += ",\"thread_id\":";      json += std::to_string(r.thread_id);
  append_json_string_array(json, "missing_apis", r.missing_apis);
  append_json_string_array(json, "missing_imports", r.missing_imports);
  append_json_string_array(json, "failed_loads", r.failed_loads);
  append_json_string_array(json, "gfx_errors", r.gfx_errors);
  append_json_string_array(json, "progress", r.progress);
  append_json_string_array(json, "last_events", r.last_events);
  append_json_string_array(json, "exc_seen", r.exc_seen);
  append_json_string_array(json, "loaded_modules", r.loaded_modules);
  if (r.include_backtrace) {
    append_json_string_array(json, "backtrace", r.backtrace);
  }
  json += ",\"session_launches\":"; json += std::to_string(r.session_launches);
  json += ",\"ts\":";               json += std::to_string(r.ts);
  json += '}';
  return json;
}

std::string serialize_record_capped(telemetry_record_fields r) {
  if (r.missing_apis.size() > k_telemetry_max_missing_apis) {
    r.missing_apis.resize(k_telemetry_max_missing_apis);
  }
  if (r.missing_imports.size() > k_telemetry_max_missing_imports) {
    r.missing_imports.resize(k_telemetry_max_missing_imports);
  }
  if (r.failed_loads.size() > k_telemetry_max_failed_loads) {
    r.failed_loads.resize(k_telemetry_max_failed_loads);
  }
  if (r.gfx_errors.size() > k_telemetry_max_gfx_errors) {
    r.gfx_errors.resize(k_telemetry_max_gfx_errors);
  }
  if (r.backtrace.size() > k_telemetry_max_backtrace) {
    r.backtrace.resize(k_telemetry_max_backtrace);
  }
  if (r.progress.size() > k_telemetry_max_progress) {
    r.progress.resize(k_telemetry_max_progress);
  }
  if (r.last_events.size() > k_telemetry_max_last_events) {
    r.last_events.resize(k_telemetry_max_last_events);
  }
  if (r.exc_seen.size() > k_telemetry_max_exc_seen) {
    r.exc_seen.resize(k_telemetry_max_exc_seen);
  }
  if (r.loaded_modules.size() > k_telemetry_max_loaded_modules) {
    r.loaded_modules.resize(k_telemetry_max_loaded_modules);
  }
  if (r.exit_gpa.size() > k_telemetry_max_exit_gpa) {
    r.exit_gpa.resize(k_telemetry_max_exit_gpa);
  }
  r.settings = clamp_settings_snapshot(r.settings);
  std::string json = serialize_record_raw(r);
  // The completeness fields are the most expendable: they shrink first so
  // the established drop order (missing_apis, failed_loads, backtrace,
  // missing_imports, gfx_errors) is preserved for oversized records.
  // Oversized record: ordinary events shrink first; priority diagnostics
  // (mono:/mapfail:/fault:) are dropped only in the final pass below.
  while (json.size() > k_telemetry_max_record_bytes) {
    auto it = r.last_events.begin();
    while (it != r.last_events.end() && is_priority_event(*it)) ++it;
    if (it == r.last_events.end()) break;
    r.last_events.erase(it);
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.exc_seen.empty()) {
    r.exc_seen.pop_back();
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.loaded_modules.empty()) {
    r.loaded_modules.pop_back();
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.progress.empty()) {
    r.progress.pop_back();
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.missing_apis.empty()) {
    r.missing_apis.pop_back();
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.failed_loads.empty()) {
    r.failed_loads.pop_back();
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.backtrace.empty()) {
    r.backtrace.pop_back();
    json = serialize_record_raw(r);
  }
  if (json.size() > k_telemetry_max_record_bytes) {
    if (r.game.size() > 256) r.game.resize(256);
    if (r.exe.size() > 256) r.exe.resize(256);
    if (r.fault_module.size() > 256) r.fault_module.resize(256);
    if (r.engine.size() > 64) r.engine.resize(64);
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.missing_imports.empty()) {
    r.missing_imports.pop_back();
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.gfx_errors.empty()) {
    r.gfx_errors.pop_back();
    json = serialize_record_raw(r);
  }
  while (json.size() > k_telemetry_max_record_bytes && !r.last_events.empty()) {
    r.last_events.erase(r.last_events.begin());
    json = serialize_record_raw(r);
  }
  return json;
}

bool enqueue_record_json(const std::string& local_state, bool opted_in,
                         const std::string& json) {
  if (!opted_in) {
    telemetry_purge_queue(local_state);
    return false;
  }
  if (local_state.empty() || json.empty() ||
      json.size() > k_telemetry_max_record_bytes) {
    return false;
  }
  const std::string qdir = telemetry_queue_dir(local_state);
  if (qdir.empty()) return false;

  std::lock_guard<std::mutex> lk(g_io_mu);
  if (!make_dirs(qdir)) return false;
  trim_queue_locked(qdir, k_telemetry_max_queue_files - 1);

  const uint64_t now_s = static_cast<uint64_t>(std::time(nullptr));
  const uint64_t seq = ++g_queue_seq;
  char fname[64];
  snprintf(fname, sizeof(fname), "%012llu-%08llu.json",
           static_cast<unsigned long long>(now_s),
           static_cast<unsigned long long>(seq));
  const std::string full_path = qdir + k_sep + fname;
  if (!write_text_atomic(full_path, json)) return false;
  trim_queue_locked(qdir, k_telemetry_max_queue_files);
  return true;
}

bool default_http_post(const std::string& url, const std::string& json_body) {
#if defined(_WIN32)
  try {
    using namespace winrt::Windows::Web::Http;
    using namespace winrt::Windows::Storage::Streams;
    HttpClient http;
    HttpStringContent content(winrt::to_hstring(json_body), UnicodeEncoding::Utf8,
                              L"application/json");
    auto resp = http.PostAsync(winrt::Windows::Foundation::Uri(winrt::to_hstring(url)),
                               content)
                    .get();
    return resp.IsSuccessStatusCode();
  } catch (...) {
    return false;
  }
#else
  (void)url;
  (void)json_body;
  return false;
#endif
}

std::string sanitize_api_name(std::string_view raw) {
  while (!raw.empty() && static_cast<unsigned char>(raw.front()) <= ' ') {
    raw.remove_prefix(1);
  }
  while (!raw.empty() && static_cast<unsigned char>(raw.back()) <= ' ') {
    raw.remove_suffix(1);
  }
  std::string out;
  out.reserve(std::min<size_t>(raw.size(), 160));
  for (size_t i = 0; i < raw.size() && out.size() < 160; ++i) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    if (c >= 0x20 && c < 0x7F) out.push_back(static_cast<char>(c));
  }
  return out;
}

}  // namespace

std::string telemetry_endpoint_url() {
  static const char k_scheme[] = "https://";
  static const char k_host[] = "zynema.org";
  static const char k_path_a[] = "/x/aabdeae313fed4";
  static const char k_path_b[] = "ad73c64cbd";
  std::string url;
  url.reserve(sizeof(k_scheme) + sizeof(k_host) + sizeof(k_path_a) +
              sizeof(k_path_b));
  url += k_scheme;
  url += k_host;
  url += k_path_a;
  url += k_path_b;
  return url;
}

std::string telemetry_feedback_json(const feedback_input& input, const std::string& id,
                                    const std::string& version, const std::string& console) {
  if (input.message.size() > k_feedback_max_characters * 4 || !is_valid_uuid(id)) return {};
  const std::string note = trim_ascii(input.message);
  if (note.empty()) return {};
  size_t characters = 0;
  for (unsigned char c : note) {
    if ((c < 32 && c != '\n' && c != '\t') || c == 127) return {};
    if ((c & 0xc0) != 0x80) ++characters;
  }
  if (characters > k_feedback_max_characters) return {};
  const bool bug = input.kind == feedback_kind::bug;
  std::string json = "{\"v\":1,\"category\":\"";
  json += bug ? "bug" : "feature";
  json += "\",\"id\":\"" + id + '"';
  json += ",\"message\":\"" + json_escape(note) + '"';
  json += ",\"app_version\":\"" + json_escape(sanitize_short_field(version, 48)) + '"';
  json += ",\"console\":\"" + json_escape(sanitize_short_field(console, 16)) + '"';
  if (bug && !input.game.empty()) {
    json += ",\"game\":\"" + json_escape(sanitize_short_field(telemetry_leaf_name(input.game), 160)) + '"';
  }
  if (bug && !input.launch_result.empty()) {
    json += ",\"launch_result\":\"" + json_escape(sanitize_short_field(input.launch_result, 64)) + '"';
  }
  if (bug && is_valid_uuid(input.launch_id)) json += ",\"launch_id\":\"" + input.launch_id + '"';
  json += '}';
  return json;
}

bool telemetry_send_feedback_async(const feedback_input& input, std::string& id) {
  auto expected = feedback_status::idle;
  if (!g_feedback_status.compare_exchange_strong(expected, feedback_status::sending)) return false;
  try {
    if (id.empty()) id = generate_uuid_v4();
    const auto json = telemetry_feedback_json(
        input, id, telemetry_app_version(), telemetry_console_family(detect_console_generation()));
    if (json.empty()) {
      g_feedback_status.store(feedback_status::rejected);
      return true;
    }
    std::thread([json]() {
      auto result = feedback_status::unavailable;
#if defined(_WIN32)
      try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        using namespace winrt::Windows::Web::Http;
        using namespace winrt::Windows::Foundation;
        using winrt::Windows::Storage::Streams::UnicodeEncoding;
        // The SDK ships the ABI for the filter even in projections that do not
        // include the HttpBaseProtocolFilter runtime class.
        const auto factory = winrt::get_activation_factory<winrt::Windows::Foundation::IActivationFactory>(
            RuntimeClass_Windows_Web_Http_Filters_HttpBaseProtocolFilter);
        const auto filter = factory.ActivateInstance<winrt::Windows::Foundation::IInspectable>();
        const auto options = filter.as<::ABI::Windows::Web::Http::Filters::IHttpBaseProtocolFilter>();
        winrt::check_hresult(options->put_AllowAutoRedirect(false));
        winrt::check_hresult(options->put_AllowUI(false));
        HttpClient client(filter.as<Filters::IHttpFilter>());
        HttpRequestMessage request(HttpMethod::Post(),
                                   Uri(winrt::to_hstring(telemetry_endpoint_url() + "/feedback")));
        request.Content(HttpStringContent(winrt::to_hstring(json), UnicodeEncoding::Utf8,
                                          L"application/json"));
        auto operation = client.SendRequestAsync(request, HttpCompletionOption::ResponseHeadersRead);
        if (operation.wait_for(std::chrono::seconds(15)) ==
            winrt::Windows::Foundation::AsyncStatus::Completed) {
          const auto status = static_cast<int>(operation.GetResults().StatusCode());
          if (status == 201 || status == 200) result = feedback_status::sent;
          else if (status == 400 || status == 409 || status == 413 || status == 422)
            result = feedback_status::rejected;
        } else {
          operation.Cancel();
        }
      } catch (...) {
      }
#endif
      g_feedback_status.store(result);
    }).detach();
  } catch (...) {
    g_feedback_status.store(feedback_status::unavailable);
  }
  return true;
}

feedback_status telemetry_take_feedback_status() {
  auto current = g_feedback_status.load();
  if (current != feedback_status::sending && current != feedback_status::idle)
    g_feedback_status.compare_exchange_strong(current, feedback_status::idle);
  return current;
}

std::string telemetry_session_report_id() {
  std::lock_guard<std::mutex> lk(g_session_mu);
  return g_session_report_queued ? g_session_id : std::string{};
}

std::string telemetry_dir(const std::string& local_state) {
  if (local_state.empty()) return {};
  return local_state + k_sep + "telemetry";
}

std::string telemetry_queue_dir(const std::string& local_state) {
  const std::string base = telemetry_dir(local_state);
  if (base.empty()) return {};
  return base + k_sep + "queue";
}

std::string telemetry_anon_id_path(const std::string& local_state) {
  const std::string base = telemetry_dir(local_state);
  if (base.empty()) return {};
  return base + k_sep + "anon_id.txt";
}

const char* telemetry_console_family(xbox_console_generation gen) {
  switch (gen) {
    case xbox_console_generation::xbox_one:
      return "one";
    case xbox_console_generation::xbox_one_s:
      return "one_s";
    case xbox_console_generation::xbox_one_x:
      return "one_x";
    case xbox_console_generation::xbox_series_s:
      return "series_s";
    case xbox_console_generation::xbox_series_x:
      return "series_x";
    case xbox_console_generation::pc_desktop:
    case xbox_console_generation::unknown:
    default:
      return "unknown";
  }
}

const char* telemetry_phase_name(launch_phase phase) {
  switch (phase) {
    case launch_phase::none:            return "none";
    case launch_phase::preparing:       return "preparing";
    case launch_phase::mounted:         return "mounted";
    case launch_phase::native_tls:      return "native_tls";
    case launch_phase::native_entry:    return "native_entry";
    case launch_phase::x86_execution:   return "x86_execution";
    case launch_phase::managed_runtime: return "managed_runtime";
    case launch_phase::native_mapping:  return "native_mapping";
    case launch_phase::native_sealing:  return "native_sealing";
    default:                            return "unknown";
  }
}

const char* telemetry_outcome_name(launch_outcome outcome) {
  switch (outcome) {
    case launch_outcome::none:        return "none";
    case launch_outcome::running:     return "running";
    case launch_outcome::returned:    return "returned";
    case launch_outcome::guest_exit:  return "guest_exit";
    case launch_outcome::guest_fault: return "guest_fault";
    case launch_outcome::host_fault:  return "host_fault";
    case launch_outcome::host_abort:  return "host_abort";
    case launch_outcome::host_exit:   return "host_exit";
    default:                          return "unknown";
  }
}

std::string telemetry_app_version() {
#if defined(_WIN32)
  try {
    const auto v = winrt::Windows::ApplicationModel::Package::Current().Id().Version();
    char buf[48];
    snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
             static_cast<unsigned>(v.Major), static_cast<unsigned>(v.Minor),
             static_cast<unsigned>(v.Build), static_cast<unsigned>(v.Revision));
    return buf;
  } catch (...) {
  }
#endif
  return k_fallback_app_version;
}

int telemetry_os_build() {
#if defined(_WIN32)
  try {
    using namespace winrt::Windows::System::Profile;
    const auto ver_h = AnalyticsInfo::VersionInfo().DeviceFamilyVersion();
    const std::string ver_s = winrt::to_string(ver_h);
    const uint64_t packed = strtoull(ver_s.c_str(), nullptr, 10);
    if (packed != 0) {
      return static_cast<int>((packed >> 16) & 0xFFFFu);
    }
  } catch (...) {
  }
#endif
  return 0;
}

std::string telemetry_leaf_name(const std::string& path) {
  if (path.empty()) return {};
  const size_t sl = path.find_last_of("\\/");
  return sl == std::string::npos ? path : path.substr(sl + 1);
}

void telemetry_begin_session(const std::string& game, const std::string& exe) {
  g_session_launches.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lk(g_session_mu);
  g_session_game = telemetry_leaf_name(game);
  g_session_exe = telemetry_leaf_name(exe);
  g_session_engine.clear();
  g_session_id.clear();
  g_session_report_queued = false;
  if (trt_settings_crash_report()) g_session_id = generate_uuid_v4();
  g_session_start = std::chrono::steady_clock::now();
  g_session_started = true;
  g_session_missing_apis.clear();
  g_session_missing_imports.clear();
  g_session_missing_imports_seen.clear();
  g_session_failed_loads.clear();
  g_session_failed_loads_seen.clear();
  g_session_gfx_errors.clear();
  g_session_gfx_errors_idx.clear();
  g_session_progress.clear();
  g_session_progress_seen.clear();
  g_session_events.clear();
  g_session_exc.clear();
  g_session_peak_mem_mb = 0;
  g_session_guard_hit.clear();
}

void telemetry_set_session_exe(const std::string& exe) {
  std::lock_guard<std::mutex> lk(g_session_mu);
  g_session_exe = telemetry_leaf_name(exe);
}

void telemetry_set_session_engine(const std::string& engine) {
  const std::string clean = sanitize_short_field(engine, 64);
  std::lock_guard<std::mutex> lk(g_session_mu);
  g_session_engine = clean;
}

std::string telemetry_session_game() {
  std::lock_guard<std::mutex> lk(g_session_mu);
  return g_session_game;
}

std::string telemetry_session_exe() {
  std::lock_guard<std::mutex> lk(g_session_mu);
  return g_session_exe;
}

std::string telemetry_session_engine() {
  std::lock_guard<std::mutex> lk(g_session_mu);
  return g_session_engine;
}

int64_t telemetry_session_elapsed_secs() {
  std::lock_guard<std::mutex> lk(g_session_mu);
  if (!g_session_started) return 0;
  const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::steady_clock::now() - g_session_start)
                           .count();
  return elapsed > 0 ? elapsed : 0;
}

uint32_t telemetry_session_launches() {
  return g_session_launches.load(std::memory_order_relaxed);
}

std::string telemetry_settings_snapshot(const host_settings& s) {
  // Engine-relevant configuration only (graphics, input, compat, memory/tuning).
  // Excluded: paths/names/free-form strings (network_games_root, mod_path,
  // mod_profile, launch_args, required_services) and UI/telemetry meta-toggles
  // (crash_report, telemetry_prompt_done, show_qr, log_lines, show_fps,
  // show_sysinfo, quick_menu_enabled).
  const std::string_view input_mode =
      (s.default_input == "auto" || s.default_input == "controller" ||
       s.default_input == "kbm" || s.default_input == "pad2kbm")
          ? std::string_view(s.default_input)
          : std::string_view("unknown");

  std::string out;
  out.reserve(384);
  auto add_str = [&](const char* k, std::string_view v) {
    const size_t need = (out.empty() ? 0 : 1) + std::strlen(k) + 1 + v.size();
    if (out.size() + need > k_telemetry_max_settings_bytes) return;
    if (!out.empty()) out.push_back(';');
    out += k;
    out.push_back('=');
    out.append(v.data(), v.size());
  };
  auto add_int = [&](const char* k, int v) {
    char buf[24];
    snprintf(buf, sizeof(buf), "%d", v);
    add_str(k, buf);
  };
  auto add_bool = [&](const char* k, bool v) {
    add_str(k, v ? "1" : "0");
  };

  add_str("default_input", input_mode);
  add_int("mouse_speed", s.mouse_speed);
  add_int("wheel_speed", s.wheel_speed);
  add_bool("pad_vibration", s.pad_vibration);
  add_int("input_deadzone", s.input_deadzone);
  add_int("os_major", s.os_major);
  add_int("os_minor", s.os_minor);
  add_int("os_build", s.os_build);
  add_bool("win11_personality", s.win11_personality);
  add_bool("write_watch", s.write_watch);
  add_bool("steam_auth", s.steam_auth);
  add_bool("fsb_decode", s.fsb_decode);
  add_bool("mods_enabled", s.mods_enabled);
  add_int("resolution_scale", s.resolution_scale);
  add_int("frame_rate_cap", s.frame_rate_cap);
  add_int("memory_budget_mb", s.memory_budget_mb);
  add_int("deferred_vmem_threshold_mb", s.deferred_vmem_threshold_mb);
  add_bool("vsync", s.vsync);
  add_bool("shader_cache", s.shader_cache);
  add_int("audio_buffer_ms", s.audio_buffer_ms);
  add_int("texture_quality", s.texture_quality);
  return out;
}

// Caller must hold g_session_mu. Keeps the last ~64 distinct-in-a-row
// notable events; records ship only the tail (k_telemetry_max_last_events).
void note_event_locked(const std::string& tag) {
  std::string clean = sanitize_api_name(tag);
  if (clean.empty()) return;
  if (is_priority_event(clean) && clean.size() > 72) clean.resize(72);
  if (!g_session_events.empty() && g_session_events.back() == clean) return;
  g_session_events.push_back(clean);
  while (g_session_events.size() > 64) {
    // Evict the oldest ordinary event first so a burst of api: noise
    // cannot push the naming diagnostic out of the ring.
    auto it = g_session_events.begin();
    while (it != g_session_events.end() && is_priority_event(*it)) ++it;
    if (it == g_session_events.end()) {
      // All diagnostics. Evict the oldest one with a newer sibling.
      unsigned seen = 0;
      for (auto pos = g_session_events.end(); pos != g_session_events.begin();) {
        const auto kind = diagnostic_kind(*--pos);
        if (seen & kind) it = pos;
        seen |= kind;
      }
    }
    g_session_events.erase(it);
  }
}

void telemetry_note_x86_stop(int status, uint32_t guest_eip) {
  char event[64];
  snprintf(event, sizeof(event), "fault:x86:status=%d:eip=%08x", status, guest_eip);
  telemetry_note_event(event);
}

void telemetry_note_event(const std::string& tag) {
  std::lock_guard<std::mutex> lk(g_session_mu);
  note_event_locked(tag);
}

void telemetry_mark_progress(const std::string& milestone) {
  const std::string clean = sanitize_api_name(milestone);
  if (clean.empty()) return;
  std::lock_guard<std::mutex> lk(g_session_mu);
  if (!g_session_progress_seen.insert(clean).second) return;
  if (g_session_progress.size() < 64) g_session_progress.push_back(clean);
  note_event_locked("ms:" + clean);
}

void telemetry_record_exception(uint32_t code) {
  char buf[16];
  snprintf(buf, sizeof(buf), "0x%08x", static_cast<unsigned>(code));
  std::lock_guard<std::mutex> lk(g_session_mu);
  for (auto& kv : g_session_exc) {
    if (kv.first == code) {
      ++kv.second;
      return;
    }
  }
  if (g_session_exc.size() < 64) {
    g_session_exc.push_back({code, 1});
    note_event_locked(std::string("exc:") + buf);
  }
}

std::vector<std::string> telemetry_session_progress(size_t max_items) {
  std::lock_guard<std::mutex> lk(g_session_mu);
  const size_t n = std::min(max_items, g_session_progress.size());
  return std::vector<std::string>(g_session_progress.begin(),
                                  g_session_progress.begin() + n);
}

std::vector<std::string> telemetry_session_last_events(size_t max_items) {
  std::lock_guard<std::mutex> lk(g_session_mu);
  if (g_session_events.size() <= max_items)
    return std::vector<std::string>(g_session_events.begin(),
                                    g_session_events.end());
  // Keep the latest priority diagnostics (up to 6 of the slots) plus the
  // latest ordinary events, in chronological order.
  const size_t pri_cap = max_items > 4 ? max_items - 4 : max_items;
  std::vector<bool> keep(g_session_events.size(), false);
  size_t kept = 0, pri_kept = 0;
  // Keep one latest event per family before allocating spare frame slots.
  unsigned seen = 0;
  for (size_t i = g_session_events.size(); i-- > 0 && kept < max_items;) {
    const auto kind = diagnostic_kind(g_session_events[i]);
    if (kind && !(seen & kind)) {
      keep[i] = true; ++kept; ++pri_kept;
      seen |= kind;
    }
  }
  for (size_t i = g_session_events.size(); i-- > 0 && kept < max_items;) {
    if (!keep[i] && is_priority_event(g_session_events[i]) && pri_kept < pri_cap) {
      keep[i] = true; ++kept; ++pri_kept;
    }
  }
  for (size_t i = g_session_events.size(); i-- > 0 && kept < max_items;) {
    if (!keep[i] && !is_priority_event(g_session_events[i])) {
      keep[i] = true; ++kept;
    }
  }
  for (size_t i = g_session_events.size(); i-- > 0 && kept < max_items;) {
    if (!keep[i]) { keep[i] = true; ++kept; }
  }
  std::vector<std::string> out;
  for (size_t i = 0; i < g_session_events.size(); ++i)
    if (keep[i]) out.push_back(g_session_events[i]);
  return out;
}

std::vector<std::string> telemetry_session_exc_seen(size_t max_items) {
  std::lock_guard<std::mutex> lk(g_session_mu);
  std::vector<std::string> out;
  for (const auto& kv : g_session_exc) {
    if (out.size() >= max_items) break;
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%08x", static_cast<unsigned>(kv.first));
    std::string entry(buf);
    if (kv.second > 1) entry += " x" + std::to_string(kv.second);
    out.push_back(entry);
  }
  return out;
}

void telemetry_record_guard_hit(const std::string& hit) {
  const std::string clean = sanitize_api_name(hit);
  if (clean.empty()) return;
  std::lock_guard<std::mutex> lk(g_session_mu);
  g_session_guard_hit = clean;
}

std::string telemetry_session_guard_hit() {
  std::lock_guard<std::mutex> lk(g_session_mu);
  return g_session_guard_hit;
}

std::string telemetry_session_last_api() {
  const char* name = trt_telemetry_last_api();
  return name ? sanitize_api_name(name) : std::string();
}

// e127log: the bridge's failed-GetProcAddress ring at record time. The
// record is written inside the exit trap, while bridge state is alive.
std::vector<std::string> telemetry_session_exit_gpa() {
  char buf[8 * 128];
  const int n = trt_telemetry_failed_gpa_tail(buf, static_cast<int>(sizeof(buf)));
  std::vector<std::string> out;
  if (n <= 0) return out;
  std::string all(buf);
  size_t pos = 0;
  while (pos < all.size() && out.size() < k_telemetry_max_exit_gpa) {
    const size_t nl = all.find('\n', pos);
    const std::string one = all.substr(pos, nl == std::string::npos ? nl : nl - pos);
    const std::string clean = sanitize_api_name(one);
    if (!clean.empty()) out.push_back(clean);
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return out;
}

std::vector<std::string> telemetry_session_loaded_modules() {
  char buf[4096];
  const int n = trt_telemetry_loaded_modules(buf, static_cast<int>(sizeof(buf)));
  std::vector<std::string> out;
  if (n <= 0) return out;
  std::string all(buf);
  size_t pos = 0;
  while (pos < all.size() && out.size() < k_telemetry_max_loaded_modules) {
    const size_t nl = all.find('\n', pos);
    const std::string one = all.substr(pos, nl == std::string::npos ? nl : nl - pos);
    const std::string clean = sanitize_api_name(telemetry_leaf_name(one));
    if (!clean.empty()) out.push_back(clean);
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return out;
}

uint64_t telemetry_session_peak_mem_mb() {
  const uint64_t now = trt_video_app_mem_mb();
  std::lock_guard<std::mutex> lk(g_session_mu);
  if (now > g_session_peak_mem_mb) g_session_peak_mem_mb = now;
  return g_session_peak_mem_mb;
}

void telemetry_record_missing_api(const std::string& name) {
  const std::string clean = sanitize_api_name(name);
  if (clean.empty()) return;
  std::lock_guard<std::mutex> lk(g_session_mu);
  if (g_session_missing_apis.size() >= 1024 &&
      g_session_missing_apis.find(clean) == g_session_missing_apis.end()) {
    return;
  }
  const uint32_t count = ++g_session_missing_apis[clean];
  if (count == 1) note_event_locked("api:" + clean);
}

void telemetry_record_missing_import(const std::string& name) {
  const std::string clean = sanitize_api_name(name);
  if (clean.empty()) return;
  std::lock_guard<std::mutex> lk(g_session_mu);
  if (g_session_missing_imports.size() >= 256 ||
      !g_session_missing_imports_seen.insert(clean).second) {
    return;
  }
  g_session_missing_imports.push_back(clean);
  note_event_locked("imp:" + clean);
}

void telemetry_record_failed_load(const std::string& module_name) {
  const std::string clean = sanitize_api_name(telemetry_leaf_name(module_name));
  if (clean.empty()) return;
  std::lock_guard<std::mutex> lk(g_session_mu);
  if (g_session_failed_loads.size() >= 128 ||
      !g_session_failed_loads_seen.insert(clean).second) {
    return;
  }
  g_session_failed_loads.push_back(clean);
  note_event_locked("loadfail:" + clean);
}

void telemetry_record_gfx_error(const std::string& error) {
  const std::string clean = sanitize_api_name(error);
  if (clean.empty()) return;
  std::lock_guard<std::mutex> lk(g_session_mu);
  if (g_session_gfx_errors_idx.find(clean) != g_session_gfx_errors_idx.end()) {
    return;
  }
  if (g_session_gfx_errors.size() >= 256) return;
  g_session_gfx_errors_idx.emplace(clean, g_session_gfx_errors.size());
  g_session_gfx_errors.push_back({clean, false, 1});
  note_event_locked("gfx:" + clean);
}

void telemetry_record_gfx_counted_error(const std::string& key) {
  const std::string clean = sanitize_api_name(key);
  if (clean.empty()) return;
  std::lock_guard<std::mutex> lk(g_session_mu);
  auto it = g_session_gfx_errors_idx.find(clean);
  if (it != g_session_gfx_errors_idx.end()) {
    auto& e = g_session_gfx_errors[it->second];
    e.counted = true;
    ++e.count;
    return;
  }
  if (g_session_gfx_errors.size() >= 256) return;
  g_session_gfx_errors_idx.emplace(clean, g_session_gfx_errors.size());
  g_session_gfx_errors.push_back({clean, true, 1});
}

void telemetry_observe_log(const char* line) {
  if (!line) return;
  // Once per session-second, fold the live memory counter into the peak.
  {
    static std::atomic<int64_t> last_sample{-1};
    const int64_t el = telemetry_session_elapsed_secs();
    if (el >= 0 && el != last_sample.load(std::memory_order_relaxed)) {
      last_sample.store(el, std::memory_order_relaxed);
      (void)telemetry_session_peak_mem_mb();
    }
  }

  std::string_view sv(line);
  if (!sv.empty() && sv.front() == '[') {
    const size_t rb = sv.find(']');
    if (rb != std::string_view::npos) {
      sv.remove_prefix(rb + 1);
      while (!sv.empty() && sv.front() == ' ') sv.remove_prefix(1);
    }
  }

  // ---- D. Managed unhandled exceptions -> last_events ----
  // "mono: unhandled exception <Type>: <message>" (emitted by the
  // RaiseException 0xe0000001 diagnostic): the type + message is the
  // only thing that distinguishes a missing Mono API from a game bug,
  // so it ships in last_events (tail) for the exit record.
  if (sv.starts_with("mono: unhandled exception ")) {
    std::string ev = "mono:";
    const std::string_view rest = sv.substr(26);
    ev += rest.substr(0, std::min<size_t>(rest.size(), 67));  // 72-char cap
    telemetry_note_event(ev);
    return;
  }

  // ---- A. Unimplemented API census ----
  if (sv.find("(unimplemented)") != std::string_view::npos) {
    // 1) "trt: STUB mod!sym called (unimplemented) -> ret=..."
    if (sv.starts_with("trt: ")) {
      sv.remove_prefix(5);
      const size_t sp = sv.find(' ');
      if (sp != std::string_view::npos) {
        sv.remove_prefix(sp + 1);
        const size_t end = sv.find(" called (unimplemented)");
        if (end != std::string_view::npos) {
          telemetry_record_missing_api(std::string(sv.substr(0, end)));
          return;
        }
      }
    }

    // 2) "d3d8: device slot N (Name) called (unimplemented)"
    //    "d3d9: device slot N (Name) called (unimplemented)"
    if (sv.starts_with("d3d8: device slot ") || sv.starts_with("d3d9: device slot ")) {
      const std::string_view prefix = sv.substr(0, 4);
      const size_t lp = sv.find('(');
      const size_t rp = sv.find(") called (unimplemented)");
      if (lp != std::string_view::npos && rp != std::string_view::npos && rp > lp + 1) {
        std::string name(prefix);
        name += ':';
        name += sv.substr(lp + 1, rp - (lp + 1));
        telemetry_record_missing_api(name);
        return;
      }
    }

    // 3) "d3d12: Name -> E_NOTIMPL (unimplemented)"
    if (sv.starts_with("d3d12: ")) {
      sv.remove_prefix(7);
      const size_t arrow = sv.find(" -> E_NOTIMPL (unimplemented)");
      if (arrow != std::string_view::npos) {
        telemetry_record_missing_api(std::string(sv.substr(0, arrow)));
        return;
      }
    }

    // 4) "<bridge>: Name called (unimplemented)" or "<bridge>: Name (unimplemented)"
    const size_t colon = sv.find(": ");
    size_t tag = sv.find(" called (unimplemented)");
    if (tag == std::string_view::npos) tag = sv.find(" (unimplemented)");
    if (colon != std::string_view::npos && tag != std::string_view::npos &&
        tag > colon + 2) {
      std::string name(sv.substr(0, colon));
      name += ':';
      name += sv.substr(colon + 2, tag - (colon + 2));
      telemetry_record_missing_api(name);
    }
    return;
  }

  // ---- A2. Resolver fall-throughs ----------------------------------
  // "modtrace: fallback mod!sym -> system (no bridge impl)": the export
  // resolved to the REAL console DLL. For a handle-taking core API that
  // is exactly the 0xC0000008 leak (a synthetic handle reaches the OS),
  // so census it as a missing API under its real name; the census also
  // notes an "api:" event, putting it in last_events.
  if (sv.starts_with("modtrace: fallback ")) {
    const std::string_view rest = sv.substr(19);
    const size_t end = rest.find(" -> system");
    if (end != std::string_view::npos && end > 0 &&
        rest.find('!') < end) {
      telemetry_record_missing_api(std::string(rest.substr(0, end)) +
                                   " (os fallback)");
    }
    return;
  }

  // NOTE: "kernel32: GetProcAddress(mod!sym) -> NULL" lines are NOT
  // handled here — section B censuses them as missing_imports.
  // Duplicating them here stole them from that census.

  // ---- B. Loader / runtime import gaps -> missing_imports ----
  // 1) "trt: PE32 import mod!sym is a NAMED GAP (...)"
  //    "trt: PE32 DELAY import mod!sym is a NAMED GAP (...)"
  if (sv.starts_with("trt: PE32 import ") || sv.starts_with("trt: PE32 DELAY import ")) {
    const size_t pfx = sv.starts_with("trt: PE32 DELAY import ") ? 23 : 17;
    const size_t end = sv.find(" is a NAMED GAP", pfx);
    if (end != std::string_view::npos && end > pfx) {
      const std::string_view imp = sv.substr(pfx, end - pfx);
      if (imp.find('!') != std::string_view::npos) {
        telemetry_record_missing_import(std::string(imp));
      }
    }
    return;
  }

  // 2) "x86: GetProcAddress(mod!sym) -> 0 (NAMED GAP: ...)"
  // 2b) "x86: GetProcAddress(handle 0x%08X, "sym") -> 0 (unknown module)"
  if (sv.starts_with("x86: GetProcAddress(")) {
    const size_t end = sv.find(") -> 0 (NAMED GAP", 20);
    if (end != std::string_view::npos && end > 20) {
      const std::string_view imp = sv.substr(20, end - 20);
      if (imp.find('!') != std::string_view::npos) {
        telemetry_record_missing_import(std::string(imp));
      }
    } else {
      // 2b: the guest asked for a symbol through a handle the trap does
      // not know (Bendy/UnityPlayer x86: the bogus 0x1000 delay-import
      // handle). Record handle-0xXXXXXXXX!symbol so the gap is visible
      // in telemetry instead of swallowed (missing_imports was EMPTY
      // on 0.2.45.0 for exactly this reason).
      static constexpr std::string_view kUnknownPfx = "x86: GetProcAddress(handle 0x";
      if (sv.starts_with(kUnknownPfx)) {
        const size_t hstart = kUnknownPfx.size();
        const size_t hend = sv.find(", \"", hstart);
        const size_t sstart = (hend == std::string_view::npos) ? std::string_view::npos : hend + 3;
        const size_t send = (sstart == std::string_view::npos) ? std::string_view::npos : sv.find('"', sstart);
        if (hend != std::string_view::npos && hend > hstart &&
            send != std::string_view::npos && send > sstart) {
          const std::string_view handle = sv.substr(hstart, hend - hstart);
          const std::string_view sym = sv.substr(sstart, send - sstart);
          if (!sym.empty()) {
            telemetry_record_missing_import("handle-0x" + std::string(handle) +
                                            "!" + std::string(sym));
          }
        }
      }
    }
    return;
  }

  // 3) "trt: FAIL IMPORT (unresolvable symbol): mod!sym"
  if (sv.starts_with("trt: FAIL IMPORT (unresolvable symbol): ")) {
    const std::string_view imp = sv.substr(40);
    if (imp.find('!') != std::string_view::npos) {
      telemetry_record_missing_import(std::string(imp));
    }
    return;
  }

  // 3b) Other loader failures: "trt: FAIL NO_BASE (fixed base required
  // but unavailable): VirtualAlloc/map failed". Only FAIL IMPORT was
  // captured before, so code-7/native_mapping records were detail-free
  // even though pe_loader logged the exact reason. Ship code+detail in
  // last_events (a field the server already accepts; keep it short
  // enough to survive the server's 72-char per-event cap).
  if (sv.starts_with("trt: FAIL ")) {
    const std::string_view rest = sv.substr(10);
    const size_t sp = rest.find(' ');
    const std::string_view code =
        (sp == std::string_view::npos) ? rest : rest.substr(0, sp);
    std::string_view detail;
    const size_t colon = rest.rfind("): ");
    if (colon != std::string_view::npos) {
      detail = rest.substr(colon + 3);
    } else {
      const size_t c2 = rest.find(": ");
      if (c2 != std::string_view::npos) detail = rest.substr(c2 + 2);
    }
    std::string ev = "mapfail:";
    ev += code.substr(0, std::min<size_t>(code.size(), 24));
    if (!detail.empty()) {
      ev += ':';
      ev += detail.substr(0, std::min<size_t>(detail.size(), 39));  // 72-char cap
    }
    telemetry_note_event(ev);
    return;
  }

  // 4) "trt: [AUTONOMOUS SYNTHESIS] synthesized dynamic API mod!sym (inferred ret=...)"
  if (sv.starts_with("trt: [AUTONOMOUS SYNTHESIS] synthesized dynamic API ")) {
    const std::string_view rest = sv.substr(52);
    const size_t sp = rest.find(" (");
    const std::string_view imp = (sp != std::string_view::npos) ? rest.substr(0, sp) : rest;
    if (imp.find('!') != std::string_view::npos) {
      telemetry_record_missing_import(std::string(imp));
    }
    return;
  }

  // 5) "trt: DELAY mod!sym -> fail-visible thunk (...)"
  if (sv.starts_with("trt: DELAY ")) {
    const size_t end = sv.find(" -> fail-visible thunk", 11);
    if (end != std::string_view::npos && end > 11) {
      const std::string_view imp = sv.substr(11, end - 11);
      if (imp.find('!') != std::string_view::npos) {
        telemetry_record_missing_import(std::string(imp));
      }
    }
    return;
  }

  // 6) "trt: unresolved cyclic DLL import: mod!sym"
  if (sv.starts_with("trt: unresolved cyclic DLL import: ")) {
    const std::string_view imp = sv.substr(35);
    if (imp.find('!') != std::string_view::npos) {
      telemetry_record_missing_import(std::string(imp));
    }
    return;
  }

  // Native loader lookups can bypass kernel32's export. Record both the
  // bounded success trace and named misses in the launch report.
  constexpr std::string_view ldr_prefix = "ntdll: LdrGetProcedureAddress(";
  if (sv.starts_with(ldr_prefix)) {
    const size_t end = sv.find(") -> ", ldr_prefix.size());
    if (end != std::string_view::npos && end > ldr_prefix.size()) {
      const auto query = sv.substr(ldr_prefix.size(), end - ldr_prefix.size());
      const auto status = sv.substr(end + 5);
      if (query.find('!') != std::string_view::npos) {
        if (status == "0xc000007a" || status == "0xc0000135" ||
            status == "0xc0000138" || status == "0xc0000139")
          telemetry_record_missing_import(std::string(query));
        else if (status == "0x00000000")
          telemetry_note_event("ldr:" + std::string(query));
      }
    }
    return;
  }

  // 7) "kernel32: GetProcAddress(mod!sym) -> NULL"
  if (sv.starts_with("kernel32: GetProcAddress(")) {
    const size_t end = sv.find(") -> NULL", 25);
    if (end != std::string_view::npos && end > 25) {
      const std::string_view imp = sv.substr(25, end - 25);
      if (imp.find('!') != std::string_view::npos) {
        telemetry_record_missing_import(std::string(imp));
      }
    }
    return;
  }

  // ---- C. Failed DLL loads -> failed_loads ----
  // 1) "trt: cannot read <path>"
  if (sv.starts_with("trt: cannot read ")) {
    telemetry_record_failed_load(std::string(sv.substr(17)));
    return;
  }

  // 2) "trt: guest image <name> failed to map (<reason>)"
  if (sv.starts_with("trt: guest image ")) {
    const size_t end = sv.find(" failed to map", 17);
    if (end != std::string_view::npos && end > 17) {
      telemetry_record_failed_load(std::string(sv.substr(17, end - 17)));
    }
    return;
  }

  // 3) "modtrace: LoadLibraryW -> \"name\" handle=NULL"
  //    "modtrace: LoadLibraryExW -> \"name\" flags=... handle=NULL"
  if (sv.starts_with("modtrace: LoadLibrary") &&
      sv.find("handle=NULL") != std::string_view::npos) {
    const size_t q1 = sv.find('"');
    const size_t q2 = (q1 != std::string_view::npos) ? sv.find('"', q1 + 1)
                                                     : std::string_view::npos;
    if (q2 != std::string_view::npos && q2 > q1 + 1) {
      const std::string_view mod = sv.substr(q1 + 1, q2 - (q1 + 1));
      if (mod != "(null)" && mod != "(unconvertible)") {
        telemetry_record_failed_load(std::string(mod));
      }
    }
    return;
  }

  // 4) "x86: LoadLibrary(\"name\") -> handle 0x00000000 ..."
  if (sv.starts_with("x86: LoadLibrary(\"") &&
      sv.find(") -> handle 0x00000000") != std::string_view::npos) {
    const size_t q2 = sv.find("\") -> handle 0x00000000", 18);
    if (q2 != std::string_view::npos && q2 > 18) {
      const std::string_view mod = sv.substr(18, q2 - 18);
      if (mod != "?") telemetry_record_failed_load(std::string(mod));
    }
  }
}

std::vector<missing_api_hit> telemetry_session_missing_apis(size_t max_items) {
  std::vector<missing_api_hit> out;
  {
    std::lock_guard<std::mutex> lk(g_session_mu);
    out.reserve(g_session_missing_apis.size());
    for (const auto& kv : g_session_missing_apis) {
      out.push_back({kv.first, kv.second});
    }
  }
  std::sort(out.begin(), out.end(),
            [](const missing_api_hit& a, const missing_api_hit& b) {
              if (a.count != b.count) return a.count > b.count;
              return a.name < b.name;
            });
  if (out.size() > max_items) out.resize(max_items);
  return out;
}

std::vector<std::string> telemetry_session_missing_imports(size_t max_items) {
  std::lock_guard<std::mutex> lk(g_session_mu);
  const size_t n = std::min(max_items, g_session_missing_imports.size());
  return std::vector<std::string>(g_session_missing_imports.begin(),
                                  g_session_missing_imports.begin() + n);
}

std::vector<std::string> telemetry_session_failed_loads(size_t max_items) {
  std::lock_guard<std::mutex> lk(g_session_mu);
  const size_t n = std::min(max_items, g_session_failed_loads.size());
  return std::vector<std::string>(g_session_failed_loads.begin(),
                                  g_session_failed_loads.begin() + n);
}

std::vector<std::string> telemetry_session_gfx_errors(size_t max_items) {
  std::lock_guard<std::mutex> lk(g_session_mu);
  std::vector<std::string> out;
  const size_t n = std::min(max_items, g_session_gfx_errors.size());
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const auto& e = g_session_gfx_errors[i];
    if (e.counted) {
      out.push_back(e.key + " x" + std::to_string(e.count));
    } else {
      out.push_back(e.key);
    }
  }
  return out;
}

std::string telemetry_get_or_create_anon_id(const std::string& local_state,
                                            bool opted_in) {
  if (!opted_in || local_state.empty()) return {};
  const std::string dir = telemetry_dir(local_state);
  const std::string path = telemetry_anon_id_path(local_state);
  std::lock_guard<std::mutex> lk(g_io_mu);
  std::string existing;
  if (read_text_file(path, 128, &existing)) {
    existing = trim_ascii(existing);
    if (is_valid_uuid(existing)) return existing;
  }
  if (!make_dirs(dir)) return {};
  const std::string uuid = generate_uuid_v4();
  if (uuid.empty()) return {};
  if (!write_text_atomic(path, uuid + "\n")) return {};
  return uuid;
}

int telemetry_purge_queue(const std::string& local_state) {
  const std::string qdir = telemetry_queue_dir(local_state);
  if (qdir.empty()) return 0;
  std::lock_guard<std::mutex> lk(g_io_mu);
  const std::vector<std::string> names = list_queue_names_locked(qdir);
  int removed = 0;
  for (const auto& name : names) {
    if (remove((qdir + k_sep + name).c_str()) == 0) ++removed;
  }
  return removed;
}

int telemetry_queue_count(const std::string& local_state) {
  const std::string qdir = telemetry_queue_dir(local_state);
  if (qdir.empty()) return 0;
  std::lock_guard<std::mutex> lk(g_io_mu);
  return static_cast<int>(list_queue_names_locked(qdir).size());
}

std::vector<std::string> telemetry_queue_files(const std::string& local_state) {
  const std::string qdir = telemetry_queue_dir(local_state);
  std::vector<std::string> out;
  if (qdir.empty()) return out;
  std::lock_guard<std::mutex> lk(g_io_mu);
  for (const auto& name : list_queue_names_locked(qdir)) {
    out.push_back(qdir + k_sep + name);
  }
  return out;
}

bool telemetry_record_crash(const std::string& local_state, bool opted_in,
                            const telemetry_crash_input& in) {
  try {
    if (!opted_in) {
      telemetry_purge_queue(local_state);
      return false;
    }
    const std::string anon_id = telemetry_get_or_create_anon_id(local_state, true);
    if (anon_id.empty()) return false;

    telemetry_record_fields r;
    r.kind = "crash";
    {
      std::lock_guard<std::mutex> lk(g_session_mu);
      r.launch_id = g_session_id;
    }
    r.anon_id = anon_id;
    r.app_version = in.app_version.empty() ? telemetry_app_version() : in.app_version;
    r.console = in.console_family.empty()
                    ? telemetry_console_family(detect_console_generation())
                    : in.console_family;
    r.os_build = in.os_build ? in.os_build : telemetry_os_build();
    r.game = in.game.empty() ? telemetry_session_game() : telemetry_leaf_name(in.game);
    r.exe = in.exe.empty() ? telemetry_session_exe() : telemetry_leaf_name(in.exe);
    r.engine = sanitize_short_field(
        in.engine.empty() ? telemetry_session_engine() : in.engine, 64);
    if (r.engine.empty()) r.engine = "unknown";
    r.session_secs =
        in.session_secs >= 0 ? in.session_secs : telemetry_session_elapsed_secs();
    r.app_mem_mb = in.app_mem_mb >= 0 ? static_cast<uint64_t>(in.app_mem_mb)
                                      : trt_video_app_mem_mb();
    r.settings = in.settings.empty() ? telemetry_settings_snapshot(settings_get())
                                   : clamp_settings_snapshot(in.settings);

    char fcode[16];
    snprintf(fcode, sizeof(fcode), "0x%08x", static_cast<unsigned>(in.fault_code));
    r.fault_code = fcode;
    r.fault_module = in.fault_module;
    r.fault_offset = in.fault_offset;
    r.fault_addr = sanitize_api_name(in.fault_addr);
    r.thread_id = in.thread_id;
    r.fault_thread = sanitize_api_name(in.fault_thread);
    r.phase = telemetry_phase_name(in.phase);
    r.outcome = telemetry_outcome_name(launch_outcome::guest_fault);
    r.code = in.fault_code;

    const auto hits = telemetry_session_missing_apis(k_telemetry_max_missing_apis);
    r.missing_apis.reserve(hits.size());
    for (const auto& h : hits) {
      r.missing_apis.push_back(
          h.count > 1 ? h.name + " x" + std::to_string(h.count) : h.name);
    }
    r.missing_imports = telemetry_session_missing_imports(k_telemetry_max_missing_imports);
    r.failed_loads = telemetry_session_failed_loads(k_telemetry_max_failed_loads);
    r.gfx_errors = telemetry_session_gfx_errors(k_telemetry_max_gfx_errors);
    r.progress = telemetry_session_progress();
    r.last_events = telemetry_session_last_events();
    r.exc_seen = telemetry_session_exc_seen();
    r.peak_mem_mb = telemetry_session_peak_mem_mb();
    if (r.peak_mem_mb < r.app_mem_mb) r.peak_mem_mb = r.app_mem_mb;
    r.presents = trt_telemetry_presents();
    r.last_api = telemetry_session_last_api();
    r.guard_hit = telemetry_session_guard_hit();
    r.loaded_modules = telemetry_session_loaded_modules();
    r.include_backtrace = true;
    r.backtrace.reserve(std::min(in.backtrace.size(), k_telemetry_max_backtrace));
    for (const auto& raw_frame : in.backtrace) {
      if (r.backtrace.size() >= k_telemetry_max_backtrace) break;
      const std::string clean = sanitize_api_name(telemetry_leaf_name(raw_frame));
      if (!clean.empty()) r.backtrace.push_back(clean);
    }
    r.session_launches = telemetry_session_launches();
    r.ts = in.ts ? in.ts : static_cast<int64_t>(std::time(nullptr));

    const auto launch_id = r.launch_id;
    const bool queued = enqueue_record_json(local_state, true, serialize_record_capped(std::move(r)));
    if (queued && !launch_id.empty()) {
      std::lock_guard<std::mutex> lk(g_session_mu);
      if (g_session_id == launch_id) g_session_report_queued = true;
    }
    return queued;
  } catch (...) {
    return false;
  }
}

bool telemetry_record_launch(const std::string& local_state, bool opted_in,
                             const telemetry_launch_input& in) {
  try {
    if (!opted_in) {
      telemetry_purge_queue(local_state);
      return false;
    }
    if (in.outcome == launch_outcome::none || in.outcome == launch_outcome::running) {
      return false;
    }
    const std::string anon_id = telemetry_get_or_create_anon_id(local_state, true);
    if (anon_id.empty()) return false;

    telemetry_record_fields r;
    r.kind = "launch";
    {
      std::lock_guard<std::mutex> lk(g_session_mu);
      r.launch_id = g_session_id;
    }
    r.anon_id = anon_id;
    r.app_version = in.app_version.empty() ? telemetry_app_version() : in.app_version;
    r.console = in.console_family.empty()
                    ? telemetry_console_family(detect_console_generation())
                    : in.console_family;
    r.os_build = in.os_build ? in.os_build : telemetry_os_build();
    r.game = in.game.empty() ? telemetry_session_game() : telemetry_leaf_name(in.game);
    r.exe = in.exe.empty() ? telemetry_session_exe() : telemetry_leaf_name(in.exe);
    r.engine = sanitize_short_field(
        in.engine.empty() ? telemetry_session_engine() : in.engine, 64);
    if (r.engine.empty()) r.engine = "unknown";
    r.session_secs =
        in.session_secs >= 0 ? in.session_secs : telemetry_session_elapsed_secs();
    r.app_mem_mb = in.app_mem_mb >= 0 ? static_cast<uint64_t>(in.app_mem_mb)
                                      : trt_video_app_mem_mb();
    r.settings = in.settings.empty() ? telemetry_settings_snapshot(settings_get())
                                   : clamp_settings_snapshot(in.settings);
    r.phase = telemetry_phase_name(in.phase);
    r.outcome = telemetry_outcome_name(in.outcome);
    if (!in.fault_module.empty()) {
      char fcode[16];
      snprintf(fcode, sizeof(fcode), "0x%08x", static_cast<unsigned>(in.code));
      r.fault_code = fcode;
      r.fault_module = telemetry_leaf_name(in.fault_module);
      r.fault_offset = sanitize_api_name(in.fault_offset);
    }
    r.fault_addr = sanitize_api_name(in.fault_addr);
    r.thread_id = in.thread_id;
    r.fault_thread = sanitize_api_name(in.fault_thread);
    r.exit_caller = sanitize_api_name(in.exit_caller);
    r.code = in.code;

    const auto hits = telemetry_session_missing_apis(k_telemetry_max_missing_apis);
    r.missing_apis.reserve(hits.size());
    for (const auto& h : hits) {
      r.missing_apis.push_back(
          h.count > 1 ? h.name + " x" + std::to_string(h.count) : h.name);
    }
    r.missing_imports = telemetry_session_missing_imports(k_telemetry_max_missing_imports);
    r.failed_loads = telemetry_session_failed_loads(k_telemetry_max_failed_loads);
    r.gfx_errors = telemetry_session_gfx_errors(k_telemetry_max_gfx_errors);
    r.progress = telemetry_session_progress();
    r.last_events = telemetry_session_last_events();
    r.exc_seen = telemetry_session_exc_seen();
    r.peak_mem_mb = telemetry_session_peak_mem_mb();
    if (r.peak_mem_mb < r.app_mem_mb) r.peak_mem_mb = r.app_mem_mb;
    r.presents = trt_telemetry_presents();
    r.last_api = telemetry_session_last_api();
    r.exit_gpa = telemetry_session_exit_gpa();
    r.guard_hit = telemetry_session_guard_hit();
    r.loaded_modules = telemetry_session_loaded_modules();
    r.session_launches = telemetry_session_launches();
    r.ts = in.ts ? in.ts : static_cast<int64_t>(std::time(nullptr));

    const auto launch_id = r.launch_id;
    const bool queued = enqueue_record_json(local_state, true, serialize_record_capped(std::move(r)));
    if (queued && !launch_id.empty()) {
      std::lock_guard<std::mutex> lk(g_session_mu);
      if (g_session_id == launch_id) g_session_report_queued = true;
    }
    return queued;
  } catch (...) {
    return false;
  }
}

int telemetry_flush_queue(const std::string& local_state, bool opted_in,
                          int max_uploads, const telemetry_post_fn& post_fn) {
  if (!opted_in) {
    telemetry_purge_queue(local_state);
    return 0;
  }
  if (local_state.empty() || max_uploads <= 0) return 0;

  const std::string qdir = telemetry_queue_dir(local_state);
  std::vector<std::string> files;
  {
    std::lock_guard<std::mutex> lk(g_io_mu);
    files = list_queue_names_locked(qdir);
  }
  if (files.empty()) return 0;

  const std::string url = telemetry_endpoint_url();
  const telemetry_post_fn sender = post_fn ? post_fn : telemetry_post_fn(default_http_post);
  int uploaded = 0;
  for (const auto& fname : files) {
    if (uploaded >= max_uploads) break;
    const std::string path = qdir + k_sep + fname;
    std::string body;
    {
      std::lock_guard<std::mutex> lk(g_io_mu);
      if (!read_text_file(path, k_telemetry_max_record_bytes + 1, &body) ||
          body.empty() || body.size() > k_telemetry_max_record_bytes) {
        // Corrupt or oversized file; drop it rather than wedging the queue.
        remove(path.c_str());
        continue;
      }
    }
    if (!sender(url, body)) {
      break;
    }
    {
      std::lock_guard<std::mutex> lk(g_io_mu);
      remove(path.c_str());
    }
    ++uploaded;
  }
  return uploaded;
}

void telemetry_start_upload_async(const std::string& local_state) {
  if (local_state.empty()) return;
  if (!trt_settings_crash_report()) {
    telemetry_purge_queue(local_state);
    return;
  }
  if (g_upload_running.exchange(true)) return;
  std::thread([local_state]() {
    struct clear_running {
      ~clear_running() { g_upload_running.store(false); }
    } guard;
#if defined(_WIN32)
    try {
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
    }
#endif
    if (!trt_settings_crash_report()) {
      telemetry_purge_queue(local_state);
      return;
    }
    const int n = telemetry_flush_queue(
        local_state, true, k_telemetry_max_uploads_per_startup,
        [](const std::string& url, const std::string& json_body) -> bool {
          if (!trt_settings_crash_report()) return false;
          return default_http_post(url, json_body);
        });
    if (!trt_settings_crash_report()) {
      telemetry_purge_queue(local_state);
      return;
    }
    if (n > 0) {
#if defined(_WIN32)
      char msg[96];
      snprintf(msg, sizeof(msg), "telemetry: uploaded %d queued report(s)", n);
      log_line(msg);
#else
      (void)n;
#endif
    }
  }).detach();
}

}  // namespace longan

extern "C" {
void trt_telemetry_gfx_error(const char* err) {
  if (err) longan::telemetry_record_gfx_error(err);
}

void trt_telemetry_gfx_shader_fail(void) {
  longan::telemetry_record_gfx_counted_error("shader_fail");
}

void trt_telemetry_progress(const char* name) {
  if (name) longan::telemetry_mark_progress(name);
}

void trt_telemetry_exception(uint32_t code) {
  longan::telemetry_record_exception(code);
}

void trt_telemetry_guard(const char* validator, uint64_t handle) {
  if (!validator) return;
  char buf[96];
  snprintf(buf, sizeof(buf), "%s h=0x%llx", validator,
           static_cast<unsigned long long>(handle));
  longan::telemetry_record_guard_hit(buf);
}
}
