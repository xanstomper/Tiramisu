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
#include "launch_stage.h"
#include "d3d9_backend.hpp"
#include "gl_backend.hpp"
#include "vk_backend.hpp"

#include "../trt/bridge_d3d.h"
#include "../trt/bridge_d3d12.h"
#include "../trt/bridge_d3dx.h"
#include "../trt/tfx_policy.h"
#include "../trt/quality_policy.h"
#include "../trt/fsr1/tfx_fsr1_embedded.h"
#include "../trt/fsr3_fg/tfx_fg_embedded.h"
#include "../trt/fsr3_fg/tfx_fg_dxbc_embedded.h"
#include "../trt/input.h"
#include "../trt/bridge_img.h"
#include <algorithm>
#include <cstring>

#include <d3d11on12.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include "settings.h"
#include "record_encoder.h"
#include "dashboard_motion_gpu.h"
#include "dashboard_presentation.h"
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
void ui_set_swapchain(void* swapchain_v);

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
DXGI_FORMAT g_backbuffer_format = DXGI_FORMAT_UNKNOWN;
unsigned g_fl = D3D_FEATURE_LEVEL_11_0;
xbox_console_generation g_console_generation = xbox_console_generation::unknown;
bool g_last_gen_dashboard = false;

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

// Classic dashboard silk-wave shader.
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
  } else if (uTheme.w >= 7.5) {
    // Halloween moon and drifting fog, shaded directly on the existing background surface.
    float2 p = (uv-float2(.79,.34))*float2(uTimeRes.y/max(uTimeRes.z,1.0),1.0);
    float moon = 1.0-smoothstep(.121,.125,length(p));
    float halo = exp(-11.0*length(p));
    float wind = .5+.5*sin(4.6*uv.x+uv.y*20.0+t*.22);
    float fog = exp(-abs(uv.y-.7-.07*sin(uv.x*4.0-t*.13))*10.0)*wind;
    col = float3(.039,.023,.078)+float3(.66,.24,.10)*(moon*.34+halo*.22);
    col += float3(.39,.19,.32)*fog*.27;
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

struct classic_background {
  winrt::com_ptr<ID3D11VertexShader> vertex;
  winrt::com_ptr<ID3D11PixelShader> pixel, composite;
  winrt::com_ptr<ID3D11Buffer> constants;
  winrt::com_ptr<ID3D11SamplerState> sampler;
  winrt::com_ptr<ID3D11RenderTargetView> target;
  winrt::com_ptr<ID3D11ShaderResourceView> image;
  dashboard_extent extent{};
  dashboard_background_clock cadence;
  std::array<int, 3> previous_settings{};
  bool initialized = false;
  bool cache_supported = false;

  bool init(bool use_cache) {
    if (!initialized) {
      initialized = true;
      winrt::com_ptr<ID3DBlob> vs, ps, errors;
      if (SUCCEEDED(D3DCompile(k_vs, strlen(k_vs), nullptr, nullptr, nullptr,
                               "main", "vs_5_0", 0, 0, vs.put(), nullptr)))
        g_device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(),
                                     nullptr, vertex.put());
      if (SUCCEEDED(D3DCompile(k_ps, strlen(k_ps), nullptr, nullptr, nullptr,
                               "main", "ps_5_0", 0, 0, ps.put(), errors.put())))
        g_device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(),
                                    nullptr, pixel.put());
      else if (errors)
        log_line(static_cast<const char*>(errors->GetBufferPointer()));
      D3D11_BUFFER_DESC buffer{};
      buffer.ByteWidth = 48;
      buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      g_device->CreateBuffer(&buffer, nullptr, constants.put());
      if (use_cache) {
        constexpr char copy[] = R"(
Texture2D backdrop : register(t0);
SamplerState linearClamp : register(s0);
float4 main(float4 position : SV_POSITION, float2 uv : UV) : SV_Target {
  return backdrop.Sample(linearClamp, uv);
})";
        winrt::com_ptr<ID3DBlob> code;
        D3D11_SAMPLER_DESC description{};
        description.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        description.AddressU = description.AddressV = description.AddressW =
            D3D11_TEXTURE_ADDRESS_CLAMP;
        description.ComparisonFunc = D3D11_COMPARISON_NEVER;
        description.MaxAnisotropy = 1;
        description.MaxLOD = D3D11_FLOAT32_MAX;
        cache_supported =
            SUCCEEDED(D3DCompile(copy, sizeof(copy) - 1, nullptr, nullptr, nullptr,
                                 "main", "ps_5_0", 0, 0, code.put(), nullptr)) &&
            SUCCEEDED(g_device->CreatePixelShader(code->GetBufferPointer(),
                      code->GetBufferSize(), nullptr, composite.put())) &&
            SUCCEEDED(g_device->CreateSamplerState(&description, sampler.put()));
      }
    }
    return vertex && pixel && constants;
  }

  void discard_surface() {
    target = nullptr;
    image = nullptr;
    cadence = {};
  }

  bool ensure_surface(dashboard_extent size) {
    if (extent == size && image) return true;
    discard_surface();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = size.width;
    desc.Height = size.height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> texture;
    if (FAILED(g_device->CreateTexture2D(&desc, nullptr, texture.put())) ||
        FAILED(g_device->CreateRenderTargetView(texture.get(), nullptr, target.put())) ||
        FAILED(g_device->CreateShaderResourceView(texture.get(), nullptr, image.put()))) {
      discard_surface();
      // Keep the inexpensive solid fallback until the next device creation.
      cache_supported = false;
      return false;
    }
    extent = size;
    return true;
  }

  void draw(double now, int preset, int style, int brightness, bool animate) {
    const dashboard_extent bounds{g_w, g_h};
    const auto budget = dashboard_background_extent(g_console_generation, g_w, g_h);
    const bool use_cache = g_last_gen_dashboard;
    if (!init(use_cache) || (use_cache && (!cache_supported || !ensure_surface(budget)))) {
      const float clear[4] = {0.026f, 0.023f, 0.034f, 1.0f};
      g_ctx->ClearRenderTargetView(g_rtv.get(), clear);
      return;
    }

    const auto bind_target = [](ID3D11RenderTargetView* rtv, dashboard_extent size) {
      const D3D11_VIEWPORT viewport{0, 0, float(size.width), float(size.height), 0, 1};
      g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
      g_ctx->RSSetViewports(1, &viewport);
    };
    g_ctx->RSSetState(nullptr);
    g_ctx->OMSetDepthStencilState(nullptr, 0);
    g_ctx->OMSetBlendState(nullptr, nullptr, ~0u);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->GSSetShader(nullptr, nullptr, 0);
    g_ctx->HSSetShader(nullptr, nullptr, 0);
    g_ctx->DSSetShader(nullptr, nullptr, 0);
    g_ctx->VSSetShader(vertex.get(), nullptr, 0);

    const std::array<int, 3> settings{preset, style, brightness};
    // Gradient and Solid have no time-dependent terms in the shader.
    const unsigned fps = animate && style != 1 && style != 2
        ? dashboard_background_fps(g_console_generation, 60, motion::focused) : 0;
    if (!use_cache || cadence.refresh(now, fps, previous_settings != settings)) {
      const auto size = use_cache ? budget : bounds;
      const auto& tint = trt_theme_at(preset).tint;
      const float params[] = {animate ? float(now) : 8.0f, float(size.width),
          float(size.height), 0, tint[0], tint[1], tint[2], float(style),
          brightness / 100.0f, 0, 0, 0};
      g_ctx->UpdateSubresource(constants.get(), 0, nullptr, params, 0, 0);
      auto buffer = constants.get();
      g_ctx->PSSetConstantBuffers(0, 1, &buffer);
      bind_target(use_cache ? target.get() : g_rtv.get(), size);
      g_ctx->PSSetShader(pixel.get(), nullptr, 0);
      g_ctx->Draw(3, 0);
      previous_settings = settings;
    }
    if (use_cache) {
      bind_target(g_rtv.get(), bounds);
      auto resource = image.get();
      auto linear = sampler.get();
      g_ctx->PSSetShaderResources(0, 1, &resource);
      g_ctx->PSSetSamplers(0, 1, &linear);
      g_ctx->PSSetShader(composite.get(), nullptr, 0);
      g_ctx->Draw(3, 0);
      resource = nullptr;
      g_ctx->PSSetShaderResources(0, 1, &resource);
    }
  }
} g_classic_background;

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
    g_backbuffer_format = wanted;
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

void release_tfx_easu_target();
void release_tfx_fg_targets();
HANDLE g_tfx_waitable_handle = nullptr;
bool g_tfx_waitable_active = false;
// Guest asked for a frame-latency waitable swapchain (DXGI audit fix 9):
// the host chain is created waitable for the guest too, not only for
// frame generation. Guest-visible latency is enforced in the bridge.
bool g_guest_waitable = false;
// Latched when the driver refused a waitable CoreWindow chain, so
// configure does not recreate the chain on every call retrying it.
bool g_waitable_unavailable = false;
void close_tfx_waitable_handle();
bool ensure_tfx_waitable_swapchain(bool want_waitable);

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
  release_tfx_easu_target();
  release_tfx_fg_targets();
}

int TRT_GUEST_ABI configure_d3d11_swapchain(u32 width, u32 height, u32 format,
                                          u32 buffer_count, u32 swap_effect,
                                          u32 sample_count, u32 sample_quality) {
  if (!g_swap || !g_device || !width || !height) return E_INVALIDARG;
  ensure_tfx_waitable_swapchain(trt_gpu_tfx_fg_is_active() != 0 ||
                                g_guest_waitable);
  const bool tfx_scaled = trt_gpu_tfx_is_enabled() != 0 && (width != g_w || height != g_h);
  const u32 swap_w = tfx_scaled ? g_w : width;
  const u32 swap_h = tfx_scaled ? g_h : height;
  if (!trt_gpu_d3d11_uses_stable_backbuffer(buffer_count, swap_effect) && !tfx_scaled) {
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
      return resize_d3d11_backbuffers(swap_w, swap_h, format);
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
  const HRESULT resized = resize_d3d11_backbuffers(swap_w, swap_h, format);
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

bool ensure_srv_for_texture(ID3D11Texture2D* src, const D3D11_TEXTURE2D_DESC& sd,
                            ID3D11Texture2D*& out_sample_tex,
                            winrt::com_ptr<ID3D11ShaderResourceView>& out_srv) {
  out_sample_tex = src;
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
    out_sample_tex = g_blit_pipe.srv_copy.get();
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
  srvd.Format = srv_format_for(sd.Format);
  srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srvd.Texture2D.MipLevels = 1;
  return SUCCEEDED(g_device->CreateShaderResourceView(out_sample_tex, &srvd, out_srv.put()));
}

void draw_fullscreen_quad(ID3D11RenderTargetView* rtv, float vp_x, float vp_y,
                          float vp_w, float vp_h, ID3D11PixelShader* ps,
                          ID3D11ShaderResourceView* srv, ID3D11Buffer* cbuf,
                          bool bind_sampler) {
  g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
  const float zero_bf[4] = {0, 0, 0, 0};
  g_ctx->OMSetBlendState(g_blit_pipe.blend.get(), zero_bf, 0xFFFFFFFFu);
  g_ctx->OMSetDepthStencilState(g_blit_pipe.dss.get(), 0);
  g_ctx->RSSetState(g_blit_pipe.rs.get());
  D3D11_VIEWPORT vp{vp_x, vp_y, vp_w, vp_h, 0.0f, 1.0f};
  g_ctx->RSSetViewports(1, &vp);
  g_ctx->IASetInputLayout(nullptr);
  g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g_ctx->VSSetShader(g_blit_pipe.vs.get(), nullptr, 0);
  g_ctx->PSSetShader(ps, nullptr, 0);
  g_ctx->PSSetShaderResources(0, 1, &srv);
  if (bind_sampler) {
    ID3D11SamplerState* new_samp = g_blit_pipe.samp.get();
    g_ctx->PSSetSamplers(0, 1, &new_samp);
  }
  if (cbuf) g_ctx->PSSetConstantBuffers(0, 1, &cbuf);
  g_ctx->Draw(3, 0);
}

bool blit_texture_to_backbuffer(ID3D11Texture2D* src, ID3D11Texture2D* dst) {
  if (!src || !dst || !g_device || !g_ctx || !ensure_d3d11_blit_pipe()) return false;
  D3D11_TEXTURE2D_DESC sd{}, dd{};
  src->GetDesc(&sd);
  dst->GetDesc(&dd);

  ID3D11Texture2D* sample_tex = src;
  winrt::com_ptr<ID3D11ShaderResourceView> srv;
  if (!ensure_srv_for_texture(src, sd, sample_tex, srv)) return false;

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

  draw_fullscreen_quad(rtv.get(), 0.0f, 0.0f, (float)dd.Width, (float)dd.Height,
                       g_blit_pipe.ps.get(), srv.get(), nullptr, true);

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

class tfx_shader_include final : public ID3DInclude {
 public:
  HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR pFileName, LPCVOID,
                         LPCVOID* ppData, UINT* pBytes) noexcept override {
    if (!pFileName || !ppData || !pBytes) return E_INVALIDARG;
    char norm[260]{};
    size_t len = 0;
    for (const char* p = pFileName; *p && len + 1 < sizeof(norm); ++p) {
      norm[len++] = (*p == '\\') ? '/' : *p;
    }
    const char* rel = norm;
    if (rel[0] == '.' && rel[1] == '/') rel += 2;
    const char* slash = strrchr(rel, '/');
    const char* base = slash ? (slash + 1) : rel;
    if (_stricmp(base, "ffx_a.h") == 0) {
      *ppData = k_ffx_a_h;
      *pBytes = static_cast<UINT>(k_ffx_a_h_len);
      return S_OK;
    }
    if (_stricmp(base, "ffx_fsr1.h") == 0) {
      *ppData = k_ffx_fsr1_h;
      *pBytes = static_cast<UINT>(k_ffx_fsr1_h_len);
      return S_OK;
    }
    for (size_t i = 0; i < k_tfx_fg_embedded_file_count; ++i) {
      const auto& entry = k_tfx_fg_embedded_files[i];
      if (_stricmp(rel, entry.path) == 0) {
        *ppData = entry.data;
        *pBytes = static_cast<UINT>(entry.len);
        return S_OK;
      }
    }
    for (size_t i = 0; i < k_tfx_fg_embedded_file_count; ++i) {
      const auto& entry = k_tfx_fg_embedded_files[i];
      const char* es = strrchr(entry.path, '/');
      const char* ebase = es ? (es + 1) : entry.path;
      if (_stricmp(base, ebase) == 0) {
        *ppData = entry.data;
        *pBytes = static_cast<UINT>(entry.len);
        return S_OK;
      }
    }
    return E_FAIL;
  }
  HRESULT __stdcall Close(LPCVOID) noexcept override { return S_OK; }
};

struct tfx_cbuffer_data {
  u32 const0[4];
  u32 const1[4];
  u32 const2[4];
  u32 const3[4];
  u32 params[4];
};
static_assert(sizeof(tfx_cbuffer_data) == 80, "TFX cbuffer must be 80 bytes");

struct d3d11_tfx_pipe {
  winrt::com_ptr<ID3D11PixelShader> ps_easu;
  winrt::com_ptr<ID3D11PixelShader> ps_rcas;
  winrt::com_ptr<ID3D11PixelShader> ps_integer;
  winrt::com_ptr<ID3D11Buffer> cbuffer;
  winrt::com_ptr<ID3D11Texture2D> easu_tex;
  winrt::com_ptr<ID3D11RenderTargetView> easu_rtv;
  winrt::com_ptr<ID3D11ShaderResourceView> easu_srv;
  u32 easu_w = 0, easu_h = 0;
  DXGI_FORMAT easu_fmt = DXGI_FORMAT_UNKNOWN;
  bool init_attempted = false;
  bool ready = false;
  int logged_pass = -1;
} g_tfx_pipe;

bool compile_tfx_ps(const char* macro_name, winrt::com_ptr<ID3D11PixelShader>& out_ps) {
  tfx_shader_include incl;
  const D3D_SHADER_MACRO macros[] = {{macro_name, "1"}, {nullptr, nullptr}};
  winrt::com_ptr<ID3DBlob> psb, err;
  const HRESULT hr = D3DCompile(k_tfx_fsr1_hlsl, k_tfx_fsr1_hlsl_len, "tfx_fsr1.hlsl",
                                macros, &incl, "main", "ps_5_0", 0, 0, psb.put(), err.put());
  if (FAILED(hr)) {
    char line[256];
    const char* msg = err ? static_cast<const char*>(err->GetBufferPointer()) : "unknown";
    snprintf(line, sizeof(line), "tfx: FSR1 compile %s failed (0x%08lx): %.160s",
             macro_name, static_cast<unsigned long>(hr), msg);
    longan::log_line(line);
    return false;
  }
  return SUCCEEDED(g_device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(),
                                               nullptr, out_ps.put()));
}

bool ensure_d3d11_tfx_pipe() {
  if (g_tfx_pipe.ready) return true;
  if (g_tfx_pipe.init_attempted || !g_device) return false;
  g_tfx_pipe.init_attempted = true;
  if (g_device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
  if (!ensure_d3d11_blit_pipe()) return false;
  if (!compile_tfx_ps("TFX_PASS_EASU", g_tfx_pipe.ps_easu) ||
      !compile_tfx_ps("TFX_PASS_RCAS", g_tfx_pipe.ps_rcas) ||
      !compile_tfx_ps("TFX_PASS_INTEGER", g_tfx_pipe.ps_integer))
    return false;
  D3D11_BUFFER_DESC cbd{};
  cbd.ByteWidth = sizeof(tfx_cbuffer_data);
  cbd.Usage = D3D11_USAGE_DYNAMIC;
  cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (FAILED(g_device->CreateBuffer(&cbd, nullptr, g_tfx_pipe.cbuffer.put()))) return false;
  g_tfx_pipe.ready = true;
  longan::log_line("tfx: FSR 1 (EASU + RCAS + integer) shader pipeline ready");
  return true;
}

bool ensure_tfx_easu_target(u32 w, u32 h, DXGI_FORMAT fmt) {
  if (g_tfx_pipe.easu_tex && g_tfx_pipe.easu_w == w &&
      g_tfx_pipe.easu_h == h && g_tfx_pipe.easu_fmt == fmt)
    return true;
  release_tfx_easu_target();
  D3D11_TEXTURE2D_DESC td{};
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = fmt;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(g_device->CreateTexture2D(&td, nullptr, g_tfx_pipe.easu_tex.put())) ||
      FAILED(g_device->CreateRenderTargetView(g_tfx_pipe.easu_tex.get(), nullptr,
                                              g_tfx_pipe.easu_rtv.put())) ||
      FAILED(g_device->CreateShaderResourceView(g_tfx_pipe.easu_tex.get(), nullptr,
                                                g_tfx_pipe.easu_srv.put()))) {
    release_tfx_easu_target();
    return false;
  }
  g_tfx_pipe.easu_w = w;
  g_tfx_pipe.easu_h = h;
  g_tfx_pipe.easu_fmt = fmt;
  return true;
}

bool tfx_write_cbuffer(const tfx_cbuffer_data& data) {
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(g_ctx->Map(g_tfx_pipe.cbuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    return false;
  memcpy(mapped.pData, &data, sizeof(data));
  g_ctx->Unmap(g_tfx_pipe.cbuffer.get(), 0);
  return true;
}

void resolve_guest_present_source(ID3D11Texture2D* back, ID3D11Texture2D*& out_src,
                                  u32& out_samples) {
  out_src = back;
  out_samples = 1u;
  if (g_guest_backbuffer) {
    out_src = g_guest_backbuffer.get();
    D3D11_TEXTURE2D_DESC gdesc{};
    g_guest_backbuffer->GetDesc(&gdesc);
    out_samples = gdesc.SampleDesc.Count > 1u ? gdesc.SampleDesc.Count : 1u;
    if (g_guest_resolved) {
      g_ctx->ResolveSubresource(g_guest_resolved.get(), 0, out_src, 0, g_guest_resolve_format);
      out_src = g_guest_resolved.get();
    }
  }
}

}  // namespace

void release_tfx_easu_target() {
  g_tfx_pipe.easu_srv = nullptr;
  g_tfx_pipe.easu_rtv = nullptr;
  g_tfx_pipe.easu_tex = nullptr;
  g_tfx_pipe.easu_w = 0;
  g_tfx_pipe.easu_h = 0;
  g_tfx_pipe.easu_fmt = DXGI_FORMAT_UNKNOWN;
  trt_gpu_set_tfx_allocated_bytes(0);
}

namespace {

constexpr u32 kTfxFgMaxLevels = 7u;
constexpr u32 kTfxFgInpaintMips = 6u;

struct tfx_fg_tex {
  winrt::com_ptr<ID3D11Texture2D> tex;
  winrt::com_ptr<ID3D11ShaderResourceView> srv;
  winrt::com_ptr<ID3D11UnorderedAccessView> uav;
  void reset() { srv = nullptr; uav = nullptr; tex = nullptr; }
};

struct d3d11_tfx_fg_pipe {
  winrt::com_ptr<ID3D11ComputeShader> cs_prepare_luma;
  winrt::com_ptr<ID3D11ComputeShader> cs_luma_pyramid;
  winrt::com_ptr<ID3D11ComputeShader> cs_scd_histogram;
  winrt::com_ptr<ID3D11ComputeShader> cs_scd_divergence;
  winrt::com_ptr<ID3D11ComputeShader> cs_compute_of;
  winrt::com_ptr<ID3D11ComputeShader> cs_filter_of;
  winrt::com_ptr<ID3D11ComputeShader> cs_scale_of;
  winrt::com_ptr<ID3D11ComputeShader> cs_of_vector_field;
  winrt::com_ptr<ID3D11ComputeShader> cs_frame_interp;
  winrt::com_ptr<ID3D11ComputeShader> cs_inpaint_pyr;
  winrt::com_ptr<ID3D11ComputeShader> cs_inpainting;
  winrt::com_ptr<ID3D11Buffer> cb_of;
  winrt::com_ptr<ID3D11Buffer> cb_of_spd;
  winrt::com_ptr<ID3D11Buffer> cb_fi;
  winrt::com_ptr<ID3D11Buffer> cb_fi_spd;
  winrt::com_ptr<ID3D11Buffer> cb_fi_hud;
  winrt::com_ptr<ID3D11SamplerState> linear_clamp;

  tfx_fg_tex prev_real;
  tfx_fg_tex fi_raw;
  tfx_fg_tex gen_tex;
  tfx_fg_tex prev_depth;
  tfx_fg_tex curr_depth;
  tfx_fg_tex pre_hud_prev;
  tfx_fg_tex pre_hud_curr;
  tfx_fg_tex luma[2][kTfxFgMaxLevels];
  tfx_fg_tex of_a[kTfxFgMaxLevels];
  tfx_fg_tex of_b[kTfxFgMaxLevels];
  tfx_fg_tex scd_histogram;
  tfx_fg_tex scd_prev;
  tfx_fg_tex scd_temp;
  tfx_fg_tex scd_output;
  tfx_fg_tex of_mv_x;
  tfx_fg_tex of_mv_y;
  winrt::com_ptr<ID3D11Texture2D> of_staging;
  winrt::com_ptr<ID3D11Texture2D> inpaint_pyr_tex;
  winrt::com_ptr<ID3D11ShaderResourceView> inpaint_pyr_srv;
  winrt::com_ptr<ID3D11UnorderedAccessView> inpaint_pyr_uav[kTfxFgInpaintMips];

  u32 w = 0, h = 0;
  u32 levels = 0;
  u32 inpaint_mips = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  u32 depth_w = 0, depth_h = 0;
  DXGI_FORMAT depth_tex_fmt = DXGI_FORMAT_UNKNOWN;
  DXGI_FORMAT depth_srv_fmt = DXGI_FORMAT_UNKNOWN;
  bool has_prev_depth = false;
  bool logged_depth_active = false;
  bool logged_depth_unsupported = false;
  u32 pre_hud_w = 0, pre_hud_h = 0;
  DXGI_FORMAT pre_hud_fmt = DXGI_FORMAT_UNKNOWN;
  bool has_prev_pre_hud = false;
  bool has_curr_pre_hud = false;
  int curr_luma_slot = 0;
  u32 frame_idx = 0;
  bool has_prev = false;
  bool init_attempted = false;
  // Bounded retry for a failed pipe build: the first present at launch can
  // fail transiently (device not fully ready) and must not kill FG for the
  // whole session. At most 3 attempts, >= 10 s apart; then it latches.
  u32 pipe_attempts = 0;
  std::chrono::steady_clock::time_point last_pipe_attempt{};
  bool logged_pipe_fallback = false;
  bool ready = false;
  bool logged_active = false;
  bool logged_camera_active = false;
} g_tfx_fg;

// Non-blocking D3D11 GPU timestamp query ring for TFX FG + upscale cost (Phase 3 adaptive headroom).
constexpr u32 kTfxTimingSlots = 3u;
struct tfx_timing_slot {
  winrt::com_ptr<ID3D11Query> disjoint;
  winrt::com_ptr<ID3D11Query> ts_begin;
  winrt::com_ptr<ID3D11Query> ts_end;
  bool open = false;
  bool pending = false;
  float wall_ms = 0.0f;
};
struct tfx_timing_ring {
  tfx_timing_slot slots[kTfxTimingSlots];
  tfx_timing_slot guest_slots[kTfxTimingSlots];
  u32 cursor = 0u;
  u32 guest_cursor = 0u;
  int guest_open_slot = -1;
  bool init_attempted = false;
  bool supported = false;
  float last_fg_gpu_ms = 0.0f;
  float last_guest_gpu_ms = 0.0f;
} g_tfx_timing;

void reset_tfx_timing_ring() {
  for (auto& s : g_tfx_timing.slots) {
    s.disjoint = nullptr;
    s.ts_begin = nullptr;
    s.ts_end = nullptr;
    s.open = false;
    s.pending = false;
    s.wall_ms = 0.0f;
  }
  for (auto& gs : g_tfx_timing.guest_slots) {
    if (gs.open && g_ctx && gs.ts_end && gs.disjoint) {
      g_ctx->End(gs.ts_end.get());
      g_ctx->End(gs.disjoint.get());
    }
    gs.disjoint = nullptr;
    gs.ts_begin = nullptr;
    gs.ts_end = nullptr;
    gs.open = false;
    gs.pending = false;
    gs.wall_ms = 0.0f;
  }
  g_tfx_timing.cursor = 0u;
  g_tfx_timing.guest_cursor = 0u;
  g_tfx_timing.guest_open_slot = -1;
  g_tfx_timing.init_attempted = false;
  g_tfx_timing.supported = false;
  g_tfx_timing.last_fg_gpu_ms = 0.0f;
  g_tfx_timing.last_guest_gpu_ms = 0.0f;
}

bool ensure_tfx_timing_ring() {
  if (g_tfx_timing.supported) return true;
  if (g_tfx_timing.init_attempted || !g_device) return false;
  g_tfx_timing.init_attempted = true;
  const D3D11_QUERY_DESC dq{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
  const D3D11_QUERY_DESC tq{D3D11_QUERY_TIMESTAMP, 0};
  for (u32 i = 0; i < kTfxTimingSlots; ++i) {
    auto& s = g_tfx_timing.slots[i];
    auto& gs = g_tfx_timing.guest_slots[i];
    if (FAILED(g_device->CreateQuery(&dq, s.disjoint.put())) ||
        FAILED(g_device->CreateQuery(&tq, s.ts_begin.put())) ||
        FAILED(g_device->CreateQuery(&tq, s.ts_end.put())) ||
        FAILED(g_device->CreateQuery(&dq, gs.disjoint.put())) ||
        FAILED(g_device->CreateQuery(&tq, gs.ts_begin.put())) ||
        FAILED(g_device->CreateQuery(&tq, gs.ts_end.put()))) {
      reset_tfx_timing_ring();
      g_tfx_timing.init_attempted = true;
      return false;
    }
  }
  g_tfx_timing.supported = true;
  return true;
}

bool read_timing_slot_ms(tfx_timing_slot& s, float* out_ms) {
  D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
  const HRESULT hr0 = g_ctx->GetData(s.disjoint.get(), &dj, sizeof(dj),
                                     D3D11_ASYNC_GETDATA_DONOTFLUSH);
  if (hr0 == S_FALSE) return false;
  if (FAILED(hr0)) {
    s.pending = false;
    return true;
  }
  UINT64 t0 = 0, t1 = 0;
  const HRESULT hr1 = g_ctx->GetData(s.ts_begin.get(), &t0, sizeof(t0),
                                     D3D11_ASYNC_GETDATA_DONOTFLUSH);
  const HRESULT hr2 = g_ctx->GetData(s.ts_end.get(), &t1, sizeof(t1),
                                     D3D11_ASYNC_GETDATA_DONOTFLUSH);
  if (hr1 == S_FALSE || hr2 == S_FALSE) return false;
  s.pending = false;
  if (SUCCEEDED(hr1) && SUCCEEDED(hr2) && !dj.Disjoint && dj.Frequency > 0 && t1 >= t0) {
    *out_ms = static_cast<float>(static_cast<double>(t1 - t0) * 1000.0 /
                                 static_cast<double>(dj.Frequency));
    return true;
  }
  return true;
}

void poll_tfx_timing_ring() {
  if (!g_tfx_timing.supported || !g_ctx) return;
  for (u32 off = 1u; off <= kTfxTimingSlots; ++off) {
    auto& s = g_tfx_timing.slots[(g_tfx_timing.cursor + off) % kTfxTimingSlots];
    if (!s.pending) continue;
    float gpu_ms = -1.0f;
    if (!read_timing_slot_ms(s, &gpu_ms)) break;
    if (gpu_ms >= 0.0f) {
      g_tfx_timing.last_fg_gpu_ms = gpu_ms;
      trt_gpu_report_tfx_timing(gpu_ms, -1.0f);
    }
  }
  for (u32 off = 1u; off <= kTfxTimingSlots; ++off) {
    auto& gs = g_tfx_timing.guest_slots[(g_tfx_timing.guest_cursor + off) % kTfxTimingSlots];
    if (!gs.pending) continue;
    float guest_ms = -1.0f;
    if (!read_timing_slot_ms(gs, &guest_ms)) break;
    if (guest_ms >= 0.0f) {
      g_tfx_timing.last_guest_gpu_ms = guest_ms;
      trt_gpu_report_tfx_timing(-1.0f, guest_ms);
    }
  }
}

void close_guest_gpu_timing_sample() {
  if (!g_ctx || g_tfx_timing.guest_open_slot < 0) return;
  auto& gs = g_tfx_timing.guest_slots[g_tfx_timing.guest_open_slot];
  if (gs.open) {
    g_ctx->End(gs.ts_end.get());
    g_ctx->End(gs.disjoint.get());
    gs.open = false;
    gs.pending = true;
  }
  g_tfx_timing.guest_open_slot = -1;
}

void open_guest_gpu_timing_sample() {
  if (!g_ctx || g_tfx_timing.guest_open_slot >= 0 || !ensure_tfx_timing_ring()) return;
  const u32 idx = g_tfx_timing.guest_cursor;
  auto& gs = g_tfx_timing.guest_slots[idx];
  if (gs.pending || gs.open) return;
  g_ctx->Begin(gs.disjoint.get());
  g_ctx->End(gs.ts_begin.get());
  gs.open = true;
  g_tfx_timing.guest_open_slot = static_cast<int>(idx);
  g_tfx_timing.guest_cursor = (idx + 1u) % kTfxTimingSlots;
}

bool compile_tfx_cs(const char* macro_name, winrt::com_ptr<ID3D11ComputeShader>& out_cs) {
  tfx_shader_include incl;
  const D3D_SHADER_MACRO macros[] = {{macro_name, "1"}, {nullptr, nullptr}};
  winrt::com_ptr<ID3DBlob> csb, err;
  const HRESULT hr = D3DCompile(k_tfx_fg_hlsl, k_tfx_fg_hlsl_len, "tfx_fg.hlsl",
                                macros, &incl, "CS", "cs_5_0", 0, 0, csb.put(), err.put());
  if (FAILED(hr)) {
    char line[256];
    const char* msg = err ? static_cast<const char*>(err->GetBufferPointer()) : "unknown";
    snprintf(line, sizeof(line), "tfx: FG compile %s failed (0x%08lx)",
             macro_name, static_cast<unsigned long>(hr));
    longan::log_line(line);
    // Log the full compiler diagnostic (was truncated to 160 chars, hiding the real error).
    for (size_t off = 0; msg[off] != '\0'; off += 200) {
      char chunk[256];
      snprintf(chunk, sizeof(chunk), "tfx: FG compile %s diag: %.200s", macro_name, msg + off);
      longan::log_line(chunk);
    }
    return false;
  }
  return SUCCEEDED(g_device->CreateComputeShader(csb->GetBufferPointer(), csb->GetBufferSize(),
                                                 nullptr, out_cs.put()));
}

// Bytecode-first FG kernel creation. The console runtime D3DCompile of
// tfx_fg.hlsl fails (generated frames stay zero), so the 11 kernels ship as
// precompiled cs_5_0 DXBC (tools/gen_tfx_fg_dxbc.py). Runtime HLSL compile
// remains only as a fallback if CreateComputeShader rejects a blob, which
// keeps the previous behaviour as the worst case instead of a new failure.
bool create_tfx_cs(const char* macro_name,
                   winrt::com_ptr<ID3D11ComputeShader>& out_cs) {
  for (size_t i = 0; i < k_tfx_fg_dxbc_kernel_count; ++i) {
    const auto& entry = k_tfx_fg_dxbc_kernels[i];
    if (strcmp(entry.macro, macro_name) != 0) continue;
    const HRESULT hr = g_device->CreateComputeShader(entry.data, entry.len,
                                                     nullptr, out_cs.put());
    char line[256];
    if (SUCCEEDED(hr)) {
      snprintf(line, sizeof(line),
               "tfx: FG kernel %s created from precompiled DXBC (%zu bytes)",
               macro_name, entry.len);
      longan::log_line(line);
      return true;
    }
    snprintf(line, sizeof(line),
             "tfx: FG kernel %s precompiled DXBC rejected (0x%08lx), "
             "falling back to runtime HLSL compile",
             macro_name, static_cast<unsigned long>(hr));
    longan::log_line(line);
    break;
  }
  return compile_tfx_cs(macro_name, out_cs);
}

bool create_dyn_cbuf(u32 bytes, winrt::com_ptr<ID3D11Buffer>& out_buf) {
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = bytes;
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  return SUCCEEDED(g_device->CreateBuffer(&bd, nullptr, out_buf.put()));
}

bool ensure_d3d11_tfx_fg_pipe() {
  if (g_tfx_fg.ready) return true;
  if (!g_device) return false;
  // Bounded retry instead of latching the first failure forever: a build
  // attempted on the very first present at launch can fail transiently.
  // A deterministic shader failure latches after 3 attempts instead of
  // paying 11 shader creations (plus any HLSL fallback compiles) per present.
  constexpr u32 kTfxFgPipeMaxAttempts = 3u;
  const auto now = std::chrono::steady_clock::now();
  if (g_tfx_fg.pipe_attempts >= kTfxFgPipeMaxAttempts) return false;
  if (g_tfx_fg.init_attempted &&
      now - g_tfx_fg.last_pipe_attempt < std::chrono::seconds(10))
    return false;
  g_tfx_fg.init_attempted = true;
  g_tfx_fg.last_pipe_attempt = now;
  ++g_tfx_fg.pipe_attempts;
  if (g_device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
    longan::log_line("tfx: FG pipe unavailable (feature level < 11.0)");
    return false;
  }

  if (!create_tfx_cs("TFX_FG_PASS_PREPARE_LUMA", g_tfx_fg.cs_prepare_luma) ||
      !create_tfx_cs("TFX_FG_PASS_LUMA_PYRAMID", g_tfx_fg.cs_luma_pyramid) ||
      !create_tfx_cs("TFX_FG_PASS_GENERATE_SCD_HISTOGRAM", g_tfx_fg.cs_scd_histogram) ||
      !create_tfx_cs("TFX_FG_PASS_COMPUTE_SCD_DIVERGENCE", g_tfx_fg.cs_scd_divergence) ||
      !create_tfx_cs("TFX_FG_PASS_COMPUTE_OF", g_tfx_fg.cs_compute_of) ||
      !create_tfx_cs("TFX_FG_PASS_FILTER_OF", g_tfx_fg.cs_filter_of) ||
      !create_tfx_cs("TFX_FG_PASS_SCALE_OF", g_tfx_fg.cs_scale_of) ||
      !create_tfx_cs("TFX_FG_PASS_OF_VECTOR_FIELD", g_tfx_fg.cs_of_vector_field) ||
      !create_tfx_cs("TFX_FG_PASS_FRAME_INTERPOLATION", g_tfx_fg.cs_frame_interp) ||
      !create_tfx_cs("TFX_FG_PASS_INPAINTING_PYRAMID", g_tfx_fg.cs_inpaint_pyr) ||
      !create_tfx_cs("TFX_FG_PASS_INPAINTING", g_tfx_fg.cs_inpainting))
    return false;

  if (!create_dyn_cbuf(sizeof(trt_tfx_fg_cb_of), g_tfx_fg.cb_of) ||
      !create_dyn_cbuf(sizeof(trt_tfx_fg_cb_of_spd), g_tfx_fg.cb_of_spd) ||
      !create_dyn_cbuf(sizeof(trt_tfx_fg_cb_fi), g_tfx_fg.cb_fi) ||
      !create_dyn_cbuf(sizeof(trt_tfx_fg_cb_fi_spd), g_tfx_fg.cb_fi_spd) ||
      !create_dyn_cbuf(sizeof(trt_tfx_fg_cb_fi_hud), g_tfx_fg.cb_fi_hud)) {
    longan::log_line("tfx: FG pipe unavailable (constant-buffer creation failed)");
    return false;
  }

  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(g_device->CreateSamplerState(&sd, g_tfx_fg.linear_clamp.put()))) {
    longan::log_line("tfx: FG pipe unavailable (sampler creation failed)");
    return false;
  }

  g_tfx_fg.ready = true;
  {
    char line[512];
    snprintf(line, sizeof(line),
             "tfx: FSR 3.1 optical-flow + frame-interpolation compute "
             "pipeline ready (DXBC compiler: %s; source fingerprint %.16s)",
             k_tfx_fg_dxbc_compiler, k_tfx_fg_dxbc_source_fingerprint);
    longan::log_line(line);
  }
  return true;
}

bool create_fg_tex2d(u32 w, u32 h, DXGI_FORMAT tex_fmt, DXGI_FORMAT srv_fmt,
                     DXGI_FORMAT uav_fmt, bool need_uav, tfx_fg_tex& out) {
  out.reset();
  D3D11_TEXTURE2D_DESC td{};
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = tex_fmt;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (need_uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
  if (FAILED(g_device->CreateTexture2D(&td, nullptr, out.tex.put()))) return false;

  D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
  srvd.Format = srv_fmt;
  srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srvd.Texture2D.MipLevels = 1;
  if (FAILED(g_device->CreateShaderResourceView(out.tex.get(), &srvd, out.srv.put()))) {
    out.reset();
    return false;
  }
  if (need_uav) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = uav_fmt;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(g_device->CreateUnorderedAccessView(out.tex.get(), &uavd, out.uav.put()))) {
      out.reset();
      return false;
    }
  }
  return true;
}

template <typename T>
bool fg_write_cb(ID3D11Buffer* buf, const T& data) {
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(g_ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
  memcpy(mapped.pData, &data, sizeof(T));
  g_ctx->Unmap(buf, 0);
  return true;
}

void fg_unbind_cs() {
  ID3D11ShaderResourceView* null_srvs[11] = {};
  ID3D11UnorderedAccessView* null_uavs[6] = {};
  g_ctx->CSSetShaderResources(0, 11, null_srvs);
  g_ctx->CSSetUnorderedAccessViews(0, 6, null_uavs, nullptr);
}

void fg_clear_scd() {
  const UINT zero_u[4] = {0, 0, 0, 0};
  const FLOAT zero_f[4] = {0.f, 0.f, 0.f, 0.f};
  if (g_tfx_fg.scd_histogram.uav) g_ctx->ClearUnorderedAccessViewUint(g_tfx_fg.scd_histogram.uav.get(), zero_u);
  if (g_tfx_fg.scd_prev.uav) g_ctx->ClearUnorderedAccessViewFloat(g_tfx_fg.scd_prev.uav.get(), zero_f);
  if (g_tfx_fg.scd_temp.uav) g_ctx->ClearUnorderedAccessViewUint(g_tfx_fg.scd_temp.uav.get(), zero_u);
  if (g_tfx_fg.scd_output.uav) g_ctx->ClearUnorderedAccessViewUint(g_tfx_fg.scd_output.uav.get(), zero_u);
}

bool ensure_tfx_depth_targets(u32 w, u32 h, DXGI_FORMAT tex_fmt, DXGI_FORMAT srv_fmt) {
  if (g_tfx_fg.prev_depth.tex && g_tfx_fg.curr_depth.tex &&
      g_tfx_fg.depth_w == w && g_tfx_fg.depth_h == h &&
      g_tfx_fg.depth_tex_fmt == tex_fmt && g_tfx_fg.depth_srv_fmt == srv_fmt) {
    return true;
  }
  g_tfx_fg.prev_depth.reset();
  g_tfx_fg.curr_depth.reset();
  g_tfx_fg.depth_w = 0;
  g_tfx_fg.depth_h = 0;
  g_tfx_fg.depth_tex_fmt = DXGI_FORMAT_UNKNOWN;
  g_tfx_fg.depth_srv_fmt = DXGI_FORMAT_UNKNOWN;
  g_tfx_fg.has_prev_depth = false;
  if (!create_fg_tex2d(w, h, tex_fmt, srv_fmt, DXGI_FORMAT_UNKNOWN, false, g_tfx_fg.prev_depth) ||
      !create_fg_tex2d(w, h, tex_fmt, srv_fmt, DXGI_FORMAT_UNKNOWN, false, g_tfx_fg.curr_depth)) {
    g_tfx_fg.prev_depth.reset();
    g_tfx_fg.curr_depth.reset();
    return false;
  }
  g_tfx_fg.depth_w = w;
  g_tfx_fg.depth_h = h;
  g_tfx_fg.depth_tex_fmt = tex_fmt;
  g_tfx_fg.depth_srv_fmt = srv_fmt;
  return true;
}

bool ensure_tfx_pre_hud_targets(u32 w, u32 h, DXGI_FORMAT fmt) {
  if (g_tfx_fg.pre_hud_prev.tex && g_tfx_fg.pre_hud_curr.tex &&
      g_tfx_fg.pre_hud_w == w && g_tfx_fg.pre_hud_h == h &&
      g_tfx_fg.pre_hud_fmt == fmt) {
    return true;
  }
  g_tfx_fg.pre_hud_prev.reset();
  g_tfx_fg.pre_hud_curr.reset();
  g_tfx_fg.pre_hud_w = 0;
  g_tfx_fg.pre_hud_h = 0;
  g_tfx_fg.pre_hud_fmt = DXGI_FORMAT_UNKNOWN;
  g_tfx_fg.has_prev_pre_hud = false;
  g_tfx_fg.has_curr_pre_hud = false;
  const DXGI_FORMAT srv_fmt = srv_format_for(fmt);
  if (!create_fg_tex2d(w, h, fmt, srv_fmt, DXGI_FORMAT_UNKNOWN, false, g_tfx_fg.pre_hud_prev) ||
      !create_fg_tex2d(w, h, fmt, srv_fmt, DXGI_FORMAT_UNKNOWN, false, g_tfx_fg.pre_hud_curr)) {
    g_tfx_fg.pre_hud_prev.reset();
    g_tfx_fg.pre_hud_curr.reset();
    return false;
  }
  g_tfx_fg.pre_hud_w = w;
  g_tfx_fg.pre_hud_h = h;
  g_tfx_fg.pre_hud_fmt = fmt;
  return true;
}

bool extract_tfx_depth_texture(const trt_tfx_present_desc* desc,
                               winrt::com_ptr<ID3D11Texture2D>& out_tex,
                               UINT& out_subresource, u32& out_mip) {
  out_tex = nullptr;
  out_subresource = 0;
  out_mip = 0;
  if (!desc || !desc->depth_enabled || !desc->depth_resource) return false;
  auto* unk = static_cast<IUnknown*>(desc->depth_resource);
  if (desc->depth_is_dsv) {
    winrt::com_ptr<ID3D11DepthStencilView> dsv;
    if (FAILED(unk->QueryInterface(__uuidof(ID3D11DepthStencilView), dsv.put_void())) || !dsv) {
      return false;
    }
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
    dsv->GetDesc(&dsvd);
    winrt::com_ptr<ID3D11Resource> res;
    dsv->GetResource(res.put());
    if (!res) return false;
    out_tex = res.try_as<ID3D11Texture2D>();
    if (!out_tex) return false;
    D3D11_TEXTURE2D_DESC dtd{};
    out_tex->GetDesc(&dtd);
    if (dsvd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D) {
      out_mip = dsvd.Texture2D.MipSlice;
      out_subresource = D3D11CalcSubresource(dsvd.Texture2D.MipSlice, 0u, dtd.MipLevels);
    } else if (dsvd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) {
      out_mip = dsvd.Texture2DArray.MipSlice;
      out_subresource = D3D11CalcSubresource(dsvd.Texture2DArray.MipSlice,
                                            dsvd.Texture2DArray.FirstArraySlice,
                                            dtd.MipLevels);
    } else {
      out_tex = nullptr;
      return false;
    }
    return true;
  }
  return SUCCEEDED(unk->QueryInterface(__uuidof(ID3D11Texture2D), out_tex.put_void())) && out_tex != nullptr;
}

bool capture_tfx_depth_into(const trt_tfx_present_desc* desc, bool into_prev) {
  winrt::com_ptr<ID3D11Texture2D> guest_depth;
  UINT sub = 0;
  u32 mip = 0;
  if (!extract_tfx_depth_texture(desc, guest_depth, sub, mip)) return false;
  D3D11_TEXTURE2D_DESC dtd{};
  guest_depth->GetDesc(&dtd);
  const u32 mip_w = std::max(1u, dtd.Width >> mip);
  const u32 mip_h = std::max(1u, dtd.Height >> mip);
  u32 copy_tex_fmt = 0u, copy_srv_fmt = 0u;
  if (!trt_tfx_depth_copy_and_srv_formats(static_cast<u32>(dtd.Format), &copy_tex_fmt, &copy_srv_fmt) &&
      !trt_tfx_depth_copy_and_srv_formats(desc->depth_format, &copy_tex_fmt, &copy_srv_fmt)) {
    if (!g_tfx_fg.logged_depth_unsupported) {
      g_tfx_fg.logged_depth_unsupported = true;
      char line[160];
      snprintf(line, sizeof(line),
               "tfx: unsupported depth format=%u (%ux%u) -> flow-only disocclusion",
               static_cast<unsigned>(dtd.Format), mip_w, mip_h);
      longan::log_line(line);
    }
    return false;
  }
  if (dtd.SampleDesc.Count > 1u || !mip_w || !mip_h) {
    if (!g_tfx_fg.logged_depth_unsupported) {
      g_tfx_fg.logged_depth_unsupported = true;
      char line[160];
      snprintf(line, sizeof(line),
               "tfx: MSAA/empty depth (%ux%u samples=%u) -> flow-only disocclusion",
               mip_w, mip_h, dtd.SampleDesc.Count);
      longan::log_line(line);
    }
    return false;
  }
  if (!ensure_tfx_depth_targets(mip_w, mip_h,
                                static_cast<DXGI_FORMAT>(copy_tex_fmt),
                                static_cast<DXGI_FORMAT>(copy_srv_fmt))) {
    return false;
  }
  ID3D11Texture2D* dst = into_prev ? g_tfx_fg.prev_depth.tex.get() : g_tfx_fg.curr_depth.tex.get();
  g_ctx->CopySubresourceRegion(dst, 0u, 0u, 0u, 0u, guest_depth.get(), sub, nullptr);
  return true;
}

bool ensure_tfx_fg_targets(u32 w, u32 h, DXGI_FORMAT fmt, bool is_fp16, bool is_srgb) {
  if (g_tfx_fg.prev_real.tex && g_tfx_fg.w == w && g_tfx_fg.h == h && g_tfx_fg.fmt == fmt)
    return true;
  // Preserve pre_hud snapshots captured during frame 0 prior to target init
  // when dimensions and format match.
  tfx_fg_tex saved_pre_hud_prev = std::move(g_tfx_fg.pre_hud_prev);
  tfx_fg_tex saved_pre_hud_curr = std::move(g_tfx_fg.pre_hud_curr);
  const u32 saved_ph_w = g_tfx_fg.pre_hud_w;
  const u32 saved_ph_h = g_tfx_fg.pre_hud_h;
  const DXGI_FORMAT saved_ph_fmt = g_tfx_fg.pre_hud_fmt;
  const bool saved_has_prev_ph = g_tfx_fg.has_prev_pre_hud;
  const bool saved_has_curr_ph = g_tfx_fg.has_curr_pre_hud;
  release_tfx_fg_targets();
  if (saved_ph_w == w && saved_ph_h == h && saved_ph_fmt == fmt &&
      saved_pre_hud_prev.tex && saved_pre_hud_curr.tex) {
    g_tfx_fg.pre_hud_prev = std::move(saved_pre_hud_prev);
    g_tfx_fg.pre_hud_curr = std::move(saved_pre_hud_curr);
    g_tfx_fg.pre_hud_w = saved_ph_w;
    g_tfx_fg.pre_hud_h = saved_ph_h;
    g_tfx_fg.pre_hud_fmt = saved_ph_fmt;
    g_tfx_fg.has_prev_pre_hud = saved_has_prev_ph;
    g_tfx_fg.has_curr_pre_hud = saved_has_curr_ph;
  }

  const DXGI_FORMAT prev_srv_fmt = srv_format_for(fmt);
  const DXGI_FORMAT gen_tex_fmt = is_fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                          : (is_srgb ? DXGI_FORMAT_R8G8B8A8_TYPELESS : DXGI_FORMAT_R8G8B8A8_UNORM);
  const DXGI_FORMAT gen_srv_fmt = is_fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                          : (is_srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM);
  const DXGI_FORMAT gen_uav_fmt = is_fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;

  if (!create_fg_tex2d(w, h, fmt, prev_srv_fmt, fmt, false, g_tfx_fg.prev_real) ||
      !create_fg_tex2d(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                       DXGI_FORMAT_R16G16B16A16_FLOAT, true, g_tfx_fg.fi_raw) ||
      !create_fg_tex2d(w, h, gen_tex_fmt, gen_srv_fmt, gen_uav_fmt, true, g_tfx_fg.gen_tex)) {
    release_tfx_fg_targets();
    return false;
  }

  const u32 levels = trt_tfx_fg_pyramid_levels(w, h);
  const u32 of_w = (w + 7u) / 8u;
  const u32 of_h = (h + 7u) / 8u;
  for (u32 l = 0; l < levels; ++l) {
    const u32 lw = trt_tfx_fg_level_dim(w, l);
    const u32 lh = trt_tfx_fg_level_dim(h, l);
    const u32 ow = trt_tfx_fg_level_dim(of_w, l);
    const u32 oh = trt_tfx_fg_level_dim(of_h, l);
    if (!create_fg_tex2d(lw, lh, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT, true, g_tfx_fg.luma[0][l]) ||
        !create_fg_tex2d(lw, lh, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT, true, g_tfx_fg.luma[1][l]) ||
        !create_fg_tex2d(ow, oh, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, true, g_tfx_fg.of_a[l]) ||
        !create_fg_tex2d(ow, oh, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, true, g_tfx_fg.of_b[l])) {
      release_tfx_fg_targets();
      return false;
    }
  }

  if (!create_fg_tex2d(2304u, 1u, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, true, g_tfx_fg.scd_histogram) ||
      !create_fg_tex2d(2304u, 1u, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, true, g_tfx_fg.scd_prev) ||
      !create_fg_tex2d(3u, 1u, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, true, g_tfx_fg.scd_temp) ||
      !create_fg_tex2d(3u, 1u, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, true, g_tfx_fg.scd_output) ||
      !create_fg_tex2d(of_w, of_h, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, true, g_tfx_fg.of_mv_x) ||
      !create_fg_tex2d(of_w, of_h, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, true, g_tfx_fg.of_mv_y)) {
    release_tfx_fg_targets();
    return false;
  }
  {
    D3D11_TEXTURE2D_DESC stgd{};
    stgd.Width = of_w;
    stgd.Height = of_h;
    stgd.MipLevels = 1;
    stgd.ArraySize = 1;
    stgd.Format = DXGI_FORMAT_R32_UINT;
    stgd.SampleDesc.Count = 1;
    stgd.Usage = D3D11_USAGE_STAGING;
    stgd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(g_device->CreateTexture2D(&stgd, nullptr, g_tfx_fg.of_staging.put()))) {
      release_tfx_fg_targets();
      return false;
    }
  }

  const u32 pyr_w = w / 2u ? w / 2u : 1u;
  const u32 pyr_h = h / 2u ? h / 2u : 1u;
  u32 max_mips = 1u;
  for (u32 mw = pyr_w, mh = pyr_h; max_mips < kTfxFgInpaintMips && (mw > 1u || mh > 1u); ++max_mips) {
    mw = mw > 1u ? mw / 2u : 1u;
    mh = mh > 1u ? mh / 2u : 1u;
  }
  D3D11_TEXTURE2D_DESC ptd{};
  ptd.Width = pyr_w;
  ptd.Height = pyr_h;
  ptd.MipLevels = max_mips;
  ptd.ArraySize = 1;
  ptd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  ptd.SampleDesc.Count = 1;
  ptd.Usage = D3D11_USAGE_DEFAULT;
  ptd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
  if (FAILED(g_device->CreateTexture2D(&ptd, nullptr, g_tfx_fg.inpaint_pyr_tex.put()))) {
    release_tfx_fg_targets();
    return false;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC psrv{};
  psrv.Format = ptd.Format;
  psrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  psrv.Texture2D.MipLevels = max_mips;
  if (FAILED(g_device->CreateShaderResourceView(g_tfx_fg.inpaint_pyr_tex.get(), &psrv,
                                                g_tfx_fg.inpaint_pyr_srv.put()))) {
    release_tfx_fg_targets();
    return false;
  }
  for (u32 m = 0; m < max_mips; ++m) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC puav{};
    puav.Format = ptd.Format;
    puav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    puav.Texture2D.MipSlice = m;
    if (FAILED(g_device->CreateUnorderedAccessView(g_tfx_fg.inpaint_pyr_tex.get(), &puav,
                                                   g_tfx_fg.inpaint_pyr_uav[m].put()))) {
      release_tfx_fg_targets();
      return false;
    }
  }

  g_tfx_fg.w = w;
  g_tfx_fg.h = h;
  g_tfx_fg.levels = levels;
  g_tfx_fg.inpaint_mips = max_mips;
  g_tfx_fg.fmt = fmt;
  g_tfx_fg.curr_luma_slot = 0;
  g_tfx_fg.frame_idx = 0;
  g_tfx_fg.has_prev = false;
  g_tfx_fg.logged_active = false;
  fg_clear_scd();
  return true;
}

bool tfx_fg_prepare_luma_and_scd(ID3D11ShaderResourceView* color_srv, int slot,
                                 u32 w, u32 h, u32 levels, u32 frame_idx) {
  trt_tfx_fg_cb_of cb_of{};
  cb_of.width = static_cast<i32>(w);
  cb_of.height = static_cast<i32>(h);
  cb_of.pyramid_level = 0;
  cb_of.pyramid_level_count = levels;
  cb_of.frame_index = frame_idx;
  cb_of.transfer_function = 0;
  cb_of.min_luminance = 0.0f;
  cb_of.max_luminance = 1.0f;
  if (!fg_write_cb(g_tfx_fg.cb_of.get(), cb_of)) return false;

  const u32 wg_x = (w + 63u) / 64u;
  const u32 wg_y = (h + 63u) / 64u;
  trt_tfx_fg_cb_of_spd cb_spd{};
  cb_spd.mips = levels > 1u ? (levels - 1u) : 1u;
  cb_spd.num_work_groups = wg_x * wg_y;
  cb_spd.num_wg_of_pyr = cb_spd.num_work_groups;
  if (!fg_write_cb(g_tfx_fg.cb_of_spd.get(), cb_spd)) return false;

  ID3D11Buffer* cbs[2] = {g_tfx_fg.cb_of.get(), g_tfx_fg.cb_of_spd.get()};
  g_ctx->CSSetConstantBuffers(0, 2, cbs);

  // 1. PrepareLuma
  fg_unbind_cs();
  g_ctx->CSSetShader(g_tfx_fg.cs_prepare_luma.get(), nullptr, 0);
  g_ctx->CSSetShaderResources(0, 1, &color_srv);
  ID3D11UnorderedAccessView* luma0_uav = g_tfx_fg.luma[slot][0].uav.get();
  g_ctx->CSSetUnorderedAccessViews(0, 1, &luma0_uav, nullptr);
  g_ctx->Dispatch((w + 31u) / 32u, (h + 31u) / 32u, 1u);

  // 2. LumaPyramid (SPD)
  fg_unbind_cs();
  g_ctx->CSSetShader(g_tfx_fg.cs_luma_pyramid.get(), nullptr, 0);
  ID3D11ShaderResourceView* luma0_srv = g_tfx_fg.luma[slot][0].srv.get();
  g_ctx->CSSetShaderResources(0, 1, &luma0_srv);
  ID3D11UnorderedAccessView* pyr_uavs[6] = {};
  for (u32 l = 1; l < levels && l - 1 < 6u; ++l) {
    pyr_uavs[l - 1] = g_tfx_fg.luma[slot][l].uav.get();
  }
  g_ctx->CSSetUnorderedAccessViews(0, 6, pyr_uavs, nullptr);
  g_ctx->Dispatch(wg_x, wg_y, 1u);

  // 3. SCD Histogram
  fg_unbind_cs();
  g_ctx->CSSetShader(g_tfx_fg.cs_scd_histogram.get(), nullptr, 0);
  g_ctx->CSSetShaderResources(0, 1, &luma0_srv);
  ID3D11UnorderedAccessView* hist_uav = g_tfx_fg.scd_histogram.uav.get();
  g_ctx->CSSetUnorderedAccessViews(0, 1, &hist_uav, nullptr);
  const u32 div_x = (w / 3u) ? (w / 3u) : 1u;
  g_ctx->Dispatch((div_x + 127u) / 128u, 16u, 9u);

  // 4. SCD Divergence
  fg_unbind_cs();
  g_ctx->CSSetShader(g_tfx_fg.cs_scd_divergence.get(), nullptr, 0);
  ID3D11UnorderedAccessView* scd_uavs[4] = {
      g_tfx_fg.scd_histogram.uav.get(),
      g_tfx_fg.scd_prev.uav.get(),
      g_tfx_fg.scd_temp.uav.get(),
      g_tfx_fg.scd_output.uav.get(),
  };
  g_ctx->CSSetUnorderedAccessViews(0, 4, scd_uavs, nullptr);
  g_ctx->Dispatch(9u, 3u, 1u);
  fg_unbind_cs();
  return true;
}

bool tfx_fg_run_interpolation(ID3D11ShaderResourceView* of_prev_srv,
                              ID3D11ShaderResourceView* of_curr_srv,
                              ID3D11ShaderResourceView* real_prev_srv,
                              ID3D11ShaderResourceView* real_curr_srv,
                              ID3D11ShaderResourceView* hud_mask_srv,
                              int curr_slot, int prev_slot, u32 w, u32 h,
                              u32 levels, u32 frame_idx, bool output_srgb_encode,
                              bool depth_enabled, bool depth_inverted,
                              const trt_tfx_fg_cb_fi_hud& cb_hud,
                              bool camera_enabled, const trt_tfx_rect* hud_rects,
                              u32 hud_rect_count, trt_tfx_camera_result* out_cam) {
  if (!tfx_fg_prepare_luma_and_scd(of_curr_srv, curr_slot, w, h, levels, frame_idx))
    return false;

  const u32 of_w = (w + 7u) / 8u;
  const u32 of_h = (h + 7u) / 8u;

  // 5-7. Coarse-to-fine Optical Flow pyramid
  for (int l = static_cast<int>(levels) - 1; l >= 0; --l) {
    const u32 ul = static_cast<u32>(l);
    const u32 low = trt_tfx_fg_level_dim(of_w, ul);
    const u32 loh = trt_tfx_fg_level_dim(of_h, ul);

    trt_tfx_fg_cb_of cb_of{};
    cb_of.width = static_cast<i32>(w);
    cb_of.height = static_cast<i32>(h);
    cb_of.pyramid_level = ul;
    cb_of.pyramid_level_count = levels;
    cb_of.frame_index = frame_idx;
    if (!fg_write_cb(g_tfx_fg.cb_of.get(), cb_of)) return false;
    ID3D11Buffer* cbs[1] = {g_tfx_fg.cb_of.get()};
    g_ctx->CSSetConstantBuffers(0, 1, cbs);

    // ComputeOpticalFlow
    fg_unbind_cs();
    g_ctx->CSSetShader(g_tfx_fg.cs_compute_of.get(), nullptr, 0);
    ID3D11ShaderResourceView* comp_srvs[4] = {
        g_tfx_fg.luma[curr_slot][ul].srv.get(),
        g_tfx_fg.luma[prev_slot][ul].srv.get(),
        nullptr,
        nullptr,
    };
    ID3D11UnorderedAccessView* comp_uavs[2] = {
        g_tfx_fg.of_a[ul].uav.get(),
        g_tfx_fg.scd_output.uav.get(),
    };
    g_ctx->CSSetShaderResources(0, 4, comp_srvs);
    g_ctx->CSSetUnorderedAccessViews(0, 2, comp_uavs, nullptr);
    g_ctx->Dispatch((low + 1u) / 2u, (loh + 1u) / 2u, 1u);

    // FilterOpticalFlow (of_a[l] -> of_b[l])
    fg_unbind_cs();
    g_ctx->CSSetShader(g_tfx_fg.cs_filter_of.get(), nullptr, 0);
    ID3D11ShaderResourceView* filt_srvs[4] = {
        nullptr, nullptr, nullptr, g_tfx_fg.of_a[ul].srv.get(),
    };
    ID3D11UnorderedAccessView* filt_uavs[2] = {
        g_tfx_fg.of_b[ul].uav.get(),
        g_tfx_fg.scd_output.uav.get(),
    };
    g_ctx->CSSetShaderResources(0, 4, filt_srvs);
    g_ctx->CSSetUnorderedAccessViews(0, 2, filt_uavs, nullptr);
    g_ctx->Dispatch((low + 15u) / 16u, (loh + 3u) / 4u, 1u);

    // ScaleOpticalFlowAdvanced (of_b[l] -> of_a[l - 1], using level l luma/OF coords)
    if (l > 0) {
      const u32 next_ow = trt_tfx_fg_level_dim(of_w, ul - 1u);
      const u32 next_oh = trt_tfx_fg_level_dim(of_h, ul - 1u);
      fg_unbind_cs();
      g_ctx->CSSetShader(g_tfx_fg.cs_scale_of.get(), nullptr, 0);
      ID3D11ShaderResourceView* scale_srvs[4] = {
          g_tfx_fg.luma[curr_slot][ul].srv.get(),
          g_tfx_fg.luma[prev_slot][ul].srv.get(),
          g_tfx_fg.of_b[ul].srv.get(),
          nullptr,
      };
      ID3D11UnorderedAccessView* scale_uavs[2] = {
          g_tfx_fg.of_a[ul - 1u].uav.get(),
          g_tfx_fg.scd_output.uav.get(),
      };
      g_ctx->CSSetShaderResources(0, 4, scale_srvs);
      g_ctx->CSSetUnorderedAccessViews(0, 2, scale_uavs, nullptr);
      g_ctx->Dispatch((next_ow + 3u) / 4u, (next_oh + 3u) / 4u, 1u);
    }
  }

  // Derive dominant global camera motion in bridge from level-0 optical flow.
  trt_tfx_camera_result cam_res{};
  if (camera_enabled && g_tfx_fg.of_staging && g_tfx_fg.of_b[0].tex) {
    g_ctx->CopyResource(g_tfx_fg.of_staging.get(), g_tfx_fg.of_b[0].tex.get());
    D3D11_MAPPED_SUBRESOURCE of_map{};
    if (SUCCEEDED(g_ctx->Map(g_tfx_fg.of_staging.get(), 0u, D3D11_MAP_READ, 0u, &of_map)) &&
        of_map.pData) {
      trt_gpu_derive_tfx_camera_from_of(
          static_cast<const u32*>(of_map.pData), of_w, of_h, w, h, of_map.RowPitch,
          hud_rects, hud_rect_count, 0, 0, &cam_res);
      g_ctx->Unmap(g_tfx_fg.of_staging.get(), 0u);
    } else {
      trt_gpu_derive_tfx_camera_from_of(
          nullptr, of_w, of_h, w, h, 0u, hud_rects, hud_rect_count, 0, 0, &cam_res);
    }
  } else {
    trt_gpu_derive_tfx_camera_from_of(
        nullptr, of_w, of_h, w, h, 0u, hud_rects, hud_rect_count,
        camera_enabled ? 0 : 1, 0, &cam_res);
  }
  if (out_cam) *out_cam = cam_res;

  // Frame Interpolation constants
  const trt_tfx_fg_cb_fi cb_fi = trt_tfx_fg_fill_cb_fi(
      w, h, frame_idx, false, 0u, output_srgb_encode,
      depth_enabled, depth_inverted, cb_hud.hud_enabled != 0u,
      cam_res.active != 0u, cam_res.mv_uv_x, cam_res.mv_uv_y);
  if (!fg_write_cb(g_tfx_fg.cb_fi.get(), cb_fi)) return false;
  const u32 fi_wg_x = (w + 63u) / 64u;
  const u32 fi_wg_y = (h + 63u) / 64u;
  trt_tfx_fg_cb_fi_spd cb_fi_spd{g_tfx_fg.inpaint_mips, fi_wg_x * fi_wg_y, 0u, 0u};
  if (!fg_write_cb(g_tfx_fg.cb_fi_spd.get(), cb_fi_spd)) return false;
  if (!fg_write_cb(g_tfx_fg.cb_fi_hud.get(), cb_hud)) return false;

  ID3D11Buffer* fi_cbs[3] = {g_tfx_fg.cb_fi.get(), g_tfx_fg.cb_fi_spd.get(), g_tfx_fg.cb_fi_hud.get()};
  g_ctx->CSSetConstantBuffers(0, 3, fi_cbs);
  ID3D11SamplerState* samp = g_tfx_fg.linear_clamp.get();
  g_ctx->CSSetSamplers(0, 1, &samp);

  // 8. Clear & build Optical Flow Vector Field
  fg_unbind_cs();
  const UINT zero_u[4] = {0, 0, 0, 0};
  g_ctx->ClearUnorderedAccessViewUint(g_tfx_fg.of_mv_x.uav.get(), zero_u);
  g_ctx->ClearUnorderedAccessViewUint(g_tfx_fg.of_mv_y.uav.get(), zero_u);
  g_ctx->CSSetShader(g_tfx_fg.cs_of_vector_field.get(), nullptr, 0);
  ID3D11ShaderResourceView* vf_srvs[11] = {
      of_prev_srv, of_curr_srv, g_tfx_fg.of_b[0].srv.get(),
      nullptr, nullptr, nullptr, nullptr, g_tfx_fg.scd_output.srv.get(),
      nullptr, nullptr, nullptr,
  };
  ID3D11UnorderedAccessView* vf_uavs[2] = {
      g_tfx_fg.of_mv_x.uav.get(), g_tfx_fg.of_mv_y.uav.get(),
  };
  g_ctx->CSSetShaderResources(0, 11, vf_srvs);
  g_ctx->CSSetUnorderedAccessViews(0, 2, vf_uavs, nullptr);
  g_ctx->Dispatch((of_w + 7u) / 8u, (of_h + 7u) / 8u, 1u);

  // 9. Frame Interpolation (prev_real + curr [+ depth] -> fi_raw)
  fg_unbind_cs();
  g_ctx->CSSetShader(g_tfx_fg.cs_frame_interp.get(), nullptr, 0);
  ID3D11ShaderResourceView* fi_srvs[11] = {
      of_prev_srv, of_curr_srv, g_tfx_fg.of_b[0].srv.get(),
      g_tfx_fg.of_mv_x.srv.get(), g_tfx_fg.of_mv_y.srv.get(), nullptr, nullptr,
      g_tfx_fg.scd_output.srv.get(),
      depth_enabled ? g_tfx_fg.prev_depth.srv.get() : nullptr,
      depth_enabled ? g_tfx_fg.curr_depth.srv.get() : nullptr,
      nullptr,
  };
  ID3D11UnorderedAccessView* fi_uav = g_tfx_fg.fi_raw.uav.get();
  g_ctx->CSSetShaderResources(0, 11, fi_srvs);
  g_ctx->CSSetUnorderedAccessViews(0, 1, &fi_uav, nullptr);
  g_ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

  // 10. Inpainting Pyramid (fi_raw -> inpaint_pyr mips)
  fg_unbind_cs();
  g_ctx->CSSetShader(g_tfx_fg.cs_inpaint_pyr.get(), nullptr, 0);
  ID3D11ShaderResourceView* pyr_srvs[11] = {
      nullptr, nullptr, nullptr, nullptr, nullptr, g_tfx_fg.fi_raw.srv.get(),
      nullptr, nullptr, nullptr, nullptr, nullptr,
  };
  ID3D11UnorderedAccessView* ip_uavs[6] = {};
  for (u32 m = 0; m < g_tfx_fg.inpaint_mips && m < kTfxFgInpaintMips; ++m) {
    ip_uavs[m] = g_tfx_fg.inpaint_pyr_uav[m].get();
  }
  g_ctx->CSSetShaderResources(0, 11, pyr_srvs);
  g_ctx->CSSetUnorderedAccessViews(0, 6, ip_uavs, nullptr);
  g_ctx->Dispatch(fi_wg_x, fi_wg_y, 1u);

  // 11. Inpainting + HUD composite (fi_raw + inpaint_pyr [+ HUD nearest] -> gen_tex)
  fg_unbind_cs();
  g_ctx->CSSetShader(g_tfx_fg.cs_inpainting.get(), nullptr, 0);
  ID3D11ShaderResourceView* inp_srvs[11] = {
      real_prev_srv, real_curr_srv, nullptr, nullptr, nullptr,
      g_tfx_fg.fi_raw.srv.get(), g_tfx_fg.inpaint_pyr_srv.get(), nullptr,
      nullptr, nullptr, hud_mask_srv,
  };
  ID3D11UnorderedAccessView* gen_uav = g_tfx_fg.gen_tex.uav.get();
  g_ctx->CSSetShaderResources(0, 11, inp_srvs);
  g_ctx->CSSetUnorderedAccessViews(0, 1, &gen_uav, nullptr);
  g_ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
  fg_unbind_cs();
  g_ctx->CSSetShader(nullptr, nullptr, 0);
  return true;
}

}  // namespace

void release_tfx_fg_targets() {
  g_tfx_fg.prev_real.reset();
  g_tfx_fg.fi_raw.reset();
  g_tfx_fg.gen_tex.reset();
  g_tfx_fg.prev_depth.reset();
  g_tfx_fg.curr_depth.reset();
  g_tfx_fg.pre_hud_prev.reset();
  g_tfx_fg.pre_hud_curr.reset();
  for (u32 s = 0; s < 2; ++s) {
    for (u32 l = 0; l < kTfxFgMaxLevels; ++l) g_tfx_fg.luma[s][l].reset();
  }
  for (u32 l = 0; l < kTfxFgMaxLevels; ++l) {
    g_tfx_fg.of_a[l].reset();
    g_tfx_fg.of_b[l].reset();
  }
  g_tfx_fg.scd_histogram.reset();
  g_tfx_fg.scd_prev.reset();
  g_tfx_fg.scd_temp.reset();
  g_tfx_fg.scd_output.reset();
  g_tfx_fg.of_mv_x.reset();
  g_tfx_fg.of_mv_y.reset();
  g_tfx_fg.of_staging = nullptr;
  for (u32 m = 0; m < kTfxFgInpaintMips; ++m) g_tfx_fg.inpaint_pyr_uav[m] = nullptr;
  g_tfx_fg.inpaint_pyr_srv = nullptr;
  g_tfx_fg.inpaint_pyr_tex = nullptr;
  g_tfx_fg.w = 0;
  g_tfx_fg.h = 0;
  g_tfx_fg.levels = 0;
  g_tfx_fg.inpaint_mips = 0;
  g_tfx_fg.fmt = DXGI_FORMAT_UNKNOWN;
  g_tfx_fg.depth_w = 0;
  g_tfx_fg.depth_h = 0;
  g_tfx_fg.depth_tex_fmt = DXGI_FORMAT_UNKNOWN;
  g_tfx_fg.depth_srv_fmt = DXGI_FORMAT_UNKNOWN;
  g_tfx_fg.has_prev_depth = false;
  g_tfx_fg.logged_depth_active = false;
  g_tfx_fg.logged_depth_unsupported = false;
  g_tfx_fg.pre_hud_w = 0;
  g_tfx_fg.pre_hud_h = 0;
  g_tfx_fg.pre_hud_fmt = DXGI_FORMAT_UNKNOWN;
  g_tfx_fg.has_prev_pre_hud = false;
  g_tfx_fg.has_curr_pre_hud = false;
  g_tfx_fg.has_prev = false;
  g_tfx_fg.frame_idx = 0;
  g_tfx_fg.logged_active = false;
  g_tfx_fg.logged_camera_active = false;
  reset_tfx_timing_ring();
}

void TRT_GUEST_ABI capture_tfx_pre_hud() {
  if (!g_swap || !g_ctx || !g_device) return;
  winrt::com_ptr<ID3D11Texture2D> back;
  if (FAILED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.put_void())) || !back) return;
  ID3D11Texture2D* present_source = nullptr;
  u32 sample_count = 1u;
  resolve_guest_present_source(back.get(), present_source, sample_count);
  if (!present_source) return;
  D3D11_TEXTURE2D_DESC sd{};
  present_source->GetDesc(&sd);
  if (!sd.Width || !sd.Height) return;

  ID3D11Texture2D* copy_src = present_source;
  winrt::com_ptr<ID3D11RenderTargetView> cur_rtv;
  winrt::com_ptr<ID3D11Texture2D> rtv_tex;
  g_ctx->OMGetRenderTargets(1, cur_rtv.put(), nullptr);
  if (cur_rtv) {
    winrt::com_ptr<ID3D11Resource> res;
    cur_rtv->GetResource(res.put());
    rtv_tex = res.try_as<ID3D11Texture2D>();
    if (rtv_tex && rtv_tex.get() != g_guest_backbuffer.get() && rtv_tex.get() != back.get()) {
      D3D11_TEXTURE2D_DESC rtd{};
      rtv_tex->GetDesc(&rtd);
      if (rtd.Width == sd.Width && rtd.Height == sd.Height &&
          rtd.ArraySize == 1u && rtd.SampleDesc.Count == 1u &&
          formats_copy_compatible(rtd.Format, sd.Format)) {
        copy_src = rtv_tex.get();
      }
    }
  }
  if (!ensure_tfx_pre_hud_targets(sd.Width, sd.Height, sd.Format)) return;
  g_ctx->CopyResource(g_tfx_fg.pre_hud_curr.tex.get(), copy_src);
  g_tfx_fg.has_curr_pre_hud = true;
}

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
  // The first guest frame is the launch loader's success: the game has the
  // screen. Idempotent, so every later present is a cheap load. Presentation
  // only -- nothing about the launch waits for it.
  longan::launch_stage_complete();
  end_guest_draw_sample();
  winrt::com_ptr<ID3D11Texture2D> back;
  if (SUCCEEDED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.put_void()))) {
    ID3D11Texture2D* present_source = nullptr;
    u32 sample_count = 1u;
    resolve_guest_present_source(back.get(), present_source, sample_count);
    if (g_guest_backbuffer) {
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

int TRT_GUEST_ABI upscale_d3d11_present(const trt_tfx_present_desc* desc) {
  if (!desc || !g_swap || !g_ctx || !g_device) return (int)E_FAIL;
  if (!ensure_d3d11_tfx_pipe()) return (int)E_FAIL;
  end_guest_draw_sample();

  winrt::com_ptr<ID3D11Texture2D> back;
  if (FAILED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.put_void()))) {
    draw_guest_pointer();
    begin_guest_draw_sample();
    return (int)E_FAIL;
  }

  ID3D11Texture2D* present_source = nullptr;
  u32 sample_count = 1u;
  resolve_guest_present_source(back.get(), present_source, sample_count);

  D3D11_TEXTURE2D_DESC sd{}, dd{};
  present_source->GetDesc(&sd);
  back->GetDesc(&dd);

  trt_tfx_pass_plan eff{};
  if (sd.Width == desc->src_width && sd.Height == desc->src_height &&
      dd.Width == desc->dst_width && dd.Height == desc->dst_height) {
    eff.pass = static_cast<int>(desc->mode);
    eff.src_width = desc->src_width;
    eff.src_height = desc->src_height;
    eff.dst_width = desc->dst_width;
    eff.dst_height = desc->dst_height;
    eff.integer_scale = desc->integer_scale;
    eff.viewport_x = desc->viewport_x;
    eff.viewport_y = desc->viewport_y;
    eff.viewport_width = desc->viewport_width;
    eff.viewport_height = desc->viewport_height;
    memcpy(eff.easu_const0, desc->easu_const0, sizeof(eff.easu_const0));
    memcpy(eff.easu_const1, desc->easu_const1, sizeof(eff.easu_const1));
    memcpy(eff.easu_const2, desc->easu_const2, sizeof(eff.easu_const2));
    memcpy(eff.easu_const3, desc->easu_const3, sizeof(eff.easu_const3));
    memcpy(eff.rcas_const0, desc->rcas_const0, sizeof(eff.rcas_const0));
  } else {
    trt_tfx_config live_cfg{};
    live_cfg.enabled = true;
    live_cfg.mode = static_cast<int>(desc->requested_mode);
    live_cfg.internal_width = sd.Width;
    live_cfg.internal_height = sd.Height;
    live_cfg.sharpness = static_cast<int>(desc->sharpness);
    eff = trt_tfx_select_pass(live_cfg, sd.Width, sd.Height, dd.Width, dd.Height);
  }
  if (eff.pass == TRT_TFX_PASS_NONE) {
    draw_guest_pointer();
    begin_guest_draw_sample();
    return (int)E_FAIL;
  }

  const bool is_fp16 = (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                        sd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
  const bool is_srgb = (sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                        sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
  const u32 src_color_mode = is_fp16 ? 2u : (is_srgb ? 1u : 0u);
  const u32 bpp = is_fp16 ? 8u : 4u;
  const bool src_has_srv = (sd.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;

  ID3D11Texture2D* sample_tex = present_source;
  winrt::com_ptr<ID3D11ShaderResourceView> src_srv;
  winrt::com_ptr<ID3D11RenderTargetView> back_rtv;
  if (!ensure_srv_for_texture(present_source, sd, sample_tex, src_srv) ||
      FAILED(g_device->CreateRenderTargetView(back.get(), nullptr, back_rtv.put()))) {
    draw_guest_pointer();
    begin_guest_draw_sample();
    return (int)E_FAIL;
  }

  if (eff.pass == TRT_TFX_PASS_EASU_RCAS) {
    const DXGI_FORMAT inter_fmt =
        is_fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : sanitize_flip_fmt(dd.Format);
    if (!ensure_tfx_easu_target(dd.Width, dd.Height, inter_fmt)) {
      draw_guest_pointer();
      begin_guest_draw_sample();
      return (int)E_FAIL;
    }
  } else {
    release_tfx_easu_target();
  }

  const bool fg_requested = (desc->frame_gen_stage != TRT_TFX_FG_STAGE_OFF);
  bool fg_pipe_ok = true;
  if (fg_requested) {
    fg_pipe_ok = ensure_d3d11_tfx_fg_pipe();
    if (!fg_pipe_ok) {
      // FG unavailable (shader compile failed — compile_tfx_cs already
      // logged the full diagnostic). An FG failure must never fail the
      // present: INTERPOLATE has no generated frame to emit (S_FALSE =
      // skip it cleanly); COMMIT_REAL degrades to upscale-only below.
      if (trt_tfx_fg_pipe_failure_action(desc->frame_gen_stage) ==
          TRT_TFX_FG_PIPE_FAIL_SKIP_GENERATED) {
        draw_guest_pointer();
        begin_guest_draw_sample();
        return (int)S_FALSE;
      }
      if (!g_tfx_fg.logged_pipe_fallback) {
        g_tfx_fg.logged_pipe_fallback = true;
        longan::log_line("tfx: FG pipe unavailable, degrading to upscale-only");
      }
    }
  }

  const auto tfx_wall_start = std::chrono::steady_clock::now();
  tfx_timing_slot* timing_slot = nullptr;
  close_guest_gpu_timing_sample();
  poll_tfx_timing_ring();

  const auto budget = trt_tfx_estimate_memory(
      eff.pass, sd.Width, sd.Height, dd.Width, dd.Height, bpp, src_has_srv,
      sample_count, fg_requested,
      fg_requested && desc->depth_enabled != 0u,
      fg_requested && desc->hud_enabled != 0u);
  trt_gpu_set_tfx_allocated_bytes(budget.total_bytes);

  winrt::com_ptr<ID3DDeviceContextState> guest_state;
  g_ctx->SwapDeviceContextState(g_blit_pipe.state.get(), guest_state.put());
  if (sample_tex != present_source) g_ctx->CopyResource(sample_tex, present_source);

  ID3D11ShaderResourceView* upscale_srv = src_srv.get();
  if (fg_requested && fg_pipe_ok) {
    if (!ensure_tfx_fg_targets(sd.Width, sd.Height, sd.Format, is_fp16, is_srgb)) {
      g_ctx->ClearState();
      g_ctx->SwapDeviceContextState(guest_state.get(), nullptr);
      draw_guest_pointer();
      begin_guest_draw_sample();
      return (int)E_FAIL;
    }
    const int curr_slot = g_tfx_fg.curr_luma_slot;
    const int prev_slot = 1 - curr_slot;
    if (desc->frame_gen_stage == TRT_TFX_FG_STAGE_INTERPOLATE) {
      if (!g_tfx_fg.has_prev) {
        g_ctx->ClearState();
        g_ctx->SwapDeviceContextState(guest_state.get(), nullptr);
        begin_guest_draw_sample();
        return (int)S_FALSE;
      }
      if (ensure_tfx_timing_ring()) {
        auto& cand = g_tfx_timing.slots[g_tfx_timing.cursor];
        if (!cand.pending) {
          timing_slot = &cand;
          g_ctx->Begin(timing_slot->disjoint.get());
          g_ctx->End(timing_slot->ts_begin.get());
        }
      }
      const bool curr_depth_ok =
          (desc->depth_enabled != 0u && desc->depth_resource != nullptr)
              ? capture_tfx_depth_into(desc, false)
              : false;
      const bool depth_active = curr_depth_ok && g_tfx_fg.has_prev_depth;
      const bool depth_inverted = (desc->depth_inverted != 0u);

      trt_tfx_fg_cb_fi_hud cb_hud{};
      ID3D11ShaderResourceView* hud_mask_srv = nullptr;
      const bool use_pre_hud_of =
          (desc->hud_enabled != 0u && desc->hud_pre_captured != 0u &&
           g_tfx_fg.has_prev_pre_hud && g_tfx_fg.has_curr_pre_hud &&
           g_tfx_fg.pre_hud_prev.srv && g_tfx_fg.pre_hud_curr.srv);
      ID3D11ShaderResourceView* of_prev_srv =
          use_pre_hud_of ? g_tfx_fg.pre_hud_prev.srv.get() : g_tfx_fg.prev_real.srv.get();
      ID3D11ShaderResourceView* of_curr_srv =
          use_pre_hud_of ? g_tfx_fg.pre_hud_curr.srv.get() : src_srv.get();

      if (desc->hud_enabled != 0u) {
        cb_hud.hud_enabled = 1u;
        cb_hud.hud_nearest = desc->hud_nearest ? 1u : 0u;
        const u32 rc = desc->hud_rect_count > TRT_TFX_MAX_HUD_RECTS
                           ? TRT_TFX_MAX_HUD_RECTS
                           : desc->hud_rect_count;
        cb_hud.hud_rect_count = rc;
        for (u32 r = 0u; r < rc; ++r) {
          cb_hud.hud_rects[r][0] = desc->hud_rects[r].x;
          cb_hud.hud_rects[r][1] = desc->hud_rects[r].y;
          cb_hud.hud_rects[r][2] = desc->hud_rects[r].width;
          cb_hud.hud_rects[r][3] = desc->hud_rects[r].height;
        }
        if (desc->hud_pre_captured != 0u) {
          if (cb_hud.hud_nearest == 0u && g_tfx_fg.has_curr_pre_hud && g_tfx_fg.pre_hud_curr.srv) {
            cb_hud.hud_use_mask_tex = 1u;
            hud_mask_srv = g_tfx_fg.pre_hud_curr.srv.get();
          } else if (cb_hud.hud_nearest == 1u && g_tfx_fg.has_prev_pre_hud && g_tfx_fg.pre_hud_prev.srv) {
            cb_hud.hud_use_mask_tex = 1u;
            hud_mask_srv = g_tfx_fg.pre_hud_prev.srv.get();
          }
        }
      }

      trt_tfx_camera_result cam_res{};
      const bool camera_req = (desc->camera_enabled != 0u);
      const trt_tfx_rect* cam_hud_rects = (desc->hud_enabled != 0u) ? desc->hud_rects : nullptr;
      const u32 cam_hud_count = (desc->hud_enabled != 0u) ? cb_hud.hud_rect_count : 0u;
      if (!tfx_fg_run_interpolation(of_prev_srv, of_curr_srv,
                                    g_tfx_fg.prev_real.srv.get(), src_srv.get(),
                                    hud_mask_srv,
                                    curr_slot, prev_slot,
                                    sd.Width, sd.Height, g_tfx_fg.levels,
                                    g_tfx_fg.frame_idx, is_srgb,
                                    depth_active, depth_inverted, cb_hud,
                                    camera_req, cam_hud_rects, cam_hud_count, &cam_res)) {
        if (timing_slot) {
          g_ctx->End(timing_slot->disjoint.get());
          timing_slot->pending = false;
        }
        g_ctx->ClearState();
        g_ctx->SwapDeviceContextState(guest_state.get(), nullptr);
        draw_guest_pointer();
        begin_guest_draw_sample();
        return (int)E_FAIL;
      }
      upscale_srv = g_tfx_fg.gen_tex.srv.get();
      if (cam_res.active != 0u && !g_tfx_fg.logged_camera_active) {
        g_tfx_fg.logged_camera_active = true;
        char cline[192];
        snprintf(cline, sizeof(cline),
                 "tfx: FG camera motion active (mv=(%.2f,%.2f)px inliers=%.0f%%)",
                 cam_res.mv_px_x, cam_res.mv_px_y, cam_res.inlier_ratio * 100.0f);
        longan::log_line(cline);
      }
      if (depth_active && !g_tfx_fg.logged_depth_active) {
        g_tfx_fg.logged_depth_active = true;
        char dline[192];
        snprintf(dline, sizeof(dline),
                 "tfx: FG depth disocclusion active (%ux%u fmt=%s z=%s)",
                 g_tfx_fg.depth_w, g_tfx_fg.depth_h,
                 trt_tfx_depth_format_name(desc->depth_format),
                 depth_inverted ? "reversed" : "standard");
        longan::log_line(dline);
      }
      if (!g_tfx_fg.logged_active) {
        g_tfx_fg.logged_active = true;
        char line[192];
        snprintf(line, sizeof(line),
                 "tfx: FSR 3.1 FG active (%ux%u, %u OF levels, fg_mem=%.1f MB)",
                 sd.Width, sd.Height, g_tfx_fg.levels,
                 static_cast<double>(budget.fg_total_bytes) / (1024.0 * 1024.0));
        longan::log_line(line);
      }
    } else {
      // TRT_TFX_FG_STAGE_COMMIT_REAL: seed warmup luma/SCD on frame 0, or promote
      // current frame's luma + pixel/depth/pre-HUD buffers to previous-frame history.
      const bool commit_pre_hud =
          (desc->hud_enabled != 0u && desc->hud_pre_captured != 0u &&
           g_tfx_fg.has_curr_pre_hud && g_tfx_fg.pre_hud_curr.srv &&
           g_tfx_fg.pre_hud_prev.tex);
      ID3D11ShaderResourceView* commit_luma_srv =
          commit_pre_hud ? g_tfx_fg.pre_hud_curr.srv.get() : src_srv.get();
      if (!g_tfx_fg.has_prev) {
        tfx_fg_prepare_luma_and_scd(commit_luma_srv, prev_slot, sd.Width, sd.Height,
                                    g_tfx_fg.levels, 0u);
        g_tfx_fg.curr_luma_slot = curr_slot;
      } else {
        g_tfx_fg.curr_luma_slot = prev_slot;
      }
      g_ctx->CopyResource(g_tfx_fg.prev_real.tex.get(), sample_tex);
      if (desc->depth_enabled != 0u && desc->depth_resource != nullptr) {
        if (g_tfx_fg.has_prev && g_tfx_fg.curr_depth.tex && g_tfx_fg.prev_depth.tex) {
          g_ctx->CopyResource(g_tfx_fg.prev_depth.tex.get(), g_tfx_fg.curr_depth.tex.get());
          g_tfx_fg.has_prev_depth = true;
        } else {
          g_tfx_fg.has_prev_depth = capture_tfx_depth_into(desc, true);
        }
      } else {
        g_tfx_fg.has_prev_depth = false;
      }
      if (commit_pre_hud) {
        g_ctx->CopyResource(g_tfx_fg.pre_hud_prev.tex.get(), g_tfx_fg.pre_hud_curr.tex.get());
        g_tfx_fg.has_prev_pre_hud = true;
      } else {
        g_tfx_fg.has_prev_pre_hud = false;
      }
      g_tfx_fg.has_curr_pre_hud = false;
      g_tfx_fg.has_prev = true;
      ++g_tfx_fg.frame_idx;
    }
  }

  bool ok = true;
  if (eff.pass == TRT_TFX_PASS_EASU_RCAS) {
    tfx_cbuffer_data easu_cb{};
    memcpy(easu_cb.const0, eff.easu_const0, sizeof(easu_cb.const0));
    memcpy(easu_cb.const1, eff.easu_const1, sizeof(easu_cb.const1));
    memcpy(easu_cb.const2, eff.easu_const2, sizeof(easu_cb.const2));
    memcpy(easu_cb.const3, eff.easu_const3, sizeof(easu_cb.const3));
    easu_cb.params[0] = src_color_mode;
    easu_cb.params[1] = sd.Width ? sd.Width - 1u : 0u;
    easu_cb.params[2] = sd.Height ? sd.Height - 1u : 0u;
    easu_cb.params[3] = 1u;
    ok = tfx_write_cbuffer(easu_cb);
    if (ok) {
      draw_fullscreen_quad(g_tfx_pipe.easu_rtv.get(), 0.0f, 0.0f,
                           (float)dd.Width, (float)dd.Height,
                           g_tfx_pipe.ps_easu.get(), upscale_srv,
                           g_tfx_pipe.cbuffer.get(), true);
      ID3D11ShaderResourceView* null_srv = nullptr;
      ID3D11RenderTargetView* null_rtv = nullptr;
      g_ctx->PSSetShaderResources(0, 1, &null_srv);
      g_ctx->OMSetRenderTargets(1, &null_rtv, nullptr);

      tfx_cbuffer_data rcas_cb{};
      memcpy(rcas_cb.const0, eff.rcas_const0, sizeof(rcas_cb.const0));
      rcas_cb.params[0] = is_fp16 ? 2u : 0u;  // EASU already emitted perceptual space
      rcas_cb.params[1] = dd.Width ? dd.Width - 1u : 0u;
      rcas_cb.params[2] = dd.Height ? dd.Height - 1u : 0u;
      rcas_cb.params[3] = 1u;
      ok = tfx_write_cbuffer(rcas_cb);
      if (ok) {
        draw_fullscreen_quad(back_rtv.get(), 0.0f, 0.0f,
                             (float)dd.Width, (float)dd.Height,
                             g_tfx_pipe.ps_rcas.get(), g_tfx_pipe.easu_srv.get(),
                             g_tfx_pipe.cbuffer.get(), false);
      }
    }
  } else if (eff.pass == TRT_TFX_PASS_INTEGER) {
    if (eff.viewport_width < dd.Width || eff.viewport_height < dd.Height) {
      const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
      g_ctx->ClearRenderTargetView(back_rtv.get(), black);
    }
    tfx_cbuffer_data int_cb{};
    int_cb.const0[0] = eff.viewport_x;
    int_cb.const0[1] = eff.viewport_y;
    int_cb.params[0] = src_color_mode;
    int_cb.params[1] = sd.Width ? sd.Width - 1u : 0u;
    int_cb.params[2] = sd.Height ? sd.Height - 1u : 0u;
    int_cb.params[3] = eff.integer_scale ? eff.integer_scale : 1u;
    ok = tfx_write_cbuffer(int_cb);
    if (ok) {
      draw_fullscreen_quad(back_rtv.get(),
                           (float)eff.viewport_x, (float)eff.viewport_y,
                           (float)eff.viewport_width, (float)eff.viewport_height,
                           g_tfx_pipe.ps_integer.get(), upscale_srv,
                           g_tfx_pipe.cbuffer.get(), false);
    }
  } else {
    tfx_cbuffer_data rcas_cb{};
    memcpy(rcas_cb.const0, eff.rcas_const0, sizeof(rcas_cb.const0));
    rcas_cb.params[0] = src_color_mode;
    rcas_cb.params[1] = sd.Width ? sd.Width - 1u : 0u;
    rcas_cb.params[2] = sd.Height ? sd.Height - 1u : 0u;
    rcas_cb.params[3] = 1u;
    ok = tfx_write_cbuffer(rcas_cb);
    if (ok) {
      draw_fullscreen_quad(back_rtv.get(), 0.0f, 0.0f,
                           (float)dd.Width, (float)dd.Height,
                           g_tfx_pipe.ps_rcas.get(), upscale_srv,
                           g_tfx_pipe.cbuffer.get(), false);
    }
  }

  g_ctx->ClearState();
  g_ctx->SwapDeviceContextState(guest_state.get(), nullptr);

  if (timing_slot) {
    g_ctx->End(timing_slot->ts_end.get());
    g_ctx->End(timing_slot->disjoint.get());
    timing_slot->pending = true;
    timing_slot->wall_ms =
        std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - tfx_wall_start)
            .count();
    g_tfx_timing.cursor = (g_tfx_timing.cursor + 1u) % kTfxTimingSlots;
    if (!g_tfx_timing.supported) {
      trt_gpu_report_tfx_timing(timing_slot->wall_ms, -1.0f);
    }
  } else if (fg_requested && desc->frame_gen_stage == TRT_TFX_FG_STAGE_INTERPOLATE) {
    const float wall_ms =
        std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - tfx_wall_start)
            .count();
    trt_gpu_report_tfx_timing(wall_ms, -1.0f);
  }

  if (ok && g_tfx_pipe.logged_pass != eff.pass) {
    g_tfx_pipe.logged_pass = eff.pass;
    char line[192];
    snprintf(line, sizeof(line),
             "tfx: %s active (%ux%u -> %ux%u, est=%.1f MB)",
             trt_tfx_pass_name(eff.pass), sd.Width, sd.Height, dd.Width, dd.Height,
             static_cast<double>(budget.total_bytes) / (1024.0 * 1024.0));
    longan::log_line(line);
  }
  if (ok && desc->frame_gen_stage != TRT_TFX_FG_STAGE_INTERPOLATE) {
    measure_surface_pair(present_source, back.get());
    open_guest_gpu_timing_sample();
  }
  draw_guest_pointer();
  begin_guest_draw_sample();
  return ok ? (int)S_OK : (int)E_FAIL;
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
  hooks.set_guest_waitable_swapchain = [](u32 waitable) -> int TRT_GUEST_ABI {
    g_guest_waitable = waitable != 0;
    if (!g_guest_waitable) g_waitable_unavailable = false;
    const bool ok = ensure_tfx_waitable_swapchain(
        trt_gpu_tfx_fg_is_active() != 0 || g_guest_waitable);
    // A driver-refused waitable chain still returns S_OK: the bridge
    // queue model enforces the guest-visible semantics, and the fallback
    // is logged in create_d3d11_corewindow_swapchain.
    return ok ? (int)S_OK : (int)E_FAIL;
  };
  hooks.acquire_d3d12_swapchain2 = [](void* queue, u32 w, u32 h, u32 fmt,
                                      u32 count, u32 flags,
                                      void** out_sc) -> int TRT_GUEST_ABI {
    if (!queue || !g_window || !g_factory) return (int)E_INVALIDARG;
    close_tfx_waitable_handle();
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
    const bool want_waitable =
        (flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
    if (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)
      longan::log_line("dxgi: D3D12 CreateSwapChain ALLOW_TEARING stripped: "
                       "CoreWindow flip chain has no tearing present path");
    sc.Flags = want_waitable
                   ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
                   : 0u;
    winrt::com_ptr<IDXGISwapChain1> sc1;
    HRESULT hr = g_factory->CreateSwapChainForCoreWindow(
        (IUnknown*)queue, g_window.get(), &sc, nullptr, sc1.put());
    if (FAILED(hr) && want_waitable) {
      // Host chain falls back non-waitable; the bridge model still
      // enforces guest frame latency. Logged, not silent.
      longan::log_line("dxgi: host refused waitable D3D12 CoreWindow chain; "
                       "bridge frame-latency model enforces guest semantics");
      sc.Flags = 0u;
      hr = g_factory->CreateSwapChainForCoreWindow(
          (IUnknown*)queue, g_window.get(), &sc, nullptr, sc1.put());
    }
    if (FAILED(hr)) return (int)hr;
    g_d3d12_swap = sc1.try_as<IDXGISwapChain3>();
    g_in_d3d12 = true;
    if (out_sc) *out_sc = g_d3d12_swap ? (void*)g_d3d12_swap.get() : (void*)sc1.get();
    return S_OK;
  };
  hooks.get_d3d11_backbuffer = &get_d3d11_backbuffer;
  hooks.prepare_d3d11_present = &prepare_d3d11_present;
  hooks.composite_overlay = &composite_overlay;
  hooks.capture_record_frame = &record_capture_present;
  hooks.upscale_d3d11_present = &upscale_d3d11_present;
  hooks.capture_tfx_pre_hud = &capture_tfx_pre_hud;
  hooks.wait_tfx_present_slot = [](u32 timeout_ms) -> int TRT_GUEST_ABI {
    if (!g_tfx_waitable_active || !g_tfx_waitable_handle) return 1;
    const DWORD wait_rc = WaitForSingleObjectEx(g_tfx_waitable_handle, timeout_ms, TRUE);
    if (wait_rc == WAIT_OBJECT_0) return 0;
    if (wait_rc == WAIT_TIMEOUT) return 1;
    return -1;
  };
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

void install_overlay_present_detour(IDXGISwapChain* sc) {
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

void close_tfx_waitable_handle() {
  if (g_tfx_waitable_handle) {
    CloseHandle(g_tfx_waitable_handle);
    g_tfx_waitable_handle = nullptr;
  }
  g_tfx_waitable_active = false;
}

// waitable: frame generation and/or the guest requested a frame-latency
// waitable object. The host handle below is for the FG present-slot wait;
// the guest waits on a bridge-owned synthetic event (guest handles are
// object-table ids), with latency enforced by the bridge queue model.
HRESULT create_d3d11_corewindow_swapchain(bool waitable = false) {
  if (!g_device || !g_factory || !g_window) return E_FAIL;
  close_tfx_waitable_handle();
  g_rtv = nullptr;
  g_swap3 = nullptr;
  g_swap = nullptr;
  DXGI_SWAP_CHAIN_DESC1 sc{};
  sc.Width = g_w;
  sc.Height = g_h;
  sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sc.SampleDesc.Count = 1;
  sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sc.BufferCount = waitable ? 3u : 2u;
  sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  sc.Flags = waitable ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u;
  HRESULT hr = g_factory->CreateSwapChainForCoreWindow(
      g_device.get(), g_window.get(), &sc, nullptr, g_swap.put());
  if (FAILED(hr) && waitable) {
    // Driver rejects a waitable CoreWindow swapchain: fall back, latch it
    // so configure stops recreating the chain retrying, and log it. The
    // bridge frame-latency model still enforces guest semantics.
    waitable = false;
    g_waitable_unavailable = true;
    longan::log_line("dxgi: host refused waitable CoreWindow chain; bridge "
                     "frame-latency model enforces guest semantics");
    sc.BufferCount = 2u;
    sc.Flags = 0u;
    hr = g_factory->CreateSwapChainForCoreWindow(
        g_device.get(), g_window.get(), &sc, nullptr, g_swap.put());
  }
  if (FAILED(hr)) return hr;
  g_backbuffer_width = sc.Width;
  g_backbuffer_height = sc.Height;
  g_backbuffer_format = sc.Format;
  g_swap3 = g_swap.try_as<IDXGISwapChain3>();
  if (waitable && g_swap3) {
    // Host-internal latency (FG present-slot pacing). The guest-visible
    // maximum frame latency is enforced in the bridge, not here.
    g_swap3->SetMaximumFrameLatency(2u);
    HANDLE h = g_swap3->GetFrameLatencyWaitableObject();
    if (h) {
      g_tfx_waitable_handle = h;
      g_tfx_waitable_active = true;
      longan::log_line("dxgi: CoreWindow waitable swapchain active (host latency=2, buffers=3)");
    }
  }
  winrt::com_ptr<ID3D11Texture2D> back;
  HRESULT buffer_hr = g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), back.put_void());
  if (SUCCEEDED(buffer_hr))
    buffer_hr = g_device->CreateRenderTargetView(back.get(), nullptr, g_rtv.put());
  if (FAILED(buffer_hr)) {
    close_tfx_waitable_handle();
    g_swap3 = nullptr;
    g_swap = nullptr;
  }
  // Present-vtable detour DISABLED: with it installed, the overlay
  // menu stopped appearing over bridge guests too (bisected
  // 0.2.19.0 good -> 0.2.25.0 bad; isolation and multithread toggles
  // exonerated). Kept inert until the interaction is understood.
  return buffer_hr;
}

bool ensure_tfx_waitable_swapchain(bool want_waitable) {
  if (g_in_d3d12 || !g_device || !g_factory || !g_window) return false;
  if (want_waitable == g_tfx_waitable_active) return true;
  if (want_waitable && g_waitable_unavailable) return true;  // latched fallback
  if (!want_waitable) g_waitable_unavailable = false;
  unbind_launcher_target();
  longan::ui_set_swapchain(nullptr);
  g_rtv = nullptr;
  g_swap3 = nullptr;
  g_swap = nullptr;
  if (g_ctx) g_ctx->Flush();
  const HRESULT hr = create_d3d11_corewindow_swapchain(want_waitable);
  longan::ui_set_swapchain(g_swap.get());
  publish_gpu_hooks();
  return SUCCEEDED(hr);
}
} // namespace

void swapchain_reset_guest_draw_probe() {
  reset_tfx_timing_ring();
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
  // Guard: never stack it under TFX FSR upscaling (quality_policy.h); TFX
  // owns scaling while it is on, so the scale is ignored and said so.
  const int requested_scale = trt_settings_resolution_scale();
  const bool tfx_upscale_on = trt_settings_tfx_upscale();
  const int scale =
      trt_effective_resolution_scale(requested_scale, tfx_upscale_on);
  if (trt_resolution_scale_suppressed(requested_scale, tfx_upscale_on)) {
    char line[160];
    snprintf(line, sizeof(line),
             "[swapchain] resolution_scale=%d ignored: TFX upscale owns "
             "scaling (double-scale guard)",
             requested_scale);
    trt_core_log(line);
  }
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
  g_console_generation = cons_info.generation;
  g_last_gen_dashboard = cons_info.is_last_gen;
  g_classic_background = {};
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
  ui_set_swapchain(nullptr);
  create_d3d11_corewindow_swapchain(trt_gpu_tfx_fg_is_active() != 0 ||
                                    g_guest_waitable);
  ui_set_swapchain(g_swap.get());
  publish_gpu_hooks();
}

void swapchain_restore_launcher_format() {
  if (!g_swap) return;
  if (g_guest_backbuffer) release_guest_backbuffer();
  release_tfx_easu_target();
  release_tfx_fg_targets();
  g_guest_waitable = false;  // guest chain is gone; launcher owns the chain
  if (g_tfx_waitable_active) {
    ensure_tfx_waitable_swapchain(false);
  }
  if (g_rtv && g_backbuffer_width == g_w && g_backbuffer_height == g_h &&
      g_backbuffer_format == DXGI_FORMAT_B8G8R8A8_UNORM)
    return;
  const HRESULT hr = resize_d3d11_backbuffers(g_w, g_h, DXGI_FORMAT_B8G8R8A8_UNORM);
  if (FAILED(hr)) log_line("d3d: could not restore launcher backbuffers");
}

void swapchain_suspend_motion() {
  motion::gpu.suspend();
  if (g_classic_background.image) g_classic_background.discard_surface();
}

void swapchain_render_frame(double t, bool draw_background) {
  if (!g_ctx || !g_rtv || g_in_d3d12) return;
  const float clear[4] = {0.026f, 0.023f, 0.034f, 1.0f};
  if (!draw_background) {
    g_ctx->ClearRenderTargetView(g_rtv.get(), clear);
    return;
  }

  const auto prefs = dashboard_preferences_get();
  const int preset = motion::theme_index(prefs.preset);
  const auto& theme = trt_theme_at(preset);
  if (preset==christmas_theme && !motion::session.editing) {
    if (motion::gallery_page<1) motion::gpu.suspend();
    const float night[]={.012f,.045f,.094f,1.f};
    g_ctx->ClearRenderTargetView(g_rtv.get(),night);
    return;
  }
  if(prefs.background==custom_wallpaper && !motion::session.editing) {
    if (motion::gallery_page<1) motion::gpu.suspend();
    g_ctx->ClearRenderTargetView(g_rtv.get(),clear);
    return;
  }
  const bool animate = prefs.animate;
  const bool custom_background = motion::session.current().effect != motion::classic;
  bool drawn = false;
  if (custom_background) {
    drawn = motion::gpu.draw(g_device.get(), g_ctx.get(), g_rtv.get(), g_w, g_h, t,
                             theme.tint, animate, g_console_generation);
  } else if (motion::gallery_page < 1) {
    motion::gpu.suspend();
  }
  if (custom_background && motion::gpu.preparing()) {
    // Let the dashboard present and process input while bytecode is compiling.
    g_ctx->ClearRenderTargetView(g_rtv.get(), clear);
  } else if (!drawn) {
    int background=std::clamp(prefs.background,0,7);
    if(!background && !motion::session.editing) {
      if(preset==halloween_theme) background=8;
      if(preset==midnight_theme) background=4;
      if(preset==aurora_theme) background=3;
    }
    g_classic_background.draw(t, preset, background,
        std::clamp(prefs.brightness, 50, 100), animate && !motion::reduced());
  }
  if (motion::gallery_page >= 1 || drawn)
    motion::gpu.gallery(g_device.get(), g_ctx.get(), g_rtv.get(), g_w, g_h, float(t),
                        theme.tint, animate);
}

void swapchain_bind_d3d9() {
  d3d9_rt::bind(g_device.get(), g_ctx.get(), g_swap.get(), g_rtv.get(),
                g_w, g_h);
  gl_rt::bind(g_device.get(), g_ctx.get(), g_swap.get(), g_rtv.get(),
              g_w, g_h);
  vk_rt::bind(g_device.get(), g_ctx.get(), g_swap.get(), g_rtv.get(),
              g_w, g_h);
}

bool swapchain_present() {
  if (!g_swap || g_in_d3d12) return false;
  // Present(1) owns VSync pacing. The deadline only applies with VSync off.
  static dashboard_present_pacer pacer;
  const bool vsync = trt_settings_vsync();
  const auto now = std::chrono::steady_clock::now();
  const auto target = pacer.deadline(now, vsync ? 0 : trt_settings_frame_rate_cap());
  const auto remaining = target - std::chrono::steady_clock::now();
  if (remaining > std::chrono::steady_clock::duration::zero())
    Sleep(static_cast<unsigned>(std::chrono::ceil<std::chrono::milliseconds>(remaining).count()));
  const HRESULT result = g_swap->Present(vsync ? 1 : 0, 0);
  static HRESULT reported = S_OK;
  if (FAILED(result) && result != reported) {
    char line[100];
    snprintf(line, sizeof(line), "dashboard: DXGI Present failed (0x%08lx)",
             static_cast<unsigned long>(result));
    log_line(line);
  }
  reported = result;
  if (result != S_OK) Sleep(16);
  return result == S_OK;
}

void* swapchain_dxgi() { return g_swap.get(); }
void* swapchain_d3d() { return g_device.get(); }

void swapchain_shutdown() {
  g_classic_background = {};
  motion::gpu.reset();
  g_blit_pipe = {};
  g_tfx_pipe = {};
  release_tfx_fg_targets();
  close_tfx_waitable_handle();
  g_tfx_fg = {};
  trt_gpu_set_tfx_allocated_bytes(0);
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
