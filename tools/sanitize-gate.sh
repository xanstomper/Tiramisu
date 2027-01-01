#!/usr/bin/env bash
# tiramisu/tools/sanitize-gate.sh — the certainty layer.
#
# The console has 8 cores and a different libc; code that "works" on a
# 2-core desktop can race or UB its way into a crash there. This gate
# rebuilds the runtime under AddressSanitizer + UndefinedBehaviorSanitizer
# (recover=false: the first hit kills the run with a named report) and
# executes every guest-executing suite with EXACTLY the guest arguments the
# normal gate uses (mirrored from build-test.sh).
#
# Requires: tools/build-test.sh has run once (the guest PEs exist in tests/out).
#
# Exit 0 only if every suite is sanitizer-clean.
set -uo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"; cd "$here"
CLANG="${CLANG:-/usr/bin/clang-19}"
CLANGXX="${CLANGXX:-/usr/bin/clang++-19}"
out="${1:-out/sanitize}"
SANFLAGS="-fsanitize=address,undefined -fno-sanitize=function -fno-sanitize-recover=all -fno-omit-frame-pointer -g -O1"
objdir="$out/trt_objs_san"
rm -rf "$objdir"; mkdir -p "$objdir"

# ---- 1. the runtime, sanitized ----------------------------------------------
printf '%s\n' src/trt/*.cpp | xargs -P"${TRT_JOBS:-$(nproc)}" -I{} env \
  CLANGXX="$CLANGXX" OBJDIR="$objdir" SANFLAGS="$SANFLAGS" bash -c '
  f="$1"; base="$(basename "$f" .cpp)"
  "$CLANGXX" -std=c++20 $SANFLAGS -fno-pie \
    -Ithird_party/mono/usr/include/mono-2.0 -c "$f" -o "$OBJDIR/${base}.o" || exit 1
' _ {} || { echo "SANITIZE-GATE: runtime compile FAILED" >&2; exit 1; }
"$CLANG" -O1 -g $SANFLAGS -fno-pie -c src/host/vendor/miniz_tinfl.c -o "$objdir/miniz_tinfl.o" || exit 1
"$CLANG" -std=gnu11 -O1 -g $SANFLAGS -fno-pie -c src/trt/mojo_hlsl.c -o "$objdir/mojo_hlsl.o" || exit 1
"$CLANGXX" -std=c++20 $SANFLAGS -fno-pie -Ithird_party/d3d12translationlayer/DxbcParser/include -c third_party/d3d12translationlayer/DxbcParser/src/BlobContainer.cpp -o "$objdir/d3d12tl_blobcontainer.o" || exit 1
"$CLANG" -O1 -g $SANFLAGS -fno-pie -c src/trt/vendor_stb_vorbis.c -o "$objdir/vendor_stb_vorbis.o" -DSTB_VORBIS_NO_STDIO || exit 1
"$CLANG" -O1 -g $SANFLAGS -fno-pie -c src/trt/vendor_dr_mp3.c -o "$objdir/vendor_dr_mp3.o" || exit 1
ar rcs "$out/libtrt_san.a" "$objdir"/*.o

# ASan reserves 0x140000000 inside its shadow (PROT_NONE 0x8fff7000-0x2008fff7000),
# so the /FIXED guest linked at 0x140000000 can never be placed at its preferred
# base under ASan and the loader rightly refuses it with TRT_ERR_NO_BASE. Relink
# the same objects at a fixed base outside that reservation so the sanitizer
# still exercises the fixed-base (delta == 0) load path.
LLD_LINK="${LLD_LINK:-$HOME/.local/bin/lld-link}"
if [[ -e tests/out/guest_hello.obj && -e tests/out/guest_data.obj && -e tests/out/tiramisu_host.lib ]]; then
  "$LLD_LINK" tests/out/guest_hello.obj tests/out/guest_data.obj tests/out/tiramisu_host.lib /NODEFAULTLIB /ENTRY:guest_main /SUBSYSTEM:WINDOWS /MACHINE:X64 /FIXED /BASE:0x200000000000 /OUT:"$out/guest_hello_fixed_san.exe" || { echo "SANITIZE-GATE: fixed-base sanitizer guest link FAILED" >&2; exit 1; }
fi

# ---- 2. per-suite guest arguments (mirrored from build-test.sh) -------------
guest_args() {
  case "$1" in
    test_audio)                 echo "tests/out/guest_audio.exe";;
    test_comctl)                echo "tests/out/guest_comctl.exe";;
    test_d3d)                   echo "tests/out/guest_d3d.exe";;
    test_d3d12_triangle)        echo "tests/out/guest_triangle.exe";;
    test_d3d8)                  echo "tests/out/guest_d3d8.exe";;
    test_d3d9)                  echo "tests/out/guest_d3d9.exe";;
    test_d3dx9)                 echo "tests/out/guest_d3dx9.exe";;
    test_ddraw)                 echo "tests/out/guest_ddraw.exe";;
    test_desktop_paint)         echo "tests/out/guest_desktop.exe";;
    test_dinput)                echo "tests/out/guest_dinput.exe";;
    test_dsound)                echo "tests/out/guest_dsound.exe";;
    test_engine)                echo "tests/out/guest_engine.exe /tmp/tir-san-drive_c tests/out/guest_seh.exe";;
    test_game_boot)             echo "tests/out/guest_game.exe";;
    test_gdi)                   echo "tests/out/guest_gdi.exe";;
    test_guest_eh)              echo "SKIP-ASAN-CONFLICT tests/out/guest_eh.exe";;
    test_kernel32b)             echo "tests/out/guest_kernel32b.exe";;
    test_libload)               echo "tests/out/guest_libload.exe tests/out";;
    test_mmedia)                echo "tests/out/guest_mmedia.exe";;
    test_ntdll)                 echo "tests/out/guest_ntdll.exe";;
    test_ole)                   echo "tests/out/guest_ole.exe";;
    test_openal)                echo "tests/out/guest_openal.exe";;
    test_opengl)                echo "tests/out/guest_opengl.exe";;
    test_pc2xb_translator)      echo "tests/out/guest_hello.exe";;
    test_pe32)                  echo "tests/out/guest_hello32.exe tests/out/guest_lib32.dll tests/out/guest_libcaller32.exe";;
    test_pe_loader)             echo "tests/out/guest_hello.exe tests/out/guest_hello_reloc.exe $out/guest_hello_fixed_san.exe";;
    test_real_load)             echo "tests/out/guest_realload.exe";;
    test_reg)                   echo "tests/out/guest_reg.exe /tmp/tir-san-drive_c";;
    test_res)                   echo "tests/out/guest_res.exe";;
    test_shell)                 echo "tests/out/guest_shell.exe";;
    test_shlwapi)               echo "tests/out/guest_shlwapi.exe";;
    test_stage5)                echo "tests/out/guest_wininet.exe 0x3fff";;
    test_steam)                 echo "tests/out/guest_steam.exe";;
    test_universal_guest)       echo "tests/out/guest_hello.exe";;
    test_universal_profile)     echo "tests/out/guest_hello.exe";;
    test_vulkan)                echo "tests/out/guest_vulkan.exe";;
    test_winmm)                 echo "tests/out/guest_winmm.exe";;
    *)                          echo "";;
  esac
}

extra_srcs() {
  case "$1" in
    test_console_profile)       echo "-Isrc/host src/host/console_detect.cpp src/host/settings.cpp";;
    test_crash_report)          echo "src/host/crash_report.cpp";;
    test_dashboard_motion)      echo "";;
    test_engine_synthesizer)    echo "src/host/steam_install.cpp";;
    test_settings)              echo "src/host/settings.cpp";;
    test_settings_linkage)      echo "src/host/settings.cpp";;
    test_telemetry)             echo "src/host/telemetry.cpp src/host/crash_report.cpp src/host/console_detect.cpp src/host/settings.cpp";;
    test_parked_clusters)       echo "src/host/telemetry.cpp src/host/crash_report.cpp src/host/console_detect.cpp src/host/settings.cpp";;
    test_update_check)          echo "src/host/update_check.cpp";;
    *)                          echo "";;
  esac
}

needs_libtrt() {
  case "$1" in
    test_actctx|test_crash_report|test_dashboard_motion|test_overlay|test_settings|test_settings_linkage|test_update_check)
      return 1;;
    *)
      return 0;;
  esac
}

# the suites that exercise the host and bridges offline
suites="test_pe_loader test_pe32 test_pc2xb_translator test_universal_guest test_universal_profile test_x86_exec test_input test_game_boot test_real_load test_iso test_libload test_formatmessage_alloc test_modulepath_mount test_d3d test_dsound test_io_async test_membudget test_esram test_console_profile test_mem_mapfile test_mem_crash test_fmod test_fsb5_sanity test_fuzz_loader test_engine test_reg test_res test_steam test_steam_auth test_vulkan test_opengl test_openal test_ole test_shell test_shlwapi test_gdi test_desktop_paint test_comctl test_winmm test_winmm_timer test_winmm_midi test_dinput test_ddraw test_d3d8 test_d3d9 test_d3dx9 test_img test_d3dx test_mmedia test_ntdll test_audio test_wasapi_pacing test_unwind_safety test_guest_eh test_kernel32b test_stage5 test_console_pack test_wave1 test_wave2 test_d3d12_triangle test_d3d12_desc test_d3d12_rootsig test_engine_synthesizer test_crash_report test_telemetry test_parked_clusters test_conformance test_waveout test_acm test_wavein test_mf_steam_impl test_ordinal_binds test_actctx test_middleware_bridges test_telemetry_fixes test_settings test_settings_linkage test_overlay test_update_check test_dashboard_motion test_bink_gap test_d3d12_harden"

rc=0
ran=0
for t in $suites; do
  [[ -f "tests/$t.cpp" ]] || { echo "SKIP $t (no source)"; continue; }
  g="$(guest_args "$t")"
  # guest EH builds synthetic stack frames ASan cannot model (its own
  # CHECK fires while REPORTING the copy — not a host bug); the plain
  # 44-check gate owns EH correctness
  [[ "$g" == SKIP-ASAN-CONFLICT* ]] && { echo "SKIP $t (guest EH synthetic frames are outside ASan's model — plain gate owns EH)"; continue; }
  # skip when the suite's guest is missing (build-test.sh must have run)
  missing=0
  for gp in $g; do
    [[ "$gp" != tests/* || -e "$gp" ]] || { missing=1; break; }
  done
  [[ $missing -eq 1 ]] && { echo "SKIP $t (guest missing — run build-test.sh first)"; continue; }
  echo "=== sanitize: $t ==="
  extra="$(extra_srcs "$t")"
  lib_arg=""
  if needs_libtrt "$t"; then
    lib_arg="$out/libtrt_san.a"
  fi
  "$CLANGXX" -std=c++20 -O1 -g $SANFLAGS -no-pie -Isrc/trt "tests/$t.cpp" \
    $extra $lib_arg -lpthread -o "$out/$t" \
    || { echo "SANITIZE-GATE: $t BUILD FAILED"; rc=1; continue; }
  # the drive_c-arg suites need the mount point to EXIST (the VFS mount
  # fails otherwise and relative-path resolution falls to the host cwd)
  if [[ "$t" == test_engine || "$t" == test_reg ]]; then
    rm -rf /tmp/tir-san-drive_c
    mkdir -p /tmp/tir-san-drive_c  # FRESH state: build-test rm -rf its DRIVE_C too
  fi
  asan_opts="detect_leaks=0:abort_on_error=1"
  [[ "$t" == test_mem_crash ]] && asan_opts="$asan_opts:handle_segv=0"
  # Mirror build-test.sh: pin Lavapipe to one thread for test_d3d so the TFX
  # optical-flow output is deterministic (multi-threaded Lavapipe made
  # "camera-off produces byte-for-byte identical output to Dispatch A" fail
  # intermittently under host load).
  lp_env=()
  if [[ "$t" == test_d3d ]]; then lp_env=(LP_NUM_THREADS="${LP_NUM_THREADS:-1}"); fi
  env "${lp_env[@]}" \
  ASAN_OPTIONS="$asan_opts" \
  UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  TRT_FUZZ_ITERS="${TRT_FUZZ_ITERS:-600}" \
    timeout 300 "$out/$t" $g > "$out/$t.san.log" 2>&1
  trc=$?
  if [[ $trc -ne 0 ]]; then
    echo "SANITIZE-GATE: $t FAILED (rc=$trc) — report:"
    grep -E "ERROR: |runtime error:|SUMMARY" "$out/$t.san.log" | head -6
    rc=1
  else
    verdict=$(grep -E "RESULT:" "$out/$t.san.log" | tail -1)
    echo "  clean: ${verdict:-ok}"
    ran=$((ran + 1))
  fi
done
echo "suites sanitizer-clean: $ran"
[[ $rc -eq 0 ]] && echo "SANITIZE-GATE: ALL CLEAN" || echo "SANITIZE-GATE: FAILURES (named above)"
exit $rc
