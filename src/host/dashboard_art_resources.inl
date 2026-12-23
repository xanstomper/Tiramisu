// Round masks are local to the bitmap. A translation at draw time keeps a
// scrolling row on one cached mask instead of rebuilding geometry for each tile.
struct cover_mask {
  float width = 0, height = 0, radius = 0;
  winrt::com_ptr<ID2D1RoundedRectangleGeometry> shape;
};
std::array<cover_mask,16> cover_masks;
unsigned next_cover_mask = 0;

ID2D1RoundedRectangleGeometry* rounded_mask(float width, float height, float radius) {
  for (auto& m : cover_masks) {
    if (m.width==width && m.height==height && m.radius==radius && m.shape)
      return m.shape.get();
  }
  auto& m=cover_masks[next_cover_mask++ % cover_masks.size()];
  m = {};
  const D2D1_ROUNDED_RECT rr{{0,0,width,height},radius,radius};
  if (FAILED(g_factory->CreateRoundedRectangleGeometry(&rr,m.shape.put()))) return nullptr;
  m.width=width;
  m.height=height;
  m.radius=radius;
  return m.shape.get();
}

art_clock art_time;
art_budget art_limits = dashboard_art_budget(xbox_console_generation::unknown);
void retire_dashboard_art() {
  auto release=[](gpu_cover& entry) { if (entry.bmp) entry.bmp->Release(); };
  trim_dashboard_art(g_cover_bmps,art_limits.covers,art_time.frame,release);
  trim_dashboard_art(g_hero_bmps,art_limits.heroes,art_time.frame,release);
  trim_dashboard_art(g_portrait_bmps,art_limits.portraits,art_time.frame,release);
}

template <typename GetterFn>
ID2D1Bitmap* get_cached_art_bitmap(const std::string& key_utf8,
                                   std::unordered_map<std::string, gpu_cover>& map,
                                   GetterFn getter) {
  if (key_utf8.empty() || !g_ctx) return nullptr;
  auto& entry = map[key_utf8];
  entry.last_used = art_time.frame;
  // Gallery slots can be rebound to a different game. Only throttle the
  // three keyed dashboard caches, never gallery slots or animated logos.
  const bool managed = &map==&g_cover_bmps || &map==&g_hero_bmps || &map==&g_portrait_bmps;
  if (managed && art_time.now < entry.probe_after) return entry.bmp;
  unsigned w = 0, h = 0;
  uint64_t ver = 0;
  if (!getter(key_utf8,nullptr,&w,&h,&ver)) {
    entry.probe_after = art_time.now+120;
    return entry.bmp;
  }
  if (entry.bmp && entry.version==ver && entry.w==w && entry.h==h) {
    entry.probe_after = art_time.now+500;
    return entry.bmp;
  }
  if (managed && !art_time.admit()) return entry.bmp;
  std::vector<uint8_t> bgra;
  if (!getter(key_utf8,&bgra,&w,&h,&ver) || !w || !h ||
      w > 16384 || h > 16384 || bgra.size() < size_t(w)*h*4) {
    entry.probe_after = art_time.now+120;
    return entry.bmp;
  }
  D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                        D2D1_ALPHA_MODE_PREMULTIPLIED));
  ID2D1Bitmap* bmp = nullptr;
  if (SUCCEEDED(g_ctx->CreateBitmap(D2D1::SizeU(w, h), bgra.data(), w * 4,
                                    props, &bmp))) {
    entry.probe_after = art_time.now+500;
    if (entry.bmp) entry.bmp->Release();
    entry.accent = artwork_color(bgra.data(),w,h);
    entry.bmp = bmp;
    entry.version = ver;
    entry.w = w;
    entry.h = h;
    return bmp;
  }
  entry.probe_after = art_time.now+500;
  return entry.bmp;
}
