# Changelog

## [Unreleased] — 0.2.72.0 candidate

- **Read-only game memory budget:** the TV and web settings now show the
  effective memory budget instead of an editable slider. `settings.ini` and
  per-game profiles still support `memory_budget_mb`, clamped to 1024–5120 MB
  (the Xbox limit).

- **Kernel32 VEH (HotSpot JVM safepoint / implicit null checks):** harden PE64
  `AddVectoredExceptionHandler` / `RemoveVectoredExceptionHandler` dispatch for
  `PAGE_NOACCESS` safepoint polls and null-pointer traps. Linux `SIGSEGV` now
  translates the full FXSAVE block (x87 + XMM + MXCSR) into the Win64 `CONTEXT`,
  guards faulting-RIP instruction probes so execute faults on `PAGE_NOACCESS`
  code pages reach the VEH chain instead of crashing the signal handler, and
  unblocks fault signals around guest VEH calls so nested faults dispatch
  recursively. Re-armed polling pages whose handler repairs page protection and
  returns `EXCEPTION_CONTINUE_EXECUTION` with unchanged RIP/RSP now reset the
  no-progress retry budget instead of being killed after 8 safepoints. Removed
  the unconditional `[deh]` stderr tracing from the hot exception path (kept
  behind `TRT_EH_TRACE`). Verified offline by the new `tests/test_bridge.cpp`
  suite (null read/write, PAGE_NOACCESS read/execute, GPR/XMM-safe CONTEXT
  round-trip, 20x re-armed safepoint page, nested VEH fault, ordering/removal,
  and fatal unhandled-fault surfacing). Xbox hardware execution remains
  unverified.

- **Kernel32 / W^X JIT write-back demotion:** added thread-safe, 4 KB
  page-granular RX -> RW demotion on write faults (`trt_va_try_demote_rw_at`)
  for pages originally requested as RWX (`PAGE_EXECUTE_READWRITE` /
  `PAGE_EXECUTE_WRITECOPY`) under UWP W^X fallback. Re-arms `pending_rx` so
  incremental JITs (Unity Mono/IL2CPP, LuaJIT, V8, HotSpot) can emit or patch
  code into already-executed pages without crashing with `0xC0000005`.
  Serializes transitions under `g_va_mu`, handles multi-thread raced faults,
  honors `FlushInstructionCache` and guest `VirtualProtect` (explicit
  RX/RO/NOACCESS disarms `jit_rwx`), guards against same-page self-write
  livelock and high-frequency thrashing, and leaves real AVs on non-RWX pages
  reaching guest SEH/VEH unchanged. Offline gate: `test_wx_jit` (39/39),
  `test_wave2` (206/206), `test_membudget` (170/170), `test_guest_eh`
  (24/24); Xbox console verification still pending.

- **Exit-127 loader fixes & actionable failure diagnosis:** expanded
  `trt_has_system_runtime` and `builtin_module_fallback` beyond `msvcp140*`
  to cover all console runtime aliases (`vcruntime140*`, `concrt140*`,
  `vcomp140*`, `d3dcompiler_4*`, `xinput*`, `ucrtbased`,
  `mincore/onecore/onecoreuap/windowsapp`) and API-set contracts; normalized
  `..` segments and recognized `C:\Windows\`, `System32\downlevel\`, and
  `SysWOW64\downlevel\` in `can_use_system_module_for_path`; fixed
  `GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS)` for bridge
  functions via `trt_module_find_by_fn`; recorded failed PE32 `LoadLibrary`
  loads into `e127log`; and wired structured exit-127 root-cause classification
  (missing DLL, missing export, unloaded module, unimplemented API, guest debug
  message) into `launch_failure.{h,cpp}` and `main.cpp` so the failure card,
  per-game log, and support verdict name the specific blocker. Offline
  regression coverage added in `tests/test_exit_127_rootcause.cpp` (31/31)
  and wired into `tools/build-test.sh`.

- **Host (P0):** smart main-executable selection. The shelf now ranks candidate
  binaries through a shared, deterministic heuristic
  (`src/host/exe_selection.h`) instead of picking the first exe it finds. It
  rejects known non-game binaries (`UnityCrashHandler*`, `CrashReportClient*`,
  `UE*Prereq*`, `vcredist*`/`*redist*`, `DXSETUP*`, `unins*`, `dotnet*`,
  `SteamService*`, `bootstrap*`, `updater*`), deprioritizes generic
  `launcher.exe`/`config.exe`/`settings.exe` whenever a real game binary is
  present, prefers `*-Win64-Shipping.exe` and `Binaries/Win64` layouts, and
  prefers PE64 over PE32 (Hades/Terraria/Stardew `x64/` vs `x86/`). This fixes
  the Cuphead class of report where the host launched `launcher.exe` instead
  of the Tier-S `Cuphead.exe`. An explicit `tiramisu_exe.txt` entry or a
  user-saved shelf pick still overrides the ranking. Covered offline by
  `tests/test_exe_selection.cpp`.
- **Registry (fixes #24):** corrected the predefined HKEY table so
  `HKEY_CURRENT_CONFIG` is `0x80000005` and `0x80000004` is the live
  `HKEY_PERFORMANCE_DATA` pseudo-key (plus `HKEY_CURRENT_USER_LOCAL_SETTINGS`),
  added both zero- and sign-extended (`0xFFFFFFFF8000xxxx`) handle spellings,
  seeded HKCC's `CurrentVersion` values, and serialized the open-handle table
  so parallel Source/Steam threads cannot collide on a handle slot. Adds
  regression coverage in `tests/test_reg.cpp` for every predefined HKEY in both
  forms, HKCC subkeys, and concurrent open/close.
- **PE32 x86-32 interpreter coverage:** added the measured PE32 ALU opcodes
  (`0x10` ADC r/m8,r8 and `0x22` AND r8,r/m8) plus their immediate/group
  siblings (`0x04/0x0c/...`, `0x80`, `0xa8`, `0xf6`, `0xfe`, `0xc0`), the
  `0F` CMOVcc/CMPXCHG/XADD/IMUL forms, SSE scalar moves/arithmetic and
  conversions, and an x87 scalar stack. ALU flags (CF/OF/ZF/SF/PF) are now
  computed at the instruction's 8/16/32-bit width. Offline
  `tests/test_x86_32.cpp` (build-test §3c-bis) checks the encoded
  instructions, flags, SSE lanes and x87 results. Offline only: the
  Geometry Dash DLLs and Xbox hardware were not re-measured.
- **OpenGL GLSL→HLSL (Godot 3 GLES3 / Love2D / Cocos2d-x):** `glsl_hlsl.cpp`
  now covers real-world shader idioms: Euclidean `mod(x, y)` (never `fmod`, so
  Balatro swirl/CRT UVs stay correct on negative coordinates), vector-scalar
  `mod` overloads, 2-arg `atan` → `atan2` vs 1-arg `atan`, std140 block
  instances flattened into `cbuffer` members with correct 16-byte reflection
  offsets, `flat` varyings → `nointerpolation`, `gl_VertexID`/`gl_InstanceID`
  → `SV_VertexID`/`SV_InstanceID`, and `sampler2DMS`/`sampler3D`/
  `sampler2DArray` declarations with stage-correct `texelFetch` lowering.
  Covered by new Love2D/Balatro, Godot 3 GLES3, Cocos2d-x and sampler-fetch
  cases in `tests/test_opengl.cpp` (`test_opengl`: 204 passed, 0 failed).
- **Input (FPS):** cursor-locked `pad2kbm` mouse-look now feeds Unity FPS
  games correctly. While the guest hides the pointer (`ShowCursor(FALSE)`) or
  pins it with a degenerate 1x1 `ClipCursor` rect, `WM_INPUT` relative deltas
  from the right thumbstick stay exact at the screen edge, the virtual cursor
  roams the desktop so `GetCursorPos`-based look still advances, an absolute
  `PointerMoved` applies as relative motion instead of snapping aim back, and a
  `SetCursorPos(center)` recenter injects neither a delta nor a `WM_INPUT`
  spike. A normal `ClipCursor` to a real window rect still clamps as Windows
  does, so menus keep working. Offline regression tests cover the pinned-lock,
  recenter, and unlock transitions.
- **Title presets:** added a built-in ULTRAKILL preset (Steam AppID 1229490,
  Unity Mono x64 D3D11) that selects `pad2kbm` — native controller menu
  navigation is broken in ULTRAKILL, so the pad must drive the cursor-locked
  raw-mouse look — and caps the guest at 60 FPS. Also matches the
  `ULTRAKILL Demo` folder name.
- **Loader TLS (#26):** fix per-thread PE static TLS template materialization for
  engine-created guest threads (`CreateThread` / `_beginthreadex`). When a guest
  module with a PE TLS directory loads after worker threads already exist, the new
  template (and any growth of the per-thread `ThreadLocalStoragePointer` slots
  array) is now broadcast into every live thread's state and, on Windows, into the
  real TEB's `ThreadLocalStoragePointer` field while a guest call is active.
  Template raw bytes are clamped to the declared block size before copying so a
  malformed TLS directory cannot overrun the per-thread block. Thread-local TLS
  state is unregistered under the guard during thread teardown. Verified offline
  by `tests/test_tls_threads.cpp` (parked worker threads observe a late high-index
  template, zero-fill sizing, per-thread isolation, and oversized-raw clamping).
  Xbox hardware behavior remains unverified.

- **PE32 x86 JIT:** decode and execute hot SSE/SSE2 scalar and packed float
  instructions (`movss`/`movsd`, `add/sub/mul/div` in scalar single/double and
  packed single/double, `xorps`/`movaps`/`movups`, `comiss`/`ucomiss`/
  `comisd`/`ucomisd`, `cvtsi2ss`/`cvtsi2sd`, `cvttss2si`/`cvttsd2si`,
  `cvtss2sd`/`cvtsd2ss`) and common x87 FPU operations (`fld`/`fstp`,
  `fadd`/`fsub`/`fmul`/`fdiv`, pop forms, and `fcomip`) inside basic blocks,
  with direct JMP/JCC block-to-block chaining bounded by the step budget,
  stop flag, and `code_epoch` invalidation. The interpreter's scalar SSE
  upper-lane preservation, scalar load upper-lane zeroing, `cvtsi2*` upper
  zeroing, x87 pop-stack index, and x87 compare flags were aligned so both
  engines are bit-exact. `tests/test_pe32.cpp` adds SSE/SSE2, x87, and
  chaining parity regressions that compare full CPU state and memory against
  `x86_step()` and check reduced block exits. Unsupported encodings still end
  the block before the opcode and fall back to `x86_step()`.
- **ntdll/kernel32 (Unity IL2CPP SEH):** `trt_RtlVirtualUnwind` no longer
  dereferences guest memory directly. Every stack read (UWOP_PUSH_NONVOL,
  UWOP_SAVE_NONVOL[_FAR], UWOP_SAVE_XMM128[_FAR], UWOP_PUSH_MACHFRAME and the
  return-address pops), the 12-byte `RUNTIME_FUNCTION`, the `UNWIND_INFO`
  header, the whole `UNWIND_CODE` slot array, and the chained/handler tails now
  go through a kernel-backed fault-safe reader (`process_vm_readv` on Linux,
  `VirtualQuery`+`memcpy` on UWP). A stale RSP or a `UNWIND_INFO`/`UNWIND_CODE`
  record that straddles an unmapped page now fails with a named `ehfix:`
  diagnostic and a clean "no handler" verdict instead of a host SIGSEGV — the
  exact UnityPlayer/GameAssembly/baselib crash shape (`COMPATIBILITY.md` Go
  Next entry). A wild `image_base` is rejected up front with its own named
  diagnostic. `tests/test_unwind_safety.cpp` grows from 6 to 12 cases (25
  checks): valid minimal unwind still restores rbp/rsp correctly, and malformed
  metadata, stale RSP, wild base, truncated header/slot table, unmapped
  SAVE_NONVOL frame and chained self-loop all stop cleanly with no signal.
- **Terraria XNA/XACT path:** `third_party/fna` now builds the missing
  `Microsoft.Xna.Framework.Xact` 4.0.0.0 type-forwarder assembly (7 XACT
  audio types forwarded to the FNA core/FAudio), so Terraria's Windows exe
  binds its XACT references instead of failing to load the assembly.
  `tools/build-host.sh` requires it and packages it in `<install>/fna`.
  New offline probes play a synthesized XACT engine/wave bank/sound bank
  through `AudioEngine`/`WaveBank`/`SoundBank`/`Cue` under embedded Mono
  (`tests/probe_xact.cs`, section 46a) and mirror Terraria's Steamworks
  `RestartAppIfNecessary(105600)` -> `Init` order through the real
  CSteamworks door (`tests/probe_steamworks.cs`, section 46b). Console
  XACT output with Terraria's real content remains
  console-verification-pending.
- **Steamworks.NET flat C API (P0, issue #32):** complete the versioned
  accessor surface CSteamworks.dll imports. `SteamAPI_SteamUser_v022`,
  `SteamAPI_SteamFriends_v016`, `SteamAPI_SteamRemoteStorage_v015`,
  `SteamAPI_SteamInput_v003/004`, `SteamAPI_SteamNetworkingSockets_SteamAPI_v008..v011`,
  `SteamAPI_SteamNetworkingUtils_SteamAPI_v003`, and the matching game-server
  networking names now resolve to the layout-correct interface instead of being
  missing (a missing accessor is a null call that faults inside CSteamworks.dll,
  reported as `0xC0000005 at CSteamworks.dll+0xa380`). `SteamInput_v005` is
  corrected from the legacy controller layout to the SteamInput006 layout it
  actually uses. `SteamAPI_Init/InitEx/InitFlat` now resolve and publish the
  AppID from `SteamAppId`/`SteamGameId` or `steam_appid.txt` (game dir, exe dir,
  then cwd) before guest entry, so non-DRM Steamworks.NET titles get a real
  AppID and Spacewar's 480 placeholder is never adopted. New offline test
  `tests/test_steam_flat_api.cpp` proves all 54 checks. SteamStub DRM is still
  never circumvented: the log keeps naming it as an auth-only refusal.
- **Packaging (P0):** restore the Mono framework facades dropped from the 0.2.71.0
  MSIX. `tools/build-host.sh` now copies `/usr/lib/mono/{4.5,gac}` with `-L`
  (dereference) and calls the shared `tools/check_mono_layout.sh`, which requires
  all eight symlinked facades (`System`, `System.Core`, `System.Xml`,
  `System.Configuration`, `System.Security`, `System.Numerics`, `Mono.Security`,
  `Mono.Btls.Interface`) plus `mscorlib` to be real non-symlink regular files with
  valid MZ/PE headers and non-truncated size; `tools/pack.sh` repeats the same
  check on the packed MSIX round-trip. `tools/test_mono_facade_gate.sh` exercises
  the checker (symlink, missing-per-facade, corrupt/non-PE and truncated cases)
  and is now wired into `tools/build-test.sh`. Without this, Celeste and every
  FNA/managed XNA title dies at startup with
  `BadImageFormatException ('System, Version=4.0.0.0')`. Offline verification
  only; a device run with the rebuilt package remains pending.
- **Docs:** added the 2026-12-30 entry to `docs/work-log.md` and
  corrected the README/known-issues claims that still described Celeste as
  playable on 0.2.71.0.
- **Internal storage installs (issue #28):** LAN uploads, Device Portal ZIP
  imports, direct URL downloads and USB copies now all use the selected
  internal games root (D: Dev Drive when available, else LocalState/U:) and
  stage incoming files on the same volume. Previously the transfer server
  hardcoded `LocalState\games` and `LocalState\incoming`, so installing a
  large game filled the small U: pool and reported "not enough space" even
  when D: had room. Added install-target path selection/validation and
  same-volume staging in `src/host/install_target.{h,cpp}`, wired through
  `webxfer`, `usb_storage`, `portal_drop` and `main.cpp`, plus the
  `dev_drive_games` toggle in the web dashboard settings and internal target
  info in `/api/storage`. Offline gate: `test_install_target` (48 checks) and
  the updated `test_webxfer` suite; console hardware proof still pending.
- **.NET 6/8 CoreCLR (offline):** the engine synthesizer now detects modern
  apphosts from `*.runtimeconfig.json` beside the executable or a bundled
  `hostfxr.dll` / `coreclr.dll` pair, records the evidence in
  `.tiramisu/profile.json`, and injects
  `DOTNET_EnableWriteXorExecute=1`, `COMPlus_EnableWriteXorExecute=1`, and
  `DOTNET_TieredCompilation=0` into the guest environment unless a per-title
  flag already sets those keys. Stardew Valley (AppID 413150) gets a
  controller + 60 FPS title preset. Adds offline tests for .NET 6 apphost
  detection, .NET 8 runtimeconfig-only detection, hostfxr/coreclr folder
  detection, and native-title non-detection; Xbox hardware launch of
  Stardew Valley 1.6+ remains unverified.
- **Docs:** added `docs/build-from-source.md` with the complete Linux
  prerequisite checklist and build order — LLVM 19, the external
  `uwp-crossbuild` wrapper, the xwin SDK cache, Mono 6.8 + `mcs`/`monodis`,
  `makemsix`, `osslsigncode`, CMake + SDL2, Vulkan headers + Lavapipe, and
  Python + Pillow.
  The README, CONTRIBUTING, and maintainer handbook now link it, and
  `tools/build-test.sh` runs `tests/py_tools/test_build_docs.py` so the guide
  cannot drift. Removed three empty root `diag-*.txt` runtime markers and
  gitignored future ones.
- **LWJGL 2 display/input (Slay the Spire, Project Zomboid, Minecraft 1.12.2
  and earlier):** `guest_opengl.exe` now replays LWJGL 2's
  `src/native/windows` sequence — `EnumDisplaySettingsW`, `RegisterClassW` +
  `CreateWindowExW`, `GetDC` + `ChoosePixelFormat`/`DescribePixelFormat`/
  `SetPixelFormat`, a WGL context made current on the real window DC,
  `SwapBuffers`, the `PeekMessage`/`Translate`/`Dispatch` pump delivering
  posted `WM_KEYDOWN`/`WM_MOUSEMOVE` to the guest `WndProc`, keyboard state
  (`GetKeyboardState`/`MapVirtualKeyW`/`ToUnicode`), cursor clip/position and
  `ChangeDisplaySettingsW`/`DestroyWindow` teardown. `test_opengl` asserts the
  new result bits and `test_input` covers the cursor-grab/input surface
  (`SetCapture`/`GetCapture`/`ReleaseCapture`, `LoadCursorW`/`SetCursor`,
  `TrackMouseEvent`, `GetSystemMetrics`, `GetDoubleClickTime`,
  `GetKeyNameTextW`, `GetKeyState`). The existing `user32`/`gdi32`/`opengl32`
  bridges already served every call; the fixture is the regression proof.
- **FNA/MonoGame launcher:** `src/trt/mono_host.cpp` now aliases managed
  references named `MonoGame.Framework` or `FNA` to the packaged FNA
  `Microsoft.Xna.Framework` core (a game-local assembly still wins). Offline
  `test_fna_alias` probes cover both alias names, and `test_fna_platform`
  remains 68/68. The FNA binding probe now runs under the gate's saved Mono
  6.12 assembly dir when 6.8 is bind-mounted for runtime tests.
- **FSB5 Vorbis ABI regression:** all `stb_vorbis` callers now share
  `src/trt/stb_vorbis_abi.h` with `static_assert`s pinning the 24-byte
  `stb_vorbis_info` layout. New `test_stb_vorbis_layout` +
  `test_fsb5_vorbis` compare the canonical layout against the vendored 1.24
  definition and decode a fixture through both Ogg and an FSB5 Vorbis
  container, including 32 byte-identical repeat decodes. `fsb_decode` remains
  off by default pending on-device verification.

## [0.2.5.12] — Cuphead rendering and input

- Fix D3D11 presentation state isolation, DXBC signature blobs, and the Win32 window sizing sequence used by normal Play.
- Synchronize XInput packet numbers with controller state changes.
- Publish the signed standard package verified with Cuphead at 1280×720 on Xbox Series S.

[Complete 0.2.5.12 notes](docs/releases/0.2.5.12.md)

## [0.2.5.1] — Dashboard preview, circular imports, and render diagnostics

- Restored and packaged the standalone controller-friendly dashboard preview.
- Integrated two-phase PE64 dependency loading and tested mutually importing
  DLLs and load rollback.
- Added D3D11 backbuffer identity and output-mask counters to the render report.
- Updated contributor and release documentation and removed internal prompt files.

[Complete 0.2.5.1 notes](docs/releases/0.2.5.1.md)

## [0.2.5.0] — USB and Device Portal imports, loader and middleware updates

- Added automatic USB discovery improvements and the Device Portal
  `LocalState/TiramisuGames` drop folder for unpacked games, disc images,
  and automatically imported ZIPs. Updated the beginner tutorial for all
  transfer paths.
- Added requester-aware dependency reports, on-demand root DLL loading for
  disc images, PE32 module and TLS work, and expanded Windows API coverage.
- Integrated the host refactor, FMOD and Wwise codecs, EOS and Galaxy
  fallback bridges, PE32 ABI additions, and state-preserving D3D11 blit.
  Added DirectStorage queues and broader rendering, input, and console
  diagnostics.
- Improved Steam install readiness, dashboard settings, atomic file uploads,
  and original Xbox One-family profiles. Recorded Series S evidence with the
  exact build and unreached milestones for each tested game.

The [complete 0.2.5.0 release notes](docs/releases/0.2.5.0.md) include setup,
all subsystems, known limitations, the commit history, and a file inventory.

## [0.2.4.12] — Steam Zstd chunks
- **Zstd-compressed Steam depot chunks now decode on Xbox.** The downloader
  understands Valve's `VSZa` container (8-byte magic + CRC header, inner Zstd
  frame, 15-byte `zsv` footer) and links the bundled decoder-only Zstandard
  1.5.6 library, so no external DLL is needed. This fixes newer depots that
  previously stopped with `unsupported Steam chunk codec VSZa (zstd not
  bundled on Xbox)`, including Bloons TD Battles and Terraria (both verified
  live) and BAPBAP.
- **Verified live on 0.2.4.12:** Bloons TD Battles (98.9 MB) and Terraria
  (766.7 MB) both downloaded through the `VSZa` path and reached `Ready to
  Play`; both had stopped at the first Zstd chunk on 0.2.4.11.
- The existing LZMA `VZa`, PKZip, and uncompressed chunk paths are unchanged.
- Added `docs/xbox-one-family.md`: hardware/API support map and acceptance
  matrix for Xbox One, One S and One X (untested targets).

## [0.2.4.11] — console verification
- **Steam depot download now works on Xbox Series S (live hardware proof).**
  HoloCure - Save the Fans! (app 2420510, depot 2420511) downloaded
  350,567,919 bytes (334.3 MiB) through CM PICS + per-CDN token, extracted to
  `LocalState\games`, and appeared on the TV shelf as `x64 D3D11 Ready` with
  status `Ready to Play`. Peggle Extreme (app 3483, depot 3484) also
  downloaded its 23,356,380-byte depot and reported `Ready to Play`; both logs
  show nonzero manifest request codes and no CDN 401.
- **Steam manifest authorization fixed:** the manifest request code is now
  requested from the CM with the unified
  `ContentServerDirectory.GetManifestRequestCode#1` service call instead of
  the WebAPI GET that returned an empty code. The public branch omits
  `app_branch`, matching SteamKit, because sending `"public"` is treated as a
  branch mismatch. Without a valid code the CDN returns HTTP 401.
- **Per-host CDN auth tokens:** each selected content server now gets a
  `ContentServerDirectory.GetCDNAuthToken#1` token, which is appended to
  manifest and chunk URLs as `?token=`. CDN URLs use the server's `vhost`
  (the host SteamKit uses for content requests) instead of the edge `host`,
  and manifest/chunk failures now log the token state.
- Prior fixes landed on the way: stack-lifetime crash in CM WebSocket
  callbacks, PICS appinfo field numbers, brace-depth depot parsing, CM unified
  manifest-request-code + per-host CDN auth token, vhost URLs, and Adler-32
  chunk verification. No DRM bypass; games you own only.

## [0.2.4.8]
- **Steam depot chunk verification fixed:** the downloader compared a SHA-1 of
  the decrypted plaintext with the manifest's chunk ID, but that ID is the CDN
  address and does not hash the plaintext, so every title failed at its first
  chunk with "chunk SHA-1 verification mismatch". Chunks are now checked against
  the manifest's Adler-32 (zero seed) and uncompressed length, matching Steam's
  `DepotChunk` contract, with the compressed length checked before decryption.
- **VZ chunk footer parsing fixed:** the decompressed size is the four bytes
  before the trailing `zv` marker, not the last four bytes, and the LZMA stream
  ends before the 10-byte footer.
- **Manifest request code parsing:** accept the code as either a JSON string or
  a number.

## [0.2.4.2]
- **Steam depot discovery fixed:** `ClientPICSProductInfoRequest` supplies a
  source job ID so the CM associates the response with the request, and reads
  appinfo from the response `apps` message. (`apps` is field 2; field 1 is
  `packages`, so the previous "wrong field" diagnosis was backwards.)

## [0.2.4.1]
- **Steam download crash fixed on console:** the CM WebSocket `MessageWebSocket`
  callbacks captured a stack-allocated session that was destroyed before the
  delegates were; the session is now shared and keept alive by its callbacks.
- **Steam appinfo parsing rewritten:** scan the `depots` block by brace depth,
  keep only Windows-eligible depots (ignore Linux/macOS-only and redist), and
  choose the largest public manifest. Console test with HoloCure (2420510) no
  longer crashes and no longer reports "no Windows depot found" for every title.

## [0.2.4.0]
- **Pre-launch PE compatibility badges (`/games` & TV UI):** Dashboard scans every game executable (`x64` vs unsupported `32-bit x86`, D3D11/D3D9/Vulkan/OpenGL/D3D12, EasyAntiCheat/BattlEye detection) and flags unsupported builds clearly before launch. Xbox GDK/GameOS console payloads (`MicrosoftGame.Config`, `gameos.xvd`, `xgameruntime`) are now flagged as unsupported instead of looking like D3D11 games.
- **One-click Save Backups & Restore (`/api/backup-saves`, `/api/restore-saves`):** Download or restore `drive_c`, `profiles`, and `settings.ini` as a `.zip` directly from the LAN dashboard before Dev Mode package updates wipe `LocalState`.
- **One-click Debug Bundle (`/api/debug-bundle`):** Export `tiramisu-debug-bundle.zip` (`tiramisu.log`, `settings.ini`, crash reports, PE compatibility summary) for fast GitHub bug/compatibility reports.
- **Mobile & Safari Folder Upload Guidance (Issue #1):** Detect unsupported `webkitdirectory` pickers on mobile browsers and guide users cleanly to `.zip` upload or Xbox USB drives.
- **KBM edition preserved in every release:** `tools/release.sh` builds and packs both `Tiramisu.msix` + `dev.cer` (public `Xan.Tiramisu`) and `Tiramisu-EdgeSpoof.msix` + `edge-dev.cer` (experimental Edge identity for Xbox hardware-mouse passthrough). The Edge/KBM artifact is never dropped from the release; `tools/pack.sh EDGE_SPOOF=1` now actually stages, signs, and verifies it again (the support had regressed out of pack.sh).
- **Documentation & Community Templates:** Added Windows/browser Xbox Device Portal install guide, Game Compatibility & Bug Report `.github/ISSUE_TEMPLATE` forms, and scope FAQ in `README.md`.

## [0.2.3.9]
- **Obsidian & Champagne UI + XMB Silk Waves:** Rebuilt Direct2D/D3D11 console UI with 4-card widescreen cinema shelf, 1920px HD Steam hero banners, 0.34s hero crossfades, animated 5-ribbon XMB wave background, procedural XAudio2 UI SFX, and 2-step safe game uninstall.
- **HD Boot Animation & Chrome App Branding:** Added `1280x720 @ 24 fps` stereo startup animation (`boot_anim.tanim`), transparent metallic chrome icon (`package/branding/logo.png`), and `#000000` splash handoff.
- **Xbox Storage & Transfer Reliability:** Initialized `LocalState\games` and `LocalState\incoming` at boot, preserved USB drive games across rescans, hardened `/api/download-url` (`.zip` + `.iso/.bin/.img`), and auto-persisted Steam AppIDs.
- Fixed Celeste (managed XNA titles) crashing with `Could not load Microsoft.Xna.Framework.Game`: package FNA substitute assemblies into `<install>/fna` in `tools/build-host.sh` and default Mono's `assemblies_path` to them in `src/trt/mono_host.cpp`.
- Added DirectStorage (`dstorage.dll`, `dstoragecore.dll`), Bink 2 (`bink2w64.dll`, `binkw64.dll`), Oodle (`oo2core_*`), and geo/locale bridge stubs, plus `tools/auto-compat.py`.

Format: [Keep a Changelog](https://keepachangelog.com/). Versions follow the
AppxManifest `Version` field (`Major.Minor.Patch.Build`).

## [Unreleased]

### Added
- Offline console pipeline rehearsal: `tests/py_tools/fake_portal.py` (TLS, CSRF,
  basic auth) + `tests/py_tools/test_console_e2e.py` (install → upload →
  rerun-skip → launch → proof, plus error paths).
- Generated title matrix: `tools/title-matrix.py` (`--check`) +
  `docs/proof/titles.json`, with `<!-- title-matrix:measured -->` markers in
  `docs/title-matrix.md`. `console.py proof` now points at `proof.json` +
  the generator.
- FSB5 hardening: `trt_fsb5_header_sane` / `trt_fsb5_sample_sane` envelope
  checks, 64-bit name-table compare, `bad_alloc` guards in `fsb_parse` and
  `get_decoded`. Offline `tests/test_fsb5_sanity.cpp` (15 checks) wired as
  build-test §43c.
- Console-usable FSB5 toggle: `fsb_decode` setting (ini key + per-game
  `tiramisu.profile.ini`), pushed from `main.cpp` via `trt_fsb5_set_console_decode`.
- `game-stage.py --set KEY=VALUE` for per-game ini + `settings` in `staging.json`.
- `docs/known-issues.md`, `docs/troubleshooting.md`, `docs/crash-reporting-plan.md`.

### Fixed
- `console.py` now prints `ERROR: …` on connect failure instead of a traceback.
- `devportal.py` misleading 401 message corrected.

### Changed
- `docs/title-matrix.md`, `GAP-MAP.md`, `docs/04-support-roadmap.md`, `README.md`
  updated to reflect measured vs. unmeasured state.

## [0.2.2.171] — current shipped build

Baseline. See `git log` for prior history.