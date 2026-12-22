#!/usr/bin/env bash
# b04-t28: build libtrt.a + gate/audit tests in the worktree, under a private flock.
set -uo pipefail
cd ~/tiramisu-swarm/b04-t28 || exit 1
OUT=/tmp/b04t28-out
mkdir -p "$OUT/objs"
export PATH=/usr/lib/llvm-19/bin:$PATH
echo "START $(date -u)"
exec 9>/tmp/b04t28-build.lock
flock -w 1800 9 || { echo LOCK_TIMEOUT; exit 2; }
n=0
for f in src/trt/*.cpp; do
  n=$((n + 1))
  o="$OUT/objs/$(basename "${f%.cpp}").o"
  if [ ! -f "$o" ]; then
    clang++ -std=c++20 -O2 -Wall -fno-pie -Ithird_party/mono/usr/include/mono-2.0 -c "$f" -o "$o" || { echo "OBJ_FAIL $f"; exit 3; }
  fi
  if [ $((n % 10)) -eq 0 ]; then echo "OBJ_PROGRESS $n"; fi
done
echo "OBJS_DONE $(date -u)"
clang -O2 -c src/host/vendor/miniz_tinfl.c -o "$OUT/objs/miniz_tinfl.o" || exit 3
clang -std=gnu11 -O2 -c src/trt/mojo_hlsl.c -o "$OUT/objs/mojo_hlsl.o" || exit 3
clang -O2 -Wall -fno-pie -c src/trt/vendor_stb_vorbis.c -o "$OUT/objs/vendor_stb_vorbis.o" -DSTB_VORBIS_NO_STDIO || exit 3
clang -O2 -Wall -fno-pie -c src/trt/vendor_dr_mp3.c -o "$OUT/objs/vendor_dr_mp3.o" || exit 3
ar rcs "$OUT/libtrt.a" "$OUT/objs/"*.o || exit 3
echo "LIB_DONE $(date -u)"
clang++ -std=c++20 -O2 -Wall -no-pie tests/test_middleware_bridges.cpp "$OUT/libtrt.a" -lpthread -o "$OUT/test_middleware_bridges" || exit 4
echo "GATE_BUILD_DONE $(date -u)"
clang++ -std=c++20 -O2 -Wall -no-pie tests/test_bink_audit.cpp "$OUT/libtrt.a" -lpthread -o "$OUT/test_bink_audit" || exit 4
echo "AUDIT_BUILD_DONE $(date -u)"
"$OUT/test_middleware_bridges" > "$OUT/test.log" 2>&1
echo "GATE_RC=$?"
echo "GATE_PASS=$(grep -c 'PASS' "$OUT/test.log" || true)"
grep 'FAIL' "$OUT/test.log" | head -20
"$OUT/test_bink_audit" > "$OUT/audit.log" 2>&1
echo "AUDIT_RC=$?"
echo "AUDIT_PASS=$(grep -c 'PASS' "$OUT/audit.log" || true)"
grep -E 'INFO|FAIL' "$OUT/audit.log" | head -80
echo "DONE $(date -u)"