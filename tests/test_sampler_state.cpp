// tiramisu/tests/test_sampler_state.cpp
// Sampler-state completeness (graphics audit 2026-12-22 fix 8): the
// canonical desc both bridges hand the D3D11 backends must carry the
// FULL guest state -- anisotropy, compare func/mode (shadow samplers),
// mip mode, LOD bias/min/max, border colour, address W/R, sRGB border
// conversion -- and distinct states must never collide as cache keys.
// Pure conversion tests; no runtime boot needed.
#include "../src/trt/sampler_state.h"

#include <cmath>
#include <cstdio>
#include <map>

static int g_pass = 0;
static int g_fail = 0;
#define CHECK(cond, msg)                                                      \
  do {                                                                        \
    if (cond) { ++g_pass; }                                                   \
    else { ++g_fail; printf("  FAIL: %s (line %d)\n", msg, __LINE__); }       \
  } while (0)

static bool feq(float a, float b) { return std::fabs(a - b) < 1e-6f; }

static trt_vk_sampler_params vk_base() {
  trt_vk_sampler_params p{};
  p.mag_filter = 1;    // LINEAR
  p.min_filter = 1;
  p.mipmap_mode = 1;   // LINEAR
  p.addr_u = p.addr_v = p.addr_w = 0;  // REPEAT
  p.mip_lod_bias = 0.0f;
  p.anisotropy_enable = 0;
  p.max_anisotropy = 1.0f;
  p.compare_enable = 0;
  p.compare_op = 7;    // ALWAYS
  p.min_lod = 0.0f;
  p.max_lod = 1000.0f;  // VK_LOD_CLAMP_NONE
  p.border_color = 0;   // FLOAT_TRANSPARENT_BLACK
  p.unnormalized_coordinates = 0;
  p.reduction_mode = 0;
  return p;
}

static trt_gl_sampler_params gl_base() {
  trt_gl_sampler_params p{};
  p.min_filter = 0x2703;  // LINEAR_MIPMAP_LINEAR
  p.mag_filter = 0x2601;  // LINEAR
  p.wrap_s = p.wrap_t = p.wrap_r = 0x2901;  // REPEAT
  p.compare_mode = 0;                       // GL_NONE
  p.compare_func = 0x0203;                  // LEQUAL
  p.max_anisotropy = 1.0f;
  p.lod_bias = 0.0f;
  p.min_lod = -1000.0f;
  p.max_lod = 1000.0f;
  p.base_level = 0;
  p.max_level = 1000;
  p.border_color[0] = p.border_color[1] = p.border_color[2] =
      p.border_color[3] = 0.0f;
  p.srgb_decode = 0x8A49;  // DECODE_EXT
  p.tex_is_srgb = false;
  return p;
}

int main() {
  printf("=== Sampler state completeness tests ===\n");

  // --- VK: trilinear + anisotropy reaches the desc (was forced 1) ---
  {
    auto p = vk_base();
    p.anisotropy_enable = 1;
    p.max_anisotropy = 8.0f;
    u32 rep = 0;
    auto d = trt_sampler_from_vk(p, &rep);
    CHECK(d.filter == TRT_SAMP_FILTER_ANISOTROPIC, "VK trilinear+aniso -> ANISOTROPIC filter");
    CHECK(d.max_anisotropy == 8, "VK maxAnisotropy=8 preserved");
    CHECK(rep == 0, "VK trilinear+aniso needs no clamp");
    p.max_anisotropy = 64.0f;
    d = trt_sampler_from_vk(p, &rep);
    CHECK(d.max_anisotropy == 16 && (rep & TRT_SAMP_CLAMP_ANISO_RANGE),
          "VK anisotropy >16 clamped to 16 and reported");
    p.anisotropy_enable = 0;
    p.max_anisotropy = 8.0f;
    rep = 0;
    d = trt_sampler_from_vk(p, &rep);
    CHECK(d.filter == TRT_SAMP_FILTER_MIN_MAG_MIP_LINEAR && d.max_anisotropy == 1,
          "VK anisotropyEnable=0 ignores maxAnisotropy");
  }

  // --- VK: shadow sampler compare (was ALWAYS: never rejects) ---
  {
    auto p = vk_base();
    p.compare_enable = 1;
    p.compare_op = 3;  // LESS_OR_EQUAL
    auto d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR,
          "VK compareEnable -> COMPARISON filter");
    CHECK(d.compare_func == TRT_SAMP_CMP_LESS_EQUAL,
          "VK compareOp LESS_OR_EQUAL preserved");
    p.compare_op = 4;  // GREATER
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.compare_func == TRT_SAMP_CMP_GREATER, "VK compareOp GREATER preserved");
    p.compare_enable = 0;
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(!trt_sampler_is_comparison(d.filter) &&
              d.compare_func == TRT_SAMP_CMP_ALWAYS,
          "VK compare disabled canonicalizes compare func");
    // Comparison + anisotropy combined.
    p.compare_enable = 1;
    p.compare_op = 1;  // LESS
    p.anisotropy_enable = 1;
    p.max_anisotropy = 4.0f;
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_COMPARISON_ANISOTROPIC &&
              d.max_anisotropy == 4 && d.compare_func == TRT_SAMP_CMP_LESS,
          "VK comparison+aniso -> COMPARISON_ANISOTROPIC");
  }

  // --- VK: mip mode + min/mag combinations (was linear-or-point) ---
  {
    auto p = vk_base();
    p.min_filter = 0; p.mag_filter = 1; p.mipmap_mode = 0;
    auto d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT,
          "VK min NEAREST/mag LINEAR/mip NEAREST exact filter");
    p.min_filter = 1; p.mag_filter = 0; p.mipmap_mode = 1;
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR,
          "VK min LINEAR/mag NEAREST/mip LINEAR exact filter");
    p.min_filter = 0; p.mag_filter = 0; p.mipmap_mode = 0;
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_MIN_MAG_MIP_POINT, "VK all NEAREST -> POINT");
    // Anisotropy with a nearest filter clamps by name, filter preserved.
    p.anisotropy_enable = 1; p.max_anisotropy = 8.0f;
    u32 rep = 0;
    d = trt_sampler_from_vk(p, &rep);
    CHECK(d.filter == TRT_SAMP_FILTER_MIN_MAG_MIP_POINT &&
              d.max_anisotropy == 1 && (rep & TRT_SAMP_CLAMP_ANISO_FILTER),
          "VK aniso+nearest drops aniso, keeps filter, reports clamp");
  }

  // --- VK: address U/V/W distinct (W was copied from U) ---
  {
    auto p = vk_base();
    p.addr_u = 0;  // REPEAT
    p.addr_v = 2;  // CLAMP_TO_EDGE
    p.addr_w = 4;  // MIRROR_CLAMP_TO_EDGE
    auto d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.addr_u == TRT_SAMP_ADDR_WRAP && d.addr_v == TRT_SAMP_ADDR_CLAMP &&
              d.addr_w == TRT_SAMP_ADDR_MIRROR_ONCE,
          "VK address U/V/W mapped independently");
    p.addr_u = 1; p.addr_v = 3; p.addr_w = 3;
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.addr_u == TRT_SAMP_ADDR_MIRROR && d.addr_v == TRT_SAMP_ADDR_BORDER,
          "VK mirrored repeat + clamp to border");
  }

  // --- VK: LOD bias/min/max + border colours ---
  {
    auto p = vk_base();
    p.mip_lod_bias = -2.5f;
    p.min_lod = 1.0f;
    p.max_lod = 5.0f;
    auto d = trt_sampler_from_vk(p, nullptr);
    CHECK(feq(d.mip_lod_bias, -2.5f) && feq(d.min_lod, 1.0f) &&
              feq(d.max_lod, 5.0f),
          "VK mipLodBias/minLod/maxLod preserved");
    p.mip_lod_bias = 100.0f;
    u32 rep = 0;
    d = trt_sampler_from_vk(p, &rep);
    CHECK(feq(d.mip_lod_bias, 15.99f) && (rep & TRT_SAMP_CLAMP_LOD_BIAS),
          "VK mipLodBias clamped to D3D11 range and reported");
    p = vk_base();
    CHECK(feq(trt_sampler_from_vk(p, nullptr).max_lod, 32.0f),
          "VK_LOD_CLAMP_NONE canonicalizes to 32");
    p.addr_u = 3;
    p.border_color = 4;  // FLOAT_OPAQUE_WHITE
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.border_color[0] == 1.0f && d.border_color[3] == 1.0f,
          "VK opaque white border");
    p.border_color = 1000287003u;  // FLOAT_CUSTOM_EXT
    p.custom_border[0] = 0.25f; p.custom_border[1] = 0.5f;
    p.custom_border[2] = 0.75f; p.custom_border[3] = 1.0f;
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(feq(d.border_color[0], 0.25f) && feq(d.border_color[2], 0.75f),
          "VK custom border colour preserved");
    // Border colour is unobservable without a border address mode:
    // canonicalized away so equivalent states share a cache entry.
    p.addr_u = 0;
    d = trt_sampler_from_vk(p, nullptr);
    CHECK(d.border_color[0] == 0.0f && d.border_color[3] == 0.0f,
          "border colour canonicalized when no BORDER address mode");
  }

  // --- VK: named clamps for unsupported state ---
  {
    auto p = vk_base();
    p.unnormalized_coordinates = 1;
    u32 rep = 0;
    auto d = trt_sampler_from_vk(p, &rep);
    CHECK((d.flags & TRT_SAMP_F_UNNORMALIZED) &&
              (rep & TRT_SAMP_CLAMP_UNNORMALIZED),
          "VK unnormalizedCoordinates flagged + reported");
    p = vk_base();
    p.reduction_mode = 1;  // MIN
    rep = 0;
    d = trt_sampler_from_vk(p, &rep);
    CHECK(rep & TRT_SAMP_CLAMP_REDUCTION, "VK reduction MIN reported as clamp");
    p = vk_base();
    p.min_filter = 1000015000u;  // CUBIC_EXT
    rep = 0;
    d = trt_sampler_from_vk(p, &rep);
    CHECK(rep & TRT_SAMP_CLAMP_CUBIC_FILTER, "VK cubic filter reported as clamp");
  }

  // --- sRGB border conversion ---
  {
    auto p = vk_base();
    p.addr_u = 3;
    p.border_color = 1000287003u;
    p.custom_border[0] = 0.5f; p.custom_border[1] = 0.5f;
    p.custom_border[2] = 0.5f; p.custom_border[3] = 0.5f;
    auto d = trt_sampler_from_vk(p, nullptr);
    auto lin = trt_sampler_apply_srgb_border(d, true, nullptr);
    // sRGB 0.5 -> linear ~0.2140; alpha untouched.
    CHECK(feq(lin.border_color[0], 0.21404114f) &&
              feq(lin.border_color[3], 0.5f),
          "sRGB border RGB converted to linear, alpha untouched");
    auto same = trt_sampler_apply_srgb_border(d, false, nullptr);
    CHECK(same == d, "non-sRGB texture border unchanged");
    CHECK(trt_vk_format_is_srgb(43) && trt_vk_format_is_srgb(146) &&
              !trt_vk_format_is_srgb(37),
          "VK sRGB format set");
  }

  // --- GL: filters, compare func, aniso ---
  {
    auto p = gl_base();
    p.max_anisotropy = 16.0f;
    auto d = trt_sampler_from_gl(p, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_ANISOTROPIC && d.max_anisotropy == 16,
          "GL trilinear + MAX_ANISOTROPY 16 -> anisotropic");
    p = gl_base();
    p.compare_mode = 0x884E;   // COMPARE_REF_TO_TEXTURE
    p.compare_func = 0x0204;   // GREATER (was fixed LESS_EQUAL)
    d = trt_sampler_from_gl(p, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR &&
              d.compare_func == TRT_SAMP_CMP_GREATER,
          "GL compare mode+func preserved");
    p.min_filter = 0x2702;  // NEAREST_MIPMAP_LINEAR
    p.mag_filter = 0x2600;  // NEAREST
    d = trt_sampler_from_gl(p, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_COMPARISON_MIN_MAG_POINT_MIP_LINEAR,
          "GL min/mag/mip combination exact");
    p = gl_base();
    p.min_filter = 0x2601;  // LINEAR, no mipmaps: base level only
    d = trt_sampler_from_gl(p, nullptr);
    CHECK(feq(d.min_lod, 0.0f) && feq(d.max_lod, 0.0f),
          "GL non-mipmapped min filter pins LOD to base level");
  }

  // --- GL: wrap S/T/R, LOD, border, base/max level ---
  {
    auto p = gl_base();
    p.wrap_s = 0x812D;  // CLAMP_TO_BORDER
    p.wrap_t = 0x8370;  // MIRRORED_REPEAT
    p.wrap_r = 0x812F;  // CLAMP_TO_EDGE
    p.border_color[0] = 1.0f; p.border_color[3] = 1.0f;
    p.lod_bias = 1.5f;
    p.min_lod = 0.5f;
    p.max_lod = 4.0f;
    auto d = trt_sampler_from_gl(p, nullptr);
    CHECK(d.addr_u == TRT_SAMP_ADDR_BORDER &&
              d.addr_v == TRT_SAMP_ADDR_MIRROR &&
              d.addr_w == TRT_SAMP_ADDR_CLAMP,
          "GL wrap S/T/R mapped independently");
    CHECK(d.border_color[0] == 1.0f && feq(d.mip_lod_bias, 1.5f) &&
              feq(d.min_lod, 0.5f) && feq(d.max_lod, 4.0f),
          "GL border colour + LOD bias/min/max preserved");
    p = gl_base();
    p.base_level = 2;
    p.max_level = 5;
    u32 rep = 0;
    d = trt_sampler_from_gl(p, &rep);
    CHECK(feq(d.min_lod, 2.0f) && feq(d.max_lod, 5.0f) &&
              (rep & TRT_SAMP_CLAMP_BASE_LEVEL),
          "GL base/max level folded into LOD clamp and reported");
    p = gl_base();
    p.wrap_s = 0x8743;  // MIRROR_CLAMP_TO_EDGE
    d = trt_sampler_from_gl(p, nullptr);
    CHECK(d.addr_u == TRT_SAMP_ADDR_MIRROR_ONCE, "GL mirror-clamp-to-edge");
    p.wrap_s = 0x2900;  // legacy CLAMP
    rep = 0;
    d = trt_sampler_from_gl(p, &rep);
    CHECK(d.addr_u == TRT_SAMP_ADDR_CLAMP &&
              (rep & TRT_SAMP_CLAMP_LEGACY_CLAMP),
          "GL legacy CLAMP approximated + reported");
  }

  // --- GL: sRGB decode state ---
  {
    auto p = gl_base();
    p.tex_is_srgb = true;
    p.srgb_decode = 0x8A4A;  // SKIP_DECODE_EXT
    auto d = trt_sampler_from_gl(p, nullptr);
    CHECK(d.flags & TRT_SAMP_F_SRGB_SKIP_DECODE,
          "GL SKIP_DECODE on sRGB texture flagged for UNORM SRV");
    p.tex_is_srgb = false;
    d = trt_sampler_from_gl(p, nullptr);
    CHECK(!(d.flags & TRT_SAMP_F_SRGB_SKIP_DECODE),
          "GL SKIP_DECODE ignored on non-sRGB texture");
    p = gl_base();
    p.tex_is_srgb = true;
    p.wrap_s = 0x812D;
    p.border_color[0] = p.border_color[1] = p.border_color[2] = 0.5f;
    p.border_color[3] = 1.0f;
    d = trt_sampler_from_gl(p, nullptr);
    CHECK(feq(d.border_color[0], 0.21404114f) && d.border_color[3] == 1.0f,
          "GL sRGB texture border converted to linear");
  }

  // --- Cache-key exactness: every field distinguishes states ---
  {
    std::map<trt_sampler_desc, int> cache;
    auto base = trt_sampler_from_vk(vk_base(), nullptr);
    cache[base] = 1;
    CHECK(cache.count(base) == 1, "identical desc hits the cache");
    auto variant = [&](const char* what, trt_sampler_desc d) {
      char msg[128];
      snprintf(msg, sizeof(msg), "desc differing in %s does not collide", what);
      CHECK(cache.count(d) == 0 && d != base, msg);
      cache[d] = 2;
    };
    auto p = vk_base(); p.anisotropy_enable = 1; p.max_anisotropy = 2.0f;
    variant("anisotropy", trt_sampler_from_vk(p, nullptr));
    p = vk_base(); p.compare_enable = 1; p.compare_op = 3;
    variant("compare", trt_sampler_from_vk(p, nullptr));
    p = vk_base(); p.mip_lod_bias = 0.25f;
    variant("lod bias", trt_sampler_from_vk(p, nullptr));
    p = vk_base(); p.min_lod = 1.0f;
    variant("min lod", trt_sampler_from_vk(p, nullptr));
    p = vk_base(); p.max_lod = 3.0f;
    variant("max lod", trt_sampler_from_vk(p, nullptr));
    p = vk_base(); p.addr_w = 2;
    variant("address W", trt_sampler_from_vk(p, nullptr));
    p = vk_base(); p.addr_u = 3; p.border_color = 4;
    variant("border colour", trt_sampler_from_vk(p, nullptr));
    p = vk_base(); p.mipmap_mode = 0;
    variant("mip mode", trt_sampler_from_vk(p, nullptr));
    p = vk_base(); p.unnormalized_coordinates = 1;
    variant("unnormalized flag", trt_sampler_from_vk(p, nullptr));
    // Equivalent guest states canonicalize to the same key.
    p = vk_base(); p.max_lod = 500.0f;
    CHECK(trt_sampler_from_vk(p, nullptr) == base,
          "maxLod 500 and VK_LOD_CLAMP_NONE share a cache entry");
    // Hash is a diagnostic only, but must at least be stable.
    CHECK(trt_sampler_desc_hash(base) ==
              trt_sampler_desc_hash(trt_sampler_from_vk(vk_base(), nullptr)),
          "desc hash stable for identical state");
  }

  // --- Normalization robustness ---
  {
    auto d = trt_sampler_desc_default();
    d.mip_lod_bias = NAN;
    d.min_lod = 5.0f;
    d.max_lod = 2.0f;
    d.border_color[0] = NAN;
    d.addr_u = TRT_SAMP_ADDR_BORDER;
    u32 rep = 0;
    trt_sampler_normalize(&d, &rep);
    CHECK(d.mip_lod_bias == 0.0f && feq(d.min_lod, 2.0f) &&
              d.border_color[0] == 0.0f,
          "NaN/inverted LOD normalized to a valid desc");
    d = trt_sampler_desc_default();
    d.filter = 0xFFFF;
    d.addr_v = 99;
    trt_sampler_normalize(&d, nullptr);
    CHECK(d.filter == TRT_SAMP_FILTER_MIN_MAG_MIP_LINEAR &&
              d.addr_v == TRT_SAMP_ADDR_WRAP,
          "invalid filter/address replaced with defaults");
  }

  printf("sampler_state: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
