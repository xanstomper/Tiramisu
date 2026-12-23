#include "dashboard_appearance.inl"

// One layout for pointer, controller and the TV-safe 1440 x 810 canvas.
struct preference_layout {
  const bool appearance = g_set_nav.active_section()==appearance_section;
  const appearance_layout art{appearance_page_at(g_set_nav.row_slot())};
  int first_slot() const {
    return appearance ? appearance_pages[art.page].first : g_set_nav.scroll_offset();
  }
  int end_slot() const {
    return appearance ? appearance_pages[art.page].end :
        std::min(k_settings_section_defs[g_set_nav.active_section()].row_count,first_slot()+settings_window);
  }
  dashboard_box category(int i) const {
    // Match the controller footer and both shoulder buttons on every theme.
    static_assert(k_settings_sidebar_item_count==2*game_columns);
    const float gutter=sx(48), gap=sx(20);
    const float width=(g_w-2*gutter-(game_columns-1)*gap)/game_columns;
    return {gutter+(width+gap)*(i%game_columns),sy(194+262*(i/game_columns)),width,sy(242)};
  }
  dashboard_box back() const {
    return {sx(60),sy(113),sx(164),sy(58)};
  }
  dashboard_box row(int slot) const {
    if (appearance) return art.row(slot);
    return {sx(66),sy(198 + slot*76),setting_list_width(),sy(72)};
  }
  float track_start(dashboard_box b) const { return b.x+b.w-sx(207); }
  float track_width() const { return sx(97); }
  float edge() const { return setting_preview_x(); }
  float width() const { return setting_preview_width(); }
};

#include "dashboard_settings_hub.inl"

void draw_preference_preview(int section, int id) {
  const preference_layout layout;
  const float x = layout.edge(), w = layout.width(), y = sy(196), h = sy(204);
  const float cx=x+w*.5f, cy=y+h*.5f;
  fill_rrect(x-sx(16),y-sy(15),w+sx(32),sy(542),sc(12),g_br_glass);

  const bool art = section==1 && g_selected>=0 && g_selected<int(g_games.size());
  auto* picture = art ? get_hero_bitmap(g_games[g_selected].key_utf8) : nullptr;
  if (picture) {
    draw_clipped_cover(picture,x,y,w,h,sc(10),1,true);
    stroke_rrect(x,y,w,h,sc(10),g_br_border_hi,sc(1));
  } else if (section == 3) {
    const float level=std::wcscmp(g_set_rows[45].value,L"Silent")==0 ? 0.f : style.menu_volume*.01f;
    for (int i=0;i<41;++i) {
      const float t = i / 40.f;
      const float amp = level*std::sin(t*3.14159f)*(.32f+.68f*std::abs(std::sin(i*2.44f)));
      const float length = sy(4+amp*126);
      fill_rrect(x+w*(.075f+i*.021f),cy-length*.5f,sx(4),length,sc(2),i<41*level ? g_br_accent:g_br_dim);
    }
  } else {
    draw_section_icon(section,cx-sc(51),cy-sc(51),g_br_accent,102);
  }
  if (id<0 || id>=int(g_set_rows.size())) return;
  fill_rrect(x,sy(407),w,sc(1),0,g_br_border_hi);
  text_out(g_f_h2,x,sy(432),w,sy(70),g_set_rows[id].label,g_br_white);
  text_out(g_f_body,x,sy(502),w,sy(140),k_setting_help[id],g_br_sub);
  if (id==48) text_out(g_f_small,x,sy(660),w,sy(52),L"Applies after restart",g_br_accent);
  if (id==4) text_out(g_f_small,x,sy(660),w,sy(52),L"Read only",g_br_accent);
  if (id==43 && g_set_rows[3].value[0]==L'0')
    text_out(g_f_small,x,sy(660),w,sy(52),L"Turn on Controller vibration to use this.",g_br_accent);
}

int draw_preference_rows(const preference_layout& layout,const settings_section_def& group) {
  const int first=layout.first_slot(), end=layout.end_slot();
  int preview = g_set_selected;
  for (int slot=first;slot<end;++slot) {
    const int id=group.rows[slot];
    const auto& r=g_set_rows[id];
    auto b=layout.row(slot-first);
    const bool sel=id==g_set_selected;
    const bool hover=b.hover();
    const bool lit=sel || hover;
    if (hover) preview=id;
    const bool inverse=lit && id!=22;
    auto* ink=inverse?g_br_ink:g_br_white;
    fill_rrect(b.x,b.y,b.w,b.h,sc(6),inverse?g_br_accent:lit?g_br_glass2:g_br_glass);
    if (lit && id==22)
      stroke_rrect(b.x,b.y,b.w,b.h,sc(6),g_br_accent,sc(3));
    if (id==22) {
      draw_theme_choices(layout.art);
      b.h=sy(68);
    }
    const float edge=b.x+b.w-sx(18), middle=b.y+b.h*.5f;
    const float value_w=sx(r.is_bool ? 88 : r.is_int ? 218 : 210);
    text_out_line(g_f_h2,b.x+sx(26),b.y,b.w-sx(54)-value_w,b.h,preference_label(id),ink,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (r.is_bool) {
      const bool on=r.value[0]==L'1' || std::wcscmp(r.value,L"ON")==0;
      const float tw=sc(50),th=sc(27);
      fill_rrect(edge-tw,middle-th*.5f,tw,th,th*.5f,inverse?g_br_ink:on?g_br_accent:g_br_border_hi);
      fill_rrect(edge-(on?sc(24):sc(47)),middle-sc(10.5f),sc(21),sc(21),sc(11),inverse?g_br_accent:on?g_br_ink:g_br_white);
    } else {
      const bool open = id==26 || id==k_feedback_setting_row;
      const wchar_t* value = r.value;
      wchar_t fps[32]{};
      if (!std::wcscmp(value,L"Native (0x0)")) value=L"Native";
      if (!std::wcscmp(value,L"auto")) value=L"Auto";
      if (id==13) {
        swprintf(fps,32,L"%ls fps",r.value);
        value = r.value[0]==L'0' ? L"Uncapped" : fps;
      }
      if (open) value=L"Open   ›";
      if (r.is_int) {
        const auto color=g_br_accent->GetColor();
        if (inverse) g_br_accent->SetColor(g_br_ink->GetColor());
        draw_setting_meter(id,r.value,layout.track_start(b),middle,layout.track_width());
        if (inverse) g_br_accent->SetColor(color);
      }
      if (lit && !open && (r.is_choice || r.is_int)) {
        text_out_line(g_f_h2,edge-value_w,b.y,sx(18),b.h,L"‹",inverse?ink:g_br_accent,
                      DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        text_out_line(g_f_h2,edge-sx(18),b.y,sx(18),b.h,L"›",inverse?ink:g_br_accent,
                      DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
      text_out_line(g_f_body,edge-value_w+sx(18),b.y,value_w-sx(38),b.h,value,
                    inverse?ink:lit?g_br_accent:g_br_sub,DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }
  return preview;
}

void draw_settings_screen() {
  if (motion::session.editing) { draw_motion_panel(); return; }
  const preference_layout layout;
  g_set_nav.set_visible_rows(settings_window);
  const int section = selected_settings_section();
  const auto& group = k_settings_section_defs[section];
  if (g_set_nav.in_sidebar()) { draw_settings_hub(layout); return; }
  const int first = layout.first_slot(), end = layout.end_slot();
  const float x = layout.row(0).x;
  const float width = layout.row(0).w;
  const auto back=layout.back();
  if (back.hover()) fill_rrect(back.x,back.y,back.w,back.h,sc(6),g_br_glass2);
  text_out_line(g_f_h2,back.x,back.y,back.w,back.h,L"‹  Settings",g_br_sub,
                DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  if (int(g_set_rows.size()) < k_settings_total_rows) return;
  static int last_section=-1;
  static float reveal=0;
  if (last_section!=section) { reveal=0; last_section=section; }
  reveal=std::min(.24f,reveal+motion::delta);
  anim_scope slide(reveal,0,.18f,sx(12),0);
  if (!slide.visible) return;
  text_out_line(g_f_hero_md,sx(248),sy(103),sx(410),sy(78),group.title,g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  if(layout.appearance) draw_appearance_tabs(layout.art);


  if (!layout.appearance && group.row_count>settings_window) {
    const auto range=std::to_wstring(first+1)+L"–"+std::to_wstring(end)+L" of "+std::to_wstring(group.row_count);
    text_out_line(g_f_small,x+width-sx(128),sy(114),sx(112),sy(56),range.c_str(),g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const float track=sy(76*settings_window-8), unit=track/group.row_count;
    fill_rrect(x+width+sx(9),sy(198),sc(3),track,sc(1),g_br_pill_bg);
    fill_rrect(x+width+sx(9),sy(198)+first*unit,sc(3),settings_window*unit,sc(1),g_br_accent);
  }
  // Only move the short list. Keep the heading and preview anchored when
  // crossing a page boundary, including during rapid D-pad repeat.
  static int previous_page=-1;
  static float page_age=1.f, direction=0;
  const int page=layout.appearance ? layout.art.page : -1;
  if (previous_page!=page) {
    page_age=(page<0 || previous_page<0) ? 1.f : 0.f;
    direction=page>previous_page ? 1.f : -1.f;
    previous_page=page;
  }
  page_age=std::min(1.f,page_age+motion::delta);
  int preview=-1;
  if (page_age<.115f && !motion::reduced()) {
    const float dx=sx(15)*direction*(1-ease_out_quart(page_age/.115f));
    motion_transform advance(D2D1::Matrix3x2F::Translation(dx,0));
    preview=draw_preference_rows(layout,group);
  } else preview=draw_preference_rows(layout,group);
  if (layout.appearance) draw_appearance_preview(layout.art.page,preview);
  else draw_preference_preview(section,preview);
  if (g_controller_active) {
    const auto& r=g_set_rows[g_set_nav.selected_row_id()];
    const wchar_t* action=r.is_bool ? L"Toggle" :
                           g_set_selected==26 || g_set_selected==k_feedback_setting_row ? L"Open" : L"Change";
    if (layout.appearance) {
      if (r.is_int || (r.is_choice && g_set_selected!=26))
        draw_controller_footer({{L'<',L"Adjust"},{L'X',L"Next group"},{L'B',L"Back"}});
      else draw_controller_footer({{L'A',action},{L'X',L"Next group"},{L'B',L"Back"}});
    } else if (r.is_int || r.is_choice)
      draw_controller_footer({{L'<',L"Adjust"},{L'T',L"Change section"},{L'B',L"Back"}});
    else if (g_set_selected==4)
      draw_controller_footer({{L'T',L"Change section"},{L'B',L"Back"}});
    else draw_controller_footer({{L'A',action},{L'T',L"Change section"},{L'B',L"Back"}});
  }
}
