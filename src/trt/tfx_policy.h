// tiramisu/src/trt/tfx_policy.h
// TFX (Tiramisu Flux) Phase 0 spatial upscaling policy, resolution override,
// mode selection, memory budget estimator, and AMD FSR 1 constant setup.
//
// Pure header-only logic shared by bridge_d3d.cpp, swapchain.cpp, settings.cpp,
// engine_synthesizer.cpp, and the offline test suites.
//
// Spatial upscaling powered by AMD FidelityFX Super Resolution 1 (EASU + RCAS),
// MIT License (src/trt/fsr1/ffx_a.h, src/trt/fsr1/ffx_fsr1.h).
#ifndef TIRAMISU_TFX_POLICY_H
#define TIRAMISU_TFX_POLICY_H

#include "trt.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__clang__)
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wignored-qualifiers"
#  pragma clang diagnostic ignored "-Wunused-function"
#  pragma clang diagnostic ignored "-Wunused-parameter"
#endif
#ifndef A_CPU
#  define A_CPU 1
#endif
#if !defined(_MSC_VER) && !defined(A_GCC)
#  define A_GCC 1
#endif
#include "fsr1/ffx_a.h"
#include "fsr1/ffx_fsr1.h"
#if defined(__clang__)
#  pragma clang diagnostic pop
#endif

enum trt_tfx_mode_kind {
  TRT_TFX_MODE_AUTO = 0,     // EASU+RCAS when upscaling; RCAS-only at native res
  TRT_TFX_MODE_FSR1 = 1,     // EASU+RCAS (or RCAS-only if internal >= display)
  TRT_TFX_MODE_INTEGER = 2,  // Nearest-neighbor integer scaling (pixel-art games)
  TRT_TFX_MODE_RCAS = 3,     // RCAS sharpening only at native resolution
};

enum trt_tfx_pass_kind {
  TRT_TFX_PASS_NONE = 0,       // Off (byte-for-byte legacy path)
  TRT_TFX_PASS_EASU_RCAS = 1,  // EASU (internal -> display) + RCAS (display -> display)
  TRT_TFX_PASS_INTEGER = 2,    // Centered integer nearest-neighbor scale
  TRT_TFX_PASS_RCAS_ONLY = 3,  // Single-pass RCAS at native resolution
};

enum trt_tfx_fg_stage {
  TRT_TFX_FG_STAGE_OFF = 0,         // Phase 0 spatial-only present (single real frame)
  TRT_TFX_FG_STAGE_INTERPOLATE = 1, // Phase 1 generate in-between frame (prev + curr -> low res) + upscale
  TRT_TFX_FG_STAGE_COMMIT_REAL = 2, // Phase 1 commit real frame to history + prepare luma + upscale
};

// What the host present does when the FG compute pipeline cannot be built
// (shader compile failure, device not ready). The generated frame is
// optional; the real frame is not, so an FG failure must never fail the
// present: INTERPOLATE has no generated frame to emit (the bridge skips it
// cleanly on S_FALSE), COMMIT_REAL degrades to upscale-only (S_OK).
enum trt_tfx_fg_pipe_failure_action {
  TRT_TFX_FG_PIPE_FAIL_SKIP_GENERATED = 0,  // INTERPOLATE: emit no generated frame
  TRT_TFX_FG_PIPE_FAIL_DEGRADE_UPSCALE = 1, // COMMIT_REAL: upscale the real frame only
};

static inline int trt_tfx_fg_pipe_failure_action(u32 frame_gen_stage) {
  return frame_gen_stage == TRT_TFX_FG_STAGE_INTERPOLATE
             ? TRT_TFX_FG_PIPE_FAIL_SKIP_GENERATED
             : TRT_TFX_FG_PIPE_FAIL_DEGRADE_UPSCALE;
}

enum trt_tfx_fg_override_mode {
  TRT_TFX_FG_OVERRIDE_INHERIT = 0,  // C++ zero-init compat: uses enabled && !disable_frame_gen
  TRT_TFX_FG_OVERRIDE_OFF = 1,      // Default from settings: adaptive-off (forces FG off)
  TRT_TFX_FG_OVERRIDE_AUTO = 2,     // Profile-driven + adaptive headroom/60fps governor
  TRT_TFX_FG_OVERRIDE_ON = 3,       // Manual force-ON override (bypasses profile disable)
};

enum trt_tfx_fg_depth_mode {
  TRT_TFX_FG_DEPTH_UNKNOWN = 0,
  TRT_TFX_FG_DEPTH_AVAILABLE = 1,
  TRT_TFX_FG_DEPTH_FLOW_ONLY = 2,
};

constexpr u32 TRT_TFX_MAX_HUD_RECTS = 8u;

struct trt_tfx_config {
  bool enabled = false;
  int mode = TRT_TFX_MODE_AUTO;
  u32 internal_width = 1280;
  u32 internal_height = 720;
  int sharpness = 80;  // 0..100 (80 -> 0.20 stops AMD default attenuation)
  // Gate for Phase 1 FSR 3.1 optical-flow frame generation (on by default when
  // enabled == true; set disable_frame_gen = true to run Phase 0 spatial only).
  bool disable_frame_gen = false;
  // Phase 2 Dispatch A/B gates (on by default when FG is active; set true to
  // force flow-only, skip HUD compositing, or disable global camera compensation).
  bool disable_depth = false;
  bool disable_hud = false;
  bool disable_camera = false;
  // Phase 3 profile & dashboard override policy.
  int fg_override = TRT_TFX_FG_OVERRIDE_INHERIT;
  bool profile_fg_enabled = true;
  int profile_depth_mode = TRT_TFX_FG_DEPTH_UNKNOWN;
};

struct trt_tfx_render_size {
  u32 width = 0;
  u32 height = 0;
  bool overridden = false;
};

struct trt_tfx_pass_plan {
  int pass = TRT_TFX_PASS_NONE;
  u32 src_width = 0;
  u32 src_height = 0;
  u32 dst_width = 0;
  u32 dst_height = 0;
  u32 integer_scale = 1;
  u32 viewport_x = 0;
  u32 viewport_y = 0;
  u32 viewport_width = 0;
  u32 viewport_height = 0;
  float rcas_stops = 0.2f;
  u32 easu_const0[4] = {};
  u32 easu_const1[4] = {};
  u32 easu_const2[4] = {};
  u32 easu_const3[4] = {};
  u32 rcas_const0[4] = {};
};

struct trt_tfx_memory_budget {
  u64 guest_backbuffer_bytes = 0;   // internal render target (low res)
  u64 guest_resolve_bytes = 0;      // MSAA resolve target (if sample_count > 1)
  u64 easu_intermediate_bytes = 0;  // display-res RT between EASU and RCAS
  u64 rcas_src_copy_bytes = 0;      // display-res SRV copy if source lacked SRV flag
  u64 cbuffer_bytes = 0;            // constant buffer (padded to 16 bytes)
  // Phase 1 FSR 3.1 optical-flow frame generation buffers (all at internal res):
  u64 fg_history_frames_bytes = 0;  // prev_real + fi_raw + gen_tex (3 x src * bpp)
  u64 fg_luma_pyramid_bytes = 0;    // 2 x R8_UINT luma pyramids (levels 0..N-1)
  u64 fg_optical_flow_bytes = 0;    // 2 x R32_UINT 8x8 OF pyramids + SCD histograms (18.5 KB)
  u64 fg_vector_field_bytes = 0;    // 2 x R32_UINT OF MV fields + 6-mip RGBA16F inpaint pyr
  u64 fg_cbuffer_bytes = 0;         // cbOF (32) + cbOF_SPD (32) + cbFI (192) + cbFI_SPD (16)
  u64 fg_depth_bytes = 0;           // Phase 2: prev_depth + curr_depth_copy (if depth enabled)
  u64 fg_hud_bytes = 0;             // Phase 2: hud_mask/pre_hud + cbFI_HUD (if HUD enabled)
  u64 fg_total_bytes = 0;           // sum of fg_* generator buffers
  u64 total_bytes = 0;
};

static inline int trt_tfx_mode_from_string(const char* name) {
  if (!name || !name[0]) return TRT_TFX_MODE_AUTO;
  if (strcmp(name, "fsr1") == 0) return TRT_TFX_MODE_FSR1;
  if (strcmp(name, "integer") == 0) return TRT_TFX_MODE_INTEGER;
  if (strcmp(name, "rcas") == 0) return TRT_TFX_MODE_RCAS;
  return TRT_TFX_MODE_AUTO;
}

static inline const char* trt_tfx_mode_name(int mode) {
  switch (mode) {
    case TRT_TFX_MODE_FSR1: return "fsr1";
    case TRT_TFX_MODE_INTEGER: return "integer";
    case TRT_TFX_MODE_RCAS: return "rcas";
    case TRT_TFX_MODE_AUTO:
    default: return "auto";
  }
}

static inline const char* trt_tfx_pass_name(int pass) {
  switch (pass) {
    case TRT_TFX_PASS_EASU_RCAS: return "easu+rcas";
    case TRT_TFX_PASS_INTEGER: return "integer";
    case TRT_TFX_PASS_RCAS_ONLY: return "rcas-only";
    case TRT_TFX_PASS_NONE:
    default: return "off";
  }
}

static inline float trt_tfx_sharpness_to_stops(int sharpness) {
  if (sharpness < 0) sharpness = 0;
  if (sharpness > 100) sharpness = 100;
  // 100 -> 0.0 stops (max sharpness), 80 -> 0.2 stops (AMD recommended), 0 -> 1.0 stops.
  return static_cast<float>(100 - sharpness) * 0.01f;
}

// Compute the internal render resolution for a swapchain request.
// When TFX is disabled, returns {guest_req_w, guest_req_h, false} unchanged.
static inline trt_tfx_render_size trt_tfx_resolve_render_size(
    const trt_tfx_config& cfg, u32 guest_req_w, u32 guest_req_h,
    u32 display_w, u32 display_h) {
  if (!cfg.enabled) {
    return {guest_req_w, guest_req_h, false};
  }
  const u32 disp_w = display_w ? display_w : 1280u;
  const u32 disp_h = display_h ? display_h : 720u;
  u32 base_w = guest_req_w ? guest_req_w : disp_w;
  u32 base_h = guest_req_h ? guest_req_h : disp_h;

  // RCAS-only mode leaves the guest at native/requested resolution.
  if (cfg.mode == TRT_TFX_MODE_RCAS) {
    return {base_w, base_h, false};
  }

  // Per-game internal resolution cap (default 1280x720). If 0x0, keep guest's size.
  if (cfg.internal_width == 0 || cfg.internal_height == 0) {
    return {base_w, base_h, false};
  }

  const u32 max_w = cfg.internal_width < disp_w ? cfg.internal_width : disp_w;
  const u32 max_h = cfg.internal_height < disp_h ? cfg.internal_height : disp_h;
  if (base_w <= max_w && base_h <= max_h) {
    // Already at or below target internal res (e.g. 640x360 pixel-art): preserve it.
    return {base_w, base_h, false};
  }

  // Fit inside max_w x max_h while preserving aspect ratio (rounded to even pixels).
  const u64 lhs = static_cast<u64>(base_w) * static_cast<u64>(max_h);
  const u64 rhs = static_cast<u64>(max_w) * static_cast<u64>(base_h);
  u32 out_w = max_w;
  u32 out_h = max_h;
  if (lhs > rhs) {
    out_w = max_w;
    out_h = static_cast<u32>((static_cast<u64>(base_h) * max_w + base_w / 2u) / base_w);
  } else if (lhs < rhs) {
    out_h = max_h;
    out_w = static_cast<u32>((static_cast<u64>(base_w) * max_h + base_h / 2u) / base_h);
  }
  out_w = (out_w + 1u) & ~1u;
  out_h = (out_h + 1u) & ~1u;
  if (out_w < 320u) out_w = 320u;
  if (out_h < 180u) out_h = 180u;
  return {out_w, out_h, out_w != base_w || out_h != base_h};
}

// Select which TFX shader pass(es) to execute and populate AMD FSR 1 constants.
static inline trt_tfx_pass_plan trt_tfx_select_pass(
    const trt_tfx_config& cfg, u32 src_w, u32 src_h, u32 dst_w, u32 dst_h) {
  trt_tfx_pass_plan plan{};
  plan.src_width = src_w;
  plan.src_height = src_h;
  plan.dst_width = dst_w;
  plan.dst_height = dst_h;
  plan.rcas_stops = trt_tfx_sharpness_to_stops(cfg.sharpness);

  if (!cfg.enabled || !src_w || !src_h || !dst_w || !dst_h) {
    plan.pass = TRT_TFX_PASS_NONE;
    return plan;
  }

  // Populate RCAS constant once (shared by EASU+RCAS and RCAS-only).
  FsrRcasCon(plan.rcas_const0, static_cast<AF1>(plan.rcas_stops));

  // Explicit RCAS or auto/fsr1 at native (1:1) resolution.
  if (src_w == dst_w && src_h == dst_h) {
    plan.pass = TRT_TFX_PASS_RCAS_ONLY;
    plan.viewport_width = dst_w;
    plan.viewport_height = dst_h;
    return plan;
  }

  if (cfg.mode == TRT_TFX_MODE_INTEGER) {
    const u32 sx = dst_w / src_w;
    const u32 sy = dst_h / src_h;
    const u32 scale = sx < sy ? sx : sy;
    if (scale >= 1u) {
      plan.pass = TRT_TFX_PASS_INTEGER;
      plan.integer_scale = scale;
      plan.viewport_width = src_w * scale;
      plan.viewport_height = src_h * scale;
      plan.viewport_x = (dst_w - plan.viewport_width) / 2u;
      plan.viewport_y = (dst_h - plan.viewport_height) / 2u;
      return plan;
    }
  }

  if (src_w > dst_w && src_h > dst_h) {
    // Supersampled / higher-than-display guest: run EASU (1:1/downscale) + RCAS
    // or direct EASU+RCAS to target display.
  }

  plan.pass = TRT_TFX_PASS_EASU_RCAS;
  plan.viewport_width = dst_w;
  plan.viewport_height = dst_h;
  FsrEasuCon(plan.easu_const0, plan.easu_const1, plan.easu_const2, plan.easu_const3,
             static_cast<AF1>(src_w), static_cast<AF1>(src_h),
             static_cast<AF1>(src_w), static_cast<AF1>(src_h),
             static_cast<AF1>(dst_w), static_cast<AF1>(dst_h));
  return plan;
}

static inline bool trt_tfx_is_depth_format(u32 dxgi_fmt) {
  switch (dxgi_fmt) {
    case 19u:  // DXGI_FORMAT_R32G8X24_TYPELESS
    case 20u:  // DXGI_FORMAT_D32_FLOAT_S8X24_UINT
    case 21u:  // DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
    case 39u:  // DXGI_FORMAT_R32_TYPELESS
    case 40u:  // DXGI_FORMAT_D32_FLOAT
    case 44u:  // DXGI_FORMAT_R24G8_TYPELESS
    case 45u:  // DXGI_FORMAT_D24_UNORM_S8_UINT
    case 46u:  // DXGI_FORMAT_R24_UNORM_X8_TYPELESS
    case 54u:  // DXGI_FORMAT_R16_TYPELESS
    case 55u:  // DXGI_FORMAT_D16_UNORM
      return true;
    default:
      return false;
  }
}

static inline bool trt_tfx_depth_is_typeless(u32 dxgi_fmt) {
  return dxgi_fmt == 19u || dxgi_fmt == 39u || dxgi_fmt == 44u || dxgi_fmt == 54u;
}

static inline const char* trt_tfx_depth_format_name(u32 dxgi_fmt) {
  switch (dxgi_fmt) {
    case 19u: return "R32G8X24_TYPELESS";
    case 20u: return "D32_FLOAT_S8X24_UINT";
    case 21u: return "R32_FLOAT_X8X24_TYPELESS";
    case 39u: return "R32_TYPELESS";
    case 40u: return "D32_FLOAT";
    case 41u: return "R32_FLOAT";
    case 44u: return "R24G8_TYPELESS";
    case 45u: return "D24_UNORM_S8_UINT";
    case 46u: return "R24_UNORM_X8_TYPELESS";
    case 54u: return "R16_TYPELESS";
    case 55u: return "D16_UNORM";
    case 56u: return "R16_UNORM";
    case 0u: return "UNKNOWN";
    default: return "OTHER";
  }
}

static inline bool trt_tfx_depth_copy_and_srv_formats(u32 dxgi_fmt,
                                                      u32* out_tex_fmt,
                                                      u32* out_srv_fmt) {
  u32 tex = 0u, srv = 0u;
  switch (dxgi_fmt) {
    case 19u:
    case 20u:
    case 21u:
      tex = 19u;  // DXGI_FORMAT_R32G8X24_TYPELESS
      srv = 21u;  // DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
      break;
    case 39u:
    case 40u:
    case 41u:
      tex = 39u;  // DXGI_FORMAT_R32_TYPELESS
      srv = 41u;  // DXGI_FORMAT_R32_FLOAT
      break;
    case 44u:
    case 45u:
    case 46u:
      tex = 44u;  // DXGI_FORMAT_R24G8_TYPELESS
      srv = 46u;  // DXGI_FORMAT_R24_UNORM_X8_TYPELESS
      break;
    case 54u:
    case 55u:
    case 56u:
      tex = 54u;  // DXGI_FORMAT_R16_TYPELESS
      srv = 56u;  // DXGI_FORMAT_R16_UNORM
      break;
    default:
      return false;
  }
  if (out_tex_fmt) *out_tex_fmt = tex;
  if (out_srv_fmt) *out_srv_fmt = srv;
  return true;
}

// Phase 3: Frame-generation activation respects manual dashboard toggle + profile.
static inline bool trt_tfx_fg_active(const trt_tfx_config& cfg) {
  if (cfg.fg_override == TRT_TFX_FG_OVERRIDE_OFF) return false;
  if (cfg.fg_override == TRT_TFX_FG_OVERRIDE_ON) return true;
  if (cfg.fg_override == TRT_TFX_FG_OVERRIDE_AUTO) {
    return cfg.enabled && !cfg.disable_frame_gen && cfg.profile_fg_enabled;
  }
  return cfg.enabled && !cfg.disable_frame_gen;
}

static inline int trt_tfx_fg_depth_mode_from_string(const char* name) {
  if (!name || !name[0]) return TRT_TFX_FG_DEPTH_FLOW_ONLY;
  if (strcmp(name, "depth") == 0 || strcmp(name, "available") == 0)
    return TRT_TFX_FG_DEPTH_AVAILABLE;
  if (strcmp(name, "flow-only") == 0 || strcmp(name, "flow_only") == 0)
    return TRT_TFX_FG_DEPTH_FLOW_ONLY;
  return TRT_TFX_FG_DEPTH_UNKNOWN;
}

static inline const char* trt_tfx_fg_depth_mode_name(int mode) {
  switch (mode) {
    case TRT_TFX_FG_DEPTH_AVAILABLE: return "depth";
    case TRT_TFX_FG_DEPTH_FLOW_ONLY: return "flow-only";
    case TRT_TFX_FG_DEPTH_UNKNOWN:
    default: return "unknown";
  }
}

// ---- Phase 3/4: Adaptive Frame-Generation Governor & Hysteresis Rules ----
// Rule summary (recorded here so host, bridge, and tests share one source of truth):
//   1. Disable triggers (never stutter to keep generating):
//      - Already at 60 FPS: un-capped or >=60 cap with sync<=1 and guest_frame_ms <= 20.0ms
//        for >= 3 consecutive frames -> disable ("already-60fps").
//      - Critical headroom loss: headroom_ms < 3.0ms -> immediate 1-frame disable ("headroom-low").
//      - Sustained low headroom: headroom_ms < 6.0ms for >= 2 consecutive frames -> disable ("headroom-low").
//      - FG+FSR1 shader over-budget: fg_cost_ms > 4.0ms for >= 2 consecutive frames -> disable ("fg-overbudget")
//        (matches the <= 4.0ms total FG + FSR 1 Series S bar).
//      - 30fps-locked frame overrun: guest_frame_ms > 35.5ms for >= 2 consecutive frames -> disable ("frame-overrun")
//        (catches > ~2ms pacing overruns on 33.33ms 30fps targets before visible judder).
//   2. Re-enable rule (anti-flap hysteresis):
//      - Minimum cooldown window after any adaptive disable: 3000 ms (3.0 s).
//      - Strictly higher re-enable headroom threshold: >= 9.0 ms (+3.0 ms hysteresis band
//        above the 6.0 ms disable threshold) AND fg_cost_ms <= 3.2 ms AND not already-60fps.
//      - Sustained healthy streak: must observe >= 15 consecutive healthy frames AFTER/THROUGH
//        the cooldown without any dip; any unhealthy frame resets the healthy streak to 0.
//        Oscillating headroom therefore cannot toggle FG more than once per cooldown window.
constexpr float TRT_TFX_ADAPTIVE_MIN_HEADROOM_MS = 6.0f;
constexpr float TRT_TFX_ADAPTIVE_REENABLE_HEADROOM_MS = 9.0f;
constexpr float TRT_TFX_ADAPTIVE_CRITICAL_HEADROOM_MS = 3.0f;
constexpr float TRT_TFX_ADAPTIVE_MAX_FG_COST_MS = 4.0f;
constexpr float TRT_TFX_ADAPTIVE_REENABLE_FG_COST_MS = 3.2f;
constexpr float TRT_TFX_ADAPTIVE_OVERRUN_MS = 35.5f;
constexpr float TRT_TFX_ADAPTIVE_ALREADY_60_MS = 20.0f;
constexpr float TRT_TFX_ADAPTIVE_REENABLE_MIN_GUEST_MS = 25.0f;
constexpr u32 TRT_TFX_ADAPTIVE_DROP_STREAK = 2u;
constexpr u32 TRT_TFX_ADAPTIVE_FAST60_STREAK = 3u;
constexpr u32 TRT_TFX_ADAPTIVE_REENABLE_STREAK = 15u;
constexpr i64 TRT_TFX_ADAPTIVE_COOLDOWN_NS = 3'000'000'000LL;

struct trt_tfx_adaptive_input {
  i64 now_ns = 0;
  float guest_frame_ms = 0.0f;
  float fg_cost_ms = 0.0f;
  float headroom_ms = 0.0f;
  bool has_headroom = false;
  int frame_rate_cap = 0;
  u32 present_sync = 0;
  bool force_on = false;
};

struct trt_tfx_adaptive_state {
  bool disabled = false;
  i64 disabled_at_ns = 0;
  i64 cooldown_ns = TRT_TFX_ADAPTIVE_COOLDOWN_NS;
  u32 low_headroom_streak = 0;
  u32 fast60_streak = 0;
  u32 healthy_streak = 0;
  u32 disable_count = 0;
  u32 reenable_count = 0;
  float last_headroom_ms = 0.0f;
  float last_fg_cost_ms = 0.0f;
  float last_guest_frame_ms = 0.0f;
  const char* reason = "ok";
};

static inline void trt_tfx_adaptive_reset(trt_tfx_adaptive_state* st,
                                          i64 cooldown_ns = TRT_TFX_ADAPTIVE_COOLDOWN_NS) {
  if (!st) return;
  *st = trt_tfx_adaptive_state{};
  st->cooldown_ns = cooldown_ns > 0 ? cooldown_ns : TRT_TFX_ADAPTIVE_COOLDOWN_NS;
}

static inline bool trt_tfx_adaptive_update(trt_tfx_adaptive_state* st,
                                           const trt_tfx_adaptive_input& in) {
  if (!st) return true;
  st->last_guest_frame_ms = in.guest_frame_ms;
  if (in.fg_cost_ms > 0.0f) st->last_fg_cost_ms = in.fg_cost_ms;
  if (in.has_headroom) st->last_headroom_ms = in.headroom_ms;

  if (in.force_on) {
    st->disabled = false;
    st->low_headroom_streak = 0;
    st->fast60_streak = 0;
    st->reason = "forced-on";
    return true;
  }

  const bool capped_below_60 =
      (in.frame_rate_cap > 0 && in.frame_rate_cap < 60) || (in.present_sync >= 2u);
  const bool fast_60_sample =
      !capped_below_60 && in.guest_frame_ms > 0.0f &&
      in.guest_frame_ms <= TRT_TFX_ADAPTIVE_ALREADY_60_MS;
  const bool critical_headroom =
      in.has_headroom && in.headroom_ms < TRT_TFX_ADAPTIVE_CRITICAL_HEADROOM_MS;
  const bool low_headroom =
      in.has_headroom && in.headroom_ms < TRT_TFX_ADAPTIVE_MIN_HEADROOM_MS;
  const bool fg_overbudget =
      in.fg_cost_ms > TRT_TFX_ADAPTIVE_MAX_FG_COST_MS;
  const bool frame_overrun =
      capped_below_60 && in.guest_frame_ms > TRT_TFX_ADAPTIVE_OVERRUN_MS;

  auto trigger_disable = [&](const char* why) {
    if (!st->disabled) {
      st->disabled = true;
      st->disabled_at_ns = in.now_ns;
      ++st->disable_count;
    }
    st->healthy_streak = 0;
    st->low_headroom_streak = 0;
    st->fast60_streak = 0;
    st->reason = why;
  };

  if (!st->disabled) {
    if (fast_60_sample) {
      ++st->fast60_streak;
      if (st->fast60_streak >= TRT_TFX_ADAPTIVE_FAST60_STREAK) {
        trigger_disable("already-60fps");
        return false;
      }
    } else {
      st->fast60_streak = 0;
    }

    if (critical_headroom) {
      trigger_disable("headroom-low");
      return false;
    }
    if (low_headroom || fg_overbudget || frame_overrun) {
      ++st->low_headroom_streak;
      if (st->low_headroom_streak >= TRT_TFX_ADAPTIVE_DROP_STREAK) {
        const char* why = low_headroom ? "headroom-low"
                                       : (fg_overbudget ? "fg-overbudget" : "frame-overrun");
        trigger_disable(why);
        return false;
      }
    } else {
      st->low_headroom_streak = 0;
    }
    st->reason = "ok";
    return true;
  }

  // Currently disabled: enforce cooldown + sustained recovery hysteresis.
  const bool cooldown_elapsed = (in.now_ns - st->disabled_at_ns) >= st->cooldown_ns;
  const bool headroom_healthy =
      !in.has_headroom || in.headroom_ms >= TRT_TFX_ADAPTIVE_REENABLE_HEADROOM_MS;
  const bool fg_cost_healthy =
      in.fg_cost_ms <= 0.0f || in.fg_cost_ms <= TRT_TFX_ADAPTIVE_REENABLE_FG_COST_MS;
  const bool rate_needs_fg =
      capped_below_60 || in.guest_frame_ms >= TRT_TFX_ADAPTIVE_REENABLE_MIN_GUEST_MS;

  if (headroom_healthy && fg_cost_healthy && rate_needs_fg && !frame_overrun) {
    if (cooldown_elapsed) {
      ++st->healthy_streak;
      if (st->healthy_streak >= TRT_TFX_ADAPTIVE_REENABLE_STREAK) {
        st->disabled = false;
        ++st->reenable_count;
        st->healthy_streak = 0;
        st->low_headroom_streak = 0;
        st->fast60_streak = 0;
        st->reason = "recovered";
        return true;
      }
    }
  } else {
    st->healthy_streak = 0;
  }
  return false;
}

// ---- Phase 3/4: Frame Pacing Engine (sub-2ms jitter) -----------------------
constexpr i64 TRT_TFX_PACER_SPIN_MARGIN_NS = 2'000'000LL;
constexpr i64 TRT_TFX_PACER_GRID_TOLERANCE_NS = 1'800'000LL;
constexpr i64 TRT_TFX_PACER_30FPS_NS = 33'333'333LL;
constexpr i64 TRT_TFX_PACER_60FPS_NS = 16'666'667LL;

struct trt_tfx_pacer_state {
  i64 anchor_ns = 0;
  i64 last_display_ns = 0;
  i64 last_guest_entry_ns = 0;
  i64 smoothed_guest_period_ns = 0;
  int last_cap = 0;
  bool initialized = false;
  u64 display_samples = 0;
  i64 target_interval_ns = 0;
  double max_jitter_ms = 0.0;
  double sum_jitter_ms = 0.0;
};

struct trt_tfx_pacer_plan {
  bool active = false;
  i64 real_period_ns = 0;
  i64 half_period_ns = 0;
  i64 gen_target_ns = 0;
  i64 real_target_ns = 0;
};

static inline void trt_tfx_pacer_reset(trt_tfx_pacer_state* st) {
  if (!st) return;
  *st = trt_tfx_pacer_state{};
}

static inline void trt_tfx_pacer_observe_guest_entry(trt_tfx_pacer_state* st, i64 now_ns) {
  if (!st) return;
  if (st->last_guest_entry_ns > 0 && now_ns > st->last_guest_entry_ns) {
    const i64 dt = now_ns - st->last_guest_entry_ns;
    if (dt >= 5'000'000LL && dt <= 100'000'000LL) {
      if (st->smoothed_guest_period_ns <= 0) {
        st->smoothed_guest_period_ns = dt;
      } else {
        st->smoothed_guest_period_ns = (st->smoothed_guest_period_ns * 3 + dt) / 4;
      }
    }
  }
  st->last_guest_entry_ns = now_ns;
}

static inline i64 trt_tfx_pacer_resolve_real_period_ns(
    const trt_tfx_pacer_state* st, int cap, u32 sync, bool vsync, bool fg_active) {
  if (cap > 0 && cap < 60) return 1'000'000'000LL / cap;
  if (sync >= 2u && vsync) return static_cast<i64>(sync) * TRT_TFX_PACER_60FPS_NS;
  if (fg_active) {
    if (st && st->smoothed_guest_period_ns >= 22'000'000LL) {
      const i64 s = st->smoothed_guest_period_ns;
      const i64 diff30 = s >= TRT_TFX_PACER_30FPS_NS ? (s - TRT_TFX_PACER_30FPS_NS)
                                                     : (TRT_TFX_PACER_30FPS_NS - s);
      if (diff30 <= 3'000'000LL) return TRT_TFX_PACER_30FPS_NS;
      return s <= 50'000'000LL ? s : 50'000'000LL;
    }
    // Do not artificially throttle uncapped/60Hz-sync titles to 30fps during startup
    // probing before observing an actual <60fps cadence (prevents masking already-60fps).
    if (cap > 0 && !(sync >= 1u && vsync && cap >= 60)) {
      return 1'000'000'000LL / cap;
    }
    return 0;
  }
  if (cap > 0 && !(sync >= 1u && vsync && cap >= 60)) {
    return 1'000'000'000LL / cap;
  }
  return 0;
}

static inline trt_tfx_pacer_plan trt_tfx_pacer_plan_frame(
    trt_tfx_pacer_state* st, i64 now_ns, int cap, u32 sync, bool vsync,
    bool fg_active, bool has_prev) {
  trt_tfx_pacer_plan plan{};
  if (!st) return plan;
  const i64 real_period = trt_tfx_pacer_resolve_real_period_ns(st, cap, sync, vsync, fg_active);
  if (real_period <= 0) {
    st->target_interval_ns = 0;
    return plan;
  }
  plan.active = true;
  plan.real_period_ns = real_period;
  plan.half_period_ns = fg_active ? (real_period / 2LL) : real_period;

  if (!fg_active) {
    if (st->last_cap != cap || !st->initialized || now_ns >= st->anchor_ns + real_period * 2LL) {
      st->anchor_ns = now_ns;
      st->initialized = true;
    } else {
      st->anchor_ns += real_period;
    }
    st->last_cap = cap;
    plan.real_target_ns = st->anchor_ns;
    st->target_interval_ns = real_period;
    return plan;
  }

  const i64 half_ns = plan.half_period_ns;
  const i64 full_ns = half_ns * 2LL;
  st->target_interval_ns = half_ns;
  if (!has_prev) {
    if (st->initialized && st->last_cap == cap && st->last_display_ns > 0 &&
        now_ns < st->anchor_ns + full_ns) {
      st->anchor_ns += full_ns;
      plan.real_target_ns = st->anchor_ns;
      st->target_interval_ns = full_ns;
    } else {
      st->anchor_ns = now_ns;
      plan.real_target_ns = now_ns;
    }
    st->initialized = true;
    st->last_cap = cap;
    return plan;
  }

  if (!st->initialized || st->last_cap != cap || now_ns >= st->anchor_ns + full_ns * 2LL) {
    const i64 min_next = (st->last_display_ns > 0 && now_ns - st->last_display_ns < full_ns)
                             ? (st->last_display_ns + half_ns)
                             : now_ns;
    plan.gen_target_ns = now_ns >= min_next ? now_ns : min_next;
    plan.real_target_ns = plan.gen_target_ns + half_ns;
  } else if (now_ns <= st->anchor_ns + half_ns) {
    plan.gen_target_ns = st->anchor_ns + half_ns;
    plan.real_target_ns = st->anchor_ns + full_ns;
  } else {
    const i64 min_next = (st->last_display_ns > 0) ? (st->last_display_ns + half_ns) : now_ns;
    plan.gen_target_ns = now_ns >= min_next ? now_ns : min_next;
    const i64 grid_gen = st->anchor_ns + half_ns;
    const i64 grid_real = st->anchor_ns + full_ns;
    // Preserve VSync grid phase on small (<= 1.8ms) midpoint overshoots while
    // keeping both real->gen and gen->real intervals within the < 2.0ms bar.
    if (plan.gen_target_ns <= grid_gen + TRT_TFX_PACER_GRID_TOLERANCE_NS &&
        grid_real >= plan.gen_target_ns + half_ns - TRT_TFX_PACER_GRID_TOLERANCE_NS) {
      plan.real_target_ns = grid_real;
    } else {
      plan.real_target_ns = plan.gen_target_ns + half_ns;
    }
  }
  st->anchor_ns = plan.real_target_ns;
  st->initialized = true;
  st->last_cap = cap;
  return plan;
}

static inline void trt_tfx_pacer_record_display(trt_tfx_pacer_state* st, i64 displayed_ns) {
  if (!st) return;
  if (st->last_display_ns > 0 && st->target_interval_ns > 0 && displayed_ns >= st->last_display_ns) {
    const double dt_ms = static_cast<double>(displayed_ns - st->last_display_ns) / 1e6;
    const double target_ms = static_cast<double>(st->target_interval_ns) / 1e6;
    const double err_ms = std::fabs(dt_ms - target_ms);
    ++st->display_samples;
    st->sum_jitter_ms += err_ms;
    if (err_ms > st->max_jitter_ms) st->max_jitter_ms = err_ms;
  }
  st->last_display_ns = displayed_ns;
}

static inline void trt_tfx_pace_until(std::chrono::steady_clock::time_point target) {
  auto now = std::chrono::steady_clock::now();
  if (target <= now) return;
  const auto margin = std::chrono::nanoseconds(TRT_TFX_PACER_SPIN_MARGIN_NS);
  if (target - now > margin) {
    std::this_thread::sleep_until(target - margin);
  }
  while (std::chrono::steady_clock::now() < target) {
    std::this_thread::yield();
  }
}

static inline u32 trt_tfx_fg_pyramid_levels(u32 src_w, u32 src_h) {
  u32 levels = 1u;
  while (levels < 7u) {
    const u32 lw = src_w >> levels;
    const u32 lh = src_h >> levels;
    if (lw < 8u || lh < 8u) break;
    ++levels;
  }
  return levels;
}

// Compute exact dimension for optical-flow/luma pyramid level (>= 1).
static inline u32 trt_tfx_fg_level_dim(u32 base, u32 level) {
  const u32 d = base >> level;
  return d > 1u ? d : 1u;
}

// Exact constant-buffer layouts matching src/trt/fsr3_fg/tfx_fg.hlsl.
struct trt_tfx_fg_cb_of {
  i32 width;
  i32 height;
  u32 pyramid_level;
  u32 pyramid_level_count;
  u32 frame_index;
  u32 transfer_function;
  float min_luminance;
  float max_luminance;
};
static_assert(sizeof(trt_tfx_fg_cb_of) == 32, "cbOF must be 32 bytes");

struct trt_tfx_fg_cb_of_spd {
  u32 mips;
  u32 num_work_groups;
  u32 wg_offset_x;
  u32 wg_offset_y;
  u32 num_wg_of_pyr;
  u32 pad0;
  u32 pad1;
  u32 pad2;
};
static_assert(sizeof(trt_tfx_fg_cb_of_spd) == 32, "cbOF_SPD must be 32 bytes");

struct trt_tfx_fg_cb_fi {
  i32 render_size[2];
  i32 display_size[2];
  float display_size_rcp[2];
  float camera_near;
  float camera_far;
  i32 upscaler_target_size[2];
  i32 mode;
  i32 reset;
  float device_to_view_depth[4];
  float delta_time;
  i32 hudless_attached_factor;
  i32 distortion_field_size[2];
  float optical_flow_scale[2];
  i32 optical_flow_block_size;
  u32 dispatch_flags;
  i32 max_render_size[2];
  i32 optical_flow_half_res_mode;
  i32 num_instances;
  i32 interpolation_rect_base[2];
  i32 interpolation_rect_size[2];
  float camera_mv[2];   // full-frame curr -> prev global camera MV in UV space
  u32 camera_enabled;   // 1 = global camera motion active, 0 = per-pixel flow only
  u32 back_buffer_transfer_function;
  float min_max_luminance[2];
  float tan_half_fov;
  u32 frame_index_since_last_reset;
  float jitter[2];
  float motion_vector_scale[2];
  u32 output_srgb_encode;
  u32 depth_enabled;
  u32 depth_inverted;
  u32 hud_enabled;
};
static_assert(sizeof(trt_tfx_fg_cb_fi) == 192, "cbFI must be 192 bytes");
static_assert(offsetof(trt_tfx_fg_cb_fi, camera_mv) == 128, "cbFI camera_mv offset");
static_assert(offsetof(trt_tfx_fg_cb_fi, camera_enabled) == 136, "cbFI camera_enabled offset");

struct trt_tfx_fg_cb_fi_hud {
  u32 hud_enabled;
  u32 hud_nearest;      // 0 = curr_real, 1 = prev_real
  u32 hud_rect_count;   // 0..8
  u32 hud_use_mask_tex; // 0 = rects only, 1 = also sample r_hud_mask (t10)
  i32 hud_rects[8][4];  // {x, y, w, h}
};
static_assert(sizeof(trt_tfx_fg_cb_fi_hud) == 144, "cbFI_HUD must be 144 bytes");

struct trt_tfx_fg_cb_fi_spd {
  u32 mips;
  u32 num_work_groups;
  u32 wg_offset_x;
  u32 wg_offset_y;
};
static_assert(sizeof(trt_tfx_fg_cb_fi_spd) == 16, "cbInpaintingPyramid must be 16 bytes");

static inline trt_tfx_fg_cb_fi trt_tfx_fg_fill_cb_fi(
    u32 w, u32 h, u32 frame_index_since_reset, bool reset,
    u32 transfer_function, bool output_srgb_encode,
    bool depth_enabled = false, bool depth_inverted = false,
    bool hud_enabled = false, bool camera_enabled = false,
    float camera_mv_uv_x = 0.0f, float camera_mv_uv_y = 0.0f) {
  trt_tfx_fg_cb_fi cb{};
  const i32 iw = static_cast<i32>(w);
  const i32 ih = static_cast<i32>(h);
  cb.render_size[0] = iw;
  cb.render_size[1] = ih;
  cb.display_size[0] = iw;
  cb.display_size[1] = ih;
  cb.display_size_rcp[0] = w ? (1.0f / static_cast<float>(w)) : 0.0f;
  cb.display_size_rcp[1] = h ? (1.0f / static_cast<float>(h)) : 0.0f;
  cb.camera_near = 0.1f;
  cb.camera_far = 1000.0f;
  cb.upscaler_target_size[0] = iw;
  cb.upscaler_target_size[1] = ih;
  cb.mode = 0;
  cb.reset = reset ? 1 : 0;
  cb.delta_time = 1.0f / 30.0f;
  cb.optical_flow_scale[0] = cb.display_size_rcp[0];
  cb.optical_flow_scale[1] = cb.display_size_rcp[1];
  cb.optical_flow_block_size = 8;
  cb.max_render_size[0] = iw;
  cb.max_render_size[1] = ih;
  cb.num_instances = 1;
  cb.interpolation_rect_base[0] = 0;
  cb.interpolation_rect_base[1] = 0;
  cb.interpolation_rect_size[0] = iw;
  cb.interpolation_rect_size[1] = ih;
  cb.back_buffer_transfer_function = transfer_function;
  cb.min_max_luminance[0] = 0.0f;
  cb.min_max_luminance[1] = 1.0f;
  cb.tan_half_fov = 0.5f;
  cb.frame_index_since_last_reset = frame_index_since_reset;
  cb.motion_vector_scale[0] = 1.0f;
  cb.motion_vector_scale[1] = 1.0f;
  cb.output_srgb_encode = output_srgb_encode ? 1u : 0u;
  cb.depth_enabled = depth_enabled ? 1u : 0u;
  cb.depth_inverted = depth_inverted ? 1u : 0u;
  cb.hud_enabled = hud_enabled ? 1u : 0u;
  cb.camera_mv[0] = camera_enabled ? camera_mv_uv_x : 0.0f;
  cb.camera_mv[1] = camera_enabled ? camera_mv_uv_y : 0.0f;
  cb.camera_enabled = camera_enabled ? 1u : 0u;
  return cb;
}

struct trt_tfx_camera_rect {
  i32 x, y, width, height;
};

struct trt_tfx_camera_estimate {
  bool reliable = false;
  float mv_px_x = 0.0f;
  float mv_px_y = 0.0f;
  float mv_uv_x = 0.0f;
  float mv_uv_y = 0.0f;
  float inlier_ratio = 0.0f;
  float nonzero_inlier_ratio = 0.0f;
  u32 total_blocks = 0;
  u32 nonzero_blocks = 0;
  u32 inlier_blocks = 0;
  const char* reason = "uninitialized";
};

// Estimate dominant global camera motion (curr -> prev, pixels and normalized UV)
// from level-0 packed int16x2 optical-flow blocks (of_w x of_h). Returns
// reliable=false with an explicit reason whenever no clear translational
// consensus exists so the generator falls back honestly to per-pixel flow.
static inline trt_tfx_camera_estimate trt_tfx_estimate_camera_motion(
    const u32* of_packed, u32 of_w, u32 of_h, u32 img_w, u32 img_h,
    u32 row_pitch_bytes = 0u, const trt_tfx_camera_rect* hud_rects = nullptr,
    u32 hud_rect_count = 0u, bool scene_changed = false) {
  trt_tfx_camera_estimate out{};
  if (scene_changed) {
    out.reason = "scene-change";
    return out;
  }
  if (!of_packed || of_w == 0u || of_h == 0u || img_w == 0u || img_h == 0u) {
    out.reason = "insufficient-blocks";
    return out;
  }
  const u32 min_pitch = of_w * 4u;
  const u32 pitch = (row_pitch_bytes >= min_pitch) ? row_pitch_bytes : min_pitch;
  const i32 max_dx = static_cast<i32>(img_w / 2u);
  const i32 max_dy = static_cast<i32>(img_h / 2u);

  std::vector<u32> nonzero;
  nonzero.reserve(static_cast<size_t>(of_w) * static_cast<size_t>(of_h));
  const u8* base = reinterpret_cast<const u8*>(of_packed);
  for (u32 by = 0u; by < of_h; ++by) {
    const u32* row = reinterpret_cast<const u32*>(base + static_cast<size_t>(by) * pitch);
    const i32 py = static_cast<i32>(by * 8u + 4u);
    for (u32 bx = 0u; bx < of_w; ++bx) {
      if (hud_rects && hud_rect_count > 0u) {
        const i32 px = static_cast<i32>(bx * 8u + 4u);
        bool in_hud = false;
        for (u32 r = 0u; r < hud_rect_count; ++r) {
          const auto& hr = hud_rects[r];
          if (px >= hr.x && py >= hr.y &&
              px < hr.x + hr.width && py < hr.y + hr.height) {
            in_hud = true;
            break;
          }
        }
        if (in_hud) continue;
      }
      ++out.total_blocks;
      const u32 p = row[bx];
      const i32 vx = static_cast<i16>(static_cast<u16>(p & 0xFFFFu));
      const i32 vy = static_cast<i16>(static_cast<u16>((p >> 16) & 0xFFFFu));
      if (vx == 0 && vy == 0) continue;
      if (vx < -max_dx || vx > max_dx || vy < -max_dy || vy > max_dy) continue;
      ++out.nonzero_blocks;
      nonzero.push_back((static_cast<u32>(static_cast<u16>(static_cast<i16>(vx))) << 16) |
                        static_cast<u32>(static_cast<u16>(static_cast<i16>(vy))));
    }
  }

  if (out.total_blocks < 8u) {
    out.reason = "insufficient-blocks";
    return out;
  }
  if (out.nonzero_blocks == 0u || out.nonzero_blocks * 100u < out.total_blocks * 20u) {
    out.reason = "static";
    return out;
  }

  std::sort(nonzero.begin(), nonzero.end());
  struct mv_bin {
    i32 x;
    i32 y;
    u32 count;
  };
  std::vector<mv_bin> bins;
  bins.reserve(64u);
  for (size_t i = 0; i < nonzero.size();) {
    const u32 key = nonzero[i];
    size_t j = i + 1u;
    while (j < nonzero.size() && nonzero[j] == key) ++j;
    const i32 bx = static_cast<i16>(static_cast<u16>((key >> 16) & 0xFFFFu));
    const i32 by = static_cast<i16>(static_cast<u16>(key & 0xFFFFu));
    bins.push_back({bx, by, static_cast<u32>(j - i)});
    i = j;
  }
  std::sort(bins.begin(), bins.end(), [](const mv_bin& a, const mv_bin& b) {
    return a.count > b.count;
  });

  const size_t cand_limit = bins.size() < 32u ? bins.size() : 32u;
  u32 best_inliers = 0u;
  i64 best_sum_x = 0;
  i64 best_sum_y = 0;
  for (size_t c = 0; c < cand_limit; ++c) {
    const i32 cx = bins[c].x;
    const i32 cy = bins[c].y;
    u32 inliers = 0u;
    i64 sx = 0;
    i64 sy = 0;
    for (const auto& b : bins) {
      if (b.x >= cx - 1 && b.x <= cx + 1 && b.y >= cy - 1 && b.y <= cy + 1) {
        inliers += b.count;
        sx += static_cast<i64>(b.x) * static_cast<i64>(b.count);
        sy += static_cast<i64>(b.y) * static_cast<i64>(b.count);
      }
    }
    if (inliers > best_inliers) {
      best_inliers = inliers;
      best_sum_x = sx;
      best_sum_y = sy;
    }
  }

  out.inlier_blocks = best_inliers;
  out.inlier_ratio = static_cast<float>(best_inliers) / static_cast<float>(out.total_blocks);
  out.nonzero_inlier_ratio =
      static_cast<float>(best_inliers) / static_cast<float>(out.nonzero_blocks);

  if (best_inliers == 0u ||
      best_inliers * 100u < out.total_blocks * 20u ||
      best_inliers * 100u < out.nonzero_blocks * 55u) {
    out.reason = "no-consensus";
    return out;
  }

  const float mean_x = static_cast<float>(best_sum_x) / static_cast<float>(best_inliers);
  const float mean_y = static_cast<float>(best_sum_y) / static_cast<float>(best_inliers);
  if (std::sqrt(mean_x * mean_x + mean_y * mean_y) < 0.75f) {
    out.reason = "sub-threshold";
    return out;
  }

  out.reliable = true;
  out.mv_px_x = mean_x;
  out.mv_px_y = mean_y;
  out.mv_uv_x = mean_x / static_cast<float>(img_w);
  out.mv_uv_y = mean_y / static_cast<float>(img_h);
  out.reason = "ok";
  return out;
}

// Compute exact byte budget for TFX buffers (4 Bpp UNORM/sRGB, 8 Bpp FP16).
// When frame_gen_enabled is true, adds all Phase 1 internal-res FSR 3.1 optical-flow
// and frame-interpolation allocations to fg_* and total_bytes.
static inline trt_tfx_memory_budget trt_tfx_estimate_memory(
    int pass, u32 src_w, u32 src_h, u32 dst_w, u32 dst_h,
    u32 bytes_per_pixel, bool guest_has_srv, u32 sample_count,
    bool frame_gen_enabled = false, bool depth_enabled = false,
    bool hud_enabled = false) {
  trt_tfx_memory_budget m{};
  if (pass == TRT_TFX_PASS_NONE || !bytes_per_pixel) return m;
  const u64 bpp = static_cast<u64>(bytes_per_pixel);
  const u64 samples = sample_count > 1u ? static_cast<u64>(sample_count) : 1ull;
  if (src_w != dst_w || src_h != dst_h) {
    m.guest_backbuffer_bytes = static_cast<u64>(src_w) * src_h * bpp * samples;
    if (samples > 1ull) {
      m.guest_resolve_bytes = static_cast<u64>(src_w) * src_h * bpp;
    }
  }
  if (pass == TRT_TFX_PASS_EASU_RCAS) {
    m.easu_intermediate_bytes = static_cast<u64>(dst_w) * dst_h * bpp;
  }
  if (!guest_has_srv) {
    m.rcas_src_copy_bytes = static_cast<u64>(src_w) * src_h * bpp;
  }
  m.cbuffer_bytes = 80u;  // 5 x uint4 (80 bytes, 16-byte aligned for D3D11)
  if (frame_gen_enabled && src_w > 0u && src_h > 0u) {
    m.fg_history_frames_bytes = 3ull * src_w * src_h * bpp;  // prev_real + fi_raw + gen
    const u32 levels = trt_tfx_fg_pyramid_levels(src_w, src_h);
    u64 luma_bytes = 0u;
    for (u32 l = 0; l < levels; ++l) {
      const u64 lw = (src_w >> l) > 1u ? (src_w >> l) : 1ull;
      const u64 lh = (src_h >> l) > 1u ? (src_h >> l) : 1ull;
      luma_bytes += lw * lh;  // R8_UINT (1 Bpp)
    }
    m.fg_luma_pyramid_bytes = 2ull * luma_bytes;

    const u32 of_w = (src_w + 7u) / 8u;
    const u32 of_h = (src_h + 7u) / 8u;
    u64 of_bytes = 0u;
    for (u32 l = 0; l < levels; ++l) {
      const u64 ow = (of_w >> l) > 1u ? (of_w >> l) : 1ull;
      const u64 oh = (of_h >> l) > 1u ? (of_h >> l) : 1ull;
      of_bytes += ow * oh * 4ull;  // R32_UINT packed int16x2
    }
    // SCD buffers: scd_histogram (2304 x R32_UINT) + scd_prev (2304 x R32_FLOAT) +
    // scd_temp (3 x R32_UINT) + scd_output (3 x R32_UINT).
    const u64 scd_bytes = (2304ull * 4ull) * 2ull + (3ull * 4ull) * 2ull;
    m.fg_optical_flow_bytes = 2ull * of_bytes + scd_bytes;

    // MV vector fields X/Y (2 x R32_UINT at OF grid) + 6-mip RGBA16F inpainting pyr (half res).
    const u64 mv_field_bytes = 2ull * of_w * of_h * 4ull;
    u64 inpaint_pyr_bytes = 0u;
    u32 pw = src_w / 2u ? src_w / 2u : 1u;
    u32 ph = src_h / 2u ? src_h / 2u : 1u;
    for (u32 mip = 0; mip < 6u; ++mip) {
      inpaint_pyr_bytes += static_cast<u64>(pw) * ph * 8ull;
      pw = pw > 1u ? (pw / 2u) : 1u;
      ph = ph > 1u ? (ph / 2u) : 1u;
    }
    m.fg_vector_field_bytes = mv_field_bytes + inpaint_pyr_bytes;
    m.fg_cbuffer_bytes = 272u;  // 32 + 32 + 192 + 16
    if (depth_enabled) {
      m.fg_depth_bytes = 2ull * src_w * src_h * 4ull;  // prev_depth + curr_depth copy
    }
    if (hud_enabled) {
      m.fg_hud_bytes = static_cast<u64>(src_w) * src_h + sizeof(trt_tfx_fg_cb_fi_hud);
    }
    m.fg_total_bytes = m.fg_history_frames_bytes + m.fg_luma_pyramid_bytes +
                       m.fg_optical_flow_bytes + m.fg_vector_field_bytes +
                       m.fg_cbuffer_bytes + m.fg_depth_bytes + m.fg_hud_bytes;
  }
  m.total_bytes = m.guest_backbuffer_bytes + m.guest_resolve_bytes +
                  m.easu_intermediate_bytes + m.rcas_src_copy_bytes +
                  m.cbuffer_bytes + m.fg_total_bytes;
  return m;
}

#endif // TIRAMISU_TFX_POLICY_H
