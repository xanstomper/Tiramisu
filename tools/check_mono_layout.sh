#!/usr/bin/env bash
# tiramisu/tools/check_mono_layout.sh — a packaged Mono framework must hold
# REAL assemblies, not symlinks, and each assembly must carry a valid MZ/PE
# header (a 0-byte or non-PE stub is not loadable).
#
# Debian/Ubuntu ship /usr/lib/mono/4.5/System.dll, System.Core.dll,
# System.Xml.dll, System.Configuration.dll, System.Security.dll,
# System.Numerics.dll, Mono.Security.dll and Mono.Btls.Interface.dll as
# symlinks into ../gac. `cp -r` preserves them as links and `makemsix` drops
# links, so v0.2.71.0 shipped a package with no System.dll at all: on device
# mono_set_dirs(<install>) made Mono probe <install>/mono/4.5/System.dll,
# fail, and every FNA/managed XNA title died with BadImageFormatException
# ("Could not load file or assembly 'System, Version=4.0.0.0'") ->
# TerminateProcess(3). That is the Celeste regression (issue #27).
#
# Both build-host.sh (layout) and pack.sh (packed MSIX round-trip) call this
# same script, so the rule cannot drift between the two.
#
# usage: check_mono_layout.sh <mono-dir> [--msix]
#   <mono-dir> is the directory that CONTAINS 4.5/ (e.g. out/layout/mono or
#   <extracted msix>/mono).
# exit 0 = every required assembly is a real regular file with a valid MZ/PE
#          header and is not a stub/truncated copy
# exit 6 = a required assembly is missing, a symlink, non-regular, too small,
#          or lacks a valid MZ/PE header
set -euo pipefail

mono="${1:-}"
if [[ -z "$mono" ]]; then
  echo "usage: check_mono_layout.sh <mono-dir> [--msix]" >&2
  exit 2
fi
if [[ -n "${2:-}" && "$2" != "--msix" ]]; then
  echo "usage: check_mono_layout.sh <mono-dir> [--msix]" >&2
  exit 2
fi

[[ -d "$mono/4.5" ]] || {
  echo "FAIL mono layout: $mono/4.5 is missing (no framework in the package)" >&2
  exit 6
}

# Every facade Debian/Ubuntu ships as a symlink into ../gac, plus mscorlib.
# v0.2.71.0 lost all eight facades to `makemsix` dropping the links.
required=(
  mscorlib
  System
  System.Core
  System.Xml
  System.Configuration
  System.Security
  System.Numerics
  Mono.Security
  Mono.Btls.Interface
  System.Windows.Forms
  System.Drawing
  System.Data
  Accessibility
)

# Smallest real 4.5-profile assembly here is Mono.Btls.Interface.dll (~22 KB).
# A 4 KB floor rejects 0-byte/truncated stubs without rejecting real facades.
min_size=4096

check_pe_header() {
  local f="$1"
  python3 - "$f" <<'PY'
import struct, sys
p = sys.argv[1]
try:
    with open(p, "rb") as fh:
        dos = fh.read(64)
        if len(dos) < 64 or dos[:2] != b"MZ":
            raise ValueError("missing MZ header")
        lfanew = struct.unpack_from("<I", dos, 0x3C)[0]
        fh.seek(0, 2)
        size = fh.tell()
        if lfanew < 64 or lfanew + 24 > size:
            raise ValueError("PE header offset out of range (e_lfanew=%d, size=%d)" % (lfanew, size))
        fh.seek(lfanew)
        pe = fh.read(24)
        if len(pe) < 24 or pe[:4] != b"PE\0\0":
            raise ValueError("missing PE signature at offset %d" % lfanew)
except Exception as exc:
    sys.stderr.write(str(exc) + "\n")
    sys.exit(1)
PY
}

fail=0
for asm in "${required[@]}"; do
  f="$mono/4.5/$asm.dll"
  if [[ -L "$f" ]]; then
    echo "FAIL mono layout: $f is a symlink (copy with 'cp -rL'; makemsix drops links)" >&2
    fail=1
    continue
  fi
  if [[ ! -e "$f" ]]; then
    echo "FAIL mono layout: $f is missing" >&2
    fail=1
    continue
  fi
  if [[ ! -f "$f" ]]; then
    echo "FAIL mono layout: $f is not a regular file" >&2
    fail=1
    continue
  fi
  size=$(stat -c %s "$f" 2>/dev/null || echo 0)
  if [[ "$size" -lt "$min_size" ]]; then
    echo "FAIL mono layout: $f is $size bytes (expected >= $min_size: stub/truncated copy)" >&2
    fail=1
    continue
  fi
  if ! reason=$(check_pe_header "$f" 2>&1); then
    echo "FAIL mono layout: $f is not a valid PE assembly ($reason)" >&2
    fail=1
  fi
done

# A layout must never carry a symlink anywhere under 4.5: that is the exact
# shape that produced the regression, so catch the other facades too.
links=$(find "$mono/4.5" -type l 2>/dev/null | head -5)
if [[ -n "$links" ]]; then
  echo "FAIL mono layout: symlink(s) under 4.5 (makemsix drops them):" >&2
  echo "$links" >&2
  fail=1
fi

[[ "$fail" -eq 0 ]] || exit 6
echo "OK mono layout: ${#required[@]} required assemblies are real MZ/PE files in $mono/4.5"
