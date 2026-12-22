
#line 773 "ui.cpp"
void draw_surface(float x, float y, float w, float h, float rad = 12.0f,
                  bool focused = false) {
  const float r = sc(std::min(rad, 16.0f));
  fill_rrect(x, y, w, h, r, focused ? g_br_glass2 : g_br_glass);
  if (motion::enabled(motion::glass)) {
    const float sweep = .5f + .5f * std::sin(g_anim_time * .33f);
    draw_top_specular_rim(x, y, w, r, .10f + sweep * .25f);
  }
  if (focused) stroke_rrect(x, y, w, h, r, g_br_accent, sc(3));
}

void draw_primary_control(float x, float y, float w, float h) {
  fill_rrect(x, y, w, h, std::min(sc(8.0f), h * .5f), g_br_accent);
}

// Crisp Xbox Controller face button badge (ONLY drawn when controller active!)
void draw_xbox_btn(float cx, float cy, float radius, wchar_t letter,
                   ID2D1SolidColorBrush* fill_br, bool dark_text = true) {
  if (!g_controller_active) return;
  D2D1_ELLIPSE el{{cx, cy}, radius, radius};
  g_ctx->FillEllipse(&el, fill_br);
  wchar_t s[2] = {letter, 0};
  text_out(g_f_btn, cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, s,
           dark_text ? g_br_ink : g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

// Bumper pill badge [LB] / [RB] (ONLY drawn when controller active!)
void draw_bumper_pill(float x, float y, float w, float h, const wchar_t* label) {
  if (!g_controller_active) return;
  fill_rrect(x, y, w, h, h * 0.45f, g_br_pill_bg);
  stroke_rrect(x, y, w, h, h * 0.45f, g_br_border_hi, sc(1.0f));
  text_out(g_f_btn, x, y, w, h, label, g_br_sub, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}


#line 1054 "ui.cpp"
struct home_columns {
  float pad_x, gap, full_w, hero_w, right_x, right_w;
};

home_columns get_home_columns() {
  const float pad_x = sx(48.0f);
  const float gap = sx(16.0f);
  const float full_w = g_w - 2.0f * pad_x;
  const float hero_w = full_w * 0.742f;
  const float right_x = pad_x + hero_w + gap;
  const float right_w = full_w - hero_w - gap;
  return {pad_x, gap, full_w, hero_w, right_x, right_w};
}

// Layout geometry constants (1440x810 design grid matching TopNavigation.tsx & App.tsx)
struct nav_layout {
  float nav_x, nav_y, nav_w, nav_h;
  float tab_w;
  // Top-right Status Island geometry (shared by draw_top_navigation & ui_hit_test)
  float island_x, island_y, island_w, island_h;
  float end_pad, gap;
  float ctx_x, ctx_w;
  float div_x;
  float clock_x, clock_w;
  float wifi_cx, wifi_cy, wifi_size;
  float wifi_hit_x, wifi_hit_y, wifi_hit_w, wifi_hit_h;
  float av_x, av_y, av_sz;
  wchar_t time_buf[32]{};
  wchar_t date_buf[32]{};
  island_context ctx;
};

nav_layout get_nav_layout() {
  nav_layout n{};
  const home_columns cols = get_home_columns();
  const float bumper_reserve = g_controller_active ? sx(48.0f) : 0.0f;
  n.nav_x = cols.pad_x + bumper_reserve;
  n.nav_y = sy(26.0f);
  n.nav_w = cols.hero_w - bumper_reserve * 2.0f;
  n.nav_h = sy(58.0f);
  n.tab_w = n.nav_w / (float)UI_TAB_COUNT;

  SYSTEMTIME st{};
  GetLocalTime(&st);
  int hr12 = st.wHour % 12;
  if (hr12 == 0) hr12 = 12;
  const wchar_t* ampm = (st.wHour >= 12) ? L"PM" : L"AM";
  static const wchar_t* kDays[7] = {L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"};
  static const wchar_t* kMons[12] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                     L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
  swprintf(n.time_buf, 32, L"%d:%02d %ls", hr12, (int)st.wMinute, ampm);
  swprintf(n.date_buf, 32, L"%ls, %ls %d", kDays[st.wDayOfWeek % 7],
           kMons[(st.wMonth >= 1 && st.wMonth <= 12) ? st.wMonth - 1 : 0],
           (int)st.wDay);

  // Keep the neighboring metrics in place as the time and date change.
  n.clock_w = sx(89.0f);

  // Fixed island matching the Home right column [right_x, right_x + right_w]
  n.island_x = cols.right_x;
  n.island_y = n.nav_y;
  n.island_w = cols.right_w;
  n.island_h = n.nav_h;
  n.end_pad = sx(15.0f);
  n.gap = sx(12.0f);

  // Clock block left-aligned at island's left padding
  n.clock_x = n.island_x + n.end_pad;

  // Mascot avatar inset sx(5) from island's right edge, vertically centered
  n.av_sz = sc(48.0f);
  n.av_x = n.island_x + n.island_w - sx(5.0f) - n.av_sz;
  n.av_y = n.island_y + (n.island_h - n.av_sz) * 0.5f;

  // Wi-Fi icon immediately left of the logo.
  n.wifi_size = sc(26.0f);
  const float wifi_w = sc(28.0f);
  n.wifi_cx = n.av_x - n.gap - wifi_w * 0.5f;
  n.wifi_cy = n.island_y + n.island_h * 0.5f;
  n.wifi_hit_w = wifi_w + n.gap;
  n.wifi_hit_h = n.island_h;
  n.wifi_hit_x = n.wifi_cx - n.wifi_hit_w * 0.5f;
  n.wifi_hit_y = n.island_y;

  // Context segment occupies the middle space between clock block and Wi-Fi icon
  n.ctx = resolve_island_context();
  const float clock_right = n.clock_x + n.clock_w;
  const float wifi_left = n.wifi_cx - wifi_w * 0.5f;
  const float div_w = sc(1.0f);
  const float div_gap = sx(8.0f);
  const float right_gap = sx(8.0f);
  n.div_x = clock_right + div_gap + div_w * 0.5f;
  n.ctx_x = n.div_x + div_w * 0.5f + div_gap;
  n.ctx_w = std::max(0.0f, (wifi_left - right_gap) - n.ctx_x);
  return n;
}


#line 1252 "ui.cpp"
void draw_top_navigation() {
  const nav_layout nl = get_nav_layout();
  const int target_tab = (g_screen < UI_TAB_COUNT) ? (int)g_screen : 0;
  if (motion::enabled(motion::elastic) || motion::enabled(motion::fluid_tabs)) {
    nav_spring.step(float(target_tab), motion::delta, motion::session.current());
    g_nav_pill_pos = nav_spring.pos;
  } else {
    g_nav_pill_pos = motion::reduced() ? float(target_tab)
                                       : g_nav_pill_pos + (target_tab - g_nav_pill_pos) * .25f;
    nav_spring = {g_nav_pill_pos, 0};
  }
  if (fabsf((float)target_tab - g_nav_pill_pos) < 0.005f) {
    g_nav_pill_pos = (float)target_tab;
  }

  // Navigation follows the selected tab without covering artwork.
  {
    anim_scope nav_a(g_intro_t, 0.00f, 0.28f, 0.0f, -sy(38.0f), 0.985f,
                     nl.nav_x + nl.nav_w * 0.5f, nl.nav_y + nl.nav_h * 0.5f);
    if (nav_a.visible) {
      // Optional [LB] / [RB] shoulder bumper badges ONLY when controller active
      if (g_controller_active) {
        draw_bumper_pill(nl.nav_x - sx(48.0f), nl.nav_y + sy(12.0f), sx(40.0f), sy(34.0f), L"LB");
        draw_bumper_pill(nl.nav_x + nl.nav_w + sx(8.0f), nl.nav_y + sy(12.0f),
                         sx(40.0f), sy(34.0f), L"RB");
      }

      const float inset = sy(8);
      const float pill_w = nl.tab_w;
      const float center = nl.nav_x + (g_nav_pill_pos + .5f) * pill_w;
      const float stretch = motion::enabled(motion::fluid_tabs)
                                ? std::min(sc(17.f), std::abs(nav_spring.velocity) * sc(3))
                                : 0;
      const float mark = sx(48) + stretch;
      fill_rrect(center - mark * .5f, nl.nav_y + nl.nav_h - sy(5), mark,
                 sy(4), sc(2), g_br_accent);
      const wchar_t* names[UI_TAB_COUNT] = {
          L"Home", L"Library", L"Steam", L"Tools", L"Settings"};
      for (int i = 0; i < UI_TAB_COUNT; ++i) {
        const float tx = nl.nav_x + i * pill_w;
        const bool active = (target_tab == i);
        const bool hov = !active && ptr_in(tx, nl.nav_y, pill_w, nl.nav_h);
        if (hov) {
          fill_rrect(tx + sc(2.0f), nl.nav_y + inset, pill_w - sc(4.0f),
                     nl.nav_h - 2.0f * inset, sc(8),
                     g_br_pill_bg);
        }
        float mag = motion::enabled(motion::dock)
                        ? 1 + .095f * std::max(hov ? 1.f : 0.f,
                                               1 - std::min(1.f, std::abs(g_nav_pill_pos - i)))
                        : 1.f;
        motion_transform magnify(
            D2D1::Matrix3x2F::Scale(mag, mag, {tx + pill_w * .5f, nl.nav_y + nl.nav_h * .5f}));
        text_out(g_f_nav, tx, nl.nav_y, pill_w, nl.nav_h, names[i],
                 active || hov ? g_br_white : g_br_sub,
                 DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
    }
  }

  // Group 2: Right Status Island drops smoothly with slight parallax stagger
  {
    const float island_cx = nl.island_x + nl.island_w * 0.5f;
    const float island_cy = nl.island_y + nl.island_h * 0.5f;
    anim_scope stat_a(g_intro_t, 0.08f, 0.46f, 0.0f, -sy(12.0f), 0.96f,
                      island_cx, island_cy);
    if (stat_a.visible) {

      // 1. Clock block (left-aligned stack at island left padding)
      text_out_line(g_f_nav, nl.clock_x, nl.island_y + sy(5.0f), nl.clock_w, sy(25.0f),
                    nl.time_buf, g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING);
      text_out_line(g_f_small, nl.clock_x, nl.island_y + sy(29.0f), nl.clock_w, sy(22.0f),
                    nl.date_buf, g_br_dim, DWRITE_TEXT_ALIGNMENT_LEADING);

      // The middle cells switch to the download or guest status when needed.

      browser_status(nl);
    }
  }
}

#line 1414 "ui.cpp"
void draw_controller_footer(const std::vector<std::pair<wchar_t, const wchar_t*>>& hints) {
  if (!g_controller_active || hints.empty()) return;
  const float bar_h = sy(34.0f);
  const float y = g_h - bar_h - sy(10.0f);
  const float pad_side = sx(0.0f);
  const float item_gap = sx(22.0f);
  auto pill_label = [](wchar_t key) -> const wchar_t* {
    if (key == L'<') return L"◀ ▶";
    if (key == L'T') return L"LT/RT";
    if (key == L'L') return L"LB/RB";
    if (key == L'V') return L"View";
    return nullptr;
  };
  float total_w = pad_side * 2.0f;
  std::vector<float> badge_ws(hints.size(), 0.0f);
  std::vector<float> text_ws(hints.size(), 0.0f);
  for (size_t i = 0; i < hints.size(); ++i) {
    const wchar_t* pl = pill_label(hints[i].first);
    badge_ws[i] = pl ? (measure_text_width(g_f_btn, pl) + sx(16.0f)) : sc(22.0f);
    text_ws[i] = measure_text_width(g_f_small, hints[i].second);
    total_w += badge_ws[i] + sx(8.0f) + text_ws[i];
    if (i + 1 < hints.size()) total_w += item_gap;
  }
  const float max_w = g_w - sx(96);
  const float bar_w = std::min(total_w, max_w);
  const float start_x = sx(48);

  float x = start_x + pad_side;
  for (size_t i = 0; i < hints.size(); ++i) {
    if (x + badge_ws[i] > start_x + bar_w - sx(10.0f)) break;
    const wchar_t key = hints[i].first;
    const wchar_t* pl = pill_label(key);
    if (pl) {
      const float ph = sy(22.0f);
      draw_bumper_pill(x, y + (bar_h - ph) * 0.5f, badge_ws[i], ph, pl);
    } else {
      ID2D1SolidColorBrush* br = g_br_accent;
      bool dark = true;
      if (key == L'A') { br = g_br_xbox_a; dark = true; }
      else if (key == L'B') { br = g_br_xbox_b; dark = false; }
      else if (key == L'X') { br = g_br_xbox_x; dark = false; }
      else if (key == L'Y') { br = g_br_xbox_y; dark = true; }
      draw_xbox_btn(x + sc(11.0f), y + bar_h * 0.5f, sc(10.5f), key, br, dark);
    }
    const float tx = x + badge_ws[i] + sx(8.0f);
    const float avail = std::max(0.0f, (start_x + bar_w - pad_side) - tx);
    text_out_line(g_f_small, tx, y, std::min(text_ws[i] + sx(6.0f), avail), bar_h,
                  hints[i].second, g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    x = tx + text_ws[i] + item_gap;
  }
}

#line 1535 "ui.cpp"
// The same rectangles drive drawing and pointer input at every render scale.
struct dashboard_box {
  float x, y, w, h;
  bool contains(float px, float py) const {
    return px >= x && px < x + w && py >= y && py < y + h;
  }
  bool hover() const { return ptr_in(x, y, w, h); }
};

struct shelf_layout {
  const float margin = sx(48);
  const float width = g_w - 2 * margin;
  const float tile_w = (width - sx(48)) / 4;
  dashboard_box play{margin, sy(368), sx(176), sy(56)};
  dashboard_box executables{margin + sx(192), play.y, sx(192), play.h};
  dashboard_box transfer{margin + sx(400), play.y, sx(168), play.h};
  dashboard_box library{margin, sy(464), sx(284), sy(48)};
  dashboard_box storage{g_w - margin - sx(360), library.y, sx(360), library.h};
  dashboard_box tile(int slot) const {
    return {margin + slot * (tile_w + sx(16)), sy(528), tile_w, sy(176)};
  }
  int start(int total) const { return std::clamp(g_selected - 1, 0, std::max(0, total - 4)); }
};

// Shared by the renderer, hover preview and pointer activation, including mid-scroll.
struct library_tiles {
  static constexpr int cols = 4;
  const float width = (g_w - sx(96)) * .75f - sx(16);
  const float pad = sx(18), gap = sx(16);
  const float x = g_w - sx(48) - width + pad;
  const float y = sy(304) + gap + pad;
  const float bottom = g_h - sy(54);
  const float w = (width - 2 * pad - (cols - 1) * gap) / cols;
  const float h = w / 1.92f;
  const int rows = std::max(1, int((bottom - y - pad + gap) / (h + gap)));
  const int target = std::max(0, g_selected / cols - rows + 1);
  const float offset = motion::enabled(motion::scrolling)
      ? std::clamp(library_scroll.pos, 0.f, float(std::max(0,(int(g_games.size())+cols-1)/cols-rows)))
      : float(target);
  int first() const { return int(offset) * cols; }
  int end() const { return std::min(int(g_games.size()), first() + (rows + 1) * cols); }
  dashboard_box tile(int i) const {
    return {x + (i % cols) * (w + gap), y + (i / cols - offset) * (h + gap), w, h};
  }
  int at(float px, float py) const {
    if (py < y - sc(4) || py >= bottom) return -1;
    for (int i = first(); i < end(); ++i)
      if (tile(i).contains(px,py)) return i;
    return -1;
  }
};

int shelf_tile_at(const shelf_layout& l, float px, float py) {
  const int total = int(g_games.size()), first = l.start(total);
  for (int slot = 0; slot < 4 && first + slot < total; ++slot) {
    auto b = l.tile(slot);
    b.y -= sy(4);
    b.h += sy(4);
    if (b.contains(px,py)) return first + slot;
  }
  return -1;
}

#line 1599 "ui.cpp"
int preview_index = -1;
int title_index() {
  return preview_index >= 0 && preview_index < int(g_games.size()) ? preview_index : g_selected;
}

void draw_preview_caption(float x, float y, float w, float h, const std::wstring& name) {
  draw_section_icon(11, x, y + (h - sc(24)) * .5f, g_br_accent, 24);
  const std::wstring caption = L"Click to select " + name;
  text_out_line(g_f_nav, x + sx(36), y, w - sx(36), h, caption.c_str(), g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
}

// ui_motion_confirm records both pointer and gamepad presses. Keep the
// confirmation local to the active page and skip it when reducing motion.
bool confirmed_here(float x, float y, float w, float h) {
  if (motion::reduced() || ripple_time >= .14f || ripple_time > g_tab_t) return false;
  if (g_controller_active) return true;
  const float px = ripple_x * g_w, py = ripple_y * g_h;
  return px >= x && px < x + w && py >= y && py < y + h;
}

void draw_shelf_action(dashboard_box box, wchar_t key, const wchar_t* label,
                       ID2D1SolidColorBrush* badge, bool primary) {
  if (primary) draw_primary_control(box.x, box.y, box.w, box.h);
  else fill_rrect(box.x, box.y, box.w, box.h, sc(8), g_br_glass2);
  if ((primary || !g_controller_active) && confirmed_here(box.x,box.y,box.w,box.h))
    fill_rrect(box.x,box.y,box.w,box.h,sc(8),g_br_pill_bg);
  if (box.hover())
    stroke_rrect(box.x, box.y, box.w, box.h, sc(8), g_br_white, sc(3));
  if (g_controller_active)
    draw_xbox_btn(box.x + sx(25), box.y + box.h * .5f, sc(12), key, badge, key != L'X');
  const float pad = g_controller_active ? sx(32) : 0;
  text_out_line(g_f_nav, box.x + pad, box.y, box.w - pad, box.h, label,
                primary ? g_br_ink : g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void draw_home_screen() {
  shade_shelf();
  const shelf_layout l;
  const float x = l.margin;
  const int total = static_cast<int>(g_games.size());
  const int shown = title_index();
  const auto* game = shown >= 0 && shown < total ? &g_games[shown] : nullptr;
  const float t = std::min(g_intro_t, g_tab_t);
  {
    anim_scope reveal(t, .0f, .24f, 0, sy(12));
    if (reveal.visible) {
      if (game) {
        if (!draw_game_title(game->key_utf8, x, sy(128), sx(440), sy(156))) {
          const auto* title = game->name.c_str();
          auto* font = measure_text_width(g_f_hero, title) > sx(720) ? g_f_hero_md : g_f_hero;
          text_out_line(font, x, sy(180), sx(760), sy(104), title, g_br_white,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
        }
        if (shown == g_selected && !g_verdict_line.empty() && g_verdict_state != launch_verdict_state::unknown)
          draw_verdict_badge(x, sy(304), sy(36));
        else {
          std::wstring info = game->source_badge;
          if (!game->engine_type.empty()) {
            if (!info.empty()) info += L"   /   ";
            info += game->engine_type;
          }
          text_out_line(g_f_body, x, sy(304), sx(640), sy(36), info.c_str(), g_br_sub,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
        }
        if (shown != g_selected) {
          draw_preview_caption(x, l.play.y, sx(770), l.play.h, game->name);
        } else {
          draw_shelf_action(l.play, L'A', (game->is_external && !game->win32_readable) ? L"Install" : L"Play", g_br_xbox_a, true);
          draw_shelf_action(l.executables, L'X', L"Switch exe", g_br_xbox_x, false);
          draw_shelf_action(l.transfer, L'Y', L"Transfer", g_br_xbox_y, false);
        }
      } else {
        text_out_line(g_f_hero, x, sy(192), l.width, sy(84), L"Welcome to Tiramisu", g_br_white);
        text_out_line(g_f_nav, x, sy(288), l.width, sy(40),
                      L"Transfer a game from your phone or PC, or open Steam to install one.", g_br_sub);
        draw_shelf_action(l.play, L'A', L"Transfer", g_br_xbox_a, true);
      }
    }
  }
  const auto& header = l.library;
  const auto& storage = l.storage;
  motion_heading(x, header.y + sy(6), header.w, sy(36),
                 total ? L"Continue playing" : L"Library");
  if (header.hover())
    fill_rrect(x, header.y + sy(44), sx(total ? 180 : 84), sy(3), sc(1), g_br_accent);
  wchar_t capacity[96]{};
  if (g_upload_total > 0 && g_upload_done < g_upload_total)
    swprintf(capacity, 96, L"Transferring   %d%%", int(100.0 * g_upload_done / g_upload_total));
  else if (g_storage_total_gb > .1)
    swprintf(capacity, 96, L"%.1f GB free", std::max(0., double(g_storage_total_gb - g_storage_used_gb)));
  else
    swprintf(capacity, 96, L"Storage unavailable");
  int count = total;
  if (motion::enabled(motion::count_up)) {
    stat_count.step(float(total), motion::delta, motion::session.current());
    count = std::clamp(int(std::round(stat_count.pos)), 0, total);
  }
  const std::wstring stats = std::to_wstring(count) + (count == 1 ? L" game" : L" games") +
                             L"     /     " + capacity;
  text_out_line(g_f_body, storage.x, storage.y, storage.w, storage.h, stats.c_str(),
                storage.hover() ? g_br_accent : g_br_sub, DWRITE_TEXT_ALIGNMENT_TRAILING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
  const int first = l.start(total);
  if (!total) {
    text_out_line(g_f_h2, x, sy(568), l.width, sy(48), L"No games installed", g_br_white);
    text_out_line(g_f_body, x, sy(616), l.width, sy(32),
                  L"Your library will appear here after the first install.", g_br_sub);
  }
  for (int slot = 0; slot < 4 && first + slot < total; ++slot) {
    const int i = first + slot;
    const auto& game_card = g_games[i];
    auto box = l.tile(slot);
    const bool selected = i == shown, hot = box.hover();
    const float focus = ease_out_quart(g_hero_xfade_t);
    const float lift = motion::reduced() ? 0.f : selected ? sy(4) * focus : hot ? sy(2) : 0.f;
    box.y -= lift;
    const auto [cx,cy,w,h] = box;
    anim_scope reveal(t, .04f + slot * (motion::enabled(motion::stagger) ? .04f : .016f),
                      .22f, 0, sy(16), .98f, cx + w * .5f, cy + h * .5f);
    if (!reveal.visible) continue;
    motion_transform tilt(card_tilt(cx,cy,w,h,selected || hot));
    if (auto* cover = get_cover_bitmap(game_card.key_utf8)) {
      draw_clipped_cover(cover,cx,cy,w,h,sc(10),1,false,selected || hot);
    } else {
      fill_rrect(cx,cy,w,h,sc(10),g_br_glass2);
      text_out_line(g_f_h2,cx + sx(16),cy,w - sx(32),h,game_card.name.c_str(),
                    g_br_white,DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    if (selected && confirmed_here(cx,cy,w,h))
      fill_rrect(cx,cy,w,h,sc(10),g_br_pill_bg);
    card_light(cx,cy,w,h,selected || hot);
    if (selected || hot) {
      stroke_rrect(cx-sc(3),cy-sc(3),w+sc(6),h+sc(6),sc(13),
                   selected ? g_br_accent : g_br_white,sc(3));
      text_out_line(g_f_body,cx,sy(714),w,sy(32),game_card.name.c_str(),
                    g_br_white,DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
    }
  }
  if (!launch_failure_card_on_screen()) {
    if (total) draw_controller_footer({{L'<', L"Browse games"}, {L'L', L"Switch tab"}});
    else draw_controller_footer({{L'L', L"Switch tab"}});
  }
}
// ============================================================================
// SCREEN 2: LIBRARY (2-Pane Inspector + 4-Column Cover Art Grid)
// ============================================================================
void draw_library_screen() {
  const float pad_x = sx(48.0f);
  const float top_y = sy(108.0f);
  const float full_w = g_w - 2.0f * pad_x;
  const float full_h = g_h - top_y - sy(54.0f);
  const float gap = sx(16.0f);

  const float left_w = full_w * 0.25f;
  const float right_x = pad_x + left_w + gap;
  const float right_w = full_w - left_w - gap;

  draw_surface(pad_x, top_y, left_w, full_h, 16);
  text_out_line(g_f_hero_md, pad_x + sx(24), top_y + sy(20), left_w - sx(48),
                sy(52), L"Library", g_br_white);

  // Library View Filter Pills (All Installed/USB vs USB Downloads)
  const wchar_t* filter_labels[] = {L"All games", L"USB drives"};
  for (int i = 0; i < 2; ++i) {
    const float fx = pad_x + sx(18.0f);
    const float fy = top_y + sy(96.0f + i * 46.0f);
    const float fw = left_w - sx(36.0f);
    const bool act = (g_lib_filter == i);
    const bool hov = ptr_in(fx, fy, fw, sy(38.0f));
    if (act) {
      draw_primary_control(fx, fy, fw, sy(38.0f));
    } else if (hov) {
      fill_rrect(fx, fy, fw, sy(38), sc(8), g_br_glass2);
    }
    auto* ink = act ? g_br_ink : g_br_sub;
    draw_section_icon(i ? 13 : 17, fx + sx(14), fy + sy(8), ink);
    text_out_line(g_f_nav, fx + sx(50), fy, fw - sx(114), sy(38),
                  filter_labels[i], ink, DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const auto count = std::to_wstring(i ? g_usb_items.size() : g_games.size());
    text_out_line(g_f_body, fx + fw - sx(72), fy, sx(56), sy(38), count.c_str(), ink,
                  DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  text_out_line(g_f_small, pad_x + sx(30), top_y + sy(190), left_w - sx(52),
                sy(30), L"Add games", g_br_dim);
  constexpr const wchar_t* add_actions[] = {
      L"Scan USB drives", L"Choose a folder", L"Transfer over LAN", L"Open Steam"};
  constexpr int source_icons[] = {8, 14, 15, 0};
  for (int i = 0; i < 4; ++i) {
    const float x = pad_x + sx(18.0f);
    const float y = top_y + sy(226.0f + i * 44.0f);
    const float w = left_w - sx(36.0f);
    const bool hover = ptr_in(x, y, w, sy(36.0f));
    if (hover) fill_rrect(x,y,w,sy(36),sc(8),g_br_glass2);
    text_out_line(g_f_body, x + w - sx(32), y, sx(20), sy(36), L"›", g_br_dim,
                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    draw_section_icon(source_icons[i], x + sx(14), y + sy(7), g_br_sub);
    text_out_line(g_f_body, x + sx(50), y, w - sx(84), sy(36),
                  add_actions[i], g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  text_out(g_f_small, pad_x + sx(24.0f), top_y + sy(412.0f), left_w - sx(48.0f),
           sy(22.0f), L"Connected drives", g_br_dim);
  if (g_usb_volumes.empty()) {
    text_out(g_f_small, pad_x + sx(24.0f), top_y + sy(436.0f), left_w - sx(48.0f),
             sy(72.0f), L"Connect an NTFS or exFAT drive to browse USB games.", g_br_dim);
  } else {
    for (int i = 0; i < 4 && i < (int)g_usb_volumes.size(); ++i) {
      text_out_line(g_f_small, pad_x + sx(24.0f), top_y + sy(438.0f + i * 26.0f),
                    left_w - sx(48.0f), sy(24.0f), g_usb_volumes[i].c_str(), g_br_sub);
    }
  }

  if (g_storage_total_gb > .1) {
    const float x = pad_x + sx(24), w = left_w - sx(48);
    const float y = top_y + full_h - sy(78);
    const float used = std::clamp(float(g_storage_used_gb / g_storage_total_gb), 0.f, 1.f);
    wchar_t space[64];
    swprintf(space, 64, L"%.1f GB free", std::max(0., g_storage_total_gb - g_storage_used_gb));
    text_out_line(g_f_nav, x, y, w * .5f, sy(30), L"Storage", g_br_white);
    text_out_line(g_f_small, x + w * .44f, y, w * .56f, sy(30), space, g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fill_rrect(x,y + sy(42),w,sy(6),sc(3),g_br_pill_bg);
    if (used > 0) fill_rrect(x,y + sy(42),w * used,sy(6),sc(3),g_br_accent);
  }
  const float insp_h = sy(196.0f);
  const float grid_y = top_y + insp_h + gap;
  const float grid_h = full_h - insp_h - gap;

  if (g_lib_filter == 1) {
    // USB & External Drive Downloads Browser
    draw_surface(right_x, top_y, right_w, insp_h, 24.0f);
    text_out_line(g_f_small, right_x + sx(26.0f), top_y + sy(20.0f), right_w - sx(52.0f),
                  sy(22.0f), L"USB & EXTERNAL STORAGE (NTFS · exFAT · FAT32)",
                  g_br_accent, DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    const bool has_usb =
        !g_usb_items.empty() && g_usb_selected >= 0 && g_usb_selected < (int)g_usb_items.size();
    const std::wstring htitle =
        has_usb ? g_usb_items[g_usb_selected].name
                : (g_usb_volumes.empty() ? L"No USB Drive Detected"
                                         : L"USB Ready — Place Games / .zip / .iso on Drive");
    text_out_line(g_f_h2, right_x + sx(26.0f), top_y + sy(46.0f), right_w - sx(52.0f),
                  sy(36.0f), htitle.c_str(), g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    std::wstring hsub;
    if (g_usb_installing) {
      wchar_t pb[128];
      swprintf(pb, 128, L"Installing %d%% · %s", (int)(g_usb_install_pct * 100.0f),
               g_usb_install_label.c_str());
      hsub = pb;
    } else if (has_usb) {
      const auto& ui = g_usb_items[g_usb_selected];
      hsub = ui.drive_badge + L"  ·  " + ui.kind +
             (ui.size_str.empty() ? L"" : (L"  ·  " + ui.size_str)) +
             (ui.installed_internal ? L"  ·  Already Installed on Xbox" : L"  ·  Ready to Download to Xbox SSD");
    } else {
      hsub = L"Supports unpacked game folders, .zip archives, and .iso images on NTFS / exFAT.";
    }
    text_out_line(g_f_mono, right_x + sx(26.0f), top_y + sy(88.0f), right_w - sx(52.0f),
                  sy(24.0f), hsub.c_str(), g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);

    const float by = top_y + insp_h - sy(58.0f);
    if (has_usb) {
      draw_primary_control(right_x + sx(26.0f), by, sx(236.0f), sy(40.0f));
      if (g_controller_active) {
        draw_xbox_btn(right_x + sx(48.0f), by + sy(20.0f), sc(10.0f), L'A',
                      g_br_xbox_a, true);
      }
      const wchar_t* dlab = g_usb_installing ? L"Installing..."
                          : (g_usb_items[g_usb_selected].installed_internal
                                 ? L"Re-Download to Xbox"
                                 : L"⬇  Download to Xbox");
      text_out_line(g_f_small, right_x + sx(g_controller_active ? 64.0f : 26.0f), by,
                    sx(g_controller_active ? 188.0f : 236.0f), sy(40.0f),
                    dlab, g_br_ink, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    fill_rrect(right_x + sx(276.0f), by, sx(176.0f), sy(40.0f), sy(20.0f), g_br_glass2);
    stroke_rrect(right_x + sx(276.0f), by, sx(176.0f), sy(40.0f), sy(20.0f),
                 ptr_in(right_x + sx(276.0f), by, sx(176.0f), sy(40.0f)) ? g_br_white : g_br_border_hi, sc(1.0f));
    text_out_line(g_f_small, right_x + sx(284.0f), by, sx(160.0f), sy(40.0f),
                  L"↻ Rescan Drives", g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    fill_rrect(right_x + sx(466.0f), by, sx(184.0f), sy(40.0f), sy(20.0f), g_br_glass2);
    stroke_rrect(right_x + sx(466.0f), by, sx(184.0f), sy(40.0f), sy(20.0f),
                 ptr_in(right_x + sx(466.0f), by, sx(184.0f), sy(40.0f)) ? g_br_white : g_br_border_hi, sc(1.0f));
    text_out_line(g_f_small, right_x + sx(474.0f), by, sx(168.0f), sy(40.0f),
                  L"Pick USB Folder", g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    if (g_usb_installing) {
      fill_rrect(right_x + sx(26.0f), top_y + sy(118.0f), right_w - sx(52.0f),
                 sy(8.0f), sy(4.0f), g_br_pill_bg);
      fill_rrect(right_x + sx(26.0f), top_y + sy(118.0f),
                 (right_w - sx(52.0f)) * std::clamp(g_usb_install_pct, 0.02f, 1.0f),
                 sy(8.0f), sy(4.0f), g_br_accent);
    }

    draw_surface(right_x, grid_y, right_w, grid_h, 24.0f);
    if (g_usb_items.empty()) {
      text_out_line(g_f_body, right_x + sx(24.0f), grid_y + grid_h * 0.42f,
                    right_w - sx(48.0f), sy(36.0f),
                    L"No USB game folders, .zip archives, or .iso images found yet.",
                    g_br_dim, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
      const float rpad = sx(18.0f);
      const float row_h = sy(56.0f);
      const int max_vis = std::max(1, (int)((grid_h - 2.0f * rpad) / row_h));
      const int start = ((int)g_usb_items.size() > max_vis)
                            ? std::clamp(g_usb_selected - max_vis / 2, 0,
                                         (int)g_usb_items.size() - max_vis)
                            : 0;
      for (int i = start; i < (int)g_usb_items.size() && (i - start) < max_vis; ++i) {
        const float rx = right_x + rpad;
        const float ry = grid_y + rpad + (i - start) * row_h;
        const float rw = right_w - 2.0f * rpad;
        const bool sel = (i == g_usb_selected);
        const bool hov = !sel && ptr_in(rx, ry, rw, row_h - sy(6.0f));
        fill_rrect(rx, ry, rw, row_h - sy(6.0f), sc(14.0f),
                   sel ? g_br_glass2 : (hov ? g_br_glass2 : g_br_pill_bg));
        stroke_rrect(rx, ry, rw, row_h - sy(6.0f), sc(14.0f),
                     sel ? g_br_white : g_br_border, sel ? sc(1.8f) : sc(1.0f));
        const auto& ui = g_usb_items[i];
        text_out_line(g_f_body, rx + sx(16.0f), ry + sy(4.0f), rw * 0.56f, sy(24.0f),
                      ui.name.c_str(), g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        const std::wstring meta = ui.drive_badge + L" · " + ui.kind +
                                  (ui.size_str.empty() ? L"" : (L" · " + ui.size_str));
        text_out_line(g_f_small, rx + sx(16.0f), ry + sy(26.0f), rw * 0.56f, sy(20.0f),
                      meta.c_str(), g_br_dim, DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        const std::wstring badge =
            ui.installed_internal ? L"Installed on Xbox ✓"
                                  : (sel ? L"Download (A) ⬇" : L"Download to Xbox");
        text_out_line(g_f_small, rx + rw - sx(210.0f), ry, sx(194.0f), row_h - sy(6.0f),
                      badge.c_str(),
                      ui.installed_internal ? g_br_accent : g_br_white,
                      DWRITE_TEXT_ALIGNMENT_TRAILING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
    }
    draw_controller_footer({{L'A', L"Download to Xbox"},
                            {L'Y', L"Rescan USB"},
                            {L'B', L"Back to Games"}});
    return;
  }

  // The art sits under the navigation. Keep actions in a stable row as the title changes.
  if (g_selected >= 0 && g_selected < int(g_games.size())) {
    const int shown = title_index();
    const auto& gm = g_games[shown];
    const float tx = right_x + sx(26);
    if (!draw_game_title(gm.key_utf8, tx, top_y, sx(450), sy(78)))
      text_out_line(g_f_hero_md, tx, top_y, right_w - sx(56), sy(80), gm.name.c_str(),
                    g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    std::wstring detail = gm.is_external
        ? (gm.source_badge.empty() ? L"USB drive" : gm.source_badge) : L"Internal SSD";
    if (!gm.engine_type.empty()) detail += L"    /    " + gm.engine_type;
    if (!gm.exe.empty()) detail += L"    /    " + gm.exe;
    const float reserved = shown != g_selected || g_verdict_line.empty() ? 0 : verdict_badge_width(sy(32));
    text_out_line(g_f_small, tx, top_y + sy(88), right_w - sx(72) - reserved,
                  sy(30), detail.c_str(), g_br_sub, DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);

    const float by = top_y + insp_h - sy(58.0f);
    if (shown != g_selected) {
      draw_preview_caption(tx, by, right_w - sx(52), sy(40), gm.name);
    } else {
      draw_primary_control(right_x + sx(26.0f), by, sx(152.0f), sy(40.0f));
      if (g_controller_active) {
        draw_xbox_btn(right_x + sx(50.0f), by + sy(20.0f), sc(10.0f), L'A',
                      g_br_xbox_a, true);
      }
      const wchar_t* play_lbl =
          (!gm.win32_readable && gm.is_external) ? L"Install" : L"Play";
      text_out(g_f_body, right_x + sx(g_controller_active ? 64.0f : 26.0f), by,
               sx(g_controller_active ? 104.0f : 152.0f), sy(40.0f), play_lbl,
               g_br_ink, DWRITE_TEXT_ALIGNMENT_CENTER,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

      fill_rrect(right_x + sx(190.0f), by, sx(168.0f), sy(40.0f), sc(8),
                 g_br_glass2);
      stroke_rrect(right_x + sx(190.0f), by, sx(168.0f), sy(40.0f), sc(8),
                   ptr_in(right_x + sx(190.0f), by, sx(168.0f), sy(40.0f))
                       ? g_br_white : g_br_border_hi, sc(1.0f));
      if (g_controller_active) {
        draw_xbox_btn(right_x + sx(212.0f), by + sy(20.0f), sc(10.0f), L'X',
                      g_br_xbox_x, false);
      }
      text_out(g_f_small, right_x + sx(g_controller_active ? 226.0f : 190.0f), by,
               sx(g_controller_active ? 124.0f : 168.0f), sy(40.0f),
               L"Switch Exe", g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

      // Per-game Input Mode cycle button (auto / controller / kbm / pad2kbm)
      const float inp_x = right_x + sx(370.0f);
      const float inp_w = sx(184.0f);
      fill_rrect(inp_x, by, inp_w, sy(40.0f), sc(8), g_br_glass2);
      stroke_rrect(inp_x, by, inp_w, sy(40.0f), sc(8),
                   ptr_in(inp_x, by, inp_w, sy(40.0f)) ? g_br_white : g_br_border_hi,
                   sc(1.0f));
      std::wstring inp_lbl = L"Input: " + (gm.meta.empty() ? std::wstring(L"auto") : gm.meta);
      text_out_line(g_f_small, inp_x + sx(10.0f), by, inp_w - sx(20.0f), sy(40.0f),
                    inp_lbl.c_str(), g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

      // Two-step safe Uninstall pill OR Download-to-Xbox pill for USB games
      const float del_x = right_x + sx(766.0f);
      const float del_w = sx(184.0f);
      const bool dhov = ptr_in(del_x, by, del_w, sy(40.0f));
      if (gm.is_external) {
        fill_rrect(del_x, by, del_w, sy(40.0f), sc(8), g_br_glass2);
        stroke_rrect(del_x, by, del_w, sy(40.0f), sc(8),
                     dhov ? g_br_white : g_br_accent, sc(1.2f));
        text_out_line(g_f_small, del_x + sx(10.0f), by, del_w - sx(20.0f), sy(40.0f),
                      g_usb_installing ? L"Installing..." : L"Save to Xbox",
                      g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      } else {
        const bool armed = (g_delete_confirm_idx == g_selected);
        fill_rrect(del_x, by, del_w, sy(40.0f), sc(8),
                   armed ? g_br_xbox_b : g_br_glass2);
        stroke_rrect(del_x, by, del_w, sy(40.0f), sc(8),
                     (armed || dhov) ? g_br_white : g_br_border_hi, sc(1.2f));
        text_out_line(g_f_small, del_x + sx(10.0f), by, del_w - sx(20.0f), sy(40.0f),
                      armed ? L"Confirm Delete?" : L"Uninstall",
                      armed ? g_br_white : g_br_sub,
                      DWRITE_TEXT_ALIGNMENT_CENTER,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }

      // Per-game Mod profile / toggle pill
      const float mod_x = right_x + sx(566.0f);
      const float mod_w = sx(188.0f);
      if (mod_x + mod_w <= right_x + right_w - sx(16.0f)) {
        fill_rrect(mod_x, by, mod_w, sy(40.0f), sc(8), g_br_glass2);
        stroke_rrect(mod_x, by, mod_w, sy(40.0f), sc(8),
                     ptr_in(mod_x, by, mod_w, sy(40.0f)) ? g_br_white : g_br_border_hi,
                     sc(1.0f));
        std::wstring mod_lbl = gm.mod_badge.empty() ? L"Mods: default" : gm.mod_badge;
        text_out_line(g_f_small, mod_x + sx(10.0f), by, mod_w - sx(20.0f), sy(40.0f),
                      mod_lbl.c_str(), g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }

      if (!g_verdict_line.empty()) {
        const float badge_h = sy(32);
        const float badge_w = verdict_badge_width(badge_h);
        draw_verdict_badge(right_x + right_w - sx(24) - badge_w, top_y + sy(86), badge_h);
      }
    }
  } else {
    text_out_line(g_f_hero_md, right_x + sx(28), top_y + sy(40), right_w - sx(56),
                  sy(54), L"Add your first game", g_br_white);
    text_out_line(g_f_body, right_x + sx(28), top_y + sy(108), right_w - sx(56),
                  sy(34), L"Connect a USB drive, transfer over LAN or open Steam.", g_br_sub);
  }

  const library_tiles tiles;
  const int first = tiles.first();
  g_ctx->PushAxisAlignedClip(
      {tiles.x - sc(4), tiles.y - sc(4), right_x + right_w - tiles.pad + sc(4), tiles.bottom},
      D2D1_ANTIALIAS_MODE_ALIASED);
  for (int i = first; i < tiles.end(); ++i) {
    const auto [cx,cy,cw,ch] = tiles.tile(i);
    const bool sel = i == title_index();
    const bool hov = !sel && ptr_in(cx, cy, cw, ch);
    const float rad = sc(10.0f);

    const int vis_idx = i - first;
    anim_scope lc_a(g_tab_t, 0.06f + vis_idx * (motion::enabled(motion::stagger) ? .025f : .009f),
                    0.22f, 0.0f, sy(28.0f), 0.93f, cx + cw * 0.5f, cy + ch * 0.5f);
    if (!lc_a.visible) continue;
    motion_transform artTilt(card_tilt(cx, cy, cw, ch, sel || hov));

    fill_rrect(cx,cy,cw,ch,rad,g_br_glass2);
    ID2D1Bitmap* cover = get_cover_bitmap(g_games[i].key_utf8);
    if (cover)
      draw_clipped_cover(cover, cx, cy, cw, ch, rad, 1.0f, hov, sel || hov);
    if (!cover || hov)
      text_out_line(g_f_small, cx + sx(12.0f), cy + ch - sy(30.0f), cw - sx(24.0f),
                  sy(24.0f), g_games[i].name.c_str(), g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    card_light(cx, cy, cw, ch, sel || hov);
    if (sel || hov)
      stroke_rrect(cx,cy,cw,ch,rad,sel ? g_br_accent : g_br_white,sc(3));
    if (sel && confirmed_here(cx,cy,cw,ch))
      fill_rrect(cx,cy,cw,ch,rad,g_br_pill_bg);
  }

  g_ctx->PopAxisAlignedClip();
  if (!launch_failure_card_on_screen()) {
    draw_controller_footer({{L'A', L"Play"},
                            {L'X', L"Switch Exe"},
                            {L'Y', L"Rescan"},
                            {L'V', L"Mods"},
                            {L'B', L"Home"}});
  }
}

#line 3236 "ui.cpp"
constexpr int settings_window = 7;
float settings_pitch(int count) {
  return sy(count > settings_window ? 60 : count == 7 ? 70 : count > 5 ? 80 : 94);
}

void draw_setting_meter(int id, const wchar_t* value, float left, float y, float width) {
  int low = 0, high = 100;
  switch (id) {
    case 1: case 2: low = 1; break;
    case 14: low = 1024; high = 8192; break;
    case 15: high = 50; break;
    case 16: low = 10; high = 50; break;
    case 18: low = 50; high = 200; break;
    case 24: low = 50; break;
    case 32: break;
    case 36: low = 1; high = 50; break;
    default: return;
  }
  const float pct = std::clamp((float(std::wcstol(value, nullptr, 10)) - low) / (high - low),0.f,1.f);
  fill_rrect(left, y - sy(3), width, sy(6), sc(3), g_br_border);
  if (pct > 0) fill_rrect(left, y - sy(3), width * pct, sy(6), sc(3), g_br_accent);
  fill_rrect(left + width * pct - sc(7), y - sc(7), sc(14), sc(14), sc(7), g_br_white);
}

void draw_settings_screen() {
  if (motion::session.editing) {
    draw_motion_panel();
    return;
  }
  const float pad_x = sx(48.0f);
  const float top_y = sy(108.0f);
  const float full_w = g_w - 2.0f * pad_x;
  const float full_h = g_h - top_y - sy(54.0f);
  const float gap = sx(16.0f);

  const float left_w = full_w * 0.25f;
  const float right_x = pad_x + left_w + gap;
  const float right_w = full_w - left_w - gap;

  const int vis_rows = settings_window;
  g_set_nav.set_visible_rows(vis_rows);
  const int section = selected_settings_section();
  const bool sidebar_focused = g_set_nav.in_sidebar();
  const int sb_idx = g_set_nav.sidebar_index();

  // ---- Left Category Rail (Zone 0) ----
  draw_surface(pad_x, top_y, left_w, full_h, 16);
  text_out_line(g_f_hero_md, pad_x + sx(24), top_y + sy(20), left_w - sx(48),
                sy(52), L"Settings", g_br_white);

  for (int i = 0; i < k_settings_section_count; ++i) {
    const float x = pad_x + sx(16.0f);
    const float y = top_y + sy(92.0f + 58.0f * i);
    const float w = left_w - sx(32.0f);
    const float h = sy(50.0f);
    const bool is_active_sec = (i == section);
    const bool is_focused_sb = sidebar_focused && (i == sb_idx);
    const bool hov = !is_focused_sb && ptr_in(x, y, w, h);

    if (is_focused_sb) {
      if (g_br_focus_glow) {
        stroke_rrect(x - sc(2.0f), y - sc(2.0f), w + sc(4.0f), h + sc(4.0f),
                     sc(14.0f), g_br_focus_glow, sc(3.5f));
      }
      draw_primary_control(x, y, w, h);
    } else if (is_active_sec) {
      fill_rrect(x, y, w, h, sc(12.0f), g_br_glass2);
      stroke_rrect(x, y, w, h, sc(12.0f), g_br_accent, sc(1.3f));
      fill_rrect(x + sc(4.0f), y + sy(8.0f), sc(4.0f), h - sy(16.0f), sc(2.0f), g_br_accent);
    } else if (hov) {
      fill_rrect(x, y, w, h, sc(8), g_br_glass2);
    }
    draw_section_icon(i, x + sx(15), y + sy(13), is_focused_sb ? g_br_ink : g_br_sub, 24);
    text_out_line(g_f_nav, x + sx(54), y, w - sx(68), h,
                  k_settings_section_defs[i].title,
                  is_focused_sb ? g_br_ink : (is_active_sec ? g_br_white : g_br_sub),
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

  }

  // Focusable Reset Defaults button at bottom of sidebar (index 7)
  const float rbtn_x = pad_x + sx(16.0f);
  const float rbtn_y = top_y + full_h - sy(92.0f);
  const float rbtn_w = left_w - sx(32.0f);
  const float rbtn_h = sy(40.0f);
  const bool reset_focused = g_set_nav.on_reset_button();
  const bool rhov = !reset_focused && ptr_in(rbtn_x, rbtn_y, rbtn_w, rbtn_h);
  if (reset_focused) {
    if (g_br_focus_glow) {
      stroke_rrect(rbtn_x - sc(2.0f), rbtn_y - sc(2.0f), rbtn_w + sc(4.0f),
                   rbtn_h + sc(4.0f), sc(14.0f), g_br_focus_glow, sc(3.5f));
    }
    draw_primary_control(rbtn_x, rbtn_y, rbtn_w, rbtn_h);
    stroke_rrect(rbtn_x, rbtn_y, rbtn_w, rbtn_h, sc(12.0f), g_br_white, sc(1.8f));
  } else {
    fill_rrect(rbtn_x, rbtn_y, rbtn_w, rbtn_h, sc(12.0f), g_br_glass2);
    stroke_rrect(rbtn_x, rbtn_y, rbtn_w, rbtn_h, sc(12.0f),
                 rhov ? g_br_white : g_br_border_hi, sc(1.0f));
  }
  if (g_controller_active) {
    draw_xbox_btn(rbtn_x + sx(22.0f), rbtn_y + rbtn_h * 0.5f, sc(9.5f), L'Y',
                  g_br_xbox_y, true);
  }
  text_out_line(g_f_small, rbtn_x + sx(g_controller_active ? 36.0f : 12.0f), rbtn_y,
                rbtn_w - sx(g_controller_active ? 48.0f : 24.0f), rbtn_h,
                L"Reset Defaults", reset_focused ? g_br_ink : g_br_white,
                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

  text_out_line(g_f_small, pad_x + sx(20.0f), top_y + full_h - sy(40.0f),
                left_w - sx(40.0f), sy(24.0f),
                L"Changes save automatically", g_br_dim,
                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

  // ---- Right Settings Rows Panel (Zone 1) ----
  if (g_set_rows.empty()) {
    text_out(g_f_body, right_x + sx(26.0f), top_y + sy(26.0f),
             right_w - sx(52.0f), sy(40.0f), L"Loading settings...", g_br_dim);
    return;
  }

  const auto& group = k_settings_section_defs[section];
  const float cx = right_x + right_w - sx(120), cy = top_y + sy(68);
  draw_surface(right_x, top_y, right_w, sy(136), 16);
  g_ctx->PushAxisAlignedClip(D2D1::RectF(right_x,top_y,right_x + right_w - sx(16),top_y + sy(136)),
                             D2D1_ANTIALIAS_MODE_ALIASED);
  for (int i = 0; i < 6; ++i) {
    const float radius = sc(68 + 22 * i);
    g_ctx->DrawEllipse(D2D1::Ellipse({cx,cy},radius,radius),g_br_pill_bg,sc(1.5f));
  }
  // Show the actual installed title and crop as the player changes the preference.
  const int art_mode = section == 2 ? trt_settings_title_background() : 0;
  ID2D1Bitmap* sample = nullptr;
  if (art_mode && g_selected >= 0 && g_selected < int(g_games.size())) {
    const auto& key = g_games[g_selected].key_utf8;
    sample = get_hero_bitmap(key);
    if (!sample) sample = get_cover_bitmap(key);
  }
  if (sample) {
    const float w = sx(176), h = sy(99), x = cx - w * .5f, y = cy - h * .5f;
    fill_rrect(x,y,w,h,sc(8),g_br_ink);
    draw_clipped_cover(sample,x,y,w,art_mode == 1 ? h * .68f : h,sc(8),1.f);
    stroke_rrect(x,y,w,h,sc(8),g_br_border_hi,sc(1.5f));
  } else {
    draw_section_icon(section, cx - sc(46), cy - sc(46), g_br_accent, 92);
  }
  g_ctx->PopAxisAlignedClip();
  text_out_line(g_f_hero_md, right_x + sx(30), top_y + sy(23), right_w - sx(350),
                sy(50), group.title, g_br_white);
  text_out(g_f_body, right_x + sx(30), top_y + sy(75), right_w - sx(322),
           sy(54), reset_focused ? L"Press A to restore the recommended Xbox defaults." :
           group.description, reset_focused ? g_br_accent : g_br_sub);
  const float list_top = top_y + sy(154);
  const float help_h = sy(64);
  const float help_y = top_y + full_h - help_h;
  const float row_h = settings_pitch(group.row_count);
  const float list_h = std::min(group.row_count, vis_rows) * row_h;
  const bool has_scroll = group.row_count > vis_rows;
  const float sb_reserve = has_scroll ? sx(16.0f) : 0.0f;

  g_ctx->PushAxisAlignedClip(
      D2D1::RectF(right_x - sc(4), list_top - sy(4),
                  right_x + right_w + sc(4), list_top + list_h + sy(4)),
      D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

  const int scroll_off = g_set_nav.scroll_offset();
  const int end_slot = std::min(group.row_count, scroll_off + vis_rows);
  for (int slot = scroll_off; slot < end_slot; ++slot) {
    const int i = group.rows[slot];
    if (i < 0 || i >= static_cast<int>(g_set_rows.size())) continue;
    const float ry = list_top + (slot - scroll_off) * row_h;
    const float rx = right_x, rw = right_w - sb_reserve;
    const float rh = row_h - sy(8);
    const bool sel = !sidebar_focused && i == g_set_selected;
    const bool hov = ptr_in(rx, ry, rw, rh);
    fill_rrect(rx,ry,rw,rh,sc(10),sel || hov ? g_br_glass2 : g_br_glass);
    if (sel) stroke_rrect(rx,ry,rw,rh,sc(10),g_br_accent,sc(3));
    if (sel && confirmed_here(rx,ry,rw,rh))
      fill_rrect(rx,ry,rw,rh,sc(10),g_br_pill_bg);
    const float label_w = rw - sx(g_set_rows[i].is_int ? 350 : 264);
    const bool compact = group.row_count == settings_window;
    text_out_line(g_f_nav,rx + sx(26),has_scroll ? ry : ry + sy(compact ? 5 : 9),label_w,
                  has_scroll ? rh : sy(27),g_set_rows[i].label,g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!has_scroll && i < int(std::size(k_setting_help)))
      text_out(g_f_small,rx + sx(26),ry + sy(compact ? 31 : 36),label_w,rh - sy(compact ? 33 : 38),
               k_setting_help[i],g_br_dim);
    if (g_set_rows[i].is_int)
      draw_setting_meter(i,g_set_rows[i].value,rx + rw - sx(298),ry + rh * .5f,sx(176));
    const float val_w = sx(g_set_rows[i].is_int ? 98 : 220);
    const float val_h = sy(32.0f);
    const float vx = rx + rw - val_w - sx(22.0f);
    const float vy = ry + (rh - val_h) * 0.5f;
    std::wstring disp_val = g_set_rows[i].value;
    if (disp_val == L"Native (0x0)") disp_val = L"Native";
    if (disp_val == L"auto") disp_val = L"Auto";
    if (g_set_rows[i].is_bool) {
      const bool on = (wcscmp(g_set_rows[i].value, L"1") == 0 ||
                       wcscmp(g_set_rows[i].value, L"ON") == 0);
      disp_val = on ? L"ON" : L"OFF";
    }
    const bool is_on = (disp_val == L"ON");
    const bool is_action = (!g_set_rows[i].is_bool && !g_set_rows[i].is_choice && !g_set_rows[i].is_int);
    if (i == 26 || i == k_feedback_setting_row) {
      disp_val = L"Open  ›";
    } else if (sel && (g_set_rows[i].is_int || g_set_rows[i].is_choice)) {
      disp_val = L"‹  " + disp_val + L"  ›";
    } else if (is_action) {
      disp_val = disp_val + L"  ›";
    }
    if (g_set_rows[i].is_bool) {
      const float track = sx(52);
      const float edge = vx + val_w;
      fill_rrect(edge-track,vy,track,val_h,val_h*.5f,is_on ? g_br_accent : g_br_pill_bg);
      fill_rrect(edge-(is_on ? sx(28) : sx(48)),vy+sy(4),sc(24),sc(24),sc(12),
                 is_on ? g_br_ink : g_br_white);
      text_out_line(g_f_small,vx,vy,val_w-track-sx(12),val_h,is_on ? L"On" : L"Off",
                    g_br_sub,DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      text_out_line(g_f_body,vx,vy,val_w,val_h,disp_val.c_str(),sel ? g_br_accent : g_br_sub,
                    DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }
  g_ctx->PopAxisAlignedClip();

  // Slim scrollbar indicator when section scrolls
  if (has_scroll) {
    const float sb_x = right_x + right_w - sx(5.0f);
    const float sb_w = sx(5.0f);
    fill_rrect(sb_x, list_top, sb_w, list_h, sb_w * 0.5f, g_br_pill_bg);
    const float frac = static_cast<float>(vis_rows) / static_cast<float>(group.row_count);
    const float thumb_h = std::max(sy(28.0f), list_h * frac);
    const float max_off = static_cast<float>(std::max(1, group.row_count - vis_rows));
    const float thumb_y = list_top + (list_h - thumb_h) * (static_cast<float>(scroll_off) / max_off);
    fill_rrect(sb_x, thumb_y, sb_w, thumb_h, sb_w * 0.5f, g_br_accent);
  }

  if (has_scroll) {
    draw_surface(right_x,help_y,right_w,help_h,10);
    if (g_set_selected >= 0 && g_set_selected < int(std::size(k_setting_help)))
      text_out(g_f_small,right_x + sx(22),help_y,right_w - sx(182),help_h,
               k_setting_help[g_set_selected],g_br_sub,DWRITE_TEXT_ALIGNMENT_LEADING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    wchar_t pg[48];
    swprintf(pg,48,L"%d–%d of %d",scroll_off + 1,end_slot,group.row_count);
    text_out_line(g_f_small,right_x + right_w - sx(142),help_y,sx(120),help_h,pg,g_br_accent,
                  DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  if (sidebar_focused) {
    draw_controller_footer({{L'A', reset_focused ? L"Reset All" : L"Edit Section"},
                            {L'<', L"Enter Rows"},
                            {L'Y', L"Reset Defaults"},
                            {L'B', L"Home"}});
  } else {
    const bool is_adj = (g_set_selected >= 0 &&
                         g_set_selected < static_cast<int>(g_set_rows.size()) &&
                         (g_set_rows[g_set_selected].is_choice || g_set_rows[g_set_selected].is_int));
    draw_controller_footer({{L'A', (g_set_selected == k_feedback_setting_row || g_set_selected == 26)
                                       ? L"Open"
                                       : L"Toggle / Step"},
                            {L'<', is_adj ? L"Adjust Value" : L"Categories"},
                            {L'T', L"Prev / Next Section"},
                            {L'B', L"Categories"}});
  }
}
