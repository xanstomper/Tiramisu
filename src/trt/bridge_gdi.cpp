// tiramisu/src/trt/bridge_gdi.cpp
// GDI32 bridge. See bridge_gdi.h.
//
// Object table: every object carries a type tag and its bytes (LOGFONTW
// for fonts, color for brushes/pens, pixel buffer for bitmaps/DIB sections).
// Handles are 0xGCxxxxxx-tagged values the guest treats as opaque HGDIOBJ.
// DCs are the USER32 DC records (shared with bridge_user32 via
// trt_user32_dc_*); the per-DC "selected object" state lives there.
#include "bridge_gdi.h"
#include "bridge_opengl32.h"
#include "codepage.h"  // fonts-ime-locale stage1
#include "bridge_user32.h"
#include "gdi_raster.h"
#include "input.h"
#include "thunk.h"
#include "trt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

namespace gdilog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) gdilog::line(s_)

// Defined later in this file (DC text state section and the DC state stack);
// declared at file scope so early callers (SaveDC, the DC forget hook) reach
// the same entities instead of anonymous-namespace duplicates.
extern "C" bool dc_text_state(void* hdc, trt_dc_text_state* st);
extern "C" void dc_saved_forget(void* hdc);

namespace {

constexpr u32 TRT_GDI_OBJ_FONT = 1;
constexpr u32 TRT_GDI_OBJ_BRUSH = 2;
constexpr u32 TRT_GDI_OBJ_PEN = 3;
constexpr u32 TRT_GDI_OBJ_REGION = 4;
constexpr u32 TRT_GDI_OBJ_BITMAP = 5;
constexpr u32 TRT_GDI_OBJ_PALETTE = 6;

// LOGFONTW is 28 fixed bytes + lfFaceName[32] * 2 bytes = 92. The old 96
// read four bytes past the caller's struct (ASan stack-buffer-overflow in
// CreateFontIndirectW) and made GetObjectW report a size nobody allocated.
constexpr u32 LF_BYTES = 92;

struct rg_rect { i32 l, t, r, b; };

struct gdi_obj {
  u32 type;
  u32 size;          // payload bytes (0 = stateless, e.g. solid brush color)
  u8 data[LF_BYTES]; // LOGFONTW copy for fonts
  u32 color;         // COLORREF for brushes/pens
  i32 bm_w;          // bitmap width
  i32 bm_h;          // bitmap height
  u16 bm_bpp;        // bitmap bits per pixel
  void* bm_bits;     // allocated DIB/bitmap pixel buffer
  u16 dib_color_count;
  u32 dib_colors[256];
  u16 pal_count;
  u32 pal_entries[256];
  i32 rg_l, rg_t, rg_r, rg_b;  // region bounds cache (all zero when empty)
  // Exact rectilinear region: normalized non-overlapping rect bands
  // (rg_rects, defined with the region algebra below). Heap-owned; freed by
  // DeleteObject / obj_alloc reuse.
  std::vector<rg_rect>* rg_set;
  i32 pen_width;    // CreatePen/ExtCreatePen width (0 = cosmetic 1px)
  u32 pen_style;
  bool used;
};
constexpr int GDI_MAX_OBJECTS = 128;
gdi_obj g_objs[GDI_MAX_OBJECTS];

constexpr u32 GDI_HANDLE_TAG = 0x67430000u; // 'gC'

u32 handle_index(u32 h) { return h & 0xFFFFu; }

void* make_handle(int slot) {
  return (void*)(uintptr_t)(GDI_HANDLE_TAG | (u32)(slot + 1));
}

gdi_obj* obj_by_handle(u32 h) {
  if ((h & 0xFFFF0000u) != GDI_HANDLE_TAG) return nullptr;
  const u32 idx = handle_index(h);
  if (idx == 0 || idx > GDI_MAX_OBJECTS) return nullptr;
  gdi_obj* o = &g_objs[idx - 1];
  return o->used ? o : nullptr;
}

int obj_alloc(u32 type) {
  for (int i = 0; i < GDI_MAX_OBJECTS; ++i) {
    if (!g_objs[i].used) {
      delete g_objs[i].rg_set;
      free(g_objs[i].bm_bits);
      memset(&g_objs[i], 0, sizeof(g_objs[i]));
      g_objs[i].used = true;
      g_objs[i].type = type;
      return i;
    }
  }
  return -1;
}

// ---- font registry: the actual font set (fonts-ime-locale stage2) ---------------------------------
// The rasterizer (gdi_raster.cpp) draws ONE embedded face: an 8x16
// DejaVu Sans Mono-derived coverage font covering U+0020..U+007E and
// U+00A0..U+00FF (gdi_font8x16.h); anything else draws a hollow box.
// Enumeration, GetTextFace and tmCharSet must say exactly that, plus any
// family a game really added with AddFontResource/AddFontMemResourceEx
// (parsed from the sfnt name table). A requested face that is not in the
// set falls back to the embedded face and the substitution is NAMED in
// the log once per face -- the old code enumerated nothing (callbacks
// never fired, return 1) while GetTextFace echoed the requested name,
// so a game could neither discover nor verify the font it got.
struct font_face_entry {
  std::string family;   // UTF-8
  std::string style;    // "Regular", "Bold", ...
  std::string source;   // guest path / "memory:<handle>" / "embedded"
  u8 charset = 0;       // ANSI_CHARSET
  u8 pitch_family = 0x31;  // FIXED_PITCH | FF_MODERN
  u32 font_type = 1;    // RASTER_FONTTYPE; added sfnt = TRUETYPE (4)
  bool enumerable = true;
  int refcount = 1;
};
std::mutex g_font_mu;
std::vector<font_face_entry> g_font_faces;
std::vector<std::string> g_font_fallback_named;

const char* k_embedded_family = "DejaVu Sans Mono";

void font_registry_init_locked() {
  if (!g_font_faces.empty()) return;
  font_face_entry e;
  e.family = k_embedded_family;
  e.style = "Regular";
  e.source = "embedded";
  e.charset = 0;              // ANSI_CHARSET: Latin-1 coverage only
  e.pitch_family = 0x31;      // FIXED_PITCH | FF_MODERN (monospace cell)
  e.font_type = 1;            // RASTER_FONTTYPE (bitmap coverage font)
  e.enumerable = true;
  e.refcount = 1;
  g_font_faces.push_back(e);
}

std::string font_utf16_to_utf8(const u16* w, int max_units) {
  std::string out;
  if (!w) return out;
  for (int i = 0; i < max_units && w[i]; ++i) {
    u32 c = w[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < max_units &&
        w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
      c = 0x10000u + (((c - 0xD800) << 10) | (u32)(w[i + 1] - 0xDC00));
      ++i;
    }
    if (c < 0x80) out.push_back((char)c);
    else if (c < 0x800) {
      out.push_back((char)(0xC0 | (c >> 6)));
      out.push_back((char)(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
      out.push_back((char)(0xE0 | (c >> 12)));
      out.push_back((char)(0x80 | ((c >> 6) & 0x3F)));
      out.push_back((char)(0x80 | (c & 0x3F)));
    } else {
      out.push_back((char)(0xF0 | (c >> 18)));
      out.push_back((char)(0x80 | ((c >> 12) & 0x3F)));
      out.push_back((char)(0x80 | ((c >> 6) & 0x3F)));
      out.push_back((char)(0x80 | (c & 0x3F)));
    }
  }
  return out;
}

bool font_ieq(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char ca = a[i], cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
    if (ca != cb) return false;
  }
  return true;
}

// Index into g_font_faces for a requested family (exact, or
// "Family Style"), or -1. Caller holds g_font_mu.
int font_find_locked(const std::string& family) {
  font_registry_init_locked();
  if (family.empty()) return 0;
  for (size_t i = 0; i < g_font_faces.size(); ++i) {
    if (font_ieq(g_font_faces[i].family, family)) return (int)i;
    const std::string full = g_font_faces[i].family + " " +
                             g_font_faces[i].style;
    if (font_ieq(full, family)) return (int)i;
  }
  return -1;
}

// Resolve a requested LOGFONT face to the physical entry that will
// render it, naming the substitution once per missing face.
font_face_entry font_resolve_face(const std::string& requested,
                                  u8 requested_charset) {
  std::lock_guard<std::mutex> lk(g_font_mu);
  font_registry_init_locked();
  const int idx = font_find_locked(requested);
  if (idx >= 0) return g_font_faces[(size_t)idx];
  bool named = false;
  for (const auto& n : g_font_fallback_named)
    if (font_ieq(n, requested)) named = true;
  if (!named) {
    g_font_fallback_named.push_back(requested);
    char line[256];
    snprintf(line, sizeof(line),
             "gdi32: font fallback: '%s' (charset %u) is not installed -> "
             "'%s' embedded Latin-1 face renders it (unsupported "
             "scripts draw boxes)",
             requested.c_str(), (unsigned)requested_charset,
             k_embedded_family);
    log_line(line);
  }
  return g_font_faces[0];
}

std::vector<font_face_entry> font_snapshot() {
  std::lock_guard<std::mutex> lk(g_font_mu);
  font_registry_init_locked();
  return g_font_faces;
}

// Register (or refcount) an added family. Returns fonts registered.
int font_register_added(const std::string& family, const std::string& style,
                        const std::string& source, u8 charset,
                        bool enumerable) {
  if (family.empty()) return 0;
  std::lock_guard<std::mutex> lk(g_font_mu);
  font_registry_init_locked();
  for (auto& e : g_font_faces) {
    if (font_ieq(e.family, family) && font_ieq(e.source, source)) {
      ++e.refcount;
      return 1;
    }
  }
  font_face_entry e;
  e.family = family;
  e.style = style.empty() ? "Regular" : style;
  e.source = source;
  e.charset = charset;
  e.pitch_family = 0x22;  // VARIABLE_PITCH | FF_SWISS claim of a real sfnt;
                          // cell metrics still come from the LOGFONT cell
  e.font_type = 4;        // TRUETYPE_FONTTYPE
  e.enumerable = enumerable;
  e.refcount = 1;
  g_font_faces.push_back(e);
  return 1;
}

// Drop one reference to every family from `source`. Returns families
// whose refcount reached zero (removed), or -1 when source is unknown.
int font_unregister_source(const std::string& source) {
  std::lock_guard<std::mutex> lk(g_font_mu);
  font_registry_init_locked();
  int removed = 0;
  bool known = false;
  for (size_t i = 1; i < g_font_faces.size();) {  // [0] is embedded
    if (!font_ieq(g_font_faces[i].source, source)) { ++i; continue; }
    known = true;
    if (--g_font_faces[i].refcount <= 0) {
      g_font_faces.erase(g_font_faces.begin() + (long)i);
      ++removed;
    } else {
      ++i;
    }
  }
  return known ? removed : -1;
}

// ---- regions: exact rectilinear algebra ----------------------------------
// A region is a normalized set of non-overlapping rectangles (scanline
// bands: sorted by top then left, adjacent bands with identical span sets
// merged into taller rects). Rectilinear shapes are exact. Curved and
// polygon shapes are scanline-rasterized once at creation with pixel-centre
// sampling, so every later operation -- CombineRgn in all five modes,
// EqualRgn, GetRegionData/ExtCreateRegion, clip selection, FillRgn -- is
// exact boolean algebra on that pixel set. The old one-shape model answered
// CombineRgn OR with a bounding box, partial DIFF with the unchanged source
// and XOR/complex results with ERROR; none of that survives here.
using rg_rects = std::vector<rg_rect>;
constexpr size_t RG_MAX_RECTS = 65536;
// Scanline rasterization budget for curved/polygon creation (pixels). A
// shape whose bounding box exceeds it fails by name instead of allocating
// an unbounded band list.
constexpr i64 RG_MAX_AREA = (i64)1 << 26;

bool rg_area_ok(i32 l, i32 t, i32 r, i32 b) {
  const i64 w = (i64)r - (i64)l, h = (i64)b - (i64)t;
  return w > 0 && h > 0 && w <= RG_MAX_AREA && h <= RG_MAX_AREA &&
         w * h <= RG_MAX_AREA;
}

// Merge x-intervals (sorted by left) into disjoint spans.
std::vector<std::pair<i32, i32>> rg_merge_spans(
    std::vector<std::pair<i32, i32>> spans) {
  std::sort(spans.begin(), spans.end());
  std::vector<std::pair<i32, i32>> out;
  for (const auto& s : spans) {
    if (s.second <= s.first) continue;
    if (!out.empty() && s.first <= out.back().second) {
      if (s.second > out.back().second) out.back().second = s.second;
    } else {
      out.push_back(s);
    }
  }
  return out;
}

// Boolean combine of two merged span sets. mode: 1 AND, 2 OR, 3 XOR, 4 DIFF.
std::vector<std::pair<i32, i32>> rg_combine_spans(
    const std::vector<std::pair<i32, i32>>& a,
    const std::vector<std::pair<i32, i32>>& b, int mode) {
  if (mode == 2) {  // OR
    std::vector<std::pair<i32, i32>> all = a;
    all.insert(all.end(), b.begin(), b.end());
    return rg_merge_spans(std::move(all));
  }
  std::vector<std::pair<i32, i32>> out;
  size_t i = 0, j = 0;
  // Sweep elementary segments between consecutive critical x coordinates.
  std::vector<i32> xs;
  xs.reserve((a.size() + b.size()) * 2);
  for (const auto& s : a) { xs.push_back(s.first); xs.push_back(s.second); }
  for (const auto& s : b) { xs.push_back(s.first); xs.push_back(s.second); }
  std::sort(xs.begin(), xs.end());
  xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
  for (size_t k = 0; k + 1 < xs.size(); ++k) {
    const i32 x0 = xs[k], x1 = xs[k + 1];
    while (i < a.size() && a[i].second <= x0) ++i;
    while (j < b.size() && b[j].second <= x0) ++j;
    const bool in_a = i < a.size() && a[i].first <= x0 && x0 < a[i].second;
    const bool in_b = j < b.size() && b[j].first <= x0 && x0 < b[j].second;
    const bool keep = mode == 1 ? (in_a && in_b)
                      : mode == 3 ? (in_a != in_b)
                                  : (in_a && !in_b);  // DIFF
    if (!keep) continue;
    if (!out.empty() && out.back().second == x0)
      out.back().second = x1;
    else
      out.push_back(std::make_pair(x0, x1));
  }
  return out;
}

// Spans of `rects` covering the horizontal band [y0, y1).
std::vector<std::pair<i32, i32>> rg_band_spans(const rg_rects& rects, i32 y0,
                                               i32 y1) {
  std::vector<std::pair<i32, i32>> spans;
  for (const rg_rect& r : rects)
    if (r.t <= y0 && r.b >= y1 && r.r > r.l)
      spans.push_back(std::make_pair(r.l, r.r));
  return rg_merge_spans(std::move(spans));
}

// Emit one band of spans, merging into the previous band's rects when the
// span set is identical and the bands are contiguous.
void rg_emit_band(rg_rects* out, i32 y0, i32 y1,
                  const std::vector<std::pair<i32, i32>>& spans,
                  std::vector<std::pair<i32, i32>>* prev_spans, i32* prev_b) {
  if (spans.empty()) {
    prev_spans->clear();
    *prev_b = y1;
    return;
  }
  if (*prev_b == y0 && *prev_spans == spans &&
      out->size() >= spans.size()) {
    bool merged = true;
    for (size_t k = 0; k < spans.size(); ++k) {
      rg_rect& r = (*out)[out->size() - spans.size() + k];
      if (r.l != spans[k].first || r.r != spans[k].second || r.b != y0)
        merged = false;
    }
    if (merged) {
      for (size_t k = 0; k < spans.size(); ++k)
        (*out)[out->size() - spans.size() + k].b = y1;
      *prev_b = y1;
      return;
    }
  }
  for (const auto& s : spans) out->push_back(rg_rect{s.first, y0, s.second, y1});
  *prev_spans = spans;
  *prev_b = y1;
}

// Normalize an arbitrary rect list into band form.
rg_rects rg_normalize(rg_rects in) {
  rg_rects rects;
  std::vector<i32> ys;
  for (const rg_rect& r : in) {
    if (r.r <= r.l || r.b <= r.t) continue;
    rects.push_back(r);
    ys.push_back(r.t);
    ys.push_back(r.b);
  }
  if (rects.empty()) return rg_rects();
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
  rg_rects out;
  std::vector<std::pair<i32, i32>> prev;
  i32 prev_b = ys[0];
  for (size_t k = 0; k + 1 < ys.size(); ++k)
    rg_emit_band(&out, ys[k], ys[k + 1], rg_band_spans(rects, ys[k], ys[k + 1]),
                 &prev, &prev_b);
  return out;
}

// Exact boolean combine (mode 1..4) of two normalized regions.
rg_rects rg_combine(const rg_rects& a, const rg_rects& b, int mode) {
  std::vector<i32> ys;
  ys.reserve((a.size() + b.size()) * 2);
  for (const rg_rect& r : a) { ys.push_back(r.t); ys.push_back(r.b); }
  for (const rg_rect& r : b) { ys.push_back(r.t); ys.push_back(r.b); }
  if (ys.empty()) return rg_rects();
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
  rg_rects out;
  std::vector<std::pair<i32, i32>> prev;
  i32 prev_b = ys[0];
  for (size_t k = 0; k + 1 < ys.size(); ++k) {
    auto spans = rg_combine_spans(rg_band_spans(a, ys[k], ys[k + 1]),
                                  rg_band_spans(b, ys[k], ys[k + 1]), mode);
    rg_emit_band(&out, ys[k], ys[k + 1], spans, &prev, &prev_b);
    if (out.size() > RG_MAX_RECTS) break;  // caller rejects by name
  }
  return out;
}

int rg_type_of(const rg_rects& v) {
  return v.empty() ? 1 : v.size() == 1 ? 2 : 3;  // NULL/SIMPLE/COMPLEX
}

const rg_rects& rg_get(const gdi_obj* o) {
  static const rg_rects k_empty;
  return (o && o->rg_set) ? *o->rg_set : k_empty;
}

// Store a normalized rect set into a region object and refresh its cached
// bounds (rg_l..rg_b; all zero when empty, matching GetRgnBox on NULLREGION).
void rg_store(gdi_obj* o, rg_rects v) {
  if (!o->rg_set) o->rg_set = new rg_rects();
  *o->rg_set = std::move(v);
  o->rg_l = o->rg_t = o->rg_r = o->rg_b = 0;
  bool first = true;
  for (const rg_rect& r : *o->rg_set) {
    if (first) {
      o->rg_l = r.l; o->rg_t = r.t; o->rg_r = r.r; o->rg_b = r.b;
      first = false;
    } else {
      if (r.l < o->rg_l) o->rg_l = r.l;
      if (r.t < o->rg_t) o->rg_t = r.t;
      if (r.r > o->rg_r) o->rg_r = r.r;
      if (r.b > o->rg_b) o->rg_b = r.b;
    }
  }
}

bool rg_contains(const gdi_obj* o, i32 x, i32 y) {
  for (const rg_rect& r : rg_get(o)) {
    if (y < r.t) break;  // bands are sorted by top
    if (y < r.b && x >= r.l && x < r.r) return true;
  }
  return false;
}

// Scanline-rasterize a pixel-centre predicate over [l,r) x [t,b).
// Caller checked rg_area_ok. Rows with identical span sets merge into bands.
template <typename Pred>
rg_rects rg_from_predicate(i32 l, i32 t, i32 r, i32 b, Pred pred) {
  rg_rects out;
  std::vector<std::pair<i32, i32>> prev;
  i32 prev_b = t;
  std::vector<std::pair<i32, i32>> spans;
  for (i32 y = t; y < b; ++y) {
    spans.clear();
    i32 x = l;
    while (x < r) {
      if (!pred(x, y)) { ++x; continue; }
      const i32 run_l = x;
      while (x < r && pred(x, y)) ++x;
      spans.push_back(std::make_pair(run_l, x));
    }
    rg_emit_band(&out, y, y + 1, spans, &prev, &prev_b);
    if (out.size() > RG_MAX_RECTS) break;
  }
  return out;
}

// Scanline-rasterize one or more polygons under ALTERNATE (1) / WINDING (2)
// fill rules, pixel-centre sampling. `polys` holds (points, count) pairs of
// interleaved x,y. Returns false when the bounding box exceeds the area
// budget (caller fails by name).
bool rg_from_polygons(const std::vector<std::pair<const i32*, int>>& polys,
                      int mode, rg_rects* out) {
  out->clear();
  i32 l = 0, t = 0, r = 0, b = 0;
  bool any = false;
  for (const auto& poly : polys) {
    for (int i = 0; i < poly.second; ++i) {
      const i32 x = poly.first[i * 2], y = poly.first[i * 2 + 1];
      if (!any) { l = r = x; t = b = y; any = true; }
      if (x < l) l = x;
      if (x > r) r = x;
      if (y < t) t = y;
      if (y > b) b = y;
    }
  }
  if (!any) return true;  // empty region
  // Pixel centres can only be covered inside [l, r) x [t, b) widened by the
  // centre offset: a vertex at x=r covers centres up to r-0.5, i.e. pixel
  // r-1; a vertex at x=l covers pixel l when l is integral. The scan box
  // [l, r] x [t, b] (inclusive-exclusive r+1) is a safe superset and the
  // crossing math decides membership exactly.
  if (!rg_area_ok(l, t, r + 1, b + 1)) return false;
  struct crossing { double x; int delta; };
  std::vector<crossing> crossings;
  std::vector<std::pair<i32, i32>> prev;
  i32 prev_b = t;
  for (i32 y = t; y <= b; ++y) {
    const double yc = (double)y + 0.5;
    crossings.clear();
    for (const auto& poly : polys) {
      const i32* pts = poly.first;
      const int n = poly.second;
      for (int i = 0, j = n - 1; i < n; j = i++) {
        const double x1 = pts[j * 2], y1 = pts[j * 2 + 1];
        const double x2 = pts[i * 2], y2 = pts[i * 2 + 1];
        if (y1 == y2) continue;
        if (!((y1 <= yc && yc < y2) || (y2 <= yc && yc < y1))) continue;
        const double xint = x1 + (yc - y1) * (x2 - x1) / (y2 - y1);
        // Upward edge (toward smaller y) contributes +1 to the winding
        // number of intervals to its right, downward -1.
        crossings.push_back(crossing{xint, y2 < y1 ? 1 : -1});
      }
    }
    std::sort(crossings.begin(), crossings.end(),
              [](const crossing& a, const crossing& c) { return a.x < c.x; });
    std::vector<std::pair<i32, i32>> spans;
    int winding = 0;
    bool parity = false;
    for (size_t k = 0; k + 1 < crossings.size(); ++k) {
      winding += crossings[k].delta;
      parity = !parity;
      const bool inside = mode == 2 ? winding != 0 : parity;
      if (!inside) continue;
      // Pixel centres in [xa, xb): x in [ceil(xa-0.5), ceil(xb-0.5)).
      const i32 xl = (i32)ceil(crossings[k].x - 0.5);
      const i32 xr = (i32)ceil(crossings[k + 1].x - 0.5);
      if (xr > xl) spans.push_back(std::make_pair(xl, xr));
    }
    rg_emit_band(out, y, y + 1, rg_merge_spans(std::move(spans)), &prev,
                 &prev_b);
    if (out->size() > RG_MAX_RECTS) return false;
  }
  return true;
}

// ---- per-DC selection ----------------------------------------------------
// Real GDI keeps one current pen, brush, font, bitmap and palette per DC.
// The user32 DC record only carries a single "selected" slot, so a UI that
// selected a brush to fill a control erased the selected font and every later
// TextOut would measure with brush metrics. Keep the real per-type selection
// here and mirror the most recent one into the DC record for compatibility.
constexpr u32 STOCK_PEN_BLACK = 0x80000017u;
constexpr u32 STOCK_BRUSH_WHITE = 0x80000010u;
constexpr u32 STOCK_FONT_SYSTEM = 0x8000001Eu;

struct dc_selection {
  void* hdc;
  void* pen;
  void* brush;
  void* font;
  void* bitmap;
  void* palette;
  i32 cur_x, cur_y;    // current position (MoveToEx/LineTo)
  i32 vp_x, vp_y;      // viewport origin (SetViewportOrgEx), added to drawing
  i32 win_x, win_y;    // window origin (SetWindowOrgEx)
  i32 vp_ext_x, vp_ext_y;    // viewport extents (0 = default 1)
  i32 win_ext_x, win_ext_y;  // window extents (0 = default 1)
  i32 map_mode;        // SetMapMode (0 = default MM_TEXT)
  u32 rop2;            // SetROP2 (0 = default R2_COPYPEN)
  u32 layout;          // SetLayout flags
  u32 brush_color;     // SetDCBrushColor, for the DC_BRUSH stock object
  u32 pen_color;       // SetDCPenColor
  u32 mapper_flags;    // SetMapperFlags (0 = default, 1 = match aspect)
  i32 just_extra;      // SetTextJustification extra space
  i32 just_breaks;     // SetTextJustification break count
  u8 color_adj[24];    // COLORADJUSTMENT (caSize=24); zero = defaults
  bool used;
};
constexpr int GDI_MAX_DC_STATE = 32;
dc_selection g_sel[GDI_MAX_DC_STATE];
std::mutex g_sel_mu;

dc_selection* dc_sel(void* hdc, bool create) {
  if (!hdc) return nullptr;
  for (int i = 0; i < GDI_MAX_DC_STATE; ++i)
    if (g_sel[i].used && g_sel[i].hdc == hdc) return &g_sel[i];
  if (!create) return nullptr;
  for (int i = 0; i < GDI_MAX_DC_STATE; ++i) {
    if (!g_sel[i].used) {
      memset(&g_sel[i], 0, sizeof(g_sel[i]));
      g_sel[i].used = true;
      g_sel[i].hdc = hdc;
      g_sel[i].pen = (void*)(uintptr_t)STOCK_PEN_BLACK;
      g_sel[i].brush = (void*)(uintptr_t)STOCK_BRUSH_WHITE;
      g_sel[i].font = (void*)(uintptr_t)STOCK_FONT_SYSTEM;
      g_sel[i].palette = (void*)(uintptr_t)0x8000001Fu;  // DEFAULT_PALETTE
      // Real GDI hands a fresh memory DC a 1x1 monochrome bitmap, so
      // SelectObject(bitmap) has a non-NULL previous object.
      g_sel[i].bitmap = (void*)(uintptr_t)0x80000026u;
      g_sel[i].brush_color = 0x00FFFFFFu;
      g_sel[i].pen_color = 0x00000000u;
      return &g_sel[i];
    }
  }
  // Table full: recycle slot 0 with a named line rather than a wrong answer.
  log_line("gdi32: DC selection table full -> recycled slot 0");
  memset(&g_sel[0], 0, sizeof(g_sel[0]));
  g_sel[0].used = true;
  g_sel[0].hdc = hdc;
  g_sel[0].pen = (void*)(uintptr_t)STOCK_PEN_BLACK;
  g_sel[0].brush = (void*)(uintptr_t)STOCK_BRUSH_WHITE;
  g_sel[0].font = (void*)(uintptr_t)STOCK_FONT_SYSTEM;
  g_sel[0].palette = (void*)(uintptr_t)0x8000001Fu;  // DEFAULT_PALETTE
  g_sel[0].bitmap = (void*)(uintptr_t)0x80000026u;
  g_sel[0].brush_color = 0x00FFFFFFu;
  return &g_sel[0];
}

void dc_sel_forget(void* hdc) {
  for (int i = 0; i < GDI_MAX_DC_STATE; ++i)
    if (g_sel[i].used && g_sel[i].hdc == hdc) g_sel[i].used = false;
}

// Colour of an object handle (brush/pen), with the stock defaults.
u32 obj_color(void* hobj, u32 fallback) {
  const u32 h = (u32)(uintptr_t)hobj;
  switch (h) {
    case 0x80000010u: return 0x00FFFFFFu;  // WHITE_BRUSH / WHITE_PEN
    case 0x80000011u: return 0x00C0C0C0u;  // LTGRAY_BRUSH
    case 0x80000012u: return 0x00808080u;  // GRAY_BRUSH
    case 0x80000013u: return 0x00404040u;  // DKGRAY_BRUSH
    case 0x80000014u: return 0x00000000u;  // BLACK_BRUSH
    case 0x80000005u: return fallback;     // NULL_BRUSH: caller skips the fill
    case 0x80000006u: return 0x00FFFFFFu;  // WHITE_PEN
    case 0x80000017u: return 0x00000000u;  // BLACK_PEN
    default: break;
  }
  gdi_obj* o = obj_by_handle(h);
  return o ? o->color : fallback;
}


// ---- path recording ------------------------------------------------------
// BeginPath/EndPath record geometry instead of painting it; FillPath,
// StrokePath and SelectClipPath replay it. GDI also records the shape entry
// points (Rectangle/Ellipse/RoundRect/Polygon/Arc) into an open path, which is
// how applications build rounded and elliptical clip regions.
constexpr u8 PATH_START = 2;  // vertex begins a subpath (PT_MOVETO)
constexpr u8 PATH_CLOSE = 1;  // vertex closes its subpath (PT_CLOSEFIGURE)
constexpr int GDI_MAX_PATHS = 32;

struct path_vertex {
  i32 x, y;
  u8 flags;
};

struct path_rec {
  void* hdc;
  bool used;
  bool open;      // between BeginPath and EndPath
  bool closed;    // EndPath succeeded: the path is replayable
  int fill_mode;  // 1 = ALTERNATE (default), 2 = WINDING
  i32 cur_x, cur_y;
  std::vector<path_vertex> v;
};
path_rec g_paths[GDI_MAX_PATHS];
std::mutex g_path_mu;

path_rec* path_find(void* hdc, bool create) {
  if (!hdc) return nullptr;
  std::lock_guard<std::mutex> lk(g_path_mu);
  for (int i = 0; i < GDI_MAX_PATHS; ++i)
    if (g_paths[i].used && g_paths[i].hdc == hdc) return &g_paths[i];
  if (!create) return nullptr;
  int slot = -1;
  for (int i = 0; i < GDI_MAX_PATHS; ++i)
    if (!g_paths[i].used) { slot = i; break; }
  if (slot < 0) {
    log_line("gdi32: path table full -> recycled slot 0");
    slot = 0;
  }
  path_rec* p = &g_paths[slot];
  p->used = true;
  p->hdc = hdc;
  p->open = false;
  p->closed = false;
  p->fill_mode = 1;
  p->cur_x = 0;
  p->cur_y = 0;
  p->v.clear();
  return p;
}

bool path_recording(void* hdc) {
  path_rec* p = path_find(hdc, false);
  return p && p->open;
}

void path_start(path_rec* p, i32 x, i32 y) {
  if (!p || !p->open) return;
  path_vertex v;
  v.x = x;
  v.y = y;
  v.flags = PATH_START;
  p->v.push_back(v);
  p->cur_x = x;
  p->cur_y = y;
}

void path_to(path_rec* p, i32 x, i32 y) {
  if (!p || !p->open) return;
  if (p->v.empty()) {  // GDI starts an implicit subpath here
    path_start(p, x, y);
    return;
  }
  path_vertex v;
  v.x = x;
  v.y = y;
  v.flags = 0;
  p->v.push_back(v);
  p->cur_x = x;
  p->cur_y = y;
}

void path_close(path_rec* p) {
  if (!p || !p->open || p->v.empty()) return;
  p->v.back().flags |= PATH_CLOSE;
}

void path_record_rect(path_rec* p, i32 l, i32 t, i32 r, i32 b) {
  path_start(p, l, t);
  path_to(p, r, t);
  path_to(p, r, b);
  path_to(p, l, b);
  path_close(p);
}

// Ellipses are recorded as flattened polygons: the raster surface has no
// curve machinery, and filling/stroking the flattened outline is what the
// pixels would look like anyway at these sizes.
void path_record_ellipse(path_rec* p, i32 l, i32 t, i32 r, i32 b) {
  const float cx = ((float)l + (float)r) / 2.0f;
  const float cy = ((float)t + (float)b) / 2.0f;
  const float rx = ((float)r - (float)l) / 2.0f;
  const float ry = ((float)b - (float)t) / 2.0f;
  if (rx <= 0.0f || ry <= 0.0f) return;
  const float rad = rx > ry ? rx : ry;
  int steps = (int)(rad * 2.0f) + 16;
  if (steps < 16) steps = 16;
  if (steps > 720) steps = 720;
  for (int i = 0; i <= steps; ++i) {
    const float ang = 6.28318530718f * (float)i / (float)steps;
    const i32 x = (i32)(cx + rx * cosf(ang));
    const i32 y = (i32)(cy + ry * sinf(ang));
    if (i == 0) path_start(p, x, y);
    else path_to(p, x, y);
  }
  path_close(p);
}

// mode 0 = arc, 1 = pie (through the centre), 2 = chord.
void path_record_arc(path_rec* p, i32 l, i32 t, i32 r, i32 b, i32 sx, i32 sy,
                     i32 ex, i32 ey, int mode) {
  const float cx = ((float)l + (float)r) / 2.0f;
  const float cy = ((float)t + (float)b) / 2.0f;
  const float rx = ((float)r - (float)l) / 2.0f;
  const float ry = ((float)b - (float)t) / 2.0f;
  if (rx <= 0.0f || ry <= 0.0f) return;
  constexpr float kPi = 3.14159265358979f;
  const float a0 = atan2f(((float)sy - cy) / ry, ((float)sx - cx) / rx);
  const float a1 = atan2f(((float)ey - cy) / ry, ((float)ex - cx) / rx);
  float sweep = a1 - a0;
  while (sweep <= 0.0f) sweep += 2.0f * kPi;
  const int steps = (int)((rx > ry ? rx : ry) * 4.0f) + 8;
  for (int i = 0; i <= steps; ++i) {
    const float ang = a0 + sweep * (float)i / (float)steps;
    const i32 x = (i32)(cx + rx * cosf(ang));
    const i32 y = (i32)(cy + ry * sinf(ang));
    if (i == 0) path_start(p, x, y);
    else path_to(p, x, y);
  }
  if (mode == 1) {
    path_to(p, (i32)cx, (i32)cy);
    path_close(p);
  } else if (mode == 2) {
    path_close(p);
  }
}

// Flat sides plus four elliptical corner arcs (ew x eh corner ellipse).
void path_record_round_rect(path_rec* p, i32 l, i32 t, i32 r, i32 b, i32 ew,
                            i32 eh) {
  if (r < l) { const i32 tmp = l; l = r; r = tmp; }
  if (b < t) { const i32 tmp = t; t = b; b = tmp; }
  const float rx = (float)(ew > 0 ? ew : 1) / 2.0f;
  const float ry = (float)(eh > 0 ? eh : 1) / 2.0f;
  if (rx * 2.0f > (float)(r - l)) return;  // degenerate: keep the caller's pixels
  if (ry * 2.0f > (float)(b - t)) return;
  constexpr float kPi = 3.14159265358979f;
  auto corner = [&](float ccx, float ccy, float a0, float a1, bool first) {
    const int steps = 12;
    for (int i = 0; i <= steps; ++i) {
      const float ang = a0 + (a1 - a0) * (float)i / (float)steps;
      const i32 x = (i32)(ccx + rx * cosf(ang));
      const i32 y = (i32)(ccy + ry * sinf(ang));
      if (first && i == 0) path_start(p, x, y);
      else path_to(p, x, y);
    }
  };
  const float crx = (float)r - rx, clx = (float)l + rx;
  const float cby = (float)b - ry, cty = (float)t + ry;
  corner(crx, cty, -kPi / 2.0f, 0.0f, true);   // top-right
  corner(crx, cby, 0.0f, kPi / 2.0f, false);   // bottom-right
  corner(clx, cby, kPi / 2.0f, kPi, false);    // bottom-left
  corner(clx, cty, kPi, kPi * 1.5f, false);    // top-left
  path_close(p);
}
// ---- metafiles: real WMF/EMF recording + playback -------------------------
// The old bridge named-failed every metafile entry point ("no metafile
// recording on console"). Metafiles are pure record streams, so they are
// fully implementable offline: a metafile DC records the drawing/state
// calls made on it into standard WMF (16-bit) or EMF records, Close*
// returns a handle to the byte stream, and Play* replays the records
// through the same GDI entry points a guest would call, so pixels land on
// the target DC's raster. Records outside the implemented set are skipped
// only where Windows semantics allow (comments, palette realization on an
// RGB surface); anything else is counted, logged by type, and makes the
// playback return FALSE instead of claiming a complete picture.
struct mf_obj {
  bool used = false;
  bool enh = false;
  std::vector<u8> bytes;
  std::string desc;
  i32 bounds[4] = {0, 0, 0, 0};  // EMF rclBounds / WMF placeable bbox
  bool has_bounds = false;
  i32 frame[4] = {0, 0, 0, 0};   // EMF rclFrame (0.01 mm)
  bool has_frame = false;
};
constexpr int MF_MAX_OBJS = 64;
constexpr u32 MF_HANDLE_TAG = 0x674D0000u;  // 'gM'
mf_obj g_mf_objs[MF_MAX_OBJS];
std::mutex g_mf_mu;

mf_obj* mf_by_handle(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  if ((v & 0xFFFF0000u) != MF_HANDLE_TAG) return nullptr;
  const u32 idx = v & 0xFFFFu;
  if (idx == 0 || idx > MF_MAX_OBJS) return nullptr;
  std::lock_guard<std::mutex> lk(g_mf_mu);
  mf_obj* o = &g_mf_objs[idx - 1];
  return o->used ? o : nullptr;
}

void* mf_store(std::vector<u8> bytes, bool enh, const std::string& desc,
               const i32* bounds, const i32* frame) {
  std::lock_guard<std::mutex> lk(g_mf_mu);
  for (int i = 0; i < MF_MAX_OBJS; ++i) {
    if (g_mf_objs[i].used) continue;
    mf_obj& o = g_mf_objs[i];
    o = mf_obj();
    o.used = true;
    o.enh = enh;
    o.bytes = std::move(bytes);
    o.desc = desc;
    if (bounds) {
      memcpy(o.bounds, bounds, sizeof(o.bounds));
      o.has_bounds = true;
    }
    if (frame) {
      memcpy(o.frame, frame, sizeof(o.frame));
      o.has_frame = true;
    }
    return (void*)(uintptr_t)(MF_HANDLE_TAG | (u32)(i + 1));
  }
  log_line("gdi32: metafile table full -> NULL");
  return nullptr;
}

// Little-endian field readers (records are unaligned byte streams).
u16 mf_rd16(const u8* p) { return (u16)(p[0] | (p[1] << 8)); }
i16 mf_rdi16(const u8* p) { return (i16)mf_rd16(p); }
u32 mf_rd32(const u8* p) {
  return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
i32 mf_rdi32(const u8* p) { return (i32)mf_rd32(p); }

struct mf_buf {
  std::vector<u8> b;
  void u16v(u32 v) { b.push_back((u8)v); b.push_back((u8)(v >> 8)); }
  void i16v(i32 v) { u16v((u32)(u16)v); }
  void u32v(u32 v) {
    b.push_back((u8)v); b.push_back((u8)(v >> 8));
    b.push_back((u8)(v >> 16)); b.push_back((u8)(v >> 24));
  }
  void i32v(i32 v) { u32v((u32)v); }
  void f32v(float f) { u32 v; memcpy(&v, &f, 4); u32v(v); }
  void bytes(const void* p, size_t n) {
    const u8* q = (const u8*)p;
    b.insert(b.end(), q, q + n);
  }
  void pad4() { while (b.size() & 3) b.push_back(0); }
  void rect(const i32 r[4]) { for (int i = 0; i < 4; ++i) i32v(r[i]); }
};

// Validate a WMF byte stream (optional placeable header). On success
// reports record count, largest record (words) and object-table size.
bool mf_validate_wmf(const std::vector<u8>& b, int* n_records,
                     int* max_record_words, int* n_objects,
                     i32* placeable_bbox) {
  size_t off = 0;
  if (placeable_bbox) placeable_bbox[0] = placeable_bbox[2] = 0;
  if (b.size() >= 22 && mf_rd32(b.data()) == 0x9AC6CDD7u) {
    if (placeable_bbox) {
      placeable_bbox[0] = mf_rdi16(b.data() + 6);
      placeable_bbox[1] = mf_rdi16(b.data() + 8);
      placeable_bbox[2] = mf_rdi16(b.data() + 10);
      placeable_bbox[3] = mf_rdi16(b.data() + 12);
    }
    off = 22;
  }
  if (b.size() < off + 18) return false;
  const u8* h = b.data() + off;
  const u16 type = mf_rd16(h);
  const u16 hdr_words = mf_rd16(h + 2);
  if (type != 1 && type != 2) return false;  // memory / disk metafile
  if (hdr_words < 9 || b.size() < off + (size_t)hdr_words * 2) return false;
  if (n_objects) *n_objects = mf_rd16(h + 10);
  size_t pos = off + (size_t)hdr_words * 2;
  int records = 0, max_words = 0;
  bool saw_eof = false;
  while (pos + 6 <= b.size()) {
    const u32 words = mf_rd32(b.data() + pos);
    const u16 fn = mf_rd16(b.data() + pos + 4);
    if (words < 3 || pos + (size_t)words * 2 > b.size()) return false;
    if ((int)words > max_words) max_words = (int)words;
    ++records;
    pos += (size_t)words * 2;
    if (fn == 0) { saw_eof = true; break; }  // META_EOF
  }
  if (!saw_eof) return false;
  if (n_records) *n_records = records;
  if (max_record_words) *max_record_words = max_words;
  return true;
}

// Validate an EMF byte stream: ENHMETAHEADER signature, record walk to EOF.
bool mf_validate_emf(const std::vector<u8>& b, int* n_records,
                     int* n_handles, i32* bounds, i32* frame) {
  if (b.size() < 88) return false;
  const u8* h = b.data();
  if (mf_rd32(h) != 1) return false;                 // EMR_HEADER
  const u32 hdr_size = mf_rd32(h + 4);
  if (hdr_size < 88 || hdr_size > b.size()) return false;
  if (mf_rd32(h + 40) != 0x464D4520u) return false;  // " EMF" signature
  if (bounds) for (int i = 0; i < 4; ++i) bounds[i] = mf_rdi32(h + 8 + i * 4);
  if (frame) for (int i = 0; i < 4; ++i) frame[i] = mf_rdi32(h + 24 + i * 4);
  if (n_handles) *n_handles = (int)mf_rd32(h + 52);
  size_t pos = 0;
  int records = 0;
  bool saw_eof = false;
  while (pos + 8 <= b.size()) {
    const u32 type = mf_rd32(b.data() + pos);
    const u32 size = mf_rd32(b.data() + pos + 4);
    if (size < 8 || (size & 3) || pos + size > b.size()) return false;
    ++records;
    pos += size;
    if (type == 14) { saw_eof = true; break; }  // EMR_EOF
  }
  if (!saw_eof) return false;
  if (n_records) *n_records = records;
  return true;
}

// One in-progress recording, bound to its metafile DC.
struct mf_rec_state {
  void* hdc = nullptr;
  bool enh = false;
  std::vector<u8> recs;      // records after the header (header built at close)
  int n_records = 0;
  int max_record_words = 0;  // WMF header field
  int next_obj = 0;          // next fresh object-table index
  std::vector<int> free_obj; // freed indices, reused lowest-first
  std::vector<std::pair<void*, int>> obj_index;  // guest handle -> table index
  bool incomplete = false;   // something could not be recorded faithfully
  std::vector<u16> filename_w;  // guest path to write at close (empty = memory)
  std::vector<u16> desc_w;      // EMF description (app\0title\0, wide)
  i32 bounds[4] = {0, 0, 0, 0};
  bool has_bounds = false;
  i32 frame[4] = {0, 0, 0, 0};
  bool has_frame = false;
};
constexpr int MF_MAX_RECS = 16;
mf_rec_state* g_mf_recs[MF_MAX_RECS];
std::mutex g_mf_rec_mu;

mf_rec_state* mf_rec_find(void* hdc) {
  if (!hdc) return nullptr;
  std::lock_guard<std::mutex> lk(g_mf_rec_mu);
  for (int i = 0; i < MF_MAX_RECS; ++i)
    if (g_mf_recs[i] && g_mf_recs[i]->hdc == hdc) return g_mf_recs[i];
  return nullptr;
}
bool mf_recording(void* hdc) { return mf_rec_find(hdc) != nullptr; }

void mf_bounds_add(mf_rec_state* st, i32 l, i32 t, i32 r, i32 b) {
  if (!st->has_bounds) {
    st->bounds[0] = l; st->bounds[1] = t; st->bounds[2] = r; st->bounds[3] = b;
    st->has_bounds = true;
    return;
  }
  if (l < st->bounds[0]) st->bounds[0] = l;
  if (t < st->bounds[1]) st->bounds[1] = t;
  if (r > st->bounds[2]) st->bounds[2] = r;
  if (b > st->bounds[3]) st->bounds[3] = b;
}

void mf_mark_incomplete(mf_rec_state* st, const char* what) {
  if (!st->incomplete) {
    char line[192];
    snprintf(line, sizeof(line),
             "gdi32: metafile recording incomplete: %s (named; the closed "
             "metafile will not contain it)",
             what);
    log_line(line);
  }
  st->incomplete = true;
}

// Append one EMF record (type + payload, padded to 4 bytes).
void mf_emf_rec(mf_rec_state* st, u32 type, const mf_buf& payload) {
  mf_buf rec;
  rec.u32v(type);
  rec.u32v(0);  // size, patched below
  rec.bytes(payload.b.data(), payload.b.size());
  rec.pad4();
  const u32 size = (u32)rec.b.size();
  memcpy(rec.b.data() + 4, &size, 4);
  st->recs.insert(st->recs.end(), rec.b.begin(), rec.b.end());
  ++st->n_records;
}
// Append one WMF record (size in words + function + params).
void mf_wmf_rec(mf_rec_state* st, u16 fn, const mf_buf& params) {
  mf_buf rec;
  rec.u32v(0);  // size in words, patched below
  rec.u16v(fn);
  rec.bytes(params.b.data(), params.b.size());
  if (rec.b.size() & 1) rec.b.push_back(0);
  const u32 words = (u32)(rec.b.size() / 2);
  memcpy(rec.b.data(), &words, 4);
  if ((int)words > st->max_record_words) st->max_record_words = (int)words;
  st->recs.insert(st->recs.end(), rec.b.begin(), rec.b.end());
  ++st->n_records;
}

bool mf_fits_i16(i32 v) { return v >= -32768 && v <= 32767; }

// Stock-object ordinal for our stock handles, or -1 when not stock.
int mf_stock_ordinal(void* hobj) {
  const u32 h = (u32)(uintptr_t)hobj;
  if (h == 0x80000005u) return 5;   // NULL_BRUSH
  if (h == 0x80000006u) return 6;   // WHITE_PEN
  if (h == 0x80000008u) return 8;   // NULL_PEN
  if (h >= 0x80000010u && h <= 0x80000023u) return (int)(h - 0x80000010u);
  return -1;
}

int mf_alloc_obj_index(mf_rec_state* st) {
  if (!st->free_obj.empty()) {
    std::sort(st->free_obj.begin(), st->free_obj.end());
    const int idx = st->free_obj[0];
    st->free_obj.erase(st->free_obj.begin());
    return idx;
  }
  return st->next_obj++;
}

// Emit the CREATE* record describing a guest pen/brush/font and return its
// object-table index (cached per guest handle). -1 when the object cannot
// be represented in a metafile (bitmap/palette/region handled elsewhere).
int mf_describe_object(mf_rec_state* st, void* hobj) {
  for (const auto& e : st->obj_index)
    if (e.first == hobj) return e.second;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hobj);
  if (!o) return -1;
  const int idx = mf_alloc_obj_index(st);
  mf_buf p;
  if (o->type == TRT_GDI_OBJ_PEN) {
    if (st->enh) {
      p.u32v((u32)idx);                 // ihPen
      p.u32v(o->pen_style & 0xFFu);     // LOGPEN style
      p.i32v(o->pen_width); p.i32v(0);  // width point
      p.u32v(o->color);
      mf_emf_rec(st, 38, p);            // EMR_CREATEPEN
    } else {
      p.u16v(o->pen_style & 0xFFu);
      p.i16v(o->pen_width); p.i16v(0);
      p.u32v(o->color);
      mf_wmf_rec(st, 0x02FA, p);        // META_CREATEPENINDIRECT
    }
  } else if (o->type == TRT_GDI_OBJ_BRUSH) {
    const bool hatch = o->size == 1;    // CreateHatchBrush marker
    if (st->enh) {
      p.u32v((u32)idx);                 // ihBrush
      p.u32v(hatch ? 2u : 0u);          // BS_HATCHED / BS_SOLID
      p.u32v(o->color);
      p.u32v(hatch ? o->data[0] : 0u);
      mf_emf_rec(st, 39, p);            // EMR_CREATEBRUSHINDIRECT
    } else {
      p.u16v(hatch ? 2u : 0u);
      p.u32v(o->color);
      p.u16v(hatch ? o->data[0] : 0u);
      mf_wmf_rec(st, 0x02FC, p);        // META_CREATEBRUSHINDIRECT
    }
  } else if (o->type == TRT_GDI_OBJ_FONT) {
    if (st->enh) {
      p.u32v((u32)idx);                 // ihFont
      p.bytes(o->data, LF_BYTES);       // LOGFONTW
      mf_emf_rec(st, 82, p);            // EMR_EXTCREATEFONTINDIRECTW
    } else {
      // LOGFONT16: 5 x i16, 8 x u8, face name 32 bytes.
      const i32* lf = (const i32*)o->data;
      for (int i = 0; i < 5; ++i) p.i16v(lf[i]);
      p.bytes(o->data + 20, 8);
      char face[32] = {};
      const u16* wide = (const u16*)(o->data + 28);
      for (int i = 0; i < 31 && wide[i]; ++i)
        face[i] = wide[i] < 128 ? (char)wide[i] : '?';
      p.bytes(face, 32);
      mf_wmf_rec(st, 0x02FB, p);        // META_CREATEFONTINDIRECT
    }
  } else {
    st->free_obj.push_back(idx);
    return -1;
  }
  st->obj_index.push_back(std::make_pair(hobj, idx));
  return idx;
}

// RGNDATA bytes (header + rects) for EMF region records.
mf_buf mf_rgndata(const rg_rects& rects) {
  mf_buf p;
  i32 l = 0, t = 0, r = 0, b = 0;
  bool first = true;
  for (const rg_rect& q : rects) {
    if (first) { l = q.l; t = q.t; r = q.r; b = q.b; first = false; }
    if (q.l < l) l = q.l;
    if (q.t < t) t = q.t;
    if (q.r > r) r = q.r;
    if (q.b > b) b = q.b;
  }
  p.u32v(32);                            // dwSize
  p.u32v(1);                             // RDH_RECTANGLES
  p.u32v((u32)rects.size());             // nCount
  p.u32v((u32)rects.size() * 16u);       // nRgnSize
  p.i32v(l); p.i32v(t); p.i32v(r); p.i32v(b);
  for (const rg_rect& q : rects) {
    p.i32v(q.l); p.i32v(q.t); p.i32v(q.r); p.i32v(q.b);
  }
  return p;
}

// WMF CREATEREGION object record for a rect set; returns table index.
// Region object: nextInChain, ObjectType=6, ObjectCount, RegionSize,
// ScanCount, maxScan, bounding rect, then scans {count, top, bottom,
// x-pairs...} where count is the number of x coordinates in the scan.
int mf_wmf_region_object(mf_rec_state* st, const rg_rects& rects) {
  for (const rg_rect& q : rects) {
    if (!mf_fits_i16(q.l) || !mf_fits_i16(q.t) || !mf_fits_i16(q.r) ||
        !mf_fits_i16(q.b)) {
      mf_mark_incomplete(st, "region coordinates exceed WMF 16-bit range");
      return -1;
    }
  }
  // Group rects into scans by (top, bottom).
  struct scan { i32 t, b; std::vector<std::pair<i32, i32>> spans; };
  std::vector<scan> scans;
  i32 bl = 0, bt = 0, br = 0, bb = 0;
  bool first = true;
  int max_scan = 0;
  for (const rg_rect& q : rects) {
    if (first) { bl = q.l; bt = q.t; br = q.r; bb = q.b; first = false; }
    if (q.l < bl) bl = q.l;
    if (q.t < bt) bt = q.t;
    if (q.r > br) br = q.r;
    if (q.b > bb) bb = q.b;
    if (scans.empty() || scans.back().t != q.t || scans.back().b != q.b)
      scans.push_back(scan{q.t, q.b, {}});
    scans.back().spans.push_back(std::make_pair(q.l, q.r));
    const int pts = (int)scans.back().spans.size() * 2;
    if (pts > max_scan) max_scan = pts;
  }
  mf_buf p;
  p.u16v(0);                             // nextInChain (ignored)
  p.u16v(6);                             // ObjectType = region
  p.u32v(0);                             // ObjectCount (ignored)
  mf_buf body;
  body.i16v((i32)scans.size());          // ScanCount (RegionSize patched in)
  body.i16v(max_scan);
  body.i16v(bl); body.i16v(bt); body.i16v(br); body.i16v(bb);
  for (const scan& sc : scans) {
    body.u16v((u32)sc.spans.size() * 2); // x-coordinate count
    body.i16v(sc.t);
    body.i16v(sc.b);
    for (const auto& s : sc.spans) { body.i16v(s.first); body.i16v(s.second); }
  }
  p.i16v((i32)(2 + body.b.size()));      // RegionSize
  p.bytes(body.b.data(), body.b.size());
  const int idx = mf_alloc_obj_index(st);
  mf_wmf_rec(st, 0x06FF, p);             // META_CREATEREGION
  return idx;
}


// ---- recording hooks (called by the drawing/state entry points) ----------
// Every hook is a no-op unless the DC is a metafile DC. Hooks run after the
// call's own validation, with the call's logical coordinates.

bool mf_rec_select(void* hdc, void* hobj) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return true;
  const int stock = mf_stock_ordinal(hobj);
  mf_buf p;
  if (stock >= 0) {
    if (st->enh) {
      p.u32v(0x80000000u | (u32)stock);
      mf_emf_rec(st, 37, p);             // EMR_SELECTOBJECT (stock)
    } else {
      p.u16v(0x8000u | (u32)stock);
      mf_wmf_rec(st, 0x012D, p);         // META_SELECTOBJECT (stock)
    }
    return true;
  }
  const int idx = mf_describe_object(st, hobj);
  if (idx < 0) {
    mf_mark_incomplete(st, "selected object type not representable in a "
                           "metafile (bitmap/palette)");
    return false;
  }
  if (st->enh) {
    p.u32v((u32)idx);
    mf_emf_rec(st, 37, p);
  } else {
    p.u16v((u32)idx);
    mf_wmf_rec(st, 0x012D, p);
  }
  return true;
}

void mf_rec_delete_object(void* hobj) {
  std::lock_guard<std::mutex> lk(g_mf_rec_mu);
  for (int i = 0; i < MF_MAX_RECS; ++i) {
    mf_rec_state* st = g_mf_recs[i];
    if (!st) continue;
    for (size_t k = 0; k < st->obj_index.size(); ++k) {
      if (st->obj_index[k].first != hobj) continue;
      const int idx = st->obj_index[k].second;
      st->obj_index.erase(st->obj_index.begin() + (long)k);
      mf_buf p;
      if (st->enh) {
        p.u32v((u32)idx);
        mf_emf_rec(st, 40, p);           // EMR_DELETEOBJECT
      } else {
        p.u16v((u32)idx);
        mf_wmf_rec(st, 0x01F0, p);       // META_DELETEOBJECT
      }
      st->free_obj.push_back(idx);
      break;
    }
  }
}

// kind: 0 rectangle, 1 ellipse, 2 roundrect (a=w, b=h),
//       3 arc, 4 pie, 5 chord (a..d = start/end points)
void mf_rec_shape(void* hdc, int kind, i32 l, i32 t, i32 r, i32 b, i32 a,
                  i32 bb, i32 c, i32 d) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_bounds_add(st, l, t, r, b);
  mf_buf p;
  if (st->enh) {
    const i32 bounds[4] = {l, t, r - 1, b - 1};  // EMF bounds are inclusive
    p.rect(bounds);
    u32 type = 43;                                // EMR_RECTANGLE
    if (kind == 1) type = 42;                     // EMR_ELLIPSE
    if (kind == 2) { type = 44; p.i32v(a); p.i32v(bb); }  // ROUNDRECT + corner
    if (kind >= 3) {
      type = kind == 3 ? 45 : kind == 4 ? 47 : 46;  // ARC/PIE/CHORD
      p.i32v(a); p.i32v(bb); p.i32v(c); p.i32v(d);
    }
    mf_emf_rec(st, type, p);
    return;
  }
  if (!mf_fits_i16(l) || !mf_fits_i16(t) || !mf_fits_i16(r) ||
      !mf_fits_i16(b) || !mf_fits_i16(a) || !mf_fits_i16(bb) ||
      !mf_fits_i16(c) || !mf_fits_i16(d)) {
    mf_mark_incomplete(st, "shape coordinates exceed WMF 16-bit range");
    return;
  }
  if (kind == 0) {
    p.i16v(b); p.i16v(r); p.i16v(t); p.i16v(l);
    mf_wmf_rec(st, 0x041B, p);           // META_RECTANGLE
  } else if (kind == 1) {
    p.i16v(b); p.i16v(r); p.i16v(t); p.i16v(l);
    mf_wmf_rec(st, 0x0418, p);           // META_ELLIPSE
  } else if (kind == 2) {
    p.i16v(bb); p.i16v(a); p.i16v(b); p.i16v(r); p.i16v(t); p.i16v(l);
    mf_wmf_rec(st, 0x061C, p);           // META_ROUNDRECT
  } else {
    p.i16v(d); p.i16v(c); p.i16v(bb); p.i16v(a);
    p.i16v(b); p.i16v(r); p.i16v(t); p.i16v(l);
    mf_wmf_rec(st, kind == 3 ? 0x0817 : kind == 4 ? 0x081A : 0x0830, p);
  }
}

void mf_rec_move_line(void* hdc, bool move, i32 x, i32 y) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_bounds_add(st, x, y, x + 1, y + 1);
  mf_buf p;
  if (st->enh) {
    p.i32v(x); p.i32v(y);
    mf_emf_rec(st, move ? 27 : 54, p);   // EMR_MOVETOEX / EMR_LINETO
    return;
  }
  if (!mf_fits_i16(x) || !mf_fits_i16(y)) {
    mf_mark_incomplete(st, "line coordinates exceed WMF 16-bit range");
    return;
  }
  p.i16v(y); p.i16v(x);
  mf_wmf_rec(st, move ? 0x0214 : 0x0213, p);
}

// kind: 0 polygon, 1 polyline, 2 polybezier, 3 polylineto, 4 polybezierto
void mf_rec_poly(void* hdc, const i32* pts, int n, int kind) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st || !pts || n <= 0) return;
  i32 l = pts[0], t = pts[1], r = pts[0], b = pts[1];
  for (int i = 0; i < n; ++i) {
    if (pts[i * 2] < l) l = pts[i * 2];
    if (pts[i * 2] > r) r = pts[i * 2];
    if (pts[i * 2 + 1] < t) t = pts[i * 2 + 1];
    if (pts[i * 2 + 1] > b) b = pts[i * 2 + 1];
  }
  mf_bounds_add(st, l, t, r + 1, b + 1);
  mf_buf p;
  if (st->enh) {
    const i32 bounds[4] = {l, t, r, b};
    p.rect(bounds);
    p.u32v((u32)n);
    for (int i = 0; i < n; ++i) { p.i32v(pts[i * 2]); p.i32v(pts[i * 2 + 1]); }
    static const u32 k_types[5] = {3, 4, 2, 6, 5};
    mf_emf_rec(st, k_types[kind], p);
    return;
  }
  if (n > 32767 || !mf_fits_i16(l) || !mf_fits_i16(t) || !mf_fits_i16(r) ||
      !mf_fits_i16(b)) {
    mf_mark_incomplete(st, "polygon exceeds WMF 16-bit range");
    return;
  }
  if (kind == 2 || kind == 4) {
    mf_mark_incomplete(st, "bezier has no WMF record");
    return;
  }
  if (kind == 3) {  // PolylineTo records as LineTo segments in WMF
    for (int i = 0; i < n; ++i) {
      mf_buf lp;
      lp.i16v(pts[i * 2 + 1]); lp.i16v(pts[i * 2]);
      mf_wmf_rec(st, 0x0213, lp);        // META_LINETO
    }
    return;
  }
  p.u16v((u32)n);
  for (int i = 0; i < n; ++i) { p.i16v(pts[i * 2]); p.i16v(pts[i * 2 + 1]); }
  mf_wmf_rec(st, kind == 0 ? 0x0324 : 0x0325, p);
}

void mf_rec_text(void* hdc, i32 x, i32 y, const u16* s, int n, u32 options,
                 const i32* rect, const i32* dx) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st || !s || n < 0) return;
  mf_bounds_add(st, x, y, x + n * 8, y + 16);
  mf_buf p;
  if (st->enh) {
    const i32 bounds[4] = {x, y, x + n * 8, y + 16};
    p.rect(bounds);
    p.u32v(1);                           // iGraphicsMode = GM_COMPATIBLE
    p.f32v(1.0f); p.f32v(1.0f);          // exScale / eyScale
    const u32 text_off = 8 + 16 + 12;    // EMRTEXT offset in record
    const u32 str_off = text_off + 40;
    p.i32v(x); p.i32v(y);                // ptlReference
    p.u32v((u32)n);                      // nChars
    p.u32v(str_off);                     // offString
    p.u32v(options);                     // fOptions
    if (rect) p.rect(rect);
    else { const i32 z[4] = {0, 0, 0, 0}; p.rect(z); }
    const u32 dx_off = dx ? str_off + ((u32)n * 2 + 3) / 4 * 4 : 0;
    p.u32v(dx_off);                      // offDx
    p.bytes(s, (size_t)n * 2);
    p.pad4();
    if (dx) for (int i = 0; i < n; ++i) p.i32v(dx[i]);
    mf_emf_rec(st, 84, p);               // EMR_EXTTEXTOUTW
    return;
  }
  if (!mf_fits_i16(x) || !mf_fits_i16(y) || n > 32767) {
    mf_mark_incomplete(st, "text exceeds WMF 16-bit range");
    return;
  }
  bool lossy = false;
  p.i16v(y); p.i16v(x);
  p.i16v(n);
  p.u16v(options & 0xFFFFu);
  if (options & 0x0006u) {               // ETO_OPAQUE | ETO_CLIPPED: rect
    if (rect) for (int i = 0; i < 4; ++i) p.i16v(rect[i]);
    else for (int i = 0; i < 4; ++i) p.i16v(0);
  }
  for (int i = 0; i < n; ++i) {
    if (s[i] > 255) lossy = true;
    p.b.push_back(s[i] < 256 ? (u8)s[i] : (u8)'?');
  }
  if (n & 1) p.b.push_back(0);
  if (dx) for (int i = 0; i < n; ++i) p.i16v(dx[i]);
  mf_wmf_rec(st, 0x0A32, p);             // META_EXTTEXTOUT
  if (lossy)
    mf_mark_incomplete(st, "wide text narrowed to WMF ANSI with '?' "
                           "substitutions");
}

// Scalar DC state. kind selects the record; v = value / colour / level,
// (x, y) for origin/extent/offset records.
void mf_rec_state_op(void* hdc, int kind, i32 v, i32 x, i32 y) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_buf p;
  if (st->enh) {
    switch (kind) {
      case 0: p.u32v((u32)v); mf_emf_rec(st, 25, p); return;  // SETBKCOLOR
      case 1: p.u32v((u32)v); mf_emf_rec(st, 24, p); return;  // SETTEXTCOLOR
      case 2: p.u32v((u32)v); mf_emf_rec(st, 18, p); return;  // SETBKMODE
      case 3: p.u32v((u32)v); mf_emf_rec(st, 22, p); return;  // SETTEXTALIGN
      case 4: p.u32v((u32)v); mf_emf_rec(st, 19, p); return;  // SETPOLYFILLMODE
      case 5: p.u32v((u32)v); mf_emf_rec(st, 20, p); return;  // SETROP2
      case 6: p.u32v((u32)v); mf_emf_rec(st, 17, p); return;  // SETMAPMODE
      case 7: mf_emf_rec(st, 33, p); return;                   // SAVEDC
      case 8: p.i32v(v); mf_emf_rec(st, 34, p); return;        // RESTOREDC
      case 9: p.i32v(x); p.i32v(y); mf_emf_rec(st, 12, p); return;  // SETWINDOWORGEX
      case 10: p.i32v(x); p.i32v(y); mf_emf_rec(st, 9, p); return;  // SETWINDOWEXTEX
      case 11: p.i32v(x); p.i32v(y); mf_emf_rec(st, 11, p); return; // SETVIEWPORTORGEX
      case 12: p.i32v(x); p.i32v(y); mf_emf_rec(st, 10, p); return; // SETVIEWPORTEXTEX
      case 13: p.u32v((u32)v); mf_emf_rec(st, 21, p); return;  // SETSTRETCHBLTMODE
      default: return;
    }
  }
  auto w16 = [&](u16 fn) { p.i16v(v); mf_wmf_rec(st, fn, p); };
  auto wcolor = [&](u16 fn) { p.u32v((u32)v); mf_wmf_rec(st, fn, p); };
  auto wpoint = [&](u16 fn) {
    if (!mf_fits_i16(x) || !mf_fits_i16(y)) {
      mf_mark_incomplete(st, "origin/extent exceeds WMF 16-bit range");
      return;
    }
    p.i16v(y); p.i16v(x); mf_wmf_rec(st, fn, p);
  };
  switch (kind) {
    case 0: wcolor(0x0201); return;      // META_SETBKCOLOR
    case 1: wcolor(0x0209); return;      // META_SETTEXTCOLOR
    case 2: w16(0x0102); return;         // META_SETBKMODE
    case 3: w16(0x012E); return;         // META_SETTEXTALIGN
    case 4: w16(0x0106); return;         // META_SETPOLYFILLMODE
    case 5: w16(0x0104); return;         // META_SETROP2
    case 6: w16(0x0103); return;         // META_SETMAPMODE
    case 7: mf_wmf_rec(st, 0x001E, p); return;  // META_SAVEDC
    case 8: w16(0x0127); return;         // META_RESTOREDC
    case 9: wpoint(0x020B); return;      // META_SETWINDOWORG
    case 10: wpoint(0x020C); return;     // META_SETWINDOWEXT
    case 11: wpoint(0x020D); return;     // META_SETVIEWPORTORG
    case 12: wpoint(0x020E); return;     // META_SETVIEWPORTEXT
    case 13: w16(0x0107); return;        // META_SETSTRETCHBLTMODE
    default: return;
  }
}

void mf_rec_clip_rect(void* hdc, bool intersect, i32 l, i32 t, i32 r, i32 b) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_buf p;
  if (st->enh) {
    const i32 rect[4] = {l, t, r, b};
    p.rect(rect);
    mf_emf_rec(st, intersect ? 30 : 29, p);
    return;
  }
  if (!mf_fits_i16(l) || !mf_fits_i16(t) || !mf_fits_i16(r) ||
      !mf_fits_i16(b)) {
    mf_mark_incomplete(st, "clip rect exceeds WMF 16-bit range");
    return;
  }
  p.i16v(b); p.i16v(r); p.i16v(t); p.i16v(l);
  mf_wmf_rec(st, intersect ? 0x0416 : 0x0415, p);
}

// Clip selection by region rect set (nullptr = NULL region, mode RGN_*).
void mf_rec_clip(void* hdc, const rg_rects* rects, int mode) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_buf p;
  if (st->enh) {
    if (!rects) {
      p.u32v(0);                         // cbRgnData
      p.u32v(5);                         // RGN_COPY
    } else {
      mf_buf data = mf_rgndata(*rects);
      p.u32v((u32)data.b.size());
      p.u32v((u32)mode);
      p.bytes(data.b.data(), data.b.size());
    }
    mf_emf_rec(st, 75, p);               // EMR_EXTSELECTCLIPRGN
    return;
  }
  if (mode != 5) {
    mf_mark_incomplete(st, "ExtSelectClipRgn combine mode has no WMF record");
    return;
  }
  if (!rects) {
    // NULL region: select an empty region object then delete it is wrong
    // (that empties the clip); WMF has no clear-clip record, so record a
    // full-surface region instead.
    rg_rects full{rg_rect{-32768, -32768, 32767, 32767}};
    const int idx = mf_wmf_region_object(st, full);
    if (idx < 0) return;
    p.u16v((u32)idx);
    mf_wmf_rec(st, 0x012C, p);           // META_SELECTCLIPREGION
    mf_buf d; d.u16v((u32)idx);
    mf_wmf_rec(st, 0x01F0, d);
    st->free_obj.push_back(idx);
    return;
  }
  const int idx = mf_wmf_region_object(st, *rects);
  if (idx < 0) return;
  p.u16v((u32)idx);
  mf_wmf_rec(st, 0x012C, p);             // META_SELECTCLIPREGION
  mf_buf d; d.u16v((u32)idx);
  mf_wmf_rec(st, 0x01F0, d);             // META_DELETEOBJECT
  st->free_obj.push_back(idx);
}

void mf_rec_offset_clip(void* hdc, i32 x, i32 y) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_buf p;
  if (st->enh) {
    p.i32v(x); p.i32v(y);
    mf_emf_rec(st, 26, p);               // EMR_OFFSETCLIPRGN
    return;
  }
  if (!mf_fits_i16(x) || !mf_fits_i16(y)) {
    mf_mark_incomplete(st, "clip offset exceeds WMF 16-bit range");
    return;
  }
  p.i16v(y); p.i16v(x);
  mf_wmf_rec(st, 0x0220, p);             // META_OFFSETCLIPRGN
}

// kind: 0 FillRgn, 1 FrameRgn (w/h), 2 PaintRgn
void mf_rec_fill_rgn(void* hdc, const rg_rects& rects, void* hbr, i32 w,
                     i32 h, int kind) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  i32 l = 0, t = 0, r = 0, b = 0;
  bool first = true;
  for (const rg_rect& q : rects) {
    if (first) { l = q.l; t = q.t; r = q.r; b = q.b; first = false; }
    if (q.l < l) l = q.l;
    if (q.t < t) t = q.t;
    if (q.r > r) r = q.r;
    if (q.b > b) b = q.b;
  }
  mf_bounds_add(st, l, t, r, b);
  mf_buf p;
  if (st->enh) {
    const i32 bounds[4] = {l, t, r, b};
    p.rect(bounds);
    mf_buf data = mf_rgndata(rects);
    p.u32v((u32)data.b.size());          // cbRgnData
    if (kind != 2) {
      const int stock = mf_stock_ordinal(hbr);
      const int idx = stock >= 0 ? -1 : mf_describe_object(st, hbr);
      if (stock < 0 && idx < 0) {
        mf_mark_incomplete(st, "FillRgn brush not representable");
        return;
      }
      p.u32v(stock >= 0 ? (0x80000000u | (u32)stock) : (u32)idx);
    }
    if (kind == 1) { p.i32v(w); p.i32v(h); }  // szlStroke
    p.bytes(data.b.data(), data.b.size());
    mf_emf_rec(st, kind == 0 ? 71 : kind == 1 ? 72 : 74, p);
    return;
  }
  const int ridx = mf_wmf_region_object(st, rects);
  if (ridx < 0) return;
  int bidx = -1;
  if (kind != 2) {
    const int stock = mf_stock_ordinal(hbr);
    bidx = stock >= 0 ? (0x8000 | stock) : mf_describe_object(st, hbr);
    if (bidx < 0) {
      mf_mark_incomplete(st, "FillRgn brush not representable");
      mf_buf d; d.u16v((u32)ridx);
      mf_wmf_rec(st, 0x01F0, d);
      st->free_obj.push_back(ridx);
      return;
    }
  }
  if (kind == 0) {
    p.u16v((u32)bidx); p.u16v((u32)ridx);
    mf_wmf_rec(st, 0x0228, p);           // META_FILLREGION
  } else if (kind == 1) {
    p.i16v(h); p.i16v(w); p.u16v((u32)bidx); p.u16v((u32)ridx);
    mf_wmf_rec(st, 0x0429, p);           // META_FRAMEREGION
  } else {
    p.u16v((u32)ridx);
    mf_wmf_rec(st, 0x012B, p);           // META_PAINTREGION
  }
  mf_buf d; d.u16v((u32)ridx);
  mf_wmf_rec(st, 0x01F0, d);
  st->free_obj.push_back(ridx);
}

void mf_rec_invert_rgn(void* hdc, const rg_rects& rects) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_buf p;
  if (st->enh) {
    i32 l = 0, t = 0, r = 0, b = 0;
    bool first = true;
    for (const rg_rect& q : rects) {
      if (first) { l = q.l; t = q.t; r = q.r; b = q.b; first = false; }
      if (q.l < l) l = q.l;
      if (q.t < t) t = q.t;
      if (q.r > r) r = q.r;
      if (q.b > b) b = q.b;
    }
    const i32 bounds[4] = {l, t, r, b};
    p.rect(bounds);
    mf_buf data = mf_rgndata(rects);
    p.u32v((u32)data.b.size());
    p.bytes(data.b.data(), data.b.size());
    mf_emf_rec(st, 73, p);               // EMR_INVERTRGN
    return;
  }
  const int ridx = mf_wmf_region_object(st, rects);
  if (ridx < 0) return;
  p.u16v((u32)ridx);
  mf_wmf_rec(st, 0x012A, p);             // META_INVERTREGION
  mf_buf d; d.u16v((u32)ridx);
  mf_wmf_rec(st, 0x01F0, d);
  st->free_obj.push_back(ridx);
}

void mf_rec_patblt(void* hdc, i32 x, i32 y, i32 w, i32 h, u32 rop) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_bounds_add(st, x, y, x + w, y + h);
  mf_buf p;
  if (st->enh) {
    const i32 bounds[4] = {x, y, x + w - 1, y + h - 1};
    p.rect(bounds);
    p.i32v(x); p.i32v(y); p.i32v(w); p.i32v(h);
    p.u32v(rop);
    p.i32v(0); p.i32v(0);                // xSrc / ySrc
    for (int i = 0; i < 6; ++i) p.f32v(i == 0 || i == 3 ? 1.0f : 0.0f);
    p.u32v(0x00FFFFFFu);                 // crBkColorSrc
    p.u32v(0);                           // iUsageSrc
    p.u32v(0); p.u32v(0); p.u32v(0); p.u32v(0);  // no source DIB
    mf_emf_rec(st, 76, p);               // EMR_BITBLT (pattern only)
    return;
  }
  if (!mf_fits_i16(x) || !mf_fits_i16(y) || !mf_fits_i16(w) ||
      !mf_fits_i16(h)) {
    mf_mark_incomplete(st, "PatBlt exceeds WMF 16-bit range");
    return;
  }
  p.u32v(rop);
  p.i16v(h); p.i16v(w); p.i16v(y); p.i16v(x);
  mf_wmf_rec(st, 0x061D, p);             // META_PATBLT
}

void mf_rec_set_pixel(void* hdc, i32 x, i32 y, u32 color) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_bounds_add(st, x, y, x + 1, y + 1);
  mf_buf p;
  if (st->enh) {
    p.i32v(x); p.i32v(y); p.u32v(color);
    mf_emf_rec(st, 15, p);               // EMR_SETPIXELV
    return;
  }
  if (!mf_fits_i16(x) || !mf_fits_i16(y)) {
    mf_mark_incomplete(st, "SetPixel exceeds WMF 16-bit range");
    return;
  }
  p.u32v(color); p.i16v(y); p.i16v(x);
  mf_wmf_rec(st, 0x041F, p);             // META_SETPIXEL
}

void mf_rec_flood(void* hdc, i32 x, i32 y, u32 color, int mode, bool ext) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  mf_buf p;
  if (st->enh) {
    p.i32v(x); p.i32v(y); p.u32v(color); p.u32v((u32)mode);
    mf_emf_rec(st, 53, p);               // EMR_EXTFLOODFILL
    return;
  }
  if (!mf_fits_i16(x) || !mf_fits_i16(y)) {
    mf_mark_incomplete(st, "flood fill exceeds WMF 16-bit range");
    return;
  }
  if (ext) {
    p.u16v((u32)mode); p.u32v(color); p.i16v(y); p.i16v(x);
    mf_wmf_rec(st, 0x0548, p);           // META_EXTFLOODFILL
  } else {
    p.u32v(color); p.i16v(y); p.i16v(x);
    mf_wmf_rec(st, 0x0419, p);           // META_FLOODFILL
  }
}

// World transform (EMF only; WMF has no such record).
void mf_rec_world_xform(void* hdc, const float* xf, u32 modify_mode,
                        bool modify) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st || !xf) return;
  if (!st->enh) {
    mf_mark_incomplete(st, "world transform has no WMF record");
    return;
  }
  mf_buf p;
  for (int i = 0; i < 6; ++i) p.f32v(xf[i]);
  if (modify) {
    p.u32v(modify_mode);
    mf_emf_rec(st, 36, p);               // EMR_MODIFYWORLDTRANSFORM
  } else {
    mf_emf_rec(st, 35, p);               // EMR_SETWORLDTRANSFORM
  }
}

void mf_rec_incomplete(void* hdc, const char* what) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (st) mf_mark_incomplete(st, what);
}

// Path bracket records (EMF 59-68). kind: 0 begin, 1 end, 2 closefigure,
// 3 fillpath, 4 strokepath, 5 strokeandfill, 6 abort, 7 flatten,
// 8 selectclippath (mode = RGN_*).
void mf_rec_path(void* hdc, int kind, int mode) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  if (!st->enh) {
    mf_mark_incomplete(st, "path bracket has no WMF record");
    return;
  }
  static const u32 k_types[9] = {59, 60, 61, 62, 64, 63, 68, 65, 67};
  mf_buf p;
  if (kind == 8) p.u32v((u32)mode);
  mf_emf_rec(st, k_types[kind], p);
}

// DIB blit recording: the BMI + bits are copied into the record, so
// playback replays the same pixels. Sizes derive from the BMI header.
bool mf_dib_sizes(const void* bmi, u32* bmi_bytes, u32* bits_bytes) {
  if (!bmi) return false;
  const u8* b = (const u8*)bmi;
  const u32 hdr = mf_rd32(b);
  if (hdr < 16 || hdr > 4096) return false;
  const i32 w = mf_rdi32(b + 4);
  i32 h = mf_rdi32(b + 8);
  const u16 bpp = mf_rd16(b + 14);
  const u32 compression = hdr >= 20 ? mf_rd32(b + 16) : 0;
  u32 colors = 0;
  if (bpp <= 8) {
    colors = hdr >= 36 ? mf_rd32(b + 32) : 0;
    if (!colors) colors = 1u << bpp;
  }
  if (compression == 3) colors = 3;  // BI_BITFIELDS masks
  *bmi_bytes = hdr + colors * 4;
  if (h < 0) h = -h;
  u32 img = hdr >= 24 ? mf_rd32(b + 20) : 0;
  if (!img) {
    if (w <= 0 || h <= 0 || bpp == 0) return false;
    const u32 stride = ((u32)w * bpp + 31) / 32 * 4;
    img = stride * (u32)h;
  }
  if (img > (64u << 20)) return false;
  *bits_bytes = img;
  return true;
}

void mf_rec_stretchdibits(void* hdc, i32 dx, i32 dy, i32 dw, i32 dh, i32 sx,
                          i32 sy, i32 sw, i32 sh, const void* bits,
                          const void* bmi, u32 usage, u32 rop) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  u32 bmi_bytes = 0, bits_bytes = 0;
  if (!bits || !mf_dib_sizes(bmi, &bmi_bytes, &bits_bytes)) {
    mf_mark_incomplete(st, "StretchDIBits DIB size not derivable");
    return;
  }
  mf_bounds_add(st, dx, dy, dx + dw, dy + dh);
  mf_buf p;
  if (st->enh) {
    const i32 bounds[4] = {dx, dy, dx + dw - 1, dy + dh - 1};
    p.rect(bounds);
    p.i32v(dx); p.i32v(dy); p.i32v(sx); p.i32v(sy); p.i32v(sw); p.i32v(sh);
    const u32 off_bmi = 80;  // record header+bounds+coords+fields
    p.u32v(off_bmi); p.u32v(bmi_bytes);
    p.u32v(off_bmi + bmi_bytes); p.u32v(bits_bytes);
    p.u32v(usage); p.u32v(rop); p.i32v(dw); p.i32v(dh);
    p.bytes(bmi, bmi_bytes);
    p.bytes(bits, bits_bytes);
    mf_emf_rec(st, 81, p);               // EMR_STRETCHDIBITS
    return;
  }
  if (!mf_fits_i16(dx) || !mf_fits_i16(dy) || !mf_fits_i16(dw) ||
      !mf_fits_i16(dh) || !mf_fits_i16(sx) || !mf_fits_i16(sy) ||
      !mf_fits_i16(sw) || !mf_fits_i16(sh)) {
    mf_mark_incomplete(st, "StretchDIBits exceeds WMF 16-bit range");
    return;
  }
  p.u32v(rop);
  p.u16v(usage);
  p.i16v(sh); p.i16v(sw); p.i16v(sy); p.i16v(sx);
  p.i16v(dh); p.i16v(dw); p.i16v(dy); p.i16v(dx);
  p.bytes(bmi, bmi_bytes);
  p.bytes(bits, bits_bytes);
  mf_wmf_rec(st, 0x0F43, p);             // META_STRETCHDIB
}

void mf_rec_setdibits(void* hdc, i32 dx, i32 dy, u32 w, u32 h, i32 sx,
                      i32 sy, u32 start_scan, u32 scans, const void* bits,
                      const void* bmi, u32 usage) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st) return;
  if (!st->enh) {
    mf_mark_incomplete(st, "SetDIBitsToDevice WMF record not written");
    return;
  }
  u32 bmi_bytes = 0, bits_bytes = 0;
  if (!bits || !mf_dib_sizes(bmi, &bmi_bytes, &bits_bytes)) {
    mf_mark_incomplete(st, "SetDIBitsToDevice DIB size not derivable");
    return;
  }
  mf_bounds_add(st, dx, dy, dx + (i32)w, dy + (i32)h);
  mf_buf p;
  const i32 bounds[4] = {dx, dy, dx + (i32)w - 1, dy + (i32)h - 1};
  p.rect(bounds);
  p.i32v(dx); p.i32v(dy); p.i32v(sx); p.i32v(sy);
  p.i32v((i32)w); p.i32v((i32)h);
  const u32 off_bmi = 76;  // record header+bounds+coords+fields
  p.u32v(off_bmi); p.u32v(bmi_bytes);
  p.u32v(off_bmi + bmi_bytes); p.u32v(bits_bytes);
  p.u32v(usage); p.u32v(start_scan); p.u32v(scans);
  p.bytes(bmi, bmi_bytes);
  p.bytes(bits, bits_bytes);
  mf_emf_rec(st, 80, p);                 // EMR_SETDIBITSTODEVICE
}

// A recording DC that is released without Close* loses its recording;
// say so instead of leaking state keyed on a reusable handle value.
void mf_rec_discard(void* hdc) {
  mf_rec_state* st = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mf_rec_mu);
    for (int i = 0; i < MF_MAX_RECS; ++i) {
      if (g_mf_recs[i] && g_mf_recs[i]->hdc == hdc) {
        st = g_mf_recs[i];
        g_mf_recs[i] = nullptr;
        break;
      }
    }
  }
  if (st) {
    log_line("gdi32: metafile DC released without CloseMetaFile; "
             "recording discarded");
    delete st;
  }
}

void mf_rec_polydraw(void* hdc, const i32* pts, const u8* types, int n) {
  mf_rec_state* st = mf_rec_find(hdc);
  if (!st || !pts || !types || n <= 0) return;
  for (int i = 0; i < n; ++i)
    mf_bounds_add(st, pts[i * 2], pts[i * 2 + 1], pts[i * 2] + 1,
                  pts[i * 2 + 1] + 1);
  if (!st->enh) {
    mf_mark_incomplete(st, "PolyDraw has no WMF record");
    return;
  }
  mf_buf p;
  const i32 bounds[4] = {st->bounds[0], st->bounds[1], st->bounds[2] - 1,
                         st->bounds[3] - 1};
  p.rect(bounds);
  p.u32v((u32)n);
  for (int i = 0; i < n; ++i) { p.i32v(pts[i * 2]); p.i32v(pts[i * 2 + 1]); }
  p.bytes(types, (size_t)n);
  p.pad4();
  mf_emf_rec(st, 56, p);                 // EMR_POLYDRAW
}

} // namespace

extern "C" {
int TRT_GUEST_ABI trt_SelectClipRgn(void* hdc, void* hrgn);
int trt_vfs_resolve_utf16_rw(const u16* guest_path, int for_write,
                             char* out, size_t out_cap);

// Called from the DC release path (bridge_user32.cpp) so a released DC drops
// its selection, saved states and raster surface instead of leaking them.
void trt_gdi_forget_dc(void* hdc) {
  mf_rec_discard(hdc);
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_sel_forget(hdc);
  }
  {
    std::lock_guard<std::mutex> lk(g_path_mu);
    for (int i = 0; i < GDI_MAX_PATHS; ++i) {
      if (g_paths[i].used && g_paths[i].hdc == hdc) {
        g_paths[i].v.clear();
        g_paths[i].used = false;
        g_paths[i].open = false;
        g_paths[i].closed = false;
      }
    }
  }
  dc_saved_forget(hdc);
  trt_raster::release(hdc);
}

void trt_gdi_surface_hint(void* hdc, i32 w, i32 h) {
  trt_raster::get(hdc, w, h);
}

u32 trt_gdi_brush_color(void* hbrush) {
  // NULL_BRUSH/stock colours resolve through obj_color; an unknown handle
  // paints nothing visible, so it falls back to white rather than black.
  return obj_color(hbrush, 0x00FFFFFFu);
}

void trt_gdi_forget_draw_state(void* hdc) {
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_sel_forget(hdc);
  }
  dc_saved_forget(hdc);
  const i32 w = trt_raster::width(hdc);
  const i32 h = trt_raster::height(hdc);
  if (w > 0 && h > 0) trt_raster::set_clip(hdc, 0, 0, w, h);
}

// ---- objects ----

void* TRT_GUEST_ABI trt_CreateFontIndirectW(const void* logfont) {
  if (!logfont) {
    log_line("gdi32: CreateFontIndirectW(NULL) -> NULL");
    return nullptr;
  }
  const u8* lf = (const u8*)logfont;
  const i32 height = (i32)((u32)lf[0] | ((u32)lf[1] << 8) | ((u32)lf[2] << 16) |
                           ((u32)lf[3] << 24));
  const int slot = obj_alloc(TRT_GDI_OBJ_FONT);
  if (slot < 0) {
    log_line("gdi32: object table full -> NULL");
    return nullptr;
  }
  g_objs[slot].size = LF_BYTES;
  memcpy(g_objs[slot].data, lf, LF_BYTES);
  {
    const std::string req =
        font_utf16_to_utf8((const u16*)(lf + 28), 32);
    if (!req.empty()) (void)font_resolve_face(req, lf[23]);
  }
  void* h = make_handle(slot);
  char line[128];
  snprintf(line, sizeof(line),
           "gdi32: CreateFontIndirectW h=%p lfHeight=%d -> font object", h,
           height);
  log_line(line);
  return h;
}

void* TRT_GUEST_ABI trt_CreateFontIndirectA(const void* logfont) {
  if (!logfont) return nullptr;
  u8 lfw[LF_BYTES] = {};
  memcpy(lfw, logfont, 28);
  const char* face = (const char*)logfont + 28;
  u16* wface = (u16*)(lfw + 28);
  char face_z[33] = {};
  memcpy(face_z, face, 32);
  if (trt_cp_mb_to_wide(0 /*CP_ACP*/, 0, face_z, -1, wface, 32) <= 0)
    for (int i = 0; i < 31 && face[i]; ++i) wface[i] = (u16)(u8)face[i];
  return trt_CreateFontIndirectW(lfw);
}

void* TRT_GUEST_ABI trt_CreateFontW(int cHeight, int cWidth, int cEscapement,
                                    int cOrientation, int cWeight, u32 bItalic,
                                    u32 bUnderline, u32 bStrikeOut,
                                    u32 iCharSet, u32 iOutPrecision,
                                    u32 iClipPrecision, u32 iQuality,
                                    u32 iPitchAndFamily, const u16* pszFaceName) {
  // Every field is stored: the old version dropped face name, italic/
  // underline/strikeout, charset and pitch, so GetObject/GetTextFace/
  // metrics all described a different font than the caller asked for.
  u8 lfw[LF_BYTES] = {};
  *(i32*)(lfw + 0) = cHeight;
  *(i32*)(lfw + 4) = cWidth;
  *(i32*)(lfw + 8) = cEscapement;
  *(i32*)(lfw + 12) = cOrientation;
  *(i32*)(lfw + 16) = cWeight;
  lfw[20] = bItalic ? 1 : 0;
  lfw[21] = bUnderline ? 1 : 0;
  lfw[22] = bStrikeOut ? 1 : 0;
  lfw[23] = (u8)iCharSet;
  lfw[24] = (u8)iOutPrecision;
  lfw[25] = (u8)iClipPrecision;
  lfw[26] = (u8)iQuality;
  lfw[27] = (u8)iPitchAndFamily;
  if (pszFaceName) {
    u16* face = (u16*)(lfw + 28);
    for (int i = 0; i < 31 && pszFaceName[i]; ++i) face[i] = pszFaceName[i];
  }
  return trt_CreateFontIndirectW(lfw);
}

void* TRT_GUEST_ABI trt_CreateFontA(int cHeight, int cWidth, int cEscapement,
                                    int cOrientation, int cWeight, u32 bItalic,
                                    u32 bUnderline, u32 bStrikeOut,
                                    u32 iCharSet, u32 iOutPrecision,
                                    u32 iClipPrecision, u32 iQuality,
                                    u32 iPitchAndFamily, const char* pszFaceName) {
  // Face name decodes through the ANSI codepage (DBCS-safe), not bytes.
  u16 wface[32] = {};
  if (pszFaceName && pszFaceName[0]) {
    const int n = trt_cp_mb_to_wide(0 /*CP_ACP*/, 0, pszFaceName, -1,
                                    wface, 32);
    if (n <= 0) {  // overlong/invalid: byte-wise truncation, still named
      for (int i = 0; i < 31 && pszFaceName[i]; ++i)
        wface[i] = (u16)(u8)pszFaceName[i];
    }
  }
  return trt_CreateFontW(cHeight, cWidth, cEscapement, cOrientation, cWeight,
                         bItalic, bUnderline, bStrikeOut, iCharSet,
                         iOutPrecision, iClipPrecision, iQuality,
                         iPitchAndFamily, pszFaceName ? wface : nullptr);
}

void* TRT_GUEST_ABI trt_CreateSolidBrush(u32 color) {
  const int slot = obj_alloc(TRT_GDI_OBJ_BRUSH);
  if (slot < 0) return nullptr;
  g_objs[slot].color = color;
  return make_handle(slot);
}

void* TRT_GUEST_ABI trt_CreateBrushIndirect(const void* plbrush) {
  if (!plbrush) {
    log_line("gdi32: CreateBrushIndirect(NULL) -> NULL");
    return nullptr;
  }
  // LOGBRUSH { UINT lbStyle; COLORREF lbColor; ULONG_PTR lbHatch; }
  const u32* b = (const u32*)plbrush;
  if (b[0] == 1) return (void*)(uintptr_t)0x80000005u;  // BS_NULL stock
  if (b[0] != 0) {  // BS_HATCHED / BS_PATTERN / BS_DIBPATTERN...
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: CreateBrushIndirect(style %u) -> NULL (only BS_SOLID "
             "brushes implemented)", b[0]);
    log_line(line);
    return nullptr;
  }
  return trt_CreateSolidBrush(b[1]);
}
void* TRT_GUEST_ABI trt_CreatePatternBrush(void* hbm) {
  // The raster fills through a single brush colour; there is no pattern
  // tile in the fill path. A black solid brush would paint the wrong
  // pixels while claiming success, so this fails named instead.
  char line[128];
  snprintf(line, sizeof(line),
           "gdi32: CreatePatternBrush(hbm=%p) -> NULL (pattern brush "
           "fills not implemented)", hbm);
  log_line(line);
  return nullptr;
}
void* TRT_GUEST_ABI trt_CreateDIBPatternBrushPt(const void* lpPackedDIB, u32 iUsage) {
  (void)iUsage;
  char line[144];
  snprintf(line, sizeof(line),
           "gdi32: CreateDIBPatternBrushPt(dib=%p) -> NULL (pattern brush "
           "fills not implemented)", lpPackedDIB);
  log_line(line);
  return nullptr;
}

void* TRT_GUEST_ABI trt_CreatePen(int iStyle, int cWidth, u32 color) {
  const int slot = obj_alloc(TRT_GDI_OBJ_PEN);
  if (slot < 0) return nullptr;
  g_objs[slot].color = color;
  g_objs[slot].pen_style = (u32)iStyle;
  g_objs[slot].pen_width = cWidth > 0 ? cWidth : 1;
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreatePenIndirect(const void* plpen) {
  if (!plpen) {
    log_line("gdi32: CreatePenIndirect(NULL) -> NULL");
    return nullptr;
  }
  // LOGPEN { UINT lopnStyle; POINT lopnWidth; COLORREF lopnColor; }
  const u32* p = (const u32*)plpen;
  return trt_CreatePen((int)p[0], (int)p[1], p[3]);
}
void* TRT_GUEST_ABI trt_ExtCreatePen(u32 iPenStyle, u32 cWidth,
                                     const void* plbrush, u32 cStyle,
                                     const u32* pstyle) {
  (void)cStyle; (void)pstyle;
  if (!plbrush) {
    log_line("gdi32: ExtCreatePen(NULL brush) -> NULL");
    return nullptr;
  }
  // LOGBRUSH { UINT lbStyle; COLORREF lbColor; ULONG_PTR lbHatch; }
  // Only solid pens have a colour to carry; a hatch or pattern pen would
  // paint solid here, so name that instead.
  const u32* b = (const u32*)plbrush;
  if (b[0] != 0) {  // BS_SOLID
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: ExtCreatePen(brush style %u) -> NULL (only BS_SOLID "
             "pens implemented)", b[0]);
    log_line(line);
    return nullptr;
  }
  void* h = trt_CreatePen((int)(iPenStyle & 0xFFu), (int)cWidth, b[1]);
  if (h) {
    gdi_obj* o = obj_by_handle((u32)(uintptr_t)h);
    if (o) o->pen_style = iPenStyle;
  }
  return h;
}

void* TRT_GUEST_ABI trt_CreateRectRgn(i32 a, i32 b, i32 c, i32 d) {
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  rg_rects v;
  if (c > a && d > b) v.push_back(rg_rect{a, b, c, d});
  rg_store(&g_objs[slot], std::move(v));
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreateRectRgnIndirect(const void* lprect) {
  if (!lprect) {
    log_line("gdi32: CreateRectRgnIndirect(NULL) -> NULL");
    return nullptr;
  }
  const i32* r = (const i32*)lprect;
  return trt_CreateRectRgn(r[0], r[1], r[2], r[3]);
}
void* TRT_GUEST_ABI trt_CreatePolygonRgn(const void* pptl, int cPoint, int iMode) {
  if (!pptl || cPoint < 3 || (iMode != 1 && iMode != 2)) {
    log_line("gdi32: CreatePolygonRgn -> NULL (bad points or fill mode)");
    return nullptr;
  }
  rg_rects v;
  if (!rg_from_polygons({{(const i32*)pptl, cPoint}}, iMode, &v)) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: CreatePolygonRgn(%d points) -> NULL (bounding box "
             "exceeds scanline budget)",
             cPoint);
    log_line(line);
    return nullptr;
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  rg_store(&g_objs[slot], std::move(v));
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreateEllipticRgn(int x1, int y1, int x2, int y2) {
  if (x2 < x1) { const int tmp = x1; x1 = x2; x2 = tmp; }
  if (y2 < y1) { const int tmp = y1; y1 = y2; y2 = tmp; }
  rg_rects v;
  if (x2 > x1 && y2 > y1) {
    if (!rg_area_ok(x1, y1, x2, y2)) {
      log_line("gdi32: CreateEllipticRgn -> NULL (bounding box exceeds "
               "scanline budget)");
      return nullptr;
    }
    const double cx = ((double)x1 + (double)x2) / 2.0;
    const double cy = ((double)y1 + (double)y2) / 2.0;
    const double rx = ((double)x2 - (double)x1) / 2.0;
    const double ry = ((double)y2 - (double)y1) / 2.0;
    v = rg_from_predicate(x1, y1, x2, y2, [&](i32 x, i32 y) {
      const double dx = ((double)x + 0.5 - cx) / rx;
      const double dy = ((double)y + 0.5 - cy) / ry;
      return dx * dx + dy * dy <= 1.0;
    });
    if (v.size() > RG_MAX_RECTS) {
      log_line("gdi32: CreateEllipticRgn -> NULL (band list exceeds cap)");
      return nullptr;
    }
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  rg_store(&g_objs[slot], std::move(v));
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreateEllipticRgnIndirect(const void* lprect) {
  if (!lprect) {
    log_line("gdi32: CreateEllipticRgnIndirect(NULL) -> NULL");
    return nullptr;
  }
  const i32* r = (const i32*)lprect;
  return trt_CreateEllipticRgn(r[0], r[1], r[2], r[3]);
}
int TRT_GUEST_ABI trt_CombineRgn(void* hrgnDst, void* hrgnSrc1, void* hrgnSrc2, int iMode) {
  gdi_obj* dst = obj_by_handle((u32)(uintptr_t)hrgnDst);
  gdi_obj* s1 = obj_by_handle((u32)(uintptr_t)hrgnSrc1);
  gdi_obj* s2 = obj_by_handle((u32)(uintptr_t)hrgnSrc2);
  if (!dst || dst->type != TRT_GDI_OBJ_REGION || !s1 ||
      s1->type != TRT_GDI_OBJ_REGION || iMode < 1 || iMode > 5 ||
      (iMode != 5 && (!s2 || s2->type != TRT_GDI_OBJ_REGION))) {
    log_line("gdi32: CombineRgn(bad handle or mode) -> ERROR");
    return 0;
  }
  // Compute into a temporary first: dst may alias either source.
  rg_rects result = iMode == 5 ? rg_get(s1)
                               : rg_combine(rg_get(s1), rg_get(s2), iMode);
  if (result.size() > RG_MAX_RECTS) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: CombineRgn(mode %d) -> ERROR (result exceeds %zu-rect "
             "cap, destination unchanged)",
             iMode, RG_MAX_RECTS);
    log_line(line);
    return 0;
  }
  const int type = rg_type_of(result);
  rg_store(dst, std::move(result));
  return type;
}
int TRT_GUEST_ABI trt_OffsetRgn(void* hrgn, int x, int y) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: OffsetRgn(bad handle) -> ERROR");
    return 0;
  }
  rg_rects v = rg_get(o);
  for (rg_rect& r : v) {
    const i64 l = (i64)r.l + x, t = (i64)r.t + y;
    const i64 rr = (i64)r.r + x, b = (i64)r.b + y;
    if (l < -2147483647LL - 1 || rr > 2147483647LL || t < -2147483647LL - 1 ||
        b > 2147483647LL) {
      log_line("gdi32: OffsetRgn -> ERROR (offset overflows region "
               "coordinates, region unchanged)");
      return 0;
    }
    r.l = (i32)l; r.t = (i32)t; r.r = (i32)rr; r.b = (i32)b;
  }
  const int type = rg_type_of(v);
  rg_store(o, std::move(v));
  return type;
}
int TRT_GUEST_ABI trt_PtInRegion(void* hrgn, int x, int y) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: PtInRegion(bad handle) -> 0");
    return 0;
  }
  return rg_contains(o, x, y) ? 1 : 0;
}
int TRT_GUEST_ABI trt_RectInRegion(void* hrgn, const void* lprect) {
  if (!lprect) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: RectInRegion(bad handle) -> 0");
    return 0;
  }
  const i32* r = (const i32*)lprect;
  if (r[2] <= r[0] || r[3] <= r[1]) return 0;
  for (const rg_rect& q : rg_get(o)) {
    if (q.t >= r[3]) break;
    if (q.l < r[2] && r[0] < q.r && q.t < r[3] && r[1] < q.b) return 1;
  }
  return 0;
}
int TRT_GUEST_ABI trt_GetRgnBox(void* hrgn, void* lprc) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: GetRgnBox(bad handle) -> ERROR");
    return 0;
  }
  if (lprc) {
    i32* r = (i32*)lprc;
    r[0] = o->rg_l; r[1] = o->rg_t; r[2] = o->rg_r; r[3] = o->rg_b;
  }
  return rg_type_of(rg_get(o));
}

void* TRT_GUEST_ABI trt_GetStockObject(i32 obj) {
  switch (obj) {
    case 0:  return (void*)(uintptr_t)0x80000010u;  // WHITE_BRUSH
    case 1:  return (void*)(uintptr_t)0x80000011u;  // LTGRAY_BRUSH
    case 2:  return (void*)(uintptr_t)0x80000012u;  // GRAY_BRUSH
    case 3:  return (void*)(uintptr_t)0x80000013u;  // DKGRAY_BRUSH
    case 4:  return (void*)(uintptr_t)0x80000014u;  // BLACK_BRUSH
    case 5:  return (void*)(uintptr_t)0x80000005u;  // NULL_BRUSH
    case 6:  return (void*)(uintptr_t)0x80000006u;  // WHITE_PEN
    case 7:  return (void*)(uintptr_t)0x80000017u;  // BLACK_PEN
    case 8:  return (void*)(uintptr_t)0x80000018u;  // NULL_PEN
    case 10: return (void*)(uintptr_t)0x80000019u;  // OEM_FIXED_FONT
    case 11: return (void*)(uintptr_t)0x8000001Bu;  // ANSI_FIXED_FONT
    case 12: return (void*)(uintptr_t)0x8000001Cu;  // ANSI_VAR_FONT
    case 13: return (void*)(uintptr_t)0x8000001Du;  // SYSTEM_FONT
    case 14: return (void*)(uintptr_t)0x8000001Eu;  // DEVICE_DEFAULT_FONT
    case 15: return (void*)(uintptr_t)0x8000001Fu;  // DEFAULT_PALETTE
    case 16: return (void*)(uintptr_t)0x80000020u;  // SYSTEM_FIXED_FONT
    case 17: return (void*)(uintptr_t)0x80000021u;  // DEFAULT_GUI_FONT
    case 18: return (void*)(uintptr_t)0x80000022u;  // DC_BRUSH
    case 19: return (void*)(uintptr_t)0x80000023u;  // DC_PEN
    default: {
      char line[96];
      snprintf(line, sizeof(line),
               "gdi32: GetStockObject(%d) unknown -> NULL", obj);
      log_line(line);
      return nullptr;
    }
  }
}

// ---- DCs & Bitmaps / DIBs ----

void* TRT_GUEST_ABI trt_CreateCompatibleDC(void* hdc) {
  (void)hdc;
  return trt_user32_dc_alloc();
}
namespace {
// The console has one display and no printer. DISPLAY (or an empty
// driver/device, which GDI treats as the display) is real; anything else
// (WINSPOOL, a printer name, a port) fails named instead of handing back
// a display DC that would silently swallow a print job.
bool display_name_a(const char* s) {
  if (!s || !*s) return true;
  const char* want = "DISPLAY";
  for (int i = 0; want[i]; ++i) {
    char c = s[i];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c != want[i]) return false;
  }
  return s[7] == 0;
}
bool display_name_w(const u16* s) {
  if (!s || !*s) return true;
  const char* want = "DISPLAY";
  for (int i = 0; want[i]; ++i) {
    u16 c = s[i];
    if (c >= 'a' && c <= 'z') c = (u16)(c - 'a' + 'A');
    if (c != (u16)want[i]) return false;
  }
  return s[7] == 0;
}
}  // namespace
void* TRT_GUEST_ABI trt_CreateDCW(const u16* pwszDriver, const u16* pwszDevice,
                                  const u16* pszPort, const void* pdm) {
  (void)pszPort; (void)pdm;
  if (!display_name_w(pwszDriver) ||
      (pwszDevice && *pwszDevice && !display_name_w(pwszDevice) &&
       !(pwszDevice[0] == '\\' && pwszDevice[1] == '\\'))) {
    log_line("gdi32: CreateDCW -> NULL (no printer/device DC on console; "
             "only DISPLAY exists)");
    return nullptr;
  }
  return trt_user32_dc_alloc();
}
void* TRT_GUEST_ABI trt_CreateDCA(const char* pszDriver, const char* pszDevice,
                                  const char* pszPort, const void* pdm) {
  (void)pszPort; (void)pdm;
  if (!display_name_a(pszDriver) ||
      (pszDevice && *pszDevice && !display_name_a(pszDevice) &&
       !(pszDevice[0] == '\\' && pszDevice[1] == '\\'))) {
    log_line("gdi32: CreateDCA -> NULL (no printer/device DC on console; "
             "only DISPLAY exists)");
    return nullptr;
  }
  return trt_user32_dc_alloc();
}
int TRT_GUEST_ABI trt_DeleteDC(void* hdc) {
  if (mf_recording(hdc)) {
    log_line("gdi32: DeleteDC(metafile DC) -> FALSE (CloseMetaFile first)");
    return 0;
  }
  trt_gdi_forget_dc(hdc);
  return trt_user32_dc_release(hdc);
}
// ---- DC state stack ----------------------------------------------------
// SaveDC/RestoreDC used to log that nothing was saved while still returning
// success, so a dialog that set a font, painted, and restored got the wrong
// font on the next paint. This keeps a real per-DC stack of the selectable
// objects, text attributes, current position, viewport origin and clip.
struct dc_saved {
  void* hdc;
  void* pen;
  void* brush;
  void* font;
  i32 cur_x, cur_y, vp_x, vp_y, win_x, win_y;
  i32 vp_ext_x, vp_ext_y, win_ext_x, win_ext_y, map_mode;
  u32 rop2, layout;
  u32 brush_color, pen_color;
  trt_dc_text_state ts;
  i32 clip[4];
  bool has_clip;
  trt_raster::clip_state clip_st;  // bounds + mask (boolean/path clips)
  int level;
};
std::vector<dc_saved> g_saved;
std::mutex g_saved_mu;

void dc_saved_forget(void* hdc) {
  std::lock_guard<std::mutex> lk(g_saved_mu);
  for (size_t i = g_saved.size(); i-- > 0;)
    if (g_saved[i].hdc == hdc) g_saved.erase(g_saved.begin() + (long)i);
}

int TRT_GUEST_ABI trt_SaveDC(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: SaveDC -> 0 (not a user32 DC)");
    return 0;
  }
  dc_saved f{};
  f.hdc = hdc;
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, true);
    if (!s) return 0;
    f.pen = s->pen;
    f.brush = s->brush;
    f.font = s->font;
    f.cur_x = s->cur_x;
    f.cur_y = s->cur_y;
    f.vp_x = s->vp_x;
    f.vp_y = s->vp_y;
    f.win_x = s->win_x;
    f.win_y = s->win_y;
    f.vp_ext_x = s->vp_ext_x;
    f.vp_ext_y = s->vp_ext_y;
    f.win_ext_x = s->win_ext_x;
    f.win_ext_y = s->win_ext_y;
    f.map_mode = s->map_mode;
    f.rop2 = s->rop2;
    f.layout = s->layout;
    f.brush_color = s->brush_color;
    f.pen_color = s->pen_color;
  }
  trt_dc_text_state ts;
  if (!dc_text_state(hdc, &ts)) return 0;
  f.ts = ts;
  f.has_clip = trt_raster::clip_box(hdc, &f.clip[0], &f.clip[1], &f.clip[2],
                                    &f.clip[3]);
  trt_raster::clip_snapshot(hdc, &f.clip_st);
  std::lock_guard<std::mutex> lk(g_saved_mu);
  int level = 1;
  for (const dc_saved& e : g_saved)
    if (e.hdc == hdc && e.level >= level) level = e.level + 1;
  f.level = level;
  g_saved.push_back(f);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SaveDC -> level %d", level);
  log_line(line);
  mf_rec_state_op(hdc, 7, level, 0, 0);
  return level;
}

int TRT_GUEST_ABI trt_RestoreDC(void* hdc, int nSavedDC) {
  mf_rec_state_op(hdc, 8, nSavedDC, 0, 0);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: RestoreDC -> FALSE (not a user32 DC)");
    return 0;
  }
  dc_saved f{};
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(g_saved_mu);
    if (nSavedDC < 0) {  // most recent state for this DC
      for (size_t i = g_saved.size(); i-- > 0;) {
        if (g_saved[i].hdc == hdc) {
          f = g_saved[i];
          g_saved.erase(g_saved.begin() + (long)i);
          found = true;
          break;
        }
      }
    } else {
      for (size_t i = g_saved.size(); i-- > 0;) {
        if (g_saved[i].hdc == hdc && g_saved[i].level == nSavedDC) {
          f = g_saved[i];
          g_saved.erase(g_saved.begin() + (long)i, g_saved.end());
          found = true;
          break;
        }
      }
    }
  }
  if (!found) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: RestoreDC(%d) -> FALSE (no saved state at that level)",
             nSavedDC);
    log_line(line);
    return 0;
  }
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, true);
    if (s) {
      s->pen = f.pen;
      s->brush = f.brush;
      s->font = f.font;
      s->cur_x = f.cur_x;
      s->cur_y = f.cur_y;
      s->vp_x = f.vp_x;
      s->vp_y = f.vp_y;
      s->win_x = f.win_x;
      s->win_y = f.win_y;
      s->vp_ext_x = f.vp_ext_x;
      s->vp_ext_y = f.vp_ext_y;
      s->win_ext_x = f.win_ext_x;
      s->win_ext_y = f.win_ext_y;
      s->map_mode = f.map_mode;
      s->rop2 = f.rop2;
      s->layout = f.layout;
      s->brush_color = f.brush_color;
      s->pen_color = f.pen_color;
    }
  }
  trt_user32_dc_set_text_state(hdc, &f.ts);
  if (f.clip_st.valid)
    trt_raster::clip_restore(hdc, f.clip_st);
  else if (f.has_clip)
    trt_raster::set_clip(hdc, f.clip[0], f.clip[1], f.clip[2], f.clip[3]);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: RestoreDC(level %d) restored",
           f.level);
  log_line(line);
  return 1;
}

void* TRT_GUEST_ABI trt_CreateBitmap(int nWidth, int nHeight, u32 nPlanes,
                                     u32 nBitCount, const void* lpBits) {
  (void)nPlanes;
  const int slot = obj_alloc(TRT_GDI_OBJ_BITMAP);
  if (slot < 0) return nullptr;
  i32 w = nWidth > 0 ? nWidth : 1;
  // nHeight == INT_MIN: negating it as i32 is undefined.
  i32 h = nHeight < 0 ? (i32)std::min<long long>(-(long long)nHeight, 2147483647LL)
                      : (nHeight > 0 ? nHeight : 1);
  u16 bpp = (u16)(nBitCount ? nBitCount : 32);
  size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
  size_t bytes = stride * (size_t)h;
  void* buf = calloc(1, bytes ? bytes : 4);
  if (buf && lpBits && bytes) memcpy(buf, lpBits, bytes);
  g_objs[slot].bm_w = w;
  g_objs[slot].bm_h = h;
  g_objs[slot].bm_bpp = bpp;
  g_objs[slot].bm_bits = buf;
  return make_handle(slot);
}

void* TRT_GUEST_ABI trt_CreateCompatibleBitmap(void* hdc, int cx, int cy) {
  (void)hdc;
  return trt_CreateBitmap(cx, cy, 1, 32, nullptr);
}

void* TRT_GUEST_ABI trt_CreateDIBSection(void* hdc, const void* pbmi,
                                         u32 usage, void** ppvBits,
                                         void* hSection, u32 offset) {
  (void)hdc; (void)usage; (void)hSection; (void)offset;
  i32 w = 64, h = 64;
  u16 bpp = 32;
  if (pbmi) {
    // BITMAPINFOHEADER: biSize(0), biWidth(4), biHeight(8), biPlanes(12), biBitCount(14)
    const u8* b = (const u8*)pbmi;
    w = *(const i32*)(b + 4);
    h = *(const i32*)(b + 8);
    bpp = *(const u16*)(b + 14);
    if (w <= 0) w = 1;
    if (h < 0) h = -h;
    if (h == 0) h = 1;
    if (bpp == 0) bpp = 32;
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_BITMAP);
  if (slot < 0) {
    if (ppvBits) *ppvBits = nullptr;
    return nullptr;
  }
  size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
  size_t bytes = stride * (size_t)h;
  void* buf = calloc(1, bytes ? bytes : 4);
  g_objs[slot].bm_w = w;
  g_objs[slot].bm_h = h;
  g_objs[slot].bm_bpp = bpp;
  g_objs[slot].bm_bits = buf;
  if (ppvBits) *ppvBits = buf;
  return make_handle(slot);
}

int TRT_GUEST_ABI trt_GetDIBits(void* hdc, void* hbm, u32 start, u32 cLines,
                                void* lpvBits, void* lpbmi, u32 usage) {
  (void)hdc; (void)start; (void)usage;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP) return 0;
  if (lpbmi) {
    u8* b = (u8*)lpbmi;
    *(i32*)(b + 4) = o->bm_w;
    *(i32*)(b + 8) = o->bm_h;
    *(u16*)(b + 12) = 1;
    *(u16*)(b + 14) = o->bm_bpp;
  }
  if (lpvBits && o->bm_bits && cLines > 0) {
    u32 lines = cLines < (u32)o->bm_h ? cLines : (u32)o->bm_h;
    size_t stride = (((size_t)o->bm_w * o->bm_bpp + 31) / 32) * 4;
    memcpy(lpvBits, o->bm_bits, stride * lines);
    return (int)lines;
  }
  return o->bm_h;
}

int TRT_GUEST_ABI trt_SetDIBits(void* hdc, void* hbm, u32 start, u32 cLines,
                                const void* lpBits, const void* lpbmi, u32 fuColorUse) {
  (void)hdc; (void)start; (void)lpbmi; (void)fuColorUse;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || !lpBits || !o->bm_bits) return 0;
  u32 lines = cLines < (u32)o->bm_h ? cLines : (u32)o->bm_h;
  size_t stride = (((size_t)o->bm_w * o->bm_bpp + 31) / 32) * 4;
  memcpy(o->bm_bits, lpBits, stride * lines);
  return (int)lines;
}

int TRT_GUEST_ABI trt_SetDIBitsToDevice(void* hdc, int xDest, int yDest, u32 w,
                                        u32 h, int xSrc, int ySrc, u32 StartScan,
                                        u32 cLines, const void* lpvBits,
                                        const void* lpbmi, u32 ColorUse) {
  mf_rec_setdibits(hdc, xDest, yDest, w, h, xSrc, ySrc, StartScan, cLines, lpvBits, lpbmi, ColorUse);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: SetDIBitsToDevice -> 0 (not a user32 DC)");
    return 0;
  }
  const i32 lines = h ? (i32)h : (i32)cLines;
  // StartScan is the first DIB scan line the call covers; fold it into the
  // source origin, which is what it means for a single-band blit like this.
  const i32 sy = ySrc + (i32)StartScan;
  if (!trt_raster::dib(hdc, xDest, yDest, (i32)w, lines, lpvBits, lpbmi,
                       ColorUse, xSrc, sy, (i32)w, lines, 0x00CC0020u)) {
    char line[176];
    snprintf(line, sizeof(line),
             "gdi32: SetDIBitsToDevice %ux%u @(%d,%d) -> 0 (DIB format "
             "not decoded: fail-visible)", w, h, xDest, yDest);
    log_line(line);
    return 0;
  }
  return (int)(cLines ? cLines : h);
}

int TRT_GUEST_ABI trt_StretchDIBits(void* hdc, int xDest, int yDest,
                                    int DestWidth, int DestHeight, int xSrc,
                                    int ySrc, int SrcWidth, int SrcHeight,
                                    const void* lpBits, const void* lpbmi,
                                    u32 iUsage, u32 rop) {
  mf_rec_stretchdibits(hdc, xDest, yDest, DestWidth, DestHeight, xSrc, ySrc, SrcWidth, SrcHeight, lpBits, lpbmi, iUsage, rop);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: StretchDIBits -> 0 (not a user32 DC)");
    return 0;
  }
  if (!trt_raster::dib(hdc, xDest, yDest, DestWidth, DestHeight, lpBits, lpbmi,
                       iUsage, xSrc, ySrc, SrcWidth, SrcHeight, rop)) {
    char line[176];
    snprintf(line, sizeof(line),
             "gdi32: StretchDIBits %dx%d -> %dx%d @(%d,%d) -> 0 (DIB format "
             "or ROP 0x%x not decoded: fail-visible)",
             SrcWidth, SrcHeight, DestWidth, DestHeight, xDest, yDest, rop);
    log_line(line);
    return 0;
  }
  return SrcHeight;
}

// Current brush/pen colour for a DC (stock objects included). DC_BRUSH and
// DC_PEN resolve to the per-DC colour SetDCBrushColor/SetDCPenColor set.
static u32 dc_brush_color(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0x00FFFFFFu;
  if ((u32)(uintptr_t)s->brush == 0x80000022u) return s->brush_color;  // DC_BRUSH
  return obj_color(s->brush, s->brush_color);
}
static u32 dc_pen_color(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0x00000000u;
  if ((u32)(uintptr_t)s->pen == 0x80000023u) return s->pen_color;  // DC_PEN
  return obj_color(s->pen, s->pen_color);
}
static bool dc_brush_is_null(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s && (u32)(uintptr_t)s->brush == 0x80000005u;  // NULL_BRUSH
}
static bool dc_pen_is_null(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s && (u32)(uintptr_t)s->pen == 0x80000018u;  // NULL_PEN
}

int TRT_GUEST_ABI trt_BitBlt(void* hdc, int x, int y, int cx, int cy,
                             void* hdcSrc, int x1, int y1, u32 rop) {
  mf_rec_incomplete(hdc, "BitBlt from a source DC");
  if (!trt_user32_dc_is_valid(hdc) || !trt_user32_dc_is_valid(hdcSrc)) {
    log_line("gdi32: BitBlt -> FALSE (destination or source is not a DC)");
    return 0;
  }
  if (!trt_raster::blit(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop,
                        dc_brush_color(hdc))) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: BitBlt -> FALSE (ROP 0x%x not implemented by the "
             "raster surface)", rop);
    log_line(line);
    return 0;
  }
  char done[144];
  snprintf(done, sizeof(done),
           "gdi32: BitBlt %dx%d @(%d,%d) rop=0x%x (drawn)", cx, cy, x, y, rop);
  log_line(done);
  return 1;
}
int TRT_GUEST_ABI trt_StretchBlt(void* hdcDest, int xDest, int yDest, int wDest,
                                 int hDest, void* hdcSrc, int xSrc, int ySrc,
                                 int wSrc, int hSrc, u32 rop) {
  mf_rec_incomplete(hdcDest, "StretchBlt from a source DC");
  if (!trt_user32_dc_is_valid(hdcDest) || !trt_user32_dc_is_valid(hdcSrc)) {
    log_line("gdi32: StretchBlt -> FALSE (destination or source is not a DC)");
    return 0;
  }
  if (!trt_raster::stretch(hdcDest, xDest, yDest, wDest, hDest, hdcSrc, xSrc,
                           ySrc, wSrc, hSrc, rop, dc_brush_color(hdcDest))) {
    char line[160];
    snprintf(line, sizeof(line),
             "gdi32: StretchBlt -> FALSE (ROP 0x%x or a zero-size source "
             "not implemented by the raster surface)", rop);
    log_line(line);
    return 0;
  }
  char done[176];
  snprintf(done, sizeof(done),
           "gdi32: StretchBlt %dx%d -> %dx%d @(%d,%d) rop=0x%x (drawn)",
           wSrc, hSrc, wDest, hDest, xDest, yDest, rop);
  log_line(done);
  return 1;
}
// ---- stretch-blit mode (per-DC GDI state) ----
// Real GDI keeps a stretch mode per DC, defaulting to COLORONCOLOR (3).
// Games set HALFTONE before scaling a loading screen and read it back; an
// unresolved SetStretchBltMode is a LOAD-time import failure (measured on
// binkw32.dll), not a cosmetic gap. The mode is recorded — the blit itself
// already names itself as not drawn.
struct stretch_mode_rec {
  void* hdc;
  i32 mode;
};
constexpr int GDI_MAX_STRETCH_DCS = 32;
constexpr i32 GDI_STRETCH_DEFAULT = 3;  // COLORONCOLOR
stretch_mode_rec g_stretch[GDI_MAX_STRETCH_DCS];
std::mutex g_stretch_mu;

int TRT_GUEST_ABI trt_SetStretchBltMode(void* hdc, i32 mode) {
  mf_rec_state_op(hdc, 13, mode, 0, 0);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: SetStretchBltMode -> 0 (not a user32 DC)");
    return 0;
  }
  if (mode < 1 || mode > 4) {  // BLACKONWHITE..HALFTONE
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SetStretchBltMode mode=%d -> 0 (invalid mode, want 1..4)",
             mode);
    log_line(line);
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_stretch_mu);
  for (int i = 0; i < GDI_MAX_STRETCH_DCS; ++i) {
    if (g_stretch[i].hdc == hdc) {
      const i32 prev = g_stretch[i].mode;
      g_stretch[i].mode = mode;
      return (int)prev;
    }
  }
  for (int i = 0; i < GDI_MAX_STRETCH_DCS; ++i) {
    if (!g_stretch[i].hdc) {
      g_stretch[i].hdc = hdc;
      g_stretch[i].mode = mode;
      return (int)GDI_STRETCH_DEFAULT;
    }
  }
  // table full: recycle slot 0 with a named line (never a silent wrong mode)
  g_stretch[0].hdc = hdc;
  g_stretch[0].mode = mode;
  log_line("gdi32: SetStretchBltMode DC table full -> recycled slot 0");
  return (int)GDI_STRETCH_DEFAULT;
}

i32 TRT_GUEST_ABI trt_GetStretchBltMode(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: GetStretchBltMode -> 0 (not a user32 DC)");
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_stretch_mu);
  for (int i = 0; i < GDI_MAX_STRETCH_DCS; ++i)
    if (g_stretch[i].hdc == hdc) return g_stretch[i].mode;
  return GDI_STRETCH_DEFAULT;
}

int TRT_GUEST_ABI trt_PatBlt(void* hdc, int x, int y, int w, int h, u32 rop) {
  mf_rec_patblt(hdc, x, y, w, h, rop);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: PatBlt -> FALSE (not a user32 DC)");
    return 0;
  }
  switch (rop) {
    case 0x00F00021u:  // PATCOPY
      trt_raster::fill(hdc, x, y, x + w, y + h, dc_brush_color(hdc));
      return 1;
    case 0x00000042u:  // BLACKNESS
      trt_raster::fill(hdc, x, y, x + w, y + h, 0x00000000u);
      return 1;
    case 0x00FF0062u:  // WHITENESS
      trt_raster::fill(hdc, x, y, x + w, y + h, 0x00FFFFFFu);
      return 1;
    case 0x00550009u:  // DSTINVERT
      return trt_raster::blit(hdc, x, y, w, h, hdc, x, y, rop, 0) ? 1 : 0;
    case 0x005A0049u:  // PATINVERT
      return trt_raster::blit(hdc, x, y, w, h, hdc, x, y, rop,
                              dc_brush_color(hdc)) ? 1 : 0;
    default: {
      char line[144];
      snprintf(line, sizeof(line),
               "gdi32: PatBlt -> FALSE (ROP 0x%x not implemented by the "
               "raster surface)", rop);
      log_line(line);
      return 0;
    }
  }
}
u32 TRT_GUEST_ABI trt_GetPixel(void* hdc, int x, int y) {
  bool ok = false;
  const u32 c = trt_raster::get_pixel(hdc, x, y, &ok);
  if (!ok) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: GetPixel(%d,%d) -> CLR_INVALID (no surface or outside)",
             x, y);
    log_line(line);
    return 0xFFFFFFFFu;
  }
  return c;
}
u32 TRT_GUEST_ABI trt_SetPixel(void* hdc, int x, int y, u32 color) {
  mf_rec_set_pixel(hdc, x, y, color);
  if (!trt_raster::set_pixel(hdc, x, y, color)) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SetPixel(%d,%d) -> CLR_INVALID (no surface or outside)",
             x, y);
    log_line(line);
    return 0xFFFFFFFFu;
  }
  return color;
}

// ---- DC-coupled ----

void* TRT_GUEST_ABI trt_SelectObject(void* hdc, void* hobj) {
  if (!trt_user32_dc_is_valid(hdc)) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: SelectObject(hdc=%p) not a user32 DC -> NULL", hdc);
    log_line(line);
    return nullptr;
  }
  const u32 h = (u32)(uintptr_t)hobj;
  const bool is_stock = (h & 0xFFFF0000u) == 0x80000000u;
  gdi_obj* o = is_stock ? nullptr : obj_by_handle(h);
  if (!is_stock && !o) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: SelectObject bad object handle 0x%x -> NULL", h);
    log_line(line);
    return nullptr;
  }
  // Object type: from the record, or from the stock ordinal. These are
  // the handles GetStockObject actually returns (0x80000010+ordinal for
  // most, 0x80000005/06/08 for NULL_BRUSH/WHITE_PEN/NULL_PEN).
  u32 type = o ? o->type : 0;
  if (!o) {
    const u32 ord = h & 0xFFFFu;
    switch (ord) {
      case 0x10u: case 0x11u: case 0x12u: case 0x13u: case 0x14u:  // *_BRUSH
      case 0x05u:  // NULL_BRUSH (HOLLOW_BRUSH)
      case 0x22u:  // DC_BRUSH
        type = TRT_GDI_OBJ_BRUSH;
        break;
      case 0x06u: case 0x17u: case 0x18u:  // WHITE/BLACK/NULL_PEN
      case 0x23u:  // DC_PEN
        type = TRT_GDI_OBJ_PEN;
        break;
      case 0x1Fu:  // DEFAULT_PALETTE
        type = TRT_GDI_OBJ_PALETTE;
        break;
      case 0x19u: case 0x1Bu: case 0x1Cu: case 0x1Du: case 0x1Eu:
      case 0x20u: case 0x21u:  // *_FONT (0x19 is OEM_FIXED_FONT's handle)
        type = TRT_GDI_OBJ_FONT;
        break;
      default: {
        char line[128];
        snprintf(line, sizeof(line),
                 "gdi32: SelectObject no stock object for ordinal 0x%x -> NULL",
                 ord);
        log_line(line);
        return nullptr;
      }
    }
  }
  if (type == TRT_GDI_OBJ_REGION) {
    // SelectObject(region) is SelectClipRgn(RGN_COPY); the return is
    // the region type as a handle value, not a previous object.
    return (void*)(uintptr_t)(u32)trt_SelectClipRgn(hdc, hobj);
  }
  if (type == TRT_GDI_OBJ_BITMAP && mf_recording(hdc)) {
    log_line("gdi32: SelectObject(bitmap) into metafile DC -> NULL");
    return nullptr;
  }
  void* prev = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, true);
    if (!s) return nullptr;
    switch (type) {
      case TRT_GDI_OBJ_PEN: prev = s->pen; s->pen = hobj; break;
      case TRT_GDI_OBJ_BRUSH: prev = s->brush; s->brush = hobj; break;
      case TRT_GDI_OBJ_BITMAP: prev = s->bitmap; s->bitmap = hobj; break;
      case TRT_GDI_OBJ_PALETTE: prev = s->palette; s->palette = hobj; break;
      default: prev = s->font; s->font = hobj; break;
    }
  }
  // Release g_sel_mu before updating user32's DC record so g_sel_mu -> g_dc_mu
  // never nests (breaks deadlock inversion with trt_user32_dc_release).
  trt_user32_dc_set_selected(hdc, hobj);
  mf_rec_select(hdc, hobj);
  return prev;
}

int TRT_GUEST_ABI trt_DeleteObject(void* hobj) {
  const u32 h = (u32)(uintptr_t)hobj;
  if ((h & 0xFFFF0000u) == 0x80000000u) return 1;  // stock objects
  mf_rec_delete_object(hobj);
  gdi_obj* o = obj_by_handle(h);
  if (!o) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: DeleteObject bad/stale handle 0x%x -> FALSE", h);
    log_line(line);
    return 0;
  }
  if (o->bm_bits) {
    free(o->bm_bits);
    o->bm_bits = nullptr;
  }
  delete o->rg_set;
  o->rg_set = nullptr;
  o->used = false;
  char line[96];
  snprintf(line, sizeof(line), "gdi32: DeleteObject h=0x%x -> TRUE (freed)", h);
  log_line(line);
  return 1;
}

// ---- state setters & text / drawing ----

// ---- per-DC text state (real GDI semantics) ----
// The mode/colour/alignment values live in the user32 DC record, so they
// survive across GetDC/ReleaseDC reuse correctly (a fresh DC is OPAQUE,
// black-on-white, TA_LEFT|TA_TOP) and SelectObject(hdc, font) is what the
// metrics below read. Before this the setters logged and returned constants:
// apps that read back a mode got a lie, and every font measured 8x16.
bool dc_text_state(void* hdc, trt_dc_text_state* st) {
  return trt_user32_dc_get_text_state(hdc, st) != 0;
}

// GDI cell metrics model. No font file is decoded offline, so the only font
// data is the selected LOGFONTW record: lfHeight/lfWidth define the cell and
// everything else scales from it. This replaces the old fixed 8x16 answer.
struct gdi_font_metrics {
  i32 height;
  i32 ascent;
  i32 descent;
  i32 ave_w;
  i32 max_w;
  u32 charset;       // PHYSICAL charset (embedded face: ANSI), not requested
  i32 weight;
  u8 pitch_family;   // physical lfPitchAndFamily
  bool italic;
  bool underline;
  bool strikeout;
  std::string face;  // physical family that renders this DC's text
};  // fonts-ime-locale stage1b

// The font a DC measures/draws with is the FONT selection, never whatever
// object was selected most recently (a brush selection must not change text).
void* dc_font(void* hdc) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s ? s->font : nullptr;
}

static void gdi_metrics(void* hdc, gdi_font_metrics* m) {
  i32 lf_height = 0, lf_width = 0, lf_weight = 0;
  u32 charset = 0;
  bool italic = false, underline = false, strikeout = false;
  std::string requested;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)dc_font(hdc));
  if (o && o->type == TRT_GDI_OBJ_FONT) {
    memcpy(&lf_height, o->data, 4);
    memcpy(&lf_width, o->data + 4, 4);
    memcpy(&lf_weight, o->data + 16, 4);
    charset = o->data[23];  // lfCharSet
    italic = o->data[20] != 0;
    underline = o->data[21] != 0;
    strikeout = o->data[22] != 0;
    requested = font_utf16_to_utf8((const u16*)(o->data + 28), 32);
  }
  i32 h = lf_height < 0 ? -lf_height : lf_height;
  if (h <= 0) h = 16;         // stock SYSTEM_FONT cell
  if (h > 4096) h = 4096;     // reject absurd requests rather than overflow
  m->height = h;
  m->ascent = (h * 13) / 16;
  m->descent = h - m->ascent;
  m->ave_w = lf_width > 0 ? lf_width : (h + 1) / 2;
  // The rasterizer advances every glyph by exactly ave_w (monospace
  // cell, gdi_raster::text), so tmMaxCharWidth == tmAveCharWidth. The
  // old 2*ave_w claim made layout code reserve double-width cells the
  // painter never used.
  m->max_w = m->ave_w;
  // Physical face: requested family if really installed/added, else the
  // embedded face (named once in the log by font_resolve_face).
  const font_face_entry phys =
      requested.empty() ? font_resolve_face(k_embedded_family, 0)
                        : font_resolve_face(requested, (u8)charset);
  m->face = phys.family;
  m->charset = phys.charset;
  m->pitch_family = phys.pitch_family;
  m->weight = lf_weight > 0 ? lf_weight : 400;
  m->italic = italic;
  m->underline = underline;
  m->strikeout = strikeout;
}

// Fill the raster's text attributes from the DC: colour/bk/alignment come from
// the DC record, the cell from the selected LOGFONTW.
static void fill_text_style(void* hdc, trt_raster::text_style* st) {
  trt_dc_text_state ts;
  if (!dc_text_state(hdc, &ts)) {
    ts.bk_mode = 2;
    ts.text_color = 0;
    ts.bk_color = 0x00FFFFFFu;
    ts.text_align = 0;
  }
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  st->fg = ts.text_color;
  st->bg = ts.bk_color;
  st->bk_mode = ts.bk_mode;
  st->align = ts.text_align;
  st->height = m.height;
  st->advance = m.ave_w;
  st->ascent = m.ascent;
  st->italic = m.italic;
  st->underline = m.underline;
  st->strikeout = m.strikeout;
  st->dx = nullptr;
}

int trt_gdi_draw_text(void* hdc, const u16* text, int count, void* rect,
                      u32 format) {
  constexpr u32 DT_CENTER_ = 0x0001u, DT_RIGHT_ = 0x0002u;
  constexpr u32 DT_VCENTER_ = 0x0004u, DT_BOTTOM_ = 0x0008u;
  constexpr u32 DT_WORDBREAK_ = 0x0010u, DT_SINGLELINE_ = 0x0020u;
  constexpr u32 DT_EXPANDTABS_ = 0x0040u, DT_CALCRECT_ = 0x0400u;
  constexpr u32 DT_NOPREFIX_ = 0x0800u;
  if (!trt_user32_dc_is_valid(hdc) || !text || count < 0 || !rect) {
    log_line("user32: DrawText -> 0 (bad DC, text or rect)");
    return 0;
  }
  i32* rc = (i32*)rect;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  trt_raster::text_style st;
  fill_text_style(hdc, &st);

  // Build the text the caller asked for: drop '&' accelerators unless
  // DT_NOPREFIX, expand tabs, and keep explicit newlines as breaks.
  std::vector<u16> cleaned;
  cleaned.reserve((size_t)count);
  for (int i = 0; i < count; ++i) {
    const u16 ch = text[i];
    if (ch == '&' && (format & DT_NOPREFIX_) == 0) continue;
    if (ch == '\t' && (format & DT_EXPANDTABS_)) {
      for (int k = 0; k < 4; ++k) cleaned.push_back(' ');
      continue;
    }
    cleaned.push_back(ch);
  }

  const i32 width = rc[2] - rc[0];
  const bool wrap = (format & DT_SINGLELINE_) == 0 &&
                    (format & DT_WORDBREAK_) != 0 && width > 0;
  const i32 max_chars = m.ave_w > 0 ? width / m.ave_w : 0;

  std::vector<std::pair<int, int>> lines;  // (start, length)
  int start = 0;
  for (int i = 0; i <= (int)cleaned.size(); ++i) {
    const bool eol = i == (int)cleaned.size() || cleaned[(size_t)i] == '\n';
    if (!eol) {
      if (wrap && max_chars > 0 && i - start >= max_chars) {
        // break at the last space if there is one, else at the limit
        int brk = i;
        for (int k = i; k > start; --k)
          if (cleaned[(size_t)k - 1] == ' ') { brk = k - 1; break; }
        lines.push_back({start, brk - start});
        start = brk;
        while (start < i && cleaned[(size_t)start] == ' ') ++start;
      }
      continue;
    }
    lines.push_back({start, i - start});
    start = i + 1;
  }
  if (lines.empty()) lines.push_back({0, 0});

  i32 widest = 0;
  for (const auto& l : lines) {
    const i32 w = l.second * m.ave_w;
    if (w > widest) widest = w;
  }
  const i32 total_h = (i32)lines.size() * m.height;

  if (format & DT_CALCRECT_) {
    rc[2] = rc[0] + widest;
    rc[3] = rc[1] + total_h;
    char line[128];
    snprintf(line, sizeof(line),
             "user32: DrawText CALCRECT -> %dx%d (%zu line(s))", widest,
             total_h, lines.size());
    log_line(line);
    {
      char text_line[560];
      int pos = snprintf(text_line, sizeof(text_line), "user32: DrawText text: ");
      for (size_t i = 0; i < cleaned.size() && pos < (int)sizeof(text_line) - 2; ++i) {
        u16 ch = cleaned[i];
        text_line[pos++] = (ch >= 32 && ch < 127) ? (char)ch : (ch == 10 ? 32 : 63);
      }
      text_line[pos] = 0;
      log_line(text_line);
    }
    return total_h;
  }

  i32 y = rc[1];
  if ((format & DT_BOTTOM_) && (format & DT_SINGLELINE_))
    y = rc[3] - m.height;
  else if ((format & DT_VCENTER_) && (format & DT_SINGLELINE_))
    y = rc[1] + (rc[3] - rc[1] - m.height) / 2;

  int drawn = 0;
  for (const auto& l : lines) {
    i32 x = rc[0];
    const i32 w = l.second * m.ave_w;
    if (format & DT_CENTER_) x = rc[0] + (width - w) / 2;
    else if (format & DT_RIGHT_) x = rc[2] - w;
    if (l.second > 0)
      trt_raster::text(hdc, x, y, cleaned.data() + l.first, l.second, st);
    y += m.height;
    drawn += l.second;
  }
  char line[144];
  snprintf(line, sizeof(line),
           "user32: DrawText fmt=0x%x -> %d char(s), %zu line(s), %d px tall",
           format, drawn, lines.size(), total_h);
  log_line(line);
  return total_h;
}


int TRT_GUEST_ABI trt_SetBkMode(void* hdc, i32 mode) {
  if (mode == 1 || mode == 2) mf_rec_state_op(hdc, 2, mode, 0, 0);
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return 0;
  if (mode != 1 && mode != 2) {
    log_line("gdi32: SetBkMode -> 0 (mode must be TRANSPARENT(1) or OPAQUE(2))");
    return 0;
  }
  const i32 prev = st.bk_mode;
  st.bk_mode = mode;
  trt_user32_dc_set_text_state(hdc, &st);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SetBkMode mode=%d (prev=%d)", mode, prev);
  log_line(line);
  return prev;
}

int TRT_GUEST_ABI trt_GetBkMode(void* hdc) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return 0;
  return st.bk_mode;
}

u32 TRT_GUEST_ABI trt_SetTextColor(void* hdc, u32 color) {
  mf_rec_state_op(hdc, 1, (i32)color, 0, 0);
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // CLR_INVALID
  const u32 prev = st.text_color;
  st.text_color = color & 0x00FFFFFFu;
  trt_user32_dc_set_text_state(hdc, &st);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SetTextColor color=0x%06x (prev=0x%06x)",
           color & 0xFFFFFFu, prev);
  log_line(line);
  return prev;
}

u32 TRT_GUEST_ABI trt_SetBkColor(void* hdc, u32 color) {
  mf_rec_state_op(hdc, 0, (i32)color, 0, 0);
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // CLR_INVALID
  const u32 prev = st.bk_color;
  st.bk_color = color & 0x00FFFFFFu;
  trt_user32_dc_set_text_state(hdc, &st);
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SetBkColor color=0x%06x (prev=0x%06x)",
           color & 0xFFFFFFu, prev);
  log_line(line);
  return prev;
}

// TA_* flags a DC can hold. Anything outside this set is GDI_ERROR in real
// GDI, and a caller that trusted a stored bad value draws in the wrong place.
constexpr u32 GDI_TA_VALID = 0x000001FFu;

u32 TRT_GUEST_ABI trt_SetTextAlign(void* hdc, u32 flags) {
  mf_rec_state_op(hdc, 3, (i32)flags, 0, 0);
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // GDI_ERROR
  if (flags & ~GDI_TA_VALID) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SetTextAlign flags=0x%x -> GDI_ERROR (unknown TA_ bit)",
             flags);
    log_line(line);
    return (u32)-1;
  }
  const u32 prev = st.text_align;
  st.text_align = flags;
  trt_user32_dc_set_text_state(hdc, &st);
  return prev;
}

u32 TRT_GUEST_ABI trt_GetTextAlign(void* hdc) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // GDI_ERROR
  return st.text_align;
}

// Run 385 (TLOU pattern named SetMapperFlags/SetColorAdjustment/
// SetTextJustification os-fallback in 56 records): per-DC state setters
// stored in dc_selection, previous value returned, invalid DC answers
// GDI_ERROR/FALSE the way real GDI does. Text justification is recorded
// state (the raster text path does not spread break chars yet -- named
// here, not faked as applied).
u32 TRT_GUEST_ABI trt_SetMapperFlags(void* hdc, u32 flags) {
  if (!trt_user32_dc_is_valid(hdc)) return (u32)-1;  // GDI_ERROR
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return (u32)-1;
  const u32 prev = s->mapper_flags;
  s->mapper_flags = flags & 1u;
  return prev;
}
int TRT_GUEST_ABI trt_SetTextJustification(void* hdc, i32 extra, i32 breaks) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  s->just_extra = extra;
  s->just_breaks = breaks;
  return 1;
}
int TRT_GUEST_ABI trt_SetColorAdjustment(void* hdc, const void* adj) {
  if (!trt_user32_dc_is_valid(hdc) || !adj) return 0;
  u16 ca_size = 0;
  memcpy(&ca_size, adj, 2);
  if (ca_size != 24) return 0;  // caSize must be sizeof(COLORADJUSTMENT)
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  memcpy(s->color_adj, adj, 24);
  return 1;
}
int TRT_GUEST_ABI trt_GetColorAdjustment(void* hdc, void* adj) {
  if (!trt_user32_dc_is_valid(hdc) || !adj) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (s->color_adj[0] || s->color_adj[1]) {
    memcpy(adj, s->color_adj, 24);
  } else {
    // Documented defaults: caSize=24, CA_NEGATIVE off, illuminant D65
    // (10000), RGB gamma 25000, contrast/brightness/colorfulness 0,
    // red/green/blue 0 (COLORADJUSTMENT defaults).
    u8 def[24] = {};
    def[0] = 24;
    const u16 illum = 10000;
    memcpy(def + 4, &illum, 2);
    const u16 gamma = 25000;
    memcpy(def + 6, &gamma, 2);   // caRedGamma
    memcpy(def + 8, &gamma, 2);   // caGreenGamma
    memcpy(def + 10, &gamma, 2);  // caBlueGamma
    memcpy(adj, def, 24);
  }
  return 1;
}

// OBJ_* selectors GetCurrentObject accepts, answered from the real per-type
// selection (OBJ_PEN=1, OBJ_BRUSH=2, OBJ_PAL=5, OBJ_FONT=6, OBJ_BITMAP=7).
void* TRT_GUEST_ABI trt_GetCurrentObject(void* hdc, u32 type) {
  if (!trt_user32_dc_is_valid(hdc)) return nullptr;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return nullptr;
  switch (type) {
    case 1: return s->pen;
    case 2: return s->brush;
    case 5: return s->palette;
    case 6: return s->font;
    case 7: return s->bitmap;
    default:
      log_line("gdi32: GetCurrentObject -> NULL (type outside OBJ_PEN..OBJ_PAL)");
      return nullptr;
  }
}

int TRT_GUEST_ABI trt_GetObjectW(void* handle, int cap, void* out) {
  const u32 h = (u32)(uintptr_t)handle;
  // Handle stock font objects (OEM_FIXED_FONT=10, ANSI_FIXED_FONT=11, ANSI_VAR_FONT=12,
  // SYSTEM_FONT=13, DEVICE_DEFAULT_FONT=14, SYSTEM_FIXED_FONT=16, DEFAULT_GUI_FONT=17)
  if ((h >= 0x80000019u && h <= 0x8000001Eu) || h == 0x80000020u || h == 0x80000021u) {
    constexpr int k_logfontw_bytes = 92;
    if (!out) return k_logfontw_bytes;
    if (cap < k_logfontw_bytes) return 0;
    u8* d = (u8*)out;
    memset(d, 0, k_logfontw_bytes);
    *(i32*)(d + 0) = -12;  // lfHeight
    *(i32*)(d + 4) = 0;    // lfWidth
    *(i32*)(d + 16) = 400; // lfWeight (FW_NORMAL)
    d[23] = 1;             // lfCharSet (DEFAULT_CHARSET)
    d[26] = 5;             // lfQuality (CLEARTYPE_QUALITY)
    const wchar_t* face = L"Segoe UI";
    u16* dst_face = (u16*)(d + 28);
    for (int i = 0; face[i] && i < 31; ++i) dst_face[i] = (u16)face[i];
    return k_logfontw_bytes;
  }
  // Handle stock brush objects (WHITE_BRUSH..BLACK_BRUSH, NULL_BRUSH, DC_BRUSH)
  if ((h >= 0x80000010u && h <= 0x80000014u) || h == 0x80000005u || h == 0x80000022u) {
    struct win64_logbrush {
      u32 lbStyle;
      u32 lbColor;
      u64 lbHatch;
    };
    if (!out) return (int)sizeof(win64_logbrush);
    if (cap < (int)sizeof(win64_logbrush)) return 0;
    win64_logbrush* b = (win64_logbrush*)out;
    b->lbStyle = (h == 0x80000005u) ? 1 : 0;  // BS_HOLLOW / BS_SOLID
    b->lbColor = obj_color(handle, 0);
    b->lbHatch = 0;
    return (int)sizeof(win64_logbrush);
  }
  gdi_obj* o = obj_by_handle(h);
  if (!o) return 0;
  if (o->type == TRT_GDI_OBJ_BITMAP) {
    // Win64 BITMAP struct is 32 bytes: bmType(4), bmWidth(4), bmHeight(4),
    // bmWidthBytes(4), bmPlanes(2), bmBitsPixel(2), _pad(4), bmBits(8)
    struct win64_bitmap {
      i32 bmType; i32 bmWidth; i32 bmHeight; i32 bmWidthBytes;
      u16 bmPlanes; u16 bmBitsPixel; u32 _pad; void* bmBits;
    };
    static_assert(sizeof(win64_bitmap) == 32, "Win64 BITMAP size");
    if (!out) return 32;
    if (cap < 32) return 0;
    win64_bitmap* b = (win64_bitmap*)out;
    b->bmType = 0;
    b->bmWidth = o->bm_w;
    b->bmHeight = o->bm_h;
    b->bmWidthBytes = ((o->bm_w * o->bm_bpp + 31) / 32) * 4;
    b->bmPlanes = 1;
    b->bmBitsPixel = o->bm_bpp;
    b->_pad = 0;
    b->bmBits = o->bm_bits;
    return 32;
  }
  if (o->type == TRT_GDI_OBJ_FONT) {
    if (!out) return (int)LF_BYTES;
    if (cap < (int)LF_BYTES) return 0;
    memcpy(out, o->data, LF_BYTES);
    return (int)LF_BYTES;
  }
  if (o->type == TRT_GDI_OBJ_BRUSH) {
    struct win64_logbrush {
      u32 lbStyle;
      u32 lbColor;
      u64 lbHatch;
    };
    if (!out) return (int)sizeof(win64_logbrush);
    if (cap < (int)sizeof(win64_logbrush)) return 0;
    win64_logbrush* b = (win64_logbrush*)out;
    b->lbStyle = o->size ? 2u : 0u;  // BS_HATCHED / BS_SOLID
    b->lbColor = o->color;
    b->lbHatch = o->size ? o->data[0] : 0;
    return (int)sizeof(win64_logbrush);
  }
  return 0;
}

// GetObjectA: ANSI callers ask for LOGFONTA (60 bytes: the same 28-byte fixed
// part, lfFaceName[32] as bytes). Putty queries its font this way and a
// fail-visible 0 makes it fall back to bogus metrics.
int TRT_GUEST_ABI trt_GetObjectA(void* handle, int cap, void* out) {
  const u32 h = (u32)(uintptr_t)handle;
  if ((h >= 0x80000019u && h <= 0x8000001Eu) || h == 0x80000020u || h == 0x80000021u) {
    constexpr int k_logfonta_bytes = 60;
    if (!out) return k_logfonta_bytes;
    if (cap < k_logfonta_bytes) return 0;
    u8* d = (u8*)out;
    memset(d, 0, k_logfonta_bytes);
    *(i32*)(d + 0) = -12;  // lfHeight
    *(i32*)(d + 4) = 0;    // lfWidth
    *(i32*)(d + 16) = 400; // lfWeight
    d[23] = 1;             // lfCharSet
    d[26] = 5;             // lfQuality
    const char* face = "Segoe UI";
    for (int i = 0; face[i] && i < 31; ++i) d[28 + i] = (u8)face[i];
    return k_logfonta_bytes;
  }
  if ((h >= 0x80000010u && h <= 0x80000014u) || h == 0x80000005u || h == 0x80000022u) {
    return trt_GetObjectW(handle, cap, out);
  }
  gdi_obj* o = obj_by_handle(h);
  if (o && o->type == TRT_GDI_OBJ_BITMAP) return trt_GetObjectW(handle, cap, out);
  if (o && o->type == TRT_GDI_OBJ_FONT) {
    constexpr int k_logfonta_bytes = 60;
    if (!out) return k_logfonta_bytes;
    if (cap < k_logfonta_bytes) return 0;
    u8* d = (u8*)out;
    memset(d, 0, k_logfonta_bytes);
    memcpy(d, o->data, 28);
    const u16* face = (const u16*)(o->data + 28);
    for (int i = 0; i < 31 && face[i]; ++i) d[28 + i] = (u8)(face[i] & 0xFF);
    return k_logfonta_bytes;
  }
  log_line("gdi32: GetObjectA -> 0 (object query not implemented: fail-visible)");
  return 0;
}

// Measured from the selected font (see gdi_metrics): a 16 px cell is 8 px per
// character, a 32 px cell is 16, and a font created with lfWidth uses it.
// The rasterizer advances exactly ave_w per character, so extent ==
// sum(GetCharWidth) == painted pen travel. A NULL string with c > 0 or a
// negative count is FALSE (the old code measured any c blindly); the A
// forms count DBCS lead/trail pairs as ONE character under the active
// codepage, matching how ExtTextOutA decodes them.
static int gdi_count_chars_a(const char* str, int c) {
  int chars = 0;
  for (int i = 0; i < c; ++i) {
    ++chars;
    if (trt_cp_lead_byte(0 /*CP_ACP*/, (u8)str[i]) && i + 1 < c) ++i;
  }
  return chars;
}
static bool gdi_size_text(void* hdc, int chars, void* psizl) {
  if (!psizl || chars < 0) return false;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  i32* sz = (i32*)psizl;
  sz[0] = chars * m.ave_w;
  sz[1] = m.height;
  return true;
}

int TRT_GUEST_ABI trt_GetTextExtentPoint32W(void* hdc, const u16* lpString,
                                            int c, void* psizl) {
  if (c < 0 || (c > 0 && !lpString)) return 0;
  return gdi_size_text(hdc, c, psizl) ? 1 : 0;
}
int TRT_GUEST_ABI trt_GetTextExtentPoint32A(void* hdc, const char* lpString,
                                            int c, void* psizl) {
  if (c < 0 || (c > 0 && !lpString)) return 0;
  return gdi_size_text(hdc, lpString ? gdi_count_chars_a(lpString, c) : 0,
                       psizl) ? 1 : 0;
}
int TRT_GUEST_ABI trt_GetTextExtentPointW(void* hdc, const u16* lpString, int c,
                                          void* psizl) {
  return trt_GetTextExtentPoint32W(hdc, lpString, c, psizl);
}
int TRT_GUEST_ABI trt_GetTextExtentPointA(void* hdc, const char* lpString, int c,
                                          void* psizl) {
  return trt_GetTextExtentPoint32A(hdc, lpString, c, psizl);
}

// GetTextExtentExPoint*: fills the per-character extent array, the count that
// fits inside maxExtent, and the FULL string extent in psizl (real GDI leaves
// psizl unclipped, which is what apps use to size the scroll area). dx[i] is
// the cumulative extent through character i, consistent with GetCharWidth.
static int gdi_extent_ex(void* hdc, int chars, i32 max_extent, i32* fit,
                         i32* dx, void* psizl) {
  if (chars < 0) return 0;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  int n_fit = 0;
  for (int i = 0; i < chars; ++i) {
    const i32 upto = (i + 1) * m.ave_w;
    if (dx) dx[i] = upto;
    if (upto <= max_extent) n_fit = i + 1;
  }
  if (fit) *fit = n_fit;
  if (psizl) {
    i32* sz = (i32*)psizl;
    sz[0] = chars * m.ave_w;
    sz[1] = m.height;
  }
  return 1;
}

int TRT_GUEST_ABI trt_GetTextExtentExPointW(void* hdc, const u16* lpString, int c,
                                            i32 max_extent, i32* lpnFit,
                                            i32* lpnDx, void* psizl) {
  if (c < 0 || (c > 0 && !lpString)) return 0;
  return gdi_extent_ex(hdc, c, max_extent, lpnFit, lpnDx, psizl);
}
int TRT_GUEST_ABI trt_GetTextExtentExPointA(void* hdc, const char* lpString, int c,
                                            i32 max_extent, i32* lpnFit,
                                            i32* lpnDx, void* psizl) {
  if (c < 0 || (c > 0 && !lpString)) return 0;
  // dx is per CHARACTER for DBCS too, so count pairs once.
  return gdi_extent_ex(hdc, lpString ? gdi_count_chars_a(lpString, c) : 0,
                       max_extent, lpnFit, lpnDx, psizl);
}

// GetCharWidth*: one advance per character in [first, last].
static int gdi_char_widths(void* hdc, u32 first, u32 last, i32* buf) {
  if (!buf) return 0;
  if (last < first) return 0;
  if (last - first > 0xFFFFu) return 0;  // no font has >64K glyph slots
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  for (u32 ch = first; ch <= last; ++ch) buf[ch - first] = m.ave_w;
  return 1;
}
int TRT_GUEST_ABI trt_GetCharWidth32W(void* hdc, u32 first, u32 last,
                                      i32* buf) {
  return gdi_char_widths(hdc, first, last, buf);
}
int TRT_GUEST_ABI trt_GetCharWidth32A(void* hdc, u32 first, u32 last,
                                      i32* buf) {
  return gdi_char_widths(hdc, first, last, buf);
}
int TRT_GUEST_ABI trt_GetCharWidthW(void* hdc, u32 first, u32 last, i32* buf) {
  return gdi_char_widths(hdc, first, last, buf);
}
int TRT_GUEST_ABI trt_GetCharWidthA(void* hdc, u32 first, u32 last, i32* buf) {
  return gdi_char_widths(hdc, first, last, buf);
}

// GetCharABCWidthsFloat*: ABCFLOAT is three floats (a, b, c) per character.
// The model font has no side bearings, so a and c are zero and b is the advance.
static int gdi_abc_float(void* hdc, u32 first, u32 last, float* out) {
  if (!out) return 0;
  if (last < first) return 0;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  for (u32 ch = first; ch <= last; ++ch) {
    out[(ch - first) * 3 + 0] = 0.0f;
    out[(ch - first) * 3 + 1] = (float)m.ave_w;
    out[(ch - first) * 3 + 2] = 0.0f;
  }
  return 1;
}
int TRT_GUEST_ABI trt_GetCharABCWidthsFloatW(void* hdc, u32 first, u32 last,
                                             void* out) {
  return gdi_abc_float(hdc, first, last, (float*)out);
}
int TRT_GUEST_ABI trt_GetCharABCWidthsFloatA(void* hdc, u32 first, u32 last,
                                             void* out) {
  return gdi_abc_float(hdc, first, last, (float*)out);
}

// GetTextMetrics*: TEXTMETRICW is 60 bytes, TEXTMETRICA 56. Layout:
// 11 LONGs (height..digitizedAspectY), then tmFirstChar/tmLastChar/
// tmDefaultChar/tmBreakChar (WCHAR in W, BYTE in A), then tmItalic,
// tmUnderlined, tmStruckOut, tmPitchAndFamily, tmCharSet. The old code
// wrote tmCharSet at the LAST byte (padding) and left weight/first/last/
// default/break/pitch zero -- a caller reading tmCharSet got ANSI by
// accident and tmMaxCharWidth double the real advance.
static void gdi_fill_text_metrics(void* hdc, void* lptm, bool wide) {
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  const size_t bytes = wide ? 60 : 56;
  memset(lptm, 0, bytes);
  i32* tm = (i32*)lptm;
  tm[0] = m.height;       // tmHeight
  tm[1] = m.ascent;       // tmAscent
  tm[2] = m.descent;      // tmDescent
  tm[3] = 0;              // tmInternalLeading (cell == em box here)
  tm[4] = 0;              // tmExternalLeading
  tm[5] = m.ave_w;        // tmAveCharWidth
  tm[6] = m.max_w;        // tmMaxCharWidth (== ave: monospace cell)
  tm[7] = m.weight;       // tmWeight
  tm[8] = 0;              // tmOverhang
  tm[9] = 96;             // tmDigitizedAspectX
  tm[10] = 96;            // tmDigitizedAspectY
  u8* b = (u8*)lptm;
  if (wide) {
    *(u16*)(b + 44) = 0x0020;  // tmFirstChar (embedded coverage start)
    *(u16*)(b + 46) = 0x00FF;  // tmLastChar (Latin-1 end)
    *(u16*)(b + 48) = 0x003F;  // tmDefaultChar '?'
    *(u16*)(b + 50) = 0x0020;  // tmBreakChar
    b[52] = m.italic ? 1 : 0;
    b[53] = m.underline ? 1 : 0;
    b[54] = m.strikeout ? 1 : 0;
    // tmPitchAndFamily: TMPF_FIXED_PITCH bit is INVERTED (set means
    // variable); family is the high nibble of lfPitchAndFamily.
    b[55] = (u8)((m.pitch_family & 0xF0u) |
                 ((m.pitch_family & 0x03u) == 2 ? 0x01u : 0x00u));
    b[56] = (u8)m.charset;     // tmCharSet (physical)
  } else {
    b[44] = 0x20;
    b[45] = 0xFF;
    b[46] = 0x3F;
    b[47] = 0x20;
    b[48] = m.italic ? 1 : 0;
    b[49] = m.underline ? 1 : 0;
    b[50] = m.strikeout ? 1 : 0;
    b[51] = (u8)((m.pitch_family & 0xF0u) |
                 ((m.pitch_family & 0x03u) == 2 ? 0x01u : 0x00u));
    b[52] = (u8)m.charset;
  }
}

int TRT_GUEST_ABI trt_GetTextMetricsW(void* hdc, void* lptm) {
  if (!lptm) return 0;
  gdi_fill_text_metrics(hdc, lptm, true);
  return 1;
}
int TRT_GUEST_ABI trt_GetTextMetricsA(void* hdc, void* lptm) {
  if (!lptm) return 0;
  gdi_fill_text_metrics(hdc, lptm, false);
  return 1;
}

// GetCharacterPlacementW: fills GCP_RESULTSW fields the caller provided.
// Layout (x64, 64 bytes): lStructSize(4+4 pad), lpOutString, lpOrder, lpDx,
// lpCaretPos, lpClass, lpGlyphs, nGlyphs(4), nMaxFit(4). The embedded
// face is LTR Latin-1 with no shaping: order is identity, class is
// GCPCLASS_LATIN (1) for covered chars and GCPCLASS_LATINNUMBER-free
// neutral (0) otherwise, glyphs are the embedded glyph slots (0xFFFF
// for uncovered). Scripts needing shaping (Arabic/Hebrew/Indic/Thai)
// are NOT shaped -- named in the log, identity order returned.
int TRT_GUEST_ABI trt_GetCharacterPlacementW(void* hdc, const u16* lpString,
                                             int nCount, int nMaxExtent,
                                             void* lpResults, u32 flags) {
  (void)flags;
  if (!lpResults || nCount < 0 || (nCount > 0 && !lpString)) return 0;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  u8* r = (u8*)lpResults;
  u16* lp_out = *(u16**)(r + 8);
  u32* lp_order = *(u32**)(r + 16);
  i32* lp_dx = *(i32**)(r + 24);
  i32* lp_caret = *(i32**)(r + 32);
  u8* lp_class = *(u8**)(r + 40);
  u16* lp_glyphs = *(u16**)(r + 48);
  bool needs_shaping = false;
  for (int i = 0; i < nCount; ++i) {
    const u16 ch = lpString[i];
    if (lp_out) lp_out[i] = ch;
    if (lp_order) lp_order[i] = (u32)i;
    if (lp_dx) lp_dx[i] = (i + 1) * m.ave_w;
    if (lp_caret) lp_caret[i] = i * m.ave_w;
    const bool covered = (ch >= 0x20 && ch <= 0x7E) ||
                         (ch >= 0xA0 && ch <= 0xFF);
    if (lp_class) lp_class[i] = covered ? 1 : 0;  // GCPCLASS_LATIN / neutral
    if (lp_glyphs) {
      // Embedded glyph slot: 0x20..0x7E -> 0..94, 0xA0..0xFF -> 95..190.
      lp_glyphs[i] = (ch >= 0x20 && ch <= 0x7E) ? (u16)(ch - 0x20)
                     : (ch >= 0xA0 && ch <= 0xFF) ? (u16)(95 + ch - 0xA0)
                                                  : (u16)0xFFFF;
    }
    if ((ch >= 0x0590 && ch <= 0x08FF) ||  // Hebrew/Arabic
        (ch >= 0x0900 && ch <= 0x0E7F))    // Indic/Thai
      needs_shaping = true;
  }
  if (needs_shaping) {
    static bool named = false;
    if (!named) {
      named = true;
      log_line("gdi32: GetCharacterPlacementW: complex-script shaping "
               "not implemented (identity order, no bidi/reordering)");
    }
  }
  int fit = nCount;
  if (nMaxExtent > 0) {
    fit = 0;
    while (fit < nCount && (fit + 1) * m.ave_w <= nMaxExtent) ++fit;
  }
  *(u32*)(r + 56) = (u32)nCount;  // nGlyphs
  *(i32*)(r + 60) = fit;          // nMaxFit
  return nCount * m.ave_w;
}

// TranslateCharsetInfo: real charset <-> codepage table. Unknown input is a
// named FALSE, never a guessed codepage.
struct charset_cp {
  u32 charset;
  u32 codepage;
};
static const charset_cp k_charset_cp[] = {
    {0, 1252},    // ANSI_CHARSET
    {2, 1252},    // SYMBOL_CHARSET (no distinct ACP; Windows maps to 1252)
    {128, 932},   // SHIFTJIS_CHARSET
    {129, 949},   // HANGUL_CHARSET
    {134, 936},   // GB2312_CHARSET
    {136, 950},   // CHINESEBIG5_CHARSET
    {161, 1253},  // GREEK_CHARSET
    {162, 1254},  // TURKISH_CHARSET
    {163, 1258},  // VIETNAMESE_CHARSET
    {177, 1255},  // HEBREW_CHARSET
    {178, 1256},  // ARABIC_CHARSET
    {186, 1257},  // BALTIC_CHARSET
    {204, 1251},  // RUSSIAN_CHARSET
    {222, 874},   // THAI_CHARSET
    {238, 1250},  // EASTEUROPE_CHARSET
    {255, 437},   // OEM_CHARSET
};

int TRT_GUEST_ABI trt_TranslateCharsetInfo(void* lpSrc, void* lpCs,
                                           u32 dwFlags) {
  if (!lpCs) return 0;
  const u32 src = (u32)(uintptr_t)lpSrc;  // value, not a pointer, for TCI_SRC*
  u32 charset = 0, codepage = 0;
  bool found = false;
  if (dwFlags == 1) {  // TCI_SRCCHARSET
    charset = src & 0xFFu;
    for (const charset_cp& e : k_charset_cp)
      if (e.charset == charset) { codepage = e.codepage; found = true; break; }
  } else if (dwFlags == 2) {  // TCI_SRCCODEPAGE
    for (const charset_cp& e : k_charset_cp)
      if (e.codepage == (src & 0xFFFFu)) {
        charset = e.charset;
        codepage = e.codepage;
        found = true;
        break;
      }
  } else {
    log_line("gdi32: TranslateCharsetInfo -> FALSE (only TCI_SRCCHARSET/"
             "TCI_SRCCODEPAGE are implemented)");
    return 0;
  }
  if (!found) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: TranslateCharsetInfo -> FALSE (no codepage for %s 0x%x)",
             dwFlags == 1 ? "charset" : "codepage", src);
    log_line(line);
    return 0;
  }
  // CHARSETINFO (32 bytes on x64): ciCharset, ciACP, FONTSIGNATURE fs.
  memset(lpCs, 0, 32);
  u32* ci = (u32*)lpCs;
  ci[0] = charset;
  ci[1] = codepage;
  return 1;
}

// Clip rectangles: these now govern the DC's raster surface, so drawing
// outside the clip really is discarded.
int TRT_GUEST_ABI trt_IntersectClipRect(void* hdc, i32 l, i32 t, i32 r,
                                        i32 b) {
  mf_rec_clip_rect(hdc, true, l, t, r, b);
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  bool empty = (r <= l || b <= t);
  if (empty) {
    // Intersecting with an empty rect empties the clip; the old code
    // returned NULLREGION while leaving the clip untouched.
    trt_raster::clip_rect_op(hdc, l, t, l, t, trt_raster::clip_op::intersect);
  } else {
    trt_raster::intersect_clip(hdc, l, t, r, b, &empty);
  }
  char line[128];
  snprintf(line, sizeof(line),
           "gdi32: IntersectClipRect (%d,%d)-(%d,%d) -> %s", l, t, r, b,
           empty ? "NULLREGION" : "SIMPLEREGION");
  log_line(line);
  if (empty) return 1;  // NULLREGION
  const int type = trt_raster::clip_region_type(hdc);
  return type > 0 ? type : 2;
}

int TRT_GUEST_ABI trt_ExcludeClipRect(void* hdc, i32 l, i32 t, i32 r, i32 b) {
  mf_rec_clip_rect(hdc, false, l, t, r, b);
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  // Real exclusion: the excluded rectangle becomes a hole in the
  // per-pixel clip mask; painting there is discarded.
  const int type = trt_raster::clip_rect_op(
      hdc, l, t, r, b, trt_raster::clip_op::diff);
  char line[160];
  snprintf(line, sizeof(line), "gdi32: ExcludeClipRect (%d,%d)-(%d,%d) -> %s",
           l, t, r, b,
           type == 1 ? "NULLREGION"
                     : type == 3 ? "COMPLEXREGION" : "SIMPLEREGION");
  log_line(line);
  return type < 0 ? 0 : type;
}

int TRT_GUEST_ABI trt_UnrealizeObject(void* hobj) {
  const u32 h = (u32)(uintptr_t)hobj;
  if ((h & 0xFFFF0000u) == 0x80000000u) return 1;  // stock objects: TRUE
  log_line("gdi32: UnrealizeObject(non-stock) -> FALSE (no realized palettes)");
  return 0;
}

int TRT_GUEST_ABI trt_UpdateColors(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  return 1;  // palette entries already resolved at blend time; nothing pending
}
// ---- text: rasterized into the DC surface -------------------------------
// ANSI strings widen 1:1 to UTF-16 code units (CP1252 range) and share the W
// path, so both surfaces paint identical pixels.
static int textout_w(void* hdc, int x, int y, const u16* lpString, int c) {
  if (lpString && c > 0) mf_rec_text(hdc, x, y, lpString, c, 0, nullptr, nullptr);
  if (!trt_user32_dc_is_valid(hdc) || !lpString) {
    log_line("gdi32: TextOutW -> FALSE (not a user32 DC, or NULL string)");
    return 0;
  }
  if (c < 0) {  // -1 means NUL-terminated, per the GDI contract
    c = 0;
    while (lpString[c]) ++c;
  }
  if (c == 0) return 1;  // empty string: TRUE, nothing to draw
  trt_raster::text_style st;
  fill_text_style(hdc, &st);
  const int n = trt_raster::text(hdc, x, y, lpString, c, st);
  if (n < 0) {
    log_line("gdi32: TextOutW -> FALSE (no raster surface for this DC)");
    return 0;
  }
  char line[176];
  snprintf(line, sizeof(line),
           "gdi32: TextOutW c=%d cell=%dx%d bg=%s at (%d,%d) -> "
           "%d px drawn",
           c, st.advance, st.height, st.bk_mode == 2 ? "opaque" : "transparent",
           x, y, n * st.advance * st.height);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_TextOutW(void* hdc, int x, int y, const u16* lpString, int c) {
  return textout_w(hdc, x, y, lpString, c);
}

int TRT_GUEST_ABI trt_TextOutA(void* hdc, int x, int y, const char* lpString, int c) {
  if (!lpString) {
    log_line("gdi32: TextOutA -> FALSE (NULL string)");
    return 0;
  }
  if (c < 0) {
    c = 0;
    while (lpString[c]) ++c;
  }
  if (c > 4096) c = 4096;
  u16 stack_buf[256];
  u16* wide = c <= 256 ? stack_buf : (u16*)malloc(sizeof(u16) * ((size_t)c + 1));
  if (!wide) return 0;
  for (int i = 0; i < c; ++i) wide[i] = (u16)(u8)lpString[i];
  const int rc = textout_w(hdc, x, y, wide, c);
  if (wide != stack_buf) free(wide);
  return rc;
}

int TRT_GUEST_ABI trt_ExtTextOutW(void* hdc, int x, int y, u32 options,
                                  const void* lprect, const u16* lpString,
                                  u32 c, const int* lpDx) {
  if (lpString) mf_rec_text(hdc, x, y, lpString, (int)c, options, (const i32*)lprect, lpDx);
  if (!trt_user32_dc_is_valid(hdc) || !lpString) {
    log_line("gdi32: ExtTextOutW -> FALSE (not a user32 DC, or NULL string)");
    return 0;
  }
  if (c == (u32)-1) {
    c = 0;
    while (lpString[c]) ++c;
  }
  if (c > 4096) c = 4096;
  constexpr u32 k_ETO_OPAQUE = 0x0002u;
  constexpr u32 k_ETO_CLIPPED = 0x0004u;
  trt_raster::text_style st;
  fill_text_style(hdc, &st);

  // k_ETO_OPAQUE fills the lprect with the background colour before the text,
  // which is how controls repaint a label cell.
  if ((options & k_ETO_OPAQUE) && lprect) {
    const i32* r = (const i32*)lprect;
    trt_raster::fill(hdc, r[0], r[1], r[2], r[3], st.bg);
  }

  // lpDx carries per-character advances; the raster takes cumulative pen
  // positions, so accumulate a bounded copy.
  std::vector<i32> cum;
  if (lpDx && c) {
    cum.resize(c);
    i32 acc = 0;
    for (u32 i = 0; i < c; ++i) {
      acc += lpDx[i];
      cum[i] = acc;
    }
    st.dx = cum.data();
  }

  // k_ETO_CLIPPED confines drawing to lprect for this call only.
  i32 saved[4] = {0, 0, 0, 0};
  const bool have_clip = trt_raster::clip_box(hdc, &saved[0], &saved[1],
                                             &saved[2], &saved[3]);
  if ((options & k_ETO_CLIPPED) && lprect) {
    const i32* r = (const i32*)lprect;
    bool empty = false;
    if (have_clip) trt_raster::intersect_clip(hdc, r[0], r[1], r[2], r[3], &empty);
  }

  const int n = trt_raster::text(hdc, x, y, lpString, (int)c, st);

  if ((options & k_ETO_CLIPPED) && lprect && have_clip)
    trt_raster::set_clip(hdc, saved[0], saved[1], saved[2], saved[3]);

  if (n < 0) {
    log_line("gdi32: ExtTextOutW -> FALSE (no raster surface for this DC)");
    return 0;
  }
  char line[176];
  snprintf(line, sizeof(line),
           "gdi32: ExtTextOutW c=%u opts=0x%x cell=%dx%d at (%d,%d) -> "
           "%d px drawn",
           c, options, st.advance, st.height, x, y,
           n * st.advance * st.height);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_ExtTextOutA(void* hdc, int x, int y, u32 options,
                                  const void* lprect, const char* lpString,
                                  u32 c, const int* lpDx) {
  if (!lpString) return 0;
  if (c == (u32)-1) {
    c = 0;
    while (lpString[c]) ++c;
  }
  if (c > 4096) c = 4096;
  u16 stack_buf[256];
  u16* wide = c <= 256 ? stack_buf : (u16*)malloc(sizeof(u16) * ((size_t)c + 1));
  if (!wide) return 0;
  for (u32 i = 0; i < c; ++i) wide[i] = (u16)(u8)lpString[i];
  const int rc = trt_ExtTextOutW(hdc, x, y, options, lprect, wide, c, lpDx);
  if (wide != stack_buf) free(wide);
  return rc;
}

// GetOutlineTextMetricsA: OUTLINETEXTMETRICA is byte-compatible with the W
// struct for every field the model font fills, so this is the W path.
int TRT_GUEST_ABI trt_GetOutlineTextMetricsA(void* hdc, u32 cb_size,
                                             void* otm);

// ---- AddFontResource: load a real font file through the VFS -------------
// The old stubs returned 1 for any non-NULL name, including files that
// do not exist, and registered nothing -- EnumFontFamilies could never
// see the font and CreateFont fell back silently. Now the file is
// resolved through the VFS, parsed as sfnt (TTF/OTF/TTC), and its
// family name(s) from the 'name' table join the font registry.
// Glyph rendering still uses the embedded face (no TTF rasterizer in
// the bridge; named in the log), so metrics stay the LOGFONT cell --
// but presence, enumeration and fallback are truthful. .fon bitmap
// fonts and non-sfnt files fail named with 0.
struct sfnt_face {
  std::string family;
  std::string style;
  u8 charset = 0;
};
static u16 sfnt_be16(const u8* b) { return (u16)((b[0] << 8) | b[1]); }
static u32 sfnt_be32(const u8* b) {
  return ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3];
}
static bool sfnt_parse_one(const u8* d, size_t n, size_t base,
                           sfnt_face* out) {
  if (base + 12 > n) return false;
  const u32 magic = sfnt_be32(d + base);
  if (magic != 0x00010000u && magic != 0x4F54544Fu /*OTTO*/ &&
      magic != 0x74727565u /*true*/ && magic != 0x74797031u /*typ1*/)
    return false;
  const u16 num_tables = sfnt_be16(d + base + 4);
  size_t name_off = 0, name_len = 0, os2_off = 0, os2_len = 0;
  for (u16 i = 0; i < num_tables; ++i) {
    const size_t rec = base + 12 + (size_t)i * 16;
    if (rec + 16 > n) return false;
    const u32 tag = sfnt_be32(d + rec);
    const u32 off = sfnt_be32(d + rec + 8);
    const u32 len = sfnt_be32(d + rec + 12);
    if (tag == 0x6E616D65u /*name*/) { name_off = off; name_len = len; }
    if (tag == 0x4F532F32u /*OS/2*/) { os2_off = off; os2_len = len; }
  }
  if (!name_off || name_off + name_len > n || name_len < 6) return false;
  const u8* nm = d + name_off;
  const u16 count = sfnt_be16(nm + 2);
  const u16 storage = sfnt_be16(nm + 4);
  std::string family, typo_family, style;
  int best_family_score = -1, best_typo_score = -1, best_style_score = -1;
  for (u16 i = 0; i < count; ++i) {
    const size_t rec = 6 + (size_t)i * 12;
    if (rec + 12 > name_len) break;
    const u16 platform = sfnt_be16(nm + rec);
    const u16 encoding = sfnt_be16(nm + rec + 2);
    const u16 name_id = sfnt_be16(nm + rec + 6);
    const u16 len = sfnt_be16(nm + rec + 8);
    const u16 off = sfnt_be16(nm + rec + 10);
    if (name_id != 1 && name_id != 2 && name_id != 16) continue;
    if ((size_t)storage + off + len > name_len) continue;
    const u8* str = nm + storage + off;
    std::string val;
    int score = 0;
    if ((platform == 3 && (encoding == 1 || encoding == 10)) ||
        platform == 0) {
      score = 2;  // UTF-16BE, preferred
      for (u16 k = 0; k + 1 < len; k += 2) {
        const u16 c = sfnt_be16(str + k);
        if (c < 0x80) val.push_back((char)c);
        else if (c < 0x800) {
          val.push_back((char)(0xC0 | (c >> 6)));
          val.push_back((char)(0x80 | (c & 0x3F)));
        } else {
          val.push_back((char)(0xE0 | (c >> 12)));
          val.push_back((char)(0x80 | ((c >> 6) & 0x3F)));
          val.push_back((char)(0x80 | (c & 0x3F)));
        }
      }
    } else if (platform == 1) {
      score = 1;  // MacRoman: ASCII subset is exact, high bytes kept raw
      for (u16 k = 0; k < len; ++k) val.push_back((char)str[k]);
    } else {
      continue;
    }
    if (val.empty()) continue;
    if (name_id == 16 && score > best_typo_score) {
      typo_family = val; best_typo_score = score;
    } else if (name_id == 1 && score > best_family_score) {
      family = val; best_family_score = score;
    } else if (name_id == 2 && score > best_style_score) {
      style = val; best_style_score = score;
    }
  }
  out->family = !typo_family.empty() ? typo_family : family;
  out->style = style;
  if (out->family.empty()) return false;
  // Charset from OS/2 ulCodePageRange1 (offset 78 in OS/2 v1+).
  out->charset = 0;
  if (os2_off && os2_len >= 86 && os2_off + os2_len <= n) {
    const u32 cpr = sfnt_be32(d + os2_off + 78);
    struct { int bit; u8 charset; } k_map[] = {
        {17, 128},  // 932 ShiftJIS
        {18, 134},  // 936 GB2312
        {19, 129},  // 949 Hangul
        {20, 136},  // 950 Big5
        {2, 204},   // 1251 Russian
        {1, 238},   // 1250 EastEurope
        {3, 161},   // 1253 Greek
        {4, 162},   // 1254 Turkish
        {5, 177},   // 1255 Hebrew
        {6, 178},   // 1256 Arabic
        {7, 186},   // 1257 Baltic
        {8, 163},   // 1258 Vietnamese
        {16, 222},  // 874 Thai
        {0, 0},     // 1252 ANSI
    };
    for (auto& e : k_map)
      if (cpr & (1u << e.bit)) { out->charset = e.charset; break; }
  }
  return true;
}
static int sfnt_parse_all(const u8* d, size_t n,
                          std::vector<sfnt_face>* faces) {
  if (!d || n < 12) return 0;
  if (sfnt_be32(d) == 0x74746366u /*ttcf*/) {
    const u32 num = sfnt_be32(d + 8);
    if (num == 0 || num > 64 || 12 + (size_t)num * 4 > n) return 0;
    int ok = 0;
    for (u32 i = 0; i < num; ++i) {
      sfnt_face f;
      if (sfnt_parse_one(d, n, sfnt_be32(d + 12 + (size_t)i * 4), &f)) {
        faces->push_back(f);
        ++ok;
      }
    }
    return ok;
  }
  sfnt_face f;
  if (!sfnt_parse_one(d, n, 0, &f)) return 0;
  faces->push_back(f);
  return 1;
}

// Resolve + read a guest font file. Relative paths fall back to the
// host cwd like the metafile path (offline harness).
static bool font_read_guest_file(const u16* guest, std::vector<u8>* out) {
  char host[1024];
  bool resolved =
      trt_vfs_resolve_utf16_rw(guest, 0, host, sizeof(host)) == 0;
  if (!resolved) {
    std::string narrow;
    for (int i = 0; guest[i]; ++i) {
      if (guest[i] > 127) return false;
      narrow.push_back(guest[i] == '\\' ? '/' : (char)guest[i]);
    }
    if (narrow.empty() || narrow[0] == '/' ||
        narrow.find("..") != std::string::npos ||
        narrow.find(':') != std::string::npos)
      return false;
    snprintf(host, sizeof(host), "%s", narrow.c_str());
  }
  FILE* f = fopen(host, "rb");
  if (!f) return false;
  out->clear();
  u8 buf[8192];
  size_t got;
  while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
    out->insert(out->end(), buf, buf + got);
    if (out->size() > (64u << 20)) { fclose(f); return false; }
  }
  fclose(f);
  return !out->empty();
}

static int font_add_resource_w(const u16* name, u32 fl) {
  if (!name || !name[0]) return 0;
  const std::string guest = font_utf16_to_utf8(name, 512);
  std::vector<u8> bytes;
  if (!font_read_guest_file(name, &bytes)) {
    char line[384];
    snprintf(line, sizeof(line),
             "gdi32: AddFontResource('%s') -> 0 (file not found via VFS)",
             guest.c_str());
    log_line(line);
    return 0;
  }
  std::vector<sfnt_face> faces;
  const int n = sfnt_parse_all(bytes.data(), bytes.size(), &faces);
  if (n == 0) {
    char line[384];
    snprintf(line, sizeof(line),
             "gdi32: AddFontResource('%s') -> 0 (not an sfnt TTF/OTF/TTC "
             "font; .fon bitmap fonts not implemented)",
             guest.c_str());
    log_line(line);
    return 0;
  }
  const bool enumerable = (fl & 0x20u /*FR_NOT_ENUM*/) == 0;
  int added = 0;
  for (const auto& f : faces)
    added += font_register_added(f.family, f.style, guest, f.charset,
                                 enumerable);
  char line[512];
  snprintf(line, sizeof(line),
           "gdi32: AddFontResource('%s') -> %d font(s), family '%s' "
           "registered (glyphs render with embedded face; no TTF "
           "rasterizer)",
           guest.c_str(), added, faces[0].family.c_str());
  log_line(line);
  return added;
}
static int font_remove_resource_w(const u16* name) {
  if (!name || !name[0]) return 0;
  const std::string guest = font_utf16_to_utf8(name, 512);
  if (font_unregister_source(guest) < 0) {
    char line[384];
    snprintf(line, sizeof(line),
             "gdi32: RemoveFontResource('%s') -> FALSE (never added)",
             guest.c_str());
    log_line(line);
    return 0;
  }
  return 1;
}
static bool font_widen_a(const char* name, u16* out, int cap) {
  if (!name || !name[0]) return false;
  if (trt_cp_mb_to_wide(0 /*CP_ACP*/, 0, name, -1, out, cap) > 0)
    return true;
  int i = 0;
  for (; name[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)name[i];
  out[i] = 0;
  return i > 0;
}

int TRT_GUEST_ABI trt_AddFontResourceExW(const u16* name, u32 fl, void* res) {
  (void)res;
  return font_add_resource_w(name, fl);
}
int TRT_GUEST_ABI trt_RemoveFontResourceExW(const u16* name, u32 fl,
                                            void* pdv) {
  (void)fl; (void)pdv;
  return font_remove_resource_w(name);
}
int TRT_GUEST_ABI trt_AddFontResourceW(const u16* name) {
  return font_add_resource_w(name, 0);
}
int TRT_GUEST_ABI trt_RemoveFontResourceW(const u16* name) {
  return font_remove_resource_w(name);
}
int TRT_GUEST_ABI trt_AddFontResourceA(const char* name) {
  u16 w[512] = {};
  return font_widen_a(name, w, 512) ? font_add_resource_w(w, 0) : 0;
}
int TRT_GUEST_ABI trt_RemoveFontResourceA(const char* name) {
  u16 w[512] = {};
  return font_widen_a(name, w, 512) ? font_remove_resource_w(w) : 0;
}

// GetFontResourceInfoW(filename, *size, buffer, type): OpenTTD probes a
// font file before adding it. GFRI_DESCRIPTION=1 (WCHAR description,
// family + style), GFRI_LOGFONTS=2 (LOGFONTW array), GFRI_NUMFONTS=3
// (DWORD count). *size is in/out bytes. Real sfnt parse via the same
// path as AddFontResource; missing/non-sfnt file -> FALSE.
int TRT_GUEST_ABI trt_GetFontResourceInfoW(const u16* name, u32* size,
                                           void* buffer, u32 type) {
  if (!name || !name[0] || !size) return 0;
  std::vector<u8> bytes;
  if (!font_read_guest_file(name, &bytes)) return 0;
  std::vector<sfnt_face> faces;
  const int n = sfnt_parse_all(bytes.data(), bytes.size(), &faces);
  if (n == 0) return 0;
  if (type == 3 /*GFRI_NUMFONTS*/) {
    if (*size < 4 || !buffer) { *size = 4; return buffer ? 0 : 1; }
    *(u32*)buffer = (u32)n;
    *size = 4;
    return 1;
  }
  if (type == 1 /*GFRI_DESCRIPTION*/) {
    std::string desc = faces[0].family;
    if (!faces[0].style.empty()) desc += " " + faces[0].style;
    const u32 need = (u32)(desc.size() + 1) * 2;
    if (!buffer || *size < need) { *size = need; return buffer ? 0 : 1; }
    u16* out = (u16*)buffer;
    for (size_t i = 0; i < desc.size(); ++i) out[i] = (u16)(u8)desc[i];
    out[desc.size()] = 0;
    *size = need;
    return 1;
  }
  if (type == 2 /*GFRI_LOGFONTS*/) {
    const u32 lf_size = 92;  // sizeof(LOGFONTW)
    const u32 need = lf_size * (u32)n;
    if (!buffer || *size < need) { *size = need; return buffer ? 0 : 1; }
    for (int i = 0; i < n; ++i) {
      u8* lf = (u8*)buffer + (size_t)i * lf_size;
      memset(lf, 0, lf_size);
      lf[23] = faces[i].charset;  // lfCharSet offset in LOGFONTW
      u16* face = (u16*)(lf + 28);  // lfFaceName[32]
      const std::string& fam = faces[i].family;
      size_t k = 0;
      for (; k < fam.size() && k < 31; ++k) face[k] = (u16)(u8)fam[k];
      face[k] = 0;
    }
    *size = need;
    return 1;
  }
  return 0;
}

// ---- EnumFontFamiliesExW: real callbacks over the registry --------------
// Callback: int CALLBACK(const ENUMLOGFONTEXW*, const NEWTEXTMETRICEXW*,
// DWORD FontType, LPARAM). Enumeration stops when it returns 0; the
// API returns the last callback value. Filter: lfFaceName empty = all
// families; lfCharSet DEFAULT_CHARSET(1) = any charset; pitch/family
// bits filter when set. FR_NOT_ENUM fonts are skipped.
static void font_fill_logfont_w(u8* lf, const font_face_entry& e) {
  memset(lf, 0, LF_BYTES);
  *(i32*)(lf + 0) = -16;
  *(i32*)(lf + 16) = 400;
  lf[23] = e.charset;
  lf[27] = e.pitch_family;
  u16* face = (u16*)(lf + 28);
  // Family is UTF-8; decode for the W struct.
  int o = 0;
  for (size_t i = 0; i < e.family.size() && o < 31;) {
    const u8 c = (u8)e.family[i];
    u32 cp = c;
    int len = 1;
    if ((c & 0xE0) == 0xC0 && i + 1 < e.family.size()) {
      cp = ((c & 0x1F) << 6) | ((u8)e.family[i + 1] & 0x3F); len = 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < e.family.size()) {
      cp = ((c & 0x0F) << 12) | (((u8)e.family[i + 1] & 0x3F) << 6) |
           ((u8)e.family[i + 2] & 0x3F);
      len = 3;
    }
    face[o++] = (u16)(cp <= 0xFFFF ? cp : 0xFFFD);
    i += (size_t)len;
  }
}
static void font_fill_textmetric_for(u8* tm, bool wide,
                                     const font_face_entry& e) {
  // 16px cell metrics, same model as gdi_metrics at lfHeight=-16.
  memset(tm, 0, wide ? 60 : 56);
  i32* t = (i32*)tm;
  t[0] = 16; t[1] = 13; t[2] = 3; t[5] = 8; t[6] = 8; t[7] = 400;
  t[9] = 96; t[10] = 96;
  if (wide) {
    *(u16*)(tm + 44) = 0x20; *(u16*)(tm + 46) = 0xFF;
    *(u16*)(tm + 48) = 0x3F; *(u16*)(tm + 50) = 0x20;
    tm[55] = (u8)((e.pitch_family & 0xF0u) |
                  ((e.pitch_family & 3u) == 2 ? 1u : 0u));
    tm[56] = e.charset;
  } else {
    tm[44] = 0x20; tm[45] = 0xFF; tm[46] = 0x3F; tm[47] = 0x20;
    tm[51] = (u8)((e.pitch_family & 0xF0u) |
                  ((e.pitch_family & 3u) == 2 ? 1u : 0u));
    tm[52] = e.charset;
  }
}
static bool font_enum_match(const font_face_entry& e,
                            const std::string& want_family, int want_charset,
                            int want_pitch_family) {
  if (!e.enumerable) return false;
  if (!want_family.empty() && !font_ieq(e.family, want_family) &&
      !font_ieq(e.family + " " + e.style, want_family))
    return false;
  if (want_charset >= 0 && want_charset != 1 /*DEFAULT_CHARSET*/ &&
      e.charset != (u8)want_charset)
    return false;
  if (want_pitch_family >= 0) {
    const int pitch = want_pitch_family & 0x03;
    if (pitch && (e.pitch_family & 0x03) != pitch) return false;
    const int fam = want_pitch_family & 0xF0;
    if (fam && (e.pitch_family & 0xF0) != fam) return false;
  }
  return true;
}
using font_enum_cb = int (TRT_GUEST_ABI*)(const void*, const void*, u32,
                                           i64);
static int font_enum_ex(bool wide, const std::string& want_family,
                        int want_charset, int want_pitch_family, void* proc,
                        i64 lparam) {
  if (!proc) return 0;
  const std::vector<font_face_entry> faces = font_snapshot();
  int last = 1;
  for (const auto& e : faces) {
    if (!font_enum_match(e, want_family, want_charset, want_pitch_family))
      continue;
    // ENUMLOGFONTEXW 348 / A 188; NEWTEXTMETRICEXW 100 / A 96.
    u8 elf[348] = {};
    u8 ntm[100] = {};
    if (wide) {
      font_fill_logfont_w(elf, e);
      auto put_w = [](u16* dst, int cap, const std::string& v) {
        int o = 0;
        for (size_t i = 0; i < v.size() && o < cap - 1;) {
          const u8 c = (u8)v[i];
          u32 cp = c; int len = 1;
          if ((c & 0xE0) == 0xC0 && i + 1 < v.size()) {
            cp = ((c & 0x1F) << 6) | ((u8)v[i + 1] & 0x3F); len = 2;
          } else if ((c & 0xF0) == 0xE0 && i + 2 < v.size()) {
            cp = ((c & 0x0F) << 12) | (((u8)v[i + 1] & 0x3F) << 6) |
                 ((u8)v[i + 2] & 0x3F);
            len = 3;
          }
          dst[o++] = (u16)(cp <= 0xFFFF ? cp : 0xFFFD);
          i += (size_t)len;
        }
      };
      put_w((u16*)(elf + 92), 64, e.family + " " + e.style);  // elfFullName
      put_w((u16*)(elf + 220), 32, e.style);                  // elfStyle
      put_w((u16*)(elf + 284), 32,
            e.charset == 128 ? "Japanese" : "Western");       // elfScript
      font_fill_textmetric_for(ntm, true, e);
      *(u32*)(ntm + 60) = 0;      // ntmFlags
      *(u32*)(ntm + 64) = 2048;   // ntmSizeEM
      *(u32*)(ntm + 68) = 16;     // ntmCellHeight
      *(u32*)(ntm + 72) = 8;      // ntmAvgWidth
      // FONTSIGNATURE at 76: fsUsb[0] bit0 Basic Latin, bit1 Latin-1;
      // fsCsb[0] bit0 = CP1252.
      *(u32*)(ntm + 76) = 0x3u;
      *(u32*)(ntm + 92) = 0x1u;
    } else {
      // LOGFONTA 60 + elfFullName[64] + elfStyle[32] + elfScript[32].
      *(i32*)(elf + 0) = -16;
      *(i32*)(elf + 16) = 400;
      elf[23] = e.charset;
      elf[27] = e.pitch_family;
      snprintf((char*)elf + 28, 32, "%s", e.family.c_str());
      snprintf((char*)elf + 60, 64, "%s %s", e.family.c_str(),
               e.style.c_str());
      snprintf((char*)elf + 124, 32, "%s", e.style.c_str());
      snprintf((char*)elf + 156, 32, "%s",
               e.charset == 128 ? "Japanese" : "Western");
      font_fill_textmetric_for(ntm, false, e);
      *(u32*)(ntm + 56) = 0;
      *(u32*)(ntm + 60) = 2048;
      *(u32*)(ntm + 64) = 16;
      *(u32*)(ntm + 68) = 8;
      *(u32*)(ntm + 72) = 0x3u;
      *(u32*)(ntm + 88) = 0x1u;
    }
    last = ((font_enum_cb)proc)(elf, ntm, e.font_type, lparam);
    if (last == 0) break;
  }
  return last;
}
int TRT_GUEST_ABI trt_EnumFontFamiliesExW(void* hdc, void* lpLogfont,
                                          void* lpProc, i64 lParam,
                                          u32 dwFlags) {
  (void)hdc; (void)dwFlags;
  std::string want;
  int charset = -1, pitch_family = -1;
  if (lpLogfont) {
    const u8* lf = (const u8*)lpLogfont;
    want = font_utf16_to_utf8((const u16*)(lf + 28), 32);
    charset = lf[23];
    pitch_family = lf[27];
  }
  return font_enum_ex(true, want, charset, pitch_family, lpProc, lParam);
}

int TRT_GUEST_ABI trt_SelectClipRgn(void* hdc, void* hrgn) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  if (!hrgn) {  // NULL region = select the whole surface
    const i32 w = trt_raster::width(hdc), h = trt_raster::height(hdc);
    trt_raster::set_clip(hdc, 0, 0, w > 0 ? w : 1920, h > 0 ? h : 1080,
                         false);
    trt_raster::clear_mask(hdc);  // ...and drop any SelectClipPath mask
    mf_rec_clip(hdc, nullptr, 5);
    return 2;  // SIMPLEREGION
  }
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: SelectClipRgn(bad region handle) -> ERROR");
    return 0;
  }
  const rg_rects& rects = rg_get(o);
  std::vector<trt_raster::clip_rect> cr;
  cr.reserve(rects.size());
  for (const rg_rect& r : rects) cr.push_back({r.l, r.t, r.r, r.b});
  const int type = trt_raster::clip_rects_op(
      hdc, cr.data(), (int)cr.size(), trt_raster::clip_op::replace);
  if (type < 0) {
    log_line("gdi32: SelectClipRgn -> ERROR (no raster surface)");
    return 0;
  }
  mf_rec_clip(hdc, &rects, 5);
  char line[128];
  snprintf(line, sizeof(line),
           "gdi32: SelectClipRgn (%d,%d)-(%d,%d) %zu rect(s) -> %d", o->rg_l,
           o->rg_t, o->rg_r, o->rg_b, rects.size(), type);
  log_line(line);
  return type;
}
int TRT_GUEST_ABI trt_GetClipRgn(void* hdc, void* hrgn) {
  auto* obj = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!trt_user32_dc_is_valid(hdc) || !obj || obj->type != TRT_GDI_OBJ_REGION)
    return -1;
  std::vector<trt_raster::clip_rect> cr;
  bool explicit_clip = false;
  if (!trt_raster::clip_rects(hdc, &cr, &explicit_clip)) return 0;
  if (!explicit_clip) return 0;  // no clipping region selected
  rg_rects v;
  v.reserve(cr.size());
  for (const auto& r : cr) v.push_back(rg_rect{r.l, r.t, r.r, r.b});
  rg_store(obj, rg_normalize(std::move(v)));
  return 1;
}
int TRT_GUEST_ABI trt_ExtSelectClipRgn(void* hdc, void* hrgn, int mode) {
  // RGN_AND=1 RGN_OR=2 RGN_XOR=3 RGN_DIFF=4 RGN_COPY=5: exact boolean ops
  // of the region's rect set against the per-pixel clip mask.
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  if (mode < 1 || mode > 5) {
    log_line("gdi32: ExtSelectClipRgn(bad mode) -> ERROR");
    return 0;
  }
  if (!hrgn) {
    if (mode != 5) {  // NULL region requires RGN_COPY
      log_line("gdi32: ExtSelectClipRgn(NULL, non-COPY) -> ERROR");
      return 0;
    }
    return trt_SelectClipRgn(hdc, nullptr);
  }
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) {
    log_line("gdi32: ExtSelectClipRgn(bad region handle) -> ERROR");
    return 0;
  }
  const rg_rects& rects = rg_get(o);
  std::vector<trt_raster::clip_rect> cr;
  cr.reserve(rects.size());
  for (const rg_rect& r : rects) cr.push_back({r.l, r.t, r.r, r.b});
  using trt_raster::clip_op;
  const clip_op op = mode == 1 ? clip_op::intersect
                     : mode == 2 ? clip_op::union_
                     : mode == 3 ? clip_op::xor_
                     : mode == 4 ? clip_op::diff
                                 : clip_op::replace;
  const int type =
      trt_raster::clip_rects_op(hdc, cr.data(), (int)cr.size(), op);
  if (type < 0) return 0;
  mf_rec_clip(hdc, &rects, mode);
  char line[128];
  snprintf(line, sizeof(line), "gdi32: ExtSelectClipRgn mode=%d -> %d", mode,
           type);
  log_line(line);
  return type;
}
int TRT_GUEST_ABI trt_GetClipBox(void* hdc, void* lprect) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  i32 l = 0, t = 0, r = 1920, b = 1080;
  trt_raster::clip_box(hdc, &l, &t, &r, &b);
  if (lprect) {
    i32* rc = (i32*)lprect;
    rc[0] = l; rc[1] = t; rc[2] = r; rc[3] = b;
  }
  if (r <= l || b <= t) return 1;  // NULLREGION
  const int type = trt_raster::clip_region_type(hdc);
  return type > 0 ? type : 2;
}
int TRT_GUEST_ABI trt_SetMapMode(void* hdc, int iMode) {
  if (iMode >= 1 && iMode <= 8) mf_rec_state_op(hdc, 6, iMode, 0, 0);
  if (!trt_user32_dc_is_valid(hdc) || iMode < 1 || iMode > 8) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  const int prev = s->map_mode ? s->map_mode : 1;  // MM_TEXT
  s->map_mode = iMode;
  if (iMode != 1) {
    // Extents/origins are stored and DPtoLP/LPtoDP honour them; the raster
    // still paints 1:1 (named, not silent).
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SetMapMode mode=%d (state stored; raster paints 1:1)",
             iMode);
    log_line(line);
  }
  return prev;
}
int TRT_GUEST_ABI trt_GetMapMode(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s && s->map_mode ? s->map_mode : 1;
}
// Viewport origin: real GDI adds it to every logical coordinate, which is how
// a scrolling window reuses one set of drawing coordinates.
static void dc_translate(void* hdc, int* x, int* y) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return;
  // Saturate instead of overflowing i32 (UB) for extreme coordinates.
  const long long tx = (long long)*x + s->vp_x;
  const long long ty = (long long)*y + s->vp_y;
  *x = (int)std::max<long long>(-2147483647LL - 1, std::min<long long>(2147483647LL, tx));
  *y = (int)std::max<long long>(-2147483647LL - 1, std::min<long long>(2147483647LL, ty));
}

int TRT_GUEST_ABI trt_SetViewportOrgEx(void* hdc, int x, int y, void* lppt) {
  mf_rec_state_op(hdc, 11, 0, x, y);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: SetViewportOrgEx -> FALSE (not a user32 DC)");
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {  // previous origin, as a POINT
    i32* p = (i32*)lppt;
    p[0] = s->vp_x;
    p[1] = s->vp_y;
  }
  s->vp_x = x;
  s->vp_y = y;
  return 1;
}
int TRT_GUEST_ABI trt_SetWindowOrgEx(void* hdc, int x, int y, void* lppt) {
  mf_rec_state_op(hdc, 9, 0, x, y);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {
    i32* p = (i32*)lppt;
    p[0] = s->win_x;
    p[1] = s->win_y;
  }
  s->win_x = x;
  s->win_y = y;
  return 1;
}

// ---- run113: Portal/Source-tools os-fallback GDI surface ------------------
// 18 Source SDK tool exes on 0.2.51.0 named 24 GDI32 APIs as os-fallback.
// All are real DC/object state over the existing dc_selection + object
// table; nothing here fakes a paint result.
namespace {
struct dc_xform {
  i32 vp_x, vp_y, win_x, win_y, vp_ext_x, vp_ext_y, win_ext_x, win_ext_y;
};
bool dc_xform_of(void* hdc, dc_xform* xf) {
  if (!trt_user32_dc_is_valid(hdc)) return false;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return false;
  xf->vp_x = s->vp_x;
  xf->vp_y = s->vp_y;
  xf->win_x = s->win_x;
  xf->win_y = s->win_y;
  xf->vp_ext_x = s->vp_ext_x ? s->vp_ext_x : 1;
  xf->vp_ext_y = s->vp_ext_y ? s->vp_ext_y : 1;
  xf->win_ext_x = s->win_ext_x ? s->win_ext_x : 1;
  xf->win_ext_y = s->win_ext_y ? s->win_ext_y : 1;
  return true;
}
i32 xform_scale(i64 v, i32 num, i32 den) {
  // MulDiv-style rounding to nearest, sign-aware.
  i64 r = v * (i64)num;
  if (den < 0) { den = -den; r = -r; }
  if (r >= 0) return (i32)((r + den / 2) / den);
  return (i32)(-((-r + den / 2) / den));
}
void xform_lp_to_dp(const dc_xform& xf, i32* x, i32* y) {
  *x = xform_scale((i64)*x - xf.win_x, xf.vp_ext_x, xf.win_ext_x) + xf.vp_x;
  *y = xform_scale((i64)*y - xf.win_y, xf.vp_ext_y, xf.win_ext_y) + xf.vp_y;
}
void xform_dp_to_lp(const dc_xform& xf, i32* x, i32* y) {
  *x = xform_scale((i64)*x - xf.vp_x, xf.win_ext_x, xf.vp_ext_x) + xf.win_x;
  *y = xform_scale((i64)*y - xf.vp_y, xf.win_ext_y, xf.vp_ext_y) + xf.win_y;
}
}  // namespace

u32 TRT_GUEST_ABI trt_GetBkColor(void* hdc) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // CLR_INVALID
  return st.bk_color;
}
u32 TRT_GUEST_ABI trt_GetTextColor(void* hdc) {
  trt_dc_text_state st;
  if (!dc_text_state(hdc, &st)) return (u32)-1;  // CLR_INVALID
  return st.text_color;
}
int TRT_GUEST_ABI trt_SetROP2(void* hdc, int mode) {
  if (mode >= 1 && mode <= 16) mf_rec_state_op(hdc, 5, mode, 0, 0);
  if (!trt_user32_dc_is_valid(hdc) || mode < 1 || mode > 16) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  const int prev = s->rop2 ? (int)s->rop2 : 13;  // R2_COPYPEN
  s->rop2 = (u32)mode;
  return prev;
}
int TRT_GUEST_ABI trt_GetROP2(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s && s->rop2 ? (int)s->rop2 : 13;
}
u32 TRT_GUEST_ABI trt_GetLayout(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return (u32)-1;  // GDI_ERROR
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  return s ? s->layout : (u32)-1;
}
u32 TRT_GUEST_ABI trt_SetLayout(void* hdc, u32 layout) {
  // LAYOUT_RTL | LAYOUT_BTT | LAYOUT_BITMAPORIENTATIONPRESERVED |
  // NOMIRRORBITMAP are the only bits real GDI accepts here.
  if (!trt_user32_dc_is_valid(hdc) ||
      (layout & ~(0x1u | 0x2u | 0x8u | 0x80000000u)) != 0)
    return (u32)-1;  // GDI_ERROR
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return (u32)-1;
  const u32 prev = s->layout;
  s->layout = layout;
  return prev;
}
int TRT_GUEST_ABI trt_GetViewportOrgEx(void* hdc, void* lppt) {
  dc_xform xf;
  if (!lppt || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lppt;
  p[0] = xf.vp_x;
  p[1] = xf.vp_y;
  return 1;
}
int TRT_GUEST_ABI trt_GetWindowOrgEx(void* hdc, void* lppt) {
  dc_xform xf;
  if (!lppt || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lppt;
  p[0] = xf.win_x;
  p[1] = xf.win_y;
  return 1;
}
int TRT_GUEST_ABI trt_OffsetViewportOrgEx(void* hdc, int dx, int dy,
                                          void* lppt) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {
    i32* p = (i32*)lppt;
    p[0] = s->vp_x;
    p[1] = s->vp_y;
  }
  s->vp_x += dx;
  s->vp_y += dy;
  return 1;
}
int TRT_GUEST_ABI trt_OffsetWindowOrgEx(void* hdc, int dx, int dy,
                                        void* lppt) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {
    i32* p = (i32*)lppt;
    p[0] = s->win_x;
    p[1] = s->win_y;
  }
  s->win_x += dx;
  s->win_y += dy;
  return 1;
}
int TRT_GUEST_ABI trt_GetViewportExtEx(void* hdc, void* lpsz) {
  dc_xform xf;
  if (!lpsz || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lpsz;
  p[0] = xf.vp_ext_x;
  p[1] = xf.vp_ext_y;
  return 1;
}
int TRT_GUEST_ABI trt_GetWindowExtEx(void* hdc, void* lpsz) {
  dc_xform xf;
  if (!lpsz || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lpsz;
  p[0] = xf.win_ext_x;
  p[1] = xf.win_ext_y;
  return 1;
}
int TRT_GUEST_ABI trt_SetViewportExtEx(void* hdc, int x, int y, void* lpsz) {
  mf_rec_state_op(hdc, 12, 0, x, y);
  if (!trt_user32_dc_is_valid(hdc) || x == 0 || y == 0) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if ((s->map_mode ? s->map_mode : 1) == 1) return 0;  // MM_TEXT: ignored
  if (lpsz) {
    i32* p = (i32*)lpsz;
    p[0] = s->vp_ext_x ? s->vp_ext_x : 1;
    p[1] = s->vp_ext_y ? s->vp_ext_y : 1;
  }
  s->vp_ext_x = x;
  s->vp_ext_y = y;
  return 1;
}
int TRT_GUEST_ABI trt_SetWindowExtEx(void* hdc, int x, int y, void* lpsz) {
  mf_rec_state_op(hdc, 10, 0, x, y);
  if (!trt_user32_dc_is_valid(hdc) || x == 0 || y == 0) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if ((s->map_mode ? s->map_mode : 1) == 1) return 0;  // MM_TEXT: ignored
  if (lpsz) {
    i32* p = (i32*)lpsz;
    p[0] = s->win_ext_x ? s->win_ext_x : 1;
    p[1] = s->win_ext_y ? s->win_ext_y : 1;
  }
  s->win_ext_x = x;
  s->win_ext_y = y;
  return 1;
}
int TRT_GUEST_ABI trt_ScaleViewportExtEx(void* hdc, int xn, int xd, int yn,
                                         int yd, void* lpsz) {
  if (!trt_user32_dc_is_valid(hdc) || xd == 0 || yd == 0) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if ((s->map_mode ? s->map_mode : 1) == 1) return 0;
  const i32 ox = s->vp_ext_x ? s->vp_ext_x : 1;
  const i32 oy = s->vp_ext_y ? s->vp_ext_y : 1;
  const i32 nx = xform_scale(ox, xn, xd);
  const i32 ny = xform_scale(oy, yn, yd);
  if (nx == 0 || ny == 0) return 0;
  if (lpsz) {
    i32* p = (i32*)lpsz;
    p[0] = ox;
    p[1] = oy;
  }
  s->vp_ext_x = nx;
  s->vp_ext_y = ny;
  return 1;
}
int TRT_GUEST_ABI trt_ScaleWindowExtEx(void* hdc, int xn, int xd, int yn,
                                       int yd, void* lpsz) {
  if (!trt_user32_dc_is_valid(hdc) || xd == 0 || yd == 0) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if ((s->map_mode ? s->map_mode : 1) == 1) return 0;
  const i32 ox = s->win_ext_x ? s->win_ext_x : 1;
  const i32 oy = s->win_ext_y ? s->win_ext_y : 1;
  const i32 nx = xform_scale(ox, xn, xd);
  const i32 ny = xform_scale(oy, yn, yd);
  if (nx == 0 || ny == 0) return 0;
  if (lpsz) {
    i32* p = (i32*)lpsz;
    p[0] = ox;
    p[1] = oy;
  }
  s->win_ext_x = nx;
  s->win_ext_y = ny;
  return 1;
}
int TRT_GUEST_ABI trt_DPtoLP(void* hdc, void* lppt, int count) {
  dc_xform xf;
  if (!lppt || count < 0 || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lppt;
  for (int i = 0; i < count; ++i) xform_dp_to_lp(xf, &p[2 * i], &p[2 * i + 1]);
  return 1;
}
int TRT_GUEST_ABI trt_LPtoDP(void* hdc, void* lppt, int count) {
  dc_xform xf;
  if (!lppt || count < 0 || !dc_xform_of(hdc, &xf)) return 0;
  i32* p = (i32*)lppt;
  for (int i = 0; i < count; ++i) xform_lp_to_dp(xf, &p[2 * i], &p[2 * i + 1]);
  return 1;
}
int TRT_GUEST_ABI trt_PtVisible(void* hdc, int x, int y) {
  dc_xform xf;
  if (!dc_xform_of(hdc, &xf)) return 0;
  i32 dx = x, dy = y;
  xform_lp_to_dp(xf, &dx, &dy);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  return trt_raster::clip_visible(hdc, dx, dy) ? 1 : 0;
}
int TRT_GUEST_ABI trt_RectVisible(void* hdc, const void* lprect) {
  dc_xform xf;
  if (!lprect || !dc_xform_of(hdc, &xf)) return 0;
  const i32* r = (const i32*)lprect;
  i32 x1 = r[0], y1 = r[1], x2 = r[2], y2 = r[3];
  xform_lp_to_dp(xf, &x1, &y1);
  xform_lp_to_dp(xf, &x2, &y2);
  if (x2 < x1) { const i32 t = x1; x1 = x2; x2 = t; }
  if (y2 < y1) { const i32 t = y1; y1 = y2; y2 = t; }
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  return trt_raster::clip_rect_visible(hdc, x1, y1, x2, y2) ? 1 : 0;
}
int TRT_GUEST_ABI trt_SetRectRgn(void* hrgn, int l, int t, int r, int b) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  rg_rects v;
  if (r > l && b > t) v.push_back(rg_rect{l, t, r, b});
  rg_store(o, std::move(v));
  return 1;
}
u32 TRT_GUEST_ABI trt_GetObjectType(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  if (!v) return 0;
  if (trt_user32_dc_is_valid(h)) return 3;  // OBJ_DC
  if (mf_obj* mo = mf_by_handle(h)) return mo->enh ? 13 : 9;  // OBJ_ENHMETAFILE/OBJ_METAFILE
  // Stock objects (GetStockObject handle encoding).
  if ((v >= 0x80000010u && v <= 0x80000014u) || v == 0x80000005u ||
      v == 0x80000022u)
    return 2;  // OBJ_BRUSH
  if (v == 0x80000006u || v == 0x80000017u || v == 0x80000018u ||
      v == 0x80000023u)
    return 1;  // OBJ_PEN
  if (v == 0x8000001Fu || v == 0x8000000Fu) return 5;    // OBJ_PAL
  if (v >= 0x80000019u && v <= 0x80000021u) return 6;    // OBJ_FONT
  if (v == 0x80000026u) return 7;                        // OBJ_BITMAP
  gdi_obj* o = obj_by_handle(v);
  if (!o) return 0;
  switch (o->type) {
    case TRT_GDI_OBJ_PEN: return 1;
    case TRT_GDI_OBJ_BRUSH: return 2;
    case TRT_GDI_OBJ_PALETTE: return 5;
    case TRT_GDI_OBJ_FONT: return 6;
    case TRT_GDI_OBJ_BITMAP: return 7;
    case TRT_GDI_OBJ_REGION: return 8;
    default: return 0;
  }
}
void* TRT_GUEST_ABI trt_CreateHatchBrush(int style, u32 color) {
  if (style < 0 || style > 5) return nullptr;  // HS_HORIZONTAL..HS_DIAGCROSS
  const int slot = obj_alloc(TRT_GDI_OBJ_BRUSH);
  if (slot < 0) return nullptr;
  g_objs[slot].color = color;
  g_objs[slot].size = 1;  // marker: hatched (GetObjectW reports BS_HATCHED)
  g_objs[slot].data[0] = (u8)style;
  return make_handle(slot);
}
void* TRT_GUEST_ABI trt_CreateDIBitmap(void* hdc, const void* pbmih, u32 init,
                                       const void* bits, const void* pbmi,
                                       u32 usage) {
  (void)hdc; (void)usage;
  if (!pbmih) return nullptr;
  const u8* b = (const u8*)pbmih;
  const i32 w = *(const i32*)(b + 4);
  i32 h = *(const i32*)(b + 8);
  const u16 bpp = *(const u16*)(b + 14);
  if (w <= 0 || h == 0) return nullptr;
  if (h < 0) h = -h;
  void* hbm = trt_CreateBitmap(w, h, 1, bpp ? bpp : 32, nullptr);
  if (!hbm) return nullptr;
  if ((init & 0x4u) /*CBM_INIT*/ && bits) {
    // DIB rows are bottom-up when biHeight is positive; the bitmap buffer
    // is stored top-down, so flip while copying.
    gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
    const i32 src_h = *(const i32*)(b + 8);
    const u16 use_bpp = bpp ? bpp : 32;
    const size_t stride = (((size_t)w * use_bpp + 31) / 32) * 4;
    if (o && o->bm_bits) {
      for (i32 row = 0; row < h; ++row) {
        const i32 src_row = src_h > 0 ? (h - 1 - row) : row;
        memcpy((u8*)o->bm_bits + stride * (size_t)row,
               (const u8*)bits + stride * (size_t)src_row, stride);
      }
    }
    (void)pbmi;
  }
  return hbm;
}
// CopyMetaFileA/W are implemented with the metafile API below.
int TRT_GUEST_ABI trt_Escape(void* hdc, int code, int cb_in, const void* in,
                             int cb_out, void* out) {
  (void)cb_in; (void)in; (void)cb_out; (void)out;
  if (!trt_user32_dc_is_valid(hdc)) return -1;  // SP_ERROR
  // QUERYESCSUPPORT (8) and every device escape: not supported, which is
  // exactly what the return value 0 means for Escape.
  char line[96];
  snprintf(line, sizeof(line), "gdi32: Escape(code=%d) -> 0 (not supported)",
           code);
  log_line(line);
  return 0;
}
namespace {
// The 256-entry system palette model: 10 static + 216 halftone cube +
// 10 static, with the remaining 20 as a grey ramp (documented model; the
// console has no palette hardware to read back).
void system_palette_entry(u32 i, u8 rgb[3]) {
  static const u8 k_first[10][3] = {
      {0, 0, 0},       {128, 0, 0},   {0, 128, 0},   {128, 128, 0},
      {0, 0, 128},     {128, 0, 128}, {0, 128, 128}, {192, 192, 192},
      {192, 220, 192}, {166, 202, 240}};
  static const u8 k_last[10][3] = {
      {255, 251, 240}, {160, 160, 164}, {128, 128, 128}, {255, 0, 0},
      {0, 255, 0},     {255, 255, 0},   {0, 0, 255},     {255, 0, 255},
      {0, 255, 255},   {255, 255, 255}};
  if (i < 10) { memcpy(rgb, k_first[i], 3); return; }
  if (i >= 246) { memcpy(rgb, k_last[i - 246], 3); return; }
  const u32 j = i - 10;
  if (j < 216) {
    static const u8 k_levels[6] = {0, 51, 102, 153, 204, 255};
    rgb[0] = k_levels[j / 36];
    rgb[1] = k_levels[(j / 6) % 6];
    rgb[2] = k_levels[j % 6];
    return;
  }
  const u8 g = (u8)((j - 216) * 255 / 19);
  rgb[0] = rgb[1] = rgb[2] = g;
}
}  // namespace
u32 TRT_GUEST_ABI trt_GetSystemPaletteEntries(void* hdc, u32 start, u32 count,
                                              void* entries) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  if (start >= 256) return 0;
  u32 n = 256 - start;
  if (count < n) n = count;
  if (!entries) return n;
  u8* p = (u8*)entries;  // PALETTEENTRY: peRed, peGreen, peBlue, peFlags
  for (u32 i = 0; i < n; ++i) {
    system_palette_entry(start + i, p + i * 4);
    p[i * 4 + 3] = 0;
  }
  return n;
}
u32 TRT_GUEST_ABI trt_GetNearestPaletteIndex(void* hpal, u32 color) {
  const i32 r = (i32)(color & 0xFFu);
  const i32 g = (i32)((color >> 8) & 0xFFu);
  const i32 b = (i32)((color >> 16) & 0xFFu);
  auto dist = [&](i32 er, i32 eg, i32 eb) {
    const i32 dr = r - er, dg = g - eg, db = b - eb;
    return dr * dr + dg * dg + db * db;
  };
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hpal);
  if (o && o->type == TRT_GDI_OBJ_PALETTE) {
    if (o->pal_count == 0) return (u32)-1;  // CLR_INVALID
    u32 best = 0;
    i32 best_d = 0x7FFFFFFF;
    for (u32 i = 0; i < o->pal_count; ++i) {
      const u32 e = o->pal_entries[i];
      const i32 d = dist((i32)(e & 0xFFu), (i32)((e >> 8) & 0xFFu),
                         (i32)((e >> 16) & 0xFFu));
      if (d < best_d) { best_d = d; best = i; }
    }
    return best;
  }
  const u32 v = (u32)(uintptr_t)hpal;
  if (v == 0x8000001Fu || v == 0x8000000Fu) {  // DEFAULT_PALETTE
    u32 best = 0;
    i32 best_d = 0x7FFFFFFF;
    for (u32 i = 0; i < 256; ++i) {
      u8 rgb[3];
      system_palette_entry(i, rgb);
      const i32 d = dist(rgb[0], rgb[1], rgb[2]);
      if (d < best_d) { best_d = d; best = i; }
    }
    return best;
  }
  return (u32)-1;  // CLR_INVALID
}
// Defined further down (Polyline) and just above it (dc_argb); the path
// replay needs both.
int TRT_GUEST_ABI trt_Polyline(void* hdc, const void* apt, int cpt);
static inline u32 dc_argb(u32 colorref);

// Flatten a recorded path into (x,y) pairs plus per-subpath vertex counts, in
// device units (the viewport origin is applied here, once).
static void path_collect(path_rec* p, void* hdc, std::vector<i32>& xy,
                         std::vector<int>& counts) {
  xy.clear();
  counts.clear();
  if (!p) return;
  int cur = -1;
  for (const path_vertex& v : p->v) {
    if (v.flags & PATH_START) {
      counts.push_back(0);
      cur = (int)counts.size() - 1;
    }
    if (cur < 0) continue;
    i32 x = v.x, y = v.y;
    dc_translate(hdc, &x, &y);
    xy.push_back(x);
    xy.push_back(y);
    counts[(size_t)cur]++;
  }
}

static bool path_has_close(const path_rec* p) {
  for (const path_vertex& v : p->v)
    if (v.flags & PATH_CLOSE) return true;
  return false;
}

// ---- BeginPath: record geometry instead of painting it --------------------
int TRT_GUEST_ABI trt_BeginPath(void* hdc) {
  mf_rec_path(hdc, 0, 0);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: BeginPath -> 0 (not a user32 DC)");
    return 0;
  }
  path_rec* p = path_find(hdc, true);
  if (!p) return 0;
  p->v.clear();
  p->open = true;
  p->closed = false;
  char line[128];
  snprintf(line, sizeof(line), "gdi32: BeginPath on DC %p (recording)", hdc);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_EndPath(void* hdc) {
  mf_rec_path(hdc, 1, 0);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->open) {
    log_line("gdi32: EndPath -> 0 (no BeginPath on this DC)");
    return 0;
  }
  p->open = false;
  p->closed = !p->v.empty();
  if (!p->closed) {
    log_line("gdi32: EndPath recorded an empty path -> 0");
    return 0;
  }
  size_t subs = 0;
  for (const path_vertex& v : p->v)
    if (v.flags & PATH_START) ++subs;
  char line[160];
  snprintf(line, sizeof(line),
           "gdi32: EndPath recorded %zu vertices in %zu subpath(s)", p->v.size(),
           subs);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_AbortPath(void* hdc) {
  mf_rec_path(hdc, 6, 0);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (p) {
    p->v.clear();
    p->open = false;
    p->closed = false;
  }
  log_line("gdi32: AbortPath discarded the recorded path");
  return 1;
}

int TRT_GUEST_ABI trt_CloseFigure(void* hdc) {
  mf_rec_path(hdc, 2, 0);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->open || p->v.empty()) {
    log_line("gdi32: CloseFigure -> 0 (no open path)");
    return 0;
  }
  path_close(p);
  return 1;
}

// GetPath returns logical POINTs and the parallel PBYTE type array; the caller
// passes both buffers. GDI returns the vertex count, -1 when no path is
// selected into the DC.
int TRT_GUEST_ABI trt_GetPath(void* hdc, void* ppt, void* ptypes, int n) {
  if (!trt_user32_dc_is_valid(hdc)) return -1;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: GetPath -> -1 (no path selected into the DC)");
    return -1;
  }
  const int count = (int)p->v.size();
  if (!ppt || !ptypes || n < count) {
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: GetPath needs %d vertices, caller offered %d", count, n);
    log_line(line);
    return -1;
  }
  i32* pts = (i32*)ppt;
  u8* types = (u8*)ptypes;
  for (int i = 0; i < count; ++i) {
    pts[i * 2] = p->v[(size_t)i].x;
    pts[i * 2 + 1] = p->v[(size_t)i].y;
    u8 t = (p->v[(size_t)i].flags & PATH_START) ? 6 : 2;  // PT_MOVETO/PT_LINETO
    if (p->v[(size_t)i].flags & PATH_CLOSE) t |= 1;       // PT_CLOSEFIGURE
    types[i] = t;
  }
  return count;
}

int TRT_GUEST_ABI trt_FlattenPath(void* hdc) {
  mf_rec_path(hdc, 7, 0);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: FlattenPath -> 0 (no path selected into the DC)");
    return 0;
  }
  // Curves were recorded as polylines already, so there is nothing to flatten.
  return 1;
}

int TRT_GUEST_ABI trt_WidenPath(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  log_line("gdi32: WidenPath -> 0 (pen-outline conversion not implemented: "
           "fail-visible)");
  return 0;
}

int TRT_GUEST_ABI trt_StrokePath(void* hdc) {
  mf_rec_path(hdc, 4, 0);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: StrokePath -> 0 (no path selected into the DC)");
    return 0;
  }
  if (dc_pen_is_null(hdc)) return 1;  // NULL_PEN: path is consumed, nothing paints
  std::vector<i32> xy;
  std::vector<int> counts;
  path_collect(p, hdc, xy, counts);
  if (counts.empty()) return 0;
  trt_raster::stroke_path(hdc, xy.data(), counts.data(), (int)counts.size(),
                          dc_argb(dc_pen_color(hdc)), 1, path_has_close(p));
  return 1;
}

int TRT_GUEST_ABI trt_FillPath(void* hdc) {
  mf_rec_path(hdc, 3, 0);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: FillPath -> 0 (no path selected into the DC)");
    return 0;
  }
  if (dc_brush_is_null(hdc)) return 1;
  std::vector<i32> xy;
  std::vector<int> counts;
  path_collect(p, hdc, xy, counts);
  if (counts.empty()) return 0;
  trt_raster::fill_path(hdc, xy.data(), counts.data(), (int)counts.size(),
                        dc_argb(dc_brush_color(hdc)), p->fill_mode);
  return 1;
}

int TRT_GUEST_ABI trt_StrokeAndFillPath(void* hdc) {
  mf_rec_path(hdc, 5, 0);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  // GDI strokes first, then fills inside the stroke so the fill never covers
  // the outline.
  if (!trt_StrokePath(hdc)) return 0;
  return trt_FillPath(hdc);
}

// SelectClipPath: every RGN_* mode is a real boolean op of the path's exact
// scanline region against the clip mask (the old code named OR/XOR/DIFF).
int TRT_GUEST_ABI trt_SelectClipPath(void* hdc, int mode) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  if (mode < 1 || mode > 5) {
    char line[112];
    snprintf(line, sizeof(line),
             "gdi32: SelectClipPath mode=%d -> 0 (bad RGN mode)", mode);
    log_line(line);
    return 0;
  }
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: SelectClipPath -> 0 (no path selected into the DC)");
    return 0;
  }
  std::vector<i32> xy;
  std::vector<int> counts;
  path_collect(p, hdc, xy, counts);
  if (counts.empty()) return 0;
  std::vector<std::pair<const i32*, int>> polys;
  size_t off = 0;
  for (int c : counts) {
    if (c >= 3) polys.push_back(std::make_pair(xy.data() + off * 2, c));
    off += (size_t)c;
  }
  rg_rects rects;
  if (!rg_from_polygons(polys, p->fill_mode, &rects)) {
    log_line("gdi32: SelectClipPath -> 0 (path bounds exceed scanline "
             "budget)");
    return 0;
  }
  std::vector<trt_raster::clip_rect> cr;
  cr.reserve(rects.size());
  for (const rg_rect& r : rects) cr.push_back({r.l, r.t, r.r, r.b});
  using trt_raster::clip_op;
  const clip_op op = mode == 1 ? clip_op::intersect
                     : mode == 2 ? clip_op::union_
                     : mode == 3 ? clip_op::xor_
                     : mode == 4 ? clip_op::diff
                                 : clip_op::replace;
  if (trt_raster::clip_rects_op(hdc, cr.data(), (int)cr.size(), op) < 0) {
    log_line("gdi32: SelectClipPath -> 0 (raster surface rejected the mask)");
    return 0;
  }
  mf_rec_clip(hdc, &rects, mode);
  return 1;
}

int TRT_GUEST_ABI trt_SetPolyFillMode(void* hdc, int mode) {
  if (mode == 1 || mode == 2) mf_rec_state_op(hdc, 4, mode, 0, 0);
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, true);
  if (!p) return 0;
  const int prev = p->fill_mode;
  p->fill_mode = (mode == 2) ? 2 : 1;  // WINDING vs ALTERNATE
  return prev;
}

int TRT_GUEST_ABI trt_GetPolyFillMode(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  return p ? p->fill_mode : 1;
}

// PathToRegion: the exact scanline region of every subpath under the DC's
// polygon fill mode (the old code answered multi-subpath paths with their
// bounding box).
int TRT_GUEST_ABI trt_PathToRegion(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  path_rec* p = path_find(hdc, false);
  if (!p || !p->closed) {
    log_line("gdi32: PathToRegion -> NULL (no path selected into the DC)");
    return 0;
  }
  std::vector<i32> xy;
  std::vector<int> counts;
  path_collect(p, hdc, xy, counts);
  if (xy.empty()) return 0;
  std::vector<std::pair<const i32*, int>> polys;
  size_t off = 0;
  for (int c : counts) {
    if (c >= 3) polys.push_back(std::make_pair(xy.data() + off * 2, c));
    off += (size_t)c;
  }
  rg_rects rects;
  if (!rg_from_polygons(polys, p->fill_mode, &rects)) {
    log_line("gdi32: PathToRegion -> NULL (path bounds exceed scanline "
             "budget)");
    return 0;
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return 0;
  rg_store(&g_objs[slot], std::move(rects));
  return (int)(intptr_t)make_handle(slot);
}

// PolylineTo continues the current position inside an open path.
int TRT_GUEST_ABI trt_PolylineTo(void* hdc, const void* apt, int cpt) {
  if (apt && cpt >= 1) mf_rec_poly(hdc, (const i32*)apt, cpt, 3);
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 1) {
    log_line("gdi32: PolylineTo -> FALSE (bad DC, NULL points or <1 point)");
    return 0;
  }
  path_rec* p = path_find(hdc, false);
  if (!p || !p->open) return trt_Polyline(hdc, apt, cpt);
  const i32* pt = (const i32*)apt;
  for (int i = 0; i < cpt; ++i) path_to(p, pt[i * 2], pt[i * 2 + 1]);
  return 1;
}

// Cubic Beziers are recorded flattened (16 segments per curve).
static void path_add_bezier(path_rec* p, const i32* pt, int segs) {
  if (!p || !pt) return;
  float x0 = (float)p->cur_x, y0 = (float)p->cur_y;
  for (int s = 0; s < segs; ++s) {
    const float x1 = (float)pt[s * 6 + 0], y1 = (float)pt[s * 6 + 1];
    const float x2 = (float)pt[s * 6 + 2], y2 = (float)pt[s * 6 + 3];
    const float x3 = (float)pt[s * 6 + 4], y3 = (float)pt[s * 6 + 5];
    const int steps = 16;
    for (int i = 1; i <= steps; ++i) {
      const float t = (float)i / (float)steps, u = 1.0f - t;
      const float bx = u * u * u * x0 + 3.0f * u * u * t * x1 +
                     3.0f * u * t * t * x2 + t * t * t * x3;
      const float by = u * u * u * y0 + 3.0f * u * u * t * y1 +
                     3.0f * u * t * t * y2 + t * t * t * y3;
      path_to(p, (i32)(bx + 0.5f), (i32)(by + 0.5f));
    }
    x0 = x3;
    y0 = y3;
  }
}

int TRT_GUEST_ABI trt_PolyBezier(void* hdc, const void* apt, u32 cpt) {
  if (apt && cpt >= 4) mf_rec_poly(hdc, (const i32*)apt, (int)cpt, 2);
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 4 || (cpt - 1) % 3 != 0) {
    log_line("gdi32: PolyBezier -> FALSE (needs 1 + 3n points)");
    return 0;
  }
  const i32* pt = (const i32*)apt;
  path_rec* p = path_find(hdc, true);
  const bool rec = p && p->open;
  const int segs = (int)((cpt - 1) / 3);
  if (rec) {
    path_start(p, pt[0], pt[1]);
    path_add_bezier(p, pt + 2, segs);
    return 1;
  }
  // Not recording: draw the flattened curve straight onto the surface.
  if (dc_pen_is_null(hdc)) return 1;
  std::vector<i32> flat;
  flat.push_back(pt[0]);
  flat.push_back(pt[1]);
  for (int s = 0; s < segs; ++s) {
    const float x0 = (float)flat[flat.size() - 2], y0 = (float)flat[flat.size() - 1];
    const float x1 = (float)pt[2 + s * 6 + 0], y1 = (float)pt[2 + s * 6 + 1];
    const float x2 = (float)pt[2 + s * 6 + 2], y2 = (float)pt[2 + s * 6 + 3];
    const float x3 = (float)pt[2 + s * 6 + 4], y3 = (float)pt[2 + s * 6 + 5];
    const int steps = 16;
    for (int i = 1; i <= steps; ++i) {
      const float t = (float)i / (float)steps, u = 1.0f - t;
      flat.push_back((i32)(u * u * u * x0 + 3.0f * u * u * t * x1 +
                           3.0f * u * t * t * x2 + t * t * t * x3));
      flat.push_back((i32)(u * u * u * y0 + 3.0f * u * u * t * y1 +
                           3.0f * u * t * t * y2 + t * t * t * y3));
    }
  }
  const u32 col = dc_pen_color(hdc);
  for (size_t i = 0; i + 3 < flat.size(); i += 2) {
    int ax = flat[i], ay = flat[i + 1], bx = flat[i + 2], by = flat[i + 3];
    dc_translate(hdc, &ax, &ay);
    dc_translate(hdc, &bx, &by);
    trt_raster::line(hdc, ax, ay, bx, by, col, 1);
  }
  return 1;
}

int TRT_GUEST_ABI trt_PolyBezierTo(void* hdc, const void* apt, u32 cpt) {
  if (apt && cpt >= 3) mf_rec_poly(hdc, (const i32*)apt, (int)cpt, 4);
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 3 || cpt % 3 != 0) {
    log_line("gdi32: PolyBezierTo -> FALSE (needs 3n points)");
    return 0;
  }
  path_rec* p = path_find(hdc, false);
  if (!p || !p->open) {
    log_line("gdi32: PolyBezierTo -> FALSE (no open path)");
    return 0;
  }
  path_add_bezier(p, (const i32*)apt, (int)(cpt / 3));
  return 1;
}

int TRT_GUEST_ABI trt_MoveToEx(void* hdc, int x, int y, void* lppt) {
  mf_rec_move_line(hdc, true, x, y);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: MoveToEx -> FALSE (not a user32 DC)");
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0;
  if (lppt) {
    i32* p = (i32*)lppt;
    p[0] = s->cur_x;
    p[1] = s->cur_y;
  }
  s->cur_x = x;
  s->cur_y = y;
  path_rec* pr = path_find(hdc, false);
  if (pr && pr->open) path_start(pr, x, y);  // BeginPath: subpath start
  return 1;
}
int TRT_GUEST_ABI trt_LineTo(void* hdc, int x, int y) {
  mf_rec_move_line(hdc, false, x, y);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: LineTo -> FALSE (not a user32 DC)");
    return 0;
  }
  i32 x0 = 0, y0 = 0;
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, true);
    if (!s) return 0;
    x0 = s->cur_x;
    y0 = s->cur_y;
    s->cur_x = x;
    s->cur_y = y;
  }
  if (path_recording(hdc)) {  // BeginPath: line goes into the path
    path_to(path_find(hdc, false), x, y);
    return 1;
  }
  if (dc_pen_is_null(hdc)) return 1;  // NULL_PEN: position moves, nothing paints
  int dx0 = x0, dy0 = y0, dx1 = x, dy1 = y;
  dc_translate(hdc, &dx0, &dy0);
  dc_translate(hdc, &dx1, &dy1);
  trt_raster::line(hdc, dx0, dy0, dx1, dy1, dc_pen_color(hdc), 1);
  return 1;
}
int TRT_GUEST_ABI trt_Rectangle(void* hdc, int l, int t, int r, int b) {
  mf_rec_shape(hdc, 0, l, t, r, b, 0, 0, 0, 0);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: Rectangle -> FALSE (not a user32 DC)");
    return 0;
  }
  if (path_recording(hdc)) {  // BeginPath: the rect becomes a closed subpath
    path_record_rect(path_find(hdc, false), l, t, r, b);
    return 1;
  }
  dc_translate(hdc, &l, &t);
  dc_translate(hdc, &r, &b);
  if (!dc_brush_is_null(hdc)) trt_raster::fill(hdc, l, t, r, b, dc_brush_color(hdc));
  if (!dc_pen_is_null(hdc)) trt_raster::frame(hdc, l, t, r, b, dc_pen_color(hdc), 1);
  return 1;
}
int TRT_GUEST_ABI trt_Ellipse(void* hdc, int l, int t, int r, int b) {
  mf_rec_shape(hdc, 1, l, t, r, b, 0, 0, 0, 0);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: Ellipse -> FALSE (not a user32 DC)");
    return 0;
  }
  if (path_recording(hdc)) {
    path_record_ellipse(path_find(hdc, false), l, t, r, b);
    return 1;
  }
  dc_translate(hdc, &l, &t);
  dc_translate(hdc, &r, &b);
  if (dc_brush_is_null(hdc) && dc_pen_is_null(hdc)) return 1;
  const bool filled = !dc_brush_is_null(hdc);
  trt_raster::ellipse(hdc, l, t, r, b,
                      filled ? dc_brush_color(hdc) : dc_pen_color(hdc),
                      filled && !dc_pen_is_null(hdc) ? 2 : 1, filled);
  if (filled && !dc_pen_is_null(hdc))
    trt_raster::ellipse(hdc, l, t, r, b, dc_pen_color(hdc), 1, false);
  return 1;
}
int TRT_GUEST_ABI trt_Polygon(void* hdc, const void* apt, int cpt) {
  if (apt && cpt >= 2) mf_rec_poly(hdc, (const i32*)apt, cpt, 0);
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 2) {
    log_line("gdi32: Polygon -> FALSE (bad DC, NULL points or <2 points)");
    return 0;
  }
  const i32* pt = (const i32*)apt;  // POINT { LONG x, y }
  if (path_recording(hdc)) {
    path_rec* pr = path_find(hdc, false);
    path_start(pr, pt[0], pt[1]);
    for (int i = 1; i < cpt; ++i) path_to(pr, pt[i * 2], pt[i * 2 + 1]);
    path_close(pr);
    return 1;
  }
  std::vector<i32> xy((size_t)cpt * 2);
  for (int i = 0; i < cpt; ++i) {
    xy[(size_t)i * 2] = pt[i * 2];
    xy[(size_t)i * 2 + 1] = pt[i * 2 + 1];
    dc_translate(hdc, &xy[(size_t)i * 2], &xy[(size_t)i * 2 + 1]);
  }
  if (!dc_brush_is_null(hdc))
    trt_raster::polygon(hdc, xy.data(), cpt, dc_brush_color(hdc), 1, true);
  if (!dc_pen_is_null(hdc))
    trt_raster::polygon(hdc, xy.data(), cpt, dc_pen_color(hdc), 1, false);
  return 1;
}
int TRT_GUEST_ABI trt_Polyline(void* hdc, const void* apt, int cpt) {
  if (apt && cpt >= 2) mf_rec_poly(hdc, (const i32*)apt, cpt, 1);
  if (!trt_user32_dc_is_valid(hdc) || !apt || cpt < 2) {
    log_line("gdi32: Polyline -> FALSE (bad DC, NULL points or <2 points)");
    return 0;
  }
  if (path_recording(hdc)) {
    path_rec* pr = path_find(hdc, false);
    const i32* rp = (const i32*)apt;
    for (int i = 0; i < cpt; ++i) path_to(pr, rp[i * 2], rp[i * 2 + 1]);
    return 1;
  }
  if (dc_pen_is_null(hdc)) return 1;
  const i32* pt = (const i32*)apt;
  const u32 col = dc_pen_color(hdc);
  for (int i = 0; i + 1 < cpt; ++i) {
    int x0 = pt[i * 2], y0 = pt[i * 2 + 1];
    int x1 = pt[(i + 1) * 2], y1 = pt[(i + 1) * 2 + 1];
    dc_translate(hdc, &x0, &y0);
    dc_translate(hdc, &x1, &y1);
    trt_raster::line(hdc, x0, y0, x1, y1, col, 1);
  }
  return 1;
}
// COLORREF 0x00BBGGRR -> 0xAARRGGBB for the raster's alpha-aware primitives.
static inline u32 dc_argb(u32 colorref) {
  return 0xFF000000u | ((colorref & 0xFFu) << 16) | (colorref & 0x00FF00u) |
         ((colorref >> 16) & 0xFFu);
}

int TRT_GUEST_ABI trt_RoundRect(void* hdc, int l, int t, int r, int b, int w,
                                int h) {
  mf_rec_shape(hdc, 2, l, t, r, b, w, h, 0, 0);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: RoundRect -> FALSE (not a user32 DC)");
    return 0;
  }
  if (path_recording(hdc)) {
    path_record_round_rect(path_find(hdc, false), l, t, r, b, w, h);
    return 1;
  }
  dc_translate(hdc, &l, &t);
  dc_translate(hdc, &r, &b);
  if (dc_brush_is_null(hdc) && dc_pen_is_null(hdc)) return 1;
  // Real elliptical corners: the corner ellipse is w x h, centered on the
  // rectangle corner (GDI semantics).
  const i32 ew = w > 0 ? w : 1;
  const i32 eh = h > 0 ? h : 1;
  const bool filled = !dc_brush_is_null(hdc);
  if (filled)
    trt_raster::round_rect(hdc, l, t, r, b, ew, eh,
                           dc_argb(dc_brush_color(hdc)), 1, true);
  if (!dc_pen_is_null(hdc))
    trt_raster::round_rect(hdc, l, t, r, b, ew, eh, dc_argb(dc_pen_color(hdc)),
                           1, false);
  return 1;
}
// ---- arcs -----------------------------------------------------------------
// GDI Arc/Pie/Chord take two radial points on the bounding ellipse. mode:
// 0 = Arc (outline), 1 = Pie (filled wedge), 2 = Chord (filled segment).
static int arc_common(void* hdc, int l, int t, int r, int b, int sx, int sy,
                      int ex, int ey, int mode) {
  mf_rec_shape(hdc, 3 + mode, l, t, r, b, sx, sy, ex, ey);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: Arc/Pie/Chord -> FALSE (not a user32 DC)");
    return 0;
  }
  if (path_recording(hdc)) {
    path_record_arc(path_find(hdc, false), l, t, r, b, sx, sy, ex, ey, mode);
    return 1;
  }
  dc_translate(hdc, &l, &t);
  dc_translate(hdc, &r, &b);
  dc_translate(hdc, &sx, &sy);
  dc_translate(hdc, &ex, &ey);
  if (dc_brush_is_null(hdc) && dc_pen_is_null(hdc)) return 1;
  // Arc is an outline only; Pie/Chord fill with the brush and then outline the
  // curved edge with the pen.
  if (mode == 0 || dc_brush_is_null(hdc)) {
    const u32 pen = dc_pen_is_null(hdc) ? dc_brush_color(hdc) : dc_pen_color(hdc);
    trt_raster::arc(hdc, l, t, r, b, sx, sy, ex, ey, dc_argb(pen), 1,
                    mode == 0 ? 0 : mode);
  } else {
    trt_raster::arc(hdc, l, t, r, b, sx, sy, ex, ey,
                    dc_argb(dc_brush_color(hdc)), 1, mode);
  }
  if (mode != 0 && !dc_pen_is_null(hdc))
    trt_raster::arc(hdc, l, t, r, b, sx, sy, ex, ey, dc_argb(dc_pen_color(hdc)),
                    1, 0);
  return 1;
}
int TRT_GUEST_ABI trt_Arc(void* hdc, int l, int t, int r, int b, int sx, int sy,
                          int ex, int ey) {
  return arc_common(hdc, l, t, r, b, sx, sy, ex, ey, 0);
}
int TRT_GUEST_ABI trt_Pie(void* hdc, int l, int t, int r, int b, int sx, int sy,
                          int ex, int ey) {
  return arc_common(hdc, l, t, r, b, sx, sy, ex, ey, 1);
}
int TRT_GUEST_ABI trt_Chord(void* hdc, int l, int t, int r, int b, int sx,
                            int sy, int ex, int ey) {
  return arc_common(hdc, l, t, r, b, sx, sy, ex, ey, 2);
}
// ---- MaskBlt / PlgBlt / FloodFill / AngleArc / ArcTo / PolyDraw ----------
// R17 gdi32 remainder slice. Each of these is real where the raster
// surface supports it and fails named where it does not; none of them
// returns TRUE for pixels that were never drawn.
namespace {
// Resolve a MaskBlt/PlgBlt mask bitmap to its 1bpp bits. A NULL mask is
// legal (foreground everywhere); a non-bitmap or non-monochrome handle is
// not, and must not be treated as "no mask".
bool mask_bitmap(void* hbm, const char* fn, const u8** bits, i32* w, i32* h,
                 i32* stride) {
  *bits = nullptr; *w = 0; *h = 0; *stride = 0;
  if (!hbm) return true;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || !o->bm_bits) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: %s -> FALSE (mask handle %p is not a bitmap)", fn, hbm);
    log_line(line);
    return false;
  }
  if (o->bm_bpp != 1) {
    char line[144];
    snprintf(line, sizeof(line),
             "gdi32: %s -> FALSE (mask bitmap is %u bpp, want monochrome)",
             fn, o->bm_bpp);
    log_line(line);
    return false;
  }
  *bits = (const u8*)o->bm_bits;
  *w = o->bm_w;
  *h = o->bm_h;
  *stride = (i32)((((size_t)o->bm_w + 31) / 32) * 4);
  return true;
}

void dc_cur_get(void* hdc, i32* x, i32* y) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  *x = s ? s->cur_x : 0;
  *y = s ? s->cur_y : 0;
}
void dc_cur_set(void* hdc, i32 x, i32 y) {
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (s) { s->cur_x = x; s->cur_y = y; }
}
// One pen line in logical units (viewport origin applied once).
void draw_pen_line(void* hdc, i32 x0, i32 y0, i32 x1, i32 y1) {
  if (dc_pen_is_null(hdc)) return;
  dc_translate(hdc, &x0, &y0);
  dc_translate(hdc, &x1, &y1);
  trt_raster::line(hdc, x0, y0, x1, y1, dc_pen_color(hdc), 1);
}
}  // namespace

int TRT_GUEST_ABI trt_MaskBlt(void* hdc, int x, int y, int cx, int cy,
                              void* hdcSrc, int sx, int sy, void* hbmMask,
                              int mx, int my, u32 rop4) {
  if (!trt_user32_dc_is_valid(hdc) || !trt_user32_dc_is_valid(hdcSrc)) {
    log_line("gdi32: MaskBlt -> FALSE (destination or source is not a DC)");
    return 0;
  }
  const u8* bits; i32 mw, mh, stride;
  if (!mask_bitmap(hbmMask, "MaskBlt", &bits, &mw, &mh, &stride)) return 0;
  if (!trt_raster::mask_blit(hdc, x, y, cx, cy, hdcSrc, sx, sy, bits, mw, mh,
                             stride, mx, my, rop4, dc_brush_color(hdc))) {
    char line[160];
    snprintf(line, sizeof(line),
             "gdi32: MaskBlt -> FALSE (ROP4 0x%x half not implemented by "
             "the raster surface)", rop4);
    log_line(line);
    return 0;
  }
  char done[144];
  snprintf(done, sizeof(done), "gdi32: MaskBlt %dx%d @(%d,%d) rop4=0x%x (drawn)",
           cx, cy, x, y, rop4);
  log_line(done);
  return 1;
}

int TRT_GUEST_ABI trt_PlgBlt(void* hdc, const void* lpPoint, void* hdcSrc,
                             int sx, int sy, int cx, int cy, void* hbmMask,
                             int mx, int my) {
  if (!trt_user32_dc_is_valid(hdc) || !trt_user32_dc_is_valid(hdcSrc) ||
      !lpPoint) {
    log_line("gdi32: PlgBlt -> FALSE (bad DC or NULL parallelogram points)");
    return 0;
  }
  const u8* bits; i32 mw, mh, stride;
  if (!mask_bitmap(hbmMask, "PlgBlt", &bits, &mw, &mh, &stride)) return 0;
  if (!trt_raster::plg_blit(hdc, (const i32*)lpPoint, hdcSrc, sx, sy, cx, cy,
                            bits, mw, mh, stride, mx, my)) {
    log_line("gdi32: PlgBlt -> FALSE (degenerate parallelogram or empty "
             "source rectangle)");
    return 0;
  }
  char done[144];
  snprintf(done, sizeof(done), "gdi32: PlgBlt %dx%d source (drawn)", cx, cy);
  log_line(done);
  return 1;
}

int TRT_GUEST_ABI trt_ExtFloodFill(void* hdc, int x, int y, u32 color,
                                   u32 type) {
  mf_rec_flood(hdc, x, y, color, (int)type, true);
  if (!trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: ExtFloodFill -> FALSE (not a user32 DC)");
    return 0;
  }
  if (type != 0 && type != 1) {  // FLOODFILLBORDER / FLOODFILLSURFACE
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: ExtFloodFill type=%u -> FALSE (want 0 border / 1 "
             "surface)", type);
    log_line(line);
    return 0;
  }
  if (dc_brush_is_null(hdc)) return 1;  // NULL_BRUSH paints nothing, legally
  int dx = x, dy = y;
  dc_translate(hdc, &dx, &dy);
  if (!trt_raster::flood_fill(hdc, dx, dy, color, dc_brush_color(hdc),
                              (int)type)) {
    char line[160];
    snprintf(line, sizeof(line),
             "gdi32: ExtFloodFill(%d,%d) -> FALSE (seed outside the "
             "surface/clip or on the boundary colour)", x, y);
    log_line(line);
    return 0;
  }
  return 1;
}

int TRT_GUEST_ABI trt_FloodFill(void* hdc, int x, int y, u32 color) {
  // FloodFill is the border form: fill until the boundary colour.
  return trt_ExtFloodFill(hdc, x, y, color, 0);
}

int TRT_GUEST_ABI trt_AngleArc(void* hdc, int x, int y, u32 radius,
                               float start_angle, float sweep_angle) {
  if (!trt_user32_dc_is_valid(hdc) || radius == 0) {
    log_line("gdi32: AngleArc -> FALSE (bad DC or zero radius)");
    return 0;
  }
  const double kDeg = 3.141592653589793 / 180.0;
  const double a0 = (double)start_angle * kDeg;
  const double a1 = ((double)start_angle + (double)sweep_angle) * kDeg;
  // Angles are degrees counter-clockwise from the +x axis (y up in the
  // angle convention, so the start point is above the centre at 90 deg).
  const i32 sx = x + (i32)lround((double)radius * cos(a0));
  const i32 sy = y - (i32)lround((double)radius * sin(a0));
  const i32 ex = x + (i32)lround((double)radius * cos(a1));
  const i32 ey = y - (i32)lround((double)radius * sin(a1));
  i32 cur_x, cur_y;
  dc_cur_get(hdc, &cur_x, &cur_y);
  const int steps = (int)(radius > 720 ? 720 : radius < 16 ? 16 : radius);
  if (path_recording(hdc)) {
    path_rec* p = path_find(hdc, false);
    path_to(p, sx, sy);  // line from the current position to the arc start
    for (int i = 1; i <= steps; ++i) {
      const double a = a0 + (a1 - a0) * (double)i / (double)steps;
      path_to(p, x + (i32)lround((double)radius * cos(a)),
              y - (i32)lround((double)radius * sin(a)));
    }
  } else {
    draw_pen_line(hdc, cur_x, cur_y, sx, sy);
    i32 px = sx, py = sy;
    for (int i = 1; i <= steps; ++i) {
      const double a = a0 + (a1 - a0) * (double)i / (double)steps;
      const i32 nx = x + (i32)lround((double)radius * cos(a));
      const i32 ny = y - (i32)lround((double)radius * sin(a));
      draw_pen_line(hdc, px, py, nx, ny);
      px = nx; py = ny;
    }
  }
  dc_cur_set(hdc, ex, ey);
  return 1;
}

int TRT_GUEST_ABI trt_ArcTo(void* hdc, int l, int t, int r, int b, int sx,
                            int sy, int ex, int ey) {
  if (!trt_user32_dc_is_valid(hdc) || r <= l || b <= t) {
    log_line("gdi32: ArcTo -> FALSE (bad DC or empty bounding rectangle)");
    return 0;
  }
  // The arc starts where the radial line centre->(sx,sy) meets the ellipse
  // and ends where centre->(ex,ey) meets it; a line joins the current
  // position to the start, and the current position ends at the arc end.
  const double cx = ((double)l + (double)r) / 2.0;
  const double cy = ((double)t + (double)b) / 2.0;
  const double rx = ((double)r - (double)l) / 2.0;
  const double ry = ((double)b - (double)t) / 2.0;
  auto on_ellipse = [&](int px, int py, i32* ox, i32* oy) {
    const double dx = ((double)px - cx) / rx;
    const double dy = ((double)py - cy) / ry;
    const double len = sqrt(dx * dx + dy * dy);
    if (len == 0.0) { *ox = (i32)(cx + rx); *oy = (i32)cy; return; }
    *ox = (i32)lround(cx + rx * dx / len);
    *oy = (i32)lround(cy + ry * dy / len);
  };
  i32 start_x, start_y, end_x, end_y;
  on_ellipse(sx, sy, &start_x, &start_y);
  on_ellipse(ex, ey, &end_x, &end_y);
  i32 cur_x, cur_y;
  dc_cur_get(hdc, &cur_x, &cur_y);
  if (!path_recording(hdc)) draw_pen_line(hdc, cur_x, cur_y, start_x, start_y);
  const int rc = arc_common(hdc, l, t, r, b, sx, sy, ex, ey, 0);
  if (rc) dc_cur_set(hdc, end_x, end_y);
  return rc;
}

int TRT_GUEST_ABI trt_PolyDraw(void* hdc, const void* apt, const u8* abTypes,
                               int cpt) {
  if (apt && abTypes && cpt > 0) mf_rec_polydraw(hdc, (const i32*)apt, abTypes, cpt);
  if (!trt_user32_dc_is_valid(hdc) || !apt || !abTypes || cpt < 1) {
    log_line("gdi32: PolyDraw -> FALSE (bad DC, NULL points/types or <1)");
    return 0;
  }
  // Validate the whole stream first: a bad type mid-array must not leave
  // a half-drawn figure behind a FALSE return.
  // PT_CLOSEFIGURE=1 (flag), PT_LINETO=2, PT_BEZIERTO=4, PT_MOVETO=6.
  for (int i = 0; i < cpt;) {
    const u8 ty = abTypes[i] & 0xFEu;
    if (ty == 6 || ty == 2) { ++i; continue; }
    if (ty == 4) {
      if (i + 2 >= cpt || (abTypes[i + 1] & 0xFEu) != 4 ||
          (abTypes[i + 2] & 0xFEu) != 4) {
        log_line("gdi32: PolyDraw -> FALSE (PT_BEZIERTO needs 3 points)");
        return 0;
      }
      i += 3;
      continue;
    }
    char line[128];
    snprintf(line, sizeof(line),
             "gdi32: PolyDraw -> FALSE (unknown point type 0x%x at %d)",
             abTypes[i], i);
    log_line(line);
    return 0;
  }
  const i32* pt = (const i32*)apt;
  const bool rec = path_recording(hdc);
  path_rec* p = rec ? path_find(hdc, false) : nullptr;
  i32 cur_x, cur_y, sub_x, sub_y;
  dc_cur_get(hdc, &cur_x, &cur_y);
  sub_x = cur_x; sub_y = cur_y;
  for (int i = 0; i < cpt;) {
    const u8 raw = abTypes[i];
    const u8 ty = raw & 0xFEu;
    const i32 x = pt[i * 2], y = pt[i * 2 + 1];
    if (ty == 6) {  // PT_MOVETO
      if (rec) path_start(p, x, y);
      cur_x = sub_x = x; cur_y = sub_y = y;
      ++i;
    } else if (ty == 2) {  // PT_LINETO
      if (rec) path_to(p, x, y);
      else draw_pen_line(hdc, cur_x, cur_y, x, y);
      cur_x = x; cur_y = y;
      ++i;
    } else {  // PT_BEZIERTO: three points, curve from the current position
      if (rec) {
        path_add_bezier(p, pt + i * 2, 1);
      } else if (!dc_pen_is_null(hdc)) {
        i32 px = cur_x, py = cur_y;
        const int steps = 16;
        for (int s = 1; s <= steps; ++s) {
          const float t = (float)s / (float)steps, u = 1.0f - t;
          const i32 nx = (i32)(u * u * u * (float)cur_x +
              3.0f * u * u * t * (float)pt[i * 2] +
              3.0f * u * t * t * (float)pt[i * 2 + 2] +
              t * t * t * (float)pt[i * 2 + 4]);
          const i32 ny = (i32)(u * u * u * (float)cur_y +
              3.0f * u * u * t * (float)pt[i * 2 + 1] +
              3.0f * u * t * t * (float)pt[i * 2 + 3] +
              t * t * t * (float)pt[i * 2 + 5]);
          draw_pen_line(hdc, px, py, nx, ny);
          px = nx; py = ny;
        }
      }
      cur_x = pt[i * 2 + 4]; cur_y = pt[i * 2 + 5];
      if (abTypes[i + 2] & 1u) {  // PT_CLOSEFIGURE on the curve end
        if (rec) path_close(p);
        else draw_pen_line(hdc, cur_x, cur_y, sub_x, sub_y);
        cur_x = sub_x; cur_y = sub_y;
      }
      i += 3;
      continue;
    }
    if (raw & 1u) {  // PT_CLOSEFIGURE on the last point of the figure
      if (rec) path_close(p);
      else draw_pen_line(hdc, cur_x, cur_y, sub_x, sub_y);
      cur_x = sub_x; cur_y = sub_y;
    }
  }
  dc_cur_set(hdc, cur_x, cur_y);
  return 1;
}

// ---- tabbed / poly text ---------------------------------------------------
// The embedded face is monospace, so tab stops are exact in character
// cells: a tab advances to the next stop (explicit pixel stops when the
// caller supplies them, else every 8 cells).
namespace {
i32 tabbed_width(void* hdc, const u16* s, int c, int n_tabs,
                 const int* tabs, i32* cell_h) {
  trt_raster::text_style st;
  fill_text_style(hdc, &st);
  if (cell_h) *cell_h = st.height;
  const i32 adv = st.advance > 0 ? st.advance : 8;
  i32 x = 0;
  for (int i = 0; i < c; ++i) {
    if (s[i] != '\t') { x += adv; continue; }
    if (n_tabs == 1 && tabs && tabs[0] > 0) {
      x = (x / tabs[0] + 1) * tabs[0];
    } else if (n_tabs > 1 && tabs) {
      i32 next = -1;
      for (int t = 0; t < n_tabs; ++t)
        if (tabs[t] > x) { next = tabs[t]; break; }
      x = next >= 0 ? next : x + 8 * adv;
    } else {
      x = (x / (8 * adv) + 1) * (8 * adv);
    }
  }
  return x;
}
int tabbed_out_w(void* hdc, int x, int y, const u16* s, int c, int n_tabs,
                 const int* tabs, int tab_origin) {
  if (!trt_user32_dc_is_valid(hdc) || !s) {
    log_line("gdi32: TabbedTextOut -> 0 (bad DC or NULL string)");
    return 0;
  }
  if (c < 0) { c = 0; while (s[c]) ++c; }
  i32 cell_h = 0;
  const i32 width = tabbed_width(hdc, s, c, n_tabs, tabs, &cell_h);
  trt_raster::text_style st;
  fill_text_style(hdc, &st);
  const i32 adv = st.advance > 0 ? st.advance : 8;
  i32 pen = 0;
  int run = 0;
  for (int i = 0; i <= c; ++i) {
    if (i < c && s[i] != '\t') continue;
    if (i > run) {
      if (!textout_w(hdc, x + pen, y, s + run, i - run)) return 0;
      pen += (i - run) * adv;
    }
    if (i < c) {  // the tab: advance pen to the next stop
      const i32 rel = pen - (tab_origin - x);
      i32 next;
      if (n_tabs == 1 && tabs && tabs[0] > 0)
        next = (rel / tabs[0] + 1) * tabs[0];
      else if (n_tabs > 1 && tabs) {
        next = rel + 8 * adv;
        for (int t = 0; t < n_tabs; ++t)
          if (tabs[t] > rel) { next = tabs[t]; break; }
      } else
        next = (rel / (8 * adv) + 1) * (8 * adv);
      pen = next + (tab_origin - x);
      run = i + 1;
    }
  }
  return (int)(((u32)cell_h << 16) | ((u32)width & 0xFFFFu));
}
}  // namespace

int TRT_GUEST_ABI trt_gdi_TabbedTextOutW(void* hdc, int x, int y, const u16* s,
                                     int c, int n_tabs, const int* tabs,
                                     int tab_origin) {
  return tabbed_out_w(hdc, x, y, s, c, n_tabs, tabs, tab_origin);
}
int TRT_GUEST_ABI trt_gdi_TabbedTextOutA(void* hdc, int x, int y, const char* s,
                                     int c, int n_tabs, const int* tabs,
                                     int tab_origin) {
  if (!s) return 0;
  if (c < 0) { c = 0; while (s[c]) ++c; }
  if (c > 4096) c = 4096;
  u16 buf[512];
  u16* wide = c <= 512 ? buf : (u16*)malloc(sizeof(u16) * (size_t)c);
  if (!wide) return 0;
  for (int i = 0; i < c; ++i) wide[i] = (u16)(u8)s[i];
  const int rc = tabbed_out_w(hdc, x, y, wide, c, n_tabs, tabs, tab_origin);
  if (wide != buf) free(wide);
  return rc;
}
u32 TRT_GUEST_ABI trt_gdi_GetTabbedTextExtentW(void* hdc, const u16* s, int c,
                                           int n_tabs, const int* tabs) {
  if (!trt_user32_dc_is_valid(hdc) || !s) return 0;
  if (c < 0) { c = 0; while (s[c]) ++c; }
  i32 cell_h = 0;
  const i32 width = tabbed_width(hdc, s, c, n_tabs, tabs, &cell_h);
  return ((u32)cell_h << 16) | ((u32)width & 0xFFFFu);
}
u32 TRT_GUEST_ABI trt_gdi_GetTabbedTextExtentA(void* hdc, const char* s, int c,
                                           int n_tabs, const int* tabs) {
  if (!s) return 0;
  if (c < 0) { c = 0; while (s[c]) ++c; }
  if (c > 4096) c = 4096;
  u16 buf[512];
  u16* wide = c <= 512 ? buf : (u16*)malloc(sizeof(u16) * (size_t)c);
  if (!wide) return 0;
  for (int i = 0; i < c; ++i) wide[i] = (u16)(u8)s[i];
  const u32 rc = trt_gdi_GetTabbedTextExtentW(hdc, wide, c, n_tabs, tabs);
  if (wide != buf) free(wide);
  return rc;
}

int TRT_GUEST_ABI trt_PolyTextOutW(void* hdc, const void* ppt, int n) {
  if (!trt_user32_dc_is_valid(hdc) || !ppt || n < 1) {
    log_line("gdi32: PolyTextOutW -> FALSE (bad DC, NULL array or <1)");
    return 0;
  }
  // POLYTEXTW (PE64 layout): x,y,n,pad,lpstr,uiFlags,rcl[4],pad,pdx.
  const u8* p = (const u8*)ppt;
  for (int i = 0; i < n; ++i) {
    const u8* e = p + (size_t)i * 56;
    const i32 x = *(const i32*)(e + 0), y = *(const i32*)(e + 4);
    const u32 count = *(const u32*)(e + 8);
    const u16* str = *(u16* const*)(e + 16);
    const u32 flags = *(const u32*)(e + 24);
    const void* rcl = e + 28;
    const int* pdx = *(int* const*)(e + 48);
    if (!str) {
      log_line("gdi32: PolyTextOutW -> FALSE (NULL string in array)");
      return 0;
    }
    if (!trt_ExtTextOutW(hdc, x, y, flags, rcl, str, count, pdx)) return 0;
  }
  return 1;
}
int TRT_GUEST_ABI trt_PolyTextOutA(void* hdc, const void* ppt, int n) {
  if (!trt_user32_dc_is_valid(hdc) || !ppt || n < 1) {
    log_line("gdi32: PolyTextOutA -> FALSE (bad DC, NULL array or <1)");
    return 0;
  }
  const u8* p = (const u8*)ppt;
  for (int i = 0; i < n; ++i) {
    const u8* e = p + (size_t)i * 56;
    const i32 x = *(const i32*)(e + 0), y = *(const i32*)(e + 4);
    const u32 count = *(const u32*)(e + 8);
    const char* str = *(char* const*)(e + 16);
    const u32 flags = *(const u32*)(e + 24);
    const void* rcl = e + 28;
    const int* pdx = *(int* const*)(e + 48);
    if (!str) {
      log_line("gdi32: PolyTextOutA -> FALSE (NULL string in array)");
      return 0;
    }
    if (!trt_ExtTextOutA(hdc, x, y, flags, rcl, str, count, pdx)) return 0;
  }
  return 1;
}

// ---- metafile / printer / ICM: honest named failures ----------------------
// The console has no metafile recorder/player, no printer and no ICM
// colour management. These used to be absent (load-time import failure)
// or, for CreateDC(WINSPOOL), fake-succeed into the display raster. Now
// they resolve and fail by name, so a guest takes its documented
// no-printer / no-profile path (metafiles are implemented above).
namespace {
int gdi_named_fail(const char* fn, const char* what, int rc) {
  char line[192];
  snprintf(line, sizeof(line), "gdi32: %s -> %s (%s)", fn,
           rc == -1 ? "SP_ERROR" : rc == 0 ? "FALSE/NULL" : "0", what);
  log_line(line);
  return rc;
}
}  // namespace
#define GDI_NAMED_NULL(fn, what) \
  return (void*)(uintptr_t)gdi_named_fail(fn, what, 0)
#define GDI_NAMED_ZERO(fn, what) return gdi_named_fail(fn, what, 0)
#define GDI_NAMED_SP(fn, what) return gdi_named_fail(fn, what, -1)

// ---- metafile playback ----------------------------------------------------
// Records replay through the same GDI entry points a guest calls, under a
// SaveDC/RestoreDC bracket so the target DC's selection, text state, clip
// and viewport survive playback. Coordinates pass through the record
// stream's window/viewport mapping and world transform first.
static int TRT_GUEST_ABI trt_FillRgn(void* hdc, void* hrgn, void* hbr);
static int TRT_GUEST_ABI trt_FrameRgn(void* hdc, void* hrgn, void* hbr, int w, int h);
static int TRT_GUEST_ABI trt_PaintRgn(void* hdc, void* hrgn);
static int TRT_GUEST_ABI trt_InvertRgn(void* hdc, void* hrgn);
static int TRT_GUEST_ABI trt_OffsetClipRgn(void* hdc, int x, int y);
static int TRT_GUEST_ABI trt_SetTextCharacterExtra(void* hdc, int extra);
void* TRT_GUEST_ABI trt_CreatePalette(const void* logpal);
void* TRT_GUEST_ABI trt_SelectPalette(void* hdc, void* hpal, int force_bkgnd);
u32 TRT_GUEST_ABI trt_RealizePalette(void* hdc);
u32 TRT_GUEST_ABI trt_SetPaletteEntries(void* hpal, u32 start, u32 count,
                                        const void* entries);

struct mf_play {
  void* hdc = nullptr;
  bool enh = false;
  bool guest_table = false;  // Play*MetaFileRecord: table owned by caller
  std::vector<void*> table;
  std::vector<void*> created;  // objects to delete at end (not guest_table)
  void* sel[9] = {};           // current selection by OBJ_* type
  int played = 0, skipped = 0, failed = 0;
  int log_budget = 8;
  // Window/viewport mapping + world transform.
  double win_org_x = 0, win_org_y = 0, win_ext_x = 1, win_ext_y = 1;
  double vp_org_x = 0, vp_org_y = 0, vp_ext_x = 1, vp_ext_y = 1;
  float wx[6] = {1, 0, 0, 1, 0, 0};
  int map_mode = 1;
  i32 cur_x = 0, cur_y = 0;
  bool path_open = false;
  int saved_level = 0;
};

void mf_play_log(mf_play* pl, const char* what, u32 type) {
  if (pl->log_budget <= 0) return;
  --pl->log_budget;
  char line[176];
  snprintf(line, sizeof(line), "gdi32: %s metafile record type %u (0x%x) %s",
           pl->enh ? "EMF" : "WMF", type, type, what);
  log_line(line);
}

double mf_scale_x(const mf_play* pl) {
  return pl->win_ext_x != 0 ? pl->vp_ext_x / pl->win_ext_x : 1.0;
}
double mf_scale_y(const mf_play* pl) {
  return pl->win_ext_y != 0 ? pl->vp_ext_y / pl->win_ext_y : 1.0;
}

void mf_xform_pt(const mf_play* pl, double x, double y, i32* ox, i32* oy) {
  const double x1 = x * pl->wx[0] + y * pl->wx[2] + pl->wx[4];
  const double y1 = x * pl->wx[1] + y * pl->wx[3] + pl->wx[5];
  double dx, dy;
  if (pl->map_mode >= 2 && pl->map_mode <= 6) {
    // Fixed-unit modes (96 dpi reference): y grows upward in logical units.
    static const double k_unit[7] = {0, 0, 96.0 / 254.0, 96.0 / 2540.0,
                                     0.96, 0.096, 96.0 / 1440.0};
    const double u = k_unit[pl->map_mode];
    dx = pl->vp_org_x + (x1 - pl->win_org_x) * u;
    dy = pl->vp_org_y - (y1 - pl->win_org_y) * u;
  } else {
    dx = pl->vp_org_x + (x1 - pl->win_org_x) * mf_scale_x(pl);
    dy = pl->vp_org_y + (y1 - pl->win_org_y) * mf_scale_y(pl);
  }
  *ox = (i32)lround(dx);
  *oy = (i32)lround(dy);
}

// Transform a logical rect [l,r) x [t,b) to device, normalizing flips.
void mf_xform_rect(const mf_play* pl, i32 l, i32 t, i32 r, i32 b, i32 out[4]) {
  i32 x0, y0, x1, y1;
  mf_xform_pt(pl, l, t, &x0, &y0);
  mf_xform_pt(pl, r, b, &x1, &y1);
  out[0] = x0 < x1 ? x0 : x1;
  out[1] = y0 < y1 ? y0 : y1;
  out[2] = x0 < x1 ? x1 : x0;
  out[3] = y0 < y1 ? y1 : y0;
}

static std::vector<i32> mf_xform_pts(const mf_play* pl, const i32* pts, int n) {
  std::vector<i32> out((size_t)n * 2);
  for (int i = 0; i < n; ++i)
    mf_xform_pt(pl, pts[i * 2], pts[i * 2 + 1], &out[i * 2], &out[i * 2 + 1]);
  return out;
}

void* mf_table_get(mf_play* pl, int idx) {
  if (idx < 0 || idx >= (int)pl->table.size()) return nullptr;
  return pl->table[(size_t)idx];
}

void mf_table_store(mf_play* pl, int idx, void* handle) {
  if (idx < 0 || idx > 65536) return;
  if (idx >= (int)pl->table.size()) pl->table.resize((size_t)idx + 1, nullptr);
  void* old = pl->table[(size_t)idx];
  if (old && old != handle && !pl->guest_table) {
    // Replacing a live table object: deselect first if needed, then delete.
    for (int i = 0; i < 9; ++i)
      if (pl->sel[i] == old) pl->sel[i] = nullptr;
    trt_DeleteObject(old);
  }
  pl->table[(size_t)idx] = handle;
  if (handle && !pl->guest_table) pl->created.push_back(handle);
}

int mf_table_free_slot(mf_play* pl) {
  for (size_t i = 0; i < pl->table.size(); ++i)
    if (!pl->table[i]) return (int)i;
  pl->table.push_back(nullptr);
  return (int)pl->table.size() - 1;
}

void mf_table_delete(mf_play* pl, int idx) {
  void* h = mf_table_get(pl, idx);
  if (!h) return;
  pl->table[(size_t)idx] = nullptr;
  if (pl->guest_table) return;  // caller's table: caller deletes
  for (int i = 0; i < 9; ++i) {
    if (pl->sel[i] == h) {
      // Never leave a deleted object selected into the target DC.
      void* stock = i == 1   ? trt_GetStockObject(7)    // BLACK_PEN
                    : i == 2 ? trt_GetStockObject(0)    // WHITE_BRUSH
                    : i == 6 ? trt_GetStockObject(13)   // SYSTEM_FONT
                             : nullptr;
      if (stock) trt_SelectObject(pl->hdc, stock);
      pl->sel[i] = stock;
    }
  }
  trt_DeleteObject(h);
}

// Select a table/stock object into the target DC (region = clip region).
bool mf_play_select(mf_play* pl, void* handle) {
  if (!handle) return false;
  const u32 type = trt_GetObjectType(handle);
  if (type == 8) return trt_SelectClipRgn(pl->hdc, handle) != 0;
  if (type == 5) {  // palette
    pl->sel[5] = handle;
    return trt_SelectPalette(pl->hdc, handle, 0) != nullptr;
  }
  if (!trt_SelectObject(pl->hdc, handle)) return false;
  if (type < 9) pl->sel[type] = handle;
  return true;
}

// Resolve an EMF ihObject / WMF index (stock flags included) to a handle.
void* mf_resolve_index(mf_play* pl, u32 ih) {
  if (pl->enh && (ih & 0x80000000u)) return trt_GetStockObject((i32)(ih & 0x7FFFFFFFu));
  if (!pl->enh && (ih & 0x8000u)) return trt_GetStockObject((i32)(ih & 0x7FFFu));
  return mf_table_get(pl, (int)ih);
}

// Temporary region object from logical rects, transformed to device units.
// Caller deletes with trt_DeleteObject.
void* mf_temp_region(mf_play* pl, const rg_rects& logical) {
  rg_rects dev;
  for (const rg_rect& q : logical) {
    i32 r[4];
    mf_xform_rect(pl, q.l, q.t, q.r, q.b, r);
    if (r[2] > r[0] && r[3] > r[1]) dev.push_back(rg_rect{r[0], r[1], r[2], r[3]});
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  rg_store(&g_objs[slot], rg_normalize(std::move(dev)));
  return make_handle(slot);
}

// Parse RGNDATA (header + rects) at p with cb bytes into logical rects.
bool mf_parse_rgndata(const u8* p, u32 cb, rg_rects* out) {
  out->clear();
  if (cb == 0) return true;
  if (cb < 32) return false;
  const u32 hdr = mf_rd32(p);
  const u32 count = mf_rd32(p + 8);
  if (hdr < 32 || (u64)cb < (u64)hdr + (u64)count * 16u || count > RG_MAX_RECTS)
    return false;
  for (u32 i = 0; i < count; ++i) {
    const u8* rc = p + hdr + i * 16;
    const rg_rect q{mf_rdi32(rc), mf_rdi32(rc + 4), mf_rdi32(rc + 8),
                    mf_rdi32(rc + 12)};
    if (q.r > q.l && q.b > q.t) out->push_back(q);
  }
  return true;
}

void mf_play_begin(mf_play* pl, void* hdc, bool enh) {
  pl->hdc = hdc;
  pl->enh = enh;
  i32 w = trt_raster::width(hdc), h = trt_raster::height(hdc);
  if (w <= 0) w = 1920;
  if (h <= 0) h = 1080;
  pl->win_ext_x = pl->vp_ext_x = w;
  pl->win_ext_y = pl->vp_ext_y = h;
  pl->saved_level = trt_SaveDC(hdc);
}

int mf_play_end(mf_play* pl) {
  if (pl->saved_level > 0) trt_RestoreDC(pl->hdc, pl->saved_level);
  if (!pl->guest_table) {
    for (void* h : pl->created) trt_DeleteObject(h);
  }
  pl->created.clear();
  if (pl->failed > 0 || pl->skipped > 0) {
    char line[176];
    snprintf(line, sizeof(line),
             "gdi32: %s playback played=%d skipped=%d failed=%d -> %s",
             pl->enh ? "EMF" : "WMF", pl->played, pl->skipped, pl->failed,
             pl->failed > 0 ? "FALSE (incomplete picture)" : "TRUE");
    log_line(line);
  }
  return pl->failed > 0 ? 0 : 1;
}

// RESTOREDC record: level -1 is relative; a positive level counts saves
// inside the metafile, offset by the playback bracket's own SaveDC.
bool mf_play_restore(mf_play* pl, i32 level) {
  if (level < 0) return trt_RestoreDC(pl->hdc, -1) != 0;
  return trt_RestoreDC(pl->hdc, level + pl->saved_level - 1) != 0;
}


// Replay one EMF record. Returns false only for a structurally invalid
// record (playback aborts); unsupported records count as failed/skipped.
bool mf_play_emf_record(mf_play* pl, const u8* rec, u32 size) {
  const u32 type = mf_rd32(rec);
  const u8* p = rec + 8;
  const u32 n = size - 8;
  auto need = [&](u32 bytes) { return n >= bytes; };
  auto fail = [&]() {
    ++pl->failed;
    mf_play_log(pl, "unsupported -> skipped, picture incomplete", type);
    return true;
  };
  auto skip_ok = [&](const char* why) {
    ++pl->skipped;
    mf_play_log(pl, why, type);
    return true;
  };
  i32 r[4];
  switch (type) {
    case 1:  // EMR_HEADER
    case 14: // EMR_EOF
      ++pl->played;
      return true;
    case 70: {  // EMR_GDICOMMENT
      if (need(8) && mf_rd32(p + 4) == 0x2B464D45u)  // "EMF+"
        return fail();
      return skip_ok("comment ignored (Windows semantics)");
    }
    case 2: case 3: case 4: case 5: case 6:    // POLYBEZIER/POLYGON/POLYLINE/TO
    case 85: case 86: case 87: case 88: case 89: {  // 16-bit forms
      if (!need(20)) return false;
      const u32 count = mf_rd32(p + 16);
      const bool is16 = type >= 85;
      if (count > (1u << 20) || !need(20 + count * (is16 ? 4 : 8)))
        return false;
      std::vector<i32> pts((size_t)count * 2);
      for (u32 i = 0; i < count; ++i) {
        if (is16) {
          pts[i * 2] = mf_rdi16(p + 20 + i * 4);
          pts[i * 2 + 1] = mf_rdi16(p + 22 + i * 4);
        } else {
          pts[i * 2] = mf_rdi32(p + 20 + i * 8);
          pts[i * 2 + 1] = mf_rdi32(p + 24 + i * 8);
        }
      }
      const int kind = type == 2 || type == 85 ? 0   // bezier
                       : type == 3 || type == 86 ? 1 // polygon
                       : type == 4 || type == 87 ? 2 // polyline
                       : type == 5 || type == 88 ? 3 // bezierto
                                                 : 4;  // polylineto
      bool ok = false;
      if (kind == 1 || kind == 2) {
        auto dev = mf_xform_pts(pl, pts.data(), (int)count);
        ok = kind == 1 ? trt_Polygon(pl->hdc, dev.data(), (int)count)
                       : trt_Polyline(pl->hdc, dev.data(), (int)count);
      } else if (kind == 0) {
        auto dev = mf_xform_pts(pl, pts.data(), (int)count);
        ok = trt_PolyBezier(pl->hdc, dev.data(), count);
        if (count) { pl->cur_x = pts[(count - 1) * 2]; pl->cur_y = pts[(count - 1) * 2 + 1]; }
      } else {
        // TO forms continue from the current position.
        std::vector<i32> all;
        all.push_back(pl->cur_x); all.push_back(pl->cur_y);
        all.insert(all.end(), pts.begin(), pts.end());
        auto dev = mf_xform_pts(pl, all.data(), (int)count + 1);
        if (kind == 4) {
          i32 mx, my;
          mf_xform_pt(pl, pl->cur_x, pl->cur_y, &mx, &my);
          trt_MoveToEx(pl->hdc, mx, my, nullptr);
          ok = trt_PolylineTo(pl->hdc, dev.data() + 2, (int)count);
        } else {
          ok = trt_PolyBezier(pl->hdc, dev.data(), count + 1);
        }
        if (count) { pl->cur_x = pts[(count - 1) * 2]; pl->cur_y = pts[(count - 1) * 2 + 1]; }
      }
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 7: case 8: case 90: case 91: {  // POLYPOLYLINE/POLYPOLYGON (+16)
      if (!need(24)) return false;
      const u32 npoly = mf_rd32(p + 16);
      const u32 total = mf_rd32(p + 20);
      const bool is16 = type >= 90;
      if (npoly > 65536 || total > (1u << 20) ||
          !need(24 + npoly * 4 + total * (is16 ? 4 : 8)))
        return false;
      const u8* counts = p + 24;
      const u8* points = counts + npoly * 4;
      u32 off = 0;
      bool ok = true;
      for (u32 i = 0; i < npoly; ++i) {
        const u32 c = mf_rd32(counts + i * 4);
        if (off + c > total) return false;
        std::vector<i32> pts((size_t)c * 2);
        for (u32 k = 0; k < c; ++k) {
          if (is16) {
            pts[k * 2] = mf_rdi16(points + (off + k) * 4);
            pts[k * 2 + 1] = mf_rdi16(points + (off + k) * 4 + 2);
          } else {
            pts[k * 2] = mf_rdi32(points + (off + k) * 8);
            pts[k * 2 + 1] = mf_rdi32(points + (off + k) * 8 + 4);
          }
        }
        auto dev = mf_xform_pts(pl, pts.data(), (int)c);
        const bool polygon = type == 8 || type == 91;
        if (c >= 2 &&
            !(polygon ? trt_Polygon(pl->hdc, dev.data(), (int)c)
                      : trt_Polyline(pl->hdc, dev.data(), (int)c)))
          ok = false;
        off += c;
      }
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 56: case 92: {  // EMR_POLYDRAW / 16
      if (!need(20)) return false;
      const u32 count = mf_rd32(p + 16);
      const bool is16 = type == 92;
      if (count > (1u << 20) || !need(20 + count * (is16 ? 4 : 8) + count))
        return false;
      std::vector<i32> pts((size_t)count * 2);
      for (u32 i = 0; i < count; ++i) {
        if (is16) {
          pts[i * 2] = mf_rdi16(p + 20 + i * 4);
          pts[i * 2 + 1] = mf_rdi16(p + 22 + i * 4);
        } else {
          pts[i * 2] = mf_rdi32(p + 20 + i * 8);
          pts[i * 2 + 1] = mf_rdi32(p + 24 + i * 8);
        }
      }
      auto dev = mf_xform_pts(pl, pts.data(), (int)count);
      const u8* types = p + 20 + count * (is16 ? 4 : 8);
      if (trt_PolyDraw(pl->hdc, dev.data(), types, (int)count)) ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 9: case 10: case 11: case 12: {  // window/viewport ext/org
      if (!need(8)) return false;
      const i32 x = mf_rdi32(p), y = mf_rdi32(p + 4);
      if (type == 9) { pl->win_ext_x = x; pl->win_ext_y = y; }
      if (type == 10) { pl->vp_ext_x = x; pl->vp_ext_y = y; }
      if (type == 11) { pl->vp_org_x = x; pl->vp_org_y = y; }
      if (type == 12) { pl->win_org_x = x; pl->win_org_y = y; }
      ++pl->played;
      return true;
    }
    case 31: case 32: {  // SCALE*EXTEX
      if (!need(16)) return false;
      const i32 xn = mf_rdi32(p), xd = mf_rdi32(p + 4);
      const i32 yn = mf_rdi32(p + 8), yd = mf_rdi32(p + 12);
      if (!xd || !yd) return fail();
      if (type == 31) {
        pl->vp_ext_x *= (double)xn / xd;
        pl->vp_ext_y *= (double)yn / yd;
      } else {
        pl->win_ext_x *= (double)xn / xd;
        pl->win_ext_y *= (double)yn / yd;
      }
      ++pl->played;
      return true;
    }
    case 13:  // SETBRUSHORGEX: hatch alignment only; our hatch is solid
    case 16:  // SETMAPPERFLAGS
    case 23:  // SETCOLORADJUSTMENT
    case 58:  // SETMITERLIMIT
      return skip_ok("ignored (no effect on this raster)");
    case 15: {  // SETPIXELV
      if (!need(12)) return false;
      i32 x, y;
      mf_xform_pt(pl, mf_rdi32(p), mf_rdi32(p + 4), &x, &y);
      trt_SetPixel(pl->hdc, x, y, mf_rd32(p + 8));
      ++pl->played;
      return true;
    }
    case 17: if (need(4)) { pl->map_mode = mf_rdi32(p); ++pl->played; return true; } return false;
    case 18: if (need(4)) { trt_SetBkMode(pl->hdc, mf_rdi32(p)); ++pl->played; return true; } return false;
    case 19: if (need(4)) { trt_SetPolyFillMode(pl->hdc, mf_rdi32(p)); ++pl->played; return true; } return false;
    case 20: if (need(4)) { trt_SetROP2(pl->hdc, mf_rdi32(p)); ++pl->played; return true; } return false;
    case 21: if (need(4)) { trt_SetStretchBltMode(pl->hdc, mf_rdi32(p)); ++pl->played; return true; } return false;
    case 22: if (need(4)) { trt_SetTextAlign(pl->hdc, mf_rd32(p)); ++pl->played; return true; } return false;
    case 24: if (need(4)) { trt_SetTextColor(pl->hdc, mf_rd32(p)); ++pl->played; return true; } return false;
    case 25: if (need(4)) { trt_SetBkColor(pl->hdc, mf_rd32(p)); ++pl->played; return true; } return false;
    case 26: {  // OFFSETCLIPRGN
      if (!need(8)) return false;
      const i32 dx = (i32)lround(mf_rdi32(p) * mf_scale_x(pl));
      const i32 dy = (i32)lround(mf_rdi32(p + 4) * mf_scale_y(pl));
      if (trt_OffsetClipRgn(pl->hdc, dx, dy)) ++pl->played; else ++pl->failed;
      return true;
    }
    case 27: case 54: {  // MOVETOEX / LINETO
      if (!need(8)) return false;
      const i32 lx = mf_rdi32(p), ly = mf_rdi32(p + 4);
      i32 x, y;
      mf_xform_pt(pl, lx, ly, &x, &y);
      const bool ok = type == 27 ? trt_MoveToEx(pl->hdc, x, y, nullptr)
                                 : trt_LineTo(pl->hdc, x, y);
      pl->cur_x = lx; pl->cur_y = ly;
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 28:  // SETMETARGN
      return skip_ok("meta region is the current clip on this raster");
    case 29: case 30: {  // EXCLUDE/INTERSECTCLIPRECT
      if (!need(16)) return false;
      mf_xform_rect(pl, mf_rdi32(p), mf_rdi32(p + 4), mf_rdi32(p + 8),
                    mf_rdi32(p + 12), r);
      const int t = type == 30
                        ? trt_IntersectClipRect(pl->hdc, r[0], r[1], r[2], r[3])
                        : trt_ExcludeClipRect(pl->hdc, r[0], r[1], r[2], r[3]);
      if (t) ++pl->played; else ++pl->failed;
      return true;
    }
    case 33: trt_SaveDC(pl->hdc); ++pl->played; return true;
    case 34:
      if (!need(4)) return false;
      if (mf_play_restore(pl, mf_rdi32(p))) ++pl->played; else ++pl->failed;
      return true;
    case 35: case 36: {  // SET/MODIFYWORLDTRANSFORM
      if (!need(24)) return false;
      float xf[6];
      for (int i = 0; i < 6; ++i) {
        const u32 v = mf_rd32(p + i * 4);
        memcpy(&xf[i], &v, 4);
      }
      if (type == 35) {
        memcpy(pl->wx, xf, sizeof(xf));
      } else {
        if (!need(28)) return false;
        const u32 mode = mf_rd32(p + 24);
        if (mode == 1) {  // MWT_IDENTITY
          float id[6] = {1, 0, 0, 1, 0, 0};
          memcpy(pl->wx, id, sizeof(id));
        } else if (mode == 2 || mode == 3) {  // LEFT/RIGHTMULTIPLY
          float a[6], b[6], o[6];
          memcpy(a, mode == 2 ? xf : pl->wx, sizeof(a));
          memcpy(b, mode == 2 ? pl->wx : xf, sizeof(b));
          o[0] = a[0] * b[0] + a[1] * b[2];
          o[1] = a[0] * b[1] + a[1] * b[3];
          o[2] = a[2] * b[0] + a[3] * b[2];
          o[3] = a[2] * b[1] + a[3] * b[3];
          o[4] = a[4] * b[0] + a[5] * b[2] + b[4];
          o[5] = a[4] * b[1] + a[5] * b[3] + b[5];
          memcpy(pl->wx, o, sizeof(o));
        } else return fail();
      }
      ++pl->played;
      return true;
    }
    case 37: {  // SELECTOBJECT
      if (!need(4)) return false;
      void* h = mf_resolve_index(pl, mf_rd32(p));
      if (h && mf_play_select(pl, h)) ++pl->played; else ++pl->failed;
      return true;
    }
    case 38: {  // CREATEPEN
      if (!need(20)) return false;
      const u32 ih = mf_rd32(p);
      const u32 style = mf_rd32(p + 4);
      i32 width = mf_rdi32(p + 8);
      width = (i32)lround(width * fabs(mf_scale_x(pl)));
      void* h = trt_CreatePen((int)(style & 0xFFu), width, mf_rd32(p + 16));
      mf_table_store(pl, (int)ih, h);
      if (h) ++pl->played; else ++pl->failed;
      return true;
    }
    case 95: {  // EXTCREATEPEN
      if (!need(24)) return false;
      const u32 ih = mf_rd32(p);
      const u8* lp = p + 20;  // LOGPENEX
      const u32 style = mf_rd32(lp);
      i32 width = (i32)mf_rd32(lp + 4);
      const u32 brush_style = mf_rd32(lp + 8);
      width = (i32)lround(width * fabs(mf_scale_x(pl)));
      void* h = trt_CreatePen((int)(style & 0xFFu), width, mf_rd32(lp + 12));
      mf_table_store(pl, (int)ih, h);
      if (h && brush_style == 0) ++pl->played;  // BS_SOLID
      else { ++pl->failed; mf_play_log(pl, "non-solid extended pen approximated", type); }
      return true;
    }
    case 39: {  // CREATEBRUSHINDIRECT
      if (!need(16)) return false;
      const u32 ih = mf_rd32(p);
      const u32 style = mf_rd32(p + 4);
      void* h = nullptr;
      if (style == 0) h = trt_CreateSolidBrush(mf_rd32(p + 8));
      else if (style == 1) h = trt_GetStockObject(5);  // BS_NULL
      else if (style == 2) h = trt_CreateHatchBrush((int)mf_rd32(p + 12), mf_rd32(p + 8));
      mf_table_store(pl, (int)ih, h);
      if (h) ++pl->played;
      else { ++pl->failed; mf_play_log(pl, "pattern brush not modeled", type); }
      return true;
    }
    case 82: {  // EXTCREATEFONTINDIRECTW
      if (!need(4 + LF_BYTES)) return false;
      void* h = trt_CreateFontIndirectW(p + 4);
      mf_table_store(pl, (int)mf_rd32(p), h);
      if (h) ++pl->played; else ++pl->failed;
      return true;
    }
    case 40: {  // DELETEOBJECT
      if (!need(4)) return false;
      const u32 ih = mf_rd32(p);
      if (!(ih & 0x80000000u)) mf_table_delete(pl, (int)ih);
      ++pl->played;
      return true;
    }
    case 41: {  // ANGLEARC
      if (!need(24)) return false;
      i32 x, y;
      mf_xform_pt(pl, mf_rdi32(p), mf_rdi32(p + 4), &x, &y);
      const u32 radius = (u32)lround(mf_rd32(p + 8) * fabs(mf_scale_x(pl)));
      float start, sweep;
      u32 v = mf_rd32(p + 12); memcpy(&start, &v, 4);
      v = mf_rd32(p + 16); memcpy(&sweep, &v, 4);
      if (trt_AngleArc(pl->hdc, x, y, radius, start, sweep)) ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 42: case 43: case 44: {  // ELLIPSE/RECTANGLE/ROUNDRECT
      if (!need(16)) return false;
      mf_xform_rect(pl, mf_rdi32(p), mf_rdi32(p + 4), mf_rdi32(p + 8) + 1,
                    mf_rdi32(p + 12) + 1, r);
      bool ok;
      if (type == 42) ok = trt_Ellipse(pl->hdc, r[0], r[1], r[2], r[3]);
      else if (type == 43) ok = trt_Rectangle(pl->hdc, r[0], r[1], r[2], r[3]);
      else {
        if (!need(24)) return false;
        const i32 w = (i32)lround(mf_rdi32(p + 16) * fabs(mf_scale_x(pl)));
        const i32 h = (i32)lround(mf_rdi32(p + 20) * fabs(mf_scale_y(pl)));
        ok = trt_RoundRect(pl->hdc, r[0], r[1], r[2], r[3], w, h);
      }
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 45: case 46: case 47: case 55: {  // ARC/CHORD/PIE/ARCTO
      if (!need(32)) return false;
      mf_xform_rect(pl, mf_rdi32(p), mf_rdi32(p + 4), mf_rdi32(p + 8) + 1,
                    mf_rdi32(p + 12) + 1, r);
      i32 sx, sy, ex, ey;
      mf_xform_pt(pl, mf_rdi32(p + 16), mf_rdi32(p + 20), &sx, &sy);
      mf_xform_pt(pl, mf_rdi32(p + 24), mf_rdi32(p + 28), &ex, &ey);
      bool ok;
      if (type == 45) ok = trt_Arc(pl->hdc, r[0], r[1], r[2], r[3], sx, sy, ex, ey);
      else if (type == 46) ok = trt_Chord(pl->hdc, r[0], r[1], r[2], r[3], sx, sy, ex, ey);
      else if (type == 47) ok = trt_Pie(pl->hdc, r[0], r[1], r[2], r[3], sx, sy, ex, ey);
      else ok = trt_ArcTo(pl->hdc, r[0], r[1], r[2], r[3], sx, sy, ex, ey);
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 48: {  // SELECTPALETTE
      if (!need(4)) return false;
      void* h = mf_resolve_index(pl, mf_rd32(p));
      if (h && mf_play_select(pl, h)) ++pl->played; else ++pl->failed;
      return true;
    }
    case 49: {  // CREATEPALETTE
      if (!need(8)) return false;
      const u32 ih = mf_rd32(p);
      void* h = trt_CreatePalette(p + 4);  // LOGPALETTE follows ihPal
      mf_table_store(pl, (int)ih, h);
      if (h) ++pl->played; else ++pl->failed;
      return true;
    }
    case 50: {  // SETPALETTEENTRIES
      if (!need(12)) return false;
      void* h = mf_resolve_index(pl, mf_rd32(p));
      const u32 start = mf_rd32(p + 4), count = mf_rd32(p + 8);
      if (!h || !need(12 + count * 4)) return fail();
      trt_SetPaletteEntries(h, start, count, p + 12);
      ++pl->played;
      return true;
    }
    case 51:  // RESIZEPALETTE
    case 52:  // REALIZEPALETTE
      if (type == 52) trt_RealizePalette(pl->hdc);
      return skip_ok("palette realization is identity on an RGB raster");
    case 53: {  // EXTFLOODFILL
      if (!need(16)) return false;
      i32 x, y;
      mf_xform_pt(pl, mf_rdi32(p), mf_rdi32(p + 4), &x, &y);
      if (trt_ExtFloodFill(pl->hdc, x, y, mf_rd32(p + 8), mf_rd32(p + 12)))
        ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 57:  // SETARCDIRECTION
      if (need(4) && mf_rd32(p) == 2) { ++pl->played; return true; }  // CCW
      return fail();
    case 59: pl->path_open = trt_BeginPath(pl->hdc) != 0; ++pl->played; return true;
    case 60: pl->path_open = false;
      if (trt_EndPath(pl->hdc)) ++pl->played; else ++pl->failed;
      return true;
    case 61: if (trt_CloseFigure(pl->hdc)) ++pl->played; else ++pl->failed; return true;
    case 62: if (trt_FillPath(pl->hdc)) ++pl->played; else ++pl->failed; return true;
    case 63: if (trt_StrokeAndFillPath(pl->hdc)) ++pl->played; else ++pl->failed; return true;
    case 64: if (trt_StrokePath(pl->hdc)) ++pl->played; else ++pl->failed; return true;
    case 65: if (trt_FlattenPath(pl->hdc)) ++pl->played; else ++pl->failed; return true;
    case 66: return fail();  // WIDENPATH not implemented in the bridge
    case 67: {  // SELECTCLIPPATH
      if (!need(4)) return false;
      if (trt_SelectClipPath(pl->hdc, mf_rdi32(p))) ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 68: pl->path_open = false; trt_AbortPath(pl->hdc); ++pl->played; return true;
    case 71: case 72: case 73: case 74: {  // FILL/FRAME/INVERT/PAINTRGN
      if (!need(20)) return false;
      const u32 cb = mf_rd32(p + 16);
      size_t off = 20;
      void* brush = nullptr;
      i32 fw = 0, fh = 0;
      if (type == 71 || type == 72) {
        if (!need(24)) return false;
        brush = mf_resolve_index(pl, mf_rd32(p + 20));
        off = 24;
        if (type == 72) {
          if (!need(32)) return false;
          fw = (i32)lround(mf_rdi32(p + 24) * fabs(mf_scale_x(pl)));
          fh = (i32)lround(mf_rdi32(p + 28) * fabs(mf_scale_y(pl)));
          off = 32;
        }
      }
      if (!need((u32)off + cb)) return false;
      rg_rects logical;
      if (!mf_parse_rgndata(p + off, cb, &logical)) return false;
      void* region = mf_temp_region(pl, logical);
      if (!region) { ++pl->failed; return true; }
      bool ok;
      if (type == 71) ok = brush && trt_FillRgn(pl->hdc, region, brush);
      else if (type == 72) ok = brush && trt_FrameRgn(pl->hdc, region, brush, fw, fh);
      else if (type == 73) ok = trt_InvertRgn(pl->hdc, region);
      else ok = trt_PaintRgn(pl->hdc, region);
      trt_DeleteObject(region);
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 75: {  // EXTSELECTCLIPRGN
      if (!need(8)) return false;
      const u32 cb = mf_rd32(p);
      const i32 mode = mf_rdi32(p + 4);
      if (cb == 0) {
        if (trt_SelectClipRgn(pl->hdc, nullptr)) ++pl->played;
        else ++pl->failed;
        return true;
      }
      if (!need(8 + cb)) return false;
      rg_rects logical;
      if (!mf_parse_rgndata(p + 8, cb, &logical)) return false;
      void* region = mf_temp_region(pl, logical);
      if (!region) { ++pl->failed; return true; }
      const int t = trt_ExtSelectClipRgn(pl->hdc, region, mode);
      trt_DeleteObject(region);
      if (t) ++pl->played; else ++pl->failed;
      return true;
    }
    case 76: case 77: {  // BITBLT / STRETCHBLT
      // bounds, xDest,yDest,cxDest,cyDest, rop, xSrc,ySrc, xform, bk, usage,
      // offBmi,cbBmi,offBits,cbBits [, cxSrc,cySrc]
      if (!need(92)) return false;
      const i32 dx = mf_rdi32(p + 16), dy = mf_rdi32(p + 20);
      const i32 dw = mf_rdi32(p + 24), dh = mf_rdi32(p + 28);
      const u32 rop = mf_rd32(p + 32);
      const i32 sx = mf_rdi32(p + 36), sy = mf_rdi32(p + 40);
      const u32 usage = mf_rd32(p + 72);
      const u32 off_bmi = mf_rd32(p + 76), cb_bmi = mf_rd32(p + 80);
      const u32 off_bits = mf_rd32(p + 84), cb_bits = mf_rd32(p + 88);
      i32 dev[4];
      mf_xform_rect(pl, dx, dy, dx + dw, dy + dh, dev);
      bool ok = false;
      if (cb_bits == 0) {
        ok = trt_PatBlt(pl->hdc, dev[0], dev[1], dev[2] - dev[0],
                        dev[3] - dev[1], rop);
      } else if (off_bmi + cb_bmi <= size && off_bits + cb_bits <= size) {
        const i32 sw = type == 77 && need(100) ? mf_rdi32(p + 92) : dw;
        const i32 sh = type == 77 && need(100) ? mf_rdi32(p + 96) : dh;
        ok = trt_StretchDIBits(pl->hdc, dev[0], dev[1], dev[2] - dev[0],
                               dev[3] - dev[1], sx, sy, sw, sh,
                               rec + off_bits, rec + off_bmi, usage, rop) != 0;
      }
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 80: case 81: {  // SETDIBITSTODEVICE / STRETCHDIBITS
      if (!need(64)) return false;
      const i32 dx = mf_rdi32(p + 16), dy = mf_rdi32(p + 20);
      const i32 sx = mf_rdi32(p + 24), sy = mf_rdi32(p + 28);
      const i32 sw = mf_rdi32(p + 32), sh = mf_rdi32(p + 36);
      const u32 off_bmi = mf_rd32(p + 40), cb_bmi = mf_rd32(p + 44);
      const u32 off_bits = mf_rd32(p + 48), cb_bits = mf_rd32(p + 52);
      const u32 usage = mf_rd32(p + 56);
      if (off_bmi + cb_bmi > size || off_bits + cb_bits > size) return false;
      i32 dev[4];
      bool ok;
      if (type == 80) {
        const u32 start = mf_rd32(p + 60);
        const u32 scans = need(68) ? mf_rd32(p + 64) : (u32)sh;
        mf_xform_rect(pl, dx, dy, dx + sw, dy + sh, dev);
        ok = trt_SetDIBitsToDevice(pl->hdc, dev[0], dev[1],
                                   (u32)(dev[2] - dev[0]),
                                   (u32)(dev[3] - dev[1]), sx, sy, start,
                                   scans, rec + off_bits, rec + off_bmi,
                                   usage) != 0;
      } else {
        if (!need(76)) return false;
        const u32 rop = mf_rd32(p + 60);
        const i32 dw = mf_rdi32(p + 64), dh = mf_rdi32(p + 68);
        mf_xform_rect(pl, dx, dy, dx + dw, dy + dh, dev);
        ok = trt_StretchDIBits(pl->hdc, dev[0], dev[1], dev[2] - dev[0],
                               dev[3] - dev[1], sx, sy, sw, sh,
                               rec + off_bits, rec + off_bmi, usage, rop) != 0;
      }
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 83: case 84: {  // EXTTEXTOUTA/W
      // bounds, graphicsMode, exScale, eyScale, EMRTEXT{ptl,nChars,
      // offString,fOptions,rcl,offDx}
      if (!need(28 + 40)) return false;
      const u8* et = p + 28;
      const i32 lx = mf_rdi32(et), ly = mf_rdi32(et + 4);
      const u32 count = mf_rd32(et + 8);
      const u32 off_str = mf_rd32(et + 12);
      const u32 options = mf_rd32(et + 16);
      const u32 off_dx = mf_rd32(et + 36);
      if (count > 65536 || off_str >= size) return false;
      if (options & 0x0010u) return fail();  // ETO_GLYPH_INDEX
      std::vector<u16> wide(count);
      if (type == 84) {
        if (off_str + count * 2 > size) return false;
        memcpy(wide.data(), rec + off_str, count * 2);
      } else {
        if (off_str + count > size) return false;
        for (u32 i = 0; i < count; ++i) wide[i] = rec[off_str + i];
      }
      std::vector<i32> dx;
      const i32* dxp = nullptr;
      if (off_dx && off_dx + count * 4 <= size) {
        dx.resize(count);
        for (u32 i = 0; i < count; ++i)
          dx[i] = (i32)lround(mf_rdi32(rec + off_dx + i * 4) * mf_scale_x(pl));
        dxp = dx.data();
      }
      i32 x, y;
      mf_xform_pt(pl, lx, ly, &x, &y);
      i32 dev_rect[4];
      const i32* rectp = nullptr;
      if (options & 0x0006u) {
        mf_xform_rect(pl, mf_rdi32(et + 20), mf_rdi32(et + 24),
                      mf_rdi32(et + 28), mf_rdi32(et + 32), dev_rect);
        rectp = dev_rect;
      }
      if (trt_ExtTextOutW(pl->hdc, x, y, options, rectp, wide.data(), count,
                          dxp))
        ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 96: case 97: {  // POLYTEXTOUTA/W
      if (!need(24)) return false;
      const u32 count = mf_rd32(p + 16);
      if (count > 4096) return false;
      bool ok = true;
      for (u32 i = 0; i < count; ++i) {
        const u8* et = p + 20 + i * 40;
        if (!need(20 + (i + 1) * 40)) return false;
        const i32 lx = mf_rdi32(et), ly = mf_rdi32(et + 4);
        const u32 nch = mf_rd32(et + 8);
        const u32 off_str = mf_rd32(et + 12);
        const u32 options = mf_rd32(et + 16);
        if (nch > 65536 || off_str >= size) return false;
        std::vector<u16> wide(nch);
        if (type == 97) {
          if (off_str + nch * 2 > size) return false;
          memcpy(wide.data(), rec + off_str, nch * 2);
        } else {
          if (off_str + nch > size) return false;
          for (u32 k = 0; k < nch; ++k) wide[k] = rec[off_str + k];
        }
        i32 x, y;
        mf_xform_pt(pl, lx, ly, &x, &y);
        if (!trt_ExtTextOutW(pl->hdc, x, y, options & ~0x0006u, nullptr,
                             wide.data(), nch, nullptr))
          ok = false;
      }
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 93: case 94:  // CREATEMONOBRUSH / CREATEDIBPATTERNBRUSHPT
      if (need(4)) mf_table_store(pl, (int)mf_rd32(p), nullptr);
      return fail();
    case 98:  // SETICMMODE
      return skip_ok("ICM mode ignored (no colour management on console)");
    case 115:  // SETLAYOUT
      if (need(4) && mf_rd32(p) == 0) { ++pl->played; return true; }
      return fail();
    case 120:  // SETTEXTJUSTIFICATION
      if (need(8) && mf_rdi32(p) == 0) { ++pl->played; return true; }
      return fail();
    default:
      return fail();
  }
}


// Replay one WMF record (params follow the 6-byte record header).
bool mf_play_wmf_record(mf_play* pl, const u8* rec, u32 words) {
  const u16 fn = mf_rd16(rec + 4);
  const u8* p = rec + 6;
  const u32 n = words * 2 - 6;  // parameter bytes
  auto need = [&](u32 bytes) { return n >= bytes; };
  auto fail = [&]() {
    ++pl->failed;
    mf_play_log(pl, "unsupported -> skipped, picture incomplete", fn);
    return true;
  };
  auto skip_ok = [&](const char* why) {
    ++pl->skipped;
    mf_play_log(pl, why, fn);
    return true;
  };
  i32 r[4];
  switch (fn) {
    case 0x0000: ++pl->played; return true;  // META_EOF
    case 0x001E: trt_SaveDC(pl->hdc); ++pl->played; return true;
    case 0x0127:
      if (!need(2)) return false;
      if (mf_play_restore(pl, mf_rdi16(p))) ++pl->played; else ++pl->failed;
      return true;
    case 0x0102: if (need(2)) { trt_SetBkMode(pl->hdc, mf_rdi16(p)); ++pl->played; return true; } return false;
    case 0x0103: if (need(2)) { pl->map_mode = mf_rdi16(p); ++pl->played; return true; } return false;
    case 0x0104: if (need(2)) { trt_SetROP2(pl->hdc, mf_rdi16(p)); ++pl->played; return true; } return false;
    case 0x0105: return skip_ok("META_SETRELABS is undefined and ignored");
    case 0x0106: if (need(2)) { trt_SetPolyFillMode(pl->hdc, mf_rdi16(p)); ++pl->played; return true; } return false;
    case 0x0107: if (need(2)) { trt_SetStretchBltMode(pl->hdc, mf_rdi16(p)); ++pl->played; return true; } return false;
    case 0x0108:
      if (need(2)) { trt_SetTextCharacterExtra(pl->hdc, mf_rdi16(p)); ++pl->played; return true; }
      return false;
    case 0x012E: if (need(2)) { trt_SetTextAlign(pl->hdc, mf_rd16(p)); ++pl->played; return true; } return false;
    case 0x0201: if (need(4)) { trt_SetBkColor(pl->hdc, mf_rd32(p)); ++pl->played; return true; } return false;
    case 0x0209: if (need(4)) { trt_SetTextColor(pl->hdc, mf_rd32(p)); ++pl->played; return true; } return false;
    case 0x020A:  // SETTEXTJUSTIFICATION (extra, break count)
      if (need(4) && mf_rdi16(p + 2) == 0) { ++pl->played; return true; }
      return fail();
    case 0x020B: case 0x020C: case 0x020D: case 0x020E:
    case 0x020F: case 0x0211: {  // window/viewport org/ext + offsets
      if (!need(4)) return false;
      const i32 y = mf_rdi16(p), x = mf_rdi16(p + 2);
      if (fn == 0x020B) { pl->win_org_x = x; pl->win_org_y = y; }
      if (fn == 0x020C) { pl->win_ext_x = x; pl->win_ext_y = y; }
      if (fn == 0x020D) { pl->vp_org_x = x; pl->vp_org_y = y; }
      if (fn == 0x020E) { pl->vp_ext_x = x; pl->vp_ext_y = y; }
      if (fn == 0x020F) { pl->win_org_x += x; pl->win_org_y += y; }
      if (fn == 0x0211) { pl->vp_org_x += x; pl->vp_org_y += y; }
      ++pl->played;
      return true;
    }
    case 0x0410: case 0x0412: {  // SCALEWINDOW/VIEWPORTEXT
      if (!need(8)) return false;
      const i32 yd = mf_rdi16(p), yn = mf_rdi16(p + 2);
      const i32 xd = mf_rdi16(p + 4), xn = mf_rdi16(p + 6);
      if (!xd || !yd) return fail();
      if (fn == 0x0410) {
        pl->win_ext_x *= (double)xn / xd;
        pl->win_ext_y *= (double)yn / yd;
      } else {
        pl->vp_ext_x *= (double)xn / xd;
        pl->vp_ext_y *= (double)yn / yd;
      }
      ++pl->played;
      return true;
    }
    case 0x0213: case 0x0214: {  // LINETO / MOVETO (y, x)
      if (!need(4)) return false;
      const i32 ly = mf_rdi16(p), lx = mf_rdi16(p + 2);
      i32 x, y;
      mf_xform_pt(pl, lx, ly, &x, &y);
      const bool ok = fn == 0x0214 ? trt_MoveToEx(pl->hdc, x, y, nullptr)
                                   : trt_LineTo(pl->hdc, x, y);
      pl->cur_x = lx; pl->cur_y = ly;
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0220: {  // OFFSETCLIPRGN (y, x)
      if (!need(4)) return false;
      const i32 dy = (i32)lround(mf_rdi16(p) * mf_scale_y(pl));
      const i32 dx = (i32)lround(mf_rdi16(p + 2) * mf_scale_x(pl));
      if (trt_OffsetClipRgn(pl->hdc, dx, dy)) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0415: case 0x0416: {  // EXCLUDE/INTERSECTCLIPRECT (b,r,t,l)
      if (!need(8)) return false;
      mf_xform_rect(pl, mf_rdi16(p + 6), mf_rdi16(p + 4), mf_rdi16(p + 2),
                    mf_rdi16(p), r);
      const int t = fn == 0x0416
                        ? trt_IntersectClipRect(pl->hdc, r[0], r[1], r[2], r[3])
                        : trt_ExcludeClipRect(pl->hdc, r[0], r[1], r[2], r[3]);
      if (t) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0418: case 0x041B: {  // ELLIPSE / RECTANGLE (b,r,t,l)
      if (!need(8)) return false;
      mf_xform_rect(pl, mf_rdi16(p + 6), mf_rdi16(p + 4), mf_rdi16(p + 2),
                    mf_rdi16(p), r);
      const bool ok = fn == 0x0418
                          ? trt_Ellipse(pl->hdc, r[0], r[1], r[2], r[3])
                          : trt_Rectangle(pl->hdc, r[0], r[1], r[2], r[3]);
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x061C: {  // ROUNDRECT (h,w,b,r,t,l)
      if (!need(12)) return false;
      mf_xform_rect(pl, mf_rdi16(p + 10), mf_rdi16(p + 8), mf_rdi16(p + 6),
                    mf_rdi16(p + 4), r);
      const i32 w = (i32)lround(mf_rdi16(p + 2) * fabs(mf_scale_x(pl)));
      const i32 h = (i32)lround(mf_rdi16(p) * fabs(mf_scale_y(pl)));
      if (trt_RoundRect(pl->hdc, r[0], r[1], r[2], r[3], w, h)) ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 0x0817: case 0x081A: case 0x0830: {  // ARC/PIE/CHORD
      if (!need(16)) return false;
      mf_xform_rect(pl, mf_rdi16(p + 14), mf_rdi16(p + 12), mf_rdi16(p + 10),
                    mf_rdi16(p + 8), r);
      i32 sx, sy, ex, ey;
      mf_xform_pt(pl, mf_rdi16(p + 6), mf_rdi16(p + 4), &sx, &sy);
      mf_xform_pt(pl, mf_rdi16(p + 2), mf_rdi16(p), &ex, &ey);
      bool ok;
      if (fn == 0x0817) ok = trt_Arc(pl->hdc, r[0], r[1], r[2], r[3], sx, sy, ex, ey);
      else if (fn == 0x081A) ok = trt_Pie(pl->hdc, r[0], r[1], r[2], r[3], sx, sy, ex, ey);
      else ok = trt_Chord(pl->hdc, r[0], r[1], r[2], r[3], sx, sy, ex, ey);
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0324: case 0x0325: {  // POLYGON / POLYLINE
      if (!need(2)) return false;
      const u32 count = mf_rd16(p);
      if (!need(2 + count * 4)) return false;
      std::vector<i32> pts((size_t)count * 2);
      for (u32 i = 0; i < count; ++i) {
        pts[i * 2] = mf_rdi16(p + 2 + i * 4);
        pts[i * 2 + 1] = mf_rdi16(p + 4 + i * 4);
      }
      auto dev = mf_xform_pts(pl, pts.data(), (int)count);
      const bool ok = fn == 0x0324
                          ? trt_Polygon(pl->hdc, dev.data(), (int)count)
                          : trt_Polyline(pl->hdc, dev.data(), (int)count);
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0538: {  // POLYPOLYGON
      if (!need(2)) return false;
      const u32 npoly = mf_rd16(p);
      if (!need(2 + npoly * 2)) return false;
      u32 total = 0;
      for (u32 i = 0; i < npoly; ++i) total += mf_rd16(p + 2 + i * 2);
      if (!need(2 + npoly * 2 + total * 4)) return false;
      const u8* points = p + 2 + npoly * 2;
      u32 off = 0;
      bool ok = true;
      for (u32 i = 0; i < npoly; ++i) {
        const u32 c = mf_rd16(p + 2 + i * 2);
        std::vector<i32> pts((size_t)c * 2);
        for (u32 k = 0; k < c; ++k) {
          pts[k * 2] = mf_rdi16(points + (off + k) * 4);
          pts[k * 2 + 1] = mf_rdi16(points + (off + k) * 4 + 2);
        }
        auto dev = mf_xform_pts(pl, pts.data(), (int)c);
        if (c >= 2 && !trt_Polygon(pl->hdc, dev.data(), (int)c)) ok = false;
        off += c;
      }
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0521: {  // TEXTOUT: count, string, y, x
      if (!need(2)) return false;
      const i32 count = mf_rdi16(p);
      if (count < 0 || !need(2 + ((u32)count + 1) / 2 * 2 + 4)) return false;
      const u8* str = p + 2;
      const u8* yx = str + ((count + 1) / 2) * 2;
      std::vector<u16> wide((size_t)count);
      for (i32 i = 0; i < count; ++i) wide[(size_t)i] = str[i];
      i32 x, y;
      mf_xform_pt(pl, mf_rdi16(yx + 2), mf_rdi16(yx), &x, &y);
      if (trt_TextOutW(pl->hdc, x, y, wide.data(), count)) ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 0x0A32: {  // EXTTEXTOUT: y, x, count, options, [rect], string, [dx]
      if (!need(8)) return false;
      const i32 ly = mf_rdi16(p), lx = mf_rdi16(p + 2);
      const i32 count = mf_rdi16(p + 4);
      const u32 options = mf_rd16(p + 6);
      if (count < 0 || count > 32767) return false;
      size_t off = 8;
      i32 dev_rect[4];
      const i32* rectp = nullptr;
      if (options & 0x0006u) {
        if (!need((u32)off + 8)) return false;
        mf_xform_rect(pl, mf_rdi16(p + off), mf_rdi16(p + off + 2),
                      mf_rdi16(p + off + 4), mf_rdi16(p + off + 6), dev_rect);
        rectp = dev_rect;
        off += 8;
      }
      if (!need((u32)off + (u32)count)) return false;
      std::vector<u16> wide((size_t)count);
      for (i32 i = 0; i < count; ++i) wide[(size_t)i] = p[off + i];
      off += ((size_t)count + 1) / 2 * 2;
      std::vector<i32> dx;
      const i32* dxp = nullptr;
      if (need((u32)off + (u32)count * 2) && off + (size_t)count * 2 <= n) {
        dx.resize((size_t)count);
        for (i32 i = 0; i < count; ++i)
          dx[(size_t)i] =
              (i32)lround(mf_rdi16(p + off + i * 2) * mf_scale_x(pl));
        dxp = dx.data();
      }
      i32 x, y;
      mf_xform_pt(pl, lx, ly, &x, &y);
      if (trt_ExtTextOutW(pl->hdc, x, y, options, rectp, wide.data(),
                          (u32)count, dxp))
        ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 0x061D: {  // PATBLT: rop, h, w, y, x
      if (!need(12)) return false;
      const u32 rop = mf_rd32(p);
      mf_xform_rect(pl, mf_rdi16(p + 10), mf_rdi16(p + 8),
                    mf_rdi16(p + 10) + mf_rdi16(p + 6),
                    mf_rdi16(p + 8) + mf_rdi16(p + 4), r);
      if (trt_PatBlt(pl->hdc, r[0], r[1], r[2] - r[0], r[3] - r[1], rop))
        ++pl->played;
      else ++pl->failed;
      return true;
    }
    case 0x041F: {  // SETPIXEL: color, y, x
      if (!need(8)) return false;
      i32 x, y;
      mf_xform_pt(pl, mf_rdi16(p + 6), mf_rdi16(p + 4), &x, &y);
      trt_SetPixel(pl->hdc, x, y, mf_rd32(p));
      ++pl->played;
      return true;
    }
    case 0x0419: case 0x0548: {  // FLOODFILL / EXTFLOODFILL
      const bool ext = fn == 0x0548;
      if (!need(ext ? 10 : 8)) return false;
      const u32 mode = ext ? mf_rd16(p) : 0;
      const u32 color = mf_rd32(p + (ext ? 2 : 0));
      i32 x, y;
      mf_xform_pt(pl, mf_rdi16(p + (ext ? 8 : 6)), mf_rdi16(p + (ext ? 6 : 4)),
                  &x, &y);
      const bool ok = ext ? trt_ExtFloodFill(pl->hdc, x, y, color, mode)
                          : trt_FloodFill(pl->hdc, x, y, color);
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x012D: case 0x0234: {  // SELECTOBJECT / SELECTPALETTE
      if (!need(2)) return false;
      void* h = mf_resolve_index(pl, mf_rd16(p));
      if (h && mf_play_select(pl, h)) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x01F0:  // DELETEOBJECT
      if (!need(2)) return false;
      if (!(mf_rd16(p) & 0x8000u)) mf_table_delete(pl, mf_rd16(p));
      ++pl->played;
      return true;
    case 0x012C: {  // SELECTCLIPREGION
      if (!need(2)) return false;
      void* h = mf_table_get(pl, mf_rd16(p));
      gdi_obj* o = h ? obj_by_handle((u32)(uintptr_t)h) : nullptr;
      if (!o || o->type != TRT_GDI_OBJ_REGION) { ++pl->failed; return true; }
      void* region = mf_temp_region(pl, rg_get(o));
      const int t = region ? trt_SelectClipRgn(pl->hdc, region) : 0;
      if (region) trt_DeleteObject(region);
      if (t) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0228: case 0x0429: case 0x012A: case 0x012B: {  // region paint
      void* brush = nullptr;
      int ridx = -1;
      i32 fw = 0, fh = 0;
      if (fn == 0x0228) {
        if (!need(4)) return false;
        brush = mf_resolve_index(pl, mf_rd16(p));
        ridx = mf_rd16(p + 2);
      } else if (fn == 0x0429) {
        if (!need(8)) return false;
        fh = (i32)lround(mf_rdi16(p) * fabs(mf_scale_y(pl)));
        fw = (i32)lround(mf_rdi16(p + 2) * fabs(mf_scale_x(pl)));
        brush = mf_resolve_index(pl, mf_rd16(p + 4));
        ridx = mf_rd16(p + 6);
      } else {
        if (!need(2)) return false;
        ridx = mf_rd16(p);
      }
      void* h = mf_table_get(pl, ridx);
      gdi_obj* o = h ? obj_by_handle((u32)(uintptr_t)h) : nullptr;
      if (!o || o->type != TRT_GDI_OBJ_REGION) { ++pl->failed; return true; }
      void* region = mf_temp_region(pl, rg_get(o));
      if (!region) { ++pl->failed; return true; }
      bool ok;
      if (fn == 0x0228) ok = brush && trt_FillRgn(pl->hdc, region, brush);
      else if (fn == 0x0429) ok = brush && trt_FrameRgn(pl->hdc, region, brush, fw, fh);
      else if (fn == 0x012A) ok = trt_InvertRgn(pl->hdc, region);
      else ok = trt_PaintRgn(pl->hdc, region);
      trt_DeleteObject(region);
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x02FA: {  // CREATEPENINDIRECT: style, width x/y, color
      if (!need(10)) return false;
      i32 width = (i32)lround(mf_rdi16(p + 2) * fabs(mf_scale_x(pl)));
      void* h = trt_CreatePen(mf_rd16(p) & 0xFF, width, mf_rd32(p + 6));
      mf_table_store(pl, mf_table_free_slot(pl), h);
      if (h) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x02FC: {  // CREATEBRUSHINDIRECT: style, color, hatch
      if (!need(8)) return false;
      const u16 style = mf_rd16(p);
      void* h = nullptr;
      if (style == 0) h = trt_CreateSolidBrush(mf_rd32(p + 2));
      else if (style == 1) h = trt_GetStockObject(5);
      else if (style == 2) h = trt_CreateHatchBrush(mf_rd16(p + 6), mf_rd32(p + 2));
      mf_table_store(pl, mf_table_free_slot(pl), h);
      if (h) ++pl->played;
      else { ++pl->failed; mf_play_log(pl, "pattern brush not modeled", fn); }
      return true;
    }
    case 0x02FB: {  // CREATEFONTINDIRECT: LOGFONT16
      if (!need(50)) return false;
      u8 logfontw[LF_BYTES] = {};
      i32* lf = (i32*)logfontw;
      for (int i = 0; i < 5; ++i) lf[i] = mf_rdi16(p + i * 2);
      memcpy(logfontw + 20, p + 10, 8);
      u16* face = (u16*)(logfontw + 28);
      for (int i = 0; i < 31 && p[18 + i]; ++i) face[i] = p[18 + i];
      void* h = trt_CreateFontIndirectW(logfontw);
      mf_table_store(pl, mf_table_free_slot(pl), h);
      if (h) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x06FF: {  // CREATEREGION
      // nextInChain, ObjectType=6, ObjectCount, RegionSize, ScanCount,
      // maxScan, bounds, scans{count, top, bottom, x-pairs}
      if (!need(22) || mf_rd16(p + 2) != 6) return false;
      const i32 scan_count = mf_rdi16(p + 10);
      if (scan_count < 0 || scan_count > 32767) return false;
      rg_rects logical;
      size_t off = 22;
      for (i32 i = 0; i < scan_count; ++i) {
        if (!need((u32)off + 6)) return false;
        const u32 count = mf_rd16(p + off);
        const i32 top = mf_rdi16(p + off + 2);
        const i32 bottom = mf_rdi16(p + off + 4);
        if (count % 2 || !need((u32)off + 6 + count * 2)) return false;
        for (u32 k = 0; k + 1 < count; k += 2) {
          const i32 l = mf_rdi16(p + off + 6 + k * 2);
          const i32 rr = mf_rdi16(p + off + 8 + k * 2);
          if (rr > l && bottom > top)
            logical.push_back(rg_rect{l, top, rr, bottom});
        }
        off += 6 + count * 2;
      }
      const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
      void* h = nullptr;
      if (slot >= 0) {
        rg_store(&g_objs[slot], rg_normalize(std::move(logical)));
        h = make_handle(slot);
      }
      mf_table_store(pl, mf_table_free_slot(pl), h);
      if (h) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x00F7: {  // CREATEPALETTE: LOGPALETTE16
      if (!need(4)) return false;
      void* h = trt_CreatePalette(p);
      mf_table_store(pl, mf_table_free_slot(pl), h);
      if (h) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0035:  // REALIZEPALETTE
      trt_RealizePalette(pl->hdc);
      return skip_ok("palette realization is identity on an RGB raster");
    case 0x0037: {  // SETPALENTRIES: start, count, entries
      if (!need(4)) return false;
      const u32 start = mf_rd16(p), count = mf_rd16(p + 2);
      if (!need(4 + count * 4)) return false;
      if (pl->sel[5])
        trt_SetPaletteEntries(pl->sel[5], start, count, p + 4);
      ++pl->played;
      return true;
    }
    case 0x0139:  // RESIZEPALETTE
    case 0x0436:  // ANIMATEPALETTE
      return skip_ok("palette entries do not affect RGB raster colours");
    case 0x0231:  // SETMAPPERFLAGS
      return skip_ok("font mapper flags ignored");
    case 0x0149:  // SETLAYOUT
      if (need(2) && mf_rd16(p) == 0) { ++pl->played; return true; }
      return fail();
    case 0x0142: case 0x01F9:  // DIBCREATEPATTERNBRUSH / CREATEPATTERNBRUSH
      mf_table_store(pl, mf_table_free_slot(pl), nullptr);
      return fail();
    case 0x0922: case 0x0940: {  // BITBLT / DIBBITBLT
      // rop, ySrc, xSrc, height, width, yDest, xDest [, DIB]
      if (!need(16)) return false;
      const u32 rop = mf_rd32(p);
      const i32 sy = mf_rdi16(p + 4), sx = mf_rdi16(p + 6);
      const i32 hh = mf_rdi16(p + 8), ww = mf_rdi16(p + 10);
      const i32 dy = mf_rdi16(p + 12), dx = mf_rdi16(p + 14);
      mf_xform_rect(pl, dx, dy, dx + ww, dy + hh, r);
      bool ok;
      if (fn == 0x0940 && need(16 + 40)) {
        const u8* bmi = p + 16;
        const u32 hdr = mf_rd32(bmi);
        const u16 bpp = hdr >= 16 ? mf_rd16(bmi + 14) : 0;
        const u32 colors = bpp <= 8 ? (1u << bpp) : 0;
        const u8* bits = bmi + hdr + colors * 4;
        ok = bits < p + n &&
             trt_StretchDIBits(pl->hdc, r[0], r[1], r[2] - r[0], r[3] - r[1],
                               sx, sy, ww, hh, bits, bmi, 0, rop) != 0;
      } else {
        ok = trt_PatBlt(pl->hdc, r[0], r[1], r[2] - r[0], r[3] - r[1], rop);
      }
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    case 0x0B41: case 0x0F43: {  // DIBSTRETCHBLT / STRETCHDIB
      // rop, usage, srcH, srcW, ySrc, xSrc, destH, destW, yDest, xDest, DIB
      if (!need(22 + 40)) return false;
      const u32 rop = mf_rd32(p);
      const u32 usage = mf_rd16(p + 4);
      const i32 sh = mf_rdi16(p + 6), sw = mf_rdi16(p + 8);
      const i32 sy = mf_rdi16(p + 10), sx = mf_rdi16(p + 12);
      const i32 dh = mf_rdi16(p + 14), dw = mf_rdi16(p + 16);
      const i32 dy = mf_rdi16(p + 18), dx = mf_rdi16(p + 20);
      const u8* bmi = p + 22;
      const u32 hdr = mf_rd32(bmi);
      const u16 bpp = hdr >= 16 ? mf_rd16(bmi + 14) : 0;
      const u32 colors = bpp <= 8 ? (1u << bpp) : 0;
      const u8* bits = bmi + hdr + colors * 4;
      mf_xform_rect(pl, dx, dy, dx + dw, dy + dh, r);
      const bool ok =
          bits < p + n &&
          trt_StretchDIBits(pl->hdc, r[0], r[1], r[2] - r[0], r[3] - r[1], sx,
                            sy, sw, sh, bits, bmi, usage, rop) != 0;
      if (ok) ++pl->played; else ++pl->failed;
      return true;
    }
    default:
      return fail();
  }
}

// ---- metafile API ---------------------------------------------------------
static std::vector<u16> mf_widen(const char* s) {
  std::vector<u16> out;
  if (s) while (*s) out.push_back((u16)(u8)*s++);
  return out;
}
static std::vector<u16> mf_wide_copy(const u16* s) {
  std::vector<u16> out;
  if (s) while (*s) out.push_back(*s++);
  return out;
}

// Resolve a guest path to a host path through the VFS. A plain relative
// path with no parent references falls back to the host cwd (the same
// fallback the AVI bridge uses) so memory-metafile round-trips through a
// file work in the offline harness where no drive is mounted.
bool mf_host_path(const std::vector<u16>& guest_w, bool for_write,
                  char* out, size_t cap) {
  if (guest_w.empty()) return false;
  std::vector<u16> z = guest_w;
  z.push_back(0);
  if (trt_vfs_resolve_utf16_rw(z.data(), for_write ? 1 : 0, out, cap) == 0)
    return true;
  std::string narrow;
  for (u16 c : guest_w) {
    if (c > 127) return false;
    narrow.push_back(c == '\\' ? '/' : (char)c);
  }
  if (narrow.empty() || narrow[0] == '/' ||
      narrow.find("..") != std::string::npos ||
      narrow.find(':') != std::string::npos)
    return false;
  snprintf(out, cap, "%s", narrow.c_str());
  return true;
}

bool mf_write_file(const std::vector<u16>& guest_w,
                   const std::vector<u8>& bytes) {
  char host[1024];
  if (!mf_host_path(guest_w, true, host, sizeof(host))) return false;
  FILE* f = fopen(host, "wb");
  if (!f) return false;
  const bool ok = bytes.empty() ||
                  fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
  return fclose(f) == 0 && ok;
}

bool mf_read_file(const std::vector<u16>& guest_w, std::vector<u8>* out) {
  char host[1024];
  if (!mf_host_path(guest_w, false, host, sizeof(host))) return false;
  FILE* f = fopen(host, "rb");
  if (!f) return false;
  out->clear();
  u8 buf[8192];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    out->insert(out->end(), buf, buf + n);
    if (out->size() > (64u << 20)) { fclose(f); return false; }
  }
  fclose(f);
  return !out->empty();
}

// Build the final byte stream (header + records + EOF) for a recording.
static std::vector<u8> mf_finalize(mf_rec_state* st) {
  std::vector<u8> out;
  if (st->enh) {
    // ENHMETAHEADER (88 bytes) + description, then records, then EOF.
    const u32 desc_bytes = (u32)st->desc_w.size() * 2;
    const u32 hdr_size = 88 + ((desc_bytes + 3) & ~3u);
    mf_buf h;
    h.u32v(1);                            // EMR_HEADER
    h.u32v(hdr_size);
    i32 bounds[4] = {0, 0, 0, 0};
    if (st->has_bounds) memcpy(bounds, st->bounds, sizeof(bounds));
    // rclBounds is inclusive on the right/bottom.
    h.i32v(bounds[0]); h.i32v(bounds[1]);
    h.i32v(bounds[2] - 1); h.i32v(bounds[3] - 1);
    i32 frame[4];
    if (st->has_frame) {
      memcpy(frame, st->frame, sizeof(frame));
    } else {
      // 0.01 mm at 96 dpi: px * 2540 / 96.
      frame[0] = bounds[0] * 2540 / 96;
      frame[1] = bounds[1] * 2540 / 96;
      frame[2] = bounds[2] * 2540 / 96;
      frame[3] = bounds[3] * 2540 / 96;
    }
    h.rect(frame);
    h.u32v(0x464D4520u);                  // " EMF"
    h.u32v(0x00010000u);                  // nVersion
    const u32 total = hdr_size + (u32)st->recs.size() + 20;
    h.u32v(total);                        // nBytes
    h.u32v((u32)st->n_records + 2);       // nRecords (header + EOF)
    h.u16v((u16)st->next_obj);            // nHandles
    h.u16v(0);                            // sReserved
    h.u32v(desc_bytes ? (u32)st->desc_w.size() : 0);  // nDescription
    h.u32v(desc_bytes ? 88 : 0);          // offDescription
    h.u32v(0);                            // nPalEntries
    h.i32v(1920); h.i32v(1080);           // szlDevice
    h.i32v(508); h.i32v(286);             // szlMillimeters (96 dpi)
    if (desc_bytes) {
      h.bytes(st->desc_w.data(), desc_bytes);
      h.pad4();
    }
    out = h.b;
    out.insert(out.end(), st->recs.begin(), st->recs.end());
    mf_buf eof;
    eof.u32v(0); eof.u32v(0); eof.u32v(20);
    mf_rec_state tmp;
    tmp.enh = true;
    mf_emf_rec(&tmp, 14, eof);            // EMR_EOF
    out.insert(out.end(), tmp.recs.begin(), tmp.recs.end());
    return out;
  }
  // WMF: METAHEADER (18 bytes) + records + META_EOF.
  mf_buf h;
  h.u16v(1);                              // mtType = memory metafile
  h.u16v(9);                              // mtHeaderSize (words)
  h.u16v(0x0300);                         // mtVersion
  const u32 total_words = 9 + (u32)(st->recs.size() / 2) + 3;
  h.u32v(total_words);                    // mtSize (words)
  h.u16v((u16)st->next_obj);              // mtNoObjects
  h.u32v((u32)(st->max_record_words > 3 ? st->max_record_words : 3));
  h.u16v(0);                              // mtNoParameters
  out = h.b;
  out.insert(out.end(), st->recs.begin(), st->recs.end());
  mf_buf eof;
  mf_rec_state tmp;
  mf_wmf_rec(&tmp, 0x0000, eof);          // META_EOF
  out.insert(out.end(), tmp.recs.begin(), tmp.recs.end());
  return out;
}

void* mf_create_recording(bool enh, const std::vector<u16>& filename_w,
                          const i32* frame, const std::vector<u16>& desc_w) {
  void* hdc = trt_user32_dc_alloc();
  if (!hdc) return nullptr;
  mf_rec_state* st = new mf_rec_state();
  st->hdc = hdc;
  st->enh = enh;
  st->filename_w = filename_w;
  st->desc_w = desc_w;
  st->next_obj = enh ? 1 : 0;  // EMF handle indices start at 1, WMF at 0
  if (frame) {
    memcpy(st->frame, frame, sizeof(st->frame));
    st->has_frame = true;
  }
  {
    std::lock_guard<std::mutex> lk(g_mf_rec_mu);
    int slot = -1;
    for (int i = 0; i < MF_MAX_RECS; ++i)
      if (!g_mf_recs[i]) { slot = i; break; }
    if (slot < 0) {
      delete st;
      trt_user32_dc_release(hdc);
      log_line("gdi32: metafile recording table full -> NULL");
      return nullptr;
    }
    g_mf_recs[slot] = st;
  }
  char line[128];
  snprintf(line, sizeof(line), "gdi32: %s recording DC %p created",
           enh ? "CreateEnhMetaFile" : "CreateMetaFile", hdc);
  log_line(line);
  return hdc;
}

void* mf_close_recording(void* hdc, bool enh) {
  mf_rec_state* st = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mf_rec_mu);
    for (int i = 0; i < MF_MAX_RECS; ++i) {
      if (g_mf_recs[i] && g_mf_recs[i]->hdc == hdc) {
        st = g_mf_recs[i];
        g_mf_recs[i] = nullptr;
        break;
      }
    }
  }
  if (!st || st->enh != enh) {
    if (st) {  // wrong close flavour: put it back, fail named
      std::lock_guard<std::mutex> lk(g_mf_rec_mu);
      for (int i = 0; i < MF_MAX_RECS; ++i)
        if (!g_mf_recs[i]) { g_mf_recs[i] = st; break; }
    }
    char line[128];
    snprintf(line, sizeof(line), "gdi32: %s(%p) -> NULL (not a %s DC)",
             enh ? "CloseEnhMetaFile" : "CloseMetaFile", hdc,
             enh ? "enhanced metafile" : "metafile");
    log_line(line);
    return nullptr;
  }
  std::vector<u8> bytes = mf_finalize(st);
  i32 bounds[4] = {0, 0, 0, 0};
  i32 frame[4] = {0, 0, 0, 0};
  const bool has_bounds = st->has_bounds;
  const bool has_frame = st->has_frame;
  if (has_bounds) memcpy(bounds, st->bounds, sizeof(bounds));
  if (has_frame) memcpy(frame, st->frame, sizeof(frame));
  std::string desc;
  for (u16 c : st->desc_w) desc.push_back(c < 128 ? (char)c : '?');
  const bool incomplete = st->incomplete;
  const int n_records = st->n_records;
  if (!st->filename_w.empty() && !mf_write_file(st->filename_w, bytes)) {
    log_line("gdi32: CloseMetaFile -> NULL (could not write metafile file)");
    delete st;
    trt_gdi_forget_dc(hdc);
    trt_user32_dc_release(hdc);
    return nullptr;
  }
  delete st;
  trt_gdi_forget_dc(hdc);
  trt_user32_dc_release(hdc);
  void* handle = mf_store(std::move(bytes), enh, desc,
                          has_bounds ? bounds : nullptr,
                          has_frame ? frame : nullptr);
  char line[192];
  snprintf(line, sizeof(line),
           "gdi32: %s -> %p (%d records%s)", enh ? "CloseEnhMetaFile" : "CloseMetaFile",
           handle, n_records,
           incomplete ? ", INCOMPLETE: some calls were not recordable" : "");
  log_line(line);
  return handle;
}

void* TRT_GUEST_ABI trt_CreateMetaFileA(const char* f) {
  return mf_create_recording(false, mf_widen(f), nullptr, {});
}
void* TRT_GUEST_ABI trt_CreateMetaFileW(const u16* f) {
  return mf_create_recording(false, mf_wide_copy(f), nullptr, {});
}
void* TRT_GUEST_ABI trt_CloseMetaFile(void* hdc) {
  return mf_close_recording(hdc, false);
}
int TRT_GUEST_ABI trt_DeleteMetaFile(void* hmf) {
  mf_obj* o = mf_by_handle(hmf);
  if (!o || o->enh) {
    log_line("gdi32: DeleteMetaFile -> FALSE (not a WMF handle)");
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_mf_mu);
  *o = mf_obj();
  return 1;
}
static void* mf_get_file(const std::vector<u16>& filename_w, bool enh,
                         const char* fn) {
  std::vector<u8> bytes;
  if (!mf_read_file(filename_w, &bytes)) {
    char line[144];
    snprintf(line, sizeof(line), "gdi32: %s -> NULL (file not readable)", fn);
    log_line(line);
    return nullptr;
  }
  i32 bounds[4] = {0, 0, 0, 0};
  i32 frame[4] = {0, 0, 0, 0};
  bool ok;
  if (enh) {
    ok = mf_validate_emf(bytes, nullptr, nullptr, bounds, frame);
    // Header bounds are inclusive; store exclusive for playback scaling.
    bounds[2] += 1;
    bounds[3] += 1;
  } else {
    ok = mf_validate_wmf(bytes, nullptr, nullptr, nullptr, bounds);
  }
  if (!ok) {
    char line[144];
    snprintf(line, sizeof(line), "gdi32: %s -> NULL (not a valid %s file)",
             fn, enh ? "EMF" : "WMF");
    log_line(line);
    return nullptr;
  }
  return mf_store(std::move(bytes), enh, "", bounds,
                  enh ? frame : nullptr);
}
void* TRT_GUEST_ABI trt_GetMetaFileA(const char* f) {
  if (!f) return nullptr;
  return mf_get_file(mf_widen(f), false, "GetMetaFileA");
}
void* TRT_GUEST_ABI trt_GetMetaFileW(const u16* f) {
  if (!f) return nullptr;
  return mf_get_file(mf_wide_copy(f), false, "GetMetaFileW");
}
int TRT_GUEST_ABI trt_PlayMetaFile(void* hdc, void* hmf) {
  mf_obj* o = mf_by_handle(hmf);
  if (!o || o->enh || !trt_user32_dc_is_valid(hdc)) {
    log_line("gdi32: PlayMetaFile -> FALSE (bad DC or not a WMF handle)");
    return 0;
  }
  const std::vector<u8> bytes = o->bytes;
  const i32 bbox[4] = {o->bounds[0], o->bounds[1], o->bounds[2], o->bounds[3]};
  const bool has_bbox = o->has_bounds && bbox[2] > bbox[0] && bbox[3] > bbox[1];
  mf_play pl;
  mf_play_begin(&pl, hdc, false);
  if (has_bbox) {
    // Placeable WMF: play into its bounding box (twips -> px at 96 dpi).
    pl.vp_org_x = 0;
    pl.vp_org_y = 0;
    pl.vp_ext_x = (bbox[2] - bbox[0]) * 96.0 / 1440.0;
    pl.vp_ext_y = (bbox[3] - bbox[1]) * 96.0 / 1440.0;
    pl.win_org_x = bbox[0];
    pl.win_org_y = bbox[1];
    pl.win_ext_x = bbox[2] - bbox[0];
    pl.win_ext_y = bbox[3] - bbox[1];
  }
  size_t off = 0;
  if (bytes.size() >= 22 && mf_rd32(bytes.data()) == 0x9AC6CDD7u) off = 22;
  if (bytes.size() < off + 18) { mf_play_end(&pl); return 0; }
  size_t pos = off + (size_t)mf_rd16(bytes.data() + off + 2) * 2;
  bool valid = true;
  while (pos + 6 <= bytes.size()) {
    const u32 words = mf_rd32(bytes.data() + pos);
    const u16 fn = mf_rd16(bytes.data() + pos + 4);
    if (words < 3 || pos + (size_t)words * 2 > bytes.size()) {
      valid = false;
      break;
    }
    if (!mf_play_wmf_record(&pl, bytes.data() + pos, words)) {
      valid = false;
      break;
    }
    pos += (size_t)words * 2;
    if (fn == 0) break;
  }
  const int rc = mf_play_end(&pl);
  return valid ? rc : 0;
}
int TRT_GUEST_ABI trt_EnumMetaFile(void* hdc, void* hmf, void* fn, void* lp) {
  (void)lp;
  mf_obj* o = mf_by_handle(hmf);
  if (!o || o->enh || !trt_user32_dc_is_valid(hdc) || !fn) {
    log_line("gdi32: EnumMetaFile -> FALSE (bad DC, handle or callback)");
    return 0;
  }
  // The callback takes 5 arguments (hdc, handletable, record, nObj, data);
  // the host->guest call helper marshals 4, so invoking it would pass a
  // garbage data pointer. Named failure instead of a corrupt call.
  log_line("gdi32: EnumMetaFile -> FALSE (5-argument guest callback cannot "
           "be marshalled by trt_call_guest; use PlayMetaFile)");
  return 0;
}
u32 TRT_GUEST_ABI trt_GetMetaFileBitsEx(void* hmf, u32 n, void* bits) {
  mf_obj* o = mf_by_handle(hmf);
  if (!o || o->enh) {
    log_line("gdi32: GetMetaFileBitsEx -> 0 (not a WMF handle)");
    return 0;
  }
  const u32 size = (u32)o->bytes.size();
  if (!bits) return size;
  if (n < size) return 0;
  memcpy(bits, o->bytes.data(), size);
  return size;
}
void* TRT_GUEST_ABI trt_SetMetaFileBitsEx(u32 n, const u8* bits) {
  if (!bits || n == 0) return nullptr;
  std::vector<u8> bytes(bits, bits + n);
  i32 bbox[4] = {0, 0, 0, 0};
  if (!mf_validate_wmf(bytes, nullptr, nullptr, nullptr, bbox)) {
    log_line("gdi32: SetMetaFileBitsEx -> NULL (not a valid WMF stream)");
    return nullptr;
  }
  return mf_store(std::move(bytes), false, "", bbox, nullptr);
}
void* TRT_GUEST_ABI trt_CreateEnhMetaFileA(void* hdc, const char* f,
                                           const void* r, const char* d) {
  (void)hdc;
  const i32* frame = (const i32*)r;
  std::vector<u16> desc;
  if (d) {
    // Description is app\0title\0\0.
    const char* p = d;
    bool prev_zero = false;
    while (desc.size() < 1024) {
      desc.push_back((u16)(u8)*p);
      if (!*p && prev_zero) break;  // app\0title\0\0
      prev_zero = !*p;
      ++p;
    }
  }
  return mf_create_recording(true, mf_widen(f), frame, desc);
}
void* TRT_GUEST_ABI trt_CreateEnhMetaFileW(void* hdc, const u16* f,
                                           const void* r, const u16* d) {
  (void)hdc;
  const i32* frame = (const i32*)r;
  std::vector<u16> desc;
  if (d) {
    const u16* p = d;
    bool prev_zero = false;
    while (desc.size() < 1024) {
      desc.push_back(*p);
      if (!*p && prev_zero) break;  // app\0title\0\0
      prev_zero = !*p;
      ++p;
    }
  }
  return mf_create_recording(true, mf_wide_copy(f), frame, desc);
}
void* TRT_GUEST_ABI trt_CloseEnhMetaFile(void* hdc) {
  return mf_close_recording(hdc, true);
}
int TRT_GUEST_ABI trt_DeleteEnhMetaFile(void* hemf) {
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh) {
    log_line("gdi32: DeleteEnhMetaFile -> FALSE (not an EMF handle)");
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_mf_mu);
  *o = mf_obj();
  return 1;
}
void* TRT_GUEST_ABI trt_GetEnhMetaFileA(const char* f) {
  if (!f) return nullptr;
  return mf_get_file(mf_widen(f), true, "GetEnhMetaFileA");
}
void* TRT_GUEST_ABI trt_GetEnhMetaFileW(const u16* f) {
  if (!f) return nullptr;
  return mf_get_file(mf_wide_copy(f), true, "GetEnhMetaFileW");
}
static void* mf_copy(void* hmf, const std::vector<u16>& filename_w, bool enh,
                     const char* fn) {
  mf_obj* o = mf_by_handle(hmf);
  if (!o || o->enh != enh) {
    char line[128];
    snprintf(line, sizeof(line), "gdi32: %s -> NULL (bad metafile handle)", fn);
    log_line(line);
    return nullptr;
  }
  std::vector<u8> bytes = o->bytes;
  const std::string desc = o->desc;
  i32 bounds[4], frame[4];
  memcpy(bounds, o->bounds, sizeof(bounds));
  memcpy(frame, o->frame, sizeof(frame));
  const bool has_bounds = o->has_bounds, has_frame = o->has_frame;
  if (!filename_w.empty() && !mf_write_file(filename_w, bytes)) {
    char line[128];
    snprintf(line, sizeof(line), "gdi32: %s -> NULL (could not write file)", fn);
    log_line(line);
    return nullptr;
  }
  return mf_store(std::move(bytes), enh, desc, has_bounds ? bounds : nullptr,
                  has_frame ? frame : nullptr);
}
void* TRT_GUEST_ABI trt_CopyMetaFileA(void* hmf, const char* filename) {
  return mf_copy(hmf, mf_widen(filename), false, "CopyMetaFileA");
}
void* TRT_GUEST_ABI trt_CopyMetaFileW(void* hmf, const u16* filename) {
  return mf_copy(hmf, mf_wide_copy(filename), false, "CopyMetaFileW");
}
void* TRT_GUEST_ABI trt_CopyEnhMetaFileA(void* hemf, const char* f) {
  return mf_copy(hemf, mf_widen(f), true, "CopyEnhMetaFileA");
}
void* TRT_GUEST_ABI trt_CopyEnhMetaFileW(void* hemf, const u16* f) {
  return mf_copy(hemf, mf_wide_copy(f), true, "CopyEnhMetaFileW");
}
int TRT_GUEST_ABI trt_PlayEnhMetaFile(void* hdc, void* hemf, const void* r) {
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh || !trt_user32_dc_is_valid(hdc) || !r) {
    log_line("gdi32: PlayEnhMetaFile -> FALSE (bad DC, handle or rect)");
    return 0;
  }
  const std::vector<u8> bytes = o->bytes;
  const i32* rect = (const i32*)r;
  i32 bounds[4] = {0, 0, 0, 0};
  mf_validate_emf(bytes, nullptr, nullptr, bounds, nullptr);
  bounds[2] += 1;  // inclusive -> exclusive
  bounds[3] += 1;
  mf_play pl;
  mf_play_begin(&pl, hdc, true);
  if (bounds[2] > bounds[0] && bounds[3] > bounds[1] &&
      rect[2] > rect[0] && rect[3] > rect[1]) {
    pl.win_org_x = bounds[0];
    pl.win_org_y = bounds[1];
    pl.win_ext_x = bounds[2] - bounds[0];
    pl.win_ext_y = bounds[3] - bounds[1];
    pl.vp_org_x = rect[0];
    pl.vp_org_y = rect[1];
    pl.vp_ext_x = rect[2] - rect[0];
    pl.vp_ext_y = rect[3] - rect[1];
  }
  size_t pos = 0;
  bool valid = true;
  while (pos + 8 <= bytes.size()) {
    const u32 type = mf_rd32(bytes.data() + pos);
    const u32 size = mf_rd32(bytes.data() + pos + 4);
    if (size < 8 || pos + size > bytes.size()) { valid = false; break; }
    if (!mf_play_emf_record(&pl, bytes.data() + pos, size)) {
      valid = false;
      break;
    }
    pos += size;
    if (type == 14) break;  // EMR_EOF
  }
  const int rc = mf_play_end(&pl);
  return valid ? rc : 0;
}
int TRT_GUEST_ABI trt_EnumEnhMetaFile(void* hdc, void* hemf, void* fn,
                                      void* lp, const void* r) {
  (void)lp; (void)r;
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh || !trt_user32_dc_is_valid(hdc) || !fn) {
    log_line("gdi32: EnumEnhMetaFile -> FALSE (bad DC, handle or callback)");
    return 0;
  }
  log_line("gdi32: EnumEnhMetaFile -> FALSE (5-argument guest callback "
           "cannot be marshalled by trt_call_guest; use PlayEnhMetaFile)");
  return 0;
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFileBits(void* hemf, u32 n, u8* bits) {
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh) {
    log_line("gdi32: GetEnhMetaFileBits -> 0 (not an EMF handle)");
    return 0;
  }
  const u32 size = (u32)o->bytes.size();
  if (!bits) return size;
  if (n < size) return 0;
  memcpy(bits, o->bytes.data(), size);
  return size;
}
void* TRT_GUEST_ABI trt_SetEnhMetaFileBits(u32 n, const u8* bits) {
  if (!bits || n == 0) return nullptr;
  std::vector<u8> bytes(bits, bits + n);
  i32 bounds[4] = {0, 0, 0, 0};
  i32 frame[4] = {0, 0, 0, 0};
  if (!mf_validate_emf(bytes, nullptr, nullptr, bounds, frame)) {
    log_line("gdi32: SetEnhMetaFileBits -> NULL (not a valid EMF stream)");
    return nullptr;
  }
  bounds[2] += 1;
  bounds[3] += 1;
  return mf_store(std::move(bytes), true, "", bounds, frame);
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFileHeader(void* hemf, u32 n, void* hdr) {
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh || o->bytes.size() < 88) {
    log_line("gdi32: GetEnhMetaFileHeader -> 0 (not an EMF handle)");
    return 0;
  }
  const u32 hdr_size = mf_rd32(o->bytes.data() + 4);
  if (!hdr) return hdr_size;
  if (n < hdr_size) return 0;
  memcpy(hdr, o->bytes.data(), hdr_size);
  return hdr_size;
}
static u32 mf_get_description(void* hemf, u32 n, void* s, bool wide) {
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh || o->bytes.size() < 88) return 0;
  const u32 n_desc = mf_rd32(o->bytes.data() + 60);
  const u32 off_desc = mf_rd32(o->bytes.data() + 64);
  if (n_desc == 0 || off_desc + n_desc * 2 > o->bytes.size()) return 0;
  if (!s) return n_desc;
  if (n < n_desc) return 0;
  const u16* src = (const u16*)(o->bytes.data() + off_desc);
  if (wide) {
    memcpy(s, src, n_desc * 2);
  } else {
    char* dst = (char*)s;
    for (u32 i = 0; i < n_desc; ++i) dst[i] = src[i] < 128 ? (char)src[i] : '?';
  }
  return n_desc;
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFileDescriptionA(void* hemf, u32 n, char* s) {
  return mf_get_description(hemf, n, s, false);
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFileDescriptionW(void* hemf, u32 n, u16* s) {
  return mf_get_description(hemf, n, s, true);
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFilePaletteEntries(void* hemf, u32 n, void* e) {
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh) return 0;
  // Palette entries live in the EOF record of files that have them; our
  // recorder writes none (RGB surface), so the truthful count is what the
  // stream actually carries.
  const std::vector<u8>& b = o->bytes;
  size_t pos = 0;
  while (pos + 8 <= b.size()) {
    const u32 type = mf_rd32(b.data() + pos);
    const u32 size = mf_rd32(b.data() + pos + 4);
    if (size < 8 || pos + size > b.size()) break;
    if (type == 14 && size >= 20) {  // EMR_EOF
      const u32 n_pal = mf_rd32(b.data() + pos + 8);
      const u32 off_pal = mf_rd32(b.data() + pos + 12);
      if (!e) return n_pal;
      if (n < n_pal || off_pal + n_pal * 4 > size) return 0;
      memcpy(e, b.data() + pos + off_pal, n_pal * 4);
      return n_pal;
    }
    pos += size;
  }
  return 0;
}
u32 TRT_GUEST_ABI trt_GetWinMetaFileBits(void* hemf, u32 n, u8* bits, int mode,
                                         void* hdc) {
  (void)mode; (void)hdc;
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh) {
    log_line("gdi32: GetWinMetaFileBits -> 0 (not an EMF handle)");
    return 0;
  }
  // EMF -> WMF conversion is a full record translation; not implemented.
  // Returning the EMF bytes would be a lie about the format.
  log_line("gdi32: GetWinMetaFileBits -> 0 (EMF-to-WMF conversion not "
           "implemented)");
  (void)n; (void)bits;
  return 0;
}
void* TRT_GUEST_ABI trt_SetWinMetaFileBits(u32 n, const u8* bits, void* hdc,
                                           const void* pict) {
  (void)hdc; (void)pict;
  if (!bits || n == 0) return nullptr;
  std::vector<u8> bytes(bits, bits + n);
  i32 bbox[4] = {0, 0, 0, 0};
  if (!mf_validate_wmf(bytes, nullptr, nullptr, nullptr, bbox)) {
    log_line("gdi32: SetWinMetaFileBits -> NULL (not a valid WMF stream)");
    return nullptr;
  }
  // The handle wraps the WMF stream; PlayEnhMetaFile on it fails named
  // (it is not an EMF), PlayMetaFile plays it. Conversion is not faked.
  log_line("gdi32: SetWinMetaFileBits -> WMF handle (no EMF conversion; "
           "play with PlayMetaFile)");
  return mf_store(std::move(bytes), false, "", bbox, nullptr);
}
// Play one record with a caller-owned handle table (Enum* + Play*Record
// pattern). Created objects are written back into the guest table.
int TRT_GUEST_ABI trt_PlayMetaFileRecord(void* hdc, void* table, void* record,
                                         u32 n_handles) {
  if (!trt_user32_dc_is_valid(hdc) || !table || !record) return 0;
  const u8* rec = (const u8*)record;
  const u32 words = mf_rd32(rec);
  if (words < 3 || words > (1u << 24)) return 0;
  mf_play pl;
  pl.guest_table = true;
  void** guest = (void**)table;
  for (u32 i = 0; i < n_handles; ++i) pl.table.push_back(guest[i]);
  mf_play_begin(&pl, hdc, false);
  const bool valid = mf_play_wmf_record(&pl, rec, words);
  const int rc = mf_play_end(&pl);
  for (u32 i = 0; i < n_handles && i < pl.table.size(); ++i)
    guest[i] = pl.table[i];
  return valid ? rc : 0;
}
int TRT_GUEST_ABI trt_PlayEnhMetaFileRecord(void* hdc, void* table,
                                            const void* record, u32 n_handles) {
  if (!trt_user32_dc_is_valid(hdc) || !table || !record) return 0;
  const u8* rec = (const u8*)record;
  const u32 size = mf_rd32(rec + 4);
  if (size < 8 || (size & 3) || size > (64u << 20)) return 0;
  mf_play pl;
  pl.guest_table = true;
  void** guest = (void**)table;
  for (u32 i = 0; i < n_handles; ++i) pl.table.push_back(guest[i]);
  mf_play_begin(&pl, hdc, true);
  const bool valid = mf_play_emf_record(&pl, rec, size);
  const int rc = mf_play_end(&pl);
  for (u32 i = 0; i < n_handles && i < pl.table.size(); ++i)
    guest[i] = pl.table[i];
  return valid ? rc : 0;
}
u32 TRT_GUEST_ABI trt_GetEnhMetaFilePixelFormat(void* hemf, u32 n, void* fmt) {
  (void)n; (void)fmt;
  mf_obj* o = mf_by_handle(hemf);
  if (!o || !o->enh) return 0;
  log_line("gdi32: GetEnhMetaFilePixelFormat -> 0 (metafile carries no "
           "pixel format record)");
  return 0;
}

int TRT_GUEST_ABI trt_StartDocA(void* hdc, const void* di) {
  (void)hdc; (void)di; GDI_NAMED_SP("StartDocA", "no printer on console");
}
int TRT_GUEST_ABI trt_StartDocW(void* hdc, const void* di) {
  (void)hdc; (void)di; GDI_NAMED_SP("StartDocW", "no printer on console");
}
int TRT_GUEST_ABI trt_StartPage(void* hdc) {
  (void)hdc; GDI_NAMED_SP("StartPage", "no printer on console");
}
int TRT_GUEST_ABI trt_EndPage(void* hdc) {
  (void)hdc; GDI_NAMED_SP("EndPage", "no printer on console");
}
int TRT_GUEST_ABI trt_EndDoc(void* hdc) {
  (void)hdc; GDI_NAMED_SP("EndDoc", "no printer on console");
}
int TRT_GUEST_ABI trt_AbortDoc(void* hdc) {
  (void)hdc; GDI_NAMED_SP("AbortDoc", "no printer on console");
}
int TRT_GUEST_ABI trt_SetAbortProc(void* hdc, void* fn) {
  (void)hdc; (void)fn; GDI_NAMED_ZERO("SetAbortProc", "no printer on console");
}
void* TRT_GUEST_ABI trt_ResetDCA(void* hdc, const void* dm) {
  (void)hdc; (void)dm;
  GDI_NAMED_NULL("ResetDCA", "no printer/device DC to reset on console");
}
void* TRT_GUEST_ABI trt_ResetDCW(void* hdc, const void* dm) {
  (void)hdc; (void)dm;
  GDI_NAMED_NULL("ResetDCW", "no printer/device DC to reset on console");
}
void* TRT_GUEST_ABI trt_CreateColorSpaceA(const void* lcs) {
  (void)lcs; GDI_NAMED_NULL("CreateColorSpaceA", "no ICM on console");
}
void* TRT_GUEST_ABI trt_CreateColorSpaceW(const void* lcs) {
  (void)lcs; GDI_NAMED_NULL("CreateColorSpaceW", "no ICM on console");
}
int TRT_GUEST_ABI trt_DeleteColorSpace(void* hcs) {
  (void)hcs; GDI_NAMED_ZERO("DeleteColorSpace", "no ICM color spaces exist");
}
void* TRT_GUEST_ABI trt_SetColorSpace(void* hdc, void* hcs) {
  (void)hdc; (void)hcs; GDI_NAMED_NULL("SetColorSpace", "no ICM on console");
}
void* TRT_GUEST_ABI trt_GetColorSpace(void* hdc) {
  (void)hdc; GDI_NAMED_NULL("GetColorSpace", "no ICM on console");
}
int TRT_GUEST_ABI trt_GetLogColorSpaceA(void* hcs, void* lcs, u32 n) {
  (void)hcs; (void)lcs; (void)n;
  GDI_NAMED_ZERO("GetLogColorSpaceA", "no ICM color spaces exist");
}
int TRT_GUEST_ABI trt_GetLogColorSpaceW(void* hcs, void* lcs, u32 n) {
  (void)hcs; (void)lcs; (void)n;
  GDI_NAMED_ZERO("GetLogColorSpaceW", "no ICM color spaces exist");
}
int TRT_GUEST_ABI trt_CheckColorsInGamut(void* hdc, void* rgb, void* res,
                                         u32 n) {
  (void)hdc; (void)rgb; (void)res; (void)n;
  GDI_NAMED_ZERO("CheckColorsInGamut", "no ICM gamut checking on console");
}
int TRT_GUEST_ABI trt_EnumICMProfilesA(void* hdc, void* fn, void* lp) {
  (void)hdc; (void)fn; (void)lp;
  return gdi_named_fail("EnumICMProfilesA", "no ICM profiles on console", -1);
}
int TRT_GUEST_ABI trt_EnumICMProfilesW(void* hdc, void* fn, void* lp) {
  (void)hdc; (void)fn; (void)lp;
  return gdi_named_fail("EnumICMProfilesW", "no ICM profiles on console", -1);
}
int TRT_GUEST_ABI trt_UpdateICMRegKeyA(u32 r, char* a, char* b, u32 cmd) {
  (void)r; (void)a; (void)b; (void)cmd;
  GDI_NAMED_ZERO("UpdateICMRegKeyA", "no ICM profile registry on console");
}
int TRT_GUEST_ABI trt_UpdateICMRegKeyW(u32 r, u16* a, u16* b, u32 cmd) {
  (void)r; (void)a; (void)b; (void)cmd;
  GDI_NAMED_ZERO("UpdateICMRegKeyW", "no ICM profile registry on console");
}
int TRT_GUEST_ABI trt_SetICMProfileA(void* hdc, char* f) {
  (void)hdc; (void)f; GDI_NAMED_ZERO("SetICMProfileA", "no ICM on console");
}
int TRT_GUEST_ABI trt_SetICMProfileW(void* hdc, u16* f) {
  (void)hdc; (void)f; GDI_NAMED_ZERO("SetICMProfileW", "no ICM on console");
}
int TRT_GUEST_ABI trt_ColorMatchToTarget(void* hdc, void* htarget, u32 act) {
  (void)hdc; (void)htarget; (void)act;
  GDI_NAMED_ZERO("ColorMatchToTarget", "no ICM colour matching on console");
}
int TRT_GUEST_ABI trt_TranslateBitmapBits(void* hdc, void* src, u32 sfmt,
                                          void* dst, u32 dfmt, void* cs,
                                          u32 intent, u32 flags, void* res,
                                          u32 n) {
  (void)hdc; (void)src; (void)sfmt; (void)dst; (void)dfmt; (void)cs;
  (void)intent; (void)flags; (void)res; (void)n;
  GDI_NAMED_ZERO("TranslateBitmapBits", "no ICM bitmap translation on console");
}
#undef GDI_NAMED_NULL
#undef GDI_NAMED_ZERO
#undef GDI_NAMED_SP

int TRT_GUEST_ABI trt_GdiFlush(void) { return 1; }

// ---- pixel-format & gamma surface ----
struct px_fmt {
  u16 size; u16 version; u32 flags;
  u8 pixel_type; u8 color_bits;
  u8 red_bits, red_shift, green_bits, green_shift, blue_bits, blue_shift;
  u8 alpha_bits, alpha_shift, accum_bits, accum_r, accum_g, accum_b, accum_a;
  u8 depth_bits, stencil_bits, aux_buffers, layer_type, reserved;
  u32 layer_mask, visible_mask, damage_mask;
};
int TRT_GUEST_ABI trt_ChoosePixelFormat(void* hdc, const void* want) {
  (void)hdc; (void)want;
  log_line("gdi32: ChoosePixelFormat -> 1 (fixed format)");
  return 1;
}
int TRT_GUEST_ABI trt_DescribePixelFormat(void* hdc, int iPixelFormat,
                                          u32 nBytes, void* ppfd) {
  (void)hdc; (void)iPixelFormat;
  if (ppfd && nBytes >= 40) {
    memset(ppfd, 0, 40);
    px_fmt* p = (px_fmt*)ppfd;
    p->size = 40;
    p->version = 1;
    p->flags = 0x00000025u;  // PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER
    p->color_bits = 32;
    p->red_bits = 8; p->green_bits = 8; p->blue_bits = 8; p->alpha_bits = 8;
    p->depth_bits = 24;
    p->stencil_bits = 8;
  }
  return 1;
}
u32 TRT_GUEST_ABI trt_SetDCBrushColor(void* hdc, u32 color) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // CLR_INVALID
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0xFFFFFFFFu;
  const u32 prev = s->brush_color;
  s->brush_color = color & 0x00FFFFFFu;
  return prev;
}

u32 TRT_GUEST_ABI trt_SetDCPenColor(void* hdc, u32 color) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // CLR_INVALID
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, true);
  if (!s) return 0xFFFFFFFFu;
  const u32 prev = s->pen_color;
  s->pen_color = color & 0x00FFFFFFu;
  return prev;
}
int TRT_GUEST_ABI trt_GetPixelFormat(void* hdc) {
  (void)hdc;
  // The bridge models one fixed pixel format (index 1) per DC — the same
  // model ChoosePixelFormat/DescribePixelFormat/SetPixelFormat implement.
  // Returning it (not 0) is what keeps SDL3's GL-attribute path consistent.
  return 1;
}
int TRT_GUEST_ABI trt_SetPixelFormat(void* hdc, int fmt, const void* descr) {
  (void)hdc; (void)descr;
  char line[96];
  snprintf(line, sizeof(line), "gdi32: SetPixelFormat fmt=%d -> 1", fmt);
  log_line(line);
  return 1;
}
int TRT_GUEST_ABI trt_SwapBuffers(void* hdc) {
  return trt_wgl_swap_buffers(hdc);
}
int TRT_GUEST_ABI trt_SetDeviceGammaRamp(void* hdc, void* lpRamp) {
  (void)hdc; (void)lpRamp;
  // No gamma control reaches the console display from here; the identity
  // ramp GetDeviceGammaRamp reports is the truth, so a set fails named
  // rather than claiming a ramp that was never applied.
  log_line("gdi32: SetDeviceGammaRamp -> FALSE (no display gamma control)");
  return 0;
}
int TRT_GUEST_ABI trt_GetDeviceGammaRamp(void* hdc, void* lpRamp) {
  (void)hdc;
  if (!lpRamp) return 0;
  u16* r = (u16*)lpRamp;
  for (int c = 0; c < 3; ++c)
    for (int i = 0; i < 256; ++i)
      r[c * 256 + i] = (u16)(i * 257);
  return 1;
}
int TRT_GUEST_ABI trt_GetDeviceCaps(void* hdc, int index) {
  (void)hdc;
  int v = 0;
  switch (index) {
    case 8:   v = 1920; break;  // HORZRES
    case 10:  v = 1080; break;  // VERTRES
    case 12:  v = 32; break;    // BITSPIXEL
    case 14:  v = 1; break;     // PLANES
    case 88:  v = 96; break;    // LOGPIXELSX
    case 90:  v = 96; break;    // LOGPIXELSY
    case 104: v = 256; break;   // SIZEPALETTE
    case 116: v = 60; break;    // VREFRESH
    case 117: v = 1920; break;  // DESKTOPHORZRES
    case 118: v = 1080; break;  // DESKTOPVERTRES
    default:  v = 0; break;
  }
  char line[96];
  snprintf(line, sizeof(line), "gdi32: GetDeviceCaps(%d) -> %d (fixed)", index, v);
  log_line(line);
  return v;
}

// ---- shared with bridge_user32.cpp ----------------------------------------
// Games import GetDC/ReleaseDC from gdi32 as well as user32; the same
// user32 DC-record handlers serve both tables (extern decls, no duplication).
extern "C" void* TRT_STDCALL trt_GetDC(void* hwnd);
extern "C" int TRT_STDCALL trt_ReleaseDC(void* hwnd, void* hdc);

// ---- D3DKMT (engine adapter queries; gdi32 exports) ------------------------
// Honest stub: an adapter DOES exist on Xbox (the APU), so open/close/
// enumerate answer with a synthetic handle; per-type adapter info queries
// fail visibly with STATUS_NOT_IMPLEMENTED so engines take their fallback.
// Struct layouts are the documented WDK d3dkmthk.h ABI (x64).
namespace d3dkmt {
constexpr u32 k_status_not_impl = 0xC0000002u;  // STATUS_NOT_IMPLEMENTED
constexpr u32 k_adapter_handle = 0x44584B31u;   // 'DXK1' synthetic
}  // namespace d3dkmt

int TRT_GUEST_ABI gdi_D3DKMTOpenAdapterFromLuid(void* args) {
  // D3DKMT_OPENADAPTERFROMLUID { LUID AdapterLuid(8); ULONG hAdapter; }
  if (args) {
    u32* h = (u32*)((u8*)args + 8);
    *h = d3dkmt::k_adapter_handle;
    u32 lo, hi;
    __builtin_memcpy(&lo, args, 4);
    __builtin_memcpy(&hi, (u8*)args + 4, 4);
    char b[96];
    snprintf(b, sizeof(b),
             "gdi: D3DKMTOpenAdapterFromLuid(%08x-%08x) -> hAdapter=0x%x "
             "(synthetic Xbox APU adapter)",
             lo, hi, *h);
    log_line(b);
  }
  return 0;  // STATUS_SUCCESS
}
int TRT_GUEST_ABI gdi_D3DKMTCloseAdapter(void* args) {
  // D3DKMT_CLOSEADAPTER { ULONG hAdapter; }
  if (args) {
    char b[64];
    snprintf(b, sizeof(b), "gdi: D3DKMTCloseAdapter(hAdapter=0x%x)", *(u32*)args);
    log_line(b);
  }
  return 0;  // STATUS_SUCCESS
}
int TRT_GUEST_ABI gdi_D3DKMTQueryAdapterInfo(void* args) {
  // D3DKMT_QUERYADAPTERINFO { ULONG hAdapter(0); ULONG Type(4);
  //                           VOID* PrivateDriverData(8); UINT Size(16); }
  u32 type = args ? *(u32*)((u8*)args + 4) : 0;
  char b[96];
  snprintf(b, sizeof(b),
           "gdi: D3DKMTQueryAdapterInfo(type=%u) -> STATUS_NOT_IMPLEMENTED",
           type);
  log_line(b);
  return (int)d3dkmt::k_status_not_impl;
}
int TRT_GUEST_ABI gdi_D3DKMTEnumAdapters(void* args) {
  // D3DKMT_ENUMADAPTERS { UINT NumAdapters(0); D3DKMT_ADAPTERINFO Adapters[16](8); }
  // D3DKMT_ADAPTERINFO { ULONG hAdapter(0); LUID AdapterLuid(8); ULONG Flags(16); }
  if (args) {
    *(u32*)args = 1;
    u8* a = (u8*)args + 8;
    *(u32*)(a + 0) = d3dkmt::k_adapter_handle;
    *(u32*)(a + 8) = 0x1337u;  // LUID low (matches the D3D12 bridge LUID)
    *(i32*)(a + 12) = 0;       // LUID high
    *(u32*)(a + 16) = 0;       // Flags
  }
  log_line("gdi: D3DKMTEnumAdapters -> 1 adapter (Xbox APU, synthetic)");
  return 0;  // STATUS_SUCCESS
}

// GetICMProfileW: the console has no ICM color-management profiles. FALSE
// means "no profile associated with this DC" (real Win32 semantics); SDL3
// then skips color-space setup and uses the default framebuffer path.
int TRT_GUEST_ABI gdi_GetICMProfileW(void* hdc, u32* name_len, u16* name) {
  (void)hdc;
  (void)name_len;
  (void)name;
  log_line("gdi32: GetICMProfileW -> FALSE (no ICM profile on console)");
  return 0;
}

// ExtEscape: printer/driver escapes are not available on the console.
// Sekiro's amd_ags path probes it; return 0 (escape not supported).
int TRT_GUEST_ABI trt_ExtEscape(void* hdc, int nEscape, int cbInput,
                                const void* lpInData, int cbOutput, void* lpOutData) {
  (void)hdc; (void)nEscape; (void)cbInput; (void)lpInData;
  (void)cbOutput; (void)lpOutData;
  return 0;
}

// GetGlyphOutlineW: font outline extraction not supported on console.
u32 TRT_GUEST_ABI trt_GetGlyphOutlineW(void* hdc, u32 uChar, u32 fuFormat,
                                       void* lpgm, u32 cbBuffer, void* lpvBuffer,
                                       const void* lpmat2) {
  (void)hdc; (void)uChar; (void)fuFormat; (void)lpgm;
  (void)cbBuffer; (void)lpvBuffer; (void)lpmat2;
  return (u32)-1;  // GDI_ERROR
}

// Run 102 (Undertale os-fallback): GetCharacterPlacement over the model
// font — identity order (no complex-script reordering), per-character
// advances from the selected font metrics, caret positions cumulative.
// GCP_RESULTS pointer fields sit at x64 offsets when lStructSize says so,
// x86 (32-bit guest pointers) otherwise.
static u32 gdi_character_placement(void* hdc, const void* str, int count,
                                   int max_extent, void* results, u32 flags,
                                   bool wide) {
  (void)max_extent; (void)flags;
  if (!str || count < 0) return 0;
  int n = count;
  if (n == 0) {  // count 0: null-terminated string
    if (wide) { const u16* s = (const u16*)str; while (s[n]) ++n; }
    else { const char* s = (const char*)str; while (s[n]) ++n; }
  }
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  if (results) {
    u8* r = (u8*)results;
    u32 struct_size = 0;
    memcpy(&struct_size, r, 4);
    const bool x64 = struct_size >= 64;
    auto field = [&](int idx) -> void* {
      if (x64) { void* p = nullptr; memcpy(&p, r + 8 + idx * 8, 8); return p; }
      u32 p = 0; memcpy(&p, r + 4 + idx * 4, 4);
      return (void*)(uintptr_t)p;
    };
    // lpOutString, lpOrder, lpDx, lpCaretPos, lpClass, lpGlyphs
    if (void* out = field(0)) {
      if (wide) memcpy(out, str, (size_t)n * 2);
      else memcpy(out, str, (size_t)n);
    }
    if (u32* order = (u32*)field(1))
      for (int i = 0; i < n; ++i) order[i] = (u32)i;
    if (i32* dx = (i32*)field(2))
      for (int i = 0; i < n; ++i) dx[i] = m.ave_w;
    if (i32* caret = (i32*)field(3))
      for (int i = 0; i < n; ++i) caret[i] = i * m.ave_w;
    if (char* cls = (char*)field(4))
      for (int i = 0; i < n; ++i) cls[i] = 0;
    if (u16* glyphs = (u16*)field(5))
      for (int i = 0; i < n; ++i)
        glyphs[i] = wide ? ((const u16*)str)[i] : (u8)((const char*)str)[i];
    const u32 n_off = x64 ? 56 : 28;  // nGlyphs, then nMaxFit
    u32 ng = (u32)n;
    memcpy(r + n_off, &ng, 4);
    memcpy(r + n_off + 4, &ng, 4);
  }
  const u32 width = (u32)(n * m.ave_w);
  return (width & 0xFFFFu) | ((u32)(m.height & 0xFFFF) << 16);
}
u32 TRT_GUEST_ABI trt_GetCharacterPlacementA(void* hdc, const char* str,
                                             int count, int max_extent,
                                             void* results, u32 flags) {
  return gdi_character_placement(hdc, str, count, max_extent, results, flags,
                                 false);
}
// The model font is a Latin font: no reordering/glyphing flags apply.
u32 TRT_GUEST_ABI trt_GetFontLanguageInfo(void* /*hdc*/) { return 0; }

// GetKerningPairsW: kerning pairs not available.
u32 TRT_GUEST_ABI trt_GetKerningPairsW(void* hdc, u32 nPairs, void* lpkrnpair) {
  (void)hdc; (void)nPairs; (void)lpkrnpair;
  return 0;
}

// ---- real logical palettes & DIB color tables ----------------------------
struct dc_pal_rec {
  void* hdc;
  void* hpal;
};
constexpr int GDI_MAX_DC_PALS = 64;
dc_pal_rec g_dc_pals[GDI_MAX_DC_PALS];
std::mutex g_pal_mu;

void* TRT_GUEST_ABI trt_CreatePalette(const void* logpal) {
  if (!logpal) return nullptr;
  const u8* p = (const u8*)logpal;
  u16 num_entries = 0;
  memcpy(&num_entries, p + 2, 2);
  if (num_entries > 256) num_entries = 256;
  const int slot = obj_alloc(TRT_GDI_OBJ_PALETTE);
  if (slot < 0) return nullptr;
  g_objs[slot].pal_count = num_entries;
  if (num_entries > 0) {
    memcpy(g_objs[slot].pal_entries, p + 4, (size_t)num_entries * 4);
  }
  return make_handle(slot);
}

void* TRT_GUEST_ABI trt_CreateHalftonePalette(void* dc) {
  // Reserve the system colors at either end and fill a 6x6x6 cube plus gray ramp.
  struct { u16 version, count; u8 rgb[256][4]; } p{0x300,256,{}};
  if (trt_GetSystemPaletteEntries(dc,0,256,p.rgb)!=256) return nullptr;
  for (int i=0; i<216; ++i) {
    auto* entry = p.rgb[10+i];
    entry[0] = (i%6)*51; entry[1] = (i/6%6)*51; entry[2] = (i/36)*51;
  }
  for (int i=0; i<20; ++i)
    memset(p.rgb[226+i],(i+1)*255/21,3);
  return trt_CreatePalette(&p);
}

void* TRT_GUEST_ABI trt_SelectPalette(void* hdc, void* hpal, int force_bkgnd) {
  mf_rec_select(hdc, hpal);
  (void)force_bkgnd;
  if (!trt_user32_dc_is_valid(hdc)) return nullptr;
  const u32 h = (u32)(uintptr_t)hpal;
  const bool is_default = (h == 0x8000000Fu);
  if (!is_default) {
    gdi_obj* o = obj_by_handle(h);
    if (!o || o->type != TRT_GDI_OBJ_PALETTE) return nullptr;
  }
  std::lock_guard<std::mutex> lk(g_pal_mu);
  void* prev = (void*)(uintptr_t)0x8000000Fu;  // DEFAULT_PALETTE
  for (int i = 0; i < GDI_MAX_DC_PALS; ++i) {
    if (g_dc_pals[i].hdc == hdc) {
      prev = g_dc_pals[i].hpal ? g_dc_pals[i].hpal : prev;
      g_dc_pals[i].hpal = hpal;
      return prev;
    }
  }
  for (int i = 0; i < GDI_MAX_DC_PALS; ++i) {
    if (!g_dc_pals[i].hdc) {
      g_dc_pals[i].hdc = hdc;
      g_dc_pals[i].hpal = hpal;
      return prev;
    }
  }
  return prev;
}

u32 TRT_GUEST_ABI trt_RealizePalette(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // GDI_ERROR
  void* cur_pal = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_pal_mu);
    for (int i = 0; i < GDI_MAX_DC_PALS; ++i) {
      if (g_dc_pals[i].hdc == hdc) {
        cur_pal = g_dc_pals[i].hpal;
        break;
      }
    }
  }
  if (!cur_pal || (uintptr_t)cur_pal == 0x8000000Full) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)cur_pal);
  return (o && o->type == TRT_GDI_OBJ_PALETTE) ? (u32)o->pal_count : 0;
}

u32 TRT_GUEST_ABI trt_GetPaletteEntries(void* hpal, u32 start, u32 count,
                                        void* entries) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hpal);
  if (!o || o->type != TRT_GDI_OBJ_PALETTE) return 0;
  if (!entries) return o->pal_count;
  if (start >= o->pal_count || count == 0) return 0;
  u32 n = o->pal_count - start;
  if (count < n) n = count;
  memcpy(entries, o->pal_entries + start, (size_t)n * 4);
  return n;
}

u32 TRT_GUEST_ABI trt_SetPaletteEntries(void* hpal, u32 start, u32 count,
                                        const void* entries) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hpal);
  if (!o || o->type != TRT_GDI_OBJ_PALETTE || !entries) return 0;
  if (start >= o->pal_count || count == 0) return 0;
  u32 n = o->pal_count - start;
  if (count < n) n = count;
  memcpy(o->pal_entries + start, entries, (size_t)n * 4);
  return n;
}

u32 TRT_GUEST_ABI trt_SetDIBColorTable(void* hdc, u32 start, u32 count,
                                       const void* colors) {
  if (!trt_user32_dc_is_valid(hdc) || !colors || count == 0 || start >= 256)
    return 0;
  void* sel = trt_user32_dc_selected(hdc);
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)sel);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP) return 0;
  u32 avail = 256u - start;
  u32 n = count < avail ? count : avail;
  memcpy(o->dib_colors + start, colors, (size_t)n * 4);
  if (start + n > o->dib_color_count)
    o->dib_color_count = (u16)(start + n);
  return n;
}

u32 TRT_GUEST_ABI trt_GetDIBColorTable(void* hdc, u32 start, u32 count,
                                       void* colors) {
  if (!trt_user32_dc_is_valid(hdc) || !colors || count == 0 || start >= 256)
    return 0;
  void* sel = trt_user32_dc_selected(hdc);
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)sel);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || start >= o->dib_color_count)
    return 0;
  u32 avail = (u32)o->dib_color_count - start;
  u32 n = count < avail ? count : avail;
  memcpy(colors, o->dib_colors + start, (size_t)n * 4);
  return n;
}

// Glyph indices: embedded glyph slots (U+0020..U+007E -> 0..94,
// U+00A0..U+00FF -> 95..190, matching gdi_font8x16.h). Uncovered code
// points get the '?' default glyph, or 0xFFFF under
// GGI_MARK_NONEXISTING_GLYPHS (0x0001). The old identity mapping
// claimed every code point had a glyph.
u32 TRT_GUEST_ABI trt_GetGlyphIndicesW(void* hdc, const u16* text, int count,
                                       u16* indices, u32 flags) {
  (void)hdc;
  if (!text || !indices || count < 0) return 0xFFFFFFFFu;  // GDI_ERROR
  if (count == 0) {
    // NULL-terminated form.
    count = 0;
    while (text[count]) ++count;
  }
  const bool mark = (flags & 0x0001u) != 0;
  for (int i = 0; i < count; ++i) {
    const u16 ch = text[i];
    if (ch >= 0x20 && ch <= 0x7E) indices[i] = (u16)(ch - 0x20);
    else if (ch >= 0xA0 && ch <= 0xFF) indices[i] = (u16)(95 + ch - 0xA0);
    else indices[i] = mark ? (u16)0xFFFF : (u16)('?' - 0x20);
  }
  return (u32)count;
}

// OUTLINETEXTMETRICW/A on x64 is 232 bytes of struct (the old 216 was
// the x86 size) plus the family/face/style/full name strings the
// otmp* fields point at BY OFFSET from the struct start. A size query
// (otm NULL or cb_size 0) returns struct+strings; a buffer that fits
// the struct but not the strings gets the struct with otmSize set to
// the bytes written. Metrics come from the same cell model as
// GetTextMetrics so the two never disagree.
static u32 gdi_outline_metrics(void* hdc, u32 cb_size, void* otm, bool wide) {
  constexpr u32 k_struct = 232;
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  const std::string style = m.italic ? "Italic" : "Regular";
  const std::string full = m.face + " " + style;
  const u32 unit = wide ? 2u : 1u;
  const u32 str_bytes = (u32)(m.face.size() + 1 + m.face.size() + 1 +
                              style.size() + 1 + full.size() + 1) * unit;
  const u32 need = k_struct + str_bytes;
  if (!otm || cb_size == 0) return need;
  if (cb_size < 4) return 0;
  const u32 to_write = cb_size < need ? cb_size : need;
  memset(otm, 0, to_write);
  u8* b = (u8*)otm;
  *(u32*)b = to_write;  // otmSize
  if (to_write >= 64) gdi_fill_text_metrics(hdc, b + 4, wide);
  if (to_write < k_struct) return to_write;
  // otmfsSelection at 76 (W) / 72 (A): italic 0x01, bold 0x20, regular 0x40.
  const u32 fs_sel_off = wide ? 76 : 72;
  *(u32*)(b + fs_sel_off) =
      (m.italic ? 0x01u : 0u) | (m.weight >= 700 ? 0x20u : 0u) |
      (!m.italic && m.weight < 700 ? 0x40u : 0u);
  const u32 base = fs_sel_off + 4;  // otmfsType
  *(u32*)(b + base) = 0;            // otmfsType (installable embedding)
  *(i32*)(b + base + 4) = 0;        // otmsCharSlopeRise
  *(i32*)(b + base + 8) = 1;        // otmsCharSlopeRun
  *(i32*)(b + base + 12) = m.italic ? -120 : 0;  // otmItalicAngle (tenths)
  *(u32*)(b + base + 16) = 2048;    // otmEMSquare
  *(i32*)(b + base + 20) = m.ascent;
  *(i32*)(b + base + 24) = -m.descent;
  *(u32*)(b + base + 28) = 0;       // otmLineGap
  *(u32*)(b + base + 32) = (u32)(m.ascent * 7 / 10);  // otmsCapEmHeight
  *(u32*)(b + base + 36) = (u32)(m.ascent / 2);       // otmsXHeight
  i32* box = (i32*)(b + base + 40);  // otmrcFontBox
  box[0] = 0; box[1] = -m.descent; box[2] = m.ave_w; box[3] = m.ascent;
  *(i32*)(b + base + 56) = m.ascent;    // otmMacAscent
  *(i32*)(b + base + 60) = -m.descent;  // otmMacDescent
  *(u32*)(b + base + 64) = 0;           // otmMacLineGap
  *(u32*)(b + base + 68) = 8;           // otmusMinimumPPEM
  // Sub/superscript POINTs at base+72..+104, strikeout/underscore after.
  i32* pts = (i32*)(b + base + 72);
  pts[0] = m.ave_w; pts[1] = m.height / 2;   // subscript size
  pts[2] = 0; pts[3] = -m.descent;           // subscript offset
  pts[4] = m.ave_w; pts[5] = m.height / 2;   // superscript size
  pts[6] = 0; pts[7] = m.ascent / 2;         // superscript offset
  *(u32*)(b + base + 104) = 1;               // otmsStrikeoutSize
  *(i32*)(b + base + 108) = m.height / 2;    // otmsStrikeoutPosition
  *(i32*)(b + base + 112) = 1;               // otmsUnderscoreSize
  *(i32*)(b + base + 116) = -2;              // otmsUnderscorePosition
  // otmpFamilyName/FaceName/StyleName/FullName at 200/208/216/224:
  // offsets from struct start, strings appended after the struct.
  const std::string* strs[4] = {&m.face, &m.face, &style, &full};
  u32 off = k_struct;
  for (int i = 0; i < 4; ++i) {
    *(u64*)(b + 200 + i * 8) = off;
    if (off < to_write) {
      const u32 avail = to_write - off;
      const u32 want = (u32)(strs[i]->size() + 1) * unit;
      const u32 put = avail < want ? avail : want;
      if (wide) {
        for (u32 k = 0; k < put / 2; ++k)
          *(u16*)(b + off + k * 2) =
              k < strs[i]->size() ? (u16)(u8)(*strs[i])[k] : (u16)0;
      } else {
        memcpy(b + off, strs[i]->c_str(),
               put < strs[i]->size() + 1 ? put : strs[i]->size() + 1);
      }
    }
    off += (u32)(strs[i]->size() + 1) * unit;
  }
  return to_write;
}
u32 TRT_GUEST_ABI trt_GetOutlineTextMetricsW(void* hdc, u32 cb_size,
                                             void* otm) {
  return gdi_outline_metrics(hdc, cb_size, otm, true);
}
int TRT_GUEST_ABI trt_GetOutlineTextMetricsA(void* hdc, u32 cb_size,
                                             void* otm) {
  return (int)gdi_outline_metrics(hdc, cb_size, otm, false);
}

// ---- GDI extras & Wine MSIX export completion ----
struct gdi_xform_state {
  int graphics_mode = 1;  // GM_COMPATIBLE
  int char_extra = 0;
  float xform[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
  i32 brush_org_x = 0;
  i32 brush_org_y = 0;
  int arc_direction = 1;  // AD_COUNTERCLOCKWISE
  float miter_limit = 10.0f;
  u32 sys_pal_use = 1;    // SYSPAL_STATIC
  int icm_mode = 2;       // ICM_OFF (1 = ICM_ON, 2 = ICM_OFF)
  bool bounds_enabled = false;
  bool bounds_empty = true;
  i32 bounds_rect[4] = {0, 0, 0, 0};
};
static std::mutex g_gdi_xform_mu;
static std::unordered_map<uintptr_t, gdi_xform_state> g_gdi_xform;
static std::unordered_map<uintptr_t, std::pair<i32, i32>> g_gdi_bm_dim;
static std::unordered_map<u32, u32> g_gdi_mem_fonts;
static u32 g_gdi_mem_font_next = 0x664D0001u;
static u32 g_gdi_batch_limit = 1u;

static void gdi_xform_mul(const float* a, const float* b, float* out) {
  float r[6];
  r[0] = a[0] * b[0] + a[1] * b[2];
  r[1] = a[0] * b[1] + a[1] * b[3];
  r[2] = a[2] * b[0] + a[3] * b[2];
  r[3] = a[2] * b[1] + a[3] * b[3];
  r[4] = a[4] * b[0] + a[5] * b[2] + b[4];
  r[5] = a[4] * b[1] + a[5] * b[3] + b[5];
  memcpy(out, r, sizeof(r));
}

static u32 TRT_GUEST_ABI trt_GetFontData(void* /*hdc*/, u32 /*table*/, u32 /*offset*/,
                                         void* /*buf*/, u32 /*cb*/) {
  return 0xFFFFFFFFu;  // GDI_ERROR (honest: no raw TTF table available)
}
static int TRT_GUEST_ABI trt_GetGraphicsMode(void* hdc) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  return it != g_gdi_xform.end() ? it->second.graphics_mode : 1;
}
static int TRT_GUEST_ABI trt_SetGraphicsMode(void* hdc, int mode) {
  if (!hdc || (mode != 1 && mode != 2)) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  int prev = st.graphics_mode;
  st.graphics_mode = mode;
  return prev;
}
static int TRT_GUEST_ABI trt_SetWorldTransform(void* hdc, const float* xf) {
  mf_rec_world_xform(hdc, xf, 0, false);
  if (!hdc || !xf) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  if (st.graphics_mode != 2) return 0;  // requires GM_ADVANCED
  memcpy(st.xform, xf, sizeof(st.xform));
  return 1;
}
static int TRT_GUEST_ABI trt_GetWorldTransform(void* hdc, float* xf) {
  if (!hdc || !xf) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  if (it != g_gdi_xform.end()) {
    memcpy(xf, it->second.xform, sizeof(it->second.xform));
  } else {
    const float id[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    memcpy(xf, id, sizeof(id));
  }
  return 1;
}
static int TRT_GUEST_ABI trt_ModifyWorldTransform(void* hdc, const float* xf, u32 mode) {
  mf_rec_world_xform(hdc, xf, mode, true);
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  if (st.graphics_mode != 2) return 0;  // GM_ADVANCED required
  if (mode == 1u) {  // MWT_IDENTITY
    const float id[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    memcpy(st.xform, id, sizeof(id));
    return 1;
  }
  if (!xf) return 0;
  if (mode == 2u) {  // MWT_LEFTMULTIPLY: xf * cur
    gdi_xform_mul(xf, st.xform, st.xform);
    return 1;
  }
  if (mode == 3u) {  // MWT_RIGHTMULTIPLY: cur * xf
    gdi_xform_mul(st.xform, xf, st.xform);
    return 1;
  }
  return 0;
}
static int TRT_GUEST_ABI trt_CombineTransform(float* out, const float* xf1, const float* xf2) {
  if (!out || !xf1 || !xf2) return 0;
  gdi_xform_mul(xf1, xf2, out);
  return 1;
}
static int TRT_GUEST_ABI trt_GetDCOrgEx(void* hdc, void* lppt) {
  if (!trt_user32_dc_is_valid(hdc) || !lppt) return 0;
  i32* pt = (i32*)lppt;
  pt[0] = 0;
  pt[1] = 0;
  return 1;
}
static int TRT_GUEST_ABI trt_GetCurrentPositionEx(void* hdc, void* lppt) {
  if (!trt_user32_dc_is_valid(hdc) || !lppt) return 0;
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, false);
  i32* pt = (i32*)lppt;
  pt[0] = s ? s->cur_x : 0;
  pt[1] = s ? s->cur_y : 0;
  return 1;
}
static u32 TRT_GUEST_ABI trt_GetDCBrushColor(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // CLR_INVALID
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, false);
  return s ? s->brush_color : 0x00FFFFFFu;
}
static u32 TRT_GUEST_ABI trt_GetDCPenColor(void* hdc) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;  // CLR_INVALID
  std::lock_guard<std::mutex> lk(g_sel_mu);
  dc_selection* s = dc_sel(hdc, false);
  return s ? s->pen_color : 0x00000000u;
}
static int TRT_GUEST_ABI trt_SetPixelV(void* hdc, int x, int y, u32 color) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  return trt_raster::set_pixel(hdc, x, y, color) ? 1 : 0;
}
static u32 TRT_GUEST_ABI trt_GetNearestColor(void* hdc, u32 color) {
  if (!trt_user32_dc_is_valid(hdc)) return 0xFFFFFFFFu;
  return color & 0x00FFFFFFu;
}
static void* TRT_GUEST_ABI trt_CreateICA(const char* drv, const char* dev,
                                         const char* port, const void* dm) {
  return trt_CreateDCA(drv, dev, port, dm);
}
static void* TRT_GUEST_ABI trt_CreateICW(const u16* drv, const u16* dev,
                                         const u16* port, const void* dm) {
  return trt_CreateDCW(drv, dev, port, dm);
}
static int TRT_GUEST_ABI trt_SetBrushOrgEx(void* hdc, int x, int y, void* lppt) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  if (lppt) {
    ((i32*)lppt)[0] = st.brush_org_x;
    ((i32*)lppt)[1] = st.brush_org_y;
  }
  st.brush_org_x = x;
  st.brush_org_y = y;
  return 1;
}
static int TRT_GUEST_ABI trt_GetBrushOrgEx(void* hdc, void* lppt) {
  if (!hdc || !lppt) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  ((i32*)lppt)[0] = it != g_gdi_xform.end() ? it->second.brush_org_x : 0;
  ((i32*)lppt)[1] = it != g_gdi_xform.end() ? it->second.brush_org_y : 0;
  return 1;
}
static int TRT_GUEST_ABI trt_SetArcDirection(void* hdc, int dir) {
  if (!hdc || (dir != 1 && dir != 2)) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  int prev = st.arc_direction;
  st.arc_direction = dir;
  return prev;
}
static int TRT_GUEST_ABI trt_GetArcDirection(void* hdc) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  return it != g_gdi_xform.end() ? it->second.arc_direction : 1;
}
static int TRT_GUEST_ABI trt_SetMiterLimit(void* hdc, float limit, float* old_limit) {
  if (!hdc || limit < 1.0f) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  if (old_limit) *old_limit = st.miter_limit;
  st.miter_limit = limit;
  return 1;
}
static int TRT_GUEST_ABI trt_GetMiterLimit(void* hdc, float* limit) {
  if (!hdc || !limit) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  *limit = it != g_gdi_xform.end() ? it->second.miter_limit : 10.0f;
  return 1;
}
static u32 TRT_GUEST_ABI trt_GdiGetBatchLimit(void) {
  return g_gdi_batch_limit;
}
static u32 TRT_GUEST_ABI trt_GdiSetBatchLimit(u32 limit) {
  u32 prev = g_gdi_batch_limit;
  g_gdi_batch_limit = limit ? limit : 1u;
  return prev;
}
static u32 TRT_GUEST_ABI trt_SetBoundsRect(void* hdc, const void* lprc, u32 flags) {
  if (!hdc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  u32 prev = (st.bounds_enabled ? 0x0004u : 0x0008u) | (st.bounds_empty ? 0x0001u : 0x0002u);
  if (flags & 0x0001u) {  // DCB_RESET
    st.bounds_empty = true;
    memset(st.bounds_rect, 0, sizeof(st.bounds_rect));
  }
  if (flags & 0x0004u) st.bounds_enabled = true;   // DCB_ENABLE
  if (flags & 0x0008u) st.bounds_enabled = false;  // DCB_DISABLE
  if ((flags & 0x0002u) && lprc) {  // DCB_ACCUMULATE
    const i32* r = (const i32*)lprc;
    if (st.bounds_empty) {
      memcpy(st.bounds_rect, r, 16);
      st.bounds_empty = (r[2] <= r[0] || r[3] <= r[1]);
    } else {
      if (r[0] < st.bounds_rect[0]) st.bounds_rect[0] = r[0];
      if (r[1] < st.bounds_rect[1]) st.bounds_rect[1] = r[1];
      if (r[2] > st.bounds_rect[2]) st.bounds_rect[2] = r[2];
      if (r[3] > st.bounds_rect[3]) st.bounds_rect[3] = r[3];
    }
  }
  return prev;
}
static u32 TRT_GUEST_ABI trt_GetBoundsRect(void* hdc, void* lprc, u32 flags) {
  if (!hdc || !lprc) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  memcpy(lprc, st.bounds_rect, 16);
  u32 ret = (st.bounds_enabled ? 0x0004u : 0x0008u) | (st.bounds_empty ? 0x0001u : 0x0002u);
  if (flags & 0x0001u) {  // DCB_RESET
    st.bounds_empty = true;
    memset(st.bounds_rect, 0, sizeof(st.bounds_rect));
  }
  return ret;
}

// ---- Clipping & Regions ----
static void* TRT_GUEST_ABI trt_CreateRoundRectRgn(int x1, int y1, int x2, int y2,
                                                  int w, int h) {
  if (x2 < x1) { const int tmp = x1; x1 = x2; x2 = tmp; }
  if (y2 < y1) { const int tmp = y1; y1 = y2; y2 = tmp; }
  if (x2 <= x1 || y2 <= y1) return trt_CreateRectRgn(0, 0, 0, 0);
  if (w <= 0 || h <= 0) return trt_CreateRectRgn(x1, y1, x2, y2);
  if (!rg_area_ok(x1, y1, x2, y2)) {
    log_line("gdi32: CreateRoundRectRgn -> NULL (bounding box exceeds "
             "scanline budget)");
    return nullptr;
  }
  // Corner ellipses are w x h (clamped to the rect, as GDI clamps them),
  // centred on the inset corners.
  const double rx = (double)(w < x2 - x1 ? w : x2 - x1) / 2.0;
  const double ry = (double)(h < y2 - y1 ? h : y2 - y1) / 2.0;
  rg_rects v = rg_from_predicate(x1, y1, x2, y2, [&](i32 x, i32 y) {
    const double px = (double)x + 0.5, py = (double)y + 0.5;
    double ccx = px, ccy = py;
    if (px < x1 + rx) ccx = x1 + rx;
    else if (px > x2 - rx) ccx = x2 - rx;
    if (py < y1 + ry) ccy = y1 + ry;
    else if (py > y2 - ry) ccy = y2 - ry;
    if (ccx == px && ccy == py) return true;  // straight-edge interior
    const double dx = (px - ccx) / rx, dy = (py - ccy) / ry;
    return dx * dx + dy * dy <= 1.0;
  });
  if (v.size() > RG_MAX_RECTS) {
    log_line("gdi32: CreateRoundRectRgn -> NULL (band list exceeds cap)");
    return nullptr;
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  rg_store(&g_objs[slot], std::move(v));
  return make_handle(slot);
}
static void* TRT_GUEST_ABI trt_CreatePolyPolygonRgn(const void* pptl, const int* pc,
                                                    int cPoly, int iMode) {
  if (!pptl || !pc || cPoly <= 0 || (iMode != 1 && iMode != 2)) {
    log_line("gdi32: CreatePolyPolygonRgn -> NULL (bad points or fill mode)");
    return nullptr;
  }
  std::vector<std::pair<const i32*, int>> polys;
  const i32* pts = (const i32*)pptl;
  i64 total = 0;
  for (int i = 0; i < cPoly; ++i) {
    if (pc[i] < 0 || total + pc[i] > (i64)1 << 24) {
      log_line("gdi32: CreatePolyPolygonRgn -> NULL (bad polygon counts)");
      return nullptr;
    }
    if (pc[i] >= 3) polys.push_back(std::make_pair(pts + total * 2, pc[i]));
    total += pc[i];
  }
  rg_rects v;
  if (!rg_from_polygons(polys, iMode, &v)) {
    log_line("gdi32: CreatePolyPolygonRgn -> NULL (bounding box exceeds "
             "scanline budget)");
    return nullptr;
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  rg_store(&g_objs[slot], std::move(v));
  return make_handle(slot);
}
static int TRT_GUEST_ABI trt_EqualRgn(void* hrgn1, void* hrgn2) {
  gdi_obj* o1 = obj_by_handle((u32)(uintptr_t)hrgn1);
  gdi_obj* o2 = obj_by_handle((u32)(uintptr_t)hrgn2);
  if (!o1 || o1->type != TRT_GDI_OBJ_REGION || !o2 ||
      o2->type != TRT_GDI_OBJ_REGION)
    return 0;
  const rg_rects& a = rg_get(o1);
  const rg_rects& b = rg_get(o2);
  if (a.size() != b.size()) return 0;
  for (size_t i = 0; i < a.size(); ++i)
    if (a[i].l != b[i].l || a[i].t != b[i].t || a[i].r != b[i].r ||
        a[i].b != b[i].b)
      return 0;
  return 1;
}
static int TRT_GUEST_ABI trt_OffsetClipRgn(void* hdc, int x, int y) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;  // ERROR
  const int type = trt_raster::clip_offset(hdc, x, y);
  if (type < 0) return 0;
  mf_rec_offset_clip(hdc, x, y);
  return type;
}
static u32 TRT_GUEST_ABI trt_GetRegionData(void* hrgn, u32 nCount, void* lpRgnData) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  const rg_rects& rects = rg_get(o);
  const u32 nRects = (u32)rects.size();
  const u32 needed = 32u + nRects * 16u;
  if (!lpRgnData) return needed;
  if (nCount < needed) return 0;
  u8* p = (u8*)lpRgnData;
  memset(p, 0, needed);
  *(u32*)(p + 0) = 32u;           // dwSize = sizeof(RGNDATAHEADER)
  *(u32*)(p + 4) = 1u;            // iType = RDH_RECTANGLES
  *(u32*)(p + 8) = nRects;        // nCount
  *(u32*)(p + 12) = nRects * 16u; // nRgnSize
  *(i32*)(p + 16) = o->rg_l;      // rcBound
  *(i32*)(p + 20) = o->rg_t;
  *(i32*)(p + 24) = o->rg_r;
  *(i32*)(p + 28) = o->rg_b;
  for (u32 i = 0; i < nRects; ++i) {
    i32* rc = (i32*)(p + 32 + i * 16);
    rc[0] = rects[i].l; rc[1] = rects[i].t;
    rc[2] = rects[i].r; rc[3] = rects[i].b;
  }
  return needed;
}
static void* TRT_GUEST_ABI trt_ExtCreateRegion(const float* lpx, u32 nCount, const void* lpData) {
  if (!lpData || nCount < 32u) return nullptr;
  const u8* p = (const u8*)lpData;
  const u32 hdr_sz = *(const u32*)(p + 0);
  const u32 i_type = *(const u32*)(p + 4);
  const u32 rcnt = *(const u32*)(p + 8);
  if (hdr_sz < 32u || i_type != 1u /*RDH_RECTANGLES*/ ||
      rcnt > RG_MAX_RECTS || (u64)nCount < (u64)hdr_sz + (u64)rcnt * 16u) {
    log_line("gdi32: ExtCreateRegion -> NULL (bad RGNDATA header/count)");
    return nullptr;
  }
  const i32* rects = (const i32*)(p + hdr_sz);
  rg_rects v;
  if (!lpx) {
    for (u32 i = 0; i < rcnt; ++i) {
      const i32* rc = rects + i * 4;
      if (rc[2] > rc[0] && rc[3] > rc[1])
        v.push_back(rg_rect{rc[0], rc[1], rc[2], rc[3]});
    }
    v = rg_normalize(std::move(v));
  } else {
    for (int i = 0; i < 6; ++i) {
      if (!(lpx[i] == lpx[i]) || lpx[i] > 1e9f || lpx[i] < -1e9f) {
        log_line("gdi32: ExtCreateRegion -> NULL (non-finite XFORM)");
        return nullptr;
      }
    }
    // Transform each rect's corners into a polygon and union the exact
    // scanline sets (a rotated rect is not its bounding box).
    std::vector<i32> storage;
    std::vector<std::pair<const i32*, int>> polys;
    storage.reserve((size_t)rcnt * 8);
    for (u32 i = 0; i < rcnt; ++i) {
      const i32* rc = rects + i * 4;
      if (rc[2] <= rc[0] || rc[3] <= rc[1]) continue;
      const i32 corners[4][2] = {{rc[0], rc[1]}, {rc[2], rc[1]},
                                 {rc[2], rc[3]}, {rc[0], rc[3]}};
      for (auto& c : corners) {
        storage.push_back((i32)lroundf(c[0] * lpx[0] + c[1] * lpx[2] + lpx[4]));
        storage.push_back((i32)lroundf(c[0] * lpx[1] + c[1] * lpx[3] + lpx[5]));
      }
    }
    for (size_t off = 0; off + 8 <= storage.size(); off += 8)
      polys.push_back(std::make_pair(storage.data() + off, 4));
    // Union semantics across rects regardless of overlap: WINDING with
    // consistently-oriented quads gives union for same-sign determinants;
    // a mirrored transform flips every quad together, still consistent.
    if (!rg_from_polygons(polys, 2, &v)) {
      log_line("gdi32: ExtCreateRegion -> NULL (transformed bounds exceed "
               "scanline budget)");
      return nullptr;
    }
  }
  if (v.size() > RG_MAX_RECTS) {
    log_line("gdi32: ExtCreateRegion -> NULL (band list exceeds cap)");
    return nullptr;
  }
  const int slot = obj_alloc(TRT_GDI_OBJ_REGION);
  if (slot < 0) return nullptr;
  rg_store(&g_objs[slot], std::move(v));
  return make_handle(slot);
}
static int TRT_GUEST_ABI trt_GetRandomRgn(void* hdc, void* hrgn, int iNum) {
  if (!trt_user32_dc_is_valid(hdc)) return -1;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return -1;
  if (iNum == 1) return trt_GetClipRgn(hdc, hrgn);  // CLIPRGN
  if (iNum == 4) {  // SYSRGN: the visible region of the DC surface
    i32 w = trt_raster::width(hdc), h = trt_raster::height(hdc);
    if (w <= 0) w = 1920;
    if (h <= 0) h = 1080;
    rg_store(o, rg_rects{rg_rect{0, 0, w, h}});
    return 1;
  }
  char line[112];
  snprintf(line, sizeof(line),
           "gdi32: GetRandomRgn(iNum=%d) -> 0 (only CLIPRGN/SYSRGN modeled)",
           iNum);
  log_line(line);
  return 0;
}
// A brush handle FillRgn/FrameRgn can paint with: stock (incl. NULL_BRUSH,
// which paints nothing) or a created brush object. Anything else is FALSE,
// never a fallback colour.
static bool rg_brush_ok(void* hbr, bool* is_null) {
  const u32 h = (u32)(uintptr_t)hbr;
  *is_null = h == 0x80000005u;  // NULL_BRUSH
  if ((h & 0xFFFF0000u) == 0x80000000u) return true;
  gdi_obj* o = obj_by_handle(h);
  return o && o->type == TRT_GDI_OBJ_BRUSH;
}
static int TRT_GUEST_ABI trt_FillRgn(void* hdc, void* hrgn, void* hbr) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  bool is_null = false;
  if (!rg_brush_ok(hbr, &is_null)) {
    log_line("gdi32: FillRgn -> FALSE (bad brush handle)");
    return 0;
  }
  mf_rec_fill_rgn(hdc, rg_get(o), hbr, 0, 0, 0);
  if (is_null) return 1;
  const u32 color = trt_gdi_brush_color(hbr);
  for (const rg_rect& r : rg_get(o))
    trt_raster::fill(hdc, r.l, r.t, r.r, r.b, color);
  return 1;
}
static int TRT_GUEST_ABI trt_FrameRgn(void* hdc, void* hrgn, void* hbr, int w, int h) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  bool is_null = false;
  if (!rg_brush_ok(hbr, &is_null) || w <= 0 || h <= 0) {
    log_line("gdi32: FrameRgn -> FALSE (bad brush or frame size)");
    return 0;
  }
  mf_rec_fill_rgn(hdc, rg_get(o), hbr, w, h, 1);
  if (is_null) return 1;
  // Frame = region minus its (w,h)-inset. The inset unions the per-rect
  // shrinks, which is exact for a single rect and the documented
  // rectilinear model for complex regions.
  rg_rects inset;
  for (const rg_rect& r : rg_get(o)) {
    const rg_rect s{r.l + w, r.t + h, r.r - w, r.b - h};
    if (s.r > s.l && s.b > s.t) inset.push_back(s);
  }
  rg_rects frame = rg_combine(rg_get(o), rg_normalize(std::move(inset)), 4);
  const u32 color = trt_gdi_brush_color(hbr);
  for (const rg_rect& r : frame)
    trt_raster::fill(hdc, r.l, r.t, r.r, r.b, color);
  return 1;
}
static int TRT_GUEST_ABI trt_PaintRgn(void* hdc, void* hrgn) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  void* hbr = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    dc_selection* s = dc_sel(hdc, false);
    hbr = s ? s->brush : (void*)(uintptr_t)STOCK_BRUSH_WHITE;
  }
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  bool is_null = false;
  if (!rg_brush_ok(hbr, &is_null)) return 0;
  mf_rec_fill_rgn(hdc, rg_get(o), hbr, 0, 0, 2);
  if (is_null) return 1;
  const u32 color = trt_gdi_brush_color(hbr);
  for (const rg_rect& r : rg_get(o))
    trt_raster::fill(hdc, r.l, r.t, r.r, r.b, color);
  return 1;
}
static int TRT_GUEST_ABI trt_InvertRgn(void* hdc, void* hrgn) {
  if (!trt_user32_dc_is_valid(hdc)) return 0;
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hrgn);
  if (!o || o->type != TRT_GDI_OBJ_REGION) return 0;
  mf_rec_invert_rgn(hdc, rg_get(o));
  for (const rg_rect& r : rg_get(o))
    trt_raster::blit(hdc, r.l, r.t, r.r - r.l, r.b - r.t, hdc, r.l, r.t,
                     0x00550009u /* DSTINVERT */, 0);
  return 1;
}

// ---- DIB / Bitmap / Blit ----
static int TRT_GUEST_ABI trt_GdiAlphaBlend(void* dst, int dx, int dy, int dw, int dh,
                                           void* src, int sx, int sy, int sw, int sh,
                                           u32 blend_fn) {
  u8 blend_op = (u8)(blend_fn & 0xFFu);
  u8 const_alpha = (u8)((blend_fn >> 16) & 0xFFu);
  if (blend_op != 0) return 0;  // only AC_SRC_OVER (0) is defined
  if (trt_raster::alpha_blend(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, const_alpha)) {
    return 1;
  }
  return trt_StretchBlt(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, 0x00CC0020u);
}
static int TRT_GUEST_ABI trt_GdiTransparentBlt(void* dst, int dx, int dy, int dw, int dh,
                                               void* src, int sx, int sy, int sw, int sh,
                                               u32 cr_transparent) {
  u32 r = cr_transparent & 0xFFu;
  u32 g = (cr_transparent >> 8) & 0xFFu;
  u32 b = (cr_transparent >> 16) & 0xFFu;
  u32 key_argb = 0xFF000000u | (r << 16) | (g << 8) | b;
  if (trt_raster::key_blit(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, key_argb)) {
    return 1;
  }
  return 0;
}
static int TRT_GUEST_ABI trt_GdiGradientFill(void* hdc, const void* pVertex, u32 nVertex,
                                             const void* pMesh, u32 nMesh, u32 ulMode) {
  if (!trt_user32_dc_is_valid(hdc) || !pVertex || !pMesh || nVertex == 0 || nMesh == 0) return 0;
  if (ulMode != 0u && ulMode != 1u) return 0;  // GRADIENT_FILL_RECT_H=0, V=1
  const u8* verts = (const u8*)pVertex;
  const u32* rects = (const u32*)pMesh;
  for (u32 i = 0; i < nMesh; ++i) {
    u32 i0 = rects[i * 2 + 0];
    u32 i1 = rects[i * 2 + 1];
    if (i0 >= nVertex || i1 >= nVertex) return 0;
    const u8* v0 = verts + i0 * 16;
    const u8* v1 = verts + i1 * 16;
    i32 x0 = *(const i32*)(v0 + 0), y0 = *(const i32*)(v0 + 4);
    i32 x1 = *(const i32*)(v1 + 0), y1 = *(const i32*)(v1 + 4);
    u32 c0 = ((u32)(*(const u16*)(v0 + 14) >> 8) << 24) |
             ((u32)(*(const u16*)(v0 + 8) >> 8) << 16) |
             ((u32)(*(const u16*)(v0 + 10) >> 8) << 8) |
             ((u32)(*(const u16*)(v0 + 12) >> 8));
    u32 c1 = ((u32)(*(const u16*)(v1 + 14) >> 8) << 24) |
             ((u32)(*(const u16*)(v1 + 8) >> 8) << 16) |
             ((u32)(*(const u16*)(v1 + 10) >> 8) << 8) |
             ((u32)(*(const u16*)(v1 + 12) >> 8));
    if ((c0 >> 24) == 0) c0 |= 0xFF000000u;
    if ((c1 >> 24) == 0) c1 |= 0xFF000000u;
    trt_raster::gradient(hdc, x0, y0, x1, y1, c0, c1, ulMode == 1u);
  }
  return 1;
}
static void* TRT_GUEST_ABI trt_CreateBitmapIndirect(const void* pbm) {
  if (!pbm) return nullptr;
  const u8* b = (const u8*)pbm;
  i32 w = *(const i32*)(b + 4);
  i32 h = *(const i32*)(b + 8);
  u16 planes = *(const u16*)(b + 16);
  u16 bpp = *(const u16*)(b + 18);
  const void* bits = *(const void* const*)(b + 24);
  return trt_CreateBitmap(w, h, planes ? planes : 1u, bpp ? bpp : 1u, bits);
}
static i32 TRT_GUEST_ABI trt_GetBitmapBits(void* hbm, i32 cb, void* lpvBits) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP) return 0;
  size_t stride = (((size_t)o->bm_w * o->bm_bpp + 15) / 16) * 2;
  size_t total = stride * (size_t)o->bm_h;
  if (!lpvBits) return (i32)total;
  if (cb <= 0 || !o->bm_bits) return 0;
  size_t to_copy = (size_t)cb < total ? (size_t)cb : total;
  memcpy(lpvBits, o->bm_bits, to_copy);
  return (i32)to_copy;
}
static i32 TRT_GUEST_ABI trt_SetBitmapBits(void* hbm, u32 cb, const void* pvBits) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || !pvBits || !o->bm_bits) return 0;
  size_t stride = (((size_t)o->bm_w * o->bm_bpp + 15) / 16) * 2;
  size_t total = stride * (size_t)o->bm_h;
  size_t to_copy = (size_t)cb < total ? (size_t)cb : total;
  memcpy(o->bm_bits, pvBits, to_copy);
  return (i32)to_copy;
}
static int TRT_GUEST_ABI trt_SetBitmapDimensionEx(void* hbm, int w, int h, void* lpsz) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& d = g_gdi_bm_dim[(uintptr_t)hbm];
  if (lpsz) {
    ((i32*)lpsz)[0] = d.first;
    ((i32*)lpsz)[1] = d.second;
  }
  d.first = w;
  d.second = h;
  return 1;
}
static int TRT_GUEST_ABI trt_GetBitmapDimensionEx(void* hbm, void* lpsz) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hbm);
  if (!o || o->type != TRT_GDI_OBJ_BITMAP || !lpsz) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_bm_dim.find((uintptr_t)hbm);
  ((i32*)lpsz)[0] = it != g_gdi_bm_dim.end() ? it->second.first : 0;
  ((i32*)lpsz)[1] = it != g_gdi_bm_dim.end() ? it->second.second : 0;
  return 1;
}

// ---- Fonts & Metrics ----
static void* TRT_GUEST_ABI trt_AddFontMemResourceEx(void* pFileView,
                                                    u32 cjSize,
                                                    void* /*pvResrved*/,
                                                    u32* pNumFonts) {
  if (pNumFonts) *pNumFonts = 0;
  if (!pFileView || cjSize == 0) return nullptr;
  std::vector<sfnt_face> faces;
  const int n = sfnt_parse_all((const u8*)pFileView, cjSize, &faces);
  if (n == 0) {
    log_line("gdi32: AddFontMemResourceEx -> NULL (not an sfnt "
             "TTF/OTF/TTC font image)");
    return nullptr;
  }
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  const u32 h = g_gdi_mem_font_next++;
  g_gdi_mem_fonts[h] = cjSize;
  const std::string source = "memory:" + std::to_string(h);
  int added = 0;
  for (const auto& f : faces)
    added += font_register_added(f.family, f.style, source, f.charset,
                                 true);
  if (pNumFonts) *pNumFonts = (u32)added;
  char line[320];
  snprintf(line, sizeof(line),
           "gdi32: AddFontMemResourceEx -> %d font(s), family '%s' "
           "registered (glyphs render with embedded face)",
           added, faces[0].family.c_str());
  log_line(line);
  return (void*)(uintptr_t)h;
}
static int TRT_GUEST_ABI trt_RemoveFontMemResourceEx(void* h) {
  {
    std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
    if (g_gdi_mem_fonts.erase((u32)(uintptr_t)h) == 0) return 0;
  }
  font_unregister_source("memory:" +
                         std::to_string((u32)(uintptr_t)h));
  return 1;
}
static int TRT_GUEST_ABI trt_AddFontResourceExA(const char* name, u32 fl,
                                                void* res) {
  (void)res;
  u16 w[512] = {};
  return font_widen_a(name, w, 512) ? font_add_resource_w(w, fl) : 0;
}
static int TRT_GUEST_ABI trt_RemoveFontResourceExA(const char* name, u32 fl,
                                                   void* res) {
  (void)fl; (void)res;
  u16 w[512] = {};
  return font_widen_a(name, w, 512) ? font_remove_resource_w(w) : 0;
}
static int TRT_GUEST_ABI trt_EnumFontFamiliesA(void* hdc, const char* fam,
                                               void* proc, i64 lparam) {
  (void)hdc;
  return font_enum_ex(false, fam ? fam : "", -1, -1, proc, lparam);
}
static int TRT_GUEST_ABI trt_EnumFontFamiliesW(void* hdc, const u16* fam,
                                               void* proc, i64 lparam) {
  (void)hdc;
  return font_enum_ex(true, fam ? font_utf16_to_utf8(fam, 64) : "", -1, -1,
                      proc, lparam);
}
static int TRT_GUEST_ABI trt_EnumFontFamiliesExA(void* hdc, void* lf,
                                                 void* proc, i64 lparam,
                                                 u32 fl) {
  (void)hdc; (void)fl;
  std::string want;
  int charset = -1, pitch_family = -1;
  if (lf) {
    const u8* b = (const u8*)lf;
    char face_z[33] = {};
    memcpy(face_z, b + 28, 32);
    want = face_z;
    charset = b[23];
    pitch_family = b[27];
  }
  return font_enum_ex(false, want, charset, pitch_family, proc, lparam);
}
// EnumFonts: callback gets LOGFONT + TEXTMETRIC (not the EX structs).
// NULL face = one entry per family; a named face = its styles.
static int font_enum_fonts(bool wide, const std::string& want, void* proc,
                           i64 lparam) {
  if (!proc) return 0;
  const std::vector<font_face_entry> faces = font_snapshot();
  int last = 1;
  std::vector<std::string> seen_families;
  for (const auto& e : faces) {
    if (!font_enum_match(e, want, -1, -1)) continue;
    if (want.empty()) {
      bool seen = false;
      for (const auto& f : seen_families)
        if (font_ieq(f, e.family)) seen = true;
      if (seen) continue;
      seen_families.push_back(e.family);
    }
    u8 lf[92] = {};
    u8 tm[60] = {};
    if (wide) {
      font_fill_logfont_w(lf, e);
      font_fill_textmetric_for(tm, true, e);
    } else {
      *(i32*)(lf + 0) = -16;
      *(i32*)(lf + 16) = 400;
      lf[23] = e.charset;
      lf[27] = e.pitch_family;
      snprintf((char*)lf + 28, 32, "%s", e.family.c_str());
      font_fill_textmetric_for(tm, false, e);
    }
    last = ((font_enum_cb)proc)(lf, tm, e.font_type, lparam);
    if (last == 0) break;
  }
  return last;
}
static int TRT_GUEST_ABI trt_EnumFontsA(void* hdc, const char* face,
                                        void* proc, i64 lparam) {
  (void)hdc;
  return font_enum_fonts(false, face ? face : "", proc, lparam);
}
static int TRT_GUEST_ABI trt_EnumFontsW(void* hdc, const u16* face,
                                        void* proc, i64 lparam) {
  (void)hdc;
  return font_enum_fonts(true, face ? font_utf16_to_utf8(face, 64) : "",
                         proc, lparam);
}
static u32 TRT_GUEST_ABI trt_GetFontUnicodeRanges(void* hdc, void* lpgs) {
  if (!hdc) return 0;
  // GLYPHSET for the embedded face: cbThis, flAccel, cGlyphsSupported,
  // cRanges, WCRANGE[] {wcLow, cGlyphs}. Coverage is exactly
  // U+0020..U+007E (95) + U+00A0..U+00FF (96) = 191 glyphs in 2 ranges;
  // the old answer claimed only Basic Latin. Returns bytes required
  // when lpgs is NULL or its cbThis is too small.
  constexpr u32 k_need = 16 + 2 * 4;
  if (!lpgs) return k_need;
  u8* p = (u8*)lpgs;
  if (*(u32*)p < k_need && *(u32*)p != 0) return k_need;
  *(u32*)(p + 0) = k_need;
  *(u32*)(p + 4) = 0u;     // flAccel (GS_8BIT_INDICES not claimed)
  *(u32*)(p + 8) = 191u;   // cGlyphsSupported
  *(u32*)(p + 12) = 2u;    // cRanges
  *(u16*)(p + 16) = 0x0020u;
  *(u16*)(p + 18) = 95u;
  *(u16*)(p + 20) = 0x00A0u;
  *(u16*)(p + 22) = 96u;
  return k_need;
}
static u32 TRT_GUEST_ABI trt_GetGlyphIndicesA(void* hdc, const char* lpstr, int c,
                                              u16* pgi, u32 fl) {
  if (!hdc || !lpstr || c <= 0 || !pgi) return 0xFFFFFFFFu;
  std::vector<u16> wide((size_t)c);
  for (int i = 0; i < c; ++i) wide[i] = (u16)(u8)lpstr[i];
  return trt_GetGlyphIndicesW(hdc, wide.data(), c, pgi, fl);
}
static int TRT_GUEST_ABI trt_GetTextFaceW(void* hdc, int c, u16* lpName) {
  if (!hdc) return 0;
  // Physical face that renders this DC (fallback named in the log at
  // CreateFont time). The old code echoed the requested LOGFONT name,
  // so "Arial" reported Arial while DejaVu glyphs painted.
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  u16 face[64] = {};
  int len = 0;
  for (size_t i = 0; i < m.face.size() && len < 63;) {
    const u8 ch = (u8)m.face[i];
    u32 cp = ch; int adv = 1;
    if ((ch & 0xE0) == 0xC0 && i + 1 < m.face.size()) {
      cp = ((ch & 0x1F) << 6) | ((u8)m.face[i + 1] & 0x3F); adv = 2;
    } else if ((ch & 0xF0) == 0xE0 && i + 2 < m.face.size()) {
      cp = ((ch & 0x0F) << 12) | (((u8)m.face[i + 1] & 0x3F) << 6) |
           ((u8)m.face[i + 2] & 0x3F);
      adv = 3;
    }
    face[len++] = (u16)(cp <= 0xFFFF ? cp : 0xFFFD);
    i += (size_t)adv;
  }
  const int needed = len + 1;
  if (!lpName || c <= 0) return needed;
  const int copy = c < needed ? c : needed;
  for (int i = 0; i < copy - 1; ++i) lpName[i] = face[i];
  lpName[copy - 1] = 0;
  return copy;
}
static int TRT_GUEST_ABI trt_GetTextFaceA(void* hdc, int c, char* lpName) {
  u16 wbuf[64] = {};
  const int wlen = trt_GetTextFaceW(hdc, 64, wbuf);
  if (wlen <= 0) return 0;
  if (!lpName || c <= 0) return wlen;
  const int copy = c < wlen ? c : wlen;
  for (int i = 0; i < copy - 1; ++i)
    lpName[i] = wbuf[i] < 0x80 ? (char)wbuf[i] : '?';
  lpName[copy - 1] = 0;
  return copy;
}
static int TRT_GUEST_ABI trt_GetCharABCWidthsW(void* hdc, u32 wFirst, u32 wLast, void* lpABC) {
  if (!hdc || !lpABC || wLast < wFirst) return 0;
  i32 adv = 8;
  i32 w0 = 0;
  if (trt_GetCharWidth32W(hdc, wFirst, wFirst, &w0) && w0 > 0) adv = w0;
  i32* out = (i32*)lpABC;
  u32 count = wLast - wFirst + 1u;
  for (u32 i = 0; i < count; ++i) {
    out[i * 3 + 0] = 0;    // abcA
    out[i * 3 + 1] = adv;  // abcB
    out[i * 3 + 2] = 0;    // abcC
  }
  return 1;
}
static int TRT_GUEST_ABI trt_GetCharABCWidthsA(void* hdc, u32 wFirst, u32 wLast, void* lpABC) {
  return trt_GetCharABCWidthsW(hdc, wFirst, wLast, lpABC);
}
static int TRT_GUEST_ABI trt_GetCharWidthFloatW(void* hdc, u32 iFirst, u32 iLast, float* lpBuf) {
  if (!hdc || !lpBuf || iLast < iFirst) return 0;
  i32 adv = 8;
  i32 w0 = 0;
  if (trt_GetCharWidth32W(hdc, iFirst, iFirst, &w0) && w0 > 0) adv = w0;
  u32 count = iLast - iFirst + 1u;
  for (u32 i = 0; i < count; ++i) lpBuf[i] = (float)adv;
  return 1;
}
static int TRT_GUEST_ABI trt_GetCharWidthFloatA(void* hdc, u32 iFirst, u32 iLast, float* lpBuf) {
  return trt_GetCharWidthFloatW(hdc, iFirst, iLast, lpBuf);
}
static u32 TRT_GUEST_ABI trt_GetKerningPairsA(void* /*hdc*/, u32 /*nPairs*/, void* /*lpKern*/) {
  return 0u;
}
static int TRT_GUEST_ABI trt_GetTextCharset(void* hdc) {
  if (!hdc) return -1;  // DEFAULT_CHARSET on failure
  gdi_font_metrics m;
  gdi_metrics(hdc, &m);
  return (int)m.charset;  // physical (embedded = ANSI_CHARSET)
}
static int TRT_GUEST_ABI trt_GetTextCharsetInfo(void* hdc, void* lpSig, u32 /*dwFlags*/) {
  if (!hdc) return -1;
  if (lpSig) {
    u32* sig = (u32*)lpSig;
    sig[0] = 1u; sig[1] = 0u; sig[2] = 0u; sig[3] = 0u;  // fsUsb[4] (Basic Latin)
    sig[4] = 1u; sig[5] = 0u;                            // fsCsb[2] (CP1252)
  }
  return trt_GetTextCharset(hdc);
}

// ---- Palette & Color Management ----
static int TRT_GUEST_ABI trt_ResizePalette(void* hpal, u32 n) {
  gdi_obj* o = obj_by_handle((u32)(uintptr_t)hpal);
  if (!o || o->type != TRT_GDI_OBJ_PALETTE || n == 0) return 0;
  o->pal_count = (u16)(n > 256u ? 256u : n);
  return 1;
}
static int TRT_GUEST_ABI trt_AnimatePalette(void* hpal, u32 start, u32 count, const void* ppe) {
  return trt_SetPaletteEntries(hpal, start, count, ppe) > 0 ? 1 : 0;
}
static u32 TRT_GUEST_ABI trt_GetSystemPaletteUse(void* hdc) {
  if (!hdc) return 0u;  // SYSPAL_ERROR
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  return it != g_gdi_xform.end() ? it->second.sys_pal_use : 1u;  // SYSPAL_STATIC
}
static u32 TRT_GUEST_ABI trt_SetSystemPaletteUse(void* hdc, u32 use) {
  if (!hdc || (use != 1u && use != 2u && use != 3u)) return 0u;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  u32 prev = st.sys_pal_use;
  st.sys_pal_use = use;
  return prev;
}
static int TRT_GUEST_ABI trt_GetICMProfileA(void* hdc, u32* pBufSize, char* pszFilename) {
  if (!hdc || !pBufSize) return 0;
  u16 wbuf[260] = {};
  u32 wlen = 260;
  int ok = gdi_GetICMProfileW(hdc, &wlen, wbuf);
  if (!ok) {
    *pBufSize = wlen;
    return 0;
  }
  if (!pszFilename || *pBufSize < wlen) {
    *pBufSize = wlen;
    return 0;
  }
  for (u32 i = 0; i < wlen; ++i) pszFilename[i] = (char)(wbuf[i] & 0x7Fu);
  *pBufSize = wlen;
  return 1;
}
static int TRT_GUEST_ABI trt_SetICMMode(void* hdc, int mode) {
  if (!hdc || (mode != 1 && mode != 2 && mode != 3 && mode != 4)) return 0;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  int prev = st.icm_mode;
  if (mode == 1 || mode == 4) {  // ICM_ON / ICM_DONE_OUTSIDEDC
    // There is no ICM profile or colour transform on the console, so
    // enabling colour management cannot succeed; ICM_OFF/ICM_QUERY can.
    log_line("gdi32: SetICMMode(ICM_ON) -> 0 (no ICM on console)");
    return 0;
  }
  if (mode != 3) st.icm_mode = mode;  // ICM_QUERY=3 does not change mode
  return prev;
}

// ---- Poly drawing ----
static int TRT_GUEST_ABI trt_PolyPolygon(void* hdc, const void* apt, const int* asz, int csz) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || !asz || csz <= 0) return 0;
  const i32* pts = (const i32*)apt;
  int off = 0;
  for (int i = 0; i < csz; ++i) {
    if (asz[i] >= 2) trt_Polygon(hdc, pts + off * 2, asz[i]);
    if (asz[i] > 0) off += asz[i];
  }
  return 1;
}
static int TRT_GUEST_ABI trt_PolyPolyline(void* hdc, const void* apt, const u32* asz, u32 csz) {
  if (!trt_user32_dc_is_valid(hdc) || !apt || !asz || csz == 0) return 0;
  const i32* pts = (const i32*)apt;
  u32 off = 0;
  for (u32 i = 0; i < csz; ++i) {
    if (asz[i] >= 2) trt_Polyline(hdc, pts + off * 2, (int)asz[i]);
    off += asz[i];
  }
  return 1;
}

static int TRT_GUEST_ABI trt_GetTextCharacterExtra(void* hdc) {
  if (!hdc) return (int)0x80000000u;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto it = g_gdi_xform.find((uintptr_t)hdc);
  return it != g_gdi_xform.end() ? it->second.char_extra : 0;
}
static int TRT_GUEST_ABI trt_SetTextCharacterExtra(void* hdc, int extra) {
  if (!hdc) return (int)0x80000000u;
  std::lock_guard<std::mutex> lk(g_gdi_xform_mu);
  auto& st = g_gdi_xform[(uintptr_t)hdc];
  int prev = st.char_extra;
  st.char_extra = extra;
  return prev;
}

int trt_bridge_register_gdi(void) {
  static const trt_named_fn k_gdi32_fns[] = {
      {"GetICMProfileW", (void*)&gdi_GetICMProfileW},
      {"D3DKMTOpenAdapterFromLuid", (void*)&gdi_D3DKMTOpenAdapterFromLuid},
      {"D3DKMTCloseAdapter", (void*)&gdi_D3DKMTCloseAdapter},
      {"D3DKMTQueryAdapterInfo", (void*)&gdi_D3DKMTQueryAdapterInfo},
      {"D3DKMTEnumAdapters", (void*)&gdi_D3DKMTEnumAdapters},
      {"CreateFontIndirectW", (void*)&trt_CreateFontIndirectW},
      {"CreateFontIndirectA", (void*)&trt_CreateFontIndirectA},
      {"CreateFontW", (void*)&trt_CreateFontW},
      {"CreateFontA", (void*)&trt_CreateFontA},
      {"CreateSolidBrush", (void*)&trt_CreateSolidBrush},
      {"CreateBrushIndirect", (void*)&trt_CreateBrushIndirect},
      {"CreatePatternBrush", (void*)&trt_CreatePatternBrush},
      {"CreateDIBPatternBrushPt", (void*)&trt_CreateDIBPatternBrushPt},
      {"CreatePen", (void*)&trt_CreatePen},
      {"CreatePenIndirect", (void*)&trt_CreatePenIndirect},
      {"ExtCreatePen", (void*)&trt_ExtCreatePen},
      {"CreateRectRgn", (void*)&trt_CreateRectRgn},
      {"CreateRectRgnIndirect", (void*)&trt_CreateRectRgnIndirect},
      {"CreatePolygonRgn", (void*)&trt_CreatePolygonRgn},
      {"CreateEllipticRgn", (void*)&trt_CreateEllipticRgn},
      {"CombineRgn", (void*)&trt_CombineRgn},
      {"OffsetRgn", (void*)&trt_OffsetRgn},
      {"PtInRegion", (void*)&trt_PtInRegion},
      {"RectInRegion", (void*)&trt_RectInRegion},
      {"GetRgnBox", (void*)&trt_GetRgnBox},
      {"GetStockObject", (void*)&trt_GetStockObject},
      {"CreateCompatibleDC", (void*)&trt_CreateCompatibleDC},
      {"CreateDCW", (void*)&trt_CreateDCW},
      {"CreateDCA", (void*)&trt_CreateDCA},
      {"DeleteDC", (void*)&trt_DeleteDC},
      {"GetDC", (void*)&trt_GetDC},
      {"ReleaseDC", (void*)&trt_ReleaseDC},
      {"SaveDC", (void*)&trt_SaveDC},
      {"RestoreDC", (void*)&trt_RestoreDC},
      {"CreateBitmap", (void*)&trt_CreateBitmap},
      {"CreateCompatibleBitmap", (void*)&trt_CreateCompatibleBitmap},
      {"CreateDIBSection", (void*)&trt_CreateDIBSection},
      {"GetDIBits", (void*)&trt_GetDIBits},
      {"SetDIBits", (void*)&trt_SetDIBits},
      {"SetDIBitsToDevice", (void*)&trt_SetDIBitsToDevice},
      {"StretchDIBits", (void*)&trt_StretchDIBits},
      {"BitBlt", (void*)&trt_BitBlt},
      {"StretchBlt", (void*)&trt_StretchBlt},
      {"SetStretchBltMode", (void*)&trt_SetStretchBltMode},
      {"GetStretchBltMode", (void*)&trt_GetStretchBltMode},
      {"PatBlt", (void*)&trt_PatBlt},
      {"GetPixel", (void*)&trt_GetPixel},
      {"SetPixel", (void*)&trt_SetPixel},
      {"SelectObject", (void*)&trt_SelectObject},
      {"DeleteObject", (void*)&trt_DeleteObject},
      {"SetBkMode", (void*)&trt_SetBkMode},
      {"GetBkMode", (void*)&trt_GetBkMode},
      {"SetTextColor", (void*)&trt_SetTextColor},
      {"SetBkColor", (void*)&trt_SetBkColor},
      {"SetTextAlign", (void*)&trt_SetTextAlign},
      {"GetTextAlign", (void*)&trt_GetTextAlign},
      {"SetMapperFlags", (void*)&trt_SetMapperFlags},
      {"SetTextJustification", (void*)&trt_SetTextJustification},
      {"SetColorAdjustment", (void*)&trt_SetColorAdjustment},
      {"GetColorAdjustment", (void*)&trt_GetColorAdjustment},
      {"GetCurrentObject", (void*)&trt_GetCurrentObject},
      {"GetTextExtentPointA", (void*)&trt_GetTextExtentPointA},
      {"GetTextExtentPointW", (void*)&trt_GetTextExtentPointW},
      {"GetTextExtentExPointA", (void*)&trt_GetTextExtentExPointA},
      {"GetTextExtentExPointW", (void*)&trt_GetTextExtentExPointW},
      {"GetCharWidth32A", (void*)&trt_GetCharWidth32A},
      {"GetCharWidth32W", (void*)&trt_GetCharWidth32W},
      {"GetCharWidthA", (void*)&trt_GetCharWidthA},
      {"GetCharWidthW", (void*)&trt_GetCharWidthW},
      {"GetCharABCWidthsFloatA", (void*)&trt_GetCharABCWidthsFloatA},
      {"GetCharABCWidthsFloatW", (void*)&trt_GetCharABCWidthsFloatW},
      {"GetCharacterPlacementW", (void*)&trt_GetCharacterPlacementW},
      {"TranslateCharsetInfo", (void*)&trt_TranslateCharsetInfo},
      {"IntersectClipRect", (void*)&trt_IntersectClipRect},
      {"ExcludeClipRect", (void*)&trt_ExcludeClipRect},
      {"UnrealizeObject", (void*)&trt_UnrealizeObject},
      {"UpdateColors", (void*)&trt_UpdateColors},
      {"GetOutlineTextMetricsA", (void*)&trt_GetOutlineTextMetricsA},
      {"BeginPath", (void*)&trt_BeginPath},
      {"EndPath", (void*)&trt_EndPath},
      {"AbortPath", (void*)&trt_AbortPath},
      {"CloseFigure", (void*)&trt_CloseFigure},
      {"GetPath", (void*)&trt_GetPath},
      {"FlattenPath", (void*)&trt_FlattenPath},
      {"WidenPath", (void*)&trt_WidenPath},
      {"StrokePath", (void*)&trt_StrokePath},
      {"FillPath", (void*)&trt_FillPath},
      {"StrokeAndFillPath", (void*)&trt_StrokeAndFillPath},
      {"SelectClipPath", (void*)&trt_SelectClipPath},
      {"SetPolyFillMode", (void*)&trt_SetPolyFillMode},
      {"GetPolyFillMode", (void*)&trt_GetPolyFillMode},
      {"PathToRegion", (void*)&trt_PathToRegion},
      {"PolylineTo", (void*)&trt_PolylineTo},
      {"PolyBezier", (void*)&trt_PolyBezier},
      {"PolyBezierTo", (void*)&trt_PolyBezierTo},
      {"GetObjectW", (void*)&trt_GetObjectW},
      {"GetObjectA", (void*)&trt_GetObjectA},
      {"GetTextExtentPoint32W", (void*)&trt_GetTextExtentPoint32W},
      {"GetTextExtentPoint32A", (void*)&trt_GetTextExtentPoint32A},
      {"GetTextMetricsW", (void*)&trt_GetTextMetricsW},
      {"GetTextMetricsA", (void*)&trt_GetTextMetricsA},
      {"TextOutW", (void*)&trt_TextOutW},
      {"TextOutA", (void*)&trt_TextOutA},
      {"ExtTextOutW", (void*)&trt_ExtTextOutW},
      {"ExtTextOutA", (void*)&trt_ExtTextOutA},
      {"ExtEscape", (void*)&trt_ExtEscape},
      {"GetGlyphOutlineW", (void*)&trt_GetGlyphOutlineW},
      {"GetGlyphOutlineA", (void*)&trt_GetGlyphOutlineW},
      {"GetCharacterPlacementA", (void*)&trt_GetCharacterPlacementA},
      {"GetFontLanguageInfo", (void*)&trt_GetFontLanguageInfo},
      {"GetKerningPairsW", (void*)&trt_GetKerningPairsW},
      // Palette and font-metric surface: real palette objects & DIB color table storage.
      {"CreateHalftonePalette", (void*)&trt_CreateHalftonePalette},
      {"GetClipRgn", (void*)&trt_GetClipRgn},
      {"CreatePalette", (void*)&trt_CreatePalette},
      {"SelectPalette", (void*)&trt_SelectPalette},
      {"RealizePalette", (void*)&trt_RealizePalette},
      {"GetPaletteEntries", (void*)&trt_GetPaletteEntries},
      {"SetPaletteEntries", (void*)&trt_SetPaletteEntries},
      {"SetDIBColorTable", (void*)&trt_SetDIBColorTable},
      {"GetDIBColorTable", (void*)&trt_GetDIBColorTable},
      {"GetGlyphIndicesW", (void*)&trt_GetGlyphIndicesW},
      {"GetOutlineTextMetricsW", (void*)&trt_GetOutlineTextMetricsW},
      {"AddFontResourceExW", (void*)&trt_AddFontResourceExW},
      {"RemoveFontResourceExW", (void*)&trt_RemoveFontResourceExW},
      {"AddFontResourceW", (void*)&trt_AddFontResourceW},
      {"RemoveFontResourceW", (void*)&trt_RemoveFontResourceW},
      {"AddFontResourceA", (void*)&trt_AddFontResourceA},
      {"RemoveFontResourceA", (void*)&trt_RemoveFontResourceA},
      {"EnumFontFamiliesExW", (void*)&trt_EnumFontFamiliesExW},
      {"SelectClipRgn", (void*)&trt_SelectClipRgn},
      {"ExtSelectClipRgn", (void*)&trt_ExtSelectClipRgn},
      {"GetClipBox", (void*)&trt_GetClipBox},
      {"SetMapMode", (void*)&trt_SetMapMode},
      {"GetMapMode", (void*)&trt_GetMapMode},
      {"SetViewportOrgEx", (void*)&trt_SetViewportOrgEx},
      {"SetWindowOrgEx", (void*)&trt_SetWindowOrgEx},
      {"MoveToEx", (void*)&trt_MoveToEx},
      {"LineTo", (void*)&trt_LineTo},
      {"Rectangle", (void*)&trt_Rectangle},
      {"Ellipse", (void*)&trt_Ellipse},
      {"Polygon", (void*)&trt_Polygon},
      {"Polyline", (void*)&trt_Polyline},
      {"RoundRect", (void*)&trt_RoundRect},
      {"Arc", (void*)&trt_Arc},
      {"Pie", (void*)&trt_Pie},
      {"Chord", (void*)&trt_Chord},
      {"GdiFlush", (void*)&trt_GdiFlush},
      {"ChoosePixelFormat", (void*)&trt_ChoosePixelFormat},
      {"DescribePixelFormat", (void*)&trt_DescribePixelFormat},
      {"SetPixelFormat", (void*)&trt_SetPixelFormat},
      {"GetPixelFormat", (void*)&trt_GetPixelFormat},
      {"SetDCBrushColor", (void*)&trt_SetDCBrushColor},
      {"SetDCPenColor", (void*)&trt_SetDCPenColor},
      {"SwapBuffers", (void*)&trt_SwapBuffers},
      {"SetDeviceGammaRamp", (void*)&trt_SetDeviceGammaRamp},
      {"GetDeviceGammaRamp", (void*)&trt_GetDeviceGammaRamp},
      {"GetDeviceCaps", (void*)&trt_GetDeviceCaps},
      // run113 Portal/Source-tools os-fallback surface
      {"GetBkColor", (void*)&trt_GetBkColor},
      {"GetTextColor", (void*)&trt_GetTextColor},
      {"SetROP2", (void*)&trt_SetROP2},
      {"GetROP2", (void*)&trt_GetROP2},
      {"GetLayout", (void*)&trt_GetLayout},
      {"SetLayout", (void*)&trt_SetLayout},
      {"GetViewportOrgEx", (void*)&trt_GetViewportOrgEx},
      {"GetWindowOrgEx", (void*)&trt_GetWindowOrgEx},
      {"OffsetViewportOrgEx", (void*)&trt_OffsetViewportOrgEx},
      {"OffsetWindowOrgEx", (void*)&trt_OffsetWindowOrgEx},
      {"GetViewportExtEx", (void*)&trt_GetViewportExtEx},
      {"GetWindowExtEx", (void*)&trt_GetWindowExtEx},
      {"SetViewportExtEx", (void*)&trt_SetViewportExtEx},
      {"SetWindowExtEx", (void*)&trt_SetWindowExtEx},
      {"ScaleViewportExtEx", (void*)&trt_ScaleViewportExtEx},
      {"ScaleWindowExtEx", (void*)&trt_ScaleWindowExtEx},
      {"DPtoLP", (void*)&trt_DPtoLP},
      {"LPtoDP", (void*)&trt_LPtoDP},
      {"PtVisible", (void*)&trt_PtVisible},
      {"RectVisible", (void*)&trt_RectVisible},
      {"SetRectRgn", (void*)&trt_SetRectRgn},
      {"GetObjectType", (void*)&trt_GetObjectType},
      {"CreateHatchBrush", (void*)&trt_CreateHatchBrush},
      {"CreateDIBitmap", (void*)&trt_CreateDIBitmap},
      {"CopyMetaFileA", (void*)&trt_CopyMetaFileA},
      {"CopyMetaFileW", (void*)&trt_CopyMetaFileW},
      {"Escape", (void*)&trt_Escape},
      {"GetSystemPaletteEntries", (void*)&trt_GetSystemPaletteEntries},
      {"GetNearestPaletteIndex", (void*)&trt_GetNearestPaletteIndex},
      {"GetFontData", (void*)&trt_GetFontData},
      {"GetFontResourceInfoW", (void*)&trt_GetFontResourceInfoW},
      {"SetGraphicsMode", (void*)&trt_SetGraphicsMode},
      {"SetWorldTransform", (void*)&trt_SetWorldTransform},
      {"GetWorldTransform", (void*)&trt_GetWorldTransform},
      {"GdiAlphaBlend", (void*)&trt_GdiAlphaBlend},
      {"GetTextCharacterExtra", (void*)&trt_GetTextCharacterExtra},
      {"SetTextCharacterExtra", (void*)&trt_SetTextCharacterExtra},
      {"GetGraphicsMode", (void*)&trt_GetGraphicsMode},
      {"ModifyWorldTransform", (void*)&trt_ModifyWorldTransform},
      {"CombineTransform", (void*)&trt_CombineTransform},
      {"GetDCOrgEx", (void*)&trt_GetDCOrgEx},
      {"GetCurrentPositionEx", (void*)&trt_GetCurrentPositionEx},
      {"GetDCBrushColor", (void*)&trt_GetDCBrushColor},
      {"GetDCPenColor", (void*)&trt_GetDCPenColor},
      {"SetPixelV", (void*)&trt_SetPixelV},
      {"GetNearestColor", (void*)&trt_GetNearestColor},
      {"CreateICA", (void*)&trt_CreateICA},
      {"CreateICW", (void*)&trt_CreateICW},
      {"SetBrushOrgEx", (void*)&trt_SetBrushOrgEx},
      {"GetBrushOrgEx", (void*)&trt_GetBrushOrgEx},
      {"SetArcDirection", (void*)&trt_SetArcDirection},
      {"GetArcDirection", (void*)&trt_GetArcDirection},
      {"SetMiterLimit", (void*)&trt_SetMiterLimit},
      {"GetMiterLimit", (void*)&trt_GetMiterLimit},
      {"GdiGetBatchLimit", (void*)&trt_GdiGetBatchLimit},
      {"GdiSetBatchLimit", (void*)&trt_GdiSetBatchLimit},
      {"SetBoundsRect", (void*)&trt_SetBoundsRect},
      {"GetBoundsRect", (void*)&trt_GetBoundsRect},
      {"CreateRoundRectRgn", (void*)&trt_CreateRoundRectRgn},
      {"CreatePolyPolygonRgn", (void*)&trt_CreatePolyPolygonRgn},
      {"EqualRgn", (void*)&trt_EqualRgn},
      {"OffsetClipRgn", (void*)&trt_OffsetClipRgn},
      {"GetRegionData", (void*)&trt_GetRegionData},
      {"ExtCreateRegion", (void*)&trt_ExtCreateRegion},
      {"GetRandomRgn", (void*)&trt_GetRandomRgn},
      {"FillRgn", (void*)&trt_FillRgn},
      {"FrameRgn", (void*)&trt_FrameRgn},
      {"PaintRgn", (void*)&trt_PaintRgn},
      {"InvertRgn", (void*)&trt_InvertRgn},
      {"GdiTransparentBlt", (void*)&trt_GdiTransparentBlt},
      {"GdiGradientFill", (void*)&trt_GdiGradientFill},
      {"CreateBitmapIndirect", (void*)&trt_CreateBitmapIndirect},
      {"GetBitmapBits", (void*)&trt_GetBitmapBits},
      {"SetBitmapBits", (void*)&trt_SetBitmapBits},
      {"SetBitmapDimensionEx", (void*)&trt_SetBitmapDimensionEx},
      {"GetBitmapDimensionEx", (void*)&trt_GetBitmapDimensionEx},
      {"AddFontMemResourceEx", (void*)&trt_AddFontMemResourceEx},
      {"RemoveFontMemResourceEx", (void*)&trt_RemoveFontMemResourceEx},
      {"AddFontResourceExA", (void*)&trt_AddFontResourceExA},
      {"RemoveFontResourceExA", (void*)&trt_RemoveFontResourceExA},
      {"EnumFontFamiliesA", (void*)&trt_EnumFontFamiliesA},
      {"EnumFontFamiliesW", (void*)&trt_EnumFontFamiliesW},
      {"EnumFontFamiliesExA", (void*)&trt_EnumFontFamiliesExA},
      {"EnumFontsA", (void*)&trt_EnumFontsA},
      {"EnumFontsW", (void*)&trt_EnumFontsW},
      {"GetFontUnicodeRanges", (void*)&trt_GetFontUnicodeRanges},
      {"GetGlyphIndicesA", (void*)&trt_GetGlyphIndicesA},
      {"GetTextFaceW", (void*)&trt_GetTextFaceW},
      {"GetTextFaceA", (void*)&trt_GetTextFaceA},
      {"GetCharABCWidthsW", (void*)&trt_GetCharABCWidthsW},
      {"GetCharABCWidthsA", (void*)&trt_GetCharABCWidthsA},
      {"GetCharWidthFloatW", (void*)&trt_GetCharWidthFloatW},
      {"GetCharWidthFloatA", (void*)&trt_GetCharWidthFloatA},
      {"GetKerningPairsA", (void*)&trt_GetKerningPairsA},
      {"GetTextCharset", (void*)&trt_GetTextCharset},
      {"GetTextCharsetInfo", (void*)&trt_GetTextCharsetInfo},
      {"ResizePalette", (void*)&trt_ResizePalette},
      {"AnimatePalette", (void*)&trt_AnimatePalette},
      {"GetSystemPaletteUse", (void*)&trt_GetSystemPaletteUse},
      {"SetSystemPaletteUse", (void*)&trt_SetSystemPaletteUse},
      {"GetICMProfileA", (void*)&trt_GetICMProfileA},
      {"SetICMMode", (void*)&trt_SetICMMode},
      {"PolyPolygon", (void*)&trt_PolyPolygon},
      {"PolyPolyline", (void*)&trt_PolyPolyline},
      // R17 gdi honesty slice: real blit/draw/text + named metafile/printer/ICM
      {"MaskBlt", (void*)&trt_MaskBlt},
      {"PlgBlt", (void*)&trt_PlgBlt},
      {"FloodFill", (void*)&trt_FloodFill},
      {"ExtFloodFill", (void*)&trt_ExtFloodFill},
      {"AngleArc", (void*)&trt_AngleArc},
      {"ArcTo", (void*)&trt_ArcTo},
      {"PolyDraw", (void*)&trt_PolyDraw},
      {"CreateEllipticRgnIndirect", (void*)&trt_CreateEllipticRgnIndirect},
      {"TabbedTextOutA", (void*)&trt_gdi_TabbedTextOutA},
      {"TabbedTextOutW", (void*)&trt_gdi_TabbedTextOutW},
      {"GetTabbedTextExtentA", (void*)&trt_gdi_GetTabbedTextExtentA},
      {"GetTabbedTextExtentW", (void*)&trt_gdi_GetTabbedTextExtentW},
      {"PolyTextOutA", (void*)&trt_PolyTextOutA},
      {"PolyTextOutW", (void*)&trt_PolyTextOutW},
      {"CreateMetaFileA", (void*)&trt_CreateMetaFileA},
      {"CreateMetaFileW", (void*)&trt_CreateMetaFileW},
      {"CloseMetaFile", (void*)&trt_CloseMetaFile},
      {"DeleteMetaFile", (void*)&trt_DeleteMetaFile},
      {"GetMetaFileA", (void*)&trt_GetMetaFileA},
      {"GetMetaFileW", (void*)&trt_GetMetaFileW},
      {"PlayMetaFile", (void*)&trt_PlayMetaFile},
      {"PlayMetaFileRecord", (void*)&trt_PlayMetaFileRecord},
      {"PlayEnhMetaFileRecord", (void*)&trt_PlayEnhMetaFileRecord},
      {"GetEnhMetaFilePixelFormat", (void*)&trt_GetEnhMetaFilePixelFormat},
      {"EnumMetaFile", (void*)&trt_EnumMetaFile},
      {"GetMetaFileBitsEx", (void*)&trt_GetMetaFileBitsEx},
      {"SetMetaFileBitsEx", (void*)&trt_SetMetaFileBitsEx},
      {"CreateEnhMetaFileA", (void*)&trt_CreateEnhMetaFileA},
      {"CreateEnhMetaFileW", (void*)&trt_CreateEnhMetaFileW},
      {"CloseEnhMetaFile", (void*)&trt_CloseEnhMetaFile},
      {"DeleteEnhMetaFile", (void*)&trt_DeleteEnhMetaFile},
      {"GetEnhMetaFileA", (void*)&trt_GetEnhMetaFileA},
      {"GetEnhMetaFileW", (void*)&trt_GetEnhMetaFileW},
      {"CopyEnhMetaFileA", (void*)&trt_CopyEnhMetaFileA},
      {"CopyEnhMetaFileW", (void*)&trt_CopyEnhMetaFileW},
      {"PlayEnhMetaFile", (void*)&trt_PlayEnhMetaFile},
      {"EnumEnhMetaFile", (void*)&trt_EnumEnhMetaFile},
      {"GetEnhMetaFileBits", (void*)&trt_GetEnhMetaFileBits},
      {"SetEnhMetaFileBits", (void*)&trt_SetEnhMetaFileBits},
      {"GetEnhMetaFileHeader", (void*)&trt_GetEnhMetaFileHeader},
      {"GetEnhMetaFileDescriptionA", (void*)&trt_GetEnhMetaFileDescriptionA},
      {"GetEnhMetaFileDescriptionW", (void*)&trt_GetEnhMetaFileDescriptionW},
      {"GetEnhMetaFilePaletteEntries", (void*)&trt_GetEnhMetaFilePaletteEntries},
      {"GetWinMetaFileBits", (void*)&trt_GetWinMetaFileBits},
      {"SetWinMetaFileBits", (void*)&trt_SetWinMetaFileBits},
      {"StartDocA", (void*)&trt_StartDocA},
      {"StartDocW", (void*)&trt_StartDocW},
      {"StartPage", (void*)&trt_StartPage},
      {"EndPage", (void*)&trt_EndPage},
      {"EndDoc", (void*)&trt_EndDoc},
      {"AbortDoc", (void*)&trt_AbortDoc},
      {"SetAbortProc", (void*)&trt_SetAbortProc},
      {"ResetDCA", (void*)&trt_ResetDCA},
      {"ResetDCW", (void*)&trt_ResetDCW},
      {"CreateColorSpaceA", (void*)&trt_CreateColorSpaceA},
      {"CreateColorSpaceW", (void*)&trt_CreateColorSpaceW},
      {"DeleteColorSpace", (void*)&trt_DeleteColorSpace},
      {"SetColorSpace", (void*)&trt_SetColorSpace},
      {"GetColorSpace", (void*)&trt_GetColorSpace},
      {"GetLogColorSpaceA", (void*)&trt_GetLogColorSpaceA},
      {"GetLogColorSpaceW", (void*)&trt_GetLogColorSpaceW},
      {"CheckColorsInGamut", (void*)&trt_CheckColorsInGamut},
      {"EnumICMProfilesA", (void*)&trt_EnumICMProfilesA},
      {"EnumICMProfilesW", (void*)&trt_EnumICMProfilesW},
      {"UpdateICMRegKeyA", (void*)&trt_UpdateICMRegKeyA},
      {"UpdateICMRegKeyW", (void*)&trt_UpdateICMRegKeyW},
      {"SetICMProfileA", (void*)&trt_SetICMProfileA},
      {"SetICMProfileW", (void*)&trt_SetICMProfileW},
      {"ColorMatchToTarget", (void*)&trt_ColorMatchToTarget},
      {"TranslateBitmapBits", (void*)&trt_TranslateBitmapBits},
  };
  trt_module_register("gdi32.dll", TRT_ROUTE_BUILTIN, k_gdi32_fns,
                      (int)(sizeof(k_gdi32_fns) / sizeof(k_gdi32_fns[0])));
  return 0;
}

} // extern "C"
