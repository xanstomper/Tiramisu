// tiramisu/src/trt/bridge_d3d12.h
// Direct3D 12 bridge (d3d12.dll + d3d12core.dll):
//   - On Xbox UWP: forwards D3D12 entry points to the real hardware d3d12.dll
//     while integrating with DXGI CoreWindow swapchain management in bridge_d3d.
//   - Offline / Linux CI: provides a full stateful software D3D12 COM runtime
//     (ID3D12Device4, ID3D12CommandQueue, ID3D12GraphicsCommandList, ID3D12Fence,
//     ID3D12Resource, ID3D12DescriptorHeap, ID3D12RootSignature, PipelineState,
//     and DXBC root-signature serialization) matching MSVC Win64 vtable/ABI layouts.
#ifndef TIRAMISU_BRIDGE_D3D12_H
#define TIRAMISU_BRIDGE_D3D12_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// A recorded command list reduced to host-drawable parameters.
typedef struct trt_d3d12_draw_desc {
  u32 topology;
  u32 vertices;
  u32 instances;
  u32 start_vertex;
  u32 start_instance;
  u32 is_indexed;
  i32 base_vertex;
} trt_d3d12_draw_desc;

typedef struct trt_d3d12_submit_desc {
  u32 count;
  const trt_d3d12_draw_desc* draws;
} trt_d3d12_submit_desc;

typedef struct trt_d3d12_hooks {
  int (TRT_GUEST_ABI *create_device)(void* adapter, u32 min_fl, const void* riid,
                                     void** out_dev);
  int (TRT_GUEST_ABI *get_debug_interface)(const void* riid, void** out_dbg);
  int (TRT_GUEST_ABI *serialize_root_sig)(const void* desc, u32 version,
                                          void** out_blob, void** out_err);
  int (TRT_GUEST_ABI *serialize_versioned_root_sig)(const void* desc,
                                                    void** out_blob,
                                                    void** out_err);
  int (TRT_GUEST_ABI *create_root_deserializer)(const void* src, u64 size,
                                                const void* riid, void** out_des);
  int (TRT_GUEST_ABI *create_versioned_root_deserializer)(const void* src,
                                                          u64 size,
                                                          const void* riid,
                                                          void** out_des);
  int (TRT_GUEST_ABI *get_interface)(const void* rclsid, const void* riid,
                                     void** out_iface);
  int (TRT_GUEST_ABI *enable_experimental)(u32 num_features, const void* iids,
                                           void* config_structs, const u32* sizes);
  // Host-side draw submission for a replayed command list. NULL = no host
  // GPU path; the submission is still recorded and named (never silent).
  int (TRT_GUEST_ABI *submit)(const trt_d3d12_submit_desc* desc);
} trt_d3d12_hooks;

void trt_d3d12_set_hooks(const trt_d3d12_hooks* hooks);
const trt_d3d12_hooks* trt_d3d12_hooks_get(void);

// Returns 1 if `obj` implements ID3D12CommandQueue (offline bridge object or
// live COM QueryInterface for IID_ID3D12CommandQueue).
int trt_d3d12_is_queue(void* obj);

// Returns an offline ID3D12Resource* representing swapchain backbuffer `buffer_idx`.
int trt_d3d12_offline_backbuffer(u32 buffer_idx, u32 width, u32 height,
                                 const void* riid, void** out_res);

int trt_bridge_register_d3d12(void);

int TRT_GUEST_ABI trt_D3D12CreateDevice(void* adapter, u32 min_fl,
                                      const void* riid, void** out_dev);
int TRT_GUEST_ABI trt_D3D12GetDebugInterface(const void* riid, void** out_dbg);
int TRT_GUEST_ABI trt_D3D12SerializeRootSignature(const void* desc, u32 version,
                                                  void** out_blob, void** out_err);
int TRT_GUEST_ABI trt_D3D12SerializeVersionedRootSignature(const void* desc,
                                                           void** out_blob,
                                                           void** out_err);
int TRT_GUEST_ABI trt_D3D12CreateRootSignatureDeserializer(const void* src, u64 size,
                                                           const void* riid,
                                                           void** out_des);
int TRT_GUEST_ABI trt_D3D12CreateVersionedRootSignatureDeserializer(const void* src,
                                                                    u64 size,
                                                                    const void* riid,
                                                                    void** out_des);
int TRT_GUEST_ABI trt_D3D12GetInterface(const void* rclsid, const void* riid,
                                        void** out_iface);

// TRIANGLE GATE: host-side assert that a guest-created queue actually
// recorded the guest's ExecuteCommandLists submission (see bridge_d3d12.cpp).
// Returns the recorded-list count, or -1 if the pointer is not a queue.
int trt_d3d12_queue_recorded_count(void* queue);

// Submission replay: a recorded list is snapshotted into a D3D11-equivalent
// draw descriptor when ExecuteCommandLists lands. These accessors let the
// triangle gate assert that the submission carries the guest's real draw
// parameters (not just a list pointer). GPU execution still needs hardware.
int trt_d3d12_submission_count(void* queue);
int trt_d3d12_submission_draws(void* queue, int index);
unsigned trt_d3d12_submission_vertices(void* queue, int index, int draw);
unsigned trt_d3d12_submission_instances(void* queue, int index, int draw);
unsigned trt_d3d12_submission_indexed(void* queue, int index, int draw);
int trt_d3d12_submission_base_vertex(void* queue, int index, int draw);

// Descriptor-wave test accessors (host-side introspection; see
// bridge_d3d12.cpp). Record kind: 0=CBV 1=SRV 2=UAV 3=RTV 4=DSV 5=SAMPLER
// 0xffffffff=empty; -1 = bad pointer or out-of-range index.
unsigned trt_d3d12_heap_record_count(void* heap);
int trt_d3d12_heap_record_kind(void* heap, unsigned idx);
unsigned trt_d3d12_cmdlist_bound_heap_count(void* cmdlist);
unsigned trt_d3d12_cmdlist_root_table_count(void* cmdlist);
// Root-table binding introspection: the live descriptor heap (null when the
// GPU handle did not resolve) and the kind written in its first slot
// (0=CBV 1=SRV 2=UAV 3=RTV 4=DSV 5=SAMPLER 0xffffffff=empty; -1 = bad args).
void* trt_d3d12_cmdlist_root_table_heap(void* cmdlist, unsigned idx);
int trt_d3d12_cmdlist_root_table_kind(void* cmdlist, unsigned idx);
int trt_d3d12_cmdlist_closed(void* cmdlist);
unsigned trt_d3d12_cmdlist_root_cbv_count(void* cmdlist);
unsigned trt_d3d12_cmdlist_copy_count(void* cmdlist);
unsigned trt_d3d12_cmdlist_topology(void* cmdlist);
void* trt_d3d12_cmdlist_pso(void* cmdlist);
void* trt_d3d12_cmdlist_gfx_rootsig(void* cmdlist);
void* trt_d3d12_cmdlist_comp_rootsig(void* cmdlist);
unsigned trt_d3d12_cmdlist_rtv_count(void* cmdlist);
unsigned trt_d3d12_cmdlist_vb_binds(void* cmdlist);
unsigned trt_d3d12_cmdlist_viewport_count(void* cmdlist);
unsigned trt_d3d12_cmdlist_scissor_count(void* cmdlist);
unsigned trt_d3d12_cmdlist_draws(void* cmdlist);
unsigned trt_d3d12_cmdlist_queries(void* cmdlist);
unsigned trt_d3d12_cmdlist_bundles(void* cmdlist);
unsigned trt_d3d12_cmdlist_barriers(void* cmdlist);
unsigned trt_d3d12_cmdlist_render_passes(void* cmdlist);
int trt_d3d12_cmdlist_depth_bounds(void* cmdlist, float* out_min, float* out_max);
int trt_d3d12_cmdlist_stencil_refs(void* cmdlist, unsigned* out_front, unsigned* out_back);
int trt_d3d12_resource_map_count(void* resource, unsigned subresource);
unsigned trt_d3d12_resource_state(void* resource);
// Per-subresource state (0xffffffff = all/unknown when unsupported).
unsigned trt_d3d12_resource_state_subresource(void* resource, unsigned subresource);
unsigned trt_d3d12_alloc_reset_count(void* alloc);

// Root-signature layout recovered from the blob CreateRootSignature accepted.
// Non-zero only for a blob this bridge serialized (a hand-authored or
// real-Windows blob binds but is not introspectable; -1 = bad pointer).
unsigned trt_d3d12_rootsig_param_count(void* rootsig);
unsigned trt_d3d12_rootsig_static_sampler_count(void* rootsig);
int trt_d3d12_rootsig_flags(void* rootsig);

#ifdef __cplusplus
}
#endif

#endif // TIRAMISU_BRIDGE_D3D12_H
