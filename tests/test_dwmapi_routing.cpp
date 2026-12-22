// tiramisu/tests/test_dwmapi_routing.cpp
//
// Regression: dwmapi.dll must be served by the BUILTIN (bridged) table --
// TRT_ROUTE_BUILTIN with impl TRT_IMPL_REAL, all eight exports -- not by the
// fail-visible STUB route and not by a silent SYSTEM fallback. It must stay
// that way after trt_autonomous_provision_runtime(): the old b04-t21
// TRT_ROUTE_SYSTEM re-registration replaced the BUILTIN module and dropped
// the six D3D exports to NULL (b14-t9 measured route=SYSTEM, count=2).
//
// The binding assertion uses the same authoritative resolver as
// tests/audit_boot.cpp: trt_audit_imports() parses a real PE import table and
// pushes every module!symbol through trt_resolve_module() with no system
// loader, exactly the path trt_map_pe uses. The fixture imports only the two
// DWM functions, so the audit's missing list must be empty; route/class
// probes must say BUILTIN/REAL; a bogus dwmapi export must still fail to
// resolve so the test cannot pass by resolving everything. A real STUB module
// is probed too, proving the classifier distinguishes STUB (NAMED_SILENT)
// from the BUILTIN/REAL the dwmapi symbols must be.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_dwmapi.h"
#include "../src/trt/engine_synthesizer.h"

#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, what)                           \
  do {                                              \
    std::string _w = (what);                        \
    if (cond) {                                     \
      ++g_pass;                                     \
      printf("  PASS %s\n", _w.c_str());             \
    } else {                                        \
      ++g_fail;                                     \
      printf("  FAIL %s\n", _w.c_str());             \
    }                                               \
  } while (0)

void put16(std::vector<u8>& buf, uint32_t off, uint16_t v) {
  buf[off] = (u8)(v & 0xFF);
  buf[off + 1] = (u8)((v >> 8) & 0xFF);
}

void put32(std::vector<u8>& buf, uint32_t off, uint32_t v) {
  for (int i = 0; i < 4; ++i) buf[off + i] = (u8)((v >> (8 * i)) & 0xFF);
}

void put64(std::vector<u8>& buf, uint32_t off, uint64_t v) {
  for (int i = 0; i < 8; ++i) buf[off + i] = (u8)((v >> (8 * i)) & 0xFF);
}

// Minimal PE64 whose import directory names dwmapi.dll and binds
// DwmGetWindowAttribute / DwmSetWindowAttribute by name.
//   RVA 0x2000 -> file 0x400 (.idata): descriptors, ILT, module/name strings.
std::vector<u8> make_dwmapi_pe() {
  std::vector<u8> buf(0x800, 0);

  buf[0] = 'M';
  buf[1] = 'Z';
  const uint32_t lfanew = 0x80;
  put32(buf, 0x3C, lfanew);

  memcpy(&buf[0x80], "PE\0\0", 4);
  put16(buf, 0x84, 0x8664);   // IMAGE_FILE_MACHINE_AMD64
  put16(buf, 0x86, 1);        // one section
  put32(buf, 0x88, 0);        // TimeDateStamp
  put32(buf, 0x8C, 0);        // PointerToSymbolTable
  put32(buf, 0x90, 0);        // NumberOfSymbols
  put16(buf, 0x94, 240);      // SizeOfOptionalHeader (PE32+)
  put16(buf, 0x96, 0x0022);   // EXECUTABLE_IMAGE | 32BIT_MACHINE

  const uint32_t opt = 0x98;
  put16(buf, opt + 0, 0x0020B);   // PE32+ magic
  put32(buf, opt + 0x10, 0x1000); // AddressOfEntryPoint (unused)
  put32(buf, opt + 0x38, 0x3000); // SizeOfImage
  put32(buf, opt + 0x3C, 0x400);  // SizeOfHeaders
  put32(buf, opt + 0x6C, 16);     // NumberOfRvaAndSizes

  // Data directory[1] = import table: RVA 0x2000, 2 descriptors (0x28).
  put32(buf, opt + 0x70 + 1 * 8, 0x2000);
  put32(buf, opt + 0x70 + 1 * 8 + 4, 0x28);

  // Section header at opt + 240 = 0x188: .idata, RVA 0x2000, raw 0x400.
  const uint32_t sec = opt + 240;
  memcpy(&buf[sec], ".idata\0", 8);
  put32(buf, sec + 8, 0x400);     // VirtualSize
  put32(buf, sec + 12, 0x2000);   // VirtualAddress
  put32(buf, sec + 16, 0x400);    // SizeOfRawData
  put32(buf, sec + 20, 0x400);    // PointerToRawData

  // Import descriptors at file 0x400: dwmapi.dll + all-zero terminator.
  put32(buf, 0x400 + 0, 0x2010);   // OriginalFirstThunk == FirstThunk (ILT)
  put32(buf, 0x400 + 12, 0x2100);  // Name -> "dwmapi.dll"
  put32(buf, 0x400 + 16, 0x2010);  // FirstThunk

  // ILT at RVA 0x2010 (file 0x410): two name pointers + terminator.
  put64(buf, 0x410, 0x2110);       // &DwmGetWindowAttribute
  put64(buf, 0x418, 0x2130);       // &DwmSetWindowAttribute
  put64(buf, 0x420, 0);

  // Module name at RVA 0x2100 (file 0x500).
  const char* mod = "dwmapi.dll";
  memcpy(&buf[0x500], mod, strlen(mod) + 1);

  // IMAGE_IMPORT_BY_NAME records: u16 hint + ASCII name.
  const char* n1 = "DwmGetWindowAttribute";
  put16(buf, 0x510, 0);
  memcpy(&buf[0x512], n1, strlen(n1) + 1);
  const char* n2 = "DwmSetWindowAttribute";
  put16(buf, 0x530, 0);
  memcpy(&buf[0x532], n2, strlen(n2) + 1);

  return buf;
}

int count_dwmapi_exports() {
  int n = 0;
  char mod[128], sym[256];
  int cls = -1, route = -1;
  const int total = trt_module_export_count();
  for (int i = 0; i < total; ++i) {
    if (!trt_module_export_at(i, mod, sizeof(mod), sym, sizeof(sym), &cls,
                              &route))
      continue;
    if (strcmp(mod, "dwmapi.dll") == 0) ++n;
  }
  return n;
}

bool symbol_ok(const char* sym) {
  void* p = trt_resolve_module(nullptr, "dwmapi.dll", sym, 0);
  int cls = -1;
  return p != nullptr && p != (void*)trt_stub_thunk &&
         trt_symbol_class("dwmapi.dll", sym, &cls) && cls == TRT_IMPL_REAL;
}

void check_table(const char* tag) {
  printf("  [%s] route=%d exports=%d\n", tag,
         (int)trt_module_route("dwmapi.dll"), count_dwmapi_exports());
  CHECK(trt_module_route("dwmapi.dll") == TRT_ROUTE_BUILTIN,
        std::string(tag) + ": dwmapi.dll route is BUILTIN");
  CHECK(count_dwmapi_exports() == 8,
        std::string(tag) + ": dwmapi.dll has all 8 exports");
  const char* all[] = {"DwmGetWindowAttribute", "DwmSetWindowAttribute",
                      "DwmGetColorizationColor", "DwmEnableBlurBehindWindow",
                      "DwmFlush", "DwmIsCompositionEnabled",
                      "DwmExtendFrameIntoClientArea", "DwmDefWindowProc"};
  for (const char* s : all)
    CHECK(symbol_ok(s), std::string(tag) + ": live REAL " + s);
}

}  // namespace

int main() {
  printf("== dwmapi routing regression ==\n");

  // Boot exactly like tests/audit_boot.cpp: same bridges, same resolver, no
  // system loader (the offline audit path).
  trt_backend be{nullptr, nullptr, nullptr, nullptr, nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();

  check_table("after boot");

  // Provisioning must not replace the module: the b04-t21 TRT_ROUTE_SYSTEM
  // registration did exactly that (route=SYSTEM, count=2, six NULLs).
  trt_autonomous_provision_runtime(&be, nullptr);
  check_table("after provisioning");

  const std::vector<u8> pe = make_dwmapi_pe();
  std::vector<std::string> missing;
  const int rc = trt_audit_imports(pe.data(), pe.size(), &missing);
  CHECK(rc == TRT_OK, "audit parses the synthetic PE");
  bool missing_get = false;
  bool missing_set = false;
  for (const std::string& s : missing) {
    printf("  unresolved: %s\n", s.c_str());
    if (s == "dwmapi.dll!DwmGetWindowAttribute") missing_get = true;
    if (s == "dwmapi.dll!DwmSetWindowAttribute") missing_set = true;
  }
  CHECK(missing.empty(), "audit resolves every import in the fixture");
  CHECK(!missing_get, "audit resolves dwmapi!DwmGetWindowAttribute");
  CHECK(!missing_set, "audit resolves dwmapi!DwmSetWindowAttribute");

  void* get = trt_resolve_module(nullptr, "dwmapi.dll",
                                "DwmGetWindowAttribute", 0);
  void* set = trt_resolve_module(nullptr, "dwmapi.dll",
                                "DwmSetWindowAttribute", 0);
  CHECK(get != nullptr, "resolver returns DwmGetWindowAttribute");
  CHECK(set != nullptr, "resolver returns DwmSetWindowAttribute");
  CHECK(get != (void*)trt_stub_thunk && set != (void*)trt_stub_thunk,
        "resolved from the bridge table, not the fail-visible stub thunk");

  CHECK(trt_module_route("dwmapi.dll") == TRT_ROUTE_BUILTIN,
        "dwmapi.dll route is BRIDGED/BUILTIN (not STUB/SYSTEM)");

  int cls = -1;
  CHECK(trt_symbol_class("dwmapi.dll", "DwmGetWindowAttribute", &cls) &&
            cls == TRT_IMPL_REAL,
        "DwmGetWindowAttribute impl class is REAL");
  cls = -1;
  CHECK(trt_symbol_class("dwmapi.dll", "DwmSetWindowAttribute", &cls) &&
            cls == TRT_IMPL_REAL,
        "DwmSetWindowAttribute impl class is REAL");

  // Negative control: a name the bridge does not export must not fabricate a
  // binding, so the passes above are not "everything resolves".
  CHECK(trt_resolve_module(nullptr, "dwmapi.dll",
                           "DwmNotARealExport", 0) == nullptr,
        "unknown dwmapi export does not resolve");

  // STUB control: a real STUB route must classify NAMED_SILENT, which is what
  // dwmapi must NOT be. Without this, a BUILTIN/STUB mix-up could slip through.
  // glu32.dll stays STUB after boot (no bridge registers it; unlike
  // uiautomationcore.dll, which bridge_winrt upgrades to BUILTIN).
  int stub_cls = -1;
  CHECK(trt_module_route("glu32.dll") == TRT_ROUTE_STUB &&
            trt_symbol_class("glu32.dll", "gluLookAt", &stub_cls) &&
            stub_cls == TRT_IMPL_NAMED_SILENT,
        "STUB control classifies NAMED_SILENT (dwmapi is not that)");

  printf("\n%s: %d passed, %d failed\n",
         g_fail ? "DWAPI ROUTING FAILED" : "DWAPI ROUTING OK", g_pass, g_fail);
  return g_fail ? 1 : 0;
}