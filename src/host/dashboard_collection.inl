// Poster-sized grid, with title actions kept in the same place as you browse.
struct collection_layout {
  dashboard_box find{sx(422),sy(103),sx(530),sy(46)};
  dashboard_box play{sx(928),sy(161),sx(136),sy(50)};
  dashboard_box manage{sx(1076),sy(161),sx(142),sy(50)};
  dashboard_box add{sx(1230),sy(161),sx(162),sy(50)};
  dashboard_box back{sx(48),sy(108),sx(156),sy(48)};
  dashboard_box usb_item(int i) const {
    const int first = std::clamp(g_usb_selected-3,0,std::max(0,int(g_usb_items.size())-7));
    return {sx(48),sy(238+(i-first)*74),sx(1344),sy(67)};
  }
};

void collection_action(dashboard_box b, wchar_t key, const wchar_t* label,
                       ID2D1SolidColorBrush* color, bool primary = false) {
  if (primary || b.hover())
    fill_rrect(b.x,b.y,b.w,b.h,sc(8),primary ? g_br_accent : g_br_glass2);
  else fill_rrect(b.x,b.y,b.w,b.h,sc(8),g_br_pill_bg);
  if (b.hover()) stroke_rrect(b.x,b.y,b.w,b.h,sc(8),g_br_white,sc(2));
  const float extra = g_controller_active ? sx(32) : 0;
  const float tw=measure_text_width(g_f_nav,label);
  if (g_controller_active)
    draw_xbox_btn(b.x+(b.w-tw-extra)*.5f+sc(11),b.y+b.h*.5f,sc(11),key,color,key!=L'X' && key!=L'B');
  text_out_line(g_f_nav,b.x+extra,b.y,b.w-extra,b.h,label,primary?g_br_ink:g_br_white,
                DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void draw_library_screen() {
  const collection_layout l;
  const bool usb=g_lib_filter==1;
  const int shown=title_index();
  const auto* game=catalog.slot(shown)>=0 && shown>=0 && shown<int(g_games.size()) ? &g_games[shown] : nullptr;
  const bool ready=usb ? !g_usb_items.empty() : game!=nullptr;
  const int count=usb ? int(g_usb_items.size()) : catalog.count();
  if (usb) {
    collection_action(l.back,L'B',L"Library",g_br_xbox_b);
  } else {
    text_out_line(g_f_stat,sx(48),sy(99),sx(245),sy(62),L"Library",g_br_white);
    std::wstring filter=g_controller_active?L"LT   Find":L"Find  (F4)";
    filter+=L"    ·    "+std::wstring(library_catalog::groups[catalog.group])+L"    ·    "+library_catalog::sorts[catalog.order];
    if(!catalog.query.empty()) filter+=L"    ·    "+utf8_to_wstring(catalog.query);
    fill_rrect(l.find.x,l.find.y,l.find.w,l.find.h,sc(7),l.find.hover()?g_br_glass2:g_br_glass);
    text_out_line(g_f_nav,l.find.x+sx(16),l.find.y,l.find.w-sx(32),l.find.h,filter.c_str(),g_br_white,
                  DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const auto size=std::to_wstring(count)+(count==1?L" game":L" games");
    const float after_title=sx(48)+measure_text_width(g_f_stat,L"Library")+sx(20);
    text_out_line(g_f_nav,after_title,sy(120),sx(240),sy(34),size.c_str(),g_br_sub);
  }
  if (g_storage_total_gb>.1) {
    const float used=std::clamp(float(g_storage_used_gb/g_storage_total_gb),0.f,1.f);
    wchar_t space[64];
    swprintf(space,64,L"%.1f GB free",std::max(0.,g_storage_total_gb-g_storage_used_gb));
    text_out_line(g_f_small,sx(1000),sy(104),sx(200),sy(34),space,g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fill_rrect(sx(1216),sy(118),sx(176),sy(6),sc(3),g_br_border_hi);
    if (used>0) fill_rrect(sx(1216),sy(118),sx(176)*used,sy(6),sc(3),g_br_accent);
  }
  const bool preview=!usb && shown!=g_selected;
  if (ready && !preview) {
    const bool install=usb || (game && game->is_external && !game->win32_readable);
    collection_action(l.play,L'A',install ? L"Install" : L"Play",g_br_xbox_a,true);
  }
  if (!usb && ready && !preview) collection_action(l.manage,L'X',L"Manage",g_br_xbox_x);
  if (usb) collection_action(l.manage,L'X',L"Folder",g_br_xbox_x);
  collection_action(l.add,L'Y',usb ? L"Rescan" : L"Add games",g_br_xbox_y);
  if (usb) {
    std::wstring title=g_usb_installing ? L"Installing   "+std::to_wstring(int(100*g_usb_install_pct))+
      L"%   "+g_usb_install_label : g_usb_volumes.empty() ? L"USB drives" : g_usb_volumes.front();
    text_out_line(g_f_h2,sx(48),sy(165),sx(832),sy(46),title.c_str(),g_br_white);
    if (g_usb_installing)
      fill_rrect(sx(48),sy(217),sx(832)*std::clamp(g_usb_install_pct,.01f,1.f),sy(4),sc(2),g_br_accent);
  } else if (game) {
    const auto& title=game->name;
    const float tw=std::min(sx(550),measure_text_width(g_f_h2,title.c_str())+sx(6));
    text_out_line(g_f_h2,sx(48),sy(162),tw,sy(48),title.c_str(),g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
    const std::wstring device = preview ? L"Click to select" :
      game->source_badge.empty() ? (game->is_external ? L"USB" : L"Internal storage") : game->source_badge;
    const float dx=sx(68)+tw;
    text_out_line(g_f_body,dx,sy(164),sx(655)-dx,sy(48),device.c_str(),g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!preview && g_verdict_state==launch_verdict_state::may_not_boot)
      draw_verdict_badge(sx(660),sy(170),sy(32));
  }
  if (!ready) {
    draw_section_icon(usb?13:17,g_w*.5f-sc(34),sy(334),g_br_accent,68);
    text_out_line(g_f_hero_md,0,sy(424),g_w,sy(56),
                  usb ? L"No games found on USB" : !g_games.empty()?L"No matching games":L"Add your first game",g_br_white,DWRITE_TEXT_ALIGNMENT_CENTER);
    text_out_line(g_f_body,0,sy(494),g_w,sy(40),usb ?
      L"Connect an NTFS or exFAT drive with a game folder, ZIP or ISO, then select Rescan." :
      !g_games.empty()?L"Open Find to change collections, search or reset filters.":L"Choose Add games to browse Steam, transfer from a computer or connect a USB drive.",
      g_br_sub,DWRITE_TEXT_ALIGNMENT_CENTER);
    return;
  }
  if (usb) {
    for (int i=0;i<count;++i) {
      const auto b=l.usb_item(i);
      if (b.y<sy(238) || b.y>sy(690)) continue;
      const auto& item=g_usb_items[i];
      const bool sel=g_usb_selected==i;
      if (sel || b.hover()) fill_rrect(b.x,b.y,b.w,b.h,sc(9),sel?g_br_glass2:g_br_pill_bg);
      if (sel) stroke_rrect(b.x,b.y,b.w,b.h,sc(9),g_br_accent,sc(2));
      draw_section_icon(14,b.x+sx(20),b.y+sy(20),sel?g_br_accent:g_br_sub,26);
      text_out_line(g_f_nav,b.x+sx(64),b.y,sx(588),b.h,item.name.c_str(),g_br_white,
                    DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      const auto info=item.drive_badge+L"    "+item.kind+L"    "+item.size_str;
      text_out_line(g_f_body,b.x+sx(685),b.y,sx(410),b.h,info.c_str(),g_br_sub,
                    DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      text_out_line(g_f_nav,b.x+sx(1100),b.y,sx(216),b.h,item.installed_internal?L"Installed":L"Install",
                    sel?g_br_accent:g_br_sub,DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    return;
  }
  const library_tiles tiles;
  const int first=tiles.first();
  // On a cold page reserve a slot for the focused cover ahead of its neighbors.
  auto* focused=get_cover_bitmap(game->key_utf8);
  g_ctx->PushAxisAlignedClip({tiles.x-sc(10),tiles.y-sc(10),g_w-tiles.x+sc(10),tiles.bottom},
                            D2D1_ANTIALIAS_MODE_ALIASED);
  for (int i=first;i<tiles.end();++i) {
    auto b=tiles.tile(i);
    const int index=catalog.game(i);
    if(index<0 || index>=int(g_games.size())) continue;
    const bool sel=index==shown;
    const float focus=sel && !motion::reduced()?ease_out_quart(g_hero_xfade_t):0;
    const float lift=focus*sc(2);
    b.x-=lift; b.y-=lift; b.w+=2*lift; b.h+=2*lift;
    anim_scope rise(g_tab_t,.025f+(i-first)*(motion::enabled(motion::stagger)?.021f:.006f),
                    .23f,0,sy(16),.98f,b.x+b.w*.5f,b.y+b.h*.5f);
    if (!rise.visible) continue;
    motion_transform tilt(card_tilt(b.x,b.y,b.w,b.h,sel));
    fill_rrect(b.x,b.y,b.w,b.h,sc(9),g_br_ink);
    if (auto* cover=sel ? focused : get_cover_bitmap(g_games[index].key_utf8))
      draw_clipped_cover(cover,b.x,b.y,b.w,b.h,sc(9),sel?1.f:.87f,false,false,true);
    else text_out_line(g_f_h2,b.x+sx(16),b.y,b.w-sx(32),b.h,g_games[index].name.c_str(),g_br_white,
                       DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
    if (sel && confirmed_here(b.x,b.y,b.w,b.h)) fill_rrect(b.x,b.y,b.w,b.h,sc(9),g_br_pill_bg);
    const auto record=dashboard_history.titles.find(g_games[index].key_utf8);
    if(record!=dashboard_history.titles.end() && record->second.favorite) {
      fill_rrect(b.x+b.w-sx(43),b.y+sy(9),sx(34),sy(34),sc(17),g_br_ink);
      text_out_line(g_f_h2,b.x+b.w-sx(43),b.y+sy(9),sx(34),sy(34),L"★",g_br_accent,
                    DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    card_light(b.x,b.y,b.w,b.h,sel);
    if (sel) stroke_rrect(b.x-sc(4),b.y-sc(4),b.w+sc(8),b.h+sc(8),sc(13),g_br_accent,sc(3));
  }
  g_ctx->PopAxisAlignedClip();
  const int total_rows=(count+game_columns-1)/game_columns;
  if (total_rows>tiles.rows) {
    const float unit=(tiles.bottom-tiles.y)/total_rows;
    fill_rrect(g_w-sx(24),tiles.y,sc(4),unit*total_rows,sc(2),g_br_border);
    fill_rrect(g_w-sx(24),tiles.y+unit*tiles.offset,sc(4),unit*tiles.rows,sc(2),g_br_accent);
  }
}
