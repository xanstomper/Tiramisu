// tiramisu/src/trt/bridge_gdiplus.cpp
// gdiplus.dll bridge — the GDI+ 2D flat API (GpStatus contract).
//
// Consumers: desktop applications (launchers, installers, .NET/WinForms UI).
// Until now every draw call was RECORDED and the surface stayed blank, so a
// GDI+ app "ran" and painted nothing. The GDI raster surface
// (src/trt/gdi_raster.cpp) exists now, so this bridge RENDERS:
//   Graphics   holds the HDC it was created from (FromHDC / FromHDCEx /
//              FromHWND) plus a translate offset (GdipTranslateTransform).
//   Brush/Pen  keep their ARGB colour and pen width; alpha really blends.
//   Bitmap     keeps ARGB pixels (from Scan0 or blank), supports Get/SetPixel,
//              LockBits and is blitted by DrawImage*.
//   Path       keeps a display list (rect/ellipse/line/arc) so FillPath and
//              DrawPath replay it.
//   Text       GdipDrawString/GdipMeasureString lay out with the requested em
//              size using the embedded coverage font (word wrap, '\n').
//
// Honest limits, logged by name, never silent:
//   - AC per-pixel alpha is applied per source pixel (GDI+ bitmaps carry it);
//     text is drawn with a single alpha.
//   - Anti-aliasing/smoothing and interpolation modes are accepted but the
//     rasterizer is analytic (no AA), logged once.
//   - The world transform is a full affine matrix (translate/scale/rotate/
//     multiply/invert); shapes, paths and polygons are transformed vertex by
//     vertex. Bitmaps and glyphs are only placed by the transformed origin
//     when the matrix has rotation/skew (named), 1:1 sampled otherwise.
//   - Region/ImageAttributes colour matrices are stored, not applied.
//   - GdipSetClipRectI is applied to the raster (all CombineModes);
//     GdipResetClip restores the full surface.
#include "bridge_gdiplus.h"
#include "bridge_gdi.h"
#include "bridge_img.h"
#include "gdi_raster.h"
#include "thunk.h"
#include "trt.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmath>
#include <mutex>
#include <vector>

extern "C" void* TRT_STDCALL trt_GetDC(void* hwnd);

namespace {

void gp_log(const char* s) { trt_core_log(s); }

void gp_logf(const char* fmt, ...) {
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  trt_core_log(line);
}

// ---- object table -------------------------------------------------------
enum gp_type {
  GP_NONE = 0,
  GP_GRAPHICS,
  GP_BRUSH,
  GP_PEN,
  GP_PATH,
  GP_IMAGE,
  GP_ATTRS,
  GP_FONT,
  GP_FORMAT,
  GP_MATRIX,
  GP_PALETTE,
  GP_REGION,
};

struct gp_op {
  int kind;      // 0 rect, 1 ellipse, 2 line, 3 arc, 4 polygon
  i32 i[8];
  u32 argb;
  std::vector<i32> pts;
};

struct gp_obj {
  gp_type type = GP_NONE;
  void* hdc = nullptr;  // graphics
  u32 argb = 0xFF000000u;
  float width = 1.0f;   // pen width / font em size
  i32 w = 0, h = 0, stride = 0;
  u32* bits = nullptr;  // image pixels (ARGB)
  bool owns_bits = false;
  // World transform, row-vector form [a b; c d; e f]:
  //   x' = x*a + y*c + e,  y' = x*b + y*d + f
  float m[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
  std::vector<gp_op> ops;      // path display list
  i32 smoothing = 0;                 // GdipSetSmoothingMode state
  float clip[4] = {0, 0, 0, 0};      // GdipSetClipRectI state (x, y, w, h)
  bool has_clip = false;
  trt_raster::clip_state clip_st;     // applied raster clip (bounds+mask)
  u32 argb2 = 0;                     // line brush: second colour
  float brush_angle = 0.0f;          // line brush: gradient angle
  i32 brush_rect[4] = {0, 0, 0, 0};  // line brush: bounding rect
  bool brush_gradient = false;
  i32 dash_style = 0;   // pen: DashStyle
  i32 align = 0;        // string format: StringAlignment
  i32 line_align = 0;   // string format: line alignment
  i32 interp = 0;       // graphics: InterpolationMode
  float color_matrix[25] = {1,0,0,0,0, 0,1,0,0,0, 0,0,1,0,0,
                            0,0,0,1,0, 0,0,0,0,1};  // image attrs
  bool has_color_matrix = false;
  i32 wrap_mode = 4;    // image attrs: WrapMode (default Clamp)
  u32 wrap_color = 0;
  i32 page_unit = 0;    // UnitWorld=0, UnitPixel=2
  float page_scale = 1.0f;
  i32 pixel_offset = 0;
  i32 compositing_mode = 0;
  i32 compositing_quality = 0;
  i32 text_hint = 0;
  i32 pen_mode = 0;
  i32 hatch_style = 0;
  i32 path_fill_mode = 0;  // FillModeAlternate=0, FillModeWinding=1
  i32 fmt_flags = 0;
  i32 fmt_trimming = 0;
  i32 font_style = 0;
  i32 font_unit = 2;       // UnitPixel
  bool rgn_empty = false;
  bool rgn_infinite = true;
  float rgn_rect[4] = {0.0f, 0.0f, 0.0f, 0.0f};  // x, y, w, h
};

constexpr size_t kMaxObjects = 512;
gp_obj* g_objects[kMaxObjects];
std::mutex g_obj_mu;
size_t g_object_count = 0;

gp_obj* obj_new(gp_type type) {
  std::lock_guard<std::mutex> lk(g_obj_mu);
  for (size_t i = 0; i < kMaxObjects; ++i) {
    if (!g_objects[i]) {
      gp_obj* o = new gp_obj();
      o->type = type;
      g_objects[i] = o;
      ++g_object_count;
      return o;
    }
  }
  gp_logf("gdiplus: object table full (%zu) -> OutOfMemory", kMaxObjects);
  return nullptr;
}

gp_obj* obj_get(void* token, gp_type type) {
  if (!token) return nullptr;
  std::lock_guard<std::mutex> lk(g_obj_mu);
  for (size_t i = 0; i < kMaxObjects; ++i) {
    if (g_objects[i] == token) {
      gp_obj* o = g_objects[i];
      if (type != GP_NONE && o->type != type) return nullptr;
      return o;
    }
  }
  return nullptr;
}

void obj_delete(void* token) {
  if (!token) return;
  std::lock_guard<std::mutex> lk(g_obj_mu);
  for (size_t i = 0; i < kMaxObjects; ++i) {
    if (g_objects[i] == token) {
      gp_obj* o = g_objects[i];
      if (o->owns_bits) free(o->bits);
      delete o;
      g_objects[i] = nullptr;
      if (g_object_count) --g_object_count;
      return;
    }
  }
}

// ---- helpers ------------------------------------------------------------
inline i32 f2i(float v) {
  // float->int is undefined for NaN/Inf or out-of-range values.
  if (!std::isfinite(v)) return 0;
  if (v >= 2147483647.0f) return 2147483647;
  if (v <= -2147483648.0f) return (-2147483647 - 1);
  return (i32)floorf(v);
}

// ---- affine transform helpers ------------------------------------------
// Row-vector matrices like GDI+: point' = [x y 1] * [[a b],[c d],[e f]].
inline void mat_identity(float* m) {
  m[0] = 1.0f; m[1] = 0.0f; m[2] = 0.0f; m[3] = 1.0f; m[4] = 0.0f; m[5] = 0.0f;
}

// out = a * b: b is applied first, then a (GDI+ MatrixOrderPrepend).
inline void mat_mul(const float* a, const float* b, float* out) {
  float r[6];
  r[0] = a[0] * b[0] + a[2] * b[1];
  r[1] = a[1] * b[0] + a[3] * b[1];
  r[2] = a[0] * b[2] + a[2] * b[3];
  r[3] = a[1] * b[2] + a[3] * b[3];
  r[4] = a[0] * b[4] + a[2] * b[5] + a[4];
  r[5] = a[1] * b[4] + a[3] * b[5] + a[5];
  memcpy(out, r, sizeof(r));
}

inline void gp_xf(const gp_obj* g, float x, float y, float* ox, float* oy) {
  *ox = x * g->m[0] + y * g->m[2] + g->m[4];
  *oy = x * g->m[1] + y * g->m[3] + g->m[5];
}

// No rotation or skew: every axis-aligned GDI+ shape keeps its raster path.
inline bool gp_axis(const gp_obj* g) {
  return fabsf(g->m[1]) < 1e-6f && fabsf(g->m[2]) < 1e-6f;
}

// Transform an (x,y,w,h) box and report its bounding box.
void gp_box(const gp_obj* g, i32 x, i32 y, i32 w, i32 h, i32* l, i32* t,
            i32* r, i32* b) {
  float xs[4], ys[4];
  const float cx[4] = {(float)x, (float)(x + w), (float)(x + w), (float)x};
  const float cy[4] = {(float)y, (float)y, (float)(y + h), (float)(y + h)};
  for (int i = 0; i < 4; ++i) gp_xf(g, cx[i], cy[i], &xs[i], &ys[i]);
  float mnx = xs[0], mxx = xs[0], mny = ys[0], mxy = ys[0];
  for (int i = 1; i < 4; ++i) {
    if (xs[i] < mnx) mnx = xs[i];
    if (xs[i] > mxx) mxx = xs[i];
    if (ys[i] < mny) mny = ys[i];
    if (ys[i] > mxy) mxy = ys[i];
  }
  *l = f2i(mnx);
  *t = f2i(mny);
  *r = f2i(mxx + 0.5f);
  *b = f2i(mxy + 0.5f);
}

// Transformed quad of an (x,y,w,h) box, in TL/TR/BR/BL order.
void gp_quad(const gp_obj* g, i32 x, i32 y, i32 w, i32 h, i32* out) {
  const float cx[4] = {(float)x, (float)(x + w), (float)(x + w), (float)x};
  const float cy[4] = {(float)y, (float)y, (float)(y + h), (float)(y + h)};
  for (int i = 0; i < 4; ++i) {
    float px, py;
    gp_xf(g, cx[i], cy[i], &px, &py);
    out[i * 2] = (i32)floorf(px + 0.5f);
    out[i * 2 + 1] = (i32)floorf(py + 0.5f);
  }
}

// Flattened transformed arc/pie (GDI+ degrees, clockwise on screen).
void gp_arc_pts(const gp_obj* g, i32 x, i32 y, i32 w, i32 h, float start,
                float sweep, bool pie, std::vector<i32>& out) {
  const float cx = (float)x + (float)w / 2.0f;
  const float cy = (float)y + (float)h / 2.0f;
  const float rx = (float)w / 2.0f, ry = (float)h / 2.0f;
  const float a0 = start * 3.14159265358979f / 180.0f;
  const float a1 = (start + sweep) * 3.14159265358979f / 180.0f;
  int steps = (int)(fabsf(sweep) / 6.0f) + 2;
  if (steps < 2) steps = 2;
  if (steps > 180) steps = 180;
  out.clear();
  for (int i = 0; i <= steps; ++i) {
    const float a = a0 + (a1 - a0) * (float)i / (float)steps;
    float px, py;
    gp_xf(g, cx + rx * cosf(a), cy + ry * sinf(a), &px, &py);
    out.push_back((i32)floorf(px + 0.5f));
    out.push_back((i32)floorf(py + 0.5f));
  }
  if (pie) {
    float px, py;
    gp_xf(g, cx, cy, &px, &py);
    out.push_back((i32)floorf(px + 0.5f));
    out.push_back((i32)floorf(py + 0.5f));
  }
}

// Flattened transformed ellipse outline (48 segments) for rotated/skewed draws.
void gp_ellipse_pts(const gp_obj* g, i32 x, i32 y, i32 w, i32 h,
                    std::vector<i32>& out) {
  const float cx = (float)x + (float)w / 2.0f;
  const float cy = (float)y + (float)h / 2.0f;
  const float rx = (float)w / 2.0f, ry = (float)h / 2.0f;
  const int steps = 48;
  out.clear();
  out.reserve((size_t)steps * 2);
  for (int i = 0; i < steps; ++i) {
    const float a = 6.28318530718f * (float)i / (float)steps;
    float px, py;
    gp_xf(g, cx + rx * cosf(a), cy + ry * sinf(a), &px, &py);
    out.push_back((i32)floorf(px + 0.5f));
    out.push_back((i32)floorf(py + 0.5f));
  }
}

void log_once(const char* what) {
  static const char* seen[24];
  static size_t n = 0;
  for (size_t i = 0; i < n; ++i)
    if (strcmp(seen[i], what) == 0) return;
  if (n < 24) seen[n++] = what;
  gp_logf("gdiplus: %s (named)", what);
}

// Text layout with the embedded 8x16 coverage font, scaled to `em`.
int draw_text_em(void* hdc, i32 x, i32 y, const u16* text, i32 len, i32 em,
                 u32 argb, i32 wrap_w) {
  if (!hdc || !text || len <= 0) return 0;
  if (em < 8) em = 8;
  const i32 cell_h = em;
  i32 adv = em / 2;
  if (adv < 4) adv = 4;
  trt_raster::text_style st;
  st.fg = ((argb & 0xFFu) << 16) | (argb & 0xFF00u) | ((argb >> 16) & 0xFFu);
  st.bg = 0;
  st.bk_mode = 1;  // TRANSPARENT
  st.align = 0;
  st.height = cell_h;
  st.advance = adv;
  st.ascent = (cell_h * 13) / 16;
  st.italic = false;
  st.underline = false;
  st.strikeout = false;
  st.dx = nullptr;
  st.alpha = (u8)(argb >> 24);
  i32 line = 0;
  i32 i = 0;
  while (i < len) {
    // Collect one line, honouring '\n' and (when wrap_w > 0) word wrap.
    i32 end = i;
    while (end < len && text[end] != '\n') ++end;
    i32 start = i;
    while (start < end || start == i) {
      i32 take = end - start;
      if (wrap_w > 0 && take * adv > wrap_w) {
        take = wrap_w / adv;
        if (take < 1) take = 1;
        i32 brk = take;
        for (i32 k = take; k > 0; --k)
          if (text[start + k - 1] == ' ') { brk = k - 1; break; }
        if (brk > 0) take = brk;
      }
      if (take > 0)
        trt_raster::text(hdc, x, y + line * cell_h, text + start, take, st);
      ++line;
      start += take;
      while (start < end && text[start] == ' ') ++start;
      if (take <= 0) break;
    }
    if (end >= len) break;
    i = end + 1;
    if (i >= len) ++line;
  }
  return line;
}

i32 measure_text_em(const u16* text, i32 len, i32 em, i32 wrap_w, i32* lines) {
  if (em < 8) em = 8;
  i32 adv = em / 2;
  if (adv < 4) adv = 4;
  i32 widest = 0, line = 1, run = 0;
  for (i32 i = 0; i < len; ++i) {
    if (text[i] == '\n') {
      if (run > widest) widest = run;
      run = 0;
      ++line;
      continue;
    }
    run += adv;
    if (wrap_w > 0 && run > wrap_w) {
      if (run - adv > widest) widest = run - adv;
      run = adv;
      ++line;
    }
  }
  if (run > widest) widest = run;
  if (lines) *lines = line;
  return widest;
}

void blit_image(gp_obj* g, gp_obj* img, i32 dx, i32 dy, i32 dw, i32 dh,
                i32 sx, i32 sy, i32 sw, i32 sh, gp_obj* attrs = nullptr) {
  if (!g || !g->hdc || !img || !img->bits || img->w <= 0 || img->h <= 0) return;
  if (dw <= 0 || dh <= 0) return;
  if (sw <= 0) sw = img->w;
  if (sh <= 0) sh = img->h;
  // Crop the source rectangle into a temporary buffer, then scale-blit it.
  u32* crop = (u32*)malloc(sizeof(u32) * (size_t)sw * (size_t)sh);
  if (!crop) return;
  const i32 wrap = attrs ? attrs->wrap_mode : 4;
  auto wrap_coord = [](i32 v, i32 n, bool flip) {
    if (n <= 0) return 0;
    if (!flip) {
      v %= n;
      return v < 0 ? v + n : v;
    }
    const i32 period = 2 * n;
    v %= period;
    if (v < 0) v += period;
    return v < n ? v : period - 1 - v;
  };
  for (i32 y = 0; y < sh; ++y) {
    for (i32 x = 0; x < sw; ++x) {
      i32 ix = sx + x, iy = sy + y;
      if (wrap == 4) {  // Clamp: outside is transparent
        crop[(size_t)y * (size_t)sw + (size_t)x] =
            (ix >= 0 && iy >= 0 && ix < img->w && iy < img->h)
                ? img->bits[(size_t)iy * (size_t)img->stride / 4 + (size_t)ix]
                : 0;
      } else {  // Tile / TileFlipX / TileFlipY / TileFlipXY
        ix = wrap_coord(ix, img->w, wrap == 1 || wrap == 3);
        iy = wrap_coord(iy, img->h, wrap == 2 || wrap == 3);
        crop[(size_t)y * (size_t)sw + (size_t)x] =
            img->bits[(size_t)iy * (size_t)img->stride / 4 + (size_t)ix];
      }
    }
  }
  if (attrs && attrs->has_color_matrix) {
    const float* m = attrs->color_matrix;
    for (i32 i = 0; i < sw * sh; ++i) {
      const u32 px = crop[i];
      const float in[5] = {(float)((px >> 16) & 0xFF) / 255.0f,
                           (float)((px >> 8) & 0xFF) / 255.0f,
                           (float)(px & 0xFF) / 255.0f,
                           (float)((px >> 24) & 0xFF) / 255.0f, 1.0f};
      u32 out = 0;
      const int shifts[4] = {16, 8, 0, 24};
      for (int ch = 0; ch < 4; ++ch) {
        float v = 0;
        for (int k = 0; k < 5; ++k) v += in[k] * m[k * 5 + ch];
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        out |= (u32)(v * 255.0f + 0.5f) << shifts[ch];
      }
      crop[i] = out;
    }
  }
  const bool bilinear = g->interp == 3 || g->interp == 4 || g->interp == 6 ||
                        g->interp == 7;
  if (g->interp == 4 || g->interp == 7)
    log_once("InterpolationMode Bicubic renders bilinear");
  if (gp_axis(g)) {
    i32 l, t, r, bo;
    gp_box(g, dx, dy, dw, dh, &l, &t, &r, &bo);
    if (bilinear)
      trt_raster::image_bgra_bilinear(g->hdc, l, t, r - l, bo - t, crop, sw,
                                      sw, sh, 255);
    else
      trt_raster::image_bgra(g->hdc, l, t, r - l, bo - t, crop, sw, sw, sh,
                             255);
  } else {
    // Rotated/skewed bitmaps would need per-pixel inverse sampling; draw at
    // the transformed bounding box and name the gap.
    log_once("DrawImage under rotation/skew draws the transformed bounding box "
             "(per-pixel inverse sampling not implemented)");
    i32 l, t, r, bo;
    gp_box(g, dx, dy, dw, dh, &l, &t, &r, &bo);
    trt_raster::image_bgra(g->hdc, l, t, r - l, bo - t, crop, sw, sw, sh, 255);
  }
  free(crop);
}

}  // namespace

extern "C" {

// ---- lifecycle ----------------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdiplusStartup(u64* token, const void* input,
                                         void* output) {
  (void)input;
  (void)output;
  if (token) *token = 0xB07C0001ull;
  gp_log("gdiplus: GdiplusStartup -> Ok (token 0xB07C0001, rendering on the DC surface)");
  return 0;
}

void TRT_GUEST_ABI gdiplus_GdiplusShutdown(u64 token) {
  gp_logf("gdiplus: GdiplusShutdown(0x%llx)", (unsigned long long)token);
}

void* TRT_GUEST_ABI gdiplus_GdipAlloc(u32 size) {
  return malloc(size ? size : 1);
}

void TRT_GUEST_ABI gdiplus_GdipFree(void* mem) { free(mem); }

// ---- graphics -----------------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdipCreateFromHDC(void* hdc, void** graphics) {
  if (!graphics) return 2;
  gp_obj* g = obj_new(GP_GRAPHICS);
  if (!g) return 3;
  g->hdc = hdc;
  *graphics = g;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCreateFromHDCEx(void* hdc, i32 x, i32 y, i32 w,
                                              i32 h, void** graphics) {
  (void)x;
  (void)y;
  (void)w;
  (void)h;
  return gdiplus_GdipCreateFromHDC(hdc, graphics);
}

i32 TRT_GUEST_ABI gdiplus_GdipCreateFromHWND(void* hwnd, void** graphics) {
  if (!graphics) return 2;
  void* hdc = trt_GetDC(hwnd);
  gp_obj* g = obj_new(GP_GRAPHICS);
  if (!g) return 3;
  g->hdc = hdc;
  *graphics = g;
  gp_logf("gdiplus: GdipCreateFromHWND(hwnd=%p) -> hdc=%p",
          (void*)hwnd, hdc);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDeleteGraphics(void* graphics) {
  obj_delete(graphics);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetDC(void* graphics, void** hdc) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !hdc) return 2;
  *hdc = g->hdc;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipReleaseDC(void* graphics, void* hdc) {
  (void)hdc;
  return obj_get(graphics, GP_GRAPHICS) ? 0 : 2;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetDpiX(void* graphics, float* dpi) {
  (void)graphics;
  if (!dpi) return 2;
  *dpi = 96.0f;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetDpiY(void* graphics, float* dpi) {
  return gdiplus_GdipGetDpiX(graphics, dpi);
}

// Apply `t` to the graphics world transform. MatrixOrderPrepend (0) means the
// current transform runs first and `t` after it; Append (1) is the reverse.
static void gp_apply(gp_obj* g, const float* t, i32 order) {
  float out[6];
  if (order == 0) mat_mul(t, g->m, out);
  else mat_mul(g->m, t, out);
  memcpy(g->m, out, sizeof(out));
}

i32 TRT_GUEST_ABI gdiplus_GdipTranslateTransform(void* graphics, float dx,
                                                 float dy, i32 order) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  float t[6];
  mat_identity(t);
  t[4] = dx;
  t[5] = dy;
  gp_apply(g, t, order);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipResetTransform(void* graphics) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  mat_identity(g->m);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipScaleTransform(void* graphics, float sx,
                                             float sy, i32 order) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  float t[6];
  mat_identity(t);
  t[0] = sx;
  t[3] = sy;
  gp_apply(g, t, order);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipRotateTransform(void* graphics, float angle,
                                              i32 order) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  const float rad = angle * 3.14159265358979f / 180.0f;
  const float c = cosf(rad), sn = sinf(rad);
  float t[6];
  mat_identity(t);
  t[0] = c;   // x' = x*cos - y*sin
  t[1] = sn;  // y' = x*sin + y*cos
  t[2] = -sn;
  t[3] = c;
  gp_apply(g, t, order);
  return 0;
}

// ---- matrix objects -----------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdipCreateMatrix(void** matrix) {
  if (!matrix) return 2;
  gp_obj* m = obj_new(GP_MATRIX);
  if (!m) return 3;
  mat_identity(m->m);
  *matrix = m;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCreateMatrix2(float a, float b, float c, float d,
                                            float e, float f, void** matrix) {
  i32 st = gdiplus_GdipCreateMatrix(matrix);
  if (st != 0) return st;
  gp_obj* m = obj_get(*matrix, GP_MATRIX);
  if (!m) return 2;
  m->m[0] = a; m->m[1] = b; m->m[2] = c;
  m->m[3] = d; m->m[4] = e; m->m[5] = f;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCloneMatrix(void* matrix, void** clone) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m || !clone) return 2;
  return gdiplus_GdipCreateMatrix2(m->m[0], m->m[1], m->m[2], m->m[3], m->m[4],
                                   m->m[5], clone);
}

i32 TRT_GUEST_ABI gdiplus_GdipDeleteMatrix(void* matrix) {
  if (obj_get(matrix, GP_MATRIX)) obj_delete(matrix);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetMatrixElements(void* matrix, float a, float b,
                                                float c, float d, float e,
                                                float f) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m) return 2;
  m->m[0] = a; m->m[1] = b; m->m[2] = c;
  m->m[3] = d; m->m[4] = e; m->m[5] = f;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetMatrixElements(void* matrix, float* out) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m || !out) return 2;
  memcpy(out, m->m, sizeof(m->m));
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipMultiplyMatrix(void* matrix, void* matrix2,
                                             i32 order) {
  gp_obj* a = obj_get(matrix, GP_MATRIX);
  gp_obj* b = obj_get(matrix2, GP_MATRIX);
  if (!a || !b) return 2;
  float out[6];
  // Prepend: this transform applies first, matrix2 after it.
  if (order == 0) mat_mul(b->m, a->m, out);
  else mat_mul(a->m, b->m, out);
  memcpy(a->m, out, sizeof(out));
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipTranslateMatrix(void* matrix, float dx, float dy,
                                              i32 order) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m) return 2;
  float t[6];
  mat_identity(t);
  t[4] = dx;
  t[5] = dy;
  float out[6];
  if (order == 0) mat_mul(t, m->m, out);
  else mat_mul(m->m, t, out);
  memcpy(m->m, out, sizeof(out));
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipScaleMatrix(void* matrix, float sx, float sy,
                                          i32 order) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m) return 2;
  float t[6];
  mat_identity(t);
  t[0] = sx;
  t[3] = sy;
  float out[6];
  if (order == 0) mat_mul(t, m->m, out);
  else mat_mul(m->m, t, out);
  memcpy(m->m, out, sizeof(out));
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipRotateMatrix(void* matrix, float angle,
                                           i32 order) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m) return 2;
  const float rad = angle * 3.14159265358979f / 180.0f;
  const float c = cosf(rad), sn = sinf(rad);
  float t[6];
  mat_identity(t);
  t[0] = c; t[1] = sn; t[2] = -sn; t[3] = c;
  float out[6];
  if (order == 0) mat_mul(t, m->m, out);
  else mat_mul(m->m, t, out);
  memcpy(m->m, out, sizeof(out));
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipInvertMatrix(void* matrix) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m) return 2;
  const float det = m->m[0] * m->m[3] - m->m[1] * m->m[2];
  if (fabsf(det) < 1e-12f) {
    gp_logf("gdiplus: GdipInvertMatrix on a singular matrix -> InvalidParameter");
    return 4;
  }
  const float ia = m->m[3] / det, ib = -m->m[1] / det;
  const float ic = -m->m[2] / det, id = m->m[0] / det;
  const float ie = -(ia * m->m[4] + ic * m->m[5]);
  const float iff = -(ib * m->m[4] + id * m->m[5]);
  m->m[0] = ia; m->m[1] = ib; m->m[2] = ic;
  m->m[3] = id; m->m[4] = ie; m->m[5] = iff;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipTransformMatrixPoints(void* matrix, void* pts,
                                                    i32 count) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m || !pts || count < 0) return 2;
  float* p = (float*)pts;
  for (i32 i = 0; i < count; ++i) {
    const float x = p[i * 2], y = p[i * 2 + 1];
    p[i * 2] = x * m->m[0] + y * m->m[2] + m->m[4];
    p[i * 2 + 1] = x * m->m[1] + y * m->m[3] + m->m[5];
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetWorldTransform(void* graphics, void* matrix) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!g || !m) return 2;
  memcpy(g->m, m->m, sizeof(g->m));
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetWorldTransform(void* graphics, void* matrix) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!g || !m) return 2;
  memcpy(m->m, g->m, sizeof(m->m));
  return 0;
}

// Row-vector compose: out = a then b (p' = (p.a).b).
void gp_mat_mul(const float* a, const float* b, float* out) {
  out[0] = a[0] * b[0] + a[1] * b[2];
  out[1] = a[0] * b[1] + a[1] * b[3];
  out[2] = a[2] * b[0] + a[3] * b[2];
  out[3] = a[2] * b[1] + a[3] * b[3];
  out[4] = a[4] * b[0] + a[5] * b[2] + b[4];
  out[5] = a[4] * b[1] + a[5] * b[3] + b[5];
}

// Graphics state (GdipSaveGraphics/GdipRestoreGraphics): the transform,
// smoothing mode and clip rect are the state this bridge tracks.
struct gp_state {
  bool used = false;
  float m[6] = {1, 0, 0, 1, 0, 0};
  i32 smoothing = 0;
  float clip[4] = {0, 0, 0, 0};
  bool has_clip = false;
  trt_raster::clip_state clip_st;
};
gp_state g_gp_states[256];

i32 TRT_GUEST_ABI gdiplus_GdipSaveGraphics(void* graphics, u32* state) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !state) return 2;
  std::lock_guard<std::mutex> lk(g_obj_mu);
  for (int i = 0; i < 256; ++i) {
    if (!g_gp_states[i].used) {
      gp_state& s = g_gp_states[i];
      s.used = true;
      memcpy(s.m, g->m, sizeof(s.m));
      s.smoothing = g->smoothing;
      memcpy(s.clip, g->clip, sizeof(s.clip));
      s.has_clip = g->has_clip;
      s.clip_st = g->clip_st;
      *state = (u32)(i + 1);
      return 0;
    }
  }
  return 3;  // state table full
}

i32 TRT_GUEST_ABI gdiplus_GdipRestoreGraphics(void* graphics, u32 state) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || state == 0 || state > 256) return 2;
  std::lock_guard<std::mutex> lk(g_obj_mu);
  if (!g_gp_states[state - 1].used) return 2;
  const gp_state& s = g_gp_states[state - 1];
  memcpy(g->m, s.m, sizeof(g->m));
  g->smoothing = s.smoothing;
  memcpy(g->clip, s.clip, sizeof(g->clip));
  g->has_clip = s.has_clip;
  g->clip_st = s.clip_st;
  if (g->hdc && g->clip_st.valid)
    trt_raster::clip_restore(g->hdc, g->clip_st);
  return 0;
}

// MatrixOrder: 0 = Prepend (new op first), 1 = Append (new op last).
i32 TRT_GUEST_ABI gdiplus_GdipRotateWorldTransform(void* graphics,
                                                   float angle, i32 order) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  const float rad = angle * 3.14159265358979323846f / 180.0f;
  const float c = cosf(rad), s = sinf(rad);
  const float r[6] = {c, s, -s, c, 0.0f, 0.0f};
  float out[6];
  if (order == 0) gp_mat_mul(r, g->m, out);
  else gp_mat_mul(g->m, r, out);
  memcpy(g->m, out, sizeof(out));
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipTranslateWorldTransform(void* graphics,
                                                      float dx, float dy,
                                                      i32 order) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  const float t[6] = {1.0f, 0.0f, 0.0f, 1.0f, dx, dy};
  float out[6];
  if (order == 0) gp_mat_mul(t, g->m, out);
  else gp_mat_mul(g->m, t, out);
  memcpy(g->m, out, sizeof(out));
  return 0;
}

// GdipSetClipRectI: the clip is APPLIED to the DC raster surface (the
// same per-pixel mask GDI clipping uses), honouring CombineMode
// 0 Replace, 1 Intersect, 2 Union, 3 Xor, 4 Exclude, 5 Complement.
// The rect is world-space: axis-aligned transforms are exact; under
// rotation/skew the transformed quad is clipped as a path mask for
// Replace/Intersect and the bounding box for the other modes (named).
i32 TRT_GUEST_ABI gdiplus_GdipSetClipRectI(void* graphics, i32 x, i32 y,
                                           i32 w, i32 h, i32 mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  if (mode < 0 || mode > 5) return 2;
  if (!g->hdc) return 2;
  using trt_raster::clip_op;
  const clip_op op = mode == 0 ? clip_op::replace
                     : mode == 1 ? clip_op::intersect
                     : mode == 2 ? clip_op::union_
                     : mode == 3 ? clip_op::xor_
                     : mode == 4 ? clip_op::diff
                                 : clip_op::complement;
  if (!gp_axis(g) && (mode == 0 || mode == 1)) {
    i32 quad[8];
    gp_quad(g, x, y, w, h, quad);
    const int counts[1] = {4};
    if (!trt_raster::clip_path(g->hdc, quad, counts, 1, 2, mode == 1))
      return 3;
  } else {
    if (!gp_axis(g))
      log_once("GdipSetClipRectI under rotation/skew: bounding-box clip "
               "for Union/Xor/Exclude/Complement");
    i32 l, t, r, b;
    gp_box(g, x, y, w, h, &l, &t, &r, &b);
    if (trt_raster::clip_rect_op(g->hdc, l, t, r, b, op) < 0) return 3;
  }
  g->clip[0] = (float)x;
  g->clip[1] = (float)y;
  g->clip[2] = (float)w;
  g->clip[3] = (float)h;
  g->has_clip = true;
  trt_raster::clip_snapshot(g->hdc, &g->clip_st);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipResetClip(void* graphics) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !g->hdc) return 2;
  const i32 w = trt_raster::width(g->hdc), h = trt_raster::height(g->hdc);
  trt_raster::set_clip(g->hdc, 0, 0, w, h);
  trt_raster::clear_mask(g->hdc);
  g->has_clip = false;
  g->clip[0] = g->clip[1] = g->clip[2] = g->clip[3] = 0;
  trt_raster::clip_snapshot(g->hdc, &g->clip_st);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetSmoothingMode(void* graphics, i32* mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !mode) return 2;
  *mode = g->smoothing;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetMatrixLastStatus(void* matrix) {
  return obj_get(matrix, GP_MATRIX) ? 0 : 2;
}

// CoordinateSpace: 0 = World, 1 = Page, 2 = Device. The world transform is the
// only one that exists here, so world->device transforms apply it.
i32 TRT_GUEST_ABI gdiplus_GdipTransformPoints(void* graphics, i32 dest_space,
                                              i32 src_space, void* pts,
                                              i32 count) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !pts || count < 0) return 2;
  const bool world_to_device = (src_space == 0 && dest_space != 0);
  if (!world_to_device) return 0;  // device/page are the same space here
  float* p = (float*)pts;
  for (i32 i = 0; i < count; ++i) {
    float x, y;
    gp_xf(g, p[i * 2], p[i * 2 + 1], &x, &y);
    p[i * 2] = x;
    p[i * 2 + 1] = y;
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetPageUnit(void* graphics, i32 unit) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  g->page_unit = unit;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetSmoothingMode(void* graphics, i32 mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  g->smoothing = mode;
  if (mode != 0) log_once("GdipSetSmoothingMode: analytic rasterizer has no AA");
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetInterpolationMode(void* graphics, i32 mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  g->interp = mode;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetPixelOffsetMode(void* graphics, i32 mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  g->pixel_offset = mode;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetCompositingMode(void* graphics, i32 mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  g->compositing_mode = mode;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetCompositingQuality(void* graphics, i32 mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  g->compositing_quality = mode;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetTextRenderingHint(void* graphics, i32 hint) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  g->text_hint = hint;
  return 0;
}

// ---- brushes / pens -----------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdipCreateSolidFill(u32 argb, void** brush) {
  if (!brush) return 2;
  gp_obj* b = obj_new(GP_BRUSH);
  if (!b) return 3;
  b->argb = argb;
  *brush = b;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetSolidFillColor(void* brush, u32 argb) {
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!b) return 2;
  b->argb = argb;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetSolidFillColor(void* brush, u32* argb) {
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!b || !argb) return 2;
  *argb = b->argb;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDeleteBrush(void* brush) {
  obj_delete(brush);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCloneBrush(void* brush, void** clone) {
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!b || !clone) return 2;
  gp_obj* c = obj_new(GP_BRUSH);
  if (!c) return 3;
  c->argb = b->argb;
  *clone = c;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCreatePen1(u32 argb, float width, i32 unit,
                                         void** pen) {
  (void)unit;
  if (!pen) return 2;
  gp_obj* p = obj_new(GP_PEN);
  if (!p) return 3;
  p->argb = argb;
  p->width = width > 0.0f ? width : 1.0f;
  *pen = p;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCreatePen2(void* brush, float width, i32 unit,
                                         void** pen) {
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!b) return 2;
  return gdiplus_GdipCreatePen1(b->argb, width, unit, pen);
}

i32 TRT_GUEST_ABI gdiplus_GdipDeletePen(void* pen) {
  obj_delete(pen);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetPenColor(void* pen, u32 argb) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p) return 2;
  p->argb = argb;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetPenWidth(void* pen, float width) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p) return 2;
  p->width = width > 0.0f ? width : 1.0f;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetPenEndCap(void* pen, i32 cap) {
  (void)pen;
  (void)cap;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetPenStartCap(void* pen, i32 cap) {
  (void)pen;
  (void)cap;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetPenLineJoin(void* pen, i32 join) {
  (void)pen;
  (void)join;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetPenDashStyle(void* pen, i32 style) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p) return 2;
  if (style < 0 || style > 4) return 2;
  p->dash_style = style;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetPenLineCap197819(void* pen, i32 cap, i32 join,
                                                  i32 miter) {
  (void)pen;
  (void)cap;
  (void)join;
  (void)miter;
  return 0;
}

// ---- shapes -------------------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdipFillRectangleI(void* graphics, void* brush, i32 x,
                                             i32 y, i32 w, i32 h) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!g || !b) return 2;
  if (gp_axis(g)) {
    i32 l, t, r, bo;
    gp_box(g, x, y, w, h, &l, &t, &r, &bo);
    if (b->brush_gradient)
      trt_raster::gradient_angle(g->hdc, l, t, r, bo, b->argb, b->argb2,
                                 b->brush_angle);
    else
      trt_raster::fill_argb(g->hdc, l, t, r, bo, b->argb);
  } else {
    i32 q[8];
    gp_quad(g, x, y, w, h, q);
    trt_raster::polygon_argb(g->hdc, q, 4, b->argb, 1, true);
    if (b->brush_gradient)
      log_once("gradient brush under rotation/skew fills start colour");
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipFillRectangle(void* graphics, void* brush, float x,
                                            float y, float w, float h) {
  return gdiplus_GdipFillRectangleI(graphics, brush, f2i(x), f2i(y), f2i(w),
                                    f2i(h));
}

i32 TRT_GUEST_ABI gdiplus_GdipFillRectanglesI(void* graphics, void* brush,
                                              const void* rects, i32 count) {
  if (!rects && count > 0) return 2;
  const float* r = (const float*)rects;  // GpRectF / GpRect are both 4 ints
  for (i32 i = 0; i < count; ++i) {
    const i32* q = (const i32*)(r + i * 4);
    gdiplus_GdipFillRectangleI(graphics, brush, q[0], q[1], q[2], q[3]);
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawRectangleI(void* graphics, void* pen, i32 x,
                                             i32 y, i32 w, i32 h) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!g || !p) return 2;
  const i32 pw = p->width > 0.0f ? (i32)p->width : 1;
  if (gp_axis(g)) {
    i32 l, t, r, bo;
    gp_box(g, x, y, w, h, &l, &t, &r, &bo);
    trt_raster::frame_argb(g->hdc, l, t, r, bo, p->argb, pw);
  } else {
    i32 q[8];
    gp_quad(g, x, y, w, h, q);
    trt_raster::polygon_argb(g->hdc, q, 4, p->argb, pw, false);
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawRectangle(void* graphics, void* pen, float x,
                                            float y, float w, float h) {
  return gdiplus_GdipDrawRectangleI(graphics, pen, f2i(x), f2i(y), f2i(w),
                                    f2i(h));
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawLineI(void* graphics, void* pen, i32 x1,
                                        i32 y1, i32 x2, i32 y2) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!g || !p) return 2;
  float ax, ay, bx, by;
  gp_xf(g, (float)x1, (float)y1, &ax, &ay);
  gp_xf(g, (float)x2, (float)y2, &bx, &by);
  if (!isfinite(p->width) || p->width > 65536.0f) return 2;
  const i32 pw = p->width > 0.0f ? (i32)p->width : 1;
  if (p->dash_style == 0) {
    trt_raster::line_argb(g->hdc, (i32)floorf(ax + 0.5f),
                          (i32)floorf(ay + 0.5f), (i32)floorf(bx + 0.5f),
                          (i32)floorf(by + 0.5f), p->argb, pw);
    return 0;
  }
  trt_raster::dashed_line_argb(g->hdc, ax, ay, bx, by, p->argb, p->width, p->dash_style);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawLine(void* graphics, void* pen, float x1,
                                       float y1, float x2, float y2) {
  return gdiplus_GdipDrawLineI(graphics, pen, f2i(x1), f2i(y1), f2i(x2),
                               f2i(y2));
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawLinesI(void* graphics, void* pen,
                                         const void* points, i32 count) {
  if (!points && count > 1) return 2;
  const i32* pt = (const i32*)points;
  for (i32 i = 0; i + 1 < count; ++i)
    gdiplus_GdipDrawLineI(graphics, pen, pt[i * 2], pt[i * 2 + 1],
                          pt[(i + 1) * 2], pt[(i + 1) * 2 + 1]);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawLines(void* graphics, void* pen,
                                        const void* points, i32 count) {
  if (!points && count > 1) return 2;
  const float* pt = (const float*)points;
  for (i32 i = 0; i + 1 < count; ++i)
    gdiplus_GdipDrawLine(graphics, pen, pt[i * 2], pt[i * 2 + 1],
                         pt[(i + 1) * 2], pt[(i + 1) * 2 + 1]);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipFillEllipseI(void* graphics, void* brush, i32 x,
                                           i32 y, i32 w, i32 h) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!g || !b) return 2;
  if (gp_axis(g)) {
    i32 l, t, r, bo;
    gp_box(g, x, y, w, h, &l, &t, &r, &bo);
    trt_raster::ellipse_argb(g->hdc, l, t, r, bo, b->argb, 1, true);
  } else {
    std::vector<i32> pts;
    gp_ellipse_pts(g, x, y, w, h, pts);
    trt_raster::polygon_argb(g->hdc, pts.data(), (int)(pts.size() / 2), b->argb,
                             1, true);
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipFillEllipse(void* graphics, void* brush, float x,
                                          float y, float w, float h) {
  return gdiplus_GdipFillEllipseI(graphics, brush, f2i(x), f2i(y), f2i(w),
                                  f2i(h));
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawEllipseI(void* graphics, void* pen, i32 x,
                                           i32 y, i32 w, i32 h) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!g || !p) return 2;
  const i32 pw = p->width > 0.0f ? (i32)p->width : 1;
  if (gp_axis(g)) {
    i32 l, t, r, bo;
    gp_box(g, x, y, w, h, &l, &t, &r, &bo);
    trt_raster::ellipse_argb(g->hdc, l, t, r, bo, p->argb, pw, false);
  } else {
    std::vector<i32> pts;
    gp_ellipse_pts(g, x, y, w, h, pts);
    trt_raster::polygon_argb(g->hdc, pts.data(), (int)(pts.size() / 2), p->argb,
                             pw, false);
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawEllipse(void* graphics, void* pen, float x,
                                          float y, float w, float h) {
  return gdiplus_GdipDrawEllipseI(graphics, pen, f2i(x), f2i(y), f2i(w),
                                  f2i(h));
}

i32 TRT_GUEST_ABI gdiplus_GdipFillPolygonI(void* graphics, void* brush,
                                           const void* points, i32 count,
                                           i32 fillmode) {
  (void)fillmode;
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!g || !b || !points || count < 3) return 2;
  std::vector<i32> pts((size_t)count * 2);
  const i32* src = (const i32*)points;
  for (i32 i = 0; i < count; ++i) {
    float px, py;
    gp_xf(g, (float)src[i * 2], (float)src[i * 2 + 1], &px, &py);
    pts[(size_t)i * 2] = (i32)floorf(px + 0.5f);
    pts[(size_t)i * 2 + 1] = (i32)floorf(py + 0.5f);
  }
  trt_raster::polygon_argb(g->hdc, pts.data(), count, b->argb, 1, true);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawPolygonI(void* graphics, void* pen,
                                           const void* points, i32 count) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!g || !p || !points || count < 2) return 2;
  std::vector<i32> pts((size_t)count * 2);
  const i32* src = (const i32*)points;
  for (i32 i = 0; i < count; ++i) {
    float px, py;
    gp_xf(g, (float)src[i * 2], (float)src[i * 2 + 1], &px, &py);
    pts[(size_t)i * 2] = (i32)floorf(px + 0.5f);
    pts[(size_t)i * 2 + 1] = (i32)floorf(py + 0.5f);
  }
  trt_raster::polygon_argb(g->hdc, pts.data(), count, p->argb,
                           p->width > 0.0f ? (i32)p->width : 1, false);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawArcI(void* graphics, void* pen, i32 x, i32 y,
                                       i32 w, i32 h, float start, float sweep) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!g || !p) return 2;
  const i32 pw = p->width > 0.0f ? (i32)p->width : 1;
  if (gp_axis(g)) {
    const float cx = (float)x + (float)w / 2.0f;
    const float cy = (float)y + (float)h / 2.0f;
    const float rx = (float)w / 2.0f, ry = (float)h / 2.0f;
    const float a0 = start * 3.14159265358979f / 180.0f;
    const float a1 = (start + sweep) * 3.14159265358979f / 180.0f;
    i32 l, t, r, bo;
    gp_box(g, x, y, w, h, &l, &t, &r, &bo);
    float sx0, sy0, sx1, sy1;
    gp_xf(g, cx + rx * cosf(a0), cy + ry * sinf(a0), &sx0, &sy0);
    gp_xf(g, cx + rx * cosf(a1), cy + ry * sinf(a1), &sx1, &sy1);
    trt_raster::arc(g->hdc, l, t, r, bo, (i32)sx0, (i32)sy0, (i32)sx1, (i32)sy1,
                    p->argb, pw, 0);
  } else {
    std::vector<i32> pts;
    gp_arc_pts(g, x, y, w, h, start, sweep, false, pts);
    trt_raster::polygon_argb(g->hdc, pts.data(), (int)(pts.size() / 2), p->argb,
                             pw, false);
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawPieI(void* graphics, void* pen, i32 x, i32 y,
                                       i32 w, i32 h, float start, float sweep) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!g || !p) return 2;
  const i32 pw = p->width > 0.0f ? (i32)p->width : 1;
  if (gp_axis(g)) {
    const float cx = (float)x + (float)w / 2.0f;
    const float cy = (float)y + (float)h / 2.0f;
    const float rx = (float)w / 2.0f, ry = (float)h / 2.0f;
    const float a0 = start * 3.14159265358979f / 180.0f;
    const float a1 = (start + sweep) * 3.14159265358979f / 180.0f;
    i32 l, t, r, bo;
    gp_box(g, x, y, w, h, &l, &t, &r, &bo);
    float sx0, sy0, sx1, sy1;
    gp_xf(g, cx + rx * cosf(a0), cy + ry * sinf(a0), &sx0, &sy0);
    gp_xf(g, cx + rx * cosf(a1), cy + ry * sinf(a1), &sx1, &sy1);
    trt_raster::arc(g->hdc, l, t, r, bo, (i32)sx0, (i32)sy0, (i32)sx1, (i32)sy1,
                    p->argb, pw, 1);
  } else {
    std::vector<i32> pts;
    gp_arc_pts(g, x, y, w, h, start, sweep, true, pts);
    trt_raster::polygon_argb(g->hdc, pts.data(), (int)(pts.size() / 2), p->argb,
                             pw, true);
  }
  return 0;
}

// ---- paths --------------------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdipCreatePath(i32 fillmode, void** path) {
  (void)fillmode;
  if (!path) return 2;
  gp_obj* p = obj_new(GP_PATH);
  if (!p) return 3;
  *path = p;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDeletePath(void* path) {
  obj_delete(path);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipResetPath(void* path) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p) return 2;
  p->ops.clear();
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipAddPathRectangle(void* path, float x, float y,
                                               float w, float h) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p) return 2;
  gp_op op;
  op.kind = 0;
  op.i[0] = f2i(x);
  op.i[1] = f2i(y);
  op.i[2] = f2i(w);
  op.i[3] = f2i(h);
  p->ops.push_back(op);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipAddPathEllipse(void* path, float x, float y,
                                             float w, float h) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p) return 2;
  gp_op op;
  op.kind = 1;
  op.i[0] = f2i(x);
  op.i[1] = f2i(y);
  op.i[2] = f2i(w);
  op.i[3] = f2i(h);
  p->ops.push_back(op);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipAddPathLine(void* path, float x1, float y1,
                                          float x2, float y2) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p) return 2;
  gp_op op;
  op.kind = 2;
  op.i[0] = f2i(x1);
  op.i[1] = f2i(y1);
  op.i[2] = f2i(x2);
  op.i[3] = f2i(y2);
  p->ops.push_back(op);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipAddPathLine2(void* path, const void* points,
                                           i32 count) {
  if (!points && count > 1) return 2;
  const float* pt = (const float*)points;
  for (i32 i = 0; i + 1 < count; ++i)
    gdiplus_GdipAddPathLine(path, pt[i * 2], pt[i * 2 + 1], pt[(i + 1) * 2],
                            pt[(i + 1) * 2 + 1]);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipAddPathLines(void* path, const void* points,
                                           i32 count) {
  return gdiplus_GdipAddPathLine2(path, points, count);
}

i32 TRT_GUEST_ABI gdiplus_GdipAddPathArc(void* path, float x, float y, float w,
                                         float h, float start, float sweep) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p) return 2;
  gp_op op;
  op.kind = 3;
  op.i[0] = f2i(x);
  op.i[1] = f2i(y);
  op.i[2] = f2i(w);
  op.i[3] = f2i(h);
  op.i[4] = f2i(start);
  op.i[5] = f2i(sweep);
  p->ops.push_back(op);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipAddPathPolygon(void* path, const void* points,
                                             i32 count) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p || !points || count < 2) return 2;
  gp_op op;
  op.kind = 4;
  const float* pt = (const float*)points;
  for (i32 i = 0; i < count; ++i) {
    op.pts.push_back(f2i(pt[i * 2]));
    op.pts.push_back(f2i(pt[i * 2 + 1]));
  }
  p->ops.push_back(op);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipAddPathPolygonI(void* path, const void* points,
                                              i32 count) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p || !points || count < 2) return 2;
  gp_op op;
  op.kind = 4;
  const i32* pt = (const i32*)points;
  for (i32 i = 0; i < count; ++i) {
    op.pts.push_back(pt[i * 2]);
    op.pts.push_back(pt[i * 2 + 1]);
  }
  p->ops.push_back(op);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipStartFigure(void* path) {
  (void)path;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipClosePathFigure(void* path) {
  (void)path;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipClosePathFigures(void* path) {
  (void)path;
  return 0;
}

// Expand one recorded path op into transformed device points.
void gp_op_pts(const gp_obj* g, const gp_op& op, std::vector<i32>& out) {
  out.clear();
  switch (op.kind) {
    case 0: {  // rectangle
      i32 q[8];
      gp_quad(g, op.i[0], op.i[1], op.i[2], op.i[3], q);
      out.assign(q, q + 8);
      break;
    }
    case 1:  // ellipse
      gp_ellipse_pts(g, op.i[0], op.i[1], op.i[2], op.i[3], out);
      break;
    case 2: {  // line
      float px, py;
      gp_xf(g, (float)op.i[0], (float)op.i[1], &px, &py);
      out.push_back((i32)floorf(px + 0.5f));
      out.push_back((i32)floorf(py + 0.5f));
      gp_xf(g, (float)op.i[2], (float)op.i[3], &px, &py);
      out.push_back((i32)floorf(px + 0.5f));
      out.push_back((i32)floorf(py + 0.5f));
      break;
    }
    case 3:  // arc recorded as the bounding ellipse's first half
      gp_arc_pts(g, op.i[0], op.i[1], op.i[2], op.i[3], -90.0f, 180.0f, false,
                 out);
      break;
    case 4: {  // polygon
      const i32 n = (i32)(op.pts.size() / 2);
      for (i32 i = 0; i < n; ++i) {
        float px, py;
        gp_xf(g, (float)op.pts[(size_t)i * 2], (float)op.pts[(size_t)i * 2 + 1],
              &px, &py);
        out.push_back((i32)floorf(px + 0.5f));
        out.push_back((i32)floorf(py + 0.5f));
      }
      break;
    }
    default:
      break;
  }
}

i32 TRT_GUEST_ABI gdiplus_GdipFillPath(void* graphics, void* brush,
                                       void* path) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* b = obj_get(brush, GP_BRUSH);
  gp_obj* p = obj_get(path, GP_PATH);
  if (!g || !b || !p) return 2;
  std::vector<i32> pts;
  for (const gp_op& op : p->ops) {
    if (op.kind == 2) continue;  // a line has no interior
    gp_op_pts(g, op, pts);
    if (pts.size() >= 6)
      trt_raster::polygon_argb(g->hdc, pts.data(), (int)(pts.size() / 2),
                               b->argb, 1, true);
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawPath(void* graphics, void* pen,
                                       void* path) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* pn = obj_get(pen, GP_PEN);
  gp_obj* p = obj_get(path, GP_PATH);
  if (!g || !pn || !p) return 2;
  const i32 pw = pn->width > 0.0f ? (i32)pn->width : 1;
  std::vector<i32> pts;
  for (const gp_op& op : p->ops) {
    gp_op_pts(g, op, pts);
    if (pts.size() >= 4)
      trt_raster::polygon_argb(g->hdc, pts.data(), (int)(pts.size() / 2),
                               pn->argb, pw, false);
  }
  return 0;
}

// ---- bitmaps ------------------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdipCreateBitmapFromScan0(i32 w, i32 h, i32 stride,
                                                    i32 fmt, void* bits,
                                                    void** bitmap) {
  if (!bitmap || w <= 0 || h <= 0) return 2;
  gp_obj* b = obj_new(GP_IMAGE);
  if (!b) return 3;
  b->w = w;
  b->h = h;
  if (stride > 0 && (i64)stride < (i64)w * 4) {
    obj_delete(b);
    return 2;
  }
  b->stride = stride > 0 ? stride : w * 4;
  const size_t bytes = (size_t)b->stride * (size_t)h;
  b->bits = (u32*)malloc(bytes);
  if (!b->bits) {
    obj_delete(b);
    return 3;
  }
  b->owns_bits = true;
  if (bits) memcpy(b->bits, bits, bytes);
  else memset(b->bits, 0, bytes);
  (void)fmt;
  *bitmap = b;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCloneImage(void* image, void** clone) {
  gp_obj* src = obj_get(image, GP_IMAGE);
  if (!src || !clone) return 2;
  return gdiplus_GdipCreateBitmapFromScan0(src->w, src->h, src->stride, 0,
                                           src->bits, clone);
}

i32 TRT_GUEST_ABI gdiplus_GdipDisposeImage(void* image) {
  obj_delete(image);
  return 0;
}

// RotateFlipType: rotate = type & 3 (0/90/180/270 CW), flipX = bit 4,
// flipY = bit 8. Flips apply in source space, then the rotation — the
// composition that keeps RotateNoneFlipY == Rotate180FlipX.
i32 TRT_GUEST_ABI gdiplus_GdipImageRotateFlip(void* image, i32 type) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !b->bits || type < 0 || type > 15) return 2;
  const int rot = type & 3;
  const bool flip_x = (type & 4) != 0;
  const bool flip_y = (type & 8) != 0;
  if (rot == 0 && !flip_x && !flip_y) return 0;
  const i32 w = b->w, h = b->h;
  const i32 ow = (rot == 1 || rot == 3) ? h : w;
  const i32 oh = (rot == 1 || rot == 3) ? w : h;
  u32* out = (u32*)malloc((size_t)ow * (size_t)oh * 4);
  if (!out) return 3;
  for (i32 y = 0; y < h; ++y) {
    for (i32 x = 0; x < w; ++x) {
      const u32 px = b->bits[(size_t)y * (size_t)b->stride / 4 + (size_t)x];
      const i32 fx = flip_x ? (w - 1 - x) : x;
      const i32 fy = flip_y ? (h - 1 - y) : y;
      i32 dx, dy;
      switch (rot) {
        case 1: dx = h - 1 - fy; dy = fx; break;
        case 2: dx = w - 1 - fx; dy = h - 1 - fy; break;
        case 3: dx = fy; dy = w - 1 - fx; break;
        default: dx = fx; dy = fy; break;
      }
      out[(size_t)dy * (size_t)ow + (size_t)dx] = px;
    }
  }
  if (b->owns_bits) free(b->bits);
  b->bits = out;
  b->owns_bits = true;
  b->w = ow;
  b->h = oh;
  b->stride = ow * 4;
  return 0;
}

// The standard halftone palette: a 6x6x6 colour cube followed by a
// 40-step grey ramp, stored as 256 ARGB entries in a palette object.
i32 TRT_GUEST_ABI gdiplus_GdipCreateHalftonePalette(void** palette) {
  if (!palette) return 2;
  gp_obj* p = obj_new(GP_PALETTE);
  if (!p) return 3;
  p->bits = (u32*)malloc(256 * 4);
  if (!p->bits) {
    obj_delete(p);
    return 3;
  }
  p->owns_bits = true;
  static const unsigned char kSteps[6] = {0, 51, 102, 153, 204, 255};
  int i = 0;
  for (int r = 0; r < 6; ++r)
    for (int g = 0; g < 6; ++g)
      for (int bl = 0; bl < 6; ++bl)
        p->bits[i++] = 0xFF000000u | ((u32)kSteps[r] << 16) |
                       ((u32)kSteps[g] << 8) | (u32)kSteps[bl];
  for (int g = 0; g < 40; ++g) {
    const u32 v = (u32)(g * 255 / 39);
    p->bits[i++] = 0xFF000000u | (v << 16) | (v << 8) | v;
  }
  *palette = p;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetImageWidth(void* image, u32* w) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !w) return 2;
  *w = (u32)b->w;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetImageHeight(void* image, u32* h) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !h) return 2;
  *h = (u32)b->h;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipBitmapGetPixel(void* image, i32 x, i32 y,
                                             u32* argb) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !argb || x < 0 || y < 0 || x >= b->w || y >= b->h) return 2;
  *argb = b->bits[(size_t)y * (size_t)b->stride / 4 + (size_t)x];
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipBitmapSetPixel(void* image, i32 x, i32 y,
                                             u32 argb) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || x < 0 || y < 0 || x >= b->w || y >= b->h) return 2;
  b->bits[(size_t)y * (size_t)b->stride / 4 + (size_t)x] = argb;
  return 0;
}

// GpBitmapData (x64): width(4) height(4) stride(4) pixelformat(4) scan0(8)
// reserved(8). LockBits points the caller at our own buffer.
i32 TRT_GUEST_ABI gdiplus_GdipBitmapLockBits(void* image, const void* rect,
                                             u32 flags, i32 fmt, void* data) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !data) return 2;
  (void)rect;
  (void)flags;
  (void)fmt;
  memset(data, 0, 32);
  *(i32*)((u8*)data + 0) = b->w;
  *(i32*)((u8*)data + 4) = b->h;
  *(i32*)((u8*)data + 8) = b->stride;
  *(i32*)((u8*)data + 12) = 0x0026200Au;  // PixelFormat32bppARGB
  *(void**)((u8*)data + 16) = b->bits;
  return 0;
}

static i32 gp_bitmap_from_encoded(const u8* bytes, size_t len, void** out_bmp) {
  if (!out_bmp) return 2;
  *out_bmp = nullptr;
  if (!bytes || len < 4) return 2;
  trt_img dec = {0, 0, nullptr};
  if (trt_img_parse(bytes, (u32)len, &dec) != 0 || !dec.rgba || !dec.w || !dec.h) {
    if (dec.rgba) free(dec.rgba);
    return 7;  // Win32Error / GenericError for unrecognized codec
  }
  void* bmp = nullptr;
  i32 st = gdiplus_GdipCreateBitmapFromScan0((i32)dec.w, (i32)dec.h,
                                             (i32)(dec.w * 4u), 0x0026200Au,
                                             nullptr, &bmp);
  if (st == 0 && bmp) {
    gp_obj* b = obj_get(bmp, GP_IMAGE);
    if (b && b->bits) {
      const size_t npx = (size_t)dec.w * dec.h;
      for (size_t i = 0; i < npx; ++i) {
        const u8 r = dec.rgba[i * 4 + 0];
        const u8 g = dec.rgba[i * 4 + 1];
        const u8 bl = dec.rgba[i * 4 + 2];
        const u8 a = dec.rgba[i * 4 + 3];
        b->bits[i] = ((u32)a << 24) | ((u32)r << 16) | ((u32)g << 8) | bl;
      }
    }
    *out_bmp = bmp;
  }
  free(dec.rgba);
  return st;
}

extern "C" int trt_vfs_resolve_utf16(const u16* guest_path, char* out, size_t out_cap);
extern "C" int TRT_GUEST_ABI trt_GetObjectW(void* handle, int cap, void* out);
extern "C" int TRT_GUEST_ABI trt_GetDIBits(void* hdc, void* hbm, u32 start,
                                           u32 cLines, void* lpvBits,
                                           void* lpbmi, u32 usage);
extern "C" void* TRT_STDCALL trt_CreateIconIndirect(void* piconinfo);
extern "C" void* TRT_GUEST_ABI trt_CreateCompatibleDC(void* hdc);

i32 TRT_GUEST_ABI gdiplus_GdipCreateBitmapFromFile(const u16* filename,
                                                   void** bitmap) {
  if (!filename || !bitmap) return 2;
  *bitmap = nullptr;
  char host_path[512] = {0};
  if (trt_vfs_resolve_utf16(filename, host_path, sizeof(host_path)) != 0 ||
      !host_path[0]) {
    size_t i = 0;
    for (; filename[i] && i + 1 < sizeof(host_path); ++i)
      host_path[i] = (char)(filename[i] & 0x7Fu);
    host_path[i] = 0;
  }
  FILE* f = fopen(host_path, "rb");
  if (!f) return 7;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0 || sz > 64L * 1024L * 1024L) { fclose(f); return 2; }
  std::vector<u8> buf((size_t)sz);
  size_t got = fread(buf.data(), 1, buf.size(), f);
  fclose(f);
  return gp_bitmap_from_encoded(buf.data(), got, bitmap);
}

i32 TRT_GUEST_ABI gdiplus_GdipCreateBitmapFromStream(void* stream,
                                                     void** bitmap) {
  if (!bitmap) return 2;
  *bitmap = nullptr;
  if (!stream) return 2;
  void* const* vtbl = *(void* const**)stream;
  if (!vtbl) return 2;
  using istream_seek_t = i32 (TRT_STDCALL*)(void*, i64, u32, u64*);
  using istream_read_t = i32 (TRT_STDCALL*)(void*, void*, u32, u32*);
  auto fn_seek = reinterpret_cast<istream_seek_t>(vtbl[5]);
  auto fn_read = reinterpret_cast<istream_read_t>(vtbl[3]);
  if (!fn_read) return 2;
  if (fn_seek) {
    u64 pos = 0;
    fn_seek(stream, 0, 0 /*STREAM_SEEK_SET*/, &pos);
  }
  std::vector<u8> data;
  u8 chunk[4096];
  for (int iter = 0; iter < 16384; ++iter) {
    u32 got = 0;
    i32 hr = fn_read(stream, chunk, sizeof(chunk), &got);
    if (got > 0) data.insert(data.end(), chunk, chunk + got);
    if (hr != 0 || got < sizeof(chunk)) break;
  }
  return gp_bitmap_from_encoded(data.data(), data.size(), bitmap);
}

i32 TRT_GUEST_ABI gdiplus_GdipCreateBitmapFromHBITMAP(void* hbm, void* /*hpal*/,
                                                      void** bitmap) {
  if (!hbm || !bitmap) return 2;
  *bitmap = nullptr;
  u8 bm[32] = {0};
  if (trt_GetObjectW(hbm, 24, bm) <= 0) return 2;
  i32 w = *(const i32*)(bm + 4);
  i32 h = *(const i32*)(bm + 8);
  if (w <= 0 || h <= 0) return 2;
  i32 st = gdiplus_GdipCreateBitmapFromScan0(w, h, w * 4, 0x0026200Au, nullptr, bitmap);
  if (st != 0 || !*bitmap) return st ? st : 3;
  gp_obj* b = obj_get(*bitmap, GP_IMAGE);
  if (b && b->bits) {
    u8 bmi[40] = {0};
    *(u32*)(bmi + 0) = 40;
    *(i32*)(bmi + 4) = w;
    *(i32*)(bmi + 8) = -h;
    *(u16*)(bmi + 12) = 1;
    *(u16*)(bmi + 14) = 32;
    void* hdc = trt_CreateCompatibleDC(nullptr);
    trt_GetDIBits(hdc, hbm, 0, (u32)h, b->bits, bmi, 0);
  }
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCreateHICONFromBitmap(void* image, void** hicon) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !hicon) return 2;
  u8 ii[32] = {0};
  *(u32*)(ii + 0) = 1u;  // fIcon = TRUE
  *hicon = trt_CreateIconIndirect(ii);
  return *hicon ? 0 : 7;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetImagePaletteSize(void* image, i32* size) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !size) return 2;
  *size = 8;  // sizeof(ColorPalette) header with 0 entries
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetImagePalette(void* image, void* palette, i32 size) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !palette || size < 8) return 2;
  *(u32*)((u8*)palette + 0) = 0;
  *(u32*)((u8*)palette + 4) = 0;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetImagePixelFormat(void* image, i32* format) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !format) return 2;
  *format = 0x0026200Au;  // PixelFormat32bppARGB
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetImageGraphicsContext(void* image,
                                                      void** graphics) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !graphics) return 2;
  return gdiplus_GdipCreateFromHDC(trt_CreateCompatibleDC(nullptr), graphics);
}

i32 TRT_GUEST_ABI gdiplus_GdipBitmapUnlockBits(void* image, void* data) {
  (void)image;
  (void)data;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawImageI(void* graphics, void* image, i32 x,
                                         i32 y) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* img = obj_get(image, GP_IMAGE);
  if (!g || !img) return 2;
  blit_image(g, img, x, y, img->w, img->h, 0, 0, img->w, img->h);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawImage(void* graphics, void* image, float x,
                                        float y) {
  return gdiplus_GdipDrawImageI(graphics, image, f2i(x), f2i(y));
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawImageRectI(void* graphics, void* image, i32 x,
                                             i32 y, i32 w, i32 h) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* img = obj_get(image, GP_IMAGE);
  if (!g || !img) return 2;
  blit_image(g, img, x, y, w, h, 0, 0, img->w, img->h);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawImageRect(void* graphics, void* image, float x,
                                            float y, float w, float h) {
  return gdiplus_GdipDrawImageRectI(graphics, image, f2i(x), f2i(y), f2i(w),
                                    f2i(h));
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawImageRectRectI(void* graphics, void* image,
                                                 i32 dx, i32 dy, i32 dw,
                                                 i32 dh, i32 sx, i32 sy,
                                                 i32 sw, i32 sh, i32 unit,
                                                 void* attrs, void* callback,
                                                 void* cbdata) {
  (void)unit;
  (void)callback;
  (void)cbdata;
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* img = obj_get(image, GP_IMAGE);
  if (!g || !img) return 2;
  blit_image(g, img, dx, dy, dw, dh, sx, sy, sw, sh,
             obj_get(attrs, GP_ATTRS));
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawImageRectRect(void* graphics, void* image,
                                                float dx, float dy, float dw,
                                                float dh, float sx, float sy,
                                                float sw, float sh, i32 unit,
                                                void* attrs, void* callback,
                                                void* cbdata) {
  return gdiplus_GdipDrawImageRectRectI(graphics, image, f2i(dx), f2i(dy),
                                        f2i(dw), f2i(dh), f2i(sx), f2i(sy),
                                        f2i(sw), f2i(sh), unit, attrs, callback,
                                        cbdata);
}

// ---- image attributes ---------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdipCreateImageAttributes(void** attrs) {
  if (!attrs) return 2;
  gp_obj* a = obj_new(GP_ATTRS);
  if (!a) return 3;
  *attrs = a;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDisposeImageAttributes(void* attrs) {
  obj_delete(attrs);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetImageAttributesWrapMode(void* attrs, i32 mode,
                                                         u32 color,
                                                         int clamp) {
  (void)clamp;
  gp_obj* a = obj_get(attrs, GP_ATTRS);
  if (!a) return 2;
  a->wrap_mode = mode;
  a->wrap_color = color;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetImageAttributesColorMatrix(
    void* attrs, i32 adjust_type, int enable, const void* matrix,
    const void* gray_matrix, i32 flags) {
  (void)adjust_type;
  (void)gray_matrix;
  (void)flags;
  gp_obj* a = obj_get(attrs, GP_ATTRS);
  if (!a) return 2;
  if (!enable) {
    a->has_color_matrix = false;
    return 0;
  }
  if (!matrix) return 2;
  memcpy(a->color_matrix, matrix, sizeof(a->color_matrix));
  a->has_color_matrix = true;
  return 0;
}

// ---- fonts / text -------------------------------------------------------
i32 TRT_GUEST_ABI gdiplus_GdipCreateFontFamilyFromName(const u16* name,
                                                       void* collection,
                                                       void** family) {
  (void)collection;
  if (!family) return 2;
  gp_obj* f = obj_new(GP_FONT);
  if (!f) return 3;
  f->width = 13.0f;
  *family = f;
  char line[160];
  char narrow[64];
  int i = 0;
  if (name)
    for (; name[i] && i < 63; ++i) narrow[i] = (char)(name[i] & 0x7F);
  narrow[i] = 0;
  snprintf(line, sizeof(line),
           "gdiplus: GdipCreateFontFamilyFromName(\"%s\") -> embedded 8x16 font",
           narrow);
  gp_log(line);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDeleteFontFamily(void* family) {
  obj_delete(family);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipCreateFont(void* family, float em_size,
                                         i32 style, i32 unit, void** font) {
  (void)unit;
  (void)style;
  if (!font) return 2;
  gp_obj* f = obj_new(GP_FONT);
  if (!f) return 3;
  f->width = em_size > 0.0f ? em_size : 13.0f;
  (void)family;
  *font = f;
  return 0;
}

// LOGFONTA: lfHeight is the first field; its magnitude is the em size
// in device units (negative = em height, positive = cell height).
i32 TRT_GUEST_ABI gdiplus_GdipCreateFontFromLogfontA(void* hdc,
                                                     const void* logfont,
                                                     void** font) {
  (void)hdc;
  if (!logfont || !font) return 2;
  i32 height = 0;
  memcpy(&height, logfont, 4);
  gp_obj* f = obj_new(GP_FONT);
  if (!f) return 3;
  f->width = height != 0 ? (float)(height < 0 ? -height : height) : 13.0f;
  *font = f;
  return 0;
}

// The bridge does not track a per-DC selected font; the created font
// carries the same default em size GdipCreateFont falls back to.
i32 TRT_GUEST_ABI gdiplus_GdipCreateFontFromDC(void* hdc, void** font) {
  (void)hdc;
  if (!font) return 2;
  gp_obj* f = obj_new(GP_FONT);
  if (!f) return 3;
  f->width = 13.0f;
  *font = f;
  return 0;
}

// Two-colour linear gradient brush over a rect. The object carries
// both colours, the rect and the angle; fills render with the start
// colour (the rasterizer has no gradient path).
i32 TRT_GUEST_ABI gdiplus_GdipCreateLineBrushFromRectWithAngleI(
    const void* rect, u32 color1, u32 color2, float angle, i32 scalable,
    i32 wrap, void** brush) {
  (void)scalable;
  (void)wrap;
  if (!rect || !brush) return 2;
  gp_obj* b = obj_new(GP_BRUSH);
  if (!b) return 3;
  const i32* r = (const i32*)rect;
  b->argb = color1;
  b->argb2 = color2;
  b->brush_angle = angle;
  b->brush_rect[0] = r[0];
  b->brush_rect[1] = r[1];
  b->brush_rect[2] = r[2];
  b->brush_rect[3] = r[3];
  b->brush_gradient = true;
  *brush = b;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDeleteFont(void* font) {
  obj_delete(font);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetFontSize(void* font, float* size) {
  gp_obj* f = obj_get(font, GP_FONT);
  if (!f || !size) return 2;
  *size = f->width;
  return 0;
}

// LOGFONTW: 5xi32, 8xu8, lfFaceName[32] u16 (92 bytes).
// LOGFONTA: same header, lfFaceName[32] char (60 bytes).
static i32 gp_get_logfont(void* font, void* logfont, bool wide) {
  gp_obj* f = obj_get(font, GP_FONT);
  if (!f || !logfont) return 2;
  unsigned char* lf = (unsigned char*)logfont;
  memset(lf, 0, wide ? 92 : 60);
  i32 height = -(i32)(f->width > 0 ? f->width : 13.0f);
  i32 weight = 400;
  memcpy(lf + 0, &height, 4);
  memcpy(lf + 16, &weight, 4);
  lf[23] = 1;   // lfCharSet = DEFAULT_CHARSET
  lf[27] = 0x22;  // lfPitchAndFamily = FF_SWISS | VARIABLE_PITCH
  const char* name = "Microsoft Sans Serif";
  if (wide) {
    u16* face = (u16*)(lf + 28);
    for (int i = 0; name[i] && i < 31; ++i) face[i] = (u16)name[i];
  } else {
    memcpy(lf + 28, name, 20);
  }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetLogFontW(void* font, void* graphics, void* logfont) {
  (void)graphics;
  return gp_get_logfont(font, logfont, true);
}
i32 TRT_GUEST_ABI gdiplus_GdipGetLogFontA(void* font, void* graphics, void* logfont) {
  (void)graphics;
  return gp_get_logfont(font, logfont, false);
}
i32 TRT_GUEST_ABI gdiplus_GdipGetLogFont(void* font, void* graphics, void* logfont) {
  (void)graphics;
  return gp_get_logfont(font, logfont, true);
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateStringFormat(i32 attributes, u16 language,
                                                 void** format) {
  (void)attributes;
  (void)language;
  if (!format) return 2;
  gp_obj* f = obj_new(GP_FORMAT);
  if (!f) return 3;
  *format = f;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDeleteStringFormat(void* format) {
  obj_delete(format);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipGetGenericFontFamilySansSerif(void** family) {
  if (!family) return 2;
  gp_obj* f = obj_new(GP_FONT);
  if (!f) return 3;
  f->width = 13.0f;
  *family = f;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipStringFormatGetGenericTypographic(
    void** format) {
  if (!format) return 2;
  gp_obj* f = obj_new(GP_FORMAT);
  if (!f) return 3;
  *format = f;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetStringFormatLineAlign(void* format,
                                                       i32 align) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f) return 2;
  f->line_align = align;
  return 0;
}

extern "C" void* TRT_GUEST_ABI trt_CreateBitmap(int, int, u32, u32,
                                                const void*);
i32 TRT_GUEST_ABI gdiplus_GdipCreateHBITMAPFromBitmap(void* image,
                                                      void** hbitmap,
                                                      u32 background) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !hbitmap) return 2;
  *hbitmap = nullptr;
  if (!b->bits || b->w <= 0 || b->h <= 0) return 7;
  // The GpBitmap pixel array is 32bpp ARGB values; a 32bpp DIB stores the
  // same bytes per pixel (B,G,R,A), and a zero background keeps the stored
  // alpha. Nonzero backgrounds would need a composite pass.
  (void)background;
  *hbitmap = trt_CreateBitmap(b->w, b->h, 1, 32, b->bits);
  return *hbitmap ? 0 : 7;
}

i32 TRT_GUEST_ABI gdiplus_GdipSetStringFormatHotkeyPrefix(void* format, i32 prefix) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f) return 2;
  f->align = f->align; (void)prefix;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetStringFormatHotkeyPrefix(void* format, i32* prefix) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || !prefix) return 2;
  *prefix = 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetStringFormatTabStops(void* format, float first, i32 count, const float* stops) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || count < 0 || (count > 0 && !stops)) return 2;
  (void)first;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetStringFormatTabStops(void* format, i32 count, float* first, float* stops) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f) return 2;
  if (first) *first = 0;
  if (stops) for (i32 i = 0; i < count; ++i) stops[i] = 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetStringFormatTabStopCount(void* format, i32* count) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || !count) return 2;
  *count = 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetStringFormatDigitSubstitution(void* format, u16 language, i32 substitute) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f) return 2;
  (void)language; (void)substitute;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetStringFormatMeasurableCharacterRanges(void* format, i32 count, const void* ranges) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || count < 0 || (count > 0 && !ranges)) return 2;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetStringFormatMeasurableCharacterRangeCount(void* format, i32* count) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || !count) return 2;
  *count = 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetStringFormatAlign(void* format, i32 align) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f) return 2;
  f->align = align;
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipDrawString(void* graphics, const u16* text,
                                         i32 length, void* font,
                                         const void* layout,
                                         void* format, void* brush) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* b = obj_get(brush, GP_BRUSH);
  gp_obj* f = obj_get(font, GP_FONT);
  gp_obj* fmt = obj_get(format, GP_FORMAT);
  if (!g || !b) return 2;
  if (!text) return 2;
  if (length < 0) {
    length = 0;
    while (text[length]) ++length;
  }
  const float* rc = (const float*)layout;
  i32 x = rc ? f2i(rc[0]) : 0;
  i32 y = rc ? f2i(rc[1]) : 0;
  i32 w = rc ? f2i(rc[2]) : 0;
  const i32 h = rc ? f2i(rc[3]) : 0;
  const i32 em = f ? (i32)f->width : 13;
  if (fmt && (fmt->align != 0 || fmt->line_align != 0)) {
    i32 lines = 1;
    const i32 tw = measure_text_em(text, length, em, w, &lines);
    const i32 th = lines * (em < 8 ? 8 : em);
    if (fmt->align == 1 && w > tw) x += (w - tw) / 2;       // Center
    else if (fmt->align == 2 && w > tw) x += w - tw;        // Far
    if (fmt->line_align == 1 && h > th) y += (h - th) / 2;
    else if (fmt->line_align == 2 && h > th) y += h - th;
  }
  {
    float fx, fy;
    gp_xf(g, (float)x, (float)y, &fx, &fy);
    x = (i32)floorf(fx + 0.5f);
    y = (i32)floorf(fy + 0.5f);
    if (!gp_axis(g) || fabsf(g->m[0] - 1.0f) > 1e-4f ||
        fabsf(g->m[3] - 1.0f) > 1e-4f)
      log_once("DrawString places glyphs at the transformed origin (glyph "
               "scaling/rotation not implemented)");
  }
  draw_text_em(g->hdc, x, y, text, length, em, b->argb, w);
  return 0;
}

i32 TRT_GUEST_ABI gdiplus_GdipMeasureString(void* graphics, const u16* text,
                                            i32 length, void* font,
                                            const void* layout, void* format,
                                            void* bounding, void* codepoints,
                                            void* chars) {
  (void)graphics;
  (void)format;
  (void)codepoints;
  gp_obj* f = obj_get(font, GP_FONT);
  if (!text || !bounding) return 2;
  if (length < 0) {
    length = 0;
    while (text[length]) ++length;
  }
  const float* rc = (const float*)layout;
  const i32 wrap = rc ? f2i(rc[2]) : 0;
  const i32 em = f ? (i32)f->width : 13;
  i32 lines = 1;
  const i32 widest = measure_text_em(text, length, em, wrap, &lines);
  float* out = (float*)bounding;
  out[0] = 0.0f;
  out[1] = 0.0f;
  out[2] = (float)widest;
  out[3] = (float)(lines * (em < 8 ? 8 : em));
  if (chars) *(i32*)chars = length;
  return 0;
}


// ---- FontCollection, Font metrics & ImageEncoders (Angry Birds Portable, UploadedGame) ----
i32 TRT_GUEST_ABI gdiplus_GdipNewInstalledFontCollection(void** col) {
  if (!col) return 2;
  gp_obj* o = obj_new(GP_FONT);
  if (!o) return 3;
  *col = o;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetFontCollectionFamilyCount(void* col, i32* count) {
  if (!col || !count) return 2;
  *count = 1;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetFontCollectionFamilyList(void* col, i32 num_sought,
                                                                 void** families, i32* num_found) {
  if (!col || !families || !num_found || num_sought <= 0) return 2;
  gp_obj* fam = obj_new(GP_FONT);
  if (!fam) return 3;
  fam->width = 13.0f;
  families[0] = fam;
  *num_found = 1;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCloneFontFamily(void* fam, void** out_fam) {
  if (!fam || !out_fam) return 2;
  gp_obj* c = obj_new(GP_FONT);
  if (!c) return 3;
  c->width = ((gp_obj*)fam)->width;
  *out_fam = c;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetFamilyName(void* fam, u16* name, u16 /*lang_id*/) {
  if (!fam || !name) return 2;
  static const char k_fam[] = "Arial";
  for (size_t i = 0; i < sizeof(k_fam); ++i) name[i] = (u16)(u8)k_fam[i];
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipIsStyleAvailable(void* fam, i32 /*style*/, i32* avail) {
  if (!fam || !avail) return 2;
  *avail = 1;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetCellAscent(void* fam, i32 /*style*/, u16* ascent) {
  if (!fam || !ascent) return 2;
  *ascent = 1854;  // standard Arial 2048-em cell ascent
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetCellDescent(void* fam, i32 /*style*/, u16* descent) {
  if (!fam || !descent) return 2;
  *descent = 434;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetLineSpacing(void* fam, i32 /*style*/, u16* spacing) {
  if (!fam || !spacing) return 2;
  *spacing = 2355;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetFontStyle(void* font, i32* style) {
  if (!font || !style) return 2;
  *style = 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetFontHeight(void* font, void* /*gfx*/, float* height) {
  if (!font || !height) return 2;
  float em = ((gp_obj*)font)->width;
  *height = (em > 0.0f ? em : 13.0f) * 1.15f;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageEncodersSize(u32* num_encoders, u32* size) {
  if (!num_encoders || !size) return 2;
  *num_encoders = 0;
  *size = 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageEncoders(u32 /*num*/, u32 /*size*/, void* /*encoders*/) {
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipLoadImageFromStream(void* /*stream*/, void** image) {
  if (image) *image = nullptr;
  return 1;  // GenericError (honest fail when stream decoding not implemented)
}
i32 TRT_GUEST_ABI gdiplus_GdipSaveImageToFile(void* /*image*/, const u16* /*filename*/,
                                                     const void* /*clsid*/, const void* /*params*/) {
  return 1;  // GenericError
}


// ---- Wine MSIX GDI+ flat API completion ----------------------------------

// Graphics state, transforms & clipping
i32 TRT_GUEST_ABI gdiplus_GdipGraphicsClear(void* graphics, u32 color) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g) return 2;
  if (g->hdc) {
    i32 w = trt_raster::width(g->hdc);
    i32 h = trt_raster::height(g->hdc);
    if (w > 0 && h > 0) trt_raster::fill_argb(g->hdc, 0, 0, w, h, color);
  }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipFlush(void* graphics, i32 /*intention*/) {
  return obj_get(graphics, GP_GRAPHICS) ? 0 : 2;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetCompositingMode(void* graphics, i32* mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !mode) return 2;
  *mode = g->compositing_mode;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetCompositingQuality(void* graphics, i32* quality) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !quality) return 2;
  *quality = g->compositing_quality;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetInterpolationMode(void* graphics, i32* mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !mode) return 2;
  *mode = g->interp;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPixelOffsetMode(void* graphics, i32* mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !mode) return 2;
  *mode = g->pixel_offset;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetTextRenderingHint(void* graphics, i32* hint) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !hint) return 2;
  *hint = g->text_hint;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPageUnit(void* graphics, i32* unit) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !unit) return 2;
  *unit = g->page_unit;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetPageScale(void* graphics, float scale) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || scale <= 0.0f) return 2;
  g->page_scale = scale;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPageScale(void* graphics, float* scale) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !scale) return 2;
  *scale = g->page_scale;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipScaleWorldTransform(void* graphics, float sx, float sy, i32 order) {
  return gdiplus_GdipScaleTransform(graphics, sx, sy, order);
}
i32 TRT_GUEST_ABI gdiplus_GdipResetWorldTransform(void* graphics) {
  return gdiplus_GdipResetTransform(graphics);
}
i32 TRT_GUEST_ABI gdiplus_GdipMultiplyWorldTransform(void* graphics, void* matrix, i32 order) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!g || !m) return 2;
  float out[6];
  if (order == 0) mat_mul(m->m, g->m, out);
  else mat_mul(g->m, m->m, out);
  memcpy(g->m, out, sizeof(out));
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetClipRect(void* graphics, float x, float y, float w, float h, i32 mode) {
  return gdiplus_GdipSetClipRectI(graphics, f2i(x), f2i(y), f2i(w), f2i(h), mode);
}
i32 TRT_GUEST_ABI gdiplus_GdipSetClipRegion(void* graphics, void* region, i32 mode) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  gp_obj* r = obj_get(region, GP_REGION);
  if (!g || !r) return 2;
  if (r->rgn_infinite) return gdiplus_GdipResetClip(graphics);
  if (r->rgn_empty) return gdiplus_GdipSetClipRectI(graphics, 0, 0, 0, 0, mode);
  return gdiplus_GdipSetClipRect(graphics, r->rgn_rect[0], r->rgn_rect[1],
                                 r->rgn_rect[2], r->rgn_rect[3], mode);
}
i32 TRT_GUEST_ABI gdiplus_GdipGetClipBounds(void* graphics, float* rect) {
  gp_obj* g = obj_get(graphics, GP_GRAPHICS);
  if (!g || !rect) return 2;
  i32 l = 0, t = 0, r = 0, b = 0;
  if (g->hdc && trt_raster::clip_box(g->hdc, &l, &t, &r, &b)) {
    rect[0] = (float)l; rect[1] = (float)t;
    rect[2] = (float)(r - l); rect[3] = (float)(b - t);
  } else if (g->has_clip) {
    memcpy(rect, g->clip, 16);
  } else {
    rect[0] = 0.0f; rect[1] = 0.0f; rect[2] = 1920.0f; rect[3] = 1080.0f;
  }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetClipBoundsI(void* graphics, i32* rect) {
  if (!rect) return 2;
  float rf[4];
  i32 st = gdiplus_GdipGetClipBounds(graphics, rf);
  if (st != 0) return st;
  rect[0] = f2i(rf[0]); rect[1] = f2i(rf[1]);
  rect[2] = f2i(rf[2]); rect[3] = f2i(rf[3]);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetVisibleClipBounds(void* graphics, float* rect) {
  return gdiplus_GdipGetClipBounds(graphics, rect);
}
i32 TRT_GUEST_ABI gdiplus_GdipGetVisibleClipBoundsI(void* graphics, i32* rect) {
  return gdiplus_GdipGetClipBoundsI(graphics, rect);
}
i32 TRT_GUEST_ABI gdiplus_GdipIsClipEmpty(void* graphics, i32* result) {
  if (!result) return 2;
  float rf[4];
  i32 st = gdiplus_GdipGetClipBounds(graphics, rf);
  if (st != 0) return st;
  *result = (rf[2] <= 0.0f || rf[3] <= 0.0f) ? 1 : 0;
  return 0;
}

// Regions
i32 TRT_GUEST_ABI gdiplus_GdipCreateRegion(void** region) {
  if (!region) return 2;
  gp_obj* r = obj_new(GP_REGION);
  if (!r) return 3;
  r->rgn_infinite = true;
  r->rgn_empty = false;
  *region = r;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateRegionRect(const float* rect, void** region) {
  if (!rect || !region) return 2;
  gp_obj* r = obj_new(GP_REGION);
  if (!r) return 3;
  r->rgn_infinite = false;
  r->rgn_empty = (rect[2] <= 0.0f || rect[3] <= 0.0f);
  memcpy(r->rgn_rect, rect, 16);
  *region = r;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateRegionRectI(const i32* rect, void** region) {
  if (!rect || !region) return 2;
  float rf[4] = {(float)rect[0], (float)rect[1], (float)rect[2], (float)rect[3]};
  return gdiplus_GdipCreateRegionRect(rf, region);
}
i32 TRT_GUEST_ABI gdiplus_GdipDeleteRegion(void* region) {
  if (!obj_get(region, GP_REGION)) return 2;
  obj_delete(region);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCloneRegion(void* region, void** clone) {
  gp_obj* r = obj_get(region, GP_REGION);
  if (!r || !clone) return 2;
  gp_obj* c = obj_new(GP_REGION);
  if (!c) return 3;
  c->rgn_infinite = r->rgn_infinite;
  c->rgn_empty = r->rgn_empty;
  memcpy(c->rgn_rect, r->rgn_rect, 16);
  *clone = c;
  return 0;
}
static void gp_rgn_combine_rect(gp_obj* r, float x, float y, float w, float h, i32 mode) {
  bool in_empty = (w <= 0.0f || h <= 0.0f);
  if (mode == 0) {  // CombineModeReplace
    r->rgn_infinite = false;
    r->rgn_empty = in_empty;
    r->rgn_rect[0] = x; r->rgn_rect[1] = y; r->rgn_rect[2] = w; r->rgn_rect[3] = h;
    return;
  }
  if (mode == 1) {  // CombineModeIntersect
    if (in_empty || r->rgn_empty) { r->rgn_infinite = false; r->rgn_empty = true; return; }
    if (r->rgn_infinite) {
      r->rgn_infinite = false;
      r->rgn_rect[0] = x; r->rgn_rect[1] = y; r->rgn_rect[2] = w; r->rgn_rect[3] = h;
      return;
    }
    float l = r->rgn_rect[0] > x ? r->rgn_rect[0] : x;
    float t = r->rgn_rect[1] > y ? r->rgn_rect[1] : y;
    float r1 = r->rgn_rect[0] + r->rgn_rect[2], r2 = x + w;
    float b1 = r->rgn_rect[1] + r->rgn_rect[3], b2 = y + h;
    float rr = r1 < r2 ? r1 : r2;
    float bb = b1 < b2 ? b1 : b2;
    if (rr <= l || bb <= t) { r->rgn_empty = true; r->rgn_rect[2] = r->rgn_rect[3] = 0; }
    else { r->rgn_rect[0] = l; r->rgn_rect[1] = t; r->rgn_rect[2] = rr - l; r->rgn_rect[3] = bb - t; }
    return;
  }
  if (mode == 2) {  // CombineModeUnion
    if (in_empty || r->rgn_infinite) return;
    if (r->rgn_empty) {
      r->rgn_empty = false;
      r->rgn_rect[0] = x; r->rgn_rect[1] = y; r->rgn_rect[2] = w; r->rgn_rect[3] = h;
      return;
    }
    float l = r->rgn_rect[0] < x ? r->rgn_rect[0] : x;
    float t = r->rgn_rect[1] < y ? r->rgn_rect[1] : y;
    float r1 = r->rgn_rect[0] + r->rgn_rect[2], r2 = x + w;
    float b1 = r->rgn_rect[1] + r->rgn_rect[3], b2 = y + h;
    float rr = r1 > r2 ? r1 : r2;
    float bb = b1 > b2 ? b1 : b2;
    r->rgn_rect[0] = l; r->rgn_rect[1] = t; r->rgn_rect[2] = rr - l; r->rgn_rect[3] = bb - t;
    return;
  }
  if (mode == 4) {  // CombineModeExclude
    if (!in_empty && !r->rgn_empty && !r->rgn_infinite) {
      if (x <= r->rgn_rect[0] && y <= r->rgn_rect[1] &&
          x + w >= r->rgn_rect[0] + r->rgn_rect[2] &&
          y + h >= r->rgn_rect[1] + r->rgn_rect[3]) {
        r->rgn_empty = true;
      }
    }
  }
}
i32 TRT_GUEST_ABI gdiplus_GdipCombineRegionRect(void* region, const float* rect, i32 mode) {
  gp_obj* r = obj_get(region, GP_REGION);
  if (!r || !rect) return 2;
  gp_rgn_combine_rect(r, rect[0], rect[1], rect[2], rect[3], mode);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCombineRegionRectI(void* region, const i32* rect, i32 mode) {
  if (!rect) return 2;
  float rf[4] = {(float)rect[0], (float)rect[1], (float)rect[2], (float)rect[3]};
  return gdiplus_GdipCombineRegionRect(region, rf, mode);
}
i32 TRT_GUEST_ABI gdiplus_GdipCombineRegionRegion(void* region, void* region2, i32 mode) {
  gp_obj* r1 = obj_get(region, GP_REGION);
  gp_obj* r2 = obj_get(region2, GP_REGION);
  if (!r1 || !r2) return 2;
  if (r2->rgn_infinite) {
    if (mode == 0 || mode == 2) { r1->rgn_infinite = true; r1->rgn_empty = false; }
    else if (mode == 4) { r1->rgn_infinite = false; r1->rgn_empty = true; }
    return 0;
  }
  if (r2->rgn_empty) {
    if (mode == 0 || mode == 1) { r1->rgn_infinite = false; r1->rgn_empty = true; }
    return 0;
  }
  gp_rgn_combine_rect(r1, r2->rgn_rect[0], r2->rgn_rect[1], r2->rgn_rect[2], r2->rgn_rect[3], mode);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipIsVisibleRegionPoint(void* region, float x, float y,
                                                          void* /*graphics*/, i32* result) {
  gp_obj* r = obj_get(region, GP_REGION);
  if (!r || !result) return 2;
  if (r->rgn_infinite) { *result = 1; return 0; }
  if (r->rgn_empty) { *result = 0; return 0; }
  *result = (x >= r->rgn_rect[0] && x < r->rgn_rect[0] + r->rgn_rect[2] &&
             y >= r->rgn_rect[1] && y < r->rgn_rect[1] + r->rgn_rect[3]) ? 1 : 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipIsVisibleRegionPointI(void* region, i32 x, i32 y,
                                                           void* graphics, i32* result) {
  return gdiplus_GdipIsVisibleRegionPoint(region, (float)x, (float)y, graphics, result);
}
i32 TRT_GUEST_ABI gdiplus_GdipGetRegionBounds(void* region, void* /*graphics*/, float* rect) {
  gp_obj* r = obj_get(region, GP_REGION);
  if (!r || !rect) return 2;
  if (r->rgn_empty) { rect[0] = rect[1] = rect[2] = rect[3] = 0.0f; }
  else if (r->rgn_infinite) { rect[0] = -4194304.0f; rect[1] = -4194304.0f; rect[2] = 8388608.0f; rect[3] = 8388608.0f; }
  else { memcpy(rect, r->rgn_rect, 16); }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetRegionBoundsI(void* region, void* graphics, i32* rect) {
  if (!rect) return 2;
  float rf[4];
  i32 st = gdiplus_GdipGetRegionBounds(region, graphics, rf);
  if (st != 0) return st;
  rect[0] = f2i(rf[0]); rect[1] = f2i(rf[1]);
  rect[2] = f2i(rf[2]); rect[3] = f2i(rf[3]);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetEmpty(void* region) {
  gp_obj* r = obj_get(region, GP_REGION);
  if (!r) return 2;
  r->rgn_infinite = false;
  r->rgn_empty = true;
  memset(r->rgn_rect, 0, 16);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetInfinite(void* region) {
  gp_obj* r = obj_get(region, GP_REGION);
  if (!r) return 2;
  r->rgn_infinite = true;
  r->rgn_empty = false;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipTranslateRegion(void* region, float dx, float dy) {
  gp_obj* r = obj_get(region, GP_REGION);
  if (!r) return 2;
  if (!r->rgn_infinite && !r->rgn_empty) {
    r->rgn_rect[0] += dx;
    r->rgn_rect[1] += dy;
  }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipTranslateRegionI(void* region, i32 dx, i32 dy) {
  return gdiplus_GdipTranslateRegion(region, (float)dx, (float)dy);
}

// Drawing & Filling
i32 TRT_GUEST_ABI gdiplus_GdipDrawArc(void* g, void* pen, float x, float y, float w, float h,
                                             float startAngle, float sweepAngle) {
  return gdiplus_GdipDrawArcI(g, pen, f2i(x), f2i(y), f2i(w), f2i(h), startAngle, sweepAngle);
}
i32 TRT_GUEST_ABI gdiplus_GdipDrawPie(void* g, void* pen, float x, float y, float w, float h,
                                             float startAngle, float sweepAngle) {
  return gdiplus_GdipDrawPieI(g, pen, f2i(x), f2i(y), f2i(w), f2i(h), startAngle, sweepAngle);
}
i32 TRT_GUEST_ABI gdiplus_GdipDrawPolygon(void* graphics, void* pen, const float* points, i32 count) {
  if (!points || count < 2) return 2;
  std::vector<i32> ipt((size_t)count * 2);
  for (i32 i = 0; i < count * 2; ++i) ipt[i] = f2i(points[i]);
  return gdiplus_GdipDrawPolygonI(graphics, pen, ipt.data(), count);
}
i32 TRT_GUEST_ABI gdiplus_GdipDrawRectangles(void* g, void* pen, const float* rects, i32 count) {
  if (!rects || count <= 0) return 2;
  for (i32 i = 0; i < count; ++i) {
    i32 st = gdiplus_GdipDrawRectangle(g, pen, rects[i*4], rects[i*4+1], rects[i*4+2], rects[i*4+3]);
    if (st != 0) return st;
  }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipDrawRectanglesI(void* g, void* pen, const i32* rects, i32 count) {
  if (!rects || count <= 0) return 2;
  for (i32 i = 0; i < count; ++i) {
    i32 st = gdiplus_GdipDrawRectangleI(g, pen, rects[i*4], rects[i*4+1], rects[i*4+2], rects[i*4+3]);
    if (st != 0) return st;
  }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipFillPolygon(void* graphics, void* brush, const float* points,
                                                 i32 count, i32 fillMode) {
  if (!points || count < 3) return 2;
  std::vector<i32> ipt((size_t)count * 2);
  for (i32 i = 0; i < count * 2; ++i) ipt[i] = f2i(points[i]);
  return gdiplus_GdipFillPolygonI(graphics, brush, ipt.data(), count, fillMode);
}
i32 TRT_GUEST_ABI gdiplus_GdipFillPolygon2(void* graphics, void* brush, const float* points, i32 count) {
  return gdiplus_GdipFillPolygon(graphics, brush, points, count, 0);
}
i32 TRT_GUEST_ABI gdiplus_GdipFillPolygon2I(void* graphics, void* brush, const i32* points, i32 count) {
  return gdiplus_GdipFillPolygonI(graphics, brush, points, count, 0);
}
i32 TRT_GUEST_ABI gdiplus_GdipFillRectangles(void* g, void* brush, const float* rects, i32 count) {
  if (!rects || count <= 0) return 2;
  for (i32 i = 0; i < count; ++i) {
    i32 st = gdiplus_GdipFillRectangle(g, brush, rects[i*4], rects[i*4+1], rects[i*4+2], rects[i*4+3]);
    if (st != 0) return st;
  }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipFillRegion(void* g, void* brush, void* region) {
  gp_obj* r = obj_get(region, GP_REGION);
  if (!r) return 2;
  if (r->rgn_empty) return 0;
  if (r->rgn_infinite) return gdiplus_GdipFillRectangle(g, brush, 0, 0, 1920, 1080);
  return gdiplus_GdipFillRectangle(g, brush, r->rgn_rect[0], r->rgn_rect[1],
                                   r->rgn_rect[2], r->rgn_rect[3]);
}

// Pens & Brushes
i32 TRT_GUEST_ABI gdiplus_GdipGetPenColor(void* pen, u32* argb) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p || !argb) return 2;
  *argb = p->argb;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPenWidth(void* pen, float* width) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p || !width) return 2;
  *width = p->width;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPenDashStyle(void* pen, i32* style) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p || !style) return 2;
  *style = p->dash_style;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipClonePen(void* pen, void** clone) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p || !clone) return 2;
  gp_obj* c = obj_new(GP_PEN);
  if (!c) return 3;
  c->argb = p->argb;
  c->width = p->width;
  c->dash_style = p->dash_style;
  c->pen_mode = p->pen_mode;
  *clone = c;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetPenMode(void* pen, i32 mode) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p) return 2;
  p->pen_mode = mode;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPenMode(void* pen, i32* mode) {
  gp_obj* p = obj_get(pen, GP_PEN);
  if (!p || !mode) return 2;
  *mode = p->pen_mode;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateHatchBrush(i32 style, u32 forecol, u32 backcol, void** brush) {
  if (!brush) return 2;
  gp_obj* b = obj_new(GP_BRUSH);
  if (!b) return 3;
  b->hatch_style = style;
  b->argb = forecol;
  b->argb2 = backcol;
  *brush = b;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetHatchStyle(void* brush, i32* style) {
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!b || !style) return 2;
  *style = b->hatch_style;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetHatchForegroundColor(void* brush, u32* forecol) {
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!b || !forecol) return 2;
  *forecol = b->argb;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetHatchBackgroundColor(void* brush, u32* backcol) {
  gp_obj* b = obj_get(brush, GP_BRUSH);
  if (!b || !backcol) return 2;
  *backcol = b->argb2;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateLineBrush(const float* pt1, const float* pt2,
                                                     u32 col1, u32 col2, i32 /*wrapMode*/, void** brush) {
  if (!pt1 || !pt2 || !brush) return 2;
  gp_obj* b = obj_new(GP_BRUSH);
  if (!b) return 3;
  b->argb = col1;
  b->argb2 = col2;
  b->brush_gradient = true;
  float dx = pt2[0] - pt1[0], dy = pt2[1] - pt1[1];
  b->brush_angle = atan2f(dy, dx) * (180.0f / 3.14159265f);
  b->brush_rect[0] = f2i(pt1[0] < pt2[0] ? pt1[0] : pt2[0]);
  b->brush_rect[1] = f2i(pt1[1] < pt2[1] ? pt1[1] : pt2[1]);
  b->brush_rect[2] = f2i(fabsf(dx));
  b->brush_rect[3] = f2i(fabsf(dy));
  *brush = b;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateLineBrushI(const i32* pt1, const i32* pt2,
                                                      u32 col1, u32 col2, i32 wrapMode, void** brush) {
  if (!pt1 || !pt2) return 2;
  float f1[2] = {(float)pt1[0], (float)pt1[1]};
  float f2[2] = {(float)pt2[0], (float)pt2[1]};
  return gdiplus_GdipCreateLineBrush(f1, f2, col1, col2, wrapMode, brush);
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateLineBrushFromRect(const float* rect, u32 col1, u32 col2,
                                                             i32 mode, i32 wrapMode, void** brush) {
  if (!rect || !brush) return 2;
  i32 ri[4] = {f2i(rect[0]), f2i(rect[1]), f2i(rect[2]), f2i(rect[3])};
  float angle = (mode == 1) ? 90.0f : (mode == 2) ? 45.0f : (mode == 3) ? 135.0f : 0.0f;
  return gdiplus_GdipCreateLineBrushFromRectWithAngleI(ri, col1, col2, angle, 0, wrapMode, brush);
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateLineBrushFromRectI(const i32* rect, u32 col1, u32 col2,
                                                              i32 mode, i32 wrapMode, void** brush) {
  if (!rect || !brush) return 2;
  float angle = (mode == 1) ? 90.0f : (mode == 2) ? 45.0f : (mode == 3) ? 135.0f : 0.0f;
  return gdiplus_GdipCreateLineBrushFromRectWithAngleI(rect, col1, col2, angle, 0, wrapMode, brush);
}

// Paths
i32 TRT_GUEST_ABI gdiplus_GdipAddPathRectangleI(void* path, i32 x, i32 y, i32 w, i32 h) {
  return gdiplus_GdipAddPathRectangle(path, (float)x, (float)y, (float)w, (float)h);
}
i32 TRT_GUEST_ABI gdiplus_GdipAddPathEllipseI(void* path, i32 x, i32 y, i32 w, i32 h) {
  return gdiplus_GdipAddPathEllipse(path, (float)x, (float)y, (float)w, (float)h);
}
i32 TRT_GUEST_ABI gdiplus_GdipAddPathLineI(void* path, i32 x1, i32 y1, i32 x2, i32 y2) {
  return gdiplus_GdipAddPathLine(path, (float)x1, (float)y1, (float)x2, (float)y2);
}
i32 TRT_GUEST_ABI gdiplus_GdipAddPathArcI(void* path, i32 x, i32 y, i32 w, i32 h,
                                                 float startAngle, float sweepAngle) {
  return gdiplus_GdipAddPathArc(path, (float)x, (float)y, (float)w, (float)h, startAngle, sweepAngle);
}
i32 TRT_GUEST_ABI gdiplus_GdipAddPathPath(void* path, void* addingPath, i32 /*connect*/) {
  gp_obj* dst = obj_get(path, GP_PATH);
  gp_obj* src = obj_get(addingPath, GP_PATH);
  if (!dst || !src) return 2;
  for (const auto& op : src->ops) dst->ops.push_back(op);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipClonePath(void* path, void** clone) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p || !clone) return 2;
  gp_obj* c = obj_new(GP_PATH);
  if (!c) return 3;
  c->ops = p->ops;
  c->path_fill_mode = p->path_fill_mode;
  *clone = c;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPointCount(void* path, i32* count) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p || !count) return 2;
  i32 total = 0;
  for (const auto& op : p->ops) {
    if (op.kind == 4) total += (i32)(op.pts.size() / 2);
    else if (op.kind == 2) total += 2;
    else total += 4;
  }
  *count = total;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPathFillMode(void* path, i32* fillMode) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p || !fillMode) return 2;
  *fillMode = p->path_fill_mode;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetPathFillMode(void* path, i32 fillMode) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p) return 2;
  p->path_fill_mode = fillMode;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPathWorldBounds(void* path, float* bounds, void* /*matrix*/, void* /*pen*/) {
  gp_obj* p = obj_get(path, GP_PATH);
  if (!p || !bounds) return 2;
  if (p->ops.empty()) { bounds[0] = bounds[1] = bounds[2] = bounds[3] = 0.0f; return 0; }
  bool first = true;
  i32 l = 0, t = 0, r = 0, b = 0;
  auto add_pt = [&](i32 x, i32 y) {
    if (first) { l = r = x; t = b = y; first = false; }
    else { if (x < l) l = x; if (x > r) r = x; if (y < t) t = y; if (y > b) b = y; }
  };
  for (const auto& op : p->ops) {
    if (op.kind == 4) {
      for (size_t i = 0; i + 1 < op.pts.size(); i += 2) add_pt(op.pts[i], op.pts[i + 1]);
    } else if (op.kind == 2) {
      add_pt(op.i[0], op.i[1]); add_pt(op.i[2], op.i[3]);
    } else {
      add_pt(op.i[0], op.i[1]); add_pt(op.i[0] + op.i[2], op.i[1] + op.i[3]);
    }
  }
  bounds[0] = (float)l; bounds[1] = (float)t;
  bounds[2] = (float)(r - l); bounds[3] = (float)(b - t);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetPathWorldBoundsI(void* path, i32* bounds, void* matrix, void* pen) {
  if (!bounds) return 2;
  float bf[4];
  i32 st = gdiplus_GdipGetPathWorldBounds(path, bf, matrix, pen);
  if (st != 0) return st;
  bounds[0] = f2i(bf[0]); bounds[1] = f2i(bf[1]);
  bounds[2] = f2i(bf[2]); bounds[3] = f2i(bf[3]);
  return 0;
}

// Matrix
i32 TRT_GUEST_ABI gdiplus_GdipIsMatrixIdentity(void* matrix, i32* result) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m || !result) return 2;
  const float eps = 1e-5f;
  *result = (fabsf(m->m[0] - 1.0f) < eps && fabsf(m->m[1]) < eps &&
             fabsf(m->m[2]) < eps && fabsf(m->m[3] - 1.0f) < eps &&
             fabsf(m->m[4]) < eps && fabsf(m->m[5]) < eps) ? 1 : 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipIsMatrixInvertible(void* matrix, i32* result) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m || !result) return 2;
  float det = m->m[0] * m->m[3] - m->m[1] * m->m[2];
  *result = (fabsf(det) > 1e-6f) ? 1 : 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipIsMatrixEqual(void* m1, void* m2, i32* result) {
  gp_obj* a = obj_get(m1, GP_MATRIX);
  gp_obj* b = obj_get(m2, GP_MATRIX);
  if (!a || !b || !result) return 2;
  const float eps = 1e-5f;
  for (int i = 0; i < 6; ++i) {
    if (fabsf(a->m[i] - b->m[i]) >= eps) { *result = 0; return 0; }
  }
  *result = 1;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipVectorTransformMatrixPoints(void* matrix, float* pts, i32 count) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m || !pts || count <= 0) return 2;
  for (i32 i = 0; i < count; ++i) {
    float x = pts[i * 2], y = pts[i * 2 + 1];
    pts[i * 2]     = x * m->m[0] + y * m->m[2];
    pts[i * 2 + 1] = x * m->m[1] + y * m->m[3];
  }
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipShearMatrix(void* matrix, float shearX, float shearY, i32 order) {
  gp_obj* m = obj_get(matrix, GP_MATRIX);
  if (!m) return 2;
  float sh[6] = {1.0f, shearY, shearX, 1.0f, 0.0f, 0.0f};
  float out[6];
  if (order == 0) mat_mul(sh, m->m, out);
  else mat_mul(m->m, sh, out);
  memcpy(m->m, out, sizeof(out));
  return 0;
}

// Fonts, StringFormat & FontCollection
i32 TRT_GUEST_ABI gdiplus_GdipCreateFontFromLogfontW(void* /*hdc*/, const void* lf, void** font) {
  if (!lf || !font) return 2;
  gp_obj* f = obj_new(GP_FONT);
  if (!f) return 3;
  i32 h = *(const i32*)lf;
  f->width = h ? (float)(h < 0 ? -h : h) : 13.0f;
  i32 weight = *(const i32*)((const u8*)lf + 16);
  u8 italic = *((const u8*)lf + 20);
  f->font_style = (weight >= 700 ? 1 : 0) | (italic ? 2 : 0);
  *font = f;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCloneFont(void* font, void** cloneFont) {
  gp_obj* f = obj_get(font, GP_FONT);
  if (!f || !cloneFont) return 2;
  gp_obj* c = obj_new(GP_FONT);
  if (!c) return 3;
  c->width = f->width;
  c->font_style = f->font_style;
  c->font_unit = f->font_unit;
  *cloneFont = c;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetFontUnit(void* font, i32* unit) {
  gp_obj* f = obj_get(font, GP_FONT);
  if (!f || !unit) return 2;
  *unit = f->font_unit;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetFontHeightGivenDPI(void* font, float dpi, float* height) {
  gp_obj* f = obj_get(font, GP_FONT);
  if (!f || !height || dpi <= 0.0f) return 2;
  float em = f->width > 0.0f ? f->width : 13.0f;
  *height = em * (dpi / 96.0f) * 1.15f;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetEmHeight(void* fam, i32 /*style*/, u16* emHeight) {
  if (!fam || !emHeight) return 2;
  *emHeight = 2048;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetGenericFontFamilySerif(void** nativeFamily) {
  if (!nativeFamily) return 2;
  gp_obj* f = obj_new(GP_FONT);
  if (!f) return 3;
  f->width = 13.0f;
  *nativeFamily = f;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetGenericFontFamilyMonospace(void** nativeFamily) {
  return gdiplus_GdipGetGenericFontFamilySerif(nativeFamily);
}
i32 TRT_GUEST_ABI gdiplus_GdipStringFormatGetGenericDefault(void** format) {
  if (!format) return 2;
  gp_obj* f = obj_new(GP_FORMAT);
  if (!f) return 3;
  *format = f;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCloneStringFormat(void* format, void** newFormat) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || !newFormat) return 2;
  gp_obj* c = obj_new(GP_FORMAT);
  if (!c) return 3;
  c->align = f->align;
  c->line_align = f->line_align;
  c->fmt_flags = f->fmt_flags;
  c->fmt_trimming = f->fmt_trimming;
  *newFormat = c;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetStringFormatAlign(void* format, i32* align) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || !align) return 2;
  *align = f->align;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetStringFormatLineAlign(void* format, i32* align) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || !align) return 2;
  *align = f->line_align;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetStringFormatFlags(void* format, i32 flags) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f) return 2;
  f->fmt_flags = flags;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetStringFormatFlags(void* format, i32* flags) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || !flags) return 2;
  *flags = f->fmt_flags;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipSetStringFormatTrimming(void* format, i32 trimming) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f) return 2;
  f->fmt_trimming = trimming;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetStringFormatTrimming(void* format, i32* trimming) {
  gp_obj* f = obj_get(format, GP_FORMAT);
  if (!f || !trimming) return 2;
  *trimming = f->fmt_trimming;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipNewPrivateFontCollection(void** col) {
  return gdiplus_GdipNewInstalledFontCollection(col);
}
i32 TRT_GUEST_ABI gdiplus_GdipDeletePrivateFontCollection(void** col) {
  if (!col || !*col) return 2;
  obj_delete(*col);
  *col = nullptr;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipPrivateAddFontFile(void* col, const u16* filename) {
  return (col && filename && filename[0]) ? 0 : 2;
}
i32 TRT_GUEST_ABI gdiplus_GdipPrivateAddMemoryFont(void* col, const void* mem, i32 len) {
  return (col && mem && len > 0) ? 0 : 2;
}

// Image, Bitmap, Decoders & Attributes
i32 TRT_GUEST_ABI gdiplus_GdipLoadImageFromFile(const u16* filename, void** image) {
  return gdiplus_GdipCreateBitmapFromFile(filename, image);
}
i32 TRT_GUEST_ABI gdiplus_GdipCreateBitmapFromGraphics(i32 w, i32 h, void* /*target*/, void** bitmap) {
  if (w <= 0 || h <= 0 || !bitmap) return 2;
  gp_obj* b = obj_new(GP_IMAGE);
  if (!b) return 3;
  b->w = w; b->h = h; b->stride = w * 4;
  b->bits = (u32*)calloc((size_t)w * (size_t)h, sizeof(u32));
  b->owns_bits = true;
  if (!b->bits) { obj_delete(b); return 3; }
  *bitmap = b;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCloneBitmapAreaI(i32 x, i32 y, i32 w, i32 h, i32 /*format*/,
                                                      void* srcBitmap, void** dstBitmap) {
  gp_obj* s = obj_get(srcBitmap, GP_IMAGE);
  if (!s || !dstBitmap || w <= 0 || h <= 0) return 2;
  gp_obj* d = obj_new(GP_IMAGE);
  if (!d) return 3;
  d->w = w; d->h = h; d->stride = w * 4;
  d->bits = (u32*)calloc((size_t)w * (size_t)h, sizeof(u32));
  d->owns_bits = true;
  if (!d->bits) { obj_delete(d); return 3; }
  if (s->bits) {
    i32 sstride_px = s->stride ? (s->stride / 4) : s->w;
    for (i32 row = 0; row < h; ++row) {
      i32 sy = y + row;
      if (sy < 0 || sy >= s->h) continue;
      for (i32 col = 0; col < w; ++col) {
        i32 sx = x + col;
        if (sx < 0 || sx >= s->w) continue;
        d->bits[row * w + col] = s->bits[sy * sstride_px + sx];
      }
    }
  }
  *dstBitmap = d;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCloneBitmapArea(float x, float y, float w, float h, i32 format,
                                                     void* srcBitmap, void** dstBitmap) {
  return gdiplus_GdipCloneBitmapAreaI(f2i(x), f2i(y), f2i(w), f2i(h), format, srcBitmap, dstBitmap);
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageDimension(void* image, float* w, float* h) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !w || !h) return 2;
  *w = (float)b->w;
  *h = (float)b->h;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageType(void* image, i32* type) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !type) return 2;
  *type = 1;  // ImageTypeBitmap
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageFlags(void* image, u32* flags) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !flags) return 2;
  *flags = 0x12u;  // ImageFlagsHasAlpha | ImageFlagsColorSpaceRGB
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageHorizontalResolution(void* image, float* res) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !res) return 2;
  *res = 96.0f;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageVerticalResolution(void* image, float* res) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !res) return 2;
  *res = 96.0f;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageBounds(void* image, float* srcRect, i32* srcUnit) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !srcRect || !srcUnit) return 2;
  srcRect[0] = 0.0f; srcRect[1] = 0.0f;
  srcRect[2] = (float)b->w; srcRect[3] = (float)b->h;
  *srcUnit = 2;  // UnitPixel
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageDecodersSize(u32* numDecoders, u32* size) {
  if (!numDecoders || !size) return 2;
  *numDecoders = 0;
  *size = 0;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipGetImageDecoders(u32 /*num*/, u32 /*size*/, void* /*decoders*/) {
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipImageGetFrameDimensionsCount(void* image, u32* count) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !count) return 2;
  *count = 1u;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipImageGetFrameDimensionsList(void* image, void* dimIDs, u32 count) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !dimIDs || count == 0) return 2;
  // FrameDimensionPage GUID {7462DC86-6180-4C7E-8E3F-EE7333A7A483}
  static const u8 k_page_guid[16] = {
    0x86,0xDC,0x62,0x74, 0x80,0x61, 0x7E,0x4C,
    0x8E,0x3F, 0xEE,0x73,0x33,0xA7,0xA4,0x83
  };
  memcpy(dimIDs, k_page_guid, 16);
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipImageGetFrameCount(void* image, const void* /*dimID*/, u32* count) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || !count) return 2;
  *count = 1u;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipImageSelectActiveFrame(void* image, const void* /*dimID*/, u32 frameIdx) {
  gp_obj* b = obj_get(image, GP_IMAGE);
  if (!b || frameIdx != 0) return 2;
  return 0;
}
i32 TRT_GUEST_ABI gdiplus_GdipCloneImageAttributes(void* attrs, void** clone) {
  gp_obj* a = obj_get(attrs, GP_ATTRS);
  if (!a || !clone) return 2;
  gp_obj* c = obj_new(GP_ATTRS);
  if (!c) return 3;
  memcpy(c->color_matrix, a->color_matrix, sizeof(a->color_matrix));
  c->has_color_matrix = a->has_color_matrix;
  c->wrap_mode = a->wrap_mode;
  c->wrap_color = a->wrap_color;
  *clone = c;
  return 0;
}

int trt_bridge_register_gdiplus(void) {
  static const trt_named_fn k_gdiplus_fns[] = {
      {"GdiplusStartup", (void*)&gdiplus_GdiplusStartup},
      {"GdiplusShutdown", (void*)&gdiplus_GdiplusShutdown},
      {"GdipAlloc", (void*)&gdiplus_GdipAlloc},
      {"GdipFree", (void*)&gdiplus_GdipFree},
      {"GdipCreateFromHDC", (void*)&gdiplus_GdipCreateFromHDC},
      {"GdipCreateFromHDCEx", (void*)&gdiplus_GdipCreateFromHDCEx},
      {"GdipCreateFromHWND", (void*)&gdiplus_GdipCreateFromHWND},
      {"GdipDeleteGraphics", (void*)&gdiplus_GdipDeleteGraphics},
      {"GdipGetDC", (void*)&gdiplus_GdipGetDC},
      {"GdipReleaseDC", (void*)&gdiplus_GdipReleaseDC},
      {"GdipGetDpiX", (void*)&gdiplus_GdipGetDpiX},
      {"GdipGetDpiY", (void*)&gdiplus_GdipGetDpiY},
      {"GdipTranslateTransform", (void*)&gdiplus_GdipTranslateTransform},
      {"GdipResetTransform", (void*)&gdiplus_GdipResetTransform},
      {"GdipScaleTransform", (void*)&gdiplus_GdipScaleTransform},
      {"GdipRotateTransform", (void*)&gdiplus_GdipRotateTransform},
      {"GdipCreateMatrix", (void*)&gdiplus_GdipCreateMatrix},
      {"GdipCreateMatrix2", (void*)&gdiplus_GdipCreateMatrix2},
      {"GdipCloneMatrix", (void*)&gdiplus_GdipCloneMatrix},
      {"GdipDeleteMatrix", (void*)&gdiplus_GdipDeleteMatrix},
      {"GdipSetMatrixElements", (void*)&gdiplus_GdipSetMatrixElements},
      {"GdipGetMatrixElements", (void*)&gdiplus_GdipGetMatrixElements},
      {"GdipMultiplyMatrix", (void*)&gdiplus_GdipMultiplyMatrix},
      {"GdipTranslateMatrix", (void*)&gdiplus_GdipTranslateMatrix},
      {"GdipScaleMatrix", (void*)&gdiplus_GdipScaleMatrix},
      {"GdipRotateMatrix", (void*)&gdiplus_GdipRotateMatrix},
      {"GdipInvertMatrix", (void*)&gdiplus_GdipInvertMatrix},
      {"GdipTransformMatrixPoints", (void*)&gdiplus_GdipTransformMatrixPoints},
      {"GdipSetWorldTransform", (void*)&gdiplus_GdipSetWorldTransform},
      {"GdipGetWorldTransform", (void*)&gdiplus_GdipGetWorldTransform},
      {"GdipGetMatrixLastStatus", (void*)&gdiplus_GdipGetMatrixLastStatus},
      {"GdipTransformPoints", (void*)&gdiplus_GdipTransformPoints},
      {"GdipSetPageUnit", (void*)&gdiplus_GdipSetPageUnit},
      {"GdipSetSmoothingMode", (void*)&gdiplus_GdipSetSmoothingMode},
      {"GdipSetInterpolationMode", (void*)&gdiplus_GdipSetInterpolationMode},
      {"GdipSetPixelOffsetMode", (void*)&gdiplus_GdipSetPixelOffsetMode},
      {"GdipSetCompositingMode", (void*)&gdiplus_GdipSetCompositingMode},
      {"GdipSetCompositingQuality",
       (void*)&gdiplus_GdipSetCompositingQuality},
      {"GdipSetTextRenderingHint", (void*)&gdiplus_GdipSetTextRenderingHint},
      {"GdipCreateSolidFill", (void*)&gdiplus_GdipCreateSolidFill},
      {"GdipSetSolidFillColor", (void*)&gdiplus_GdipSetSolidFillColor},
      {"GdipGetSolidFillColor", (void*)&gdiplus_GdipGetSolidFillColor},
      {"GdipDeleteBrush", (void*)&gdiplus_GdipDeleteBrush},
      {"GdipCloneBrush", (void*)&gdiplus_GdipCloneBrush},
      {"GdipCreatePen1", (void*)&gdiplus_GdipCreatePen1},
      {"GdipCreatePen2", (void*)&gdiplus_GdipCreatePen2},
      {"GdipDeletePen", (void*)&gdiplus_GdipDeletePen},
      {"GdipSetPenColor", (void*)&gdiplus_GdipSetPenColor},
      {"GdipSetPenWidth", (void*)&gdiplus_GdipSetPenWidth},
      {"GdipSetPenEndCap", (void*)&gdiplus_GdipSetPenEndCap},
      {"GdipSetPenStartCap", (void*)&gdiplus_GdipSetPenStartCap},
      {"GdipSetPenLineJoin", (void*)&gdiplus_GdipSetPenLineJoin},
      {"GdipSetPenDashStyle", (void*)&gdiplus_GdipSetPenDashStyle},
      {"GdipSetPenLineCap197819", (void*)&gdiplus_GdipSetPenLineCap197819},
      {"GdipFillRectangleI", (void*)&gdiplus_GdipFillRectangleI},
      {"GdipFillRectangle", (void*)&gdiplus_GdipFillRectangle},
      {"GdipSaveGraphics", (void*)&gdiplus_GdipSaveGraphics},
      {"GdipRestoreGraphics", (void*)&gdiplus_GdipRestoreGraphics},
      {"GdipRotateWorldTransform", (void*)&gdiplus_GdipRotateWorldTransform},
      {"GdipTranslateWorldTransform",
       (void*)&gdiplus_GdipTranslateWorldTransform},
      {"GdipSetClipRectI", (void*)&gdiplus_GdipSetClipRectI},
      {"GdipResetClip", (void*)&gdiplus_GdipResetClip},
      {"GdipGetSmoothingMode", (void*)&gdiplus_GdipGetSmoothingMode},
      {"GdipImageRotateFlip", (void*)&gdiplus_GdipImageRotateFlip},
      {"GdipCreateHalftonePalette",
       (void*)&gdiplus_GdipCreateHalftonePalette},
      {"GdipCreateFontFromDC", (void*)&gdiplus_GdipCreateFontFromDC},
      {"GdipCreateFontFromLogfontA",
       (void*)&gdiplus_GdipCreateFontFromLogfontA},
      {"GdipCreateLineBrushFromRectWithAngleI",
       (void*)&gdiplus_GdipCreateLineBrushFromRectWithAngleI},
      {"GdipFillRectanglesI", (void*)&gdiplus_GdipFillRectanglesI},
      {"GdipDrawRectangleI", (void*)&gdiplus_GdipDrawRectangleI},
      {"GdipDrawRectangle", (void*)&gdiplus_GdipDrawRectangle},
      {"GdipDrawLineI", (void*)&gdiplus_GdipDrawLineI},
      {"GdipDrawLine", (void*)&gdiplus_GdipDrawLine},
      {"GdipDrawLinesI", (void*)&gdiplus_GdipDrawLinesI},
      {"GdipDrawLines", (void*)&gdiplus_GdipDrawLines},
      {"GdipFillEllipseI", (void*)&gdiplus_GdipFillEllipseI},
      {"GdipFillEllipse", (void*)&gdiplus_GdipFillEllipse},
      {"GdipDrawEllipseI", (void*)&gdiplus_GdipDrawEllipseI},
      {"GdipDrawEllipse", (void*)&gdiplus_GdipDrawEllipse},
      {"GdipFillPolygonI", (void*)&gdiplus_GdipFillPolygonI},
      {"GdipDrawPolygonI", (void*)&gdiplus_GdipDrawPolygonI},
      {"GdipDrawArcI", (void*)&gdiplus_GdipDrawArcI},
      {"GdipDrawPieI", (void*)&gdiplus_GdipDrawPieI},
      {"GdipCreatePath", (void*)&gdiplus_GdipCreatePath},
      {"GdipDeletePath", (void*)&gdiplus_GdipDeletePath},
      {"GdipResetPath", (void*)&gdiplus_GdipResetPath},
      {"GdipAddPathRectangle", (void*)&gdiplus_GdipAddPathRectangle},
      {"GdipAddPathEllipse", (void*)&gdiplus_GdipAddPathEllipse},
      {"GdipAddPathLine", (void*)&gdiplus_GdipAddPathLine},
      {"GdipAddPathLine2", (void*)&gdiplus_GdipAddPathLine2},
      {"GdipAddPathLines", (void*)&gdiplus_GdipAddPathLines},
      {"GdipAddPathArc", (void*)&gdiplus_GdipAddPathArc},
      {"GdipAddPathPolygon", (void*)&gdiplus_GdipAddPathPolygon},
      {"GdipAddPathPolygonI", (void*)&gdiplus_GdipAddPathPolygonI},
      {"GdipStartFigure", (void*)&gdiplus_GdipStartFigure},
      {"GdipClosePathFigure", (void*)&gdiplus_GdipClosePathFigure},
      {"GdipClosePathFigures", (void*)&gdiplus_GdipClosePathFigures},
      {"GdipFillPath", (void*)&gdiplus_GdipFillPath},
      {"GdipDrawPath", (void*)&gdiplus_GdipDrawPath},
      {"GdipCreateBitmapFromScan0", (void*)&gdiplus_GdipCreateBitmapFromScan0},
      {"GdipCreateBitmapFromFile", (void*)&gdiplus_GdipCreateBitmapFromFile},
      {"GdipCreateBitmapFromStream", (void*)&gdiplus_GdipCreateBitmapFromStream},
      {"GdipCreateBitmapFromHBITMAP", (void*)&gdiplus_GdipCreateBitmapFromHBITMAP},
      {"GdipCreateHICONFromBitmap", (void*)&gdiplus_GdipCreateHICONFromBitmap},
      {"GdipGetImagePaletteSize", (void*)&gdiplus_GdipGetImagePaletteSize},
      {"GdipGetImagePalette", (void*)&gdiplus_GdipGetImagePalette},
      {"GdipGetImagePixelFormat", (void*)&gdiplus_GdipGetImagePixelFormat},
      {"GdipGetImageGraphicsContext", (void*)&gdiplus_GdipGetImageGraphicsContext},
      {"GdipCloneImage", (void*)&gdiplus_GdipCloneImage},
      {"GdipDisposeImage", (void*)&gdiplus_GdipDisposeImage},
      {"GdipGetImageWidth", (void*)&gdiplus_GdipGetImageWidth},
      {"GdipGetImageHeight", (void*)&gdiplus_GdipGetImageHeight},
      {"GdipBitmapGetPixel", (void*)&gdiplus_GdipBitmapGetPixel},
      {"GdipBitmapSetPixel", (void*)&gdiplus_GdipBitmapSetPixel},
      {"GdipBitmapLockBits", (void*)&gdiplus_GdipBitmapLockBits},
      {"GdipBitmapUnlockBits", (void*)&gdiplus_GdipBitmapUnlockBits},
      {"GdipDrawImageI", (void*)&gdiplus_GdipDrawImageI},
      {"GdipDrawImage", (void*)&gdiplus_GdipDrawImage},
      {"GdipDrawImageRectI", (void*)&gdiplus_GdipDrawImageRectI},
      {"GdipDrawImageRect", (void*)&gdiplus_GdipDrawImageRect},
      {"GdipDrawImageRectRectI", (void*)&gdiplus_GdipDrawImageRectRectI},
      {"GdipDrawImageRectRect", (void*)&gdiplus_GdipDrawImageRectRect},
      {"GdipCreateImageAttributes", (void*)&gdiplus_GdipCreateImageAttributes},
      {"GdipDisposeImageAttributes",
       (void*)&gdiplus_GdipDisposeImageAttributes},
      {"GdipSetImageAttributesWrapMode",
       (void*)&gdiplus_GdipSetImageAttributesWrapMode},
      {"GdipSetImageAttributesColorMatrix",
       (void*)&gdiplus_GdipSetImageAttributesColorMatrix},
      {"GdipCreateFontFamilyFromName",
       (void*)&gdiplus_GdipCreateFontFamilyFromName},
      {"GdipDeleteFontFamily", (void*)&gdiplus_GdipDeleteFontFamily},
      {"GdipCreateFont", (void*)&gdiplus_GdipCreateFont},
      {"GdipDeleteFont", (void*)&gdiplus_GdipDeleteFont},
      {"GdipGetFontSize", (void*)&gdiplus_GdipGetFontSize},
      {"GdipCreateStringFormat", (void*)&gdiplus_GdipCreateStringFormat},
      {"GdipDeleteStringFormat", (void*)&gdiplus_GdipDeleteStringFormat},
      {"GdipSetStringFormatAlign", (void*)&gdiplus_GdipSetStringFormatAlign},
      {"GdipSetStringFormatLineAlign",
       (void*)&gdiplus_GdipSetStringFormatLineAlign},
      {"GdipGetGenericFontFamilySansSerif",
       (void*)&gdiplus_GdipGetGenericFontFamilySansSerif},
      {"GdipStringFormatGetGenericTypographic",
       (void*)&gdiplus_GdipStringFormatGetGenericTypographic},
      {"GdipCreateHBITMAPFromBitmap",
       (void*)&gdiplus_GdipCreateHBITMAPFromBitmap},
      {"GdipDrawString", (void*)&gdiplus_GdipDrawString},
      {"GdipMeasureString", (void*)&gdiplus_GdipMeasureString},
      {"GdipNewInstalledFontCollection", (void*)&gdiplus_GdipNewInstalledFontCollection},
      {"GdipGetFontCollectionFamilyCount", (void*)&gdiplus_GdipGetFontCollectionFamilyCount},
      {"GdipGetFontCollectionFamilyList", (void*)&gdiplus_GdipGetFontCollectionFamilyList},
      {"GdipCloneFontFamily", (void*)&gdiplus_GdipCloneFontFamily},
      {"GdipGetFamilyName", (void*)&gdiplus_GdipGetFamilyName},
      {"GdipIsStyleAvailable", (void*)&gdiplus_GdipIsStyleAvailable},
      {"GdipGetCellAscent", (void*)&gdiplus_GdipGetCellAscent},
      {"GdipGetCellDescent", (void*)&gdiplus_GdipGetCellDescent},
      {"GdipGetLineSpacing", (void*)&gdiplus_GdipGetLineSpacing},
      {"GdipGetFontStyle", (void*)&gdiplus_GdipGetFontStyle},
      {"GdipGetFontHeight", (void*)&gdiplus_GdipGetFontHeight},
      {"GdipGetImageEncodersSize", (void*)&gdiplus_GdipGetImageEncodersSize},
      {"GdipGetImageEncoders", (void*)&gdiplus_GdipGetImageEncoders},
      {"GdipLoadImageFromStream", (void*)&gdiplus_GdipLoadImageFromStream},
      {"GdipSaveImageToFile", (void*)&gdiplus_GdipSaveImageToFile},
      {"GdipGraphicsClear", (void*)&gdiplus_GdipGraphicsClear},
      {"GdipFlush", (void*)&gdiplus_GdipFlush},
      {"GdipGetCompositingMode", (void*)&gdiplus_GdipGetCompositingMode},
      {"GdipGetCompositingQuality", (void*)&gdiplus_GdipGetCompositingQuality},
      {"GdipGetInterpolationMode", (void*)&gdiplus_GdipGetInterpolationMode},
      {"GdipGetPixelOffsetMode", (void*)&gdiplus_GdipGetPixelOffsetMode},
      {"GdipGetTextRenderingHint", (void*)&gdiplus_GdipGetTextRenderingHint},
      {"GdipGetPageUnit", (void*)&gdiplus_GdipGetPageUnit},
      {"GdipSetPageScale", (void*)&gdiplus_GdipSetPageScale},
      {"GdipGetPageScale", (void*)&gdiplus_GdipGetPageScale},
      {"GdipScaleWorldTransform", (void*)&gdiplus_GdipScaleWorldTransform},
      {"GdipResetWorldTransform", (void*)&gdiplus_GdipResetWorldTransform},
      {"GdipMultiplyWorldTransform", (void*)&gdiplus_GdipMultiplyWorldTransform},
      {"GdipSetClipRect", (void*)&gdiplus_GdipSetClipRect},
      {"GdipSetClipRegion", (void*)&gdiplus_GdipSetClipRegion},
      {"GdipGetClipBounds", (void*)&gdiplus_GdipGetClipBounds},
      {"GdipGetClipBoundsI", (void*)&gdiplus_GdipGetClipBoundsI},
      {"GdipGetVisibleClipBounds", (void*)&gdiplus_GdipGetVisibleClipBounds},
      {"GdipGetVisibleClipBoundsI", (void*)&gdiplus_GdipGetVisibleClipBoundsI},
      {"GdipIsClipEmpty", (void*)&gdiplus_GdipIsClipEmpty},
      {"GdipCreateRegion", (void*)&gdiplus_GdipCreateRegion},
      {"GdipCreateRegionRect", (void*)&gdiplus_GdipCreateRegionRect},
      {"GdipCreateRegionRectI", (void*)&gdiplus_GdipCreateRegionRectI},
      {"GdipDeleteRegion", (void*)&gdiplus_GdipDeleteRegion},
      {"GdipCloneRegion", (void*)&gdiplus_GdipCloneRegion},
      {"GdipCombineRegionRect", (void*)&gdiplus_GdipCombineRegionRect},
      {"GdipCombineRegionRectI", (void*)&gdiplus_GdipCombineRegionRectI},
      {"GdipCombineRegionRegion", (void*)&gdiplus_GdipCombineRegionRegion},
      {"GdipIsVisibleRegionPoint", (void*)&gdiplus_GdipIsVisibleRegionPoint},
      {"GdipIsVisibleRegionPointI", (void*)&gdiplus_GdipIsVisibleRegionPointI},
      {"GdipGetRegionBounds", (void*)&gdiplus_GdipGetRegionBounds},
      {"GdipGetRegionBoundsI", (void*)&gdiplus_GdipGetRegionBoundsI},
      {"GdipSetEmpty", (void*)&gdiplus_GdipSetEmpty},
      {"GdipSetInfinite", (void*)&gdiplus_GdipSetInfinite},
      {"GdipTranslateRegion", (void*)&gdiplus_GdipTranslateRegion},
      {"GdipTranslateRegionI", (void*)&gdiplus_GdipTranslateRegionI},
      {"GdipDrawArc", (void*)&gdiplus_GdipDrawArc},
      {"GdipDrawPie", (void*)&gdiplus_GdipDrawPie},
      {"GdipDrawPolygon", (void*)&gdiplus_GdipDrawPolygon},
      {"GdipDrawRectangles", (void*)&gdiplus_GdipDrawRectangles},
      {"GdipDrawRectanglesI", (void*)&gdiplus_GdipDrawRectanglesI},
      {"GdipFillPolygon", (void*)&gdiplus_GdipFillPolygon},
      {"GdipFillPolygon2", (void*)&gdiplus_GdipFillPolygon2},
      {"GdipFillPolygon2I", (void*)&gdiplus_GdipFillPolygon2I},
      {"GdipFillRectangles", (void*)&gdiplus_GdipFillRectangles},
      {"GdipFillRegion", (void*)&gdiplus_GdipFillRegion},
      {"GdipGetPenColor", (void*)&gdiplus_GdipGetPenColor},
      {"GdipGetPenWidth", (void*)&gdiplus_GdipGetPenWidth},
      {"GdipGetPenDashStyle", (void*)&gdiplus_GdipGetPenDashStyle},
      {"GdipClonePen", (void*)&gdiplus_GdipClonePen},
      {"GdipSetPenMode", (void*)&gdiplus_GdipSetPenMode},
      {"GdipGetPenMode", (void*)&gdiplus_GdipGetPenMode},
      {"GdipCreateHatchBrush", (void*)&gdiplus_GdipCreateHatchBrush},
      {"GdipGetHatchStyle", (void*)&gdiplus_GdipGetHatchStyle},
      {"GdipGetHatchForegroundColor", (void*)&gdiplus_GdipGetHatchForegroundColor},
      {"GdipGetHatchBackgroundColor", (void*)&gdiplus_GdipGetHatchBackgroundColor},
      {"GdipCreateLineBrush", (void*)&gdiplus_GdipCreateLineBrush},
      {"GdipCreateLineBrushI", (void*)&gdiplus_GdipCreateLineBrushI},
      {"GdipCreateLineBrushFromRect", (void*)&gdiplus_GdipCreateLineBrushFromRect},
      {"GdipCreateLineBrushFromRectI", (void*)&gdiplus_GdipCreateLineBrushFromRectI},
      {"GdipAddPathRectangleI", (void*)&gdiplus_GdipAddPathRectangleI},
      {"GdipAddPathEllipseI", (void*)&gdiplus_GdipAddPathEllipseI},
      {"GdipAddPathLineI", (void*)&gdiplus_GdipAddPathLineI},
      {"GdipAddPathArcI", (void*)&gdiplus_GdipAddPathArcI},
      {"GdipAddPathPath", (void*)&gdiplus_GdipAddPathPath},
      {"GdipClonePath", (void*)&gdiplus_GdipClonePath},
      {"GdipGetPointCount", (void*)&gdiplus_GdipGetPointCount},
      {"GdipGetPathFillMode", (void*)&gdiplus_GdipGetPathFillMode},
      {"GdipSetPathFillMode", (void*)&gdiplus_GdipSetPathFillMode},
      {"GdipGetPathWorldBounds", (void*)&gdiplus_GdipGetPathWorldBounds},
      {"GdipGetPathWorldBoundsI", (void*)&gdiplus_GdipGetPathWorldBoundsI},
      {"GdipIsMatrixIdentity", (void*)&gdiplus_GdipIsMatrixIdentity},
      {"GdipIsMatrixInvertible", (void*)&gdiplus_GdipIsMatrixInvertible},
      {"GdipIsMatrixEqual", (void*)&gdiplus_GdipIsMatrixEqual},
      {"GdipVectorTransformMatrixPoints", (void*)&gdiplus_GdipVectorTransformMatrixPoints},
      {"GdipShearMatrix", (void*)&gdiplus_GdipShearMatrix},
      {"GdipCreateFontFromLogfontW", (void*)&gdiplus_GdipCreateFontFromLogfontW},
      {"GdipCloneFont", (void*)&gdiplus_GdipCloneFont},
      {"GdipGetFontUnit", (void*)&gdiplus_GdipGetFontUnit},
      {"GdipGetFontHeightGivenDPI", (void*)&gdiplus_GdipGetFontHeightGivenDPI},
      {"GdipGetEmHeight", (void*)&gdiplus_GdipGetEmHeight},
      {"GdipGetGenericFontFamilySerif", (void*)&gdiplus_GdipGetGenericFontFamilySerif},
      {"GdipGetGenericFontFamilyMonospace", (void*)&gdiplus_GdipGetGenericFontFamilyMonospace},
      {"GdipStringFormatGetGenericDefault", (void*)&gdiplus_GdipStringFormatGetGenericDefault},
      {"GdipCloneStringFormat", (void*)&gdiplus_GdipCloneStringFormat},
      {"GdipGetStringFormatAlign", (void*)&gdiplus_GdipGetStringFormatAlign},
      {"GdipGetStringFormatLineAlign", (void*)&gdiplus_GdipGetStringFormatLineAlign},
      {"GdipSetStringFormatFlags", (void*)&gdiplus_GdipSetStringFormatFlags},
      {"GdipGetStringFormatFlags", (void*)&gdiplus_GdipGetStringFormatFlags},
      {"GdipSetStringFormatTrimming", (void*)&gdiplus_GdipSetStringFormatTrimming},
      {"GdipGetStringFormatTrimming", (void*)&gdiplus_GdipGetStringFormatTrimming},
      {"GdipNewPrivateFontCollection", (void*)&gdiplus_GdipNewPrivateFontCollection},
      {"GdipDeletePrivateFontCollection", (void*)&gdiplus_GdipDeletePrivateFontCollection},
      {"GdipPrivateAddFontFile", (void*)&gdiplus_GdipPrivateAddFontFile},
      {"GdipPrivateAddMemoryFont", (void*)&gdiplus_GdipPrivateAddMemoryFont},
      {"GdipLoadImageFromFile", (void*)&gdiplus_GdipLoadImageFromFile},
      {"GdipCreateBitmapFromGraphics", (void*)&gdiplus_GdipCreateBitmapFromGraphics},
      {"GdipCloneBitmapArea", (void*)&gdiplus_GdipCloneBitmapArea},
      {"GdipCloneBitmapAreaI", (void*)&gdiplus_GdipCloneBitmapAreaI},
      {"GdipGetImageDimension", (void*)&gdiplus_GdipGetImageDimension},
      {"GdipGetImageType", (void*)&gdiplus_GdipGetImageType},
      {"GdipGetImageFlags", (void*)&gdiplus_GdipGetImageFlags},
      {"GdipGetImageHorizontalResolution", (void*)&gdiplus_GdipGetImageHorizontalResolution},
      {"GdipGetImageVerticalResolution", (void*)&gdiplus_GdipGetImageVerticalResolution},
      {"GdipGetImageBounds", (void*)&gdiplus_GdipGetImageBounds},
      {"GdipGetImageDecodersSize", (void*)&gdiplus_GdipGetImageDecodersSize},
      {"GdipGetImageDecoders", (void*)&gdiplus_GdipGetImageDecoders},
      {"GdipImageGetFrameDimensionsCount", (void*)&gdiplus_GdipImageGetFrameDimensionsCount},
      {"GdipImageGetFrameDimensionsList", (void*)&gdiplus_GdipImageGetFrameDimensionsList},
      {"GdipImageGetFrameCount", (void*)&gdiplus_GdipImageGetFrameCount},
      {"GdipImageSelectActiveFrame", (void*)&gdiplus_GdipImageSelectActiveFrame},
      {"GdipCloneImageAttributes", (void*)&gdiplus_GdipCloneImageAttributes},
  };
  trt_module_register("gdiplus.dll", TRT_ROUTE_BUILTIN, k_gdiplus_fns,
                      (int)(sizeof(k_gdiplus_fns) / sizeof(k_gdiplus_fns[0])));
  char line[128];
  snprintf(line, sizeof(line),
           "gdiplus: registered %d functions (rendering on the DC surface)",
           (int)(sizeof(k_gdiplus_fns) / sizeof(k_gdiplus_fns[0])));
  gp_log(line);
  return 0;
}

// uxtheme flat exports for managed WinForms P/Invoke (classic, unthemed).
int TRT_GUEST_ABI uxtheme_IsAppThemed(void) { return 0; }
int TRT_GUEST_ABI uxtheme_IsThemeActive(void) { return 0; }
void* TRT_GUEST_ABI uxtheme_OpenThemeData(void*, const u16*) { return nullptr; }
void* TRT_GUEST_ABI uxtheme_OpenThemeDataEx(void*, const u16*, u32) { return nullptr; }
i32 TRT_GUEST_ABI uxtheme_CloseThemeData(void*) { return 0; }
i32 TRT_GUEST_ABI uxtheme_DrawThemeBackground(void*, void*, int, int, const void*, const void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_DrawThemeText(void*, void*, int, int, const u16*, int, u32, u32, const void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeColor(void*, int, int, int, u32* c) { if (c) *c = 0; return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeInt(void*, int, int, int, int* v) { if (v) *v = 0; return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeBool(void*, int, int, int, int* v) { if (v) *v = 0; return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeMargins(void*, void*, int, int, int, const void*, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemePartSize(void*, void*, int, int, const void*, int, void*) { return (i32)0x80004001u; }
u32 TRT_GUEST_ABI uxtheme_GetThemeSysColor(void*, int) { return 0; }
int TRT_GUEST_ABI uxtheme_IsThemePartDefined(void*, int, int) { return 0; }
int TRT_GUEST_ABI uxtheme_IsThemeBackgroundPartiallyTransparent(void*, int, int) { return 0; }
i32 TRT_GUEST_ABI uxtheme_EnableThemeDialogTexture(void*, u32) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_SetWindowTheme(void*, const u16*, const u16*) { return (i32)0x80004001u; }
void TRT_GUEST_ABI uxtheme_SetThemeAppProperties(u32) {}
u32 TRT_GUEST_ABI uxtheme_GetThemeAppProperties(void) { return 3; }
i32 TRT_GUEST_ABI uxtheme_GetCurrentThemeName(u16*, int, u16*, int, u16*, int) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_DrawThemeEdge(void*, void*, int, int, const void*, u32, u32, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeBackgroundContentRect(void*, void*, int, int, const void*, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeBackgroundExtent(void*, void*, int, int, const void*, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeTextExtent(void*, void*, int, int, const u16*, int, u32, const void*, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeTextMetrics(void*, void*, int, int, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeFont(void*, void*, int, int, int, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeString(void*, int, int, int, u16*, int) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeEnumValue(void*, int, int, int, int* v) { if (v) *v = 0; return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemePosition(void*, int, int, int, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeRect(void*, int, int, int, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeStream(void*, int, int, int, void**, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeFilename(void*, int, int, int, u16*, int) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeSysBool(void*, int) { return 0; }
u32 TRT_GUEST_ABI uxtheme_GetThemeSysColorBrush(void*, int) { return 0; }
i32 TRT_GUEST_ABI uxtheme_GetThemeSysFont(void*, int, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeSysInt(void*, int, int* v) { if (v) *v = 0; return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeSysSize(void*, int) { return 0; }
i32 TRT_GUEST_ABI uxtheme_GetThemeSysString(void*, int, u16*, int) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_DrawThemeIcon(void*, void*, int, int, const void*, void*, int) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_HitTestThemeBackground(void*, void*, int, int, u32, const void*, void*, int, int, int* v) { if (v) *v = 0; return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_DrawThemeParentBackground(void*, void*, void*) { return (i32)0x80004001u; }
int TRT_GUEST_ABI uxtheme_IsThemeDialogTextureEnabled(void*) { return 0; }
i32 TRT_GUEST_ABI uxtheme_EnableTheming(int) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_BufferedPaintInit(void) { return 0; }
i32 TRT_GUEST_ABI uxtheme_BufferedPaintUnInit(void) { return 0; }
void* TRT_GUEST_ABI uxtheme_BeginBufferedPaint(void*, const void*, int, void*, void**) { return nullptr; }
i32 TRT_GUEST_ABI uxtheme_EndBufferedPaint(void*, int) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_BufferedPaintClear(void*, const void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_BufferedPaintSetAlpha(void*, const void*, unsigned char) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetBufferedPaintBits(void*, void**, int* v) { if (v) *v = 0; return (i32)0x80004001u; }
void* TRT_GUEST_ABI uxtheme_GetBufferedPaintDC(void*) { return nullptr; }
void* TRT_GUEST_ABI uxtheme_GetBufferedPaintTargetDC(void*) { return nullptr; }
i32 TRT_GUEST_ABI uxtheme_GetBufferedPaintTargetRect(void*, void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_DrawThemeTextEx(void*, void*, int, int, const u16*, int, u32, void*, const void*) { return (i32)0x80004001u; }
i32 TRT_GUEST_ABI uxtheme_GetThemeTransitionDuration(void*, int, int, int, int, u32* v) { if (v) *v = 0; return (i32)0x80004001u; }

}  // extern "C"
