# Sekiro import audit — what the game needs from the Tiramisu bridge

**Date:** 2026-11-21 ~15:00 EST · **Auditor:** WooWop (audit subagent, offline)
**Test line:** `~/tiramisu-brown-merge` (with the .154 MCI patch in the tree)
**Scope (DON'T LOOK rule):** PE headers and import/export tables ONLY — the same
metadata the Tiramisu loader itself reads. No asset files, no data files, no
archive contents were opened, listed, or inspected. The 8 PE files below were
extracted from the archive via the SSHFS mount into `/tmp/sekiro-pe/` on
mineplex for header analysis only, and deleted when the audit finished.
Reproduce with: `unrar e <archive> sekiro.exe <dlls...> /tmp/sekiro-pe/`
(flat extract, headers only).

## Bottom line

- **59 gaps total: 40 launch-blocking + 19 delay-import (non-blocking).**
  **27 more are uncertain** (bridge table misses that the host/alias fallback
  may save — only a console launch can settle them).
- **All 40 launch-blocking gaps are covered:** 37 by ready patches 10, 11, 13
  (verified `git apply --check` against the brown-merge tree) + 3 audio gaps
  whose fix is **already in the working tree** (patch 12 superseded, see below).
- **If the coordinator applies patches 10/11/13 before the next build, the
  import stage should clear in one launch** instead of one crash per gap.
  The remaining risk is the 27 uncertain fallbacks and runtime behavior
  (mss64 audio, CryptoAPI calls).

## Files audited (game-root PEs only)

| PE | Size (B) | Imports | Delay imports | Exports |
|---|---|---|---|---|
| sekiro.exe | 68,005,448 | 534 (25 DLLs) | 0 | 209 |
| fmodex64.dll | 1,646,080 | 165 (7 DLLs) | 0 | 709 |
| fmod_event64.dll | 561,664 | 221 (3 DLLs) | 0 | 492 |
| fmod_event_net64.dll | 1,363,456 | 272 (4 DLLs) | 0 | 561 |
| bink2w64.dll | 374,272 | 107 (4 DLLs) | 19 (mss64.dll) | 73 |
| oo2core_6_win64.dll | 1,085,952 | 66 (1 DLL) | 0 | 66 |
| amd_ags_x64.dll | 107,520 | 74 (3 DLLs) | 0 | 29 |
| steam_api64.dll | 365,344 | 9 (7 DLLs) | 0 | 1,104 |

Out of scope (not loaded by sekiro.exe): the installer uninstaller and the
`Artwork_MiniSoundtrack/` duplicates (a separate soundtrack app).

**No CRT imports at all** — Sekiro links the CRT statically (no msvcrt /
msvcp140 / vcruntime140 / api-ms-win-crt-* imports anywhere).

## How the loader resolves imports (from module_table.cpp + pe_loader.cpp)

`resolve_through_table`, in order:
1. **Native DLL override** — a game-shipped DLL in the search dir shadows the
   bridge for overridable modules (everything except the kNoOverride list:
   kernel32, ntdll, user32, gdi32, advapi32, ole32, ws2_32, ucrtbase,
   vcruntime140*, msvcp140*, dxgi, d3d11/12, etc.). The guest DLL loads
   (DllMain runs) and the symbol resolves from ITS exports; if the guest DLL
   lacks the export, resolution falls through to the table.
2. **API-set redirect** (api-ms-win-* → target DLL; none in Sekiro's imports).
3. **Table lookup** by route: **STUB** → any symbol binds to a fail-visible
   thunk (never a load failure); **BUILTIN** → symbol must be in the
   registered table, else falls back to `g_system_load` (real host DLL by
   name/alias) and then nullptr → **FAIL IMPORT → launch rc=IMPORT**;
   **SYSTEM** → `g_system_load` or FAIL; **unknown module** → `g_system_load`
   attempt only, then FAIL. Ordinal-only imports synthesize `"#<ordinal>"`;
   BUILTIN binds an ordinal iff the table registered `"#<ordinal>"`.
4. **Delay imports bind lazily** — delay-import gaps do NOT block launch.

Relevant aliases: d3dcompiler_43 → d3dcompiler_47 (SYSTEM); xinput1_3 →
xinputuap.dll; vcruntime140/msvcp140* → `*_app.dll`. **gdi32 has NO system
fallback** — LoadLibrary("gdi32.dll") fails in an AppContainer, so a gdi32
table miss is a hard FAIL. kernel32/kernelbase/user32/ntdll/ws2_32/dxgi/d3d11
ARE host-shipped, so their BUILTIN misses may be saved by fallback
(uncertain — verify on console).

## Gap list — 40 launch-blocking (IMPORT kind), ranked

### 1. wldap32.dll — 16 imports, all sekiro.exe — MODULE MISSING ENTIRELY
No route, no alias, host doesn't ship it. All imported by ordinal; mapped to
names via the system wldap32 export table:

| Ordinal | Function | Ordinal | Function |
|---|---|---|---|
| #22 | ldap_err2string | #50 | ldap_search_s |
| #26 | ldap_first_entry | #60 | ldap_simple_bind_s |
| #27 | ldap_next_entry | #79 | ldap_value_free_len |
| #30 | ldap_get_dn | #143 | ldap_init |
| #32 | ldap_first_attribute | #200 | ldap_memfree |
| #33 | ldap_next_attribute | #211 | ldap_set_option |
| #35 | ldap_get_values_len | #301 | ber_free |
| #41 | ldap_msgfree | | |
| #46 | ldap_unbind_s | | |

A coherent LDAP query-client set, almost certainly pulled in by a statically
linked library; never meaningfully callable on a console (no LDAP server).
**This is the #1 gap — it blocks the exe itself.** Fixed by patch 10 (STUB
route — the established pattern for never-called modules like mscoree/glu32).

### 2. advapi32.dll — 15 imports (BUILTIN, table has 66)
- **CryptoAPI ×8, sekiro.exe:** CryptDecrypt, CryptDestroyKey,
  CryptEnumProvidersW, CryptExportKey, CryptGetProvParam, CryptGetUserKey,
  CryptSetHashParam, CryptSignHashW. The bridge's AcquireContext hands out a
  fake provider handle (0xC4190001), but no key object can ever exist (no
  CryptGenKey/CryptImportKey), so every key operation honestly fails. **If the
  log shows these being called at runtime, saves or tickets may need a real
  provider later — a runtime question, not a load question.**
- **Event log ×3, sekiro.exe:** DeregisterEventSource, RegisterEventSourceW,
  ReportEventW. No event log on the console.
- **Security descriptor ×2, sekiro.exe:** InitializeSecurityDescriptor,
  SetSecurityDescriptorDacl. No security model on the console.
- **Registry ×2, fmodex64.dll:** RegEnumKeyA, RegOpenKeyA. **These are
  fmodex64's next failures after the .154 MCI fix** — the .153 launch stopped
  at mciSendCommandA before these were ever attempted. Fixed by patch 11 as
  real wrappers onto the existing ExW implementations.

Existing CryptoAPI in the table (for context): CryptAcquireContextW/A,
CryptReleaseContext, CryptGenRandom, CryptCreateHash, CryptHashData,
CryptGetHashParam, CryptDestroyHash, SystemFunction036.

### 3. gdi32.dll — 3 imports (BUILTIN, table has 89; NO system fallback)
ExtEscape (amd_ags_x64.dll — AMD AGS GPU queries), GetGlyphOutlineW
(sekiro.exe — font metrics), GetKerningPairsW (sekiro.exe — font metrics).
No driver escapes and no font engine exist on the console. Fixed by patch 13
(own failure values: 0, GDI_ERROR, 0).

### 4. msacm32.dll — 2 imports (BUILTIN, table has 14)
acmFormatSuggest, acmStreamSize (both fmodex64.dll). **Already fixed in the
working tree** (see patch 12 note below): FormatSuggest → ACMERR_NOTPOSSIBLE,
StreamSize → input size == output size (exact for the bridge's PCM identity
streams).

### 5. crypt32.dll — 1 import (BUILTIN, table has 13)
CertDuplicateCertificateContext (sekiro.exe). Duplicate is AddRef + return
the same pointer; the console never issues a real context. Fixed by patch 13.

### 6. d3d9.dll — 1 import (BUILTIN, table has 2)
D3DPERF_GetStatus (sekiro.exe; PIX-marker query, the exe's ONLY d3d9 import).
No profiling tools attached → 0. Fixed by patch 13.

### 7. d3dx11_43.dll — 1 import (BUILTIN, table has 14)
D3DX11SaveTextureToFileW (sekiro.exe; texture dump to disk). Not implemented
→ E_NOTIMPL. Fixed by patch 13.

### 8. winmm.dll — 1 import (BUILTIN, table has 53 incl. the .154 MCI fns)
waveOutSetVolume (bink2w64.dll). 41/42 winmm imports bound. **Already fixed
in the working tree** (see patch 12 note below): MMSYSERR_BADDEVICEID (4),
like the rest of the waveOut surface.

## Delay imports — 19, NON-blocking (bink2w64.dll → mss64.dll)

AIL_allocate_sample_handle, AIL_digital_latency, AIL_init_sample,
AIL_load_sample_buffer, AIL_mem_alloc_lock_info, AIL_mem_free_lock,
AIL_minimum_sample_buffer_size, AIL_register_EOB_callback,
AIL_release_sample_handle, AIL_resume_sample, AIL_sample_buffer_available,
AIL_sample_buffer_info, AIL_sample_user_data, AIL_set_sample_buffer_count,
AIL_set_sample_channel_levels, AIL_set_sample_playback_rate,
AIL_set_sample_user_data, AIL_set_sample_volume_pan, AIL_stop_sample.

mss64.dll (Miles Sound System) is NOT shipped with the game. Bink/Miles audio
will fail at runtime IF called (logo videos / cutscenes). **No patch written**
— that would mean inventing a Miles bridge, out of scope. Report as a runtime
risk: if Bink video audio matters, the Miles surface needs a bridge or a
Bink-side bypass. The video itself (bink2w64.dll's non-delay imports) is clean.

## Uncertain — 27 (BUILTIN miss, host/alias fallback MAY save; console is the arbiter)

- **d3dcompiler_43.dll ×1** (sekiro.exe): D3DGetBlobPart. Alias →
  d3dcompiler_47 (SYSTEM, real UWP component) — likely OK.
- **kernel32.dll ×23 unique** (sekiro.exe, fmodex64.dll, fmod_event64.dll,
  fmod_event_net64.dll, bink2w64.dll): ChangeTimerQueueTimer, CreateProcessA,
  CreateTimerQueue, CreateTimerQueueTimer, DeleteTimerQueueTimer,
  ExpandEnvironmentStringsA, FileTimeToLocalFileTime, FindFirstFileExA,
  FindNextFileA, GetDriveTypeA, GetEnvironmentStrings, GetFullPathNameA,
  GetStringTypeA, GetVersionExA, GetWindowsDirectoryA, GlobalMemoryStatus,
  LCMapStringA, LocalFileTimeToFileTime, OpenFile, ReadConsoleA,
  ReadDirectoryChangesW, SetHandleCount, SignalObjectAndWait.
- **user32.dll ×3:** CharLowerBuffA (fmodex64.dll), FindWindowW, SendInput
  (sekiro.exe).

Caveat: import binding stops at the FIRST failure, so the .153 launch (which
died on mciSendCommandA) never attempted most of these — the uncertain list is
genuinely unverified. Per-DLL coverage: kernel32 751 imports, 0 gaps, 32
uncertain (per-PE counting with duplicates), 719 builtin; user32 65 imports,
0 gaps, 3 uncertain, 62 builtin.

## Clean confirmations (0 gaps)

- **Guest-resolved (native override):** fmodex64.dll — all 307 imports (from
  exe + fmod_event DLLs) via guest exports; steam_api64.dll — all 16 exe
  imports via guest exports; bink2w64.dll — all 25; oo2core_6_win64.dll —
  all 6; amd_ags_x64.dll — all 3; fmod_event64.dll — all 48.
- **SYSTEM:** ws2_32.dll (47 imports — proven by .151: the WS2_32 ordinal
  bound to the real system ws2_32.dll).
- **BUILTIN, full coverage:** d3d11.dll (1), dxgi.dll (1), dinput8.dll (1),
  imm32.dll (1), ntdll.dll (1), ole32.dll (14), oleaut32.dll (2), psapi.dll
  (1), shell32.dll (3), shlwapi.dll (1), wsock32.dll (38), xinput1_3.dll (2).
- **0 STUB-bound:** no imported DLL is on the STUB route (advapi32/dinput8/
  d3d9/steam_api64 are all bridge-registered BUILTIN, overriding STUB defaults).

## Ready patches — `ready-patches/`

| Patch | Contents | Status |
|---|---|---|
| 10-wldap32-stub.patch | STUB route for wldap32.dll in module_table.cpp k_defaults | ✅ `git apply --check` OK (2026-11-21 15:05 EST) |
| 11-advapi32-sekiro-gaps.patch | 15 advapi32 fns in bridge_reg.cpp (2 real Reg wrappers + 13 fail-visible stubs) | ✅ `git apply --check` OK |
| 12-sekiro-audio-stubs.patch | waveOutSetVolume + acmFormatSuggest + acmStreamSize | ⚠️ **SUPERSEDED — already in the working tree** (uncommitted, alongside the .154 MCI patch). File renamed to `12-sekiro-audio-stubs.patch.SUPERSEDED` so it can't be applied by accident (would fail on the function hunks and duplicate the table entries, which sit at different positions in the tree tables). |
| 13-sekiro-small-stubs.patch | D3DPERF_GetStatus, D3DX11SaveTextureToFileW, CertDuplicateCertificateContext, ExtEscape, GetGlyphOutlineW, GetKerningPairsW | ✅ `git apply --check` OK |

**Coverage: 40/40 launch-blocking gaps** — 16 (patch 10) + 15 (patch 11) +
6 (patch 13) + 3 (already in tree). Patches were NOT applied to the tree —
the coordinator applies what it needs. Patch format matches the existing
ready-patches convention (`#` comment header, unified diff, apply from the
repo root with `git apply <patch>`).

Note on verification: the first `git apply --check` run failed all four with
"corrupt patch" — the patch files were missing their trailing newline (a
recount-script bug, fixed). Patch 12 then failed on its function hunks, which
is how the already-in-tree state was discovered.

## Cross-check against console logs (inconclusive)

Grepped /tmp/sekiro-log151.txt, /tmp/sekiro-log152.txt, /tmp/sekiro-log1.txt
for wldap32 / FAIL / mciSendCommand / RegOpenKey / CryptDecrypt /
waveOutSetVolume / D3DPERF / D3DX11Save / GetGlyphOutline / CertDuplicate /
acmFormatSuggest / ExtEscape — found only GameInput mouse callback lines.
The .151/.152 logs are 213-line /api/logs tails; bind lines scrolled out.
The audit stands on its own; the console test (.154+) is the arbiter.

## Recommendations for the coordinator

1. **Apply patches 10, 11, 13 before the next build** (after the .154 wedge
   clears). The .154 MCI fix + patch 11's Reg*/acm coverage should let
   fmodex64.dll map; patch 10 unblocks the exe itself.
2. **Watch the 27 uncertain on the next launch** — if any FAIL IMPORT names
   kernel32/user32, the host fallback didn't save it and the function needs a
   bridge entry (most are trivial: e.g. GetVersionExA, GlobalMemoryStatus).
3. **Watch for CryptoAPI calls at runtime** (patch 11 logs them). If Sekiro
   actually calls CryptDecrypt/CryptSignHashW during saves, the fake-provider
   story needs revisiting.
4. **Bink/Miles audio is the known runtime gap** — if logo videos or
   cutscenes play silent or crash, that's the mss64 delay-import surface.
5. **Do NOT apply patch 12** — its contents are already in the tree.

## Method note

Audit script: pefile-based import/delay-import/export dump on mineplex,
cross-referenced against a parse of module_table.cpp (k_defaults,
k_dll_aliases) plus every `trt_module_register` call and its `trt_named_fn`
table (brace-matching parser; 133 modules, 116 defaults). Dynamic tables
(steam_api64, vulkan-1, opengl32, openal32) were parsed via whole-file
fallback and flagged approx — irrelevant to the gap list, since all
steam_api64 imports resolve via guest exports. Raw audit output preserved at
`sekiro-import-audit-data.txt` (160 lines, authoritative) alongside this
report; the /tmp/sekiro-pe/ scratch dir (extracted PE headers) was deleted
after the audit.
