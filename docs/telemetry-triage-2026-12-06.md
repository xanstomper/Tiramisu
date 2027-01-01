# Xbox crash triage, December 6, 2026

## Feedback and runtime follow-up

The next read-only snapshot contained 1,298 records from 79 anonymous console
IDs, through 22:01:39 UTC. Five Hello Neighbor Alpha 2 rows on `0.2.36.0`
reported exit 9001 and a failed `MSVCP140.DLL` load. The native dynamic loader
could reject a module missing from the built-in catalog before trying the
already-known Xbox runtime alias. `LoadLibrary` now checks the actual host
runtime for the allowlisted MSVCP 140 family. `GetModuleHandle` only checks
loaded modules and dynamic export lookups use the existing system resolver.
The offline regression verifies the alias, a real export lookup, and failure
when the runtime or export is unavailable. No Hello Neighbor gameplay was
verified.

The shared runtime suite passed 444 checks and the telemetry suite passed 85.
The host cross-built and the isolated Xbox UWP preview was signed. The
feedback HTTP tests checked categorization, duplicate retries, payload limits,
rate limiting, and private storage. The production feedback route still
needs to be mounted on Zynema. The existing crash feed remained readable.
See [Feedback on Xbox](feedback.md) for the form and service integration.

On Series S, the signed `0.2.39.1` preview opened the feedback form and
rendered a typed feature request in review. A deliberately invalid PE
returned to the dashboard with an error and opened the bug composer. Its
review screen displayed the game and error code only after opting to include
launch details.
A separate PE64 probe found neither MSVCP 140 host library on that console
and returned `ERROR_MOD_NOT_FOUND`. Its deliberate `ExitProcess(127)`
left the preview at Xbox Dev Home and still needs investigation. The
regular dashboard was relaunched after testing.

## Evening snapshot and follow-up

The read-only feed returned 1,235 records from 79 anonymous console IDs,
through 19:18:39 UTC. The newer Muck and ULTRAKILL Demo exits on `0.2.36.0`
recorded native fallback for `advapi32!CryptImportKey` and
`advapi32!CryptEncrypt`. Master Key recorded the same fallback pattern for
`crypt32!CryptEncodeObject`. These entries identify compatibility gaps
encountered before exit 127. The feed does not establish which call caused any
of those exits. The ATLYSS cluster still needs a trace that names the failing
operation.

- `LdrGetProcedureAddress` now resolves counted names and ordinals through
  Tiramisu's guest module tables. It preserves the caller's Win32 last error.
  PE32 callers receive guest addresses or traps. The launch report records
  named misses and a bounded trace of successful lookups.
- The CryptoAPI bridge uses Xbox CNG for RSA public-key encryption and CBC
  encryption and decryption with imported AES plaintext keys. It handles
  sizing calls, CryptoAPI's RSA byte order, CBC feedback and key lifetime.
  `CryptEncodeObject` writes DER for RSA public keys, SubjectPublicKeyInfo and
  octet strings. Wrapped and private-key blobs, other encodings and CSP-backed
  key stores remain outside this implementation.
- Both WEBFISHING fault rows are from `0.2.36.0`. All 58 OpenGL names visible in
  their import lists and event tails already resolve in `0.2.37.0`.
  The reports also showed `wsock32!#12` and `winmm!midiInGetID` falling
  through to Windows. The former now formats the IPv4 address through the
  Winsock bridge. Since this runtime advertises zero MIDI input devices, the
  latter returns `MMSYSERR_INVALHANDLE` for unavailable input handles.

The signed `0.2.37.2` private preview ran a nine-step PE64 fixture on Series S.
It verified an AES known-answer vector and round trip, RSA public-key
encryption, DER output, native loader hits and misses, Winsock ordinal
formatting and WinMM's input result. The host logged the missing fixture
symbol with `STATUS_PROCEDURE_NOT_FOUND`. The OpenGL fixture also returned
its full pass mask after creating a D3D11-backed WGL context. The regular
dashboard was restored after both runs.

Offline, the compatibility suite passed 394 checks, the telemetry suite
passed 77, and the OpenGL suite passed 50. PE32 checks cover the four-byte
loader result, the guest address returned by Winsock, and DER encoding from a
32-bit blob. The ABI audit found zero new gaps. The affected games were
absent from the accessible console. WEBFISHING and the Unity exits still
require replay on systems with the games installed.

## Earlier snapshot

The earlier read-only snapshot contained 982 records. The 225 received December 6 UTC ran through 11:07:20.376 UTC. Those records contain 11 host-fault launches, five guest-fault launches, and twelve stack-bearing crash rows. A launch row and crash row can describe the same attempt. The other records contain 184 returns and thirteen guest exits. The seven records added after the initial review all reported returns. A return records an execution outcome. Rendering and gameplay need separate evidence.

The source baseline is `b728226` and the public build under test in the newest fault records is `0.2.32.0`. The raw feed and console identifiers are kept outside the repository.

## Runtime changes

### Unity module snapshots

Three RACCOIN records and one each for Lethal Company and Granny Forsaken on `0.2.32.0` share `STATUS_INVALID_HANDLE` at `ntdll.dll+0x1642aa` and the same two kernel32legacy stack frames. Two older Hollow Knight Silksong reports match that signature.

In RACCOIN's UnityPlayer DLL, the reported return address `+0xa2af47` follows a call through the pointer returned for `Module32First`. The module lookup also resolves `CreateToolhelp32Snapshot` and `Module32Next`. The bridge supplied a guest snapshot handle, while the unsuffixed ANSI functions could resolve to native Windows. The native function could not read the guest handle. The guest passes a 568-byte `MODULEENTRY32` for the call.

The shared Toolhelp bridge now exports the two public ANSI names and writes the correct four Windows structure sizes. PE32 module walks use guest addresses, validate the output span, and skip native-only images. Snapshot publication and closure use the same table lock. The regression uses dynamic kernel32legacy lookup, reads the recorded guest image, tests cursor reset and exhaustion, checks untouched memory after the output, and verifies that a closed handle returns `ERROR_INVALID_HANDLE`.

### PE32 string-copy failures

Eight Half-Life records on `0.2.31.0` show a host access violation at `tiramisu.exe+0x8b0da2` during x86 execution. In the public package's executable, this location is the destination store in the native ANSI string-copy routine. These records lack the last reached import and guest call stack. The static VCRUNTIME140 imports listed in the reports are already recognized by the PE32 dispatcher and do not identify the caller.

The PE32 bridge returned a truncated host pointer from copy and concatenation calls that return the destination. A subsequent call could use that value as a guest address. The shared patch keeps `strcpy`, `strcat`, and `lstrcpyA` in guest memory, returns the guest pointer, and preserves cdecl or stdcall arity. It checks both spans before writing and invalidates affected translated code. Invalid CRT arguments follow guest exception handling. Win32 `lstrcpyA` returns NULL on failure. The regression chains the returned pointer into an API-set string call and exercises page crossings and the end of the guest reservation. A fresh Half-Life run will establish whether this is the reported caller.

### Ordinal imports and PE32 argument counts

The exact source baseline exposed 281 missing PE32 arity entries. The same gap list appeared after the snapshot and string fixes. Wine's DLL specifications, published headers, and the pinned DirectX and GDI+ declarations provide the missing stack sizes. The generated entries cover D3DX9/10/11, MSI, DirectInput, GDI+, comctl32, and the DirectX setup version query. The dispatcher now includes the actual ordinal in the lookup and the last-import diagnostic. An ordinal without a known stack convention stops in the guest before the bridge changes its stack.

Twenty-three entries cover the Windows Installer ordinals recorded by the earlier Brawlhalla triage. The Xbox runtime has no Windows Installer database. Record creation returns a NULL handle, unknown products and components return `INSTALLSTATE_UNKNOWN`, and installer UI queries return their own no-change values. Other installer calls retain their explicit failure status. The regression enters actual ordinal traps and checks the return value, instruction pointer, and stack adjustment. ABI conformance covers stack metadata. Graphics output, COM interfaces, and installer behavior require separate tests.

### Optimized builds and missing imports

The first signed Series S preview resolved the static MSI ordinal but stopped at dispatch. The linker folded the missing-import sentinel's zero-returning function together with the real zero-returning MSI handler. The dispatcher then interpreted the shared address as a missing import. The marker now has a distinct data address. The offline red build reproduced two failures with identical-code folding enabled. The same configuration passed after the change.

## Validation

The focused runtime suite passed 260 checks. It completed 1,291 runs in 60 seconds with identical-code folding enabled. The PE32 execution suite passed, and the ABI scan found zero missing arity entries across 7,775 built-in exports. The telemetry queue and crash report suites passed 74 and 40 checks respectively.

The UWP host compiled and linked. The isolated signed Series S preview `0.2.32.1` used executable SHA-256 `65136dd256c803418fe12847cbb8bcd80f59f88c30fb56119955439becbfa3e6`. Both probes launched through the normal Tiramisu game shelf and returned to the dashboard. The PE64 probe resolved the ANSI snapshot APIs dynamically, read its loaded module, exhausted the snapshot and verified the error after closing it. The PE32 probe chained the CRT return address into a second string call and invoked MSI ordinal 137 through a static import. Both printed their success markers on the console. The regular Tiramisu installation was brought back to the foreground after the run.

The available Series S Cuphead folder contained `Cuphead.exe`. The four crash pairs used `launcher.exe`. End-to-end game validation requires the affected executables and their launcher or runtime configuration.

## Exit-127 root-cause diagnosis (offline follow-up)

The exit-127 instrumentation exposed two classes of blocker that kept the
records generic: loader paths that failed before any named miss, and a
failure card that discarded the captured evidence. First, the system-module
resolver only accepted `msvcp140*` runtime aliases and did not use the API-set
target or alias table in `builtin_module_fallback`/`trt_module_catalog_route`,
so allowlisted runtimes (for example `vcruntime140_1`, `concrt140`,
`msvcp140_atomic_wait`) could fail a load even when the console provider was
available. `can_use_system_module_for_path` also left `..` components in
constructed paths and rejected `C:\Windows\` and `System32\downlevel\`
locations. `GetModuleHandleExW(FROM_ADDRESS)` could not map a bridge function
back to its synthetic module, and failed PE32 `LoadLibrary` loads never
entered the e127log ring. All four paths now record or resolve faithfully.

Second, the host now classifies the e127log ring at exit time: missing DLL
(with Win32 error), missing export/delay-load/static-import miss, unloaded
module, unimplemented stub API, or last guest debug message (newest failure
wins, metadata entries ignored). The enriched detail flows into the failure
card explanation/advice, the per-game log (`exit-127: ...`), the support
verdict's missing-dependency evidence, and the on-disk failure record. Empty
rings remain the honest generic "cannot identify" wording. Offline regression
coverage is `tests/test_exit_127_rootcause.cpp`; affected titles still need a
fresh run on a patched console build.

## Remaining fault groups

| Records | Signature | Evidence still needed |
| --- | --- | --- |
| 7 | Unity invalid handle on RACCOIN, Lethal Company, Granny Forsaken, and Hollow Knight Silksong | Confirm that each uses the repaired module walk and passes it on Xbox. Load and play a real scene to catch the next blocker. |
| 8 | Half-Life PE32 host string-copy access violation | Re-run the exact binary and capture the last reached bridge call, guest stack, module, and faulting address if startup still fails. |
| 8 | Four Cuphead launch/crash pairs in `launcher.exe+0xda270` on `0.2.30.0` | Identify whether Steam metadata, a saved choice, or folder discovery selected the launcher. Previous direct Cuphead gameplay refers to `Cuphead.exe`. Verify both documented launch paths before changing launcher selection. |
| 1 | Buckshot Roulette native device-path fault at `d3d11on12.dll+0x4336c` on `0.2.32.0` | Collect a stack, active backend and its last resource operation. This row recorded zero presents and no failing graphics call. |
| 1 | God of War native entry access violation on `0.2.30.0` | Repeat with the verified CRT depot and the original bundled middleware. The old row's unresolved CRT and middleware symbols do not identify a reached failing call. |
| 1 | Hotline Miami 2 PE32 access violation on `0.2.27.0` | Retest the x87 math and x86 exception fixes already in the runtime, then identify the first new failure. |
| 2 | One Brawlhalla launch/crash pair in `Adobe AIR.dll+0x1a0009` on `0.2.26.0` | Retest the DDE, module-resolution and MSI ordinal changes. Capture the first invalid argument or unresolved call in the AIR path if it still fails. |

For console validation, keep the shipped version and executable hash with each run. Verify rendered menus and player input, then test a real level, audio and save/reload where the title supports them. A clean API fixture covers the runtime behavior it exercises.
