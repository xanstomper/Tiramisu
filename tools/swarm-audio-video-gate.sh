#!/usr/bin/env bash
# swarm/audio-video: targeted gate for audio/video/middleware suites
set -uo pipefail
cd ~/tiramisu-swarm/audio-video
out=tests/out
mkdir -p "$out"

LLVM_BIN="/usr/lib/llvm-19/bin"
CLANG="$LLVM_BIN/clang"
LLD_LINK="$HOME/.local/bin/lld-link"
[[ -x "$CLANG" ]] || CLANG="$HOME/.local/bin/clang-19"

echo "=== STEP: precompile libtrt.a (TRT_JOBS=3) ==="
objdir="$out/trt_objs"
if [[ ! -f "$out/libtrt.a" ]]; then
  rm -rf "$objdir" "$out/libtrt.a"
  mkdir -p "$objdir"
  printf '%s\n' src/trt/*.cpp | xargs -P3 -I{} bash -c '
    f="{}"; base="$(basename "$f" .cpp)"
    clang++ -std=c++20 -O2 -Wall -Wextra -Werror -fno-pie -Ithird_party/mono/usr/include/mono-2.0 -c "$f" -o "'"$objdir"'/${base}.o" || { echo "COMPILE-FAIL $f"; exit 1; }
  '
  clang -O2 -Wall -fno-pie -c src/host/vendor/miniz_tinfl.c -o "$objdir/miniz_tinfl.o"
  clang -std=gnu11 -O2 -fno-pie -c src/trt/mojo_hlsl.c -o "$objdir/mojo_hlsl.o"
  clang -O2 -Wall -fno-pie -c src/trt/vendor_stb_vorbis.c -o "$objdir/vendor_stb_vorbis.o" -DSTB_VORBIS_NO_STDIO
  clang -O2 -Wall -fno-pie -c src/trt/vendor_dr_mp3.c -o "$objdir/vendor_dr_mp3.o"
  ar rcs "$out/libtrt.a" "$objdir"/*.o
  echo "libtrt.a built: $(ar t "$out/libtrt.a" | wc -l) objects"
else
  echo "libtrt.a already present"
fi

echo "=== STEP: guest_audio.exe ==="
cat > "$out/audio.def" <<'DEOF'
LIBRARY tiramisu_host
EXPORTS
    XAudio2Create
    trt_audio_note_submit
    trt_audio_note_start
DEOF
"$LLD_LINK" /lib /def:"$out/audio.def" /out:"$out/audio.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin -c src/guest/guest_audio.c -o "$out/guest_audio.obj"
"$LLD_LINK" "$out/guest_audio.obj" "$out/audio.lib" /NODEFAULTLIB /ENTRY:audio_boot /SUBSYSTEM:WINDOWS /MACHINE:X64 /DYNAMICBASE /BASE:0x1C00000 /OUT:"$out/guest_audio.exe"

echo "=== STEP: guest_dsound.exe ==="
"$LLD_LINK" /lib /def:src/guest/dsound.def /out:"$out/dsound.lib" /machine:x64 /noentry
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin -c src/guest/guest_dsound.c -o "$out/guest_dsound.obj"
"$LLD_LINK" "$out/guest_dsound.obj" "$out/dsound.lib" /NODEFAULTLIB /ENTRY:guest_dsound_main /SUBSYSTEM:WINDOWS /MACHINE:X64 /DYNAMICBASE /BASE:0x1C00000 /OUT:"$out/guest_dsound.exe"

run_test() {
  name="$1"; shift
  echo "=== RUN: $name ==="
  if "$@"; then
    echo "NAMED-RESULT: $name PASS"
  else
    echo "NAMED-RESULT: $name FAIL rc=$?"
  fi
}

echo "=== STEP: build test binaries ==="
CXX="clang++ -std=c++20 -O2 -Wall -no-pie"
$CXX tests/test_audio.cpp "$out/libtrt.a" -o "$out/test_audio" && echo "build test_audio OK" || echo "BUILD-FAIL test_audio"
$CXX tests/test_dsound.cpp "$out/libtrt.a" -o "$out/test_dsound" && echo "build test_dsound OK" || echo "BUILD-FAIL test_dsound"
$CXX tests/test_fmod.cpp "$out/libtrt.a" -lpthread -o "$out/test_fmod" && echo "build test_fmod OK" || echo "BUILD-FAIL test_fmod"
$CXX tests/test_acm.cpp "$out/libtrt.a" -lpthread -o "$out/test_acm" && echo "build test_acm OK" || echo "BUILD-FAIL test_acm"
$CXX tests/test_fsb5_sanity.cpp "$out/libtrt.a" -lpthread -o "$out/test_fsb5_sanity" && echo "build test_fsb5_sanity OK" || echo "BUILD-FAIL test_fsb5_sanity"

MONO_CELESTE_BANKS="$HOME/celeste-xbox/Celeste/Content/FMOD/Desktop"
if [[ -f "$MONO_CELESTE_BANKS/sfx.bank" ]]; then
  $CXX tests/test_fmod_studio.cpp "$out/libtrt.a" -lpthread -o "$out/test_fmod_studio" && echo "build test_fmod_studio OK" || echo "BUILD-FAIL test_fmod_studio"
else
  echo "SKIP build test_fmod_studio: no game banks at $MONO_CELESTE_BANKS"
fi

echo "=== STEP: run tests ==="
run_test test_audio "$out/test_audio" "$out/guest_audio.exe"
run_test test_dsound "$out/test_dsound" "$out/guest_dsound.exe"
run_test test_fmod "$out/test_fmod"
run_test test_acm "$out/test_acm"
run_test test_fsb5_sanity "$out/test_fsb5_sanity"
if [[ -f "$out/test_fmod_studio" ]]; then
  run_test test_fmod_studio "$out/test_fmod_studio"
else
  echo "NAMED-RESULT: test_fmod_studio SKIP (banks absent)"
fi
echo "=== ALL DONE ==="
