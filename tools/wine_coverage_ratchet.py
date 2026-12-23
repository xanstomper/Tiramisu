#!/usr/bin/env python3
"""Wine-coverage inverse ratchet (R2, 2026-12-22).

Section 50 of tools/build-test.sh (tests/test_conformance.cpp) is an
ABI-arity ratchet: every symbol Tiramisu *claims* must answer the x86
dispatcher's argument-count question.  It says nothing about Wine
exports Tiramisu never registered.  This tool is the inverse
enumeration:

    Wine export universe  -  registered names  =  unregistered gaps

compared against tests/wine-coverage-gaps.baseline.  The check FAILS
only on gaps that are not in the baseline (new gaps); gaps that
disappear are reported as stale baseline lines and pass, so the
baseline may only shrink unless a human deliberately regenerates it
and reviews the diff.

Universe, two labelled classes (the limit is load-bearing):

  spec  tests/wine-exports.snapshot: export names parsed from Wine
        .spec files cached by tools/gen_abi_entries.py in
        ~/.cache/tiramisu/wine-specs.  Only modules whose *own* spec
        is cached are snapshotted (a shared spec, e.g. dbghelp's,
        does not describe imagehlp's export list).  At introduction
        the cache held 5 specs (dbghelp, odbc32, user32, xaudio2_7,
        xaudio2_9) out of the 82 gen_abi_entries.py maps to, so this
        class is a true Wine-export inverse for those modules only.
        The cache carries no Wine version stamp; the snapshot is
        whatever gen_abi_entries.py last fetched.  Refresh with
        --write-snapshot after the cache is repopulated; new gaps
        then fail the check until the baseline is reviewed.
  abi   src/trt/gen/gen_abi_arity.inc: module!symbol pairs derived
        by gen_abi_entries.py from Wine specs/headers and vendor
        registries (plus a few non-Wine surfaces: fmod, vulkan-1,
        opengl32).  This is NOT the full Wine export list: it only
        contains names Tiramisu has at some point needed an ABI
        answer for.  Its inverse catches a registration being
        removed (or moved) while its ABI entry remains, and a new
        ABI entry landing for a symbol nobody registers.

Registered names, parsed statically (offline, deterministic, no
build): trt_named_fn tables bound to a module by a literal
trt_module_register("mod.dll", ...) call, plus -- as an over-approx
fallback for the dynamically built tables (Steam, OpenGL, Vulkan,
OpenAL, generated CRT families) -- every export-shaped string literal
in src/trt/bridge_*.{cpp,h} and src/trt/*.inc.  The fallback means a
symbol registered under the *wrong* module still counts as covered;
module attribution is exact only for literal table registrations.
src/trt/dynamic_api.cpp is deliberately excluded from the fallback:
a name the synthesizer fake-succeeds is a gap, not coverage.  The
generated ABI include is likewise never scanned as registration
evidence.  COM vtable surface, SYSTEM-route console binds and
game-shipped native DLLs are invisible to this tool; a gap here is
"not in the builtin registry", not "a game cannot bind it".

Usage:
    tools/wine_coverage_ratchet.py              # check (default)
    tools/wine_coverage_ratchet.py --full       # per-DLL counts, all
    tools/wine_coverage_ratchet.py --write-baseline
    tools/wine_coverage_ratchet.py --write-snapshot [--spec-dir DIR]
"""
from __future__ import annotations

import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE_REL = os.path.join("tests", "wine-coverage-gaps.baseline")
SNAPSHOT_REL = os.path.join("tests", "wine-exports.snapshot")
ABI_INC_REL = os.path.join("src", "trt", "gen", "gen_abi_arity.inc")
DEFAULT_SPEC_DIR = os.path.expanduser("~/.cache/tiramisu/wine-specs")

SPEC_CONVENTIONS = {"stdcall", "cdecl", "varargs", "thiscall",
                    "fastcall", "syscall", "stub", "variable", "extern"}
# Architectures whose exports a PE32/PE64 guest can import.  A spec line
# restricted to other arches (arm64, arm) is not a guest-visible export.
GUEST_ARCHS = {"win32", "i386", "win64", "x86_64"}
SPEC_NAME_RE = re.compile(r"^[A-Za-z_?$][\w?$@.]*$")
EXPORT_NAME_RE = re.compile(r"^(?:[A-Za-z_?][\w?$@]*|#\d+)$")
STRING_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')
ABI_ENTRY_RE = re.compile(
    r'ABI_(?:ENTRY|CDECL|WIDE)\("([^"]+)",\s*"([^"]+)"')
TABLE_RE = re.compile(
    r"\btrt_named_fn\s+([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*=\s*\{")
REGISTER_RE = re.compile(
    r'trt_module_register\(\s*"([^"]+)"\s*,\s*TRT_ROUTE_\w+\s*,'
    r"\s*([A-Za-z_]\w*|nullptr)", re.S)


def norm_module(mod: str) -> str:
    """kernel32.dll / winspool.drv / Vulkan-1 -> kernel32/winspool/vulkan-1."""
    mod = mod.strip().lower()
    if mod.endswith(".dll"):
        mod = mod[:-4]
    return mod.split(".")[0]


# ---------------------------------------------------------------- spec --

def parse_spec_exports(text: str) -> set[str]:
    """All guest-visible export names in one Wine .spec file.

    Unlike gen_abi_entries.parse_spec (which needs a usable calling
    convention and an argument list), coverage only needs the name,
    so stub/variable/extern/thiscall lines all count: Wine listing
    the export is the fact being ratcheted.
    """
    names: set[str] = set()
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        toks = line.split()
        if len(toks) < 3 or (toks[0] != "@" and not toks[0].isdigit()):
            continue
        i = 1
        flags: list[str] = []
        while i < len(toks) and toks[i].startswith("-"):
            flags.append(toks[i])
            i += 1
        if i >= len(toks) or toks[i] not in SPEC_CONVENTIONS:
            continue
        i += 1
        while i < len(toks) and toks[i].startswith("-"):
            flags.append(toks[i])
            i += 1
        if i >= len(toks):
            continue
        archs: list[str] = []
        for fl in flags:
            if fl.startswith("-arch="):
                archs += [a.strip() for a in fl[len("-arch="):].split(",")]
        if archs and not (set(archs) & GUEST_ARCHS):
            continue
        name = toks[i].split("(", 1)[0]
        if SPEC_NAME_RE.match(name):
            names.add(name)
    return names


def spec_for_module(root: str) -> dict[str, str]:
    """SPEC_FOR_MODULE from tools/gen_abi_entries.py, read as data.

    Importing that module is safe (no top-level side effects) and
    keeps one mapping of record instead of a copy that drifts.
    """
    import importlib.util
    path = os.path.join(root, "tools", "gen_abi_entries.py")
    spec = importlib.util.spec_from_file_location("gen_abi_entries", path)
    if spec is None or spec.loader is None:
        return {}
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return dict(getattr(module, "SPEC_FOR_MODULE", {}))


def snapshot_from_cache(root: str, spec_dir: str) -> dict[str, set[str]]:
    """module -> exports, for modules whose own spec file is cached."""
    out: dict[str, set[str]] = {}
    for mod, dll in sorted(spec_for_module(root).items()):
        if norm_module(dll) != norm_module(mod):
            continue  # shared spec: not this module's export list
        path = os.path.join(spec_dir, dll + ".spec")
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            names = parse_spec_exports(f.read())
        if names:
            out[norm_module(mod)] = names
    return out


# ------------------------------------------------------------- universe --

def load_snapshot(path: str) -> dict[str, set[str]]:
    out: dict[str, set[str]] = {}
    if not os.path.isfile(path):
        return out
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            mod, sep, sym = line.partition("!")
            if sep and sym:
                out.setdefault(norm_module(mod), set()).add(sym)
    return out


def load_abi_universe(root: str) -> dict[str, set[str]]:
    out: dict[str, set[str]] = {}
    path = os.path.join(root, ABI_INC_REL)
    if not os.path.isfile(path):
        return out
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = ABI_ENTRY_RE.search(line)
            if m:
                out.setdefault(norm_module(m.group(1)), set()).add(m.group(2))
    return out


# ----------------------------------------------------------- registered --

_TOKEN_RE = re.compile(
    r'"(?:[^"\\]|\\.)*"|\'(?:[^\'\\]|\\.)*\'|//[^\n]*|/\*.*?\*/', re.S)
_BRACE_TOKEN_RE = re.compile(r'"(?:[^"\\]|\\.)*"|[{}]')


def _strip_comments(text: str) -> str:
    """Remove // and /* */ comments without touching string literals."""
    return _TOKEN_RE.sub(
        lambda m: m.group(0) if m.group(0)[0] in "\"'" else " ", text)


def _brace_block(text: str, open_idx: int) -> str:
    """text[open_idx] == '{'; return the balanced block including braces."""
    depth = 0
    for m in _BRACE_TOKEN_RE.finditer(text, open_idx):
        tok = m.group(0)
        if tok == "{":
            depth += 1
        elif tok == "}":
            depth -= 1
            if depth == 0:
                return text[open_idx:m.end()]
    return text[open_idx:]


def table_entries(block: str) -> set[str]:
    """String literals at row depth ({...} inside the table braces)."""
    names: set[str] = set()
    depth = 0
    for m in _BRACE_TOKEN_RE.finditer(block):
        tok = m.group(0)
        if tok == "{":
            depth += 1
        elif tok == "}":
            depth -= 1
        elif depth == 2:
            name = tok[1:-1]
            if EXPORT_NAME_RE.match(name):
                names.add(name)
    return names


def registered_names(root: str) -> tuple[dict[str, set[str]], set[str]]:
    """(module -> literal table names, global fallback name set)."""
    trt = os.path.join(root, "src", "trt")
    per_module: dict[str, set[str]] = {}
    global_names: set[str] = set()
    if not os.path.isdir(trt):
        return per_module, global_names
    # Tables by (file, var) and, for extern tables, by unique var name.
    tables: dict[tuple[str, str], set[str]] = {}
    var_files: dict[str, set[str]] = {}
    texts: dict[str, str] = {}
    for fname in sorted(os.listdir(trt)):
        if not fname.endswith(".cpp"):
            continue
        with open(os.path.join(trt, fname), encoding="utf-8",
                  errors="replace") as f:
            text = _strip_comments(f.read())
        texts[fname] = text
        for m in TABLE_RE.finditer(text):
            block = _brace_block(text, m.end() - 1)
            tables[(fname, m.group(1))] = table_entries(block)
            var_files.setdefault(m.group(1), set()).add(fname)
    for fname, text in texts.items():
        for m in REGISTER_RE.finditer(text):
            mod, var = norm_module(m.group(1)), m.group(2)
            if var == "nullptr":
                continue
            entries = tables.get((fname, var))
            if entries is None and len(var_files.get(var, ())) == 1:
                entries = tables.get((next(iter(var_files[var])), var))
            if entries:
                per_module.setdefault(mod, set()).update(entries)
    # Dynamic-table fallback: export-shaped string literals in bridges.
    for fname in sorted(os.listdir(trt)):
        if fname == "dynamic_api.cpp":
            continue  # synthesized != registered, by design
        if not (fname.startswith("bridge_") and
                fname.endswith((".cpp", ".h")) or fname.endswith(".inc")):
            continue
        text = texts.get(fname)
        if text is None:
            with open(os.path.join(trt, fname), encoding="utf-8",
                      errors="replace") as f:
                text = _strip_comments(f.read())
        for m in STRING_RE.finditer(text):
            if EXPORT_NAME_RE.match(m.group(1)):
                global_names.add(m.group(1))
    for names in per_module.values():
        global_names.update(names)
    return per_module, global_names


# ---------------------------------------------------------------- gaps --

def compute_gaps(root: str, snapshot_path: str):
    """Return (gaps, universe) as {class: {module: {symbol}}}."""
    per_module, global_names = registered_names(root)
    universe = {
        "spec": load_snapshot(snapshot_path),
        "abi": load_abi_universe(root),
    }
    gaps: dict[str, dict[str, set[str]]] = {}
    for cls, modules in universe.items():
        gaps[cls] = {}
        for mod, syms in modules.items():
            covered = per_module.get(mod, set())
            missing = {s for s in syms
                       if s not in covered and s not in global_names}
            if missing:
                gaps[cls][mod] = missing
    return gaps, universe


def gap_lines(gaps) -> list[str]:
    lines = []
    for cls in sorted(gaps):
        for mod in sorted(gaps[cls]):
            for sym in sorted(gaps[cls][mod]):
                lines.append(f"{cls}!{mod}!{sym}")
    return sorted(lines)


def load_baseline(path: str) -> set[str]:
    out: set[str] = set()
    if not os.path.isfile(path):
        return out
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                out.add(line)
    return out


BASELINE_HEADER = """\
# Unregistered-export baseline for the Wine-coverage inverse ratchet
# (tools/wine_coverage_ratchet.py, R2 2026-12-22).  One gap per line:
#   spec!<module>!<symbol>  Wine .spec export (tests/wine-exports.snapshot)
#                           with no builtin registration
#   abi!<module>!<symbol>   gen_abi_arity.inc name (Wine spec/header or
#                           vendor derived) with no builtin registration
# The check fails only on gaps NOT listed here; this file may shrink
# freely and may grow only by a reviewed regeneration:
#   python3 tools/wine_coverage_ratchet.py --write-baseline
# Sorted.  A gap means "not in the builtin registry" -- COM vtables,
# SYSTEM-route console DLLs and game-shipped native DLLs are outside
# this tool's view, and no line here claims a game does or does not boot.
"""

SNAPSHOT_HEADER = """\
# Wine .spec export snapshot for the coverage inverse ratchet
# (tools/wine_coverage_ratchet.py, R2 2026-12-22).  One export per
# line: <module>!<symbol>, sorted.  Parsed from the .spec files
# tools/gen_abi_entries.py caches in ~/.cache/tiramisu/wine-specs;
# only modules whose own spec was cached are included, so this is a
# true Wine-export list for the modules below and silent about the
# rest.  The cache has no Wine version stamp.  Regenerate (offline,
# from cache) with:
#   python3 tools/wine_coverage_ratchet.py --write-snapshot
# A refreshed snapshot that adds exports will fail the ratchet check
# until the new gaps are reviewed into the baseline.
"""


def write_baseline(path: str, gaps) -> int:
    lines = gap_lines(gaps)
    with open(path, "w", encoding="utf-8") as f:
        f.write(BASELINE_HEADER)
        for line in lines:
            f.write(line + "\n")
    return len(lines)


def write_snapshot(path: str, modules: dict[str, set[str]]) -> int:
    lines = sorted(f"{mod}!{sym}" for mod, syms in modules.items()
                   for sym in syms)
    with open(path, "w", encoding="utf-8") as f:
        f.write(SNAPSHOT_HEADER)
        f.write("# Modules: " + ", ".join(sorted(modules)) + "\n")
        for line in lines:
            f.write(line + "\n")
    return len(lines)


def report(gaps, universe, full: bool, out) -> None:
    for cls in sorted(universe):
        uni = sum(len(s) for s in universe[cls].values())
        gap = sum(len(s) for s in gaps[cls].values())
        pct = (100.0 * (uni - gap) / uni) if uni else 100.0
        print(f"  {cls}: universe={uni} modules={len(universe[cls])} "
              f"registered={uni - gap} unregistered={gap} "
              f"coverage={pct:.1f}%", file=out)
    per_dll: dict[str, dict[str, int]] = {}
    for cls in gaps:
        for mod, syms in gaps[cls].items():
            per_dll.setdefault(mod, {})[cls] = len(syms)
    ranked = sorted(per_dll.items(),
                    key=lambda kv: (-sum(kv[1].values()), kv[0]))
    shown = ranked if full else ranked[:25]
    if shown:
        print("  unregistered per DLL (top %d of %d):"
              % (len(shown), len(ranked)), file=out)
        for mod, counts in shown:
            parts = " ".join(f"{c}={counts.get(c, 0)}"
                             for c in sorted(universe))
            print(f"    {mod}: {parts} total={sum(counts.values())}",
                  file=out)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true",
                    help="check against baseline (default)")
    ap.add_argument("--full", action="store_true",
                    help="print per-DLL counts for every DLL")
    ap.add_argument("--write-baseline", action="store_true")
    ap.add_argument("--write-snapshot", action="store_true")
    ap.add_argument("--spec-dir", default=DEFAULT_SPEC_DIR)
    ap.add_argument("--root", default=ROOT)
    ap.add_argument("--baseline", default=None)
    ap.add_argument("--snapshot", default=None)
    args = ap.parse_args(argv)
    root = os.path.abspath(args.root)
    baseline = args.baseline or os.path.join(root, BASELINE_REL)
    snapshot = args.snapshot or os.path.join(root, SNAPSHOT_REL)

    if args.write_snapshot:
        modules = snapshot_from_cache(root, args.spec_dir)
        if not modules:
            print(f"wine-coverage: no cached specs for mapped modules "
                  f"in {args.spec_dir}; snapshot not written",
                  file=sys.stderr)
            return 2
        n = write_snapshot(snapshot, modules)
        print(f"wine-coverage: wrote {snapshot}: {n} exports, "
              f"{len(modules)} modules ({', '.join(sorted(modules))})")
        return 0

    gaps, universe = compute_gaps(root, snapshot)
    print("wine-coverage inverse ratchet "
          "(Wine universe minus builtin registry):")
    report(gaps, universe, args.full, sys.stdout)

    if args.write_baseline:
        n = write_baseline(baseline, gaps)
        print(f"wine-coverage: wrote {baseline}: {n} baseline gaps")
        return 0

    current = set(gap_lines(gaps))
    base = load_baseline(baseline)
    new = sorted(current - base)
    stale = sorted(base - current)
    if stale:
        print(f"  stale baseline lines: {len(stale)} "
              f"(gaps closed; regenerate to ratchet down)")
    if new:
        print(f"FAIL wine-coverage: {len(new)} NEW unregistered "
              f"export(s) beyond baseline:")
        for line in new[:50]:
            print(f"  + {line}")
        if len(new) > 50:
            print(f"  ... and {len(new) - 50} more")
        print("  Register the symbol(s), or review and regenerate: "
              "python3 tools/wine_coverage_ratchet.py --write-baseline")
        return 1
    print(f"OK wine-coverage: {len(current)} known unregistered "
          f"export(s), 0 new")
    return 0


if __name__ == "__main__":
    sys.exit(main())
