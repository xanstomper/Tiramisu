// Appearance has a fixed preview and a short, controller-sized list per page.
// All hit regions are derived from the same geometry as the painted controls.
// Reserve the right edge for the tree in every category, including previews.
bool winter_settings() { return g_applied_theme==christmas_theme; }
float setting_list_width() { return sx(winter_settings()?664:820); }
float setting_preview_x() { return sx(winter_settings()?771:922); }
float setting_preview_width() { return sx(winter_settings()?306:438); }
struct appearance_layout {
  int page;
  dashboard_box tab(int index) const {
    return {sx(66+194*index),sy(178),sx(178),sy(54)};
  }
  dashboard_box row(int slot) const {
    const bool palette = page==0 && slot==0;
    const int inset = page==0 && slot>0 ? 74 : 0;
    return {sx(66),sy(258+slot*88+inset),setting_list_width(),sy(palette?154:80)};
  }
  dashboard_box swatch(int index) const {
    const float pitch=(setting_list_width()-sx(40))/trt_theme_count();
    return {sx(86)+index*pitch,sy(327),pitch,sy(64)};
  }
};

void draw_appearance_tabs(const appearance_layout& layout) {
  for (int i=0;i<int(appearance_pages.size());++i) {
    const auto b=layout.tab(i);
    const bool selected=i==layout.page;
    if (b.hover()) fill_rrect(b.x,b.y,b.w,b.h,sc(7),g_br_pill_bg);
    text_out_line(g_f_h2,b.x,b.y,b.w,b.h,appearance_pages[i].title,
                  selected?g_br_white:g_br_sub,DWRITE_TEXT_ALIGNMENT_CENTER,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (selected) fill_rrect(b.x+sx(14),b.y+b.h-sc(4),b.w-sx(28),sc(4),sc(2),g_br_accent);
  }
}

void draw_theme_choices(const appearance_layout& layout) {
  const auto saved=g_br_accent->GetColor();
  for (int i=0;i<trt_theme_count();++i) {
    const auto b=layout.swatch(i);
    const float x=b.x+b.w*.5f, y=b.y+b.h*.5f;
    const auto& theme=trt_theme_at(i);
    const auto& c=theme.accent;
    g_br_accent->SetColor(D2D1::ColorF(c[0],c[1],c[2]));
    const float radius=std::min(sc(22),b.w*.34f);
    g_ctx->FillEllipse(D2D1_ELLIPSE{{x,y},radius,radius},g_br_accent);
    if (i==g_applied_theme || b.hover())
      g_ctx->DrawEllipse(D2D1_ELLIPSE{{x,y},radius+sc(5),radius+sc(5)},i==g_applied_theme?g_br_white:g_br_sub,sc(2));
    if (i==christmas_theme && i!=g_applied_theme) {
      for (int ray=0;ray<3;++ray) {
        const float dx=sc(11)*std::sin(ray*1.0472f),dy=sc(11)*std::cos(ray*1.0472f);
        g_ctx->DrawLine({x-dx,y-dy},{x+dx,y+dy},g_br_ink,sc(2.5f));
      }
    }
    if (i==g_applied_theme) {
      g_ctx->DrawLine({x-sc(8),y},{x-sc(2),y+sc(6)},g_br_ink,sc(3));
      g_ctx->DrawLine({x-sc(3),y+sc(6)},{x+sc(9),y-sc(7)},g_br_ink,sc(3));
    }
  }
  g_br_accent->SetColor(saved);
}

// Reuse the selected game's cached art. No second scene, network request,
// custom render target or independent animation loop for the miniature.
void draw_home_sample(float x,float y,float w,float h) {
  const int count=int(g_games.size());
  const bool has_game=g_selected>=0 && g_selected<count;
  const bool holiday=bool(winter::wallpaper) && (!style.titles || !has_game);
  const int mode=holiday ? 2 : style.titles;
  auto* art=holiday ? winter::wallpaper.get() : has_game && mode ? get_hero_bitmap(g_games[g_selected].key_utf8) : nullptr;
  const float radius=sc(10);
  fill_rrect(x,y,w,h,radius,g_br_glass);
  if (art) {
    const float height=mode==1?h*.67f:h;
    draw_clipped_cover(art,x,y,w,height,radius,1,true);
    const int dim=holiday ? 100-style.brightness : style.dim;
    if (dim) {
      g_br_ink->SetOpacity(dim*.01f);
      fill_rrect(x,y,w,height,radius,g_br_ink);
      g_br_ink->SetOpacity(1.f);
    }
  }
  const float left=x+sx(17), bottom=y+h-sy(60);
  if (!art) {
    draw_section_icon(2,left,y+sy(26),g_br_accent,34);
    text_out_line(g_f_h2,left,y+sy(74),w-sx(34),sy(42),g_set_rows[22].value,g_br_white);
  }
  if (has_game) {
    const auto theme=g_br_accent->GetColor();
    if (!holiday && art && style.accent) {
      const auto it=g_hero_bmps.find(g_games[g_selected].key_utf8);
      if (it!=g_hero_bmps.end() && it->second.accent)
        g_br_accent->SetColor(D2D1::ColorF(it->second.accent,1.f));
    }
    const float width=(w-sx(58))*.25f;
    for (int i=0;i<std::min(4,count);++i) {
      const auto& game=g_games[(g_selected+i)%count];
      const float tx=left+i*(width+sx(8));
      auto* image=get_cover_bitmap(game.key_utf8);
      if (image) draw_clipped_cover(image,tx,bottom,width,sy(43),sc(4),1,false,false,true);
      else fill_rrect(tx,bottom,width,sy(43),sc(4),g_br_glass2);
      if (!i) stroke_rrect(tx-sc(3),bottom-sc(3),width+sc(6),sy(43)+sc(6),sc(6),g_br_accent,sc(2));
    }
    g_br_accent->SetColor(theme);
  }
  stroke_rrect(x,y,w,h,radius,g_br_border_hi,sc(1));
}

const wchar_t* preference_label(int id) {
  if (g_applied_theme==christmas_theme) {
    if (id==23) return L"Theme background";
    if (id==25) return L"Motion & snowfall";
  }
  return g_set_rows[id].label;
}

// Give the caption a steady contrast over the mountain ridge.
void winter_caption(float x,float y,float w,float h) {
  if (!winter_settings()) return;
  fill_rrect(x-sx(16),y,w+sx(32),h,sc(9),g_br_glass);
}

void draw_appearance_preview(int page,int id) {
  const float x=setting_preview_x(), w=setting_preview_width();
  const bool compact=winter_settings();
  text_out_line(g_f_nav,x,sy(180),w,sy(52),page==0 && !compact ? L"Theme preview" : L"Home preview",g_br_sub,
                DWRITE_TEXT_ALIGNMENT_LEADING,DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  draw_home_sample(x,sy(258),w,sy(compact?172:242));
  const wchar_t* descriptions[]={
    L"Choose a color and background for the dashboard. Your changes appear as you adjust them.",
    L"Choose where game artwork appears and how it responds as you browse.",
    L"Customize transitions and choose how Tiramisu starts."
  };
  const auto title=id<0?appearance_pages[page].title:preference_label(id);
  const wchar_t* help=id<0?descriptions[page]:k_setting_help[id];
  if (g_applied_theme==christmas_theme) {
    if (id==22) help=style.titles ? L"To keep the tree on Home, turn off Title background under Game art."
                                : L"Your winter scene stays on Home as you browse games.";
    if (id==23 && style.background!=custom_wallpaper) help=L"Choose the background to use when you switch away from Christmas.";
    if (id==25) help=L"Snow and tree lights pause when reduced motion is on.";
  }
  if(id==23 && style.background==custom_wallpaper)
    help=winter::wallpaper ? L"Your uploaded JPEG is active. To see it on Home, turn off Title background."
                           : L"Upload a JPEG from Settings in the LAN dashboard.";
  const wchar_t* hint=nullptr;
  if ((id==40 || id==41 || id==44) && !style.titles)
    hint=L"Choose Banner or Full screen under Title background.";
  else if (id==40 && g_set_rows[25].value[0]==L'0') hint=L"Turn on Background animation to use this.";
  else if ((id==40 || id==25) && motion::reduced()) hint=L"Reduced motion is on.";
  else if (id==55 && !style.gallery) hint=L"Turn on Idle gallery first.";
  else if ((id==42 || id==55) && style.titles!=2) hint=L"Choose Full screen under Title background.";
  else if (id==46 && g_set_rows[28].value[0]==L'0') hint=L"Turn on Play startup animation to use this.";
  if (compact) {
    winter_caption(x,sy(450),w,sy(hint?270:216));
    text_out(g_f_h2,x,sy(464),w,sy(66),title,g_br_white);
    text_out(g_f_body,x,sy(534),w,sy(124),help,g_br_sub);
    if (hint) text_out(g_f_small,x,sy(659),w,sy(58),hint,g_br_accent);
    return;
  }
  text_out_line(g_f_h2,x,sy(523),w,sy(44),title,g_br_white);
  text_out(g_f_body,x,sy(578),w,sy(95),help,g_br_sub);
  if (hint) text_out(g_f_small,x,sy(675),w,sy(60),hint,g_br_accent);
}
