from dataclasses import dataclass
from pathlib import Path
import difflib
import io
import json
import os
import re
import subprocess
import time

from .engine import Engine, EngineError, WRITE, clean
from .settings import HOME, atomic_json

SOURCE_ROOTS = {"src", "docs", "tests", "tools", "apps", "package"}
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hpp", ".py", ".md", ".ts", ".tsx", ".toml", ".xml", ".sh", ".inl", ".cs", ".txt"}
SENSITIVE = re.compile(r"(^|[._-])(auth|credential|credentials|secret|secrets|private|password|token|key)([._-]|$)", re.I)
DOCS = {
    "compatibility": ("COMPATIBILITY.md", "docs/support-matrix.md", "docs/title-matrix.md"),
    "graphics": ("src/trt/bridge_d3d.cpp", "src/trt/bridge_dwmapi.cpp", "src/trt/bridge_d3d12.cpp", "src/trt/bridge_vulkan.cpp", "src/trt/bridge_opengl32.cpp"),
    "apis": ("src/trt/apiset.cpp", "src/trt/bridge_ntdll.cpp", "src/trt/bridge_kernel32.cpp", "src/trt/bridge_user32.cpp"),
    "runtime": ("src/trt/pe_loader.cpp", "src/trt/x86_exec.cpp", "src/trt/x86_jit.cpp", "docs/pe32-execution-report.md"),
    "filesystem": ("src/trt/vfs.cpp", "src/host/game_library.cpp", "src/host/usb_storage.cpp"),
}


@dataclass(frozen=True)
class Tool:
    description: str
    parameters: dict
    read_only: bool = True


TOOLS = {
    "steam_status": Tool("Read Steam link and download state from Tiramisu", {}),
    "steam_library": Tool("Read the signed-in console's Steam library (approval required)", {}, False),
    "install_steam_game": Tool("Request an authorized Steam download on the console (approval required)", {"appid": "Numeric Steam App ID"}, False),
    "engine_status": Tool("Read the real Tiramisu engine lifecycle status", {}),
    "list_games": Tool("List installations discovered by the console", {}),
    "render_status": Tool("Read actual render counters and guest memory statistics", {}),
    "diagnose_launch": Tool("Read launch checkpoints, faults and observed API calls", {}),
    "read_logs": Tool("Read the last bounded page of console logs (private, requires approval)", {}, False),
    "read_source": Tool("Read a bounded UTF-8 excerpt of a source file in the workspace", {"path": "Repository-relative source path"}),
    "search_source": Tool("Look for a literal phrase in tracked source and document names", {"query": "Literal search phrase"}),
    "analyze_pe": Tool("Inspect the static imports and architecture of a local Windows executable", {"path": "Repository-relative .exe or .dll path"}),
    "game_profile": Tool("Read a registered game's profile (private, requires approval)", {"game": "Exact installed game name"}, False),
    "set_engine_option": Tool("Set an allowlisted console preference (approval required)", {"field": "Preference key", "value": "Value as a string"}, False),
    "set_game_input": Tool("Configure an installed game's input mode (approval required)", {"game": "Installed game", "value": "auto, controller, kbm or pad2kbm"}, False),
    "engine_config": Tool("Read current console config (private, requires approval)", {}, False),
    "launch_game": Tool("Request an installed game launch (approval required)", {"game": "Exact installed game name"}, False),
    "rescan_games": Tool("Ask the console to rescan installations (approval required)", {}, False),
    "stop_game": Tool("Ask the console to end the current guest (approval required)", {}, False),
    "run_checks": Tool("Run the fixed compatibility test suite (approval required)", {}, False),
    "build_host": Tool("Run the fixed UWP host build into the workspace's private output (approval required)", {}, False),
    "propose_edit": Tool("Propose replacing one exact snippet of a tracked source file", {"path": "Tracked source path", "before": "Exact unique snippet", "after": "Proposed replacement"}, False),
}
ENGINE_TOOLS = {
    "steam_status": "steam", "steam_library": "steam-library", "install_steam_game": "steam-install",
    "set_engine_option": "settings-set", "set_game_input": "game-input",
    "engine_status": "status", "list_games": "games", "render_status": "graphics", "read_logs": "logs",
    "launch_game": "launch", "rescan_games": "rescan", "stop_game": "stop",
    "engine_config": "settings", "game_profile": "profile",
}
TARGETS = {"run_checks": ["bash", "tools/build-test.sh"], "build_host": ["bash", "tools/build-host.sh", "out-agent"]}


class Toolset:
    def __init__(self, root, engine, mode, audit=None):
        self.root = Path(root).expanduser().resolve()
        self.engine: Engine = engine
        self.mode = mode if mode in {"assist", "execute"} else "observe"
        self.audit = audit or (lambda *args: None)

    def source(self, path, *, pe=False):
        relative = Path(path)
        resolved = (self.root / relative).resolve()
        if not resolved.is_relative_to(self.root) or relative.is_absolute() or ".." in relative.parts:
            raise ValueError("Path must remain inside the workspace")
        path = resolved.relative_to(self.root)
        if any(part.startswith(".") or SENSITIVE.search(part) for part in path.parts):
            raise ValueError("Private paths are outside tool scope")
        if pe:
            if path.suffix.lower() not in {".exe", ".dll"}:
                raise ValueError("Select a Windows executable or DLL")
        elif (len(path.parts) > 1 and path.parts[0] not in SOURCE_ROOTS) or path.suffix.lower() not in SOURCE_SUFFIXES:
            raise ValueError("Select a repository source or documentation file")
        return resolved

    def tracked(self):
        command = subprocess.run(["git", "ls-files", "-z"], cwd=self.root, capture_output=True, timeout=5)
        if command.returncode:
            raise ValueError("Workspace must be a Git checkout")
        return command.stdout.decode("utf-8", "replace").strip("\x00").split("\x00")[:40000]

    def excerpt(self, path):
        with path.open("rb") as f:
            data = f.read(12_001)
        if b"\0" in data:
            raise ValueError("This file is not plain text")
        return clean(data[:12000].decode("utf-8", "replace")) + ("\n[excerpt truncated]" if len(data) > 12000 else "")

    def diagnostics(self):
        result = {}
        for name in ("status", "checkpoint", "fault", "api-tail", "graphics"):
            try:
                result[name] = self.engine.call(name)
            except EngineError as exc:
                result[name] = {"unavailable": str(exc)}
        return result

    def search(self, query):
        output = []
        if not 2 <= len(query) <= 120:
            raise ValueError("Search phrase must contain 2–120 characters")
        bytes_remaining = 8 << 20
        for name in self.tracked():
            try:
                path = self.source(name)
                size = path.stat().st_size
                if bytes_remaining <= 0:
                    break
                if size > min(512_000, bytes_remaining):
                    continue
                bytes_remaining -= size
                with path.open(encoding="utf-8", errors="replace") as f:
                    for number, line in enumerate(f, 1):
                        if query.casefold() in line.casefold():
                            output.append(f"{name}:{number}: {clean(line.strip()[:250])}")
                            if len(output) == 32:
                                return output
            except (OSError, ValueError):
                continue
        return output

    def analyze(self, path):
        import pefile
        if path.stat().st_size > 128 << 20:
            raise ValueError("PE analysis is limited to 128 MiB")
        try:
            with path.open("rb") as f:
                data = f.read((128 << 20) + 1)
            if len(data) > 128 << 20:
                raise ValueError("PE analysis is limited to 128 MiB")
            image = pefile.PE(data=data, fast_load=True)
            try:
                image.parse_data_directories(directories=[1, 13])
                out = {}
                for name in ("DIRECTORY_ENTRY_IMPORT", "DIRECTORY_ENTRY_DELAY_IMPORT"):
                    out[name] = [{"dll": entry.dll.decode(errors="replace"),
                                  "symbols": [x.name.decode(errors="replace") if x.name else f"ordinal:{x.ordinal}"
                                              for x in entry.imports[:50]]}
                                 for entry in getattr(image, name, [])[:60]]
                return {"architecture": {0x14c: "x86", 0x8664: "x64", 0xaa64: "ARM64"}.get(
                    image.FILE_HEADER.Machine, hex(image.FILE_HEADER.Machine)), "imports": out,
                    "evidence": "Static imports, up to 60 libraries and 50 symbols per library per import table"}
            finally:
                image.close()
        except pefile.PEFormatError as exc:
            raise ValueError("Unrecognized or malformed Windows executable") from exc

    def proposal(self, path, before, after):
        file = self.source(path)
        path = file.relative_to(self.root).as_posix()
        if path not in self.tracked() or not before or before == after or len(before) + len(after) > 16000:
            raise ValueError("Proposal requires one changed, bounded snippet in a tracked file")
        if file.stat().st_size > 512_000:
            raise ValueError("Edited source must be smaller than 512 KiB")
        original = file.read_bytes()
        text = original.decode("utf-8")
        if text.count(before) != 1:
            raise ValueError("Original snippet must occur exactly once")
        replacement = text.replace(before, after, 1)
        diff = "".join(difflib.unified_diff(text.splitlines(True), replacement.splitlines(True),
                                           fromfile=f"a/{path}", tofile=f"b/{path}"))
        return file, original, replacement.encode(), diff

    def apply_proposal(self, file, original, replacement):
        relative = file.relative_to(self.root)
        if self.source(str(relative)) != file or file.read_bytes() != original:
            raise ValueError("Source changed after the preview. Request a new proposal.")
        import tempfile
        fd, temp = tempfile.mkstemp(dir=file.parent)
        try:
            with os.fdopen(fd, "wb") as stream:
                stream.write(replacement)
            os.chmod(temp, file.stat().st_mode & 0o777)
            os.replace(temp, file)
        finally:
            Path(temp).unlink(missing_ok=True)

    def invoke(self, name, arguments):
        tool = TOOLS.get(name)
        if not tool or not isinstance(arguments, dict) or arguments.keys() != tool.parameters.keys():
            raise ValueError("Tool name or arguments are invalid")
        if not all(isinstance(v, str) and len(v) <= 16000 for v in arguments.values()):
            raise ValueError("Expected bounded string tool arguments")
        if not tool.read_only and self.mode == "observe":
            raise ValueError("Observe mode allows public read-only tools")
        if self.mode == "assist" and (name in TARGETS or ENGINE_TOOLS.get(name) in WRITE):
            raise ValueError("Engine actions and builds require Execute mode")
        if name in ENGINE_TOOLS:
            arg = arguments.get("game", arguments.get("appid", ""))
            if name in {"set_engine_option", "set_game_input"}:
                arg = json.dumps([arguments.get("field") or arg, arguments["value"]])
            return self.engine.call(ENGINE_TOOLS[name], arg)
        if name == "diagnose_launch":
            return self.diagnostics()
        if name == "read_source":
            return self.excerpt(self.source(arguments["path"]))
        if name == "search_source":
            return self.search(arguments["query"])
        if name == "analyze_pe":
            return self.analyze(self.source(arguments["path"], pe=True))
        raise ValueError("This operation requires the interactive review or task runner")


def schemas(mode):
    return [{"name": name, "description": tool.description,
             "parameters": {"type": "object", "additionalProperties": False, "required": list(tool.parameters),
                            "properties": {key: {"type": "string", "description": desc}
                                           for key, desc in tool.parameters.items()}}}
            for name, tool in TOOLS.items() if tool.read_only or
            (mode == "execute" or (mode == "assist" and name not in TARGETS and ENGINE_TOOLS.get(name) not in WRITE))]
