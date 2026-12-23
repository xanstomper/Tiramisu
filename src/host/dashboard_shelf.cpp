#include "dashboard_shelf.h"

#include "mod_manager.h"
#include "settings.h"
#include "ui.h"
#include "usb_storage.h"
#include "launch_failure.h"

#include <cctype>
#include <chrono>
#include <cstdio>
#include <thread>

namespace longan {
void dashboard_shelf::refresh_usb() {
  const uint64_t current = usb_storage::volume_revision();
  if (current == volume_revision_) return;
  volume_revision_ = current;
  std::vector<std::wstring> usb_vols;
  std::vector<ui_usb_item> usb_items;
  for (const auto& vol : usb_storage::volumes()) {
    std::string sum = vol.name;
    if (!vol.fs.empty()) sum += " [" + vol.fs + "]";
    if (vol.free_bytes > 0) {
      char fb[32];
      snprintf(fb, sizeof(fb), " · %.0f GB free",
               (double)vol.free_bytes / (1024.0 * 1024.0 * 1024.0));
      sum += fb;
    }
    usb_vols.push_back(host_u82ws(sum));
    const std::string drv = vol.path.size() >= 2 && vol.path[1] == ':'
                                ? vol.path.substr(0, 2)
                                : vol.name;
    const std::string db = drv + (vol.fs.empty() ? "" : (" · " + vol.fs));
    for (const auto& it : vol.items) {
      std::string sz;
      if (it.size_bytes > 0) {
        char sb[32];
        if (it.size_bytes >= (1ULL << 30))
          snprintf(sb, sizeof(sb), "%.1f GB", (double)it.size_bytes / (1ULL << 30));
        else
          snprintf(sb, sizeof(sb), "%.1f MB", (double)it.size_bytes / (1ULL << 20));
        sz = sb;
      }
      const std::string kind_disp =
          it.kind == "zip" ? "ZIP Archive"
                           : (it.kind == "iso" ? "Disc Image" : "Game Folder");
      usb_items.push_back({host_u82ws(it.id), host_u82ws(it.name), host_u82ws(db),
                           host_u82ws(kind_disp), host_u82ws(sz),
                           it.win32_readable, it.installed_internal});
    }
  }
  ui_set_usb_devices(std::move(usb_vols), std::move(usb_items));
}

void dashboard_shelf::refresh_badge(const std::string& state_dir, const game_entry& game,
                                   uint64_t now_ms, bool changed, bool dirty) {
  if (changed || dirty) {
    ++badge_request_;
    next_badge_ms_ = now_ms + (changed ? 150 : 0);
  }
  if (badge_job_.valid() &&
      badge_job_.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
    try {
      auto result = badge_job_.get();
      if (result.request == badge_request_)
        ui_set_selected_mod_badge(std::move(result.text));
    } catch (...) {
      // A failed optional badge refresh can be retried on the next interval.
    }
  }
  if (badge_job_.valid() || now_ms < next_badge_ms_) return;
  next_badge_ms_ = now_ms + 2000;
  const bool mods_enabled = trt_settings_mods_enabled();
  try {
    // A future from packaged_task can be discarded on shutdown without waiting
    // for storage. The task owns all paths it uses off the UI thread.
    std::packaged_task<badge_result()> work(
        [state_dir, folder = game.dir, title = game.name, request = badge_request_, mods_enabled] {
          mod_game_state state;
          mod_mgr_load_state(state_dir, folder, title, &state);
          std::wstring text = L"Mods: none";
          if (!state.mods.empty()) {
            if (!mods_enabled)
              text = L"Mods: disabled";
            else if (_stricmp(state.active_profile.c_str(), "vanilla") == 0 || !state.mods_enabled)
              text = L"Mods: vanilla";
            else
              text = L"Mods: " + std::to_wstring(state.enabled_count()) + L"/" +
                     std::to_wstring(state.mods.size()) + L" (" +
                     host_u82ws(state.active_profile) + L")";
          }
          return badge_result{request, std::move(text)};
        });
    auto result = work.get_future();
    std::thread(std::move(work)).detach();
    badge_job_ = std::move(result);
  } catch (...) {
    // The next interval also retries a failed worker start.
  }
}

void dashboard_shelf::publish_verdict(const launch_verdict& verdict,
                                      const launch_verdict_history& history) {
  ui_set_launch_verdict(
      launch_verdict_label_of(verdict.state, history.ran_clean_before),
      host_u82ws(launch_verdict_line(verdict, history.ran_clean_before)),
      host_u82ws(launch_verdict_why(verdict, history)));
}

// The badge is warn-only and must cost one small file read per selection, not
// one per frame: the stored verdict in <game_dir>/.tiramisu/profile.json is
// read only when the selected game changes. `force` republishes the cached
// verdict after the UI rebuilt or reordered the shelf.
// Portable case-insensitive name compare (no _stricmp: this file is
// compiled on Linux by the gate too).
bool verdict_name_equals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

// The selected game own crash/clean history. Reads launch_failure.txt
// from LocalState once per selection (the same synchronous, launch-safe
// read the verdict itself does). No background thread, no bridge calls.
launch_verdict_history dashboard_shelf::verdict_history(
    const std::vector<game_entry>& games, int selected,
    const std::string& state_dir) {
  launch_verdict_history history;
  if (selected >= 0 && selected < static_cast<int>(games.size()) &&
      !state_dir.empty()) {
    launch_failure_state fstate = launch_failure_state::none;
    launch_failure failure;
    if (launch_failure_load(state_dir, &fstate, &failure) &&
        fstate == launch_failure_state::failed &&
        verdict_name_equals(failure.game, games[selected].name)) {
      history.same_game_failed = true;
      history.last_code = failure.code;
    }
    history.ran_clean_before =
        launch_has_clean_record(state_dir, games[selected].name);
  }
  return history;
}

void dashboard_shelf::refresh_verdict(const std::vector<game_entry>& games,
                                      int selected, const std::string& state_dir,
                                      bool force, uint64_t now_ms) {
  const bool has_game =
      selected >= 0 && selected < static_cast<int>(games.size());
  const std::string dir = has_game ? games[selected].dir : std::string();

  if (dir != verdict_dir_) {
    verdict_dir_ = dir;
    verdict_ = {};
    if (!dir.empty()) launch_verdict_read(dir, &verdict_);
    publish_verdict(verdict_, verdict_history(games, selected, state_dir));
  } else if (force) {
    publish_verdict(verdict_, verdict_history(games, selected, state_dir));
  }

  // No on-selection compute: synthesizing + provisioning on a worker thread
  // races the launch path's own provision (no lock on the bridge tables).
  // The library scan runs the metadata/imports-only verdict scan instead
  // (launch_verdict_scan, no provisioning), so a scannable game already has
  // a stored verdict before its first launch; selection only reads it.
  (void)now_ms;
}

void dashboard_shelf::update(const std::vector<game_entry>& games, uint64_t games_revision,
                             int selected, const std::string& state_dir, bool show_inspector,
                             bool badge_dirty, uint64_t now_ms) {
  refresh_usb();
  const bool games_changed = games_revision != games_revision_;
  const bool selection_changed = selected != selected_;
  if (games_changed) {
    games_revision_ = games_revision;
    std::vector<ui_game> rows;
    rows.reserve(games.size());
    for (const auto& entry : games) {
      std::wstring display = host_u82ws(entry.exe);
      if (!entry.image.empty()) display = L"[disc] " + display;
      if (entry.exes.size() > 1) {
        display = L"[" + std::to_wstring(entry.exe_idx + 1) + L"/" +
                  std::to_wstring(entry.exes.size()) + L"] " + display;
      }
      rows.push_back({host_u82ws(entry.name), std::move(display), host_u82ws(entry.input_mode),
                       infer_engine_label(entry), entry.name, entry.is_external,
                       entry.win32_readable, host_u82ws(entry.source_label), {}, entry.exes.size() > 1});
    }
    ui_set_games(std::move(rows), selected);
  } else if (selection_changed) {
    ui_set_game_selection(selected);
  }
  selected_ = selected;
  refresh_verdict(games, selected, state_dir,
                  games_changed || selection_changed, now_ms);

  if (show_inspector && selected >= 0 && selected < static_cast<int>(games.size())) {
    refresh_badge(state_dir, games[selected], now_ms,
                  games_changed || selection_changed || !inspector_open_, badge_dirty);
  }
  inspector_open_ = show_inspector;
}

} // namespace longan
