#!/usr/bin/env bash
# tiramisu/tools/test_mono_facade_gate.sh — prove the packaging gate actually
# catches the v0.2.71.0 Celeste regression, offline.
#
# The regression: `cp -r` (not -L) of /usr/lib/mono/4.5 keeps Debian's
# symlink farm, and makemsix drops symlinks, so the MSIX had no System.dll.
# Nothing failed until a console ran Celeste.
#
# This test reuses the shared checker on synthetic layouts and asserts:
#   - symlinked facades are rejected (v0.2.71.0's shape)
#   - cp -rL dereferenced valid PE assemblies pass
#   - a missing required facade, one at a time, is rejected (all 8 + mscorlib)
#   - a corrupt/non-PE facade, one at a time, is rejected
#   - a truncated file and a missing 4.5 tree are rejected
#   - build-host.sh, pack.sh and build-test.sh all invoke the gate.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
checker="$here/tools/check_mono_layout.sh"
tmp="$(mktemp -d /tmp/mono-gate.XXXXXX)"
trap 'rm -rf "$tmp"' EXIT

pass=0
fail=0
ok() { echo "PASS $1"; pass=$((pass + 1)); }
no() { echo "FAIL $1"; fail=$((fail + 1)); }

required=(mscorlib System System.Core System.Xml System.Configuration \
          System.Security System.Numerics Mono.Security Mono.Btls.Interface \
          System.Windows.Forms System.Drawing System.Data Accessibility)

# Minimal syntactically valid PE: MZ, e_lfanew at 0x3c -> PE\0\0 + COFF.
write_pe() {
  local path="$1"
  local size="${2:-70000}"
  python3 - "$path" "$size" <<'PY'
import struct, sys
path, size = sys.argv[1], int(sys.argv[2])
data = bytearray(size)
data[0:2] = b"MZ"
struct.pack_into("<I", data, 0x3C, 0x40)
data[0x40:0x44] = b"PE\0\0"
open(path, "wb").write(data)
PY
}

# --- fixture: a fake framework where the facades are symlinks into gac ------
mk_src() {
  local d="$1"
  mkdir -p "$d/gac" "$d/4.5"
  for asm in "${required[@]}"; do
    write_pe "$d/gac/$asm.dll" 70000
    ln -s "../gac/$asm.dll" "$d/4.5/$asm.dll"
  done
}

mk_valid() {
  local d="$1"
  mkdir -p "$d/4.5"
  for asm in "${required[@]}"; do
    write_pe "$d/4.5/$asm.dll" 70000
  done
}

# --- 1. the regression shape must be rejected -------------------------------
src="$tmp/src"
mk_src "$src"
if bash "$checker" "$src" >/dev/null 2>&1; then
  no "symlinked 4.5 layout is rejected (v0.2.71.0 shape)"
else
  ok "symlinked 4.5 layout is rejected (v0.2.71.0 shape)"
fi

# --- 2. cp -rL must produce a passing layout -------------------------------
lay="$tmp/layout"
mkdir -p "$lay"
cp -rL "$src/4.5" "$lay/"
if bash "$checker" "$lay" >/dev/null 2>&1; then
  ok "cp -rL layout passes"
else
  no "cp -rL layout passes"
fi

# --- 3. a truncated real file must be rejected -----------------------------
trunc="$tmp/trunc"
mk_valid "$trunc"
for asm in "${required[@]}"; do
  python3 - "$trunc/4.5/$asm.dll" <<'PY'
import struct, sys
path = sys.argv[1]
data = bytearray(1000)
data[0:2] = b"MZ"
struct.pack_into("<I", data, 0x3C, 0x40)
data[0x40:0x44] = b"PE\0\0"
open(path, "wb").write(data)
PY
done
if bash "$checker" "$trunc" >/dev/null 2>&1; then
  no "truncated assemblies are rejected"
else
  ok "truncated assemblies are rejected"
fi

# --- 4. every required assembly (all 8 facades + mscorlib) is enforced ------
missing_ok=1
for asm in "${required[@]}"; do
  d="$tmp/missing-$asm"
  mk_valid "$d"
  rm "$d/4.5/$asm.dll"
  if bash "$checker" "$d" >/dev/null 2>&1; then
    echo "  missing $asm.dll was NOT rejected"
    missing_ok=0
  fi
done
if [[ "$missing_ok" -eq 1 ]]; then
  ok "every required facade missing is rejected (${#required[@]} checked)"
else
  no "every required facade missing must be rejected"
fi

# --- 5. a corrupt/non-PE facade is rejected for every required assembly -----
for asm in "${required[@]}"; do
  d="$tmp/corrupt-$asm"
  mk_valid "$d"
  python3 - "$d/4.5/$asm.dll" <<'PY'
import sys
open(sys.argv[1], "wb").write(b"NOT-A-PE" + b"\0" * 70000)
PY
  if bash "$checker" "$d" >/dev/null 2>&1; then
    echo "  corrupt $asm.dll was NOT rejected"
    corrupt_ok=0
  fi
done
corrupt_ok="${corrupt_ok:-1}"
if [[ "$corrupt_ok" -eq 1 ]]; then
  ok "every required facade non-PE corrupt is rejected (${#required[@]} checked)"
else
  no "every required facade non-PE corrupt must be rejected"
fi

# --- 5b. MZ magic alone is not a PE (e_lfanew/signature must be valid) ------
mzonly="$tmp/mzonly"
mk_valid "$mzonly"
python3 - "$mzonly/4.5/System.dll" <<'PY'
import sys
open(sys.argv[1], "wb").write(b"MZ" + b"\0" * 70000)
PY
if bash "$checker" "$mzonly" >/dev/null 2>&1; then
  no "MZ-without-PE stub is rejected"
else
  ok "MZ-without-PE stub is rejected"
fi

# --- 6. a missing 4.5 tree must be rejected --------------------------------
if bash "$checker" "$tmp/nowhere" >/dev/null 2>&1; then
  no "missing 4.5 tree is rejected"
else
  ok "missing 4.5 tree is rejected"
fi

# --- 7. the real host framework, dereferenced, must pass --------------------
if [[ -d /usr/lib/mono/4.5 ]]; then
  h="$tmp/host"
  mkdir -p "$h"
  cp -rL /usr/lib/mono/4.5 "$h/"
  host_missing=()
  for asm in "${required[@]}"; do
    [[ -e "$h/4.5/$asm.dll" ]] || host_missing+=("$asm.dll")
  done
  if [[ "${#host_missing[@]}" -eq 0 ]]; then
    if bash "$checker" "$h" >/dev/null 2>&1; then
      ok "host framework /usr/lib/mono/4.5 passes after -L"
    else
      no "host framework /usr/lib/mono/4.5 passes after -L"
    fi
  else
    echo "SKIP host framework check (absent from /usr/lib/mono/4.5: ${host_missing[*]})"
  fi
else
  echo "SKIP host framework check (/usr/lib/mono/4.5 absent)"
fi

# --- 8. packaging paths and the offline gate must call the checker ----------
if grep -q 'check_mono_layout.sh' "$here/tools/build-host.sh"; then
  ok "build-host.sh calls the mono layout checker"
else
  no "build-host.sh must call tools/check_mono_layout.sh"
fi
if grep -q 'check_mono_layout.sh' "$here/tools/pack.sh"; then
  ok "pack.sh calls the mono layout checker on the packed MSIX"
else
  no "pack.sh must call tools/check_mono_layout.sh"
fi
if grep -q 'test_mono_facade_gate.sh' "$here/tools/build-test.sh"; then
  ok "build-test.sh runs the mono facade gate"
else
  no "build-test.sh must invoke tools/test_mono_facade_gate.sh"
fi

echo "RESULT: $pass passed, $fail failed"
[[ "$fail" -eq 0 ]]
