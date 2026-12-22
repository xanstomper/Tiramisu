# Tiramisu release change map — next release (target v0.2.53.0)

Status: DRAFT planning document. Staged on branch `release/v0.2.53.0` in the
isolated worktree `~/tiramisu-wt-release-next`. Not committed, not pushed.
Prepared 2026-12-17 (America/New_York). Nothing on the Xbox was changed.

## 1. Baseline and version situation (read first)

| Item | Value | Notes |
|---|---|---|
| Worktree base | `35c2c75` (local `master` HEAD) | "docs: bigger standalone downloads counter under the tagline" |
| Latest release tag | `v0.2.52.0` -> `3c0e0ad` | 2026-12-11, "rc: UuidCreateSequential portable clock" |
| Relationship | `35c2c75` is an **ancestor** of `v0.2.52.0` | The tag is **209 commits ahead** of the base; the base has 0 commits the tag lacks. 416 files differ. |
| Branches containing the tag | `origin/master`, `release-rc-20261211`, `integration/reconcile-dec17`, `offline/astra-dec13` | `origin/master` is the published line. |
| `package/AppxManifest.xml` at base | `0.2.27.0` | Tag has `0.2.52.0`. |
| `README.md` at base | "New in v0.2.26.0" | Tag README says "Current release v0.2.45.0". |
| `src/host/telemetry.cpp` | `k_fallback_app_version = "0.2.6.1"` (line 57) | Same at the tag. |
| `src/host/main.cpp` | "runtime build 0.2.0" (line 2720, `0x00020000u`) | Same at the tag. |
| GitHub release | `v0.2.52.0` with 4 assets | `Tiramisu.msix`, `dev.cer`, `Tiramisu-EdgeSpoof.msix`, `edge-dev.cer` |
| In-flight worktree | `~/tiramisu-wt-p0-batch` on `p0-batch-fixes` at `35c2c75`, clean | No modified or untracked files at inspection time. |

**Consequence:** this branch is a *planning and staging branch off the requested
base*, not yet a releasable tree. `v0.2.53.0` can only be cut from a tree that
contains `v0.2.52.0`. Before any release build, either:

- **Option A (recommended):** rebase or re-create `release/v0.2.53.0` on
  `v0.2.52.0` (`3c0e0ad`) / `origin/master`, then merge `p0-batch-fixes`; or
- **Option B:** merge `v0.2.52.0` into this branch first.

Either step rewrites or advances the branch, so it needs Ben's approval.
Because the files below changed heavily between the base and the tag
(`main.cpp` +1942 lines, `settings.cpp` +533, `telemetry.cpp` +489,
`module_table.cpp` +167), every file-level note must be re-checked against
the tag before implementation lands.

Branch name chosen: `release/v0.2.53.0` — `v0.2.52.0` is the latest tag, so the
next release number is 0.2.53.0.

## 2. Workstream 1 — Audio (FMOD / FSB5 / XAudio2)

Goal: Celeste (and other FMOD Studio / FSB5 titles) run with sound by default.

| File | Planned / in-progress change | Gate |
|---|---|---|
| `src/trt/bridge_fmod.cpp` (905 lines) | Offline FMOD FSB5 decode path (`trt_fsb5_decode_first_sample`, near line 574) — verify the fix is complete and correct for FSB5 banks on the console. | Hardware verification |
| `src/trt/bridge_fmod_studio.cpp` (3985 lines) | FMOD Studio bank load / sample playback; PCM cache accounting (`trt_fmod_studio_pcm_cache_bytes`, ~line 1212) feeds the memory governor (workstream 4). | Hardware verification |
| `src/host/settings.cpp` (1296 lines) | `fsb_decode` default. Declared `bool fsb_decode = false` in `src/host/settings.h:44`; the Celeste profile (~line 827) already forces `fsb_decode=1`. Flip the global default to on **only after** Series S verification. | After hardware proof |
| `src/trt/bridge_audio.cpp` (782 lines) | XAudio2 mixing path — check buffer/latency (`audio_buffer_ms` setting) and underruns. | Tests |
| `src/trt/bridge_dsound.cpp` (516 lines) | DirectSound -> XAudio2 bridge — legacy titles. | Tests |
| `src/trt/bridge_mf.cpp` (1835 lines) | Media Foundation decode used for compressed audio/video streams. | Tests |

Verification: deploy to Series S `10.0.0.23` via Device Portal, launch Celeste
with default settings, confirm audible music/SFX and no audio-related crash in
logs. Only then change the default.

## 3. Workstream 2 — Mono runtime (managed game DLLs)

Goal: unblock managed DLLs loaded through `mscoree.dll!_CorDllMain`
(61 corpus titles blocked).

| File | Planned / in-progress change |
|---|---|
| `src/trt/mono_host.cpp` (1291 lines) | Scaffold Mono hosting for managed *DLL* assemblies (load assembly, run module initializer), reusing the managed-exe path. |
| `src/trt/pe_loader.cpp` (2184 lines) | Detect managed DLLs (CLR header) during load and route them to the Mono host instead of the native loader (`TRT_ERR_MONO` at ~line 668). |
| `src/trt/module_table.cpp` (1215 lines) | `mscoree_CorDllMain` (~lines 1154-1177) currently answers `FALSE` on `DLL_PROCESS_ATTACH` because "no CLR in the guest". Scaffold: hand off to Mono and return the real result. `_CorExeMain` (~line 1183) unchanged. |
| `tools/mscoree-test.sh` | Add a managed-DLL test case. |

Status at base: scaffolding only; not implemented in this branch.

## 4. Workstream 3 — Graphics translation stubs (D3D8 / D3D9 / OpenGL / D3D11)

Goal: close remaining legacy Direct3D and OpenGL stub hotspots.

| File | Lines | "stub/TODO" marker hits at base | Planned change |
|---|---|---|---|
| `src/trt/bridge_d3d8.cpp` | 911 | 89 | Largest legacy hotspot; implement highest-traffic D3D8 stubs. |
| `src/trt/bridge_d3d9.cpp` | 2549 | 44 | Remaining D3D9 stubs (state, shaders, surfaces). |
| `src/trt/bridge_d3d.cpp` | 2240 | 0 | Shared D3D11 backend; verify translated draws/state. |
| `src/trt/bridge_opengl32.cpp` | 4087 | 0 | OpenGL -> D3D11 path; close gaps found by crash logs. |
| `src/trt/bridge_ddraw.cpp` | 834 | 0 | DirectDraw legacy surface path. |
| `src/trt/bridge_vulkan.cpp` | 3462 | 1 | Vulkan -> D3D11 path. |
| `src/trt/spirv_hlsl.cpp` | 2258 | 0 | SPIR-V to HLSL shader translation. |
| `src/trt/glsl_hlsl.cpp` | 1792 | 0 | GLSL to HLSL shader translation. |

Marker counts are a rough grep of "TODO|FIXME|stub" and only indicate where to
look; they are not bug counts.

## 5. Workstream 4 — Memory governor and loader/VFS (5 GB UWP limit)

Goal: reclaim memory before the 5 GB budget refuses allocations
(`ERROR_COMMITMENT_LIMIT`, 1455).

| File | Planned / in-progress change |
|---|---|
| `src/trt/bridge_membudget.cpp` (367 lines) | Soft thresholds already exist (`g_soft80`/`g_soft90`, lines 168-170, reset at 231-235) but only log. Wire them to active eviction callbacks. Default budget 5120 MB (`TRT_MEM_BUDGET_MB`). |
| `src/trt/bridge_mem.cpp` (995 lines) | Mapped-view LRU registry exists (~line 103). Trigger LRU eviction of idle views at 80% and more aggressively at 90%; keep use-after-evict detection. |
| `src/trt/vfs.cpp` (1686 lines) | Trim cached file data under pressure; audit handle/cache growth. |
| `src/trt/iso.cpp` (917 lines) | ISO/image-backed reads — release cached sectors under pressure. |
| `src/trt/bridge_fmod_studio.cpp` | Register FMOD PCM cache as an evictable cache trimmed at the 80%/90% thresholds. |

## 6. Workstream 5 — Build and release pipeline

| File | Planned change |
|---|---|
| `package/AppxManifest.xml` | Bump `Version` to `0.2.53.0` (base: `0.2.27.0`; tag: `0.2.52.0`). |
| `README.md` | Update "out now" banner to the new version. |
| `src/host/telemetry.cpp` | Unify `k_fallback_app_version` (`0.2.6.1`) with the manifest version, ideally derived at build time. |
| `src/host/main.cpp` | Unify "runtime build 0.2.0" with the manifest version. |
| `tools/build-test.sh` | Gate: `TRT_JOBS=2 tools/build-test.sh` (LLVM 19 / clang-cl). |
| `tools/build-test-cached.sh` | Cached gate for faster iteration. |
| `tools/build-host.sh` | Host build (clang-cl -> lld-link). |
| `tools/release.sh` | Builds host and packs both flavors: `Tiramisu.msix` + `dev.cer`, `Tiramisu-EdgeSpoof.msix` + `edge-dev.cer`, plus `SHA256SUMS`. |
| `tools/console.py` | Deploy/verify: `info`, `packages`, `install`, `upload`, `launch`, `stop`, `logs`, `shot`, `proof`. |
| `tools/sanitize-gate.sh` | ASan/UBSan gate after the normal gate. |
| `tools/ship-check.sh` | **Missing at base `35c2c75`**; present at tag `v0.2.52.0`. Another reason to rebase onto the tag before release. |

## 7. Pre-release checklist

- [ ] Ben decides base: rebase/re-create `release/v0.2.53.0` on `v0.2.52.0` / `origin/master` (Option A) or merge the tag (Option B).
- [ ] Merge `p0-batch-fixes` (from `~/tiramisu-wt-p0-batch`) once its fixes are ready and reviewed.
- [ ] Land workstreams 1-4 that pass review; re-verify file notes against the tag.
- [ ] Run `TRT_JOBS=2 tools/build-test.sh`; then `tools/sanitize-gate.sh` and `tools/ship-check.sh` (if present after rebase).
- [ ] Hardware-verify FMOD FSB5 fix on Series S; only then default `fsb_decode` on.
- [ ] Bump version to `0.2.53.0` in `package/AppxManifest.xml`, `README.md`, `src/host/telemetry.cpp`, `src/host/main.cpp`.
- [ ] Pack the 4 release assets with `tools/release.sh`: `Tiramisu.msix`, `dev.cer`, `Tiramisu-EdgeSpoof.msix`, `edge-dev.cer` (+ `SHA256SUMS`).
- [ ] Deploy and verify via `tools/console.py packages` (and `launch`/`logs`) on the Series S.
- [ ] Finalize `docs/release-notes-draft.md`.
- [ ] Commit, tag `v0.2.53.0`, push and publish the GitHub release — **only after Ben explicitly approves**.

## 8. Rules observed

- No commits, no pushes. Only the worktree/branch creation and staging of these two docs.
- `~/tiramisu` and `~/tiramisu-wt-p0-batch` were only read.
- No game files or archives were opened, read or listed.
- No secrets printed or stored. Xbox not touched.
