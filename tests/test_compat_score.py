#!/usr/bin/env python3
"""Offline unit tests for tools/compat_score.py."""

import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))
import compat_score  # noqa: E402


def build_minimal_pe64(imports: dict[str, list[str]]) -> bytes:
    """Construct a valid minimal PE32+ (x64) image with a real import directory."""
    # DOS header (0x80 bytes) + PE sig (4) + COFF (20) + Opt64 (240) + 1 section (40) = 0x1A8
    buf = bytearray(0x2000)
    buf[0:2] = b"MZ"
    pe_off = 0x80
    struct.pack_into("<I", buf, 0x3C, pe_off)
    buf[pe_off:pe_off + 4] = b"PE\x00\x00"
    coff = pe_off + 4
    struct.pack_into("<HHIIIHH", buf, coff, 0x8664, 1, 0, 0, 0, 240, 0x0022)
    opt = coff + 20
    struct.pack_into("<H", buf, opt, 0x20B)  # PE32+
    struct.pack_into("<I", buf, opt + 108, 16)  # NumberOfRvaAndSizes
    # Data directory[1] = Import Table at RVA 0x1000
    dd = opt + 112
    struct.pack_into("<II", buf, dd + 8, 0x1000, 0x400)
    # Section header: .rdata VA=0x1000 VSize=0x1000 RawSize=0x1000 RawPtr=0x1000
    sec = opt + 240
    buf[sec:sec + 8] = b".rdata\x00\x00"
    struct.pack_into("<IIIIIIHHI", buf, sec + 8, 0x1000, 0x1000, 0x1000, 0x1000, 0, 0, 0, 0, 0x40000040)
    # Build import descriptors at 0x1000, thunks at 0x1200, strings at 0x1500
    desc_off = 0x1000
    thunk_off = 0x1200
    str_off = 0x1500
    for dll_name, syms in imports.items():
        dll_rva = str_off
        b_dll = dll_name.encode("ascii") + b"\x00"
        buf[str_off:str_off + len(b_dll)] = b_dll
        str_off += (len(b_dll) + 3) & ~3
        oft_rva = thunk_off
        for sym in syms:
            hint_rva = str_off
            b_sym = b"\x00\x00" + sym.encode("ascii") + b"\x00"
            buf[str_off:str_off + len(b_sym)] = b_sym
            str_off += (len(b_sym) + 3) & ~3
            struct.pack_into("<Q", buf, thunk_off, hint_rva)
            thunk_off += 8
        struct.pack_into("<Q", buf, thunk_off, 0)
        thunk_off += 8
        struct.pack_into("<IIIII", buf, desc_off, oft_rva, 0, 0, dll_rva, oft_rva)
        desc_off += 20
    return bytes(buf)


class TestCompatScore(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cov = compat_score.load_runtime_coverage(REPO_ROOT)
        cls.clusters = compat_score.load_crash_clusters(REPO_ROOT)

    def test_runtime_coverage_loads_module_table(self):
        self.assertGreater(len(self.cov.module_routes), 100)
        self.assertGreater(len(self.cov.all_exported_symbols), 500)
        self.assertEqual(self.cov.classify("d3d11.dll", "D3D11CreateDevice"), "SYSTEM")
        self.assertEqual(self.cov.classify("mfplat.dll", "MFStartup"), "REAL")
        self.assertEqual(self.cov.classify("mfplat.dll", "MFUnknownExportXYZ"), "NAMED_SILENT")
        self.assertEqual(self.cov.classify("totally_missing_xyz.dll", "NoSuchFunc"), "MISSING")

    def test_pe64_scan_and_weighted_scoring(self):
        pe_bytes = build_minimal_pe64({
            "kernel32.dll": ["CreateFileW", "VirtualAlloc", "ExitProcess"],
            "d3d11.dll": ["D3D11CreateDevice"],
            "xinput1_4.dll": ["XInputGetState"],
            "nonexistent_drm.dll": ["CheckLicense"],
        })
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "SampleGame.exe"
            p.write_bytes(pe_bytes)
            rec = compat_score.scan_pe_imports(p)
            self.assertIsNotNone(rec)
            self.assertEqual(rec["bits"], 64)
            sc = compat_score.score_pe_imports(rec, self.cov)
            self.assertEqual(sc["total_symbols"], 6)
            self.assertEqual(sc["counts"]["MISSING"], 1)
            self.assertGreater(sc["weighted_coverage_pct"], 80.0)

    def test_directory_engine_and_blocker_detection(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "UnityPlayer.dll").write_bytes(b"MZ")
            (root / "mono-2.0-bdwgc.dll").write_bytes(b"MZ")
            (root / "fmod.dll").write_bytes(b"MZ")
            (root / "steam_api64.dll").write_bytes(b"MZ")
            det = compat_score.detect_from_directory(root)
            self.assertEqual(det["engine_family"], "unity-mono")
            self.assertIn("FMOD", det["middleware"])
            self.assertIn("Steamworks", det["middleware"])
            self.assertEqual(det["blockers"], [])
            # Add kernel anti-cheat marker -> must classify Unsupported-DRM
            (root / "start_protected_game.exe").write_bytes(b"MZ")
            det2 = compat_score.detect_from_directory(root)
            self.assertTrue(det2["blockers"])
            pred = compat_score.compute_prediction("TestAC", det2["engine_family"], dir_blockers=det2["blockers"])
            self.assertEqual(pred["predicted_rating"], "Unsupported-DRM")
            self.assertEqual(pred["predicted_score"], 0)

    def test_crash_clusters_mined_from_repo_logs(self):
        self.assertTrue(any("reflect_spirv" in c for c in self.clusters["godot4"]))
        self.assertTrue(any("Unity" in c for c in self.clusters["unity-mono"]))

    def test_catalog_mode_runs_offline_and_labels_predicted(self):
        with tempfile.TemporaryDirectory() as td:
            out_md = Path(td) / "pred.md"
            rc = compat_score.main(["--catalog", "--out", str(out_md)])
            self.assertEqual(rc, 0)
            txt = out_md.read_text(encoding="utf-8")
            self.assertIn("PREDICTED, NOT CONSOLE-VERIFIED", txt)
            self.assertIn("Geometry Dash", txt)
            self.assertIn("ULTRAKILL", txt)
            self.assertIn("Unsupported-DRM", txt)

    def test_catalog_report_scoring_claim_is_accurate(self):
        """Catalog mode must not claim to measure PE imports / bridge coverage."""
        with tempfile.TemporaryDirectory() as td:
            out_md = Path(td) / "pred.md"
            self.assertEqual(compat_score.main(["--catalog", "--out", str(out_md)]), 0)
            txt = out_md.read_text(encoding="utf-8")
            self.assertIn("Catalog mode", txt)
            self.assertIn("scan PE imports", txt)
            self.assertIn("engine-family", txt)
            self.assertIn("open engine/middleware gap", txt)
            self.assertIn("ProtonDB", txt)
            self.assertIn("RAM budget", txt)
            self.assertIn("DRM/anti-cheat", txt)
            # The stale "produced from src/trt/ bridge coverage" claim is gone.
            self.assertNotIn("from Tiramisu's", txt)
            self.assertNotIn("bridge coverage,", txt)

    def test_celeste_prediction_marks_packaging_regression(self):
        games = compat_score.json.loads(
            (REPO_ROOT / "data" / "compat-community-cache.json").read_text(encoding="utf-8")
        )["games"]
        celeste = next(g for g in games if g["title"] == "Celeste")
        status = celeste["console_proven_status"]
        self.assertIn("0.2.71.0", status)
        self.assertIn("blocked", status.lower())
        # The old playable result must not be presented as the current status.
        self.assertFalse(status.startswith("playable"))
        with tempfile.TemporaryDirectory() as td:
            out_md = Path(td) / "pred.md"
            self.assertEqual(compat_score.main(["--catalog", "--out", str(out_md)]), 0)
            row = next(
                line for line in out_md.read_text(encoding="utf-8").splitlines()
                if line.startswith("| Celeste |")
            )
            self.assertIn("0.2.71.0", row)
            self.assertNotIn("| playable (Tier S [XBOX], audio silent", row)

    def test_geometry_dash_lists_pe32_and_x64(self):
        games = compat_score.json.loads(
            (REPO_ROOT / "data" / "compat-community-cache.json").read_text(encoding="utf-8")
        )["games"]
        gd = next(g for g in games if g["title"] == "Geometry Dash")
        self.assertIn("PE32", gd["engine"])
        self.assertIn("x86", gd["bitness"])
        self.assertIn("x64", gd["bitness"])
        # Both architectures are tracked as open work, not just the x64 build.
        self.assertIn("pb-gd-pe32-x86-opcodes", gd["open_gap_ids"])


if __name__ == "__main__":
    unittest.main()
