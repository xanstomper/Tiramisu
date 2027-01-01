// tiramisu/tests/test_fault_containment.cpp
// GAP-MAP #2 — guest crash & fault containment.
//
// A guest abort / process-terminate / access-violation must be caught,
// named (reason + code + address + thread), and contained: the offline run
// must survive and start a second, clean guest. The guest runtime calls
// trt_contain_guest_fault before its terminal action; the TEST-HARNESS ONLY
// trt_guest_fault_trap longjmps out of that sink, so the terminal action
// never runs. The console host leaves the trap NULL (it installs
// trt_boot_exit_trap instead), so the named fault is still recorded and the
// host's own containment longjmps back to the dashboard.
#include "../src/trt/trt.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <string>
#include <vector>

extern "C" {
int trt_bridge_register_kernel32(void);
u32 TRT_GUEST_ABI nt_NtTerminateProcess(void* proc, u32 code);
void TRT_GUEST_ABI nt_RtlExitUserProcess(u32 code);
}

namespace {

// The msvcrt bridge fns live in an anonymous namespace and are reached the
// way the guest reaches them: through the registered module table.
void* resolve_fn(const char* module, const char* name) {
  return trt_resolve_module(nullptr, module, name, 0);
}

std::vector<std::string> g_log;
void log_capture(const char* line) { g_log.emplace_back(line); }

int log_count(const char* substr) {
  int n = 0;
  for (const std::string& l : g_log)
    if (l.find(substr) != std::string::npos) ++n;
  return n;
}
bool log_contains(const char* substr) { return log_count(substr) > 0; }

// --- fault sink: record the details then unwind past the terminal action ---
jmp_buf g_fault_back;
volatile int g_fault_caught = 0;
trt_guest_fault g_fault{};
void fault_trap(const trt_guest_fault* f) {
  g_fault_caught = 1;
  g_fault = *f;
  longjmp(g_fault_back, 1);
}

// --- exit sink: a clean second guest's exit is contained, not fatal ---
jmp_buf g_exit_back;
volatile int g_exit_code = -1;
void exit_trap(int code) {
  g_exit_code = code;
  longjmp(g_exit_back, 1);
}

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

// minimal host backend: the runtime only needs a log sink here, but the
// boot path expects alloc/protect/release to be present.
void* mmap_alloc(size_t bytes, u64) {
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? nullptr : p;
}
int mmap_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  return mprotect(base, bytes, p);
}
void mmap_free(void* base, size_t bytes) { munmap(base, bytes); }

void arm_fault_sink() {
  trt_guest_fault_trap = &fault_trap;
  g_fault_caught = 0;
  memset(&g_fault, 0, sizeof(g_fault));
}

}  // namespace

int main() {
  const trt_backend be{mmap_alloc, mmap_protect, mmap_free, log_capture};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();

  printf("block 1: guest abort() is contained and named\n");
  {
    using AbortFn = void (TRT_GUEST_ABI*)();
    auto abort_fn = (AbortFn)resolve_fn("msvcrt.dll", "abort");
    CHECK(abort_fn != nullptr, "msvcrt!abort resolves through the module table");
    arm_fault_sink();
    if (abort_fn && setjmp(g_fault_back) == 0) abort_fn();
    CHECK(g_fault_caught == 1, "abort reached the contained-fault sink");
    CHECK(g_fault.code == 3, "abort fault carries the CRT exit code 3");
    CHECK(g_fault.reason && strcmp(g_fault.reason, "abort") == 0,
          "abort fault is named 'abort'");
    CHECK(g_fault.address != 0, "abort fault records the guest call site");
    CHECK(g_fault.tid != 0, "abort fault records the faulting thread id");
    CHECK(log_contains("guest fault contained: abort code=0x00000003"),
          "named line: guest fault contained: abort ...");
    trt_guest_fault_trap = nullptr;
  }

  printf("block 2: NtTerminateProcess is contained and named\n");
  {
    arm_fault_sink();
    if (setjmp(g_fault_back) == 0) nt_NtTerminateProcess(nullptr, 0xDEADBEEFu);
    CHECK(g_fault_caught == 1, "NtTerminateProcess reached the fault sink");
    CHECK(g_fault.code == 0xDEADBEEFu, "terminate fault keeps the guest code");
    CHECK(g_fault.reason && strcmp(g_fault.reason, "NtTerminateProcess") == 0,
          "terminate fault is named 'NtTerminateProcess'");
    CHECK(g_fault.address != 0, "terminate fault records the guest call site");
    CHECK(log_contains("guest fault contained: NtTerminateProcess "
                       "code=0xdeadbeef"),
          "named line: guest fault contained: NtTerminateProcess ...");
    trt_guest_fault_trap = nullptr;
  }

  printf("block 3: RtlExitUserProcess is contained and named\n");
  {
    arm_fault_sink();
    if (setjmp(g_fault_back) == 0) nt_RtlExitUserProcess(0x2Au);
    CHECK(g_fault_caught == 1, "RtlExitUserProcess reached the fault sink");
    CHECK(g_fault.code == 0x2Au, "RtlExitUserProcess keeps the guest code");
    CHECK(g_fault.reason &&
              strcmp(g_fault.reason, "RtlExitUserProcess") == 0,
          "RtlExitUserProcess fault is named");
    trt_guest_fault_trap = nullptr;
  }

  printf("block 4: access violation (pc=0) is named from the SEH table\n");
  {
    arm_fault_sink();
    if (setjmp(g_fault_back) == 0)
      trt_contain_guest_fault(0xC0000005u, 0, nullptr);
    CHECK(g_fault_caught == 1, "access violation reached the fault sink");
    CHECK(g_fault.code == 0xC0000005u, "AV code preserved");
    CHECK(g_fault.reason &&
              strcmp(g_fault.reason, "access violation") == 0,
          "unnamed AV falls back to trt_seh_name -> 'access violation'");
    CHECK(g_fault.address == 0, "null pc recorded as address 0");
    CHECK(log_contains("guest fault contained: access violation "
                       "code=0xc0000005 at 0x0"),
          "named line: guest fault contained: access violation at 0x0");
    trt_guest_fault_trap = nullptr;
  }

  printf("block 5: a second, clean guest survives the contained fault\n");
  {
    using ExitFn = void (TRT_GUEST_ABI*)(i32);
    auto exit_fn = (ExitFn)resolve_fn("msvcrt.dll", "exit");
    CHECK(exit_fn != nullptr, "msvcrt!exit resolves through the module table");
    trt_boot_exit_trap = &exit_trap;
    g_exit_code = -1;
    if (exit_fn && setjmp(g_exit_back) == 0) exit_fn(0);
    CHECK(g_exit_code == 0, "second clean guest exits 0 after containment");
    trt_boot_exit_trap = nullptr;
  }

  printf("\n%s: %d failure(s)\n", failures ? "FAULT-CONTAINMENT FAIL" : "FAULT-CONTAINMENT OK",
         failures);
  return failures ? 1 : 0;
}
