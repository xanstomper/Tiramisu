// Device-owned geometry is created once and released along with the UI brushes.
#include "dashboard_icons.inl"
winrt::com_ptr<ID2D1PathGeometry> section_icons[26];
void draw_section_icon(int i, float x, float y, ID2D1Brush* brush, float size = 21.12f) {
  static constexpr const unsigned char* paths[] = {
      kSection0, kSection1, kSection2, kSection3, kSection4, kSection5, kSection6,
      kSection7, kSection8, kSection9, kSection10, kSection11, kSection12, kSection13,
      kSection14, kSection15, kSection16, kSection17, kSection18, kSection19, kSection20,
      kSection21, kSection22, kSection23, kSection24, kSection25};
  static_assert(std::size(paths) == std::size(section_icons));
  if (i < 0 || i >= int(std::size(paths)) || !g_factory) return;
  auto& icon = section_icons[i];
  if (!icon) {
    winrt::com_ptr<ID2D1PathGeometry> geom;
    winrt::com_ptr<ID2D1GeometrySink> sink;
    if (FAILED(g_factory->CreatePathGeometry(geom.put())) || FAILED(geom->Open(sink.put()))) return;
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    auto* p = paths[i];
    auto point = [&]() {
      const D2D1_POINT_2F pt{p[0] * .1f, p[1] * .1f};
      p += 2;
      return pt;
    };
    while (*p) {
      switch (*p++) {
        case 1: sink->BeginFigure(point(), D2D1_FIGURE_BEGIN_FILLED); break;
        case 2: sink->AddLine(point()); break;
        case 3: {
          const D2D1_BEZIER_SEGMENT curve{point(), point(), point()};
          sink->AddBezier(&curve);
          break;
        }
        case 4: sink->EndFigure(D2D1_FIGURE_END_CLOSED); break;
        default: return;
      }
    }
    if (FAILED(sink->Close())) return;
    icon = std::move(geom);
  }
  motion_transform place(D2D1::Matrix3x2F::Scale(sc(size / 24.f), sc(size / 24.f)) *
                         D2D1::Matrix3x2F::Translation(x, y));
  g_ctx->FillGeometry(icon.get(), brush);
}

std::unordered_map<std::string, gpu_cover> title_bitmaps;
bool draw_game_title(const std::string& key, float x, float y, float w, float h) {
  if (g_hero_xfade_t > .45f) cover_art_request_wordmark(key);
  if (title_bitmaps.size() >= 8 && !title_bitmaps.count(key)) {
    auto it = title_bitmaps.begin();
    if (it->second.bmp) it->second.bmp->Release();
    title_bitmaps.erase(it);
  }
  auto* bmp = get_cached_art_bitmap(key, title_bitmaps, cover_art_get_wordmark_bgra);
  if (!bmp) return false;
  auto size = bmp->GetSize();
  const float scale = std::min(w / size.width, h / size.height);
  D2D1_RECT_F dst{x, y + h - size.height * scale, x + size.width * scale, y + h};
  g_ctx->DrawBitmap(bmp, &dst, 1.f, D2D1_INTERPOLATION_MODE_LINEAR);
  return true;
}

winrt::com_ptr<ID2D1LinearGradientBrush> backdrop_mask, backdrop_left, backdrop_top, shelf_shade;
winrt::com_ptr<ID2D1LinearGradientBrush> banner_floor, library_wash, full_art_shade;

// Fade art into a still field first. Only reveal the animated theme past the
// lower edge of the image, even on high-brightness Waves and during crossfades.
void shade_banner_base(float height) {
  const D2D1_GRADIENT_STOP stops[] = {
      {0.f, D2D1::ColorF(.03f,.035f,.05f,1.f)},
      {.80f, D2D1::ColorF(.03f,.035f,.05f,1.f)},
      {.90f, D2D1::ColorF(.03f,.035f,.05f,.53f)},
      {1.f, D2D1::ColorF(.03f,.035f,.05f,0.f)}};
  const float end = height * 1.25f;
  if (auto* b = position_gradient(banner_floor, stops, {0,0}, {0,end}))
    g_ctx->FillRectangle(D2D1::RectF(0,0,g_w,end),b);
}

void draw_home_backdrop(int index, int mode) {
  if (!mode || index < 0 || index >= int(g_games.size())) return;
  const auto& key = g_games[index].key_utf8;
  auto* art = get_hero_bitmap(key);
  const bool library = g_screen == UI_LIBRARY && (!console_ui.open() || console_ui.drawer());
  const bool framing = console_ui.page == console_page::framing;
  if (!art) art = get_cover_bitmap(key);
  if (!art) return;
  const bool full = mode == 2;
  const float h = banner_height(key, full ? g_h : sy(library ? 356 : 552));

  const D2D1_GRADIENT_STOP fade[] = {
      {0, D2D1::ColorF(1,1,1,1)}, {.64f, D2D1::ColorF(1,1,1,1)}, {1, D2D1::ColorF(1,1,1,0)}};
  const auto bounds = D2D1::RectF(0, 0, g_w, h);
  // A full-screen bitmap is already opaque. Skip the intermediate layer in this mode.
  if (!full) {
    auto* mask = position_gradient(backdrop_mask, fade, {0,0}, {0,h});
    if (!mask) return;
    shade_banner_base(h);
    g_ctx->PushLayer(D2D1::LayerParameters1(bounds, nullptr, D2D1_ANTIALIAS_MODE_ALIASED,
      D2D1::IdentityMatrix(), 1, mask, D2D1_LAYER_OPTIONS1_NONE), nullptr);
  }
  auto draw = [&](ID2D1Bitmap* image, float opacity, const std::string& title) {
    const auto size = image->GetSize();
    const auto record=dashboard_history.titles.find(title);
    const title_record centered{};
    const auto& crop=framing ? console_ui.draft :
        record==dashboard_history.titles.end() ? centered : record->second;
    const bool move = style.drift && !motion::reduced() && !framing;
    const bool point = !g_controller_active && g_ptr_x >= 0 && g_ptr_y >= 0;
    const auto box = crop_art(size.width,size.height,g_w,h,crop.x,crop.y,move,console_ui.clock,
                              point ? motion::pointer_x*2-1 : 0,point ? motion::pointer_y*2-1 : 0);
    const D2D1_RECT_F src{box.left,box.top,box.right,box.bottom};
    g_ctx->DrawBitmap(image, &bounds, opacity, D2D1_INTERPOLATION_MODE_LINEAR, &src);
  };
  ID2D1Bitmap* previous = nullptr;
  if (g_hero_xfade_t < 1 && !g_hero_prev_key.empty()) {
    previous = get_hero_bitmap(g_hero_prev_key);
    if (!previous) previous = get_cover_bitmap(g_hero_prev_key);
  }
  const float blend = previous ? g_hero_xfade_t*g_hero_xfade_t*(3-2*g_hero_xfade_t) : 1;
  if (previous) draw(previous,1,g_hero_prev_key);
  draw(art,blend,key);
  if (style.accent) {
    auto color = [&](const std::string& name) {
      const auto hero = g_hero_bmps.find(name), card = g_cover_bmps.find(name);
      uint32_t rgb = hero != g_hero_bmps.end() ? hero->second.accent : 0;
      if (!rgb && card != g_cover_bmps.end()) rgb = card->second.accent;
      return rgb ? D2D1::ColorF(rgb,1.f) : D2D1::ColorF(g_br_accent->GetColor().r,
          g_br_accent->GetColor().g,g_br_accent->GetColor().b);
    };
    auto to = color(key);
    if (previous) {
      const auto from = color(g_hero_prev_key);
      to.r = from.r + (to.r-from.r)*blend;
      to.g = from.g + (to.g-from.g)*blend;
      to.b = from.b + (to.b-from.b)*blend;
    }
    g_br_accent->SetColor(to);
  }
  if (style.dim > 0) {
    g_br_ink->SetOpacity(.01f*style.dim);
    g_ctx->FillRectangle(bounds,g_br_ink);
    g_br_ink->SetOpacity(1.f);
  }
  const D2D1_GRADIENT_STOP lr[] = {
      {0,D2D1::ColorF(.025f,.028f,.045f,.93f)}, {.22f,D2D1::ColorF(.025f,.028f,.045f,.73f)},
      {.65f,D2D1::ColorF(.025f,.028f,.045f,.03f)}, {1,D2D1::ColorF(.025f,.028f,.045f,.07f)}};
  const D2D1_GRADIENT_STOP top[] = {
      {0,D2D1::ColorF(.025f,.028f,.045f,.94f)}, {.40f,D2D1::ColorF(.025f,.028f,.045f,.69f)},
      {1,D2D1::ColorF(.025f,.028f,.045f,0)}};
  if (auto* b = position_gradient(backdrop_left, lr, {0,0}, {g_w,0})) g_ctx->FillRectangle(bounds,b);
  if (auto* b = position_gradient(backdrop_top, top, {0,0}, {0,sy(184)})) g_ctx->FillRectangle(bounds,b);
  if (library) {
    const D2D1_GRADIENT_STOP shade[] = {
        {0.f,D2D1::ColorF(.025f,.028f,.045f,.65f)},
        {.51f,D2D1::ColorF(.025f,.028f,.045f,.65f)},
        {.70f,D2D1::ColorF(.025f,.028f,.045f,.02f)}};
    if (auto* b = position_gradient(library_wash, shade, {0,0}, {g_w,0}))
      g_ctx->FillRectangle(bounds,b);
  }
  if (!full) {
    g_ctx->PopLayer();
  } else {
    // Keep details visible in the art while grounding text and focus rings on snow/sky.
    const D2D1_GRADIENT_STOP bottom[] = {
        {0.f,D2D1::ColorF(.025f,.028f,.045f,0.f)},
        {.32f,D2D1::ColorF(.025f,.028f,.045f,.52f)},
        {.65f,D2D1::ColorF(.025f,.028f,.045f,.70f)},
        {1.f,D2D1::ColorF(.025f,.028f,.045f,.94f)}};
    if (auto* b = position_gradient(full_art_shade,bottom,{0,sy(library ? 120 : 296)}, {0,h})) {
      b->SetOpacity(framing ? .55f : 1.f-.65f*console_ui.fade);
      g_ctx->FillRectangle(bounds,b);
    }
  }
}

// A constant luminance floor under the shelf protects the labels on bright artwork.
// This is drawn over the background, never over the covers or focus ring.
void shade_shelf() {
  const D2D1_GRADIENT_STOP shade[] = {
      {0.f, D2D1::ColorF(.03f,.035f,.05f,0.f)},
      {.25f, D2D1::ColorF(.03f,.035f,.05f,.60f)},
      {.56f, D2D1::ColorF(.03f,.035f,.05f,.18f)},
      {1.f, D2D1::ColorF(.03f,.035f,.05f,.50f)}};
  if (auto* brush = position_gradient(shelf_shade, shade, {0,sy(384)}, {0,g_h}))
    g_ctx->FillRectangle(D2D1::RectF(0,sy(384),g_w,g_h),brush);
}
