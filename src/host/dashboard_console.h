#pragma once
#include "dashboard_catalog.h"
#include <sstream>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <string>
#include <unordered_map>
#include <vector>

namespace longan {
// UI thread only. The menu owns input until it returns an action to the host.
enum class console_page { closed, guide, game, framing, media, power, manage, sources, find };
struct title_record {
  int x = 50, y = 50;
  uint64_t seconds = 0;
  unsigned sessions = 0, unlocked = 0, known = 0;
  std::string latest;
  uint64_t last_played=0;
  int collection=0;
  bool favorite=false;
};
struct title_history {
  std::unordered_map<std::string,title_record> titles;
  std::string file, active;
  uint64_t last_ms = 0, elapsed = 0;
  void load(const std::string& path) {
    file = path;
    std::ifstream in(file);
    std::string key,line;
    while (std::getline(in,line)) {
      title_record v;
      std::istringstream row(line);
      if (!(row >> std::quoted(key) >> v.x >> v.y >> v.seconds >> v.sessions >>
            v.unlocked >> v.known >> std::quoted(v.latest))) continue;
      row >> v.last_played >> v.collection >> v.favorite;
      v.collection=std::clamp(v.collection,0,2);
      v.x = std::clamp(v.x,0,100);
      v.y = std::clamp(v.y,0,100);
      titles[key] = v;
    }
  }
  bool save() const {
    if(file.empty()) return false;
    const auto temporary=file+".tmp";
    std::ofstream out(temporary,std::ios::trunc);
    for (const auto& [key,v] : titles)
      out << std::quoted(key) << ' ' << v.x << ' ' << v.y << ' ' << v.seconds << ' '
          << v.sessions << ' ' << v.unlocked << ' ' << v.known << ' ' << std::quoted(v.latest)
          << ' ' << v.last_played << ' ' << v.collection << ' ' << v.favorite << '\n';
    out.close();
    std::error_code error;
    if(out) {
      std::filesystem::rename(temporary,file,error);
      if(!error) return true;
    }
    std::filesystem::remove(temporary,error);
    return false;
  }
  void begin(const std::string& key, uint64_t now) {
    active = key;
    last_ms = now;
    elapsed = 0;
    ++titles[key].sessions;
    const auto now_utc=std::time(nullptr);
    if (now_utc>0) titles[key].last_played=uint64_t(now_utc);
  }
  void tick(uint64_t now, bool visible) {
    if (active.empty()) return;
    // Exclude time spent suspended or with the app hidden.
    if (visible && now >= last_ms && now - last_ms <= 3000) elapsed += now - last_ms;
    last_ms = now;
    titles[active].seconds += elapsed / 1000;
    elapsed %= 1000;
  }
};
struct console_state {
  console_page page = console_page::closed;
  int focus = 0, recent_count = 0;
  bool media = false;
  int shot = 0;
  float age = 0, quiet = 0, fade = 0, clock = 0, intro = 0;
  std::string key;
  title_record draft;
  bool open() const { return page != console_page::closed; }
  void show(console_page p, int row = 0) {
    page = p;
    focus = row;
    shot = 0;
    age = quiet = fade = 0;
  }
  void close() { show(console_page::closed); }
  bool wake() {
    const bool consume = fade > 0 || intro > 0;
    quiet = fade = intro = 0;
    return consume;
  }
  void advance(float dt, bool can_idle, bool reduced, float delay=15.f) {
    dt = std::clamp(dt,0.f,.1f);
    clock = std::fmod(clock + dt, 120.f);
    age = std::min(1.f,age + dt);
    intro = reduced ? 0.f : std::max(0.f,intro - dt);
    if (!can_idle || open() || intro > 0) { quiet = fade = 0; return; }
    quiet = std::min(delay+2.f, quiet + dt);
    fade = quiet < delay ? 0.f : reduced ? 1.f : std::min(1.f,(quiet-delay)/.85f);
  }
  bool drawer() const { return page==console_page::manage || page==console_page::sources; }
  int count() const {
    if (drawer()) return 5;
    if (page == console_page::find) return 50;
    if (page == console_page::game) return media ? 6 : 5;
    if (page == console_page::guide) return recent_count + 6;
    if (page == console_page::media) return 3;
    if (page == console_page::framing) return 2;
    return 1;
  }
  bool move(int dx, int dy) {
    if (page == console_page::framing) {
      const auto before = draft;
      draft.x = std::clamp(draft.x + dx*5,0,100);
      draft.y = std::clamp(draft.y + dy*5,0,100);
      return before.x != draft.x || before.y != draft.y;
    }
    const int before = focus;
    focus = page==console_page::find ? library_catalog::neighbor(focus,dx,dy) :
        std::clamp(focus + (dx ? dx : dy),0,count()-1);
    return before != focus;
  }
  void back() {
    if (page == console_page::framing) show(console_page::game,2);
    else if (page == console_page::media) show(console_page::game,3);
    else if (page == console_page::power) show(console_page::guide,recent_count+5);
    else close();
  }
};
inline title_history dashboard_history;
inline console_state console_ui;

// Sample a bounded grid once per decoded image. Prefer chroma over flat sky,
// discard extremes, and lift the result to keep dark button text legible.
inline uint32_t artwork_color(const uint8_t* pixels, unsigned w, unsigned h) {
  float r = 0, g = 0, b = 0, weight = 0;
  for (unsigned y=0; y<h; y+=std::max(1u,h/18))
    for (unsigned x=0; x<w; x+=std::max(1u,w/32)) {
      const auto p = pixels + (size_t(y)*w+x)*4;
      const int hi = std::max({p[0],p[1],p[2]}), lo = std::min({p[0],p[1],p[2]});
      if (p[3]<220 || hi<56 || hi-lo<22) continue;
      const float a = float(hi-lo)*(hi-lo);
      r += a*p[2]; g += a*p[1]; b += a*p[0]; weight += a;
    }
  if (!weight) return 0;
  const float brightest = std::max({r,g,b});
  auto light = [brightest](float v) { return 146u + unsigned(109.f*(v/brightest)); };
  return (light(r)<<16) | (light(g)<<8) | light(b);
}
struct art_crop { float left, top, right, bottom; };
inline art_crop crop_art(float w, float h, float vw, float vh, int x, int y,
                         bool drift, float time, float px, float py) {
  const float zoom = drift ? 1.028f + .009f*std::sin(time*.314159f) : 1.f;
  const float scale = std::max(vw/w,vh/h)*zoom;
  auto offset = [=](float spare, int anchor, float pointer, float wave) {
    float shift = drift ? .018f*wave + .015f*pointer : 0;
    return std::max(0.f,spare)*std::clamp(.01f*anchor+shift,0.f,1.f);
  };
  const float l=offset(w-vw/scale,x,px,std::sin(time*.20944f));
  const float t=offset(h-vh/scale,y,py,std::cos(time*.15708f));
  return {l,t,std::min(w,l+vw/scale),std::min(h,t+vh/scale)};
}
} // namespace longan
