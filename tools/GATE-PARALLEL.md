# Gate parallelization (tools/build-test.sh)

2026-12-22, branch `fix/gate-parallel-2026-12-22` off
`integration/finish-2026-12-22`. The gate ran ~118 sections strictly
serially on a 4-core box; that serialization was the bottleneck. Most
sections are independent compile+run units. They now run in three
phases. **Pass/fail semantics are unchanged**: exit 0 iff every section
passes; nonzero (the failing section's exit code) if any fails.
`GATE_SERIAL=1` (or `--serial`) restores the exact original order and
direct stdout. `GATE_LIST=1` (or `--list`) prints the section map and
the computed pool width and runs nothing.

## Section map (how this was derived)

Every section was mapped for files it writes under `tests/out/` and
files it reads that another section writes. Findings:

- **Shared read-only foundations**: `libtrt.a` (s0 precompile, already
  `xargs -P`), `tiramisu_host.lib` + `guest_hello*.exe` (s1/s2),
  `kernel32.lib`/`user32.lib`/`guest_game.exe` (s5). Nearly every later
  section reads one or more of these and writes only its own test
  binary / guest PE / import lib.
- **True dependencies** (later section reads an earlier section's
  output): s8b_seh reads `guest_engine.exe` (s10_engine); s11d reads the
  `test_steamworks_full` binary (s11c); s16e/s16f link `d3d9.lib`
  (s13); s64_wineaudio links `dsound.lib` (s14). These run as
  sequential chains inside one pool job.
- **Write-write collisions** (two sections rebuilt the same `$out`
  file in place; harmless serially, a race in parallel): `advapi32.lib`
  (s6 vs s9_registry, from *different* .def sources), `dxgi.lib` (s8
  heredoc .def vs s36), `gdi32.lib` (s26 vs s31, same .def),
  `winmm.lib`/`ole32.lib` (s12/s22 vs s64_wineaudio, same .def),
  `wx_miniz*.o` (s7 vs s33, same sources), `drive_c/` rm-rf'd by both
  s9_registry and s8b_seh. Fixed by renaming the second writer's output
  (`advapi32_reg.lib`, `dxgi_gfx.lib`, `gdi32_gl.lib`, `winmm_wa.lib`,
  `ole32_wa.lib`, `wx33_miniz*.o`, `drive_c_reg/`, `drive_c_engine/`).
  Import-lib file names do not affect guest imports (the DLL name comes
  from the .def `LIBRARY` line); each drive_c user rm-rf+mkdirs its own
  fresh dir exactly as before. Section bodies are otherwise
  byte-identical to the serial script (verified mechanically).
- **Exclusive sections** (serial, machine quiet, after the pool):
  timing/pacing-sensitive (s8b_wasapi, s12_winmm, s57_timers),
  memory-ceiling/governor (s40_memcrash, s41_membudget — a 5 GB budget
  test must not share RAM with three linkers), corpus execution
  (s6b/s6c — unknown writes, executes real game code), Mono/FNA
  (s45/s46 — both run `third_party/build-fna-stack.sh` into shared
  `third_party/*/out`, xvfb, external Celeste files).
- Helper scripts invoked by pool sections were checked: 
  `tests/test_cycle_loader.sh` works in an mktemp dir;
  `tools/build_guest_res.sh` writes only `guest_res*` and reads
  foundation `kernel32.lib`. Settings-family tests use distinct tmp
  dirs.

CPU cost class: pool sections are dominated by 1–3 single-threaded
`clang++ -O2` compiles linking `libtrt.a` (128 clang++ invocations
gate-wide); a few guest-build sections (s27_stage5, s3b_pe32,
s7_guestdll, s26b_desktop) run 7–20 compiler/linker invocations. The
pool queue is ordered longest-first by invocation count (LPT) so the
tail is short. s44_fuzz is run-heavy; s45_mono is the long pole when
Celeste files exist (exclusive, unchanged).

## Scheduler design

- Foundation (s0, s1, s2, s5) serial. s5 is pulled forward from its
  file position because half the gate links its libs. s0's precompile
  fan-out (`TRT_JOBS`) defaults to the pool width instead of fixed 4,
  so it obeys the same load cap.
- Pool: 105 sections in 100 jobs (4 chains + 96 singletons), width =
  `GATE_JOBS` if set, else nproc narrowed by 1-minute load
  (`clamp(2*nproc - load1, 2, nproc)`): full width when load <= cores,
  floor of 2 on a busy box so the gate still beats serial without
  freezing the desktop. Each job logs to
  `tests/out/gate-logs/<chain>.log`; completion lines carry section ids
  and seconds; `GATE_VERBOSE=1` dumps each log as its job finishes.
- Fail-fast: first failing job kills the remaining process groups
  (`set -m` job control), prints the failing log in full, and the gate
  exits with that section's exit code. Note the difference from serial:
  with several broken sections, parallel reports the first *observed*
  failure, serial the first in file order. Rerun `--serial` or
  `GATE_ONLY=<id>` to isolate.
- Every section runs in a subshell with `set -euo pipefail`, preserving
  the original abort-on-first-failing-command semantics. The scheduler
  itself runs `set +e` and captures codes manually — calling a section
  function in a `||`/condition context would suppress `set -e` inside
  the whole body (bash quirk, verified).
- One gate per worktree stands: sections share `tests/out/` by design
  (guest exes resolve sibling DLLs there), so never run two gates in
  the same worktree, parallel or not. Parallelism is *inside* one gate.

## Split-gate option (host suites across mineplex + poop)

All sections are host compile+run; nothing in the gate needs the
console. A split run is two partial gates on the **same tree** whose
section sets partition the pool+exclusive list, both of which must
pass, plus foundation on each side (it always runs):

```sh
# mineplex (4 cores): foundation + exclusive + first half of pool
GATE_SKIP=<poop's pool ids> tools/build-test.sh
# poop (8 vCPU): foundation + second half of pool, no exclusive
GATE_ONLY=<poop's pool ids> tools/build-test.sh
```

`--list` prints ids/phases/costs to build the partition (balance by
cost, not count). Requirements and caveats:

- Same commit on both sides, verified by hash before merging results;
  a partial gate prints `PARTIAL gate` and is never a green by itself.
- Toolchain parity: clang 19 + `~/.local/bin/lld-link` on both; s8_gfx
  additionally needs the xwin SDK cache or it SKIPs — a skip on one
  side must be matched by a real run on the other, or the section is
  uncovered. Same for corpus (corpus-local/), Mono/FNA (Celeste files,
  mcs, xvfb): exclusive sections stay on mineplex unless poop is
  provisioned identically.
- `libtrt.a` is rebuilt per machine (s0); do not ship artifacts
  between sides — the point is independent verification of one tree.
- Expected win is bounded by the exclusive+foundation serial tail on
  mineplex; splitting only helps if the pool dominates wall time.
  Measure one parallel gate first (`gate: ALL SECTIONS PASSED in Ns`
  plus per-job seconds) before building split automation.

## Risks / proof still owed

- No full gate was run for this change (gate running + load throttle
  at authoring time). Proof owed before trusting it as *the* gate:
  one parallel green and one `--serial` green on the identical tree,
  then a deliberately broken section to confirm fail-fast attribution.
  Until then `GATE_SERIAL=1` is the fallback and master stays
  gated-green only on an exact tree.
- Unknown shared state inside test binaries (fixed /tmp paths, cwd
  files, ports) cannot be ruled out from the script alone; the known
  cases were checked (above). A parallel-only flake should be treated
  as a shared-state bug: move the section to exclusive or give it a
  private path, do not just retry.
- Timing sections are exclusive, but pool sections with internal
  timeouts (none known besides s46's, exclusive) could still flake
  under full-width load on a busy box; the load cap is the mitigation,
  `GATE_JOBS=2` the manual override.
- Disk: pool jobs link concurrently; `tests/out/` grows by per-section
  logs only, but peak concurrent linker temp usage rises with width.
