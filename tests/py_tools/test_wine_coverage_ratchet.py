"""The inverse ratchet must fail only on NEW unregistered exports.

Fixture tree only: no build, no network, no Wine cache.  The cases
that matter are the honesty ones -- a name that exists only in the
synthesizer or only in the generated ABI include is a gap, not
coverage -- and the ratchet direction: new gaps fail, closed gaps
(stale baseline lines) pass.
"""

import importlib.util
import os
import shutil
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
TOOL = os.path.join(REPO, "tools", "wine_coverage_ratchet.py")


def load_tool():
    spec = importlib.util.spec_from_file_location(
        "wine_coverage_ratchet", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


GEN_ABI_STUB = '''
SPEC_FOR_MODULE = {"user32": "user32", "imagehlp": "dbghelp",
                   "dbghelp": "dbghelp"}
'''

BRIDGE = '''
static const trt_named_fn k_fns[] = {
  {"RegisteredFn", (void*)&fn_a},
  {"OrdinalFn", (void*)&fn_b, TRT_IMPL_NAMED_SILENT},
  // {"CommentedOutFn", (void*)&fn_c},
};
static const char* k_dynamic[] = {"DynamicFn"};
void reg() {
  trt_module_register("user32.dll", TRT_ROUTE_BUILTIN, k_fns, 2);
}
'''

DYNAMIC_API = '''
// The synthesizer knows this name; that must not count as coverage.
static const char* k_fake[] = {"SynthesizedFn"};
'''

ABI_INC = '''
ABI_ENTRY("user32", "RegisteredFn", 1)
ABI_ENTRY("user32", "DynamicFn", 2)
ABI_ENTRY("user32", "SynthesizedFn", 0)
ABI_CDECL("user32", "AbiOnlyFn", 3)
'''

SPEC = '''
# comment
@ stdcall RegisteredFn(long)
@ stub StubFn(long ptr)
@ variable SomeData
@ stdcall -arch=win32 Win32OnlyFn()
@ stdcall -arch=arm64 ArmOnlyFn()
@ stdcall ForwardedFn() otherdll.ForwardedFn
42 stdcall OrdinalExportFn(long)
@ thiscall ThiscallFn(ptr long)
not a spec line
'''


class RatchetTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="wine-ratchet-")
        self.tool = load_tool()
        self.write("tools/gen_abi_entries.py", GEN_ABI_STUB)
        self.write("src/trt/bridge_user32.cpp", BRIDGE)
        self.write("src/trt/dynamic_api.cpp", DYNAMIC_API)
        self.write("src/trt/gen/gen_abi_arity.inc", ABI_INC)
        self.snapshot = os.path.join(self.tmp, "tests",
                                     "wine-exports.snapshot")
        self.baseline = os.path.join(self.tmp, "tests",
                                     "wine-coverage-gaps.baseline")
        os.makedirs(os.path.dirname(self.snapshot), exist_ok=True)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def write(self, rel, text):
        path = os.path.join(self.tmp, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        return path

    def run_tool(self, *extra):
        return self.tool.main(["--root", self.tmp] + list(extra))

    def test_spec_parser_counts_stub_variable_and_arch(self):
        names = self.tool.parse_spec_exports(SPEC)
        self.assertEqual(names, {
            "RegisteredFn", "StubFn", "SomeData", "Win32OnlyFn",
            "ForwardedFn", "OrdinalExportFn", "ThiscallFn"})

    def test_snapshot_only_own_spec_modules(self):
        spec_dir = os.path.join(self.tmp, "specs")
        self.write("specs/user32.spec", SPEC)
        self.write("specs/dbghelp.spec", "@ stdcall DbgFn()\n")
        # imagehlp maps to dbghelp's spec: not its own export list.
        modules = self.tool.snapshot_from_cache(self.tmp, spec_dir)
        self.assertEqual(sorted(modules), ["dbghelp", "user32"])
        self.assertNotIn("imagehlp", modules)

    def test_gaps_exclude_registered_and_dynamic(self):
        self.write("tests/wine-exports.snapshot",
                   "user32!RegisteredFn\nuser32!StubFn\n")
        gaps, _ = self.tool.compute_gaps(self.tmp, self.snapshot)
        # DynamicFn is covered by the bridge string-literal fallback;
        # SynthesizedFn (dynamic_api.cpp only) and AbiOnlyFn (ABI
        # include only) are gaps.
        self.assertEqual(gaps["spec"], {"user32": {"StubFn"}})
        self.assertEqual(gaps["abi"],
                         {"user32": {"SynthesizedFn", "AbiOnlyFn"}})

    def test_new_gap_fails_stale_baseline_passes(self):
        self.write("tests/wine-exports.snapshot", "user32!StubFn\n")
        self.assertEqual(self.run_tool("--write-baseline"), 0)
        self.assertEqual(self.run_tool("--check"), 0)
        # A new Wine export appears: check must fail.
        self.write("tests/wine-exports.snapshot",
                   "user32!StubFn\nuser32!BrandNewFn\n")
        self.assertEqual(self.run_tool("--check"), 1)
        # The gap is closed instead: stale baseline line passes.
        self.write("tests/wine-exports.snapshot",
                   "user32!RegisteredFn\n")
        self.assertEqual(self.run_tool("--check"), 0)

    def test_write_snapshot_refuses_empty_cache(self):
        empty = os.path.join(self.tmp, "no-specs")
        os.makedirs(empty)
        self.assertEqual(
            self.run_tool("--write-snapshot", "--spec-dir", empty), 2)
        self.assertFalse(os.path.exists(self.snapshot))

    def test_baseline_is_deterministic(self):
        self.write("tests/wine-exports.snapshot", "user32!StubFn\n")
        self.assertEqual(self.run_tool("--write-baseline"), 0)
        with open(self.baseline, encoding="utf-8") as f:
            first = f.read()
        self.assertEqual(self.run_tool("--write-baseline"), 0)
        with open(self.baseline, encoding="utf-8") as f:
            self.assertEqual(first, f.read())
        lines = [l for l in first.splitlines()
                 if l and not l.startswith("#")]
        self.assertEqual(lines, sorted(lines))


if __name__ == "__main__":
    unittest.main()
