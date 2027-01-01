#!/usr/bin/env python3
"""Fail-visible checks for a Tiramisu AppX/MSIX layout.

Xbox Dev Mode can report a successful install while leaving a 0 MB shell when
the package payload is incomplete, a referenced asset is missing, or a link
was dropped by the packer. This checker runs before signing and again on the
packed MSIX round-trip so those conditions fail in the build, not on a TV.

Checks:
  * the AppxManifest identity, target device family, application executable
    and every manifest asset reference;
  * the application executable is a real PE image of the manifest
    architecture and a GUI subsystem image;
  * referenced PNG assets are readable images, not zero-byte or corrupt files;
  * the package tree contains no symlinks (makemsix drops them);
  * the package tree contains no zero-byte files;
  * optionally, mono/4.5 holds the real framework facades.

Exit 0 = pass, 6 = fail. A missing optional manifest is skipped unless
--require-manifest is passed; --manifest selects a manifest outside the
package tree (used while build-host stages the layout).
"""

import argparse
import os
import re
import struct
import sys
import xml.etree.ElementTree as ET

VERSION_RE = re.compile(r"^\d+\.\d+\.\d+\.\d+$")
ASSET_ATTRS = {
    "Logo",
    "Square150x150Logo",
    "Square44x44Logo",
    "Square310x310Logo",
    "Wide310x150Logo",
    "Image",
}
PE_TARGETS = {
    "x64": (0x8664, 0x20B),
    "x86": (0x014C, 0x10B),
    "arm64": (0xAA64, 0x20B),
}
MONO_FACADES = ("mscorlib", "System", "System.Core", "System.Xml")


def _local(tag):
    return tag.rsplit("}", 1)[-1]


def _relative(value):
    value = value.strip()
    lower = value.lower()
    for prefix in ("ms-appx:///", "ms-appx://"):
        if lower.startswith(prefix):
            value = value[len(prefix):]
            break
    value = value.replace("\\", "/")
    if not value or value.startswith("/"):
        raise ValueError(f"not a package-relative path: {value!r}")
    if any(part in ("", ".", "..") for part in value.split("/")):
        raise ValueError(f"unsafe package path: {value!r}")
    return value


def _check_regular(package_dir, relative, errors):
    path = os.path.join(package_dir, relative)
    if os.path.islink(path):
        errors.append(
            f"{relative} is a symlink (makemsix drops links; copy with -L)")
    elif not os.path.exists(path):
        errors.append(f"{relative} is missing")
    elif not os.path.isfile(path):
        errors.append(f"{relative} is not a regular file")
    elif os.path.getsize(path) == 0:
        errors.append(f"{relative} is zero bytes")
    return path


def _check_png(package_dir, relative, errors):
    path = os.path.join(package_dir, relative)
    try:
        with open(path, "rb") as handle:
            header = handle.read(24)
    except OSError as exc:
        errors.append(f"{relative} cannot be read: {exc}")
        return
    if len(header) < 24 or header[:8] != b"\x89PNG\r\n\x1a\n":
        errors.append(f"{relative} is not a PNG")
        return
    if header[12:16] != b"IHDR":
        errors.append(f"{relative} has no PNG IHDR")
        return
    width = struct.unpack(">I", header[16:20])[0]
    height = struct.unpack(">I", header[20:24])[0]
    if width == 0 or height == 0:
        errors.append(f"{relative} is a zero-sized PNG")


def _check_pe(package_dir, relative, architecture, errors):
    path = os.path.join(package_dir, relative)
    try:
        with open(path, "rb") as handle:
            data = handle.read(0x200)
    except OSError as exc:
        errors.append(f"{relative} cannot be read: {exc}")
        return
    if len(data) < 0x40 or data[:2] != b"MZ":
        errors.append(f"{relative} is not a PE image")
        return
    offset = struct.unpack_from("<I", data, 0x3C)[0]
    if offset + 24 + 70 > len(data) or data[offset:offset + 4] != b"PE\0\0":
        errors.append(f"{relative} has a broken PE header")
        return
    machine = struct.unpack_from("<H", data, offset + 4)[0]
    magic = struct.unpack_from("<H", data, offset + 24)[0]
    subsystem = struct.unpack_from("<H", data, offset + 24 + 68)[0]
    target = PE_TARGETS.get(architecture)
    if target is not None:
        want_machine, want_magic = target
        if machine != want_machine:
            errors.append(
                f"{relative} is machine 0x{machine:04x}, manifest says "
                f"{architecture} (0x{want_machine:04x})")
        if magic != want_magic:
            errors.append(
                f"{relative} has optional-header magic 0x{magic:04x}, "
                f"expected 0x{want_magic:04x} for {architecture}")
    if subsystem != 2:
        errors.append(
            f"{relative} is subsystem {subsystem}, expected 2 (GUI)")


def _manifest_assets(root):
    assets = []
    for element in root.iter():
        for name, value in element.attrib.items():
            if _local(name) in ASSET_ATTRS and value:
                assets.append(value)
    return assets


def _check_manifest(package_dir, manifest_path, errors, skip_assets):
    try:
        root = ET.parse(manifest_path).getroot()
    except (OSError, ET.ParseError) as exc:
        errors.append(f"cannot parse {manifest_path}: {exc}")
        return

    if _local(root.tag) != "Package":
        errors.append(f"{manifest_path} root is not <Package>")

    identity = root.find("{*}Identity")
    architecture = ""
    if identity is None:
        errors.append("manifest has no <Identity>")
    else:
        name = identity.get("Name")
        publisher = identity.get("Publisher")
        version = identity.get("Version")
        architecture = identity.get("ProcessorArchitecture") or ""
        if not name:
            errors.append("manifest Identity has no Name")
        if not publisher:
            errors.append("manifest Identity has no Publisher")
        if not version:
            errors.append("manifest Identity has no Version")
        elif not VERSION_RE.match(version):
            errors.append(
                f"manifest Identity Version {version!r} is not four numbers")
        else:
            if any(int(part) > 65535 for part in version.split(".")):
                errors.append(f"manifest Identity Version {version!r} out of range")
        if architecture not in PE_TARGETS:
            errors.append(
                f"manifest ProcessorArchitecture {architecture!r} is not "
                f"one of {', '.join(sorted(PE_TARGETS))}")

    dependencies = root.find("{*}Dependencies")
    if dependencies is None or not dependencies.findall("{*}TargetDeviceFamily"):
        errors.append("manifest has no TargetDeviceFamily")

    applications = root.findall("{*}Applications/{*}Application")
    if not applications:
        errors.append("manifest has no <Application>")

    for application in applications:
        executable = application.get("Executable")
        if not executable:
            errors.append("manifest <Application> has no Executable")
        else:
            try:
                relative = _relative(executable)
            except ValueError as exc:
                errors.append(str(exc))
            else:
                _check_regular(package_dir, relative, errors)
                if architecture in PE_TARGETS:
                    _check_pe(package_dir, relative, architecture, errors)

        visuals = application.find("{*}VisualElements")
        if visuals is None:
            errors.append("manifest <Application> has no VisualElements")
        else:
            splash = visuals.find("{*}SplashScreen")
            if splash is not None and not splash.get("Image"):
                errors.append("manifest SplashScreen has no Image")

    if not skip_assets:
        for asset in _manifest_assets(root):
            if asset.lower().startswith(("http://", "https://")):
                continue
            try:
                relative = _relative(asset)
            except ValueError as exc:
                errors.append(str(exc))
                continue
            _check_regular(package_dir, relative, errors)
            if relative.lower().endswith(".png"):
                _check_png(package_dir, relative, errors)


def _check_tree(package_dir, errors):
    for here, dirs, files in os.walk(package_dir, followlinks=False):
        for name in list(dirs) + files:
            path = os.path.join(here, name)
            if os.path.islink(path):
                relative = os.path.relpath(path, package_dir).replace(os.sep, "/")
                errors.append(
                    f"{relative} is a symlink (makemsix drops links; copy with -L)")
        dirs[:] = [
            name for name in dirs
            if not os.path.islink(os.path.join(here, name))
        ]
        for name in files:
            path = os.path.join(here, name)
            if os.path.islink(path) or not os.path.isfile(path):
                continue
            if os.path.getsize(path) == 0:
                relative = os.path.relpath(path, package_dir).replace(os.sep, "/")
                errors.append(f"{relative} is zero bytes")


def _check_mono(package_dir, errors):
    mono = os.path.join(package_dir, "mono")
    profile = os.path.join(mono, "4.5")
    if not os.path.isdir(profile):
        errors.append("mono/4.5 is missing (no Mono framework in the package)")
        return
    for assembly in MONO_FACADES:
        relative = f"mono/4.5/{assembly}.dll"
        path = os.path.join(package_dir, relative)
        if os.path.islink(path):
            errors.append(f"{relative} is a symlink")
            continue
        if not os.path.isfile(path):
            errors.append(f"{relative} is missing")
            continue
        size = os.path.getsize(path)
        if size < 65536:
            errors.append(
                f"{relative} is {size} bytes (expected > 65536: truncated copy)")


def validate(package_dir, manifest_path=None, require_manifest=False,
             require_mono=False, skip_assets=False):
    errors = []
    if not os.path.isdir(package_dir):
        return [f"{package_dir} is not a directory"]

    if manifest_path is None:
        manifest_path = os.path.join(package_dir, "AppxManifest.xml")
    if os.path.isfile(manifest_path):
        _check_manifest(package_dir, manifest_path, errors, skip_assets)
    elif require_manifest or manifest_path != os.path.join(
            package_dir, "AppxManifest.xml"):
        errors.append(f"manifest {manifest_path} is missing")

    _check_tree(package_dir, errors)
    if require_mono:
        _check_mono(package_dir, errors)
    return errors


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("package_dir")
    parser.add_argument("--manifest", default=None,
                        help="manifest path outside package_dir")
    parser.add_argument("--require-manifest", action="store_true")
    parser.add_argument("--require-mono", action="store_true")
    parser.add_argument("--skip-assets", action="store_true")
    args = parser.parse_args(argv)

    errors = validate(
        args.package_dir,
        manifest_path=args.manifest,
        require_manifest=args.require_manifest,
        require_mono=args.require_mono,
        skip_assets=args.skip_assets)
    if errors:
        for error in errors:
            print(f"FAIL package layout: {error}", file=sys.stderr)
        return 6
    print(f"OK package layout: {args.package_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
