// tiramisu/tests/test_d3d12_copies.cpp
// D3D12 command-list execution regression test: data-moving copies,
// per-subresource barrier state, fence synchronization, descriptor-heap/root
// signature binding validation, and indexed draw recording.
//
// Proves:
//   CopyBufferRegion / CopyTextureRegion / CopyResource validate at record time
//     and move the resource backing bytes when ExecuteCommandLists lands
//     (recording alone never mutates a resource).
//   Subresource-correct backing: mips/array slices/plane offsets are shared by
//     Map, WriteToSubresource, ReadFromSubresource and the copies.
//   ResourceBarrier transitions track per-subresource state, apply in list
//     order on execution, support ALL_SUBRESOURCES, and reject bad indices.
//   Queue Signal + fence SetEventOnCompletion synchronize with list execution.
//   Descriptor views only land in a matching heap type; NULL descriptor init
//     clears a slot; root-signature slot/type validation rejects bad binds and
//     resolves a root table GPU handle to its heap + view kind.
//   DrawIndexedInstanced / DrawInstanced are recorded and snapshotted with
//     their real parameters; an unclosed list is refused by ECL visibly.
//
// All guest-ABI calls go through TRT_GUEST_ABI typedefs (Win64 ms_abi).
#include "../src/trt/trt.h"
#include "../src/trt/bridge_d3d12.h"

#include <atomic>
#include <chrono>
#include <stdio.h>
#include <string.h>
#include <thread>

namespace {

int g_checks = 0, g_failures = 0;
#define CHECK(cond, msg)                                                     \
  do {                                                                       \
    ++g_checks;                                                              \
    if (cond) {                                                              \
      printf("  ok: %s\n", msg);                                             \
    } else {                                                                 \
      ++g_failures;                                                          \
      printf("  FAIL: %s\n", msg);                                           \
    }                                                                        \
  } while (0)

struct heap_desc_pod { u32 type, num_descriptors, flags, node_mask; };
static_assert(sizeof(heap_desc_pod) == 16, "heap desc 16");

struct heap_props_pod {
  u32 type, cpu_page_prop, memory_pool, creation_node_mask, visible_node_mask;
};
static_assert(sizeof(heap_props_pod) == 20, "heap props 20");

struct resource_desc_pod {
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
static_assert(sizeof(resource_desc_pod) == 56, "resource desc 56");

struct queue_desc_pod { u32 type; i32 priority; u32 flags; u32 node_mask; };
static_assert(sizeof(queue_desc_pod) == 16, "queue desc 16");

struct box_pod { u32 left, top, front, right, bottom, back; };
static_assert(sizeof(box_pod) == 24, "BOX 24");

struct cbv_pod { u64 buffer_location; u32 size_in_bytes; u32 pad; };
static_assert(sizeof(cbv_pod) == 16, "CBV desc 16");

struct srv_pod {
  u32 format;
  u32 view_dimension;
  u32 shader4_component_mapping;
  u32 pad;
  u8 payload[24];
};
static_assert(sizeof(srv_pod) == 40, "SRV desc 40");

struct barrier_pod {
  u32 type;
  u32 flags;
  void* p0;
  void* p1;
  u32 s0;
  u32 s1;
};
static_assert(sizeof(barrier_pod) == 32, "barrier 32");

struct tex_copy_loc_pod {
  void* p_resource;
  u32 type;
  u32 pad;
  u8 payload[32];
};
static_assert(sizeof(tex_copy_loc_pod) == 48, "tex copy location 48");

struct ib_view_pod { u64 buffer_location; u32 size_in_bytes; u32 format; };
static_assert(sizeof(ib_view_pod) == 16, "IB view 16");

// Root-signature desc pods (matches the guest SDK layouts used by
// D3D12SerializeRootSignature; see also test_d3d12_rootsig.cpp).
struct rs_range_pod { u32 type, num, reg, space, offset; };
static_assert(sizeof(rs_range_pod) == 20, "D3D12_DESCRIPTOR_RANGE 20");
struct rs_table_pod { u32 num; u32 pad; const void* ranges; };
static_assert(sizeof(rs_table_pod) == 16, "D3D12_ROOT_DESCRIPTOR_TABLE 16");
struct rs_constants_pod { u32 reg, space, num32; };
union rs_param_union_pod {
  rs_table_pod table;
  rs_constants_pod constants;
  u32 raw[4];
};
static_assert(sizeof(rs_param_union_pod) == 16, "root param union 16");
struct rs_param_pod {
  u32 type;
  rs_param_union_pod u;
  u32 visibility;
};
static_assert(sizeof(rs_param_pod) == 32, "D3D12_ROOT_PARAMETER 32");
struct rs_desc_pod {
  u32 num_params;
  const rs_param_pod* params;
  u32 num_samplers;
  const void* samplers;
  u32 flags;
};
static_assert(sizeof(rs_desc_pod) == 40, "D3D12_ROOT_SIGNATURE_DESC 40");

using qi_fn = int (TRT_GUEST_ABI*)(void*, const void*, void**);
using rel_fn = u32 (TRT_GUEST_ABI*)(void*);
using cq_fn = int (TRT_GUEST_ABI*)(void*, const queue_desc_pod*, const void*, void**);
using alloc_fn = int (TRT_GUEST_ABI*)(void*, u32, const void*, void**);
using cl_fn = int (TRT_GUEST_ABI*)(void*, u32, u32, void*, void*, const void*, void**);
using ecl_fn = void (TRT_GUEST_ABI*)(void*, u32, void* const*);
using close_fn = int (TRT_GUEST_ABI*)(void*);
using reset_cl_fn = int (TRT_GUEST_ABI*)(void*, void*, void*);
using descheap_fn = int (TRT_GUEST_ABI*)(void*, const heap_desc_pod*, const void*, void**);
using hstart_fn = u64* (TRT_GUEST_ABI*)(void*, u64*);
using commit_fn = int (TRT_GUEST_ABI*)(void*, const heap_props_pod*, u32,
                                       const resource_desc_pod*, u32,
                                       const void*, const void*, void**);
using map_fn = int (TRT_GUEST_ABI*)(void*, u32, const void*, void**);
using unmap_fn = void (TRT_GUEST_ABI*)(void*, u32, const void*);
using wsub_fn = int (TRT_GUEST_ABI*)(void*, u32, const box_pod*, const void*,
                                     u32, u32);
using rsub_fn = int (TRT_GUEST_ABI*)(void*, void*, u32, u32, u32, const box_pod*);
using cbr_fn = void (TRT_GUEST_ABI*)(void*, void*, u64, void*, u64, u64);
using cpr_fn = void (TRT_GUEST_ABI*)(void*, void*, void*);
using ctr_fn = void (TRT_GUEST_ABI*)(void*, const tex_copy_loc_pod*, u32, u32,
                                     u32, const tex_copy_loc_pod*, const box_pod*);
using barrier_fn = void (TRT_GUEST_ABI*)(void*, u32, const void*);
using cbv_fn = void (TRT_GUEST_ABI*)(void*, const cbv_pod*, u64);
using srv_fn = void (TRT_GUEST_ABI*)(void*, void*, const srv_pod*, u64);
using table_fn = void (TRT_GUEST_ABI*)(void*, u32, u64);
using set_rs_fn = void (TRT_GUEST_ABI*)(void*, void*);
using topo_fn = void (TRT_GUEST_ABI*)(void*, u32);
using ib_fn = void (TRT_GUEST_ABI*)(void*, const ib_view_pod*);
using draw_inst_fn = void (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32);
using draw_idx_fn = void (TRT_GUEST_ABI*)(void*, u32, u32, u32, i32, u32);
using cf_fn = int (TRT_GUEST_ABI*)(void*, u64, u32, const void*, void**);
using gcv_fn = u64 (TRT_GUEST_ABI*)(void*);
using fsig_fn = int (TRT_GUEST_ABI*)(void*, u64);
using sev_fn = int (TRT_GUEST_ABI*)(void*, u64, void*);
using qsig_fn = int (TRT_GUEST_ABI*)(void*, void*, u64);
using serialize_fn = int (TRT_GUEST_ABI*)(const void*, u32, void**, void**);
using get_ptr_fn = void* (TRT_GUEST_ABI*)(void*);
using get_size_fn = u64 (TRT_GUEST_ABI*)(void*);
using create_rs_fn = int (TRT_GUEST_ABI*)(void*, u32, const void*, u64,
                                          const void*, void**);

const void** vtbl_of(void* o) { return *(const void***)o; }

tex_copy_loc_pod make_subres_loc(void* res, u32 sub) {
  tex_copy_loc_pod l{};
  l.p_resource = res;
  l.type = 0;
  memcpy(l.payload, &sub, 4);
  return l;
}

tex_copy_loc_pod make_placed_loc(void* res, u64 off, u32 fmt, u32 w, u32 h,
                                 u32 d, u32 pitch) {
  tex_copy_loc_pod l{};
  l.p_resource = res;
  l.type = 1;
  memcpy(l.payload + 0, &off, 8);
  memcpy(l.payload + 8, &fmt, 4);
  memcpy(l.payload + 12, &w, 4);
  memcpy(l.payload + 16, &h, 4);
  memcpy(l.payload + 20, &d, 4);
  memcpy(l.payload + 24, &pitch, 4);
  return l;
}

void* pack_sub_before(u32 subres, u32 state_before) {
  u64 v = ((u64)state_before << 32) | (u64)subres;
  return (void*)(uintptr_t)v;
}

void* make_buffer(void* dev, const void** dvt, u64 bytes) {
  heap_props_pod props{1, 0, 1, 0, 0};
  resource_desc_pod d{};
  d.dimension = 1;
  d.width = bytes;
  d.height = 1;
  d.depth_or_array = 1;
  d.mip_levels = 1;
  d.sample_count = 1;
  void* res = nullptr;
  if (((commit_fn)dvt[27])(dev, &props, 0, &d, 0, nullptr, nullptr, &res) != 0)
    return nullptr;
  return res;
}

void* make_texture2d(void* dev, const void** dvt, u32 w, u32 h,
                     u32 mips = 1, u32 format = 28) {
  heap_props_pod props{1, 0, 1, 0, 0};
  resource_desc_pod d{};
  d.dimension = 3;
  d.width = w;
  d.height = h;
  d.depth_or_array = 1;
  d.mip_levels = (u16)mips;
  d.format = format;
  d.sample_count = 1;
  void* res = nullptr;
  if (((commit_fn)dvt[27])(dev, &props, 0, &d, 0, nullptr, nullptr, &res) != 0)
    return nullptr;
  return res;
}

void reset_list(void* cl, void* alloc, const void** clvt) {
  ((reset_cl_fn)clvt[10])(cl, alloc, nullptr);
}

void execute_list(void* q, const void** qvt, void* cl, const void** clvt) {
  ((close_fn)clvt[9])(cl);
  void* one[1] = {cl};
  ((ecl_fn)qvt[8])(q, 1, one);
}

u8* map_resource(void* res, const void** rvt) {
  void* p = nullptr;
  if (((map_fn)rvt[8])(res, 0, nullptr, &p) != 0) return nullptr;
  return (u8*)p;
}

void unmap_resource(void* res, const void** rvt) {
  ((unmap_fn)rvt[9])(res, 0, nullptr);
}

}  // namespace

int main() {
  printf("tiramisu D3D12 command-list copy/execution test\n");
  CHECK(trt_bridge_register_d3d12() == 0, "register d3d12 bridge");

  void* dev = nullptr;
  CHECK(trt_D3D12CreateDevice(nullptr, 0xc000, nullptr, &dev) == 0 && dev,
        "D3D12CreateDevice -> S_OK");
  if (!dev) {
    printf("RESULT: FAILED\n");
    return 1;
  }
  const void** dvt = vtbl_of(dev);

  void* q = nullptr;
  queue_desc_pod qd{};
  ((cq_fn)dvt[8])(dev, &qd, nullptr, &q);
  void* alloc = nullptr;
  ((alloc_fn)dvt[9])(dev, 0, nullptr, &alloc);
  void* cl = nullptr;
  ((cl_fn)dvt[12])(dev, 0, 0, alloc, nullptr, nullptr, &cl);
  CHECK(q && alloc && cl, "queue, allocator, command list created");
  if (!q || !alloc || !cl) {
    printf("RESULT: FAILED\n");
    return 1;
  }
  const void** qvt = vtbl_of(q);
  const void** clvt = vtbl_of(cl);

  // ---- 1. CopyBufferRegion executes on ExecuteCommandLists ---------------
  {
    void* src = make_buffer(dev, dvt, 1024);
    void* dst = make_buffer(dev, dvt, 1024);
    CHECK(src && dst, "CreateCommittedResource buffers (1024B) -> S_OK");
    if (src && dst) {
      const void** svt = vtbl_of(src);
      const void** dvt2 = vtbl_of(dst);
      u8* sp = map_resource(src, svt);
      for (int i = 0; i < 128; ++i) sp[i] = (u8)(i * 3 + 7);
      unmap_resource(src, svt);

      reset_list(cl, alloc, clvt);
      const u32 c0 = trt_d3d12_cmdlist_copy_count(cl);
      ((cbr_fn)clvt[15])(cl, dst, 64, src, 0, 128);
      CHECK(trt_d3d12_cmdlist_copy_count(cl) == c0 + 1,
            "CopyBufferRegion recorded into the list");

      bool untouched = true;
      u8* dp = map_resource(dst, dvt2);
      for (int i = 0; i < 192; ++i) untouched = untouched && dp[i] == 0;
      unmap_resource(dst, dvt2);
      CHECK(untouched,
            "recording CopyBufferRegion does not mutate the destination yet");

      execute_list(q, qvt, cl, clvt);
      dp = map_resource(dst, dvt2);
      bool ok = true;
      for (int i = 0; i < 1024; ++i) {
        const u8 want = (i >= 64 && i < 192) ? (u8)((i - 64) * 3 + 7) : 0;
        ok = ok && dp[i] == want;
      }
      unmap_resource(dst, dvt2);
      CHECK(ok, "CopyBufferRegion moves bytes into dst+64 on execution");

      sp = map_resource(src, svt);
      bool src_ok = true;
      for (int i = 0; i < 128; ++i) src_ok = src_ok && sp[i] == (u8)(i * 3 + 7);
      unmap_resource(src, svt);
      CHECK(src_ok, "CopyBufferRegion leaves the source unchanged");

      reset_list(cl, alloc, clvt);
      const u32 c1 = trt_d3d12_cmdlist_copy_count(cl);
      ((cbr_fn)clvt[15])(cl, dst, 960, src, 0, 128);
      CHECK(trt_d3d12_cmdlist_copy_count(cl) == c1,
            "CopyBufferRegion past the destination end is rejected");
      void* tex_bad = make_texture2d(dev, dvt, 16, 16);
      ((cbr_fn)clvt[15])(cl, tex_bad, 0, src, 0, 16);
      CHECK(trt_d3d12_cmdlist_copy_count(cl) == c1,
            "CopyBufferRegion on a texture resource is rejected");
    }
  }

  // ---- 2. CopyTextureRegion (subresource + placed footprint) -------------
  {
    void* tex_a = make_texture2d(dev, dvt, 32, 32);
    void* tex_b = make_texture2d(dev, dvt, 32, 32);
    CHECK(tex_a && tex_b, "CreateCommittedResource TEX2D 32x32 -> S_OK");
    if (tex_a && tex_b) {
      const void** avt = vtbl_of(tex_a);
      const void** bvt = vtbl_of(tex_b);
      u8 pattern[32 * 128];
      for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
          const u8 v = (u8)((x * 5 + y * 11 + 3) & 0xff);
          pattern[y * 128 + x * 4 + 0] = v;
          pattern[y * 128 + x * 4 + 1] = (u8)(v + 1);
          pattern[y * 128 + x * 4 + 2] = (u8)(v + 2);
          pattern[y * 128 + x * 4 + 3] = 0xff;
        }
      }
      box_pod full{0, 0, 0, 32, 32, 1};
      CHECK(((wsub_fn)avt[12])(tex_a, 0, &full, pattern, 128, 128) == 0,
            "WriteToSubresource fills tex_a");

      reset_list(cl, alloc, clvt);
      const u32 c0 = trt_d3d12_cmdlist_copy_count(cl);
      box_pod sub_box{2, 2, 0, 18, 18, 1};
      tex_copy_loc_pod dst_loc = make_subres_loc(tex_b, 0);
      tex_copy_loc_pod src_loc = make_subres_loc(tex_a, 0);
      ((ctr_fn)clvt[16])(cl, &dst_loc, 4, 4, 0, &src_loc, &sub_box);
      CHECK(trt_d3d12_cmdlist_copy_count(cl) == c0 + 1,
            "CopyTextureRegion(subresource box) recorded");
      execute_list(q, qvt, cl, clvt);

      u8 got[32 * 128] = {};
      CHECK(((rsub_fn)bvt[13])(tex_b, got, 128, 128, 0, &full) == 0,
            "ReadFromSubresource reads tex_b after copy");
      bool box_ok = true;
      for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
          bool in_dst = (x >= 4 && x < 20 && y >= 4 && y < 20);
          bool in_src = (x >= 2 && x < 18 && y >= 2 && y < 18);
          const int sx = x - 4 + 2;
          const int sy = y - 4 + 2;
          const u8* want = in_dst ? &pattern[sy * 128 + sx * 4]
                                  : (const u8*)"\0\0\0\0";
          (void)in_src;
          for (int c = 0; c < 4; ++c) {
            if (got[y * 128 + x * 4 + c] != want[c]) box_ok = false;
          }
        }
      }
      CHECK(box_ok,
            "CopyTextureRegion(subresource) lands at dst offset with same bytes");

      // Placed footprint upload buffer -> texture.
      void* tex_c = make_texture2d(dev, dvt, 16, 16);
      void* upload = make_buffer(dev, dvt, 16 * 16 * 4);
      CHECK(tex_c && upload, "CreateCommittedResource(tex + upload) -> S_OK");
      if (tex_c && upload) {
        const void** cvt = vtbl_of(tex_c);
        const void** uvt = vtbl_of(upload);
        u8 up[16 * 16 * 4];
        for (int i = 0; i < (int)sizeof(up); ++i) up[i] = (u8)(i * 7 + 1);
        u8* up_p = map_resource(upload, uvt);
        memcpy(up_p, up, sizeof(up));
        unmap_resource(upload, uvt);

        reset_list(cl, alloc, clvt);
        const u32 c1 = trt_d3d12_cmdlist_copy_count(cl);
        tex_copy_loc_pod dst_c = make_subres_loc(tex_c, 0);
        tex_copy_loc_pod src_up = make_placed_loc(upload, 0, 28, 16, 16, 1, 64);
        ((ctr_fn)clvt[16])(cl, &dst_c, 0, 0, 0, &src_up, nullptr);
        CHECK(trt_d3d12_cmdlist_copy_count(cl) == c1 + 1,
              "CopyTextureRegion(placed footprint) recorded");

        // Bad placed row pitch is rejected before recording.
        tex_copy_loc_pod bad_up = make_placed_loc(upload, 0, 28, 16, 16, 1, 32);
        ((ctr_fn)clvt[16])(cl, &dst_c, 0, 0, 0, &bad_up, nullptr);
        CHECK(trt_d3d12_cmdlist_copy_count(cl) == c1 + 1,
              "CopyTextureRegion(placed RowPitch too small) rejected");

        // Invalid subresource index is rejected.
        tex_copy_loc_pod bad_sub = make_subres_loc(tex_c, 1);
        ((ctr_fn)clvt[16])(cl, &bad_sub, 0, 0, 0, &dst_c, nullptr);
        CHECK(trt_d3d12_cmdlist_copy_count(cl) == c1 + 1,
              "CopyTextureRegion(subresource past end) rejected");

        // Both locations placed is invalid.
        ((ctr_fn)clvt[16])(cl, &src_up, 0, 0, 0, &bad_up, nullptr);
        CHECK(trt_d3d12_cmdlist_copy_count(cl) == c1 + 1,
              "CopyTextureRegion(both PLACED_FOOTPRINT) rejected");

        execute_list(q, qvt, cl, clvt);
        box_pod full16{0, 0, 0, 16, 16, 1};
        u8 tex_got[16 * 16 * 4] = {};
        CHECK(((rsub_fn)cvt[13])(tex_c, tex_got, 64, 64, 0, &full16) == 0 &&
                  memcmp(tex_got, up, sizeof(up)) == 0,
              "placed-footprint copy copies upload bytes into the texture");
      }
    }
  }

  // ---- 3. CopyResource execution + descriptor validation -----------------
  {
    void* sx = make_texture2d(dev, dvt, 16, 16);
    void* sy = make_texture2d(dev, dvt, 16, 16);
    void* sz = make_texture2d(dev, dvt, 8, 8);
    CHECK(sx && sy && sz, "CreateCommittedResource copies -> S_OK");
    if (sx && sy && sz) {
      const void** xvt = vtbl_of(sx);
      const void** yvt = vtbl_of(sy);
      u8 pat[16 * 16 * 4];
      for (int i = 0; i < (int)sizeof(pat); ++i) pat[i] = (u8)(i * 13 + 5);
      box_pod full16{0, 0, 0, 16, 16, 1};
      ((wsub_fn)xvt[12])(sx, 0, &full16, pat, 64, 64);

      reset_list(cl, alloc, clvt);
      const u32 c0 = trt_d3d12_cmdlist_copy_count(cl);
      ((cpr_fn)clvt[17])(cl, sy, sx);
      CHECK(trt_d3d12_cmdlist_copy_count(cl) == c0 + 1,
            "CopyResource recorded");
      ((cpr_fn)clvt[17])(cl, sz, sx);
      CHECK(trt_d3d12_cmdlist_copy_count(cl) == c0 + 1,
            "CopyResource with mismatched dimensions rejected");
      execute_list(q, qvt, cl, clvt);

      u8 got[16 * 16 * 4] = {};
      CHECK(((rsub_fn)yvt[13])(sy, got, 64, 64, 0, &full16) == 0 &&
                memcmp(got, pat, sizeof(pat)) == 0,
            "CopyResource copies all subresource bytes on execution");
    }
  }

  // ---- 4. ResourceBarrier per-subresource state tracking -----------------
  {
    void* tex = make_texture2d(dev, dvt, 16, 16, 2 /*mips => 2 subresources*/);
    CHECK(tex != nullptr, "CreateCommittedResource TEX2D 16x16x2mips -> S_OK");
    if (tex) {
      reset_list(cl, alloc, clvt);
      barrier_pod bs[2]{};
      bs[0].type = 0;
      bs[0].p0 = tex;
      bs[0].p1 = pack_sub_before(0, 0);
      bs[0].s0 = 0x400;  // COPY_DEST
      bs[1].type = 0;
      bs[1].p0 = tex;
      bs[1].p1 = pack_sub_before(1, 0);
      bs[1].s0 = 0x800;  // COPY_SOURCE
      ((barrier_fn)clvt[26])(cl, 2, bs);
      CHECK(trt_d3d12_cmdlist_barriers(cl) == 2 &&
                trt_d3d12_resource_state_subresource(tex, 0) == 0 &&
                trt_d3d12_resource_state_subresource(tex, 1) == 0,
            "barrier recording does not mutate subresource state yet");
      execute_list(q, qvt, cl, clvt);
      CHECK(trt_d3d12_resource_state_subresource(tex, 0) == 0x400 &&
                trt_d3d12_resource_state_subresource(tex, 1) == 0x800 &&
                trt_d3d12_resource_state(tex) == 0x400,
            "barriers apply per-subresource state on execution");

      reset_list(cl, alloc, clvt);
      const u32 b0 = trt_d3d12_cmdlist_barriers(cl);
      barrier_pod all{};
      all.type = 0;
      all.p0 = tex;
      all.p1 = pack_sub_before(0xffffffffu, 0x400);
      all.s0 = 0x800;
      ((barrier_fn)clvt[26])(cl, 1, &all);
      barrier_pod bad{};
      bad.type = 0;
      bad.p0 = tex;
      bad.p1 = pack_sub_before(2, 0);
      bad.s0 = 0x400;
      ((barrier_fn)clvt[26])(cl, 1, &bad);
      CHECK(trt_d3d12_cmdlist_barriers(cl) == b0 + 1,
            "barrier with subresource past the mip count is rejected");
      execute_list(q, qvt, cl, clvt);
      CHECK(trt_d3d12_resource_state_subresource(tex, 0) == 0x800 &&
                trt_d3d12_resource_state_subresource(tex, 1) == 0x800 &&
                trt_d3d12_resource_state(tex) == 0x800,
            "ALL_SUBRESOURCES transition updates every subresource state");
    }
  }

  // ---- 5. Fence Signal / SetEventOnCompletion + copy execution -----------
  {
    void* f = nullptr;
    ((cf_fn)dvt[36])(dev, 0, 0, nullptr, &f);
    void* src = make_buffer(dev, dvt, 64);
    void* dst = make_buffer(dev, dvt, 64);
    CHECK(f && src && dst, "fence + copy buffers created");
    if (f && src && dst) {
      const void** fvt = vtbl_of(f);
      const void** svt = vtbl_of(src);
      const void** dvt2 = vtbl_of(dst);
      u8* sp = map_resource(src, svt);
      for (int i = 0; i < 64; ++i) sp[i] = (u8)(i + 50);
      unmap_resource(src, svt);

      std::atomic<bool> done{false};
      std::atomic<int> hr{-1};
      std::thread waiter([&] {
        hr = ((sev_fn)fvt[9])(f, 7, nullptr);
        done = true;
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(120));
      CHECK(!done.load(), "SetEventOnCompletion(7,NULL) blocks before Signal");

      reset_list(cl, alloc, clvt);
      ((cbr_fn)clvt[15])(cl, dst, 0, src, 0, 64);
      execute_list(q, qvt, cl, clvt);
      CHECK(((qsig_fn)qvt[9])(q, f, 7) == 0, "queue Signal(fence,7) -> S_OK");
      waiter.join();
      CHECK(done.load() && hr.load() == 0 &&
                ((gcv_fn)fvt[8])(f) == 7,
            "fence reaches 7 and the blocked waiter returns S_OK");
      u8* dp = map_resource(dst, dvt2);
      bool ok = true;
      for (int i = 0; i < 64; ++i) ok = ok && dp[i] == (u8)(i + 50);
      unmap_resource(dst, dvt2);
      CHECK(ok, "copy executed before the fence signal is visible to the waiter");
    }
  }

  // ---- 6. Descriptor heap types, NULL init, root signature bindings ------
  {
    heap_desc_pod cdesc{0, 8, 1, 0};  // CBV_SRV_UAV, shader-visible
    heap_desc_pod rdesc{2, 4, 0, 0};  // RENDER_TARGET
    heap_desc_pod sdesc{1, 4, 1, 0};  // SAMPLER
    void *csu = nullptr, *rtv_h = nullptr, *samp_h = nullptr;
    ((descheap_fn)dvt[14])(dev, &cdesc, nullptr, &csu);
    ((descheap_fn)dvt[14])(dev, &rdesc, nullptr, &rtv_h);
    ((descheap_fn)dvt[14])(dev, &sdesc, nullptr, &samp_h);
    void* bad_h = nullptr;
    heap_desc_pod bad_desc{0, 8, 2, 0};
    int hr_bad_heap = ((descheap_fn)dvt[14])(dev, &bad_desc, nullptr, &bad_h);
    CHECK(csu && rtv_h && samp_h && hr_bad_heap != 0 && bad_h == nullptr,
          "CreateDescriptorHeap rejects unknown flags; creates CSU/RTV/SAMPLER");

    u64 csu_start = 0, csu_gpu = 0, rtv_start = 0;
    if (csu) {
      ((hstart_fn)vtbl_of(csu)[9])(csu, &csu_start);
      ((hstart_fn)vtbl_of(csu)[10])(csu, &csu_gpu);
    }
    if (rtv_h) ((hstart_fn)vtbl_of(rtv_h)[9])(rtv_h, &rtv_start);

    void* tex = make_texture2d(dev, dvt, 16, 16);
    srv_pod srv{};
    srv.format = 28;
    srv.view_dimension = 4;  // TEX2D
    srv.shader4_component_mapping = 0x5886;
    ((srv_fn)dvt[18])(dev, tex, &srv, csu_start + 0 * 32);
    CHECK(csu && trt_d3d12_heap_record_kind(csu, 0) == 1,
          "SRV lands in slot 0 of the CSU heap");

    u8 dummy[64] = {};
    ((srv_fn)dvt[18])(dev, tex, &srv, rtv_start);
    CHECK(rtv_h && trt_d3d12_heap_record_kind(rtv_h, 0) == (int)0xffffffffu,
          "SRV into an RTV heap fails visibly, slot stays empty");
    // Create a SRV in slot 3, then NULL/null must clear it.
    ((srv_fn)dvt[18])(dev, tex, &srv, csu_start + 3 * 32);
    CHECK(trt_d3d12_heap_record_kind(csu, 3) == 1, "SRV in slot 3");
    ((srv_fn)dvt[18])(dev, nullptr, nullptr, csu_start + 3 * 32);
    CHECK(trt_d3d12_heap_record_kind(csu, 3) == (int)0xffffffffu,
          "CreateShaderResourceView(NULL,NULL) clears the descriptor slot");
    ((cbv_fn)dvt[17])(dev, (const cbv_pod*)dummy, rtv_start);
    CHECK(rtv_h && trt_d3d12_heap_record_kind(rtv_h, 1) == (int)0xffffffffu,
          "CBV into an RTV heap fails visibly, slot stays empty");

    // Root signature: param 0 = 32-bit constants, param 1 = SRV table,
    // param 2 = CBV descriptor.
    static rs_range_pod range{};
    range.type = 0;  // SRV
    range.num = 1;
    range.reg = 0;
    range.space = 0;
    range.offset = 0;
    static rs_param_pod params[3]{};
    params[0].type = 1;  // 32BIT_CONSTANTS
    params[0].u.constants.reg = 0;
    params[0].u.constants.num32 = 4;
    params[1].type = 0;  // DESCRIPTOR_TABLE
    params[1].u.table.num = 1;
    params[1].u.table.ranges = &range;
    params[2].type = 2;  // CBV
    rs_desc_pod rdesc_pod{3, params, 0, nullptr, 0};
    void* blob = nullptr;
    void* err = nullptr;
    int hr_ser = ((serialize_fn)&trt_D3D12SerializeRootSignature)(&rdesc_pod, 1, &blob, &err);
    CHECK(hr_ser == 0 && blob != nullptr, "SerializeRootSignature -> S_OK + blob");
    void* rs = nullptr;
    if (blob) {
      const void** bvt = vtbl_of(blob);
      void* bptr = ((get_ptr_fn)bvt[3])(blob);
      u64 bsize = ((get_size_fn)bvt[4])(blob);
      int hr_rs = ((create_rs_fn)dvt[16])(dev, 0, bptr, bsize, nullptr, &rs);
      CHECK(hr_rs == 0 && rs != nullptr && trt_d3d12_rootsig_param_count(rs) == 3,
            "CreateRootSignature sees 3 root parameters");
    }

    reset_list(cl, alloc, clvt);
    ((set_rs_fn)clvt[30])(cl, rs);
    ((table_fn)clvt[32])(cl, 0, csu_gpu);  // slot 0 is constants, not a table
    CHECK(trt_d3d12_cmdlist_root_table_count(cl) == 0,
          "root table into a 32-bit-constants slot is rejected");
    ((table_fn)clvt[32])(cl, 1, csu_gpu);  // slot 1 is the SRV table
    CHECK(trt_d3d12_cmdlist_root_table_count(cl) == 1 &&
              trt_d3d12_cmdlist_root_table_heap(cl, 0) == csu &&
              trt_d3d12_cmdlist_root_table_kind(cl, 0) == 1,
          "root table slot 1 resolves to the CSU heap SRV record");
    ((table_fn)clvt[32])(cl, 3, csu_gpu);  // past the 3 params
    CHECK(trt_d3d12_cmdlist_root_table_count(cl) == 1,
          "root table past the root signature parameter count is rejected");
    using cbvr_fn = void (TRT_GUEST_ABI*)(void*, u32, u64);
    ((cbvr_fn)clvt[38])(cl, 1, 0x100000);  // slot 1 is a table
    CHECK(trt_d3d12_cmdlist_root_cbv_count(cl) == 0,
          "root CBV into a descriptor-table slot is rejected");
    ((cbvr_fn)clvt[38])(cl, 2, 0x100000);  // slot 2 is CBV
    CHECK(trt_d3d12_cmdlist_root_cbv_count(cl) == 1,
          "root CBV into the CBV parameter slot is recorded");
    ((table_fn)clvt[32])(cl, 1, 0x1234);  // unresolvable GPU handle
    CHECK(trt_d3d12_cmdlist_root_table_count(cl) == 2 &&
              trt_d3d12_cmdlist_root_table_heap(cl, 1) == nullptr &&
              trt_d3d12_cmdlist_root_table_kind(cl, 1) == -1,
          "unresolvable root table handle is accepted but recorded as unresolved");
    ((rel_fn)vtbl_of(blob)[2])(blob);
  }

  // ---- 7. Draw recording + unclosed-list refusal -------------------------
  {
    reset_list(cl, alloc, clvt);
    ((topo_fn)clvt[20])(cl, 4);  // TRIANGLELIST
    ib_view_pod ibv{0x1000, 64, 57};
    ((ib_fn)clvt[43])(cl, &ibv);
    ((draw_idx_fn)clvt[13])(cl, 6, 2, 0, 1, 0);
    ((draw_inst_fn)clvt[12])(cl, 3, 1, 0, 0);
    CHECK(trt_d3d12_cmdlist_closed(cl) == 0, "list is open after Reset");
    const int before = trt_d3d12_queue_recorded_count(q);
    {
      void* one[1] = {cl};
      ((ecl_fn)qvt[8])(q, 1, one);
    }
    CHECK(trt_d3d12_queue_recorded_count(q) == before,
          "ExecuteCommandLists refuses an unclosed command list visibly");
    execute_list(q, qvt, cl, clvt);
    const int sub = trt_d3d12_submission_count(q);
    CHECK(trt_d3d12_queue_recorded_count(q) == before + 1 && sub >= 1,
          "closed command list is recorded by ExecuteCommandLists");
    const int idx = sub - 1;
    CHECK(trt_d3d12_submission_draws(q, idx) == 2 &&
              trt_d3d12_submission_vertices(q, idx, 0) == 6 &&
              trt_d3d12_submission_instances(q, idx, 0) == 2 &&
              trt_d3d12_submission_indexed(q, idx, 0) == 1 &&
              trt_d3d12_submission_base_vertex(q, idx, 0) == 1 &&
              trt_d3d12_submission_vertices(q, idx, 1) == 3 &&
              trt_d3d12_submission_indexed(q, idx, 1) == 0,
          "DrawIndexedInstanced/DrawInstanced snapshot carries real parameters");
  }

  printf("checks=%d failures=%d\n", g_checks, g_failures);
  if (g_failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: FAILED\n");
  return 1;
}
