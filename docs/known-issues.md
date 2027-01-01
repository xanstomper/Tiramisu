# Tiramisu — known issues

Tracked limitations. Every entry here is a *measured* or *honestly unmeasured* fact,
not a guess. Rows are removed only when verified fixed on-device or in the gate.

## Console (on-device)

- **v0.2.71.0 package regression — Mono facades missing (FIXED IN TREE, PENDING 0.2.72.x BUILD + DEVICE RUN).**
  The released MSIX contains no `mono/4.5/System.dll` (or `System.Core`, `System.Xml`,
  `System.Configuration`, `System.Security`, `System.Numerics`, `Mono.Security`,
  `Mono.Btls.Interface`): Debian ships those eight as symlinks into `../gac`, and
  `tools/build-host.sh` copied them with `cp -r`, so `makemsix` dropped them.
  Consequence on device: any managed XNA/FNA title dies before its first frame —
  Celeste (Tier S on 0.2.54.0) fails with
  `BadImageFormatException: Could not load file or assembly 'System, Version=4.0.0.0'`
  and `TerminateProcess(3)`. A rebuilt package without the assert in
  `tools/pack.sh` must not be published. Evidence: `docs/work-log.md` (2026-12-30);
  the two release MSIXes compared file-by-file.

- **Steam games on Series X — issue #32 split into an ABI bug and Steam DRM.**
  Two different failures were reported under one issue and they have different
  causes:
  - **Stick Fight: The Game (`0xC0000005` at `CSteamworks.dll+0xa380`) is an
    ISteamUGC interface-version mismatch (FIXED IN TREE).** The Steamworks.NET
    `CSteamworks.dll` shipped with this 2017 Unity title asks for
    `STEAMUGC_INTERFACE_VERSION009`. The v9 vtable has
    `SendQueryUGCRequest` at slot 3, `GetQueryUGCResult` at 4, and
    `RequestUGCDetails` at 30; the modern SDK table the bridge returned puts
    them at 4, 5 and 43, because `CreateQueryAllUGCRequest_2` and several other
    methods were inserted after slot 1. A v9 caller therefore reached the wrong
    bridge method on every UGC call after the first. `st_client_GetISteamUGC`,
    `SteamInternal_CreateInterface` and the new `SteamAPI_SteamUGC_v009` now
    hand back a v9-layout object for versions 1-9 (`src/trt/bridge_steam.cpp`,
    `g_steam_ugc009_obj`); UGC calls are still named no-ops because there is no
    Steam Workshop backend. Regression: `tests/test_steamworks_full.cpp`.
  - **911 Operator (error `3:0000065432`) and Flashing Lights
    (`3:0000065438`) are SteamStub-DRM builds.** That message is emitted by the
    Steam DRM wrapper inside the game executable, not by Tiramisu: it means the
    wrapper could not validate a Steam client license because there is no Steam
    client. The Steam layer is an auth-only bridge and does not bypass DRM or
    copy protection (by design); the launch preflight already blocks
    copy-protected/DRM'd images. No workaround exists and none will be built.
    These two titles remain unsupported; the Stick Fight fix does not change
    that. Not yet proven on hardware with a 0.2.72.x build.

- **Xbox One / One S / One X: untested on hardware.** The profile path is now
  offline-gated (`tests/test_console_profile`, 69 checks): family table, 5120 MB Dev
  Mode budget, 32 MB ESRAM ledger on One/One S, and a per-family D3D11 level list that
  never asks a GCN 1.1 part for 11_1. None of that is on-device proof. Xbox One S/X are
  x86‑64, so
  PE32 and PE32+ guests are both in the PE space, and Dev Mode + Device Portal
  should install Tiramisu. Expected practical limits: One S is ~1.3 TFLOPS / 8 GB
  DDR3 and One X ~6 TFLOPS / 12 GB GDDR5; neither matches Series X|S headroom, so
  do not expect the Series‑S playables (RACCOIN, Celeste, God of War) or 60 FPS
  targets to reproduce. D3D12/Vulkan/Compute features and CPU‑bound titles are the
  first to fail. Treat the next step as an experiment until on-console proof exists.
  Full hardware/API mapping and the acceptance matrix:
  [docs/xbox-one-family.md](xbox-one-family.md).
- **Celeste v1.4.0.0 — audio silent (root cause fixed offline, pending on-device re-proof).**
  FSB5 Vorbis decode was disabled on console after it corrupted stack/heap memory
  (`AV in get_decoded`) on Series S. Root cause found and fixed: `stb_vorbis_info`
  was forward-declared as 20 bytes (missing `int max_frame_size` at +20) in
  `bridge_fmod_studio.cpp` and `bridge_fmod.cpp`, so `stb_vorbis_get_info()`
  overflowed 4 bytes (`0x400`/`0x800`) past the stack local via sret into adjacent
  pointers. Gate still defaults off (`fsb_decode = false`) until a hardware run
  confirms `fsb_decode=1` cleanly on-device. See `src/trt/bridge_fmod_studio.cpp`.
- **Factorio — untested on console.** Named target for 60 UPS + audio; not yet run.
  No `proof.json` exists for it.
- **No per-run `proof.json` for legacy titles.** RACCOIN / Celeste / God of War
  evidence is flat legacy artifacts (`docs/proof/*.png/mp4/webp`), not the new
  structured `docs/proof/<name>/proof.json` format.

## Recently added (this session)
- **Internal-drive install path (issue #28) — offline-verified, pending on-device proof.** `src/host/install_target.{h,cpp}` chooses the internal games root (D: Dev Drive when available, else LocalState/U:) and derives a same-volume staging directory (`D:\DevelopmentFiles\TiramisuIncoming` or `LocalState\incoming`). LAN uploads, direct URL downloads, Device Portal ZIP imports and USB copies all use that root and staging path, with root/game-name validation before writing. `/api/storage` reports the internal target and the web Settings page exposes `dev_drive_games`. `tests/test_install_target` (48 checks) and `tests/test_webxfer` pass offline; the actual D: drive and free-space behavior on Xbox still need a console run.
- **x86 ABI conformance (`tests/abi-gaps.baseline` -> 0 gaps)** — pinned signatures across `cryptui`, `dhcpcsvc`, `directxmath`, `msvfw32`, `ncrypt`, `powrprof`, `shell32`, `xaudio2`, `xinput`, `comctl32`, and `criware`, plus corrected `steam_api` Breakpad/MiniDump arities (`x86_bridge.cpp`).
- **Universal Xbox Mod Manager (`src/host/mod_manager.{h,cpp}`, `mod_manager_vfs.cpp`, `webxfer.cpp`, `web_upload_page.h`, `ui.cpp`, `main.cpp`)** — vanilla-safe per-game mod storage with multi-mod stacking (`MAX_MOD_OVERLAYS=64`) across `Z:` and disc `D:`, `.shim-removed` tombstones, priority ordering + overlap conflict detection, named profiles (`default`/`vanilla`/custom), ZIP & chunked large-ZIP LAN upload, USB `.zip`/folder mod import, Unreal `~mods` auto-mapping, PE64/PE32 `.asi` + proxy `version.dll` loading, and Mono/Doorstop assembly preload hooks (`src/trt/mono_host.cpp`).
- **Media Foundation Audio & Steam Breakpad (`src/trt/bridge_mf.cpp`, `bridge_steam.cpp`)** — `IMFSourceReader` decodes audio buffers to PCM `IMFSample`s with real `MF_PD_DURATION` and seeking; `SteamAPI_SetTryCatchCallbacks` / `UseBreakpadCrashHandler` / `WriteMiniDump` store Breakpad state and invoke callbacks / dump logs.
- **TSan fixes (`bridge_fmod.cpp`, `bridge_gdi.cpp`, `bridge_user32.cpp`, `bridge_kernel32.cpp`)** — fixed FMOD `CreateSound` use-after-free, GDI/User32 `g_sel_mu`/`g_dc_mu` deadlock order inversion, and deferred fault scratch pre-reservation.
- **DirectStorage (dstorage.dll / dstoragecore.dll)** — real COM `IDStorageFactory` / `IDStorageFile` / `IDStorageQueue1` / `IDStorageStatusArray` async background I/O worker (`src/trt/bridge_dstorage.cpp`). The offline middleware gate verifies an asynchronous uncompressed file-to-memory read; unsupported destination types return `E_NOTIMPL`. Verify queue shutdown, cancellation, and a real game's streaming requests on Xbox before claiming coverage beyond the offline case.
- **Audio codecs & middleware (`src/trt/audio_codecs.cpp`, `bridge_fmod.cpp`, `bridge_fmod_studio.cpp`, `bridge_wwise.cpp`, `bridge_miles.cpp`)** — FMOD FADPCM (140-byte 4-bit ADPCM frames), WAV/FSB5/Wwise/Xbox IMA-ADPCM (`0x0002`/`0x0011`/`0x0069`), FSB5 PCM8/16/24/32/Float/MP3/FADPCM decode, Wwise `.bnk` (`BKHD`/`DIDX`/`DATA`/`HIRC` including `RanSeqCntr`/`SwitchCntr`/`ActorMixer` containers + RTPC/bus volume scaling + `.wem` PCM/ADPCM/embedded-Ogg Vorbis decode), and Miles Sound System per-handle WAV/MP3/Ogg PCM submission to the host mixer are now live and unit-tested.
- **Bink 2 video (`bink2w64.dll` / `binkw64.dll` / `bink2w32.dll` / `binkw32.dll`)** — built-in per-handle frame progression (`BinkDoFrame` / `BinkNextFrame` / `BinkGoto` + clean black buffer clear in `BinkCopyToBuffer`) prevents cutscene loops from soft-locking when native Bink DLLs are absent. Proprietary Bink video decode itself remains unavailable.
- **Turbo Resumable LAN Transfers & Direct Play-from-USB/SSD (`src/host/webxfer.cpp`, `webxfer_resumable.h`, `usb_volume_filter.h`)** — 4 MiB TCP window + HTTP/1.1 Keep-Alive + 6x parallel binary batching & striped 16 MiB chunk uploads with disk-persisted `.meta` resume across drops, plus zero-copy Direct Play-from-USB for readable root & `Games/` folders on external NTFS/exFAT SSDs and strict exclusion of Xbox internal `D:` (`DevelopmentFiles`).
- **Cuphead D3D11 `ResizeTarget(0, 0)` & sRGB blit fixes (`src/trt/bridge_d3d.cpp`, `src/host/swapchain.cpp`)** — `IDXGISwapChain::ResizeTarget` with zero dimensions no longer collapses the guest HWND to `0x0` (which caused Unity 5.6 to clamp to `320x240` with a `0x0` client rect), and `blit_texture_to_backbuffer` now preserves sRGB gamma via an sRGB RTV view on UNORM CoreWindow buffers. Pending on-console re-proof on Xbox Series S.
- **Oodle (oo2core_6_win64.dll)** — stubs return -1; games fall back to standard decompression.
- **Geo/locale (GetGeoInfoW, GetUserGeoID)** — honest stubs returning 0.
- **Managed (.NET) DLLs still cannot be initialised; the answer is now deterministic.** `src/trt/module_table.cpp` binds `mscoree!_CorDllMain` to a real BOOL-returning shim: FALSE for `DLL_PROCESS_ATTACH` (no CLR inside the guest, so the assembly's module initializer never runs), TRUE for detach/thread notifications, with the module named in the log. `_CorExeMain` posts a clean quit instead of returning into its IL stub. Both used to land on a `void` function, so the value the guest read was whatever the previous log call left in the return register — a managed DLL load "succeeded" or failed by accident across the 61 managed corpus images. A real CLR for managed *DLLs* is still absent; managed *exes* run under Mono (`trt_mono_run`).

## Desktop applications

- **Painting works; it is not a compositor.** Every DC now owns a real 32-bit
  raster surface (`src/trt/gdi_raster.cpp`) with an embedded 8x16 DejaVu-derived
  coverage font (`gdi_font8x16.h`, generated by `tools/gen_bitmap_font.py`):
  TextOut/ExtTextOut/DrawText, PatBlt, BitBlt, StretchBlt, SetDIBitsToDevice,
  StretchDIBits, Rectangle/Ellipse/Polygon/Polyline/LineTo, FillRect/FrameRect/
  InvertRect, SetPixel/GetPixel and clip rectangles all draw. Windows get the
  real paint cycle (WM_MOVE/SIZE/NCPAINT/ERASEBKGND/PAINT after show), one
  stable DC per window, and SaveDC/RestoreDC. Verified end-to-end by
  `tests/test_desktop_paint.cpp` (guest PE → WM_PAINT → pixels).
  Pixels are observed through BMP dumps (`TIRAMISU_GDI_DUMP=<dir>`); the console
  host still composites D3D, not GDI, so there is no on-screen GDI window yet.
- **Glyph coverage stops at Latin-1.** ASCII 32..126 plus Latin-1 160..255
  render (191 glyphs); U+0100 and above draw a hollow box (visible, never
  silent). The font is a bitmap scaled to the requested cell, so small sizes
  are legible but not hinted, and there is no anti-aliasing.
- **GDI paths, RoundRect, arcs, regions and transforms:** GDI paths record and
  replay (FillPath/StrokePath/SelectClipPath with a per-pixel clip mask),
  RoundRect corners are real ellipses, Arc/Pie/Chord rasterize, and the GDI+
  world transform is a full affine matrix. Still named: `WidenPath`,
  `SelectClipPath` modes other than RGN_AND/RGN_COPY, `PathToRegion` returning
  the bounding box, rotated bitmaps drawn as their transformed box, and glyph
  scaling under a transform (placement only).
- **Common dialogs do not open, but their text is now logged.** comdlg32 answers
  user-cancel (`FALSE` with the atom logged as `#id`) and DialogBoxParam* returns -1
  by name: there is no dialog host. `DialogBoxParamW`/`DialogBoxIndirectParamW` now
  parse the guest's DLGTEMPLATE (caption, size, style, every item id + text) and
  `MessageBoxIndirectW/A` read their `MSGBOXPARAMSW/A` text, so an engine's own fatal
  message ("Failed to initialize Direct3D") is in the log instead of discarded.
- **Printing is a named stub** (winspool.drv), and uxtheme/DWM answers classic-mode
  values (no theming, composition assumed on).

## Engine synthesizer

- **Launch preflight exists and names blockers.** `trt_engine_launch_preflight`
  (`src/trt/engine_synthesizer.cpp`) resolves the provisioned profile against real
  host capability before the first import binds: unreadable/ARM64 exe, missing engine
  payload, managed image without a Mono host, chosen API with no host device
  (`DXGI_ERROR_UNSUPPORTED`), D3D12 recorded-only, OpenGL traps, no compositor,
  anti-cheat, and graphics/audio imports that only bind to stubs. Verdict lines are
  logged (`trt: [PREFLIGHT] …`) and written into `.tiramisu/profile.json` under
  `"preflight"`. Covered by `tests/test_engine_synthesizer.cpp` stage 15, and
  measured on real titles by the corpus boot (`test_corpus_run --exe` prints a
  `PREFLIGHT <exe>` block before each boot): Cuphead and RACCOIN report only
  `no_gfx_device` + `no_compositor` in the headless harness; `gonext` reports
  `payload_missing` for `Go Next demo_Data`; openttd reports `gfx_not_executed`
  (OpenGL traps) + `no_compositor`. Only graphics/audio/middleware stubs are
  named — a game's own DLL (unityplayer.dll) is never called a stub.
- **Payload closure is checked, and an exe without its engine data is named.**
  Unity needs `<stem>_Data` plus `Managed`/`Mono` (Mono) or `il2cpp_data` +
  `GameAssembly.dll` (IL2CPP); UE needs a `.pak/.utoc/.ucas` or `Content`; XNA needs
  `Content`/`.xnb`. A missing piece is `payload_complete: false` +
  `missing_payload[]` in profile.json and a `payload_missing` preflight blocker.
  Measured on the corpus: Cuphead and RACCOIN close; `gonext` (Unity exe + DLLs with
  no `*_Data`) is now named instead of dying in "Failed to load mono".
- **A non-PE exe is refused, not assumed PE64.** The candidate list is walked in
  score order until one scans as a PE (so a launcher at #1 no longer hides the real
  binary), and `synthesizer: REFUSED <game> - not a readable PE (…); architecture is
  never guessed` is logged when none does.
- **Screen synthesis: 1280x720 windowed by default.** Unity gets
  `-screen-width/-screen-height/-screen-fullscreen 0`, Unreal gets
  `-windowed -ResX=1280 -ResY=720`, and Unreal also gets a synthesized
  `GameUserSettings.ini` under `<title>\Saved\Config\Windows[NoEditor]` (written
  into the guest's C: drive) so a shipped 4K/high-VRAM default does not spend the
  5 GB Dev-Mode budget on buffers the compositor cannot show. `TRT_SCREEN=WxH`
  overrides the size; profile.json records `"screen"`. Covered by
  `tests/test_engine_synthesizer.cpp` stage 16. Not yet synthesized: Unity
  PlayerPrefs (registry) screen keys, and engine .ini files other than Unreal's.
- **`TRT_SYNTH_DRY_RUN=1` classifies and preflights without writing.** The
  corpus boot harness sets it so running the synthesizer over `corpus-local/`
  never drops `steam_appid.txt`/`.tiramisu/` into a title's folder.
- **`steam_appid` 480 is recorded as synthesized.** profile.json carries
  `steam_appid_synthesized` (a preflight note) so a Spacewar sandbox appid is never
  mistaken for the title's real AppID.
- **Disc-image mounting: discovery now covers `.cue` and subfolders.**
  `trt_iso_find_image_in_dir` searches two levels down, prefers a cooked `.iso`, and
  resolves a `.cue` sheet to its `FILE` track; every candidate must open as an image
  (a truncated `.bin` is skipped, not mounted). A folder that ships both a stray
  installer and a disc image now mounts the image when the image's best exe wins.
  Covered by `tests/test_iso.cpp` stage 6.

## Engine walls (open)

- **ARM64 is the current guest-arch wall.** `game-stage.py` stages PE32 (x86-32)
  via the in-tree x86-32 JIT/interpreter (`tools/game_stage`/`src/host/main.cpp`)
  but refuses ARM64. PE32 is still experimental: no 32-bit title has a console
  completion artifact yet. ARM64 would need a separate interpreter/JIT and
  ABI decision (docs/console-type.md and docs/04-support-roadmap.md).
- **Xbox GDK / GameOS packages are not Windows targets.** An x64 Scarlett/GDK
  build (`MicrosoftGame.Config`, `gameos.xvd`, `xgameruntime`/`gamingservices`
  imports) is a console package, not a Win32 desktop game. The LAN dashboard and
  `tools/auto-compat.py` now flag it as unsupported instead of showing a
  misleading D3D11 badge. Tiramisu does not bypass platform or DRM checks.
- **D3D12 execution beyond the triangle gate.** Device/queue/list/PSO/draw/fence/present
  gate passes (`test_d3d12_triangle`); real game draw paths (descriptor tables,
  compute, barriers) and hardware execution remain unverified.
- **Video decode** — unimplemented; built-in Bink/MF paths parse headers cleanly and skip cutscenes without soft-locks, while decoded video frames remain unavailable without a game-shipped native DLL.
- **VFS case sensitivity** — FIXED: `trt_vfs_resolve_case_insensitive()` walks path components case-insensitively as a fallback when exact path doesn't exist. Fast path (exact match) unchanged for performance.
- **Universal stub fallback** — NEW: unknown DLLs and missing symbols now auto-register as STUB (fail-visible, returns 0) instead of failing the import table. Games boot instead of crashing on missing exports. Calls are logged as STUB for visibility.
- **Wwise audio** — built-in `.bnk` (`BKHD`/`DIDX`/`DATA`/`HIRC` sounds & containers) + `.wem` PCM/ADPCM/embedded-Ogg Vorbis decode & RTPC volume are gated offline; custom stripped-header Wwise Vorbis codebooks and DSP effects still need native `AkSoundEngine.dll` or further codec work.
- **Crash reporting network POST** — setting toggle + local crash.log writing implemented. Network POST requires maintainer endpoint setup (see docs/crash-reporting-plan.md). Local payload shape is exercised offline via `tools/crash_report_preview.py`.
- **MinGW-compiled games** — low API coverage (e.g. botw-native 41.9%) due to GCC CRT function names not in bridge tables.
- **Performance profiling** — no baseline measurements exist; needs real hardware.
- **Miles audio** — built-in `mss32.dll`/`miles.dll` decodes WAV/MP3/Ogg buffers and streams into the host mixer and reports completion cleanly (offline-gated); proprietary MSS compressed banks still prefer a game-shipped native DLL.
- **Kernel anti-cheat (EasyAntiCheat/BattlEye/Vanguard)** — unsupported by contract. Tiramisu does not bypass anti-cheat or DRM; a title that requires them is Tier X, not a work item.
- **Per-title quirks remain.** `tiramisu.profile.ini` is the supported override channel, but archive formats, launchers, save formats, and engine quirks can still require title-specific work. Generic provisioning removes bridge-registration boilerplate, not the need to validate a title.

## Host / tooling

- **VCLibs dependency path (Windows) unverified** in `console.py install`.
- **Sanitizer gate coverage** — `tools/sanitize-gate.sh` now builds and runs **78** offline suites ASan/UBSan-clean (`test_guest_eh` is skipped under ASan/TSan because its synthetic stack frames sit outside sanitizer unwinding; plain `tools/build-test.sh` owns EH). `tools/tsan-gate.sh` runs **77** offline suites TSan-clean (`test_guest_eh` and `test_wave1` skipped under TSan because `test_wave1` invokes `dispatch_exception_ctx` from a POSIX `SIGSEGV` handler; both run in `sanitize-gate.sh` and `build-test.sh`).
- **Four `test_d3d.cpp` fixtures (`-Wc99-designator`)** — FIXED: `g_dev_vtbl`, `g_ctx_vtbl`, `g_sc_vtbl`, and `g_real_factory_vtbl` now use positional/constructor initialization with zero `-Wc99-designator` warnings in `tools/build-test.sh`.
- **Crash reporting** — local crash bundles implemented and gated (`crash_report_write`, dashboard bundle export); network POST is plan-only until a maintainer endpoint is set up (see `docs/crash-reporting-plan.md`).

## Honesty contract

Nothing is removed from this list without a measured artifact or a gate pass. If a
wall moves, update `GAP-MAP.md` and this file in the same change.