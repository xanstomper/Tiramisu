// WebAssembly bridge for the native Xbox renderer. No storage, network or account APIs.
#include <algorithm>
#include <array>
#include <cmath>
#include <cwchar>
#include <string>
#include <vector>
#include <cstdint>
float g_w=1440,g_h=810;
#include "types.inc"
#include "dashboard_icons.inl"
#define IMPORT(name) __attribute__((import_module("display"), import_name(name)))
#define EXPORT(name) extern "C" __attribute__((export_name(name)))
extern "C" {
IMPORT("paint") void paint(int,float,float,float,float,float,int,float,int,const void*);
IMPORT("clock") void clockNow(int*);
}
struct ID2D1SolidColorBrush{int id;};
using Brush=ID2D1SolidColorBrush;
#define BRUSH(var,i) Brush b_##var{i};Brush* g_br_##var=&b_##var;
BRUSH(white,0) BRUSH(accent,1) BRUSH(ink,2) BRUSH(sub,3) BRUSH(dim,4)
BRUSH(glass,5) BRUSH(glass2,6) BRUSH(border,7) BRUSH(border_hi,8)
BRUSH(pill_bg,9) BRUSH(focus_glow,10) BRUSH(xbox_a,11) BRUSH(xbox_b,12)
BRUSH(xbox_x,13) BRUSH(xbox_y,14)
enum{DWRITE_TEXT_ALIGNMENT_LEADING=0,DWRITE_TEXT_ALIGNMENT_CENTER=1,DWRITE_TEXT_ALIGNMENT_TRAILING=2,DWRITE_PARAGRAPH_ALIGNMENT_CENTER=1,D2D1_ANTIALIAS_MODE_ALIASED=0,D2D1_ANTIALIAS_MODE_PER_PRIMITIVE=1};
enum{g_f_nav=19,g_f_h2=24,g_f_body=18,g_f_small=15,g_f_btn=13,g_f_mono=14};
int heroSize=58,mdSize=36;int *g_f_hero=&heroSize,*g_f_hero_md=&mdSize;
struct Pt{float x,y;};struct D2D1_ELLIPSE{Pt p;float x,y;};
namespace D2D1 {
struct RectF {float l,t,r,b;};
using Ellipse=D2D1_ELLIPSE;
struct Matrix3x2F{static int Scale(float,float,Pt){return 0;}};
}
struct Device {
void PushAxisAlignedClip(D2D1::RectF r,int){paint(5,r.l,r.t,r.r-r.l,r.b-r.t,0,0,0,0,nullptr);}
void PopAxisAlignedClip(){paint(6,0,0,0,0,0,0,0,0,nullptr);}
void FillEllipse(D2D1_ELLIPSE* e,Brush*b){paint(4,e->p.x,e->p.y,e->x,e->y,0,b->id,0,0,nullptr);}
void DrawEllipse(D2D1_ELLIPSE e,Brush*b,float w){paint(4,e.p.x,e.p.y,e.x,e.y,0,b->id,w,0,nullptr);}
} device,*g_ctx=&device;
void fill_rrect(float x,float y,float w,float h,float r,Brush*b){paint(0,x,y,w,h,r,b->id,0,0,nullptr);}
void stroke_rrect(float x,float y,float w,float h,float r,Brush*b,float stroke=1){paint(0,x,y,w,h,r,b->id,stroke,0,nullptr);}
void text_out(int f,float x,float y,float w,float h,const wchar_t*s,Brush*b,int align=0,int v=0,bool shadow=false){
 paint(1,x,y,w,h,f,b->id,v,align,s);
}
template<class... A>void text_out(int*f,A...args){text_out(*f,args...);}
float measure_text_width(int*f,const wchar_t*s){return wcslen(s)*(*f)*.51f;}
#define text_out_line text_out
float measure_text_width(int f,const wchar_t*s){return wcslen(s)*(f==13?8.4f:f*.51f);}
void draw_section_icon(int i,float x,float y,Brush*b,float size=21.12f){
 const unsigned char* paths[]={kSection0,kSection1,kSection2,kSection3,kSection4,kSection5,kSection6,kSection7,kSection8,kSection9,kSection10,kSection11,kSection12,kSection13,kSection14,kSection15,kSection16,kSection17};
 paint(3,x,y,size,size,0,b->id,0,i,paths[i]);
}
std::vector<ui_game> g_games;
std::vector<ui_usb_item> g_usb_items;
std::vector<std::wstring> g_usb_volumes;
std::vector<ui_setting> g_set_rows;
int g_selected=0,g_usb_selected=0,g_delete_confirm_idx=-1,g_lib_filter=0,g_screen=0;
int g_set_selected=22;
settings_nav_state g_set_nav;
int selected_settings_section(){return g_set_nav.active_section();}
struct Settings{int theme_preset=0,bg_style=0,title_background=2,bg_brightness=85;bool bg_motion=true,startup_animation=true;} s;
void set_bool(ui_setting&v,bool on){v.is_bool=true;wcscpy(v.value,on?L"1":L"0");}
int trt_settings_title_background(){return s.title_background;}
void settings(){
 int i=22;
 #include "defaults.inc"
}
constexpr int k_feedback_setting_row=38, UI_TAB_COUNT=5;
bool g_controller_active=true,g_usb_installing=false;
float g_intro_t=1,g_tab_t=1,g_anim_time=0,g_nav_pill_pos=0,g_usb_install_pct=0,g_hero_xfade_t=1;
double g_storage_total_gb=364,g_storage_used_gb=53.2;
int g_upload_total=0,g_upload_done=0;
std::wstring g_verdict_line,g_usb_install_label;
enum class launch_verdict_state{unknown};auto g_verdict_state=launch_verdict_state::unknown;
bool launch_failure_card_on_screen(){return false;}
float verdict_badge_width(float){return 0;}
void draw_verdict_badge(float,float,float){}
void draw_motion_panel(){}
bool ptr_in(float,float,float,float){return false;}
float ripple_time=1,ripple_x=0,ripple_y=0;
void draw_top_specular_rim(float,float,float,float,float){}
void motion_heading(float x,float y,float w,float h,const wchar_t*t){text_out(g_f_h2,x,y,w,h,t,g_br_white,0,1);}
void card_light(float,float,float,float,bool){}
int card_tilt(float,float,float,float,bool){return 0;}
void shade_shelf(){paint(7,0,384,g_w,g_h-384,0,0,0,0,nullptr);}
float ease_out_quart(float t){return 1-powf(1-t,4);}
namespace motion{
enum effect {glass,stagger,count_up,elastic,fluid_tabs,dock,scrolling};
bool enabled(effect e){return e==stagger;}
bool reduced(){return true;}
float delta=0;
struct Session{bool editing=false;int current(){return 0;}}session;
}
struct Spring{float pos,velocity;void step(float,float,int){}}nav_spring,stat_count,library_scroll;
struct motion_transform {motion_transform(int){}};
struct anim_scope{
 bool visible=true;
 anim_scope(float,float delay,float duration,float dx,float dy,float scale=1,float x=0,float y=0){
 paint(9,dx,dy,x,y,scale,0,duration,int(delay*1000),nullptr);
 }
 ~anim_scope(){paint(10,0,0,0,0,0,0,0,0,nullptr);}
};
struct ID2D1Bitmap{int id;bool hero;};
ID2D1Bitmap art;
ID2D1Bitmap* get_cover_bitmap(const std::string&key){art={key[0]-'0',false};return &art;}
ID2D1Bitmap* get_hero_bitmap(const std::string&key){art={key[0]-'0',true};return &art;}
void draw_clipped_cover(ID2D1Bitmap*b,float x,float y,float w,float h,float r,float,bool=false,bool=false){paint(2,x,y,w,h,r,b->hero?1:0,0,b->id,nullptr);}
bool draw_game_title(const std::string&key,float x,float y,float w,float h){paint(2,x,y,w,h,0,2,0,key[0]-'0',nullptr);return true;}
struct SYSTEMTIME{int wHour,wMinute,wDayOfWeek,wMonth,wDay;};
void GetLocalTime(SYSTEMTIME*t){clockNow(&t->wHour);}
using island_context=int;
int resolve_island_context(){return 0;}
template<class N>void browser_status(N n){paint(8,n.av_x,n.av_y,n.av_sz,n.wifi_cx,n.wifi_cy,0,0,0,nullptr);}
#include "renderer.inc"
EXPORT("render") void render(int page,int selected,int slot,int usb,int theme,int background,int cover,int lum,int motionOn,int startup){
 if(g_games.empty()){
   const wchar_t* names[]={L"Hollow Knight",L"Celeste",L"Hades",L"Cuphead",L"Dead Cells",L"Portal 2",L"Slay the Spire",L"Stardew Valley"};
   const wchar_t* engines[]={L"Unity",L"XNA / FNA",L"Direct3D 11",L"Unity",L"Heaps",L"Source",L"libGDX",L"MonoGame"};
   for(int i=0;i<8;i++){ui_game game;game.name=names[i];game.engine_type=engines[i];game.key_utf8=std::to_string(i);game.source_badge=L"Internal SSD";g_games.push_back(game);}
   g_set_rows.resize(47);
 }
 g_screen=page==2?4:page;g_selected=std::clamp(selected,0,7);g_lib_filter=usb;
 s={theme,background,cover,lum,bool(motionOn),bool(startup)};
 if(page==2){
   g_set_nav.sync_to_row_id(k_settings_section_defs[2].rows[std::clamp(slot,0,6)],true);
   g_set_selected=g_set_nav.selected_row_id();settings();draw_settings_screen();
 }else if(page==1)draw_library_screen();
 else draw_home_screen();
 draw_top_navigation();
}
EXPORT("palette") const float* palette(int i){return k_themes[std::clamp(i,0,8)].accent;}
EXPORT("pick") int pick(float x,float y){
 const auto nav=get_nav_layout();
 if(y>=nav.nav_y && y<=nav.nav_y+nav.nav_h && x>=nav.nav_x && x<nav.nav_x+nav.nav_w)
   return 100+int((x-nav.nav_x)/nav.tab_w);
 if(g_screen==0)return shelf_tile_at(shelf_layout{},x,y);
 if(g_screen==1&&!g_lib_filter)return library_tiles{}.at(x,y);
 return -1;
}
