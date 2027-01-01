// tiramisu/src/trt/x86_pe32_media.cpp
// PE32 (32-bit) COM and WinMM marshaling for DirectDraw7, DirectSound8 and
// waveOut. Guest COM objects are proxy records in the 4 GB guest arena whose
// vtables hold trap VAs; the traps dispatch back here, translate guest
// pointers/layouts, call the 64-bit bridge implementations and wrap returned
// objects back into guest proxies.

#include "x86_cpu.h"
#include "trt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define TRT_MEDIA_ABI
#elif defined(__x86_64__) && defined(__clang__)
#define TRT_MEDIA_ABI __attribute__((ms_abi))
#else
#define TRT_MEDIA_ABI
#endif

extern "C" {
int TRT_MEDIA_ABI trt_DirectDrawCreate(void* guid, void** out_dd, void* unk);
int TRT_MEDIA_ABI trt_DirectDrawCreateEx(void* guid, void** out_dd,
                                         const void* iid, void* unk);
int TRT_MEDIA_ABI trt_DirectDrawCreateClipper(u32 flags, void** out, void* unk);
int TRT_MEDIA_ABI dd_QI(void* self, const void* iid, void** ppv);
u32 TRT_MEDIA_ABI dd_AR(void* self);
u32 TRT_MEDIA_ABI dd_Rel(void* self);
int TRT_MEDIA_ABI dd_Compact(void* self);
int TRT_MEDIA_ABI dd_CreateClipper(void* self, u32 flags, void** out, void* outer);
int TRT_MEDIA_ABI dd_CreatePalette(void* self, u32 flags, void* entries,
                                   void** out, void* outer);
int TRT_MEDIA_ABI dd_CreateSurface(void* self, void* desc, void*** out,
                                   void* outer);
int TRT_MEDIA_ABI dd_DuplicateSurface(void* self, void* src, void** out);
int TRT_MEDIA_ABI dd_EnumDisplayModes(void* self, u32 flags, void* filter,
                                      void* ctx, void* cb);
int TRT_MEDIA_ABI dd_EnumSurfaces(void* self, u32 flags, void* desc, void* ctx,
                                  void* cb);
int TRT_MEDIA_ABI dd_FlipToGDISurface(void* self);
int TRT_MEDIA_ABI dd_GetCaps(void* self, void* driver, void* hel);
int TRT_MEDIA_ABI dd_GetDisplayMode(void* self, void* desc);
int TRT_MEDIA_ABI dd_GetFourCCCodes(void* self, u32* count, void* codes);
int TRT_MEDIA_ABI dd_GetGDISurface(void* self, void** out);
int TRT_MEDIA_ABI dd_GetMonitorFrequency(void* self, u32* out);
int TRT_MEDIA_ABI dd_GetScanLine(void* self, u32* out);
int TRT_MEDIA_ABI dd_GetVerticalBlankStatus(void* self, u32* out);
int TRT_MEDIA_ABI dd_Initialize(void* self, const void* guid, void* unk);
int TRT_MEDIA_ABI dd_RestoreDisplayMode(void* self);
int TRT_MEDIA_ABI dd_SetCooperativeLevel(void* self, void* hwnd, u32 flags);
int TRT_MEDIA_ABI dd_SetDisplayMode(void* self, u32 w, u32 h, u32 bpp,
                                    u32 refresh, u32 flags);
int TRT_MEDIA_ABI dd_WaitForVerticalBlank(void* self, u32 flags, void* ev);
int TRT_MEDIA_ABI dd_GetAvailableVidMem(void* self, void* caps, u32* total,
                                        u32* free_);
int TRT_MEDIA_ABI dd_GetSurfaceFromDC(void* self, void* hdc, void** out);
int TRT_MEDIA_ABI dd_RestoreAllSurfaces(void* self);
int TRT_MEDIA_ABI dd_TestCooperativeLevel(void* self);
int TRT_MEDIA_ABI dd_GetDeviceIdentifier(void* self, void* out, u32 flags);
int TRT_MEDIA_ABI dd_StartModeTest(void* self, void* modes, u32 flags);
int TRT_MEDIA_ABI dd_EvaluateMode(void* self, u32 flags, u32* timeout);

int TRT_MEDIA_ABI dds_AddAttachedSurface(void* self, void* other);
int TRT_MEDIA_ABI dds_AddOverlayDirtyRect(void* self, void* rect);
int TRT_MEDIA_ABI dds_Blt(void* self, void* dst_rect, void* src,
                          void* src_rect, u32 flags, void* fx);
int TRT_MEDIA_ABI dds_BltBatch(void* self, void* batch, u32 count, u32 flags,
                               void* fx);
int TRT_MEDIA_ABI dds_BltFast(void* self, u32 dx, u32 dy, void* src,
                              void* src_rect, u32 flags);
int TRT_MEDIA_ABI dds_DeleteAttachedSurface(void* self, u32 flags, void* other);
int TRT_MEDIA_ABI dds_EnumAttachedSurfaces(void* self, void* ctx, void* cb);
int TRT_MEDIA_ABI dds_EnumOverlayZOrders(void* self, u32 flags, void* ctx,
                                         void* cb);
int TRT_MEDIA_ABI dds_Flip(void* self, void* override_surf, u32 flags);
int TRT_MEDIA_ABI dds_GetAttachedSurface(void* self, void* caps, void** out);
int TRT_MEDIA_ABI dds_GetBltStatus(void* self, u32 flags);
int TRT_MEDIA_ABI dds_GetCaps(void* self, void* caps);
int TRT_MEDIA_ABI dds_GetClipper(void* self, void** out);
int TRT_MEDIA_ABI dds_GetColorKey(void* self, u32 flags, void* out);
int TRT_MEDIA_ABI dds_GetDC(void* self, void* hdc_out);
int TRT_MEDIA_ABI dds_GetFlipStatus(void* self, u32 flags);
int TRT_MEDIA_ABI dds_GetOverlayPosition(void* self, i32* x, i32* y);
int TRT_MEDIA_ABI dds_GetPalette(void* self, void** out);
int TRT_MEDIA_ABI dds_GetPixelFormat(void* self, void* out);
int TRT_MEDIA_ABI dds_GetSurfaceDesc(void* self, void* out);
int TRT_MEDIA_ABI dds_Initialize(void* self, const void* dd, void* desc,
                                 u32 flags);
int TRT_MEDIA_ABI dds_IsLost(void* self);
int TRT_MEDIA_ABI dds_Lock(void* self, void* rect, void* desc_out, u32 flags,
                           void* hdc);
int TRT_MEDIA_ABI dds_ReleaseDC(void* self, void* hdc);
int TRT_MEDIA_ABI dds_Restore(void* self);
int TRT_MEDIA_ABI dds_SetClipper(void* self, void* clip);
int TRT_MEDIA_ABI dds_SetColorKey(void* self, u32 flags, void* ck);
int TRT_MEDIA_ABI dds_SetOverlayPosition(void* self, i32 x, i32 y);
int TRT_MEDIA_ABI dds_SetPalette(void* self, void* pal);
int TRT_MEDIA_ABI dds_Unlock(void* self, void* ptr);
int TRT_MEDIA_ABI dds_UpdateOverlay(void* self, void* src_rect, void* dst,
                                    void* dst_rect, u32 flags, void* fx);
int TRT_MEDIA_ABI dds_UpdateOverlayDisplay(void* self, u32 flags);
int TRT_MEDIA_ABI dds_UpdateOverlayZOrder(void* self, u32 flags, void* ref);
int TRT_MEDIA_ABI dds_GetDDInterface(void* self, void** out);
int TRT_MEDIA_ABI dds_PageLock(void* self, u32 flags);
int TRT_MEDIA_ABI dds_PageUnlock(void* self, u32 flags);
int TRT_MEDIA_ABI dds_SetSurfaceDesc(void* self, void* desc, u32 flags);
int TRT_MEDIA_ABI dds_SetPrivateData(void* self, const void* guid, void* data,
                                     u32 size, u32 flags);
int TRT_MEDIA_ABI dds_GetPrivateData(void* self, const void* guid, void* data,
                                     u32* size);
int TRT_MEDIA_ABI dds_FreePrivateData(void* self, const void* guid);
int TRT_MEDIA_ABI dds_GetUniquenessValue(void* self, u32* out);
int TRT_MEDIA_ABI dds_ChangeUniquenessValue(void* self, u32 value);
int TRT_MEDIA_ABI dds_SetPriority(void* self, u32 priority);
int TRT_MEDIA_ABI dds_GetPriority(void* self, u32* out);
int TRT_MEDIA_ABI dds_SetLOD(void* self, u32 lod);
int TRT_MEDIA_ABI dds_GetLOD(void* self, u32* out);

int TRT_MEDIA_ABI ddcl_GetClipList(void* self, void* rect, void* list,
                                   u32* size);
int TRT_MEDIA_ABI ddcl_GetHWnd(void* self, u64* out);
int TRT_MEDIA_ABI ddcl_IsClipListChanged(void* self, u32* out);
int TRT_MEDIA_ABI ddcl_SetClipList(void* self, const void* list, u32 flags);
int TRT_MEDIA_ABI ddcl_SetHWnd(void* self, u32 flags, u64 hwnd);

int TRT_MEDIA_ABI ddpa_GetCaps(void* self, u32* out);
int TRT_MEDIA_ABI ddpa_GetEntries(void* self, u32 flags, u32 base, u32 count,
                                  void* entries);
int TRT_MEDIA_ABI ddpa_SetEntries(void* self, u32 flags, u32 start, u32 count,
                                  const void* entries);

int TRT_MEDIA_ABI ddgamma_GetGammaRamp(void* self, u32 flags, void* ramp);
int TRT_MEDIA_ABI ddgamma_SetGammaRamp(void* self, u32 flags, const void* ramp);

int TRT_MEDIA_ABI trt_DirectSoundCreate(const void* guid, void** out_ds,
                                        void* unk);
int TRT_MEDIA_ABI trt_DirectSoundCreate8(const void* guid, void** out_ds,
                                         void* unk);
u32 TRT_MEDIA_ABI trt_DirectSoundEnumerateW(void* cb, void* ctx);
u32 TRT_MEDIA_ABI trt_DirectSoundEnumerateA(void* cb, void* ctx);
int TRT_MEDIA_ABI ds_QI(void* self, const void* iid, void** ppv);
u32 TRT_MEDIA_ABI ds_AR(void* self);
u32 TRT_MEDIA_ABI ds_Rel(void* self);
int TRT_MEDIA_ABI ds_CreateSoundBuffer(void* self, const void* desc,
                                       void** out_buf, void* outer);
int TRT_MEDIA_ABI ds_GetCaps(void* self, void* caps);
int TRT_MEDIA_ABI ds_DuplicateSoundBuffer(void* self, void* src, void** out);
int TRT_MEDIA_ABI ds_SetCooperativeLevel(void* self, void* hwnd, u32 level);
int TRT_MEDIA_ABI ds_Compact(void* self);
int TRT_MEDIA_ABI ds_GetSpeakerConfig(void* self, u32* out);
int TRT_MEDIA_ABI ds_SetSpeakerConfig(void* self, u32 conf);
int TRT_MEDIA_ABI ds_Initialize(void* self, const void* guid, void* unk);
int TRT_MEDIA_ABI ds_VerifyCertification(void* self, u32* out);
int TRT_MEDIA_ABI dsb_GetCaps(void* self, void* caps);
int TRT_MEDIA_ABI dsb_GetCurrentPosition(void* self, u32* play, u32* write);
int TRT_MEDIA_ABI dsb_GetFormat(void* self, void* wfx, u32* size);
int TRT_MEDIA_ABI dsb_GetVolume(void* self, i32* out);
int TRT_MEDIA_ABI dsb_GetPan(void* self, i32* out);
int TRT_MEDIA_ABI dsb_GetFrequency(void* self, u32* out);
int TRT_MEDIA_ABI dsb_GetStatus(void* self, u32* out);
int TRT_MEDIA_ABI dsb_Initialize(void* self, const void* ds, void* desc);
int TRT_MEDIA_ABI dsb_Lock(void* self, u32 offset, u32 bytes, void** ptr1,
                           u32* bytes1, void** ptr2, u32* bytes2, u32 flags);
int TRT_MEDIA_ABI dsb_Play(void* self, u32 r1, u32 r2, u32 flags);
int TRT_MEDIA_ABI dsb_SetCurrentPosition(void* self, u32 pos);
int TRT_MEDIA_ABI dsb_SetFormat(void* self, const void* wfx);
int TRT_MEDIA_ABI dsb_SetVolume(void* self, i32 v);
int TRT_MEDIA_ABI dsb_SetPan(void* self, i32 v);
int TRT_MEDIA_ABI dsb_SetFrequency(void* self, u32 f);
int TRT_MEDIA_ABI dsb_Stop(void* self);
int TRT_MEDIA_ABI dsb_Unlock(void* self, void* ptr1, u32 bytes1, void* ptr2,
                             u32 bytes2);
int TRT_MEDIA_ABI dsb_Restore(void* self);
int TRT_MEDIA_ABI dsb_SetFX(void* self, u32 count, const void* desc, void* out);
int TRT_MEDIA_ABI dsb_GetObjectInPath(void* self, const void* guid, u32 index,
                                      const void* iid, void** out);

u32 TRT_MEDIA_ABI trt_waveOutGetNumDevs(void);
u32 TRT_MEDIA_ABI trt_waveOutGetDevCapsW(u64 dev, void* caps, u32 size);
u32 TRT_MEDIA_ABI trt_waveOutGetDevCapsA(u64 dev, void* caps, u32 size);
u32 TRT_MEDIA_ABI trt_waveOutOpen(u64* handle, u32 dev, u64 fmt, u64 cb,
                                  u64 inst, u32 flags);
u32 TRT_MEDIA_ABI trt_waveOutWrite(u64 hwo, void* hdr, u32 cb);
u32 TRT_MEDIA_ABI trt_waveOutClose(u64 hwo);
u32 TRT_MEDIA_ABI trt_waveOutReset(u64 hwo);
u32 TRT_MEDIA_ABI trt_waveOutGetPosition(u64 hwo, void* time, u32 size);
u32 TRT_MEDIA_ABI trt_waveOutSetVolume(u64 dev, u32 vol);
u32 TRT_MEDIA_ABI trt_waveOutGetVolume(u64 dev, u32* vol);
u32 TRT_MEDIA_ABI trt_waveOutPause(u64 hwo);
u32 TRT_MEDIA_ABI trt_waveOutRestart(u64 hwo);
u32 TRT_MEDIA_ABI trt_waveOutBreakLoop(u64 hwo);
u32 TRT_MEDIA_ABI trt_waveOutGetID(u64 hwo, u32* dev);
int TRT_STDCALL trt_SetEvent(u64 handle);
}

extern "C" char x86_pe32_media_marker;
char x86_pe32_media_marker = 0;

namespace {

enum IfaceKind : u8 {
  K_DD7 = 1,
  K_SURFACE = 2,
  K_CLIPPER = 3,
  K_PALETTE = 4,
  K_GAMMA = 5,
  K_DS8 = 6,
  K_DSBUF = 7,
};

constexpr u32 kDdOk = 0;
constexpr u32 kDdErrInvalidParam = 0x80070057u;
constexpr u32 kDdErrOutOfMemory = 0x8007000Eu;
constexpr u32 kDdErrNotImpl = 0x80004001u;
constexpr u32 kDdErrUnsupported = 0x80004025u;
constexpr u32 kDdErrAlreadyInit = 0x88760005u;

constexpr u32 kDsOk = 0;
constexpr u32 kDsErrInvalidParam = 0x80070057u;
constexpr u32 kDsErrOutOfMemory = 0x8007000Eu;
constexpr u32 kDsErrNotImpl = 0x80004001u;
constexpr u32 kDsErrNoInterface = 0x80004002u;
constexpr u32 kDsErrUnsupported = 0x80004025u;

constexpr u32 kWaveGuestHandle = 0x574F0001u;

bool mod_ieq(const char* a, const char* b) {
  if (!a || !b) return false;
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
    ++a; ++b;
  }
  return *a == *b;
}

const u8 kIidIUnknown[16] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                             0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46};
const u8 kIidDirectSound[16] = {0x83,0xFA,0x9A,0x27,0x81,0x49,0xCE,0x11,
                                0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
const u8 kIidDirectSound8[16] = {0x93,0x7E,0x0A,0xC5,0x95,0xF3,0x34,0x48,
                                 0x9E,0xF6,0x7F,0xA9,0x9D,0xE5,0x09,0x66};
const u8 kIidDirectSoundBuffer[16] = {0x85,0xFA,0x9A,0x27,0x81,0x49,0xCE,0x11,
                                      0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60};
const u8 kIidDirectSoundBuffer8[16] = {0x49,0xA4,0x25,0x68,0x24,0x75,0x82,0x4D,
                                       0x92,0x0F,0x50,0xE3,0x6A,0xB3,0xAB,0x1E};

// Each entry is the SDK vtable slot's argument count INCLUDING the `this`
// pointer (the x86 guest pushes `this` first), which is exactly what the
// interpreter must pop after the trap returns. Keep them in sync with the
// COM interfaces, not with the convenience signatures below.
const u8 kDd7Arity[30] = {
    3,1,1,1,4,5,4,3,5,5,1,3,2,3,2,2,2,2,2,1,3,6,3,4,3,1,1,3,3,3};
const u8 kDdsArity[49] = {
    3,1,1,2,2,6,4,6,3,3,4,3,3,2,2,2,3,2,2,3,2,2,2,4,1,5,2,1,2,3,3,2,2,6,
    2,3,2,2,2,3,5,4,2,2,1,2,2,2,2};
const u8 kClArity[9] = {3,1,1,4,2,3,2,3,3};
const u8 kPaArity[7] = {3,1,1,2,5,4,5};
const u8 kGaArity[5] = {3,1,1,3,3};
const u8 kDs8Arity[12] = {3,1,1,4,2,3,3,1,2,2,2,2};
const u8 kDsbArity[24] = {
    3,1,1,2,3,4,2,2,2,2,3,8,4,2,2,2,2,2,1,5,1,4,4,5};

struct Proxy {
  u32 gva = 0;
  u32 vtbl = 0;
  void* host = nullptr;
  u8 kind = 0;
  u32 refs = 0;
  bool alive = false;
};

struct Shadow {
  u32 va = 0;
  u32 bytes = 0;
};

struct DdShadow : Shadow {
  void* lock_host = nullptr;
  u32 lock_len = 0;
  bool locked = false;
};

struct DsShadow : Shadow {
  void* lock_host1 = nullptr;
  void* lock_host2 = nullptr;
  u32 lock_off1 = 0;
  u32 lock_len1 = 0;
  u32 lock_len2 = 0;
  bool locked = false;
};

struct World {
  u8* mem_base = nullptr;
  std::vector<Proxy> proxies;
  std::unordered_map<void*, DdShadow> dd_shadow;
  std::unordered_map<void*, DsShadow> ds_shadow;
  u32 vt_dd7 = 0;
  u32 vt_dds = 0;
  u32 vt_cl = 0;
  u32 vt_pa = 0;
  u32 vt_ga = 0;
  u32 vt_ds8 = 0;
  u32 vt_dsb = 0;
  bool vt_ready = false;
  u64 wave_host = 0;
  u32 wave_guest = 0;
  u32 wave_cb = 0;
  u32 wave_inst = 0;
  u32 wave_flags = 0;
  bool wave_open = false;
};

World g_w;
std::recursive_mutex g_mu;

bool seat(x86_context* ctx, u32 va, u32 n) {
  if (!ctx || !ctx->mem.base || !va || !n) return false;
  return (u64)va + (u64)n <= (1ull << 32);
}

void wr32(x86_context* ctx, u32 va, u32 v) {
  if (seat(ctx, va, 4)) memcpy(ctx->mem.base + va, &v, 4);
}
u32 rd32(x86_context* ctx, u32 va) {
  u32 v = 0;
  if (seat(ctx, va, 4)) memcpy(&v, ctx->mem.base + va, 4);
  return v;
}
void wr16(x86_context* ctx, u32 va, u16 v) {
  if (seat(ctx, va, 2)) memcpy(ctx->mem.base + va, &v, 2);
}

u8* hptr(x86_context* ctx, u32 va) {
  return (va && ctx && ctx->mem.base && seat(ctx, va, 1))
             ? ctx->mem.base + va
             : nullptr;
}

void ensure_world(x86_context* ctx) {
  if (g_w.mem_base != ctx->mem.base) {
    g_w = World{};
    g_w.mem_base = ctx->mem.base;
  }
}

u32 make_vtable(x86_context* ctx, const char* module, const char* prefix,
                const u8* arity, u32 count) {
  (void)arity;
  const u32 bytes = count * 4u;
  const u32 va = x86_guest_alloc(ctx, bytes, 1);
  if (!va) return 0;
  for (u32 i = 0; i < count; ++i) {
    char sym[48];
    snprintf(sym, sizeof(sym), "%s:%u", prefix, i);
    const u32 trap = trt_pe32_bind_dynamic(module, sym, 0,
                                           (void*)&x86_pe32_media_marker);
    if (!trap) return 0;
    wr32(ctx, va + i * 4u, trap);
  }
  return va;
}

void ensure_vtables(x86_context* ctx) {
  if (g_w.vt_ready) return;
  g_w.vt_dd7 = make_vtable(ctx, "pe32ddraw", "dd7", kDd7Arity, 30);
  g_w.vt_dds = make_vtable(ctx, "pe32ddraw", "dds", kDdsArity, 49);
  g_w.vt_cl = make_vtable(ctx, "pe32ddraw", "ddcl", kClArity, 9);
  g_w.vt_pa = make_vtable(ctx, "pe32ddraw", "ddpa", kPaArity, 7);
  g_w.vt_ga = make_vtable(ctx, "pe32ddraw", "ddg", kGaArity, 5);
  g_w.vt_ds8 = make_vtable(ctx, "pe32dsound", "ds8", kDs8Arity, 12);
  g_w.vt_dsb = make_vtable(ctx, "pe32dsound", "dsb", kDsbArity, 24);
  g_w.vt_ready = true;
}

u32 vtbl_for_kind(u8 kind) {
  switch (kind) {
    case K_DD7: return g_w.vt_dd7;
    case K_SURFACE: return g_w.vt_dds;
    case K_CLIPPER: return g_w.vt_cl;
    case K_PALETTE: return g_w.vt_pa;
    case K_GAMMA: return g_w.vt_ga;
    case K_DS8: return g_w.vt_ds8;
    case K_DSBUF: return g_w.vt_dsb;
    default: return 0;
  }
}

Proxy* find_proxy(x86_context* ctx, u32 gva) {
  if (!seat(ctx, gva, 8)) return nullptr;
  const u32 id = rd32(ctx, gva + 4);
  if (id == 0 || id > g_w.proxies.size()) return nullptr;
  Proxy& p = g_w.proxies[id - 1];
  if (!p.alive || p.gva != gva) return nullptr;
  if (rd32(ctx, gva) != p.vtbl) return nullptr;
  return &p;
}

void free_shadow_u32(x86_context* ctx, u32& va) {
  if (va) {
    x86_guest_free(ctx, va);
    va = 0;
  }
}

u32 proxy_for(x86_context* ctx, void* host, u8 kind, bool add_ref) {
  if (!host) return 0;
  for (auto& p : g_w.proxies) {
    if (p.alive && p.host == host && p.kind == kind) {
      if (add_ref) ++p.refs;
      return p.gva;
    }
  }
  ensure_vtables(ctx);
  const u32 vt = vtbl_for_kind(kind);
  if (!vt) return 0;
  const u32 gva = x86_guest_alloc(ctx, 8, 1);
  if (!gva) return 0;
  const u32 id = (u32)g_w.proxies.size() + 1u;
  wr32(ctx, gva, vt);
  wr32(ctx, gva + 4, id);
  Proxy p;
  p.gva = gva;
  p.vtbl = vt;
  p.host = host;
  p.kind = kind;
  p.refs = 1;
  p.alive = true;
  g_w.proxies.push_back(p);
  return gva;
}

void drop_proxy_shadow(x86_context* ctx, const Proxy& p) {
  if (p.kind == K_SURFACE) {
    auto it = g_w.dd_shadow.find(p.host);
    if (it != g_w.dd_shadow.end()) {
      free_shadow_u32(ctx, it->second.va);
      g_w.dd_shadow.erase(it);
    }
  } else if (p.kind == K_DSBUF) {
    auto it = g_w.ds_shadow.find(p.host);
    if (it != g_w.ds_shadow.end()) {
      free_shadow_u32(ctx, it->second.va);
      g_w.ds_shadow.erase(it);
    }
  }
}

void* ptr_host(x86_context* ctx, u32 gva, u8 want_kind = 0) {
  if (!gva) return nullptr;
  Proxy* p = find_proxy(ctx, gva);
  if (!p) return nullptr;
  if (want_kind && p->kind != want_kind) return nullptr;
  return p->host;
}

void write_desc_lp32(x86_context* ctx, u8* desc, u32 size, u32 lp_off,
                     u32 guest_va) {
  if (!desc) return;
  if (lp_off + 8 <= size) {
    memcpy(desc + lp_off, &guest_va, 4);
    const u32 z = 0;
    memcpy(desc + lp_off + 4, &z, 4);
  } else if (lp_off + 4 <= size) {
    memcpy(desc + lp_off, &guest_va, 4);
  }
  (void)ctx;
}

bool desc_offsets(u32 size, u32* lp_off, u32* caps_off) {
  switch (size) {
    case 108: *lp_off = 36; *caps_off = 104; return true;
    case 116: *lp_off = 40; *caps_off = 112; return true;
    case 120: *lp_off = 32; *caps_off = 104; return true;
    case 124: *lp_off = 36; *caps_off = 104; return true;
    case 136: *lp_off = 40; *caps_off = 112; return true;
    default: return false;
  }
}

void pf_words(u32 bits, u32 rm, u32 gm, u32 bm, u32 am, u32 pf[8]) {
  pf[0] = 32;
  pf[2] = 0;
  pf[3] = bits;
  if (bits == 8) {
    pf[1] = 0x20u;
    pf[4] = pf[5] = pf[6] = pf[7] = 0;
  } else {
    pf[1] = 0x40u | (am ? 1u : 0u);
    pf[4] = rm; pf[5] = gm; pf[6] = bm; pf[7] = am;
  }
}

void write_desc_guest(u8* d, u32 size, u32 flags, u32 h, u32 w, u32 pitch,
                      u32 back_count, u32 refresh, u32 lp_guest, u32 caps,
                      const u32 pf[8]) {
  memset(d, 0, size);
  u32* p = (u32*)d;
  p[0] = size;
  p[1] = flags;
  p[2] = h;
  p[3] = w;
  p[4] = pitch;
  p[5] = back_count;
  p[6] = refresh;
  u32 lp_off = 0, caps_off = 0;
  if (!desc_offsets(size, &lp_off, &caps_off)) return;
  if (lp_guest) memcpy(d + lp_off, &lp_guest, 4);
  const u32 pf_off = (size == 116 || size == 136) ? 80 : 72;
  memcpy(d + pf_off, pf, 32);
  memcpy(d + caps_off, &caps, 4);
}

u32 dd_enum_modes_guest(x86_context* ctx, u32 flags, u32 filter_va, u32 ctx_va,
                        u32 cb_va) {
  if (!cb_va) return kDdErrInvalidParam;
  u32 size = 124;
  u32 f_flags = 0, f_w = 0, f_h = 0, f_bits = 0, f_refresh = 0;
  if (filter_va) {
    size = rd32(ctx, filter_va);
    u32 lp_off = 0, caps_off = 0;
    if (!desc_offsets(size, &lp_off, &caps_off)) return kDdErrInvalidParam;
    f_flags = rd32(ctx, filter_va + 4);
    f_h = rd32(ctx, filter_va + 8);
    f_w = rd32(ctx, filter_va + 12);
    f_refresh = rd32(ctx, filter_va + 24);
    if (f_flags & 0x1000u)
      f_bits = rd32(ctx, filter_va + ((size == 116 || size == 136) ? 80 : 72) + 12);
  }
  static const u32 kModes[][2] = {
      {640, 480}, {800, 600}, {1024, 768}, {1280, 720},
      {1280, 1024}, {1600, 900}, {1920, 1080}};
  const u32 refresh = (flags & 1u) ? 60 : 0;
  const u32 buf = x86_guest_alloc(ctx, 136, 1);
  if (!buf) return kDdErrOutOfMemory;
  u32 hr = kDdOk;
  for (const auto& m : kModes) {
    for (u32 bits : {16u, 32u}) {
      if ((f_flags & 0x4u) && f_w != m[0]) continue;
      if ((f_flags & 0x2u) && f_h != m[1]) continue;
      if ((f_flags & 0x1000u) && f_bits && f_bits != bits) continue;
      if ((f_flags & 0x40000u) && f_refresh && f_refresh != 60) continue;
      u32 pf[8];
      if (bits == 16)
        pf_words(16, 0xF800, 0x07E0, 0x001F, 0, pf);
      else
        pf_words(32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0, pf);
      write_desc_guest(ctx->mem.base + buf, size,
                       0x1u | 0x2u | 0x4u | 0x8u | 0x1000u |
                           (refresh ? 0x40000u : 0),
                       m[1], m[0], m[0] * (bits / 8), 0, refresh, 0, 0x200u,
                       pf);
      const u32 ca[2] = {buf, ctx_va};
      const u32 cont = x86_call_guest(ctx, cb_va, ca, 2);
      if ((cont & 0xFFFFu) == 0) break;
    }
    if (!ctx->running) break;
  }
  x86_guest_free(ctx, buf);
  return hr;
}

u32 dd_enumerate_guest(x86_context* ctx, u32 cb_va, u32 ctx_va, bool wide,
                       bool ex) {
  if (!cb_va) return kDdErrInvalidParam;
  const char* desc = "Tiramisu DirectDraw";
  const char* name = "ddraw.dll";
  u32 desc_va = 0, name_va = 0;
  if (wide) {
    const u32 dl = (u32)strlen(desc), nl = (u32)strlen(name);
    desc_va = x86_guest_alloc(ctx, (dl + 1) * 2, 1);
    name_va = x86_guest_alloc(ctx, (nl + 1) * 2, 1);
    if (desc_va && name_va) {
      for (u32 i = 0; i < dl; ++i) wr16(ctx, desc_va + i * 2, (u16)desc[i]);
      for (u32 i = 0; i < nl; ++i) wr16(ctx, name_va + i * 2, (u16)name[i]);
    }
  } else {
    const u32 dl = (u32)strlen(desc), nl = (u32)strlen(name);
    desc_va = x86_guest_alloc(ctx, dl + 1, 1);
    name_va = x86_guest_alloc(ctx, nl + 1, 1);
    if (desc_va) memcpy(ctx->mem.base + desc_va, desc, dl + 1);
    if (name_va) memcpy(ctx->mem.base + name_va, name, nl + 1);
  }
  if (!desc_va || !name_va) {
    if (desc_va) x86_guest_free(ctx, desc_va);
    if (name_va) x86_guest_free(ctx, name_va);
    return kDdErrOutOfMemory;
  }
  const u32 args[5] = {0, desc_va, name_va, ctx_va, 0};
  x86_call_guest(ctx, cb_va, args, ex ? 5 : 4);
  x86_guest_free(ctx, desc_va);
  x86_guest_free(ctx, name_va);
  return kDdOk;
}

u32 ds_enumerate_guest(x86_context* ctx, u32 cb_va, u32 ctx_va, bool wide) {
  if (!cb_va) return kDsOk;
  const char* desc = "Primary Sound Driver";
  const char* name = "dsound.dll";
  u32 desc_va = 0, name_va = 0;
  if (wide) {
    const u32 dl = (u32)strlen(desc), nl = (u32)strlen(name);
    desc_va = x86_guest_alloc(ctx, (dl + 1) * 2, 1);
    name_va = x86_guest_alloc(ctx, (nl + 1) * 2, 1);
    if (desc_va && name_va) {
      for (u32 i = 0; i < dl; ++i) wr16(ctx, desc_va + i * 2, (u16)desc[i]);
      for (u32 i = 0; i < nl; ++i) wr16(ctx, name_va + i * 2, (u16)name[i]);
    }
  } else {
    const u32 dl = (u32)strlen(desc), nl = (u32)strlen(name);
    desc_va = x86_guest_alloc(ctx, dl + 1, 1);
    name_va = x86_guest_alloc(ctx, nl + 1, 1);
    if (desc_va) memcpy(ctx->mem.base + desc_va, desc, dl + 1);
    if (name_va) memcpy(ctx->mem.base + name_va, name, nl + 1);
  }
  if (!desc_va || !name_va) {
    if (desc_va) x86_guest_free(ctx, desc_va);
    if (name_va) x86_guest_free(ctx, name_va);
    return kDsErrOutOfMemory;
  }
  const u32 args[4] = {0, desc_va, name_va, ctx_va};
  x86_call_guest(ctx, cb_va, args, 4);
  x86_guest_free(ctx, desc_va);
  x86_guest_free(ctx, name_va);
  return kDsOk;
}

int dd_release_proxy(x86_context* ctx, Proxy* p) {
  if (!p) return 0;
  if (p->refs) --p->refs;
  if (p->refs == 0) {
    p->alive = false;
    drop_proxy_shadow(ctx, *p);
  }
  return (int)dd_Rel(p->host);
}

int ds_release_proxy(x86_context* ctx, Proxy* p) {
  if (!p) return 0;
  if (p->refs) --p->refs;
  if (p->refs == 0) {
    p->alive = false;
    drop_proxy_shadow(ctx, *p);
  }
  return (int)ds_Rel(p->host);
}

bool dd_common(x86_context* ctx, Proxy* p, const u32* a, u32 slot, u32* out) {
  if (slot == 0) {
    const u32 ppv = a[2];
    if (!ppv) return true;
    wr32(ctx, ppv, 0);
    void* hout = nullptr;
    const int hr = dd_QI(p->host, hptr(ctx, a[1]), &hout);
    if (hr == 0 && hout) {
      u8 nk = p->kind;
      if (p->kind == K_SURFACE && hout != p->host) nk = K_GAMMA;
      const u32 pg = proxy_for(ctx, hout, nk, true);
      if (!pg) {
        dd_Rel(hout);
        *out = kDdErrOutOfMemory;
        return true;
      }
      wr32(ctx, ppv, pg);
    }
    *out = (u32)hr;
    return true;
  }
  if (slot == 1) {
    ++p->refs;
    *out = dd_AR(p->host);
    return true;
  }
  if (slot == 2) {
    *out = (u32)dd_release_proxy(ctx, p);
    return true;
  }
  return false;
}

u32 dd_dd7_method(x86_context* ctx, Proxy* p, const u32* a, u32 slot) {
  void* hs = p->host;
  u32 r = 0;
  if (dd_common(ctx, p, a, slot, &r)) return r;
  switch (slot) {
    case 3: return (u32)dd_Compact(hs);
    case 4: {
      void* ho = nullptr;
      const int hr = dd_CreateClipper(hs, a[1], &ho, nullptr);
      wr32(ctx, a[2], hr == 0 ? proxy_for(ctx, ho, K_CLIPPER, false) : 0);
      return (u32)hr;
    }
    case 5: {
      void* ho = nullptr;
      const int hr = dd_CreatePalette(hs, a[1], hptr(ctx, a[2]), &ho, nullptr);
      wr32(ctx, a[3], hr == 0 ? proxy_for(ctx, ho, K_PALETTE, false) : 0);
      return (u32)hr;
    }
    case 6: {
      void* ho = nullptr;
      const int hr = dd_CreateSurface(hs, hptr(ctx, a[1]),
                                      (void***)&ho, nullptr);
      wr32(ctx, a[2], hr == 0 ? proxy_for(ctx, ho, K_SURFACE, false) : 0);
      return (u32)hr;
    }
    case 7: {
      void* ho = nullptr;
      const int hr = dd_DuplicateSurface(hs, ptr_host(ctx, a[1]), &ho);
      wr32(ctx, a[2], hr == 0 ? proxy_for(ctx, ho, K_SURFACE, false) : 0);
      return (u32)hr;
    }
    case 8:
      return dd_enum_modes_guest(ctx, a[1], a[2], a[3], a[4]);
    case 9:
      return (u32)dd_EnumSurfaces(hs, a[1], hptr(ctx, a[2]),
                                  (void*)(uintptr_t)a[3],
                                  (void*)(uintptr_t)a[4]);
    case 10: return (u32)dd_FlipToGDISurface(hs);
    case 11:
      return (u32)dd_GetCaps(hs, hptr(ctx, a[1]), hptr(ctx, a[2]));
    case 12: return (u32)dd_GetDisplayMode(hs, hptr(ctx, a[1]));
    case 13:
      return (u32)dd_GetFourCCCodes(hs, (u32*)hptr(ctx, a[1]), hptr(ctx, a[2]));
    case 14: {
      void* ho = nullptr;
      const int hr = dd_GetGDISurface(hs, &ho);
      wr32(ctx, a[1], hr == 0 ? proxy_for(ctx, ho, K_SURFACE, true) : 0);
      if (hr != 0 && ho) dd_Rel(ho);
      return (u32)hr;
    }
    case 15:
      return (u32)dd_GetMonitorFrequency(hs, (u32*)hptr(ctx, a[1]));
    case 16:
      return (u32)dd_GetScanLine(hs, (u32*)hptr(ctx, a[1]));
    case 17:
      return (u32)dd_GetVerticalBlankStatus(hs, (u32*)hptr(ctx, a[1]));
    case 18:
      return (u32)dd_Initialize(hs, hptr(ctx, a[1]), nullptr);
    case 19: return (u32)dd_RestoreDisplayMode(hs);
    case 20:
      return (u32)dd_SetCooperativeLevel(hs, (void*)(uintptr_t)a[1], a[2]);
    case 21:
      return (u32)dd_SetDisplayMode(hs, a[1], a[2], a[3], a[4], a[5]);
    case 22:
      return (u32)dd_WaitForVerticalBlank(hs, a[1],
                                          (void*)(uintptr_t)a[2]);
    case 23:
      return (u32)dd_GetAvailableVidMem(hs, hptr(ctx, a[1]),
                                        (u32*)hptr(ctx, a[2]),
                                        (u32*)hptr(ctx, a[3]));
    case 24: {
      void* ho = nullptr;
      const int hr = dd_GetSurfaceFromDC(hs, (void*)(uintptr_t)a[1], &ho);
      wr32(ctx, a[2], hr == 0 ? proxy_for(ctx, ho, K_SURFACE, true) : 0);
      if (hr != 0 && ho) dd_Rel(ho);
      return (u32)hr;
    }
    case 25: return (u32)dd_RestoreAllSurfaces(hs);
    case 26: return (u32)dd_TestCooperativeLevel(hs);
    case 27:
      return (u32)dd_GetDeviceIdentifier(hs, hptr(ctx, a[1]), a[2]);
    case 28:
    case 29:
      return kDdErrNotImpl;
    default:
      return kDdErrNotImpl;
  }
}

u32 dd_surface_method(x86_context* ctx, Proxy* p, const u32* a, u32 slot) {
  void* hs = p->host;
  u32 r = 0;
  if (dd_common(ctx, p, a, slot, &r)) return r;
  switch (slot) {
    case 3: {
      void* ho = ptr_host(ctx, a[1], K_SURFACE);
      if (a[1] && !ho) return kDdErrInvalidParam;
      return (u32)dds_AddAttachedSurface(hs, ho);
    }
    case 4:
      return (u32)dds_AddOverlayDirtyRect(hs, hptr(ctx, a[1]));
    case 5: {
      void* src = ptr_host(ctx, a[2], K_SURFACE);
      if (a[2] && !src) return kDdErrInvalidParam;
      return (u32)dds_Blt(hs, hptr(ctx, a[1]), src, hptr(ctx, a[3]), a[4],
                          hptr(ctx, a[5]));
    }
    case 6: return kDdErrNotImpl;
    case 7: {
      void* src = ptr_host(ctx, a[3], K_SURFACE);
      if (!src) return kDdErrInvalidParam;
      return (u32)dds_BltFast(hs, a[1], a[2], src, hptr(ctx, a[4]), a[5]);
    }
    case 8: {
      void* other = ptr_host(ctx, a[2], K_SURFACE);
      if (a[2] && !other) return kDdErrInvalidParam;
      return (u32)dds_DeleteAttachedSurface(hs, a[1], other);
    }
    case 9:
      return (u32)dd_EnumSurfaces(hs, 0, nullptr, (void*)(uintptr_t)a[1],
                                  (void*)(uintptr_t)a[2]);
    case 10:
      return kDdErrUnsupported;
    case 11: {
      void* ov = ptr_host(ctx, a[1], K_SURFACE);
      if (a[1] && !ov) return kDdErrInvalidParam;
      return (u32)dds_Flip(hs, ov, a[2]);
    }
    case 12: {
      void* ho = nullptr;
      const int hr = dds_GetAttachedSurface(hs, hptr(ctx, a[1]), &ho);
      wr32(ctx, a[2], hr == 0 ? proxy_for(ctx, ho, K_SURFACE, true) : 0);
      if (hr != 0 && ho) dd_Rel(ho);
      return (u32)hr;
    }
    case 13: return (u32)dds_GetBltStatus(hs, a[1]);
    case 14: return (u32)dds_GetCaps(hs, hptr(ctx, a[1]));
    case 15: {
      void* ho = nullptr;
      const int hr = dds_GetClipper(hs, &ho);
      wr32(ctx, a[1], hr == 0 ? proxy_for(ctx, ho, K_CLIPPER, true) : 0);
      if (hr != 0 && ho) dd_Rel(ho);
      return (u32)hr;
    }
    case 16:
      return (u32)dds_GetColorKey(hs, a[1], hptr(ctx, a[2]));
    case 17: {
      void* hdc = nullptr;
      const int hr = dds_GetDC(hs, &hdc);
      wr32(ctx, a[1], hr == 0 ? (u32)(uintptr_t)hdc : 0);
      return (u32)hr;
    }
    case 18: return (u32)dds_GetFlipStatus(hs, a[1]);
    case 19:
      return (u32)dds_GetOverlayPosition(hs, (i32*)hptr(ctx, a[1]),
                                         (i32*)hptr(ctx, a[2]));
    case 20: {
      void* ho = nullptr;
      const int hr = dds_GetPalette(hs, &ho);
      wr32(ctx, a[1], hr == 0 ? proxy_for(ctx, ho, K_PALETTE, true) : 0);
      if (hr != 0 && ho) dd_Rel(ho);
      return (u32)hr;
    }
    case 21: return (u32)dds_GetPixelFormat(hs, hptr(ctx, a[1]));
    case 22: return (u32)dds_GetSurfaceDesc(hs, hptr(ctx, a[1]));
    case 23: return kDdErrAlreadyInit;
    case 24: return (u32)dds_IsLost(hs);
    case 25: {
      const u32 dg = a[2];
      if (!seat(ctx, dg, 4)) return kDdErrInvalidParam;
      u8* desc = hptr(ctx, dg);
      if (!desc) return kDdErrInvalidParam;
      const u32 size = rd32(ctx, dg);
      u32 lp_off = 0, caps_off = 0;
      if (!desc_offsets(size, &lp_off, &caps_off)) return kDdErrInvalidParam;
      if (!seat(ctx, dg, size)) return kDdErrInvalidParam;
      const int hr = dds_Lock(hs, hptr(ctx, a[1]), desc, a[3],
                              (void*)(uintptr_t)a[4]);
      if (hr != 0) return (u32)hr;
      void* hl = nullptr;
      memcpy(&hl, desc + lp_off, 8);
      const u32 pitch = rd32(ctx, dg + 16);
      const u32 height = rd32(ctx, dg + 8);
      const u64 bytes = (u64)pitch * (u64)height;
      if (!hl || !pitch || !height || bytes > 512ull * 1024ull * 1024ull) {
        dds_Unlock(hs, nullptr);
        return kDdErrOutOfMemory;
      }
      DdShadow& sh = g_w.dd_shadow[hs];
      if (sh.bytes < (u32)bytes) {
        free_shadow_u32(ctx, sh.va);
        sh.bytes = 0;
        sh.va = x86_guest_alloc(ctx, (u32)bytes, 0);
        if (!sh.va) {
          dds_Unlock(hs, nullptr);
          return kDdErrOutOfMemory;
        }
        sh.bytes = (u32)bytes;
      }
      memcpy(ctx->mem.base + sh.va, hl, (size_t)bytes);
      write_desc_lp32(ctx, desc, size, lp_off, sh.va);
      sh.lock_host = hl;
      sh.lock_len = (u32)bytes;
      sh.locked = true;
      return kDdOk;
    }
    case 26:
      return (u32)dds_ReleaseDC(hs, (void*)(uintptr_t)a[1]);
    case 27: return (u32)dds_Restore(hs);
    case 28: {
      void* cl = ptr_host(ctx, a[1], K_CLIPPER);
      if (a[1] && !cl) return kDdErrInvalidParam;
      return (u32)dds_SetClipper(hs, cl);
    }
    case 29:
      return (u32)dds_SetColorKey(hs, a[1], hptr(ctx, a[2]));
    case 30:
      return (u32)dds_SetOverlayPosition(hs, (i32)a[1], (i32)a[2]);
    case 31: {
      void* pa = ptr_host(ctx, a[1], K_PALETTE);
      if (a[1] && !pa) return kDdErrInvalidParam;
      return (u32)dds_SetPalette(hs, pa);
    }
    case 32: {
      auto it = g_w.dd_shadow.find(hs);
      if (it != g_w.dd_shadow.end() && it->second.locked &&
          it->second.lock_host && it->second.va) {
        memcpy(it->second.lock_host, ctx->mem.base + it->second.va,
               it->second.lock_len);
        it->second.locked = false;
        it->second.lock_host = nullptr;
      }
      return (u32)dds_Unlock(hs, nullptr);
    }
    case 33: {
      void* dst = ptr_host(ctx, a[2], K_SURFACE);
      if (a[2] && !dst) return kDdErrInvalidParam;
      return (u32)dds_UpdateOverlay(hs, hptr(ctx, a[1]), dst,
                                    hptr(ctx, a[3]), a[4], hptr(ctx, a[5]));
    }
    case 34: return (u32)dds_UpdateOverlayDisplay(hs, a[1]);
    case 35: {
      void* ref = ptr_host(ctx, a[2], K_SURFACE);
      if (a[2] && !ref) return kDdErrInvalidParam;
      return (u32)dds_UpdateOverlayZOrder(hs, a[1], ref);
    }
    case 36: {
      void* ho = nullptr;
      const int hr = dds_GetDDInterface(hs, &ho);
      wr32(ctx, a[1], hr == 0 ? proxy_for(ctx, ho, K_DD7, true) : 0);
      if (hr != 0 && ho) dd_Rel(ho);
      return (u32)hr;
    }
    case 37: return (u32)dds_PageLock(hs, a[1]);
    case 38: return (u32)dds_PageUnlock(hs, a[1]);
    case 39:
      return (u32)dds_SetSurfaceDesc(hs, hptr(ctx, a[1]), a[2]);
    case 40:
      return (u32)dds_SetPrivateData(hs, hptr(ctx, a[1]), hptr(ctx, a[2]),
                                     a[3], a[4]);
    case 41:
      return (u32)dds_GetPrivateData(hs, hptr(ctx, a[1]), hptr(ctx, a[2]),
                                     (u32*)hptr(ctx, a[3]));
    case 42:
      return (u32)dds_FreePrivateData(hs, hptr(ctx, a[1]));
    case 43:
      return (u32)dds_GetUniquenessValue(hs, (u32*)hptr(ctx, a[1]));
    case 44: return (u32)dds_ChangeUniquenessValue(hs, 0);
    case 45: return (u32)dds_SetPriority(hs, a[1]);
    case 46:
      return (u32)dds_GetPriority(hs, (u32*)hptr(ctx, a[1]));
    case 47: return (u32)dds_SetLOD(hs, a[1]);
    case 48: return (u32)dds_GetLOD(hs, (u32*)hptr(ctx, a[1]));
    default: return kDdErrNotImpl;
  }
}

u32 dd_clipper_method(x86_context* ctx, Proxy* p, const u32* a, u32 slot) {
  void* hs = p->host;
  u32 r = 0;
  if (dd_common(ctx, p, a, slot, &r)) return r;
  switch (slot) {
    case 3:
      return (u32)ddcl_GetClipList(hs, hptr(ctx, a[1]), hptr(ctx, a[2]),
                                   (u32*)hptr(ctx, a[3]));
    case 4: {
      u64 hw = 0;
      const int hr = ddcl_GetHWnd(hs, &hw);
      wr32(ctx, a[1], (u32)hw);
      return (u32)hr;
    }
    case 5: return kDdOk;
    case 6:
      return (u32)ddcl_IsClipListChanged(hs, (u32*)hptr(ctx, a[1]));
    case 7:
      return (u32)ddcl_SetClipList(hs, hptr(ctx, a[1]), a[2]);
    case 8: return (u32)ddcl_SetHWnd(hs, a[1], (u64)a[2]);
    default: return kDdErrNotImpl;
  }
}

u32 dd_palette_method(x86_context* ctx, Proxy* p, const u32* a, u32 slot) {
  void* hs = p->host;
  u32 r = 0;
  if (dd_common(ctx, p, a, slot, &r)) return r;
  switch (slot) {
    case 3:
      return (u32)ddpa_GetCaps(hs, (u32*)hptr(ctx, a[1]));
    case 4:
      return (u32)ddpa_GetEntries(hs, a[1], a[2], a[3], hptr(ctx, a[4]));
    case 5: return kDdErrAlreadyInit;
    case 6:
      return (u32)ddpa_SetEntries(hs, a[1], a[2], a[3], hptr(ctx, a[4]));
    default: return kDdErrNotImpl;
  }
}

u32 dd_gamma_method(x86_context* ctx, Proxy* p, const u32* a, u32 slot) {
  void* hs = p->host;
  u32 r = 0;
  if (dd_common(ctx, p, a, slot, &r)) return r;
  switch (slot) {
    case 3:
      return (u32)ddgamma_GetGammaRamp(hs, a[1], hptr(ctx, a[2]));
    case 4:
      return (u32)ddgamma_SetGammaRamp(hs, a[1], hptr(ctx, a[2]));
    default: return kDdErrNotImpl;
  }
}

u32 ds_qi_common(x86_context* ctx, Proxy* p, const u32* a) {
  const u32 ppv = a[2];
  if (!ppv) return kDsErrInvalidParam;
  wr32(ctx, ppv, 0);
  if (!seat(ctx, a[1], 16)) return kDsErrInvalidParam;
  const u8* iid = ctx->mem.base + a[1];
  bool ok = false;
  if (p->kind == K_DS8) {
    ok = memcmp(iid, kIidIUnknown, 16) == 0 ||
         memcmp(iid, kIidDirectSound, 16) == 0 ||
         memcmp(iid, kIidDirectSound8, 16) == 0;
  } else if (p->kind == K_DSBUF) {
    ok = memcmp(iid, kIidIUnknown, 16) == 0 ||
         memcmp(iid, kIidDirectSoundBuffer, 16) == 0 ||
         memcmp(iid, kIidDirectSoundBuffer8, 16) == 0;
  }
  if (!ok) return kDsErrNoInterface;
  ds_AR(p->host);
  ++p->refs;
  wr32(ctx, ppv, p->gva);
  return kDsOk;
}

u32 ds8_method(x86_context* ctx, Proxy* p, const u32* a, u32 slot) {
  void* hs = p->host;
  switch (slot) {
    case 0: return ds_qi_common(ctx, p, a);
    case 1:
      ++p->refs;
      return ds_AR(hs);
    case 2:
      return (u32)ds_release_proxy(ctx, p);
    case 3: {
      const u32 desc_va = a[1];
      if (!seat(ctx, desc_va, 20)) return kDsErrInvalidParam;
      const u32 dwSize = rd32(ctx, desc_va);
      if (dwSize < 20 || dwSize > 64) return kDsErrInvalidParam;
      u8 hd[40];
      memset(hd, 0, sizeof(hd));
      memcpy(hd, ctx->mem.base + desc_va, 20);
      const u32 wfx_va = rd32(ctx, desc_va + 16);
      void* wfx_host = wfx_va ? hptr(ctx, wfx_va) : nullptr;
      if (wfx_va && !wfx_host) return kDsErrInvalidParam;
      const u32 hsize = 40;
      const u32 hres = 0;
      memcpy(hd + 0, &hsize, 4);
      memcpy(hd + 12, &hres, 4);
      memcpy(hd + 16, &wfx_host, sizeof(void*));
      if (dwSize >= 36) memcpy(hd + 24, ctx->mem.base + desc_va + 20, 16);
      void* ho = nullptr;
      const int hr = ds_CreateSoundBuffer(hs, hd, &ho, nullptr);
      wr32(ctx, a[2], hr == 0 ? proxy_for(ctx, ho, K_DSBUF, false) : 0);
      return (u32)hr;
    }
    case 4:
      return (u32)ds_GetCaps(hs, hptr(ctx, a[1]));
    case 5: {
      void* src = ptr_host(ctx, a[1], K_DSBUF);
      if (!src) return kDsErrInvalidParam;
      void* ho = nullptr;
      const int hr = ds_DuplicateSoundBuffer(hs, src, &ho);
      wr32(ctx, a[2], hr == 0 ? proxy_for(ctx, ho, K_DSBUF, false) : 0);
      return (u32)hr;
    }
    case 6:
      return (u32)ds_SetCooperativeLevel(hs, (void*)(uintptr_t)a[1], a[2]);
    case 7: return (u32)ds_Compact(hs);
    case 8:
      return (u32)ds_GetSpeakerConfig(hs, (u32*)hptr(ctx, a[1]));
    case 9: return (u32)ds_SetSpeakerConfig(hs, a[1]);
    case 10:
      return (u32)ds_Initialize(hs, hptr(ctx, a[1]), nullptr);
    case 11:
      return (u32)ds_VerifyCertification(hs, (u32*)hptr(ctx, a[1]));
    default: return kDsErrNotImpl;
  }
}

u32 dsb_method(x86_context* ctx, Proxy* p, const u32* a, u32 slot) {
  void* hs = p->host;
  switch (slot) {
    case 0: return ds_qi_common(ctx, p, a);
    case 1:
      ++p->refs;
      return ds_AR(hs);
    case 2:
      return (u32)ds_release_proxy(ctx, p);
    case 3:
      return (u32)dsb_GetCaps(hs, hptr(ctx, a[1]));
    case 4:
      return (u32)dsb_GetCurrentPosition(hs, (u32*)hptr(ctx, a[1]),
                                         (u32*)hptr(ctx, a[2]));
    case 5: {
      void* wfx = hptr(ctx, a[1]);
      u32 cap = a[2];
      const int hr = dsb_GetFormat(hs, wfx, &cap);
      if (a[3]) wr32(ctx, a[3], cap);
      return (u32)hr;
    }
    case 6: return (u32)dsb_GetVolume(hs, (i32*)hptr(ctx, a[1]));
    case 7: return (u32)dsb_GetPan(hs, (i32*)hptr(ctx, a[1]));
    case 8: return (u32)dsb_GetFrequency(hs, (u32*)hptr(ctx, a[1]));
    case 9: return (u32)dsb_GetStatus(hs, (u32*)hptr(ctx, a[1]));
    case 10:
      return (u32)dsb_Initialize(hs, ptr_host(ctx, a[1], K_DS8),
                                 hptr(ctx, a[2]));
    case 11: {
      const u32 offset = a[1], bytes = a[2];
      if (a[3]) wr32(ctx, a[3], 0);
      if (a[4]) wr32(ctx, a[4], 0);
      if (a[5]) wr32(ctx, a[5], 0);
      if (a[6]) wr32(ctx, a[6], 0);
      void* hp1 = nullptr;
      void* hp2 = nullptr;
      u32 l1 = 0, l2 = 0;
      const int hr = dsb_Lock(hs, offset, bytes, &hp1, &l1, &hp2, &l2, a[7]);
      if (hr != 0) return (u32)hr;
      u64 need = (u64)offset + l1;
      if ((u64)l2 > need) need = l2;
      if (need > 512ull * 1024ull * 1024ull || !need) {
        dsb_Unlock(hs, hp1, l1, hp2, l2);
        return kDsErrOutOfMemory;
      }
      DsShadow& sh = g_w.ds_shadow[hs];
      if (sh.bytes < (u32)need) {
        const u32 fresh = x86_guest_realloc(ctx, sh.va, (u32)need, 1);
        if (!fresh) {
          dsb_Unlock(hs, hp1, l1, hp2, l2);
          return kDsErrOutOfMemory;
        }
        sh.va = fresh;
        sh.bytes = (u32)need;
      }
      if (hp1 && l1) memcpy(ctx->mem.base + sh.va + offset, hp1, l1);
      if (hp2 && l2) memcpy(ctx->mem.base + sh.va, hp2, l2);
      wr32(ctx, a[3], sh.va + offset);
      wr32(ctx, a[4], l1);
      wr32(ctx, a[5], l2 ? sh.va : 0);
      wr32(ctx, a[6], l2);
      sh.lock_host1 = hp1;
      sh.lock_host2 = hp2;
      sh.lock_off1 = offset;
      sh.lock_len1 = l1;
      sh.lock_len2 = l2;
      sh.locked = true;
      return kDsOk;
    }
    case 12: return (u32)dsb_Play(hs, a[1], a[2], a[3]);
    case 13: return (u32)dsb_SetCurrentPosition(hs, a[1]);
    case 14: return (u32)dsb_SetFormat(hs, hptr(ctx, a[1]));
    case 15: return (u32)dsb_SetVolume(hs, (i32)a[1]);
    case 16: return (u32)dsb_SetPan(hs, (i32)a[1]);
    case 17: return (u32)dsb_SetFrequency(hs, a[1]);
    case 18: return (u32)dsb_Stop(hs);
    case 19: {
      auto it = g_w.ds_shadow.find(hs);
      if (it == g_w.ds_shadow.end() || !it->second.locked)
        return kDsOk;
      DsShadow& sh = it->second;
      if (sh.va) {
        if (sh.lock_host1 && sh.lock_len1)
          memcpy(sh.lock_host1, ctx->mem.base + sh.va + sh.lock_off1,
                 sh.lock_len1);
        if (sh.lock_host2 && sh.lock_len2)
          memcpy(sh.lock_host2, ctx->mem.base + sh.va, sh.lock_len2);
      }
      const int hr = dsb_Unlock(hs, sh.lock_host1, sh.lock_len1,
                                sh.lock_host2, sh.lock_len2);
      sh.locked = false;
      sh.lock_host1 = nullptr;
      sh.lock_host2 = nullptr;
      return (u32)hr;
    }
    case 20: return (u32)dsb_Restore(hs);
    case 21:
      return (u32)dsb_SetFX(hs, a[1], hptr(ctx, a[2]), hptr(ctx, a[3]));
    case 22:
      return kDsErrNotImpl;
    case 23:
      return (u32)dsb_GetObjectInPath(hs, hptr(ctx, a[1]), a[2],
                                      hptr(ctx, a[3]), nullptr);
    default: return kDsErrNotImpl;
  }
}

u32 dd_method_dispatch(x86_context* ctx, const char* symbol, const u32* a) {
  const char* colon = strrchr(symbol, ':');
  if (!colon) return kDdErrNotImpl;
  const u32 slot = (u32)atoi(colon + 1);
  Proxy* p = find_proxy(ctx, a[0]);
  if (!p) return kDdErrInvalidParam;
  if (strncmp(symbol, "dd7:", 4) == 0) {
    if (p->kind != K_DD7 || slot >= 30) return kDdErrInvalidParam;
    return dd_dd7_method(ctx, p, a, slot);
  }
  if (strncmp(symbol, "dds:", 4) == 0) {
    if (p->kind != K_SURFACE || slot >= 49) return kDdErrInvalidParam;
    return dd_surface_method(ctx, p, a, slot);
  }
  if (strncmp(symbol, "ddcl:", 5) == 0) {
    if (p->kind != K_CLIPPER || slot >= 9) return kDdErrInvalidParam;
    return dd_clipper_method(ctx, p, a, slot);
  }
  if (strncmp(symbol, "ddpa:", 5) == 0) {
    if (p->kind != K_PALETTE || slot >= 7) return kDdErrInvalidParam;
    return dd_palette_method(ctx, p, a, slot);
  }
  if (strncmp(symbol, "ddg:", 4) == 0) {
    if (p->kind != K_GAMMA || slot >= 5) return kDdErrInvalidParam;
    return dd_gamma_method(ctx, p, a, slot);
  }
  return kDdErrNotImpl;
}

u32 ds_method_dispatch(x86_context* ctx, const char* symbol, const u32* a) {
  const char* colon = strrchr(symbol, ':');
  if (!colon) return kDsErrNotImpl;
  const u32 slot = (u32)atoi(colon + 1);
  Proxy* p = find_proxy(ctx, a[0]);
  if (!p) return kDsErrInvalidParam;
  if (strncmp(symbol, "ds8:", 4) == 0) {
    if (p->kind != K_DS8 || slot >= 12) return kDsErrInvalidParam;
    return ds8_method(ctx, p, a, slot);
  }
  if (strncmp(symbol, "dsb:", 4) == 0) {
    if (p->kind != K_DSBUF || slot >= 24) return kDsErrInvalidParam;
    return dsb_method(ctx, p, a, slot);
  }
  return kDsErrNotImpl;
}

u64 waveout_host_handle(x86_context* ctx, u32 guest) {
  if (g_w.wave_open && guest == g_w.wave_guest && g_w.wave_host)
    return g_w.wave_host;
  (void)ctx;
  return (u64)guest;
}

u32 winmm_waveout(x86_context* ctx, const char* symbol, const u32* a, bool* handled) {
  *handled = true;
  if (strcmp(symbol, "waveOutGetNumDevs") == 0)
    return trt_waveOutGetNumDevs();
  if (strcmp(symbol, "waveOutGetDevCapsA") == 0)
    return trt_waveOutGetDevCapsA((u64)a[0], hptr(ctx, a[1]), a[2]);
  if (strcmp(symbol, "waveOutGetDevCapsW") == 0)
    return trt_waveOutGetDevCapsW((u64)a[0], hptr(ctx, a[1]), a[2]);
  if (strcmp(symbol, "waveOutOpen") == 0) {
    if (!a[0]) return 11;
    wr32(ctx, a[0], 0);
    const u64 cb = (u64)a[3];
    const u32 flags = a[5];
    u64 h = 0;
    const u32 hr = trt_waveOutOpen(&h, a[1], (u64)(uintptr_t)hptr(ctx, a[2]),
                                   0, (u64)a[4], flags);
    if (hr == 0 && h) {
      g_w.wave_host = h;
      g_w.wave_guest = kWaveGuestHandle;
      g_w.wave_cb = (u32)cb;
      g_w.wave_inst = a[4];
      g_w.wave_flags = flags;
      g_w.wave_open = true;
      wr32(ctx, a[0], g_w.wave_guest);
    }
    return hr;
  }
  if (strcmp(symbol, "waveOutPrepareHeader") == 0) {
    const u64 h = waveout_host_handle(ctx, a[0]);
    if (h != g_w.wave_host || !g_w.wave_open) return 4;
    if (!seat(ctx, a[1], 32)) return 11;
    const u16 cb = (u16)a[2];
    if (cb != 32 && cb != 48) return 11;
    const u32 off = cb == 32 ? 16u : 24u;
    const u32 f = rd32(ctx, a[1] + off);
    wr32(ctx, a[1] + off, f | 0x02u);
    return 0;
  }
  if (strcmp(symbol, "waveOutUnprepareHeader") == 0) {
    const u64 h = waveout_host_handle(ctx, a[0]);
    if (h != g_w.wave_host || !g_w.wave_open) return 4;
    if (!seat(ctx, a[1], 32)) return 11;
    const u16 cb = (u16)a[2];
    if (cb != 32 && cb != 48) return 11;
    const u32 off = cb == 32 ? 16u : 24u;
    const u32 f = rd32(ctx, a[1] + off);
    wr32(ctx, a[1] + off, f & ~(0x02u | 0x01u | 0x10u));
    return 0;
  }
  if (strcmp(symbol, "waveOutWrite") == 0) {
    const u64 h = waveout_host_handle(ctx, a[0]);
    if (h != g_w.wave_host || !g_w.wave_open) return 4;
    if (!seat(ctx, a[1], 32)) return 11;
    const u16 cb = (u16)a[2];
    if (cb != 32) return 11;
    const u32 data_va = rd32(ctx, a[1]);
    const u32 len = rd32(ctx, a[1] + 4);
    const u32 recorded = rd32(ctx, a[1] + 8);
    const u32 user = rd32(ctx, a[1] + 12);
    const u32 flags = rd32(ctx, a[1] + 16);
    const u32 loops = rd32(ctx, a[1] + 20);
    if (!data_va || !len) return 11;
    u8 hdr[48];
    memset(hdr, 0, sizeof(hdr));
    void* data = hptr(ctx, data_va);
    memcpy(hdr + 0, &data, sizeof(void*));
    memcpy(hdr + 8, &len, 4);
    memcpy(hdr + 12, &recorded, 4);
    memcpy(hdr + 16, &user, 4);
    memcpy(hdr + 24, &flags, 4);
    memcpy(hdr + 28, &loops, 4);
    const u32 hr = trt_waveOutWrite(h, hdr, 48);
    u32 nf = 0;
    memcpy(&nf, hdr + 24, 4);
    wr32(ctx, a[1] + 16, nf);
    if (hr == 0) {
      const u32 type = g_w.wave_flags & 0x00070000u;
      if (type == 0x00030000u && g_w.wave_cb) {
        const u32 cargs[5] = {g_w.wave_guest ? g_w.wave_guest : a[0],
                              0x3BDu, g_w.wave_inst, a[1], 0};
        x86_call_guest(ctx, g_w.wave_cb, cargs, 5);
      } else if (type == 0x00050000u && g_w.wave_cb) {
        trt_SetEvent((u64)g_w.wave_cb);
      }
    }
    return hr;
  }
  if (strcmp(symbol, "waveOutClose") == 0) {
    const u64 h = waveout_host_handle(ctx, a[0]);
    const u32 hr = trt_waveOutClose(h);
    if (hr == 0) {
      g_w.wave_open = false;
      g_w.wave_host = 0;
      g_w.wave_guest = 0;
      g_w.wave_cb = 0;
      g_w.wave_inst = 0;
      g_w.wave_flags = 0;
    }
    return hr;
  }
  if (strcmp(symbol, "waveOutReset") == 0)
    return trt_waveOutReset(waveout_host_handle(ctx, a[0]));
  if (strcmp(symbol, "waveOutGetPosition") == 0)
    return trt_waveOutGetPosition(waveout_host_handle(ctx, a[0]),
                                  hptr(ctx, a[1]), a[2]);
  if (strcmp(symbol, "waveOutPause") == 0)
    return trt_waveOutPause(waveout_host_handle(ctx, a[0]));
  if (strcmp(symbol, "waveOutRestart") == 0)
    return trt_waveOutRestart(waveout_host_handle(ctx, a[0]));
  if (strcmp(symbol, "waveOutBreakLoop") == 0)
    return trt_waveOutBreakLoop(waveout_host_handle(ctx, a[0]));
  if (strcmp(symbol, "waveOutSetVolume") == 0)
    return trt_waveOutSetVolume(waveout_host_handle(ctx, a[0]), a[1]);
  if (strcmp(symbol, "waveOutGetVolume") == 0)
    return trt_waveOutGetVolume(waveout_host_handle(ctx, a[0]),
                                (u32*)hptr(ctx, a[1]));
  if (strcmp(symbol, "waveOutGetID") == 0)
    return trt_waveOutGetID(waveout_host_handle(ctx, a[0]),
                            (u32*)hptr(ctx, a[1]));
  *handled = false;
  return 0;
}

int entry_ddraw(x86_context* ctx, const char* symbol, const u32* a, u32* out) {
  void* ho = nullptr;
  int hr = kDdErrInvalidParam;
  if (strcmp(symbol, "DirectDrawCreate") == 0) {
    if (!a[1]) return 1;
    hr = trt_DirectDrawCreate(hptr(ctx, a[0]), &ho, (void*)(uintptr_t)a[2]);
    wr32(ctx, a[1], hr == 0 ? proxy_for(ctx, ho, K_DD7, false) : 0);
    *out = (u32)hr;
    return 1;
  }
  if (strcmp(symbol, "DirectDrawCreateEx") == 0) {
    if (!a[1]) return 1;
    hr = trt_DirectDrawCreateEx(hptr(ctx, a[0]), &ho, hptr(ctx, a[2]),
                                (void*)(uintptr_t)a[3]);
    wr32(ctx, a[1], hr == 0 ? proxy_for(ctx, ho, K_DD7, false) : 0);
    *out = (u32)hr;
    return 1;
  }
  if (strcmp(symbol, "DirectDrawCreateClipper") == 0) {
    if (!a[1]) return 1;
    hr = trt_DirectDrawCreateClipper(a[0], &ho, (void*)(uintptr_t)a[2]);
    wr32(ctx, a[1], hr == 0 ? proxy_for(ctx, ho, K_CLIPPER, false) : 0);
    *out = (u32)hr;
    return 1;
  }
  if (strcmp(symbol, "DirectDrawEnumerateA") == 0) {
    *out = dd_enumerate_guest(ctx, a[0], a[1], false, false);
    return 1;
  }
  if (strcmp(symbol, "DirectDrawEnumerateW") == 0) {
    *out = dd_enumerate_guest(ctx, a[0], a[1], true, false);
    return 1;
  }
  if (strcmp(symbol, "DirectDrawEnumerateExA") == 0) {
    *out = dd_enumerate_guest(ctx, a[0], a[1], false, true);
    return 1;
  }
  if (strcmp(symbol, "DirectDrawEnumerateExW") == 0) {
    *out = dd_enumerate_guest(ctx, a[0], a[1], true, true);
    return 1;
  }
  return 0;
}

int entry_dsound(x86_context* ctx, const char* symbol, const u32* a, u32* out) {
  if (strcmp(symbol, "DirectSoundCreate") == 0 ||
      strcmp(symbol, "DirectSoundCreate8") == 0 ||
      strcmp(symbol, "#1") == 0 || strcmp(symbol, "#11") == 0) {
    if (!a[1]) return 1;
    void* ho = nullptr;
    const bool v8 = strcmp(symbol, "DirectSoundCreate8") == 0 ||
                    strcmp(symbol, "#11") == 0;
    const int hr = v8
                       ? trt_DirectSoundCreate8(hptr(ctx, a[0]), &ho,
                                                (void*)(uintptr_t)a[2])
                       : trt_DirectSoundCreate(hptr(ctx, a[0]), &ho,
                                               (void*)(uintptr_t)a[2]);
    wr32(ctx, a[1], hr == 0 ? proxy_for(ctx, ho, K_DS8, false) : 0);
    *out = (u32)hr;
    return 1;
  }
  if (strcmp(symbol, "DirectSoundEnumerateA") == 0) {
    *out = ds_enumerate_guest(ctx, a[0], a[1], false);
    return 1;
  }
  if (strcmp(symbol, "DirectSoundEnumerateW") == 0) {
    *out = ds_enumerate_guest(ctx, a[0], a[1], true);
    return 1;
  }
  if (strcmp(symbol, "DirectSoundCaptureCreate") == 0 ||
      strcmp(symbol, "DirectSoundCaptureCreate8") == 0) {
    if (a[1]) wr32(ctx, a[1], 0);
    *out = kDsErrUnsupported;
    return 1;
  }
  if (strcmp(symbol, "DirectSoundCaptureEnumerateA") == 0 ||
      strcmp(symbol, "DirectSoundCaptureEnumerateW") == 0) {
    *out = kDsOk;
    return 1;
  }
  return 0;
}

bool is_winmm_mod(const char* module) {
  if (!module) return false;
  return mod_ieq(module, "winmm") || mod_ieq(module, "winmm.dll") ||
         mod_ieq(module, "winmmbase") || mod_ieq(module, "winmmbase.dll");
}

}  // namespace

extern "C" int x86_pe32_media_arg_count(const char* module, const char* symbol) {
  if (!module || !symbol) return -1;
  const char* colon = strrchr(symbol, ':');
  if (!colon) return -1;
  const u32 slot = (u32)atoi(colon + 1);
  if (strcmp(module, "pe32ddraw") == 0) {
    if (strncmp(symbol, "dd7:", 4) == 0) return slot < 30 ? kDd7Arity[slot] : -1;
    if (strncmp(symbol, "dds:", 4) == 0) return slot < 49 ? kDdsArity[slot] : -1;
    if (strncmp(symbol, "ddcl:", 5) == 0) return slot < 9 ? kClArity[slot] : -1;
    if (strncmp(symbol, "ddpa:", 5) == 0) return slot < 7 ? kPaArity[slot] : -1;
    if (strncmp(symbol, "ddg:", 4) == 0) return slot < 5 ? kGaArity[slot] : -1;
  }
  if (strcmp(module, "pe32dsound") == 0) {
    if (strncmp(symbol, "ds8:", 4) == 0) return slot < 12 ? kDs8Arity[slot] : -1;
    if (strncmp(symbol, "dsb:", 4) == 0) return slot < 24 ? kDsbArity[slot] : -1;
  }
  return -1;
}

extern "C" int x86_pe32_media_import(x86_context* ctx, const char* module,
                                     const char* symbol, const uint32_t* a,
                                     uint32_t* out) {
  if (!ctx || !module || !symbol || !a || !out) return 0;
  std::lock_guard<std::recursive_mutex> lk(g_mu);
  ensure_world(ctx);
  if (strcmp(module, "pe32ddraw") == 0) {
    *out = dd_method_dispatch(ctx, symbol, a);
    return 1;
  }
  if (strcmp(module, "pe32dsound") == 0) {
    *out = ds_method_dispatch(ctx, symbol, a);
    return 1;
  }
  if (mod_ieq(module, "ddraw") || mod_ieq(module, "ddraw.dll"))
    return entry_ddraw(ctx, symbol, a, out);
  if (mod_ieq(module, "dsound") || mod_ieq(module, "dsound.dll"))
    return entry_dsound(ctx, symbol, a, out);
  if (is_winmm_mod(module) && strncmp(symbol, "waveOut", 7) == 0) {
    bool handled = false;
    const u32 r = winmm_waveout(ctx, symbol, a, &handled);
    if (handled) {
      *out = r;
      return 1;
    }
  }
  return 0;
}

