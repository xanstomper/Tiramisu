# 14 — Frame-time measurement (host Present, native games)

**Patch:** `14-frame-time-host-present.patch` (applies to
`src/trt/bridge_d3d.cpp` — the guest DXGI swapchain shim).
**Apply from the repo root (`~/tiramisu-brown-merge`):**
`git apply 14-frame-time-host-present.patch`.
**Independent** of patches 01/02/03/06/07/08 — it can land alone.
**Verified** (2026-11-21 ~15:10 EST): `git apply --check` passed
against the live brown-merge tree (with the coordinator's uncommitted
.155 work present); a real `git apply` in a throwaway worktree produced
output byte-identical to the edited copy. Caveat: verified against the
tree as of 15:10 EST — if the coordinator edits `bridge_d3d.cpp` in
these regions first, re-run `git apply --check` before applying.

## What it does

Timestamps every guest `IDXGISwapChain::Present` and logs the rolling
average + p95 frame time to `tiramisu.log` every 60 frames, so the
first Sekiro boot on the console produces real framerate numbers
instead of guesses. This is the measurement Ben's "perfectly optimized
to run smooth" bar needs: without it, smooth is unprovable.

## Why this hook (and not the two obvious ones)

- **Patch 03 is the wrong hook for native games.** It instruments
  `D3D11_SwapBuffers` in the FNA3D driver — which only Mono/FNA games
  (Celeste) call. Sekiro, GoW and RACCOIN never go through FNA3D, so
  patch 03 never fires for them.
- **`swapchain.cpp:500` is the wrong hook too.** `swapchain_present()`
  is called only from `main.cpp:2994` (quick-menu overlay) and
  `main.cpp:3070` (launcher UI loop). During gameplay the game frame is
  frozen as far as the host UI is concerned — sampling there would
  report the menu's `Sleep(16)` cadence (~60fps by construction), not
  the game's framerate.
- **The real hook is `fake_sc_Present` / `fake_sc_Present1`** in
  `src/trt/bridge_d3d.cpp` (vtable slots 8 / 22 of the guest's fake
  swapchain). Every D3D11 game's Present funnels through here before
  the call is forwarded to the real host swapchain. The sampler runs
  just before the real Present call, so the interval between samples
  is the frame period as the game experiences it, including any vsync
  block inside Present.

## How it works

- **Timer:** `std::chrono::steady_clock` — QPC-backed on MSVC/UWP,
  i.e. the same clock `QueryPerformanceCounter` reads. The trt tree is
  deliberately `windows.h`-free (`pe.h`), so the Win32 QPC API is not
  used directly; the guest-facing QPC bridge
  (`bridge_kernel32.cpp now_qpc_ticks`) is `clock_gettime`-based for
  the same reason. No new includes were needed (`<chrono>` was already
  included).
- **Frame time:** the interval between consecutive pre-Present
  timestamps.
- **Ring buffer:** the last 120 frame times in a fixed `double[120]`
  array — zero allocation in the Present path. A separate total
  counter drives the 60-frame log cadence.
- **p95:** copy + insertion sort of the window (120 elements, once per
  60 frames — negligible). Index = round(0.95 × (n−1)).
- **Logging:** `snprintf` into a stack buffer + `trt_trace` (the
  allocation-free trace writer; same `tiramisu.log` file the
  `/api/logs` endpoint reads). Log line:
  `trt: frame avg=12.3ms p95=16.1ms n=120` — the same format as patch
  03, minus the `FNA3D info: ` prefix, so one grep (`trt: frame`)
  finds both.
- **Coverage:** both `Present` and `Present1` are sampled. `Present1`
  falls back to `Present` when its slot is missing, and the fallback
  is not double-counted (the sample sits only in the direct paths).
  `DXGI_PRESENT_TEST` presents are skipped (no frame is shown). The
  D3D12 real-slot path is sampled too (a real frame is presented).
- **Threading:** D3D11 games present from a single render thread, so
  no lock is taken (a torn sample in a pathological
  multi-thread-present case would only skew one window's numbers; the
  log write itself goes through `trt_trace`'s mutex).
- **Kill switch:** `-DTRT_FRAME_TIME=0` compiles the whole thing out
  — the sampler, its statics, and both call sites vanish.
- **Failure mode:** none that can crash the game. If `trt_trace` was
  never initialised it no-ops (null FILE* check). The first frame has
  no previous timestamp and is skipped, not recorded.

## What the log lines look like

One line every 60 frames (~1/second at 60fps), starting after the
first 60 frames:

```
trt: frame avg=12.3ms p95=16.1ms n=60
trt: frame avg=14.8ms p95=22.4ms n=120
trt: frame avg=15.1ms p95=21.9ms n=120
```

`n` grows 60 → 120 as the ring fills, then stays 120 (rolling window).

## How to read the numbers

- **p95 < 16.7ms** — locked 60fps. The game holds full frame rate;
  the optimisation bar is met on framerate.
- **p95 16.7–25ms** — mostly 60fps with dips into the 40s. Playable;
  look at what dips (busy scenes, shader compiles, asset streaming)
  before optimising blindly.
- **p95 25–33ms** — sustained 30–40fps. Playable but not smooth; the
  bottleneck needs a real profile, not guesses.
- **p95 > 33ms** — under 30fps. Not smooth by any measure.
- **avg ≫ p95 or p95 spiking** — hitches, not a steady bottleneck.
  Look at what the game was doing at that point before blaming the
  renderer.
- **No lines at all** — Present is never reached (the game died
  before the first frame) or the patch did not land (see below).

## Known limitations

- **Game switches mix windows.** The ring is not reset when a game
  exits, so the first ~2 seconds after launching a new game blend the
  old game's tail with the new game's frames. It self-corrects within
  120 frames; ignore the first two log lines after a launch.
- **Present rate ≠ displayed rate** if the game presents frames the
  compositor drops (e.g. uncapped framerate above the display
  refresh). Read alongside the visual result, not instead of it.

## How to verify it landed

1. `grep -c trt_host_frame_time_sample src/trt/bridge_d3d.cpp`
   → 3 (definition + 2 call sites).
2. After the next console test, `grep "trt: frame" tiramisu.log` →
   one line per 60 frames once the game is presenting.

## Build gate (offline, 2026-11-21 ~15:03 EST)

Built in a scratch worktree (`~/tiramisu-frame-time`, branch
`frame-time-host-present`, base `f79dd34`) — the brown-merge tree was
never modified. `SKIP_GATE=1 SKIP_MONO_CELESTE=1
tools/build-host.sh out-frametime` ran to completion (exit 0 under
`set -e`): compile + link + all post-link checks passed
(FNA3D/Mono/FAudio checks, subsystem sanity).
`out-frametime/layout/tiramisu.exe` 7,788,032 B contains the
`trt: frame avg=` format string (confirmed via `strings`), and the
sampler symbol is present in the `bridge_d3d` object. Zero warnings
from `bridge_d3d.cpp` (all build warnings are pre-existing in other
files).

Build note for the next offline builder: a fresh worktree lacks
`third_party/mono-bridges/gen/` (git-ignored generated `.inc` files)
— the first build attempt failed on the missing
`gen_steam_failvisible.inc`. Copy `gen/` from brown-merge (read-only)
or run `third_party/mono-bridges/gen-failvisible.py` before building.
