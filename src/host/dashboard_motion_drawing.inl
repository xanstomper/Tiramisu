// Native dashboard drawing helpers. Included inside ui.cpp's private namespace.
motion::Spring nav_spring, library_scroll, tab_morph;
float ripple_time = 1.f, ripple_x = .5f, ripple_y = .5f;
struct motion_transform {
  D2D1::Matrix3x2F original;
  motion_transform(const D2D1::Matrix3x2F& transform) {
    g_ctx->GetTransform(&original);
    g_ctx->SetTransform(transform * original);
  }
  ~motion_transform() { g_ctx->SetTransform(original); }
};
winrt::com_ptr<ID2D1RadialGradientBrush> card_spotlight;
winrt::com_ptr<ID2D1LinearGradientBrush> card_glare, card_border;
void card_light(float x, float y, float w, float h, bool active) {
  if (!active)
    return;
  const auto center = D2D1::Point2F(
      x + w * (g_controller_active ? .52f : std::clamp((g_ptr_x - x) / w, .08f, .92f)),
      y + h * (g_controller_active ? .26f : std::clamp((g_ptr_y - y) / h, .08f, .92f)));
  if (motion::enabled(motion::spotlight) || motion::enabled(motion::glare)) {
    D2D1_GRADIENT_STOP stops[] = {{0, D2D1::ColorF(.86f, .9f, 1.f, .24f)},
                                  {1, D2D1::ColorF(.55f, .72f, 1.f, 0.f)}};
    if (motion::enabled(motion::spotlight)) {
      if (!card_spotlight) {
        winrt::com_ptr<ID2D1GradientStopCollection> colors;
        if (SUCCEEDED(g_ctx->CreateGradientStopCollection(stops,2,colors.put())))
          g_ctx->CreateRadialGradientBrush(
              D2D1::RadialGradientBrushProperties(center,{0,0},w*.54f,h*.88f),
              colors.get(),card_spotlight.put());
      }
      if (card_spotlight) {
        card_spotlight->SetCenter(center);
        card_spotlight->SetRadiusX(w*.54f);
        card_spotlight->SetRadiusY(h*.88f);
        fill_rrect(x,y,w,h,sc(18),card_spotlight.get());
      }
    }
    if (motion::enabled(motion::glare)) {
      const float a=x+w*(.5f+.43f*std::sin(g_anim_time*.85f));
      if (auto* brush=position_gradient(card_glare,stops,{a,y},{a+w*.20f,y+h*.15f}))
        fill_rrect(x,y,w,h,sc(18),brush);
    }
  }
  if (motion::enabled(motion::focus_glow)) {
    float old = g_br_accent->GetOpacity();
    g_br_accent->SetOpacity(.24f + .10f * std::sin(g_anim_time * 2));
    stroke_rrect(x - sc(2), y - sc(2), w + sc(4), h + sc(4), sc(19), g_br_accent, sc(4));
    g_br_accent->SetOpacity(old);
  }
  if (motion::enabled(motion::border)) {
    float a = .5f + .5f * std::sin(g_anim_time * 1.3f);
    D2D1_GRADIENT_STOP stops[] = {{0, D2D1::ColorF(1, 1, 1, 0)},
                                  {.5f, D2D1::ColorF(.8f, .9f, 1, .9f)},
                                  {1, D2D1::ColorF(1, 1, 1, 0)}};
    if (auto* brush=position_gradient(card_border,stops,{x+(a-.35f)*w,y},{x+(a+.35f)*w,y+h}))
      stroke_rrect(x,y,w,h,sc(18),brush,sc(2.2f));
  }
}
D2D1::Matrix3x2F card_tilt(float x, float y, float w, float h, bool active) {
  if (!active || !motion::enabled(motion::tilt))
    return D2D1::Matrix3x2F::Identity();
  float u = g_controller_active ? .55f : std::clamp(2 * (g_ptr_x - x) / w - 1, -1.f, 1.f);
  float v = g_controller_active ? -.35f : std::clamp(2 * (g_ptr_y - y) / h - 1, -1.f, 1.f);
  return D2D1::Matrix3x2F::Skew(2.6f * u, 1.5f * v, {x + w * .5f, y + h * .5f}) *
         D2D1::Matrix3x2F::Scale(1 - .018f * std::abs(u), 1 - .015f * std::abs(v),
                                 {x + w * .5f, y + h * .5f});
}
void motion_heading(float x, float y, float w, float h, const wchar_t* title) {
  bool shine = motion::enabled(motion::shiny), gradient = motion::enabled(motion::gradient_text);
  if (motion::enabled(motion::glitch_text) && g_tab_t >= .29f && g_tab_t < .44f) {
    text_out(g_f_h2, x + sc(2), y, w, h, title, g_br_accent);
    text_out(g_f_h2, x - sc(2), y + sc(1), w, h, title, g_br_dim);
  }
  if (shine || gradient) {
    D2D1_GRADIENT_STOP stops[] = {{0, gradient ? D2D1::ColorF(.57f, .68f, 1) : g_br_accent->GetColor()},
                                  {.5f, D2D1::ColorF(1.f, 1.f, 1.f)},
                                  {1, gradient ? D2D1::ColorF(.85f, .65f, .97f) : g_br_accent2->GetColor()}};
    winrt::com_ptr<ID2D1GradientStopCollection> colors;
    winrt::com_ptr<ID2D1LinearGradientBrush> brush;
    float left = x + w * (.05f + .49f * std::sin(g_anim_time * (shine ? .85f : .33f)));
    if (SUCCEEDED(g_ctx->CreateGradientStopCollection(stops, 3, colors.put())) &&
        SUCCEEDED(g_ctx->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties({left, y}, {left + w * .65f, y + h}), colors.get(),
            brush.put()))) {
      text_out(g_f_h2, x, y, w, h, title, brush.get());
      return;
    }
  }
  text_out(g_f_h2, x, y, w, h, title, g_br_white);
}
void draw_motion_overlay() {
  if (g_dissolve_atlas && motion::enabled(motion::dissolve)) {
    const auto frame = motion::dissolve_frame(g_tab_t);
    if (frame < motion::dissolve_frames) {
      const float top = static_cast<float>(frame * motion::dissolve_rows);
      const auto source = D2D1::RectF(0, top, static_cast<float>(motion::dissolve_columns),
                                     top + motion::dissolve_rows);
      const auto viewport = D2D1::RectF(0, 0, g_w, g_h);
      g_ctx->DrawBitmap(g_dissolve_atlas.get(), &viewport, 1.0f,
                        D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &source);
    }
  }
  if (motion::enabled(motion::ripple) && ripple_time < .48f) {
    float alpha = g_br_accent->GetOpacity();
    g_br_accent->SetOpacity(.62f * (1 - ripple_time / .48f));
    float radius = sc(5 + 72 * ripple_time);
    g_ctx->DrawEllipse({{ripple_x * g_w, ripple_y * g_h}, radius, radius}, g_br_accent, sc(2));
    g_br_accent->SetOpacity(alpha);
  }
}
// Record the page contents only during its short reveal; input and top-level navigation remain
// live.
struct page_blur {
  winrt::com_ptr<ID2D1Image> old;
  winrt::com_ptr<ID2D1CommandList> commands;
  winrt::com_ptr<ID2D1Effect> effect;
  page_blur() {
    if (!motion::enabled(motion::blur) || g_tab_t >= .23f)
      return;
    // The existing page transition still fades and moves the content.
    // Avoid the extra full-page effect on Jaguar when adaptive quality is on.
    if (g_last_gen_ui && motion::session.current().adaptive)
      return;
    constexpr GUID gaussianBlur = {
        0x1feb6d69, 0x2fe6, 0x4ac9, {0x8c, 0x58, 0x1d, 0x7f, 0x93, 0xe7, 0xa6, 0xa5}};
    if (FAILED(g_ctx->CreateEffect(gaussianBlur, effect.put())) ||
        FAILED(g_ctx->CreateCommandList(commands.put())))
      return;
    g_ctx->GetTarget(old.put());
    g_ctx->SetTarget(commands.get());
  }
  ~page_blur() {
    if (!old)
      return;
    g_ctx->SetTarget(old.get());
    if (FAILED(commands->Close()))
      return;
    effect->SetInput(0, commands.get());
    effect->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sc(3.8f) * (1 - g_tab_t / .23f));
    g_ctx->DrawImage(effect.get());
  }
};
