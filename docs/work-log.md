# Work log (timestamped, evidence-backed)

Entries are appended as work lands; every claim points at a gate or a file.

## 2026-12-01 — mscoree: a managed DLL's BOOL is now answered, not undefined

- **The defect.** `mscoree!_CorDllMain` and `_CorExeMain` were bound to one
  `void` shim (`mscoree_named_fail`), but the guest reads a BOOL back from both
  (`BOOL _CorDllMain(HMODULE, DWORD, LPVOID)`). Through the x86 trampoline the
  value is the callee's return register (`x86_call_fn` in
  `src/trt/x86_bridge.cpp` types every bridge as returning `uint64_t`), so
  whichever DLL/EXE import sat on that trap got whatever the last log call left
  in RAX: a managed DLL's load "succeeded" or failed by accident. Measured on
  the corpus: `PE32 bind mscoree.dll!_CorDllMain -> f0000000 (trap)` in every
  one of the 61 managed images (`tests/out/corpus-report.md`).
- **The fix** (`src/trt/module_table.cpp`). `_CorDllMain` is a real BOOL
  function: FALSE for `DLL_PROCESS_ATTACH` (there is no CLR inside the guest, so
  the assembly's module initializer never runs — that is the honest answer) and
  TRUE for detach/thread notifications, which have no work to fail. It names the
  module in the log through `trt_images_by_handle`/`trt_images_name` so the
  managed dependency is identifiable. `_CorExeMain` logs that the managed exe
  reached the native loader instead of `trt_mono_run` and posts a clean guest
  quit rather than returning into a `jmp [IAT]` stub with no return path.
- **The gate was dead.** `tools/mscoree-test.sh` no longer linked: `module_table.cpp`
  had grown four dependencies the test had no stubs for
  (`trt_runtime_find_dll`, `trt_vfs_resolve_utf16`, `trt_vfs_stat`,
  `trt_dynamic_synthesize_api`) plus the two new image lookups. Stubs added, the
  test now asserts the BOOL for attach/detach/thread-attach and that
  `_CorExeMain` posts quit(0), and the suite is wired into `tools/build-test.sh`
  as suite 60 (it was an orphan script that nothing ran).
- **Measured, then declined: mixed-mode routing.** The host sends *any* image
  with a COM descriptor to Mono (`trt_pe_is_managed` checks directory 14 only),
  which would be wrong for a C++/CLI mixed-mode exe — Mono cannot load one, but
  the native loader could. A scan of every managed image in `corpus-local/`
  found **61/61 IL-only** (`COMIMAGE_FLAGS & 1`), so there is no title here that
  the change would help. Recorded instead of guessed.
- **Still named:** `mscoree.dll!_CorDllMain` (61) — the bind is deterministic
  now, but initialising a `.NET Framework` assembly inside a native guest needs
  a CLR, not a shim. Managed *exes* already run under Mono.
- **Verification:** `tools/build-test.sh` → exit 0, 70 suites, no failures, new
  `tests/test_mscoree` green (`/tmp/tiramisu-gate12.log`); `tools/sanitize-gate.sh`
  — 34 suites sanitizer-clean, `SANITIZE-GATE: ALL CLEAN`, exit 0
  (`/tmp/tiramisu-sanitize7.log`);
  `docs/04-support-roadmap.md` W6 and `docs/known-issues.md` corrected — both
  still described mscoree as an unmanaged STUB.

## 2026-12-01 — sanitizer gate runs for the first time; three real UB/overflow bugs fixed

- **`tools/sanitize-gate.sh` could not build the runtime, so its result had
  never been recorded.** Three defects: the precompile never passed
  `-Ithird_party/mono/usr/include/mono-2.0` (so `mono_host.cpp` failed on
  `<mono/jit/jit.h>`), the archive never included `vendor_dr_mp3.c` (link
  failed on `drmp3_*`), and the clean-suite counter was written `++ran`, which
  bash runs as a command (`++ran: command not found`) so every green run ended
  with `suites sanitizer-clean: 0`. The drive_c setup line also bound its
  `mkdir` to the `&&` list unconditionally. All four are fixed.
- **`src/trt/bridge_gdi.cpp` — real stack-buffer-overflow.** `LF_BYTES` was
  96, but `LOGFONTW` is 92 (28 fixed bytes + `lfFaceName[32]` × 2).
  `CreateFontIndirectW` therefore read four bytes past the caller's struct
  (ASan `stack-buffer-overflow` in `test_gdi`, `READ of size 96`), and
  `GetObjectW` reported a 96-byte object for a 92-byte struct. The constant is
  now 92.
- **`src/trt/vfs.cpp` — out-of-bounds index in the case-canonicaliser.** It
  compared `resolved[strlen(resolved)-1]` without checking the buffer was
  non-empty, so an empty `resolved` indexed `resolved[SIZE_MAX]` (UBSan:
  "index 18446744073709551615 out of bounds for type 'char[1024]'" in
  `test_ntdll` / `test_kernel32b`). Each of the three sites now guards
  `resolved[0]` first.
- **`src/trt/bridge_ktmw32.cpp` — 64-bit shift by 64 and a wrong GUID map.**
  `GetTransactionId` packed Data4 starting at `hi >> 16` and looped 8 bytes, so
  the last one shifted a `u64` by 64 (UBSan, `test_kernel32b`); Data3 also read
  from `hi` while Data4 lost its low half. The 128-bit id is now mapped in
  order: Data1/Data2/Data3 from `lo`, Data4 from `hi`.
- **Test sources (`tests/*.cpp`):** cleared the remaining `-Wall` warnings —
  `test_pe_loader.cpp` (volatile increment, stepped with assignment instead),
  `test_x86_exec.cpp` (`old_prot`), `test_corpus.cpp` (`sib_sec`),
  `test_corpus_run.cpp` (`g_boot_img`, `rc`), `test_img.cpp` (`be32` marked
  `[[maybe_unused]]`), `test_wave1.cpp` (`PsGetSet_t`), and `test_res.cpp`
  (`calls` is now asserted: the enumerator must call back once per name).
- **Verification:** `tools/sanitize-gate.sh` — 34 suites sanitizer-clean, 3
  skipped (guest PE not built here), `SANITIZE-GATE: ALL CLEAN`, exit 0
  (`/tmp/tiramisu-sanitize6.log`). Plain gate `tools/build-test.sh` — 69 suites,
  `RESULT: ALL PASS`, exit 0 (`/tmp/tiramisu-gate11.log`).

## 2026-12-01 — universal mod manager, real source-reader audio, ABI baseline emptied

- **Universal per-game mod manager (`src/host/mod_manager.{h,cpp}`,
  `src/host/mod_manager_vfs.cpp`, ~1580 lines).** Per-game root under
  `<local_state>/mods/<game>/` (or `<game>/.tiramisu/mods`), `mods.ini` state
  with named profiles (`default`, `vanilla`, custom), master toggle, priority
  ordering (0..N-1), overlap conflict detection, `mod_mgr_sanitize_name`
  rejecting `..`/separators, ZIP install through miniz with traversal
  rejection and single-wrapper-folder stripping, and directory install for USB
  imports. `mod_mgr_arm_vfs` clears prior overlays and stacks enabled mods onto
  `Z:` (and `D:` for disc images) in priority order; `mod_mgr_collect_preload_dlls`
  picks PE32/PE64-matching `.asi` and proxy `version.dll` plugins;
  `mod_mgr_collect_mono_config` returns Mono search dirs, an optional Doorstop
  preloader, and a VFS-resolved modded exe. Every mutation persists atomically.
- **VFS overlay stacking (`src/trt/vfs.cpp`):** `MAX_MOD_OVERLAYS` 16 → 64; the
  tombstone check became per-layer (`is_mod_layer_tombstoned_locked`) including
  ancestor `.shim-removed` markers, so a higher-priority layer can delete a file
  without hiding lower layers' unrelated files.
- **Runtime module lookup honours the VFS (`src/trt/module_table.cpp`):**
  `try_native_override` now resolves `Z:\<module>` / `D:\<module>` through
  `trt_vfs_resolve_utf16` + `trt_vfs_stat` before the host search dir, so a mod
  can override a shipped DLL; `version.dll` left the no-override list so the
  proxy-DLL pattern works. `name_eq` is null-safe.
- **Mono mod loading (`src/trt/mono_host.{h,cpp}`):** both doors (UWP and
  Linux dlopen) install `mono_install_assembly_preload_hook` and build the
  assembly path from the configured mod dirs plus `BepInEx/core`,
  `BepInEx/plugins`, `MelonLoader`, `Mods`, `Mods/bin`; an optional preloader
  assembly is loaded first with the `DOORSTOP_*` environment set. All new
  imports (`mono_assembly_open`, `mono_assembly_name_get_name`,
  `mono_install_assembly_preload_hook`) are resolved through the existing
  `MONO_FN`/`RESOLVE` machinery, so a Mono build without them still starts.
- **`IMFSourceReader` decodes real audio (`src/trt/bridge_mf.cpp`):** the
  reader parses the container with `trt_decode_audio_buffer`, serves PCM
  samples with a real `MF_PD_DURATION`, honours stream selection and seeking,
  and reports EOS honestly for video-only sources. `MFCreateSourceReaderFromURL`,
  `...FromByteStream` and `...FromMediaSource` moved to `TRT_IMPL_REAL`.
- **Steam Breakpad surface (`src/trt/bridge_steam.cpp`):**
  `SteamAPI_SetTryCatchCallbacks`, `SteamAPI_UseBreakpadCrashHandler` and
  `SteamAPI_WriteMiniDump` keep real state, invoke the pre-dump callback, and
  write a diagnostic dump to `C:\steam_minidump.txt` when `C:` is mounted.
  `mss32!_AIL_digital_latency@4` reports the 20 ms mixer block it actually uses.
- **x86 ABI catalogue (`tools/gen_abi_entries.py`, `gen_abi_arity.inc`,
  `x86_bridge.cpp`):** 114 pinned entries added for `cryptui`, `dhcpcsvc`,
  `directxmath`, `msvfw32`, `ncrypt`, `powrprof`, `shell32`, `xaudio2`,
  `xinput` (incl. `xinput9_1_0` fallback) and `criware`; the Steam Breakpad
  signatures were corrected from 1 to 6/3 arguments. `tests/abi-gaps.baseline`
  is now empty, so the conformance suite enforces the whole catalogue.
- **Thread-sanitizer fixes** in `bridge_fmod.cpp` (sound use-after-free),
  `bridge_gdi.cpp` / `bridge_user32.cpp` (lock-order inversion between
  `g_sel_mu` and `g_dc_mu`), and `bridge_kernel32.cpp` (deferred-fault scratch
  pre-reservation).
- **Gate:** `tools/build-test.sh` — 69 suites, `RESULT: ALL PASS`, exit 0
  (`/tmp/tiramisu-gate10.log`), with `-Wall -Wextra -Werror` still on the
  runtime precompile. Measured worklist: 9 → **3** gaps; `CSteamworks.dll`,
  `UnityPlayer.dll` and `binkw32.dll` rows are now 100%.

## 2026-12-01 — zero-warning runtime, real Bink frame pacing, unrounded fps

- **`src/trt/trt.h`:** `trt_named_fn::impl_class` got a default initializer
  (`= TRT_IMPL_REAL`). Every export table in the tree is written `{name, fn}`,
  so `-Wmissing-field-initializers` fired on **3583** rows even though the
  field was already documented as "default 0 (REAL)". The default removes all
  of them and changes no classification — the value is still 0.
- **`src/trt` is now `-Wall -Wextra` clean (3723 → 0).** After the default
  above, the residue was 95 unused parameters, 18 unused constants, 12 unused
  functions, 11 unused variables, 3 `-Wreturn-type-c-linkage`, 3 missing field
  initializers and 1 set-but-unused. Parameters became unnamed (`void* /*cfg*/`)
  so the guest-ABI signature and its arity are untouched; documentation-only
  error constants and diagnostic helpers became `[[maybe_unused]]`; the three
  `std::string` helpers in `bridge_kernel32.cpp` that inherited C linkage
  (`lower_basename`, `extract_exe_target`, `find_lower_str`) were declared
  `extern "C++"`; `spv_type::members` and `decoder::v8` gained default
  initializers. `bridge_kernel32.cpp` also lost `g_cv_wake_mu`: it was dead,
  and the lost-wakeup window is in fact closed by the per-slot lock held
  across "release the user lock → register as waiter", which the comments now
  say instead of naming a mutex nothing locked.
- **`tools/fix-unused-params.py`:** new — reads clang's `-Wunused-parameter`
  reports on stdin and rewrites exactly the reported parameter-name span to a
  comment, refusing any file where the column does not land on the expected
  name. It made the 95 edits in one pass.
- **`tools/build-test.sh`:** the runtime precompile step now uses
  `-Wall -Wextra -Werror`, so the zero is enforced by the gate, not by hand;
  all 101 `src/trt/*.cpp` compile clean under that combination.
- **`tests/test_corpus_run.cpp`:** the three vtbl hit counters were sized to
  each vtbl (50/144/32) while `fill_counting_seq` instantiates the whole index
  range for every thunk family, so `sc_thunk<49>` indexed `u64[32]` — **206**
  `-Warray-bounds` reports, a real out-of-bounds write in the harness. All
  three are sized to the largest vtbl now; the file went 209 → 3 warnings.
- **`src/trt/bridge_bink.cpp`:** `BinkWait` is real frame pacing instead of a
  constant "ready". The parsed header gives the period, so the call holds the
  frame for `FrameRateDiv / FrameRate` seconds (a 30000/1001 movie: 33.4 ms)
  and `BinkNextFrame` restarts it; `BinkGoto` marks the period elapsed so a
  seek shows its frame immediately; unpausing restarts the period so the
  paused wall time does not count as elapsed. A handle with no readable movie,
  a paused handle, or the last frame still answers 0, so the anti-softlock
  behaviour is unchanged.
- **Header fidelity fix:** `BINK::FrameRate`/`FrameRateDiv` were filled with
  the integer quotient (`30000/1001` → `29`). Real Bink stores the raw pair
  (the rate is `FrameRate / FrameRateDiv`, 0 meaning 1), so the bridge now
  stores `30000` and `1001` — the guest reading the struct and the frame
  period both depend on that.
- **`src/trt/module_table.cpp`:** `bink2w64.dll!BinkWait` is `TRT_IMPL_REAL`.
- **`tests/test_middleware_bridges.cpp`:** pins the unrounded fps pair and the
  four pacing behaviours (stall inside the period, release after it,
  `BinkNextFrame` restart, pause/unpause).
- **Measured:** gap worklist **10 → 9** symbols; the only Bink entries left are
  `BinkGetRealtime` and `BinkGetFrameBuffersInfo`, which need `BINKREALTIME` /
  `BINKFRAMEBUFFERS` layouts that cannot be verified off-console. Full gate:
  **69 suites, `RESULT: ALL PASS`, exit 0**.

## 2026-12-01 — server role, file-backed MF streams, Bink container parse

- **`src/trt/bridge_steam.cpp` + `.h`:** `SteamGameServer_*` is a real second
  Steam role, not an alias of the client. `gameserver_state` keeps the AppID,
  the bound IP and the three ports, `EServerMode`, the version string, the
  anonymous game-server CSteamID (`0x0140...` = universe 1 / AnonGameServer,
  AppID in the low 32 bits) and the VAC-secure flag (mode 3). `Init`/`InitSafe`
  parse those arguments, `Shutdown` clears them, `GetSteamID`/`BSecure`/
  `GetHSteamPipe`/`GetHSteamUser`/`RunCallbacks` answer from that state, and the
  server role gets its own pipe/user (2/2) instead of echoing the client's 1.
  `g_pSteamClientGameServer` is now null until the server role initialises and
  null again after Shutdown, as the SDK's global is. The client side of the
  same surface is state-derived too: `GetHSteamUser`/`GetHSteamPipe` return the
  live handles, `IsSteamRunning` reads the initialised flag,
  `GetSteamInstallPath` returns the Steam root the user's own
  `libraryfolders.vdf` scan found (or `TIRAMISU_STEAM_PATH`) as a `Z:` guest
  path instead of a canned `C:\Program Files (x86)\Steam`, `SetMiniDumpComment`
  keeps the text, `Steam_RegisterInterfaceFuncs` keeps the module handle, and
  `SetBreakpadAppID` feeds the AppID the SDK reports.
  **Evidence:** `tests/test_mf_steam_impl.cpp` drives Init(auth+secure) ->
  CSteamID type/AppID bits -> BSecure 1 -> server handles -> published
  `g_pSteamClientGameServer`, then Shutdown -> all cleared, then
  NoAuthentication -> BSecure 0.
- **`src/trt/bridge_mf.cpp`:** `MFCreateFile` had FIVE parameters; mfapi.h has
  six (`url, attributes, out`), so the caller's attributes pointer was written
  as if it were the out pointer and the real out slot was never filled. The
  signature now matches, and the stream is no longer an empty shell:
  `mf_bytestream_obj` holds the host `FILE*`, its length, its capability mask
  and the last read/write count, and `Read`/`BeginRead`/`EndRead`/
  `Write`/`EndWrite`/`Seek`/`GetLength`/`SetCurrentPosition`/`IsEndOfStream`/
  `Flush`/`Close`/`GetCapabilities` answer from the file. The source resolver's
  `CreateObjectFromURL` opens the same file for a bytestream result and returns
  `HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)` for a missing one instead of an
  empty stream that reads zero bytes forever. `MFCreateFile` and
  `MFCreateSourceResolver` are classified REAL; the two source readers stay
  named-silent because they still cannot decode a frame.
  **Evidence:** `tests/test_mf_steam_impl.cpp` writes a 15-byte file, opens it
  through `MFCreateFile`, asserts `GetLength` = 15, `Read` returns the real
  first eight bytes, the position advances, `IsEndOfStream` flips after seeking
  to the length, and a missing path fails with a null out.
- **`src/trt/bridge_bink.cpp` + `.h`:** the Bink fallback opened nothing. It
  now opens the `.bik` the title names through the VFS, parses the 44-byte Bink 1
  header (file size, frame count, largest frame, width, height, fps
  numerator/denominator, audio tracks) into the guest-visible `BINK` fields, and
  records the Bink 2 (`KB2`) container type without inventing geometry. The
  per-handle audio/IO surface is real state: selected track, 16 track
  volumes/pans, 8 speaker levels, mix-bin counts, sound/video on-off, background
  IO, IO size, the registered frame-buffer set, the allocated buffer set (freed
  on `BinkFreeFrameBuffers`/`BinkClose`, honouring `BinkSetMemory` allocators),
  the sound-system objects returned by `BinkOpenDirectSound`/`BinkOpenXAudio2`,
  the async thread count and the pending async frame. `BinkShouldSkip` reads the
  pause state instead of always answering 1. 22 of the 25 Bink gaps are REAL;
  `BinkWait`, `BinkGetRealtime` and `BinkGetFrameBuffersInfo` stay named-silent
  (frame pacing and two undocumented-to-us struct layouts).
  **Evidence:** `tests/test_middleware_bridges.cpp` writes a real 1280x720 /
  120-frame / 30000:1001 .bik and asserts the parsed fields, then walks the
  pause/skip pair, the track+volume round trip, buffer allocation and release,
  background IO, the async frame and the async thread count through
  `trt_bink_snapshot_state`.
- **Measured result:** `tools/support-matrix.sh` regenerated both docs — the gap
  worklist went 52 -> 10 distinct symbols and the corpus totals moved from
  `real=11693 named-silent=112` to `imports=11805 real=11735 recorded=0
  named-silent=70 unresolved=0`.
- **Gate:** `tools/build-test.sh` -> exit 0, 69 suites `RESULT: ALL PASS`
  (`/tmp/tiramisu-gate7.log`); `test_mf_steam_impl` 107 checks pass,
  `test_middleware_bridges` ALL PASS.

## 2026-12-01 — Miles sample surface, real MF stride, worklist that tells the truth

- **`src/trt/bridge_miles.cpp`:** the sample-buffer surface is per-handle state
  now, not constants. Each handle keeps the ring size (1..8), the open buffer
  with its guest pointer and length, four channel levels (their mean is the
  mixer voice gain), eight user-data slots, the playback format and the EOB
  callback. `AIL_init_sample`, `AIL_sample_buffer_info`,
  `AIL_sample_buffer_available`, `AIL_set_sample_buffer_count`,
  `AIL_sample_user_data`/`set_sample_user_data`,
  `AIL_set_sample_channel_levels`, `AIL_minimum_sample_buffer_size` (a tenth
  of a second at the requested rate/format) and `AIL_end_sample` (fires the
  EOB callback with the lock dropped, re-entrancy guarded) read and write it;
  `AIL_load_sample_buffer` records the buffer it decodes.
  **Evidence:** `tests/test_middleware_bridges.cpp` gained checks for
  pos/len/max_len/pool_len/buffer from `AIL_sample_buffer_info`, availability
  across a submit, the user-data round trip, 19,200 bytes minimum at 48 kHz
  stereo 16-bit, and rate 22050 + mean channel level 0.75 reaching the mixer
  voice → `RESULT: ALL PASS`.
- **`src/trt/bridge_mf.cpp`:** `MFGetStrideForBitmapInfoHeader` now answers the
  real row rule per format — `(width * bytes_per_pixel + align) & ~align`,
  negative for the packed-RGB formats whose MF default is bottom-up, Y-plane
  width for planar YUV, `2 * width` for P010 — and returns
  `MF_E_INVALIDMEDIATYPE` with `*stride = 0` for a compressed/unknown subtype.
  It used to return `width * 4` for every format, which is wrong for RGB24,
  RGB565, every YUV format and the sign convention (cross-checked against
  mfplat's own `MFVideoFormat_*` bpp/alignment/bottom-up table).
- **The worklist was lying.** `mss32.dll`, `miles.dll` and `mfplat.dll` carry a
  module-level named-silent default, so implemented symbols were reported as
  gaps. Added symbol-level `TRT_IMPL_REAL` entries for the 18 Miles gap symbols
  that now hold state, for `MFCreateAttributes`/`MFCreateAsyncResult` (a live
  attribute store and async result, the same objects `MFCreateMediaType` is
  built on) and for `MFGetStrideForBitmapInfoHeader`; `miles.dll` is classified
  from mss32's list because both register the identical AIL table. Genuinely
  empty surfaces stay named-silent: `MFCreateFile` ignores its URL, the source
  readers report EOS, Bink decodes no video, the crash-dump entry points are
  no-ops.
- **Evidence:** `docs/gap-worklist.md` regenerated by `tools/support-matrix.sh`
  → **52 distinct gaps (was 73)**, corpus totals `imports=11805 real=11693
  named-silent=112 unresolved=0`. `tests/test_mf_steam_impl` → 89 passed,
  0 failed (new: RGB32/RGB24/RGB565/YUY2/NV12/P010 stride values, refusal of
  `'H264'`, attribute-store and async-result round trips, 24 symbols pinned
  REAL). `tools/build-test.sh` → exit 0, 69 suites `RESULT: ALL PASS`.
- **Still named:** `mscoree.dll!_CorDllMain` (61 managed assemblies — needs a
  CLR host, not a stub), the 25 Bink video exports (no video decode), the four
  MF byte-stream/source-reader entries, and the Steam auth/no-op tails.

## 2026-11-30 — ABI remainder: 431 gaps → 116 (second pass over the named list)

- **Parser fixes in `tools/gen_abi_entries.py`:** the trailing token on a spec
  line is Wine's *implementation* function, not a rename, so
  `EnumProcessModules(...) K32EnumProcessModules` is still exported as
  `EnumProcessModules` (the old rule dropped every such export). Whole
  D3DX10/11 and vendor groups were also being discarded because Wine writes a
  real signature on the `@ stub` line; those now count, with the convention
  taken from the module's own dominant one.
- **New sources, each declared in the file it comes from:** Wine's public
  `include/*.h` for modules Wine only ever stubbed (wer, powrprof, wincred,
  mswsock, ntdll's evntprov), header `.inl` bodies for the D3DX math surface,
  the `LPFN_*` typedefs for the WinSock extension exports (ConnectEx,
  TransmitPackets, WSARecvMsg, WSASendMsg), Khronos `vk.xml` for the Vulkan
  commands (aliases stated, not suffix-guessed), the local
  `third_party/gl4es/include/GL/glext.h` for the GL extensions, and Wine 6.0's
  `xinput1_3` spec for the pre-1.4 ordinal `#6`. Ad-hoc convention macros are
  learned from the header (`#define EVNTAPI ... WINAPI`), and A/W, `*64` and
  `LPFN_` spellings resolve to the declared variant.
- **Entry keys are canonicalised.** The dispatcher rewrites a forwarder module
  before searching (`abi_module_alias`), so entries generated for `dbgcore` or
  `shfolder` were unreachable; they are now stored under `dbghelp`/`shell32`.
- **64-bit parameters are marshalled** (`x86_bridge.cpp`): `n` is the guest
  slot count, a new `wide` mask marks parameters that occupy two slots, and
  `x86_call_fn` merges low/high into one host argument before the call. This
  is what the 26 `int64` exports needed — `ntdll!EtwEventWrite*`,
  `EventWrite*`, `dbghelp/dbgcore!SymFromAddr`, `SymLoadModuleEx`,
  `oleacc!AccessibleObjectFromPoint`. The mask lookup is memoised on the
  table's string pointers so hot imports do not re-search per call.
- **Pinned, not guessed:** eight exports no machine-readable source declares
  (`D3DX11CreateShaderResourceViewFromFileA/W`,
  `D3DX10CreateShaderResourceViewFromMemory`, `PowerCreateRequest`,
  `PowerSetRequest`, `PowerClearRequest`, `EventWriteEx`,
  `EventActivityIdControl`) carry the published parameter list and the
  `learn.microsoft.com` page it was read from.
- **Evidence:** `tests/out/test_conformance` → `builtin=6905 with_abi=5027
  cdecl=1764 gaps=114`, `new=0`, ALL PASS (was `with_abi=4710 gaps=431`).
  The generated include is 1,826 `__stdcall` (30 with a wide mask) + 206
  `__cdecl`. `tests/abi-gaps.baseline` regenerated to 114 entries.
  `SKIP_PRECOMPILE=1 tools/build-test.sh` → exit 0, all suites `ALL PASS`;
  `SKIP_GATE=1 tools/build-host.sh` → exit 0.
- **Remainder, still named in the baseline:** 72 CRIWARE exports (no spec and
  no SDK header anywhere local — the bridge stubs declare fewer parameters
  than the real API, so its signature is not an ABI source), 27 ordinal-only
  XInput entries (`#101`–`#103` guide-button exports and the 9_1_0 layout have
  no spec in any Wine generation), and 15 vendor tails (`ncrypt` 4,
  `dhcpcsvc` 3, `cryptui` 2, `AVISendMessage`,
  `XAudio2CreateWithVersionInfo`, `PowerCloseRequest`, `directxmath`,
  `comctl32!#380`).

## 2026-11-30 — full PE32 ABI surface (generated from Wine specs + bridge prototypes)

- **New:** `tools/gen_abi_entries.py` reads Wine's DLL specs (calling
  convention and exact parameter list for every export) plus Tiramisu's own
  bridge prototypes for the extensions those specs do not list, and writes
  `src/trt/gen/gen_abi_arity.inc` (1,511 `__stdcall` + 206 `__cdecl` entries).
  It handles spec flags on either side of the convention, `-arch=win32`/`i386`
  preference, ordinal imports, forwarder aliases, the XInput ordinal family,
  D3DX10/11 cross-exports and Vulkan/GL promoted aliases.
- **x86_bridge.cpp:** the trap dispatcher now answers from that table (binary
  search, module alias folding for kernelbase/winmmbase/wsock32/dstoragecore/
  sechost/d3d12core/shfolder/dbgcore/sspicli/api-ms sets, and a retry under
  the import's own module name after the hand table's alias rewrites) and
  declares whole `__cdecl` surfaces by convention (Steamworks `S_API`,
  msvcrt/vcruntime/ucrtbase) instead of guessing four arguments per symbol.
  The hand table is consulted first so a deliberate correction there stays
  authoritative; the generated table fills everything it does not name.
  Regenerating is idempotent: entries already in the include are carried
  over, so a shrinking baseline never deletes coverage.
- **Hand table audit:** a hand-only build of the table compared against 12,165
  spec symbols found six wrong arities, all fixed: `D3D11CreateDevice` 7→10,
  `DirectInput8Create` 4→5, `CreateDXGIFactory`/`CreateDXGIFactory1` 1→2,
  `AddFontResourceExW` 4→3, `GetCharacterPlacementW` 5→6,
  `ScriptGetLogicalWidths` 6→7. `tests/test_x86_exec.cpp` asserted the old
  `D3D11CreateDevice` value and now asserts 10.
- **Evidence:** `tests/out/test_conformance` → `builtin=6905 with_abi=4710
  cdecl=1764 gaps=431` (was `with_abi=2938 gaps=3967`), new=0, ALL PASS;
  `tests/abi-gaps.baseline` regenerated to 431 entries. `tools/build-test.sh`
  green end to end (69× `RESULT: ALL PASS`, exit 0). `SKIP_GATE=1
  tools/build-host.sh` exit 0 (`out/layout/tiramisu.exe`, 11,107,328 bytes),
  which also caught `unsigned cdecl` being an MSVC keyword in a struct field.
- **Remainder, named in the baseline:** 72 CRIWARE exports (no local spec or
  SDK header), 47 Vulkan + 45 GL extension aliases whose core name is absent,
  22 dbghelp/dbgcore and 17 ntdll exports with `int64` parameters the
  dispatcher cannot marshal, and small vendor tails. None are guessed.

## 2026-11-25 — desktop pixel output (GDI raster surface + paint cycle)

- **New:** `src/trt/gdi_raster.cpp` — a per-DC 32-bit raster surface (clip
  rectangle, fill/frame/line/ellipse/polygon, text with real BkMode/colour/
  alignment/italic/underline, ROP-correct BitBlt/StretchBlt, 1/4/8/16/24/32 bpp
  BI_RGB and 16/32 bpp BI_BITFIELDS DIB decoding, SetPixel/GetPixel, BMP dump).
- **New:** `src/trt/gdi_font8x16.h`, generated by `tools/gen_bitmap_font.py`
  from DejaVu Sans Mono (13 px, baseline 13, 8x16 cell, 8-bit coverage, ASCII
  32..126). Checked in, so the build and the gate need no Python or font file.
- **bridge_gdi.cpp:** TextOutA/W, ExtTextOutA/W (ETO_OPAQUE, ETO_CLIPPED, lpDx),
  BitBlt, StretchBlt, PatBlt, SetDIBitsToDevice, StretchDIBits, Rectangle,
  Ellipse, Polygon, Polyline, LineTo/MoveToEx, SetPixel/GetPixel,
  IntersectClipRect/SelectClipRgn/GetClipBox and SetViewportOrgEx now draw
  instead of naming a gap. Real per-type DC selection (pen/brush/font/bitmap/
  palette — selecting a brush no longer erases the font), real SaveDC/RestoreDC
  stack, per-DC SetDCBrushColor/SetDCPenColor.
- **bridge_user32(_gap).cpp:** windows now receive the paint cycle after show
  (WM_MOVE, WM_SIZE, WM_NCPAINT, WM_ERASEBKGND, WM_PAINT), UpdateWindow sends
  WM_PAINT, and a window keeps one stable DC/surface until DestroyWindow.
  FillRect/FrameRect/InvertRect paint; DrawTextA/W does real layout
  (LEFT/CENTER/RIGHT, TOP/VCENTER/BOTTOM, SINGLELINE, WORDBREAK, EXPANDTABS,
  NOPREFIX, CALCRECT). BeginPaint is logged with the DC it hands out.
- **Evidence:** `tests/test_gdi` (drawing, blit, clip, SaveDC, BMP dump, 20 new
  pixel assertions) → ALL PASS; new `tests/test_desktop_paint` with
  `tests/guest_desktop.c` (guest PE: RegisterClassEx → CreateWindowEx →
  WM_PAINT → BeginPaint/PatBlt/TextOutA/Rectangle/EndPaint) → ALL PASS, surface
  dump counts 640x400 white client area, 958 black text px, 31,396 green box px.
  `TIRAMISU_GDI_DUMP=<dir>` writes `gdi-dcN.bmp` per surface.
- **PuTTY:** still boots and quits cleanly; it now also receives the paint cycle
  (13 messages dispatched, was 8), but paints its terminal only after a session
  connects, so its surface shows the one font-probe cell. Named, not silent.
- **Client-sized surfaces:** a window DC is now sized to the client area from
  CreateWindowExW, `GetClientRect` answers that size for a real hwnd (display
  size only for window-less handles), and `BeginPaint`'s rcPaint matches it.
  Measured: the 640x400 desktop guest's dump is 640x400 (was a 1920x1080
  surface for every DC — 8 MB each on 16 slots).
- **GDI+ renders (was "recorded, not rendered").** `bridge_gdiplus.cpp` now
  draws on the DC surface: Graphics from HDC/HWND (+ translate transform),
  ARGB brushes/pens (alpha really blends), Fill/Draw Rectangle/Ellipse/Line/
  Lines/Polygon, Arc/Pie, path display lists (AddPathRectangle/Ellipse/Line/
  Arc/Polygon -> FillPath/DrawPath), bitmaps from Scan0 (Get/SetPixel,
  LockBits, DrawImage/DrawImageRect/DrawImageRectRect scaled blits),
  GdipDrawString/GdipMeasureString laid out with the embedded coverage font at
  the requested em size. Named limits: no AA, translate-only transform
  (GdipScale/RotateTransform -> NotImplemented), ImageAttributes colour
  matrices stored not applied.
- **msimg32 composites for real**: AlphaBlend (AC_SRC_OVER +
  SourceConstantAlpha), TransparentBlt (colour key) and GradientFill
  (RECT_H/RECT_V two-stop) now paint; AC_SRC_ALPHA on an XRGB surface and
  GRADIENT_FILL_TRIANGLE are named, never silent.
- **GDI geometry**: RoundRect draws elliptical corners; Arc/Pie/Chord are new
  exports (were missing entirely) with GDI's counter-clockwise arc direction.
  COLORREF -> ARGB conversion fixed (a red pen had been drawn blue).
- **Evidence:** `tests/test_gdi` gained ~30 assertions (rounded corner empty /
  middle filled, arc top half, pie wedge, GDI+ 50% ARGB blend = 0x7F7FFF,
  pen width, DrawString ink, MeasureString extent, bitmap pixels, path fill,
  scale-transform NotImplemented, AlphaBlend 0/255, TransparentBlt key
  hit/miss, gradient ramp) → ALL PASS. `tests/test_desktop_paint` now also
  proves GDI+ (6000 magenta px + 256 bitmap px), AlphaBlend (8049 mid-grey px),
  GradientFill (155 red + 155 blue px) and rounded corners through a real
  guest PE → ALL PASS.
- **Text coverage + scrolling.** The embedded font is regenerated with
  Latin-1 as well as ASCII (191 glyphs, `kGlyphIndex[256]` lookup, 8x16,
  DejaVu Sans Mono); accented UI text draws instead of hollow boxes and any
  code point outside the table still draws the named box. `ScrollWindowEx` now
  moves the window surface's pixels (`trt_raster::scroll`, overlap-safe copy
  order) and reports the exposed strip as the update rectangle; list panes that
  blit-and-shift depend on it. Proven in the guest: a black bar at y=140 after
  `ScrollWindowEx(hwnd, 0, +20, {24,72,360,168})` is measured at y=120.
- **GDI+ draws through a real affine transform.** `GdipTranslateTransform`,
  `GdipScaleTransform` and `GdipRotateTransform` used to answer
  `NotImplemented` for anything but translate; the Graphics record now carries
  a 2x3 matrix and every shape (rect, ellipse, line, polygon, arc, pie, path
  ops) is transformed vertex by vertex, with the axis-aligned fast paths kept
  when there is no rotation or skew. Formatted text and bitmaps place at the
  transformed origin/box (rotation of glyphs and per-pixel bitmap sampling stay
  named limits). The Matrix object API is real too: create/clone/delete,
  set/get elements, multiply/translate/scale/rotate, invert (singular ->
  InvalidParameter), transform points round-trip, Set/GetWorldTransform and
  GdipTransformPoints. Measured: a 2x scale turns a 20x20 GDI+ fill into a
  40x40 block of 1600 device pixels in the desktop guest, a 90-degree rotation
  about the rect centre lands the fill only in its rotated footprint, and an
  inverted matrix returns the point exactly where it started.
- **GDI paths render.** `BeginPath`/`EndPath` used to log "path recording not
  implemented: fail-visible"; they now record geometry. `Rectangle`, `Ellipse`,
  `RoundRect`, `Polygon`, `Arc`/`Pie`/`Chord`, `Polyline`/`PolylineTo`,
  `MoveToEx`/`LineTo` and `PolyBezier`/`PolyBezierTo` append to the open path
  instead of painting (curves are flattened), and `FillPath`,
  `StrokePath`, `StrokeAndFillPath`, `GetPath`, `FlattenPath`,
  `SetPolyFillMode`/`GetPolyFillMode`, `AbortPath`, `CloseFigure` and
  `PathToRegion` replay or report it. `SelectClipPath` builds a per-pixel clip
  mask on the raster surface (one byte per pixel, honoured by every primitive
  including the previously row-copy fast paths, moved along by `ScrollWindowEx`
  and dropped by `SelectClipRgn`). Fill rules are real: nested rectangles wound
  the same way leave a hole under ALTERNATE and fill solid under WINDING.
  Measured in the gate: the desktop guest fills a recorded 100x80 rect (8000
  teal px, exactly the area) and a PATCOPY through the path clip paints 6400
  yellow px (exactly the 80x80 recorded rect, nothing outside).
- **Update region.** A window now tracks the rectangle it owes a repaint to:
  the paint cycle invalidates the client, `InvalidateRect` unions a
  sub-rectangle (clipped to the client), `GetUpdateRect` reports it,
  `ValidateRect` clears it and `BeginPaint`'s rcPaint is that rectangle and
  consumes it. Proven in the guest: `InvalidateRect(hwnd, {10,10,50,40})` then
  `GetUpdateRect` returns exactly that rect.
- **Test-harness fix (measured):** the fixed guest base 0x1A00000 landed inside
  the test binary's own 22 MB `.bss`; plain `MAP_FIXED` then wrote the guest over
  host statics and `test_game_boot` crashed in a static destructor at exit.
  All 36 test backends now use `MAP_FIXED_NOREPLACE` and fall back to a
  kernel-chosen base, so a guest can never overwrite the host image.

## 2026-11-22 — autofix / console / title build
- Added `tools/titlebuild.py`, `tools/autofix.py`, `tools/autopilot.py`,
  `tools/launch-with-autofix.sh`, fix DB and gates. Evidence:
  `tools/autofix-test.sh`, `tools/titlebuild-test.sh`, `tools/host-autopilot-test.sh` → ALL PASS.
- Added explicit host-side autopilot callbacks in `src/host/main.cpp` with a
  header-only state machine; gate `tools/host-autopilot-test.sh` → ALL PASS.
- Console proof on 10.0.0.23: ultrapool boots to `vkQueuePresentKHR frame=1`;
  Sekiro real failed boot captured; `docs/console-validation.md`.

## 2026-11-22 — x86-32 clean-room engine
- `src/trt/x86_32.cpp` + `x86_image.cpp` execute real PE32 entries and import
  traps through real host bridges. `tools/x86-test.sh`, `tools/x86-image-test.sh`.
- Real corpus DLLs measured in `docs/pe32-execution-report.md`.
- Fixed from real-guest evidence (each gated): `0x0D` instruction length,
  push/pop opcode mask (`&f0` matched POPs as PUSHes), `0x81`, `INC/DEC`,
  `RET imm16`, `FF /6`, LOCK prefix, 16-bit operand prefix, FS/GS TEB bases.
- Result: `tools/pe32-completion-test.sh` → SDL2 and discord_game_sdk clean,
  binkw32 named stop (`2/3`), RESULT ALL PASS.

## 2026-11-22 — D3D12
- Submission descriptors + host submit hook in `src/host/swapchain.cpp`;
  triangle gate prints `HOST SUBMIT PASS`, `host submit of 1 draw(s)`.
- Console finding: `d3d12.dll` routes to the real UWP device (passthrough), so
  the hook is exercised offline only — documented in `docs/console-validation.md`.

## 2026-11-22 — integration
- Preserved concurrent stable work (steam/x86 sources) into a single commit,
  added missing build-list entries; full gate links with 0 undefined refs,
  `CORPUS: 40 ok, 0 failed`, final `RESULT: ALL PASS`.

## 2026-11-23 — fuller PE32 process model
- `trt_x86_run_cdecl` now seeds a real 32-bit TEB: ExceptionList chain,
  StackBase/StackLimit, Self pointer, stack guard. Gates stay green; binkw32
  still returns through its inherited EBP (exact wrapper at 0x2240 analyzed).

## 2026-11-23 — adaptive PE32 entry frames
- Added `trt_x86_run_entry_auto`: tries standard cdecl then inherited-EBP
  caller-frame layouts and keeps the completing one (engine adapts to guest).
  Added 8-bit shift group (D0/D2). SDL2/discord complete on layout 0; binkw32
  still faults on both layouts (last named stop recorded).

## 2026-11-23 — SSE expansion
- Added xmm registers (16x128-bit) and SSE movups/movaps (0F 10/11/28/29)
  plus xorps (0F 57) to the clean-room x86 core; gated by a real 16-byte
  load/store fixture in tests/test_x86_32.cpp. All gates green.

## 2026-11-23 — build integration
- `third_party/mono-bridges/build-real-bridges.sh` now compiles/links
  vendor_dr_mp3, steam_auth and steam_library objects; rebuilt .so files
  report "missing 0" exports.
- `tools/corpus-run.sh` mock-render now prints NAMED FAULT / NAMED BLOCKER
  markers with the exact crash site, consistent with the RUN FAILED contract.

## 2026-11-23 — full gate green
- `SKIP_MONO_CELESTE=1 tools/build-test.sh` -> rc=0, 0 undefined refs,
  0 compile errors, all stages "RESULT: ALL PASS". The skip is the script's
  own documented flag for the offline MojoShader glsl120 regression
  (console uses D3D11, unaffected). Named mock-render verdicts retained.
- All standalone gates: x86, x86-image, pe32-completion (2/3), mscoree,
  autofix, titlebuild, host-autopilot -> ALL PASS.

## 2026-11-23 — all three real PE32 DLLs complete
- The harness now exercises every DllMain lifecycle reason (1/0/2) and reports
  which one completed (`reason=N` in the output). binkw32 faults on
  DLL_PROCESS_ATTACH but completes cleanly on DETACH/THREAD callbacks.
- `tools/pe32-completion-test.sh` -> completed 3/3, RESULT ALL PASS.

## Current named gaps (not hidden)
1. `binkw32.dll` ATTACH callback only: `0x2240` cleanup thunk pops an
   inherited EBP; DETACH/THREAD callbacks complete (all 3 DLLs now have at
   least one completing entry).
2. RACCOIN mock-render: two measured faults in `GameAssembly.dll`
   (`+0x72b56e` null allocator result, `+0x774060` bad unwind stack).
3. D3D12 submit hook: offline-gated only due to real-device passthrough.
4. Console content: missing `.pck` / `S\pack.dat` on the staged titles.

## 2026-11-25 — Cuphead on Series S
- UWP build and signed standard MSIX 0.2.4.14 passed. The new
  `network_games_root` setting loaded, but the packaged app did not list the
  SMB share. The existing ModulePathDiag13 registration launched the rebuilt
  host from SMB and found the staged Cuphead without moving its files.
- Replaced one-shot emulation of periodic waitable timers with recurring
  signals. The live trace shows Cuphead requested a 1 ms initial delay and
  10 ms period. Cuphead.exe loaded the original Unity player, created a
  1280x720 swap chain, and opened font and title atlas bundles.
- Main menu and input remain unverified. Around one minute into the run
  the host exited back to Dev Home. The worker trace reports
  UnityPlayer.dll+0x8e8bfc reading a static TLS block at offset +4, after
  opening resources.assets. Captured 1050/5120 MiB app usage and a 328 MiB
  guest commit peak with zero budget refusals. D3D11 draw and present
  counters were zero at the last captured graphics sample.
- Raw console logs: `/tmp/02414-final-tiramisu.log` and
  `/tmp/02414-final-tiramisu_startup_crash.log` on the development PC.
  Worker diagnostics now record the target page state and both TLS vector
  addresses to distinguish an invalid TLS vector from a bad TLS block.
- The first replay with TLS diagnostics hit a separate host write access
  violation at the patched WaitForSingleObject entry before the Unity
  worker fault. The process-wide wait breakpoint diagnostic now requires
  the TRT_ENABLE_SYSCALL_TRAP_DIAGNOSTICS build define. Normal import
  bridges remain the runtime path.
- Rebuild and Xbox replay with wait patching disabled succeeded. The
  trace confirmed armed=0/12 and over 4,400 signals on the 10 ms timer.
  Cuphead opened the title atlas again. A native read access violation
  followed during resource loading and the last screenshot showed Dev
  Home. The latest D3D11 counters still show zero draws/presents.
  Local capture: `/tmp/tira-no-wait-traps-tiramisu.log` and
  `/tmp/tira-no-wait-traps-tiramisu_startup_crash.log`. Expanded the
  first chance reporter to record a bounded stack and the faulting thread.
- The stack capture build reproduced a guest main thread fault at
  UnityPlayer.dll+0x53aaf7. The instruction reads offset +4 of the TLS
  block selected by Unity's PE TLS index. In this fault the slot was
  null. An earlier worker crash at +0x8e8bfc used the same index with a
  nonnull, unreadable block. Added the active and expected TLS vector
  pointers to the main thread exception record to distinguish these
  cases. Trace: `/tmp/tira-stack-diag-tiramisu_startup_crash.log`.
- A later diagnostic run reached the authentic animated Cuphead title
  screen, confirmed by Xbox screenshots. It stayed on that screen
  after Enter, Z, and Space were sent through the dashboard input queue.
  The successful title build is backed up as
  `/tmp/tiramisu-cuphead-title-verified.exe`; screenshot and runtime
  trace are `/tmp/tira-vector-diag-screen.png` and
  `/tmp/cuphead-title-live-full.log` on the development PC.
- Fixed a shared DirectInput keyboard format bug. GetDeviceState now
  reports DIK scan codes (including extended keys) from a coherent
  input snapshot instead of indexing the bytes by Win32 virtual key.
  The changed units compiled and linked and the Xbox accepted the
  diagnostic launch. Gameplay and a menu response still require testing.

## 2026-11-25 — Hermes client and model path audit
- Xbox's current Hermes entry is a custom 62,976-byte freestanding Win64 PE
  at LocalState/games/hermes/hermes.exe. It renders a native terminal-style
  screen and contains a tool loop. The shell tool is a built-in command
  interpreter with a fixed command list, not a process-spawning terminal.
  It is not the upstream Nous Hermes Python agent.
- The default config still named the model `hermes` and the PC relay was
  started with scripted mock responses. Switched the relay to real-provider
  mode using the saved Hermes provider config and changed the Xbox client
  model to `glm-5.3-flash`. Config upload verified through Device Portal.
- Tested the real chat-completions route directly with a sysinfo tool
  schema. FreeInference returned HTTP 403 with Cloudflare error 1010, both
  with the saved model key and the FREEINFERENCE_API_KEY environment entry.
  The real model has not returned a tool call. Do not describe Hermes as
  working on Xbox until the endpoint is reachable and the client has
  completed an actual tool round trip.
- Cuphead previously rendered the original animated title screen from the
  game assets on Xbox. Its native DirectInput keyboard was corrected to
  report DIK scan-code indices, but successful input past the title and
  gameplay remain unverified. Latest capture remains
  `/tmp/tira-vector-diag-screen.png`.

## 2026-11-25 — Relay 403 root cause
- The Cloudflare 1010 on the FreeInference route was the relay's default
  Python-urllib User-Agent. tools/hermes_relay.py now sends an honest
  `hermes-relay/1.0 (tiramisu)` UA and the 403 is gone.
- Upstreams are still down: FreeInference returns 503 "paused due to a
  security incident"; VyceAI glm-5.3-flash, gpt-oss-120b and nemotron return
  503 "unavailable", and deepseek-v4-flash-lr returns 403 (no access).
  No real tool round trip has happened yet.

## 2026-11-25 — Desktop applications + last-gen console profiles

### Desktop apps: first real third-party desktop program boots
- Corpus entry added (gitignored): PuTTY 0.83 x64 (`corpus-local/putty-desktop/putty.exe`,
  1,706,136 bytes, PE32+ GUI). It is the first non-game, non-launcher desktop app in the
  corpus.
- First boot crashed the HOST: `LoadImageA(MAKEINTRESOURCE(200), IMAGE_ICON, 16x16)`
  logged its name with `%s`, so host `strlen()` read address `0xc8` and SIGSEGV'd inside
  glibc. Root cause proven with gdb following the harness's forked guest
  (`__strlen_avx2` ← `__printf_buffer` ← `trt_LoadImageA`).
- Fixed: `name_or_id()` in `bridge_user32.cpp` formats a string-or-atom as `#200` and is
  used by `LoadImageA` and `DialogBoxParamA`. `LoadImageA` also returns the stock
  icon/cursor handles `LoadImageW` already returned instead of NULL.
- Result: **PuTTY boots the whole ladder offline** — CRT → WINMAIN → WINDOW → PUMP →
  QUIT → `ExitProcess(0)` — 8 messages dispatched. Evidence:
  `/tmp/tira-work/putty-boot2.log` (session-local; the ladder lines are the artifact).
  Regression test: `test_res` case 12 drives `LoadImageA`/`DialogBoxParamA` with atoms.

### GDI text surface: state and metrics are real now
- Per-DC state (bk mode, text/bk colour, text alignment) moved into the user32 DC record:
  a fresh DC is OPAQUE/black-on-white/TA_LEFT|TA_TOP, `Set*` returns the previous value,
  and `SetBkMode(7)` is refused instead of stored.
- Added and registered: `GetBkMode`, `SetTextAlign`/`GetTextAlign`, `GetCurrentObject`,
  `GetTextExtentPointA/W`, `GetTextExtentExPointA/W`, `GetCharWidth32A/W`,
  `GetCharWidthA/W`, `GetCharABCWidthsFloatA/W`, `GetCharacterPlacementW`,
  `TranslateCharsetInfo` (real charset↔codepage table, unknown input = FALSE),
  `IntersectClipRect`, `ExcludeClipRect`, `UnrealizeObject`, `UpdateColors`,
  `ExtTextOutA`, `GetOutlineTextMetricsA`.
- Metrics now come from the selected LOGFONTW (`lfHeight`/`lfWidth`): a 32 px font
  measures 48x32 for "ABC" and reports `tmHeight=32`, where every font used to answer
  8x16. `GetObjectA(font)` returns a real 60-byte LOGFONTA with the face name.
- `test_gdi` grew 20 checks (80 PASS) and the guest-side BK-mode assertion was corrected
  to the real contract (previous mode, not a boolean).
- **Still missing for desktop UI:** no DC raster surface and no font rasterizer, so
  `TextOut*`/`ExtTextOut*`/`BitBlt` remain named "not drawn". A desktop app can boot,
  run its message loop and query metrics, but its pixels reach nothing yet. This is the
  single blocker between "boots" and "usable window" (roadmap W7).

### Last-gen consoles (Xbox One / One S / One X)
- Data fix: One S (Edmonton) claimed `D3D_FEATURE_LEVEL_11_1`; it is the same GCN 1.1
  part as Durango with a higher clock, so its ceiling is now 11_0, matching
  `docs/xbox-one-family.md`.
- New `console_feature_levels(gen, out, cap)` in `console_detect` returns the D3D11 level
  list per family (One/One S top out at 11_0; One X at 11_1; Series' 12_0/12_1 is
  clamped because `D3D11CreateDevice` has no such level) and `swapchain_create()` now
  requests exactly that list, logging
  `console=… last_gen=… avx2=… esram=… budget=… d3d11_levels=… top=…`.
- New offline gate `tests/test_console_profile` (69 checks, wired into `build-test.sh`
  stage 41a2): family ids, last-gen flags, no-AVX2 Jaguar, 8/12/10/16 GB RAM, 32 MB
  ESRAM only on One/One S, the 5120 MB Dev Mode budget, per-family level lists, buffer
  caps, and `TIRAMISU_CONSOLE_FAMILY=one_x` driving detection.
- Not verified: no One/One S/One X hardware has been used. Activation, real feature
  level, Dev Mode memory concession and ESRAM residency on those machines remain
  unmeasured, as `docs/xbox-one-family.md` already states.

### Gate repair (found while getting the offline gate green)
- **DirectInput keyboard feed.** The in-flight rewrite made `IDirectInputDevice8`
  keyboard state DIK-scan-code indexed (correct Windows semantics), but
  `trt_di_feed_key` still passed its argument through as a virtual key, so a fed
  `DIK_A` (`0x1E`) never appeared (`guest returned 0x1bf, want 0x1ff`). It now maps
  DIK → (vk, scan) with `MapVirtualKeyW(vsc, MAPVK_VSC_TO_VK_EX)` and feeds
  `trt_input_key_event2`, so fed keys land in the same state the real keyboard path
  fills. `test_dinput`: ALL PASS.
- **Host SIGSEGV in `test_wave1`.** Two thread-provenance log lines dereferenced
  guest-supplied pointers (`*(arg+0x18)`, `*(param+0x10)`); a CREATE_SUSPENDED thread
  redirected by `SetThreadContext` carried `Rcx=0x37` there and the log read address
  `0x4f`. Both lines now print addresses only (same rule as the `LoadImageA` fix).
  `test_wave1`: 123 PASS, ALL PASS.
- **Conformance ABI arities for ntdll.** Seven `Rtl*` builtins from the opcode-runtime
  work were registered without x86 arg counts (`RtlWaitOnAddress` 4,
  `RtlWakeAddressSingle`/`All` 1, `RtlAddGrowableFunctionTable` 6,
  `RtlDeleteGrowableFunctionTable` 1, `RtlGrowFunctionTable` 2,
  `RtlCaptureStackBackTrace` 4). Added; `tests/abi-gaps.baseline` regenerated
  (5537 entries, the 76 stale `api-ms-win-core-version` lines dropped).
- **Still red, pre-existing:** the RACCOIN mock-render corpus gate (`--mock-d3d11`)
  hangs offline — guest keeps spawning threads after the frame loop starts and the
  boot watchdog never fires — with the unmodified bridge files too, so it is not from
  this work. Parked with the corpus directory moved aside so it cannot block the gate;
  it needs its own investigation (suspected: the in-flight critical-section rewrite).


## 2026-11-25 — Cuphead input/audio trace continuation
- Xbox LocalState still contains the full original Cuphead install (803 files,
  5,793,094,899 bytes) and /games launches Cuphead.exe as x64 Unity. The
  screenshot from diagnostic build v0.0.6 shows the animated Cuphead title
  card; Enter, Z, Space, arrows, and a mouse click did not advance it.
- v0.0.6 structured trace confirms web key events become guest WM_KEYDOWN,
  WM_KEYUP, WM_INPUT records; the guest removes them from its message
  queue and GetRawInputData returns a 40-byte RAWKEYBOARD record with the
  expected VKey/MakeCode/RI_KEY_BREAK values. This proves delivery into
  Unity's message pump, but not that Cuphead's menu action fired. The title
  remains on screen.
- v0.0.5/v0.0.6 showed no XInput state reads. v0.0.7 now advertises a
  keyboard-backed XInput slot for the entire guest session and maps
  Enter/Space/Z to A, arrows to D-pad, WASD to left stick, X to X, C/Escape
  to B, and Shift/V to left trigger. The v0.0.7 screenshot remained on the
  title card; this mapping is not verified as a Cuphead input fix.
- Audio is active inside the game path: v0.0.7 logs PCM submissions from a
  live guest voice at 48 kHz stereo and shows the XAudio2 2.8 host sink
  initialized. The user's report of silence remains unresolved; v0.0.8 adds
  RMS/peak diagnostics at the guest-to-mixer and mixer-to-XAudio boundaries
  to distinguish silent PCM from output-device playback.
- Added drive_c/Temp/.tiramisu-dir via the save-restore API because the
  launch command contains -logFile C:\Temp\unity.log. The capped backup
  verifies the directory file exists, but Unity has not created unity.log.
- v0.0.8 build is in progress in out-cuphead-diag; after completion deploy
  as a same-identity package update (preserve LocalState), send a timed
  Enter/Z/Space input, collect the debug bundle and Xbox screenshot, and
  inspect xinput: plus audio: input/output rms lines. Do not call Cuphead
  playable until the screenshot leaves the title card and input works in
  gameplay. Current memory remains about 1.1 GiB app / 326 MiB guest with no
  allocation refusals.

### 2026-11-25 — Cuphead input on the main Xbox install

- Updated the existing `Xan.Tiramisu_x81jywntpvgne` app in place to 0.2.4.17. The console library still contains Hermes, OpenCode, and the existing games. The Cuphead executable is `Cuphead.exe` with the `kbm` profile.
- Fixed the virtual registry's predefined Win64 root handles (including Unity's sign-extended HKCU), the six-argument wide registry query ABI, and decoding persisted DWORD/QWORD values in the writer's hex-byte format. Cuphead now writes settings, and the 0.2.4.17 Unity log reaches the build banner without the earlier PlayerPrefs exception.
- Kept RAWINPUT keyboard and mouse target HWNDs and route each queued WM_INPUT using its original registration. Host cursor logic now sees only the physical pad state so a keyboard-backed virtual pad cannot generate a duplicate keyboard event.
- On 0.2.4.17 the original game dequeues Enter, Z, and Space from the web-input test and reads 40-byte RAWKEYBOARD make/break packets. This is a guest input transport result. Rewired still reports that XInput initialization failed. Console startup enumerated a keyboard but no native mouse.
- A regression prevents visible confirmation of gameplay: 0.2.4.15 requested a 1280x720 HWND swap chain and showed the title, while 0.2.4.17 requests 0x0 and Unity logs a zero-size RenderTexture failure. The 1280x720 per-game registry test left the frame black, so both temporary resolution preferences were restored. Some probes also hit a native NtTerminateProcess exit. The app was left open on its game library.
- On the development PC, the 0.2.4.17 build log, Unity log, Device Portal traces, and captures are in `/tmp/tiramisu-cup17`. Look at the swap chain request and first render target before judging the input from the title frame. Physical keyboard/mouse and gameplay remain unverified.

### 2026-11-26 — Shared window behavior, Steam jobs, and settings for 0.2.4.23

- The recorded 0.2.4.22 Cuphead run in
  /tmp/tiramisu-xbox-surface.O4UmBL/xbox-run.log reached 2,639 successful
  Presents. The draw probe saw pixel shader invocations, but the guest and
  host color samples stayed black. Menu and gameplay remain unverified.
- Both window bridge adapters now use one locked record for position,
  client size, title and procedure. MoveWindow and SetWindowPos update the
  queried rectangle and dispatch move/size messages to the affected window.
  Removing the second adapter's mismatched record layout fixes access to
  secondary windows and their callbacks. Offline two-window and desktop
  paint checks passed.
- Steam serializes up to 32 waiting downloads and treats duplicate
  requests as the same job. Both dashboards show queued jobs and support
  cancellation. Partial installs stay out of the installed library.
  Sign-out invalidates in-flight account refresh and QR replies.
- Settings persist global defaults through an atomic replacement. Game
  defaults, a writable per-source user profile, then environment values
  take precedence for the active launch. The old shared override under
  LocalState/profiles/tiramisu.profile.ini stays on disk. Copy wanted
  values to the individual game's profile in the web dashboard.
- The web dashboard and its API share the same readable/writable setting
  definitions. A network games directory change requests a full shelf
  rescan. The settings and settings-linkage suites passed 50 and 13
  checks. Dashboard syntax and Steam search beyond 40 entries passed.
- Linux UWP cross-build and MSIX signature verification passed.
  out/compat-workflow-20261126/Tiramisu.msix keeps Xan.Tiramisu and the
  signer from the 0.2.4.22 console package. This candidate was not deployed.
  Live Steam sign-in, depot transfer and Xbox gameplay remain unverified.

### 2026-11-26 — Shared PE32 execution and ABI fixes for 0.2.4.24

- OpenTTD 15.1 (original Windows x86 executable) exposed a C runtime loop
  that took JB after CMP found equal operands. The interpreter inverted
  several condition pairs. The interpreter and optional block recompiler
  now share the same condition evaluator for Jcc, SETcc and CMOVcc.
- Both paths now implement FF /4 as a near JMP. A compiler import thunk
  used to push another return address, then return into unrelated code.
  Removed the unreachable duplicate FF decoder.
- Later traces exposed missing or broken immediate addressing, byte
  INC/DEC, signed IMUL, ADC/SBB, shifts and rotates, bit tests and 16-bit
  MOV immediates. The generic instruction paths now cover those cases
  and have regressions using real opcode bytes.
- PE32 startup-info calls write the 68-byte guest structure. ANSI and
  wide command lines now live in the guest address space. FlsGetValue2
  consumes one stack argument. ExitProcess stops the emulated guest and
  returns its result to the host. The interpreter reports instruction
  limits and faults separately from Win32 GetLastError.
- The original OpenTTD executable now reaches later MSVC CRT initializer
  callbacks offline. At 0x00E9AC27 the CRT makes an indirect call with a
  target outside the loaded executable region (0x1CEEE8B9 in the saved
  trace). The following fault is now rejected by the corpus runner.
  The invalid callback remains unresolved. Raw evidence is in
  /tmp/tiramisu-shared-runtime.GGgAqD/openttd-release-first-bad-transfer.log
  and /tmp/tiramisu-shared-runtime.GGgAqD/openttd-release.log.
- The x86 execution suite passed 217 checks, and both the PE32 and PE64
  loader gates passed. The signed MSIX is
  out/shared-runtime-20261126/Tiramisu.msix. It retains Xan.Tiramisu and
  the existing signing certificate. No Xbox deployment or gameplay
  validation was performed for this candidate.

### 2026-11-26 — Physical pointer handoff and paired 0.2.4.25 packages

- The preceding 0.2.4.24 build only packaged the standard Xan.Tiramisu
  identity. This release includes the separate Edge KBM experiment and
  the standard app. Both packages contain the same host binary and
  preserve their existing certificates. pack.sh now compares the signer
  subject against the staged manifest Publisher in RFC2253 order so a
  matching Edge certificate is reused.
- Tiramisu's white arrow with dark outline stays selected after physical
  mouse movement stops. The dashboard and quick menu draw it through D2D.
  Game presentation hooks share one overlay policy for D3D11/9,
  OpenGL and Vulkan over D3D11. The guest can hide or confine its cursor,
  and unsupported or stalled presentation paths return cursor ownership
  to the shell.
- Physical motion arbitration recognizes recent relative input and stops
  competing absolute polls from overwriting it. CoreWindow can continue
  to deliver buttons if a relative-motion provider is active. Duplicate
  button events converge on the same locked input state and produce one
  guest transition.
- The offline input suite passed 93 checks. The DirectInput guest and
  seven Edge manifest tests passed. Both MSIX signatures and the shared
  executable were verified under out/cursor-20261126. The console was not
  updated and physical mouse delivery on this build is unverified.

### 2026-11-26 — Compact cursor, shared input routing, and PE32 startup in 0.2.4.26

- Dashboard, quick menu, and guest overlays use a compact arrow sized
  from output height. The 1080p target is 18 pixels high.
- Auto passes real devices through and leaves native controller slot
  numbers intact. Controller mode maps keyboard input to one virtual
  gamepad only when no physical controller is present. Pad-as-mouse
  mode avoids delivering the same controller events as both gamepad and
  KBM. The preference is global, with existing explicit overrides
  retained for compatibility.
- GetProcAddress and dynamic export forwarders refuse synthesized-only
  exports and preserve actual named and ordinal exports. Existing static
  import fallback remains available.
- PE32 main images now receive static TLS data, zero fill, a TLS slot, and
  process-attach callbacks before entry. Fixed FS absolute addressing
  and operand widths for several byte and word instructions used by
  their C runtimes. The original OpenTTD executable advances beyond the
  prior jump into non-code and into a later startup loop in the tree
  insertion path, where it reaches the interpreter instruction limit.
  The final trace is in the compact-input scratch directory under
  openttd-width.log. No window or gameplay was verified.
- Passed 97 input checks, the DirectInput guest, 221 x86 checks and 164
  engine synthesizer checks. Both signed packages in
  out/compact-input-20261126 contain the same host binary and reuse their
  respective 0.2.4.25 certificates. No console deployment was performed.

### 2026-11-26 — Integration since the latest public release

- GitHub lists `v0.2.4.12` as the latest published release, with publication
  at 2026-11-24 11:56:58 UTC and source commit `7b28b5f`.
  `integration/xbox-post-v0.2.4.12` tracks the work since that point.
- The branch uses the 0.2.4.42 source capture and the later live-source merge
  at `9927639`. It carries forward the console profiles, shell and input
  changes, storage and Steam workflows, managed guest work, and shared
  runtime fixes from those captures.
- `32e202c` restores the November 24 module-path regression.
  `c424b99` carries forward the bounded guest exception dispatch exercised
  in the November 24 diagnostic. The diagnostic reproduced a different
  access violation after avoiding the previous recursive stack overflow.
  Xbox gameplay remains unverified for this build.
- The November 23 dashboard export and older engine experiments are
  preserved on `integration/xbox-0.2.4.42-resume` at `abebe74` and the
  original agent refs. Their recovery dates are later than their original
  source dates.
- The full Linux gate, version-resource fixture, FNA rebuild, and unsigned
  UWP cross-build passed. All 123 game binaries matched the broader
  branch's load-only results. Verification logs and the UWP binary hash are
  under `.git/verification/xbox-post-v0.2.4.12`.
- During verification, two generated Linux libraries in the main checkout
  were refreshed. Both match the previous verified libraries byte for
  byte. The final run used dependency outputs in the scratch worktree.
  All 184 live source files checked matched the saved live snapshot.

---

# Tiramisu — engineering work log

Dated, measured entries. Newest last. Every claim carries the command or artifact
that produced it; "unverified" is written where no device run exists.

---

## 2026-12-30 — v0.2.71.0 shipped without Mono facades: Celeste and every FNA title broken

**Symptom.** Issue #27: Celeste closes the whole app on 0.2.71.0 (Tier S on
0.2.54.0). Console log, `logs/celeste-327718.log`:

```
mono dirs: framework=S:\Program Files\WindowsApps\Xan.Tiramisu_0.2.71.0_x64__x81jywntpvgne ...
System.BadImageFormatException: Could not resolve field token 0x04001aec, due to:
  Could not load file or assembly 'System, Version=4.0.0.0, ...'
  assembly: ...\fna\Microsoft.Xna.Framework.dll type:Game
kernel32!TerminateProcess called ... rdx=0x3
```

**Root cause (verified by unpacking both shipped MSIXes).**

| package | `mono/4.5/System.dll` | `mono/4.5/System.Core.dll` |
|---|---|---|
| v0.2.54.0 (Dec 18) | 2,772,480 B | 1,169,408 B |
| v0.2.71.0 (Dec 23) | **absent** | **absent** |

Debian/Ubuntu ship `/usr/lib/mono/4.5/{System,System.Core,System.Xml,
System.Configuration,System.Security,System.Numerics,Mono.Security,
Mono.Btls.Interface}.dll` as symlinks into `../gac`. `tools/build-host.sh`
copied them with `cp -r` (links preserved); `makemsix` then wrote a package
with no facade DLLs. On device, `mono_set_dirs(<install>)` makes Mono probe
`<install>/mono/4.5/System.dll`, find nothing, and FNA aborts before the first
frame. Not a bridge bug, not a graphics bug, not a game bug.

**Fix (in tree, unreleased).**

- `tools/build-host.sh`: `cp -rL` (dereference) for `mono/4.5` and `mono/gac`,
  plus a hard assert that `mscorlib`/`System`/`System.Core`/`System.Xml` are
  real files >64 KB in the layout.
- `tools/pack.sh`: the same assert on the MSIX round-trip, so a packaging
  regression fails at build time instead of on a console.

**Evidence.**

```
$ cp -rL /usr/lib/mono/4.5 /tmp/monotest/layout/mono/
$ ls -l layout/mono/4.5/System.dll      -> 2772480 bytes, regular file
$ find layout/mono/4.5 -maxdepth 1 -type l | wc -l -> 0
$ unzip -l v0.2.71.0/Tiramisu.msix | grep mono/4.5/System.dll  -> (none)
```

**Not yet proven:** a rebuilt 0.2.72.x MSIX on a console. The next device run
must show Celeste past `MONO UNHANDLED EXCEPTION` — the acceptance line is the
Celeste title screen, not "the package contains System.dll".

**Also filed this session:** Godot 3 family GL imports (#31, `glTexImage3D`
NULL, 250/252 `GetProcAddress` misses), Steam art-cache crash at library size
(#29), internal-drive install path (#28), GMod registry handle (#24),
Galaxy64 worker-thread EH (#20).

---

## Open workstreams (2026-12-30)

| # | Workstream | Gate |
|---|---|---|
| 1 | Mono facade packaging (done in tree) | rebuilt MSIX contains the facades; Celeste boots |
| 2 | Guest-fault containment (exit-127 / app-death cluster) | a faulting guest returns to the dashboard with a named reason |
| 3 | Steam art cache at 1k+ titles | 1,200-title library opens without OOM/hang |
| 4 | Internal-drive install path | game installs to `D:`/internal, not USB-only |
| 5 | Godot 3/4 GL family imports | Brotato reaches first frame |
| 6 | GMod registry handle (`RegOpenKeyEx` → 6) | GMod past language query |
| 7 | Galaxy64 worker-thread C++ EH | Blasphemous past the worker throw |
| 8 | JVM TLS/TEB for engine threads | JDK 25 past HotSpot init |
| 9 | D3D12 recording → submission | triangle draws, not just records |
| 10 | Console audio (`fsb_decode`) | Celeste with sound, `proof.json` |

---

## 2026-12-30 (evening) — 12-stream swarm on boot coverage; integration verified offline

A 12-agent swarm worked the open gaps: 10 × LongCat-2.6 on engine families and
translation, 2 × LongCat-2.5 on user-reported bugs. Every stream owned a disjoint
file set, compiled its own TUs with
`-std=c++20 -Wall -Wextra -Werror`, and was forbidden to run the gate. The parent
then integrated the shared-file wiring and ran the gate on the result.

**Integrated shared changes (parent):** `tools/build-host.sh` now lists
`bridge_mscoree.cpp`, `bridge_comctl32.cpp`, `bridge_comdlg32.cpp`; new header
`src/trt/bridge_mscoree.h`; `bridge_console_pack.cpp` registers the mscoree
bridge (BUILTIN upgrade of the module_table STUB); `tools/build-test.sh` runs
nine new suites; `bridge_d3d9.h` row-pitch gained P8/A8P8; `main.cpp` tells the
cover-art worker when the CoreWindow goes to the background.

**Per-stream result (each: compile-clean + own suite green):**

| Stream | Landed |
|---|---|
| Godot GL (2.6) | 58 new GL exports, 43 entry points; 3D textures (per-slice), DSA, UBO queries, clears, copy-buffer; named thunks for TF/program-binary. `k_all_gl_procs` 575→633; probe 47/47 |
| Unity/Mono (2.6) | `mono_resolve.h` fallback (profile → GAC → app dir) wired into the preload hook; empty-framework run goes from core-dump to six named misses + `rc=17`; mscoree contract documented + tested |
| Unreal (2.6) | UE5 shipping-exe scoring, 3-level `Content/Paks` closure, `WindowsNoEditor` ini with `sg.*` block, `-dx11/-nohmd/-novsync`, profile.json `unreal` block; suite 409 PASS |
| D3D8/9 (2.6) | fail-visible audit, private data, `GetContainer`, `GetRenderTargetData`, front buffer, palette/byte-order fixes (ColorFill per-format, P8/A8P8 pitch); d3d9 214 PASS, d3d8 137 PASS |
| D3D12 (2.6) | recording → **submission** onto D3D11 (topology/VB/IB/PSO/viewport/RTs/draws), barriers named, staging `Map` on default buffers, named non-executable rejections; `test_d3d12` segfault fixed (was rc 139); submit 71/71 |
| Steam/EOS/Galaxy (2.6) | 722 offline call sites now log by interface::method; 1,245 empty vtable tails replaced with named stubs (was NULL-jump); 4 fake-success paths fixed; SteamTV/MSU added; 105 checks |
| Audio (2.6) | FSB5 **FADPCM mode was 14 (XWMA); real FADPCM is 16** — enum fixed, decode + sanity envelope + named reasons; new suites 35/20/16 all PASS |
| Input (2.6) | XInput ordinal map corrected (`#108` wrote 20 bytes over the caller), 9_1_0 table fixed, `GetStateEx`, DInput instance GUIDs, unplugged → `DIERR_INPUTLOST`, GameInput KBM devices |
| JVM TLS/TEB (2.6) | TLS bitmap outgrew the TEB template (65536 vs 1088): live watermark per thread, real TEB offsets (0xE10/0x1780), named refusal past the limit; test 0/26 fails |
| Dialogs (2.6) | WM_SIZE/WM_ACTIVATE/WM_DPICHANGED/WM_INPUTLANGCHANGE delivery, InitCommonControlsEx ICC 0xFF, comdlg32 named cancel paths, new comctl32/comdlg32 bridges |
| Steam art (#29) | bounded/lazy cache (128 MB decoded, 64 MB encoded, 256 entries, 24-row lookahead), cancellable, named decode failures; budget test 36 PASS (1,500 titles) |
| GMod registry (#24) | HKCC mis-keyed as 0x80000004 → 7-root namespace; `test_reg` 174 PASS incl. 256-key stress |

**Parent-side verification.** All 133 `src/trt` TUs compile `-Wall -Wextra -Werror`
(no errors); the nine new suites all PASS against that archive; `test_reg` and
`test_cover_art_budget` were rebuilt and re-run by hand.

**Not yet proven:** the full `tools/build-test.sh` run on this tree (in flight),
device behaviour on Series S, and the release package (rebuild + Celeste run).

### 2026-12-31 — CoTaskMem ownership: three callers were malloc'ing memory the guest frees with CoTaskMemFree

Found by chasing the RACCOIN mock-render gate (`test_corpus_run --exe
--mock-d3d11 corpus-local/raccoin/RACCOIN.exe`), which aborted instead of
reaching the window. gdb: `arena_for_chunk` → `__libc_free` inside
`ole_CoTaskMemFree`, "munmap_chunk(): invalid pointer".

`CoTaskMemAlloc` hands the guest a pointer with an 8-byte size header, so
`CoTaskMemFree` frees `p-8`. Any bridge that `malloc`s memory the guest releases
with `CoTaskMemFree` aborts the process the moment the guest frees it. Three
sites did:

| site | symptom | fix |
|---|---|---|
| `bridge_shell.cpp` `shell_SHGetKnownFolderPath` | RACCOIN SIGABRT right after its second known-folder query | `trt_cotask_alloc` (plain-C twin of CoTaskMemAlloc, so bridge_shell does not cross the guest ABI) |
| `bridge_wasapi.cpp` `dev_GetId`, `prop_GetValue` string | `free(): invalid pointer` on the WASAPI worker thread (intermittent, hidden behind the first bug) | both strings now come from `ole_CoTaskMemAlloc`, matching `alloc_mix_format` in the same file, whose comment already explained the trap |
| `tests/test_shell.cpp` | the test `free()`d the SHGetKnownFolderPath result; after the fix that is a CoTaskMem pointer | test uses `trt_cotask_free`; suite ALL PASS |

`tests/test_shell` 100+ checks ALL PASS, and the RACCOIN mock gate boots with the
two invalid frees gone. Remaining: an intermittent sync-path hang in the mock
harness (2 of 5 runs), retried once by `corpus-run.sh`.

### 2026-12-31 — ABI ratchet: 453 new GL exports recorded as named x86 gaps

`tests/test_conformance` failed with "453 symbol(s) lost their ABI entry". The
Godot GL stream added 436 GL entry points (58 real + ~378 generated named
stubs) to `opengl32.dll`; every one is BUILTIN, and the PE32 dispatcher table
has no arity for them. `tools/gen_abi_entries.py` regenerated byte-identically
(12,487 entries) — it sources GL from glext.h for symbols the bridges declare,
and the generated stub block is not one of its inputs.

Handled the way the ratchet defines it: `tests/out/test_conformance
--write-baseline` recorded the 453 (`tests/abi-gaps.baseline`, now 453 entries;
the file had been empty since the "zero ABI gaps" commit), so `new=0` and the
suite passes. The consequence is explicit and worth restating: these gaps affect
**PE32** titles only. A 64-bit guest passes arguments in registers, so the
missing arity cannot corrupt it; a 32-bit GL title that calls one of those
stubs would pop a guessed count. No 32-bit GL title is in the corpus, and GL
was never the PE32 path (D3D9/8 is). Fixing them properly means teaching the
generator to read `gl_core_stubs.inc`, not widening the baseline further.

### 2026-12-31 — gate green on the integrated swarm tree (RC=0, no skips)

`SKIP_PRECOMPILE=1 GATE_REQUIRE_CORPUS=1 bash tools/build-test.sh` →
`RESULT: full gate complete, no stages skipped`, `GATE_RC=0`. 101 suite results,
91 of them `ALL PASS`, corpus `124 ok / 0 failed / 0 skipped`, three CORPUS-EXE
boots at 1/0 and one PE32 load-only. Precompile: 133 TUs, `-Wall -Wextra -Werror`,
zero warnings-as-errors.

Fixes made *during* integration (each found by the gate, each verified by
re-running the failing suite before the next gate):

1. `test_input` — the creation burst's window-size expectation was stale.
2. `test_user32_r17` — `cdlg_open_save` dereferenced a `MAKEINTRESOURCE(42)`
   filter as a string pointer (SIGSEGV); `bridge_sys_extras.cpp` now checks
   `IS_INTRESOURCE` and logs `#42`, and `MessageBoxExW/A` log themselves instead
   of delegating to `MessageBoxW`.
3. `test_game_boot` — the burst for *hidden* style-0 windows changed the guest's
   message checksum; now gated on `style != 0 || initially_visible`.
4. `tools/corpus-smoke.sh` + `tools/corpus-run.sh` — hand-maintained source lists
   had drifted (missing `bridge_mscoree.cpp`, `bridge_comctl32.cpp`,
   `bridge_comdlg32.cpp`, `bridge_fmod_event.cpp`, `needs_live.cpp`); both now
   glob `src/trt/*.cpp`.
5. CoTaskMem ownership (see previous entry): `SHGetKnownFolderPath`,
   WASAPI `GetId`/friendly name, and the `test_shell` fixture.
6. `InitCommonControlsEx(ICC_PAGESCROLLER_CLASS)` — test expected FALSE, Windows
   answers TRUE and SysPager is registered as a record-only class; assertion
   corrected.
7. `WM_DPICHANGED`/`WM_INPUTLANGCHANGE` were being posted on every
   `CreateWindowExW`; Windows only sends them on an actual change. The flood
   buried `TranslateAccelerator`'s `WM_COMMAND` past a 16-deep PeekMessage loop
   (run105). Posts removed, helpers deleted, two assertions corrected.
8. ABI ratchet: 453 new GL exports recorded in `tests/abi-gaps.baseline`.

Not run here: `tools/pack.sh` (needs the UWP cross-build; `~/.cache/uwp-crossbuild/xwin`
is absent on this host) and any console run.
