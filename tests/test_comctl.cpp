// tiramisu/tests/test_comctl.cpp
// The comctl32 bridge: a freestanding guest imports InitCommonControlsEx
// through the IAT, the bridge accepts it and LOGS the dwICC flags; the
// harness observes the log lines and the guest's return bits.
#include "../src/trt/trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_comctl(void);
}

namespace {

// ---- log capture: the flags line is the host-side proof ----
char g_log[512][256];
int g_log_count = 0;
bool log_contains(const char* needle) {
  for (int i = 0; i < g_log_count; ++i)
    if (strstr(g_log[i], needle)) return true;
  return false;
}

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;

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
void linux_release(void* base, size_t) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
}
void linux_log(const char* line) {
  printf("  [trt] %s\n", line);
  if (g_log_count < 512)
    snprintf(g_log[g_log_count++], sizeof(g_log[0]), "%s", line);
}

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
int g_sub_order[8];
int g_sub_order_n = 0;
u64 g_sub_last_id = 0;
u64 g_sub_last_ref = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_comctl <guest.exe>\n");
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
  trt_bridge_register_comctl();

  printf("tiramisu comctl32 bridge test\n");

  // the bridge must be registered BUILTIN before the guest maps
  CHECK(trt_module_route("comctl32.dll") == TRT_ROUTE_BUILTIN,
        "comctl32.dll routes BUILTIN");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (comctl32 bound through the IAT)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s (%s)\n", trt_errstr(rc),
           img ? img->last_detail : "no image");
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0xfff)\n", (unsigned long long)ret);

  CHECK((ret & 0x01u) != 0, "InitCommonControls ran through the IAT");
  CHECK((ret & 0x02u) != 0, "InitCommonControlsEx(ICC_BAR_CLASSES) -> TRUE");
  CHECK((ret & 0x04u) != 0,
        "InitCommonControlsEx(STANDARD|DATE) -> TRUE");
  CHECK((ret & 0x08u) != 0, "InitCommonControlsEx(NULL) -> FALSE");
  CHECK((ret & 0x10u) != 0, "ImageList_Create -> non-null handle");
  CHECK((ret & 0x20u) != 0, "ImageList_Add -> 0, count 1, cell 32x32");
  CHECK((ret & 0x40u) != 0, "ImageList_SetIconSize -> 16x16 cell");
  CHECK((ret & 0x80u) != 0, "ImageList_GetIcon + GetImageInfo rc 16x16");
  CHECK((ret & 0x100u) != 0, "ImageList_ReplaceIcon + Remove empties list");
  CHECK((ret & 0x200u) != 0, "ImageList BkColor set/get round-trip");
  CHECK((ret & 0x400u) != 0, "ImageList drag sequence Begin/Enter/Move/Leave");
  CHECK((ret & 0x800u) != 0, "ImageList Draw/DrawEx accept, Destroy frees");

  // host-side: the flags reached the log (the named-log rule)
  CHECK(log_contains("comctl32: InitCommonControlsEx dwICC=0x4 (Bar)"),
        "log names dwICC=0x4 as Bar");
  CHECK(log_contains("dwICC=0x4100 (Date+Standard)"),
        "log names multi-flag request as Standard+Date");
  CHECK(log_contains("InitCommonControls (supported classes registered"),
        "log names the no-arg call and its supported set");


  // Lane 6: Wine POSIX-to-MSIX comctl32 export completion tests (38 exports)
  {
    const char* k_new_cc[] = {
        "GetWindowSubclass", "ImageList_AddIcon", "ImageList_Duplicate", "ImageList_Copy",
        "ImageList_GetImageRect", "ImageList_GetFlags", "ImageList_SetFlags",
        "ImageList_SetOverlayImage", "ImageList_GetDragImage", "ImageList_DrawIndirect",
        "ImageList_Replace",
        "DPA_Create", "DPA_CreateEx", "DPA_Destroy", "DPA_DestroyCallback",
        "DPA_Grow", "DPA_Clone", "DPA_GetPtr", "DPA_GetPtrIndex",
        "DPA_InsertPtr", "DPA_SetPtr", "DPA_DeletePtr", "DPA_DeleteAllPtrs",
        "DPA_EnumCallback", "DPA_Sort", "DPA_Search",
        "DSA_Create", "DSA_Destroy", "DSA_DestroyCallback",
        "DSA_GetItem", "DSA_GetItemPtr", "DSA_InsertItem", "DSA_SetItem",
        "DSA_DeleteItem", "DSA_DeleteAllItems", "DSA_EnumCallback",
        "InitMUILanguage", "GetMUILanguage",
    };
    int all_resolved = 1;
    for (size_t i = 0; i < sizeof(k_new_cc) / sizeof(k_new_cc[0]); ++i) {
      if (!trt_resolve_module(nullptr, "comctl32.dll", k_new_cc[i], 0)) {
        printf("  FAIL resolve comctl32!%s\n", k_new_cc[i]);
        all_resolved = 0;
      }
    }
    CHECK(all_resolved == 1, "all 38 new comctl32 exports resolve");

    // GetWindowSubclass + SetWindowSubclass in-place update
    typedef int (TRT_GUEST_ABI * fn_setsub)(void*, void*, u64, u64);
    typedef int (TRT_GUEST_ABI * fn_getsub)(void*, void*, u64, u64*);
    typedef int (TRT_GUEST_ABI * fn_remsub)(void*, void*, u64);
    auto setsub = (fn_setsub)trt_resolve_module(nullptr, "comctl32.dll", "SetWindowSubclass", 0);
    auto getsub = (fn_getsub)trt_resolve_module(nullptr, "comctl32.dll", "GetWindowSubclass", 0);
    auto remsub = (fn_remsub)trt_resolve_module(nullptr, "comctl32.dll", "RemoveWindowSubclass", 0);
    u64 rd = 0;
    CHECK(setsub((void*)0x100, (void*)0x200, 7, 42) == 1 &&
              getsub((void*)0x100, (void*)0x200, 7, &rd) == 1 && rd == 42,
          "SetWindowSubclass/GetWindowSubclass round-trip");
    CHECK(setsub((void*)0x100, (void*)0x200, 7, 99) == 1 &&
              getsub((void*)0x100, (void*)0x200, 7, &rd) == 1 && rd == 99,
          "SetWindowSubclass updates refdata in place");
    CHECK(remsub((void*)0x100, (void*)0x200, 7) == 1 &&
              getsub((void*)0x100, (void*)0x200, 7, &rd) == 0,
          "RemoveWindowSubclass removes entry");

    // ImageList_Duplicate / GetFlags / GetImageRect / SetOverlayImage
    typedef void* (TRT_GUEST_ABI * fn_il_create)(int, int, u32, int, int);
    typedef int (TRT_GUEST_ABI * fn_il_add)(void*, void*, void*);
    typedef void* (TRT_GUEST_ABI * fn_il_dup)(void*);
    typedef u32 (TRT_GUEST_ABI * fn_il_flags)(void*);
    typedef int (TRT_GUEST_ABI * fn_il_rect)(void*, int, int*);
    typedef int (TRT_GUEST_ABI * fn_il_ovl)(void*, int, int);
    typedef int (TRT_GUEST_ABI * fn_il_cnt)(void*);
    typedef int (TRT_GUEST_ABI * fn_il_del)(void*);
    auto il_cr = (fn_il_create)trt_resolve_module(nullptr, "comctl32.dll", "ImageList_Create", 0);
    auto il_ad = (fn_il_add)trt_resolve_module(nullptr, "comctl32.dll", "ImageList_Add", 0);
    auto il_du = (fn_il_dup)trt_resolve_module(nullptr, "comctl32.dll", "ImageList_Duplicate", 0);
    auto il_fl = (fn_il_flags)trt_resolve_module(nullptr, "comctl32.dll", "ImageList_GetFlags", 0);
    auto il_rc = (fn_il_rect)trt_resolve_module(nullptr, "comctl32.dll", "ImageList_GetImageRect", 0);
    auto il_ov = (fn_il_ovl)trt_resolve_module(nullptr, "comctl32.dll", "ImageList_SetOverlayImage", 0);
    auto il_cn = (fn_il_cnt)trt_resolve_module(nullptr, "comctl32.dll", "ImageList_GetImageCount", 0);
    auto il_ds = (fn_il_del)trt_resolve_module(nullptr, "comctl32.dll", "ImageList_Destroy", 0);
    void* il1 = il_cr(24, 24, 0x20u, 2, 2);
    il_ad(il1, nullptr, nullptr);
    void* il2 = il_du(il1);
    int rc[4] = {};
    CHECK(il2 != nullptr && il_cn(il2) == 1 && il_fl(il2) == 0x20u, "ImageList_Duplicate preserves count and flags");
    CHECK(il_rc(il2, 0, rc) == 1 && rc[2] == 24 && rc[3] == 24, "ImageList_GetImageRect returns 24x24");
    CHECK(il_ov(il2, 0, 1) == 1, "ImageList_SetOverlayImage accepts valid slot");
    il_ds(il1); il_ds(il2);

    // DPA sort + binary search
    typedef void* (TRT_GUEST_ABI * fn_dpa_cr)(int);
    typedef int (TRT_GUEST_ABI * fn_dpa_ins)(void*, int, void*);
    typedef void* (TRT_GUEST_ABI * fn_dpa_get)(void*, i64);
    typedef int (TRT_GUEST_ABI * fn_dpa_sort)(void*, void*, i64);
    typedef int (TRT_GUEST_ABI * fn_dpa_srch)(void*, void*, int, void*, i64, u32);
    typedef int (TRT_GUEST_ABI * fn_dpa_dst)(void*);
    auto dpa_cr = (fn_dpa_cr)trt_resolve_module(nullptr, "comctl32.dll", "DPA_Create", 0);
    auto dpa_ins = (fn_dpa_ins)trt_resolve_module(nullptr, "comctl32.dll", "DPA_InsertPtr", 0);
    auto dpa_get = (fn_dpa_get)trt_resolve_module(nullptr, "comctl32.dll", "DPA_GetPtr", 0);
    auto dpa_sort = (fn_dpa_sort)trt_resolve_module(nullptr, "comctl32.dll", "DPA_Sort", 0);
    auto dpa_srch = (fn_dpa_srch)trt_resolve_module(nullptr, "comctl32.dll", "DPA_Search", 0);
    auto dpa_dst = (fn_dpa_dst)trt_resolve_module(nullptr, "comctl32.dll", "DPA_Destroy", 0);
    struct cmp_helper {
      static int TRT_GUEST_ABI cmp(void* a, void* b, i64) {
        uintptr_t ua = (uintptr_t)a, ub = (uintptr_t)b;
        return ua < ub ? -1 : (ua > ub ? 1 : 0);
      }
    };
    void* dpa = dpa_cr(4);
    dpa_ins(dpa, 0x7fffffff, (void*)30);
    dpa_ins(dpa, 0x7fffffff, (void*)10);
    dpa_ins(dpa, 0x7fffffff, (void*)20);
    CHECK(dpa_sort(dpa, (void*)&cmp_helper::cmp, 0) == 1 &&
              dpa_get(dpa, 0) == (void*)10 && dpa_get(dpa, 2) == (void*)30,
          "DPA_Sort orders elements with TRT_GUEST_ABI comparator");
    CHECK(dpa_srch(dpa, (void*)20, 0, (void*)&cmp_helper::cmp, 0, 1u /* DPAS_SORTED */) == 1,
          "DPA_Search finds element via binary search");
    dpa_dst(dpa);

    // DSA CRUD + MUI language
    typedef void* (TRT_GUEST_ABI * fn_dsa_cr)(int, int);
    typedef int (TRT_GUEST_ABI * fn_dsa_ins)(void*, int, const void*);
    typedef int (TRT_GUEST_ABI * fn_dsa_get)(void*, int, void*);
    typedef int (TRT_GUEST_ABI * fn_dsa_del)(void*, int);
    typedef int (TRT_GUEST_ABI * fn_dsa_dst)(void*);
    typedef void (TRT_GUEST_ABI * fn_set_mui)(u16);
    typedef u16 (TRT_GUEST_ABI * fn_get_mui)(void);
    auto dsa_cr = (fn_dsa_cr)trt_resolve_module(nullptr, "comctl32.dll", "DSA_Create", 0);
    auto dsa_ins = (fn_dsa_ins)trt_resolve_module(nullptr, "comctl32.dll", "DSA_InsertItem", 0);
    auto dsa_get = (fn_dsa_get)trt_resolve_module(nullptr, "comctl32.dll", "DSA_GetItem", 0);
    auto dsa_del = (fn_dsa_del)trt_resolve_module(nullptr, "comctl32.dll", "DSA_DeleteItem", 0);
    auto dsa_dst = (fn_dsa_dst)trt_resolve_module(nullptr, "comctl32.dll", "DSA_Destroy", 0);
    auto set_mui = (fn_set_mui)trt_resolve_module(nullptr, "comctl32.dll", "InitMUILanguage", 0);
    auto get_mui = (fn_get_mui)trt_resolve_module(nullptr, "comctl32.dll", "GetMUILanguage", 0);
    void* dsa = dsa_cr(sizeof(int), 4);
    int v1 = 111, v2 = 222, out = 0;
    dsa_ins(dsa, 0, &v1);
    dsa_ins(dsa, 1, &v2);
    CHECK(dsa_get(dsa, 1, &out) == 1 && out == 222, "DSA_InsertItem/DSA_GetItem round-trip");
    CHECK(dsa_del(dsa, 0) == 1 && dsa_get(dsa, 0, &out) == 1 && out == 222, "DSA_DeleteItem shifts remaining");
    dsa_dst(dsa);
    set_mui(0x0411u);
    CHECK(get_mui() == 0x0411u, "InitMUILanguage/GetMUILanguage round-trip");
  }


  // ---- R9 slice 4a: control classes + subclass dispatch ------------------
  {
    typedef void* (TRT_GUEST_ABI * fn_create)(u32, const u16*, const u16*, u32,
                                              int, int, int, int, void*, void*,
                                              void*, void*);
    typedef i64 (TRT_GUEST_ABI * fn_send)(void*, u32, u64, i64);
    typedef int (TRT_GUEST_ABI * fn_destroy)(void*);
    typedef u16 (TRT_GUEST_ABI * fn_regclass)(const void*);
    auto create_w = (fn_create)trt_resolve_module(nullptr, "user32.dll", "CreateWindowExW", 0);
    auto send_w = (fn_send)trt_resolve_module(nullptr, "user32.dll", "SendMessageW", 0);
    auto destroy_w = (fn_destroy)trt_resolve_module(nullptr, "user32.dll", "DestroyWindow", 0);
    auto regclass_w = (fn_regclass)trt_resolve_module(nullptr, "user32.dll", "RegisterClassExW", 0);
    CHECK(create_w && send_w && destroy_w && regclass_w,
          "user32 window surface resolves for control tests");
    auto u16str = [](const char* s, u16* buf) {
      int i = 0;
      for (; s[i] && i < 63; ++i) buf[i] = (u16)s[i];
      buf[i] = 0;
      return buf;
    };
    // parent window with a recording base proc
    struct parent_helper {
      static i64 TRT_GUEST_ABI proc(void*, u32 msg, u64, i64) {
        if (msg == 0x0400 + 99) {  // WM_USER+99 subclass probe
          if (g_sub_order_n < 8) g_sub_order[g_sub_order_n++] = 1;
          return 100;
        }
        if (msg == 0x0081) return 1;  // WM_NCCREATE
        return 0;
      }
      static i64 TRT_GUEST_ABI sub_old(void* hwnd, u32 msg, u64 wp, i64 lp,
                                       u64 id, u64 ref) {
        if (msg == 0x0400 + 99) {
          if (g_sub_order_n < 8) g_sub_order[g_sub_order_n++] = 2;
          g_sub_last_id = id; g_sub_last_ref = ref;
        }
        typedef i64 (TRT_GUEST_ABI * fn_def)(void*, u32, u64, i64);
        auto def = (fn_def)trt_resolve_module(nullptr, "comctl32.dll", "DefSubclassProc", 0);
        return def(hwnd, msg, wp, lp) + 10;
      }
      static i64 TRT_GUEST_ABI sub_new(void* hwnd, u32 msg, u64 wp, i64 lp,
                                       u64 id, u64 ref) {
        if (msg == 0x0400 + 99) {
          if (g_sub_order_n < 8) g_sub_order[g_sub_order_n++] = 3;
          g_sub_last_id = id; g_sub_last_ref = ref;
        }
        typedef i64 (TRT_GUEST_ABI * fn_def)(void*, u32, u64, i64);
        auto def = (fn_def)trt_resolve_module(nullptr, "comctl32.dll", "DefSubclassProc", 0);
        return def(hwnd, msg, wp, lp) + 1;
      }
    };
    g_sub_order_n = 0;
    g_sub_last_id = 0;
    g_sub_last_ref = 0;
    struct wcx { u32 cb; u32 style; void* proc; i32 a; i32 b; void* inst;
                 void* icon; void* cursor; void* brush; const u16* menu;
                 const u16* name; void* icon_sm; };
    u16 parent_cls[64], buf[64], buf2[64];
    wcx wc = {};
    wc.cb = sizeof(wc);
    wc.proc = (void*)&parent_helper::proc;
    wc.name = u16str("ComctlTestParent", parent_cls);
    CHECK(regclass_w(&wc) != 0, "parent class registers");
    void* parent = create_w(0, parent_cls, u16str("parent", buf), 0x10000000u,
                            0, 0, 400, 300, nullptr, nullptr, nullptr, nullptr);
    CHECK(parent != nullptr, "parent window created");
    const u32 kChild = 0x40000000u | 0x10000000u;  // WS_CHILD|WS_VISIBLE
    auto make = [&](const char* cls, int id) {
      u16 c[64];
      return create_w(0, u16str(cls, c), nullptr, kChild, 0, 0, 100, 20,
                      parent, (void*)(uintptr_t)id, nullptr, nullptr);
    };

    // progress: range/pos/step/clamp
    void* prog = make("msctls_progress32", 101);
    CHECK(prog != nullptr, "msctls_progress32 creates");
    send_w(prog, 0x0406, 0, 50);                    // PBM_SETRANGE32 0..50
    CHECK(send_w(prog, 0x0402, 30, 0) == 0 &&       // PBM_SETPOS prev 0
          send_w(prog, 0x0408, 0, 0) == 30, "PBM_SETPOS/GETPOS round-trip");
    send_w(prog, 0x0402, 999, 0);
    CHECK(send_w(prog, 0x0408, 0, 0) == 50, "PBM_SETPOS clamps to range hi");
    send_w(prog, 0x0404, 5, 0);                     // PBM_SETSTEP
    send_w(prog, 0x0402, 10, 0);
    send_w(prog, 0x0405, 0, 0);                     // PBM_STEPIT
    CHECK(send_w(prog, 0x0408, 0, 0) == 15, "PBM_STEPIT advances by step");
    i32 prange[2] = {-1, -1};
    send_w(prog, 0x0407, 1, (i64)(uintptr_t)prange);
    CHECK(prange[0] == 0 && prange[1] == 50, "PBM_GETRANGE fills PBRANGE");

    // trackbar
    void* track = make("msctls_trackbar32", 102);
    send_w(track, 0x0406, 0, (i64)(u32)(0 | (200 << 16)));  // TBM_SETRANGE
    send_w(track, 0x0405, 1, 77);                            // TBM_SETPOS
    CHECK(track && send_w(track, 0x0400, 0, 0) == 77 &&
          send_w(track, 0x0401, 0, 0) == 0 &&
          send_w(track, 0x0402, 0, 0) == 200,
          "TBM_SETRANGE/SETPOS/GETPOS round-trip");
    send_w(track, 0x0415, 0, 25);                            // TBM_SETPAGESIZE
    CHECK(send_w(track, 0x0416, 0, 0) == 25, "TBM page size round-trip");

    // updown + buddy text
    void* buddy = make("Edit", 103);
    void* updown = make("msctls_updown32", 104);
    send_w(updown, 0x0469, (u64)(uintptr_t)buddy, 0);        // UDM_SETBUDDY
    send_w(updown, 0x046F, 5, 15);                           // UDM_SETRANGE32
    send_w(updown, 0x0471, 0, 12);                           // UDM_SETPOS32
    CHECK(updown && send_w(updown, 0x0472, 0, 0) == 12 &&
          send_w(updown, 0x046A, 0, 0) == (i64)(uintptr_t)buddy,
          "UDM range/pos/buddy round-trip");
    u16 buddy_text[64] = {};
    typedef int (TRT_GUEST_ABI * fn_gwt)(u64, u16*, int);
    auto gwt = (fn_gwt)trt_resolve_module(nullptr, "user32.dll", "GetWindowTextW", 0);
    gwt((u64)(uintptr_t)buddy, buddy_text, 64);
    CHECK(buddy_text[0] == '1' && buddy_text[1] == '2' && buddy_text[2] == 0,
          "UDM_SETPOS writes buddy text");

    // status bar parts/text
    void* status = make("msctls_statusbar32", 105);
    i32 parts[2] = {80, -1};
    send_w(status, 0x0404, 2, (i64)(uintptr_t)parts);        // SB_SETPARTS
    send_w(status, 0x040B, 1, (i64)(uintptr_t)u16str("Ready", buf));  // SB_SETTEXTW
    u16 stext[64] = {};
    const i64 slen = send_w(status, 0x040C, 1, (i64)(uintptr_t)stext);
    i32 got_parts[2] = {0, 0};
    CHECK(status && slen == 5 && stext[0] == 'R' &&
          send_w(status, 0x0406, 2, (i64)(uintptr_t)got_parts) == 2 &&
          got_parts[0] == 80 && got_parts[1] == -1,
          "SB_SETPARTS/SETTEXTW/GETTEXTW round-trip");

    // tab control items/selection
    void* tab = make("SysTabControl32", 106);
    struct tcitem { u32 mask; u32 state; u32 smask; u32 pad; const u16* text;
                    i32 cch; i32 image; i64 lparam; };
    tcitem ti = {};
    ti.mask = 0x1 | 0x8;  // TCIF_TEXT|TCIF_PARAM
    ti.text = u16str("General", buf);
    ti.lparam = 4242;
    const i64 tab0 = send_w(tab, 0x133E, 0, (i64)(uintptr_t)&ti);  // TCM_INSERTITEMW
    ti.text = u16str("Advanced", buf2);
    ti.lparam = 777;
    const i64 tab1 = send_w(tab, 0x133E, 1, (i64)(uintptr_t)&ti);
    CHECK(tab && tab0 == 0 && tab1 == 1 &&
          send_w(tab, 0x1304, 0, 0) == 2 &&
          send_w(tab, 0x130B, 0, 0) == 0,
          "TCM_INSERTITEMW/count/cursel");
    send_w(tab, 0x130C, 1, 0);                               // TCM_SETCURSEL
    u16 tab_text[64] = {};
    tcitem tg = {};
    tg.mask = 0x1 | 0x8;
    tg.text = tab_text;
    tg.cch = 64;
    CHECK(send_w(tab, 0x130B, 0, 0) == 1 &&
          send_w(tab, 0x133C, 1, (i64)(uintptr_t)&tg) == 1 &&
          tg.lparam == 777 && tab_text[0] == 'A',
          "TCM_SETCURSEL/GETITEMW round-trip");
    send_w(tab, 0x1308, 0, 0);                               // TCM_DELETEITEM
    CHECK(send_w(tab, 0x1304, 0, 0) == 1 &&
          send_w(tab, 0x130B, 0, 0) == 0,
          "TCM_DELETEITEM shifts selection");

    // header items
    void* header = make("SysHeader32", 107);
    struct hditem { u32 mask; i32 cxy; const u16* text; void* hbm; i32 cch;
                    u32 fmt; i64 lparam; i32 image; i32 order; };
    hditem hi = {};
    hi.mask = 0x1 | 0x2;  // HDI_WIDTH|HDI_TEXT
    hi.cxy = 120;
    hi.text = u16str("Name", buf);
    CHECK(header && send_w(header, 0x120A, 0, (i64)(uintptr_t)&hi) == 0 &&
          send_w(header, 0x1200, 0, 0) == 1,
          "HDM_INSERTITEMW/count");

    // tooltip tools (stored, never shown)
    void* tip = make("tooltips_class32", 108);
    struct toolinfo { u32 cb; u32 flags; void* hwnd; u64 uid; i32 rect[4];
                      void* inst; const u16* text; i64 lparam; void* res; };
    toolinfo tinfo = {};
    tinfo.cb = sizeof(tinfo);
    tinfo.hwnd = parent;
    tinfo.uid = 55;
    tinfo.text = u16str("hint", buf);
    CHECK(tip && send_w(tip, 0x0432, 0, (i64)(uintptr_t)&tinfo) == 1 &&
          send_w(tip, 0x040D, 0, 0) == 1 &&
          send_w(tip, 0x0432, 0, (i64)(uintptr_t)&tinfo) == 0,
          "TTM_ADDTOOLW stores, duplicate rejected, count real");
    send_w(tip, 0x0433, 0, (i64)(uintptr_t)&tinfo);          // TTM_DELTOOLW
    CHECK(send_w(tip, 0x040D, 0, 0) == 0, "TTM_DELTOOLW removes");

    // toolbar buttons
    void* toolbar = make("ToolbarWindow32", 109);
    struct tbbutton { i32 bitmap; i32 id; u8 state; u8 style; u8 res[6];
                      i64 data; i64 str; };
    tbbutton btns[2] = {};
    btns[0].id = 2001; btns[0].state = 0x04;  // TBSTATE_ENABLED
    btns[1].id = 2002; btns[1].state = 0x04;
    send_w(toolbar, 0x0414, 2, (i64)(uintptr_t)btns);        // TB_ADDBUTTONS
    send_w(toolbar, 0x0401, 2002, 0);                        // TB_ENABLEBUTTON off
    tbbutton got_btn = {};
    CHECK(toolbar && send_w(toolbar, 0x0418, 0, 0) == 2 &&
          send_w(toolbar, 0x0409, 2001, 0) == 1 &&
          send_w(toolbar, 0x0409, 2002, 0) == 0 &&
          send_w(toolbar, 0x0417, 1, (i64)(uintptr_t)&got_btn) == 1 &&
          got_btn.id == 2002,
          "TB_ADDBUTTONS/count/enable/getbutton");

    // datetime / monthcal / hotkey / syslink state
    void* dt = make("SysDateTimePick32", 110);
    u16 systime[8] = {2026, 12, 2, 22, 7, 30, 0, 0};
    send_w(dt, 0x1002, 0, (i64)(uintptr_t)systime);          // DTM_SETSYSTEMTIME
    u16 systime_out[8] = {};
    CHECK(dt && send_w(dt, 0x1001, 0, (i64)(uintptr_t)systime_out) == 0 &&
          systime_out[0] == 2026 && systime_out[3] == 22,
          "DTM_SET/GETSYSTEMTIME round-trip");
    void* mc = make("SysMonthCal32", 111);
    send_w(mc, 0x1002, 0, (i64)(uintptr_t)systime);          // MCM_SETCURSEL
    memset(systime_out, 0, sizeof(systime_out));
    send_w(mc, 0x1001, 0, (i64)(uintptr_t)systime_out);      // MCM_GETCURSEL
    CHECK(mc && systime_out[0] == 2026, "MCM_SET/GETCURSEL round-trip");
    void* hot = make("msctls_hotkey32", 112);
    send_w(hot, 0x0401, (u64)(0x41 | (2 << 8)), 0);          // HKM_SETHOTKEY Ctrl+A
    CHECK(hot && send_w(hot, 0x0402, 0, 0) == (0x41 | (2 << 8)),
          "HKM_SET/GETHOTKEY round-trip");
    void* link = make("SysLink", 113);
    static u8 litem[528];
    memset(litem, 0, sizeof(litem));
    *(u32*)litem = 0x1 | 0x4;  // LIF_ITEMID|LIF_URL
    u16str("id1", (u16*)(litem + 16));
    u16str("https://example.invalid/", (u16*)(litem + 112));
    send_w(link, 0x0702, 0, (i64)(uintptr_t)litem);          // LM_SETITEM
    memset(litem + 16, 0, 96);
    memset(litem + 112, 0, 256);
    CHECK(link && send_w(link, 0x0703, 0, (i64)(uintptr_t)litem) == 1 &&
          ((u16*)(litem + 112))[0] == 'h' &&
          send_w(link, 0x0700, 0, 0) == 0,
          "LM_SET/GETITEM round-trip, LM_HITTEST honest FALSE");

    // WM_SETTEXT/GETTEXT on a control via the title record
    send_w(prog, 0x000C, 0, (i64)(uintptr_t)u16str("Loading", buf));
    u16 ptext[64] = {};
    CHECK(send_w(prog, 0x000D, 64, (i64)(uintptr_t)ptext) == 7 &&
          ptext[0] == 'L', "control WM_SETTEXT/GETTEXT");

    // unimplemented classes fail honestly (slice 4b)
    void* lv = make("SysListView32", 114);
    CHECK(lv == nullptr, "SysListView32 CreateWindow fails (not faked)");
    typedef int (TRT_GUEST_ABI * fn_iccx)(const void*);
    auto iccx_fn = (fn_iccx)trt_resolve_module(nullptr, "comctl32.dll",
                                               "InitCommonControlsEx", 0);
    struct iccx_s { u32 size; u32 icc; };
    iccx_s good = {8, 0x20 | 0x08 | 0x8000};        // PROGRESS|TAB|LINK
    iccx_s bad = {8, 0x01};                          // LISTVIEW
    iccx_s unknown = {8, 0x80000000u};
    CHECK(iccx_fn(&good) == 1 && iccx_fn(&bad) == 0 &&
          iccx_fn(&unknown) == 0,
          "InitCommonControlsEx truth table (supported TRUE, listview/unknown FALSE)");

    // subclass chain: newest first, DefSubclassProc advances, refdata/id
    typedef int (TRT_GUEST_ABI * fn_setsub2)(void*, void*, u64, u64);
    typedef int (TRT_GUEST_ABI * fn_remsub2)(void*, void*, u64);
    auto setsub2 = (fn_setsub2)trt_resolve_module(nullptr, "comctl32.dll", "SetWindowSubclass", 0);
    auto remsub2 = (fn_remsub2)trt_resolve_module(nullptr, "comctl32.dll", "RemoveWindowSubclass", 0);
    setsub2(parent, (void*)&parent_helper::sub_old, 1, 111);
    setsub2(parent, (void*)&parent_helper::sub_new, 2, 222);
    g_sub_order_n = 0;
    const i64 chain_rc = send_w(parent, 0x0400 + 99, 0, 0);
    CHECK(chain_rc == 111 && g_sub_order_n == 3 &&
          g_sub_order[0] == 3 && g_sub_order[1] == 2 &&
          g_sub_order[2] == 1 &&
          g_sub_last_id == 1 && g_sub_last_ref == 111,
          "subclass chain newest-first, DefSubclassProc advances to base");
    remsub2(parent, (void*)&parent_helper::sub_new, 2);
    g_sub_order_n = 0;
    CHECK(send_w(parent, 0x0400 + 99, 0, 0) == 110 &&
          g_sub_order_n == 2 && g_sub_order[0] == 2,
          "RemoveWindowSubclass drops proc from dispatch");
    remsub2(parent, (void*)&parent_helper::sub_old, 1);

    // subclass on a control: chain tail reaches the control state proc
    setsub2(prog, (void*)&parent_helper::sub_old, 9, 999);
    g_sub_order_n = 0;
    const i64 prog_pos = send_w(prog, 0x0408, 0, 0);  // PBM_GETPOS via chain
    CHECK(prog_pos == 15 + 10, "subclassed control: DefSubclassProc reaches state proc");
    remsub2(prog, (void*)&parent_helper::sub_old, 9);

    // Create* helpers + DllGetVersion
    typedef void* (TRT_GUEST_ABI * fn_csw)(u32, const u16*, void*, u32);
    typedef void* (TRT_GUEST_ABI * fn_cud)(u32, int, int, int, int, void*, int,
                                           void*, void*, int, int, int);
    typedef void* (TRT_GUEST_ABI * fn_ctb)(void*, u32, u32, int, void*, u64,
                                           const void*, int, int, int, int,
                                           int, u32);
    typedef i32 (TRT_GUEST_ABI * fn_ver)(void*);
    auto csw = (fn_csw)trt_resolve_module(nullptr, "comctl32.dll", "CreateStatusWindowW", 0);
    auto cud = (fn_cud)trt_resolve_module(nullptr, "comctl32.dll", "CreateUpDownControl", 0);
    auto ctb = (fn_ctb)trt_resolve_module(nullptr, "comctl32.dll", "CreateToolbarEx", 0);
    auto dver = (fn_ver)trt_resolve_module(nullptr, "comctl32.dll", "DllGetVersion", 0);
    CHECK(csw && cud && ctb && dver, "Create* helpers + DllGetVersion resolve");
    void* sw = csw(kChild, u16str("helper", buf), parent, 201);
    u16 sw_text[64] = {};
    CHECK(sw && send_w(sw, 0x040C, 0, (i64)(uintptr_t)sw_text) == 6,
          "CreateStatusWindowW sets part 0 text");
    void* ud2 = cud(kChild, 0, 0, 20, 20, parent, 202, nullptr, buddy, 9, 1, 4);
    CHECK(ud2 && send_w(ud2, 0x0472, 0, 0) == 4,
          "CreateUpDownControl range/pos applied");
    void* tb2 = ctb(parent, kChild, 203, 2, nullptr, 0, btns, 2, 16, 16, 16, 16, 32);
    CHECK(tb2 && send_w(tb2, 0x0418, 0, 0) == 2,
          "CreateToolbarEx buttons applied");
    u32 ver[5] = {20, 0, 0, 0, 0};
    CHECK(dver(ver) == 0 && ver[1] == 6 && ver[4] == 2,
          "DllGetVersion reports 6.0 NT");
    u32 ver_bad[5] = {4, 0, 0, 0, 0};
    CHECK(dver(ver_bad) != 0, "DllGetVersion rejects bad cbSize");

    // destroy frees control state; a fresh control starts at defaults
    destroy_w(prog);
    void* prog2 = make("msctls_progress32", 115);
    CHECK(prog2 && send_w(prog2, 0x0408, 0, 0) == 0,
          "destroyed control state forgotten, fresh defaults");
    destroy_w(parent);
  }

  // R9 slice 3 comdlg32: struct validation, honest cancel, real
  // GetFileTitle, PrintDlgEx cancel shape, IFileDialog COM object.
  // Nothing here may ever report a file/printer chosen.
  {
    typedef int (TRT_GUEST_ABI * fn_bool1)(void*);
    typedef void* (TRT_GUEST_ABI * fn_ptr1)(void*);
    typedef i32 (TRT_GUEST_ABI * fn_hr1)(void*);
    typedef u32 (TRT_GUEST_ABI * fn_ext)(void);
    auto resolve_cdlg = [](const char* n) {
      return trt_resolve_module(nullptr, "comdlg32.dll", n, 0);
    };
    const char* k_cdlg[] = {
        "GetOpenFileNameW", "GetOpenFileNameA", "GetSaveFileNameW",
        "GetSaveFileNameA", "ChooseColorW",    "ChooseColorA",
        "ChooseFontW",      "ChooseFontA",     "PrintDlgW",
        "PrintDlgA",        "PrintDlgExW",     "PrintDlgExA",
        "PageSetupDlgW",    "PageSetupDlgA",   "FindTextW",
        "FindTextA",        "ReplaceTextW",    "ReplaceTextA",
        "GetFileTitleW",    "GetFileTitleA",   "CommDlgExtendedError",
    };
    int all_cdlg = 1;
    for (size_t i = 0; i < sizeof(k_cdlg) / sizeof(k_cdlg[0]); ++i)
      if (!resolve_cdlg(k_cdlg[i])) all_cdlg = 0;
    CHECK(all_cdlg == 1, "all 21 comdlg32 exports resolve");
    auto ext_err = (fn_ext)resolve_cdlg("CommDlgExtendedError");

    // Valid structs cancel with extended error 0; wrong lStructSize is
    // CDERR_STRUCTSIZE (1), NULL is CDERR_INITIALIZATION (2), and the
    // next valid call clears the error again.
    struct { const char* name; u32 size; } k_bool_dlgs[] = {
        {"GetOpenFileNameW", 152}, {"GetOpenFileNameA", 88},
        {"GetSaveFileNameW", 136}, {"ChooseColorW", 72},
        {"ChooseColorA", 36},      {"ChooseFontW", 104},
        {"ChooseFontA", 60},       {"PrintDlgW", 120},
        {"PrintDlgA", 68},         {"PageSetupDlgW", 128},
        {"PageSetupDlgA", 84},
    };
    int matrix_ok = 1;
    for (auto& tc : k_bool_dlgs) {
      auto fn = (fn_bool1)resolve_cdlg(tc.name);
      alignas(8) u8 buf[160] = {};
      *(u32*)buf = tc.size;
      if (!fn || fn(buf) != 0 || ext_err() != 0) matrix_ok = 0;
      *(u32*)buf = 64;  // not a canonical size for any of these
      if (fn(buf) != 0 || ext_err() != 1) matrix_ok = 0;
      if (fn(nullptr) != 0 || ext_err() != 2) matrix_ok = 0;
      *(u32*)buf = tc.size;
      if (fn(buf) != 0 || ext_err() != 0) matrix_ok = 0;
    }
    CHECK(matrix_ok == 1,
          "comdlg struct-size matrix: cancel/STRUCTSIZE/INITIALIZATION/"
          "cleared");

    // PrintDlg PD_RETURNDEFAULT: no printer exists -> PDERR_NODEFAULTPRN.
    {
      auto fn = (fn_bool1)resolve_cdlg("PrintDlgW");
      alignas(8) u8 buf[160] = {};
      *(u32*)buf = 120;
      *(u32*)(buf + 40) = 0x400;  // PD_RETURNDEFAULT
      CHECK(fn(buf) == 0 && ext_err() == 0x1008,
            "PrintDlg PD_RETURNDEFAULT -> PDERR_NODEFAULTPRN");
    }

    // FindText/ReplaceText: NULL cancel, struct validation, and the
    // documented FRERR_BUFFERLENGTHZERO for an empty find buffer.
    {
      auto fn = (fn_ptr1)resolve_cdlg("FindTextW");
      alignas(8) u8 buf[96] = {};
      *(u32*)buf = 80;
      char needle[8] = "x";
      *(void**)(buf + 32) = needle;
      *(u16*)(buf + 48) = 8;
      CHECK(fn(buf) == nullptr && ext_err() == 0,
            "FindTextW valid -> NULL cancel, ext 0");
      *(u16*)(buf + 48) = 0;
      CHECK(fn(buf) == nullptr && ext_err() == 0x4001,
            "FindTextW empty buffer -> FRERR_BUFFERLENGTHZERO");
      *(u32*)buf = 64;
      CHECK(fn(buf) == nullptr && ext_err() == 1,
            "FindTextW bad size -> CDERR_STRUCTSIZE");
    }

    // PrintDlgEx: S_OK + PD_RESULT_CANCEL, struct otherwise untouched;
    // bad struct is E_INVALIDARG with the extended error set.
    {
      auto fn = (fn_hr1)resolve_cdlg("PrintDlgExW");
      alignas(8) u8 buf[160] = {};
      *(u32*)buf = 136;
      *(u32*)(buf + 132) = 1;  // dwResultAction preset to PRINT
      CHECK(fn(buf) == 0 && *(u32*)(buf + 132) == 0 && ext_err() == 0,
            "PrintDlgExW -> S_OK PD_RESULT_CANCEL");
      alignas(8) u8 buf32[96] = {};
      *(u32*)buf32 = 84;
      *(u32*)(buf32 + 80) = 1;
      CHECK(fn(buf32) == 0 && *(u32*)(buf32 + 80) == 0,
            "PrintDlgExW x86 layout -> S_OK PD_RESULT_CANCEL");
      *(u32*)buf = 64;
      CHECK(fn(buf) == (i32)0x80070057 && ext_err() == 1,
            "PrintDlgExW bad size -> E_INVALIDARG + CDERR_STRUCTSIZE");
      CHECK(fn(nullptr) == (i32)0x80070057 && ext_err() == 2,
            "PrintDlgExW NULL -> E_INVALIDARG + CDERR_INITIALIZATION");
    }

    // GetFileTitle: final component, extension kept, small buffer
    // reports the required count including the NUL.
    {
      typedef i32 (TRT_GUEST_ABI * fn_title_w)(const u16*, u16*, u32);
      typedef i32 (TRT_GUEST_ABI * fn_title_a)(const char*, char*, u32);
      auto title_w = (fn_title_w)resolve_cdlg("GetFileTitleW");
      auto title_a = (fn_title_a)resolve_cdlg("GetFileTitleA");
      u16 path[64], out[64];
      const char* p = "C:\\probe\\readme.txt";
      for (int i = 0;; ++i) { path[i] = (u16)p[i]; if (!p[i]) break; }
      bool ok = title_w(path, out, 64) == 0;
      const char* want = "readme.txt";
      for (int i = 0;; ++i) {
        if (out[i] != (u16)want[i]) ok = false;
        if (!want[i]) break;
      }
      CHECK(ok, "GetFileTitleW strips path, keeps extension");
      char out_a[64] = {};
      CHECK(title_a("C:save.dat", out_a, 64) == 0 &&
                strcmp(out_a, "save.dat") == 0,
            "GetFileTitleA strips drive-relative prefix");
      CHECK(title_a("C:\\probe\\readme.txt:ADS", out_a, 64) == 0 &&
                strcmp(out_a, "readme.txt:ADS") == 0,
            "GetFileTitleA keeps ADS stream suffix");
      char small[4] = {};
      CHECK(title_a("C:\\probe\\readme.txt", small, 4) == 11 &&
                strcmp(small, "rea") == 0,
            "GetFileTitleA small buffer -> required count + truncation");
      CHECK(title_a(nullptr, out_a, 64) != 0,
            "GetFileTitleA NULL -> failure");
    }

    // IFileOpenDialog/IFileSaveDialog honest-cancel COM objects.
    {
      typedef i32 (TRT_GUEST_ABI * fn_cocreate)(const void*, void*, u32,
                                                 const void*, void**);
      typedef void (TRT_GUEST_ABI * fn_cotaskfree)(void*);
      auto cocreate = (fn_cocreate)trt_resolve_module(
          nullptr, "ole32.dll", "CoCreateInstance", 0);
      auto cotaskfree = (fn_cotaskfree)trt_resolve_module(
          nullptr, "ole32.dll", "CoTaskMemFree", 0);
      CHECK(cocreate && cotaskfree, "ole32 CoCreateInstance resolves");
      // GUIDs in memory (LE first three fields).
      const u8 clsid_open[16] = {0x9C, 0x5A, 0x1C, 0xDC, 0x8A, 0xE8,
                                 0xDE, 0x4D, 0xA5, 0xA1, 0x60, 0xF8,
                                 0x2A, 0x20, 0xAE, 0xF7};
      const u8 clsid_save[16] = {0xF3, 0xE2, 0xB4, 0xC0, 0x21, 0xBA,
                                 0x73, 0x47, 0x8D, 0xBA, 0x33, 0x5E,
                                 0xC9, 0x46, 0xEB, 0x8B};
      const u8 iid_dialog[16] = {0x36, 0x51, 0xF8, 0x42, 0x7E, 0xDB,
                                 0x9C, 0x43, 0x85, 0xF1, 0xE4, 0x07,
                                 0x5D, 0x13, 0x5F, 0xC8};
      const u8 iid_open[16] = {0x88, 0x72, 0x7C, 0xD5, 0xAD, 0xD4,
                               0x68, 0x47, 0xBE, 0x02, 0x9D, 0x96,
                               0x95, 0x32, 0xD9, 0x60};
      const u8 iid_save[16] = {0x23, 0xCD, 0xBC, 0x84, 0xDE, 0x5F,
                               0xDB, 0x4C, 0xAE, 0xA4, 0xAF, 0x64,
                               0xB8, 0x3D, 0x78, 0xAB};
      const u8 iid_modal[16] = {0x57, 0x16, 0xDB, 0xB4, 0xD7, 0x70,
                                0x5E, 0x48, 0x8E, 0x3E, 0x6F, 0xCB,
                                0x5A, 0x5C, 0x18, 0x02};
      // vtable slots: QI 0, AddRef 1, Release 2, Show 3,
      // SetFileTypes 4, SetFileTypeIndex 5, GetFileTypeIndex 6,
      // Advise 7, Unadvise 8, SetOptions 9, GetOptions 10,
      // GetFolder 13, SetFileName 15, GetFileName 16, SetTitle 17,
      // GetResult 20, GetResults 27 (open).
      auto slot = [](void* obj, int i) -> void* {
        return (*(void***)obj)[i];
      };
      typedef i32 (TRT_GUEST_ABI * m_hr)(void*);
      typedef i32 (TRT_GUEST_ABI * m_hr_ptr)(void*, void*);
      typedef i32 (TRT_GUEST_ABI * m_hr_u32)(void*, u32);
      typedef i32 (TRT_GUEST_ABI * m_hr_u32p)(void*, u32*);
      typedef i32 (TRT_GUEST_ABI * m_qi)(void*, const void*, void**);
      typedef u32 (TRT_GUEST_ABI * m_ref)(void*);

      void* dlg = nullptr;
      i32 hr = cocreate(clsid_open, nullptr, 1, iid_open, &dlg);
      CHECK(hr == 0 && dlg != nullptr,
            "CoCreate CLSID_FileOpenDialog -> IFileOpenDialog");
      if (dlg) {
        u16 title[32];
        const char* t = "Open save";
        for (int i = 0;; ++i) { title[i] = (u16)t[i]; if (!t[i]) break; }
        CHECK(((m_hr_ptr)slot(dlg, 17))(dlg, title) == 0,
              "IFileDialog::SetTitle stores");
        CHECK(((m_hr_u32)slot(dlg, 9))(dlg, 0x120) == 0,
              "IFileDialog::SetOptions stores");
        u32 opts = 0;
        CHECK(((m_hr_u32p)slot(dlg, 10))(dlg, &opts) == 0 &&
                  opts == 0x120,
              "IFileDialog::GetOptions round-trips");
        struct { const u16* name; const u16* spec; } specs[1];
        u16 fname[16], fspec[16];
        const char* fn1 = "Saves";
        const char* fs1 = "*.sav";
        for (int i = 0;; ++i) { fname[i] = (u16)fn1[i]; if (!fn1[i]) break; }
        for (int i = 0;; ++i) { fspec[i] = (u16)fs1[i]; if (!fs1[i]) break; }
        specs[0].name = fname;
        specs[0].spec = fspec;
        typedef i32 (TRT_GUEST_ABI * m_types)(void*, u32, const void*);
        CHECK(((m_types)slot(dlg, 4))(dlg, 1, specs) == 0 &&
                  ((m_hr_u32)slot(dlg, 5))(dlg, 1) == 0 &&
                  ((m_hr_u32)slot(dlg, 5))(dlg, 2) != 0,
              "SetFileTypes/SetFileTypeIndex validate index");
        CHECK(((m_hr_ptr)slot(dlg, 3))(dlg, nullptr) ==
                  (i32)0x800704C7,
              "IFileOpenDialog::Show -> ERROR_CANCELLED");
        void* result = (void*)1;
        CHECK(((m_hr_ptr)slot(dlg, 20))(dlg, &result) != 0 &&
                  result == nullptr,
              "GetResult after cancel -> E_FAIL, NULL (never fake file)");
        result = (void*)1;
        CHECK(((m_hr_ptr)slot(dlg, 27))(dlg, &result) != 0 &&
                  result == nullptr,
              "GetResults after cancel -> E_FAIL, NULL");
        void* q = nullptr;
        CHECK(((m_qi)slot(dlg, 0))(dlg, iid_dialog, &q) == 0 && q == dlg,
              "QI IFileDialog ok");
        if (q) ((m_ref)slot(q, 2))(q);
        q = nullptr;
        CHECK(((m_qi)slot(dlg, 0))(dlg, iid_modal, &q) == 0 && q == dlg,
              "QI IModalWindow ok");
        if (q) ((m_ref)slot(q, 2))(q);
        q = (void*)1;
        CHECK(((m_qi)slot(dlg, 0))(dlg, iid_save, &q) ==
                      (i32)0x80004002 &&
                  q == nullptr,
              "QI IFileSaveDialog on open dialog -> E_NOINTERFACE");
        CHECK(((m_ref)slot(dlg, 2))(dlg) == 0,
              "IFileOpenDialog Release frees at zero");
      }

      void* sdlg = nullptr;
      hr = cocreate(clsid_save, nullptr, 1, iid_save, &sdlg);
      CHECK(hr == 0 && sdlg != nullptr,
            "CoCreate CLSID_FileSaveDialog -> IFileSaveDialog");
      if (sdlg) {
        u16 name[32];
        const char* n = "slot1.sav";
        for (int i = 0;; ++i) { name[i] = (u16)n[i]; if (!n[i]) break; }
        CHECK(((m_hr_ptr)slot(sdlg, 15))(sdlg, name) == 0,
              "IFileSaveDialog::SetFileName stores");
        u16* got = nullptr;
        typedef i32 (TRT_GUEST_ABI * m_getname)(void*, u16**);
        bool name_ok =
            ((m_getname)slot(sdlg, 16))(sdlg, &got) == 0 && got;
        if (name_ok)
          for (int i = 0;; ++i) {
            if (got[i] != (u16)n[i]) name_ok = false;
            if (!n[i]) break;
          }
        CHECK(name_ok, "GetFileName round-trips the set name");
        if (got) cotaskfree(got);
        CHECK(((m_hr_ptr)slot(sdlg, 3))(sdlg, nullptr) ==
                  (i32)0x800704C7,
              "IFileSaveDialog::Show -> ERROR_CANCELLED");
        void* result = (void*)1;
        CHECK(((m_hr_ptr)slot(sdlg, 20))(sdlg, &result) != 0 &&
                  result == nullptr,
              "save GetResult after cancel -> E_FAIL, NULL");
        CHECK(((m_ref)slot(sdlg, 2))(sdlg) == 0,
              "IFileSaveDialog Release frees at zero");
      }

      void* wrong = (void*)1;
      hr = cocreate(clsid_open, nullptr, 1, iid_save, &wrong);
      CHECK(hr == (i32)0x80004002 && wrong == nullptr,
            "CoCreate open CLSID for save IID -> E_NOINTERFACE");
    }
    CHECK(log_contains("IFileOpenDialog::Show -> ERROR_CANCELLED"),
          "log names the IFileOpenDialog cancel");
    CHECK(log_contains("CDERR_STRUCTSIZE"),
          "log names struct-size validation");
  }

  trt_unmap(&be, img);
  free(file);
  if (failures) {
    printf("RESULT: %d FAIL\n", failures);
    return 1;
  }
  printf("RESULT: ALL PASS\n");
  return 0;
}
