#pragma once
#include <cstddef>
namespace longan {
enum class tool_action {
  transfer, backup, support, rescan, usb, folder, mods, covers, find,
  stick, keyboard, typing, storage, runtime, sound, logs, stats, stream
};
struct tool_entry {
  tool_action action;
  int icon;
  const wchar_t *title, *description;
  const char* route = nullptr;
};
// The visual order, command binding and LAN routes share a single source.
inline constexpr tool_entry tool_catalog[] = {
  {tool_action::transfer,15,L"File transfer",L"Send games and artwork from a phone or PC on the same network.","/"},
  {tool_action::backup,23,L"Back up saves",L"Scan to download a ZIP of saves, profiles and settings. Keep it private.","/api/backup-saves"},
  {tool_action::support,24,L"Support bundle",L"Scan to download logs and settings. Review the archive before sharing it.","/api/debug-bundle"},
  {tool_action::rescan,8,L"Scan library",L"Refresh internal storage and connected USB drives for new games."},
  {tool_action::usb,25,L"Browse USB",L"View games and folders on your external drives."},
  {tool_action::folder,19,L"Add folder",L"Choose a folder with the Xbox file picker."},
  {tool_action::mods,5,L"Game mods",L"Select a game to manage its profiles and individual mods."},
  {tool_action::covers,9,L"Refresh artwork",L"Rebuild the artwork queue and look for missing covers."},
  {tool_action::find,20,L"Find games",L"Search titles, choose a collection or sort your library."},
  {tool_action::stick,0,L"Stick pointer",L"Move the pointer with the right stick. Press R3 or F1 to switch back."},
  {tool_action::keyboard,11,L"Key pointer",L"Use arrow keys or the number pad to move the pointer. F8 switches back."},
  {tool_action::typing,12,L"Xbox keyboard",L"Request the system keyboard. Some consoles require an active text field."},
  {tool_action::storage,13,L"System info",L"Refresh hardware and storage information for this console."},
  {tool_action::runtime,10,L"Runtime test",L"Run the bundled test program to check the game loader."},
  {tool_action::sound,3,L"Audio test",L"Play a short left then right channel check through the dashboard mixer."},
  {tool_action::logs,21,L"Console log",L"Read recent runtime messages. Change the line count in Help & feedback."},
  {tool_action::stats,18,L"Play history",L"See your playtime, sessions and most played game across installed titles."},
  {tool_action::stream,22,L"Stream viewer",L"Enable LAN streaming in Display first. Scan to watch the next game on this network.","/stream"}
};
inline constexpr int tool_count = sizeof(tool_catalog)/sizeof(tool_catalog[0]);
inline constexpr int tool_columns = 3;
constexpr int tool_index(tool_action action) {
  for (int i=0;i<tool_count;++i) if (tool_catalog[i].action==action) return i;
  return -1;
}
static_assert(tool_count==tool_columns*6);
}
