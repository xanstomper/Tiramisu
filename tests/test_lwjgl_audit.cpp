// tiramisu/tests/test_lwjgl_audit.cpp
// Offline import-audit for LWJGL 3 Windows x64 natives (glfw.dll / lwjgl.dll).
//
// Two complementary checks, both through the runtime's REAL resolver:
//   1. Every import in tests/fixtures/lwjgl3-imports.tsv (captured from the
//      real LWJGL 3.3.3 / 3.3.6 / 3.4.3 natives) resolves via
//      trt_resolve_module and reports a REAL implementation class.
//   2. A synthetic PE64 import table built from the same manifest is walked
//      by trt_audit_imports: zero unresolved, the logged resolved/total count
//      equals the manifest count, and a deliberately bad symbol IS reported.
//
// Optional argv[2..]: real Windows glfw.dll / lwjgl.dll paths. Each is parsed
// read-only by trt_audit_imports and any unresolved module!symbol is printed
// and fails the test (the gate runs with no paths; the manifest covers the
// offline case).
#include "../src/trt/trt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_res(void);
int trt_bridge_register_nvapi(void);
int trt_audit_imports(const u8* file, size_t file_size, void* missing_out);
}

namespace {

int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg)                                                      \
  do {                                                                        \
    if (cond) {                                                               \
      ++g_pass;                                                               \
    } else {                                                                  \
      ++g_fail;                                                               \
      fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__);                 \
    }                                                                         \
  } while (0)

std::string g_log;
void capture_log(const char* line) {
  g_log += line ? line : "";
  g_log.push_back('\n');
}

struct manifest_row {
  std::string pe;
  std::string dll;
  std::string symbol;
  std::string kind;
};

std::string trim_cr(std::string s) {
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
  return s;
}

bool load_manifest(const char* path, std::vector<manifest_row>* rows) {
  std::ifstream f(path);
  if (!f) return false;
  std::string line;
  while (std::getline(f, line)) {
    line = trim_cr(line);
    if (line.empty() || line[0] == '#') continue;
    manifest_row r;
    size_t p1 = line.find('\t');
    size_t p2 = p1 == std::string::npos ? p1 : line.find('\t', p1 + 1);
    size_t p3 = p2 == std::string::npos ? p2 : line.find('\t', p2 + 1);
    if (p1 == std::string::npos || p2 == std::string::npos) continue;
    r.pe = line.substr(0, p1);
    r.dll = line.substr(p1 + 1, p2 - p1 - 1);
    r.symbol = p3 == std::string::npos ? line.substr(p2 + 1)
                                       : line.substr(p2 + 1, p3 - p2 - 1);
    r.kind = p3 == std::string::npos ? "iat" : line.substr(p3 + 1);
    if (!r.pe.empty() && !r.dll.empty() && !r.symbol.empty())
      rows->push_back(std::move(r));
  }
  return true;
}

// Minimal PE64 with one section carrying a direct-import table built from
// `imports` (grouped by imported DLL). Enough for trt_audit_imports, which
// only walks the DOS/NT headers and IMAGE_DIRECTORY_ENTRY_IMPORT.
std::vector<u8> build_pe64_imports(const std::vector<std::pair<std::string, std::string>>& imports) {
  // group by imported DLL, preserving first-seen order
  std::vector<std::string> dlls;
  std::vector<std::vector<std::string>> syms;
  for (const auto& kv : imports) {
    size_t i = 0;
    while (i < dlls.size() && dlls[i] != kv.first) ++i;
    if (i == dlls.size()) {
      dlls.push_back(kv.first);
      syms.emplace_back();
    }
    syms[i].push_back(kv.second);
  }

  // Section content: import descriptors (20 bytes each + zero), then per DLL
  // an ILT (8 bytes per symbol + zero) and its hint/name entries + name.
  std::vector<u8> sec;
  const u32 sec_rva = 0x1000;
  auto align8 = [&] { while (sec.size() & 7u) sec.push_back(0); };
  const size_t desc_off = 0;
  const size_t desc_sz = (dlls.size() + 1) * 20;
  sec.resize(desc_sz, 0);
  align8();
  std::vector<size_t> ilt_off(dlls.size()), name_off(dlls.size());
  std::vector<std::vector<size_t>> hn_off(dlls.size());

  for (size_t i = 0; i < dlls.size(); ++i) {
    ilt_off[i] = sec.size();
    sec.resize(sec.size() + (syms[i].size() + 1) * 8, 0);
    align8();
    hn_off[i].resize(syms[i].size());
    for (size_t j = 0; j < syms[i].size(); ++j) {
      hn_off[i][j] = sec.size();
      sec.resize(sec.size() + 2);
      sec.insert(sec.end(), syms[i][j].begin(), syms[i][j].end());
      sec.push_back(0);
      if (sec.size() & 1u) sec.push_back(0);
    }
    name_off[i] = sec.size();
    sec.insert(sec.end(), dlls[i].begin(), dlls[i].end());
    sec.push_back(0);
    align8();
  }

  auto put_u32 = [&](size_t off, u32 v) { memcpy(sec.data() + off, &v, 4); };
  auto put_u64 = [&](size_t off, u64 v) { memcpy(sec.data() + off, &v, 8); };
  for (size_t i = 0; i < dlls.size(); ++i) {
    const size_t d = desc_off + i * 20;
    put_u32(d + 0, (u32)(sec_rva + ilt_off[i]));        // OriginalFirstThunk
    put_u32(d + 4, 0);                                   // TimeDateStamp
    put_u32(d + 8, 0);                                   // ForwarderChain
    put_u32(d + 12, (u32)(sec_rva + name_off[i]));       // Name
    put_u32(d + 16, (u32)(sec_rva + ilt_off[i]));        // FirstThunk
    for (size_t j = 0; j < syms[i].size(); ++j)
      put_u64(ilt_off[i] + j * 8, (u64)(sec_rva + hn_off[i][j]));
  }

  const size_t raw_off = 0x400;
  const size_t raw_size = (sec.size() + 0x1ffu) & ~(size_t)0x1ffu;
  std::vector<u8> pe(raw_off + raw_size, 0);
  pe[0] = 'M'; pe[1] = 'Z';
  const u32 lfanew = 0x80;
  memcpy(pe.data() + 0x3c, &lfanew, 4);
  memcpy(pe.data() + lfanew, "PE\0\0", 4);
  const u16 machine = 0x8664, nsec = 1, opt_size = 240, chars = 0x0022;
  memcpy(pe.data() + lfanew + 4, &machine, 2);
  memcpy(pe.data() + lfanew + 6, &nsec, 2);
  memcpy(pe.data() + lfanew + 20, &opt_size, 2);
  memcpy(pe.data() + lfanew + 22, &chars, 2);
  const size_t opt = lfanew + 24;
  const u16 magic = 0x20b;
  const u64 image_base = 0x180000000ULL;
  const u32 sec_align = 0x1000, file_align = 0x200;
  const u32 size_of_image = 0x2000, size_of_headers = 0x400, num_dirs = 16;
  memcpy(pe.data() + opt + 0, &magic, 2);
  memcpy(pe.data() + opt + 24, &image_base, 8);
  memcpy(pe.data() + opt + 32, &sec_align, 4);
  memcpy(pe.data() + opt + 36, &file_align, 4);
  memcpy(pe.data() + opt + 56, &size_of_image, 4);
  memcpy(pe.data() + opt + 60, &size_of_headers, 4);
  memcpy(pe.data() + opt + 108, &num_dirs, 4);
  const u32 imp_rva = sec_rva, imp_sz = (u32)desc_sz;
  memcpy(pe.data() + opt + 112 + 1 * 8, &imp_rva, 4);
  memcpy(pe.data() + opt + 112 + 1 * 8 + 4, &imp_sz, 4);
  const size_t sh = opt + opt_size;
  memcpy(pe.data() + sh, ".idata\0\0", 8);
  const u32 vsize = (u32)sec.size();
  memcpy(pe.data() + sh + 8, &vsize, 4);
  memcpy(pe.data() + sh + 12, &sec_rva, 4);
  memcpy(pe.data() + sh + 16, &raw_size, 4);
  const u32 raw_ptr = (u32)raw_off;
  memcpy(pe.data() + sh + 20, &raw_ptr, 4);
  const u32 sh_chars = 0x40000040u;
  memcpy(pe.data() + sh + 36, &sh_chars, 4);
  memcpy(pe.data() + raw_off, sec.data(), sec.size());
  return pe;
}

u32 audit_resolved_count(const std::string& log) {
  const size_t p = log.rfind("audit: ");
  if (p == std::string::npos) return 0;
  const size_t slash = log.find('/', p);
  if (slash == std::string::npos) return 0;
  return (u32)strtoul(log.c_str() + p + 7, nullptr, 10);
}

u32 audit_total_count(const std::string& log) {
  const size_t p = log.rfind("audit: ");
  if (p == std::string::npos) return 0;
  const size_t slash = log.find('/', p);
  if (slash == std::string::npos) return 0;
  return (u32)strtoul(log.c_str() + slash + 1, nullptr, 10);
}

}  // namespace

int main(int argc, char** argv) {
  const char* manifest_path = argc >= 2 ? argv[1] : "tests/fixtures/lwjgl3-imports.tsv";

  trt_backend be{nullptr, nullptr, nullptr, &capture_log, nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_nvapi();
  trt_bridge_register_user32();
  trt_bridge_register_res();

  std::vector<manifest_row> rows;
  CHECK(load_manifest(manifest_path, &rows), "LWJGL import manifest loads");
  size_t glfw_rows = 0, lwjgl_rows = 0;
  for (const auto& r : rows) {
    if (r.pe == "glfw.dll") ++glfw_rows;
    if (r.pe == "lwjgl.dll") ++lwjgl_rows;
  }
  CHECK(glfw_rows >= 185 && lwjgl_rows >= 87,
        "manifest carries the real glfw.dll / lwjgl.dll import sets");

  int unresolved = 0;
  for (const auto& r : rows) {
    void* fn = trt_resolve_module(nullptr, r.dll.c_str(), r.symbol.c_str(), 0);
    int cls = -1;
    const int classed = trt_symbol_class(r.dll.c_str(), r.symbol.c_str(), &cls);
    if (!fn || !trt_module_query(r.dll.c_str(), r.symbol.c_str()) || !classed ||
        cls != (int)TRT_IMPL_REAL) {
      ++unresolved;
      fprintf(stderr, "  UNRESOLVED %s!%s (%s, class=%d)\n", r.dll.c_str(),
              r.symbol.c_str(), r.pe.c_str(), cls);
    }
  }
  CHECK(unresolved == 0, "every glfw.dll / lwjgl.dll import resolves to a REAL bridge entry");
  CHECK(trt_resolve_module(nullptr, "kernel32.dll", "TiramisuNoSuchExport", 0) == nullptr &&
            trt_module_query("kernel32.dll", "TiramisuNoSuchExport") == 0,
        "audit rejects a symbol the runtime does not export");

  // Synthetic PE64 import tables: the PE walker must see every row (matching
  // resolved/total counts) and report a deliberately missing symbol.
  for (const char* pe : {"glfw.dll", "lwjgl.dll"}) {
    std::vector<std::pair<std::string, std::string>> imports;
    for (const auto& r : rows)
      if (r.pe == pe) imports.push_back({r.dll, r.symbol});
    std::vector<u8> image = build_pe64_imports(imports);
    std::vector<std::string> missing;
    g_log.clear();
    const int rc = trt_audit_imports(image.data(), image.size(), &missing);
    CHECK(rc == TRT_OK && missing.empty(), "PE64 import table for LWJGL native resolves fully");
    CHECK(audit_resolved_count(g_log) == imports.size() &&
              audit_total_count(g_log) == imports.size(),
          "PE walker audited the exact manifest import count");
    printf("  %s: %zu/%zu imports resolve\n", pe, imports.size(), imports.size());

    std::vector<std::pair<std::string, std::string>> bad = imports;
    bad.push_back({"kernel32.dll", "TiramisuNoSuchExport"});
    std::vector<u8> bad_image = build_pe64_imports(bad);
    std::vector<std::string> bad_missing;
    g_log.clear();
    const int bad_rc = trt_audit_imports(bad_image.data(), bad_image.size(), &bad_missing);
    bool named = false;
    for (const auto& m : bad_missing)
      if (m.find("TiramisuNoSuchExport") != std::string::npos) named = true;
    CHECK(bad_rc == TRT_OK && bad_missing.size() == 1 && named,
          "audit reports the deliberate missing import by module!symbol");
  }

  // Optional real Windows DLLs (glfw.dll / lwjgl.dll): audit them read-only.
  for (int a = 2; a < argc; ++a) {
    std::ifstream f(argv[a], std::ios::binary);
    CHECK(f.good(), "real DLL opens");
    if (!f.good()) continue;
    std::vector<u8> bytes((std::istreambuf_iterator<char>(f)),
                          std::istreambuf_iterator<char>());
    std::vector<std::string> missing;
    g_log.clear();
    const int rc = trt_audit_imports(bytes.data(), bytes.size(), &missing);
    printf("  %s: rc=%d unresolved=%zu\n", argv[a], rc, missing.size());
    for (const auto& m : missing) fprintf(stderr, "  UNRESOLVED %s\n", m.c_str());
    CHECK(rc == TRT_OK && missing.empty(), "real DLL import audit has zero unresolved imports");
  }

  printf("test_lwjgl_audit: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
