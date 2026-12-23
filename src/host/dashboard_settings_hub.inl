// Each tile summarizes the persisted values already bound to the TV dashboard.
void settings_summary(int section,wchar_t (&out)[96]) {
  out[0]=0;
  if (int(g_set_rows.size())<k_settings_total_rows) return;
  auto value=[](int row) { return g_set_rows[row].value; };
  auto on=[&](int row) { return value(row)[0]==L'1'; };
  switch(section) {
    case 0: swprintf(out,96,L"%ls%% deadzone  ·  %ls",value(15),on(3)?L"Rumble on":L"Rumble off"); break;
    case 1:
      if (value(13)[0]==L'0') swprintf(out,96,L"Uncapped  ·  %ls%% scale",value(18));
      else swprintf(out,96,L"%ls fps  ·  %ls%% scale",value(13),value(18));
      break;
    case 2: swprintf(out,96,L"%ls  ·  %ls",value(22),on(25)?L"Animated":L"Still"); break;
    case 3: swprintf(out,96,L"%ls  ·  %ls ms buffer",value(45),value(16)); break;
    case 4: swprintf(out,96,L"%ls  ·  %ls",on(56)?L"24-hour":L"12-hour",on(47)?L"Mods on":L"Mods off"); break;
    case 5: swprintf(out,96,L"%ls MB memory budget",value(14)); break;
    case 6: swprintf(out,96,L"Crash reports %ls",on(21)?L"on":L"off"); break;
    case 7: swprintf(out,96,L"Preferences only"); break;
  }
}

void draw_settings_hub(const preference_layout& layout) {
  static constexpr const wchar_t* labels[]={
    L"Input",L"Display",L"Appearance",L"Audio",
    L"Console",L"Compatibility",L"Help & feedback",L"Restore defaults"
  };
  static_assert(std::size(labels)==k_settings_sidebar_item_count);
  int focus=g_set_nav.sidebar_index();
  for (int i=0;i<k_settings_sidebar_item_count;++i)
    if (layout.category(i).hover()) focus=i;
  const auto first=layout.category(0);
  const auto last=layout.category(k_settings_sidebar_item_count-1);
  text_out_line(g_f_hero,first.x,sy(92),sx(710),sy(90),L"Settings",g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  static int previous=-1;
  static float age=0;
  if (previous!=focus) { previous=focus; age=0; }
  age=std::min(.14f,age+motion::delta);
  const float strength=motion::reduced()?1.f:ease_out_quart(age/.14f);
  for (int i=0;i<k_settings_sidebar_item_count;++i) {
    const bool selected=i==focus;
    const auto b=layout.category(i);
    const float lift=selected?sc(3)*strength:0;
    auto* ink=selected?g_br_ink:g_br_white;
    auto* surface=selected?g_br_accent:g_br_glass;
    const float opacity=surface->GetOpacity();
    if (!selected) surface->SetOpacity(winter_settings()?.74f:.94f);
    fill_rrect(b.x-lift,b.y-lift,b.w+2*lift,b.h+2*lift,sc(8),surface);
    surface->SetOpacity(opacity);
    if (selected)
      stroke_rrect(b.x-sc(8),b.y-sc(8),b.w+sc(16),b.h+sc(16),sc(12),g_br_accent,sc(3));
    const float size=68.f+(selected?6.f*strength:0.f);
    draw_section_icon(i==k_settings_reset_sidebar_idx?8:i,b.x+sx(25),b.y+sy(26)-lift,
                      selected?ink:g_br_accent,size);
    const float left=b.x+sx(24), width=b.w-sx(44);
    text_out_line(g_f_category,left,b.y+sy(132),width,sy(50),labels[i],ink,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    wchar_t summary[96]{};
    settings_summary(i,summary);
    text_out_line(g_f_body,left,b.y+sy(181),width,sy(40),summary,selected?ink:g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  const bool reset=focus==k_settings_reset_sidebar_idx;
  const auto hint=reset ? L"Select twice to restore preferences. Your games and play history stay on this console."
                        : k_settings_section_defs[focus].description;
  text_out_line(g_f_body,first.x,last.y+last.h+sy(15),sx(1320),sy(46),hint,g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
  draw_controller_footer({{L'A',reset?L"Restore":L"Open"},{L'B',L"Home"}});
}
