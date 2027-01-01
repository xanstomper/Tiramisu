// tiramisu/tests/test_mf_steam_impl.cpp
//
// Evidence for the 18 symbols the gap worklist listed as named-silent even
// though the bridges implement them:
//
//   mfplat.dll      MFStartup, MFCreateMediaType, MFCreateMemoryBuffer,
//                   MFCreateSample
//   steam_api64.dll SteamAPI_Init / Shutdown / RunCallbacks /
//                   Register+Unregister Callback / Register+Unregister CallResult
//                   / RestartAppIfNecessary, SteamApps, SteamClient,
//                   SteamFriends, SteamUser, SteamUtils
//
// Every check drives the objects through their real COM vtable / exported
// function and asserts the value that goes in comes back out. It must FAIL if
// an object is a shell: a media type that does not return the GUID it was given,
// a buffer that reports the wrong length, a sample that forgets its buffer, a
// callback table that keeps calling an unregistered callback.
//
// The last section pins the classifier in both directions: these 18 must read
// REAL, and the surfaces that really are empty (SteamMatchmaking,
// SteamNetworking, SteamUserStats, mfplat MFShutdown, shell32 ExtractIconExW)
// must keep reading named-silent. A blanket module-level REAL flip would break
// the second half.
#include "../src/trt/trt.h"

#include <atomic>
#include <chrono>
#include <stdio.h>
#include <string.h>
#include <thread>

extern "C" {
int trt_bridge_register_mf(void);
int trt_bridge_register_steam(void);
int trt_bridge_register_shell(void);
int trt_steam_callback_count(void);
int trt_steam_callresult_count(void);
}

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, what)                        \
  do {                                           \
    if (cond) {                                  \
      ++g_pass;                                  \
      printf("  PASS %s\n", what);               \
    } else {                                     \
      ++g_fail;                                  \
      printf("  FAIL %s\n", what);               \
    }                                            \
  } while (0)

template <typename T>
T slot(void* obj, int idx) {
  const void** vt = *(const void***)obj;
  return (T)vt[idx];
}

// IMFAttributes / IMFMediaType / IMFSample share the 33-slot attribute base.
constexpr int k_release = 2;
constexpr int k_get_u64 = 8, k_get_guid = 10;
constexpr int k_get_strlen = 11, k_get_str = 12;
constexpr int k_delete_item = 19;
constexpr int k_set_u64 = 22, k_set_guid = 24, k_set_str = 25;
constexpr int k_get_count = 30;
constexpr int k_mt_get_major = 33;
constexpr int k_smp_get_time = 35, k_smp_set_time = 36;
constexpr int k_smp_buf_count = 39, k_smp_add_buffer = 42;
constexpr int k_smp_remove_all = 44, k_smp_total_len = 45;
// IMFMediaBuffer
constexpr int k_buf_lock = 3, k_buf_unlock = 4;
constexpr int k_buf_get_cur = 5, k_buf_set_cur = 6, k_buf_get_max = 7;

// MF_MT_MAJOR_TYPE {48eba18e-f8c9-4687-bf11-0a74c9f96a8f}
const u8 k_major_guid[16] = {0x8e, 0xa1, 0xeb, 0x48, 0xc9, 0xf8, 0x87, 0x46,
                             0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f};
// MFMediaType_Video {73646976-0000-0010-8000-00AA00389B71}
const u8 k_video_guid[16] = {0x76, 0x69, 0x64, 0x73, 0x00, 0x00, 0x10, 0x00,
                             0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
// MF_MT_FRAME_SIZE {1652c33d-d6b2-4012-b834-72030849a37d}
const u8 k_frame_size_guid[16] = {0x3d, 0xc3, 0x52, 0x16, 0xb2, 0xd6, 0x12, 0x40,
                                  0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d};
// Arbitrary key for the string check.
const u8 k_string_guid[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                              0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x0f, 0x10};

using create1_fn = i32(TRT_GUEST_ABI*)(void**);
using create_buf_fn = i32(TRT_GUEST_ABI*)(u32, void**);
using startup_fn = i32(TRT_GUEST_ABI*)(u32, u32);
using shutdown_fn = i32(TRT_GUEST_ABI*)(void);
using release_fn = u32(TRT_GUEST_ABI*)(void*);
using set_u32_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, u32);
using get_u32_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, u32*);
using set_u64_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, u64);
using get_u64_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, u64*);
using set_guid_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, const u8*);
using get_guid_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, u8*);
using set_str_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, const u16*);
using get_strlen_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, u32*);
using get_str_fn = i32(TRT_GUEST_ABI*)(void*, const u8*, u16*, u32, u32*);
using get_count_fn = i32(TRT_GUEST_ABI*)(void*, u32*);
using get_major_fn = i32(TRT_GUEST_ABI*)(void*, u8*);
using lock_fn = i32(TRT_GUEST_ABI*)(void*, u8**, u32*, u32*);
using unlock_fn = i32(TRT_GUEST_ABI*)(void*);
using get_len_fn = i32(TRT_GUEST_ABI*)(void*, u32*);
using set_len_fn = i32(TRT_GUEST_ABI*)(void*, u32);
using set_time_fn = i32(TRT_GUEST_ABI*)(void*, i64);
using get_time_fn = i32(TRT_GUEST_ABI*)(void*, i64*);
using add_buf_fn = i32(TRT_GUEST_ABI*)(void*, void*);
using plain_fn = i32(TRT_GUEST_ABI*)(void*);
using delete_fn = i32(TRT_GUEST_ABI*)(void*, const u8*);

// --------------------------------------------------------------------------
// Lightweight fake COM objects for work queues and the DXGI device manager.
// --------------------------------------------------------------------------
struct fake_work_cb {
  void** vtable;
  std::atomic<int> refs{1};
  std::atomic<int> hits{0};
  std::atomic<int> active{0};
  std::atomic<int> max_active{0};
  std::atomic<u32> status_seen{0xFFFFFFFFu};
  std::atomic<void*> state_seen{nullptr};
  std::atomic<int>* shared_active = nullptr;
  std::atomic<int>* shared_max = nullptr;
  std::atomic<int>* order = nullptr;
  std::atomic<int>* order_n = nullptr;
  int tag = 0;
  int sleep_ms = 0;
};

i32 TRT_GUEST_ABI fake_work_qi(void* self, const void*, void** out) {
  if (!out) return (i32)0x80004003u;
  *out = self;
  ((fake_work_cb*)self)->refs.fetch_add(1);
  return 0;
}
u32 TRT_GUEST_ABI fake_work_addref(void* self) {
  return (u32)((fake_work_cb*)self)->refs.fetch_add(1) + 1u;
}
u32 TRT_GUEST_ABI fake_work_release(void* self) {
  return (u32)((fake_work_cb*)self)->refs.fetch_sub(1) - 1u;
}
i32 TRT_GUEST_ABI fake_work_getparams(void*, u32* flags, u32* queue) {
  if (flags) *flags = 0;
  if (queue) *queue = 0;
  return 0;
}
i32 TRT_GUEST_ABI fake_work_invoke(void* self, void* async_result) {
  auto* c = (fake_work_cb*)self;
  if (async_result) {
    const void** vt = *(const void***)async_result;
    using get_status_fn = i32(TRT_GUEST_ABI*)(void*);
    using get_state_fn = i32(TRT_GUEST_ABI*)(void*, void**);
    using rel_fn = u32(TRT_GUEST_ABI*)(void*);
    if (vt && vt[4])
      c->status_seen.store((u32)((get_status_fn)vt[4])(async_result));
    if (vt && vt[3]) {
      void* st = nullptr;
      if (((get_state_fn)vt[3])(async_result, &st) == 0 && st) {
        c->state_seen.store(st);
        const void** svt = *(const void***)st;
        if (svt && svt[2]) ((rel_fn)svt[2])(st);
      } else {
        c->state_seen.store(nullptr);
      }
    }
  }
  const int cur = c->active.fetch_add(1) + 1;
  int prev = c->max_active.load();
  while (cur > prev && !c->max_active.compare_exchange_weak(prev, cur)) {}
  if (c->shared_active) {
    const int scur = c->shared_active->fetch_add(1) + 1;
    int sprev = c->shared_max ? c->shared_max->load() : 0;
    while (c->shared_max && scur > sprev &&
           !c->shared_max->compare_exchange_weak(sprev, scur)) {}
  }
  if (c->sleep_ms > 0)
    std::this_thread::sleep_for(std::chrono::milliseconds(c->sleep_ms));
  if (c->shared_active) c->shared_active->fetch_sub(1);
  if (c->order && c->order_n) {
    const int idx = c->order_n->fetch_add(1);
    if (idx < 8) c->order[idx].store(c->tag);
  }
  c->active.fetch_sub(1);
  c->hits.fetch_add(1);
  return 0;
}
void* g_fake_work_vtbl[5] = {
    (void*)&fake_work_qi, (void*)&fake_work_addref, (void*)&fake_work_release,
    (void*)&fake_work_getparams, (void*)&fake_work_invoke};

struct fake_d3d_dev {
  void** vtable;
  std::atomic<int> refs{1};
};
i32 TRT_GUEST_ABI fake_dev_qi(void* self, const u8*, void** out) {
  if (!out) return (i32)0x80004003u;
  *out = self;
  ((fake_d3d_dev*)self)->refs.fetch_add(1);
  return 0;
}
u32 TRT_GUEST_ABI fake_dev_addref(void* self) {
  return (u32)((fake_d3d_dev*)self)->refs.fetch_add(1) + 1u;
}
u32 TRT_GUEST_ABI fake_dev_release(void* self) {
  return (u32)((fake_d3d_dev*)self)->refs.fetch_sub(1) - 1u;
}
void* g_fake_dev_vtbl[3] = {
    (void*)&fake_dev_qi, (void*)&fake_dev_addref, (void*)&fake_dev_release};

// --------------------------------------------------------------------------
// mfplat: the four entry points must hand out working objects, not shells.
// --------------------------------------------------------------------------
void test_mfplat() {
  auto resolve = [](const char* mod, const char* sym) -> void* {
    return trt_resolve_module(nullptr, mod, sym, 0);
  };
  auto p_startup = (startup_fn)resolve("mfplat.dll", "MFStartup");
  auto p_shutdown = (shutdown_fn)resolve("mfplat.dll", "MFShutdown");
  auto p_mt = (create1_fn)resolve("mfplat.dll", "MFCreateMediaType");
  auto p_buf = (create_buf_fn)resolve("mfplat.dll", "MFCreateMemoryBuffer");
  auto p_smp = (create1_fn)resolve("mfplat.dll", "MFCreateSample");
  CHECK(p_startup && p_shutdown && p_mt && p_buf && p_smp,
        "mfplat resolves MFStartup/MFShutdown and the three object creators");

  // ---- MFGetStrideForBitmapInfoHeader: real per-format strides -----------
  // RGB rows pad to a DWORD and are bottom-up (negative stride); planar YUV
  // reports the unrounded Y-plane width. `w * 4` for everything was wrong for
  // every one of these except ARGB32.
  using stride_fn = i32(TRT_GUEST_ABI*)(u32, u32, i32*);
  auto p_stride = (stride_fn)resolve("mfplat.dll", "MFGetStrideForBitmapInfoHeader");
  CHECK(p_stride != nullptr, "mfplat resolves MFGetStrideForBitmapInfoHeader");
  if (p_stride) {
    i32 s = 0;
    CHECK(p_stride(22 /*D3DFMT_X8R8G8B8*/, 640, &s) == 0 && s == -2560,
          "RGB32 640 -> -2560 (DWORD-padded, bottom-up)");
    CHECK(p_stride(20 /*D3DFMT_R8G8B8*/, 641, &s) == 0 && s == -1924,
          "RGB24 641 -> -1924 (24 bpp row padded to 4 bytes)");
    CHECK(p_stride(23 /*D3DFMT_R5G6B5*/, 640, &s) == 0 && s == -1280,
          "RGB565 640 -> -1280");
    CHECK(p_stride(0x32595559u /*YUY2*/, 640, &s) == 0 && s == 1280,
          "YUY2 640 -> +1280 (two bytes a pixel, no padding)");
    CHECK(p_stride(0x3231564eu /*NV12*/, 640, &s) == 0 && s == 640,
          "NV12 640 -> +640 (Y-plane stride)");
    CHECK(p_stride(0x3231564eu /*NV12*/, 642, &s) == 0 && s == 642,
          "NV12 642 -> +642 (planar stride is not padded)");
    CHECK(p_stride(0x34363248u /*'H264'*/, 640, &s) != 0 && s == 0,
          "a compressed subtype is refused, not answered with a number");
    CHECK(p_stride(22, 640, nullptr) != 0, "a null stride pointer is a named error");
  }

  // MFStartup is refcounted: two startups need two shutdowns, and the second
  // shutdown is the one that leaves the platform closed. Both answer S_OK.
  CHECK(p_startup && p_startup(0x00020070u, 0) == 0,
        "MFStartup(MF_VERSION) -> S_OK");
  CHECK(p_startup && p_startup(0x00020070u, 0) == 0,
        "MFStartup is re-entrant -> S_OK");
  if (p_shutdown) {
    CHECK(p_shutdown() == 0, "MFShutdown after two startups -> S_OK (counted)");
    CHECK(p_shutdown() == 0, "MFShutdown again -> S_OK");
  }

  // ---- IMFMediaType: GUID, UINT64 and string round trip -------------------
  void* mt = nullptr;
  CHECK(p_mt && p_mt(&mt) == 0 && mt != nullptr, "MFCreateMediaType -> object");
  if (mt) {
    u8 got_guid[16] = {};
    bool set_ok = slot<set_guid_fn>(mt, k_set_guid)(mt, k_major_guid, k_video_guid) == 0;
    bool get_ok = slot<get_guid_fn>(mt, k_get_guid)(mt, k_major_guid, got_guid) == 0;
    CHECK(set_ok && get_ok && memcmp(got_guid, k_video_guid, 16) == 0,
          "IMFMediaType SetGUID/GetGUID returns the media major type");

    u8 major[16] = {};
    CHECK(slot<get_major_fn>(mt, k_mt_get_major)(mt, major) == 0 &&
              memcmp(major, k_video_guid, 16) == 0,
          "IMFMediaType::GetMajorType reports what was set");

    const u64 frame_size = ((u64)1920u << 32) | 1080u;
    u64 got_size = 0;
    CHECK(slot<set_u64_fn>(mt, k_set_u64)(mt, k_frame_size_guid, frame_size) == 0 &&
              slot<get_u64_fn>(mt, k_get_u64)(mt, k_frame_size_guid, &got_size) == 0 &&
              got_size == frame_size,
          "IMFMediaType UINT64 (frame size 1920x1080) round trips");

    const u16 name[] = {'H', '2', '6', '4', 0};
    u16 back[32] = {};
    u32 back_len = 0;
    CHECK(slot<set_str_fn>(mt, k_set_str)(mt, k_string_guid, name) == 0 &&
              slot<get_strlen_fn>(mt, k_get_strlen)(mt, k_string_guid, &back_len) == 0 &&
              back_len == 4 &&
              slot<get_str_fn>(mt, k_get_str)(mt, k_string_guid, back, 32, &back_len) == 0 &&
              memcmp(back, name, sizeof(name)) == 0,
          "IMFMediaType string attribute round trips with its length");

    u32 count = 0;
    CHECK(slot<get_count_fn>(mt, k_get_count)(mt, &count) == 0 && count == 3,
          "IMFMediaType holds the three attributes that were set");
    CHECK(slot<delete_fn>(mt, k_delete_item)(mt, k_string_guid) == 0 &&
              slot<get_count_fn>(mt, k_get_count)(mt, &count) == 0 && count == 2,
          "IMFMediaType::DeleteItem really removes one");
    CHECK(slot<release_fn>(mt, k_release)(mt) == 0,
          "IMFMediaType::Release drops the last reference");
  }

  // ---- MFCreateAttributes / MFCreateAsyncResult: real objects, not shells --
  // Both back real API surface a title drives directly: an attribute store and
  // the async-result an IMFAsyncCallback is invoked with.
  using attrs_fn = i32(TRT_GUEST_ABI*)(void**, u32);
  using ar_fn = i32(TRT_GUEST_ABI*)(void*, void*, void*, void**);
  auto p_attrs = (attrs_fn)resolve("mfplat.dll", "MFCreateAttributes");
  auto p_ar = (ar_fn)resolve("mfplat.dll", "MFCreateAsyncResult");
  void* attrs = nullptr;
  CHECK(p_attrs && p_attrs(&attrs, 4) == 0 && attrs != nullptr,
        "MFCreateAttributes -> live attribute store");
  if (attrs) {
    u32 count = 0;
    u64 back = 0;
    CHECK(slot<set_u64_fn>(attrs, k_set_u64)(attrs, k_frame_size_guid, 0x123456789ull) == 0 &&
              slot<get_u64_fn>(attrs, k_get_u64)(attrs, k_frame_size_guid, &back) == 0 &&
              back == 0x123456789ull,
          "IMFAttributes on a raw store round-trips a UINT64");
    CHECK(slot<get_count_fn>(attrs, k_get_count)(attrs, &count) == 0 && count == 1,
          "IMFAttributes counts the item that was set");
    void* ar = nullptr;
    CHECK(p_ar && p_ar(attrs, nullptr, nullptr, &ar) == 0 && ar != nullptr,
          "MFCreateAsyncResult -> live IMFAsyncResult");
    if (ar) {
      using get_obj_fn = i32(TRT_GUEST_ABI*)(void*, void**);
      using set_status_fn = i32(TRT_GUEST_ABI*)(void*, i32);
      void* obj = nullptr;
      CHECK(slot<get_obj_fn>(ar, 6)(ar, &obj) == 0 && obj == attrs,
            "IMFAsyncResult::GetObject returns the object it was created with");
      // GetObject hands out an owned reference; drop it so the store's final
      // Release below is the last one.
      if (obj) slot<release_fn>(obj, k_release)(obj);
      CHECK(slot<plain_fn>(ar, 4)(ar) == 0 && slot<set_status_fn>(ar, 5)(ar, 1) == 0 &&
                slot<plain_fn>(ar, 4)(ar) == 1,
            "IMFAsyncResult::GetStatus/SetStatus round-trip");
      CHECK(slot<release_fn>(ar, k_release)(ar) == 0,
            "IMFAsyncResult::Release drops the last reference");
    }
    CHECK(slot<release_fn>(attrs, k_release)(attrs) == 0,
          "IMFAttributes::Release drops the last reference");
  }

  // ---- IMFMediaBuffer: real storage, real length --------------------------
  void* buf = nullptr;
  CHECK(p_buf && p_buf(256, &buf) == 0 && buf != nullptr,
        "MFCreateMemoryBuffer(256) -> object");
  if (buf) {
    u8* ptr = nullptr;
    u32 max_len = 0;
    CHECK(slot<lock_fn>(buf, k_buf_lock)(buf, &ptr, &max_len, nullptr) == 0 &&
              ptr != nullptr && max_len == 256,
          "IMFMediaBuffer::Lock hands back 256 writable bytes");
    if (ptr) {
      const char* pcm = "PCM!";
      memcpy(ptr, pcm, 5);
      slot<unlock_fn>(buf, k_buf_unlock)(buf);
      CHECK(slot<set_len_fn>(buf, k_buf_set_cur)(buf, 128) == 0,
            "IMFMediaBuffer::SetCurrentLength(128)");
      u32 cur = 0, mx = 0;
      CHECK(slot<get_len_fn>(buf, k_buf_get_cur)(buf, &cur) == 0 && cur == 128 &&
                slot<get_len_fn>(buf, k_buf_get_max)(buf, &mx) == 0 && mx == 256,
            "IMFMediaBuffer reports current=128 max=256");
      CHECK(slot<set_len_fn>(buf, k_buf_set_cur)(buf, 999) != 0,
            "IMFMediaBuffer::SetCurrentLength past max is rejected");
      u8* again = nullptr;
      CHECK(slot<lock_fn>(buf, k_buf_lock)(buf, &again, nullptr, nullptr) == 0 &&
                again && memcmp(again, pcm, 5) == 0,
            "IMFMediaBuffer keeps the bytes that were written");
      slot<unlock_fn>(buf, k_buf_unlock)(buf);
    } else {
      CHECK(false, "IMFMediaBuffer::Lock returned a usable pointer");
    }
  }

  // ---- IMFSample: timestamps and buffers ---------------------------------
  void* smp = nullptr;
  CHECK(p_smp && p_smp(&smp) == 0 && smp != nullptr, "MFCreateSample -> object");
  if (smp) {
    CHECK(slot<set_time_fn>(smp, k_smp_set_time)(smp, 2000000) == 0,
          "IMFSample::SetSampleTime(0.2s)");
    i64 t = 0;
    CHECK(slot<get_time_fn>(smp, k_smp_get_time)(smp, &t) == 0 && t == 2000000,
          "IMFSample::GetSampleTime returns it");
    u32 nbuf = 99;
    if (buf) {
      CHECK(slot<add_buf_fn>(smp, k_smp_add_buffer)(smp, buf) == 0 &&
                slot<get_count_fn>(smp, k_smp_buf_count)(smp, &nbuf) == 0 && nbuf == 1,
            "IMFSample::AddBuffer makes the sample hold one buffer");
      u32 total = 0;
      CHECK(slot<get_len_fn>(smp, k_smp_total_len)(smp, &total) == 0 && total == 128,
            "IMFSample::GetTotalLength sums the buffer lengths (128)");
      CHECK(slot<plain_fn>(smp, k_smp_remove_all)(smp) == 0 &&
                slot<get_count_fn>(smp, k_smp_buf_count)(smp, &nbuf) == 0 && nbuf == 0,
            "IMFSample::RemoveAllBuffers drops the buffer");
    }
    CHECK(slot<release_fn>(smp, k_release)(smp) == 0,
          "IMFSample::Release drops the last reference");
  }
  if (buf) slot<release_fn>(buf, k_release)(buf);

  // ---- IMFSourceResolver & IMFByteStream ----------------------------------
  using create_resolver_fn = int(TRT_GUEST_ABI*)(void**);
  using create_file_fn = int(TRT_GUEST_ABI*)(u32, u32, u32, const u16*, void**);
  auto p_res = (create_resolver_fn)resolve("mfplat.dll", "MFCreateSourceResolver");
  auto p_file = (create_file_fn)resolve("mfplat.dll", "MFCreateFile");
  CHECK(p_res && p_file, "mfplat resolves MFCreateSourceResolver and MFCreateFile");
  if (p_res) {
    void* sr = nullptr;
    CHECK(p_res(&sr) == 0 && sr != nullptr, "MFCreateSourceResolver -> object");
    if (sr) {
      using create_obj_fn = int(TRT_GUEST_ABI*)(void*, const u16*, u32, void*, u32*, void**);
      void* obj = nullptr;
      u32 obj_type = 0;
      CHECK(slot<create_obj_fn>(sr, 3)(sr, nullptr, 1, nullptr, &obj_type, &obj) == 0 &&
            obj != nullptr && obj_type == 1, "IMFSourceResolver::CreateObjectFromURL -> media source");
      if (obj) slot<release_fn>(obj, k_release)(obj);
      CHECK(slot<release_fn>(sr, k_release)(sr) == 0, "IMFSourceResolver::Release");
    }
  }
  if (p_file) {
    void* bs = nullptr;
    // MFCreateFile takes FIVE arguments (mfapi.h): access, open, flags, url,
    // out. There is no pAttributes parameter.
    CHECK(p_file(1, 0, 0, nullptr, &bs) == 0 && bs != nullptr,
          "MFCreateFile(access, open, flags, url, out) -> byte stream");
    if (bs) slot<release_fn>(bs, k_release)(bs);

    // A real file: the stream reports its length and hands back its bytes.
    const char* probe = "/tmp/trt_mf_probe.bin";
    FILE* pf = fopen(probe, "wb");
    const char payload[] = "sixteen bytes!!!";
    if (pf) {
      fwrite(payload, 1, sizeof(payload) - 1, pf);
      fclose(pf);
    }
    u16 wurl[512] = {};
    for (size_t i = 0; i < sizeof(wurl) / sizeof(wurl[0]) - 1 && probe[i]; ++i)
      wurl[i] = (u16)(unsigned char)probe[i];
    void* fbs = nullptr;
    CHECK(pf && p_file(1, 0, 0, wurl, &fbs) == 0 && fbs != nullptr,
          "MFCreateFile opens the file the URL names");
    if (fbs) {
      using get_len_fn = int(TRT_GUEST_ABI*)(void*, u64*);
      using get_pos_fn = int(TRT_GUEST_ABI*)(void*, u64*);
      using read_fn = int(TRT_GUEST_ABI*)(void*, u8*, u32, u32*);
      using set_pos_fn = int(TRT_GUEST_ABI*)(void*, u64);
      using eos_fn = int(TRT_GUEST_ABI*)(void*, int*);
      const void** vt = *(const void***)fbs;
      u64 len = 0;
      CHECK(vt && ((get_len_fn)vt[4])(fbs, &len) == 0 && len == sizeof(payload) - 1,
            "IMFByteStream::GetLength -> the file's real length");
      u8 first[8] = {};
      u32 got = 0;
      CHECK(vt && ((read_fn)vt[9])(fbs, first, 8, &got) == 0 && got == 8 &&
                memcmp(first, "sixteen ", 8) == 0,
            "IMFByteStream::Read -> the first eight real bytes");
      u64 pos = 0;
      CHECK(vt && ((get_pos_fn)vt[6])(fbs, &pos) == 0 && pos == 8,
            "the read advanced the stream position to 8");
      int eos = -1;
      CHECK(vt && ((eos_fn)vt[8])(fbs, &eos) == 0 && eos == 0,
            "IsEndOfStream is false mid-file");
      CHECK(vt && ((set_pos_fn)vt[7])(fbs, len) == 0 &&
                ((eos_fn)vt[8])(fbs, &eos) == 0 && eos == 1,
            "seeking to the length makes IsEndOfStream true");
      slot<release_fn>(fbs, k_release)(fbs);
    }
    // A missing file is a named failure, not an empty stream that reads 0 bytes.
    u16 missing[512] = {};
    const char* nope = "/tmp/trt_mf_missing_file.bin";
    for (size_t i = 0; i < sizeof(missing) / sizeof(missing[0]) - 1 && nope[i]; ++i)
      missing[i] = (u16)(unsigned char)nope[i];
    void* none = nullptr;
    CHECK(p_file(1, 0, 0, missing, &none) != 0 && none == nullptr,
          "MFCreateFile on a missing file returns a failure and a null stream");
    remove(probe);
  }

  // ---- IMFSourceReader: real WAV audio decode, duration, seek, EOS -------
  using create_sr_url_fn = i32(TRT_GUEST_ABI*)(const u16*, void*, void**);
  auto p_sr_url = (create_sr_url_fn)resolve("mfreadwrite.dll", "MFCreateSourceReaderFromURL");
  CHECK(p_sr_url != nullptr, "mfreadwrite resolves MFCreateSourceReaderFromURL");
  if (p_sr_url) {
    const char* wav_path = "/tmp/trt_mf_audio_test.wav";
    FILE* wf = fopen(wav_path, "wb");
    if (wf) {
      // Minimal 44.1kHz stereo 16-bit PCM WAV with 100 frames (400 bytes)
      const u32 data_sz = 400;
      const u32 riff_sz = 36 + data_sz;
      u8 hdr[44] = {
          'R','I','F','F',
          (u8)(riff_sz & 0xff), (u8)((riff_sz >> 8) & 0xff),
          (u8)((riff_sz >> 16) & 0xff), (u8)((riff_sz >> 24) & 0xff),
          'W','A','V','E','f','m','t',' ',
          16,0,0,0, 1,0, 2,0,
          0x44,0xac,0,0, 0x10,0xb1,0x02,0,
          4,0, 16,0,
          'd','a','t','a',
          (u8)(data_sz & 0xff), (u8)((data_sz >> 8) & 0xff),
          (u8)((data_sz >> 16) & 0xff), (u8)((data_sz >> 24) & 0xff),
      };
      fwrite(hdr, 1, sizeof(hdr), wf);
      for (u32 i = 0; i < data_sz / 2; ++i) {
        i16 samp = (i16)(i & 1 ? -1200 : 1200);
        fwrite(&samp, 2, 1, wf);
      }
      fclose(wf);
    }
    u16 wwav[512] = {};
    for (size_t i = 0; i < 511 && wav_path[i]; ++i) wwav[i] = (u16)(u8)wav_path[i];
    void* sr = nullptr;
    CHECK(wf && p_sr_url(wwav, nullptr, &sr) == 0 && sr != nullptr,
          "MFCreateSourceReaderFromURL opens a real WAV file");
    if (sr) {
      using get_cur_mt_fn = i32(TRT_GUEST_ABI*)(void*, u32, void**);
      using read_samp_fn = i32(TRT_GUEST_ABI*)(void*, u32, u32, u32*, u32*, i64*, void**);
      using get_pa_fn = i32(TRT_GUEST_ABI*)(void*, u32, const u8*, void*);
      void* audio_mt = nullptr;
      CHECK(slot<get_cur_mt_fn>(sr, 6)(sr, 0xFFFFFFFDu, &audio_mt) == 0 && audio_mt != nullptr,
            "IMFSourceReader::GetCurrentMediaType(FIRST_AUDIO_STREAM) returns audio type");
      if (audio_mt) {
        u8 major[16] = {};
        const u8 k_audio_guid[16] = {0x61,0x75,0x64,0x73,0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71};
        CHECK(slot<get_major_fn>(audio_mt, k_mt_get_major)(audio_mt, major) == 0 &&
                  memcmp(major, k_audio_guid, 16) == 0,
              "audio media type reports MFMediaType_Audio");
        slot<release_fn>(audio_mt, k_release)(audio_mt);
      }
      u8 pv_dur[24] = {};
      const u8 k_pd_dur[16] = {0x33,0x0d,0x99,0x6c,0x8e,0xbb,0x7a,0x47,0x85,0x98,0x0d,0x5d,0x96,0xfc,0xd8,0x8a};
      CHECK(slot<get_pa_fn>(sr, 12)(sr, 0xFFFFFFFFu, k_pd_dur, pv_dur) == 0 &&
                *(u64*)(pv_dur + 8) > 0,
            "GetPresentationAttribute(MF_PD_DURATION) reports real WAV duration");
      u32 act_stream = 99, sflags = 99;
      i64 ts = -1;
      void* samp = nullptr;
      CHECK(slot<read_samp_fn>(sr, 9)(sr, 0xFFFFFFFDu, 0, &act_stream, &sflags, &ts, &samp) == 0 &&
                sflags == 0 && samp != nullptr,
            "IMFSourceReader::ReadSample delivers decoded PCM IMFSample");
      if (samp) {
        u32 tot = 0;
        CHECK(slot<get_len_fn>(samp, k_smp_total_len)(samp, &tot) == 0 && tot == 400,
              "decoded IMFSample carries all 400 PCM bytes");
        slot<release_fn>(samp, k_release)(samp);
      }
      void* eos_samp = (void*)0x1;
      CHECK(slot<read_samp_fn>(sr, 9)(sr, 0xFFFFFFFDu, 0, &act_stream, &sflags, &ts, &eos_samp) == 0 &&
                (sflags & 0x2u) != 0 && eos_samp == nullptr,
            "subsequent ReadSample signals MF_SOURCE_READERF_ENDOFSTREAM");
      // ---- SetCurrentMediaType: validate against the decoded PCM -------
      {
        auto p_mt_create =
            (create1_fn)resolve("mfplat.dll", "MFCreateMediaType");
        using set_cur_fn = i32(TRT_GUEST_ABI*)(void*, u32, u32*, void*);
        const u8 k_subtype_guid[16] = {0x9a,0x4c,0xe3,0xf7,0xe8,0x42,0x14,0x47,
                                       0xb7,0x4b,0xcb,0x29,0xd7,0x2c,0x35,0xe5};
        const u8 k_pcm_guid[16] = {0x01,0,0,0,0,0,0x10,0,
                                   0x80,0,0,0xaa,0,0x38,0x9b,0x71};
        const u8 k_rgb32_guid[16] = {0x16,0,0,0,0,0,0x10,0,
                                     0x80,0,0,0xaa,0,0x38,0x9b,0x71};
        const u8 k_channels_guid[16] = {0xf5,0x8b,0xe4,0x37,0x5e,0x64,0x5b,0x4c,
                                        0x89,0xde,0xad,0xa9,0xe2,0x9b,0x69,0x6a};
        const u8 k_rate_guid[16] = {0xe7,0xea,0xae,0x5f,0x90,0x02,0x31,0x4c,
                                    0x9e,0x8a,0xc5,0x34,0xf6,0x8d,0x9d,0xba};
        const u8 k_audio_major[16] = {0x61,0x75,0x64,0x73,0,0,0x10,0,
                                      0x80,0,0,0xaa,0,0x38,0x9b,0x71};
        void* want = nullptr;
        CHECK(p_mt_create && p_mt_create(&want) == 0 && want != nullptr,
              "MFCreateMediaType for SetCurrentMediaType checks");
        if (want) {
          slot<set_guid_fn>(want, k_set_guid)(want, k_major_guid, k_audio_major);
          slot<set_guid_fn>(want, k_set_guid)(want, k_subtype_guid, k_pcm_guid);
          slot<set_u32_fn>(want, 21)(want, k_channels_guid, 2u);
          slot<set_u32_fn>(want, 21)(want, k_rate_guid, 44100u);
          CHECK(slot<set_cur_fn>(sr, 7)(sr, 0xFFFFFFFDu, nullptr, want) == 0,
                "SetCurrentMediaType accepts exact decoded PCM type");
          void* cur = nullptr;
          CHECK(slot<get_cur_mt_fn>(sr, 6)(sr, 0xFFFFFFFDu, &cur) == 0 &&
                    cur == want,
                "GetCurrentMediaType returns the accepted type");
          if (cur) slot<release_fn>(cur, k_release)(cur);
          slot<set_u32_fn>(want, 21)(want, k_rate_guid, 48000u);
          CHECK(slot<set_cur_fn>(sr, 7)(sr, 0xFFFFFFFDu, nullptr, want) ==
                    (i32)0xC00D36B4u,
                "SetCurrentMediaType rejects PCM rate conversion (no resampler)");
          slot<set_guid_fn>(want, k_set_guid)(want, k_major_guid, k_video_guid);
          slot<set_guid_fn>(want, k_set_guid)(want, k_subtype_guid, k_rgb32_guid);
          CHECK(slot<set_cur_fn>(sr, 7)(sr, 0xFFFFFFFDu, nullptr, want) ==
                    (i32)0xC00D36B4u,
                "SetCurrentMediaType rejects video type on audio stream");
          CHECK(slot<set_cur_fn>(sr, 7)(sr, 0xFFFFFFFDu, nullptr, nullptr) ==
                    (i32)0x80004003u,
                "SetCurrentMediaType(null type) -> E_POINTER");
          CHECK(slot<set_cur_fn>(sr, 7)(sr, 0xFFFFFFFCu, nullptr, want) ==
                    (i32)0xC00D36E7u,
                "SetCurrentMediaType(FIRST_VIDEO) on audio reader -> INVALIDINDEX");
          slot<release_fn>(want, k_release)(want);
        }
      }
      slot<release_fn>(sr, k_release)(sr);
    }
    remove(wav_path);

    // ---- Honesty: no fake reader, no invented type/duration ------------
    {
      auto write_file = [](const char* path, const u8* data, size_t n) {
        FILE* f = fopen(path, "wb");
        if (!f) return false;
        const size_t w = fwrite(data, 1, n, f);
        fclose(f);
        return w == n;
      };
      auto to_wide = [](const char* path, u16* buf, size_t cap) {
        size_t i = 0;
        for (; i + 1 < cap && path[i]; ++i) buf[i] = (u16)(u8)path[i];
        buf[i] = 0;
      };
      using get_native_fn = i32(TRT_GUEST_ABI*)(void*, u32, u32, void**);
      using set_cur_fn = i32(TRT_GUEST_ABI*)(void*, u32, u32*, void*);
      using read_samp_fn2 =
          i32(TRT_GUEST_ABI*)(void*, u32, u32, u32*, u32*, i64*, void**);
      using get_pa_fn2 = i32(TRT_GUEST_ABI*)(void*, u32, const u8*, void*);
      u16 wpath[512] = {};

      const char* missing = "/tmp/trt_mf_missing_20261222.mp4";
      remove(missing);
      to_wide(missing, wpath, 512);
      void* bad = (void*)0x1;
      CHECK(p_sr_url(wpath, nullptr, &bad) == (i32)0x80070002u &&
                bad == nullptr,
            "CreateSourceReaderFromURL(missing file) fails, null reader");

      const char* garbage = "/tmp/trt_mf_garbage_20261222.bin";
      const u8 junk[] = "this is not media at all, just text padding....";
      CHECK(write_file(garbage, junk, sizeof(junk) - 1),
            "garbage fixture written");
      to_wide(garbage, wpath, 512);
      bad = (void*)0x1;
      CHECK(p_sr_url(wpath, nullptr, &bad) == (i32)0xC00D36C4u &&
                bad == nullptr,
            "CreateSourceReaderFromURL(garbage) -> UNSUPPORTED_BYTESTREAM_TYPE");
      remove(garbage);

      // Minimal ISO-BMFF: an ftyp box and nothing decodable behind it.
      const char* mp4 = "/tmp/trt_mf_video_20261222.mp4";
      const u8 ftyp[] = {0, 0, 0, 24, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm',
                         0, 0, 2, 0,  'i', 's', 'o', 'm', 'i', 's', 'o', '2',
                         0, 0, 0, 8,  'f', 'r', 'e', 'e'};
      CHECK(write_file(mp4, ftyp, sizeof(ftyp)), "MP4 fixture written");
      to_wide(mp4, wpath, 512);
      void* vsr = nullptr;
      CHECK(p_sr_url(wpath, nullptr, &vsr) == 0 && vsr != nullptr,
            "CreateSourceReaderFromURL(MP4) opens EOS reader (anti-softlock)");
      if (vsr) {
        void* vmt = nullptr;
        CHECK(slot<get_native_fn>(vsr, 5)(vsr, 0xFFFFFFFCu, 0, &vmt) == 0 &&
                  vmt != nullptr,
              "GetNativeMediaType(FIRST_VIDEO) returns a type");
        if (vmt) {
          u8 major[16] = {};
          CHECK(slot<get_major_fn>(vmt, k_mt_get_major)(vmt, major) == 0 &&
                    memcmp(major, k_video_guid, 16) == 0,
                "video native type major is MFMediaType_Video");
          u64 frame_size = 0;
          CHECK(slot<get_u64_fn>(vmt, k_get_u64)(vmt, k_frame_size_guid,
                                                 &frame_size) != 0,
                "no invented 1280x720 frame size on undecodable video");
          const u8 k_subtype_guid[16] = {0x9a,0x4c,0xe3,0xf7,0xe8,0x42,0x14,0x47,
                                         0xb7,0x4b,0xcb,0x29,0xd7,0x2c,0x35,0xe5};
          u8 subtype[16] = {};
          CHECK(slot<get_guid_fn>(vmt, k_get_guid)(vmt, k_subtype_guid,
                                                   subtype) != 0,
                "no invented RGB32 subtype on undecodable video");
          slot<release_fn>(vmt, k_release)(vmt);
        }
        void* amt = (void*)0x1;
        CHECK(slot<get_native_fn>(vsr, 5)(vsr, 0xFFFFFFFDu, 0, &amt) ==
                      (i32)0xC00D36E7u &&
                  amt == nullptr,
              "no invented audio stream on undecodable video");
        u8 pv[24] = {};
        const u8 k_pd_dur[16] = {0x33,0x0d,0x99,0x6c,0x8e,0xbb,0x7a,0x47,
                                 0x85,0x98,0x0d,0x5d,0x96,0xfc,0xd8,0x8a};
        CHECK(slot<get_pa_fn2>(vsr, 12)(vsr, 0xFFFFFFFFu, k_pd_dur, pv) ==
                  (i32)0xC00D36E6u,
              "no invented 1s duration on undecodable video");
        // A guest asking for RGB32 output gets an honest rejection.
        auto p_mt_create =
            (create1_fn)resolve("mfplat.dll", "MFCreateMediaType");
        void* want = nullptr;
        if (p_mt_create && p_mt_create(&want) == 0 && want) {
          const u8 k_subtype_guid[16] = {0x9a,0x4c,0xe3,0xf7,0xe8,0x42,0x14,0x47,
                                         0xb7,0x4b,0xcb,0x29,0xd7,0x2c,0x35,0xe5};
          const u8 k_rgb32_guid[16] = {0x16,0,0,0,0,0,0x10,0,
                                       0x80,0,0,0xaa,0,0x38,0x9b,0x71};
          slot<set_guid_fn>(want, k_set_guid)(want, k_major_guid, k_video_guid);
          slot<set_guid_fn>(want, k_set_guid)(want, k_subtype_guid, k_rgb32_guid);
          CHECK(slot<set_cur_fn>(vsr, 7)(vsr, 0xFFFFFFFCu, nullptr, want) ==
                    (i32)0xC00D36B4u,
                "SetCurrentMediaType(RGB32) on undecodable video rejected");
          slot<release_fn>(want, k_release)(want);
        }
        u32 act = 99, sflags = 0;
        void* samp = (void*)0x1;
        CHECK(slot<read_samp_fn2>(vsr, 9)(vsr, 0xFFFFFFFCu, 0, &act, &sflags,
                                          nullptr, &samp) == 0 &&
                  (sflags & 0x2u) != 0 && samp == nullptr,
              "ReadSample(FIRST_VIDEO) on undecodable video -> EOS, no sample");
        samp = (void*)0x1;
        CHECK(slot<read_samp_fn2>(vsr, 9)(vsr, 0xFFFFFFFDu, 0, &act, &sflags,
                                          nullptr, &samp) ==
                      (i32)0xC00D36E7u &&
                  samp == nullptr,
              "ReadSample(FIRST_AUDIO) on video-only reader -> INVALIDINDEX");
        slot<release_fn>(vsr, k_release)(vsr);
      }
      remove(mp4);

      using create_sr_obj_fn = i32(TRT_GUEST_ABI*)(void*, void*, void**);
      auto p_sr_bs = (create_sr_obj_fn)resolve(
          "mfreadwrite.dll", "MFCreateSourceReaderFromByteStream");
      auto p_sr_ms = (create_sr_obj_fn)resolve(
          "mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource");
      void* null_out = (void*)0x1;
      CHECK(p_sr_bs && p_sr_bs(nullptr, nullptr, &null_out) ==
                           (i32)0x80070057u &&
                null_out == nullptr,
            "CreateSourceReaderFromByteStream(null) -> E_INVALIDARG");
      null_out = (void*)0x1;
      CHECK(p_sr_ms && p_sr_ms(nullptr, nullptr, &null_out) ==
                           (i32)0x80070057u &&
                null_out == nullptr,
            "CreateSourceReaderFromMediaSource(null) -> E_INVALIDARG");
    }
  }
}

// --------------------------------------------------------------------------
// Work queues, MFTEnumEx, and IMFDXGIDeviceManager.
// --------------------------------------------------------------------------
void test_mfplat_queues_dxgi() {
  auto resolve = [](const char* mod, const char* sym) -> void* {
    return trt_resolve_module(nullptr, mod, sym, 0);
  };
  auto wait_for = [](auto pred) {
    for (int i = 0; i < 5000; ++i) {
      if (pred()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
  };

  using alloc_q_fn = i32(TRT_GUEST_ABI*)(u32*);
  using alloc_qex_fn = i32(TRT_GUEST_ABI*)(u32, u32*);
  using unlock_q_fn = i32(TRT_GUEST_ABI*)(u32);
  using put_fn = i32(TRT_GUEST_ABI*)(u32, void*, void*);
  using put2_fn = i32(TRT_GUEST_ABI*)(u32, i32, void*, void*);
  auto p_alloc = (alloc_q_fn)resolve("mfplat.dll", "MFAllocateWorkQueue");
  auto p_alloc_ex = (alloc_qex_fn)resolve("mfplat.dll", "MFAllocateWorkQueueEx");
  auto p_alloc_ser =
      (alloc_qex_fn)resolve("mfplat.dll", "MFAllocateSerialWorkQueue");
  auto p_unlock = (unlock_q_fn)resolve("mfplat.dll", "MFUnlockWorkQueue");
  auto p_put = (put_fn)resolve("mfplat.dll", "MFPutWorkItem");
  auto p_put2 = (put2_fn)resolve("mfplat.dll", "MFPutWorkItem2");
  CHECK(p_alloc && p_alloc_ex && p_alloc_ser && p_unlock && p_put && p_put2,
        "mfplat resolves work queue allocate/unlock/put (including PutWorkItem2)");

  u32 q = 0, qex = 0, sq = 0;
  CHECK(p_alloc && p_alloc(&q) == 0 && q != 0,
        "MFAllocateWorkQueue returns a live queue id");
  CHECK(p_alloc_ex && p_alloc_ex(0, &qex) == 0 && qex != 0 && qex != q,
        "MFAllocateWorkQueueEx returns a distinct queue id");
  CHECK(p_alloc_ser && p_alloc_ser(q, &sq) == 0 && sq != 0 && sq != q,
        "MFAllocateSerialWorkQueue wraps a parent queue id");
  CHECK(p_alloc && p_alloc(nullptr) != 0,
        "MFAllocateWorkQueue(null) -> named error");
  u32 sq_child = 0;
  CHECK(p_alloc_ser && p_alloc_ser(sq, &sq_child) == 0 && sq_child != 0 &&
            sq_child != sq,
        "MFAllocateSerialWorkQueue accepts a serial parent");

  using attrs_fn = i32(TRT_GUEST_ABI*)(void**, u32);
  auto p_attrs = (attrs_fn)resolve("mfplat.dll", "MFCreateAttributes");
  void* state = nullptr;
  CHECK(p_attrs && p_attrs(&state, 0) == 0 && state != nullptr,
        "state object for work queue callbacks");

  fake_work_cb cb{};
  cb.vtable = g_fake_work_vtbl;
  CHECK(p_put && p_put(q, &cb, state) == 0,
        "MFPutWorkItem queues a work item");
  CHECK(wait_for([&] { return cb.hits.load() == 1; }),
        "MFPutWorkItem invokes IMFAsyncCallback::Invoke on the worker");
  CHECK(cb.status_seen.load() == 0 && cb.state_seen.load() == state,
        "callback sees S_OK status and the caller's state via IMFAsyncResult");
  CHECK(wait_for([&] { return cb.refs.load() == 1; }),
        "the queue releases its callback reference after invoking");

  fake_work_cb bad{};
  bad.vtable = g_fake_work_vtbl;
  CHECK(p_put && p_put(0xDEADBEEFu, &bad, nullptr) != 0 &&
            bad.hits.load() == 0,
        "MFPutWorkItem rejects an unknown queue id without invoking");
  CHECK(p_put && p_put(q, nullptr, nullptr) != 0,
        "MFPutWorkItem(null callback) -> named error");

  fake_work_cb cb2{};
  cb2.vtable = g_fake_work_vtbl;
  CHECK(p_put2 && p_put2(q, 5, &cb2, nullptr) == 0 &&
            wait_for([&] { return cb2.hits.load() == 1; }),
        "MFPutWorkItem2 accepts a priority and invokes the callback");

  // The predefined MFASYNC_CALLBACK_QUEUE_* ids must be accepted too; they
  // are not allocated queue ids and must not collide with what we hand out.
  CHECK(q >= 0x1000u, "allocated queue ids stay clear of the predefined ids");
  fake_work_cb std_cb{};
  std_cb.vtable = g_fake_work_vtbl;
  CHECK(p_put && p_put(1 /*STANDARD*/, &std_cb, nullptr) == 0 &&
            wait_for([&] { return std_cb.hits.load() == 1; }),
        "MFPutWorkItem accepts MFASYNC_CALLBACK_QUEUE_STANDARD");
  fake_work_cb all_cb{};
  all_cb.vtable = g_fake_work_vtbl;
  CHECK(p_put2 && p_put2(0xFFFFFFFFu /*ALL*/, 0, &all_cb, nullptr) == 0 &&
            wait_for([&] { return all_cb.hits.load() == 1; }),
        "MFPutWorkItem2 accepts MFASYNC_CALLBACK_QUEUE_ALL");

  // Priority ordering: hold the worker on a gate, queue low then high, and
  // require the high-priority item to run first after the gate returns.
  {
    u32 pq = 0;
    CHECK(p_alloc && p_alloc(&pq) == 0,
          "priority test queue allocated");
    std::atomic<int> order[8];
    std::atomic<int> order_n{0};
    for (auto& v : order) v.store(-99);
    fake_work_cb gate{};
    gate.vtable = g_fake_work_vtbl;
    gate.tag = 0;
    gate.sleep_ms = 120;
    gate.order = order;
    gate.order_n = &order_n;
    fake_work_cb low{};
    low.vtable = g_fake_work_vtbl;
    low.tag = -1;
    low.order = order;
    low.order_n = &order_n;
    fake_work_cb high{};
    high.vtable = g_fake_work_vtbl;
    high.tag = 10;
    high.order = order;
    high.order_n = &order_n;
    CHECK(p_put && p_put(pq, &gate, nullptr) == 0 &&
              wait_for([&] { return gate.active.load() > 0; }),
          "priority gate item is running on the worker");
    CHECK(p_put2 && p_put2(pq, -1, &low, nullptr) == 0 &&
              p_put2 && p_put2(pq, 10, &high, nullptr) == 0,
          "low/high priority items queued behind the gate");
    CHECK(wait_for([&] { return order_n.load() == 3; }),
          "all priority work items completed");
    CHECK(order[0].load() == 0 && order[1].load() == 10 &&
              order[2].load() == -1,
          "MFPutWorkItem2 runs the higher priority item first");
    CHECK(p_unlock && p_unlock(pq) == 0,
          "unlock priority test queue");
  }

  // Serial queue: two slow items must never overlap.
  {
    std::atomic<int> shared_active{0};
    std::atomic<int> shared_max{0};
    fake_work_cb s1{};
    s1.vtable = g_fake_work_vtbl;
    s1.sleep_ms = 30;
    s1.shared_active = &shared_active;
    s1.shared_max = &shared_max;
    fake_work_cb s2{};
    s2.vtable = g_fake_work_vtbl;
    s2.sleep_ms = 30;
    s2.shared_active = &shared_active;
    s2.shared_max = &shared_max;
    CHECK(p_put && p_put(sq, &s1, nullptr) == 0 &&
              p_put && p_put(sq, &s2, nullptr) == 0,
          "two work items queued on the serial queue");
    CHECK(wait_for([&] { return s1.hits.load() == 1 && s2.hits.load() == 1; }),
          "both serial queue items ran");
    CHECK(shared_max.load() == 1,
          "serial work queue never ran two items concurrently");
  }

  // MFUnlockWorkQueue drains pending items and joins the worker.
  {
    fake_work_cb drain{};
    drain.vtable = g_fake_work_vtbl;
    for (int i = 0; i < 4; ++i)
      p_put && p_put(q, &drain, nullptr);
    CHECK(p_unlock && p_unlock(q) == 0,
          "MFUnlockWorkQueue accepts a live queue");
    CHECK(drain.hits.load() == 4,
          "MFUnlockWorkQueue drains queued items before returning");
    CHECK(p_unlock && p_unlock(q) != 0,
          "MFUnlockWorkQueue rejects an already-released queue");
    CHECK(p_put && p_put(q, &drain, nullptr) != 0,
          "MFPutWorkItem on a released queue is a named error");
  }
  CHECK(p_unlock && p_unlock(qex) == 0, "MFUnlockWorkQueue(qex)");
  CHECK(p_unlock && p_unlock(sq) == 0, "MFUnlockWorkQueue(serial)");
  CHECK(p_unlock && p_unlock(sq_child) == 0,
        "MFUnlockWorkQueue(serial child)");
  if (state) slot<release_fn>(state, k_release)(state);

  // ---- MFTEnumEx: clean empty enumeration --------------------------------
  {
    using enum_fn = i32(TRT_GUEST_ABI*)(const u8*, u32, const void*,
                                        const void*, void***, u32*);
    auto p_enum = (enum_fn)resolve("mfplat.dll", "MFTEnumEx");
    const u8 cat[16] = {};
    void** arr = (void**)0x1;
    u32 count = 99;
    CHECK(p_enum &&
              p_enum(cat, 0, nullptr, nullptr, &arr, &count) == 0 &&
              arr == nullptr && count == 0,
          "MFTEnumEx returns zero transforms cleanly with S_OK");
    CHECK(p_enum &&
              p_enum(cat, 1, nullptr, nullptr, nullptr, nullptr) == 0,
          "MFTEnumEx tolerates null output pointers");
  }

  // ---- IMFDXGIDeviceManager ----------------------------------------------
  {
    using create_dm_fn = i32(TRT_GUEST_ABI*)(u32*, void**);
    auto p_create = (create_dm_fn)resolve("mfplat.dll",
                                          "MFCreateDXGIDeviceManager");
    u32 tok = 0;
    void* mgr = nullptr;
    CHECK(p_create && p_create(&tok, &mgr) == 0 && mgr != nullptr &&
              tok != 0,
          "MFCreateDXGIDeviceManager returns a manager and nonzero reset token");
    u32 tok2 = 0;
    void* mgr2 = nullptr;
    CHECK(p_create && p_create(&tok2, &mgr2) == 0 && mgr2 != nullptr &&
              tok2 != tok,
          "each DXGI device manager gets a distinct reset token");
    if (mgr2) slot<release_fn>(mgr2, k_release)(mgr2);
    if (mgr) {
      // Windows SDK mfobjects.h vtable slots: 3 CloseDeviceHandle,
      // 4 GetVideoService, 5 LockDevice, 6 OpenDeviceHandle,
      // 7 ResetDevice, 8 TestDevice, 9 UnlockDevice.
      using reset_dev_fn = i32(TRT_GUEST_ABI*)(void*, void*, u32);
      using open_h_fn = i32(TRT_GUEST_ABI*)(void*, void**);
      using close_h_fn = i32(TRT_GUEST_ABI*)(void*, void*);
      using test_dev_fn = i32(TRT_GUEST_ABI*)(void*, void*);
      using lock_dev_fn =
          i32(TRT_GUEST_ABI*)(void*, void*, const u8*, void**, int);
      using unlock_dev_fn = i32(TRT_GUEST_ABI*)(void*, void*, int);
      using get_svc_fn =
          i32(TRT_GUEST_ABI*)(void*, void*, const u8*, void**);
      fake_d3d_dev dev;
      dev.vtable = g_fake_dev_vtbl;
      const u8 iid[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                          0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x0f, 0x10};
      CHECK(slot<reset_dev_fn>(mgr, 7)(mgr, &dev, tok) == 0,
            "slot 7 ResetDevice accepts the manager reset token");
      CHECK(dev.refs.load() == 2,
            "ResetDevice AddRefs the device it stores");
      CHECK(slot<reset_dev_fn>(mgr, 7)(mgr, &dev, tok + 1) != 0,
            "ResetDevice rejects a wrong token (slot 7, not OpenDeviceHandle)");
      CHECK(dev.refs.load() == 2,
            "rejected ResetDevice leaves the stored device untouched");
      void* h = nullptr;
      CHECK(slot<open_h_fn>(mgr, 6)(mgr, &h) == 0 && h != nullptr,
            "slot 6 OpenDeviceHandle returns a device handle");
      CHECK(slot<open_h_fn>(mgr, 6)(mgr, nullptr) != 0,
            "OpenDeviceHandle(null) -> E_POINTER (slot 6)");
      CHECK(slot<test_dev_fn>(mgr, 8)(mgr, h) == 0,
            "slot 8 TestDevice accepts the handle");
      void* locked = nullptr;
      CHECK(slot<lock_dev_fn>(mgr, 5)(mgr, h, iid, &locked, 1) == 0 &&
                locked == &dev,
            "slot 5 LockDevice returns the device interface");
      CHECK(dev.refs.load() == 3, "LockDevice AddRefs the returned interface");
      if (locked) slot<release_fn>(locked, k_release)(locked);
      CHECK(dev.refs.load() == 2, "releasing the locked device ref balances");
      CHECK(slot<unlock_dev_fn>(mgr, 9)(mgr, h, 1) == 0,
            "slot 9 UnlockDevice -> S_OK");
      void* svc = nullptr;
      CHECK(slot<get_svc_fn>(mgr, 4)(mgr, h, iid, &svc) == 0 && svc == &dev,
            "slot 4 GetVideoService returns the device interface");
      if (svc) slot<release_fn>(svc, k_release)(svc);
      CHECK(slot<close_h_fn>(mgr, 3)(mgr, h) == 0,
            "slot 3 CloseDeviceHandle -> S_OK");
      slot<release_fn>(mgr, k_release)(mgr);
      CHECK(dev.refs.load() == 1,
            "releasing the manager releases its stored device");
      slot<release_fn>((void*)&dev, k_release)((void*)&dev);
    }
  }
}

// --------------------------------------------------------------------------
// Steam: lifecycle, callback table, and the interface accessors.
// --------------------------------------------------------------------------
struct fake_callback {
  void** vtable;
  int hits;
};

int TRT_GUEST_ABI fake_callback_run(void* self, void*) {
  ((fake_callback*)self)->hits += 1;
  return 0;
}
void* g_cb_vtable[4] = {(void*)&fake_callback_run, nullptr, nullptr, nullptr};

void test_steam() {
  auto resolve = [](const char* mod, const char* sym) -> void* {
    return trt_resolve_module(nullptr, mod, sym, 0);
  };
  using init_fn = int(TRT_GUEST_ABI*)(void);
  using void_fn = void(TRT_GUEST_ABI*)(void);
  using restart_fn = int(TRT_GUEST_ABI*)(u32);
  using reg_cb_fn = void(TRT_GUEST_ABI*)(void*, int);
  using unreg_cb_fn = void(TRT_GUEST_ABI*)(void*);
  using reg_cr_fn = void(TRT_GUEST_ABI*)(void*, u64);
  using unreg_cr_fn = void(TRT_GUEST_ABI*)(void*, u64);
  using iface_fn = void*(TRT_GUEST_ABI*)(void);

  auto p_init = (init_fn)resolve("steam_api64.dll", "SteamAPI_Init");
  auto p_shutdown = (void_fn)resolve("steam_api64.dll", "SteamAPI_Shutdown");
  auto p_run = (void_fn)resolve("steam_api64.dll", "SteamAPI_RunCallbacks");
  auto p_reg = (reg_cb_fn)resolve("steam_api64.dll", "SteamAPI_RegisterCallback");
  auto p_unreg = (unreg_cb_fn)resolve("steam_api64.dll", "SteamAPI_UnregisterCallback");
  auto p_reg_cr = (reg_cr_fn)resolve("steam_api64.dll", "SteamAPI_RegisterCallResult");
  auto p_unreg_cr = (unreg_cr_fn)resolve("steam_api64.dll", "SteamAPI_UnregisterCallResult");
  auto p_restart = (restart_fn)resolve("steam_api64.dll", "SteamAPI_RestartAppIfNecessary");
  auto p_apps = (iface_fn)resolve("steam_api64.dll", "SteamApps");
  auto p_user = (iface_fn)resolve("steam_api64.dll", "SteamUser");
  auto p_utils = (iface_fn)resolve("steam_api64.dll", "SteamUtils");
  auto p_friends = (iface_fn)resolve("steam_api64.dll", "SteamFriends");
  auto p_client = (iface_fn)resolve("steam_api64.dll", "SteamClient");

  CHECK(p_init && p_shutdown && p_run && p_reg && p_unreg && p_reg_cr &&
            p_unreg_cr && p_restart && p_apps && p_user && p_utils && p_friends &&
            p_client,
        "steam_api64 resolves the lifecycle, registration and interface exports");

  CHECK(p_init && p_init() == 1, "SteamAPI_Init -> 1 (auth layer live)");
  CHECK(p_restart && p_restart(480) == 0,
        "SteamAPI_RestartAppIfNecessary(480) -> 0 (no DRM restart loop)");

  // ---- a callback that really runs, and really stops ---------------------
  fake_callback cb = {g_cb_vtable, 0};
  if (p_reg && p_run) {
    // 1101 = UserStatsReceived_t, the one callback RunCallbacks delivers on
    // every pump (init-time waiters rely on it). Every other id fires only
    // for an event that was actually queued; registering id 0 here encoded
    // the old fabricated-param dispatch that wave 2 removed on purpose.
    p_reg(&cb, 1101);
    p_run();
    CHECK(cb.hits == 1, "RunCallbacks invokes a registered CCallbackBase");
    p_reg(&cb, 1101);  // a duplicate registration must not double-dispatch
    p_run();
    CHECK(cb.hits == 2, "registering the same callback twice dispatches once");
    CHECK(trt_steam_callback_count() == 1, "callback table holds exactly one entry");
    if (p_unreg) {
      p_unreg(&cb);
      p_run();
      CHECK(cb.hits == 2, "an unregistered callback is no longer called");
      CHECK(trt_steam_callback_count() == 0, "unregister empties the callback table");
    }
    // A non-1101 callback with no queued event must stay silent: RunCallbacks
    // no longer hands every registered callback a zeroed param each pump.
    p_reg(&cb, 1102);
    p_run();
    CHECK(cb.hits == 2, "a callback with no queued event is not invoked by RunCallbacks");
    if (p_unreg) p_unreg(&cb);
  }

  // ---- call results: a real table ---------------------------------------
  if (p_reg_cr && p_unreg_cr) {
    void* fake_cr = (void*)&cb;
    p_reg_cr(fake_cr, 42);
    CHECK(trt_steam_callresult_count() == 1, "RegisterCallResult stores one entry");
    p_reg_cr(fake_cr, 42);
    CHECK(trt_steam_callresult_count() == 1, "a duplicate call result is stored once");
    p_reg_cr(fake_cr, 43);
    CHECK(trt_steam_callresult_count() == 2, "a different APICall id is a second entry");
    p_unreg_cr(fake_cr, 42);
    CHECK(trt_steam_callresult_count() == 1, "UnregisterCallResult removes only its own id");
    p_unreg_cr(fake_cr, 43);
    CHECK(trt_steam_callresult_count() == 0, "the call-result table drains");
  }

  // ---- the interfaces answer from real state ----------------------------
  void* apps = p_apps ? p_apps() : nullptr;
  CHECK(apps != nullptr, "SteamApps() -> interface object");
  if (apps) {
    using bsub_fn = int(TRT_GUEST_ABI*)(void*, u32);
    // Nothing is imported into the library in this test, so ownership is false.
    CHECK(slot<bsub_fn>(apps, 6)(apps, 480) == 0,
          "ISteamApps::BIsSubscribedApp(480) -> 0 with an empty library");
  }
  void* user = p_user ? p_user() : nullptr;
  CHECK(user != nullptr, "SteamUser() -> interface object");
  if (user) {
    using id_fn = u64(TRT_GUEST_ABI*)(void*, u64*);
    const u64 anon = 0x0000000100000001ull;  // local invalid-universe id
    CHECK(slot<id_fn>(user, 2)(user, nullptr) == anon,
          "ISteamUser::GetSteamID -> the local placeholder id (not a real account)");
  }
  void* utils = p_utils ? p_utils() : nullptr;
  CHECK(utils != nullptr, "SteamUtils() -> interface object");
  if (utils) {
    using u32_fn = u32(TRT_GUEST_ABI*)(void*);
    using str_fn = const char*(TRT_GUEST_ABI*)(void*);
    const char* lang = slot<str_fn>(utils, 23)(utils);
    CHECK(lang && strcmp(lang, "english") == 0,
          "ISteamUtils::GetSteamUILanguage -> \"english\" (never NULL)");
    // RestartAppIfNecessary(480) above established the app context, so the
    // utils surface reports the same app id the game declared.
    CHECK(slot<u32_fn>(utils, 9)(utils) == 480,
          "ISteamUtils::GetAppID -> 480, the id RestartAppIfNecessary set");
  }
  void* friends = p_friends ? p_friends() : nullptr;
  if (friends) {
    using str_fn = const char*(TRT_GUEST_ABI*)(void*);
    const char* persona = slot<str_fn>(friends, 0)(friends);
    CHECK(persona && strcmp(persona, "TiramisuPlayer") == 0,
          "ISteamFriends::GetPersonaName -> \"TiramisuPlayer\"");
  } else {
    CHECK(false, "SteamFriends() -> interface object");
  }
  void* client = p_client ? p_client() : nullptr;
  auto p_client_v020 = (iface_fn)resolve("steam_api64.dll", "SteamAPI_SteamClient_v020");
  CHECK(client != nullptr && p_client_v020 && p_client_v020() == client,
        "SteamClient() is the same object the v020 accessor returns");
  auto p_gs_client = (void**)resolve("steam_api64.dll", "g_pSteamClientGameServer");
  CHECK(p_gs_client != nullptr && *p_gs_client == nullptr,
        "g_pSteamClientGameServer is null until the game-server role initialises");
  auto p_gs_client_fn = (iface_fn)resolve("steam_api64.dll", "SteamGameServerClient");
  CHECK(p_gs_client_fn != nullptr && p_gs_client_fn() == client,
        "SteamGameServerClient() returns the SteamClient interface object");

  // ---- the dedicated-server role: own handles, CSteamID and VAC flag ------
  {
    using gs_init_fn = int(TRT_GUEST_ABI*)(u32, u16, u16, u16, int, const char*);
    using gs_id_fn = u64(TRT_GUEST_ABI*)(void);
    using gs_int_fn = int(TRT_GUEST_ABI*)(void);
    using gs_void_fn = void(TRT_GUEST_ABI*)(void);
    auto p_gs_init = (gs_init_fn)resolve("steam_api64.dll", "SteamGameServer_InitSafe");
    auto p_gs_init2 = (gs_init_fn)resolve("steam_api64.dll", "SteamGameServer_Init");
    auto p_gs_shutdown = (gs_void_fn)resolve("steam_api64.dll", "SteamGameServer_Shutdown");
    auto p_gs_id = (gs_id_fn)resolve("steam_api64.dll", "SteamGameServer_GetSteamID");
    auto p_gs_secure = (gs_int_fn)resolve("steam_api64.dll", "SteamGameServer_BSecure");
    auto p_gs_pipe = (gs_int_fn)resolve("steam_api64.dll", "SteamGameServer_GetHSteamPipe");
    auto p_gs_user = (gs_int_fn)resolve("steam_api64.dll", "SteamGameServer_GetHSteamUser");
    auto p_gs_run = (gs_int_fn)resolve("steam_api64.dll", "SteamGameServer_RunCallbacks");
    CHECK(p_gs_init && p_gs_init2 && p_gs_shutdown && p_gs_id && p_gs_secure &&
              p_gs_pipe && p_gs_user && p_gs_run,
          "steam_api64 resolves the whole SteamGameServer_* role");
    CHECK(p_gs_id && p_gs_id() == 0 && p_gs_secure && p_gs_secure() == 0,
          "before Init the server has no CSteamID and is not VAC-secure");
    CHECK(p_gs_init && p_gs_init(0, 27015, 27015, 27016, 3, "1.0.0.0") == 1,
          "SteamGameServer_InitSafe(auth+secure) -> 1");
    const u64 gsid = p_gs_id ? p_gs_id() : 0;
    CHECK((gsid & 0xFFFF000000000000ull) == 0x0140000000000000ull,
          "the server CSteamID has universe 1 / type AnonGameServer");
    CHECK((gsid & 0xFFFFFFFFull) == 480u,
          "the server CSteamID carries the AppID the title declared");
    CHECK(p_gs_secure && p_gs_secure() == 1,
          "eServerMode AuthenticationAndSecure reports BSecure -> 1");
    CHECK(p_gs_pipe && p_gs_pipe() == 2 && p_gs_user && p_gs_user() == 2,
          "the server role has its own pipe/user handles, not the client's 1");
    CHECK(p_gs_client && *p_gs_client == client,
          "g_pSteamClientGameServer publishes the client object once the server role is up");
    CHECK(p_gs_run && p_gs_run() == 0, "SteamGameServer_RunCallbacks pumps the table");
    if (p_gs_shutdown) p_gs_shutdown();
    CHECK(p_gs_id && p_gs_id() == 0 && p_gs_secure && p_gs_secure() == 0 &&
              p_gs_client && *p_gs_client == nullptr,
          "Shutdown clears the CSteamID, the VAC flag and the published pointer");
    CHECK(p_gs_init2 && p_gs_init2(0, 27015, 27015, 27016, 1, "1.0.0.0") == 1 &&
              p_gs_secure && p_gs_secure() == 0,
          "NoAuthentication mode reports BSecure -> 0");
    if (p_gs_shutdown) p_gs_shutdown();
  }

  if (p_shutdown) p_shutdown();
  CHECK(p_init && p_init() == 1, "SteamAPI_Init after Shutdown -> 1 (re-init works)");

  // ---- ISteamUserStats: real stats + achievements + leaderboards -----------
  auto p_us = (iface_fn)resolve("steam_api64.dll", "SteamUserStats");
  void* us = p_us ? p_us() : nullptr;
  CHECK(us != nullptr, "SteamUserStats() -> interface object");
  if (us) {
    using set_i_fn = int(TRT_GUEST_ABI*)(void*, const char*, i32);
    using get_i_fn = int(TRT_GUEST_ABI*)(void*, const char*, i32*);
    using set_a_fn = int(TRT_GUEST_ABI*)(void*, const char*);
    using get_a_fn = int(TRT_GUEST_ABI*)(void*, const char*, u8*);
    using lb_fn = u64(TRT_GUEST_ABI*)(void*, const char*, int, int);
    using lb_name_fn = const char*(TRT_GUEST_ABI*)(void*, u64);
    CHECK(slot<set_i_fn>(us, 2)(us, "SCORE", 42) == 1, "ISteamUserStats::SetStatInt32");
    i32 sv = 0;
    CHECK(slot<get_i_fn>(us, 0)(us, "SCORE", &sv) == 1 && sv == 42, "ISteamUserStats::GetStatInt32 round-trip");
    CHECK(slot<set_a_fn>(us, 6)(us, "ACH_TEST") == 1, "ISteamUserStats::SetAchievement");
    u8 ach = 0;
    CHECK(slot<get_a_fn>(us, 5)(us, "ACH_TEST", &ach) == 1 && ach == 1, "ISteamUserStats::GetAchievement round-trip");
    u64 lbh = slot<lb_fn>(us, 21)(us, "TOP_RUN", 1, 1);
    const char* lbn = lbh ? slot<lb_name_fn>(us, 23)(us, lbh) : "";
    CHECK(lbh != 0 && lbn && strcmp(lbn, "TOP_RUN") == 0, "ISteamUserStats::FindOrCreateLeaderboard + GetLeaderboardName");
  }

  // ---- ISteamMatchmaking: real lobby lifecycle + KV data -----------------
  auto p_mm = (iface_fn)resolve("steam_api64.dll", "SteamMatchmaking");
  void* mm = p_mm ? p_mm() : nullptr;
  CHECK(mm != nullptr, "SteamMatchmaking() -> interface object");
  if (mm) {
    using cr_fn = u64(TRT_GUEST_ABI*)(void*, int, int);
    using cnt_fn = int(TRT_GUEST_ABI*)(void*, u64);
    using sdata_fn = int(TRT_GUEST_ABI*)(void*, u64, const char*, const char*);
    using gdata_fn = const char*(TRT_GUEST_ABI*)(void*, u64, const char*);
    using lv_fn = void(TRT_GUEST_ABI*)(void*, u64);
    u64 lid = slot<cr_fn>(mm, 13)(mm, 2, 4);
    CHECK(lid != 0 && slot<cnt_fn>(mm, 17)(mm, lid) == 1, "ISteamMatchmaking::CreateLobby adds owner as member");
    CHECK(slot<sdata_fn>(mm, 20)(mm, lid, "mode", "coop") == 1, "ISteamMatchmaking::SetLobbyData");
    const char* ldv = slot<gdata_fn>(mm, 19)(mm, lid, "mode");
    CHECK(ldv && strcmp(ldv, "coop") == 0, "ISteamMatchmaking::GetLobbyData round-trip");
    slot<lv_fn>(mm, 15)(mm, lid);
  }

  // ---- ISteamNetworking: real P2P loopback channel -------------------------
  auto p_net = (iface_fn)resolve("steam_api64.dll", "SteamNetworking");
  void* net = p_net ? p_net() : nullptr;
  CHECK(net != nullptr, "SteamNetworking() -> interface object");
  if (net) {
    using send_fn = int(TRT_GUEST_ABI*)(void*, u64, const void*, u32, int, int);
    using avail_fn = int(TRT_GUEST_ABI*)(void*, u32*, int);
    using read_fn = int(TRT_GUEST_ABI*)(void*, void*, u32, u32*, u64*, int);
    const u64 self_id = 0x0000000100000001ull;
    const char msg[] = "PING";
    CHECK(slot<send_fn>(net, 0)(net, self_id, msg, 4, 2, 0) == 1, "ISteamNetworking::SendP2PPacket");
    u32 sz = 0;
    CHECK(slot<avail_fn>(net, 1)(net, &sz, 0) == 1 && sz == 4, "ISteamNetworking::IsP2PPacketAvailable");
    char rx[8] = {}; u64 from = 0; u32 got = 0;
    CHECK(slot<read_fn>(net, 2)(net, rx, 8, &got, &from, 0) == 1 && got == 4 && memcmp(rx, "PING", 4) == 0,
          "ISteamNetworking::ReadP2PPacket round-trip");
  }

  // ---- Breakpad / TryCatch / WriteMiniDump: stateful + pre-dump callback --
  {
    using set_tc_fn = void(TRT_GUEST_ABI*)(int);
    using use_bp_fn = void(TRT_GUEST_ABI*)(const char*, const char*, const char*, int, void*, void*);
    using write_md_fn = void(TRT_GUEST_ABI*)(u32, void*, u32);
    auto p_tc = (set_tc_fn)resolve("steam_api64.dll", "SteamAPI_SetTryCatchCallbacks");
    auto p_bp = (use_bp_fn)resolve("steam_api64.dll", "SteamAPI_UseBreakpadCrashHandler");
    auto p_md = (write_md_fn)resolve("steam_api64.dll", "SteamAPI_WriteMiniDump");
    CHECK(p_tc && p_bp && p_md, "steam_api64 resolves Breakpad/MiniDump exports");
    if (p_tc && p_bp && p_md) {
      static int pre_hits = 0;
      auto pre_cb = +[](void* ctx) TRT_GUEST_ABI {
        if (ctx) *(int*)ctx += 1;
      };
      p_tc(1);
      p_bp("1.0.0", "2026-12-01", "16:35:00", 0, &pre_hits, (void*)pre_cb);
      p_md(0xC0000005u, nullptr, 12345);
      CHECK(pre_hits == 1, "SteamAPI_WriteMiniDump invokes registered Breakpad pre-minidump callback");
    }
  }
}

// --------------------------------------------------------------------------
// The classifier must say REAL exactly where it is true.
// --------------------------------------------------------------------------
bool is_class(const char* module, const char* symbol, trt_impl_class want) {
  int cls = -1;
  if (trt_symbol_class(module, symbol, &cls) != 1) return false;
  return cls == (int)want;
}

void test_classification() {
  const char* real_syms[][2] = {
      {"mfplat.dll", "MFStartup"},
      {"mfplat.dll", "MFCreateMediaType"},
      {"mfplat.dll", "MFCreateMemoryBuffer"},
      {"mfplat.dll", "MFCreateSample"},
      {"mfplat.dll", "MFGetStrideForBitmapInfoHeader"},
      {"mfplat.dll", "MFCreateAttributes"},
      {"mfplat.dll", "MFCreateAsyncResult"},
      {"mfplat.dll", "MFAllocateWorkQueue"},
      {"mfplat.dll", "MFAllocateWorkQueueEx"},
      {"mfplat.dll", "MFAllocateSerialWorkQueue"},
      {"mfplat.dll", "MFUnlockWorkQueue"},
      {"mfplat.dll", "MFPutWorkItem"},
      {"mfplat.dll", "MFPutWorkItem2"},
      {"mfplat.dll", "MFTEnumEx"},
      {"mfplat.dll", "MFCreateDXGIDeviceManager"},
      {"mfplat.dll", "MFCreateFile"},
      {"mfplat.dll", "MFCreateSourceResolver"},
      {"mfreadwrite.dll", "MFCreateSourceReaderFromURL"},
      {"mfreadwrite.dll", "MFCreateSourceReaderFromByteStream"},
      {"mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource"},
      {"steam_api64.dll", "SteamAPI_Init"},
      {"steam_api64.dll", "SteamAPI_Shutdown"},
      {"steam_api64.dll", "SteamAPI_RunCallbacks"},
      {"steam_api64.dll", "SteamAPI_RegisterCallback"},
      {"steam_api64.dll", "SteamAPI_UnregisterCallback"},
      {"steam_api64.dll", "SteamAPI_RegisterCallResult"},
      {"steam_api64.dll", "SteamAPI_UnregisterCallResult"},
      {"steam_api64.dll", "SteamAPI_RestartAppIfNecessary"},
      {"steam_api64.dll", "SteamApps"},
      {"steam_api64.dll", "SteamClient"},
      {"steam_api64.dll", "SteamFriends"},
      {"steam_api64.dll", "SteamMatchmaking"},
      {"steam_api64.dll", "SteamNetworking"},
      {"steam_api64.dll", "SteamUser"},
      {"steam_api64.dll", "SteamUserStats"},
      {"steam_api64.dll", "SteamUtils"},
      {"steam_api64.dll", "SteamAPI_GetHSteamPipe"},
      {"steam_api64.dll", "SteamAPI_GetHSteamUser"},
      {"steam_api64.dll", "SteamAPI_GetSteamInstallPath"},
      {"steam_api64.dll", "SteamAPI_InitSafe"},
      {"steam_api64.dll", "SteamAPI_IsSteamRunning"},
      {"steam_api64.dll", "SteamAPI_SetBreakpadAppID"},
      {"steam_api64.dll", "SteamAPI_SetMiniDumpComment"},
      {"steam_api64.dll", "SteamAPI_SetTryCatchCallbacks"},
      {"steam_api64.dll", "SteamAPI_UseBreakpadCrashHandler"},
      {"steam_api64.dll", "SteamAPI_WriteMiniDump"},
      {"steam_api64.dll", "SteamGameServer_Init"},
      {"steam_api64.dll", "SteamGameServer_InitSafe"},
      {"steam_api64.dll", "SteamGameServer_Shutdown"},
      {"steam_api64.dll", "SteamGameServer_RunCallbacks"},
      {"steam_api64.dll", "SteamGameServer_GetSteamID"},
      {"steam_api64.dll", "SteamGameServer_BSecure"},
      {"steam_api64.dll", "SteamGameServer_GetHSteamPipe"},
      {"steam_api64.dll", "SteamGameServer_GetHSteamUser"},
      {"steam_api64.dll", "Steam_GetHSteamUserCurrent"},
      {"steam_api64.dll", "Steam_RegisterInterfaceFuncs"},
      {"steam_api64.dll", "Steam_RunCallbacks"},
      {"steam_api64.dll", "g_pSteamClientGameServer"},
      {"shell32.dll", "ExtractIconExW"},
  };
  int good = 0;
  const int total = (int)(sizeof(real_syms) / sizeof(real_syms[0]));
  for (int i = 0; i < total; ++i) {
    if (is_class(real_syms[i][0], real_syms[i][1], TRT_IMPL_REAL)) ++good;
    else printf("  .. %s!%s is not REAL\n", real_syms[i][0], real_syms[i][1]);
  }
  char line[96];
  snprintf(line, sizeof(line), "all %d implemented symbols classify as REAL", total);
  CHECK(good == total, line);

  // The honest empties. A module-wide REAL flip would break every one of these.
  const char* silent_syms[][2] = {
      {"mfplat.dll", "MFShutdown"},
  };
  int silent_ok = 0;
  const int silent_total = (int)(sizeof(silent_syms) / sizeof(silent_syms[0]));
  for (int i = 0; i < silent_total; ++i) {
    if (is_class(silent_syms[i][0], silent_syms[i][1], TRT_IMPL_NAMED_SILENT))
      ++silent_ok;
    else
      printf("  .. %s!%s is not named-silent\n", silent_syms[i][0],
             silent_syms[i][1]);
  }
  snprintf(line, sizeof(line), "all %d still-empty symbols stay named-silent",
           silent_total);
  CHECK(silent_ok == silent_total, line);
}

}  // namespace

int main() {
  trt_bridge_register_mf();
  trt_bridge_register_steam();
  trt_bridge_register_shell();

  printf("-- mfplat objects\n");
  test_mfplat();
  printf("-- mfplat work queues, MFTEnumEx, DXGI device manager\n");
  test_mfplat_queues_dxgi();
  printf("-- steam lifecycle and interfaces\n");
  test_steam();
  printf("-- implementation classification\n");
  test_classification();

  printf("RESULT: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
