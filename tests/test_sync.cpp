// tiramisu/tests/test_sync.cpp
// Threading / synchronization bridge coverage:
//   * kernel32 Synchronization Barrier (Initialize/Enter/Delete): blocking,
//     re-use across generations, SPIN_ONLY / BLOCK_ONLY flags, and the
//     "exactly one thread completes a generation" return contract.
//   * ntdll RtlBarrier / RtlInitBarrier / RtlDeleteBarrier (the native names
//     a PE64 runtime reaches through api-ms-win-core-synch).
//   * GetThreadTimes / GetProcessTimes report real CPU time (not a fake).
//   * InterlockedPushListSList / Ex push a pre-linked chain.
//
// These are offline and multi-threaded: they exercise the real pthread /
// WaitOnAddress waits, not a stubbed success path.
#include "../src/trt/trt.h"

#include <atomic>
#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_ntdll(void);

int TRT_STDCALL trt_InitializeSynchronizationBarrier(void* barrier, i32 total,
                                                     i32 spin);
int TRT_STDCALL trt_EnterSynchronizationBarrier(void* barrier, u32 flags);
int TRT_STDCALL trt_DeleteSynchronizationBarrier(void* barrier);

int TRT_STDCALL trt_GetThreadTimes(void* thread, u64* creation, u64* exit_t,
                                   u64* kernel_t, u64* user_t);
int TRT_STDCALL trt_GetProcessTimes(void* proc, u64* creation, u64* exit_t,
                                    u64* kernel_t, u64* user_t);

int TRT_STDCALL trt_InitializeSListHead(void* head);
void* TRT_STDCALL trt_InterlockedPushEntrySList(void* head, void* entry);
void* TRT_STDCALL trt_InterlockedPopEntrySList(void* head);
u16 TRT_STDCALL trt_QueryDepthSList(void* head);
void* TRT_STDCALL trt_InterlockedPushListSList(void* head, void* entry,
                                               void* list_end, u32 count);
void* TRT_STDCALL trt_InterlockedPushListSListEx(void* head, void* entry,
                                                 void* list_end, u32 count);
}

namespace {

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;

void* test_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base)
    p = mmap((void*)(uintptr_t)preferred_base, bytes, PROT_READ | PROT_WRITE,
             MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 16) {
    g_extents[g_extent_count].base = p;
    g_extents[g_extent_count].len = bytes;
    ++g_extent_count;
  }
  return p;
}
int test_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}
void test_release(void* base, size_t) {
  for (int i = 0; i < g_extent_count; ++i) {
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  }
}
void test_log(const char* line) { (void)line; }

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

// RTL_BARRIER / SYNCHRONIZATION_BARRIER is 32 opaque bytes on x64.
struct alignas(8) barrier_block {
  u64 raw[4];
};

// ---- barrier return-contract + "every thread arrived" proof ----
// A thread may only return from Enter for generation g once all N threads have
// started generation g. Each thread bumps its own calls[] counter immediately
// before Enter (counters only grow), so after Enter returns every calls[] must
// be >= g. A premature release leaves a counter < g and fails the check.
int run_generation_test(int n_threads, int n_gens, u32 flags, int* bad_out) {
  barrier_block b{};
  if (!trt_InitializeSynchronizationBarrier(&b, n_threads, 100)) {
    *bad_out = -1;
    return -1;
  }
  std::vector<std::atomic<int>> calls(n_threads);
  for (auto& c : calls) c.store(0, std::memory_order_seq_cst);
  std::atomic<int> true_count{0};
  std::atomic<int> bad{0};

  std::vector<std::thread> threads;
  for (int t = 0; t < n_threads; ++t) {
    threads.emplace_back([&, t] {
      for (int g = 1; g <= n_gens; ++g) {
        calls[t].store(g, std::memory_order_seq_cst);
        const int r = trt_EnterSynchronizationBarrier(&b, flags);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (int j = 0; j < n_threads; ++j) {
          if (calls[j].load(std::memory_order_seq_cst) < g) {
            bad.fetch_add(1, std::memory_order_relaxed);
            break;
          }
        }
        if (r) true_count.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto& th : threads) th.join();
  trt_DeleteSynchronizationBarrier(&b);
  *bad_out = bad.load();
  return true_count.load();
}

void test_barrier_contract() {
  int bad = 0;
  // Basic: 4 threads, 1 generation.
  CHECK(run_generation_test(4, 1, 0, &bad) == 1 && bad == 0,
        "barrier: exactly one of 4 threads completes a generation");
  CHECK(run_generation_test(2, 1, 0, &bad) == 1 && bad == 0,
        "barrier: 2-thread barrier releases and names one completer");
  CHECK(run_generation_test(1, 1, 0, &bad) == 1 && bad == 0,
        "barrier: 1-thread barrier completes immediately");

  // Re-use: 100 generations with 4 threads must stay in lock-step.
  CHECK(run_generation_test(4, 100, 0, &bad) == 100 && bad == 0,
        "barrier: reused across 100 generations, one completer each");

  // SPIN_ONLY / BLOCK_ONLY both satisfy the barrier without deadlock.
  CHECK(run_generation_test(4, 20, 0x01u, &bad) == 20 && bad == 0,
        "barrier: SYNCHRONIZATION_BARRIER_FLAGS_SPIN_ONLY releases");
  CHECK(run_generation_test(4, 20, 0x02u, &bad) == 20 && bad == 0,
        "barrier: SYNCHRONIZATION_BARRIER_FLAGS_BLOCK_ONLY releases");
}

void test_barrier_validation() {
  barrier_block b{};
  CHECK(trt_InitializeSynchronizationBarrier(&b, 0, 0) == 0,
        "barrier: Initialize rejects total_threads == 0");
  CHECK(trt_InitializeSynchronizationBarrier(&b, 2, -2) == 0,
        "barrier: Initialize rejects spin_count < -1");
  CHECK(trt_InitializeSynchronizationBarrier(&b, 2, -1) == 1,
        "barrier: Initialize accepts spin_count == -1");
  CHECK(trt_InitializeSynchronizationBarrier(&b, 2, 0) == 1,
        "barrier: Initialize accepts a valid configuration");
  CHECK(trt_EnterSynchronizationBarrier(nullptr, 0) == 0,
        "barrier: Enter(nullptr) fails visibly");
}

// ---- ntdll native barrier names ----
void test_ntdll_barrier() {
  auto* init = (int(TRT_STDCALL*)(void*, i32, i32))
      trt_resolve_module(nullptr, "ntdll.dll", "RtlInitBarrier", 0);
  auto* enter = (u8(TRT_STDCALL*)(void*, u32))
      trt_resolve_module(nullptr, "ntdll.dll", "RtlBarrier", 0);
  auto* del = (void(TRT_STDCALL*)(void*))
      trt_resolve_module(nullptr, "ntdll.dll", "RtlDeleteBarrier", 0);
  CHECK(init && enter && del, "ntdll: RtlBarrier/RtlInitBarrier resolve");

  barrier_block b{};
  CHECK(init != nullptr && init(&b, 3, 0) == 0 /*STATUS_SUCCESS*/,
        "ntdll: RtlInitBarrier returns STATUS_SUCCESS");
  std::atomic<int> completers{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 3; ++t) {
    threads.emplace_back([&] {
      if (enter(&b, 0)) completers.fetch_add(1, std::memory_order_relaxed);
    });
  }
  for (auto& th : threads) th.join();
  CHECK(completers.load() == 1,
        "ntdll: RtlBarrier names exactly one completer");
  if (del) del(&b);
}

// ---- real thread/process CPU accounting ----
void test_times() {
  u64 c = 0, e = 0, k = 0, u = 0;
  CHECK(trt_GetThreadTimes(nullptr, &c, &e, &k, &u) == 1,
        "GetThreadTimes returns TRUE");
  CHECK(c != 0 && e == 0, "GetThreadTimes fills creation, zero exit (running)");
  const u64 user_before = u, kern_before = k;

  // Burn some user CPU so the accounting has to move.
  volatile u64 sink = 0;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(30);
  while (std::chrono::steady_clock::now() < deadline) {
    for (int i = 0; i < 1000; ++i) sink = sink + (u64)i;
  }
  (void)sink;

  u64 c2 = 0, e2 = 0, k2 = 0, u2 = 0;
  CHECK(trt_GetThreadTimes(nullptr, &c2, &e2, &k2, &u2) == 1,
        "GetThreadTimes returns TRUE again");
  CHECK(u2 >= user_before && (k2 + u2) > (kern_before + user_before),
        "GetThreadTimes reports real (non-decreasing, advancing) CPU time");

  u64 pc = 0, pe = 0, pk = 0, pu = 0;
  CHECK(trt_GetProcessTimes(nullptr, &pc, &pe, &pk, &pu) == 1 &&
            pc != 0 && pe == 0,
        "GetProcessTimes returns TRUE with creation and no exit time");
}

// ---- SList chain push ----
struct slist_entry { slist_entry* next; };

void test_slist_push_list() {
  alignas(16) u8 head[16];
  memset(head, 0, sizeof(head));
  CHECK(trt_InitializeSListHead(head) == 1, "InitializeSListHead succeeds");

  slist_entry c{nullptr}, b{nullptr}, a{nullptr};
  a.next = &b;
  b.next = &c;
  c.next = nullptr;
  void* old = trt_InterlockedPushListSList(head, &a, &c, 3);
  CHECK(old == nullptr, "InterlockedPushListSList returns the old (empty) head");
  CHECK(trt_QueryDepthSList(head) == 3, "InterlockedPushListSList sets depth 3");

  // The pushed chain keeps its order: first is popped first (a, b, c).
  void* p1 = trt_InterlockedPopEntrySList(head);
  void* p2 = trt_InterlockedPopEntrySList(head);
  void* p3 = trt_InterlockedPopEntrySList(head);
  CHECK(p1 == &a && p2 == &b && p3 == &c,
        "InterlockedPushListSList links the chain in order");
  CHECK(trt_QueryDepthSList(head) == 0, "depth returns to 0 after draining");

  slist_entry x{nullptr}, y{nullptr};
  x.next = &y;
  y.next = nullptr;
  void* old2 = trt_InterlockedPushListSListEx(head, &x, &y, 2);
  CHECK(old2 == nullptr && trt_QueryDepthSList(head) == 2,
        "InterlockedPushListSListEx pushes a chain with depth 2");
  trt_InterlockedPopEntrySList(head);
  trt_InterlockedPopEntrySList(head);
}

}  // namespace

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  printf("tiramisu sync/threading bridge verification suite\n");

  const trt_backend be{test_alloc, test_protect, test_release, test_log,
                       nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_ntdll();

  test_barrier_contract();
  test_barrier_validation();
  test_ntdll_barrier();
  test_times();
  test_slist_push_list();

  if (failures) {
    printf("test_sync: %d FAILURE(S)\n", failures);
    return 1;
  }
  printf("test_sync: ALL PASS\n");
  return 0;
}
