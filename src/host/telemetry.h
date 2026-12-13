// tiramisu/src/host/telemetry.h
// Opt-in anonymous crash and launch telemetry for Tiramisu.
// Hard privacy gate: when crash_report is OFF, writes nothing, queues
// nothing, sends nothing, and purges any previously queued records.
#ifndef TIRAMISU_HOST_TELEMETRY_H
#define TIRAMISU_HOST_TELEMETRY_H

#include "console_detect.h"
#include "crash_report.h"
#include "settings.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace longan {

inline constexpr size_t k_telemetry_max_record_bytes = 16384;
inline constexpr size_t k_telemetry_max_queue_files = 50;
inline constexpr int k_telemetry_max_uploads_per_startup = 20;
inline constexpr size_t k_telemetry_max_missing_apis = 64;
inline constexpr size_t k_telemetry_max_missing_imports = 48;
inline constexpr size_t k_telemetry_max_failed_loads = 16;
inline constexpr size_t k_telemetry_max_gfx_errors = 24;
inline constexpr size_t k_telemetry_max_progress = 16;
inline constexpr size_t k_telemetry_max_last_events = 10;
inline constexpr size_t k_telemetry_max_exc_seen = 12;
inline constexpr size_t k_telemetry_max_loaded_modules = 48;
inline constexpr size_t k_telemetry_max_exit_gpa = 8;  // e127log: exit-GPA tail
inline constexpr size_t k_telemetry_max_backtrace = 16;
inline constexpr size_t k_telemetry_max_settings_bytes = 512;

struct missing_api_hit {
  std::string name;
  uint32_t count = 0;
};

struct telemetry_crash_input {
  std::string game;
  std::string exe;
  uint32_t fault_code = 0;
  launch_phase phase = launch_phase::none;
  std::string fault_module;
  std::string fault_offset;
  std::string fault_addr;  // raw exception address, hex (never dereferenced)
  uint32_t thread_id = 0;
  std::string fault_thread;  // "guest" | "worker" | "host"
  std::string engine;
  std::string settings;  // empty = snapshot live host_settings at record time
  std::vector<std::string> backtrace;  // up to 16 "Module.dll+0xOFFSET" frames
  std::string app_version;
  std::string console_family;
  int os_build = 0;
  int64_t session_secs = -1;  // <0 = elapsed whole seconds since begin_session
  int64_t app_mem_mb = -1;    // <0 = read host working-set counter at record time
  int64_t ts = 0;  // 0 = current wall time
};

struct telemetry_launch_input {
  std::string game;
  std::string exe;
  launch_phase phase = launch_phase::none;
  launch_outcome outcome = launch_outcome::none;
  uint32_t code = 0;
  std::string fault_module;
  std::string fault_offset;
  std::string fault_addr;  // raw exception address, hex (never dereferenced)
  uint32_t thread_id = 0;
  std::string fault_thread;  // "guest" | "worker" | "host"
  std::string exit_caller;   // for guest_exit: who called ExitProcess, resolved
  std::string engine;
  std::string settings;  // empty = snapshot live host_settings at record time
  std::string app_version;
  std::string console_family;
  int os_build = 0;
  int64_t session_secs = -1;  // <0 = elapsed whole seconds since begin_session
  int64_t app_mem_mb = -1;    // <0 = read host working-set counter at record time
  int64_t ts = 0;  // 0 = current wall time
};

// Assembles the endpoint URL from separate fragments at runtime.
std::string telemetry_endpoint_url();

inline constexpr size_t k_feedback_max_characters = 600;

enum class feedback_kind { feature, bug };
enum class feedback_status { idle, sending, sent, rejected, unavailable };

struct feedback_input {
  feedback_kind kind = feedback_kind::feature;
  std::string message;
  std::string game;
  std::string launch_id;  // Optional reference to an opt-in telemetry record.
  std::string launch_result;
};

// Manual feedback uses a separate collection on the same service. A Send
// action authorizes this one upload independently of automatic crash reports.
std::string telemetry_feedback_json(const feedback_input& input, const std::string& id,
                                    const std::string& version, const std::string& console);
bool telemetry_send_feedback_async(const feedback_input& input, std::string& id);
feedback_status telemetry_take_feedback_status();
std::string telemetry_session_report_id();

// Directory and file paths under LocalState.
std::string telemetry_dir(const std::string& local_state);
std::string telemetry_queue_dir(const std::string& local_state);
std::string telemetry_anon_id_path(const std::string& local_state);

// Maps console detection generation to the telemetry model string:
// "one" | "one_s" | "one_x" | "series_s" | "series_x" | "unknown".
const char* telemetry_console_family(xbox_console_generation gen);

// Enum name helpers for launch_phase and launch_outcome.
const char* telemetry_phase_name(launch_phase phase);
const char* telemetry_outcome_name(launch_outcome outcome);

// Runtime host version & console OS build helpers.
std::string telemetry_app_version();
int telemetry_os_build();

// Leaf filename helper (strips any directory/drive prefix).
std::string telemetry_leaf_name(const std::string& path);

// Per-game session lifecycle & missing-API / failure census.
void telemetry_begin_session(const std::string& game, const std::string& exe);
void telemetry_set_session_exe(const std::string& exe);
void telemetry_set_session_engine(const std::string& engine);
std::string telemetry_session_game();
std::string telemetry_session_exe();
std::string telemetry_session_engine();
int64_t telemetry_session_elapsed_secs();
uint32_t telemetry_session_launches();
std::string telemetry_settings_snapshot(const host_settings& s);
void telemetry_observe_log(const char* line);
void telemetry_record_missing_api(const std::string& name);
void telemetry_record_missing_import(const std::string& name);
void telemetry_record_failed_load(const std::string& module_name);
void telemetry_record_gfx_error(const std::string& error);
void telemetry_record_gfx_counted_error(const std::string& key);
// Detection completeness: how far the guest got (ordered milestones),
// what it was doing last (short event ring), which exceptions it raised
// and survived, and the session's peak memory. All anonymous, no paths.
void telemetry_mark_progress(const std::string& milestone);
void telemetry_note_x86_stop(int status, uint32_t guest_eip);
void telemetry_note_event(const std::string& tag);
void telemetry_record_exception(uint32_t code);
std::vector<std::string> telemetry_session_progress(
    size_t max_items = k_telemetry_max_progress);
std::vector<std::string> telemetry_session_last_events(
    size_t max_items = k_telemetry_max_last_events);
std::vector<std::string> telemetry_session_exc_seen(
    size_t max_items = k_telemetry_max_exc_seen);
uint64_t telemetry_session_peak_mem_mb();
void telemetry_record_guard_hit(const std::string& hit);
std::string telemetry_session_guard_hit();
std::vector<missing_api_hit> telemetry_session_missing_apis(
    size_t max_items = k_telemetry_max_missing_apis);
std::vector<std::string> telemetry_session_missing_imports(
    size_t max_items = k_telemetry_max_missing_imports);
std::vector<std::string> telemetry_session_failed_loads(
    size_t max_items = k_telemetry_max_failed_loads);
std::vector<std::string> telemetry_session_gfx_errors(
    size_t max_items = k_telemetry_max_gfx_errors);
// e127log: last failed GetProcAddress resolutions before the exit.
std::vector<std::string> telemetry_session_exit_gpa();

// Random per-install UUID v4 at LocalState\telemetry\anon_id.txt.
// Returns empty when opted_in is false or local_state is empty.
std::string telemetry_get_or_create_anon_id(const std::string& local_state,
                                            bool opted_in);

// Deletes all queued .json records under LocalState\telemetry\queue\.
int telemetry_purge_queue(const std::string& local_state);

// Queue inspection helpers (used by offline tests).
int telemetry_queue_count(const std::string& local_state);
std::vector<std::string> telemetry_queue_files(const std::string& local_state);

// Serializes and queues one crash or launch record (<= 16KB, <= 50 queued).
// When opted_in is false, purges any queued records and writes nothing.
bool telemetry_record_crash(const std::string& local_state, bool opted_in,
                            const telemetry_crash_input& in);
bool telemetry_record_launch(const std::string& local_state, bool opted_in,
                             const telemetry_launch_input& in);

// Uploads up to max_uploads queued .json files in chronological order.
// Returns number of files uploaded and deleted. Stops on first failure.
// When opted_in is false, purges the queue and returns 0.
using telemetry_post_fn =
    std::function<bool(const std::string& url, const std::string& json_body)>;
int telemetry_flush_queue(const std::string& local_state, bool opted_in,
                          int max_uploads = k_telemetry_max_uploads_per_startup,
                          const telemetry_post_fn& post_fn = nullptr);

// Spawns a detached background upload thread on startup (if crash_report is
// enabled; purges queue if disabled).
void telemetry_start_upload_async(const std::string& local_state);

}  // namespace longan

// C linkage hooks consumed via weak symbols from src/trt bridges.
extern "C" {
void trt_telemetry_gfx_error(const char* err);
void trt_telemetry_gfx_shader_fail(void);
void trt_telemetry_progress(const char* name);
void trt_telemetry_exception(uint32_t code);
void trt_telemetry_guard(const char* validator, uint64_t handle);
}

#endif
