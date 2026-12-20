// tiramisu/tests/test_fmodex64_surface.cpp
// Regression: the FMOD Ex (fmodex64.dll) C++ import surface.
//
// The Sekiro corpus imports 157 unique fmodex64.dll symbols across five PEs:
// 152 MSVC-mangled C++ methods (?method@Class@FMOD@@...) and 5 undecorated
// C API exports. bridge_fmod.cpp registers only the 28-symbol C API table
// (k_fmod_fns), so on master 35c2c75 the fixture is fully present in the
// imports but 152 of the 157 are unresolved (5/157 bridged).
//
// This test is the acceptance spec for that surface:
//   1. the known 157-name fixture is present in the corpus imports (guards
//      the corpus/PE snapshot the numbers come from);
//   2. the runtime resolver binds every known symbol (trt_module_query /
//      trt_module_query_ordinal -- the actual IAT bind, not the classifier);
//   3. every bound known symbol is REAL (a fail-visible STUB/NAMED_SILENT
//      registration does not count as a bridged implementation).
//
// Why the binding query and not trt_symbol_class: on a BUILTIN module the
// class classifier defaults an *unregistered* symbol to REAL (module
// default), so a classifier-only check would report 157/157 REAL while the
// loader cannot bind the mangled names. The test measures trt_module_query
// and prints the classifier trap separately.
//
// TDD status: RED on master 35c2c75 (5/157 bridged, 152 missing). It is a
// standalone test, deliberately NOT wired into tools/build-test.sh, so the
// red state does not fail the standing gate until the surface is implemented.
#include "../src/trt/trt.h"
#include "../src/trt/pe.h"
#include "../src/trt/bridge_fmod.h"
#include "fmodex64_known_surface.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

namespace {

// Minimal Linux host backend for the test (same shape as the other tests':
// anonymous mappings, page-rounded mprotect, extent-tracked release).
struct extent {
  void* base;
  size_t len;
};
extent g_extents[64];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
    p = mmap(reinterpret_cast<void*>(preferred_base), bytes,
             PROT_READ | PROT_WRITE,
             MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 64) {
    g_extents[g_extent_count].base = p;
    g_extents[g_extent_count].len = bytes;
    ++g_extent_count;
  }
  return p;
}

int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = reinterpret_cast<uintptr_t>(base) & ~(uintptr_t)(page - 1);
  const size_t len =
      ((reinterpret_cast<uintptr_t>(base) + bytes - b + page - 1) &
       ~(uintptr_t)(page - 1));
  return mprotect(reinterpret_cast<void*>(b), len, p);
}

void linux_release(void* base, size_t bytes) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  (void)bytes;
}

void linux_log(const char* line) { printf("  [trt] %s\n", line); }

// ---- minimal PE64/PE32 static+delay import walker (mirrors the file-level
// audit in tests/test_corpus.cpp; keeps symbol case intact) ----

struct file_pe {
  const u8* file;
  size_t size;
  const trt_nt_headers64* nt;
  const trt_section_header* secs;
  u32 nsec;
  bool pe32;
  const trt_data_directory* dirs;
};

static u16 rd16b(const u8* p) { return (u16)(p[0] | (p[1] << 8)); }
static u32 rd32b(const u8* p) {
  return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 rd64b(const u8* p) {
  return (u64)rd32b(p) | ((u64)rd32b(p + 4) << 32);
}

bool file_pe_open(const u8* file, size_t size, file_pe* out) {
  if (size < 0x40 + 8 || rd16b(file) != 0x5A4D) return false;
  const u64 nt_off = rd32b(file + 0x3C);
  if (nt_off + sizeof(trt_nt_headers64) > size ||
      rd32b(file + nt_off) != 0x00004550)
    return false;
  out->file = file;
  out->size = size;
  out->nt = (const trt_nt_headers64*)(file + nt_off);
  const u16 magic = rd16b((const u8*)&out->nt->optional_header.magic);
  if (magic != TRT_PE_OPT32_MAGIC && magic != TRT_PE_OPT64_MAGIC) return false;
  out->pe32 = (magic == TRT_PE_OPT32_MAGIC);
  out->dirs = trt_pe_directories(&out->nt->optional_header, magic);
  out->nsec = rd16b((const u8*)&out->nt->file_header.number_of_sections);
  if (out->nsec == 0 || out->nsec > 96) return false;
  out->secs = (const trt_section_header*)((const u8*)&out->nt->optional_header +
                                         rd16b((const u8*)&out->nt->file_header
                                              .size_of_optional_header));
  if ((const u8*)out->secs +
          (size_t)out->nsec * sizeof(trt_section_header) >
      file + size)
    return false;
  return true;
}

u64 rva_to_file(const u8* file, size_t size, const trt_section_header* secs,
                u32 nsec, u64 rva) {
  (void)file;  // section offsets are file-based; `size` bounds the reads
  for (u32 i = 0; i < nsec; ++i) {
    const u64 va = rd32b((const u8*)&secs[i].virtual_address);
    const u64 vsz = rd32b((const u8*)&secs[i].virtual_size);
    const u64 rsz = rd32b((const u8*)&secs[i].size_of_raw_data);
    const u64 roff = rd32b((const u8*)&secs[i].pointer_to_raw_data);
    if (rva >= va && rva < va + (vsz ? vsz : rsz)) {
      const u64 delta = rva - va;
      if (delta < rsz && roff + delta < size) return roff + delta;
      return 0;  // BSS tail / out of file: no bytes to inspect
    }
  }
  if (rva + 1 < size) return rva;  // headers region: RVA == file offset
  return 0;
}

struct Import {
  std::string dll;
  std::string sym;  // empty for ordinal-only
  bool ordinal = false;
  u16 ordinal_val = 0;
  bool delay = false;
};

bool file_exists(const std::string& p) {
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return false;
  fclose(f);
  return true;
}

// Swarm layout: worktrees live in ~/tiramisu-swarm/<lane>, the main repo at
// ~/tiramisu. Default corpus paths are repo-relative; fall back to the main
// repo beside the worktrees so the test runs from a worktree without args.
std::string resolve_path(const std::string& p) {
  if (file_exists(p)) return p;
  // Swarm layout: worktrees live in ~/tiramisu-swarm/<lane>, the main repo at
  // ~/tiramisu. Try the main repo beside the worktrees (../.. from a lane).
  for (const char* prefix : {"../../tiramisu/", "../tiramisu/"}) {
    const std::string alt = std::string(prefix) + p;
    if (file_exists(alt)) return alt;
  }
  return p;
}

bool read_file(const char* path, std::vector<u8>& out) {
  FILE* f = fopen(path, "rb");
  if (!f) return false;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
  const long n = ftell(f);
  if (n < 0) { fclose(f); return false; }
  rewind(f);
  out.resize((size_t)n);
  const size_t got = fread(out.data(), 1, out.size(), f);
  fclose(f);
  return got == out.size();
}

bool walk_imports(const std::vector<u8>& file, std::vector<Import>& out,
                  const char** err) {
  file_pe pe;
  if (!file_pe_open(file.data(), file.size(), &pe)) {
    *err = "not a readable PE";
    return false;
  }
  if (pe.pe32) {
    *err = "PE32 not supported by this fixture (Sekiro is PE64)";
    return false;
  }
  const u64 image_base = pe.nt->optional_header.image_base;

  auto add_thunk = [&](const std::string& dll, u64 thunk, bool delay) {
    Import im;
    im.dll = dll;
    im.delay = delay;
    if (thunk & (1ull << 63)) {
      im.ordinal = true;
      im.ordinal_val = (u16)(thunk & 0xFFFF);
    } else {
      const u64 hn = rva_to_file(file.data(), file.size(), pe.secs, pe.nsec,
                                 (u32)(thunk & 0x7FFFFFFF));
      if (!hn || hn + 2 >= file.size()) {
        *err = "bad import name RVA";
        return false;
      }
      const char* sym = (const char*)(file.data() + hn + 2);
      if (strnlen(sym, 512) >= 512) {
        *err = "unterminated import name";
        return false;
      }
      im.sym = sym;
    }
    out.push_back(std::move(im));
    return true;
  };

  // Static imports (IMAGE_IMPORT_DESCRIPTOR, 20 bytes).
  const trt_data_directory& imp = pe.dirs[TRT_PE_DIR_IMPORT];
  if (imp.virtual_address && imp.size) {
    const u64 off = rva_to_file(file.data(), file.size(), pe.secs, pe.nsec,
                               imp.virtual_address);
    if (!off) {
      *err = "import directory unreadable";
      return false;
    }
    for (u32 d = 0;
         d + sizeof(trt_import_descriptor) <= imp.size &&
         off + d + sizeof(trt_import_descriptor) <= file.size();
         d += sizeof(trt_import_descriptor)) {
      const u8* dp = file.data() + off + d;
      const u32 oft = rd32b(dp);
      const u32 name_rva = rd32b(dp + 12);
      const u32 iat = rd32b(dp + 16);
      if (!iat && !name_rva) break;  // terminator
      const u64 nm = rva_to_file(file.data(), file.size(), pe.secs, pe.nsec,
                                name_rva);
      if (!nm) {
        *err = "import module name unreadable";
        return false;
      }
      const std::string dll((const char*)(file.data() + nm));
      const u64 int_off =
          rva_to_file(file.data(), file.size(), pe.secs, pe.nsec,
                      oft ? oft : iat);
      if (!int_off) continue;
      for (u64 t = 0;; ++t) {
        const u64 to = int_off + t * 8;
        if (to + 8 > file.size()) break;
        const u64 thunk = rd64b(file.data() + to);
        if (!thunk) break;
        if (!add_thunk(dll, thunk, false)) return false;
      }
    }
  }

  // Delay imports (ImgDelayDescr, 32 bytes; RVA form on modern linkers).
  const trt_data_directory& dly = pe.dirs[TRT_PE_DIR_DELAY_IMPORT];
  if (dly.virtual_address && dly.size) {
    const u64 off =
        rva_to_file(file.data(), file.size(), pe.secs, pe.nsec,
                    dly.virtual_address);
    if (off) {
      for (u32 d = 0; d + 32 <= dly.size && off + d + 32 <= file.size();
           d += 32) {
        const u8* dp = file.data() + off + d;
        const u32 attrs = rd32b(dp);
        const u32 name_rva = rd32b(dp + 4);
        const u32 int_rva = rd32b(dp + 16);
        if (!attrs && !name_rva) break;  // terminator
        u64 name_r = name_rva, int_r = int_rva;
        if (!(attrs & 1)) {  // legacy VA form
          if (name_r >= image_base) name_r -= image_base;
          if (int_r >= image_base) int_r -= image_base;
        }
        const u64 nm =
            rva_to_file(file.data(), file.size(), pe.secs, pe.nsec, name_r);
        if (!nm) continue;
        const std::string dll((const char*)(file.data() + nm));
        const u64 int_off =
            rva_to_file(file.data(), file.size(), pe.secs, pe.nsec, int_r);
        if (!int_off) continue;
        for (u64 t = 0;; ++t) {
          const u64 to = int_off + t * 8;  // PE64 delay thunks are 8 bytes
          if (to + 8 > file.size()) break;
          const u64 thunk = rd64b(file.data() + to);
          if (!thunk) break;
          if (!add_thunk(dll, thunk, true)) return false;
        }
      }
    }
  }
  return true;
}

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return (char)std::tolower(c); });
  return s;
}

struct SymbolStat {
  bool present = false;
  bool bound = false;
  int cls = 0;  // 0 = not queried
};

}  // namespace

int main(int argc, char** argv) {
  printf("=== test_fmodex64_surface: FMOD Ex fmodex64.dll C++ surface ===\n");

  // Runtime + bridge under test. The resolver table is global and
  // idempotent; a fresh process keeps this deterministic.
  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_fmod();

  std::vector<std::string> pes;
  for (int i = 1; i < argc; ++i) pes.push_back(argv[i]);
  if (pes.empty()) {
    // Repo-relative defaults (run from the repo root or a swarm worktree).
    pes = {"corpus-local/sekiro/sekiro.exe",
           "corpus-local/sekiro/fmod_event64.dll",
           "corpus-local/sekiro/fmod_event_net64.dll",
           "corpus-local/sekiro/Artwork_MiniSoundtrack/fmod_event64.dll",
           "corpus-local/sekiro/Artwork_MiniSoundtrack/fmod_event_net64.dll"};
  }
  for (auto& p : pes) p = resolve_path(p);

  // symbol -> state (a symbol imported by several PEs has one bind status).
  std::map<std::string, SymbolStat> observed;
  int pes_bad = 0;

  for (const std::string& path : pes) {
    std::vector<u8> bytes;
    const char* err = nullptr;
    std::vector<Import> imports;
    if (!read_file(path.c_str(), bytes) || !walk_imports(bytes, imports, &err)) {
      printf("  SKIP %-70s (%s)\n", path.c_str(), err ? err : "read error");
      ++pes_bad;
      continue;
    }
    size_t rows = 0;
    std::map<std::string, const Import*> uniq;
    for (const auto& im : imports) {
      if (lower(im.dll) != "fmodex64.dll") continue;
      ++rows;
      const std::string key = im.ordinal ? ("#" + std::to_string(im.ordinal_val))
                                        : im.sym;
      uniq.emplace(key, &im);
    }
    size_t pe_unique = 0, pe_bound = 0, pe_known = 0, pe_known_bound = 0;
    for (const auto& kv : uniq) {
      const Import& im = *kv.second;
      const bool bound = im.ordinal
                             ? trt_module_query_ordinal("fmodex64.dll",
                                                        im.ordinal_val) != 0
                             : trt_module_query("fmodex64.dll",
                                                im.sym.c_str()) != 0;
      SymbolStat& st = observed[kv.first];
      st.present = true;
      st.bound = st.bound || bound;
      if (bound) {
        int cls = TRT_IMPL_REAL;
        if (trt_symbol_class("fmodex64.dll", im.sym.c_str(), &cls))
          st.cls = cls;
        else
          st.cls = TRT_IMPL_UNRESOLVED;
      }
      ++pe_unique;
      if (bound) ++pe_bound;
      if (fmodex64_known::kSymbolCount &&
          std::find(fmodex64_known::kSymbols,
                    fmodex64_known::kSymbols + fmodex64_known::kSymbolCount,
                    kv.first) !=
              fmodex64_known::kSymbols + fmodex64_known::kSymbolCount) {
        ++pe_known;
        if (bound) ++pe_known_bound;
      }
    }
    printf("  %-70s rows=%4zu unique=%4zu bound=%4zu known=%4zu known_bound=%4zu\n",
           path.c_str(), rows, pe_unique, pe_bound, pe_known, pe_known_bound);
  }

  // Aggregate over the union of observed symbols.
  size_t observed_unique = 0, observed_bound = 0;
  size_t known_present = 0, known_bound = 0, known_real = 0;
  size_t known_unresolved = 0, known_not_real = 0;
  std::vector<std::string> missing_known, not_real_known;
  std::vector<std::string> extras;
  size_t classifier_false_real = 0;

  for (const char* sym : fmodex64_known::kSymbols) {
    const auto it = observed.find(sym);
    if (it == observed.end() || !it->second.present) {
      missing_known.push_back(sym);
      continue;
    }
    ++known_present;
    const SymbolStat& st = it->second;
    if (st.bound) {
      ++known_bound;
      if (st.cls == TRT_IMPL_REAL)
        ++known_real;
      else {
        ++known_not_real;
        not_real_known.push_back(sym);
      }
    } else {
      ++known_unresolved;
    }
    // Classifier trap: trt_symbol_class can say REAL for an unregistered
    // BUILTIN symbol (module default); count it so the report is honest.
    int cls = TRT_IMPL_REAL;
    if (trt_symbol_class("fmodex64.dll", sym, &cls) && cls == TRT_IMPL_REAL &&
        !st.bound)
      ++classifier_false_real;
  }
  for (const auto& kv : observed) {
    if (std::find(fmodex64_known::kSymbols,
                  fmodex64_known::kSymbols + fmodex64_known::kSymbolCount,
                  kv.first) ==
        fmodex64_known::kSymbols + fmodex64_known::kSymbolCount)
      extras.push_back(kv.first);
  }
  observed_unique = observed.size();
  for (const auto& kv : observed)
    if (kv.second.bound) ++observed_bound;

  printf("\n--- fixture vs corpus ---\n");
  printf("  known fixture:            %zu (152 mangled C++ + 5 C API)\n",
         fmodex64_known::kSymbolCount);
  printf("  observed unique imports:  %zu (%zu bound)\n", observed_unique,
         observed_bound);
  printf("  known present in imports: %zu/%zu\n", known_present,
         fmodex64_known::kSymbolCount);
  if (!missing_known.empty()) {
    printf("  MISSING FROM CORPUS (%zu):\n", missing_known.size());
    for (const auto& s : missing_known) printf("    %s\n", s.c_str());
  }
  printf("  extra observed (not in fixture): %zu\n", extras.size());
  for (const auto& s : extras) {
    const auto& st = observed[s];
    printf("    %-40s %s\n", s.c_str(), st.bound ? "bridged" : "UNRESOLVED");
  }

  printf("\n--- resolver binding (trt_module_query / _ordinal) ---\n");
  printf("  known bridged:            %zu/%zu\n", known_bound,
         fmodex64_known::kSymbolCount);
  printf("  known REAL:               %zu/%zu\n", known_real,
         fmodex64_known::kSymbolCount);
  printf("  known unresolved:         %zu\n", known_unresolved);
  printf("  known bridged-not-REAL:   %zu\n", known_not_real);
  if (classifier_false_real)
    printf("  classifier-only false REAL: %zu (trt_symbol_class says REAL but "
           "trt_module_query does not bind)\n",
           classifier_false_real);
  if (!not_real_known.empty()) {
    printf("  bridged but not REAL:\n");
    for (const auto& s : not_real_known) printf("    %s\n", s.c_str());
  }
  if (known_unresolved) {
    printf("  unresolved known symbols (%zu):\n", known_unresolved);
    size_t shown = 0;
    for (const char* sym : fmodex64_known::kSymbols) {
      const auto it = observed.find(sym);
      if (it == observed.end() || !it->second.present) continue;
      if (it->second.bound) continue;
      printf("    %s\n", sym);
      if (++shown >= 200) {
        printf("    ... (%zu more)\n", known_unresolved - shown);
        break;
      }
    }
  }

  printf("\n--- result ---\n");
  bool ok = true;
  if (fmodex64_known::kSymbolCount != 157) {
    printf("  FAIL fixture count %zu != 157\n", fmodex64_known::kSymbolCount);
    ok = false;
  }
  if (known_present != fmodex64_known::kSymbolCount) {
    printf("  FAIL corpus no longer imports %zu known symbol(s)\n",
           missing_known.size());
    ok = false;
  }
  if (known_bound != fmodex64_known::kSymbolCount) {
    printf("  FAIL resolver bridges %zu/%zu known fmodex64 symbols "
           "(need %zu)\n",
           known_bound, fmodex64_known::kSymbolCount,
           fmodex64_known::kSymbolCount);
    ok = false;
  }
  if (known_bound == fmodex64_known::kSymbolCount &&
      known_real != known_bound) {
    printf("  FAIL %zu known symbol(s) are bridged but not REAL\n",
           known_not_real);
    ok = false;
  }
  if (pes_bad) {
    printf("  FAIL %zu PE(s) could not be read/parsed\n",
           (size_t)pes_bad);
    ok = false;
  }
  if (ok) {
    printf("  RESULT: PASS - %zu/%zu fmodex64 imports present and bridged "
           "REAL\n",
           known_present, fmodex64_known::kSymbolCount);
    return 0;
  }
  printf("  RESULT: FAIL - %zu/%zu known bridged, %zu unresolved, %zu present "
           "in corpus\n",
           known_bound, fmodex64_known::kSymbolCount, known_unresolved,
           known_present);
  return 1;
}