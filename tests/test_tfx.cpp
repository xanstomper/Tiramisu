// tiramisu/tests/test_tfx.cpp
// Offline checks for TFX (Tiramisu Flux) policy: the toggle must actually
// decide the pipeline. Off means byte-for-byte legacy (PASS_NONE, no frame
// gen, guest resolution unchanged). On means a real FSR 1 pass with real AMD
// constants, a real frame-gen gate, an adaptive governor that disables on
// low headroom / over-budget FG / already-60fps and re-enables only after a
// cooldown plus a sustained healthy streak, and a pacer that halves the
// display interval when frame gen is active (30 -> 60).
#include "../src/trt/tfx_policy.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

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

static bool nearf(float a, float b) {
  const float d = a - b;
  return d > -1e-6f && d < 1e-6f;
}

static trt_tfx_config cfg_enabled() {
  trt_tfx_config c;
  c.enabled = true;
  c.mode = TRT_TFX_MODE_AUTO;
  c.internal_width = 1280;
  c.internal_height = 720;
  c.sharpness = 80;
  return c;
}

static trt_tfx_adaptive_input healthy_input(i64 now_ns) {
  trt_tfx_adaptive_input in;
  in.now_ns = now_ns;
  in.guest_frame_ms = 33.0f;  // 30fps guest
  in.fg_cost_ms = 2.0f;       // under the 4.0ms FG+upscale bar
  in.headroom_ms = 12.0f;     // above the 9.0ms re-enable threshold
  in.has_headroom = true;
  in.frame_rate_cap = 30;
  in.present_sync = 0;
  in.force_on = false;
  return in;
}

int main() {
  // ---- 1. Mode parsing is a round trip; unknown means auto. ----
  CHECK(trt_tfx_mode_from_string("fsr1") == TRT_TFX_MODE_FSR1, "mode fsr1 parses");
  CHECK(trt_tfx_mode_from_string("integer") == TRT_TFX_MODE_INTEGER, "mode integer parses");
  CHECK(trt_tfx_mode_from_string("rcas") == TRT_TFX_MODE_RCAS, "mode rcas parses");
  CHECK(trt_tfx_mode_from_string("auto") == TRT_TFX_MODE_AUTO, "mode auto parses");
  CHECK(trt_tfx_mode_from_string("bogus") == TRT_TFX_MODE_AUTO, "unknown mode falls back to auto");
  CHECK(trt_tfx_mode_from_string("") == TRT_TFX_MODE_AUTO, "empty mode falls back to auto");
  CHECK(trt_tfx_mode_from_string(nullptr) == TRT_TFX_MODE_AUTO, "null mode falls back to auto");
  CHECK(strcmp(trt_tfx_mode_name(TRT_TFX_MODE_FSR1), "fsr1") == 0, "mode name fsr1");
  CHECK(strcmp(trt_tfx_mode_name(TRT_TFX_MODE_INTEGER), "integer") == 0, "mode name integer");
  CHECK(strcmp(trt_tfx_pass_name(TRT_TFX_PASS_NONE), "off") == 0, "pass name off");
  CHECK(strcmp(trt_tfx_pass_name(TRT_TFX_PASS_EASU_RCAS), "easu+rcas") == 0, "pass name easu+rcas");

  // ---- 2. Sharpness maps to RCAS stops, clamped. ----
  CHECK(nearf(trt_tfx_sharpness_to_stops(80), 0.2f), "sharpness 80 -> 0.2 stops (AMD default)");
  CHECK(trt_tfx_sharpness_to_stops(100) == 0.0f, "sharpness 100 -> 0.0 stops (max crisp)");
  CHECK(trt_tfx_sharpness_to_stops(0) == 1.0f, "sharpness 0 -> 1.0 stops (softest)");
  CHECK(trt_tfx_sharpness_to_stops(250) == 0.0f, "sharpness above 100 clamps to max crisp");
  CHECK(trt_tfx_sharpness_to_stops(-10) == 1.0f, "sharpness below 0 clamps to softest");

  // ---- 3. Render size: off leaves the guest alone; on caps to 720p. ----
  {
    trt_tfx_config off;
    const trt_tfx_render_size s = trt_tfx_resolve_render_size(off, 1920, 1080, 1920, 1080);
    CHECK(s.width == 1920 && s.height == 1080 && !s.overridden,
          "TFX off: guest keeps 1920x1080, not overridden");
  }
  {
    trt_tfx_config c = cfg_enabled();
    const trt_tfx_render_size s = trt_tfx_resolve_render_size(c, 1920, 1080, 1920, 1080);
    CHECK(s.width == 1280 && s.height == 720 && s.overridden,
          "TFX on: 1080p guest capped to 1280x720 internal");
  }
  {
    trt_tfx_config c = cfg_enabled();
    const trt_tfx_render_size s = trt_tfx_resolve_render_size(c, 640, 360, 1920, 1080);
    CHECK(s.width == 640 && s.height == 360 && !s.overridden,
          "small guest below the cap is preserved, not upscaled internally");
  }
  {
    trt_tfx_config c = cfg_enabled();
    c.mode = TRT_TFX_MODE_RCAS;
    const trt_tfx_render_size s = trt_tfx_resolve_render_size(c, 1920, 1080, 1920, 1080);
    CHECK(s.width == 1920 && s.height == 1080 && !s.overridden,
          "RCAS mode leaves the guest at native resolution");
  }
  {
    trt_tfx_config c = cfg_enabled();
    c.internal_width = 0;
    c.internal_height = 0;
    const trt_tfx_render_size s = trt_tfx_resolve_render_size(c, 1920, 1080, 1920, 1080);
    CHECK(s.width == 1920 && s.height == 1080 && !s.overridden,
          "internal 0x0 keeps the guest resolution");
  }
  {
    trt_tfx_config c = cfg_enabled();
    const trt_tfx_render_size s = trt_tfx_resolve_render_size(c, 2560, 1440, 1920, 1080);
    CHECK(s.width == 1280 && s.height == 720 && s.overridden,
          "1440p guest fits inside the 720p internal cap, aspect kept");
  }

  // ---- 4. Pass selection: off is NONE; on is a real FSR pass. ----
  {
    trt_tfx_config off;
    const trt_tfx_pass_plan p = trt_tfx_select_pass(off, 1280, 720, 1920, 1080);
    CHECK(p.pass == TRT_TFX_PASS_NONE, "TFX off: pass is NONE (legacy path)");
  }
  {
    trt_tfx_config c = cfg_enabled();
    const trt_tfx_pass_plan p = trt_tfx_select_pass(c, 1280, 720, 1280, 720);
    CHECK(p.pass == TRT_TFX_PASS_RCAS_ONLY, "same resolution: RCAS-only sharpen");
  }
  {
    trt_tfx_config c = cfg_enabled();
    c.mode = TRT_TFX_MODE_INTEGER;
    const trt_tfx_pass_plan p = trt_tfx_select_pass(c, 640, 360, 1920, 1080);
    CHECK(p.pass == TRT_TFX_PASS_INTEGER && p.integer_scale == 3 &&
              p.viewport_width == 1920 && p.viewport_height == 1080 &&
              p.viewport_x == 0 && p.viewport_y == 0,
          "integer mode: 640x360 scales 3x to fill 1080p, centered");
  }
  {
    trt_tfx_config c = cfg_enabled();
    c.mode = TRT_TFX_MODE_INTEGER;
    const trt_tfx_pass_plan p = trt_tfx_select_pass(c, 320, 180, 1920, 1080);
    CHECK(p.pass == TRT_TFX_PASS_INTEGER && p.integer_scale == 6,
          "integer mode: 320x180 scales 6x to 1080p");
  }
  {
    trt_tfx_config c = cfg_enabled();
    const trt_tfx_pass_plan p = trt_tfx_select_pass(c, 1280, 720, 1920, 1080);
    bool easu_nonzero = false;
    for (int i = 0; i < 4; ++i) easu_nonzero |= (p.easu_const0[i] != 0);
    CHECK(p.pass == TRT_TFX_PASS_EASU_RCAS && easu_nonzero &&
              nearf(p.rcas_stops, 0.2f),
          "upscale: EASU+RCAS with real AMD FSR constants, 0.2 stops at sharpness 80");
  }
  {
    trt_tfx_config c = cfg_enabled();
    const trt_tfx_pass_plan p = trt_tfx_select_pass(c, 2560, 1440, 1920, 1080);
    CHECK(p.pass == TRT_TFX_PASS_EASU_RCAS,
          "supersampled guest downscales through EASU+RCAS");
  }
  {
    trt_tfx_config c = cfg_enabled();
    const trt_tfx_pass_plan p = trt_tfx_select_pass(c, 0, 720, 1920, 1080);
    CHECK(p.pass == TRT_TFX_PASS_NONE, "zero source width disables the pass");
  }

  // ---- 5. Frame-gen gate: the four override modes. ----
  {
    trt_tfx_config c = cfg_enabled();
    c.fg_override = TRT_TFX_FG_OVERRIDE_OFF;
    CHECK(!trt_tfx_fg_active(c), "FG override OFF forces frame gen off");
  }
  {
    trt_tfx_config c = cfg_enabled();
    c.fg_override = TRT_TFX_FG_OVERRIDE_ON;
    c.disable_frame_gen = true;
    CHECK(trt_tfx_fg_active(c), "FG override ON forces frame gen on even when disabled in config");
  }
  {
    trt_tfx_config c = cfg_enabled();
    c.fg_override = TRT_TFX_FG_OVERRIDE_AUTO;
    CHECK(trt_tfx_fg_active(c), "FG AUTO is on when enabled and profile allows it");
    c.profile_fg_enabled = false;
    CHECK(!trt_tfx_fg_active(c), "FG AUTO is off when the profile disables it");
  }
  {
    trt_tfx_config c = cfg_enabled();
    c.fg_override = TRT_TFX_FG_OVERRIDE_INHERIT;
    CHECK(trt_tfx_fg_active(c), "FG inherit is on when enabled");
    c.disable_frame_gen = true;
    CHECK(!trt_tfx_fg_active(c), "FG inherit is off when frame gen is disabled");
    c.disable_frame_gen = false;
    c.enabled = false;
    CHECK(!trt_tfx_fg_active(c), "FG inherit is off when TFX is off");
  }
  {
    CHECK(trt_tfx_fg_depth_mode_from_string("depth") == TRT_TFX_FG_DEPTH_AVAILABLE,
          "depth mode 'depth' parses");
    CHECK(trt_tfx_fg_depth_mode_from_string("flow-only") == TRT_TFX_FG_DEPTH_FLOW_ONLY,
          "depth mode 'flow-only' parses");
    CHECK(trt_tfx_fg_depth_mode_from_string("bogus") == TRT_TFX_FG_DEPTH_UNKNOWN,
          "unknown depth mode is unknown");
    CHECK(strcmp(trt_tfx_fg_depth_mode_name(TRT_TFX_FG_DEPTH_AVAILABLE), "depth") == 0,
          "depth mode name");
  }

  // ---- 6. Adaptive governor: disables on real trouble, recovers slowly. ----
  {
    trt_tfx_adaptive_state st;
    trt_tfx_adaptive_reset(&st);
    CHECK(trt_tfx_adaptive_update(&st, healthy_input(0)) && !st.disabled,
          "healthy 30fps frames keep frame gen on");
  }
  {
    trt_tfx_adaptive_state st;
    trt_tfx_adaptive_reset(&st);
    trt_tfx_adaptive_input in = healthy_input(0);
    in.headroom_ms = 5.0f;  // below the 6ms floor
    CHECK(trt_tfx_adaptive_update(&st, in) && !st.disabled,
          "one low-headroom frame does not disable yet (streak 1 of 2)");
    in.now_ns = 16'666'667LL;
    CHECK(!trt_tfx_adaptive_update(&st, in) && st.disabled &&
              strcmp(st.reason, "headroom-low") == 0,
          "two low-headroom frames disable frame gen (headroom-low)");
  }
  {
    trt_tfx_adaptive_state st;
    trt_tfx_adaptive_reset(&st);
    trt_tfx_adaptive_input in = healthy_input(0);
    in.headroom_ms = 2.0f;  // below the 3ms critical floor
    CHECK(!trt_tfx_adaptive_update(&st, in) && st.disabled,
          "critical headroom disables immediately, no streak needed");
  }
  {
    trt_tfx_adaptive_state st;
    trt_tfx_adaptive_reset(&st);
    trt_tfx_adaptive_input in = healthy_input(0);
    in.fg_cost_ms = 5.0f;  // above the 4ms FG+upscale bar
    CHECK(trt_tfx_adaptive_update(&st, in) && !st.disabled,
          "one over-budget FG frame does not disable yet");
    in.now_ns = 16'666'667LL;
    CHECK(!trt_tfx_adaptive_update(&st, in) && st.disabled &&
              strcmp(st.reason, "fg-overbudget") == 0,
          "two over-budget FG frames disable frame gen (fg-overbudget)");
  }
  {
    trt_tfx_adaptive_state st;
    trt_tfx_adaptive_reset(&st);
    trt_tfx_adaptive_input in = healthy_input(0);
    in.guest_frame_ms = 16.0f;  // already 60fps
    in.frame_rate_cap = 0;
    CHECK(trt_tfx_adaptive_update(&st, in) && !st.disabled, "60fps frame 1 of 3");
    in.now_ns = 16'666'667LL;
    CHECK(trt_tfx_adaptive_update(&st, in) && !st.disabled, "60fps frame 2 of 3");
    in.now_ns = 33'333'334LL;
    CHECK(!trt_tfx_adaptive_update(&st, in) && st.disabled &&
              strcmp(st.reason, "already-60fps") == 0,
          "three already-60fps frames disable frame gen (already-60fps)");
  }
  {
    // Force-on clears a disable.
    trt_tfx_adaptive_state st;
    trt_tfx_adaptive_reset(&st);
    trt_tfx_adaptive_input in = healthy_input(0);
    in.headroom_ms = 2.0f;
    CHECK(!trt_tfx_adaptive_update(&st, in) && st.disabled, "disabled by critical headroom");
    in.force_on = true;
    in.headroom_ms = 12.0f;
    CHECK(trt_tfx_adaptive_update(&st, in) && !st.disabled &&
              strcmp(st.reason, "forced-on") == 0,
          "force-on re-enables frame gen immediately");
  }
  {
    // Re-enable needs the 3s cooldown AND 15 sustained healthy frames.
    trt_tfx_adaptive_state st;
    trt_tfx_adaptive_reset(&st);
    trt_tfx_adaptive_input in = healthy_input(0);
    in.headroom_ms = 2.0f;
    CHECK(!trt_tfx_adaptive_update(&st, in) && st.disabled, "disabled by critical headroom");
    const i64 disabled_at = st.disabled_at_ns;
    // Healthy frames inside the cooldown do not re-enable.
    for (int i = 0; i < 20; ++i) {
      trt_tfx_adaptive_input h = healthy_input(disabled_at + (i + 1) * 16'666'667LL);
      CHECK(!trt_tfx_adaptive_update(&st, h) && st.disabled,
            "healthy frames inside the 3s cooldown stay disabled");
    }
    // After the cooldown, 14 healthy frames are not enough; the 15th re-enables.
    i64 t = disabled_at + TRT_TFX_ADAPTIVE_COOLDOWN_NS + 16'666'667LL;
    for (int i = 0; i < 14; ++i) {
      trt_tfx_adaptive_input h = healthy_input(t + i * 16'666'667LL);
      CHECK(!trt_tfx_adaptive_update(&st, h) && st.disabled,
            "fewer than 15 healthy frames after cooldown stay disabled");
    }
    {
      trt_tfx_adaptive_input h = healthy_input(t + 14 * 16'666'667LL);
      CHECK(trt_tfx_adaptive_update(&st, h) && !st.disabled &&
                strcmp(st.reason, "recovered") == 0 && st.reenable_count == 1,
            "15th healthy frame after cooldown re-enables frame gen");
    }
    // A dip during recovery resets the healthy streak.
    {
      trt_tfx_adaptive_state st2;
      trt_tfx_adaptive_reset(&st2);
      trt_tfx_adaptive_input bad = healthy_input(0);
      bad.headroom_ms = 2.0f;
      CHECK(!trt_tfx_adaptive_update(&st2, bad) && st2.disabled, "disabled again");
      const i64 d2 = st2.disabled_at_ns;
      i64 t2 = d2 + TRT_TFX_ADAPTIVE_COOLDOWN_NS + 16'666'667LL;
      for (int i = 0; i < 10; ++i) {
        trt_tfx_adaptive_input h = healthy_input(t2 + i * 16'666'667LL);
        CHECK(!trt_tfx_adaptive_update(&st2, h) && st2.disabled, "10 healthy frames banked");
      }
      trt_tfx_adaptive_input dip = healthy_input(t2 + 10 * 16'666'667LL);
      dip.headroom_ms = 5.0f;  // unhealthy: resets the streak
      CHECK(!trt_tfx_adaptive_update(&st2, dip) && st2.disabled &&
                st2.healthy_streak == 0,
            "an unhealthy frame during recovery resets the healthy streak");
    }
  }

  // ---- 7. Pacer: 30fps real period, half the interval when FG is on. ----
  {
    trt_tfx_pacer_state st;
    trt_tfx_pacer_reset(&st);
    CHECK(trt_tfx_pacer_resolve_real_period_ns(&st, 30, 0, true, false) == 33'333'333LL,
          "30fps cap resolves to a 33.33ms real period");
    st.smoothed_guest_period_ns = 33'333'333LL;
    CHECK(trt_tfx_pacer_resolve_real_period_ns(&st, 0, 0, true, true) == 33'333'333LL,
          "FG active with a 30fps guest cadence holds the 30fps real period");
  }
  {
    trt_tfx_pacer_state st;
    trt_tfx_pacer_reset(&st);
    const trt_tfx_pacer_plan plan =
        trt_tfx_pacer_plan_frame(&st, 1'000'000'000LL, 30, 0, true, true, true);
    CHECK(plan.active && plan.real_period_ns == 33'333'333LL &&
              plan.half_period_ns == 16'666'666LL,
          "pacer halves the display interval when FG is on (30 -> 60)");
    const trt_tfx_pacer_plan plan2 =
        trt_tfx_pacer_plan_frame(&st, 1'000'000'000LL, 30, 0, true, false, true);
    CHECK(plan2.active && plan2.real_period_ns == 33'333'333LL &&
              plan2.half_period_ns == 33'333'333LL,
          "pacer keeps the full interval when FG is off");
  }

  // ---- 8. FG pyramid + memory budget are sane. ----
  {
    CHECK(trt_tfx_fg_pyramid_levels(1280, 720) == 7, "720p optical-flow pyramid has 7 levels");
    CHECK(trt_tfx_fg_level_dim(1280, 3) == 160, "pyramid level 3 of 1280 is 160");
    CHECK(trt_tfx_fg_level_dim(720, 6) == 11, "pyramid level 6 of 720 is 11");
  }
  {
    const trt_tfx_memory_budget off =
        trt_tfx_estimate_memory(TRT_TFX_PASS_NONE, 1280, 720, 1920, 1080, 4, true, 1);
    CHECK(off.total_bytes == 0, "pass NONE budgets zero bytes");
    const trt_tfx_memory_budget nofg = trt_tfx_estimate_memory(
        TRT_TFX_PASS_EASU_RCAS, 1280, 720, 1920, 1080, 4, true, 1, false, false, false);
    CHECK(nofg.total_bytes > 0 && nofg.fg_total_bytes == 0,
          "upscale without FG budgets backbuffer + intermediates, no FG bytes");
    const trt_tfx_memory_budget fg = trt_tfx_estimate_memory(
        TRT_TFX_PASS_EASU_RCAS, 1280, 720, 1920, 1080, 4, true, 1, true, true, true);
    CHECK(fg.total_bytes > nofg.total_bytes && fg.fg_total_bytes > 0 &&
              fg.fg_history_frames_bytes > 0 && fg.fg_optical_flow_bytes > 0,
          "upscale with FG budgets history + optical flow on top");
  }

  // ---- 9. FG pipe failure never fails a present. ----
  {
    CHECK(trt_tfx_fg_pipe_failure_action(TRT_TFX_FG_STAGE_INTERPOLATE) ==
              TRT_TFX_FG_PIPE_FAIL_SKIP_GENERATED,
          "FG pipe failure on INTERPOLATE skips the generated frame");
    CHECK(trt_tfx_fg_pipe_failure_action(TRT_TFX_FG_STAGE_COMMIT_REAL) ==
              TRT_TFX_FG_PIPE_FAIL_DEGRADE_UPSCALE,
          "FG pipe failure on COMMIT_REAL degrades to upscale-only");
    CHECK(trt_tfx_fg_pipe_failure_action(TRT_TFX_FG_STAGE_OFF) ==
              TRT_TFX_FG_PIPE_FAIL_DEGRADE_UPSCALE,
          "FG pipe failure on OFF degrades (defensive default)");
  }

  // ---- 10. FG shaders: no signed int % or / (Xbox X3556). ----
  // Every integer modulus/division in the FSR 3.1 optical-flow /
  // frame-interpolation shaders must be uint: Xbox D3DCompile rejects
  // signed int % and / (X3556) and one surviving site fails the whole FG
  // pipe build. Assert each fixed site is in its uint form and the old
  // signed form is gone. (The gate runs from the repo root, so the
  // relative paths below resolve; a missing file is a failure, not a skip.)
  {
    auto file_has_line = [](const char* path, const char* needle) {
      FILE* f = fopen(path, "rb");
      if (!f) return false;
      char line[1024];
      bool found = false;
      while (fgets(line, sizeof(line), f)) {
        if (strstr(line, needle)) {
          found = true;
          break;
        }
      }
      fclose(f);
      return found;
    };
    const char* scale =
        "src/trt/fsr3_fg/opticalflow/ffx_opticalflow_scale_optical_flow_advanced_v5.h";
    CHECK(file_has_line(scale, "(FfxUInt32)iLocalId.z % 2u"),
          "SCALE_OF: local-id modulus is uint");
    CHECK(file_has_line(scale, "(FfxUInt32)iGlobalId.x / 2u"),
          "SCALE_OF: global-id division is uint");
    CHECK(!file_has_line(scale, "(iLocalId.z % 2)"),
          "SCALE_OF: no signed local-id modulus remains");
    CHECK(!file_has_line(scale, "(iGlobalId.x / 2) + xOffset"),
          "SCALE_OF: no signed global-id division remains");
    const char* scd =
        "src/trt/fsr3_fg/opticalflow/ffx_opticalflow_generate_scd_histogram.h";
    CHECK(file_has_line(scd, "(FfxUInt32)iLocalIndex % (FfxUInt32)LBASE"),
          "SCD_HISTOGRAM: scrambling offset is uint");
    CHECK(!file_has_line(scd, "iLocalIndex % LBASE"),
          "SCD_HISTOGRAM: no signed scrambling modulus remains");
    const char* common =
        "src/trt/fsr3_fg/frameinterpolation/ffx_frameinterpolation_common.h";
    CHECK(file_has_line(common, "(FfxUInt32)iTexSize.x / 2u"),
          "VECTOR_FIELD: mip halving is uint");
    CHECK(!file_has_line(common, "iTexSize /= 2"),
          "VECTOR_FIELD: no signed mip halving remains");
    const char* inpaint =
        "src/trt/fsr3_fg/frameinterpolation/ffx_frameinterpolation_inpainting.h";
    CHECK(file_has_line(inpaint, "(FfxUInt32)iTexSize.x / 2u"),
          "INPAINTING: mip halving is uint");
    CHECK(!file_has_line(inpaint, "iTexSize /= 2"),
          "INPAINTING: no signed mip halving remains");
  }

  printf("\n%d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
