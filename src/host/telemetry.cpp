// tiramisu/src/host/telemetry.cpp
// Opt-in anonymous crash and launch telemetry (see telemetry.h).
#include "telemetry.h"

#if defined(_WIN32)
#include "host_log.h"
#endif
#include "settings.h"

#include <algorithm>
#include <array>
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
// Render breakdown (Slice 4, bridge_d3d.cpp): per-backend real presents
// in trt_present_backend order (d3d11,d3d12,d3d9,d3d8,ddraw,vk,gl),
// generated apart, last present resolution.
extern "C" void trt_telemetry_present_breakdown(uint64_t* out_by_backend,
                                                uint64_t* out_generated,
                                                uint32_t* out_res_w,
                                                uint32_t* out_res_h);
extern "C" const char* trt_telemetry_last_api(void);
extern "C" void x86_copy_last_import_global(char* out, size_t cap);
extern "C" int trt_telemetry_loaded_modules(char* buf, int cap);
extern "C" int trt_telemetry_failed_gpa_tail(char* buf, int cap);  // e127log
extern "C" int trt_telemetry_api_tail(char* buf, int cap);
extern "C" uint32_t trt_telemetry_exit_last_error(void);

namespace longan {
namespace {

#if defined(_WIN32)
constexpr const char* k_sep = "\\";
#else
constexpr const char* k_sep = "/";
#endif

constexpr const char* k_fallback_app_version = "0.2.70.0";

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

// Perf instrumentation state (audit fix #1). Atomics only: present/IO/shader
// hot paths must not take g_session_mu. Reset by telemetry_begin_session;
// inactive (summary empty, marks ignored) until the first session begins,
// so records assembled without a session carry no perf lines.
// g_perf_start is written only in perf_reset (launch setup, guest not yet
// running) and read by phase/present marks thereafter.
std::atomic<bool> g_perf_active{false};
std::chrono::steady_clock::time_point g_perf_start{};
std::array<std::atomic<int64_t>, 3> g_perf_phase_ms{};
std::atomic<int64_t> g_perf_last_present_us{0};
// Frame-time histogram buckets (us): <8k <17k <25k <34k <50k <100k >=100k
// (~120fps / 60fps / 40fps / 30fps / 20fps / 10fps / slower).
constexpr uint64_t k_perf_frame_bucket_us[6] = {8000, 17000, 25000,
                                                34000, 50000, 100000};
std::array<std::atomic<uint64_t>, 7> g_perf_frame_buckets{};
std::atomic<uint64_t> g_perf_frame_count{0};
std::atomic<uint64_t> g_perf_frame_sum_us{0};
std::atomic<uint64_t> g_perf_frame_max_us{0};
std::atomic<uint64_t> g_perf_shader_compiles{0};
std::atomic<uint64_t> g_perf_shader_fails{0};
std::atomic<uint64_t> g_perf_shader_us{0};
std::atomic<uint64_t> g_perf_shader_max_us{0};
std::atomic<uint64_t> g_perf_cache_hits{0};
std::atomic<uint64_t> g_perf_cache_misses{0};
std::atomic<uint64_t> g_perf_io_reads{0};
std::atomic<uint64_t> g_perf_io_read_bytes{0};
std::atomic<uint64_t> g_perf_io_writes{0};
std::atomic<uint64_t> g_perf_io_write_bytes{0};
std::atomic<uint64_t> g_perf_io_us{0};
std::atomic<uint64_t> g_perf_io_max_us{0};

// Guest funnel state (Slice 3). Atomics only, like perf: present/input/
// write hot paths must not take g_session_mu except for the one-time
// progress milestone when a stage is first marked. Inactive until the
// first telemetry_begin_session, so no-session records stay old-schema.
std::atomic<bool> g_funnel_active{false};
std::atomic<int> g_funnel_furthest{0};
std::array<std::atomic<int64_t>, 9> g_funnel_stage_ms{};
std::atomic<uint32_t> g_funnel_input_count{0};
std::atomic<uint32_t> g_funnel_save_count{0};
std::atomic<bool> g_funnel_audio_started{false};
std::atomic<uint64_t> g_funnel_real_presents{0};
std::atomic<int64_t> g_funnel_first_present_ms{-1};

// Hang heartbeat state (Slice 5, see telemetry.h). Atomics only: the
// present/input/stage hot paths and the watchdog thread never take
// g_session_mu. Inactive until the first telemetry_begin_session.
std::atomic<bool> g_hb_active{false};
std::atomic<int64_t> g_hb_last_progress_ms{0};
std::atomic<int64_t> g_hb_longest_ms{0};
std::atomic<bool> g_hb_hung_latched{false};
std::atomic<bool> g_hb_concluded{false};
std::atomic<uint64_t> g_hb_generation{0};
std::atomic<uint64_t> g_hb_watchdog_generation{0};

int64_t funnel_now_ms();  // defined below (perf clock, session t0)

void heartbeat_observe_stretch_ms(int64_t stretch_ms) {
  if (stretch_ms <= 0) return;
  int64_t cur = g_hb_longest_ms.load(std::memory_order_relaxed);
  while (stretch_ms > cur &&
         !g_hb_longest_ms.compare_exchange_weak(
             cur, stretch_ms, std::memory_order_relaxed)) {
  }
  if (stretch_ms >= k_telemetry_hang_threshold_ms)
    g_hb_hung_latched.store(true, std::memory_order_relaxed);
}

// Real guest progress at ms since begin_session: closes the open
// stretch (latching longest/hung) and moves the progress clock
// forward only -- an out-of-order stamp never rewinds it.
void heartbeat_progress_ms(int64_t ms) {
  if (!g_hb_active.load(std::memory_order_relaxed) || ms < 0) return;
  int64_t last = g_hb_last_progress_ms.load(std::memory_order_relaxed);
  while (ms > last) {
    if (g_hb_last_progress_ms.compare_exchange_weak(
            last, ms, std::memory_order_relaxed)) {
      heartbeat_observe_stretch_ms(ms - last);
      return;
    }
  }
}

void heartbeat_reset() {
  g_hb_longest_ms.store(0, std::memory_order_relaxed);
  g_hb_last_progress_ms.store(0, std::memory_order_relaxed);
  g_hb_hung_latched.store(false, std::memory_order_relaxed);
  g_hb_concluded.store(false, std::memory_order_relaxed);
  g_hb_generation.fetch_add(1, std::memory_order_relaxed);
  g_hb_active.store(true, std::memory_order_relaxed);
}

// Watchdog thread body (opt-in sessions only, spawned in
// telemetry_begin_session): 1 s tick latching the open no-progress
// stretch while the guest is alive, so a hang is recorded even if
// progress later resumes. Exits when the session concludes, a new
// session begins, or crash_report opt-in is turned off. Touches
// atomics + the settings getter only; never fabricates progress.
void heartbeat_watchdog(uint64_t generation) {
  uint64_t cur = g_hb_watchdog_generation.load(std::memory_order_relaxed);
  while (generation > cur &&
         !g_hb_watchdog_generation.compare_exchange_weak(
             cur, generation, std::memory_order_relaxed)) {
  }
  while (generation == g_hb_generation.load(std::memory_order_relaxed) &&
         !g_hb_concluded.load(std::memory_order_relaxed)) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    if (generation != g_hb_generation.load(std::memory_order_relaxed) ||
        g_hb_concluded.load(std::memory_order_relaxed))
      break;
    if (!trt_settings_crash_report()) break;  // opt-in revoked
    const int64_t last =
        g_hb_last_progress_ms.load(std::memory_order_relaxed);
    const int64_t now = funnel_now_ms();
    if (now > last) heartbeat_observe_stretch_ms(now - last);
  }
  uint64_t expected = generation;
  g_hb_watchdog_generation.compare_exchange_strong(
      expected, 0, std::memory_order_relaxed);
}

void funnel_reset() {
  g_funnel_furthest.store(0, std::memory_order_relaxed);
  for (auto& s : g_funnel_stage_ms) s.store(-1, std::memory_order_relaxed);
  g_funnel_stage_ms[0].store(0, std::memory_order_relaxed);
  g_funnel_input_count.store(0, std::memory_order_relaxed);
  g_funnel_save_count.store(0, std::memory_order_relaxed);
  g_funnel_audio_started.store(false, std::memory_order_relaxed);
  g_funnel_real_presents.store(0, std::memory_order_relaxed);
  g_funnel_first_present_ms.store(-1, std::memory_order_relaxed);
  heartbeat_reset();
  g_funnel_active.store(true, std::memory_order_relaxed);
}

const char* funnel_stage_name(int stage) {
  static const char* const k_names[9] = {
      "process_start", "loader_done", "window",   "first_present",
      "sustained",     "input",       "audio",    "save",
      "clean_exit"};
  return (stage >= 0 && stage < 9) ? k_names[stage] : "process_start";
}

// Progress milestone corroborating a stage, or nullptr when the stage
// rides another line (loader/first-present timing: perf:ph).
const char* funnel_milestone(int stage) {
  switch (stage) {
    case 2: return "window";
    case 4: return "sustained";
    case 5: return "input";
    case 6: return "audio";
    case 7: return "save";
    case 8: return "clean_exit";
    default: return nullptr;
  }
}

void perf_atomic_max(std::atomic<uint64_t>& slot, uint64_t value) {
  uint64_t cur = slot.load(std::memory_order_relaxed);
  while (value > cur &&
         !slot.compare_exchange_weak(cur, value, std::memory_order_relaxed)) {
  }
}

void perf_reset() {
  g_perf_start = std::chrono::steady_clock::now();
  for (auto& p : g_perf_phase_ms) p.store(-1, std::memory_order_relaxed);
  g_perf_last_present_us.store(0, std::memory_order_relaxed);
  for (auto& b : g_perf_frame_buckets) b.store(0, std::memory_order_relaxed);
  g_perf_frame_count.store(0, std::memory_order_relaxed);
  g_perf_frame_sum_us.store(0, std::memory_order_relaxed);
  g_perf_frame_max_us.store(0, std::memory_order_relaxed);
  g_perf_shader_compiles.store(0, std::memory_order_relaxed);
  g_perf_shader_fails.store(0, std::memory_order_relaxed);
  g_perf_shader_us.store(0, std::memory_order_relaxed);
  g_perf_shader_max_us.store(0, std::memory_order_relaxed);
  g_perf_cache_hits.store(0, std::memory_order_relaxed);
  g_perf_cache_misses.store(0, std::memory_order_relaxed);
  g_perf_io_reads.store(0, std::memory_order_relaxed);
  g_perf_io_read_bytes.store(0, std::memory_order_relaxed);
  g_perf_io_writes.store(0, std::memory_order_relaxed);
  g_perf_io_write_bytes.store(0, std::memory_order_relaxed);
  g_perf_io_us.store(0, std::memory_order_relaxed);
  g_perf_io_max_us.store(0, std::memory_order_relaxed);
  g_perf_active.store(true, std::memory_order_relaxed);
}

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
  if (e.rfind("msgbox:", 0) == 0) return 8;
  if (e.rfind("exit:frame", 0) == 0) return 64;
  if (e.rfind("exit:err=", 0) == 0) return 128;
  if (e.rfind("exit:", 0) == 0) return 16;
  if (e.rfind("dbg:", 0) == 0) return 32;
  if (e.rfind("perf:", 0) == 0) return 256;
  return 0;
}
bool is_priority_event(const std::string& e) { return diagnostic_kind(e) != 0; }
std::vector<std::string> g_session_last_dbg;

// Strip drive/directory paths from free-form guest messages (MessageBox /
// OutputDebugString) before they enter anonymous telemetry.
std::string sanitize_guest_diag_text(std::string_view raw, size_t max_len) {
  std::string out;
  out.reserve(std::min(raw.size(), max_len));
  size_t i = 0;
  while (i < raw.size() && out.size() < max_len) {
    if (i + 2 < raw.size() && ((raw[i] >= 'A' && raw[i] <= 'Z') || (raw[i] >= 'a' && raw[i] <= 'z')) &&
        raw[i + 1] == ':' && (raw[i + 2] == '\\' || raw[i + 2] == '/')) {
      size_t j = i + 3;
      while (j < raw.size() && raw[j] != ' ' && raw[j] != '"' && raw[j] != '\'' &&
             raw[j] != '\r' && raw[j] != '\n' && raw[j] != ')' && raw[j] != ']') {
        ++j;
      }
      const std::string leaf = telemetry_leaf_name(std::string(raw.substr(i, j - i)));
      for (char ch : leaf) {
        if (out.size() >= max_len) break;
        if (static_cast<unsigned char>(ch) >= 0x20 && static_cast<unsigned char>(ch) < 0x7F)
          out.push_back(ch);
      }
      i = j;
      continue;
    }
    const unsigned char c = static_cast<unsigned char>(raw[i++]);
    if (c == '\r' || c == '\n' || c == '\t') {
      if (!out.empty() && out.back() != ' ') out.push_back(' ');
    } else if (c >= 0x20 && c < 0x7F) {
      out.push_back(static_cast<char>(c));
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}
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
  std::vector<std::string> exit_gpa;  // e127log: failed GPA/load/delay tail at exit
  std::string fault_addr;
  std::string fault_access;
  std::string fault_regs;
  std::string fault_thread;
  uint32_t thread_id = 0;
  std::vector<std::string> loaded_modules;
  bool include_backtrace = false;
  std::vector<std::string> backtrace;
  uint32_t session_launches = 0;
  int64_t ts = 0;
  // Guest funnel (Slice 3). funnel_present=false (no session begun)
  // serializes NO funnel keys: old schema, not measured.
  bool funnel_present = false;
  std::string funnel_stage;
  int64_t stage_window_ms = -1;
  int64_t stage_sustained_ms = -1;
  int64_t stage_input_ms = -1;
  int64_t stage_audio_ms = -1;
  int64_t stage_save_ms = -1;
  uint32_t input_count = 0;
  int audio_started = 0;
  uint32_t save_count = 0;
  // Hang heartbeat (Slice 5). Serialized only with the funnel schema
  // (session begun): always emitted then, caps per telemetry.h.
  int hung = 0;
  int64_t no_progress_secs = 0;
  int64_t heartbeat_stale_secs = 0;
  // Render completeness (Slice 4). Serialized only with the funnel
  // schema (session begun): counters always emitted then (0 = measured,
  // none), res only when a present reported a size. presents (above)
  // is the REAL total across backends and equals the sum of the
  // per-backend counters; presents_generated is apart. presents_gdi is
  // deliberately absent: GDI window-DC pixels never reach the screen
  // (no compositor), so it is not measured, not zero.
  uint64_t presents_d3d11 = 0;
  uint64_t presents_d3d12 = 0;
  uint64_t presents_d3d9 = 0;
  uint64_t presents_d3d8 = 0;
  uint64_t presents_ddraw = 0;
  uint64_t presents_vk = 0;
  uint64_t presents_gl = 0;
  uint64_t presents_generated = 0;
  uint32_t res_w = 0;
  uint32_t res_h = 0;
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
// The ingest server is versioned at tools/telemetry-server/telemetry.mjs
// (cleanRecord is the allowlist; telemetry.test.mjs is the contract test).
// It accepts exit_gpa (32 entries), launch_id, fault_access and fault_regs
// (2026-12-22 instrumentation) once that file is deployed to the server;
// until deploy, the access address also rides the allowlisted last_events
// as a priority "fault:acc=" event (main.cpp). Older reports can lack
// newer fields. Coordinate future key changes with the ingest allowlist
// in the same change; reserved funnel/render keys are listed server-side.
// Guest funnel (2026-12-22, Slice 3) emits the reserved funnel keys
// (funnel_stage, stage_window/sustained/input/audio/save_ms, input_count,
// audio_started, save_count) -- all in the Slice 1 ingest allowlist.
// `label` stays reserved and is NOT emitted. No stage_loader_ms /
// stage_first_present_ms / stage_clean_exit_ms keys exist; that timing
// rides perf:ph load=/fp= and session_secs.
// Render completeness (2026-12-22, Slice 4) emits presents_d3d11/
// d3d12/d3d9/d3d8/ddraw/vk/gl + presents_generated + res_w/res_h with
// the funnel schema. presents_d3d9/vk/d3d12/generated/res were reserved
// in Slice 1; presents_d3d11/d3d8/ddraw/gl are added to the ingest
// allowlist in the same change. `presents` is now the REAL total across
// all backends (generated excluded, sum of the breakdown) -- presence
// of presents_d3d11 marks this schema; older records' presents is
// D3D11/FNA-only including generated. presents_gdi stays reserved and
// unemitted (GDI has no path to screen; absent = not measured).
// Hang heartbeat (2026-12-22, Slice 5) emits hung / no_progress_secs /
// heartbeat_stale_secs with the funnel schema -- reserved in the ingest
// allowlist before the guest emitted them (hung 0/1, secs 0..86400).
// Perf instrumentation (2026-12-22) adds NO new top-level keys: its
// "perf:..." summary lines ride the allowlisted progress/last_events
// arrays (append_perf_summary), so no allowlist change is needed for it.
// Promoting perf to top-level keys would need the allowlist updated first.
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
  if (r.funnel_present) {
    json += ",\"funnel_stage\":\""; json += json_escape(r.funnel_stage); json += '"';
    auto stage_ms = [&json](const char* key, int64_t v) {
      if (v < 0) return;  // absent = measured, not reached
      if (v > 86400000) v = 86400000;  // 24 h cap, matches ingest
      json += ",\""; json += key; json += "\":"; json += std::to_string(v);
    };
    stage_ms("stage_window_ms", r.stage_window_ms);
    stage_ms("stage_sustained_ms", r.stage_sustained_ms);
    stage_ms("stage_input_ms", r.stage_input_ms);
    stage_ms("stage_audio_ms", r.stage_audio_ms);
    stage_ms("stage_save_ms", r.stage_save_ms);
    // Counters always emitted once a session began (0 = measured, none).
    json += ",\"input_count\":";   json += std::to_string(r.input_count);
    json += ",\"audio_started\":"; json += std::to_string(r.audio_started ? 1 : 0);
    json += ",\"save_count\":";    json += std::to_string(r.save_count);
    // Heartbeat always emitted once a session began (0 = measured).
    json += ",\"hung\":";          json += std::to_string(r.hung ? 1 : 0);
    json += ",\"no_progress_secs\":";
    json += std::to_string(std::min<int64_t>(
        std::max<int64_t>(r.no_progress_secs, 0),
        k_telemetry_heartbeat_cap_secs));
    json += ",\"heartbeat_stale_secs\":";
    json += std::to_string(std::min<int64_t>(
        std::max<int64_t>(r.heartbeat_stale_secs, 0),
        k_telemetry_heartbeat_cap_secs));
    json += ",\"presents_d3d11\":"; json += std::to_string(r.presents_d3d11);
    json += ",\"presents_d3d12\":"; json += std::to_string(r.presents_d3d12);
    json += ",\"presents_d3d9\":";  json += std::to_string(r.presents_d3d9);
    json += ",\"presents_d3d8\":";  json += std::to_string(r.presents_d3d8);
    json += ",\"presents_ddraw\":"; json += std::to_string(r.presents_ddraw);
    json += ",\"presents_vk\":";    json += std::to_string(r.presents_vk);
    json += ",\"presents_gl\":";    json += std::to_string(r.presents_gl);
    json += ",\"presents_generated\":";
    json += std::to_string(r.presents_generated);
    if (r.res_w && r.res_h) {
      json += ",\"res_w\":"; json += std::to_string(r.res_w);
      json += ",\"res_h\":"; json += std::to_string(r.res_h);
    }
  }
  json += ",\"settings\":\"";     json += json_escape(r.settings);     json += '"';
  json += ",\"fault_code\":\"";   json += json_escape(r.fault_code);   json += '"';
  json += ",\"fault_module\":\""; json += json_escape(r.fault_module); json += '"';
  json += ",\"fault_offset\":\""; json += json_escape(r.fault_offset); json += '"';
  json += ",\"fault_addr\":\"";   json += json_escape(r.fault_addr);   json += '"';
  if (!r.fault_access.empty()) {
    json += ",\"fault_access\":\""; json += json_escape(r.fault_access); json += '"';
  }
  if (!r.fault_regs.empty()) {
    json += ",\"fault_regs\":\""; json += json_escape(r.fault_regs); json += '"';
  }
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
  perf_reset();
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
  funnel_reset();
  // Hang watchdog: opt-in only. Detached; exits on conclusion, a new
  // session, or opt-in revoked (see heartbeat_watchdog).
  if (trt_settings_crash_report()) {
    const uint64_t generation =
        g_hb_generation.load(std::memory_order_relaxed);
    // Announce synchronously so watchdog_running is true as soon as
    // begin_session returns (the thread re-announces with max-only).
    g_hb_watchdog_generation.store(generation, std::memory_order_relaxed);
    try {
      std::thread(heartbeat_watchdog, generation).detach();
    } catch (...) {
      uint64_t expected = generation;
      g_hb_watchdog_generation.compare_exchange_strong(
          expected, 0, std::memory_order_relaxed);
    }
  }
  g_session_events.clear();
  g_session_last_dbg.clear();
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

namespace {
// ms since begin_session on the perf clock (same t0: perf_reset runs in
// telemetry_begin_session before funnel_reset).
int64_t funnel_now_ms() {
  const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - g_perf_start)
                         .count();
  return ms > 0 ? ms : 0;
}
void funnel_saturating_inc(std::atomic<uint32_t>& counter, uint32_t cap) {
  uint32_t cur = counter.load(std::memory_order_relaxed);
  while (cur < cap &&
         !counter.compare_exchange_weak(cur, cur + 1,
                                        std::memory_order_relaxed)) {
  }
}
}  // namespace

void telemetry_funnel_mark_ms(funnel_stage stage, int64_t ms) {
  if (!g_funnel_active.load(std::memory_order_relaxed) || ms < 0) return;
  // Stage reach is guest progress; clean_exit is the conclusion, not
  // progress (it must not close/reset the final stretch as activity).
  if (stage != funnel_stage::clean_exit) heartbeat_progress_ms(ms);
  const int idx = static_cast<int>(stage);
  if (idx < 0 || idx >= 9) return;
  if (stage == funnel_stage::audio)
    g_funnel_audio_started.store(true, std::memory_order_relaxed);
  int64_t expected = -1;
  const bool first = g_funnel_stage_ms[idx].compare_exchange_strong(
      expected, ms, std::memory_order_relaxed);
  int cur = g_funnel_furthest.load(std::memory_order_relaxed);
  while (idx > cur && !g_funnel_furthest.compare_exchange_weak(
                           cur, idx, std::memory_order_relaxed)) {
  }
  if (first) {
    if (const char* milestone = funnel_milestone(idx))
      telemetry_mark_progress(milestone);
  }
}

void telemetry_funnel_mark(funnel_stage stage) {
  telemetry_funnel_mark_ms(stage, funnel_now_ms());
}

void telemetry_funnel_present_ms(bool generated, int64_t ms) {
  if (!g_funnel_active.load(std::memory_order_relaxed) || ms < 0) return;
  // Frame-gen generated presents are not guest rendering progress: they
  // never set first_present and never count toward sustained. The bridge
  // tags the generated present call site (bridge_d3d.cpp record_present).
  if (generated) return;
  heartbeat_progress_ms(ms);
  int64_t expected = -1;
  if (g_funnel_first_present_ms.compare_exchange_strong(
          expected, ms, std::memory_order_relaxed)) {
    telemetry_funnel_mark_ms(funnel_stage::first_present, ms);
  }
  const uint64_t count =
      g_funnel_real_presents.fetch_add(1, std::memory_order_relaxed) + 1;
  const int64_t first = g_funnel_first_present_ms.load(std::memory_order_relaxed);
  if (count >= k_telemetry_funnel_sustained_presents && first >= 0 &&
      ms - first >= k_telemetry_funnel_sustained_span_ms) {
    telemetry_funnel_mark_ms(funnel_stage::sustained, ms);
  }
}

void telemetry_funnel_present(bool generated) {
  telemetry_funnel_present_ms(generated, funnel_now_ms());
}

void telemetry_funnel_input_ms(int64_t ms) {
  if (!g_funnel_active.load(std::memory_order_relaxed)) return;
  funnel_saturating_inc(g_funnel_input_count, k_telemetry_funnel_input_cap);
  telemetry_funnel_mark_ms(funnel_stage::input, ms);
}

void telemetry_funnel_input() { telemetry_funnel_input_ms(funnel_now_ms()); }

void telemetry_funnel_audio() { telemetry_funnel_mark(funnel_stage::audio); }

bool telemetry_funnel_audio_started() {
  return g_funnel_audio_started.load(std::memory_order_relaxed);
}

void telemetry_funnel_save_ms(int64_t ms) {
  if (!g_funnel_active.load(std::memory_order_relaxed)) return;
  funnel_saturating_inc(g_funnel_save_count, k_telemetry_funnel_save_cap);
  telemetry_funnel_mark_ms(funnel_stage::save, ms);
}

void telemetry_funnel_save() { telemetry_funnel_save_ms(funnel_now_ms()); }

void telemetry_heartbeat_tick_ms(int64_t ms) {
  if (!g_hb_active.load(std::memory_order_relaxed) || ms < 0) return;
  const int64_t last = g_hb_last_progress_ms.load(std::memory_order_relaxed);
  if (ms > last) heartbeat_observe_stretch_ms(ms - last);
}

bool telemetry_heartbeat_watchdog_running() {
  const uint64_t generation =
      g_hb_generation.load(std::memory_order_relaxed);
  return generation != 0 &&
         g_hb_watchdog_generation.load(std::memory_order_relaxed) ==
             generation &&
         !g_hb_concluded.load(std::memory_order_relaxed);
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

void telemetry_perf_mark_phase_ms(perf_phase phase, int64_t ms) {
  if (!g_perf_active.load(std::memory_order_relaxed) || ms < 0) return;
  if (phase == perf_phase::load)
    telemetry_funnel_mark_ms(funnel_stage::loader_done, ms);
  auto& slot = g_perf_phase_ms[static_cast<size_t>(phase)];
  int64_t expected = -1;
  slot.compare_exchange_strong(expected, ms, std::memory_order_relaxed);
}

void telemetry_perf_mark_phase(perf_phase phase) {
  if (!g_perf_active.load(std::memory_order_relaxed)) return;
  const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - g_perf_start)
                         .count();
  telemetry_perf_mark_phase_ms(phase, ms > 0 ? ms : 0);
}

void telemetry_perf_frame_us(uint64_t frame_us) {
  if (!g_perf_active.load(std::memory_order_relaxed)) return;
  // >10s between presents is a suspend/dashboard pause, not a frame.
  if (frame_us > 10000000ull) return;
  size_t bucket = 6;
  for (size_t i = 0; i < 6; ++i) {
    if (frame_us < k_perf_frame_bucket_us[i]) { bucket = i; break; }
  }
  g_perf_frame_buckets[bucket].fetch_add(1, std::memory_order_relaxed);
  g_perf_frame_count.fetch_add(1, std::memory_order_relaxed);
  g_perf_frame_sum_us.fetch_add(frame_us, std::memory_order_relaxed);
  perf_atomic_max(g_perf_frame_max_us, frame_us);
}

void telemetry_perf_present() {
  if (!g_perf_active.load(std::memory_order_relaxed)) return;
  const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - g_perf_start)
                             .count();
  telemetry_perf_mark_phase_ms(perf_phase::first_present, now_us / 1000);
  const int64_t last =
      g_perf_last_present_us.exchange(now_us, std::memory_order_relaxed);
  if (last > 0 && now_us > last)
    telemetry_perf_frame_us(static_cast<uint64_t>(now_us - last));
}

void telemetry_perf_shader_compile(uint64_t duration_us, bool ok) {
  if (!g_perf_active.load(std::memory_order_relaxed)) return;
  g_perf_shader_compiles.fetch_add(1, std::memory_order_relaxed);
  if (!ok) g_perf_shader_fails.fetch_add(1, std::memory_order_relaxed);
  g_perf_shader_us.fetch_add(duration_us, std::memory_order_relaxed);
  perf_atomic_max(g_perf_shader_max_us, duration_us);
}

void telemetry_perf_shader_cache(bool hit) {
  if (!g_perf_active.load(std::memory_order_relaxed)) return;
  (hit ? g_perf_cache_hits : g_perf_cache_misses)
      .fetch_add(1, std::memory_order_relaxed);
}

void telemetry_perf_io(bool write, uint64_t bytes, uint64_t duration_us) {
  if (!g_perf_active.load(std::memory_order_relaxed)) return;
  if (write) {
    g_perf_io_writes.fetch_add(1, std::memory_order_relaxed);
    g_perf_io_write_bytes.fetch_add(bytes, std::memory_order_relaxed);
  } else {
    g_perf_io_reads.fetch_add(1, std::memory_order_relaxed);
    g_perf_io_read_bytes.fetch_add(bytes, std::memory_order_relaxed);
  }
  g_perf_io_us.fetch_add(duration_us, std::memory_order_relaxed);
  perf_atomic_max(g_perf_io_max_us, duration_us);
}

// Line formats (positional, ms unless noted; "-" = phase not reached):
//   perf:ph=load:<ms>,synth:<ms>,fp:<ms>
//   perf:ft=n=<samples>,avg10=<avg ms x10>,p95=<bucket-ceiling ms>,mx=<ms>
//   perf:fh=<b0>,<b1>,<b2>,<b3>,<b4>,<b5>,<b6>  (buckets above)
//   perf:sh=c=<compiles>,ms=<total>,mx=<ms>,hit=<n>,miss=<n>,fail=<n>
//   perf:io=r=<n>,rbk=<read KiB>,w=<n>,wbk=<write KiB>,ms=<total>,mx=<ms>
// Shader cache hit/miss mixes the HLSL bytecode cache and the SPIR-V
// translation cache (both are "served without compiling" vs not).
std::vector<std::string> telemetry_perf_summary() {
  std::vector<std::string> out;
  if (!g_perf_active.load(std::memory_order_relaxed)) return out;
  char buf[96];
  const int64_t load = g_perf_phase_ms[0].load(std::memory_order_relaxed);
  const int64_t synth = g_perf_phase_ms[1].load(std::memory_order_relaxed);
  const int64_t fp = g_perf_phase_ms[2].load(std::memory_order_relaxed);
  if (load >= 0 || synth >= 0 || fp >= 0) {
    auto ph = [](char* dst, size_t cap, int64_t v) {
      if (v < 0) snprintf(dst, cap, "-");
      else snprintf(dst, cap, "%lld", static_cast<long long>(v));
    };
    char a[24], b[24], c[24];
    ph(a, sizeof(a), load); ph(b, sizeof(b), synth); ph(c, sizeof(c), fp);
    snprintf(buf, sizeof(buf), "perf:ph=load:%s,synth:%s,fp:%s", a, b, c);
    out.emplace_back(buf);
  }
  const uint64_t frames = g_perf_frame_count.load(std::memory_order_relaxed);
  if (frames > 0) {
    const uint64_t sum = g_perf_frame_sum_us.load(std::memory_order_relaxed);
    const uint64_t mx = g_perf_frame_max_us.load(std::memory_order_relaxed);
    // p95 = ceiling of the bucket where the cumulative count reaches 95%
    // (exact max when that is the open-ended top bucket).
    static constexpr uint64_t k_ceiling_ms[6] = {8, 17, 25, 34, 50, 100};
    const uint64_t need = (frames * 95 + 99) / 100;
    uint64_t seen = 0, p95 = mx / 1000;
    for (size_t i = 0; i < 7; ++i) {
      seen += g_perf_frame_buckets[i].load(std::memory_order_relaxed);
      if (seen >= need) { if (i < 6) p95 = k_ceiling_ms[i]; break; }
    }
    snprintf(buf, sizeof(buf), "perf:ft=n=%llu,avg10=%llu,p95=%llu,mx=%llu",
             static_cast<unsigned long long>(frames),
             static_cast<unsigned long long>(sum / frames / 100),
             static_cast<unsigned long long>(p95),
             static_cast<unsigned long long>(mx / 1000));
    out.emplace_back(buf);
    snprintf(buf, sizeof(buf), "perf:fh=%llu,%llu,%llu,%llu,%llu,%llu,%llu",
             static_cast<unsigned long long>(g_perf_frame_buckets[0].load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_perf_frame_buckets[1].load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_perf_frame_buckets[2].load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_perf_frame_buckets[3].load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_perf_frame_buckets[4].load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_perf_frame_buckets[5].load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_perf_frame_buckets[6].load(std::memory_order_relaxed)));
    out.emplace_back(buf);
  }
  const uint64_t compiles = g_perf_shader_compiles.load(std::memory_order_relaxed);
  const uint64_t hits = g_perf_cache_hits.load(std::memory_order_relaxed);
  const uint64_t misses = g_perf_cache_misses.load(std::memory_order_relaxed);
  if (compiles > 0 || hits > 0 || misses > 0) {
    snprintf(buf, sizeof(buf),
             "perf:sh=c=%llu,ms=%llu,mx=%llu,hit=%llu,miss=%llu,fail=%llu",
             static_cast<unsigned long long>(compiles),
             static_cast<unsigned long long>(
                 g_perf_shader_us.load(std::memory_order_relaxed) / 1000),
             static_cast<unsigned long long>(
                 g_perf_shader_max_us.load(std::memory_order_relaxed) / 1000),
             static_cast<unsigned long long>(hits),
             static_cast<unsigned long long>(misses),
             static_cast<unsigned long long>(
                 g_perf_shader_fails.load(std::memory_order_relaxed)));
    out.emplace_back(buf);
  }
  const uint64_t reads = g_perf_io_reads.load(std::memory_order_relaxed);
  const uint64_t writes = g_perf_io_writes.load(std::memory_order_relaxed);
  if (reads > 0 || writes > 0) {
    snprintf(buf, sizeof(buf),
             "perf:io=r=%llu,rbk=%llu,w=%llu,wbk=%llu,ms=%llu,mx=%llu",
             static_cast<unsigned long long>(reads),
             static_cast<unsigned long long>(
                 g_perf_io_read_bytes.load(std::memory_order_relaxed) / 1024),
             static_cast<unsigned long long>(writes),
             static_cast<unsigned long long>(
                 g_perf_io_write_bytes.load(std::memory_order_relaxed) / 1024),
             static_cast<unsigned long long>(
                 g_perf_io_us.load(std::memory_order_relaxed) / 1000),
             static_cast<unsigned long long>(
                 g_perf_io_max_us.load(std::memory_order_relaxed) / 1000));
    out.emplace_back(buf);
  }
  for (auto& line : out) {
    if (line.size() > 72) line.resize(72);  // server per-event cap
  }
  return out;
}

namespace {
// Snapshot funnel state into a record. No session begun => funnel_present
// stays false and no funnel keys serialize (old schema). Crash and launch
// records for one launch read the same atomics, so twin records carry
// identical funnel fields as far as they were reached.
void fill_funnel(telemetry_record_fields& r, bool clean_exit) {
  if (!g_funnel_active.load(std::memory_order_relaxed)) return;
  // Heartbeat snapshot: latch the open stretch up to record time
  // (the guest was alive until this conclusion), then report it.
  // Clean exit is never hung; no_progress_secs stays truthful.
  // heartbeat_stale_secs is 0 on a concluded record (reconstruction
  // of an unconcluded session is not implemented; see telemetry.h).
  telemetry_heartbeat_tick_ms(funnel_now_ms());
  r.hung = (!clean_exit &&
            g_hb_hung_latched.load(std::memory_order_relaxed))
               ? 1
               : 0;
  r.no_progress_secs = std::min<int64_t>(
      g_hb_longest_ms.load(std::memory_order_relaxed) / 1000,
      k_telemetry_heartbeat_cap_secs);
  r.heartbeat_stale_secs = 0;
  r.funnel_present = true;
  r.funnel_stage =
      funnel_stage_name(g_funnel_furthest.load(std::memory_order_relaxed));
  r.stage_window_ms = g_funnel_stage_ms[2].load(std::memory_order_relaxed);
  r.stage_sustained_ms = g_funnel_stage_ms[4].load(std::memory_order_relaxed);
  r.stage_input_ms = g_funnel_stage_ms[5].load(std::memory_order_relaxed);
  r.stage_audio_ms = g_funnel_stage_ms[6].load(std::memory_order_relaxed);
  r.stage_save_ms = g_funnel_stage_ms[7].load(std::memory_order_relaxed);
  r.input_count = g_funnel_input_count.load(std::memory_order_relaxed);
  r.audio_started = g_funnel_audio_started.load(std::memory_order_relaxed) ? 1 : 0;
  r.save_count = g_funnel_save_count.load(std::memory_order_relaxed);
  uint64_t by_backend[7] = {};
  trt_telemetry_present_breakdown(by_backend, &r.presents_generated,
                                  &r.res_w, &r.res_h);
  r.presents_d3d11 = by_backend[0];
  r.presents_d3d12 = by_backend[1];
  r.presents_d3d9 = by_backend[2];
  r.presents_d3d8 = by_backend[3];
  r.presents_ddraw = by_backend[4];
  r.presents_vk = by_backend[5];
  r.presents_gl = by_backend[6];
}

// Merge the perf summary into a record's progress/last_events within their
// caps. Progress keeps its earliest milestones; last_events sheds ordinary
// events first and then trailing perf lines -- priority diagnostics that
// name why a launch died are never evicted for perf data.
void append_perf_summary(std::vector<std::string>& progress,
                         std::vector<std::string>& last_events) {
  const std::vector<std::string> perf = telemetry_perf_summary();
  if (perf.empty()) return;
  while (progress.size() + perf.size() > k_telemetry_max_progress &&
         !progress.empty())
    progress.pop_back();
  progress.insert(progress.end(), perf.begin(), perf.end());
  std::vector<std::string> perf_events = perf;
  while (last_events.size() + perf_events.size() >
         k_telemetry_max_last_events) {
    auto it = last_events.begin();
    while (it != last_events.end() && is_priority_event(*it)) ++it;
    if (it != last_events.end()) {
      last_events.erase(it);
    } else if (!perf_events.empty()) {
      perf_events.pop_back();
    } else {
      break;
    }
  }
  last_events.insert(last_events.end(), perf_events.begin(), perf_events.end());
}
}  // namespace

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
  if (name && *name) return sanitize_api_name(name);
  char x86_buf[112] = {};
  x86_copy_last_import_global(x86_buf, sizeof(x86_buf));
  return x86_buf[0] ? sanitize_api_name(x86_buf) : std::string();
}

// e127log: the bridge's failed-GetProcAddress ring at record time. The
// record is written inside the exit trap, while bridge state is alive.
std::vector<std::string> telemetry_session_exit_gpa() {
  char buf[32 * 128];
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
  if (sv.starts_with("mono: unhandled dbg: ")) {
    std::string ev = "monodbg:";
    const std::string_view rest = sv.substr(21);
    ev += rest.substr(0, std::min<size_t>(rest.size(), 64));  // 72-char cap
    telemetry_note_event(ev);
    return;
  }
  if (sv.starts_with("exit-diag: ") &&
      sv.find("code=0 ") == std::string_view::npos) {
    std::string ev = "exit:";
    const std::string_view rest = sv.substr(11);
    ev += rest.substr(0, std::min<size_t>(rest.size(), 67));  // 72-char cap
    telemetry_note_event(ev);
    return;
  }

  // ---- D2. Guest error dialogs & debug output -> last_events ----
  // UnityPlayer and other engines display fatal startup errors via
  // MessageBoxW/A or FatalAppExitA/W right before exit(127).
  if (sv.starts_with("user32: MessageBoxW [") || sv.starts_with("user32: MessageBoxA [") ||
      sv.starts_with("user32: MessageBoxIndirectW [") || sv.starts_with("user32: MessageBoxIndirectA [")) {
    const size_t body_start = sv.find('[');
    size_t body_end = sv.find(" (style=0x");
    if (body_end == std::string_view::npos) body_end = sv.find(" -> ID_OK");
    if (body_end == std::string_view::npos) body_end = sv.size();
    if (body_start != std::string_view::npos && body_end > body_start) {
      const std::string clean = sanitize_guest_diag_text(
          sv.substr(body_start, body_end - body_start), 65);
      if (!clean.empty()) telemetry_note_event("msgbox:" + clean);
    }
    return;
  }
  if (sv.starts_with("kernel32: FatalAppExitA: ") || sv.starts_with("kernel32: FatalAppExitW: ")) {
    const std::string clean = sanitize_guest_diag_text(sv.substr(25), 59);
    if (!clean.empty()) telemetry_note_event("msgbox:fatal:" + clean);
    return;
  }
  if (sv.starts_with("guest-dbg: ")) {
    const std::string clean = sanitize_guest_diag_text(sv.substr(11), 68);
    if (!clean.empty()) {
      std::lock_guard<std::mutex> lk(g_session_mu);
      if (g_session_last_dbg.empty() || g_session_last_dbg.back() != clean) {
        g_session_last_dbg.push_back(clean);
        if (g_session_last_dbg.size() > 2) g_session_last_dbg.erase(g_session_last_dbg.begin());
      }
    }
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

  // 4a) "trt: [HONEST-FAIL] unresolved import mod!sym -> honest-fail
  //     thunk (ret=0x...)[ NOT SUPPORTED (anti-cheat/DRM module)]"
  //     R1: the unresolved import is bound to a thunk that fails
  //     honestly at call time. Census it in missing_imports (which also
  //     notes imp:mod!sym in last_events) plus an honestfail: event so
  //     the queue/verdict can tell bound-honest-fail from load failure.
  if (sv.starts_with("trt: [HONEST-FAIL] unresolved import ")) {
    const std::string_view rest = sv.substr(37);
    const size_t end = rest.find(" -> honest-fail thunk");
    if (end != std::string_view::npos && end > 0) {
      const std::string_view imp = rest.substr(0, end);
      if (imp.find('!') != std::string_view::npos) {
        telemetry_record_missing_import(std::string(imp));
        telemetry_note_event(
            "honestfail:" +
            std::string(imp.substr(0, std::min<size_t>(imp.size(), 60))));
        if (sv.find("NOT SUPPORTED (anti-cheat/DRM module)") !=
            std::string_view::npos) {
          const std::string_view mod = imp.substr(0, imp.find('!'));
          telemetry_note_event(
              "notsupported:anticheat-drm:" +
              std::string(mod.substr(0, std::min<size_t>(mod.size(), 40))));
        }
      }
    }
    return;
  }

  // 4b) "x86_bridge: [HONEST-FAIL] unresolved mod!sym -> honest-fail
  //     return 0x..." (PE32 trap path, same census).
  if (sv.starts_with("x86_bridge: [HONEST-FAIL] unresolved ")) {
    const std::string_view rest = sv.substr(37);
    const size_t end = rest.find(" -> honest-fail return");
    if (end != std::string_view::npos && end > 0) {
      const std::string_view imp = rest.substr(0, end);
      if (imp.find('!') != std::string_view::npos) {
        telemetry_record_missing_import(std::string(imp));
        telemetry_note_event(
            "honestfail:" +
            std::string(imp.substr(0, std::min<size_t>(imp.size(), 60))));
      }
    }
    return;
  }

  // 4) Legacy: "trt: [AUTONOMOUS SYNTHESIS] synthesized dynamic API mod!sym (inferred ret=...)"
  //    Kept so logs from pre-R1 builds still census correctly.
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
    r.fault_access = sanitize_short_field(in.fault_access, 160);
    r.fault_regs = sanitize_short_field(in.fault_regs, 512);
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
    append_perf_summary(r.progress, r.last_events);
    r.exc_seen = telemetry_session_exc_seen();
    r.peak_mem_mb = telemetry_session_peak_mem_mb();
    if (r.peak_mem_mb < r.app_mem_mb) r.peak_mem_mb = r.app_mem_mb;
    r.presents = trt_telemetry_presents();
    r.last_api = telemetry_session_last_api();
    r.guard_hit = telemetry_session_guard_hit();
    r.loaded_modules = telemetry_session_loaded_modules();
    fill_funnel(r, false);  // crash: hung latch carries into the record
    g_hb_concluded.store(true, std::memory_order_relaxed);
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
    const bool has_fault_code =
        !in.fault_module.empty() ||
        ((in.outcome == launch_outcome::guest_fault ||
          in.outcome == launch_outcome::host_fault ||
          in.outcome == launch_outcome::guest_exit) &&
         in.code != 0);
    if (has_fault_code) {
      char fcode[16];
      snprintf(fcode, sizeof(fcode), "0x%08x", static_cast<unsigned>(in.code));
      r.fault_code = fcode;
    }
    if (!in.fault_module.empty()) {
      r.fault_module = telemetry_leaf_name(in.fault_module);
      r.fault_offset = sanitize_api_name(in.fault_offset);
    }
    r.fault_addr = sanitize_api_name(in.fault_addr);
    r.fault_access = sanitize_short_field(in.fault_access, 160);
    r.fault_regs = sanitize_short_field(in.fault_regs, 512);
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
    if (in.outcome == launch_outcome::guest_exit && in.code != 0) {
      std::vector<std::string> dbg_tail;
      {
        std::lock_guard<std::mutex> lk(g_session_mu);
        dbg_tail = g_session_last_dbg;
      }
      for (const auto& d : dbg_tail) {
        telemetry_note_event("dbg:" + d);
      }
      const uint32_t exit_err = trt_telemetry_exit_last_error();
      if (exit_err != 0) {
        telemetry_note_event("exit:err=" + std::to_string(exit_err));
      }
      // 72-char priority-event cap minus strlen("exit:apis:") == 62 chars (+ NUL).
      char api_buf[63] = {};
      if (trt_telemetry_api_tail(api_buf, static_cast<int>(sizeof(api_buf))) > 0 && api_buf[0]) {
        std::string ev = "exit:apis:";
        ev += api_buf;
        telemetry_note_event(ev);
      }
    }
    const bool clean_exit =
        (in.outcome == launch_outcome::returned ||
         in.outcome == launch_outcome::guest_exit) &&
        in.code == 0;
    if (clean_exit) {
      telemetry_funnel_mark(funnel_stage::clean_exit);
    }
    r.progress = telemetry_session_progress();
    r.last_events = telemetry_session_last_events();
    append_perf_summary(r.progress, r.last_events);
    r.exc_seen = telemetry_session_exc_seen();
    r.peak_mem_mb = telemetry_session_peak_mem_mb();
    if (r.peak_mem_mb < r.app_mem_mb) r.peak_mem_mb = r.app_mem_mb;
    r.presents = trt_telemetry_presents();
    r.last_api = telemetry_session_last_api();
    r.exit_gpa = telemetry_session_exit_gpa();
    fill_funnel(r, clean_exit);
    g_hb_concluded.store(true, std::memory_order_relaxed);
    r.guard_hit = telemetry_session_guard_hit();
    r.loaded_modules = telemetry_session_loaded_modules();
    if (!in.backtrace.empty()) {
      r.include_backtrace = true;
      r.backtrace.reserve(std::min(in.backtrace.size(), k_telemetry_max_backtrace));
      for (const auto& raw_frame : in.backtrace) {
        if (r.backtrace.size() >= k_telemetry_max_backtrace) break;
        const std::string clean = sanitize_api_name(telemetry_leaf_name(raw_frame));
        if (!clean.empty()) r.backtrace.push_back(clean);
      }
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

void trt_telemetry_perf_present(void) { longan::telemetry_perf_present(); }

void trt_telemetry_funnel_window(void) {
  longan::telemetry_funnel_mark(longan::funnel_stage::window);
}

void trt_telemetry_funnel_present(int generated) {
  longan::telemetry_funnel_present(generated != 0);
}

void trt_telemetry_funnel_input(void) { longan::telemetry_funnel_input(); }

void trt_telemetry_funnel_audio(void) { longan::telemetry_funnel_audio(); }

int trt_telemetry_funnel_audio_started(void) {
  return longan::telemetry_funnel_audio_started() ? 1 : 0;
}

void trt_telemetry_funnel_save(void) { longan::telemetry_funnel_save(); }

void trt_telemetry_perf_io(int write, uint64_t bytes, uint64_t duration_us) {
  longan::telemetry_perf_io(write != 0, bytes, duration_us);
}

void trt_telemetry_perf_shader(uint64_t duration_us, int ok) {
  longan::telemetry_perf_shader_compile(duration_us, ok != 0);
}

void trt_telemetry_perf_shader_cache(int hit) {
  longan::telemetry_perf_shader_cache(hit != 0);
}

void trt_telemetry_guard(const char* validator, uint64_t handle) {
  if (!validator) return;
  char buf[96];
  snprintf(buf, sizeof(buf), "%s h=0x%llx", validator,
           static_cast<unsigned long long>(handle));
  longan::telemetry_record_guard_hit(buf);
}
}
