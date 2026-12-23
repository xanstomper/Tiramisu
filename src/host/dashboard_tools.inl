// Root tools, mod lists and full-screen inspectors share pointer and pad geometry.
bool tool_expanded=false;
bool tool_grid_active() {
  return g_tools_title==L"Console Tools" && int(g_tools.size())==tool_count;
}
dashboard_box tool_tile(int i) {
  return {sx(48+316*(i%tool_columns)),sy(194+91*(i/tool_columns)),sx(304),sy(79)};
}
dashboard_box tool_return() { return {sx(48),sy(107),sx(142),sy(64)}; }
dashboard_box mod_row(int i) { return {sx(48),sy(194+68*i),sx(1344),sy(62)}; }
int mod_first() { return std::clamp(g_tool_selected-3,0,std::max(0,int(g_tools.size())-8)); }

void draw_tool_logs() {
  constexpr int visible=16;
  const int count=int(g_log_tail.size());
  const int limit=std::max(0,count-visible);
  g_log_scroll_offset=std::clamp(g_log_scroll_offset,0,limit);
  const int first=limit-g_log_scroll_offset;
  fill_rrect(sx(48),sy(194),sx(1344),sy(534),sc(8),g_br_ink);
  if (!count) text_out(g_f_body,sx(74),sy(220),sx(800),sy(60),L"No messages yet",g_br_sub);
  for(int i=0;i<visible && first+i<count;++i) {
    const auto line=std::to_wstring(first+i+1);
    text_out_line(g_f_mono,sx(72),sy(214+i*31),sx(42),sy(30),line.c_str(),g_br_accent);
    text_out_line(g_f_mono,sx(120),sy(214+i*31),sx(1234),sy(30),g_log_tail[first+i].c_str(),g_br_white);
  }
  if(limit) fill_rrect(sx(1378),sy(205+first*510.f/count),sc(4),sy(visible*510.f/count),sc(2),g_br_accent);
  draw_controller_footer({{L'X',L"Page up"},{L'Y',L"Page down"},{L'B',L"Tools"}});
}

void draw_tool_info(const tool_entry& entry,bool expanded) {
  const bool linked=entry.route && style.show_qr && !g_transfer_url.empty();
  const float x=sx(expanded?105:1032), width=sx(expanded?685:332);
  const float center=expanded?sx(1090):x+width*.5f;
  const float size=sc(expanded?388:216);
  const float cy=sy(expanded?456:353);
  fill_rrect(sx(expanded?48:1004),sy(194),sx(expanded?1344:388),sy(534),sc(9),g_br_glass);
  if(linked) {
    std::string link=wstring_to_utf8(g_transfer_url);
    while (!link.empty() && link.back()=='/') link.pop_back();
    draw_qr_for_text(link+entry.route,center-size*.5f,cy-size*.5f,size);
  } else {
    const float icon=expanded?144.f:96.f;
    draw_section_icon(entry.icon,center-sc(icon*.5f),cy-sc(icon*.5f),g_br_accent,icon);
  }
  const float y=sy(expanded?288:484);
  const auto heading = !expanded ? entry.title : entry.route ?
      (linked ? L"Scan with your phone" : L"Network access") :
      entry.action==tool_action::stats ? L"Installed games" : L"Device details";
  text_out_line(expanded?g_f_hero_md:g_f_category,x,y,width,sy(54),heading,g_br_white);
  text_out(g_f_body,x,y+sy(64),width,sy(106),entry.route && !style.show_qr ?
      L"Turn on Show QR / LAN link in Console settings to display this address." : entry.description,g_br_sub);
  if(entry.route && style.show_qr) {
    const std::wstring address=linked?g_transfer_url:L"Transfer server unavailable";
    text_out_line(g_f_nav,x,y+sy(170),width,sy(32),address.c_str(),g_br_accent);
    if (expanded && linked && entry.route[1]) {
      const std::string route(entry.route);
      const std::wstring path(route.begin(),route.end());
      text_out_line(g_f_nav,x,y+sy(204),width,sy(38),path.c_str(),g_br_white);
    }
    if (expanded && entry.action==tool_action::transfer && !g_transfer_status.empty())
      text_out_line(g_f_small,x,y+sy(206),width,sy(30),g_transfer_status.c_str(),g_br_sub);
  } else if (expanded && entry.action==tool_action::storage) {
    text_out(g_f_body,x,y+sy(174),width,sy(184),g_sysinfo.c_str(),g_br_white);
  } else if (expanded && entry.action==tool_action::stats) {
    text_out(g_f_h2,x,y+sy(174),width,sy(190),g_tool_result.c_str(),g_br_accent);
  }
}

void draw_tools_screen() {
  const bool grid=tool_grid_active();
  const bool detail=grid && tool_expanded;
  if(detail) {
    const auto back=tool_return();
    if (back.hover()) fill_rrect(back.x,back.y,back.w,back.h,sc(6),g_br_glass2);
    text_out_line(g_f_h2,back.x,back.y,back.w,back.h,L"‹  Tools",g_br_white,
                  DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  const auto title=detail?tool_catalog[g_tool_selected].title:grid?L"Tools":g_tools_title.c_str();
  text_out_line(detail||!grid?g_f_hero_md:g_f_hero,sx(detail?216:48),sy(92),sx(878),sy(90),title,g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  if (g_upload_total && g_upload_done<g_upload_total) {
    const float fraction=float(double(g_upload_done)/double(g_upload_total));
    const auto progress=L"Receiving   "+std::to_wstring(int(fraction*100))+L"%";
    text_out_line(g_f_nav,sx(1004),sy(109),sx(388),sy(40),progress.c_str(),g_br_white);
    fill_rrect(sx(1004),sy(156),sx(388),sy(5),sc(2),g_br_glass2);
    if(fraction>0) fill_rrect(sx(1004),sy(156),sx(388)*fraction,sy(5),sc(2),g_br_accent);
  } else if(g_storage_total_gb>0) {
    wchar_t space[80]{};
    swprintf(space,80,L"%.1f GB free   /   %.1f GB",std::max(0.,g_storage_total_gb-g_storage_used_gb),g_storage_total_gb);
    text_out_line(g_f_nav,sx(1004),sy(109),sx(388),sy(40),space,g_br_white,DWRITE_TEXT_ALIGNMENT_TRAILING);
    fill_rrect(sx(1004),sy(156),sx(388),sy(5),sc(2),g_br_glass2);
    const float used=float(std::clamp(g_storage_used_gb/g_storage_total_gb,0.,1.));
    if(used>0) fill_rrect(sx(1004),sy(156),sx(388)*used,sy(5),sc(2),g_br_accent);
  }
  if (!grid) {
    const int start=mod_first();
    for (int i=start;i<int(g_tools.size()) && i<start+8;++i) {
      const auto b=mod_row(i-start);
      const auto& item=g_tools[i];
      const bool lit=i==g_tool_selected || b.hover();
      fill_rrect(b.x,b.y,b.w,b.h,sc(6),lit?g_br_accent:g_br_glass);
      text_out_line(g_f_nav,b.x+sx(20),b.y,sx(413),b.h,item.title.c_str(),lit?g_br_ink:g_br_white,
                    DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      text_out_line(g_f_body,b.x+sx(456),b.y,sx(715),b.h,item.desc.c_str(),lit?g_br_ink:g_br_sub,
                    DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      text_out_line(g_f_nav,b.x+sx(1180),b.y,sx(140),b.h,item.badge.c_str(),lit?g_br_ink:g_br_accent,
                    DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    draw_controller_footer({{L'A',L"Select"},{L'B',L"Back"}});
    return;
  }
  if (detail) {
    const auto& entry=tool_catalog[g_tool_selected];
    if (entry.action==tool_action::logs) {draw_tool_logs();return;}
    draw_tool_info(entry,true);
    draw_controller_footer({{L'B',L"Tools"}});
    return;
  }
  int focus=g_tool_selected;
  for(int i=0;i<tool_count;++i) if(tool_tile(i).hover()) focus=i;
  for(int i=0;i<tool_count;++i) {
    const auto b=tool_tile(i);
    const bool lit=focus==i;
    anim_scope enter(g_tab_t,motion::enabled(motion::stagger)?.018f*(i/tool_columns):0.f,
                     .16f,0,sy(12));
    if(!enter.visible) continue;
    fill_rrect(b.x,b.y,b.w,b.h,sc(7),lit?g_br_accent:g_br_glass);
    if(lit) stroke_rrect(b.x-sc(4),b.y-sc(4),b.w+sc(8),b.h+sc(8),sc(9),g_br_accent,sc(2));
    draw_section_icon(tool_catalog[i].icon,b.x+sx(18),b.y+(b.h-sc(32))*.5f,lit?g_br_ink:g_br_accent,32);
    const auto& badge=g_tools[i].badge;
    text_out_line(g_f_h2,b.x+sx(61),b.y,sx(badge.empty()?231:176),b.h,tool_catalog[i].title,
                  lit?g_br_ink:g_br_white,DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if(!badge.empty()) text_out_line(g_f_small,b.x+sx(238),b.y,sx(48),b.h,badge.c_str(),
                                      lit?g_br_ink:g_br_accent,DWRITE_TEXT_ALIGNMENT_TRAILING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  draw_tool_info(tool_catalog[focus],false);
  draw_controller_footer({{L'A',L"Select"},{L'B',L"Home"}});
}
