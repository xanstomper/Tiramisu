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
#include "../src/trt/bridge_nvapi.h"
#include "../src/trt/bridge_res.h"
#include "../src/trt/trt.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <map>
#include <iostream>
#include <string>
#include <vector>
#include <fstream>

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

// Optional, separate from the ABI ratchet. Consume filtered name pairs
// only. Never identify a generic thunk as an implemented game import.
// An unbound SYSTEM import can be provided on Xbox, so this is an offline
// observation, not a prediction of launch failure.
int audit_requested_imports() {
  struct Totals {
    int total=0, missing=0, stub=0, limited=0, other=0, builtin=0, stack=0, cdecl=0;
  };
  std::map<std::string,Totals> counts;
  std::string dll, symbol;
  while (std::cin >> dll) {
    if (!(std::cin >> symbol) || dll.size()>63 || symbol.size()>255 ||
        dll.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
            != std::string::npos) return 2;
    auto& t=counts[dll];
    ++t.total;
    const auto route=trt_module_route(dll.c_str());
    void* address=trt_resolve_module(nullptr,dll.c_str(),symbol.c_str(),0);
    int cls=TRT_IMPL_UNRESOLVED;
    if (!address) { ++t.missing; continue; }
    if (address==(void*)&trt_stub_thunk || route==TRT_ROUTE_STUB) { ++t.stub; continue; }
    if (route!=TRT_ROUTE_BUILTIN) { ++t.other; continue; }
    if (!trt_symbol_class(dll.c_str(),symbol.c_str(),&cls) || cls!=TRT_IMPL_REAL) {
      ++t.limited; continue;
    }
    ++t.builtin;
    if (trt_abi_arg_count(dll.c_str(),symbol.c_str())>=0) ++t.stack;
    else if (x86_is_cdecl(dll.c_str(),symbol.c_str())) ++t.cdecl;
  }
  puts("module\trequested\tno_address\tstub\tlimited\tother_route\tbuiltin_real_class\twith_arity\tcaller_clean");
  for (const auto& [name,t] : counts)
    printf("%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n", name.c_str(),t.total,
           t.missing,t.stub,t.limited,t.other,t.builtin,t.stack,t.cdecl);
  return counts.empty() || std::cin.bad() ? 2 : 0;
}

// The ordinary ratchet cannot see symbols the bridge does not advertise.
// This second test freezes the historical input, including invalid probes.
// The system observer intentionally returns null. It verifies the requested
// provider and name without claiming the Xbox DLL is installed.
static const char* wanted_provider;
static const char* wanted_export;
static bool saw_alias;
static void* observe_system(const char* dll,const char* symbol) {
  if (dll && symbol && !strcmp(dll,wanted_provider) && !strcmp(symbol,wanted_export)) saw_alias=true;
  return nullptr;
}
static bool check_release_imports(bool detail) {
  std::ifstream in("tests/imports-052.tsv");
  std::string mod,name,route;
  std::set<std::pair<std::string,std::string>> seen;
  std::map<std::string,int> counts;
  int errors=0;
  while (in>>mod>>name>>route) {
    const auto m=mod.c_str(), s=name.c_str();
    auto* direct=trt_resolve_module(nullptr,m,s,0);
    auto* trap=trt_pe32_crt_intrinsic(m,s);
    const int arity=trt_abi_arg_count(m,s);
    bool valid=false;
    if (route=="gl") valid=direct && direct!=(void*)&trt_stub_thunk && arity>=0;
    if (route=="serial-x86" || route=="guest-x86") valid=trap && arity>=0;
    if (route=="guest-data") valid=trap && name=="_acmdln";
    if (route=="negative-probe" || route=="truncated") valid=!direct && !trap;
    if (route=="system-x64") {
      wanted_provider=mod=="msvcp140.dll" ? "msvcp140_app.dll" : "msvcp140_1_app.dll";
      wanted_export=s;
      saw_alias=false;
      trt_set_system_loader(observe_system);
      trt_resolve_module(nullptr,m,s,0);
      trt_set_system_loader(nullptr);
      valid=saw_alias && !trap;
    }
    if (!seen.emplace(mod,name).second || !valid) {
      fprintf(stderr,"FAIL import routing %s!%s (%s)\n",m,s,route.c_str());
      ++errors;
    }
    ++counts[route];
    if (detail) printf("%s\t%s\t%s\t%s\n",m,s,route.c_str(),valid?"expected":"MISMATCH");
  }
  // Independently check complete spellings. Never treat the historical
  // truncated telemetry strings as valid aliases.
  for (const char* ctor : {
      "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",
      "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z"}) {
    if (!trt_pe32_crt_intrinsic("msvcp140.dll",ctor) ||
        trt_abi_arg_count("msvcp140.dll",ctor)!=2 || x86_is_cdecl("msvcp140.dll",ctor)) {
      fprintf(stderr,"FAIL complete PE32 iostream constructor\n");
      ++errors;
    }
  }
  const char* manip="??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z";
  void* fn=trt_resolve_module(nullptr,"msvcp140.dll",manip,0);
  if (!fn || fn==(void*)&trt_stub_thunk) {
    fprintf(stderr,"FAIL complete x64 istream manipulator\n");
    ++errors;
  }
  if (!detail) {
    printf("IMPORT ROUTES: %zu distinct",seen.size());
    for (const auto& [key,n]:counts) printf(" %s=%d",key.c_str(),n);
    puts("");
  }
  return in.eof() && seen.size()==172 && !errors;
}

}  // namespace

int main(int argc, char** argv) {
  const bool write_baseline = argc > 1 && strcmp(argv[1], "--write-baseline") == 0;
  const char* baseline_path = "tests/abi-gaps.baseline";

  trt_backend be{&be_alloc, &be_protect, &be_release, &be_log, nullptr};
  trt_bridge_boot(&be);
  // Mirror host/main.cpp. Boot alone omits the late desktop, resource
  // and vendor registrations, so an ABI gap there used to pass unnoticed.
  trt_bridge_register_kernel32();
  trt_bridge_register_nvapi();
  trt_bridge_register_user32();
  trt_bridge_register_res();
  if (argc == 2 && strcmp(argv[1],"--imports")==0) return audit_requested_imports();

  const bool details=argc==2 && !strcmp(argv[1],"--release-imports");
  if (!check_release_imports(details)) return 1;
  if (details) return 0;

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
