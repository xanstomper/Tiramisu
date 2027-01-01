// tiramisu/src/host/settings.cpp
#include "settings.h"

#include "tfx_hotkey.h"

#include "../trt/trt.h"

#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace longan {

namespace {

std::mutex g_mu;
host_settings g_base;
host_settings g_live;
std::string g_needs_ini;
std::string g_profile_ini;
std::string g_env_ini;
std::string g_active_game_dir;
std::string g_active_user_profile_dir;
bool g_safe_mode = false;
bool g_needs_tfx_fg_enabled = false;
int g_needs_tfx_fg_depth_code = 2;  // 0=unknown, 1=depth, 2=flow-only
std::string g_needs_tfx_fg_reason;
// <LocalState>\cache\shaders, resolved in settings_load(). Read by the bridge
// through trt_settings_shader_cache_dir() so a translation done in one launch
// is a hit in the next.
std::string g_shader_cache_dir;

#ifdef _WIN32
const char k_sep = '\\';
#else
const char k_sep = '/';  // offline-test path (Linux)
#endif

int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// atoi() on a value outside int range is undefined behaviour, and a hand-edited
// or corrupt settings.ini / environment override can carry any digit run.
// Parse like atoi (leading sign, stop at the first non-digit, 0 when there is
// no number) but saturate at the int limits so the clamps below stay valid.
int parse_ini_int(const std::string& text) {
  const char* p = text.c_str();
  bool neg = false;
  if (*p == '+' || *p == '-') { neg = (*p == '-'); ++p; }
  if (*p < '0' || *p > '9') return 0;
  long long v = 0;
  for (; *p >= '0' && *p <= '9'; ++p) {
    // Stop accumulating once past the int range so a very long digit run
    // cannot overflow the 64-bit accumulator either.
    if (v <= 2147483648LL) v = v * 10 + (*p - '0');
    if (v > 2147483648LL) v = 2147483648LL;
  }
  if (neg) v = -v;
  if (v > 2147483647LL) v = 2147483647LL;
  return (int)v;
}

int clamp_tfx_dim(int v, int lo, int hi) {
  if (v <= 0) return 0;
  return clampi(v, lo, hi);
}

// 0 keeps "native / present rate"; anything else has to sit in the range the
// H.264 encoder and the browser MSE player can actually handle.
int clamp_record_dim(int v, int lo, int hi) { return clamp_tfx_dim(v, lo, hi); }

int clamp_record_fps(int v) {
  if (v <= 0) return 0;
  return clampi(v, 15, 60);
}

int tfx_mode_code(const std::string& mode) {
  if (mode == "fsr1") return 1;
  if (mode == "integer") return 2;
  if (mode == "rcas") return 3;
  return 0;  // auto
}

int tfx_frame_gen_code(const std::string& mode) {
  if (mode == "auto") return 1;
  if (mode == "on") return 2;
  return 0;  // off (default)
}

bool normalize_tfx_frame_gen(std::string_view val, std::string& out) {
  if (val == "off" || val == "0" || val == "false") { out = "off"; return true; }
  if (val == "auto" || val == "adaptive") { out = "auto"; return true; }
  if (val == "on" || val == "1" || val == "true") { out = "on"; return true; }
  return false;
}

int tfx_depth_code(const std::string& depth) {
  if (depth == "depth" || depth == "available") return 1;
  if (depth == "flow-only" || depth == "flow_only") return 2;
  return 0;
}

// One list drives both dashboard reads and writes, so a visible setting
// cannot quietly disappear from one side of the HTTP API.
template <typename T>
struct dashboard_setting {
  const char* key;
  T host_settings::*member;
};
constexpr dashboard_setting<bool> dashboard_flags[] = {
    {"art_drift", &host_settings::art_drift},
    {"art_accent", &host_settings::art_accent},
    {"idle_gallery", &host_settings::idle_gallery},
    {"clock_24h", &host_settings::clock_24h},
    {"nav_haptics", &host_settings::nav_haptics},
    {"quick_intro", &host_settings::quick_intro},
    {"pad_vibration", &host_settings::pad_vibration},
    {"pad_swap_sticks", &host_settings::pad_swap_sticks},
    {"pad_swap_triggers", &host_settings::pad_swap_triggers},
    {"pad_invert_lx", &host_settings::pad_invert_lx},
    {"pad_invert_ly", &host_settings::pad_invert_ly},
    {"pad_invert_rx", &host_settings::pad_invert_rx},
    {"pad_invert_ry", &host_settings::pad_invert_ry},
    {"win11_personality", &host_settings::win11_personality},
    {"write_watch", &host_settings::write_watch},
    {"steam_auth", &host_settings::steam_auth},
    {"show_qr", &host_settings::show_qr},
    {"show_fps", &host_settings::show_fps},
    {"show_sysinfo", &host_settings::show_sysinfo},
    {"quick_menu_enabled", &host_settings::quick_menu_enabled},
    {"vsync", &host_settings::vsync},
    {"shader_cache", &host_settings::shader_cache},
    {"fsb_decode", &host_settings::fsb_decode},
    {"crash_report", &host_settings::crash_report},
    {"bg_motion", &host_settings::bg_motion},
    {"startup_animation", &host_settings::startup_animation},
    {"tfx_upscale", &host_settings::tfx_upscale},
    {"record_enabled", &host_settings::record_enabled},
    {"record_audio", &host_settings::record_audio},
    {"dev_drive_games", &host_settings::dev_drive_games},
};
constexpr dashboard_setting<int> dashboard_numbers[] = {
    {"idle_seconds", &host_settings::idle_seconds},
    {"menu_volume", &host_settings::menu_volume},
    {"art_dim", &host_settings::art_dim},
    {"sound_pack", &host_settings::sound_pack},
    {"mouse_speed", &host_settings::mouse_speed},
    {"wheel_speed", &host_settings::wheel_speed},
    {"os_major", &host_settings::os_major},
    {"os_minor", &host_settings::os_minor},
    {"os_build", &host_settings::os_build},
    {"log_lines", &host_settings::log_lines},
    {"frame_rate_cap", &host_settings::frame_rate_cap},
    {"resolution_scale", &host_settings::resolution_scale},
    {"memory_budget_mb", &host_settings::memory_budget_mb},
    {"deferred_vmem_threshold_mb", &host_settings::deferred_vmem_threshold_mb},
    {"input_deadzone", &host_settings::input_deadzone},
    {"pad_trigger_threshold", &host_settings::pad_trigger_threshold},
    {"pad_deadzone", &host_settings::pad_deadzone},
    {"pad_sensitivity", &host_settings::pad_sensitivity},
    {"audio_buffer_ms", &host_settings::audio_buffer_ms},
    {"texture_quality", &host_settings::texture_quality},
    {"tfx_internal_width", &host_settings::tfx_internal_width},
    {"tfx_internal_height", &host_settings::tfx_internal_height},
    {"tfx_sharpness", &host_settings::tfx_sharpness},
    {"record_bitrate_bps", &host_settings::record_bitrate_bps},
    {"record_width", &host_settings::record_width},
    {"record_height", &host_settings::record_height},
    {"record_fps", &host_settings::record_fps},
    {"theme_preset", &host_settings::theme_preset},
    {"bg_style", &host_settings::bg_style},
    {"title_background", &host_settings::title_background},
    {"bg_brightness", &host_settings::bg_brightness},
};
constexpr dashboard_setting<std::string> dashboard_text[] = {
    {"default_input", &host_settings::default_input},
    {"pad_remap", &host_settings::pad_remap},
    {"tfx_mode", &host_settings::tfx_mode},
    {"tfx_frame_gen", &host_settings::tfx_frame_gen},
    {"gl_backend", &host_settings::gl_backend},
    {"vk_backend", &host_settings::vk_backend},
    {"network_games_root", &host_settings::network_games_root},
    {"update_feed_url", &host_settings::update_feed_url},
    {"needs_feed_url", &host_settings::needs_feed_url},
    {"update_seen_version", &host_settings::update_seen_version},
};

void skip_json_space(std::string_view& input) {
  const auto first = input.find_first_not_of(" \t\r\n");
  input.remove_prefix(first == std::string_view::npos ? input.size() : first);
}

bool take_json(std::string_view& input, char expected) {
  skip_json_space(input);
  if (input.empty() || input.front() != expected) return false;
  input.remove_prefix(1);
  return true;
}

bool read_json_hex(std::string_view& input, uint32_t& value) {
  if (input.size() < 4) return false;
  value = 0;
  for (char c : input.substr(0, 4)) {
    if (c >= '0' && c <= '9') value = value * 16 + (c - '0');
    else if (c >= 'a' && c <= 'f') value = value * 16 + (c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') value = value * 16 + (c - 'A' + 10);
    else return false;
  }
  input.remove_prefix(4);
  return true;
}

bool read_json_unicode(std::string_view& input, std::string& text) {
  uint32_t code;
  if (!read_json_hex(input, code)) return false;
  if (code >= 0xD800 && code <= 0xDBFF) {
    if (!input.starts_with("\\u")) return false;
    input.remove_prefix(2);
    uint32_t low;
    if (!read_json_hex(input, low) || low < 0xDC00 || low > 0xDFFF) return false;
    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
  } else if (code >= 0xDC00 && code <= 0xDFFF) {
    return false;
  }

  if (code < 0x80) {
    text.push_back(static_cast<char>(code));
    return true;
  }
  const int extra = code < 0x800 ? 1 : code < 0x10000 ? 2 : 3;
  const unsigned prefix[] = {0, 0xC0, 0xE0, 0xF0};
  text.push_back(static_cast<char>(prefix[extra] | (code >> (6 * extra))));
  for (int n = extra - 1; n >= 0; --n)
    text.push_back(static_cast<char>(0x80 | ((code >> (6 * n)) & 0x3F)));
  return true;
}

bool read_json_string(std::string_view& input, std::string& text) {
  if (!take_json(input, '"')) return false;
  text.clear();
  while (!input.empty()) {
    const unsigned char c = input.front();
    input.remove_prefix(1);
    if (c == '"') return true;
    if (c < 0x20) return false;
    if (c != '\\') {
      text.push_back(static_cast<char>(c));
      continue;
    }
    if (input.empty()) return false;
    const char escaped = input.front();
    input.remove_prefix(1);
    switch (escaped) {
      case '"': case '\\': case '/': text.push_back(escaped); break;
      case 'b': text.push_back('\b'); break;
      case 'f': text.push_back('\f'); break;
      case 'n': text.push_back('\n'); break;
      case 'r': text.push_back('\r'); break;
      case 't': text.push_back('\t'); break;
      case 'u': if (!read_json_unicode(input, text)) return false; break;
      default: return false;
    }
  }
  return false;
}

std::string quote_dashboard_string(std::string_view value) {
  std::string json = "\"";
  for (unsigned char c : value) {
    if (c == '"' || c == '\\') json += '\\';
    if (c < 0x20) {
      char escaped[7];
      snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned>(c));
      json += escaped;
    } else {
      json += static_cast<char>(c);
    }
  }
  return json + '"';
}

template <typename T, size_t N>
bool assign_dashboard_value(host_settings& settings, std::string_view key,
                            const T& value, const dashboard_setting<T> (&entries)[N]) {
  for (const auto& entry : entries) {
    if (key == entry.key) {
      settings.*entry.member = value;
      return true;
    }
  }
  return false;
}

bool valid_ini_text(std::string_view text) {
  return text.find_first_of("\r\n") == std::string_view::npos &&
         text.find('\0') == std::string_view::npos;
}

bool read_dashboard_number(std::string_view token, int& value, bool& integer) {
  // The dashboard uses integers. Accept valid decimal and exponent syntax
  // without applying those values to integer settings.
  const auto end_integer = token.find_first_of(".eE");
  const auto integer_token = token.substr(0, end_integer);
  const bool negative = integer_token.starts_with('-');
  auto digits = integer_token.substr(negative ? 1 : 0);
  if (digits.empty() || (digits.front() == '0' && digits.size() > 1) ||
      digits.find_first_not_of("0123456789") != std::string_view::npos) return false;
  integer = end_integer == std::string_view::npos;
  if (integer) {
    int raw = 0;
    const auto result = std::from_chars(integer_token.data(),
                                        integer_token.data() + integer_token.size(), raw);
    value = result.ec == std::errc::result_out_of_range
        ? (negative ? -100000 : 100000) : clampi(raw, -100000, 100000);
    return true;
  }

  auto suffix = token.substr(end_integer);
  if (suffix.front() == '.') {
    suffix.remove_prefix(1);
    const auto count = suffix.find_first_not_of("0123456789");
    if (count == 0 || suffix.empty()) return false;
    if (count == std::string_view::npos) return true;
    suffix.remove_prefix(count);
  }
  if (suffix.empty() || (suffix.front() != 'e' && suffix.front() != 'E')) return false;
  suffix.remove_prefix(1);
  if (!suffix.empty() && (suffix.front() == '+' || suffix.front() == '-'))
    suffix.remove_prefix(1);
  return !suffix.empty() && suffix.find_first_not_of("0123456789") == std::string_view::npos;
}

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (unsigned char)s[a] <= ' ') ++a;
  while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
  return s.substr(a, b - a);
}

// A profile path is always <dir>/tiramisu.profile.ini, with separators
// normalized so a Windows-style game dir works on the offline (Linux) gate.
std::string profile_path(std::string dir) {
  // Normalize to the separator this build can actually fopen: a game dir is
  // written Windows-style on the console, but the offline gate runs on Linux.
#ifdef _WIN32
  const char sep = '\\';
  for (char& c : dir) if (c == '/') c = '\\';
#else
  const char sep = '/';
  for (char& c : dir) if (c == '\\') c = '/';
#endif
  if (!dir.empty() && dir.back() != sep) dir += sep;
  return dir + "tiramisu.profile.ini";
}

int make_dir(std::string dir) {
  // Strip the profile filename, then create each missing component: a first
  // run writes into a nested LocalState path that may not exist yet.
  const std::string suffix = "tiramisu.profile.ini";
  dir = profile_path(dir);
  dir.resize(dir.size() - suffix.size());
  while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\'))
    dir.pop_back();
  if (dir.empty()) return -1;
#ifdef _WIN32
  const char sep = '\\';
#else
  const char sep = '/';
#endif
  std::string cur;
  for (size_t i = 0; i <= dir.size(); ++i) {
    const bool at_sep = (i == dir.size()) || (dir[i] == sep);
    if (at_sep && !cur.empty()) {
#ifdef _WIN32
      _mkdir(cur.c_str());  // already-there is fine; the fopen decides
#else
      mkdir(cur.c_str(), 0755);
#endif
    }
    if (i < dir.size()) cur += dir[i];
  }
  return 0;
}

// g_mu is held by the caller. Only g_base is serialized, so a guest
// override or environment value never leaks into the next session's INI.
int rebuild_live_settings() {
  g_live = g_base;
  if (g_safe_mode) {
    // Default profile: needs/profile overrides are skipped, and the knobs
    // most likely to break a title are forced off after env so a launcher
    // override cannot quietly re-arm them for a safe launch.
    const int env_keys = g_live.apply_ini(g_env_ini);
    g_live.tfx_upscale = false;
    g_live.tfx_frame_gen = "off";
    g_live.mods_enabled = false;
    g_live.mod_profile.clear();
    g_live.mod_path.clear();
    g_live.default_input = "auto";
    g_live.resolution_scale = 100;
    g_live.record_enabled = false;
    return env_keys;
  }
  const int needs_keys = g_live.apply_ini(g_needs_ini);
  const int profile_keys = g_live.apply_ini(g_profile_ini);
  return needs_keys + profile_keys + g_live.apply_ini(g_env_ini);
}

bool write_ini_atomic(const std::string& path, const std::string& text) {
  const auto temporary = path + ".tmp";
  FILE* file = fopen(temporary.c_str(), "wb");
  if (!file) return false;
  const bool written = fwrite(text.data(), 1, text.size(), file) == text.size();
  const bool closed = fclose(file) == 0;
  bool committed = false;
  if (written && closed) {
#ifdef _WIN32
    committed = MoveFileExA(temporary.c_str(), path.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    committed = rename(temporary.c_str(), path.c_str()) == 0;
#endif
  }
  if (!committed) remove(temporary.c_str());
  return committed;
}

} // namespace

std::string host_settings::to_ini() const {
  char buf[640];
  std::string s;
  s += "# Tiramisu host settings — edited from the dashboard (TV or web).\n";
  s += "# Missing keys keep their built-in defaults.\n";
  snprintf(buf, sizeof(buf), "default_input=%s\n", default_input.c_str());
  s += buf;
  if (!auto_launch.empty()) {
    snprintf(buf, sizeof(buf), "auto_launch=%s\n", auto_launch.c_str());
    s += buf;
  }
  snprintf(buf, sizeof(buf), "mouse_speed=%d\nwheel_speed=%d\n",
           mouse_speed, wheel_speed);
  s += buf;
  s += pad_vibration ? "pad_vibration=1\n" : "pad_vibration=0\n";
  // Controller remap: only non-identity values are written, so a stock
  // settings.ini stays byte-identical to before remap existed.
  if (!pad_remap.empty()) s += "pad_remap=" + pad_remap + "\n";
  if (pad_swap_sticks) s += "pad_swap_sticks=1\n";
  if (pad_swap_triggers) s += "pad_swap_triggers=1\n";
  if (pad_invert_lx) s += "pad_invert_lx=1\n";
  if (pad_invert_ly) s += "pad_invert_ly=1\n";
  if (pad_invert_rx) s += "pad_invert_rx=1\n";
  if (pad_invert_ry) s += "pad_invert_ry=1\n";
  if (pad_trigger_threshold != 0) {
    snprintf(buf, sizeof(buf), "pad_trigger_threshold=%d\n",
             pad_trigger_threshold);
    s += buf;
  }
  if (pad_deadzone != 0) {
    snprintf(buf, sizeof(buf), "pad_deadzone=%d\n", pad_deadzone);
    s += buf;
  }
  if (pad_sensitivity != 100) {
    snprintf(buf, sizeof(buf), "pad_sensitivity=%d\n", pad_sensitivity);
    s += buf;
  }
  snprintf(buf, sizeof(buf), "os_major=%d\nos_minor=%d\nos_build=%d\n",
           os_major, os_minor, os_build);
  s += buf;
  s += win11_personality ? "win11_personality=1\n" : "win11_personality=0\n";
  s += write_watch ? "write_watch=1\n" : "write_watch=0\n";
  s += steam_auth ? "steam_auth=1\n" : "steam_auth=0\n";
  s += fsb_decode ? "fsb_decode=1\n" : "fsb_decode=0\n";
  s += crash_report ? "crash_report=1\n" : "crash_report=0\n";
  s += check_for_updates ? "check_for_updates=1\n" : "check_for_updates=0\n";
  s += "update_seen_version=";
  s += update_seen_version;
  s += "\n";
  s += "update_feed_url=";
  s += update_feed_url;
  s += "\n";
  s += "needs_feed_url=";
  s += needs_feed_url;
  s += "\n";
  s += telemetry_prompt_done ? "telemetry_prompt_done=1\n"
                             : "telemetry_prompt_done=0\n";
  s += show_qr ? "show_qr=1\n" : "show_qr=0\n";
  s += show_fps ? "show_fps=1\n" : "show_fps=0\n";
  s += show_sysinfo ? "show_sysinfo=1\n" : "show_sysinfo=0\n";
  s += quick_menu_enabled ? "quick_menu_enabled=1\n" : "quick_menu_enabled=0\n";
  s += "launch_args=";
  s += launch_args;
  s += "\n";
  s += "required_services=";
  s += required_services;
  s += "\n";
  s += "network_games_root=";
  s += network_games_root;
  s += "\n";
  snprintf(buf, sizeof(buf), "log_lines=%d\n", log_lines);
  s += buf;
  snprintf(buf, sizeof(buf),
           "resolution_scale=%d\nframe_rate_cap=%d\nmemory_budget_mb=%d\ndeferred_vmem_threshold_mb=%d\n",
           resolution_scale, frame_rate_cap, memory_budget_mb, deferred_vmem_threshold_mb);
  s += buf;
  s += vsync ? "vsync=1\n" : "vsync=0\n";
  s += shader_cache ? "shader_cache=1\n" : "shader_cache=0\n";
  snprintf(buf, sizeof(buf), "gl_backend=%s\nvk_backend=%s\n",
           gl_backend.c_str(), vk_backend.c_str());
  s += buf;
  snprintf(buf, sizeof(buf),
           "audio_buffer_ms=%d\ninput_deadzone=%d\ntexture_quality=%d\n",
           audio_buffer_ms, input_deadzone, texture_quality);
  s += buf;
  s += tfx_upscale ? "tfx_upscale=1\n" : "tfx_upscale=0\n";
  s += "tfx_frame_gen=" + tfx_frame_gen + "\n";
  if (tfx_disable_depth) s += "tfx_disable_depth=1\n";
  if (tfx_disable_hud) s += "tfx_disable_hud=1\n";
  if (tfx_disable_camera) s += "tfx_disable_camera=1\n";
  snprintf(buf, sizeof(buf),
           "tfx_mode=%s\ntfx_internal_width=%d\ntfx_internal_height=%d\ntfx_sharpness=%d\n",
           tfx_mode.c_str(), tfx_internal_width, tfx_internal_height, tfx_sharpness);
  s += buf;
  s += record_enabled ? "record_enabled=1\n" : "record_enabled=0\n";
  s += record_audio ? "record_audio=1\n" : "record_audio=0\n";
  s += dev_drive_games ? "dev_drive_games=1\n" : "dev_drive_games=0\n";
  snprintf(buf, sizeof(buf),
           "record_bitrate_bps=%d\nrecord_width=%d\nrecord_height=%d\nrecord_fps=%d\n",
           record_bitrate_bps, record_width, record_height, record_fps);
  s += buf;
  if (!mod_profile.empty()) s += "mod_profile=" + mod_profile + "\n";
  if (!mod_path.empty()) s += "mod_path=" + mod_path + "\n";
  if (!mods_enabled) s += "mods_enabled=0\n";
  snprintf(buf, sizeof(buf),
           "theme_preset=%d\nbg_style=%d\nbg_brightness=%d\n",
           theme_preset, bg_style, bg_brightness);
  s += buf;
  s += "art_drift=" + std::to_string(art_drift) + "\n";
  s += "art_accent=" + std::to_string(art_accent) + "\n";
  s += "idle_gallery=" + std::to_string(idle_gallery) + "\n";
  s += "nav_haptics=" + std::to_string(nav_haptics) + "\n";
  s += "clock_24h=" + std::to_string(clock_24h) + "\n";
  s += "idle_seconds=" + std::to_string(idle_seconds) + "\n";
  s += "menu_volume=" + std::to_string(menu_volume) + "\n";
  s += "art_dim=" + std::to_string(art_dim) + "\n";
  s += "sound_pack=" + std::to_string(sound_pack) + "\n";
  s += "quick_intro=" + std::to_string(quick_intro) + "\n";
  s += "title_background=" + std::to_string(title_background) + "\n";
  s += bg_motion ? "bg_motion=1\n" : "bg_motion=0\n";
  s += startup_animation ? "startup_animation=1\n" : "startup_animation=0\n";
  return s;
}

int host_settings::apply_ini(const std::string& text) {
  int applied = 0;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t eol = text.find('\n', pos);
    if (eol == std::string::npos) eol = text.size();
    std::string line = trim(text.substr(pos, eol - pos));
    pos = eol + 1;
    if (line.empty() || line[0] == '#' || line[0] == ';') continue;
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = trim(line.substr(0, eq));
    const std::string val = trim(line.substr(eq + 1));
    if (key.empty()) continue;
    if (key == "default_input") {
      if (val != "auto" && val != "controller" && val != "kbm" && val != "pad2kbm")
        continue;
      default_input = val;
    } else if (key == "auto_launch") {
      auto_launch = val.size() > 256 ? val.substr(0, 256) : val;
    } else if (key == "launch_args") {
      // Quotes are for readability in the file; the guest gets the raw text.
      std::string v = val;
      if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        v = v.substr(1, v.size() - 2);
        v = trim(v);
      }
      launch_args = v.size() > 512 ? v.substr(0, 512) : v;
    } else if (key == "required_services") {
      required_services =
          val.size() > 256 ? val.substr(0, 256) : val;
    } else if (key == "network_games_root") {
      network_games_root = val.size() > 1024 ? val.substr(0, 1024) : val;
    } else if (key == "mouse_speed") {
      mouse_speed = clampi(parse_ini_int(val), 1, 100);
    } else if (key == "wheel_speed") {
      wheel_speed = clampi(parse_ini_int(val), 1, 100);
    } else if (key == "pad_vibration") {
      pad_vibration = (val == "1" || val == "true");
    } else if (key == "pad_remap") {
      pad_remap = val.size() > 512 ? val.substr(0, 512) : val;
    } else if (key == "pad_swap_sticks") {
      pad_swap_sticks = (val == "1" || val == "true");
    } else if (key == "pad_swap_triggers") {
      pad_swap_triggers = (val == "1" || val == "true");
    } else if (key == "pad_invert_lx") {
      pad_invert_lx = (val == "1" || val == "true");
    } else if (key == "pad_invert_ly") {
      pad_invert_ly = (val == "1" || val == "true");
    } else if (key == "pad_invert_rx") {
      pad_invert_rx = (val == "1" || val == "true");
    } else if (key == "pad_invert_ry") {
      pad_invert_ry = (val == "1" || val == "true");
    } else if (key == "pad_trigger_threshold") {
      pad_trigger_threshold = clampi(parse_ini_int(val), 0, 254);
    } else if (key == "pad_deadzone") {
      pad_deadzone = clampi(parse_ini_int(val), 0, 50);
    } else if (key == "pad_sensitivity") {
      pad_sensitivity = clampi(parse_ini_int(val), 10, 200);
    } else if (key == "os_major") {
      os_major = clampi(parse_ini_int(val), 5, 12);
    } else if (key == "os_minor") {
      os_minor = clampi(parse_ini_int(val), 0, 99);
    } else if (key == "os_build") {
      os_build = clampi(parse_ini_int(val), 0, 99999);
    } else if (key == "win11_personality") {
      win11_personality = (val == "1" || val == "true");
    } else if (key == "write_watch") {
      write_watch = (val == "1" || val == "true");
    } else if (key == "steam_auth") {
      steam_auth = (val == "1" || val == "true");
    } else if (key == "fsb_decode") {
      fsb_decode = (val == "1" || val == "true");
    } else if (key == "crash_report") {
      crash_report = (val == "1" || val == "true");
    } else if (key == "check_for_updates") {
      check_for_updates = (val == "1" || val == "true");
    } else if (key == "update_seen_version") {
      update_seen_version = val.size() > 64 ? val.substr(0, 64) : val;
    } else if (key == "update_feed_url") {
      update_feed_url = val.size() > 512 ? val.substr(0, 512) : val;
    } else if (key == "needs_feed_url") {
      needs_feed_url = val.size() > 512 ? val.substr(0, 512) : val;
    } else if (key == "telemetry_prompt_done") {
      telemetry_prompt_done = (val == "1" || val == "true");
    } else if (key == "show_qr") {
      show_qr = (val == "1" || val == "true");
    } else if (key == "show_fps") {
      show_fps = (val == "1" || val == "true");
    } else if (key == "show_sysinfo") {
      show_sysinfo = (val == "1" || val == "true");
    } else if (key == "quick_menu_enabled") {
      quick_menu_enabled = (val == "1" || val == "true");
    } else if (key == "log_lines") {
      log_lines = clampi(parse_ini_int(val), 4, 40);
    } else if (key == "resolution_scale") {
      resolution_scale = clampi(parse_ini_int(val), 50, 200);
    } else if (key == "frame_rate_cap") {
      frame_rate_cap = clampi(parse_ini_int(val), 0, 120);
    } else if (key == "memory_budget_mb") {
      memory_budget_mb = clampi(parse_ini_int(val), 1024, 8192);
    } else if (key == "deferred_vmem_threshold_mb") {
      deferred_vmem_threshold_mb = clampi(parse_ini_int(val), 1, 512);
    } else if (key == "vsync") {
      vsync = (val == "1" || val == "true");
    } else if (key == "gl_backend") {
      gl_backend = (val == "mesa" || val == "auto") ? val : "d3d11";
    } else if (key == "vk_backend") {
      vk_backend = (val == "mesa" || val == "auto") ? val : "d3d11";
    } else if (key == "shader_cache") {
      shader_cache = (val == "1" || val == "true");
    } else if (key == "audio_buffer_ms") {
      audio_buffer_ms = clampi(parse_ini_int(val), 10, 50);
    } else if (key == "input_deadzone") {
      input_deadzone = clampi(parse_ini_int(val), 0, 50);
    } else if (key == "texture_quality") {
      texture_quality = clampi(parse_ini_int(val), 0, 3);
    } else if (key == "tfx_upscale") {
      tfx_upscale = (val == "1" || val == "true");
    } else if (key == "tfx_mode") {
      if (val != "auto" && val != "fsr1" && val != "integer" && val != "rcas")
        continue;
      tfx_mode = val;
    } else if (key == "tfx_internal_width") {
      tfx_internal_width = clamp_tfx_dim(parse_ini_int(val), 320, 3840);
    } else if (key == "tfx_internal_height") {
      tfx_internal_height = clamp_tfx_dim(parse_ini_int(val), 180, 2160);
    } else if (key == "tfx_sharpness") {
      tfx_sharpness = clampi(parse_ini_int(val), 0, 100);
    } else if (key == "tfx_disable_depth") {
      tfx_disable_depth = (val == "1" || val == "true");
    } else if (key == "tfx_disable_hud") {
      tfx_disable_hud = (val == "1" || val == "true");
    } else if (key == "tfx_disable_camera") {
      tfx_disable_camera = (val == "1" || val == "true");
    } else if (key == "tfx_frame_gen") {
      std::string norm;
      if (!normalize_tfx_frame_gen(val, norm)) continue;
      tfx_frame_gen = norm;
    } else if (key == "record_enabled") {
      record_enabled = (val == "1" || val == "true");
    } else if (key == "record_audio") {
      record_audio = (val == "1" || val == "true");
    } else if (key == "dev_drive_games") {
      dev_drive_games = (val == "1" || val == "true");
    } else if (key == "record_bitrate_bps") {
      record_bitrate_bps = clampi(parse_ini_int(val), 1000000, 50000000);
    } else if (key == "record_width") {
      record_width = clamp_record_dim(parse_ini_int(val), 320, 3840);
    } else if (key == "record_height") {
      record_height = clamp_record_dim(parse_ini_int(val), 180, 2160);
    } else if (key == "record_fps") {
      record_fps = clamp_record_fps(parse_ini_int(val));
    } else if (key == "mod_profile") {
      mod_profile = val.size() > 256 ? val.substr(0, 256) : val;
    } else if (key == "mod_path") {
      mod_path = val.size() > 1024 ? val.substr(0, 1024) : val;
    } else if (key == "mods_enabled") {
      mods_enabled = (val == "1" || val == "true");
    } else if (key == "theme_preset") {
      theme_preset = clampi(parse_ini_int(val), 0, trt_theme_count() - 1);
    } else if (key == "bg_style") {
      bg_style = clampi(parse_ini_int(val), 0, custom_wallpaper);
    } else if (key == "bg_brightness") {
      bg_brightness = clampi(parse_ini_int(val), 50, 100);
    } else if (key == "art_drift") {
      art_drift = (val == "1" || val == "true");
    } else if (key == "art_accent") {
      art_accent = (val == "1" || val == "true");
    } else if (key == "idle_gallery") {
      idle_gallery = (val == "1" || val == "true");
    } else if (key == "nav_haptics") {
      nav_haptics = (val == "1" || val == "true");
    } else if (key == "clock_24h") {
      clock_24h = (val=="1" || val=="true");
    } else if (key == "idle_seconds") {
      idle_seconds = clampi(parse_ini_int(val), 5, 120);
    } else if (key == "menu_volume") {
      menu_volume = clampi(parse_ini_int(val), 0, 100);
    } else if (key == "art_dim") {
      art_dim = clampi(parse_ini_int(val), 0, 65);
    } else if (key == "sound_pack") {
      sound_pack = clampi(parse_ini_int(val), 0, 2);
    } else if (key == "quick_intro") {
      quick_intro = (val == "1" || val == "true");
    } else if (key == "title_background") {
      title_background = clampi(parse_ini_int(val), 0, 2);
    } else if (key == "bg_motion") {
      bg_motion = (val == "1" || val == "true");
    } else if (key == "startup_animation") {
      startup_animation = (val == "1" || val == "true");
    } else {
      continue;  // Unknown keys do not count toward the applied total.
    }
    ++applied;
  }
  return applied;
}

// Service ids this host can honestly claim. A per-title profile naming
// anything else gets a warning instead of a mystery failure later.
bool service_known(const std::string& id) {
  static const char* const k_known[] = {"xinput", "gamepad", "wasapi",
                                        "audio",  "steam",   "fmod",
                                        "dinput", "ole32",   "winrt"};
  for (const char* k : k_known)
    if (id == k) return true;
  return false;
}

// NOTE: settings.cpp is linked on its own by tests/test_settings.cpp, so it
// must not reference the engine. The trt layer owns the FSB5 console decode
// gate; main.cpp applies `fsb_decode` to it after each ini load.
static std::string settings_environment_ini() {
  static const char* const k_keys[] = {
      "default_input",  "launch_args",        "required_services",
      "mouse_speed",    "wheel_speed",        "pad_vibration",
      "pad_remap",      "pad_swap_sticks",    "pad_swap_triggers",
      "pad_invert_lx",  "pad_invert_ly",      "pad_invert_rx",
      "pad_invert_ry",  "pad_trigger_threshold", "pad_deadzone",
      "pad_sensitivity",
      "os_major",       "os_minor",           "os_build",
      "win11_personality", "write_watch",     "steam_auth",
      "fsb_decode",     "crash_report",       "resolution_scale",
      "frame_rate_cap", "memory_budget_mb",   "deferred_vmem_threshold_mb", "vsync",
      "shader_cache",   "audio_buffer_ms",    "input_deadzone",
      "texture_quality", "log_lines",
      "tfx_upscale",    "tfx_mode",           "tfx_internal_width",
      "tfx_internal_height", "tfx_sharpness",
      "tfx_disable_depth", "tfx_disable_hud", "tfx_disable_camera",
      "tfx_frame_gen",
      "record_enabled", "record_audio", "record_bitrate_bps", "record_width",
      "record_height",  "record_fps",
      "mod_profile",    "mod_path",           "mods_enabled",
      "theme_preset",   "bg_style",           "bg_brightness",
      "clock_24h", "idle_seconds", "menu_volume",
      "art_drift", "art_accent", "idle_gallery", "nav_haptics", "art_dim", "sound_pack", "quick_intro",
      "bg_motion", "title_background", "startup_animation"};
  std::string text;
  for (const char* key : k_keys) {
    std::string env = "TIRAMISU_";
    for (const char* p = key; *p; ++p)
      env += (char)toupper((unsigned char)*p);
    const char* v = getenv(env.c_str());
    if (!v || !*v) continue;
    // One override is one INI line. A value carrying a line break would
    // otherwise inject extra key=value lines into the environment INI.
    if (std::string(v).find_first_of("\r\n") != std::string::npos) continue;
    text += key;
    text += '=';
    text += v;
    text += '\n';
  }
  return text;
}

static std::string g_local_state_dir;
std::string settings_local_state() {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_local_state_dir;
}

int settings_load(const std::string& local_state) {
  std::lock_guard<std::mutex> lock(g_mu);
  g_base = {};
  if (!local_state.empty()) {
    g_shader_cache_dir = local_state + k_sep + "cache" + k_sep + "shaders";
    g_local_state_dir = local_state;
  }
  int applied = 0;
  if (FILE* f = fopen((local_state + k_sep + "settings.ini").c_str(), "rb")) {
    std::string text;
    char buf[1024];
    size_t n;
    // Bound the read: settings.ini is a few KB at most, and an oversized or
    // runaway file must not be loaded whole into memory at startup.
    constexpr size_t k_max_settings_ini = 1024 * 1024;
    bool oversized = false;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
      text.append(buf, n);
      if (text.size() > k_max_settings_ini) { oversized = true; break; }
    }
    const bool complete = !ferror(f) && !oversized;
    fclose(f);
    if (complete) applied = g_base.apply_ini(text);
  }
  g_env_ini = settings_environment_ini();
  return applied + rebuild_live_settings();
}

int settings_apply_env() {
  std::lock_guard<std::mutex> lock(g_mu);
  g_env_ini = settings_environment_ini();
  rebuild_live_settings();
  host_settings env{};
  return env.apply_ini(g_env_ini);
}

void settings_set_safe_mode(bool on) {
  std::lock_guard<std::mutex> lock(g_mu);
  g_safe_mode = on;
  rebuild_live_settings();
}

bool settings_safe_mode() {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_safe_mode;
}

void settings_clear_profile() {
  std::lock_guard<std::mutex> lock(g_mu);
  g_safe_mode = false;  // safe mode is one launch only, never the dashboard
  g_active_game_dir.clear();
  g_active_user_profile_dir.clear();
  g_needs_tfx_fg_enabled = false;
  g_needs_tfx_fg_depth_code = 2;
  g_needs_tfx_fg_reason.clear();
  if (g_profile_ini.empty() && g_needs_ini.empty()) {
    rebuild_live_settings();  // still ends safe mode above
    return;
  }
  g_needs_ini.clear();
  g_profile_ini.clear();
  rebuild_live_settings();
}

void settings_set_game_needs_tfx(bool upscale, const std::string& mode,
                                 int internal_width, int internal_height,
                                 bool fg_enabled, const std::string& fg_depth,
                                 const std::string& fg_reason) {
  std::string ini;
  if (upscale) ini += "tfx_upscale=1\n";
  if (mode == "fsr1" || mode == "integer" || mode == "rcas") {
    ini += "tfx_mode=" + mode + "\n";
  }
  if (internal_width > 0 && internal_height > 0) {
    ini += "tfx_internal_width=" + std::to_string(clamp_tfx_dim(internal_width, 320, 3840)) + "\n";
    ini += "tfx_internal_height=" + std::to_string(clamp_tfx_dim(internal_height, 180, 2160)) + "\n";
  }
  std::lock_guard<std::mutex> lock(g_mu);
  g_needs_ini = std::move(ini);
  g_needs_tfx_fg_enabled = fg_enabled;
  g_needs_tfx_fg_depth_code = tfx_depth_code(fg_depth);
  g_needs_tfx_fg_reason = fg_reason;
  rebuild_live_settings();
}

host_settings settings_get_global() {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_base;
}

std::string settings_title_profile_dir(const std::string& local_state,
                                      const std::string& source_path) {
  // Use the source path rather than a display title that can collide across
  // library roots. Normalize separators and native Windows casing.
  uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : source_path) {
    if (c == '\\') c = '/';
#ifdef _WIN32
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
#endif
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  char key[24];
  snprintf(key, sizeof(key), "title-%016llx", static_cast<unsigned long long>(hash));
  return local_state + k_sep + "profiles" + k_sep + key;
}

int settings_unknown_services(const std::string& list, std::string* unknown) {
  if (unknown) unknown->clear();
  int bad = 0;
  size_t pos = 0;
  while (pos <= list.size()) {
    size_t comma = list.find(',', pos);
    if (comma == std::string::npos) comma = list.size();
    const std::string id = trim(list.substr(pos, comma - pos));
    pos = comma + 1;
    if (id.empty()) continue;
    if (service_known(id)) continue;
    ++bad;
    if (unknown) {
      if (!unknown->empty()) *unknown += ",";
      *unknown += id;
    }
  }
  return bad;
}

int settings_save(const std::string& local_state) {
  std::lock_guard<std::mutex> lock(g_mu);
  return write_ini_atomic(local_state + k_sep + "settings.ini", g_base.to_ini())
             ? 0 : -1;
}

std::string settings_read_user_profile(const std::string& dir) {
  if (dir.empty()) return {};
  FILE* file = fopen(profile_path(dir).c_str(), "rb");
  if (!file) return {};
  std::string result;
  char block[1024];
  size_t count;
  while ((count = fread(block, 1, sizeof(block), file)) > 0) {
    result.append(block, count);
    if (result.size() > 64 * 1024) break;
  }
  if (ferror(file) || result.size() > 64 * 1024) result.clear();
  fclose(file);
  return result;
}

bool settings_write_user_profile(const std::string& dir, const std::string& text) {
  if (dir.empty() || text.size() > 64 * 1024 || text.find('\0') != std::string::npos)
    return false;
  std::lock_guard<std::mutex> lock(g_mu);
  make_dir(dir);
  return write_ini_atomic(profile_path(dir), text);
}

std::string settings_read_user_json_profile(const std::string& dir) {
  if (dir.empty()) return {};
  const std::string candidates[] = {
      dir + k_sep + "title.json",
      dir + k_sep + "tiramisu.title.json"
  };
  std::string content;
  for (const auto& path : candidates) {
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) continue;
    char block[1024];
    size_t count;
    while ((count = fread(block, 1, sizeof(block), file)) > 0) {
      if (content.size() + count > 64 * 1024) { content.clear(); break; }
      content.append(block, count);
    }
    if (ferror(file) || content.size() > 64 * 1024) content.clear();
    fclose(file);
    if (!content.empty()) break;
  }
  if (content.empty()) return {};

  std::string_view input(content);
  if (!take_json(input, '{')) return {};
  std::string ini;
  if (!take_json(input, '}')) {
    do {
      std::string key;
      if (!read_json_string(input, key) || !take_json(input, ':')) return {};
      skip_json_space(input);
      if (input.empty()) return {};
      if (key == "args") key = "launch_args";
      else if (key == "input") key = "default_input";
      else if (key == "mod" || key == "mods") key = "mod_profile";
      if (input.front() == '"') {
        std::string text;
        if (!read_json_string(input, text)) return {};
        if (valid_ini_text(text)) {
          ini += key + "=" + text + "\n";
        }
      } else {
        const auto token = input.substr(0, input.find_first_of(" \t\r\n,}"));
        if (token == "true" || token == "false") {
          ini += key + "=" + (token == "true" ? "1" : "0") + "\n";
        } else if (token != "null") {
          int number;
          bool integer;
          if (read_dashboard_number(token, number, integer) && integer) {
            ini += key + "=" + std::to_string(number) + "\n";
          }
        }
        input.remove_prefix(token.size());
      }
    } while (take_json(input, ','));
  }
  return ini;
}

std::string settings_title_preset_ini(uint32_t app_id, const std::string& title_name) {
  std::string lower;
  lower.reserve(title_name.size());
  for (char c : title_name)
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

  auto contains = [&](const char* needle) {
    return lower.find(needle) != std::string::npos;
  };

  // GameMaker 1.4/2 runner family (Undertale, Deltarune, Pizza Tower,
  // Katana ZERO, UFO 50). The Windows runner boots through the same
  // display/monitor enumeration and OpenAL/FMOD startup path; a fixed
  // 60 Hz cap keeps the runner's present loop from spinning at unlimited
  // rate and pad2kbm gives the gamepad a keyboard/mouse fallback for the
  // titles that read raw keys for menus and text entry.
  if (app_id == 391540 || contains("undertale") ||
      app_id == 1671210 || contains("deltarune") ||
      app_id == 2231450 || contains("pizza tower") ||
      app_id == 460950 || contains("katana zero") ||
      app_id == 1147860 || contains("ufo 50") || contains("ufo50")) {
    return "default_input=pad2kbm\n"
           "frame_rate_cap=60\n"
           "resolution_scale=100\n";
  }

  // 1. Half-Life (AppID 70, GoldSrc)
  if (app_id == 70 || (contains("half-life") && !contains("half-life 2") && !contains("hl2")) || lower == "hl") {
    return "default_input=pad2kbm\n"
           "launch_args=\"-game valve -soft -condebug -novid -w 1280 -h 720\"\n";
  }

  // 2. Half-Life 2 (AppID 220, Source)
  if (app_id == 220 || contains("half-life 2") || contains("hl2")) {
    return "default_input=pad2kbm\n"
           "launch_args=\"-game hl2 -condebug -novid\"\n"
           "frame_rate_cap=0\n";
  }

  // 3. Portal (AppID 400, Source)
  if (app_id == 400 || contains("portal")) {
    return "default_input=pad2kbm\n"
           "launch_args=\"-game portal -condebug -novid\"\n";
  }

  // 4. Garry's Mod (AppID 4000, Source)
  if (app_id == 4000 || contains("garry's mod") || contains("gmod")) {
    return "default_input=pad2kbm\n"
           "launch_args=\"-condebug --single-process --no-sandbox\"\n";
  }

  // 5. Super Fancy Pants Adventure (AppID 668210, Adobe AIR)
  if (app_id == 668210 || contains("fancy pants") || contains("sfpa")) {
    return "default_input=controller\n"
           "frame_rate_cap=60\n";
  }

  // 6. 20XX (AppID 322110, Adobe AIR)
  if (app_id == 322110 || contains("20xx")) {
    return "default_input=controller\n"
           "frame_rate_cap=60\n";
  }

  // 7. Ghost of Tsushima (AppID 2215430, D3D12 modern port)
  if (app_id == 2215430 || contains("tsushima")) {
    return "launch_args=\"-nolauncher\"\n"
           "texture_quality=2\n"
           "memory_budget_mb=5120\n"
           "frame_rate_cap=30\n";
  }

  // 8. Marvel's Spider-Man Remastered (AppID 1817070, D3D12 modern port)
  if (app_id == 1817070 || contains("spider-man") || contains("spiderman")) {
    return "launch_args=\"-nolauncher\"\n"
           "memory_budget_mb=5120\n";
  }

  // 9. Fears to Fathom - Scratch Creek (AppID 4121170, Unity D3D12)
  if (app_id == 4121170 || contains("scratch creek")) {
    return "launch_args=\"-force-d3d12\"\n";
  }

  // 10. RV There Yet? (AppID 3949040, Unreal Engine)
  if (app_id == 3949040 || contains("rv there yet")) {
    return "launch_args=\"-dx11\"\n";
  }

  // 11. Cheese Rolling (AppID 3809440, Unity x64)
  if (app_id == 3809440 || contains("cheese rolling") || contains("cheeserolling")) {
    return "frame_rate_cap=60\n";
  }

  // 12. Lethal Company (AppID 1966720, Unity x64)
  if (app_id == 1966720 || contains("lethal company")) {
    return "frame_rate_cap=60\n";
  }

  // 13. R.E.P.O. (AppID 3241660, Unity x64)
  if (app_id == 3241660 || contains("repo") || contains("r.e.p.o.")) {
    return "frame_rate_cap=60\n";
  }

  // 14. Gang Beasts (AppID 285900, Unity x64)
  if (app_id == 285900 || contains("gang beasts")) {
    return "default_input=controller\n"
           "frame_rate_cap=60\n";
  }

  // 15. MECCHA CHAMELEON (AppID 4704690)
  if (app_id == 4704690 || contains("meccha chameleon")) {
    return "frame_rate_cap=0\n";
  }

  // 16. Factorio (AppID 427520, Custom Native D3D11)
  if (app_id == 427520 || contains("factorio")) {
    return "frame_rate_cap=60\n"
           "default_input=controller\n";
  }

  // 17. The Long Drive (AppID 1017180, Unity x64)
  if (app_id == 1017180 || contains("the long drive")) {
    return "texture_quality=2\n"
           "memory_budget_mb=4096\n";
  }

  // 18. Transience (AppID 2124100, Unity x64)
  if (app_id == 2124100 || contains("transience")) {
    return "texture_quality=2\n"
           "memory_budget_mb=4096\n";
  }

  // 19. Dead as Disco (AppID 3763830, Unity x64)
  if (app_id == 3763830 || contains("dead as disco")) {
    return "frame_rate_cap=60\n";
  }

  // 20. Muck (AppID 1625450, Unity x64)
  if (app_id == 1625450 || contains("muck")) {
    return "frame_rate_cap=60\n";
  }

  // 21. RACCOIN (Unity 6 IL2CPP)
  if (contains("raccoin")) {
    return "memory_budget_mb=4096\n"
           "os_build=19045\n"
           "frame_rate_cap=60\n";
  }

  // 22. Celeste (XNA / Mono)
  if (contains("celeste")) {
    return "fsb_decode=1\n"
           "default_input=controller\n";
  }

  // 23. Cuphead (Unity 5.6 D3D11)
  // TFX Phase 1 prototype candidate (provisional — no offline 30fps-locked D3D11
  // title in game-needs has measured GPU headroom; selected for verified D3D11
  // Tier S stability, simple 2D layered scene, anti-cheat=none). TFX stays off
  // by default; opt in via tiramisu.profile.ini: frame_rate_cap=30, tfx_upscale=1.
  if (contains("cuphead")) {
    return "default_input=kbm\n"
           "resolution_scale=100\n";
  }

  // 24. Ultra Pool
  if (contains("ultra pool")) {
    return "frame_rate_cap=60\n"
           "resolution_scale=100\n";
  }

  return "";
}

static uint32_t settings_read_appid(const std::string& game_dir) {
  if (game_dir.empty()) return 0;
  const std::string path = game_dir + k_sep + "steam_appid.txt";
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return 0;
  char buf[64];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  size_t start = 0;
  while (start < n && std::isspace(static_cast<unsigned char>(buf[start]))) ++start;
  size_t end = n;
  while (end > start && std::isspace(static_cast<unsigned char>(buf[end - 1]))) --end;
  if (start >= end || end - start > 10) return 0;
  uint64_t aid = 0;
  for (size_t i = start; i < end; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(buf[i]))) return 0;
    aid = aid * 10 + (buf[i] - '0');
  }
  if (aid == 480 || aid > UINT32_MAX) return 0;
  return static_cast<uint32_t>(aid);
}

static std::string compose_profile_ini(const std::string& game_dir,
                                       const std::string& user_profile_dir) {
  uint32_t app_id = 0;
  std::string folder_name;
  if (!game_dir.empty()) {
    app_id = settings_read_appid(game_dir);
    size_t last_sep = game_dir.find_last_of("/\\");
    if (last_sep != std::string::npos && last_sep + 1 < game_dir.size()) {
      folder_name = game_dir.substr(last_sep + 1);
    } else {
      folder_name = game_dir;
    }
  }

  std::string profile = settings_title_preset_ini(app_id, folder_name);
  if (!profile.empty() && profile.back() != '\n') profile += '\n';

  const auto game_prof = settings_read_user_profile(game_dir);
  if (!game_prof.empty()) {
    profile += game_prof;
    if (profile.back() != '\n') profile += '\n';
  }
  const auto game_json = settings_read_user_json_profile(game_dir);
  if (!game_json.empty()) {
    profile += game_json;
    if (profile.back() != '\n') profile += '\n';
  }
  if (!user_profile_dir.empty() && user_profile_dir != game_dir) {
    const auto user_prof = settings_read_user_profile(user_profile_dir);
    if (!user_prof.empty()) {
      profile += user_prof;
      if (profile.back() != '\n') profile += '\n';
    }
    const auto user_json = settings_read_user_json_profile(user_profile_dir);
    if (!user_json.empty()) {
      profile += user_json;
      if (profile.back() != '\n') profile += '\n';
    }
  }
  return profile;
}

int settings_load_profile(const std::string& game_dir, const std::string& user_profile_dir) {
  std::string profile = compose_profile_ini(game_dir, user_profile_dir);

  std::lock_guard<std::mutex> lock(g_mu);
  g_active_game_dir = game_dir;
  g_active_user_profile_dir = user_profile_dir;
  g_profile_ini = std::move(profile);
  g_env_ini = settings_environment_ini();
  return rebuild_live_settings();
}

void settings_reload_if_active_profile(const std::string& game_dir,
                                       const std::string& user_profile_dir) {
  std::string active_game, active_user;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    if ((!user_profile_dir.empty() && user_profile_dir == g_active_user_profile_dir) ||
        (!game_dir.empty() && game_dir == g_active_game_dir)) {
      active_game = g_active_game_dir;
      active_user = g_active_user_profile_dir;
    } else {
      return;
    }
  }
  std::string reloaded = compose_profile_ini(active_game, active_user);
  std::lock_guard<std::mutex> lock(g_mu);
  if (active_game == g_active_game_dir && active_user == g_active_user_profile_dir) {
    g_profile_ini = std::move(reloaded);
    g_env_ini = settings_environment_ini();
    rebuild_live_settings();
  }
}

host_settings settings_get_for_game(const std::string& game_dir,
                                    const std::string& user_profile_dir) {
  const std::string profile = compose_profile_ini(game_dir, user_profile_dir);
  std::lock_guard<std::mutex> lock(g_mu);
  host_settings s = g_base;
  if ((!user_profile_dir.empty() && user_profile_dir == g_active_user_profile_dir) ||
      (!game_dir.empty() && game_dir == g_active_game_dir)) {
    s.apply_ini(g_needs_ini);
  }
  s.apply_ini(profile);
  s.apply_ini(g_env_ini);
  return s;
}

bool settings_apply_game_dashboard(std::string_view input,
                                   const std::string& game_dir,
                                   const std::string& user_profile_dir) {
  if (user_profile_dir.empty()) return false;
  host_settings updated = settings_get_for_game(game_dir, user_profile_dir);
  if (!apply_dashboard_settings(input, updated)) return false;

  // Extract explicit keys from the JSON payload so per-game INI captures
  // overrides cleanly (including forcing a setting off when global is auto/on).
  std::vector<std::string> requested_keys;
  {
    std::string_view cur = input;
    if (take_json(cur, '{') && !take_json(cur, '}')) {
      do {
        std::string key;
        if (!read_json_string(cur, key) || !take_json(cur, ':')) break;
        requested_keys.push_back(key);
        skip_json_space(cur);
        if (!cur.empty() && cur.front() == '"') {
          std::string tmp;
          if (!read_json_string(cur, tmp)) break;
        } else {
          const auto tok = cur.substr(0, cur.find_first_of(" \t\r\n,}"));
          cur.remove_prefix(tok.size());
        }
      } while (take_json(cur, ','));
    }
  }
  if (requested_keys.empty()) return true;

  host_settings validated;
  validated.apply_ini(updated.to_ini());
  const std::string existing = settings_read_user_profile(user_profile_dir);
  std::vector<std::string> lines;
  {
    size_t pos = 0;
    while (pos < existing.size()) {
      size_t eol = existing.find('\n', pos);
      if (eol == std::string::npos) eol = existing.size();
      lines.push_back(existing.substr(pos, eol - pos));
      pos = eol + 1;
    }
  }

  auto format_key_value = [&](const std::string& key, std::string& out_val) -> bool {
    for (const auto& e : dashboard_flags) {
      if (key == e.key) { out_val = (validated.*e.member) ? "1" : "0"; return true; }
    }
    for (const auto& e : dashboard_numbers) {
      if (key == e.key) { out_val = std::to_string(validated.*e.member); return true; }
    }
    for (const auto& e : dashboard_text) {
      if (key == e.key) {
        if (!valid_ini_text(validated.*e.member)) return false;
        out_val = validated.*e.member;
        return true;
      }
    }
    return false;
  };

  for (const auto& key : requested_keys) {
    std::string val;
    if (!format_key_value(key, val)) continue;
    bool replaced = false;
    for (auto& ln : lines) {
      std::string t = trim(ln);
      if (t.empty() || t[0] == '#' || t[0] == ';') continue;
      const size_t eq = t.find('=');
      if (eq == std::string::npos) continue;
      if (trim(t.substr(0, eq)) == key) {
        ln = key + "=" + val;
        replaced = true;
        break;
      }
    }
    if (!replaced) lines.push_back(key + "=" + val);
  }

  std::string out_ini;
  for (const auto& ln : lines) {
    if (!ln.empty()) {
      out_ini += ln;
      out_ini += '\n';
    }
  }
  if (!settings_write_user_profile(user_profile_dir, out_ini)) return false;
  settings_reload_if_active_profile(game_dir, user_profile_dir);
  return true;
}

int settings_write_profile_stub(const std::string& dir,
                                const std::string& title) {
  std::lock_guard<std::mutex> lock(g_mu);
  const std::string path = profile_path(dir);
  if (FILE* exists = fopen(path.c_str(), "rb")) {
    fclose(exists);
    return 0;  // never clobber a title the user already tuned
  }
  make_dir(dir);  // parent usually exists; a failure shows up as the write below

  std::string text;
  text += "# Tiramisu per-title overrides — " + title + "\n";
  text += "# Applied on top of settings.ini for this title only. Missing keys\n";
  text += "# keep the global value, so this file can stay short.\n";

  const std::string preset = settings_title_preset_ini(0, title);
  if (!preset.empty()) {
    text += "\n# Verified optimal profile settings for this title:\n";
    text += preset;
    text += "\n# Additional optional overrides:\n";
    text += "# vsync=1\n";
    text += "# win11_personality=0\n";
  } else {
    text += "\n# Arguments passed to the game (beats the synthesizer's guesses).\n";
    text += "# launch_args=\n";
    text += "\n# Any settings.ini key works here, for example:\n";
    text += "# resolution_scale=100\n";
    text += "# frame_rate_cap=60\n";
    text += "# tfx_upscale=0\n";
    text += "# tfx_frame_gen=off\n";
    text += "# tfx_mode=auto\n";
    text += "# tfx_internal_width=1280\n";
    text += "# tfx_internal_height=720\n";
    text += "# tfx_sharpness=80\n";
    text += "# default_input=auto\n";
    text += "# input_deadzone=15\n";
    text += "# Controller remap for this title (defaults = no remap):\n";
    text += "# pad_remap=a=b,b=a  (buttons: a b x y lb rb ls rs start back\n";
    text += "#   dpad_up/down/left/right guide; target none disables)\n";
    text += "# pad_swap_sticks=0\n";
    text += "# pad_invert_ly=0\n";
    text += "# pad_invert_ry=0\n";
    text += "# pad_swap_triggers=0\n";
    text += "# pad_trigger_threshold=0\n";
    text += "# pad_deadzone=0\n";
    text += "# pad_sensitivity=100\n";
    text += "# audio_buffer_ms=20\n";
    text += "# vsync=1\n";
    text += "# win11_personality=0\n";
  }
  return write_ini_atomic(path, text) ? 1 : -1;
}

std::string dashboard_settings_json(const host_settings& settings) {
  std::string json = "{";
  auto add = [&](const char* key, const std::string& encoded) {
    if (json.size() > 1) json += ',';
    json += '"';
    json += key;
    json += "\":";
    json += encoded;
  };
  for (const auto& entry : dashboard_flags)
    add(entry.key, settings.*entry.member ? "true" : "false");
  for (const auto& entry : dashboard_numbers)
    add(entry.key, std::to_string(settings.*entry.member));
  for (const auto& entry : dashboard_text)
    add(entry.key, quote_dashboard_string(settings.*entry.member));
  return json + '}';
}

bool apply_dashboard_settings(std::string_view input, host_settings& settings) {
  if (!take_json(input, '{')) return false;
  host_settings updated = settings;
  if (!take_json(input, '}')) {
    do {
      std::string key;
      if (!read_json_string(input, key) || !take_json(input, ':')) return false;
      skip_json_space(input);
      if (input.empty()) return false;
      if (input.front() == '"') {
        std::string text;
        if (!read_json_string(input, text)) return false;
        if (key == "tfx_frame_gen") {
          std::string norm;
          if (!normalize_tfx_frame_gen(text, norm)) return false;
          text = norm;
        }
        if (assign_dashboard_value(updated, key, text, dashboard_text) &&
            !valid_ini_text(text)) return false;
        if (key == "theme_preset") {
          for (int k = 0; k < trt_theme_count(); ++k) {
            if (text == trt_theme_at(k).name) { updated.theme_preset = k; break; }
          }
        } else if (key == "title_background") {
          if (text == "Off") updated.title_background = 0;
          else if (text == "Banner") updated.title_background = 1;
          else if (text == "Full screen") updated.title_background = 2;
          else return false;
        } else if (key == "bg_style") {
          static const char* const k_bg_names[] = {
              "Waves", "Gradient", "Solid", "Aurora",
              "Starfield", "Particles", "Plasma", "Neon Grid", "Custom wallpaper"};
          for (int k = 0; k < int(std::size(k_bg_names)); ++k) {
            if (text == k_bg_names[k]) { updated.bg_style = k; break; }
          }
        }
      } else {
        const auto token = input.substr(0, input.find_first_of(" \t\r\n,}"));
        if (key == "record_bitrate_bps") {
          // A bitrate in bps runs past the generic dashboard int clamp
          // (100000), so it is parsed and validated on its own path: 12 Mbps
          // from the web UI must stay 12 Mbps, not become 100 kbps.
          const long long bps =
              strtoll(std::string(token).c_str(), nullptr, 10);
          updated.record_bitrate_bps =
              clampi(bps < 1000000 ? 1000000 : bps > 50000000 ? 50000000
                                                             : (int)bps,
                     1000000, 50000000);
          // input is advanced by the shared remove_prefix below.
        } else if (token == "true" || token == "false") {
          assign_dashboard_value(updated, key, token == "true", dashboard_flags);
        } else if (token != "null") {
          int number;
          bool integer;
          if (!read_dashboard_number(token, number, integer)) return false;
          if (integer) assign_dashboard_value(updated, key, number, dashboard_numbers);
        }
        input.remove_prefix(token.size());
      }
    } while (take_json(input, ','));
    if (!take_json(input, '}')) return false;
  }
  skip_json_space(input);
  if (!input.empty()) return false;
  updated.art_dim = clampi(updated.art_dim, 0, 65);
  updated.sound_pack = clampi(updated.sound_pack, 0, 2);
  updated.title_background = clampi(updated.title_background, 0, 2);
  settings = std::move(updated);
  return true;
}

bool settings_store(const host_settings& s, const std::string& local_state) {
  std::lock_guard<std::mutex> lock(g_mu);
  // Persist the same bounded values a reload would produce. One validation
  // path covers settings entered in the TV UI, web UI, and INI file.
  for (const auto* text : {&s.default_input, &s.launch_args, &s.required_services, &s.network_games_root, &s.pad_remap})
    if (!valid_ini_text(*text)) return false;
  host_settings c;
  c.apply_ini(s.to_ini());
  if (!write_ini_atomic(local_state + k_sep + "settings.ini", c.to_ini()))
    return false;
  g_base = std::move(c);
  rebuild_live_settings();
  return true;
}

host_settings settings_get() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live;  // by value: callers must not race a concurrent settings_store
}

// ---- bridge-facing getters (lock-free snapshot of the ints that matter) ----
void trt_settings_os(int* major, int* minor, int* build) {
  std::lock_guard<std::mutex> lk(g_mu);
  int mj = g_live.os_major, mn = g_live.os_minor, bd = g_live.os_build;
  if (g_live.win11_personality && bd < 22000) bd = 22000;
  if (major) *major = mj;
  if (minor) *minor = mn;
  if (build) *build = bd;
}

bool trt_settings_write_watch() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.write_watch;
}

bool trt_settings_pad_vibration() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.pad_vibration;
}

bool trt_settings_show_fps() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.show_fps;
}

bool trt_settings_show_sysinfo() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.show_sysinfo;
}

bool trt_settings_quick_menu_enabled() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.quick_menu_enabled;
}

// Weak-linked wrapper consumed by bridge_vulkan's shader cache
// (bridge_vulkan.cpp calls this through a weak symbol; offline test binaries
// without this file resolve it to null and keep the cache enabled).
std::string trt_settings_gl_backend() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.gl_backend;
}
std::string trt_settings_vk_backend() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.vk_backend;
}
extern "C" int trt_settings_gl_backend_mode() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_live.gl_backend == "mesa") return 1;
  if (g_live.gl_backend == "auto") return 2;
  return 0;
}
extern "C" int trt_settings_vk_backend_mode() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_live.vk_backend == "mesa") return 1;
  if (g_live.vk_backend == "auto") return 2;
  return 0;
}

extern "C" int trt_settings_shader_cache_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.shader_cache ? 1 : 0;
}

// Consumed by bridge_vulkan through a weak symbol (same pattern as the int
// getter above): the bridge finds out where the persistent cache lives, and
// an offline test binary without this file simply gets no disk cache.
extern "C" const char* trt_settings_shader_cache_dir() {
  return g_shader_cache_dir.c_str();
}

// Texture quality tier, C linkage because bridge_d3d12 takes it as a weak
// symbol: an offline test binary without this file gets the default tier and
// therefore full quality, so descriptor assertions stay exact.
extern "C" int trt_settings_texture_quality_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.texture_quality;
}

bool trt_settings_tfx_upscale() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_upscale;
}

std::string trt_settings_tfx_mode() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_mode;
}

std::string trt_settings_tfx_frame_gen() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_frame_gen;
}

int trt_settings_tfx_internal_width() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_internal_width;
}

int trt_settings_tfx_internal_height() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_internal_height;
}

int trt_settings_tfx_sharpness() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_sharpness;
}

extern "C" int trt_settings_tfx_upscale_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_upscale ? 1 : 0;
}

extern "C" int trt_settings_tfx_mode_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return tfx_mode_code(g_live.tfx_mode);
}

extern "C" int trt_settings_tfx_internal_width_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_internal_width;
}

extern "C" int trt_settings_tfx_internal_height_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_internal_height;
}

extern "C" int trt_settings_tfx_sharpness_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_sharpness;
}

extern "C" int trt_settings_tfx_disable_depth_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_disable_depth ? 1 : 0;
}

extern "C" int trt_settings_tfx_disable_hud_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_disable_hud ? 1 : 0;
}

extern "C" int trt_settings_tfx_disable_camera_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.tfx_disable_camera ? 1 : 0;
}

extern "C" int trt_settings_tfx_frame_gen_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return tfx_frame_gen_code(g_live.tfx_frame_gen);
}

extern "C" int trt_settings_tfx_profile_fg_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return (!g_safe_mode && g_needs_tfx_fg_enabled) ? 1 : 0;
}

extern "C" int trt_settings_tfx_profile_depth_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_needs_tfx_fg_depth_code;
}

extern "C" const char* trt_settings_tfx_profile_reason_str() {
  std::lock_guard<std::mutex> lk(g_mu);
  static thread_local std::string buf;
  buf = g_needs_tfx_fg_reason;
  return buf.c_str();
}

// ---- TFX hotkeys (F6 / Shift+F6 / F7): change one knob, write it back ----
// The cycle orders come from tfx_next_mode / tfx_next_frame_gen in
// tfx_hotkey.h, so the order the toast promises and the order settings.ini
// records cannot drift apart; these functions persist whatever they return.
// settings.cpp is also linked standalone by the offline settings tests,
// which have no logger, so a failed write is reported through a sink the
// host registers instead of a direct log_line call.
static void (*g_log_sink)(const char*) = nullptr;

void settings_set_log_sink(void (*sink)(const char*)) {
  std::lock_guard<std::mutex> lock(g_mu);
  g_log_sink = sink;
}

// Report without holding g_mu: the sink logs on its own lock and may read
// settings back, and a save error must never be able to deadlock the key
// handler that produced it.
static void settings_report_failure(const char* message) {
  void (*sink)(const char*) = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    sink = g_log_sink;
  }
  if (sink) sink(message);
}

// Write the globals back to <LocalState>\settings.ini. The caller must not
// hold g_mu: settings_local_state() and settings_store() both take it.
// Returns false when there is no LocalState yet or the write failed — the
// caller has already changed the live value, which is the point: a save
// error costs a re-press, never the change itself.
static bool persist_global_settings() {
  const std::string dir = settings_local_state();
  if (dir.empty()) return false;
  return settings_store(settings_get_global(), dir);
}

bool trt_settings_toggle_tfx_upscale() {
  bool on;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    on = !g_live.tfx_upscale;
    g_live.tfx_upscale = on;  // live first: the next presented frame reads it
    g_base.tfx_upscale = on;  // ... and base, so the next session keeps it
  }
  if (!persist_global_settings()) {
    settings_report_failure(
        "settings: could not persist tfx_upscale (kept for this session)");
  }
  return on;
}

std::string trt_settings_cycle_tfx_mode() {
  std::string mode;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    mode = tfx_next_mode(g_live.tfx_mode);
    g_live.tfx_mode = mode;
    g_base.tfx_mode = mode;
  }
  if (!persist_global_settings()) {
    settings_report_failure(
        "settings: could not persist tfx_mode (kept for this session)");
  }
  return mode;
}

std::string trt_settings_cycle_tfx_frame_gen() {
  std::string mode;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    mode = tfx_next_frame_gen(g_live.tfx_frame_gen);
    g_live.tfx_frame_gen = mode;
    g_base.tfx_frame_gen = mode;
  }
  if (!persist_global_settings()) {
    settings_report_failure(
        "settings: could not persist tfx_frame_gen (kept for this session)");
  }
  return mode;
}

extern "C" int trt_settings_frame_rate_cap_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.frame_rate_cap;
}

extern "C" int trt_settings_vsync_int() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.vsync ? 1 : 0;
}

int trt_settings_resolution_scale() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.resolution_scale;
}

int trt_settings_frame_rate_cap() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.frame_rate_cap;
}

int trt_settings_memory_budget_mb() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.memory_budget_mb;
}

int trt_settings_deferred_vmem_threshold_mb() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.deferred_vmem_threshold_mb;
}

bool trt_settings_fsb_decode() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.fsb_decode;
}

bool trt_settings_crash_report() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.crash_report;
}

bool trt_settings_vsync() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.vsync;
}

bool trt_settings_shader_cache() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.shader_cache;
}

int trt_settings_audio_buffer_ms() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.audio_buffer_ms;
}

int trt_settings_input_deadzone() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.input_deadzone;
}

trt_pad_remap_cfg trt_settings_pad_remap() {
  std::lock_guard<std::mutex> lk(g_mu);
  // Built per call from the live (profile-merged) values; the button-map
  // parse is a short string scan and pad polls already take this mutex
  // for the deadzone/vibration getters. Clamps repeat apply_ini's so a
  // dashboard write that bypassed the INI round-trip cannot poison it.
  trt_pad_remap_cfg cfg = trt_pad_remap_identity();
  trt_pad_remap_parse_buttons(g_live.pad_remap.c_str(), cfg);
  cfg.swap_sticks = g_live.pad_swap_sticks;
  cfg.swap_triggers = g_live.pad_swap_triggers;
  cfg.invert_lx = g_live.pad_invert_lx;
  cfg.invert_ly = g_live.pad_invert_ly;
  cfg.invert_rx = g_live.pad_invert_rx;
  cfg.invert_ry = g_live.pad_invert_ry;
  cfg.trigger_threshold = clampi(g_live.pad_trigger_threshold, 0, 254);
  cfg.deadzone_pct = clampi(g_live.pad_deadzone, 0, 50);
  cfg.sensitivity_pct = clampi(g_live.pad_sensitivity, 10, 200);
  return cfg;
}

int trt_settings_texture_quality() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.texture_quality;
}

std::string trt_settings_mod_profile() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.mod_profile;
}

std::string trt_settings_mod_path() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.mod_path;
}

bool trt_settings_mods_enabled() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.mods_enabled;
}

int trt_settings_theme_preset() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.theme_preset;
}

int trt_settings_bg_style() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.bg_style;
}

int trt_settings_bg_brightness() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.bg_brightness;
}

dashboard_preferences dashboard_preferences_get() {
  std::lock_guard<std::mutex> lk(g_mu);
  return {g_base.art_drift && g_base.bg_motion, g_base.art_accent, g_base.idle_gallery,
          g_base.nav_haptics && g_base.pad_vibration, g_base.art_dim, g_base.sound_pack,
          g_live.theme_preset, g_live.bg_style, g_live.bg_brightness, g_live.title_background,
          g_live.bg_motion, g_base.menu_volume, g_base.idle_seconds, g_base.clock_24h, g_base.show_qr};
}

int trt_settings_title_background() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.title_background;
}

bool trt_settings_bg_motion() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_live.bg_motion;
}

namespace {
const trt_theme_def k_themes[] = {
    {"Champagne",
     {0.875f, 0.812f, 0.788f},
     {0.788f, 0.710f, 0.682f},
     {0.905f, 0.855f, 0.835f},
     {0.796f, 0.725f, 0.702f},
     {0.110f, 0.118f, 0.149f},
     {0.165f, 0.176f, 0.220f},
     {1.00f, 0.97f, 0.94f}},
    {"Azure",
     {0.42f, 0.70f, 0.96f},
     {0.24f, 0.48f, 0.84f},
     {0.66f, 0.81f, 1.00f},
     {0.36f, 0.58f, 0.90f},
     {0.075f, 0.105f, 0.160f},
     {0.115f, 0.155f, 0.225f},
     {0.45f, 0.65f, 1.00f}},
    {"Crimson",
     {0.95f, 0.43f, 0.43f},
     {0.84f, 0.24f, 0.24f},
     {1.00f, 0.70f, 0.65f},
     {0.90f, 0.36f, 0.36f},
     {0.160f, 0.095f, 0.105f},
     {0.215f, 0.130f, 0.140f},
     {1.00f, 0.42f, 0.42f}},
    {"Emerald",
     {0.37f, 0.84f, 0.60f},
     {0.20f, 0.70f, 0.42f},
     {0.72f, 0.95f, 0.82f},
     {0.34f, 0.80f, 0.54f},
     {0.080f, 0.140f, 0.110f},
     {0.120f, 0.195f, 0.155f},
     {0.40f, 0.95f, 0.60f}},
    {"Ultraviolet",
     {0.69f, 0.55f, 1.00f},
     {0.55f, 0.36f, 0.96f},
     {0.86f, 0.80f, 1.00f},
     {0.65f, 0.47f, 1.00f},
     {0.125f, 0.100f, 0.175f},
     {0.175f, 0.145f, 0.235f},
     {0.68f, 0.50f, 1.00f}},
    {"Sunset",
     {1.00f, 0.69f, 0.23f},
     {1.00f, 0.47f, 0.28f},
     {1.00f, 0.85f, 0.63f},
     {1.00f, 0.54f, 0.36f},
     {0.160f, 0.115f, 0.085f},
     {0.215f, 0.155f, 0.115f},
     {1.00f, 0.62f, 0.35f}},
    {"Sakura",
     {1.00f, 0.62f, 0.78f},
     {0.94f, 0.42f, 0.66f},
     {1.00f, 0.83f, 0.90f},
     {1.00f, 0.56f, 0.75f},
     {0.160f, 0.105f, 0.135f},
     {0.210f, 0.145f, 0.180f},
     {1.00f, 0.60f, 0.78f}},
    {"Ghost",
     {0.95f, 0.95f, 0.96f},
     {0.79f, 0.79f, 0.82f},
     {1.00f, 1.00f, 1.00f},
     {0.85f, 0.85f, 0.87f},
     {0.125f, 0.125f, 0.135f},
     {0.175f, 0.175f, 0.185f},
     {0.92f, 0.92f, 0.95f}},
    {"Graphite",
     {0.843f, 0.925f, 0.659f},
     {0.704f, 0.797f, 0.541f},
     {0.898f, 0.961f, 0.784f},
     {0.743f, 0.849f, 0.585f},
     {0.110f, 0.125f, 0.102f},
     {0.141f, 0.161f, 0.137f},
     {0.843f, 0.925f, 0.659f}},
    {"Christmas",
     {1.000f, 0.826f, 0.492f},
     {0.980f, 0.326f, 0.334f},
     {1.000f, 0.930f, 0.805f},
     {0.786f, 0.530f, 0.212f},
     {0.073f, 0.158f, 0.285f},
     {0.119f, 0.225f, 0.382f},
     {0.330f, 0.720f, 0.780f}},
    {"Halloween", {.98f,.65f,.29f}, {.76f,.43f,.93f}, {.99f,.77f,.52f}, {.54f,.26f,.16f},
     {.13f,.08f,.19f}, {.24f,.13f,.28f}, {.92f,.48f,.24f}},
    {"Midnight", {.67f,.79f,.99f}, {.56f,.68f,.96f}, {.81f,.90f,1.f}, {.27f,.35f,.59f},
     {.065f,.085f,.14f}, {.13f,.18f,.29f}, {.31f,.39f,.77f}},
    {"Northern Lights", {.52f,.92f,.78f}, {.60f,.66f,.98f}, {.66f,1.f,.88f}, {.16f,.50f,.47f},
     {.06f,.13f,.16f}, {.10f,.24f,.23f}, {.28f,.85f,.61f}},
};
} // namespace

int trt_theme_count() {
  return static_cast<int>(sizeof(k_themes) / sizeof(k_themes[0]));
}

const trt_theme_def& trt_theme_at(int preset) {
  return k_themes[clampi(preset, 0, trt_theme_count() - 1)];
}

} // namespace longan

// ---- C-linkage bridge surface --------------------------------------------
// The trt bridge layer resolves its settings hooks as weak `extern "C"`
// symbols (declared that way in bridge_sys.cpp, bridge_kernel32.cpp,
// input.cpp, bridge_msvcrt.cpp and bridge_wasapi.cpp). The getters above live
// in namespace longan, so they have C++ linkage: the linker never matched the
// bridges' C-linkage declarations, every one of those hooks stayed null, and
// the knob silently reported its built-in default instead of the value the
// user set. These forwarders provide the exact symbols the bridges ask for.
//
// Keep the signatures byte-identical to the bridge declarations; the linkage
// test (tests/test_settings_linkage.cpp) fails to link if one goes missing.
extern "C" {
void trt_settings_os(int* major, int* minor, int* build) {
  longan::trt_settings_os(major, minor, build);
}
bool trt_settings_write_watch() { return longan::trt_settings_write_watch(); }
bool trt_settings_pad_vibration() {
  return longan::trt_settings_pad_vibration();
}
int trt_settings_input_deadzone(void) {
  return longan::trt_settings_input_deadzone();
}
int trt_settings_pad_remap_cfg(trt_pad_remap_cfg* out) {
  if (!out) return 0;
  *out = longan::trt_settings_pad_remap();
  return 1;
}
int trt_settings_memory_budget_mb(void) {
  return longan::trt_settings_memory_budget_mb();
}
int trt_settings_deferred_vmem_threshold_mb(void) {
  return longan::trt_settings_deferred_vmem_threshold_mb();
}
int trt_settings_audio_buffer_ms() {
  return longan::trt_settings_audio_buffer_ms();
}
}  // extern "C"
