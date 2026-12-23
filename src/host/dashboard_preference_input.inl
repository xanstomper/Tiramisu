// Pointer actions use the same layout and row identifiers as controller focus.
ui_click hit_preferences(int x,int y) {
  const preference_layout layout;
  g_set_nav.set_visible_rows(settings_window);
  if (g_set_nav.in_sidebar()) {
    for (int i=0;i<k_settings_sidebar_item_count;++i) {
      if (!layout.category(i).contains(float(x),float(y))) continue;
      if (i==k_settings_reset_sidebar_idx) return {ui_click_type::reset_settings,0};
      g_set_nav.select_section(i,true);
      return {ui_click_type::select_settings_section,g_set_nav.selected_row_id()};
    }
    return {ui_click_type::none,0};
  }
  if (layout.back().contains(float(x),float(y))) {
    g_set_nav.back();
    return {ui_click_type::select_settings_section,g_set_nav.selected_row_id()};
  }
  const auto& group = k_settings_section_defs[g_set_nav.active_section()];
  if (layout.appearance) {
    for (int i=0;i<int(appearance_pages.size());++i) {
      if (!layout.art.tab(i).contains(float(x),float(y))) continue;
      g_set_nav.open_appearance_page(i);
      return {ui_click_type::select_settings_section,g_set_nav.selected_row_id()};
    }
    if (!layout.art.page) {
      for (int i=0;i<trt_theme_count();++i) {
        if (!layout.art.swatch(i).contains(float(x),float(y))) continue;
        g_set_nav.sync_to_row_id(22,true);
        return {ui_click_type::choose_theme,22,i};
      }
    }
  }
  const int first = layout.first_slot();
  for (int slot=first;slot<layout.end_slot();++slot) {
    const auto b = layout.row(slot-first);
    const int id = group.rows[slot];
    if (!b.contains(float(x),float(y)) || id<0 || id>=int(g_set_rows.size())) continue;
    g_set_nav.sync_to_row_id(id,true);
    const auto& row = g_set_rows[id];
    if (id==22 && y>b.y+sy(68)) return {ui_click_type::select_settings_section,id};
    if ((row.is_choice || row.is_int) && !row.is_bool && id!=26 && id!=k_feedback_setting_row) {
      const float track = layout.track_start(b);
      if (row.is_int && x>=track-sc(6) && x<=track+layout.track_width()+sc(6))
        return {ui_click_type::set_slider,id,slider_range(id).value_at((x-track)/layout.track_width())};
      if (x>=b.x+b.w-sx(244) && x<(row.is_int ? track : b.x+b.w-sx(193)))
        return {ui_click_type::setting_less,id};
      if (x>=b.x+b.w-sx(58)) return {ui_click_type::setting_more,id};
    }
    return {ui_click_type::select_setting,id};
  }
  return {ui_click_type::none,0};
}
