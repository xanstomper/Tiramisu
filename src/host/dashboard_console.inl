#include "dashboard_find.inl"
// Dashboard-only overlays. The in-game Steam menu owns a separate input route.
dashboard_box console_button(int i) {
  const auto& s = console_ui;
  if (s.page==console_page::find) return find_button(i);
  if (s.drawer()) return {sx(932),sy(310+i*72),sx(464),sy(62)};
  if (s.page == console_page::guide)
    return {sx(40),sy(122 + i*66 + (i >= s.recent_count && s.recent_count ? 30 : 0)),sx(408),sy(56)};
  if (s.page == console_page::game)
    return {sx(64 + 205*i),sy(432),sx(191),sy(60)};
  return {sx(64 + 205*i),sy(688),sx(191),sy(56)};
}

void draw_console_button(int i, const wchar_t* label) {
  const auto b = console_button(i);
  const bool focus = i == console_ui.focus;
  fill_rrect(b.x,b.y,b.w,b.h,sc(10),focus ? g_br_accent : g_br_glass2);
  if (b.hover()) stroke_rrect(b.x,b.y,b.w,b.h,sc(10),g_br_white,sc(2));
  text_out_line(g_f_nav,b.x,b.y,b.w,b.h,label,focus ? g_br_ink : g_br_white,
                DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void draw_console_guide() {
  const auto& s = console_ui;
  anim_scope slide(s.age,0,.23f,-sx(72),0);
  if (!slide.visible) return;
  fill_rrect(-sx(30),-sy(30),sx(518),g_h+sy(60),0,g_br_ink);
  fill_rrect(-sx(30),-sy(30),sx(518),g_h+sy(60),0,g_br_glass);
  draw_section_icon(7,sx(49),sy(55),g_br_accent,28);
  text_out_line(g_f_h2,sx(94),sy(44),sx(320),sy(48),L"Quick menu",g_br_white);
  const wchar_t* shortcuts[] = {L"Friends",L"Downloads",L"Audio",L"Performance",L"Appearance",L"Power"};
  const int icons[] = {0,13,3,10,2,4};
  for (int i=0;i<s.count();++i) {
    auto b = console_button(i);
    const bool focus = s.focus == i;
    auto* ink = focus ? g_br_ink : g_br_white;
    if (focus || b.hover()) fill_rrect(b.x,b.y,b.w,b.h,sc(10),focus ? g_br_accent : g_br_glass2);
    const int action = i-s.recent_count;
    const wchar_t* label = nullptr;
    float inset = sx(60);
    if (action < 0) {
      int idx = home_cards.games[i];
      if (idx < 0 || idx >= int(g_games.size())) continue;
      const auto& game = g_games[idx];
      if (auto* cover = get_cover_bitmap(game.key_utf8))
        draw_clipped_cover(cover,b.x+sx(10),b.y+sy(10),sx(77),sy(36),sc(5),1,false,false,true);
      label = game.name.c_str();
      inset = sx(104);
    } else {
      label = shortcuts[action];
      if (action == 0) draw_steam_panel_icon(steam_friends_row,b.x+sx(30),b.y+sy(28),ink);
      else draw_section_icon(icons[action],b.x+sx(19),b.y+sy(17),ink,22);
    }
    text_out_line(g_f_nav,b.x+inset,b.y,b.w-inset-sx(12),b.h,label,ink,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
  }
  text_out_line(g_f_small,sx(56),sy(740),sx(370),sy(36),
                g_controller_active ? L"Menu closes  ·  B goes back" : L"F2 closes  ·  Esc goes back",g_br_sub);
  if (s.recent_count) {
    const float y = console_button(s.recent_count).y-sy(20);
    fill_rrect(sx(52),y,sx(382),sy(1),0,g_br_border_hi);
  }
}

void draw_console_title(const ui_game& game, float bottom) {
  if (!draw_game_title(game.key_utf8,sx(64),bottom-sy(190),sx(510),sy(190)))
    text_out_line(g_f_hero_md,sx(64),bottom-sy(88),sx(822),sy(88),game.name.c_str(),g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
}

std::unordered_map<std::string,gpu_cover> gallery_bitmaps;
dashboard_box library_drawer_back() {
  return {sx(932),sy(708),sx(150),sy(54)};
}

void draw_library_drawer() {
  const auto& s = console_ui;
  const bool manage = s.page == console_page::manage;
  if (manage && (g_selected<0 || g_selected>=int(g_games.size()))) return;
  const auto* game = manage ? &g_games[g_selected] : nullptr;
  g_br_ink->SetOpacity(.62f);
  fill_rrect(0,0,g_w,g_h,0,g_br_ink);
  g_br_ink->SetOpacity(1);
  anim_scope slide(s.age,0,.22f,sx(80),0);
  if (!slide.visible) return;
  fill_rrect(sx(894),0,sx(546),g_h,0,g_br_ink);
  fill_rrect(sx(894),0,sx(546),g_h,0,g_br_glass);
  const float left=sx(932), width=sx(464);
  text_out_line(g_f_stat,left,sy(56),width,sy(66),manage ? L"Manage" : L"Add games",g_br_white);
  if (game) {
    auto* art=get_cover_bitmap(game->key_utf8);
    if (art) draw_clipped_cover(art,left,sy(144),sx(196),sy(92),sc(7),1,false,false,true);
    const float inset=art ? sx(216) : 0;
    text_out(g_f_h2,left+inset,sy(144),width-inset,sy(70),game->name.c_str(),g_br_white);
    text_out_line(g_f_small,left+inset,sy(213),width-inset,sy(32),
        game->is_external ? L"USB drive" : L"Internal storage",g_br_sub);
  } else {
    text_out(g_f_body,left,sy(154),width,sy(106),
             L"Install a game from a drive, transfer files from your computer or sign in to Steam.",g_br_sub);
  }
  fill_rrect(left,sy(278),width,sc(1),0,g_br_border);
  const wchar_t* sources[]={L"Browse USB drives",L"Choose a folder",L"Network transfer",L"Steam library",L"Rescan library"};
  const wchar_t* actions[]={L"Game details",L"Executable",L"Input mode",L"Mods",
     game && game->is_external ? L"Save to Xbox" :
     g_delete_confirm_idx==g_selected ? L"Confirm uninstall" : L"Uninstall"};
  const int source_icons[]={13,14,15,7,8};
  const int icons[]={17,7,0,5,13};
  for (int i=0;i<s.count();++i) {
    const auto b=console_button(i);
    const bool focus=i==s.focus;
    const bool remove=game && i==4 && !game->is_external;
    auto* ink=focus ? g_br_ink : remove ? g_br_xbox_b : g_br_white;
    if (focus || b.hover()) fill_rrect(b.x,b.y,b.w,b.h,sc(8),focus ? g_br_accent : g_br_glass2);
    draw_section_icon(manage ? icons[i] : source_icons[i],b.x+sx(14),b.y+sy(19),ink,24);
    std::wstring value;
    if (game && i==1) value=game->exe;
    if (game && i==2) {
      value=game->meta;
      if (value==L"auto") value=L"Automatic";
      if (value==L"kbm") value=L"Keyboard & mouse";
      if (value==L"controller") value=L"Controller";
    }
    if (game && i==3) {
      value=game->mod_badge;
      if (value.find(L"Mods: ")==0) value.erase(0,6);
      if (value==L"vanilla") value=L"Off";
    }
    text_out_line(g_f_nav,b.x+sx(54),b.y,value.empty()?sx(392):sx(168),b.h,
                  manage ? actions[i] : sources[i],ink,DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!value.empty())
      text_out_line(g_f_body,b.x+sx(224),b.y,sx(222),b.h,value.c_str(),focus?ink:g_br_sub,
                    DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
  }
  const auto back=library_drawer_back();
  if (back.hover()) fill_rrect(back.x,back.y,back.w,back.h,sc(8),g_br_glass2);
  text_out_line(g_f_nav,back.x+sx(14),back.y,back.w,back.h,
                g_controller_active ? L"B   Back" : L"‹   Back",g_br_sub,
                DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void draw_console_content() {
  if (console_ui.page==console_page::find) { draw_find_games(); return; }
  if (console_ui.drawer()) { draw_library_drawer(); return; }
  const auto& s = console_ui;
  if (s.page == console_page::guide) { draw_console_guide(); return; }
  anim_scope rise(s.age,0,.25f,0,sy(16));
  if (!rise.visible) return;
  const dashboard_box back{sx(64),sy(42),sx(120),sy(44)};
  if (back.hover()) fill_rrect(back.x,back.y,back.w,back.h,sc(8),g_br_glass2);
  text_out_line(g_f_nav,back.x,back.y,back.w,back.h,L"‹   Back",g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  if (s.page == console_page::power) {
    text_out_line(g_f_hero_md,sx(64),sy(286),sx(800),sy(90),L"Console power",g_br_white);
    text_out_line(g_f_nav,sx(64),sy(397),sx(1150),sy(40),
                  L"Hold the Xbox button to turn off or restart your console.",g_br_sub);
    draw_console_button(0,L"Back");
    return;
  }
  if (g_selected < 0 || g_selected >= int(g_games.size())) return;
  const auto& game = g_games[g_selected];
  if (s.page == console_page::framing) {
    const auto label = L"Frame artwork     " + std::to_wstring(s.draft.x) + L"%   /   " +
                       std::to_wstring(s.draft.y) + L"%";
    text_out_line(g_f_h2,sx(64),sy(568),sx(940),sy(50),label.c_str(),g_br_white);
    text_out_line(g_f_nav,sx(64),sy(621),sx(1160),sy(40),
                  L"Use the arrows or D-pad to move the crop. X resets. Back cancels.",g_br_sub);
    draw_console_button(0,L"Save");
    draw_console_button(1,L"Reset");
    return;
  }
  draw_console_title(game,sy(326));
  if (s.page == console_page::media) {
    text_out_line(g_f_h2,sx(64),sy(390),sx(740),sy(60),L"Screenshots & trailers",g_br_white);
    text_out_line(g_f_nav,sx(64),sy(450),sx(820),sy(50),L"Scan to view this game's media on Steam.",g_br_sub);
    draw_qr_for_text("https://store.steampowered.com/app/"+std::to_string(cover_art_appid(game.key_utf8))+"/",
                     sx(64),sy(510),sc(154));
    const int count = cover_art_gallery_size(cover_art_appid(game.key_utf8));
    if (count > 0) {
      auto* shot = get_cached_art_bitmap(std::to_string(s.shot%count),gallery_bitmaps,cover_art_gallery_frame);
      if (shot) draw_clipped_cover(shot,sx(628),sy(180),sx(748),sy(421),sc(14),1,false,false,true);
    }
    const std::wstring status = count > 0 ? std::to_wstring(1+s.shot%count)+L"  /  "+std::to_wstring(count) :
                                count < 0 ? L"Loading screenshots…" : L"No screenshots available";
    text_out_line(g_f_nav,sx(628),sy(622),sx(748),sy(42),status.c_str(),g_br_white,
                  DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    draw_console_button(0,L"Back");
    draw_console_button(1,L"Previous");
    draw_console_button(2,L"Next");
    return;
  }
  const auto entry=dashboard_history.titles.find(game.key_utf8);
  const title_record empty{};
  const auto& record=entry==dashboard_history.titles.end()?empty:entry->second;
  std::wstring line = game.source_badge;
  for (const auto& field : {game.engine_type, game.exe})
    if (!field.empty()) line += (line.empty() ? L"" : L"     ·     ") + field;
  text_out_line(g_f_nav,sx(64),sy(354),sx(1050),sy(40),line.c_str(),g_br_sub,
                DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
  draw_console_button(0,game.is_external && !game.win32_readable ? L"Install" : L"Play");
  draw_console_button(1,L"Manage");
  draw_console_button(2,L"Frame artwork");
  if (s.media) draw_console_button(3,L"Gallery");
  const int mark=s.media?4:3;
  draw_console_button(mark,record.favorite?L"Unfavorite":L"Favorite");
  draw_console_button(mark+1,record.collection==1?L"Mark finished":record.collection==2?L"Remove from lists":L"Add to Up next");
  std::wstring played=last_played_date(record.last_played);
  if (!played.empty()) played=L"Last played   "+played+L"      ·      ";
  played+=L"Collection   "+std::wstring(record.collection?library_catalog::groups[record.collection+2]:L"None");
  text_out_line(g_f_body,sx(64),sy(519),sx(1240),sy(40),played.c_str(),g_br_white);

  fill_rrect(sx(64),sy(580),g_w-sx(128),sy(1),0,g_br_border_hi);
  auto metric = [](int x, int w, const wchar_t* label, const std::wstring& value,
                   const std::wstring& detail) {
    text_out_line(g_f_nav,sx(x),sy(615),sx(w),sy(38),label,g_br_sub);
    text_out_line(g_f_h2,sx(x),sy(660),sx(w),sy(50),value.c_str(),g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
    text_out_line(g_f_nav,sx(x),sy(718),sx(w),sy(32),detail.c_str(),g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
  };
  std::wstring elapsed = std::to_wstring(record.seconds/3600)+L"h "+
                         std::to_wstring(record.seconds/60%60)+L"m";
  if (record.seconds < 60) elapsed = std::to_wstring(record.seconds)+L"s";
  metric(64,335,L"Time on this console",record.sessions ? elapsed : L"No sessions yet",
         record.sessions ? std::to_wstring(record.sessions)+(record.sessions==1 ? L" session" : L" sessions") : L"");
  metric(452,435,L"Achievements",record.known ? std::to_wstring(record.unlocked)+L" unlocked" : L"No data yet",
         record.latest.empty() ? L"" : L"Latest   "+utf8_to_wstring(record.latest));
  const auto& input = game.meta;
  metric(944,420,L"Input mode",input == L"controller" ? L"Controller" :
         input == L"pad2kbm" ? L"Pad to keyboard" : input == L"kbm" ? L"Keyboard & mouse" : L"Automatic",
         game.mod_badge);
}
