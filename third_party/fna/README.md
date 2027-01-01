# FNA as Microsoft.Xna.Framework (Path B, Celeste)

FNA — the accuracy-focused XNA 4.0 reimplementation — built as the
strong-named XNA assemblies Celeste.exe references, so the game runs under
64-bit Mono without the real (mixed-mode, 32-bit-only) XNA Framework.

## What lives here

| File | What it is |
|---|---|
| `build-fna.sh` | The build: core + forwarders + binding probe. Idempotent; `--force` rebuilds. |
| `graphics-types.txt` | 95 top-level public types of real `Microsoft.Xna.Framework.Graphics` 4.0.0.0 |
| `game-types.txt` | 16 top-level public types of real `Microsoft.Xna.Framework.Game` 4.0.0.0 (minus `GamerServicesComponent`) |
| `xact-types.txt` | 7 top-level public types of real `Microsoft.Xna.Framework.Xact` 4.0.0.0 (Terraria) |
| `AssemblyInfo.core.cs` | Substitute AssemblyInfo: version 4.0.0.0 (FNA's own is 26.11.0.0) |
| `AssemblyInfo.graphics.cs`, `AssemblyInfo.game.cs`, `AssemblyInfo.xact.cs` | Forwarder AssemblyInfos, version 4.0.0.0 |
| `gen/` | Generated forwarder sources + binding probe (build artifacts) |
| `out/` | **Kept outputs**: the four DLLs + `Microsoft.Xna.Framework.dll.config` |
| `LICENSE-MS-PL` | FNA's license (Microsoft Public License), copied from upstream |

Source clone: `../fna-src/` (FNA master `852e4af`, the commit the Path B
spike tested). The clone is never modified by the build.

## Recipe (proven by the Path B spike, 2026-11-20)

1. **Core**: upstream `make release` via mcs (classic .NET 4.x build,
   ~342 files + 8 embedded stock-effect `.fxb` resources), retargeted to
   `-out:Microsoft.Xna.Framework.dll` (mcs names the assembly after the
   output file) with the substitute AssemblyInfo above. The netstandard2.0
   build does NOT run under mineplex Mono 6.8.0.105 (no netstandard facade).
2. **Forwarders**: `Microsoft.Xna.Framework.Graphics.dll` (95 types),
   `Microsoft.Xna.Framework.Game.dll` (16 types) and
   `Microsoft.Xna.Framework.Xact.dll` (7 types) contain only
   `[assembly: TypeForwardedTo]` entries pointing at the FNA core. Type
   lists were enumerated from the real XNA 4.0 GAC assemblies (from
   `xnafx40_redist.msi`) with `monodis --typedef`, filtered to top-level
   public types (`(flags & 7) == 1`). FNA implements the XACT types
   (`AudioEngine`, `WaveBank`, `SoundBank`, `Cue`, `AudioCategory`,
   `RendererDetail`, `AudioStopOptions`) in the core on top of FAudio's
   FACT API, so the separate Xact assembly is only a forwarder.
3. **Binding**: Mono 6.8.0.105 binds the unsigned substitutes to Celeste's
   strong-named references (name + 4.0.0.0 + MS public key token) with no
   strong-name complaint, and ignores Celeste.exe's ILONLY+32BITREQUIRED
   flags. The build script's probe verifies this on every build, including
   the XACT forwarder needed by Terraria.

## Exclusions (deliberate)

- `GamerServicesComponent` is NOT forwarded: FNA has no GamerServices
  namespace, and Celeste has 0 references to it. A future game that
  references it needs a real GamerServices type first.
- Nested public types (collection `Enumerator`s etc.) forward with their
  declaring types; C++/CLI artifacts (`<CrtImplementationDetails>`) and
  the real Game.dll's Win32 interop structs (`NativeMethods/*`) are not
  part of the XNA API surface and are not forwarded.
- The other six XNA assemblies (`.GamerServices`, `.Net`, `.Storage`,
  `.Video`, `.Avatar`, `.Input.Touch`) are not built: Celeste and Terraria
  reference only the four built here. If a future game needs one, add a
  forwarder only after FNA implements a real type to forward to.

## Runtime notes

- FNA's platform backend is chosen by env var: `FNA_PLATFORM_BACKEND=SDL2`
  (default is SDL3, which is not installed on mineplex). The harness test
  sets it. The console backend is Tiramisu_FNAPlatform (below).
- The `.dll.config` maps `FNA3D`/`FAudio`/`SDL2`/`SDL3` to their Linux
  `.so.0` names; the harness puts the FNA3D/FAudio out dirs on
  `LD_LIBRARY_PATH`.

## Tiramisu_FNAPlatform backend (Path B step 2)

`Tiramisu_FNAPlatform.cs` (this directory) replaces SDL windowing/input
with the Tiramisu host surface: the CoreWindow for windowing, the trt
input layer (CoreWindow keyboard/pointer + XInput pads) for input. It is
compiled into the core by `build-fna.sh`, which also patches a *copy* of
upstream `FNAPlatform.cs` (in `gen/`, via `FNAPlatform-tiramisu.patch`)
to add the third dispatch branch; the `fna-src` clone is never modified.

Selection (checked in this order by the patched dispatch):

| Switch | Backend |
|---|---|
| `TIRAMISU_FNA_PLATFORM=1` or `FNA_PLATFORM_BACKEND=TIRAMISU` | Tiramisu (host surface) |
| `FNA_PLATFORM_BACKEND=SDL2` | SDL2 (offline harness) |
| otherwise | SDL3 (upstream default) |

The managed run path selects it through `trt_mono_config.fna_platform`
(`"tiramisu"` / `"sdl2"` / unset) in `src/trt/mono_host.{h,cpp}`; the
host (`src/host/main.cpp`) sets `"tiramisu"` for console managed games.
The backend reaches native code through Mono internal calls registered
by `trt_mono_run` (`src/trt/fna_platform.{h,cpp}`) — no P/Invoke, no
SDL. Outside the Tiramisu host the backend fails loudly in ProgramInit
(internal calls unregistered) instead of limping.

Headless mode (offline Linux harness): with no host window registered
the backend still initializes and answers queries from host state
(display size defaults to 1920x1080, no pads, no keys). A graphics
device cannot be created headless (FNA3D needs a real surface); the
full Celeste boot stays on the SDL2 backend offline
(`tools/build-test.sh` section 45). The headless backend is covered by
`tests/test_fna_platform.cpp` + `tests/probe_fna_platform.cs`
(section 46): all 56 function-table entries populated and pointing at
the Tiramisu backend, plus the event path (key/wheel/char/click fed
through the native ring into Keyboard/Mouse/TextInput state).

Console-verification-pending: real CoreWindow presentation and real
XInput/GameInput state only exist on the console; nothing here claims
them working until tested there. Named gaps (in the backend source):
no on-screen keyboard, no trigger rumble (XInput has none), no
microphone, no touch, no gyro/accel, no settable window title.

## Verification (spike values, 2026-11-20)

- Core DLL ~1,168,896 bytes (exact size varies per build: fresh MVID).
- Core assembly refs: only `mscorlib` + `System`, both 4.0.0.0.
- All four assemblies report Name + Version 4.0.0.0 via `monodis --assembly`.
- XACT playback is covered offline by `tests/probe_xact.cs` (section 46a):
  a synthesized .xgs/.xwb/.xsb is played through the forwarded
  AudioEngine/WaveBank/SoundBank/Cue types under embedded Mono with the
  FAudio mixer on SDL's dummy audio driver. Audible console output and
  Terraria's real content banks remain console-verification-pending.
