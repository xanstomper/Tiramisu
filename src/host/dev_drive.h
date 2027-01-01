// tiramisu/src/host/dev_drive.h
// Xbox Dev Mode D: (Developer Scratch) storage for games (issue #21).
//
// On Xbox Dev Mode the UWP app's LocalState (U:) is a small userdata pool
// (~2-3 GB). The D: partition is the Developer Scratch Partition, grown by
// the Dev Home "Manage dev storage" slider, and is writable in-process via
// plain Win32 paths at D:\DevelopmentFiles (the Development Files known
// folder, which Device Portal's File Explorer also serves). Greenhouse
// (GPL-2.0) uses the same location for its games; this is a clean
// implementation from that understanding, not a copy.
//
// Design: games (the big files) live on D: when it is available; everything
// small that must survive (settings, logs, telemetry, profiles, saves)
// stays in LocalState. The D: games root is scanned alongside the LocalState
// games root, so games already on U: keep working. If D: is unavailable
// (not Dev Mode, or the probe fails), everything falls back to U:.
//
// Pure std::string/file I/O: offline-gateable on Linux, no WinRT. The probe
// is Windows-only (D: does not exist on Linux) and returns false there.
#ifndef TIRAMISU_DEV_DRIVE_H
#define TIRAMISU_DEV_DRIVE_H

#include <string>

namespace longan {

// The D: games root: D:\DevelopmentFiles\TiramisuGames.
std::string dev_drive_games_dir();

// Staging directory beside the D: games root:
// D:\DevelopmentFiles\TiramisuIncoming. Large LAN/USB installs stage here so
// their temporary copy/extract does not consume the small LocalState (U:)
// pool while the final files land on D:.
std::string dev_drive_incoming_dir();

// True when the D: games root exists (or could be created) and is writable.
// Windows-only probe; always false on other platforms (no D: drive).
bool dev_drive_available();

// Pick the install/games root: the D: root when the dev drive is wanted
// (user setting) and available, else the LocalState games root.
// Pure function: fully testable offline.
std::string pick_games_root(bool dev_drive_on, bool dev_drive_ok,
                            const std::string& dev_games_dir,
                            const std::string& local_games_dir);

// True when a path lives under the D: games root (used for the source label).
// Windows paths are case-insensitive and may mix '\\' and '/', so the
// comparison ignores ASCII case and treats either separator as equivalent.
bool under_dev_drive(const std::string& path);

}  // namespace longan

#endif
