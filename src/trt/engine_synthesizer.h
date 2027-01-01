// tiramisu/src/trt/engine_synthesizer.h
// Autonomous Engine Synthesizer & Adaptive Execution Harness.
//
// Automatically inspects transferred or local game folders, discovers
// executables, classifies engine architectures (Unity IL2CPP/Mono, Unreal,
// Godot, GameMaker, FNA/XNA, Source, Custom Native), determines PE32 vs PE64
// and managed vs native, synthesizes graphics, audio, Steam sandboxes,
// and produces a complete runnable profile.
//
// Classification is EVIDENCE-BASED: the chosen executable's real PE import
// table (and delay-import table) is parsed, so a game is only called Unity
// when it actually imports UnityPlayer.dll / mono, FNA when it imports FNA.dll,
// D3D9 when it imports d3d9.dll, and so on. File names on disk are used as a
// secondary signal only where the engine is loaded by name at runtime.
#ifndef TIRAMISU_ENGINE_SYNTHESIZER_H
#define TIRAMISU_ENGINE_SYNTHESIZER_H

#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>

enum trt_engine_type {
  TRT_ENGINE_UNKNOWN = 0,
  TRT_ENGINE_UNITY_IL2CPP,
  TRT_ENGINE_UNITY_MONO,
  TRT_ENGINE_UNREAL,
  TRT_ENGINE_GODOT,
  TRT_ENGINE_GAMEMAKER,
  TRT_ENGINE_FNA_XNA,
  TRT_ENGINE_SOURCE,
  TRT_ENGINE_CUSTOM_NATIVE,
  // Managed (.NET) image with no engine evidence: runs on the Mono host but is
  // not an FNA/XNA title. Appended so the existing enumerators keep their values.
  TRT_ENGINE_MANAGED_DOTNET,
  // Universal: no engine evidence. The universal guest accepts any game, the
  // import surface is "fill unknowns dynamically", and PC games can be cleared
  // onto Xbox through the API-translation layer (Phase 3+). This is the
  // default when a game cannot be classified as any specific engine.
  TRT_ENGINE_UNIVERSAL,
  // Adobe AIR / Flash captive runtime (e.g. Super Fancy Pants Adventure, 20XX).
  TRT_ENGINE_ADOBE_AIR
};

// Flags on trt_engine_profile::universal_flags (OR of these; 0 = plain).
enum trt_universal_flag {
  // TRT_UNIV_CLEAR_PC: PC games may be cleared to the Xbox universal path —
  // dump the PC import surface, translate PC imports to Xbox equivalents,
  // pack as universal guest. (Phase 3.)
  TRT_UNIV_CLEAR_PC = 1,
  // TRT_UNIV_FORCE: force universal even when engine evidence exists
  // (manual override).
  TRT_UNIV_FORCE = 2
};

enum trt_graphics_api {
  TRT_GFX_UNKNOWN = 0,
  TRT_GFX_D3D11,
  TRT_GFX_D3D12,
  TRT_GFX_D3D9,
  TRT_GFX_VULKAN,
  TRT_GFX_OPENGL
};

enum trt_audio_middleware {
  TRT_AUDIO_UNKNOWN = 0,
  TRT_AUDIO_FMOD,
  TRT_AUDIO_XAUDIO2,
  TRT_AUDIO_WASAPI,
  TRT_AUDIO_OPENAL,
  TRT_AUDIO_WWISE
};

// .NET 5+ launch route decided from the install layout:
//   A = the native apphost runs as a guest PE64 and loads the bundled
//       hostfxr/coreclr itself (self-contained .NET 6+ install).
//   B = a managed .NET assembly is entered under the embedded Mono host
//       (the Celeste/.NET Framework path).
// NONE = native title, or .NET Framework without .NET 5+ apphost evidence.
enum trt_dotnet_route {
  TRT_DOTNET_ROUTE_NONE = 0,
  TRT_DOTNET_ROUTE_CORECLR_APPHOST,
  TRT_DOTNET_ROUTE_MONO_ASSEMBLY
};

// File-level evidence collected before the loader binds any imports.
enum class trt_import_probe {
  runtime_resolution,
  bundled,
  invalid_image,
  wrong_architecture,
  scan_limit
};

struct trt_import_dependency {
  std::string requester;  // install-relative executable or DLL
  std::string module;
  std::string candidate;  // install-relative bundled DLL, if found
  bool startup;
  trt_import_probe probe;
};

struct trt_engine_profile {
  std::string game_name;
  std::string game_dir;
  std::string main_exe_rel;
  std::string main_exe_abs;
  bool is_pe32 = false;
  bool is_pe64 = false;
  bool is_managed = false; // .NET / CLR (Mono)
  // .NET 5+/CoreCLR apphost detected from *.runtimeconfig.json or a bundled
  // hostfxr.dll / coreclr.dll. The apphost loads CoreCLR by name at runtime,
  // so this is directory evidence, not a PE CLR-directory bit. Detected titles
  // get DOTNET_EnableWriteXorExecute=1 + COMPlus_EnableWriteXorExecute=1 in
  // needs_env_flags (applied to the guest environment before entry).
  bool is_dotnet_core = false;
  std::string dotnet_runtimeconfig;  // install-relative path, if present
  // Route chosen from the layout (see trt_dotnet_route). Route A is attempted
  // as a native guest when self-contained; route B is only usable by the
  // embedded Mono build, which cannot bind .NET 5+ BCL references. Blocked
  // routes are named in dotnet_route_reason and fail preflight/launch instead
  // of falling through to an unrelated runtime error.
  trt_dotnet_route dotnet_route = TRT_DOTNET_ROUTE_NONE;
  std::string dotnet_tfm;            // e.g. "net6.0" from runtimeconfig.json
  std::string dotnet_route_reason;   // evidence + why a route is blocked
  bool dotnet_self_contained = false;  // hostfxr/coreclr beside the apphost
  bool dotnet_route_blocked = false;
  // False when the chosen exe could not be read as a PE. The synthesizer then
  // refuses by name instead of guessing PE64 (a guess used to reach the loader
  // as a wrong-arch launch).
  bool pe_scanned = false;
  // Engine payload closure: the exe alone is classified, not the engine's data.
  // An exe copied without *_Data/Managed, GameAssembly.dll, *.pak or Content\
  // still classifies as Unity/UE, then dies in "Failed to load mono".
  bool payload_complete = true;
  std::vector<std::string> missing_payload;
  // Screen the launch asks for. The console budget (5 GB Dev Mode, 1080p-class
  // output) is the default; TRT_SCREEN=WxH overrides it. Engines that ignore
  // command-line size still get their own settings file (see
  // trt_engine_write_user_settings).
  int screen_width = 1280;
  int screen_height = 720;
  bool fullscreen = false;

  trt_engine_type engine_type = TRT_ENGINE_UNKNOWN;
  trt_graphics_api preferred_gfx = TRT_GFX_D3D11;
  bool graphics_from_delay_imports = false;
  trt_audio_middleware preferred_audio = TRT_AUDIO_UNKNOWN;

  uint32_t steam_appid = 0;
  uint32_t universal_flags = 0;      // OR of trt_universal_flag (0 = plain)
  bool has_steam = false;
  std::string default_input_mode;    // auto | controller | kbm | pad2kbm

  std::vector<std::string> cmdline_args;
  // Bridge modules Tiramisu will service for this title, "module:bridge".
  std::vector<std::string> synthetic_shims;
  // Knowledge layer: the shipped game-needs database record matched to
  // this title (data/game-needs.json — public compatibility sources plus
  // Tiramisu telemetry). Empty/false when no record matches.
  std::vector<std::string> needs_runtimes;
  std::vector<std::string> needs_bridge_hints;
  std::string needs_engine_detail;
  std::vector<std::string> needs_sources;
  bool needs_anticheat = false;
  // Per-game record overrides, wired end to end (0.2.42.0): dll_overrides
  // are "module:bridge" pairs mounted as shims; env_flags are "KEY=VALUE"
  // pairs the host applies to the guest environment before entry.
  std::vector<std::string> needs_dll_overrides;
  std::vector<std::string> needs_env_flags;
  // TFX (Tiramisu Flux) per-game defaults from data/game-needs.json (off by default).
  bool needs_tfx_upscale = false;
  std::string needs_tfx_mode = "auto";
  int needs_tfx_internal_width = 0;   // 0 = use host/global default (1280x720)
  int needs_tfx_internal_height = 0;
  // TFX Phase 3 per-game frame-generation profile (data-driven, off by default globally).
  bool needs_tfx_fg_enabled = false;
  std::string needs_tfx_fg_depth = "flow-only";  // "depth" | "flow-only" | "unknown"
  std::string needs_tfx_fg_reason;
  // Writable per-title directory for launch evidence on read-only media.
  std::string report_dir;
  // Missing imports for which the loader may offer a fail-visible fallback.
  std::vector<std::string> synthesized_modules;
  // Lower-case imports from the executable and its reachable bundled DLLs.
  std::vector<std::string> imported_modules;
  // Ordinary imports reachable without following a delay-loaded dependency.
  std::vector<std::string> startup_modules;
  bool import_roles_scanned = false;
  std::vector<trt_import_dependency> dependencies;
  size_t dependency_edges_omitted = 0;
  // Anti-cheat helper/driver files found in the install folder (relative
  // paths), e.g. EasyAntiCheat/BEService/Vanguard/Ricochet/XIGNCODE. The
  // main exe often does not import these directly, so imports alone miss
  // them; presence in the folder is the detection signal. Detection only:
  // kernel anti-cheat is NOT SUPPORTED, never emulated or bypassed.
  std::vector<std::string> anti_cheat_files;
  // Copy-protection signatures found on the main exe (protector section
  // names) or in the folder (protector binaries). Detection only, for the
  // verdict: no circumvention of any kind.
  std::vector<std::string> copy_protection_markers;
  std::string summary;
};

// One game-needs database record, flattened for the caller. The strings
// point into the static generated table (src/trt/gen_game_needs.inc).
struct trt_game_needs {
  bool found = false;
  const char* engine_detail = nullptr;  // e.g. "Unity 2021.3 Mono"
  const char* scripting = nullptr;      // "Mono" | "IL2CPP" | nullptr
  bool anticheat = false;               // database-known kernel anti-cheat
  const char* runtimes = nullptr;       // comma-separated runtime ids
  const char* shims = nullptr;          // candidate module:bridge pairs, independent of availability
  const char* notes = nullptr;
  const char* sources = nullptr;
  const char* dll_overrides = nullptr;  // comma-separated "module:bridge" pairs
  const char* env_flags = nullptr;      // comma-separated "KEY=VALUE" pairs
  bool tfx_upscale = false;
  const char* tfx_mode = nullptr;       // "auto" | "fsr1" | "integer" | "rcas"
  uint32_t tfx_internal_width = 0;
  uint32_t tfx_internal_height = 0;
  bool tfx_fg_enabled = false;
  const char* tfx_fg_depth = nullptr;   // "depth" | "flow-only" | "unknown"
  const char* tfx_fg_reason = nullptr;
};

struct trt_mounted_launch {
  const char* title;
  const char* game_dir;
  const char* relative_exe;
  const char* mounted_exe;  // Actual file selected by an image mount or mod overlay.
  const char* report_dir;
  uint32_t steam_appid;
  bool disc_image;
  const char* disc_exe_dir = nullptr;  // Materialized base siblings for a disc overlay.
};

struct trt_backend;

// Host capability probes for the launch preflight. Filled by the caller (host
// main, offline harness test) so this module stays free of host/bridge deps.
struct trt_host_caps {
  int d3d11_device = 0;  // 1 = host ID3D11Device+Context pair installed
  int d3d12_device = 0;  // 1 = host D3D12 device (0 = recorded only)
  int mono_host = 0;     // 1 = this build links a managed (Mono) host
  int compositor = 0;    // 1 = frames reach a window (swapchain present)
  int audio_device = 0;  // 1 = an audio endpoint exists
  int opengl_renderer = 0; // 1 = the WGL bridge has rendering and present hooks
};

// Why a launch is expected to stop, named. OR of these in the report.
enum trt_preflight_blocker {
  TRT_PRE_NOT_A_PE = 1u << 0,         // exe unreadable / not a PE
  TRT_PRE_PAYLOAD_MISSING = 1u << 1,  // engine data absent (Unity/UE/XNA)
  TRT_PRE_MANAGED_HOST = 1u << 2,     // managed image, no Mono host linked
  TRT_PRE_NO_GFX_DEVICE = 1u << 3,    // chosen API has no host device
  TRT_PRE_GFX_NOT_EXECUTED = 1u << 4, // API recorded/trapped, never drawn
  TRT_PRE_NO_COMPOSITOR = 1u << 5,    // pixels cannot reach a window
  TRT_PRE_ANTI_CHEAT = 1u << 6,       // kernel anti-cheat (EAC/BattlEye/Vanguard/...)
  TRT_PRE_STUB_MODULES = 1u << 7,     // graphics/audio imports serviced by stubs
  TRT_PRE_UNMET_NEEDS = 1u << 8,      // runtime hints with no candidate provider
  TRT_PRE_COPY_PROTECTION = 1u << 9,  // Denuvo/VMProtect/Themida/... signature
  TRT_PRE_DIRECTPLAY = 1u << 10,      // DirectPlay multiplayer (dplayx/dpnet/...)
  TRT_PRE_DOTNET_ROUTE = 1u << 11     // .NET 5+ install has no runnable route
};

// Bump when verdict detection changes shape (new blocker, wider lists) so
// stored verdicts stamped by an older detector expire and rescan instead of
// keeping a stale SUPPORTED/NOT SUPPORTED on the shelf.
inline constexpr unsigned trt_verdict_detector_version = 2;

struct trt_preflight_report {
  unsigned blockers = 0;              // OR of trt_preflight_blocker
  std::vector<std::string> lines;     // one "code: text" line per blocker
  std::vector<std::string> notes;     // non-blocking facts (appid guess, audio)
  bool runnable = false;              // blockers == 0
};

#ifdef __cplusplus
extern "C" {
#endif

// Read explicit install metadata. Zero means no usable identity.
uint32_t trt_steam_read_appid(const char* game_dir);

// Knowledge-layer lookup in the shipped game-needs database. Matches the
// normalized game name first, then the executable's file stem. Returns
// true and fills *out on a match.
bool trt_game_needs_lookup(const char* game_name, const char* exe_name,
                           trt_game_needs* out);
bool trt_game_needs_lookup_for_app(uint32_t appid, const char* game_name,
                                   const char* exe_name, trt_game_needs* out);
bool trt_synthesize_mounted_launch(const trt_mounted_launch* launch, trt_engine_profile* out);

// Synthesize engine profile for a game directory.
// Automatically chooses the optimal executable, generates .tiramisu/profile.json
// and .tiramisu/shims.txt, and returns true
// on success.
bool trt_synthesize_engine(const char* game_dir, const char* target_exe_hint,
                           trt_engine_profile* out_profile);

// Locate a supported x86/x64 executable without generating launch files.
// A supplied relative path must identify the exact executable.
bool trt_find_guest_executable(const char* game_dir, const char* relative_exe,
                               std::string* selected);

// Synthesize engine profile directly for a single executable file.
// Inspects headers, imports, delay-imports, and engine byte signatures without
// requiring a directory tree walk.
bool trt_synthesize_engine_for_file(const char* exe_path,
                                    trt_engine_profile* out_profile);

// Register the runtime's built-in bridges. The loader resolves other
// imports against the mounted install and available system providers.
int trt_autonomous_provision_runtime(const trt_backend* be, const trt_engine_profile* prof);

// Launch preflight: resolve the synthesized profile against real host
// capability BEFORE the first import binds, so the wall is logged once instead
// of being discovered 400 log lines later. Writes the verdict into
// <game_dir>/.tiramisu/profile.json ("preflight") and emits one summary line
// through trt_core_log. Returns the number of blockers (0 = nothing known to
// stop it). `caps` may be NULL: every capability then counts as absent.
int trt_engine_launch_preflight(const trt_engine_profile* prof,
                                const trt_host_caps* caps,
                                trt_preflight_report* out);

// Names the profile's chosen graphics API is expected to fail on this build.
const char* trt_preflight_blocker_name(unsigned flag);

// The running build's version string, for the verdict staleness stamp the
// preflight writes into profile.json. The host sets this from its package
// version before scanning/launching; unset (offline harness) stamps "".
void trt_preflight_set_build_version(const char* version);

// Pure name classifiers behind the preflight blockers (case-insensitive).
// Module names are import DLL names; file names are install-relative paths;
// section names are PE section names of the main exe. Detection only.
bool trt_anti_cheat_module_name(const char* module_name);
bool trt_anti_cheat_file_name(const char* relative_path);
bool trt_copy_protection_section_name(const char* section_name);
bool trt_copy_protection_file_name(const char* relative_path);
bool trt_directplay_module_name(const char* module_name);
// DirectShow family (quartz/devenum/...): preflight note, not a
// blocker -- cutscenes are skipped, the game itself may run.
bool trt_directshow_module_name(const char* module_name);
// DirectMusic family (dmusic/dmloader/...): preflight note, not a
// blocker -- the score may be silent, the game itself may run.
bool trt_directmusic_module_name(const char* module_name);

// Seed missing Unreal GameUserSettings.ini files with the synthesized screen.
// Existing files in Saved/Config/<platform> are preserved. drive_c is the
// guest's mounted C: directory. Returns 1 and reports the last created file
// in out_path when at least one file was created, or 0 otherwise.
int trt_engine_write_user_settings(const trt_engine_profile* prof,
                                   const char* drive_c,
                                   char* out_path, size_t out_path_cap);

// Parse the import + delay-import module names of any PE file.
// Writes a lower-case comma-separated list into out_csv (NUL terminated) and
// returns the number of modules, or -1 if the file is not a readable PE.
int trt_pe_scan_import_modules(const char* path, char* out_csv, size_t cap);

const char* trt_engine_type_name(trt_engine_type t);
const char* trt_graphics_api_name(trt_graphics_api g);
const char* trt_dotnet_route_name(trt_dotnet_route r);
const char* trt_audio_middleware_name(trt_audio_middleware a);

#ifdef __cplusplus
}
#endif

#endif // TIRAMISU_ENGINE_SYNTHESIZER_H
