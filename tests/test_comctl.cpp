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
int trt_bridge_register_comctl32(void);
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
int g_notify_codes[256];
int g_notify_n = 0;
int g_cd_pre = 0, g_cd_item = 0, g_cd_post = 0;
int g_drawitem_n = 0, g_dispinfo_n = 0;
int count_notify(int code) {
  int n = 0;
  for (int i = 0; i < g_notify_n; ++i)
    if (g_notify_codes[i] == code) ++n;
  return n;
}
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
  // Late ICC layer (also registered from user32 in the real host): accept
  // ICC_WIN95_CLASSES (0x00FF, includes Animate) and report record-only
  // classes once at init instead of failing every CreateWindowEx.
  trt_bridge_register_comctl32();

  printf("tiramisu comctl32 bridge test\n");

  // the bridge must be registered BUILTIN before the guest maps
  CHECK(trt_module_route("comctl32.dll") == TRT_ROUTE_BUILTIN,
        "comctl32.dll routes BUILTIN");

  {
    typedef int(TRT_GUEST_ABI * fn_icc)(const void*);
    struct iccx_test { u32 dwSize; u32 dwICC; };
    auto icc_fn = (fn_icc)trt_resolve_module(
        nullptr, "comctl32.dll", "InitCommonControlsEx", 0);
    iccx_test win95{8, 0x00FFu};  // ICC_WIN95_CLASSES | ICC_BAR_CLASSES
    iccx_test unknown{8, 0x10000u};
    CHECK(icc_fn && icc_fn(&win95) != 0,
          "InitCommonControlsEx(ICC_WIN95_CLASSES=0xFF) -> TRUE");
    CHECK(log_contains("record-only class(es) SysAnimate32"),
          "init reports record-only classes once");
    CHECK(icc_fn && icc_fn(&unknown) == 0,
          "InitCommonControlsEx unknown ICC bits -> FALSE");
  }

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
      static i64 TRT_GUEST_ABI proc(void*, u32 msg, u64, i64 lp) {
        if (msg == 0x0400 + 99) {  // WM_USER+99 subclass probe
          if (g_sub_order_n < 8) g_sub_order[g_sub_order_n++] = 1;
          return 100;
        }
        if (msg == 0x004E) {  // WM_NOTIFY: record + answer custom draw
          const i32 code = *(i32*)((u8*)lp + 16);
          if (g_notify_n < 256) g_notify_codes[g_notify_n++] = code;
          if (code == -12) {  // NM_CUSTOMDRAW
            const u32 stage = *(u32*)((u8*)lp + 24);
            if (stage == 0x1) {  // CDDS_PREPAINT
              ++g_cd_pre;
              return 0x20 | 0x10;  // NOTIFYITEMDRAW|NOTIFYPOSTPAINT
            }
            if (stage == 0x10001) {  // CDDS_ITEMPREPAINT
              ++g_cd_item;
              *(u32*)((u8*)lp + 80) = 0x0000FF;  // clrText red
              return 0;
            }
            if (stage == 0x2) ++g_cd_post;  // CDDS_POSTPAINT
            return 0;
          }
          if (code == -177) {  // LVN_GETDISPINFOW: supply the text
            ++g_dispinfo_n;
            u16* text = *(u16**)((u8*)lp + 24 + 24);
            if (text) {
              text[0] = 'd'; text[1] = 'i'; text[2] = 's';
              text[3] = 'p'; text[4] = 0;
            }
            return 0;
          }
          return 0;
        }
        if (msg == 0x002B) {  // WM_DRAWITEM (owner-draw ListView)
          ++g_drawitem_n;
          return 1;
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

    // ---- slice 4b: SysListView32 items/columns/subitems ----
    struct lvitem { u32 mask; i32 item; i32 sub; u32 state; u32 smask;
                    const u16* text; i32 cch; i32 image; i64 lparam;
                    i32 indent; i32 group; };
    struct lvcol { u32 mask; u32 fmt; i32 cx; const u16* text; i32 cch;
                   i32 sub; i32 image; i32 order; i32 cxmin; i32 cxdef;
                   i32 cxideal; };
    struct lv_cmp {
      static int TRT_GUEST_ABI by_lparam(i64 a, i64 b, i64) {
        return a < b ? -1 : (a > b ? 1 : 0);
      }
    };
    void* lv = make("SysListView32", 114);
    CHECK(lv != nullptr, "SysListView32 creates (slice 4b)");
    lvcol lc = {};
    lc.mask = 0x1 | 0x2 | 0x4;  // LVCF_FMT|WIDTH|TEXT
    lc.fmt = 0; lc.cx = 120; lc.text = u16str("Name", buf);
    const i64 col0 = send_w(lv, 0x1061, 0, (i64)(uintptr_t)&lc);  // INSERTCOLUMNW
    lc.cx = 80; lc.text = u16str("Size", buf2);
    const i64 col1 = send_w(lv, 0x1061, 1, (i64)(uintptr_t)&lc);
    u16 col_text[64] = {};
    lvcol lg = {};
    lg.mask = 0x2 | 0x4; lg.text = col_text; lg.cch = 64;
    CHECK(col0 == 0 && col1 == 1 &&
          send_w(lv, 0x105F, 1, (i64)(uintptr_t)&lg) == 1 &&
          lg.cx == 80 && col_text[0] == 'S' &&
          send_w(lv, 0x101D, 0, 0) == 120,
          "LVM_INSERTCOLUMNW/GETCOLUMNW/GETCOLUMNWIDTH round-trip");
    send_w(lv, 0x101E, 0, 150);  // LVM_SETCOLUMNWIDTH
    CHECK(send_w(lv, 0x101D, 0, 0) == 150, "LVM_SETCOLUMNWIDTH round-trip");
    void* lv_header = (void*)(uintptr_t)send_w(lv, 0x101F, 0, 0);  // GETHEADER
    CHECK(lv_header != nullptr &&
          send_w(lv_header, 0x1200, 0, 0) == 2,
          "LVM_GETHEADER real SysHeader32 child with synced columns");

    lvitem li = {};
    li.mask = 0x1 | 0x4;  // LVIF_TEXT|LVIF_PARAM
    li.item = 0; li.text = u16str("beta", buf); li.lparam = 30;
    const i64 item0 = send_w(lv, 0x104D, 0, (i64)(uintptr_t)&li);  // INSERTITEMW
    li.item = 1; li.text = u16str("alpha", buf2); li.lparam = 10;
    const i64 item1 = send_w(lv, 0x104D, 0, (i64)(uintptr_t)&li);
    li.item = 2; li.text = u16str("gamma", buf); li.lparam = 20;
    send_w(lv, 0x104D, 0, (i64)(uintptr_t)&li);
    CHECK(item0 == 0 && item1 == 1 && send_w(lv, 0x1004, 0, 0) == 3,
          "LVM_INSERTITEMW/count");
    // subitem text on item 0, column 1
    lvitem ls = {};
    ls.mask = 0x1; ls.item = 0; ls.sub = 1; ls.text = u16str("42 KB", buf);
    CHECK(send_w(lv, 0x104C, 0, (i64)(uintptr_t)&ls) == 1,
          "LVM_SETITEMW subitem");
    u16 sub_text[64] = {};
    lvitem lsg = {};
    lsg.mask = 0x1; lsg.item = 0; lsg.sub = 1; lsg.text = sub_text; lsg.cch = 64;
    CHECK(send_w(lv, 0x104B, 0, (i64)(uintptr_t)&lsg) == 1 &&
          sub_text[0] == '4' && sub_text[3] == 'K',
          "LVM_GETITEMW subitem text round-trip");
    u16 item_text[64] = {};
    lvitem lig = {};
    lig.sub = 0; lig.text = item_text; lig.cch = 64;
    CHECK(send_w(lv, 0x1073, 1, (i64)(uintptr_t)&lig) == 5 &&
          item_text[0] == 'a',
          "LVM_GETITEMTEXTW returns text + length");
    // selection state + next-item search
    lvitem lst = {};
    lst.state = 0x2; lst.smask = 0x2;  // LVIS_SELECTED
    send_w(lv, 0x102B, 2, (i64)(uintptr_t)&lst);  // SETITEMSTATE
    CHECK(send_w(lv, 0x1032, 0, 0) == 1 &&
          send_w(lv, 0x100C, -1, 0x2) == 2 &&
          send_w(lv, 0x102C, 2, 0x2) == 0x2,
          "LVM_SETITEMSTATE/GETSELECTEDCOUNT/GETNEXTITEM(selected)");
    // find by string (partial, case-insensitive) and by param
    struct lvfind { u32 flags; u32 pad; const u16* text; i64 lparam;
                    i32 pt[2]; u32 vk; };
    lvfind lf = {};
    lf.flags = 0x2 | 0x8;  // LVFI_STRING|LVFI_PARTIAL
    lf.text = u16str("GAM", buf);
    CHECK(send_w(lv, 0x1053, -1, (i64)(uintptr_t)&lf) == 2,
          "LVM_FINDITEMW partial case-insensitive");
    lf.flags = 0x1; lf.lparam = 10;  // LVFI_PARAM
    CHECK(send_w(lv, 0x1053, -1, (i64)(uintptr_t)&lf) == 1,
          "LVM_FINDITEMW by lParam");
    // sort by lParam via guest comparator: alpha(10) gamma(20) beta(30)
    CHECK(send_w(lv, 0x1030, 0, (i64)(uintptr_t)&lv_cmp::by_lparam) == 1,
          "LVM_SORTITEMS guest comparator runs");
    memset(item_text, 0, sizeof(item_text));
    send_w(lv, 0x1073, 0, (i64)(uintptr_t)&lig);
    const bool sorted_first = item_text[0] == 'a';
    memset(item_text, 0, sizeof(item_text));
    send_w(lv, 0x1073, 2, (i64)(uintptr_t)&lig);
    CHECK(sorted_first && item_text[0] == 'b' &&
          send_w(lv, 0x100C, -1, 0x2) == 1,
          "LVM_SORTITEMS order real, selection follows item");
    // column order array
    i32 order[2] = {1, 0};
    i32 order_out[2] = {0, 0};
    CHECK(send_w(lv, 0x103A, 2, (i64)(uintptr_t)order) == 1 &&
          send_w(lv, 0x103B, 2, (i64)(uintptr_t)order_out) == 1 &&
          order_out[0] == 1 && order_out[1] == 0,
          "LVM_SETCOLUMNORDERARRAY/GET round-trip");
    // delete item + column (subitem data goes with the column)
    CHECK(send_w(lv, 0x1008, 0, 0) == 1 && send_w(lv, 0x1004, 0, 0) == 2,
          "LVM_DELETEITEM shifts");
    CHECK(send_w(lv, 0x101C, 1, 0) == 1 &&
          send_w(lv, 0x101D, 1, 0) == 0,
          "LVM_DELETECOLUMN removes column");
    // extended style mask semantics + colors
    send_w(lv, 0x1036, 0x1, 0x1);   // SETEXTENDEDLISTVIEWSTYLE gridlines
    send_w(lv, 0x1001, 0x00112233, 0);  // SETBKCOLOR
    CHECK(send_w(lv, 0x1037, 0, 0) == 0x1 &&
          send_w(lv, 0x1000, 0, 0) == 0x00112233,
          "LVM extended style + bk color round-trip");
    // hittest below the last row is nowhere; editlabel has no session
    u8 hit[24] = {};
    *(i32*)(hit + 0) = 10; *(i32*)(hit + 4) = 1000;
    CHECK(send_w(lv, 0x1012, 0, (i64)(uintptr_t)hit) == -1 &&
          *(i32*)(hit + 12) == -1 &&
          send_w(lv, 0x1076, 0, 0) == 0,
          "LVM_HITTEST below rows nowhere, LVM_EDITLABELW NULL (not faked)");
    send_w(lv, 0x1009, 0, 0);  // DELETEALLITEMS
    CHECK(send_w(lv, 0x1004, 0, 0) == 0, "LVM_DELETEALLITEMS empties");
    // ANSI variants + LPSTR_TEXTCALLBACK round-trip
    lvitem la = {};
    la.mask = 0x1; la.item = 0;
    la.text = (const u16*)"ansi";
    char ansi_out[16] = {};
    lvitem lag = {};
    lag.text = (const u16*)ansi_out; lag.cch = 16;
    CHECK(send_w(lv, 0x1007, 0, (i64)(uintptr_t)&la) == 0 &&
          send_w(lv, 0x102D, 0, (i64)(uintptr_t)&lag) == 4 &&
          ansi_out[0] == 'a' && ansi_out[3] == 'i',
          "LVM_INSERTITEMA/GETITEMTEXTA round-trip");
    la.item = 1; la.text = (const u16*)(uintptr_t)-1;
    lvitem lcb = {};
    lcb.mask = 0x1; lcb.item = 1; lcb.text = item_text; lcb.cch = 64;
    CHECK(send_w(lv, 0x104D, 0, (i64)(uintptr_t)&la) == 1 &&
          send_w(lv, 0x104B, 0, (i64)(uintptr_t)&lcb) == 1 &&
          lcb.text == (const u16*)(uintptr_t)-1 &&
          send_w(lv, 0x10B4, 1, 0) > 0 &&
          send_w(lv, 0x10B5, (u64)send_w(lv, 0x10B4, 1, 0), 0) == 1,
          "LPSTR_TEXTCALLBACK round-trips, MAPINDEXTOID/MAPIDTOINDEX");

    // owner-data virtual count + sparse selection state
    void* lv_virt = create_w(0, u16str("SysListView32", buf), nullptr,
                             kChild | 0x1000u | 0x1u,  // OWNERDATA|REPORT
                             0, 0, 100, 20, parent, (void*)(uintptr_t)116,
                             nullptr, nullptr);
    send_w(lv_virt, 0x102F, 5, 0);  // LVM_SETITEMCOUNT
    send_w(lv_virt, 0x102B, 2, (i64)(uintptr_t)&lst);
    CHECK(lv_virt && send_w(lv_virt, 0x1004, 0, 0) == 5 &&
          send_w(lv_virt, 0x1032, 0, 0) == 1 &&
          send_w(lv_virt, 0x100C, -1, 0x2) == 2,
          "LVS_OWNERDATA SETITEMCOUNT + selection state");

    // ---- slice 4b: SysTreeView32 nodes/expand/selection ----
    struct tvitem { u32 mask; u32 pad; void* item; u32 state; u32 smask;
                    const u16* text; i32 cch; i32 image; i32 selimage;
                    i32 children; i64 lparam; };
    struct tvinsert { void* parent; void* after; tvitem item; };
    struct tv_cmp {
      static int TRT_GUEST_ABI by_lparam_desc(i64 a, i64 b, i64) {
        return a > b ? -1 : (a < b ? 1 : 0);
      }
    };
    void* tv = make("SysTreeView32", 117);
    CHECK(tv != nullptr, "SysTreeView32 creates (slice 4b)");
    auto tv_insert = [&](void* parent_node, void* after, const char* text,
                         i64 lparam, u16* tbuf) {
      tvinsert ins = {};
      ins.parent = parent_node;
      ins.after = after;
      ins.item.mask = 0x1 | 0x4;  // TVIF_TEXT|TVIF_PARAM
      ins.item.text = u16str(text, tbuf);
      ins.item.lparam = lparam;
      return (void*)(uintptr_t)send_w(tv, 0x1132, 0, (i64)(uintptr_t)&ins);
    };
    void* const kRoot = (void*)(uintptr_t)-0x10000ll;
    void* const kLast = (void*)(uintptr_t)-0xFFFell;
    void* const kSort = (void*)(uintptr_t)-0xFFFDll;
    void* root_a = tv_insert(kRoot, kLast, "Animals", 1, buf);
    void* root_b = tv_insert(kRoot, kLast, "Plants", 2, buf2);
    void* child_cat = tv_insert(root_a, kLast, "Cat", 11, buf);
    void* child_dog = tv_insert(root_a, kLast, "Dog", 12, buf2);
    void* child_oak = tv_insert(root_b, kSort, "Oak", 21, buf);
    CHECK(root_a && root_b && child_cat && child_dog && child_oak &&
          root_a != root_b && child_cat != child_dog &&
          send_w(tv, 0x1105, 0, 0) == 5,
          "TVM_INSERTITEMW roots+children, distinct handles, count");
    // collapsed by default: only roots visible
    CHECK(send_w(tv, 0x1110, 0, 0) == 2 &&
          send_w(tv, 0x110A, 0x4, (i64)(uintptr_t)root_a) ==
              (i64)(uintptr_t)child_cat &&
          send_w(tv, 0x110A, 0x3, (i64)(uintptr_t)child_cat) ==
              (i64)(uintptr_t)root_a,
          "TVM collapsed visible count, CHILD/PARENT navigation");
    // expand Animals: Cat+Dog become visible, Plants still collapsed
    CHECK(send_w(tv, 0x1102, 0x2, (i64)(uintptr_t)root_a) == 1 &&
          send_w(tv, 0x1110, 0, 0) == 4 &&
          send_w(tv, 0x110A, 0x6, (i64)(uintptr_t)root_a) ==
              (i64)(uintptr_t)child_cat &&
          send_w(tv, 0x110A, 0x6, (i64)(uintptr_t)child_dog) ==
              (i64)(uintptr_t)root_b,
          "TVM_EXPAND reveals children, NEXTVISIBLE walks them");
    tvitem tvg = {};
    u16 tv_text[64] = {};
    tvg.mask = 0x1 | 0x4 | 0x8 | 0x40;  // TEXT|PARAM|STATE|CHILDREN
    tvg.item = root_a; tvg.text = tv_text; tvg.cch = 64; tvg.smask = 0xFFFFFFFFu;
    CHECK(send_w(tv, 0x113E, 0, (i64)(uintptr_t)&tvg) == 1 &&
          tv_text[0] == 'A' && tvg.lparam == 1 &&
          (tvg.state & 0x20u) != 0 && tvg.children == 1,
          "TVM_GETITEMW text/param/expanded-state/children");
    // toggle collapses again; ENSUREVISIBLE re-expands ancestors
    send_w(tv, 0x1102, 0x3, (i64)(uintptr_t)root_a);  // TVE_TOGGLE
    const bool collapsed = send_w(tv, 0x1110, 0, 0) == 2;
    CHECK(collapsed &&
          send_w(tv, 0x1114, 0, (i64)(uintptr_t)child_dog) == 1 &&
          send_w(tv, 0x1110, 0, 0) == 4,
          "TVM_EXPAND toggle collapses, ENSUREVISIBLE re-expands");
    // selection: caret + TVIS_SELECTED coherence
    CHECK(send_w(tv, 0x110B, 0x9, (i64)(uintptr_t)child_cat) == 1 &&
          send_w(tv, 0x110A, 0x9, 0) == (i64)(uintptr_t)child_cat &&
          send_w(tv, 0x1127, (u64)(uintptr_t)child_cat, 0x2) == 0x2 &&
          send_w(tv, 0x1146, 0, 0) == 1,
          "TVM_SELECTITEM caret/selected state/count");
    // set item text/state directly
    tvitem ts = {};
    ts.mask = 0x1 | 0x8;
    ts.item = child_dog;
    ts.text = u16str("Doggo", buf);
    ts.state = 0x10; ts.smask = 0x10;  // TVIS_BOLD
    memset(tv_text, 0, sizeof(tv_text));
    tvg.item = child_dog; tvg.text = tv_text;
    CHECK(send_w(tv, 0x113F, 0, (i64)(uintptr_t)&ts) == 1 &&
          send_w(tv, 0x113E, 0, (i64)(uintptr_t)&tvg) == 1 &&
          tv_text[0] == 'D' && tv_text[3] == 'g' && (tvg.state & 0x10u),
          "TVM_SETITEMW text + bold state round-trip");
    // sort children of Animals by text: Cat, Doggo (already) then CB desc
    struct tvsortcb { void* parent; void* fn; i64 lparam; };
    tvsortcb scb = {root_a, (void*)&tv_cmp::by_lparam_desc, 0};
    CHECK(send_w(tv, 0x1115, 0, (i64)(uintptr_t)&scb) == 1 &&
          send_w(tv, 0x110A, 0x4, (i64)(uintptr_t)root_a) ==
              (i64)(uintptr_t)child_dog,
          "TVM_SORTCHILDRENCB guest comparator reorders siblings");
    CHECK(send_w(tv, 0x1113, 0, (i64)(uintptr_t)root_a) == 1 &&
          send_w(tv, 0x110A, 0x4, (i64)(uintptr_t)root_a) ==
              (i64)(uintptr_t)child_cat,
          "TVM_SORTCHILDREN alphabetical");
    // indent/colors/extended style round-trips
    send_w(tv, 0x1107, 24, 0);                    // SETINDENT
    send_w(tv, 0x111D, 0, 0x00ABCDEF);            // SETBKCOLOR
    send_w(tv, 0x112C, 0x4, 0x4);                 // SETEXTENDEDSTYLE
    CHECK(send_w(tv, 0x1106, 0, 0) == 24 &&
          send_w(tv, 0x111F, 0, 0) == 0x00ABCDEF &&
          send_w(tv, 0x112D, 0, 0) == 0x4,
          "TVM indent/bk/extended-style round-trip");
    // hittest/editlabel honesty
    u8 tvhit[24] = {};
    CHECK(send_w(tv, 0x1111, 0, (i64)(uintptr_t)tvhit) == 0 &&
          *(u64*)(tvhit + 16) == 0 &&
          send_w(tv, 0x1141, 0, (i64)(uintptr_t)child_cat) == 0,
          "TVM_HITTEST nowhere, TVM_EDITLABELW NULL (not faked)");
    // delete subtree, then all
    CHECK(send_w(tv, 0x1101, 0, (i64)(uintptr_t)root_b) == 1 &&
          send_w(tv, 0x1105, 0, 0) == 3,
          "TVM_DELETEITEM removes subtree");
    CHECK(send_w(tv, 0x1101, 0, (i64)(uintptr_t)kRoot) == 1 &&
          send_w(tv, 0x1105, 0, 0) == 0 &&
          send_w(tv, 0x110A, 0x9, 0) == 0,
          "TVM_DELETEITEM TVI_ROOT clears all + caret");
    tvinsert ins_a = {};
    ins_a.parent = kRoot; ins_a.after = kLast;
    ins_a.item.mask = 0x1;
    ins_a.item.text = (const u16*)"ansi-root";
    void* ansi_root = (void*)(uintptr_t)send_w(tv, 0x1100, 0,
                                                (i64)(uintptr_t)&ins_a);
    memset(tv_text, 0, sizeof(tv_text));
    tvg.item = ansi_root; tvg.text = tv_text; tvg.mask = 0x1; tvg.cch = 64;
    CHECK(ansi_root && send_w(tv, 0x1105, 0, 0) == 1 &&
          send_w(tv, 0x113E, 0, (i64)(uintptr_t)&tvg) == 1 &&
          tv_text[0] == 'a' && tv_text[4] == '-',
          "TVM_INSERTITEMA text stored, GETITEMW reads it");

    // remainder classes create for real now (state below)
    void* comboex = make("ComboBoxEx32", 118);
    CHECK(comboex != nullptr, "ComboBoxEx32 creates (remainder slice)");
    typedef int (TRT_GUEST_ABI * fn_iccx)(const void*);
    auto iccx_fn = (fn_iccx)trt_resolve_module(nullptr, "comctl32.dll",
                                               "InitCommonControlsEx", 0);
    struct iccx_s { u32 size; u32 icc; };
    iccx_s good = {8, 0x20 | 0x08 | 0x8000};        // PROGRESS|TAB|LINK
    iccx_s listtree = {8, 0x01 | 0x02};             // LISTVIEW|TREEVIEW
    iccx_s userex = {8, 0x200 | 0x400 | 0x800};     // USEREX|COOL|INTERNET
    iccx_s bad = {8, 0x1000};                       // PAGESCROLLER: record-only class
    iccx_s unknown = {8, 0x80000000u};
    // PAGESCROLLER is a real ICC bit and SysPager is registered as an inert
    // record-only class, so it answers TRUE (Windows does too); only an ICC bit
    // the bridge has never heard of is FALSE.
    CHECK(iccx_fn(&good) == 1 && iccx_fn(&listtree) == 1 &&
          iccx_fn(&userex) == 1 && iccx_fn(&bad) == 1 &&
          iccx_fn(&unknown) == 0,
          "InitCommonControlsEx truth table (known ICC TRUE incl. record-only, unknown FALSE)");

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


    // ---- remainder: ListView notify/paint/custom-draw/geometry ----
    {
      void* lv2 = create_w(0, u16str("SysListView32", buf), nullptr,
                           kChild | 0x1u,  // LVS_REPORT
                           0, 0, 300, 200, parent, (void*)(uintptr_t)130,
                           nullptr, nullptr);
      lvcol c2 = {};
      c2.mask = 0x1 | 0x2 | 0x4; c2.cx = 120; c2.text = u16str("Name", buf);
      send_w(lv2, 0x1061, 0, (i64)(uintptr_t)&c2);
      c2.cx = 80; c2.text = u16str("Size", buf2);
      send_w(lv2, 0x1061, 1, (i64)(uintptr_t)&c2);
      g_notify_n = 0;
      lvitem i2 = {};
      i2.mask = 0x1 | 0x4;  // TEXT|PARAM
      const char* names[3] = {"one", "two", "three"};
      for (int i = 0; i < 3; ++i) {
        i2.item = i; i2.text = u16str(names[i], buf); i2.lparam = i * 7;
        send_w(lv2, 0x104D, 0, (i64)(uintptr_t)&i2);
      }
      CHECK(count_notify(-102) == 3,
            "LVN_INSERTITEM notified per insert");
      lvitem st2 = {};
      st2.state = 0x2; st2.smask = 0x2;  // LVIS_SELECTED
      send_w(lv2, 0x102B, 1, (i64)(uintptr_t)&st2);
      send_w(lv2, 0x102B, 1, (i64)(uintptr_t)&st2);  // no change, no notify
      CHECK(count_notify(-101) == 1,
            "LVN_ITEMCHANGED only on real state change");
      // geometry from the paint layout: header 18, rows 16
      i32 rc2[4] = {0, 0, 0, 0};  // LVIR_BOUNDS
      CHECK(send_w(lv2, 0x100E, 1, (i64)(uintptr_t)rc2) == 1 &&
            rc2[0] == 0 && rc2[1] == 34 && rc2[2] == 200 && rc2[3] == 50,
            "LVM_GETITEMRECT matches paint layout");
      u8 hit2[24] = {};
      *(i32*)(hit2 + 0) = 150; *(i32*)(hit2 + 4) = 40;
      const i64 hit_rc = send_w(lv2, 0x1039, 0, (i64)(uintptr_t)hit2);
      CHECK(hit_rc == 1 && *(i32*)(hit2 + 16) == 1,
            "LVM_SUBITEMHITTEST finds row+column");
      *(i32*)(hit2 + 0) = 10; *(i32*)(hit2 + 4) = 5;  // header zone
      CHECK(send_w(lv2, 0x1012, 0, (i64)(uintptr_t)hit2) == -1,
            "LVM_HITTEST header zone is nowhere");
      // paint: custom-draw stages to the parent
      g_cd_pre = g_cd_item = g_cd_post = 0;
      send_w(lv2, 0x000F, 0, 0);  // WM_PAINT
      CHECK(g_cd_pre == 1 && g_cd_item == 3 && g_cd_post == 1,
            "NM_CUSTOMDRAW prepaint/item/postpaint stages");
      CHECK(send_w(lv2, 0x1008, 0, 0) == 1 && count_notify(-103) == 1,
            "LVN_DELETEITEM notified");
      send_w(lv2, 0x1009, 0, 0);
      CHECK(count_notify(-104) == 1, "LVN_DELETEALLITEMS notified");
      destroy_w(lv2);
      // owner-draw + callback text via LVN_GETDISPINFOW
      void* lv3 = create_w(0, u16str("SysListView32", buf), nullptr,
                           kChild | 0x1u | 0x400u,  // REPORT|OWNERDRAWFIXED
                           0, 0, 300, 200, parent, (void*)(uintptr_t)131,
                           nullptr, nullptr);
      c2.cx = 120; c2.text = u16str("Name", buf);
      send_w(lv3, 0x1061, 0, (i64)(uintptr_t)&c2);
      i2.item = 0; i2.text = u16str("own", buf);
      send_w(lv3, 0x104D, 0, (i64)(uintptr_t)&i2);
      i2.item = 1; i2.text = (const u16*)(uintptr_t)-1;  // TEXTCALLBACK
      send_w(lv3, 0x104D, 0, (i64)(uintptr_t)&i2);
      g_drawitem_n = 0; g_dispinfo_n = 0;
      send_w(lv3, 0x000F, 0, 0);
      CHECK(g_drawitem_n == 2, "LVS_OWNERDRAWFIXED WM_DRAWITEM per item");
      CHECK(g_dispinfo_n >= 1,
            "LVN_GETDISPINFOW fetched callback text at paint");
      destroy_w(lv3);
    }

    // ---- remainder: ComboBoxEx32 ----
    {
      struct cbxitem { u32 mask; i64 item; const u16* text; i32 cch;
                       i32 image; i32 sel; i32 overlay; i32 indent;
                       i64 lparam; };
      void* cbx = make("ComboBoxEx32", 132);
      CHECK(cbx != nullptr, "ComboBoxEx32 creates");
      cbxitem ci = {};
      ci.mask = 0x1 | 0x2 | 0x20;  // TEXT|IMAGE|LPARAM
      ci.item = -1; ci.text = u16str("beta", buf); ci.image = 3;
      ci.lparam = 30;
      const i64 cb0 = send_w(cbx, 0x040B, 0, (i64)(uintptr_t)&ci);
      ci.text = u16str("gamma", buf2); ci.image = 4; ci.lparam = 40;
      send_w(cbx, 0x040B, 0, (i64)(uintptr_t)&ci);
      ci.item = 0; ci.text = u16str("alpha", buf); ci.image = 1;
      ci.lparam = 10;
      const i64 cb_first = send_w(cbx, 0x040B, 0, (i64)(uintptr_t)&ci);
      u16 cb_text[64] = {};
      cbxitem cg = {};
      cg.mask = 0x1 | 0x2 | 0x20; cg.item = 1;
      cg.text = cb_text; cg.cch = 64;
      CHECK(cb0 == 0 && cb_first == 0 &&
            send_w(cbx, 0x0146, 0, 0) == 3 &&
            send_w(cbx, 0x040D, 0, (i64)(uintptr_t)&cg) == 1 &&
            cb_text[0] == 'b' && cg.image == 3 && cg.lparam == 30,
            "CBEM_INSERTITEMW/GETITEMW + CB_GETCOUNT round-trip");
      cg.item = 99;
      CHECK(send_w(cbx, 0x040D, 0, (i64)(uintptr_t)&cg) == 0,
            "CBEM_GETITEMW bad index -> FALSE");
      CHECK(send_w(cbx, 0x0402, 0x1234, 0) == 0 &&
            send_w(cbx, 0x0403, 0, 0) == 0x1234,
            "CBEM_SETIMAGELIST/GETIMAGELIST round-trip");
      CHECK(send_w(cbx, 0x014E, 2, 0) == 2 &&
            send_w(cbx, 0x0147, 0, 0) == 2 &&
            send_w(cbx, 0x014E, 99, 0) == -1 &&
            send_w(cbx, 0x0147, 0, 0) == 2,
            "CB_SETCURSEL/GETCURSEL, invalid -> CB_ERR unchanged");
      CHECK(send_w(cbx, 0x014C, -1,
                   (i64)(uintptr_t)u16str("GAM", buf)) == 2,
            "CB_FINDSTRING prefix case-insensitive");
      send_w(cbx, 0x0408, 0x10, 0x10);  // CBEM_SETEXSTYLE CASESENSITIVE
      CHECK(send_w(cbx, 0x0409, 0, 0) == 0x10,
            "CBEM_SETEXSTYLE/GETEXSTYLE round-trip");
      void* combo_child = (void*)(uintptr_t)send_w(cbx, 0x0406, 0, 0);
      void* edit_child = (void*)(uintptr_t)send_w(cbx, 0x0407, 0, 0);
      CHECK(combo_child != nullptr && edit_child != nullptr,
            "CBEM_GETCOMBOCONTROL/GETEDITCONTROL real children");
      send_w(edit_child, 0x000C, 0,
             (i64)(uintptr_t)u16str("gamma", buf));  // WM_SETTEXT
      const i64 unchanged = send_w(cbx, 0x040A, 0, 0);
      send_w(edit_child, 0x000C, 0,
             (i64)(uintptr_t)u16str("typed", buf));
      CHECK(unchanged == 0 && send_w(cbx, 0x040A, 0, 0) == 1,
            "CBEM_HASEDITCHANGED tracks edit child text");
      g_notify_n = 0;
      CHECK(send_w(cbx, 0x0144, 0, 0) == 2 && count_notify(-802) == 1,
            "CB_DELETESTRING + CBEN_DELETEITEM");
      CHECK(send_w(cbx, 0x014F, 1, 0) == -1,
            "CB_SHOWDROPDOWN -> CB_ERR (dropdown UI parked, not faked)");
      send_w(cbx, 0x000F, 0, 0);  // WM_PAINT draws selection
      destroy_w(cbx);
    }

    // ---- remainder: ReBarWindow32 ----
    {
      struct rbband { u32 cb; u32 mask; u32 style; u32 fore; u32 back;
                      const u16* text; u32 cch; i32 image; void* child;
                      u32 cxmin; u32 cymin; u32 cx; void* hbm; u32 id;
                      u32 cychild; u32 cymax; u32 cyint; u32 cxideal;
                      i64 lparam; u32 cxheader; i32 chev[4]; u32 chevst; };
      void* rb = create_w(0, u16str("ReBarWindow32", buf), nullptr, kChild,
                          0, 0, 400, 60, parent, (void*)(uintptr_t)133,
                          nullptr, nullptr);
      CHECK(rb != nullptr, "ReBarWindow32 creates");
      rbband band = {};
      band.cb = sizeof(band);
      band.mask = 0x1 | 0x4 | 0x20 | 0x40 | 0x100 | 0x200 | 0x400 | 0x800;
      band.cymin = 24; band.cxheader = 40;
      g_notify_n = 0;
      band.text = u16str("File", buf); band.cx = 120; band.id = 501;
      band.lparam = 51;
      const i64 rb0 = send_w(rb, 0x040A, -1, (i64)(uintptr_t)&band);
      band.text = u16str("Edit", buf2); band.cx = 100; band.id = 502;
      band.style = 0x1;  // RBBS_BREAK
      send_w(rb, 0x040A, -1, (i64)(uintptr_t)&band);
      band.text = u16str("View", buf); band.cx = 80; band.id = 503;
      band.style = 0;
      send_w(rb, 0x040A, -1, (i64)(uintptr_t)&band);
      CHECK(rb0 == 1 && send_w(rb, 0x040C, 0, 0) == 3 &&
            send_w(rb, 0x040D, 0, 0) == 2 &&
            send_w(rb, 0x041B, 0, 0) == 48 &&
            count_notify(-833) >= 1,
            "RB_INSERTBANDW count/rows/bar height + RBN_LAYOUTCHANGED");
      u16 band_text[64] = {};
      rbband bg = {};
      bg.cb = sizeof(bg);
      bg.mask = 0x4 | 0x40 | 0x100 | 0x400;
      bg.text = band_text; bg.cch = 64;
      CHECK(send_w(rb, 0x041C, 0, (i64)(uintptr_t)&bg) == 1 &&
            band_text[0] == 'F' && bg.cx == 120 && bg.id == 501 &&
            bg.lparam == 51 && send_w(rb, 0x0410, 502, 0) == 1,
            "RB_GETBANDINFOW + RB_IDTOINDEX round-trip");
      i32 brc[4] = {};
      CHECK(send_w(rb, 0x0409, 2, (i64)(uintptr_t)brc) == 1 &&
            brc[0] == 0 && brc[1] == 24 && brc[2] == 80 && brc[3] == 48,
            "RB_GETRECT second row after RBBS_BREAK");
      u8 rbhit[16] = {};
      *(i32*)(rbhit + 0) = 60; *(i32*)(rbhit + 4) = 10;
      CHECK(send_w(rb, 0x0408, 0, (i64)(uintptr_t)rbhit) == 0,
            "RB_HITTEST finds band");
      CHECK(send_w(rb, 0x0427, 2, 0) == 1 &&
            send_w(rb, 0x0410, 503, 0) == 0,
            "RB_MOVEBAND reorders");
      CHECK(send_w(rb, 0x0423, 2, 0) == 1 &&  // hide band id 502 (break)
            send_w(rb, 0x040D, 0, 0) == 1 &&
            send_w(rb, 0x041B, 0, 0) == 24,
            "RB_SHOWBAND hide collapses row/height");
      g_notify_n = 0;
      CHECK(send_w(rb, 0x0402, 99, 0) == 0 &&
            send_w(rb, 0x0402, 0, 0) == 1 &&
            count_notify(-838) == 1,
            "RB_DELETEBAND bad index FALSE, real delete + RBN_DELETEDBAND");
      CHECK(send_w(rb, 0x0418, 0, 0) == 0,
            "RB_BEGINDRAG -> FALSE (drag UI parked, not faked)");
      send_w(rb, 0x000F, 0, 0);  // WM_PAINT draws bands
      destroy_w(rb);
    }

    // ---- remainder: SysIPAddress32 ----
    {
      void* ip = make("SysIPAddress32", 134);
      CHECK(ip != nullptr, "SysIPAddress32 creates");
      CHECK(send_w(ip, 0x0469, 0, 0) == 1, "IPM_ISBLANK fresh control");
      const u32 packed = (192u << 24) | (168u << 16) | (1u << 8) | 10u;
      u32 got = 0;
      CHECK(send_w(ip, 0x0465, 0, packed) == 1 &&
            send_w(ip, 0x0466, 0, (i64)(uintptr_t)&got) == 4 &&
            got == packed && send_w(ip, 0x0469, 0, 0) == 0,
            "IPM_SETADDRESS/GETADDRESS round-trip");
      send_w(ip, 0x0464, 0, 0);  // IPM_CLEARADDRESS
      CHECK(send_w(ip, 0x0469, 0, 0) == 1, "IPM_CLEARADDRESS blanks");
      CHECK(send_w(ip, 0x0467, 0, 10 | (20 << 8)) == 1 &&
            send_w(ip, 0x0467, 9, 0 | (20 << 8)) == 0 &&
            send_w(ip, 0x0467, 1, 30 | (20 << 8)) == 0,
            "IPM_SETRANGE validates field and lo<=hi");
      g_notify_n = 0;
      send_w(ip, 0x0468, 0, 0);              // IPM_SETFOCUS field 0
      send_w(ip, 0x0102, '2', 0);            // WM_CHAR
      send_w(ip, 0x0102, '5', 0);            // 25 > range hi 20: rejected
      send_w(ip, 0x0102, '.', 0);            // advance -> IPN_FIELDCHANGED
      send_w(ip, 0x0102, '1', 0);
      send_w(ip, 0x0102, '0', 0);
      send_w(ip, 0x0102, '0', 0);            // 3 digits: auto-advance
      got = 0;
      send_w(ip, 0x0466, 0, (i64)(uintptr_t)&got);
      CHECK(got == ((2u << 24) | (100u << 16)) &&
            count_notify(-860) >= 2,
            "WM_CHAR field editing, range reject, IPN_FIELDCHANGED");
      CHECK(send_w(ip, 0x000C, 0,
                   (i64)(uintptr_t)u16str("10.0.0.7", buf)) == 1,
            "WM_SETTEXT dotted quad");
      u16 ip_text[64] = {};
      send_w(ip, 0x000D, 64, (i64)(uintptr_t)ip_text);
      CHECK(ip_text[0] == '1' && ip_text[1] == '0' && ip_text[7] == '7',
            "WM_GETTEXT dotted quad round-trip");
      CHECK(send_w(ip, 0x000C, 0,
                   (i64)(uintptr_t)u16str("999.1.1.1", buf)) == 0,
            "WM_SETTEXT invalid quad -> 0, fields unchanged");
      send_w(ip, 0x000F, 0, 0);  // WM_PAINT draws fields
      destroy_w(ip);
    }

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
