#!/usr/bin/env python3
"""Regression test: PuTTY 0.83 x64 boot-load audit through the REAL resolver.

Pins the resolver's report for corpus-local/putty-desktop/putty.exe:

    audit: 333/348 imports resolve
    15 unresolved module!symbol:      <- every gap named individually

tests/audit_boot.cpp walks the PE import (and delay-import) tables in file
space and pushes every module!symbol through trt_resolve_module() -- the exact
path trt_map_pe() uses to bind imports at load. It exits 0 when every import
resolves and exit 1 with a named list when any do not. This test pins the
count and the exact gap set, so a resolver change that silently drops imports,
renames a gap, or collapses the list into an aggregate line fails loudly
instead of hiding behind a summary count.

Usage:
    python3 tests/test_putty_audit.py [path/to/putty.exe]

    PUTTY_EXE=/path/to/putty.exe python3 tests/test_putty_audit.py
    PUTTY_AUDIT_BIN=/path/to/audit_boot python3 tests/test_putty_audit.py

The corpus is gitignored (corpus-local/), so on a clean checkout this test
skips with exit 77 unless PUTTY_EXE points at the PE. The test builds
tests/out/audit_boot from sources when it is missing or older than any
src/trt source (build takes the swarm flock, like every other build here).

Exit: 0 = pass, 1 = assertion failure, 2 = setup/build error, 77 = skip.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import NoReturn

REPO = Path(__file__).resolve().parent.parent
# A swarm worktree does not carry the gitignored corpus; fall back to the
# primary checkout's copy so the test runs as-is from either location.
CORPUS_CANDIDATES = (
    REPO / "corpus-local" / "putty-desktop" / "putty.exe",
    Path.home() / "tiramisu" / "corpus-local" / "putty-desktop" / "putty.exe",
)
AUDIT_BIN = REPO / "tests" / "out" / "audit_boot"
LIBTRT = REPO / "tests" / "out" / "libtrt.a"
AUDIT_SRC = REPO / "tests" / "audit_boot.cpp"
LOCK = "/tmp/tiramisu-swarm.lock"

# Measured on master 35c2c75 (2026-12-20) with tests/audit_boot.cpp rebuilt
# from that tree. Update ALL THREE together if the resolver legitimately changes
# a gap -- and say so in the report, because a count change is the signal.
EXPECTED_RESOLVED = 333
EXPECTED_TOTAL = 348
EXPECTED_GAPS = {
    "USER32.dll!CheckRadioButton",
    "USER32.dll!DefDlgProcA",
    "USER32.dll!DrawEdge",
    "USER32.dll!GetClipboardOwner",
    "USER32.dll!GetScrollInfo",
    "USER32.dll!InsertMenuA",
    "USER32.dll!MapDialogRect",
    "USER32.dll!MessageBeep",
    "USER32.dll!SetKeyboardState",
    "USER32.dll!SetScrollInfo",
    "USER32.dll!ToAsciiEx",
    "KERNEL32.dll!ClearCommBreak",
    "KERNEL32.dll!SetCommBreak",
    "ADVAPI32.dll!RegCreateKeyExA",
    "ADVAPI32.dll!SetSecurityDescriptorOwner",
}

# A named gap is "module!symbol" (symbol may be an ordinal: module!#123).
# Anything else -- an aggregate, a "<bad>", a bare name -- is an unnamed gap.
NAMED_GAP = re.compile(r"^[A-Za-z0-9_]+\.dll!#?[0-9A-Za-z_]+$")
# trt_core_log prefixes the summary with "[trt] [tid=N] " and prints it after
# the gap list, so match it anywhere, not at line start.
SUMMARY = re.compile(r"audit(?: \(PE32\))?: (\d+)/(\d+) imports resolve\b")
GAP_HEADER = re.compile(r"^(\d+) unresolved module!symbol:$", re.MULTILINE)


def fail(msg: str) -> NoReturn:
    print(f"FAIL: {msg}")
    sys.exit(1)


def inputs() -> list[Path]:
    files = [AUDIT_SRC, *sorted((REPO / "src" / "trt").glob("*.cpp"))]
    files += sorted((REPO / "src" / "host" / "vendor").glob("*.[ch]"))
    return [f for f in files if f.exists()]


def is_fresh() -> bool:
    """audit_boot + libtrt.a newer than every input => no rebuild needed."""
    if not AUDIT_BIN.exists() or not LIBTRT.exists():
        return False
    newest_bin = max(AUDIT_BIN.stat().st_mtime, LIBTRT.stat().st_mtime)
    return newest_bin >= max(f.stat().st_mtime for f in inputs())


def build_audit() -> None:
    """Build libtrt.a + audit_boot under the swarm flock (builds are serialized)."""
    clang = shutil.which("clang++") or "clang++"
    clang_c = shutil.which("clang") or "clang"
    if shutil.which("flock") is None:
        fail("flock not found; refusing to build outside the swarm lock")
    script = f"""
set -euo pipefail
cd {REPO}
export out=tests/out
exec 9>{LOCK}
flock -w 3600 9
out=tests/out
mkdir -p "$out/trt_objs"
rm -rf "$out/trt_objs" "$out/libtrt.a" "$out/audit_boot"
mkdir -p "$out/trt_objs"
printf '%s\\n' src/trt/*.cpp | xargs -P"${{TRT_JOBS:-4}}" -I{{}} bash -c '
  f="$1"; base="$(basename "$f" .cpp)"
  {clang} -std=c++20 -O2 -Wall -Wextra -Werror -fno-pie \\
    -Ithird_party/mono/usr/include/mono-2.0 -c "$f" -o "$out/trt_objs/${{base}}.o"
' _ {{}}
{clang_c} -O2 -Wall -fno-pie -c src/host/vendor/miniz_tinfl.c -o "$out/trt_objs/miniz_tinfl.o"
{clang_c} -std=gnu11 -O2 -fno-pie -c src/trt/mojo_hlsl.c -o "$out/trt_objs/mojo_hlsl.o"
{clang_c} -O2 -Wall -fno-pie -c src/trt/vendor_stb_vorbis.c -o "$out/trt_objs/vendor_stb_vorbis.o" -DSTB_VORBIS_NO_STDIO
{clang_c} -O2 -Wall -fno-pie -c src/trt/vendor_dr_mp3.c -o "$out/trt_objs/vendor_dr_mp3.o"
ar rcs "$out/libtrt.a" "$out/trt_objs"/*.o
{clang} -std=c++20 -O2 -Wall -no-pie tests/audit_boot.cpp "$out/libtrt.a" -o "$out/audit_boot"
echo "audit_boot built"
"""
    print("building tests/out/audit_boot (under flock; may take a few minutes)...")
    subprocess.run(["bash", "-c", script], check=True)


def ensure_audit_bin() -> Path:
    override = os.environ.get("PUTTY_AUDIT_BIN")
    if override:
        bin_path = Path(override).expanduser()
        if not bin_path.exists():
            fail(f"PUTTY_AUDIT_BIN does not exist: {bin_path}")
        return bin_path
    if os.environ.get("PUTTY_FORCE_BUILD") or not is_fresh():
        build_audit()
    if not AUDIT_BIN.exists():
        fail(f"audit binary not found and not built: {AUDIT_BIN}")
    return AUDIT_BIN


def main() -> int:
    putty = Path(sys.argv[1]).expanduser() if len(sys.argv) > 1 else None
    if putty is None:
        putty = Path(os.environ["PUTTY_EXE"]).expanduser() if os.environ.get("PUTTY_EXE") else None
    if putty is None:
        putty = next((c for c in CORPUS_CANDIDATES if c.is_file()), None)
    if putty is None or not putty.is_file():
        print(f"SKIP: corpus PE not found: {putty}")
        print("      (corpus-local/ is gitignored; point PUTTY_EXE at the PE)")
        return 77

    audit = ensure_audit_bin()
    proc = subprocess.run([str(audit), str(putty)], capture_output=True, text=True)
    out = proc.stdout + proc.stderr
    print(out, end="" if out.endswith("\n") else "\n")

    # 0. rc=0 means every import now resolves: the pin is stale, not passing.
    if proc.returncode == 0:
        fail("resolver now reports ALL IMPORTS RESOLVE (rc=0) -- the pin is "
             "stale; update EXPECTED_RESOLVED/EXPECTED_TOTAL/EXPECTED_GAPS "
             "and report the change")
    # 1. The resolver ran on this exact PE and reported a bind count.
    m = SUMMARY.search(out)
    if not m:
        fail(f"no 'audit: N/M imports resolve' summary (rc={proc.returncode})")
    resolved, total = int(m.group(1)), int(m.group(2))
    if (resolved, total) != (EXPECTED_RESOLVED, EXPECTED_TOTAL):
        fail(f"resolver count changed: {resolved}/{total}, expected "
             f"{EXPECTED_RESOLVED}/{EXPECTED_TOTAL}")

    # 2. Exit 1 is the designed "gaps exist, all named" outcome. rc=2 is a
    #    tool/setup error, not a gap.
    if proc.returncode != 1:
        fail(f"audit exited {proc.returncode}, expected 1 (gaps present, named)")

    # 3. The gap count header matches the summary: 348 - 333 = 15.
    gm = GAP_HEADER.search(out)
    if not gm:
        fail("no 'N unresolved module!symbol:' header after the summary")
    reported = int(gm.group(1))
    if reported != EXPECTED_TOTAL - EXPECTED_RESOLVED:
        fail(f"gap header says {reported}, summary implies "
             f"{EXPECTED_TOTAL - EXPECTED_RESOLVED}")

    # 4. Every gap is a named module!symbol -- no aggregates, no "<bad>",
    #    no silently dropped entries.
    start = out.find(gm.group(0))
    tail = out[start + len(gm.group(0)):].splitlines()
    nonempty = [line.strip() for line in tail if line.strip()]
    entries = nonempty[:reported]
    trailing = nonempty[reported:]
    if trailing and NAMED_GAP.match(trailing[0]):
        fail(f"more gap lines than the header reports ({len(trailing)} extra, "
             f"first: {trailing[0]})")
    unnamed = [e for e in entries if not NAMED_GAP.match(e)]
    if unnamed:
        fail(f"{len(unnamed)} gap line(s) are not named module!symbol: {unnamed}")
    if len(entries) != reported:
        fail(f"parsed {len(entries)} gap line(s), header says {reported}")

    # 5. The exact gap set is pinned (catches fixed AND newly introduced gaps).
    actual = set(entries)
    if actual != EXPECTED_GAPS:
        missing = sorted(EXPECTED_GAPS - actual)
        extra = sorted(actual - EXPECTED_GAPS)
        fail(f"gap set changed\n  missing (now resolved): {missing or 'none'}\n"
             f"  extra (new gaps):       {extra or 'none'}")

    print(f"PASS: {resolved}/{total} imports resolve; "
          f"{len(entries)}/{len(EXPECTED_GAPS)} gaps named and pinned")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as exc:
        print(f"FAIL: build command exited {exc.returncode}")
        sys.exit(2)