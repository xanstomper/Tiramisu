// tiramisu/tests/test_ue4_rhi_startup.cpp
// Unreal Engine 4 `-dx11` RHI startup surface, proven offline.
//
// UE4's task graph sizes its worker pool from the CPU topology and then
// creates the D3D11 device + DXGI adapter before it renders a frame. Two
// classes of startup crash this covers:
//
//   1. Topology: GetLogicalProcessorInformationEx must answer every standard
//      Relation* query with the exact record size and a non-zero core mask
//      (a zero count / zero mask makes FTaskGraph divide by zero).
//   2. RHI: IDXGIAdapter3::QueryVideoMemoryInfo must report a budget inside
//      the Xbox Dev Mode package cap (default 5120 MB), and
//      ID3D11Device1::CheckFeatureSupport / CreateDeferredContext must forward
//      cleanly instead of stubbing out.
//
// The topology / thread-group calls are resolved through the module tables
// (trt_resolve_export), which also proves the symbols are registered. The
// D3D11 device is a host-side COM fake (there is no GPU here) driven through
// the same vtable slots the guest uses, exactly like test_d3d.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_d3d.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
int trt_bridge_register_kernel32(void);
u32 TRT_STDCALL trt_GetLastError(void);
void TRT_STDCALL trt_SetLastError(u32 e);
void* trt_resolve_export(const char* module, const char* symbol, u16 ordinal);
int TRT_GUEST_ABI trt_CreateDXGIFactory2(u32 flags, void* riid,
                                         void** out_factory);
int TRT_GUEST_ABI trt_D3D11CreateDevice(void* adapter, u32 driver_type,
                                        void* software, u32 flags,
                                        const void* feature_levels,
                                        u32 feature_level_count, u32 sdk_version,
                                        void** out_device, u32* out_level,
                                        void** out_context);
}

namespace {

int g_checks = 0, g_failures = 0;
#define CHECK(cond, msg)                                            \
  do {                                                              \
    ++g_checks;                                                     \
    if (cond) {                                                     \
      printf("  PASS %s\n", msg);                                   \
    } else {                                                        \
      printf("  FAIL %s (%s:%d)\n", msg, __FILE__, __LINE__);       \
      ++g_failures;                                                 \
    }                                                               \
  } while (0)

// ---- topology record sizes (x64 SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX) ----
constexpr u32 k_core_sz = 48;   // PROCESSOR_RELATIONSHIP, 1 group
constexpr u32 k_numa_sz = 48;   // NUMA_NODE_RELATIONSHIP, 1 group
constexpr u32 k_cache_sz = 56;  // CACHE_RELATIONSHIP, 1 group
constexpr u32 k_pkg_sz = 48;    // RelationProcessorPackage = PROCESSOR_RELATIONSHIP
constexpr u32 k_group_sz = 80;  // GROUP_RELATIONSHIP, 1 active group
constexpr int k_relation_all = 0xFFFF;

u32 expected_size(int rel) {
  switch (rel) {
    case 0: return k_core_sz * 8;
    case 1: return k_numa_sz;
    case 2: return k_cache_sz;
    case 3: return k_pkg_sz;
    case 4: return k_group_sz;
    default:
      return k_core_sz * 8 + k_numa_sz + k_cache_sz + k_pkg_sz + k_group_sz;
  }
}

u32 mask_offset(u32 type) {
  if (type == 4) return 72;  // GroupInfo[0].ActiveProcessorMask
  if (type == 2) return 40;  // CACHE_RELATIONSHIP.GroupMask
  return 32;                 // core / numa / package GroupMask[0]
}

u64 record_mask(const u8* rec, u32 type) {
  return *(const u64*)(rec + mask_offset(type));
}

bool walk_records(const u8* buf, u32 len, bool require_all, bool* saw_core,
                  bool* saw_numa, bool* saw_cache, bool* saw_pkg,
                  bool* saw_group, bool* all_masks_nonzero) {
  u32 off = 0;
  u64 core_mask_or = 0;
  while (off < len) {
    if (off + 8 > len) return false;  // truncated header
    const u32 type = *(const u32*)(buf + off + 0);
    const u32 size = *(const u32*)(buf + off + 4);
    if (size < 8 || off + size > len) return false;  // bad / overrun
    const u64 mask = record_mask(buf + off, type);
    if (!mask) *all_masks_nonzero = false;
    switch (type) {
      case 0: *saw_core = true; core_mask_or |= mask; break;
      case 1: *saw_numa = true; if (!mask) *all_masks_nonzero = false; break;
      case 2: *saw_cache = true; if (!mask) *all_masks_nonzero = false; break;
      case 3: *saw_pkg = true; if (!mask) *all_masks_nonzero = false; break;
      case 4: *saw_group = true; if (!mask) *all_masks_nonzero = false; break;
      default: return false;  // unknown relationship in the buffer
    }
    off += size;
  }
  if (off != len) return false;
  // Only the core records carry the "no divide-by-zero" mask guarantee; a
  // single-relation query (e.g. RelationNumaNode alone) has no core record,
  // so there is nothing to OR here.
  if (*saw_core && core_mask_or == 0) *all_masks_nonzero = false;
  if (require_all &&
      !(*saw_core && *saw_numa && *saw_cache && *saw_pkg && *saw_group)) {
    return false;
  }
  return true;
}

// ---- D3D11 host fake (namespace scope: C++ has no nested functions) --------
struct com_obj { const void** vtbl; };
struct raw_guid { u32 d1; u16 d2; u16 d3; u8 d4[8]; };

u32 g_dev_addrefs = 0, g_dev_releases = 0;
int g_cfs_calls = 0;
u32 g_cfs_feature = 0, g_cfs_size = 0;
u32 g_dctx_flags = 0xFFFFFFFFu;
int g_dctx_calls = 0;
void* g_fake_deferred = (void*)(uintptr_t)0x0D3D11C7ull;

u32 TRT_GUEST_ABI fake_dev_addref(void*) { return ++g_dev_addrefs; }
u32 TRT_GUEST_ABI fake_dev_release(void*) { return ++g_dev_releases; }
int TRT_GUEST_ABI fake_dev_qi(void*, const void*, void** out) {
  if (out) *out = nullptr;
  return (int)0x80004002u;  // E_NOINTERFACE
}
int TRT_GUEST_ABI fake_dev_check_feature(void*, u32 feature, void* data,
                                         u32 sz) {
  ++g_cfs_calls;
  g_cfs_feature = feature;
  g_cfs_size = sz;
  if (data && sz >= 4) *(u32*)data = 0xFEED1100u;
  return 0;
}
int TRT_GUEST_ABI fake_dev_create_deferred(void*, u32 flags, void** out) {
  ++g_dctx_calls;
  g_dctx_flags = flags;
  if (out) *out = g_fake_deferred;
  return 0;
}
u32 TRT_GUEST_ABI fake_ctx_addref(void*) { return ++g_dev_addrefs; }
u32 TRT_GUEST_ABI fake_ctx_release(void*) { return ++g_dev_releases; }

using qi_fn = int(TRT_GUEST_ABI*)(void*, const void*, void**);
using rel_fn = u32(TRT_GUEST_ABI*)(void*);
using cfs_fn = int(TRT_GUEST_ABI*)(void*, u32, void*, u32);
using cdc_fn = int(TRT_GUEST_ABI*)(void*, u32, void**);

}  // namespace

int main() {
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("tiramisu UE4 -dx11 RHI startup surface test\n");

  CHECK(trt_bridge_register_kernel32() == 0, "register kernel32 bridge");

  using lpiex_fn = int(TRT_STDCALL*)(int, u8*, u32*);
  using lpi_fn = int(TRT_STDCALL*)(u8*, u32*);
  auto pLpiEx = (lpiex_fn)trt_resolve_export(
      "kernel32.dll", "GetLogicalProcessorInformationEx", 0);
  auto pLpi = (lpi_fn)trt_resolve_export(
      "kernel32.dll", "GetLogicalProcessorInformation", 0);
  CHECK(pLpiEx && pLpi, "GetLogicalProcessorInformation(Ex) registered");

  // ---- 1. per-relation exact two-call sizing + non-zero masks --------------
  printf("\nCPU topology (GetLogicalProcessorInformationEx):\n");
  const int rels[5] = {0, 1, 2, 3, 4};
  const char* rel_names[5] = {"ProcessorCore", "NumaNode", "Cache",
                              "ProcessorPackage", "Group"};
  for (int i = 0; i < 5; ++i) {
    const int rel = rels[i];
    const u32 want = expected_size(rel);
    u32 len = 0;
    trt_SetLastError(0);
    const int first = pLpiEx(rel, nullptr, &len);
    char msg[160];
    snprintf(msg, sizeof(msg),
             "Relation%s first call: FALSE + len=%u (want %u)", rel_names[i],
             len, want);
    CHECK(first == 0 && len == want, msg);
    CHECK(trt_GetLastError() == 122,
          "Relation sizing failure reports ERROR_INSUFFICIENT_BUFFER");

    u32 short_len = 1;
    CHECK(pLpiEx(rel, nullptr, &short_len) == 0 && short_len == want,
          "Relation sizing clamps a too-small length up to the exact size");

    u8* buf = (u8*)malloc(want + 64);
    memset(buf, 0xAA, want + 64);
    u32 got_len = want;
    const int second = pLpiEx(rel, buf, &got_len);
    bool saw_core = false, saw_numa = false, saw_cache = false,
         saw_pkg = false, saw_group = false, masks_ok = true;
    const bool walked = walk_records(buf, want, false, &saw_core, &saw_numa,
                                     &saw_cache, &saw_pkg, &saw_group,
                                     &masks_ok);
    snprintf(msg, sizeof(msg),
             "Relation%s second call: TRUE, exact size, walkable records",
             rel_names[i]);
    CHECK(second == 1 && got_len == want && walked, msg);
    CHECK(masks_ok, "Relation record masks are non-zero (no divide-by-zero)");
    bool canary_ok = true;
    for (u32 b = want; b < want + 64; ++b)
      if (buf[b] != 0xAA) canary_ok = false;
    CHECK(canary_ok, "Relation call writes exactly the reported size");
    free(buf);
  }

  // ---- 2. RelationAll ------------------------------------------------------
  {
    const u32 want = expected_size(k_relation_all);
    u32 len = 0;
    CHECK(pLpiEx(k_relation_all, nullptr, &len) == 0 && len == want,
          "RelationAll first call reports the summed size");
    u8* buf = (u8*)malloc(want + 64);
    memset(buf, 0xAA, want + 64);
    u32 got_len = want;
    const int ok = pLpiEx(k_relation_all, buf, &got_len);
    bool saw_core = false, saw_numa = false, saw_cache = false,
         saw_pkg = false, saw_group = false, masks_ok = true;
    const bool walked = walk_records(buf, want, true, &saw_core, &saw_numa,
                                     &saw_cache, &saw_pkg, &saw_group,
                                     &masks_ok);
    CHECK(ok == 1 && got_len == want && walked,
          "RelationAll returns core+numa+cache+package+group records");
    CHECK(masks_ok, "RelationAll core/group masks are non-zero");
    bool canary_ok = true;
    for (u32 b = want; b < want + 64; ++b)
      if (buf[b] != 0xAA) canary_ok = false;
    CHECK(canary_ok, "RelationAll writes exactly the reported size");
    free(buf);
  }

  // ---- 3. unknown relation is rejected, never silently empty --------------
  {
    u32 len = 0;
    trt_SetLastError(0);
    CHECK(pLpiEx(99, nullptr, &len) == 0 && trt_GetLastError() == 87,
          "unknown RelationshipType -> FALSE + ERROR_INVALID_PARAMETER");
  }

  // ---- 4. legacy GetLogicalProcessorInformation ---------------------------
  {
    const u32 want = 11u * 32u;  // 8 cores + numa + cache + package
    u32 len = 0;
    CHECK(pLpi(nullptr, &len) == 0 && len == want,
          "GetLogicalProcessorInformation first call reports 11 * 32 bytes");
    u8* buf = (u8*)malloc(want);
    u32 got = want;
    CHECK(pLpi(buf, &got) == 1 && got == want,
          "GetLogicalProcessorInformation second call succeeds");
    u64 mask_or = 0;
    u32 cores = 0;
    for (u32 i = 0; i < 11; ++i) {
      const u64 mask = *(const u64*)(buf + i * 32);
      const u32 rel = *(const u32*)(buf + i * 32 + 8);
      if (rel == 0) { ++cores; mask_or |= mask; }
    }
    CHECK(cores == 8 && mask_or != 0,
          "legacy topology lists 8 cores with a non-zero combined mask");
    free(buf);
  }

  // ---- 5. thread group affinity -------------------------------------------
  printf("\nThread group affinity:\n");
  using set_tga_fn = int(TRT_STDCALL*)(void*, const void*, void*);
  using get_tga_fn = int(TRT_STDCALL*)(void*, void*);
  auto pSetTga = (set_tga_fn)trt_resolve_export("kernel32.dll",
                                                "SetThreadGroupAffinity", 0);
  auto pGetTga = (get_tga_fn)trt_resolve_export("kernel32.dll",
                                                "GetThreadGroupAffinity", 0);
  CHECK(pSetTga && pGetTga, "Set/GetThreadGroupAffinity registered");
  struct group_affinity { u64 mask; u16 group; u16 reserved[3]; };
  const void* k_pseudo_thread = (const void*)(uintptr_t)-2;
  {
    group_affinity ga{};
    ga.mask = 0xDEADBEEFDEADBEEFull;
    CHECK(pGetTga((void*)k_pseudo_thread, &ga) == 1 && ga.mask != 0 &&
              ga.group == 0,
          "GetThreadGroupAffinity reports a non-zero mask, group 0");
    group_affinity want{};
    want.mask = 0xFF;
    group_affinity prev{};
    prev.mask = 0xDEADBEEFDEADBEEFull;
    CHECK(pSetTga((void*)k_pseudo_thread, &want, &prev) == 1 &&
              prev.mask != 0,
          "SetThreadGroupAffinity(group 0, mask 0xFF) succeeds");
    want.group = 1;
    trt_SetLastError(0);
    CHECK(pSetTga((void*)k_pseudo_thread, &want, nullptr) == 0 &&
              trt_GetLastError() == 87,
          "SetThreadGroupAffinity(group != 0) -> ERROR_INVALID_PARAMETER");
    want.group = 0;
    want.mask = 0;
    trt_SetLastError(0);
    CHECK(pSetTga((void*)k_pseudo_thread, &want, nullptr) == 0 &&
              trt_GetLastError() == 87,
          "SetThreadGroupAffinity(zero mask) -> ERROR_INVALID_PARAMETER");
    trt_SetLastError(0);
    CHECK(pGetTga((void*)k_pseudo_thread, nullptr) == 0 &&
              trt_GetLastError() == 87,
          "GetThreadGroupAffinity(NULL out) -> ERROR_INVALID_PARAMETER");
    trt_SetLastError(0);
    CHECK(pGetTga(nullptr, &ga) == 0 && trt_GetLastError() == 6,
          "GetThreadGroupAffinity(NULL thread) -> ERROR_INVALID_HANDLE");
  }

  // ---- 6. DXGI adapter video-memory honesty --------------------------------
  printf("\nDXGI adapter memory (IDXGIAdapter3::QueryVideoMemoryInfo):\n");
  const raw_guid iid_fac6 = {0xC1B6694Fu, 0xFF09, 0x44A9,
                             {0xB0, 0x3C, 0x77, 0x90, 0x0A, 0x0A, 0x1D, 0x17}};
  const raw_guid iid_adp4 = {0x3C96D98Du, 0x5E77, 0x4C22,
                             {0x80, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01}};
  using enum_gpu_fn = int(TRT_GUEST_ABI*)(void*, u32, u32, const void*, void**);
  using query_vram_fn = int(TRT_GUEST_ABI*)(void*, u32, u32, void*);
  using set_res_fn = int(TRT_GUEST_ABI*)(void*, u32, u32, u64);
  void* fac = nullptr;
  CHECK(trt_CreateDXGIFactory2(0, (void*)&iid_fac6, &fac) == 0 && fac,
        "CreateDXGIFactory2 returns the offline IDXGIFactory6");
  void* adapter = nullptr;
  CHECK(fac && ((enum_gpu_fn)(*(const void***)fac)[29])(
                   fac, 0, 2, &iid_adp4, &adapter) == 0 && adapter,
        "EnumAdapterByGpuPreference(HIGH_PERFORMANCE) returns adapter");
  if (adapter) {
    const void** avt = *(const void***)adapter;
    const u64 cap = 5120ull * 1024ull * 1024ull;  // Xbox Dev Mode package cap
    u64 vmi[4] = {};
    CHECK(((query_vram_fn)avt[14])(adapter, 0, 0, vmi) == 0 &&
              vmi[0] == trt_adapter_dedicated_bytes() && vmi[0] <= cap &&
              vmi[1] <= vmi[0] && vmi[2] == vmi[0] - vmi[1] && vmi[3] == 0,
          "QueryVideoMemoryInfo(LOCAL) budget is within the 5 GB cap");
    u64 nl[4] = {};
    CHECK(((query_vram_fn)avt[14])(adapter, 0, 1, nl) == 0 &&
              nl[0] == trt_adapter_shared_bytes() && nl[0] <= cap,
          "QueryVideoMemoryInfo(NON_LOCAL) budget is within the cap");
    CHECK(vmi[0] + nl[0] < trt_mem_budget_bytes() &&
              vmi[0] + nl[0] < cap,
          "LOCAL + NON_LOCAL budgets stay under the package budget");
    CHECK(((query_vram_fn)avt[14])(adapter, 0, 7, vmi) == (int)0x887A0001u,
          "QueryVideoMemoryInfo(bad segment) -> DXGI_ERROR_INVALID_CALL");
    const u64 res = 256ull << 20;
    CHECK(((set_res_fn)avt[15])(adapter, 0, 0, res) == 0 &&
              ((query_vram_fn)avt[14])(adapter, 0, 0, vmi) == 0 &&
              vmi[3] == res,
          "SetVideoMemoryReservation is recorded in CurrentReservation");
    CHECK(((set_res_fn)avt[15])(adapter, 0, 0, 64ull << 30) == 0 &&
              ((query_vram_fn)avt[14])(adapter, 0, 0, vmi) == 0 &&
              vmi[3] == trt_adapter_dedicated_bytes(),
          "oversize reservation clamps to the LOCAL budget");
    ((set_res_fn)avt[15])(adapter, 0, 0, 0);
    ((rel_fn)avt[2])(adapter);
  }
  if (fac) ((rel_fn)(*(const void***)fac)[2])(fac);

  // ---- 7. D3D11 device feature-query + deferred-context forwarding ---------
  printf("\nD3D11 device (CheckFeatureSupport / CreateDeferredContext):\n");
  com_obj fake_dev_obj{}, fake_ctx_obj{};
  // ID3D11Device (43 slots) with only the startup-relevant slots wired.
  const void* dev_vtbl[43] = {};
  dev_vtbl[0] = (const void*)&fake_dev_qi;
  dev_vtbl[1] = (const void*)&fake_dev_addref;
  dev_vtbl[2] = (const void*)&fake_dev_release;
  dev_vtbl[27] = (const void*)&fake_dev_create_deferred;  // CreateDeferredContext
  dev_vtbl[33] = (const void*)&fake_dev_check_feature;    // CheckFeatureSupport
  const void* ctx_vtbl[4] = {};
  ctx_vtbl[1] = (const void*)&fake_ctx_addref;
  ctx_vtbl[2] = (const void*)&fake_ctx_release;
  fake_dev_obj.vtbl = dev_vtbl;
  fake_ctx_obj.vtbl = ctx_vtbl;
  trt_gpu_hooks hooks{};
  hooks.device = &fake_dev_obj;
  hooks.context = &fake_ctx_obj;
  hooks.feature_level = 0xb000;  // D3D_FEATURE_LEVEL_11_0
  trt_gpu_set_hooks(&hooks);

  void* dev = nullptr;
  void* ctx = nullptr;
  u32 level = 0;
  CHECK(trt_D3D11CreateDevice(nullptr, 1, nullptr, 0, nullptr, 0, 7, &dev,
                              &level, &ctx) == 0 && dev && ctx &&
            level == 0xb000,
        "D3D11CreateDevice returns the wrapped device + context");
  if (dev) {
    const void** dvt = *(const void***)dev;
    const raw_guid iid_dev1 = {0xA04BFB29u, 0x08EF, 0x43D6,
                               {0xA4, 0x9C, 0xA9, 0xBD, 0xBD, 0xCB, 0xE6, 0x86}};
    void* dev1 = nullptr;
    CHECK(((qi_fn)dvt[0])(dev, &iid_dev1, &dev1) == 0 && dev1 == dev,
          "QueryInterface(IID_ID3D11Device1) returns the same proxy");
    u32 feature_data = 0;
    CHECK(((cfs_fn)dvt[33])(dev1, 4 /* D3D11_FEATURE_D3D11_OPTIONS */,
                            &feature_data, sizeof(feature_data)) == 0 &&
              g_cfs_calls == 1 && g_cfs_feature == 4 &&
              g_cfs_size == sizeof(feature_data) &&
              feature_data == 0xFEED1100u,
          "CheckFeatureSupport forwards feature + buffer and returns the answer");
    void* dctx = nullptr;
    CHECK(((cdc_fn)dvt[27])(dev, 0 /* D3D11_CREATE_DEVICE_* */, &dctx) == 0 &&
              dctx == g_fake_deferred && g_dctx_calls == 1 &&
              g_dctx_flags == 0,
          "CreateDeferredContext forwards flags and returns the host context");
    ((rel_fn)dvt[2])(dev);
  }
  if (ctx) ((rel_fn)(*(const void***)ctx)[2])(ctx);

  printf("\nchecks=%d failures=%d\n", g_checks, g_failures);
  printf(g_failures ? "RESULT: %d FAILURES\n" : "RESULT: ALL PASS\n",
         g_failures);
  return g_failures ? 1 : 0;
}
