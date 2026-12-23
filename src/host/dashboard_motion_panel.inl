// Drawing and hit testing share the same design-space geometry.
constexpr float panel_x = 844, panel_y = 116, panel_w = 550, tab_y = 199, row_y = 259, row_h = 48;
void draw_motion_panel() {
  auto& ed = motion::editor;
  // A live view of the actual Home cards occupies the left side of the preview.
  {
    motion_transform xf(D2D1::Matrix3x2F::Scale(.53f, .53f) *
                        D2D1::Matrix3x2F::Translation(sx(32), sy(176)));
    draw_home_backdrop(g_selected, style.titles);
    draw_home_screen();
  }
  if (ed.tab == 0) {
    int start = motion::gallery_start(motion::session.draft.effect);
    for (int i = 0; i < 5; i++) {
      const float x = 40 + i * 157;
      stroke_rrect(sx(x), sy(626), sx(145), sy(100), sc(3),
                   start + i == motion::session.draft.effect ? g_br_accent : g_br_border, sc(1.6f));
      text_out_line(g_f_small, sx(x), sy(731), sx(145), sy(27), motion::backgrounds[start + i],
                    g_br_sub, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }
  draw_surface(sx(panel_x), sy(panel_y), sx(panel_w), sy(630), 22);
  text_out(g_f_h2, sx(panel_x + 25), sy(139), sx(450), sy(48), L"Animations", g_br_white);
  for (int i = 0; i < 5; i++) {
    float x = panel_x + 15 + i * 104;
    if (ed.tab == i)
      draw_primary_control(sx(x), sy(tab_y), sx(102), sy(38));
    text_out_line(g_f_small, sx(x), sy(tab_y), sx(102), sy(38), ed.tabs[i],
                  ed.tab == i ? g_br_ink : g_br_sub, DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  auto rows = ed.rows();
  int first = ed.first();
  for (int j = 0; j < 7 && j + first < int(rows.size()); j++) {
    int i = first + j;
    float y = row_y + j * row_h;
    auto r = rows[i];
    if (i == ed.cursor)
      fill_rrect(sx(panel_x + 18), sy(y), sx(panel_w - 36), sy(43), sc(11), g_br_glass2);
    text_out_line(g_f_body, sx(panel_x + 36), sy(y), sx(300), sy(43), r.label, g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    auto val = ed.value(r);
    text_out_line(g_f_small, sx(panel_x + 325), sy(y), sx(180), sy(43), val.c_str(),
                  i == ed.cursor ? g_br_accent : g_br_dim, DWRITE_TEXT_ALIGNMENT_TRAILING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  for (int j = 0; j < 2; j++) {
    float x = panel_x + 22 + j * 250;
    if (j == 0)
      draw_primary_control(sx(x), sy(636), sx(238), sy(42));
    else
      fill_rrect(sx(x), sy(636), sx(238), sy(42), sc(21), g_br_glass2);
    text_out_line(g_f_nav, sx(x), sy(636), sx(238), sy(42), j ? L"Cancel" : L"Apply",
                  j ? g_br_white : g_br_ink, DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  text_out_line(
      g_f_small, sx(panel_x + 24), sy(694), sx(panel_w - 48), sy(32),
      ed.message.empty() ? L"X   Tabs      ← →   Adjust      B / Esc   Cancel" : ed.message.c_str(),
      g_br_dim);
}
