// Both activation and pointer routing use these bounds. Ten key columns align
// with the five collection buttons and the five ordering controls.
dashboard_box find_button(int i) {
  if (i<10) return {sx(90+254*(i%5)),sy(225+86*(i/5)),sx(244),sy(66)};
  return {sx(90+127*(i%10)),sy(411+70*((i-10)/10)),sx(117),sy(61)};
}

void draw_find_games() {
  fill_rrect(0,0,g_w,g_h,0,g_br_ink);
  anim_scope slide(console_ui.age,0,.16f,0,sy(12));
  if (!slide.visible) return;
  text_out_line(g_f_nav,sx(64),sy(42),sx(120),sy(44),L"‹   Back",g_br_sub);
  text_out_line(g_f_stat,sx(90),sy(119),sx(370),sy(68),L"Find games",g_br_white);
  fill_rrect(sx(471),sy(116),sx(879),sy(72),sc(9),g_br_glass);
  auto query=catalog.query.empty()?std::wstring(L"Search by title"):utf8_to_wstring(catalog.query);
  text_out_line(g_f_h2,sx(498),sy(116),sx(633),sy(72),query.c_str(),
                catalog.query.empty()?g_br_sub:g_br_white,DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  const auto n=std::to_wstring(catalog.count())+(catalog.count()==1?L" result":L" results");
  text_out_line(g_f_nav,sx(1144),sy(116),sx(181),sy(72),n.c_str(),g_br_accent,
                DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  for(int i=0;i<50;++i) {
    const auto b=find_button(i);
    const bool selected=i==console_ui.focus;
    const bool active=i==catalog.group || i==catalog.order+5;
    const wchar_t* commands[]={L"Space",L"Erase",L"Clear",L"Done"};
    wchar_t key[2]{};
    if(i>=10 && i<46) key[0]=wchar_t(library_catalog::keys[i-10]);
    const wchar_t* label=i<5?library_catalog::groups[i]:i<9?library_catalog::sorts[i-5]:
                         i==9?L"Reset filters":i<46?key:commands[i-46];
    fill_rrect(b.x,b.y,b.w,b.h,sc(8),selected?g_br_accent:active||b.hover()?g_br_glass2:g_br_glass);
    if(active) fill_rrect(b.x+sx(24),b.y+b.h-sy(6),b.w-sx(48),sy(3),sc(1),selected?g_br_ink:g_br_accent);
    if(b.hover()) stroke_rrect(b.x,b.y,b.w,b.h,sc(8),g_br_white,sc(2));
    text_out_line(i>=46?g_f_nav:g_f_h2,b.x,b.y,b.w,b.h,label,selected?g_br_ink:g_br_white,
                  DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  std::wstring results;
  for(int i=0;i<std::min(4,catalog.count());++i) {
    const int idx=catalog.game(i);
    if(idx>=0 && idx<int(g_games.size())) results+=(i?L"     ·     ":L"")+g_games[idx].name;
  }
  text_out_line(g_f_body,sx(90),sy(703),sx(1260),sy(44),
                results.empty()?L"No matches. Try a different title or reset filters.":results.c_str(),g_br_sub);
  draw_controller_footer({{L'A',L"Select"},{L'X',L"Erase"},{L'Y',L"Show games"},{L'B',L"Back"}});
}
