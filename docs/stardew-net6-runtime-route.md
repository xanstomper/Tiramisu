# Stardew Valley 1.6 (.NET 6) runtime route

Decision note for Tiramisu. Written clean-room from the local spec, this tree,
and public Microsoft/Mono/.NET documentation. No competitor source, binary, or
game files were opened.

## Question

Stardew Valley 1.6 is a .NET 6 + MonoGame x64 title. Tiramisu's managed path
currently embeds Mono 6.8 for .NET Framework/XNA titles (Celeste). Which route
should Stardew take?

- **Route A — guest CoreCLR:** run `Stardew Valley.exe`, the native .NET 6
  apphost, through the PE64 loader. The apphost loads the bundled
  `hostfxr.dll`/`coreclr.dll` itself, and CoreCLR JITs MonoGame under W^X.
- **Route B — embedded Mono:** skip the apphost and enter
  `Stardew Valley.dll` under the embedded Mono host, mapping
  `MonoGame.Framework` to FNA.

## Evidence

1. **The .NET 6 apphost is a native PE with no CLR directory.** The existing
   `trt_pe_is_managed()` bit is zero for the apphost. It is therefore not a
   candidate for the current Mono routing; route A is the natural path once
   the apphost is classified.
2. **The bundled Mono 6.8 has no .NET 5+ reference set.** The packaged
   framework (`/usr/lib/mono/4.5` used by the gate, matching the bundled
   `6.8.0.105` runtime) contains `mscorlib`, `System`, `System.Core`,
   `System.Xml`, `System.Data`, `System.Drawing`, `System.Numerics`,
   `System.Runtime.Serialization`, `System.Security`, `System.Configuration`,
   `System.Xml.Linq`, and the I18N assemblies. It has **no `Facades`
   directory**, so there is no `System.Runtime.dll`, `System.Console.dll`, or
   other .NET 6 contract assembly for a `net6.0` assembly to bind against.
3. **Offline probe.** A hand-written IL assembly was assembled with `ilasm`
   with references to `System.Runtime`, `System.Console`, and
   `System.Private.CoreLib` at version `6.0.0.0`. System Mono 6.12, which does
   ship `4.5/Facades/System.Runtime.dll`, ran it and printed its message.
   The bundled 6.8 framework inventory cannot satisfy those references. A
   standalone embed probe against the 6.8 shared library crashed on this Linux
   host before reaching managed code, so the 6.8 runtime itself was not
   executed here; the missing-framework evidence above is decisive for the
   BCL question either way.
4. **Route A still depends on the guest CoreCLR surviving UWP.** The apphost
   and CoreCLR are ordinary guest PE64 modules, so the PE64 loader is the
   right first attempt. The open risks are AppContainer JIT/W^X support,
   CoreCLR's Windows API surface, and MonoGame's native dependencies
   (SDL2/D3D11/DXGI). These are not exercised by this Linux gate.

## Decision

**Take route A for Stardew Valley 1.6.** A self-contained .NET 6 install
already carries the entire runtime and BCL, so it avoids recreating the .NET 6
framework. Route B would require a newer embedded Mono plus a .NET 6 facade
set, and would still need a MonoGame-to-FNA compatibility layer; that is a
larger, lower-confidence lift than running the shipped runtime.

Route B remains the correct path for .NET Framework/XNA titles (Celeste), and
for any future .NET 5+ title only after the embedded runtime can bind the .NET
6 contract assemblies. It is not used for Stardew today.

## What this lands

- The synthesizer records `dotnet_route`, `dotnet_tfm`,
  `dotnet_self_contained`, and `dotnet_route_reason` in
  `.tiramisu/profile.json`.
- A native apphost with a self-contained runtime is **route A**: the host logs
  the route and continues on the native PE64 loader with
  `DOTNET_EnableWriteXorExecute=1`, `COMPlus_EnableWriteXorExecute=1`, and
  `DOTNET_TieredCompilation=0`. CoreCLR failures surface as CoreCLR's own
  diagnostics instead of being swallowed.
- A framework-dependent apphost (runtimeconfig but no local
  `hostfxr`/`coreclr`), an apphost without a runtimeconfig, and a directly
  selected .NET 5+ managed assembly are **blocked and named** with the
  `dotnet_route` preflight blocker / `TRT_ERR_DOTNET_ROUTE`. They do not fall
  through to the wrong runtime and fail obscurely.
- `%APPDATA%\StardewValley\Saves` maps through the existing shell bridge to
  `C:\users\player\AppData\Roaming\StardewValley\Saves`, i.e. under
  `LocalState\drive_c\...` on device.

## Offline tests

- `tests/test_engine_synthesizer.cpp` section 26: self-contained net6 apphost
  (route A, no blocker), framework-dependent apphost (blocked), managed net6
  assembly (route B, blocked on Mono 6.8 BCL), .NET Framework managed image
  (route none), and apphost without runtimeconfig (blocked).
- `tests/test_shell.cpp`: `DoEnvironmentSubstA` expands Stardew's
  `%APPDATA%\StardewValley\Saves` to the roaming guest path.

## Remaining risks / hardware work

- Guest CoreCLR startup on the AppContainer, JIT W^X behavior, and MonoGame's
  native SDL2/D3D11/DXGI dependencies need a Series X|S test.
- The documented acceptance milestones (title screen, new farm, save/reload,
  non-silent audio) are not claimed here.
- SMAPI is a later .NET launcher/loader; it should be launched the same way
  once the base apphost reaches the title screen.
