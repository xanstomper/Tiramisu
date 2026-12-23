#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace longan::motion {
// Values are persistent IDs. Append new entries after the existing effects.
enum Background {
  classic,
  aurora,
  silk,
  hyperspeed,
  threads,
  orb,
  lightning,
  ether,
  veil,
  chrome,
  glitch,
  particles,
  pixels,
  grid,
  mesh,
  noise,
  metal,
  waves,
  prism,
  dither,
  vortex,
  background_count
};
enum Interaction {
  magnetic,
  spotlight,
  tilt,
  glare,
  border,
  elastic,
  dock,
  dissolve,
  blur,
  shiny,
  glitch_text,
  gradient_text,
  count_up,
  fluid_tabs,
  stagger,
  morph,
  scrolling,
  ripple,
  focus_glow,
  glass,
  interaction_count
};
inline constexpr const wchar_t* backgrounds[] = {
    L"Classic dashboard", L"Aurora Flow",    L"Silk Motion",
    L"Hyperspeed",        L"Threads",        L"Plasma Orb",
    L"Lightning",         L"Liquid Ether",   L"Dark Veil",
    L"Iridescent Chrome", L"Digital Glitch", L"Particle Field",
    L"Pixelated Flow",    L"Infinite Grid",  L"Gradient Mesh",
    L"Noise Field",       L"Liquid Metal",   L"Energy Waves",
    L"Prism Shift",       L"Dither Motion",  L"Vortex"};
inline constexpr const wchar_t* interactions[] = {
    L"Magnetic buttons",    L"Spotlight cards",    L"Tilted cards",       L"Glare hover",
    L"Animated border",     L"Elastic navigation", L"Dock magnification", L"Pixel transition",
    L"Blur reveal",         L"Shiny text",         L"Glitch text",        L"Gradient text",
    L"Count-up statistics", L"Fluid tabs",         L"Staggered cards",    L"Morphing panels",
    L"Physics scrolling",   L"Selection ripple",   L"Focus glow",         L"Dynamic glass"};
static_assert(std::size(backgrounds) == background_count &&
              std::size(interactions) == interaction_count);
inline constexpr const wchar_t* palettes[] = {L"Dashboard tint", L"Moonstone", L"Glacier",
                                              L"Spectral",       L"Ember",     L"Viridian",
                                              L"Artist palette"};
struct Config {
  int effect = classic, palette = 6, speed = 100, intensity = 85, glow = 45, distortion = 50,
      frequency = 100, density = 1024, pixel = 7, reverse = 0, reactive = 1, fps = 30, quality = 1,
      reduced = 0, spring = 12, damping = 85, flags = 0, adaptive = 1, theme = -1, lowTint = 0,
      highTint = 0;
  bool operator==(const Config&) const = default;
};
struct Field {
  int Config::* member;
  int lo, hi, step;
  const wchar_t* label;
};
inline constexpr Field fields[] = {
    {&Config::effect, 0, background_count - 1, 1, L"Background"},
    {&Config::palette, 0, 6, 1, L"Palette"},
    {&Config::speed, 10, 200, 10, L"Speed (%)"},
    {&Config::intensity, 0, 100, 5, L"Intensity (%)"},
    {&Config::glow, 0, 100, 5, L"Glow (%)"},
    {&Config::distortion, 0, 100, 5, L"Distortion (%)"},
    {&Config::frequency, 40, 200, 10, L"Spatial frequency (%)"},
    {&Config::density, 128, 4096, 128, L"Particle count"},
    {&Config::pixel, 2, 24, 1, L"Pixel size"},
    {&Config::reverse, 0, 1, 1, L"Reverse direction"},
    {&Config::reactive, 0, 1, 1, L"React to input"},
    {&Config::fps, 15, 60, 15, L"Background FPS"},
    {&Config::quality, 0, 2, 1, L"Render quality"},
    {&Config::reduced, 0, 1, 1, L"Reduce motion"},
    {&Config::spring, 5, 24, 1, L"Spring frequency"},
    {&Config::damping, 50, 100, 5, L"Spring damping (%)"},
    {&Config::flags, 0, (1 << interaction_count) - 1, 1, L"Interactions"},
    {&Config::adaptive, 0, 1, 1, L"Adaptive quality"},
    {&Config::theme, -1, 12, 1, L"Dashboard theme"},
    {&Config::lowTint, 0, 8, 1, L"Shadow color"},
    {&Config::highTint, 0, 8, 1, L"Highlight color"}};
inline void validate(Config& c) {
  for (auto& f : fields) c.*f.member = std::clamp(c.*f.member, f.lo, f.hi);
}
struct Session {
  Config applied, draft;
  bool editing = false;
  void begin() {
    draft = applied;
    editing = true;
  }
  void cancel() { editing = false; }
  const Config& current() const { return editing ? draft : applied; }
};
inline Session session;
inline int theme_index(int base) {
  return session.current().theme < 0 ? base : session.current().theme;
}
inline bool system_reduced = false;
inline bool reduced() { return system_reduced || session.current().reduced; }
inline bool enabled(Interaction id) {
  const auto& c = session.current();
  return !reduced() && (c.flags & (1 << id));
}
struct Spring {
  float pos = 0, velocity = 0;
  void step(float target, float dt, const Config& c) {
    dt = std::clamp(dt, 0.f, 0.05f);
    const int steps = std::max(1, int(std::ceil(dt * 120)));
    const float h = dt / steps, w = float(c.spring);
    for (int i = 0; i < steps; ++i) {
      velocity += ((target - pos) * w * w - 2 * w * (float(c.damping) / 100) * velocity) * h;
      pos += velocity * h;
    }
  }
};
inline float pointer_x = .5f, pointer_y = .5f, delta = .016f;
inline bool focused = true;
inline int gallery_page = -1;
inline int gallery_start(int selected) { return 1 + 5 * ((std::max(1, selected) - 1) / 5); }
}  // namespace longan::motion
