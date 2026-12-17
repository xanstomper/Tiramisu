# Xbox crash triage, December 5, 2026

Baseline is main at `35c2c75`, with manifest version `0.2.27.0`. The read-only feed returned 450 JSON Lines records received December 2–5 UTC. The records include 110 guest or host fault outcomes, 249 entry or load returns, 88 guest exits, one running report, and two crash records without an outcome. One of the latter reports was explicitly marked as a fixture. At least 26 guest faults appear as both a launch record and a stack-bearing crash record, matched on build, report identity, title, launch sequence, code, and timestamp. The fault total counts records. Only 53 of those records have a fault signature. A follow-up read returned the same 450 rows. A guest exit or returned entry point alone establishes neither a crash nor playable gameplay.

## Changes

| Evidence | Shared change | Verification scope |
| --- | --- | --- |
| Six 0.2.27.0 records (three launch records and three crash records) recorded live calls to seven unresolved VC10 CRT exports. | Register a bounded `MSVCR100.dll` bridge for the Win64 heap family, string functions, PID, initializer table and legacy `_vsnprintf`. Prefer a game-supplied provider through the guest loader. Keep the fallback's allocator and callback state together. The layout-dependent CRT surface remains unresolved. The PE32 allocator and initializer paths operate on guest memory. Other new PE64 exports are kept out of PE32 host dispatch. | Exercise heap round-trip, return pointers, zero padding, initializer order, failure propagation, exact-fit formatting, truncation and unknown exports. |
| Thirty-two 0.2.27.0 GameMaker records list a missing static import of `DwmEnableMMCSS`. Sixteen have the same executable-relative AV signature. | Bind the compositor scheduling request to an explicit unsupported HRESULT on Xbox and provide its one-argument x86 ABI. | Test both BOOL values and argument count. The import list supplies no evidence that this call caused the AV. |
| Eight fault records list `SHGetDiskFreeSpaceExW` as an unresolved import. The existing kernel32 function reports fixed fabricated capacity. | Bind the shell export to the existing kernel32 entry point and query the VFS-resolved directory's real filesystem. A bad path fails without writing output parameters. The PE32 call passes actual guest output buffers. | Compare total capacity and output invariants to `statvfs`; test absent paths, current-directory lookup, and shell/kernel routing. Mounted disc-image capacity remains unsupported. |
| Stack reports lacked the launch stage, and caught host SEH in mapping and PE32 execution supplied a code without a module and offset. | Carry the current launch stage into the existing crash record. Add a resolved host module and relative offset to the existing launch record where the wrapper supplies a fault PC. Leave unclassified addresses without an absolute pointer. | Verify stage, leaf-only module and offset serialization under the existing opt-in policy. |

## Open signatures

- **Sonic Triple Trouble 16-bit.** Sixteen stack records and sixteen launch records point to a secondary host access violation at `tiramisu.exe+0x34912` in 0.2.27.0. Both published images matched archived linker maps. The offset lands in the exception filter’s attempt to dump fault-site instruction bytes. The filter now snapshots the exception and captures only a bounded best-effort unwind. Reporting occurs after the handler takes control, and the PC is handled as an address label. The static DWM import is a separate gap. The original guest exception is still unknown and needs a new run.
- **Unity and native invalid handles.** Twenty-nine older stack records share a host `ntdll.dll` invalid-handle signature. Twenty-seven include `kernel32legacy.dll` and UnityPlayer frames. Two include kernelbase, UCRT and Qt frames. The earlier changes guarded UCRT handle adoption and static binding. The follow-up also resolves a dynamic kernel32legacy module handle through the same guarded kernel32 export table. Reproduce with this build to see which invalid-handle faults persist.
- **Mapping and interpreter host faults.** The feed contains 12 mapping faults, 16 x86 execution faults and one native-entry host fault. The older rows lack the fault location needed to distinguish crashes inside the loader, ABI dispatch, graphics or resource code. The new launch signatures target that evidence gap.
- **Other fault signatures.** One older stack report places a breakpoint exception in a guest executable. Its launch record cannot show whether it came from a debugger check, an assertion, or an explicit break. One Qt6Gui stack row lacks an outcome, and a TestDll row is marked as a fixture. The PE32 host faults include one C++ exception in addition to fifteen access violations. Two older guest-fault launches carry only code 5. These need a phase, exact module or call site before a fix can be isolated.
- **Managed DLL probes.** Three 0.2.26.0 guest exits report multiple doubled DLL suffixes. The shared loader already checks for an existing extension in its name probes. The records do not identify which caller supplied those names or confirm the probes were fatal.
- **Brawlhalla and Adobe AIR.** The eight fault records contain four stack-bearing faults at two offsets in `Adobe AIR.dll`. Three additional launches recorded exit code 3. The DDE bridge now validates identifiers, isolates an instance's string handles, releases its objects on shutdown, and fails cleanly when no conversation transport exists. Shell disk-space queries use the first patch's VFS implementation. New traces are needed to identify which RPC or ATL exports are used, whether the MSI ordinals and `SHGetSettings` matter, and where the Adobe AIR inputs fail.
- **Slay the Spire and Java.** Three stack records and three launch records report a JVM access violation at `jvm.dll+0x27b1da`. The first patch implements the seven reached VC10 calls. The follow-up adds observed math, integer conversion, errno and lock operations. `strtoul` now uses the Windows 32-bit `unsigned long` contract even on LP64 hosts. Retesting requires the authorized matching JVM and game. CRT data exports and version-dependent FILE, C++ exception and object layouts require their own validation.
- **Icy Tower.** Two records show the x86 path returned. The feed contains no fault outcome for these launches and no rendering or playability evidence.
- **Remaining graphics and middleware signals.** Two GDI+ exports in older rows have implementations in the current tree. Isolated shader-failure counters and an early device error do not identify a rejected operation. Correlate them with launched build, renderer and the first failing call before changing a GPU contract.

For follow-up, compare the deployed package version and executable hash, reproduce through the normal Play path, and use the first bad return or fault location to drive a synthetic regression. Track the actual rendered menu, input response, and gameplay separately from load results.

## Test results

- Baseline `test_telemetry_fixes` reported four failures covering VC10 binding, the DWM contract and ABI, and the shell disk-space export. The patched suite passed all 111 checks.
- `test_telemetry` passed all 63 checks, including the new launch stage and host fault signature assertions.
- `test_conformance` reported zero PE32 ABI gaps. The initial broad run caught an unintended shfolder alias for the new Shell32 export. The final registry exposes it only through Shell32 and kernel32's existing entry point.
- The corpus smoke test loaded all 123 PE files from the existing Mineplex corpus and exited successfully. This was load-only verification.
- The UWP host compiled and linked with the final runtime sources. The resulting executable passed the build script's subsystem and export checks.
- The broad offline rerun exposed a timing race in the FNA mouse probe under build load. The test now feeds a raw delta after the managed probe enables relative mode, then verifies the delta and its consumption. Both the config-selected and environment-selected backends passed. This change is limited to the test harness.

The complete offline gate passed across two runs. The first completed through the pre-FNA checks. The second resumed at the corrected FNA probe and passed through the final telemetry regression suite.


## GitHub preparation

The first verified batch landed on master as `b20a6a3`. Both batches keep the existing package version. The release gate for the affected titles is a fresh Xbox run that preserves the original fault under the repaired reporter, then verifies a rendered menu and gameplay where an authorized install is available. Startup and load-only checks support the API changes but do not establish those title milestones.

The follow-up regression tests failed in six places on the first patch batch. They passed after the DDE, VC10 and dynamic kernel32legacy changes, with 117 focused checks and zero PE32 ABI gaps. The linked UWP host and 123 load-only corpus checks passed again.

The complete offline gate exited successfully on the follow-up runtime. Both managed FNA backend-selection modes passed in that run.
