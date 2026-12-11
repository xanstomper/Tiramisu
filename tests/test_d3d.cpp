// tiramisu/tests/test_d3d.cpp
// The graphics bridge, proven offline.
//
// The host's D3D11 device/context/swapchain are fakes here (there is no GPU
// on the Linux test box), but they are REAL COM-shaped objects: the guest
// calls them through the standard vtable slots, so the test proves the
// wiring the console needs:
//
//   D3D11CreateDevice  -> the HOST's device and context
//   CreateDXGIFactory1 -> a factory that enumerates adapters and hands out
//                         the HOST's swapchain instead of failing on the
//                         guest's fake HWND
//   ... then the guest renders and presents into that swapchain
//
// The vtable slots below are the SDK's (extracted from d3d11.h/dxgi1_2.h):
// IUnknown is 3 slots, then the interface's own methods in declaration order.
#include "../src/trt/trt.h"
#include "../src/trt/input.h"
#include "../src/trt/bridge_user32.h"
#include "../src/trt/bridge_d3d.h"
#include "../src/trt/engine_synthesizer.h"
#include "../src/trt/tfx_policy.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dlfcn.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <chrono>
#include <thread>
#include <vector>
#include <string>

extern "C" {
int TRT_STDCALL trt_GetClientRect(void* hwnd, void* rect);
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
void* TRT_STDCALL trt_CreateWindowExW(u32, const wchar_t*, const wchar_t*, u32,
                                      int, int, int, int, void*, void*, void*, void*);
int TRT_STDCALL trt_SetWindowPos(void*, void*, i32, i32, i32, i32, u32);
int TRT_GUEST_ABI trt_D3D11CreateDevice(void* adapter, u32 driver_type, void* software,
                                        u32 flags, const void* feature_levels,
                                        u32 feature_level_count, u32 sdk_version,
                                        void** out_device, u32* out_level, void** out_context);
int TRT_GUEST_ABI trt_D3D11CreateDeviceAndSwapChain(void* adapter, u32 driver_type,
                                        void* software, u32 flags,
                                        const void* feature_levels,
                                        u32 feature_level_count, u32 sdk_version,
                                        void* swapchain_desc, void** out_swapchain,
                                        void** out_device, u32* out_level,
                                        void** out_context);
int TRT_GUEST_ABI trt_CreateDXGIFactory2(u32 flags, void* riid, void** out_factory);
int TRT_GUEST_ABI trt_DXGIGetDebugInterface1(u32 flags, void* riid, void** out_debug);
int TRT_GUEST_ABI trt_D3D11On12CreateDevice(
    void* device, u32 flags, const void* levels, u32 level_count,
    void* const* queues, u32 num_queues, u32 node_mask,
    void** out_device, void** out_ctx, u32* out_level);
}

// Weak-override settings stubs (default to pre-TFX off / uncapped / vsync=1
// so all earlier tests behave identically until Phase 3 sets per-test values).
static int g_test_tfx_upscale = 0;
static int g_test_tfx_mode = 0;
static int g_test_tfx_w = 1280;
static int g_test_tfx_h = 720;
static int g_test_tfx_sharp = 80;
static int g_test_tfx_dis_depth = 0;
static int g_test_tfx_dis_hud = 0;
static int g_test_tfx_dis_cam = 0;
static int g_test_tfx_fg_mode = 0;       // 0=off, 1=auto, 2=on
static int g_test_tfx_profile_fg = 0;
static int g_test_tfx_profile_depth = 2; // flow-only
static const char* g_test_tfx_profile_reason = "";
static int g_test_frame_cap = 0;
static int g_test_vsync = 1;

extern "C" {
u64 trt_telemetry_presents(void);
void trt_telemetry_note_present(int hr);
int trt_settings_tfx_upscale_int(void) { return g_test_tfx_upscale; }
int trt_settings_tfx_mode_int(void) { return g_test_tfx_mode; }
int trt_settings_tfx_internal_width_int(void) { return g_test_tfx_w; }
int trt_settings_tfx_internal_height_int(void) { return g_test_tfx_h; }
int trt_settings_tfx_sharpness_int(void) { return g_test_tfx_sharp; }
int trt_settings_tfx_disable_depth_int(void) { return g_test_tfx_dis_depth; }
int trt_settings_tfx_disable_hud_int(void) { return g_test_tfx_dis_hud; }
int trt_settings_tfx_disable_camera_int(void) { return g_test_tfx_dis_cam; }
int trt_settings_tfx_frame_gen_int(void) { return g_test_tfx_fg_mode; }
int trt_settings_tfx_profile_fg_int(void) { return g_test_tfx_profile_fg; }
int trt_settings_tfx_profile_depth_int(void) { return g_test_tfx_profile_depth; }
const char* trt_settings_tfx_profile_reason_str(void) { return g_test_tfx_profile_reason; }
int trt_settings_frame_rate_cap_int(void) { return g_test_frame_cap; }
int trt_settings_vsync_int(void) { return g_test_vsync; }
}

// ---------------- mmap backend ----------------
namespace {

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;

// named log-line capture (the feature-level contract is diagnosed by log)
char g_log_capture[256][256];
int g_log_capture_used = 0;
int log_contains(const char* needle) {
  for (int i = 0; i < g_log_capture_used; ++i)
    if (strstr(g_log_capture[i], needle)) return 1;
  return 0;
}

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
    // ASan's shadow gap swallows the guest's usual preferred bases
    // (0x140000000 is INSIDE it — measured "unknown-crash" false positives):
    // under sanitizers, let the kernel pick and let the loader relocate.
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && \
    (defined(__clang__) && __has_feature(address_sanitizer)))
    const uintptr_t gap_lo = 0x00008fff7000ull, gap_hi = 0x02008fff6fffull;
    if (preferred_base >= gap_lo && preferred_base <= gap_hi) preferred_base = 0;
#endif
    if (preferred_base)
      p = mmap((void*)(uintptr_t)preferred_base, bytes, PROT_READ | PROT_WRITE,
               MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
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
int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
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
void linux_log(const char* line) {
  // capture for contract assertions (feature-level negotiation logs)
  if (g_log_capture_used < (int)(sizeof(g_log_capture) / sizeof(g_log_capture[0]))) {
    snprintf(g_log_capture[g_log_capture_used++], sizeof(g_log_capture[0]),
             "%s", line);
  }
  printf("  [trt] %s\n", line);
}

// ---------------- the fake host GPU ----------------
// Every fake object is { vtable pointer } - the COM layout the guest expects.
struct com_object { const void** vtbl; };

// what the guest actually reached
int g_created_rtv = 0;
int g_cleared = 0;
int g_drew = 0;
int g_presented = 0;
int g_enumerated_adapter = 0;

// fake object identities (the guest must land on THESE)
com_object g_device_obj = {nullptr};
com_object g_context_obj = {nullptr};
com_object g_swapchain_obj = {nullptr};
com_object g_real_factory_obj = {nullptr};
com_object g_adapter_obj = {nullptr};
com_object g_texture_obj = {nullptr};
com_object g_rtv_obj = {nullptr};

extern "C" void* g_fake_context;
extern "C" void* g_fake_device;
extern "C" void* g_fake_swapchain;
extern "C" void* g_fake_texture;
extern "C" void* g_fake_rtv;
extern "C" void* g_fake_adapter;

// generic stub: every SDK slot returns S_OK; the interesting ones are below
extern "C" TRT_GUEST_ABI int fake_generic_hr(void*, void*, void*, void*) { return 0; }

static u32 g_requested_width, g_requested_height;
static u32 g_requested_swapchain_format;
static u32 g_requested_swapchain_buffers;
static u32 g_requested_sample_count, g_requested_sample_quality;
static u32 g_requested_swap_effect;
static unsigned g_prepare_presents;
static int TRT_GUEST_ABI get_alternate_backbuffer(u32 index, const void*, void** out) {
  if (!out || index != 0) return (int)0x887a0001u;
  *out = g_fake_rtv;
  return 0;
}
static void TRT_GUEST_ABI prepare_present() {
  ++g_prepare_presents;
}
static unsigned g_tfx_upscale_calls = 0;
static int g_tfx_upscale_result = 0;
static trt_tfx_present_desc g_last_tfx_desc{};
static int TRT_GUEST_ABI mock_upscale_present(const trt_tfx_present_desc* desc) {
  ++g_tfx_upscale_calls;
  if (desc) g_last_tfx_desc = *desc;
  return g_tfx_upscale_result;
}
static unsigned g_pre_hud_captures = 0;
static void TRT_GUEST_ABI mock_capture_pre_hud() {
  ++g_pre_hud_captures;
}
static int g_swapchain_format_result;
static int TRT_GUEST_ABI set_swapchain_format(u32 width, u32 height, u32 format,
                                              u32 buffer_count, u32 swap_effect,
                                           u32 sample_count, u32 sample_quality) {
  g_requested_width = width;
  g_requested_height = height;
  g_requested_swapchain_format = format;
  g_requested_sample_count = sample_count;
  g_requested_sample_quality = sample_quality;
  g_requested_swapchain_buffers = buffer_count;
  g_requested_swap_effect = swap_effect;
  return g_swapchain_format_result;
}

static unsigned g_added_refs;
extern "C" TRT_GUEST_ABI u32 fake_AddRef(void*) {
  return ++g_added_refs;
}

// --- device ---
static com_object g_fake_tex_pool[16]{};
static unsigned g_fake_tex_next = 0;
static com_object g_fake_dsv_pool[16]{};
static unsigned g_fake_dsv_next = 0;
static com_object g_fake_state_pool[16]{};
static unsigned g_fake_state_next = 0;
static const void* g_dummy_com_vtbl[4] = {
    (const void*)&fake_generic_hr,
    (const void*)&fake_AddRef,
    (const void*)&fake_generic_hr,
    nullptr,
};
static void* alloc_dummy_com(com_object* pool, unsigned& cursor) {
  com_object* obj = &pool[cursor % 16u];
  ++cursor;
  obj->vtbl = g_dummy_com_vtbl;
  return obj;
}

extern "C" TRT_GUEST_ABI int fake_dev_CreateTexture2D(void*, const void*, const void*, void** out) {
  if (out) *out = alloc_dummy_com(g_fake_tex_pool, g_fake_tex_next);
  return 0;
}
extern "C" TRT_GUEST_ABI int fake_dev_CreateDepthStencilView(void*, void*, const void*, void** out) {
  if (out) *out = alloc_dummy_com(g_fake_dsv_pool, g_fake_dsv_next);
  return 0;
}
extern "C" TRT_GUEST_ABI int fake_dev_CreateStateObj(void*, const void*, void** out) {
  if (out) *out = alloc_dummy_com(g_fake_state_pool, g_fake_state_next);
  return 0;
}
extern "C" TRT_GUEST_ABI int fake_dev_CreateRenderTargetView(void* self, void* back,
                                               void* desc, void** out) {
  (void)self; (void)back; (void)desc;
  ++g_created_rtv;
  if (out) *out = g_fake_rtv;
  return 0;
}
extern "C" TRT_GUEST_ABI int fake_dev_GetImmediateContext(void* self, void** out) {
  (void)self;
  if (out) *out = g_fake_context;
  return 0;
}

// ID3D11Device: 3 (IUnknown) + 40 own methods = 43 slots
const void* g_dev_vtbl[43] = {
    [0] = (const void*)&fake_generic_hr,   // QueryInterface
    [1] = (const void*)&fake_AddRef,   // AddRef
    [2] = (const void*)&fake_generic_hr,   // Release
    [3] = (const void*)&fake_generic_hr,   // CreateBuffer
    [4] = (const void*)&fake_generic_hr,   // CreateTexture1D
    [5] = (const void*)&fake_dev_CreateTexture2D,
    [6] = (const void*)&fake_generic_hr,   // CreateTexture3D
    [7] = (const void*)&fake_generic_hr,   // CreateShaderResourceView
    [8] = (const void*)&fake_generic_hr,   // CreateUnorderedAccessView
    [9] = (const void*)&fake_dev_CreateRenderTargetView,
    [10] = (const void*)&fake_dev_CreateDepthStencilView,
    [11] = (const void*)&fake_generic_hr,  // CreateInputLayout
    [12] = (const void*)&fake_generic_hr,  // CreateVertexShader
    [13] = (const void*)&fake_generic_hr,  // CreateGeometryShader
    [14] = (const void*)&fake_generic_hr,  // CreateGeometryShaderWithStreamOutput
    [15] = (const void*)&fake_generic_hr,  // CreatePixelShader
    [16] = (const void*)&fake_generic_hr,  // CreateHullShader
    [17] = (const void*)&fake_generic_hr,  // CreateDomainShader
    [18] = (const void*)&fake_generic_hr,  // CreateComputeShader
    [19] = (const void*)&fake_generic_hr,  // CreateClassLinkage
    [20] = (const void*)&fake_dev_CreateStateObj,  // CreateBlendState
    [21] = (const void*)&fake_dev_CreateStateObj,  // CreateDepthStencilState
    [22] = (const void*)&fake_dev_CreateStateObj,  // CreateRasterizerState
    [23] = (const void*)&fake_generic_hr,  // CreateSamplerState
    [24] = (const void*)&fake_generic_hr,  // CreateQuery
    [25] = (const void*)&fake_generic_hr,  // CreatePredicate
    [26] = (const void*)&fake_generic_hr,  // CreateCounter
    [27] = (const void*)&fake_generic_hr,  // CreateDeferredContext
    [28] = (const void*)&fake_generic_hr,  // OpenSharedResource
    [29] = (const void*)&fake_generic_hr,  // CheckFormatSupport
    [30] = (const void*)&fake_generic_hr,  // CheckMultisampleQualityLevels
    [31] = (const void*)&fake_generic_hr,  // CheckCounterInfo
    [32] = (const void*)&fake_generic_hr,  // CheckCounter
    [33] = (const void*)&fake_generic_hr,  // CheckFeatureSupport
    [34] = (const void*)&fake_generic_hr,  // GetPrivateData
    [35] = (const void*)&fake_generic_hr,  // SetPrivateData
    [36] = (const void*)&fake_generic_hr,  // SetPrivateDataInterface
    [37] = (const void*)&fake_generic_hr,  // GetFeatureLevel
    [38] = (const void*)&fake_generic_hr,  // GetCreationFlags
    [39] = (const void*)&fake_generic_hr,  // GetDeviceRemovedReason
    [40] = (const void*)&fake_dev_GetImmediateContext,
    [41] = (const void*)&fake_generic_hr,  // SetExceptionMode
    [42] = (const void*)&fake_generic_hr,  // GetExceptionMode
};

// --- device context ---
extern "C" TRT_GUEST_ABI void fake_ctx_ClearRenderTargetView(void*, void*, const float*) {
  ++g_cleared;
}
extern "C" TRT_GUEST_ABI void fake_ctx_Draw(void*, u32, u32) { ++g_drew; }
extern "C" TRT_GUEST_ABI void fake_ctx_OMSetRenderTargets(void*, u32, void**, void**) {}
extern "C" TRT_GUEST_ABI void fake_ctx_VSSetShader(void*, void*, void**, u32) {}
extern "C" TRT_GUEST_ABI void fake_ctx_PSSetShader(void*, void*, void**, u32) {}
extern "C" TRT_GUEST_ABI void fake_ctx_IASetPrimitiveTopology(void*, u32) {}

// ID3D11DeviceContext: 3 + 112 = 115 slots
const void* g_ctx_vtbl[115] = {
    [0] = (const void*)&fake_generic_hr,
    [1] = (const void*)&fake_AddRef,
    [2] = (const void*)&fake_generic_hr,
    [9] = (const void*)&fake_ctx_PSSetShader,           // PSSetShader
    [11] = (const void*)&fake_ctx_VSSetShader,          // VSSetShader
    [13] = (const void*)&fake_ctx_Draw,                 // Draw
    [24] = (const void*)&fake_ctx_IASetPrimitiveTopology,
    [33] = (const void*)&fake_ctx_OMSetRenderTargets,   // OMSetRenderTargets
    [50] = (const void*)&fake_ctx_ClearRenderTargetView,
};

// --- swapchain ---
extern "C" TRT_GUEST_ABI int fake_sc_GetBuffer(void* self, u32 index, const void* iid,
                                  void** out) {
  (void)self; (void)index; (void)iid;
  if (out) *out = g_fake_texture;
  return 0;
}
extern "C" TRT_GUEST_ABI int fake_sc_Present(void* self, u32 sync, u32 flags) {
  (void)self; (void)sync; (void)flags;
  ++g_presented;
  return 0;
}

int g_native_resize_status = 0;
unsigned g_native_resize_calls = 0;
unsigned g_native_resize1_calls = 0;
int TRT_GUEST_ABI mock_native_resize(void*, u32, u32, u32, u32, u32) {
  ++g_native_resize_calls;
  return g_native_resize_status;
}
int TRT_GUEST_ABI mock_native_resize1(void*, u32, u32, u32, u32, u32,
                                      const u32*, void* const*) {
  ++g_native_resize1_calls;
  return g_native_resize_status;
}

const void* g_sc_vtbl[41] = {
    [0] = (const void*)&fake_generic_hr,
    [1] = (const void*)&fake_AddRef,
    [2] = (const void*)&fake_generic_hr,
    [8] = (const void*)&fake_sc_Present,   // Present
    [9] = (const void*)&fake_sc_GetBuffer, // GetBuffer
    [13] = (const void*)&mock_native_resize,
    [39] = (const void*)&mock_native_resize1,
};

// --- the console's real factory (the one the shim forwards to) ---
extern "C" TRT_GUEST_ABI int fake_real_EnumAdapters1(void* self, u32 index, void** adapter) {
  (void)self; (void)index;
  ++g_enumerated_adapter;
  if (adapter) *adapter = g_fake_adapter;
  return 0;
}
extern "C" TRT_GUEST_ABI int fake_real_EnumAdapters(void* self, u32 index, void** adapter) {
  (void)self; (void)index;
  ++g_enumerated_adapter;
  if (adapter) *adapter = g_fake_adapter;
  return 0;
}
// IDXGIFactory2: 3 + 22 = 25 slots
const void* g_real_factory_vtbl[25] = {
    [0] = (const void*)&fake_generic_hr,
    [1] = (const void*)&fake_generic_hr,
    [2] = (const void*)&fake_generic_hr,
    [7] = (const void*)&fake_real_EnumAdapters,
    [12] = (const void*)&fake_real_EnumAdapters1,
};

u8* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* buf = (u8*)malloc((size_t)n);
  const size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  *size = got;
  return buf;
}

u64 win64_call(void* fn, u64 a, u64 b, u64 c) {
  u64 args[3] = {a, b, c};
  u64 ret;
  asm volatile(
    "movq %[a0], %%rcx\n"
    "movq %[a1], %%rdx\n"
    "movq %[a2], %%r8\n"
    "subq $48, %%rsp\n"
    "call *%[fn]\n"
    "addq $48, %%rsp\n"
    : "=a"(ret)
    : [a0] "m"(args[0]), [a1] "m"(args[1]), [a2] "m"(args[2]),
      [fn] "r"(fn)
    : "rcx", "rdx", "r8", "r9", "r10", "r11",
      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "memory", "cc");
  return ret;
}

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

} // namespace

extern "C" void* g_fake_context = (void*)&g_context_obj;
extern "C" void* g_fake_device = (void*)&g_device_obj;
extern "C" void* g_fake_swapchain = (void*)&g_swapchain_obj;
extern "C" void* g_fake_texture = (void*)&g_texture_obj;
extern "C" void* g_fake_rtv = (void*)&g_rtv_obj;
extern "C" void* g_fake_adapter = (void*)&g_adapter_obj;

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_d3d <guest.exe>\n");
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();

  // publish the "host GPU" to the bridge
  trt_gpu_hooks hooks{};
  hooks.device = g_fake_device;
  hooks.context = g_fake_context;
  hooks.swapchain = g_fake_swapchain;
  hooks.factory = &g_real_factory_obj;
  hooks.feature_level = 0xb000;  // D3D_FEATURE_LEVEL_11_0 (Series-class host)
  hooks.width = 1280;
  hooks.height = 720;
  trt_gpu_set_hooks(&hooks);

  // wire the fake COM objects to their vtables
  g_device_obj.vtbl = g_dev_vtbl;
  g_context_obj.vtbl = g_ctx_vtbl;
  g_swapchain_obj.vtbl = g_sc_vtbl;
  g_real_factory_obj.vtbl = g_real_factory_vtbl;

  printf("tiramisu D3D11/DXGI bridge test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3d11/dxgi imports bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s (%s)\n", trt_errstr(rc),
           img ? img->last_detail : "no image");
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0xff)\n", (unsigned long long)ret);
  CHECK(ret == 0xFFull, "guest completed the whole D3D11 frame");

  CHECK(g_enumerated_adapter == 1,
        "adapter enumeration reached the console's real factory");
  CHECK(g_created_rtv == 1, "guest created a render target on the host device");
  CHECK(g_cleared == 1, "guest cleared the host's render target");
  CHECK(g_drew == 1, "guest issued a draw on the host's context");
  CHECK(g_presented == 1,
        "guest presented into the HOST's swapchain (not its own)");

  // ---- Stage 3: D3D11 feature-level contract (direct bridge calls) ----
  printf("\nfeature-level contract (Windows semantics):\n");
  g_log_capture_used = 0;
  void* dev = nullptr;
  void* ctx = nullptr;
  u32 got_level = 0;

  // {12_1, 11_1, 11_0} on an 11_0 host -> falls through to 11_0, S_OK
  const u32 req_modern[] = {0xc100, 0xb100, 0xb000};
  g_added_refs = 0;
  int hr = trt_D3D11CreateDevice(nullptr, 1, nullptr, 0, req_modern, 3, 7,
                                 &dev, &got_level, &ctx);
  CHECK(hr == 0 && got_level == 0xb000,
        "request {12_1, 11_1, 11_0} on FL 11_0 host -> S_OK, FL 0xb000");
  CHECK(g_added_refs == 2, "D3D11CreateDevice retains the returned device and context");
  CHECK(log_contains("d3d: guest requests FL 0xC100, host max 0xB000 - skipped") &&
            log_contains("d3d: guest requests FL 0xB100, host max 0xB000 - skipped"),
        "skipped levels each get the named skip log");

  // {11_1} only on an 11_0 host -> E_INVALIDARG + the named unmet log
  g_log_capture_used = 0;
  const u32 req_111[] = {0xb100};
  got_level = 0xdeadbeef;
  hr = trt_D3D11CreateDevice(nullptr, 1, nullptr, 0, req_111, 1, 7, &dev,
                             &got_level, &ctx);
  CHECK((u32)hr == 0x80070057u,
        "request {11_1} only on FL 11_0 host -> E_INVALIDARG");
  CHECK(got_level == 0xdeadbeef, "out_level untouched on contract failure");
  CHECK(log_contains("d3d: guest minimum FL 0xB100 unmet (host max 0xB000) -> "
                     "E_INVALIDARG"),
        "unmet minimum logs the modern-engine diagnosis line");

  // NULL request -> host real level, S_OK (existing behavior kept)
  got_level = 0;
  hr = trt_D3D11CreateDevice(nullptr, 1, nullptr, 0, nullptr, 0, 7, &dev,
                             &got_level, &ctx);
  CHECK(hr == 0 && got_level == 0xb000,
        "NULL request -> S_OK with the host's real level");

  // {10_1, 10_0} -> first supported is 10_1
  const u32 req_legacy[] = {0xa100, 0xa000};
  got_level = 0;
  hr = trt_D3D11CreateDevice(nullptr, 1, nullptr, 0, req_legacy, 2, 7, &dev,
                             &got_level, &ctx);
  CHECK(hr == 0 && got_level == 0xa100,
        "request {10_1, 10_0} -> S_OK with FL 0xa100 (first supported)");
  CHECK(log_contains("d3d: FL contract -> 0xA100 (requested 2 levels)"),
        "final pick logged as the contract line");

  // Readback accounting ignores texture pitch padding and alpha-only black.
  const u8 pixels[24] = {
      0, 0, 0, 255, 120, 0, 0, 0, 255, 255, 255, 255,
      0, 0, 200, 255, 12, 12, 12, 255, 255, 255, 255, 255
  };
  CHECK(trt_gpu_count_lit_rgb32(pixels, 2, 2, 12) == 2,
        "surface probe counts RGB content and excludes alpha and row padding");
  CHECK(trt_gpu_count_lit_rgb32(pixels, 4, 2, 12) == 0,
        "surface probe refuses an invalid row pitch");

  // Combined creation must deliver the same desktop compatibility proxy
  // as the factory, including the virtual backbuffer and present hooks.
  void* sc = nullptr;
  const u32 req_asc[] = {0xb100, 0xb000};
  u32 desc[18] = {};
  desc[0] = 1024;
  desc[1] = 576;
  desc[4] = 29;  // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
  desc[7] = 4;   // Multisampled desktop DISCARD backbuffer.
  desc[8] = 1;
  desc[10] = 2;
  desc[15] = 0;   // DXGI_SWAP_EFFECT_DISCARD
  hooks.configure_d3d11_swapchain = &set_swapchain_format;
  hooks.get_d3d11_backbuffer = &get_alternate_backbuffer;
  hooks.prepare_d3d11_present = &prepare_present;
  trt_gpu_set_hooks(&hooks);
  trt_gpu_reset_render_stats();
  g_added_refs = 0;
  got_level = 0;
  hr = trt_D3D11CreateDeviceAndSwapChain(nullptr, 1, nullptr, 0, req_asc, 2, 7,
                                         desc, &sc, &dev, &got_level, &ctx);
  CHECK(hr == 0 && got_level == 0xb000 && sc && sc != g_fake_swapchain,
        "combined creation returns the compatibility proxy");
  CHECK(g_requested_width == 1024 && g_requested_height == 576 &&
            g_requested_swapchain_format == 29 && g_requested_swapchain_buffers == 2 &&
            g_requested_swap_effect == 0,
        "combined creation forwards guest dimensions, format, buffer count and swap effect");
  CHECK(g_requested_sample_count == 4 && g_requested_sample_quality == 1,
        "combined creation requests a real multisampled host texture");
  CHECK(trt_gpu_d3d11_uses_stable_backbuffer(2, 0) &&
            !trt_gpu_d3d11_uses_stable_backbuffer(2, 3),
        "desktop DISCARD gets a stable backbuffer while native flip keeps rotating");
  CHECK(g_added_refs == 2, "combined creation retains the device and context");
  if (sc && sc != g_fake_swapchain) {
    const void** vt = *(const void***)sc;
    using buffer_fn = int (TRT_GUEST_ABI *)(void*, u32, const void*, void**);
    using present_fn = int (TRT_GUEST_ABI *)(void*, u32, u32);
    using get_desc_fn = int (TRT_GUEST_ABI *)(void*, void*);
    using resize_fn = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32);
    using index_fn = u32 (TRT_GUEST_ABI *)(void*);
    u32 reported[18]{};
    CHECK(((get_desc_fn)vt[12])(sc, reported) == 0 &&
              reported[0] == 1024 && reported[1] == 576 &&
              reported[4] == 29 && reported[10] == 2 && reported[15] == 0,
          "GetDesc describes the guest sRGB desktop chain");
    CHECK(reported[7] == 4 && reported[8] == 1,
          "desktop GetDesc preserves the multisample count and quality");
    u32 reported1[12] = {};
    CHECK(((get_desc_fn)vt[18])(sc, reported1) == 0 &&
              reported1[4] == 4 && reported1[5] == 1,
          "GetDesc1 preserves the same multisample description");
    CHECK(((index_fn)vt[36])(sc) == 0, "stable backbuffer stays at index zero");
    CHECK(((resize_fn)vt[13])(sc, 0, 1280, 720, 0, 0) == 0 &&
              g_requested_width == 1280 && g_requested_height == 720 &&
              g_requested_swapchain_buffers == 2 && g_requested_swap_effect == 0,
          "ResizeBuffers retains the guest count and swap effect for zero count");
    CHECK(g_requested_sample_count == 4 && g_requested_sample_quality == 1,
          "ResizeBuffers keeps the original sample configuration");
    void* buffer = nullptr;
    CHECK(((buffer_fn)vt[9])(sc, 0, nullptr, &buffer) == 0 && buffer == g_fake_rtv,
          "combined swapchain exposes the virtual guest backbuffer");
    CHECK(((present_fn)vt[8])(sc, 0, 1u) == 0 && g_prepare_presents == 0,
          "combined swapchain skips preparation for a test present");
    CHECK(((present_fn)vt[8])(sc, 0, 0) == 0 && g_prepare_presents == 1,
          "combined swapchain copies the virtual surface for a real present");
  }
  trt_gpu_render_stats stats{};
  trt_gpu_get_render_stats(&stats);
  CHECK(stats.d3d11_device_calls == 1 && stats.d3d11_swapchains == 1 &&
            stats.d3d11_get_buffer_calls == 1 && stats.d3d11_present_calls == 1 &&
            stats.d3d11_successful_presents == 1 &&
            stats.d3d11_stable_backbuffer == 1 && stats.d3d11_buffer_count == 2,
        "render counters exclude test presents and report the virtual surface");
  CHECK(stats.d3d11_width == 1280 && stats.d3d11_height == 720,
        "render counters report the last successful guest size");
  // --- the FNA present hook counts frames that bypass the bridge proxy ---
  // FNA guests present the host swapchain from their own thread, so their
  // frames never go through fake_sc_Present/record_present. The driver
  // reports them with trt_telemetry_note_present, which must land in
  // exactly the same counters.
  trt_gpu_reset_render_stats();
  trt_telemetry_note_present(0);
  trt_telemetry_note_present(0);
  trt_telemetry_note_present(0);
  CHECK(trt_telemetry_presents() == 3,
        "fna present hook increments the telemetry present counter");
  trt_gpu_get_render_stats(&stats);
  CHECK(stats.d3d11_successful_presents == 3,
        "fna present hook increments successful presents in render stats");
  trt_telemetry_note_present((int) 0x887A0005);  // DXGI_ERROR_DEVICE_REMOVED
  CHECK(trt_telemetry_presents() == 3,
        "a failed present does not increment the visible count");
  trt_gpu_get_render_stats(&stats);
  CHECK(stats.d3d11_successful_presents == 3,
        "a failed present does not increment successful presents");
  desc[15] = 3;  // DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
  hr = trt_D3D11CreateDeviceAndSwapChain(nullptr, 1, nullptr, 0, req_asc, 2, 7,
                                         desc, &sc, &dev, &got_level, &ctx);
  CHECK(static_cast<u32>(hr) == 0x887a0001u && !sc && !dev && !ctx,
        "DXGI rejects a multisampled flip swap chain");
  desc[15] = 0;


  g_swapchain_format_result = (int)0x80070057u;
  g_added_refs = 0;
  hr = trt_D3D11CreateDeviceAndSwapChain(nullptr, 1, nullptr, 0, req_asc, 2, 7,
                                         desc, &sc, &dev, nullptr, &ctx);
  CHECK(hr == g_swapchain_format_result && !sc && !dev && !ctx && g_added_refs == 0,
        "failed combined creation clears outputs and does not retain COM objects");
  g_swapchain_format_result = 0;
  g_prepare_presents = 0;
  g_presented = 1;  // Restore the count from the guest frame above.
  hooks.configure_d3d11_swapchain = nullptr;
  hooks.get_d3d11_backbuffer = nullptr;
  hooks.prepare_d3d11_present = nullptr;
  trt_gpu_set_hooks(&hooks);

  // AndSwapChain: {9_1} -> 9_1
  const u32 req_91[] = {0x9100};
  got_level = 0;
  hr = trt_D3D11CreateDeviceAndSwapChain(nullptr, 1, nullptr, 0, req_91, 1, 7,
                                         nullptr, &sc, &dev, &got_level, &ctx);
  CHECK(hr == 0 && got_level == 0x9100,
        "AndSwapChain {9_1} -> S_OK, FL 0x9100");

  // ---- DXGI 3-arg CreateDXGIFactory2, 4-arg CreateSwapChain, UWP safety ----
  void* dxgi_fac = nullptr;
  hr = trt_CreateDXGIFactory2(0, nullptr, &dxgi_fac);
  CHECK(hr == 0 && dxgi_fac != nullptr,
        "CreateDXGIFactory2(0, riid, out) 3-arg returns wrapped factory");
  if (dxgi_fac) {
    const void** fvt = *(const void***)dxgi_fac;
    using enum_t = int (TRT_GUEST_ABI *)(void*, u32, void**);
    using csc_t = int (TRT_GUEST_ABI *)(void*, void*, void*, void**);
    using hwnd_sc_fn = int (TRT_GUEST_ABI *)(void*, void*, void*, void*, void*, void*, void**);
    void* adp = nullptr;
    const int ehr = ((enum_t)fvt[7])(dxgi_fac, 0, &adp);
    CHECK(ehr == 0 && adp == g_fake_adapter && g_enumerated_adapter == 2,
          "IDXGIFactory::EnumAdapters delegates via TRT_GUEST_ABI");

    void* proxy_sc = nullptr;
    const int schr = ((csc_t)fvt[10])(dxgi_fac, dev, nullptr, &proxy_sc);
    CHECK(schr == 0 && proxy_sc != nullptr,
          "IDXGIFactory::CreateSwapChain (4-arg) yields proxy swapchain");
    if (proxy_sc) {
      const void** svt = *(const void***)proxy_sc;
      using parent_fn = int (TRT_GUEST_ABI *)(void*, const void*, void**);
      using ref_fn = u32 (TRT_GUEST_ABI *)(void*);
      struct Guid { u32 data1; u16 data2, data3; u8 data4[8]; };
      const Guid factory_iid{0x7b7166ec, 0x21c7, 0x44ae, {0xb2,0x1a,0xc9,0xae,0x32,0x1a,0xe3,0x69}};
      const Guid adapter_iid{0x2411e7e1, 0x12ac, 0x4ccf, {0xbd,0x14,0x97,0x98,0xe8,0x53,0x4d,0xc0}};
      const Guid unknown{};
      constexpr int no_interface = static_cast<int>(0x80004002u);
      void* parent = nullptr;
      const u32 baseline = ((ref_fn)fvt[1])(dxgi_fac);
      ((ref_fn)fvt[2])(dxgi_fac);
      CHECK(((parent_fn)svt[6])(proxy_sc, &factory_iid, &parent) == 0 && parent == dxgi_fac,
            "swap chain exposes the same guest factory that created it");
      if (parent == dxgi_fac) {
        CHECK(((ref_fn)fvt[2])(parent) + 1 == baseline, "parent query owns one factory reference");
      }
      parent = proxy_sc;
      CHECK(((parent_fn)svt[6])(proxy_sc, &unknown, &parent) == no_interface && !parent,
            "swap chain clears the parent for an unsupported interface");
      parent = proxy_sc;
      CHECK(((parent_fn)fvt[6])(dxgi_fac, &factory_iid, &parent) == no_interface && !parent,
            "root DXGI factory has no parent");
      struct { u32 fields[5]; u32 guard[2]; } fullscreen{
          {9, 9, 9, 9, 9}, {0xababababu, 0xcdcdcdcdu}};
      using fullscreen_desc_t = int (TRT_GUEST_ABI *)(void*, void*);
      CHECK(((fullscreen_desc_t)svt[19])(proxy_sc, fullscreen.fields) == 0 &&
                fullscreen.fields[0] == 0 && fullscreen.fields[1] == 0 &&
                fullscreen.fields[2] == 0 && fullscreen.fields[3] == 0 &&
                fullscreen.fields[4] == 1,
            "GetFullscreenDesc writes Windowed at the Win32 ABI offset");
      CHECK(fullscreen.guard[0] == 0xababababu && fullscreen.guard[1] == 0xcdcdcdcdu,
            "GetFullscreenDesc stays within the 20-byte structure");
      using fs_t = int (TRT_GUEST_ABI *)(void*, int, void*);
      using rb_t = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32);
      using pres_t = int (TRT_GUEST_ABI *)(void*, u32, u32);
      CHECK(((fs_t)svt[10])(proxy_sc, 1, nullptr) == static_cast<int>(0x887A0022u),
            "exclusive fullscreen reports DXGI_ERROR_NOT_CURRENTLY_AVAILABLE");
      CHECK(((fs_t)svt[10])(proxy_sc, 0, nullptr) == 0 &&
                ((fs_t)svt[10])(proxy_sc, 0, adp) == static_cast<int>(0x887A0001u),
            "returning to windowed mode requires a null target");
      CHECK(((rb_t)svt[13])(proxy_sc, 2, 1920, 1080, 87, 0) == 0,
            "IDXGISwapChain::ResizeBuffers handles fixed CoreWindow cleanly");
      CHECK(((pres_t)svt[8])(proxy_sc, 0, 0x200u) == 0 && g_presented == 2,
            "IDXGISwapChain::Present strips ALLOW_TEARING and forwards");
      constexpr int invalid_resize = static_cast<int>(0x887A0001u);
      hooks.swapchain3 = g_fake_swapchain;
      trt_gpu_set_hooks(&hooks);
      g_native_resize_status = invalid_resize;
      g_native_resize_calls = g_native_resize1_calls = 0;
      CHECK(((rb_t)svt[13])(proxy_sc, 2, 1920, 1080, 87, 0) == invalid_resize,
            "a native ResizeBuffers failure reaches the guest");
      using resize1_fn = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32,
                                              const u32*, void* const*);
      CHECK(((resize1_fn)svt[39])(proxy_sc, 2, 1920, 1080, 87, 0, nullptr,
                                  nullptr) == invalid_resize &&
                g_native_resize1_calls == 1 && g_native_resize_calls == 1,
            "a failed ResizeBuffers1 is not retried via an incompatible API");
      g_native_resize_status = 0;

      trt_input_display_size(1920, 1080);
      using output_fn = int (TRT_GUEST_ABI *)(void*, void**);
      void* output = nullptr;
      CHECK(((output_fn)svt[15])(proxy_sc, &output) == 0 && output,
            "the CoreWindow fallback supplies a virtual output");
      if (output) {
        const auto* ovt = *static_cast<const void***>(output);
        parent = output;
        CHECK(((parent_fn)ovt[6])(output, &factory_iid, &parent) == no_interface && !parent,
              "output rejects a factory IID when its parent is an adapter");
        void* adapter = nullptr;
        CHECK(((parent_fn)ovt[6])(output, &adapter_iid, &adapter) == 0 && adapter,
              "output returns its adapter for the adapter IID");
        if (adapter) {
          const auto* adapter_vt = *static_cast<const void***>(adapter);
          parent = nullptr;
          CHECK(((parent_fn)adapter_vt[6])(adapter, &factory_iid, &parent) == 0 && parent == dxgi_fac,
                "output to adapter to factory preserves guest factory identity");
          if (parent == dxgi_fac) ((ref_fn)fvt[2])(parent);
          ((ref_fn)adapter_vt[2])(adapter);
        }
        using modes_fn = int (TRT_GUEST_ABI *)(void*, u32, u32, u32*, void*);
        using closest_fn = int (TRT_GUEST_ABI *)(void*, const void*, void*, void*);
        u32 modes[2][7]{};
        u32 n = 2;
        CHECK(((modes_fn)ovt[8])(output, 28, 0, &n, modes) == 0 && n == 2,
              "the virtual output enumerates its two supported modes");
        u32 request[7]{320, 240, 75, 1, 28, 0, 0};
        u32 matched[7]{};
        CHECK(((closest_fn)ovt[9])(output, request, matched, dev) == 0 &&
                  memcmp(matched, modes[1], sizeof(matched)) == 0 &&
                  matched[0] == 1280 && matched[1] == 720,
              "closest mode matches an enumerated mode and its refresh rate");
        request[0] = request[1] = 0;
        CHECK(((closest_fn)ovt[9])(output, request, matched, dev) == 0 &&
                  memcmp(matched, modes[0], sizeof(matched)) == 0,
              "automatic mode selection uses the active display");
        request[1] = 720;
        CHECK(((closest_fn)ovt[9])(output, request, matched, dev) < 0,
              "a partially specified display mode is rejected");
        using release_fn = u32 (TRT_GUEST_ABI *)(void*);
        ((release_fn)ovt[2])(output);
      }
      hooks.configure_d3d11_swapchain = &set_swapchain_format;
      trt_gpu_set_hooks(&hooks);
      const u32 rgba_srgb = 29;
      CHECK(((rb_t)svt[13])(proxy_sc, 1, 1920, 1080, rgba_srgb, 0) == 0 &&
                g_requested_swapchain_format == rgba_srgb &&
                g_requested_swapchain_buffers == 1,
            "D3D11 ResizeBuffers forwards the format and buffer count");
      hooks.get_d3d11_backbuffer = &get_alternate_backbuffer;
      hooks.prepare_d3d11_present = &prepare_present;
      trt_gpu_set_hooks(&hooks);
      using get_buffer_t = int (TRT_GUEST_ABI *)(void*, u32, const void*, void**);
      void* guest_backbuffer = nullptr;
      CHECK(((get_buffer_t)svt[9])(proxy_sc, 0, nullptr, &guest_backbuffer) == 0 &&
                guest_backbuffer == g_fake_rtv,
            "D3D11 GetBuffer uses the host-provided guest texture");
      ((pres_t)svt[8])(proxy_sc, 0, 1u);
      CHECK(g_prepare_presents == 0, "Present test skips the host copy");
      ((pres_t)svt[8])(proxy_sc, 0, 0);
      CHECK(g_prepare_presents == 1, "Present copies from the guest texture");
      g_swapchain_format_result = (int)0x80070057u;
      CHECK(((rb_t)svt[13])(proxy_sc, 2, 1920, 1080, rgba_srgb, 0) ==
                g_swapchain_format_result,
            "D3D11 ResizeBuffers preserves a host format error");
      g_swapchain_format_result = 0;
      void* window = trt_CreateWindowExW(0, nullptr, nullptr, 0, 0, 0, 800, 600,
                                           nullptr, nullptr, nullptr, nullptr);
      u32 window_desc[12]{};
      window_desc[2] = 87;
      window_desc[7] = 1;
      void* window_chain = nullptr;
      const int window_hr = ((hwnd_sc_fn)fvt[15])(dxgi_fac, hooks.device, window,
          window_desc, nullptr, nullptr, &window_chain);
      CHECK(window_hr == 0 && window_chain && g_requested_width == 800 &&
                g_requested_height == 600,
            "zero-sized HWND swap chain uses the guest window client dimensions");
      if (window_chain) {
        const auto* window_vt = *static_cast<const void***>(window_chain);
        using get_hwnd_fn = int (TRT_GUEST_ABI *)(void*, void**);
        void* reported_window = nullptr;
        CHECK(((get_hwnd_fn)window_vt[20])(window_chain, &reported_window) == 0 &&
                  reported_window == window,
              "GetHwnd returns the HWND associated with the guest swap chain");
        using resize_target_fn = int (TRT_GUEST_ABI *)(void*, const void*);
        const u32 mode[7]{640, 360, 60, 1, 87, 0, 0};
        CHECK(((resize_target_fn)window_vt[14])(window_chain, mode) == 0 &&
                  g_requested_width == 800 && g_requested_height == 600,
              "windowed ResizeTarget leaves the backbuffer alone until ResizeBuffers");
        CHECK(((resize_target_fn)window_vt[14])(window_chain, nullptr) ==
                  static_cast<int>(0x887a0001u),
              "ResizeTarget rejects a null target mode");
        CHECK(((rb_t)window_vt[13])(window_chain, 0, 0, 0, 0, 0) == 0 &&
                  g_requested_width == 640 && g_requested_height == 360,
              "zero-sized ResizeBuffers follows the resized guest window");
        trt_gpu_resize_stats resize{};
        trt_gpu_get_resize_stats(&resize);
        CHECK(resize.target_calls == 2 && resize.buffer_calls >= 1 &&
                  resize.buffer_requested_width == 0 && resize.buffer_requested_height == 0 &&
                  resize.buffer_client_width == 640 && resize.buffer_client_height == 360 &&
                  resize.buffer_result == 0,
              "resize diagnostics report the zero request and resolved window geometry");

        const u32 empty_mode[7]{};
        i32 client[4]{};
        CHECK(((resize_target_fn)window_vt[14])(window_chain, empty_mode) == 0 &&
                  trt_GetClientRect(window, client) &&
                  client[2] == 640 && client[3] == 360 &&
                  g_requested_width == 640 && g_requested_height == 360,
              "windowed ResizeTarget with 0x0 preserves client rect without collapsing to 0x0");
        CHECK(((rb_t)window_vt[13])(window_chain, 0, 0, 0, 0, 0) == 0 &&
                  g_requested_width == 640 && g_requested_height == 360,
              "zero-sized ResizeBuffers after empty ResizeTarget retains 640x360");
        const u32 partial_mode[7]{1280, 0, 60, 1, 87, 0, 0};
        CHECK(((resize_target_fn)window_vt[14])(window_chain, partial_mode) == 0 &&
                  trt_GetClientRect(window, client) &&
                  client[2] == 1280 && client[3] == 360,
              "ResizeTarget with one zero dimension preserves the other client dimension");
        trt_gpu_get_resize_stats(&resize);
        trt_window_size_trace trace{};
        CHECK(trt_user32_window_size_trace(resize.client_window, &trace) &&
                  trace.initial_width == 800 && trace.initial_height == 600 &&
                  trace.empty_transitions == 0,
              "DXGI identifies the actual HWND and its initial client dimensions");
        trt_SetWindowPos(window, nullptr, 0, 0, 0, 0, 0x0001u);
        trt_SetWindowPos(window, nullptr, 0, 0, 0, 37, 0x0016u);
        trt_SetWindowPos(window, nullptr, 0, 0, 640, 360, 0x0016u);
        trt_SetWindowPos(window, nullptr, 0, 0, 0, 0, 0x0002u);
        CHECK(trt_user32_window_size_trace(resize.client_window, &trace) &&
                  trace.empty_transitions == 2 && trace.prior_width == 1280 &&
                  trace.prior_height == 360 && trace.empty_width == 0 &&
                  trace.empty_height == 37 && trace.empty_flags == 0x0016u,
              "Only actual transitions count and later changes preserve the first one");

      }
      hooks.configure_d3d11_swapchain = nullptr;
      hooks.get_d3d11_backbuffer = nullptr;
      hooks.prepare_d3d11_present = nullptr;
      trt_gpu_set_hooks(&hooks);
    }
  }

  void* dbg_if = (void*)(uintptr_t)0xdeadbeef;
  CHECK((u32)trt_DXGIGetDebugInterface1(0, nullptr, &dbg_if) == 0x80004002u &&
            dbg_if == nullptr,
        "DXGIGetDebugInterface1 -> E_NOINTERFACE fail-visible");
  void* on12_dev = (void*)(uintptr_t)0xdeadbeef;
  CHECK((u32)trt_D3D11On12CreateDevice(nullptr, 0, nullptr, 0, nullptr, 0, 0,
                                       &on12_dev, nullptr, nullptr) == 0x80004001u &&
            on12_dev == nullptr,
        "D3D11On12CreateDevice -> E_NOTIMPL fail-visible");

  // ---- TFX (Tiramisu Flux) Phase 0 policy & bridge integration ----
  printf("\nTFX (FSR 1 spatial upscaling) policy & bridge hooks:\n");
  {
    // Default-off no-op.
    const trt_tfx_config off_cfg{};
    CHECK(!off_cfg.enabled, "tfx_policy: config defaults to disabled");
    const trt_tfx_render_size off_sz =
        trt_tfx_resolve_render_size(off_cfg, 1920, 1080, 2560, 1440);
    CHECK(off_sz.width == 1920 && off_sz.height == 1080 && !off_sz.overridden,
          "tfx_policy: disabled config leaves render size unchanged");
    const trt_tfx_pass_plan off_plan =
        trt_tfx_select_pass(off_cfg, 1280, 720, 2560, 1440);
    CHECK(off_plan.pass == TRT_TFX_PASS_NONE,
          "tfx_policy: disabled config selects PASS_NONE");

    // Mode selection: auto/fsr1 at 1:1 -> RCAS_ONLY; integer -> centered integer; upscale -> EASU_RCAS.
    trt_tfx_config auto_cfg{};
    auto_cfg.enabled = true;
    auto_cfg.mode = TRT_TFX_MODE_AUTO;
    const trt_tfx_pass_plan auto_1to1 =
        trt_tfx_select_pass(auto_cfg, 1920, 1080, 1920, 1080);
    CHECK(auto_1to1.pass == TRT_TFX_PASS_RCAS_ONLY &&
              auto_1to1.viewport_width == 1920 && auto_1to1.viewport_height == 1080,
          "tfx_policy: auto at 1:1 selects RCAS_ONLY");

    trt_tfx_config fsr1_cfg{};
    fsr1_cfg.enabled = true;
    fsr1_cfg.mode = TRT_TFX_MODE_FSR1;
    const trt_tfx_pass_plan fsr1_1to1 =
        trt_tfx_select_pass(fsr1_cfg, 1280, 720, 1280, 720);
    CHECK(fsr1_1to1.pass == TRT_TFX_PASS_RCAS_ONLY,
          "tfx_policy: fsr1 at 1:1 selects RCAS_ONLY");

    const trt_tfx_pass_plan fsr1_up =
        trt_tfx_select_pass(fsr1_cfg, 1280, 720, 2560, 1440);
    CHECK(fsr1_up.pass == TRT_TFX_PASS_EASU_RCAS &&
              fsr1_up.viewport_width == 2560 && fsr1_up.viewport_height == 1440 &&
              (fsr1_up.easu_const0[0] || fsr1_up.easu_const1[0] ||
               fsr1_up.easu_const2[0] || fsr1_up.easu_const3[0]),
          "tfx_policy: upscale selects EASU_RCAS with populated FSR 1 constants");

    trt_tfx_config int_cfg{};
    int_cfg.enabled = true;
    int_cfg.mode = TRT_TFX_MODE_INTEGER;
    const trt_tfx_pass_plan int_exact =
        trt_tfx_select_pass(int_cfg, 1280, 720, 2560, 1440);
    CHECK(int_exact.pass == TRT_TFX_PASS_INTEGER &&
              int_exact.integer_scale == 2 &&
              int_exact.viewport_x == 0 && int_exact.viewport_y == 0 &&
              int_exact.viewport_width == 2560 && int_exact.viewport_height == 1440,
          "tfx_policy: integer mode computes exact 2x scale for 1280x720 -> 2560x1440");

    const trt_tfx_pass_plan int_centered =
        trt_tfx_select_pass(int_cfg, 800, 600, 1920, 1080);
    CHECK(int_centered.pass == TRT_TFX_PASS_INTEGER &&
              int_centered.integer_scale == 1 &&
              int_centered.viewport_width == 800 && int_centered.viewport_height == 600 &&
              int_centered.viewport_x == 560 && int_centered.viewport_y == 240,
          "tfx_policy: integer mode centers non-multiple viewport");

    const trt_tfx_pass_plan int_letterbox =
        trt_tfx_select_pass(int_cfg, 1280, 720, 2560, 1600);
    CHECK(int_letterbox.pass == TRT_TFX_PASS_INTEGER &&
              int_letterbox.integer_scale == 2 &&
              int_letterbox.viewport_width == 2560 && int_letterbox.viewport_height == 1440 &&
              int_letterbox.viewport_x == 0 && int_letterbox.viewport_y == 80,
          "tfx_policy: integer mode centers 2x viewport vertically on 16:10 display");

    // Render-size resolution: 720p cap, aspect ratio preservation, 0x0 native, RCAS, below-target.
    const trt_tfx_render_size cap_720p =
        trt_tfx_resolve_render_size(fsr1_cfg, 2560, 1440, 2560, 1440);
    CHECK(cap_720p.width == 1280 && cap_720p.height == 720 && cap_720p.overridden,
          "tfx_policy: 720p cap downsizes 1440p guest request to 1280x720");

    const trt_tfx_render_size ar_wide =
        trt_tfx_resolve_render_size(fsr1_cfg, 2560, 1080, 2560, 1080);
    CHECK(ar_wide.width == 1280 && ar_wide.height == 540 && ar_wide.overridden,
          "tfx_policy: 720p cap preserves 21:9 aspect ratio (1280x540)");

    const trt_tfx_render_size ar_tall =
        trt_tfx_resolve_render_size(fsr1_cfg, 1200, 1600, 2560, 1600);
    CHECK(ar_tall.width == 540 && ar_tall.height == 720 && ar_tall.overridden,
          "tfx_policy: 720p cap preserves 3:4 aspect ratio (540x720)");

    trt_tfx_config native_cfg = fsr1_cfg;
    native_cfg.internal_width = 0;
    native_cfg.internal_height = 0;
    const trt_tfx_render_size native_sz =
        trt_tfx_resolve_render_size(native_cfg, 1920, 1080, 2560, 1440);
    CHECK(native_sz.width == 1920 && native_sz.height == 1080 && !native_sz.overridden,
          "tfx_policy: 0x0 internal size keeps guest size (native)");

    trt_tfx_config rcas_cfg = fsr1_cfg;
    rcas_cfg.mode = TRT_TFX_MODE_RCAS;
    const trt_tfx_render_size rcas_sz =
        trt_tfx_resolve_render_size(rcas_cfg, 2560, 1440, 2560, 1440);
    CHECK(rcas_sz.width == 2560 && rcas_sz.height == 1440 && !rcas_sz.overridden,
          "tfx_policy: RCAS mode leaves guest render size unchanged");

    const trt_tfx_render_size small_sz =
        trt_tfx_resolve_render_size(fsr1_cfg, 640, 360, 2560, 1440);
    CHECK(small_sz.width == 640 && small_sz.height == 360 && !small_sz.overridden,
          "tfx_policy: guest already below target internal size is preserved");

    // Sharpness mapping: 80 -> 0.2, 100 -> 0.0, 0 -> 1.0 (and clamped bounds).
    CHECK(fabsf(trt_tfx_sharpness_to_stops(80) - 0.2f) < 1e-5f,
          "tfx_policy: sharpness 80 maps to 0.2 stops");
    CHECK(fabsf(trt_tfx_sharpness_to_stops(100) - 0.0f) < 1e-5f,
          "tfx_policy: sharpness 100 maps to 0.0 stops");
    CHECK(fabsf(trt_tfx_sharpness_to_stops(0) - 1.0f) < 1e-5f,
          "tfx_policy: sharpness 0 maps to 1.0 stops");
    CHECK(fabsf(trt_tfx_sharpness_to_stops(-10) - 1.0f) < 1e-5f &&
              fabsf(trt_tfx_sharpness_to_stops(150) - 0.0f) < 1e-5f,
          "tfx_policy: sharpness clamps outside 0..100");

    // Memory estimator.
    const trt_tfx_memory_budget mem_none =
        trt_tfx_estimate_memory(TRT_TFX_PASS_NONE, 1280, 720, 2560, 1440, 4, true, 4);
    CHECK(mem_none.total_bytes == 0 && mem_none.easu_intermediate_bytes == 0 &&
              mem_none.guest_resolve_bytes == 0 && mem_none.cbuffer_bytes == 0,
          "tfx_policy: PASS_NONE estimates 0 bytes");

    const trt_tfx_memory_budget mem_easu =
        trt_tfx_estimate_memory(TRT_TFX_PASS_EASU_RCAS, 1280, 720, 2560, 1440, 4, true, 1);
    CHECK(mem_easu.guest_backbuffer_bytes == 1280ULL * 720ULL * 4ULL &&
              mem_easu.guest_resolve_bytes == 0 &&
              mem_easu.easu_intermediate_bytes == 2560ULL * 1440ULL * 4ULL &&
              mem_easu.rcas_src_copy_bytes == 0 &&
              mem_easu.cbuffer_bytes == 80ULL &&
              mem_easu.total_bytes == (1280ULL * 720ULL * 4ULL) +
                                          (2560ULL * 1440ULL * 4ULL) + 80ULL,
          "tfx_policy: EASU_RCAS memory budget sizes EASU target at display res + 80B cbuffer");

    const trt_tfx_memory_budget mem_msaa =
        trt_tfx_estimate_memory(TRT_TFX_PASS_EASU_RCAS, 1280, 720, 2560, 1440, 4, false, 4);
    CHECK(mem_msaa.guest_backbuffer_bytes == 1280ULL * 720ULL * 4ULL * 4ULL &&
              mem_msaa.guest_resolve_bytes == 1280ULL * 720ULL * 4ULL &&
              mem_msaa.rcas_src_copy_bytes == 1280ULL * 720ULL * 4ULL &&
              mem_msaa.cbuffer_bytes == 80ULL,
          "tfx_policy: MSAA resolve counted only when sample_count > 1");

    // String round-trips.
    CHECK(trt_tfx_mode_from_string("fsr1") == TRT_TFX_MODE_FSR1 &&
              trt_tfx_mode_from_string("integer") == TRT_TFX_MODE_INTEGER &&
              trt_tfx_mode_from_string("rcas") == TRT_TFX_MODE_RCAS &&
              trt_tfx_mode_from_string("auto") == TRT_TFX_MODE_AUTO &&
              strcmp(trt_tfx_mode_name(TRT_TFX_MODE_FSR1), "fsr1") == 0 &&
              strcmp(trt_tfx_pass_name(TRT_TFX_PASS_EASU_RCAS), "easu+rcas") == 0,
          "tfx_policy: mode and pass string helpers match expected names");

    // Bridge integration: D3D11 swapchain sizing + upscale_d3d11_present hook + fallback.
    trt_gpu_set_tfx_config(nullptr);
    CHECK(trt_gpu_tfx_is_enabled() == 0, "tfx bridge: disabled by default");

    trt_tfx_settings tfx_on{};
    tfx_on.enabled = 1;
    tfx_on.mode = TRT_TFX_MODE_FSR1;
    tfx_on.internal_width = 1280;
    tfx_on.internal_height = 720;
    tfx_on.sharpness = 80;
    trt_gpu_set_tfx_config(&tfx_on);
    trt_tfx_settings tfx_readback{};
    trt_gpu_get_tfx_config(&tfx_readback);
    CHECK(trt_gpu_tfx_is_enabled() == 1 && tfx_readback.enabled == 1 &&
              tfx_readback.mode == TRT_TFX_MODE_FSR1 &&
              tfx_readback.internal_width == 1280 &&
              tfx_readback.internal_height == 720 &&
              tfx_readback.sharpness == 80,
          "tfx bridge: config override sets and reads back cleanly");

    hooks.width = 2560;
    hooks.height = 1440;
    hooks.configure_d3d11_swapchain = &set_swapchain_format;
    hooks.get_d3d11_backbuffer = &get_alternate_backbuffer;
    hooks.prepare_d3d11_present = &prepare_present;
    hooks.upscale_d3d11_present = &mock_upscale_present;
    trt_gpu_set_hooks(&hooks);
    trt_gpu_reset_render_stats();
    g_prepare_presents = 0;
    g_tfx_upscale_calls = 0;
    g_tfx_upscale_result = 0;
    g_last_tfx_desc = {};

    u32 tfx_desc[18] = {};
    tfx_desc[0] = 2560;
    tfx_desc[1] = 1440;
    tfx_desc[4] = 87;  // DXGI_FORMAT_B8G8R8A8_UNORM
    tfx_desc[7] = 1;
    tfx_desc[10] = 2;
    tfx_desc[15] = 3;  // DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
    void* tfx_sc = nullptr;
    void* tfx_dev = nullptr;
    void* tfx_ctx = nullptr;
    const u32 fl_11[] = {0xb000};
    const int tfx_hr = trt_D3D11CreateDeviceAndSwapChain(
        nullptr, 1, nullptr, 0, fl_11, 1, 7, tfx_desc, &tfx_sc, &tfx_dev,
        nullptr, &tfx_ctx);
    CHECK(tfx_hr == 0 && tfx_sc && g_requested_width == 1280 && g_requested_height == 720,
          "tfx bridge: swapchain configures internal 1280x720 backbuffer for 1440p request");
    if (tfx_sc) {
      const void** tvt = *static_cast<const void***>(tfx_sc);
      using pres_t = int (TRT_GUEST_ABI *)(void*, u32, u32);
      using rb_t = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32);
      CHECK(((pres_t)tvt[8])(tfx_sc, 0, 0) == 0 &&
                g_tfx_upscale_calls == 1 && g_prepare_presents == 0 &&
                g_last_tfx_desc.mode == TRT_TFX_PASS_EASU_RCAS &&
                g_last_tfx_desc.src_width == 1280 && g_last_tfx_desc.src_height == 720 &&
                g_last_tfx_desc.dst_width == 2560 && g_last_tfx_desc.dst_height == 1440 &&
                g_last_tfx_desc.sharpness == 80,
            "tfx bridge: Present routes through upscale_d3d11_present without fallback blit");

      trt_tfx_stats tstats{};
      trt_gpu_get_tfx_stats(&tstats);
      CHECK(tstats.enabled == 1 && tstats.active_pass == TRT_TFX_PASS_EASU_RCAS &&
                tstats.upscale_present_calls == 1 && tstats.easu_rcas_calls == 1 &&
                tstats.fallback_calls == 0,
            "tfx bridge: stats record active EASU_RCAS pass");

      g_tfx_upscale_result = -1;
      CHECK(((pres_t)tvt[8])(tfx_sc, 0, 0) == 0 &&
                g_tfx_upscale_calls == 2 && g_prepare_presents == 1,
            "tfx bridge: failed upscale_d3d11_present falls back to prepare_d3d11_present");
      trt_gpu_get_tfx_stats(&tstats);
      CHECK(tstats.fallback_calls == 1 && tstats.active_pass == TRT_TFX_PASS_NONE,
            "tfx bridge: fallback increments fallback_calls");

      trt_gpu_set_tfx_config(nullptr);
      CHECK(trt_gpu_tfx_is_enabled() == 0, "tfx bridge: override clears back to disabled");
      CHECK(((rb_t)tvt[13])(tfx_sc, 2, 2560, 1440, 87, 0) == 0 &&
                g_requested_width == 2560 && g_requested_height == 1440,
            "tfx bridge: ResizeBuffers restores native 2560x1440 once TFX is disabled");
      CHECK(((pres_t)tvt[8])(tfx_sc, 0, 0) == 0 &&
                g_tfx_upscale_calls == 2 && g_prepare_presents == 2,
            "tfx bridge: Present skips upscale_d3d11_present while TFX is disabled");
    }

    // ---- Phase 1 Policy, Memory Budget & Bridge Alternation (30 -> 60) ----
    printf("\nTFX Phase 1 (FSR 3.1 Optical Flow FG) policy & bridge checks:\n");
    {
      trt_tfx_config fg_cfg{};
      CHECK(!trt_tfx_fg_active(fg_cfg), "tfx_fg: disabled when TFX is off");
      fg_cfg.enabled = true;
      CHECK(trt_tfx_fg_active(fg_cfg), "tfx_fg: active when TFX enabled and disable_frame_gen=false");
      fg_cfg.disable_frame_gen = true;
      CHECK(!trt_tfx_fg_active(fg_cfg), "tfx_fg: inactive when disable_frame_gen=true");

      CHECK(trt_tfx_fg_pyramid_levels(1280, 720) == 7 &&
                trt_tfx_fg_pyramid_levels(640, 360) == 6 &&
                trt_tfx_fg_pyramid_levels(256, 128) == 5,
            "tfx_fg: pyramid level count keeps coarsest level >= 8x8");

      const trt_tfx_memory_budget mem_p0 =
          trt_tfx_estimate_memory(TRT_TFX_PASS_EASU_RCAS, 1280, 720, 2560, 1440, 4, true, 1, false);
      const trt_tfx_memory_budget mem_p1 =
          trt_tfx_estimate_memory(TRT_TFX_PASS_EASU_RCAS, 1280, 720, 2560, 1440, 4, true, 1, true);
      printf("  [tfx_fg memory 1280x720->2560x1440 4Bpp] history=%llu luma_pyr=%llu of=%llu vf=%llu cbuf=%llu fg_total=%llu total=%llu\n",
             (unsigned long long)mem_p1.fg_history_frames_bytes,
             (unsigned long long)mem_p1.fg_luma_pyramid_bytes,
             (unsigned long long)mem_p1.fg_optical_flow_bytes,
             (unsigned long long)mem_p1.fg_vector_field_bytes,
             (unsigned long long)mem_p1.fg_cbuffer_bytes,
             (unsigned long long)mem_p1.fg_total_bytes,
             (unsigned long long)mem_p1.total_bytes);
      CHECK(mem_p0.fg_total_bytes == 0 &&
                mem_p1.fg_history_frames_bytes == 3ULL * 1280ULL * 720ULL * 4ULL &&
                mem_p1.fg_cbuffer_bytes == 272ULL &&
                mem_p1.fg_total_bytes > 0 &&
                mem_p1.total_bytes == mem_p0.total_bytes + mem_p1.fg_total_bytes,
            "tfx_fg: memory budget adds exact FG buffers on top of Phase 0 estimate");

      // Generator disabled via disable_frame_gen=1 -> byte-for-byte Phase 0 path.
      trt_tfx_settings p0_only = tfx_on;
      p0_only.disable_frame_gen = 1;
      trt_gpu_set_tfx_config(&p0_only);
      trt_gpu_reset_render_stats();
      g_prepare_presents = 0;
      g_tfx_upscale_calls = 0;
      g_tfx_upscale_result = 0;
      g_presented = 0;
      if (tfx_sc) {
        const void** tvt = *static_cast<const void***>(tfx_sc);
        using pres_t = int (TRT_GUEST_ABI *)(void*, u32, u32);
        using pres1_t = int (TRT_GUEST_ABI *)(void*, u32, u32, const void*);
        using rb_t = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32);
        CHECK(((rb_t)tvt[13])(tfx_sc, 2, 2560, 1440, 87, 0) == 0,
              "tfx_fg: ResizeBuffers re-arms 1280x720 internal backbuffer");
        for (int f = 0; f < 3; ++f) {
          g_last_tfx_desc = {};
          CHECK(((pres_t)tvt[8])(tfx_sc, 0, 0) == 0 &&
                    g_last_tfx_desc.frame_gen_stage == TRT_TFX_FG_STAGE_OFF,
                "tfx_fg off: Present uses Phase 0 stage=OFF");
        }
        trt_tfx_stats st_off{};
        trt_gpu_get_tfx_stats(&st_off);
        CHECK(g_presented == 3 && g_tfx_upscale_calls == 3 && g_prepare_presents == 0 &&
                  st_off.frame_gen_enabled == 0 && st_off.fg_generated_frames == 0 &&
                  st_off.fg_real_frames == 0,
              "tfx_fg off: disable_frame_gen=1 preserves 1:1 Phase 0 presents (no generated frames)");

        // Generator ON -> frame 0 primes real, frames 1..3 emit [generated, real] pairs.
        trt_tfx_settings fg_on = tfx_on;
        fg_on.disable_frame_gen = 0;
        trt_gpu_set_tfx_config(&fg_on);
        trt_gpu_reset_render_stats();
        g_tfx_upscale_calls = 0;
        g_presented = 0;

        static u32 s_stages[8]{};
        static unsigned s_stage_idx = 0;
        memset(s_stages, 0, sizeof(s_stages));
        s_stage_idx = 0;
        auto rec_upscale = +[](const trt_tfx_present_desc* d) TRT_GUEST_ABI -> int {
          ++g_tfx_upscale_calls;
          if (d) {
            g_last_tfx_desc = *d;
            if (s_stage_idx < 8) s_stages[s_stage_idx++] = d->frame_gen_stage;
          }
          return 0;
        };
        hooks.upscale_d3d11_present = rec_upscale;
        trt_gpu_set_hooks(&hooks);

        CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_fg on: frame 0 Present succeeds");
        CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_fg on: frame 1 Present succeeds");
        CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_fg on: frame 2 Present succeeds");
        CHECK(((pres1_t)tvt[22])(tfx_sc, 2, 0, nullptr) == 0, "tfx_fg on: frame 3 Present1 succeeds");

        trt_tfx_stats st_on{};
        trt_gpu_get_tfx_stats(&st_on);
        CHECK(s_stage_idx == 7 &&
                  s_stages[0] == TRT_TFX_FG_STAGE_COMMIT_REAL &&
                  s_stages[1] == TRT_TFX_FG_STAGE_INTERPOLATE &&
                  s_stages[2] == TRT_TFX_FG_STAGE_COMMIT_REAL &&
                  s_stages[3] == TRT_TFX_FG_STAGE_INTERPOLATE &&
                  s_stages[4] == TRT_TFX_FG_STAGE_COMMIT_REAL &&
                  s_stages[5] == TRT_TFX_FG_STAGE_INTERPOLATE &&
                  s_stages[6] == TRT_TFX_FG_STAGE_COMMIT_REAL &&
                  g_presented == 7 &&
                  st_on.frame_gen_enabled == 1 &&
                  st_on.fg_generated_frames == 3 &&
                  st_on.fg_real_frames == 4,
              "tfx_fg on: 4 guest presents emit real, gen, real, gen, real, gen, real (7 swapchain presents)");
        hooks.upscale_d3d11_present = &mock_upscale_present;
        trt_gpu_set_hooks(&hooks);
      }

      // ---- Phase 2 Dispatch A: Policy, Depth Identification/Fallback & HUD Bridge Tracking ----
      printf("\nTFX Phase 2 Dispatch A (depth + HUD) policy & offline COM bridge checks:\n");
      {
        CHECK(trt_tfx_is_depth_format(40u) && trt_tfx_is_depth_format(45u) &&
                  trt_tfx_is_depth_format(55u) && trt_tfx_is_depth_format(20u) &&
                  trt_tfx_is_depth_format(44u) && !trt_tfx_is_depth_format(28u) &&
                  !trt_tfx_is_depth_format(87u),
              "tfx_p2: depth format classifier matches DXGI depth/typeless formats");
        u32 tex_fmt = 0u, srv_fmt = 0u;
        CHECK(trt_tfx_depth_copy_and_srv_formats(45u, &tex_fmt, &srv_fmt) &&
                  tex_fmt == 44u && srv_fmt == 46u,
              "tfx_p2: D24_UNORM_S8_UINT maps to R24G8_TYPELESS copy + R24_UNORM_X8_TYPELESS SRV");
        CHECK(trt_tfx_depth_copy_and_srv_formats(40u, &tex_fmt, &srv_fmt) &&
                  tex_fmt == 39u && srv_fmt == 41u,
              "tfx_p2: D32_FLOAT maps to R32_TYPELESS copy + R32_FLOAT SRV");
        const trt_tfx_memory_budget mem_p2 = trt_tfx_estimate_memory(
            TRT_TFX_PASS_EASU_RCAS, 1280, 720, 2560, 1440, 4, true, 1, true, true, true);
        CHECK(mem_p2.fg_depth_bytes == 2ULL * 1280ULL * 720ULL * 4ULL &&
                  mem_p2.fg_hud_bytes == 1280ULL * 720ULL + sizeof(trt_tfx_fg_cb_fi_hud) &&
                  mem_p2.total_bytes == mem_p1.total_bytes + mem_p2.fg_depth_bytes + mem_p2.fg_hud_bytes,
              "tfx_p2: memory budget includes depth + HUD overhead cleanly");

        if (tfx_dev && tfx_ctx && tfx_sc) {
          const void** dvt = *static_cast<const void***>(tfx_dev);
          const void** cvt = *static_cast<const void***>(tfx_ctx);
          const void** svt = *static_cast<const void***>(tfx_sc);
          using create_tex2d_t = int (TRT_GUEST_ABI *)(void*, const void*, const void*, void**);
          using create_rtv_t = int (TRT_GUEST_ABI *)(void*, void*, const void*, void**);
          using create_dsv_t = int (TRT_GUEST_ABI *)(void*, void*, const void*, void**);
          using create_dss_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
          using create_blend_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
          using create_rs_t = int (TRT_GUEST_ABI *)(void*, const void*, void**);
          using om_set_rt_t = void (TRT_GUEST_ABI *)(void*, u32, void* const*, void*);
          using om_set_dss_t = void (TRT_GUEST_ABI *)(void*, void*, u32);
          using om_set_blend_t = void (TRT_GUEST_ABI *)(void*, void*, const float*, u32);
          using rs_set_state_t = void (TRT_GUEST_ABI *)(void*, void*);
          using rs_set_vp_t = void (TRT_GUEST_ABI *)(void*, u32, const void*);
          using rs_set_sc_t = void (TRT_GUEST_ABI *)(void*, u32, const void*);
          using ia_set_topo_t = void (TRT_GUEST_ABI *)(void*, u32);
          using clear_dsv_t = void (TRT_GUEST_ABI *)(void*, void*, u32, float, u8);
          using draw_idx_t = void (TRT_GUEST_ABI *)(void*, u32, u32, i32);
          using pres_t = int (TRT_GUEST_ABI *)(void*, u32, u32);
          using rb_t = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32);

          trt_gpu_set_tfx_config(&tfx_on);
          ((rb_t)svt[13])(tfx_sc, 2, 2560, 1440, 87, 0);

          u32 color_desc[11] = {1280, 720, 1, 1, 87 /*B8G8R8A8_UNORM*/, 1, 0, 0, 0x28u /*RTV|SRV*/, 0, 0};
          u32 depth_tex_desc[11] = {1280, 720, 1, 1, 44 /*R24G8_TYPELESS*/, 1, 0, 0, 0x48u /*DSV|SRV*/, 0, 0};
          u32 depth_d32_desc[11] = {1280, 720, 1, 1, 39 /*R32_TYPELESS*/, 1, 0, 0, 0x48u, 0, 0};
          void* color_tex = nullptr;
          void* color_rtv = nullptr;
          void* depth_tex_24 = nullptr;
          void* depth_dsv_24 = nullptr;
          void* depth_tex_32 = nullptr;
          void* depth_dsv_32 = nullptr;
          u32 dsv24_desc[3] = {45u /*D24_UNORM_S8_UINT*/, 3u, 0u};
          u32 dsv32_desc[3] = {40u /*D32_FLOAT*/, 3u, 0u};
          ((create_tex2d_t)dvt[5])(tfx_dev, color_desc, nullptr, &color_tex);
          ((create_rtv_t)dvt[9])(tfx_dev, color_tex, nullptr, &color_rtv);
          ((create_tex2d_t)dvt[5])(tfx_dev, depth_tex_desc, nullptr, &depth_tex_24);
          ((create_dsv_t)dvt[10])(tfx_dev, depth_tex_24, dsv24_desc, &depth_dsv_24);
          ((create_tex2d_t)dvt[5])(tfx_dev, depth_d32_desc, nullptr, &depth_tex_32);
          ((create_dsv_t)dvt[10])(tfx_dev, depth_tex_32, dsv32_desc, &depth_dsv_32);

          u32 dss_std_desc[13] = {1u, 1u, 2u /*LESS*/};
          u32 dss_rev_desc[13] = {1u, 1u, 5u /*GREATER*/};
          u32 dss_off_desc[13] = {0u, 0u, 8u /*ALWAYS*/};
          void* dss_std = nullptr;
          void* dss_rev = nullptr;
          void* dss_off = nullptr;
          ((create_dss_t)dvt[21])(tfx_dev, dss_std_desc, &dss_std);
          ((create_dss_t)dvt[21])(tfx_dev, dss_rev_desc, &dss_rev);
          ((create_dss_t)dvt[21])(tfx_dev, dss_off_desc, &dss_off);

          u32 blend_on_desc[80] = {};
          blend_on_desc[2] = 1u;  // RenderTarget[0].BlendEnable = TRUE
          u32 blend_off_desc[80] = {};
          void* blend_on = nullptr;
          void* blend_off = nullptr;
          ((create_blend_t)dvt[20])(tfx_dev, blend_on_desc, &blend_on);
          ((create_blend_t)dvt[20])(tfx_dev, blend_off_desc, &blend_off);

          u32 rs_scissor_desc[10] = {3u, 3u, 0u, 0u, 0u, 0u, 1u, 1u /*ScissorEnable=TRUE*/, 0u, 0u};
          u32 rs_plain_desc[10] = {3u, 3u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u};
          void* rs_scissor = nullptr;
          void* rs_plain = nullptr;
          ((create_rs_t)dvt[22])(tfx_dev, rs_scissor_desc, &rs_scissor);
          ((create_rs_t)dvt[22])(tfx_dev, rs_plain_desc, &rs_plain);

          const float zero_bf[4] = {0, 0, 0, 0};
          const float fs_vp[6] = {0.f, 0.f, 1280.f, 720.f, 0.f, 1.f};
          const i32 hud_scissor[4] = {20, 600, 220, 700};

          // Enable FG + depth + HUD and wire pre-HUD hook.
          trt_tfx_settings p2_cfg = tfx_on;
          p2_cfg.disable_frame_gen = 0;
          p2_cfg.disable_depth = 0;
          p2_cfg.disable_hud = 0;
          hooks.capture_tfx_pre_hud = &mock_capture_pre_hud;
          trt_gpu_set_hooks(&hooks);
          trt_gpu_set_tfx_config(&p2_cfg);
          g_pre_hud_captures = 0;

          // 2a-1: Standard-Z D24_UNORM_S8_UINT scene + bounded HUD rect.
          auto draw_scene_std_with_bounded_hud = [&]() {
            ((ia_set_topo_t)cvt[24])(tfx_ctx, 4u);
            ((rs_set_vp_t)cvt[44])(tfx_ctx, 1u, fs_vp);
            ((rs_set_state_t)cvt[43])(tfx_ctx, rs_plain);
            ((om_set_blend_t)cvt[35])(tfx_ctx, blend_off, zero_bf, 0xffffffffu);
            ((om_set_dss_t)cvt[36])(tfx_ctx, dss_std, 0u);
            ((om_set_rt_t)cvt[33])(tfx_ctx, 1u, &color_rtv, depth_dsv_24);
            ((clear_dsv_t)cvt[53])(tfx_ctx, depth_dsv_24, 1u, 1.0f, 0u);
            ((draw_idx_t)cvt[12])(tfx_ctx, 36u, 0u, 0);
            // Bounded HUD draw (scissor < 65% of target)
            ((om_set_dss_t)cvt[36])(tfx_ctx, dss_off, 0u);
            ((om_set_blend_t)cvt[35])(tfx_ctx, blend_on, zero_bf, 0xffffffffu);
            ((rs_set_state_t)cvt[43])(tfx_ctx, rs_scissor);
            ((rs_set_sc_t)cvt[45])(tfx_ctx, 1u, hud_scissor);
            ((draw_idx_t)cvt[12])(tfx_ctx, 6u, 0u, 0);
          };
          draw_scene_std_with_bounded_hud();
          CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2: frame 0 Present succeeds");
          draw_scene_std_with_bounded_hud();
          g_last_tfx_desc = {};
          CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2: frame 1 Present succeeds");
          trt_tfx_stats st_std{};
          trt_gpu_get_tfx_stats(&st_std);
          CHECK(g_last_tfx_desc.depth_enabled == 1 &&
                    g_last_tfx_desc.depth_is_dsv == 1 &&
                    g_last_tfx_desc.depth_resource == depth_dsv_24 &&
                    g_last_tfx_desc.depth_format == 45u &&
                    g_last_tfx_desc.depth_width == 1280u &&
                    g_last_tfx_desc.depth_height == 720u &&
                    g_last_tfx_desc.depth_inverted == 0u &&
                    st_std.depth_identified == 1u &&
                    st_std.depth_fallback_flow_only == 0u &&
                    st_std.depth_draws >= 1u &&
                    strcmp(st_std.depth_binding, "OMSetRenderTargets:DSV") == 0,
                "tfx_p2 (2a): offline COM bridge identifies D24S8 1280x720 depth DSV (std-Z)");
          CHECK(g_last_tfx_desc.hud_enabled == 1u &&
                    g_last_tfx_desc.hud_nearest == 0u &&
                    g_last_tfx_desc.hud_rect_count == 1u &&
                    g_last_tfx_desc.hud_rects[0].x == 20 &&
                    g_last_tfx_desc.hud_rects[0].y == 600 &&
                    g_last_tfx_desc.hud_rects[0].width == 200 &&
                    g_last_tfx_desc.hud_rects[0].height == 100 &&
                    g_last_tfx_desc.hud_pre_captured == 0u &&
                    st_std.hud_detected == 1u && g_pre_hud_captures == 0u,
                "tfx_p2 (2b): offline COM bridge records bounded HUD scissor rect");

          // 2a-2: Reversed-Z D32_FLOAT + late fullscreen alpha-blended UI quad -> pre-HUD hook.
          ((rs_set_state_t)cvt[43])(tfx_ctx, rs_plain);
          ((om_set_blend_t)cvt[35])(tfx_ctx, blend_off, zero_bf, 0xffffffffu);
          ((om_set_dss_t)cvt[36])(tfx_ctx, dss_rev, 0u);
          ((om_set_rt_t)cvt[33])(tfx_ctx, 1u, &color_rtv, depth_dsv_32);
          ((clear_dsv_t)cvt[53])(tfx_ctx, depth_dsv_32, 1u, 0.0f, 0u);
          ((draw_idx_t)cvt[12])(tfx_ctx, 36u, 0u, 0);
          ((om_set_dss_t)cvt[36])(tfx_ctx, dss_off, 0u);
          ((om_set_blend_t)cvt[35])(tfx_ctx, blend_on, zero_bf, 0xffffffffu);
          ((draw_idx_t)cvt[12])(tfx_ctx, 6u, 0u, 0);
          g_last_tfx_desc = {};
          CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2: reversed-Z + pre-HUD Present succeeds");
          trt_tfx_stats st_rev{};
          trt_gpu_get_tfx_stats(&st_rev);
          CHECK(g_last_tfx_desc.depth_enabled == 1u &&
                    g_last_tfx_desc.depth_format == 40u &&
                    g_last_tfx_desc.depth_inverted == 1u &&
                    g_last_tfx_desc.hud_enabled == 1u &&
                    g_last_tfx_desc.hud_pre_captured == 1u &&
                    g_pre_hud_captures == 1u &&
                    st_rev.depth_inverted == 1u,
                "tfx_p2 (2a/2b): reversed-Z D32_FLOAT detected + fullscreen UI triggers capture_tfx_pre_hud");

          // 2a-3: No depth bound -> flow-only fallback recorded cleanly.
          ((rs_set_state_t)cvt[43])(tfx_ctx, rs_plain);
          ((om_set_blend_t)cvt[35])(tfx_ctx, blend_off, zero_bf, 0xffffffffu);
          ((om_set_dss_t)cvt[36])(tfx_ctx, dss_off, 0u);
          ((om_set_rt_t)cvt[33])(tfx_ctx, 1u, &color_rtv, nullptr);
          ((draw_idx_t)cvt[12])(tfx_ctx, 12u, 0u, 0);
          g_last_tfx_desc = {};
          CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2: no-depth Present succeeds");
          trt_tfx_stats st_nod{};
          trt_gpu_get_tfx_stats(&st_nod);
          CHECK(g_last_tfx_desc.depth_enabled == 0u &&
                    g_last_tfx_desc.depth_resource == nullptr &&
                    st_nod.depth_enabled == 0u &&
                    st_nod.depth_identified == 0u &&
                    st_nod.depth_fallback_flow_only == 1u &&
                    strcmp(st_nod.depth_binding, "none") == 0,
                "tfx_p2 (2a): no depth bound records flow-only fallback (depth_fallback_flow_only=1)");

          // 2c: disable_depth=1 and disable_hud=1 suppress depth/HUD even when present in guest calls.
          trt_tfx_settings p2_dis = p2_cfg;
          p2_dis.disable_depth = 1;
          p2_dis.disable_hud = 1;
          trt_gpu_set_tfx_config(&p2_dis);
          g_pre_hud_captures = 0;
          draw_scene_std_with_bounded_hud();
          CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2: disabled frame 0 succeeds");
          draw_scene_std_with_bounded_hud();
          // Also add fullscreen blended UI draw that would normally trigger pre-HUD capture.
          ((rs_set_state_t)cvt[43])(tfx_ctx, rs_plain);
          ((draw_idx_t)cvt[12])(tfx_ctx, 6u, 0u, 0);
          g_last_tfx_desc = {};
          CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2: disabled frame 1 succeeds");
          trt_tfx_stats st_dis{};
          trt_gpu_get_tfx_stats(&st_dis);
          CHECK(g_last_tfx_desc.depth_enabled == 0u &&
                    g_last_tfx_desc.depth_resource == nullptr &&
                    g_last_tfx_desc.hud_enabled == 0u &&
                    g_last_tfx_desc.hud_rect_count == 0u &&
                    g_last_tfx_desc.hud_pre_captured == 0u &&
                    g_pre_hud_captures == 0u &&
                    st_dis.depth_fallback_flow_only == 1u &&
                    st_dis.hud_enabled == 0u &&
                    st_dis.hud_detected == 0u,
                "tfx_p2 (2c): disable_depth/disable_hud force flow-only & suppress HUD/pre-HUD");

          // ---- Phase 2 Dispatch B: Bridge Camera Derivation, Fallback & disable_camera ----
          printf("\nTFX Phase 2 Dispatch B (camera) policy & offline bridge checks:\n");
          {
            // Verify camera_enabled defaults on when FG is active and disable_camera=0.
            trt_tfx_settings cam_on = p2_cfg;
            cam_on.disable_camera = 0;
            trt_gpu_set_tfx_config(&cam_on);
            draw_scene_std_with_bounded_hud();
            CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2_cam: frame 0 Present succeeds");
            draw_scene_std_with_bounded_hud();
            g_last_tfx_desc = {};
            CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2_cam: frame 1 Present succeeds");
            CHECK(g_last_tfx_desc.camera_enabled == 1u,
                  "tfx_p2_cam: present desc enables camera motion when disable_camera=0");

            // Synthetic 160x90 (1280x720) optical flow fields tested through bridge API:
            const u32 ofw = 160u, ofh = 90u, iw = 1280u, ih = 720u;
            auto pack_mv = [](i16 vx, i16 vy) -> u32 {
              return static_cast<u32>(static_cast<u16>(vx)) |
                     (static_cast<u32>(static_cast<u16>(vy)) << 16);
            };
            std::vector<u32> of_pan(ofw * ofh, pack_mv(-12, 0));
            // Add flat sky (0,0) in top rows + moving sprite outlier (+16, -4) + static corner HUD.
            for (u32 by = 0; by < 20u; ++by) {
              for (u32 bx = 0; bx < ofw; ++bx) of_pan[by * ofw + bx] = pack_mv(0, 0);
            }
            for (u32 by = 40u; by < 50u; ++by) {
              for (u32 bx = 70u; bx < 86u; ++bx) of_pan[by * ofw + bx] = pack_mv(16, -4);
            }
            for (u32 by = 72u; by < 88u; ++by) {
              for (u32 bx = 2u; bx < 30u; ++bx) of_pan[by * ofw + bx] = pack_mv(0, 0);
            }
            trt_tfx_rect cam_hud{16, 576, 224, 128};
            trt_tfx_camera_result res_pan{};
            trt_gpu_derive_tfx_camera_from_of(
                of_pan.data(), ofw, ofh, iw, ih, ofw * 4u, &cam_hud, 1u, 0, 0, &res_pan);
            trt_tfx_stats st_pan{};
            trt_gpu_get_tfx_stats(&st_pan);
            CHECK(res_pan.active == 1u && res_pan.fallback == 0u &&
                      fabsf(res_pan.mv_px_x - (-12.0f)) < 0.05f &&
                      fabsf(res_pan.mv_px_y) < 0.05f &&
                      st_pan.camera_active == 1u && st_pan.camera_fallback_per_pixel == 0u &&
                      fabsf(st_pan.camera_mv_x - (-12.0f)) < 0.05f,
                  "tfx_p2_cam: bridge derives dominant pan (-12,0)px ignoring flat sky, HUD & outlier");

            // Sub-pixel consensus (-9.5, +2.5): half (-9,2), half (-10,3).
            std::vector<u32> of_sub(ofw * ofh);
            for (size_t i = 0; i < of_sub.size(); ++i) {
              of_sub[i] = (i & 1u) ? pack_mv(-9, 2) : pack_mv(-10, 3);
            }
            trt_tfx_camera_result res_sub{};
            trt_gpu_derive_tfx_camera_from_of(
                of_sub.data(), ofw, ofh, iw, ih, ofw * 4u, nullptr, 0u, 0, 0, &res_sub);
            CHECK(res_sub.active == 1u &&
                      fabsf(res_sub.mv_px_x - (-9.5f)) < 0.05f &&
                      fabsf(res_sub.mv_px_y - 2.5f) < 0.05f,
                  "tfx_p2_cam: 3x3 consensus recovers sub-pixel pan (-9.5, +2.5)px");

            // Conflicting multi-motion -> honest fallback to per-pixel flow.
            std::vector<u32> of_split(ofw * ofh);
            for (u32 by = 0; by < ofh; ++by) {
              for (u32 bx = 0; bx < ofw; ++bx) {
                of_split[by * ofw + bx] = (bx < ofw / 2u) ? pack_mv(-12, 0) : pack_mv(12, 0);
              }
            }
            trt_tfx_camera_result res_split{};
            trt_gpu_derive_tfx_camera_from_of(
                of_split.data(), ofw, ofh, iw, ih, ofw * 4u, nullptr, 0u, 0, 0, &res_split);
            trt_tfx_stats st_split{};
            trt_gpu_get_tfx_stats(&st_split);
            CHECK(res_split.active == 0u && res_split.fallback == 1u &&
                      strcmp(res_split.reason, "no-consensus") == 0 &&
                      st_split.camera_active == 0u && st_split.camera_fallback_per_pixel == 1u,
                  "tfx_p2_cam: conflicting flow falls back to per-pixel flow and records fallback in stats");

            // Static scene -> fallback.
            std::vector<u32> of_static(ofw * ofh, pack_mv(0, 0));
            trt_tfx_camera_result res_static{};
            trt_gpu_derive_tfx_camera_from_of(
                of_static.data(), ofw, ofh, iw, ih, ofw * 4u, nullptr, 0u, 0, 0, &res_static);
            CHECK(res_static.active == 0u && res_static.fallback == 1u &&
                      strcmp(res_static.reason, "static") == 0,
                  "tfx_p2_cam: static flow falls back cleanly without false pan");

            // Scene change -> fallback.
            trt_tfx_camera_result res_scd{};
            trt_gpu_derive_tfx_camera_from_of(
                of_pan.data(), ofw, ofh, iw, ih, ofw * 4u, nullptr, 0u, 0, 1, &res_scd);
            CHECK(res_scd.active == 0u && res_scd.fallback == 1u &&
                      strcmp(res_scd.reason, "scene-change") == 0,
                  "tfx_p2_cam: scene-change forces per-pixel fallback");

            // disable_camera=1 -> suppresses camera path in desc, bridge derive, and stats.
            trt_tfx_settings cam_off = cam_on;
            cam_off.disable_camera = 1;
            trt_gpu_set_tfx_config(&cam_off);
            draw_scene_std_with_bounded_hud();
            CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2_cam: disable_camera frame 0 succeeds");
            draw_scene_std_with_bounded_hud();
            g_last_tfx_desc = {};
            CHECK(((pres_t)svt[8])(tfx_sc, 2, 0) == 0, "tfx_p2_cam: disable_camera frame 1 succeeds");
            trt_tfx_camera_result res_dis{};
            trt_gpu_derive_tfx_camera_from_of(
                of_pan.data(), ofw, ofh, iw, ih, ofw * 4u, nullptr, 0u, 0, 0, &res_dis);
            trt_tfx_stats st_cam_dis{};
            trt_gpu_get_tfx_stats(&st_cam_dis);
            CHECK(g_last_tfx_desc.camera_enabled == 0u &&
                      res_dis.active == 0u && res_dis.fallback == 1u &&
                      strcmp(res_dis.reason, "disabled") == 0 &&
                      st_cam_dis.camera_enabled == 0u && st_cam_dis.camera_active == 0u &&
                      st_cam_dis.camera_fallback_per_pixel == 1u,
                  "tfx_p2_cam: disable_camera=1 forces per-pixel fallback across desc, derive & stats");
          }

          hooks.capture_tfx_pre_hud = nullptr;
          trt_gpu_set_tfx_config(&tfx_on);
          trt_gpu_set_hooks(&hooks);
        }
      }
    }

    // ---- Phase 1 Host Shader Interpolation Correctness (real tfx_fg.hlsl via Lavapipe) ----
    printf("\nTFX Phase 1 Host Interpolation Correctness (real FSR 3.1 shaders on Lavapipe):\n");
    {
      auto run_fg_vk_test = [&]() -> int {
        const char* hlsl_path =
            access("src/trt/fsr3_fg/tfx_fg.hlsl", R_OK) == 0
                ? "src/trt/fsr3_fg/tfx_fg.hlsl"
                : "../src/trt/fsr3_fg/tfx_fg.hlsl";
        const char* inc_dir =
            access("src/trt/fsr3_fg/ffx_core.h", R_OK) == 0
                ? "src/trt/fsr3_fg"
                : "../src/trt/fsr3_fg";
        if (access(hlsl_path, R_OK) != 0) {
          printf("  FAIL: tfx_fg.hlsl not found\n");
          return 1;
        }
        void* vk_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!vk_lib) {
          printf("  FAIL: libvulkan.so.1 unavailable\n");
          return 1;
        }
        auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk_lib, "vkGetInstanceProcAddr"));
        auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
        VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "tfx_fg_test", 1, "tfx", 1, VK_API_VERSION_1_2};
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &ai, 0, nullptr, 0, nullptr};
        VkInstance inst = VK_NULL_HANDLE;
        if (!vkCreateInstance || vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) {
          dlclose(vk_lib);
          printf("  FAIL: vkCreateInstance failed\n");
          return 1;
        }
#define VK_I(fn) auto pfn_##fn = reinterpret_cast<PFN_##fn>(gipa(inst, #fn))
        VK_I(vkDestroyInstance);
        VK_I(vkEnumeratePhysicalDevices);
        VK_I(vkGetPhysicalDeviceProperties);
        VK_I(vkGetPhysicalDeviceFeatures);
        VK_I(vkGetPhysicalDeviceQueueFamilyProperties);
        VK_I(vkGetPhysicalDeviceMemoryProperties);
        VK_I(vkCreateDevice);
        VK_I(vkGetDeviceProcAddr);
#undef VK_I
        uint32_t pd_count = 0;
        pfn_vkEnumeratePhysicalDevices(inst, &pd_count, nullptr);
        std::vector<VkPhysicalDevice> pds(pd_count);
        if (pd_count) pfn_vkEnumeratePhysicalDevices(inst, &pd_count, pds.data());
        VkPhysicalDevice phys = VK_NULL_HANDLE;
        for (auto pd : pds) {
          VkPhysicalDeviceProperties props{};
          VkPhysicalDeviceFeatures feats{};
          pfn_vkGetPhysicalDeviceProperties(pd, &props);
          pfn_vkGetPhysicalDeviceFeatures(pd, &feats);
          if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU &&
              feats.shaderStorageImageReadWithoutFormat &&
              feats.shaderStorageImageWriteWithoutFormat) {
            phys = pd;
            break;
          }
        }
        if (!phys) {
          pfn_vkDestroyInstance(inst, nullptr);
          dlclose(vk_lib);
          printf("  FAIL: Lavapipe CPU Vulkan device with storage read/write without format not found\n");
          return 1;
        }

        uint32_t qf_count = 0;
        pfn_vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qf_count);
        pfn_vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, qfs.data());
        uint32_t qfi = UINT32_MAX;
        for (uint32_t i = 0; i < qf_count; ++i) {
          if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfi = i; break; }
        }
        float qprio = 1.0f;
        VkDeviceQueueCreateInfo dqci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, qfi, 1, &qprio};
        VkPhysicalDeviceFeatures req_feats{};
        req_feats.shaderStorageImageReadWithoutFormat = VK_TRUE;
        req_feats.shaderStorageImageWriteWithoutFormat = VK_TRUE;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &dqci, 0, nullptr, 0, nullptr, &req_feats};
        VkDevice dev = VK_NULL_HANDLE;
        if (pfn_vkCreateDevice(phys, &dci, nullptr, &dev) != VK_SUCCESS) {
          pfn_vkDestroyInstance(inst, nullptr);
          dlclose(vk_lib);
          return 1;
        }
#define VK_D(fn) auto pfn_##fn = reinterpret_cast<PFN_##fn>(pfn_vkGetDeviceProcAddr(dev, #fn))
        VK_D(vkDestroyDevice);
        VK_D(vkGetDeviceQueue);
        VK_D(vkCreateCommandPool);
        VK_D(vkDestroyCommandPool);
        VK_D(vkAllocateCommandBuffers);
        VK_D(vkBeginCommandBuffer);
        VK_D(vkEndCommandBuffer);
        VK_D(vkQueueSubmit);
        VK_D(vkQueueWaitIdle);
        VK_D(vkCreateBuffer);
        VK_D(vkDestroyBuffer);
        VK_D(vkGetBufferMemoryRequirements);
        VK_D(vkAllocateMemory);
        VK_D(vkFreeMemory);
        VK_D(vkBindBufferMemory);
        VK_D(vkMapMemory);
        VK_D(vkUnmapMemory);
        VK_D(vkCreateImage);
        VK_D(vkDestroyImage);
        VK_D(vkGetImageMemoryRequirements);
        VK_D(vkBindImageMemory);
        VK_D(vkCreateImageView);
        VK_D(vkDestroyImageView);
        VK_D(vkCreateSampler);
        VK_D(vkDestroySampler);
        VK_D(vkCreateShaderModule);
        VK_D(vkDestroyShaderModule);
        VK_D(vkCreateDescriptorSetLayout);
        VK_D(vkDestroyDescriptorSetLayout);
        VK_D(vkCreatePipelineLayout);
        VK_D(vkDestroyPipelineLayout);
        VK_D(vkCreateComputePipelines);
        VK_D(vkDestroyPipeline);
        VK_D(vkCreateDescriptorPool);
        VK_D(vkDestroyDescriptorPool);
        VK_D(vkAllocateDescriptorSets);
        VK_D(vkUpdateDescriptorSets);
        VK_D(vkCmdBindPipeline);
        VK_D(vkCmdBindDescriptorSets);
        VK_D(vkCmdDispatch);
        VK_D(vkCmdPipelineBarrier);
        VK_D(vkCmdClearColorImage);
        VK_D(vkCmdCopyBufferToImage);
        VK_D(vkCmdCopyImageToBuffer);
#undef VK_D
        VkQueue queue = VK_NULL_HANDLE;
        pfn_vkGetDeviceQueue(dev, qfi, 0, &queue);

        VkPhysicalDeviceMemoryProperties mem_props{};
        pfn_vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);
        auto find_mem = [&](uint32_t type_bits, VkMemoryPropertyFlags req) -> uint32_t {
          for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
            if ((type_bits & (1u << i)) && (mem_props.memoryTypes[i].propertyFlags & req) == req)
              return i;
          }
          return UINT32_MAX;
        };

        // Compile all 11 real tfx_fg.hlsl compute shaders via glslangValidator.
        auto compile_hlsl = [&](const char* macro) -> std::vector<uint32_t> {
          char spv_path[128];
          snprintf(spv_path, sizeof(spv_path), "/tmp/tfx_fg_test_%d_%s.spv", (int)getpid(), macro);
          std::string dflag = std::string("-D") + macro + "=1";
          std::string iflag = std::string("-I") + inc_dir;
          pid_t pid = fork();
          if (pid == 0) {
            execlp("glslangValidator", "glslangValidator",
                   "-D", "-S", "comp", "-e", "CS", "-V", "--hlsl-offsets",
                   "--shift-cbuffer-binding", "comp", "0",
                   "--shift-texture-binding", "comp", "16",
                   "--shift-image-binding", "comp", "32",
                   "--shift-uav-binding", "comp", "32",
                   "--shift-sampler-binding", "comp", "48",
                   iflag.c_str(), dflag.c_str(), hlsl_path, "-o", spv_path,
                   nullptr);
            _exit(127);
          }
          int st = 0;
          if (pid < 0 || waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            unlink(spv_path);
            return {};
          }
          FILE* f = fopen(spv_path, "rb");
          std::vector<uint32_t> words;
          if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0 && (sz % 4) == 0) {
              words.resize((size_t)sz / 4);
              if (fread(words.data(), 1, (size_t)sz, f) != (size_t)sz) words.clear();
            }
            fclose(f);
          }
          unlink(spv_path);
          return words;
        };

        // Shared descriptor layout matching shifted HLSL registers: b0..b2, t0..t10, u0..u5, s0.
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        for (uint32_t i = 0; i < 3; ++i)
          bindings.push_back({0u + i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        for (uint32_t i = 0; i < 11; ++i)
          bindings.push_back({16u + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        for (uint32_t i = 0; i < 6; ++i)
          bindings.push_back({32u + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        bindings.push_back({48u, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});

        VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
                                            (uint32_t)bindings.size(), bindings.data()};
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        pfn_vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl);
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 0, nullptr};
        VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
        pfn_vkCreatePipelineLayout(dev, &plci, nullptr, &pipe_layout);

        const char* pass_macros[11] = {
            "TFX_FG_PASS_PREPARE_LUMA",
            "TFX_FG_PASS_LUMA_PYRAMID",
            "TFX_FG_PASS_GENERATE_SCD_HISTOGRAM",
            "TFX_FG_PASS_COMPUTE_SCD_DIVERGENCE",
            "TFX_FG_PASS_COMPUTE_OF",
            "TFX_FG_PASS_FILTER_OF",
            "TFX_FG_PASS_SCALE_OF",
            "TFX_FG_PASS_OF_VECTOR_FIELD",
            "TFX_FG_PASS_FRAME_INTERPOLATION",
            "TFX_FG_PASS_INPAINTING_PYRAMID",
            "TFX_FG_PASS_INPAINTING",
        };
        VkPipeline pipes[11]{};
        bool shaders_ok = true;
        for (int p = 0; p < 11; ++p) {
          auto spv = compile_hlsl(pass_macros[p]);
          if (spv.empty()) {
            printf("  FAIL: glslangValidator failed on %s\n", pass_macros[p]);
            shaders_ok = false;
            break;
          }
          VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size() * 4, spv.data()};
          VkShaderModule sm = VK_NULL_HANDLE;
          pfn_vkCreateShaderModule(dev, &smci, nullptr, &sm);
          VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                           {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                            VK_SHADER_STAGE_COMPUTE_BIT, sm, "CS", nullptr},
                                           pipe_layout, VK_NULL_HANDLE, -1};
          if (pfn_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipes[p]) != VK_SUCCESS)
            shaders_ok = false;
          pfn_vkDestroyShaderModule(dev, sm, nullptr);
        }
        CHECK(shaders_ok, "tfx_fg: all 11 FSR 3.1 compute shaders compile from tfx_fg.hlsl");

        struct vk_buf {
          VkBuffer buf = VK_NULL_HANDLE;
          VkDeviceMemory mem = VK_NULL_HANDLE;
          void* mapped = nullptr;
        };
        struct vk_img {
          VkImage img = VK_NULL_HANDLE;
          VkDeviceMemory mem = VK_NULL_HANDLE;
          VkImageView view = VK_NULL_HANDLE;
          VkImageView mips[6]{};
          uint32_t w = 0, h = 0, mip_count = 1;
        };
        std::vector<vk_buf> all_bufs;
        std::vector<vk_img> all_imgs;
        auto make_buf = [&](size_t sz, VkBufferUsageFlags usage) -> vk_buf {
          vk_buf b{};
          VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
          pfn_vkCreateBuffer(dev, &bci, nullptr, &b.buf);
          VkMemoryRequirements mr{};
          pfn_vkGetBufferMemoryRequirements(dev, b.buf, &mr);
          VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                                   find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
          pfn_vkAllocateMemory(dev, &mai, nullptr, &b.mem);
          pfn_vkBindBufferMemory(dev, b.buf, b.mem, 0);
          pfn_vkMapMemory(dev, b.mem, 0, sz, 0, &b.mapped);
          all_bufs.push_back(b);
          return b;
        };
        auto make_img = [&](uint32_t w, uint32_t h, VkFormat fmt, uint32_t mip_cnt = 1) -> vk_img {
          vk_img im{};
          im.w = w; im.h = h; im.mip_count = mip_cnt;
          VkImageCreateInfo ici2{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                 {w, h, 1}, mip_cnt, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
          pfn_vkCreateImage(dev, &ici2, nullptr, &im.img);
          VkMemoryRequirements mr{};
          pfn_vkGetImageMemoryRequirements(dev, im.img, &mr);
          VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                                   find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
          pfn_vkAllocateMemory(dev, &mai, nullptr, &im.mem);
          pfn_vkBindImageMemory(dev, im.img, im.mem, 0);
          VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im.img,
                                     VK_IMAGE_VIEW_TYPE_2D, fmt,
                                     {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, mip_cnt, 0, 1}};
          pfn_vkCreateImageView(dev, &ivci, nullptr, &im.view);
          if (mip_cnt > 1) {
            for (uint32_t m = 0; m < mip_cnt && m < 6; ++m) {
              ivci.subresourceRange.baseMipLevel = m;
              ivci.subresourceRange.levelCount = 1;
              pfn_vkCreateImageView(dev, &ivci, nullptr, &im.mips[m]);
            }
          }
          all_imgs.push_back(im);
          return im;
        };

        const uint32_t W = 256, H = 128;
        const uint32_t levels = trt_tfx_fg_pyramid_levels(W, H); // 5 levels: 256..16
        const uint32_t of_w = (W + 7u) / 8u, of_h = (H + 7u) / 8u;
        const uint32_t inpaint_mips = 6u;

        vk_img prev_img = make_img(W, H, VK_FORMAT_R8G8B8A8_UNORM);
        vk_img curr_img = make_img(W, H, VK_FORMAT_R8G8B8A8_UNORM);
        vk_img prev_depth_img = make_img(W, H, VK_FORMAT_R32_SFLOAT);
        vk_img curr_depth_img = make_img(W, H, VK_FORMAT_R32_SFLOAT);
        vk_img hud_mask_img   = make_img(W, H, VK_FORMAT_R8G8B8A8_UNORM);
        vk_img fi_raw   = make_img(W, H, VK_FORMAT_R16G16B16A16_SFLOAT);
        vk_img gen_img  = make_img(W, H, VK_FORMAT_R8G8B8A8_UNORM);
        vk_img dummy_u  = make_img(1, 1, VK_FORMAT_R32_UINT);
        vk_img dummy_f  = make_img(1, 1, VK_FORMAT_R16G16B16A16_SFLOAT);
        vk_img luma[2][7]{}, of_a[7]{}, of_b[7]{};
        for (uint32_t l = 0; l < levels; ++l) {
          uint32_t lw = trt_tfx_fg_level_dim(W, l), lh = trt_tfx_fg_level_dim(H, l);
          uint32_t ow = trt_tfx_fg_level_dim(of_w, l), oh = trt_tfx_fg_level_dim(of_h, l);
          luma[0][l] = make_img(lw, lh, VK_FORMAT_R8_UINT);
          luma[1][l] = make_img(lw, lh, VK_FORMAT_R8_UINT);
          of_a[l] = make_img(ow, oh, VK_FORMAT_R32_UINT);
          of_b[l] = make_img(ow, oh, VK_FORMAT_R32_UINT);
        }
        vk_img scd_hist = make_img(2304, 1, VK_FORMAT_R32_UINT);
        vk_img scd_prev = make_img(2304, 1, VK_FORMAT_R32_SFLOAT);
        vk_img scd_temp = make_img(3, 1, VK_FORMAT_R32_UINT);
        vk_img scd_out  = make_img(3, 1, VK_FORMAT_R32_UINT);
        vk_img mv_x     = make_img(of_w, of_h, VK_FORMAT_R32_UINT);
        vk_img mv_y     = make_img(of_w, of_h, VK_FORMAT_R32_UINT);
        vk_img inp_pyr  = make_img(W / 2, H / 2, VK_FORMAT_R16G16B16A16_SFLOAT, inpaint_mips);

        const size_t img_bytes = (size_t)W * H * 4;
        const size_t depth_bytes = (size_t)W * H * sizeof(float);
        const size_t of_bytes = (size_t)of_w * of_h * sizeof(u32);
        vk_buf stg_prev = make_buf(img_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        vk_buf stg_curr = make_buf(img_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        vk_buf stg_prev_d = make_buf(depth_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        vk_buf stg_curr_d = make_buf(depth_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        vk_buf stg_hud_m  = make_buf(img_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        vk_buf stg_of   = make_buf(of_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        vk_buf stg_out  = make_buf(img_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, nullptr, 0,
                                VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, 0.0f, VK_FALSE, 1.0f, VK_FALSE,
                                VK_COMPARE_OP_NEVER, 0.0f, 10.0f, VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_FALSE};
        VkSampler linear_samp = VK_NULL_HANDLE;
        pfn_vkCreateSampler(dev, &sci, nullptr, &linear_samp);

        VkCommandPoolCreateInfo cpci2{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                      VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfi};
        VkCommandPool cmd_pool = VK_NULL_HANDLE;
        pfn_vkCreateCommandPool(dev, &cpci2, nullptr, &cmd_pool);
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cmd_pool,
                                         VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        pfn_vkAllocateCommandBuffers(dev, &cbai, &cmd);

        // Allocate enough descriptor sets + UBOs for all dispatches in one run (~30 dispatches).
        constexpr uint32_t kMaxDispatches = 48;
        VkDescriptorPoolSize dps[4] = {
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kMaxDispatches * 3},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kMaxDispatches * 11},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kMaxDispatches * 6},
            {VK_DESCRIPTOR_TYPE_SAMPLER, kMaxDispatches},
        };
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr,
                                        0, kMaxDispatches, 4, dps};
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        pfn_vkCreateDescriptorPool(dev, &dpci, nullptr, &dpool);
        std::vector<VkDescriptorSetLayout> dsls(kMaxDispatches, dsl);
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dpool, kMaxDispatches, dsls.data()};
        std::vector<VkDescriptorSet> dsets(kMaxDispatches);
        pfn_vkAllocateDescriptorSets(dev, &dsai, dsets.data());

        vk_buf ubo0[kMaxDispatches]{}, ubo1[kMaxDispatches]{}, ubo2[kMaxDispatches]{};
        for (uint32_t i = 0; i < kMaxDispatches; ++i) {
          ubo0[i] = make_buf(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
          ubo1[i] = make_buf(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
          ubo2[i] = make_buf(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        }

        auto run_pair_ex = [&](const std::vector<u8>& prev_px, const std::vector<u8>& curr_px,
                               const std::vector<float>* prev_depth, const std::vector<float>* curr_depth,
                               bool depth_en, bool depth_inv,
                               const trt_tfx_fg_cb_fi_hud* hud_cb,
                               const std::vector<u8>* hud_mask_px,
                               std::vector<u8>& out_px,
                               bool camera_en = false,
                               trt_tfx_camera_result* out_cam_res = nullptr) {
          memcpy(stg_prev.mapped, prev_px.data(), img_bytes);
          memcpy(stg_curr.mapped, curr_px.data(), img_bytes);
          if (prev_depth && prev_depth->size() == (size_t)W * H) {
            memcpy(stg_prev_d.mapped, prev_depth->data(), depth_bytes);
          } else {
            memset(stg_prev_d.mapped, 0, depth_bytes);
          }
          if (curr_depth && curr_depth->size() == (size_t)W * H) {
            memcpy(stg_curr_d.mapped, curr_depth->data(), depth_bytes);
          } else {
            memset(stg_curr_d.mapped, 0, depth_bytes);
          }
          if (hud_mask_px && hud_mask_px->size() == img_bytes) {
            memcpy(stg_hud_m.mapped, hud_mask_px->data(), img_bytes);
          } else {
            memset(stg_hud_m.mapped, 0, img_bytes);
          }
          memset(stg_of.mapped, 0, of_bytes);
          memset(stg_out.mapped, 0, img_bytes);

          VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
          pfn_vkBeginCommandBuffer(cmd, &cbbi);

          // Transition all images from UNDEFINED -> GENERAL.
          std::vector<VkImageMemoryBarrier> init_barriers;
          for (const auto& im : all_imgs) {
            init_barriers.push_back({VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0,
                                     VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                     VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, im.img,
                                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, im.mip_count, 0, 1}});
          }
          pfn_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                                   (uint32_t)init_barriers.size(), init_barriers.data());

          VkClearColorValue zc{};
          VkImageSubresourceRange sr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
          pfn_vkCmdClearColorImage(cmd, scd_hist.img, VK_IMAGE_LAYOUT_GENERAL, &zc, 1, &sr);
          pfn_vkCmdClearColorImage(cmd, scd_prev.img, VK_IMAGE_LAYOUT_GENERAL, &zc, 1, &sr);
          pfn_vkCmdClearColorImage(cmd, scd_temp.img, VK_IMAGE_LAYOUT_GENERAL, &zc, 1, &sr);
          pfn_vkCmdClearColorImage(cmd, scd_out.img,  VK_IMAGE_LAYOUT_GENERAL, &zc, 1, &sr);
          pfn_vkCmdClearColorImage(cmd, mv_x.img,     VK_IMAGE_LAYOUT_GENERAL, &zc, 1, &sr);
          pfn_vkCmdClearColorImage(cmd, mv_y.img,     VK_IMAGE_LAYOUT_GENERAL, &zc, 1, &sr);

          VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
          pfn_vkCmdCopyBufferToImage(cmd, stg_prev.buf, prev_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
          pfn_vkCmdCopyBufferToImage(cmd, stg_curr.buf, curr_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
          pfn_vkCmdCopyBufferToImage(cmd, stg_prev_d.buf, prev_depth_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
          pfn_vkCmdCopyBufferToImage(cmd, stg_curr_d.buf, curr_depth_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
          pfn_vkCmdCopyBufferToImage(cmd, stg_hud_m.buf, hud_mask_img.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);

          auto mem_barrier = [&]() {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                               VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
            pfn_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
          };
          mem_barrier();

          uint32_t ds_cursor = 0;
          auto dispatch_pass = [&](int pipe_idx, const void* cb0, size_t sz0,
                                   const void* cb1, size_t sz1,
                                   const void* cb2, size_t sz2,
                                   VkImageView t0, VkImageView t1, VkImageView t2, VkImageView t3,
                                   VkImageView t4, VkImageView t5, VkImageView t6, VkImageView t7,
                                   VkImageView t8, VkImageView t9, VkImageView t10,
                                   VkImageView u0, VkImageView u1, VkImageView u2,
                                   VkImageView u3, VkImageView u4, VkImageView u5,
                                   uint32_t gx, uint32_t gy, uint32_t gz) {
            const uint32_t di = ds_cursor++;
            if (cb0 && sz0) memcpy(ubo0[di].mapped, cb0, sz0);
            if (cb1 && sz1) memcpy(ubo1[di].mapped, cb1, sz1);
            if (cb2 && sz2) memcpy(ubo2[di].mapped, cb2, sz2);
            else memset(ubo2[di].mapped, 0, sizeof(trt_tfx_fg_cb_fi_hud));
            VkDescriptorBufferInfo bis[3] = {
                {ubo0[di].buf, 0, 256},
                {ubo1[di].buf, 0, 256},
                {ubo2[di].buf, 0, 256},
            };
            VkImageView ts[11] = {t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10};
            VkImageView us[6] = {u0, u1, u2, u3, u4, u5};
            VkDescriptorImageInfo tiis[11]{}, uiis[6]{};
            for (int i = 0; i < 11; ++i)
              tiis[i] = {VK_NULL_HANDLE, ts[i] ? ts[i] : dummy_f.view, VK_IMAGE_LAYOUT_GENERAL};
            for (int i = 0; i < 6; ++i)
              uiis[i] = {VK_NULL_HANDLE, us[i] ? us[i] : dummy_u.view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo sii{linear_samp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            VkWriteDescriptorSet writes[4] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsets[di], 0, 0, 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, bis, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsets[di], 16, 0, 11, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, tiis, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsets[di], 32, 0, 6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, uiis, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsets[di], 48, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &sii, nullptr, nullptr},
            };
            pfn_vkUpdateDescriptorSets(dev, 4, writes, 0, nullptr);
            pfn_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[pipe_idx]);
            pfn_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 0, 1, &dsets[di], 0, nullptr);
            pfn_vkCmdDispatch(cmd, gx, gy, gz);
            mem_barrier();
          };

          const uint32_t wg_x = (W + 63u) / 64u, wg_y = (H + 63u) / 64u;
          auto seed_luma_scd = [&](VkImageView color_v, int slot, uint32_t fidx) {
            trt_tfx_fg_cb_of cb_of{static_cast<i32>(W), static_cast<i32>(H), 0, levels, fidx, 0, 0.f, 1.f};
            trt_tfx_fg_cb_of_spd cb_spd{levels - 1u, wg_x * wg_y, 0, 0, wg_x * wg_y, 0, 0, 0};
            dispatch_pass(0, &cb_of, sizeof(cb_of), &cb_spd, sizeof(cb_spd), nullptr, 0,
                          color_v, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                          nullptr, nullptr, nullptr,
                          luma[slot][0].view, nullptr, nullptr, nullptr, nullptr, nullptr,
                          (W + 31u) / 32u, (H + 31u) / 32u, 1u);
            dispatch_pass(1, &cb_of, sizeof(cb_of), &cb_spd, sizeof(cb_spd), nullptr, 0,
                          luma[slot][0].view, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                          nullptr, nullptr, nullptr,
                          luma[slot][1].view, luma[slot][2].view, luma[slot][3].view, luma[slot][4].view,
                          luma[slot][0].view, luma[slot][0].view, wg_x, wg_y, 1u);
            dispatch_pass(2, &cb_of, sizeof(cb_of), &cb_spd, sizeof(cb_spd), nullptr, 0,
                          luma[slot][0].view, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                          nullptr, nullptr, nullptr,
                          scd_hist.view, nullptr, nullptr, nullptr, nullptr, nullptr,
                          ((W / 3u) + 127u) / 128u, 16u, 9u);
            dispatch_pass(3, &cb_of, sizeof(cb_of), &cb_spd, sizeof(cb_spd), nullptr, 0,
                          nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                          nullptr, nullptr, nullptr,
                          scd_hist.view, scd_prev.view, scd_temp.view, scd_out.view, nullptr, nullptr,
                          9u, 3u, 1u);
          };

          const bool use_pre_hud_of = (hud_cb && hud_cb->hud_enabled != 0u &&
                                       hud_cb->hud_use_mask_tex != 0u && hud_mask_px != nullptr);
          VkImageView of_prev_view = prev_img.view;
          VkImageView of_curr_view = use_pre_hud_of ? hud_mask_img.view : curr_img.view;

          // Frame 0: prev -> slot 1; Frame 1: curr -> slot 0.
          seed_luma_scd(of_prev_view, 1, 0u);
          seed_luma_scd(of_curr_view, 0, 1u);

          for (int l = static_cast<int>(levels) - 1; l >= 0; --l) {
            const uint32_t ul = static_cast<uint32_t>(l);
            const uint32_t low = trt_tfx_fg_level_dim(of_w, ul);
            const uint32_t loh = trt_tfx_fg_level_dim(of_h, ul);
            trt_tfx_fg_cb_of cb_of{static_cast<i32>(W), static_cast<i32>(H), ul, levels, 1u, 0, 0.f, 1.f};
            dispatch_pass(4, &cb_of, sizeof(cb_of), nullptr, 0, nullptr, 0,
                          luma[0][ul].view, luma[1][ul].view, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                          nullptr, nullptr, nullptr,
                          of_a[ul].view, scd_out.view, nullptr, nullptr, nullptr, nullptr,
                          (low + 1u) / 2u, (loh + 1u) / 2u, 1u);
            dispatch_pass(5, &cb_of, sizeof(cb_of), nullptr, 0, nullptr, 0,
                          nullptr, nullptr, nullptr, of_a[ul].view, nullptr, nullptr, nullptr, nullptr,
                          nullptr, nullptr, nullptr,
                          of_b[ul].view, scd_out.view, nullptr, nullptr, nullptr, nullptr,
                          (low + 15u) / 16u, (loh + 3u) / 4u, 1u);
            if (l > 0) {
              const uint32_t next_ow = trt_tfx_fg_level_dim(of_w, ul - 1u);
              const uint32_t next_oh = trt_tfx_fg_level_dim(of_h, ul - 1u);
              dispatch_pass(6, &cb_of, sizeof(cb_of), nullptr, 0, nullptr, 0,
                            luma[0][ul].view, luma[1][ul].view, of_b[ul].view, nullptr, nullptr, nullptr, nullptr, nullptr,
                            nullptr, nullptr, nullptr,
                            of_a[ul - 1u].view, scd_out.view, nullptr, nullptr, nullptr, nullptr,
                            (next_ow + 3u) / 4u, (next_oh + 3u) / 4u, 1u);
            }
          }

          trt_tfx_camera_result cam_res{};
          const bool hud_on = (hud_cb && hud_cb->hud_enabled != 0u);
          if (camera_en) {
            VkBufferImageCopy of_region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {of_w, of_h, 1}};
            pfn_vkCmdCopyImageToBuffer(cmd, of_b[0].img, VK_IMAGE_LAYOUT_GENERAL, stg_of.buf, 1, &of_region);
            VkMemoryBarrier host_mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
            pfn_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                     0, 1, &host_mb, 0, nullptr, 0, nullptr);
            pfn_vkEndCommandBuffer(cmd);
            VkSubmitInfo si1{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
            pfn_vkQueueSubmit(queue, 1, &si1, VK_NULL_HANDLE);
            pfn_vkQueueWaitIdle(queue);

            trt_tfx_rect hrects[TRT_TFX_MAX_HUD_RECTS]{};
            u32 hcount = 0u;
            if (hud_on && hud_cb->hud_rect_count > 0u) {
              hcount = hud_cb->hud_rect_count > TRT_TFX_MAX_HUD_RECTS ? TRT_TFX_MAX_HUD_RECTS : hud_cb->hud_rect_count;
              for (u32 r = 0u; r < hcount; ++r) {
                hrects[r] = {hud_cb->hud_rects[r][0], hud_cb->hud_rects[r][1],
                             hud_cb->hud_rects[r][2], hud_cb->hud_rects[r][3]};
              }
            }
            trt_gpu_derive_tfx_camera_from_of(
                static_cast<const u32*>(stg_of.mapped), of_w, of_h, W, H, of_w * 4u,
                hcount ? hrects : nullptr, hcount, 0, 0, &cam_res);

            pfn_vkBeginCommandBuffer(cmd, &cbbi);
          } else {
            cam_res.fallback = 1u;
            snprintf(cam_res.reason, sizeof(cam_res.reason), "disabled");
          }
          if (out_cam_res) *out_cam_res = cam_res;

          const trt_tfx_fg_cb_fi cb_fi = trt_tfx_fg_fill_cb_fi(
              W, H, 1u, false, 0u, false, depth_en, depth_inv, hud_on,
              cam_res.active != 0u, cam_res.mv_uv_x, cam_res.mv_uv_y);
          const trt_tfx_fg_cb_fi_spd cb_fi_spd{inpaint_mips, wg_x * wg_y, 0u, 0u};
          const trt_tfx_fg_cb_fi_hud zero_hud{};
          const trt_tfx_fg_cb_fi_hud* use_hud = hud_cb ? hud_cb : &zero_hud;
          dispatch_pass(7, &cb_fi, sizeof(cb_fi), &cb_fi_spd, sizeof(cb_fi_spd), use_hud, sizeof(*use_hud),
                        of_prev_view, of_curr_view, of_b[0].view, nullptr, nullptr, nullptr, nullptr, scd_out.view,
                        nullptr, nullptr, nullptr,
                        mv_x.view, mv_y.view, nullptr, nullptr, nullptr, nullptr,
                        (of_w + 7u) / 8u, (of_h + 7u) / 8u, 1u);
          dispatch_pass(8, &cb_fi, sizeof(cb_fi), &cb_fi_spd, sizeof(cb_fi_spd), use_hud, sizeof(*use_hud),
                        of_prev_view, of_curr_view, of_b[0].view, mv_x.view, mv_y.view, nullptr, nullptr, scd_out.view,
                        depth_en ? prev_depth_img.view : nullptr,
                        depth_en ? curr_depth_img.view : nullptr,
                        nullptr,
                        fi_raw.view, nullptr, nullptr, nullptr, nullptr, nullptr,
                        (W + 7u) / 8u, (H + 7u) / 8u, 1u);
          dispatch_pass(9, &cb_fi, sizeof(cb_fi), &cb_fi_spd, sizeof(cb_fi_spd), use_hud, sizeof(*use_hud),
                        nullptr, nullptr, nullptr, nullptr, nullptr, fi_raw.view, nullptr, nullptr,
                        nullptr, nullptr, nullptr,
                        inp_pyr.mips[0], inp_pyr.mips[1], inp_pyr.mips[2],
                        inp_pyr.mips[3], inp_pyr.mips[4], inp_pyr.mips[5],
                        wg_x, wg_y, 1u);
          dispatch_pass(10, &cb_fi, sizeof(cb_fi), &cb_fi_spd, sizeof(cb_fi_spd), use_hud, sizeof(*use_hud),
                        prev_img.view, curr_img.view, nullptr, nullptr, nullptr, fi_raw.view, inp_pyr.view, nullptr,
                        nullptr, nullptr,
                        (hud_on && use_hud->hud_use_mask_tex != 0u) ? hud_mask_img.view : nullptr,
                        gen_img.view, nullptr, nullptr, nullptr, nullptr, nullptr,
                        (W + 7u) / 8u, (H + 7u) / 8u, 1u);

          pfn_vkCmdCopyImageToBuffer(cmd, gen_img.img, VK_IMAGE_LAYOUT_GENERAL, stg_out.buf, 1, &region);
          VkMemoryBarrier host_mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
          pfn_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                   0, 1, &host_mb, 0, nullptr, 0, nullptr);
          pfn_vkEndCommandBuffer(cmd);

          VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
          pfn_vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
          pfn_vkQueueWaitIdle(queue);
          out_px.resize(img_bytes);
          memcpy(out_px.data(), stg_out.mapped, img_bytes);
        };
        auto run_pair = [&](const std::vector<u8>& prev_px, const std::vector<u8>& curr_px,
                            std::vector<u8>& out_px) {
          run_pair_ex(prev_px, curr_px, nullptr, nullptr, false, false, nullptr, nullptr, out_px);
        };

        auto render_pattern = [&](float cx) -> std::vector<u8> {
          std::vector<u8> px(img_bytes);
          for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
              // Subtle vertical gradient background + bright Gaussian-envelope textured sprite at x=cx.
              const float bg = 0.08f + 0.05f * (static_cast<float>(y) / static_cast<float>(H));
              const float dx = static_cast<float>(x) - cx;
              const float dy = static_cast<float>(y) - 64.0f;
              const float env = expf(-(dx * dx) / (2.0f * 10.0f * 10.0f)) *
                                expf(-(dy * dy) / (2.0f * 26.0f * 26.0f));
              const float tex = 0.72f + 0.28f * cosf(dx * 0.45f) * cosf(dy * 0.35f);
              const float r = fminf(1.0f, bg + 0.85f * env * tex);
              const float g = fminf(1.0f, bg * 0.9f + 0.55f * env * (0.6f + 0.4f * sinf(dx * 0.3f)));
              const float b = fminf(1.0f, bg * 1.1f + 0.35f * env);
              const size_t idx = ((size_t)y * W + x) * 4u;
              px[idx + 0] = static_cast<u8>(lroundf(r * 255.0f));
              px[idx + 1] = static_cast<u8>(lroundf(g * 255.0f));
              px[idx + 2] = static_cast<u8>(lroundf(b * 255.0f));
              px[idx + 3] = 255u;
            }
          }
          return px;
        };

        auto measure_centroid_x = [&](const std::vector<u8>& px) -> double {
          double wsum = 0.0, xsum = 0.0;
          for (uint32_t y = 32; y < 96; ++y) {
            for (uint32_t x = 40; x < 160; ++x) {
              const size_t idx = ((size_t)y * W + x) * 4u;
              const double r = px[idx + 0] / 255.0;
              const double bg = 0.08 + 0.05 * (static_cast<double>(y) / static_cast<double>(H));
              const double excess = r - bg - 0.10;
              if (excess > 0.0) {
                wsum += excess;
                xsum += excess * static_cast<double>(x);
              }
            }
          }
          return wsum > 0.0 ? (xsum / wsum) : -1.0;
        };

        auto frame_mae = [&](const std::vector<u8>& a, const std::vector<u8>& b, double* out_max) -> double {
          double sum = 0.0, mx = 0.0;
          const size_t n = (size_t)W * H;
          for (size_t i = 0; i < n; ++i) {
            for (int c = 0; c < 3; ++c) {
              const double d = fabs(static_cast<double>(a[i * 4 + c]) - static_cast<double>(b[i * 4 + c])) / 255.0;
              sum += d;
              if (d > mx) mx = d;
            }
          }
          if (out_max) *out_max = mx;
          return sum / static_cast<double>(n * 3u);
        };

        // Test (a): Translating gradient shifted by N = 8 px (cx: 96 -> 104).
        const float cx_prev = 96.0f, cx_curr = 104.0f;
        const std::vector<u8> prev_a = render_pattern(cx_prev);
        const std::vector<u8> curr_a = render_pattern(cx_curr);
        const std::vector<u8> mid_ref = render_pattern((cx_prev + cx_curr) * 0.5f);
        std::vector<u8> gen_a;
        run_pair(prev_a, curr_a, gen_a);

        const double c_prev = measure_centroid_x(prev_a);
        const double c_curr = measure_centroid_x(curr_a);
        const double c_gen = measure_centroid_x(gen_a);
        const double measured_shift = c_gen - c_prev;
        const double expected_half_shift = (c_curr - c_prev) * 0.5;
        double max_diff_prev = 0.0, max_diff_curr = 0.0, max_diff_mid = 0.0;
        const double mae_prev = frame_mae(gen_a, prev_a, &max_diff_prev);
        const double mae_curr = frame_mae(gen_a, curr_a, &max_diff_curr);
        const double mae_mid = frame_mae(gen_a, mid_ref, &max_diff_mid);

        // Compare against naive 50/50 blend (ghosted blend) to prove real motion compensation.
        std::vector<u8> naive_blend(img_bytes);
        for (size_t i = 0; i < img_bytes; ++i)
          naive_blend[i] = static_cast<u8>((static_cast<unsigned>(prev_a[i]) + curr_a[i] + 1u) / 2u);
        const double mae_blend_mid = frame_mae(naive_blend, mid_ref, nullptr);

        printf("  [translating N=8px] c_prev=%.3f c_gen=%.3f c_curr=%.3f shift=%.3f (target N/2=%.3f)\n",
               c_prev, c_gen, c_curr, measured_shift, expected_half_shift);
        printf("  [translating N=8px] mae_prev=%.4f (max=%.3f) mae_curr=%.4f (max=%.3f) mae_vs_mid_ref=%.4f (naive_blend=%.4f)\n",
               mae_prev, max_diff_prev, mae_curr, max_diff_curr, mae_mid, mae_blend_mid);

        CHECK(c_gen > c_prev + 1.0 && c_gen < c_curr - 1.0 &&
                  fabs(measured_shift - expected_half_shift) <= 1.25,
              "tfx_fg (a): interpolated pattern centroid sits within 1.25px of N/2 midpoint");
        CHECK(max_diff_prev > 0.08 && max_diff_curr > 0.08 &&
                  mae_prev > 0.004 && mae_curr > 0.004,
              "tfx_fg (a): generated frame differs meaningfully from both real inputs");
        CHECK(mae_mid < mae_blend_mid,
              "tfx_fg (a): optical-flow output beats naive 50/50 blend against true midpoint frame");

        // Test (b): Static frame pair (identical inputs, cx = 100.0).
        const std::vector<u8> static_f = render_pattern(100.0f);
        std::vector<u8> gen_b;
        run_pair(static_f, static_f, gen_b);
        double max_diff_static = 0.0;
        const double mae_static = frame_mae(gen_b, static_f, &max_diff_static);
        printf("  [static pair] mae=%.6f max_diff=%.4f\n", mae_static, max_diff_static);
        CHECK(mae_static <= 0.005 && max_diff_static <= 0.025,
              "tfx_fg (b): static frame pair matches input within small tolerance (no hallucinated motion)");

        // Test (c): Depth-assisted disocclusion (Standard-Z and Reversed-Z vs flow-only).
        auto render_disocc_frame = [&](uint32_t bx, bool inverted_z, std::vector<float>& out_depth) -> std::vector<u8> {
          std::vector<u8> px(img_bytes);
          out_depth.resize((size_t)W * H);
          for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
              // Textured striped background at far depth, bright solid foreground box at near depth.
              const bool fg = (x >= bx && x < bx + 40u && y >= 32u && y < 96u);
              const float d_std = fg ? 0.20f : 0.90f;
              out_depth[(size_t)y * W + x] = inverted_z ? (1.0f - d_std) : d_std;
              float r = 0.0f, g = 0.0f, b = 0.0f;
              if (fg) {
                r = 0.92f;
                g = 0.22f + 0.15f * sinf(static_cast<float>(y) * 0.25f);
                b = 0.18f;
              } else {
                const float stripe = 0.5f + 0.5f * cosf(static_cast<float>(x) * 0.35f + static_cast<float>(y) * 0.2f);
                r = 0.08f + 0.18f * stripe;
                g = 0.22f + 0.26f * stripe;
                b = 0.40f + 0.22f * (1.0f - stripe);
              }
              const size_t idx = ((size_t)y * W + x) * 4u;
              px[idx + 0] = static_cast<u8>(lroundf(r * 255.0f));
              px[idx + 1] = static_cast<u8>(lroundf(g * 255.0f));
              px[idx + 2] = static_cast<u8>(lroundf(b * 255.0f));
              px[idx + 3] = 255u;
            }
          }
          return px;
        };
        std::vector<float> prev_d_std, curr_d_std, prev_d_rev, curr_d_rev;
        const std::vector<u8> dis_prev = render_disocc_frame(64u, false, prev_d_std);
        const std::vector<u8> dis_curr = render_disocc_frame(84u, false, curr_d_std);
        render_disocc_frame(64u, true, prev_d_rev);
        render_disocc_frame(84u, true, curr_d_rev);
        std::vector<float> dummy_d;
        const std::vector<u8> dis_mid_true = render_disocc_frame(74u, false, dummy_d);

        std::vector<u8> gen_dis_flow, gen_dis_std, gen_dis_rev;
        run_pair_ex(dis_prev, dis_curr, nullptr, nullptr, false, false, nullptr, nullptr, gen_dis_flow);
        run_pair_ex(dis_prev, dis_curr, &prev_d_std, &curr_d_std, true, false, nullptr, nullptr, gen_dis_std);
        run_pair_ex(dis_prev, dis_curr, &prev_d_rev, &curr_d_rev, true, true, nullptr, nullptr, gen_dis_rev);

        // Evaluate the newly uncovered wake x in [64, 74), y in [40, 88) where prev=FG, curr=BG, true midpoint=BG.
        auto rect_rgb_mae = [&](const std::vector<u8>& a, const std::vector<u8>& b,
                                uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                                uint32_t* out_diff_px) -> double {
          double sum = 0.0;
          uint32_t diff_px = 0;
          const size_t cnt = (size_t)(x1 - x0) * (y1 - y0);
          for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
              const size_t idx = ((size_t)y * W + x) * 4u;
              bool p_diff = false;
              for (int c = 0; c < 3; ++c) {
                if (a[idx + c] != b[idx + c]) p_diff = true;
                sum += fabs(static_cast<double>(a[idx + c]) - static_cast<double>(b[idx + c])) / 255.0;
              }
              if (p_diff) ++diff_px;
            }
          }
          if (out_diff_px) *out_diff_px = diff_px;
          return sum / static_cast<double>(cnt * 3u);
        };
        uint32_t wake_diff_std = 0, rev_vs_std_diff = 0;
        const double wake_mae_flow = rect_rgb_mae(gen_dis_flow, dis_mid_true, 64u, 40u, 74u, 88u, nullptr);
        const double wake_mae_std = rect_rgb_mae(gen_dis_std, dis_mid_true, 64u, 40u, 74u, 88u, &wake_diff_std);
        rect_rgb_mae(gen_dis_rev, gen_dis_std, 0u, 0u, W, H, &rev_vs_std_diff);
        printf("  [depth disocclusion wake] flow_only_mae=%.4f depth_std_mae=%.4f (wake_diff_px=%u) rev_vs_std_diff_px=%u\n",
               wake_mae_flow, wake_mae_std, wake_diff_std, rev_vs_std_diff);
        CHECK(wake_mae_std < 0.01 && wake_mae_std < wake_mae_flow * 0.25,
              "tfx_p2 (c): depth disocclusion recovers true background cleanly (eliminates wake ghost/smear)");
        CHECK(rev_vs_std_diff == 0u,
              "tfx_p2 (c): reversed-Z depth matches standard-Z pixel-for-pixel across full frame");

        // Test (d): HUD compositing (moving scene + static HUD rect, hud_nearest=0/1, pre-HUD mask, HUD-off parity).
        auto stamp_hud = [&](std::vector<u8>& px, bool alt_counter) {
          // Corner HUD block at {12, 88, 48, 28}: sharp high-contrast border + bars + glyph-like blocks.
          for (uint32_t y = 88u; y < 116u; ++y) {
            for (uint32_t x = 12u; x < 60u; ++x) {
              const size_t idx = ((size_t)y * W + x) * 4u;
              const bool border = (x == 12u || x == 59u || y == 88u || y == 115u);
              const bool bar = (y >= 96u && y < 108u && x >= 18u && x < (alt_counter ? 50u : 38u));
              if (border) {
                px[idx + 0] = 250u; px[idx + 1] = 250u; px[idx + 2] = 250u; px[idx + 3] = 255u;
              } else if (bar) {
                px[idx + 0] = alt_counter ? 40u : 240u;
                px[idx + 1] = 220u;
                px[idx + 2] = 50u;
                px[idx + 3] = 255u;
              } else {
                px[idx + 0] = 16u; px[idx + 1] = 20u; px[idx + 2] = 30u; px[idx + 3] = 255u;
              }
            }
          }
        };
        const std::vector<u8> hud_scene_prev = render_pattern(96.0f);
        const std::vector<u8> hud_scene_curr = render_pattern(104.0f);
        std::vector<u8> hud_prev = hud_scene_prev;
        std::vector<u8> hud_curr = hud_scene_curr;
        stamp_hud(hud_prev, false);
        stamp_hud(hud_curr, true);

        trt_tfx_fg_cb_fi_hud hud_rect_cb{};
        hud_rect_cb.hud_enabled = 1u;
        hud_rect_cb.hud_nearest = 0u;
        hud_rect_cb.hud_rect_count = 1u;
        hud_rect_cb.hud_rects[0][0] = 12;
        hud_rect_cb.hud_rects[0][1] = 88;
        hud_rect_cb.hud_rects[0][2] = 48;
        hud_rect_cb.hud_rects[0][3] = 28;

        std::vector<u8> gen_hud_curr, gen_hud_prev, gen_hud_premask, gen_hud_off, gen_p1_clean;
        run_pair_ex(hud_prev, hud_curr, nullptr, nullptr, false, false, &hud_rect_cb, nullptr, gen_hud_curr);
        hud_rect_cb.hud_nearest = 1u;
        run_pair_ex(hud_prev, hud_curr, nullptr, nullptr, false, false, &hud_rect_cb, nullptr, gen_hud_prev);

        trt_tfx_fg_cb_fi_hud hud_mask_cb{};
        hud_mask_cb.hud_enabled = 1u;
        hud_mask_cb.hud_nearest = 0u;
        hud_mask_cb.hud_rect_count = 0u;
        hud_mask_cb.hud_use_mask_tex = 1u;
        run_pair_ex(hud_scene_prev, hud_curr, nullptr, nullptr, false, false, &hud_mask_cb, &hud_scene_curr, gen_hud_premask);

        // HUD-off / depth-off parity vs clean Phase 1 call.
        trt_tfx_fg_cb_fi_hud hud_disabled_cb{};
        hud_disabled_cb.hud_enabled = 0u;
        run_pair_ex(hud_prev, hud_curr, nullptr, nullptr, false, false, &hud_disabled_cb, nullptr, gen_hud_off);
        run_pair(hud_prev, hud_curr, gen_p1_clean);

        uint32_t hud_curr_diff_px = 0, hud_prev_diff_px = 0, hud_premask_diff_px = 0, off_vs_p1_diff_px = 0;
        rect_rgb_mae(gen_hud_curr, hud_curr, 12u, 88u, 60u, 116u, &hud_curr_diff_px);
        rect_rgb_mae(gen_hud_prev, hud_prev, 12u, 88u, 60u, 116u, &hud_prev_diff_px);
        rect_rgb_mae(gen_hud_premask, hud_curr, 12u, 88u, 60u, 116u, &hud_premask_diff_px);
        rect_rgb_mae(gen_hud_off, gen_p1_clean, 0u, 0u, W, H, &off_vs_p1_diff_px);

        auto measure_centroid_range_x = [&](const std::vector<u8>& px, uint32_t y0, uint32_t y1) -> double {
          double wsum = 0.0, xsum = 0.0;
          for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = 40; x < 160; ++x) {
              const size_t idx = ((size_t)y * W + x) * 4u;
              const double r = px[idx + 0] / 255.0;
              const double bg = 0.08 + 0.05 * (static_cast<double>(y) / static_cast<double>(H));
              const double excess = r - bg - 0.10;
              if (excess > 0.0) {
                wsum += excess;
                xsum += excess * static_cast<double>(x);
              }
            }
          }
          return wsum > 0.0 ? (xsum / wsum) : -1.0;
        };
        const double c_hud_prev = measure_centroid_range_x(hud_prev, 32u, 84u);
        const double c_hud_curr = measure_centroid_range_x(hud_curr, 32u, 84u);
        const double c_hud_scene = measure_centroid_range_x(gen_hud_curr, 32u, 84u);
        const double mae_hud_scene = rect_rgb_mae(gen_hud_curr, mid_ref, 40u, 24u, 160u, 80u, nullptr);
        const double mae_blend_scene = rect_rgb_mae(naive_blend, mid_ref, 40u, 24u, 160u, 80u, nullptr);
        printf("  [HUD composite] curr_rect_diff_px=%u prev_rect_diff_px=%u premask_diff_px=%u off_vs_p1_diff_px=%u scene_c=%.3f (prev=%.3f curr=%.3f)\n",
               hud_curr_diff_px, hud_prev_diff_px, hud_premask_diff_px, off_vs_p1_diff_px, c_hud_scene, c_hud_prev, c_hud_curr);
        CHECK(hud_curr_diff_px == 0u,
              "tfx_p2 (d): HUD rect on generated frame is byte-identical to curr_real (hud_nearest=0)");
        CHECK(hud_prev_diff_px == 0u,
              "tfx_p2 (d): HUD rect on generated frame is byte-identical to prev_real (hud_nearest=1)");
        CHECK(hud_premask_diff_px == 0u,
              "tfx_p2 (d): pre-HUD mask composite preserves HUD byte-identical to curr_real");
        CHECK(c_hud_scene > c_hud_prev + 1.0 && c_hud_scene < c_hud_curr - 1.0 &&
                  fabs((c_hud_scene - c_hud_prev) - (c_hud_curr - c_hud_prev) * 0.5) <= 1.25 &&
                  mae_hud_scene < mae_blend_scene,
              "tfx_p2 (d): moving scene region outside HUD still interpolates cleanly");
        CHECK(off_vs_p1_diff_px == 0u,
              "tfx_p2 (c): disable_depth/disable_hud produce byte-for-byte identical output to Phase 1");

        // Test (e): Whole-frame camera pan (normal play speed) — Phase 2 camera vs Dispatch A flow-only.
        auto render_pan_world = [&](float cam_x, float cam_y) -> std::vector<u8> {
          std::vector<u8> px(img_bytes);
          for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
              const float wx = static_cast<float>(x) + cam_x;
              const float wy = static_cast<float>(y) + cam_y;
              float r = 0.0f, g = 0.0f, b = 0.0f;
              // Top sky gradient (smooth low-contrast region where block SAD falls back to 0)
              const float hill_y = 44.0f + 10.0f * sinf(wx * 0.055f) + 5.0f * cosf(wx * 0.13f);
              if (static_cast<float>(y) < hill_y) {
                const float sky_t = static_cast<float>(y) / static_cast<float>(H);
                r = 0.18f + 0.12f * sky_t;
                g = 0.34f + 0.16f * sky_t;
                b = 0.62f + 0.10f * sky_t;
              } else {
                // Multi-frequency painted run-and-gun ground + repeating fence posts + ink outlines
                const float band = 0.5f + 0.5f * sinf(wx * 0.18f + wy * 0.10f);
                const float fence = fmodf(wx + 4096.0f, 16.0f);
                const bool post = (fence < 3.0f && wy > hill_y + 8.0f && wy < hill_y + 42.0f);
                const bool ink = (fabsf(static_cast<float>(y) - hill_y) < 1.5f);
                if (ink) {
                  r = 0.08f; g = 0.08f; b = 0.10f;
                } else if (post) {
                  r = 0.85f; g = 0.72f; b = 0.35f;
                } else {
                  r = 0.16f + 0.22f * band + 0.08f * cosf(wx * 0.37f);
                  g = 0.38f + 0.28f * band;
                  b = 0.14f + 0.12f * sinf(wy * 0.28f);
                }
              }
              const size_t idx = ((size_t)y * W + x) * 4u;
              px[idx + 0] = static_cast<u8>(lroundf(fminf(1.0f, fmaxf(0.0f, r)) * 255.0f));
              px[idx + 1] = static_cast<u8>(lroundf(fminf(1.0f, fmaxf(0.0f, g)) * 255.0f));
              px[idx + 2] = static_cast<u8>(lroundf(fminf(1.0f, fmaxf(0.0f, b)) * 255.0f));
              px[idx + 3] = 255u;
            }
          }
          return px;
        };

        // Camera pans +12 px/frame horizontally (midpoint at +6 px).
        const std::vector<u8> pan_prev = render_pan_world(0.0f, 0.0f);
        const std::vector<u8> pan_curr = render_pan_world(12.0f, 0.0f);
        const std::vector<u8> pan_mid_true = render_pan_world(6.0f, 0.0f);
        std::vector<u8> pan_gen_flow_only, pan_gen_camera, pan_gen_cam_off;
        trt_tfx_camera_result pan_cam_res{};
        run_pair_ex(pan_prev, pan_curr, nullptr, nullptr, false, false, nullptr, nullptr, pan_gen_flow_only, false, nullptr);
        run_pair_ex(pan_prev, pan_curr, nullptr, nullptr, false, false, nullptr, nullptr, pan_gen_camera, true, &pan_cam_res);
        run_pair_ex(pan_prev, pan_curr, nullptr, nullptr, false, false, nullptr, nullptr, pan_gen_cam_off, false, nullptr);

        auto measure_pan_ghost = [&](const std::vector<u8>& a, const std::vector<u8>& b,
                                     uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                                     double* out_max_err, uint32_t* out_ghost_px) -> double {
          double sum = 0.0, max_e = 0.0;
          uint32_t ghost_px = 0;
          const size_t cnt = (size_t)(x1 - x0) * (y1 - y0);
          for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
              const size_t idx = ((size_t)y * W + x) * 4u;
              double px_max = 0.0;
              for (int c = 0; c < 3; ++c) {
                const double d = fabs(static_cast<double>(a[idx + c]) - static_cast<double>(b[idx + c])) / 255.0;
                sum += d;
                if (d > px_max) px_max = d;
              }
              if (px_max > max_e) max_e = px_max;
              if (px_max > 0.08) ++ghost_px;
            }
          }
          if (out_max_err) *out_max_err = max_e;
          if (out_ghost_px) *out_ghost_px = ghost_px;
          return sum / static_cast<double>(cnt * 3u);
        };

        double pan_max_flow = 0.0, pan_max_cam = 0.0;
        uint32_t pan_ghost_flow = 0, pan_ghost_cam = 0, pan_cam_off_diff_px = 0;
        const double pan_mae_flow = measure_pan_ghost(pan_gen_flow_only, pan_mid_true, 0u, 0u, W, H, &pan_max_flow, &pan_ghost_flow);
        const double pan_mae_cam = measure_pan_ghost(pan_gen_camera, pan_mid_true, 0u, 0u, W, H, &pan_max_cam, &pan_ghost_cam);
        double int_max_flow = 0.0, int_max_cam = 0.0;
        uint32_t int_ghost_flow = 0, int_ghost_cam = 0;
        const double int_mae_flow = measure_pan_ghost(pan_gen_flow_only, pan_mid_true, 12u, 0u, W - 12u, H, &int_max_flow, &int_ghost_flow);
        const double int_mae_cam = measure_pan_ghost(pan_gen_camera, pan_mid_true, 12u, 0u, W - 12u, H, &int_max_cam, &int_ghost_cam);
        rect_rgb_mae(pan_gen_cam_off, pan_gen_flow_only, 0u, 0u, W, H, &pan_cam_off_diff_px);

        printf("  [pan 12px full] flow_only_mae=%.4f (max=%.3f ghost_px=%u) camera_mae=%.4f (max=%.3f ghost_px=%u) mv=(%.2f,%.2f)\n",
               pan_mae_flow, pan_max_flow, pan_ghost_flow, pan_mae_cam, pan_max_cam, pan_ghost_cam,
               pan_cam_res.mv_px_x, pan_cam_res.mv_px_y);
        printf("  [pan 12px interior] flow_only_mae=%.4f (max=%.3f ghost_px=%u) camera_mae=%.4f (max=%.3f ghost_px=%u) cam_off_diff_px=%u\n",
               int_mae_flow, int_max_flow, int_ghost_flow, int_mae_cam, int_max_cam, int_ghost_cam, pan_cam_off_diff_px);

        CHECK(pan_cam_res.active == 1u &&
                  fabsf(pan_cam_res.mv_px_x - 12.0f) <= 1.0f &&
                  fabsf(pan_cam_res.mv_px_y) <= 1.0f,
              "tfx_p2 (e): bridge derives pan MV (+12, 0)px from real Lavapipe optical flow");
        CHECK(pan_mae_cam <= 0.005 && pan_mae_cam < pan_mae_flow &&
                  pan_ghost_cam <= pan_ghost_flow && pan_max_cam <= pan_max_flow,
              "tfx_p2 (e): camera pan beats Dispatch A flow-only on full-frame MAE & ghosting");
        CHECK(int_mae_cam <= 0.003 && int_ghost_cam == 0u && int_ghost_cam <= int_ghost_flow,
              "tfx_p2 (e): pan interior produces clean midpoint with zero double-image ghost pixels");
        CHECK(pan_cam_off_diff_px == 0u,
              "tfx_p2 (e): camera-off produces byte-for-byte identical output to Dispatch A");

        // Camera pan + static corner HUD -> HUD remains byte-identical while pan stays clean.
        std::vector<u8> pan_hud_prev = pan_prev, pan_hud_curr = pan_curr;
        stamp_hud(pan_hud_prev, false);
        stamp_hud(pan_hud_curr, true);
        std::vector<u8> pan_hud_gen;
        trt_tfx_camera_result pan_hud_cam_res{};
        hud_rect_cb.hud_nearest = 0u;
        run_pair_ex(pan_hud_prev, pan_hud_curr, nullptr, nullptr, false, false, &hud_rect_cb, nullptr,
                    pan_hud_gen, true, &pan_hud_cam_res);
        uint32_t pan_hud_diff_px = 0;
        rect_rgb_mae(pan_hud_gen, pan_hud_curr, 12u, 88u, 60u, 116u, &pan_hud_diff_px);
        const double pan_hud_bg_mae = measure_pan_ghost(pan_hud_gen, pan_mid_true, 64u, 0u, W - 12u, H, nullptr, nullptr);
        printf("  [pan + HUD] cam_active=%u mv=(%.2f,%.2f) hud_diff_px=%u bg_mae=%.4f\n",
               pan_hud_cam_res.active, pan_hud_cam_res.mv_px_x, pan_hud_cam_res.mv_px_y,
               pan_hud_diff_px, pan_hud_bg_mae);
        CHECK(pan_hud_cam_res.active == 1u && pan_hud_diff_px == 0u && pan_hud_bg_mae <= 0.005,
              "tfx_p2 (e): camera pan + HUD keeps HUD byte-identical while panning world cleanly");

        // Static scene with camera_en=true -> falls back cleanly to per-pixel flow.
        std::vector<u8> gen_static_cam;
        trt_tfx_camera_result static_cam_res{};
        run_pair_ex(static_f, static_f, nullptr, nullptr, false, false, nullptr, nullptr,
                    gen_static_cam, true, &static_cam_res);
        CHECK(static_cam_res.active == 0u && static_cam_res.fallback == 1u,
              "tfx_p2 (e): static scene with camera enabled falls back cleanly to per-pixel flow");

        pfn_vkDestroyDescriptorPool(dev, dpool, nullptr);
        pfn_vkDestroyCommandPool(dev, cmd_pool, nullptr);
        pfn_vkDestroySampler(dev, linear_samp, nullptr);
        for (int p = 0; p < 11; ++p)
          if (pipes[p]) pfn_vkDestroyPipeline(dev, pipes[p], nullptr);
        pfn_vkDestroyPipelineLayout(dev, pipe_layout, nullptr);
        pfn_vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
        for (const auto& im : all_imgs) {
          for (uint32_t m = 0; m < 6; ++m)
            if (im.mips[m]) pfn_vkDestroyImageView(dev, im.mips[m], nullptr);
          if (im.view) pfn_vkDestroyImageView(dev, im.view, nullptr);
          if (im.img) pfn_vkDestroyImage(dev, im.img, nullptr);
          if (im.mem) pfn_vkFreeMemory(dev, im.mem, nullptr);
        }
        for (const auto& b : all_bufs) {
          if (b.mapped) pfn_vkUnmapMemory(dev, b.mem);
          if (b.buf) pfn_vkDestroyBuffer(dev, b.buf, nullptr);
          if (b.mem) pfn_vkFreeMemory(dev, b.mem, nullptr);
        }
        pfn_vkDestroyDevice(dev, nullptr);
        pfn_vkDestroyInstance(inst, nullptr);
        dlclose(vk_lib);
        return 0;
      };
      CHECK(run_fg_vk_test() == 0, "tfx_fg: Lavapipe Vulkan shader correctness suite executed cleanly");
    }

    // ---- Phase 3: Frame Pacing (<2ms jitter), Adaptive Fallback, Anti-Flap & Default-Off Proof ----
    printf("\nTFX Phase 3 (pacing, adaptive headroom fallback, anti-flap, opted-out parity):\n");
    if (tfx_sc) {
      const void** tvt = *static_cast<const void***>(tfx_sc);
      using pres_t = int (TRT_GUEST_ABI *)(void*, u32, u32);
      using rb_t = int (TRT_GUEST_ABI *)(void*, u32, u32, u32, u32, u32);

      auto reset_test_settings = [&]() {
        g_test_tfx_upscale = 0;
        g_test_tfx_mode = 0;
        g_test_tfx_w = 1280;
        g_test_tfx_h = 720;
        g_test_tfx_sharp = 80;
        g_test_tfx_dis_depth = 0;
        g_test_tfx_dis_hud = 0;
        g_test_tfx_dis_cam = 0;
        g_test_tfx_fg_mode = 0;
        g_test_tfx_profile_fg = 0;
        g_test_tfx_profile_depth = TRT_TFX_FG_DEPTH_FLOW_ONLY;
        g_test_tfx_profile_reason = "";
        g_test_frame_cap = 0;
        g_test_vsync = 1;
      };

      trt_game_needs cup_needs{}, cel_needs{}, ror_needs{};
      CHECK(trt_game_needs_lookup("Cuphead", nullptr, &cup_needs) && cup_needs.found &&
                cup_needs.tfx_fg_enabled,
            "tfx_p3: Cuphead profile resolved for 30->60 pacing test");
      CHECK(trt_game_needs_lookup("Celeste", nullptr, &cel_needs) && cel_needs.found &&
                !cel_needs.tfx_fg_enabled,
            "tfx_p3: Celeste profile resolved as opted-out");
      CHECK(trt_game_needs_lookup("Risk of Rain 2", nullptr, &ror_needs) && ror_needs.found &&
                ror_needs.tfx_fg_enabled && strcmp(ror_needs.tfx_fg_depth, "depth") == 0,
            "tfx_p3: Risk of Rain 2 profile resolved as depth-assisted FG");

      // 3a. Pacing jitter test: policy deterministic check + live 30->60 bridge Present loop (<2ms).
      {
        trt_tfx_pacer_state det_pacer{};
        trt_tfx_pacer_reset(&det_pacer);
        i64 t_ns = 1'000'000'000LL;
        for (int f = 0; f < 60; ++f) {
          trt_tfx_pacer_observe_guest_entry(&det_pacer, t_ns);
          const trt_tfx_pacer_plan pl = trt_tfx_pacer_plan_frame(
              &det_pacer, t_ns, 30, 2u, true, true, f > 0);
          if (f > 0 && pl.gen_target_ns > 0) {
            trt_tfx_pacer_record_display(&det_pacer, pl.gen_target_ns);
          }
          trt_tfx_pacer_record_display(&det_pacer, pl.real_target_ns);
          t_ns = pl.real_target_ns + 4'000'000LL;  // 4ms simulated guest render time
        }
        const double det_avg_ms =
            det_pacer.display_samples
                ? det_pacer.sum_jitter_ms / static_cast<double>(det_pacer.display_samples)
                : 999.0;
        printf("  [p3 pacer deterministic 60f] samples=%llu avg_jitter_ms=%.4f max_jitter_ms=%.4f\n",
               (unsigned long long)det_pacer.display_samples, det_avg_ms, det_pacer.max_jitter_ms);
        CHECK(det_pacer.display_samples == 118 && det_pacer.max_jitter_ms < 0.001 && det_avg_ms < 0.001,
              "tfx_p3 (a): deterministic 30->60 pacer hits 16.667ms half-period cadence (<0.001ms)");

        // Live simulated present loop through bridge Present(2, 0).
        reset_test_settings();
        g_test_tfx_fg_mode = 1;  // auto
        g_test_tfx_profile_fg = cup_needs.tfx_fg_enabled ? 1 : 0;
        g_test_tfx_profile_depth = trt_tfx_fg_depth_mode_from_string(cup_needs.tfx_fg_depth);
        g_test_tfx_profile_reason = cup_needs.tfx_fg_reason;
        g_test_frame_cap = 30;
        g_test_vsync = 1;

        static unsigned s_wait_slot_calls = 0;
        s_wait_slot_calls = 0;
        hooks.width = 2560;
        hooks.height = 1440;
        hooks.upscale_d3d11_present = &mock_upscale_present;
        hooks.prepare_d3d11_present = &prepare_present;
        hooks.wait_tfx_present_slot = +[](u32) TRT_GUEST_ABI -> int {
          ++s_wait_slot_calls;
          return 0;
        };
        trt_gpu_set_hooks(&hooks);
        trt_gpu_set_tfx_config(nullptr);
        trt_gpu_reset_render_stats();
        g_tfx_upscale_calls = 0;
        g_tfx_upscale_result = 0;
        g_prepare_presents = 0;
        g_presented = 0;

        CHECK(((rb_t)tvt[13])(tfx_sc, 2, 2560, 1440, 87, 0) == 0,
              "tfx_p3 (a): ResizeBuffers configures 1280x720 internal for Cuphead auto FG");
        constexpr int kPaceFrames = 18;
        for (int f = 0; f < kPaceFrames; ++f) {
          if (f > 0) std::this_thread::sleep_for(std::chrono::milliseconds(4));
          CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_p3 (a): paced Present succeeds");
        }
        trt_tfx_stats st_pace{};
        trt_gpu_get_tfx_stats(&st_pace);
        printf("  [p3 pacing loop 30->60] samples=%llu real=%llu gen=%llu wait_calls=%u avg_jitter_ms=%.4f max_jitter_ms=%.4f\n",
               (unsigned long long)st_pace.pacing_samples,
               (unsigned long long)st_pace.fg_real_frames,
               (unsigned long long)st_pace.fg_generated_frames,
               s_wait_slot_calls,
               st_pace.pacing_jitter_avg_ms,
               st_pace.pacing_jitter_max_ms);
        CHECK(st_pace.frame_gen_enabled == 1 &&
                  st_pace.fg_real_frames == kPaceFrames &&
                  st_pace.fg_generated_frames == kPaceFrames - 1 &&
                  g_presented == kPaceFrames * 2 - 1 &&
                  s_wait_slot_calls == static_cast<unsigned>(kPaceFrames * 2 - 1) &&
                  st_pace.pacing_samples >= static_cast<u64>(kPaceFrames * 2 - 2) &&
                  st_pace.pacing_jitter_avg_ms < 2.0f &&
                  st_pace.pacing_jitter_max_ms < 2.0f,
              "tfx_p3 (a): simulated 30->60 present loop keeps measured jitter < 2.0ms");
        hooks.wait_tfx_present_slot = nullptr;
        trt_gpu_set_hooks(&hooks);
      }

      // 3b. Adaptive fallback test: forced headroom drop -> clean ungenerated frames, no stutter, no partial frame.
      {
        reset_test_settings();
        g_test_tfx_fg_mode = 1;  // auto
        g_test_tfx_profile_fg = ror_needs.tfx_fg_enabled ? 1 : 0;
        g_test_tfx_profile_depth = trt_tfx_fg_depth_mode_from_string(ror_needs.tfx_fg_depth);
        g_test_tfx_profile_reason = ror_needs.tfx_fg_reason;
        g_test_frame_cap = 30;
        g_test_vsync = 1;

        static std::vector<u32> s_fb_stages;
        static std::vector<u8> s_fb_real_buf;
        static std::vector<u8> s_fb_out_buf;
        s_fb_stages.clear();
        s_fb_real_buf.assign(64u * 64u * 4u, 0);
        for (size_t i = 0; i < s_fb_real_buf.size(); ++i) {
          s_fb_real_buf[i] = static_cast<u8>((i * 37u + 13u) & 0xFFu);
        }
        s_fb_out_buf.clear();

        hooks.upscale_d3d11_present = +[](const trt_tfx_present_desc* d) TRT_GUEST_ABI -> int {
          ++g_tfx_upscale_calls;
          if (d) {
            g_last_tfx_desc = *d;
            s_fb_stages.push_back(d->frame_gen_stage);
            if (d->frame_gen_stage == TRT_TFX_FG_STAGE_OFF) {
              // Ungenerated clean fallback: passes real backbuffer straight through without partial interpolation.
              s_fb_out_buf = s_fb_real_buf;
            } else if (d->frame_gen_stage == TRT_TFX_FG_STAGE_INTERPOLATE) {
              s_fb_out_buf.assign(s_fb_real_buf.size(), 0x7Fu);
            }
          }
          return 0;
        };
        trt_gpu_set_hooks(&hooks);
        trt_gpu_set_tfx_config(nullptr);
        trt_gpu_reset_render_stats();
        trt_gpu_set_tfx_adaptive_cooldown_ms(120);
        trt_gpu_set_tfx_forced_headroom(1, 12.0f);
        g_tfx_upscale_calls = 0;
        g_prepare_presents = 0;
        g_presented = 0;

        for (int f = 0; f < 4; ++f) {
          if (f > 0) std::this_thread::sleep_for(std::chrono::milliseconds(4));
          CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_p3 (b): pre-drop Present succeeds");
        }
        trt_tfx_stats st_pre{};
        trt_gpu_get_tfx_stats(&st_pre);
        CHECK(st_pre.frame_gen_enabled == 1 && st_pre.fg_adaptive_disabled == 0 &&
                  st_pre.fg_generated_frames == 3 && g_presented == 7,
              "tfx_p3 (b): FG active with 12.0ms headroom prior to drop");

        // Force critical headroom drop (2.5ms < 3.0ms threshold).
        trt_gpu_set_tfx_forced_headroom(1, 2.5f);
        const size_t stage_before_drop = s_fb_stages.size();
        const int presented_before_drop = g_presented;
        for (int f = 0; f < 5; ++f) {
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
          const int p_before = g_presented;
          CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_p3 (b): fallback Present succeeds");
          CHECK(g_presented == p_before + 1,
                "tfx_p3 (b): fallback frame emits exactly 1 real swapchain Present (no partial frame)");
        }
        bool any_fg_during_fallback = false;
        unsigned off_during_fallback = 0;
        for (size_t idx = stage_before_drop; idx < s_fb_stages.size(); ++idx) {
          if (s_fb_stages[idx] == TRT_TFX_FG_STAGE_OFF) ++off_during_fallback;
          else any_fg_during_fallback = true;
        }
        const bool fallback_bytes_clean = (s_fb_out_buf == s_fb_real_buf);
        trt_tfx_stats st_drop{};
        trt_gpu_get_tfx_stats(&st_drop);
        printf("  [p3 fallback] disabled=%u reason=%s gen_calls_frozen=%llu off_stages=%u presents_delta=%d max_jitter_ms=%.4f\n",
               st_drop.fg_adaptive_disabled, st_drop.fg_adaptive_reason,
               (unsigned long long)st_drop.fg_generated_frames,
               off_during_fallback, g_presented - presented_before_drop,
               st_drop.pacing_jitter_max_ms);
        CHECK(st_drop.fg_adaptive_disabled == 1 &&
                  st_drop.frame_gen_enabled == 0 &&
                  trt_gpu_tfx_fg_is_active() == 0 &&
                  strcmp(st_drop.fg_adaptive_reason, "headroom-low") == 0 &&
                  st_drop.fg_generated_frames == 3 &&
                  !any_fg_during_fallback &&
                  off_during_fallback == 5 &&
                  fallback_bytes_clean &&
                  log_contains("adaptive FG disabled") &&
                  st_drop.pacing_jitter_max_ms < 2.0f,
              "tfx_p3 (b): forced headroom drop cleanly disables FG to ungenerated frames (<2ms transition jitter)");

        // Restore >=9.0ms headroom (5 fallback frames at 30fps already elapsed ~167ms > 120ms cooldown)
        // and verify sustained 15-frame healthy recovery without stutter.
        trt_gpu_set_tfx_forced_headroom(1, 11.5f);
        const size_t stage_before_rec = s_fb_stages.size();
        bool saw_recovered_reason = false;
        for (int f = 0; f < 18; ++f) {
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
          CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_p3 (b): recovery Present succeeds");
          trt_tfx_stats st_step{};
          trt_gpu_get_tfx_stats(&st_step);
          if (st_step.fg_adaptive_disabled == 0 &&
              strcmp(st_step.fg_adaptive_reason, "recovered") == 0) {
            saw_recovered_reason = true;
          }
        }
        trt_tfx_stats st_rec{};
        trt_gpu_get_tfx_stats(&st_rec);
        // First recovered active frame must emit COMMIT_REAL before any INTERPOLATE.
        u32 first_active_stage = TRT_TFX_FG_STAGE_OFF;
        for (size_t idx = stage_before_rec; idx < s_fb_stages.size(); ++idx) {
          if (s_fb_stages[idx] != TRT_TFX_FG_STAGE_OFF) {
            first_active_stage = s_fb_stages[idx];
            break;
          }
        }
        printf("  [p3 recovery] disabled=%u reenable_count=%u reason=%s saw_rec=%d gen=%llu first_active_stage=%u max_jitter_ms=%.4f\n",
               st_rec.fg_adaptive_disabled, st_rec.fg_reenable_count,
               st_rec.fg_adaptive_reason, saw_recovered_reason ? 1 : 0,
               (unsigned long long)st_rec.fg_generated_frames,
               first_active_stage, st_rec.pacing_jitter_max_ms);
        CHECK(st_rec.fg_adaptive_disabled == 0 &&
                  st_rec.frame_gen_enabled == 1 &&
                  st_rec.fg_reenable_count == 1 &&
                  saw_recovered_reason &&
                  log_contains("adaptive FG re-enabled") &&
                  first_active_stage == TRT_TFX_FG_STAGE_COMMIT_REAL &&
                  st_rec.fg_generated_frames >= 5 &&
                  st_rec.pacing_jitter_max_ms < 2.0f,
              "tfx_p3 (b): sustained >=9.0ms headroom after cooldown cleanly re-enables FG without stutter");

        hooks.upscale_d3d11_present = &mock_upscale_present;
        trt_gpu_set_hooks(&hooks);
        trt_gpu_set_tfx_forced_headroom(0, 0.0f);
        trt_gpu_set_tfx_adaptive_cooldown_ms(0);
      }

      // 3c. Flap test: oscillating headroom must not toggle FG more than once per 3000ms cooldown window.
      {
        // Rapid oscillation across 6.0ms/9.0ms thresholds over 15,000ms (5 x 3000ms cooldown windows).
        trt_tfx_adaptive_state rapid{};
        trt_tfx_adaptive_reset(&rapid, TRT_TFX_ADAPTIVE_COOLDOWN_NS);
        const i64 step_ns = 33'333'333LL;
        for (int f = 0; f < 450; ++f) {
          trt_tfx_adaptive_input in{};
          in.now_ns = static_cast<i64>(f) * step_ns;
          in.guest_frame_ms = 33.333f;
          in.fg_cost_ms = 1.8f;
          in.has_headroom = true;
          // Oscillate between 2.5ms/4.5ms (low) and 11.5ms (healthy) every 2 frames.
          in.headroom_ms = ((f % 4) < 2) ? 2.5f : 11.5f;
          in.frame_rate_cap = 30;
          in.present_sync = 2u;
          trt_tfx_adaptive_update(&rapid, in);
        }
        CHECK(rapid.disable_count == 1 && rapid.reenable_count == 0 && rapid.disabled,
              "tfx_p3 (c): rapid oscillating headroom disables once and never flaps over 15000ms");

        // Hysteresis band test: 7.5ms (above 6.0ms disable, below 9.0ms re-enable) stays off past 3000ms.
        trt_tfx_adaptive_state band{};
        trt_tfx_adaptive_reset(&band, TRT_TFX_ADAPTIVE_COOLDOWN_NS);
        for (int f = 0; f < 220; ++f) {
          trt_tfx_adaptive_input in{};
          in.now_ns = static_cast<i64>(f) * step_ns;
          in.guest_frame_ms = 33.333f;
          in.fg_cost_ms = 1.8f;
          in.has_headroom = true;
          in.headroom_ms = (f < 2) ? 2.5f : 7.5f;
          in.frame_rate_cap = 30;
          in.present_sync = 2u;
          trt_tfx_adaptive_update(&band, in);
        }
        CHECK(band.disable_count == 1 && band.reenable_count == 0 && band.disabled,
              "tfx_p3 (c): +3.0ms hysteresis band holds disabled at 7.5ms headroom past 3000ms");

        // Slow-burst oscillating headroom (10 frames low, 115 frames healthy repeating over 24s):
        // verify every disable->reenable gap >= 3000ms and every disable->disable gap >= 3000ms.
        trt_tfx_adaptive_state burst{};
        trt_tfx_adaptive_reset(&burst, TRT_TFX_ADAPTIVE_COOLDOWN_NS);
        std::vector<i64> disable_times, reenable_times;
        bool prev_dis = false;
        for (int f = 0; f < 720; ++f) {
          trt_tfx_adaptive_input in{};
          in.now_ns = static_cast<i64>(f) * step_ns;
          in.guest_frame_ms = 33.333f;
          in.fg_cost_ms = 1.8f;
          in.has_headroom = true;
          in.headroom_ms = ((f % 125) < 10) ? 2.5f : 11.5f;
          in.frame_rate_cap = 30;
          in.present_sync = 2u;
          trt_tfx_adaptive_update(&burst, in);
          if (burst.disabled != prev_dis) {
            if (burst.disabled) disable_times.push_back(in.now_ns);
            else reenable_times.push_back(in.now_ns);
            prev_dis = burst.disabled;
          }
        }
        bool cooldown_respected = (!disable_times.empty() && !reenable_times.empty());
        i64 min_dis_to_reenable_ms = 999999;
        i64 min_dis_to_dis_ms = 999999;
        for (size_t k = 0; k < reenable_times.size() && k < disable_times.size(); ++k) {
          const i64 gap_ms = (reenable_times[k] - disable_times[k]) / 1'000'000LL;
          if (gap_ms < min_dis_to_reenable_ms) min_dis_to_reenable_ms = gap_ms;
          if (gap_ms < 3000) cooldown_respected = false;
        }
        for (size_t k = 1; k < disable_times.size(); ++k) {
          const i64 gap_ms = (disable_times[k] - disable_times[k - 1]) / 1'000'000LL;
          if (gap_ms < min_dis_to_dis_ms) min_dis_to_dis_ms = gap_ms;
          if (gap_ms < 3000) cooldown_respected = false;
        }
        printf("  [p3 anti-flap] rapid_dis=%u/%u burst_dis=%u burst_reen=%u min_dis_reen_ms=%lld min_dis_dis_ms=%lld\n",
               rapid.disable_count, rapid.reenable_count,
               burst.disable_count, burst.reenable_count,
               (long long)min_dis_to_reenable_ms, (long long)min_dis_to_dis_ms);
        CHECK(cooldown_respected,
              "tfx_p3 (c): oscillating headroom never toggles FG more than once per 3000ms cooldown");

        // Bridge COM Present flap test with full 3000ms cooldown.
        reset_test_settings();
        g_test_tfx_fg_mode = 1;
        g_test_tfx_profile_fg = 1;
        g_test_frame_cap = 30;
        trt_gpu_set_tfx_config(nullptr);
        trt_gpu_reset_render_stats();
        trt_gpu_set_tfx_adaptive_cooldown_ms(3000);
        for (int f = 0; f < 14; ++f) {
          trt_gpu_set_tfx_forced_headroom(1, (f % 2 == 0) ? 2.5f : 11.5f);
          CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_p3 (c): bridge flap Present succeeds");
        }
        trt_tfx_stats st_flap{};
        trt_gpu_get_tfx_stats(&st_flap);
        CHECK(st_flap.fg_disable_count == 1 && st_flap.fg_reenable_count == 0 &&
                  st_flap.fg_adaptive_disabled == 1,
              "tfx_p3 (c): bridge COM Present enforces 3000ms anti-flap cooldown");
        trt_gpu_set_tfx_forced_headroom(0, 0.0f);
      }

      // 3d. Default-off proof: opted-out game (Celeste) & global-off end-to-end identical to pre-TFX.
      {
        struct e2e_measure {
          u32 req_w = 0, req_h = 0;
          unsigned upscale_calls = 0, prepare_calls = 0, presented = 0;
          trt_tfx_stats stats{};
          double avg_present_us = 0.0;
          std::vector<u8> output_bytes;
        };
        auto run_e2e_baseline_or_optout = [&](int fg_mode, int profile_fg) -> e2e_measure {
          e2e_measure m{};
          reset_test_settings();
          g_test_tfx_fg_mode = fg_mode;
          g_test_tfx_profile_fg = profile_fg;
          g_test_tfx_upscale = 0;
          g_test_frame_cap = 0;
          g_test_vsync = 1;

          static std::vector<u8> s_guest_rgba, s_host_rgba;
          const u32 W = 256u, H = 128u;
          s_guest_rgba.resize((size_t)W * H * 4u);
          for (size_t i = 0; i < s_guest_rgba.size(); ++i) {
            s_guest_rgba[i] = static_cast<u8>((i * 53u + 17u) & 0xFFu);
          }
          s_host_rgba.assign(s_guest_rgba.size(), 0u);

          hooks.width = 1920;
          hooks.height = 1080;
          hooks.upscale_d3d11_present = &mock_upscale_present;
          hooks.prepare_d3d11_present = +[]() TRT_GUEST_ABI {
            ++g_prepare_presents;
            s_host_rgba = s_guest_rgba;
          };
          trt_gpu_set_hooks(&hooks);
          trt_gpu_set_tfx_config(nullptr);
          trt_gpu_reset_render_stats();
          g_tfx_upscale_calls = 0;
          g_prepare_presents = 0;
          g_presented = 0;

          CHECK(((rb_t)tvt[13])(tfx_sc, 2, 1920, 1080, 87, 0) == 0,
                "tfx_p3 (d): ResizeBuffers 1920x1080 succeeds");
          m.req_w = g_requested_width;
          m.req_h = g_requested_height;

          constexpr int kFrames = 20;
          const auto t0 = std::chrono::steady_clock::now();
          for (int f = 0; f < kFrames; ++f) {
            // Mutate frame pixel slightly per frame to prove every Present copies latest guest frame.
            s_guest_rgba[0] = static_cast<u8>(f & 0xFF);
            CHECK(((pres_t)tvt[8])(tfx_sc, 1, 0) == 0, "tfx_p3 (d): opt-out Present succeeds");
          }
          const auto t1 = std::chrono::steady_clock::now();
          m.avg_present_us =
              std::chrono::duration<double, std::micro>(t1 - t0).count() /
              static_cast<double>(kFrames);
          m.upscale_calls = g_tfx_upscale_calls;
          m.prepare_calls = g_prepare_presents;
          m.presented = static_cast<unsigned>(g_presented);
          trt_gpu_get_tfx_stats(&m.stats);
          m.output_bytes = s_host_rgba;
          hooks.prepare_d3d11_present = &prepare_present;
          trt_gpu_set_hooks(&hooks);
          return m;
        };

        const e2e_measure pre_tfx = run_e2e_baseline_or_optout(0, 0);
        const e2e_measure celeste_auto = run_e2e_baseline_or_optout(1, cel_needs.tfx_fg_enabled ? 1 : 0);
        const e2e_measure cuphead_default_off = run_e2e_baseline_or_optout(0, cup_needs.tfx_fg_enabled ? 1 : 0);

        size_t diff_cel_bytes = 0, diff_cup_off_bytes = 0;
        for (size_t i = 0; i < pre_tfx.output_bytes.size(); ++i) {
          if (i >= celeste_auto.output_bytes.size() ||
              celeste_auto.output_bytes[i] != pre_tfx.output_bytes[i]) ++diff_cel_bytes;
          if (i >= cuphead_default_off.output_bytes.size() ||
              cuphead_default_off.output_bytes[i] != pre_tfx.output_bytes[i]) ++diff_cup_off_bytes;
        }
        printf("  [p3 default-off proof] pre_tfx(%ux%u pres=%u upsc=%u prep=%u %.2fus/f) vs celeste_auto(%ux%u pres=%u upsc=%u prep=%u %.2fus/f diff_B=%zu) vs cuphead_off(diff_B=%zu)\n",
               pre_tfx.req_w, pre_tfx.req_h, pre_tfx.presented, pre_tfx.upscale_calls, pre_tfx.prepare_calls, pre_tfx.avg_present_us,
               celeste_auto.req_w, celeste_auto.req_h, celeste_auto.presented, celeste_auto.upscale_calls, celeste_auto.prepare_calls, celeste_auto.avg_present_us,
               diff_cel_bytes, diff_cup_off_bytes);
        CHECK(pre_tfx.req_w == 1920 && pre_tfx.req_h == 1080 &&
                  celeste_auto.req_w == pre_tfx.req_w && celeste_auto.req_h == pre_tfx.req_h &&
                  celeste_auto.upscale_calls == 0 && pre_tfx.upscale_calls == 0 &&
                  celeste_auto.prepare_calls == 20 && pre_tfx.prepare_calls == 20 &&
                  celeste_auto.presented == 20 && pre_tfx.presented == 20 &&
                  celeste_auto.stats.enabled == 0 && celeste_auto.stats.frame_gen_enabled == 0 &&
                  celeste_auto.stats.fg_generated_frames == 0 && celeste_auto.stats.pacing_samples == 0 &&
                  cuphead_default_off.upscale_calls == 0 && cuphead_default_off.presented == 20 &&
                  !pre_tfx.output_bytes.empty() &&
                  diff_cel_bytes == 0 && diff_cup_off_bytes == 0,
              "tfx_p3 (d): opted-out game (Celeste) & default-off match pre-TFX path, timing & bytes identically");
      }

      // ---- Phase 4: Polish & Measurement-Backed Tuning Checks ---------------
      printf("\nTFX Phase 4 (tuning: VSync grid drift, 60fps probe, tightened BAR thresholds, GPU headroom reporting):\n");
      {
        // 4a. Pacer late-midpoint grid alignment: 18.0ms (+1.33ms past half_ns) spikes keep
        //     jitter < 2.0ms and produce 0.000ms cumulative VSync grid drift (vs +6.67ms unaligned).
        trt_tfx_pacer_state grid_pacer{};
        trt_tfx_pacer_reset(&grid_pacer);
        i64 t_ns = 1'000'000'000LL;
        const i64 t0_ns = t_ns;
        for (int f = 0; f < 10; ++f) {
          trt_tfx_pacer_observe_guest_entry(&grid_pacer, t_ns);
          const trt_tfx_pacer_plan pl = trt_tfx_pacer_plan_frame(
              &grid_pacer, t_ns, 30, 2u, true, true, f > 0);
          if (f > 0 && pl.gen_target_ns > 0) {
            trt_tfx_pacer_record_display(&grid_pacer, pl.gen_target_ns);
          }
          trt_tfx_pacer_record_display(&grid_pacer, pl.real_target_ns);
          // Inject 18.0ms (+1.333ms past 16.667ms half_ns) spikes on odd frames, 8ms on even.
          const i64 render_ns = (f % 2 == 0) ? 18'000'000LL : 8'000'000LL;
          t_ns = pl.real_target_ns + render_ns;
        }
        const i64 expected_end_ns = t0_ns + 9LL * TRT_TFX_PACER_30FPS_NS;
        const double grid_drift_ms =
            fabs(static_cast<double>(grid_pacer.anchor_ns - expected_end_ns)) / 1e6;
        printf("  [p4 pacer grid alignment] samples=%llu max_jitter_ms=%.4f cumulative_grid_drift_ms=%.4f\n",
               (unsigned long long)grid_pacer.display_samples, grid_pacer.max_jitter_ms, grid_drift_ms);
        CHECK(grid_pacer.max_jitter_ms < 2.0 && grid_drift_ms < 0.001,
              "tfx_p4 (a): <=1.8ms midpoint overshoots hold <2ms jitter with 0.000ms cumulative VSync grid drift");

        // 4b. Uncapped 60fps-native probe: cap=0, sync=1 at 16.67ms must NOT throttle to 30fps,
        //     must generate 0 bogus frames, and must disable via already-60fps at frame 3;
        //     whereas internally 30fps-locked (33.33ms) cap=0, sync=1 engages 30->60 FG cleanly.
        trt_tfx_pacer_state p60{};
        trt_tfx_pacer_reset(&p60);
        trt_tfx_adaptive_state a60{};
        trt_tfx_adaptive_reset(&a60, TRT_TFX_ADAPTIVE_COOLDOWN_NS);
        i64 now60 = 1'000'000'000LL;
        int gen60 = 0;
        for (int f = 0; f < 6; ++f) {
          const i64 prev_e = p60.last_guest_entry_ns;
          trt_tfx_pacer_observe_guest_entry(&p60, now60);
          const float dt_ms = (prev_e > 0) ? static_cast<float>(now60 - prev_e) / 1e6f : 0.0f;
          trt_tfx_adaptive_input ad{};
          ad.now_ns = now60;
          ad.guest_frame_ms = dt_ms;
          ad.frame_rate_cap = 0;
          ad.present_sync = 1u;
          const bool ok = trt_tfx_adaptive_update(&a60, ad);
          const trt_tfx_pacer_plan pl =
              trt_tfx_pacer_plan_frame(&p60, now60, 0, 1u, true, ok, f > 0);
          if (ok && f > 0 && pl.active) ++gen60;
          now60 += TRT_TFX_PACER_60FPS_NS;
        }
        trt_tfx_pacer_state p30{};
        trt_tfx_pacer_reset(&p30);
        trt_tfx_adaptive_state a30{};
        trt_tfx_adaptive_reset(&a30, TRT_TFX_ADAPTIVE_COOLDOWN_NS);
        i64 now30 = 1'000'000'000LL;
        int gen30 = 0;
        for (int f = 0; f < 4; ++f) {
          const i64 prev_e = p30.last_guest_entry_ns;
          trt_tfx_pacer_observe_guest_entry(&p30, now30);
          const float dt_ms = (prev_e > 0) ? static_cast<float>(now30 - prev_e) / 1e6f : 0.0f;
          trt_tfx_adaptive_input ad{};
          ad.now_ns = now30;
          ad.guest_frame_ms = dt_ms;
          ad.frame_rate_cap = 0;
          ad.present_sync = 1u;
          const bool ok = trt_tfx_adaptive_update(&a30, ad);
          const trt_tfx_pacer_plan pl =
              trt_tfx_pacer_plan_frame(&p30, now30, 0, 1u, true, ok, f > 0);
          if (ok && f > 0 && pl.active) ++gen30;
          now30 += TRT_TFX_PACER_30FPS_NS;
        }
        printf("  [p4 60fps-vs-internal30 probe] native60_disabled=%d(%s,gen=%d) internal30_disabled=%d(gen=%d)\n",
               a60.disabled ? 1 : 0, a60.reason, gen60, a30.disabled ? 1 : 0, gen30);
        CHECK(a60.disabled && strcmp(a60.reason, "already-60fps") == 0 && gen60 == 0 &&
                  !a30.disabled && gen30 == 3,
              "tfx_p4 (b): cap=0/sync=1 never throttles 60fps games to 30fps while engaging internally 30fps-locked games");

        // 4c. Tightened BAR thresholds: fg+fsr1 > 4.0ms (4.3ms) disables ("fg-overbudget") and
        //     holds hysteresis at 3.7ms until <= 3.2ms; guest overrun > 35.5ms (36.5ms) disables ("frame-overrun").
        trt_tfx_adaptive_state fg_bar{};
        trt_tfx_adaptive_reset(&fg_bar, TRT_TFX_ADAPTIVE_COOLDOWN_NS);
        for (int f = 0; f < 3; ++f) {
          trt_tfx_adaptive_input in{};
          in.now_ns = static_cast<i64>(f) * TRT_TFX_PACER_30FPS_NS;
          in.guest_frame_ms = 33.333f;
          in.fg_cost_ms = 4.3f;
          in.has_headroom = true;
          in.headroom_ms = 10.0f;
          in.frame_rate_cap = 30;
          in.present_sync = 2u;
          trt_tfx_adaptive_update(&fg_bar, in);
        }
        const bool fg_dis_43 = fg_bar.disabled && strcmp(fg_bar.reason, "fg-overbudget") == 0;
        const char* fg_trip_reason = fg_bar.reason ? fg_bar.reason : "";
        bool saw_fg_rec = false;
        for (int f = 0; f < 130; ++f) {
          trt_tfx_adaptive_input in{};
          in.now_ns = 3'500'000'000LL + static_cast<i64>(f) * TRT_TFX_PACER_30FPS_NS;
          in.guest_frame_ms = 33.333f;
          in.fg_cost_ms = (f < 105) ? 3.7f : 3.0f;  // 3.7ms held out by <=3.2ms hysteresis; 3.0ms recovers
          in.has_headroom = true;
          in.headroom_ms = 12.0f;
          in.frame_rate_cap = 30;
          in.present_sync = 2u;
          trt_tfx_adaptive_update(&fg_bar, in);
          if (!fg_bar.disabled && fg_bar.reenable_count >= 1u &&
              strcmp(fg_bar.reason, "recovered") == 0) {
            saw_fg_rec = true;
          }
          if (f == 104) {
            CHECK(fg_bar.disabled, "tfx_p4 (c): 3.7ms FG+FSR1 stays held disabled by <=3.2ms hysteresis");
          }
        }
        trt_tfx_adaptive_state ov_bar{};
        trt_tfx_adaptive_reset(&ov_bar, TRT_TFX_ADAPTIVE_COOLDOWN_NS);
        for (int f = 0; f < 3; ++f) {
          trt_tfx_adaptive_input in{};
          in.now_ns = static_cast<i64>(f) * TRT_TFX_PACER_30FPS_NS;
          in.guest_frame_ms = 36.5f;  // > 35.5ms bar (was unchecked below 38.5ms)
          in.fg_cost_ms = 2.5f;
          in.frame_rate_cap = 30;
          in.present_sync = 2u;
          trt_tfx_adaptive_update(&ov_bar, in);
        }
        printf("  [p4 tightened BAR] fg4.3_dis=%d(%s) fg3.0_rec=%d(%s,saw=%d) ov36.5_dis=%d(%s)\n",
               fg_dis_43 ? 1 : 0, fg_trip_reason, !fg_bar.disabled ? 1 : 0, fg_bar.reason,
               saw_fg_rec ? 1 : 0, ov_bar.disabled ? 1 : 0, ov_bar.reason);
        CHECK(fg_dis_43 && saw_fg_rec && !fg_bar.disabled &&
                  (strcmp(fg_bar.reason, "recovered") == 0 || strcmp(fg_bar.reason, "ok") == 0) &&
                  ov_bar.disabled && strcmp(ov_bar.reason, "frame-overrun") == 0,
              "tfx_p4 (c): enforces <=4.0ms FG+FSR1 (3.2ms hysteresis) and >35.5ms 30fps overrun");

        // 4d. Real non-forced GPU timing path (trt_gpu_report_tfx_timing): guest_gpu_ms=28.5ms
        //     on 33.33ms budget -> headroom=4.83ms < 6.0ms -> headroom-low fallback -> 18.0ms recovery.
        reset_test_settings();
        g_test_tfx_fg_mode = 1;  // auto
        g_test_tfx_profile_fg = 1;
        g_test_frame_cap = 30;
        g_test_vsync = 1;
        hooks.upscale_d3d11_present = &mock_upscale_present;
        hooks.prepare_d3d11_present = &prepare_present;
        trt_gpu_set_hooks(&hooks);
        trt_gpu_set_tfx_config(nullptr);
        trt_gpu_reset_render_stats();
        trt_gpu_set_tfx_forced_headroom(0, 0.0f);
        constexpr u32 recovery_cooldown_ms = 120;
        trt_gpu_set_tfx_adaptive_cooldown_ms(recovery_cooldown_ms);
        trt_gpu_report_tfx_timing(2.5f, 18.0f);  // 33.33 - 18.0 = 15.33ms headroom
        for (int f = 0; f < 3; ++f) {
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
          CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_p4 (d): reported GPU healthy Present succeeds");
        }
        trt_tfx_stats st_gpu_ok{};
        trt_gpu_get_tfx_stats(&st_gpu_ok);
        trt_gpu_report_tfx_timing(2.5f, 28.5f);  // 33.33 - 28.5 = 4.83ms < 6.0ms (sustained 2 frames)
        for (int f = 0; f < 3; ++f) {
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
          CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_p4 (d): reported GPU spike Present succeeds");
        }
        trt_tfx_stats st_gpu_drop{};
        trt_gpu_get_tfx_stats(&st_gpu_drop);
        trt_gpu_report_tfx_timing(2.5f, 18.0f);  // 15.33ms >= 9.0ms after cooldown
        trt_tfx_stats st_gpu_rec{};
        // Recovery counts healthy presents only after the cooldown. Budget for
        // the whole streak at the longest frame duration the governor accepts.
        const auto recovery_budget = std::chrono::duration<double, std::milli>(
            recovery_cooldown_ms + (TRT_TFX_ADAPTIVE_REENABLE_STREAK + 2) * TRT_TFX_ADAPTIVE_OVERRUN_MS);
        const auto recovery_deadline = std::chrono::steady_clock::now() + recovery_budget;
        do {
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
          CHECK(((pres_t)tvt[8])(tfx_sc, 2, 0) == 0, "tfx_p4 (d): reported GPU recovery Present succeeds");
          trt_gpu_get_tfx_stats(&st_gpu_rec);
        } while (st_gpu_rec.fg_adaptive_disabled && std::chrono::steady_clock::now() < recovery_deadline);
        printf("  [p4 real guest_gpu_ms] ok_hr=%.2f drop_dis=%u(%s,hr=%.2f) rec_dis=%u(hr=%.2f)\n",
               st_gpu_ok.last_headroom_ms, st_gpu_drop.fg_adaptive_disabled,
               st_gpu_drop.fg_adaptive_reason, st_gpu_drop.last_headroom_ms,
               st_gpu_rec.fg_adaptive_disabled, st_gpu_rec.last_headroom_ms);
        CHECK(st_gpu_ok.fg_adaptive_disabled == 0 && st_gpu_ok.last_headroom_ms > 14.0f &&
                  st_gpu_drop.fg_adaptive_disabled == 1 &&
                  strcmp(st_gpu_drop.fg_adaptive_reason, "headroom-low") == 0 &&
                  st_gpu_drop.last_headroom_ms < 6.0f &&
                  st_gpu_rec.fg_adaptive_disabled == 0 &&
                  st_gpu_rec.last_headroom_ms > 14.0f,
              "tfx_p4 (d): non-forced trt_gpu_report_tfx_timing drives headroom-low disable & recovery");
        trt_gpu_set_tfx_adaptive_cooldown_ms(0);
      }

      reset_test_settings();
    }

    trt_gpu_set_tfx_config(nullptr);
    g_tfx_upscale_result = 0;
    hooks.width = 1280;
    hooks.height = 720;
    hooks.configure_d3d11_swapchain = nullptr;
    hooks.get_d3d11_backbuffer = nullptr;
    hooks.prepare_d3d11_present = nullptr;
    hooks.upscale_d3d11_present = nullptr;
    trt_gpu_set_hooks(&hooks);
  }

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
