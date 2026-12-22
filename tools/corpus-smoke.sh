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

# --- build test_corpus: link the gate's libtrt.a (built in parallel by SEC 0) ---
# SEC 0 builds the 102-TU trt library once, in parallel, with content-addressed
# objects; this stage links that archive instead of recompiling the 102 TUs.
# The stamp makes the reuse safe: if libtrt.a is missing or stale (standalone
# run, or src/trt changed), it is rebuilt here first.  --whole-archive keeps
# every object in the link, as the old single-command build did.
# shellcheck source=tools/gate_build.sh
. "$here/tools/gate_build.sh"
expected=$(printf '%s\n' "-std=c++20 -O2 -Wall -Wextra -Werror -fno-pie -Ithird_party/mono/usr/include/mono-2.0" $(printf '%s\n' src/trt/*.cpp) src/host/vendor/miniz_tinfl.c src/trt/mojo_hlsl.c src/trt/vendor_stb_vorbis.c src/trt/vendor_dr_mp3.c | sha256sum | cut -d' ' -f1)
if [[ "$(cat "$out/.trt_libtrt.stamp" 2>/dev/null)" != "$expected" ]]; then
  gate_build_archive "$out/trt_objs" "$out/libtrt.a" "-std=c++20 -O2 -Wall -Wextra -Werror -fno-pie -Ithird_party/mono/usr/include/mono-2.0" \
    $(printf '%s\n' src/trt/*.cpp) src/host/vendor/miniz_tinfl.c src/trt/mojo_hlsl.c src/trt/vendor_stb_vorbis.c src/trt/vendor_dr_mp3.c || exit 1
  printf '%s\n' "$expected" > "$out/.trt_libtrt.stamp"
fi

clang++ -std=c++20 -O2 -Wall -no-pie -Ithird_party/mono/usr/include/mono-2.0 \
  tests/test_corpus.cpp tests/corpus_ucrt_wrappers.c \
  -Wl,--whole-archive "$out/libtrt.a" -Wl,--no-whole-archive \
  -o "$out/test_corpus" || exit 1

# --- collect every PE under corpus-local/ (whole tree) ---
# Unity titles keep their native plugins in <Title>_Data/Plugins/x86_64/, which
# sits at depth 4. A depth-2 walk silently skipped 7 real PEs (Wwise,
# sqlite3, TapTap, Burst, steam_api64), so the scan is unbounded.
CORPUS_DIR="corpus-local"
mapfile -t PES < <(find "$CORPUS_DIR" -type f 2>/dev/null | \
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
