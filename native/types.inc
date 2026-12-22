
#line 18 "ui.h"
struct ui_game {
  std::wstring name;
  std::wstring exe;
  std::wstring meta;         // e.g. input mode / appid
  std::wstring engine_type;  // Direct3D 11 | Vulkan | Unity | Mono / FNA | ...
  std::string key_utf8;      // UTF-8 game key for cover_art lookup
  bool is_external = false;
  bool win32_readable = true;
  std::wstring source_badge; // e.g. L"USB E: · NTFS" or L"Internal SSD"
  std::wstring mod_badge;    // e.g. L"Mods: 2 active (default)" or L"Mods: vanilla"
};

struct ui_usb_item {
  std::wstring id;
  std::wstring name;
  std::wstring drive_badge;  // e.g. L"E: · NTFS"
  std::wstring kind;         // L"Folder" | L"ZIP" | L"ISO"
  std::wstring size_str;
  bool win32_readable = true;
  bool installed_internal = false;
};


#line 189 "ui.h"
struct ui_setting {
  wchar_t label[64];
  wchar_t value[64];
  bool is_bool;
  bool is_choice;
  bool is_int;
};

#line 277 "ui_controller.h"
inline constexpr int k_title_background_row = 39;
// Controller remap rows, appended so existing row ids never renumber.
// Button map and invert-X are profile/web-only (no TV text editor).
inline constexpr int k_pad_swap_sticks_row = 40;
inline constexpr int k_pad_invert_ly_row = 41;
inline constexpr int k_pad_invert_ry_row = 42;
inline constexpr int k_pad_swap_triggers_row = 43;
inline constexpr int k_pad_trigger_threshold_row = 44;
inline constexpr int k_pad_deadzone_row = 45;
inline constexpr int k_pad_sensitivity_row = 46;
inline constexpr int k_settings_total_rows = k_pad_sensitivity_row + 1;
inline constexpr int k_settings_section_count = 7;
inline constexpr int k_settings_reset_sidebar_idx = k_settings_section_count;  // 7
inline constexpr int k_settings_sidebar_item_count = k_settings_section_count + 1;  // 8

struct settings_section_def {
  const wchar_t* title;
  const wchar_t* description;
  int row_count;
  std::array<int, 16> rows;
};

inline constexpr std::array<settings_section_def, k_settings_section_count>
    k_settings_section_defs = {{
        {L"Input",
         L"Default controls, cursor speed and controller response.",
         12,
         {0, 1, 2, 3, 15, k_pad_swap_sticks_row, k_pad_invert_ly_row,
          k_pad_invert_ry_row, k_pad_swap_triggers_row,
          k_pad_trigger_threshold_row, k_pad_deadzone_row,
          k_pad_sensitivity_row}},
        {L"Display",
         L"Frame pacing, render scale, TFX upscaling, streaming and overlays.",
         15,
         {12, 13, 18, 19, 29, 30, 31, 32, 33, 34, 35, 36, 37, 9, 10}},
        {L"Appearance",
         L"Choose a theme and how your games appear on Home and Library.",
         7,
         {22, 23, 25, k_title_background_row, 24, 26, 28}},
        {L"Audio",
         L"Audio buffer latency and FMOD decoding options.",
         2,
         {16, 20}},
        {L"Console",
         L"Steam linking, LAN dashboard, updates and in-game menu.",
         4,
         {7, 8, 11, 27}},
        {L"Compatibility",
         L"Guest Windows personality, memory budget and shader cache.",
         5,
         {4, 5, 6, 14, 17}},
        {L"Help & Feedback",
         L"Send feedback or manage anonymous crash and launch reports.",
         2,
         {38, 21}},
    }};

enum class settings_focus_zone : int {
  sidebar = 0,
  rows = 1,
};

enum class settings_nav_action : int {
  none = 0,
  moved = 1,
  adjust_left = 2,
  adjust_right = 3,
  activate_row = 4,
  reset_defaults = 5,
  exit_to_home = 6,
};

class settings_nav_state {
 public:
  settings_focus_zone zone() const { return zone_; }
  bool in_sidebar() const { return zone_ == settings_focus_zone::sidebar; }
  int sidebar_index() const { return sidebar_idx_; }
  bool on_reset_button() const {
    return zone_ == settings_focus_zone::sidebar &&
           sidebar_idx_ == k_settings_reset_sidebar_idx;
  }
  int active_section() const { return active_section_; }
  int row_slot() const { return row_slot_; }
  int scroll_offset() const { return scroll_offset_; }
  int visible_rows() const { return visible_rows_; }

  int selected_row_id() const {
    const auto& sec = k_settings_section_defs[active_section_];
    const int slot = std::clamp(row_slot_, 0, sec.row_count - 1);
    return sec.rows[slot];
  }

  void set_visible_rows(int vis) {
    visible_rows_ = std::max(1, vis);
    clamp_scroll();
  }

  void select_section(int sec_idx, bool focus_rows = false) {
    active_section_ = std::clamp(sec_idx, 0, k_settings_section_count - 1);
    sidebar_idx_ = active_section_;
    row_slot_ = 0;
    scroll_offset_ = 0;
    zone_ = focus_rows ? settings_focus_zone::rows : settings_focus_zone::sidebar;
    clamp_scroll();
  }

  void sync_to_row_id(int row_id, bool focus_rows = true) {
    for (int s = 0; s < k_settings_section_count; ++s) {
      const auto& sec = k_settings_section_defs[s];
      for (int r = 0; r < sec.row_count; ++r) {
        if (sec.rows[r] == row_id) {
          active_section_ = s;
          sidebar_idx_ = s;
          row_slot_ = r;
          if (focus_rows) zone_ = settings_focus_zone::rows;
          clamp_scroll();
          return;
        }
      }
    }
  }

  void set_zone(settings_focus_zone z) {
    zone_ = z;
    if (z == settings_focus_zone::rows && sidebar_idx_ >= k_settings_section_count) {
      sidebar_idx_ = active_section_;
    }
    clamp_scroll();
  }

  settings_nav_action step_vertical(int dir) {
    if (dir == 0) return settings_nav_action::none;
    if (zone_ == settings_focus_zone::sidebar) {
      const int next = std::clamp(sidebar_idx_ + dir, 0, k_settings_sidebar_item_count - 1);
      if (next == sidebar_idx_) return settings_nav_action::none;
      sidebar_idx_ = next;
      if (sidebar_idx_ < k_settings_section_count) {
        active_section_ = sidebar_idx_;
        row_slot_ = 0;
        scroll_offset_ = 0;
      }
      clamp_scroll();
      return settings_nav_action::moved;
    }
    const auto& sec = k_settings_section_defs[active_section_];
    const int next = std::clamp(row_slot_ + dir, 0, sec.row_count - 1);
    if (next == row_slot_) return settings_nav_action::none;
    row_slot_ = next;
    clamp_scroll();
    return settings_nav_action::moved;
  }

  settings_nav_action step_horizontal(int dir, bool current_row_adjustable) {
    if (dir == 0) return settings_nav_action::none;
    if (zone_ == settings_focus_zone::sidebar) {
      if (dir > 0) {
        if (sidebar_idx_ >= k_settings_section_count) {
          sidebar_idx_ = active_section_;
        }
        zone_ = settings_focus_zone::rows;
        clamp_scroll();
        return settings_nav_action::moved;
      }
      return settings_nav_action::none;
    }
    // In rows zone:
    if (current_row_adjustable) {
      return (dir < 0) ? settings_nav_action::adjust_left : settings_nav_action::adjust_right;
    }
    if (dir < 0) {
      zone_ = settings_focus_zone::sidebar;
      sidebar_idx_ = active_section_;
      return settings_nav_action::moved;
    }
    return settings_nav_action::none;
  }

  settings_nav_action activate() {
    if (zone_ == settings_focus_zone::sidebar) {
      if (sidebar_idx_ == k_settings_reset_sidebar_idx) {
        return settings_nav_action::reset_defaults;
      }
      active_section_ = sidebar_idx_;
      zone_ = settings_focus_zone::rows;
      clamp_scroll();
      return settings_nav_action::moved;
    }
    return settings_nav_action::activate_row;
  }

  settings_nav_action back() {
    if (zone_ == settings_focus_zone::rows) {
      zone_ = settings_focus_zone::sidebar;
      sidebar_idx_ = active_section_;
      return settings_nav_action::moved;
    }
    return settings_nav_action::exit_to_home;
  }

  settings_nav_action cycle_section(int delta) {
    const int next = (active_section_ + delta + k_settings_section_count) %
                     k_settings_section_count;
    active_section_ = next;
    sidebar_idx_ = next;
    row_slot_ = 0;
    scroll_offset_ = 0;
    clamp_scroll();
    return settings_nav_action::moved;
  }

 private:
  void clamp_scroll() {
    const int count = k_settings_section_defs[active_section_].row_count;
    row_slot_ = std::clamp(row_slot_, 0, std::max(0, count - 1));
    const int max_scroll = std::max(0, count - visible_rows_);
    if (row_slot_ < scroll_offset_) scroll_offset_ = row_slot_;
    if (row_slot_ >= scroll_offset_ + visible_rows_)
      scroll_offset_ = row_slot_ - visible_rows_ + 1;
    scroll_offset_ = std::clamp(scroll_offset_, 0, max_scroll);
  }

  settings_focus_zone zone_ = settings_focus_zone::rows;
  int sidebar_idx_ = 0;
  int active_section_ = 0;
  int row_slot_ = 0;
  int scroll_offset_ = 0;
  int visible_rows_ = 7;
};

#line 207 "ui.cpp"
constexpr const wchar_t* k_setting_help[] = {
    L"Auto detects devices. Controller lets the keyboard act as a gamepad.",
    L"How fast the pointer moves with the stick.",
    L"How fast the controller scrolls through a page.",
    L"Feel rumble effects from supported games.",
    L"Reports this Windows version to guest apps.",
    L"Reports a Windows 11 build to compatible guest apps.",
    L"Enables write tracking for guest runtimes that request it.",
    L"Enables Steam account linking on the console.",
    L"Shows the transfer address and QR code on the TV.",
    L"Adds an FPS indicator to the on-screen overlay.",
    L"Shows runtime and console information on the TV.",
    L"Enables the Shift+Tab shortcut for the in-game menu.",
    L"Synchronizes presentation with the display refresh where supported.",
    L"Limits the runtime's target frame rate. Off removes the cap.",
    L"Limits the guest heap inside the console's available memory.",
    L"Ignores small stick movements around the controller's neutral position.",
    L"Sets the requested audio buffer duration.",
    L"Reuses compiled shaders in runtime paths that support caching.",
    L"Sets the render scale used by compatible runtime graphics paths.",
    L"Sets the texture preference used by compatible graphics paths.",
    L"Enables the runtime's FSB5 decoding path.",
    L"Sends anonymous crash codes and launch outcomes to help improve Tiramisu.",
    L"Chooses the dashboard color theme and background tint. Applies immediately.",
    L"Choose the backdrop behind the menus.",
    L"Adjust the brightness of the theme behind the menus.",
    L"Pause the theme without hiding game artwork.",
    L"Preview effects and save motion presets.",
    L"Checks GitHub for a newer Tiramisu release at startup and shows what changed.",
    L"Plays the startup animation when opening Tiramisu.",
    L"Enables TFX spatial upscaling (FSR 1 EASU+RCAS, integer, or RCAS-only) on D3D11 guests.",
    L"Selects TFX scaling path: auto, fsr1, integer (pixel-art), or rcas (native sharpen).",
    L"Sets the internal render resolution override when TFX upscaling is active (720p default).",
    L"Adjusts TFX RCAS sharpening intensity from 0 (soft) to 100 (maximum crispness).",
    L"Controls TFX Frame Generation per game: off (default), auto (adaptive), or on (forced).",
    L"Streams the game's video to a PC on the local network. Open the LAN address and /stream in OBS. Video only; audio comes later.",
    L"Sets the captured resolution. Native captures the display size; smaller sizes cost less bandwidth.",
    L"Sets the H.264 bitrate. Higher is sharper and needs more network headroom.",
    L"Sets the capture frame rate. Present follows the game's own frame rate.",
    L"Opens a form for feature requests and bug reports.",
    L"Show artwork when you focus or hover over a game. Off keeps your theme.",
    L"Games see the left and right sticks swapped. Per-title profiles can override.",
    L"Inverts the left stick vertical axis in games.",
    L"Inverts the right stick vertical axis in games (camera invert).",
    L"Games see LT and RT swapped.",
    L"Trigger pull below this reads as released; above it rescales. 0 is off.",
    L"Extra stick deadzone games see, for drift or games with none. 0 is off.",
    L"Stick sensitivity games see. 100 is unchanged.",
};
static_assert(std::size(k_setting_help) == k_settings_total_rows);

#line 570 "ui.cpp"
inline float sx(float v) { return v * (g_w / 1440.0f); }
inline float sy(float v) { return v * (g_h / 810.0f); }
inline float sc(float v) { return v * std::min(g_w / 1440.0f, g_h / 810.0f); }

#line 2955 "main.cpp"
const wchar_t* k_theme_choices[9] = {
    L"Champagne", L"Azure", L"Crimson", L"Emerald",
    L"Ultraviolet", L"Sunset", L"Sakura", L"Ghost", L"Graphite"};
const wchar_t* k_title_background_choices[] = {L"Off", L"Banner", L"Full screen"};
const wchar_t* k_bg_style_choices[8] = {
    L"Waves", L"Gradient", L"Solid", L"Aurora",
    L"Starfield", L"Particles", L"Plasma", L"Neon Grid"};

#line 136 "settings.h"
struct trt_theme_def {
  const char* name;
  float accent[3];
  float accent2[3];
  float champ_hi[3];
  float champ_lo[3];
  float glass[3];
  float glass2[3];
  float tint[3];
};

#line 1869 "settings.cpp"
const trt_theme_def k_themes[] = {
    {"Champagne",
     {0.875f, 0.812f, 0.788f},
     {0.788f, 0.710f, 0.682f},
     {0.905f, 0.855f, 0.835f},
     {0.796f, 0.725f, 0.702f},
     {0.110f, 0.118f, 0.149f},
     {0.165f, 0.176f, 0.220f},
     {1.00f, 0.97f, 0.94f}},
    {"Azure",
     {0.42f, 0.70f, 0.96f},
     {0.24f, 0.48f, 0.84f},
     {0.66f, 0.81f, 1.00f},
     {0.36f, 0.58f, 0.90f},
     {0.075f, 0.105f, 0.160f},
     {0.115f, 0.155f, 0.225f},
     {0.45f, 0.65f, 1.00f}},
    {"Crimson",
     {0.95f, 0.43f, 0.43f},
     {0.84f, 0.24f, 0.24f},
     {1.00f, 0.70f, 0.65f},
     {0.90f, 0.36f, 0.36f},
     {0.160f, 0.095f, 0.105f},
     {0.215f, 0.130f, 0.140f},
     {1.00f, 0.42f, 0.42f}},
    {"Emerald",
     {0.37f, 0.84f, 0.60f},
     {0.20f, 0.70f, 0.42f},
     {0.72f, 0.95f, 0.82f},
     {0.34f, 0.80f, 0.54f},
     {0.080f, 0.140f, 0.110f},
     {0.120f, 0.195f, 0.155f},
     {0.40f, 0.95f, 0.60f}},
    {"Ultraviolet",
     {0.69f, 0.55f, 1.00f},
     {0.55f, 0.36f, 0.96f},
     {0.86f, 0.80f, 1.00f},
     {0.65f, 0.47f, 1.00f},
     {0.125f, 0.100f, 0.175f},
     {0.175f, 0.145f, 0.235f},
     {0.68f, 0.50f, 1.00f}},
    {"Sunset",
     {1.00f, 0.69f, 0.23f},
     {1.00f, 0.47f, 0.28f},
     {1.00f, 0.85f, 0.63f},
     {1.00f, 0.54f, 0.36f},
     {0.160f, 0.115f, 0.085f},
     {0.215f, 0.155f, 0.115f},
     {1.00f, 0.62f, 0.35f}},
    {"Sakura",
     {1.00f, 0.62f, 0.78f},
     {0.94f, 0.42f, 0.66f},
     {1.00f, 0.83f, 0.90f},
     {1.00f, 0.56f, 0.75f},
     {0.160f, 0.105f, 0.135f},
     {0.210f, 0.145f, 0.180f},
     {1.00f, 0.60f, 0.78f}},
    {"Ghost",
     {0.95f, 0.95f, 0.96f},
     {0.79f, 0.79f, 0.82f},
     {1.00f, 1.00f, 1.00f},
     {0.85f, 0.85f, 0.87f},
     {0.125f, 0.125f, 0.135f},
     {0.175f, 0.175f, 0.185f},
     {0.92f, 0.92f, 0.95f}},
    {"Graphite",
     {0.843f, 0.925f, 0.659f},
     {0.704f, 0.797f, 0.541f},
     {0.898f, 0.961f, 0.784f},
     {0.743f, 0.849f, 0.585f},
     {0.110f, 0.125f, 0.102f},
     {0.141f, 0.161f, 0.137f},
     {0.843f, 0.925f, 0.659f}},
};
