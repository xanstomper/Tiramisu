#!/usr/bin/env bash
# tiramisu/tools/build-test.sh
# Offline verification: build the guest PE (clang cross, no SDK needed),
# build the loader + host-side test on Linux, run it.
# Exit 0 = every check passed. This is the gate before any console work.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
cd "$here"
out=tests/out
mkdir -p "$out"

# =====================================================================
# Gate parallelization (2026-12-22). The gate used to run ~118 sections
# strictly serially; most are independent compile+run units sharing only
# read-only foundations (libtrt.a, guest_hello*.exe, kernel32/user32.lib).
# Sections now run in three phases (see tools/GATE-PARALLEL.md):
#   foundation  serial: s0 precompile, s1/s2 guest PE, s5 launch path
#   pool        parallel job pool, capped by nproc and current load,
#               fail-fast with per-section logs under $out/gate-logs/
#   exclusive   serial, machine quiet: timing/pacing, memory-budget,
#               corpus execution, Mono/FNA (shared third_party out + xvfb)
# Pass/fail semantics are unchanged: exit 0 iff every section passes,
# nonzero (the failing section's exit code) if any section fails.
#
# Controls (env or flags; unknown flags are ignored for caller compat):
#   GATE_SERIAL=1 / --serial   original serial order, direct stdout
#   GATE_LIST=1   / --list     print section map + job cap, run nothing
#   GATE_JOBS=N   / --jobs=N   pool width (default: nproc, load-capped)
#   GATE_ONLY=a,b              run only these pool/exclusive sections
#                              (foundation always runs; split-gate use)
#   GATE_SKIP=a,b              skip these sections (any phase)
#   GATE_VERBOSE=1             print each pool log as its job finishes
# A partial gate (GATE_ONLY/GATE_SKIP) is NOT a green gate; it exists for
# split runs across machines and targeted reruns. See GATE-PARALLEL.md.
# =====================================================================
GATE_SERIAL="${GATE_SERIAL:-}"
GATE_LIST="${GATE_LIST:-}"
GATE_JOBS="${GATE_JOBS:-}"
for _gate_arg in "$@"; do
  case "$_gate_arg" in
    --serial) GATE_SERIAL=1 ;;
    --list) GATE_LIST=1 ;;
    --jobs=*) GATE_JOBS="${_gate_arg#--jobs=}" ;;
  esac
done
unset _gate_arg

# id phase cost title -- cost = compiler/linker invocations (LPT ordering)
GATE_TABLE='s0_precompile foundation 1 0. Precompile src/trt/*.cpp + miniz_tinfl.c in parallel into libtrt.a
s1_hostlib foundation 1 1. import library for the guest (tiramisu_host.dll)
s2_guestpe64 foundation 5 2. guest PE64: freestanding, imports bound at load time by trt
s3_loader pool 1 3. host-side loader test on Linux
s3b_pe32 pool 14 3b. PE32 guest + loader test (M7 Phase 1: load-only, no execution)
s3e_translator pool 2 3e. Phase 3: PC->Xbox API translator
s3f_universal pool 1 3f. Phase 4: universal guest runner
s3d_uniprofile pool 1 3d. Universal engine (Phase 1+2): import-surface enumerator + universal
s3c_x86exec pool 1 3c. x86 interpreter EXECUTION gate: the instruction bytes must compute.
s4_input pool 1 4. input bridge test (user32 surface the guests consume)
s4b_user32wine pool 1 4b. user32/GDI wineport regression test (Batch 1: audit Slice B HIGHs)
s5_launchpath foundation 5 5. THE launch-path proof: game-shaped PE through the full pipeline
s6_realload pool 8 6. real-game load path: api-sets, delay imports, fail-visible stubs
s6b_corpus exclusive 1 6b. real-game corpus load matrix (hardware-free)
s6c_corpus exclusive 1 6c. STAGE 6 run-depth: EXECUTE real DllMain code on the corpus
s6d_iso pool 1 6d. disc images: ISO9660+Joliet / UDF / raw 2352 -> a mounted drive
s7_guestdll pool 14 7. guest DLL loading: the DLLs a game ships with it
s8_gfx pool 5 8. the graphics bridge: the guests D3D11 calls must reach the hosts GPU
s9_registry pool 4 9. the registry: UWP has none, games expect one
s10_engine pool 4 10. the engine-API batch: mapping, threads, system info, lifecycle
s8b_seh pool 3 8b. STAGE 7: the SEH/unwind surface OrTMMs CRT startup edits
s8c_w1 pool 3 8c. W1: exception dispatch through a real MSVC-shaped personality
s8b_wasapi exclusive 1 8b. WASAPI pacing + CV wake atomicity (Ultra Pool boot-wedge
s8c_unwind pool 1 8c. Unwinder safety (Go Next/UnityPlayer host-SIGSEGV regression:
s9_dinput pool 4 9. DirectInput 8: factory -> device -> acquire -> poll -> state
s10_xaudio pool 4 10. XAudio2: engine -> voices -> PCM submit -> queue state
s11_steam pool 4 11. Steamworks: the auth bridge (no DRM bypass, ever)
s11b_steamacct pool 1 11b. Steam account/library modules: VDF parsing + OpenID validation
s11c_steamfull pool 1 11c. Steamworks full surface: every interface in SDK 1.62 order
s11d_steamwave pool 1 11d. Wave 2 Steamworks + NVAPI hardening
s12_winmm exclusive 4 12. winmm timing: the clock games schedule their frames on
s13_d3d9 pool 4 13. d3d9: the D3D9 -> D3D11 bridge (M5)
s20_d3d8 pool 4 20. d3d8: the D3D8 -> D3D11 bridge (M7)
s21_openal pool 4 21. openal: the OpenAL 1.1 -> console sink bridge (M7)
s22_ole pool 5 22. ole: minimal COM boot + OLEAUT (M7)
s23_shell pool 4 23. shell: SHGetFolderPath / KnownFolderPath / IMalloc (M7)
s24_shlwapi pool 4 24. shlwapi: Path* helpers (M7)
s25_comctl pool 4 25. comctl: common-controls acceptance + ordinal #380 (OrTMM)
s25b_propsys pool 4 25b. propsys: in-memory IPropertyStore + PropVariantTo* (Wine shell)
s26_gdi pool 4 26. gdi: the GDI object/state lifecycle (fonts, DCs, stock objects)
s26b_desktop pool 7 26b. desktop-application paint path: window -> WM_PAINT -> GDI raster
s14_dsound pool 4 14. dsound: DirectSound -> console sink (M6 coverage)
s15_ddraw pool 4 15. ddraw: DirectDraw -> backend present (M6 coverage)
s16_d3dx9 pool 4 16. d3dx9: D3DX math + textures + sprite (M6 coverage)
s16_d3dx8 pool 4 d3dx8: D3DX8 math + textures + sprite (shared d3dx9 subset + adapters)
s16a_d3dx9math pool 4 16a. d3dx9 full math port: Wine math.c through the IAT
s16b_d3dx9io pool 4 16b. d3dx9 IO port: shader queries + image info + checks + fill
s16c_d3dx9mesh pool 4 16c. d3dx9 mesh: remaining-93 batch
s16d_d3dx9effect pool 4 16d. d3dx9 effect: remaining-93 batch
s16e_d3dx9font pool 4 16e. d3dx9 font: remaining-93 batch
s16f_d3dx9surface pool 4 16f. d3dx9 surface: remaining-93 batch
s17_mmedia pool 6 17. mmedia: msacm32/msvfw32/winspool probes (M6 coverage)
s18_img pool 1 18. img: PNG + DDS parsers (M7)
s19_d3dx pool 1 19. d3dx: D3DX10/11 texture/info bridge (M7)
s27_stage5 pool 20 27. STAGE 5 boot-determinism bridges
s28_consolepack pool 1 28. Console-pack bridge suite (OpenGL32, HID+SetupAPI, XInput, WASAPI, W
s29_wave1 pool 1 29. Wave 1 suite (streaming mmap, dynamic tables, VEH, async IO)
s30_wave2 pool 1 30. Wave 2 suite (D3D12 / DXGI 1.6; extended with MojoShader/d3d8to9/gl4
s31_opengl pool 5 31. OpenGL 1.x-4.3 + WGL + GLSL->HLSL translation suite
s32_vulkan pool 4 32. Vulkan 1.0-1.3 + WSI + SPIR-V->HLSL translation suite
s33_webxfer pool 5 33. WebXfer LAN dashboard & streaming folder/zip upload suite
s34_settings pool 1 34. Host settings: persist, clamp, bridge hooks
s34b_settingslink pool 1 34b. Settings linkage: the bridges weak extern "C" hooks must resolve
s34c_overlay pool 2 34c. In-game overlay state machine (header-only): open gating, nav,
s34d_updatecheck pool 2 34d. Update check: version parse/compare, release-feed extraction,
s35_res pool 2 35. PE resource directory: .rsrc walk + FindResource/LoadResource/
s36_triangle pool 5 36. D3D12 TRIANGLE GATE: full render path through a real guest PE
s37_ntdll pool 4 37. ntdll native surface: NtCreateFile/NtReadFile onto VFS, NtCreateEven
s38_kernel32b pool 3 38. kernel32 gap: job objects, console, Toolhelp Module32, mitigation,
s39_d3d12desc pool 1 39. D3D12 descriptor wave: device slots 17-24 (CBV/SRV/UAV/RTV/DSV/
s40_memcrash exclusive 1 40. memory ceiling + MapViewOfFile LRU eviction (item 35) and
s41_membudget exclusive 1 41. 5 GB memory-budget governor: one ledger for VirtualAlloc commit,
s41a_esram pool 1 41a. 32 MB ESRAM acceleration & memory tiering for Xbox One / One S
s41a2_profile pool 1 41a2. last-gen console profile + D3D11 feature-level clamp
s41b_fileviews pool 1 41b. file-backed read-only views: MapViewOfFile over a real archive
s42_asyncio pool 1 42. async file-I/O contract: overlapped read -> GQCS packet, the
s43_fmod pool 1 43. FMOD bridge: lifecycle + wav decode via VFS + mixer submit + loop
s43a_fmodex pool 2 43a. FMOD Ex C++ mangled table + EventSystem (fmod_event64.dll):
s43b_fmodstudio pool 1 43b. FMOD Studio engine: real bank parsing (RIFF/FEV + FSB5 Vorbis),
s43c_fsb5 pool 1 43c. FSB5 envelope: a corrupt bank header is refused BY NAME before any
s44_fuzz pool 1 44. loader fuzzer: malformed PEs must fail NAMED, never crash the host
s45_mono exclusive 3 45. Mono embedding: Celeste.exe boots to the title screen under the
s46_fna exclusive 2 46. FNA platform backend: Tiramisu_FNAPlatform initializes headless
s47_synthesizer pool 1 47. Autonomous Engine Synthesizer & Dynamic API Synthesizer:
s48_spirvcache pool 1 48. Persistent SPIR-V->HLSL cache: codec round-trip (every field the
s49_crashreport pool 1 49. Crash report bundle: fault/registers/settings/census/log sections,
s49a_failcard pool 1 49a. Failed-launch card record: code -> plain words (127, 0xC0000005,
s49a2_launchstages pool 1 49a2. Launch loader stage machine: the real launch stages advance in
s49aa_verdict pool 1 49aa. Pre-launch verdict badge: every blocker flag in plain words, the
s49ab_tfxpolicy pool 1 49ab. TFX (Tiramisu Flux) policy: the toggle must actually decide the
s49ac_stream pool 1 49ac. Live stream, video only (issue #16 slice 1): the fMP4 writers
s49ad_tfxkeys pool 1 49ad. TFX hotkeys (F6 / Shift+F6 / F7): the press-edge state machine
s49b_telemetry pool 1 49b. Anonymous telemetry: queue, JSON shape, caps, opt-out purge
s49c_teleclusters pool 1 49c. Parked telemetry clusters: detail-free faults, Mono 0xe0000001, cod
s50_abi pool 1 50. ABI conformance ratchet: every claimed BUILTIN symbol must answer th
s51_waveout pool 1 51. waveOut is a REAL device: enumerable, readable caps, PCM-only open,
s52_msacm pool 1 52. msacm32 decodes: hand-computed IMA/MS-ADPCM and u-law/A-law vectors,
s53_wavein pool 1 53. waveIn is a REAL capture device: enumerable, readable caps, PCM-only
s54_rootsig pool 1 54. D3D12 root-signature round trip: the serializers must carry the real
s55_mfsteam pool 1 55. Media Foundation objects and the Steam lifecycle are REAL, and the
s56_ordinals pool 1 56. The ordinal imports the corpus actually uses bind and are
s57_timers exclusive 1 57. Multimedia timers are REAL: timeSetEvent runs a thread that fires th
s58_midi pool 1 58. WINMM MIDI virtual synthesizer is REAL: midiOutGetNumDevs reports 1
s_actctx pool 1 activation contexts + .lnk reader (mapped from DesktopMode_uwp, MIT)
s_wineapiset pool 1 Wine POSIX-to-MSIX API-set, WinRT/combase, actctx ntdll, sys_extras
s_version pool 1 version.dll bridge (GetFileVersionInfo*/VerQueryValue*; mapped from
s59_middleware pool 2 59. Middleware bridges: Wwise, Bink, Miles, CriWare
s60_mscoree pool 1 60. mscoree shim: managed exits are clean, _CorDllMain answers a
s61_telefixes pool 1 61. Telemetry crash fixes (handles, PE32 CRT/SEH/x87/SSE2, game APIs)
s62_fnapersist pool 1 62. FNA host-device handoff is persistent (Celeste present-path fix):
s62a_fnapresents pool 1 62a. FNA presents count (Celeste present-path fix): the D3D11
s63_devdrive pool 1 63. Dev Mode D: drive games storage (issue #21): the D: games root
s64_wineaudio pool 8 64. Wine audio port: dsound / XAudio2 / WASAPI / winmm / msacm32
s64_wineinput pool 3 64. Wine input port (dinput wave 2, hid, imm32, usp10, xinput):
s_lane4_user32 pool 3 Lane 4: Wine user32/imm32 MSIX completion exports
s64_winecom pool 1 64. Wine COM/OLE port: VARIANT deep copy/clear (D-11/M-54), SafeArray
s65_binkgap pool 2 65. Bink2 gap symbols (BinkGetFrameBuffersInfo, BinkGetRealtime) and
s66_winenet pool 1 66. Wine networking POSIX-to-MSIX exports (ws2_32, iphlpapi, dnsapi,'

gate_jobs() {
  if [[ -n "$GATE_JOBS" ]]; then echo "$GATE_JOBS"; return; fi
  local n load1 j
  n="$(nproc 2>/dev/null || echo 2)"
  load1="$(awk '{print int($1 + 0.5)}' /proc/loadavg 2>/dev/null || echo 0)"
  # Yield to whatever else is on the box: full width only when load is
  # at/below core count, narrowing as load rises, floor of 2 so the gate
  # still beats serial on a busy machine. GATE_JOBS overrides outright.
  j=$((2 * n - load1))
  ((j > n)) && j=$n
  ((j < 2)) && j=2
  ((n < 2)) && j=1
  echo "$j"
}

if [[ -n "$GATE_LIST" ]]; then
  echo "gate sections (id phase cost title):"
  echo "$GATE_TABLE"
  echo "pool width now: $(gate_jobs) (nproc=$(nproc 2>/dev/null || echo '?'), load1=$(cut -d' ' -f1 /proc/loadavg 2>/dev/null || echo '?'), GATE_JOBS=${GATE_JOBS:-auto})"
  echo "phases: foundation serial -> pool parallel (fail-fast) -> exclusive serial"
  echo "serial mode: GATE_SERIAL=1 or --serial"
  exit 0
fi
# --- pick the LLVM 19 toolchain (STL/loader parity with the console build) ---
LLVM_BIN="/usr/lib/llvm-19/bin"
CLANG="$LLVM_BIN/clang"
LLD_LINK="$HOME/.local/bin/lld-link"
LLVM_DLLTOOL="$LLVM_BIN/llvm-dlltool"
[[ -x "$CLANG" ]] || CLANG="$HOME/.local/bin/clang-19"
[[ -x "$CLANG" ]] || { echo "ERROR: clang 19 not found" >&2; exit 1; }
"$CLANG" --version | head -1

# --- 0a. TFX frame-gen precompiled DXBC: fingerprint + blob structure ------
# The console cannot runtime-compile tfx_fg.hlsl, so the embedded DXBC is
# the primary path; fail fast if HLSL inputs changed without regenerating
# (tools/gen_tfx_fg_dxbc.py) or a blob is not a sound cs_5_0 container.
python3 tools/gen_tfx_fg_dxbc.py --check
python3 tools/gen_tfx_fg_embedded.py --check
clang++ -std=c++20 -O2 -Wall -Wextra -Werror -no-pie   tests/test_tfx_fg_dxbc.cpp -o "$out/test_tfx_fg_dxbc"
"$out/test_tfx_fg_dxbc"


# =====================================================================
# Gate sections. Each original section below is wrapped verbatim in a
# function so the scheduler at the end of this file can run independent
# sections in a parallel job pool. Section bodies are unchanged except
# for the output-file renames noted in tools/GATE-PARALLEL.md (shared
# $out files that two sections used to rebuild in place).
# =====================================================================

gate_sec_s0_precompile() {
# --- 0. Precompile src/trt/*.cpp + miniz_tinfl.c in parallel into libtrt.a ---
objdir="$out/trt_objs"
mkdir -p "$objdir"
if [[ -z "${SKIP_PRECOMPILE:-}" || ! -f "$out/libtrt.a" ]]; then
  rm -rf "$objdir" "$out/libtrt.a"
  mkdir -p "$objdir"
  printf '%s\n' src/trt/*.cpp | xargs -P"${TRT_JOBS:-4}" -I{} bash -c '
    f="$1"
    base="$(basename "$f" .cpp)"
    # -Werror: src/trt is clean under -Wall -Wextra, so a new warning is a
    # regression the gate refuses, not a line to scroll past.
    clang++ -std=c++20 -O2 -Wall -Wextra -Werror -fno-pie -Ithird_party/mono/usr/include/mono-2.0 -c "$f" -o "'"$objdir"'/${base}.o"
  ' _ {}
  clang -O2 -Wall -fno-pie -c src/host/vendor/miniz_tinfl.c -o "$objdir/miniz_tinfl.o"
  clang -std=gnu11 -O2 -fno-pie -c src/trt/mojo_hlsl.c -o "$objdir/mojo_hlsl.o"
  clang -O2 -Wall -fno-pie -c src/trt/vendor_stb_vorbis.c -o "$objdir/vendor_stb_vorbis.o" -DSTB_VORBIS_NO_STDIO
  clang -O2 -Wall -fno-pie -c src/trt/vendor_dr_mp3.c -o "$objdir/vendor_dr_mp3.o"
  ar rcs "$out/libtrt.a" "$objdir"/*.o
fi
}

gate_sec_s1_hostlib() {
# --- 1. import library for the guest (tiramisu_host.dll) ---
rm -f "$out/tiramisu_host.lib"
"$LLD_LINK" /lib /def:src/guest/tiramisu_host.def /out:"$out/tiramisu_host.lib" /machine:x64 /noentry
}

gate_sec_s2_guestpe64() {
# --- 2. guest PE64: freestanding, imports bound at load time by trt ---
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_hello.c -o "$out/guest_hello.obj"
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_data.c -o "$out/guest_data.obj"
"$LLD_LINK" "$out/guest_hello.obj" "$out/guest_data.obj" "$out/tiramisu_host.lib" \
  /NODEFAULTLIB /ENTRY:guest_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /OUT:"$out/guest_hello.exe"
# internally-consistent low-base variant: fixups encode ImageBase 0x1A00000,
# the reloc-path test loads it off that base and checks the DIR64 pass
"$LLD_LINK" "$out/guest_hello.obj" "$out/guest_data.obj" "$out/tiramisu_host.lib" \
  /NODEFAULTLIB /ENTRY:guest_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_hello_reloc.exe"
# fixed-base guest (GameMaker shape, issue #22): no /DYNAMICBASE, no relocs
# — it MUST load at its preferred base 0x140000000; a backend that ignores
# the preferred base must fail it with TRT_ERR_NO_BASE.
"$LLD_LINK" "$out/guest_hello.obj" "$out/guest_data.obj" "$out/tiramisu_host.lib" \
  /NODEFAULTLIB /ENTRY:guest_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /FIXED /BASE:0x140000000 /OUT:"$out/guest_hello_fixed.exe"
file "$out/guest_hello.exe"
}

gate_sec_s3_loader() {
# --- 3. host-side loader test on Linux ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_pe_loader.cpp "$out/libtrt.a" \
  -o "$out/test_pe_loader"

"$out/test_pe_loader" "$out/guest_hello.exe" "$out/guest_hello_reloc.exe" "$out/guest_hello_fixed.exe"
}

gate_sec_s3b_pe32() {
# --- 3b. PE32 guest + loader test (M7 Phase 1: load-only, no execution) ---
# x86 import libs from the .def files (kernel32.def lists the same names
# the 64-bit guest uses; the 32-bit guest declares them cdecl so the
# imports are undecorated, like real PE32 files).
"$LLD_LINK" /lib /def:src/guest/kernel32.def /out:"$out/kernel32_32.lib" /machine:x86 /noentry
"$LLD_LINK" /lib /def:src/guest/guest_lib32.def /out:"$out/guest_lib32.lib" /machine:x86 /noentry
"$LLD_LINK" /lib /def:src/guest/guest_delay32.def /out:"$out/guest_delay32.lib" /machine:x86 /noentry
"$CLANG" --target=i686-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_hello32.c -o "$out/guest_hello32.obj"
"$CLANG" --target=i686-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_data32.c -o "$out/guest_data32.obj"
"$CLANG" --target=i686-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_lib32.c -o "$out/guest_lib32.obj"
"$CLANG" --target=i686-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_delay32.c -o "$out/guest_delay32.obj"
"$CLANG" --target=i686-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/delayimp32.c -o "$out/delayimp32.obj"
"$LLD_LINK" "$out/guest_lib32.obj" /DLL /NODEFAULTLIB /NOENTRY /MACHINE:X86 \
  /DYNAMICBASE /BASE:0x10000000 /OUT:"$out/guest_lib32.dll"
"$LLD_LINK" "$out/guest_delay32.obj" /DLL /NODEFAULTLIB /NOENTRY /MACHINE:X86 \
  /DYNAMICBASE /BASE:0x10000000 /OUT:"$out/guest_delay32.dll"
"$LLD_LINK" "$out/guest_hello32.obj" "$out/guest_data32.obj" "$out/delayimp32.obj" \
  "$out/kernel32_32.lib" "$out/guest_lib32.lib" "$out/guest_delay32.lib" \
  /NODEFAULTLIB /ENTRY:guest32_main /SUBSYSTEM:WINDOWS /MACHINE:X86 \
  /DYNAMICBASE /BASE:0x10000000 /DELAYLOAD:guest_delay32.dll \
  /OUT:"$out/guest_hello32.exe"
file "$out/guest_hello32.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_pe32.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_pe32"
"$CLANG" --target=i686-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_libcaller32.c -o "$out/guest_libcaller32.obj"
"$LLD_LINK" "$out/guest_libcaller32.obj" "$out/guest_lib32.lib" \
  /NODEFAULTLIB /ENTRY:libcaller32_main /SUBSYSTEM:WINDOWS /MACHINE:X86 \
  /DYNAMICBASE /BASE:0x20000000 /OUT:"$out/guest_libcaller32.exe"
"$out/test_pe32" "$out/guest_hello32.exe" "$out/guest_lib32.dll" "$out/guest_libcaller32.exe"
}

gate_sec_s3e_translator() {
# --- 3e. Phase 3: PC->Xbox API translator -----------------------------------
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_pc2xb_translator.cpp "$out/libtrt.a" \
  -o "$out/test_pc2xb_translator"
"$out/test_pc2xb_translator" "$out/guest_hello.exe"
clang++ -std=c++20 -O2 -Wall -no-pie tools/pc2xb.cpp "$out/libtrt.a" \
  -o "$out/pc2xb"
"$out/pc2xb" "$out/guest_hello.exe" "$out/xb_out"
}

gate_sec_s3f_universal() {
# --- 3f. Phase 4: universal guest runner --------------------------------------
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_universal_guest.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_universal_guest"
"$out/test_universal_guest" "$out/guest_hello.exe"
}

gate_sec_s3d_uniprofile() {
# --- 3d. Universal engine (Phase 1+2): import-surface enumerator + universal
#         profile mode. Runs the enumerator against the built guest_hello.exe
#         and asserts trt_synthesize_engine classifies it UNIVERSAL. ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_universal_profile.cpp "$out/libtrt.a" \
  -o "$out/test_universal_profile"
"$out/test_universal_profile" "$out/guest_hello.exe"
}

gate_sec_s3c_x86exec() {
# --- 3c. x86 interpreter EXECUTION gate: the instruction bytes must compute.
#         CPUID/RDTSC, SSE2 packed double + integer SIMD, MMX, 8-bit ALU,
#         0x80 group, REP MOVSB, PUSHA/POPA, FXSAVE/FXRSTOR, ModRM disp/SIB
#         addressing, contiguous guest VA, and the import dispatcher
#         (TLS, GetLastError, Interlocked*, stdcall/cdecl metadata). ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_x86_exec.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_x86_exec"
"$out/test_x86_exec"
}

gate_sec_s4_input() {
# --- 4. input bridge test (user32 surface the guests consume) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_input.cpp "$out/libtrt.a" \
  -o "$out/test_input"
"$out/test_input"
}

gate_sec_s4b_user32wine() {
# --- 4b. user32/GDI wineport regression test (Batch 1: audit Slice B HIGHs) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_user32_wineport.cpp "$out/libtrt.a" \
  -o "$out/test_user32_wineport"
"$out/test_user32_wineport"
}

gate_sec_s5_launchpath() {
# --- 5. THE launch-path proof: game-shaped PE through the full pipeline ---
rm -f "$out/kernel32.lib"
"$LLD_LINK" /lib /def:src/guest/kernel32.def /out:"$out/kernel32.lib" /machine:x64 /noentry
rm -f "$out/user32.lib"
"$LLD_LINK" /lib /def:src/guest/user32.def /out:"$out/user32.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_game.c -o "$out/guest_game.obj"
"$LLD_LINK" "$out/guest_game.obj" "$out/kernel32.lib" "$out/user32.lib" \
  /NODEFAULTLIB /ENTRY:game_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_game.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_game_boot.cpp "$out/libtrt.a" \
  -o "$out/test_game_boot"
"$out/test_game_boot" "$out/guest_game.exe"
}

gate_sec_s6_realload() {
# --- 6. real-game load path: api-sets, delay imports, fail-visible stubs ---
rm -f "$out/api-ms-win-core-synch-l1-2-0.lib"
"$LLD_LINK" /lib /def:src/guest/api-ms-win-core-synch-l1-2-0.def \
  /out:"$out/api-ms-win-core-synch-l1-2-0.lib" /machine:x64 /noentry
rm -f "$out/api-ms-win-core-winrt-l1-1-0.lib"
"$LLD_LINK" /lib /def:src/guest/api-ms-win-core-winrt-l1-1-0.def \
  /out:"$out/api-ms-win-core-winrt-l1-1-0.lib" /machine:x64 /noentry
rm -f "$out/advapi32.lib"
"$LLD_LINK" /lib /def:src/guest/advapi32.def /out:"$out/advapi32.lib" /machine:x64 /noentry
rm -f "$out/d3dcompiler_47.lib"
"$LLD_LINK" /lib /def:src/guest/d3dcompiler_47.def /out:"$out/d3dcompiler_47.lib" /machine:x64 /noentry
rm -f "$out/delayimp.lib"
"$LLD_LINK" /lib /def:src/guest/delayimp.def /out:"$out/delayimp.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_realload.c -o "$out/guest_realload.obj"
"$LLD_LINK" "$out/guest_realload.obj" \
  "$out/api-ms-win-core-synch-l1-2-0.lib" "$out/api-ms-win-core-winrt-l1-1-0.lib" \
  "$out/advapi32.lib" "$out/d3dcompiler_47.lib" "$out/delayimp.lib" \
  "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:real_load_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /DELAYLOAD:d3dcompiler_47.dll \
  /DELAYLOAD:kernel32.dll \
  /OUT:"$out/guest_realload.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_real_load.cpp "$out/libtrt.a" \
  -o "$out/test_real_load"
"$out/test_real_load" "$out/guest_realload.exe"
}

gate_sec_s6b_corpus() {
# --- 6b. real-game corpus load matrix (hardware-free) -----------------------
if [[ -d corpus-local ]] && [[ -n "$(find corpus-local -maxdepth 2 -type f 2>/dev/null)" ]]; then
  bash tools/corpus-smoke.sh
else
  echo "SKIP corpus load matrix: corpus-local/ absent or empty"
fi
}

gate_sec_s6c_corpus() {
# --- 6c. STAGE 6 run-depth: EXECUTE real DllMain code on the corpus --------
if [[ -d corpus-local ]] && [[ -n "$(find corpus-local -maxdepth 2 -type f 2>/dev/null)" ]]; then
  bash tools/corpus-run.sh
else
  echo "SKIP corpus run-depth: corpus-local/ absent or empty"
fi
}

gate_sec_s6d_iso() {
# --- 6d. disc images: ISO9660+Joliet / UDF / raw 2352 -> a mounted drive ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_iso.cpp "$out/libtrt.a" \
  -o "$out/test_iso"
"$out/test_iso"
}

gate_sec_s7_guestdll() {
# --- 7. guest DLL loading: the DLLs a game ships with it ---
cat > "$out/guestdll.def" <<'DEOF'
LIBRARY guestdll
EXPORTS
    dll_add
DEOF
rm -f "$out/guestdll.lib"
"$LLD_LINK" /lib /def:"$out/guestdll.def" /out:"$out/guestdll.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_dll.c -o "$out/guest_dll.obj"
"$LLD_LINK" "$out/guest_dll.obj" "$out/tiramisu_host.lib" \
  /NODEFAULTLIB /ENTRY:dll_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1B00000 /DEF:"$out/guestdll.def" \
  /implib:"$out/guestdll.dll.lib" /OUT:"$out/guestdll.dll"
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_libload.c -o "$out/guest_libload.obj"
"$LLD_LINK" "$out/guest_libload.obj" "$out/guestdll.lib" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:libload_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_libload.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_libload.cpp "$out/libtrt.a" \
  -o "$out/test_libload"
"$out/test_libload" "$out/guest_libload.exe" "$out"
split_dir="$out/test_libload_split"
mkdir -p "$split_dir/bin" "$split_dir/sub"
cp "$out/guest_libload.exe" "$split_dir/bin/"
cp "$out/guestdll.dll" "$split_dir/"
cp "$out/guestdll.dll" "$split_dir/sub/nested.dll"
cp "$out/guestdll.dll" "$split_dir/sub/guestdll.dll"
"$out/test_libload" "$split_dir/bin/guest_libload.exe" "$split_dir/bin" "$split_dir" \
  "$split_dir/sub/nested.dll"
clang++ -std=c++20 -O2 -Wall -no-pie tests/test_formatmessage_alloc.cpp "$out/libtrt.a" \
  -lpthread -o "$out/test_formatmessage_alloc"
"$out/test_formatmessage_alloc"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_modulepath_mount.cpp "$out/libtrt.a" -lpthread -o "$out/test_modulepath_mount"
"$out/test_modulepath_mount"
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz.c -o "$out/wx_miniz.o"
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz_tdef.c -o "$out/wx_miniz_tdef.o"
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz_tinfl.c -o "$out/wx_miniz_tinfl.o"
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz_zip.c -o "$out/wx_miniz_zip.o"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_mod_overlay.cpp src/host/mod_manager.cpp src/host/mod_manager_vfs.cpp \
  "$out/wx_miniz.o" "$out/wx_miniz_tdef.o" "$out/wx_miniz_tinfl.o" "$out/wx_miniz_zip.o" \
  "$out/libtrt.a" -lpthread -o "$out/test_mod_overlay"
"$out/test_mod_overlay"
bash tests/test_cycle_loader.sh
}

gate_sec_s8_gfx() {
# --- 8. the graphics bridge: the guest's D3D11 calls must reach the host's GPU ---
SDK="$HOME/.cache/uwp-crossbuild/xwin/sdk/include"
XCRT="$HOME/.cache/uwp-crossbuild/xwin/crt/include"
if [[ -d "$SDK/um" && -d "$XCRT" ]]; then
cat > "$out/d3d11.def" <<'DEOF'
LIBRARY d3d11
EXPORTS
    D3D11CreateDevice
DEOF
cat > "$out/dxgi.def" <<'DEOF'
LIBRARY dxgi
EXPORTS
    CreateDXGIFactory1
    CreateDXGIFactory2
    ?CreateDXGIFactory2@@YAJAEBU_GUID@@PEAPEAX@Z
DEOF
rm -f "$out/d3d11.lib" "$out/dxgi_gfx.lib"
"$LLD_LINK" /lib /def:"$out/d3d11.def" /out:"$out/d3d11.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:"$out/dxgi.def" /out:"$out/dxgi_gfx.lib" /machine:x64 /noentry
"$CLANG" -x c++ --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -fno-exceptions -fno-rtti \
  -I"$SDK/um" -I"$SDK/shared" -I"$SDK/ucrt" -I"$XCRT" \
  -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS \
  -c src/guest/guest_d3d.c -o "$out/guest_d3d.obj"
"$LLD_LINK" "$out/guest_d3d.obj" "$out/d3d11.lib" "$out/dxgi_gfx.lib" \
  /NODEFAULTLIB /ENTRY:d3d_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_d3d.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3d.cpp "$out/libtrt.a" \
  -o "$out/test_d3d"
LP_NUM_THREADS="${LP_NUM_THREADS:-1}" "$out/test_d3d" "$out/guest_d3d.exe"
else
  echo "SKIP graphics bridge suite: no Windows SDK at $SDK"
fi
}

gate_sec_s9_registry() {
# --- 9. the registry: UWP has none, games expect one ---
cat > "$out/advapi32.def" <<'DEOF'
LIBRARY advapi32
EXPORTS
    RegOpenKeyExW
    RegCreateKeyExW
    RegQueryValueExW
    RegSetValueExW
    RegCloseKey
    RegEnumKeyExW
    RegCreateKeyExA
    RegCreateKeyA
    RegEnumKeyExA
    RegQueryInfoKeyA
    RegEnumValueA
    RegSetValueA
    RegGetValueA
    RegGetValueW
    RegCreateKeyTransactedA
    OpenProcessToken
    GetTokenInformation
    ConvertStringSecurityDescriptorToSecurityDescriptorW
    InitializeSecurityDescriptor
    SetSecurityDescriptorSacl
    SetSecurityDescriptorOwner
    SetSecurityDescriptorGroup
    GetSecurityDescriptorDacl
    GetSecurityDescriptorSacl
    GetSecurityDescriptorOwner
    GetSecurityDescriptorGroup
    GetSecurityDescriptorLength
    GetSecurityDescriptorControl
    SetSecurityDescriptorControl
    IsValidSecurityDescriptor
    MakeSelfRelativeSD
    InitializeAcl
    GetAclInformation
    SetAclInformation
    GetAce
    AddAccessAllowedAce
    AddAccessDeniedAce
    AddAccessAllowedAceEx
    AddAccessDeniedAceEx
    AddAuditAccessAce
    AddAuditAccessAceEx
    DeleteAce
    FindFirstFreeAce
    SetEntriesInAclA
    GetEffectiveRightsFromAclA
    CreateWellKnownSid
    InitializeSid
    GetSidIdentifierAuthority
    ConvertSidToStringSidA
    ConvertStringSidToSidW
    ConvertStringSidToSidA
    ConvertStringSecurityDescriptorToSecurityDescriptorA
    ConvertSecurityDescriptorToStringSecurityDescriptorW
    ConvertSecurityDescriptorToStringSecurityDescriptorA
    AccessCheck
    GetSecurityInfo
    SetSecurityInfo
    MapGenericMask
    GetFileSecurityW
    SetFileSecurityW
    BuildTrusteeWithNameW
    BuildTrusteeWithNameA
    BuildTrusteeWithSidA
    BuildExplicitAccessWithNameW
    BuildExplicitAccessWithNameA
    BuildSecurityDescriptorW
    BuildSecurityDescriptorA
    SetThreadToken
    DuplicateTokenEx
    SetTokenInformation
    CreateProcessAsUserW
    CreateRestrictedToken
    CreateProcessWithTokenW
    RegSetKeySecurity
    InitiateSystemShutdownExW
    RegDisablePredefinedCache
    CredReadW
    CredReadA
    CredWriteW
    CredWriteA
    CredDeleteW
    CredDeleteA
    CredFree
    CredEnumerateW
    CredEnumerateA
    OpenSCManagerW
    OpenSCManagerA
    OpenServiceW
    OpenServiceA
    CreateServiceW
    CreateServiceA
    CloseServiceHandle
    DeleteService
    StartServiceW
    StartServiceA
    ControlService
    QueryServiceStatus
    QueryServiceStatusEx
    QueryServiceConfigW
    QueryServiceConfigA
    EnumServicesStatusExW
    EnumServicesStatusExA
    StartServiceCtrlDispatcherW
    StartServiceCtrlDispatcherA
    SetServiceStatus
    RegisterServiceCtrlHandlerW
    RegisterServiceCtrlHandlerA
    RegisterServiceCtrlHandlerExW
    RegisterServiceCtrlHandlerExA
    NotifyServiceStatusChangeW
    NotifyServiceStatusChangeA
    ConvertSidToStringSidW
    RegQueryValueExA
    AllocateAndInitializeSid
    SetEntriesInAclW
    SetSecurityDescriptorDacl
DEOF
rm -f "$out/advapi32_reg.lib"
"$LLD_LINK" /lib /def:"$out/advapi32.def" /out:"$out/advapi32_reg.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_reg.c -o "$out/guest_reg.obj"
"$LLD_LINK" "$out/guest_reg.obj" "$out/advapi32_reg.lib" \
  /NODEFAULTLIB /ENTRY:reg_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_reg.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_reg.cpp "$out/libtrt.a" \
  -o "$out/test_reg"
DRIEC="$out/drive_c_reg"; rm -rf "$DRIEC"; mkdir -p "$DRIEC"
"$out/test_reg" "$out/guest_reg.exe" "$DRIEC"
}

gate_sec_s10_engine() {
# --- 10. the engine-API batch: mapping, threads, system info, lifecycle ---
cat > "$out/engine.def" <<'DEOF'
LIBRARY kernel32
EXPORTS
    CreateFileMappingW
    MapViewOfFile
    UnmapViewOfFile
    CreateThread
    WaitForSingleObject
    CreateEventW
    SetEvent
    ResetEvent
    InitializeCriticalSection
    EnterCriticalSection
    LeaveCriticalSection
    GetVersionExW
    GetSystemInfo
    MultiByteToWideChar
    WideCharToMultiByte
    GetTempPathW
    GetTickCount64
    CreateProcessW
    GetStdHandle
    SetStdHandle
    GetConsoleMode
    ReadConsoleW
    WriteConsoleW
    SetConsoleCtrlHandler
    SetLastError
    GetLastError
DEOF
cat > "$out/engine_u.def" <<'DEOF'
LIBRARY user32
EXPORTS
    PostQuitMessage
    SetFocus
    GetFocus
    GetClientRect
DEOF
rm -f "$out/engine.lib" "$out/engine_u.lib"
"$LLD_LINK" /lib /def:"$out/engine.def" /out:"$out/engine.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:"$out/engine_u.def" /out:"$out/engine_u.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_engine.c -o "$out/guest_engine.obj"
"$LLD_LINK" "$out/guest_engine.obj" "$out/engine.lib" "$out/engine_u.lib" \
  "$out/kernel32.lib" "$out/user32.lib" \
  /NODEFAULTLIB /ENTRY:engine_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_engine.exe"
}

gate_sec_s8b_seh() {
# --- 8b. STAGE 7: the SEH/unwind surface OrTMM's CRT startup edits ---
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -fasynchronous-unwind-tables \
  -c src/guest/guest_seh.c -o "$out/guest_seh.obj"
"$LLD_LINK" "$out/guest_seh.obj" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:guest_seh_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /OUT:"$out/guest_seh.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_engine.cpp "$out/libtrt.a" \
  -o "$out/test_engine"
DRIEC="$out/drive_c_engine"; rm -rf "$DRIEC"; mkdir -p "$DRIEC"
"$out/test_engine" "$out/guest_engine.exe" "$DRIEC" "$out/guest_seh.exe"
}

gate_sec_s8c_w1() {
# --- 8c. W1: exception dispatch through a real MSVC-shaped personality ------
# The guest carries compiler-generated .pdata + a C scope table and its own
# __C_specific_handler clone; the host must walk .pdata, call the personality,
# honour the HandlerAddress==1 constant-filter sentinel, and resume through
# RtlUnwindEx with the establishing frame's RSP and nonvolatiles restored.
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -fasynchronous-unwind-tables \
  -c src/guest/guest_eh.c -o "$out/guest_eh.obj"
# exports for the funclet-rethrow fixtures (linked into the image's export dir)
"$LLD_LINK" "$out/guest_eh.obj" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:guest_eh_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 \
  /EXPORT:guest_eh_main \
  /EXPORT:guest_eh_funclet_rethrow \
  /EXPORT:guest_eh_funclet_rethrow_escape \
  /OUT:"$out/guest_eh.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_guest_eh.cpp "$out/libtrt.a" \
  -o "$out/test_guest_eh"
"$out/test_guest_eh" "$out/guest_eh.exe"
}

gate_sec_s8b_wasapi() {
# --- 8b. WASAPI pacing + CV wake atomicity (Ultra Pool boot-wedge
#     regressions: 97%-CPU mix storm, lost SleepConditionVariableSRW wake) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_wasapi_pacing.cpp "$out/libtrt.a" \
  -o "$out/test_wasapi_pacing" -lpthread
"$out/test_wasapi_pacing"
}

gate_sec_s8c_unwind() {
# --- 8c. Unwinder safety (Go Next/UnityPlayer host-SIGSEGV regression:
#     corrupt/unmapped unwind metadata -> clean no-handler verdict, never
#     a host crash) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_unwind_safety.cpp "$out/libtrt.a" \
  -o "$out/test_unwind_safety" -lpthread
"$out/test_unwind_safety"
}

gate_sec_s9_dinput() {
# --- 9. DirectInput 8: factory -> device -> acquire -> poll -> state ---
cat > "$out/dinput.def" <<'DEOF'
LIBRARY dinput8
EXPORTS
    DirectInput8Create
    trt_di_feed_move
    trt_di_feed_button
    trt_di_feed_key
DEOF
rm -f "$out/dinput.lib"
"$LLD_LINK" /lib /def:"$out/dinput.def" /out:"$out/dinput.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_dinput.c -o "$out/guest_dinput.obj"
"$LLD_LINK" "$out/guest_dinput.obj" "$out/dinput.lib" \
  "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:dinput_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1B00000 /OUT:"$out/guest_dinput.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_dinput.cpp "$out/libtrt.a" \
  -o "$out/test_dinput"
"$out/test_dinput" "$out/guest_dinput.exe"
}

gate_sec_s10_xaudio() {
# --- 10. XAudio2: engine -> voices -> PCM submit -> queue state ---
cat > "$out/audio.def" <<'DEOF'
LIBRARY xaudio2_9
EXPORTS
    XAudio2Create
    trt_audio_note_submit
    trt_audio_note_start
DEOF
rm -f "$out/audio.lib"
"$LLD_LINK" /lib /def:"$out/audio.def" /out:"$out/audio.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_audio.c -o "$out/guest_audio.obj"
"$LLD_LINK" "$out/guest_audio.obj" "$out/audio.lib" \
  /NODEFAULTLIB /ENTRY:audio_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1C00000 /OUT:"$out/guest_audio.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_audio.cpp "$out/libtrt.a" \
  -o "$out/test_audio"
"$out/test_audio" "$out/guest_audio.exe"
}

gate_sec_s11_steam() {
# --- 11. Steamworks: the auth bridge (no DRM bypass, ever) ---
cat > "$out/steam.def" <<'DEOF'
LIBRARY steam_api64
EXPORTS
    SteamAPI_RestartAppIfNecessary
    SteamAPI_Init
    SteamAPI_Shutdown
    SteamAPI_IsSteamRunning
    SteamAPI_GetSteamID
    SteamAPI_SetRichPresence
    SteamAPI_RunCallbacks
DEOF
rm -f "$out/steam.lib"
"$LLD_LINK" /lib /def:"$out/steam.def" /out:"$out/steam.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_steam.c -o "$out/guest_steam.obj"
"$LLD_LINK" "$out/guest_steam.obj" "$out/steam.lib" \
  /NODEFAULTLIB /ENTRY:steam_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_steam.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_steam.cpp "$out/libtrt.a" \
  -o "$out/test_steam"
"$out/test_steam" "$out/guest_steam.exe"
}

gate_sec_s11b_steamacct() {
# --- 11b. Steam account/library modules: VDF parsing + OpenID validation ---
# No network: the transport is replaced by trt_steam_set_http_hook().
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_steam_auth.cpp "$out/libtrt.a" \
  -o "$out/test_steam_auth"
"$out/test_steam_auth"
}

gate_sec_s11c_steamfull() {
# --- 11c. Steamworks full surface: every interface in SDK 1.62 order --------
# Vtable slot order, Friends 017/018 version dispatch, honest 'not available'
# returns, Steam Input action sets, and CreateInterface for every version.
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_steamworks_full.cpp "$out/libtrt.a" \
  -o "$out/test_steamworks_full"
}

gate_sec_s11d_steamwave() {
# --- 11d. Wave 2 Steamworks + NVAPI hardening ------------------------------
# SteamUserStats011/012 layout, stats/achievement callback delivery, cloud
# quota/async/streamed writes, DLC + language queries, SetPersonaName, overlay
# and gamepad-text dismissal events, SteamInput001/002 layout, NVAPI answers.
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_steam_nvapi_w2.cpp "$out/libtrt.a" \
  -o "$out/test_steam_nvapi_w2"
"$out/test_steam_nvapi_w2"
"$out/test_steamworks_full"
}

gate_sec_s12_winmm() {
# --- 12. winmm timing: the clock games schedule their frames on -------------
rm -f "$out/winmm.lib"
"$LLD_LINK" /lib /def:src/guest/winmm.def /out:"$out/winmm.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_winmm.c -o "$out/guest_winmm.obj"
"$LLD_LINK" "$out/guest_winmm.obj" "$out/winmm.lib" \
  /NODEFAULTLIB /ENTRY:guest_winmm_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_winmm.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_winmm.cpp "$out/libtrt.a" \
  -o "$out/test_winmm"
"$out/test_winmm" "$out/guest_winmm.exe"
}

gate_sec_s13_d3d9() {
# --- 13. d3d9: the D3D9 -> D3D11 bridge (M5) --------------------------------
rm -f "$out/d3d9.lib"
"$LLD_LINK" /lib /def:src/guest/d3d9.def /out:"$out/d3d9.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3d9.c -o "$out/guest_d3d9.obj"
"$LLD_LINK" "$out/guest_d3d9.obj" "$out/d3d9.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3d9_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1B00000 /OUT:"$out/guest_d3d9.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3d9.cpp "$out/libtrt.a" \
  -o "$out/test_d3d9"
"$out/test_d3d9" "$out/guest_d3d9.exe"
}

gate_sec_s20_d3d8() {
# --- 20. d3d8: the D3D8 -> D3D11 bridge (M7) ---------------------------------
rm -f "$out/d3d8.lib"
"$LLD_LINK" /lib /def:src/guest/d3d8.def /out:"$out/d3d8.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3d8.c -o "$out/guest_d3d8.obj"
"$LLD_LINK" "$out/guest_d3d8.obj" "$out/d3d8.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3d8_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1D00000 /OUT:"$out/guest_d3d8.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3d8.cpp "$out/libtrt.a" \
  -o "$out/test_d3d8"
"$out/test_d3d8" "$out/guest_d3d8.exe"
}

gate_sec_s21_openal() {
# --- 21. openal: the OpenAL 1.1 -> console sink bridge (M7) ------------------
rm -f "$out/openal32.lib"
"$LLD_LINK" /lib /def:src/guest/openal32.def /out:"$out/openal32.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_openal.c -o "$out/guest_openal.obj"
"$LLD_LINK" "$out/guest_openal.obj" "$out/openal32.lib" \
  /NODEFAULTLIB /ENTRY:guest_openal_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1E00000 /OUT:"$out/guest_openal.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_openal.cpp "$out/libtrt.a" \
  -o "$out/test_openal"
"$out/test_openal" "$out/guest_openal.exe"
}

gate_sec_s22_ole() {
# --- 22. ole: minimal COM boot + OLEAUT (M7) ----------------------------------
rm -f "$out/ole32.lib" "$out/oleaut32.lib"
"$LLD_LINK" /lib /def:src/guest/ole32.def /out:"$out/ole32.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/oleaut32.def /out:"$out/oleaut32.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_ole.c -o "$out/guest_ole.obj"
"$LLD_LINK" "$out/guest_ole.obj" "$out/ole32.lib" "$out/oleaut32.lib" \
  /NODEFAULTLIB /ENTRY:guest_ole_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1F00000 /OUT:"$out/guest_ole.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_ole.cpp "$out/libtrt.a" \
  -o "$out/test_ole"
"$out/test_ole" "$out/guest_ole.exe"
}

gate_sec_s23_shell() {
# --- 23. shell: SHGetFolderPath / KnownFolderPath / IMalloc (M7) --------------
rm -f "$out/shell32.lib"
"$LLD_LINK" /lib /def:src/guest/shell32.def /out:"$out/shell32.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_shell.c -o "$out/guest_shell.obj"
"$LLD_LINK" "$out/guest_shell.obj" "$out/shell32.lib" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:guest_shell_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2000000 /OUT:"$out/guest_shell.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_shell.cpp "$out/libtrt.a" \
  -o "$out/test_shell"
"$out/test_shell" "$out/guest_shell.exe"
}

gate_sec_s24_shlwapi() {
# --- 24. shlwapi: Path* helpers (M7) ------------------------------------------
rm -f "$out/shlwapi.lib"
"$LLD_LINK" /lib /def:src/guest/shlwapi.def /out:"$out/shlwapi.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_shlwapi.c -o "$out/guest_shlwapi.obj"
"$LLD_LINK" "$out/guest_shlwapi.obj" "$out/shlwapi.lib" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:guest_shlwapi_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2100000 /OUT:"$out/guest_shlwapi.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_shlwapi.cpp "$out/libtrt.a" \
  -o "$out/test_shlwapi"
"$out/test_shlwapi" "$out/guest_shlwapi.exe"
}

gate_sec_s25_comctl() {
# --- 25. comctl: common-controls acceptance + ordinal #380 (OrTMM) ----------
rm -f "$out/comctl32.lib"
"$LLD_LINK" /lib /def:src/guest/comctl32.def /out:"$out/comctl32.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_comctl.c -o "$out/guest_comctl.obj"
"$LLD_LINK" "$out/guest_comctl.obj" "$out/comctl32.lib" "$out/user32.lib" \
  /NODEFAULTLIB /ENTRY:guest_comctl_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2200000 /OUT:"$out/guest_comctl.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_comctl.cpp "$out/libtrt.a" \
  -o "$out/test_comctl"
"$out/test_comctl" "$out/guest_comctl.exe"
}

gate_sec_s25b_propsys() {
# --- 25b. propsys: in-memory IPropertyStore + PropVariantTo* (Wine shell) ---
rm -f "$out/propsys.lib"
"$LLD_LINK" /lib /def:src/guest/propsys.def /out:"$out/propsys.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_propsys.c -o "$out/guest_propsys.obj"
"$LLD_LINK" "$out/guest_propsys.obj" "$out/propsys.lib" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:guest_propsys_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2300000 /OUT:"$out/guest_propsys.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_propsys.cpp "$out/libtrt.a" \
  -o "$out/test_propsys"
"$out/test_propsys" "$out/guest_propsys.exe"
}

gate_sec_s26_gdi() {
# --- 26. gdi: the GDI object/state lifecycle (fonts, DCs, stock objects) ----
rm -f "$out/gdi32.lib"
"$LLD_LINK" /lib /def:src/guest/gdi32.def /out:"$out/gdi32.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_gdi.c -o "$out/guest_gdi.obj"
"$LLD_LINK" "$out/guest_gdi.obj" "$out/gdi32.lib" "$out/user32.lib" \
  /NODEFAULTLIB /ENTRY:guest_gdi_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2300000 /OUT:"$out/guest_gdi.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_gdi.cpp "$out/libtrt.a" \
  -o "$out/test_gdi"
"$out/test_gdi" "$out/guest_gdi.exe"
}

gate_sec_s26b_desktop() {
# --- 26b. desktop-application paint path: window -> WM_PAINT -> GDI raster --
# A desktop-shaped guest (RegisterClassEx -> CreateWindowEx -> message pump)
# must receive the paint cycle, run its own WM_PAINT handler, and its
# PatBlt/TextOutA/Rectangle imports must leave real pixels on the window's
# surface. The test dumps the surface and counts them.
cat > "$out/desktop_u.def" <<'DEOF'
LIBRARY user32
EXPORTS
    RegisterClassExW
    CreateWindowExW
    ShowWindow
    GetMessageW
    TranslateMessage
    DispatchMessageW
    PostQuitMessage
    DefWindowProcW
    BeginPaint
    EndPaint
    ScrollWindowEx
    InvalidateRect
    GetUpdateRect
DEOF
cat > "$out/desktop_g.def" <<'DEOF'
LIBRARY gdi32
EXPORTS
    CreateFontIndirectW
    SelectObject
    PatBlt
    TextOutA
    Rectangle
    RoundRect
    SetTextColor
    SetBkColor
    SetBkMode
    CreateSolidBrush
    GetTextExtentPoint32A
    BeginPath
    EndPath
    FillPath
    SelectClipPath
    SelectClipRgn
DEOF
cat > "$out/desktop_gp.def" <<'DEOF'
LIBRARY gdiplus
EXPORTS
    GdiplusStartup
    GdipCreateFromHDC
    GdipCreateSolidFill
    GdipFillRectangleI
    GdipCreateBitmapFromScan0
    GdipDrawImageI
    GdipScaleTransform
    GdipResetTransform
DEOF
cat > "$out/desktop_msimg.def" <<'DEOF'
LIBRARY msimg32
EXPORTS
    AlphaBlend
    GradientFill
DEOF
rm -f "$out/desktop_u.lib" "$out/desktop_g.lib" "$out/desktop_gp.lib" \
      "$out/desktop_msimg.lib"
"$LLD_LINK" /lib /def:"$out/desktop_u.def" /out:"$out/desktop_u.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:"$out/desktop_g.def" /out:"$out/desktop_g.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:"$out/desktop_gp.def" /out:"$out/desktop_gp.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:"$out/desktop_msimg.def" /out:"$out/desktop_msimg.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c tests/guest_desktop.c -o "$out/guest_desktop.obj"
"$LLD_LINK" "$out/guest_desktop.obj" "$out/desktop_u.lib" "$out/desktop_g.lib" \
  "$out/desktop_gp.lib" "$out/desktop_msimg.lib" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:desktop_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2C00000 /OUT:"$out/guest_desktop.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_desktop_paint.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_desktop_paint"
"$out/test_desktop_paint" "$out/guest_desktop.exe"
}

gate_sec_s14_dsound() {
# --- 14. dsound: DirectSound -> console sink (M6 coverage) ------------------
rm -f "$out/dsound.lib"
"$LLD_LINK" /lib /def:src/guest/dsound.def /out:"$out/dsound.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_dsound.c -o "$out/guest_dsound.obj"
"$LLD_LINK" "$out/guest_dsound.obj" "$out/dsound.lib" \
  /NODEFAULTLIB /ENTRY:guest_dsound_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1C00000 /OUT:"$out/guest_dsound.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_dsound.cpp "$out/libtrt.a" \
  -o "$out/test_dsound"
"$out/test_dsound" "$out/guest_dsound.exe"
}

gate_sec_s15_ddraw() {
# --- 15. ddraw: DirectDraw -> backend present (M6 coverage) -----------------
rm -f "$out/ddraw.lib"
"$LLD_LINK" /lib /def:src/guest/ddraw.def /out:"$out/ddraw.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_ddraw.c -o "$out/guest_ddraw.obj"
"$LLD_LINK" "$out/guest_ddraw.obj" "$out/ddraw.lib" \
  /NODEFAULTLIB /ENTRY:guest_ddraw_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1D00000 /OUT:"$out/guest_ddraw.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_ddraw.cpp "$out/libtrt.a" \
  -o "$out/test_ddraw"
"$out/test_ddraw" "$out/guest_ddraw.exe"
}

gate_sec_s16_d3dx9() {
# --- 16. d3dx9: D3DX math + textures + sprite (M6 coverage) -----------------
rm -f "$out/d3dx9.lib"
"$LLD_LINK" /lib /def:src/guest/d3dx9.def /out:"$out/d3dx9.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3dx9.c -o "$out/guest_d3dx9.obj"
"$LLD_LINK" "$out/guest_d3dx9.obj" "$out/d3dx9.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3dx9_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1E00000 /OUT:"$out/guest_d3dx9.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx9.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx9"
"$out/test_d3dx9" "$out/guest_d3dx9.exe"
}

gate_sec_s16_d3dx8() {
# --- d3dx8: D3DX8 math + textures + sprite (shared d3dx9 subset + adapters) --
rm -f "$out/d3dx8.lib"
"$LLD_LINK" /lib /def:src/guest/d3dx8.def /out:"$out/d3dx8.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3dx8.c -o "$out/guest_d3dx8.obj"
"$LLD_LINK" "$out/guest_d3dx8.obj" "$out/d3dx8.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3dx8_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1F00000 /OUT:"$out/guest_d3dx8.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx8.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx8"
"$out/test_d3dx8" "$out/guest_d3dx8.exe"
}

gate_sec_s16a_d3dx9math() {
# --- 16a. d3dx9 full math port: Wine math.c through the IAT ------------------
rm -f "$out/d3dx9_full.lib"
"$LLD_LINK" /lib /def:src/guest/d3dx9_full.def /out:"$out/d3dx9_full.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3dx9_full.c -o "$out/guest_d3dx9_full.obj"
"$LLD_LINK" "$out/guest_d3dx9_full.obj" "$out/d3dx9_full.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3dx9_full_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1E10000 /OUT:"$out/guest_d3dx9_full.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx9_full.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx9_full"
"$out/test_d3dx9_full" "$out/guest_d3dx9_full.exe"
}

gate_sec_s16b_d3dx9io() {
# --- 16b. d3dx9 IO port: shader queries + image info + checks + fill --------
rm -f "$out/d3dx9_io.lib"
"$LLD_LINK" /lib /def:src/guest/d3dx9_io.def /out:"$out/d3dx9_io.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3dx9_io.c -o "$out/guest_d3dx9_io.obj"
"$LLD_LINK" "$out/guest_d3dx9_io.obj" "$out/d3dx9_io.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3dx9_io_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1E20000 /OUT:"$out/guest_d3dx9_io.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx9_io.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx9_io"
"$out/test_d3dx9_io" "$out/guest_d3dx9_io.exe"
}

gate_sec_s16c_d3dx9mesh() {
# --- 16c. d3dx9 mesh: remaining-93 batch ---------------------------------
rm -f "$out/d3dx9_mesh.lib"
"$LLD_LINK" /lib /def:src/guest/d3dx9_mesh.def /out:"$out/d3dx9_mesh.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3dx9_mesh.c -o "$out/guest_d3dx9_mesh.obj"
"$LLD_LINK" "$out/guest_d3dx9_mesh.obj" "$out/d3dx9_mesh.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3dx9_mesh_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1E30000 /OUT:"$out/guest_d3dx9_mesh.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx9_mesh.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx9_mesh"
"$out/test_d3dx9_mesh" "$out/guest_d3dx9_mesh.exe"
}

gate_sec_s16d_d3dx9effect() {
# --- 16d. d3dx9 effect: remaining-93 batch ---------------------------------
rm -f "$out/d3dx9_effect.lib"
"$LLD_LINK" /lib /def:src/guest/d3dx9_effect.def /out:"$out/d3dx9_effect.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3dx9_effect.c -o "$out/guest_d3dx9_effect.obj"
"$LLD_LINK" "$out/guest_d3dx9_effect.obj" "$out/d3dx9_effect.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3dx9_effect_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1E40000 /OUT:"$out/guest_d3dx9_effect.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx9_effect.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx9_effect"
"$out/test_d3dx9_effect" "$out/guest_d3dx9_effect.exe"
}

gate_sec_s16e_d3dx9font() {
# --- 16e. d3dx9 font: remaining-93 batch ---------------------------------
rm -f "$out/d3dx9_font.lib"
"$LLD_LINK" /lib /def:src/guest/d3dx9_font.def /out:"$out/d3dx9_font.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3dx9_font.c -o "$out/guest_d3dx9_font.obj"
"$LLD_LINK" "$out/guest_d3dx9_font.obj" "$out/d3dx9_font.lib" "$out/d3d9.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3dx9_font_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1E50000 /OUT:"$out/guest_d3dx9_font.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx9_font.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx9_font"
"$out/test_d3dx9_font" "$out/guest_d3dx9_font.exe"
}

gate_sec_s16f_d3dx9surface() {
# --- 16f. d3dx9 surface: remaining-93 batch ---------------------------------
rm -f "$out/d3dx9_surface.lib"
"$LLD_LINK" /lib /def:src/guest/d3dx9_surface.def /out:"$out/d3dx9_surface.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_d3dx9_surface.c -o "$out/guest_d3dx9_surface.obj"
"$LLD_LINK" "$out/guest_d3dx9_surface.obj" "$out/d3dx9_surface.lib" "$out/d3d9.lib" \
  /NODEFAULTLIB /ENTRY:guest_d3dx9_surface_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1E60000 /OUT:"$out/guest_d3dx9_surface.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx9_surface.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx9_surface"
"$out/test_d3dx9_surface" "$out/guest_d3dx9_surface.exe"
}

gate_sec_s17_mmedia() {
# --- 17. mmedia: msacm32/msvfw32/winspool probes (M6 coverage) --------------
rm -f "$out/msacm.lib" "$out/msvfw.lib" "$out/winspool.lib"
"$LLD_LINK" /lib /def:src/guest/msacm.def /out:"$out/msacm.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/msvfw.def /out:"$out/msvfw.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/winspool.def /out:"$out/winspool.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_mmedia.c -o "$out/guest_mmedia.obj"
"$LLD_LINK" "$out/guest_mmedia.obj" "$out/msacm.lib" "$out/msvfw.lib" "$out/winspool.lib" \
  /NODEFAULTLIB /ENTRY:guest_mmedia_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1F00000 /OUT:"$out/guest_mmedia.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_mmedia.cpp "$out/libtrt.a" \
  -o "$out/test_mmedia"
"$out/test_mmedia" "$out/guest_mmedia.exe"
}

gate_sec_s18_img() {
# --- 18. img: PNG + DDS parsers (M7) -----------------------------------------
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_img.cpp "$out/libtrt.a" \
  -o "$out/test_img"
"$out/test_img"
}

gate_sec_s19_d3dx() {
# --- 19. d3dx: D3DX10/11 texture/info bridge (M7) -----------------------------
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3dx.cpp "$out/libtrt.a" \
  -o "$out/test_d3dx"
"$out/test_d3dx"
}

gate_sec_s27_stage5() {
# --- 27. STAGE 5 boot-determinism bridges ------------------------------------
rm -f "$out/wininet.lib" "$out/psapi.lib" "$out/iphlpapi.lib" \
      "$out/imm32.lib" "$out/crypt32.lib" "$out/dbghelp.lib" "$out/bcrypt.lib"
"$LLD_LINK" /lib /def:src/guest/wininet.def /out:"$out/wininet.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/psapi.def /out:"$out/psapi.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/iphlpapi.def /out:"$out/iphlpapi.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/imm32.def /out:"$out/imm32.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/crypt32.def /out:"$out/crypt32.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/bcrypt.def /out:"$out/bcrypt.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/dbghelp.def /out:"$out/dbghelp.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_wininet.c -o "$out/guest_wininet.obj"
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_psapi.c -o "$out/guest_psapi.obj"
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_iphlpapi.c -o "$out/guest_iphlpapi.obj"
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_imm32.c -o "$out/guest_imm32.obj"
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_crypt32.c -o "$out/guest_crypt32.obj"
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_dbghelp.c -o "$out/guest_dbghelp.obj"
"$LLD_LINK" "$out/guest_wininet.obj" "$out/wininet.lib" \
  /NODEFAULTLIB /ENTRY:guest_wininet_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2400000 /OUT:"$out/guest_wininet.exe"
"$LLD_LINK" "$out/guest_psapi.obj" "$out/psapi.lib" \
  /NODEFAULTLIB /ENTRY:guest_psapi_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2500000 /OUT:"$out/guest_psapi.exe"
"$LLD_LINK" "$out/guest_iphlpapi.obj" "$out/iphlpapi.lib" \
  /NODEFAULTLIB /ENTRY:guest_iphlpapi_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2600000 /OUT:"$out/guest_iphlpapi.exe"
"$LLD_LINK" "$out/guest_imm32.obj" "$out/imm32.lib" \
  /NODEFAULTLIB /ENTRY:guest_imm32_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2700000 /OUT:"$out/guest_imm32.exe"
"$LLD_LINK" "$out/guest_crypt32.obj" "$out/crypt32.lib" "$out/bcrypt.lib" \
  /NODEFAULTLIB /ENTRY:guest_crypt32_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2800000 /OUT:"$out/guest_crypt32.exe"
"$LLD_LINK" "$out/guest_dbghelp.obj" "$out/dbghelp.lib" \
  /NODEFAULTLIB /ENTRY:guest_dbghelp_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2900000 /OUT:"$out/guest_dbghelp.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_stage5.cpp "$out/libtrt.a" \
  -o "$out/test_stage5"
S5DIR="$out/stage5-gamedir"; rm -rf "$S5DIR"; mkdir -p "$S5DIR"
"$out/test_stage5" "$out/guest_wininet.exe" 0x3fff
"$out/test_stage5" "$out/guest_psapi.exe" 0x017
"$out/test_stage5" "$out/guest_iphlpapi.exe" 0x03f
"$out/test_stage5" "$out/guest_imm32.exe" 0x03f
"$out/test_stage5" "$out/guest_crypt32.exe" 0xFFFF
"$out/test_stage5" "$out/guest_dbghelp.exe" 0x00f "$S5DIR"
}

gate_sec_s28_consolepack() {
# --- 28. Console-pack bridge suite (OpenGL32, HID+SetupAPI, XInput, WASAPI, WinRT) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_console_pack.cpp "$out/libtrt.a" \
  -o "$out/test_console_pack"
"$out/test_console_pack"
}

gate_sec_s29_wave1() {
# --- 29. Wave 1 suite (streaming mmap, dynamic tables, VEH, async IO) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_wave1.cpp "$out/libtrt.a" \
  -o "$out/test_wave1"
"$out/test_wave1"
}

gate_sec_s30_wave2() {
# --- 30. Wave 2 suite (D3D12 / DXGI 1.6; extended with MojoShader/d3d8to9/gl4es/MF) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_wave2.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_wave2"
"$out/test_wave2"
}

gate_sec_s31_opengl() {
# --- 31. OpenGL 1.x-4.3 + WGL + GLSL->HLSL translation suite ---
rm -f "$out/opengl32.lib" "$out/gdi32_gl.lib"
"$LLD_LINK" /lib /def:src/guest/opengl32.def /out:"$out/opengl32.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/gdi32.def /out:"$out/gdi32_gl.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_opengl.c -o "$out/guest_opengl.obj"
"$LLD_LINK" "$out/guest_opengl.obj" "$out/opengl32.lib" "$out/gdi32_gl.lib" \
  /NODEFAULTLIB /ENTRY:guest_opengl_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2A00000 /OUT:"$out/guest_opengl.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_opengl.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_opengl"
"$out/test_opengl" "$out/guest_opengl.exe"
}

gate_sec_s32_vulkan() {
# --- 32. Vulkan 1.0-1.3 + WSI + SPIR-V->HLSL translation suite ---
rm -f "$out/vulkan-1.lib"
"$LLD_LINK" /lib /def:src/guest/vulkan1.def /out:"$out/vulkan-1.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_vulkan.c -o "$out/guest_vulkan.obj"
"$LLD_LINK" "$out/guest_vulkan.obj" "$out/vulkan-1.lib" \
  /NODEFAULTLIB /ENTRY:guest_vulkan_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2B00000 /OUT:"$out/guest_vulkan.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_vulkan.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_vulkan"
"$out/test_vulkan" "$out/guest_vulkan.exe"
}

gate_sec_s33_webxfer() {
# --- 33. WebXfer LAN dashboard & streaming folder/zip upload suite ---
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz.c -o "$out/wx33_miniz.o"
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz_tdef.c -o "$out/wx33_miniz_tdef.o"
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz_tinfl.c -o "$out/wx33_miniz_tinfl.o"
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz_zip.c -o "$out/wx33_miniz_zip.o"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_webxfer.cpp src/host/webxfer.cpp src/host/launch_verdict.cpp \
  src/host/launch_failure.cpp \
  src/host/settings.cpp src/host/mod_manager.cpp \
  src/host/update_check.cpp \
  "$out/wx33_miniz.o" "$out/wx33_miniz_tdef.o" "$out/wx33_miniz_tinfl.o" "$out/wx33_miniz_zip.o" \
  -lpthread -o "$out/test_webxfer"
"$out/test_webxfer"
}

gate_sec_s34_settings() {
# --- 34. Host settings: persist, clamp, bridge hooks ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_settings.cpp src/host/settings.cpp \
  -o "$out/test_settings"
"$out/test_settings"
}

gate_sec_s34b_settingslink() {
# --- 34b. Settings linkage: the bridges' weak extern "C" hooks must resolve
#          to settings.cpp and forward the stored values (they used to stay
#          null because the getters were namespace-scoped) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_settings_linkage.cpp src/host/settings.cpp \
  -o "$out/test_settings_linkage"
"$out/test_settings_linkage"
}

gate_sec_s34c_overlay() {
# --- 34c. In-game overlay state machine (header-only): open gating, nav,
#          page flow, actions, guest-exit auto-close ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_overlay.cpp \
  -o "$out/test_overlay"

clang++ -std=c++20 -O2 -Wall -Werror -no-pie -Isrc/host \
  tests/test_ui_controller.cpp \
  -o "$out/test_ui_controller"
"$out/test_ui_controller"
"$out/test_overlay"
}

gate_sec_s34d_updatecheck() {
# --- 34d. Update check: version parse/compare, release-feed extraction,
#          show decision, release-notes markdown strip ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_update_check.cpp src/host/update_check.cpp \
  -o "$out/test_update_check"
"$out/test_update_check"

# Dashboard appearance drafts, presets, accessibility, and effect controls.
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_dashboard_motion.cpp -o "$out/test_dashboard_motion"
"$out/test_dashboard_motion"
}

gate_sec_s35_res() {
# --- 35. PE resource directory: .rsrc walk + FindResource/LoadResource/
#         LockResource/SizeofResource/LoadStringW/EnumResourceNamesW ---
bash tools/build_guest_res.sh
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_res.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_res"
"$out/test_res" "$out/guest_res.exe"
}

gate_sec_s36_triangle() {
# --- 36. D3D12 TRIANGLE GATE: full render path through a real guest PE ---
# (device -> queue -> alloc -> list -> rootsig -> pso -> resource -> draw ->
#  close -> ExecuteCommandLists -> fence -> swapchain -> Present; the fixture
#  that caught the CreateSwapChainForCoreWindow ABI bug on its first run)
rm -f "$out/d3d12.lib" "$out/dxgi.lib"
"$LLD_LINK" /lib /def:src/guest/d3d12.def /out:"$out/d3d12.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/dxgi.def /out:"$out/dxgi.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_triangle.c -o "$out/guest_triangle.obj"
"$LLD_LINK" "$out/guest_triangle.obj" "$out/kernel32.lib" "$out/d3d12.lib" \
  "$out/dxgi.lib" \
  /NODEFAULTLIB /ENTRY:triangle_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_triangle.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3d12_triangle.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_d3d12_triangle"
"$out/test_d3d12_triangle" "$out/guest_triangle.exe"
}

gate_sec_s37_ntdll() {
# --- 37. ntdll native surface: NtCreateFile/NtReadFile onto VFS, NtCreateEvent/
#         NtWaitForSingleObject/NtSignalAndWaitForSingleObject, RaiseFailFast ---
rm -f "$out/ntdll.lib"
"$LLD_LINK" /lib /def:src/guest/ntdll.def /out:"$out/ntdll.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_ntdll.c -o "$out/guest_ntdll.obj"
"$LLD_LINK" "$out/guest_ntdll.obj" "$out/ntdll.lib" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:guest_ntdll_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x2100000 /OUT:"$out/guest_ntdll.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_ntdll.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_ntdll"
"$out/test_ntdll" "$out/guest_ntdll.exe"
}

gate_sec_s38_kernel32b() {
# --- 38. kernel32 gap: job objects, console, Toolhelp Module32, mitigation,
#         stack guarantee + nvapi/nvml/atiadl honest stubs ---
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c tests/guest_kernel32b.c -o "$out/guest_kernel32b.obj"
"$LLD_LINK" "$out/guest_kernel32b.obj" "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:guest_k32b_main /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1A00000 /OUT:"$out/guest_kernel32b.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_kernel32b.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_kernel32b"
"$out/test_kernel32b" "$out/guest_kernel32b.exe"
}

gate_sec_s39_d3d12desc() {
# --- 39. D3D12 descriptor wave: device slots 17-24 (CBV/SRV/UAV/RTV/DSV/
#         Sampler/CopyDescriptors/CopyDescriptorsSimple), cmdlist binding
#         slots 28/31/32/37/38, copy slots 15/17, PSO legacy+stream (item 29),
#         WriteToSubresource/ReadFromSubresource (items 24/25/30) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3d12_desc.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_d3d12_desc"
"$out/test_d3d12_desc"
}

gate_sec_s40_memcrash() {
# --- 40. memory ceiling + MapViewOfFile LRU eviction (item 35) and
#         SetUnhandledExceptionFilter + fatal-path filter wiring (item 46) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_mem_crash.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_mem_crash"
"$out/test_mem_crash"
}

gate_sec_s41_membudget() {
# --- 41. 5 GB memory-budget governor: one ledger for VirtualAlloc commit,
#         heap and mapped views; over-budget refusals named (1455) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_membudget.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_membudget"
"$out/test_membudget"
}

gate_sec_s41a_esram() {
# --- 41a. 32 MB ESRAM acceleration & memory tiering for Xbox One / One S ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_esram.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_esram"
"$out/test_esram"
}

gate_sec_s41a2_profile() {
# --- 41a2. last-gen console profile + D3D11 feature-level clamp -----------
# One-family hardware is not reachable from this gate; the family table,
# budgets, ESRAM ledger and the levels swapchain_create() requests are.
clang++ -std=c++20 -O2 -Wall -no-pie -Isrc/host \
  tests/test_console_profile.cpp src/host/console_detect.cpp \
  src/host/settings.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_console_profile"
"$out/test_console_profile"
}

gate_sec_s41b_fileviews() {
# --- 41b. file-backed read-only views: MapViewOfFile over a real archive
#          maps the page cache (address space, NOT the 5 GB commit ledger) so
#          the SSD and RAM overlap; write/COW views, views past EOF and
#          TRT_MAP_MODE=copy keep the private-copy path ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_mem_mapfile.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_mem_mapfile"
"$out/test_mem_mapfile"
}

gate_sec_s42_asyncio() {
# --- 42. async file-I/O contract: overlapped read -> GQCS packet, the
#         FILE_SKIP_COMPLETION_PORT_ON_SUCCESS flag honored (no packet),
#         mode-flag validation, FIFO packet order ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_io_async.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_io_async"
"$out/test_io_async"
}

gate_sec_s43_fmod() {
# --- 43. FMOD bridge: lifecycle + wav decode via VFS + mixer submit + loop
#         feeder + compressed named-silent + handle discipline ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_fmod.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_fmod"
"$out/test_fmod"
}

gate_sec_s43a_fmodex() {
# --- 43a. FMOD Ex C++ mangled table + EventSystem (fmod_event64.dll):
#          registration/resolution (incl. no Ex names on fmodstudio.dll, no
#          duplicate System members), wrapper round-trips, EventSystem
#          lifecycle with named silent-placeholder limits ---
clang++ -std=c++20 -O2 -Wall -Wextra -Werror -no-pie \
  tests/test_fmod_cpp.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_fmod_cpp"
"$out/test_fmod_cpp"
clang++ -std=c++20 -O2 -Wall -Wextra -Werror -no-pie \
  tests/test_fmod_event.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_fmod_event"
"$out/test_fmod_event"
}

gate_sec_s43b_fmodstudio() {
# --- 43b. FMOD Studio engine: real bank parsing (RIFF/FEV + FSB5 Vorbis),
#          event graph, VCA/bus state, real PCM through the voice hook
#          (Path B step 4). SKIP when the game banks are absent. ---
MONO_CELESTE_BANKS="$HOME/celeste-xbox/Celeste/Content/FMOD/Desktop"
if [[ -f "$MONO_CELESTE_BANKS/sfx.bank" ]]; then
  clang++ -std=c++20 -O2 -Wall -no-pie \
    tests/test_fmod_studio.cpp "$out/libtrt.a" -lpthread \
    -o "$out/test_fmod_studio"
  "$out/test_fmod_studio"
else
  echo "SKIP fmod/studio: no game banks at $MONO_CELESTE_BANKS"
fi
}

gate_sec_s43c_fsb5() {
# --- 43c. FSB5 envelope: a corrupt bank header is refused BY NAME before any
#          allocation or read. This is the door the console heap corruption
#          came through (a bogus frame count went straight into reserve()), so
#          it is tested without a game or a console. ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_fsb5_sanity.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_fsb5_sanity"
"$out/test_fsb5_sanity"
}

gate_sec_s44_fuzz() {
# --- 44. loader fuzzer: malformed PEs must fail NAMED, never crash the host
#         (the launch path reads untrusted game files) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_fuzz_loader.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_fuzz_loader"
"$out/test_fuzz_loader"
}

gate_sec_s45_mono() {
# --- 45. Mono embedding: Celeste.exe boots to the title screen under the
#         embedded Mono runtime + FNA (Path B step 1), with the REAL FMOD
#         + Steamworks dllmaps (Path B step 4 — the old spike-parity stubs
#         are gone). The door test runs first: it dlopens both .so files
#         and proves the real bridges answer (markers, real bank event
#         counts, bridged Steam ID). SKIP when the game is absent (other
#         machines have no Celeste) or no Xvfb exists. ---
MONO_CELESTE_EXE="$HOME/celeste-xbox/Celeste/Celeste.exe"
if [[ "${SKIP_MONO_CELESTE:-}" == "1" ]]; then
  echo "SKIP mono/celeste: SKIP_MONO_CELESTE=1 (offline MojoShader glsl120 regression; console uses D3D11, unaffected)"
elif [[ -f "$MONO_CELESTE_EXE" ]]; then
  if command -v xvfb-run >/dev/null; then
    bash third_party/build-fna-stack.sh
    # Door test: flat door calls through dlopen (no Mono needed).
    clang++ -std=c++20 -O2 -Wall -no-pie \
      tests/test_mono_doors.cpp -ldl -lpthread \
      -o "$out/test_mono_doors"
    "$out/test_mono_doors" \
      "$here/third_party/mono-bridges/out/libfmod-real.so" \
      "$here/third_party/mono-bridges/out/libcsteamworks-real.so" \
      "$MONO_CELESTE_BANKS"
    # -rdynamic: libFNA3D.so (dlopen'd by Mono's dllmap) references
    # trt_trace (FNA3D_CreateDevice brackets); without it the symbol is
    # not in the binary's .dynsym, the lazy binding fails, and ld.so
    # terminates the process with exit code 127.
    clang++ -std=c++20 -O2 -Wall -no-pie -rdynamic \
      tests/test_mono_celeste.cpp "$out/libtrt.a" -ldl -lpthread \
      -o "$out/test_mono_celeste"
    # FNA's dllmap resolves FNA3D/FAudio by soname; the real bridges +
    # libmono are passed by absolute path and need no LD_LIBRARY_PATH.
    LD_LIBRARY_PATH="$here/third_party/fna3d/out:$here/third_party/faudio/out${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    xvfb-run -a "$out/test_mono_celeste" "$MONO_CELESTE_EXE" \
      "$here/third_party/fna/out" \
      "$here/third_party/mono-bridges/out/libfmod-real.so" \
      "$here/third_party/mono-bridges/out/libcsteamworks-real.so" \
      "$here/third_party/mono/usr/lib/libmono-2.0.so.1" 90
  else
    echo "SKIP mono/celeste: xvfb-run not found (no virtual display)"
  fi
else
  echo "SKIP mono/celeste: no game at $MONO_CELESTE_EXE"
fi
}

gate_sec_s46_fna() {
# --- 46. FNA platform backend: Tiramisu_FNAPlatform initializes headless
#         under embedded Mono and reports a fully populated function
#         table (Path B step 2). The probe needs no game files and no
#         display (headless by design); it runs twice, once per backend
#         selection path (trt_mono_config.fna_platform, then the raw
#         TIRAMISU_FNA_PLATFORM env var). SKIP when mcs or libmono is
#         missing. Section 45 above still proves the SDL2 path. ---
MONO_LIB="$here/third_party/mono/usr/lib/libmono-2.0.so.1"
if command -v mcs >/dev/null && [[ -f "$MONO_LIB" ]]; then
  bash third_party/build-fna-stack.sh
  mcs -out:"$out/probe_fna_platform.exe" \
    -r:"$here/third_party/fna/out/Microsoft.Xna.Framework.dll" \
    tests/probe_fna_platform.cs
  clang++ -std=c++20 -O2 -Wall -no-pie -rdynamic \
    tests/test_fna_platform.cpp "$out/libtrt.a" -ldl -lpthread \
    -o "$out/test_fna_platform"
  # FNA's dllmap resolves FNA3D/FAudio by soname for the log hook; the
  # probe itself never creates a graphics device.
  LD_LIBRARY_PATH="$here/third_party/fna3d/out:$here/third_party/faudio/out${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
  timeout 30 "$out/test_fna_platform" "$out/probe_fna_platform.exe" \
    "$here/third_party/fna/out" "$MONO_LIB" config
  LD_LIBRARY_PATH="$here/third_party/fna3d/out:$here/third_party/faudio/out${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
  timeout 30 "$out/test_fna_platform" "$out/probe_fna_platform.exe" \
    "$here/third_party/fna/out" "$MONO_LIB" env
else
  echo "SKIP fna/platform: mcs or libmono missing"
fi
}

gate_sec_s47_synthesizer() {
# --- 47. Autonomous Engine Synthesizer & Dynamic API Synthesizer:
#         introspection, engine scoring, profile generation, Steam AppID
#         auto-synthesis, adaptive thunk invocation, arity deduction ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_engine_synthesizer.cpp src/host/steam_install.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_engine_synthesizer"
"$out/test_engine_synthesizer"
}

gate_sec_s48_spirvcache() {
# --- 48. Persistent SPIR-V->HLSL cache: codec round-trip (every field the
#         pipeline builder reads), key sensitivity, corrupt-entry rejection,
#         and pruning that never drops the entry the caller is using ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_spirv_cache.cpp src/trt/spirv_cache.cpp \
  -o "$out/test_spirv_cache"
"$out/test_spirv_cache"
}

gate_sec_s49_crashreport() {
# --- 49. Crash report bundle: fault/registers/settings/census/log sections,
#         explicit empty sections, and a bounded report directory ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_crash_report.cpp src/host/crash_report.cpp \
  -o "$out/test_crash_report"
"$out/test_crash_report"
}

gate_sec_s49a_failcard() {
# --- 49a. Failed-launch card record: code -> plain words (127, 0xC0000005,
#          0xC0000094, host fault, unknown), and the on-disk record that lets
#          a launch which took the host down explain itself next boot ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_launch_failure.cpp src/host/launch_failure.cpp \
  -o "$out/test_launch_failure"
"$out/test_launch_failure"
}

gate_sec_s49a2_launchstages() {
# --- 49a2. Launch loader stage machine: the real launch stages advance in
#          order and never backwards, a failure freezes the bar at the failed
#          stage with the stopped line, a first frame completes and dismisses
#          it, and the loader's audio-trigger wiring fires exactly one cue
#          (launch / stage / error) per real transition ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_launch_stage.cpp src/host/launch_stage.cpp \
  -o "$out/test_launch_stage"
"$out/test_launch_stage"
}

gate_sec_s49aa_verdict() {
# --- 49aa. Pre-launch verdict badge: every blocker flag in plain words, the
#           first blocker shown, and the "preflight" verdict read back out of
#           <game_dir>/.tiramisu/profile.json exactly as launch writes it ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_launch_verdict.cpp src/host/launch_verdict.cpp \
  src/host/launch_verdict_scan.cpp src/host/launch_failure.cpp \
  "$out/libtrt.a" -lpthread \
  -o "$out/test_launch_verdict"
"$out/test_launch_verdict"
}

gate_sec_s49ab_tfxpolicy() {
# --- 49ab. TFX (Tiramisu Flux) policy: the toggle must actually decide the
#           pipeline -- off is legacy (PASS_NONE, no frame gen), on is a real
#           FSR 1 pass with real AMD constants, the FG gate, the adaptive
#           governor, and the pacer halving the display interval (30 -> 60) ---
clang++ -std=c++20 -O2 -Wall -no-pie -I src/trt \
  tests/test_tfx.cpp \
  -o "$out/test_tfx"
"$out/test_tfx"
}

gate_sec_s49ac_stream() {
# --- 49ac. Live stream, video only (issue #16 slice 1): the fMP4 writer's
#           boxes parse back (avcC carries the encoder's SPS/PPS, fragment 1's
#           first sample is a keyframe, tfdt increases, box sizes add up), the
#           stream settings are off by default and clamp in the ini, and the
#           recorder starts/stops/fails, drops a frame submitted while off and
#           cuts a slow client instead of blocking. The MF encoder and D3D
#           capture are Windows-only and are NOT faked here.
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_record.cpp src/host/record_fmp4.cpp src/host/record_core.cpp \
  src/host/settings.cpp -lpthread \
  -o "$out/test_record"
"$out/test_record"
}

gate_sec_s49ad_tfxkeys() {
# --- 49ad. TFX hotkeys (F6 / Shift+F6 / F7): the press-edge state machine
#           handle_host_cursor_key drives (120 ms debounce, auto-repeat, Shift
#           sampled at the press, the same answer with and without a guest),
#           plus the mode/frame-gen cycles and the settings.ini write the
#           toggle performs -- and the report when that write fails ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_tfx_hotkey.cpp src/host/settings.cpp \
  -o "$out/test_tfx_hotkey"
"$out/test_tfx_hotkey"
}

gate_sec_s49b_telemetry() {
# --- 49b. Anonymous telemetry: queue, JSON shape, caps, opt-out purge ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_telemetry.cpp src/host/telemetry.cpp src/host/crash_report.cpp \
  src/host/console_detect.cpp src/host/settings.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_telemetry"
"$out/test_telemetry"
}

gate_sec_s49c_teleclusters() {
# --- 49c. Parked telemetry clusters: detail-free faults, Mono 0xe0000001, code-1 exits ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_parked_clusters.cpp src/host/telemetry.cpp src/host/crash_report.cpp \
  src/host/console_detect.cpp src/host/settings.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_parked_clusters"
"$out/test_parked_clusters"
}

gate_sec_s50_abi() {
# --- 50. ABI conformance ratchet: every claimed BUILTIN symbol must answer the
#         x86 dispatcher's argument-count question. A symbol without an entry
#         is a silent stack corruption, not a missing feature. The gap set is
#         compared with tests/abi-gaps.baseline and may only shrink. ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_conformance.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_conformance"
"$out/test_conformance"
}

gate_sec_s51_waveout() {
# --- 51. waveOut is a REAL device: enumerable, readable caps, PCM-only open,
#         and write/prepare/position honour the WAVEHDR contract ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_waveout.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_waveout"
"$out/test_waveout"
}

gate_sec_s52_msacm() {
# --- 52. msacm32 decodes: hand-computed IMA/MS-ADPCM and u-law/A-law vectors,
#         PCM format conversion, and the ACMSTREAMHEADER prepare/convert/close
#         contract (it used to answer NOTPOSSIBLE for everything but PCM) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_acm.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_acm"
"$out/test_acm"
}

gate_sec_s53_wavein() {
# --- 53. waveIn is a REAL capture device: enumerable, readable caps, PCM-only
#         open, and addBuffer returns a completed WAVEHDR with recorded bytes
#         (it used to report zero devices, which disabled voice capture) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_wavein.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_wavein"
"$out/test_wavein"
}

gate_sec_s54_rootsig() {
# --- 54. D3D12 root-signature round trip: the serializers must carry the real
#         layout (parameters, descriptor ranges, static samplers, flags), the
#         deserializers must hand it back at 1.0 and 1.1, and
#         CreateRootSignature must be able to see it. They used to return S_OK
#         with an empty container and E_NOTIMPL respectively. ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_d3d12_rootsig.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_d3d12_rootsig"
"$out/test_d3d12_rootsig"
}

gate_sec_s55_mfsteam() {
# --- 55. Media Foundation objects and the Steam lifecycle are REAL, and the
#         classifier says so exactly where it is true: the attribute store,
#         buffer and sample return what was set on them, a registered Steam
#         callback really runs and really stops when unregistered, the call
#         result table holds and drops entries, and the surfaces that are still
#         empty (SteamMatchmaking/Networking/UserStats, MFShutdown, the source
#         reader, shell32 icon extraction) stay named-silent. ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_mf_steam_impl.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_mf_steam_impl"
"$out/test_mf_steam_impl"
}

gate_sec_s56_ordinals() {
# --- 56. The ordinal imports the corpus actually uses bind and are
#         classifiable, and the two mis-mapped oleaut32 ordinals behave:
#         ordinal 12 is VariantChangeType (it used to clear the destination
#         and never convert) and ordinal 15 is SafeArrayCreate (it used to
#         read three scalars where the caller passes one bounds pointer). ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_ordinal_binds.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_ordinal_binds"
"$out/test_ordinal_binds"
}

gate_sec_s57_timers() {
# --- 57. Multimedia timers are REAL: timeSetEvent runs a thread that fires the
#         guest callback (or sets the caller's event) at the requested interval,
#         TIME_ONESHOT fires once, TIME_PERIODIC repeats until timeKillEvent
#         joins it, and an unknown id answers TIMERR_NOCANDO. It used to return
#         0 ("no timer exists") for every request. ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_winmm_timer.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_winmm_timer"
"$out/test_winmm_timer"
}

gate_sec_s58_midi() {
# --- 58. WINMM MIDI virtual synthesizer is REAL: midiOutGetNumDevs reports 1
#         virtual synthesizer device, DevCapsW/A describe the device, and
#         open/close/shortMsg/longMsg/volume control all succeed with standard
#         WinMM semantics. ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_winmm_midi.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_winmm_midi"
"$out/test_winmm_midi"
}

gate_sec_s_actctx() {
# --- activation contexts + .lnk reader (mapped from DesktopMode_uwp, MIT) -----
clang++ -std=c++17 -O2 -Wall -no-pie -Isrc/trt tests/test_actctx.cpp \
  -o "$out/test_actctx"
"$out/test_actctx"
}

gate_sec_s_wineapiset() {
# --- Wine POSIX-to-MSIX API-set, WinRT/combase, actctx ntdll, sys_extras -----
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_wine_apiset_winrt.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_wine_apiset_winrt"
"$out/test_wine_apiset_winrt"
}

gate_sec_s_version() {
# --- version.dll bridge (GetFileVersionInfo*/VerQueryValue*; mapped from
#     DesktopMode_uwp VersionShims, MIT) --------------------------------------
clang++ -std=c++17 -O2 -Wall -no-pie -Isrc/trt tests/test_version.cpp \
  -o "$out/test_version"
"$out/test_version" corpus-local/botw-native/BotW-Native-Setup.exe
}

gate_sec_s59_middleware() {
# --- 59. Middleware bridges: Wwise, Bink, Miles, CriWare ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_middleware_bridges.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_middleware_bridges"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_bink_audit.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_bink_audit"
"$out/test_bink_audit"
"$out/test_middleware_bridges"
}

gate_sec_s60_mscoree() {
# --- 60. mscoree shim: managed exits are clean, _CorDllMain answers a
#         deterministic BOOL (attach FALSE, detach/thread TRUE — it used to
#         land on a void function, leaving the guest's return value
#         undefined) and _CorExeMain posts a clean quit. Links module_table
#         alone so it still runs when a bridge is in flight.
clang++ -std=c++17 -O2 -Wall -no-pie -Isrc/trt \
  tests/test_mscoree.cpp src/trt/module_table.cpp src/trt/apiset.cpp \
  -o "$out/test_mscoree"
"$out/test_mscoree"
}

gate_sec_s61_telefixes() {
# --- 61. Telemetry crash fixes (handles, PE32 CRT/SEH/x87/SSE2, game APIs) ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_telemetry_fixes.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_telemetry_fixes"
"$out/test_telemetry_fixes"
}

gate_sec_s62_fnapersist() {
# --- 62. FNA host-device handoff is persistent (Celeste present-path fix):
#         the D3D11 driver's TakeHostDevice must hand the host device/
#         swapchain out WITHOUT consuming the registration, so a game that
#         recreates its GraphicsDevice (ApplyChanges, device reset) lands
#         on the host swapchain every time instead of falling to the stock
#         path (garbage-HWND swapchain -> AV). The D3D11 driver is
#         Windows-only, so the guard parses the real driver source.
clang++ -std=c++20 -O2 -Wall -no-pie   tests/test_fna3d_host_persist.cpp   -o "$out/test_fna3d_host_persist"
"$out/test_fna3d_host_persist" third_party/fna3d-src/src/FNA3D_Driver_D3D11.c third_party/fna3d-src/include/FNA3D.h
}

gate_sec_s62a_fnapresents() {
# --- 62a. FNA presents count (Celeste present-path fix): the D3D11
#         driver's SwapBuffers must report a successful host-adopted
#         Present to the host telemetry counter, or FNA games present
#         frames the counter never sees (clean-run tracking stays blind).
#         The driver is Windows-only, so the guard parses the real source.
clang++ -std=c++20 -O2 -Wall -no-pie   tests/test_fna3d_present_count.cpp   -o "$out/test_fna3d_present_count"
"$out/test_fna3d_present_count" third_party/fna3d-src/src/FNA3D_Driver_D3D11.c third_party/fna3d-src/include/FNA3D.h
}

gate_sec_s63_devdrive() {
# --- 63. Dev Mode D: drive games storage (issue #21): the D: games root
#         is D:\DevelopmentFiles\TiramisuGames, pick_games_root prefers
#         it when the user wants it and the probe found it writable and
#         falls back to the LocalState games root otherwise, the probe is
#         false off Windows (it must never create a "D:..." directory on
#         Linux), and the dev_drive_games setting defaults on and
#         round-trips through settings.ini. The actual D: drive is
#         Windows-only and is NOT faked here.
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_dev_drive.cpp src/host/dev_drive.cpp src/host/settings.cpp \
  -o "$out/test_dev_drive"
"$out/test_dev_drive"
}

gate_sec_s64_wineaudio() {
# --- 64. Wine audio port: dsound / XAudio2 / WASAPI / winmm / msacm32 --------
#     The guest drives every surface the way a game does (positions,
#     volume/pan, lock wrap, 3D listener, enumerate callback, GetState decay,
#     voice callbacks, PlayBegin slice, freq ratio, X3DAudio Doppler,
#     24-bit WASAPI, clock QPC, stream/endpoint volume, waveOut float +
#     WOM_DONE, PlaySound SND_MEMORY, MCI waveaudio, ACM prepare/convert);
#     the host test also proves the PCM really reached the sink in the right
#     shape (slice byte count, 24-bit loudness, PlaySound bytes).
rm -f "$out/xaudio2_9.lib" "$out/x3daudio1_7.lib" "$out/winmm_wa.lib" \
  "$out/msacm32.lib" "$out/ole32_wa.lib"
"$LLD_LINK" /lib /def:src/guest/xaudio2_9.def /out:"$out/xaudio2_9.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/x3daudio1_7.def /out:"$out/x3daudio1_7.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/winmm.def /out:"$out/winmm_wa.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/msacm.def /out:"$out/msacm32.lib" /machine:x64 /noentry
"$LLD_LINK" /lib /def:src/guest/ole32.def /out:"$out/ole32_wa.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin \
  -c src/guest/guest_wine_audio.c -o "$out/guest_wine_audio.obj"
"$LLD_LINK" "$out/guest_wine_audio.obj" "$out/dsound.lib" "$out/xaudio2_9.lib" \
  "$out/x3daudio1_7.lib" "$out/winmm_wa.lib" "$out/msacm32.lib" "$out/ole32_wa.lib" \
  "$out/kernel32.lib" \
  /NODEFAULTLIB /ENTRY:wine_audio_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 \
  /DYNAMICBASE /BASE:0x1D00000 /OUT:"$out/guest_wine_audio.exe"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_wine_audio.cpp "$out/libtrt.a" \
  -o "$out/test_wine_audio" -lpthread
"$out/test_wine_audio" "$out/guest_wine_audio.exe"
}

gate_sec_s64_wineinput() {
# --- 64. Wine input port (dinput wave 2, hid, imm32, usp10, xinput):
#         buffered DirectInput data, properties, force feedback,
#         GetObjectInfo, FindDevice, EnumDevicesBySemantics, multi-pad;
#         HID keyboard/mouse/gamepad classes, HidP_* parsing, SetupDi
#         enumeration, CreateFileW HID path hook; real IMM context/IMCC
#         store with honest no-IME answers; real Uniscribe itemization
#         (Wine script ranges), compact bidi, UAX#14 breaks, 0x52 script
#         properties, missing exports; XInput state/caps/vibration.
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_dinput2.cpp "$out/libtrt.a" \
  -o "$out/test_dinput2"
"$out/test_dinput2"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_hid.cpp "$out/libtrt.a" \
  -o "$out/test_hid"
"$out/test_hid"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_imm32.cpp "$out/libtrt.a" \
  -o "$out/test_imm32"
"$out/test_imm32"
}

gate_sec_s_lane4_user32() {
# --- Lane 4: Wine user32/imm32 MSIX completion exports ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_wine_lane4_user32_imm32.cpp "$out/libtrt.a" \
  -o "$out/test_wine_lane4_user32_imm32"
"$out/test_wine_lane4_user32_imm32"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_usp10.cpp "$out/libtrt.a" \
  -o "$out/test_usp10"
"$out/test_usp10"
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_xinput.cpp "$out/libtrt.a" \
  -o "$out/test_xinput"
"$out/test_xinput"
}

gate_sec_s64_winecom() {
# --- 64. Wine COM/OLE port: VARIANT deep copy/clear (D-11/M-54), SafeArray
#         element sizes + deep copy/destroy/redim, PropVariant deep copy +
#         PropVariantTo* converters, CoInitializeEx apartment rules (M-53),
#         CoTaskMemSize (M-51), CoGetClassObject real IClassFactory (M-52),
#         real v4 GUIDs, the rpcrt4 UUID family, msvbvm60 BSTR lengths.
#         Functions resolve through the module tables, which also proves
#         registration; fake IUnknown/IRecordInfo vtables are ms_abi so
#         trt_call_guest delivers args correctly on Linux.
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_com.cpp "$out/libtrt.a" \
  -o "$out/test_com"
"$out/test_com"
}

gate_sec_s65_binkgap() {
# --- 65. Bink2 gap symbols (BinkGetFrameBuffersInfo, BinkGetRealtime) and
#         D3D12 bridge hardening regression suite. ---
clang++ -std=c++20 -O2 -Wall -no-pie   tests/test_bink_gap.cpp "$out/libtrt.a" -lpthread   -o "$out/test_bink_gap"
"$out/test_bink_gap"
clang++ -std=c++20 -O2 -Wall -no-pie   tests/test_d3d12_harden.cpp "$out/libtrt.a" -lpthread   -o "$out/test_d3d12_harden"
"$out/test_d3d12_harden"
}

gate_sec_s66_winenet() {
# --- 66. Wine networking POSIX-to-MSIX exports (ws2_32, iphlpapi, dnsapi,
#         winhttp, wininet, wldap32). ---
clang++ -std=c++20 -O2 -Wall -no-pie \
  tests/test_wine_networking.cpp "$out/libtrt.a" -lpthread \
  -o "$out/test_wine_networking"
"$out/test_wine_networking"
}

# =====================================================================
# Gate scheduler. Everything above is section definitions; this drives
# them. Runs with set +e in the main shell so exit codes can be captured
# and attributed; every section itself runs in a subshell with
# set -euo pipefail, exactly the failure semantics the serial script had
# (first failing command aborts the section with its exit code). Never
# call a section in a condition/|| context: bash suppresses set -e for
# the whole function body there.
# =====================================================================
GATE_FOUNDATION=(s0_precompile s1_hostlib s2_guestpe64 s5_launchpath)
GATE_EXCLUSIVE=(s8b_wasapi s12_winmm s57_timers s40_memcrash s41_membudget s6b_corpus s6c_corpus s45_mono s46_fna)
# Pool jobs, longest first (cost = compiler/linker invocations). A
# comma chain runs sequentially inside one job because a later section
# reads a file an earlier one writes:
#   s10_engine -> s8b_seh        guest_engine.exe
#   s11c_steamfull -> s11d       test_steamworks_full binary
#   s13_d3d9 -> s16e, s16f       d3d9.lib
#   s14_dsound -> s64_wineaudio  dsound.lib
# Every other pool section writes only files no other section writes or
# reads (verified by the section map in tools/GATE-PARALLEL.md).
GATE_POOL=(
  s27_stage5
  s3b_pe32
  s7_guestdll
  s13_d3d9,s16e_d3dx9font,s16f_d3dx9surface
  s14_dsound,s64_wineaudio
  s6_realload
  s10_engine,s8b_seh
  s26b_desktop
  s17_mmedia
  s8_gfx
  s22_ole
  s31_opengl
  s33_webxfer
  s36_triangle
  s9_registry
  s9_dinput
  s10_xaudio
  s11_steam
  s20_d3d8
  s21_openal
  s23_shell
  s24_shlwapi
  s25_comctl
  s25b_propsys
  s26_gdi
  s15_ddraw
  s16_d3dx9
  s16_d3dx8
  s16a_d3dx9math
  s16b_d3dx9io
  s16c_d3dx9mesh
  s16d_d3dx9effect
  s32_vulkan
  s37_ntdll
  s8c_w1
  s38_kernel32b
  s64_wineinput
  s_lane4_user32
  s3e_translator
  s11c_steamfull,s11d_steamwave
  s34c_overlay
  s34d_updatecheck
  s35_res
  s43a_fmodex
  s59_middleware
  s65_binkgap
  s3_loader
  s3f_universal
  s3d_uniprofile
  s3c_x86exec
  s4_input
  s4b_user32wine
  s6d_iso
  s8c_unwind
  s11b_steamacct
  s18_img
  s19_d3dx
  s28_consolepack
  s29_wave1
  s30_wave2
  s34_settings
  s34b_settingslink
  s39_d3d12desc
  s41a_esram
  s41a2_profile
  s41b_fileviews
  s42_asyncio
  s43_fmod
  s43b_fmodstudio
  s43c_fsb5
  s44_fuzz
  s47_synthesizer
  s48_spirvcache
  s49_crashreport
  s49a_failcard
  s49a2_launchstages
  s49aa_verdict
  s49ab_tfxpolicy
  s49ac_stream
  s49ad_tfxkeys
  s49b_telemetry
  s49c_teleclusters
  s50_abi
  s51_waveout
  s52_msacm
  s53_wavein
  s54_rootsig
  s55_mfsteam
  s56_ordinals
  s58_midi
  s_actctx
  s_wineapiset
  s_version
  s60_mscoree
  s61_telefixes
  s62_fnapersist
  s62a_fnapresents
  s63_devdrive
  s64_winecom
  s66_winenet
)
GATE_FILE_ORDER=(
  s0_precompile
  s1_hostlib
  s2_guestpe64
  s3_loader
  s3b_pe32
  s3e_translator
  s3f_universal
  s3d_uniprofile
  s3c_x86exec
  s4_input
  s4b_user32wine
  s5_launchpath
  s6_realload
  s6b_corpus
  s6c_corpus
  s6d_iso
  s7_guestdll
  s8_gfx
  s9_registry
  s10_engine
  s8b_seh
  s8c_w1
  s8b_wasapi
  s8c_unwind
  s9_dinput
  s10_xaudio
  s11_steam
  s11b_steamacct
  s11c_steamfull
  s11d_steamwave
  s12_winmm
  s13_d3d9
  s20_d3d8
  s21_openal
  s22_ole
  s23_shell
  s24_shlwapi
  s25_comctl
  s25b_propsys
  s26_gdi
  s26b_desktop
  s14_dsound
  s15_ddraw
  s16_d3dx9
  s16_d3dx8
  s16a_d3dx9math
  s16b_d3dx9io
  s16c_d3dx9mesh
  s16d_d3dx9effect
  s16e_d3dx9font
  s16f_d3dx9surface
  s17_mmedia
  s18_img
  s19_d3dx
  s27_stage5
  s28_consolepack
  s29_wave1
  s30_wave2
  s31_opengl
  s32_vulkan
  s33_webxfer
  s34_settings
  s34b_settingslink
  s34c_overlay
  s34d_updatecheck
  s35_res
  s36_triangle
  s37_ntdll
  s38_kernel32b
  s39_d3d12desc
  s40_memcrash
  s41_membudget
  s41a_esram
  s41a2_profile
  s41b_fileviews
  s42_asyncio
  s43_fmod
  s43a_fmodex
  s43b_fmodstudio
  s43c_fsb5
  s44_fuzz
  s45_mono
  s46_fna
  s47_synthesizer
  s48_spirvcache
  s49_crashreport
  s49a_failcard
  s49a2_launchstages
  s49aa_verdict
  s49ab_tfxpolicy
  s49ac_stream
  s49ad_tfxkeys
  s49b_telemetry
  s49c_teleclusters
  s50_abi
  s51_waveout
  s52_msacm
  s53_wavein
  s54_rootsig
  s55_mfsteam
  s56_ordinals
  s57_timers
  s58_midi
  s_actctx
  s_wineapiset
  s_version
  s59_middleware
  s60_mscoree
  s61_telefixes
  s62_fnapersist
  s62a_fnapresents
  s63_devdrive
  s64_wineaudio
  s64_wineinput
  s_lane4_user32
  s64_winecom
  s65_binkgap
  s66_winenet
)

gate_want() { # pool/exclusive selection via GATE_ONLY / GATE_SKIP
  local id="$1"
  if [[ -n "${GATE_ONLY:-}" ]]; then
    case ",$GATE_ONLY," in *",$id,"*) ;; *) return 1 ;; esac
  fi
  if [[ -n "${GATE_SKIP:-}" ]]; then
    case ",$GATE_SKIP," in *",$id,"*) return 1 ;; esac
  fi
  return 0
}

gate_want_foundation() { # foundation always runs unless explicitly skipped
  case ",${GATE_SKIP:-}," in *",$1,"*) return 1 ;; esac
  return 0
}

gate_run_one() {
  echo "== gate section $1"
  "gate_sec_$1"
}

gate_run_chain() { # comma-joined ids, sequential, first failure aborts
  local id
  local IFS=,
  for id in $1; do
    gate_run_one "$id"
  done
}

# Serial runner with direct stdout (foundation, exclusive, --serial).
gate_run_serial() {
  local id rc
  for id in "$@"; do
    ( set -euo pipefail; gate_run_one "$id" )
    rc=$?
    if ((rc != 0)); then
      echo "GATE FAIL section $id rc=$rc" >&2
      return $rc
    fi
  done
  return 0
}

GATE_RUNNING_PIDS=""
gate_kill_running() {
  local pid
  for pid in $GATE_RUNNING_PIDS; do
    kill -TERM -- "-$pid" 2>/dev/null
  done
}

# Parallel pool: fail-fast. On the first failing job, remaining jobs are
# killed (whole process groups, via set -m) and the failing log printed.
gate_pool() {
  local jobs="$1"; shift
  local -a queue=()
  local chain id keep any
  for chain in "$@"; do
    # A chain runs whole if any member is wanted: later members read
    # files earlier members write. GATE_SKIP still drops members.
    any=""
    local IFS=,
    for id in $chain; do gate_want "$id" && any=1; done
    unset IFS
    [[ -n "$any" ]] || continue
    keep=""
    local IFS=,
    for id in $chain; do
      case ",${GATE_SKIP:-}," in *",$id,"*) ;; *) keep="${keep:+$keep,}$id" ;; esac
    done
    unset IFS
    [[ -n "$keep" ]] && queue+=("$keep")
  done
  ((${#queue[@]} == 0)) && return 0
  mkdir -p "$out/gate-logs"
  echo "gate pool: ${#queue[@]} jobs, width $jobs, logs in $out/gate-logs/"
  local -A pid_chain=() pid_start=()
  local fail_rc=0 fail_chain="" done_count=0 total=${#queue[@]}
  set -m
  trap 'gate_kill_running; exit 130' INT
  trap 'gate_kill_running; exit 143' TERM
  while ((${#queue[@]} > 0 || ${#pid_chain[@]} > 0)); do
    while ((fail_rc == 0 && ${#queue[@]} > 0 && ${#pid_chain[@]} < jobs)); do
      chain="${queue[0]}"
      queue=("${queue[@]:1}")
      ( set -euo pipefail; gate_run_chain "$chain" ) \
        >"$out/gate-logs/${chain//,/_}.log" 2>&1 &
      pid_chain[$!]="$chain"
      pid_start[$!]=$(date +%s)
      GATE_RUNNING_PIDS="${!pid_chain[*]}"
    done
    local pid rc
    for pid in "${!pid_chain[@]}"; do
      kill -0 "$pid" 2>/dev/null && continue
      wait "$pid"
      rc=$?
      chain="${pid_chain[$pid]}"
      local secs=$(( $(date +%s) - pid_start[$pid] ))
      unset 'pid_chain[$pid]' 'pid_start[$pid]'
      GATE_RUNNING_PIDS="${!pid_chain[*]}"
      done_count=$((done_count + 1))
      if ((rc != 0 && fail_rc == 0)); then
        fail_rc=$rc
        fail_chain="$chain"
        echo "GATE FAIL job $chain rc=$rc after ${secs}s -- killing remaining jobs" >&2
        queue=()
        gate_kill_running
      elif ((rc == 0)); then
        echo "gate ok [$done_count/$total] $chain (${secs}s)"
        if [[ -n "${GATE_VERBOSE:-}" ]]; then
          cat "$out/gate-logs/${chain//,/_}.log"
        fi
      fi
    done
    ((${#pid_chain[@]} > 0)) && sleep 0.2
  done
  trap - INT TERM
  set +m
  if ((fail_rc != 0)); then
    echo "----- log: $fail_chain ($out/gate-logs/${fail_chain//,/_}.log) -----" >&2
    cat "$out/gate-logs/${fail_chain//,/_}.log" >&2
    echo "----- end log: $fail_chain -----" >&2
    return $fail_rc
  fi
  return 0
}

gate_main() {
  local t0 rc id
  t0=$(date +%s)
  local -a sel=()
  if [[ -n "$GATE_SERIAL" ]]; then
    echo "gate: serial mode, original section order (GATE_SERIAL)"
    for id in "${GATE_FILE_ORDER[@]}"; do
      if gate_want_foundation "$id" && { gate_want "$id" || [[ " ${GATE_FOUNDATION[*]} " == *" $id "* ]]; }; then
        sel+=("$id")
      fi
    done
    gate_run_serial "${sel[@]}"
    rc=$?
  else
    local jobs
    jobs="$(gate_jobs)"
    # Section 0's precompile fan-out follows the same load cap.
    export TRT_JOBS="${TRT_JOBS:-$jobs}"
    echo "gate: foundation serial -> pool width $jobs -> exclusive serial (GATE_SERIAL=1 for original order)"
    sel=()
    for id in "${GATE_FOUNDATION[@]}"; do
      gate_want_foundation "$id" && sel+=("$id")
    done
    gate_run_serial "${sel[@]}"
    rc=$?
    if ((rc == 0)); then
      gate_pool "$jobs" "${GATE_POOL[@]}"
      rc=$?
    fi
    if ((rc == 0)); then
      sel=()
      for id in "${GATE_EXCLUSIVE[@]}"; do
        gate_want "$id" && sel+=("$id")
      done
      if ((${#sel[@]} > 0)); then
        echo "gate exclusive serial: ${sel[*]}"
        gate_run_serial "${sel[@]}"
        rc=$?
      fi
    fi
  fi
  local wall=$(( $(date +%s) - t0 ))
  if ((rc == 0)); then
    if [[ -n "${GATE_ONLY:-}${GATE_SKIP:-}" ]]; then
      echo "gate: selected sections PASSED in ${wall}s (PARTIAL gate: GATE_ONLY/GATE_SKIP set, not a full green)"
    else
      echo "gate: ALL SECTIONS PASSED in ${wall}s"
    fi
  else
    echo "gate: FAILED rc=$rc after ${wall}s" >&2
  fi
  return $rc
}

set +e
gate_main
exit $?
