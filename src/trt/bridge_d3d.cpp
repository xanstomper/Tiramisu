// tiramisu/src/trt/bridge_d3d.cpp
// The D3D11/DXGI bridge (see bridge_d3d.h).
//
// Only two things need shimming:
//   1. D3D11CreateDevice / D3D11CreateDeviceAndSwapChain: the guest must
//      get the HOST's device and context, otherwise its resources live in
//      a device that cannot touch the host's swapchain.
//   2. CreateDXGIFactory*: the guest's factory must hand out the HOST's
//      swapchain, because the guest's window is a fake HWND and the
//      console has no real window for a flip swapchain.
//
// The factory shim is a COM object: the guest calls it through the
// standard vtable, so the vtable layout has to match IDXGIFactory2
// exactly (IUnknown + IDXGIObject + IDXGIFactory + IDXGIFactory1 +
// IDXGIFactory2 = 25 slots).
#include "bridge_d3d.h"
#include "bridge_d3d12.h"
#include "bridge_esram.h"
#include "tfx_policy.h"
#include "input.h"
#include "thunk.h"

#if defined(_WIN32)
#  include <d3d11_1.h>
#  include <dxgi1_3.h>
#endif

#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

extern "C" int trt_user32_client_size(void* hwnd, i32* width, i32* height);
extern "C" int TRT_STDCALL trt_SetWindowPos(void* hwnd, void* after, i32 x, i32 y,
                                             i32 width, i32 height, u32 flags);
extern "C" void** trt_enter_native_tls(void);
extern "C" void trt_leave_native_tls(void** saved_guest);
extern "C" void trt_telemetry_gfx_error(const char* err) __attribute__((weak));
extern "C" void trt_telemetry_progress(const char* name) __attribute__((weak));
#if defined(__clang__) || defined(__GNUC__)
extern "C" int trt_settings_tfx_upscale_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_mode_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_internal_width_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_internal_height_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_sharpness_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_disable_depth_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_disable_hud_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_disable_camera_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_frame_gen_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_profile_fg_int(void) __attribute__((weak));
extern "C" int trt_settings_tfx_profile_depth_int(void) __attribute__((weak));
extern "C" const char* trt_settings_tfx_profile_reason_str(void) __attribute__((weak));
extern "C" int trt_settings_frame_rate_cap_int(void) __attribute__((weak));
extern "C" int trt_settings_vsync_int(void) __attribute__((weak));
#endif
extern "C" {
const void* volatile g_trt_inflight_shader_ptr = nullptr;
size_t volatile g_trt_inflight_shader_len = 0;
const char* volatile g_trt_inflight_shader_kind = nullptr;
u32 volatile g_trt_inflight_shader_seq = 0;
}

namespace {

trt_gpu_hooks g_hooks;

void* retain_com_object(void* object) {
  if (object) {
    const auto vtable = *static_cast<const void***>(object);
    using add_ref = u32 (TRT_GUEST_ABI *)(void*);
    if (vtable && vtable[1]) reinterpret_cast<add_ref>(const_cast<void*>(vtable[1]))(object);
  }
  return object;
}

constexpr int TRT_E_NOTIMPL = 0x80004001;  // E_NOTIMPL
constexpr int TRT_E_NOINTERFACE = 0x80004002;
constexpr int TRT_E_INVALIDARG = 0x80070057;  // E_INVALIDARG (TRT_-prefixed: never a Win32 macro name)

// Windows semantics: D3D11CreateDevice walks pFeatureLevels IN ORDER and
// returns the FIRST level the device actually supports. We mirror that with
// the host's real capability (g_hooks.feature_level). Constants are TRT_-
// prefixed (never D3D_FEATURE_LEVEL_*: winnt.h/wingdi.h macro collisions are
// invisible to the offline gate).
constexpr u32 TRT_FL_9_1 = 0x9100;
constexpr u32 TRT_FL_9_2 = 0x9200;
constexpr u32 TRT_FL_9_3 = 0x9300;
constexpr u32 TRT_FL_10_0 = 0xa000;
constexpr u32 TRT_FL_10_1 = 0xa100;
constexpr u32 TRT_FL_11_0 = 0xb000;
constexpr u32 TRT_FL_11_1 = 0xb100;
constexpr u32 TRT_FL_12_0 = 0xc000;
constexpr u32 TRT_FL_12_1 = 0xc100;

// Apply the feature-level contract against the host's real level.
// Returns S_OK and writes the negotiated level, or E_INVALIDARG when the
// guest's minimum cannot be met (a modern engine booting past the console's
// GPU fails visibly, never silently at a lower level).
static int trt_apply_fl_contract(const void* feature_levels, u32 count,
                                 u32* out_level) {
  const u32 host_max = g_hooks.feature_level;
  if (feature_levels && count) {
    const u32* levels = (const u32*)feature_levels;
    for (u32 i = 0; i < count; ++i) {
      const u32 requested = levels[i];
      // Only the SDK's defined levels are contract-legal; anything else is
      // an invalid request (Windows validates the array the same way).
      const bool known = requested == TRT_FL_9_1 || requested == TRT_FL_9_2 ||
                         requested == TRT_FL_9_3 || requested == TRT_FL_10_0 ||
                         requested == TRT_FL_10_1 || requested == TRT_FL_11_0 ||
                         requested == TRT_FL_11_1 || requested == TRT_FL_12_0 ||
                         requested == TRT_FL_12_1;
      if (!known) return TRT_E_INVALIDARG;
      if (requested <= host_max) {
        if (out_level) *out_level = requested;
        char line[192];
        snprintf(line, sizeof(line),
                 "d3d: FL contract -> 0x%04X (requested %u levels)", requested,
                 count);
        trt_core_log(line);
        return 0;  // S_OK
      }
      char line[192];
      snprintf(line, sizeof(line),
               "d3d: guest requests FL 0x%04X, host max 0x%04X - skipped",
               requested, host_max);
      trt_core_log(line);
    }
    // every requested level is above the host's capability
    if (out_level) *out_level = 0;
    char line[224];
    snprintf(line, sizeof(line),
             "d3d: guest minimum FL 0x%04X unmet (host max 0x%04X) -> "
             "E_INVALIDARG (modern engine needs newer GPU than console "
             "provides)",
             levels[0], host_max);
    trt_core_log(line);
    return TRT_E_INVALIDARG;
  }
  // pFeatureLevels == NULL: Windows semantics are "give me the best you have"
  if (out_level) *out_level = host_max;
  return 0;  // S_OK
}

// ---------------------------------------------------------------------------
// the fake swapchain: proxies IDXGISwapChain{,1} to the host CoreWindow
// swapchain while shielding guest games from desktop-only calls that fail on
// UWP CoreWindow (SetFullscreenState, ResizeTarget, ALLOW_TEARING, ResizeBuffers
// while host holds a reference, Release dropping refcount to 0).
// ---------------------------------------------------------------------------
bool g_sc_is_d3d12 = false;
u32 g_sc_backbuf_idx = 0;
u32 g_sc_buf_count = 2;
u32 g_sc_width = 1280;
u32 g_sc_height = 720;
u32 g_sc_colorspace = 0;
std::atomic<bool> g_sc_presented{false};

// These counters describe the current launch and carry no game data.
std::atomic<u32> g_output_mode_changes_logged{0};
std::atomic<u32> g_d3d11_devices{0}, g_d3d11_swapchains{0}, g_d3d11_buffers{0};
std::atomic<u32> g_d3d11_presents{0}, g_d3d11_visible_presents{0};
std::atomic<int> g_d3d11_last_present{0};
std::atomic<u32> g_d3d11_swap_effect{3}, g_d3d11_buffer_count{2};
std::atomic<u32> g_d3d11_stable_backbuffer{0};
std::atomic<u32> g_d3d11_sample_count{1}, g_d3d11_sample_quality{0};

struct swapchain_sampling {
  u32 count = 1;
  u32 quality = 0;
};
u32 g_d3d11_guest_format = 0;
std::atomic<u32> g_d3d11_width{0}, g_d3d11_height{0};
void* g_d3d11_hwnd = nullptr;
std::mutex g_resize_stats_mutex;
trt_gpu_resize_stats g_resize_stats{};
std::mutex g_tfx_mu;
std::atomic<bool> g_tfx_override_set{false};
trt_tfx_config g_tfx_override{};
trt_tfx_stats g_tfx_stats{};
// Live stream counters, published by the host encoder (record_encoder.cpp).
// The HTTP layer reads a snapshot; a failed encoder leaves error non-empty so
// /api/render-status can say why the stream is down.
trt_record_stats g_record_stats{};
std::mutex g_record_stats_mu;
std::atomic<u64> g_tfx_allocated_bytes{0};
std::atomic<bool> g_fg_has_prev{false};
std::atomic<bool> g_tfx_track_active{false};
std::atomic<bool> g_tfx_hud_disabled{false};
bool g_tfx_camera_reported = false;
int g_tfx_camera_log_state = 0;  // 0=unlogged, 1=active, 2=fallback
std::mutex g_guest_pacer_mu;
std::chrono::steady_clock::time_point g_guest_pacer_anchor{};
int g_guest_pacer_cap = 0;
trt_tfx_pacer_state g_tfx_pacer{};
trt_tfx_adaptive_state g_tfx_adaptive{};
float g_tfx_reported_fg_ms = 0.0f;
float g_tfx_reported_gpu_ms = 0.0f;
bool g_tfx_forced_headroom_active = false;
float g_tfx_forced_headroom_ms = 0.0f;
i64 g_tfx_adaptive_cooldown_ns = TRT_TFX_ADAPTIVE_COOLDOWN_NS;
int g_tfx_adaptive_log_state = 0;  // 0=init, 1=active, 2=disabled

struct tfx_tex2d_info {
  u32 width = 0;
  u32 height = 0;
  u32 format = 0;
  u32 bind_flags = 0;
  u32 sample_count = 1;
};

struct tfx_dsv_info {
  void* resource = nullptr;
  u32 width = 0;
  u32 height = 0;
  u32 dsv_format = 0;
  u32 tex_format = 0;
  u32 bind_flags = 0;
  u32 sample_count = 1;
};

struct tfx_rtv_info {
  void* resource = nullptr;
  u32 width = 0;
  u32 height = 0;
  u32 format = 0;
};

struct tfx_dss_info {
  bool depth_enable = true;
  bool depth_write = true;
  u32 depth_func = 2u;  // D3D11_COMPARISON_LESS
};

struct tfx_frame_dsv_candidate {
  void* dsv = nullptr;
  void* resource = nullptr;
  u32 width = 0;
  u32 height = 0;
  u32 dsv_format = 0;
  u32 tex_format = 0;
  u32 bind_flags = 0;
  u32 color_draws = 0;
  u32 total_draws = 0;
  u32 reversed_z_votes = 0;
  u32 std_z_votes = 0;
  bool has_clear = false;
  float clear_depth = 1.0f;
};

struct tfx_frame_snapshot {
  void* depth_resource = nullptr;
  u32 depth_is_dsv = 0;
  u32 depth_width = 0;
  u32 depth_height = 0;
  u32 depth_format = 0;
  u32 depth_enabled = 0;
  u32 depth_identified = 0;
  u32 depth_fallback_flow_only = 0;
  u32 depth_draws = 0;
  u32 depth_inverted = 0;
  char depth_binding[48] = "none";
  u32 hud_enabled = 0;
  u32 hud_detected = 0;
  u32 hud_draws = 0;
  u32 hud_nearest = 0;
  u32 hud_rect_count = 0;
  trt_tfx_rect hud_rects[TRT_TFX_MAX_HUD_RECTS] = {};
  u32 hud_pre_captured = 0;
  u32 camera_enabled = 0;
};

struct tfx_draw_tracker_state {
  std::unordered_map<void*, tfx_tex2d_info> textures;
  std::unordered_map<void*, tfx_dsv_info> dsvs;
  std::unordered_map<void*, tfx_rtv_info> rtvs;
  std::unordered_map<void*, tfx_dss_info> dss;
  std::unordered_map<void*, bool> blends;
  std::unordered_map<void*, bool> rasterizers;

  void* curr_rtvs[8] = {};
  u32 curr_num_rtvs = 0;
  void* curr_dsv = nullptr;
  void* curr_dss = nullptr;
  void* curr_blend = nullptr;
  void* curr_rs = nullptr;
  u32 curr_topology = 4u;  // D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
  bool curr_has_viewport = false;
  i32 vp_x = 0, vp_y = 0, vp_w = 0, vp_h = 0;
  bool curr_has_scissor = false;
  i32 sc_l = 0, sc_t = 0, sc_r = 0, sc_b = 0;

  u32 frame_draw_seq = 0;
  u32 last_depth_tested_draw_seq = 0;
  std::vector<tfx_frame_dsv_candidate> dsv_candidates;
  u32 hud_draws = 0;
  u32 hud_rect_count = 0;
  trt_tfx_rect hud_rects[TRT_TFX_MAX_HUD_RECTS] = {};
  bool hud_pre_captured = false;

  void* logged_depth_res = nullptr;
  u32 logged_depth_fmt = 0;
  u32 logged_depth_w = 0;
  u32 logged_depth_h = 0;
  bool logged_depth_fallback = false;
  bool logged_hud_active = false;
  bool logged_camera_disabled = false;
};

std::mutex g_tfx_track_mu;
tfx_draw_tracker_state g_tfx_track;

inline bool tfx_tracking_needed() {
  if (g_tfx_track_active.load(std::memory_order_relaxed)) return true;
  if (g_tfx_override_set.load(std::memory_order_acquire)) return false;
#if defined(__clang__) || defined(__GNUC__)
  if (trt_settings_tfx_upscale_int && trt_settings_tfx_upscale_int() != 0) return true;
  if (trt_settings_tfx_frame_gen_int) {
    const int fg = trt_settings_tfx_frame_gen_int();
    if (fg == 2) return true;
    if (fg == 1 && trt_settings_tfx_profile_fg_int && trt_settings_tfx_profile_fg_int() != 0)
      return true;
  }
#endif
  return false;
}

inline bool tfx_hud_capture_allowed() {
  if (g_tfx_hud_disabled.load(std::memory_order_relaxed)) return false;
  if (g_tfx_override_set.load(std::memory_order_acquire)) return true;
#if defined(__clang__) || defined(__GNUC__)
  if (trt_settings_tfx_disable_hud_int && trt_settings_tfx_disable_hud_int() != 0) return false;
#endif
  return true;
}

void tfx_reset_frame_tracking_locked() {
  g_tfx_track.frame_draw_seq = 0;
  g_tfx_track.last_depth_tested_draw_seq = 0;
  g_tfx_track.dsv_candidates.clear();
  g_tfx_track.hud_draws = 0;
  g_tfx_track.hud_rect_count = 0;
  memset(g_tfx_track.hud_rects, 0, sizeof(g_tfx_track.hud_rects));
  g_tfx_track.hud_pre_captured = false;
}

void tfx_reset_frame_and_log_state() {
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  g_tfx_track.logged_depth_res = nullptr;
  g_tfx_track.logged_depth_fmt = 0;
  g_tfx_track.logged_depth_w = 0;
  g_tfx_track.logged_depth_h = 0;
  g_tfx_track.logged_depth_fallback = false;
  g_tfx_track.logged_hud_active = false;
  g_tfx_track.logged_camera_disabled = false;
  tfx_reset_frame_tracking_locked();
}

void tfx_reset_all_tracking() {
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  g_tfx_track.textures.clear();
  g_tfx_track.dsvs.clear();
  g_tfx_track.rtvs.clear();
  g_tfx_track.dss.clear();
  g_tfx_track.blends.clear();
  g_tfx_track.rasterizers.clear();
  memset(g_tfx_track.curr_rtvs, 0, sizeof(g_tfx_track.curr_rtvs));
  g_tfx_track.curr_num_rtvs = 0;
  g_tfx_track.curr_dsv = nullptr;
  g_tfx_track.curr_dss = nullptr;
  g_tfx_track.curr_blend = nullptr;
  g_tfx_track.curr_rs = nullptr;
  g_tfx_track.curr_topology = 4u;
  g_tfx_track.curr_has_viewport = false;
  g_tfx_track.curr_has_scissor = false;
  g_tfx_track.logged_depth_res = nullptr;
  g_tfx_track.logged_depth_fmt = 0;
  g_tfx_track.logged_depth_w = 0;
  g_tfx_track.logged_depth_h = 0;
  g_tfx_track.logged_depth_fallback = false;
  g_tfx_track.logged_hud_active = false;
  g_tfx_track.logged_camera_disabled = false;
  tfx_reset_frame_tracking_locked();
}

void tfx_track_clear_context_state() {
  if (!tfx_tracking_needed()) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  memset(g_tfx_track.curr_rtvs, 0, sizeof(g_tfx_track.curr_rtvs));
  g_tfx_track.curr_num_rtvs = 0;
  g_tfx_track.curr_dsv = nullptr;
  g_tfx_track.curr_dss = nullptr;
  g_tfx_track.curr_blend = nullptr;
  g_tfx_track.curr_rs = nullptr;
  g_tfx_track.curr_topology = 4u;
  g_tfx_track.curr_has_viewport = false;
  g_tfx_track.curr_has_scissor = false;
}

template <typename Map>
void tfx_bound_map(Map& m) {
  if (m.size() >= 16384u) m.clear();
}

void tfx_track_create_tex2d(void* tex, const void* raw_desc) {
  if (!tex || !raw_desc) return;
  const u32* d = static_cast<const u32*>(raw_desc);
  tfx_tex2d_info info{};
  info.width = d[0];
  info.height = d[1];
  info.format = d[4];
  info.sample_count = d[5] ? d[5] : 1u;
  info.bind_flags = d[8];
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  tfx_bound_map(g_tfx_track.textures);
  g_tfx_track.textures[tex] = info;
}

void tfx_track_create_rtv(void* rtv, void* res, const void* raw_desc) {
  if (!rtv) return;
  tfx_rtv_info info{};
  info.resource = res;
  if (raw_desc) info.format = static_cast<const u32*>(raw_desc)[0];
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  if (res) {
    auto it = g_tfx_track.textures.find(res);
    if (it != g_tfx_track.textures.end()) {
      info.width = it->second.width;
      info.height = it->second.height;
      if (!info.format) info.format = it->second.format;
    }
  }
  tfx_bound_map(g_tfx_track.rtvs);
  g_tfx_track.rtvs[rtv] = info;
}

void tfx_track_create_dsv(void* dsv, void* res, const void* raw_desc,
                          u32 fallback_w = 0, u32 fallback_h = 0,
                          u32 fallback_tex_fmt = 0, u32 fallback_bind = 0,
                          u32 fallback_samples = 1) {
  if (!dsv) return;
  tfx_dsv_info info{};
  info.resource = res;
  info.width = fallback_w;
  info.height = fallback_h;
  info.tex_format = fallback_tex_fmt;
  info.bind_flags = fallback_bind;
  info.sample_count = fallback_samples ? fallback_samples : 1u;
  if (raw_desc) info.dsv_format = static_cast<const u32*>(raw_desc)[0];
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  if (res) {
    auto it = g_tfx_track.textures.find(res);
    if (it != g_tfx_track.textures.end()) {
      info.width = it->second.width;
      info.height = it->second.height;
      info.tex_format = it->second.format;
      info.bind_flags = it->second.bind_flags;
      info.sample_count = it->second.sample_count;
    }
  }
  if (!info.dsv_format) info.dsv_format = info.tex_format;
  tfx_bound_map(g_tfx_track.dsvs);
  g_tfx_track.dsvs[dsv] = info;
}

void tfx_track_create_dss(void* dss, const void* raw_desc) {
  if (!dss || !raw_desc) return;
  const u32* d = static_cast<const u32*>(raw_desc);
  tfx_dss_info info{};
  info.depth_enable = (d[0] != 0);
  info.depth_write = (d[1] != 0);
  info.depth_func = d[2];
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  tfx_bound_map(g_tfx_track.dss);
  g_tfx_track.dss[dss] = info;
}

void tfx_track_create_blend(void* bs, const void* raw_desc) {
  if (!bs || !raw_desc) return;
  const u32* d = static_cast<const u32*>(raw_desc);
  const bool alpha_blend = (d[2] != 0);  // RenderTarget[0].BlendEnable
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  tfx_bound_map(g_tfx_track.blends);
  g_tfx_track.blends[bs] = alpha_blend;
}

void tfx_track_create_rs(void* rs, const void* raw_desc) {
  if (!rs || !raw_desc) return;
  const u32* d = static_cast<const u32*>(raw_desc);
  const bool scissor_en = (d[7] != 0);  // ScissorEnable
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  tfx_bound_map(g_tfx_track.rasterizers);
  g_tfx_track.rasterizers[rs] = scissor_en;
}

void tfx_track_om_set_render_targets(u32 num_views, void* const* rtvs, void* dsv) {
  if (!tfx_tracking_needed()) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  memset(g_tfx_track.curr_rtvs, 0, sizeof(g_tfx_track.curr_rtvs));
  const u32 n = num_views > 8u ? 8u : num_views;
  g_tfx_track.curr_num_rtvs = n;
  if (rtvs) {
    for (u32 i = 0; i < n; ++i) g_tfx_track.curr_rtvs[i] = rtvs[i];
  }
  g_tfx_track.curr_dsv = dsv;
}

void tfx_track_om_set_dss(void* dss) {
  if (!tfx_tracking_needed()) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  g_tfx_track.curr_dss = dss;
}

void tfx_track_om_set_blend(void* bs) {
  if (!tfx_tracking_needed()) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  g_tfx_track.curr_blend = bs;
}

void tfx_track_rs_set_state(void* rs) {
  if (!tfx_tracking_needed()) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  g_tfx_track.curr_rs = rs;
}

void tfx_track_rs_set_viewports(u32 num_vp, const void* vps) {
  if (!tfx_tracking_needed()) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  if (num_vp > 0 && vps) {
    const float* f = static_cast<const float*>(vps);
    g_tfx_track.curr_has_viewport = true;
    g_tfx_track.vp_x = static_cast<i32>(f[0]);
    g_tfx_track.vp_y = static_cast<i32>(f[1]);
    g_tfx_track.vp_w = static_cast<i32>(f[2]);
    g_tfx_track.vp_h = static_cast<i32>(f[3]);
  } else {
    g_tfx_track.curr_has_viewport = false;
  }
}

void tfx_track_rs_set_scissors(u32 num_rects, const void* rects) {
  if (!tfx_tracking_needed()) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  if (num_rects > 0 && rects) {
    const i32* r = static_cast<const i32*>(rects);
    g_tfx_track.curr_has_scissor = true;
    g_tfx_track.sc_l = r[0];
    g_tfx_track.sc_t = r[1];
    g_tfx_track.sc_r = r[2];
    g_tfx_track.sc_b = r[3];
  } else {
    g_tfx_track.curr_has_scissor = false;
  }
}

void tfx_track_ia_set_topology(u32 topology) {
  if (!tfx_tracking_needed()) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  g_tfx_track.curr_topology = topology;
}

void tfx_track_clear_dsv(void* dsv, u32 clear_flags, float depth_val) {
  if (!tfx_tracking_needed() || !dsv || !(clear_flags & 1u /*D3D11_CLEAR_DEPTH*/)) return;
  std::lock_guard<std::mutex> lk(g_tfx_track_mu);
  for (auto& c : g_tfx_track.dsv_candidates) {
    if (c.dsv == dsv) {
      c.has_clear = true;
      c.clear_depth = depth_val;
      return;
    }
  }
  auto it = g_tfx_track.dsvs.find(dsv);
  if (it != g_tfx_track.dsvs.end()) {
    tfx_frame_dsv_candidate cand{};
    cand.dsv = dsv;
    cand.resource = it->second.resource;
    cand.width = it->second.width;
    cand.height = it->second.height;
    cand.dsv_format = it->second.dsv_format;
    cand.tex_format = it->second.tex_format;
    cand.bind_flags = it->second.bind_flags;
    cand.has_clear = true;
    cand.clear_depth = depth_val;
    g_tfx_track.dsv_candidates.push_back(cand);
  }
}

// Forward-declare _WIN32 DSV lazy resolver (defined under #if defined(_WIN32)).
#if defined(_WIN32)
bool tfx_win32_inspect_dsv(void* dsv, tfx_dsv_info* out);
bool tfx_win32_inspect_rtv(void* rtv, tfx_rtv_info* out);
#endif

void tfx_record_hud_rect_locked(i32 x, i32 y, i32 w, i32 h) {
  if (w <= 0 || h <= 0) return;
  for (u32 i = 0; i < g_tfx_track.hud_rect_count; ++i) {
    const auto& r = g_tfx_track.hud_rects[i];
    if (r.x == x && r.y == y && r.width == w && r.height == h) return;
    // If new rect is fully contained in an existing one, skip.
    if (x >= r.x && y >= r.y && (x + w) <= (r.x + r.width) && (y + h) <= (r.y + r.height))
      return;
  }
  if (g_tfx_track.hud_rect_count < TRT_TFX_MAX_HUD_RECTS) {
    g_tfx_track.hud_rects[g_tfx_track.hud_rect_count++] = {x, y, w, h};
  } else {
    // Merge into bounding box of last slot to keep all HUD draws covered.
    auto& r = g_tfx_track.hud_rects[TRT_TFX_MAX_HUD_RECTS - 1];
    const i32 x0 = std::min(r.x, x);
    const i32 y0 = std::min(r.y, y);
    const i32 x1 = std::max(r.x + r.width, x + w);
    const i32 y1 = std::max(r.y + r.height, y + h);
    r = {x0, y0, x1 - x0, y1 - y0};
  }
}

void tfx_track_draw_call(u32 vertex_or_index_count, bool is_indexed, bool is_indirect) {
  if (!tfx_tracking_needed()) return;
  bool need_pre_hud_capture = false;
  {
    std::lock_guard<std::mutex> lk(g_tfx_track_mu);
    const u32 seq = ++g_tfx_track.frame_draw_seq;

    bool has_color_rt = false;
    void* rtv0 = nullptr;
    for (u32 i = 0; i < g_tfx_track.curr_num_rtvs; ++i) {
      if (g_tfx_track.curr_rtvs[i]) {
        has_color_rt = true;
        rtv0 = g_tfx_track.curr_rtvs[i];
        break;
      }
    }

    // Resolve depth-stencil state (default D3D11 DSS has DepthEnable=TRUE, DepthFunc=LESS).
    bool depth_enable = true;
    u32 depth_func = 2u;  // LESS
    if (g_tfx_track.curr_dss) {
      auto dit = g_tfx_track.dss.find(g_tfx_track.curr_dss);
      if (dit != g_tfx_track.dss.end()) {
        depth_enable = dit->second.depth_enable;
        depth_func = dit->second.depth_func;
      }
    }
    const bool depth_bound = (g_tfx_track.curr_dsv != nullptr);
    const bool depth_test_active = depth_bound && depth_enable;

    // Record depth candidate if a DSV is bound across this draw.
    if (depth_bound) {
      tfx_dsv_info dinfo{};
      bool have_dinfo = false;
      auto it = g_tfx_track.dsvs.find(g_tfx_track.curr_dsv);
      if (it != g_tfx_track.dsvs.end()) {
        dinfo = it->second;
        have_dinfo = true;
      }
#if defined(_WIN32)
      else if (tfx_win32_inspect_dsv(g_tfx_track.curr_dsv, &dinfo)) {
        tfx_bound_map(g_tfx_track.dsvs);
        g_tfx_track.dsvs[g_tfx_track.curr_dsv] = dinfo;
        have_dinfo = true;
      }
#endif
      if (have_dinfo) {
        tfx_frame_dsv_candidate* found = nullptr;
        for (auto& c : g_tfx_track.dsv_candidates) {
          if (c.dsv == g_tfx_track.curr_dsv) {
            found = &c;
            break;
          }
        }
        if (!found) {
          tfx_frame_dsv_candidate nc{};
          nc.dsv = g_tfx_track.curr_dsv;
          nc.resource = dinfo.resource;
          nc.width = dinfo.width;
          nc.height = dinfo.height;
          nc.dsv_format = dinfo.dsv_format;
          nc.tex_format = dinfo.tex_format;
          nc.bind_flags = dinfo.bind_flags;
          g_tfx_track.dsv_candidates.push_back(nc);
          found = &g_tfx_track.dsv_candidates.back();
        }
        ++found->total_draws;
        if (has_color_rt) ++found->color_draws;
        if (depth_test_active) {
          if (depth_func == 5u /*GREATER*/ || depth_func == 7u /*GREATER_EQUAL*/) {
            ++found->reversed_z_votes;
          } else if (depth_func == 2u /*LESS*/ || depth_func == 4u /*LESS_EQUAL*/) {
            ++found->std_z_votes;
          }
        }
      }
      if (depth_test_active && has_color_rt) {
        g_tfx_track.last_depth_tested_draw_seq = seq;
      }
    }

    // HUD / UI draw classification:
    //   1. Writing to a color render target matching scene dimensions
    //   2. No active depth test (!depth_test_active)
    //   3. 2D quad geometry (4/6/quad-batch vertices or indices, excluding 3-vtx fullscreen triangle)
    //   4. Late in the frame (after depth-tested draws, or bounded sub-rect / late alpha-blended quad)
    const u32 target_w = g_d3d11_width.load(std::memory_order_relaxed)
                             ? g_d3d11_width.load(std::memory_order_relaxed)
                             : (g_hooks.width ? g_hooks.width : 1280u);
    const u32 target_h = g_d3d11_height.load(std::memory_order_relaxed)
                             ? g_d3d11_height.load(std::memory_order_relaxed)
                             : (g_hooks.height ? g_hooks.height : 720u);

    bool rt_matches_target = has_color_rt;
    if (rtv0) {
      tfx_rtv_info rinfo{};
      bool have_rt = false;
      auto rit = g_tfx_track.rtvs.find(rtv0);
      if (rit != g_tfx_track.rtvs.end()) {
        rinfo = rit->second;
        have_rt = true;
      }
#if defined(_WIN32)
      else if (tfx_win32_inspect_rtv(rtv0, &rinfo)) {
        tfx_bound_map(g_tfx_track.rtvs);
        g_tfx_track.rtvs[rtv0] = rinfo;
        have_rt = true;
      }
#endif
      if (have_rt && rinfo.width > 0 && rinfo.height > 0) {
        rt_matches_target = (rinfo.width == target_w && rinfo.height == target_h);
      }
    }

    bool scissor_en = false;
    if (g_tfx_track.curr_rs) {
      auto sit = g_tfx_track.rasterizers.find(g_tfx_track.curr_rs);
      if (sit != g_tfx_track.rasterizers.end()) scissor_en = sit->second;
    }
    bool alpha_blend = false;
    if (g_tfx_track.curr_blend) {
      auto bit = g_tfx_track.blends.find(g_tfx_track.curr_blend);
      if (bit != g_tfx_track.blends.end()) alpha_blend = bit->second;
    }

    i32 rx = 0, ry = 0, rw = static_cast<i32>(target_w), rh = static_cast<i32>(target_h);
    bool has_bounded_rect = false;
    if (scissor_en && g_tfx_track.curr_has_scissor) {
      const i32 l = std::max<i32>(0, g_tfx_track.sc_l);
      const i32 t = std::max<i32>(0, g_tfx_track.sc_t);
      const i32 r = std::min<i32>(static_cast<i32>(target_w), g_tfx_track.sc_r);
      const i32 b = std::min<i32>(static_cast<i32>(target_h), g_tfx_track.sc_b);
      if (r > l && b > t) {
        rx = l; ry = t; rw = r - l; rh = b - t;
        has_bounded_rect = (static_cast<u64>(rw) * static_cast<u64>(rh) <
                            static_cast<u64>(target_w) * static_cast<u64>(target_h) * 65ULL / 100ULL);
      }
    } else if (g_tfx_track.curr_has_viewport && g_tfx_track.vp_w > 0 && g_tfx_track.vp_h > 0) {
      const i32 l = std::max<i32>(0, g_tfx_track.vp_x);
      const i32 t = std::max<i32>(0, g_tfx_track.vp_y);
      const i32 r = std::min<i32>(static_cast<i32>(target_w), g_tfx_track.vp_x + g_tfx_track.vp_w);
      const i32 b = std::min<i32>(static_cast<i32>(target_h), g_tfx_track.vp_y + g_tfx_track.vp_h);
      if (r > l && b > t) {
        rx = l; ry = t; rw = r - l; rh = b - t;
        has_bounded_rect = (static_cast<u64>(rw) * static_cast<u64>(rh) <
                            static_cast<u64>(target_w) * static_cast<u64>(target_h) * 65ULL / 100ULL);
      }
    }

    const u32 topo = g_tfx_track.curr_topology;
    const bool is_quad_topo = (topo == 4u /*TRIANGLELIST*/ || topo == 5u /*TRIANGLESTRIP*/ || topo == 0u);
    bool is_quad_count = false;
    if (!is_indirect && is_quad_topo) {
      if (is_indexed) {
        is_quad_count = (vertex_or_index_count >= 6u && (vertex_or_index_count % 6u == 0u)) ||
                        (topo == 5u && vertex_or_index_count >= 4u);
      } else if (topo == 5u /*TRIANGLESTRIP*/) {
        is_quad_count = (vertex_or_index_count >= 4u && (vertex_or_index_count % 2u == 0u));
      } else {
        is_quad_count = (vertex_or_index_count == 4u) ||
                        (vertex_or_index_count >= 6u &&
                         (vertex_or_index_count % 6u == 0u || vertex_or_index_count % 4u == 0u));
      }
    } else if (is_indirect && has_bounded_rect) {
      is_quad_count = true;
    }

    const bool after_depth_pass =
        (g_tfx_track.last_depth_tested_draw_seq > 0u && seq > g_tfx_track.last_depth_tested_draw_seq);
    const bool late_no_depth =
        after_depth_pass || has_bounded_rect || (seq > 1u && alpha_blend);

    if (rt_matches_target && !depth_test_active && is_quad_count && late_no_depth) {
      ++g_tfx_track.hud_draws;
      if (has_bounded_rect) {
        tfx_record_hud_rect_locked(rx, ry, rw, rh);
      } else if (!g_tfx_track.hud_pre_captured && g_tfx_track.hud_rect_count == 0 &&
                 alpha_blend && g_hooks.capture_tfx_pre_hud && tfx_hud_capture_allowed()) {
        g_tfx_track.hud_pre_captured = true;
        need_pre_hud_capture = true;
      }
    }
  }
  if (need_pre_hud_capture && g_hooks.capture_tfx_pre_hud) {
    g_hooks.capture_tfx_pre_hud();
  }
}

tfx_frame_snapshot tfx_finalize_frame_tracking(const trt_tfx_config& cfg) {
  tfx_frame_snapshot snap{};
  const bool fg_active = trt_tfx_fg_active(cfg);
  const bool depth_allowed = fg_active && !cfg.disable_depth;
  const bool hud_allowed = fg_active && !cfg.disable_hud;

  std::lock_guard<std::mutex> lk(g_tfx_track_mu);

  // 1. Identify main scene depth-stencil view:
  //    depth-format texture, prefer bound alongside color RTV, largest pixel area, most scene draws.
  const tfx_frame_dsv_candidate* best = nullptr;
  u64 best_area = 0;
  bool best_has_color = false;
  for (const auto& c : g_tfx_track.dsv_candidates) {
    const bool depth_fmt_ok = trt_tfx_is_depth_format(c.dsv_format) ||
                              trt_tfx_is_depth_format(c.tex_format) ||
                              ((c.bind_flags & 0x40u /*D3D11_BIND_DEPTH_STENCIL*/) != 0u);
    if (!depth_fmt_ok || !c.width || !c.height || c.total_draws == 0u) continue;
    const bool has_color = c.color_draws > 0u;
    const u64 area = static_cast<u64>(c.width) * static_cast<u64>(c.height);
    bool better = false;
    if (!best) {
      better = true;
    } else if (has_color != best_has_color) {
      better = has_color;
    } else if (area != best_area) {
      better = (area > best_area);
    } else if (c.color_draws != best->color_draws) {
      better = (c.color_draws > best->color_draws);
    } else if (c.total_draws != best->total_draws) {
      better = (c.total_draws > best->total_draws);
    }
    if (better) {
      best = &c;
      best_area = area;
      best_has_color = has_color;
    }
  }

  if (depth_allowed && best) {
    snap.depth_enabled = 1u;
    snap.depth_identified = 1u;
    snap.depth_fallback_flow_only = 0u;
    snap.depth_resource = best->dsv ? best->dsv : best->resource;
    snap.depth_is_dsv = best->dsv ? 1u : 0u;
    snap.depth_width = best->width;
    snap.depth_height = best->height;
    snap.depth_format = trt_tfx_is_depth_format(best->dsv_format) ? best->dsv_format : best->tex_format;
    snap.depth_draws = best->total_draws;
    snap.depth_inverted = (best->reversed_z_votes > best->std_z_votes ||
                           (best->has_clear && best->clear_depth < 0.25f))
                              ? 1u
                              : 0u;
    snprintf(snap.depth_binding, sizeof(snap.depth_binding), "OMSetRenderTargets:DSV");
#if defined(_WIN32)
    if (snap.depth_resource) retain_com_object(snap.depth_resource);
#endif
    void* id_key = best->resource ? best->resource : best->dsv;
    if (g_tfx_track.logged_depth_res != id_key ||
        g_tfx_track.logged_depth_fmt != snap.depth_format ||
        g_tfx_track.logged_depth_w != snap.depth_width ||
        g_tfx_track.logged_depth_h != snap.depth_height) {
      g_tfx_track.logged_depth_res = id_key;
      g_tfx_track.logged_depth_fmt = snap.depth_format;
      g_tfx_track.logged_depth_w = snap.depth_width;
      g_tfx_track.logged_depth_h = snap.depth_height;
      g_tfx_track.logged_depth_fallback = false;
      char line[224];
      snprintf(line, sizeof(line),
               "tfx: depth view identified (binding=%s fmt=%u [%s] size=%ux%u draws=%u z=%s)",
               snap.depth_binding, snap.depth_format,
               trt_tfx_depth_format_name(snap.depth_format),
               snap.depth_width, snap.depth_height, snap.depth_draws,
               snap.depth_inverted ? "reversed" : "standard");
      trt_core_log(line);
    }
  } else {
    snap.depth_enabled = 0u;
    snap.depth_identified = 0u;
    snap.depth_fallback_flow_only = fg_active ? 1u : 0u;
    snprintf(snap.depth_binding, sizeof(snap.depth_binding), "none");
    if (fg_active && !g_tfx_track.logged_depth_fallback) {
      g_tfx_track.logged_depth_fallback = true;
      g_tfx_track.logged_depth_res = nullptr;
      trt_core_log(cfg.disable_depth
                       ? "tfx: depth disabled by config -> flow-only mode"
                       : "tfx: no depth view identified -> falling back to flow-only disocclusion");
    }
  }

  // 2. HUD detection summary
  if (hud_allowed && g_tfx_track.hud_draws > 0u &&
      (g_tfx_track.hud_rect_count > 0u || g_tfx_track.hud_pre_captured)) {
    snap.hud_enabled = 1u;
    snap.hud_detected = 1u;
    snap.hud_draws = g_tfx_track.hud_draws;
    snap.hud_nearest = 0u;  // curr_real (nearest & zero extra HUD latency)
    snap.hud_rect_count = g_tfx_track.hud_rect_count;
    memcpy(snap.hud_rects, g_tfx_track.hud_rects, sizeof(snap.hud_rects));
    snap.hud_pre_captured = g_tfx_track.hud_pre_captured ? 1u : 0u;
    if (!g_tfx_track.logged_hud_active) {
      g_tfx_track.logged_hud_active = true;
      char line[160];
      snprintf(line, sizeof(line),
               "tfx: HUD composite active (draws=%u rects=%u pre_cap=%u)",
               snap.hud_draws, snap.hud_rect_count, snap.hud_pre_captured);
      trt_core_log(line);
    }
  } else {
    snap.hud_enabled = 0u;
    snap.hud_detected = 0u;
  }

  // 3. Camera motion gate
  if (fg_active && !cfg.disable_camera) {
    snap.camera_enabled = 1u;
  } else {
    snap.camera_enabled = 0u;
    if (fg_active && cfg.disable_camera && !g_tfx_track.logged_camera_disabled) {
      g_tfx_track.logged_camera_disabled = true;
      trt_core_log("tfx: camera motion disabled by config -> per-pixel flow mode");
    }
  }

  tfx_reset_frame_tracking_locked();
  return snap;
}

void tfx_release_snapshot_resources(const tfx_frame_snapshot& snap) {
#if defined(_WIN32)
  if (snap.depth_resource) {
    const auto vt = *static_cast<const void***>(snap.depth_resource);
    using rel_t = u32 (TRT_GUEST_ABI *)(void*);
    if (vt && vt[2]) reinterpret_cast<rel_t>(const_cast<void*>(vt[2]))(snap.depth_resource);
  }
#else
  (void)snap;
#endif
}

void reset_guest_fg_and_pacer() {
  g_fg_has_prev.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
  g_guest_pacer_anchor = {};
  g_guest_pacer_cap = 0;
  trt_tfx_pacer_reset(&g_tfx_pacer);
  trt_tfx_adaptive_reset(&g_tfx_adaptive, g_tfx_adaptive_cooldown_ns);
  g_tfx_reported_fg_ms = 0.0f;
  g_tfx_reported_gpu_ms = 0.0f;
  g_tfx_adaptive_log_state = 0;
}

std::chrono::nanoseconds guest_pacer_period(u32 sync, bool* out_vsync_lead) {
  const int cap = trt_settings_frame_rate_cap_int ? trt_settings_frame_rate_cap_int() : 0;
  const bool vsync = trt_settings_vsync_int ? (trt_settings_vsync_int() != 0) : true;
  if (out_vsync_lead) *out_vsync_lead = (sync >= 1u && vsync);
  if (cap <= 0) return std::chrono::nanoseconds::zero();
  if (sync >= 1u && vsync && cap >= 60) return std::chrono::nanoseconds::zero();
  return std::chrono::nanoseconds(1'000'000'000LL / cap);
}

void guest_pace_until(std::chrono::steady_clock::time_point target) {
  const auto now = std::chrono::steady_clock::now();
  if (target > now) std::this_thread::sleep_until(target);
}

trt_tfx_config active_tfx_config() {
  if (g_tfx_override_set.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(g_tfx_mu);
    return g_tfx_override;
  }
  trt_tfx_config cfg{};
#if defined(__clang__) || defined(__GNUC__)
  if (trt_settings_tfx_upscale_int) cfg.enabled = trt_settings_tfx_upscale_int() != 0;
  if (trt_settings_tfx_mode_int) cfg.mode = trt_settings_tfx_mode_int();
  if (trt_settings_tfx_internal_width_int) {
    const int w = trt_settings_tfx_internal_width_int();
    if (w >= 0) cfg.internal_width = static_cast<u32>(w);
  }
  if (trt_settings_tfx_internal_height_int) {
    const int h = trt_settings_tfx_internal_height_int();
    if (h >= 0) cfg.internal_height = static_cast<u32>(h);
  }
  if (trt_settings_tfx_sharpness_int) {
    int s = trt_settings_tfx_sharpness_int();
    if (s < 0) s = 0;
    if (s > 100) s = 100;
    cfg.sharpness = s;
  }
  if (trt_settings_tfx_disable_depth_int) {
    cfg.disable_depth = trt_settings_tfx_disable_depth_int() != 0;
  }
  if (trt_settings_tfx_disable_hud_int) {
    cfg.disable_hud = trt_settings_tfx_disable_hud_int() != 0;
  }
  if (trt_settings_tfx_disable_camera_int) {
    cfg.disable_camera = trt_settings_tfx_disable_camera_int() != 0;
  }
  if (trt_settings_tfx_profile_fg_int) {
    cfg.profile_fg_enabled = trt_settings_tfx_profile_fg_int() != 0;
  } else {
    cfg.profile_fg_enabled = false;
  }
  if (trt_settings_tfx_profile_depth_int) {
    cfg.profile_depth_mode = trt_settings_tfx_profile_depth_int();
  }
  if (trt_settings_tfx_frame_gen_int) {
    const int fg_set = trt_settings_tfx_frame_gen_int();
    if (fg_set == 2) {
      cfg.fg_override = TRT_TFX_FG_OVERRIDE_ON;
      cfg.enabled = true;
      cfg.disable_frame_gen = false;
    } else if (fg_set == 1) {
      cfg.fg_override = TRT_TFX_FG_OVERRIDE_AUTO;
      if (cfg.profile_fg_enabled) {
        cfg.enabled = true;
        cfg.disable_frame_gen = false;
      } else {
        cfg.disable_frame_gen = true;
      }
    } else {
      cfg.fg_override = TRT_TFX_FG_OVERRIDE_OFF;
      cfg.disable_frame_gen = true;
    }
  } else {
    cfg.fg_override = TRT_TFX_FG_OVERRIDE_OFF;
    cfg.disable_frame_gen = true;
  }
#endif
  return cfg;
}

void* desktop_swapchain_window(const u32* desc) {
  void* window = nullptr;
  // DXGI_SWAP_CHAIN_DESC::OutputWindow at offset 48 in the Win64 ABI.
  if (desc) memcpy(&window, desc + 12, sizeof(window));
  return window;
}

int configure_guest_swapchain(u32 width, u32 height, u32 fmt, u32 count,
                              u32 effect, void* hwnd, bool creating,
                              swapchain_sampling sampling = {}) {
  if (!creating)
    sampling = {g_d3d11_sample_count.load(), g_d3d11_sample_quality.load()};
  if (!sampling.count) sampling.count = 1;
  constexpr int invalid_call = static_cast<int>(0x887a0001u);
  if ((sampling.count == 1 && sampling.quality) || sampling.count > 32 ||
      (sampling.count > 1 && effect != 0 /* DXGI_SWAP_EFFECT_DISCARD */))
    return invalid_call;
  if (sampling.count > 1 && !g_hooks.configure_d3d11_swapchain) return TRT_E_NOTIMPL;
  const u32 requested_width = width, requested_height = height;
  i32 client_width = 0, client_height = 0;
  if (hwnd)
    trt_user32_client_size(hwnd, &client_width, &client_height);
  if (!width) {
    width = client_width > 0 ? static_cast<u32>(client_width) :
        (creating ? g_hooks.width : g_d3d11_width.load());
    if (!width) width = g_hooks.width ? g_hooks.width : 1280;
  }
  if (!height) {
    height = client_height > 0 ? static_cast<u32>(client_height) :
        (creating ? g_hooks.height : g_d3d11_height.load());
    if (!height) height = g_hooks.height ? g_hooks.height : 720;
  }
  const trt_tfx_config tfx_cfg = active_tfx_config();
  const u32 disp_w = g_hooks.width ? g_hooks.width : width;
  const u32 disp_h = g_hooks.height ? g_hooks.height : height;
  if (tfx_cfg.enabled) {
    const trt_tfx_render_size tfx_res =
        trt_tfx_resolve_render_size(tfx_cfg, width, height, disp_w, disp_h);
    width = tfx_res.width;
    height = tfx_res.height;
  }
  const bool tfx_scaled = tfx_cfg.enabled && (width != disp_w || height != disp_h);
  const u32 effective_count = count ? count : (creating ? 2 : g_d3d11_buffer_count.load());
  const int hr = g_hooks.configure_d3d11_swapchain
      ? g_hooks.configure_d3d11_swapchain(width, height, fmt, effective_count, effect,
                                        sampling.count, sampling.quality) : 0;
  if (!creating) {
    std::lock_guard<std::mutex> lock(g_resize_stats_mutex);
    ++g_resize_stats.buffer_calls;
    g_resize_stats.buffer_requested_width = requested_width;
    g_resize_stats.buffer_requested_height = requested_height;
    g_resize_stats.buffer_client_width = static_cast<u32>(client_width);
    g_resize_stats.buffer_client_height = static_cast<u32>(client_height);
    g_resize_stats.buffer_present_count = g_d3d11_visible_presents.load();
    g_resize_stats.buffer_result = hr;
  }
  if (hr < 0) return hr;
  if (creating) {
    std::lock_guard<std::mutex> lock(g_resize_stats_mutex);
    g_resize_stats.client_window = reinterpret_cast<uintptr_t>(hwnd);
  }
  g_d3d11_width.store(width);
  g_d3d11_height.store(height);
  g_d3d11_hwnd = hwnd;
  if (fmt || creating) g_d3d11_guest_format = fmt;
  g_d3d11_sample_count.store(sampling.count);
  g_d3d11_sample_quality.store(sampling.quality);
  g_d3d11_swap_effect.store(effect);
  g_d3d11_buffer_count.store(effective_count);
  g_d3d11_stable_backbuffer.store(g_hooks.configure_d3d11_swapchain &&
      (trt_gpu_d3d11_uses_stable_backbuffer(effective_count, effect) || tfx_scaled));
  tfx_reset_frame_and_log_state();
  reset_guest_fg_and_pacer();
  return 0;
}

void describe_guest_backbuffer(u32* dimensions, u32* format, u32* count,
                               u32* effect, u32* samples) {
  if (g_sc_is_d3d12) return;
  const u32 width = g_d3d11_width.load(), height = g_d3d11_height.load();
  if (width && height) {
    dimensions[0] = width;
    dimensions[1] = height;
  }
  samples[0] = g_d3d11_sample_count.load();
  samples[1] = g_d3d11_sample_quality.load();
  if (!g_d3d11_stable_backbuffer.load()) return;
  // Only replace formats the host can create without substituting another.
  switch (g_d3d11_guest_format) {
    case 10: case 24: case 28: case 29: case 87: case 91:
      *format = g_d3d11_guest_format;
      break;
    default: break;
  }
  *count = g_d3d11_buffer_count.load();
  *effect = g_d3d11_swap_effect.load();
}

void record_gfx_hr(const char* prefix, u32 hr) {
  if (!trt_telemetry_gfx_error) return;
  char buf[64];
  snprintf(buf, sizeof(buf), "%s=0x%08X", prefix, static_cast<unsigned>(hr));
  trt_telemetry_gfx_error(buf);
}

void record_present(u32 flags, int hr) {
  if (flags & 1u /* DXGI_PRESENT_TEST */) return;
  if (static_cast<u32>(hr) == 0x887A0005u /* DXGI_ERROR_DEVICE_REMOVED */) {
    record_gfx_hr("device_removed", static_cast<u32>(hr));
  }
  if (!g_sc_is_d3d12) {
    g_d3d11_last_present.store(hr, std::memory_order_relaxed);
    if (hr == 0) g_d3d11_visible_presents.fetch_add(1, std::memory_order_relaxed);
    g_d3d11_presents.fetch_add(1, std::memory_order_relaxed);
  }
  if (hr == 0 && !g_sc_presented.exchange(true)) {
    trt_core_log("d3d: guest presented its first frame");
    if (trt_telemetry_progress) trt_telemetry_progress("first_frame");
  }
}

struct fake_swapchain {
  const void** vtbl;
  u32 refcount;
};

static void* active_sc() {
  if (g_sc_is_d3d12 && g_hooks.d3d12_swapchain) return g_hooks.d3d12_swapchain;
  return g_sc_is_d3d12 ? nullptr : g_hooks.swapchain;
}

static void* active_sc3() {
  return g_sc_is_d3d12 ? g_hooks.d3d12_swapchain : g_hooks.swapchain3;
}

static void* real_sc_slot(int index) {
  void* sc = (index >= 29) ? active_sc3() : active_sc();
  if (!sc) return nullptr;
  const void** vtbl = *(const void***)sc;
  return vtbl ? (void*)vtbl[index] : nullptr;
}

static bool guid_eq(const void* g, u32 d1, u16 d2, u16 d3,
                    u8 b0, u8 b1, u8 b2, u8 b3, u8 b4, u8 b5, u8 b6, u8 b7) {
  if (!g) return false;
  struct raw_guid { u32 d1; u16 d2; u16 d3; u8 d4[8]; };
  const raw_guid* r = (const raw_guid*)g;
  return r->d1 == d1 && r->d2 == d2 && r->d3 == d3 &&
         r->d4[0] == b0 && r->d4[1] == b1 && r->d4[2] == b2 && r->d4[3] == b3 &&
         r->d4[4] == b4 && r->d4[5] == b5 && r->d4[6] == b6 && r->d4[7] == b7;
}

static bool is_swapchain_iid(const void* riid) {
  // IUnknown, IDXGIObject, IDXGIDeviceSubObject
  if (guid_eq(riid, 0x00000000u, 0x0000, 0x0000, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46)) return true;
  if (guid_eq(riid, 0xAEC22FB8u, 0x76F3, 0x4639, 0x9B,0xE0,0x28,0xEB,0x43,0xA6,0x7A,0x2E)) return true;
  if (guid_eq(riid, 0x3D3E0379u, 0xF9DE, 0x4D58, 0xBB,0x6C,0x18,0xD6,0x29,0x92,0xF1,0xA6)) return true;
  // IDXGISwapChain .. IDXGISwapChain4
  if (guid_eq(riid, 0x310D36A0u, 0xD2E7, 0x4C0A, 0xAA,0x04,0x6A,0x9D,0x23,0xB8,0x88,0x6A)) return true;
  if (guid_eq(riid, 0x790A45F7u, 0x0D42, 0x4876, 0x98,0x3A,0x0A,0x55,0xCF,0xE6,0xF4,0xAA)) return true;
  if (guid_eq(riid, 0xA8BE2AC4u, 0x199F, 0x4946, 0xB3,0x31,0x79,0x59,0x9F,0xB9,0x8D,0xE7)) return true;
  if (guid_eq(riid, 0x94D99BDBu, 0xF1F8, 0x4AB0, 0xB2,0x36,0x7D,0xA0,0x17,0x0E,0xDA,0xB1)) return true;
  if (guid_eq(riid, 0x3D585D5Au, 0xBD4A, 0x489E, 0xB1,0xF4,0x3D,0xBC,0xB6,0x45,0x2F,0xFB)) return true;
  return false;
}

int TRT_GUEST_ABI fake_sc_QueryInterface(void* self, const void* riid, void** ppv) {
  if (!ppv) return TRT_E_NOINTERFACE;
  if (!riid || is_swapchain_iid(riid)) {
    *ppv = self;
    ++((fake_swapchain*)self)->refcount;
    return 0;
  }
  void* sc = active_sc();
  void* slot = real_sc_slot(0);
  if (!slot || !sc) { *ppv = nullptr; return TRT_E_NOINTERFACE; }
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  return ((fn_t)slot)(sc, riid, ppv);
}
u32 TRT_GUEST_ABI fake_sc_AddRef(void* self) {
  return ++((fake_swapchain*)self)->refcount;
}
u32 TRT_GUEST_ABI fake_sc_Release(void* self) {
  fake_swapchain* sc = (fake_swapchain*)self;
  if (sc->refcount > 1) --sc->refcount;  // host owns real swapchain
  return sc->refcount;
}
int TRT_GUEST_ABI fake_sc_SetPrivateData(void* self, const void* name, u32 sz, const void* data) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(3);
  if (!slot || !sc) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, u32, const void*);
  return ((fn_t)slot)(sc, name, sz, data);
}
int TRT_GUEST_ABI fake_sc_SetPrivateDataInterface(void* self, const void* name, void* unk) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(4);
  if (!slot || !sc) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void*);
  return ((fn_t)slot)(sc, name, unk);
}
int TRT_GUEST_ABI fake_sc_GetPrivateData(void* self, const void* name, u32* sz, void* data) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(5);
  if (!slot || !sc) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, u32*, void*);
  return ((fn_t)slot)(sc, name, sz, data);
}
// Both a virtual swap chain and a virtual adapter belong to the guest factory.
int TRT_GUEST_ABI get_factory_parent(void*, const void* riid, void** parent);
int TRT_GUEST_ABI fake_sc_GetDevice(void* self, const void* riid, void** dev) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(7);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
    return ((fn_t)slot)(sc, riid, dev);
  }
  if (!dev) return TRT_E_NOINTERFACE;
  *dev = g_sc_is_d3d12 ? g_hooks.d3d12_device : g_hooks.device;
  return *dev ? 0 : TRT_E_NOTIMPL;
}
trt_tfx_present_desc build_tfx_present_desc(
    const trt_tfx_config& tfx_cfg, const trt_tfx_pass_plan& plan, u32 stage,
    const tfx_frame_snapshot* snap = nullptr) {
  trt_tfx_present_desc desc{};
  desc.mode = static_cast<u32>(plan.pass);
  desc.src_width = plan.src_width;
  desc.src_height = plan.src_height;
  desc.dst_width = plan.dst_width;
  desc.dst_height = plan.dst_height;
  desc.integer_scale = plan.integer_scale;
  desc.viewport_x = plan.viewport_x;
  desc.viewport_y = plan.viewport_y;
  desc.viewport_width = plan.viewport_width;
  desc.viewport_height = plan.viewport_height;
  memcpy(desc.easu_const0, plan.easu_const0, sizeof(desc.easu_const0));
  memcpy(desc.easu_const1, plan.easu_const1, sizeof(desc.easu_const1));
  memcpy(desc.easu_const2, plan.easu_const2, sizeof(desc.easu_const2));
  memcpy(desc.easu_const3, plan.easu_const3, sizeof(desc.easu_const3));
  memcpy(desc.rcas_const0, plan.rcas_const0, sizeof(desc.rcas_const0));
  desc.sharpness = static_cast<u32>(tfx_cfg.sharpness);
  desc.requested_mode = static_cast<u32>(tfx_cfg.mode);
  desc.frame_gen_stage = stage;
  if (snap) {
    desc.depth_resource = snap->depth_resource;
    desc.depth_is_dsv = snap->depth_is_dsv;
    desc.depth_width = snap->depth_width;
    desc.depth_height = snap->depth_height;
    desc.depth_format = snap->depth_format;
    desc.depth_enabled = snap->depth_enabled;
    desc.depth_inverted = snap->depth_inverted;
    desc.hud_enabled = snap->hud_enabled;
    desc.hud_nearest = snap->hud_nearest;
    desc.hud_rect_count = snap->hud_rect_count;
    memcpy(desc.hud_rects, snap->hud_rects, sizeof(desc.hud_rects));
    desc.hud_pre_captured = snap->hud_pre_captured;
    desc.camera_enabled = snap->camera_enabled;
  }
  return desc;
}

void record_tfx_pass_stats(const trt_tfx_config& tfx_cfg,
                           const trt_tfx_present_desc& desc, bool ran,
                           bool is_generated_frame,
                           const tfx_frame_snapshot* snap = nullptr) {
  std::lock_guard<std::mutex> lock(g_tfx_mu);
  g_tfx_stats.enabled = 1u;
  g_tfx_stats.frame_gen_enabled = trt_tfx_fg_active(tfx_cfg) ? 1u : 0u;
  g_tfx_stats.requested_mode = desc.requested_mode;
  g_tfx_stats.sharpness = desc.sharpness;
  g_tfx_stats.active_pass = ran ? desc.mode : TRT_TFX_PASS_NONE;
  g_tfx_stats.src_width = desc.src_width;
  g_tfx_stats.src_height = desc.src_height;
  g_tfx_stats.dst_width = desc.dst_width;
  g_tfx_stats.dst_height = desc.dst_height;
  if (snap) {
    g_tfx_stats.depth_enabled = snap->depth_enabled;
    g_tfx_stats.depth_identified = snap->depth_identified;
    g_tfx_stats.depth_fallback_flow_only = snap->depth_fallback_flow_only;
    g_tfx_stats.depth_format = snap->depth_format;
    g_tfx_stats.depth_width = snap->depth_width;
    g_tfx_stats.depth_height = snap->depth_height;
    g_tfx_stats.depth_draws = snap->depth_draws;
    g_tfx_stats.depth_inverted = snap->depth_inverted;
    snprintf(g_tfx_stats.depth_binding, sizeof(g_tfx_stats.depth_binding), "%s",
             snap->depth_binding);
    g_tfx_stats.hud_enabled = snap->hud_enabled;
    g_tfx_stats.hud_detected = snap->hud_detected;
    g_tfx_stats.hud_draws = snap->hud_draws;
    g_tfx_stats.hud_rect_count = snap->hud_rect_count;
    memcpy(g_tfx_stats.hud_rects, snap->hud_rects, sizeof(g_tfx_stats.hud_rects));
    g_tfx_stats.camera_enabled = snap->camera_enabled;
    if (!g_tfx_camera_reported || snap->camera_enabled == 0u) {
      const bool fg_on = trt_tfx_fg_active(tfx_cfg);
      g_tfx_stats.camera_active = 0u;
      g_tfx_stats.camera_fallback_per_pixel = fg_on ? 1u : 0u;
      g_tfx_stats.camera_mv_x = 0.0f;
      g_tfx_stats.camera_mv_y = 0.0f;
      g_tfx_stats.camera_inlier_ratio = 0.0f;
      g_tfx_stats.camera_samples = 0u;
      snprintf(g_tfx_stats.camera_reason, sizeof(g_tfx_stats.camera_reason), "%s",
               tfx_cfg.disable_camera ? "disabled" : (fg_on ? "awaiting-of" : "off"));
    }
  }
  if (ran) {
    ++g_tfx_stats.upscale_present_calls;
    if (desc.mode == TRT_TFX_PASS_EASU_RCAS) ++g_tfx_stats.easu_rcas_calls;
    else if (desc.mode == TRT_TFX_PASS_INTEGER) ++g_tfx_stats.integer_calls;
    else if (desc.mode == TRT_TFX_PASS_RCAS_ONLY) ++g_tfx_stats.rcas_only_calls;
    if (desc.frame_gen_stage != TRT_TFX_FG_STAGE_OFF) {
      if (is_generated_frame) ++g_tfx_stats.fg_generated_frames;
      else ++g_tfx_stats.fg_real_frames;
    }
  } else {
    ++g_tfx_stats.fallback_calls;
  }
}

void prepare_d3d11_or_tfx_present(void) {
  const trt_tfx_config tfx_cfg = active_tfx_config();
  bool tfx_ran = false;
  if (tfx_cfg.enabled) {
    const u32 d3d11_w = g_d3d11_width.load(std::memory_order_relaxed);
    const u32 d3d11_h = g_d3d11_height.load(std::memory_order_relaxed);
    const u32 src_w = d3d11_w ? d3d11_w : g_sc_width;
    const u32 src_h = d3d11_h ? d3d11_h : g_sc_height;
    const u32 dst_w = g_hooks.width ? g_hooks.width : src_w;
    const u32 dst_h = g_hooks.height ? g_hooks.height : src_h;
    const trt_tfx_pass_plan plan =
        trt_tfx_select_pass(tfx_cfg, src_w, src_h, dst_w, dst_h);
    const trt_tfx_present_desc desc =
        build_tfx_present_desc(tfx_cfg, plan, TRT_TFX_FG_STAGE_OFF);
    if (plan.pass != TRT_TFX_PASS_NONE && g_hooks.upscale_d3d11_present) {
      tfx_ran = (g_hooks.upscale_d3d11_present(&desc) >= 0);
    }
    record_tfx_pass_stats(tfx_cfg, desc, tfx_ran, false);
  }
  if (!tfx_ran && g_hooks.prepare_d3d11_present)
    g_hooks.prepare_d3d11_present();
  // In-game overlay: composite the host menu into the backbuffer the
  // prepare/upscale hook just filled — after the guest frame, before this
  // Present flips it. The hook no-ops while the menu is closed, so the
  // cost when closed is one pointer check per frame.
  if (g_hooks.composite_overlay)
    g_hooks.composite_overlay();
  // Live stream: capture the frame that is about to be presented, after the
  // TFX upscale and the overlay composite. One atomic check while off.
  if (g_hooks.capture_record_frame)
    g_hooks.capture_record_frame();
}

int invoke_sc_present(void* sc, void* slot, u32 sync, u32 safe_flags,
                      const void* present1_params) {
  if (present1_params) {
    using fn1_t = int (TRT_GUEST_ABI *)(void*, u32, u32, const void*);
    return ((fn1_t)slot)(sc, sync, safe_flags, present1_params);
  }
  using fn0_t = int (TRT_GUEST_ABI *)(void*, u32, u32);
  return ((fn0_t)slot)(sc, sync, safe_flags);
}

int present_d3d11_or_tfx(void* sc, void* slot, u32 sync, u32 safe_flags,
                         const void* present1_params) {
  const trt_tfx_config tfx_cfg = active_tfx_config();

  // Default-off / FG-inactive fast path: byte-for-byte pre-TFX / Phase 0 behavior.
  if (!trt_tfx_fg_active(tfx_cfg)) {
    bool vsync_lead = false;
    const auto period = guest_pacer_period(sync, &vsync_lead);
    std::chrono::steady_clock::time_point anchor{};
    const bool pacer_active = (period > std::chrono::nanoseconds::zero());
    if (pacer_active) {
      const auto now = std::chrono::steady_clock::now();
      std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
      const int cap = trt_settings_frame_rate_cap_int ? trt_settings_frame_rate_cap_int() : 0;
      if (g_guest_pacer_cap != cap || g_guest_pacer_anchor.time_since_epoch().count() == 0 ||
          now >= g_guest_pacer_anchor + period * 2) {
        g_guest_pacer_anchor = now;
      } else {
        g_guest_pacer_anchor += period;
      }
      g_guest_pacer_cap = cap;
      anchor = g_guest_pacer_anchor;
    }
    const auto lead = vsync_lead ? std::chrono::milliseconds(2) : std::chrono::milliseconds(0);

    g_fg_has_prev.store(false, std::memory_order_release);
    if (tfx_cfg.enabled) {
      std::lock_guard<std::mutex> lk(g_tfx_track_mu);
      tfx_reset_frame_tracking_locked();
    }
    prepare_d3d11_or_tfx_present();
    if (pacer_active && anchor > std::chrono::steady_clock::time_point{}) {
      guest_pace_until(anchor - lead);
    }
    const int hr = invoke_sc_present(sc, slot, sync, safe_flags, present1_params);
    record_present(safe_flags, hr);
    return hr;
  }

  // Phase 3: Adaptive governor + sub-2ms paced FG present loop.
  const int cap = trt_settings_frame_rate_cap_int ? trt_settings_frame_rate_cap_int() : 0;
  const bool vsync = trt_settings_vsync_int ? (trt_settings_vsync_int() != 0) : true;
  const i64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();

  bool adaptive_ok = true;
  trt_tfx_pacer_plan pacer_plan{};
  char adaptive_log[160] = {};
  const bool prev_ready = g_fg_has_prev.load(std::memory_order_acquire);
  {
    std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
    const i64 prev_entry_ns = g_tfx_pacer.last_guest_entry_ns;
    trt_tfx_pacer_observe_guest_entry(&g_tfx_pacer, now_ns);
    const float guest_frame_ms =
        (prev_entry_ns > 0 && now_ns > prev_entry_ns)
            ? static_cast<float>(now_ns - prev_entry_ns) / 1e6f
            : 0.0f;

    const i64 real_period_ns =
        trt_tfx_pacer_resolve_real_period_ns(&g_tfx_pacer, cap, sync, vsync, true);
    const float budget_ms =
        real_period_ns > 0 ? static_cast<float>(real_period_ns) / 1e6f : 33.333f;

    trt_tfx_adaptive_input ad_in{};
    ad_in.now_ns = now_ns;
    ad_in.guest_frame_ms = guest_frame_ms;
    ad_in.fg_cost_ms = g_tfx_reported_fg_ms;
    if (g_tfx_forced_headroom_active) {
      ad_in.has_headroom = true;
      ad_in.headroom_ms = g_tfx_forced_headroom_ms;
    } else if (g_tfx_reported_gpu_ms > 0.0f) {
      ad_in.has_headroom = true;
      ad_in.headroom_ms = budget_ms - g_tfx_reported_gpu_ms;
    }
    ad_in.frame_rate_cap = cap;
    ad_in.present_sync = sync;
    ad_in.force_on = (tfx_cfg.fg_override == TRT_TFX_FG_OVERRIDE_ON);

    const bool was_disabled = g_tfx_adaptive.disabled;
    adaptive_ok = trt_tfx_adaptive_update(&g_tfx_adaptive, ad_in);
    if (!adaptive_ok && (!was_disabled || g_tfx_adaptive_log_state != 2)) {
      g_tfx_adaptive_log_state = 2;
      snprintf(adaptive_log, sizeof(adaptive_log),
               "tfx: adaptive FG disabled (%s, headroom=%.2fms, fg=%.2fms, dt=%.2fms) -> ungenerated fallback",
               g_tfx_adaptive.reason ? g_tfx_adaptive.reason : "headroom",
               g_tfx_adaptive.last_headroom_ms, g_tfx_adaptive.last_fg_cost_ms,
               g_tfx_adaptive.last_guest_frame_ms);
    } else if (adaptive_ok && was_disabled && g_tfx_adaptive_log_state != 1) {
      g_tfx_adaptive_log_state = 1;
      snprintf(adaptive_log, sizeof(adaptive_log),
               "tfx: adaptive FG re-enabled (%s, headroom=%.2fms after cooldown)",
               g_tfx_adaptive.reason ? g_tfx_adaptive.reason : "recovered",
               g_tfx_adaptive.last_headroom_ms);
    }

    pacer_plan = trt_tfx_pacer_plan_frame(
        &g_tfx_pacer, now_ns, cap, sync, vsync, adaptive_ok, adaptive_ok && prev_ready);
  }
  if (adaptive_log[0]) trt_core_log(adaptive_log);

  if (!adaptive_ok) {
    // Adaptive fallback: emit a single clean ungenerated real frame with zero partial state.
    g_fg_has_prev.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(g_tfx_track_mu);
      tfx_reset_frame_tracking_locked();
    }
    prepare_d3d11_or_tfx_present();
    if (g_hooks.wait_tfx_present_slot) g_hooks.wait_tfx_present_slot(35u);
    if (pacer_plan.active && pacer_plan.real_target_ns > 0) {
      trt_tfx_pace_until(std::chrono::steady_clock::time_point(
          std::chrono::nanoseconds(pacer_plan.real_target_ns)));
    }
    const int hr = invoke_sc_present(sc, slot, sync, safe_flags, present1_params);
    const i64 disp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    {
      std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
      trt_tfx_pacer_record_display(&g_tfx_pacer, disp_ns);
    }
    record_present(safe_flags, hr);
    return hr;
  }

  // Phase 1/2/3 FG active: finalize depth + HUD evidence for this guest frame,
  // then emit evenly paced [generated, real] pairs.
  const tfx_frame_snapshot frame_snap = tfx_finalize_frame_tracking(tfx_cfg);

  const u32 d3d11_w = g_d3d11_width.load(std::memory_order_relaxed);
  const u32 d3d11_h = g_d3d11_height.load(std::memory_order_relaxed);
  const u32 src_w = d3d11_w ? d3d11_w : g_sc_width;
  const u32 src_h = d3d11_h ? d3d11_h : g_sc_height;
  const u32 dst_w = g_hooks.width ? g_hooks.width : src_w;
  const u32 dst_h = g_hooks.height ? g_hooks.height : src_h;
  const trt_tfx_pass_plan plan =
      trt_tfx_select_pass(tfx_cfg, src_w, src_h, dst_w, dst_h);

  const u32 half_sync = (sync > 1u) ? 1u : sync;
  const bool allow_auto_interp =
      (tfx_cfg.fg_override != TRT_TFX_FG_OVERRIDE_AUTO) || pacer_plan.active;
  bool did_generate = false;

  if (prev_ready && allow_auto_interp && plan.pass != TRT_TFX_PASS_NONE && g_hooks.upscale_d3d11_present) {
    const trt_tfx_present_desc gen_desc =
        build_tfx_present_desc(tfx_cfg, plan, TRT_TFX_FG_STAGE_INTERPOLATE, &frame_snap);
    const int fg_hr = g_hooks.upscale_d3d11_present(&gen_desc);
    if (fg_hr == 0) {
      did_generate = true;
      record_tfx_pass_stats(tfx_cfg, gen_desc, true, true, &frame_snap);
      if (g_hooks.composite_overlay) g_hooks.composite_overlay();
      if (g_hooks.capture_record_frame) g_hooks.capture_record_frame();
      if (g_hooks.wait_tfx_present_slot) g_hooks.wait_tfx_present_slot(35u);
      if (pacer_plan.active && pacer_plan.gen_target_ns > 0) {
        trt_tfx_pace_until(std::chrono::steady_clock::time_point(
            std::chrono::nanoseconds(pacer_plan.gen_target_ns)));
      }
      const int gen_p_hr =
          invoke_sc_present(sc, slot, half_sync, safe_flags, present1_params);
      const i64 gen_disp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
      {
        std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
        trt_tfx_pacer_record_display(&g_tfx_pacer, gen_disp_ns);
      }
      record_present(safe_flags, gen_p_hr);
    } else if (fg_hr < 0) {
      g_fg_has_prev.store(false, std::memory_order_release);
      record_tfx_pass_stats(tfx_cfg, gen_desc, false, false, &frame_snap);
      if (g_hooks.prepare_d3d11_present) g_hooks.prepare_d3d11_present();
      if (g_hooks.composite_overlay) g_hooks.composite_overlay();
      if (g_hooks.capture_record_frame) g_hooks.capture_record_frame();
      if (pacer_plan.active && pacer_plan.real_target_ns > 0) {
        trt_tfx_pace_until(std::chrono::steady_clock::time_point(
            std::chrono::nanoseconds(pacer_plan.real_target_ns)));
      }
      const int fb_hr = invoke_sc_present(sc, slot, sync, safe_flags, present1_params);
      record_present(safe_flags, fb_hr);
      tfx_release_snapshot_resources(frame_snap);
      return fb_hr;
    }
    // fg_hr > 0 (S_FALSE): warmup / history reset — skip generated present cleanly.
  }

  const trt_tfx_present_desc real_desc =
      build_tfx_present_desc(tfx_cfg, plan, TRT_TFX_FG_STAGE_COMMIT_REAL, &frame_snap);
  bool real_ok = false;
  if (plan.pass != TRT_TFX_PASS_NONE && g_hooks.upscale_d3d11_present) {
    real_ok = (g_hooks.upscale_d3d11_present(&real_desc) >= 0);
  }
  record_tfx_pass_stats(tfx_cfg, real_desc, real_ok, false, &frame_snap);
  g_fg_has_prev.store(real_ok, std::memory_order_release);
  if (!real_ok && g_hooks.prepare_d3d11_present) {
    g_hooks.prepare_d3d11_present();
  }
  if (g_hooks.composite_overlay) g_hooks.composite_overlay();
  if (g_hooks.capture_record_frame) g_hooks.capture_record_frame();
  if (g_hooks.wait_tfx_present_slot) g_hooks.wait_tfx_present_slot(35u);
  if (pacer_plan.active && pacer_plan.real_target_ns > 0) {
    trt_tfx_pace_until(std::chrono::steady_clock::time_point(
        std::chrono::nanoseconds(pacer_plan.real_target_ns)));
  }
  const u32 real_sync = did_generate ? half_sync : sync;
  const int real_hr =
      invoke_sc_present(sc, slot, real_sync, safe_flags, present1_params);
  const i64 real_disp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
  {
    std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
    trt_tfx_pacer_record_display(&g_tfx_pacer, real_disp_ns);
  }
  record_present(safe_flags, real_hr);
  tfx_release_snapshot_resources(frame_snap);
  return real_hr;
}

int TRT_GUEST_ABI fake_sc_Present(void* self, u32 sync, u32 flags) {
  (void)self;
  // DXGI_PRESENT_ALLOW_TEARING (0x200) fails on UWP FLIP_SEQUENTIAL swapchains
  const u32 safe_flags = flags & ~0x200u;
  void* sc = active_sc();
  void* slot = real_sc_slot(8);
  if (slot && sc) {
    if (!g_sc_is_d3d12 && !(safe_flags & 1u /*DXGI_PRESENT_TEST*/))
      return present_d3d11_or_tfx(sc, slot, sync, safe_flags, nullptr);
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, u32);
    const int hr = ((fn_t)slot)(sc, sync, safe_flags);
    record_present(safe_flags, hr);
    return hr;
  }
  if (g_sc_is_d3d12) {
    g_sc_backbuf_idx = (g_sc_backbuf_idx + 1u) % (g_sc_buf_count ? g_sc_buf_count : 2u);
    return 0;
  }
  return TRT_E_NOTIMPL;
}
int TRT_GUEST_ABI fake_sc_GetBuffer(void* self, u32 buffer, const void* riid, void** out) {
  (void)self;
  if (!g_sc_is_d3d12) g_d3d11_buffers.fetch_add(1, std::memory_order_relaxed);
  void* sc = active_sc();
  void* slot = real_sc_slot(9);
  if (!g_sc_is_d3d12 && g_hooks.get_d3d11_backbuffer) {
    const int hr = g_hooks.get_d3d11_backbuffer(buffer, riid, out);
    if (hr != TRT_E_NOTIMPL) return hr;
  }
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, const void*, void**);
    return ((fn_t)slot)(sc, buffer, riid, out);
  }
  if (g_sc_is_d3d12) {
    return trt_d3d12_offline_backbuffer(
        buffer, g_sc_width ? g_sc_width : 1280,
        g_sc_height ? g_sc_height : 720, riid, out);
  }
  return TRT_E_NOTIMPL;
}
int TRT_GUEST_ABI fake_sc_SetFullscreenState(void* self, int fullscreen, void* target) {
  (void)self;
  if (!fullscreen && target) return static_cast<int>(0x887A0001u);
  if (fullscreen) {
    std::lock_guard<std::mutex> lock(g_resize_stats_mutex);
    ++g_resize_stats.exclusive_requests;
    return static_cast<int>(0x887A0022u);  // DXGI_ERROR_NOT_CURRENTLY_AVAILABLE
  }
  return 0;
}
int TRT_GUEST_ABI fake_sc_GetFullscreenState(void* self, int* fullscreen, void** target) {
  (void)self;
  if (fullscreen) *fullscreen = 0;
  if (target) *target = nullptr;
  return 0;
}
int TRT_GUEST_ABI fake_sc_GetDesc(void* self, void* desc) {
  (void)self;
  if (!desc) return TRT_E_INVALIDARG;
  u32* d = static_cast<u32*>(desc);
  void* sc = active_sc();
  void* slot = real_sc_slot(12);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, void*);
    const int hr = ((fn_t)slot)(sc, desc);
    if (hr >= 0) {
      describe_guest_backbuffer(d, &d[4], &d[10], &d[15], &d[7]);
      if (!g_sc_is_d3d12 && g_d3d11_hwnd)
        memcpy(d + 12, &g_d3d11_hwnd, sizeof(g_d3d11_hwnd));
    }
    return hr;
  }
  // DXGI_SWAP_CHAIN_DESC layout (72 bytes on x64)
  memset(d, 0, 72);
  d[0] = g_sc_width ? g_sc_width : (g_hooks.width ? g_hooks.width : 1280);
  d[1] = g_sc_height ? g_sc_height : (g_hooks.height ? g_hooks.height : 720);
  d[2] = 60; d[3] = 1;
  d[4] = 87;   // DXGI_FORMAT_B8G8R8A8_UNORM
  d[7] = 1;    // SampleDesc.Count
  d[9] = 0x20; // DXGI_USAGE_RENDER_TARGET_OUTPUT
  d[10] = g_sc_buf_count ? g_sc_buf_count : 2u;  // BufferCount
  d[14] = 1;   // Windowed = TRUE
  describe_guest_backbuffer(d, &d[4], &d[10], &d[15], &d[7]);
  if (!g_sc_is_d3d12 && g_d3d11_hwnd)
    memcpy(d + 12, &g_d3d11_hwnd, sizeof(g_d3d11_hwnd));
  return 0;
}
void update_d3d12_buffers(u32 count, u32 width, u32 height) {
  if (!g_sc_is_d3d12) return;
  if (count >= 2) g_sc_buf_count = count;
  if (width) g_sc_width = width;
  if (height) g_sc_height = height;
  g_sc_backbuf_idx = 0;
}

int TRT_GUEST_ABI fake_sc_ResizeBuffers(void* self, u32 count, u32 w, u32 h, u32 fmt, u32 flags) {
  (void)self;
  if (!g_sc_is_d3d12 && g_hooks.configure_d3d11_swapchain)
    return configure_guest_swapchain(w, h, fmt, count, g_d3d11_swap_effect.load(),
                                     g_d3d11_hwnd, false);
  void* sc = active_sc();
  void* slot = real_sc_slot(13);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32);
    // Mode switches and tearing cannot be requested of the CoreWindow chain.
    const int hr = ((fn_t)slot)(sc, count, w, h, fmt, flags & ~0x802u);
    if (hr >= 0) {
      update_d3d12_buffers(count, w, h);
    } else {
      char line[128];
      snprintf(line, sizeof(line), "trt: DXGI ResizeBuffers(%ux%u fmt=%u) rejected: 0x%08x",
               w, h, fmt, static_cast<u32>(hr));
      trt_core_log(line);
    }
    return hr;
  }
  if (!g_sc_is_d3d12 || sc) return TRT_E_NOTIMPL;
  update_d3d12_buffers(count, w, h);
  return 0;  // Software-only D3D12 backbuffer used by the offline harness.
}
int TRT_GUEST_ABI fake_sc_ResizeTarget(void*, const void* mode) {
  gap_trace_record("DXGI.ResizeTarget");
  const auto* dimensions = static_cast<const u32*>(mode);
  const u32 width = dimensions ? dimensions[0] : 0;
  const u32 height = dimensions ? dimensions[1] : 0;
  constexpr int invalid_call = static_cast<int>(0x887A0001u);
  constexpr int unavailable = static_cast<int>(0x887A0022u);
  int result = invalid_call;
  if (dimensions && width <= INT32_MAX && height <= INT32_MAX) {
    result = unavailable;
    if (!g_sc_is_d3d12 && g_d3d11_hwnd) {
      // Per DXGI spec, Width==0 or Height==0 in ResizeTarget means "preserve
      // the current client dimension" — NEVER collapse the guest HWND to 0x0
      // (which fires WM_SIZE(0,0) and drops Unity/Cuphead to 320x240 / black).
      i32 cur_w = 0, cur_h = 0;
      trt_user32_client_size(g_d3d11_hwnd, &cur_w, &cur_h);
      if (width == 0 && height == 0) {
        result = 0;
      } else {
        const u32 eff_w = width ? width :
            (cur_w > 0 ? static_cast<u32>(cur_w)
                       : (g_d3d11_width.load() ? g_d3d11_width.load()
                                               : (g_hooks.width ? g_hooks.width : 1280u)));
        const u32 eff_h = height ? height :
            (cur_h > 0 ? static_cast<u32>(cur_h)
                       : (g_d3d11_height.load() ? g_d3d11_height.load()
                                                : (g_hooks.height ? g_hooks.height : 720u)));
        constexpr u32 flags = 0x0002u | 0x0004u | 0x0010u;  // NOMOVE | NOZORDER | NOACTIVATE
        result = trt_SetWindowPos(g_d3d11_hwnd, nullptr, 0, 0,
                                 static_cast<i32>(eff_w), static_cast<i32>(eff_h), flags)
                     ? 0 : invalid_call;
      }
    }
  }
  std::lock_guard<std::mutex> lock(g_resize_stats_mutex);
  ++g_resize_stats.target_calls;
  g_resize_stats.target_width = width;
  g_resize_stats.target_height = height;
  g_resize_stats.target_result = result;
  return result;
}
static void* out_get_offline_output(u32* addref_done);

int TRT_GUEST_ABI fake_sc_GetContainingOutput(void* self, void** out) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(15);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, void**);
    const int hr = ((fn_t)slot)(sc, out);
    if (hr >= 0 && out && *out) return hr;
  }
  if (!out) return TRT_E_INVALIDARG;
  u32 dummy = 0;
  *out = out_get_offline_output(&dummy);
  return 0;
}
int TRT_GUEST_ABI fake_sc_GetFrameStatistics(void* self, void* stats) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(16);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, void*);
    return ((fn_t)slot)(sc, stats);
  }
  return TRT_E_NOTIMPL;
}
int TRT_GUEST_ABI fake_sc_GetLastPresentCount(void* self, u32* count) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(17);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32*);
    return ((fn_t)slot)(sc, count);
  }
  if (count) *count = 0;
  return 0;
}
int TRT_GUEST_ABI fake_sc_GetDesc1(void* self, void* desc1) {
  (void)self;
  if (!desc1) return TRT_E_INVALIDARG;
  u32* d = static_cast<u32*>(desc1);
  void* sc = active_sc();
  void* slot = real_sc_slot(18);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, void*);
    const int hr = ((fn_t)slot)(sc, desc1);
    if (hr >= 0) describe_guest_backbuffer(d, &d[2], &d[7], &d[9], &d[4]);
    return hr;
  }
  memset(d, 0, 48);
  d[0] = g_sc_width ? g_sc_width : (g_hooks.width ? g_hooks.width : 1280);
  d[1] = g_sc_height ? g_sc_height : (g_hooks.height ? g_hooks.height : 720);
  d[2] = 87;   // DXGI_FORMAT_B8G8R8A8_UNORM
  d[4] = 1;    // SampleDesc.Count
  d[6] = 0x20; // DXGI_USAGE_RENDER_TARGET_OUTPUT
  d[7] = g_sc_buf_count ? g_sc_buf_count : 2u;  // BufferCount
  d[9] = 3;    // DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
  describe_guest_backbuffer(d, &d[2], &d[7], &d[9], &d[4]);
  return 0;
}
int TRT_GUEST_ABI fake_sc_GetFullscreenDesc(void* self, void* fdesc) {
  (void)self;
  if (!fdesc) return (int)0x80070057;
  // DXGI_SWAP_CHAIN_FULLSCREEN_DESC has five DWORD fields.
  auto* desc = static_cast<u32*>(fdesc);
  memset(desc, 0, 5 * sizeof(*desc));
  desc[4] = 1;  // Windowed = TRUE
  return 0;
}
int TRT_GUEST_ABI fake_sc_GetHwnd(void* self, void** hwnd) {
  (void)self;
  if (!hwnd) return TRT_E_INVALIDARG;
  *hwnd = !g_sc_is_d3d12 ? g_d3d11_hwnd : nullptr;
  return *hwnd ? 0 : (int)0x887A0001u;  // DXGI_ERROR_INVALID_CALL on CoreWindow
}
int TRT_GUEST_ABI fake_sc_GetCoreWindow(void* self, const void* riid, void** unk) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(21);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
    return ((fn_t)slot)(sc, riid, unk);
  }
  if (unk) *unk = nullptr;
  return TRT_E_NOTIMPL;
}
int TRT_GUEST_ABI fake_sc_Present1(void* self, u32 sync, u32 flags, const void* params) {
  (void)self;
  void* sc = active_sc();
  void* slot = real_sc_slot(22);
  if (slot && sc) {
    const u32 safe_flags = flags & ~0x200u;
    if (!g_sc_is_d3d12 && !(safe_flags & 1u /*DXGI_PRESENT_TEST*/))
      return present_d3d11_or_tfx(sc, slot, sync, safe_flags, params);
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, u32, const void*);
    const int hr = ((fn_t)slot)(sc, sync, safe_flags, params);
    record_present(safe_flags, hr);
    return hr;
  }
  return fake_sc_Present(self, sync, flags);
}
int TRT_GUEST_ABI fake_sc_IsTemporaryMonoSupported(void*) { return 0; }
int TRT_GUEST_ABI fake_sc_GetRestrictToOutput(void*, void** out) {
  if (out) *out = nullptr;
  return 0;
}
int TRT_GUEST_ABI fake_sc_SetBackgroundColor(void*, const void*) { return 0; }
int TRT_GUEST_ABI fake_sc_GetBackgroundColor(void*, void* color) {
  if (color) memset(color, 0, 16);
  return 0;
}
int TRT_GUEST_ABI fake_sc_SetRotation(void*, u32) { return 0; }
int TRT_GUEST_ABI fake_sc_GetRotation(void*, u32* rot) {
  if (rot) *rot = 1;  // DXGI_MODE_ROTATION_IDENTITY
  return 0;
}
int TRT_GUEST_ABI fake_sc_SetSourceSize(void*, u32 w, u32 h) {
  if (w) g_sc_width = w;
  if (h) g_sc_height = h;
  return 0;
}
int TRT_GUEST_ABI fake_sc_GetSourceSize(void*, u32* w, u32* h) {
  if (w) *w = g_sc_width ? g_sc_width : (g_hooks.width ? g_hooks.width : 1280);
  if (h) *h = g_sc_height ? g_sc_height : (g_hooks.height ? g_hooks.height : 720);
  return 0;
}
int TRT_GUEST_ABI fake_sc_SetMaxFrameLatency(void*, u32) { return 0; }
int TRT_GUEST_ABI fake_sc_GetMaxFrameLatency(void*, u32* max_lat) {
  if (max_lat) *max_lat = 2;
  return 0;
}
void* TRT_GUEST_ABI fake_sc_GetWaitableObject(void*) {
  void* sc = active_sc3();
  void* slot = real_sc_slot(33);
  if (slot && sc) {
    using fn_t = void* (TRT_GUEST_ABI *)(void*);
    return ((fn_t)slot)(sc);
  }
  return nullptr;
}
int TRT_GUEST_ABI fake_sc_SetMatrixTransform(void*, const void*) { return 0; }
int TRT_GUEST_ABI fake_sc_GetMatrixTransform(void*, void* m) {
  if (m) {
    float* f = (float*)m;
    memset(f, 0, 24);
    f[0] = 1.0f; f[3] = 1.0f;
  }
  return 0;
}
u32 TRT_GUEST_ABI fake_sc_GetCurrentBackBufferIndex(void*) {
  if (!g_sc_is_d3d12 && g_d3d11_stable_backbuffer.load()) return 0;
  void* sc = active_sc3();
  void* slot = real_sc_slot(36);
  if (slot && sc) {
    using fn_t = u32 (TRT_GUEST_ABI *)(void*);
    return ((fn_t)slot)(sc);
  }
  return g_sc_backbuf_idx % (g_sc_buf_count ? g_sc_buf_count : 2u);
}
int TRT_GUEST_ABI fake_sc_CheckColorSpaceSupport(void*, u32 cs, u32* flags) {
  void* sc = active_sc3();
  void* slot = real_sc_slot(37);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, u32*);
    return ((fn_t)slot)(sc, cs, flags);
  }
  if (flags) *flags = (cs == 0 || cs == 12) ? 1u : 0u;
  return 0;
}
int TRT_GUEST_ABI fake_sc_SetColorSpace1(void*, u32 cs) {
  void* sc = active_sc3();
  void* slot = real_sc_slot(38);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32);
    return ((fn_t)slot)(sc, cs);
  }
  g_sc_colorspace = cs;
  return 0;
}
int TRT_GUEST_ABI fake_sc_ResizeBuffers1(void* self, u32 count, u32 w, u32 h,
                                         u32 fmt, u32 flags, const u32* mask,
                                         void* const* queues) {
  if (!g_sc_is_d3d12 && g_hooks.configure_d3d11_swapchain)
    return fake_sc_ResizeBuffers(self, count, w, h, fmt, flags);
  void* sc = active_sc3();
  void* slot = real_sc_slot(39);
  if (slot && sc) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32, const u32*, void* const*);
    const int hr = ((fn_t)slot)(sc, count, w, h, fmt, flags & ~0x802u, mask, queues);
    if (hr >= 0) update_d3d12_buffers(count, w, h);
    return hr;
  }
  if (mask || queues) return TRT_E_NOTIMPL;
  return fake_sc_ResizeBuffers(self, count, w, h, fmt, flags);
}
int TRT_GUEST_ABI fake_sc_SetHDRMetaData(void*, u32 type, u32 size, const void* data) {
  (void)type; (void)size; (void)data;
  return 0;
}

const void* g_swapchain_proxy_vtbl[41] = {
    (const void*)&fake_sc_QueryInterface,           // 0
    (const void*)&fake_sc_AddRef,                   // 1
    (const void*)&fake_sc_Release,                  // 2
    (const void*)&fake_sc_SetPrivateData,           // 3
    (const void*)&fake_sc_SetPrivateDataInterface,  // 4
    (const void*)&fake_sc_GetPrivateData,           // 5
    (const void*)&get_factory_parent,                // 6
    (const void*)&fake_sc_GetDevice,                // 7
    (const void*)&fake_sc_Present,                  // 8
    (const void*)&fake_sc_GetBuffer,                // 9
    (const void*)&fake_sc_SetFullscreenState,       // 10
    (const void*)&fake_sc_GetFullscreenState,       // 11
    (const void*)&fake_sc_GetDesc,                  // 12
    (const void*)&fake_sc_ResizeBuffers,            // 13
    (const void*)&fake_sc_ResizeTarget,             // 14
    (const void*)&fake_sc_GetContainingOutput,      // 15
    (const void*)&fake_sc_GetFrameStatistics,       // 16
    (const void*)&fake_sc_GetLastPresentCount,      // 17
    (const void*)&fake_sc_GetDesc1,                 // 18
    (const void*)&fake_sc_GetFullscreenDesc,        // 19
    (const void*)&fake_sc_GetHwnd,                  // 20
    (const void*)&fake_sc_GetCoreWindow,            // 21
    (const void*)&fake_sc_Present1,                 // 22
    (const void*)&fake_sc_IsTemporaryMonoSupported, // 23
    (const void*)&fake_sc_GetRestrictToOutput,      // 24
    (const void*)&fake_sc_SetBackgroundColor,       // 25
    (const void*)&fake_sc_GetBackgroundColor,       // 26
    (const void*)&fake_sc_SetRotation,              // 27
    (const void*)&fake_sc_GetRotation,              // 28
    (const void*)&fake_sc_SetSourceSize,            // 29
    (const void*)&fake_sc_GetSourceSize,            // 30
    (const void*)&fake_sc_SetMaxFrameLatency,       // 31
    (const void*)&fake_sc_GetMaxFrameLatency,       // 32
    (const void*)&fake_sc_GetWaitableObject,        // 33
    (const void*)&fake_sc_SetMatrixTransform,       // 34
    (const void*)&fake_sc_GetMatrixTransform,       // 35
    (const void*)&fake_sc_GetCurrentBackBufferIndex,// 36
    (const void*)&fake_sc_CheckColorSpaceSupport,   // 37
    (const void*)&fake_sc_SetColorSpace1,           // 38
    (const void*)&fake_sc_ResizeBuffers1,           // 39
    (const void*)&fake_sc_SetHDRMetaData,           // 40
};
fake_swapchain g_swapchain_proxy_obj = {g_swapchain_proxy_vtbl, 1};

// ---------------------------------------------------------------------------
// Offline IDXGIAdapter4 (used when no hardware factory hook is present)
// ---------------------------------------------------------------------------
struct offline_adapter {
  const void** vtbl;
  u32 refcount;
};

// Version-aware QI (the d3d12 BUG-6 rule applied to DXGI): the 19-slot
// vtbl below serves exactly the IDXGIAdapter chain whose slot count it
// covers — IDXGIAdapter(9) .. IDXGIAdapter4(19, GetDesc3). IIDs verified
// verbatim against the xwin SDK dxgi.h/dxgi1_2.h/dxgi1_4.h/dxgi1_6.h
// DEFINE_GUID block. Anything else fails VISIBLY with E_NOINTERFACE
// instead of handing back an object a game would call off the end of.
bool is_adapter_iid(const void* riid) {
  if (!riid) return false;
  if (guid_eq(riid, 0x00000000u, 0x0000, 0x0000, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46)) return true; // IUnknown
  if (guid_eq(riid, 0xAEC22FB8u, 0x76F3, 0x4639, 0x9B,0xE0,0x28,0xEB,0x43,0xA6,0x7A,0x2E)) return true; // IDXGIObject
  if (guid_eq(riid, 0x2411E7E1u, 0x12AC, 0x4CCF, 0xBD,0x14,0x97,0x98,0xE8,0x53,0x4D,0xC0)) return true; // IDXGIAdapter
  if (guid_eq(riid, 0x29038F61u, 0x3839, 0x4626, 0x91,0xFD,0x08,0x68,0x79,0x01,0x1A,0x05)) return true; // IDXGIAdapter1
  if (guid_eq(riid, 0x0AA1AE0Au, 0xFA0E, 0x4B84, 0x86,0x44,0xE0,0x5F,0xF8,0xE5,0xAC,0xB5)) return true; // IDXGIAdapter2
  if (guid_eq(riid, 0x645967A4u, 0x1392, 0x4310, 0xA7,0x98,0x80,0x53,0xCE,0x3E,0x93,0xFD)) return true; // IDXGIAdapter3
  if (guid_eq(riid, 0x3C8D99D1u, 0x4FBF, 0x4181, 0xA8,0x2C,0xAF,0x66,0xBF,0x7B,0xD2,0x4E)) return true; // IDXGIAdapter4
  return false;
}

int TRT_GUEST_ABI adp_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return TRT_E_NOINTERFACE;
  *ppv = nullptr;
  if (!is_adapter_iid(riid)) return TRT_E_NOINTERFACE;
  *ppv = self;
  ++((offline_adapter*)self)->refcount;
  return 0;
}
u32 TRT_GUEST_ABI adp_addref(void* self) { return ++((offline_adapter*)self)->refcount; }
u32 TRT_GUEST_ABI adp_release(void* self) {
  auto* a = (offline_adapter*)self;
  return a->refcount > 1 ? --a->refcount : 1;
}
int TRT_GUEST_ABI adp_priv(void*, const void*, u32, const void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI adp_priv_iface(void*, const void*, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI adp_get_priv(void*, const void*, u32*, void*) { return TRT_E_NOTIMPL; }
struct offline_output {
  const void** vtbl;
  u32 refcount;
};

static bool out_guid_eq(const void* a, u32 d1, u16 d2, u16 d3, u8 b0, u8 b1,
                        u8 b2, u8 b3, u8 b4, u8 b5, u8 b6, u8 b7) {
  if (!a) return false;
  const u8* p = (const u8*)a;
  const u8 target[16] = {
      (u8)(d1 & 0xFF), (u8)((d1 >> 8) & 0xFF), (u8)((d1 >> 16) & 0xFF),
      (u8)((d1 >> 24) & 0xFF), (u8)(d2 & 0xFF), (u8)((d2 >> 8) & 0xFF),
      (u8)(d3 & 0xFF), (u8)((d3 >> 8) & 0xFF),
      b0, b1, b2, b3, b4, b5, b6, b7,
  };
  return memcmp(p, target, 16) == 0;
}

u32 TRT_GUEST_ABI out_addref(void* self) {
  return ++((offline_output*)self)->refcount;
}
u32 TRT_GUEST_ABI out_release(void* self) {
  auto* o = (offline_output*)self;
  return o->refcount > 1 ? --o->refcount : 1;
}
int TRT_GUEST_ABI out_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return TRT_E_INVALIDARG;
  *ppv = nullptr;
  // Version-aware (BUG-6 rule): the vtbl below serves the full IDXGIOutput
  // chain through IDXGIOutput6 (29 slots). IIDs verified verbatim against
  // the xwin SDK dxgi.h..dxgi1_6.h DEFINE_GUID block. Anything else fails
  // VISIBLY with E_NOINTERFACE.
  if (out_guid_eq(riid, 0x00000000, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00,
                  0x00, 0x00, 0x00, 0x46) ||                      // IUnknown
      out_guid_eq(riid, 0xaec22fb8, 0x76f3, 0x4639, 0x9b, 0xe0, 0x28, 0xeb,
                  0x43, 0xa6, 0x7a, 0x2e) ||                      // IDXGIObject
      out_guid_eq(riid, 0xae02eedb, 0xc735, 0x4690, 0x8d, 0x52, 0x5a, 0x8d,
                  0xc2, 0x02, 0x13, 0xaa) ||                      // IDXGIOutput
      out_guid_eq(riid, 0x00cddea8, 0x939b, 0x4b83, 0xa3, 0x40, 0xa6, 0x85,
                  0x22, 0x66, 0x66, 0xcc) ||                      // IDXGIOutput1
      out_guid_eq(riid, 0x595e39d1, 0x2724, 0x4663, 0x99, 0xb1, 0xda, 0x96,
                  0x9d, 0xe2, 0x83, 0x64) ||                      // IDXGIOutput2
      out_guid_eq(riid, 0x8a6bb301, 0x7e7e, 0x41f4, 0xa8, 0xe0, 0x5b, 0x32,
                  0xf7, 0xf9, 0x9b, 0x18) ||                      // IDXGIOutput3
      out_guid_eq(riid, 0xdc7dca35, 0x2196, 0x414d, 0x9f, 0x53, 0x61, 0x78,
                  0x84, 0x03, 0x2a, 0x60) ||                      // IDXGIOutput4
      out_guid_eq(riid, 0x80a07424, 0xab52, 0x42eb, 0x83, 0x3c, 0x0c, 0x42,
                  0xfd, 0x28, 0x2d, 0x98) ||                      // IDXGIOutput5
      out_guid_eq(riid, 0x068346e8, 0xaaec, 0x4b84, 0xad, 0xd7, 0x13, 0x7f,
                  0x51, 0x3f, 0x77, 0xa1)) {                      // IDXGIOutput6
    *ppv = self;
    out_addref(self);
    return 0;
  }
  return TRT_E_NOINTERFACE;
}

extern offline_output g_offline_output_obj;
extern offline_adapter g_offline_adapter_obj;

int TRT_GUEST_ABI out_get_parent(void*, const void* riid, void** parent) {
  if (!parent) return TRT_E_INVALIDARG;
  return adp_qi(&g_offline_adapter_obj, riid, parent);
}

static void out_active_dims(u32* w, u32* h) {
  int dw = 0, dh = 0;
  trt_display_size(&dw, &dh);
  *w = dw > 0 ? (u32)dw : 1920u;
  *h = dh > 0 ? (u32)dh : 1080u;
}

int TRT_GUEST_ABI out_get_desc(void*, void* pDesc) {
  if (!pDesc) return TRT_E_INVALIDARG;
  u8* b = (u8*)pDesc;
  memset(b, 0, 96);  // DXGI_OUTPUT_DESC x64
  static const char kName[] = "\\\\.\\DISPLAY1";
  u16* wname = (u16*)b;
  for (size_t i = 0; i < sizeof(kName); ++i) wname[i] = (u16)(u8)kName[i];
  u32 w = 1920, h = 1080;
  out_active_dims(&w, &h);
  *(i32*)(b + 64) = 0;
  *(i32*)(b + 68) = 0;
  *(i32*)(b + 72) = (i32)w;
  *(i32*)(b + 76) = (i32)h;
  *(u32*)(b + 80) = 1;                // AttachedToDesktop = TRUE
  *(u32*)(b + 84) = 1;                // DXGI_MODE_ROTATION_IDENTITY
  *(u64*)(b + 88) = 0x00010001ULL;    // HMONITOR
  return 0;
}

struct output_resolution {
  u32 width, height;
};

void out_build_modes(output_resolution (&modes)[2]) {
  auto& current = modes[0];
  out_active_dims(&current.width, &current.height);
  modes[1] = current.width == 1280 && current.height == 720
      ? output_resolution{1920, 1080} : output_resolution{1280, 720};
}

void out_write_mode(u32* mode, output_resolution resolution, u32 format) {
  mode[0] = resolution.width;
  mode[1] = resolution.height;
  mode[2] = 60;
  mode[3] = 1;
  mode[4] = format ? format : 28u;  // R8G8B8A8_UNORM
  mode[5] = 0;  // Unspecified scanline ordering.
  mode[6] = 0;  // Unspecified scaling.
}

int out_get_mode_list(u32 format, u32* count, void* dest, bool extended) {
  if (!count) return TRT_E_INVALIDARG;
  constexpr u32 total = 2;
  output_resolution modes[total]{};
  out_build_modes(modes);
  const u32 cap = dest ? *count : 0;
  *count = total;
  if (!dest) return 0;

  const u32 stride = extended ? 8 : 7;
  for (u32 i = 0; i < cap && i < total; ++i) {
    auto* mode = static_cast<u32*>(dest) + i * stride;
    out_write_mode(mode, modes[i], format);
    if (extended) mode[7] = 0;  // No stereo output.
  }
  return cap < total ? static_cast<int>(0x887A0003u) /* DXGI_ERROR_MORE_DATA */ : 0;
}

int TRT_GUEST_ABI out_get_modes(void*, u32 format, u32 flags, u32* count, void* dest) {
  (void)flags;
  return out_get_mode_list(format, count, dest, false);
}

int TRT_GUEST_ABI out_find_closest(void*, const void* match, void* closest, void*) {
  if (!match || !closest) return TRT_E_INVALIDARG;
  const auto* request = static_cast<const u32*>(match);
  const u32 width = request[0], height = request[1], format = request[4];
  if ((width == 0) != (height == 0)) return static_cast<int>(0x887A0001u);

  output_resolution modes[2]{};
  out_build_modes(modes);
  auto distance = [&](output_resolution mode) -> u64 {
    const u64 dw = mode.width > width ? mode.width - width : width - mode.width;
    const u64 dh = mode.height > height ? mode.height - height : height - mode.height;
    return dw + dh;
  };
  const auto best = width && distance(modes[1]) < distance(modes[0]) ? modes[1] : modes[0];
  if (width && (width != best.width || height != best.height) &&
      g_output_mode_changes_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
    char line[128];
    snprintf(line, sizeof(line), "trt: DXGI virtual output matched %ux%u to %ux%u",
             width, height, best.width, best.height);
    trt_core_log(line);
  }
  out_write_mode(static_cast<u32*>(closest), best, format);
  return 0;
}

int TRT_GUEST_ABI out_get_modes1(void*, u32 format, u32 flags, u32* count, void* dest) {
  (void)flags;
  return out_get_mode_list(format, count, dest, true);
}

int TRT_GUEST_ABI out_find_closest1(void* self, const void* match, void* closest, void* dev) {
  if (match && static_cast<const u32*>(match)[7]) return static_cast<int>(0x887A0002u);
  const int hr = out_find_closest(self, match, closest, dev);
  if (hr == 0) static_cast<u32*>(closest)[7] = 0;
  return hr;
}

int TRT_GUEST_ABI out_ok0(void*) { return 0; }
int TRT_GUEST_ABI out_take_own(void*, void*, int) { return 0; }
void TRT_GUEST_ABI out_rel_own(void*) {}
int TRT_GUEST_ABI out_notimpl_p1(void*, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI out_ok_const(void*, const void*) { return 0; }

int TRT_GUEST_ABI out_get_frame_stats(void*, void* pStats) {
  if (!pStats) return TRT_E_INVALIDARG;
  memset(pStats, 0, 32);  // DXGI_FRAME_STATISTICS
  static u32 s_frame = 0;
  const u32 cnt = ++s_frame;
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
  const u64 qpc = (u64)(ns / 100);  // 100ns ticks
  ((u32*)pStats)[0] = cnt;
  ((u32*)pStats)[1] = cnt;
  ((u32*)pStats)[2] = cnt;
  ((u64*)pStats)[2] = qpc;
  ((u64*)pStats)[3] = qpc;
  return 0;
}

int TRT_GUEST_ABI out_dup_output(void*, void*, void** ppDup) {
  if (ppDup) *ppDup = nullptr;
  return TRT_E_NOTIMPL;
}

// ---- IDXGIOutput2..IDXGIOutput6 (SDK dxgi1_3.h..dxgi1_6.h ABI) ----------
// SupportsOverlays: the DXGI_OUTPUT_DESC1-era probes; honest FALSE / named
// E_NOTIMPL — CoreWindow composition owns overlays on console.
int TRT_GUEST_ABI out_supports_overlays(void*) { return 0; }  // FALSE
int TRT_GUEST_ABI out_check_overlay_support(void*, const void*, void*, u32* flags) {
  if (flags) *flags = 0;
  return (int)0x887A0004u;  // DXGI_ERROR_UNSUPPORTED: no overlay support
}
int TRT_GUEST_ABI out_check_overlay_colorspace(void*, const void*, void*, u32* flags) {
  if (flags) *flags = 0;
  return (int)0x887A0004u;  // DXGI_ERROR_UNSUPPORTED
}
int TRT_GUEST_ABI out_dup_output1(void*, u32, u32, const void*, void** ppDup) {
  if (ppDup) *ppDup = nullptr;
  return TRT_E_NOTIMPL;
}
// GetDesc1 (IDXGIOutput6): DXGI_OUTPUT_DESC1 — the HDR/colorimetry probe
// modern engines (UE5/DECIMA/REDengine) run at boot. BitsPerColor 10 +
// sRGB color space, scRGB luminance window: honest RDNA2-class values.
int TRT_GUEST_ABI out_get_desc1(void*, void* desc1) {
  if (!desc1) return TRT_E_INVALIDARG;
  // DXGI_OUTPUT_DESC1 x64: DESC prefix is 96 bytes (DeviceName[32] WCHAR +
  // RECT + Rotation + HMONITOR), then BitsPerColor(4) ColorSpace(4)
  // RedPrimary/GreenPrimary/BluePrimary/WhitePoint (8 floats)
  // MinLuminance MaxLuminance MaxFullFrameLuminance (3 floats) = 148.
  out_get_desc(nullptr, desc1);  // fill the DESC prefix (DeviceName/RECT/...)
  u32* bpc = (u32*)((u8*)desc1 + 96);
  *bpc = 10;                     // BitsPerColor
  *(u32*)((u8*)desc1 + 100) = 0; // DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 (0)
  float* f = (float*)((u8*)desc1 + 104);
  f[0] = 0.640f; f[1] = 0.330f;  // RedPrimary
  f[2] = 0.300f; f[3] = 0.600f;  // GreenPrimary
  f[4] = 0.150f; f[5] = 0.060f;  // BluePrimary
  f[6] = 0.3127f; f[7] = 0.3290f;// WhitePoint
  f[8] = 0.0f;                   // MinLuminance
  f[9] = 1499.0f;                // MaxLuminance
  f[10] = 799.0f;                // MaxFullFrameLuminance
  return 0;
}
int TRT_GUEST_ABI out_check_hw_composition(void*, u32* flags) {
  if (!flags) return TRT_E_INVALIDARG;
  *flags = 2u;  // DXGI_HARDWARE_COMPOSITION_SUPPORT_FLAG_WINDOWED
  return 0;
}

// IDXGIOutput6 vtable: 29 slots (SDK dxgi1_6.h IDXGIOutput6Vtbl order)
const void* g_offline_output_vtbl[29] = {
    (const void*)&out_qi,               // 0
    (const void*)&out_addref,           // 1
    (const void*)&out_release,          // 2
    (const void*)&adp_priv,             // 3 SetPrivateData
    (const void*)&adp_priv_iface,       // 4 SetPrivateDataInterface
    (const void*)&adp_get_priv,         // 5 GetPrivateData
    (const void*)&out_get_parent,       // 6 GetParent
    (const void*)&out_get_desc,         // 7 GetDesc
    (const void*)&out_get_modes,        // 8 GetDisplayModeList
    (const void*)&out_find_closest,     // 9 FindClosestMatchingMode
    (const void*)&out_ok0,              // 10 WaitForVBlank
    (const void*)&out_take_own,         // 11 TakeOwnership
    (const void*)&out_rel_own,          // 12 ReleaseOwnership
    (const void*)&out_notimpl_p1,       // 13 GetGammaControlCapabilities
    (const void*)&out_ok_const,         // 14 SetGammaControl
    (const void*)&out_notimpl_p1,       // 15 GetGammaControl
    (const void*)&out_notimpl_p1,       // 16 SetDisplaySurface
    (const void*)&out_notimpl_p1,       // 17 GetDisplaySurfaceData
    (const void*)&out_get_frame_stats,  // 18 GetFrameStatistics
    (const void*)&out_get_modes1,       // 19 GetDisplayModeList1
    (const void*)&out_find_closest1,    // 20 FindClosestMatchingMode1
    (const void*)&out_notimpl_p1,       // 21 GetDisplaySurfaceData1
    (const void*)&out_dup_output,       // 22 DuplicateOutput
    (const void*)&out_supports_overlays,        // 23 IDXGIOutput2
    (const void*)&out_check_overlay_support,    // 24 IDXGIOutput3
    (const void*)&out_check_overlay_colorspace, // 25 IDXGIOutput4
    (const void*)&out_dup_output1,              // 26 IDXGIOutput5
    (const void*)&out_get_desc1,                // 27 IDXGIOutput6::GetDesc1
    (const void*)&out_check_hw_composition,     // 28 IDXGIOutput6::CheckHardwareCompositionSupport
};
offline_output g_offline_output_obj = {g_offline_output_vtbl, 1};

static void* out_get_offline_output(u32* addref_done) {
  if (addref_done) *addref_done = out_addref(&g_offline_output_obj);
  return &g_offline_output_obj;
}

int TRT_GUEST_ABI adp_enum_outputs(void*, u32 idx, void** out) {
  if (!out) return TRT_E_INVALIDARG;
  if (idx == 0) {
    u32 dummy = 0;
    *out = out_get_offline_output(&dummy);
    return 0;
  }
  *out = nullptr;
  return (int)0x887A0002u;  // DXGI_ERROR_NOT_FOUND
}
static void fill_adapter_desc(void* out, size_t total_sz) {
  memset(out, 0, total_sz);
  u16* name = (u16*)out;
  const char* label = "Tiramisu Xbox GPU";
  for (int i = 0; label[i]; ++i) name[i] = (u16)(unsigned char)label[i];
  u8* b = (u8*)out;
  *(u32*)(b + 256) = 0x1002u;  // VendorId (AMD RDNA2 Xbox SoC class)
  *(u32*)(b + 260) = 0x13FFu;  // DeviceId
  *(u64*)(b + 272) = 8ULL * 1024 * 1024 * 1024;  // DedicatedVideoMemory
  *(u64*)(b + 288) = 4ULL * 1024 * 1024 * 1024;  // SharedSystemMemory
  *(u32*)(b + 296) = 0x1337u;                    // AdapterLuid.LowPart
}
int TRT_GUEST_ABI adp_get_desc(void*, void* desc) {
  if (!desc) return TRT_E_INVALIDARG;
  fill_adapter_desc(desc, 304);
  return 0;
}
int TRT_GUEST_ABI adp_check_iface(void*, const void*, i64* ver) {
  if (ver) *ver = 0x001E000000000000LL;
  return 0;
}
int TRT_GUEST_ABI adp_get_desc1(void*, void* desc1) {
  if (!desc1) return TRT_E_INVALIDARG;
  fill_adapter_desc(desc1, 312);
  return 0;
}
int TRT_GUEST_ABI adp_get_desc23(void*, void* desc2) {
  if (!desc2) return TRT_E_INVALIDARG;
  fill_adapter_desc(desc2, 320);
  return 0;
}
int TRT_GUEST_ABI adp_reg_noop(void*, void*, u32*) { return 0; }
void TRT_GUEST_ABI adp_unreg_noop(void*, u32) {}
int TRT_GUEST_ABI adp_query_vram(void*, u32, u32, void* info) {
  if (!info) return TRT_E_INVALIDARG;
  u64* q = (u64*)info;
  q[0] = 8ULL * 1024 * 1024 * 1024;  // Budget
  q[1] = 0;
  q[2] = 4ULL * 1024 * 1024 * 1024;  // AvailableForReservation
  q[3] = 0;
  return 0;
}
int TRT_GUEST_ABI adp_set_res(void*, u32, u32, u64) { return 0; }

const void* g_offline_adapter_vtbl[19] = {
    (const void*)&adp_qi,          // 0
    (const void*)&adp_addref,      // 1
    (const void*)&adp_release,     // 2
    (const void*)&adp_priv,        // 3
    (const void*)&adp_priv_iface,  // 4
    (const void*)&adp_get_priv,    // 5
    (const void*)&get_factory_parent,  // 6
    (const void*)&adp_enum_outputs,// 7
    (const void*)&adp_get_desc,    // 8
    (const void*)&adp_check_iface, // 9
    (const void*)&adp_get_desc1,   // 10
    (const void*)&adp_get_desc23,  // 11 GetDesc2
    (const void*)&adp_reg_noop,    // 12
    (const void*)&adp_unreg_noop,  // 13
    (const void*)&adp_query_vram,  // 14
    (const void*)&adp_set_res,     // 15
    (const void*)&adp_reg_noop,    // 16
    (const void*)&adp_unreg_noop,  // 17
    (const void*)&adp_get_desc23,  // 18 GetDesc3
};
offline_adapter g_offline_adapter_obj = {g_offline_adapter_vtbl, 1};

// ---------------------------------------------------------------------------
// the fake factory: a COM object implementing IDXGIFactory6 (30 slots)
// ---------------------------------------------------------------------------
struct fake_factory {
  const void** vtbl;
  u32 refcount;
};

// GetParent can return the proxy before the guest calls CreateDXGIFactory.
void* g_real_vtbl_slot(int index) {
  void* factory = index >= 25 ? g_hooks.factory6 : g_hooks.factory;
  if (!factory) return nullptr;
  const auto vtable = *static_cast<const void***>(factory);
  return vtable ? const_cast<void*>(vtable[index]) : nullptr;
}

bool is_factory_iid(const void* riid) {
  if (guid_eq(riid, 0x00000000u, 0x0000, 0x0000, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46)) return true;
  if (guid_eq(riid, 0xAEC22FB8u, 0x76F3, 0x4639, 0x9B,0xE0,0x28,0xEB,0x43,0xA6,0x7A,0x2E)) return true;
  if (guid_eq(riid, 0x7B7166ECu, 0x21C7, 0x44AE, 0xB2,0x1A,0xC9,0xAE,0x32,0x1A,0xE3,0x69)) return true;
  if (guid_eq(riid, 0x770AAE78u, 0xF26F, 0x4DBA, 0xA8,0x29,0x25,0x3C,0x83,0xD1,0xB3,0x87)) return true;
  if (guid_eq(riid, 0x50C83A1Cu, 0xE072, 0x4C48, 0x87,0xB0,0x36,0x30,0xFA,0x36,0xA6,0xD0)) return true;
  if (guid_eq(riid, 0x25483823u, 0xCD46, 0x4C7D, 0x86,0xCA,0x47,0xAA,0x95,0xB8,0x37,0xBD)) return true;
  if (guid_eq(riid, 0x1BC6EA02u, 0xEF36, 0x464F, 0xBF,0x0C,0x21,0xCA,0x39,0xE5,0x16,0x8A)) return true;
  if (guid_eq(riid, 0x7632E1F5u, 0xEE65, 0x4DCA, 0x87,0xFD,0x84,0xCD,0x75,0xF8,0x83,0x8D)) return true;
  if (guid_eq(riid, 0xC1B6694Fu, 0xFF09, 0x44A9, 0xB0,0x3C,0x77,0x90,0x0A,0x0A,0x1D,0x17)) return true;
  if (guid_eq(riid, 0xA4966EEDu, 0x76DB, 0x44DA, 0x84,0xC1,0xEE,0x9A,0x7A,0xFB,0x20,0xA8)) return true;
  return false;
}

// --- IUnknown ---
int TRT_GUEST_ABI fake_QueryInterface(void* self, const void* riid, void** ppv) {
  if (!ppv) return TRT_E_NOINTERFACE;
  if (riid && !is_factory_iid(riid)) {
    *ppv = nullptr;
    return TRT_E_NOINTERFACE;
  }
  *ppv = self;
  fake_factory* f = (fake_factory*)self;
  ++f->refcount;
  return 0;
}
u32 TRT_GUEST_ABI fake_AddRef(void* self) {
  fake_factory* f = (fake_factory*)self;
  return ++f->refcount;
}
u32 TRT_GUEST_ABI fake_Release(void* self) {
  fake_factory* f = (fake_factory*)self;
  return f->refcount ? --f->refcount : 0;
}

// --- IDXGIObject: nothing a game needs from us ---
int TRT_GUEST_ABI fake_SetPrivateData(void*, const void*, u32, const void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_SetPrivateDataInterface(void*, const void*, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_GetPrivateData(void*, const void*, void*, u32*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_GetParent(void*, const void*, void** parent) {
  if (!parent) return TRT_E_INVALIDARG;
  *parent = nullptr;
  return TRT_E_NOINTERFACE;
}

int create_swapchain_impl(void* device, u32 w, u32 h, u32 fmt, u32 count,
                          u32 swap_effect, void** swapchain, void* hwnd,
                          swapchain_sampling sampling) {
  if (!swapchain) return TRT_E_NOINTERFACE;
  *swapchain = nullptr;
  g_sc_presented.store(false);
  if (trt_d3d12_is_queue(device)) {
    if (sampling.count > 1 || sampling.quality) return static_cast<int>(0x887a0001u);
    if (g_hooks.acquire_d3d12_swapchain) {
      void* sc12 = nullptr;
      const int hr = g_hooks.acquire_d3d12_swapchain(
          device, w, h, fmt, count < 2 ? 2 : count, &sc12);
      if (hr < 0) {
        *swapchain = nullptr;
        return hr;
      }
      g_hooks.d3d12_swapchain = sc12;
    }
    g_sc_is_d3d12 = true;
    g_sc_backbuf_idx = 0;
    g_sc_buf_count = count >= 2 ? count : 2;
    g_sc_width = w ? w : (g_hooks.width ? g_hooks.width : 1280);
    g_sc_height = h ? h : (g_hooks.height ? g_hooks.height : 720);
    *swapchain = &g_swapchain_proxy_obj;
    ++g_swapchain_proxy_obj.refcount;
    return 0;
  }
  if (!g_hooks.swapchain) return TRT_E_NOTIMPL;
  const int hr = configure_guest_swapchain(w, h, fmt, count, swap_effect, hwnd, true, sampling);
  if (hr < 0) return hr;
  g_sc_is_d3d12 = false;
  *swapchain = &g_swapchain_proxy_obj;
  ++g_swapchain_proxy_obj.refcount;
  g_d3d11_swapchains.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

#if defined(_WIN32)
// Thin IDXGIAdapter4 proxy around the real Xbox IDXGIAdapter so that:
//  - GetParent(IID_IDXGIFactory*) always returns Tiramisu's g_factory_obj
//    (preventing games from escaping to raw desktop CreateSwapChain(fake_hwnd))
//  - EnumOutputs(0) falls back to Tiramisu's virtual 1080p/720p output when
//    Xbox UWP Dev Mode returns DXGI_ERROR_NOT_FOUND (0 attached desktop monitors).
// All other queries (GetDesc/GetDesc1/GetDesc2/GetDesc3/QueryVideoMemoryInfo/etc.)
// delegate straight to the real hardware adapter.
struct real_adapter_proxy {
  const void** vtbl;
  void* real_adapter;
  std::atomic<u32> refcount;
};

static void* adp_proxy_slot(void* real_adp, int idx) {
  if (!real_adp) return nullptr;
  const auto vt = *static_cast<const void***>(real_adp);
  return vt ? const_cast<void*>(vt[idx]) : nullptr;
}

int TRT_GUEST_ABI adp_proxy_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return TRT_E_NOINTERFACE;
  *ppv = nullptr;
  if (!is_adapter_iid(riid)) return TRT_E_NOINTERFACE;
  auto* p = (real_adapter_proxy*)self;
  p->refcount.fetch_add(1, std::memory_order_relaxed);
  *ppv = self;
  return 0;
}
u32 TRT_GUEST_ABI adp_proxy_addref(void* self) {
  return ((real_adapter_proxy*)self)->refcount.fetch_add(1, std::memory_order_relaxed) + 1;
}
u32 TRT_GUEST_ABI adp_proxy_release(void* self) {
  auto* p = (real_adapter_proxy*)self;
  const u32 rem = p->refcount.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (rem == 0) {
    if (void* fn = adp_proxy_slot(p->real_adapter, 2)) {
      using fn_t = u32 (TRT_GUEST_ABI *)(void*);
      ((fn_t)fn)(p->real_adapter);
    }
    delete p;
  }
  return rem;
}
int TRT_GUEST_ABI adp_proxy_set_priv(void* self, const void* g, u32 sz, const void* d) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 3);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, u32, const void*);
  return ((fn_t)fn)(p->real_adapter, g, sz, d);
}
int TRT_GUEST_ABI adp_proxy_set_priv_if(void* self, const void* g, void* u) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 4);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void*);
  return ((fn_t)fn)(p->real_adapter, g, u);
}
int TRT_GUEST_ABI adp_proxy_get_priv(void* self, const void* g, u32* sz, void* d) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 5);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, u32*, void*);
  return ((fn_t)fn)(p->real_adapter, g, sz, d);
}
int TRT_GUEST_ABI adp_proxy_enum_outputs(void* self, u32 idx, void** out) {
  if (!out) return TRT_E_INVALIDARG;
  *out = nullptr;
  auto* p = (real_adapter_proxy*)self;
  if (void* fn = adp_proxy_slot(p->real_adapter, 7)) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, void**);
    const int hr = ((fn_t)fn)(p->real_adapter, idx, out);
    if (hr == 0 && *out) return 0;
  }
  if (idx == 0) {
    trt_core_log("d3d: real IDXGIAdapter::EnumOutputs(0) empty on UWP -> virtual output");
    u32 dummy = 0;
    *out = out_get_offline_output(&dummy);
    return 0;
  }
  return (int)0x887A0002u;  // DXGI_ERROR_NOT_FOUND
}
int TRT_GUEST_ABI adp_proxy_get_desc(void* self, void* desc) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 8);
  if (!fn) return adp_get_desc(self, desc);
  using fn_t = int (TRT_GUEST_ABI *)(void*, void*);
  return ((fn_t)fn)(p->real_adapter, desc);
}
int TRT_GUEST_ABI adp_proxy_check_if(void* self, const void* g, i64* ver) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 9);
  if (!fn) return adp_check_iface(self, g, ver);
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, i64*);
  return ((fn_t)fn)(p->real_adapter, g, ver);
}
int TRT_GUEST_ABI adp_proxy_get_desc1(void* self, void* desc1) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 10);
  if (!fn) return adp_get_desc1(self, desc1);
  using fn_t = int (TRT_GUEST_ABI *)(void*, void*);
  return ((fn_t)fn)(p->real_adapter, desc1);
}
int TRT_GUEST_ABI adp_proxy_get_desc2(void* self, void* desc2) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 11);
  if (!fn) return adp_get_desc23(self, desc2);
  using fn_t = int (TRT_GUEST_ABI *)(void*, void*);
  return ((fn_t)fn)(p->real_adapter, desc2);
}
int TRT_GUEST_ABI adp_proxy_query_vram(void* self, u32 node, u32 seg, void* info) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 14);
  if (!fn) return adp_query_vram(self, node, seg, info);
  using fn_t = int (TRT_GUEST_ABI *)(void*, u32, u32, void*);
  return ((fn_t)fn)(p->real_adapter, node, seg, info);
}
int TRT_GUEST_ABI adp_proxy_set_res(void* self, u32 node, u32 seg, u64 res) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 15);
  if (!fn) return 0;
  using fn_t = int (TRT_GUEST_ABI *)(void*, u32, u32, u64);
  return ((fn_t)fn)(p->real_adapter, node, seg, res);
}
int TRT_GUEST_ABI adp_proxy_get_desc3(void* self, void* desc3) {
  auto* p = (real_adapter_proxy*)self;
  void* fn = adp_proxy_slot(p->real_adapter, 18);
  if (!fn) return adp_get_desc23(self, desc3);
  using fn_t = int (TRT_GUEST_ABI *)(void*, void*);
  return ((fn_t)fn)(p->real_adapter, desc3);
}

const void* g_real_adapter_proxy_vtbl[19] = {
    (const void*)&adp_proxy_qi,           // 0
    (const void*)&adp_proxy_addref,       // 1
    (const void*)&adp_proxy_release,      // 2
    (const void*)&adp_proxy_set_priv,     // 3
    (const void*)&adp_proxy_set_priv_if,  // 4
    (const void*)&adp_proxy_get_priv,     // 5
    (const void*)&get_factory_parent,     // 6 GetParent -> g_factory_obj!
    (const void*)&adp_proxy_enum_outputs, // 7 EnumOutputs (with UWP fallback!)
    (const void*)&adp_proxy_get_desc,     // 8
    (const void*)&adp_proxy_check_if,     // 9
    (const void*)&adp_proxy_get_desc1,    // 10
    (const void*)&adp_proxy_get_desc2,    // 11
    (const void*)&adp_reg_noop,           // 12
    (const void*)&adp_unreg_noop,         // 13
    (const void*)&adp_proxy_query_vram,   // 14
    (const void*)&adp_proxy_set_res,      // 15
    (const void*)&adp_reg_noop,           // 16
    (const void*)&adp_unreg_noop,         // 17
    (const void*)&adp_proxy_get_desc3,    // 18
};

static void* wrap_real_adapter(void* real_adp) {
  if (!real_adp) return nullptr;
  auto* p = new real_adapter_proxy();
  p->vtbl = g_real_adapter_proxy_vtbl;
  p->real_adapter = real_adp;
  p->refcount.store(1, std::memory_order_relaxed);
  return p;
}

static bool is_dxgi_device_iid(const void* riid) {
  if (!riid) return false;
  return guid_eq(riid, 0x54EC77FAu, 0x1377, 0x44E6, 0x8C,0x32,0x88,0xFD,0x5F,0x44,0xC8,0x4C) ||  // IDXGIDevice
         guid_eq(riid, 0x77DB970Fu, 0x6276, 0x48BA, 0xBA,0x28,0x07,0x01,0x43,0xB4,0x39,0x2C) ||  // IDXGIDevice1
         guid_eq(riid, 0x05008617u, 0xFBFD, 0x4051, 0xA7,0x90,0x14,0x48,0x84,0xB4,0xF6,0xA9) ||  // IDXGIDevice2
         guid_eq(riid, 0x6007896Cu, 0x3244, 0x4AFD, 0xBF,0x18,0xA6,0xD3,0xBE,0xDA,0x50,0x23);    // IDXGIDevice3
}

static bool is_d3d11_device_or_1_iid(const void* riid) {
  if (!riid) return false;
  return guid_eq(riid, 0x00000000u, 0x0000, 0x0000, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46) ||  // IUnknown
         guid_eq(riid, 0xDB6F6DDBu, 0xAC77, 0x4E88, 0x82,0x53,0x81,0x9D,0xF9,0xBB,0xF1,0x40) ||  // ID3D11Device
         guid_eq(riid, 0xA04BFB29u, 0x08EF, 0x43D6, 0xA4,0x9C,0xA9,0xBD,0xBD,0xCB,0xE6,0x86);    // ID3D11Device1
}

static bool tfx_win32_resource_tex2d_info(ID3D11Resource* res, u32* w, u32* h,
                                          u32* fmt, u32* bind, u32* samples) {
  if (!res) return false;
  D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  res->GetType(&dim);
  if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
  ID3D11Texture2D* tex2d = nullptr;
  if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex2d)) || !tex2d) {
    return false;
  }
  D3D11_TEXTURE2D_DESC td{};
  tex2d->GetDesc(&td);
  tex2d->Release();
  if (w) *w = td.Width;
  if (h) *h = td.Height;
  if (fmt) *fmt = static_cast<u32>(td.Format);
  if (bind) *bind = td.BindFlags;
  if (samples) *samples = td.SampleDesc.Count ? td.SampleDesc.Count : 1u;
  return true;
}

bool tfx_win32_inspect_dsv(void* raw_dsv, tfx_dsv_info* out) {
  if (!raw_dsv || !out) return false;
  auto* dsv = reinterpret_cast<ID3D11DepthStencilView*>(raw_dsv);
  D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
  dsv->GetDesc(&desc);
  ID3D11Resource* res = nullptr;
  dsv->GetResource(&res);
  out->resource = res;
  out->dsv_format = static_cast<u32>(desc.Format);
  out->sample_count = 1u;
  if (res) {
    tfx_win32_resource_tex2d_info(res, &out->width, &out->height, &out->tex_format,
                                  &out->bind_flags, &out->sample_count);
    res->Release();  // Pointer identity kept; final snapshot retain happens before present.
  }
  if (!out->dsv_format) out->dsv_format = out->tex_format;
  return out->width > 0 && out->height > 0;
}

bool tfx_win32_inspect_rtv(void* raw_rtv, tfx_rtv_info* out) {
  if (!raw_rtv || !out) return false;
  auto* rtv = reinterpret_cast<ID3D11RenderTargetView*>(raw_rtv);
  D3D11_RENDER_TARGET_VIEW_DESC desc{};
  rtv->GetDesc(&desc);
  ID3D11Resource* res = nullptr;
  rtv->GetResource(&res);
  out->resource = res;
  out->format = static_cast<u32>(desc.Format);
  if (res) {
    u32 tex_fmt = 0;
    tfx_win32_resource_tex2d_info(res, &out->width, &out->height, &tex_fmt, nullptr, nullptr);
    if (!out->format) out->format = tex_fmt;
    res->Release();
  }
  return out->width > 0 && out->height > 0;
}

struct ScopedNativeTls {
  void** saved;
  ScopedNativeTls() : saved(trt_enter_native_tls()) {}
  ~ScopedNativeTls() { trt_leave_native_tls(saved); }
};
// Serialize D3D11 shader/layout compilation through Xbox's dxilconv.dll
// (LLVM 3.7 DXBC->DXIL converter) to avoid concurrent heap corruption, and
// track the currently compiling shader so a crash inside dxilconv.dll identifies
// the exact DXBC payload with zero per-call I/O overhead.
std::mutex g_dxilconv_mu;
std::atomic<u32> g_shader_compile_seq{0};
struct ScopedShaderTrack {
  ScopedShaderTrack(const char* kind, const void* ptr, size_t len) {
    g_trt_inflight_shader_seq = g_shader_compile_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    g_trt_inflight_shader_kind = kind;
    g_trt_inflight_shader_ptr = ptr;
    g_trt_inflight_shader_len = len;
  }
  ~ScopedShaderTrack() {
    g_trt_inflight_shader_ptr = nullptr;
    g_trt_inflight_shader_len = 0;
    g_trt_inflight_shader_kind = nullptr;
  }
};

class DxgiDeviceProxy final : public IDXGIDevice3 {
  IDXGIDevice3* m_real;
  std::atomic<ULONG> m_refs{1};
public:
  explicit DxgiDeviceProxy(IDXGIDevice3* real) : m_real(real) {}
  ~DxgiDeviceProxy() { if (m_real) m_real->Release(); }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (is_dxgi_device_iid(&riid) ||
        guid_eq(&riid, 0x00000000u, 0x0000, 0x0000, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46) ||
        guid_eq(&riid, 0xAEC22FB8u, 0x76F3, 0x4639, 0x9B,0xE0,0x28,0xEB,0x43,0xA6,0x7A,0x2E)) {
      AddRef();
      *ppv = this;
      return S_OK;
    }
    return m_real->QueryInterface(riid, ppv);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return m_refs.fetch_add(1, std::memory_order_relaxed) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r == 0) delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT sz, const void* d) override { return m_real->SetPrivateData(n, sz, d); }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override { return m_real->SetPrivateDataInterface(n, u); }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* sz, void* d) override { return m_real->GetPrivateData(n, sz, d); }
  HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override {
    if (!ppParent) return E_POINTER;
    *ppParent = nullptr;
    void* raw = nullptr;
    const HRESULT hr = m_real->GetParent(riid, &raw);
    if (SUCCEEDED(hr) && raw) {
      *ppParent = is_adapter_iid(&riid) ? wrap_real_adapter(raw) : raw;
    }
    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter** pAdapter) override {
    if (!pAdapter) return E_POINTER;
    *pAdapter = nullptr;
    IDXGIAdapter* raw = nullptr;
    const HRESULT hr = m_real->GetAdapter(&raw);
    if (SUCCEEDED(hr) && raw) {
      *pAdapter = reinterpret_cast<IDXGIAdapter*>(wrap_real_adapter(raw));
    }
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateSurface(const DXGI_SURFACE_DESC* d, UINT n, DXGI_USAGE u, const DXGI_SHARED_RESOURCE* s, IDXGISurface** pp) override { return m_real->CreateSurface(d, n, u, s, pp); }
  HRESULT STDMETHODCALLTYPE QueryResourceResidency(IUnknown* const* r, DXGI_RESIDENCY* s, UINT n) override { return m_real->QueryResourceResidency(r, s, n); }
  HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT p) override { return m_real->SetGPUThreadPriority(p); }
  HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT* p) override { return m_real->GetGPUThreadPriority(p); }
  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT m) override { return m_real->SetMaximumFrameLatency(m); }
  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* m) override { return m_real->GetMaximumFrameLatency(m); }
  HRESULT STDMETHODCALLTYPE OfferResources(UINT n, IDXGIResource* const* r, DXGI_OFFER_RESOURCE_PRIORITY p) override { return m_real->OfferResources(n, r, p); }
  HRESULT STDMETHODCALLTYPE ReclaimResources(UINT n, IDXGIResource* const* r, BOOL* d) override { return m_real->ReclaimResources(n, r, d); }
  HRESULT STDMETHODCALLTYPE EnqueueSetEvent(HANDLE h) override { return m_real->EnqueueSetEvent(h); }
  void STDMETHODCALLTYPE Trim() override { m_real->Trim(); }
};

static void* wrap_real_d3d11_device(void* raw_dev);
static void* wrap_real_d3d11_context(void* raw_ctx);

class D3D11DeviceContextProxy final : public ID3D11DeviceContext1 {
  ID3D11DeviceContext1* m_real;
  std::atomic<ULONG> m_refs{1};
public:
  explicit D3D11DeviceContextProxy(ID3D11DeviceContext1* real) : m_real(real) {
    if (m_real) m_real->AddRef();
  }
  ~D3D11DeviceContextProxy() { if (m_real) m_real->Release(); }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    ScopedNativeTls tls;
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11DeviceContext) || riid == __uuidof(ID3D11DeviceContext1)) {
      AddRef();
      *ppv = this;
      return S_OK;
    }
    return m_real->QueryInterface(riid, ppv);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return m_refs.fetch_add(1, std::memory_order_relaxed) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r == 0) {
      ScopedNativeTls tls;
      delete this;
    }
    return r;
  }

  void STDMETHODCALLTYPE GetDevice(ID3D11Device** ppDevice) override {
    ScopedNativeTls tls;
    if (!ppDevice) return;
    *ppDevice = nullptr;
    ID3D11Device* raw = nullptr;
    m_real->GetDevice(&raw);
    if (raw) {
      *ppDevice = reinterpret_cast<ID3D11Device*>(wrap_real_d3d11_device(raw));
      raw->Release();
    }
  }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a, UINT* b, void* c) override { ScopedNativeTls tls; return m_real->GetPrivateData(a, b, c); }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a, UINT b, const void* c) override { ScopedNativeTls tls; return m_real->SetPrivateData(a, b, c); }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a, const IUnknown* b) override { ScopedNativeTls tls; return m_real->SetPrivateDataInterface(a, b); }

  void STDMETHODCALLTYPE VSSetConstantBuffers(UINT a, UINT b, ID3D11Buffer* const* c) override { ScopedNativeTls tls; m_real->VSSetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE PSSetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView* const* c) override { ScopedNativeTls tls; m_real->PSSetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE PSSetShader(ID3D11PixelShader* a, ID3D11ClassInstance* const* b, UINT c) override { ScopedNativeTls tls; m_real->PSSetShader(a, b, c); }
  void STDMETHODCALLTYPE PSSetSamplers(UINT a, UINT b, ID3D11SamplerState* const* c) override { ScopedNativeTls tls; m_real->PSSetSamplers(a, b, c); }
  void STDMETHODCALLTYPE VSSetShader(ID3D11VertexShader* a, ID3D11ClassInstance* const* b, UINT c) override { ScopedNativeTls tls; m_real->VSSetShader(a, b, c); }
  void STDMETHODCALLTYPE DrawIndexed(UINT a, UINT b, INT c) override {
    ScopedNativeTls tls;
    tfx_track_draw_call(a, true, false);
    m_real->DrawIndexed(a, b, c);
  }
  void STDMETHODCALLTYPE Draw(UINT a, UINT b) override {
    ScopedNativeTls tls;
    tfx_track_draw_call(a, false, false);
    m_real->Draw(a, b);
  }
  HRESULT STDMETHODCALLTYPE Map(ID3D11Resource* a, UINT b, D3D11_MAP c, UINT d, D3D11_MAPPED_SUBRESOURCE* e) override { ScopedNativeTls tls; return m_real->Map(a, b, c, d, e); }
  void STDMETHODCALLTYPE Unmap(ID3D11Resource* a, UINT b) override { ScopedNativeTls tls; m_real->Unmap(a, b); }
  void STDMETHODCALLTYPE PSSetConstantBuffers(UINT a, UINT b, ID3D11Buffer* const* c) override { ScopedNativeTls tls; m_real->PSSetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE IASetInputLayout(ID3D11InputLayout* a) override { ScopedNativeTls tls; m_real->IASetInputLayout(a); }
  void STDMETHODCALLTYPE IASetVertexBuffers(UINT a, UINT b, ID3D11Buffer* const* c, const UINT* d, const UINT* e) override { ScopedNativeTls tls; m_real->IASetVertexBuffers(a, b, c, d, e); }
  void STDMETHODCALLTYPE IASetIndexBuffer(ID3D11Buffer* a, DXGI_FORMAT b, UINT c) override { ScopedNativeTls tls; m_real->IASetIndexBuffer(a, b, c); }
  void STDMETHODCALLTYPE DrawIndexedInstanced(UINT a, UINT b, UINT c, INT d, UINT e) override {
    ScopedNativeTls tls;
    tfx_track_draw_call(a, true, false);
    m_real->DrawIndexedInstanced(a, b, c, d, e);
  }
  void STDMETHODCALLTYPE DrawInstanced(UINT a, UINT b, UINT c, UINT d) override {
    ScopedNativeTls tls;
    tfx_track_draw_call(a, false, false);
    m_real->DrawInstanced(a, b, c, d);
  }
  void STDMETHODCALLTYPE GSSetConstantBuffers(UINT a, UINT b, ID3D11Buffer* const* c) override { ScopedNativeTls tls; m_real->GSSetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE GSSetShader(ID3D11GeometryShader* a, ID3D11ClassInstance* const* b, UINT c) override { ScopedNativeTls tls; m_real->GSSetShader(a, b, c); }
  void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY a) override {
    ScopedNativeTls tls;
    tfx_track_ia_set_topology(static_cast<u32>(a));
    m_real->IASetPrimitiveTopology(a);
  }
  void STDMETHODCALLTYPE VSSetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView* const* c) override { ScopedNativeTls tls; m_real->VSSetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE VSSetSamplers(UINT a, UINT b, ID3D11SamplerState* const* c) override { ScopedNativeTls tls; m_real->VSSetSamplers(a, b, c); }
  void STDMETHODCALLTYPE Begin(ID3D11Asynchronous* a) override { ScopedNativeTls tls; m_real->Begin(a); }
  void STDMETHODCALLTYPE End(ID3D11Asynchronous* a) override { ScopedNativeTls tls; m_real->End(a); }
  HRESULT STDMETHODCALLTYPE GetData(ID3D11Asynchronous* a, void* b, UINT c, UINT d) override { ScopedNativeTls tls; return m_real->GetData(a, b, c, d); }
  void STDMETHODCALLTYPE SetPredication(ID3D11Predicate* a, BOOL b) override { ScopedNativeTls tls; m_real->SetPredication(a, b); }
  void STDMETHODCALLTYPE GSSetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView* const* c) override { ScopedNativeTls tls; m_real->GSSetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE GSSetSamplers(UINT a, UINT b, ID3D11SamplerState* const* c) override { ScopedNativeTls tls; m_real->GSSetSamplers(a, b, c); }
  void STDMETHODCALLTYPE OMSetRenderTargets(UINT a, ID3D11RenderTargetView* const* b, ID3D11DepthStencilView* c) override {
    ScopedNativeTls tls;
    tfx_track_om_set_render_targets(a, reinterpret_cast<void* const*>(b), c);
    m_real->OMSetRenderTargets(a, b, c);
  }
  void STDMETHODCALLTYPE OMSetRenderTargetsAndUnorderedAccessViews(UINT a, ID3D11RenderTargetView* const* b, ID3D11DepthStencilView* c, UINT d, UINT e, ID3D11UnorderedAccessView* const* f, const UINT* g) override {
    ScopedNativeTls tls;
    tfx_track_om_set_render_targets(a, reinterpret_cast<void* const*>(b), c);
    m_real->OMSetRenderTargetsAndUnorderedAccessViews(a, b, c, d, e, f, g);
  }
  void STDMETHODCALLTYPE OMSetBlendState(ID3D11BlendState* a, const FLOAT b[4], UINT c) override {
    ScopedNativeTls tls;
    tfx_track_om_set_blend(a);
    m_real->OMSetBlendState(a, b, c);
  }
  void STDMETHODCALLTYPE OMSetDepthStencilState(ID3D11DepthStencilState* a, UINT b) override {
    ScopedNativeTls tls;
    tfx_track_om_set_dss(a);
    m_real->OMSetDepthStencilState(a, b);
  }
  void STDMETHODCALLTYPE SOSetTargets(UINT a, ID3D11Buffer* const* b, const UINT* c) override { ScopedNativeTls tls; m_real->SOSetTargets(a, b, c); }
  void STDMETHODCALLTYPE DrawAuto() override {
    ScopedNativeTls tls;
    tfx_track_draw_call(0, false, true);
    m_real->DrawAuto();
  }
  void STDMETHODCALLTYPE DrawIndexedInstancedIndirect(ID3D11Buffer* a, UINT b) override {
    ScopedNativeTls tls;
    tfx_track_draw_call(0, true, true);
    m_real->DrawIndexedInstancedIndirect(a, b);
  }
  void STDMETHODCALLTYPE DrawInstancedIndirect(ID3D11Buffer* a, UINT b) override {
    ScopedNativeTls tls;
    tfx_track_draw_call(0, false, true);
    m_real->DrawInstancedIndirect(a, b);
  }
  void STDMETHODCALLTYPE Dispatch(UINT a, UINT b, UINT c) override { ScopedNativeTls tls; m_real->Dispatch(a, b, c); }
  void STDMETHODCALLTYPE DispatchIndirect(ID3D11Buffer* a, UINT b) override { ScopedNativeTls tls; m_real->DispatchIndirect(a, b); }
  void STDMETHODCALLTYPE RSSetState(ID3D11RasterizerState* a) override {
    ScopedNativeTls tls;
    tfx_track_rs_set_state(a);
    m_real->RSSetState(a);
  }
  void STDMETHODCALLTYPE RSSetViewports(UINT a, const D3D11_VIEWPORT* b) override {
    ScopedNativeTls tls;
    tfx_track_rs_set_viewports(a, b);
    m_real->RSSetViewports(a, b);
  }
  void STDMETHODCALLTYPE RSSetScissorRects(UINT a, const D3D11_RECT* b) override {
    ScopedNativeTls tls;
    tfx_track_rs_set_scissors(a, b);
    m_real->RSSetScissorRects(a, b);
  }
  void STDMETHODCALLTYPE CopySubresourceRegion(ID3D11Resource* a, UINT b, UINT c, UINT d, UINT e, ID3D11Resource* f, UINT g, const D3D11_BOX* h) override { ScopedNativeTls tls; m_real->CopySubresourceRegion(a, b, c, d, e, f, g, h); }
  void STDMETHODCALLTYPE CopyResource(ID3D11Resource* a, ID3D11Resource* b) override { ScopedNativeTls tls; m_real->CopyResource(a, b); }
  void STDMETHODCALLTYPE UpdateSubresource(ID3D11Resource* a, UINT b, const D3D11_BOX* c, const void* d, UINT e, UINT f) override { ScopedNativeTls tls; m_real->UpdateSubresource(a, b, c, d, e, f); }
  void STDMETHODCALLTYPE CopyStructureCount(ID3D11Buffer* a, UINT b, ID3D11UnorderedAccessView* c) override { ScopedNativeTls tls; m_real->CopyStructureCount(a, b, c); }
  void STDMETHODCALLTYPE ClearRenderTargetView(ID3D11RenderTargetView* a, const FLOAT b[4]) override { ScopedNativeTls tls; m_real->ClearRenderTargetView(a, b); }
  void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView* a, const UINT b[4]) override { ScopedNativeTls tls; m_real->ClearUnorderedAccessViewUint(a, b); }
  void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView* a, const FLOAT b[4]) override { ScopedNativeTls tls; m_real->ClearUnorderedAccessViewFloat(a, b); }
  void STDMETHODCALLTYPE ClearDepthStencilView(ID3D11DepthStencilView* a, UINT b, FLOAT c, UINT8 d) override {
    ScopedNativeTls tls;
    tfx_track_clear_dsv(a, b, c);
    m_real->ClearDepthStencilView(a, b, c, d);
  }
  void STDMETHODCALLTYPE GenerateMips(ID3D11ShaderResourceView* a) override { ScopedNativeTls tls; m_real->GenerateMips(a); }
  void STDMETHODCALLTYPE SetResourceMinLOD(ID3D11Resource* a, FLOAT b) override { ScopedNativeTls tls; m_real->SetResourceMinLOD(a, b); }
  FLOAT STDMETHODCALLTYPE GetResourceMinLOD(ID3D11Resource* a) override { ScopedNativeTls tls; return m_real->GetResourceMinLOD(a); }
  void STDMETHODCALLTYPE ResolveSubresource(ID3D11Resource* a, UINT b, ID3D11Resource* c, UINT d, DXGI_FORMAT e) override { ScopedNativeTls tls; m_real->ResolveSubresource(a, b, c, d, e); }
  void STDMETHODCALLTYPE ExecuteCommandList(ID3D11CommandList* a, BOOL b) override { ScopedNativeTls tls; m_real->ExecuteCommandList(a, b); }
  void STDMETHODCALLTYPE HSSetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView* const* c) override { ScopedNativeTls tls; m_real->HSSetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE HSSetShader(ID3D11HullShader* a, ID3D11ClassInstance* const* b, UINT c) override { ScopedNativeTls tls; m_real->HSSetShader(a, b, c); }
  void STDMETHODCALLTYPE HSSetSamplers(UINT a, UINT b, ID3D11SamplerState* const* c) override { ScopedNativeTls tls; m_real->HSSetSamplers(a, b, c); }
  void STDMETHODCALLTYPE HSSetConstantBuffers(UINT a, UINT b, ID3D11Buffer* const* c) override { ScopedNativeTls tls; m_real->HSSetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE DSSetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView* const* c) override { ScopedNativeTls tls; m_real->DSSetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE DSSetShader(ID3D11DomainShader* a, ID3D11ClassInstance* const* b, UINT c) override { ScopedNativeTls tls; m_real->DSSetShader(a, b, c); }
  void STDMETHODCALLTYPE DSSetSamplers(UINT a, UINT b, ID3D11SamplerState* const* c) override { ScopedNativeTls tls; m_real->DSSetSamplers(a, b, c); }
  void STDMETHODCALLTYPE DSSetConstantBuffers(UINT a, UINT b, ID3D11Buffer* const* c) override { ScopedNativeTls tls; m_real->DSSetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE CSSetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView* const* c) override { ScopedNativeTls tls; m_real->CSSetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE CSSetUnorderedAccessViews(UINT a, UINT b, ID3D11UnorderedAccessView* const* c, const UINT* d) override { ScopedNativeTls tls; m_real->CSSetUnorderedAccessViews(a, b, c, d); }
  void STDMETHODCALLTYPE CSSetShader(ID3D11ComputeShader* a, ID3D11ClassInstance* const* b, UINT c) override { ScopedNativeTls tls; m_real->CSSetShader(a, b, c); }
  void STDMETHODCALLTYPE CSSetSamplers(UINT a, UINT b, ID3D11SamplerState* const* c) override { ScopedNativeTls tls; m_real->CSSetSamplers(a, b, c); }
  void STDMETHODCALLTYPE CSSetConstantBuffers(UINT a, UINT b, ID3D11Buffer* const* c) override { ScopedNativeTls tls; m_real->CSSetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE VSGetConstantBuffers(UINT a, UINT b, ID3D11Buffer** c) override { ScopedNativeTls tls; m_real->VSGetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE PSGetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView** c) override { ScopedNativeTls tls; m_real->PSGetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE PSGetShader(ID3D11PixelShader** a, ID3D11ClassInstance** b, UINT* c) override { ScopedNativeTls tls; m_real->PSGetShader(a, b, c); }
  void STDMETHODCALLTYPE PSGetSamplers(UINT a, UINT b, ID3D11SamplerState** c) override { ScopedNativeTls tls; m_real->PSGetSamplers(a, b, c); }
  void STDMETHODCALLTYPE VSGetShader(ID3D11VertexShader** a, ID3D11ClassInstance** b, UINT* c) override { ScopedNativeTls tls; m_real->VSGetShader(a, b, c); }
  void STDMETHODCALLTYPE PSGetConstantBuffers(UINT a, UINT b, ID3D11Buffer** c) override { ScopedNativeTls tls; m_real->PSGetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE IAGetInputLayout(ID3D11InputLayout** a) override { ScopedNativeTls tls; m_real->IAGetInputLayout(a); }
  void STDMETHODCALLTYPE IAGetVertexBuffers(UINT a, UINT b, ID3D11Buffer** c, UINT* d, UINT* e) override { ScopedNativeTls tls; m_real->IAGetVertexBuffers(a, b, c, d, e); }
  void STDMETHODCALLTYPE IAGetIndexBuffer(ID3D11Buffer** a, DXGI_FORMAT* b, UINT* c) override { ScopedNativeTls tls; m_real->IAGetIndexBuffer(a, b, c); }
  void STDMETHODCALLTYPE GSGetConstantBuffers(UINT a, UINT b, ID3D11Buffer** c) override { ScopedNativeTls tls; m_real->GSGetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE GSGetShader(ID3D11GeometryShader** a, ID3D11ClassInstance** b, UINT* c) override { ScopedNativeTls tls; m_real->GSGetShader(a, b, c); }
  void STDMETHODCALLTYPE IAGetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY* a) override { ScopedNativeTls tls; m_real->IAGetPrimitiveTopology(a); }
  void STDMETHODCALLTYPE VSGetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView** c) override { ScopedNativeTls tls; m_real->VSGetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE VSGetSamplers(UINT a, UINT b, ID3D11SamplerState** c) override { ScopedNativeTls tls; m_real->VSGetSamplers(a, b, c); }
  void STDMETHODCALLTYPE GetPredication(ID3D11Predicate** a, BOOL* b) override { ScopedNativeTls tls; m_real->GetPredication(a, b); }
  void STDMETHODCALLTYPE GSGetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView** c) override { ScopedNativeTls tls; m_real->GSGetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE GSGetSamplers(UINT a, UINT b, ID3D11SamplerState** c) override { ScopedNativeTls tls; m_real->GSGetSamplers(a, b, c); }
  void STDMETHODCALLTYPE OMGetRenderTargets(UINT a, ID3D11RenderTargetView** b, ID3D11DepthStencilView** c) override { ScopedNativeTls tls; m_real->OMGetRenderTargets(a, b, c); }
  void STDMETHODCALLTYPE OMGetRenderTargetsAndUnorderedAccessViews(UINT a, ID3D11RenderTargetView** b, ID3D11DepthStencilView** c, UINT d, UINT e, ID3D11UnorderedAccessView** f) override { ScopedNativeTls tls; m_real->OMGetRenderTargetsAndUnorderedAccessViews(a, b, c, d, e, f); }
  void STDMETHODCALLTYPE OMGetBlendState(ID3D11BlendState** a, FLOAT b[4], UINT* c) override { ScopedNativeTls tls; m_real->OMGetBlendState(a, b, c); }
  void STDMETHODCALLTYPE OMGetDepthStencilState(ID3D11DepthStencilState** a, UINT* b) override { ScopedNativeTls tls; m_real->OMGetDepthStencilState(a, b); }
  void STDMETHODCALLTYPE SOGetTargets(UINT a, ID3D11Buffer** b) override { ScopedNativeTls tls; m_real->SOGetTargets(a, b); }
  void STDMETHODCALLTYPE RSGetState(ID3D11RasterizerState** a) override { ScopedNativeTls tls; m_real->RSGetState(a); }
  void STDMETHODCALLTYPE RSGetViewports(UINT* a, D3D11_VIEWPORT* b) override { ScopedNativeTls tls; m_real->RSGetViewports(a, b); }
  void STDMETHODCALLTYPE RSGetScissorRects(UINT* a, D3D11_RECT* b) override { ScopedNativeTls tls; m_real->RSGetScissorRects(a, b); }
  void STDMETHODCALLTYPE HSGetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView** c) override { ScopedNativeTls tls; m_real->HSGetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE HSGetShader(ID3D11HullShader** a, ID3D11ClassInstance** b, UINT* c) override { ScopedNativeTls tls; m_real->HSGetShader(a, b, c); }
  void STDMETHODCALLTYPE HSGetSamplers(UINT a, UINT b, ID3D11SamplerState** c) override { ScopedNativeTls tls; m_real->HSGetSamplers(a, b, c); }
  void STDMETHODCALLTYPE HSGetConstantBuffers(UINT a, UINT b, ID3D11Buffer** c) override { ScopedNativeTls tls; m_real->HSGetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE DSGetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView** c) override { ScopedNativeTls tls; m_real->DSGetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE DSGetShader(ID3D11DomainShader** a, ID3D11ClassInstance** b, UINT* c) override { ScopedNativeTls tls; m_real->DSGetShader(a, b, c); }
  void STDMETHODCALLTYPE DSGetSamplers(UINT a, UINT b, ID3D11SamplerState** c) override { ScopedNativeTls tls; m_real->DSGetSamplers(a, b, c); }
  void STDMETHODCALLTYPE DSGetConstantBuffers(UINT a, UINT b, ID3D11Buffer** c) override { ScopedNativeTls tls; m_real->DSGetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE CSGetShaderResources(UINT a, UINT b, ID3D11ShaderResourceView** c) override { ScopedNativeTls tls; m_real->CSGetShaderResources(a, b, c); }
  void STDMETHODCALLTYPE CSGetUnorderedAccessViews(UINT a, UINT b, ID3D11UnorderedAccessView** c) override { ScopedNativeTls tls; m_real->CSGetUnorderedAccessViews(a, b, c); }
  void STDMETHODCALLTYPE CSGetShader(ID3D11ComputeShader** a, ID3D11ClassInstance** b, UINT* c) override { ScopedNativeTls tls; m_real->CSGetShader(a, b, c); }
  void STDMETHODCALLTYPE CSGetSamplers(UINT a, UINT b, ID3D11SamplerState** c) override { ScopedNativeTls tls; m_real->CSGetSamplers(a, b, c); }
  void STDMETHODCALLTYPE CSGetConstantBuffers(UINT a, UINT b, ID3D11Buffer** c) override { ScopedNativeTls tls; m_real->CSGetConstantBuffers(a, b, c); }
  void STDMETHODCALLTYPE ClearState() override {
    ScopedNativeTls tls;
    tfx_track_clear_context_state();
    m_real->ClearState();
  }
  void STDMETHODCALLTYPE Flush() override { ScopedNativeTls tls; m_real->Flush(); }
  D3D11_DEVICE_CONTEXT_TYPE STDMETHODCALLTYPE GetType() override { ScopedNativeTls tls; return m_real->GetType(); }
  UINT STDMETHODCALLTYPE GetContextFlags() override { ScopedNativeTls tls; return m_real->GetContextFlags(); }
  HRESULT STDMETHODCALLTYPE FinishCommandList(BOOL a, ID3D11CommandList** b) override { ScopedNativeTls tls; return m_real->FinishCommandList(a, b); }

  void STDMETHODCALLTYPE CopySubresourceRegion1(ID3D11Resource* a, UINT b, UINT c, UINT d, UINT e, ID3D11Resource* f, UINT g, const D3D11_BOX* h, UINT i) override { ScopedNativeTls tls; m_real->CopySubresourceRegion1(a, b, c, d, e, f, g, h, i); }
  void STDMETHODCALLTYPE UpdateSubresource1(ID3D11Resource* a, UINT b, const D3D11_BOX* c, const void* d, UINT e, UINT f, UINT g) override { ScopedNativeTls tls; m_real->UpdateSubresource1(a, b, c, d, e, f, g); }
  void STDMETHODCALLTYPE DiscardResource(ID3D11Resource* a) override { ScopedNativeTls tls; m_real->DiscardResource(a); }
  void STDMETHODCALLTYPE DiscardView(ID3D11View* a) override { ScopedNativeTls tls; m_real->DiscardView(a); }
  void STDMETHODCALLTYPE VSSetConstantBuffers1(UINT a, UINT b, ID3D11Buffer* const* c, const UINT* d, const UINT* e) override { ScopedNativeTls tls; m_real->VSSetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE HSSetConstantBuffers1(UINT a, UINT b, ID3D11Buffer* const* c, const UINT* d, const UINT* e) override { ScopedNativeTls tls; m_real->HSSetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE DSSetConstantBuffers1(UINT a, UINT b, ID3D11Buffer* const* c, const UINT* d, const UINT* e) override { ScopedNativeTls tls; m_real->DSSetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE GSSetConstantBuffers1(UINT a, UINT b, ID3D11Buffer* const* c, const UINT* d, const UINT* e) override { ScopedNativeTls tls; m_real->GSSetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE PSSetConstantBuffers1(UINT a, UINT b, ID3D11Buffer* const* c, const UINT* d, const UINT* e) override { ScopedNativeTls tls; m_real->PSSetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE CSSetConstantBuffers1(UINT a, UINT b, ID3D11Buffer* const* c, const UINT* d, const UINT* e) override { ScopedNativeTls tls; m_real->CSSetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE VSGetConstantBuffers1(UINT a, UINT b, ID3D11Buffer** c, UINT* d, UINT* e) override { ScopedNativeTls tls; m_real->VSGetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE HSGetConstantBuffers1(UINT a, UINT b, ID3D11Buffer** c, UINT* d, UINT* e) override { ScopedNativeTls tls; m_real->HSGetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE DSGetConstantBuffers1(UINT a, UINT b, ID3D11Buffer** c, UINT* d, UINT* e) override { ScopedNativeTls tls; m_real->DSGetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE GSGetConstantBuffers1(UINT a, UINT b, ID3D11Buffer** c, UINT* d, UINT* e) override { ScopedNativeTls tls; m_real->GSGetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE PSGetConstantBuffers1(UINT a, UINT b, ID3D11Buffer** c, UINT* d, UINT* e) override { ScopedNativeTls tls; m_real->PSGetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE CSGetConstantBuffers1(UINT a, UINT b, ID3D11Buffer** c, UINT* d, UINT* e) override { ScopedNativeTls tls; m_real->CSGetConstantBuffers1(a, b, c, d, e); }
  void STDMETHODCALLTYPE SwapDeviceContextState(ID3DDeviceContextState* a, ID3DDeviceContextState** b) override { ScopedNativeTls tls; m_real->SwapDeviceContextState(a, b); }
  void STDMETHODCALLTYPE ClearView(ID3D11View* a, const FLOAT b[4], const D3D11_RECT* c, UINT d) override { ScopedNativeTls tls; m_real->ClearView(a, b, c, d); }
  void STDMETHODCALLTYPE DiscardView1(ID3D11View* a, const D3D11_RECT* b, UINT c) override { ScopedNativeTls tls; m_real->DiscardView1(a, b, c); }
};

class D3D11DeviceProxy final : public ID3D11Device1 {
  ID3D11Device1* m_real;
  std::atomic<ULONG> m_refs{1};
public:
  explicit D3D11DeviceProxy(ID3D11Device1* real) : m_real(real) {
    if (m_real) m_real->AddRef();
  }
  ~D3D11DeviceProxy() { if (m_real) m_real->Release(); }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    ScopedNativeTls tls;
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (is_d3d11_device_or_1_iid(&riid)) {
      AddRef();
      *ppv = this;
      return S_OK;
    }
    if (is_dxgi_device_iid(&riid)) {
      IDXGIDevice3* raw3 = nullptr;
      HRESULT hr = m_real->QueryInterface(__uuidof(IDXGIDevice3), (void**)&raw3);
      if (SUCCEEDED(hr) && raw3) {
        *ppv = new DxgiDeviceProxy(raw3);
        return S_OK;
      }
      return hr;
    }
    return m_real->QueryInterface(riid, ppv);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return m_refs.fetch_add(1, std::memory_order_relaxed) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r == 0) {
      ScopedNativeTls tls;
      delete this;
    }
    return r;
  }
  HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Buffer** c) override { ScopedNativeTls tls; return m_real->CreateBuffer(a, b, c); }
  HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture1D** c) override { ScopedNativeTls tls; return m_real->CreateTexture1D(a, b, c); }
  HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture2D** c) override {
    ScopedNativeTls tls;
    HRESULT hr = m_real->CreateTexture2D(a, b, c);
    if (SUCCEEDED(hr) && a && c && *c) {
      tfx_track_create_tex2d(*c, a);
      if (a->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) {
        if (trt_esram_qualify_and_alloc(a->Width, a->Height, static_cast<uint32_t>(a->Format), a->BindFlags, "D3D11_RT_DS") == 0) {
          (*c)->SetEvictionPriority(DXGI_RESOURCE_PRIORITY_MAXIMUM);
        }
      }
    }
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture3D** c) override { ScopedNativeTls tls; return m_real->CreateTexture3D(a, b, c); }
  HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource* a, const D3D11_SHADER_RESOURCE_VIEW_DESC* b, ID3D11ShaderResourceView** c) override { ScopedNativeTls tls; return m_real->CreateShaderResourceView(a, b, c); }
  HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource* a, const D3D11_UNORDERED_ACCESS_VIEW_DESC* b, ID3D11UnorderedAccessView** c) override { ScopedNativeTls tls; return m_real->CreateUnorderedAccessView(a, b, c); }
  HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource* a, const D3D11_RENDER_TARGET_VIEW_DESC* b, ID3D11RenderTargetView** c) override {
    ScopedNativeTls tls;
    const HRESULT hr = m_real->CreateRenderTargetView(a, b, c);
    if (SUCCEEDED(hr) && c && *c) tfx_track_create_rtv(*c, a, b);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource* a, const D3D11_DEPTH_STENCIL_VIEW_DESC* b, ID3D11DepthStencilView** c) override {
    ScopedNativeTls tls;
    const HRESULT hr = m_real->CreateDepthStencilView(a, b, c);
    if (SUCCEEDED(hr) && c && *c) tfx_track_create_dsv(*c, a, b);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* a, UINT b, const void* c, SIZE_T d, ID3D11InputLayout** e) override { ScopedNativeTls tls; std::lock_guard<std::mutex> lk(g_dxilconv_mu); ScopedShaderTrack tr("IL", c, d); return m_real->CreateInputLayout(a, b, c, d, e); }
  HRESULT STDMETHODCALLTYPE CreateVertexShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11VertexShader** d) override { ScopedNativeTls tls; std::lock_guard<std::mutex> lk(g_dxilconv_mu); ScopedShaderTrack tr("VS", a, b); return m_real->CreateVertexShader(a, b, c, d); }
  HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11GeometryShader** d) override { ScopedNativeTls tls; std::lock_guard<std::mutex> lk(g_dxilconv_mu); ScopedShaderTrack tr("GS", a, b); return m_real->CreateGeometryShader(a, b, c, d); }
  HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void* a, SIZE_T b, const D3D11_SO_DECLARATION_ENTRY* c, UINT d, const UINT* e, UINT f, UINT g, ID3D11ClassLinkage* h, ID3D11GeometryShader** i) override { ScopedNativeTls tls; std::lock_guard<std::mutex> lk(g_dxilconv_mu); ScopedShaderTrack tr("GSSO", a, b); return m_real->CreateGeometryShaderWithStreamOutput(a, b, c, d, e, f, g, h, i); }
  HRESULT STDMETHODCALLTYPE CreatePixelShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11PixelShader** d) override { ScopedNativeTls tls; std::lock_guard<std::mutex> lk(g_dxilconv_mu); ScopedShaderTrack tr("PS", a, b); return m_real->CreatePixelShader(a, b, c, d); }
  HRESULT STDMETHODCALLTYPE CreateHullShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11HullShader** d) override { ScopedNativeTls tls; std::lock_guard<std::mutex> lk(g_dxilconv_mu); ScopedShaderTrack tr("HS", a, b); return m_real->CreateHullShader(a, b, c, d); }
  HRESULT STDMETHODCALLTYPE CreateDomainShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11DomainShader** d) override { ScopedNativeTls tls; std::lock_guard<std::mutex> lk(g_dxilconv_mu); ScopedShaderTrack tr("DS", a, b); return m_real->CreateDomainShader(a, b, c, d); }
  HRESULT STDMETHODCALLTYPE CreateComputeShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11ComputeShader** d) override { ScopedNativeTls tls; std::lock_guard<std::mutex> lk(g_dxilconv_mu); ScopedShaderTrack tr("CS", a, b); return m_real->CreateComputeShader(a, b, c, d); }
  HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage** a) override { ScopedNativeTls tls; return m_real->CreateClassLinkage(a); }
  HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC* a, ID3D11BlendState** b) override {
    ScopedNativeTls tls;
    const HRESULT hr = m_real->CreateBlendState(a, b);
    if (SUCCEEDED(hr) && a && b && *b) tfx_track_create_blend(*b, a);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* a, ID3D11DepthStencilState** b) override {
    ScopedNativeTls tls;
    const HRESULT hr = m_real->CreateDepthStencilState(a, b);
    if (SUCCEEDED(hr) && a && b && *b) tfx_track_create_dss(*b, a);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC* a, ID3D11RasterizerState** b) override {
    ScopedNativeTls tls;
    const HRESULT hr = m_real->CreateRasterizerState(a, b);
    if (SUCCEEDED(hr) && a && b && *b) tfx_track_create_rs(*b, a);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC* a, ID3D11SamplerState** b) override { ScopedNativeTls tls; return m_real->CreateSamplerState(a, b); }
  HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* a, ID3D11Query** b) override { ScopedNativeTls tls; return m_real->CreateQuery(a, b); }
  HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC* a, ID3D11Predicate** b) override { ScopedNativeTls tls; return m_real->CreatePredicate(a, b); }
  HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC* a, ID3D11Counter** b) override { ScopedNativeTls tls; return m_real->CreateCounter(a, b); }
  HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT a, ID3D11DeviceContext** b) override { ScopedNativeTls tls; return m_real->CreateDeferredContext(a, b); }
  HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE a, REFIID b, void** c) override { ScopedNativeTls tls; return m_real->OpenSharedResource(a, b, c); }
  HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT a, UINT* b) override { ScopedNativeTls tls; return m_real->CheckFormatSupport(a, b); }
  HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT a, UINT b, UINT* c) override { ScopedNativeTls tls; return m_real->CheckMultisampleQualityLevels(a, b, c); }
  void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* a) override { ScopedNativeTls tls; m_real->CheckCounterInfo(a); }
  HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC* a, D3D11_COUNTER_TYPE* b, UINT* c, LPSTR d, UINT* e, LPSTR f, UINT* g, LPSTR h, UINT* i) override { ScopedNativeTls tls; return m_real->CheckCounter(a, b, c, d, e, f, g, h, i); }
  HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE a, void* b, UINT c) override { ScopedNativeTls tls; return m_real->CheckFeatureSupport(a, b, c); }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a, UINT* b, void* c) override { ScopedNativeTls tls; return m_real->GetPrivateData(a, b, c); }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a, UINT b, const void* c) override { ScopedNativeTls tls; return m_real->SetPrivateData(a, b, c); }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a, const IUnknown* b) override { ScopedNativeTls tls; return m_real->SetPrivateDataInterface(a, b); }
  D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { ScopedNativeTls tls; return m_real->GetFeatureLevel(); }
  UINT STDMETHODCALLTYPE GetCreationFlags() override { ScopedNativeTls tls; return m_real->GetCreationFlags(); }
  HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override {
    ScopedNativeTls tls;
    const HRESULT hr = m_real->GetDeviceRemovedReason();
    if (hr != S_OK) {
      record_gfx_hr("device_removed", static_cast<u32>(hr));
    }
    return hr;
  }
  void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** a) override {
    ScopedNativeTls tls;
    if (!a) return;
    *a = nullptr;
    ID3D11DeviceContext* raw = nullptr;
    m_real->GetImmediateContext(&raw);
    if (raw) {
      *a = reinterpret_cast<ID3D11DeviceContext*>(wrap_real_d3d11_context(raw));
      raw->Release();
    }
  }
  HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT a) override { ScopedNativeTls tls; return m_real->SetExceptionMode(a); }
  UINT STDMETHODCALLTYPE GetExceptionMode() override { ScopedNativeTls tls; return m_real->GetExceptionMode(); }
  void STDMETHODCALLTYPE GetImmediateContext1(ID3D11DeviceContext1** a) override {
    ScopedNativeTls tls;
    if (!a) return;
    *a = nullptr;
    ID3D11DeviceContext1* raw = nullptr;
    m_real->GetImmediateContext1(&raw);
    if (raw) {
      *a = reinterpret_cast<ID3D11DeviceContext1*>(wrap_real_d3d11_context(raw));
      raw->Release();
    }
  }
  HRESULT STDMETHODCALLTYPE CreateDeferredContext1(UINT a, ID3D11DeviceContext1** b) override { ScopedNativeTls tls; return m_real->CreateDeferredContext1(a, b); }
  HRESULT STDMETHODCALLTYPE CreateBlendState1(const D3D11_BLEND_DESC1* a, ID3D11BlendState1** b) override {
    ScopedNativeTls tls;
    const HRESULT hr = m_real->CreateBlendState1(a, b);
    if (SUCCEEDED(hr) && a && b && *b) tfx_track_create_blend(*b, a);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateRasterizerState1(const D3D11_RASTERIZER_DESC1* a, ID3D11RasterizerState1** b) override {
    ScopedNativeTls tls;
    const HRESULT hr = m_real->CreateRasterizerState1(a, b);
    if (SUCCEEDED(hr) && a && b && *b) tfx_track_create_rs(*b, a);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CreateDeviceContextState(UINT a, const D3D_FEATURE_LEVEL* b, UINT c, UINT d, REFIID e, D3D_FEATURE_LEVEL* f, ID3DDeviceContextState** g) override { ScopedNativeTls tls; return m_real->CreateDeviceContextState(a, b, c, d, e, f, g); }
  HRESULT STDMETHODCALLTYPE OpenSharedResource1(HANDLE a, REFIID b, void** c) override { ScopedNativeTls tls; return m_real->OpenSharedResource1(a, b, c); }
  HRESULT STDMETHODCALLTYPE OpenSharedResourceByName(LPCWSTR a, DWORD b, REFIID c, void** d) override { ScopedNativeTls tls; return m_real->OpenSharedResourceByName(a, b, c, d); }
};

static void* wrap_real_d3d11_device(void* raw_dev) {
  if (!raw_dev) return nullptr;
  ID3D11Device1* dev1 = nullptr;
  auto* unk = reinterpret_cast<IUnknown*>(raw_dev);
  if (SUCCEEDED(unk->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1)) && dev1) {
    auto* proxy = new D3D11DeviceProxy(dev1);
    dev1->Release();  // D3D11DeviceProxy constructor AddRef'd dev1
    return proxy;
  }
  return retain_com_object(raw_dev);
}

static void* wrap_real_d3d11_context(void* raw_ctx) {
  if (!raw_ctx) return nullptr;
  ID3D11DeviceContext1* ctx1 = nullptr;
  auto* unk = reinterpret_cast<IUnknown*>(raw_ctx);
  if (SUCCEEDED(unk->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&ctx1)) && ctx1) {
    auto* proxy = new D3D11DeviceContextProxy(ctx1);
    ctx1->Release();  // D3D11DeviceContextProxy constructor AddRef'd ctx1
    return proxy;
  }
  return retain_com_object(raw_ctx);
}
#else
// Offline COM proxies used on non-_WIN32 hosts (tests/test_d3d) so D3D11
// resource/draw tracking runs cleanly through guest vtable calls.
struct offline_d3d11_device_proxy {
  const void** vtbl;
  void* real_dev;
  std::atomic<u32> refcount;
};

struct offline_d3d11_context_proxy {
  const void** vtbl;
  void* real_ctx;
  std::atomic<u32> refcount;
};

static void* wrap_offline_d3d11_device(void* real_dev);
static void* wrap_offline_d3d11_context(void* real_ctx);

static void* offline_com_slot(void* real_obj, u32 idx) {
  if (!real_obj) return nullptr;
  const auto vt = *static_cast<const void***>(real_obj);
  return vt ? const_cast<void*>(vt[idx]) : nullptr;
}

template <u32 Slot>
int TRT_GUEST_ABI offline_dev_fwd_int(void* self, uintptr_t a1, uintptr_t a2,
                                      uintptr_t a3, uintptr_t a4, uintptr_t a5,
                                      uintptr_t a6, uintptr_t a7, uintptr_t a8,
                                      uintptr_t a9) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, Slot);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, uintptr_t, uintptr_t, uintptr_t,
                                      uintptr_t, uintptr_t, uintptr_t,
                                      uintptr_t, uintptr_t, uintptr_t);
  return reinterpret_cast<fn_t>(fn)(p->real_dev, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

int TRT_GUEST_ABI offline_dev_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return TRT_E_NOINTERFACE;
  *ppv = nullptr;
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  if (!riid ||
      guid_eq(riid, 0x00000000u, 0x0000, 0x0000, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46) ||
      guid_eq(riid, 0xDB6F6DDBu, 0xAC77, 0x4E88, 0x82,0x53,0x81,0x9D,0xF9,0xBB,0xF1,0x40) ||
      guid_eq(riid, 0xA04BFB29u, 0x08EF, 0x43D6, 0xA4,0x9C,0xA9,0xBD,0xBD,0xCB,0xE6,0x86)) {
    p->refcount.fetch_add(1, std::memory_order_relaxed);
    *ppv = self;
    return 0;
  }
  void* fn = offline_com_slot(p->real_dev, 0);
  if (!fn) return TRT_E_NOINTERFACE;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  return reinterpret_cast<fn_t>(fn)(p->real_dev, riid, ppv);
}

u32 TRT_GUEST_ABI offline_dev_addref(void* self) {
  return static_cast<offline_d3d11_device_proxy*>(self)->refcount.fetch_add(1, std::memory_order_relaxed) + 1;
}

u32 TRT_GUEST_ABI offline_dev_release(void* self) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  const u32 rem = p->refcount.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (rem == 0) {
    if (void* fn = offline_com_slot(p->real_dev, 2)) {
      using fn_t = u32 (TRT_GUEST_ABI *)(void*);
      reinterpret_cast<fn_t>(fn)(p->real_dev);
    }
    delete p;
  }
  return rem;
}

int TRT_GUEST_ABI offline_dev_CreateTexture2D(void* self, const void* desc,
                                              const void* init, void** out) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 5);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, const void*, void**);
  const int hr = reinterpret_cast<fn_t>(fn)(p->real_dev, desc, init, out);
  if (hr == 0 && desc && out && *out) tfx_track_create_tex2d(*out, desc);
  return hr;
}

int TRT_GUEST_ABI offline_dev_CreateRTV(void* self, void* res,
                                        const void* desc, void** out) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 9);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, void*, const void*, void**);
  const int hr = reinterpret_cast<fn_t>(fn)(p->real_dev, res, desc, out);
  if (hr == 0 && out && *out) tfx_track_create_rtv(*out, res, desc);
  return hr;
}

int TRT_GUEST_ABI offline_dev_CreateDSV(void* self, void* res,
                                        const void* desc, void** out) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 10);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, void*, const void*, void**);
  const int hr = reinterpret_cast<fn_t>(fn)(p->real_dev, res, desc, out);
  if (hr == 0 && out && *out) tfx_track_create_dsv(*out, res, desc);
  return hr;
}

int TRT_GUEST_ABI offline_dev_CreateBlend(void* self, const void* desc, void** out) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 20);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  const int hr = reinterpret_cast<fn_t>(fn)(p->real_dev, desc, out);
  if (hr == 0 && desc && out && *out) tfx_track_create_blend(*out, desc);
  return hr;
}

int TRT_GUEST_ABI offline_dev_CreateDSS(void* self, const void* desc, void** out) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 21);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  const int hr = reinterpret_cast<fn_t>(fn)(p->real_dev, desc, out);
  if (hr == 0 && desc && out && *out) tfx_track_create_dss(*out, desc);
  return hr;
}

int TRT_GUEST_ABI offline_dev_CreateRS(void* self, const void* desc, void** out) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 22);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  const int hr = reinterpret_cast<fn_t>(fn)(p->real_dev, desc, out);
  if (hr == 0 && desc && out && *out) tfx_track_create_rs(*out, desc);
  return hr;
}

void TRT_GUEST_ABI offline_dev_GetImmediateContext(void* self, void** out) {
  if (!out) return;
  *out = nullptr;
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 40);
  if (!fn) return;
  using fn_t = void (TRT_GUEST_ABI *)(void*, void**);
  void* raw = nullptr;
  reinterpret_cast<fn_t>(fn)(p->real_dev, &raw);
  if (raw) {
    *out = wrap_offline_d3d11_context(raw);
    if (void* rel = offline_com_slot(raw, 2)) {
      using rel_t = u32 (TRT_GUEST_ABI *)(void*);
      reinterpret_cast<rel_t>(rel)(raw);
    }
  }
}

void TRT_GUEST_ABI offline_dev_GetImmediateContext1(void* self, void** out) {
  if (!out) return;
  *out = nullptr;
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 43);
  if (!fn) return;
  using fn_t = void (TRT_GUEST_ABI *)(void*, void**);
  void* raw = nullptr;
  reinterpret_cast<fn_t>(fn)(p->real_dev, &raw);
  if (raw) {
    *out = wrap_offline_d3d11_context(raw);
    if (void* rel = offline_com_slot(raw, 2)) {
      using rel_t = u32 (TRT_GUEST_ABI *)(void*);
      reinterpret_cast<rel_t>(rel)(raw);
    }
  }
}

int TRT_GUEST_ABI offline_dev_CreateBlend1(void* self, const void* desc, void** out) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 45);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  const int hr = reinterpret_cast<fn_t>(fn)(p->real_dev, desc, out);
  if (hr == 0 && desc && out && *out) tfx_track_create_blend(*out, desc);
  return hr;
}

int TRT_GUEST_ABI offline_dev_CreateRS1(void* self, const void* desc, void** out) {
  auto* p = static_cast<offline_d3d11_device_proxy*>(self);
  void* fn = offline_com_slot(p->real_dev, 46);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  const int hr = reinterpret_cast<fn_t>(fn)(p->real_dev, desc, out);
  if (hr == 0 && desc && out && *out) tfx_track_create_rs(*out, desc);
  return hr;
}

const void* g_offline_d3d11_device_vtbl[50] = {
    (const void*)&offline_dev_qi,                     // 0
    (const void*)&offline_dev_addref,                 // 1
    (const void*)&offline_dev_release,                // 2
    (const void*)&offline_dev_fwd_int<3>,             // 3 CreateBuffer
    (const void*)&offline_dev_fwd_int<4>,             // 4 CreateTexture1D
    (const void*)&offline_dev_CreateTexture2D,        // 5
    (const void*)&offline_dev_fwd_int<6>,             // 6 CreateTexture3D
    (const void*)&offline_dev_fwd_int<7>,             // 7 CreateShaderResourceView
    (const void*)&offline_dev_fwd_int<8>,             // 8 CreateUnorderedAccessView
    (const void*)&offline_dev_CreateRTV,              // 9
    (const void*)&offline_dev_CreateDSV,              // 10
    (const void*)&offline_dev_fwd_int<11>,            // 11
    (const void*)&offline_dev_fwd_int<12>,            // 12
    (const void*)&offline_dev_fwd_int<13>,            // 13
    (const void*)&offline_dev_fwd_int<14>,            // 14
    (const void*)&offline_dev_fwd_int<15>,            // 15
    (const void*)&offline_dev_fwd_int<16>,            // 16
    (const void*)&offline_dev_fwd_int<17>,            // 17
    (const void*)&offline_dev_fwd_int<18>,            // 18
    (const void*)&offline_dev_fwd_int<19>,            // 19
    (const void*)&offline_dev_CreateBlend,            // 20
    (const void*)&offline_dev_CreateDSS,              // 21
    (const void*)&offline_dev_CreateRS,               // 22
    (const void*)&offline_dev_fwd_int<23>,            // 23
    (const void*)&offline_dev_fwd_int<24>,            // 24
    (const void*)&offline_dev_fwd_int<25>,            // 25
    (const void*)&offline_dev_fwd_int<26>,            // 26
    (const void*)&offline_dev_fwd_int<27>,            // 27
    (const void*)&offline_dev_fwd_int<28>,            // 28
    (const void*)&offline_dev_fwd_int<29>,            // 29
    (const void*)&offline_dev_fwd_int<30>,            // 30
    (const void*)&offline_dev_fwd_int<31>,            // 31
    (const void*)&offline_dev_fwd_int<32>,            // 32
    (const void*)&offline_dev_fwd_int<33>,            // 33
    (const void*)&offline_dev_fwd_int<34>,            // 34
    (const void*)&offline_dev_fwd_int<35>,            // 35
    (const void*)&offline_dev_fwd_int<36>,            // 36
    (const void*)&offline_dev_fwd_int<37>,            // 37
    (const void*)&offline_dev_fwd_int<38>,            // 38
    (const void*)&offline_dev_fwd_int<39>,            // 39
    (const void*)&offline_dev_GetImmediateContext,    // 40
    (const void*)&offline_dev_fwd_int<41>,            // 41
    (const void*)&offline_dev_fwd_int<42>,            // 42
    (const void*)&offline_dev_GetImmediateContext1,   // 43
    (const void*)&offline_dev_fwd_int<44>,            // 44
    (const void*)&offline_dev_CreateBlend1,           // 45
    (const void*)&offline_dev_CreateRS1,              // 46
    (const void*)&offline_dev_fwd_int<47>,            // 47
    (const void*)&offline_dev_fwd_int<48>,            // 48
    (const void*)&offline_dev_fwd_int<49>,            // 49
};

template <u32 Slot>
int TRT_GUEST_ABI offline_ctx_fwd_int(void* self, uintptr_t a1, uintptr_t a2,
                                      uintptr_t a3, uintptr_t a4, uintptr_t a5,
                                      uintptr_t a6, uintptr_t a7, uintptr_t a8,
                                      uintptr_t a9) {
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  void* fn = offline_com_slot(p->real_ctx, Slot);
  if (!fn) return TRT_E_NOTIMPL;
  using fn_t = int (TRT_GUEST_ABI *)(void*, uintptr_t, uintptr_t, uintptr_t,
                                      uintptr_t, uintptr_t, uintptr_t,
                                      uintptr_t, uintptr_t, uintptr_t);
  return reinterpret_cast<fn_t>(fn)(p->real_ctx, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

int TRT_GUEST_ABI offline_ctx_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return TRT_E_NOINTERFACE;
  *ppv = nullptr;
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (!riid ||
      guid_eq(riid, 0x00000000u, 0x0000, 0x0000, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46) ||
      guid_eq(riid, 0x1841E5C8u, 0x16B0, 0x489B, 0xBC,0xC8,0x44,0xCF,0xB0,0xD5,0xDE,0xAE) ||  // ID3D11DeviceChild
      guid_eq(riid, 0xC0BFA96Cu, 0xE089, 0x44FB, 0x8E,0xAF,0x26,0xF8,0x79,0x61,0x90,0xDA) ||  // ID3D11DeviceContext
      guid_eq(riid, 0xBB2C6FAAu, 0xB5FB, 0x4082, 0x8E,0x6B,0x38,0x8B,0x8C,0xFA,0x90,0xE1)) {  // ID3D11DeviceContext1
    p->refcount.fetch_add(1, std::memory_order_relaxed);
    *ppv = self;
    return 0;
  }
  void* fn = offline_com_slot(p->real_ctx, 0);
  if (!fn) return TRT_E_NOINTERFACE;
  using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  return reinterpret_cast<fn_t>(fn)(p->real_ctx, riid, ppv);
}

u32 TRT_GUEST_ABI offline_ctx_addref(void* self) {
  return static_cast<offline_d3d11_context_proxy*>(self)->refcount.fetch_add(1, std::memory_order_relaxed) + 1;
}

u32 TRT_GUEST_ABI offline_ctx_release(void* self) {
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  const u32 rem = p->refcount.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (rem == 0) {
    if (void* fn = offline_com_slot(p->real_ctx, 2)) {
      using fn_t = u32 (TRT_GUEST_ABI *)(void*);
      reinterpret_cast<fn_t>(fn)(p->real_ctx);
    }
    delete p;
  }
  return rem;
}

void TRT_GUEST_ABI offline_ctx_GetDevice(void* self, void** out) {
  if (!out) return;
  *out = nullptr;
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  void* fn = offline_com_slot(p->real_ctx, 3);
  if (!fn) return;
  using fn_t = void (TRT_GUEST_ABI *)(void*, void**);
  void* raw = nullptr;
  reinterpret_cast<fn_t>(fn)(p->real_ctx, &raw);
  if (raw) {
    *out = wrap_offline_d3d11_device(raw);
    if (void* rel = offline_com_slot(raw, 2)) {
      using rel_t = u32 (TRT_GUEST_ABI *)(void*);
      reinterpret_cast<rel_t>(rel)(raw);
    }
  }
}

void TRT_GUEST_ABI offline_ctx_DrawIndexed(void* self, u32 ic, u32 si, i32 bv) {
  tfx_track_draw_call(ic, true, false);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 12)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32, u32, i32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, ic, si, bv);
  }
}

void TRT_GUEST_ABI offline_ctx_Draw(void* self, u32 vc, u32 sv) {
  tfx_track_draw_call(vc, false, false);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 13)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32, u32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, vc, sv);
  }
}

void TRT_GUEST_ABI offline_ctx_DrawIndexedInstanced(void* self, u32 ic, u32 inst,
                                                    u32 si, i32 bv, u32 sinst) {
  tfx_track_draw_call(ic, true, false);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 20)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32, u32, u32, i32, u32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, ic, inst, si, bv, sinst);
  }
}

void TRT_GUEST_ABI offline_ctx_DrawInstanced(void* self, u32 vc, u32 inst,
                                             u32 sv, u32 sinst) {
  tfx_track_draw_call(vc, false, false);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 21)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, vc, inst, sv, sinst);
  }
}

void TRT_GUEST_ABI offline_ctx_IASetPrimitiveTopology(void* self, u32 topo) {
  tfx_track_ia_set_topology(topo);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 24)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, topo);
  }
}

void TRT_GUEST_ABI offline_ctx_OMSetRenderTargets(void* self, u32 num,
                                                  void* const* rtvs, void* dsv) {
  tfx_track_om_set_render_targets(num, rtvs, dsv);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 33)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32, void* const*, void*);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, num, rtvs, dsv);
  }
}

void TRT_GUEST_ABI offline_ctx_OMSetRenderTargetsUAV(void* self, u32 num_rtv,
                                                     void* const* rtvs, void* dsv,
                                                     u32 uav_start, u32 num_uav,
                                                     void* const* uavs, const u32* counts) {
  tfx_track_om_set_render_targets(num_rtv, rtvs, dsv);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 34)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32, void* const*, void*, u32, u32, void* const*, const u32*);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, num_rtv, rtvs, dsv, uav_start, num_uav, uavs, counts);
  }
}

void TRT_GUEST_ABI offline_ctx_OMSetBlendState(void* self, void* bs,
                                               const float factor[4], u32 mask) {
  tfx_track_om_set_blend(bs);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 35)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, void*, const float*, u32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, bs, factor, mask);
  }
}

void TRT_GUEST_ABI offline_ctx_OMSetDSS(void* self, void* dss, u32 ref) {
  tfx_track_om_set_dss(dss);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 36)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, void*, u32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, dss, ref);
  }
}

void TRT_GUEST_ABI offline_ctx_DrawAuto(void* self) {
  tfx_track_draw_call(0, false, true);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 38)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*);
    reinterpret_cast<fn_t>(fn)(p->real_ctx);
  }
}

void TRT_GUEST_ABI offline_ctx_DrawIndexedIndirect(void* self, void* buf, u32 off) {
  tfx_track_draw_call(0, true, true);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 39)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, void*, u32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, buf, off);
  }
}

void TRT_GUEST_ABI offline_ctx_DrawIndirect(void* self, void* buf, u32 off) {
  tfx_track_draw_call(0, false, true);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 40)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, void*, u32);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, buf, off);
  }
}

void TRT_GUEST_ABI offline_ctx_RSSetState(void* self, void* rs) {
  tfx_track_rs_set_state(rs);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 43)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, void*);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, rs);
  }
}

void TRT_GUEST_ABI offline_ctx_RSSetViewports(void* self, u32 num, const void* vps) {
  tfx_track_rs_set_viewports(num, vps);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 44)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32, const void*);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, num, vps);
  }
}

void TRT_GUEST_ABI offline_ctx_RSSetScissors(void* self, u32 num, const void* rects) {
  tfx_track_rs_set_scissors(num, rects);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 45)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, u32, const void*);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, num, rects);
  }
}

void TRT_GUEST_ABI offline_ctx_ClearDSV(void* self, void* dsv, u32 flags,
                                        float depth, u8 stencil) {
  tfx_track_clear_dsv(dsv, flags, depth);
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 53)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, void*, u32, float, u8);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, dsv, flags, depth, stencil);
  }
}

void TRT_GUEST_ABI offline_ctx_SetResourceMinLOD(void* self, void* res, float lod) {
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 55)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*, void*, float);
    reinterpret_cast<fn_t>(fn)(p->real_ctx, res, lod);
  }
}

float TRT_GUEST_ABI offline_ctx_GetResourceMinLOD(void* self, void* res) {
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 56)) {
    using fn_t = float (TRT_GUEST_ABI *)(void*, void*);
    return reinterpret_cast<fn_t>(fn)(p->real_ctx, res);
  }
  return 0.0f;
}

void TRT_GUEST_ABI offline_ctx_ClearState(void* self) {
  tfx_track_clear_context_state();
  auto* p = static_cast<offline_d3d11_context_proxy*>(self);
  if (void* fn = offline_com_slot(p->real_ctx, 110)) {
    using fn_t = void (TRT_GUEST_ABI *)(void*);
    reinterpret_cast<fn_t>(fn)(p->real_ctx);
  }
}

const void* g_offline_d3d11_context_vtbl[134] = {
    (const void*)&offline_ctx_qi,                       // 0
    (const void*)&offline_ctx_addref,                   // 1
    (const void*)&offline_ctx_release,                  // 2
    (const void*)&offline_ctx_GetDevice,                // 3
    (const void*)&offline_ctx_fwd_int<4>,               // 4
    (const void*)&offline_ctx_fwd_int<5>,               // 5
    (const void*)&offline_ctx_fwd_int<6>,               // 6
    (const void*)&offline_ctx_fwd_int<7>,               // 7
    (const void*)&offline_ctx_fwd_int<8>,               // 8
    (const void*)&offline_ctx_fwd_int<9>,               // 9
    (const void*)&offline_ctx_fwd_int<10>,              // 10
    (const void*)&offline_ctx_fwd_int<11>,              // 11
    (const void*)&offline_ctx_DrawIndexed,              // 12
    (const void*)&offline_ctx_Draw,                     // 13
    (const void*)&offline_ctx_fwd_int<14>,              // 14
    (const void*)&offline_ctx_fwd_int<15>,              // 15
    (const void*)&offline_ctx_fwd_int<16>,              // 16
    (const void*)&offline_ctx_fwd_int<17>,              // 17
    (const void*)&offline_ctx_fwd_int<18>,              // 18
    (const void*)&offline_ctx_fwd_int<19>,              // 19
    (const void*)&offline_ctx_DrawIndexedInstanced,     // 20
    (const void*)&offline_ctx_DrawInstanced,            // 21
    (const void*)&offline_ctx_fwd_int<22>,              // 22
    (const void*)&offline_ctx_fwd_int<23>,              // 23
    (const void*)&offline_ctx_IASetPrimitiveTopology,   // 24
    (const void*)&offline_ctx_fwd_int<25>,              // 25
    (const void*)&offline_ctx_fwd_int<26>,              // 26
    (const void*)&offline_ctx_fwd_int<27>,              // 27
    (const void*)&offline_ctx_fwd_int<28>,              // 28
    (const void*)&offline_ctx_fwd_int<29>,              // 29
    (const void*)&offline_ctx_fwd_int<30>,              // 30
    (const void*)&offline_ctx_fwd_int<31>,              // 31
    (const void*)&offline_ctx_fwd_int<32>,              // 32
    (const void*)&offline_ctx_OMSetRenderTargets,       // 33
    (const void*)&offline_ctx_OMSetRenderTargetsUAV,    // 34
    (const void*)&offline_ctx_OMSetBlendState,          // 35
    (const void*)&offline_ctx_OMSetDSS,                 // 36
    (const void*)&offline_ctx_fwd_int<37>,              // 37
    (const void*)&offline_ctx_DrawAuto,                 // 38
    (const void*)&offline_ctx_DrawIndexedIndirect,      // 39
    (const void*)&offline_ctx_DrawIndirect,             // 40
    (const void*)&offline_ctx_fwd_int<41>,              // 41
    (const void*)&offline_ctx_fwd_int<42>,              // 42
    (const void*)&offline_ctx_RSSetState,               // 43
    (const void*)&offline_ctx_RSSetViewports,           // 44
    (const void*)&offline_ctx_RSSetScissors,            // 45
    (const void*)&offline_ctx_fwd_int<46>,              // 46
    (const void*)&offline_ctx_fwd_int<47>,              // 47
    (const void*)&offline_ctx_fwd_int<48>,              // 48
    (const void*)&offline_ctx_fwd_int<49>,              // 49
    (const void*)&offline_ctx_fwd_int<50>,              // 50
    (const void*)&offline_ctx_fwd_int<51>,              // 51
    (const void*)&offline_ctx_fwd_int<52>,              // 52
    (const void*)&offline_ctx_ClearDSV,                 // 53
    (const void*)&offline_ctx_fwd_int<54>,              // 54
    (const void*)&offline_ctx_SetResourceMinLOD,        // 55
    (const void*)&offline_ctx_GetResourceMinLOD,        // 56
    (const void*)&offline_ctx_fwd_int<57>,              // 57
    (const void*)&offline_ctx_fwd_int<58>,              // 58
    (const void*)&offline_ctx_fwd_int<59>,              // 59
    (const void*)&offline_ctx_fwd_int<60>,              // 60
    (const void*)&offline_ctx_fwd_int<61>,              // 61
    (const void*)&offline_ctx_fwd_int<62>,              // 62
    (const void*)&offline_ctx_fwd_int<63>,              // 63
    (const void*)&offline_ctx_fwd_int<64>,              // 64
    (const void*)&offline_ctx_fwd_int<65>,              // 65
    (const void*)&offline_ctx_fwd_int<66>,              // 66
    (const void*)&offline_ctx_fwd_int<67>,              // 67
    (const void*)&offline_ctx_fwd_int<68>,              // 68
    (const void*)&offline_ctx_fwd_int<69>,              // 69
    (const void*)&offline_ctx_fwd_int<70>,              // 70
    (const void*)&offline_ctx_fwd_int<71>,              // 71
    (const void*)&offline_ctx_fwd_int<72>,              // 72
    (const void*)&offline_ctx_fwd_int<73>,              // 73
    (const void*)&offline_ctx_fwd_int<74>,              // 74
    (const void*)&offline_ctx_fwd_int<75>,              // 75
    (const void*)&offline_ctx_fwd_int<76>,              // 76
    (const void*)&offline_ctx_fwd_int<77>,              // 77
    (const void*)&offline_ctx_fwd_int<78>,              // 78
    (const void*)&offline_ctx_fwd_int<79>,              // 79
    (const void*)&offline_ctx_fwd_int<80>,              // 80
    (const void*)&offline_ctx_fwd_int<81>,              // 81
    (const void*)&offline_ctx_fwd_int<82>,              // 82
    (const void*)&offline_ctx_fwd_int<83>,              // 83
    (const void*)&offline_ctx_fwd_int<84>,              // 84
    (const void*)&offline_ctx_fwd_int<85>,              // 85
    (const void*)&offline_ctx_fwd_int<86>,              // 86
    (const void*)&offline_ctx_fwd_int<87>,              // 87
    (const void*)&offline_ctx_fwd_int<88>,              // 88
    (const void*)&offline_ctx_fwd_int<89>,              // 89
    (const void*)&offline_ctx_fwd_int<90>,              // 90
    (const void*)&offline_ctx_fwd_int<91>,              // 91
    (const void*)&offline_ctx_fwd_int<92>,              // 92
    (const void*)&offline_ctx_fwd_int<93>,              // 93
    (const void*)&offline_ctx_fwd_int<94>,              // 94
    (const void*)&offline_ctx_fwd_int<95>,              // 95
    (const void*)&offline_ctx_fwd_int<96>,              // 96
    (const void*)&offline_ctx_fwd_int<97>,              // 97
    (const void*)&offline_ctx_fwd_int<98>,              // 98
    (const void*)&offline_ctx_fwd_int<99>,              // 99
    (const void*)&offline_ctx_fwd_int<100>,             // 100
    (const void*)&offline_ctx_fwd_int<101>,             // 101
    (const void*)&offline_ctx_fwd_int<102>,             // 102
    (const void*)&offline_ctx_fwd_int<103>,             // 103
    (const void*)&offline_ctx_fwd_int<104>,             // 104
    (const void*)&offline_ctx_fwd_int<105>,             // 105
    (const void*)&offline_ctx_fwd_int<106>,             // 106
    (const void*)&offline_ctx_fwd_int<107>,             // 107
    (const void*)&offline_ctx_fwd_int<108>,             // 108
    (const void*)&offline_ctx_fwd_int<109>,             // 109
    (const void*)&offline_ctx_ClearState,               // 110
    (const void*)&offline_ctx_fwd_int<111>,             // 111
    (const void*)&offline_ctx_fwd_int<112>,             // 112
    (const void*)&offline_ctx_fwd_int<113>,             // 113
    (const void*)&offline_ctx_fwd_int<114>,             // 114
    (const void*)&offline_ctx_fwd_int<115>,             // 115
    (const void*)&offline_ctx_fwd_int<116>,             // 116
    (const void*)&offline_ctx_fwd_int<117>,             // 117
    (const void*)&offline_ctx_fwd_int<118>,             // 118
    (const void*)&offline_ctx_fwd_int<119>,             // 119
    (const void*)&offline_ctx_fwd_int<120>,             // 120
    (const void*)&offline_ctx_fwd_int<121>,             // 121
    (const void*)&offline_ctx_fwd_int<122>,             // 122
    (const void*)&offline_ctx_fwd_int<123>,             // 123
    (const void*)&offline_ctx_fwd_int<124>,             // 124
    (const void*)&offline_ctx_fwd_int<125>,             // 125
    (const void*)&offline_ctx_fwd_int<126>,             // 126
    (const void*)&offline_ctx_fwd_int<127>,             // 127
    (const void*)&offline_ctx_fwd_int<128>,             // 128
    (const void*)&offline_ctx_fwd_int<129>,             // 129
    (const void*)&offline_ctx_fwd_int<130>,             // 130
    (const void*)&offline_ctx_fwd_int<131>,             // 131
    (const void*)&offline_ctx_fwd_int<132>,             // 132
    (const void*)&offline_ctx_fwd_int<133>,             // 133
};

static void* wrap_offline_d3d11_device(void* real_dev) {
  if (!real_dev) return nullptr;
  retain_com_object(real_dev);
  auto* p = new offline_d3d11_device_proxy();
  p->vtbl = g_offline_d3d11_device_vtbl;
  p->real_dev = real_dev;
  p->refcount.store(1, std::memory_order_relaxed);
  return p;
}

static void* wrap_offline_d3d11_context(void* real_ctx) {
  if (!real_ctx) return nullptr;
  retain_com_object(real_ctx);
  auto* p = new offline_d3d11_context_proxy();
  p->vtbl = g_offline_d3d11_context_vtbl;
  p->real_ctx = real_ctx;
  p->refcount.store(1, std::memory_order_relaxed);
  return p;
}
#endif

// --- IDXGIFactory ---
int TRT_GUEST_ABI fake_EnumAdapters(void* self, u32 index, void** adapter) {
  (void)self;
  void* slot = g_real_vtbl_slot(7);
  if (slot && g_hooks.factory) {
    if (!adapter) return TRT_E_INVALIDARG;
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, void**);
    void* raw = nullptr;
    const int hr = ((fn_t)slot)(g_hooks.factory, index, &raw);
    if (hr == 0 && raw) {
#if defined(_WIN32)
      *adapter = wrap_real_adapter(raw);
#else
      *adapter = raw;
#endif
    } else {
      *adapter = nullptr;
    }
    return hr;
  }
  if (!adapter) return TRT_E_INVALIDARG;
  if (index == 0) {
    *adapter = &g_offline_adapter_obj;
    adp_addref(&g_offline_adapter_obj);
    return 0;
  }
  *adapter = nullptr;
  return (int)0x887A0002u;  // DXGI_ERROR_NOT_FOUND
}
int TRT_GUEST_ABI fake_MakeWindowAssociation(void*, void*, u32) { return 0; }
int TRT_GUEST_ABI fake_GetWindowAssociation(void*, void**) { return TRT_E_NOTIMPL; }
// IDXGIFactory::CreateSwapChain(pDevice, pDesc, ppSwapChain)
int TRT_GUEST_ABI fake_CreateSwapChain(void* self, void* device, void* desc,
                                       void** swapchain) {
  (void)self;
  const u32* d = (const u32*)desc;
  const u32 w = d ? d[0] : 0;
  const u32 h = d ? d[1] : 0;
  const u32 fmt = d ? d[4] : 87;
  const u32 cnt = d ? d[10] : 2;
  char line[160];
  snprintf(line, sizeof(line),
           "trt: IDXGIFactory::CreateSwapChain(%ux%u fmt=%u cnt=%u) -> out=%p",
           w, h, fmt, cnt, (void*)swapchain);
  trt_core_log(line);
  return create_swapchain_impl(device, w, h, fmt, cnt, d ? d[15] : 3,
                               swapchain, desktop_swapchain_window(d),
                               d ? swapchain_sampling{d[7], d[8]} : swapchain_sampling{});
}
int TRT_GUEST_ABI fake_CreateSoftwareAdapter(void*, void*, void**) { return TRT_E_NOTIMPL; }

// --- IDXGIFactory1 ---
int TRT_GUEST_ABI fake_EnumAdapters1(void* self, u32 index, void** adapter) {
  (void)self;
  void* slot = g_real_vtbl_slot(12);
  if (slot && g_hooks.factory) {
    if (!adapter) return TRT_E_INVALIDARG;
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, void**);
    void* raw = nullptr;
    const int hr = ((fn_t)slot)(g_hooks.factory, index, &raw);
    if (hr == 0 && raw) {
#if defined(_WIN32)
      *adapter = wrap_real_adapter(raw);
#else
      *adapter = raw;
#endif
    } else {
      *adapter = nullptr;
    }
    return hr;
  }
  if (!adapter) return TRT_E_INVALIDARG;
  if (index == 0) {
    *adapter = &g_offline_adapter_obj;
    adp_addref(&g_offline_adapter_obj);
    return 0;
  }
  *adapter = nullptr;
  return (int)0x887A0002u;
}
int TRT_GUEST_ABI fake_IsCurrent(void*) { return 1; }

// --- IDXGIFactory2 ---
int TRT_GUEST_ABI fake_IsWindowedStereoEnabled(void*) { return 0; }
int TRT_GUEST_ABI fake_CreateSwapChainForHwnd(void* self, void* device, void* hwnd,
                                void* desc, void* fullscreen_desc, void* restrict_info,
                                void** swapchain) {
  (void)self; (void)fullscreen_desc; (void)restrict_info;
  const u32* d = (const u32*)desc;
  const u32 w = d ? d[0] : 0;
  const u32 h = d ? d[1] : 0;
  const u32 fmt = d ? d[2] : 87;
  const u32 cnt = d ? d[7] : 2;
  char line[192];
  snprintf(line, sizeof(line),
           "trt: CreateSwapChainForHwnd(%ux%u fmt=%u cnt=%u) -> out=%p",
           w, h, fmt, cnt, (void*)swapchain);
  trt_core_log(line);
  return create_swapchain_impl(device, w, h, fmt, cnt, d ? d[9] : 3, swapchain, hwnd,
                               d ? swapchain_sampling{d[4], d[5]} : swapchain_sampling{});
}
int TRT_GUEST_ABI fake_CreateSwapChainForCoreWindow(void* self, void* device,
                                                   void* core_window, const void* desc,
                                                   void* restrict_info, void** swapchain) {
  // IDXGIFactory2 declares fullscreen_desc only for CreateSwapChainForHwnd.
  (void)self; (void)core_window; (void)restrict_info;
  const u32* d = (const u32*)desc;
  return create_swapchain_impl(device, d ? d[0] : 0, d ? d[1] : 0,
                               d ? d[2] : 87, d ? d[7] : 2, d ? d[9] : 3, swapchain, nullptr,
                               d ? swapchain_sampling{d[4], d[5]} : swapchain_sampling{});
}
int TRT_GUEST_ABI fake_GetSharedResourceAdapterLuid(void*, void*, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_RegisterStereoStatusWindow(void*, u32, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_RegisterStereoStatusEvent(void*, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_UnregisterStereoStatus(void*, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_RegisterOcclusionStatusWindow(void*, u32, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_RegisterOcclusionStatusEvent(void*, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_UnregisterOcclusionStatus(void*, void*) { return TRT_E_NOTIMPL; }
int TRT_GUEST_ABI fake_CreateSwapChainForComposition(void* self, void* device, void* desc,
                                        void* restrict_info, void** swapchain) {
  (void)self; (void)restrict_info;
  const u32* d = (const u32*)desc;
  return create_swapchain_impl(device, d ? d[0] : 0, d ? d[1] : 0,
                               d ? d[2] : 87, d ? d[7] : 2, d ? d[9] : 3, swapchain, nullptr,
                               d ? swapchain_sampling{d[4], d[5]} : swapchain_sampling{});
}

// --- IDXGIFactory3 / IDXGIFactory4 / IDXGIFactory5 / IDXGIFactory6 ---------
u32 TRT_GUEST_ABI fake_GetCreationFlags(void*) { return 0; }
int TRT_GUEST_ABI fake_EnumAdapterByLuid(void* self, u64 luid, const void* riid, void** out) {
  (void)luid; (void)riid;
  void* slot = g_real_vtbl_slot(26);
  if (slot && g_hooks.factory6) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u64, const void*, void**);
    return ((fn_t)slot)(g_hooks.factory6, luid, riid, out);
  }
  return fake_EnumAdapters1(self, 0, out);
}
int TRT_GUEST_ABI fake_EnumWarpAdapter(void* self, const void* riid, void** out) {
  (void)riid;
  void* slot = g_real_vtbl_slot(27);
  if (slot && g_hooks.factory6) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
    return ((fn_t)slot)(g_hooks.factory6, riid, out);
  }
  return fake_EnumAdapters1(self, 0, out);
}
int TRT_GUEST_ABI fake_CheckFeatureSupport(void*, u32 feature, void* data, u32 sz) {
  if (!data || sz < 4) return TRT_E_INVALIDARG;
  if (feature == 0) {
    *(u32*)data = 0;  // DXGI_FEATURE_PRESENT_ALLOW_TEARING: unsupported on CoreWindow
    return 0;
  }
  return TRT_E_INVALIDARG;
}
int TRT_GUEST_ABI fake_EnumAdapterByGpuPreference(void* self, u32 idx, u32 pref,
                                                 const void* riid, void** out) {
  (void)pref; (void)riid;
  void* slot = g_real_vtbl_slot(29);
  if (slot && g_hooks.factory6) {
    using fn_t = int (TRT_GUEST_ABI *)(void*, u32, u32, const void*, void**);
    return ((fn_t)slot)(g_hooks.factory6, idx, pref, riid, out);
  }
  return fake_EnumAdapters1(self, idx, out);
}

// ---- IDXGIFactory7 (SDK dxgi1_6.h; IID a4966eed-76db-44da-84c1-ee9a7afb20a8)
// The QI accepts the Factory7 IID (is_factory_iid), so the vtbl MUST cover
// its slots — a 30-slot table handed to a Factory7 QI is the exact BUG-1
// class (call off the end of the vtbl). Adapters never change under the
// runtime (one RDNA2 SoC), so register=success+cookie, unregister=S_OK.
int TRT_GUEST_ABI fake_RegisterAdaptersChangedEvent(void*, void* hEvent, u32* cookie) {
  static std::atomic<u32> s_cookie{1};
  if (cookie) *cookie = s_cookie.fetch_add(1);
  (void)hEvent;
  return 0;  // S_OK
}
int TRT_GUEST_ABI fake_UnregisterAdaptersChangedEvent(void*, u32) { return 0; }

// IDXGIFactory7 vtable: 32 slots
const void* g_factory_vtbl[32] = {
    (const void*)&fake_QueryInterface,                  // 0
    (const void*)&fake_AddRef,                          // 1
    (const void*)&fake_Release,                         // 2
    (const void*)&fake_SetPrivateData,                  // 3
    (const void*)&fake_SetPrivateDataInterface,         // 4
    (const void*)&fake_GetPrivateData,                  // 5
    (const void*)&fake_GetParent,                       // 6
    (const void*)&fake_EnumAdapters,                    // 7
    (const void*)&fake_MakeWindowAssociation,           // 8
    (const void*)&fake_GetWindowAssociation,            // 9
    (const void*)&fake_CreateSwapChain,                 // 10
    (const void*)&fake_CreateSoftwareAdapter,           // 11
    (const void*)&fake_EnumAdapters1,                   // 12
    (const void*)&fake_IsCurrent,                       // 13
    (const void*)&fake_IsWindowedStereoEnabled,         // 14
    (const void*)&fake_CreateSwapChainForHwnd,          // 15
    (const void*)&fake_CreateSwapChainForCoreWindow,    // 16
    (const void*)&fake_GetSharedResourceAdapterLuid,    // 17
    (const void*)&fake_RegisterStereoStatusWindow,      // 18
    (const void*)&fake_RegisterStereoStatusEvent,       // 19
    (const void*)&fake_UnregisterStereoStatus,          // 20
    (const void*)&fake_RegisterOcclusionStatusWindow,   // 21
    (const void*)&fake_RegisterOcclusionStatusEvent,    // 22
    (const void*)&fake_UnregisterOcclusionStatus,       // 23
    (const void*)&fake_CreateSwapChainForComposition,   // 24
    (const void*)&fake_GetCreationFlags,                // 25
    (const void*)&fake_EnumAdapterByLuid,               // 26
    (const void*)&fake_EnumWarpAdapter,                 // 27
    (const void*)&fake_CheckFeatureSupport,             // 28
    (const void*)&fake_EnumAdapterByGpuPreference,      // 29
    (const void*)&fake_RegisterAdaptersChangedEvent,    // 30 IDXGIFactory7
    (const void*)&fake_UnregisterAdaptersChangedEvent,  // 31 IDXGIFactory7
};
// ABI pins (the TRIANGLE-GATE rule): a vtbl serves exactly the interface
// versions whose slot count it covers. SDK: IDXGIFactory2=25, Factory3=26,
// Factory4=27, Factory5=28 (+CheckFeatureSupport), Factory6=30, Factory7=32.
static_assert(sizeof(g_factory_vtbl) / sizeof(g_factory_vtbl[0]) == 32,
              "factory vtbl must cover IDXGIFactory7 (32 slots)");

// SDK: IDXGIOutput=11, Output1=23, Output2=24, Output3=25, Output4=26,
// Output5=27, Output6=29.
static_assert(sizeof(g_offline_output_vtbl) / sizeof(g_offline_output_vtbl[0]) == 29,
              "output vtbl must cover IDXGIOutput6 (29 slots)");
static_assert(sizeof(g_offline_adapter_vtbl) / sizeof(g_offline_adapter_vtbl[0]) == 19,
              "adapter vtbl must cover IDXGIAdapter4 (19 slots)");

fake_factory g_factory_obj = {g_factory_vtbl, 1};

int TRT_GUEST_ABI get_factory_parent(void*, const void* riid, void** parent) {
  if (!parent) return TRT_E_INVALIDARG;
  if (!riid) {
    *parent = nullptr;
    return TRT_E_INVALIDARG;
  }
  return fake_QueryInterface(&g_factory_obj, riid, parent);
}

} // namespace

extern "C" {


// D3D11CreateDevice(adapter, driver, sw, flags, levels, count, sdk, device,
//                    level, context)
extern "C" int TRT_GUEST_ABI trt_D3D11CreateDevice(void* adapter, u32 driver_type, void* software,
                          u32 flags, const void* feature_levels,
                          u32 feature_level_count, u32 sdk_version,
                          void** out_device, u32* out_level, void** out_context) {
  gap_trace_record("D3D11CreateDevice");
  g_d3d11_devices.fetch_add(1, std::memory_order_relaxed);
  // .215 DIAG: Sekiro silent death -- does the game reach D3D11 device creation?
  {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d: D3D11CreateDevice ENTRY driver_type=%u flags=0x%x",
             driver_type, flags);
    trt_core_log(line);
  }
  (void)adapter; (void)driver_type; (void)software; (void)flags;
  (void)sdk_version;
  if (!g_hooks.device || !g_hooks.context) {
    char line[160];
    snprintf(line, sizeof(line),
             "trt: D3D11CreateDevice - no host device (host not ready?)");
    trt_core_log(line);
    record_gfx_hr("d3d11_createdevice", 0x887A0004u);
    return 0x887A0004;  // DXGI_ERROR_UNSUPPORTED
  }
  u32 negotiated = 0;
  const int hr = trt_apply_fl_contract(feature_levels, feature_level_count,
                                       &negotiated);
  if (hr != 0) {
    record_gfx_hr("d3d11_createdevice", static_cast<u32>(hr));
    return hr;
  }
#if defined(_WIN32)
  if (out_device) *out_device = wrap_real_d3d11_device(g_hooks.device);
  if (out_context) *out_context = wrap_real_d3d11_context(g_hooks.context);
#else
  if (out_device) *out_device = wrap_offline_d3d11_device(g_hooks.device);
  if (out_context) *out_context = wrap_offline_d3d11_context(g_hooks.context);
#endif
  if (out_level) *out_level = negotiated;
  if (trt_telemetry_progress) trt_telemetry_progress("device11");
  return 0;  // S_OK
}

extern "C" u64 trt_telemetry_presents(void) {
  return g_d3d11_visible_presents.load(std::memory_order_relaxed);
}

// FNA guests present the host swapchain from their own thread and never go
// through the bridge proxy, so their frames never reached record_present().
// The FNA3D D3D11 driver calls this after a successful host-adopted
// Present; it is exactly record_present() for a real present (flags 0:
// FNA passes 0 or DXGI_PRESENT_ALLOW_TEARING, never DXGI_PRESENT_TEST).
extern "C" void trt_telemetry_note_present(int hr) {
  record_present(0, hr);
}

// D3D11CreateDeviceAndSwapChain(... , out_swapchain, out_device, out_level,
//                                 out_context)
extern "C" int TRT_GUEST_ABI trt_D3D11CreateDeviceAndSwapChain(void* adapter, u32 driver_type,
                                       void* software, u32 flags,
                                       const void* feature_levels,
                                       u32 feature_level_count, u32 sdk_version,
                                       void* swapchain_desc, void** out_swapchain,
                                       void** out_device, u32* out_level,
                                       void** out_context) {
  if (out_swapchain) *out_swapchain = nullptr;
  if (out_device) *out_device = nullptr;
  if (out_context) *out_context = nullptr;
  u32 level = 0;
  const int hr = trt_D3D11CreateDevice(adapter, driver_type, software, flags,
                                       feature_levels, feature_level_count,
                                       sdk_version, nullptr, &level, nullptr);
  if (hr != 0) return hr;

  if (out_swapchain) {
    // DXGI_SWAP_CHAIN_DESC, using the same layout as IDXGIFactory::CreateSwapChain.
    const auto* desc = static_cast<const u32*>(swapchain_desc);
    const int result = create_swapchain_impl(g_hooks.device, desc ? desc[0] : 0,
        desc ? desc[1] : 0, desc ? desc[4] : 0, desc ? desc[10] : 0,
        desc ? desc[15] : 3, out_swapchain, desktop_swapchain_window(desc),
        desc ? swapchain_sampling{desc[7], desc[8]} : swapchain_sampling{});
    if (result < 0) {
      record_gfx_hr("d3d11_createdevice", static_cast<u32>(result));
      return result;
    }
  }

  // Publish references only after both parts have succeeded.
#if defined(_WIN32)
  if (out_device) *out_device = wrap_real_d3d11_device(g_hooks.device);
  if (out_context) *out_context = wrap_real_d3d11_context(g_hooks.context);
#else
  if (out_device) *out_device = wrap_offline_d3d11_device(g_hooks.device);
  if (out_context) *out_context = wrap_offline_d3d11_context(g_hooks.context);
#endif
  if (out_level) *out_level = level;
  return 0;
}

// CreateDXGIFactory* return an HRESULT (S_OK) and hand the factory out
// through the out parameter - returning the pointer itself is a classic
// mistake and the guest reads it as a failing HRESULT.
extern "C" int TRT_GUEST_ABI trt_CreateDXGIFactory(void* riid, void** out_factory) {
  trt_core_log("d3d: CreateDXGIFactory called");
  return fake_QueryInterface(&g_factory_obj, riid, out_factory);
}

extern "C" int TRT_GUEST_ABI trt_CreateDXGIFactory1(void* riid, void** out_factory) {
  return trt_CreateDXGIFactory(riid, out_factory);
}

// CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory) — 3 args!
extern "C" int TRT_GUEST_ABI trt_CreateDXGIFactory2(u32 flags, void* riid,
                                                   void** out_factory) {
  (void)flags;
  return trt_CreateDXGIFactory(riid, out_factory);
}

extern "C" int TRT_GUEST_ABI trt_DXGIGetDebugInterface1(u32 flags, void* riid,
                                                       void** out_debug) {
  (void)riid;
  if (out_debug) *out_debug = nullptr;
  char line[128];
  snprintf(line, sizeof(line),
           "trt: DXGIGetDebugInterface1(flags=%u) -> E_NOINTERFACE "
           "(debug layer unavailable)",
           flags);
  trt_core_log(line);
  return TRT_E_NOINTERFACE;
}

extern "C" int TRT_GUEST_ABI trt_DXGIDeclareAdapterRemovalSupport(void) {
  return 0;  // S_OK (AppContainer runtime adapter pinning handled by CoreWindow)
}

extern "C" int TRT_GUEST_ABI trt_D3D11On12CreateDevice(
    void* device, u32 flags, const void* levels, u32 level_count,
    void* const* queues, u32 num_queues, u32 node_mask,
    void** out_device, void** out_ctx, u32* out_level) {
  if (g_hooks.d3d11on12_create) {
    return g_hooks.d3d11on12_create(device, flags, levels, level_count, queues,
                                    num_queues, node_mask, out_device, out_ctx,
                                    out_level);
  }
  if (out_device) *out_device = nullptr;
  if (out_ctx) *out_ctx = nullptr;
  trt_core_log("trt: D3D11On12CreateDevice -> E_NOTIMPL "
               "(host D3D11On12 hook not bound)");
  return TRT_E_NOTIMPL;
}

const trt_named_fn k_d3d11_fns[] = {
    {"D3D11CreateDevice", (void*)&trt_D3D11CreateDevice},
    {"D3D11CreateDeviceAndSwapChain",
     (void*)&trt_D3D11CreateDeviceAndSwapChain},
    {"D3D11On12CreateDevice", (void*)&trt_D3D11On12CreateDevice},
};

const trt_named_fn k_dxgi_fns[] = {
    {"CreateDXGIFactory", (void*)&trt_CreateDXGIFactory},
    {"CreateDXGIFactory1", (void*)&trt_CreateDXGIFactory1},
    {"CreateDXGIFactory2", (void*)&trt_CreateDXGIFactory2},
    {"DXGIGetDebugInterface1", (void*)&trt_DXGIGetDebugInterface1},
    {"DXGIDeclareAdapterRemovalSupport",
     (void*)&trt_DXGIDeclareAdapterRemovalSupport},
};


void trt_gpu_set_hooks(const trt_gpu_hooks* hooks) {
  if (hooks) g_hooks = *hooks;
}

void trt_gpu_set_record_stats(const trt_record_stats* stats) {
  if (!stats) return;
  std::lock_guard<std::mutex> lock(g_record_stats_mu);
  g_record_stats = *stats;
}

void trt_gpu_get_record_stats(trt_record_stats* stats) {
  if (!stats) return;
  std::lock_guard<std::mutex> lock(g_record_stats_mu);
  *stats = g_record_stats;
}

const trt_gpu_hooks* trt_gpu_hooks_get(void) { return &g_hooks; }

// Preflight answers: what the host can actually present or create right now.
int trt_gpu_host_device_present(void) {
  return (g_hooks.device && g_hooks.context) ? 1 : 0;
}
int trt_gpu_host_d3d12_present(void) { return g_hooks.d3d12_device ? 1 : 0; }
int trt_gpu_host_swapchain_present(void) {
  return (g_hooks.swapchain || g_hooks.d3d12_swapchain) ? 1 : 0;
}

int trt_gpu_d3d11_uses_stable_backbuffer(u32 buffer_count, u32 swap_effect) {
  return buffer_count == 1 || swap_effect == 0 /* DXGI_SWAP_EFFECT_DISCARD */;
}

u32 trt_gpu_count_lit_rgb32(const void* pixels, u32 width, u32 height, u32 row_pitch) {
  if (!pixels || width > row_pitch / 4u) return 0;
  const auto* row = static_cast<const u8*>(pixels);
  u32 lit = 0;
  for (u32 y = 0; y < height; ++y, row += row_pitch) {
    for (u32 x = 0; x < width; ++x) {
      const auto* rgb = row + x * 4u;
      if (rgb[0] > 12 || rgb[1] > 12 || rgb[2] > 12) ++lit;
    }
  }
  return lit;
}

void trt_gpu_reset_render_stats(void) {
  g_output_mode_changes_logged.store(0, std::memory_order_relaxed);
  g_d3d11_devices.store(0, std::memory_order_relaxed);
  g_d3d11_swapchains.store(0, std::memory_order_relaxed);
  g_d3d11_buffers.store(0, std::memory_order_relaxed);
  g_d3d11_presents.store(0, std::memory_order_relaxed);
  g_d3d11_visible_presents.store(0, std::memory_order_relaxed);
  g_d3d11_last_present.store(0, std::memory_order_relaxed);
  g_d3d11_swap_effect.store(3, std::memory_order_relaxed);
  g_d3d11_buffer_count.store(2, std::memory_order_relaxed);
  g_d3d11_stable_backbuffer.store(0, std::memory_order_relaxed);
  g_d3d11_sample_count.store(1, std::memory_order_relaxed);
  g_d3d11_sample_quality.store(0, std::memory_order_relaxed);
  g_d3d11_guest_format = 0;
  g_d3d11_width.store(0);
  g_d3d11_height.store(0);
  g_d3d11_hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_resize_stats_mutex);
    g_resize_stats = {};
  }
  {
    std::lock_guard<std::mutex> lock(g_tfx_mu);
    g_tfx_stats = {};
    g_tfx_camera_reported = false;
    g_tfx_camera_log_state = 0;
  }
  {
    std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
    g_tfx_forced_headroom_active = false;
    g_tfx_forced_headroom_ms = 0.0f;
    g_tfx_adaptive_cooldown_ns = TRT_TFX_ADAPTIVE_COOLDOWN_NS;
  }
  g_tfx_allocated_bytes.store(0, std::memory_order_relaxed);
  tfx_reset_all_tracking();
  reset_guest_fg_and_pacer();
}

void trt_gpu_set_tfx_config(const trt_tfx_settings* cfg) {
  {
    std::lock_guard<std::mutex> lock(g_tfx_mu);
    if (!cfg) {
      g_tfx_override = {};
      g_tfx_override_set.store(false, std::memory_order_release);
      g_tfx_track_active.store(false, std::memory_order_release);
      g_tfx_hud_disabled.store(false, std::memory_order_release);
    } else {
      g_tfx_override.enabled = cfg->enabled != 0;
      g_tfx_override.mode = cfg->mode;
      g_tfx_override.internal_width = cfg->internal_width;
      g_tfx_override.internal_height = cfg->internal_height;
      g_tfx_override.sharpness = cfg->sharpness < 0 ? 0 : (cfg->sharpness > 100 ? 100 : cfg->sharpness);
      g_tfx_override.disable_frame_gen = cfg->disable_frame_gen != 0;
      g_tfx_override.disable_depth = cfg->disable_depth != 0;
      g_tfx_override.disable_hud = cfg->disable_hud != 0;
      g_tfx_override.disable_camera = cfg->disable_camera != 0;
      g_tfx_override.fg_override = cfg->fg_override;
      g_tfx_override_set.store(true, std::memory_order_release);
      g_tfx_track_active.store(trt_tfx_fg_active(g_tfx_override), std::memory_order_release);
      g_tfx_hud_disabled.store(g_tfx_override.disable_hud, std::memory_order_release);
    }
    g_tfx_camera_reported = false;
    g_tfx_camera_log_state = 0;
  }
  tfx_reset_frame_and_log_state();
  reset_guest_fg_and_pacer();
}

void trt_gpu_get_tfx_config(trt_tfx_settings* out) {
  if (!out) return;
  const trt_tfx_config cfg = active_tfx_config();
  out->enabled = cfg.enabled ? 1 : 0;
  out->mode = cfg.mode;
  out->internal_width = cfg.internal_width;
  out->internal_height = cfg.internal_height;
  out->sharpness = cfg.sharpness;
  out->disable_frame_gen = cfg.disable_frame_gen ? 1 : 0;
  out->disable_depth = cfg.disable_depth ? 1 : 0;
  out->disable_hud = cfg.disable_hud ? 1 : 0;
  out->disable_camera = cfg.disable_camera ? 1 : 0;
  out->fg_override = cfg.fg_override;
}

int trt_gpu_tfx_is_enabled(void) {
  return active_tfx_config().enabled ? 1 : 0;
}

int trt_gpu_tfx_fg_is_active(void) {
  const trt_tfx_config cfg = active_tfx_config();
  if (!trt_tfx_fg_active(cfg)) return 0;
  std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
  return g_tfx_adaptive.disabled ? 0 : 1;
}

void trt_gpu_set_tfx_allocated_bytes(u64 bytes) {
  g_tfx_allocated_bytes.store(bytes, std::memory_order_relaxed);
}

void trt_gpu_report_tfx_timing(float fg_gpu_ms, float guest_gpu_ms) {
  std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
  if (fg_gpu_ms >= 0.0f) g_tfx_reported_fg_ms = fg_gpu_ms;
  if (guest_gpu_ms >= 0.0f) g_tfx_reported_gpu_ms = guest_gpu_ms;
}

void trt_gpu_set_tfx_forced_headroom(int active, float headroom_ms) {
  std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
  g_tfx_forced_headroom_active = (active != 0);
  g_tfx_forced_headroom_ms = headroom_ms;
}

void trt_gpu_set_tfx_adaptive_cooldown_ms(u32 cooldown_ms) {
  std::lock_guard<std::mutex> lock(g_guest_pacer_mu);
  g_tfx_adaptive_cooldown_ns =
      cooldown_ms ? static_cast<i64>(cooldown_ms) * 1'000'000LL
                  : TRT_TFX_ADAPTIVE_COOLDOWN_NS;
  g_tfx_adaptive.cooldown_ns = g_tfx_adaptive_cooldown_ns;
}

void trt_gpu_get_tfx_stats(trt_tfx_stats* stats) {
  if (!stats) return;
  const trt_tfx_config cfg = active_tfx_config();
  {
    std::lock_guard<std::mutex> lock(g_tfx_mu);
    *stats = g_tfx_stats;
  }
  stats->enabled = cfg.enabled ? 1u : 0u;
  stats->requested_mode = static_cast<u32>(cfg.mode);
  stats->sharpness = static_cast<u32>(cfg.sharpness);
  if (!cfg.enabled) stats->active_pass = TRT_TFX_PASS_NONE;
  stats->allocated_bytes = g_tfx_allocated_bytes.load(std::memory_order_relaxed);
  stats->fg_override_mode = static_cast<u32>(cfg.fg_override);
  stats->profile_fg_enabled = cfg.profile_fg_enabled ? 1u : 0u;
  stats->profile_fg_depth_mode = static_cast<u32>(cfg.profile_depth_mode);
#if defined(__clang__) || defined(__GNUC__)
  if (trt_settings_tfx_profile_reason_str) {
    const char* r = trt_settings_tfx_profile_reason_str();
    snprintf(stats->profile_fg_reason, sizeof(stats->profile_fg_reason), "%s",
             (r && r[0]) ? r : "");
  }
#endif
  {
    std::lock_guard<std::mutex> plock(g_guest_pacer_mu);
    const bool fg_pol = trt_tfx_fg_active(cfg);
    stats->fg_adaptive_disabled = g_tfx_adaptive.disabled ? 1u : 0u;
    stats->frame_gen_enabled = (fg_pol && !g_tfx_adaptive.disabled) ? 1u : 0u;
    stats->fg_disable_count = g_tfx_adaptive.disable_count;
    stats->fg_reenable_count = g_tfx_adaptive.reenable_count;
    stats->last_headroom_ms = g_tfx_adaptive.last_headroom_ms;
    stats->last_fg_cost_ms = g_tfx_adaptive.last_fg_cost_ms;
    stats->last_guest_frame_ms = g_tfx_adaptive.last_guest_frame_ms;
    stats->pacing_samples = g_tfx_pacer.display_samples;
    stats->pacing_jitter_max_ms = static_cast<float>(g_tfx_pacer.max_jitter_ms);
    stats->pacing_jitter_avg_ms =
        g_tfx_pacer.display_samples
            ? static_cast<float>(g_tfx_pacer.sum_jitter_ms /
                                 static_cast<double>(g_tfx_pacer.display_samples))
            : 0.0f;
    snprintf(stats->fg_adaptive_reason, sizeof(stats->fg_adaptive_reason), "%s",
             g_tfx_adaptive.reason ? g_tfx_adaptive.reason : "ok");
  }
}

void trt_gpu_derive_tfx_camera_from_of(
    const u32* of_packed, u32 of_w, u32 of_h, u32 img_w, u32 img_h,
    u32 row_pitch_bytes, const trt_tfx_rect* hud_rects, u32 hud_rect_count,
    int camera_disabled, int scene_changed, trt_tfx_camera_result* out) {
  trt_tfx_camera_result res{};
  const trt_tfx_config cfg = active_tfx_config();
  const bool disabled = (camera_disabled != 0) || cfg.disable_camera;

  if (disabled) {
    res.active = 0u;
    res.fallback = 1u;
    snprintf(res.reason, sizeof(res.reason), "disabled");
  } else if (!of_packed && scene_changed == 0) {
    res.active = 0u;
    res.fallback = 1u;
    snprintf(res.reason, sizeof(res.reason), "readback-unavailable");
  } else {
    trt_tfx_camera_rect crects[TRT_TFX_MAX_HUD_RECTS]{};
    const u32 rc = (hud_rects && hud_rect_count > 0u)
                       ? (hud_rect_count > TRT_TFX_MAX_HUD_RECTS ? TRT_TFX_MAX_HUD_RECTS : hud_rect_count)
                       : 0u;
    for (u32 r = 0u; r < rc; ++r) {
      crects[r] = {hud_rects[r].x, hud_rects[r].y, hud_rects[r].width, hud_rects[r].height};
    }
    const trt_tfx_camera_estimate est = trt_tfx_estimate_camera_motion(
        of_packed, of_w, of_h, img_w, img_h, row_pitch_bytes,
        rc ? crects : nullptr, rc, scene_changed != 0);
    res.block_count = est.total_blocks;
    res.inlier_ratio = est.inlier_ratio;
    if (est.reliable) {
      res.active = 1u;
      res.fallback = 0u;
      res.mv_px_x = est.mv_px_x;
      res.mv_px_y = est.mv_px_y;
      res.mv_uv_x = est.mv_uv_x;
      res.mv_uv_y = est.mv_uv_y;
      snprintf(res.reason, sizeof(res.reason), "ok");
    } else {
      res.active = 0u;
      res.fallback = 1u;
      snprintf(res.reason, sizeof(res.reason), "%s", est.reason ? est.reason : "unreliable");
    }
  }

  char log_msg[224] = {};
  {
    std::lock_guard<std::mutex> lock(g_tfx_mu);
    g_tfx_camera_reported = true;
    g_tfx_stats.camera_enabled = disabled ? 0u : 1u;
    g_tfx_stats.camera_active = res.active;
    g_tfx_stats.camera_fallback_per_pixel = res.fallback;
    g_tfx_stats.camera_mv_x = res.mv_px_x;
    g_tfx_stats.camera_mv_y = res.mv_px_y;
    g_tfx_stats.camera_inlier_ratio = res.inlier_ratio;
    g_tfx_stats.camera_samples = res.block_count;
    snprintf(g_tfx_stats.camera_reason, sizeof(g_tfx_stats.camera_reason), "%s", res.reason);

    if (res.active != 0u && g_tfx_camera_log_state != 1) {
      g_tfx_camera_log_state = 1;
      snprintf(log_msg, sizeof(log_msg),
               "tfx: FG camera motion active (mv=(%.2f,%.2f)px inliers=%.0f%% blocks=%u)",
               res.mv_px_x, res.mv_px_y, res.inlier_ratio * 100.0f, res.block_count);
    } else if (res.active == 0u && !disabled && g_tfx_camera_log_state != 2) {
      g_tfx_camera_log_state = 2;
      snprintf(log_msg, sizeof(log_msg),
               "tfx: no reliable camera motion (%s, inliers=%.0f%%, blocks=%u) -> per-pixel flow",
               res.reason, res.inlier_ratio * 100.0f, res.block_count);
    }
  }
  if (log_msg[0]) trt_core_log(log_msg);
  if (out) *out = res;
}

void trt_gpu_get_resize_stats(trt_gpu_resize_stats* stats) {
  if (!stats) return;
  std::lock_guard<std::mutex> lock(g_resize_stats_mutex);
  *stats = g_resize_stats;
}

void trt_gpu_get_render_stats(trt_gpu_render_stats* stats) {
  if (!stats) return;
  stats->d3d11_device_calls = g_d3d11_devices.load(std::memory_order_relaxed);
  stats->d3d11_swapchains = g_d3d11_swapchains.load(std::memory_order_relaxed);
  stats->d3d11_get_buffer_calls = g_d3d11_buffers.load(std::memory_order_relaxed);
  stats->d3d11_present_calls = g_d3d11_presents.load(std::memory_order_relaxed);
  stats->d3d11_successful_presents = g_d3d11_visible_presents.load(std::memory_order_relaxed);
  stats->d3d11_last_present_result = g_d3d11_last_present.load(std::memory_order_relaxed);
  stats->d3d11_swap_effect = g_d3d11_swap_effect.load(std::memory_order_relaxed);
  stats->d3d11_buffer_count = g_d3d11_buffer_count.load(std::memory_order_relaxed);
  stats->d3d11_stable_backbuffer = g_d3d11_stable_backbuffer.load(std::memory_order_relaxed);
  stats->d3d11_sample_count = g_d3d11_sample_count.load(std::memory_order_relaxed);
  stats->d3d11_sample_quality = g_d3d11_sample_quality.load(std::memory_order_relaxed);
  stats->d3d11_width = g_d3d11_width.load(std::memory_order_relaxed);
  stats->d3d11_height = g_d3d11_height.load(std::memory_order_relaxed);
}

int trt_bridge_register_d3d(void) {
  // ---- dwmapi: the DWM compositor surface UnityPlayer asks for.
  // On Xbox UWP DWM is the system compositor; DwmGetWindowAttribute is
  // desktop-only there too, but UnityPlayer boots with the query. v0:
  // a named no-op answer (attribute unknown -> E_INVALIDARG-shaped), the
  // API's own failure value, never silent.
  //
  // ABI WARNING (measured live, Ultra Pool): every fn here is CALLED BY THE
  // GUEST with Win64 convention. A plain SysV lambda reads its args from
  // rdi/rsi (garbage — Win64 passed them in rcx/rdx; the log showed
  // attr=4306832 instead of 0x21) AND clobbers rdi/rsi/r10/r11 on return —
  // nonvolatile registers in Win64. The caller's object pointer became
  // stack garbage and the next frame dereferenced a non-canonical address
  // (SIGSEGV si_code=SI_KERNEL). All bridge-side guest-called fns must be
  // TRT_GUEST_ABI (ms_abi) — the macro exists for exactly this.
  static const trt_named_fn k_dwm_fns[] = {
      // This Vista/Windows 7 compositor scheduling switch is unsupported on
      // modern Windows. The guest cannot change the Xbox compositor's policy.
      {"DwmEnableMMCSS", (void*)+[](i32) TRT_GUEST_ABI -> i32 {
         return (i32)0x80004001u;  // E_NOTIMPL
       }, TRT_IMPL_NAMED_SILENT},
      {"DwmGetWindowAttribute",
       (void*)+[](u64 hwnd, u32 attr, void* out, u32 cap) TRT_GUEST_ABI -> i32 {
         if (attr == 9 /* DWMWA_EXTENDED_FRAME_BOUNDS */ && out && cap >= 16) {
           i32 w = 0, h = 0;
           trt_user32_client_size(reinterpret_cast<void*>(hwnd), &w, &h);
           if (w <= 0 || h <= 0) { w = 1920; h = 1080; }
           i32* r = reinterpret_cast<i32*>(out);
           r[0] = 0; r[1] = 0; r[2] = w; r[3] = h;
           return 0;
         }
         if ((attr == 1 /* DWMWA_NCRENDERING_ENABLED */ ||
              attr == 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */) && out && cap >= 4) {
           *reinterpret_cast<u32*>(out) = 1;
           return 0;
         }
         char line[128];
         snprintf(line, sizeof(line),
                  "dwm: DwmGetWindowAttribute(attr=%u) -> E_INVALIDARG "
                  "(no DWM attribute surface: fail-visible)", attr);
         trt_core_log(line);
         return (int)0x80070057;
       }},
      {"DwmSetWindowAttribute",
       (void*)+[](u64 hwnd, u32 attr, const void* val, u32 cap) TRT_GUEST_ABI -> i32 {
         (void)hwnd; (void)val; (void)cap;
         if (attr == 2 || attr == 3 || attr == 4 || attr == 13 || attr == 20 ||
             (attr >= 33 && attr <= 36)) {
           return 0;  // S_OK: harmless window styling / theme attributes accepted
         }
         char line[128];
         snprintf(line, sizeof(line),
                  "dwm: DwmSetWindowAttribute(attr=%u) -> E_INVALIDARG "
                  "(no DWM attribute surface: fail-visible)", attr);
         trt_core_log(line);
         return (int)0x80070057;
       }},
      {"DwmGetColorizationColor",
       (void*)+[](u32* color, int* opaque) TRT_GUEST_ABI -> i32 {
         if (color) *color = 0xff0078d7u;  // Windows desktop theme accent color
         if (opaque) *opaque = 1;
         return 0;
       }},
      {"DwmEnableBlurBehindWindow",
       (void*)+[](u64 hwnd, const void* bb) TRT_GUEST_ABI -> i32 {
         (void)hwnd; (void)bb;
         trt_core_log("dwm: DwmEnableBlurBehindWindow -> E_NOTIMPL "
                      "(no DWM blur surface on console UWP; fail-visible)");
         return (int)0x80004001;  // E_NOTIMPL
       }},
      {"DwmFlush",
       (void*)+[](void) TRT_GUEST_ABI -> i32 {
         return 0;  // S_OK (composition frame paced via DXGI Present)
       }},
      {"DwmIsCompositionEnabled",
       (void*)+[](int* enabled) TRT_GUEST_ABI -> i32 {
         if (!enabled) return (int)0x80070057;
         *enabled = 1;
         return 0;
       }},
      {"DwmExtendFrameIntoClientArea",
       (void*)+[](u64 hwnd, const void* margins) TRT_GUEST_ABI -> i32 {
         (void)hwnd; (void)margins;
         return 0;
       }},
      {"DwmDefWindowProc",
       (void*)+[](u64 hwnd, u32 msg, u64 wparam, i64 lparam, i64* res) TRT_GUEST_ABI -> int {
         (void)hwnd; (void)msg; (void)wparam; (void)lparam;
         if (res) *res = 0;
         return 0;
       }},
  };
  trt_module_register("dwmapi.dll", TRT_ROUTE_BUILTIN, k_dwm_fns,
                      (int)(sizeof(k_dwm_fns) / sizeof(k_dwm_fns[0])));
  trt_module_register("d3d11.dll", TRT_ROUTE_BUILTIN, k_d3d11_fns,
                       (int)(sizeof(k_d3d11_fns) / sizeof(k_d3d11_fns[0])));
  trt_module_register("dxgi.dll", TRT_ROUTE_BUILTIN, k_dxgi_fns,
                       (int)(sizeof(k_dxgi_fns) / sizeof(k_dxgi_fns[0])));
  return 0;
}

} // extern "C"
