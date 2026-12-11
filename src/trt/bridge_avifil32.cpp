// tiramisu/src/trt/bridge_avifil32.cpp
// Video for Windows (avifil32.dll) for the guest.
//
// Ported from Wine dlls/avifil32 (api.c, avifile.c, getframe.c, tmpfile.c)
// at wine-mirror/wine commit 42c95e676ec8d00245af5839d39ba330dc6576d0
// (LGPL-2.1+), adapted to Tiramisu's bridge. See bridge_avifil32.h for the
// adaptation notes. Method names keep their Wine counterparts where the
// logic is a direct port (avi_load_file, avi_read_block, ...), so the Wine
// source stays a readable reference for each function.
//
// File layout (all in one translation unit, anonymous namespace):
//   1. constants + Win32 structs (AVIFILEINFO / AVISTREAMINFO / headers)
//   2. UTF-8 <-> UTF-16 helpers + guest-path -> host FILE*
//   3. RIFF chunk walking + chunk writer (replaces mmio)
//   4. extra-chunk store (file + stream level, AVIFile/StreamReadData)
//   5. IAVIFile / IAVIStream / IGetFrame / ITmpFile objects + vtables
//   6. parser (load file, load index, scan movi) + writer (save file/index)
//   7. flat API (AVIFileOpenA ... AVISaveOptionsFree)
//   8. trt_bridge_register_avifil32()
#include "bridge_avifil32.h"
#include "bridge_ole.h"
#include "trt.h"
#include "thunk.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef _WIN32
#  include <io.h>
#else
#  include <unistd.h>
#endif

extern "C" int trt_vfs_resolve_utf16_rw(const u16* guest_path, int for_write, char* out, size_t out_cap);
extern "C" int trt_vfs_ensure_parents(const char* host_path);

namespace {

static int avi_truncate_file(FILE* fp, u64 len) {
  if (fflush(fp) != 0) return -1;
#ifdef _WIN32
  return _chsize_s(_fileno(fp), (__int64)len) == 0 ? 0 : -1;
#else
  return ftruncate(fileno(fp), (off_t)len);
#endif
}

// ---- AVIERR codes (vfw.h MAKE_AVIERR: 0x80044000 + n) ----
constexpr i32 AVIERR_OK_ = 0;
constexpr i32 AVIERR_UNSUPPORTED_ = (i32)0x80044065u;
constexpr i32 AVIERR_BADFORMAT_ = (i32)0x80044066u;
constexpr i32 AVIERR_MEMORY_ = (i32)0x80044067u;
constexpr i32 AVIERR_BADPARAM_ = (i32)0x8004406Au;
constexpr i32 AVIERR_BADSIZE_ = (i32)0x8004406Bu;
constexpr i32 AVIERR_BADHANDLE_ = (i32)0x8004406Cu;
constexpr i32 AVIERR_FILEREAD_ = (i32)0x8004406Du;
constexpr i32 AVIERR_FILEWRITE_ = (i32)0x8004406Eu;
constexpr i32 AVIERR_FILEOPEN_ = (i32)0x8004406Fu;
constexpr i32 AVIERR_NOCOMPRESSOR_ = (i32)0x80044071u;
constexpr i32 AVIERR_READONLY_ = (i32)0x80044072u;
constexpr i32 AVIERR_NODATA_ = (i32)0x80044073u;
constexpr i32 AVIERR_BUFFERTOOSMALL_ = (i32)0x80044074u;
constexpr i32 AVIERR_ERROR_ = (i32)0x80044077u;

constexpr i32 S_OK_ = 0;
constexpr i32 S_FALSE_ = 1;
constexpr i32 E_NOINTERFACE_ = (i32)0x80004002u;
constexpr i32 E_INVALIDARG_ = (i32)0x80070057u;
constexpr i32 E_FAIL_ = (i32)0x80004005u;

// ---- FOURCCs ----
constexpr u32 avi_fcc(char a, char b, char c, char d) {
  return (u32)(u8)a | ((u32)(u8)b << 8) | ((u32)(u8)c << 16) | ((u32)(u8)d << 24);
}
constexpr u32 FCC_RIFF = avi_fcc('R', 'I', 'F', 'F');
constexpr u32 FCC_LIST = avi_fcc('L', 'I', 'S', 'T');
constexpr u32 FCC_AVI = avi_fcc('A', 'V', 'I', ' ');
constexpr u32 FCC_HDRL = avi_fcc('h', 'd', 'r', 'l');
constexpr u32 FCC_AVIH = avi_fcc('a', 'v', 'i', 'h');
constexpr u32 FCC_STRL = avi_fcc('s', 't', 'r', 'l');
constexpr u32 FCC_STRH = avi_fcc('s', 't', 'r', 'h');
constexpr u32 FCC_STRF = avi_fcc('s', 't', 'r', 'f');
constexpr u32 FCC_STRD = avi_fcc('s', 't', 'r', 'd');
constexpr u32 FCC_STRN = avi_fcc('s', 't', 'r', 'n');
constexpr u32 FCC_MOVI = avi_fcc('m', 'o', 'v', 'i');
constexpr u32 FCC_REC = avi_fcc('r', 'e', 'c', ' ');
constexpr u32 FCC_IDX1 = avi_fcc('i', 'd', 'x', '1');
constexpr u32 FCC_JUNK = avi_fcc('J', 'U', 'N', 'K');
constexpr u32 FCC_VIDS = avi_fcc('v', 'i', 'd', 's');
constexpr u32 FCC_AUDS = avi_fcc('a', 'u', 'd', 's');
constexpr u32 FCC_DIB = avi_fcc('D', 'I', 'B', ' ');
constexpr u32 FCC_NONE = avi_fcc('N', 'O', 'N', 'E');
// chunk id two-character codes (low 2 bytes of the ckid)
constexpr u32 TCC_DB = (u32)'d' | ((u32)'b' << 8);  // uncompressed video
constexpr u32 TCC_DC = (u32)'d' | ((u32)'c' << 8);  // compressed video
constexpr u32 TCC_WB = (u32)'w' | ((u32)'b' << 8);  // audio bytes

// Chunk id layout: low two bytes are the stream number as two ASCII hex
// digits ('00' = stream 0), high two bytes are the chunk type ('db'/'dc'/
// 'pc'/'wb'). Wine avifile.c ParseIndex parses the digits the same way.
static int avi_chunk_stream(u32 ckid) {
  u8 c0 = (u8)(ckid & 0xFF), c1 = (u8)((ckid >> 8) & 0xFF);
  if (c0 < '0' || c0 > '9' || c1 < '0' || c1 > '9') return -1;
  return (c0 - '0') * 10 + (c1 - '0');
}
static u32 avi_make_ckid(u32 stream, u32 code) {
  return (u32)('0' + stream / 10) | ((u32)('0' + stream % 10) << 8) | (code << 16);
}

// ---- flags ----
constexpr u32 AVIFILEINFO_HASINDEX = 0x10;
constexpr u32 AVIFILEINFO_ISINTERLEAVED = 0x100;
constexpr u32 AVIFILEINFO_TRUSTCKTYPE = 0x800;
constexpr u32 AVIFILECAPS_CANREAD = 1;
constexpr u32 AVIFILECAPS_CANWRITE = 2;
constexpr u32 AVISTREAMINFO_FORMATCHANGES = 0x10000;
constexpr u32 AVIIF_KEYFRAME = 0x10;
constexpr i32 FIND_NEXT = 0x1;
constexpr i32 FIND_PREV = 0x4;
constexpr i32 FIND_FROM_START = 0x8;
constexpr i32 FIND_TYPE = 0xF0;
constexpr i32 FIND_KEY = 0x10;
constexpr i32 FIND_ANY = 0x20;
constexpr i32 FIND_FORMAT = 0x40;
constexpr i32 FIND_RET = 0xF000;
constexpr i32 FIND_LENGTH = 0x1000;
constexpr i32 FIND_OFFSET = 0x2000;
constexpr i32 FIND_SIZE = 0x3000;
constexpr i32 FIND_INDEX = 0x4000;
constexpr u32 AVICOMPRESSF_VALID = 0x8;
constexpr u32 kBiRgb = 0;
constexpr u32 AVIGETFRAMEF_BESTDISPLAYFMT = 1;

constexpr u32 kOfWrite = 0x1;
constexpr u32 kOfReadWrite = 0x2;
constexpr u32 kOfCreate = 0x1000;

constexpr u32 MAX_AVI_STREAMS = 8;
constexpr u32 AVI_HEADERSIZE = 2048;

// ---- Win32 structs (exact Windows layout; static_asserts in the test) ----
struct avi_rect {
  i32 left, top, right, bottom;
};
struct avi_file_info_a {
  u32 max_bytes_per_sec, flags, caps, streams, suggested_buffer_size;
  u32 width, height, scale, rate, length, edit_count;
  char file_type[64];
};
struct avi_file_info_w {
  u32 max_bytes_per_sec, flags, caps, streams, suggested_buffer_size;
  u32 width, height, scale, rate, length, edit_count;
  u16 file_type[64];
};
struct avi_stream_info_a {
  u32 fcc_type, fcc_handler, flags, caps;
  u16 priority, language;
  u32 scale, rate, start, length, initial_frames, suggested_buffer_size;
  u32 quality, sample_size;
  avi_rect frame;
  u32 edit_count, format_change_count;
  char name[64];
};
struct avi_stream_info_w {
  u32 fcc_type, fcc_handler, flags, caps;
  u16 priority, language;
  u32 scale, rate, start, length, initial_frames, suggested_buffer_size;
  u32 quality, sample_size;
  avi_rect frame;
  u32 edit_count, format_change_count;
  u16 name[64];
};
struct avi_main_header {
  u32 micro_sec_per_frame, max_bytes_per_sec, padding_granularity, flags;
  u32 total_frames, initial_frames, streams, suggested_buffer_size;
  u32 width, height;
  u32 reserved[4];
};
struct avi_stream_header {
  u32 fcc_type, fcc_handler, flags;
  u16 priority, language;
  u32 initial_frames, scale, rate, start, length, suggested_buffer_size;
  u32 quality, sample_size;
  avi_rect frame;
};
struct avi_bitmap_info {
  u32 size;
  i32 width, height;
  u16 planes, bit_count;
  u32 compression, size_image;
  i32 x_pels_per_meter, y_pels_per_meter;
  u32 clr_used, clr_important;
};
struct __attribute__((packed)) avi_wave_format {
  u16 format_tag, channels;
  u32 samples_per_sec, avg_bytes_per_sec;
  u16 block_align, bits_per_sample, size;
};
struct avi_index_entry {
  u32 ckid, flags, offset, length;
};
struct avi_compress_options {
  u32 fcc_type, fcc_handler, key_frame_every, quality, bytes_per_sec, flags;
  void* format;
  u32 format_size;
  void* parms;
  u32 parms_size;
  u32 interleave_every;
};

// GUIDs (Data1, Data2, Data3, Data4[8]) — little-endian fields as stored.
struct avi_guid {
  u32 d1;
  u16 d2, d3;
  u8 d4[8];
};
constexpr avi_guid IID_IUNKNOWN_ = {0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr avi_guid IID_IAVIFILE_ = {0x00020020, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr avi_guid IID_IAVISTREAM_ = {0x00020021, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr avi_guid IID_IGETFRAME_ = {0x00020023, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr avi_guid IID_IPERSISTFILE_ = {0x0000010b, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr avi_guid CLSID_AVIFILE_ = {0x00020000, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static bool avi_guid_equal(const void* a, const avi_guid* b) {
  if (!a || !b) return false;
  return memcmp(a, b, sizeof(avi_guid)) == 0;
}

// ---- UTF-8 <-> UTF-16 (BMP only; game paths are ASCII in practice) ----
static size_t avi_utf8_to_u16(const char* s, u16* out, size_t cap) {
  if (!s || !out || cap == 0) return 0;
  size_t n = 0;
  while (*s && n + 1 < cap) {
    unsigned char c = (unsigned char)*s;
    u32 cp = 0;
    int extra = 0;
    if (c < 0x80) {
      cp = c;
      extra = 0;
    } else if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1F;
      extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0F;
      extra = 2;
    } else {
      cp = 0xFFFD;
      extra = 0;
      ++s;
    }
    for (int i = 0; i < extra; ++i) {
      unsigned char cc = (unsigned char)s[1 + i];
      if ((cc & 0xC0) != 0x80) {
        cp = 0xFFFD;
        extra = i;
        break;
      }
      cp = (cp << 6) | (cc & 0x3F);
    }
    s += 1 + extra;
    if (cp >= 0x10000) {
      if (n + 2 >= cap) break;
      cp -= 0x10000;
      out[n++] = (u16)(0xD800 + (cp >> 10));
      out[n++] = (u16)(0xDC00 + (cp & 0x3FF));
    } else {
      out[n++] = (u16)cp;
    }
  }
  out[n] = 0;
  return n;
}
static size_t avi_u16_to_utf8(const u16* s, char* out, size_t cap) {
  if (!s || !out || cap == 0) return 0;
  size_t n = 0;
  for (size_t i = 0; s[i] && n + 1 < cap; ++i) {
    u32 cp = s[i];
    if (cp >= 0xD800 && cp < 0xDC00 && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00);
      ++i;
    }
    if (cp < 0x80) {
      out[n++] = (char)cp;
    } else if (cp < 0x800) {
      if (n + 2 >= cap) break;
      out[n++] = (char)(0xC0 | (cp >> 6));
      out[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      if (n + 3 >= cap) break;
      out[n++] = (char)(0xE0 | (cp >> 12));
      out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      out[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
      if (n + 4 >= cap) break;
      out[n++] = (char)(0xF0 | (cp >> 18));
      out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
      out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      out[n++] = (char)(0x80 | (cp & 0x3F));
    }
  }
  out[n] = 0;
  return n;
}

// Resolve a guest path (UTF-8 or UTF-16) to a host path. Returns true on
// success. Mirrors bridge_msvcrt.cpp resolve_guest_path.
static bool avi_resolve_guest_path(const char* p8, const u16* p16, bool for_write,
                                   char* host_out, size_t cap) {
  u16 wbuf[512];
  if (p16) {
    if (trt_vfs_resolve_utf16_rw(p16, for_write ? 1 : 0, host_out, cap) == 0) return true;
    avi_u16_to_utf8(p16, host_out, cap);
    return false;
  }
  if (!p8) return false;
  avi_utf8_to_u16(p8, wbuf, 512);
  if (trt_vfs_resolve_utf16_rw(wbuf, for_write ? 1 : 0, host_out, cap) == 0) return true;
  snprintf(host_out, cap, "%s", p8);
  return false;
}

// Open the host file for a guest AVI path. Mode: "rb" / "r+b" / "w+b".
// Returns the FILE* or nullptr (and errno-style AVIERR via the caller).
static FILE* avi_open_host_file(const char* p8, const u16* p16, const char* mode, bool for_write) {
  char host[1024];
  avi_resolve_guest_path(p8, p16, for_write, host, sizeof(host));
  if (for_write) trt_vfs_ensure_parents(host);
  return fopen(host, mode);
}

// ---- RIFF chunk layer (replaces mmio) ----
struct avi_chunk_hdr {
  u32 id;
  u32 size;
  u64 data_off;  // file offset of the chunk data (after the 8-byte header)
};
static bool avi_read_u32le(FILE* f, u32* out) {
  u8 b[4];
  if (fread(b, 1, 4, f) != 4) return false;
  *out = (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
  return true;
}
static void avi_write_u32le(FILE* f, u32 v) {
  u8 b[4] = {(u8)(v & 0xFF), (u8)((v >> 8) & 0xFF), (u8)((v >> 16) & 0xFF), (u8)((v >> 24) & 0xFF)};
  fwrite(b, 1, 4, f);
}
// Read a chunk header at the current position. Returns false on EOF/error.
static bool avi_read_chunk_hdr(FILE* f, avi_chunk_hdr* hdr) {
  u64 pos = (u64)ftell(f);
  u32 id = 0, size = 0;
  if (!avi_read_u32le(f, &id) || !avi_read_u32le(f, &size)) return false;
  hdr->id = id;
  hdr->size = size;
  hdr->data_off = pos + 8;
  return true;
}
// End offset of a chunk's data, including the pad byte for odd sizes.
static u64 avi_chunk_end(const avi_chunk_hdr* hdr) {
  return hdr->data_off + hdr->size + (hdr->size & 1u);
}
// Find a chunk inside [start, end): walks chunk headers, skipping unknown
// ones. want_id == 0 matches any chunk; want_type != 0 requires a LIST
// chunk whose type equals want_type. On success fills hdr (data_off points
// at the chunk data, or at the LIST type for LIST chunks) and returns true.
static bool avi_find_chunk(FILE* f, u64 start, u64 end, u32 want_id, u32 want_type,
                           avi_chunk_hdr* hdr) {
  if (fseek(f, (long)start, SEEK_SET) != 0) return false;
  while ((u64)ftell(f) + 8 <= end) {
    avi_chunk_hdr h;
    if (!avi_read_chunk_hdr(f, &h)) return false;
    u64 chunk_end = avi_chunk_end(&h);
    if (chunk_end > end) {
      // A chunk claiming to run past its parent: stop, do not trust it.
      return false;
    }
    bool match = (want_id == 0 || h.id == want_id);
    if (match && want_type != 0) {
      if (h.id != FCC_LIST) match = false;
      else {
        u32 type = 0;
        if (!avi_read_u32le(f, &type)) return false;
        match = (type == want_type);
      }
    }
    if (match) {
      *hdr = h;
      return true;
    }
    if (fseek(f, (long)chunk_end, SEEK_SET) != 0) return false;
  }
  return false;
}
// Begin a chunk for writing: writes id + 0 size, returns the file offset of
// the size field so avi_end_chunk can patch it. For LIST chunks pass
// is_list=true and type (writes 'LIST' + 0 + type).
static u64 avi_begin_chunk(FILE* f, u32 id, bool is_list, u32 type) {
  (void)is_list;
  avi_write_u32le(f, id);
  u64 size_off = (u64)ftell(f);
  avi_write_u32le(f, 0);
  if (id == FCC_LIST) avi_write_u32le(f, type);
  return size_off;
}
// Finish a chunk started by avi_begin_chunk: patch the size field with the
// bytes written since the data start, pad to even, leave the file positioned
// after the chunk.
static bool avi_end_chunk(FILE* f, u64 size_off) {
  u64 end = (u64)ftell(f);
  u64 data_start = size_off + 4;
  u64 size = end - data_start;
  if (fseek(f, (long)size_off, SEEK_SET) != 0) return false;
  avi_write_u32le(f, (u32)size);
  if (fseek(f, (long)end, SEEK_SET) != 0) return false;
  if (size & 1u) {
    u8 pad = 0;
    if (fwrite(&pad, 1, 1, f) != 1) return false;
  }
  return true;
}

// ---- extra chunks (AVIFile/StreamReadData/WriteData; Wine extrachunk.c) ----
struct avi_extra {
  u32 id;
  std::vector<u8> data;  // chunk payload only (no header)
};
static i32 avi_extra_read(const std::vector<avi_extra>* extras, u32 fcc, void* lp, i32* size) {
  if (!size) return AVIERR_BADPARAM_;
  for (const auto& e : *extras) {
    if (e.id != fcc) continue;
    if (!lp || *size <= 0) {
      *size = (i32)e.data.size();
      return AVIERR_OK_;
    }
    size_t n = e.data.size() < (size_t)*size ? e.data.size() : (size_t)*size;
    memcpy(lp, e.data.data(), n);
    if ((i32)e.data.size() > *size) {
      *size = (i32)e.data.size();
      return AVIERR_BUFFERTOOSMALL_;
    }
    *size = (i32)e.data.size();
    return AVIERR_OK_;
  }
  return AVIERR_NODATA_;
}
static i32 avi_extra_write(std::vector<avi_extra>* extras, u32 fcc, const void* lp, i32 size) {
  if (!lp) return AVIERR_BADPARAM_;
  if (size < 0) return AVIERR_BADSIZE_;
  for (auto& e : *extras) {
    if (e.id == fcc) {
      e.data.assign((const u8*)lp, (const u8*)lp + size);
      return AVIERR_OK_;
    }
  }
  avi_extra e;
  e.id = fcc;
  e.data.assign((const u8*)lp, (const u8*)lp + size);
  extras->push_back(std::move(e));
  return AVIERR_OK_;
}
// Read a whole chunk (header + payload) into the extra store.
static bool avi_extra_read_chunk(FILE* f, const avi_chunk_hdr* hdr, std::vector<avi_extra>* extras) {
  if (fseek(f, (long)hdr->data_off, SEEK_SET) != 0) return false;
  avi_extra e;
  e.id = hdr->id;
  e.data.resize(hdr->size);
  if (hdr->size > 0 && fread(e.data.data(), 1, hdr->size, f) != hdr->size) return false;
  extras->push_back(std::move(e));
  return true;
}


// ---- objects ----
struct avi_file_impl;
struct avi_stream_impl;
struct avi_getframe_impl;

struct avi_iface {
  const void** vtbl;
};

struct avi_file_impl {
  avi_iface unk;      // IUnknown (offset 0)
  avi_iface file;     // IAVIFile
  avi_iface persist;  // IPersistFile
  i32 ref;
  FILE* f;
  u16* filename;      // guest path (UTF-16), owned
  u32 mode;           // OF_* bits from AVIFileOpen
  bool dirty;
  avi_file_info_w finfo;
  avi_stream_impl* streams[MAX_AVI_STREAMS];
  std::vector<avi_extra> fileextra;
  u32 movi_pos;       // file offset of the 'movi' LIST type field
  u32 movi_data_start;  // file offset where the first movi frame chunk goes
  u32 next_frame_pos; // file offset where the next frame chunk goes
  u32 initial_frames;
  // Interleaved-record bookkeeping (EndRecord).
  bool record_open;
  u64 record_size_off;  // file offset of the open 'rec ' LIST size field
  u32 record_data_off;  // file offset of the open 'rec ' LIST data
  avi_index_entry* records;
  u32 n_records, cap_records;
};

struct avi_stream_impl {
  avi_iface iface;  // IAVIStream (offset 0)
  i32 ref;
  avi_file_impl* file;  // parent (never null for file streams)
  u32 nstream;
  avi_stream_info_w info;
  void* format;
  u32 format_size;
  void* handler_data;
  u32 handler_data_size;
  std::vector<avi_extra> extra;
  avi_index_entry* frames;
  u32 frames_cap;
  i32 last_frame;  // -1 when empty
  avi_index_entry* fmt_changes;
  u32 fmt_changes_cap;
  u8* buffer;       // read cache (chunk header + payload)
  u32 buffer_size;
  u32 current_frame;  // frame cached in buffer, or ~0u
};

struct avi_getframe_impl {
  avi_iface iface;  // IGetFrame (offset 0)
  i32 ref;
  avi_stream_impl* stream;  // AddRef'd
  bool fixed_stream;
  u8* in_format;    // BITMAPINFOHEADER + input buffer in one allocation
  u32 in_format_size;
  u8* in_buffer;
  u32 in_buffer_size;
  i32 current_frame;
  u8* out_format;   // may alias in_format for the kBiRgb passthrough
  u8* out_buffer;
  bool resize;
  u32 x, y, dx, dy;
  bool format_changes;
  u32 format_change_count;
  u32 edit_count;
};

struct avi_tmpfile_impl {
  avi_iface iface;  // IAVIFile (offset 0)
  i32 ref;
  avi_file_info_w finfo;
  avi_stream_impl** streams;  // borrowed, AddRef'd
  u32 nstreams;
};

#define AVI_FILE_FROM_UNK(p) ((avi_file_impl*)((char*)(p) - offsetof(avi_file_impl, unk)))
#define AVI_FILE_FROM_FILE(p) ((avi_file_impl*)((char*)(p) - offsetof(avi_file_impl, file)))
#define AVI_FILE_FROM_PERSIST(p) ((avi_file_impl*)((char*)(p) - offsetof(avi_file_impl, persist)))
#define AVI_STREAM_FROM_IFACE(p) ((avi_stream_impl*)(p))
#define AVI_GETFRAME_FROM_IFACE(p) ((avi_getframe_impl*)(p))
#define AVI_TMPFILE_FROM_IFACE(p) ((avi_tmpfile_impl*)(p))

static inline u32 avi_addref(i32* ref) {
  return (u32)++(*ref);
}
static inline u32 avi_release_ref(i32* ref) {
  if (*ref <= 0) return 0;
  return (u32)--(*ref);
}

// ---- forward declarations (defined in sections 5-6) ----
static i32 avi_load_file(avi_file_impl* f);
static i32 avi_save_file(avi_file_impl* f);
static void avi_update_info(avi_file_impl* f);
static u32 avi_search_stream(avi_file_impl* f, u32 fcc, i32 skip);
static void avi_construct_stream(avi_file_impl* f, u32 nr, const avi_stream_info_w* asi);
static void avi_destruct_stream(avi_stream_impl* s);
static avi_file_impl* avi_create_file_impl(void);
static void avi_file_destroy(avi_file_impl* f);
static i32 avi_stream_info_w_from_a(const avi_stream_info_a* a, avi_stream_info_w* w);
static i32 avi_stream_info_a_from_w(const avi_stream_info_w* w, avi_stream_info_a* a);
static i32 avi_stream_read_samples(avi_stream_impl* s, i32 start, i32 samples, void* buffer,
                                   i32 buffersize, i32* bytesread, i32* samplesread);
static i32 avi_stream_write_samples(avi_stream_impl* s, i32 start, i32 samples, const void* buffer,
                                    i32 buffersize, u32 flags, i32* sampwritten, i32* byteswritten);
static avi_getframe_impl* avi_create_getframe(avi_stream_impl* s);
static i32 avi_getframe_set_format(avi_getframe_impl* g, const avi_bitmap_info* wanted,
                                   void* bits, i32 x, i32 y, i32 dx, i32 dy);

// ---- IUnknown on the file object (shared by all three interfaces) ----
static i32 TRT_GUEST_ABI avi_file_qi(void* self, const void* riid, void** out);
static u32 TRT_GUEST_ABI avi_file_addref(void* self);
static u32 TRT_GUEST_ABI avi_file_release(void* self);
static i32 TRT_GUEST_ABI avi_file_qi(void* self, const void* riid, void** out) {
  avi_file_impl* f = AVI_FILE_FROM_UNK(self);
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (avi_guid_equal(riid, &IID_IUNKNOWN_)) {
    *out = &f->unk;
  } else if (avi_guid_equal(riid, &IID_IAVIFILE_)) {
    *out = &f->file;
  } else if (avi_guid_equal(riid, &IID_IPERSISTFILE_)) {
    *out = &f->persist;
  } else {
    return E_NOINTERFACE_;
  }
  avi_file_addref(&f->unk);
  return S_OK_;
}
static u32 TRT_GUEST_ABI avi_file_addref(void* self) {
  avi_file_impl* f = AVI_FILE_FROM_UNK(self);
  return avi_addref(&f->ref);
}
static u32 TRT_GUEST_ABI avi_file_release(void* self) {
  avi_file_impl* f = AVI_FILE_FROM_UNK(self);
  u32 ref = avi_release_ref(&f->ref);
  if (ref == 0) avi_file_destroy(f);
  return ref;
}
// The IAVIFile / IPersistFile interfaces delegate refcounting to the inner
// IUnknown, exactly as Wine does (outer_unk == inner here: no aggregation).
static i32 TRT_GUEST_ABI avi_file_iface_qi(void* self, const void* riid, void** out) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  return avi_file_qi(&f->unk, riid, out);
}
static u32 TRT_GUEST_ABI avi_file_iface_addref(void* self) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  return avi_file_addref(&f->unk);
}
static u32 TRT_GUEST_ABI avi_file_iface_release(void* self) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  return avi_file_release(&f->unk);
}
static i32 TRT_GUEST_ABI avi_persist_qi(void* self, const void* riid, void** out) {
  avi_file_impl* f = AVI_FILE_FROM_PERSIST(self);
  return avi_file_qi(&f->unk, riid, out);
}
static u32 TRT_GUEST_ABI avi_persist_addref(void* self) {
  avi_file_impl* f = AVI_FILE_FROM_PERSIST(self);
  return avi_file_addref(&f->unk);
}
static u32 TRT_GUEST_ABI avi_persist_release(void* self) {
  avi_file_impl* f = AVI_FILE_FROM_PERSIST(self);
  return avi_file_release(&f->unk);
}

static void avi_file_destroy(avi_file_impl* f) {
  if (!f) return;
  if (f->dirty && f->f) avi_save_file(f);
  for (u32 i = 0; i < f->finfo.streams && i < MAX_AVI_STREAMS; ++i) {
    if (f->streams[i]) {
      avi_stream_impl* s = f->streams[i];
      f->streams[i] = nullptr;
      avi_destruct_stream(s);
      free(s);
    }
  }
  free(f->records);
  free(f->filename);
  if (f->f) fclose(f->f);
  free(f);
}

static avi_file_impl* avi_create_file_impl(void) {
  avi_file_impl* f = (avi_file_impl*)calloc(1, sizeof(avi_file_impl));
  if (!f) return nullptr;
  f->ref = 1;
  return f;
}

// ---- IAVIFile methods (Wine avifile.c IAVIFile_fn*) ----
static i32 TRT_GUEST_ABI avi_file_info(void* self, avi_file_info_w* afi, i32 size) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  if (!afi) return AVIERR_BADPARAM_;
  if (size < 0) return AVIERR_BADSIZE_;
  avi_update_info(f);
  size_t n = (size_t)size < sizeof(f->finfo) ? (size_t)size : sizeof(f->finfo);
  memcpy(afi, &f->finfo, n);
  if ((u32)size < sizeof(f->finfo)) return AVIERR_BUFFERTOOSMALL_;
  return AVIERR_OK_;
}
static i32 TRT_GUEST_ABI avi_file_get_stream(void* self, void** avis, u32 fcc_type, i32 lparam) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  if (!avis || lparam < 0) return AVIERR_BADPARAM_;
  u32 n = avi_search_stream(f, fcc_type, lparam);
  if (n < f->finfo.streams && f->streams[n]) {
    *avis = &f->streams[n]->iface;
    avi_addref(&f->streams[n]->ref);
    // Keep the parent alive while a stream is out (Wine AddRef on first ref).
    if (f->streams[n]->ref == 1) avi_file_addref(&f->unk);
    return AVIERR_OK_;
  }
  *avis = nullptr;
  return AVIERR_NODATA_;
}
static i32 TRT_GUEST_ABI avi_file_create_stream(void* self, void** avis, const avi_stream_info_w* asi) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  if (!avis || !asi) return AVIERR_BADPARAM_;
  *avis = nullptr;
  if ((f->mode & kOfReadWrite) == 0 && (f->mode & kOfWrite) == 0) return AVIERR_READONLY_;
  u32 n = f->finfo.streams;
  if (n >= MAX_AVI_STREAMS) return AVIERR_UNSUPPORTED_;
  if (asi->fcc_type == 0 || asi->scale == 0 || asi->rate == 0) return AVIERR_BADFORMAT_;
  avi_stream_impl* s = (avi_stream_impl*)calloc(1, sizeof(avi_stream_impl));
  if (!s) return AVIERR_MEMORY_;
  f->streams[n] = s;
  avi_construct_stream(f, n, asi);
  f->finfo.streams++;
  f->dirty = true;
  avi_update_info(f);
  *avis = &s->iface;
  avi_addref(&s->ref);
  avi_file_addref(&f->unk);
  return AVIERR_OK_;
}
static i32 TRT_GUEST_ABI avi_file_write_data(void* self, u32 fcc, const void* lp, i32 size) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  if (!lp) return AVIERR_BADPARAM_;
  if (size < 0) return AVIERR_BADSIZE_;
  if ((f->mode & kOfReadWrite) == 0 && (f->mode & kOfWrite) == 0) return AVIERR_READONLY_;
  f->dirty = true;
  return avi_extra_write(&f->fileextra, fcc, lp, size);
}
static i32 TRT_GUEST_ABI avi_file_read_data(void* self, u32 fcc, void* lp, i32* size) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  return avi_extra_read(&f->fileextra, fcc, lp, size);
}
static i32 TRT_GUEST_ABI avi_file_end_record(void* self);
static i32 TRT_GUEST_ABI avi_file_delete_stream(void* self, u32 fcc_type, i32 lparam) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  if (lparam < 0) return AVIERR_BADPARAM_;
  if ((f->mode & kOfReadWrite) == 0 && (f->mode & kOfWrite) == 0) return AVIERR_READONLY_;
  u32 n = avi_search_stream(f, fcc_type, lparam);
  if (n < f->finfo.streams && f->streams[n]) {
    avi_stream_impl* s = f->streams[n];
    avi_destruct_stream(s);
    free(s);
    f->finfo.streams--;
    if (n < f->finfo.streams) {
      memmove(&f->streams[n], &f->streams[n + 1],
              (f->finfo.streams - n) * sizeof(f->streams[0]));
    }
    f->streams[f->finfo.streams] = nullptr;
    f->dirty = true;
    return AVIERR_OK_;
  }
  return AVIERR_NODATA_;
}

// ---- IPersistFile methods (Wine avifile.c IPersistFile_fn*) ----
static i32 TRT_GUEST_ABI avi_persist_get_class_id(void* self, void* clsid) {
  (void)self;
  if (!clsid) return AVIERR_BADPARAM_;
  memcpy(clsid, &CLSID_AVIFILE_, sizeof(avi_guid));
  return AVIERR_OK_;
}
static i32 TRT_GUEST_ABI avi_persist_is_dirty(void* self) {
  avi_file_impl* f = AVI_FILE_FROM_PERSIST(self);
  return f->dirty ? S_OK_ : S_FALSE_;
}
static i32 TRT_GUEST_ABI avi_persist_load(void* self, const u16* name, u32 mode);
static i32 TRT_GUEST_ABI avi_persist_save(void* self, const u16* name, i32 remember) {
  (void)self;
  (void)name;
  (void)remember;
  // Writes go directly to disk, so there is nothing to do.
  return AVIERR_OK_;
}
static i32 TRT_GUEST_ABI avi_persist_save_completed(void* self, const u16* name) {
  (void)self;
  (void)name;
  return AVIERR_OK_;
}
static i32 TRT_GUEST_ABI avi_persist_get_cur_file(void* self, u16** out) {
  avi_file_impl* f = AVI_FILE_FROM_PERSIST(self);
  if (!out) return AVIERR_BADPARAM_;
  *out = nullptr;
  if (f->filename) {
    size_t len = 0;
    while (f->filename[len]) ++len;
    u16* copy = (u16*)malloc((len + 1) * sizeof(u16));
    if (!copy) return AVIERR_MEMORY_;
    memcpy(copy, f->filename, (len + 1) * sizeof(u16));
    *out = copy;
  }
  return AVIERR_OK_;
}

static const void* k_avi_unk_vtbl[] = {
    (const void*)&avi_file_qi,
    (const void*)&avi_file_addref,
    (const void*)&avi_file_release,
};
static const void* k_avi_file_vtbl[] = {
    (const void*)&avi_file_iface_qi,
    (const void*)&avi_file_iface_addref,
    (const void*)&avi_file_iface_release,
    (const void*)&avi_file_info,
    (const void*)&avi_file_get_stream,
    (const void*)&avi_file_create_stream,
    (const void*)&avi_file_write_data,
    (const void*)&avi_file_read_data,
    (const void*)&avi_file_end_record,
    (const void*)&avi_file_delete_stream,
};
static const void* k_avi_persist_vtbl[] = {
    (const void*)&avi_persist_qi,
    (const void*)&avi_persist_addref,
    (const void*)&avi_persist_release,
    (const void*)&avi_persist_get_class_id,
    (const void*)&avi_persist_is_dirty,
    (const void*)&avi_persist_load,
    (const void*)&avi_persist_save,
    (const void*)&avi_persist_save_completed,
    (const void*)&avi_persist_get_cur_file,
};


// ---- IAVIStream methods (Wine avifile.c IAVIStream_fn*) ----
static i32 TRT_GUEST_ABI avi_stream_qi(void* self, const void* riid, void** out) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (avi_guid_equal(riid, &IID_IUNKNOWN_) || avi_guid_equal(riid, &IID_IAVISTREAM_)) {
    *out = self;
    avi_addref(&s->ref);
    if (s->ref == 1 && s->file) avi_file_addref(&s->file->unk);
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
static u32 TRT_GUEST_ABI avi_stream_addref(void* self) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  u32 ref = avi_addref(&s->ref);
  if (ref == 1 && s->file) avi_file_addref(&s->file->unk);
  return ref;
}
static u32 TRT_GUEST_ABI avi_stream_release(void* self) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  u32 ref = avi_release_ref(&s->ref);
  // The file owns the stream object and frees it on its own destruction;
  // releasing here only drops the parent reference (Wine behaviour).
  if (ref == 0 && s->file) avi_file_release(&s->file->unk);
  return ref;
}
static i32 TRT_GUEST_ABI avi_stream_create(void* self, i32 lparam1, i32 lparam2) {
  (void)self;
  (void)lparam1;
  (void)lparam2;
  // A stream object created standalone needs an AVIFile; Wine returns
  // AVIERR_UNSUPPORTED here too.
  return AVIERR_UNSUPPORTED_;
}
static i32 TRT_GUEST_ABI avi_stream_info(void* self, avi_stream_info_w* psi, i32 size) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  if (!psi) return AVIERR_BADPARAM_;
  if (size < 0) return AVIERR_BADSIZE_;
  size_t n = (size_t)size < sizeof(s->info) ? (size_t)size : sizeof(s->info);
  memcpy(psi, &s->info, n);
  if ((u32)size < sizeof(s->info)) return AVIERR_BUFFERTOOSMALL_;
  return AVIERR_OK_;
}
static void avi_samples_to_block(avi_stream_impl* s, i32* pos, i32* offset);
static i32 TRT_GUEST_ABI avi_stream_find_sample(void* self, i32 pos, i32 flags) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  i32 offset = 0;
  if (flags & FIND_FROM_START) {
    pos = (i32)s->info.start;
    flags &= ~(FIND_FROM_START | FIND_PREV);
    flags |= FIND_NEXT;
  }
  if (s->info.sample_size != 0) avi_samples_to_block(s, &pos, &offset);
  if (flags & FIND_TYPE) {
    if (flags & FIND_KEY) {
      while (pos >= 0 && pos <= s->last_frame) {
        if (s->frames[pos].flags & AVIIF_KEYFRAME) goto found;
        if (flags & FIND_NEXT) ++pos;
        else --pos;
      }
    } else if (flags & FIND_ANY) {
      while (pos >= 0 && pos <= s->last_frame) {
        if (s->frames[pos].length > 0) goto found;
        if (flags & FIND_NEXT) ++pos;
        else --pos;
      }
    } else if ((flags & FIND_FORMAT) && s->fmt_changes && s->info.fcc_type == FCC_VIDS) {
      if (flags & FIND_NEXT) {
        for (u32 n = 0; n < s->info.format_change_count; ++n) {
          if ((i32)s->fmt_changes[n].ckid >= pos) {
            pos = (i32)s->fmt_changes[n].ckid;
            goto found;
          }
        }
      } else {
        // Wine starts this loop at dwFormatChangeCount (one past the last
        // entry); that reads uninitialised memory, so start at count-1.
        for (i32 n = (i32)s->info.format_change_count - 1; n >= 0; --n) {
          if ((i32)s->fmt_changes[n].ckid <= pos) {
            pos = (i32)s->fmt_changes[n].ckid;
            goto found;
          }
        }
        if (pos > (i32)s->info.start) return 0;
      }
    }
    return -1;
  }
found:
  if (pos < (i32)s->info.start) return -1;
  if (pos > s->last_frame) return -1;
  switch (flags & FIND_RET) {
    case FIND_LENGTH:
      pos = (i32)s->frames[pos].length;
      break;
    case FIND_OFFSET:
      pos = (i32)(s->frames[pos].offset + 2 * sizeof(u32) + (u32)offset * s->info.sample_size);
      break;
    case FIND_SIZE:
      pos = s->info.sample_size ? (i32)s->info.sample_size : 1;
      break;
    case FIND_INDEX:
      // Wine: FIND_INDEX is not supported either.
      break;
    default:
      break;
  }
  return pos;
}
static i32 TRT_GUEST_ABI avi_stream_read_format(void* self, i32 pos, void* format, i32* formatsize) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  if (!formatsize) return AVIERR_BADPARAM_;
  if (!format || *formatsize <= 0) {
    *formatsize = (i32)s->format_size;
    return AVIERR_OK_;
  }
  size_t n = (size_t)*formatsize < (size_t)s->format_size ? (size_t)*formatsize : (size_t)s->format_size;
  memcpy(format, s->format, n);
  if ((u32)*formatsize < s->format_size) {
    *formatsize = (i32)s->format_size;
    return AVIERR_BUFFERTOOSMALL_;
  }
  // Wine notes formatchanges are not read in here; the initial format is
  // what a game gets, same as Wine's current behaviour.
  (void)pos;
  *formatsize = (i32)s->format_size;
  return AVIERR_OK_;
}
static i32 avi_stream_set_format_impl(avi_stream_impl* s, i32 pos, const void* format, i32 formatsize);
static i32 TRT_GUEST_ABI avi_stream_set_format(void* self, i32 pos, const void* format, i32 formatsize) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  return avi_stream_set_format_impl(s, pos, format, formatsize);
}
static i32 TRT_GUEST_ABI avi_stream_read(void* self, i32 start, i32 samples, void* buffer,
                                         i32 buffersize, i32* bytesread, i32* samplesread) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  return avi_stream_read_samples(s, start, samples, buffer, buffersize, bytesread, samplesread);
}
static i32 TRT_GUEST_ABI avi_stream_write(void* self, i32 start, i32 samples, const void* buffer,
                                          i32 buffersize, u32 flags, i32* sampwritten, i32* byteswritten) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  return avi_stream_write_samples(s, start, samples, buffer, buffersize, flags, sampwritten, byteswritten);
}
static i32 TRT_GUEST_ABI avi_stream_delete(void* self, i32 start, i32 samples) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  // Wine: Delete is a FIXME stub returning AVIERR_UNSUPPORTED after the
  // same parameter and permission checks. Ported as-is.
  if (start < 0 || samples < 0) return AVIERR_BADPARAM_;
  if (start + samples < (i32)s->info.start) return AVIERR_OK_;
  if (start > (i32)s->info.length) return AVIERR_OK_;
  if (s->file && ((s->file->mode & kOfReadWrite) == 0 && (s->file->mode & kOfWrite) == 0))
    return AVIERR_READONLY_;
  return AVIERR_UNSUPPORTED_;
}
static i32 TRT_GUEST_ABI avi_stream_read_data(void* self, u32 fcc, void* lp, i32* lpread) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  if (fcc == avi_fcc('s', 't', 'r', 'd')) {  // ckidSTREAMHANDLERDATA
    if (s->handler_data && s->handler_data_size > 0) {
      if (!lp || !lpread || *lpread <= 0) {
        if (lpread) *lpread = (i32)s->handler_data_size;
        return AVIERR_OK_;
      }
      size_t n = s->handler_data_size < (u32)*lpread ? s->handler_data_size : (u32)*lpread;
      memcpy(lp, s->handler_data, n);
      if ((i32)s->handler_data_size > *lpread) {
        *lpread = (i32)s->handler_data_size;
        return AVIERR_BUFFERTOOSMALL_;
      }
      return AVIERR_OK_;
    }
    return AVIERR_NODATA_;
  }
  return avi_extra_read(&s->extra, fcc, lp, lpread);
}
static i32 TRT_GUEST_ABI avi_stream_write_data(void* self, u32 fcc, const void* lp, i32 size);
static i32 TRT_GUEST_ABI avi_stream_set_info(void* self, avi_stream_info_w* info, i32 infolen) {
  (void)self;
  (void)info;
  (void)infolen;
  // Wine: SetInfo is a stub returning E_FAIL. Ported as-is.
  return E_FAIL_;
}

static const void* k_avi_stream_vtbl[] = {
    (const void*)&avi_stream_qi,
    (const void*)&avi_stream_addref,
    (const void*)&avi_stream_release,
    (const void*)&avi_stream_create,
    (const void*)&avi_stream_info,
    (const void*)&avi_stream_find_sample,
    (const void*)&avi_stream_read_format,
    (const void*)&avi_stream_set_format,
    (const void*)&avi_stream_read,
    (const void*)&avi_stream_write,
    (const void*)&avi_stream_delete,
    (const void*)&avi_stream_read_data,
    (const void*)&avi_stream_write_data,
    (const void*)&avi_stream_set_info,
};

// ---- IGetFrame methods (Wine getframe.c) ----
// No decompressor exists on the console, so SetFormat succeeds only for the
// kBiRgb passthrough (the common case: AVIStreamGetFrameOpen(stream, NULL)
// on an uncompressed video stream). Compressed video fails SetFormat with
// AVIERR_NOCOMPRESSOR and AVIStreamGetFrameOpen returns NULL — exactly
// Wine's behaviour when ICLocate finds no decompressor.
static bool avi_getframe_stream_is_video(avi_getframe_impl* g) {
  return g->stream && g->stream->info.fcc_type == FCC_VIDS;
}
static i32 TRT_GUEST_ABI avi_getframe_qi(void* self, const void* riid, void** out) {
  avi_getframe_impl* g = AVI_GETFRAME_FROM_IFACE(self);
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (avi_guid_equal(riid, &IID_IUNKNOWN_) || avi_guid_equal(riid, &IID_IGETFRAME_)) {
    *out = self;
    avi_addref(&g->ref);
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
static u32 TRT_GUEST_ABI avi_getframe_addref(void* self) {
  avi_getframe_impl* g = AVI_GETFRAME_FROM_IFACE(self);
  return avi_addref(&g->ref);
}
static void avi_getframe_close(avi_getframe_impl* g) {
  if (g->out_format && g->out_format != g->in_format) free(g->out_format);
  g->out_format = nullptr;
  g->out_buffer = nullptr;
  free(g->in_format);
  g->in_format = nullptr;
  g->in_buffer = nullptr;
}
static u32 TRT_GUEST_ABI avi_getframe_release(void* self) {
  avi_getframe_impl* g = AVI_GETFRAME_FROM_IFACE(self);
  u32 ref = avi_release_ref(&g->ref);
  if (ref == 0) {
    avi_getframe_close(g);
    if (g->stream) {
      avi_stream_release(&g->stream->iface);
      g->stream = nullptr;
    }
    free(g);
  }
  return ref;
}
static void* TRT_GUEST_ABI avi_getframe_get_frame(void* self, i32 pos) {
  avi_getframe_impl* g = AVI_GETFRAME_FROM_IFACE(self);
  if (pos < 0) return nullptr;
  if (!g->stream || !g->in_format) return nullptr;
  if (!g->fixed_stream) {
    avi_stream_info_w info;
    i32 hr = avi_stream_info(&g->stream->iface, &info, (i32)sizeof(info));
    if (hr == AVIERR_OK_) {
      if (info.edit_count != g->edit_count) {
        g->edit_count = info.edit_count;
        g->current_frame = -1;
      }
      if (info.format_change_count != g->format_change_count) {
        // Stream format changed: re-run SetFormat. Without a decompressor
        // the only outcome is the passthrough, which SetFormat re-does.
        if (g->out_format) {
          avi_bitmap_info saved = *(avi_bitmap_info*)g->out_format;
          avi_getframe_close(g);
          if (avi_getframe_set_format(g, &saved, nullptr, 0, 0, -1, -1) != AVIERR_OK_) {
            if (avi_getframe_set_format(g, nullptr, nullptr, 0, 0, -1, -1) != AVIERR_OK_)
              return nullptr;
          }
        } else if (avi_getframe_set_format(g, nullptr, nullptr, 0, 0, -1, -1) != AVIERR_OK_) {
          return nullptr;
        }
      }
    }
  }
  if (pos != g->current_frame) {
    i32 next = avi_stream_find_sample(&g->stream->iface, pos, FIND_KEY | FIND_PREV);
    if (next == -1) return nullptr;
    if (next <= g->current_frame && g->current_frame < pos) next = g->current_frame + 1;
    for (; next <= pos; ++next) {
      if (g->format_changes) {
        i32 fmt_size = (i32)g->in_format_size;
        avi_stream_read_format(&g->stream->iface, next, g->in_format, &fmt_size);
      }
      i32 read_bytes = 0, read_samples = 0;
      for (;;) {
        i32 hr = avi_stream_read_samples(g->stream, next, 1, g->in_buffer, (i32)g->in_buffer_size,
                                         &read_bytes, &read_samples);
        if (hr == AVIERR_OK_) break;
        // Buffer too small? Ask for the needed size and grow.
        i32 need = avi_stream_find_sample(&g->stream->iface, next, FIND_LENGTH);
        if (need <= 0) return nullptr;
        if ((i32)g->in_buffer_size >= need) break;
        u32 new_size = g->in_format_size + (u32)need;
        u8* grown = (u8*)realloc(g->in_format, new_size);
        if (!grown) return nullptr;
        g->in_format = grown;
        g->in_buffer = g->in_format + g->in_format_size;
        g->in_buffer_size = (u32)need;
      }
      if (read_samples != 1) return nullptr;
      if (read_bytes != 0) {
        ((avi_bitmap_info*)g->in_format)->size_image = (u32)read_bytes;
        // No decompressor: the raw frame IS the output. Keep walking
        // until the requested frame — the buffer holds the latest one.
        // (An empty frame leaves the previous frame's data in place,
        // which is what Wine does too.)
      }
    }
  }
  g->current_frame = pos;
  return g->in_format;
}
static i32 TRT_GUEST_ABI avi_getframe_begin(void* self, i32 start, i32 end, i32 rate) {
  avi_getframe_impl* g = AVI_GETFRAME_FROM_IFACE(self);
  (void)end;
  (void)rate;
  g->fixed_stream = true;
  return avi_getframe_get_frame(self, start) ? AVIERR_OK_ : AVIERR_ERROR_;
}
static i32 TRT_GUEST_ABI avi_getframe_end(void* self) {
  avi_getframe_impl* g = AVI_GETFRAME_FROM_IFACE(self);
  g->fixed_stream = false;
  return AVIERR_OK_;
}
static i32 avi_getframe_set_format(avi_getframe_impl* g, const avi_bitmap_info* wanted,
                                   void* bits, i32 x, i32 y, i32 dx, i32 dy) {
  (void)bits;
  (void)x;
  (void)y;
  (void)dx;
  (void)dy;
  if (!g->stream) return AVIERR_ERROR_;
  const avi_bitmap_info* lpbi = wanted;
  bool best_display = false;
  if (wanted == (const avi_bitmap_info*)(uintptr_t)AVIGETFRAMEF_BESTDISPLAYFMT) {
    lpbi = nullptr;
    best_display = true;
  }
  (void)best_display;
  avi_stream_info_w sinfo;
  if (avi_stream_info(&g->stream->iface, &sinfo, (i32)sizeof(sinfo)) != AVIERR_OK_)
    return AVIERR_ERROR_;
  if (!avi_getframe_stream_is_video(g)) return AVIERR_UNSUPPORTED_;
  g->format_changes = (sinfo.flags & AVISTREAMINFO_FORMATCHANGES) != 0;
  g->format_change_count = sinfo.format_change_count;
  g->edit_count = sinfo.edit_count;
  g->current_frame = -1;
  if (!g->in_format) {
    g->in_buffer_size = sinfo.suggested_buffer_size ? sinfo.suggested_buffer_size : 1024;
    i32 fmt_size = 0;
    avi_stream_read_format(&g->stream->iface, (i32)sinfo.start, nullptr, &fmt_size);
    if (fmt_size < (i32)sizeof(avi_bitmap_info)) return AVIERR_BADFORMAT_;
    g->in_format_size = (u32)fmt_size;
    g->in_format = (u8*)malloc(g->in_format_size + g->in_buffer_size);
    if (!g->in_format) {
      avi_getframe_close(g);
      return AVIERR_MEMORY_;
    }
    if (avi_stream_read_format(&g->stream->iface, (i32)sinfo.start, g->in_format, &fmt_size) != AVIERR_OK_) {
      avi_getframe_close(g);
      return AVIERR_ERROR_;
    }
    g->in_buffer = g->in_format + g->in_format_size;
  }
  avi_bitmap_info* in = (avi_bitmap_info*)g->in_format;
  if (in->clr_used == 0 && in->bit_count <= 8) in->clr_used = 1u << in->bit_count;
  if (in->size_image == 0 && in->compression == kBiRgb) {
    u32 row = ((u32)in->width * in->bit_count + 31) / 32 * 4;
    in->size_image = row * (u32)(in->height < 0 ? -in->height : in->height);
  }
  // Passthrough: uncompressed input, no output buffer wanted, formats match.
  if (in->compression == kBiRgb && !bits) {
    if (!lpbi || (lpbi->compression == kBiRgb && lpbi->width == in->width &&
                  lpbi->height == in->height && lpbi->bit_count == in->bit_count)) {
      g->out_format = g->in_format;
      g->out_buffer = g->in_format + g->in_format_size +
                      in->clr_used * (u32)sizeof(u32);
      return AVIERR_OK_;
    }
  }
  // Anything else needs a decompressor (or converter). None exists on the
  // console, so this is AVIERR_NOCOMPRESSOR — Wine's outcome when ICLocate
  // returns NULL.
  avi_getframe_close(g);
  return AVIERR_NOCOMPRESSOR_;
}
static i32 TRT_GUEST_ABI avi_getframe_set_format_tramp(void* self, const avi_bitmap_info* lpbi,
                                                       void* bits, i32 x, i32 y, i32 dx, i32 dy) {
  avi_getframe_impl* g = AVI_GETFRAME_FROM_IFACE(self);
  return avi_getframe_set_format(g, lpbi, bits, x, y, dx, dy);
}
static const void* k_avi_getframe_vtbl[] = {
    (const void*)&avi_getframe_qi,
    (const void*)&avi_getframe_addref,
    (const void*)&avi_getframe_release,
    (const void*)&avi_getframe_get_frame,
    (const void*)&avi_getframe_begin,
    (const void*)&avi_getframe_end,
    (const void*)&avi_getframe_set_format_tramp,
};
static avi_getframe_impl* avi_create_getframe(avi_stream_impl* s) {
  if (!s) return nullptr;
  avi_getframe_impl* g = (avi_getframe_impl*)calloc(1, sizeof(avi_getframe_impl));
  if (!g) return nullptr;
  g->iface.vtbl = k_avi_getframe_vtbl;
  g->ref = 1;
  g->current_frame = -1;
  g->stream = s;
  avi_stream_addref(&s->iface);
  return g;
}

// ---- ITmpFile (Wine tmpfile.c): AVIMakeFileFromStreams wrapper ----
static i32 TRT_GUEST_ABI avi_tmpfile_qi(void* self, const void* riid, void** out) {
  avi_tmpfile_impl* t = AVI_TMPFILE_FROM_IFACE(self);
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (avi_guid_equal(riid, &IID_IUNKNOWN_) || avi_guid_equal(riid, &IID_IAVIFILE_)) {
    *out = self;
    avi_addref(&t->ref);
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
static u32 TRT_GUEST_ABI avi_tmpfile_addref(void* self) {
  avi_tmpfile_impl* t = AVI_TMPFILE_FROM_IFACE(self);
  return avi_addref(&t->ref);
}
static u32 TRT_GUEST_ABI avi_tmpfile_release(void* self) {
  avi_tmpfile_impl* t = AVI_TMPFILE_FROM_IFACE(self);
  u32 ref = avi_release_ref(&t->ref);
  if (ref == 0) {
    for (u32 i = 0; i < t->nstreams; ++i) {
      if (t->streams[i]) avi_stream_release(&t->streams[i]->iface);
    }
    free(t->streams);
    free(t);
  }
  return ref;
}
static i32 TRT_GUEST_ABI avi_tmpfile_info(void* self, avi_file_info_w* afi, i32 size) {
  avi_tmpfile_impl* t = AVI_TMPFILE_FROM_IFACE(self);
  if (!afi) return AVIERR_BADPARAM_;
  if (size < 0) return AVIERR_BADSIZE_;
  size_t n = (size_t)size < sizeof(t->finfo) ? (size_t)size : sizeof(t->finfo);
  memcpy(afi, &t->finfo, n);
  if ((u32)size < sizeof(t->finfo)) return AVIERR_BUFFERTOOSMALL_;
  return AVIERR_OK_;
}
static i32 TRT_GUEST_ABI avi_tmpfile_get_stream(void* self, void** avis, u32 fcc_type, i32 lparam) {
  avi_tmpfile_impl* t = AVI_TMPFILE_FROM_IFACE(self);
  if (!avis || lparam < 0) return AVIERR_BADPARAM_;
  u32 n = (u32)-1;
  if (fcc_type != 0) {
    for (u32 i = 0; i < t->nstreams; ++i) {
      avi_stream_info_w si;
      if (avi_stream_info(&t->streams[i]->iface, &si, (i32)sizeof(si)) != AVIERR_OK_) continue;
      if (si.fcc_type == fcc_type) {
        if (lparam == 0) {
          n = i;
          break;
        }
        --lparam;
      }
    }
  } else {
    n = (u32)lparam;
  }
  if (n < t->nstreams && t->streams[n]) {
    *avis = &t->streams[n]->iface;
    avi_stream_addref(&t->streams[n]->iface);
    return AVIERR_OK_;
  }
  return AVIERR_NODATA_;
}
static i32 TRT_GUEST_ABI avi_tmpfile_create_stream(void* self, void** avis, const avi_stream_info_w* asi) {
  (void)self;
  (void)avis;
  (void)asi;
  return AVIERR_UNSUPPORTED_;
}
static i32 TRT_GUEST_ABI avi_tmpfile_write_data(void* self, u32 fcc, const void* lp, i32 size) {
  (void)self;
  (void)fcc;
  (void)lp;
  (void)size;
  return AVIERR_UNSUPPORTED_;
}
static i32 TRT_GUEST_ABI avi_tmpfile_read_data(void* self, u32 fcc, void* lp, i32* size) {
  (void)self;
  (void)fcc;
  (void)lp;
  (void)size;
  return AVIERR_UNSUPPORTED_;
}
static i32 TRT_GUEST_ABI avi_tmpfile_end_record(void* self) {
  (void)self;
  return AVIERR_OK_;
}
static i32 TRT_GUEST_ABI avi_tmpfile_delete_stream(void* self, u32 fcc, i32 lparam) {
  (void)self;
  (void)fcc;
  (void)lparam;
  return AVIERR_UNSUPPORTED_;
}
static const void* k_avi_tmpfile_vtbl[] = {
    (const void*)&avi_tmpfile_qi,
    (const void*)&avi_tmpfile_addref,
    (const void*)&avi_tmpfile_release,
    (const void*)&avi_tmpfile_info,
    (const void*)&avi_tmpfile_get_stream,
    (const void*)&avi_tmpfile_create_stream,
    (const void*)&avi_tmpfile_write_data,
    (const void*)&avi_tmpfile_read_data,
    (const void*)&avi_tmpfile_end_record,
    (const void*)&avi_tmpfile_delete_stream,
};

// ---- stream helpers: info conversion, SamplesToBlock, SetFormat impl ----
// Wine avifile.c: SetInfo for a new stream / stream info conversions.
static void avi_stream_info_w_from_w(const avi_stream_info_w* src, avi_stream_info_w* dst) {
  *dst = *src;
}
static i32 avi_stream_info_w_from_a(const avi_stream_info_a* a, avi_stream_info_w* w) {
  memset(w, 0, sizeof(*w));
  w->fcc_type = a->fcc_type;
  w->fcc_handler = a->fcc_handler;
  w->flags = a->flags;
  w->caps = a->caps;
  w->priority = a->priority;
  w->language = a->language;
  w->scale = a->scale;
  w->rate = a->rate;
  w->start = a->start;
  w->length = a->length;
  w->initial_frames = a->initial_frames;
  w->suggested_buffer_size = a->suggested_buffer_size;
  w->quality = a->quality;
  w->sample_size = a->sample_size;
  w->frame = a->frame;
  w->edit_count = a->edit_count;
  w->format_change_count = a->format_change_count;
  // name: CP_ACP -> UTF-16, simple ASCII path (names are ASCII in practice).
  for (size_t i = 0; i < 64; ++i) {
    w->name[i] = (u16)(u8)a->name[i];
    if (a->name[i] == 0) break;
  }
  return AVIERR_OK_;
}
static i32 avi_stream_info_a_from_w(const avi_stream_info_w* w, avi_stream_info_a* a) {
  memset(a, 0, sizeof(*a));
  a->fcc_type = w->fcc_type;
  a->fcc_handler = w->fcc_handler;
  a->flags = w->flags;
  a->caps = w->caps;
  a->priority = w->priority;
  a->language = w->language;
  a->scale = w->scale;
  a->rate = w->rate;
  a->start = w->start;
  a->length = w->length;
  a->initial_frames = w->initial_frames;
  a->suggested_buffer_size = w->suggested_buffer_size;
  a->quality = w->quality;
  a->sample_size = w->sample_size;
  a->frame = w->frame;
  a->edit_count = w->edit_count;
  a->format_change_count = w->format_change_count;
  for (size_t i = 0; i < 64; ++i) {
    a->name[i] = (char)(w->name[i] & 0xFF);
    if (w->name[i] == 0) break;
  }
  return AVIERR_OK_;
}

// Wine: for fixed-sample-size streams, convert a sample number to a block
// (frame) number + offset inside the block.
static void avi_samples_to_block(avi_stream_impl* s, i32* pos, i32* offset) {
  if (s->info.sample_size == 0) return;
  i32 n = *pos;
  if (s->frames == nullptr) return;
  i32 off = 0;
  for (i32 i = 0; i <= s->last_frame; ++i) {
    i32 samples_in_block = (i32)s->frames[i].length / (i32)s->info.sample_size;
    if (n < samples_in_block) {
      *pos = i;
      *offset = off + n;
      return;
    }
    n -= samples_in_block;
    off += samples_in_block;
  }
  *pos = s->last_frame;
  *offset = off;
}

// Wine avifile.c IAVIStream_fnSetFormat: replace the stream format (only
// allowed at the start, or as a palette change for video).
static i32 avi_stream_set_format_impl(avi_stream_impl* s, i32 pos, const void* format, i32 formatsize) {
  if (!format || formatsize <= 0) return AVIERR_BADPARAM_;
  if (!s->file) return AVIERR_BADPARAM_;
  avi_file_impl* f = s->file;
  if ((f->mode & kOfReadWrite) == 0 && (f->mode & kOfWrite) == 0) return AVIERR_READONLY_;
  if (pos != 0) {
    // Palette change: a video format with a different palette is recorded
    // as a formatchange index entry (Wine avifile.c behaviour).
    if (s->info.fcc_type == FCC_VIDS && formatsize >= (i32)sizeof(avi_bitmap_info)) {
      const avi_bitmap_info* newfmt = (const avi_bitmap_info*)format;
      const avi_bitmap_info* curfmt = (const avi_bitmap_info*)s->format;
      if (curfmt && newfmt->width == curfmt->width && newfmt->height == curfmt->height &&
          newfmt->bit_count == curfmt->bit_count &&
          memcmp(newfmt, curfmt, sizeof(avi_bitmap_info)) != 0) {
        if (s->info.format_change_count + 1 > s->fmt_changes_cap) {
          u32 oldcap = s->fmt_changes_cap;
          u32 newcap = s->fmt_changes_cap ? s->fmt_changes_cap * 2 : 8;
          avi_index_entry* grown =
              (avi_index_entry*)realloc(s->fmt_changes, newcap * sizeof(avi_index_entry));
          if (!grown) return AVIERR_MEMORY_;
          memset(grown + oldcap, 0, (newcap - oldcap) * sizeof(avi_index_entry));
          s->fmt_changes = grown;
          s->fmt_changes_cap = newcap;
        }
        avi_index_entry* fc = &s->fmt_changes[s->info.format_change_count];
        fc->ckid = (u32)pos;
        fc->flags = AVIIF_KEYFRAME;
        fc->offset = (u32)formatsize;
        fc->length = 0;
        s->info.format_change_count++;
        s->info.flags |= AVISTREAMINFO_FORMATCHANGES;
        free(s->format);
        s->format = malloc((size_t)formatsize);
        if (!s->format) return AVIERR_MEMORY_;
        memcpy(s->format, format, (size_t)formatsize);
        s->format_size = (u32)formatsize;
        f->dirty = true;
        return AVIERR_OK_;
      }
    }
    return AVIERR_UNSUPPORTED_;
  }
  free(s->format);
  s->format = malloc((size_t)formatsize);
  if (!s->format) return AVIERR_MEMORY_;
  memcpy(s->format, format, (size_t)formatsize);
  s->format_size = (u32)formatsize;
  // Derive stream info from the format (Wine SetFormat behaviour).
  if (s->info.fcc_type == FCC_VIDS && formatsize >= (i32)sizeof(avi_bitmap_info)) {
    const avi_bitmap_info* bih = (const avi_bitmap_info*)format;
    s->info.frame.right = bih->width;
    s->info.frame.bottom = bih->height;
    s->info.suggested_buffer_size = bih->size_image;
  }
  f->dirty = true;
  return AVIERR_OK_;
}

// Wine avifile.c AVIStream_fnWriteData / ReadData (stream level).
static i32 TRT_GUEST_ABI avi_stream_write_data(void* self, u32 fcc, const void* lp, i32 size) {
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(self);
  if (!s->file) return AVIERR_BADPARAM_;
  if ((s->file->mode & kOfReadWrite) == 0 && (s->file->mode & kOfWrite) == 0) return AVIERR_READONLY_;
  if (fcc == avi_fcc('s', 't', 'r', 'd')) {  // ckidSTREAMHANDLERDATA
    free(s->handler_data);
    s->handler_data = malloc((size_t)size);
    if (!s->handler_data) return AVIERR_MEMORY_;
    memcpy(s->handler_data, lp, (size_t)size);
    s->handler_data_size = (u32)size;
    s->file->dirty = true;
    return AVIERR_OK_;
  }
  s->file->dirty = true;
  return avi_extra_write(&s->extra, fcc, lp, size);
}

// ---- stream read / write (Wine avifile.c IAVIStream_fnRead / fnWrite) ----
// Read samples from the stream. Returns AVIERR_OK on success; on a short
// read returns the number of samples actually read in *samplesread.
static i32 avi_stream_read_samples(avi_stream_impl* s, i32 start, i32 samples, void* buffer,
                                   i32 buffersize, i32* bytesread, i32* samplesread) {
  if (bytesread) *bytesread = 0;
  if (samplesread) *samplesread = 0;
  if (!s->file || !s->file->f) return AVIERR_BADHANDLE_;
  if (start < (i32)s->info.start) return AVIERR_BADPARAM_;
  if (start >= (i32)(s->info.start + s->info.length)) return AVIERR_NODATA_;
  if (samples < 0 || buffersize < 0) return AVIERR_BADPARAM_;
  if (s->info.sample_size == 0) {
    // Variable-size frames: read one frame (samples must be 1) or a run of
    // consecutive frames.
    if (samples > 0 && (start + samples) > (i32)(s->info.start + s->info.length)) {
      samples = (i32)(s->info.start + s->info.length) - start;
    }
    if (samples == 0) return AVIERR_OK_;
    if (start + samples - 1 > s->last_frame) return AVIERR_NODATA_;
    if (buffer && buffersize > 0) {
      i32 total = 0;
      for (i32 i = 0; i < samples; ++i) {
        avi_index_entry* e = &s->frames[start + i];
        if (e->length > (u32)(buffersize - total)) return AVIERR_BUFFERTOOSMALL_;
        if (fseek(s->file->f, (long)(e->offset + 8), SEEK_SET) != 0) return AVIERR_FILEREAD_;
        if (e->length > 0 &&
            fread((u8*)buffer + total, 1, e->length, s->file->f) != e->length)
          return AVIERR_FILEREAD_;
        total += (i32)e->length;
      }
      if (bytesread) *bytesread = total;
    } else {
      i32 total = 0;
      for (i32 i = 0; i < samples; ++i) total += (i32)s->frames[start + i].length;
      if (bytesread) *bytesread = total;
    }
    if (samplesread) *samplesread = samples;
    return AVIERR_OK_;
  }
  // Fixed sample size: read across blocks via the block cache (Wine
  // ReadBlock / SamplesToBlock behaviour).
  i32 pos = start, offset = 0;
  avi_samples_to_block(s, &pos, &offset);
  i32 remaining = samples;
  i32 total_bytes = 0;
  u8* dst = (u8*)buffer;
  while (remaining > 0 && pos <= s->last_frame) {
    avi_index_entry* e = &s->frames[pos];
    i32 block_samples = (i32)e->length / (i32)s->info.sample_size;
    i32 avail = block_samples - offset;
    i32 take = avail < remaining ? avail : remaining;
    if (take <= 0) {
      ++pos;
      offset = 0;
      continue;
    }
    if (buffer && buffersize > 0) {
      if ((i32)(take * s->info.sample_size) > buffersize - total_bytes)
        return AVIERR_BUFFERTOOSMALL_;
      // Read the whole block into the cache if not already cached.
      if (s->current_frame != (u32)pos) {
        if (s->buffer_size < e->length + 8) {
          u8* nb = (u8*)realloc(s->buffer, e->length + 8);
          if (!nb) return AVIERR_MEMORY_;
          s->buffer = nb;
          s->buffer_size = e->length + 8;
        }
        if (fseek(s->file->f, (long)e->offset, SEEK_SET) != 0) return AVIERR_FILEREAD_;
        if (fread(s->buffer, 1, e->length + 8, s->file->f) != e->length + 8) return AVIERR_FILEREAD_;
        s->current_frame = (u32)pos;
      }
      // Cached buffer holds the chunk header (8 bytes) + payload.
      memcpy(dst + total_bytes, s->buffer + 8 + (size_t)offset * s->info.sample_size,
             (size_t)take * s->info.sample_size);
    }
    total_bytes += (i32)take * (i32)s->info.sample_size;
    remaining -= take;
    offset += take;
    if (offset >= block_samples) {
      ++pos;
      offset = 0;
    }
  }
  if (bytesread) *bytesread = total_bytes;
  if (samplesread) *samplesread = samples - remaining;
  return AVIERR_OK_;
}

// Wine avifile.c IAVIStream_fnWrite.
static i32 avi_stream_write_samples(avi_stream_impl* s, i32 start, i32 samples, const void* buffer,
                                    i32 buffersize, u32 flags, i32* sampwritten, i32* byteswritten) {
  if (sampwritten) *sampwritten = 0;
  if (byteswritten) *byteswritten = 0;
  if (!s->file) return AVIERR_BADPARAM_;
  avi_file_impl* f = s->file;
  if ((f->mode & kOfReadWrite) == 0 && (f->mode & kOfWrite) == 0) return AVIERR_READONLY_;
  if (samples < 0 || buffersize < 0) return AVIERR_BADPARAM_;
  if (f->f == nullptr) return AVIERR_BADHANDLE_;
  if (f->movi_pos == 0) return AVIERR_BADFORMAT_;  // not yet opened for write
  // Wine: the stream must have a format before writing.
  if (s->format == nullptr) return AVIERR_BADFORMAT_;
  if (start < 0) return AVIERR_BADPARAM_;
  // Convert a sample position to a frame position for fixed-size streams.
  i32 frame_pos = start;
  if (s->info.sample_size != 0) {
    i32 off = 0;
    avi_samples_to_block(s, &frame_pos, &off);
  }
  if (s->info.sample_size == 0) {
    // Variable-size: one chunk per frame.
    if (samples > 0 && (u32)start + (u32)samples > s->info.length) {
      // Extend the stream length (Wine permits writing past the end).
    }
    i32 written = 0;
    i32 bytes = 0;
    for (i32 i = 0; i < samples; ++i) {
      i32 frame = frame_pos + i;
      if (fseek(f->f, (long)f->next_frame_pos, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
      u32 code = TCC_WB;
      if (s->info.fcc_type == FCC_VIDS) {
        // Uncompressed video frames are 'db', compressed are 'dc'.
        code = TCC_DC;
        if (s->format && s->format_size >= sizeof(avi_bitmap_info) &&
            ((const avi_bitmap_info*)s->format)->compression == kBiRgb)
          code = TCC_DB;
      }
      u32 ckid = avi_make_ckid(s->nstream, code);
      avi_write_u32le(f->f, ckid);
      avi_write_u32le(f->f, (u32)buffersize);
      u64 chunk_off = (u64)f->next_frame_pos;
      if (buffersize > 0 && fwrite(buffer, 1, (size_t)buffersize, f->f) != (size_t)buffersize)
        return AVIERR_FILEWRITE_;
      if (buffersize & 1) {
        u8 pad = 0;
        if (fwrite(&pad, 1, 1, f->f) != 1) return AVIERR_FILEWRITE_;
      }
      f->next_frame_pos = (u32)ftell(f->f);
      if ((u32)frame >= s->info.length) s->info.length = (u32)frame + 1;
      if (frame > s->last_frame) {
        if ((u32)frame + 1 > s->frames_cap) {
          u32 oldcap = s->frames_cap;
          u32 newcap = s->frames_cap ? s->frames_cap * 2 : 16;
          avi_index_entry* grown =
              (avi_index_entry*)realloc(s->frames, newcap * sizeof(avi_index_entry));
          if (!grown) return AVIERR_MEMORY_;
          memset(grown + oldcap, 0, (newcap - oldcap) * sizeof(avi_index_entry));
          s->frames = grown;
          s->frames_cap = newcap;
        }
        s->last_frame = frame;
      }
      avi_index_entry* e = &s->frames[frame];
      e->ckid = ckid;
      e->flags = (flags & AVIIF_KEYFRAME) ? AVIIF_KEYFRAME : 0;
      e->offset = (u32)chunk_off;  // absolute internally; SaveFile makes idx1 relative
      e->length = (u32)buffersize;
      ++written;
      bytes += buffersize;
      f->dirty = true;
    }
    if (sampwritten) *sampwritten = written;
    if (byteswritten) *byteswritten = bytes;
    return AVIERR_OK_;
  }
  // Fixed sample size: either append a new block (start == total samples)
  // or overwrite inside a single existing block. Spanning blocks or
  // writing into the middle of a block with a partial buffer is not
  // supported (Wine has the same single-block limitation in practice).
  if ((i64)samples * s->info.sample_size != buffersize) return AVIERR_BADPARAM_;
  i32 total = 0;
  for (i32 i = 0; i <= s->last_frame; ++i)
    total += (i32)s->frames[i].length / (i32)s->info.sample_size;
  if (start > total) return AVIERR_BADPARAM_;
  if (start < total) {
    i32 pos = start, off = 0;
    avi_samples_to_block(s, &pos, &off);
    i32 block_samples = (i32)s->frames[pos].length / (i32)s->info.sample_size;
    if (off + samples > block_samples) return AVIERR_UNSUPPORTED_;
    if (samples * (i32)s->info.sample_size != buffersize) return AVIERR_BADPARAM_;
    u64 data_off = (u64)s->frames[pos].offset + 8 + (u64)off * s->info.sample_size;
    if (fseek(f->f, (long)data_off, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
    if (buffersize > 0 && fwrite(buffer, 1, (size_t)buffersize, f->f) != (size_t)buffersize)
      return AVIERR_FILEWRITE_;
    f->dirty = true;
    if (sampwritten) *sampwritten = samples;
    if (byteswritten) *byteswritten = buffersize;
    return AVIERR_OK_;
  }
  // Append: one new block holding the whole buffer.
  if (fseek(f->f, (long)f->next_frame_pos, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
  u32 ckid = avi_make_ckid(s->nstream, (s->info.fcc_type == FCC_VIDS) ? TCC_DC : TCC_WB);
  avi_write_u32le(f->f, ckid);
  avi_write_u32le(f->f, (u32)buffersize);
  u64 chunk_off = (u64)f->next_frame_pos;
  if (buffersize > 0 && fwrite(buffer, 1, (size_t)buffersize, f->f) != (size_t)buffersize)
    return AVIERR_FILEWRITE_;
  if (buffersize & 1) {
    u8 pad = 0;
    if (fwrite(&pad, 1, 1, f->f) != 1) return AVIERR_FILEWRITE_;
  }
  f->next_frame_pos = (u32)ftell(f->f);
  i32 frame = s->last_frame + 1;
  if (frame >= 0) {
    if ((u32)frame + 1 > s->frames_cap) {
      u32 oldcap = s->frames_cap;
      u32 newcap = s->frames_cap ? s->frames_cap * 2 : 16;
      avi_index_entry* grown =
          (avi_index_entry*)realloc(s->frames, newcap * sizeof(avi_index_entry));
      if (!grown) return AVIERR_MEMORY_;
      memset(grown + oldcap, 0, (newcap - oldcap) * sizeof(avi_index_entry));
      s->frames = grown;
      s->frames_cap = newcap;
    }
    s->last_frame = frame;
  }
  avi_index_entry* e = &s->frames[frame];
  e->ckid = ckid;
  e->flags = (flags & AVIIF_KEYFRAME) ? AVIIF_KEYFRAME : 0;
  e->offset = (u32)chunk_off;  // absolute internally; SaveFile makes idx1 relative
  e->length = (u32)buffersize;
  if ((u32)(start + samples) > s->info.length) s->info.length = (u32)(start + samples);
  f->dirty = true;
  if (sampwritten) *sampwritten = buffersize / (i32)s->info.sample_size;
  if (byteswritten) *byteswritten = buffersize;
  return AVIERR_OK_;
}

// ---- stream construction / destruction (Wine avifile.c) ----
static void avi_construct_stream(avi_file_impl* f, u32 nr, const avi_stream_info_w* asi) {
  avi_stream_impl* s = f->streams[nr];
  if (!s) return;
  s->iface.vtbl = k_avi_stream_vtbl;
  s->ref = 0;
  s->file = f;
  s->nstream = nr;
  avi_stream_info_w_from_w(asi, &s->info);
  if (s->info.fcc_type == 0) s->info.fcc_type = FCC_VIDS;
  s->last_frame = -1;
  s->current_frame = ~0u;
}
static void avi_destruct_stream(avi_stream_impl* s) {
  if (!s) return;
  free(s->format);
  s->format = nullptr;
  free(s->handler_data);
  free(s->frames);
  s->frames = nullptr;
  free(s->fmt_changes);
  s->fmt_changes = nullptr;
  free(s->buffer);
  s->buffer = nullptr;
}

// Find the lParam-th stream of the given type (fcc==0 means any type).
static u32 avi_search_stream(avi_file_impl* f, u32 fcc, i32 skip) {
  for (u32 n = 0; n < f->finfo.streams && n < MAX_AVI_STREAMS; ++n) {
    if (!f->streams[n]) continue;
    if (fcc == 0 || f->streams[n]->info.fcc_type == fcc) {
      if (skip == 0) return n;
      --skip;
    }
  }
  return ~0u;
}

// Wine avifile.c UpdateInfo: recompute the file info from the streams.
static void avi_update_info(avi_file_impl* f) {
  u32 maxrate = 0, maxscale = 0, maxtime = 0, maxlen = 0;
  u32 width = 0, height = 0;
  f->finfo.flags = AVIFILEINFO_HASINDEX | AVIFILEINFO_ISINTERLEAVED;
  if (f->finfo.streams == 0) {
    f->finfo.flags &= ~AVIFILEINFO_HASINDEX;
    f->finfo.flags |= AVIFILEINFO_TRUSTCKTYPE;
  }
  for (u32 n = 0; n < f->finfo.streams && n < MAX_AVI_STREAMS; ++n) {
    avi_stream_impl* s = f->streams[n];
    if (!s) continue;
    u32 rate = s->info.rate, scale = s->info.scale;
    u32 time = rate ? (s->info.length * scale * 1000 / rate) : 0;
    if (s->info.fcc_type == FCC_VIDS) {
      width = (u32)s->info.frame.right;
      height = (u32)s->info.frame.bottom;
    }
    if (rate > maxrate) maxrate = rate;
    if (scale > maxscale) maxscale = scale;
    if (time > maxtime) maxtime = time;
    if (s->info.length > maxlen) maxlen = s->info.length;
  }
  f->finfo.caps = AVIFILECAPS_CANREAD | AVIFILECAPS_CANWRITE;
  f->finfo.suggested_buffer_size = 0;
  f->finfo.width = width;
  f->finfo.height = height;
  f->finfo.scale = maxscale;
  f->finfo.rate = maxrate;
  f->finfo.length = maxlen;
  f->finfo.edit_count = 0;
  memcpy(f->finfo.file_type, "AVI ", 4);
  memset(f->finfo.file_type + 4, 0, 60);
}


// ---- parser: load file, load index, scan movi (Wine avifile.c LoadFile) ----
// Read one stream's format + handler data from its 'strl' LIST.
static bool avi_load_stream_format(avi_file_impl* f, u32 n, FILE* fp, u64 strl_start, u64 strl_end,
                                   avi_stream_info_w* asi) {
  avi_stream_impl* s = f->streams[n];
  if (!s) return false;
  avi_chunk_hdr strh, strf;
  if (!avi_find_chunk(fp, strl_start, strl_end, FCC_STRH, 0, &strh)) return false;
  if (fseek(fp, (long)strh.data_off, SEEK_SET) != 0) return false;
  avi_stream_header sh;
  if (fread(&sh, 1, sizeof(sh), fp) != sizeof(sh)) return false;
  memset(asi, 0, sizeof(*asi));
  asi->fcc_type = sh.fcc_type;
  asi->fcc_handler = sh.fcc_handler;
  asi->flags = sh.flags;
  asi->priority = sh.priority;
  asi->language = sh.language;
  asi->initial_frames = sh.initial_frames;
  asi->scale = sh.scale;
  asi->rate = sh.rate;
  asi->start = sh.start;
  asi->length = sh.length;
  asi->suggested_buffer_size = sh.suggested_buffer_size;
  asi->quality = sh.quality;
  asi->sample_size = sh.sample_size;
  asi->frame = sh.frame;
  asi->edit_count = 0;
  asi->format_change_count = 0;
  // strf: format chunk.
  if (avi_find_chunk(fp, strl_start, strl_end, FCC_STRF, 0, &strf)) {
    s->format = malloc(strf.size);
    if (!s->format) return false;
    if (fseek(fp, (long)strf.data_off, SEEK_SET) != 0) return false;
    if (strf.size > 0 && fread(s->format, 1, strf.size, fp) != strf.size) return false;
    s->format_size = strf.size;
  }
  // strd: handler data.
  avi_chunk_hdr strd;
  if (avi_find_chunk(fp, strl_start, strl_end, FCC_STRD, 0, &strd)) {
    s->handler_data = malloc(strd.size);
    if (s->handler_data) {
      if (fseek(fp, (long)strd.data_off, SEEK_SET) == 0 &&
          fread(s->handler_data, 1, strd.size, fp) == strd.size) {
        s->handler_data_size = strd.size;
      } else {
        free(s->handler_data);
        s->handler_data = nullptr;
      }
    }
  }
  // strn: stream name.
  avi_chunk_hdr strn;
  if (avi_find_chunk(fp, strl_start, strl_end, FCC_STRN, 0, &strn)) {
    u32 namelen = strn.size < 64 ? strn.size : 64;
    if (fseek(fp, (long)strn.data_off, SEEK_SET) == 0) {
      char name[64] = {};
      if (fread(name, 1, namelen, fp) == namelen) {
        for (u32 i = 0; i < namelen; ++i) {
          asi->name[i] = (u16)(u8)name[i];
          if (name[i] == 0) break;
        }
      }
    }
  }
  // Unknown chunks in the strl LIST go to the stream extra store.
  if (fseek(fp, (long)strl_start, SEEK_SET) == 0) {
    while ((u64)ftell(fp) + 8 <= strl_end) {
      avi_chunk_hdr h;
      if (!avi_read_chunk_hdr(fp, &h)) break;
      u64 end = avi_chunk_end(&h);
      if (h.id != FCC_STRH && h.id != FCC_STRF && h.id != FCC_STRD && h.id != FCC_STRN) {
        if (h.id != FCC_JUNK) avi_extra_read_chunk(fp, &h, &s->extra);
      }
      if (fseek(fp, (long)end, SEEK_SET) != 0) break;
    }
  }
  return true;
}

// Wine avifile.c LoadIndex: read the 'idx1' chunk into per-stream frame lists.
static i32 avi_load_index(avi_file_impl* f, FILE* fp, u64 idx_off, u32 idx_size, u32 movi_pos) {
  if (fseek(fp, (long)idx_off, SEEK_SET) != 0) return AVIERR_FILEREAD_;
  u32 entries = idx_size / 16;
  for (u32 i = 0; i < entries; ++i) {
    avi_index_entry e;
    if (fread(&e, 1, sizeof(e), fp) != sizeof(e)) return AVIERR_FILEREAD_;
    int stream = avi_chunk_stream(e.ckid);
    if (stream < 0 || (u32)stream >= f->finfo.streams) continue;
    avi_stream_impl* s = f->streams[stream];
    if (!s) continue;
    // Append to this stream's frame list.
    u32 fn = (u32)(s->last_frame + 1);
    if (fn >= s->frames_cap) {
      u32 oldcap = s->frames_cap;
      u32 newcap = s->frames_cap ? s->frames_cap * 2 : 16;
      avi_index_entry* grown =
          (avi_index_entry*)realloc(s->frames, newcap * sizeof(avi_index_entry));
      if (!grown) return AVIERR_MEMORY_;
      memset(grown + oldcap, 0, (newcap - oldcap) * sizeof(avi_index_entry));
      s->frames = grown;
      s->frames_cap = newcap;
    }
    avi_index_entry* de = &s->frames[fn];
    de->ckid = e.ckid;
    de->flags = e.flags;
    // Index offsets are relative to the 'movi' LIST type field (Wine uses
    // the movi data start); add the movi type-field offset back.
    de->offset = e.offset + movi_pos;
    de->length = e.length;
    s->last_frame = (i32)fn;
  }
  return AVIERR_OK_;
}

// Wine avifile.c: when no idx1 is present, scan the 'movi' LIST and build
// the index from the chunk headers (ParseIndex / index scan).
static i32 avi_scan_movi(avi_file_impl* f, FILE* fp, u64 movi_start, u64 movi_end) {
  if (fseek(fp, (long)movi_start, SEEK_SET) != 0) return AVIERR_FILEREAD_;
  while ((u64)ftell(fp) + 8 <= movi_end) {
    u64 hdr_pos = (u64)ftell(fp);
    avi_chunk_hdr h;
    if (!avi_read_chunk_hdr(fp, &h)) break;
    u64 chunk_end = avi_chunk_end(&h);
    if (chunk_end > movi_end + 8) break;
    if (h.id == FCC_LIST) {
      // 'rec ' lists: scan inside them too.
      u32 type = 0;
      if (fseek(fp, (long)h.data_off, SEEK_SET) == 0 && avi_read_u32le(fp, &type) &&
          type == FCC_REC) {
        u64 rec_end = avi_chunk_end(&h);
        if (avi_scan_movi(f, fp, h.data_off + 4, rec_end) != AVIERR_OK_) return AVIERR_FILEREAD_;
      }
      if (fseek(fp, (long)chunk_end, SEEK_SET) != 0) break;
      continue;
    }
    u32 stream = 0;
    int parsed = avi_chunk_stream(h.id);
    if (parsed < 0) {
      if (fseek(fp, (long)chunk_end, SEEK_SET) != 0) break;
      continue;
    }
    stream = (u32)parsed;
    if (stream < f->finfo.streams) {
      avi_stream_impl* s = f->streams[stream];
      if (s) {
        u32 fn = (u32)(s->last_frame + 1);
        if (fn >= s->frames_cap) {
          u32 oldcap = s->frames_cap;
          u32 newcap = s->frames_cap ? s->frames_cap * 2 : 16;
          avi_index_entry* grown =
              (avi_index_entry*)realloc(s->frames, newcap * sizeof(avi_index_entry));
          if (!grown) return AVIERR_MEMORY_;
          memset(grown + oldcap, 0, (newcap - oldcap) * sizeof(avi_index_entry));
          s->frames = grown;
          s->frames_cap = newcap;
        }
        avi_index_entry* e = &s->frames[fn];
        e->ckid = h.id;
        e->flags = 0;
        e->offset = (u32)hdr_pos;
        e->length = h.size;
        s->last_frame = (i32)fn;
      }
    }
    if (fseek(fp, (long)chunk_end, SEEK_SET) != 0) break;
  }
  return AVIERR_OK_;
}

// Wine avifile.c LoadFile: parse a RIFF/AVI file into the file object.
static i32 avi_load_file(avi_file_impl* f) {
  FILE* fp = f->f;
  if (!fp) return AVIERR_BADHANDLE_;
  if (fseek(fp, 0, SEEK_END) != 0) return AVIERR_FILEREAD_;
  u64 file_size = (u64)ftell(fp);
  if (fseek(fp, 0, SEEK_SET) != 0) return AVIERR_FILEREAD_;
  avi_chunk_hdr riff;
  if (!avi_read_chunk_hdr(fp, &riff) || riff.id != FCC_RIFF) return AVIERR_BADFORMAT_;
  u32 form = 0;
  if (!avi_read_u32le(fp, &form) || form != FCC_AVI) return AVIERR_BADFORMAT_;
  u64 riff_end = 8 + riff.size;  // RIFF header is 8 bytes; size excludes it
  if (riff_end > file_size) riff_end = file_size;
  // hdrl LIST.
  avi_chunk_hdr hdrl;
  if (!avi_find_chunk(fp, 12, riff_end, FCC_LIST, FCC_HDRL, &hdrl)) return AVIERR_BADFORMAT_;
  u64 hdrl_start = hdrl.data_off + 4;
  u64 hdrl_end = avi_chunk_end(&hdrl);
  if (hdrl_end > riff_end) hdrl_end = riff_end;
  // avih chunk.
  avi_chunk_hdr avih;
  if (!avi_find_chunk(fp, hdrl_start, hdrl_end, FCC_AVIH, 0, &avih)) return AVIERR_BADFORMAT_;
  if (fseek(fp, (long)avih.data_off, SEEK_SET) != 0) return AVIERR_FILEREAD_;
  avi_main_header mh;
  if (fread(&mh, 1, sizeof(mh), fp) != sizeof(mh)) return AVIERR_FILEREAD_;
  memset(&f->finfo, 0, sizeof(f->finfo));
  f->finfo.max_bytes_per_sec = mh.max_bytes_per_sec;
  f->finfo.flags = mh.flags;
  f->finfo.streams = mh.streams;
  f->finfo.suggested_buffer_size = mh.suggested_buffer_size;
  f->finfo.width = mh.width;
  f->finfo.height = mh.height;
  f->finfo.length = mh.total_frames;
  f->initial_frames = mh.initial_frames;
  if (f->finfo.streams > MAX_AVI_STREAMS) f->finfo.streams = MAX_AVI_STREAMS;
  // Unknown hdrl chunks -> file extra store.
  if (fseek(fp, (long)hdrl_start, SEEK_SET) == 0) {
    while ((u64)ftell(fp) + 8 <= hdrl_end) {
      avi_chunk_hdr h;
      if (!avi_read_chunk_hdr(fp, &h)) break;
      u64 end = avi_chunk_end(&h);
      if (h.id == FCC_LIST && h.data_off + 4 <= hdrl_end) {
        // Skip strl LISTs (handled below) but keep other LISTs' payloads.
        u32 type = 0;
        u64 saved = (u64)ftell(fp);
        if (fseek(fp, (long)h.data_off, SEEK_SET) == 0 && avi_read_u32le(fp, &type) &&
            type != FCC_STRL) {
          avi_extra e;
          e.id = h.id;
          u32 payload = h.size > 4 ? h.size - 4 : 0;
          e.data.resize(payload);
          if (payload > 0 && fseek(fp, (long)h.data_off + 4, SEEK_SET) == 0)
            fread(e.data.data(), 1, payload, fp);
          f->fileextra.push_back(std::move(e));
        }
        if (fseek(fp, (long)saved, SEEK_SET) != 0) break;
      } else if (h.id != FCC_AVIH && h.id != FCC_JUNK) {
        avi_extra_read_chunk(fp, &h, &f->fileextra);
      }
      if (fseek(fp, (long)end, SEEK_SET) != 0) break;
    }
  }
  // strl LISTs, one per stream.
  u32 nstream = 0;
  u64 pos = hdrl_start;
  while (nstream < f->finfo.streams) {
    avi_chunk_hdr strl;
    if (!avi_find_chunk(fp, pos, hdrl_end, FCC_LIST, FCC_STRL, &strl)) break;
    u64 strl_start = strl.data_off + 4;
    u64 strl_end = avi_chunk_end(&strl);
    if (strl_end > hdrl_end) strl_end = hdrl_end;
    avi_stream_impl* s = (avi_stream_impl*)calloc(1, sizeof(avi_stream_impl));
    if (!s) return AVIERR_MEMORY_;
    f->streams[nstream] = s;
    avi_stream_info_w asi;
    memset(&asi, 0, sizeof(asi));
    if (!avi_load_stream_format(f, nstream, fp, strl_start, strl_end, &asi)) {
      free(s);
      f->streams[nstream] = nullptr;
      return AVIERR_BADFORMAT_;
    }
    // Wine: audio streams get dwSampleSize from WAVEFORMATEX block align.
    if (asi.fcc_type == FCC_AUDS && asi.sample_size == 0 && s->format_size >= sizeof(avi_wave_format)) {
      const avi_wave_format* wf = (const avi_wave_format*)s->format;
      asi.sample_size = wf->block_align;
      if (asi.scale == 0) asi.scale = 1;
      if (asi.rate == 0) asi.rate = wf->samples_per_sec;
    }
    avi_construct_stream(f, nstream, &asi);
    ++nstream;
    pos = strl_end;
  }
  f->finfo.streams = nstream;
  // movi LIST.
  avi_chunk_hdr movi;
  if (!avi_find_chunk(fp, 12, riff_end, FCC_LIST, FCC_MOVI, &movi)) return AVIERR_BADFORMAT_;
  f->movi_pos = (u32)movi.data_off;  // offset of the 'movi' type field
  f->movi_data_start = (u32)movi.data_off + 4;
  u64 movi_start = movi.data_off + 4;
  u64 movi_end = avi_chunk_end(&movi);
  if (movi_end > riff_end) movi_end = riff_end;
  f->next_frame_pos = (u32)movi_end;
  // idx1 chunk (optional).
  avi_chunk_hdr idx1;
  if (avi_find_chunk(fp, movi_end, riff_end, FCC_IDX1, 0, &idx1)) {
    i32 hr = avi_load_index(f, fp, idx1.data_off, idx1.size, f->movi_pos);
    if (hr != AVIERR_OK_) return hr;
    f->finfo.flags |= AVIFILEINFO_HASINDEX;
  } else {
    i32 hr = avi_scan_movi(f, fp, movi_start, movi_end);
    if (hr != AVIERR_OK_) return hr;
  }
  // Derive stream lengths from the index (Wine: length = last frame + 1 -
  // start, for streams whose header length is 0 or stale).
  for (u32 n = 0; n < f->finfo.streams; ++n) {
    avi_stream_impl* s = f->streams[n];
    if (!s) continue;
    u32 indexed = (u32)(s->last_frame + 1);
    if (s->info.sample_size != 0) {
      u64 bytes = 0;
      for (i32 i = 0; i <= s->last_frame; ++i) bytes += s->frames[i].length;
      indexed = (u32)(bytes / s->info.sample_size);
    }
    if (indexed > 0) {
      if (s->info.length == 0) s->info.length = indexed;
      // Keep the larger of header length and indexed length.
      if (indexed > s->info.length) s->info.length = indexed;
    }
    // Video: suggested buffer from the biggest frame.
    if (s->info.fcc_type == FCC_VIDS && s->info.suggested_buffer_size == 0) {
      u32 maxb = 0;
      for (i32 i = 0; i <= s->last_frame; ++i)
        if (s->frames[i].length > maxb) maxb = s->frames[i].length;
      s->info.suggested_buffer_size = maxb;
    }
  }
  avi_update_info(f);
  return AVIERR_OK_;
}

// ---- writer: save file / save index (Wine avifile.c SaveFile) ----
// Offset where the rewritten header (hdrl LIST) would end, before the
// JUNK pad. Used to check the header still fits ahead of the movi data.
static u64 avi_header_size(avi_file_impl* f) {
  u64 sz = 12 + 12 + 8 + sizeof(avi_main_header);  // RIFF + hdrl LIST + avih
  for (const auto& e : f->fileextra) sz += 8 + e.data.size() + (e.data.size() & 1u);
  for (u32 n = 0; n < f->finfo.streams && n < MAX_AVI_STREAMS; ++n) {
    avi_stream_impl* s = f->streams[n];
    if (!s) continue;
    sz += 12 + 8 + sizeof(avi_stream_header);  // strl LIST + strh
    if (s->format && s->format_size > 0) sz += 8 + s->format_size + (s->format_size & 1u);
    if (s->handler_data && s->handler_data_size > 0)
      sz += 8 + s->handler_data_size + (s->handler_data_size & 1u);
    if (s->info.name[0] != 0) {
      size_t nl = 0;
      while (nl < 64 && s->info.name[nl]) ++nl;
      u64 ns = nl + 1;
      sz += 8 + ns + (ns & 1u);
    }
    for (const auto& e : s->extra) sz += 8 + e.data.size() + (e.data.size() & 1u);
  }
  // avi_end_chunk pads the hdrl LIST with one byte when its data is odd.
  if ((sz - 24) & 1u) ++sz;
  return sz;
}

// Rewrite the header (RIFF/hdrl) at offset 0, then append the idx1 chunk.
static i32 avi_save_file(avi_file_impl* f) {
  FILE* fp = f->f;
  if (!fp) return AVIERR_BADHANDLE_;
  if (f->movi_pos == 0) return AVIERR_BADFORMAT_;
  avi_update_info(f);
  // Refuse instead of corrupting the movi data if the rewritten header no
  // longer fits in the space reserved ahead of it.
  if (f->movi_pos < 8) return AVIERR_BADFORMAT_;
  const u64 movi_list_start = (u64)f->movi_pos - 8;
  const u64 header_size = avi_header_size(f);
  if (header_size > movi_list_start ||
      (movi_list_start - header_size > 0 && movi_list_start - header_size < 8) ||
      ((movi_list_start - header_size) & 1u))
    return AVIERR_FILEWRITE_;
  if (fseek(fp, 0, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
  // RIFF header.
  avi_write_u32le(fp, FCC_RIFF);
  u64 riff_size_off = (u64)ftell(fp);
  avi_write_u32le(fp, 0);
  avi_write_u32le(fp, FCC_AVI);
  // hdrl LIST.
  u64 hdrl_size_off = avi_begin_chunk(fp, FCC_LIST, true, FCC_HDRL);
  // avih.
  avi_main_header mh;
  memset(&mh, 0, sizeof(mh));
  mh.micro_sec_per_frame = f->finfo.rate ? (1000000u * f->finfo.scale / f->finfo.rate) : 0;
  mh.max_bytes_per_sec = f->finfo.max_bytes_per_sec;
  mh.padding_granularity = 0;
  mh.flags = f->finfo.flags | AVIFILEINFO_HASINDEX | AVIFILEINFO_ISINTERLEAVED;
  mh.total_frames = f->finfo.length;
  mh.initial_frames = f->initial_frames;
  mh.streams = f->finfo.streams;
  mh.suggested_buffer_size = f->finfo.suggested_buffer_size;
  mh.width = f->finfo.width;
  mh.height = f->finfo.height;
  u64 avih_size_off = avi_begin_chunk(fp, FCC_AVIH, false, 0);
  if (fwrite(&mh, 1, sizeof(mh), fp) != sizeof(mh)) return AVIERR_FILEWRITE_;
  if (!avi_end_chunk(fp, avih_size_off)) return AVIERR_FILEWRITE_;
  // File extra chunks.
  for (const auto& e : f->fileextra) {
    u64 off = avi_begin_chunk(fp, e.id, false, 0);
    if (!e.data.empty() && fwrite(e.data.data(), 1, e.data.size(), fp) != e.data.size())
      return AVIERR_FILEWRITE_;
    if (!avi_end_chunk(fp, off)) return AVIERR_FILEWRITE_;
  }
  // strl LISTs.
  for (u32 n = 0; n < f->finfo.streams && n < MAX_AVI_STREAMS; ++n) {
    avi_stream_impl* s = f->streams[n];
    if (!s) continue;
    u64 strl_size_off = avi_begin_chunk(fp, FCC_LIST, true, FCC_STRL);
    // strh.
    avi_stream_header sh;
    memset(&sh, 0, sizeof(sh));
    sh.fcc_type = s->info.fcc_type;
    sh.fcc_handler = s->info.fcc_handler;
    sh.flags = s->info.flags;
    sh.priority = s->info.priority;
    sh.language = s->info.language;
    sh.initial_frames = s->info.initial_frames;
    sh.scale = s->info.scale;
    sh.rate = s->info.rate;
    sh.start = s->info.start;
    sh.length = s->info.length;
    sh.suggested_buffer_size = s->info.suggested_buffer_size;
    sh.quality = s->info.quality;
    sh.sample_size = s->info.sample_size;
    sh.frame = s->info.frame;
    u64 strh_size_off = avi_begin_chunk(fp, FCC_STRH, false, 0);
    if (fwrite(&sh, 1, sizeof(sh), fp) != sizeof(sh)) return AVIERR_FILEWRITE_;
    if (!avi_end_chunk(fp, strh_size_off)) return AVIERR_FILEWRITE_;
    // strf.
    if (s->format && s->format_size > 0) {
      u64 strf_size_off = avi_begin_chunk(fp, FCC_STRF, false, 0);
      if (fwrite(s->format, 1, s->format_size, fp) != s->format_size) return AVIERR_FILEWRITE_;
      if (!avi_end_chunk(fp, strf_size_off)) return AVIERR_FILEWRITE_;
    }
    // strd.
    if (s->handler_data && s->handler_data_size > 0) {
      u64 strd_size_off = avi_begin_chunk(fp, FCC_STRD, false, 0);
      if (fwrite(s->handler_data, 1, s->handler_data_size, fp) != s->handler_data_size)
        return AVIERR_FILEWRITE_;
      if (!avi_end_chunk(fp, strd_size_off)) return AVIERR_FILEWRITE_;
    }
    // strn.
    if (s->info.name[0] != 0) {
      char name[64];
      size_t nl = 0;
      while (nl < 64 && s->info.name[nl]) {
        name[nl] = (char)(s->info.name[nl] & 0xFF);
        ++nl;
      }
      u64 strn_size_off = avi_begin_chunk(fp, FCC_STRN, false, 0);
      if (fwrite(name, 1, nl + 1, fp) != nl + 1) return AVIERR_FILEWRITE_;
      if (!avi_end_chunk(fp, strn_size_off)) return AVIERR_FILEWRITE_;
    }
    // Stream extra chunks.
    for (const auto& e : s->extra) {
      u64 off = avi_begin_chunk(fp, e.id, false, 0);
      if (!e.data.empty() && fwrite(e.data.data(), 1, e.data.size(), fp) != e.data.size())
        return AVIERR_FILEWRITE_;
      if (!avi_end_chunk(fp, off)) return AVIERR_FILEWRITE_;
    }
    if (!avi_end_chunk(fp, strl_size_off)) return AVIERR_FILEWRITE_;
  }
  // Pad only to the start of the existing movi LIST. Padding to the first
  // frame would overwrite the LIST id, size, and 'movi' type fields.
  if (!avi_end_chunk(fp, hdrl_size_off)) return AVIERR_FILEWRITE_;
  u64 after_hdrl = (u64)ftell(fp);
  if (after_hdrl < movi_list_start) {
    if (movi_list_start - after_hdrl < 8) return AVIERR_FILEWRITE_;
    u64 junk_size_off = avi_begin_chunk(fp, FCC_JUNK, false, 0);
    u32 pad = (u32)(movi_list_start - after_hdrl - 8);
    std::vector<u8> zeros(pad, 0);
    if (pad > 0 && fwrite(zeros.data(), 1, pad, fp) != pad) return AVIERR_FILEWRITE_;
    if (!avi_end_chunk(fp, junk_size_off)) return AVIERR_FILEWRITE_;
  }
  if ((u64)ftell(fp) != movi_list_start) return AVIERR_FILEWRITE_;
  // The movi LIST already holds the frame data; write the idx1 chunk at
  // the end of the file, then patch the movi LIST size and the RIFF size.
  // next_frame_pos is the end of movi data; any old idx1 beyond it is stale.
  u64 idx_start = f->next_frame_pos;
  if (fseek(fp, (long)(f->movi_pos - 4), SEEK_SET) != 0) return AVIERR_FILEWRITE_;
  avi_write_u32le(fp, (u32)(idx_start - (u64)f->movi_pos));
  if (fseek(fp, (long)idx_start, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
  u64 idx_size_off = avi_begin_chunk(fp, FCC_IDX1, false, 0);
  for (u32 n = 0; n < f->finfo.streams && n < MAX_AVI_STREAMS; ++n) {
    avi_stream_impl* s = f->streams[n];
    if (!s) continue;
    for (i32 i = 0; i <= s->last_frame; ++i) {
      avi_index_entry e = s->frames[i];
      // Index offsets are relative to the 'movi' LIST type field.
      e.offset -= f->movi_pos;
      if (fwrite(&e, 1, sizeof(e), fp) != sizeof(e)) return AVIERR_FILEWRITE_;
    }
  }
  if (!avi_end_chunk(fp, idx_size_off)) return AVIERR_FILEWRITE_;
  u64 file_end = (u64)ftell(fp);
  if (avi_truncate_file(fp, file_end) != 0) return AVIERR_FILEWRITE_;
  if (fseek(fp, (long)riff_size_off, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
  avi_write_u32le(fp, (u32)(file_end - 8));
  if (fseek(fp, 0, SEEK_END) != 0) return AVIERR_FILEWRITE_;
  // New frames appended later overwrite the (now stale) idx1; SaveFile
  // rewrites it at the new end.
  f->next_frame_pos = (u32)idx_start;
  fflush(fp);
  f->dirty = false;
  return AVIERR_OK_;
}

// Wine avifile.c EndRecord: close the open interleaved 'rec ' LIST.
static i32 TRT_GUEST_ABI avi_file_end_record(void* self) {
  avi_file_impl* f = AVI_FILE_FROM_FILE(self);
  if (!f->record_open) return AVIERR_OK_;
  FILE* fp = f->f;
  if (!fp) return AVIERR_BADHANDLE_;
  u64 end = (u64)ftell(fp);
  u64 size = end - f->record_data_off;
  if (fseek(fp, (long)f->record_size_off, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
  avi_write_u32le(fp, (u32)size);
  if (fseek(fp, (long)end, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
  if (size & 1u) {
    u8 pad = 0;
    if (fwrite(&pad, 1, 1, fp) != 1) return AVIERR_FILEWRITE_;
  }
  f->record_open = false;
  f->next_frame_pos = (u32)ftell(fp);
  return AVIERR_OK_;
}

// IPersistFile::Load: open the file on disk and parse it.
static i32 TRT_GUEST_ABI avi_persist_load(void* self, const u16* name, u32 mode) {
  avi_file_impl* f = AVI_FILE_FROM_PERSIST(self);
  if (!name) return AVIERR_BADPARAM_;
  if (f->f) return AVIERR_BADFORMAT_;  // already loaded
  f->mode = mode;
  const char* fmode = "rb";
  bool for_write = false;
  if (mode & kOfCreate) {
    fmode = "w+b";
    for_write = true;
  } else if (mode & kOfReadWrite) {
    fmode = "r+b";
    for_write = true;
  } else if (mode & kOfWrite) {
    fmode = "r+b";
    for_write = true;
  }
  FILE* fp = avi_open_host_file(nullptr, name, fmode, for_write);
  if (!fp) return AVIERR_FILEOPEN_;
  f->f = fp;
  size_t len = 0;
  while (name[len]) ++len;
  f->filename = (u16*)malloc((len + 1) * sizeof(u16));
  if (!f->filename) {
    fclose(fp);
    f->f = nullptr;
    return AVIERR_MEMORY_;
  }
  memcpy(f->filename, name, (len + 1) * sizeof(u16));
  if (mode & kOfCreate) {
    // New file: write a minimal header now so movi_pos / next_frame_pos
    // exist for the first Write; the full header is rewritten on save.
    if (fseek(fp, 0, SEEK_SET) != 0) return AVIERR_FILEWRITE_;
    avi_write_u32le(fp, FCC_RIFF);
    avi_write_u32le(fp, 0);
    avi_write_u32le(fp, FCC_AVI);
    u64 hdrl_off = avi_begin_chunk(fp, FCC_LIST, true, FCC_HDRL);
    avi_main_header mh;
    memset(&mh, 0, sizeof(mh));
    u64 avih_off = avi_begin_chunk(fp, FCC_AVIH, false, 0);
    if (fwrite(&mh, 1, sizeof(mh), fp) != sizeof(mh)) return AVIERR_FILEWRITE_;
    if (!avi_end_chunk(fp, avih_off)) return AVIERR_FILEWRITE_;
    if (!avi_end_chunk(fp, hdrl_off)) return AVIERR_FILEWRITE_;
    // Pad to AVI_HEADERSIZE.
    u64 now = (u64)ftell(fp);
    if (now < AVI_HEADERSIZE) {
      u64 junk_off = avi_begin_chunk(fp, FCC_JUNK, false, 0);
      u32 pad = (u32)(AVI_HEADERSIZE - now - 8);
      std::vector<u8> zeros(pad, 0);
      if (pad > 0 && fwrite(zeros.data(), 1, pad, fp) != pad) return AVIERR_FILEWRITE_;
      if (!avi_end_chunk(fp, junk_off)) return AVIERR_FILEWRITE_;
    }
    u64 movi_size_off = avi_begin_chunk(fp, FCC_LIST, true, FCC_MOVI);
    f->movi_pos = (u32)(movi_size_off + 4);  // offset of the 'movi' type
    f->next_frame_pos = (u32)ftell(fp);
    f->movi_data_start = f->next_frame_pos;
    // Leave the movi LIST size unpatched until SaveFile rewrites the file;
    // frames are appended at next_frame_pos.
    (void)movi_size_off;
    f->dirty = true;
    return AVIERR_OK_;
  }
  i32 hr = avi_load_file(f);
  if (hr != AVIERR_OK_) {
    fclose(fp);
    f->f = nullptr;
    free(f->filename);
    f->filename = nullptr;
    return hr;
  }
  return AVIERR_OK_;
}


}  // namespace

// ---- flat API (Wine api.c) ----
// These are declared extern "C" in bridge_avifil32.h, so they live at
// global scope (the first declaration fixes their C linkage); the COM
// internals above stay in the anonymous namespace.
void TRT_GUEST_ABI avi_AVIClearClipboard(void) {
  // Wine: AVIClearClipboard is a stub returning nothing. Ported as-is.
}
i32 TRT_GUEST_ABI avi_AVIFileInit(void) {
  // Wine: AVIFileInit is a no-op returning AVIERR_OK.
  return AVIERR_OK_;
}
void TRT_GUEST_ABI avi_AVIFileExit(void) {
  // Wine: AVIFileExit is a no-op.
}
i32 TRT_GUEST_ABI avi_AVIFileOpenA(void** ppfile, const char* szFile, u32 uMode, const void* lpHandler) {
  if (!ppfile || !szFile) return AVIERR_BADPARAM_;
  (void)lpHandler;  // handler CLSIDs are not supported (no registry)
  *ppfile = nullptr;
  if ((uMode & kOfCreate) && (uMode & kOfReadWrite) == 0 && (uMode & kOfWrite) == 0) uMode |= kOfReadWrite;
  avi_file_impl* f = avi_create_file_impl();
  if (!f) return AVIERR_MEMORY_;
  f->unk.vtbl = k_avi_unk_vtbl;
  f->file.vtbl = k_avi_file_vtbl;
  f->persist.vtbl = k_avi_persist_vtbl;
  u16 wname[512];
  avi_utf8_to_u16(szFile, wname, 512);
  i32 hr = avi_persist_load(&f->persist, wname, uMode);
  if (hr != AVIERR_OK_) {
    avi_file_destroy(f);
    return hr;
  }
  *ppfile = &f->file;
  return AVIERR_OK_;
}
i32 TRT_GUEST_ABI avi_AVIFileOpenW(void** ppfile, const u16* szFile, u32 uMode, const void* lpHandler) {
  if (!ppfile || !szFile) return AVIERR_BADPARAM_;
  (void)lpHandler;
  *ppfile = nullptr;
  if ((uMode & kOfCreate) && (uMode & kOfReadWrite) == 0 && (uMode & kOfWrite) == 0) uMode |= kOfReadWrite;
  avi_file_impl* f = avi_create_file_impl();
  if (!f) return AVIERR_MEMORY_;
  f->unk.vtbl = k_avi_unk_vtbl;
  f->file.vtbl = k_avi_file_vtbl;
  f->persist.vtbl = k_avi_persist_vtbl;
  i32 hr = avi_persist_load(&f->persist, szFile, uMode);
  if (hr != AVIERR_OK_) {
    avi_file_destroy(f);
    return hr;
  }
  *ppfile = &f->file;
  return AVIERR_OK_;
}
// Dispatch an IAVIFile method through the object's own vtable, so the
// AVIMakeFileFromStreams tmpfile (a different object type with the same
// IAVIFile layout) works through the flat API too. Slot order is the
// IAVIFile vtable: QI, AddRef, Release, Info, GetStream, CreateStream,
// WriteData, ReadData, EndRecord, DeleteStream.
using avi_file_addref_fn = u32(TRT_GUEST_ABI*)(void*);
using avi_file_release_fn = u32(TRT_GUEST_ABI*)(void*);
using avi_file_info_fn = i32(TRT_GUEST_ABI*)(void*, avi_file_info_w*, i32);
using avi_file_get_stream_fn = i32(TRT_GUEST_ABI*)(void*, void**, u32, i32);
using avi_file_create_stream_fn = i32(TRT_GUEST_ABI*)(void*, void**, const avi_stream_info_w*);
using avi_file_write_data_fn = i32(TRT_GUEST_ABI*)(void*, u32, const void*, i32);
using avi_file_read_data_fn = i32(TRT_GUEST_ABI*)(void*, u32, void*, i32*);
using avi_file_end_record_fn = i32(TRT_GUEST_ABI*)(void*);
static avi_file_addref_fn avi_file_v_addref(void* pfile) {
  return (avi_file_addref_fn)(*(void***)pfile)[1];
}
static avi_file_release_fn avi_file_v_release(void* pfile) {
  return (avi_file_release_fn)(*(void***)pfile)[2];
}
static avi_file_info_fn avi_file_v_info(void* pfile) {
  return (avi_file_info_fn)(*(void***)pfile)[3];
}
static avi_file_get_stream_fn avi_file_v_get_stream(void* pfile) {
  return (avi_file_get_stream_fn)(*(void***)pfile)[4];
}
static avi_file_create_stream_fn avi_file_v_create_stream(void* pfile) {
  return (avi_file_create_stream_fn)(*(void***)pfile)[5];
}
static avi_file_write_data_fn avi_file_v_write_data(void* pfile) {
  return (avi_file_write_data_fn)(*(void***)pfile)[6];
}
static avi_file_read_data_fn avi_file_v_read_data(void* pfile) {
  return (avi_file_read_data_fn)(*(void***)pfile)[7];
}
static avi_file_end_record_fn avi_file_v_end_record(void* pfile) {
  return (avi_file_end_record_fn)(*(void***)pfile)[8];
}

i32 TRT_GUEST_ABI avi_AVIFileInfoA(void* pfile, void* afi, i32 size) {
  if (!pfile) return AVIERR_BADPARAM_;
  if (!afi) return AVIERR_BADPARAM_;
  if (size < 0) return AVIERR_BADSIZE_;
  avi_file_info_w w;
  i32 hr = avi_file_v_info(pfile)(pfile, &w, (i32)sizeof(w));
  if (hr != AVIERR_OK_) return hr;
  avi_file_info_a a;
  memset(&a, 0, sizeof(a));
  a.max_bytes_per_sec = w.max_bytes_per_sec;
  a.flags = w.flags;
  a.caps = w.caps;
  a.streams = w.streams;
  a.suggested_buffer_size = w.suggested_buffer_size;
  a.width = w.width;
  a.height = w.height;
  a.scale = w.scale;
  a.rate = w.rate;
  a.length = w.length;
  a.edit_count = w.edit_count;
  for (size_t i = 0; i < 64; ++i) {
    a.file_type[i] = (char)(w.file_type[i] & 0xFF);
    if (w.file_type[i] == 0) break;
  }
  size_t n = (size_t)size < sizeof(a) ? (size_t)size : sizeof(a);
  memcpy(afi, &a, n);
  if ((u32)size < sizeof(a)) return AVIERR_BUFFERTOOSMALL_;
  return AVIERR_OK_;
}
i32 TRT_GUEST_ABI avi_AVIFileInfoW(void* pfile, void* afi, i32 size) {
  if (!pfile) return AVIERR_BADPARAM_;
  return avi_file_v_info(pfile)(pfile, (avi_file_info_w*)afi, size);
}
i32 TRT_GUEST_ABI avi_AVIFileGetStream(void* pfile, void** avis, u32 fccType, i32 lParam) {
  if (!pfile) return AVIERR_BADPARAM_;
  return avi_file_v_get_stream(pfile)(pfile, avis, fccType, lParam);
}
i32 TRT_GUEST_ABI avi_AVIFileCreateStreamA(void* pfile, void** ppavi, const void* psi) {
  if (!pfile) return AVIERR_BADPARAM_;
  if (!psi) return AVIERR_BADPARAM_;
  avi_stream_info_w w;
  avi_stream_info_w_from_a((const avi_stream_info_a*)psi, &w);
  return avi_file_v_create_stream(pfile)(pfile, ppavi, &w);
}
i32 TRT_GUEST_ABI avi_AVIFileCreateStreamW(void* pfile, void** avis, const void* asi) {
  if (!pfile) return AVIERR_BADPARAM_;
  return avi_file_v_create_stream(pfile)(pfile, avis, (const avi_stream_info_w*)asi);
}
i32 TRT_GUEST_ABI avi_AVIFileWriteData(void* pfile, u32 fcc, const void* lp, i32 size) {
  if (!pfile) return AVIERR_BADPARAM_;
  return avi_file_v_write_data(pfile)(pfile, fcc, lp, size);
}
i32 TRT_GUEST_ABI avi_AVIFileReadData(void* pfile, u32 fcc, void* lp, i32* size) {
  if (!pfile) return AVIERR_BADPARAM_;
  return avi_file_v_read_data(pfile)(pfile, fcc, lp, size);
}
i32 TRT_GUEST_ABI avi_AVIFileEndRecord(void* pfile) {
  if (!pfile) return AVIERR_BADPARAM_;
  return avi_file_v_end_record(pfile)(pfile);
}
u32 TRT_GUEST_ABI avi_AVIFileAddRef(void* pfile) {
  if (!pfile) return 0;
  return avi_file_v_addref(pfile)(pfile);
}
u32 TRT_GUEST_ABI avi_AVIFileRelease(void* pfile) {
  if (!pfile) return 0;
  return avi_file_v_release(pfile)(pfile);
}
u32 TRT_GUEST_ABI avi_AVIStreamAddRef(void* pstream) {
  if (!pstream) return 0;
  return avi_stream_addref(pstream);
}
u32 TRT_GUEST_ABI avi_AVIStreamRelease(void* pstream) {
  if (!pstream) return 0;
  return avi_stream_release(pstream);
}
i32 TRT_GUEST_ABI avi_AVIStreamCreate(void** ppavi, i32 lParam1, i32 lParam2, const void* pclsidHandler) {
  if (!ppavi) return AVIERR_BADPARAM_;
  (void)pclsidHandler;  // handler CLSIDs are not supported (no registry)
  *ppavi = nullptr;
  return avi_stream_create(nullptr, lParam1, lParam2);
}
i32 TRT_GUEST_ABI avi_AVIStreamInfoA(void* pstream, void* asi, i32 size) {
  if (!pstream) return AVIERR_BADPARAM_;
  if (!asi) return AVIERR_BADPARAM_;
  if (size < 0) return AVIERR_BADSIZE_;
  avi_stream_info_w w;
  i32 hr = avi_stream_info(pstream, &w, (i32)sizeof(w));
  if (hr != AVIERR_OK_) return hr;
  avi_stream_info_a a;
  avi_stream_info_a_from_w(&w, &a);
  size_t n = (size_t)size < sizeof(a) ? (size_t)size : sizeof(a);
  memcpy(asi, &a, n);
  if ((u32)size < sizeof(a)) return AVIERR_BUFFERTOOSMALL_;
  return AVIERR_OK_;
}
i32 TRT_GUEST_ABI avi_AVIStreamInfoW(void* pstream, void* asi, i32 size) {
  if (!pstream) return AVIERR_BADPARAM_;
  return avi_stream_info(pstream, (avi_stream_info_w*)asi, size);
}
i32 TRT_GUEST_ABI avi_AVIStreamFindSample(void* pstream, i32 pos, i32 flags) {
  if (!pstream) return -1;
  return avi_stream_find_sample(pstream, pos, flags);
}
i32 TRT_GUEST_ABI avi_AVIStreamReadFormat(void* pstream, i32 pos, void* format, i32* formatsize) {
  if (!pstream) return AVIERR_BADPARAM_;
  return avi_stream_read_format(pstream, pos, format, formatsize);
}
i32 TRT_GUEST_ABI avi_AVIStreamSetFormat(void* pstream, i32 pos, const void* format, i32 formatsize) {
  if (!pstream) return AVIERR_BADPARAM_;
  return avi_stream_set_format(pstream, pos, format, formatsize);
}
i32 TRT_GUEST_ABI avi_AVIStreamRead(void* pstream, i32 start, i32 samples, void* buffer,
                                    i32 buffersize, i32* bytesread, i32* samplesread) {
  if (!pstream) return AVIERR_BADPARAM_;
  return avi_stream_read(pstream, start, samples, buffer, buffersize, bytesread, samplesread);
}
i32 TRT_GUEST_ABI avi_AVIStreamWrite(void* pstream, i32 start, i32 samples, const void* buffer,
                                     i32 buffersize, u32 flags, i32* sampwritten, i32* byteswritten) {
  if (!pstream) return AVIERR_BADPARAM_;
  return avi_stream_write(pstream, start, samples, buffer, buffersize, flags, sampwritten, byteswritten);
}
i32 TRT_GUEST_ABI avi_AVIStreamReadData(void* pstream, u32 fcc, void* lp, i32* lpread) {
  if (!pstream) return AVIERR_BADPARAM_;
  return avi_stream_read_data(pstream, fcc, lp, lpread);
}
i32 TRT_GUEST_ABI avi_AVIStreamWriteData(void* pstream, u32 fcc, const void* lp, i32 size) {
  if (!pstream) return AVIERR_BADPARAM_;
  return avi_stream_write_data(pstream, fcc, lp, size);
}
void* TRT_GUEST_ABI avi_AVIStreamGetFrameOpen(void* pstream, const void* lpbiWanted) {
  if (!pstream) return nullptr;
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(pstream);
  if (s->info.fcc_type != FCC_VIDS) return nullptr;
  avi_getframe_impl* g = avi_create_getframe(s);
  if (!g) return nullptr;
  if (avi_getframe_set_format(g, (const avi_bitmap_info*)lpbiWanted, nullptr, 0, 0, -1, -1) != AVIERR_OK_) {
    avi_getframe_release(g);
    return nullptr;
  }
  return g;
}
void* TRT_GUEST_ABI avi_AVIStreamGetFrame(void* pg, i32 pos) {
  if (!pg) return nullptr;
  return avi_getframe_get_frame(pg, pos);
}
i32 TRT_GUEST_ABI avi_AVIStreamGetFrameClose(void* pg) {
  if (!pg) return AVIERR_BADPARAM_;
  avi_getframe_release(pg);
  return AVIERR_OK_;
}
i32 TRT_GUEST_ABI avi_AVIMakeCompressedStream(void** ppsCompressed, void* psSource,
                                              const void* aco, const void* pclsidHandler) {
  if (!ppsCompressed || !psSource || !aco) return AVIERR_BADPARAM_;
  (void)pclsidHandler;  // handler CLSIDs are not supported (no registry)
  *ppsCompressed = nullptr;
  const avi_compress_options* o = (const avi_compress_options*)aco;
  if (o->fcc_type == 0 || o->fcc_type == FCC_VIDS) {
    // Uncompressed (or DIB) handler: no compressor needed — passthrough.
    if (o->fcc_handler == 0 || o->fcc_handler == FCC_DIB) {
      *ppsCompressed = psSource;
      avi_stream_addref(psSource);
      return AVIERR_OK_;
    }
    // Any real compressor: none exists on the console.
    return AVIERR_UNSUPPORTED_;
  }
  // Audio: only uncompressed (NONE) passes through.
  if (o->fcc_handler == 0 || o->fcc_handler == FCC_NONE) {
    *ppsCompressed = psSource;
    avi_stream_addref(psSource);
    return AVIERR_OK_;
  }
  return AVIERR_UNSUPPORTED_;
}
i32 TRT_GUEST_ABI avi_AVIMakeFileFromStreams(void** ppfile, i32 nStreams, void** ppStreams) {
  if (!ppfile || nStreams < 0 || (nStreams > 0 && !ppStreams)) return AVIERR_BADPARAM_;
  *ppfile = nullptr;
  if (nStreams < 1) return AVIERR_BADPARAM_;
  if ((u32)nStreams > MAX_AVI_STREAMS) return AVIERR_UNSUPPORTED_;
  avi_tmpfile_impl* t = (avi_tmpfile_impl*)calloc(1, sizeof(avi_tmpfile_impl));
  if (!t) return AVIERR_MEMORY_;
  t->iface.vtbl = k_avi_tmpfile_vtbl;
  t->ref = 1;
  t->streams = (avi_stream_impl**)calloc((size_t)nStreams, sizeof(avi_stream_impl*));
  if (!t->streams) {
    free(t);
    return AVIERR_MEMORY_;
  }
  t->nstreams = (u32)nStreams;
  for (i32 i = 0; i < nStreams; ++i) {
    if (!ppStreams[i]) {
      avi_tmpfile_release(t);
      return AVIERR_BADPARAM_;
    }
    t->streams[i] = AVI_STREAM_FROM_IFACE(ppStreams[i]);
    avi_stream_addref(ppStreams[i]);
  }
  memset(&t->finfo, 0, sizeof(t->finfo));
  t->finfo.streams = (u32)nStreams;
  t->finfo.caps = AVIFILECAPS_CANREAD;
  // File info derived from the streams (Wine tmpfile.c CreateTmpFile).
  for (i32 i = 0; i < nStreams; ++i) {
    avi_stream_info_w si;
    if (avi_stream_info(ppStreams[i], &si, (i32)sizeof(si)) != AVIERR_OK_) continue;
    u32 time = si.rate ? (si.length * si.scale * 1000 / si.rate) : 0;
    if (si.fcc_type == FCC_VIDS) {
      t->finfo.width = (u32)si.frame.right;
      t->finfo.height = (u32)si.frame.bottom;
    }
    if (si.rate > t->finfo.rate) t->finfo.rate = si.rate;
    if (si.scale > t->finfo.scale) t->finfo.scale = si.scale;
    if (time > t->finfo.length) t->finfo.length = time;
  }
  *ppfile = t;
  return AVIERR_OK_;
}
static i32 avi_stream_open_from_file(void** ppavi, const char* p8, const u16* p16, u32 fccType,
                                     i32 lParam, u32 mode, const void* pclsidHandler) {
  (void)pclsidHandler;  // handler CLSIDs are not supported (no registry)
  if (!ppavi) return AVIERR_BADPARAM_;
  *ppavi = nullptr;
  void* file = nullptr;
  i32 hr;
  if (p16) hr = avi_AVIFileOpenW(&file, p16, mode, nullptr);
  else hr = avi_AVIFileOpenA(&file, p8, mode, nullptr);
  if (hr != AVIERR_OK_) return hr;
  void* stream = nullptr;
  hr = avi_file_get_stream(file, &stream, fccType, lParam);
  avi_file_iface_release(file);
  if (hr != AVIERR_OK_) return hr;
  *ppavi = stream;
  return AVIERR_OK_;
}
i32 TRT_GUEST_ABI avi_AVIStreamOpenFromFileA(void** ppavi, const char* szFile, u32 fccType,
                                            i32 lParam, u32 mode, const void* pclsidHandler) {
  if (!szFile) return AVIERR_BADPARAM_;
  return avi_stream_open_from_file(ppavi, szFile, nullptr, fccType, lParam, mode, pclsidHandler);
}
i32 TRT_GUEST_ABI avi_AVIStreamOpenFromFileW(void** ppavi, const u16* szFile, u32 fccType,
                                            i32 lParam, u32 mode, const void* pclsidHandler) {
  if (!szFile) return AVIERR_BADPARAM_;
  return avi_stream_open_from_file(ppavi, nullptr, szFile, fccType, lParam, mode, pclsidHandler);
}
i32 TRT_GUEST_ABI avi_AVIStreamBeginStreaming(void* pavi, i32 lStart, i32 lEnd, i32 lRate) {
  if (!pavi) return AVIERR_BADPARAM_;
  (void)lStart;
  (void)lEnd;
  (void)lRate;
  // Wine: without an IAVIStreaming interface this returns AVIERR_OK.
  return AVIERR_OK_;
}
i32 TRT_GUEST_ABI avi_AVIStreamEndStreaming(void* pavi) {
  if (!pavi) return AVIERR_BADPARAM_;
  return AVIERR_OK_;
}
i32 TRT_GUEST_ABI avi_AVIStreamStart(void* pstream) {
  if (!pstream) return AVIERR_BADPARAM_;
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(pstream);
  return (i32)s->info.start;
}
i32 TRT_GUEST_ABI avi_AVIStreamLength(void* pstream) {
  if (!pstream) return AVIERR_BADPARAM_;
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(pstream);
  return (i32)s->info.length;
}
i32 TRT_GUEST_ABI avi_AVIStreamSampleToTime(void* pstream, i32 lSample) {
  if (!pstream) return -1;
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(pstream);
  if (s->info.rate == 0 || s->info.scale == 0) return -1;
  // Wine api.c: clamp to stream bounds, including its high-rate rounding.
  if (lSample < (i32)s->info.start) lSample = (i32)s->info.start;
  if (lSample > (i32)(s->info.start + s->info.length))
    lSample = (i32)(s->info.start + s->info.length);
  if (s->info.rate / s->info.scale < 1000)
    return (i32)(((float)lSample * s->info.scale * 1000) / s->info.rate);
  return (i32)(((float)lSample * s->info.scale * 1000 + (s->info.rate - 1)) /
               s->info.rate);
}
i32 TRT_GUEST_ABI avi_AVIStreamTimeToSample(void* pstream, i32 lTime) {
  if (!pstream || lTime < 0) return -1;
  avi_stream_impl* s = AVI_STREAM_FROM_IFACE(pstream);
  if (s->info.scale == 0) return -1;
  i32 sample;
  if (s->info.rate / s->info.scale < 1000)
    sample = (i32)(((float)s->info.rate * lTime) / (s->info.scale * 1000));
  else
    sample = (i32)(((float)s->info.rate * lTime + (s->info.scale * 1000 - 1)) /
                   (s->info.scale * 1000));
  if (sample < (i32)s->info.start) sample = (i32)s->info.start;
  if (sample > (i32)(s->info.start + s->info.length))
    sample = (i32)(s->info.start + s->info.length);
  return sample;
}
i32 TRT_GUEST_ABI avi_AVIBuildFilterA(char* szFilter, i32 cbFilter, i32 fSaving) {
  // No file dialog on the console; Wine's AVISave path relies on the dialog
  // the game itself shows, so this reports that no filter was built.
  (void)szFilter;
  (void)cbFilter;
  (void)fSaving;
  return AVIERR_UNSUPPORTED_;
}
i32 TRT_GUEST_ABI avi_AVIBuildFilterW(u16* szFilter, i32 cbFilter, i32 fSaving) {
  (void)szFilter;
  (void)cbFilter;
  (void)fSaving;
  return AVIERR_UNSUPPORTED_;
}
i32 TRT_GUEST_ABI avi_AVISaveOptions(void* hWnd, u32 uFlags, i32 nStreams, void** ppavi, void** ppOptions) {
  // No UI on the console: no compression options dialog can be shown, so
  // this returns FALSE (no options chosen), as if the user cancelled.
  (void)hWnd;
  (void)uFlags;
  (void)nStreams;
  (void)ppavi;
  (void)ppOptions;
  return 0;
}
i32 TRT_GUEST_ABI avi_AVISaveOptionsFree(i32 nStreams, void** ppOptions) {
  // Wine: free lpParms and lpFormat for every stream, clear VALID.
  if (!ppOptions) return AVIERR_BADPARAM_;
  for (i32 i = 0; i < nStreams; ++i) {
    avi_compress_options* o = (avi_compress_options*)ppOptions[i];
    if (!o) continue;
    free(o->parms);
    o->parms = nullptr;
    o->parms_size = 0;
    free(o->format);
    o->format = nullptr;
    o->format_size = 0;
    o->flags &= ~AVICOMPRESSF_VALID;
  }
  return AVIERR_OK_;
}

// ---- registration ----
static const trt_named_fn k_avi_fns[] = {
    // AVIClearClipboard is a no-op (Wine stub) — never emit a trace line.
    {"AVIClearClipboard", (void*)&avi_AVIClearClipboard, TRT_IMPL_NAMED_SILENT},
    {"AVIFileInit", (void*)&avi_AVIFileInit, TRT_IMPL_NAMED_SILENT},
    {"AVIFileExit", (void*)&avi_AVIFileExit, TRT_IMPL_NAMED_SILENT},
    {"AVIFileOpenA", (void*)&avi_AVIFileOpenA},
    {"AVIFileOpenW", (void*)&avi_AVIFileOpenW},
    {"AVIFileInfoA", (void*)&avi_AVIFileInfoA},
    {"AVIFileInfoW", (void*)&avi_AVIFileInfoW},
    {"AVIFileGetStream", (void*)&avi_AVIFileGetStream},
    {"AVIFileCreateStreamA", (void*)&avi_AVIFileCreateStreamA},
    {"AVIFileCreateStreamW", (void*)&avi_AVIFileCreateStreamW},
    {"AVIFileWriteData", (void*)&avi_AVIFileWriteData},
    {"AVIFileReadData", (void*)&avi_AVIFileReadData},
    {"AVIFileEndRecord", (void*)&avi_AVIFileEndRecord},
    {"AVIFileAddRef", (void*)&avi_AVIFileAddRef},
    {"AVIFileRelease", (void*)&avi_AVIFileRelease},
    {"AVIStreamAddRef", (void*)&avi_AVIStreamAddRef},
    {"AVIStreamRelease", (void*)&avi_AVIStreamRelease},
    {"AVIStreamCreate", (void*)&avi_AVIStreamCreate},
    {"AVIStreamInfoA", (void*)&avi_AVIStreamInfoA},
    {"AVIStreamInfoW", (void*)&avi_AVIStreamInfoW},
    {"AVIStreamFindSample", (void*)&avi_AVIStreamFindSample},
    {"AVIStreamReadFormat", (void*)&avi_AVIStreamReadFormat},
    {"AVIStreamSetFormat", (void*)&avi_AVIStreamSetFormat},
    {"AVIStreamRead", (void*)&avi_AVIStreamRead},
    {"AVIStreamWrite", (void*)&avi_AVIStreamWrite},
    {"AVIStreamReadData", (void*)&avi_AVIStreamReadData},
    {"AVIStreamWriteData", (void*)&avi_AVIStreamWriteData},
    {"AVIStreamGetFrameOpen", (void*)&avi_AVIStreamGetFrameOpen},
    {"AVIStreamGetFrame", (void*)&avi_AVIStreamGetFrame},
    {"AVIStreamGetFrameClose", (void*)&avi_AVIStreamGetFrameClose},
    {"AVIMakeCompressedStream", (void*)&avi_AVIMakeCompressedStream},
    {"AVIMakeFileFromStreams", (void*)&avi_AVIMakeFileFromStreams},
    {"AVIStreamOpenFromFileA", (void*)&avi_AVIStreamOpenFromFileA},
    {"AVIStreamOpenFromFileW", (void*)&avi_AVIStreamOpenFromFileW},
    {"AVIStreamBeginStreaming", (void*)&avi_AVIStreamBeginStreaming},
    {"AVIStreamEndStreaming", (void*)&avi_AVIStreamEndStreaming},
    {"AVIStreamStart", (void*)&avi_AVIStreamStart},
    {"AVIStreamLength", (void*)&avi_AVIStreamLength},
    {"AVIStreamSampleToTime", (void*)&avi_AVIStreamSampleToTime},
    {"AVIStreamTimeToSample", (void*)&avi_AVIStreamTimeToSample},
    {"AVIBuildFilterA", (void*)&avi_AVIBuildFilterA},
    {"AVIBuildFilterW", (void*)&avi_AVIBuildFilterW},
    {"AVISaveOptions", (void*)&avi_AVISaveOptions, TRT_IMPL_NAMED_SILENT},
    {"AVISaveOptionsFree", (void*)&avi_AVISaveOptionsFree, TRT_IMPL_NAMED_SILENT},
    {nullptr, nullptr, TRT_IMPL_REAL},
};

extern "C" int trt_bridge_register_avifil32(void) {
  trt_module_register("avifil32.dll", TRT_ROUTE_BUILTIN, k_avi_fns,
                      (int)(sizeof(k_avi_fns) / sizeof(k_avi_fns[0])) - 1);
  return 0;
}
