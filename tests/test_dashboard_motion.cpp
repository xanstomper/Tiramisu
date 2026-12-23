#include "../src/host/dashboard_motion_editor.h"
#include "../src/host/dashboard_winter_motion.h"
#include "../src/host/dashboard_dissolve.h"
#include "../src/host/dashboard_motion_flow.h"
#include "../src/host/dashboard_frame.h"
#include "../src/host/dashboard_presentation.h"
#include "../src/host/dashboard_status.h"
#include "../src/host/host_log_tail.h"
#include <cassert>
#include <filesystem>
#include <chrono>
#include <fstream>
#include <iostream>
using namespace longan::motion;
int main() {
  using namespace longan;
  namespace winter=longan::winter_motion;
  for (int i=0;i<125;++i) {
    const auto start=winter::snow(0,i);
    const auto end=winter::snow(winter::angle(winter::period),i);
    assert(std::abs(start.x-end.x)<.001f && std::abs(start.y-end.y)<.001f);
    for (int frame=0;frame<480;++frame) {
      const auto f=winter::snow(winter::angle(frame/30.f),i);
      assert(f.x>=-20 && f.x<=1460 && f.y>=-15 && f.y<=825);
      assert(f.radius>0 && f.radius<3 && f.opacity>0 && f.opacity<=1);
    }
  }
  for (int i=0;i<int(std::size(winter::bulbs));++i) {
    const auto p=winter::bulbs[i];
    assert(p.x>1280 && p.x<1672 && p.y>0 && p.y<941);
    assert(std::abs(winter::light(0,i)-winter::light(winter::tau,i))<.0001f);
  }
  using console = xbox_console_generation;
  static_assert(dashboard_background_extent(console::xbox_one, 1920, 1080) ==
                dashboard_extent{640, 360});
  static_assert(dashboard_background_extent(console::xbox_one_s, 1280, 720) ==
                dashboard_extent{640, 360});
  static_assert(dashboard_background_extent(console::xbox_one_x, 3840, 2160) ==
                dashboard_extent{960, 540});
  static_assert(dashboard_background_extent(console::xbox_one, 800, 600) ==
                dashboard_extent{480, 360});
  static_assert(dashboard_background_extent(console::xbox_one, 320, 200) ==
                dashboard_extent{320, 200});
  static_assert(dashboard_background_extent(console::xbox_series_s, 1920, 1080) ==
                dashboard_extent{1920, 1080});
  static_assert(dashboard_background_extent(console::xbox_series_x, 3840, 2160) ==
                dashboard_extent{3840, 2160});
  static_assert(dashboard_background_fps(console::xbox_one, 60, true) == 30);
  static_assert(dashboard_background_fps(console::xbox_one_s, 15, true) == 15);
  static_assert(dashboard_background_fps(console::xbox_one_x, 60, false) == 5);
  static_assert(dashboard_background_fps(console::xbox_series_s, 60, true) == 60);
  static_assert(controller_battery_percent(3, 4) == 75);
  static_assert(controller_battery_percent(2, 3) == 67);
  static_assert(controller_battery_percent(0, 200) == 0);
  static_assert(controller_battery_percent(102, 100) == 100);
  static_assert(controller_battery_percent(-1, 100) == -1);
  static_assert(controller_battery_percent(30, 0) == -1);
  static_assert(dashboard_active_input(true, true, true) == dashboard_input::controller);
  static_assert(dashboard_active_input(true, false, true) == dashboard_input::keyboard_mouse);
  static_assert(dashboard_active_input(true, false, false) == dashboard_input::controller);
  static_assert(dashboard_active_input(false, true, false) == dashboard_input::none);
  static_assert(dashboard_active_input(false, false, true) == dashboard_input::keyboard_mouse);

  constexpr uint32_t ink = 0xff141318u;
  constexpr auto atlas = dissolve_atlas(ink);
  constexpr unsigned tiles = dissolve_columns * dissolve_rows;
  assert(dissolve_frame(-1.0f) == 0 && dissolve_frame(0.0f) == 0);
  assert(dissolve_frame(dissolve_duration) == dissolve_frames);
  assert(dissolve_frame(1.0f) == dissolve_frames);
  for (unsigned frame = 0; frame < dissolve_frames; ++frame) {
    const float progress = static_cast<float>(frame) / dissolve_frames;
    assert(dissolve_frame((frame + 0.5f) * dissolve_duration / dissolve_frames) == frame);
    for (unsigned tile = 0; tile < tiles; ++tile) {
      const auto rank = (uint32_t(tile + 1) * 2654435761u) >> 24;
      assert(atlas[frame * tiles + tile] == (rank / 256.0f >= progress ? ink : 0));
    }
  }

  dashboard_background_clock cadence;
  int updates = 0;
  for (int i = 0; i < 60000; ++i) {
    if (cadence.refresh(i * (1001.0 / 60000.0), 30, false)) ++updates;
  }
  assert(updates == 30030);
  assert(cadence.refresh(1100, 30, false)); // no catch-up burst after a pause
  assert(!cadence.refresh(1100.001, 30, false));
  assert(cadence.refresh(1100.005, 0, false)); // freeze for reduced motion
  assert(!cadence.refresh(1200, 0, false));
  assert(cadence.refresh(1200, 0, true)); // palette or size change while frozen
  assert(!cadence.refresh(1201, 0, false));
  assert(cadence.refresh(1201, 5, false)); // focus change
  assert(!cadence.refresh(1201.10, 5, false));
  assert(cadence.refresh(1201.20, 5, false));

  using clock = std::chrono::steady_clock;
  using namespace std::chrono_literals;
  dashboard_present_pacer pacer;
  const clock::time_point zero{};
  assert(pacer.deadline(zero, 60) == zero);
  assert(pacer.deadline(zero + 8ms, 60) == zero + 16'666'666ns);
  assert(pacer.deadline(zero + 20ms, 60) == zero + 33'333'332ns);
  assert(pacer.deadline(zero + 80ms, 60) == zero + 80ms);
  assert(pacer.deadline(zero + 81ms, 60) == zero + 96'666'666ns);
  assert(pacer.deadline(zero + 90ms, 0) == zero + 90ms);
  assert(pacer.deadline(zero + 94ms, 30) == zero + 94ms);
  assert(pacer.deadline(zero + 95ms, 30) == zero + 127'333'333ns);

  dashboard_present_meter meter;
  assert(!meter.record(zero));
  for (int i = 1; i <= 58; ++i) assert(!meter.record(zero + 16ms * i));
  const auto frame_sample = meter.record(zero + 1s);
  assert(frame_sample && frame_sample->fps == 59 && frame_sample->p95_ms == 16);
  assert(frame_sample->worst_ms == 72 && frame_sample->over_50ms == 1);
  meter.pause();
  assert(!meter.record(zero + 5min));
  assert(!meter.record(zero + 5min + 16ms));

  const std::deque<std::string> log_lines{"oldest", "middle", "newest"};
  char tail[80];
  copy_recent_log(log_lines, tail, sizeof(tail), 2);
  assert(std::string(tail) == "middle\nnewest\n");
  copy_recent_log(log_lines, tail, 8, log_lines.size());
  assert(std::string(tail) == "newest\n");
  copy_recent_log(log_lines, tail, 5, log_lines.size());
  assert(std::string(tail) == "newe");

  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  auto temp =
      std::filesystem::temp_directory_path() / ("dashboard-motion-" + std::to_string(stamp));
  std::filesystem::create_directory(temp);
  store_root = temp.string();
  Config source;
  editor.open();
  for (int id = 1; id < background_count; id++) {
    editor.move(1);
    assert(session.draft.effect == id);
  }
  session.cancel();
  assert(session.current() == source && !std::filesystem::exists(slot_path(0)));
  editor.open();
  editor.select_tab(1);
  for (int id = 0; id < interaction_count; id++) {
    editor.cursor = id;
    editor.activate(1, true);
  }
  assert(session.draft.flags == (1 << interaction_count) - 1);
  editor.select_tab(4);
  editor.cursor = 4;
  editor.activate(1, true);
  Config slot;
  assert(read_config(1, slot) && slot == session.draft);
  editor.cursor = int(editor.rows().size()) - 2;
  editor.activate(1, true);
  assert(!session.editing && read_config(0, slot) && session.applied == slot);
  auto previous = session.applied;
  std::ofstream(slot_path(0)) << "TiramisuMotion 1\n999\n";
  assert(!read_config(0, slot) && slot == previous);
  editor.open();
  editor.select_tab(3);
  for (int effect : {pixels, dither, particles, vortex}) {
    session.draft.effect = effect;
    const auto rows = editor.rows();
    const auto has_field = [&](auto member) {
      return std::any_of(rows.begin(), rows.end(), [&](const Row& row) {
        return row.action == Action::field && fields[row.index].member == member;
      });
    };
    const bool pixel_grid = effect == pixels || effect == dither;
    assert(has_field(&Config::frequency) == pixel_grid);
    assert(has_field(&Config::pixel) == pixel_grid);
    assert(has_field(&Config::density) == !pixel_grid);
  }
  system_reduced = true;
  assert(reduced());
  for (int id = 0; id < interaction_count; id++) assert(!enabled(Interaction(id)));
  system_reduced = false;
  session.draft.reduced = 1;
  for (int id = 0; id < interaction_count; id++) assert(!enabled(Interaction(id)));
  Spring a, b;
  for (int i = 0; i < 30; i++) a.step(1, 1.f / 30, source);
  for (int i = 0; i < 120; i++) b.step(1, 1.f / 120, source);
  assert(std::abs(a.pos - b.pos) < .002f && std::abs(1 - b.pos) < .002f);
  Flow fluid;
  for (int i = 0; i < 600; i++) fluid.tick(1.f / 30, i / 30.f, .5f + .4f * std::sin(i * .1f), .5f);
  assert(std::abs(fluid.cells[40].x) + std::abs(fluid.cells[40].y) > .002f);
  for (auto cell : fluid.cells)
    assert(std::isfinite(cell.x) && std::abs(cell.x) < 4 && std::isfinite(cell.y) &&
           std::abs(cell.y) < 4);
  std::filesystem::remove_all(temp);
  std::cout << "20 backgrounds, 20 flags, draft/cancel/apply, preset persistence, invalid file, "
               "reduced motion, spring, fluid, Xbox background budgets, present pacing and log tail passed\n";
}
