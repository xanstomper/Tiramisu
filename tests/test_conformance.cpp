// tiramisu/tests/test_conformance.cpp
// Wine-style conformance ratchet for the bridge surface.
//
// Tiramisu reimplements Windows, so its worst failure mode is not a missing
// function - it is a registered function whose calling convention the x86
// dispatcher has to GUESS. The dispatcher falls back to a 4-argument stdcall
// when there is no ABI entry, so a 1-argument stdcall pops 12 extra bytes and
// the guest returns into garbage (OpenTTD jumped to 0x0000B5E3 exactly that
// way). A wrong guess is invisible in a coverage report and fatal at runtime.
//
// This test enumerates the whole registry, requires an ABI answer for every
// symbol Tiramisu claims to implement, and compares the remaining gaps with
// tests/abi-gaps.baseline: the list may shrink, never grow. Regenerate with
// `--write-baseline` after deliberately adding symbols that are not yet
// covered.
#include "../src/trt/trt.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

extern "C" int x86_is_cdecl(const char* module, const char* symbol);

namespace {

void* be_alloc(size_t bytes, u64 preferred_base) {
  (void)preferred_base;
  return malloc(bytes);
}
// 0 = success for this backend contract.
int be_protect(void* base, size_t bytes, unsigned prot) {
  (void)base; (void)bytes; (void)prot;
  return 0;
}
void be_release(void* base, size_t bytes) { (void)bytes; free(base); }
void be_log(const char* line) { (void)line; }

std::set<std::string> load_lines(const char* path, bool* exists_out) {
  std::set<std::string> out;
  FILE* f = fopen(path, "rb");
  if (exists_out) *exists_out = (f != nullptr);
  if (!f) return out;
  char line[320];
  while (fgets(line, sizeof(line), f)) {
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (n == 0 || line[0] == '#') continue;
    out.insert(line);
  }
  fclose(f);
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  const bool write_baseline = argc > 1 && strcmp(argv[1], "--write-baseline") == 0;
  const char* baseline_path = "tests/abi-gaps.baseline";

  trt_backend be{&be_alloc, &be_protect, &be_release, &be_log, nullptr};
  trt_bridge_boot(&be);

  std::vector<std::string> gaps;
  int exports = 0, builtin = 0, with_abi = 0, with_cdecl = 0, bad_class = 0,
      empty_names = 0;

  for (int i = 0;; ++i) {
    char mod[64] = {0};
    char sym[256] = {0};
    int cls = -1;
    int route = -1;
    if (!trt_module_export_at(i, mod, (int)sizeof mod, sym, (int)sizeof sym, &cls,
                              &route))
      break;
    ++exports;
    if (!mod[0] || !sym[0]) ++empty_names;
    if (cls < TRT_IMPL_REAL || cls > TRT_IMPL_UNRESOLVED) ++bad_class;
    // Only BUILTIN modules are ours: SYSTEM routes are the console's real DLLs
    // and STUB routes are fail-visible on purpose, so neither is dispatched
    // through the x86 argument table.
    if (route != TRT_ROUTE_BUILTIN) continue;
    ++builtin;
    if (trt_abi_arg_count(mod, sym) >= 0) {
      ++with_abi;
      continue;
    }
    // __cdecl exports are caller-cleaned: no pop is needed, so there is no
    // arity to guess and no way for the dispatcher to eat the return address.
    if (x86_is_cdecl(mod, sym)) {
      ++with_cdecl;
      continue;
    }
    gaps.push_back(std::string(mod) + "!" + sym);
  }
  std::sort(gaps.begin(), gaps.end());
  gaps.erase(std::unique(gaps.begin(), gaps.end()), gaps.end());

  printf("CONFORMANCE: exports=%d builtin=%d with_abi=%d cdecl=%d gaps=%d\n",
         exports, builtin, with_abi, with_cdecl, (int)gaps.size());

  if (write_baseline) {
    FILE* f = fopen(baseline_path, "wb");
    if (!f) {
      printf("CONFORMANCE FAIL: cannot write %s\n", baseline_path);
      return 1;
    }
    fprintf(f,
            "# module!symbol that still need an x86 ABI entry. Regenerate:\n"
            "#   tests/out/test_conformance --write-baseline\n"
            "# Sorted. The suite fails when a NEW symbol appears here.\n");
    for (const auto& g : gaps) fprintf(f, "%s\n", g.c_str());
    fclose(f);
    printf("CONFORMANCE: wrote %s (%d entries)\n", baseline_path,
           (int)gaps.size());
    return 0;
  }

  bool baseline_exists = false;
  const std::set<std::string> baseline = load_lines(baseline_path, &baseline_exists);
  if (!baseline_exists) {
    printf("CONFORMANCE FAIL: %s missing; run --write-baseline once\n",
           baseline_path);
    return 1;
  }

  int fresh = 0, fixed = 0;
  for (const auto& g : gaps) {
    if (baseline.count(g)) continue;
    if (fresh < 12) printf("NEW GAP %s (no ABI entry: the dispatcher would guess)\n",
                           g.c_str());
    ++fresh;
  }
  for (const auto& b : baseline) {
    if (std::binary_search(gaps.begin(), gaps.end(), b)) continue;
    if (fixed < 12) printf("NOW COVERED %s (remove from the baseline)\n", b.c_str());
    ++fixed;
  }

  printf("CONFORMANCE: new=%d now_covered=%d baseline=%d remaining=%d\n", fresh,
         fixed, (int)baseline.size(), (int)gaps.size());
  // Scope matters: this table is the PE32 trap dispatcher's. A 64-bit guest
  // passes arguments in registers and the callee never pops, so a missing
  // entry is harmless there - it is fatal only for a 32-bit title, where the
  // dispatcher guesses and pops the guest's return address off the stack.
  printf("CONFORMANCE: %d of %d claimed BUILTIN symbol(s) have an exact x86 "
         "ABI entry, %d more are __cdecl by convention (gaps affect PE32 "
         "titles only)\n",
         with_abi, builtin, with_cdecl);

  int failures = 0;
  // b14-t2: pin the hand-table rows that were stale. Every value here is the
  // header/Wine-spec arity (winreg.h, winver.h, processenv.h, mfapi.h,
  // d3d12.h); a drift is an ABI regression the PE32 dispatcher would apply
  // to every guest importing the symbol.
  struct AbiPin { const char* mod; const char* sym; int want; };
  static const AbiPin k_abi_pins[] = {
      {"advapi32", "RegGetValueA", 7},
      {"advapi32", "RegGetValueW", 7},
      {"advapi32", "RegEnumValueW", 8},
      {"advapi32", "RegisterServiceCtrlHandlerA", 2},
      {"advapi32", "RegisterServiceCtrlHandlerW", 2},
      {"bink", "BinkDoFrameAsyncMulti", 3},
      {"d3d12", "D3D12CreateDevice", 4},
      {"kernel32", "GetEnvironmentVariableA", 3},
      {"kernel32", "GetEnvironmentVariableW", 3},
      {"kernel32", "VerLanguageNameA", 3},
      {"kernel32", "VerLanguageNameW", 3},
      {"mf", "MFCreateFile", 5},
      {"mfplat", "MFCreateFile", 5},
      {"version", "VerLanguageNameA", 3},
      {"version", "VerLanguageNameW", 3},
  };
  for (const auto& p : k_abi_pins) {
    int got = trt_abi_arg_count(p.mod, p.sym);
    if (got != p.want) {
      printf("FAIL ABI PIN %s!%s = %d, header says %d\n", p.mod, p.sym, got,
             p.want);
      ++failures;
    }
  }
  if (empty_names) {
    printf("FAIL %d registered entry has an empty module or symbol name\n",
           empty_names);
    ++failures;
  }
  if (bad_class) {
    printf("FAIL %d registered symbol has an out-of-range impl class\n", bad_class);
    ++failures;
  }
  if (fresh) {
    printf("FAIL %d symbol(s) lost their ABI entry (the guest stack would "
           "corrupt at runtime)\n",
           fresh);
    ++failures;
  }
  printf("%s\n", failures ? "RESULT: FAIL" : "RESULT: ALL PASS");
  return failures ? 1 : 0;
}
