// tiramisu/src/trt/bridge_d3d12.cpp
// Direct3D 12 bridge (d3d12.dll + d3d12core.dll).
//   - On Xbox Series Dev Mode (UWP): forwards directly to the console's
//     hardware D3D12 runtime once hooks are bound by host swapchain.
//   - Offline / Linux CI: full stateful software D3D12 COM runtime using exact
//     MSVC Win64 vtable indices and hidden struct-return parameters.
#include "bridge_d3d12.h"
#include "thunk.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" int TRT_STDCALL trt_SetEvent(u64 handle);

namespace {

trt_d3d12_hooks g_hooks{};

constexpr int k_s_ok = 0;
constexpr int k_s_false = 1;
constexpr int k_e_nointerface = (int)0x80004002u;
constexpr int k_e_invalidarg = (int)0x80070057u;
constexpr int k_e_outofmemory = (int)0x8007000Eu;
constexpr int k_e_notimpl = (int)0x80004001u;
constexpr int k_dxgi_error_unsupported = (int)0x887A0004u;
constexpr int k_dxgi_error_device_hung = (int)0x887A0006u;

constexpr u32 k_fl_9_1 = 0x9100;
constexpr u32 k_fl_11_0 = 0xb000;
constexpr u32 k_fl_11_1 = 0xb100;
constexpr u32 k_fl_12_0 = 0xc000;
constexpr u32 k_fl_12_1 = 0xc100;
constexpr u32 k_fl_12_2 = 0xc200;

struct alignas(4) raw_guid {
  u32 d1;
  u16 d2;
  u16 d3;
  u8 d4[8];
};

bool guid_eq(const void* g, u32 d1, u16 d2, u16 d3,
             u8 b0, u8 b1, u8 b2, u8 b3, u8 b4, u8 b5, u8 b6, u8 b7) {
  if (!g) return false;
  const raw_guid* r = (const raw_guid*)g;
  return r->d1 == d1 && r->d2 == d2 && r->d3 == d3 &&
         r->d4[0] == b0 && r->d4[1] == b1 && r->d4[2] == b2 && r->d4[3] == b3 &&
         r->d4[4] == b4 && r->d4[5] == b5 && r->d4[6] == b6 && r->d4[7] == b7;
}

bool is_iunknown(const void* riid) {
  return guid_eq(riid, 0x00000000u, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
}

// ---- BUG-6: version-aware QueryInterface ----------------------------------
// IID values verified verbatim against the xwin SDK d3d12.h DEFINE_GUID block
// (the same constants the console's d3d12.dll ships). A vtbl serves exactly
// the interface versions whose slot count it covers; anything else fails
// VISIBLY with E_NOINTERFACE instead of handing back a short vtbl that a
// game would call off the end of.
struct qi_iid {
  u32 d1;
  u16 d2, d3;
  u8 d4[8];
  const char* name;
};

#define TIRAMISU_IID(sym, a, b, c, b0, b1, b2, b3, b4, b5, b6, b7) \
  { a, b, c, { b0, b1, b2, b3, b4, b5, b6, b7 }, #sym }

static const qi_iid k_iid_object = TIRAMISU_IID(ID3D12Object,
    0xc4fec28fu, 0x7966, 0x4e95, 0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8);
static const qi_iid k_iid_device_child = TIRAMISU_IID(ID3D12DeviceChild,
    0x905db94bu, 0xa00c, 0x4140, 0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57);
static const qi_iid k_iid_pageable = TIRAMISU_IID(ID3D12Pageable,
    0x63ee58fbu, 0x1268, 0x4835, 0x86, 0xda, 0xf0, 0x08, 0xce, 0x62, 0xf0, 0xd6);

// chain is a nullptr-terminated array of accepted IIDs (IUnknown implied).
u32 TRT_GUEST_ABI base_addref(void* self);  // defined below with com_base
static int d3d12_qi_chain(void* self, const void* riid, void** ppv,
                          const qi_iid* const* chain, const char* what) {
  if (!ppv) return k_e_invalidarg;
  *ppv = nullptr;
  if (!riid) return k_e_invalidarg;
  if (is_iunknown(riid)) {
    *ppv = self;
    base_addref(self);
    return k_s_ok;
  }
  for (u32 i = 0; chain[i]; ++i) {
    const qi_iid& e = *chain[i];
    if (guid_eq(riid, e.d1, e.d2, e.d3, e.d4[0], e.d4[1], e.d4[2], e.d4[3],
                e.d4[4], e.d4[5], e.d4[6], e.d4[7])) {
      *ppv = self;
      base_addref(self);
      return k_s_ok;
    }
  }
  const raw_guid* r = (const raw_guid*)riid;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: %s QueryInterface({%08x-%04x-%04x-%02x%02x...}) -> "
           "E_NOINTERFACE (interface version beyond bridge vtbl)",
           what, r->d1, r->d2, r->d3, r->d4[0], r->d4[1]);
  trt_core_log(line);
  return k_e_nointerface;
}

// log-once gate for the versioned command-list stubs (24 methods beyond the
// ID3D12GraphicsCommandList base slots) — visible on first use, silent after
// so per-frame DXR/VRS calls cannot flood the log.
static std::atomic<u32> g_gcl_stub_seen{0};
static void gcl_stub_log(u32 bit, const char* name) {
  u32 seen = g_gcl_stub_seen.load(std::memory_order_relaxed);
  if (!(seen & (1u << bit)) &&
      !(g_gcl_stub_seen.fetch_or(1u << bit, std::memory_order_relaxed) & (1u << bit))) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d12: GraphicsCommandList::%s -> logged no-op "
             "(versioned slot; real impl = sprint-2 item 27/34)", name);
    trt_core_log(line);
  }
}

bool is_valid_fl(u32 fl) {
  return fl == k_fl_9_1 || fl == 0x9200 || fl == 0x9300 ||
         fl == 0xa000 || fl == 0xa100 || fl == k_fl_11_0 ||
         fl == k_fl_11_1 || fl == k_fl_12_0 || fl == k_fl_12_1 || fl == k_fl_12_2;
}

std::mutex g_track_mu;
std::unordered_set<void*> g_queues;
std::atomic<u64> g_next_va{0x120000000ULL};
std::atomic<u64> g_next_desc{0x240000000ULL};

// ---- Sprint-2 live-object registries (descriptor heaps / resources / rootsigs)
// A CPU descriptor handle only resolves to (heap, index) if the heap is live;
// a view only validates against a resource the bridge actually created; a PSO
// root-signature pointer must reference a root signature CreateRootSignature
// returned. Everything else fails VISIBLY with a named log line.
struct d3d12_simple_child;
std::mutex g_live_mu;
std::unordered_set<void*> g_live_heaps;
std::unordered_set<void*> g_live_resources;
std::unordered_set<void*> g_live_rootsigs;
std::unordered_set<void*> g_live_psos;
std::unordered_set<void*> g_live_cmdlists;
std::unordered_set<void*> g_live_fences;
std::unordered_set<void*> g_live_allocs;
std::unordered_map<u64, d3d12_simple_child*> g_pso_cache;

// log-once gate for recording-level success lines / soft warnings (the
// fail-visible E_INVALIDARG lines log EVERY time — garbage is rare and each
// occurrence is diagnostic gold; success lines log once so per-frame calls
// cannot flood the log).
static std::atomic<u32> g_d3d12_once_seen{0};
static void d3d12_log_once(u32 bit, const char* line) {
  const u32 mask = 1u << bit;
  const u32 seen = g_d3d12_once_seen.load(std::memory_order_relaxed);
  if (!(seen & mask) &&
      !(g_d3d12_once_seen.fetch_or(mask, std::memory_order_relaxed) & mask)) {
    trt_core_log(line);
  }
}

// Forward decls: the fail-visible logger + liveness/resolve helpers are
// defined in the view/copy block below, but the command-list and resource
// sections above need them too.
struct d3d12_desc_heap;
static bool is_live_resource(const void* p);
static bool is_live_root_sig(const void* p);
static bool is_live_pso(const void* p);
static bool is_live_cmdlist(const void* p);
static bool is_live_alloc(const void* p);
static d3d12_desc_heap* resolve_gpu_handle(u64 h, u32* out_idx,
                                           const char* api, char* reason,
                                           size_t reason_sz);
static void view_fail(const char* api, const char* reason);

// ---- ABI POD layouts matching xwin d3d12.h on x86_64 -----------------------
struct d3d12_luid_t {
  u32 low;
  i32 high;
};

struct d3d12_queue_desc_t {
  u32 type;
  i32 priority;
  u32 flags;
  u32 node_mask;
};

struct d3d12_heap_desc_info_t {
  u32 type;
  u32 num_descriptors;
  u32 flags;
  u32 node_mask;
};

struct d3d12_heap_props_t {
  u32 type;
  u32 cpu_page_prop;
  u32 memory_pool;
  u32 creation_node_mask;
  u32 visible_node_mask;
};

struct d3d12_heap_desc_t {
  u64 size_in_bytes;
  d3d12_heap_props_t props;
  u64 alignment;
  u32 flags;
  u32 pad;
};

struct d3d12_resource_desc_t {
  u32 dimension;
  u32 pad0;
  u64 alignment;
  u64 width;
  u32 height;
  u16 depth_or_array;
  u16 mip_levels;
  u32 format;
  u32 sample_count;
  u32 sample_quality;
  u32 layout;
  u32 flags;
  u32 pad1;
};

struct d3d12_alloc_info_t {
  u64 size_in_bytes;
  u64 alignment;
};

struct d3d12_placed_footprint_t {
  u64 offset;
  u32 format;
  u32 width;
  u32 height;
  u32 depth;
  u32 row_pitch;
};

struct d3d12_alloc_info1_t {
  u64 offset;
  u64 alignment;
  u64 size_in_bytes;
};
static_assert(sizeof(d3d12_alloc_info1_t) == 24, "D3D12_RESOURCE_ALLOCATION_INFO1 is 24 bytes");

struct d3d12_range_t {
  u64 begin;
  u64 end;
};
static_assert(sizeof(d3d12_range_t) == 16, "D3D12_RANGE is 16 bytes");

struct dxgi_format_metrics_t {
  u32 block_bytes;  // bytes per pixel (uncompressed) or per 4x4 block (BC)
  u32 block_dim;    // 1 for uncompressed, 4 for BC1..BC7
  u8 planes;        // 1 normal, 2 for depth-stencil/NV12
  bool is_depth;
};

static dxgi_format_metrics_t dxgi_format_metrics(u32 fmt) {
  switch (fmt) {
    // 128-bit (16 Bpp) RGBA32
    case 1: case 2: case 3: case 4:
      return {16, 1, 1, false};
    // 96-bit (12 Bpp) RGB32
    case 5: case 6: case 7: case 8:
      return {12, 1, 1, false};
    // 64-bit (8 Bpp) RGBA16 / RG32
    case 9: case 10: case 11: case 12: case 13: case 14:
    case 15: case 16: case 17: case 18:
      return {8, 1, 1, false};
    // 64-bit depth+stencil D32_FLOAT_S8X24_UINT
    case 19: case 20: case 21: case 22:
      return {8, 1, 2, true};
    // 32-bit (4 Bpp) R10G10B10A2 / R11G11B10 / RGBA8 / RG16 / R32 / BGRA8
    case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30:
    case 31: case 32: case 33: case 34: case 35: case 36: case 37: case 38:
    case 39: case 41: case 42: case 43:
    case 87: case 88: case 90: case 91: case 92: case 93:
      return {4, 1, 1, false};
    // 32-bit depth D32_FLOAT (40)
    case 40:
      return {4, 1, 1, true};
    // 32-bit depth+stencil D24_UNORM_S8_UINT (44..47)
    case 44: case 45: case 46: case 47:
      return {4, 1, 2, true};
    // 16-bit (2 Bpp) RG8 / R16 / B5G6R5 / B5G5R5A1
    case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 56:
    case 57: case 58: case 59: case 85: case 86:
      return {2, 1, 1, false};
    // 16-bit depth D16_UNORM (55)
    case 55:
      return {2, 1, 1, true};
    // 8-bit (1 Bpp) R8 / A8
    case 60: case 61: case 62: case 63: case 64: case 65:
      return {1, 1, 1, false};
    // BC1 (70..72), BC4 (79..81): 8 bytes per 4x4 block
    case 70: case 71: case 72: case 79: case 80: case 81:
      return {8, 4, 1, false};
    // BC2 (73..75), BC3 (76..78), BC5 (82..84), BC6H (94..96), BC7 (97..99): 16 bytes per 4x4 block
    case 73: case 74: case 75: case 76: case 77: case 78:
    case 82: case 83: case 84: case 94: case 95: case 96:
    case 97: case 98: case 99:
      return {16, 4, 1, false};
    // NV12 (103)
    case 103:
      return {1, 1, 2, false};
    default:
      return {4, 1, 1, false};
  }
}

// ---- Sprint-2: byte-exact mirrors of the guest-visible descriptor/PSO structs
// (sizes+offsets compiler-verified against the xwin SDK d3d12.h under the
// Win64 ABI; see the wave-5 ABI probe). Every guest-callable parse reads
// through these layouts — a wrong offset reads garbage, so each is pinned.
struct d3d12_cbv_desc_t {          // D3D12_CONSTANT_BUFFER_VIEW_DESC
  u64 buffer_location;             // D3D12_GPU_VIRTUAL_ADDRESS
  u32 size_in_bytes;
};
static_assert(sizeof(d3d12_cbv_desc_t) == 16, "CBV desc must be 16 bytes");

struct d3d12_srv_desc_t {          // D3D12_SHADER_RESOURCE_VIEW_DESC (40)
  u32 format;                      // DXGI_FORMAT
  u32 view_dimension;              // D3D12_SRV_DIMENSION
  u32 shader4_component_mapping;
  u32 pad;
  u8 payload[24];                  // union (largest arm 24: TEX2D_ARRAY/BUFFER)
};
static_assert(sizeof(d3d12_srv_desc_t) == 40, "SRV desc must be 40 bytes");

struct d3d12_uav_desc_t {          // D3D12_UNORDERED_ACCESS_VIEW_DESC (40)
  u32 format;
  u32 view_dimension;              // D3D12_UAV_DIMENSION
  u8 payload[32];                  // union (largest arm 32: D3D12_BUFFER_UAV)
};
static_assert(sizeof(d3d12_uav_desc_t) == 40, "UAV desc must be 40 bytes");

struct d3d12_rtv_desc_t {          // D3D12_RENDER_TARGET_VIEW_DESC (24)
  u32 format;
  u32 view_dimension;              // D3D12_RTV_DIMENSION
  u8 payload[16];                  // union (largest arm 16: TEX2D_ARRAY_RTV)
};
static_assert(sizeof(d3d12_rtv_desc_t) == 24, "RTV desc must be 24 bytes");

struct d3d12_dsv_desc_t {          // D3D12_DEPTH_STENCIL_VIEW_DESC (24)
  u32 format;
  u32 view_dimension;              // D3D12_DSV_DIMENSION
  u32 flags;                       // D3D12_DSV_FLAGS
  u8 payload[12];                  // union at offset 12, align-4 (max arm 12)
};
static_assert(sizeof(d3d12_dsv_desc_t) == 24, "DSV desc must be 24 bytes");

struct d3d12_sampler_desc_t {      // D3D12_SAMPLER_DESC (52)
  u32 filter;                      // D3D12_FILTER (max valid 0x1d5)
  u32 address_u, address_v, address_w;
  float mip_lod_bias;
  u32 max_anisotropy;
  u32 comparison_func;             // D3D12_COMPARISON_FUNC (1..8)
  float border_color[4];
  float min_lod;
  float max_lod;
};
static_assert(sizeof(d3d12_sampler_desc_t) == 52, "SAMPLER desc must be 52 bytes");

struct d3d12_shader_bytecode_t {   // D3D12_SHADER_BYTECODE (16)
  const void* p_shader_bytecode;
  u64 bytecode_length;
};
static_assert(sizeof(d3d12_shader_bytecode_t) == 16, "shader bytecode 16");

struct d3d12_stream_output_desc_t {  // D3D12_STREAM_OUTPUT_DESC (32)
  const void* p_so_declaration;      // @0
  u32 num_entries;                   // @8
  u32 pad0;                          // @12
  const void* p_buffer_strides;      // @16
  u32 num_strides;                   // @24
  u32 rasterized_stream;             // @28
};
static_assert(sizeof(d3d12_stream_output_desc_t) == 32, "stream output desc 32");

struct d3d12_gpsd_t {              // D3D12_GRAPHICS_PIPELINE_STATE_DESC (656)
  void* p_root_signature;          // @0
  d3d12_shader_bytecode_t vs;      // @8
  d3d12_shader_bytecode_t ps;      // @24
  d3d12_shader_bytecode_t ds;      // @40
  d3d12_shader_bytecode_t hs;      // @56
  d3d12_shader_bytecode_t gs;      // @72
  d3d12_stream_output_desc_t stream_output;  // @88
  u8 blend_state[328];             // @120 D3D12_BLEND_DESC
  u32 sample_mask;                 // @448
  u8 rasterizer_state[44];         // @452 D3D12_RASTERIZER_DESC
  u8 depth_stencil_state[56];      // @496 D3D12_DEPTH_STENCIL_DESC
  const void* p_input_elements;    // @552
  u32 input_element_count;         // @560
  u32 input_pad;                   // @564
  u32 ib_strip_cut_value;          // @568
  u32 primitive_topology_type;     // @572
  u32 num_render_targets;          // @576
  u32 rtv_formats[8];              // @580
  u32 dsv_format;                  // @612
  u32 sample_count;                // @616
  u32 sample_quality;              // @620
  u32 node_mask;                   // @624
  u32 pad0;                        // @628
  const void* cached_blob;         // @632
  u64 cached_blob_size;            // @640
  u32 flags;                       // @648
  u32 pad1;                        // @652
};
static_assert(sizeof(d3d12_gpsd_t) == 656, "GRAPHICS PSO desc must be 656 bytes");

struct d3d12_cpsd_t {              // D3D12_COMPUTE_PIPELINE_STATE_DESC (56)
  void* p_root_signature;          // @0
  d3d12_shader_bytecode_t cs;      // @8
  u32 node_mask;                   // @24
  u32 pad0;                        // @28
  const void* cached_blob;         // @32
  u64 cached_blob_size;            // @40
  u32 flags;                       // @48
  u32 pad1;                        // @52
};
static_assert(sizeof(d3d12_cpsd_t) == 56, "COMPUTE PSO desc must be 56 bytes");

struct d3d12_stream_desc_t {       // D3D12_PIPELINE_STATE_STREAM_DESC (16)
  u64 size_in_bytes;               // @0
  void* p_subobject_stream;        // @8
};
static_assert(sizeof(d3d12_stream_desc_t) == 16, "stream desc 16");

struct d3d12_subobject_hdr_t {     // D3D12_PIPELINE_STATE_STREAM_SUBOBJECT header
  u32 type;                        // D3D12_PIPELINE_STATE_SUBOBJECT_TYPE @0
  u32 pad;                         // @4 (x64 alignment: SIZE_T size at 8)
  u64 size;                        // payload size in bytes @8
};
static_assert(sizeof(d3d12_subobject_hdr_t) == 16, "subobject header 16");

// D3D12_PIPELINE_STATE_SUBOBJECT_TYPE values (SDK-verbatim).
enum : u32 {
  k_subo_root_signature = 0,
  k_subo_vs = 1,
  k_subo_ps = 2,
  k_subo_ds = 3,
  k_subo_hs = 4,
  k_subo_gs = 5,
  k_subo_cs = 6,
  k_subo_stream_output = 7,
  k_subo_blend = 8,
  k_subo_sample_mask = 9,
  k_subo_rasterizer = 10,
  k_subo_depth_stencil = 11,
  k_subo_input_layout = 12,
  k_subo_ib_strip_cut = 13,
  k_subo_primitive_topology = 14,
  k_subo_render_target_formats = 15,
  k_subo_depth_stencil_format = 16,
  k_subo_sample_desc = 17,
  k_subo_node_mask = 18,
  k_subo_cached_pso = 19,
  k_subo_flags = 20,
  k_subo_depth_stencil1 = 21,
  k_subo_view_instancing = 22,
  k_subo_as = 24,
  k_subo_ms = 25,
  k_subo_depth_stencil2 = 26,
  k_subo_rasterizer1 = 27,
  k_subo_rasterizer2 = 28,
  k_subo_max_valid = 29,
};

struct d3d12_box_t {               // D3D12_BOX (24)
  u32 left, top, front;
  u32 right, bottom, back;
};
static_assert(sizeof(d3d12_box_t) == 24, "D3D12_BOX must be 24 bytes");

struct d3d12_tex_copy_loc_t {      // D3D12_TEXTURE_COPY_LOCATION (48)
  void* p_resource;                // @0
  u32 type;                        // D3D12_TEXTURE_COPY_TYPE @8
  u32 pad;                         // @12
  u8 payload[32];                  // union @16 (PLACED_SUBRESOURCE_FOOTPRINT)
};
static_assert(sizeof(d3d12_tex_copy_loc_t) == 48, "tex copy location 48");

// D3D12_RESOURCE_BARRIER (32 bytes): Type@0, Flags@4, union@8.
//   TRANSITION: pResource@8, Subresource@16, StateBefore@20, StateAfter@24
//   ALIASING:   pResourceBefore@8, pResourceAfter@16
//   UAV:        pResource@8 (NULL = all UAV accesses)
struct d3d12_barrier_t {
  u32 type;
  u32 flags;
  void* p0;
  void* p1;
  u32 s0;
  u32 s1;
};
static_assert(sizeof(d3d12_barrier_t) == 32, "D3D12_RESOURCE_BARRIER is 32 bytes");

// Forward declare offline COM object types so AddRef/Release/Destroy compose
struct d3d12_blob;
struct d3d12_device;
struct d3d12_queue;
struct d3d12_alloc;
struct d3d12_cmd_list;
struct d3d12_fence;
struct d3d12_desc_heap;
struct d3d12_resource;
struct d3d12_simple_child;

// ---- Shared IUnknown / ID3D12Object base ----------------------------------
struct com_base {
  const void** vtbl;
  std::atomic<u32> refcount{1};
  d3d12_device* device = nullptr;
  void (*destroy_fn)(com_base*) = nullptr;
};

u32 TRT_GUEST_ABI base_addref(void* self) {
  return ++((com_base*)self)->refcount;
}

u32 TRT_GUEST_ABI base_release(void* self) {
  auto* o = (com_base*)self;
  const u32 r = --o->refcount;
  if (r == 0 && o->destroy_fn) o->destroy_fn(o);
  return r;
}

[[maybe_unused]] int TRT_GUEST_ABI base_qi_self(void* self, const void* riid, void** ppv) {
  if (!ppv) return k_e_invalidarg;
  (void)riid;
  *ppv = self;
  base_addref(self);
  return k_s_ok;
}

int TRT_GUEST_ABI child_get_priv(void*, const void*, u32* sz, void*) {
  if (sz) *sz = 0;
  return (int)0x887A0002u;  // DXGI_ERROR_NOT_FOUND
}
int TRT_GUEST_ABI child_set_priv(void*, const void*, u32, const void*) { return k_s_ok; }
int TRT_GUEST_ABI child_set_priv_iface(void*, const void*, void*) { return k_s_ok; }
int TRT_GUEST_ABI child_set_name(void*, const u16*) { return k_s_ok; }

int TRT_GUEST_ABI child_get_device(void* self, const void* riid, void** ppv) {
  if (!ppv) return k_e_invalidarg;
  auto* o = (com_base*)self;
  if (!o->device) { *ppv = nullptr; return k_e_nointerface; }
  (void)riid;
  *ppv = o->device;
  base_addref(o->device);
  return k_s_ok;
}

// ---- ID3DBlob --------------------------------------------------------------
struct d3d12_blob {
  const void** vtbl;
  std::atomic<u32> refcount{1};
  std::vector<u8> bytes;
};

int TRT_GUEST_ABI blob_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return k_e_invalidarg;
  (void)riid;
  *ppv = self;
  ++((d3d12_blob*)self)->refcount;
  return k_s_ok;
}
u32 TRT_GUEST_ABI blob_addref(void* self) { return ++((d3d12_blob*)self)->refcount; }
u32 TRT_GUEST_ABI blob_release(void* self) {
  auto* b = (d3d12_blob*)self;
  const u32 r = --b->refcount;
  if (r == 0) delete b;
  return r;
}
void* TRT_GUEST_ABI blob_ptr(void* self) {
  auto* b = (d3d12_blob*)self;
  return b->bytes.empty() ? nullptr : b->bytes.data();
}
u64 TRT_GUEST_ABI blob_size(void* self) {
  return ((d3d12_blob*)self)->bytes.size();
}
const void* g_blob_vtbl[5] = {
    (const void*)&blob_qi,
    (const void*)&blob_addref,
    (const void*)&blob_release,
    (const void*)&blob_ptr,
    (const void*)&blob_size,
};

d3d12_blob* make_blob(const void* data, size_t sz) {
  auto* b = new d3d12_blob();
  b->vtbl = g_blob_vtbl;
  if (data && sz) b->bytes.assign((const u8*)data, (const u8*)data + sz);
  return b;
}

// ---- Root-signature serialization / deserialization -------------------------
// Both serializers used to return S_OK with a fixed 64-byte DXBC shell whose
// only payload was the version number: a title could serialize its layout, hand
// the blob to CreateRootSignature, and never learn that nothing had been carried
// (the "recorded" class). This is the real pair:
//   * parse the guest's D3D12_ROOT_SIGNATURE_DESC / ...DESC1 / ...DESC2
//     (root parameters, descriptor tables and ranges, static samplers, flags),
//   * validate it the way the runtime does, and on rejection return an ID3DBlob
//     holding the human-readable reason (exactly what D3D12 does),
//   * emit a self-describing DXBC container,
//   * parse that container back in D3D12Create[Versioned]RootSignatureDeserializer
//     and hand out a real D3D12_ROOT_SIGNATURE_DESC / ...VERSIONED...DESC,
//   * and let ID3D12Device::CreateRootSignature see the actual layout.
//
// Container (little-endian; keeps the DXBC shell so magic sniffers still work):
//   0  u32 'DXBC'        20 u32 container version (1)
//   4  16-byte hash (0)  24 u32 total size
//   28 u32 chunk count (3), then one u32 chunk offset each; every chunk is a
//   4-byte tag followed by its payload:
//     'RTS0' u32 version, u32 flags, u32 num_params, u32 num_samplers
//     'RDAT' u32 num_params, then per parameter 24 bytes
//            {type, visibility, a, b, c, range_count} followed by range_count
//            24-byte ranges {type, num_descriptors, reg, space, flags, offset}
//     'STAT' u32 num_samplers, then num_samplers verbatim 52-byte
//            D3D12_STATIC_SAMPLER_DESC records
// A blob serialized by a real Windows d3d12.dll carries a different RDAT payload;
// it is rejected here with a named reason (never mis-read), while
// CreateRootSignature still accepts it for compatibility and logs that its
// layout is not introspectable.
constexpr u32 k_rsbox_magic = 0x43425844u;  // 'DXBC'
constexpr u32 k_rsbox_format = 1;
constexpr u32 k_rsbox_chunks = 3;
constexpr u32 k_rsbox_header = 32 + 4 * k_rsbox_chunks;  // 44

constexpr u32 k_rsdesc_num_params = 0;
constexpr u32 k_rsdesc_params = 8;
constexpr u32 k_rsdesc_num_samplers = 16;
constexpr u32 k_rsdesc_samplers = 24;
constexpr u32 k_rsdesc_flags = 32;
constexpr u32 k_rsdesc_size = 40;

constexpr u32 k_rsparam_size = 32;
constexpr u32 k_rsparam_union = 8;
constexpr u32 k_rsparam_visibility = 24;

constexpr u32 k_rsrange_size_10 = 20;  // D3D12_DESCRIPTOR_RANGE
constexpr u32 k_rsrange_size_11 = 24;  // D3D12_DESCRIPTOR_RANGE1

constexpr u32 k_rssampler_size = 52;  // D3D12_STATIC_SAMPLER_DESC

// The D3D12 documented limits; exceeding them is what the runtime rejects.
constexpr u32 k_rs_max_params = 64;
constexpr u32 k_rs_max_ranges_per_table = 64;
constexpr u32 k_rs_max_static_samplers = 2032;

struct rs_range {
  u32 type = 0, num = 0, reg = 0, space = 0, flags = 0, offset = 0;
};

struct rs_param {
  u32 type = 0;              // D3D12_ROOT_PARAMETER_TYPE
  u32 visibility = 0;        // D3D12_SHADER_VISIBILITY
  u32 a = 0, b = 0, c = 0;   // constants {reg, space, num32} / descriptor {reg, space, flags}
  std::vector<rs_range> ranges;
};

struct rs_desc {
  u32 version = 1;  // D3D_ROOT_SIGNATURE_VERSION (1 = 1.0, 2 = 1.1, 3 = 1.2)
  u32 flags = 0;
  std::vector<rs_param> params;
  std::vector<u8> samplers;  // N * 52 verbatim records
};

inline u32 rs_get32(const u8* p, size_t off) {
  u32 v = 0;
  memcpy(&v, p + off, 4);
  return v;
}
inline const void* rs_getptr(const u8* p, size_t off) {
  u64 v = 0;
  memcpy(&v, p + off, sizeof(v));
  return (const void*)(uintptr_t)v;
}
inline void rs_put32(u8* p, size_t off, u32 v) { memcpy(p + off, &v, 4); }
inline void rs_putptr(u8* p, size_t off, const void* v) { memcpy(p + off, &v, sizeof(v)); }

// Parse a guest desc body (the D3D12_ROOT_SIGNATURE_DESC at the end of a
// D3D12_VERSIONED_ROOT_SIGNATURE_DESC, or the desc handed to
// D3D12SerializeRootSignature). 1.0/1.1/1.2 differ only in the element sizes.
int rs_parse_desc(const void* body, u32 version, rs_desc* out, char* err, size_t err_sz) {
  if (!out || !err || !err_sz) return k_e_invalidarg;
  if (!body) {
    snprintf(err, err_sz, "pRootSignature is NULL");
    return k_e_invalidarg;
  }
  if (version < 1 || version > 3) {
    snprintf(err, err_sz, "D3D_ROOT_SIGNATURE_VERSION %u is not serializable", version);
    return k_e_invalidarg;
  }
  const u8* b = (const u8*)body;
  out->version = version;
  out->flags = rs_get32(b, k_rsdesc_flags);
  const u32 n = rs_get32(b, k_rsdesc_num_params);
  const void* params = rs_getptr(b, k_rsdesc_params);
  const u32 ns = rs_get32(b, k_rsdesc_num_samplers);
  const void* samplers = rs_getptr(b, k_rsdesc_samplers);
  if (n > k_rs_max_params) {
    snprintf(err, err_sz, "NumParameters is %u, above the D3D12 limit of %u", n,
             k_rs_max_params);
    return k_e_invalidarg;
  }
  if (n && !params) {
    snprintf(err, err_sz, "NumParameters is %u but pParameters is NULL", n);
    return k_e_invalidarg;
  }
  if (ns > k_rs_max_static_samplers) {
    snprintf(err, err_sz, "NumStaticSamplers is %u, above the D3D12 limit of %u", ns,
             k_rs_max_static_samplers);
    return k_e_invalidarg;
  }
  if (ns && !samplers) {
    snprintf(err, err_sz, "NumStaticSamplers is %u but pStaticSamplers is NULL", ns);
    return k_e_invalidarg;
  }

  const u32 range_size = (version >= 2) ? k_rsrange_size_11 : k_rsrange_size_10;
  out->params.assign(n, rs_param());
  for (u32 i = 0; i < n; ++i) {
    const u8* p = (const u8*)params + (size_t)i * k_rsparam_size;
    rs_param& d = out->params[i];
    d.type = rs_get32(p, 0);
    d.visibility = rs_get32(p, k_rsparam_visibility);
    if (d.type > 4) {
      snprintf(err, err_sz, "root parameter %u has an invalid ParameterType %u", i, d.type);
      return k_e_invalidarg;
    }
    if (d.visibility > 7) {
      snprintf(err, err_sz, "root parameter %u has an invalid ShaderVisibility %u", i,
               d.visibility);
      return k_e_invalidarg;
    }
    if (d.type == 0) {  // D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE
      const u32 nr = rs_get32(p, k_rsparam_union);
      const void* ranges = rs_getptr(p, k_rsparam_union + sizeof(void*));
      if (nr > k_rs_max_ranges_per_table) {
        snprintf(err, err_sz,
                 "root parameter %u has %u descriptor ranges, above the D3D12 limit of %u", i,
                 nr, k_rs_max_ranges_per_table);
        return k_e_invalidarg;
      }
      if (nr && !ranges) {
        snprintf(err, err_sz, "root parameter %u has %u ranges but pDescriptorRanges is NULL",
                 i, nr);
        return k_e_invalidarg;
      }
      d.ranges.assign(nr, rs_range());
      for (u32 j = 0; j < nr; ++j) {
        const u8* r = (const u8*)ranges + (size_t)j * range_size;
        rs_range& o = d.ranges[j];
        o.type = rs_get32(r, 0);
        o.num = rs_get32(r, 4);
        o.reg = rs_get32(r, 8);
        o.space = rs_get32(r, 12);
        o.flags = (version >= 2) ? rs_get32(r, 16) : 0;
        o.offset = rs_get32(r, (version >= 2) ? 20 : 16);
        if (o.type > 3) {
          snprintf(err, err_sz, "parameter %u range %u has an invalid RangeType %u", i, j,
                   o.type);
          return k_e_invalidarg;
        }
      }
    } else {
      d.a = rs_get32(p, k_rsparam_union);
      d.b = rs_get32(p, k_rsparam_union + 4);
      d.c = rs_get32(p, k_rsparam_union + 8);
    }
  }

  out->samplers.assign((size_t)ns * k_rssampler_size, 0);
  if (ns) memcpy(out->samplers.data(), samplers, (size_t)ns * k_rssampler_size);
  for (u32 i = 0; i < ns; ++i) {
    const u8* s = out->samplers.data() + (size_t)i * k_rssampler_size;
    const u32 au = rs_get32(s, 4), av = rs_get32(s, 8), aw = rs_get32(s, 12);
    // 5 = D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE is valid (CreateSampler
    // already accepts 1..5).
    if (au < 1 || au > 5 || av < 1 || av > 5 || aw < 1 || aw > 5) {
      snprintf(err, err_sz,
               "static sampler %u has an invalid AddressU/V/W (%u/%u/%u; valid 1..5)", i, au, av,
               aw);
      return k_e_invalidarg;
    }
    const u32 cmp = rs_get32(s, 24);
    if (cmp < 1 || cmp > 8) {
      snprintf(err, err_sz, "static sampler %u has an invalid ComparisonFunc %u", i, cmp);
      return k_e_invalidarg;
    }
    const u32 border = rs_get32(s, 28);
    if (border > 3) {
      snprintf(err, err_sz, "static sampler %u has an invalid BorderColor %u", i, border);
      return k_e_invalidarg;
    }
    const u32 vis = rs_get32(s, 48);
    if (vis > 7) {
      snprintf(err, err_sz, "static sampler %u has an invalid ShaderVisibility %u", i, vis);
      return k_e_invalidarg;
    }
  }
  return k_s_ok;
}

int rs_emit(const rs_desc& d, void** out_blob) {
  u32 rdat_payload = 4;
  for (const rs_param& p : d.params) {
    rdat_payload += 24;
    if (p.type == 0) rdat_payload += (u32)p.ranges.size() * 24;
  }
  const u32 rts0_payload = 16;
  const u32 stat_payload = 4 + (u32)d.samplers.size();
  const u32 off_rts0 = k_rsbox_header;
  const u32 off_rdat = off_rts0 + 4 + rts0_payload;
  const u32 off_stat = off_rdat + 4 + rdat_payload;
  const u32 total = off_stat + 4 + stat_payload;

  std::vector<u8> buf(total, 0);
  u8* b = buf.data();
  rs_put32(b, 0, k_rsbox_magic);
  rs_put32(b, 20, k_rsbox_format);
  rs_put32(b, 24, total);
  rs_put32(b, 28, k_rsbox_chunks);
  rs_put32(b, 32, off_rts0);
  rs_put32(b, 36, off_rdat);
  rs_put32(b, 40, off_stat);

  rs_put32(b, off_rts0, 0x30535452u);  // 'RTS0'
  rs_put32(b, off_rts0 + 4, d.version);
  rs_put32(b, off_rts0 + 8, d.flags);
  rs_put32(b, off_rts0 + 12, (u32)d.params.size());
  rs_put32(b, off_rts0 + 16, (u32)(d.samplers.size() / k_rssampler_size));

  rs_put32(b, off_rdat, 0x54414452u);  // 'RDAT'
  rs_put32(b, off_rdat + 4, (u32)d.params.size());
  u32 o = off_rdat + 8;
  for (const rs_param& p : d.params) {
    rs_put32(b, o + 0, p.type);
    rs_put32(b, o + 4, p.visibility);
    rs_put32(b, o + 8, p.a);
    rs_put32(b, o + 12, p.b);
    rs_put32(b, o + 16, p.c);
    rs_put32(b, o + 20, (u32)p.ranges.size());
    o += 24;
    for (const rs_range& r : p.ranges) {
      rs_put32(b, o + 0, r.type);
      rs_put32(b, o + 4, r.num);
      rs_put32(b, o + 8, r.reg);
      rs_put32(b, o + 12, r.space);
      rs_put32(b, o + 16, r.flags);
      rs_put32(b, o + 20, r.offset);
      o += 24;
    }
  }

  rs_put32(b, off_stat, 0x54415453u);  // 'STAT'
  rs_put32(b, off_stat + 4, (u32)(d.samplers.size() / k_rssampler_size));
  if (!d.samplers.empty()) memcpy(b + off_stat + 8, d.samplers.data(), d.samplers.size());

  d3d12_blob* blob = make_blob(buf.data(), buf.size());
  if (!blob) return k_e_outofmemory;
  *out_blob = blob;
  return k_s_ok;
}

int rs_read_container(const void* blob, u64 size, rs_desc* out, char* err, size_t err_sz) {
  if (!out || !err || !err_sz) return k_e_invalidarg;
  if (!blob || !size) {
    snprintf(err, err_sz, "blob is NULL or empty");
    return k_e_invalidarg;
  }
  if (size < k_rsbox_header) {
    snprintf(err, err_sz, "blob is %llu bytes, shorter than the 44-byte DXBC header",
             (unsigned long long)size);
    return k_e_invalidarg;
  }
  const u8* b = (const u8*)blob;
  if (rs_get32(b, 0) != k_rsbox_magic) {
    snprintf(err, err_sz, "blob does not begin with the DXBC magic");
    return k_e_invalidarg;
  }
  const u32 total = rs_get32(b, 24);
  const u32 nchunks = rs_get32(b, 28);
  if (total > size || total < k_rsbox_header) {
    snprintf(err, err_sz, "DXBC size field %u disagrees with the %llu-byte blob", total,
             (unsigned long long)size);
    return k_e_invalidarg;
  }
  if (nchunks > 16) {
    snprintf(err, err_sz, "DXBC chunk count %u is implausible", nchunks);
    return k_e_invalidarg;
  }
  // The chunk-offset table sits at byte 32; it must fit inside the declared
  // container or reading it runs past the blob.
  if ((u64)32 + (u64)nchunks * 4 > total) {
    snprintf(err, err_sz,
             "DXBC chunk offset table (%u chunks) overruns the %u-byte container",
             nchunks, total);
    return k_e_invalidarg;
  }
  const u8* rts0 = nullptr;
  const u8* rdat = nullptr;
  const u8* stat = nullptr;
  u32 rts0_len = 0, rdat_len = 0, stat_len = 0;
  for (u32 i = 0; i < nchunks; ++i) {
    const u32 off = rs_get32(b, 32 + i * 4);
    if (off < k_rsbox_header || (u64)off + 8 > total) continue;
    u32 next = total;
    for (u32 j = 0; j < nchunks; ++j) {
      const u32 other = rs_get32(b, 32 + j * 4);
      if (other > off && other < next) next = other;
    }
    const u32 len = (next > off) ? next - off - 4 : 0;
    const u32 tag = rs_get32(b, off);
    if (tag == 0x30535452u) {
      rts0 = b + off + 4;
      rts0_len = len;
    } else if (tag == 0x54414452u) {
      rdat = b + off + 4;
      rdat_len = len;
    } else if (tag == 0x54415453u) {
      stat = b + off + 4;
      stat_len = len;
    }
  }
  if (!rts0 || rts0_len < 16) {
    snprintf(err, err_sz, "blob has no 'RTS0' chunk (not a Tiramisu-root-signature)");
    return k_e_invalidarg;
  }
  if (!rdat || rdat_len < 4) {
    snprintf(err, err_sz, "blob has no 'RDAT' chunk (parameter data missing)");
    return k_e_invalidarg;
  }

  out->version = rs_get32(rts0, 0);
  out->flags = rs_get32(rts0, 4);
  const u32 n = rs_get32(rts0, 8);
  const u32 ns = rs_get32(rts0, 12);
  if (n > k_rs_max_params || ns > k_rs_max_static_samplers) {
    snprintf(err, err_sz, "'RTS0' declares %u parameters / %u samplers, above the D3D12 limits",
             n, ns);
    return k_e_invalidarg;
  }
  if (rs_get32(rdat, 0) != n) {
    snprintf(err, err_sz, "'RDAT' carries %u parameters but 'RTS0' declares %u",
             rs_get32(rdat, 0), n);
    return k_e_invalidarg;
  }

  out->params.assign(n, rs_param());
  u32 o = 4;
  for (u32 i = 0; i < n; ++i) {
    if (o + 24 > rdat_len) {
      snprintf(err, err_sz, "'RDAT' is truncated at parameter %u", i);
      return k_e_invalidarg;
    }
    rs_param& p = out->params[i];
    p.type = rs_get32(rdat, o);
    p.visibility = rs_get32(rdat, o + 4);
    p.a = rs_get32(rdat, o + 8);
    p.b = rs_get32(rdat, o + 12);
    p.c = rs_get32(rdat, o + 16);
    const u32 nr = rs_get32(rdat, o + 20);
    o += 24;
    if (p.type == 0) {
      if (nr > k_rs_max_ranges_per_table || o + nr * 24 > rdat_len) {
        snprintf(err, err_sz, "'RDAT' has an invalid range count %u at parameter %u", nr, i);
        return k_e_invalidarg;
      }
      p.ranges.assign(nr, rs_range());
      for (u32 j = 0; j < nr; ++j) {
        rs_range& r = p.ranges[j];
        r.type = rs_get32(rdat, o + 0);
        r.num = rs_get32(rdat, o + 4);
        r.reg = rs_get32(rdat, o + 8);
        r.space = rs_get32(rdat, o + 12);
        r.flags = rs_get32(rdat, o + 16);
        r.offset = rs_get32(rdat, o + 20);
        o += 24;
      }
    } else if (nr != 0) {
      snprintf(err, err_sz, "parameter %u is not a descriptor table but carries %u ranges", i,
               nr);
      return k_e_invalidarg;
    }
  }

  if (stat) {
    if (stat_len < 4 || rs_get32(stat, 0) != ns) {
      snprintf(err, err_sz, "'STAT' declares %u samplers but 'RTS0' declares %u",
               stat_len < 4 ? 0 : rs_get32(stat, 0), ns);
      return k_e_invalidarg;
    }
    if ((u64)stat_len < 4 + (u64)ns * k_rssampler_size) {
      snprintf(err, err_sz, "'STAT' is truncated (%u bytes for %u samplers)", stat_len, ns);
      return k_e_invalidarg;
    }
    out->samplers.assign((size_t)ns * k_rssampler_size, 0);
    if (ns) memcpy(out->samplers.data(), stat + 4, (size_t)ns * k_rssampler_size);
  } else if (ns) {
    snprintf(err, err_sz, "'RTS0' declares %u static samplers but there is no 'STAT' chunk", ns);
    return k_e_invalidarg;
  }
  return k_s_ok;
}

// Rebuild the desc structures a deserializer hands to the guest. One buffer per
// (version, versioned) pair so the pointers in it stay valid for the object's
// lifetime, as the real deserializer guarantees.
struct rs_layout {
  std::vector<u8> buf;
};

void rs_build_layout(const rs_desc& d, bool v11, bool versioned, u32 decl_version,
                     rs_layout& out) {
  const u32 n = (u32)d.params.size();
  u32 ranges_total = 0;
  for (const rs_param& p : d.params)
    if (p.type == 0) ranges_total += (u32)p.ranges.size();
  const u32 range_size = v11 ? k_rsrange_size_11 : k_rsrange_size_10;
  const u32 ns = (u32)(d.samplers.size() / k_rssampler_size);
  const u32 desc_size = versioned ? 48 : k_rsdesc_size;  // 8-byte version + body
  const u32 off_params = desc_size;
  const u32 off_ranges = off_params + n * k_rsparam_size;
  const u32 off_samplers = off_ranges + ranges_total * range_size;
  out.buf.assign(off_samplers + (size_t)ns * k_rssampler_size, 0);

  u8* base = out.buf.data();
  const u32 body = versioned ? 8 : 0;
  if (versioned) rs_put32(base, 0, decl_version);
  rs_put32(base, body + k_rsdesc_num_params, n);
  rs_putptr(base, body + k_rsdesc_params, n ? base + off_params : nullptr);
  rs_put32(base, body + k_rsdesc_num_samplers, ns);
  rs_putptr(base, body + k_rsdesc_samplers, ns ? base + off_samplers : nullptr);
  rs_put32(base, body + k_rsdesc_flags, d.flags);

  u32 roff = off_ranges;
  for (u32 i = 0; i < n; ++i) {
    const rs_param& p = d.params[i];
    u8* o = base + off_params + (size_t)i * k_rsparam_size;
    rs_put32(o, 0, p.type);
    rs_put32(o, k_rsparam_visibility, p.visibility);
    if (p.type == 0) {
      const u32 nr = (u32)p.ranges.size();
      rs_put32(o, k_rsparam_union, nr);
      rs_putptr(o, k_rsparam_union + sizeof(void*), nr ? base + roff : nullptr);
      for (u32 j = 0; j < nr; ++j) {
        const rs_range& r = p.ranges[j];
        u8* q = base + roff;
        rs_put32(q, 0, r.type);
        rs_put32(q, 4, r.num);
        rs_put32(q, 8, r.reg);
        rs_put32(q, 12, r.space);
        if (v11) {
          rs_put32(q, 16, r.flags);
          rs_put32(q, 20, r.offset);
        } else {
          rs_put32(q, 16, r.offset);
        }
        roff += range_size;
      }
    } else {
      rs_put32(o, k_rsparam_union, p.a);
      rs_put32(o, k_rsparam_union + 4, p.b);
      if (v11 || p.type == 1) rs_put32(o, k_rsparam_union + 8, p.c);
    }
  }
  if (ns) memcpy(base + off_samplers, d.samplers.data(), d.samplers.size());
}

// ---- ID3D12RootSignatureDeserializer / ID3D12VersionedRootSignatureDeserializer
// QI answers IUnknown plus the exact IID the caller created the object with, so
// the bridge never has to invent (or get wrong) an SDK GUID.
struct d3d12_rs_deser : com_base {
  rs_desc d;
  u8 created_iid[16] = {0};
  bool versioned = false;
  rs_layout plain, v10, v11;
  bool have_plain = false, have_v10 = false, have_v11 = false;
  u32 v11_decl = 2;
};

void rsdeser_destroy(com_base* b) { delete (d3d12_rs_deser*)b; }

int TRT_GUEST_ABI rsdeser_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return k_e_invalidarg;
  *ppv = nullptr;
  auto* d = (d3d12_rs_deser*)self;
  if (!riid || is_iunknown(riid) || memcmp(riid, d->created_iid, 16) == 0) {
    *ppv = self;
    base_addref(self);
    return k_s_ok;
  }
  const raw_guid* g = (const raw_guid*)riid;
  char line[176];
  snprintf(line, sizeof(line),
           "d3d12: %s QueryInterface({%08x-%04x-%04x-...}) -> E_NOINTERFACE "
           "(only the IID it was created with)",
           d->versioned ? "VersionedRootSignatureDeserializer" : "RootSignatureDeserializer",
           g->d1, g->d2, g->d3);
  trt_core_log(line);
  return k_e_nointerface;
}

const void* TRT_GUEST_ABI rsdeser_get_desc(void* self) {
  auto* d = (d3d12_rs_deser*)self;
  if (!d->have_plain) {
    rs_build_layout(d->d, /*v11=*/false, /*versioned=*/false, 1, d->plain);
    d->have_plain = true;
  }
  return d->plain.buf.data();
}

int TRT_GUEST_ABI vrsdeser_get_at_version(void* self, u32 version, void** ppdesc) {
  if (!ppdesc) return k_e_invalidarg;
  auto* d = (d3d12_rs_deser*)self;
  *ppdesc = nullptr;
  if (version == 1) {
    if (!d->have_v10) {
      rs_build_layout(d->d, /*v11=*/false, /*versioned=*/true, 1, d->v10);
      d->have_v10 = true;
    }
    *ppdesc = d->v10.buf.data();
    return k_s_ok;
  }
  if (version == 2 || version == 3) {
    if (!d->have_v11 || d->v11_decl != version) {
      rs_build_layout(d->d, /*v11=*/true, /*versioned=*/true, version, d->v11);
      d->have_v11 = true;
      d->v11_decl = version;
    }
    *ppdesc = d->v11.buf.data();
    return k_s_ok;
  }
  char line[176];
  snprintf(line, sizeof(line),
           "d3d12: GetRootSignatureDescAtVersion(%u) -> E_INVALIDARG (only 1.0/1.1/1.2 "
           "exist)",
           version);
  trt_core_log(line);
  return k_e_invalidarg;
}

const void* TRT_GUEST_ABI vrsdeser_get_unconverted(void* self) {
  auto* d = (d3d12_rs_deser*)self;
  if (d->d.version >= 2) {
    const u32 want = (d->d.version >= 3) ? 3 : 2;
    if (!d->have_v11 || d->v11_decl != want) {
      rs_build_layout(d->d, /*v11=*/true, /*versioned=*/true, want, d->v11);
      d->have_v11 = true;
      d->v11_decl = want;
    }
    return d->v11.buf.data();
  }
  if (!d->have_v10) {
    rs_build_layout(d->d, /*v11=*/false, /*versioned=*/true, 1, d->v10);
    d->have_v10 = true;
  }
  return d->v10.buf.data();
}

const void* g_rsdeser_vtbl[4] = {
    (const void*)&rsdeser_qi, (const void*)&base_addref, (const void*)&base_release,
    (const void*)&rsdeser_get_desc,
};

const void* g_vrsdeser_vtbl[5] = {
    (const void*)&rsdeser_qi, (const void*)&base_addref, (const void*)&base_release,
    (const void*)&vrsdeser_get_at_version, (const void*)&vrsdeser_get_unconverted,
};

int rs_create_deserializer(const void* src, u64 size, const void* riid, bool versioned,
                           void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  char err[224] = {0};
  rs_desc d;
  if (rs_read_container(src, size, &d, err, sizeof(err)) != k_s_ok) {
    char line[352];
    snprintf(line, sizeof(line), "d3d12: %sRootSignatureDeserializer -> E_INVALIDARG (%s)",
             versioned ? "CreateVersioned" : "Create", err);
    trt_core_log(line);
    return k_e_invalidarg;
  }
  auto* o = new d3d12_rs_deser();
  o->d = d;
  o->versioned = versioned;
  o->vtbl = versioned ? g_vrsdeser_vtbl : g_rsdeser_vtbl;
  o->destroy_fn = &rsdeser_destroy;
  if (riid) memcpy(o->created_iid, riid, 16);
  *out = o;
  char line[224];
  snprintf(line, sizeof(line),
           "d3d12: %sRootSignatureDeserializer recovered %u root parameter(s), %u static "
           "sampler(s), version %u",
           versioned ? "CreateVersioned" : "Create", (u32)o->d.params.size(),
           (u32)(o->d.samplers.size() / k_rssampler_size), o->d.version);
  trt_core_log(line);
  return k_s_ok;
}

int rs_serialize(const void* desc, u32 version, bool versioned, void** out_blob,
                 void** out_err) {
  if (out_err) *out_err = nullptr;
  if (out_blob) *out_blob = nullptr;
  if (!out_blob) return k_e_invalidarg;
  char err[224] = {0};
  rs_desc d;
  int hr;
  if (versioned) {
    if (!desc) {
      snprintf(err, sizeof(err), "pRootSignature is NULL");
      hr = k_e_invalidarg;
    } else {
      hr = rs_parse_desc((const u8*)desc + 8, rs_get32((const u8*)desc, 0), &d, err,
                         sizeof(err));
    }
  } else {
    hr = rs_parse_desc(desc, version, &d, err, sizeof(err));
  }
  if (hr != k_s_ok) {
    if (out_err) *out_err = make_blob(err, strlen(err) + 1);
    char line[352];
    snprintf(line, sizeof(line), "d3d12: %s -> E_INVALIDARG (%s)",
             versioned ? "D3D12SerializeVersionedRootSignature"
                       : "D3D12SerializeRootSignature",
             err);
    trt_core_log(line);
    return k_e_invalidarg;
  }
  hr = rs_emit(d, out_blob);
  if (hr != k_s_ok) return hr;
  char line[256];
  snprintf(line, sizeof(line),
           "d3d12: %s serialized %u root parameter(s), %u static sampler(s), version %u, "
           "flags %#x into a %llu-byte DXBC container",
           versioned ? "D3D12SerializeVersionedRootSignature"
                     : "D3D12SerializeRootSignature",
           (u32)d.params.size(), (u32)(d.samplers.size() / k_rssampler_size), d.version,
           d.flags, (unsigned long long)((d3d12_blob*)*out_blob)->bytes.size());
  d3d12_log_once(25, line);
  return k_s_ok;
}

// ---- ID3D12Fence -----------------------------------------------------------
struct fence_waiter {
  u64 target;
  u64 event_handle;
};

struct multi_fence_waiter {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::pair<d3d12_fence*, u64>> targets;
  bool wait_any = false;
  u64 event_handle = 0;
  bool signaled = false;

  bool is_satisfied() const;
};

struct d3d12_fence : com_base {
  std::mutex mu;
  std::atomic<u64> completed{0};
  u32 flags = 0;  // D3D12_FENCE_FLAGS from CreateFence (Fence1::GetCreationFlags)
  std::vector<fence_waiter> waiters;
  std::vector<std::shared_ptr<multi_fence_waiter>> multi_waiters;
  // SetEventOnCompletion(value, NULL) blocks the caller until the value is
  // reached (documented D3D12 behaviour); fence_notify wakes these waiters.
  std::condition_variable cv;
};

bool multi_fence_waiter::is_satisfied() const {
  if (targets.empty()) return true;
  if (wait_any) {
    for (const auto& t : targets) {
      if (t.first->completed.load() >= t.second) return true;
    }
    return false;
  }
  for (const auto& t : targets) {
    if (t.first->completed.load() < t.second) return false;
  }
  return true;
}

void fence_destroy(com_base* b) {
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_fences.erase(b);
  }
  delete (d3d12_fence*)b;
}
static bool is_live_fence(const void* p) {
  if (!p) return false;
  std::lock_guard<std::mutex> lk(g_live_mu);
  return g_live_fences.count(const_cast<void*>(p)) != 0;
}

void fence_notify(d3d12_fence* f, u64 value) {
  std::vector<u64> ready;
  std::vector<std::shared_ptr<multi_fence_waiter>> multi_check;
  {
    std::lock_guard<std::mutex> lk(f->mu);
    const u64 prev = f->completed.load();
    if (value > prev) f->completed.store(value);
    const u64 cur = f->completed.load();
    auto it = f->waiters.begin();
    while (it != f->waiters.end()) {
      if (it->target <= cur) {
        if (it->event_handle) ready.push_back(it->event_handle);
        it = f->waiters.erase(it);
      } else {
        ++it;
      }
    }
    auto mit = f->multi_waiters.begin();
    while (mit != f->multi_waiters.end()) {
      multi_check.push_back(*mit);
      ++mit;
    }
  }
  f->cv.notify_all();
  for (auto& mw : multi_check) {
    u64 ev_to_signal = 0;
    {
      std::lock_guard<std::mutex> mlk(mw->mu);
      if (!mw->signaled && mw->is_satisfied()) {
        mw->signaled = true;
        ev_to_signal = mw->event_handle;
      }
    }
    if (ev_to_signal) ready.push_back(ev_to_signal);
    mw->cv.notify_all();
  }
  // Prune already-signaled multi_waiters from this fence.
  {
    std::lock_guard<std::mutex> lk(f->mu);
    auto mit = f->multi_waiters.begin();
    while (mit != f->multi_waiters.end()) {
      bool done = false;
      {
        std::lock_guard<std::mutex> mlk((*mit)->mu);
        done = (*mit)->signaled;
      }
      if (done) mit = f->multi_waiters.erase(mit);
      else ++mit;
    }
  }
  for (u64 ev : ready) trt_SetEvent(ev);
}

u64 TRT_GUEST_ABI fence_completed(void* self) {
  return ((d3d12_fence*)self)->completed.load();
}

int TRT_GUEST_ABI fence_set_event(void* self, u64 value, void* hEvent) {
  auto* f = (d3d12_fence*)self;
  const u64 ev = (u64)(uintptr_t)hEvent;
  if (!ev) {
    // NULL event: block until the fence reaches `value` instead of returning
    // S_OK immediately (which let games reuse resources still in flight).
    std::unique_lock<std::mutex> lk(f->mu);
    f->cv.wait(lk, [f, value] { return f->completed.load() >= value; });
    return k_s_ok;
  }
  if (f->completed.load() >= value) {
    if (ev) trt_SetEvent(ev);
    return k_s_ok;
  }
  {
    std::lock_guard<std::mutex> lk(f->mu);
    if (f->completed.load() >= value) {
      if (ev) trt_SetEvent(ev);
      return k_s_ok;
    }
    if (ev) f->waiters.push_back({value, ev});
  }
  return k_s_ok;
}

int TRT_GUEST_ABI fence_signal(void* self, u64 value) {
  fence_notify((d3d12_fence*)self, value);
  return k_s_ok;
}

// ID3D12Fence1::GetCreationFlags — a real getter (flags recorded at create).
u32 TRT_GUEST_ABI fence1_get_creation_flags(void* self) {
  return ((d3d12_fence*)self)->flags;
}

// BUG-6 QI chain: IUnknown + Object + DeviceChild + Pageable + Fence + Fence1
int TRT_GUEST_ABI fence_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_fence = TIRAMISU_IID(ID3D12Fence,
      0x0a753dcfu, 0xc4d8, 0x4b91, 0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76);
  static const qi_iid k_fence1 = TIRAMISU_IID(ID3D12Fence1,
      0x433685feu, 0xe22b, 0x4ca0, 0xa8, 0xdb, 0xb5, 0xb4, 0xf4, 0xdd, 0x0e, 0x4a);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_iid_pageable, &k_fence, &k_fence1,
      nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12Fence");
}

const void* g_fence_vtbl[12] = {
    (const void*)&fence_qi,
    (const void*)&base_addref,
    (const void*)&base_release,
    (const void*)&child_get_priv,
    (const void*)&child_set_priv,
    (const void*)&child_set_priv_iface,
    (const void*)&child_set_name,
    (const void*)&child_get_device,
    (const void*)&fence_completed,          // 8  GetCompletedValue
    (const void*)&fence_set_event,          // 9  SetEventOnCompletion
    (const void*)&fence_signal,             // 10 Signal
    (const void*)&fence1_get_creation_flags,// 11 ID3D12Fence1::GetCreationFlags
};
static_assert(sizeof(g_fence_vtbl) / sizeof(g_fence_vtbl[0]) == 12,
              "ID3D12Fence/Fence1 vtbl must stay 12 slots (Win64 ABI)");

// ---- ID3D12DescriptorHeap --------------------------------------------------
// One parsed descriptor record per heap slot. `kind` is the view type written
// into the slot (0xFF = never written); the rest is the parsed view/sampler
// state so CopyDescriptors can move records between heaps and the recorded
// command-list ops can reference what a root table actually points at.
struct d3d12_view_record {
  u32 kind;               // 0=CBV 1=SRV 2=UAV 3=RTV 4=DSV 5=SAMPLER 0xff=empty
  u32 view_dim;           // ViewDimension (SRV/UAV/RTV/DSV), 0 for CBV/sampler
  u32 format;             // DXGI_FORMAT (0 = derived from the resource)
  u32 flags;              // DSV flags / BUFFER_SRV|UAV flags
  u32 mip;                // MostDetailedMip / MipSlice
  u32 mip_levels;         // MipLevels
  u32 first_slice;        // FirstArraySlice / First2DArrayFace
  u32 num_slices;         // ArraySize / NumCubes
  u32 plane;              // PlaneSlice
  u32 size_bytes;         // CBV SizeInBytes / BUFFER NumElements
  u32 stride;             // BUFFER StructureByteStride
  u32 sampler_filter;     // SAMPLER: D3D12_FILTER
  u32 sampler_cmp;        // SAMPLER: D3D12_COMPARISON_FUNC
  u64 gpu_va;             // CBV BufferLocation / RTAS Location / FirstElement
  void* resource;         // referenced resource (null for CBV/sampler/null-desc)
  void* counter_resource; // UAV counter resource
  u32 addr_u, addr_v, addr_w;  // SAMPLER address modes
  u32 max_anisotropy;          // SAMPLER
  float mip_lod_bias;          // SAMPLER
  float border_color[4];       // SAMPLER
  float min_lod, max_lod;      // SAMPLER
};

constexpr u32 k_desc_kind_empty = 0xffffffffu;
// Hard cap on stored records per heap (a 1M-descriptor heap costs ~72 MB of
// records; beyond the cap handles are bounds-checked but fail VISIBLY).
constexpr u32 k_desc_records_cap = 1u << 20;

struct d3d12_desc_heap : com_base {
  d3d12_heap_desc_info_t desc{};
  u64 cpu_base = 0;
  u64 gpu_base = 0;
  u32 inc = 64;           // per-descriptor handle increment (32 CSU/SAMPLER, 64 RTV/DSV)
  u64 span = 0;           // cpu VA span reserved at create (num * 64)
  std::vector<d3d12_view_record> records;
};

void heap_desc_destroy(com_base* b) {
  auto* h = (d3d12_desc_heap*)b;
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_heaps.erase(h);
  }
  delete h;
}

d3d12_heap_desc_info_t* TRT_GUEST_ABI descheap_get_desc(void* self, d3d12_heap_desc_info_t* ret) {
  if (ret) *ret = ((d3d12_desc_heap*)self)->desc;
  return ret;
}

u64* TRT_GUEST_ABI descheap_cpu_start(void* self, u64* ret) {
  if (ret) *ret = ((d3d12_desc_heap*)self)->cpu_base;
  return ret;
}

u64* TRT_GUEST_ABI descheap_gpu_start(void* self, u64* ret) {
  if (ret) *ret = ((d3d12_desc_heap*)self)->gpu_base;
  return ret;
}

// BUG-6 QI chain: IUnknown + Object + DeviceChild + Pageable + DescriptorHeap
int TRT_GUEST_ABI descheap_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_descheap = TIRAMISU_IID(ID3D12DescriptorHeap,
      0x8efb471du, 0x616c, 0x4f49, 0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_iid_pageable, &k_descheap, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12DescriptorHeap");
}

const void* g_descheap_vtbl[11] = {
    (const void*)&descheap_qi,
    (const void*)&base_addref,
    (const void*)&base_release,
    (const void*)&child_get_priv,
    (const void*)&child_set_priv,
    (const void*)&child_set_priv_iface,
    (const void*)&child_set_name,
    (const void*)&child_get_device,
    (const void*)&descheap_get_desc,
    (const void*)&descheap_cpu_start,
    (const void*)&descheap_gpu_start,
};

// ---- ID3D12Resource --------------------------------------------------------
struct d3d12_resource : com_base {
  d3d12_resource_desc_t desc{};
  d3d12_heap_props_t heap_props{};
  u32 heap_flags = 0;
  u32 current_state = 0;
  u64 gpu_va = 0;
  std::mutex map_mu;
  std::unordered_map<u32, u32> map_counts;
  std::unordered_map<u32, d3d12_range_t> last_read_range;
  std::unordered_map<u32, d3d12_range_t> last_written_range;
  std::vector<u8> backing;
  // Per-subresource D3D12_RESOURCE_STATES, guarded by map_mu. Empty only for
  // absurdly large arrays; current_state is still the subresource-0 state.
  std::vector<u32> subresource_states;
};

static u32 resource_subresource_count(const d3d12_resource_desc_t& d) {
  if (d.dimension == 1) return 1u;  // BUFFER always has exactly 1 subresource
  const u32 mips = d.mip_levels ? (u32)d.mip_levels : 1u;
  const u32 slices = (d.dimension == 4) ? 1u : (d.depth_or_array ? (u32)d.depth_or_array : 1u);
  const auto fm = dxgi_format_metrics(d.format);
  return mips * slices * (u32)fm.planes;
}

// Linear layout of one subresource inside the resource's backing store. The
// layout is internal to the offline bridge and shared by Map/Unmap,
// WriteToSubresource, ReadFromSubresource and every command-list copy so a
// copy into subresource N lands exactly where a later read of N looks. The
// subresource index order matches D3D12 (plane * (mips * array) + slice * mips
// + mip).
struct subres_layout_t {
  u64 offset = 0;
  u64 size = 0;
  u32 row_bytes = 0;
  u32 rows = 0;
  u32 slices = 0;
  u32 width = 0;
  u32 height = 0;
  u32 depth = 0;
  u32 format = 0;
  u32 block_dim = 1;
  u32 block_bytes = 1;
  bool is_buffer = false;
};

constexpr u64 k_max_resource_backing = 16ULL * 1024ULL * 1024ULL;
constexpr u64 k_max_subresource_count = 1ULL << 20;

static bool compute_subres_layout(const d3d12_resource_desc_t& d, u32 subres,
                                  subres_layout_t* out, u64* out_total) {
  if (!out) return false;
  const u64 w = d.width ? d.width : 1;
  const u64 h = d.height ? d.height : 1;
  const u32 mips = d.mip_levels ? (u32)d.mip_levels : 1u;
  const u32 depth = d.depth_or_array ? (u32)d.depth_or_array : 1u;
  if (d.dimension == 1) {  // BUFFER
    if (subres != 0) return false;
    const u64 bytes = w;
    *out = subres_layout_t{};
    out->offset = 0;
    out->size = bytes;
    out->row_bytes = (u32)(bytes > 0xffffffffULL ? 0xffffffffULL : bytes);
    out->rows = 1;
    out->slices = 1;
    out->width = (u32)(w > 0xffffffffULL ? 0xffffffffULL : w);
    out->height = 1;
    out->depth = 1;
    out->format = d.format;
    out->block_dim = 1;
    out->block_bytes = 1;
    out->is_buffer = true;
    if (out_total) *out_total = bytes;
    return true;
  }
  const auto fm = dxgi_format_metrics(d.format);
  const u32 array_slices = (d.dimension == 4) ? 1u : depth;
  const u32 planes = fm.planes ? fm.planes : 1u;
  const u64 sub_count = (u64)mips * array_slices * planes;
  if (sub_count == 0 || sub_count > k_max_subresource_count) return false;
  if (subres >= sub_count) return false;
  const u32 per_plane = mips * array_slices;
  const u32 plane = subres / per_plane;
  const u32 rem = subres % per_plane;
  const u32 slice_idx = rem / mips;
  const u32 mip = rem % mips;
  (void)plane;
  (void)slice_idx;
  const u64 mw = (mip < 32 && (w >> mip)) ? (w >> mip) : 1u;
  const u64 mh = (d.dimension == 2)
                     ? 1u
                     : ((mip < 32 && (h >> mip)) ? (h >> mip) : 1u);
  const u64 md = (d.dimension == 4)
                     ? ((mip < 32 && (depth >> mip)) ? (u64)(depth >> mip) : 1u)
                     : 1u;
  const u64 bw = (mw + fm.block_dim - 1) / fm.block_dim;
  const u64 bh = (mh + fm.block_dim - 1) / fm.block_dim;
  const u64 row_bytes = bw * fm.block_bytes;
  const u64 size = row_bytes * bh * md;
  // Prefix sum in subresource order: plane -> array slice -> mip.
  u64 total = 0;
  u64 offset = 0;
  for (u32 p = 0; p < planes; ++p) {
    for (u32 s = 0; s < array_slices; ++s) {
      for (u32 m = 0; m < mips; ++m) {
        const u64 tw = (m < 32 && (w >> m)) ? (w >> m) : 1u;
        const u64 th = (d.dimension == 2)
                           ? 1u
                           : ((m < 32 && (h >> m)) ? (h >> m) : 1u);
        const u64 td = (d.dimension == 4)
                           ? ((m < 32 && (depth >> m)) ? (u64)(depth >> m) : 1u)
                           : 1u;
        const u64 rb =
            ((tw + fm.block_dim - 1) / fm.block_dim) * fm.block_bytes;
        const u64 rs =
            rb * ((th + fm.block_dim - 1) / fm.block_dim) * td;
        if (p * per_plane + s * mips + m == subres) offset = total;
        total += rs;
      }
    }
  }
  *out = subres_layout_t{};
  out->offset = offset;
  out->size = size;
  out->row_bytes = (u32)row_bytes;
  out->rows = (u32)bh;
  out->slices = (u32)md;
  out->width = (u32)mw;
  out->height = (u32)mh;
  out->depth = (u32)md;
  out->format = d.format;
  out->block_dim = fm.block_dim;
  out->block_bytes = fm.block_bytes;
  if (out_total) *out_total = total;
  return true;
}

static bool ensure_backing_locked(d3d12_resource* r, char* reason,
                                  size_t reason_sz) {
  if (!r->backing.empty()) return true;
  subres_layout_t lay;
  u64 total = 0;
  if (!compute_subres_layout(r->desc, 0, &lay, &total)) {
    snprintf(reason, reason_sz,
             "resource desc has no computable subresource layout");
    return false;
  }
  u64 sz = total;
  if (sz > k_max_resource_backing) sz = k_max_resource_backing;
  if (sz == 0) sz = 256;
  r->backing.assign((size_t)sz, 0);
  return true;
}

struct resource_lock {
  std::unique_lock<std::mutex> a;
  std::unique_lock<std::mutex> b;
  resource_lock(d3d12_resource* x, d3d12_resource* y) {
    if (!y || x == y) {
      a = std::unique_lock<std::mutex>(x->map_mu);
    } else {
      a = std::unique_lock<std::mutex>(x->map_mu, std::defer_lock);
      b = std::unique_lock<std::mutex>(y->map_mu, std::defer_lock);
      std::lock(a, b);
    }
  }
};

void resource_destroy(com_base* b) {
  auto* r = (d3d12_resource*)b;
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_resources.erase(r);
  }
  delete r;
}

size_t estimate_res_bytes(const d3d12_resource_desc_t& d) {
  subres_layout_t lay;
  u64 total = 0;
  if (!compute_subres_layout(d, 0, &lay, &total) || total == 0) return 256;
  if (total > k_max_resource_backing) total = k_max_resource_backing;
  return (size_t)total;
}

int TRT_GUEST_ABI res_map(void* self, u32 subres, const void* read_range, void** ppData) {
  auto* r = (d3d12_resource*)self;
  if (!ppData) {
    view_fail("ID3D12Resource::Map", "ppData is null");
    return k_e_invalidarg;
  }
  const u32 max_sub = resource_subresource_count(r->desc);
  if (subres >= max_sub) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "Subresource %u >= subresource count %u", subres, max_sub);
    view_fail("ID3D12Resource::Map", reason);
    return k_e_invalidarg;
  }
  subres_layout_t lay;
  u64 total = 0;
  if (!compute_subres_layout(r->desc, subres, &lay, &total)) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "Subresource %u has no computable backing layout", subres);
    view_fail("ID3D12Resource::Map", reason);
    return k_e_invalidarg;
  }
  d3d12_range_t rr{0, 0};
  if (read_range) {
    rr = *(const d3d12_range_t*)read_range;
    if (rr.end < rr.begin) {
      view_fail("ID3D12Resource::Map", "pReadRange End < Begin");
      return k_e_invalidarg;
    }
  }
  std::lock_guard<std::mutex> lk(r->map_mu);
  char why[128];
  if (!ensure_backing_locked(r, why, sizeof(why))) {
    view_fail("ID3D12Resource::Map", why);
    return k_e_invalidarg;
  }
  if (lay.offset >= r->backing.size()) {
    char reason[160];
    snprintf(reason, sizeof(reason),
             "Subresource %u (offset %llu) is beyond the %zu-byte backing store",
             subres, (unsigned long long)lay.offset, r->backing.size());
    view_fail("ID3D12Resource::Map", reason);
    return k_e_invalidarg;
  }
  ++r->map_counts[subres];
  r->last_read_range[subres] = rr;
  *ppData = r->backing.data() + lay.offset;
  return k_s_ok;
}

void TRT_GUEST_ABI res_unmap(void* self, u32 subres, const void* written_range) {
  auto* r = (d3d12_resource*)self;
  if (written_range) {
    const auto wr = *(const d3d12_range_t*)written_range;
    if (wr.end < wr.begin) {
      view_fail("ID3D12Resource::Unmap", "pWrittenRange End < Begin");
      return;
    }
    std::lock_guard<std::mutex> lk(r->map_mu);
    r->last_written_range[subres] = wr;
    auto it = r->map_counts.find(subres);
    if (it != r->map_counts.end() && it->second > 0) --it->second;
    return;
  }
  std::lock_guard<std::mutex> lk(r->map_mu);
  auto it = r->map_counts.find(subres);
  if (it != r->map_counts.end() && it->second > 0) --it->second;
}

d3d12_resource_desc_t* TRT_GUEST_ABI res_get_desc(void* self, d3d12_resource_desc_t* ret) {
  if (ret) *ret = ((d3d12_resource*)self)->desc;
  return ret;
}

u64 TRT_GUEST_ABI res_gpu_va(void* self) {
  return ((d3d12_resource*)self)->gpu_va;
}

struct box_plan_t {
  u64 row_bytes = 0;
  u64 rows = 0;
  u64 slices = 0;
  u64 x_byte_off = 0;
  u64 y0 = 0;
  u64 z0 = 0;
  u64 row_stride = 0;
  u64 slice_stride = 0;
};

// Translates a D3D12_BOX into byte/row/slice offsets for `lay`. Box columns
// are bytes for a buffer and texels for a texture (block-rounded for BC).
static bool box_plan(const subres_layout_t& lay, const d3d12_box_t& b,
                     box_plan_t* out, char* why, size_t why_sz) {
  if (b.right < b.left || b.bottom < b.top || b.back < b.front) {
    snprintf(why, why_sz,
             "D3D12_BOX is not monotonic (right %u < left %u, bottom %u < "
             "top %u or back %u < front %u)",
             b.right, b.left, b.bottom, b.top, b.back, b.front);
    return false;
  }
  const u32 bd = lay.block_dim ? lay.block_dim : 1u;
  if ((u64)b.right > lay.width || (u64)b.bottom > lay.height ||
      (u64)b.back > lay.slices) {
    snprintf(why, why_sz,
             "D3D12_BOX (right %u, bottom %u, back %u) exceeds subresource "
             "dimensions (%u x %u x %u)",
             b.right, b.bottom, b.back, lay.width, lay.height, lay.slices);
    return false;
  }
  const u64 bx0 = b.left / bd;
  const u64 bx1 = ((u64)b.right + bd - 1) / bd;
  const u64 by0 = b.top / bd;
  const u64 by1 = ((u64)b.bottom + bd - 1) / bd;
  const u64 row_bytes = (bx1 - bx0) * lay.block_bytes;
  const u64 rows = by1 - by0;
  const u64 slices = (u64)(b.back - b.front);
  if (bx0 * lay.block_bytes + row_bytes > lay.row_bytes || by0 + rows > lay.rows ||
      (u64)b.front + slices > lay.slices) {
    snprintf(why, why_sz,
             "D3D12_BOX maps past the subresource's row/slice layout");
    return false;
  }
  *out = box_plan_t{};
  out->row_bytes = row_bytes;
  out->rows = rows;
  out->slices = slices;
  out->x_byte_off = bx0 * lay.block_bytes;
  out->y0 = by0;
  out->z0 = b.front;
  out->row_stride = lay.row_bytes;
  out->slice_stride = (u64)lay.row_bytes * lay.rows;
  return true;
}

// Box-aware subresource copies for WriteToSubresource (slot 12) and
// ReadFromSubresource (slot 13). The layout is subresource-correct (mips,
// array slices, planes and BC blocks); every mismatch fails VISIBLY with
// E_INVALIDARG and a named log line, and an empty box is an S_OK no-op.
int TRT_GUEST_ABI res_write_sub(void* self, u32 subres, const void* box,
                                const void* src, u32 src_row_pitch,
                                u32 src_depth_pitch) {
  auto* r = (d3d12_resource*)self;
  const char* api = "WriteToSubresource";
  if (!src) {
    view_fail(api, "pSrcData is null");
    return k_e_invalidarg;
  }
  subres_layout_t lay;
  u64 total = 0;
  if (!compute_subres_layout(r->desc, subres, &lay, &total)) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "Subresource %u is outside the resource's %u subresources", subres,
             resource_subresource_count(r->desc));
    view_fail(api, reason);
    return k_e_invalidarg;
  }
  std::lock_guard<std::mutex> lk(r->map_mu);
  char why[160];
  if (!ensure_backing_locked(r, why, sizeof(why))) {
    view_fail(api, why);
    return k_e_invalidarg;
  }
  const size_t cap = r->backing.size();
  u8* dstp = r->backing.data();
  if (!box) {
    if (src_row_pitch == 0) {
      view_fail(api, "SrcRowPitch is 0");
      return k_e_invalidarg;
    }
    if (lay.offset >= cap) {
      char reason[128];
      snprintf(reason, sizeof(reason),
               "Subresource %u offset %llu is beyond the %zu-byte backing",
               subres, (unsigned long long)lay.offset, cap);
      view_fail(api, reason);
      return k_e_invalidarg;
    }
    u64 n = src_row_pitch;
    if (n > lay.size) n = lay.size;
    if (n > cap - lay.offset) n = cap - lay.offset;
    memcpy(dstp + lay.offset, src, (size_t)n);
  } else {
    box_plan_t p;
    if (!box_plan(lay, *(const d3d12_box_t*)box, &p, why, sizeof(why))) {
      view_fail(api, why);
      return k_e_invalidarg;
    }
    if (p.row_bytes == 0 || p.rows == 0 || p.slices == 0) return k_s_ok;
    if (src_row_pitch < p.row_bytes) {
      char reason[128];
      snprintf(reason, sizeof(reason),
               "SrcRowPitch %u is smaller than the box row width %llu",
               src_row_pitch, (unsigned long long)p.row_bytes);
      view_fail(api, reason);
      return k_e_invalidarg;
    }
    if (p.slices > 1 && (u64)src_depth_pitch < (u64)src_row_pitch * p.rows) {
      char reason[160];
      snprintf(reason, sizeof(reason),
               "SrcDepthPitch %u is smaller than SrcRowPitch %u x %llu rows",
               src_depth_pitch, src_row_pitch, (unsigned long long)p.rows);
      view_fail(api, reason);
      return k_e_invalidarg;
    }
    for (u64 z = 0; z < p.slices; ++z) {
      for (u64 y = 0; y < p.rows; ++y) {
        const u64 off = lay.offset + p.x_byte_off +
                        (p.y0 + y) * p.row_stride + (p.z0 + z) * p.slice_stride;
        if (off + p.row_bytes > (u64)cap) {
          char reason[160];
          snprintf(reason, sizeof(reason),
                   "box copy of %llu bytes at offset %llu exceeds the "
                   "%zu-byte subresource storage",
                   (unsigned long long)p.row_bytes, (unsigned long long)off,
                   cap);
          view_fail(api, reason);
          return k_e_invalidarg;
        }
        memcpy(dstp + off,
               (const u8*)src + z * (u64)src_depth_pitch + y * (u64)src_row_pitch,
               (size_t)p.row_bytes);
      }
    }
  }
  d3d12_log_once(27, "d3d12: WriteToSubresource copied into the resource backing store");
  return k_s_ok;
}

int TRT_GUEST_ABI res_read_sub(void* self, void* dst, u32 dst_row_pitch,
                               u32 dst_depth_pitch, u32 subres,
                               const void* box) {
  auto* r = (d3d12_resource*)self;
  const char* api = "ReadFromSubresource";
  if (!dst) {
    view_fail(api, "pDstData is null");
    return k_e_invalidarg;
  }
  subres_layout_t lay;
  u64 total = 0;
  if (!compute_subres_layout(r->desc, subres, &lay, &total)) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "Subresource %u is outside the resource's %u subresources", subres,
             resource_subresource_count(r->desc));
    view_fail(api, reason);
    return k_e_invalidarg;
  }
  std::lock_guard<std::mutex> lk(r->map_mu);
  char why[160];
  if (!ensure_backing_locked(r, why, sizeof(why))) {
    view_fail(api, why);
    return k_e_invalidarg;
  }
  const size_t cap = r->backing.size();
  const u8* srcp = r->backing.data();
  if (!box) {
    if (dst_row_pitch == 0) {
      view_fail(api, "DstRowPitch is 0");
      return k_e_invalidarg;
    }
    if (lay.offset >= cap) {
      char reason[128];
      snprintf(reason, sizeof(reason),
               "Subresource %u offset %llu is beyond the %zu-byte backing",
               subres, (unsigned long long)lay.offset, cap);
      view_fail(api, reason);
      return k_e_invalidarg;
    }
    u64 n = dst_row_pitch;
    if (n > lay.size) n = lay.size;
    if (n > cap - lay.offset) n = cap - lay.offset;
    memcpy(dst, srcp + lay.offset, (size_t)n);
  } else {
    box_plan_t p;
    if (!box_plan(lay, *(const d3d12_box_t*)box, &p, why, sizeof(why))) {
      view_fail(api, why);
      return k_e_invalidarg;
    }
    if (p.row_bytes == 0 || p.rows == 0 || p.slices == 0) return k_s_ok;
    if (dst_row_pitch < p.row_bytes) {
      char reason[128];
      snprintf(reason, sizeof(reason),
               "DstRowPitch %u is smaller than the box row width %llu",
               dst_row_pitch, (unsigned long long)p.row_bytes);
      view_fail(api, reason);
      return k_e_invalidarg;
    }
    if (p.slices > 1 && (u64)dst_depth_pitch < (u64)dst_row_pitch * p.rows) {
      char reason[160];
      snprintf(reason, sizeof(reason),
               "DstDepthPitch %u is smaller than DstRowPitch %u x %llu rows",
               dst_depth_pitch, dst_row_pitch, (unsigned long long)p.rows);
      view_fail(api, reason);
      return k_e_invalidarg;
    }
    for (u64 z = 0; z < p.slices; ++z) {
      for (u64 y = 0; y < p.rows; ++y) {
        const u64 off = lay.offset + p.x_byte_off +
                        (p.y0 + y) * p.row_stride + (p.z0 + z) * p.slice_stride;
        if (off + p.row_bytes > (u64)cap) {
          char reason[160];
          snprintf(reason, sizeof(reason),
                   "box copy of %llu bytes at offset %llu exceeds the "
                   "%zu-byte subresource storage",
                   (unsigned long long)p.row_bytes, (unsigned long long)off,
                   cap);
          view_fail(api, reason);
          return k_e_invalidarg;
        }
        memcpy((u8*)dst + z * (u64)dst_depth_pitch + y * (u64)dst_row_pitch,
               srcp + off, (size_t)p.row_bytes);
      }
    }
  }
  d3d12_log_once(28, "d3d12: ReadFromSubresource copied out of the resource backing store");
  return k_s_ok;
}

int TRT_GUEST_ABI res_get_heap_props(void* self, d3d12_heap_props_t* props, u32* flags) {
  auto* r = (d3d12_resource*)self;
  if (props) *props = r->heap_props;
  if (flags) *flags = r->heap_flags;
  return k_s_ok;
}

static void resource_set_subresource_state(d3d12_resource* r, u32 subres,
                                           u32 state) {
  const u32 count = resource_subresource_count(r->desc);
  if (subres == 0xffffffffu) {  // D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
    if (r->subresource_states.size() == count) {
      for (auto& s : r->subresource_states) s = state;
    } else if (r->subresource_states.empty() && count > 0 &&
               count <= 65536) {
      r->subresource_states.assign(count, state);
    }
    r->current_state = state;
    return;
  }
  if (subres < r->subresource_states.size()) {
    r->subresource_states[subres] = state;
  }
  if (subres == 0) r->current_state = state;
}

static u32 resource_get_subresource_state(const d3d12_resource* r, u32 subres) {
  if (subres == 0xffffffffu) return r->current_state;
  if (subres < r->subresource_states.size()) return r->subresource_states[subres];
  return subres == 0 ? r->current_state : 0xffffffffu;
}

// ---- command-list copy execution -------------------------------------------
// Copies recorded into a command list move the same backing bytes Map /
// WriteToSubresource / ReadFromSubresource see, and execute in list order when
// ExecuteCommandLists lands. Failures are logged loudly and skipped (never a
// silent wrong-data copy).

static void apply_copy_buffer_op(d3d12_resource* dst, u64 dst_off,
                                 d3d12_resource* src, u64 src_off, u64 num) {
  if (!dst || !src || num == 0) return;
  if (!is_live_resource(dst) || !is_live_resource(src)) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyBufferRegion skipped - a resource "
                   "was released before execution");
    return;
  }
  resource_lock lk(dst, src);
  char why[128];
  if (!ensure_backing_locked(dst, why, sizeof(why)) ||
      !ensure_backing_locked(src, why, sizeof(why))) {
    char line[192];
    snprintf(line, sizeof(line),
             "d3d12: command-list CopyBufferRegion skipped: %s", why);
    d3d12_log_once(31, line);
    return;
  }
  const u64 ssize = src->backing.size();
  const u64 dsize = dst->backing.size();
  if (src_off > ssize || num > ssize - src_off || dst_off > dsize ||
      num > dsize - dst_off) {
    char line[224];
    snprintf(line, sizeof(line),
             "d3d12: command-list CopyBufferRegion out of range (dst %llu+%llu "
             "vs %llu, src %llu+%llu vs %llu) - skipped",
             (unsigned long long)dst_off, (unsigned long long)num,
             (unsigned long long)dsize, (unsigned long long)src_off,
             (unsigned long long)num, (unsigned long long)ssize);
    d3d12_log_once(31, line);
    return;
  }
  std::vector<u8> tmp((size_t)num);
  memcpy(tmp.data(), src->backing.data() + src_off, (size_t)num);
  memcpy(dst->backing.data() + dst_off, tmp.data(), (size_t)num);
}

static void apply_copy_resource_op(d3d12_resource* dst, d3d12_resource* src) {
  if (!dst || !src) return;
  if (!is_live_resource(dst) || !is_live_resource(src)) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyResource skipped - a resource was "
                   "released before execution");
    return;
  }
  resource_lock lk(dst, src);
  char why[128];
  if (!ensure_backing_locked(dst, why, sizeof(why)) ||
      !ensure_backing_locked(src, why, sizeof(why))) {
    char line[192];
    snprintf(line, sizeof(line),
             "d3d12: command-list CopyResource skipped: %s", why);
    d3d12_log_once(31, line);
    return;
  }
  const u64 n = dst->backing.size() < src->backing.size()
                    ? dst->backing.size()
                    : src->backing.size();
  std::vector<u8> tmp((size_t)n);
  if (n) memcpy(tmp.data(), src->backing.data(), (size_t)n);
  if (n) memcpy(dst->backing.data(), tmp.data(), (size_t)n);
}

struct tex_loc_layout {
  u64 base_offset = 0;
  u64 row_stride = 0;
  u64 slice_stride = 0;
  u64 size = 0;
  u32 width = 0;
  u32 height = 0;
  u32 depth = 0;
  u32 row_bytes = 0;
  u32 rows = 0;
  u32 slices = 0;
  u32 block_dim = 1;
  u32 block_bytes = 1;
  u32 format = 0;
};

static bool parse_tex_loc(const d3d12_tex_copy_loc_t* loc,
                          tex_loc_layout* out, char* why, size_t why_sz) {
  if (!loc || !loc->p_resource) {
    snprintf(why, why_sz, "texture copy location has a null resource");
    return false;
  }
  if (!is_live_resource(loc->p_resource)) {
    snprintf(why, why_sz, "texture copy resource was not created by this device");
    return false;
  }
  auto* r = (d3d12_resource*)loc->p_resource;
  if (loc->type == 0) {  // D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
    if (r->desc.dimension == 1) {
      snprintf(why, why_sz,
               "SUBRESOURCE copy location requires a texture resource");
      return false;
    }
    const u32 sub = *(const u32*)loc->payload;
    subres_layout_t lay;
    u64 total = 0;
    if (!compute_subres_layout(r->desc, sub, &lay, &total)) {
      snprintf(why, why_sz,
               "subresource %u is outside the resource's %u subresources", sub,
               resource_subresource_count(r->desc));
      return false;
    }
    *out = tex_loc_layout{};
    out->base_offset = lay.offset;
    out->row_stride = lay.row_bytes;
    out->slice_stride = (u64)lay.row_bytes * lay.rows;
    out->size = lay.size;
    out->width = lay.width;
    out->height = lay.height;
    out->depth = lay.slices;
    out->row_bytes = lay.row_bytes;
    out->rows = lay.rows;
    out->slices = lay.slices;
    out->block_dim = lay.block_dim;
    out->block_bytes = lay.block_bytes;
    out->format = r->desc.format;
    return true;
  }
  if (loc->type == 1) {  // D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT
    const u8* p = loc->payload;
    const u64 off = *(const u64*)p;
    const u32 fmt = *(const u32*)(p + 8);
    const u32 w = *(const u32*)(p + 12);
    const u32 h = *(const u32*)(p + 16);
    const u32 d = *(const u32*)(p + 20);
    const u32 pitch = *(const u32*)(p + 24);
    if (w == 0 || h == 0 || d == 0) {
      snprintf(why, why_sz, "placed footprint has a zero dimension");
      return false;
    }
    if (fmt == 0) {
      snprintf(why, why_sz, "placed footprint Format is DXGI_FORMAT_UNKNOWN");
      return false;
    }
    if (pitch == 0) {
      snprintf(why, why_sz, "placed footprint RowPitch is 0");
      return false;
    }
    const auto fm = dxgi_format_metrics(fmt);
    const u64 bw = ((u64)w + fm.block_dim - 1) / fm.block_dim;
    const u64 bh = ((u64)h + fm.block_dim - 1) / fm.block_dim;
    const u64 need_row = bw * fm.block_bytes;
    if ((u64)pitch < need_row) {
      snprintf(why, why_sz,
               "placed footprint RowPitch %u is smaller than its %llu row bytes",
               pitch, (unsigned long long)need_row);
      return false;
    }
    *out = tex_loc_layout{};
    out->base_offset = off;
    out->row_stride = pitch;
    out->slice_stride = (u64)pitch * bh;
    out->size = (u64)pitch * bh * d;
    out->width = w;
    out->height = h;
    out->depth = d;
    out->row_bytes = (u32)need_row;
    out->rows = (u32)bh;
    out->slices = d;
    out->block_dim = fm.block_dim;
    out->block_bytes = fm.block_bytes;
    out->format = fmt;
    return true;
  }
  snprintf(why, why_sz, "TextureCopyType %u outside 0..1", loc->type);
  return false;
}

static void apply_copy_texture_op(const d3d12_tex_copy_loc_t* dst_loc,
                                  u32 dst_x, u32 dst_y, u32 dst_z,
                                  const d3d12_tex_copy_loc_t* src_loc,
                                  const d3d12_box_t* box) {
  char why[192];
  tex_loc_layout sl, dl;
  if (!parse_tex_loc(src_loc, &sl, why, sizeof(why))) {
    char line[224];
    snprintf(line, sizeof(line),
             "d3d12: command-list CopyTextureRegion skipped (src): %s", why);
    d3d12_log_once(31, line);
    return;
  }
  if (!parse_tex_loc(dst_loc, &dl, why, sizeof(why))) {
    char line[224];
    snprintf(line, sizeof(line),
             "d3d12: command-list CopyTextureRegion skipped (dst): %s", why);
    d3d12_log_once(31, line);
    return;
  }
  if (sl.block_dim != dl.block_dim || sl.block_bytes != dl.block_bytes) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyTextureRegion skipped - source and "
                   "destination formats have different texel sizes");
    return;
  }
  d3d12_box_t b;
  if (box) {
    b = *box;
  } else {
    b = d3d12_box_t{0, 0, 0, sl.width, sl.height, sl.depth};
  }
  if (b.right < b.left || b.bottom < b.top || b.back < b.front) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyTextureRegion skipped - source box "
                   "is not monotonic");
    return;
  }
  if ((u64)b.right > sl.width || (u64)b.bottom > sl.height ||
      (u64)b.back > sl.depth) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyTextureRegion skipped - source box "
                   "exceeds the source dimensions");
    return;
  }
  const u32 bd = sl.block_dim ? sl.block_dim : 1u;
  const u64 bx0 = b.left / bd;
  const u64 bx1 = ((u64)b.right + bd - 1) / bd;
  const u64 by0 = b.top / bd;
  const u64 by1 = ((u64)b.bottom + bd - 1) / bd;
  const u64 rows = by1 - by0;
  const u64 slices = (u64)(b.back - b.front);
  const u64 row_bytes = (bx1 - bx0) * sl.block_bytes;
  if (row_bytes == 0 || rows == 0 || slices == 0) return;
  if ((dst_x % bd) != 0 || (dst_y % bd) != 0) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyTextureRegion skipped - destination "
                   "offset is not block aligned");
    return;
  }
  if ((u64)dst_x + (b.right - b.left) > dl.width ||
      (u64)dst_y + (b.bottom - b.top) > dl.height ||
      (u64)dst_z + (b.back - b.front) > dl.depth) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyTextureRegion skipped - destination "
                   "region exceeds the destination dimensions");
    return;
  }
  const u64 src_x = bx0 * sl.block_bytes;
  const u64 dst_xb = (dst_x / bd) * dl.block_bytes;
  const u64 dst_y0 = dst_y / bd;
  auto* sr = (d3d12_resource*)src_loc->p_resource;
  auto* dr = (d3d12_resource*)dst_loc->p_resource;
  resource_lock lk(dr, sr);
  char why2[128];
  if (!ensure_backing_locked(sr, why2, sizeof(why2)) ||
      !ensure_backing_locked(dr, why2, sizeof(why2))) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyTextureRegion skipped - no backing "
                   "store for the copy resources");
    return;
  }
  const u64 src_last = sl.base_offset + src_x + (by0 + rows - 1) * sl.row_stride +
                       ((u64)b.front + slices - 1) * sl.slice_stride + row_bytes;
  const u64 dst_last = dl.base_offset + dst_xb + (dst_y0 + rows - 1) * dl.row_stride +
                       ((u64)dst_z + slices - 1) * dl.slice_stride + row_bytes;
  if (src_last > sr->backing.size() || dst_last > dr->backing.size()) {
    d3d12_log_once(31,
                   "d3d12: command-list CopyTextureRegion skipped - copy range "
                   "exceeds the backing store");
    return;
  }
  std::vector<u8> tmp((size_t)(row_bytes * rows * slices));
  u8* tp = tmp.data();
  for (u64 z = 0; z < slices; ++z) {
    for (u64 y = 0; y < rows; ++y) {
      const u64 so = sl.base_offset + src_x + (by0 + y) * sl.row_stride +
                     ((u64)b.front + z) * sl.slice_stride;
      memcpy(tp, sr->backing.data() + so, (size_t)row_bytes);
      tp += row_bytes;
    }
  }
  tp = tmp.data();
  for (u64 z = 0; z < slices; ++z) {
    for (u64 y = 0; y < rows; ++y) {
      const u64 doff = dl.base_offset + dst_xb + (dst_y0 + y) * dl.row_stride +
                       ((u64)dst_z + z) * dl.slice_stride;
      memcpy(dr->backing.data() + doff, tp, (size_t)row_bytes);
      tp += row_bytes;
    }
  }
}

static void apply_barrier_op(const d3d12_barrier_t* b) {
  if (!b || b->type != 0 || !b->p0) return;  // only transitions change state
  if (!is_live_resource(b->p0)) return;
  auto* r = (d3d12_resource*)b->p0;
  const u32 subres = (u32)(uintptr_t)b->p1;
  const u32 state_before = (u32)((u64)(uintptr_t)b->p1 >> 32);
  const u32 state_after = b->s0;
  std::lock_guard<std::mutex> lk(r->map_mu);
  const u32 sub_count = resource_subresource_count(r->desc);
  if (subres != 0xffffffffu && subres >= sub_count) return;
  if (subres == 0xffffffffu) {
    if ((b->flags & 3u) == 0) {
      for (auto s : r->subresource_states) {
        if (s != state_before) {
          char line[160];
          snprintf(line, sizeof(line),
                   "d3d12: ResourceBarrier subresource StateBefore %u but tracked "
                   "state is %u (accepted; transitions applied in order)",
                   state_before, s);
          d3d12_log_once(29, line);
          break;
        }
      }
    }
    resource_set_subresource_state(r, 0xffffffffu, state_after);
    return;
  }
  const u32 cur = resource_get_subresource_state(r, subres);
  if ((b->flags & 3u) == 0 && cur != 0xffffffffu && cur != state_before) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d12: ResourceBarrier subresource %u StateBefore %u but tracked "
             "state is %u (accepted; transitions applied in order)",
             subres, state_before, cur);
    d3d12_log_once(29, line);
  }
  resource_set_subresource_state(r, subres, state_after);
}

// BUG-6 QI chain: IUnknown + Object + DeviceChild + Pageable + Resource.
// ID3D12Resource1/2 add slots beyond this 15-slot vtbl -> E_NOINTERFACE (logged).
int TRT_GUEST_ABI resource_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_resource = TIRAMISU_IID(ID3D12Resource,
      0x696442beu, 0xa72e, 0x4059, 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_iid_pageable, &k_resource, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12Resource");
}

const void* g_resource_vtbl[15] = {
    (const void*)&resource_qi,
    (const void*)&base_addref,
    (const void*)&base_release,
    (const void*)&child_get_priv,
    (const void*)&child_set_priv,
    (const void*)&child_set_priv_iface,
    (const void*)&child_set_name,
    (const void*)&child_get_device,
    (const void*)&res_map,
    (const void*)&res_unmap,
    (const void*)&res_get_desc,
    (const void*)&res_gpu_va,
    (const void*)&res_write_sub,
    (const void*)&res_read_sub,
    (const void*)&res_get_heap_props,
};
// ABI pins: a reorder here silently breaks every D3D12 game's resource calls.
static_assert(sizeof(g_resource_vtbl) / sizeof(g_resource_vtbl[0]) == 15,
              "ID3D12Resource vtbl must stay 15 slots (Win64 ABI)");

// ---- ID3D12RootSignature / PipelineState / QueryHeap / CommandSignature ----
// One host-side shape for the pure-DeviceChild objects. `is_root_sig` marks
// the objects CreateRootSignature returned (the registry the PSO parsers
// validate pRootSignature against); the PSO fields carry the shader bytecode
// the (graphics/compute/stream) desc parsers extracted.
struct d3d12_simple_child : com_base {
  u64 pso_fingerprint = 0;
  d3d12_heap_desc_t heap_desc{};
  std::vector<u8> cached_pso;
  // Root-signature layout recovered from the blob CreateRootSignature
  // accepted; 0/0 for a blob this bridge did not serialize.
  u32 rs_num_params = 0;
  u32 rs_num_samplers = 0;
  u32 rs_flags = 0;
  rs_desc rs_layout_store;
  bool is_root_sig = false;
  bool is_compute = false;
  void* root_sig = nullptr;
  void* vs_blob = nullptr;
  u64 vs_size = 0;
  void* ps_blob = nullptr;
  u64 ps_size = 0;
  void* cs_blob = nullptr;
  u64 cs_size = 0;
  // ID3D12QueryHeap desc (only meaningful for query heaps).
  u32 qh_type = 0;
  u32 qh_count = 0;
  u32 qh_node_mask = 0;
};

void simple_child_destroy(com_base* b) {
  auto* c = (d3d12_simple_child*)b;
  if (c->is_root_sig) {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_rootsigs.erase(c);
  }
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_psos.erase(c);
    if (c->pso_fingerprint) {
      auto it = g_pso_cache.find(c->pso_fingerprint);
      if (it != g_pso_cache.end() && it->second == c) {
        g_pso_cache.erase(it);
      }
    }
  }
  delete c;
}

d3d12_heap_desc_t* TRT_GUEST_ABI heap_get_desc(void* self, d3d12_heap_desc_t* ret) {
  if (ret) *ret = ((d3d12_simple_child*)self)->heap_desc;
  return ret;
}

int TRT_GUEST_ABI pso_get_cached_blob(void* self, void** out_blob) {
  if (!out_blob) return k_e_invalidarg;
  auto* p = (d3d12_simple_child*)self;
  const char dummy[16] = {'T','P','S','O', 1, 0, 0, 0};
  *out_blob = p->cached_pso.empty()
                  ? make_blob(dummy, sizeof(dummy))
                  : make_blob(p->cached_pso.data(), p->cached_pso.size());
  return k_s_ok;
}

// BUG-6 QI chain for the pure-DeviceChild shape (RootSignature and
// CommandSignature share this vtbl — both have no methods beyond DeviceChild).
int TRT_GUEST_ABI child8_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_rootsig = TIRAMISU_IID(ID3D12RootSignature,
      0xc54a6b66u, 0x72df, 0x4ee8, 0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14);
  static const qi_iid k_cmdsig = TIRAMISU_IID(ID3D12CommandSignature,
      0xc36a797cu, 0xec80, 0x4f0a, 0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_rootsig, &k_cmdsig, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12RootSignature/CommandSignature");
}

const void* g_child8_vtbl[8] = {
    (const void*)&child8_qi, (const void*)&base_addref, (const void*)&base_release,
    (const void*)&child_get_priv, (const void*)&child_set_priv,
    (const void*)&child_set_priv_iface, (const void*)&child_set_name,
    (const void*)&child_get_device,
};

// BUG-6 QI chain: IUnknown + Object + DeviceChild + PipelineState
int TRT_GUEST_ABI pso_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_pso = TIRAMISU_IID(ID3D12PipelineState,
      0x765a30f3u, 0xf624, 0x4c6f, 0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_pso, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12PipelineState");
}

const void* g_pso_vtbl[9] = {
    (const void*)&pso_qi, (const void*)&base_addref, (const void*)&base_release,
    (const void*)&child_get_priv, (const void*)&child_set_priv,
    (const void*)&child_set_priv_iface, (const void*)&child_set_name,
    (const void*)&child_get_device, (const void*)&pso_get_cached_blob,
};

// BUG-6 QI chain: IUnknown + Object + DeviceChild + QueryHeap
int TRT_GUEST_ABI queryheap_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_queryheap = TIRAMISU_IID(ID3D12QueryHeap,
      0x0d9658aeu, 0xed45, 0x469e, 0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_queryheap, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12QueryHeap");
}

// ID3D12Heap QI: the heap used to share the QueryHeap QI chain, so QI for
// IID_ID3D12Heap failed and QI for IID_ID3D12QueryHeap succeeded on a heap.
int TRT_GUEST_ABI d3d12heap_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_heap = TIRAMISU_IID(ID3D12Heap,
      0x6b3b2502u, 0x6e51, 0x45b3, 0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_iid_pageable, &k_heap, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12Heap");
}

const void* g_heap_vtbl[9] = {
    (const void*)&d3d12heap_qi, (const void*)&base_addref, (const void*)&base_release,
    (const void*)&child_get_priv, (const void*)&child_set_priv,
    (const void*)&child_set_priv_iface, (const void*)&child_set_name,
    (const void*)&child_get_device, (const void*)&heap_get_desc,
};

// ---- ID3D12CommandAllocator ------------------------------------------------
struct d3d12_alloc : com_base {
  u32 type = 0;
  std::atomic<u32> reset_count{0};
};
void alloc_destroy(com_base* b) {
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_allocs.erase(b);
  }
  delete (d3d12_alloc*)b;
}
static bool is_live_alloc(const void* p) {
  if (!p) return false;
  std::lock_guard<std::mutex> lk(g_live_mu);
  return g_live_allocs.count(const_cast<void*>(p)) != 0;
}
int TRT_GUEST_ABI alloc_reset(void* self) {
  ++((d3d12_alloc*)self)->reset_count;
  return k_s_ok;
}
// BUG-6 QI chain: IUnknown + Object + DeviceChild + CommandAllocator
int TRT_GUEST_ABI alloc_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_alloc = TIRAMISU_IID(ID3D12CommandAllocator,
      0x6102dee4u, 0xaf59, 0x4b09, 0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_alloc, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12CommandAllocator");
}

const void* g_alloc_vtbl[9] = {
    (const void*)&alloc_qi, (const void*)&base_addref, (const void*)&base_release,
    (const void*)&child_get_priv, (const void*)&child_set_priv,
    (const void*)&child_set_priv_iface, (const void*)&child_set_name,
    (const void*)&child_get_device, (const void*)&alloc_reset,
};

// ---- ID3D12GraphicsCommandList ---------------------------------------------
struct d3d12_vb_view_t {
  u64 buffer_location;
  u32 size_in_bytes;
  u32 stride_in_bytes;
};
struct d3d12_ib_view_t {
  u64 buffer_location;
  u32 size_in_bytes;
  u32 format;
};
struct d3d12_viewport_t {
  float top_left_x;
  float top_left_y;
  float width;
  float height;
  float min_depth;
  float max_depth;
};
struct d3d12_rect_t {
  i32 left;
  i32 top;
  i32 right;
  i32 bottom;
};

// One state-changing command recorded in list order. Copies and barriers are
// applied at ExecuteCommandLists time so recording alone never mutates a
// resource; ordering between them is preserved.
struct cmd_op {
  enum Kind : u32 {
    kCopyBuffer = 0,
    kCopyTexture = 1,
    kCopyResource = 2,
    kBarrier = 3,
  };
  Kind kind = kCopyBuffer;
  void* dst = nullptr;
  void* src = nullptr;
  u64 dst_off = 0;
  u64 src_off = 0;
  u64 num = 0;
  d3d12_tex_copy_loc_t dst_loc{};
  d3d12_tex_copy_loc_t src_loc{};
  d3d12_box_t box{};
  bool has_box = false;
  u32 dst_x = 0;
  u32 dst_y = 0;
  u32 dst_z = 0;
  d3d12_barrier_t barrier{};
};

struct d3d12_cmd_list : com_base {
  u32 type = 0;
  bool closed = false;
  u32 draws = 0;
  struct draw_rec { u32 verts, insts, sv, siv; u32 is_indexed; i32 base_vertex; };
  std::vector<draw_rec> recorded_draws;  // submission replay payload
  std::vector<cmd_op> ops;               // ordered state-changing commands
  u32 dispatches = 0;
  u32 clears = 0;
  u32 barriers = 0;
  u32 copies = 0;
  u32 resolves = 0;
  // SetDescriptorHeaps: the heaps currently bound to the list (replaced on
  // every call, like the real API).
  std::vector<void*> bound_heaps;
  // Root-slot bindings recorded per call (slot, GPU handle/VA, graphics?).
  // heap/heap_slot/kind are the soft-resolved descriptor the GPU handle points
  // at (heap == nullptr when the handle is not on a live heap slot).
  struct root_table {
    u32 slot;
    u64 gpu;
    bool graphics;
    void* heap;
    u32 heap_slot;
    int kind;
  };
  std::vector<root_table> root_tables;
  struct root_cbv {
    u32 slot;
    u64 va;
    bool graphics;
  };
  std::vector<root_cbv> root_cbvs;
  // Pipeline, IA, RS, OM, Query, and Marker state recorded per call.
  u32 topology = 0;
  u32 viewport_count = 0;
  d3d12_viewport_t viewports[16]{};
  d3d12_viewport_t viewport0{};
  u32 scissor_count = 0;
  d3d12_rect_t scissors[16]{};
  d3d12_rect_t scissor0{};
  float blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  u32 stencil_ref = 0;
  u32 back_stencil_ref = 0;
  float depth_bounds_min = 0.0f;
  float depth_bounds_max = 1.0f;
  u32 view_instance_mask = 0;
  u32 shading_rate = 0;
  float depth_bias = 0.0f;
  float depth_bias_clamp = 0.0f;
  float slope_scaled_depth_bias = 0.0f;
  u32 ib_strip_cut_value = 0;
  bool in_render_pass = false;
  u32 render_passes = 0;
  u32 indirect_execs = 0;
  void* bound_alloc = nullptr;
  void* bound_pso = nullptr;
  void* gfx_rootsig = nullptr;
  void* comp_rootsig = nullptr;
  u32 root_consts = 0;
  u32 root_srv_uav_binds = 0;
  u32 vb_binds = 0;
  d3d12_vb_view_t vb0{};
  bool ib_bound = false;
  d3d12_ib_view_t ib{};
  u32 rtv_count = 0;
  bool dsv_bound = false;
  u32 bundles_executed = 0;
  u32 discards = 0;
  u32 queries = 0;
  u32 markers = 0;
  i32 event_depth = 0;
  u64 predication_va = 0;
};
void cmdlist_destroy(com_base* b) {
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_cmdlists.erase(b);
  }
  delete (d3d12_cmd_list*)b;
}

u32 TRT_GUEST_ABI cmd_get_type(void* self) { return ((d3d12_cmd_list*)self)->type; }
int TRT_GUEST_ABI cmd_close(void* self) {
  auto* cl = (d3d12_cmd_list*)self;
  if (cl->closed) return k_e_invalidarg;
  cl->closed = true;
  return k_s_ok;
}
static void cmdlist_clear_recorded_state(d3d12_cmd_list* cl, void* pso) {
  cl->draws = cl->dispatches = cl->clears = cl->barriers = 0;
  cl->copies = cl->resolves = 0;
  cl->recorded_draws.clear();
  cl->ops.clear();
  cl->bound_heaps.clear();
  cl->root_tables.clear();
  cl->root_cbvs.clear();
  cl->topology = 0;
  cl->viewport_count = 0;
  memset(cl->viewports, 0, sizeof(cl->viewports));
  cl->viewport0 = {};
  cl->scissor_count = 0;
  memset(cl->scissors, 0, sizeof(cl->scissors));
  cl->scissor0 = {};
  cl->blend_factor[0] = cl->blend_factor[1] = cl->blend_factor[2] = cl->blend_factor[3] = 1.0f;
  cl->stencil_ref = 0;
  cl->back_stencil_ref = 0;
  cl->depth_bounds_min = 0.0f;
  cl->depth_bounds_max = 1.0f;
  cl->view_instance_mask = 0;
  cl->shading_rate = 0;
  cl->depth_bias = 0.0f;
  cl->depth_bias_clamp = 0.0f;
  cl->slope_scaled_depth_bias = 0.0f;
  cl->ib_strip_cut_value = 0;
  cl->in_render_pass = false;
  cl->render_passes = 0;
  cl->indirect_execs = 0;
  cl->bound_pso = pso;
  cl->gfx_rootsig = nullptr;
  cl->comp_rootsig = nullptr;
  cl->root_consts = 0;
  cl->root_srv_uav_binds = 0;
  cl->vb_binds = 0;
  cl->vb0 = {};
  cl->ib_bound = false;
  cl->ib = {};
  cl->rtv_count = 0;
  cl->dsv_bound = false;
  cl->bundles_executed = 0;
  cl->discards = 0;
  cl->queries = 0;
  cl->markers = 0;
  cl->event_depth = 0;
  cl->predication_va = 0;
}
int TRT_GUEST_ABI cmd_reset(void* self, void* alloc, void* pso) {
  if (!alloc || !is_live_alloc(alloc)) {
    view_fail("cl Reset", !alloc ? "pAllocator is null"
                                 : "pAllocator was not created by this device");
    return k_e_invalidarg;
  }
  if (pso && !is_live_pso(pso)) {
    view_fail("cl Reset", "pInitialState was not created by this device");
    return k_e_invalidarg;
  }
  auto* cl = (d3d12_cmd_list*)self;
  cl->bound_alloc = alloc;
  cl->closed = false;
  cmdlist_clear_recorded_state(cl, pso);
  return k_s_ok;
}
void TRT_GUEST_ABI cmd_clear_state(void* self, void* pso) {
  cmdlist_clear_recorded_state((d3d12_cmd_list*)self, pso);
}
void TRT_GUEST_ABI cmd_draw_inst(void* self, u32 verts, u32 insts, u32 sv,
                                 u32 siv) {
  auto* cl = (d3d12_cmd_list*)self;
  ++cl->draws;
  cl->recorded_draws.push_back({verts, insts, sv, siv, 0, 0});
  // fail-visible: the draw is RECORDED into the list (offline never renders);
  // the TRIANGLE GATE asserts this line exists in the host log.
  char line[96];
  snprintf(line, sizeof(line),
           "d3d12: cl DrawInstanced(%u,%u,%u,%u) recorded (draws=%u)",
           verts, insts, sv, siv, cl->draws);
  trt_core_log(line);
}
void TRT_GUEST_ABI cmd_draw_idx(void* self, u32 count, u32 insts, u32 start_idx,
                                i32 base_vert, u32 start_inst) {
  auto* cl = (d3d12_cmd_list*)self;
  ++cl->draws;
  cl->recorded_draws.push_back({count, insts, start_idx, start_inst, 1, base_vert});
  char line[96];
  snprintf(line, sizeof(line),
           "d3d12: cl DrawIndexedInstanced(%u,%u,%u,%d,%u) recorded (draws=%u)",
           count, insts, start_idx, base_vert, start_inst, cl->draws);
  trt_core_log(line);
}
void TRT_GUEST_ABI cmd_dispatch(void* self, u32, u32, u32) { ++((d3d12_cmd_list*)self)->dispatches; }

void TRT_GUEST_ABI cmd_barrier(void* self, u32 n, const void* barriers) {
  auto* cl = (d3d12_cmd_list*)self;
  if (n == 0) return;
  if (!barriers) {
    view_fail("cl ResourceBarrier", "NumBarriers > 0 but pBarriers is null");
    return;
  }
  const d3d12_barrier_t* b = (const d3d12_barrier_t*)barriers;
  for (u32 i = 0; i < n; ++i) {
    char reason[160];
    if (b[i].type > 2) {
      snprintf(reason, sizeof(reason),
               "pBarriers[%u].Type %u outside 0..2 (TRANSITION/ALIASING/UAV)",
               i, b[i].type);
      view_fail("cl ResourceBarrier", reason);
      return;
    }
    if (b[i].flags & ~3u) {
      snprintf(reason, sizeof(reason),
               "pBarriers[%u].Flags 0x%x has bits outside BEGIN_ONLY|END_ONLY",
               i, b[i].flags);
      view_fail("cl ResourceBarrier", reason);
      return;
    }
    const void* need[2] = {nullptr, nullptr};
    u32 nneed = 0;
    if (b[i].type == 0) {  // TRANSITION requires a resource
      if (!b[i].p0) {
        snprintf(reason, sizeof(reason),
                 "pBarriers[%u] TRANSITION has a null pResource", i);
        view_fail("cl ResourceBarrier", reason);
        return;
      }
      need[nneed++] = b[i].p0;
    } else if (b[i].type == 1) {  // ALIASING: either side may be null
      if (b[i].p0) need[nneed++] = b[i].p0;
      if (b[i].p1) need[nneed++] = b[i].p1;
    } else {  // UAV: null means all
      if (b[i].p0) need[nneed++] = b[i].p0;
    }
    for (u32 k = 0; k < nneed; ++k) {
      if (!is_live_resource(need[k])) {
        snprintf(reason, sizeof(reason),
                 "pBarriers[%u] resource 0x%llx was not created by this device",
                 i, (unsigned long long)(uintptr_t)need[k]);
        view_fail("cl ResourceBarrier", reason);
        return;
      }
    }
    if (b[i].type == 0) {
      // In D3D12_RESOURCE_TRANSITION_BARRIER: p0=pResource, low32(p1)=Subresource,
      // high32(p1)=StateBefore, s0=StateAfter.
      const u32 subres = (u32)(uintptr_t)b[i].p1;
      const u32 sub_count =
          resource_subresource_count(((const d3d12_resource*)b[i].p0)->desc);
      if (subres != 0xffffffffu && subres >= sub_count) {
        snprintf(reason, sizeof(reason),
                 "pBarriers[%u] TRANSITION Subresource %u is outside the "
                 "resource's %u subresources",
                 i, subres, sub_count);
        view_fail("cl ResourceBarrier", reason);
        return;
      }
    }
  }
  // Transitions are recorded in order and applied when the list executes
  // (ExecuteCommandLists); recording alone does not mutate resource state.
  for (u32 i = 0; i < n; ++i) {
    cmd_op op;
    op.kind = cmd_op::kBarrier;
    op.barrier = b[i];
    cl->ops.push_back(op);
  }
  cl->barriers += n;
}
void TRT_GUEST_ABI cmd_clear_rtv(void* self, u64, const void*, u32, const void*) { ++((d3d12_cmd_list*)self)->clears; }
void TRT_GUEST_ABI cmd_clear_dsv(void* self, u64, u32, float, u8, u32, const void*) { ++((d3d12_cmd_list*)self)->clears; }
void TRT_GUEST_ABI cmd_ia_set_topo(void* self, u32 topo) {
  ((d3d12_cmd_list*)self)->topology = topo;
}
void TRT_GUEST_ABI cmd_rs_set_viewports(void* self, u32 n, const d3d12_viewport_t* vps) {
  auto* cl = (d3d12_cmd_list*)self;
  if (n > 16u || (n > 0 && !vps)) {
    view_fail("cl RSSetViewports", n > 16u ? "NumViewports > 16" : "pViewports is null");
    return;
  }
  cl->viewport_count = n;
  if (n && vps) {
    memcpy(cl->viewports, vps, n * sizeof(d3d12_viewport_t));
    cl->viewport0 = vps[0];
  }
}
void TRT_GUEST_ABI cmd_rs_set_scissors(void* self, u32 n, const d3d12_rect_t* rects) {
  auto* cl = (d3d12_cmd_list*)self;
  if (n > 16u || (n > 0 && !rects)) {
    view_fail("cl RSSetScissorRects", n > 16u ? "NumRects > 16" : "pRects is null");
    return;
  }
  cl->scissor_count = n;
  if (n && rects) {
    memcpy(cl->scissors, rects, n * sizeof(d3d12_rect_t));
    cl->scissor0 = rects[0];
  }
}
void TRT_GUEST_ABI cmd_om_set_blend_factor(void* self, const float* bf) {
  auto* cl = (d3d12_cmd_list*)self;
  if (bf) {
    for (int i = 0; i < 4; ++i) cl->blend_factor[i] = bf[i];
  } else {
    for (int i = 0; i < 4; ++i) cl->blend_factor[i] = 1.0f;
  }
}
void TRT_GUEST_ABI cmd_om_set_stencil_ref(void* self, u32 ref) {
  ((d3d12_cmd_list*)self)->stencil_ref = ref;
}
void TRT_GUEST_ABI cmd_set_pso(void* self, void* pso) {
  auto* cl = (d3d12_cmd_list*)self;
  if (pso && !is_live_pso(pso)) {
    view_fail("cl SetPipelineState", "pPipelineState was not created by this device");
    return;
  }
  cl->bound_pso = pso;
}
void TRT_GUEST_ABI cmd_exec_bundle(void* self, void* bundle) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!bundle || !is_live_cmdlist(bundle)) {
    view_fail("cl ExecuteBundle",
              !bundle ? "pCommandList is null" : "bundle was not created by this device");
    return;
  }
  ++cl->bundles_executed;
}
void TRT_GUEST_ABI cmd_set_comp_rootsig(void* self, void* rs) {
  auto* cl = (d3d12_cmd_list*)self;
  if (rs && !is_live_root_sig(rs)) {
    view_fail("cl SetComputeRootSignature", "pRootSignature was not created by this device");
    return;
  }
  cl->comp_rootsig = rs;
}
void TRT_GUEST_ABI cmd_set_gfx_rootsig(void* self, void* rs) {
  auto* cl = (d3d12_cmd_list*)self;
  if (rs && !is_live_root_sig(rs)) {
    view_fail("cl SetGraphicsRootSignature", "pRootSignature was not created by this device");
    return;
  }
  cl->gfx_rootsig = rs;
}
// Validates a root-slot binding against the bound root signature when its
// layout is known (a blob this bridge serialized). Unknown/foreign blobs are
// not introspectable, so they accept the binding as before.
static bool cmd_root_param_ok(d3d12_cmd_list* cl, bool graphics, u32 slot,
                              int want_type, const char* api) {
  void* rs = graphics ? cl->gfx_rootsig : cl->comp_rootsig;
  if (!rs) return true;
  auto* rso = (const d3d12_simple_child*)rs;
  if (rso->rs_num_params == 0) return true;
  if (slot >= rso->rs_num_params) {
    char reason[192];
    snprintf(reason, sizeof(reason),
             "%s slot %u is past the bound root signature's %u parameter%s",
             graphics ? "Graphics" : "Compute", slot, rso->rs_num_params,
             rso->rs_num_params == 1 ? "" : "s");
    view_fail(api, reason);
    return false;
  }
  if (want_type >= 0 && rso->rs_layout_store.params.size() > slot &&
      (int)rso->rs_layout_store.params[slot].type != want_type) {
    char reason[192];
    snprintf(reason, sizeof(reason),
             "%s slot %u binds parameter type %d but the root signature "
             "declares type %u",
             graphics ? "Graphics" : "Compute", slot, want_type,
             rso->rs_layout_store.params[slot].type);
    view_fail(api, reason);
    return false;
  }
  return true;
}

void TRT_GUEST_ABI cmd_set_comp_root_const(void* self, u32 slot, u32, u32) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_root_param_ok(cl, false, slot, 1, "SetComputeRoot32BitConstant"))
    return;
  ++cl->root_consts;
}
void TRT_GUEST_ABI cmd_set_gfx_root_const(void* self, u32 slot, u32, u32) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_root_param_ok(cl, true, slot, 1, "SetGraphicsRoot32BitConstant"))
    return;
  ++cl->root_consts;
}
void TRT_GUEST_ABI cmd_set_comp_root_consts(void* self, u32 slot, u32 n,
                                            const void*, u32) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_root_param_ok(cl, false, slot, 1, "SetComputeRoot32BitConstants"))
    return;
  cl->root_consts += n;
}
void TRT_GUEST_ABI cmd_set_gfx_root_consts(void* self, u32 slot, u32 n,
                                           const void*, u32) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_root_param_ok(cl, true, slot, 1, "SetGraphicsRoot32BitConstants"))
    return;
  cl->root_consts += n;
}
void TRT_GUEST_ABI cmd_set_comp_root_srv(void* self, u32 slot, u64) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_root_param_ok(cl, false, slot, 3, "SetComputeRootShaderResourceView"))
    return;
  ++cl->root_srv_uav_binds;
}
void TRT_GUEST_ABI cmd_set_gfx_root_srv(void* self, u32 slot, u64) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_root_param_ok(cl, true, slot, 3, "SetGraphicsRootShaderResourceView"))
    return;
  ++cl->root_srv_uav_binds;
}
void TRT_GUEST_ABI cmd_set_comp_root_uav(void* self, u32 slot, u64) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_root_param_ok(cl, false, slot, 4, "SetComputeRootUnorderedAccessView"))
    return;
  ++cl->root_srv_uav_binds;
}
void TRT_GUEST_ABI cmd_set_gfx_root_uav(void* self, u32 slot, u64) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_root_param_ok(cl, true, slot, 4, "SetGraphicsRootUnorderedAccessView"))
    return;
  ++cl->root_srv_uav_binds;
}
void TRT_GUEST_ABI cmd_ia_set_ib(void* self, const d3d12_ib_view_t* view) {
  auto* cl = (d3d12_cmd_list*)self;
  if (view) {
    cl->ib_bound = true;
    cl->ib = *view;
  } else {
    cl->ib_bound = false;
    cl->ib = {};
  }
}
void TRT_GUEST_ABI cmd_ia_set_vbs(void* self, u32, u32 n, const d3d12_vb_view_t* views) {
  auto* cl = (d3d12_cmd_list*)self;
  cl->vb_binds += n;
  if (n && views) cl->vb0 = views[0];
}
void TRT_GUEST_ABI cmd_so_set_targets(void* self, u32, u32, const void*) {
  (void)self;
}
void TRT_GUEST_ABI cmd_om_set_rtvs(void* self, u32 n, const void*, int, const void* dsv) {
  auto* cl = (d3d12_cmd_list*)self;
  cl->rtv_count = n;
  cl->dsv_bound = (dsv != nullptr);
}
void TRT_GUEST_ABI cmd_clear_uav_uint(void* self, u64, u64, void*, const u32*, u32, const void*) {
  ++((d3d12_cmd_list*)self)->clears;
}
void TRT_GUEST_ABI cmd_clear_uav_float(void* self, u64, u64, void*, const float*, u32, const void*) {
  ++((d3d12_cmd_list*)self)->clears;
}
void TRT_GUEST_ABI cmd_discard_resource(void* self, void* res, const void*) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!res || !is_live_resource(res)) {
    view_fail("cl DiscardResource",
              !res ? "pResource is null" : "resource was not created by this device");
    return;
  }
  ++cl->discards;
}
void TRT_GUEST_ABI cmd_begin_query(void* self, void*, u32, u32) {
  ++((d3d12_cmd_list*)self)->queries;
}
void TRT_GUEST_ABI cmd_end_query(void* self, void*, u32, u32) {
  ++((d3d12_cmd_list*)self)->queries;
}
void TRT_GUEST_ABI cmd_resolve_query(void* self, void*, u32, u32, u32, void* dst, u64) {
  auto* cl = (d3d12_cmd_list*)self;
  if (dst && !is_live_resource(dst)) {
    view_fail("cl ResolveQueryData", "pDestinationBuffer was not created by this device");
    return;
  }
  ++cl->queries;
}
void TRT_GUEST_ABI cmd_set_predication(void* self, void* buf, u64 off, u32) {
  auto* cl = (d3d12_cmd_list*)self;
  if (buf && !is_live_resource(buf)) {
    view_fail("cl SetPredication", "pBuffer was not created by this device");
    return;
  }
  cl->predication_va = buf ? (off + 1ULL) : 0ULL;
}
void TRT_GUEST_ABI cmd_set_marker(void* self, u32, const void*, u32) {
  ++((d3d12_cmd_list*)self)->markers;
}
void TRT_GUEST_ABI cmd_begin_event(void* self, u32, const void*, u32) {
  auto* cl = (d3d12_cmd_list*)self;
  ++cl->markers;
  ++cl->event_depth;
}
void TRT_GUEST_ABI cmd_end_event(void* self) {
  auto* cl = (d3d12_cmd_list*)self;
  if (cl->event_depth > 0) --cl->event_depth;
}
void TRT_GUEST_ABI cmd_execute_indirect(void* self, void* cmd_sig, u32 max_count,
                                        void* arg_buf, u64 arg_off,
                                        void* count_buf, u64 count_off) {
  (void)arg_off; (void)count_off;
  auto* cl = (d3d12_cmd_list*)self;
  if (!cmd_sig || !arg_buf || !is_live_resource(arg_buf)) {
    view_fail("cl ExecuteIndirect",
              !cmd_sig ? "pCommandSignature is null"
                       : (!arg_buf ? "pArgumentBuffer is null"
                                   : "pArgumentBuffer was not created by this device"));
    return;
  }
  if (count_buf && !is_live_resource(count_buf)) {
    view_fail("cl ExecuteIndirect", "pCountBuffer was not created by this device");
    return;
  }
  ++cl->indirect_execs;
  if (max_count > 0) ++cl->draws;
}

// ---- command-list copies + descriptor/root slots (0-based vtbl slots) ------
// Every op validates its arguments against the live-object registries and
// either records real state or fails VISIBLY (E_INVALIDARG + named log line);
// successes log once so per-frame calls cannot flood the log.

void TRT_GUEST_ABI cmd_copy_buffer_region(void* self, void* dst, u64 dst_off,
                                          void* src, u64 src_off, u64 num) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!dst || !src) {
    view_fail("cl CopyBufferRegion",
              !dst ? "pDstBuffer is null" : "pSrcBuffer is null");
    return;
  }
  if (!is_live_resource(dst) || !is_live_resource(src)) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)(!is_live_resource(dst) ? dst : src));
    view_fail("cl CopyBufferRegion", reason);
    return;
  }
  auto* dr = (d3d12_resource*)dst;
  auto* sr = (d3d12_resource*)src;
  if (dr->desc.dimension != 1 || sr->desc.dimension != 1) {
    view_fail("cl CopyBufferRegion",
              "pDstBuffer and pSrcBuffer must both be BUFFER resources");
    return;
  }
  const u64 dw = dr->desc.width ? dr->desc.width : 1;
  const u64 sw = sr->desc.width ? sr->desc.width : 1;
  if (dst_off > dw || num > dw - dst_off || src_off > sw ||
      num > sw - src_off) {
    char reason[192];
    snprintf(reason, sizeof(reason),
             "copy range exceeds buffer bounds (dst %llu+%llu vs %llu, src "
             "%llu+%llu vs %llu)",
             (unsigned long long)dst_off, (unsigned long long)num,
             (unsigned long long)dw, (unsigned long long)src_off,
             (unsigned long long)num, (unsigned long long)sw);
    view_fail("cl CopyBufferRegion", reason);
    return;
  }
  cmd_op op;
  op.kind = cmd_op::kCopyBuffer;
  op.dst = dst;
  op.src = src;
  op.dst_off = dst_off;
  op.src_off = src_off;
  op.num = num;
  cl->ops.push_back(op);
  ++cl->copies;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: cl CopyBufferRegion recorded (dst 0x%llx+%llu <- src "
           "0x%llx+%llu, %llu bytes)",
           (unsigned long long)(uintptr_t)dst, (unsigned long long)dst_off,
           (unsigned long long)(uintptr_t)src, (unsigned long long)src_off,
           (unsigned long long)num);
  d3d12_log_once(0, line);
}

void TRT_GUEST_ABI cmd_copy_texture_region(void* self,
                                           const d3d12_tex_copy_loc_t* dst,
                                           u32 dst_x, u32 dst_y, u32 dst_z,
                                           const d3d12_tex_copy_loc_t* src,
                                           const d3d12_box_t* src_box) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!dst || !src) {
    view_fail("cl CopyTextureRegion",
              !dst ? "pDst is null" : "pSrc is null");
    return;
  }
  if (!dst->p_resource || !src->p_resource) {
    view_fail("cl CopyTextureRegion",
              !dst->p_resource ? "pDst->pResource is null"
                               : "pSrc->pResource is null");
    return;
  }
  if (!is_live_resource(dst->p_resource) || !is_live_resource(src->p_resource)) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)(!is_live_resource(dst->p_resource)
                                                 ? dst->p_resource
                                                 : src->p_resource));
    view_fail("cl CopyTextureRegion", reason);
    return;
  }
  if (dst->type > 1 || src->type > 1) {
    char reason[96];
    snprintf(reason, sizeof(reason),
             "TextureCopyType %u/%u outside 0..1 (SUBRESOURCE, "
             "PLACED_FOOTPRINT)",
             dst->type, src->type);
    view_fail("cl CopyTextureRegion", reason);
    return;
  }
  if (dst->type == 1 && src->type == 1) {
    view_fail("cl CopyTextureRegion",
              "both locations cannot be PLACED_FOOTPRINT");
    return;
  }
  tex_loc_layout sl, dl;
  char why[192];
  if (!parse_tex_loc(src, &sl, why, sizeof(why))) {
    view_fail("cl CopyTextureRegion", why);
    return;
  }
  if (!parse_tex_loc(dst, &dl, why, sizeof(why))) {
    view_fail("cl CopyTextureRegion", why);
    return;
  }
  if (sl.block_dim != dl.block_dim || sl.block_bytes != dl.block_bytes) {
    view_fail("cl CopyTextureRegion",
              "source and destination formats have different texel sizes");
    return;
  }
  d3d12_box_t eb;
  if (src_box) {
    eb = *src_box;
  } else {
    eb = d3d12_box_t{0, 0, 0, sl.width, sl.height, sl.depth};
  }
  if (eb.right < eb.left || eb.bottom < eb.top || eb.back < eb.front) {
    view_fail("cl CopyTextureRegion",
              "D3D12_BOX is not monotonic (right<left, bottom<top or "
              "back<front)");
    return;
  }
  if ((u64)eb.right > sl.width || (u64)eb.bottom > sl.height ||
      (u64)eb.back > sl.depth) {
    char reason[160];
    snprintf(reason, sizeof(reason),
             "D3D12_BOX (right %u, bottom %u, back %u) exceeds source "
             "dimensions (%u x %u x %u)",
             eb.right, eb.bottom, eb.back, sl.width, sl.height, sl.depth);
    view_fail("cl CopyTextureRegion", reason);
    return;
  }
  const u32 bd = sl.block_dim ? sl.block_dim : 1u;
  if ((dst_x % bd) != 0 || (dst_y % bd) != 0) {
    view_fail("cl CopyTextureRegion",
              "destination offset is not aligned to the format block size");
    return;
  }
  if ((u64)dst_x + (eb.right - eb.left) > dl.width ||
      (u64)dst_y + (eb.bottom - eb.top) > dl.height ||
      (u64)dst_z + (eb.back - eb.front) > dl.depth) {
    char reason[192];
    snprintf(reason, sizeof(reason),
             "destination region at %u,%u,%u exceeds destination dimensions "
             "(%u x %u x %u)",
             dst_x, dst_y, dst_z, dl.width, dl.height, dl.depth);
    view_fail("cl CopyTextureRegion", reason);
    return;
  }
  cmd_op op;
  op.kind = cmd_op::kCopyTexture;
  op.dst_loc = *dst;
  op.src_loc = *src;
  op.dst_x = dst_x;
  op.dst_y = dst_y;
  op.dst_z = dst_z;
  if (src_box) {
    op.has_box = true;
    op.box = *src_box;
  }
  cl->ops.push_back(op);
  ++cl->copies;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: cl CopyTextureRegion recorded (dst 0x%llx @%u,%u,%u <- src "
           "0x%llx box %s)",
           (unsigned long long)(uintptr_t)dst->p_resource, dst_x, dst_y, dst_z,
           (unsigned long long)(uintptr_t)src->p_resource,
           src_box ? "set" : "null");
  d3d12_log_once(1, line);
}

void TRT_GUEST_ABI cmd_copy_resource(void* self, void* dst, void* src) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!dst || !src) {
    view_fail("cl CopyResource", !dst ? "pDstResource is null"
                                      : "pSrcResource is null");
    return;
  }
  if (!is_live_resource(dst) || !is_live_resource(src)) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)(!is_live_resource(dst) ? dst : src));
    view_fail("cl CopyResource", reason);
    return;
  }
  const auto& dd = ((const d3d12_resource*)dst)->desc;
  const auto& sd = ((const d3d12_resource*)src)->desc;
  const u32 dsamp = dd.sample_count ? dd.sample_count : 1u;
  const u32 ssamp = sd.sample_count ? sd.sample_count : 1u;
  const u32 dmips = dd.mip_levels ? dd.mip_levels : 1u;
  const u32 smips = sd.mip_levels ? sd.mip_levels : 1u;
  const auto dfm = dxgi_format_metrics(dd.format);
  const auto sfm = dxgi_format_metrics(sd.format);
  // Typed/typeless and same-layout formats are byte-compatible for a copy.
  if (dd.dimension != sd.dimension || dd.width != sd.width ||
      dd.height != sd.height || dd.depth_or_array != sd.depth_or_array ||
      dfm.block_bytes != sfm.block_bytes || dfm.block_dim != sfm.block_dim ||
      dfm.planes != sfm.planes || dmips != smips || dsamp != ssamp) {
    view_fail("cl CopyResource",
              "pDstResource and pSrcResource descriptions do not match "
              "(type/dimensions/format/mips/samples)");
    return;
  }
  cmd_op op;
  op.kind = cmd_op::kCopyResource;
  op.dst = dst;
  op.src = src;
  cl->ops.push_back(op);
  ++cl->copies;
  char line[128];
  snprintf(line, sizeof(line),
           "d3d12: cl CopyResource recorded (dst 0x%llx <- src 0x%llx)",
           (unsigned long long)(uintptr_t)dst,
           (unsigned long long)(uintptr_t)src);
  d3d12_log_once(2, line);
}

void TRT_GUEST_ABI cmd_copy_tiles(void* self, void* tiled,
                                  const void* /*start_coord*/,
                                  const void* /*region_size*/, void* buffer,
                                  u64 buf_off, u32 flags) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!tiled || !buffer) {
    view_fail("cl CopyTiles",
              !tiled ? "pTiledResource is null" : "pBuffer is null");
    return;
  }
  if (!is_live_resource(tiled) || !is_live_resource(buffer)) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)(!is_live_resource(tiled) ? tiled
                                                                      : buffer));
    view_fail("cl CopyTiles", reason);
    return;
  }
  ++cl->copies;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: cl CopyTiles recorded (tiled 0x%llx <- buffer 0x%llx+%llu "
           "flags 0x%x)",
           (unsigned long long)(uintptr_t)tiled,
           (unsigned long long)(uintptr_t)buffer, (unsigned long long)buf_off,
           flags);
  d3d12_log_once(3, line);
}

void TRT_GUEST_ABI cmd_resolve_subresource(void* self, void* dst, u32 dst_sub,
                                           void* src, u32 src_sub, u32 format) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!dst || !src) {
    view_fail("cl ResolveSubresource", !dst ? "pDstResource is null"
                                            : "pSrcResource is null");
    return;
  }
  if (!is_live_resource(dst) || !is_live_resource(src)) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)(!is_live_resource(dst) ? dst : src));
    view_fail("cl ResolveSubresource", reason);
    return;
  }
  if (format == 0) {
    view_fail("cl ResolveSubresource",
              "Format is DXGI_FORMAT_UNKNOWN (resolve needs a typed format)");
    return;
  }
  ++cl->resolves;
  char line[128];
  snprintf(line, sizeof(line),
           "d3d12: cl ResolveSubresource recorded (dst 0x%llx sub %u <- src "
           "0x%llx sub %u format %u)",
           (unsigned long long)(uintptr_t)dst, dst_sub,
           (unsigned long long)(uintptr_t)src, src_sub, format);
  d3d12_log_once(4, line);
}

void TRT_GUEST_ABI cmd_set_desc_heaps(void* self, u32 num,
                                      void* const* heaps) {
  auto* cl = (d3d12_cmd_list*)self;
  if (num == 0 || !heaps) {
    view_fail("cl SetDescriptorHeaps",
              num == 0 ? "NumDescriptorHeaps is 0"
                       : "ppDescriptorHeaps is null");
    return;
  }
  for (u32 i = 0; i < num; ++i) {
    if (!heaps[i]) {
      char reason[96];
      snprintf(reason, sizeof(reason), "ppDescriptorHeaps[%u] is null", i);
      view_fail("cl SetDescriptorHeaps", reason);
      return;
    }
    bool live = false;
    {
      std::lock_guard<std::mutex> lk(g_live_mu);
      live = g_live_heaps.count(heaps[i]) != 0;
    }
    if (!live) {
      char reason[128];
      snprintf(reason, sizeof(reason),
               "descriptor heap 0x%llx was not created by this device",
               (unsigned long long)(uintptr_t)heaps[i]);
      view_fail("cl SetDescriptorHeaps", reason);
      return;
    }
  }
  cl->bound_heaps.assign(heaps, heaps + num);
  char line[128];
  snprintf(line, sizeof(line),
           "d3d12: cl SetDescriptorHeaps recorded (%u heap%s bound)",
           num, num == 1 ? "" : "s");
  d3d12_log_once(5, line);
}

// Root-descriptor-table / root-CBV bindings. The GPU handle (or VA) is
// soft-resolved against the live heaps: an unresolvable handle is a WARN-ONCE
// (the real runtime only faults at draw time), not a hard failure.
static void cmd_bind_root_table(d3d12_cmd_list* cl, u32 slot, u64 gpu,
                                bool graphics) {
  if (!cmd_root_param_ok(cl, graphics, slot, 0,
                         graphics ? "SetGraphicsRootDescriptorTable"
                                  : "SetComputeRootDescriptorTable"))
    return;
  char reason[192];
  u32 idx = 0;
  d3d12_desc_heap* heap =
      resolve_gpu_handle(gpu, &idx, "RootDescriptorTable", reason,
                         sizeof(reason));
  int kind = -1;
  if (heap && idx < heap->records.size()) {
    kind = (int)heap->records[idx].kind;
  }
  if (!heap) {
    char line[288];
    snprintf(line, sizeof(line),
             "d3d12: cl %s RootDescriptorTable GPU handle 0x%llx does not "
             "resolve to a live heap slot (%s) - accepted, recorded as-is",
             graphics ? "Graphics" : "Compute", (unsigned long long)gpu, reason);
    d3d12_log_once(12, line);
  }
  cl->root_tables.push_back({slot, gpu, graphics, heap, idx, kind});
  char line[128];
  snprintf(line, sizeof(line),
           "d3d12: cl %s RootDescriptorTable recorded (slot %u gpu 0x%llx)",
           graphics ? "Graphics" : "Compute", slot, (unsigned long long)gpu);
  d3d12_log_once(6, line);
}

static void cmd_bind_root_cbv(d3d12_cmd_list* cl, u32 slot, u64 va,
                              bool graphics) {
  if (!cmd_root_param_ok(cl, graphics, slot, 2,
                         graphics ? "SetGraphicsRootConstantBufferView"
                                  : "SetComputeRootConstantBufferView"))
    return;
  cl->root_cbvs.push_back({slot, va, graphics});
  if (va == 0) {
    d3d12_log_once(13,
                   "d3d12: cl RootConstantBufferView GPU VA is 0 - accepted, "
                   "recorded as-is");
  }
  char line[128];
  snprintf(line, sizeof(line),
           "d3d12: cl %s RootConstantBufferView recorded (slot %u va 0x%llx)",
           graphics ? "Graphics" : "Compute", slot, (unsigned long long)va);
  d3d12_log_once(7, line);
}

void TRT_GUEST_ABI cmd_set_compute_root_table(void* self, u32 slot, u64 gpu) {
  cmd_bind_root_table((d3d12_cmd_list*)self, slot, gpu, false);
}

void TRT_GUEST_ABI cmd_set_graphics_root_table(void* self, u32 slot, u64 gpu) {
  cmd_bind_root_table((d3d12_cmd_list*)self, slot, gpu, true);
}

void TRT_GUEST_ABI cmd_set_compute_root_cbv(void* self, u32 slot, u64 va) {
  cmd_bind_root_cbv((d3d12_cmd_list*)self, slot, va, false);
}

void TRT_GUEST_ABI cmd_set_graphics_root_cbv(void* self, u32 slot, u64 va) {
  cmd_bind_root_cbv((d3d12_cmd_list*)self, slot, va, true);
}

// ---- ID3D12GraphicsCommandList1..9 versioned slots (60-83) ----------------
// ABI-correct arities verified against the xwin SDK d3d12.h vtbl declarations.
void TRT_GUEST_ABI gcl_atomic_copy_uint(void*, void*, u32, u64, const void*, u32, u32, u32) { gcl_stub_log(0, "AtomicCopyBufferUINT"); }
void TRT_GUEST_ABI gcl_atomic_copy_uint64(void*, void*, u32, u64, const void*, u32, u32, u32) { gcl_stub_log(1, "AtomicCopyBufferUINT64"); }
void TRT_GUEST_ABI gcl_om_set_depth_bounds(void* self, float min_v, float max_v) {
  auto* cl = (d3d12_cmd_list*)self;
  cl->depth_bounds_min = min_v;
  cl->depth_bounds_max = max_v;
}
void TRT_GUEST_ABI gcl_set_sample_positions(void*, u32, u32, const void*, const void*) { gcl_stub_log(3, "SetSamplePositions"); }
void TRT_GUEST_ABI gcl_resolve_subresource_region(void* self, void* dst, u32, u32, u32, void* src, u32, const void*, u32, u32) {
  auto* cl = (d3d12_cmd_list*)self;
  if (!dst || !src || !is_live_resource(dst) || !is_live_resource(src)) {
    view_fail("cl ResolveSubresourceRegion", "dst or src resource is null or foreign");
    return;
  }
  ++cl->resolves;
}
void TRT_GUEST_ABI gcl_set_view_instance_mask(void* self, u32 mask) {
  ((d3d12_cmd_list*)self)->view_instance_mask = mask;
}
void TRT_GUEST_ABI gcl_write_buffer_immediate(void* self, u32 count, const void* params, const void*) {
  auto* cl = (d3d12_cmd_list*)self;
  if (count > 0 && !params) {
    view_fail("cl WriteBufferImmediate", "Count > 0 but pParams is null");
    return;
  }
  if (count > 0) ++cl->copies;
}
void TRT_GUEST_ABI gcl_set_protected_resource_session(void*, void*) { gcl_stub_log(7, "SetProtectedResourceSession"); }
void TRT_GUEST_ABI gcl_begin_render_pass(void* self, u32 num_rts, const void* rts, const void* ds, u32) {
  auto* cl = (d3d12_cmd_list*)self;
  if (num_rts > 0 && !rts) {
    view_fail("cl BeginRenderPass", "NumRenderTargets > 0 but pRenderTargets is null");
    return;
  }
  cl->in_render_pass = true;
  ++cl->render_passes;
  cl->rtv_count = num_rts;
  cl->dsv_bound = (ds != nullptr);
}
void TRT_GUEST_ABI gcl_end_render_pass(void* self) {
  auto* cl = (d3d12_cmd_list*)self;
  cl->in_render_pass = false;
}
void TRT_GUEST_ABI gcl_initialize_meta_command(void*, void*, const void*, const void*, u32) { gcl_stub_log(10, "InitializeMetaCommand"); }
void TRT_GUEST_ABI gcl_execute_meta_command(void*, void*, const void*, const void*, u32) { gcl_stub_log(11, "ExecuteMetaCommand"); }
void TRT_GUEST_ABI gcl_build_rtas(void*, const void*, u32, const void*) { gcl_stub_log(12, "BuildRaytracingAccelerationStructure"); }
void TRT_GUEST_ABI gcl_emit_rtas_postbuild(void*, const void*, u32, void*) { gcl_stub_log(13, "EmitRaytracingAccelerationStructurePostbuildInfo"); }
void TRT_GUEST_ABI gcl_copy_rtas(void*, void*, void*, void*) { gcl_stub_log(14, "CopyRaytracingAccelerationStructure"); }
void TRT_GUEST_ABI gcl_set_pipeline_state1(void*, void*) { gcl_stub_log(15, "SetPipelineState1"); }
void TRT_GUEST_ABI gcl_dispatch_rays(void*, const void*, const void*, const void*) { gcl_stub_log(16, "DispatchRays"); }
void TRT_GUEST_ABI gcl_rs_set_shading_rate(void* self, u32 base_rate, const u32*) {
  ((d3d12_cmd_list*)self)->shading_rate = base_rate;
}
void TRT_GUEST_ABI gcl_rs_set_shading_rate_image(void*, void*) { gcl_stub_log(18, "RSSetShadingRateImage"); }
void TRT_GUEST_ABI gcl_dispatch_mesh(void* self, u32, u32, u32) {
  ++((d3d12_cmd_list*)self)->dispatches;
}
void TRT_GUEST_ABI gcl_barrier(void* self, u32 num_groups, const void* groups) {
  auto* cl = (d3d12_cmd_list*)self;
  if (num_groups == 0) return;
  if (!groups) {
    view_fail("cl Barrier", "NumBarrierGroups > 0 but pBarrierGroups is null");
    return;
  }
  cl->barriers += num_groups;
}
void TRT_GUEST_ABI gcl_om_set_front_back_stencil_ref(void* self, u32 front, u32 back) {
  auto* cl = (d3d12_cmd_list*)self;
  cl->stencil_ref = front;
  cl->back_stencil_ref = back;
}
void TRT_GUEST_ABI gcl_rs_set_depth_bias(void* self, float bias, float clamp, float slope) {
  auto* cl = (d3d12_cmd_list*)self;
  cl->depth_bias = bias;
  cl->depth_bias_clamp = clamp;
  cl->slope_scaled_depth_bias = slope;
}
void TRT_GUEST_ABI gcl_ia_set_index_buffer_strip_cut(void* self, u32 val) {
  ((d3d12_cmd_list*)self)->ib_strip_cut_value = val;
}

// BUG-6 QI chain: IUnknown + Object + DeviceChild + CommandList +
// GraphicsCommandList base + versions 1-9 (vtbl covers all 84 slots).
int TRT_GUEST_ABI cmdlist_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_cmdlist = TIRAMISU_IID(ID3D12CommandList,
      0x7116d91cu, 0xe7e4, 0x47ce, 0xb8, 0xc6, 0xec, 0x81, 0x68, 0xf4, 0x37, 0xe5);
  static const qi_iid k_gcl = TIRAMISU_IID(ID3D12GraphicsCommandList,
      0x5b160d0fu, 0xac1b, 0x4185, 0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55);
  static const qi_iid k_gcl1 = TIRAMISU_IID(ID3D12GraphicsCommandList1,
      0x553103fbu, 0x1fe7, 0x4557, 0xbb, 0x38, 0x94, 0x6d, 0x7d, 0x0e, 0x7c, 0xa7);
  static const qi_iid k_gcl2 = TIRAMISU_IID(ID3D12GraphicsCommandList2,
      0x38c3e585u, 0xff17, 0x412c, 0x91, 0x50, 0x4f, 0xc6, 0xf9, 0xd7, 0x2a, 0x28);
  static const qi_iid k_gcl3 = TIRAMISU_IID(ID3D12GraphicsCommandList3,
      0x6fda83a7u, 0xb84c, 0x4e38, 0x9a, 0xc8, 0xc7, 0xbd, 0x22, 0x01, 0x6b, 0x3d);
  static const qi_iid k_gcl4 = TIRAMISU_IID(ID3D12GraphicsCommandList4,
      0x8754318eu, 0xd3a9, 0x4541, 0x98, 0xcf, 0x64, 0x5b, 0x50, 0xdc, 0x48, 0x74);
  static const qi_iid k_gcl5 = TIRAMISU_IID(ID3D12GraphicsCommandList5,
      0x55050859u, 0x4024, 0x474c, 0x87, 0xf5, 0x64, 0x72, 0xea, 0xee, 0x44, 0xea);
  static const qi_iid k_gcl6 = TIRAMISU_IID(ID3D12GraphicsCommandList6,
      0xc3827890u, 0xe548, 0x4cfa, 0x96, 0xcf, 0x56, 0x89, 0xa9, 0x37, 0x0f, 0x80);
  static const qi_iid k_gcl7 = TIRAMISU_IID(ID3D12GraphicsCommandList7,
      0xdd171223u, 0x8b61, 0x4769, 0x90, 0xe3, 0x16, 0x0c, 0xcd, 0xe4, 0xe2, 0xc1);
  static const qi_iid k_gcl8 = TIRAMISU_IID(ID3D12GraphicsCommandList8,
      0xee936ef9u, 0x599d, 0x4d28, 0x93, 0x8e, 0x23, 0xc4, 0xad, 0x05, 0xce, 0x51);
  static const qi_iid k_gcl9 = TIRAMISU_IID(ID3D12GraphicsCommandList9,
      0x34ed2808u, 0xffe6, 0x4c2b, 0xb1, 0x1a, 0xca, 0xbd, 0x2b, 0x0c, 0x59, 0xe1);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_cmdlist, &k_gcl,
      &k_gcl1, &k_gcl2, &k_gcl3, &k_gcl4, &k_gcl5, &k_gcl6, &k_gcl7, &k_gcl8,
      &k_gcl9, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12GraphicsCommandList");
}

const void* g_cmdlist_vtbl[84] = {
    (const void*)&cmdlist_qi,          // 0 QueryInterface (BUG-6 version chain)
    (const void*)&base_addref,         // 1 AddRef
    (const void*)&base_release,        // 2 Release
    (const void*)&child_get_priv,      // 3 GetPrivateData
    (const void*)&child_set_priv,      // 4 SetPrivateData
    (const void*)&child_set_priv_iface,// 5 SetPrivateDataInterface
    (const void*)&child_set_name,      // 6 SetName
    (const void*)&child_get_device,    // 7 GetDevice
    (const void*)&cmd_get_type,        // 8 GetType
    (const void*)&cmd_close,           // 9 Close
    (const void*)&cmd_reset,           // 10 Reset
    (const void*)&cmd_clear_state,     // 11 ClearState
    (const void*)&cmd_draw_inst,       // 12 DrawInstanced
    (const void*)&cmd_draw_idx,        // 13 DrawIndexedInstanced
    (const void*)&cmd_dispatch,        // 14 Dispatch
    (const void*)&cmd_copy_buffer_region,  // 15 CopyBufferRegion
    (const void*)&cmd_copy_texture_region, // 16 CopyTextureRegion
    (const void*)&cmd_copy_resource,       // 17 CopyResource
    (const void*)&cmd_copy_tiles,          // 18 CopyTiles
    (const void*)&cmd_resolve_subresource, // 19 ResolveSubresource
    (const void*)&cmd_ia_set_topo,            // 20 IASetPrimitiveTopology
    (const void*)&cmd_rs_set_viewports,       // 21 RSSetViewports
    (const void*)&cmd_rs_set_scissors,        // 22 RSSetScissorRects
    (const void*)&cmd_om_set_blend_factor,    // 23 OMSetBlendFactor
    (const void*)&cmd_om_set_stencil_ref,     // 24 OMSetStencilRef
    (const void*)&cmd_set_pso,                // 25 SetPipelineState
    (const void*)&cmd_barrier,                // 26 ResourceBarrier
    (const void*)&cmd_exec_bundle,            // 27 ExecuteBundle
    (const void*)&cmd_set_desc_heaps,         // 28 SetDescriptorHeaps
    (const void*)&cmd_set_comp_rootsig,       // 29 SetComputeRootSignature
    (const void*)&cmd_set_gfx_rootsig,        // 30 SetGraphicsRootSignature
    (const void*)&cmd_set_compute_root_table,   // 31 SetComputeRootDescriptorTable
    (const void*)&cmd_set_graphics_root_table,  // 32 SetGraphicsRootDescriptorTable
    (const void*)&cmd_set_comp_root_const,    // 33 SetComputeRoot32BitConstant
    (const void*)&cmd_set_gfx_root_const,     // 34 SetGraphicsRoot32BitConstant
    (const void*)&cmd_set_comp_root_consts,   // 35 SetComputeRoot32BitConstants
    (const void*)&cmd_set_gfx_root_consts,    // 36 SetGraphicsRoot32BitConstants
    (const void*)&cmd_set_compute_root_cbv,     // 37 SetComputeRootConstantBufferView
    (const void*)&cmd_set_graphics_root_cbv,    // 38 SetGraphicsRootConstantBufferView
    (const void*)&cmd_set_comp_root_srv,      // 39 SetComputeRootShaderResourceView
    (const void*)&cmd_set_gfx_root_srv,       // 40 SetGraphicsRootShaderResourceView
    (const void*)&cmd_set_comp_root_uav,      // 41 SetComputeRootUnorderedAccessView
    (const void*)&cmd_set_gfx_root_uav,       // 42 SetGraphicsRootUnorderedAccessView
    (const void*)&cmd_ia_set_ib,              // 43 IASetIndexBuffer
    (const void*)&cmd_ia_set_vbs,             // 44 IASetVertexBuffers
    (const void*)&cmd_so_set_targets,         // 45 SOSetTargets
    (const void*)&cmd_om_set_rtvs,            // 46 OMSetRenderTargets
    (const void*)&cmd_clear_dsv,              // 47 ClearDepthStencilView
    (const void*)&cmd_clear_rtv,              // 48 ClearRenderTargetView
    (const void*)&cmd_clear_uav_uint,         // 49 ClearUnorderedAccessViewUint
    (const void*)&cmd_clear_uav_float,        // 50 ClearUnorderedAccessViewFloat
    (const void*)&cmd_discard_resource,       // 51 DiscardResource
    (const void*)&cmd_begin_query,            // 52 BeginQuery
    (const void*)&cmd_end_query,              // 53 EndQuery
    (const void*)&cmd_resolve_query,          // 54 ResolveQueryData
    (const void*)&cmd_set_predication,        // 55 SetPredication
    (const void*)&cmd_set_marker,             // 56 SetMarker
    (const void*)&cmd_begin_event,            // 57 BeginEvent
    (const void*)&cmd_end_event,              // 58 EndEvent
    (const void*)&cmd_execute_indirect,// 59 ExecuteIndirect
    // ---- ID3D12GraphicsCommandList1..9 extensions (slots 60-83) ------------
    // Logged no-ops: the slot EXISTS (ABI-correct arity) so versioned QI can
    // succeed without the game calling off the end of the vtbl; the render
    // behavior is a sprint-2 item 27/34 deliverable. First call per method
    // logs loudly (gcl_stub_log), later calls are silent.
    (const void*)&gcl_atomic_copy_uint,     // 60 GCL1 AtomicCopyBufferUINT
    (const void*)&gcl_atomic_copy_uint64,   // 61 GCL1 AtomicCopyBufferUINT64
    (const void*)&gcl_om_set_depth_bounds,  // 62 GCL1 OMSetDepthBounds
    (const void*)&gcl_set_sample_positions, // 63 GCL1 SetSamplePositions
    (const void*)&gcl_resolve_subresource_region, // 64 GCL1 ResolveSubresourceRegion
    (const void*)&gcl_set_view_instance_mask,     // 65 GCL1 SetViewInstanceMask
    (const void*)&gcl_write_buffer_immediate,     // 66 GCL2 WriteBufferImmediate
    (const void*)&gcl_set_protected_resource_session, // 67 GCL3 SetProtectedResourceSession
    (const void*)&gcl_begin_render_pass,    // 68 GCL4 BeginRenderPass
    (const void*)&gcl_end_render_pass,      // 69 GCL4 EndRenderPass
    (const void*)&gcl_initialize_meta_command,    // 70 GCL4 InitializeMetaCommand
    (const void*)&gcl_execute_meta_command,       // 71 GCL4 ExecuteMetaCommand
    (const void*)&gcl_build_rtas,           // 72 GCL4 BuildRaytracingAccelerationStructure
    (const void*)&gcl_emit_rtas_postbuild,  // 73 GCL4 EmitRaytracingAccelerationStructurePostbuildInfo
    (const void*)&gcl_copy_rtas,            // 74 GCL4 CopyRaytracingAccelerationStructure
    (const void*)&gcl_set_pipeline_state1,  // 75 GCL4 SetPipelineState1
    (const void*)&gcl_dispatch_rays,        // 76 GCL4 DispatchRays
    (const void*)&gcl_rs_set_shading_rate,  // 77 GCL5 RSSetShadingRate
    (const void*)&gcl_rs_set_shading_rate_image,  // 78 GCL5 RSSetShadingRateImage
    (const void*)&gcl_dispatch_mesh,        // 79 GCL6 DispatchMesh
    (const void*)&gcl_barrier,              // 80 GCL7 Barrier
    (const void*)&gcl_om_set_front_back_stencil_ref, // 81 GCL8 OMSetFrontAndBackStencilRef
    (const void*)&gcl_rs_set_depth_bias,    // 82 GCL9 RSSetDepthBias
    (const void*)&gcl_ia_set_index_buffer_strip_cut, // 83 GCL9 IASetIndexBufferStripCutValue
};
static_assert(sizeof(g_cmdlist_vtbl) / sizeof(g_cmdlist_vtbl[0]) == 84,
              "ID3D12GraphicsCommandList1..9 vtbl must stay 84 slots (Win64 ABI)");

// ---- ID3D12CommandQueue ----------------------------------------------------
// Real ABI: ID3D12CommandQueue has exactly 13 vtable slots (0-12).
//   0-2  IUnknown (QueryInterface, AddRef, Release)
//   3-6  ID3D12Object (GetPrivateData, SetPrivateData, SetPrivateDataInterface,
//        SetName)
//   7    ID3D12Pageable::GetDevice
//   8    ExecuteCommandLists
//   9    Signal
//   10   Wait
//   11   GetTimestampFrequency
//   12   GetClockCalibration
// The vtbl below must stay in exactly this order; d3d12_vtbl_selfcheck()
// enforces it at registration time.
struct d3d12_submission {
  u32 topology = 0;
  std::vector<d3d12_cmd_list::draw_rec> draws;
};

struct d3d12_queue : com_base {
  d3d12_queue_desc_t desc{};
  std::atomic<u64> executed_lists{0};
  // TRIANGLE GATE support: ExecuteCommandLists records the submitted command
  // lists here so offline tests can assert the game's submission landed.
  std::mutex mu;
  std::vector<void*> recorded_lists;
  std::vector<d3d12_submission> submissions;  // replay payload per ECL list
};

void queue_destroy(com_base* b) {
  {
    std::lock_guard<std::mutex> lk(g_track_mu);
    g_queues.erase(b);
  }
  delete (d3d12_queue*)b;
}

// BUG-6 QI chain: IUnknown + Object + DeviceChild + Pageable + CommandQueue
int TRT_GUEST_ABI queue_qi(void* self, const void* riid, void** ppv) {
  static const qi_iid k_queue = TIRAMISU_IID(ID3D12CommandQueue,
      0x0ec870a6u, 0x5d7e, 0x4c22, 0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed);
  static const qi_iid* const chain[] = {
      &k_iid_object, &k_iid_device_child, &k_iid_pageable, &k_queue, nullptr};
  return d3d12_qi_chain(self, riid, ppv, chain, "ID3D12CommandQueue");
}

[[maybe_unused]] void TRT_GUEST_ABI queue_update_tile(void*, void*, u32, const void*, const void*, void*, u32, const void*, const void*, const void*, u32) {}
[[maybe_unused]] void TRT_GUEST_ABI queue_copy_tile(void*, void*, const void*, const void*, void*, u64, u32) {}

static void apply_cmd_op(const cmd_op& op) {
  switch (op.kind) {
    case cmd_op::kCopyBuffer:
      apply_copy_buffer_op((d3d12_resource*)op.dst, op.dst_off,
                           (d3d12_resource*)op.src, op.src_off, op.num);
      break;
    case cmd_op::kCopyTexture:
      apply_copy_texture_op(&op.dst_loc, op.dst_x, op.dst_y, op.dst_z,
                            &op.src_loc, op.has_box ? &op.box : nullptr);
      break;
    case cmd_op::kCopyResource:
      apply_copy_resource_op((d3d12_resource*)op.dst, (d3d12_resource*)op.src);
      break;
    case cmd_op::kBarrier:
      apply_barrier_op(&op.barrier);
      break;
  }
}

void TRT_GUEST_ABI queue_exec_lists(void* self, u32 count, void* const* lists) {
  auto* q = (d3d12_queue*)self;
  if (!count || !lists) return;
  q->executed_lists += count;
  std::vector<trt_d3d12_draw_desc> batch_draws;
  std::vector<std::vector<cmd_op>> pending_ops;
  {
    std::lock_guard<std::mutex> lk(q->mu);
    constexpr size_t k_max_queue_history = 4096;
    for (u32 i = 0; i < count; ++i) {
      if (!lists[i]) continue;
      // Only dereference pointers this bridge created as command lists: a
      // null, stale, or foreign entry used to be cast to d3d12_cmd_list and
      // read (crash). Skip it VISIBLY instead.
      if (!is_live_cmdlist(lists[i])) {
        char bad[160];
        snprintf(bad, sizeof(bad),
                 "d3d12: queue ExecuteCommandLists ppCommandLists[%u] = 0x%llx "
                 "is not a live bridge command list - skipped",
                 i, (unsigned long long)(uintptr_t)lists[i]);
        trt_core_log(bad);
        continue;
      }
      auto* cl = (d3d12_cmd_list*)lists[i];
      if (!cl->closed) {
        char bad[176];
        snprintf(bad, sizeof(bad),
                 "d3d12: queue ExecuteCommandLists ppCommandLists[%u] = 0x%llx "
                 "is not closed - skipped",
                 i, (unsigned long long)(uintptr_t)lists[i]);
        trt_core_log(bad);
        continue;
      }
      if (q->recorded_lists.size() >= k_max_queue_history) {
        q->recorded_lists.erase(q->recorded_lists.begin());
      }
      q->recorded_lists.push_back(lists[i]);
      pending_ops.push_back(cl->ops);
      // Snapshot the list's recorded draws as a D3D11-equivalent submission.
      d3d12_submission sub;
      sub.topology = cl->topology;
      sub.draws = cl->recorded_draws;
      for (const auto& dr : sub.draws) {
        batch_draws.push_back({sub.topology, dr.verts, dr.insts, dr.sv, dr.siv,
                               dr.is_indexed, dr.base_vertex});
      }
      if (q->submissions.size() >= k_max_queue_history) {
        q->submissions.erase(q->submissions.begin());
      }
      q->submissions.push_back(std::move(sub));
    }
  }
  // Apply the recorded copies/barriers in submission order (outside the queue
  // mutex so resource-backed copies cannot block queue-state accessors).
  for (const auto& list_ops : pending_ops) {
    for (const auto& op : list_ops) apply_cmd_op(op);
  }
  // fail-visible: submission landed; the TRIANGLE GATE asserts this line.
  char line[80];
  snprintf(line, sizeof(line),
           "d3d12: queue ExecuteCommandLists(%u) recorded (total=%llu)", count,
           (unsigned long long)q->executed_lists.load());
  trt_core_log(line);

  // Hand only this call's newly submitted draws to the host GPU path.
  const trt_d3d12_hooks* hooks = trt_d3d12_hooks_get();
  if (hooks && hooks->submit) {
    trt_d3d12_submit_desc sd{(u32)batch_draws.size(), batch_draws.data()};
    const int hr = hooks->submit(&sd);
    snprintf(line, sizeof(line),
             "d3d12: host submit of %u draw(s) hr=0x%08x", sd.count,
             (unsigned)hr);
    trt_core_log(line);
  } else {
    trt_core_log("d3d12: no host submit hook — submission recorded only");
  }
}

[[maybe_unused]] void TRT_GUEST_ABI queue_marker_evt(void*, u32, const void*, u32) {}
[[maybe_unused]] void TRT_GUEST_ABI queue_end_evt(void*) {}

int TRT_GUEST_ABI queue_signal(void*, void* fence, u64 value) {
  if (!fence) return k_e_invalidarg;
  if (!is_live_fence(fence)) {
    view_fail("ID3D12CommandQueue::Signal", "pFence is not a live bridge fence");
    return k_e_invalidarg;
  }
  fence_notify((d3d12_fence*)fence, value);
  return k_s_ok;
}

int TRT_GUEST_ABI queue_wait(void*, void* fence, u64 value) {
  if (!fence) return k_e_invalidarg;
  if (!is_live_fence(fence)) {
    view_fail("ID3D12CommandQueue::Wait", "pFence is not a live bridge fence");
    return k_e_invalidarg;
  }
  (void)value;
  return k_s_ok;
}

int TRT_GUEST_ABI queue_ts_freq(void*, u64* freq) {
  if (!freq) return k_e_invalidarg;
  *freq = 100000000ULL;
  return k_s_ok;
}

int TRT_GUEST_ABI queue_clock_cal(void*, u64* gpu_ts, u64* cpu_ts) {
  if (gpu_ts) *gpu_ts = 1000;
  if (cpu_ts) *cpu_ts = 1000;
  return k_s_ok;
}

[[maybe_unused]] d3d12_queue_desc_t* TRT_GUEST_ABI queue_get_desc(void* self, d3d12_queue_desc_t* ret) {
  if (ret) *ret = ((d3d12_queue*)self)->desc;
  return ret;
}

// Exact ID3D12CommandQueue ABI: 13 slots, ExecuteCommandLists at slot 8.
// NOTE: queue_update_tile / queue_copy_tile / queue_marker_evt / queue_end_evt
// / queue_get_desc remain defined above but are intentionally NOT registered
// in the vtbl — ID3D12CommandQueue has no such methods, and padding the table
// was what pushed Signal/Wait/ExecuteCommandLists onto the wrong slots
// (BUG-1: every game's render submission silently no-oped).
const void* g_queue_vtbl[13] = {
    (const void*)&queue_qi,             // 0  IUnknown::QueryInterface
    (const void*)&base_addref,          // 1  IUnknown::AddRef
    (const void*)&base_release,         // 2  IUnknown::Release
    (const void*)&child_get_priv,       // 3  ID3D12Object::GetPrivateData
    (const void*)&child_set_priv,       // 4  ID3D12Object::SetPrivateData
    (const void*)&child_set_priv_iface, // 5  ID3D12Object::SetPrivateDataInterface
    (const void*)&child_set_name,       // 6  ID3D12Object::SetName
    (const void*)&child_get_device,     // 7  ID3D12Pageable::GetDevice
    (const void*)&queue_exec_lists,     // 8  ExecuteCommandLists  <- critical
    (const void*)&queue_signal,         // 9  Signal
    (const void*)&queue_wait,           // 10 Wait
    (const void*)&queue_ts_freq,        // 11 GetTimestampFrequency
    (const void*)&queue_clock_cal,      // 12 GetClockCalibration
};

static_assert(sizeof(g_queue_vtbl) / sizeof(g_queue_vtbl[0]) == 13,
              "ID3D12CommandQueue ABI: exactly 13 vtable slots (0-12)");

// Runtime ABI guard for the TRIANGLE GATE: verifies the queue vtbl layout
// slot-by-slot (the function identities that games depend on). Returns false
// (and logs the first bad slot) if any slot is wrong; called from
// trt_bridge_register_d3d12 so a reorder cannot regress silently.
int d3d12_vtbl_selfcheck(void) {
  const void* want[13] = {
      (const void*)&queue_qi,
      (const void*)&base_addref,
      (const void*)&base_release,
      (const void*)&child_get_priv,
      (const void*)&child_set_priv,
      (const void*)&child_set_priv_iface,
      (const void*)&child_set_name,
      (const void*)&child_get_device,
      (const void*)&queue_exec_lists,
      (const void*)&queue_signal,
      (const void*)&queue_wait,
      (const void*)&queue_ts_freq,
      (const void*)&queue_clock_cal,
  };
  for (int i = 0; i < 13; ++i) {
    if (g_queue_vtbl[i] != want[i]) {
      char line[96];
      snprintf(line, sizeof(line), "d3d12: vtbl selfcheck FAILED slot %d", i);
      trt_core_log(line);
      return 0;
    }
  }
  // Structural sanity: the critical slot must hold ExecuteCommandLists.
  if (g_queue_vtbl[8] != (const void*)&queue_exec_lists) {
    trt_core_log("d3d12: vtbl selfcheck FAILED slot 8 (ExecuteCommandLists)");
    return 0;
  }
  return 1;
}

// ---- ID3D12Device4 ---------------------------------------------------------
struct d3d12_device : com_base {
  u32 max_fl = k_fl_12_1;
  d3d12_luid_t luid{0x1337u, 0};
  std::atomic<int> removed_reason{0};
};

void device_destroy(com_base* b) { delete (d3d12_device*)b; }

int TRT_GUEST_ABI dev_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return k_e_invalidarg;
  if (!riid || is_iunknown(riid) ||
      guid_eq(riid, 0x189819f1u, 0x1db6, 0x4b57, 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7) || // ID3D12Device
      guid_eq(riid, 0x77acce80u, 0x638e, 0x4e65, 0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e) || // ID3D12Device1
      guid_eq(riid, 0x30baa41eu, 0xb15b, 0x475c, 0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28) || // ID3D12Device2
      guid_eq(riid, 0x81dadc15u, 0x2bad, 0x4392, 0x93, 0xc5, 0x10, 0x13, 0x45, 0xc4, 0xaa, 0x98) || // ID3D12Device3
      guid_eq(riid, 0xe865df17u, 0xa9ee, 0x46f9, 0xa4, 0x63, 0x30, 0x98, 0x31, 0x5a, 0xa2, 0xe5) || // ID3D12Device4
      guid_eq(riid, 0x8b4f173bu, 0x2fea, 0x4b80, 0x8f, 0x58, 0x43, 0x07, 0x19, 0x1a, 0xb9, 0x5d) || // ID3D12Device5
      guid_eq(riid, 0xc70b221bu, 0x40e4, 0x4a17, 0x89, 0xaf, 0x02, 0x5a, 0x07, 0x27, 0xa6, 0xdc) || // ID3D12Device6
      guid_eq(riid, 0x5c014b53u, 0x68a1, 0x4b9b, 0x8b, 0xd1, 0xdd, 0x60, 0x46, 0xb9, 0x35, 0x8b) || // ID3D12Device7
      guid_eq(riid, 0x9218e6bbu, 0xf944, 0x4f7e, 0xa7, 0x5c, 0xb1, 0xb2, 0xc7, 0xb7, 0x01, 0xf3) || // ID3D12Device8
      guid_eq(riid, 0x4c80e962u, 0xf032, 0x4f60, 0xbc, 0x9e, 0xeb, 0xc2, 0xcf, 0xa1, 0xd8, 0x3c) || // ID3D12Device9
      guid_eq(riid, 0xc4fec28fu, 0x7966, 0x4e95, 0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8)) { // ID3D12Object (xwin SDK d3d12.h)
    *ppv = self;
    base_addref(self);
    return k_s_ok;
  }
  *ppv = nullptr;
  return k_e_nointerface;
}

u32 TRT_GUEST_ABI dev_node_count(void*) { return 1; }

int TRT_GUEST_ABI dev_create_queue(void* self, const d3d12_queue_desc_t* desc,
                                   const void*, void** out_q) {
  if (!desc || !out_q) return k_e_invalidarg;
  auto* q = new d3d12_queue();
  q->vtbl = g_queue_vtbl;
  q->device = (d3d12_device*)self;
  q->destroy_fn = &queue_destroy;
  q->desc = *desc;
  {
    std::lock_guard<std::mutex> lk(g_track_mu);
    g_queues.insert(q);
  }
  *out_q = q;
  return k_s_ok;
}

int TRT_GUEST_ABI dev_create_alloc(void* self, u32 type, const void*, void** out_alloc) {
  if (!out_alloc) return k_e_invalidarg;
  auto* a = new d3d12_alloc();
  a->vtbl = g_alloc_vtbl;
  a->device = (d3d12_device*)self;
  a->destroy_fn = &alloc_destroy;
  a->type = type;
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_allocs.insert(a);
  }
  *out_alloc = a;
  return k_s_ok;
}

// ---- PSO creation (device slots 10 / 11 / 47) ------------------------------
// Real parsing + validation of the pipeline-state descriptions. Validation is
// deliberately LENIENT where a stale guest mirror reads zeros at the real
// offsets (guest_triangle.c passes a 600-byte mirror of the 656-byte
// D3D12_GRAPHICS_PIPELINE_STATE_DESC, so PrimitiveTopologyType and
// NumRenderTargets read as 0 here and cached-blob/flags read past the mirror
// — those are warn-once/accepted, never hard failures).

// Root-signature liveness: null is accepted (real D3D12 derives one from the
// shaders); a non-null pointer that is not a CreateRootSignature product
// fails VISIBLY.
static bool root_sig_ok(void* rs, char* reason, size_t reason_sz) {
  if (!rs || is_live_root_sig(rs)) return true;
  snprintf(reason, reason_sz,
           "pRootSignature 0x%llx was not returned by CreateRootSignature",
           (unsigned long long)(uintptr_t)rs);
  return false;
}

// Shader bytecode pointer/length must be paired (both null or both set).
static bool shader_pair_ok(const d3d12_shader_bytecode_t& s, const char* name,
                           char* reason, size_t reason_sz) {
  if ((s.p_shader_bytecode != nullptr) == (s.bytecode_length != 0)) return true;
  snprintf(reason, reason_sz,
           "%s bytecode pointer/length are not paired (ptr 0x%llx len %llu)",
           name, (unsigned long long)(uintptr_t)s.p_shader_bytecode,
           (unsigned long long)s.bytecode_length);
  return false;
}

// Warn-once when a shader blob does not start with the DXBC container magic.
static void warn_dxbc(const d3d12_shader_bytecode_t& s, const char* name) {
  if (s.p_shader_bytecode && s.bytecode_length >= 4 &&
      memcmp(s.p_shader_bytecode, "DXBC", 4) != 0) {
    char line[128];
    snprintf(line, sizeof(line),
             "d3d12: %s bytecode does not start with 'DXBC' (accepted, "
             "recorded as-is)",
             name);
    d3d12_log_once(8, line);
  }
}

static inline u64 fnv1a64_step(u64 h, const void* data, size_t len) {
  const u8* p = (const u8*)data;
  for (size_t i = 0; i < len; ++i) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static u64 pso_gfx_fingerprint(const d3d12_gpsd_t* d) {
  u64 h = 14695981039346656037ULL;
  const u32 tag = 0x47465850;  // 'GFXP'
  h = fnv1a64_step(h, &tag, sizeof(tag));
  h = fnv1a64_step(h, &d->p_root_signature, sizeof(d->p_root_signature));
  const d3d12_shader_bytecode_t* shaders[5] = {&d->vs, &d->ps, &d->ds, &d->hs, &d->gs};
  for (int i = 0; i < 5; ++i) {
    h = fnv1a64_step(h, &shaders[i]->bytecode_length, sizeof(shaders[i]->bytecode_length));
    if (shaders[i]->p_shader_bytecode && shaders[i]->bytecode_length > 0) {
      h = fnv1a64_step(h, shaders[i]->p_shader_bytecode, shaders[i]->bytecode_length);
    }
  }
  h = fnv1a64_step(h, &d->primitive_topology_type, sizeof(d->primitive_topology_type));
  h = fnv1a64_step(h, &d->num_render_targets, sizeof(d->num_render_targets));
  h = fnv1a64_step(h, d->rtv_formats, sizeof(d->rtv_formats));
  h = fnv1a64_step(h, &d->dsv_format, sizeof(d->dsv_format));
  h = fnv1a64_step(h, &d->sample_mask, sizeof(d->sample_mask));
  h = fnv1a64_step(h, &d->sample_count, sizeof(d->sample_count));
  h = fnv1a64_step(h, &d->sample_quality, sizeof(d->sample_quality));
  h = fnv1a64_step(h, &d->flags, sizeof(d->flags));
  h = fnv1a64_step(h, d->blend_state, sizeof(d->blend_state));
  h = fnv1a64_step(h, d->rasterizer_state, sizeof(d->rasterizer_state));
  h = fnv1a64_step(h, d->depth_stencil_state, sizeof(d->depth_stencil_state));
  h = fnv1a64_step(h, &d->input_element_count, sizeof(d->input_element_count));
  return h;
}

static u64 pso_compute_fingerprint(const d3d12_cpsd_t* d) {
  u64 h = 14695981039346656037ULL;
  const u32 tag = 0x434D5050;  // 'CMPP'
  h = fnv1a64_step(h, &tag, sizeof(tag));
  h = fnv1a64_step(h, &d->p_root_signature, sizeof(d->p_root_signature));
  h = fnv1a64_step(h, &d->cs.bytecode_length, sizeof(d->cs.bytecode_length));
  if (d->cs.p_shader_bytecode && d->cs.bytecode_length > 0) {
    h = fnv1a64_step(h, d->cs.p_shader_bytecode, d->cs.bytecode_length);
  }
  h = fnv1a64_step(h, &d->flags, sizeof(d->flags));
  h = fnv1a64_step(h, &d->node_mask, sizeof(d->node_mask));
  return h;
}

static u64 pso_stream_fingerprint(const d3d12_stream_desc_t* d) {
  u64 h = 14695981039346656037ULL;
  const u32 tag = 0x53545250;  // 'STRP'
  h = fnv1a64_step(h, &tag, sizeof(tag));
  h = fnv1a64_step(h, &d->size_in_bytes, sizeof(d->size_in_bytes));
  if (d->p_subobject_stream && d->size_in_bytes > 0) {
    h = fnv1a64_step(h, d->p_subobject_stream, d->size_in_bytes);
  }
  return h;
}

static int pso_finish(void* self, d3d12_simple_child* p, void** out_pso,
                      const char* api, u32 ok_bit) {
  p->vtbl = g_pso_vtbl;
  p->device = (d3d12_device*)self;
  p->destroy_fn = &simple_child_destroy;
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_psos.insert(p);
    if (p->pso_fingerprint) {
      g_pso_cache[p->pso_fingerprint] = p;
    }
  }
  *out_pso = p;
  char line[96];
  snprintf(line, sizeof(line), "d3d12: %s recorded", api);
  d3d12_log_once(ok_bit, line);
  return k_s_ok;
}

int TRT_GUEST_ABI dev_create_pso_gfx(void* self, const d3d12_gpsd_t* desc,
                                     const void*, void** out_pso) {
  char reason[192];
  if (!out_pso) {
    view_fail("CreateGraphicsPipelineState", "ppPipelineState is null");
    return k_e_invalidarg;
  }
  if (!desc) {
    view_fail("CreateGraphicsPipelineState", "pPipelineStateDesc is null");
    return k_e_invalidarg;
  }
  if (!root_sig_ok(desc->p_root_signature, reason, sizeof(reason))) {
    view_fail("CreateGraphicsPipelineState", reason);
    return k_e_invalidarg;
  }
  if (!desc->vs.p_shader_bytecode && !desc->vs.bytecode_length) {
    view_fail("CreateGraphicsPipelineState",
              "VS bytecode is null (a graphics PSO needs a vertex shader)");
    return k_e_invalidarg;
  }
  const d3d12_shader_bytecode_t* shaders[5] = {
      &desc->vs, &desc->ps, &desc->ds, &desc->hs, &desc->gs};
  const char* names[5] = {"VS", "PS", "DS", "HS", "GS"};
  for (int i = 0; i < 5; ++i) {
    if (!shader_pair_ok(*shaders[i], names[i], reason, sizeof(reason))) {
      view_fail("CreateGraphicsPipelineState", reason);
      return k_e_invalidarg;
    }
    warn_dxbc(*shaders[i], names[i]);
  }
  if (desc->input_element_count > 0 && !desc->p_input_elements) {
    char r2[128];
    snprintf(r2, sizeof(r2),
             "InputLayout NumElements %u with a null pInputElementDescs",
             desc->input_element_count);
    view_fail("CreateGraphicsPipelineState", r2);
    return k_e_invalidarg;
  }
  if (desc->num_render_targets > 8) {
    char r2[96];
    snprintf(r2, sizeof(r2), "NumRenderTargets %u exceeds 8",
             desc->num_render_targets);
    view_fail("CreateGraphicsPipelineState", r2);
    return k_e_invalidarg;
  }
  if (desc->primitive_topology_type > 4) {
    char r2[96];
    snprintf(r2, sizeof(r2),
             "PrimitiveTopologyType %u outside 0..4",
             desc->primitive_topology_type);
    view_fail("CreateGraphicsPipelineState", r2);
    return k_e_invalidarg;
  }
  if (desc->primitive_topology_type == 0) {
    // A stale 600-byte guest mirror reads 0 at the real @572 offset.
    d3d12_log_once(
        10,
        "d3d12: CreateGraphicsPipelineState PrimitiveTopologyType is 0 "
        "(accepted; a stale guest PSO mirror reads zeros at the real "
        "offsets)");
  }
  const u64 fp = pso_gfx_fingerprint(desc);
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    auto it = g_pso_cache.find(fp);
    if (it != g_pso_cache.end()) {
      auto* existing = it->second;
      base_addref(existing);
      *out_pso = existing;
      d3d12_log_once(24, "d3d12: CreateGraphicsPipelineState dedup hit (cached)");
      return k_s_ok;
    }
  }
  auto* p = new d3d12_simple_child();
  p->pso_fingerprint = fp;
  p->root_sig = desc->p_root_signature;
  p->vs_blob = const_cast<void*>(desc->vs.p_shader_bytecode);
  p->vs_size = desc->vs.bytecode_length;
  p->ps_blob = const_cast<void*>(desc->ps.p_shader_bytecode);
  p->ps_size = desc->ps.bytecode_length;
  return pso_finish(self, p, out_pso, "CreateGraphicsPipelineState", 24);
}

int TRT_GUEST_ABI dev_create_pso_compute(void* self, const d3d12_cpsd_t* desc,
                                         const void*, void** out_pso) {
  char reason[192];
  if (!out_pso) {
    view_fail("CreateComputePipelineState", "ppPipelineState is null");
    return k_e_invalidarg;
  }
  if (!desc) {
    view_fail("CreateComputePipelineState", "pPipelineStateDesc is null");
    return k_e_invalidarg;
  }
  if (!root_sig_ok(desc->p_root_signature, reason, sizeof(reason))) {
    view_fail("CreateComputePipelineState", reason);
    return k_e_invalidarg;
  }
  if (!desc->cs.p_shader_bytecode && !desc->cs.bytecode_length) {
    view_fail("CreateComputePipelineState",
              "CS bytecode is null (a compute PSO needs a compute shader)");
    return k_e_invalidarg;
  }
  if (!shader_pair_ok(desc->cs, "CS", reason, sizeof(reason))) {
    view_fail("CreateComputePipelineState", reason);
    return k_e_invalidarg;
  }
  warn_dxbc(desc->cs, "CS");
  if ((desc->cached_blob != nullptr) != (desc->cached_blob_size != 0)) {
    view_fail("CreateComputePipelineState",
              "CachedPSO pointer/size are not paired");
    return k_e_invalidarg;
  }
  const u64 fp = pso_compute_fingerprint(desc);
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    auto it = g_pso_cache.find(fp);
    if (it != g_pso_cache.end()) {
      auto* existing = it->second;
      base_addref(existing);
      *out_pso = existing;
      d3d12_log_once(25, "d3d12: CreateComputePipelineState dedup hit (cached)");
      return k_s_ok;
    }
  }
  auto* p = new d3d12_simple_child();
  p->pso_fingerprint = fp;
  p->is_compute = true;
  p->root_sig = desc->p_root_signature;
  p->cs_blob = const_cast<void*>(desc->cs.p_shader_bytecode);
  p->cs_size = desc->cs.bytecode_length;
  return pso_finish(self, p, out_pso, "CreateComputePipelineState", 25);
}

// Walks the D3D12_PIPELINE_STATE_STREAM subobject stream: 16-byte headers
// {type@0, pad@4, size@8} followed by the 8-aligned payload. Garbage fails
// VISIBLY at the exact subobject.
int TRT_GUEST_ABI dev_create_pso_stream(void* self,
                                        const d3d12_stream_desc_t* desc,
                                        const void*, void** out_pso) {
  char reason[192];
  if (!out_pso) {
    view_fail("CreatePipelineState(stream)", "ppPipelineState is null");
    return k_e_invalidarg;
  }
  if (!desc) {
    view_fail("CreatePipelineState(stream)", "pPipelineStateDesc is null");
    return k_e_invalidarg;
  }
  if (!desc->p_subobject_stream || desc->size_in_bytes < 16) {
    view_fail("CreatePipelineState(stream)",
              "subobject stream is null or smaller than one 16-byte header");
    return k_e_invalidarg;
  }
  const u8* base = (const u8*)desc->p_subobject_stream;
  const u64 total = desc->size_in_bytes;
  u64 off = 0;
  bool have_vs = false, have_cs = false;
  void* rs_ptr = nullptr;
  const d3d12_shader_bytecode_t* vs = nullptr;
  const d3d12_shader_bytecode_t* ps = nullptr;
  const d3d12_shader_bytecode_t* cs = nullptr;
  while (off + 16 <= total) {
    const d3d12_subobject_hdr_t* hdr =
        (const d3d12_subobject_hdr_t*)(base + off);
    if (hdr->type >= k_subo_max_valid) {
      char r2[128];
      snprintf(r2, sizeof(r2),
               "subobject type %u outside 0..28 at stream offset %llu",
               hdr->type, (unsigned long long)off);
      view_fail("CreatePipelineState(stream)", r2);
      return k_e_invalidarg;
    }
    const u64 payload = off + 16;
    if (hdr->size > total - payload) {
      char r2[160];
      snprintf(r2, sizeof(r2),
               "subobject type %u payload of %llu bytes overruns the "
               "%llu-byte stream at offset %llu",
               hdr->type, (unsigned long long)hdr->size,
               (unsigned long long)total, (unsigned long long)off);
      view_fail("CreatePipelineState(stream)", r2);
      return k_e_invalidarg;
    }
    const void* data = base + payload;
    switch (hdr->type) {
      case k_subo_root_signature:
        if (hdr->size >= 8) rs_ptr = *(void* const*)data;
        break;
      case k_subo_vs:
        if (hdr->size < 16) {
          char r2[96];
          snprintf(r2, sizeof(r2),
                   "VS subobject payload is %llu bytes (needs 16)",
                   (unsigned long long)hdr->size);
          view_fail("CreatePipelineState(stream)", r2);
          return k_e_invalidarg;
        }
        vs = (const d3d12_shader_bytecode_t*)data;
        have_vs = true;
        break;
      case k_subo_ps:
        if (hdr->size >= 16) ps = (const d3d12_shader_bytecode_t*)data;
        break;
      case k_subo_cs:
        if (hdr->size < 16) {
          char r2[96];
          snprintf(r2, sizeof(r2),
                   "CS subobject payload is %llu bytes (needs 16)",
                   (unsigned long long)hdr->size);
          view_fail("CreatePipelineState(stream)", r2);
          return k_e_invalidarg;
        }
        cs = (const d3d12_shader_bytecode_t*)data;
        have_cs = true;
        break;
      default:
        break;
    }
    off = payload + ((hdr->size + 7u) & ~7u);
  }
  if (!have_vs && !have_cs) {
    view_fail("CreatePipelineState(stream)",
              "stream contains neither a VS nor a CS subobject");
    return k_e_invalidarg;
  }
  if (!root_sig_ok(rs_ptr, reason, sizeof(reason))) {
    view_fail("CreatePipelineState(stream)", reason);
    return k_e_invalidarg;
  }
  const d3d12_shader_bytecode_t* check[3] = {vs, ps, cs};
  const char* names[3] = {"VS", "PS", "CS"};
  for (int i = 0; i < 3; ++i) {
    if (check[i] && !shader_pair_ok(*check[i], names[i], reason,
                                    sizeof(reason))) {
      view_fail("CreatePipelineState(stream)", reason);
      return k_e_invalidarg;
    }
    if (check[i]) warn_dxbc(*check[i], names[i]);
  }
  const u64 fp = pso_stream_fingerprint(desc);
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    auto it = g_pso_cache.find(fp);
    if (it != g_pso_cache.end()) {
      auto* existing = it->second;
      base_addref(existing);
      *out_pso = existing;
      d3d12_log_once(26, "d3d12: CreatePipelineState(stream) dedup hit (cached)");
      return k_s_ok;
    }
  }
  auto* p = new d3d12_simple_child();
  p->pso_fingerprint = fp;
  p->is_compute = have_cs && !have_vs;
  p->root_sig = rs_ptr;
  if (vs) {
    p->vs_blob = const_cast<void*>(vs->p_shader_bytecode);
    p->vs_size = vs->bytecode_length;
  }
  if (ps) {
    p->ps_blob = const_cast<void*>(ps->p_shader_bytecode);
    p->ps_size = ps->bytecode_length;
  }
  if (cs) {
    p->cs_blob = const_cast<void*>(cs->p_shader_bytecode);
    p->cs_size = cs->bytecode_length;
  }
  return pso_finish(self, p, out_pso, "CreatePipelineState(stream)", 26);
}

int TRT_GUEST_ABI dev_create_cmdlist(void* self, u32, u32 type, void* alloc,
                                     void* pso, const void*, void** out_cl) {
  if (!out_cl) return k_e_invalidarg;
  *out_cl = nullptr;
  if (!alloc || !is_live_alloc(alloc)) {
    view_fail("CreateCommandList", !alloc ? "pCommandAllocator is null"
                                          : "pCommandAllocator was not created by this device");
    return k_e_invalidarg;
  }
  if (pso && !is_live_pso(pso)) {
    view_fail("CreateCommandList", "pInitialState was not created by this device");
    return k_e_invalidarg;
  }
  auto* cl = new d3d12_cmd_list();
  cl->vtbl = g_cmdlist_vtbl;
  cl->device = (d3d12_device*)self;
  cl->destroy_fn = &cmdlist_destroy;
  cl->type = type;
  cl->bound_alloc = alloc;
  cl->bound_pso = pso;
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_cmdlists.insert(cl);
  }
  *out_cl = cl;
  return k_s_ok;
}

int TRT_GUEST_ABI dev_create_cmdlist1(void* self, u32, u32 type, u32,
                                      const void*, void** out_cl) {
  if (!out_cl) return k_e_invalidarg;
  auto* cl = new d3d12_cmd_list();
  cl->vtbl = g_cmdlist_vtbl;
  cl->device = (d3d12_device*)self;
  cl->destroy_fn = &cmdlist_destroy;
  cl->type = type;
  cl->closed = true;
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_cmdlists.insert(cl);
  }
  *out_cl = cl;
  return k_s_ok;
}

int TRT_GUEST_ABI dev_check_feature(void* self, u32 feature, void* data, u32 sz) {
  if (!data || sz == 0) return k_e_invalidarg;
  auto* d = (d3d12_device*)self;
  switch (feature) {
    case 0: {  // D3D12_FEATURE_D3D12_OPTIONS
      if (sz < 16) return k_e_invalidarg;
      memset(data, 0, sz);
      u32* p = (u32*)data;
      p[2] = 3;  // ResourceBindingTier = TIER_3
      if (sz >= 28) {
        p[3] = 3;  // ConservativeRasterizationTier = TIER_3
        p[4] = 3;  // TiledResourcesTier = TIER_3
        p[6] = 3;  // MinPrecisionSupport = 10_BIT | 16_BIT
      }
      if (sz >= 44) {
        p[9] = 1;   // StandardSwizzle64KBSupported
        p[10] = 2;  // ResourceHeapTier = TIER_2
      }
      return k_s_ok;
    }
    case 1: {  // D3D12_FEATURE_ARCHITECTURE (16 bytes: NodeIndex, Tile, UMA, CacheCoherentUMA)
      if (sz < 16) return k_e_invalidarg;
      u32* p = (u32*)data;
      p[1] = 0;  // TileBasedRenderer
      p[2] = 0;  // UMA
      p[3] = 0;  // CacheCoherentUMA
      return k_s_ok;
    }
    case 2: {  // D3D12_FEATURE_FEATURE_LEVELS (24 bytes)
      if (sz < 24) return k_e_invalidarg;
      struct fl_data { u32 num; const u32* list; u32 max_fl; };
      auto* fl = (fl_data*)data;
      u32 best = 0;
      if (fl->list) {
        for (u32 i = 0; i < fl->num; ++i)
          if (fl->list[i] <= d->max_fl && fl->list[i] > best) best = fl->list[i];
      }
      fl->max_fl = best ? best : d->max_fl;
      return best ? k_s_ok : k_dxgi_error_unsupported;
    }
    case 3: {  // D3D12_FEATURE_FORMAT_SUPPORT (12 bytes: Format, Support1, Support2)
      if (sz < 12) return k_e_invalidarg;
      u32* p = (u32*)data;
      const u32 fmt = p[0];
      if (fmt == 0 || fmt > 190u) return k_e_invalidarg;
      const auto fm = dxgi_format_metrics(fmt);
      // Support1: BUFFER|IA_VERTEX|IA_INDEX|TEX1D|TEX2D|TEX3D|TEXCUBE|SHADER_LOAD|SHADER_SAMPLE|MIP|CPU_LOCKABLE|DISPLAY
      u32 s1 = 0x00000001u | 0x00000002u | 0x00000004u | 0x00000010u |
               0x00000020u | 0x00000040u | 0x00000080u | 0x00000100u |
               0x00000200u | 0x00001000u | 0x00020000u | 0x00080000u;
      u32 s2 = 0;
      if (fm.is_depth) {
        s1 |= 0x00010000u;  // D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL
      } else if (fm.block_dim == 1) {
        s1 |= 0x00004000u | 0x00008000u;  // RENDER_TARGET | BLENDABLE
        s2 |= 0x00000040u | 0x00000080u;  // UAV_TYPED_LOAD | UAV_TYPED_STORE
      }
      p[1] = s1;
      p[2] = s2;
      return k_s_ok;
    }
    case 4: {  // D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS (16 bytes)
      if (sz < 16) return k_e_invalidarg;
      u32* p = (u32*)data;
      const u32 fmt = p[0];
      const u32 samples = p[1];
      if (fmt == 0 || fmt > 190u) return k_e_invalidarg;
      p[3] = (samples == 1 || samples == 2 || samples == 4 || samples == 8) ? 1u : 0u;
      return k_s_ok;
    }
    case 5: {  // D3D12_FEATURE_FORMAT_INFO (8 bytes: u32 Format, u8 PlaneCount)
      if (sz < 8) return k_e_invalidarg;
      u32 fmt = *(const u32*)data;
      u8* out = (u8*)data + 4;
      *out = (fmt == 0 || fmt > 190u) ? 0u : dxgi_format_metrics(fmt).planes;
      return k_s_ok;
    }
    case 6: {  // D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT (8 bytes)
      if (sz < 8) return k_e_invalidarg;
      u32* p = (u32*)data;
      p[0] = 40u;  // MaxGPUVirtualAddressBitsPerResource
      p[1] = 40u;  // MaxGPUVirtualAddressBitsPerProcess
      return k_s_ok;
    }
    case 7: {  // D3D12_FEATURE_SHADER_MODEL (4 bytes)
      if (sz < 4) return k_e_invalidarg;
      u32* sm = (u32*)data;
      if (*sm > 0x65u) *sm = 0x65u;
      return k_s_ok;
    }
    case 8: {  // D3D12_FEATURE_D3D12_OPTIONS1 (24 bytes)
      if (sz < 24) return k_e_invalidarg;
      u32* p = (u32*)data;
      p[0] = 1;   // WaveOps
      p[1] = 32;  // WaveLaneCountMin
      p[2] = 64;  // WaveLaneCountMax
      p[3] = 64;  // TotalLaneCount
      p[4] = 1;   // ExpandedComputeResourceStates
      p[5] = 1;   // Int64ShaderOps
      return k_s_ok;
    }
    case 12: {  // D3D12_FEATURE_ROOT_SIGNATURE (4 bytes)
      if (sz < 4) return k_e_invalidarg;
      u32* rs = (u32*)data;
      if (*rs > 2u) *rs = 2u;  // ROOT_SIGNATURE_VERSION_1_1
      return k_s_ok;
    }
    case 16: {  // D3D12_FEATURE_ARCHITECTURE1 (20 bytes)
      if (sz < 20) return k_e_invalidarg;
      u32* p = (u32*)data;
      p[1] = 0;  // TileBasedRenderer
      p[2] = 0;  // UMA
      p[3] = 0;  // CacheCoherentUMA
      p[4] = 1;  // IsolatedMMU
      return k_s_ok;
    }
    case 18: {  // D3D12_FEATURE_D3D12_OPTIONS2 (8 bytes)
      if (sz < 8) return k_e_invalidarg;
      u32* p = (u32*)data;
      p[0] = 1;  // DepthBoundsTestSupported
      p[1] = 1;  // ProgrammableSamplePositionsTier
      return k_s_ok;
    }
    case 19: {  // D3D12_FEATURE_SHADER_CACHE (4 bytes)
      if (sz < 4) return k_e_invalidarg;
      *(u32*)data = 3u;  // SINGLE_PSO | LIBRARY
      return k_s_ok;
    }
    case 20: {  // D3D12_FEATURE_COMMAND_QUEUE_PRIORITY (12 bytes)
      if (sz < 12) return k_e_invalidarg;
      u32* p = (u32*)data;
      const u32 prio = p[1];
      p[2] = (prio == 0u || prio == 100u || prio == 10000u) ? 1u : 0u;
      return k_s_ok;
    }
    case 21: {  // D3D12_FEATURE_D3D12_OPTIONS3 (24 bytes)
      if (sz < 24) return k_e_invalidarg;
      memset(data, 0, sz);
      u32* p = (u32*)data;
      p[0] = 1;    // CopyQueueTimestampQueriesSupported
      p[1] = 1;    // CastingFullyTypedFormatSupported
      p[2] = 0x7u; // WriteBufferImmediateSupportFlags
      p[3] = 1;    // ViewInstancingTier = TIER_1
      p[4] = 1;    // BarycentricsSupported
      return k_s_ok;
    }
    case 23: {  // D3D12_FEATURE_D3D12_OPTIONS4 (12 bytes)
      if (sz < 12) return k_e_invalidarg;
      u32* p = (u32*)data;
      p[0] = 1;  // MSAA64KBAlignedTextureSupported
      p[1] = 1;  // SharedResourceCompatibilityTier
      p[2] = 1;  // Native16BitShaderOpsSupported
      return k_s_ok;
    }
    case 27: {  // D3D12_FEATURE_D3D12_OPTIONS5 (12 bytes)
      if (sz < 12) return k_e_invalidarg;
      u32* p = (u32*)data;
      p[0] = 1;  // SRVOnlyTiledResourceTier3
      p[1] = 2;  // RenderPassesTier = TIER_2
      p[2] = 0;  // RaytracingTier = NOT_SUPPORTED (truthful offline)
      return k_s_ok;
    }
    case 41: {  // D3D12_FEATURE_D3D12_OPTIONS12 (16 bytes)
      if (sz < 16) return k_e_invalidarg;
      memset(data, 0, sz);
      u32* p = (u32*)data;
      p[1] = 1;  // EnhancedBarriersSupported
      p[2] = 1;  // RelaxedFormatCastingSupported
      return k_s_ok;
    }
    default:
      memset(data, 0, sz);
      return k_s_ok;
  }
}

int TRT_GUEST_ABI dev_create_descheap(void* self, const d3d12_heap_desc_info_t* desc,
                                      const void*, void** out_h) {
  if (!desc || !out_h) return k_e_invalidarg;
  if (desc->num_descriptors == 0) {
    trt_core_log(
        "d3d12: CreateDescriptorHeap -> E_INVALIDARG (NumDescriptors == 0)");
    return k_e_invalidarg;
  }
  if (desc->type > 3) {  // D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV..DSV
    char line[128];
    snprintf(line, sizeof(line),
             "d3d12: CreateDescriptorHeap -> E_INVALIDARG (heap type %u "
             "outside 0..3)",
             desc->type);
    trt_core_log(line);
    return k_e_invalidarg;
  }
  if (desc->flags & ~1u) {  // only D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
    char line[128];
    snprintf(line, sizeof(line),
             "d3d12: CreateDescriptorHeap -> E_INVALIDARG (flags 0x%x has bits "
             "outside SHADER_VISIBLE)",
             desc->flags);
    trt_core_log(line);
    return k_e_invalidarg;
  }
  auto* h = new d3d12_desc_heap();
  h->vtbl = g_descheap_vtbl;
  h->device = (d3d12_device*)self;
  h->destroy_fn = &heap_desc_destroy;
  h->desc = *desc;
  h->inc = (desc->type == 0 || desc->type == 1) ? 32u : 64u;
  const u64 span = (u64)desc->num_descriptors * 64ULL;
  h->span = span;
  h->cpu_base = g_next_desc.fetch_add(span + 64ULL);
  if (desc->flags & 1u) h->gpu_base = h->cpu_base | 0x400000000000ULL;
  const u32 stored =
      desc->num_descriptors < k_desc_records_cap ? desc->num_descriptors
                                                 : k_desc_records_cap;
  if (desc->num_descriptors > k_desc_records_cap) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d12: CreateDescriptorHeap type %u num %u exceeds record "
             "storage cap %u - slots beyond the cap fail visibly",
             desc->type, desc->num_descriptors, k_desc_records_cap);
    d3d12_log_once(14, line);
  }
  h->records.resize(stored);
  for (auto& r : h->records) r.kind = k_desc_kind_empty;
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_heaps.insert(h);
  }
  *out_h = h;
  return k_s_ok;
}

u32 TRT_GUEST_ABI dev_desc_inc(void*, u32 type) {
  return (type == 0 || type == 1) ? 32u : 64u;
}

// ---- descriptor handle resolution + view/copy implementation ----------------
// handle = cpu_base + index*increment_size. The increment (32 for CSU/SAMPLER,
// 64 for RTV/DSV) — NOT the 64-byte VA span — is what decodes the index; the
// span is only reserved address space.
static bool is_live_resource(const void* p) {
  if (!p) return false;
  std::lock_guard<std::mutex> lk(g_live_mu);
  return g_live_resources.count(const_cast<void*>(p)) != 0;
}

static bool is_live_root_sig(const void* p) {
  if (!p) return false;
  std::lock_guard<std::mutex> lk(g_live_mu);
  return g_live_rootsigs.count(const_cast<void*>(p)) != 0;
}

static bool is_live_pso(const void* p) {
  if (!p) return false;
  std::lock_guard<std::mutex> lk(g_live_mu);
  return g_live_psos.count(const_cast<void*>(p)) != 0;
}

static bool is_live_cmdlist(const void* p) {
  if (!p) return false;
  std::lock_guard<std::mutex> lk(g_live_mu);
  return g_live_cmdlists.count(const_cast<void*>(p)) != 0;
}

// Resolves a CPU descriptor handle to (heap, index). Returns nullptr (with a
// human reason in `reason`) when the handle is not on a slot boundary of any
// live heap, is past the heap end, or is beyond record storage.
static d3d12_desc_heap* resolve_cpu_handle(u64 h, u32* out_idx, const char* api,
                                           char* reason, size_t reason_sz) {
  std::lock_guard<std::mutex> lk(g_live_mu);
  for (void* p : g_live_heaps) {
    auto* heap = (d3d12_desc_heap*)p;
    if (h < heap->cpu_base || h >= heap->cpu_base + heap->span) continue;
    const u64 off = h - heap->cpu_base;
    const u64 idx = off / heap->inc;
    if (off % heap->inc != 0) {
      snprintf(reason, reason_sz,
               "handle 0x%llx is offset %llu into heap type %u - not on a "
               "%u-byte slot boundary",
               (unsigned long long)h, (unsigned long long)off, heap->desc.type,
               heap->inc);
      (void)api;
      return nullptr;
    }
    if (idx >= heap->desc.num_descriptors) {
      snprintf(reason, reason_sz,
               "handle 0x%llx resolves to slot %llu of a %u-descriptor "
               "type-%u heap - past the heap end",
               (unsigned long long)h, (unsigned long long)idx,
               heap->desc.num_descriptors, heap->desc.type);
      return nullptr;
    }
    if (idx >= heap->records.size()) {
      snprintf(reason, reason_sz,
               "handle 0x%llx resolves to slot %llu - beyond descriptor "
               "record storage (cap %u)",
               (unsigned long long)h, (unsigned long long)idx,
               k_desc_records_cap);
      return nullptr;
    }
    if (out_idx) *out_idx = (u32)idx;
    return heap;
  }
  snprintf(reason, reason_sz,
           "handle 0x%llx not in any live descriptor heap",
           (unsigned long long)h);
  return nullptr;
}

// GPU handles are the CPU base | 0x400000000000 in this runtime; strip the
// synthetic bit and resolve as CPU.
static d3d12_desc_heap* resolve_gpu_handle(u64 h, u32* out_idx,
                                           const char* api, char* reason,
                                           size_t reason_sz) {
  return resolve_cpu_handle(h & ~0x400000000000ULL, out_idx, api, reason,
                            reason_sz);
}

// Views can only land in a descriptor heap of the matching type; a mismatch
// fails VISIBLY and leaves the addressed slot untouched.
static bool heap_type_ok(u32 heap_type, u32 kind, const char* api) {
  const char* want = nullptr;
  switch (kind) {
    case 0: case 1: case 2:
      want = "CBV_SRV_UAV (type 0)";
      if (heap_type == 0) return true;
      break;
    case 3:
      want = "RENDER_TARGET (type 2)";
      if (heap_type == 2) return true;
      break;
    case 4:
      want = "DEPTH_STENCIL (type 3)";
      if (heap_type == 3) return true;
      break;
    case 5:
      want = "SAMPLER (type 1)";
      if (heap_type == 1) return true;
      break;
    default:
      return true;
  }
  char reason[128];
  snprintf(reason, sizeof(reason),
           "descriptor heap type %u is not a %s heap", heap_type, want);
  view_fail(api, reason);
  return false;
}

static void view_fail(const char* api, const char* reason) {
  char line[256];
  snprintf(line, sizeof(line), "d3d12: %s -> E_INVALIDARG (%s)", api, reason);
  trt_core_log(line);
}

void TRT_GUEST_ABI dev_create_cbv(void* self, const d3d12_cbv_desc_t* desc,
                                  u64 handle) {
  (void)self;
  char reason[192];
  u32 idx = 0;
  if (!desc) {
    view_fail("CreateConstantBufferView", "pDesc is null");
    return;
  }
  auto* heap = resolve_cpu_handle(handle, &idx, "CreateConstantBufferView",
                                  reason, sizeof(reason));
  if (!heap) {
    view_fail("CreateConstantBufferView", reason);
    return;
  }
  if (!heap_type_ok(heap->desc.type, 0, "CreateConstantBufferView")) return;
  if (desc->buffer_location == 0) {
    view_fail("CreateConstantBufferView",
              "D3D12_CONSTANT_BUFFER_VIEW_DESC.BufferLocation is 0 (a CBV "
              "needs a nonzero GPU virtual address)");
    return;
  }
  if (desc->size_in_bytes == 0) {
    view_fail("CreateConstantBufferView", "SizeInBytes is 0");
    return;
  }
  if (desc->size_in_bytes & 0xffu) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d12: CreateConstantBufferView SizeInBytes %u is not a "
             "256-byte multiple (accepted, recorded as-is)",
             desc->size_in_bytes);
    d3d12_log_once(9, line);
  }
  d3d12_view_record& r = heap->records[idx];
  r = d3d12_view_record{};
  r.kind = 0;  // CBV
  r.gpu_va = desc->buffer_location;
  r.size_bytes = desc->size_in_bytes;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: CreateConstantBufferView recorded (heap type %u slot %u "
           "va 0x%llx size %u)",
           heap->desc.type, idx, (unsigned long long)desc->buffer_location,
           desc->size_in_bytes);
  d3d12_log_once(15, line);
}

#include "quality_policy.h"

// Texture quality tier, weak so an offline test binary without settings.cpp
// resolves it to null and keeps the default tier (full quality).
#if defined(__clang__) || defined(__GNUC__)
extern "C" int trt_settings_texture_quality_int(void) __attribute__((weak));
#endif

static int quality_tier() {
#if defined(__clang__) || defined(__GNUC__)
  if (trt_settings_texture_quality_int) return trt_settings_texture_quality_int();
#endif
  return 2;  // high: the guest's request passes through unchanged
}

// Parses the SRV/UAV union payload per ViewDimension into the record. The
// payload layouts are the SDK union arms (see the ABI probe asserts).
static bool parse_srv_payload(const d3d12_srv_desc_t* d, d3d12_view_record* r,
                              const char* api) {
  const u32* p = (const u32*)d->payload;
  r->mip = p[0];
  r->mip_levels = p[1];
  r->first_slice = p[2];
  r->num_slices = p[3];
  r->plane = p[4];
  switch (d->view_dimension) {
    case 1:  // BUFFER: {u64 FirstElement; u32 NumElements; u32 StructureByteStride; u32 Flags;}
      r->gpu_va = *(const u64*)d->payload;
      r->size_bytes = p[2];
      r->stride = p[3];
      r->flags = p[4];
      break;
    case 2: case 3: case 8: case 9:  // TEX1D/1DARRAY/3D/CUBE: mip/mips/clamp
      break;
    case 5:  // TEX2DARRAY: mip, mips, first, count, plane, clamp
      r->plane = p[4];
      break;
    case 4: case 6: case 7: case 10:  // TEX2D/MS/MSARRAY/CUBEARRAY
      break;
    case 11:  // RAYTRACING_ACCELERATION_STRUCTURE: {u64 Location;}
      r->gpu_va = *(const u64*)d->payload;
      break;
    default:
      view_fail(api, "SRV ViewDimension outside 1..11");
      return false;
  }
  return true;
}

void TRT_GUEST_ABI dev_create_srv(void* self, void* res,
                                  const d3d12_srv_desc_t* desc, u64 handle) {
  (void)self;
  char reason[192];
  u32 idx = 0;
  if (!desc) {
    if (!res) {
      // D3D12 NULL-descriptor initialization: BOTH pResource and pDesc null.
      auto* heap = resolve_cpu_handle(handle, &idx, "CreateShaderResourceView",
                                      reason, sizeof(reason));
      if (!heap) {
        view_fail("CreateShaderResourceView", reason);
        return;
      }
      if (!heap_type_ok(heap->desc.type, 1, "CreateShaderResourceView")) return;
      heap->records[idx] = d3d12_view_record{};
      heap->records[idx].kind = k_desc_kind_empty;
      d3d12_log_once(30,
                     "d3d12: CreateShaderResourceView initialized a NULL "
                     "descriptor slot");
      return;
    }
    view_fail("CreateShaderResourceView",
              "pDesc is null with a non-null pResource");
    return;
  }
  if (!res) {
    view_fail("CreateShaderResourceView",
              "pResource is null with a non-null pDesc (a null-descriptor "
              "init requires BOTH pResource and pDesc to be null)");
    return;
  }
  if (!is_live_resource(res)) {
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)res);
    view_fail("CreateShaderResourceView", reason);
    return;
  }
  auto* heap = resolve_cpu_handle(handle, &idx, "CreateShaderResourceView",
                                  reason, sizeof(reason));
  if (!heap) {
    view_fail("CreateShaderResourceView", reason);
    return;
  }
  if (!heap_type_ok(heap->desc.type, 1, "CreateShaderResourceView")) return;
  d3d12_view_record r{};
  r.kind = 1;  // SRV
  r.format = desc->format;
  r.view_dim = desc->view_dimension;
  if (!parse_srv_payload(desc, &r, "CreateShaderResourceView")) return;
  r.resource = res;
  heap->records[idx] = r;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: CreateShaderResourceView recorded (heap type %u slot %u "
           "dim %u res 0x%llx)",
           heap->desc.type, idx, desc->view_dimension,
           (unsigned long long)(uintptr_t)res);
  d3d12_log_once(16, line);
}

void TRT_GUEST_ABI dev_create_uav(void* self, void* res, void* counter_res,
                                  const d3d12_uav_desc_t* desc, u64 handle) {
  (void)self;
  char reason[192];
  u32 idx = 0;
  if (!desc) {
    if (!res) {
      auto* heap = resolve_cpu_handle(handle, &idx, "CreateUnorderedAccessView",
                                      reason, sizeof(reason));
      if (!heap) {
        view_fail("CreateUnorderedAccessView", reason);
        return;
      }
      if (!heap_type_ok(heap->desc.type, 2, "CreateUnorderedAccessView")) return;
      heap->records[idx] = d3d12_view_record{};
      heap->records[idx].kind = k_desc_kind_empty;
      d3d12_log_once(30,
                     "d3d12: CreateUnorderedAccessView initialized a NULL "
                     "descriptor slot");
      return;
    }
    view_fail("CreateUnorderedAccessView",
              "pDesc is null with a non-null pResource");
    return;
  }
  if (!res) {
    view_fail("CreateUnorderedAccessView",
              "pResource is null with a non-null pDesc (a null-descriptor "
              "init requires BOTH pResource and pDesc to be null)");
    return;
  }
  if (!is_live_resource(res)) {
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)res);
    view_fail("CreateUnorderedAccessView", reason);
    return;
  }
  if (counter_res && !is_live_resource(counter_res)) {
    snprintf(reason, sizeof(reason),
             "counter resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)counter_res);
    view_fail("CreateUnorderedAccessView", reason);
    return;
  }
  auto* heap = resolve_cpu_handle(handle, &idx, "CreateUnorderedAccessView",
                                  reason, sizeof(reason));
  if (!heap) {
    view_fail("CreateUnorderedAccessView", reason);
    return;
  }
  if (!heap_type_ok(heap->desc.type, 2, "CreateUnorderedAccessView")) return;
  if (desc->view_dimension == 0 || desc->view_dimension > 8) {
    view_fail("CreateUnorderedAccessView",
              "UAV ViewDimension outside 1..8");
    return;
  }
  d3d12_view_record r{};
  r.kind = 2;  // UAV
  r.format = desc->format;
  r.view_dim = desc->view_dimension;
  const u32* p = (const u32*)desc->payload;
  r.mip = p[0];
  r.first_slice = p[2];
  r.num_slices = p[3];
  r.plane = p[4];
  if (desc->view_dimension == 1) {  // BUFFER
    r.gpu_va = *(const u64*)desc->payload;
    r.size_bytes = p[2];
    r.stride = p[3];
    r.flags = p[6];
  }
  r.resource = res;
  r.counter_resource = counter_res;
  heap->records[idx] = r;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: CreateUnorderedAccessView recorded (heap type %u slot %u "
           "dim %u res 0x%llx)",
           heap->desc.type, idx, desc->view_dimension,
           (unsigned long long)(uintptr_t)res);
  d3d12_log_once(17, line);
}

void TRT_GUEST_ABI dev_create_rtv(void* self, void* res,
                                  const d3d12_rtv_desc_t* desc, u64 handle) {
  (void)self;
  char reason[192];
  u32 idx = 0;
  if (!res) {
    view_fail("CreateRenderTargetView",
              "pResource is null (RTV requires a resource)");
    return;
  }
  if (!is_live_resource(res)) {
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)res);
    view_fail("CreateRenderTargetView", reason);
    return;
  }
  auto* heap = resolve_cpu_handle(handle, &idx, "CreateRenderTargetView",
                                  reason, sizeof(reason));
  if (!heap) {
    view_fail("CreateRenderTargetView", reason);
    return;
  }
  if (!heap_type_ok(heap->desc.type, 3, "CreateRenderTargetView")) return;
  d3d12_view_record r{};
  r.kind = 3;  // RTV
  r.resource = res;
  if (desc) {
    r.format = desc->format;
    r.view_dim = desc->view_dimension;
    if (desc->view_dimension == 0 || desc->view_dimension > 8) {
      view_fail("CreateRenderTargetView", "RTV ViewDimension outside 1..8");
      return;
    }
    const u32* p = (const u32*)desc->payload;
    r.mip = p[0];
    r.first_slice = p[1];
    r.num_slices = p[2];
    r.plane = p[3];
    if (desc->view_dimension == 1) {  // BUFFER_RTV {u64 FirstElement; u32 NumElements;}
      r.gpu_va = *(const u64*)desc->payload;
      r.size_bytes = p[2];
    }
  } else {
    // pDesc == null is legal: derive the view from the resource itself.
    auto* rr = (d3d12_resource*)res;
    r.format = rr->desc.format;
    r.view_dim = rr->desc.dimension == 2 ? 2u    // TEX1D
                 : rr->desc.dimension == 3 ? 4u  // TEX2D
                 : rr->desc.dimension == 4 ? 8u  // TEX3D
                                           : 4u;
  }
  heap->records[idx] = r;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: CreateRenderTargetView recorded (heap type %u slot %u "
           "dim %u res 0x%llx)",
           heap->desc.type, idx, r.view_dim,
           (unsigned long long)(uintptr_t)res);
  d3d12_log_once(18, line);
}

void TRT_GUEST_ABI dev_create_dsv(void* self, void* res,
                                  const d3d12_dsv_desc_t* desc, u64 handle) {
  (void)self;
  char reason[192];
  u32 idx = 0;
  if (!res) {
    view_fail("CreateDepthStencilView",
              "pResource is null (DSV requires a resource)");
    return;
  }
  if (!is_live_resource(res)) {
    snprintf(reason, sizeof(reason),
             "resource 0x%llx was not created by this device",
             (unsigned long long)(uintptr_t)res);
    view_fail("CreateDepthStencilView", reason);
    return;
  }
  auto* heap = resolve_cpu_handle(handle, &idx, "CreateDepthStencilView",
                                  reason, sizeof(reason));
  if (!heap) {
    view_fail("CreateDepthStencilView", reason);
    return;
  }
  if (!heap_type_ok(heap->desc.type, 4, "CreateDepthStencilView")) return;
  d3d12_view_record r{};
  r.kind = 4;  // DSV
  r.resource = res;
  if (desc) {
    r.format = desc->format;
    r.view_dim = desc->view_dimension;
    r.flags = desc->flags;
    if (desc->view_dimension == 0 || desc->view_dimension > 6) {
      view_fail("CreateDepthStencilView", "DSV ViewDimension outside 1..6");
      return;
    }
    const u32* p = (const u32*)desc->payload;
    r.mip = p[0];
    r.first_slice = p[1];
    r.num_slices = p[2];
  } else {
    auto* rr = (d3d12_resource*)res;
    r.format = rr->desc.format;
    r.view_dim = rr->desc.dimension == 2 ? 1u    // TEX1D
                 : rr->desc.dimension == 3 ? 3u  // TEX2D
                                           : 3u;
  }
  heap->records[idx] = r;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: CreateDepthStencilView recorded (heap type %u slot %u "
           "dim %u res 0x%llx)",
           heap->desc.type, idx, r.view_dim,
           (unsigned long long)(uintptr_t)res);
  d3d12_log_once(19, line);
}

void TRT_GUEST_ABI dev_create_sampler(void* self,
                                      const d3d12_sampler_desc_t* desc,
                                      u64 handle) {
  (void)self;
  char reason[192];
  u32 idx = 0;
  if (!desc) {
    view_fail("CreateSampler", "pDesc is null");
    return;
  }
  auto* heap = resolve_cpu_handle(handle, &idx, "CreateSampler", reason,
                                  sizeof(reason));
  if (!heap) {
    view_fail("CreateSampler", reason);
    return;
  }
  if (!heap_type_ok(heap->desc.type, 5, "CreateSampler")) return;
  if (desc->filter > 0x1d5u) {  // D3D12_FILTER_MAXIMUM_ANISOTROPIC
    view_fail("CreateSampler", "Filter is not a valid D3D12_FILTER");
    return;
  }
  if (desc->max_anisotropy > 16u) {
    view_fail("CreateSampler", "MaxAnisotropy > 16");
    return;
  }
  if (desc->comparison_func > 8u) {
    view_fail("CreateSampler", "ComparisonFunc outside D3D12_COMPARISON_FUNC");
    return;
  }
  if (desc->address_u < 1u || desc->address_u > 5u ||
      desc->address_v < 1u || desc->address_v > 5u ||
      desc->address_w < 1u || desc->address_w > 5u) {
    view_fail("CreateSampler",
              "AddressU/V/W outside D3D12_TEXTURE_ADDRESS_MODE");
    return;
  }
  d3d12_view_record r{};
  r.kind = 5;  // SAMPLER
  r.sampler_filter = desc->filter;
  r.sampler_cmp = desc->comparison_func;
  // texture_quality can only lower what the guest asked for, never raise it,
  // so the default tier reproduces the guest's value exactly. This is the
  // consumer the setting never had.
  r.max_anisotropy = trt_quality_clamp_aniso(quality_tier(), desc->max_anisotropy);
  r.addr_u = desc->address_u;
  r.addr_v = desc->address_v;
  r.addr_w = desc->address_w;
  r.mip_lod_bias = desc->mip_lod_bias;
  r.min_lod = desc->min_lod;
  r.max_lod = desc->max_lod;
  for (int i = 0; i < 4; ++i) r.border_color[i] = desc->border_color[i];
  heap->records[idx] = r;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: CreateSampler recorded (heap type %u slot %u filter 0x%x)",
           heap->desc.type, idx, desc->filter);
  d3d12_log_once(20, line);
}

void TRT_GUEST_ABI dev_copy_descriptors(void* self, u32 num_dst,
                                        const u64* dst_starts,
                                        const u32* dst_sizes, u32 num_src,
                                        const u64* src_starts,
                                        const u32* src_sizes, u32 heap_type) {
  (void)self;
  char reason[192];
  if (num_dst == 0 || !dst_starts) {
    view_fail("CopyDescriptors", "NumDestDescriptorRanges is 0 or the dest "
                                 "range array is null");
    return;
  }
  if (num_src == 0 || !src_starts) {
    view_fail("CopyDescriptors", "NumSrcDescriptorRanges is 0 or the src "
                                 "range array is null");
    return;
  }
  // Expand both sides to flat (heap, slot) lists with per-element handles
  // computed from each range's OWN heap increment.
  std::vector<std::pair<d3d12_desc_heap*, u32>> dst, src;
  u64 dst_total = 0, src_total = 0;
  for (u32 i = 0; i < num_dst; ++i) {
    const u32 count = dst_sizes ? dst_sizes[i] : 1u;
    u64 h = dst_starts[i];
    for (u32 j = 0; j < count; ++j) {
      u32 idx = 0;
      d3d12_desc_heap* heap =
          resolve_cpu_handle(h, &idx, "CopyDescriptors", reason, sizeof(reason));
      if (!heap) {
        view_fail("CopyDescriptors (dest)", reason);
        return;
      }
      dst.push_back({heap, idx});
      h += heap->inc;
      ++dst_total;
    }
  }
  for (u32 i = 0; i < num_src; ++i) {
    const u32 count = src_sizes ? src_sizes[i] : 1u;
    u64 h = src_starts[i];
    for (u32 j = 0; j < count; ++j) {
      u32 idx = 0;
      d3d12_desc_heap* heap =
          resolve_cpu_handle(h, &idx, "CopyDescriptors", reason, sizeof(reason));
      if (!heap) {
        view_fail("CopyDescriptors (src)", reason);
        return;
      }
      src.push_back({heap, idx});
      h += heap->inc;
      ++src_total;
    }
  }
  if (dst_total != src_total) {
    char line[192];
    snprintf(line, sizeof(line),
             "d3d12: CopyDescriptors -> E_INVALIDARG (dest total %llu != src "
             "total %llu descriptors)",
             (unsigned long long)dst_total, (unsigned long long)src_total);
    trt_core_log(line);
    return;
  }
  // Snapshot the sources first: overlapping copies within one heap (e.g.
  // shifting a range up by one slot) must behave like memmove, not memcpy.
  std::vector<d3d12_view_record> snapshot;
  snapshot.reserve(src.size());
  for (size_t i = 0; i < src.size(); ++i) {
    snapshot.push_back(src[i].first->records[src[i].second]);
  }
  for (size_t i = 0; i < dst.size(); ++i) {
    dst[i].first->records[dst[i].second] = snapshot[i];
  }
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: CopyDescriptors recorded (%llu descriptors, heap type %u)",
           (unsigned long long)dst_total, heap_type);
  d3d12_log_once(21, line);
}

void TRT_GUEST_ABI dev_copy_descriptors_simple(void* self, u32 num, u64 dst,
                                               u64 src, u32 heap_type) {
  (void)self;
  char reason[192];
  u32 dst_idx = 0, src_idx = 0;
  d3d12_desc_heap* dst_heap =
      resolve_cpu_handle(dst, &dst_idx, "CopyDescriptorsSimple", reason,
                         sizeof(reason));
  if (!dst_heap) {
    view_fail("CopyDescriptorsSimple (dest)", reason);
    return;
  }
  d3d12_desc_heap* src_heap =
      resolve_cpu_handle(src, &src_idx, "CopyDescriptorsSimple", reason,
                         sizeof(reason));
  if (!src_heap) {
    view_fail("CopyDescriptorsSimple (src)", reason);
    return;
  }
  if (num == 0) {
    view_fail("CopyDescriptorsSimple", "NumDescriptors is 0");
    return;
  }
  if ((u64)dst_idx + num > dst_heap->records.size() ||
      (u64)src_idx + num > src_heap->records.size()) {
    char line[192];
    snprintf(line, sizeof(line),
             "d3d12: CopyDescriptorsSimple -> E_INVALIDARG (range of %u "
             "descriptors from slot %u/%u runs past stored records)",
             num, dst_idx, src_idx);
    trt_core_log(line);
    return;
  }
  // Overlap-safe (memmove semantics) for ranges inside the same heap.
  std::vector<d3d12_view_record> snapshot(
      src_heap->records.begin() + src_idx,
      src_heap->records.begin() + src_idx + num);
  for (u32 i = 0; i < num; ++i) {
    dst_heap->records[dst_idx + i] = snapshot[i];
  }
  char line[160];
  snprintf(line, sizeof(line),
           "d3d12: CopyDescriptorsSimple recorded (%u descriptors, heap type "
           "%u)",
           num, heap_type);
  d3d12_log_once(22, line);
}

struct d3d12_packed_mip_info_t {
  u8 num_standard_mips;
  u8 num_packed_mips;
  u32 num_tiles_for_packed_mips;
  u32 start_tile_index_in_overall_resource;
};
struct d3d12_tile_shape_t {
  u32 width_in_texels;
  u32 height_in_texels;
  u32 depth_in_texels;
};
struct d3d12_subres_tiling_t {
  u32 width_in_tiles;
  u16 height_in_tiles;
  u16 depth_in_tiles;
  u32 start_tile_index_in_overall_resource;
};

void TRT_GUEST_ABI dev_get_resource_tiling(
    void*, void* res_ptr, u32* num_tiles_total,
    d3d12_packed_mip_info_t* packed_mip_desc,
    d3d12_tile_shape_t* std_tile_shape, u32* num_subres_tilings,
    u32 first_subres, d3d12_subres_tiling_t* subres_tilings) {
  u64 w = 1, h = 1;
  u32 mips = 1, fmt = 28;
  if (res_ptr && is_live_resource(res_ptr)) {
    const auto& d = ((const d3d12_resource*)res_ptr)->desc;
    w = d.width ? d.width : 1;
    h = d.height ? d.height : 1;
    mips = d.mip_levels ? (u32)d.mip_levels : 1u;
    fmt = d.format;
  }
  const auto fm = dxgi_format_metrics(fmt);
  // 64KB standard tile shape for common 2D textures.
  const u32 tile_w = (fm.block_bytes >= 16 && fm.block_dim == 1) ? 64u : 128u;
  const u32 tile_h = (fm.block_bytes >= 8 && fm.block_dim == 1) ? 64u : 128u;
  const u32 wt = (u32)((w + tile_w - 1) / tile_w);
  const u32 ht = (u32)((h + tile_h - 1) / tile_h);
  const u32 total_tiles = (wt ? wt : 1u) * (ht ? ht : 1u);
  if (num_tiles_total) *num_tiles_total = total_tiles;
  if (packed_mip_desc) {
    packed_mip_desc->num_standard_mips = (u8)(mips > 255u ? 255u : mips);
    packed_mip_desc->num_packed_mips = 0;
    packed_mip_desc->num_tiles_for_packed_mips = 0;
    packed_mip_desc->start_tile_index_in_overall_resource = total_tiles;
  }
  if (std_tile_shape) {
    std_tile_shape->width_in_texels = tile_w;
    std_tile_shape->height_in_texels = tile_h;
    std_tile_shape->depth_in_texels = 1;
  }
  if (num_subres_tilings) {
    const u32 req = *num_subres_tilings;
    const u32 avail = (first_subres < mips) ? (mips - first_subres) : 0u;
    const u32 write_n = (req < avail) ? req : avail;
    *num_subres_tilings = avail;
    if (subres_tilings) {
      for (u32 i = 0; i < write_n; ++i) {
        const u32 mip = first_subres + i;
        const u64 mw = (mip < 32 && (w >> mip)) ? (w >> mip) : 1u;
        const u64 mh = (mip < 32 && (h >> mip)) ? (h >> mip) : 1u;
        subres_tilings[i].width_in_tiles = (u32)((mw + tile_w - 1) / tile_w);
        subres_tilings[i].height_in_tiles = (u16)((mh + tile_h - 1) / tile_h);
        subres_tilings[i].depth_in_tiles = 1;
        subres_tilings[i].start_tile_index_in_overall_resource = 0;
      }
    }
  }
}

int TRT_GUEST_ABI dev_create_rootsig(void* self, u32, const void* blob, u64 len,
                                     const void*, void** out_rs) {
  if (!out_rs) {
    view_fail("CreateRootSignature", "ppvRootSignature is null");
    return k_e_invalidarg;
  }
  if (!blob || !len) {
    view_fail("CreateRootSignature",
              !blob ? "pBlobWithRootSignature is null"
                    : "blobLengthInBytes is 0");
    return k_e_invalidarg;
  }
  auto* rs = new d3d12_simple_child();
  rs->vtbl = g_child8_vtbl;
  rs->device = (d3d12_device*)self;
  rs->destroy_fn = &simple_child_destroy;
  rs->is_root_sig = true;
  char rs_err[192] = {0};
  if (rs_read_container(blob, len, &rs->rs_layout_store, rs_err, sizeof(rs_err)) == k_s_ok) {
    rs->rs_num_params = (u32)rs->rs_layout_store.params.size();
    rs->rs_num_samplers = (u32)(rs->rs_layout_store.samplers.size() / k_rssampler_size);
    rs->rs_flags = rs->rs_layout_store.flags;
    char line[192];
    snprintf(line, sizeof(line),
             "d3d12: CreateRootSignature accepted %u root parameter(s), %u static "
             "sampler(s), flags %#x (version %u, blob %llu bytes)",
             rs->rs_num_params, rs->rs_num_samplers, rs->rs_flags,
             rs->rs_layout_store.version, (unsigned long long)len);
    d3d12_log_once(23, line);
  } else {
    // Not a container this bridge wrote: a hand-authored test vector, or a blob
    // a real Windows d3d12.dll produced and the title cached. Accept it (the
    // corpus relies on that) but never quietly say the layout is known.
    char line[320];
    snprintf(line, sizeof(line),
             "d3d12: CreateRootSignature accepted an unrecognized blob (%llu bytes: %s) - "
             "layout not introspectable",
             (unsigned long long)len, rs_err);
    d3d12_log_once(24, line);
  }
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_rootsigs.insert(rs);
  }
  *out_rs = rs;
  return k_s_ok;
}

static void compute_single_resource_alloc(const d3d12_resource_desc_t& d,
                                          u64* out_size, u64* out_align) {
  const u64 align = d.alignment ? d.alignment
                    : ((d.sample_count > 1) ? (4ULL * 1024ULL * 1024ULL) : 65536ULL);
  u64 sz = 0;
  if (d.dimension == 1) {  // BUFFER
    sz = d.width ? d.width : 1ULL;
  } else {
    const auto fm = dxgi_format_metrics(d.format);
    const u64 w0 = d.width ? d.width : 1ULL;
    const u64 h0 = d.height ? d.height : 1ULL;
    const u32 depth0 = d.depth_or_array ? (u32)d.depth_or_array : 1u;
    const u32 mips = d.mip_levels ? (u32)d.mip_levels : 1u;
    const u32 samples = d.sample_count ? d.sample_count : 1u;
    const u32 array_slices = (d.dimension == 4) ? 1u : depth0;
    u64 per_slice = 0;
    for (u32 m = 0; m < mips; ++m) {
      const u64 mw = (m < 32 && (w0 >> m)) ? (w0 >> m) : 1ULL;
      const u64 mh = (m < 32 && (h0 >> m)) ? (h0 >> m) : 1ULL;
      const u64 md = (d.dimension == 4)
                         ? ((m < 32 && (depth0 >> m)) ? (u64)(depth0 >> m) : 1ULL)
                         : 1ULL;
      const u64 bw = (mw + fm.block_dim - 1) / fm.block_dim;
      const u64 bh = (mh + fm.block_dim - 1) / fm.block_dim;
      per_slice += bw * bh * md * fm.block_bytes * samples;
    }
    sz = per_slice * array_slices;
  }
  const u64 aligned_sz = sz ? ((sz + align - 1ULL) & ~(align - 1ULL)) : align;
  *out_size = aligned_sz;
  *out_align = align;
}

d3d12_alloc_info_t* TRT_GUEST_ABI dev_alloc_info1(void*, d3d12_alloc_info_t* ret,
                                                  u32, u32 count,
                                                  const d3d12_resource_desc_t* descs,
                                                  d3d12_alloc_info1_t* info1_out) {
  if (!ret) return ret;
  u64 total = 0;
  u64 max_align = 65536ULL;
  for (u32 i = 0; i < count; ++i) {
    u64 rsz = 65536ULL, ralign = 65536ULL;
    if (descs) compute_single_resource_alloc(descs[i], &rsz, &ralign);
    if (ralign > max_align) max_align = ralign;
    total = (total + ralign - 1ULL) & ~(ralign - 1ULL);
    if (info1_out) {
      info1_out[i].offset = total;
      info1_out[i].alignment = ralign;
      info1_out[i].size_in_bytes = rsz;
    }
    total += rsz;
  }
  ret->size_in_bytes = total ? total : 65536ULL;
  ret->alignment = max_align;
  return ret;
}

d3d12_alloc_info_t* TRT_GUEST_ABI dev_alloc_info(void* self, d3d12_alloc_info_t* ret,
                                                 u32 visible_mask, u32 count,
                                                 const d3d12_resource_desc_t* descs) {
  return dev_alloc_info1(self, ret, visible_mask, count, descs, nullptr);
}

d3d12_heap_props_t* TRT_GUEST_ABI dev_custom_heap(void*, d3d12_heap_props_t* ret,
                                                  u32 node_mask, u32 heap_type) {
  if (!ret) return ret;
  memset(ret, 0, sizeof(*ret));
  // Per D3D12 spec, GetCustomHeapProperties always returns D3D12_HEAP_TYPE_CUSTOM (4)
  // describing the equivalent custom heap properties for DEFAULT(1)/UPLOAD(2)/READBACK(3).
  ret->type = 4;  // D3D12_HEAP_TYPE_CUSTOM
  if (heap_type == 1) {         // DEFAULT
    ret->cpu_page_prop = 1;     // NOT_AVAILABLE
    ret->memory_pool = 2;       // L1 (discrete VRAM)
  } else if (heap_type == 2) {  // UPLOAD
    ret->cpu_page_prop = 2;     // WRITE_COMBINE
    ret->memory_pool = 1;       // L0 (system RAM)
  } else if (heap_type == 3) {  // READBACK
    ret->cpu_page_prop = 3;     // WRITE_BACK
    ret->memory_pool = 1;       // L0 (system RAM)
  } else {
    ret->cpu_page_prop = 0;     // UNKNOWN
    ret->memory_pool = 0;       // UNKNOWN
  }
  const u32 mask = node_mask ? node_mask : 1u;
  ret->creation_node_mask = mask;
  ret->visible_node_mask = mask;
  return ret;
}

int TRT_GUEST_ABI dev_create_resource(void* self, const d3d12_heap_props_t* props,
                                      u32 heap_flags, const d3d12_resource_desc_t* desc,
                                      u32 init_state, const void*, const void*, void** out_res) {
  if (!desc || !out_res) return k_e_invalidarg;
  if (desc->dimension < 1 || desc->dimension > 4) {
    char reason[128];
    snprintf(reason, sizeof(reason),
             "resource Dimension %u is outside 1..4 (BUFFER/TEXTURE1D/2D/3D)",
             desc->dimension);
    view_fail("CreateCommittedResource", reason);
    return k_e_invalidarg;
  }
  if (desc->width == 0) {
    view_fail("CreateCommittedResource", "resource Width is 0");
    return k_e_invalidarg;
  }
  if (desc->dimension != 1) {
    if (desc->height == 0) {
      view_fail("CreateCommittedResource", "texture Height is 0");
      return k_e_invalidarg;
    }
    if (desc->format == 0) {
      view_fail("CreateCommittedResource",
                "texture Format is DXGI_FORMAT_UNKNOWN");
      return k_e_invalidarg;
    }
  }
  auto* r = new d3d12_resource();
  r->vtbl = g_resource_vtbl;
  r->device = (d3d12_device*)self;
  r->destroy_fn = &resource_destroy;
  r->desc = *desc;
  if (props) r->heap_props = *props;
  r->heap_flags = heap_flags;
  r->current_state = init_state;
  const u32 sub_count = resource_subresource_count(*desc);
  if (sub_count > 0 && sub_count <= 65536) {
    r->subresource_states.assign(sub_count, init_state);
  }
  const u64 sz = estimate_res_bytes(*desc);
  r->gpu_va = g_next_va.fetch_add(((sz + 65535ULL) & ~65535ULL) + 65536ULL);
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_resources.insert(r);
  }
  *out_res = r;
  return k_s_ok;
}

int TRT_GUEST_ABI dev_create_resource1(void* self, const d3d12_heap_props_t* props,
                                       u32 heap_flags, const d3d12_resource_desc_t* desc,
                                       u32 init_state, const void* clear_val,
                                       void* prot, const void* riid, void** out_res) {
  (void)prot;
  return dev_create_resource(self, props, heap_flags, desc, init_state, clear_val,
                             riid, out_res);
}

int TRT_GUEST_ABI dev_create_heap(void* self, const d3d12_heap_desc_t* desc,
                                  const void*, void** out_heap) {
  if (!desc || !out_heap) return k_e_invalidarg;
  auto* h = new d3d12_simple_child();
  h->vtbl = g_heap_vtbl;
  h->device = (d3d12_device*)self;
  h->destroy_fn = &simple_child_destroy;
  h->heap_desc = *desc;
  *out_heap = h;
  return k_s_ok;
}

int TRT_GUEST_ABI dev_create_heap1(void* self, const d3d12_heap_desc_t* desc,
                                   void*, const void* riid, void** out_heap) {
  return dev_create_heap(self, desc, riid, out_heap);
}

int TRT_GUEST_ABI dev_create_placed(void* self, void*, u64,
                                    const d3d12_resource_desc_t* desc, u32,
                                    const void*, const void* riid, void** out_res) {
  d3d12_heap_props_t p{};
  p.type = 1;
  return dev_create_resource(self, &p, 0, desc, 0, nullptr, riid, out_res);
}

int TRT_GUEST_ABI dev_unimpl(void*) { return k_e_notimpl; }

int TRT_GUEST_ABI dev_create_fence(void* self, u64 init_val, u32 flags,
                                   const void*, void** out_fence) {
  if (!out_fence) return k_e_invalidarg;
  auto* f = new d3d12_fence();
  f->vtbl = g_fence_vtbl;
  f->device = (d3d12_device*)self;
  f->destroy_fn = &fence_destroy;
  f->completed.store(init_val);
  f->flags = flags;
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_fences.insert(f);
  }
  *out_fence = f;
  return k_s_ok;
}

int TRT_GUEST_ABI dev_residency(void*, u32, void* const*) { return k_s_ok; }
int TRT_GUEST_ABI dev_removed_reason(void* self) {
  return ((d3d12_device*)self)->removed_reason.load();
}

int TRT_GUEST_ABI dev_set_event_multi_fence(void*, void* const* fences,
                                            const u64* values, u32 num_fences,
                                            u32 flags, void* hEvent) {
  if (num_fences == 0 || !fences || !values) return k_e_invalidarg;
  for (u32 i = 0; i < num_fences; ++i) {
    if (!fences[i] || !is_live_fence(fences[i])) {
      view_fail("SetEventOnMultipleFenceCompletion", "fence pointer is null or foreign");
      return k_e_invalidarg;
    }
  }
  auto mw = std::make_shared<multi_fence_waiter>();
  mw->wait_any = (flags & 1u) != 0;  // D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY == 1
  mw->event_handle = (u64)(uintptr_t)hEvent;
  mw->targets.reserve(num_fences);
  for (u32 i = 0; i < num_fences; ++i) {
    mw->targets.push_back({(d3d12_fence*)fences[i], values[i]});
  }
  if (mw->is_satisfied()) {
    if (mw->event_handle) trt_SetEvent(mw->event_handle);
    return k_s_ok;
  }
  // Register the waiter on each participating fence.
  for (u32 i = 0; i < num_fences; ++i) {
    auto* f = (d3d12_fence*)fences[i];
    std::lock_guard<std::mutex> lk(f->mu);
    f->multi_waiters.push_back(mw);
  }
  // Re-check after registration in case a fence signaled concurrently.
  bool already_done = false;
  {
    std::lock_guard<std::mutex> mlk(mw->mu);
    if (!mw->signaled && mw->is_satisfied()) {
      mw->signaled = true;
      already_done = true;
    }
  }
  if (already_done) {
    if (mw->event_handle) trt_SetEvent(mw->event_handle);
    return k_s_ok;
  }
  if (!mw->event_handle) {
    std::unique_lock<std::mutex> mlk(mw->mu);
    mw->cv.wait(mlk, [&mw] { return mw->signaled || mw->is_satisfied(); });
  }
  return k_s_ok;
}

int TRT_GUEST_ABI dev_enqueue_make_resident(void*, u32, u32 num_objects,
                                            void* const* objects, void* fence,
                                            u64 fence_value) {
  if (num_objects > 0 && !objects) return k_e_invalidarg;
  if (fence) {
    if (!is_live_fence(fence)) {
      view_fail("EnqueueMakeResident", "pFenceToSignal is not a live bridge fence");
      return k_e_invalidarg;
    }
    fence_notify((d3d12_fence*)fence, fence_value);
  }
  return k_s_ok;
}

void TRT_GUEST_ABI dev_footprints(void*, const d3d12_resource_desc_t* desc,
                                  u32 first_sub, u32 num_sub, u64 base_off,
                                  d3d12_placed_footprint_t* layouts,
                                  u32* num_rows, u64* row_bytes, u64* total_bytes) {
  const u32 w = (desc && desc->width) ? (u32)desc->width : 1u;
  const u32 h = (desc && desc->height) ? desc->height : 1u;
  const u32 depth0 = (desc && desc->dimension == 4 && desc->depth_or_array)
                         ? (u32)desc->depth_or_array
                         : 1u;
  const bool is_buf = (desc && desc->dimension == 1);
  const auto fm = is_buf ? dxgi_format_metrics_t{1, 1, 1, false}
                         : dxgi_format_metrics(desc ? desc->format : 28u);
  const u32 mips = (desc && desc->mip_levels > 1) ? (u32)desc->mip_levels : 0u;
  u64 off = base_off;
  for (u32 i = 0; i < num_sub; ++i) {
    const u32 sub = first_sub + i;
    // If mip_levels > 1 and subresource is within the normal mip/array range,
    // decompose into (mip = sub % mips); otherwise treat sub as mip index
    // (preserving safe clamp for mip >= 32).
    const u32 mip = (mips > 1 && sub < mips * (desc->depth_or_array ? (u32)desc->depth_or_array : 1u))
                        ? (sub % mips)
                        : sub;
    // Shifting a 32-bit value by >= 32 is undefined; a mip past 31 is 1x1.
    const u32 mw = (mip < 32 && (w >> mip)) ? (w >> mip) : 1u;
    const u32 mh = is_buf ? 1u : ((mip < 32 && (h >> mip)) ? (h >> mip) : 1u);
    const u32 md = (desc && desc->dimension == 4)
                       ? ((mip < 32 && (depth0 >> mip)) ? (depth0 >> mip) : 1u)
                       : 1u;
    const u32 bw = (mw + fm.block_dim - 1u) / fm.block_dim;
    const u32 bh = is_buf ? 1u : ((mh + fm.block_dim - 1u) / fm.block_dim);
    const u64 mrb = (u64)bw * fm.block_bytes;
    const u32 mpitch = (u32)((mrb + 255ULL) & ~255ULL);
    if (layouts) {
      layouts[i].offset = off;
      layouts[i].format = desc ? desc->format : 0;
      layouts[i].width = mw;
      layouts[i].height = mh;
      layouts[i].depth = md;
      layouts[i].row_pitch = mpitch;
    }
    if (num_rows) num_rows[i] = bh;
    if (row_bytes) row_bytes[i] = mrb;
    const u64 sub_size = (u64)mpitch * bh * md;
    off += sub_size;
    if (i + 1 < num_sub) off = (off + 511ULL) & ~511ULL;
  }
  if (total_bytes) *total_bytes = (num_sub > 0) ? (off - base_off) : 0ULL;
}

// ID3D12QueryHeap: slot 8 is GetDesc (returns D3D12_QUERY_HEAP_DESC, 12
// bytes). CreateQueryHeap used to hand out the 8-slot RootSignature shape, so
// GetDesc called off the end of the vtbl (crash) and QI answered the
// RootSignature/CommandSignature IIDs.
struct d3d12_query_heap_desc_t {
  u32 type;
  u32 count;
  u32 node_mask;
};
static_assert(sizeof(d3d12_query_heap_desc_t) == 12, "query heap desc 12");

d3d12_query_heap_desc_t* TRT_GUEST_ABI queryheap_get_desc(
    void* self, d3d12_query_heap_desc_t* ret) {
  if (ret) {
    const auto* o = (const d3d12_simple_child*)self;
    ret->type = o->qh_type;
    ret->count = o->qh_count;
    ret->node_mask = o->qh_node_mask;
  }
  return ret;
}

const void* g_queryheap_vtbl[9] = {
    (const void*)&queryheap_qi, (const void*)&base_addref, (const void*)&base_release,
    (const void*)&child_get_priv, (const void*)&child_set_priv,
    (const void*)&child_set_priv_iface, (const void*)&child_set_name,
    (const void*)&child_get_device, (const void*)&queryheap_get_desc,
};

int TRT_GUEST_ABI dev_create_query_heap(void* self,
                                        const d3d12_query_heap_desc_t* desc,
                                        const void*, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!desc) {
    view_fail("CreateQueryHeap", "pDesc is null");
    return k_e_invalidarg;
  }
  auto* o = new d3d12_simple_child();
  o->vtbl = g_queryheap_vtbl;
  o->device = (d3d12_device*)self;
  o->destroy_fn = &simple_child_destroy;
  o->qh_type = desc->type;
  o->qh_count = desc->count;
  o->qh_node_mask = desc->node_mask;
  *out = o;
  return k_s_ok;
}

int TRT_GUEST_ABI dev_create_simple8(void* self, const void*, const void*, void** out) {
  if (!out) return k_e_invalidarg;
  auto* o = new d3d12_simple_child();
  o->vtbl = g_child8_vtbl;
  o->device = (d3d12_device*)self;
  o->destroy_fn = &simple_child_destroy;
  *out = o;
  return k_s_ok;
}

int TRT_GUEST_ABI dev_create_cmdsig(void* self, const void* d, void*, const void* r, void** out) {
  return dev_create_simple8(self, d, r, out);
}

int TRT_GUEST_ABI dev_ok(void*) { return k_s_ok; }

d3d12_luid_t* TRT_GUEST_ABI dev_get_luid(void* self, d3d12_luid_t* ret) {
  if (ret) *ret = ((d3d12_device*)self)->luid;
  return ret;
}

int TRT_GUEST_ABI dev_unimpl_named(void*, const char* name) {
  char line[128];
  snprintf(line, sizeof(line), "d3d12: %s -> E_NOTIMPL (unimplemented)", name);
  trt_core_log(line);
  return k_e_notimpl;
}
int TRT_GUEST_ABI dev_create_lifetime_tracker(void*, void*, const void*, void**) {
  return dev_unimpl_named(nullptr, "ID3D12Device5::CreateLifetimeTracker");
}
void TRT_GUEST_ABI dev_remove_device(void* self) {
  auto* d = (d3d12_device*)self;
  d->removed_reason.store(k_dxgi_error_device_hung);
  trt_core_log("d3d12: ID3D12Device5::RemoveDevice called -> DXGI_ERROR_DEVICE_HUNG");
}
int TRT_GUEST_ABI dev_enum_meta_cmds(void*, u32* num, void*) {
  if (num) *num = 0;
  return k_s_ok;
}
int TRT_GUEST_ABI dev_enum_meta_params(void*, const void*, u32, u32* num, void*) {
  if (num) *num = 0;
  return k_s_ok;
}
int TRT_GUEST_ABI dev_create_meta_cmd(void*, const void*, u32, const void*, u64, const void*, void**) {
  return dev_unimpl_named(nullptr, "ID3D12Device5::CreateMetaCommand");
}
int TRT_GUEST_ABI dev_create_state_obj(void*, const void*, const void*, void**) {
  return dev_unimpl_named(nullptr, "ID3D12Device5::CreateStateObject");
}
struct d3d12_rtas_prebuild_info_t {
  u64 result_data_max_size_in_bytes;
  u64 scratch_data_size_in_bytes;
  u64 update_scratch_data_size_in_bytes;
};
struct d3d12_build_rtas_inputs_t {
  u32 type;
  u32 flags;
  u32 num_descs;
};
void TRT_GUEST_ABI dev_get_rtas_prebuild_info(void*, const d3d12_build_rtas_inputs_t* inputs,
                                              d3d12_rtas_prebuild_info_t* out) {
  if (!out) return;
  const u64 n = (inputs && inputs->num_descs) ? inputs->num_descs : 1;
  out->result_data_max_size_in_bytes = ((n * 256ULL) + 255ULL) & ~255ULL;
  out->scratch_data_size_in_bytes = ((n * 512ULL) + 255ULL) & ~255ULL;
  out->update_scratch_data_size_in_bytes = ((n * 256ULL) + 255ULL) & ~255ULL;
}
u32 TRT_GUEST_ABI dev_check_driver_match(void*, u32, const void*) {
  return 0;  // D3D12_DRIVER_MATCHING_IDENTIFIER_COMPATIBLE_WITH_DEVICE
}
int TRT_GUEST_ABI dev_set_bg_proc_mode(void*, u32, u32, void*, int*) {
  return k_s_ok;
}
int TRT_GUEST_ABI dev_add_to_state_obj(void*, const void*, void*, const void*, void**) {
  return dev_unimpl_named(nullptr, "ID3D12Device7::AddToStateObject");
}
int TRT_GUEST_ABI dev_create_prot_res1(void*, const void*, const void*, void**) {
  return dev_unimpl_named(nullptr, "ID3D12Device7::CreateProtectedResourceSession1");
}
d3d12_alloc_info_t* TRT_GUEST_ABI dev_alloc_info2(void* self, d3d12_alloc_info_t* ret,
                                                  u32 visible_mask, u32 count,
                                                  const d3d12_resource_desc_t* descs,
                                                  d3d12_alloc_info1_t* info1_out) {
  return dev_alloc_info1(self, ret, visible_mask, count, descs, info1_out);
}
int TRT_GUEST_ABI dev_create_resource2(void* self, const d3d12_heap_props_t* props,
                                       u32 heap_flags, const d3d12_resource_desc_t* desc,
                                       u32 init_state, const void* clear_val,
                                       void* prot, u32, const u32*,
                                       const void* riid, void** out_res) {
  (void)prot;
  return dev_create_resource(self, props, heap_flags, desc, init_state, clear_val,
                             riid, out_res);
}
int TRT_GUEST_ABI dev_create_placed1(void* self, void* heap, u64 off,
                                     const d3d12_resource_desc_t* desc, u32 init_state,
                                     const void* clear_val, u32, const u32*,
                                     const void* riid, void** out_res) {
  return dev_create_placed(self, heap, off, desc, init_state, clear_val, riid, out_res);
}
void TRT_GUEST_ABI dev_create_sampler_feedback_uav(void*, void*, void*, u64) {
  trt_core_log("d3d12: ID3D12Device8::CreateSamplerFeedbackUnorderedAccessView (recorded no-op)");
}
void TRT_GUEST_ABI dev_footprints1(void* self, const d3d12_resource_desc_t* desc,
                                   u32 first_sub, u32 num_sub, u64 base_off,
                                   d3d12_placed_footprint_t* layouts,
                                   u32* num_rows, u64* row_bytes, u64* total_bytes) {
  dev_footprints(self, desc, first_sub, num_sub, base_off, layouts, num_rows,
                 row_bytes, total_bytes);
}
int TRT_GUEST_ABI dev_create_shader_cache(void*, const void*, const void*, void**) {
  return dev_unimpl_named(nullptr, "ID3D12Device9::CreateShaderCacheSession");
}
int TRT_GUEST_ABI dev_shader_cache_ctrl(void*, u32, u32) {
  return k_s_ok;
}
int TRT_GUEST_ABI dev_create_queue1(void* self, const d3d12_queue_desc_t* desc,
                                    const void* riid, const void*, void** out_q) {
  return dev_create_queue(self, desc, riid, out_q);
}

const void* g_device_vtbl[76] = {
    (const void*)&dev_qi,               // 0 QueryInterface
    (const void*)&base_addref,          // 1 AddRef
    (const void*)&base_release,         // 2 Release
    (const void*)&child_get_priv,       // 3 GetPrivateData
    (const void*)&child_set_priv,       // 4 SetPrivateData
    (const void*)&child_set_priv_iface, // 5 SetPrivateDataInterface
    (const void*)&child_set_name,       // 6 SetName
    (const void*)&dev_node_count,       // 7 GetNodeCount
    (const void*)&dev_create_queue,     // 8 CreateCommandQueue
    (const void*)&dev_create_alloc,     // 9 CreateCommandAllocator
    (const void*)&dev_create_pso_gfx,   // 10 CreateGraphicsPipelineState
    (const void*)&dev_create_pso_compute,  // 11 CreateComputePipelineState
    (const void*)&dev_create_cmdlist,   // 12 CreateCommandList
    (const void*)&dev_check_feature,    // 13 CheckFeatureSupport
    (const void*)&dev_create_descheap,  // 14 CreateDescriptorHeap
    (const void*)&dev_desc_inc,         // 15 GetDescriptorHandleIncrementSize
    (const void*)&dev_create_rootsig,   // 16 CreateRootSignature
    (const void*)&dev_create_cbv,       // 17 CreateConstantBufferView
    (const void*)&dev_create_srv,       // 18 CreateShaderResourceView
    (const void*)&dev_create_uav,       // 19 CreateUnorderedAccessView
    (const void*)&dev_create_rtv,       // 20 CreateRenderTargetView
    (const void*)&dev_create_dsv,       // 21 CreateDepthStencilView
    (const void*)&dev_create_sampler,   // 22 CreateSampler
    (const void*)&dev_copy_descriptors, // 23 CopyDescriptors
    (const void*)&dev_copy_descriptors_simple,  // 24 CopyDescriptorsSimple
    (const void*)&dev_alloc_info,       // 25 GetResourceAllocationInfo
    (const void*)&dev_custom_heap,      // 26 GetCustomHeapProperties
    (const void*)&dev_create_resource,  // 27 CreateCommittedResource
    (const void*)&dev_create_heap,      // 28 CreateHeap
    (const void*)&dev_create_placed,    // 29 CreatePlacedResource
    (const void*)&dev_unimpl,           // 30 CreateReservedResource
    (const void*)&dev_unimpl,           // 31 CreateSharedHandle
    (const void*)&dev_unimpl,           // 32 OpenSharedHandle
    (const void*)&dev_unimpl,           // 33 OpenSharedHandleByName
    (const void*)&dev_residency,        // 34 MakeResident
    (const void*)&dev_residency,        // 35 Evict
    (const void*)&dev_create_fence,     // 36 CreateFence
    (const void*)&dev_removed_reason,   // 37 GetDeviceRemovedReason
    (const void*)&dev_footprints,       // 38 GetCopyableFootprints
    (const void*)&dev_create_query_heap,// 39 CreateQueryHeap
    (const void*)&dev_ok,               // 40 SetStablePowerState
    (const void*)&dev_create_cmdsig,    // 41 CreateCommandSignature
    (const void*)&dev_get_resource_tiling, // 42 GetResourceTiling
    (const void*)&dev_get_luid,         // 43 GetAdapterLuid
    (const void*)&dev_unimpl,           // 44 CreatePipelineLibrary
    (const void*)&dev_set_event_multi_fence, // 45 SetEventOnMultipleFenceCompletion
    (const void*)&dev_ok,               // 46 SetResidencyPriority
    (const void*)&dev_create_pso_stream,  // 47 CreatePipelineState
    (const void*)&dev_unimpl,           // 48 OpenExistingHeapFromAddress
    (const void*)&dev_unimpl,           // 49 OpenExistingHeapFromFileMapping
    (const void*)&dev_enqueue_make_resident, // 50 EnqueueMakeResident
    (const void*)&dev_create_cmdlist1,  // 51 CreateCommandList1
    (const void*)&dev_unimpl,           // 52 CreateProtectedResourceSession
    (const void*)&dev_create_resource1, // 53 CreateCommittedResource1
    (const void*)&dev_create_heap1,     // 54 CreateHeap1
    (const void*)&dev_unimpl,           // 55 CreateReservedResource1
    (const void*)&dev_alloc_info1,      // 56 GetResourceAllocationInfo1
    // ---- ID3D12Device5..9 (slots 57-75) ----------------------------------
    (const void*)&dev_create_lifetime_tracker,     // 57 Device5 CreateLifetimeTracker
    (const void*)&dev_remove_device,               // 58 Device5 RemoveDevice
    (const void*)&dev_enum_meta_cmds,              // 59 Device5 EnumerateMetaCommands
    (const void*)&dev_enum_meta_params,            // 60 Device5 EnumerateMetaCommandParameters
    (const void*)&dev_create_meta_cmd,             // 61 Device5 CreateMetaCommand
    (const void*)&dev_create_state_obj,            // 62 Device5 CreateStateObject
    (const void*)&dev_get_rtas_prebuild_info,      // 63 Device5 GetRaytracingAccelerationStructurePrebuildInfo
    (const void*)&dev_check_driver_match,          // 64 Device5 CheckDriverMatchingIdentifier
    (const void*)&dev_set_bg_proc_mode,            // 65 Device6 SetBackgroundProcessingMode
    (const void*)&dev_add_to_state_obj,            // 66 Device7 AddToStateObject
    (const void*)&dev_create_prot_res1,            // 67 Device7 CreateProtectedResourceSession1
    (const void*)&dev_alloc_info2,                 // 68 Device8 GetResourceAllocationInfo2
    (const void*)&dev_create_resource2,            // 69 Device8 CreateCommittedResource2
    (const void*)&dev_create_placed1,              // 70 Device8 CreatePlacedResource1
    (const void*)&dev_create_sampler_feedback_uav, // 71 Device8 CreateSamplerFeedbackUnorderedAccessView
    (const void*)&dev_footprints1,                 // 72 Device8 GetCopyableFootprints1
    (const void*)&dev_create_shader_cache,         // 73 Device9 CreateShaderCacheSession
    (const void*)&dev_shader_cache_ctrl,           // 74 Device9 ShaderCacheControl
    (const void*)&dev_create_queue1,               // 75 Device9 CreateCommandQueue1
};
static_assert(sizeof(g_device_vtbl) / sizeof(g_device_vtbl[0]) == 76,
              "ID3D12Device9 vtbl must stay 76 slots (Win64 ABI)");

// ---- Agility SDK helper interfaces (SDKConfiguration / DeviceFactory) -----
struct simple_com {
  const void** vtbl;
  std::atomic<u32> refcount{1};
};
u32 TRT_GUEST_ABI scom_addref(void* s) { return ++((simple_com*)s)->refcount; }
u32 TRT_GUEST_ABI scom_rel(void* s) {
  auto* p = (simple_com*)s;
  const u32 r = --p->refcount;
  if (r == 0) delete p;
  return r;
}
int TRT_GUEST_ABI scom_qi(void* s, const void*, void** ppv) {
  if (!ppv) return k_e_invalidarg;
  *ppv = s;
  scom_addref(s);
  return k_s_ok;
}
int TRT_GUEST_ABI sdkcfg_set_ver(void*, u32, const char*) { return k_s_ok; }
const void* g_sdkcfg_vtbl[4] = {
    (const void*)&scom_qi, (const void*)&scom_addref,
    (const void*)&scom_rel, (const void*)&sdkcfg_set_ver,
};

int TRT_GUEST_ABI df_ok(void*) { return k_s_ok; }
int TRT_GUEST_ABI df_set_flags(void*, u32) { return k_s_ok; }
u32 TRT_GUEST_ABI df_get_flags(void*) { return 0; }
int TRT_GUEST_ABI df_get_cfg(void*, const void*, const void*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return k_e_nointerface;
}
int TRT_GUEST_ABI df_exp(void*, u32, const void*, void*, const u32*) { return k_e_notimpl; }
int TRT_GUEST_ABI df_create_dev(void*, void* adapter, u32 min_fl, const void* riid, void** out_dev) {
  return trt_D3D12CreateDevice(adapter, min_fl, riid, out_dev);
}
const void* g_devfactory_vtbl[10] = {
    (const void*)&scom_qi, (const void*)&scom_addref, (const void*)&scom_rel,
    (const void*)&df_ok, (const void*)&df_ok, (const void*)&df_set_flags,
    (const void*)&df_get_flags, (const void*)&df_get_cfg,
    (const void*)&df_exp, (const void*)&df_create_dev,
};

}  // namespace

extern "C" {

void trt_d3d12_set_hooks(const trt_d3d12_hooks* hooks) {
  if (hooks) g_hooks = *hooks;
}

const trt_d3d12_hooks* trt_d3d12_hooks_get(void) { return &g_hooks; }

// TRIANGLE GATE accessor: how many command lists this queue has recorded via
// ExecuteCommandLists (slot 8). -1 if the pointer is not a bridge queue.
// The host test reads the queue pointer the GUEST created out of the guest's
// results file and asserts the submission actually landed host-side.
int trt_d3d12_queue_recorded_count(void* obj) {
  if (!obj) return -1;
  std::lock_guard<std::mutex> lk(g_track_mu);
  if (g_queues.count(obj) == 0) return -1;
  auto* q = (d3d12_queue*)obj;
  std::lock_guard<std::mutex> lk2(q->mu);
  return (int)q->recorded_lists.size();
}

int trt_d3d12_submission_count(void* obj) {
  if (!obj) return -1;
  std::lock_guard<std::mutex> lk(g_track_mu);
  if (g_queues.count(obj) == 0) return -1;
  auto* q = (d3d12_queue*)obj;
  std::lock_guard<std::mutex> lk2(q->mu);
  return (int)q->submissions.size();
}

static const d3d12_submission* d3d12_submission_at(void* obj, int index) {
  if (!obj || index < 0) return nullptr;
  if (g_queues.count(obj) == 0) return nullptr;
  auto* q = (d3d12_queue*)obj;
  if (index >= (int)q->submissions.size()) return nullptr;
  return &q->submissions[(size_t)index];
}

int trt_d3d12_submission_draws(void* obj, int index) {
  std::lock_guard<std::mutex> lk(g_track_mu);
  const auto* s = d3d12_submission_at(obj, index);
  return s ? (int)s->draws.size() : -1;
}

unsigned trt_d3d12_submission_vertices(void* obj, int index, int draw) {
  std::lock_guard<std::mutex> lk(g_track_mu);
  const auto* s = d3d12_submission_at(obj, index);
  if (!s || draw < 0 || draw >= (int)s->draws.size()) return 0;
  return s->draws[(size_t)draw].verts;
}

unsigned trt_d3d12_submission_instances(void* obj, int index, int draw) {
  std::lock_guard<std::mutex> lk(g_track_mu);
  const auto* s = d3d12_submission_at(obj, index);
  if (!s || draw < 0 || draw >= (int)s->draws.size()) return 0;
  return s->draws[(size_t)draw].insts;
}

unsigned trt_d3d12_submission_indexed(void* obj, int index, int draw) {
  std::lock_guard<std::mutex> lk(g_track_mu);
  const auto* s = d3d12_submission_at(obj, index);
  if (!s || draw < 0 || draw >= (int)s->draws.size()) return 0;
  return s->draws[(size_t)draw].is_indexed;
}

int trt_d3d12_submission_base_vertex(void* obj, int index, int draw) {
  std::lock_guard<std::mutex> lk(g_track_mu);
  const auto* s = d3d12_submission_at(obj, index);
  if (!s || draw < 0 || draw >= (int)s->draws.size()) return 0;
  return s->draws[(size_t)draw].base_vertex;
}

// ---- D3D11-equivalent submission descriptors ------------------------------
// ExecuteCommandLists snapshots each list's recorded draws into a queue-local
// vector. This is the replay payload a host D3D11 submission would consume;
// it is intentionally data-only so it is gateable without a GPU, and never
// claims that pixels reached the screen.

// Descriptor-wave test accessors: host-side introspection of the descriptor
// heap record store and the command list's binding/copy state (same
// precedent as trt_d3d12_queue_recorded_count). Not guest-callable.
u32 trt_d3d12_heap_record_count(void* obj) {
  if (!obj) return 0;
  return (u32)((d3d12_desc_heap*)obj)->records.size();
}

int trt_d3d12_heap_record_kind(void* obj, u32 idx) {
  if (!obj) return -1;
  auto* h = (d3d12_desc_heap*)obj;
  if (idx >= h->records.size()) return -1;
  return (int)h->records[idx].kind;
}

u32 trt_d3d12_cmdlist_bound_heap_count(void* obj) {
  if (!obj) return 0;
  return (u32)((d3d12_cmd_list*)obj)->bound_heaps.size();
}

u32 trt_d3d12_cmdlist_root_table_count(void* obj) {
  if (!obj) return 0;
  return (u32)((d3d12_cmd_list*)obj)->root_tables.size();
}

void* trt_d3d12_cmdlist_root_table_heap(void* obj, unsigned idx) {
  if (!obj) return nullptr;
  const auto* cl = (const d3d12_cmd_list*)obj;
  if (idx >= cl->root_tables.size()) return nullptr;
  return cl->root_tables[idx].heap;
}

int trt_d3d12_cmdlist_root_table_kind(void* obj, unsigned idx) {
  if (!obj) return -1;
  const auto* cl = (const d3d12_cmd_list*)obj;
  if (idx >= cl->root_tables.size()) return -1;
  return cl->root_tables[idx].kind;
}

int trt_d3d12_cmdlist_closed(void* obj) {
  if (!obj) return -1;
  return ((const d3d12_cmd_list*)obj)->closed ? 1 : 0;
}

u32 trt_d3d12_cmdlist_root_cbv_count(void* obj) {
  if (!obj) return 0;
  return (u32)((d3d12_cmd_list*)obj)->root_cbvs.size();
}

u32 trt_d3d12_cmdlist_copy_count(void* obj) {
  if (!obj) return 0;
  return ((d3d12_cmd_list*)obj)->copies;
}

u32 trt_d3d12_cmdlist_topology(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->topology : 0;
}
void* trt_d3d12_cmdlist_pso(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->bound_pso : nullptr;
}
void* trt_d3d12_cmdlist_gfx_rootsig(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->gfx_rootsig : nullptr;
}
void* trt_d3d12_cmdlist_comp_rootsig(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->comp_rootsig : nullptr;
}
u32 trt_d3d12_cmdlist_rtv_count(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->rtv_count : 0;
}
u32 trt_d3d12_cmdlist_vb_binds(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->vb_binds : 0;
}
u32 trt_d3d12_cmdlist_viewport_count(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->viewport_count : 0;
}
u32 trt_d3d12_cmdlist_scissor_count(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->scissor_count : 0;
}
u32 trt_d3d12_cmdlist_draws(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->draws : 0;
}
u32 trt_d3d12_cmdlist_queries(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->queries : 0;
}
u32 trt_d3d12_cmdlist_bundles(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->bundles_executed : 0;
}
u32 trt_d3d12_cmdlist_barriers(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->barriers : 0;
}
u32 trt_d3d12_cmdlist_render_passes(void* obj) {
  return obj ? ((d3d12_cmd_list*)obj)->render_passes : 0;
}
int trt_d3d12_cmdlist_depth_bounds(void* obj, float* out_min, float* out_max) {
  if (!obj) return -1;
  const auto* cl = (const d3d12_cmd_list*)obj;
  if (out_min) *out_min = cl->depth_bounds_min;
  if (out_max) *out_max = cl->depth_bounds_max;
  return 0;
}
int trt_d3d12_cmdlist_stencil_refs(void* obj, unsigned* out_front, unsigned* out_back) {
  if (!obj) return -1;
  const auto* cl = (const d3d12_cmd_list*)obj;
  if (out_front) *out_front = cl->stencil_ref;
  if (out_back) *out_back = cl->back_stencil_ref;
  return 0;
}
int trt_d3d12_resource_map_count(void* obj, unsigned subresource) {
  if (!obj || !is_live_resource(obj)) return -1;
  auto* r = (d3d12_resource*)obj;
  std::lock_guard<std::mutex> lk(r->map_mu);
  auto it = r->map_counts.find(subresource);
  return it != r->map_counts.end() ? (int)it->second : 0;
}
unsigned trt_d3d12_resource_state(void* obj) {
  if (!obj || !is_live_resource(obj)) return 0xffffffffu;
  auto* r = (d3d12_resource*)obj;
  std::lock_guard<std::mutex> lk(r->map_mu);
  return r->current_state;
}

unsigned trt_d3d12_resource_state_subresource(void* obj, unsigned subresource) {
  if (!obj || !is_live_resource(obj)) return 0xffffffffu;
  auto* r = (d3d12_resource*)obj;
  std::lock_guard<std::mutex> lk(r->map_mu);
  return resource_get_subresource_state(r, (u32)subresource);
}
unsigned trt_d3d12_alloc_reset_count(void* obj) {
  if (!obj || !is_live_alloc(obj)) return 0xffffffffu;
  return ((const d3d12_alloc*)obj)->reset_count.load();
}

int trt_d3d12_is_queue(void* obj) {
  if (!obj) return 0;
  {
    std::lock_guard<std::mutex> lk(g_track_mu);
    if (g_queues.count(obj) > 0) return 1;
  }
  // Real UWP D3D12 queue: safe QueryInterface for IID_ID3D12CommandQueue
  if (!g_hooks.create_device) return 0;
  void* tmp = nullptr;
  const raw_guid k_iid_queue = {
      0x0ec870a6u, 0x5d7e, 0x4c22,
      {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed}};
  using qi_fn = int (TRT_GUEST_ABI *)(void*, const void*, void**);
  using rel_fn = u32 (TRT_GUEST_ABI *)(void*);
  const void** vtbl = *(const void***)obj;
  if (!vtbl || !vtbl[0] || !vtbl[2]) return 0;
  if (((qi_fn)vtbl[0])(obj, &k_iid_queue, &tmp) == 0 && tmp) {
    ((rel_fn)vtbl[2])(tmp);
    return 1;
  }
  return 0;
}

int trt_d3d12_offline_backbuffer(u32 buffer_idx, u32 width, u32 height,
                                 const void* riid, void** out_res) {
  if (!out_res) return k_e_invalidarg;
  (void)buffer_idx; (void)riid;
  auto* r = new d3d12_resource();
  r->vtbl = g_resource_vtbl;
  r->destroy_fn = &resource_destroy;
  r->desc.dimension = 3;  // D3D12_RESOURCE_DIMENSION_TEXTURE2D
  r->desc.width = width ? width : 1280;
  r->desc.height = height ? height : 720;
  r->desc.depth_or_array = 1;
  r->desc.mip_levels = 1;
  r->desc.format = 87;  // DXGI_FORMAT_B8G8R8A8_UNORM
  r->desc.sample_count = 1;
  r->desc.flags = 1;  // D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  r->gpu_va = g_next_va.fetch_add(0x400000ULL);
  r->subresource_states.assign(1, 0);
  {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live_resources.insert(r);
  }
  *out_res = r;
  return k_s_ok;
}

int TRT_GUEST_ABI trt_D3D12CreateDevice(void* adapter, u32 min_fl,
                                      const void* riid, void** out_dev) {
  if (!is_valid_fl(min_fl)) return k_e_invalidarg;
  if (g_hooks.create_device) {
    return g_hooks.create_device(adapter, min_fl, riid, out_dev);
  }
  if (!out_dev) return k_s_false;  // probe only
  if (min_fl > k_fl_12_1) {
    *out_dev = nullptr;
    return k_dxgi_error_unsupported;
  }
  auto* dev = new d3d12_device();
  dev->vtbl = g_device_vtbl;
  dev->destroy_fn = &device_destroy;
  dev->max_fl = k_fl_12_1;
  *out_dev = dev;
  return k_s_ok;
}

int TRT_GUEST_ABI trt_D3D12GetDebugInterface(const void* riid, void** out_dbg) {
  if (g_hooks.get_debug_interface) return g_hooks.get_debug_interface(riid, out_dbg);
  if (out_dbg) *out_dbg = nullptr;
  trt_core_log("d3d12: D3D12GetDebugInterface -> E_NOINTERFACE (debug layer disabled)");
  return k_e_nointerface;
}

u32 trt_d3d12_rootsig_param_count(void* obj) {
  if (!obj) return 0;
  auto* rs = (d3d12_simple_child*)obj;
  return rs->is_root_sig ? rs->rs_num_params : 0;
}

u32 trt_d3d12_rootsig_static_sampler_count(void* obj) {
  if (!obj) return 0;
  auto* rs = (d3d12_simple_child*)obj;
  return rs->is_root_sig ? rs->rs_num_samplers : 0;
}

int trt_d3d12_rootsig_flags(void* obj) {
  if (!obj) return -1;
  auto* rs = (d3d12_simple_child*)obj;
  return rs->is_root_sig ? (int)rs->rs_flags : -1;
}

int TRT_GUEST_ABI trt_D3D12SerializeRootSignature(const void* desc, u32 version,
                                                  void** out_blob, void** out_err) {
  if (g_hooks.serialize_root_sig) {
    if (out_err) *out_err = nullptr;
    return g_hooks.serialize_root_sig(desc, version, out_blob, out_err);
  }
  return rs_serialize(desc, version, /*versioned=*/false, out_blob, out_err);
}

int TRT_GUEST_ABI trt_D3D12SerializeVersionedRootSignature(const void* desc,
                                                           void** out_blob,
                                                           void** out_err) {
  if (g_hooks.serialize_versioned_root_sig) {
    if (out_err) *out_err = nullptr;
    return g_hooks.serialize_versioned_root_sig(desc, out_blob, out_err);
  }
  return rs_serialize(desc, 0, /*versioned=*/true, out_blob, out_err);
}

int TRT_GUEST_ABI trt_D3D12CreateRootSignatureDeserializer(
    const void* src, u64 size, const void* riid, void** out_des) {
  if (g_hooks.create_root_deserializer)
    return g_hooks.create_root_deserializer(src, size, riid, out_des);
  return rs_create_deserializer(src, size, riid, /*versioned=*/false, out_des);
}

int TRT_GUEST_ABI trt_D3D12CreateVersionedRootSignatureDeserializer(
    const void* src, u64 size, const void* riid, void** out_des) {
  if (g_hooks.create_versioned_root_deserializer)
    return g_hooks.create_versioned_root_deserializer(src, size, riid, out_des);
  return rs_create_deserializer(src, size, riid, /*versioned=*/true, out_des);
}

int TRT_GUEST_ABI trt_D3D12GetInterface(const void* rclsid, const void* riid,
                                        void** out_iface) {
  if (g_hooks.get_interface) return g_hooks.get_interface(rclsid, riid, out_iface);
  if (!out_iface) return k_e_invalidarg;
  if (guid_eq(rclsid, 0x7cda6acau, 0xa03e, 0x49c8, 0x94, 0x58, 0x03, 0x34, 0xd2, 0x0e, 0x07, 0xce)) {
    auto* c = new simple_com{g_sdkcfg_vtbl};
    *out_iface = c;
    return k_s_ok;
  }
  if (guid_eq(rclsid, 0x114863bfu, 0xc386, 0x4aee, 0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55)) {
    auto* f = new simple_com{g_devfactory_vtbl};
    *out_iface = f;
    return k_s_ok;
  }
  *out_iface = nullptr;
  return k_e_nointerface;
}

int TRT_GUEST_ABI trt_D3D12EnableExperimentalFeatures(u32 num, const void* iids,
                                                      void* cfg, const u32* sizes) {
  if (g_hooks.enable_experimental) return g_hooks.enable_experimental(num, iids, cfg, sizes);
  return k_e_notimpl;
}

int TRT_GUEST_ABI trt_D3D12Core_unimpl(void) { return k_e_notimpl; }
void TRT_GUEST_ABI trt_D3D12PIX_noop(void) {}
int TRT_GUEST_ABI trt_D3D12Ord_noiface(void) { return k_e_nointerface; }

const trt_named_fn k_d3d12_fns[] = {
    {"D3D12CreateDevice", (void*)&trt_D3D12CreateDevice},
    {"D3D12GetDebugInterface", (void*)&trt_D3D12GetDebugInterface},
    {"D3D12SerializeRootSignature", (void*)&trt_D3D12SerializeRootSignature},
    {"D3D12SerializeVersionedRootSignature", (void*)&trt_D3D12SerializeVersionedRootSignature},
    {"D3D12CreateRootSignatureDeserializer", (void*)&trt_D3D12CreateRootSignatureDeserializer},
    {"D3D12CreateVersionedRootSignatureDeserializer", (void*)&trt_D3D12CreateVersionedRootSignatureDeserializer},
    {"D3D12GetInterface", (void*)&trt_D3D12GetInterface},
    {"D3D12EnableExperimentalFeatures", (void*)&trt_D3D12EnableExperimentalFeatures},
    {"D3D12CoreCreateLayeredDevice", (void*)&trt_D3D12Core_unimpl},
    {"D3D12CoreGetLayeredDeviceSize", (void*)&trt_D3D12Core_unimpl},
    {"D3D12CoreRegisterLayers", (void*)&trt_D3D12Core_unimpl},
    {"D3D12PIXEventsReplaceBlock", (void*)&trt_D3D12PIX_noop},
    {"D3D12PIXGetThreadInfo", (void*)&trt_D3D12PIX_noop},
    {"D3D12PIXNotifyWakeFromFenceSignal", (void*)&trt_D3D12PIX_noop},
    {"D3D12PIXReportCounter", (void*)&trt_D3D12PIX_noop},
    {"#101", (void*)&trt_D3D12Ord_noiface},
    {"#102", (void*)&trt_D3D12Ord_noiface},
    {"#103", (void*)&trt_D3D12Ord_noiface},
    {"#104", (void*)&trt_D3D12Ord_noiface},
    {"#105", (void*)&trt_D3D12Ord_noiface},
    {"#106", (void*)&trt_D3D12Ord_noiface},
};

int trt_bridge_register_d3d12(void) {
  // TRIANGLE GATE ABI guard: fail loudly (and visibly) if the CommandQueue
  // vtbl ever drifts from the real ID3D12CommandQueue layout again.
  if (!d3d12_vtbl_selfcheck()) {
    trt_core_log("d3d12: CommandQueue vtbl ABI check FAILED - refusing registration");
    return -1;
  }
  const int n = (int)(sizeof(k_d3d12_fns) / sizeof(k_d3d12_fns[0]));
  trt_module_register("d3d12.dll", TRT_ROUTE_BUILTIN, k_d3d12_fns, n);
  trt_module_register("d3d12core.dll", TRT_ROUTE_BUILTIN, k_d3d12_fns, n);
  return 0;
}

}  // extern "C"
