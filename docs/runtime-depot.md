# Compatibility catalog and runtime depot

The engine synthesizer follows a game's ordinary imports and reachable delay
imports. `.tiramisu/profile.json` records each dependency's requester, candidate
DLL, architecture check, API Set target and provider hint. The loader makes the
binding decision when it sees the actual export and the current host. Delayed
imports can be optional. Dependencies found with `LoadLibrary` at runtime may
be absent from the static graph.

## What happens when you press Play

Tiramisu mounts the selected folder or disc and applies enabled game overrides.
The synthesizer reads the executable the loader will use, including the
architecture, normal imports, reachable DLLs and delay imports. An explicit
Steam AppID selects the matching record in `data/game-needs.json`. Installs
without an AppID can match by title, alias or executable name. An unrecognized
AppID keeps the observed PE profile without inheriting a different game’s notes.

The catalog incorporates the Mineplex research snapshot as 39 unique titles,
with references to Steam, Lutris, UMU Protonfixes, PCGamingWiki and SteamDB.
The generated table retains the links and combines engine defaults with
title-specific runtime and bridge hints alongside the detected imports. A
Windows or Wine recipe can describe a different game build, and its runtime
names alone do not establish a requirement for this install. The console
consumes these records as data. It provisions only files listed in the
hash-pinned runtime depot catalog.

The launch report, preflight verdict and selected image’s import diagnostics
are written under `LocalState/profiles/<title-key>/.tiramisu` during Play.
This works for read-only installs and distinguishes the actual overlay
executable from the base executable. The loader still uses the mounted game
for its assets and keeps game-provided DLLs ahead of the depot.

## Sources for on-demand provisioning

After preparing the verified DirectX depot, upload it under
`LocalState/runtime-depot-source`, retaining its `x86` and `x64` subfolders.
For a privately managed HTTPS copy of the same layout, put the base URL on the
first line of `LocalState/runtime-depot-source.txt`. A launch without a
configured HTTPS source still works with local staged and cached files.

The launch worker checks startup imports first, then delay imports and
cataloged runtime hints. It fetches only missing catalog entries and verifies
the DLL format, architecture and pinned SHA-256 digest before atomically
publishing each file in `LocalState/runtime-depot`. HTTPS requests have a
shared seven-second deadline and reject redirects. A rejected file in the
local source can fall back to the configured HTTPS source. The loader also
checks the file before mapping it. The report distinguishes a verified depot
entry from one that still needs staging.

Build the existing offline tools with `tools/build-test.sh`, then export the
registry for the build you are testing.

```sh
tests/out/pc2xb --catalog > compatibility-catalog.tsv
```

The catalog lists bridge exports, candidate host exports, implementation
classifications and the x86 stack slots and cleanup convention recorded in the
dispatcher. An implemented entry is a claim from the code. Windows behavior,
graphics support, COM interfaces and game compatibility need their own tests.
Native PE32 and PE64 DLLs use the guest ABI of their own image.

## Prepare the DirectX runtime depot

On a PC with Python 3.11 or newer and `cabextract`, run this command. Use
`--archive` to supply a copy of the Microsoft download you already have.

```sh
python3 tools/stage-runtime-depot.py runtime-depot
```

The tool downloads Microsoft's June 2010 DirectX redistributable, checks its
SHA-256 digest, extracts selected CAB contents without running the installer,
then validates each resulting DLL. The initial catalog covers
`d3dcompiler_42.dll`, `d3dx10_40.dll`, `d3dx10_41.dll`, `d3dx10_42.dll` and
`d3dx11_42.dll`, with both x86 and x64 builds.
[Microsoft DirectX redistributable](https://www.microsoft.com/en-us/download/details.aspx?id=8109)

Upload the resulting directory to the Tiramisu package's `LocalState` using
Xbox Device Portal. The resulting paths are `LocalState/runtime-depot/x86`
and `LocalState/runtime-depot/x64`. Tiramisu then selects the appropriate DLL
automatically when a game requires it. Use the executable's architecture,
even when the console CPU is x64. The game directory and existing built-in
routes have priority. The loader verifies the selected depot binary's PE
header, DLL flag and pinned hash before mapping it. Native dependencies loaded
for an x86 or x64 process must match that process's machine type.

Verified x64 depot DLLs bind their MSVCRT imports to a single host provider.
Missing imports fail the mapping. An ordinary PE64 import from a cataloged
module also fails if the loader cannot resolve its export. The treatment is
scoped to the depot and its cataloged names.

At launch, the preflight notes which known modules can come from the depot.
`tiramisu.log` records a supplied DLL, a checksum rejection or a machine
mismatch. An unresolved regular PE32 import can remain unused. If the guest
calls it and the x86 dispatcher has no implementation, the runtime stops the
guest at the import and reports the module and symbol.

Add future depot providers through a reviewed source with versioned package
and file digests and separate x86 and x64 validation. Add missing Win32,
DirectX, and middleware behavior to the engine registry and regression suite.
Service availability, host GPU functionality, Windows drivers and application
isolation require platform support beyond a DLL catalog.

## Validation

The integrated build passed 318 synthesizer checks and 444 runtime
regression checks. They cover an overridden PE32 executable, a materialized
disc executable, explicit AppID matching and the separate writable reports.
The Microsoft archive staged ten approved DLLs. An independent verifier
accepted all ten for their intended architectures and rejected each one
when checked against the opposite architecture. The Xbox UWP host also built.

In the signed Series S preview `0.2.40.3`, pressing Play on a PE64 fixture
matched its explicit AppID, provisioned `d3dcompiler_42.dll` from the staged
source, and bound the import against the verified DLL. The guest compiled a
pixel shader to DXBC, presented OpenGL output through the D3D11-backed WGL
bridge, and returned its full success mask of 511. The second run reused the
verified cache and produced the same result. The regular dashboard was
restored. This exercise uses a synthetic executable. The HTTPS transport and
individual commercial games need their own on-console runs.

The integrated Series S preview `0.2.41.1` repeated the cold and warm Play
runs and restored the regular dashboard. Engine-wide runtime defaults now
apply to unknown titles. A redistributable suggested by research appears as
an advisory when the startup import graph does not require it. When a
startup import needs a module with no visible provider, preflight names the
specific module even if another member of the same family is available.

The offline build exported 7,494 unique catalog entries across 207 module
names. Long API Set and middleware names retain their full registry keys.
The synthesizer, x86 execution, PE32 loading and ABI conformance suites
passed. In the initial offline run the loader mapped the ten official DLLs
and resolved a named export from each with guest initialization disabled.
A one-minute soak repeated that check 368 times for 3,680 loads and export
resolutions. After the CRT fix, a second one-minute soak repeated the
load-only check 465 times with a simulated host CRT. It resolved 4,650
exports and rejected all 465 incomplete host CRT cases before initialization.
Tests cover a wrong-architecture guest DLL, a same-architecture depot DLL
with an unexpected checksum, guest DLL precedence, and an unresolved x86
call leaving the guest stack untouched. The staging tool also rejected a
same-size input with the wrong archive digest and left the output unpublished.

On the Series S, the first private preview reproduced a host heap-corruption
exit during `d3dcompiler_42.dll` initialization. Its import table had mixed
MSVCRT implementations, and the fault came through the host MSVCRT exit-table
path. With the provider kept coherent, the same PE64 guest loaded the verified
depot DLL, its initializer returned `0x1`, and `D3DCompile` produced a DXBC blob
from a small pixel shader. The signed `0.2.30.2` private preview repeated the
successful probe with strict import binding enabled. Its package identity and
storage were separate from the standard app, which the test relaunched after
the probe. The other SDK DLLs, the physical x86 path and commercial game
launches still need equivalent console checks.
