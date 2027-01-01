// tiramisu/tests/test_ui_controller.cpp
// Automated regression tests for controller-first UI overhaul:
//   1. Launch Failed modal: default Dismiss focus, B/A dismiss, L/R button focus
//      cycling, focus trap, and game selection focus restoration.
//   2. Settings two-zone navigation: 100% reachability of all 64 rows (0..63,
//      including previously orphaned row 28 "Play startup animation"), sidebar
//      category navigation + Reset Defaults reachability, automatic viewport
//      scrolling across 15-row Display section, and B back-out semantics.
//   3. Responsive D-pad & left-stick repeater: 0-frame immediate press, 360ms
//      initial delay, 100ms repeat cadence, clean direction-change reset,
//      D-pad priority over stick drift, stick deadzone + hysteresis (no
//      chatter), and dominant-axis cardinal lock (no diagonal double-fire).
#include "../src/host/ui_controller.h"
#include "../src/host/ui_sfx.h"

#include "../src/host/dashboard_console.h"
#include "../src/host/dashboard_art_budget.h"
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <set>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                 \
  do {                                                   \
    if (cond) {                                          \
      ++g_pass;                                          \
    } else {                                             \
      ++g_fail;                                          \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__); \
    }                                                    \
  } while (0)

// Capture the actual UI mixer input without an XAudio device.
namespace longan {
static dashboard_preferences test_prefs{};
static std::vector<int16_t> captured;
static float gain;
dashboard_preferences dashboard_preferences_get() { return test_prefs; }
void audio_play_pcm_chunk(uint64_t, const void* pcm, uint32_t bytes,
                          uint32_t rate, uint32_t channels, uint32_t bps, float volume) {
  CHECK(rate==48000 && channels==2 && bps==2, "audio test sends stereo PCM16");
  const auto* data=static_cast<const int16_t*>(pcm);
  captured.assign(data,data+bytes/sizeof(int16_t));
  gain=volume;
}
}

static void test_audio_tool() {
  using namespace longan;
  test_prefs.menu_volume=50;
  CHECK(ui_sfx_stereo_check() && std::abs(gain-.21f)<.001f, "audio test respects volume");
  bool left=false, right=false, bleed=false;
  for (size_t i=0;i+1<captured.size();i+=2) {
    if (i<48000) {
      left |= captured[i]!=0;
      bleed |= captured[i+1]!=0;
    } else {
      right |= captured[i+1]!=0;
      bleed |= captured[i]!=0;
    }
  }
  CHECK(left && right && !bleed, "left and right play separately in order");
  captured.clear();
  test_prefs.sounds=2;
  CHECK(!ui_sfx_stereo_check() && captured.empty(), "silent pack stays silent");
  test_prefs.sounds=0;
  test_prefs.menu_volume=0;
  CHECK(!ui_sfx_stereo_check() && captured.empty(), "zero volume stays silent");
}

static void test_launch_failure_modal() {
  using namespace longan;
  launch_failure_modal_nav m;
  CHECK(!m.is_open(), "modal starts closed");

  // Opening defaults focus to Dismiss (Close) and remembers selected game.
  m.open(5);
  CHECK(m.is_open(), "modal opens");
  CHECK(m.focused() == launch_failure_btn::dismiss, "default focus is Dismiss");
  CHECK(m.restore_game_index() == 5, "remembers game index for focus restore");

  // Pressing A immediately dismisses safely (no accidental retry loop).
  CHECK(m.activate() == launch_failure_action::dismiss, "A on default Dismiss closes modal");
  CHECK(!m.is_open(), "modal closed after A on Dismiss");
  CHECK(m.restore_game_index() == 5, "restored game index preserved after dismiss");

  // Re-open, navigate L/R across Dismiss -> Retry -> View log, verify clamping.
  m.open(2);
  CHECK(!m.move(-1), "cannot move left past Dismiss");
  CHECK(m.move(1), "move right -> Retry");
  CHECK(m.focused() == launch_failure_btn::retry, "focused on Retry");
  CHECK(m.activate() == launch_failure_action::retry, "A on Retry returns retry");
  CHECK(m.move(1), "move right -> View log");
  CHECK(m.focused() == launch_failure_btn::view_log, "focused on View log");
  CHECK(!m.move(1), "cannot move right past View log");
  CHECK(m.activate() == launch_failure_action::view_log, "A on View log returns view_log");
  CHECK(m.shortcut_view_log() == launch_failure_action::view_log, "X shortcut opens view_log");

  // Pressing B ALWAYS dismisses regardless of which button is focused.
  CHECK(m.back() == launch_failure_action::dismiss, "B always dismisses modal");
  CHECK(!m.is_open(), "modal closed after B");
  CHECK(m.restore_game_index() == 2, "restored game index preserved after B");
  CHECK(m.back() == launch_failure_action::none, "B on closed modal is a no-op");
}

static void test_settings_100pct_reachability_and_scroll() {
  using namespace longan;

  // Verify exact bijection: every row 0..63 appears in exactly one section.
  std::array<int, k_settings_total_rows> seen{};
  int total_listed = 0;
  for (int s = 0; s < k_settings_section_count; ++s) {
    const auto& sec = k_settings_section_defs[s];
    CHECK(sec.row_count > 0 && sec.row_count <= 16, "section row count valid");
    for (int r = 0; r < sec.row_count; ++r) {
      const int id = sec.rows[r];
      CHECK(id >= 0 && id < k_settings_total_rows, "row id in bounds 0..63");
      if (id >= 0 && id < k_settings_total_rows) ++seen[id];
      ++total_listed;
    }
  }
  CHECK(total_listed == k_settings_total_rows, "all 64 settings listed across sections");
  for (int id = 0; id < k_settings_total_rows; ++id) {
    CHECK(seen[id] == 1, "each setting row 0..63 appears exactly once (incl. row 28)");
  }

  // Walk EVERY single setting AND Reset Defaults using ONLY D-pad + A + B!
  settings_nav_state nav;
  nav.set_visible_rows(7);
  nav.select_section(0, false);  // start in sidebar at Input

  CHECK(nav.step_vertical(-1)==settings_nav_action::none &&
        nav.step_horizontal(-1,false)==settings_nav_action::none, "top left does not wrap");
  std::set<int> visited_rows;
  for (int s = 0; s < k_settings_section_count; ++s) {
    CHECK(nav.in_sidebar(), "in sidebar before entering section");
    CHECK(nav.active_section() == s, "sidebar aligned with section");
    CHECK(nav.activate() == settings_nav_action::moved, "A opens the focused tile");
    CHECK(!nav.in_sidebar(), "now in rows zone");

    const auto& sec = k_settings_section_defs[s];
    for (int r = 0; r < sec.row_count; ++r) {
      visited_rows.insert(nav.selected_row_id());
      // Verify selected slot is ALWAYS inside visible viewport [scroll, scroll + vis)
      CHECK(nav.row_slot() >= nav.scroll_offset(), "focused row >= scroll_offset");
      CHECK(nav.row_slot() < nav.scroll_offset() + nav.visible_rows(),
            "focused row < scroll_offset + visible_rows");
      CHECK(nav.activate() == settings_nav_action::activate_row, "row activatable with A");
      if (r + 1 < sec.row_count) {
        CHECK(nav.step_vertical(1) == settings_nav_action::moved, "Down advances row");
      }
    }
    // Display has 15 rows -> verify it actually scrolled to the bottom
    if (s == 1) {
      CHECK(nav.scroll_offset() == 15 - 7, "Display section scrolled to bottom (offset 8)");
      // Walk back up to slot 0 and verify scroll returns to 0
      for (int r = sec.row_count - 1; r > 0; --r) nav.step_vertical(-1);
      CHECK(nav.scroll_offset() == 0, "Display section scrolled back to top (offset 0)");
    }

    CHECK(nav.back()==settings_nav_action::moved && nav.in_sidebar() &&
          nav.sidebar_index()==s, "B returns to the same tile");
    if (s==3) {
      CHECK(nav.step_horizontal(1,false)==settings_nav_action::none, "right edge does not wrap");
      CHECK(nav.step_vertical(1)==settings_nav_action::moved && nav.on_reset_button(),
            "Down moves to the same column on row two");
      CHECK(nav.step_vertical(1)==settings_nav_action::none, "bottom edge does not wrap");
      for(int i=0;i<3;++i)
        CHECK(nav.step_horizontal(-1,false)==settings_nav_action::moved, "Left moves across row two");
    } else {
      CHECK(nav.step_horizontal(1,false)==settings_nav_action::moved, "Right moves one tile");
    }
  }

  CHECK(static_cast<int>(visited_rows.size()) == k_settings_total_rows,
        "100% of all 64 settings reached via D-pad");

  // After the 7th section, Right landed directly on Reset Defaults (index 7)!
  CHECK(nav.on_reset_button(), "D-pad reaches Reset Defaults button in sidebar");
  CHECK(nav.activate() == settings_nav_action::reset_defaults,
        "A on Reset Defaults triggers reset_defaults");

  // Left on non-adjustable row returns to sidebar; L/R on adjustable row edits value.
  nav.select_section(0, true);
  CHECK(nav.step_horizontal(-1, true) == settings_nav_action::adjust_left,
        "Left on adjustable row returns adjust_left");
  CHECK(nav.step_horizontal(1, true) == settings_nav_action::adjust_right,
        "Right on adjustable row returns adjust_right");
  CHECK(nav.step_horizontal(-1, false) == settings_nav_action::moved && nav.in_sidebar(),
        "Left on bool/action row returns focus to sidebar");

  // B from sidebar exits Settings to Home
  CHECK(nav.back() == settings_nav_action::exit_to_home, "B in sidebar exits to Home");
}

static void test_dpad_and_stick_repeater() {
  using namespace longan;
  gamepad_nav_repeater r;

  // 1. Immediate 0-frame edge response on D-pad press
  auto p0 = r.poll(1000, false, true, false, false, 0, 0, 15);
  CHECK(p0.down && !p0.up && !p0.left && !p0.right, "immediate pulse on initial D-pad press");

  // 2. No repeat before 360ms initial delay
  auto p1 = r.poll(1359, false, true, false, false, 0, 0, 15);
  CHECK(!p1.any(), "no repeat at 359ms");

  // 3. First repeat fires at 360ms
  auto p2 = r.poll(1360, false, true, false, false, 0, 0, 15);
  CHECK(p2.down, "first repeat fires at 360ms");

  // 4. Steady repeat every 100ms
  CHECK(!r.poll(1459, false, true, false, false, 0, 0, 15).any(), "no repeat at +99ms");
  CHECK(r.poll(1460, false, true, false, false, 0, 0, 15).down, "steady repeat fires at +100ms");

  // 5. Instant direction-change reset (Down -> Right fires immediately)
  auto p_chg = r.poll(1470, false, false, false, true, 0, 0, 15);
  CHECK(p_chg.right && !p_chg.down, "direction change fires immediately");
  CHECK(!r.poll(1600, false, false, false, true, 0, 0, 15).any(),
        "direction change reset initial 360ms delay");

  // Release
  CHECK(!r.poll(1610, false, false, false, false, 0, 0, 15).any(), "release returns idle");

  // 6. Left-stick drift rejection + hysteresis (no chatter around threshold)
  CHECK(!r.poll(2000, false, false, false, false, 8000, -9000, 15).any(),
        "mild stick drift rejected");
  auto s_eng = r.poll(2050, false, false, false, false, 20000, 0, 15);
  CHECK(s_eng.right, "strong stick push right engages");
  // Wobble down to 13000 (below engage 14000, above release ~9100): stays latched, no chatter!
  CHECK(!r.poll(2100, false, false, false, false, 13000, 0, 15).any(),
        "stick wobble inside hysteresis band does not release/chatter");
  // Drop below release (5000) -> releases cleanly
  CHECK(!r.poll(2150, false, false, false, false, 5000, 0, 15).any(),
        "stick below release threshold releases cleanly");

  // 7. Dominant-axis cardinal lock: diagonal stick push NEVER double-fires!
  auto s_diag = r.poll(2200, false, false, false, false, 22000, 26000, 15);
  CHECK(s_diag.up && !s_diag.right && !s_diag.left && !s_diag.down,
        "diagonal stick push fires only dominant cardinal axis");

  // 8. D-pad strict priority over left-stick drift/deflection
  auto d_prio = r.poll(2250, false, false, true, false, 28000, 28000, 15);
  CHECK(d_prio.left && !d_prio.up && !d_prio.right,
        "D-pad strictly overrides left stick");
}

static void test_tool_grid() {
  using namespace longan;
  std::set<tool_action> seen;
  for (int i=0;i<tool_count;++i) {
    CHECK(tool_index(tool_catalog[i].action)==i,"back restores the action tile");
    CHECK(seen.insert(tool_catalog[i].action).second,"tool actions are unique");
    CHECK(tool_neighbor(i,tool_count,true,-1,0)==(i%3?i-1:i),"left stays on row");
    CHECK(tool_neighbor(i,tool_count,true,1,0)==(i%3==2?i:i+1),"right stays on row");
    CHECK(tool_neighbor(i,tool_count,true,0,1)==(i<tool_count-3?i+3:i),"down stays in column");
    CHECK(tool_neighbor(i,tool_count,true,0,-1)==(i>=3?i-3:i),"up stays in column");
    CHECK(tool_neighbor(i,tool_count,false,1,0)==i,"mods ignore horizontal input");
    CHECK(tool_neighbor(i,tool_count,false,0,1)==std::min(i+1,tool_count-1),"mods advance one row");
  }
}

static void test_title_preview() {
  longan::title_preview preview;
  for (int fps : {30, 60, 120}) {
    CHECK(preview.update(2, 5, .5f) == 2, "first hover cannot flash a new title");
    for (int i = 0; i < fps / 5; ++i) preview.update(2, 5, 1.f / fps);
    CHECK(preview.update(2, 5, 0) == 5, "settled pointer previews the hovered game");
    CHECK(preview.update(2, 6, .01f) == 2, "switching tiles clears stale artwork");
    CHECK(preview.update(2, -1, .01f) == 2, "leaving tiles restores the selected game");
    CHECK(preview.update(4, -1, .01f) == 4, "controller selection appears immediately");
  }
}

static void test_vertical_games() {
  using namespace longan;
  CHECK(game_neighbor(0, 0, 0, 1) == 0, "empty library stays put");
  CHECK(game_neighbor(3, 16, 1, 0) == 3, "right edge does not page sideways");
  CHECK(game_neighbor(4, 16, -1, 0) == 4, "left edge stays in row");
  CHECK(game_neighbor(3, 16, 0, 1) == 7, "down keeps the same column");
  CHECK(game_neighbor(7, 16, 0, -1) == 3, "up restores the previous row");
  CHECK(game_neighbor(7, 10, 0, 1) == 9, "short final row clamps to last cover");
  CHECK(game_neighbor(8, 10, 0, 1) == 8, "down cannot drift sideways at the end");
  CHECK(game_neighbor(2, 10, 0, -1) == 2, "up cannot drift sideways at the top");
  row_scroll scroll;
  scroll.advance(1, .08f, false);
  const float halfway = scroll.position;
  CHECK(halfway > 0 && halfway < 1, "scroll animates through intermediate rows");
  scroll.advance(2, 0, false);
  CHECK(scroll.position == halfway, "fast repeats preserve the visible position");
  scroll.advance(2, .24f, false);
  CHECK(scroll.position == 2, "scroll settles on the requested row");
  scroll.advance(0, .02f, true);
  CHECK(scroll.position == 0, "reduced motion snaps immediately");
  for (auto [w,h] : {std::array{460.f,215.f}, std::array{616.f,353.f},
                      std::array{600.f,900.f}, std::array{1920.f,620.f}}) {
    const auto fit = fit_cover(324, 152, w, h);
    CHECK(fit.x >= -.001f && fit.y >= -.001f && fit.x + fit.w <= 324.001f &&
          fit.y + fit.h <= 152.001f, "all four edges remain inside the card");
    CHECK(std::abs(fit.w / fit.h - w / h) < .001f, "artwork keeps its aspect ratio");
    CHECK(fit.x < .001f || fit.y < .001f, "artwork fills the limiting dimension");
  }
}

static void test_home_lineup() {
  using namespace longan;
  struct Game { std::string name; };
  std::vector<Game> library;
  std::vector<std::string> history;
  home_lineup home;
  home.rebuild(library, history);
  CHECK(home.count == 0 && home.move(0, 0, 1) == 0, "empty Home stays at Transfer");
  for (int n = 1; n <= 37; ++n) {
    library.push_back({std::to_string(n)});
    home.rebuild(library, history);
    CHECK(home.count == std::min(n, 8), "Home stays capped at two rows");
    CHECK(home.recent_count == 0, "no invented play history");
    CHECK(home.move(0, 0, 1) == (n > 4 ? 4 : 0), "second row only if available");
    const int last = home.count - 1;
    CHECK(home.move(last, 0, 1) == last, "repeated Down cannot expose row three");
    CHECK(home.move(last, 1, 0) == last, "end of shelf cannot wrap");
  }
  for (int n = 1; n <= 14; ++n) remember_game(history, std::to_string(n));
  remember_game(history, "11");
  CHECK(history.size() == 8 && history.front() == "11", "replays move to front without duplicates");
  remember_game(history, "not installed");
  remember_game(history, "");
  remember_game(history, "bad\nname");
  home.rebuild(library, history);
  CHECK(home.recent_count == 7, "offline games are skipped");
  CHECK(home.games[0] == 10 && home.games[7] == 0, "unplayed installed games fill open slots");
  CHECK(home.row(10) == 0 && home.row(0) == 1, "use Home position rather than Library index");
  CHECK(home.move(10, 0, 1) == home.games[4], "down follows visible column after reordering");
  CHECK(home.move(home.games[4], 0, -1) == 10, "up returns to the same game");
  CHECK(home.move(10, 1, 0) == 13, "right follows recency order");
  CHECK(game_neighbor(10, int(library.size()), 0, 1) == 14, "Library retains its own order");
  library.erase(library.begin());
  home.rebuild(library, history);
  CHECK(home.games[0] == 9 && library[home.games[0]].name == "11", "rescan remaps launch index");
  CHECK(home.slot(36) == -1, "unlisted games do not alias a visible slot");
}

static void test_console() {
  using namespace longan;
  console_state ui;
  for (auto page : {console_page::manage, console_page::sources}) {
    ui.show(page);
    CHECK(ui.drawer() && ui.count()==5 && !ui.move(0,-1), "library panel opens at the first action");
    for (int i=1;i<5;++i) ui.move(0,1);
    CHECK(ui.focus==4 && !ui.move(0,1), "last library action never wraps");
    ui.back();
    CHECK(!ui.open() && !ui.drawer(), "back dismisses the library panel");
  }
  for (int id : {1,2,14,15,16,18,24,32,36,44,49,50,54,55}) {
    const auto r=slider_range(id);
    CHECK(r.high>r.low && r.value_at(-.1f)==r.low && r.value_at(1.1f)==r.high, "slider endpoints");
    int previous=r.low;
    for (int i=0;i<=100;++i) {
      const int value=r.value_at(i*.01f);
      CHECK(value>=previous && value<=r.high,"slider values increase within range");
      previous=value;
    }
  }
  CHECK(slider_range(14).value_at(.5f)==4608 && slider_range(44).value_at(.52f)==35,
        "memory and dimming snap to supported steps");
  for (int i=0;i<890;++i) ui.advance(1.f/60,true,false);
  CHECK(!ui.fade, "Home stays interactive until 15 seconds");
  for (int i=0;i<80;++i) ui.advance(1.f/60,true,false);
  CHECK(ui.fade==1 && ui.wake() && !ui.wake(), "only the wake press is consumed");
  for (int i=0;i<200;++i) ui.advance(.1f,true,false,30);
  CHECK(!ui.fade,"longer gallery delay survives original threshold");
  for (int i=0;i<120;++i) ui.advance(.1f,true,false,30);
  CHECK(ui.fade==1 && ui.wake(),"custom gallery delay activates");
  ui.show(console_page::guide);
  ui.recent_count=3;
  for (int i=0;i<1100;++i) ui.advance(1.f/60,true,false);
  CHECK(!ui.fade && ui.count()==9, "guide inhibits idle and supports three recent games");
  ui.show(console_page::power);
  ui.back();
  CHECK(ui.focus==8 && !ui.move(0,1), "guide restores last selection");
  ui.show(console_page::framing);
  for (int i=0;i<15;++i) ui.move(-1,1);
  CHECK(ui.draft.x==0 && ui.draft.y==100, "crop focus remains in bounds");
  ui.back();
  CHECK(ui.page==console_page::game && ui.focus==2 && ui.count()==5, "media hidden without an ID; collection actions remain");
  ui.media=true;
  CHECK(ui.move(1,0) && ui.focus==3,"valid title has media");
  ui.close();
  ui.advance(.03f,false,true);
  CHECK(!ui.open() && !ui.fade,"close and disable idle");
  bool fits=true;
  for (int x : {0,50,100}) for (int y : {0,50,100})
    for (int h : {620,1080,2880}) for (int f=0;f<1200;++f) {
      auto box=crop_art(1920,float(h),1440,810,x,y,true,f*.1f,-1,1);
      fits &= box.left>=0 && box.top>=0 && box.right<=1920 && box.bottom<=h &&
              std::abs((box.right-box.left)/(box.bottom-box.top)-16.f/9)<.001f;
    }
  CHECK(fits,"all animated crops preserve aspect and stay inside the art");
  uint8_t pix[] = {2,10,235,255};
  CHECK(artwork_color(pix,1,1)>>16==255,"accent uses decoded BGRA ordering");
  title_history log;
  log.begin("Test",500);
  log.tick(1550,true);
  log.tick(2600,false);
  log.tick(8800,true);
  log.tick(9800,true);
  CHECK(log.titles["Test"].seconds==2,"play time excludes hidden and suspended frames");
  // A user upgrading from 0.2.68 should keep their framing and play history.
  const auto folder=std::filesystem::temp_directory_path() /
      ("tiramisu-history-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const bool created=std::filesystem::create_directory(folder);
  CHECK(created,"create isolated history fixture");
  if (created) {
    const auto file=(folder/"history.txt").string();
    std::ofstream(file) << R"("Hollow Knight" 34 76 48240 17 1 2 "First steps")" << '\n';
    title_history previous;
    previous.load(file);
    auto& entry=previous.titles["Hollow Knight"];
    CHECK(entry.seconds==48240 && entry.sessions==17 && !entry.favorite &&
          !entry.collection && !entry.last_played,"legacy history gets neutral collection defaults");
    entry.favorite=true;
    entry.collection=1;
    entry.last_played=1797552000;
    CHECK(previous.save(),"replace legacy history");
    title_history upgraded;
    upgraded.load(file);
    const auto& saved=upgraded.titles["Hollow Knight"];
    CHECK(saved.favorite && saved.collection==1 && saved.last_played==1797552000 &&
          saved.seconds==48240 && saved.sessions==17 && saved.latest=="First steps" &&
          saved.x==34 && saved.y==76,"history survives adding a favorite to Up next");
    std::filesystem::remove(file);
    std::filesystem::remove(folder);
  }
  struct title { std::string name; };
  const std::vector<title> games{{"Hades"},{"Celeste"},{"Hollow Knight"},{"Cuphead"},{"Fez"}};
  const std::vector<std::string> recent{"Hades","Cuphead"};
  log.titles["Hades"].favorite=true;
  log.titles["Hollow Knight"].collection=1;
  library_catalog browser;
  CHECK(browser.rebuild(games,log.titles,recent,0)==0 && browser.game(0)==1,
        "alphabetic browsing preserves the selected install index");
  browser.key(2);
  CHECK(browser.rebuild(games,log.titles,recent,3)==0 && browser.count()==1,
        "favorites update the selection to a visible game");
  browser.key(3);
  browser.query="hOLLOW";
  CHECK(browser.rebuild(games,log.titles,recent,0)==2, "search combines with collection");
  browser.key(4);
  browser.rebuild(games,log.titles,recent,2);
  CHECK(browser.count()==0 && browser.slot(2)==-1, "empty result excludes the old selection");
  browser.key(9);
  browser.key(1);
  browser.rebuild(games,log.titles,recent,0);
  CHECK(browser.game(0)==0 && browser.game(1)==3,"older recent installs stay in order");
  browser.query="caf\xC3\xA9";
  browser.erase();
  CHECK(browser.query=="caf", "erase removes an entire UTF-8 character");
  ui.show(console_page::find);
  for(int i=0;i<50;++i) for(int dx=-1;dx<=1;++dx) for(int dy=-1;dy<=1;++dy) {
    const auto next=library_catalog::neighbor(i,dx,dy);
    CHECK(next>=0 && next<ui.count(),"find keyboard has bounded focus");
  }
}

static void test_appearance_pages() {
  using namespace longan;
  settings_nav_state nav;
  int expected=0;
  for (int p=0;p<int(appearance_pages.size());++p) {
    const auto page=appearance_pages[p];
    nav.open_appearance_page(p);
    CHECK(nav.active_section()==appearance_section && !nav.in_sidebar() &&
          nav.row_slot()==expected, "appearance jump focuses first row");
    for (;expected<page.end;++expected) {
      CHECK(appearance_page_at(nav.row_slot())==p && nav.row_slot()==expected, "D-pad reaches each page row");
      nav.step_vertical(1);
    }
    if (p<2) CHECK(appearance_page_at(nav.row_slot())==p+1,"Down crosses to next panel");
  }
  CHECK(expected==13 && nav.selected_row_id()==46,"short startup is the last setting");
  nav.open_appearance_page(1);
  nav.step_vertical(-1);
  CHECK(nav.selected_row_id()==24 && appearance_page_at(nav.row_slot())==0,"Up returns to brightness");
  nav.sync_to_row_id(44);
  CHECK(appearance_page_at(nav.row_slot())==1,"direct navigation shows game art");
  nav.back();
  CHECK(nav.in_sidebar() && nav.active_section()==appearance_section,"back to Appearance");
}

static void test_dashboard_art_limits() {
  using namespace longan;
  using gen=xbox_console_generation;
  struct slot { uint64_t last_used; };
  for (auto target : {gen::xbox_one,gen::xbox_one_s,gen::xbox_one_x,
                      gen::xbox_series_s,gen::xbox_series_x,gen::unknown}) {
    const auto budget=dashboard_art_budget(target);
    art_clock clock;
    std::unordered_map<int,slot> entries;
    unsigned retired=0;
    bool valid=true;
    for (unsigned frame=0;frame<300;++frame) {
      clock.begin(frame*16,budget);
      for (unsigned i=0;i<budget.uploads;++i) valid &= clock.admit();
      valid &= !clock.admit();
      for (unsigned item=0;item<16;++item) entries[frame*4+item]={clock.frame};
      trim_dashboard_art(entries,budget.covers,clock.frame,[&](slot& s){
        valid &= s.last_used<clock.frame;
        ++retired;
      });
      valid &= entries.size()<=budget.covers && entries.count(frame*4+15);
    }
    CHECK(valid && retired+entries.size()==1212,"retirement protects visible art and bounds residency");
    std::unordered_map<int,slot> heroes{{0,{2}},{1,{1}},{2,{3}}};
    trim_dashboard_art(heroes,2,3,[](slot&){});
    CHECK(!heroes.count(1) && heroes.size()==2,"evict oldest unused art first");
    trim_dashboard_art(heroes,0,3,[](slot&){});
    CHECK(heroes.size()==1 && heroes.count(2),"allow current draw to finish before reclaiming");
  }
}

static void test_legacy_capsule_card_detection() {
  CHECK(cover_art_is_legacy_capsule_card(616, 353),
        "a 616x353 Steam main capsule cached as a card is legacy");
  CHECK(!cover_art_is_legacy_capsule_card(460, 215),
        "the 460x215 header is the current card art");
  CHECK(!cover_art_is_legacy_capsule_card(300, 450),
        "a 600x900 portrait is not a legacy card");
  CHECK(!cover_art_is_legacy_capsule_card(1232, 706),
        "a larger image with the capsule aspect is left alone");
  CHECK(!cover_art_is_legacy_capsule_card(0, 0), "empty dimensions are not legacy");
  // The shelf tile is about 2.14:1 like the header; the capsule is 1.745:1
  // and is pillarboxed, which is where the duplicated side bars showed.
  const auto capsule = fit_cover(432, 202, 616, 353);
  const auto header = fit_cover(432, 202, 460, 215);
  CHECK(capsule.x > 30.f, "legacy capsule is pillarboxed on the shelf tile");
  CHECK(header.x < 1.f && header.y < 1.f, "header art fills the shelf tile");
}

int main() {
  test_legacy_capsule_card_detection();
  test_audio_tool();
  test_appearance_pages();
  test_dashboard_art_limits();
  test_console();
  test_home_lineup();
  test_vertical_games();
  test_title_preview();
  test_tool_grid();
  test_launch_failure_modal();
  test_settings_100pct_reachability_and_scroll();
  test_dpad_and_stick_repeater();
  printf("test_ui_controller: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
