# Release import regression set

Run tools/build-test.sh from the repository root. The conformance test now
reads tests/imports-052.tsv in addition to checking the unchanged ABI baseline.
Use tests/out/test_conformance --release-imports for the individual outcomes.
The older --imports mode still measures direct module addresses only.

These are the 172 distinct DLL and symbol pairs from a filtered 0.2.52 sample
that lacked both a direct resolver address and a PE32 intrinsic at 637bd49.
They are not 172 launch failures. There is no per-launch architecture in
this fixture. A working PE32 route says nothing about a 64-bit caller.

| Rows | Route | Scope |
| ---: | --- | --- |
| 125 | guest-x86 | Interpreter-only CRT, C++ and exception entries |
| 1 | guest-data | The VC10 command line pointer cell |
| 9 | serial-x86 | One-worker OpenMP team with guest callbacks |
| 19 | gl | OpenGL state and immediate-mode picking and feedback |
| 7 | system-x64 | Exact names in the x64 MSVC import library. Check the request reaches the app DLL alias. The test loader always returns null. |
| 9 | negative-probe | Optional Unity extension names queried on the Steam API DLL. Keep these absent. |
| 2 | truncated | Incomplete decorated C++ strings. No prefix match. Obtain full names from a new trace. |

The expected column describes routing only. It does not certify all call
semantics, platform availability or rendering. The PE32 intrinsic marker
is not a native function pointer. Use x86_dispatch_import for behavioral
tests. The guest test covers bounds, formatting, x87 overflow, string handling,
a nested serial fork and loop state. OpenGL tests cover depth/name hits,
buffer overflow, pass-through and window coordinates, and plane retrieval.

## Limits

The legacy CRT inherits the existing guest exception model, including
continue-search handlers, termination on unhandled exceptions, no debugger
and no separate host RTTI name cache. Wide formatting uses the shared
ASCII-oriented engine. Non-default locales and full multibyte behavior
remain open. Serial VCOMP runs the whole range on one worker. It does not
model scheduling fairness, parallel speedup or every scheduling policy.

Selection and feedback accept immediate points, lines, strips, triangles,
quads and polygons. Array draws in those modes return an explicit GL error.
Clipped feedback attributes, culling and custom clip planes are incomplete.
Stipple, accumulation, color-index, scalar material/light and texture planes
are compatibility state. D3D rendering does not reproduce all these effects.
Direct hardware comparisons and actual app DLL availability need a console.

## Signature references

Microsoft CRT headers and x86 calling convention documentation, OpenGL 1.1
sections 5.2 and 5.3, and Wine vcomp and msvcr120 export specifications.
The x64 SDK check can be repeated by matching column two of the system-x64
rows literally against the defined names in llvm-nm output for msvcprt.lib.
No private game data or per-user identifiers belong in this fixture.
