#!/usr/bin/env python3
"""Offline tests for tools/check_package_layout.py.

The checker is the packaging side of issue #15: a package that looks installed
but carries a missing manifest asset, a zero-byte file, or a link that makemsix
dropped must fail here, not as a 0 MB shell on the console.

    python3 -m unittest tests/py_tools/test_package_layout.py
"""

import contextlib
import io
import os
import shutil
import struct
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools")
sys.path.insert(0, TOOLS)

import check_package_layout as checker  # noqa: E402

MANIFEST = """<?xml version="1.0" encoding="utf-8"?>
<Package
  xmlns="http://schemas.microsoft.com/appx/manifest/foundation/windows10"
  xmlns:uap="http://schemas.microsoft.com/appx/manifest/uap/windows10"
  IgnorableNamespaces="uap">
  <Identity Name="Xan.Tiramisu" Publisher="CN=TiramisuDev"
            Version="{version}" ProcessorArchitecture="{arch}" />
  <Properties>
    <DisplayName>Tiramisu</DisplayName>
    <PublisherDisplayName>TiramisuDev</PublisherDisplayName>
    <Logo>Assets\\StoreLogo.png</Logo>
  </Properties>
  <Dependencies>
    <TargetDeviceFamily Name="Windows.Universal" MinVersion="10.0.19041.0"
                        MaxVersionTested="10.0.22621.0" />
  </Dependencies>
  <Applications>
    <Application Id="App" Executable="tiramisu.exe" EntryPoint="tiramisu.App">
      <uap:VisualElements DisplayName="Tiramisu"
        Square150x150Logo="Assets\\Square150x150Logo.png"
        Square44x44Logo="Assets\\Square44x44Logo.png">
        <uap:SplashScreen Image="Assets\\SplashScreen.png" />
      </uap:VisualElements>
    </Application>
  </Applications>
</Package>
"""


def write_png(path, width=4, height=4):
    header = (b"\x89PNG\r\n\x1a\n" + struct.pack(">I", 13) + b"IHDR"
              + struct.pack(">II", width, height)
              + b"\x08\x06\x00\x00\x00")
    with open(path, "wb") as handle:
        handle.write(header)


def write_pe(path, machine=0x8664, magic=0x20B, subsystem=2):
    data = bytearray(0x200)
    data[0:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x80)
    data[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<H", data, 0x84, machine)
    struct.pack_into("<H", data, 0x98, magic)
    struct.pack_into("<H", data, 0x98 + 68, subsystem)
    with open(path, "wb") as handle:
        handle.write(data)


def write_manifest(path, version="0.2.72.0", arch="x64"):
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(MANIFEST.format(version=version, arch=arch))


class PackageLayoutTest(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="package-layout-")
        self.layout = os.path.join(self.root, "layout")
        os.makedirs(os.path.join(self.layout, "Assets"))
        write_manifest(os.path.join(self.layout, "AppxManifest.xml"))
        write_pe(os.path.join(self.layout, "tiramisu.exe"))
        for name in ("StoreLogo", "Square150x150Logo",
                     "Square44x44Logo", "SplashScreen"):
            write_png(os.path.join(self.layout, "Assets", name + ".png"))

    def tearDown(self):
        shutil.rmtree(self.root, ignore_errors=True)

    def errors(self, **kwargs):
        return checker.validate(self.layout, **kwargs)

    def test_complete_layout_passes(self):
        self.assertEqual(self.errors(), [])

    def test_missing_manifest_asset_is_named(self):
        os.remove(os.path.join(self.layout, "Assets", "Square44x44Logo.png"))
        errors = self.errors()
        self.assertTrue(any("Square44x44Logo.png is missing" in e for e in errors),
                        errors)

    def test_symlink_is_rejected(self):
        target = os.path.join(self.layout, "Assets", "StoreLogo.png")
        link = os.path.join(self.layout, "Assets", "linked.png")
        os.symlink(target, link)
        errors = self.errors()
        self.assertTrue(any("linked.png is a symlink" in e for e in errors),
                        errors)

    def test_zero_byte_file_is_rejected(self):
        open(os.path.join(self.layout, "empty.bin"), "wb").close()
        errors = self.errors()
        self.assertTrue(any("empty.bin is zero bytes" in e for e in errors),
                        errors)

    def test_wrong_architecture_executable_is_rejected(self):
        write_pe(os.path.join(self.layout, "tiramisu.exe"),
                 machine=0x014C, magic=0x10B)
        errors = self.errors()
        self.assertTrue(any("machine 0x014c" in e for e in errors), errors)

    def test_non_gui_executable_is_rejected(self):
        write_pe(os.path.join(self.layout, "tiramisu.exe"), subsystem=3)
        errors = self.errors()
        self.assertTrue(any("expected 2 (GUI)" in e for e in errors), errors)

    def test_missing_executable_is_rejected(self):
        os.remove(os.path.join(self.layout, "tiramisu.exe"))
        errors = self.errors()
        self.assertTrue(any("tiramisu.exe is missing" in e for e in errors),
                        errors)

    def test_bad_version_is_rejected(self):
        write_manifest(os.path.join(self.layout, "AppxManifest.xml"),
                       version="1.2.3")
        errors = self.errors()
        self.assertTrue(any("four numbers" in e for e in errors), errors)

    def test_corrupt_png_is_rejected(self):
        with open(os.path.join(self.layout, "Assets", "SplashScreen.png"),
                  "wb") as handle:
            handle.write(b"not a png")
        errors = self.errors()
        self.assertTrue(any("SplashScreen.png is not a PNG" in e for e in errors),
                        errors)

    def test_require_mono_accepts_real_facades(self):
        profile = os.path.join(self.layout, "mono", "4.5")
        os.makedirs(profile)
        for name in checker.MONO_FACADES:
            with open(os.path.join(profile, name + ".dll"), "wb") as handle:
                handle.write(b"\0" * 70000)
        self.assertEqual(self.errors(require_mono=True), [])

    def test_require_mono_rejects_truncated_facade(self):
        profile = os.path.join(self.layout, "mono", "4.5")
        os.makedirs(profile)
        for name in checker.MONO_FACADES:
            size = 1000 if name == "System" else 70000
            with open(os.path.join(profile, name + ".dll"), "wb") as handle:
                handle.write(b"\0" * size)
        errors = self.errors(require_mono=True)
        self.assertTrue(any("System.dll is 1000 bytes" in e for e in errors),
                        errors)

    def test_missing_manifest_fails_when_required(self):
        os.remove(os.path.join(self.layout, "AppxManifest.xml"))
        errors = self.errors(require_manifest=True)
        self.assertTrue(any("AppxManifest.xml is missing" in e for e in errors),
                        errors)

    def test_cli_exit_codes(self):
        out = io.StringIO()
        err = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            self.assertEqual(checker.main([self.layout]), 0)
        self.assertIn("OK package layout:", out.getvalue())
        os.remove(os.path.join(self.layout, "tiramisu.exe"))
        out = io.StringIO()
        err = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            self.assertEqual(checker.main([self.layout]), 6)
        self.assertIn("FAIL package layout: tiramisu.exe is missing",
                      err.getvalue())
        self.assertNotIn("FAIL package layout:", out.getvalue())

    def test_build_and_pack_use_the_shared_checker(self):
        for script in ("build-host.sh", "pack.sh"):
            with open(os.path.join(TOOLS, script), encoding="utf-8") as handle:
                text = handle.read()
            self.assertIn("check_package_layout.py", text, script)
            self.assertIn("check_mono_layout.sh", text, script)


if __name__ == "__main__":
    unittest.main()
