// tiramisu/tests/test_dstorage.cpp
// Functional test for the DirectStorage bridge (src/trt/bridge_dstorage.cpp).
//
// Vtable slot orders are the real dstorage.h ABI, checked against the
// interface declarations:
//   IDStorageFactory    3 CreateQueue 4 OpenFile 5 CreateStatusArray
//                       6 SetDebugFlags 7 SetStagingBufferSize
//   IDStorageFile       3 Close 4 GetFileInformation
//   IDStorageStatusArray 3 IsComplete 4 GetStatus
//   IDStorageQueue      3 EnqueueRequest 4 EnqueueStatus 5 EnqueueSignal
//                       6 Submit 7 CancelRequestsWithTag 8 Close
//                       9 GetErrorEvent 10 RetrieveErrorRecord 11 Query
//                       12 EnqueueSetEvent 13 GetCompressionSupport
//
// A swapped slot fails loudly instead of silently exercising the wrong
// function. Covers factory/file/status creation, a real file->memory read
// with an EnqueueStatus marker, an EnqueueSignal into a project-layout
// ID3D12Fence (Signal at slot 10), tag cancellation before submit, Query,
// GetCompressionSupport, EnqueueSetEvent, and close/release.
#include "../src/trt/trt.h"

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

// TRT_GUEST_ABI is ms_abi on clang/Linux (trt.h): the bridge exports use the
// Win64 convention, and a plain SysV declaration would misroute arguments.
extern "C" {
long TRT_GUEST_ABI dstorage_DStorageGetFactory(const void* riid, void** ppv);
long TRT_GUEST_ABI dstorage_DStorageSetConfiguration(const void* config);
long TRT_GUEST_ABI dstorage_DStorageSetConfiguration1(const void* config);
long TRT_GUEST_ABI dstorage_DStorageCreateCompressionCodec(uint32_t format, uint32_t threads,
                                             const void* riid, void** ppv);
u64 TRT_GUEST_ABI trt_CreateEventW(void* attrs, bool manual, bool initial, const uint16_t* name);
}

// ---- real dstorage.h shapes (mirrored; the bridge must agree) --------------

struct ds_guid {
  uint32_t d1;
  uint16_t d2;
  uint16_t d3;
  uint8_t d4[8];
};

static const ds_guid IID_IUnknown = {0x00000000u, 0x0000u, 0x0000u,
                                     {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const ds_guid IID_IDStorageFactory = {0x6924ea0cu, 0xc3cdu, 0x4826u,
    {0xb1, 0x0a, 0xf6, 0x4f, 0x4e, 0xd9, 0x27, 0xc1}};
static const ds_guid IID_IDStorageFile = {0x5de95e7bu, 0x955au, 0x4868u,
    {0xa7, 0x3c, 0x24, 0x3b, 0x29, 0xf4, 0xb8, 0xda}};
static const ds_guid IID_IDStorageStatusArray = {0x82397587u, 0x7cd5u, 0x453bu,
    {0xa0, 0x2e, 0x31, 0x37, 0x9b, 0xd6, 0x46, 0x56}};
static const ds_guid IID_IDStorageQueue = {0xcfdbd83fu, 0x9e06u, 0x4fdau,
    {0x8e, 0xa5, 0x69, 0x04, 0x21, 0x37, 0xf4, 0x9b}};

static bool guid_eq(const ds_guid* a, const ds_guid* b) {
  return a && b && a->d1 == b->d1 && a->d2 == b->d2 && a->d3 == b->d3 &&
         memcmp(a->d4, b->d4, 8) == 0;
}

enum DSTORAGE_COMPRESSION_FORMAT : uint8_t { DSTORAGE_COMPRESSION_FORMAT_NONE = 0 };
enum DSTORAGE_REQUEST_SOURCE_TYPE : uint64_t { SRC_FILE = 0, SRC_MEMORY = 1 };
enum DSTORAGE_REQUEST_DESTINATION_TYPE : uint64_t { DEST_MEMORY = 0, DEST_BUFFER = 1 };

// Real DSTORAGE_REQUEST_OPTIONS. The SourceType/DestinationType enums are
// UINT64-backed in dstorage.h, so they start a second 8-byte unit at +8:
// bit 0 = SourceType, bits 1-7 = DestinationType. That is the layout the
// bridge reads (options[16], flags at +8).
struct ds_request_options {
  DSTORAGE_COMPRESSION_FORMAT compression : 8;
  uint8_t reserved1[7];
  uint64_t source_type : 1;
  uint64_t destination_type : 7;
  uint64_t reserved : 48;
};

struct ds_source_file {
  void* source;      // IDStorageFile*
  uint64_t offset;
  uint32_t size;
};
struct ds_source_memory {
  const void* source;
  uint32_t size;
};
union ds_source {
  ds_source_memory memory;
  ds_source_file file;
};

struct d3d12_box { uint32_t left, top, front, right, bottom, back; };
struct ds_dest_memory { void* buffer; uint32_t size; };
struct ds_dest_buffer { void* resource; uint64_t offset; uint32_t size; };
struct ds_dest_texture_region {
  void* resource;
  uint32_t subresource_index;
  d3d12_box region;
};
struct ds_dest_multiple { void* resource; uint32_t first_subresource; };
struct ds_tiled_coord { uint32_t x, y, z, plane; };
struct ds_tile_size { uint32_t num_entries, num_rows, num_columns; };
struct ds_dest_tiles {
  void* resource;
  ds_tiled_coord start;
  ds_tile_size size;
};
union ds_destination {
  ds_dest_memory memory;
  ds_dest_buffer buffer;
  ds_dest_texture_region texture;
  ds_dest_multiple multiple;
  ds_dest_tiles tiles;
};

// Real DSTORAGE_REQUEST (104 bytes): Options(16) Source(24) Destination(40)
// UncompressedSize(4) pad(4) CancellationTag(8) Name(8).
struct ds_request {
  ds_request_options options;
  ds_source source;
  ds_destination destination;
  uint32_t uncompressed_size;
  uint32_t pad;
  uint64_t cancellation_tag;
  const char* name;
};
static_assert(sizeof(ds_request_options) == 16, "OPTIONS is 16 bytes (UINT64 bitfield unit)");
static_assert(sizeof(ds_source) == 24, "DSTORAGE_SOURCE is 24 bytes");
static_assert(sizeof(ds_destination) == 40, "DSTORAGE_DESTINATION is 40 bytes");
static_assert(sizeof(ds_request) == 104, "DSTORAGE_REQUEST is 104 bytes");
static_assert(offsetof(ds_request, source) == 16, "Source must follow Options");
static_assert(offsetof(ds_request, destination) == 40, "Destination must follow Source");
static_assert(offsetof(ds_request, uncompressed_size) == 80, "UncompressedSize offset");
static_assert(offsetof(ds_request, cancellation_tag) == 88, "CancellationTag offset");
static_assert(offsetof(ds_request, name) == 96, "Name offset");

// Project-layout ID3D12Fence (bridge_d3d12.cpp): Signal is slot 10.
struct fake_fence {
  const void* const* vtbl;
  uint32_t refs;
  uint64_t last_value;
  int signals;
};

static unsigned TRT_GUEST_ABI fake_addref(void* self) { return ++((fake_fence*)self)->refs; }
static unsigned TRT_GUEST_ABI fake_release(void* self) {
  auto* f = (fake_fence*)self;
  if (--f->refs == 0) delete f;
  return 0;
}
static long TRT_GUEST_ABI fake_qi(void* self, const ds_guid* riid, void** ppv) {
  if (!ppv) return 0x80004003L;
  *ppv = nullptr;
  if (!riid) return 0x80070057L;
  if (!guid_eq(riid, &IID_IUnknown)) return 0x80004002L;
  *ppv = self;
  fake_addref(self);
  return 0;
}
static long TRT_GUEST_ABI fake_get_completed(void* self, uint64_t* value) {
  if (value) *value = ((fake_fence*)self)->last_value;
  return 0;
}
static long TRT_GUEST_ABI fake_set_event_on_completion(void*, uint64_t, void**) { return 0; }
static long TRT_GUEST_ABI fake_signal(void* self, uint64_t value) {
  auto* f = (fake_fence*)self;
  f->last_value = value;
  ++f->signals;
  return 0;
}
static long TRT_GUEST_ABI fake_get_creation_flags(void*) { return 0; }
static long TRT_GUEST_ABI fake_private(void*, void**) { return 0; }
static long TRT_GUEST_ABI fake_set_private(void*, const void*) { return 0; }
static long TRT_GUEST_ABI fake_set_private_iface(void*, const void*) { return 0; }
static long TRT_GUEST_ABI fake_set_name(void*, const void*) { return 0; }
static long TRT_GUEST_ABI fake_get_device(void**, void**) { return 0; }

static const void* const k_fake_fence_vtbl[12] = {
    (const void*)&fake_qi, (const void*)&fake_addref, (const void*)&fake_release,
    (const void*)&fake_private, (const void*)&fake_set_private,
    (const void*)&fake_set_private_iface, (const void*)&fake_set_name,
    (const void*)&fake_get_device, (const void*)&fake_get_completed,
    (const void*)&fake_set_event_on_completion, (const void*)&fake_signal,
    (const void*)&fake_get_creation_flags,
};

// ---- vtable slot access ---------------------------------------------------

template <typename Fn>
static Fn slot(void* obj, int index) {
  const void* const* vt = *reinterpret_cast<const void* const* const*>(obj);
  return reinterpret_cast<Fn>(const_cast<void*>(vt[index]));
}

using fn_create_queue = long (TRT_GUEST_ABI *)(void*, const void*, const void*, void**);
using fn_open_file = long (TRT_GUEST_ABI *)(void*, const void*, const void*, void**);
using fn_create_status = long (TRT_GUEST_ABI *)(void*, uint32_t, const char*, const void*, void**);
using fn_close = void (TRT_GUEST_ABI *)(void*);
using fn_get_info = long (TRT_GUEST_ABI *)(void*, void*);
using fn_is_complete = uint8_t (TRT_GUEST_ABI *)(void*, uint32_t);
using fn_get_status = long (TRT_GUEST_ABI *)(void*, uint32_t);
using fn_enqueue_request = void (TRT_GUEST_ABI *)(void*, const void*);
using fn_enqueue_status = void (TRT_GUEST_ABI *)(void*, void*, uint32_t);
using fn_enqueue_signal = void (TRT_GUEST_ABI *)(void*, void*, uint64_t);
using fn_submit = void (TRT_GUEST_ABI *)(void*);
using fn_cancel = void (TRT_GUEST_ABI *)(void*, uint64_t, uint64_t);
using fn_query = void (TRT_GUEST_ABI *)(void*, void*);
using fn_enqueue_set_event = void (TRT_GUEST_ABI *)(void*, void*);
using fn_get_compression_support = uint32_t (TRT_GUEST_ABI *)(void*, uint8_t);
using fn_get_error_event = void* (TRT_GUEST_ABI *)(void*);
using fn_retrieve_error = void (TRT_GUEST_ABI *)(void*, void*);

static int g_failures = 0;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++g_failures;
}

static void utf8_to_utf16(const char* s, uint16_t* out) {
  for (; *s; ++s) *out++ = (uint16_t)(uint8_t)*s;
  *out = 0;
}

struct queue_info_desc {
  uint64_t source_type;
  uint16_t capacity;
  int8_t priority;
  const char* name;
  void* device;
};
struct queue_info {
  queue_info_desc desc;
  uint16_t empty_slot_count;
  uint16_t requests_until_auto_submit;
};
struct file_info {
  uint32_t file_attributes;
  uint32_t creation_time[2];
  uint32_t last_access_time[2];
  uint32_t last_write_time[2];
  uint32_t volume_serial_number;
  uint32_t file_size_high;
  uint32_t file_size_low;
  uint32_t number_of_links;
  uint32_t file_index_high;
  uint32_t file_index_low;
};
static_assert(sizeof(file_info) == 52, "BY_HANDLE_FILE_INFORMATION is 52 bytes");

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);

  const char* dir = "/tmp/b04t27_ds_test";
  mkdir(dir, 0777);
  std::string path = std::string(dir) + "/ds_test.bin";
  std::vector<char> data(4096);
  for (size_t i = 0; i < data.size(); ++i) data[i] = (char)(i * 7 + 3);
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) { printf("FAIL cannot write temp file\n"); return 1; }
  fwrite(data.data(), 1, data.size(), f);
  fclose(f);

  // The bridge resolves guest paths through the VFS; mount z: -> temp dir.
  trt_vfs_mount("z:", dir);
  uint16_t wpath[128];
  utf8_to_utf16("z:\\ds_test.bin", wpath);

  // ---- exports -----------------------------------------------------------
  void* factory = nullptr;
  check(dstorage_DStorageGetFactory(&IID_IDStorageFactory, &factory) == 0,
        "DStorageGetFactory(IID_IDStorageFactory) == S_OK");
  check(factory != nullptr, "factory returned");
  ds_guid bogus_iid{1, 2, 3, {4, 5, 6, 7, 8, 9, 10, 11}};
  void* bogus = nullptr;
  check(dstorage_DStorageGetFactory(&bogus_iid, &bogus) == 0x80004002L,
        "DStorageGetFactory(bad IID) == E_NOINTERFACE");
  check(dstorage_DStorageSetConfiguration(nullptr) == 0, "DStorageSetConfiguration == S_OK");
  check(dstorage_DStorageSetConfiguration1(nullptr) == 0, "DStorageSetConfiguration1 == S_OK");
  void* codec = nullptr;
  check(dstorage_DStorageCreateCompressionCodec(1, 1, &IID_IDStorageFactory, &codec)
            == 0x80004001L,
        "DStorageCreateCompressionCodec == E_NOTIMPL (no codec shipped)");

  if (!factory) return 1;

  // ---- IDStorageFactory slots 3..7 (real order) ---------------------------
  auto create_queue = slot<fn_create_queue>(factory, 3);
  auto open_file = slot<fn_open_file>(factory, 4);
  auto create_status = slot<fn_create_status>(factory, 5);

  void* status = nullptr;
  check(create_status(factory, 4, "test-sa", &IID_IDStorageStatusArray, &status) == 0,
        "factory slot5 CreateStatusArray == S_OK");
  void* file = nullptr;
  check(open_file(factory, wpath, &IID_IDStorageFile, &file) == 0,
        "factory slot4 OpenFile == S_OK");
  check(status != nullptr && file != nullptr, "status array + file created");

  if (!status || !file) return 1;

  // ---- IDStorageFile slots 3..4 ------------------------------------------
  auto file_close = slot<fn_close>(file, 3);
  auto file_get_info = slot<fn_get_info>(file, 4);
  file_info info{};
  check(file_get_info(file, &info) == 0, "IDStorageFile slot4 GetFileInformation == S_OK");
  check(info.file_size_low == 4096 && info.file_size_high == 0,
        "GetFileInformation size == 4096");

  // ---- IDStorageQueue: factory slot3 CreateQueue --------------------------
  queue_info_desc qdesc{};
  qdesc.source_type = SRC_FILE;
  qdesc.capacity = 0x80;
  qdesc.priority = 0;
  qdesc.name = "test-q";
  qdesc.device = nullptr;
  void* queue = nullptr;
  check(create_queue(factory, &qdesc, &IID_IDStorageQueue, &queue) == 0,
        "factory slot3 CreateQueue == S_OK");
  if (!queue) return 1;

  // ---- IDStorageQueue slots 3..13 -----------------------------------------
  auto enqueue_request = slot<fn_enqueue_request>(queue, 3);
  auto enqueue_status = slot<fn_enqueue_status>(queue, 4);
  auto enqueue_signal = slot<fn_enqueue_signal>(queue, 5);
  auto submit = slot<fn_submit>(queue, 6);
  auto cancel = slot<fn_cancel>(queue, 7);
  auto queue_close = slot<fn_close>(queue, 8);
  auto get_error_event = slot<fn_get_error_event>(queue, 9);
  auto retrieve_error = slot<fn_retrieve_error>(queue, 10);
  auto query = slot<fn_query>(queue, 11);
  auto enqueue_set_event = slot<fn_enqueue_set_event>(queue, 12);
  auto get_compression = slot<fn_get_compression_support>(queue, 13);

  check(get_error_event(queue) != nullptr, "queue slot9 GetErrorEvent != NULL");
  check(get_compression(queue, DSTORAGE_COMPRESSION_FORMAT_NONE) == 0,
        "queue slot13 GetCompressionSupport(NONE) == 0");

  queue_info qi{};
  query(queue, &qi);
  check(qi.desc.capacity == 0x80 && qi.desc.source_type == SRC_FILE,
        "queue slot11 Query round-trips the desc");
  check(qi.empty_slot_count > 0, "queue Query reports free slots");

  // Cancelled request: destination must stay untouched.
  static unsigned char cancelled_dst[64];
  memset(cancelled_dst, 0xCD, sizeof(cancelled_dst));

  ds_request cancelled{};
  memset(&cancelled, 0, sizeof(cancelled));
  cancelled.options.compression = DSTORAGE_COMPRESSION_FORMAT_NONE;
  cancelled.options.source_type = SRC_MEMORY;
  cancelled.options.destination_type = DEST_MEMORY;
  cancelled.source.memory.source = data.data();
  cancelled.source.memory.size = 16;
  cancelled.destination.memory.buffer = cancelled_dst;
  cancelled.destination.memory.size = sizeof(cancelled_dst);
  cancelled.uncompressed_size = sizeof(cancelled_dst);
  cancelled.cancellation_tag = 0x77777777ULL;
  cancelled.name = "cancelled";

  enqueue_request(queue, &cancelled);
  cancel(queue, 0x77777777ULL, 0x77777777ULL);
  {
    bool intact = true;
    for (size_t i = 0; i < sizeof(cancelled_dst); ++i)
      if (cancelled_dst[i] != 0xCD) intact = false;
    check(intact, "queue slot7 CancelRequestsWithTag dropped the tagged request before submit");
  }

  // ---- the real read: file -> memory with an EnqueueStatus marker ----------
  ds_request req{};
  memset(&req, 0, sizeof(req));
  req.options.compression = DSTORAGE_COMPRESSION_FORMAT_NONE;
  req.options.source_type = SRC_FILE;
  req.options.destination_type = DEST_MEMORY;
  req.source.file.source = file;
  req.source.file.offset = 0;
  req.source.file.size = 4096;
  req.destination.memory.buffer = malloc(4096);
  req.destination.memory.size = 4096;
  req.uncompressed_size = 4096;
  req.cancellation_tag = 0x1122334455667788ULL;
  req.name = "file-read";

  enqueue_status(queue, status, 0);
  enqueue_request(queue, &req);
  submit(queue);

  bool complete = false;
  for (int i = 0; i < 500; ++i) {
    if (slot<fn_is_complete>(status, 3)(status, 0)) { complete = true; break; }
    usleep(10000);
  }
  check(complete, "queue slot4 EnqueueStatus + completion (5s)");
  if (complete) {
    check(slot<fn_get_status>(status, 4)(status, 0) == 0,
          "IDStorageStatusArray slot4 GetStatus == S_OK");
    if (memcmp(req.destination.memory.buffer, data.data(), 4096) == 0) {
      check(true, "queue file->memory payload matches the source file");
    } else {
      size_t first = 0;
      while (first < 4096 && ((const unsigned char*)req.destination.memory.buffer)[first] ==
                             (unsigned char)data.data()[first]) ++first;
      printf("FAIL queue file->memory payload mismatch at offset %zu\n", first);
      printf("  dst[0..15]:");
      for (int i = 0; i < 16; ++i) printf(" %02x", ((const unsigned char*)req.destination.memory.buffer)[i]);
      printf("\n  src[0..15]:");
      for (int i = 0; i < 16; ++i) printf(" %02x", (unsigned char)data.data()[i]);
      printf("\n");
      check(false, "queue file->memory payload matches the source file");
    }
  }

  // ---- EnqueueSignal into a project-layout ID3D12Fence (slot 10) -----------
  auto* fence = new fake_fence();
  fence->vtbl = k_fake_fence_vtbl;
  fence->refs = 1;
  fence->last_value = 0;
  fence->signals = 0;

  enqueue_signal(queue, fence, 42);
  submit(queue);
  bool signalled = false;
  for (int i = 0; i < 300; ++i) {
    if (fence->signals >= 1) { signalled = true; break; }
    usleep(10000);
  }
  check(signalled, "queue slot5 EnqueueSignal -> fence slot10 Signal");
  check(fence->last_value == 42, "fence Signal received the queued value");

  // ---- EnqueueSetEvent (slot 12): queue must stay healthy afterwards -------
  void* event = (void*)(uintptr_t)trt_CreateEventW(nullptr, true, false, nullptr);
  if (event) {
    enqueue_set_event(queue, event);
    submit(queue);
    static unsigned char after[16];
    memset(after, 0, sizeof(after));
    ds_request tail{};
    memset(&tail, 0, sizeof(tail));
    tail.options.compression = DSTORAGE_COMPRESSION_FORMAT_NONE;
    tail.options.source_type = SRC_MEMORY;
    tail.options.destination_type = DEST_MEMORY;
    tail.source.memory.source = data.data();
    tail.source.memory.size = sizeof(after);
    tail.destination.memory.buffer = after;
    tail.destination.memory.size = sizeof(after);
    tail.uncompressed_size = sizeof(after);
    tail.cancellation_tag = 0x99993333ULL;
    enqueue_request(queue, &tail);
    submit(queue);
    bool ok_tail = false;
    for (int i = 0; i < 300; ++i) {
      if (memcmp(after, data.data(), sizeof(after)) == 0) { ok_tail = true; break; }
      usleep(10000);
    }
    check(ok_tail, "queue slot12 EnqueueSetEvent leaves the queue working");
  } else {
    printf("SKIP EnqueueSetEvent (no event primitive)\n");
  }

  // ---- RetrieveErrorRecord on a clean queue --------------------------------
  unsigned char record[32]{};
  retrieve_error(queue, record);
  check(record[0] == 0, "queue slot10 RetrieveErrorRecord clean count == 0");

  // ---- close / release ----------------------------------------------------
  queue_close(queue);
  file_close(file);
  auto release = slot<unsigned (TRT_GUEST_ABI *)(void*)>(queue, 2);
  (void)release(queue);
  auto release_file = slot<unsigned (TRT_GUEST_ABI *)(void*)>(file, 2);
  (void)release_file(file);
  auto release_sa = slot<unsigned (TRT_GUEST_ABI *)(void*)>(status, 2);
  (void)release_sa(status);
  auto release_factory = slot<unsigned (TRT_GUEST_ABI *)(void*)>(factory, 2);
  (void)release_factory(factory);

  printf("%s (%d failure%s)\n", g_failures == 0 ? "RESULT: ALL PASS" : "RESULT: FAILED",
         g_failures, g_failures == 1 ? "" : "s");
  return g_failures == 0 ? 0 : 1;
}