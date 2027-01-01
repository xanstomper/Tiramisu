// tiramisu/tests/test_shell.cpp
// The shell32 bridge: a guest runs the folder-lookup boot path
// (SHGetFolderPath W/A, SHGetKnownFolderPath, IMalloc, ShellExecute)
// through the IAT; the VFS verifies the created directory works.
#include "../src/trt/trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_shell(void);
void trt_vfs_mount(const char* drive_prefix, const char* host_path);
}

// ---- bridge entry points (STAGE 6b) ----
// The bridges are TRT_STDCALL = ms_abi (Win64) on the Linux test host — the
// same ABI the guest uses — so the guest IAT binds the bridge addresses
// DIRECTLY (exactly like the console). The old Win64->SysV asm trampolines
// are gone.
extern "C" {
void* TRT_STDCALL trt_CreateFileW(const u16*, u32, u32, void*, u32, u32, void*);
int TRT_STDCALL trt_WriteFile(void*, const void*, u32, u32*, void*);
int TRT_STDCALL trt_CloseHandle(void*);
}

namespace {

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
void linux_log(const char* line) { printf("  [trt] %s\n", line); }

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
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_shell <guest.exe>\n");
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
  trt_bridge_register_shell();

  // mount C: into a scratch dir so FLAG_CREATE lands somewhere real
  char drive[64];
  snprintf(drive, sizeof(drive), "/tmp/opencode/shell-test-%d", getpid());
  trt_vfs_mount("c:", drive);

  // the guest binds the bridge addresses DIRECTLY (ms_abi = guest ABI,
  // exactly like the console IAT)
  {
    static const trt_named_fn k_k32_extra[] = {
        {"CreateFileW", (void*)&trt_CreateFileW},
        {"WriteFile", (void*)&trt_WriteFile},
        {"CloseHandle", (void*)&trt_CloseHandle},
    };
    trt_module_register("kernel32.dll", TRT_ROUTE_BUILTIN, k_k32_extra,
                        (int)(sizeof(k_k32_extra) / sizeof(k_k32_extra[0])));
  }

  printf("tiramisu shell32 bridge test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (shell32 bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x1fffd)\n", (unsigned long long)ret);

  // dump the whole guest .data (0x50 bytes at RVA 0x3000) as u32s

  CHECK(ret & 0x001u, "SHGetFolderPathW(MYDOCUMENTS) -> Documents path");
  CHECK(ret & 0x004u, "SHGetFolderPathW(LOCAL_APPDATA) -> AppData/Local");
  CHECK(ret & 0x008u, "SHGetFolderPathA matches the W form");
  CHECK(ret & 0x010u, "SHGetKnownFolderPath(SavedGames) -> Saved Games");
  CHECK(ret & 0x020u, "unknown csidl -> E_FAIL (fail-visible)");
  CHECK(ret & 0x040u, "SHGetMalloc -> Alloc/Free round-trip");
  CHECK(ret & 0x080u, "ShellExecuteExW -> FALSE (no shell, named)");
  CHECK(ret & 0x100u, "FLAG_CREATE: save.cfg written into the created dir");
  CHECK(ret & 0x200u, "SHGetFolderPathW(PROGRAM_FILES) -> C:\\Program Files");
  CHECK(ret & 0x400u, "SHGetSpecialFolderPathW(APPDATA) -> AppData\\Roaming");
  CHECK(ret & 0x800u, "SHGetFileInfoW(save.cfg) display name -> save.cfg");
  CHECK(ret & 0x1000u, "SHGetSpecialFolderLocation -> non-null PIDL");
  CHECK(ret & 0x2000u, "SHGetPathFromIDListW round-trips the PIDL");
  CHECK(ret & 0x4000u, "SHCreateDirectoryExW nested dir + file inside it");
  CHECK(ret & 0x8000u, "SHGetDiskFreeSpaceExW -> non-zero free space");
  CHECK(ret & 0x10000u, "SHGetSettings ran (SHELLFLAGSTATE read path)");

  // host-side observation: the directory tree really exists
  char docs[128], save[160];
  snprintf(docs, sizeof(docs), "%s/users/player/Documents", drive);
  snprintf(save, sizeof(save), "%s/users/player/Documents/save.cfg", drive);
  struct stat st;
  CHECK(stat(docs, &st) == 0, "host: Documents dir exists on the VFS mount");
  CHECK(stat(save, &st) == 0 && st.st_size == 4,
        "host: save.cfg exists with 4 bytes");
  char nested[192];
  snprintf(nested, sizeof(nested), "%s/users/player/Documents/nested/deep",
           drive);
  CHECK(stat(nested, &st) == 0, "host: nested/deep dir exists on the VFS mount");

  // icon extraction: SDL2 imports ExtractIconExW at LOAD time, so the
  // export must exist AND answer honestly (zero icons, out-params cleared).
  {
    typedef u32 (TRT_GUEST_ABI * fn_extractex)(const u16*, int, void**, void**, u32);
    typedef void* (TRT_GUEST_ABI * fn_extractone)(void*, const u16*, u32);
    const fn_extractex ex = (fn_extractex)trt_resolve_module(
        nullptr, "shell32.dll", "ExtractIconExW", 0);
    const fn_extractone one = (fn_extractone)trt_resolve_module(
        nullptr, "shell32.dll", "ExtractIconW", 0);
    CHECK(ex != nullptr && one != nullptr,
          "shell32!ExtractIconExW/ExtractIconW resolve (SDL2 load path)");
    if (ex && one) {
      void* large = (void*)(uintptr_t)1;
      void* small = (void*)(uintptr_t)1;
      const u16 fake[] = {'C', ':', '\\', 'x', '.', 'e', 'x', 'e', 0};
      CHECK(ex(fake, 0, &large, &small, 1) == 0 && !large && !small,
            "ExtractIconExW -> 0 icons, both out-params cleared");
      CHECK(one(nullptr, fake, 0) == nullptr,
            "ExtractIconW -> NULL (no icon extraction on console)");
      CHECK(ex(nullptr, 0, nullptr, nullptr, 0) == 0,
            "ExtractIconExW(NULL file, no out-params) -> 0, no crash");
    }
  }

  // new shell32 exports resolve and answer honestly from the host side
  {
    typedef u32 (TRT_GUEST_ABI * fn_dragq)(void*, u32, u16*, u32);
    typedef void (TRT_GUEST_ABI * fn_settings)(u32*, u32);
    const fn_dragq dq = (fn_dragq)trt_resolve_module(
        nullptr, "shell32.dll", "DragQueryFileW", 0);
    const fn_settings ss = (fn_settings)trt_resolve_module(
        nullptr, "shell32.dll", "SHGetSettings", 0);
    CHECK(dq != nullptr, "shell32!DragQueryFileW resolves");
    CHECK(ss != nullptr, "shell32!SHGetSettings resolves");
    if (dq) {
      CHECK(dq(nullptr, 0xFFFFFFFFu, nullptr, 0) == 0,
            "DragQueryFileW(NULL hdrop, count) -> 0, no crash");
    }
    if (ss) {
      u32 flags = 0;
      ss(&flags, 0x1u);
      CHECK(true, "SHGetSettings(&flags, SSF_SHOWALLOBJECTS) runs, no crash");
    }
  }


  // Lane 6: Wine POSIX-to-MSIX shell32 export completion tests (31 exports)
  {
    const char* k_new_shell[] = {
        "ILGetSize", "ILGetNext", "ILFindLastID", "ILRemoveLastID", "ILClone",
        "ILCloneFirst", "ILCombine", "ILIsEqual", "ILIsParent", "ILFindChild",
        "ILCreateFromPathW", "ILCreateFromPathA", "SHILCreateFromPath",
        "SHGetKnownFolderIDList", "SHGetFolderPathAndSubDirW", "SHGetFolderPathAndSubDirA",
        "SHGetPathFromIDListEx", "SHCreateDirectory", "SHGetDiskFreeSpaceExA",
        "SHGetDiskFreeSpaceA", "SHAlloc", "SHFree", "SHFreeNameMappings",
        "IsUserAnAdmin", "SHRestricted", "DoEnvironmentSubstW", "DoEnvironmentSubstA",
        "FindExecutableW", "FindExecutableA", "SHQueryRecycleBinW", "SHQueryRecycleBinA",
    };
    int all_resolved = 1;
    for (size_t i = 0; i < sizeof(k_new_shell) / sizeof(k_new_shell[0]); ++i) {
      if (!trt_resolve_module(nullptr, "shell32.dll", k_new_shell[i], 0)) {
        printf("  FAIL resolve shell32!%s\n", k_new_shell[i]);
        all_resolved = 0;
      }
    }
    CHECK(all_resolved == 1, "all 31 new shell32 exports resolve");

    // PIDL round-trip & hierarchy ops
    typedef void* (TRT_GUEST_ABI * fn_il_create_a)(const char*);
    typedef void* (TRT_GUEST_ABI * fn_il_clone)(const void*);
    typedef void* (TRT_GUEST_ABI * fn_il_combine)(const void*, const void*);
    typedef u32 (TRT_GUEST_ABI * fn_il_size)(const void*);
    typedef int (TRT_GUEST_ABI * fn_il_eq)(const void*, const void*);
    typedef int (TRT_GUEST_ABI * fn_il_parent)(const void*, const void*, int);
    typedef void* (TRT_GUEST_ABI * fn_il_child)(const void*, const void*);
    typedef int (TRT_GUEST_ABI * fn_il_rmlast)(void*);
    typedef void (TRT_GUEST_ABI * fn_il_free)(void*);
    typedef int (TRT_GUEST_ABI * fn_path_ex)(const void*, u16*, u32, u32);
    auto il_create = (fn_il_create_a)trt_resolve_module(nullptr, "shell32.dll", "ILCreateFromPathA", 0);
    auto il_clone = (fn_il_clone)trt_resolve_module(nullptr, "shell32.dll", "ILClone", 0);
    auto il_combine = (fn_il_combine)trt_resolve_module(nullptr, "shell32.dll", "ILCombine", 0);
    auto il_size = (fn_il_size)trt_resolve_module(nullptr, "shell32.dll", "ILGetSize", 0);
    auto il_eq = (fn_il_eq)trt_resolve_module(nullptr, "shell32.dll", "ILIsEqual", 0);
    auto il_parent = (fn_il_parent)trt_resolve_module(nullptr, "shell32.dll", "ILIsParent", 0);
    auto il_child = (fn_il_child)trt_resolve_module(nullptr, "shell32.dll", "ILFindChild", 0);
    auto il_rmlast = (fn_il_rmlast)trt_resolve_module(nullptr, "shell32.dll", "ILRemoveLastID", 0);
    auto il_free = (fn_il_free)trt_resolve_module(nullptr, "shell32.dll", "ILFree", 0);
    auto path_ex = (fn_path_ex)trt_resolve_module(nullptr, "shell32.dll", "SHGetPathFromIDListEx", 0);

    void* p1 = il_create("C:\\users\\player");
    void* p2 = il_create("Documents");
    void* c1 = il_clone(p1);
    void* comb = il_combine(p1, p2);
    CHECK(p1 && p2 && c1 && comb, "ILCreateFromPathA/ILClone/ILCombine succeed");
    CHECK(il_eq(p1, c1) == 1 && il_eq(p1, p2) == 0, "ILIsEqual compares PIDLs");
    CHECK(il_size(comb) == il_size(p1) + il_size(p2) - 2, "ILGetSize matches combined length");
    CHECK(il_parent(p1, comb, 1) == 1 && il_child(p1, comb) != nullptr, "ILIsParent/ILFindChild match prefix");
    CHECK(il_rmlast(comb) == 1 && il_eq(p1, comb) == 1, "ILRemoveLastID restores parent");
    u16 wpath[260] = {};
    CHECK(path_ex(p1, wpath, 260, 0) == 1 && wpath[0] == 'C' && wpath[1] == ':', "SHGetPathFromIDListEx decodes PIDL");
    il_free(p1); il_free(p2); il_free(c1); il_free(comb);

    // SHGetKnownFolderIDList + SHGetFolderPathAndSubDirA
    typedef int (TRT_GUEST_ABI * fn_kf_idlist)(const u8*, u32, void*, void**);
    typedef int (TRT_GUEST_ABI * fn_subdir_a)(void*, u32, void*, u32, const char*, char*);
    auto kf_idlist = (fn_kf_idlist)trt_resolve_module(nullptr, "shell32.dll", "SHGetKnownFolderIDList", 0);
    auto subdir_a = (fn_subdir_a)trt_resolve_module(nullptr, "shell32.dll", "SHGetFolderPathAndSubDirA", 0);
    const u8 k_docs_guid[16] = {0xD0, 0x9A, 0xD3, 0xFD, 0x8F, 0x23, 0xAF, 0x46,
                                0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7};
    void* kpidl = nullptr;
    CHECK(kf_idlist(k_docs_guid, 0, nullptr, &kpidl) == 0 && kpidl != nullptr, "SHGetKnownFolderIDList(Documents) -> S_OK");
    if (kpidl) il_free(kpidl);
    char sbuf[260] = {};
    CHECK(subdir_a(nullptr, 0x8005u /* CSIDL_PERSONAL|CREATE */, nullptr, 0, "MyGame\\Saves", sbuf) == 0 &&
              strstr(sbuf, "Documents\\MyGame\\Saves") != nullptr,
          "SHGetFolderPathAndSubDirA appends subdir and creates folder");

    // DoEnvironmentSubstA / IsUserAnAdmin / SHRestricted / SHQueryRecycleBinA / SHAlloc
    typedef u32 (TRT_GUEST_ABI * fn_env_a)(char*, u32);
    typedef int (TRT_GUEST_ABI * fn_admin)(void);
    typedef u32 (TRT_GUEST_ABI * fn_restr)(u32);
    typedef void* (TRT_GUEST_ABI * fn_shalloc)(u64);
    typedef void (TRT_GUEST_ABI * fn_shfree)(void*);
    struct rb_info { u32 cbSize; i64 i64Size; i64 i64NumItems; };
    typedef int (TRT_GUEST_ABI * fn_qrb_a)(const char*, rb_info*);
    auto env_a = (fn_env_a)trt_resolve_module(nullptr, "shell32.dll", "DoEnvironmentSubstA", 0);
    auto is_admin = (fn_admin)trt_resolve_module(nullptr, "shell32.dll", "IsUserAnAdmin", 0);
    auto restr = (fn_restr)trt_resolve_module(nullptr, "shell32.dll", "SHRestricted", 0);
    auto shalloc = (fn_shalloc)trt_resolve_module(nullptr, "shell32.dll", "SHAlloc", 0);
    auto shfree = (fn_shfree)trt_resolve_module(nullptr, "shell32.dll", "SHFree", 0);
    auto qrb_a = (fn_qrb_a)trt_resolve_module(nullptr, "shell32.dll", "SHQueryRecycleBinA", 0);
    char ebuf[260];
    snprintf(ebuf, sizeof(ebuf), "%%LOCALAPPDATA%%\\TestGame");
    u32 er = env_a(ebuf, sizeof(ebuf));
    CHECK((er >> 16) == 1 && strcmp(ebuf, "C:\\users\\player\\AppData\\Local\\TestGame") == 0,
          "DoEnvironmentSubstA expands %LOCALAPPDATA% to MSIX C: path");
    // Stardew Valley 1.6 stores saves at %APPDATA%\StardewValley\Saves; the
    // roaming APPDATA folder is the one the guest sees under LocalState\drive_c.
    snprintf(ebuf, sizeof(ebuf), "%%APPDATA%%\\StardewValley\\Saves");
    er = env_a(ebuf, sizeof(ebuf));
    CHECK((er >> 16) == 1 &&
              strcmp(ebuf,
                     "C:\\users\\player\\AppData\\Roaming\\StardewValley\\Saves") == 0,
          "DoEnvironmentSubstA expands Stardew Valley's %APPDATA% save path");
    CHECK(is_admin() == 0 && restr(1) == 0, "IsUserAnAdmin=0 and SHRestricted=0 in MSIX");
    void* m = shalloc(64);
    CHECK(m != nullptr, "SHAlloc/SHFree work");
    shfree(m);
    rb_info rbi = {sizeof(rb_info), -1, -1};
    CHECK(qrb_a("C:\\", &rbi) == 0 && rbi.i64Size == 0 && rbi.i64NumItems == 0,
          "SHQueryRecycleBinA returns S_OK with empty bin");
  }

  // ---- R9 slice 1: SHFileOperation real + folder-path correctness ----
  {
    typedef int (TRT_GUEST_ABI * fn_fileop)(void*);
    typedef int (TRT_GUEST_ABI * fn_folder_w)(void*, u32, void*, u32, u16*);
    typedef int (TRT_GUEST_ABI * fn_known)(const u8*, u32, void*, u16**);
    typedef void (TRT_GUEST_ABI * fn_free_map)(void*);
    typedef int (TRT_GUEST_ABI * fn_folder_loc)(void*, int, void*, u32, void**);
    typedef int (TRT_GUEST_ABI * fn_path_from_idlist)(const void*, u16*);
    auto fileop_w = (fn_fileop)trt_resolve_module(nullptr, "shell32.dll",
                                                  "SHFileOperationW", 0);
    auto fileop_a = (fn_fileop)trt_resolve_module(nullptr, "shell32.dll",
                                                  "SHFileOperationA", 0);
    auto folder_w = (fn_folder_w)trt_resolve_module(nullptr, "shell32.dll",
                                                    "SHGetFolderPathW", 0);
    auto known = (fn_known)trt_resolve_module(nullptr, "shell32.dll",
                                              "SHGetKnownFolderPath", 0);
    auto free_map = (fn_free_map)trt_resolve_module(nullptr, "shell32.dll",
                                                    "SHFreeNameMappings", 0);
    auto folder_loc = (fn_folder_loc)trt_resolve_module(
        nullptr, "shell32.dll", "SHGetFolderLocation", 0);
    auto path_from_idlist = (fn_path_from_idlist)trt_resolve_module(
        nullptr, "shell32.dll", "SHGetPathFromIDListW", 0);
    CHECK(fileop_w && fileop_a && folder_w && known && free_map &&
              folder_loc && path_from_idlist,
          "R9: SHFileOperationA/W + folder APIs resolve");

    // host-side helpers over the VFS scratch mount
    auto host_mkdir_p = [](const std::string& p) {
      std::string cur = p;
      for (size_t i = 1; i < cur.size(); ++i) {
        if (cur[i] == '/') { cur[i] = 0; mkdir(cur.c_str(), 0755); cur[i] = '/'; }
      }
      mkdir(cur.c_str(), 0755);
    };
    auto host_write = [&](const std::string& p, const char* content) {
      host_mkdir_p(p.substr(0, p.find_last_of('/')));
      FILE* f = fopen(p.c_str(), "wb");
      if (f) { fwrite(content, 1, strlen(content), f); fclose(f); }
    };
    auto host_read = [](const std::string& p) {
      std::string out;
      FILE* f = fopen(p.c_str(), "rb");
      if (!f) return out;
      char buf[256];
      size_t n;
      while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
      fclose(f);
      return out;
    };
    auto host_exists = [](const std::string& p) {
      struct stat st;
      return stat(p.c_str(), &st) == 0;
    };
    auto w2a = [](const u16* w) {
      std::string out;
      if (w) for (; *w; ++w) out.push_back((char)*w);
      return out;
    };
    const std::string fo = std::string(drive) + "/fo";
    host_write(fo + "/src/a.txt", "alpha");
    host_write(fo + "/src/sub/b.txt", "beta");
    host_write(fo + "/m1.txt", "m1");
    host_write(fo + "/m2.txt", "m2");
    host_write(fo + "/wild/x.txt", "x");
    host_write(fo + "/wild/y.txt", "y");
    host_write(fo + "/wild/z.dat", "z");
    host_write(fo + "/mv.txt", "mv");
    host_write(fo + "/del.txt", "del");
    host_write(fo + "/deltree/inner.txt", "inner");
    host_write(fo + "/ren.txt", "ren");
    host_write(fo + "/col/file.txt", "orig");
    host_write(fo + "/colsrc/file.txt", "newcontent");
    host_write(fo + "/undo.txt", "undo");
    host_write(fo + "/fo2/top.txt", "top");
    host_write(fo + "/fo2/subdir/nested.txt", "nested");
    host_write(fo + "/nr/file.txt", "nr");
    host_write(fo + "/nr/sub/x.txt", "x");
    host_write(fo + "/mvdir/inner.txt", "mvdir");
    host_mkdir_p(fo + "/out1");

    struct fileop_struct {
      void* hwnd; u32 wfunc; u32 pad0;
      const void* from; const void* to;
      u16 flags; u16 pad1; i32 aborted;
      void* mappings; const void* title;
    };
    static_assert(sizeof(fileop_struct) == 56, "SHFILEOPSTRUCT PE64 layout");
    auto wlist = [](std::initializer_list<const char*> items) {
      std::vector<u16> out;
      for (const char* s : items) {
        for (; *s; ++s) out.push_back((u16)(u8)*s);
        out.push_back(0);
      }
      out.push_back(0);
      return out;
    };
    // FO_MOVE=1 FO_COPY=2 FO_DELETE=3 FO_RENAME=4; FOF_NOCONFIRMATION=0x10
    auto run_w = [&](u32 wfunc, std::initializer_list<const char*> from,
                     std::initializer_list<const char*> to, u16 flags,
                     i32* aborted_out, void** mappings_out) {
      std::vector<u16> wf = wlist(from);
      std::vector<u16> wt = wlist(to);
      fileop_struct op{};
      op.wfunc = wfunc;
      op.from = wf.data();
      op.to = to.size() ? (const void*)wt.data() : nullptr;
      op.flags = flags;
      op.aborted = -1;
      const int rc = fileop_w(&op);
      if (aborted_out) *aborted_out = op.aborted;
      if (mappings_out) *mappings_out = op.mappings;
      return rc;
    };
    i32 aborted = -1;
    void* mappings = nullptr;

    // FO_COPY single file into an existing directory
    CHECK(run_w(2, {"C:\\fo\\src\\a.txt"}, {"C:\\fo\\out1"}, 0x10,
                &aborted, nullptr) == 0 && aborted == 0 &&
              host_read(fo + "/out1/a.txt") == "alpha",
          "R9: FO_COPY file into existing dir");
    // FO_COPY directory tree to a nonexistent destination (rename shape)
    CHECK(run_w(2, {"C:\\fo\\src"}, {"C:\\fo\\out2"}, 0x10, &aborted,
                nullptr) == 0 &&
              host_read(fo + "/out2/a.txt") == "alpha" &&
              host_read(fo + "/out2/sub/b.txt") == "beta",
          "R9: FO_COPY dir tree recursively");
    // multi-source double-NUL list to a new directory (trailing slash)
    CHECK(run_w(2, {"C:\\fo\\m1.txt", "C:\\fo\\m2.txt"}, {"C:\\fo\\out3\\"},
                0x10, &aborted, nullptr) == 0 &&
              host_exists(fo + "/out3/m1.txt") &&
              host_exists(fo + "/out3/m2.txt"),
          "R9: FO_COPY multi-source double-NUL list");
    // wildcard expansion
    CHECK(run_w(2, {"C:\\fo\\wild\\*.txt"}, {"C:\\fo\\out4\\"}, 0x10,
                &aborted, nullptr) == 0 &&
              host_exists(fo + "/out4/x.txt") &&
              host_exists(fo + "/out4/y.txt") &&
              !host_exists(fo + "/out4/z.dat"),
          "R9: FO_COPY wildcard *.txt expands, .dat excluded");
    // FOF_MULTIDESTFILES pairing
    CHECK(run_w(2, {"C:\\fo\\m1.txt", "C:\\fo\\m2.txt"},
                {"C:\\fo\\md1.txt", "C:\\fo\\md2.txt"}, 0x11, &aborted,
                nullptr) == 0 &&
              host_read(fo + "/md1.txt") == "m1" &&
              host_read(fo + "/md2.txt") == "m2",
          "R9: FO_COPY FOF_MULTIDESTFILES pairs 1:1");
    CHECK(run_w(2, {"C:\\fo\\m1.txt", "C:\\fo\\m2.txt"}, {"C:\\fo\\mdx.txt"},
                0x11, &aborted, nullptr) == 0x7A && aborted == 1,
          "R9: MULTIDESTFILES count mismatch -> DE_MANYDEST + aborted");
    // FO_MOVE rename, then move into a directory
    CHECK(run_w(1, {"C:\\fo\\mv.txt"}, {"C:\\fo\\moved.txt"}, 0x10,
                &aborted, nullptr) == 0 &&
              !host_exists(fo + "/mv.txt") &&
              host_read(fo + "/moved.txt") == "mv",
          "R9: FO_MOVE rename");
    CHECK(run_w(1, {"C:\\fo\\moved.txt"}, {"C:\\fo\\out1"}, 0x10, &aborted,
                nullptr) == 0 &&
              host_exists(fo + "/out1/moved.txt"),
          "R9: FO_MOVE into existing dir");
    // FO_MOVE directory tree
    CHECK(run_w(1, {"C:\\fo\\mvdir"}, {"C:\\fo\\mvdir2"}, 0x10, &aborted,
                nullptr) == 0 &&
              !host_exists(fo + "/mvdir") &&
              host_read(fo + "/mvdir2/inner.txt") == "mvdir",
          "R9: FO_MOVE dir tree");
    // FO_DELETE file + tree
    CHECK(run_w(3, {"C:\\fo\\del.txt"}, {}, 0x10, &aborted, nullptr) == 0 &&
              !host_exists(fo + "/del.txt"),
          "R9: FO_DELETE file");
    CHECK(run_w(3, {"C:\\fo\\deltree"}, {}, 0x10, &aborted, nullptr) == 0 &&
              !host_exists(fo + "/deltree"),
          "R9: FO_DELETE dir tree");
    // FO_RENAME with a bare new name
    CHECK(run_w(4, {"C:\\fo\\ren.txt"}, {"renamed.txt"}, 0x10, &aborted,
                nullptr) == 0 &&
              host_read(fo + "/renamed.txt") == "ren",
          "R9: FO_RENAME bare name");
    CHECK(run_w(4, {"C:\\fo\\renamed.txt"}, {"m1.txt"}, 0x10, &aborted,
                nullptr) == 183 && aborted == 1 &&
              host_exists(fo + "/renamed.txt"),
          "R9: FO_RENAME onto existing -> ERROR_ALREADY_EXISTS, untouched");
    // FOF_RENAMEONCOLLISION + FOF_WANTMAPPINGHANDLE
    mappings = nullptr;
    CHECK(run_w(2, {"C:\\fo\\colsrc\\file.txt"}, {"C:\\fo\\col\\"},
                0x10 | 0x08 | 0x20, &aborted, &mappings) == 0 &&
              host_read(fo + "/col/file.txt") == "orig" &&
              host_read(fo + "/col/Copy of file.txt") == "newcontent",
          "R9: RENAMEONCOLLISION -> 'Copy of file.txt', original kept");
    {
      struct mapping_entry { void* oldp; void* newp; i32 cch_old; i32 cch_new; };
      auto* entries = (mapping_entry*)mappings;
      CHECK(entries && entries[0].oldp && entries[0].newp &&
                w2a((const u16*)entries[0].oldp) == "C:\\fo\\col\\file.txt" &&
                w2a((const u16*)entries[0].newp) ==
                    "C:\\fo\\col\\Copy of file.txt" &&
                entries[1].oldp == nullptr,
            "R9: WANTMAPPINGHANDLE reports old->new, NULL-terminated");
      free_map(mappings);
      free_map(nullptr);  // must be a safe no-op
    }
    // same-file copy: DE_SAMEFILE without, collision copy with the flag
    CHECK(run_w(2, {"C:\\fo\\m1.txt"}, {"C:\\fo\\m1.txt"}, 0x10, &aborted,
                nullptr) == 0x71 && aborted == 1,
          "R9: copy onto itself -> DE_SAMEFILE");
    CHECK(run_w(2, {"C:\\fo\\m1.txt"}, {"C:\\fo\\m1.txt"}, 0x10 | 0x08,
                &aborted, nullptr) == 0 &&
              host_read(fo + "/Copy of m1.txt") == "m1",
          "R9: copy onto itself + RENAMEONCOLLISION -> 'Copy of m1.txt'");
    // partial failure: valid items still processed, aborted set
    CHECK(run_w(2, {"C:\\fo\\m1.txt", "C:\\fo\\missing.txt"},
                {"C:\\fo\\out5\\"}, 0x10, &aborted, nullptr) != 0 &&
              aborted == 1 && host_exists(fo + "/out5/m1.txt"),
          "R9: partial failure -> nonzero + aborted, valid item copied");
    // FOF_ALLOWUNDO: refused without NOCONFIRMATION, permanent with it
    CHECK(run_w(3, {"C:\\fo\\undo.txt"}, {}, 0x40, &aborted, nullptr) ==
                  0x75 &&
              aborted == 1 && host_exists(fo + "/undo.txt"),
          "R9: ALLOWUNDO w/o NOCONFIRMATION -> DE_OPCANCELLED, untouched");
    CHECK(run_w(3, {"C:\\fo\\undo.txt"}, {}, 0x40 | 0x10, &aborted,
                nullptr) == 0 &&
              !host_exists(fo + "/undo.txt"),
          "R9: ALLOWUNDO + NOCONFIRMATION -> permanent delete");
    // VFS escape / unmounted drive / UNC refused named
    CHECK(run_w(3, {"Q:\\evil.txt"}, {}, 0x10, &aborted, nullptr) != 0 &&
              aborted == 1,
          "R9: delete on unmounted drive refused");
    CHECK(run_w(3, {"\\\\server\\share\\evil.txt"}, {}, 0x10, &aborted,
                nullptr) != 0 &&
              aborted == 1,
          "R9: delete via UNC path refused");
    CHECK(run_w(2, {"C:\\fo\\m1.txt"}, {"Q:\\x.txt"}, 0x10, &aborted,
                nullptr) != 0 &&
              aborted == 1,
          "R9: copy to unmounted drive refused");
    CHECK(run_w(3, {"C:\\"}, {}, 0x10, &aborted, nullptr) == 0x74 &&
              aborted == 1,
          "R9: delete drive root -> DE_ROOTDIR");
    CHECK(run_w(3, {"C:\\users\\.."}, {}, 0x10, &aborted, nullptr) ==
                  0x74 &&
              aborted == 1 && host_exists(fo + "/m1.txt"),
          "R9: delete root via .. -> DE_ROOTDIR, tree untouched");
    // FOF_FILESONLY wildcard: directories skipped
    CHECK(run_w(2, {"C:\\fo\\fo2\\*.*"}, {"C:\\fo\\out7\\"}, 0x10 | 0x80,
                &aborted, nullptr) == 0 &&
              host_exists(fo + "/out7/top.txt") &&
              !host_exists(fo + "/out7/subdir"),
          "R9: FOF_FILESONLY wildcard skips directories");
    // FOF_NORECURSION delete: top files go, subdirectories stay
    CHECK(run_w(3, {"C:\\fo\\nr"}, {}, 0x10 | 0x1000, &aborted, nullptr) !=
                  0 &&
              aborted == 1 && !host_exists(fo + "/nr/file.txt") &&
              host_exists(fo + "/nr/sub/x.txt"),
          "R9: FOF_NORECURSION delete leaves subdirectories, aborted");
    // error shapes
    CHECK(fileop_w(nullptr) != 0, "R9: SHFileOperationW(NULL) -> error");
    CHECK(run_w(99, {"C:\\fo\\m1.txt"}, {"C:\\fo\\x.txt"}, 0x10, &aborted,
                nullptr) != 0 &&
              aborted == 1,
          "R9: unknown wFunc -> error + aborted");
    {
      fileop_struct op{};
      op.wfunc = 2;
      op.from = nullptr;
      op.flags = 0x10;
      CHECK(fileop_w(&op) != 0 && op.aborted == 1,
            "R9: NULL pFrom -> error + aborted");
    }
    // A twin smoke test
    {
      const char from_a[] = "C:\\fo\\m2.txt\0";
      const char to_a[] = "C:\\fo\\out6\\\0";
      fileop_struct op{};
      op.wfunc = 2;
      op.from = from_a;
      op.to = to_a;
      op.flags = 0x10;
      CHECK(fileop_a(&op) == 0 && op.aborted == 0 &&
                host_read(fo + "/out6/m2.txt") == "m2",
            "R9: SHFileOperationA copy smoke");
    }

    // ---- folder-path correctness ----
    // ensure_dir policy: default-path query creates nothing, CREATE
    // creates, profile-class current query materializes.
    {
      u16 path[260];
      const std::string cookies_host =
          std::string(drive) +
          "/users/player/AppData/Local/Microsoft/Windows/INetCookies";
      CHECK(folder_w(nullptr, 0x0021, nullptr, 1, path) == 0 &&
                w2a(path) ==
                    "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCookies" &&
                !host_exists(cookies_host),
            "R9: CSIDL_COOKIES default query -> INetCookies, not created");
      CHECK(folder_w(nullptr, 0x8021, nullptr, 1, path) == 0 &&
                host_exists(cookies_host),
            "R9: CSIDL_COOKIES|FLAG_CREATE -> directory created");
      const std::string favorites_host =
          std::string(drive) + "/users/player/Favorites";
      CHECK(folder_w(nullptr, 0x0006, nullptr, 0, path) == 0 &&
                host_exists(favorites_host),
            "R9: CSIDL_FAVORITES current query materializes profile dir");
    }
    // CSIDL table (SHGFP_TYPE_DEFAULT: path only, no creation)
    {
      const std::pair<u32, const char*> cases[] = {
          {0x0000, "C:\\users\\player\\Desktop"},
          {0x0005, "C:\\users\\player\\Documents"},
          {0x0006, "C:\\users\\player\\Favorites"},
          {0x000C, "C:\\users\\player\\Documents"},
          {0x0010, "C:\\users\\player\\Desktop"},
          {0x0016, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu"},
          {0x0017, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs"},
          {0x0018, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
          {0x0019, "C:\\Users\\Public\\Desktop"},
          {0x001A, "C:\\users\\player\\AppData\\Roaming"},
          {0x001C, "C:\\users\\player\\AppData\\Local"},
          {0x001D, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
          {0x001E, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
          {0x001F, "C:\\Users\\Public\\Favorites"},
          {0x0020, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCache"},
          {0x0021, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCookies"},
          {0x0022, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\History"},
          {0x0023, "C:\\ProgramData"},
          {0x0026, "C:\\Program Files"},
          {0x0028, "C:\\users\\player"},
          {0x0029, "C:\\Windows\\SysWOW64"},
          {0x002B, "C:\\Program Files\\Common Files"},
          {0x002C, "C:\\Program Files (x86)\\Common Files"},
          {0x002D, "C:\\ProgramData\\Microsoft\\Windows\\Templates"},
          {0x002E, "C:\\Users\\Public\\Documents"},
          {0x002F, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"},
          {0x0030, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"},
          {0x0035, "C:\\Users\\Public\\Music"},
          {0x0036, "C:\\Users\\Public\\Pictures"},
          {0x0037, "C:\\Users\\Public\\Videos"},
      };
      int bad = 0;
      for (const auto& cs : cases) {
        u16 path[260];
        if (folder_w(nullptr, cs.first, nullptr, 1, path) != 0 ||
            w2a(path) != cs.second) {
          printf("  FAIL csidl 0x%02x -> %s (want %s)\n", cs.first,
                 w2a(path).c_str(), cs.second);
          ++bad;
        }
      }
      CHECK(bad == 0, "R9: CSIDL table incl. fixed 0x1D-0x21 + new values");
      // CSIDL_FLAG_* variants hit the same mapping
      u16 path[260];
      CHECK(folder_w(nullptr, 0x4005, nullptr, 1, path) == 0 &&
                w2a(path) == "C:\\users\\player\\Documents",
            "R9: CSIDL_PERSONAL|DONT_VERIFY resolves");
      CHECK(folder_w(nullptr, 0x4020, nullptr, 1, path) == 0 &&
                w2a(path).find("INetCache") != std::string::npos,
            "R9: CSIDL_INTERNET_CACHE|DONT_VERIFY resolves");
      CHECK(folder_w(nullptr, 0x1005, nullptr, 1, path) == 0 &&
                folder_w(nullptr, 0x2005, nullptr, 1, path) == 0 &&
                folder_w(nullptr, 0x0805, nullptr, 1, path) == 0,
            "R9: NO_ALIAS/DONT_UNEXPAND/PER_USER_INIT flags masked");
      // virtual CSIDLs stay honest E_FAIL
      int vbad = 0;
      for (u32 v : {0x0001u, 0x0003u, 0x0004u, 0x000Au, 0x0011u, 0x0012u,
                    0x0031u}) {
        if ((u32)folder_w(nullptr, v, nullptr, 1, path) != 0x80004005u)
          ++vbad;
      }
      CHECK(vbad == 0, "R9: virtual CSIDLs -> E_FAIL (named, no fake path)");
    }
    // FOLDERID full-GUID table + near-miss rejection
    {
      auto make_guid = [](const char* text, u8 out[16]) {
        std::string hex;
        for (const char* p = text; *p; ++p)
          if ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
              (*p >= 'A' && *p <= 'F'))
            hex.push_back(*p);
        auto field = [&](size_t pos, size_t len) {
          return (u32)strtoul(hex.substr(pos, len).c_str(), nullptr, 16);
        };
        const u32 a = field(0, 8);
        const u32 b = field(8, 4);
        const u32 c = field(12, 4);
        out[0] = (u8)a; out[1] = (u8)(a >> 8); out[2] = (u8)(a >> 16);
        out[3] = (u8)(a >> 24);
        out[4] = (u8)b; out[5] = (u8)(b >> 8);
        out[6] = (u8)c; out[7] = (u8)(c >> 8);
        for (int i = 0; i < 8; ++i) out[8 + i] = (u8)field(16 + 2 * i, 2);
      };
      const std::pair<const char*, const char*> cases[] = {
          {"{FDD39AD0-238F-46AF-ADB4-6C85480369C7}", "C:\\users\\player\\Documents"},
          {"{4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4}", "C:\\users\\player\\Saved Games"},
          {"{62AB5D82-FDC1-4DC3-A9DD-070D1D495D97}", "C:\\ProgramData"},
          {"{7C5A40EF-A0FB-4BFC-874A-C0F2E0B9FA8E}", "C:\\Program Files (x86)"},
          {"{D65231B0-B2F1-4857-A4CE-A8E7C6EA7D27}", "C:\\Windows\\SysWOW64"},
          {"{F7F1ED05-9F6D-47A2-AAAE-29D317C6F066}", "C:\\Program Files\\Common Files"},
          {"{DE974D24-D9C6-4D3E-BF91-F4455120B917}", "C:\\Program Files (x86)\\Common Files"},
          {"{ED4824AF-DCE4-45A8-81E2-FC7965083634}", "C:\\Users\\Public\\Documents"},
          {"{B6EBFB86-6907-413C-9AF7-4FC2ABF07CC5}", "C:\\Users\\Public\\Pictures"},
          {"{3214FAB5-9757-4298-BB61-92A9DEAA44FF}", "C:\\Users\\Public\\Music"},
          {"{2400183A-6185-49FB-A2D8-4A392A602BA3}", "C:\\Users\\Public\\Videos"},
          {"{625B53C3-AB48-4EC1-BA1F-A1EF4146FC19}", "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu"},
          {"{A77F5D77-2E2B-44C3-A6A2-ABA601054A51}", "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs"},
          {"{B97D20BB-F46A-4C97-BA10-5E3608430854}", "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
          {"{AE50C081-EBD2-438A-8655-8A092E34987A}", "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Recent"},
          {"{8983036C-27C0-404B-8F08-102D10DCFD74}", "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\SendTo"},
          {"{A63293E8-664E-48DB-A079-DF759E0509F7}", "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Templates"},
          {"{1777F761-68AD-4D8A-87BD-30B759FA33DD}", "C:\\users\\player\\Favorites"},
          {"{D9DC8A3B-B784-432E-A781-5A1130A75963}", "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\History"},
          {"{352481E8-33BE-4251-BA85-6007CAEDCF9D}", "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCache"},
          {"{2B0F765D-C0E9-4171-908E-08A611B84FF6}", "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCookies"},
          {"{724EF170-A42D-4FEF-9F26-B60E846FBA4F}", "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"},
          {"{A4115719-D62E-491D-AA7C-E74B8BE3B067}", "C:\\ProgramData\\Microsoft\\Windows\\Start Menu"},
          {"{0139D44E-6AFE-49F2-8690-3DAFCAE6FFB8}", "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs"},
          {"{82A5EA35-D9CD-47C5-9629-E15D2F714E6E}", "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
          {"{DFDF76A2-C82A-4D63-906A-5644AC457385}", "C:\\Users\\Public"},
      };
      int bad = 0;
      for (const auto& cs : cases) {
        u8 guid[16];
        make_guid(cs.first, guid);
        u16* out = nullptr;
        if (known(guid, 0, nullptr, &out) != 0 || !out ||
            w2a(out) != cs.second) {
          printf("  FAIL folderid %s -> %s (want %s)\n", cs.first,
                 out ? w2a(out).c_str() : "(null)", cs.second);
          ++bad;
        }
        free(out);
      }
      CHECK(bad == 0, "R9: FOLDERID table resolves by full GUID");
      // near-miss: same first 8 bytes, different tail -> E_FAIL
      u8 guid[16];
      u16* out = nullptr;
      make_guid("{FDD39AD0-238F-46AF-ADB4-6C85480369C8}", guid);
      CHECK((u32)known(guid, 0, nullptr, &out) == 0x80004005u && !out,
            "R9: near-miss FOLDERID (tail differs) -> E_FAIL");
      // the old wrong SavedGames GUID must not resolve any more
      make_guid("{4C5C32FA-BB47-4C5C-B1A7-17439CE19972}", guid);
      CHECK((u32)known(guid, 0, nullptr, &out) == 0x80004005u && !out,
            "R9: old wrong SavedGames GUID -> E_FAIL");
      // SkyDrive/OneDrive: no such folder on console, honest E_FAIL
      make_guid("{A52BBA46-E9E1-435F-B3D9-28DAA648C0F6}", guid);
      CHECK((u32)known(guid, 0, nullptr, &out) == 0x80004005u && !out,
            "R9: FOLDERID_SkyDrive -> E_FAIL (no OneDrive on console)");
    }
    // SHGetFolderLocation: HISTORY is a filesystem folder now
    {
      void* pidl = nullptr;
      u16 path[260];
      CHECK(folder_loc(nullptr, 0x0022, nullptr, 0, &pidl) == 0 && pidl &&
                path_from_idlist(pidl, path) == 1 &&
                w2a(path).find("History") != std::string::npos,
            "R9: SHGetFolderLocation(HISTORY) -> filesystem PIDL");
      free(pidl);
      pidl = nullptr;
      CHECK(folder_loc(nullptr, 0x0011, nullptr, 0, &pidl) == 0 && pidl &&
                path_from_idlist(pidl, path) == 0,
            "R9: SHGetFolderLocation(DRIVES) -> virtual PIDL, no path");
      free(pidl);
    }
  }

  // ---- R9 slice 2: ShellExecute routing ----
  {
    typedef void* (TRT_GUEST_ABI * fn_se_w)(void*, const u16*, const u16*,
                                             const u16*, const u16*, int);
    typedef void* (TRT_GUEST_ABI * fn_se_a)(void*, const char*, const char*,
                                             const char*, const char*, int);
    typedef int (TRT_GUEST_ABI * fn_se_ex)(void*);
    typedef void* (TRT_GUEST_ABI * fn_find_exe)(const u16*, const u16*,
                                                 u16*);
    typedef u32 (TRT_GUEST_ABI * fn_last_err)(void);
    typedef u32 (TRT_GUEST_ABI * fn_wait)(void*, u32);
    auto se_w = (fn_se_w)trt_resolve_module(nullptr, "shell32.dll",
                                            "ShellExecuteW", 0);
    auto se_a = (fn_se_a)trt_resolve_module(nullptr, "shell32.dll",
                                            "ShellExecuteA", 0);
    auto se_ex_w = (fn_se_ex)trt_resolve_module(nullptr, "shell32.dll",
                                                "ShellExecuteExW", 0);
    auto se_ex_a = (fn_se_ex)trt_resolve_module(nullptr, "shell32.dll",
                                                "ShellExecuteExA", 0);
    auto find_exe = (fn_find_exe)trt_resolve_module(
        nullptr, "shell32.dll", "FindExecutableW", 0);
    auto last_err = (fn_last_err)trt_resolve_module(
        nullptr, "kernel32.dll", "GetLastError", 0);
    auto wait_one = (fn_wait)trt_resolve_module(nullptr, "kernel32.dll",
                                                "WaitForSingleObject", 0);
    CHECK(se_w && se_a && se_ex_w && se_ex_a && find_exe && last_err &&
              wait_one,
          "R9s2: ShellExecute/Ex A/W + FindExecutableW resolve");

    auto W = [](const char* v) {
      std::vector<u16> out;
      for (; *v; ++v) out.push_back((u16)(u8)*v);
      out.push_back(0);
      return out;
    };
    // scratch files on the VFS mount
    auto host_mkdir_p2 = [](const std::string& p) {
      std::string cur = p;
      for (size_t i = 1; i < cur.size(); ++i)
        if (cur[i] == '/') { cur[i] = 0; mkdir(cur.c_str(), 0755); cur[i] = '/'; }
      mkdir(cur.c_str(), 0755);
    };
    auto host_write2 = [&](const std::string& p, const void* data,
                           size_t n) {
      host_mkdir_p2(p.substr(0, p.find_last_of('/')));
      FILE* f = fopen(p.c_str(), "wb");
      if (f) { fwrite(data, 1, n, f); fclose(f); }
    };
    const std::string se_dir = std::string(drive) + "/se";
    host_write2(se_dir + "/game.exe", "MZ", 2);
    host_write2(se_dir + "/doc.txt", "hi", 2);
    host_write2(se_dir + "/run.bat", "@echo hi", 8);

    // minimal .lnk -> C:\se\game.exe with arguments "-lnkarg"
    {
      std::vector<u8> lnk(0x4C, 0);
      auto put32 = [&](size_t off, u32 v) { memcpy(&lnk[off], &v, 4); };
      put32(0, 0x4C);
      static const u8 clsid[16] = {1, 0x14, 2, 0, 0, 0, 0, 0,
                                   0xC0, 0, 0, 0, 0, 0, 0, 0x46};
      memcpy(&lnk[4], clsid, 16);
      put32(20, 0x2u | 0x80u | 0x20u);  // LinkInfo|IsUnicode|HasArguments
      const char* target = "C:\\se\\game.exe";
      const u32 info_size = 0x1C + (u32)strlen(target) + 1 + 1;
      std::vector<u8> info(info_size, 0);
      auto iput32 = [&](size_t off, u32 v) { memcpy(&info[off], &v, 4); };
      iput32(0, info_size);
      iput32(4, 0x1C);                 // header size
      iput32(8, 1);                    // VolumeIDAndLocalBasePath
      iput32(16, 0x1C);                // LocalBasePathOffset
      iput32(24, 0x1C + (u32)strlen(target) + 1);  // suffix offset ("")
      memcpy(&info[0x1C], target, strlen(target) + 1);
      lnk.insert(lnk.end(), info.begin(), info.end());
      const char* arg = "-lnkarg";
      const u16 count = (u16)strlen(arg);
      lnk.push_back((u8)(count & 0xFF));
      lnk.push_back((u8)(count >> 8));
      for (const char* c = arg; *c; ++c) {
        lnk.push_back((u8)*c);
        lnk.push_back(0);
      }
      host_write2(se_dir + "/game.lnk", lnk.data(), lnk.size());
    }

    struct se_info {
      u32 cb_size; u32 f_mask; void* hwnd; const void* verb;
      const void* file; const void* params; const void* dir; i32 show;
      u32 pad; void* h_inst_app; const void* id_list;
      const void* class_name; void* hkey_class; u32 hot_key; u32 pad2;
      void* h_icon; void* h_process;
    };
    static_assert(sizeof(se_info) == 112, "SHELLEXECUTEINFO PE64");

    // offline spawn hook: records what CreateProcess policy was asked
    static std::string g_spawn_app, g_spawn_cmd;
    static int g_spawn_calls = 0;
    trt_boot_spawn_hook = [](const char* app, const char* cmd, int* pid) {
      g_spawn_app = app ? app : "";
      g_spawn_cmd = cmd ? cmd : "";
      ++g_spawn_calls;
      *pid = 4242;
    };

    // .exe + open -> delegate, success, params in cmdline
    {
      auto f = W("C:\\se\\game.exe");
      auto verb = W("open");
      auto args = W("-windowed");
      void* r = se_w(nullptr, verb.data(), f.data(), args.data(), nullptr,
                     1);
      CHECK((uintptr_t)r > 32 && g_spawn_calls == 1 &&
                g_spawn_cmd.find("-windowed") != std::string::npos,
            "R9s2: ShellExecuteW(.exe,open) spawns via CreateProcess hook");
    }
    // Ex + SEE_MASK_NOCLOSEPROCESS -> real waitable hProcess
    {
      auto f = W("C:\\se\\game.exe");
      se_info info{};
      info.cb_size = sizeof(info);
      info.f_mask = 0x40;  // SEE_MASK_NOCLOSEPROCESS
      info.file = f.data();
      info.show = 1;
      const int ok = se_ex_w(&info);
      CHECK(ok == 1 && info.h_process != nullptr &&
                wait_one(info.h_process, 0) == 0 /*WAIT_OBJECT_0*/,
            "R9s2: ShellExecuteExW NOCLOSEPROCESS -> signaled hProcess");
      if (info.h_process) trt_CloseHandle(info.h_process);
    }
    // crash helper absent from VFS -> signaled handle, hook NOT called
    {
      const int before = g_spawn_calls;
      auto f = W("C:\\se\\UnityCrashHandler64.exe");
      se_info info{};
      info.cb_size = sizeof(info);
      info.f_mask = 0x40;
      info.file = f.data();
      const int ok = se_ex_w(&info);
      CHECK(ok == 1 && info.h_process != nullptr &&
                wait_one(info.h_process, 0) == 0 &&
                g_spawn_calls == before,
            "R9s2: crash-helper -> signaled handle, no spawn");
      if (info.h_process) trt_CloseHandle(info.h_process);
    }
    // .lnk -> target exe with link arguments
    {
      auto f = W("C:\\se\\game.lnk");
      void* r = se_w(nullptr, nullptr, f.data(), nullptr, nullptr, 1);
      CHECK((uintptr_t)r > 32 &&
                g_spawn_cmd.find("-lnkarg") != std::string::npos &&
                g_spawn_cmd.find("game.exe") != std::string::npos,
            "R9s2: ShellExecuteW(.lnk) resolves target + link args");
    }
    // honest failures: exact SE_ERR codes, no spawn
    {
      const int before = g_spawn_calls;
      auto url = W("https://example.com/game");
      auto steam = W("steam://run/1234");
      auto missing = W("C:\\se\\nope.exe");
      auto folder = W("C:\\se");
      auto doc = W("C:\\se\\doc.txt");
      auto bat = W("C:\\se\\run.bat");
      auto runas = W("runas");
      auto game = W("C:\\se\\game.exe");
      CHECK((uintptr_t)se_w(nullptr, nullptr, url.data(), nullptr,
                            nullptr, 1) == 31,
            "R9s2: https URL -> SE_ERR_NOASSOC (31), not faked");
      CHECK((uintptr_t)se_w(nullptr, nullptr, steam.data(), nullptr,
                            nullptr, 1) == 31,
            "R9s2: steam: URL -> SE_ERR_NOASSOC (31)");
      CHECK((uintptr_t)se_w(nullptr, nullptr, missing.data(), nullptr,
                            nullptr, 1) == 2,
            "R9s2: missing exe -> SE_ERR_FNF (2)");
      CHECK((uintptr_t)se_w(nullptr, nullptr, folder.data(), nullptr,
                            nullptr, 1) == 31,
            "R9s2: folder -> SE_ERR_NOASSOC (31), no explorer");
      CHECK((uintptr_t)se_w(nullptr, nullptr, doc.data(), nullptr,
                            nullptr, 1) == 31,
            "R9s2: document -> SE_ERR_NOASSOC (31)");
      CHECK((uintptr_t)se_w(nullptr, nullptr, bat.data(), nullptr,
                            nullptr, 1) == 31,
            "R9s2: .bat -> SE_ERR_NOASSOC (31), no interpreter");
      CHECK((uintptr_t)se_w(nullptr, runas.data(), game.data(), nullptr,
                            nullptr, 1) == 5,
            "R9s2: runas -> SE_ERR_ACCESSDENIED (5)");
      CHECK(g_spawn_calls == before,
            "R9s2: no spawn attempted for any honest-fail case");
    }
    // Ex failure shape: FALSE + hInstApp=SE_ERR + last-error
    {
      auto url = W("https://example.com/");
      se_info info{};
      info.cb_size = sizeof(info);
      info.file = url.data();
      info.h_process = (void*)(uintptr_t)1;  // stale: must be cleared
      const int ok = se_ex_w(&info);
      CHECK(ok == 0 && (uintptr_t)info.h_inst_app == 31 &&
                info.h_process == nullptr && last_err() == 1155,
            "R9s2: ShellExecuteExW(URL) FALSE+hInstApp31+lasterr1155");
      CHECK(se_ex_w(nullptr) == 0 && last_err() == 87,
            "R9s2: ShellExecuteExW(NULL) FALSE+lasterr87");
      se_info small{};
      small.cb_size = 60;
      small.file = url.data();
      CHECK(se_ex_w(&small) == 0 && last_err() == 87,
            "R9s2: ShellExecuteExW(cbSize=60) FALSE+lasterr87");
    }
    // ANSI twins
    {
      void* r = se_a(nullptr, "open", "C:\\se\\game.exe", "-ansi",
                     nullptr, 1);
      CHECK((uintptr_t)r > 32 &&
                g_spawn_cmd.find("-ansi") != std::string::npos,
            "R9s2: ShellExecuteA(.exe) spawns via policy");
      se_info info{};
      info.cb_size = sizeof(info);
      info.file = "https://example.com/";
      CHECK(se_ex_a(&info) == 0 && (uintptr_t)info.h_inst_app == 31,
            "R9s2: ShellExecuteExA(URL) FALSE+hInstApp31");
    }
    // console policy: hook removed -> exe present but denied, named
    {
      trt_boot_spawn_hook = nullptr;
      auto game = W("C:\\se\\game.exe");
      CHECK((uintptr_t)se_w(nullptr, nullptr, game.data(), nullptr,
                            nullptr, 1) == 5 && last_err() == 5,
            "R9s2: no hook (console) exe -> SE_ERR_ACCESSDENIED (5)");
    }
    // FindExecutable honesty
    {
      u16 result[260];
      auto game = W("C:\\se\\game.exe");
      auto doc = W("C:\\se\\doc.txt");
      auto missing = W("C:\\se\\nope.exe");
      auto lnk = W("C:\\se\\game.lnk");
      CHECK((uintptr_t)find_exe(game.data(), nullptr, result) > 32 &&
                result[0] == 'C',
            "R9s2: FindExecutableW(.exe) -> itself");
      CHECK((uintptr_t)find_exe(doc.data(), nullptr, result) == 31 &&
                result[0] == 0,
            "R9s2: FindExecutableW(.txt) -> SE_ERR_NOASSOC (31)");
      CHECK((uintptr_t)find_exe(missing.data(), nullptr, result) == 2,
            "R9s2: FindExecutableW(missing) -> SE_ERR_FNF (2)");
      CHECK((uintptr_t)find_exe(lnk.data(), nullptr, result) > 32 &&
                result[0] == 'C',
            "R9s2: FindExecutableW(.lnk) -> target exe");
    }
  }

  // ---- shellitem-pidl: IShellItem / PIDL depth ---------------------------
  {
    typedef int (TRT_GUEST_ABI * fn_create_parsing)(const u16*, void*,
                                                    const void*, void**);
    typedef int (TRT_GUEST_ABI * fn_create_idlist)(const void*, const void*,
                                                   void**);
    typedef int (TRT_GUEST_ABI * fn_create_known)(const u8*, u32, const u16*,
                                                  const void*, void**);
    typedef int (TRT_GUEST_ABI * fn_create_rel)(void*, const u16*, void*,
                                                const void*, void**);
    typedef int (TRT_GUEST_ABI * fn_create_shell_item)(const void*, void*,
                                                       const void*,
                                                       const void*, void**);
    typedef int (TRT_GUEST_ABI * fn_idlist_from_obj)(void*, void**);
    typedef int (TRT_GUEST_ABI * fn_parse_name)(const u16*, void*, void**,
                                                u32, u32*);
    typedef int (TRT_GUEST_ABI * fn_name_from_idlist)(const void*, u32,
                                                      u16**);
    typedef int (TRT_GUEST_ABI * fn_bind_parent)(const void*, const void*,
                                                 void**, const void**);
    typedef void* (TRT_GUEST_ABI * fn_il_append)(void*, const void*, int);
    typedef void* (TRT_GUEST_ABI * fn_il_create_a)(const char*);
    typedef void* (TRT_GUEST_ABI * fn_il_create_w)(const u16*);
    typedef void (TRT_GUEST_ABI * fn_il_free)(void*);
    typedef int (TRT_GUEST_ABI * fn_path_w)(const void*, u16*);
    typedef int (TRT_GUEST_ABI * fn_desktop)(void**);

    auto create_parsing = (fn_create_parsing)trt_resolve_module(
        nullptr, "shell32.dll", "SHCreateItemFromParsingName", 0);
    auto create_idlist = (fn_create_idlist)trt_resolve_module(
        nullptr, "shell32.dll", "SHCreateItemFromIDList", 0);
    auto create_known = (fn_create_known)trt_resolve_module(
        nullptr, "shell32.dll", "SHCreateItemInKnownFolder", 0);
    auto create_rel = (fn_create_rel)trt_resolve_module(
        nullptr, "shell32.dll", "SHCreateItemFromRelativeName", 0);
    auto create_shell_item = (fn_create_shell_item)trt_resolve_module(
        nullptr, "shell32.dll", "SHCreateShellItem", 0);
    auto idlist_from_obj = (fn_idlist_from_obj)trt_resolve_module(
        nullptr, "shell32.dll", "SHGetIDListFromObject", 0);
    auto parse_name = (fn_parse_name)trt_resolve_module(
        nullptr, "shell32.dll", "SHParseDisplayName", 0);
    auto name_from_idlist = (fn_name_from_idlist)trt_resolve_module(
        nullptr, "shell32.dll", "SHGetNameFromIDList", 0);
    auto bind_parent = (fn_bind_parent)trt_resolve_module(
        nullptr, "shell32.dll", "SHBindToParent", 0);
    auto il_append = (fn_il_append)trt_resolve_module(
        nullptr, "shell32.dll", "ILAppendID", 0);
    auto il_create_a = (fn_il_create_a)trt_resolve_module(
        nullptr, "shell32.dll", "ILCreateFromPathA", 0);
    auto il_create_w = (fn_il_create_w)trt_resolve_module(
        nullptr, "shell32.dll", "ILCreateFromPathW", 0);
    auto il_free2 = (fn_il_free)trt_resolve_module(nullptr, "shell32.dll",
                                                   "ILFree", 0);
    auto path_w = (fn_path_w)trt_resolve_module(
        nullptr, "shell32.dll", "SHGetPathFromIDListW", 0);
    auto get_desktop = (fn_desktop)trt_resolve_module(
        nullptr, "shell32.dll", "SHGetDesktopFolder", 0);
    CHECK(create_parsing && create_idlist && create_known && create_rel &&
              create_shell_item && idlist_from_obj && parse_name &&
              name_from_idlist && bind_parent && il_append && il_create_a &&
              il_create_w && il_free2 && path_w && get_desktop,
          "shellitem: all IShellItem/PIDL exports resolve");

    auto W = [](const char* s) {
      std::vector<u16> w;
      for (; *s; ++s) w.push_back((u16)(u8)*s);
      w.push_back(0);
      return w;
    };
    auto w2s = [](const u16* w) {
      std::string out;
      if (w) for (; *w; ++w) out.push_back((char)*w);
      return out;
    };
    // IID_IShellItem {43826D1E-E718-42EE-BC55-A1E261C37BFE}
    static const u8 iid_item[16] = {0x1E, 0x6D, 0x82, 0x43, 0x18, 0xE7,
                                    0xEE, 0x42, 0xBC, 0x55, 0xA1, 0xE2,
                                    0x61, 0xC3, 0x7B, 0xFE};
    // IID_IShellFolder {000214E6-0000-0000-C000-000000000046}
    static const u8 iid_folder[16] = {0xE6, 0x14, 0x02, 0x00, 0, 0, 0, 0,
                                      0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    // IID_IEnumShellItems {70629033-E363-4A28-A567-0DB78006E6D7}
    static const u8 iid_enum_items[16] = {0x33, 0x90, 0x62, 0x70, 0x63, 0xE3,
                                          0x28, 0x4A, 0xA5, 0x67, 0x0D, 0xB7,
                                          0x80, 0x06, 0xE6, 0xD7};
    // BHID_SFObject / BHID_EnumItems
    static const u8 bhid_sf[16] = {0x25, 0xE2, 0x81, 0x39, 0x59, 0xF5,
                                   0xD3, 0x11, 0x8E, 0x3A, 0x00, 0xC0,
                                   0x4F, 0x68, 0x37, 0xD5};
    static const u8 bhid_enum[16] = {0x19, 0x05, 0xF6, 0x94, 0x50, 0x28,
                                     0x24, 0x49, 0xAA, 0x5A, 0xD1, 0x5E,
                                     0x84, 0x86, 0x80, 0x39};
    typedef u32 (TRT_GUEST_ABI * fn_qi)(void*, const void*, void**);
    typedef u32 (TRT_GUEST_ABI * fn_ref)(void*);
    typedef int (TRT_GUEST_ABI * fn_bind_handler)(void*, void*, const void*,
                                                   const void*, void**);
    typedef int (TRT_GUEST_ABI * fn_get_parent)(void*, void**);
    typedef int (TRT_GUEST_ABI * fn_get_name)(void*, u32, u16**);
    typedef int (TRT_GUEST_ABI * fn_get_attrs)(void*, u32, u32*);
    typedef int (TRT_GUEST_ABI * fn_compare)(void*, void*, u32, int*);
    auto item_name = [&](void* item, u32 sigdn) {
      void** vt = *(void***)item;
      u16* wide = nullptr;
      const int hr = ((fn_get_name)vt[5])(item, sigdn, &wide);
      std::string out = hr == 0 ? w2s(wide) : std::string("<hr>");
      free(wide);
      return out;
    };
    auto release_obj = [](void* obj) {
      if (!obj) return (u32)0;
      void** vt = *(void***)obj;
      return ((fn_ref)vt[2])(obj);
    };

    // host-side scratch: Saves dir with two files + a subdir
    const std::string saves_host =
        std::string(drive) + "/users/player/Documents/MyGame/Saves";
    {
      std::string cur = saves_host;
      for (size_t i = 1; i < cur.size(); ++i)
        if (cur[i] == '/') { cur[i] = 0; mkdir(cur.c_str(), 0755); cur[i] = '/'; }
      mkdir(cur.c_str(), 0755);
      mkdir((saves_host + "/slot1").c_str(), 0755);
      const char* files[] = {"a.txt", "b.txt", "rename_me.txt"};
      for (const char* f : files) {
        FILE* fp = fopen((saves_host + "/" + f).c_str(), "wb");
        if (fp) { fputs("x", fp); fclose(fp); }
      }
      // non-ASCII name (UTF-8 on host): cafe + U+00E9
      FILE* fp = fopen((saves_host + "/caf\xC3\xA9.txt").c_str(), "wb");
      if (fp) { fputs("x", fp); fclose(fp); }
    }

    const std::string saves_guest =
        "C:\\users\\player\\Documents\\MyGame\\Saves";
    void* saves = nullptr;
    {
      auto wpath = W(saves_guest.c_str());
      CHECK(create_parsing(wpath.data(), nullptr, iid_item, &saves) == 0 &&
                saves != nullptr,
            "shellitem: SHCreateItemFromParsingName(existing dir) S_OK");
    }
    if (saves) {
      void** vt = *(void***)saves;
      void* again = nullptr;
      CHECK(((fn_qi)vt[0])(saves, iid_item, &again) == 0 && again == saves,
            "shellitem: QI(IShellItem) same object");
      release_obj(again);
      static const u8 iid_bogus[16] = {1, 2, 3, 4};
      void* nope = (void*)(uintptr_t)1;
      CHECK(((fn_qi)vt[0])(saves, iid_bogus, &nope) ==
                    (u32)0x80004002u &&
                nope == nullptr,
            "shellitem: QI(unknown) E_NOINTERFACE, out cleared");
      CHECK(item_name(saves, 0x80058000u) == saves_guest,
            "shellitem: GetDisplayName(FILESYSPATH) round-trips");
      CHECK(item_name(saves, 0) == "Saves",
            "shellitem: GetDisplayName(NORMALDISPLAY) is basename");
      CHECK(item_name(saves, 0x80018001u) == "Saves",
            "shellitem: GetDisplayName(PARENTRELATIVEPARSING) is basename");
      CHECK(item_name(saves, 0x80068000u) ==
                "file:///C:/users/player/Documents/MyGame/Saves",
            "shellitem: GetDisplayName(URL)");
      u16* bad_name = (u16*)(uintptr_t)1;
      CHECK(((fn_get_name)vt[5])(saves, 0x12345678u, &bad_name) ==
                    (int)0x80070057 &&
                bad_name == nullptr,
            "shellitem: GetDisplayName(bad SIGDN) E_INVALIDARG");
      u32 attrs = 0;
      CHECK(((fn_get_attrs)vt[6])(saves, 0xFFFFFFFFu, &attrs) == 0 &&
                (attrs & 0x20000000u) && (attrs & 0x40000000u) &&
                !(attrs & 0x00400000u),
            "shellitem: GetAttributes dir = FOLDER|FILESYSTEM, no STREAM");
      void* parent = nullptr;
      CHECK(((fn_get_parent)vt[4])(saves, &parent) == 0 && parent &&
                item_name(parent, 0) == "MyGame",
            "shellitem: GetParent -> MyGame");
      int order = 99;
      CHECK(((fn_compare)vt[7])(saves, saves, 0, &order) == 0 && order == 0,
            "shellitem: Compare(self) S_OK order 0");
      order = 99;
      CHECK(parent &&
                ((fn_compare)vt[7])(saves, parent, 0, &order) == 1 &&
                order != 0,
            "shellitem: Compare(parent) S_FALSE order != 0");

      // BindToHandler(BHID_EnumItems): a.txt b.txt caf*.txt rename_me.txt
      // slot1 (folder first)
      void* en = nullptr;
      CHECK(((fn_bind_handler)vt[3])(saves, nullptr, bhid_enum,
                                     iid_enum_items, &en) == 0 &&
                en != nullptr,
            "shellitem: BindToHandler(BHID_EnumItems) S_OK");
      if (en) {
        void** evt = *(void***)en;
        typedef int (TRT_GUEST_ABI * fn_next)(void*, u32, void**, u32*);
        std::vector<std::string> names;
        for (;;) {
          void* child = nullptr;
          u32 fetched = 0;
          const int hr = ((fn_next)evt[3])(en, 1, &child, &fetched);
          if (hr != 0 || fetched != 1) {
            CHECK(hr == 1 && fetched == 0,
                  "shellitem: IEnumShellItems ends with S_FALSE");
            break;
          }
          names.push_back(item_name(child, 0));
          release_obj(child);
        }
        CHECK(names.size() == 5 && names[0] == "slot1",
              "shellitem: enum lists 5 children, folder first");
        release_obj(en);
      }
      // BindToHandler(BHID_SFObject) -> IShellFolder; EnumObjects +
      // GetAttributesOf + SetNameOf(rename) through it.
      void* folder = nullptr;
      CHECK(((fn_bind_handler)vt[3])(saves, nullptr, bhid_sf, iid_folder,
                                     &folder) == 0 &&
                folder != nullptr,
            "shellitem: BindToHandler(BHID_SFObject) IShellFolder");
      if (folder) {
        void** fvt = *(void***)folder;
        typedef int (TRT_GUEST_ABI * fn_enum_obj)(void*, void*, u32, void**);
        typedef int (TRT_GUEST_ABI * fn_attrs_of)(void*, u32, const void**,
                                                   u32*);
        typedef int (TRT_GUEST_ABI * fn_set_name)(void*, void*, const void*,
                                                   const u16*, u32, void**);
        void* idenum = nullptr;
        CHECK(((fn_enum_obj)fvt[4])(folder, nullptr, 0x60, &idenum) == 0 &&
                  idenum != nullptr,
              "shellitem: IShellFolder::EnumObjects S_OK");
        if (idenum) {
          void** ivt = *(void***)idenum;
          typedef int (TRT_GUEST_ABI * fn_next_id)(void*, u32, void**, u32*);
          int count = 0;
          for (;;) {
            void* pidl = nullptr;
            u32 fetched = 0;
            if (((fn_next_id)ivt[3])(idenum, 1, &pidl, &fetched) != 0)
              break;
            ++count;
            il_free2(pidl);
          }
          CHECK(count == 5, "shellitem: IEnumIDList yields 5 child PIDLs");
          release_obj(idenum);
        }
        void* child_pidl = il_create_a("a.txt");
        const void* apidl[1] = {child_pidl};
        u32 fattrs = 0xFFFFFFFFu;
        CHECK(((fn_attrs_of)fvt[9])(folder, 1, apidl, &fattrs) == 0 &&
                  (fattrs & 0x40000000u) && (fattrs & 0x00400000u) &&
                  !(fattrs & 0x20000000u),
              "shellitem: GetAttributesOf(file) FILESYSTEM|STREAM");
        il_free2(child_pidl);
        void* rename_pidl = il_create_a("rename_me.txt");
        auto wnew = W("renamed.txt");
        void* new_pidl = nullptr;
        CHECK(((fn_set_name)fvt[12])(folder, nullptr, rename_pidl,
                                     wnew.data(), 0, &new_pidl) == 0 &&
                  new_pidl != nullptr,
              "shellitem: SetNameOf renames for real");
        struct stat st;
        CHECK(stat((saves_host + "/renamed.txt").c_str(), &st) == 0 &&
                  stat((saves_host + "/rename_me.txt").c_str(), &st) != 0,
              "shellitem: rename visible on host VFS");
        il_free2(rename_pidl);
        il_free2(new_pidl);
        release_obj(folder);
      }
      static const u8 bhid_bogus[16] = {9, 9, 9, 9};
      void* no_handler = (void*)(uintptr_t)1;
      CHECK(((fn_bind_handler)vt[3])(saves, nullptr, bhid_bogus, iid_item,
                                     &no_handler) == (int)0x80004002 &&
                no_handler == nullptr,
            "shellitem: BindToHandler(unknown BHID) E_NOINTERFACE");
      release_obj(parent);
    }

    // Honest failures from the parsing-name creator.
    {
      void* out = (void*)(uintptr_t)1;
      auto missing = W("C:\\users\\player\\Documents\\no_such_dir_xyz");
      CHECK(create_parsing(missing.data(), nullptr, iid_item, &out) ==
                    (int)0x80070002 &&
                out == nullptr,
            "shellitem: missing path -> ERROR_FILE_NOT_FOUND");
      auto rel = W("Documents\\MyGame");
      CHECK(create_parsing(rel.data(), nullptr, iid_item, &out) ==
                (int)0x80070057,
            "shellitem: relative parsing name -> E_INVALIDARG (named)");
      auto unc = W("\\\\server\\share\\file.txt");
      CHECK(create_parsing(unc.data(), nullptr, iid_item, &out) ==
                (int)0x80004001,
            "shellitem: UNC parsing name -> E_NOTIMPL (named)");
      auto clsid = W("::{12345678-1234-1234-1234-1234567890AB}");
      CHECK(create_parsing(clsid.data(), nullptr, iid_item, &out) ==
                (int)0x80004001,
            "shellitem: unknown CLSID namespace -> E_NOTIMPL (named)");
    }

    // Virtual folder item: This PC -> parent Desktop -> no parent.
    {
      void* pc = nullptr;
      auto wpc = W("::{20D04FE0-3AEA-1069-A2D8-08002B30309D}");
      CHECK(create_parsing(wpc.data(), nullptr, iid_item, &pc) == 0 && pc &&
                item_name(pc, 0) == "This PC",
            "shellitem: ::{ThisPC} item, NORMALDISPLAY");
      if (pc) {
        void** vt = *(void***)pc;
        u16* wide = (u16*)(uintptr_t)1;
        CHECK(((fn_get_name)vt[5])(pc, 0x80058000u, &wide) ==
                      (int)0x80004005 &&
                  wide == nullptr,
              "shellitem: virtual FILESYSPATH -> E_FAIL (honest)");
        void* desk = nullptr;
        CHECK(((fn_get_parent)vt[4])(pc, &desk) == 0 && desk &&
                  item_name(desk, 0) == "Desktop",
              "shellitem: This PC parent is Desktop");
        if (desk) {
          void** dvt = *(void***)desk;
          void* none = (void*)(uintptr_t)1;
          CHECK(((fn_get_parent)dvt[4])(desk, &none) == (int)0x80004005 &&
                    none == nullptr,
                "shellitem: Desktop has no parent (E_FAIL)");
          release_obj(desk);
        }
        release_obj(pc);
      }
    }

    // shell: URI + environment expansion.
    {
      void* docs = nullptr;
      auto wdocs = W("shell:Documents\\MyGame");
      CHECK(create_parsing(wdocs.data(), nullptr, iid_item, &docs) == 0 &&
                docs &&
                item_name(docs, 0x80058000u) ==
                    "C:\\users\\player\\Documents\\MyGame",
            "shellitem: shell:Documents\\MyGame resolves");
      release_obj(docs);
      void* local = nullptr;
      auto wlocal = W("%LOCALAPPDATA%");
      CHECK(create_parsing(wlocal.data(), nullptr, iid_item, &local) == 0 &&
                local &&
                item_name(local, 0x80058000u) ==
                    "C:\\users\\player\\AppData\\Local",
            "shellitem: %LOCALAPPDATA% expands");
      release_obj(local);
    }

    // Known-folder / relative / shell-item creators.
    {
      const u8 k_docs_guid[16] = {0xD0, 0x9A, 0xD3, 0xFD, 0x8F, 0x23,
                                  0xAF, 0x46, 0xAD, 0xB4, 0x6C, 0x85,
                                  0x48, 0x03, 0x69, 0xC7};
      void* mygame = nullptr;
      auto wmy = W("MyGame");
      CHECK(create_known(k_docs_guid, 0, wmy.data(), iid_item, &mygame) ==
                    0 &&
                mygame && item_name(mygame, 0) == "MyGame",
            "shellitem: SHCreateItemInKnownFolder(Documents, MyGame)");
      void* rel_saves = nullptr;
      auto wsaves = W("Saves");
      CHECK(mygame &&
                create_rel(mygame, wsaves.data(), nullptr, iid_item,
                           &rel_saves) == 0 &&
                rel_saves && item_name(rel_saves, 0x80058000u) == saves_guest,
            "shellitem: SHCreateItemFromRelativeName(parent, Saves)");
      void* rel_missing = (void*)(uintptr_t)1;
      auto wmissing = W("no_such_child_xyz");
      CHECK(mygame &&
                create_rel(mygame, wmissing.data(), nullptr, iid_item,
                           &rel_missing) == (int)0x80070002 &&
                rel_missing == nullptr,
            "shellitem: relative missing child -> ERROR_FILE_NOT_FOUND");
      release_obj(rel_saves);
      release_obj(mygame);
    }

    // PIDL round-trips: item -> PIDL -> item; SHParseDisplayName;
    // SHGetNameFromIDList; SHBindToParent; SHCreateShellItem.
    if (saves) {
      void* pidl = nullptr;
      CHECK(idlist_from_obj(saves, &pidl) == 0 && pidl != nullptr,
            "shellitem: SHGetIDListFromObject(item)");
      void* back = nullptr;
      CHECK(pidl && create_idlist(pidl, iid_item, &back) == 0 && back &&
                item_name(back, 0x80058000u) == saves_guest,
            "shellitem: SHCreateItemFromIDList round-trips path");
      release_obj(back);
      u16* nm = nullptr;
      CHECK(pidl && name_from_idlist(pidl, 0, &nm) == 0 && w2s(nm) == "Saves",
            "shellitem: SHGetNameFromIDList(NORMALDISPLAY)");
      free(nm);
      void* parent_folder = nullptr;
      const void* last = nullptr;
      CHECK(pidl &&
                bind_parent(pidl, iid_folder, &parent_folder, &last) == 0 &&
                parent_folder && last,
            "shellitem: SHBindToParent S_OK");
      if (last) {
        u16 buf[260] = {};
        CHECK(path_w(last, buf) == 1 && w2s(buf) == "Saves",
              "shellitem: SHBindToParent last PIDL is basename");
        il_free2((void*)last);
      }
      release_obj(parent_folder);
      il_free2(pidl);

      void* parsed = nullptr;
      u32 sfgao = 0;
      auto wpath = W(saves_guest.c_str());
      CHECK(parse_name(wpath.data(), nullptr, &parsed, 0xFFFFFFFFu,
                       &sfgao) == 0 &&
                parsed && (sfgao & 0x20000000u),
            "shellitem: SHParseDisplayName + SFGAO_FOLDER");
      il_free2(parsed);
      void* parsed_missing = (void*)(uintptr_t)1;
      auto wmissing = W("C:\\users\\player\\Documents\\no_such_dir_xyz");
      CHECK(parse_name(wmissing.data(), nullptr, &parsed_missing,
                       0xFFFFFFFFu, &sfgao) == (int)0x80070002 &&
                parsed_missing == nullptr,
            "shellitem: SHParseDisplayName missing -> FILE_NOT_FOUND");

      void* parent_pidl =
          il_create_a("C:\\users\\player\\Documents\\MyGame");
      void* child_pidl = il_create_a("Saves");
      void* shell_item = nullptr;
      CHECK(parent_pidl && child_pidl &&
                create_shell_item(parent_pidl, nullptr, child_pidl, iid_item,
                                  &shell_item) == 0 &&
                shell_item &&
                item_name(shell_item, 0x80058000u) == saves_guest,
            "shellitem: SHCreateShellItem(parent+child PIDLs) joins");
      release_obj(shell_item);
      il_free2(parent_pidl);
      il_free2(child_pidl);
    }

    // ILAppendID + multi-item PIDL decode (ILCombine path join).
    {
      void* base = il_create_a("C:\\users\\player");
      void* child = il_create_a("Documents");
      void* appended = il_append(base, child, 1);  // consumes base
      u16 buf[260] = {};
      CHECK(appended && path_w(appended, buf) == 1 &&
                w2s(buf) == "C:\\users\\player\\Documents",
            "shellitem: ILAppendID + multi-item SHGetPathFromIDListW joins");
      il_free2(appended);
      il_free2(child);
    }

    // Non-ASCII round-trip through parsing name and PIDL.
    {
      std::vector<u16> wpath = W((saves_guest + "\\caf").c_str());
      wpath.pop_back();
      wpath.push_back(0x00E9);  // e-acute
      const char* tail = ".txt";
      for (; *tail; ++tail) wpath.push_back((u16)(u8)*tail);
      wpath.push_back(0);
      void* cafe = nullptr;
      CHECK(create_parsing(wpath.data(), nullptr, iid_item, &cafe) == 0 &&
                cafe != nullptr,
            "shellitem: non-ASCII parsing name creates item");
      if (cafe) {
        void** vt = *(void***)cafe;
        u16* wide = nullptr;
        const int hr = ((fn_get_name)vt[5])(cafe, 0, &wide);
        CHECK(hr == 0 && wide && wide[3] == 0x00E9,
              "shellitem: non-ASCII display name preserved");
        free(wide);
        release_obj(cafe);
      }
      void* pidl = il_create_w(wpath.data());
      u16 buf[260] = {};
      bool has_e9 = false;
      if (pidl && path_w(pidl, buf) == 1)
        for (int i = 0; buf[i]; ++i) has_e9 = has_e9 || buf[i] == 0x00E9;
      CHECK(has_e9, "shellitem: non-ASCII PIDL round-trips");
      il_free2(pidl);
    }

    // Desktop folder: EnumObjects + GetAttributesOf through the wrappers.
    {
      void* desktop = nullptr;
      CHECK(get_desktop(&desktop) == 0 && desktop != nullptr,
            "shellitem: SHGetDesktopFolder");
      if (desktop) {
        void** vt = *(void***)desktop;
        typedef int (TRT_GUEST_ABI * fn_enum_obj)(void*, void*, u32, void**);
        typedef int (TRT_GUEST_ABI * fn_attrs_of)(void*, u32, const void**,
                                                   u32*);
        void* idenum = nullptr;
        CHECK(((fn_enum_obj)vt[4])(desktop, nullptr, 0x60, &idenum) == 0 &&
                  idenum != nullptr,
              "shellitem: desktop EnumObjects S_OK (real listing)");
        release_obj(idenum);
        void* pidl = il_create_a(saves_guest.c_str());
        const void* apidl[1] = {pidl};
        u32 fattrs = 0xFFFFFFFFu;
        CHECK(((fn_attrs_of)vt[9])(desktop, 1, apidl, &fattrs) == 0 &&
                  (fattrs & 0x20000000u) && (fattrs & 0x40000000u),
              "shellitem: desktop GetAttributesOf(dir) FOLDER|FILESYSTEM");
        il_free2(pidl);
        release_obj(desktop);
      }
    }
    release_obj(saves);
  }

  free(file);
  if (failures) {
    printf("RESULT: %d FAIL\n", failures);
    return 1;
  }
  printf("RESULT: ALL PASS\n");
  return 0;
}
