// tiramisu/src/host/swapchain.cpp
// D3D11 & D3D12 flip-model swapchain management on a CoreWindow.
// Host UI always uses D3D11 + D2D1; when a guest game requests a D3D12
// swapchain via IDXGIFactory::CreateSwapChain*(command_queue, ...), the
// CoreWindow swapchain is cleanly rebound to that ID3D12CommandQueue and
// restored to D3D11 when the guest exits back to the launcher.
#include "swapchain.h"
#include "cursor_policy.h"
#include "cursor_art.h"
#include "console_detect.h"
#include "host_log.h"
#include "d3d9_backend.hpp"
#include "gl_backend.hpp"
#include "vk_backend.hpp"

#include "../trt/bridge_d3d.h"
#include "../trt/bridge_d3d12.h"
#include "../trt/bridge_d3dx.h"
#include "../trt/input.h"
#include "../trt/bridge_img.h"
#include <algorithm>

#include <d3d11on12.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include "settings.h"
#include "dashboard_motion_gpu.h"
#include <atomic>
#include <chrono>
#include <mutex>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace longan {

// ui.cpp: composites the in-game overlay into the backbuffer (Present hook).
void ui_overlay_composite();
bool ui_overlay_is_open();

namespace {
winrt::com_ptr<IUnknown> g_window;
winrt::com_ptr<ID3D11Device1> g_device;
winrt::com_ptr<ID3D11DeviceContext1> g_ctx;
winrt::com_ptr<IDXGISwapChain1> g_swap;
winrt::com_ptr<IDXGISwapChain3> g_swap3;
winrt::com_ptr<ID3D11RenderTargetView> g_rtv;
winrt::com_ptr<ID3D11Texture2D> g_guest_backbuffer, g_guest_resolved;
// A resource-owned serial survives while any guest view references the texture.
// It distinguishes an old virtual backbuffer from an ordinary offscreen target.
constexpr GUID kGuestBufferSerial{0x77349d26, 0x7fc0, 0x4acb,
                                  {0x90, 0x42, 0x73, 0x38, 0xab, 0x22, 0x63, 0xc5}};
uint64_t g_next_buffer_serial = 0;
std::atomic<uint64_t> g_active_buffer_serial{0};
std::atomic<unsigned> g_tagged_buffers{0}, g_buffer_tag_failures{0};
std::atomic<unsigned> g_bound_active{0}, g_bound_retired{0}, g_bound_untagged{0};
std::atomic<unsigned> g_rgb_writes_disabled{0}, g_sample_mask_zero{0};
DXGI_FORMAT g_guest_resolve_format = DXGI_FORMAT_UNKNOWN;
winrt::com_ptr<ID3D11Query> g_guest_draw_query;
winrt::com_ptr<ID3D11Query> g_coverage_query;
bool g_coverage_pending = false;
std::atomic<unsigned> g_coverage_samples{0};
std::atomic<unsigned long long> g_max_passing_samples{0};
std::atomic<int> g_coverage_result{0};
bool g_guest_draw_query_active = false;
bool g_guest_draw_query_pending = false;
std::atomic<unsigned> g_guest_draw_state{0}, g_guest_draw_samples{0};
std::atomic<unsigned> g_guest_nonempty_draw_samples{0};
unsigned g_guest_draw_samples_remaining = 120;
unsigned g_guest_draw_pause = 0;
std::atomic<unsigned long long> g_guest_draw_vertices{0}, g_guest_draw_pixels{0};
std::atomic<int> g_guest_draw_result{0};
constexpr unsigned kGuestProbeGrid = 4;
struct surface_sample {
  winrt::com_ptr<ID3D11Texture2D> texture;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  bool pending = false;
  unsigned lit = 0;
  unsigned nontransparent_lit = 0;
};
surface_sample g_guest_surface_probe, g_host_surface_probe, g_other_surface_probe;
std::atomic<unsigned> g_surface_samples{0}, g_guest_lit_pixels{0}, g_host_lit_pixels{0};
std::atomic<unsigned> g_surface_guest_rtv{0}, g_surface_other_rtv{0};
std::atomic<unsigned> g_other_surface_samples{0}, g_other_lit_pixels{0};
std::atomic<unsigned> g_other_width{0}, g_other_height{0}, g_other_format{0};
std::atomic<int> g_other_surface_result{0};
surface_sample g_shader_input_surface;
std::mutex g_shader_views_mutex;
guest_shader_views g_shader_views{};
std::atomic<unsigned> g_shader_input_snapshots{0}, g_shader_input_bound{0};
std::atomic<unsigned> g_shader_input_samples{0}, g_shader_input_lit{0};
std::atomic<unsigned> g_shader_input_slot{0}, g_shader_input_width{0};
std::atomic<unsigned> g_shader_input_height{0}, g_shader_input_format{0};
std::atomic<int> g_shader_input_result{0};
std::atomic<unsigned> g_bc3_samples{0}, g_bc3_nontransparent_lit_peak{0};
std::atomic<int> g_surface_probe_result{0};
unsigned g_surface_probe_interval = 0;
winrt::com_ptr<IDXGIFactory2> g_factory;
winrt::com_ptr<IDXGIFactory6> g_factory6;
winrt::com_ptr<ID3D12Device> g_d3d12_device;
winrt::com_ptr<IDXGISwapChain3> g_d3d12_swap;
bool g_in_d3d12 = false;
std::atomic<bool> g_guest_cursor_visible{false};
std::atomic<uint64_t> g_guest_cursor_present_ms{0};
unsigned g_w = 1280, g_h = 720;
unsigned g_backbuffer_width = 1280, g_backbuffer_height = 720;
unsigned g_fl = D3D_FEATURE_LEVEL_11_0;

const char* k_vs = R"(struct VSOut { float4 p : SV_POSITION; float2 uv : UV; };
VSOut main(uint id : SV_VertexID) {
  VSOut o;
  // Clockwise winding in D3D11 NDC (+Y up) so default CULL_BACK never culls!
  float2 quad[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };
  float2 uv[3]   = { float2(0,1),   float2(0,-1), float2(2,1) };
  o.p = float4(quad[id], 0, 1);
  o.uv = uv[id];
  return o;
})";

// Ultra-Crisp 60 FPS Sony PSP / PS3 XMB Silk Wave Shader.
// Lifted neutral studio matte-black canvas (#0F1013 -> #191B1F — true neutral
// black, NOT crushed pitch-black, ZERO pink/purple/navy) with 5 high-definition
// layered translucent silver-white silk ribbons, crisp luminous crests, caustic
// fold sheen, and zero-banding dithering.
const char* k_ps = R"(
cbuffer BgParams : register(b0) {
  float4 uTimeRes; // x = time (sec), y = width, z = height, w = 0
  float4 uTheme;   // xyz = tint RGB, w = style (0=Waves..7=Neon Grid)
  float4 uMisc;    // x = brightness (0.5..1.0), yzw = unused
};
struct VSOut { float4 p : SV_POSITION; float2 uv : UV; };

float bgHash(float2 p) {
  return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453123);
}

// Compute one high-definition PSP XMB silk ribbon:
// returns (translucent silk veil, razor-sharp luminous crest, caustic sheen)
float3 pspRibbon(float2 uv, float t, float baseY, float amp, float freq,
                 float speed, float phase, float thickness) {
  float x = uv.x * 6.2831853;
  // Multi-harmonic organic wave with gentle phase modulation
  float ph = phase + 0.35 * sin(t * (speed * 0.37) + uv.x * 1.4);
  float y0 = baseY
           + amp * 0.54 * sin(x * freq + t * speed + ph)
           + amp * 0.28 * sin(x * (freq * 1.68) - t * (speed * 0.64) + phase * 1.8)
           + amp * 0.12 * cos(x * (freq * 2.55) + t * (speed * 1.18) - phase * 0.7)
           + amp * 0.06 * sin(x * (freq * 3.80) - t * (speed * 1.55) + phase * 2.3);
  float d = uv.y - y0;

  // Translucent layered silk drapery flowing below the wave crest
  float downVeil = exp(-pow(max(d, 0.0) / thickness, 1.85)) * smoothstep(-0.016, 0.014, d);
  // Soft volumetric glow hugging both sides of the ribbon spine
  float softGlow = exp(-abs(d) / (thickness * 0.26)) * 0.52;
  // Razor-sharp anti-aliased PSP pearlescent crest filament
  float crest = exp(-pow(d / 0.0028, 2.0));
  // Secondary ultra-fine mirror highlight slightly offset beneath crest
  float subCrest = exp(-pow((d - 0.009) / 0.0045, 2.0)) * 0.42;

  // Flowing specular light traveling along the folds of the silk
  float caustic = 0.65 + 0.35 * pow(0.5 + 0.5 * sin(x * (freq * 1.45) + t * (speed * 0.92) + phase), 2.0);
  float body = (downVeil * 0.68 + softGlow * 0.32) * caustic;
  float edge = (crest + subCrest) * (0.76 + 0.24 * caustic);
  return float3(body, edge, caustic * downVeil);
}

float4 main(VSOut i) : SV_Target {
  float t = uTimeRes.x * 0.58;
  float2 uv = i.uv;
  float3 col = float3(0.0, 0.0, 0.0);

  if (uTheme.w < 0.5) {
    // Neutral lifted studio matte-black gradient (black, NOT pitch-crushed dark black!)
    float3 colTop = float3(0.058, 0.060, 0.066);  // #0F0F11 soft studio black
    float3 colMid = float3(0.102, 0.106, 0.116);  // #1A1B1E elevated neutral charcoal
    float3 colBot = float3(0.052, 0.054, 0.060);  // #0D0E0F matte obsidian
    float midBand = exp(-pow((uv.y - 0.56) / 0.38, 2.0));
    float3 canvas = lerp(lerp(colTop, colBot, uv.y), colMid, midBand);

    // Subtle neutral silver studio key-light breathing behind the ribbons
    float keyGlow = exp(-pow((uv.y - 0.58) / 0.26, 2.0)) *
                    (0.78 + 0.22 * sin(uv.x * 3.14159 + t * 0.32));
    canvas += float3(0.048, 0.050, 0.056) * keyGlow;
    canvas = lerp(canvas, uTheme.rgb * 0.03, 0.22);

    float3 rib = float3(0.0, 0.0, 0.0);

    // Ribbon 1 (Deep background atmospheric mist — cool neutral silver)
    float3 w1 = pspRibbon(uv, t, 0.44, 0.080, 0.62, 0.36, 0.3, 0.19);
    rib += float3(0.28, 0.29, 0.32) * w1.x * 0.28;
    rib += float3(0.62, 0.64, 0.68) * w1.y * 0.16;

    // Ribbon 2 (Upper-mid drifting silk — brushed titanium-silver)
    float3 w2 = pspRibbon(uv, t, 0.53, 0.088, 0.78, -0.48, 1.9, 0.15);
    rib += float3(0.38, 0.39, 0.42) * w2.x * 0.32;
    rib += float3(0.82, 0.84, 0.87) * w2.y * 0.28;

    // Ribbon 3 (Primary iconic PSP hero silk wave — brilliant liquid pearl-white)
    float3 w3 = pspRibbon(uv, t, 0.61, 0.074, 0.92, 0.62, 4.1, 0.12);
    rib += float3(0.50, 0.51, 0.54) * w3.x * 0.38;
    rib += float3(0.96, 0.97, 0.99) * w3.y * 0.50;
    rib += float3(0.22, 0.23, 0.26) * w3.z * 0.16;

    // Ribbon 4 (Foreground counter-wave — crisp platinum filament)
    float3 w4 = pspRibbon(uv, t, 0.70, 0.058, 1.10, -0.74, 0.9, 0.092);
    rib += float3(0.46, 0.47, 0.49) * w4.x * 0.30;
    rib += float3(0.90, 0.91, 0.93) * w4.y * 0.38;

    // Ribbon 5 (Fine lower-screen whisper ribbon for full-frame balance)
    float3 w5 = pspRibbon(uv, t, 0.82, 0.040, 1.32, 0.85, 2.7, 0.070);
    rib += float3(0.36, 0.37, 0.39) * w5.x * 0.22;
    rib += float3(0.78, 0.79, 0.82) * w5.y * 0.24;

    float ribLum = dot(rib, float3(0.299, 0.587, 0.114));
    float tintLum = max(dot(uTheme.rgb, float3(0.299, 0.587, 0.114)), 0.60);
    float3 ribTinted = ribLum * (uTheme.rgb / tintLum);
    rib = lerp(rib, ribTinted, 0.60);

    col = canvas + rib;

    // Gentle studio edge falloff (keeps corners rich matte-black, never crushed)
    float2 vp = uv - 0.5;
    float vig = 1.0 - dot(vp * float2(0.46, 0.58), vp * float2(0.46, 0.58));
    col *= saturate(0.80 + 0.24 * vig);
  } else if (uTheme.w < 1.5) {
    // Style 1: Smooth theme-tinted vertical gradient
    col = lerp(uTheme.rgb * 0.16, float3(0.012, 0.012, 0.014), smoothstep(0.0, 1.0, uv.y));
    float2 vp = uv - 0.5;
    float vig = 1.0 - dot(vp * float2(0.46, 0.58), vp * float2(0.46, 0.58));
    col *= saturate(0.80 + 0.24 * vig);
  } else if (uTheme.w < 2.5) {
    // Style 2: Solid near-black with subtle theme whisper
    col = float3(0.016, 0.016, 0.018) + uTheme.rgb * 0.012;
  } else if (uTheme.w < 3.5) {
    // Style 3: Aurora — layered northern-lights curtains
    float3 tint = uTheme.rgb;
    float tintLuma = dot(tint, float3(0.299, 0.587, 0.114));
    col = float3(0.014, 0.015, 0.018) + tint * 0.018;
    float botFade = 1.0 - smoothstep(0.35, 1.0, uv.y);
    [unroll]
    for (int a = 0; a < 3; ++a) {
      float fi = (float)a;
      float yi = 0.60 + 0.10 * sin(uv.x * 3.0 + t * 0.25 + fi * 1.7) + fi * 0.085;
      float wave = saturate(0.45 + 0.55 * sin(uv.x * 8.0 - t * 0.6 + fi * 2.1));
      float intensity = exp(-abs(uv.y - yi) * (14.0 - fi * 2.0)) * wave * botFade;
      float3 bandCol = tint * 0.8 + float3(0.1, 0.25, 0.18) * (1.0 - tintLuma);
      if (a == 1) bandCol = lerp(bandCol, tint.gbr, 0.5);
      col += bandCol * intensity * 0.16;
    }
  } else if (uTheme.w < 4.5) {
    // Style 4: Starfield — two parallax layers of hash stars + faint nebula
    float3 tint = uTheme.rgb;
    float aspect = uTimeRes.y / max(uTimeRes.z, 1.0);
    float neb = 0.5 + 0.5 * sin(uv.x * 2.1 + uv.y * 1.3 + t * 0.05);
    col = float3(0.012, 0.013, 0.016) + tint * 0.045 * neb;
    float3 starCol = lerp(float3(0.95, 0.96, 1.0), tint, 0.25);
    [unroll]
    for (int l = 0; l < 2; ++l) {
      float S = (l == 0) ? 90.0 : 160.0;
      float2 suv = float2((uv.x + t * 0.002 * (float)(l + 1)) * S * aspect, uv.y * S);
      float2 cell = floor(suv);
      float2 fuv = frac(suv);
      float rnd = bgHash(cell + float2((float)l * 31.7, 0.0));
      float rx = bgHash(cell + float2(71.3, 19.7 + (float)l * 11.0));
      float ry = bgHash(cell + float2(13.1, 47.3 + (float)l * 19.0));
      float2 center = float2(0.2 + 0.6 * rx, 0.2 + 0.6 * ry);
      float d = distance(fuv, center);
      float star = (1.0 - smoothstep(0.0, 0.11, d)) * step(0.92, rnd);
      float twinkle = 0.6 + 0.4 * sin(t * (1.0 + rnd * 3.0) + rnd * 40.0);
      float layerScale = (l == 0) ? 0.65 : 0.40;
      col += starCol * star * twinkle * layerScale;
    }
  } else if (uTheme.w < 5.5) {
    // Style 5: Particles — sparse rising bokeh dust, 2 layers
    float3 tint = uTheme.rgb;
    float aspect = uTimeRes.y / max(uTimeRes.z, 1.0);
    col = float3(0.013, 0.014, 0.017) + tint * 0.014;
    [unroll]
    for (int p = 0; p < 2; ++p) {
      float S = (p == 0) ? 7.0 : 11.0;
      float2 suv = float2(uv.x * S * aspect, uv.y * S);
      float2 cell = floor(suv);
      float2 fuv = frac(suv);
      float rnd = bgHash(cell + float2((float)p * 41.3, 17.9));
      if (rnd > 0.60) {
        float r2 = bgHash(cell + float2(73.1, 29.7 + (float)p * 13.0));
        float r3 = bgHash(cell + float2(19.7, 83.3 + (float)p * 23.0));
        float px = 0.28 + 0.44 * r2;
        float py = frac(r3 - t * 0.015 * (0.5 + rnd));
        float rad = 0.10 + 0.16 * bgHash(cell + float2(91.1, 37.3));
        float d = distance(fuv, float2(px, py));
        float disc = 1.0 - smoothstep(rad * 0.2, rad, d);
        float life = smoothstep(0.0, 0.25, py) * (1.0 - smoothstep(0.75, 1.0, py));
        float3 pCol = (rnd > 0.90) ? lerp(tint, float3(1.0, 0.96, 0.90), 0.55) : tint;
        float alpha = (rnd > 0.90) ? 0.13 : 0.09;
        col += pCol * disc * life * alpha;
      }
    }
  } else if (uTheme.w < 6.5) {
    // Style 6: Plasma — classic multi-sine plasma, kept very dim
    float3 tint = uTheme.rgb;
    float3 base = float3(0.012, 0.013, 0.016);
    float v = sin(uv.x * 6.0 + t * 0.7)
            + sin(uv.y * 4.0 - t * 0.55)
            + sin((uv.x + uv.y) * 5.0 + t * 0.45)
            + sin(length(uv - 0.5) * 9.0 - t * 0.8);
    float c = 0.5 + 0.5 * sin(v * 1.4);
    col = base + tint * c * 0.10 + tint.gbr * (1.0 - c) * 0.04;
  } else {
    // Style 7: Neon Grid — dark synthwave horizon
    float3 tint = uTheme.rgb;
    float horizon = 0.44;
    float dy = uv.y - horizon;
    col = float3(0.011, 0.012, 0.016);
    float skyGlow = exp(-abs(dy) * (dy < 0.0 ? 7.0 : 12.0));
    col += tint * skyGlow * 0.09;
    if (dy > 0.001) {
      float2 p = float2(uv.x - 0.5, dy);
      float z = 0.10 / max(p.y, 0.001);
      float gx = abs(frac(p.x * z * 3.0) - 0.5);
      float gz = abs(frac(z * 1.2 - t * 0.7) - 0.5);
      float lineMask = smoothstep(0.465, 0.495, max(gx, gz));
      float fade = smoothstep(0.0, 0.045, p.y) * exp(-p.y * 3.0);
      col += tint * lineMask * fade * 0.38;
    }
    col += exp(-abs(dy) * 220.0) * tint * 0.55;
  }

  col *= uMisc.x;

  // Interleaved gradient noise dither (eliminates 8-bit dark-gradient banding)
  float2 px = uv * uTimeRes.yz;
  float ign = frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
  col += (ign - 0.5) / 255.0;

  return float4(saturate(col), 1.0);
})";

int TRT_GUEST_ABI host_d3d12_create_device(void* adapter, u32 min_fl,
                                           const void* riid, void** out_dev) {
  static const IID k_dev_iid = __uuidof(ID3D12Device);
  const HRESULT hr = ::D3D12CreateDevice(
      (IUnknown*)adapter, (D3D_FEATURE_LEVEL)min_fl,
      riid ? *(const IID*)riid : k_dev_iid, out_dev);
  if (SUCCEEDED(hr) && out_dev && *out_dev && !g_d3d12_device) {
    ((IUnknown*)(*out_dev))->QueryInterface(__uuidof(ID3D12Device),
                                            g_d3d12_device.put_void());
  }
  return (int)hr;
}

int TRT_GUEST_ABI host_d3d12_get_debug(const void* riid, void** out_dbg) {
  if (!riid) return (int)E_INVALIDARG;
  return (int)::D3D12GetDebugInterface(*(const IID*)riid, out_dbg);
}

int TRT_GUEST_ABI host_d3d12_ser_root(const void* desc, u32 ver,
                                      void** out_blob, void** out_err) {
  return (int)::D3D12SerializeRootSignature(
      (const D3D12_ROOT_SIGNATURE_DESC*)desc, (D3D_ROOT_SIGNATURE_VERSION)ver,
      (ID3DBlob**)out_blob, (ID3DBlob**)out_err);
}

int TRT_GUEST_ABI host_d3d12_ser_vroot(const void* desc, void** out_blob,
                                       void** out_err) {
  return (int)::D3D12SerializeVersionedRootSignature(
      (const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*)desc,
      (ID3DBlob**)out_blob, (ID3DBlob**)out_err);
}

int TRT_GUEST_ABI host_d3d12_deser_root(const void* src, u64 sz,
                                        const void* riid, void** out_des) {
  if (!riid) return (int)E_INVALIDARG;
  return (int)::D3D12CreateRootSignatureDeserializer(src, (SIZE_T)sz,
                                                   *(const IID*)riid, out_des);
}

int TRT_GUEST_ABI host_d3d12_deser_vroot(const void* src, u64 sz,
                                         const void* riid, void** out_des) {
  if (!riid) return (int)E_INVALIDARG;
  return (int)::D3D12CreateVersionedRootSignatureDeserializer(
      src, (SIZE_T)sz, *(const IID*)riid, out_des);
}

int TRT_GUEST_ABI host_d3d12_get_iface(const void* rclsid, const void* riid,
                                       void** out_iface) {
  if (!rclsid || !riid) return (int)E_INVALIDARG;
  return (int)::D3D12GetInterface(*(const IID*)rclsid, *(const IID*)riid,
                                  out_iface);
}

int TRT_GUEST_ABI host_d3d12_exp(u32 n, const void* iids, void* cfg,
                                 const u32* sizes) {
  return (int)::D3D12EnableExperimentalFeatures(
      n, (const IID*)iids, cfg, const_cast<UINT*>(sizes));
}

DXGI_FORMAT sanitize_flip_fmt(u32 fmt) {
  switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
      return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
      return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
  }
}

// Release the launcher's reference without touching guest shaders, resources,
// or render targets. An outstanding view owned by the guest is DXGI's error
// to report when ResizeBuffers runs.
void unbind_launcher_target() {
  if (!g_rtv) return;
  ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
  winrt::com_ptr<ID3D11DepthStencilView> depth;
  g_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, views, depth.put());
  UINT count = 0;
  bool changed = false;
  for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
    if (views[i] == g_rtv.get()) {
      views[i]->Release();
      views[i] = nullptr;
      changed = true;
    }
    if (views[i]) count = i + 1;
  }
  if (changed) {
    g_ctx->OMSetRenderTargetsAndUnorderedAccessViews(
        count, views, depth.get(), 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
  }
  for (auto* view : views)
    if (view) view->Release();
}

// A flip-model swapchain takes an UNORM format. D3D11 still permits an
// sRGB render-target view on that buffer when the guest requests sRGB.
HRESULT resize_d3d11_backbuffers(u32 width, u32 height, u32 format) {
  if (!g_swap || !g_ctx || !g_device) return E_FAIL;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  HRESULT hr = g_swap->GetDesc1(&desc);
  if (FAILED(hr)) return hr;
  const auto wanted = format == DXGI_FORMAT_UNKNOWN ? desc.Format : sanitize_flip_fmt(format);
  const bool reconfigure = desc.Format != wanted || desc.Width != width || desc.Height != height;
  if (!reconfigure && g_rtv) return S_OK;

  if (reconfigure) {
    unbind_launcher_target();
    g_rtv = nullptr;
    g_ctx->Flush();
    hr = g_swap->ResizeBuffers(0, width, height, wanted, desc.Flags);
  }
  if (SUCCEEDED(hr)) {
    g_backbuffer_width = width;
    g_backbuffer_height = height;
  }
  winrt::com_ptr<ID3D11Texture2D> back;
  const HRESULT buffer_hr = g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.put_void());
  const HRESULT view_hr = FAILED(buffer_hr) ? buffer_hr :
      g_device->CreateRenderTargetView(back.get(), nullptr, g_rtv.put());
  d3d9_rt::g_rt.rtv = g_rtv.get();
  gl_rt::g_glrt.main_rtv = g_rtv.get();
  vk_rt::g_vkrt.main_rtv = g_rtv.get();
  if (SUCCEEDED(hr) && FAILED(view_hr)) hr = view_hr;
  char message[120];
  snprintf(message, sizeof(message), "d3d: CoreWindow buffers %ux%u format %u, hr=0x%08lx",
           width, height, static_cast<unsigned>(wanted),
           static_cast<unsigned long>(hr));
  log_line(message);
  return hr;
}

void release_guest_backbuffer() {
  g_active_buffer_serial = 0;
  if (g_guest_backbuffer && trt_esram_is_active()) {
    D3D11_TEXTURE2D_DESC desc{};
    g_guest_backbuffer->GetDesc(&desc);
    trt_esram_release_surface(desc.Width, desc.Height, desc.Format);
  }
  g_guest_backbuffer = nullptr;
  g_guest_resolved = nullptr;
  g_guest_resolve_format = DXGI_FORMAT_UNKNOWN;
}

int TRT_GUEST_ABI configure_d3d11_swapchain(u32 width, u32 height, u32 format,
                                          u32 buffer_count, u32 swap_effect,
                                          u32 sample_count, u32 sample_quality) {
  if (!g_swap || !g_device || !width || !height) return E_INVALIDARG;
  if (!trt_gpu_d3d11_uses_stable_backbuffer(buffer_count, swap_effect)) {
    const HRESULT hr = resize_d3d11_backbuffers(width, height, format);
    if (SUCCEEDED(hr)) release_guest_backbuffer();
    return hr;
  }

  // A desktop DISCARD chain exposes only buffer zero as an accessible
  // render target, even when BufferCount is two. Keep that texture bound
  // across presents and copy it into the rotating CoreWindow buffers.
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (FAILED(g_swap->GetDesc1(&desc))) return E_FAIL;
  const bool srgb = format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                    format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  const auto native_format = format == DXGI_FORMAT_UNKNOWN ? desc.Format : sanitize_flip_fmt(format);
  DXGI_FORMAT guest_format = srgb ? static_cast<DXGI_FORMAT>(format) : native_format;
  if (sample_count > 1 && format && !srgb && native_format != format)
    return DXGI_ERROR_UNSUPPORTED;
  if (g_guest_backbuffer) {
    D3D11_TEXTURE2D_DESC current{};
    g_guest_backbuffer->GetDesc(&current);
    if (format == DXGI_FORMAT_UNKNOWN) guest_format = current.Format;
    if (current.Width == width && current.Height == height && current.Format == guest_format &&
        current.SampleDesc.Count == sample_count && current.SampleDesc.Quality == sample_quality)
      return resize_d3d11_backbuffers(width, height, format);
  }
  D3D11_TEXTURE2D_DESC texture{};
  texture.Width = width;
  texture.Height = height;
  texture.MipLevels = 1;
  texture.ArraySize = 1;
  texture.Format = guest_format;
  texture.SampleDesc = {sample_count, sample_quality};
  texture.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  winrt::com_ptr<ID3D11Texture2D> target;
  const HRESULT created = g_device->CreateTexture2D(&texture, nullptr, target.put());
  if (FAILED(created)) return created;
  winrt::com_ptr<ID3D11Texture2D> resolved;
  if (sample_count > 1) {
    UINT support = 0;
    const HRESULT queried = g_device->CheckFormatSupport(guest_format, &support);
    if (FAILED(queried)) return queried;
    if (!(support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE))
      return DXGI_ERROR_UNSUPPORTED;
    // Resolve into the typed guest format first. For sRGB, CopyResource can
    // then transfer the bits to the corresponding UNORM CoreWindow texture.
    auto resolve_desc = texture;
    resolve_desc.SampleDesc = {1, 0};
    resolve_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const HRESULT resolve_created =
        g_device->CreateTexture2D(&resolve_desc, nullptr, resolved.put());
    if (FAILED(resolve_created)) return resolve_created;
  }
  const HRESULT resized = resize_d3d11_backbuffers(width, height, format);
  if (FAILED(resized)) return resized;
  release_guest_backbuffer();
  if (trt_esram_is_active()) {
    trt_esram_qualify_and_alloc(texture.Width, texture.Height, texture.Format, texture.BindFlags, "CoreWindow_backbuffer");
  }
  const uint64_t serial = ++g_next_buffer_serial;
  if (SUCCEEDED(target->SetPrivateData(kGuestBufferSerial, sizeof(serial), &serial))) {
    g_active_buffer_serial = serial;
    g_tagged_buffers.fetch_add(1);
  } else {
    g_buffer_tag_failures.fetch_add(1);
  }
  g_guest_backbuffer = std::move(target);
  g_guest_resolved = std::move(resolved);
  if (g_guest_resolved) g_guest_resolve_format = guest_format;
  log_line(g_guest_resolved ? "d3d: resolving a multisampled guest backbuffer at Present"
                           : "d3d: using a stable guest backbuffer over the CoreWindow flip chain");
  return S_OK;
}

int TRT_GUEST_ABI get_d3d11_backbuffer(u32 index, const void* iid, void** out) {
  if (!g_guest_backbuffer) return E_NOTIMPL;
  if (out) *out = nullptr;
  if (index != 0 || !out || !iid) return DXGI_ERROR_INVALID_CALL;
  return g_guest_backbuffer->QueryInterface(*static_cast<const IID*>(iid), out);
}

// Paint a small arrow on the presentation surface. ClearView writes just
// these rectangles and leaves the guest's shaders and bindings intact.
void draw_guest_cursor() {
  if (!g_ctx || !g_rtv || !g_w || !g_h) return;
  if (!g_guest_cursor_visible.load()) return;
  int x, y;
  if (!trt_cursor_snapshot(&x, &y)) return;
  x = static_cast<int>(static_cast<i64>(x) * g_backbuffer_width / g_w);
  y = static_cast<int>(static_cast<i64>(y) * g_backbuffer_height / g_h);
  const int target_width = static_cast<int>(g_backbuffer_width);
  const int target_height = static_cast<int>(g_backbuffer_height);
  constexpr const char* rows[] = {
      "#", "##", "#o#", "#oo#", "#ooo#", "#oooo#", "#ooooo#", "#oooooo#",
      "#ooooooo#", "#oooooooo#", "#ooooooooo#", "#ooooo#####",
      "#oo#oo#", "#o##oo#", "##..#oo#", "#...#oo#", ".....###", ".....##",
  };
  constexpr int height = static_cast<int>(std::size(rows));
  constexpr int width = 11;
  const int pixels_high = cursor_height(target_height);
  const int pixels_wide = (width * pixels_high + height - 1) / height;
  D3D11_RECT dark[cursor_height(2160) * width], light[cursor_height(2160) * width];
  unsigned n_dark = 0, n_light = 0;
  for (int dy = 0; dy < pixels_high && y + dy < target_height; ++dy) {
    if (y + dy < 0) continue;
    const char* row = rows[dy * height / pixels_high];
    const int len = static_cast<int>(strlen(row));
    for (int dx = 0; dx < pixels_wide && x + dx < target_width;) {
      const int first = dx;
      const auto get = [&](int col) {
        const int src = col * width / pixels_wide;
        return src < len ? row[src] : '.';
      };
      const char color = get(dx++);
      while (dx < pixels_wide && x + dx < target_width && get(dx) == color) ++dx;
      if (color == '.' || x + dx <= 0) continue;
      const D3D11_RECT rect{std::max(0, x + first), y + dy, x + dx, y + dy + 1};
      if (color == '#') dark[n_dark++] = rect;
      else light[n_light++] = rect;
    }
  }
  const float black[4] = {0.015f, 0.015f, 0.015f, 1.f};
  const float fill[4] = {0.98f, 0.98f, 0.98f, 1.f};
  if (n_dark) g_ctx->ClearView(g_rtv.get(), black, dark, n_dark);
  if (n_light) g_ctx->ClearView(g_rtv.get(), fill, light, n_light);
}

void end_guest_draw_sample() {
  if (g_guest_draw_query_active) {
    if (g_coverage_query) {
      g_ctx->End(g_coverage_query.get());
      g_coverage_pending = true;
    }
    g_ctx->End(g_guest_draw_query.get());
    g_guest_draw_query_active = false;
    g_guest_draw_query_pending = true;
  }
  if (g_coverage_pending) {
    UINT64 passing = 0;
    const HRESULT hr = g_ctx->GetData(g_coverage_query.get(), &passing, sizeof(passing),
                                      D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr != S_FALSE) {
      g_coverage_pending = false;
      g_coverage_result.store(hr);
      if (SUCCEEDED(hr)) {
        g_max_passing_samples.store(std::max(g_max_passing_samples.load(), passing));
        g_coverage_samples.fetch_add(1);
      } else {
        g_coverage_query = nullptr;
      }
    }
  }
  if (!g_guest_draw_query_pending) return;

  D3D11_QUERY_DATA_PIPELINE_STATISTICS stats{};
  const HRESULT hr = g_ctx->GetData(g_guest_draw_query.get(), &stats, sizeof(stats),
                                   D3D11_ASYNC_GETDATA_DONOTFLUSH);
  if (hr == S_FALSE) return;
  g_guest_draw_query_pending = false;
  if (FAILED(hr)) {
    g_guest_draw_result.store(hr);
    g_guest_draw_state.store(3);
    return;
  }
  g_guest_draw_samples.fetch_add(1);
  --g_guest_draw_samples_remaining;
  if (stats.IAVertices || stats.PSInvocations) {
    if (g_guest_nonempty_draw_samples.fetch_add(1) == 0) {
      g_guest_draw_vertices.store(stats.IAVertices);
      g_guest_draw_pixels.store(stats.PSInvocations);
      g_guest_draw_samples_remaining = 31;
    }
    g_guest_draw_state.store(2);
  }
  if (g_guest_draw_state.load() == 2) g_guest_draw_pause = 120;
  else if (!g_guest_draw_samples_remaining) g_guest_draw_state.store(4);
}

void begin_guest_draw_sample() {
  if (!g_guest_draw_samples_remaining || g_guest_draw_state.load() >= 3 ||
      g_guest_draw_query_pending || g_coverage_pending) return;
  if (g_guest_draw_pause) {
    --g_guest_draw_pause;
    return;
  }
  if (!g_guest_draw_query) {
    const D3D11_QUERY_DESC desc{D3D11_QUERY_PIPELINE_STATISTICS, 0};
    const HRESULT hr = g_device->CreateQuery(&desc, g_guest_draw_query.put());
    if (FAILED(hr)) {
      g_guest_draw_result.store(hr);
      g_guest_draw_state.store(3);
      return;
    }
  }
  // Start after drawing the host cursor. Only guest work between presents
  // contributes to the next result. Query polling never flushes or waits.
  if (!g_coverage_query && SUCCEEDED(g_coverage_result.load())) {
    const D3D11_QUERY_DESC desc{D3D11_QUERY_OCCLUSION, 0};
    g_coverage_result.store(g_device->CreateQuery(&desc, g_coverage_query.put()));
  }
  if (g_coverage_query) g_ctx->Begin(g_coverage_query.get());
  g_ctx->Begin(g_guest_draw_query.get());
  g_guest_draw_query_active = true;
  if (g_guest_draw_state.load() == 0) g_guest_draw_state.store(1);
}

HRESULT enqueue_surface_sample(surface_sample& sample, ID3D11Texture2D* source,
                               DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN,
                               unsigned mip = 0, unsigned slice = 0) {
  D3D11_TEXTURE2D_DESC desc{};
  source->GetDesc(&desc);
  const bool typeless = desc.Format == DXGI_FORMAT_BC3_TYPELESS ||
                        desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                        desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
  const DXGI_FORMAT format = typeless ? view_format : desc.Format;
  const bool bc3 = format == DXGI_FORMAT_BC3_UNORM || format == DXGI_FORMAT_BC3_UNORM_SRGB;
  const unsigned unit = bc3 ? 4 : 1;
  switch (format) {
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      break;
    default: return E_NOTIMPL;
  }
  if (desc.SampleDesc.Count != 1 || !desc.Width || !desc.Height) return E_NOTIMPL;
  if (mip >= desc.MipLevels || mip >= 32 || slice >= desc.ArraySize) return E_INVALIDARG;
  const unsigned width = std::max(1u, desc.Width >> mip);
  const unsigned height = std::max(1u, desc.Height >> mip);
  if (width % unit || height % unit) return E_NOTIMPL;
  const unsigned subresource = D3D11CalcSubresource(mip, slice, desc.MipLevels);
  if (!sample.texture || sample.format != format) {
    D3D11_TEXTURE2D_DESC staging{};
    staging.Width = staging.Height = kGuestProbeGrid * unit;
    staging.MipLevels = staging.ArraySize = 1;
    staging.Format = format;
    staging.SampleDesc.Count = 1;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    winrt::com_ptr<ID3D11Texture2D> texture;
    const HRESULT hr = g_device->CreateTexture2D(&staging, nullptr, texture.put());
    if (FAILED(hr)) return hr;
    sample.texture = std::move(texture);
    sample.format = format;
  }

  // Each region holds one pixel or one native compressed block.
  for (unsigned y = 0; y < kGuestProbeGrid; ++y) {
    for (unsigned x = 0; x < kGuestProbeGrid; ++x) {
      const unsigned px = (2 * x + 1) * width / (2 * kGuestProbeGrid);
      const unsigned py = (2 * y + 1) * height / (2 * kGuestProbeGrid);
      const unsigned left = px / unit * unit, top = py / unit * unit;
      const D3D11_BOX region{left, top, 0, left + unit, top + unit, 1};
      g_ctx->CopySubresourceRegion(sample.texture.get(), 0, x * unit, y * unit, 0,
                                   source, subresource, &region);
    }
  }
  sample.pending = true;
  return S_OK;
}

HRESULT poll_surface_sample(surface_sample& sample) {
  if (!sample.pending) return S_OK;
  D3D11_MAPPED_SUBRESOURCE map{};
  const HRESULT hr = g_ctx->Map(sample.texture.get(), 0, D3D11_MAP_READ,
                                D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return S_FALSE;
  if (FAILED(hr)) return hr;
  if (sample.format == DXGI_FORMAT_BC3_UNORM || sample.format == DXGI_FORMAT_BC3_UNORM_SRGB) {
    sample.lit = sample.nontransparent_lit = 0;
    const auto* bytes = static_cast<const u8*>(map.pData);
    for (unsigned y = 0; y < kGuestProbeGrid; ++y) {
      for (unsigned x = 0; x < kGuestProbeGrid; ++x) {
        u8 rgba[64];
        trt_img_decode_bc3_block(bytes + y * map.RowPitch + x * 16, rgba);
        // One representative pixel per block preserves the 16-point RGB metric.
        sample.lit += trt_gpu_count_lit_rgb32(rgba + 40, 1, 1, 4);
        for (unsigned i = 0; i < 16; ++i) {
          const u8* pixel = rgba + i * 4;
          if (pixel[3]) sample.nontransparent_lit += trt_gpu_count_lit_rgb32(pixel, 1, 1, 4);
        }
      }
    }
  } else {
    sample.lit = trt_gpu_count_lit_rgb32(map.pData, kGuestProbeGrid,
                                        kGuestProbeGrid, map.RowPitch);
  }
  g_ctx->Unmap(sample.texture.get(), 0);
  sample.pending = false;
  return S_OK;
}

void sample_other_render_target(ID3D11RenderTargetView* view, ID3D11Resource* resource) {
  if (g_other_surface_probe.pending || !resource) return;
  winrt::com_ptr<ID3D11Texture2D> texture;
  HRESULT hr = resource->QueryInterface(__uuidof(ID3D11Texture2D), texture.put_void());
  if (FAILED(hr)) {
    g_other_surface_result.store(hr);
    return;
  }
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  g_other_width.store(desc.Width);
  g_other_height.store(desc.Height);
  g_other_format.store(desc.Format);
  D3D11_RENDER_TARGET_VIEW_DESC view_desc{};
  view->GetDesc(&view_desc);
  hr = E_NOTIMPL;
  switch (view_desc.ViewDimension) {
    case D3D11_RTV_DIMENSION_TEXTURE2D:
      hr = enqueue_surface_sample(g_other_surface_probe, texture.get(), view_desc.Format,
                                  view_desc.Texture2D.MipSlice);
      break;
    case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
      // The probe samples the first slice exposed by a layered view.
      hr = enqueue_surface_sample(g_other_surface_probe, texture.get(), view_desc.Format,
                                  view_desc.Texture2DArray.MipSlice,
                                  view_desc.Texture2DArray.FirstArraySlice);
      break;
    default:
      break;
  }
  g_other_surface_result.store(hr);
}

void sample_guest_shader_input() {
  if (g_shader_input_surface.pending) return;
  g_shader_input_snapshots.fetch_add(1);
  guest_shader_views views{};
  ID3D11ShaderResourceView* bound[std::tuple_size_v<guest_shader_views>]{};
  g_ctx->PSGetShaderResources(0, static_cast<UINT>(std::size(bound)), bound);
  bool chosen = false;
  for (unsigned slot = 0; slot < std::size(bound); ++slot) {
    winrt::com_ptr<ID3D11ShaderResourceView> view;
    view.attach(bound[slot]);  // PSGetShaderResources retained every bound view.
    if (!view) continue;
    g_shader_input_bound.fetch_add(1);
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    view->GetDesc(&srv);
    views[slot].dimension = srv.ViewDimension;
    views[slot].format = srv.Format;
    winrt::com_ptr<ID3D11Resource> resource;
    view->GetResource(resource.put());
    auto texture = resource.try_as<ID3D11Texture2D>();
    if (!texture) continue;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    views[slot].width = desc.Width;
    views[slot].height = desc.Height;
    if (chosen || srv.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) continue;
    g_shader_input_slot.store(slot);
    g_shader_input_width.store(desc.Width);
    g_shader_input_height.store(desc.Height);
    g_shader_input_format.store(srv.Format);
    const HRESULT hr = enqueue_surface_sample(g_shader_input_surface, texture.get(), srv.Format,
                                               srv.Texture2D.MostDetailedMip);
    g_shader_input_result.store(hr);
    chosen = SUCCEEDED(hr);
  }
  std::lock_guard<std::mutex> lock(g_shader_views_mutex);
  g_shader_views = views;
}

void sample_target_binding(ID3D11Resource* resource) {
  if (!resource) return;
  uint64_t serial = 0;
  UINT size = sizeof(serial);
  if (SUCCEEDED(resource->GetPrivateData(kGuestBufferSerial, &size, &serial)) &&
      size == sizeof(serial) && serial) {
    if (serial == g_active_buffer_serial) g_bound_active.fetch_add(1);
    else g_bound_retired.fetch_add(1);
  } else {
    g_bound_untagged.fetch_add(1);
  }

  winrt::com_ptr<ID3D11BlendState> blend;
  UINT mask = 0;
  g_ctx->OMGetBlendState(blend.put(), nullptr, &mask);
  if (!mask) g_sample_mask_zero.fetch_add(1);
  if (blend) {
    D3D11_BLEND_DESC desc{};
    blend->GetDesc(&desc);
    constexpr UINT rgb = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                         D3D11_COLOR_WRITE_ENABLE_BLUE;
    if (!(desc.RenderTarget[0].RenderTargetWriteMask & rgb)) g_rgb_writes_disabled.fetch_add(1);
  }
}

void measure_surface_pair(ID3D11Texture2D* guest, ID3D11Texture2D* host) {
  if (g_shader_input_surface.pending) {
    const HRESULT hr = poll_surface_sample(g_shader_input_surface);
    if (hr == S_OK) {
      g_shader_input_lit.store(std::max(g_shader_input_lit.load(), g_shader_input_surface.lit));
      g_shader_input_samples.fetch_add(1);
      if (g_shader_input_surface.format == DXGI_FORMAT_BC3_UNORM ||
          g_shader_input_surface.format == DXGI_FORMAT_BC3_UNORM_SRGB) {
        g_bc3_samples.fetch_add(1);
        g_bc3_nontransparent_lit_peak.store(std::max(g_bc3_nontransparent_lit_peak.load(),
                                                    g_shader_input_surface.nontransparent_lit));
      }
    } else if (FAILED(hr)) {
      g_shader_input_surface.pending = false;
      g_shader_input_result.store(hr);
    }
  }
  if (g_other_surface_probe.pending) {
    const HRESULT hr = poll_surface_sample(g_other_surface_probe);
    if (hr == S_OK) {
      g_other_lit_pixels.store(std::max(g_other_lit_pixels.load(), g_other_surface_probe.lit));
      g_other_surface_samples.fetch_add(1);
    } else if (FAILED(hr)) {
      g_other_surface_probe.pending = false;
      g_other_surface_result.store(hr);
    }
  }
  if (g_surface_probe_result.load() < 0 || g_surface_samples.load() >= 32) return;
  if (g_guest_surface_probe.pending || g_host_surface_probe.pending) {
    const HRESULT guest_hr = poll_surface_sample(g_guest_surface_probe);
    const HRESULT host_hr = poll_surface_sample(g_host_surface_probe);
    if (FAILED(guest_hr) || FAILED(host_hr)) {
      g_surface_probe_result.store(FAILED(guest_hr) ? guest_hr : host_hr);
      return;
    }
    if (guest_hr == S_FALSE || host_hr == S_FALSE) return;
    g_guest_lit_pixels.store(std::max(g_guest_lit_pixels.load(), g_guest_surface_probe.lit));
    g_host_lit_pixels.store(std::max(g_host_lit_pixels.load(), g_host_surface_probe.lit));
    g_surface_samples.fetch_add(1);
    g_surface_probe_interval = 120;
    return;
  }

  // Sample about once every two seconds at 60 Hz. The copy is observed before
  // the cursor overlay, so a lit cursor cannot be mistaken for game pixels.
  if (g_surface_probe_interval) {
    --g_surface_probe_interval;
    return;
  }
  const HRESULT guest_hr = enqueue_surface_sample(g_guest_surface_probe, guest);
  const HRESULT host_hr = SUCCEEDED(guest_hr)
      ? enqueue_surface_sample(g_host_surface_probe, host) : guest_hr;
  if (FAILED(host_hr)) {
    g_surface_probe_result.store(host_hr);
    return;
  }
  sample_guest_shader_input();
  // Snapshot slot zero at Present without disturbing the guest context. A
  // completed rendering pass may already have unbound its render target.
  winrt::com_ptr<ID3D11RenderTargetView> view;
  g_ctx->OMGetRenderTargets(1, view.put(), nullptr);
  if (view) {
    winrt::com_ptr<ID3D11Resource> resource;
    view->GetResource(resource.put());
    sample_target_binding(resource.get());
    auto* target = g_guest_backbuffer ? g_guest_backbuffer.get() : guest;
    if (resource.get() == static_cast<ID3D11Resource*>(target)) {
      g_surface_guest_rtv.fetch_add(1);
    } else {
      g_surface_other_rtv.fetch_add(1);
      sample_other_render_target(view.get(), resource.get());
    }
  }
}

namespace {
bool formats_copy_compatible(DXGI_FORMAT a, DXGI_FORMAT b) {
  if (a == b) return true;
  auto fam = [](DXGI_FORMAT f) -> int {
    switch (f) {
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return 1;
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return 2;
      default:
        return 0;
    }
  };
  const int fa = fam(a), fb = fam(b);
  return fa != 0 && fa == fb;
}

DXGI_FORMAT srv_format_for(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return f;
  }
}

struct d3d11_blit_pipe {
  winrt::com_ptr<ID3DDeviceContextState> state;
  winrt::com_ptr<ID3D11VertexShader> vs;
  winrt::com_ptr<ID3D11PixelShader> ps;
  winrt::com_ptr<ID3D11SamplerState> samp;
  winrt::com_ptr<ID3D11RasterizerState> rs;
  winrt::com_ptr<ID3D11BlendState> blend;
  winrt::com_ptr<ID3D11DepthStencilState> dss;
  winrt::com_ptr<ID3D11Texture2D> srv_copy;
  unsigned srv_copy_w = 0, srv_copy_h = 0;
  DXGI_FORMAT srv_copy_fmt = DXGI_FORMAT_UNKNOWN;
  bool init_attempted = false;
  bool ready = false;
  bool logged = false;
} g_blit_pipe;
bool g_blit_failed_logged = false;

bool ensure_d3d11_blit_pipe() {
  if (g_blit_pipe.ready) return true;
  if (g_blit_pipe.init_attempted || !g_device) return false;
  g_blit_pipe.init_attempted = true;

  const auto level = g_device->GetFeatureLevel();
  const HRESULT state_hr = g_device->CreateDeviceContextState(
      0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
      nullptr, g_blit_pipe.state.put());
  if (FAILED(state_hr)) {
    char line[128];
    snprintf(line, sizeof(line), "swapchain: blit context creation failed (0x%08lx)",
             static_cast<unsigned long>(state_hr));
    longan::log_line(line);
    return false;
  }

  static const char* k_blit_ps =
      "Texture2D srcTex : register(t0);\n"
      "SamplerState srcSamp : register(s0);\n"
      "struct VSOut { float4 p : SV_POSITION; float2 uv : UV; };\n"
      "float4 main(VSOut i) : SV_TARGET { return float4(srcTex.Sample(srcSamp, i.uv).rgb, 1.0); }\n";

  winrt::com_ptr<ID3DBlob> vsb, psb, err;
  if (FAILED(D3DCompile(k_vs, strlen(k_vs), nullptr, nullptr, nullptr, "main",
                        "vs_4_0", 0, 0, vsb.put(), err.put()))) return false;
  if (FAILED(D3DCompile(k_blit_ps, strlen(k_blit_ps), nullptr, nullptr, nullptr, "main",
                        "ps_4_0", 0, 0, psb.put(), err.put()))) return false;
  if (FAILED(g_device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(),
                                          nullptr, g_blit_pipe.vs.put()))) return false;
  if (FAILED(g_device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(),
                                         nullptr, g_blit_pipe.ps.put()))) return false;

  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(g_device->CreateSamplerState(&sd, g_blit_pipe.samp.put()))) return false;

  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  rd.DepthClipEnable = FALSE;
  if (FAILED(g_device->CreateRasterizerState(&rd, g_blit_pipe.rs.put()))) return false;

  D3D11_BLEND_DESC bd{};
  bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  if (FAILED(g_device->CreateBlendState(&bd, g_blit_pipe.blend.put()))) return false;

  D3D11_DEPTH_STENCIL_DESC dsd{};
  dsd.DepthEnable = FALSE;
  dsd.StencilEnable = FALSE;
  if (FAILED(g_device->CreateDepthStencilState(&dsd, g_blit_pipe.dss.put()))) return false;

  g_blit_pipe.ready = true;
  return true;
}

bool blit_texture_to_backbuffer(ID3D11Texture2D* src, ID3D11Texture2D* dst) {
  if (!src || !dst || !g_device || !g_ctx || !ensure_d3d11_blit_pipe()) return false;
  D3D11_TEXTURE2D_DESC sd{}, dd{};
  src->GetDesc(&sd);
  dst->GetDesc(&dd);

  ID3D11Texture2D* sample_tex = src;
  if (!(sd.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
    if (!g_blit_pipe.srv_copy || g_blit_pipe.srv_copy_w != sd.Width ||
        g_blit_pipe.srv_copy_h != sd.Height || g_blit_pipe.srv_copy_fmt != sd.Format) {
      g_blit_pipe.srv_copy = nullptr;
      D3D11_TEXTURE2D_DESC cd = sd;
      cd.MipLevels = 1;
      cd.ArraySize = 1;
      cd.Usage = D3D11_USAGE_DEFAULT;
      cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      cd.CPUAccessFlags = 0;
      cd.MiscFlags = 0;
      if (FAILED(g_device->CreateTexture2D(&cd, nullptr, g_blit_pipe.srv_copy.put())))
        return false;
      g_blit_pipe.srv_copy_w = sd.Width;
      g_blit_pipe.srv_copy_h = sd.Height;
      g_blit_pipe.srv_copy_fmt = sd.Format;
    }
    sample_tex = g_blit_pipe.srv_copy.get();
  }

  D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
  srvd.Format = srv_format_for(sd.Format);
  srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srvd.Texture2D.MipLevels = 1;
  winrt::com_ptr<ID3D11ShaderResourceView> srv;
  if (FAILED(g_device->CreateShaderResourceView(sample_tex, &srvd, srv.put())))
    return false;

  winrt::com_ptr<ID3D11RenderTargetView> rtv;
  const bool src_is_srgb = (sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                            sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
  if (src_is_srgb && (dd.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                      dd.Format == DXGI_FORMAT_R8G8B8A8_UNORM)) {
    D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = (dd.Format == DXGI_FORMAT_B8G8R8A8_UNORM)
                      ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                      : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    g_device->CreateRenderTargetView(dst, &rtvd, rtv.put());
  }
  if (!rtv && FAILED(g_device->CreateRenderTargetView(dst, nullptr, rtv.put())))
    return false;

  // The immediate context also holds guest UAVs, predicates and shader class
  // instances. Run the host draw with isolated state so those survive Present.
  winrt::com_ptr<ID3DDeviceContextState> guest_state;
  g_ctx->SwapDeviceContextState(g_blit_pipe.state.get(), guest_state.put());
  if (sample_tex != src) g_ctx->CopyResource(sample_tex, src);

  // Execute fullscreen scaled / format-converting blit.
  ID3D11RenderTargetView* new_rtv = rtv.get();
  g_ctx->OMSetRenderTargets(1, &new_rtv, nullptr);
  const float zero_bf[4] = {0, 0, 0, 0};
  g_ctx->OMSetBlendState(g_blit_pipe.blend.get(), zero_bf, 0xFFFFFFFFu);
  g_ctx->OMSetDepthStencilState(g_blit_pipe.dss.get(), 0);
  g_ctx->RSSetState(g_blit_pipe.rs.get());
  D3D11_VIEWPORT vp{0.0f, 0.0f, (float)dd.Width, (float)dd.Height, 0.0f, 1.0f};
  g_ctx->RSSetViewports(1, &vp);
  g_ctx->IASetInputLayout(nullptr);
  g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g_ctx->VSSetShader(g_blit_pipe.vs.get(), nullptr, 0);
  g_ctx->PSSetShader(g_blit_pipe.ps.get(), nullptr, 0);
  ID3D11ShaderResourceView* new_srv = srv.get();
  ID3D11SamplerState* new_samp = g_blit_pipe.samp.get();
  g_ctx->PSSetShaderResources(0, 1, &new_srv);
  g_ctx->PSSetSamplers(0, 1, &new_samp);
  g_ctx->Draw(3, 0);

  // Drop references to the swapchain buffer before preserving the blit state.
  g_ctx->ClearState();
  g_ctx->SwapDeviceContextState(guest_state.get(), nullptr);

  if (!g_blit_pipe.logged) {
    g_blit_pipe.logged = true;
    char line[192];
    snprintf(line, sizeof(line),
             "swapchain: D3D11 present blit fallback active (src %ux%u fmt=%u -> dst %ux%u fmt=%u)",
             sd.Width, sd.Height, (unsigned)sd.Format, dd.Width, dd.Height, (unsigned)dd.Format);
    longan::log_line(line);
  }
  return true;
}
}  // namespace

// In-game overlay composite: ui.cpp draws the menu into the backbuffer the
// prepare hook just filled. ui_overlay_composite() no-ops unless the menu
// is open, so a closed overlay costs the guest one indirect call per frame.
void TRT_GUEST_ABI composite_overlay() {
  // The D2D overlay draw runs over the guest's D3D11 immediate context
  // (the D2D device wraps it). Isolate the pipeline state the same way
  // the present blit does: swap in the host's clean context state for
  // the draw, then restore the guest's state untouched. Without this a
  // guest that caches its context state across frames (FNA/Mono) faults
  // immediately after the composite.
  // The composite runs unwrapped on the presenting thread. Two
  // earlier hardening attempts were bisected out on 2026-12-04 after
  // the menu stopped appearing over guests: a SwapDeviceContextState
  // isolation swap around this call, and a Present vtable detour on
  // the host swapchain (which also hijacked the bridge path's real
  // Present slot). What ships: the plain composite, serialized by
  // g_overlay_draw_mu, on the guest's own Present call.
  longan::ui_overlay_composite();
}

void TRT_GUEST_ABI prepare_d3d11_present() {
  if (!g_swap || !g_ctx || !g_device) return;
  end_guest_draw_sample();
  winrt::com_ptr<ID3D11Texture2D> back;
  if (SUCCEEDED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.put_void()))) {
    auto* present_source = back.get();
    if (g_guest_backbuffer) {
      present_source = g_guest_backbuffer.get();
      if (g_guest_resolved) {
        g_ctx->ResolveSubresource(g_guest_resolved.get(), 0, present_source, 0,
                                  g_guest_resolve_format);
        present_source = g_guest_resolved.get();
      }
      D3D11_TEXTURE2D_DESC sd{}, dd{};
      present_source->GetDesc(&sd);
      back->GetDesc(&dd);
      if (sd.Width == dd.Width && sd.Height == dd.Height &&
          sd.SampleDesc.Count == dd.SampleDesc.Count &&
          formats_copy_compatible(sd.Format, dd.Format)) {
        g_ctx->CopyResource(back.get(), present_source);
      } else if (!blit_texture_to_backbuffer(present_source, back.get()) &&
                 !g_blit_failed_logged) {
        g_blit_failed_logged = true;
        char line[192];
        snprintf(line, sizeof(line),
                 "swapchain: could not convert guest target %ux%u fmt=%u to %ux%u fmt=%u",
                 sd.Width, sd.Height, static_cast<unsigned>(sd.Format),
                 dd.Width, dd.Height, static_cast<unsigned>(dd.Format));
        longan::log_line(line);
      }
    }
    measure_surface_pair(present_source, back.get());
  }
  draw_guest_pointer();
  begin_guest_draw_sample();
}

// Host GPU submission for replayed D3D12 command lists. This issues real
// D3D11 DrawInstanced calls on the host context (the device that owns the
// CoreWindow swapchain, possibly D3D11on12). It is a genuine host draw
// submission; guest PSO/root-signature translation remains a separate step.
static int TRT_GUEST_ABI host_d3d12_submit(const trt_d3d12_submit_desc* sd) {
  if (!sd) return (int)E_INVALIDARG;
  if (!g_ctx || g_in_d3d12) return (int)E_FAIL;  // no D3D11 path while D3D12 swap is active
  for (u32 i = 0; i < sd->count && sd->draws; ++i) {
    const auto& d = sd->draws[i];
    if (d.is_indexed) {
      g_ctx->DrawIndexedInstanced(d.vertices, d.instances,
                                  d.start_vertex, d.base_vertex, d.start_instance);
    } else {
      g_ctx->DrawInstanced(d.vertices, d.instances,
                           d.start_vertex, d.start_instance);
    }
  }
  return (int)S_OK;
}

void publish_gpu_hooks() {
  trt_gpu_hooks hooks{};
  hooks.device = g_device.get();
  hooks.context = g_ctx.get();
  hooks.swapchain = g_swap.get();
  hooks.factory = g_factory.get();
  hooks.feature_level = g_fl;
  hooks.width = g_w;
  hooks.height = g_h;
  hooks.factory6 = g_factory6.get();
  hooks.swapchain3 = g_swap3.get();
  hooks.d3d12_device = g_d3d12_device.get();
  hooks.d3d12_swapchain = g_d3d12_swap.get();
  hooks.acquire_d3d12_swapchain = [](void* queue, u32 w, u32 h, u32 fmt,
                                     u32 count, void** out_sc) -> int TRT_GUEST_ABI {
    if (!queue || !g_window || !g_factory) return (int)E_INVALIDARG;
    g_rtv = nullptr;
    g_swap3 = nullptr;
    g_swap = nullptr;
    g_d3d12_swap = nullptr;
    if (g_ctx) g_ctx->Flush();

    DXGI_SWAP_CHAIN_DESC1 sc{};
    sc.Width = w ? w : g_w;
    sc.Height = h ? h : g_h;
    sc.Format = sanitize_flip_fmt(fmt);
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount = (count < 2) ? 2 : (count > 4 ? 4 : count);
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    winrt::com_ptr<IDXGISwapChain1> sc1;
    const HRESULT hr = g_factory->CreateSwapChainForCoreWindow(
        (IUnknown*)queue, g_window.get(), &sc, nullptr, sc1.put());
    if (FAILED(hr)) return (int)hr;
    g_d3d12_swap = sc1.try_as<IDXGISwapChain3>();
    g_in_d3d12 = true;
    if (out_sc) *out_sc = g_d3d12_swap ? (void*)g_d3d12_swap.get() : (void*)sc1.get();
    return S_OK;
  };
  hooks.restore_d3d11_swapchain = &swapchain_restore_d3d11;
  hooks.configure_d3d11_swapchain = &configure_d3d11_swapchain;
  hooks.get_d3d11_backbuffer = &get_d3d11_backbuffer;
  hooks.prepare_d3d11_present = &prepare_d3d11_present;
  hooks.composite_overlay = &composite_overlay;
  hooks.d3d11on12_create = [](void* dev, u32 flags, const void* levels,
                              u32 count, void* const* queues, u32 num_queues,
                              u32 node_mask, void** out_dev, void** out_ctx,
                              u32* out_level) -> int TRT_GUEST_ABI {
    return (int)::D3D11On12CreateDevice(
        (IUnknown*)dev, flags, (const D3D_FEATURE_LEVEL*)levels, count,
        (IUnknown* const*)queues, num_queues, node_mask,
        (ID3D11Device**)out_dev, (ID3D11DeviceContext**)out_ctx,
        (D3D_FEATURE_LEVEL*)out_level);
  };
  trt_gpu_set_hooks(&hooks);
}

// --- Overlay present detour for passthrough (FNA) guests ---------------
// FNA guests present the host swapchain directly from their own thread,
// bypassing the bridge Present hooks, so neither the hook composite nor
// the main-loop fallback can land the overlay menu on screen (the
// fallback's draw is overwritten by the guest's next frame before the
// flip). Clone this swapchain object's vtable, detour Present/Present1
// in the clone to run the overlay composite on the presenting thread
// just before the real Present, and point the object at the clone. Only
// this object is affected; the shared class vtable is never written.
using sc_present_fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using sc_present1_fn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
sc_present_fn g_sc_real_present = nullptr;
sc_present1_fn g_sc_real_present1 = nullptr;
void* g_sc_vtbl_clone[48] = {};

HRESULT STDMETHODCALLTYPE overlay_sc_present(IDXGISwapChain* self, UINT sync,
                                             UINT flags) {
  if (!(flags & DXGI_PRESENT_TEST) && longan::ui_overlay_is_open())
    composite_overlay();
  return g_sc_real_present(self, sync, flags);
}
HRESULT STDMETHODCALLTYPE overlay_sc_present1(
    IDXGISwapChain1* self, UINT sync, UINT flags,
    const DXGI_PRESENT_PARAMETERS* params) {
  if (!(flags & DXGI_PRESENT_TEST) && longan::ui_overlay_is_open())
    composite_overlay();
  return g_sc_real_present1(self, sync, flags, params);
}

// Staged for FNA passthrough guests but not yet wired to any swapchain
// creation path; [[maybe_unused]] keeps the staged code warning-free.
[[maybe_unused]] void install_overlay_present_detour(IDXGISwapChain* sc) {
  if (!sc) return;
  void** vtbl = *reinterpret_cast<void***>(sc);
  if (vtbl == g_sc_vtbl_clone) return;  // already detoured
  if (!g_sc_real_present) {
    for (int i = 0; i < 48; ++i) g_sc_vtbl_clone[i] = vtbl[i];
    g_sc_real_present = reinterpret_cast<sc_present_fn>(vtbl[8]);
    g_sc_real_present1 = reinterpret_cast<sc_present1_fn>(vtbl[22]);
    g_sc_vtbl_clone[8] = reinterpret_cast<void*>(&overlay_sc_present);
    g_sc_vtbl_clone[22] = reinterpret_cast<void*>(&overlay_sc_present1);
  }
  *reinterpret_cast<void***>(sc) = g_sc_vtbl_clone;
  longan::log_line("swapchain: overlay present detour installed");
}

HRESULT create_d3d11_corewindow_swapchain() {
  if (!g_device || !g_factory || !g_window) return E_FAIL;
  g_rtv = nullptr;
  g_swap3 = nullptr;
  g_swap = nullptr;
  DXGI_SWAP_CHAIN_DESC1 sc{};
  sc.Width = g_w;
  sc.Height = g_h;
  sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sc.SampleDesc.Count = 1;
  sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sc.BufferCount = 2;
  sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  sc.Flags = 0;
  const HRESULT hr = g_factory->CreateSwapChainForCoreWindow(
      g_device.get(), g_window.get(), &sc, nullptr, g_swap.put());
  if (FAILED(hr)) return hr;
  g_backbuffer_width = sc.Width;
  g_backbuffer_height = sc.Height;
  g_swap3 = g_swap.try_as<IDXGISwapChain3>();
  winrt::com_ptr<ID3D11Texture2D> back;
  HRESULT buffer_hr = g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.put_void());
  if (SUCCEEDED(buffer_hr))
    buffer_hr = g_device->CreateRenderTargetView(back.get(), nullptr, g_rtv.put());
  if (FAILED(buffer_hr)) {
    g_swap3 = nullptr;
    g_swap = nullptr;
  }
  // Present-vtable detour DISABLED: with it installed, the overlay
  // menu stopped appearing over bridge guests too (bisected
  // 0.2.19.0 good -> 0.2.25.0 bad; isolation and multithread toggles
  // exonerated). Kept inert until the interaction is understood.
  return buffer_hr;
}
} // namespace

void swapchain_reset_guest_draw_probe() {
  g_blit_failed_logged = false;
  g_guest_cursor_present_ms.store(0);
  g_guest_cursor_visible.store(false);
  if (g_guest_draw_query_active && g_ctx) g_ctx->End(g_guest_draw_query.get());
  if (g_guest_draw_query_active && g_ctx && g_coverage_query) g_ctx->End(g_coverage_query.get());
  g_coverage_query = nullptr;
  g_coverage_pending = false;
  g_coverage_samples.store(0);
  g_max_passing_samples.store(0);
  g_coverage_result.store(0);
  g_guest_draw_query = nullptr;
  g_guest_draw_query_active = false;
  g_guest_draw_query_pending = false;
  g_guest_draw_samples.store(0);
  g_guest_nonempty_draw_samples.store(0);
  g_guest_draw_samples_remaining = 120;
  g_guest_draw_pause = 0;
  g_guest_draw_vertices.store(0);
  g_guest_draw_pixels.store(0);
  g_guest_draw_result.store(0);
  g_guest_draw_state.store(0);
  g_guest_surface_probe = {};
  g_host_surface_probe = {};
  g_other_surface_probe = {};
  g_surface_samples.store(0);
  g_guest_lit_pixels.store(0);
  g_host_lit_pixels.store(0);
  g_surface_probe_result.store(0);
  g_surface_guest_rtv.store(0);
  g_surface_other_rtv.store(0);
  g_other_surface_samples.store(0);
  g_other_lit_pixels.store(0);
  g_tagged_buffers.store(0);
  g_buffer_tag_failures.store(0);
  g_bound_active.store(0);
  g_bound_retired.store(0);
  g_bound_untagged.store(0);
  g_rgb_writes_disabled.store(0);
  g_sample_mask_zero.store(0);
  g_other_width.store(0);
  g_other_height.store(0);
  g_other_format.store(0);
  g_other_surface_result.store(0);
  g_shader_input_surface = {};
  {
    std::lock_guard<std::mutex> lock(g_shader_views_mutex);
    g_shader_views = {};
  }
  g_shader_input_snapshots.store(0);
  g_shader_input_bound.store(0);
  g_shader_input_samples.store(0);
  g_bc3_samples.store(0);
  g_bc3_nontransparent_lit_peak.store(0);
  g_shader_input_lit.store(0);
  g_shader_input_slot.store(0);
  g_shader_input_width.store(0);
  g_shader_input_height.store(0);
  g_shader_input_format.store(0);
  g_shader_input_result.store(0);
  g_surface_probe_interval = 0;
}

guest_target_binding_stats swapchain_guest_target_bindings() {
  return {g_tagged_buffers.load(), g_buffer_tag_failures.load(), g_bound_active.load(),
          g_bound_retired.load(), g_bound_untagged.load(), g_rgb_writes_disabled.load(),
          g_sample_mask_zero.load()};
}

guest_shader_views swapchain_guest_shader_views() {
  std::lock_guard<std::mutex> lock(g_shader_views_mutex);
  return g_shader_views;
}

guest_shader_input_probe swapchain_guest_shader_input_probe() {
  return {g_shader_input_snapshots.load(), g_shader_input_bound.load(),
          g_shader_input_samples.load(), g_shader_input_lit.load(),
          g_shader_input_slot.load(), g_shader_input_width.load(),
          g_shader_input_height.load(), g_shader_input_format.load(),
          g_shader_input_result.load(), g_bc3_samples.load(), g_bc3_nontransparent_lit_peak.load()};
}

guest_draw_probe swapchain_guest_draw_probe() {
  return {g_guest_draw_state.load(), g_guest_draw_samples.load(),
          g_guest_draw_vertices.load(), g_guest_draw_pixels.load(),
          g_guest_draw_result.load(), g_surface_samples.load(),
          g_guest_lit_pixels.load(), g_host_lit_pixels.load(), g_surface_probe_result.load(),
          g_guest_nonempty_draw_samples.load(), g_surface_guest_rtv.load(),
          g_surface_other_rtv.load(), g_other_surface_samples.load(), g_other_lit_pixels.load(),
          g_other_width.load(), g_other_height.load(), g_other_format.load(),
          g_other_surface_result.load(), g_coverage_samples.load(),
          g_max_passing_samples.load(), g_coverage_result.load()};
}


void draw_guest_pointer() {
  g_guest_cursor_present_ms.store(g_rtv ? GetTickCount64() : 0);
  draw_guest_cursor();
}

bool guest_cursor_overlay_ready(uint64_t now) {
  return pointer_event_recent(now, g_guest_cursor_present_ms.load(), 2000);
}

void set_guest_cursor_visible(bool visible) { g_guest_cursor_visible.store(visible); }

swapchain_result swapchain_create(winrt::Windows::UI::Core::CoreWindow const& w) {
  swapchain_result r{E_FAIL, E_FAIL, 0, 0, 0};
  auto bounds = w.Bounds();
  // Settings knob: resolution_scale (%) renders below native size and lets
  // DXGI scale up — the main GPU headroom lever on Series S-class targets.
  const int scale = trt_settings_resolution_scale();
  g_w = (unsigned)bounds.Width;
  g_h = (unsigned)bounds.Height;
  if (scale > 0 && scale != 100) {
    g_w = (unsigned)((u64)g_w * (u64)scale / 100ull);
    g_h = (unsigned)((u64)g_h * (u64)scale / 100ull);
    if (g_w < 320) g_w = 320;
    if (g_h < 180) g_h = 180;
  }
  r.width = g_w;
  r.height = g_h;
  trt_input_display_size(static_cast<int>(g_w), static_cast<int>(g_h));
  winrt::copy_from_abi(g_window, winrt::get_abi(w));

  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  // Ask for what THIS console can actually give. The One family is GCN 1.1 and
  // caps at 11_0; requesting 11_1 there only obscures the level the device came
  // up at (the runtime would silently pick 11_0 while the log said 11_1 was
  // requested). console_feature_levels is offline-tested.
  const longan::console_hardware_info cons_info =
      longan::get_detected_console_info();
  unsigned level_values[6] = {};
  const int level_count =
      longan::console_feature_levels(cons_info.generation, level_values, 6);
  D3D_FEATURE_LEVEL levels[6] = {};
  for (int i = 0; i < level_count; ++i)
    levels[i] = static_cast<D3D_FEATURE_LEVEL>(level_values[i]);
  {
    char line[256];
    snprintf(line, sizeof(line),
             "[swapchain] console=%s (%s) last_gen=%d avx2=%d esram=%dMB "
             "budget=%dMB d3d11_levels=%d top=0x%x",
             cons_info.generation_name, cons_info.family_id,
             cons_info.is_last_gen ? 1 : 0, cons_info.has_avx2 ? 1 : 0,
             cons_info.esram_size_mb, cons_info.dev_mode_game_budget_mb,
             level_count, level_count ? level_values[0] : 0u);
    trt_core_log(line);
  }
  D3D_FEATURE_LEVEL achieved{};
  winrt::com_ptr<ID3D11Device> dev;
  winrt::com_ptr<ID3D11DeviceContext> ctx;
  const auto create_device = [&](const D3D_FEATURE_LEVEL* requested, UINT count) {
    dev = nullptr;
    ctx = nullptr;
    return D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                             flags, requested, count, D3D11_SDK_VERSION,
                             dev.put(), &achieved, ctx.put());
  };
  r.device_hr = create_device(levels, static_cast<UINT>(level_count));
  if (retry_d3d11_without_11_1(r.device_hr, level_values[0], level_count)) {
    log_line("graphics: retrying D3D11 with feature levels 11_0 and lower");
    r.device_hr = create_device(levels + 1, static_cast<UINT>(level_count - 1));
  }
  if (FAILED(r.device_hr)) {
    log_line("graphics: hardware D3D11CreateDevice failed; retrying WARP adapter");
    dev = nullptr;
    ctx = nullptr;
    r.device_hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                    flags, levels, static_cast<UINT>(level_count),
                                    D3D11_SDK_VERSION, dev.put(), &achieved,
                                    ctx.put());
  }
  if (FAILED(r.device_hr)) return r;
  g_fl = (unsigned)achieved;
  r.feature_level = g_fl;
  g_device = dev.try_as<ID3D11Device1>();
  g_ctx = ctx.try_as<ID3D11DeviceContext1>();
  if (!g_device || !g_ctx) {
    g_device = nullptr;
    g_ctx = nullptr;
    r.device_hr = E_NOINTERFACE;
    return r;
  }
  // The immediate context is shared across threads: the launcher UI,
  // guest threads (bridge guests call it inside their Present; FNA
  // guests present the host swapchain from their own thread), and the
  // overlay's main-loop fallback composite. D3D11 immediate contexts
  // are not thread-safe by default -- concurrent calls corrupt driver
  // state (the overlay-over-Celeste deaths). Multithread protection
  // serializes context calls at the driver level.
  if (auto mt = g_ctx.try_as<ID3D10Multithread>()) {
    mt->SetMultithreadProtected(FALSE); // explicitly off: left at the driver default
    log_line("graphics: D3D11 immediate context multithread-protected");
  }
  // Video-memory baseline at boot: is the 3.8GB video usage seen in
  // TEX-OOM-DIAG (ultrapool) a driver/system reservation, or game-
  // allocated? Logged once at device creation, before any game runs.
  // .199: uses trt_core_log (the .197/.198 log_line version never
  // logged) + a probe line + per-step failure logging.
  {
    trt_core_log("[swapchain] VIDEO-BASELINE probing...");
    IDXGIDevice* dxgi_dev0 = nullptr;
    HRESULT hr_qi = dev ? dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_dev0) : E_POINTER;
    if (SUCCEEDED(hr_qi) && dxgi_dev0) {
      IDXGIAdapter* adapter0 = nullptr;
      HRESULT hr_ad = dxgi_dev0->GetAdapter(&adapter0);
      if (SUCCEEDED(hr_ad) && adapter0) {
        IDXGIAdapter3* adapter30 = nullptr;
        HRESULT hr_a3 = adapter0->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&adapter30);
        if (SUCCEEDED(hr_a3) && adapter30) {
          DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
          HRESULT hr_vmi = adapter30->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi);
          if (SUCCEEDED(hr_vmi)) {
            // .222 DIAG: BOTH segments + driver reservation at
            // boot, matching VIDEO-SAMPLE -- is the ~3.7GB a
            // reservation present from boot, and in which
            // segment?
            DXGI_QUERY_VIDEO_MEMORY_INFO vmi_nl{};
            const bool ok_nl = SUCCEEDED(adapter30->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &vmi_nl));
            char vb[512];
            snprintf(vb, sizeof(vb),
                     "[swapchain] VIDEO-BASELINE local budget=%lluMB usage=%lluMB avail=%lluMB resv=%lluMB nonlocal budget=%lldMB usage=%lldMB avail=%lldMB resv=%lldMB",
                     (unsigned long long)(vmi.Budget >> 20), (unsigned long long)(vmi.CurrentUsage >> 20),
                     (unsigned long long)(vmi.AvailableForReservation >> 20),
                     (unsigned long long)(vmi.CurrentReservation >> 20),
                     ok_nl ? (long long)(vmi_nl.Budget >> 20) : -1ll,
                     ok_nl ? (long long)(vmi_nl.CurrentUsage >> 20) : -1ll,
                     ok_nl ? (long long)(vmi_nl.AvailableForReservation >> 20) : -1ll,
                     ok_nl ? (long long)(vmi_nl.CurrentReservation >> 20) : -1ll);
            trt_core_log(vb);
          } else {
            char vb[128];
            snprintf(vb, sizeof(vb), "[swapchain] VIDEO-BASELINE QueryVideoMemoryInfo failed hr=0x%08x", (unsigned)hr_vmi);
            trt_core_log(vb);
          }
          adapter30->Release();
        } else {
          char vb[128];
          snprintf(vb, sizeof(vb), "[swapchain] VIDEO-BASELINE IDXGIAdapter3 QI failed hr=0x%08x", (unsigned)hr_a3);
          trt_core_log(vb);
        }
        adapter0->Release();
      } else {
        char vb[128];
        snprintf(vb, sizeof(vb), "[swapchain] VIDEO-BASELINE GetAdapter failed hr=0x%08x", (unsigned)hr_ad);
        trt_core_log(vb);
      }
      dxgi_dev0->Release();
    } else {
      char vb[160];
      snprintf(vb, sizeof(vb), "[swapchain] VIDEO-BASELINE IDXGIDevice QI failed hr=0x%08x dev=%p", (unsigned)hr_qi, (void*)dev.get());
      trt_core_log(vb);
    }
  }

  auto dxgi_dev = g_device.try_as<IDXGIDevice1>();
  if (!dxgi_dev) {
    r.sc_hr = E_NOINTERFACE;
    return r;
  }
  winrt::com_ptr<IDXGIAdapter> adapter;
  r.sc_hr = dxgi_dev->GetAdapter(adapter.put());
  if (FAILED(r.sc_hr)) return r;
  r.sc_hr = adapter->GetParent(__uuidof(IDXGIFactory2), g_factory.put_void());
  if (FAILED(r.sc_hr)) return r;
  g_factory6 = g_factory.try_as<IDXGIFactory6>();

  r.sc_hr = create_d3d11_corewindow_swapchain();
  if (FAILED(r.sc_hr)) return r;

  trt_d3d12_hooks d12{};
  d12.create_device = &host_d3d12_create_device;
  d12.get_debug_interface = &host_d3d12_get_debug;
  d12.serialize_root_sig = &host_d3d12_ser_root;
  d12.serialize_versioned_root_sig = &host_d3d12_ser_vroot;
  d12.create_root_deserializer = &host_d3d12_deser_root;
  d12.create_versioned_root_deserializer = &host_d3d12_deser_vroot;
  d12.get_interface = &host_d3d12_get_iface;
  d12.enable_experimental = &host_d3d12_exp;
  d12.submit = &host_d3d12_submit;
  trt_d3d12_set_hooks(&d12);

  publish_gpu_hooks();
  trt_d3dx_set_compiler((void*)&D3DCompile);
  return r;
}

void swapchain_restore_d3d11() {
  if (!g_in_d3d12) return;
  g_d3d12_swap = nullptr;
  g_in_d3d12 = false;
  create_d3d11_corewindow_swapchain();
  publish_gpu_hooks();
}

void swapchain_restore_launcher_format() {
  if (!g_swap) return;
  release_guest_backbuffer();
  const HRESULT hr = resize_d3d11_backbuffers(g_w, g_h, DXGI_FORMAT_B8G8R8A8_UNORM);
  if (FAILED(hr)) log_line("d3d: could not restore launcher backbuffers");
}

void swapchain_suspend_motion() { motion::gpu.suspend(); }

void swapchain_render_frame(float t) {
  if (!g_ctx || !g_rtv || g_in_d3d12) return;
  if (motion::session.current().effect != motion::classic) {
    const auto& theme = trt_theme_at(motion::theme_index(trt_settings_theme_preset()));
    if (motion::gpu.draw(g_device.get(), g_ctx.get(), g_rtv.get(), g_w, g_h, t, theme.tint,
                         trt_settings_bg_motion())) {
      motion::gpu.gallery(g_device.get(), g_ctx.get(), g_rtv.get(), g_w, g_h, t, theme.tint,
                          trt_settings_bg_motion());
      return;
    }
  } else if (motion::gallery_page < 1) {
    motion::gpu.suspend();
  }
  static winrt::com_ptr<ID3D11VertexShader> vs;
  static winrt::com_ptr<ID3D11PixelShader> ps;
  static winrt::com_ptr<ID3D11Buffer> cb;
  static bool compiled = false;
  if (!compiled) {
    compiled = true;
    winrt::com_ptr<ID3DBlob> vb, pb, err;
    if (SUCCEEDED(D3DCompile(k_vs, strlen(k_vs), nullptr, nullptr, nullptr,
                             "main", "vs_5_0", 0, 0, vb.put(), err.put())))
      g_device->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(),
                                   nullptr, vs.put());
    if (SUCCEEDED(D3DCompile(k_ps, strlen(k_ps), nullptr, nullptr, nullptr,
                             "main", "ps_5_0", 0, 0, pb.put(), err.put()))) {
      g_device->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(),
                                  nullptr, ps.put());
      log_line("swapchain: liquid-silk background shader compiled OK");
    } else if (err && err->GetBufferPointer()) {
      char em[256];
      snprintf(em, sizeof(em), "swapchain: bg PS compile error: %.200s",
               (const char*)err->GetBufferPointer());
      log_line(em);
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 48;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    g_device->CreateBuffer(&bd, nullptr, cb.put());
  }
  const float clear[4] = {0.026f, 0.023f, 0.034f, 1.0f};
  g_ctx->ClearRenderTargetView(g_rtv.get(), clear);
  if (vs && ps) {
    if (cb) {
      const int preset = motion::theme_index(trt_settings_theme_preset());
      const int style = std::clamp(trt_settings_bg_style(), 0, 7);
      const int bright = std::clamp(trt_settings_bg_brightness(), 50, 100);
      const float anim_t = trt_settings_bg_motion() && !motion::reduced() ? t : 8.0f;
      const trt_theme_def& th = trt_theme_at(preset);
      float params[12] = {
          anim_t, (float)g_w, (float)g_h, 0.0f,
          th.tint[0], th.tint[1], th.tint[2], (float)style,
          (float)bright / 100.0f, 0.0f, 0.0f, 0.0f};
      g_ctx->UpdateSubresource(cb.get(), 0, nullptr, params, 0, 0);
      ID3D11Buffer* cbs[1] = {cb.get()};
      g_ctx->PSSetConstantBuffers(0, 1, cbs);
    }
    ID3D11RenderTargetView* rtv = g_rtv.get();
    D3D11_VIEWPORT vp{0.f, 0.f, (float)g_w, (float)g_h, 0.f, 1.f};
    g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(nullptr);
    g_ctx->OMSetDepthStencilState(nullptr, 0);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(vs.get(), nullptr, 0);
    g_ctx->PSSetShader(ps.get(), nullptr, 0);
    g_ctx->Draw(3, 0);
  }
  if (motion::gallery_page >= 1) {
    auto& theme = trt_theme_at(motion::theme_index(trt_settings_theme_preset()));
    motion::gpu.gallery(g_device.get(), g_ctx.get(), g_rtv.get(), g_w, g_h, t, theme.tint,
                        trt_settings_bg_motion());
  }
}

void swapchain_bind_d3d9() {
  d3d9_rt::bind(g_device.get(), g_ctx.get(), g_swap.get(), g_rtv.get(),
                g_w, g_h);
  gl_rt::bind(g_device.get(), g_ctx.get(), g_swap.get(), g_rtv.get(),
              g_w, g_h);
  vk_rt::bind(g_device.get(), g_ctx.get(), g_swap.get(), g_rtv.get(),
              g_w, g_h);
}

void swapchain_present() {
  if (!g_swap || g_in_d3d12) return;
  // Frame pacing: with vsync on, Present(1) alone paces the loop at the
  // display rate -- never sleep on top of it. The old code slept until the
  // frame-rate cap had elapsed since the previous present call and then
  // presented with vsync on top; the two pacers beat against each other
  // (a 60Hz display settling at ~56Hz in the editor, far worse under load)
  // and the uneven frame times read as lag. The cap now applies only when
  // vsync is off, as a coarse sleep plus a short spin for accuracy.
  const bool vsync = trt_settings_vsync();
  const int cap = trt_settings_frame_rate_cap();
  if (!vsync && cap > 0) {
    static std::chrono::steady_clock::time_point last_present{};
    const auto now = std::chrono::steady_clock::now();
    if (last_present.time_since_epoch().count() != 0) {
      const auto target =
          last_present + std::chrono::microseconds(1000000 / cap);
      if (now < target) {
        const auto remain = target - now;
        if (remain > std::chrono::milliseconds(2)) {
          Sleep((unsigned)std::chrono::duration_cast<
                    std::chrono::milliseconds>(remain)
                    .count() -
                1);
        }
        while (std::chrono::steady_clock::now() < target) {
        }
      }
    }
    last_present = std::chrono::steady_clock::now();
  }
  g_swap->Present(vsync ? 1 : 0, 0);
}

void* swapchain_dxgi() { return g_swap.get(); }
void* swapchain_d3d() { return g_device.get(); }

void swapchain_shutdown() {
  motion::gpu.reset();
  g_blit_pipe = {};
  d3d9_rt::shutdown();
  gl_rt::shutdown();
  vk_rt::shutdown();
  g_d3d12_swap = nullptr;
  g_d3d12_device = nullptr;
  g_guest_backbuffer = nullptr;
  g_guest_resolved = nullptr;
  g_guest_resolve_format = DXGI_FORMAT_UNKNOWN;
  g_rtv = nullptr;
  g_swap3 = nullptr;
  g_swap = nullptr;
  g_ctx = nullptr;
  g_device = nullptr;
  g_factory6 = nullptr;
  g_factory = nullptr;
  g_window = nullptr;
}

} // namespace longan
