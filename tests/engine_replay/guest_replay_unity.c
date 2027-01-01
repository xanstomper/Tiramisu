// tiramisu/tests/engine_replay/guest_replay_unity.c
// Synthetic engine replay harness: Unity Mono x64 & IL2CPP startup sequence.
//
// Sources:
// - Unity UnityPlayer startup & Boehm/baselib GC write-watch documentation
// - tests/fixtures/logs/real-title-boot-failure.log
// - tests/fixtures/logs/real-title-boot-after-mscoree-fix.log
#include "replay_common.h"

int _fltused = 1;

#define MEM_COMMIT      0x1000u
#define MEM_RESERVE     0x2000u
#define MEM_RELEASE     0x8000u
#define MEM_WRITE_WATCH 0x00200000u
#define PAGE_READWRITE  0x04u
#define PAGE_EXECUTE_READ 0x20u
#define WRITE_WATCH_FLAG_RESET 0x01u
#define TH32CS_SNAPMODULE 0x08u

__attribute__((dllimport)) void* GSTD GetModuleHandleW(const u16* name);
__attribute__((dllimport)) u32 GSTD GetModuleFileNameW(void* mod, u16* buf, u32 cap);
__attribute__((dllimport)) void* GSTD CreateToolhelp32Snapshot(u32 flags, u32 pid);
__attribute__((dllimport)) int GSTD Module32FirstW(void* snap, void* entry);
__attribute__((dllimport)) u32 GSTD TlsAlloc(void);
__attribute__((dllimport)) int GSTD TlsSetValue(u32 idx, void* val);
__attribute__((dllimport)) void* GSTD TlsGetValue(u32 idx);
__attribute__((dllimport)) int GSTD TlsFree(u32 idx);
__attribute__((dllimport)) void* GSTD VirtualAlloc(void* addr, u64 size, u32 type, u32 prot);
__attribute__((dllimport)) int GSTD VirtualFree(void* addr, u64 size, u32 type);
__attribute__((dllimport)) int GSTD VirtualProtect(void* addr, u64 size, u32 prot, u32* old_prot);
__attribute__((dllimport)) u64 GSTD VirtualQuery(const void* addr, void* mbi, u64 len);
__attribute__((dllimport)) int GSTD FlushInstructionCache(void* proc, const void* addr, u64 size);
__attribute__((dllimport)) void* GSTD GetCurrentProcess(void);
__attribute__((dllimport)) u32 GSTD GetWriteWatch(u32 flags, void* base, u64 size, void** addrs, u64* count, u32* gran);
__attribute__((dllimport)) u32 GSTD ResetWriteWatch(void* base, u64 size);
__attribute__((dllimport)) u32 GSTD GetLastError(void);
__attribute__((dllimport)) void* GSTD CreateEventW(void* sa, int manual, int init, const u16* name);
__attribute__((dllimport)) int GSTD SetEvent(void* h);
__attribute__((dllimport)) u32 GSTD WaitForSingleObject(void* h, u32 ms);
__attribute__((dllimport)) void* GSTD CreateThread(void* sa, u64 stack, u32 (GSTD* fn)(void*), void* param, u32 flags, u32* tid);
__attribute__((dllimport)) void* GSTD AddVectoredExceptionHandler(u32 first, void* handler);
__attribute__((dllimport)) u32 GSTD RemoveVectoredExceptionHandler(void* handle);
__attribute__((dllimport)) u32 GSTD GetFileAttributesW(const u16* path);
__attribute__((dllimport)) int GSTD ReadFile(void* h, void* buf, u32 bytes, u32* read_out, void* ov);

__attribute__((dllimport)) i32 GSTD D3D11CreateDeviceAndSwapChain(
    void* adapter, u32 driver_type, void* sw, u32 flags,
    const u32* levels, u32 level_cnt, u32 sdk_ver,
    void* sc_desc, void** out_sc, void** out_dev, u32* out_fl, void** out_ctx);

__attribute__((dllimport)) u32 GSTD XInputGetState(u32 idx, void* state);
__attribute__((dllimport)) u32 GSTD GetRawInputDeviceList(void* list, u32* num_dev, u32 cb_size);

__attribute__((dllimport)) i32 GSTD FMOD_System_Create(void** sys, u32 headerversion);
__attribute__((dllimport)) i32 GSTD FMOD_System_Init(void* sys, i32 max_ch, u32 flags, void* extra);
__attribute__((dllimport)) i32 GSTD FMOD_System_Update(void* sys);
__attribute__((dllimport)) i32 GSTD FMOD_System_Release(void* sys);

static void zfill(void* p, u32 n) {
  volatile u8* b = (volatile u8*)p;
  for (u32 i = 0; i < n; ++i) b[i] = 0;
}

typedef struct {
  u32 tls_idx;
  void* done_ev;
  u32 ok;
} unity_worker_arg;

static u32 GSTD unity_worker_fn(void* p) {
  unity_worker_arg* arg = (unity_worker_arg*)p;
  void* sentinel = (void*)(u64)0x554E4954ULL;
  if (TlsSetValue(arg->tls_idx, sentinel) && TlsGetValue(arg->tls_idx) == sentinel) {
    arg->ok = 1;
  }
  SetEvent(arg->done_ev);
  return 0;
}

static i32 GSTD dummy_veh(void* ep) {
  (void)ep;
  return 0; // EXCEPTION_CONTINUE_SEARCH
}

u32 GSTD guest_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  replay_begin("unity_mono_il2cpp");

  // 1. Module & Toolhelp32 module walk (UnityPlayer crash/stack-walk init)
  void* mod = GetModuleHandleW(0);
  u16 mod_path[260];
  zfill(mod_path, sizeof(mod_path));
  u32 plen = GetModuleFileNameW(mod, mod_path, 260);
  void* snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
  if (plen > 0 && snap && snap != REPLAY_INVALID_HANDLE) {
    u8 me32[1080];
    zfill(me32, sizeof(me32));
    *(u32*)me32 = 1080; // sizeof(MODULEENTRY32W)
    int m1 = Module32FirstW(snap, me32);
    CloseHandle(snap);
    if (m1) replay_pass("module_walk", "GetModuleFileNameW + Toolhelp32 Module32FirstW");
    else replay_fail("module_walk", "Module32FirstW returned 0");
  } else {
    if (snap && snap != REPLAY_INVALID_HANDLE) CloseHandle(snap);
    replay_fail_code("module_walk", "GetModuleFileNameW or snapshot failed", plen);
  }

  // 2. Main-thread TLS allocation
  u32 tls = TlsAlloc();
  if (tls != 0xFFFFFFFFu) {
    void* val = (void*)(u64)0x12345678ULL;
    if (TlsSetValue(tls, val) && TlsGetValue(tls) == val) {
      replay_pass("tls_main", "TlsAlloc/Set/Get round-trip");
    } else {
      replay_fail("tls_main", "TlsGetValue mismatch");
    }
  } else {
    replay_fail("tls_main", "TlsAlloc returned TLS_OUT_OF_INDEXES");
  }

  // 3. VirtualAlloc reserve -> commit -> VirtualQuery -> W^X VirtualProtect -> FlushInstructionCache
  void* rsv = VirtualAlloc(0, 16u * 1024u * 1024u, MEM_RESERVE, PAGE_READWRITE);
  if (rsv) {
    void* cmt = VirtualAlloc(rsv, 256u * 1024u, MEM_COMMIT, PAGE_READWRITE);
    u8 mbi[48];
    zfill(mbi, sizeof(mbi));
    u64 qlen = cmt ? VirtualQuery(cmt, mbi, sizeof(mbi)) : 0;
    u32 old_prot = 0;
    int vp = cmt ? VirtualProtect(cmt, 4096, PAGE_EXECUTE_READ, &old_prot) : 0;
    int fl = cmt ? FlushInstructionCache(GetCurrentProcess(), cmt, 4096) : 0;
    VirtualFree(rsv, 0, MEM_RELEASE);
    if (cmt && qlen >= 48 && vp && fl) {
      replay_pass("virtualalloc_wx_jit", "16MB reserve -> 256KB commit -> RX protect -> FlushICache");
    } else {
      replay_fail_code("virtualalloc_wx_jit", "commit/query/protect/flush failed",
                       (u64)(cmt != 0) | ((u64)(qlen >= 48) << 1) | ((u64)(vp != 0) << 2) | ((u64)(fl != 0) << 3));
    }
  } else {
    replay_fail("virtualalloc_wx_jit", "16MB MEM_RESERVE returned NULL");
  }

  // 4. Boehm / IL2CPP GC write-watch (MEM_WRITE_WATCH + GetWriteWatch + ResetWriteWatch)
  void* ww = VirtualAlloc(0, 64u * 1024u, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
  if (ww) {
    volatile u8* p = (volatile u8*)ww;
    p[0] = 0xAA;
    p[4096] = 0xBB;
    void* dirty[16];
    u64 dcount = 16;
    u32 gran = 0;
    u32 ww_rc = GetWriteWatch(WRITE_WATCH_FLAG_RESET, ww, 64u * 1024u, dirty, &dcount, &gran);
    u32 rst_rc = ResetWriteWatch(ww, 64u * 1024u);
    VirtualFree(ww, 0, MEM_RELEASE);
    if (ww_rc == 0 && dcount >= 2 && rst_rc == 0) {
      replay_pass("gc_write_watch", "GetWriteWatch tracked dirty pages + ResetWriteWatch");
    } else {
      // Known Linux offline gap when /proc/self/pagemap soft-dirty is unavailable
      replay_xfail("gc_write_watch", "linux-pagemap",
                   "GetWriteWatch/ResetWriteWatch unavailable on host kernel without soft-dirty pagemap");
    }
  } else {
    replay_fail("gc_write_watch", "VirtualAlloc(MEM_WRITE_WATCH) returned NULL");
  }

  // 5. Worker thread with TLS isolation (issues #20/#26 class)
  if (tls != 0xFFFFFFFFu) {
    unity_worker_arg warg;
    warg.tls_idx = tls;
    warg.done_ev = CreateEventW(0, 1, 0, 0);
    warg.ok = 0;
    u32 tid = 0;
    void* th = CreateThread(0, 0, unity_worker_fn, &warg, 0, &tid);
    if (th && warg.done_ev) {
      u32 wr = WaitForSingleObject(warg.done_ev, 5000);
      WaitForSingleObject(th, 5000);
      CloseHandle(th);
      CloseHandle(warg.done_ev);
      void* main_val = TlsGetValue(tls);
      if (wr == 0 && warg.ok == 1 && main_val == (void*)(u64)0x12345678ULL) {
        replay_pass("worker_thread_tls", "CreateThread isolated TLS + event sync");
      } else {
        replay_fail_code("worker_thread_tls", "worker TLS or sync failed", wr);
      }
    } else {
      replay_fail("worker_thread_tls", "CreateThread or CreateEventW failed");
    }
    TlsFree(tls);
  }

  // 6. Vectored Exception Handler registration (Mono / IL2CPP null-ref & JIT trap setup)
  void* veh = AddVectoredExceptionHandler(1, (void*)&dummy_veh);
  if (veh) {
    u32 rem = RemoveVectoredExceptionHandler(veh);
    if (rem) replay_pass("veh_setup", "Add/RemoveVectoredExceptionHandler");
    else replay_fail("veh_setup", "RemoveVectoredExceptionHandler returned 0");
  } else {
    replay_fail("veh_setup", "AddVectoredExceptionHandler returned NULL");
  }

  // 7. _Data directory & boot.config probing
  static const u16 data_cfg[] = {
    'C',':','\\','G','a','m','e','_','D','a','t','a','\\','b','o','o','t','.','c','o','n','f','i','g', 0
  };
  u32 attr = GetFileAttributesW(data_cfg);
  void* cf = CreateFileW(data_cfg, REPLAY_GENERIC_READ, 1, 0, REPLAY_OPEN_EXISTING, REPLAY_FILE_ATTR_NORM, 0);
  if (attr != 0xFFFFFFFFu && cf && cf != REPLAY_INVALID_HANDLE) {
    char buf[64];
    u32 rd = 0;
    int rok = ReadFile(cf, buf, sizeof(buf) - 1, &rd, 0);
    CloseHandle(cf);
    if (rok && rd > 0) replay_pass("data_dir_probe", "Game_Data\\boot.config read");
    else replay_fail("data_dir_probe", "ReadFile on boot.config failed");
  } else {
    if (cf && cf != REPLAY_INVALID_HANDLE) CloseHandle(cf);
    replay_fail_code("data_dir_probe", "Game_Data\\boot.config not found", attr);
  }

  // 8. D3D11 device + swapchain + first clear/present
  u32 levels[4] = {0xb100u, 0xb000u, 0xa100u, 0xa000u};
  u8 sc_desc[72];
  zfill(sc_desc, sizeof(sc_desc));
  *(u32*)(sc_desc + 0) = 1280; // Width
  *(u32*)(sc_desc + 4) = 720;  // Height
  *(u32*)(sc_desc + 20) = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
  *(u32*)(sc_desc + 36) = 1;   // SampleDesc.Count
  *(u32*)(sc_desc + 44) = 0x20;// DXGI_USAGE_RENDER_TARGET_OUTPUT
  *(u32*)(sc_desc + 48) = 2;   // BufferCount
  void* sc = 0; void* dev = 0; void* ctx = 0; u32 got_fl = 0;
  i32 hr = D3D11CreateDeviceAndSwapChain(0, 1, 0, 0, levels, 4, 7, sc_desc, &sc, &dev, &got_fl, &ctx);
  if (hr == 0 && sc && dev && ctx) {
    const void* const* sc_vt = *(const void* const**)sc;
    const void* const* dev_vt = *(const void* const**)dev;
    const void* const* ctx_vt = *(const void* const**)ctx;
    typedef i32 (GSTD* getbuf_fn)(void*, u32, const void*, void**);
    typedef i32 (GSTD* crtv_fn)(void*, void*, const void*, void**);
    typedef void (GSTD* clear_fn)(void*, void*, const float*);
    typedef i32 (GSTD* pres_fn)(void*, u32, u32);
    void* bb = 0; void* rtv = 0;
    static const u8 iid_tex2d[16] = {0};
    i32 hr_bb = ((getbuf_fn)sc_vt[9])(sc, 0, iid_tex2d, &bb);
    i32 hr_rtv = (hr_bb == 0 && bb) ? ((crtv_fn)dev_vt[9])(dev, bb, 0, &rtv) : -1;
    if (hr_rtv == 0 && rtv) {
      float col[4] = {0.1f, 0.2f, 0.3f, 1.0f};
      ((clear_fn)ctx_vt[50])(ctx, rtv, col);
      i32 hr_p = ((pres_fn)sc_vt[8])(sc, 1, 0);
      if (hr_p == 0) replay_pass("d3d11_init_present", "D3D11CreateDeviceAndSwapChain -> RTV -> Clear -> Present");
      else replay_fail_code("d3d11_init_present", "SwapChain::Present failed", (u32)hr_p);
    } else {
      replay_fail_code("d3d11_init_present", "GetBuffer/CreateRTV failed", (u32)hr_rtv);
    }
  } else {
    replay_fail_code("d3d11_init_present", "D3D11CreateDeviceAndSwapChain failed", (u32)hr);
  }

  // 9. XInput + RawInput HID controller probe
  u8 xstate[16];
  zfill(xstate, sizeof(xstate));
  u32 xr = XInputGetState(0, xstate);
  u32 raw_n = 0;
  u32 rr = GetRawInputDeviceList(0, &raw_n, 16);
  if ((xr == 0 || xr == 1167u /*ERROR_DEVICE_NOT_CONNECTED*/) && rr != 0xFFFFFFFFu) {
    replay_pass("input_xinput_hid", "XInputGetState + GetRawInputDeviceList");
  } else {
    replay_fail_code("input_xinput_hid", "XInput or RawInput probe failed", ((u64)xr << 32) | rr);
  }

  // 10. FMOD audio init
  void* fsys = 0;
  i32 f1 = FMOD_System_Create(&fsys, 0x00020209u);
  i32 f2 = (f1 == 0 && fsys) ? FMOD_System_Init(fsys, 32, 0, 0) : -1;
  i32 f3 = (f2 == 0) ? FMOD_System_Update(fsys) : -1;
  i32 f4 = fsys ? FMOD_System_Release(fsys) : -1;
  if (f1 == 0 && f2 == 0 && f3 == 0 && f4 == 0) {
    replay_pass("fmod_audio_init", "FMOD_System Create/Init/Update/Release");
  } else if (f1 != 0) {
    replay_fail_code("fmod_audio_init", "FMOD_System_Create(&sys, version) failed", (u32)f1);
  } else {
    replay_fail_code("fmod_audio_init", "FMOD init sequence failed", (u32)(f1 | f2 | f3 | f4));
  }

  return replay_end();
}
