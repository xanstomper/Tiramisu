#!/usr/bin/env python3
"""compat_score.py — Offline PREDICTED compatibility scoring for Tiramisu UWP.

Two scoring paths, both strictly offline (zero network calls at score time):

* PE mode (--pe / --game-dir) — parse PE32 / PE32+ static and delay-load imports
  (tools/pe_readiness.py, with an optional llvm-objdump fallback) and map each
  import to Tiramisu's route/impl status parsed from src/trt/module_table.cpp and
  the src/trt/ bridge sources (REAL / SYSTEM / NAMED_SILENT / STUB / MISSING),
  weighting critical APIs (graphics, audio init, file/thread/memory basics)
  higher. It also detects engine & middleware from directory/file signatures.

* Catalog mode (--catalog) — score the cached community catalog
  (data/compat-community-cache.json). Catalog mode does NOT scan PE imports or
  measure src/trt/ bridge coverage; it combines the engine-family baseline
  readiness, open engine/middleware gap penalties, the cached ProtonDB tier, the
  RAM budget, and DRM/anti-cheat blockers.

Both paths attach crash-signature clusters mined from the repo's real console
logs (tests/fixtures/logs/*) and telemetry triages
(docs/telemetry-triage-*.md), and both output a per-game PREDICTED rating:
        Likely | Possible | Unlikely | Unsupported-DRM
strictly separated from console-proven status (docs/title-matrix.md). A
prediction is never console proof.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))
import pe_readiness  # noqa: E402

CRITICAL_DLLS: Dict[str, Tuple[str, float]] = {
    # Graphics (weight 3.0)
    "d3d11.dll": ("graphics", 3.0),
    "dxgi.dll": ("graphics", 3.0),
    "d3d12.dll": ("graphics", 3.0),
    "d3d12core.dll": ("graphics", 3.0),
    "d3d9.dll": ("graphics", 3.0),
    "opengl32.dll": ("graphics", 3.0),
    "vulkan-1.dll": ("graphics", 3.0),
    "d3dcompiler_47.dll": ("graphics", 2.5),
    "d3dcompiler_43.dll": ("graphics", 2.5),
    # Audio (weight 2.5)
    "xaudio2_9.dll": ("audio", 2.5),
    "xaudio2_8.dll": ("audio", 2.5),
    "xaudio2_7.dll": ("audio", 2.5),
    "fmod.dll": ("audio", 2.5),
    "fmod64.dll": ("audio", 2.5),
    "fmodstudio.dll": ("audio", 2.5),
    "fmodex.dll": ("audio", 2.5),
    "openal32.dll": ("audio", 2.5),
    "soft_oal.dll": ("audio", 2.5),
    "aksoundengine.dll": ("audio", 2.5),
    "dsound.dll": ("audio", 2.0),
    "winmm.dll": ("audio", 2.0),
    # Core OS / file / thread / memory (weight 2.5)
    "kernel32.dll": ("core", 2.5),
    "kernelbase.dll": ("core", 2.5),
    "ntdll.dll": ("core", 2.5),
    "user32.dll": ("core", 2.5),
    "gdi32.dll": ("core", 2.0),
    "ole32.dll": ("core", 2.0),
    "combase.dll": ("core", 2.0),
    "advapi32.dll": ("core", 2.0),
    "shell32.dll": ("core", 1.8),
    "ucrtbase.dll": ("core", 2.0),
    "msvcrt.dll": ("core", 2.0),
    "msvcp140.dll": ("core", 2.0),
    "vcruntime140.dll": ("core", 2.0),
    "vcruntime140_1.dll": ("core", 2.0),
    # Input / platform (weight 2.0)
    "xinput1_4.dll": ("input", 2.0),
    "xinput1_3.dll": ("input", 2.0),
    "xinput9_1_0.dll": ("input", 2.0),
    "dinput8.dll": ("input", 2.0),
    "hid.dll": ("input", 2.0),
    "steam_api64.dll": ("platform", 2.0),
    "steam_api.dll": ("platform", 2.0),
    # Video (weight 1.5)
    "mfplat.dll": ("video", 1.5),
    "mfreadwrite.dll": ("video", 1.5),
    "bink2w64.dll": ("video", 1.5),
    "binkw64.dll": ("video", 1.5),
}

STATUS_SCORE: Dict[str, float] = {
    "REAL": 1.0,
    "SYSTEM": 1.0,
    "BUILTIN": 0.9,
    "NAMED_SILENT": 0.45,
    "STUB": 0.2,
    "MISSING": 0.0,
}


@dataclass
class RuntimeCoverage:
    module_routes: Dict[str, str] = field(default_factory=dict)
    symbol_impl: Dict[Tuple[str, str], str] = field(default_factory=dict)
    module_default_impl: Dict[str, str] = field(default_factory=dict)
    all_exported_symbols: Set[str] = field(default_factory=set)

    def classify(self, dll: str, sym: str) -> str:
        d = dll.lower()
        d_dll = d if (d.endswith(".dll") or d.endswith(".drv")) else (d + ".dll")
        if (d_dll, sym) in self.symbol_impl:
            return self.symbol_impl[(d_dll, sym)]
        if (d_dll, sym.lower()) in self.symbol_impl:
            return self.symbol_impl[(d_dll, sym.lower())]
        if d_dll.startswith("api-ms-win-crt-"):
            return "SYSTEM"
        if d_dll.startswith("api-ms-win-core-"):
            return "SYSTEM" if sym in self.all_exported_symbols else "BUILTIN"
        if d_dll in self.module_default_impl:
            return self.module_default_impl[d_dll]
        route = self.module_routes.get(d_dll)
        if route == "SYSTEM":
            return "SYSTEM"
        if route == "BUILTIN":
            return "REAL" if sym in self.all_exported_symbols else "BUILTIN"
        if route == "STUB":
            return "REAL" if sym in self.all_exported_symbols else "STUB"
        if sym in self.all_exported_symbols:
            return "REAL"
        return "MISSING"


def load_runtime_coverage(repo_root: Path = REPO_ROOT) -> RuntimeCoverage:
    cov = RuntimeCoverage()
    mt_path = repo_root / "src" / "trt" / "module_table.cpp"
    if mt_path.exists():
        text = mt_path.read_text(encoding="utf-8", errors="ignore")
        for m in re.finditer(r'\{\s*"([^"]+)"\s*,\s*TRT_ROUTE_(SYSTEM|BUILTIN|STUB)\s*\}', text):
            mod = m.group(1).lower()
            route = m.group(2)
            if mod not in cov.module_routes or route in ("BUILTIN", "SYSTEM"):
                cov.module_routes[mod] = route
        for m in re.finditer(
            r'\{\s*"([^"]+)"\s*,\s*(nullptr|"([^"]+)")\s*,\s*TRT_IMPL_(REAL|NAMED_SILENT|RECORDED|STUB)\s*\}',
            text,
        ):
            mod = m.group(1).lower()
            sym = m.group(3)
            impl = m.group(4)
            if sym is None:
                cov.module_default_impl[mod] = impl
            else:
                cov.symbol_impl[(mod, sym)] = impl
                cov.symbol_impl[(mod, sym.lower())] = impl

    trt_dir = repo_root / "src" / "trt"
    if trt_dir.exists():
        sym_re = re.compile(r'\{\s*"([A-Za-z0-9_?@#.$]+)"\s*,\s*\(void\s*\*\)')
        for cpp in trt_dir.glob("bridge_*.cpp"):
            try:
                content = cpp.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for m in sym_re.finditer(content):
                cov.all_exported_symbols.add(m.group(1))
    return cov


def scan_pe_imports(pe_path: Path) -> Optional[dict]:
    rec = pe_readiness.parse(str(pe_path))
    if rec is not None:
        return rec
    objdump = "/usr/lib/llvm-19/bin/llvm-objdump"
    if os.path.exists(objdump):
        try:
            proc = subprocess.run([objdump, "-p", str(pe_path)], capture_output=True, text=True, timeout=15, check=False)
            if proc.returncode == 0:
                syms = []
                cur_dll = None
                for line in proc.stdout.splitlines():
                    m_dll = re.search(r"DLL Name:\s+(\S+)", line)
                    if m_dll:
                        cur_dll = m_dll.group(1)
                        continue
                    m_sym = re.match(r"\s+[0-9a-fA-F]+\s+([A-Za-z0-9_?@#.$]+)", line)
                    if cur_dll and m_sym:
                        syms.append({"dll": cur_dll, "sym": m_sym.group(1), "kind": "import"})
                return {
                    "path": str(pe_path),
                    "bits": 64 if "pe32+" in proc.stdout.lower() else 32,
                    "imports": len({s["dll"].lower() for s in syms}),
                    "delay": 0, "delay_syms": 0, "delay_dlls": [],
                    "symbols": syms, "bound": False, "tls": False,
                }
        except Exception:
            pass
    return None


def score_pe_imports(pe_rec: dict, cov: RuntimeCoverage) -> dict:
    counts = {"REAL": 0, "SYSTEM": 0, "BUILTIN": 0, "NAMED_SILENT": 0, "STUB": 0, "MISSING": 0}
    weighted_sum = 0.0
    weighted_max = 0.0
    missing_critical: List[str] = []
    stub_critical: List[str] = []
    delay_total = 0
    for entry in pe_rec.get("symbols", []):
        dll = entry["dll"]
        sym = entry["sym"]
        if entry.get("kind") == "delay":
            delay_total += 1
        status = cov.classify(dll, sym)
        counts[status] = counts.get(status, 0) + 1
        _cat, weight = CRITICAL_DLLS.get(dll.lower(), ("other", 1.0))
        weighted_max += weight
        weighted_sum += weight * STATUS_SCORE.get(status, 0.0)
        if status == "MISSING" and weight >= 2.0 and len(missing_critical) < 25:
            missing_critical.append(f"{dll}!{sym}")
        elif status in ("STUB", "NAMED_SILENT") and weight >= 2.0 and len(stub_critical) < 25:
            stub_critical.append(f"{dll}!{sym} ({status})")
    total_syms = sum(counts.values())
    weighted_pct = round(100.0 * weighted_sum / weighted_max, 1) if weighted_max > 0 else 100.0
    return {
        "bits": pe_rec.get("bits", 64),
        "total_symbols": total_syms,
        "delay_symbols": delay_total,
        "counts": counts,
        "weighted_coverage_pct": weighted_pct,
        "missing_critical": missing_critical,
        "stub_critical": stub_critical,
    }


ENGINE_SIGNATURES: List[Tuple[str, str, List[str]]] = [
    ("unity-il2cpp", "Unity (IL2CPP)", ["gameassembly.dll"]),
    ("unity-mono", "Unity (Mono)", ["mono-2.0-bdwgc.dll", "mono.dll", "unityplayer.dll"]),
    ("ue5", "Unreal Engine 5", ["unrealengine", "engine/binaries/win64"]),
    ("ue4", "Unreal Engine 4", ["ue4prereqsetup_x64.exe", "physx3_x64.dll", "-win64-shipping.exe"]),
    ("godot4", "Godot 4", [".pck", "libgodot", "godot"]),
    ("godot3", "Godot 3", [".pck", "godot"]),
    ("gamemaker2", "GameMaker Studio 2", ["data.win", "audiogroup1.dat"]),
    ("cocos2dx", "Cocos2d-x", ["libcocos2d.dll", "libextensions.dll"]),
    ("fna-mono", "FNA / MonoGame (.NET 4.x)", ["fna.dll", "fna3d.dll", "faudio.dll"]),
    ("dotnet-coreclr", ".NET 6/8 CoreCLR", ["hostfxr.dll", "coreclr.dll", ".runtimeconfig.json"]),
    ("love2d", "Love2D (LuaJIT)", ["love.dll", "lua51.dll"]),
    ("source", "Source Engine", ["tier0.dll", "vstdlib.dll", "shaderapidx9.dll"]),
    ("heaps", "Heaps / HashLink", ["libhl.dll", "sdl.hdll", "openal.hdll"]),
    ("rpgmaker-nwjs", "RPG Maker (NW.js)", ["nw.dll", "nw_elf.dll"]),
    ("java-lwjgl", "Java / LWJGL", ["jvm.dll", "lwjgl64.dll", "desktop-1.0.jar"]),
]

MIDDLEWARE_SIGNATURES: Dict[str, List[str]] = {
    "FMOD": ["fmod.dll", "fmod64.dll", "fmodstudio.dll", "fmodex.dll"],
    "Wwise": ["aksoundengine.dll"],
    "OpenAL": ["openal32.dll", "soft_oal.dll"],
    "Bink": ["bink2w64.dll", "binkw64.dll", "binkw32.dll"],
    "CriWare": ["cri_ware_unity.dll", "cri_mana_vpx.dll"],
    "SDL2": ["sdl2.dll"],
    "Steamworks": ["steam_api64.dll", "steam_api.dll", "csteamworks.dll"],
    "EOS": ["eossdk-win64-shipping.dll"],
    "Galaxy": ["galaxy64.dll", "galaxy.dll"],
    "PhysX": ["physx3_x64.dll", "physxcommon_64.dll"],
}

BLOCKER_SIGNATURES: Dict[str, Tuple[str, List[str]]] = {
    "EasyAntiCheat": ("Kernel anti-cheat (EasyAntiCheat)", ["easyanticheat", "start_protected_game.exe"]),
    "BattlEye": ("Kernel anti-cheat (BattlEye)", ["battleye", "beclient_x64.dll"]),
    "Vanguard": ("Kernel anti-cheat (Riot Vanguard)", ["vgk.sys", "vgc.exe"]),
    "nProtect": ("Kernel anti-cheat (nProtect GameGuard)", ["gameguard", "gamemon.des"]),
    "Denuvo": ("Denuvo Anti-Tamper DRM", ["denuvo"]),
}


def detect_from_directory(game_dir: Path) -> dict:
    names: Set[str] = set()
    relpaths: List[str] = []
    pe_files: List[Path] = []
    for root, _dirs, files in os.walk(game_dir):
        for fn in files:
            low = fn.lower()
            names.add(low)
            full = Path(root) / fn
            rel = str(full.relative_to(game_dir)).replace("\\", "/").lower()
            relpaths.append(rel)
            if low.endswith((".exe", ".dll")):
                pe_files.append(full)
    engine_family, engine_label = "unknown", "Unknown"
    for fam, label, markers in ENGINE_SIGNATURES:
        if fam == "unity-il2cpp" and "gameassembly.dll" in names:
            engine_family, engine_label = fam, label
            break
        if fam == "unity-mono" and ("mono-2.0-bdwgc.dll" in names or "mono.dll" in names):
            engine_family, engine_label = fam, label
            break
        if any(m in names or any(m in rp for rp in relpaths) for m in markers):
            engine_family, engine_label = fam, label
            break
    middleware = [mw for mw, markers in MIDDLEWARE_SIGNATURES.items() if any(m in names for m in markers)]
    blockers = [desc for _k, (desc, markers) in BLOCKER_SIGNATURES.items() if any(any(m in rp for rp in relpaths) for m in markers)]
    return {"engine_family": engine_family, "engine_label": engine_label, "middleware": sorted(middleware), "blockers": blockers, "pe_files": pe_files}


def load_crash_clusters(repo_root: Path = REPO_ROOT) -> Dict[str, List[str]]:
    clusters: Dict[str, List[str]] = {k: [] for k in [
        "unity-mono", "unity-il2cpp", "godot3", "godot4", "gamemaker1",
        "gamemaker2", "cocos2dx", "fna-mono", "source", "love2d", "ue4",
        "java-lwjgl", "dotnet-coreclr",
    ]}
    log_dir = repo_root / "tests" / "fixtures" / "logs"
    if log_dir.exists():
        for lf in sorted(log_dir.glob("*.log")):
            txt = lf.read_text(encoding="utf-8", errors="ignore")
            if "reflect_spirv" in txt:
                clusters["godot4"].append(f"{lf.name}: SPIR-V shader reflection failure (reflect_spirv)")
            if "CorExitProcess" in txt or "UnityMain2" in txt:
                clusters["unity-mono"].append(f"{lf.name}: UnityMain2 / mscoree!CorExitProcess exit(1)")
            if "steam_api64.dll" in txt and "guest fault" in txt:
                clusters["unity-mono"].append(f"{lf.name}: steam_api64.dll / Steamworks guest fault")
    for tf in sorted((repo_root / "docs").glob("telemetry-triage-*.md")):
        txt = tf.read_text(encoding="utf-8", errors="ignore")
        if "Unity invalid handle" in txt:
            clusters["unity-mono"].append(f"{tf.name}: Unity invalid-handle cluster (7 records)")
            clusters["unity-il2cpp"].append(f"{tf.name}: Unity invalid-handle cluster (7 records)")
        if "exit 127" in txt.lower() or "exit-127" in txt.lower():
            clusters["unity-mono"].append(f"{tf.name}: Unity exit-127 startup cluster (ULTRAKILL Demo, Muck, ATLYSS)")
        if "GameMaker" in txt and "DwmEnableMMCSS" in txt:
            clusters["gamemaker1"].append(f"{tf.name}: GameMaker runner AV cluster (32 records)")
            clusters["gamemaker2"].append(f"{tf.name}: GameMaker runner AV cluster (32 records)")
        if "Half-Life PE32" in txt:
            clusters["source"].append(f"{tf.name}: PE32 host string-copy AV (8 records)")
        if "Buckshot Roulette" in txt:
            clusters["godot4"].append(f"{tf.name}: Godot 4 d3d11on12 device-path fault (Buckshot Roulette)")
        if "MSVCP140" in txt:
            clusters["unity-il2cpp"].append(f"{tf.name}: Missing host MSVCP140.DLL on Xbox Series S")
            clusters["ue4"].append(f"{tf.name}: Missing host MSVCP140.DLL on Xbox Series S")
    clusters["godot3"].append("Issue #31: OpenGL bridge missing glTexImage3D & GL 3.3 Core MSAA/UBO")
    clusters["cocos2dx"].append("Code audit (bridge_fmod.cpp:2854): FMOD Core 2.x C++ mangled playSound/ChannelControl missing")
    clusters["love2d"].append("Code audit (bridge_kernel32.cpp:8432): LuaJIT W^X write-back demote + OpenAL Soft EFX")
    clusters["fna-mono"].append("docs/known-issues.md: Mono facade packaging (fixed in tree) + FSB5 Vorbis gate off")
    clusters["java-lwjgl"].append("Issue #26: JDK HotSpot init TLS/TEB template gap on engine-created threads")
    clusters["dotnet-coreclr"].append("Code audit: .NET 6/8 CoreCLR hostfxr/coreclr requires DOTNET_EnableWriteXorExecute=1")
    return clusters


ENGINE_BASE_READINESS: Dict[str, int] = {
    "fna-mono": 88, "unity-il2cpp": 82, "custom-dx11": 78, "unity-mono": 74,
    "cocos2dx": 72, "gamemaker2": 72, "godot3": 70, "heaps": 72,
    "love2d": 66, "godot4": 64, "source": 62, "gamemaker1": 58,
    "ue4": 54, "custom-gl": 56, "java-lwjgl": 45, "dotnet-coreclr": 42,
    "rpgmaker-nwjs": 38, "ue5": 25, "unknown": 50,
}

PROTON_BONUS: Dict[str, int] = {
    "Native": 6, "Native/Platinum": 6, "Platinum": 5,
    "Native/Gold": 2, "Gold": 2, "Silver": -5, "Bronze": -15, "Borked": -40,
}


def compute_prediction(
    title: str, engine_family: str, drm: str = "unknown", anticheat: str = "none",
    ram_gb: int = 2, protondb_tier: str = "", open_gap_ids: Optional[List[str]] = None,
    skip_reason: Optional[str] = None, pe_score: Optional[dict] = None,
    dir_blockers: Optional[List[str]] = None, crash_clusters: Optional[Dict[str, List[str]]] = None,
    console_proven_status: str = "untested",
) -> dict:
    reasons: List[str] = []
    open_gaps = open_gap_ids or []
    clusters = (crash_clusters or {}).get(engine_family, [])
    ac_low = (anticheat or "").lower()
    drm_low = (drm or "").lower()
    has_hard_blocker = bool(skip_reason) or bool(dir_blockers) or any(
        k in ac_low for k in ("kernel", "easyanticheat", "battleye", "vanguard", "gameguard")
    ) or any(k in drm_low for k in ("denuvo", "steamstub", "always-online"))
    if has_hard_blocker:
        if skip_reason:
            reasons.append(skip_reason)
        for b in (dir_blockers or []):
            reasons.append(b)
        if not reasons:
            reasons.append(f"Unsupported DRM/anti-cheat: DRM={drm}, AntiCheat={anticheat}")
        return {
            "title": title, "predicted_rating": "Unsupported-DRM", "predicted_score": 0,
            "console_proven_status": console_proven_status, "reasons": reasons,
            "crash_clusters": clusters, "open_gap_ids": open_gaps,
        }
    score = float(ENGINE_BASE_READINESS.get(engine_family, 50))
    reasons.append(f"Engine family {engine_family} baseline={int(score)}")
    if pe_score is not None:
        imp_pct = pe_score["weighted_coverage_pct"]
        score = 0.55 * imp_pct + 0.45 * score
        reasons.append(f"PE{pe_score['bits']} weighted import coverage={imp_pct}% ({pe_score['total_symbols']} syms, {pe_score['counts']['MISSING']} missing, {pe_score['counts']['STUB']} stub)")
        if pe_score["missing_critical"]:
            score -= min(25.0, 5.0 * len(pe_score["missing_critical"]))
            reasons.append("Missing critical imports: " + ", ".join(pe_score["missing_critical"][:5]))
    if ram_gb > 5:
        score -= 25.0
        reasons.append(f"RAM requirement ({ram_gb} GB) exceeds 5 GB Xbox Dev Mode budget")
    elif ram_gb == 5:
        score -= 6.0
        reasons.append("RAM requirement (5 GB) is at the Xbox Dev Mode 5 GB ceiling")
    if protondb_tier:
        bonus = PROTON_BONUS.get(protondb_tier, 0)
        score += bonus
        reasons.append(f"ProtonDB={protondb_tier} ({bonus:+d})")
    if open_gaps:
        penalty = min(22.0, 4.5 * len(open_gaps))
        score -= penalty
        reasons.append(f"{len(open_gaps)} open gap(s): " + ", ".join(open_gaps[:4]))
    score = max(0.0, min(100.0, round(score, 1)))
    rating = "Likely" if score >= 70.0 else ("Possible" if score >= 50.0 else "Unlikely")
    return {
        "title": title, "predicted_rating": rating, "predicted_score": score,
        "console_proven_status": console_proven_status, "reasons": reasons,
        "crash_clusters": clusters, "open_gap_ids": open_gaps,
    }


def render_markdown_report(results: List[dict], cache_meta: dict) -> str:
    bt = chr(96)
    lines = [
        "# Tiramisu — Predicted Game Compatibility (Offline Scorer)",
        "",
        "> **IMPORTANT CAVEAT — PREDICTED, NOT CONSOLE-VERIFIED:**",
        "> Every rating below is a **static prediction** generated offline by",
        f"> {bt}tools/compat_score.py{bt}. Catalog mode scores the engine-family",
        "> baseline readiness, open engine/middleware gap penalties, the cached",
        "> ProtonDB tier, the RAM budget, and DRM/anti-cheat blockers. It does",
        f"> **not** scan PE imports or measure {bt}src/trt/{bt} bridge coverage",
        f"> (that import-level scan runs only for {bt}--pe{bt} / {bt}--game-dir{bt}).",
        f"> Community facts are cached in {bt}data/compat-community-cache.json{bt}.",
        "> **Only console-proven artifacts in",
        "> [docs/title-matrix.md](title-matrix.md) count as boots/playable.**",
        "",
        f"Generated from {bt}{cache_meta.get('collected_at', 'offline')}{bt} community cache ({len(results)} titles scored).",
        "",
        "## Summary counts (PREDICTED)",
        "",
    ]
    by_rating = {"Likely": 0, "Possible": 0, "Unlikely": 0, "Unsupported-DRM": 0}
    for r in results:
        by_rating[r["predicted_rating"]] = by_rating.get(r["predicted_rating"], 0) + 1
    lines.extend([
        "| Predicted Rating | Count | Meaning |",
        "|---|---:|---|",
        f"| **Likely** | {by_rating['Likely']} | High engine readiness & a proven engine family; realistic for a future release once listed gaps land (PREDICTED) |",
        f"| **Possible** | {by_rating['Possible']} | Engine path largely ready, but 2-4 engine/middleware gaps remain open (PREDICTED) |",
        f"| **Unlikely** | {by_rating['Unlikely']} | Major runtime/JIT/architecture gap (.NET 6 CoreCLR, NW.js/Chromium, JVM) — later release (PREDICTED) |",
        f"| **Unsupported-DRM** | {by_rating['Unsupported-DRM']} | Kernel anti-cheat, Denuvo, or SteamStub encrypted EXE — permanently unsupported (PREDICTED) |",
        "",
        "## Predicted Compatibility Table",
        "",
        "| Title | Engine | Arch | Graphics | Predicted | Score | Console-Proven Status | Open Gaps / Skip Reason |",
        "|---|---|---|---|---|---:|---|---|",
    ])
    rating_order = {"Likely": 0, "Possible": 1, "Unlikely": 2, "Unsupported-DRM": 3}
    ordered = sorted(results, key=lambda r: (rating_order.get(r["predicted_rating"], 9), -r["predicted_score"], r["title"]))
    for r in ordered:
        if r["predicted_rating"] == "Unsupported-DRM":
            gaps_or_skip = r["reasons"][0]
        else:
            gaps_or_skip = ", ".join(f"{bt}{g}{bt}" for g in r["open_gap_ids"]) or "None tracked"
        lines.append(
            f"| {r['title']} | {r.get('engine', '')} | {r.get('bitness', '?')} | "
            f"{ ', '.join(r.get('graphics_api', [])) } | **{r['predicted_rating']}** | "
            f"{r['predicted_score']:.0f} | {r['console_proven_status']} | {gaps_or_skip} |"
        )
    lines.extend([
        "",
        "## Regenerating this report",
        "",
        bt * 3 + "bash",
        "python3 tools/compat_score.py --catalog --out docs/compat-predicted.md",
        "python3 tools/compat_score.py --pe path/to/Game.exe",
        "python3 tools/compat_score.py --game-dir path/to/GameFolder",
        bt * 3,
        "",
    ])
    return "\n".join(lines)


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Offline predicted compatibility scorer for Tiramisu UWP")
    ap.add_argument("--pe", type=Path, help="Scan a single PE32/PE32+ binary")
    ap.add_argument("--game-dir", type=Path, help="Scan a game directory (PEs + engine/middleware signatures)")
    ap.add_argument("--title", type=str, default="", help="Optional game title for community cache lookup")
    ap.add_argument("--catalog", action="store_true", help="Score all titles in data/compat-community-cache.json")
    ap.add_argument("--cache", type=Path, default=REPO_ROOT / "data" / "compat-community-cache.json")
    ap.add_argument("--out", type=Path, help="Write Markdown report to this path (used with --catalog)")
    ap.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON output")
    args = ap.parse_args(argv)
    cov = load_runtime_coverage(REPO_ROOT)
    clusters = load_crash_clusters(REPO_ROOT)
    cache_data = json.loads(args.cache.read_text(encoding="utf-8")) if args.cache.exists() else {"games": []}
    cache_by_title = {g["title"].lower(): g for g in cache_data.get("games", [])}
    if args.catalog:
        results = []
        for g in cache_data.get("games", []):
            pred = compute_prediction(
                title=g["title"], engine_family=g["engine_family"], drm=g.get("drm", ""),
                anticheat=g.get("anticheat", "none"), ram_gb=g.get("ram_gb", 2),
                protondb_tier=g.get("protondb_tier", ""), open_gap_ids=g.get("open_gap_ids", []),
                skip_reason=g.get("skip_reason"), crash_clusters=clusters,
                console_proven_status=g.get("console_proven_status", "untested"),
            )
            pred["engine"] = g.get("engine", "")
            pred["bitness"] = g.get("bitness", "")
            pred["graphics_api"] = g.get("graphics_api", [])
            pred["sources"] = g.get("sources", [])
            results.append(pred)
        if args.out:
            args.out.write_text(render_markdown_report(results, cache_data), encoding="utf-8")
            print(f"Wrote {args.out} ({len(results)} titles)")
        if args.as_json:
            print(json.dumps(results, indent=2))
        elif not args.out:
            for r in results:
                print(f"[{r['predicted_rating']:15s}] {r['predicted_score']:5.1f}  {r['title']} ({r['console_proven_status']})")
        return 0
    if args.pe:
        pe_rec = scan_pe_imports(args.pe)
        if pe_rec is None:
            print(f"ERROR: {args.pe} is not a valid PE32/PE32+ file", file=sys.stderr)
            return 2
        pe_sc = score_pe_imports(pe_rec, cov)
        title = args.title or args.pe.stem
        cg = cache_by_title.get(title.lower(), {})
        pred = compute_prediction(
            title=title, engine_family=cg.get("engine_family", "unknown"),
            drm=cg.get("drm", "unknown"), anticheat=cg.get("anticheat", "none"),
            ram_gb=cg.get("ram_gb", 2), protondb_tier=cg.get("protondb_tier", ""),
            open_gap_ids=cg.get("open_gap_ids", []), skip_reason=cg.get("skip_reason"),
            pe_score=pe_sc, crash_clusters=clusters,
            console_proven_status=cg.get("console_proven_status", "untested"),
        )
        pred["pe_scan"] = pe_sc
        if args.as_json:
            print(json.dumps(pred, indent=2))
        else:
            print(f"{pred['title']}: PREDICTED={pred['predicted_rating']} ({pred['predicted_score']}/100) | Proven={pred['console_proven_status']}")
            for r in pred["reasons"]:
                print(f"  - {r}")
        return 0
    if args.game_dir:
        det = detect_from_directory(args.game_dir)
        exes = [p for p in det["pe_files"] if p.suffix.lower() == ".exe"]
        scan_targets = exes[:5] if exes else det["pe_files"][:5]
        merged_syms = []
        bits = 64
        for p in scan_targets:
            rec = scan_pe_imports(p)
            if rec:
                bits = rec.get("bits", bits)
                merged_syms.extend(rec.get("symbols", []))
        pe_sc = score_pe_imports({"bits": bits, "symbols": merged_syms}, cov) if merged_syms else None
        title = args.title or args.game_dir.name
        cg = cache_by_title.get(title.lower(), {})
        eng = det["engine_family"] if det["engine_family"] != "unknown" else cg.get("engine_family", "unknown")
        pred = compute_prediction(
            title=title, engine_family=eng, drm=cg.get("drm", "unknown"),
            anticheat=cg.get("anticheat", "none"), ram_gb=cg.get("ram_gb", 2),
            protondb_tier=cg.get("protondb_tier", ""), open_gap_ids=cg.get("open_gap_ids", []),
            skip_reason=cg.get("skip_reason"), pe_score=pe_sc, dir_blockers=det["blockers"],
            crash_clusters=clusters, console_proven_status=cg.get("console_proven_status", "untested"),
        )
        pred["detected"] = {"engine_family": det["engine_family"], "engine_label": det["engine_label"], "middleware": det["middleware"], "blockers": det["blockers"]}
        if pe_sc:
            pred["pe_scan"] = pe_sc
        if args.as_json:
            print(json.dumps(pred, indent=2))
        else:
            print(f"{pred['title']}: PREDICTED={pred['predicted_rating']} ({pred['predicted_score']}/100) | Engine={det['engine_label']} | Proven={pred['console_proven_status']}")
            for r in pred["reasons"]:
                print(f"  - {r}")
        return 0
    ap.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(main())
