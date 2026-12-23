// tiramisu/src/host/ui_sfx.h
// Subtle PSP / PS5-style procedural UI navigation sound effects synthesized on
// the fly into 48 kHz stereo 16-bit PCM and mixed through XAudio2 (audio.h).
#ifndef TIRAMISU_HOST_UI_SFX_H
#define TIRAMISU_HOST_UI_SFX_H

#include "audio.h"
#include "settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace longan {

namespace ui_sfx_detail {

constexpr uint32_t k_rate = 48000u;
constexpr double k_tau = 6.28318530717958647692;

inline uint64_t next_voice_id() {
  static std::atomic<uint64_t> seq{0x5549534658000000ULL};
  // Rotate across 6 short-lived UI SFX voice slots so rapid D-pad scrolling
  // overlaps naturally without piling up voices.
  return 0x5549534658000000ULL + (seq.fetch_add(1) % 6u);
}

inline std::vector<int16_t> make_tone(int pack,double dur_sec,double f0,double f1,double f2_ratio,
                                       double attack_sec,double decay_exp) {
  if (pack == 1) {
    f0 *= .56; f1 *= .56; f2_ratio = 2.01; attack_sec = .005;
  }
  const uint32_t frames =
      std::max(64u, static_cast<uint32_t>(dur_sec * (double)k_rate));
  std::vector<int16_t> pcm((size_t)frames * 2u);
  double phase1 = 0.0;
  double phase2 = 0.0;
  for (uint32_t i = 0; i < frames; ++i) {
    const double t = (double)i / (double)k_rate;
    const double u = (double)i / (double)frames;
    const double freq = f0 + (f1 - f0) * (1.0 - (1.0 - u) * (1.0 - u));
    phase1 += k_tau * freq / (double)k_rate;
    phase2 += k_tau * (freq * f2_ratio) / (double)k_rate;

    const double atk = (attack_sec > 0.0 && t < attack_sec) ? (t / attack_sec) : 1.0;
    const double rel = std::exp(-decay_exp * u) * (1.0 - u * u * u);
    const double env = atk * rel;
    const double sig = (0.76 * std::sin(phase1) + 0.24 * std::sin(phase2)) * env;
    const int16_t s = static_cast<int16_t>(
        std::clamp(sig * 32767.0, -32767.0, 32767.0));
    pcm[(size_t)i * 2u + 0u] = s;
    pcm[(size_t)i * 2u + 1u] = s;
  }
  return pcm;
}

inline void play_tone(const std::vector<int16_t>& pcm,float volume) {
  audio_play_pcm_chunk(next_voice_id(),pcm.data(),uint32_t(pcm.size()*sizeof(int16_t)),k_rate,2,2,volume*dashboard_preferences_get().menu_volume*.01f);
}

inline void emit_tone(double dur_sec,double f0,double f1,double f2_ratio,
                      double attack_sec,double decay_exp,float volume) {
  const int pack=dashboard_preferences_get().sounds;
  if(pack==2) return;
  play_tone(make_tone(pack,dur_sec,f0,f1,f2_ratio,attack_sec,decay_exp),
            pack==1?volume*.68f:volume);
}

inline void emit_chord(double dur_sec, double fa, double fb, double fc,
                       float vol) {
  const int pack = dashboard_preferences_get().sounds;
  if (pack == 2) return;
  if (pack == 1) { fa *= .67; fb *= .67; fc *= .67; vol *= .68f; }
  const uint32_t frames =
      std::max(64u, static_cast<uint32_t>(dur_sec * (double)k_rate));
  std::vector<int16_t> pcm((size_t)frames * 2u);
  for (uint32_t i = 0; i < frames; ++i) {
    const double t = (double)i / (double)k_rate;
    const double u = (double)i / (double)frames;
    const double atk = std::min(1.0, t / 0.012);
    const double env = atk * std::exp(-4.2 * u) * (1.0 - u * u);
    const double s_l = (0.45 * std::sin(k_tau * fa * t) +
                        0.33 * std::sin(k_tau * fb * t) +
                        0.22 * std::sin(k_tau * fc * t)) *
                       env;
    const double s_r = (0.45 * std::sin(k_tau * (fa * 1.0015) * t) +
                        0.33 * std::sin(k_tau * (fb * 0.9985) * t) +
                        0.22 * std::sin(k_tau * fc * t)) *
                       env;
    pcm[(size_t)i * 2u + 0u] = static_cast<int16_t>(
        std::clamp(s_l * 32767.0, -32767.0, 32767.0));
    pcm[(size_t)i * 2u + 1u] = static_cast<int16_t>(
        std::clamp(s_r * 32767.0, -32767.0, 32767.0));
  }
  audio_play_pcm_chunk(next_voice_id(), pcm.data(),
                       static_cast<uint32_t>(pcm.size() * sizeof(int16_t)),
                       k_rate, 2u, 2u, vol*dashboard_preferences_get().menu_volume*.01f);
}

} // namespace ui_sfx_detail

// Synthesize the frequent focus sound once for each pack.
inline void ui_sfx_move() {
  const int pack=dashboard_preferences_get().sounds;
  if(pack==2) return;
  if(pack==1) {
    static const auto velvet=ui_sfx_detail::make_tone(1,.044,630,860,1.92,.005,6.8);
    ui_sfx_detail::play_tone(velvet,.28f);
  } else {
    static const auto glass=ui_sfx_detail::make_tone(0,.041,700,1055,1.82,.003,7.2);
    ui_sfx_detail::play_tone(glass,.39f);
  }
}

// The explicit sound check follows the same mute and volume as navigation.
inline bool ui_sfx_stereo_check() {
  const auto prefs=dashboard_preferences_get();
  if (prefs.sounds==2 || !prefs.menu_volume) return false;
  using namespace ui_sfx_detail;
  const auto tone=make_tone(prefs.sounds,.32,440,660,1.5,.012,3.5);
  std::vector<int16_t> stereo(k_rate+tone.size());
  for(size_t i=0;i<tone.size();i+=2) {
    stereo[i]=tone[i];
    stereo[k_rate+i+1]=tone[i];
  }
  play_tone(stereo,.42f);
  return true;
}

// Smooth 55ms airy glass tab-switch chime
inline void ui_sfx_tab() {
  ui_sfx_detail::emit_tone(0.080, 540.0, 810.0, 1.5, 0.005, 5.2, 0.55f);
}

// Warm PlayStation-style confirm chime
inline void ui_sfx_confirm() {
  ui_sfx_detail::emit_chord(0.140, 493.88, 739.99, 987.77, 0.46f);
}

// Soft descending muted back tone
inline void ui_sfx_back() {
  ui_sfx_detail::emit_tone(0.080, 520.0, 340.0, 1.5, 0.003, 5.8, 0.50f);
}

// Cinematic game-launch power chord
inline void ui_sfx_launch() {
  ui_sfx_detail::emit_chord(0.340, 392.0, 587.33, 880.0, 0.50f);
}

// Two-note rise when the launch loader confirms one real stage is done.
// Clearly audible on TV speakers; it can fire a few times in a row.
inline void ui_sfx_stage() {
  ui_sfx_detail::emit_tone(0.100, 640.0, 900.0, 1.0, 0.004, 6.4, 0.55f);
}

// Distinct low descending tone when a launch stops on a stage. Clearly the
// negative sound of the set, without being a klaxon.
inline void ui_sfx_error() {
  ui_sfx_detail::emit_tone(0.250, 300.0, 150.0, 1.5, 0.003, 3.6, 0.60f);
}

// Subtle low confirmation tone for delete/uninstall
inline void ui_sfx_delete() {
  ui_sfx_detail::emit_tone(0.120, 330.0, 220.0, 1.5, 0.004, 5.0, 0.55f);
}

} // namespace longan

#endif // TIRAMISU_HOST_UI_SFX_H
