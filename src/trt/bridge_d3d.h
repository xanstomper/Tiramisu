// tiramisu/src/trt/bridge_d3d.h
// The graphics bridge: a PC game's D3D11/DXGI calls have to end up on the
// host's CoreWindow swapchain.
//
// The console has no HWND, so a game's own CreateSwapChainForHwnd(fakeHWND)
// cannot work, and UWP has no D3D9 at all. The bridge therefore:
//   - hands the guest the HOST's ID3D11Device/ID3D11DeviceContext, so the
//     guest's resources live in the same device as the host's swapchain;
//   - hands the guest a factory whose CreateSwapChain* returns the HOST's
//     swapchain (the guest then renders into the host's backbuffer);
//   - forwards everything else (adapter enumeration, window association)
//     to the console's real DXGI factory.
//
// The device and context are passed through. The factory and swapchain
// translate desktop DXGI calls for the host CoreWindow.
#ifndef TIRAMISU_BRIDGE_D3D_H
#define TIRAMISU_BRIDGE_D3D_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct trt_tfx_rect {
  i32 x, y, width, height;
} trt_tfx_rect;

typedef struct trt_tfx_present_desc {
  u32 mode;            // trt_tfx_pass_kind
  u32 src_width, src_height;
  u32 dst_width, dst_height;
  u32 integer_scale;
  u32 viewport_x, viewport_y, viewport_width, viewport_height;
  u32 easu_const0[4];
  u32 easu_const1[4];
  u32 easu_const2[4];
  u32 easu_const3[4];
  u32 rcas_const0[4];
  u32 sharpness;       // 0..100
  u32 requested_mode;  // trt_tfx_mode_kind
  u32 frame_gen_stage; // trt_tfx_fg_stage (0=Phase 0/off, 1=interpolate, 2=commit real)
  // Phase 2 Dispatch A: depth disocclusion + HUD compositing metadata
  void* depth_resource;  // ID3D11DepthStencilView* (if depth_is_dsv) or ID3D11Texture2D*
  u32 depth_is_dsv;
  u32 depth_width;
  u32 depth_height;
  u32 depth_format;      // DXGI_FORMAT of identified depth view
  u32 depth_enabled;     // 1 = depth view identified and enabled, 0 = off/fallback
  u32 depth_inverted;    // 1 = reversed-Z detected, 0 = standard-Z
  u32 hud_enabled;       // 1 = HUD compositing enabled
  u32 hud_nearest;       // 0 = curr_real, 1 = prev_real
  u32 hud_rect_count;    // 0..8
  trt_tfx_rect hud_rects[8];
  u32 hud_pre_captured;  // 1 = capture_tfx_pre_hud captured pre-HUD scene
  // Phase 2 Dispatch B: global camera motion gate
  u32 camera_enabled;    // 1 = camera pan derivation/compensation enabled
} trt_tfx_present_desc;

typedef struct trt_tfx_stats {
  u32 enabled;
  u32 active_pass;       // trt_tfx_pass_kind
  u32 requested_mode;    // trt_tfx_mode_kind
  u32 src_width, src_height;
  u32 dst_width, dst_height;
  u32 sharpness;
  u64 upscale_present_calls;
  u64 easu_rcas_calls;
  u64 integer_calls;
  u64 rcas_only_calls;
  u64 fallback_calls;
  u64 allocated_bytes;
  u32 frame_gen_enabled;
  u64 fg_generated_frames;
  u64 fg_real_frames;
  // Phase 2 Dispatch A depth + HUD evidence
  u32 depth_enabled;
  u32 depth_identified;
  u32 depth_fallback_flow_only;
  u32 depth_format;
  u32 depth_width;
  u32 depth_height;
  u32 depth_draws;
  u32 depth_inverted;
  char depth_binding[48];
  u32 hud_enabled;
  u32 hud_detected;
  u32 hud_draws;
  u32 hud_rect_count;
  trt_tfx_rect hud_rects[8];
  // Phase 2 Dispatch B camera motion evidence
  u32 camera_enabled;
  u32 camera_active;
  u32 camera_fallback_per_pixel;
  float camera_mv_x;
  float camera_mv_y;
  float camera_inlier_ratio;
  u32 camera_samples;
  char camera_reason[48];
  // Phase 3 pacing, adaptive governor & per-game profile telemetry
  u32 fg_adaptive_disabled;
  u32 fg_disable_count;
  u32 fg_reenable_count;
  u32 fg_override_mode;      // trt_tfx_fg_override_mode
  u32 profile_fg_enabled;
  u32 profile_fg_depth_mode; // trt_tfx_fg_depth_mode
  float last_headroom_ms;
  float last_fg_cost_ms;
  float last_guest_frame_ms;
  float pacing_jitter_max_ms;
  float pacing_jitter_avg_ms;
  u64 pacing_samples;
  char fg_adaptive_reason[48];
  char profile_fg_reason[96];
} trt_tfx_stats;

// Live stream (issue #16, slice 1: video only). The host encoder publishes its
// counters here; /api/render-status reads them. Every field is a plain number
// except the error text, which is empty while the stream is healthy.
typedef struct trt_record_stats {
  u32 active;
  u32 fps;              // rounded encode rate over the last second
  u32 bitrate_bps;
  u64 frames_encoded;
  u64 bytes_sent;       // fMP4 bytes handed to stream clients
  char error[160];      // last encoder failure, "" when none
  // --- audio (slice 2) ------------------------------------------------------
  u32 audio_active;     // the AAC encoder is up and encoding
  u32 audio_bitrate_bps;  // rolling 1 s window, like video
  u64 audio_frames_encoded;  // AAC frames (1024 samples each)
  char audio_error[160];  // last audio failure, "" when none
} trt_record_stats;

void trt_gpu_set_record_stats(const trt_record_stats* stats);
void trt_gpu_get_record_stats(trt_record_stats* stats);

typedef struct trt_tfx_settings {
  int enabled;
  int mode;             // trt_tfx_mode_kind
  u32 internal_width;   // default 1280
  u32 internal_height;  // default 720
  int sharpness;        // 0..100 (default 80)
  int disable_frame_gen;
  int disable_depth;
  int disable_hud;
  int disable_camera;
  int fg_override;      // trt_tfx_fg_override_mode (0=inherit, 1=off, 2=auto, 3=on)
} trt_tfx_settings;

typedef struct trt_tfx_camera_result {
  u32 active;            // 1 = reliable global camera MV applied, 0 = fallback to per-pixel flow
  u32 fallback;          // 1 = fell back to per-pixel flow
  float mv_px_x;         // dominant global MV in pixels (curr -> prev)
  float mv_px_y;
  float mv_uv_x;         // dominant global MV in normalized UV (curr -> prev)
  float mv_uv_y;
  float inlier_ratio;    // fraction of non-HUD blocks agreeing with dominant MV (0..1)
  u32 block_count;       // non-HUD optical-flow blocks analyzed
  char reason[48];       // "ok" | "disabled" | "scene-change" | "static" | "no-consensus" | "readback-unavailable"
} trt_tfx_camera_result;

// What the host provides (real COM pointers).
typedef struct trt_gpu_hooks {
  void* device;      // ID3D11Device*
  void* context;     // ID3D11DeviceContext*
  void* swapchain;   // IDXGISwapChain1* (over the CoreWindow)
  void* factory;     // IDXGIFactory2* (the console's real one)
  unsigned feature_level;
  unsigned width, height;
  // Optional Wave 2A host hooks (null in offline tests):
  void* factory6;        // IDXGIFactory6* (if host DXGI >= 1.6)
  void* swapchain3;      // IDXGISwapChain3* for active D3D11 CoreWindow swapchain
  void* d3d12_device;    // ID3D12Device*
  void* d3d12_swapchain; // IDXGISwapChain3* bound to active D3D12 command queue
  int (TRT_GUEST_ABI *acquire_d3d12_swapchain)(void* queue, u32 width, u32 height,
                                               u32 fmt, u32 count,
                                               void** out_swapchain);
  void (*restore_d3d11_swapchain)(void);
  int (TRT_GUEST_ABI *d3d11on12_create)(void* device, u32 flags,
                                          const void* levels, u32 level_count,
                                          void* const* queues, u32 num_queues,
                                          u32 node_mask, void** out_device,
                                          void** out_ctx, u32* out_level);
  int (TRT_GUEST_ABI *configure_d3d11_swapchain)(u32 width, u32 height,
                                                    u32 format, u32 buffer_count,
                                                    u32 swap_effect, u32 sample_count,
                                                    u32 sample_quality);
  int (TRT_GUEST_ABI *get_d3d11_backbuffer)(u32 index, const void* iid, void** out);
  void (TRT_GUEST_ABI *prepare_d3d11_present)(void);
  // In-game overlay: called from the Present path after prepare_d3d11_present
  // has the guest frame in the backbuffer, before the real Present flips it.
  // The host hook no-ops unless the overlay menu is open.
  void (TRT_GUEST_ABI *composite_overlay)(void);
  // Live stream capture: called from the Present path after the TFX upscale
  // and the overlay composite, once per presented frame (generated frames
  // included). The host hook is one atomic flag check while streaming is off.
  void (TRT_GUEST_ABI *capture_record_frame)(void);
  // TFX Phase 0 (FSR 1 EASU+RCAS / integer / RCAS-only) swapchain present
  // hook. Returns 0 (S_OK) when handled; negative HRESULT falls back to
  // prepare_d3d11_present. Never invoked while TFX is disabled.
  int (TRT_GUEST_ABI *upscale_d3d11_present)(const trt_tfx_present_desc* desc);
  // TFX Phase 2: optional pre-HUD scene snapshot hook triggered by context proxy
  // right before the first late fullscreen-viewport alpha-blended UI quad draw.
  void (TRT_GUEST_ABI *capture_tfx_pre_hud)(void);
  // TFX Phase 3: optional waitable-swapchain display slot wait (returns 0 on
  // waitable signal, 1 on timeout/unavailable, <0 on failure). Null in offline
  // tests and when waitable swapchain is inactive.
  int (TRT_GUEST_ABI *wait_tfx_present_slot)(u32 timeout_ms);
} trt_gpu_hooks;

void trt_gpu_set_hooks(const trt_gpu_hooks* hooks);
const trt_gpu_hooks* trt_gpu_hooks_get(void);

// Host capability probes for the launch preflight (0 = absent):
//   host_device    - an ID3D11Device + ID3D11DeviceContext pair is installed
//   host_d3d12     - an ID3D12Device is installed (0 = D3D12 is recorded only)
//   host_swapchain - a window swapchain exists, so frames reach a window
int trt_gpu_host_device_present(void);
int trt_gpu_host_d3d12_present(void);
int trt_gpu_host_swapchain_present(void);

// D3D11 bridge activity for the current guest launch.
typedef struct trt_gpu_render_stats {
  u32 d3d11_device_calls;
  u32 d3d11_swapchains;
  u32 d3d11_get_buffer_calls;
  u32 d3d11_present_calls;
  u32 d3d11_successful_presents;
  int d3d11_last_present_result;
  u32 d3d11_swap_effect;
  u32 d3d11_buffer_count;
  u32 d3d11_stable_backbuffer;
  u32 d3d11_width, d3d11_height;
  u32 d3d11_sample_count, d3d11_sample_quality;
} trt_gpu_render_stats;

typedef struct trt_gpu_resize_stats {
  u64 client_window;  // internal guest HWND for correlating USER32 dimensions
  u32 target_calls, target_width, target_height;
  int target_result;
  u32 buffer_calls, buffer_requested_width, buffer_requested_height;
  u32 buffer_client_width, buffer_client_height, buffer_present_count;
  int buffer_result;
  u32 exclusive_requests;
} trt_gpu_resize_stats;

void trt_gpu_get_resize_stats(trt_gpu_resize_stats* stats);

int trt_gpu_d3d11_uses_stable_backbuffer(u32 buffer_count, u32 swap_effect);
// Count nonblack RGB/BGR pixels in a CPU readback without counting alpha or padding.
u32 trt_gpu_count_lit_rgb32(const void* pixels, u32 width, u32 height, u32 row_pitch);

void trt_gpu_reset_render_stats(void);
void trt_gpu_get_render_stats(trt_gpu_render_stats* stats);
void trt_gpu_set_tfx_config(const trt_tfx_settings* cfg);
void trt_gpu_get_tfx_config(trt_tfx_settings* out);
int trt_gpu_tfx_is_enabled(void);
int trt_gpu_tfx_fg_is_active(void);
void trt_gpu_set_tfx_allocated_bytes(u64 bytes);
void trt_gpu_report_tfx_timing(float fg_gpu_ms, float guest_gpu_ms);
void trt_gpu_set_tfx_forced_headroom(int active, float headroom_ms);
void trt_gpu_set_tfx_adaptive_cooldown_ms(u32 cooldown_ms);
void trt_gpu_get_tfx_stats(trt_tfx_stats* stats);
void trt_gpu_derive_tfx_camera_from_of(
    const u32* of_packed, u32 of_w, u32 of_h, u32 img_w, u32 img_h,
    u32 row_pitch_bytes, const trt_tfx_rect* hud_rects, u32 hud_rect_count,
    int camera_disabled, int scene_changed, trt_tfx_camera_result* out);

// Register d3d11.dll / dxgi.dll as BUILTIN with the bridge functions.
int trt_bridge_register_d3d(void);

#ifdef __cplusplus
}
#endif

#endif // TIRAMISU_BRIDGE_D3D_H
