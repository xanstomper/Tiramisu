// tiramisu/tests/test_coreclr_guest.cpp
// Offline proof for running an official win-x64 CoreCLR runtime as a PE64
// guest on the Tiramisu loader.
//
// The external runtime is NOT committed. The test locates one through
// TRT_DOTNET_RUNTIME (a self-contained directory or a runtime install root)
// and, when present:
//   1. audits every import of the fixture apphost, hostfxr.dll,
//      hostpolicy.dll and coreclr.dll through the REAL loader resolver;
//   2. maps hostfxr.dll / hostpolicy.dll / coreclr.dll as PE64 guest DLLs
//      (import binding + TLS + W^X seal) and records the last successful
//      startup stage;
//   3. with TRT_CORECLR_TRACE_RUN=1, additionally runs each guest DllMain in
//      a forked child with a wall-clock guard, so a desktop-only API that
//      blocks or faults is reported as a named blocker instead of killing
//      the gate.
//
// With no runtime present it prints a clear SKIP and exits 0. A SKIP is not
// proof that CoreCLR runs; see docs/coreclr-guest.md.
#include "../src/trt/trt.h"
#include "../src/trt/pe.h"
#include "../src/trt/images.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <filesystem>
#include <string>
#include <vector>

namespace {

struct extent { void* base; size_t len; };
extent g_extents[32];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && \
    defined(__clang__) && __has_feature(address_sanitizer))
    const uintptr_t gap_lo = 0x00008fff7000ull, gap_hi = 0x02008fff6fffull;
    if (preferred_base >= gap_lo && preferred_base <= gap_hi)
      preferred_base = 0;
#endif
    if (preferred_base)
      p = mmap((void*)(uintptr_t)preferred_base, bytes, PROT_READ | PROT_WRITE,
               MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 32) {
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
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len =
      ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}

void linux_release(void* base, size_t bytes) {
  for (int i = 0; i < g_extent_count; ++i) {
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  }
  (void)bytes;
}

void linux_log(const char* line) { printf("  [trt] %s\n", line); }

u8* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0) { fclose(f); return nullptr; }
  u8* buf = (u8*)malloc((size_t)n);
  if (!buf) { fclose(f); return nullptr; }
  const size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  if (got != (size_t)n) { free(buf); return nullptr; }
  *size = got;
  return buf;
}

bool file_exists(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fclose(f);
  return true;
}

std::string join(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  const char last = a[a.size() - 1];
  if (last == '/' || last == '\\') return a + b;
  return a + "/" + b;
}

// Find a file under a runtime root. A self-contained install is flat; a
// framework install has host/fxr/<ver>/hostfxr.dll and
// shared/Microsoft.NETCore.App/<ver>/{coreclr,hostpolicy}.dll, so a bounded
// recursive search by leaf name covers both layouts.
std::string locate(const std::string& root, const char* leaf) {
  const std::string direct = join(root, leaf);
  if (file_exists(direct)) return direct;
  std::error_code ec;
  for (std::filesystem::recursive_directory_iterator it(
           root, std::filesystem::directory_options::skip_permission_denied, ec),
       end;
       it != end && !ec; it.increment(ec)) {
    if (!it->is_regular_file(ec)) continue;
    if (it->path().filename().string() == leaf) return it->path().string();
  }
  return std::string();
}

struct dll_case {
  const char* label;
  std::string path;
};

const char* route_name(trt_route r) {
  switch (r) {
    case TRT_ROUTE_SYSTEM: return "SYSTEM";
    case TRT_ROUTE_BUILTIN: return "BUILTIN";
    case TRT_ROUTE_STUB: return "STUB";
    default: return "MISSING";
  }
}

struct import_ref {
  std::string module;
  std::string symbol;
};

import_ref split_import(const std::string& s) {
  const size_t p = s.rfind('!');
  if (p == std::string::npos) return {s, std::string()};
  return {s.substr(0, p), s.substr(p + 1)};
}

} // namespace

int main(int argc, char** argv) {
  const char* runtime_env = getenv("TRT_DOTNET_RUNTIME");
  const char* fixture_env = getenv("TRT_DOTNET_FIXTURE");
  if (argc >= 2) runtime_env = argv[1];
  if (argc >= 3) fixture_env = argv[2];

  std::string root = runtime_env ? runtime_env : "";
  if (root.empty()) {
    printf("SKIP: no CoreCLR runtime present.\n");
    printf("  Set TRT_DOTNET_RUNTIME to an official win-x64 CoreCLR install\n");
    printf("  (hostfxr.dll + hostpolicy.dll + coreclr.dll) and optionally\n");
    printf("  TRT_DOTNET_FIXTURE to the apphost. See docs/coreclr-guest.md.\n");
    return 0;
  }

  // Flat self-contained layout first, then a framework install layout.
  std::string hostfxr = locate(root, "hostfxr.dll");
  std::string hostpolicy = locate(root, "hostpolicy.dll");
  std::string coreclr = locate(root, "coreclr.dll");
  std::string apphost = fixture_env ? fixture_env : "";
  if (apphost.empty()) {
    const std::string flat = locate(root, "CoreClrGuest.exe");
    if (!flat.empty()) apphost = flat;
  }

  if (hostfxr.empty() || hostpolicy.empty() || coreclr.empty()) {
    printf("SKIP: TRT_DOTNET_RUNTIME=%s does not contain the CoreCLR trio "
           "(hostfxr.dll, hostpolicy.dll, coreclr.dll).\n",
           root.c_str());
    return 0;
  }

  printf("tiramisu CoreCLR guest import audit + startup trace\n");
  printf("  runtime: %s\n", root.c_str());
  printf("  apphost: %s\n", apphost.empty() ? "(none)" : apphost.c_str());

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_runtime_init(&be, root.c_str());
  trt_resolver rs;
  trt_resolver_default(&rs);

  std::vector<dll_case> cases;
  if (!apphost.empty()) cases.push_back({"apphost", apphost});
  cases.push_back({"hostfxr", hostfxr});
  cases.push_back({"hostpolicy", hostpolicy});
  cases.push_back({"coreclr", coreclr});

  int failures = 0;
  std::string last_stage = "runtime located";
  int audit_failures = 0;

  for (const dll_case& c : cases) {
    size_t size = 0;
    u8* file = read_file(c.path.c_str(), &size);
    if (!file) {
      printf("FAIL %s: cannot read %s\n", c.label, c.path.c_str());
      ++failures;
      continue;
    }
    std::vector<std::string> missing;
    const int rc = trt_audit_imports(file, size, &missing);
    if (rc != TRT_OK) {
      printf("FAIL %s: trt_audit_imports -> %s\n", c.label, trt_errstr(rc));
      ++failures;
      free(file);
      continue;
    }
    printf("  audit %-11s imports-missing=%zu\n", c.label, missing.size());
    // Missing imports split into two honest buckets. SYSTEM-route modules
    // (the UCRT contracts) are shipped by the console and only "missing"
    // offline because this Linux host has no UCRT; BUILTIN/STUB-route gaps
    // are real Tiramisu surface the runtime cannot bind anywhere.
    std::vector<std::string> builtin_missing;
    std::vector<std::string> system_missing;
    for (const std::string& m : missing) {
      const import_ref ref = split_import(m);
      if (trt_module_route(ref.module.c_str()) == TRT_ROUTE_SYSTEM) {
        system_missing.push_back(m);
      } else if (ref.symbol != "#ordinal") {
        // Ordinal-only imports are audited below with their real number.
        builtin_missing.push_back(m);
      }
    }
    printf("  audit %-11s   console-provided(SYSTEM)=%zu builtin-gap=%zu\n",
           c.label, system_missing.size(), builtin_missing.size());
    for (const std::string& m : builtin_missing)
      printf("      GAP %s\n", m.c_str());
    if (!builtin_missing.empty()) ++audit_failures;

    // Ordinal-only imports lose their number in trt_audit_imports, so resolve
    // them from the import-surface enumerator instead. Same resolver policy.
    std::vector<std::string> ordinal_gaps;
    trt_universal_profile up;
    const int n = trt_pe_enumerate_imports(c.path.c_str(), &up, 1024);
    if (n >= 0) {
      for (uint32_t i = 0; i < up.import_count; ++i) {
        if (up.imports[i].ordinal == 0) continue;
        if (trt_module_route(up.imports[i].module) == TRT_ROUTE_SYSTEM) continue;
        if (!trt_module_query_ordinal(up.imports[i].module,
                                      up.imports[i].ordinal)) {
          char gap[320];
          snprintf(gap, sizeof(gap), "%s!#%u", up.imports[i].module,
                   (unsigned)up.imports[i].ordinal);
          ordinal_gaps.push_back(gap);
        }
      }
      for (const std::string& g : ordinal_gaps) printf("      GAP %s\n", g.c_str());
      if (!ordinal_gaps.empty()) ++audit_failures;

      std::vector<std::string> modules;
      for (uint32_t i = 0; i < up.import_count; ++i) {
        const std::string m = up.imports[i].module;
        bool seen = false;
        for (const std::string& s : modules)
          if (s == m) { seen = true; break; }
        if (!seen) modules.push_back(m);
      }
      printf("  audit %-11s modules=%zu (", c.label, modules.size());
      for (size_t i = 0; i < modules.size(); ++i) {
        const trt_route r = trt_module_route(modules[i].c_str());
        const int svc = trt_module_serviceable(modules[i].c_str());
        printf("%s%s[%s%s]", i ? "," : "", modules[i].c_str(), route_name(r),
               svc ? "" : " UNSERVICEABLE");
      }
      printf(")\n");
    }
    free(file);
  }

  // Map the runtime DLLs through the loader. trt_map_pe_for_dll binds imports
  // (and TLS) but does not run DllMain, so this is a safe stage trace.
  trt_image* mapped[3] = {nullptr, nullptr, nullptr};
  const char* map_names[3] = {"hostfxr", "hostpolicy", "coreclr"};
  const std::string* map_paths[3] = {&hostfxr, &hostpolicy, &coreclr};
  for (int i = 0; i < 3; ++i) {
    size_t size = 0;
    u8* file = read_file(map_paths[i]->c_str(), &size);
    if (!file) {
      printf("FAIL %s: map read failed\n", map_names[i]);
      ++failures;
      continue;
    }
    trt_image* img = nullptr;
    const trt_image* exports = nullptr;
    const int rc = trt_map_pe_for_dll(&be, &rs, file, size, &img, &exports);
    if (rc == TRT_OK && img) {
      mapped[i] = img;
      printf("  stage %-11s mapped base=%p image=%llu imports-bound\n",
             map_names[i], (void*)img->base,
             (unsigned long long)img->size_of_image);
      last_stage = std::string(map_names[i]) + " mapped (imports bound)";
    } else {
      printf("  blocker %-11s trt_map_pe_for_dll -> %s (%s)\n", map_names[i],
             trt_errstr(rc), img ? img->last_detail : "no image");
      last_stage = std::string("map ") + map_names[i] + " blocked: " +
                   (img ? img->last_detail : trt_errstr(rc));
    }
    // The image owns no copy of `file`; the loader maps its own copy.
    free(file);
  }

  // Seal every image we mapped to prove the W^X path accepts the real runtime.
  for (int i = 0; i < 3; ++i) {
    if (!mapped[i]) continue;
    const int src = trt_seal_image(&be, mapped[i]);
    printf("  stage %-11s seal=%s (W^X)\n", map_names[i],
           src == TRT_OK ? "ok" : trt_errstr(src));
    if (src != TRT_OK) {
      last_stage = std::string("seal ") + map_names[i] + " blocked";
      ++failures;
    }
  }

  // Optional: run DllMain of the guest DLLs in a child with a wall-clock guard.
  if (getenv("TRT_CORECLR_TRACE_RUN")) {
    for (int i = 0; i < 3; ++i) {
      if (!mapped[i]) continue;
      const pid_t pid = fork();
      if (pid == 0) {
        alarm(15);
        trt_image* img = trt_load_pe(map_paths[i]->c_str(), map_names[i], 1);
        const int code = img ? 0 : 1;
        _exit(code);
      }
      int status = 0;
      waitpid(pid, &status, 0);
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf("  stage %-11s DllMain returned\n", map_names[i]);
        last_stage = std::string(map_names[i]) + " DllMain returned";
      } else if (WIFSIGNALED(status)) {
        printf("  blocker %-11s DllMain %s (%s)\n", map_names[i],
               WTERMSIG(status) == SIGALRM ? "timed out" : "faulted",
               strsignal(WTERMSIG(status)));
        last_stage = std::string(map_names[i]) + " DllMain " +
                     (WTERMSIG(status) == SIGALRM ? "timed out" : "faulted");
        ++failures;
      } else {
        printf("  blocker %-11s DllMain load failed\n", map_names[i]);
        last_stage = std::string(map_names[i]) + " DllMain load failed";
        ++failures;
      }
    }
  }

  for (int i = 0; i < 3; ++i)
    if (mapped[i]) trt_unmap(&be, mapped[i]);

  printf("  last successful startup stage: %s\n", last_stage.c_str());
  if (audit_failures)
    printf("  import audit: %d runtime DLL(s) have imports this build cannot "
           "resolve (see above)\n",
           audit_failures);
  if (failures) {
    printf("  %d hard failure(s)\n", failures);
    return 1;
  }
  printf("CORECLR GUEST AUDIT DONE.\n");
  return 0;
}
