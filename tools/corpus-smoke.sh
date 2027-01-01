#!/usr/bin/env bash
# tiramisu/tools/corpus-smoke.sh
# Hardware-free verification of the real-game corpus:
# builds tests/test_corpus.cpp with the same clang++ flag style build-test.sh
# uses for test_real_load, then runs it on every PE found under
# ~/tiramisu/corpus-local/ (depth 2), tee-ing everything to
# tests/out/corpus-report.md.
#
# Exit 0 = no LOAD FAILED. Corrupted/MZ-less/unsupported-arch inputs report
# SKIP or LOAD FAILED individually — a SKIP never fails the gate.
set -uo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
cd "$here"
out=tests/out
mkdir -p "$out"

# --- same toolchain pick as build-test.sh ---
LLVM_BIN="/usr/lib/llvm-19/bin"
CLANG="$LLVM_BIN/clang"
[[ -x "$CLANG" ]] || CLANG="$HOME/.local/bin/clang-19"
[[ -x "$CLANG" ]] || { echo "ERROR: clang 19 not found" >&2; exit 1; }

# --- build test_corpus (compile C translation units with C compiler first) ---
cobj="$out/smoke_c_objs"
mkdir -p "$cobj"
"$CLANG" -O2 -Wall -fno-pie -c src/host/vendor/miniz_tinfl.c -o "$cobj/miniz_tinfl.o" || exit 1
"$CLANG" -std=gnu11 -O2 -fno-pie -c src/trt/mojo_hlsl.c -o "$cobj/mojo_hlsl.o" || exit 1
"$CLANG" -O2 -Wall -fno-pie -c src/trt/vendor_stb_vorbis.c -o "$cobj/vendor_stb_vorbis.o" -DSTB_VORBIS_NO_STDIO || exit 1
"$CLANG" -O2 -Wall -fno-pie -c src/trt/vendor_dr_mp3.c -o "$cobj/vendor_dr_mp3.o" || exit 1

# NOTE: the runtime sources are globbed, not listed. This list used to be
# hand-maintained and silently drifted from src/trt/ (a new bridge broke the
# corpus link with two undefined references that no gate caught until it ran).
# tools/build-test.sh already precompiles every src/trt/*.cpp into libtrt.a, so
# the same set is the only correct one here.
clang++ -std=c++20 -O2 -Wall -no-pie -Ithird_party/mono/usr/include/mono-2.0 \
  tests/test_corpus.cpp src/trt/*.cpp \
  "$cobj/miniz_tinfl.o" "$cobj/mojo_hlsl.o" "$cobj/vendor_stb_vorbis.o" \
  "$cobj/vendor_dr_mp3.o" \
  -o "$out/test_corpus" || exit 1
"$CLANG" -std=gnu11 -O2 -fno-pie -c src/trt/mojo_hlsl.c -o "$cobj/mojo_hlsl.o" || exit 1
"$CLANG" -O2 -Wall -fno-pie -c src/trt/vendor_stb_vorbis.c -o "$cobj/vendor_stb_vorbis.o" -DSTB_VORBIS_NO_STDIO || exit 1
"$CLANG" -O2 -Wall -fno-pie -c src/trt/vendor_dr_mp3.c -o "$cobj/vendor_dr_mp3.o" || exit 1


# --- collect every PE under corpus-local/ (whole tree) ---
# Unity titles keep their native plugins in <Title>_Data/Plugins/x86_64/, which
# sits at depth 4. A depth-2 walk silently skipped 7 real PEs (Wwise,
# sqlite3, TapTap, Burst, steam_api64), so the scan is unbounded.
CORPUS_DIR="corpus-local"
mapfile -t PES < <(find -L "$CORPUS_DIR" -type f 2>/dev/null | \
  grep -iE '\.(exe|dll)$' | sort)

if [[ ${#PES[@]} -eq 0 ]]; then
  echo "corpus-smoke: no PE files found under $CORPUS_DIR"
  exit 0
fi

printf 'corpus-smoke: %d PE file(s): %s\n\n' "${#PES[@]}" "${PES[*]}"

# --- run; tee to tests/out/corpus-report.md; exit nonzero on LOAD FAILED ---
rc=0
"$out/test_corpus" "${PES[@]}" 2>&1 | tee "$out/corpus-report.md"
# PIPESTATUS: the tee pipeline must not swallow the test's exit code
[[ ${PIPESTATUS[0]} -eq 0 ]] || rc=1

exit $rc
