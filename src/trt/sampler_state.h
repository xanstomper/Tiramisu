// tiramisu/src/trt/sampler_state.h
// Canonical sampler state shared by the Vulkan and OpenGL bridges and
// their D3D11 host backends (graphics audit 2026-12-22, fix 8).
//
// Before this header each path kept only min/mag filter + address U/V
// (VK) or min/mag + wrap S/T + a compare-mode bit (GL), and the host
// backends keyed their D3D11 sampler caches on that subset: anisotropy
// was forced to 1, VK shadow samplers compared ALWAYS (never reject),
// GL compare was fixed LESS_EQUAL, and mip mode, LOD bias/clamp, border
// colour and address W/R were dropped -- distinct guest states collided
// in the cache and silently sampled with the wrong state.
//
// trt_sampler_desc is the FULL state, normalized so it can be used
// directly as a std::map key (exact equality, no hash collisions):
//   - filter: D3D11_FILTER numeric value (min/mag/mip linear bits,
//     anisotropic, comparison bit). Host backends static_assert the
//     values against <d3d11.h>; this header stays platform-free so the
//     offline tests can pin the mapping tables.
//   - addr_u/v/w: D3D11_TEXTURE_ADDRESS_MODE numeric values.
//   - compare_func: D3D11_COMPARISON_FUNC numeric value; meaningful
//     only when the filter has the comparison bit, canonicalized to
//     ALWAYS otherwise so equivalent states share one cache entry.
//   - mip_lod_bias / min_lod / max_lod: clamped to the ranges D3D11
//     accepts (bias [-16, 15.99], lod [0, 32]; 32 exceeds every mip
//     chain a 16K texture can have, so VK_LOD_CLAMP_NONE / GL's 1000
//     default canonicalize instead of minting distinct entries).
//   - max_anisotropy: 1..16, canonicalized to 1 unless the filter is
//     anisotropic. Anisotropic filtering is only selected for a fully
//     trilinear guest filter: D3D11's ANISOTROPIC filter also forces
//     linear mag/mip, so applying it to a nearest guest filter would
//     change the filter the guest asked for. That case clamps
//     anisotropy to 1 and reports TRT_SAMP_CLAMP_ANISO_FILTER so the
//     bridge can log it by name -- never a silent substitution.
//   - border_color: zeroed unless some address mode is BORDER (it is
//     unobservable otherwise). For an sRGB texture the guest border
//     colour is in sRGB space (VK/GL both treat the border texel as
//     texture data) while D3D11 border colour is linear, so
//     trt_sampler_apply_srgb_border() converts RGB sRGB->linear.
//   - flags: state D3D11 samplers cannot express. UNNORMALIZED (VK
//     unnormalizedCoordinates: texel-space coords; the HLSL Sample
//     path is normalized) and SRGB_SKIP_DECODE (GL
//     TEXTURE_SRGB_DECODE_EXT=SKIP_DECODE_EXT; honoured by the GL host
//     backend choosing the UNORM SRV, not by the sampler object).
//     Flags stay in the key: distinct guest states never collide even
//     when the host sampler object ends up identical.
//
// Every lossy step sets a bit in the clamp report so callers can log
// the named clamp once instead of silently sampling wrong.
#ifndef TIRAMISU_SAMPLER_STATE_H
#define TIRAMISU_SAMPLER_STATE_H

#include "trt.h"

#include <cmath>
#include <cstring>

// D3D11_TEXTURE_ADDRESS_MODE values.
enum trt_samp_addr : u32 {
  TRT_SAMP_ADDR_WRAP = 1,
  TRT_SAMP_ADDR_MIRROR = 2,
  TRT_SAMP_ADDR_CLAMP = 3,
  TRT_SAMP_ADDR_BORDER = 4,
  TRT_SAMP_ADDR_MIRROR_ONCE = 5,
};

// D3D11_COMPARISON_FUNC values.
enum trt_samp_compare : u32 {
  TRT_SAMP_CMP_NEVER = 1,
  TRT_SAMP_CMP_LESS = 2,
  TRT_SAMP_CMP_EQUAL = 3,
  TRT_SAMP_CMP_LESS_EQUAL = 4,
  TRT_SAMP_CMP_GREATER = 5,
  TRT_SAMP_CMP_NOT_EQUAL = 6,
  TRT_SAMP_CMP_GREATER_EQUAL = 7,
  TRT_SAMP_CMP_ALWAYS = 8,
};

// D3D11_FILTER values.
enum trt_samp_filter : u32 {
  TRT_SAMP_FILTER_MIN_MAG_MIP_POINT = 0x00,
  TRT_SAMP_FILTER_MIN_MAG_POINT_MIP_LINEAR = 0x01,
  TRT_SAMP_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT = 0x04,
  TRT_SAMP_FILTER_MIN_POINT_MAG_MIP_LINEAR = 0x05,
  TRT_SAMP_FILTER_MIN_LINEAR_MAG_MIP_POINT = 0x10,
  TRT_SAMP_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR = 0x11,
  TRT_SAMP_FILTER_MIN_MAG_LINEAR_MIP_POINT = 0x14,
  TRT_SAMP_FILTER_MIN_MAG_MIP_LINEAR = 0x15,
  TRT_SAMP_FILTER_ANISOTROPIC = 0x55,
  TRT_SAMP_FILTER_COMPARISON_MIN_MAG_MIP_POINT = 0x80,
  TRT_SAMP_FILTER_COMPARISON_MIN_MAG_POINT_MIP_LINEAR = 0x81,
  TRT_SAMP_FILTER_COMPARISON_MIN_POINT_MAG_LINEAR_MIP_POINT = 0x84,
  TRT_SAMP_FILTER_COMPARISON_MIN_POINT_MAG_MIP_LINEAR = 0x85,
  TRT_SAMP_FILTER_COMPARISON_MIN_LINEAR_MAG_MIP_POINT = 0x90,
  TRT_SAMP_FILTER_COMPARISON_MIN_LINEAR_MAG_POINT_MIP_LINEAR = 0x91,
  TRT_SAMP_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT = 0x94,
  TRT_SAMP_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR = 0x95,
  TRT_SAMP_FILTER_COMPARISON_ANISOTROPIC = 0xd5,
};

enum trt_samp_flags : u32 {
  TRT_SAMP_F_UNNORMALIZED = 1u << 0,
  TRT_SAMP_F_SRGB_SKIP_DECODE = 1u << 1,
};

// Lossy-conversion report bits (see header comment).
enum trt_samp_clamp : u32 {
  TRT_SAMP_CLAMP_ANISO_RANGE = 1u << 0,   // anisotropy outside [1,16]
  TRT_SAMP_CLAMP_ANISO_FILTER = 1u << 1,  // aniso dropped: filter not trilinear
  TRT_SAMP_CLAMP_LOD_BIAS = 1u << 2,      // bias outside [-16, 15.99]
  TRT_SAMP_CLAMP_LOD_RANGE = 1u << 3,     // lod clamp adjusted (neg/inverted)
  TRT_SAMP_CLAMP_CUBIC_FILTER = 1u << 4,  // VK cubic -> linear (not advertised)
  TRT_SAMP_CLAMP_REDUCTION = 1u << 5,     // VK min/max reduction -> average
  TRT_SAMP_CLAMP_UNNORMALIZED = 1u << 6,  // texel-space coords unsupported
  TRT_SAMP_CLAMP_BASE_LEVEL = 1u << 7,    // GL base/max level folded to lod clamp
  TRT_SAMP_CLAMP_LEGACY_CLAMP = 1u << 8,  // GL_CLAMP / mirror-clamp variants
  TRT_SAMP_CLAMP_INVALID = 1u << 9,       // invalid enum replaced with default
  TRT_SAMP_CLAMP_BORDER_SRGB = 1u << 10,  // border colour sRGB->linear (info)
};

struct trt_sampler_desc {
  u32 filter;
  u32 addr_u;
  u32 addr_v;
  u32 addr_w;
  float mip_lod_bias;
  u32 max_anisotropy;
  u32 compare_func;
  float border_color[4];
  float min_lod;
  float max_lod;
  u32 flags;
};

// Trilinear wrap, no compare: the GL/VK-ish default both bridges used
// for a slot with no guest sampler bound.
static inline trt_sampler_desc trt_sampler_desc_default(void) {
  trt_sampler_desc d{};
  d.filter = TRT_SAMP_FILTER_MIN_MAG_MIP_LINEAR;
  d.addr_u = d.addr_v = d.addr_w = TRT_SAMP_ADDR_WRAP;
  d.mip_lod_bias = 0.0f;
  d.max_anisotropy = 1;
  d.compare_func = TRT_SAMP_CMP_ALWAYS;
  d.border_color[0] = d.border_color[1] = d.border_color[2] =
      d.border_color[3] = 0.0f;
  d.min_lod = 0.0f;
  d.max_lod = 32.0f;
  d.flags = 0;
  return d;
}

static inline bool trt_sampler_is_comparison(u32 filter) {
  return (filter & 0x80u) != 0;
}
static inline bool trt_sampler_is_anisotropic(u32 filter) {
  return (filter & 0x40u) != 0;
}

namespace trt_samp_detail {
static inline float clean_float(float v, float fallback) {
  if (std::isnan(v)) return fallback;
  return v == 0.0f ? 0.0f : v;  // canonicalize -0
}
static inline float clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}
}  // namespace trt_samp_detail

// Canonicalize a desc in place (see header comment for the rules).
// `clamp_report` may be null; bits are ORed in, never cleared.
static inline void trt_sampler_normalize(trt_sampler_desc* d,
                                         u32* clamp_report) {
  using namespace trt_samp_detail;
  u32 rep = 0;
  // Address modes: anything outside 1..5 is a bridge bug or a guest
  // enum we do not know; wrap is the documented fallback.
  u32* addrs[3] = {&d->addr_u, &d->addr_v, &d->addr_w};
  for (int i = 0; i < 3; ++i) {
    if (*addrs[i] < TRT_SAMP_ADDR_WRAP ||
        *addrs[i] > TRT_SAMP_ADDR_MIRROR_ONCE) {
      *addrs[i] = TRT_SAMP_ADDR_WRAP;
      rep |= TRT_SAMP_CLAMP_INVALID;
    }
  }
  // Filter: keep only known D3D11 values.
  switch (d->filter) {
    case TRT_SAMP_FILTER_MIN_MAG_MIP_POINT:
    case TRT_SAMP_FILTER_MIN_MAG_POINT_MIP_LINEAR:
    case TRT_SAMP_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT:
    case TRT_SAMP_FILTER_MIN_POINT_MAG_MIP_LINEAR:
    case TRT_SAMP_FILTER_MIN_LINEAR_MAG_MIP_POINT:
    case TRT_SAMP_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR:
    case TRT_SAMP_FILTER_MIN_MAG_LINEAR_MIP_POINT:
    case TRT_SAMP_FILTER_MIN_MAG_MIP_LINEAR:
    case TRT_SAMP_FILTER_ANISOTROPIC:
    case TRT_SAMP_FILTER_COMPARISON_MIN_MAG_MIP_POINT:
    case TRT_SAMP_FILTER_COMPARISON_MIN_MAG_POINT_MIP_LINEAR:
    case TRT_SAMP_FILTER_COMPARISON_MIN_POINT_MAG_LINEAR_MIP_POINT:
    case TRT_SAMP_FILTER_COMPARISON_MIN_POINT_MAG_MIP_LINEAR:
    case TRT_SAMP_FILTER_COMPARISON_MIN_LINEAR_MAG_MIP_POINT:
    case TRT_SAMP_FILTER_COMPARISON_MIN_LINEAR_MAG_POINT_MIP_LINEAR:
    case TRT_SAMP_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT:
    case TRT_SAMP_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR:
    case TRT_SAMP_FILTER_COMPARISON_ANISOTROPIC:
      break;
    default:
      d->filter = TRT_SAMP_FILTER_MIN_MAG_MIP_LINEAR;
      rep |= TRT_SAMP_CLAMP_INVALID;
      break;
  }
  if (!trt_sampler_is_comparison(d->filter) ||
      d->compare_func < TRT_SAMP_CMP_NEVER ||
      d->compare_func > TRT_SAMP_CMP_ALWAYS) {
    if (trt_sampler_is_comparison(d->filter))
      rep |= TRT_SAMP_CLAMP_INVALID;
    d->compare_func = TRT_SAMP_CMP_ALWAYS;
  }
  if (trt_sampler_is_anisotropic(d->filter)) {
    if (d->max_anisotropy < 1 || d->max_anisotropy > 16) {
      d->max_anisotropy = d->max_anisotropy < 1 ? 1 : 16;
      rep |= TRT_SAMP_CLAMP_ANISO_RANGE;
    }
  } else {
    d->max_anisotropy = 1;
  }
  const float bias = clean_float(d->mip_lod_bias, 0.0f);
  d->mip_lod_bias = clampf(bias, -16.0f, 15.99f);
  if (d->mip_lod_bias != bias) rep |= TRT_SAMP_CLAMP_LOD_BIAS;
  float lo = clean_float(d->min_lod, 0.0f);
  float hi = clean_float(d->max_lod, 32.0f);
  // Negative min LOD only selects magnification, which the mag filter
  // already handles; D3D11 rejects negative MinLOD.
  if (lo < 0.0f) { lo = 0.0f; rep |= TRT_SAMP_CLAMP_LOD_RANGE; }
  if (hi < 0.0f) { hi = 0.0f; rep |= TRT_SAMP_CLAMP_LOD_RANGE; }
  if (lo > 32.0f) lo = 32.0f;
  if (hi > 32.0f) hi = 32.0f;
  if (lo > hi) { lo = hi; rep |= TRT_SAMP_CLAMP_LOD_RANGE; }
  d->min_lod = lo;
  d->max_lod = hi;
  const bool border = d->addr_u == TRT_SAMP_ADDR_BORDER ||
                      d->addr_v == TRT_SAMP_ADDR_BORDER ||
                      d->addr_w == TRT_SAMP_ADDR_BORDER;
  for (int i = 0; i < 4; ++i)
    d->border_color[i] = border ? clean_float(d->border_color[i], 0.0f)
                                 : 0.0f;
  d->flags &= (TRT_SAMP_F_UNNORMALIZED | TRT_SAMP_F_SRGB_SKIP_DECODE);
  if (clamp_report) *clamp_report |= rep;
}

// Exact key equality / ordering for std::map<trt_sampler_desc, ...>.
// Floats compare by bit pattern; normalize() has already removed NaN
// and -0, so bit equality is value equality here.
static inline bool trt_sampler_desc_equal(const trt_sampler_desc& a,
                                          const trt_sampler_desc& b) {
  return std::memcmp(&a, &b, sizeof(trt_sampler_desc)) == 0;
}
static inline bool operator<(const trt_sampler_desc& a,
                             const trt_sampler_desc& b) {
  return std::memcmp(&a, &b, sizeof(trt_sampler_desc)) < 0;
}
static inline bool operator==(const trt_sampler_desc& a,
                              const trt_sampler_desc& b) {
  return trt_sampler_desc_equal(a, b);
}
static inline bool operator!=(const trt_sampler_desc& a,
                              const trt_sampler_desc& b) {
  return !trt_sampler_desc_equal(a, b);
}

// FNV-1a over the normalized desc, for callers that want a hash. The
// host caches use the desc itself as the map key; this exists for
// diagnostics/tests and must not be the sole key (collisions would
// reintroduce the wrong-state bug this header fixes).
static inline u64 trt_sampler_desc_hash(const trt_sampler_desc& d) {
  const u8* p = (const u8*)&d;
  u64 h = 1469598103934665603ull;
  for (size_t i = 0; i < sizeof(d); ++i) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h;
}

namespace trt_samp_detail {
// Shared tail of the VK/GL conversions: pick the D3D11 filter from
// linear/nearest choices, applying the anisotropic rule above.
static inline void finish_filter(trt_sampler_desc* d, bool min_lin,
                                 bool mag_lin, bool mip_lin, bool compare,
                                 float max_anisotropy, u32* rep) {
  u32 aniso = 1;
  if (!std::isnan(max_anisotropy) && max_anisotropy > 1.0f) {
    float rounded = std::floor(max_anisotropy + 0.5f);
    if (rounded > 16.0f) {
      rounded = 16.0f;
      *rep |= TRT_SAMP_CLAMP_ANISO_RANGE;
    }
    aniso = (u32)rounded;
  } else if (!std::isnan(max_anisotropy) && max_anisotropy < 1.0f) {
    *rep |= TRT_SAMP_CLAMP_ANISO_RANGE;
  }
  if (aniso > 1 && min_lin && mag_lin && mip_lin) {
    d->filter = compare ? TRT_SAMP_FILTER_COMPARISON_ANISOTROPIC
                        : TRT_SAMP_FILTER_ANISOTROPIC;
    d->max_anisotropy = aniso;
    return;
  }
  if (aniso > 1) *rep |= TRT_SAMP_CLAMP_ANISO_FILTER;
  d->filter = (min_lin ? 0x10u : 0u) | (mag_lin ? 0x04u : 0u) |
              (mip_lin ? 0x01u : 0u) | (compare ? 0x80u : 0u);
  d->max_anisotropy = 1;
}
}  // namespace trt_samp_detail

// ---- Vulkan ---------------------------------------------------------------
// VkSamplerCreateInfo fields, already extracted by the bridge (incl.
// the VK_EXT_custom_border_color pNext and the sampler reduction-mode
// pNext). Enum values are the Khronos ones.
struct trt_vk_sampler_params {
  u32 mag_filter;    // VkFilter: 0 NEAREST, 1 LINEAR, 1000015000 CUBIC_EXT
  u32 min_filter;
  u32 mipmap_mode;   // VkSamplerMipmapMode: 0 NEAREST, 1 LINEAR
  u32 addr_u;        // VkSamplerAddressMode 0..4
  u32 addr_v;
  u32 addr_w;
  float mip_lod_bias;
  u32 anisotropy_enable;
  float max_anisotropy;
  u32 compare_enable;
  u32 compare_op;    // VkCompareOp 0..7 (NEVER..ALWAYS)
  float min_lod;
  float max_lod;
  u32 border_color;  // VkBorderColor 0..5, 1000287003/4 = CUSTOM_EXT
  float custom_border[4];  // valid for CUSTOM_EXT (int custom pre-cast)
  u32 unnormalized_coordinates;
  u32 reduction_mode;  // 0 weighted average, 1 min, 2 max
};

static inline u32 trt_vk_addr_to_samp(u32 a, u32* rep) {
  switch (a) {
    case 0: return TRT_SAMP_ADDR_WRAP;         // REPEAT
    case 1: return TRT_SAMP_ADDR_MIRROR;       // MIRRORED_REPEAT
    case 2: return TRT_SAMP_ADDR_CLAMP;        // CLAMP_TO_EDGE
    case 3: return TRT_SAMP_ADDR_BORDER;       // CLAMP_TO_BORDER
    case 4: return TRT_SAMP_ADDR_MIRROR_ONCE;  // MIRROR_CLAMP_TO_EDGE
    default:
      *rep |= TRT_SAMP_CLAMP_INVALID;
      return TRT_SAMP_ADDR_WRAP;
  }
}

static inline trt_sampler_desc trt_sampler_from_vk(
    const trt_vk_sampler_params& p, u32* clamp_report) {
  u32 rep = 0;
  trt_sampler_desc d = trt_sampler_desc_default();
  auto filter_lin = [&rep](u32 f) {
    if (f == 1) return true;   // LINEAR
    if (f == 0) return false;  // NEAREST
    if (f == 1000015000u) {    // CUBIC_EXT: feature not advertised
      rep |= TRT_SAMP_CLAMP_CUBIC_FILTER;
      return true;
    }
    rep |= TRT_SAMP_CLAMP_INVALID;
    return true;
  };
  const bool min_lin = filter_lin(p.min_filter);
  const bool mag_lin = filter_lin(p.mag_filter);
  const bool mip_lin = p.mipmap_mode == 1;
  if (p.mipmap_mode > 1) rep |= TRT_SAMP_CLAMP_INVALID;
  const bool compare = p.compare_enable != 0;
  trt_samp_detail::finish_filter(
      &d, min_lin, mag_lin, mip_lin, compare,
      p.anisotropy_enable ? p.max_anisotropy : 1.0f, &rep);
  d.addr_u = trt_vk_addr_to_samp(p.addr_u, &rep);
  d.addr_v = trt_vk_addr_to_samp(p.addr_v, &rep);
  d.addr_w = trt_vk_addr_to_samp(p.addr_w, &rep);
  d.mip_lod_bias = p.mip_lod_bias;
  d.min_lod = p.min_lod;
  d.max_lod = p.max_lod;
  if (compare) {
    if (p.compare_op <= 7) {
      d.compare_func = p.compare_op + 1;  // VkCompareOp -> D3D11 order
    } else {
      d.compare_func = TRT_SAMP_CMP_ALWAYS;
      rep |= TRT_SAMP_CLAMP_INVALID;
    }
  }
  switch (p.border_color) {
    case 0: case 1:  // FLOAT/INT_TRANSPARENT_BLACK
      d.border_color[0] = d.border_color[1] = d.border_color[2] =
          d.border_color[3] = 0.0f;
      break;
    case 2: case 3:  // FLOAT/INT_OPAQUE_BLACK
      d.border_color[0] = d.border_color[1] = d.border_color[2] = 0.0f;
      d.border_color[3] = 1.0f;
      break;
    case 4: case 5:  // FLOAT/INT_OPAQUE_WHITE
      d.border_color[0] = d.border_color[1] = d.border_color[2] =
          d.border_color[3] = 1.0f;
      break;
    case 1000287003u: case 1000287004u:  // FLOAT/INT_CUSTOM_EXT
      for (int i = 0; i < 4; ++i) d.border_color[i] = p.custom_border[i];
      break;
    default:
      rep |= TRT_SAMP_CLAMP_INVALID;
      break;
  }
  if (p.unnormalized_coordinates) {
    d.flags |= TRT_SAMP_F_UNNORMALIZED;
    rep |= TRT_SAMP_CLAMP_UNNORMALIZED;
  }
  if (p.reduction_mode != 0) {
    // samplerFilterMinmax is reported FALSE; a guest using it anyway
    // gets weighted-average filtering, named in the clamp report.
    rep |= TRT_SAMP_CLAMP_REDUCTION;
  }
  trt_sampler_normalize(&d, &rep);
  if (clamp_report) *clamp_report |= rep;
  return d;
}

// VkFormat values whose sampled RGB is sRGB-encoded (the subset the
// VK backend maps to a DXGI *_SRGB format).
static inline bool trt_vk_format_is_srgb(u32 vk_format) {
  switch (vk_format) {
    case 43:   // R8G8B8A8_SRGB
    case 50:   // B8G8R8A8_SRGB
    case 132:  // BC1_RGB_SRGB_BLOCK
    case 134:  // BC1_RGBA_SRGB_BLOCK
    case 136:  // BC2_SRGB_BLOCK
    case 138:  // BC3_SRGB_BLOCK
    case 146:  // BC7_SRGB_BLOCK
      return true;
    default:
      return false;
  }
}

// Convert the border colour of an sRGB-texture sampler to linear for
// D3D11 (see header comment). No-op for non-sRGB textures and when no
// address mode uses the border. Alpha is never sRGB-encoded.
static inline trt_sampler_desc trt_sampler_apply_srgb_border(
    trt_sampler_desc d, bool tex_is_srgb, u32* clamp_report) {
  if (!tex_is_srgb) return d;
  const bool border = d.addr_u == TRT_SAMP_ADDR_BORDER ||
                      d.addr_v == TRT_SAMP_ADDR_BORDER ||
                      d.addr_w == TRT_SAMP_ADDR_BORDER;
  if (!border) return d;
  for (int i = 0; i < 3; ++i) {
    float c = trt_samp_detail::clampf(
        trt_samp_detail::clean_float(d.border_color[i], 0.0f), 0.0f, 1.0f);
    d.border_color[i] = c <= 0.04045f
                            ? c / 12.92f
                            : std::pow((c + 0.055f) / 1.055f, 2.4f);
  }
  if (clamp_report) *clamp_report |= TRT_SAMP_CLAMP_BORDER_SRGB;
  trt_sampler_normalize(&d, clamp_report);
  return d;
}

// ---- OpenGL ---------------------------------------------------------------
// Texture/sampler-object parameters, already extracted by the bridge.
// Enum values are the GL ones. base_level/max_level are texture-only
// state (sampler objects pass 0/1000).
struct trt_gl_sampler_params {
  u32 min_filter;  // GL_NEAREST/LINEAR/*_MIPMAP_*
  u32 mag_filter;  // GL_NEAREST/LINEAR
  u32 wrap_s;
  u32 wrap_t;
  u32 wrap_r;
  u32 compare_mode;  // GL_NONE (0) or GL_COMPARE_REF_TO_TEXTURE 0x884E
  u32 compare_func;  // GL_NEVER..GL_ALWAYS 0x0200..0x0207
  float max_anisotropy;
  float lod_bias;
  float min_lod;
  float max_lod;
  i32 base_level;
  i32 max_level;
  float border_color[4];
  u32 srgb_decode;  // GL_DECODE_EXT 0x8A49 / GL_SKIP_DECODE_EXT 0x8A4A
  bool tex_is_srgb;
};

static inline u32 trt_gl_wrap_to_samp(u32 w, u32* rep) {
  switch (w) {
    case 0x2901: return TRT_SAMP_ADDR_WRAP;         // REPEAT
    case 0x8370: return TRT_SAMP_ADDR_MIRROR;       // MIRRORED_REPEAT
    case 0x812F: return TRT_SAMP_ADDR_CLAMP;        // CLAMP_TO_EDGE
    case 0x812D: return TRT_SAMP_ADDR_BORDER;       // CLAMP_TO_BORDER
    case 0x8743: return TRT_SAMP_ADDR_MIRROR_ONCE;  // MIRROR_CLAMP_TO_EDGE
    case 0x2900:  // legacy CLAMP: half-texel border blend has no D3D11
                  // equivalent; edge clamp avoids a black fringe with
                  // the default (0,0,0,0) border colour.
      *rep |= TRT_SAMP_CLAMP_LEGACY_CLAMP;
      return TRT_SAMP_ADDR_CLAMP;
    case 0x8742:  // MIRROR_CLAMP_EXT
    case 0x8912:  // MIRROR_CLAMP_TO_BORDER_EXT (border part lost)
      *rep |= TRT_SAMP_CLAMP_LEGACY_CLAMP;
      return TRT_SAMP_ADDR_MIRROR_ONCE;
    default:
      *rep |= TRT_SAMP_CLAMP_INVALID;
      return TRT_SAMP_ADDR_WRAP;
  }
}

static inline trt_sampler_desc trt_sampler_from_gl(
    const trt_gl_sampler_params& p, u32* clamp_report) {
  u32 rep = 0;
  trt_sampler_desc d = trt_sampler_desc_default();
  bool min_lin = true, mip_lin = true, mip_none = false;
  switch (p.min_filter) {
    case 0x2600: min_lin = false; mip_none = true; break;  // NEAREST
    case 0x2601: min_lin = true; mip_none = true; break;   // LINEAR
    case 0x2700: min_lin = false; mip_lin = false; break;  // NEAREST_MIPMAP_NEAREST
    case 0x2701: min_lin = true; mip_lin = false; break;   // LINEAR_MIPMAP_NEAREST
    case 0x2702: min_lin = false; mip_lin = true; break;   // NEAREST_MIPMAP_LINEAR
    case 0x2703: min_lin = true; mip_lin = true; break;    // LINEAR_MIPMAP_LINEAR
    default: rep |= TRT_SAMP_CLAMP_INVALID; break;
  }
  bool mag_lin = true;
  if (p.mag_filter == 0x2600) mag_lin = false;
  else if (p.mag_filter != 0x2601) rep |= TRT_SAMP_CLAMP_INVALID;
  const bool compare = p.compare_mode == 0x884Eu;
  if (p.compare_mode != 0 && !compare) rep |= TRT_SAMP_CLAMP_INVALID;
  trt_samp_detail::finish_filter(&d, min_lin, mag_lin, mip_lin, compare,
                                 p.max_anisotropy, &rep);
  d.addr_u = trt_gl_wrap_to_samp(p.wrap_s, &rep);
  d.addr_v = trt_gl_wrap_to_samp(p.wrap_t, &rep);
  d.addr_w = trt_gl_wrap_to_samp(p.wrap_r, &rep);
  d.mip_lod_bias = p.lod_bias;
  if (compare) {
    if (p.compare_func >= 0x0200u && p.compare_func <= 0x0207u) {
      // GL order NEVER,LESS,EQUAL,LEQUAL,GREATER,NOTEQUAL,GEQUAL,
      // ALWAYS matches the D3D11 order offset by one.
      d.compare_func = (p.compare_func - 0x0200u) + 1;
    } else {
      d.compare_func = TRT_SAMP_CMP_LESS_EQUAL;  // GL default
      rep |= TRT_SAMP_CLAMP_INVALID;
    }
  }
  for (int i = 0; i < 4; ++i) d.border_color[i] = p.border_color[i];
  // LOD range: GL min/max LOD plus the texture base/max level window.
  // D3D11 has no base-level sampler state (that is SRV state), so the
  // window is folded into the LOD clamp: magnification and the clamp
  // bounds are exact, but lambda is not shifted by base_level, so a
  // base>0 texture minifies from a sharper level than GL would pick.
  // Named via TRT_SAMP_CLAMP_BASE_LEVEL instead of silently dropped.
  float lo = p.min_lod, hi = p.max_lod;
  const float base = p.base_level > 0 ? (float)p.base_level : 0.0f;
  const float top = p.max_level < 1000 ? (float)p.max_level : 1000.0f;
  if (base > 0.0f || top < 1000.0f) rep |= TRT_SAMP_CLAMP_BASE_LEVEL;
  if (mip_none) {
    // Non-mipmapped min filter samples only the base level.
    lo = hi = base;
  } else {
    if (lo < base) lo = base;
    if (hi > top) hi = top;
    if (hi < base) hi = base;
  }
  d.min_lod = lo;
  d.max_lod = hi;
  if (p.srgb_decode == 0x8A4Au && p.tex_is_srgb)
    d.flags |= TRT_SAMP_F_SRGB_SKIP_DECODE;
  trt_sampler_normalize(&d, &rep);
  d = trt_sampler_apply_srgb_border(d, p.tex_is_srgb, &rep);
  if (clamp_report) *clamp_report |= rep;
  return d;
}

#endif  // TIRAMISU_SAMPLER_STATE_H
