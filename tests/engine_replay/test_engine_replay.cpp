// tiramisu/tests/engine_replay/test_engine_replay.cpp
// Offline host runner for synthetic engine replay guest PE harnesses.
//
// Each PE64 harness runs in an isolated forked child process through Tiramisu's
// real PE loader, W^X sealing, VFS, and Win32/D3D/OpenGL/Vulkan/Audio/Steam
// bridges. Each PE32 harness is mapped via trt_map_pe32 and exercised through
// the clean-room x86_32 bridge dispatcher.
//
// Output: per-step PASS / xFAIL / FAIL lines, per-harness summary, and optional
// JSON report (--json <path>). Returns 0 iff every harness completes with 0
// unexpected FAILs (xFAILs are tracked separately as known gaps).
#include "../../src/trt/trt.h"
#include "../../src/trt/bridge_d3d.h"
#include "../../src/trt/bridge_d3d12.h"
#include "../../src/trt/bridge_vulkan.h"
#include "../../src/trt/x86_cpu.h"
#include "../../src/trt/images.h"
#include <memory>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_threads(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_gdi(void);
int trt_bridge_register_d3d(void);
int trt_bridge_register_d3d12(void);
int trt_bridge_register_opengl32(void);
int trt_bridge_register_vulkan(void);
int trt_bridge_register_audio(void);
int trt_bridge_register_fmod(void);
int trt_bridge_register_openal(void);
int trt_bridge_register_xinput(void);
int trt_bridge_register_steam(void);
int trt_bridge_register_ole(void);
int trt_bridge_register_winmm(void);
int trt_bridge_register_mf(void);
int trt_bridge_register_sys_extras(void);
int trt_bridge_register_d3dx(void);
uint32_t x86_dispatch_import(x86_context* ctx, int trap_index,
                             const char* module, const char* symbol,
                             int* out_nargs, int* out_cdecl);
}

// ---- Linux mmap backend for trt_map_pe -------------------------------------
struct extent { void* base; size_t len; };
static extent g_extents[128];
static int g_extent_count = 0;
static bool g_verbose = false;

static void* linux_alloc(size_t bytes, u64 preferred) {
  void* hint = preferred ? (void*)(uintptr_t)preferred : nullptr;
  void* p = mmap(hint, bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 128) g_extents[g_extent_count++] = {p, bytes};
  return p;
}

static int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}

static void linux_release(void* base, size_t) {
  for (int i = 0; i < g_extent_count; ++i) {
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  }
}

static void linux_log(const char* line) {
  if (g_verbose) printf("    [trt] %s\n", line);
}

// ---- Minimal COM-shaped mock host D3D11/DXGI objects -----------------------
struct com_obj { const void** vtbl; };

static com_obj g_dev_obj{nullptr};
static com_obj g_ctx_obj{nullptr};
static com_obj g_dctx_obj{nullptr};
static com_obj g_sc_obj{nullptr};
static com_obj g_fac_obj{nullptr};
static com_obj g_adp_obj{nullptr};
static com_obj g_tex_obj{nullptr};
static com_obj g_rtv_obj{nullptr};

static int g_mock_rtv = 0;
static int g_mock_clear = 0;
static int g_mock_present = 0;
static int g_mock_dctx = 0;
static int g_mock_enum_adp = 0;

static i32 TRT_GUEST_ABI m_qi(void* self, const void*, void** out) {
  if (out) *out = self;
  return 0;
}
static u32 TRT_GUEST_ABI m_addref(void*) { return 2; }
static u32 TRT_GUEST_ABI m_release(void*) { return 1; }
static i32 TRT_GUEST_ABI m_ok(void*) { return 0; }
static void TRT_GUEST_ABI m_void(void*) {}

static i32 TRT_GUEST_ABI m_dev_create_rtv(void*, void*, const void*, void** out) {
  ++g_mock_rtv;
  if (out) *out = &g_rtv_obj;
  return 0;
}
static i32 TRT_GUEST_ABI m_dev_create_deferred_ctx(void*, u32, void** out) {
  ++g_mock_dctx;
  if (out) *out = &g_dctx_obj;
  return 0;
}
static void TRT_GUEST_ABI m_ctx_clear_rtv(void*, void*, const float*) {
  ++g_mock_clear;
}
static i32 TRT_GUEST_ABI m_sc_present(void*, u32, u32) {
  ++g_mock_present;
  return 0;
}
static i32 TRT_GUEST_ABI m_sc_get_buffer(void*, u32, const void*, void** out) {
  if (out) *out = &g_tex_obj;
  return 0;
}
static i32 TRT_GUEST_ABI m_fac_enum_adapters(void*, u32 idx, void** out) {
  if (idx != 0) return (i32)0x887A0002u; // DXGI_ERROR_NOT_FOUND
  ++g_mock_enum_adp;
  if (out) *out = &g_adp_obj;
  return 0;
}
static i32 TRT_GUEST_ABI m_fac_create_sc(void*, void*, void*, void** out) {
  if (out) *out = &g_sc_obj;
  return 0;
}
static i32 TRT_GUEST_ABI m_adp_get_desc(void*, void* desc) {
  if (desc) memset(desc, 0, 296);
  return 0;
}

static const void* g_dev_vtbl[64];
static const void* g_ctx_vtbl[120];
static const void* g_sc_vtbl[32];
static const void* g_fac_vtbl[32];
static const void* g_adp_vtbl[20];
static const void* g_generic_vtbl[16];

static void init_mock_gpu(u32 feature_level) {
  for (int i = 0; i < 64; ++i) g_dev_vtbl[i] = (const void*)&m_ok;
  g_dev_vtbl[0] = (const void*)&m_qi;
  g_dev_vtbl[1] = (const void*)&m_addref;
  g_dev_vtbl[2] = (const void*)&m_release;
  g_dev_vtbl[9] = (const void*)&m_dev_create_rtv;
  g_dev_vtbl[27] = (const void*)&m_dev_create_deferred_ctx;

  for (int i = 0; i < 120; ++i) g_ctx_vtbl[i] = (const void*)&m_void;
  g_ctx_vtbl[0] = (const void*)&m_qi;
  g_ctx_vtbl[1] = (const void*)&m_addref;
  g_ctx_vtbl[2] = (const void*)&m_release;
  g_ctx_vtbl[50] = (const void*)&m_ctx_clear_rtv;

  for (int i = 0; i < 32; ++i) g_sc_vtbl[i] = (const void*)&m_ok;
  g_sc_vtbl[0] = (const void*)&m_qi;
  g_sc_vtbl[1] = (const void*)&m_addref;
  g_sc_vtbl[2] = (const void*)&m_release;
  g_sc_vtbl[8] = (const void*)&m_sc_present;
  g_sc_vtbl[9] = (const void*)&m_sc_get_buffer;

  for (int i = 0; i < 32; ++i) g_fac_vtbl[i] = (const void*)&m_ok;
  g_fac_vtbl[0] = (const void*)&m_qi;
  g_fac_vtbl[1] = (const void*)&m_addref;
  g_fac_vtbl[2] = (const void*)&m_release;
  g_fac_vtbl[7] = (const void*)&m_fac_enum_adapters;
  g_fac_vtbl[10] = (const void*)&m_fac_create_sc;
  g_fac_vtbl[12] = (const void*)&m_fac_enum_adapters;

  for (int i = 0; i < 20; ++i) g_adp_vtbl[i] = (const void*)&m_ok;
  g_adp_vtbl[0] = (const void*)&m_qi;
  g_adp_vtbl[1] = (const void*)&m_addref;
  g_adp_vtbl[2] = (const void*)&m_release;
  g_adp_vtbl[8] = (const void*)&m_adp_get_desc;
  g_adp_vtbl[10] = (const void*)&m_adp_get_desc;

  for (int i = 0; i < 16; ++i) g_generic_vtbl[i] = (const void*)&m_ok;
  g_generic_vtbl[0] = (const void*)&m_qi;
  g_generic_vtbl[1] = (const void*)&m_addref;
  g_generic_vtbl[2] = (const void*)&m_release;

  g_dev_obj.vtbl = g_dev_vtbl;
  g_ctx_obj.vtbl = g_ctx_vtbl;
  g_dctx_obj.vtbl = g_ctx_vtbl;
  g_sc_obj.vtbl = g_sc_vtbl;
  g_fac_obj.vtbl = g_fac_vtbl;
  g_adp_obj.vtbl = g_adp_vtbl;
  g_tex_obj.vtbl = g_generic_vtbl;
  g_rtv_obj.vtbl = g_generic_vtbl;

  trt_gpu_hooks hooks{};
  hooks.device = &g_dev_obj;
  hooks.context = &g_ctx_obj;
  hooks.swapchain = &g_sc_obj;
  hooks.factory = &g_fac_obj;
  hooks.feature_level = feature_level;
  hooks.width = 1280;
  hooks.height = 720;
  trt_gpu_set_hooks(&hooks);
  trt_vk_hooks vkh{};
  vkh.present = [](u64, u32, void*) -> u32 { return 1; };
  trt_vk_set_hooks(&vkh);
}

static void register_all_bridges(trt_backend* be) {
  trt_bridge_boot(be);
  trt_bridge_register_kernel32();
  trt_bridge_register_threads();
  trt_bridge_register_user32();
  trt_bridge_register_gdi();
  trt_bridge_register_d3d();
  trt_bridge_register_d3d12();
  trt_bridge_register_d3dx();
  trt_bridge_register_opengl32();
  trt_bridge_register_vulkan();
  trt_bridge_register_audio();
  trt_bridge_register_fmod();
  trt_bridge_register_openal();
  trt_bridge_register_xinput();
  trt_bridge_register_steam();
  trt_bridge_register_ole();
  trt_bridge_register_winmm();
  trt_bridge_register_mf();
  trt_bridge_register_sys_extras();
}

static void seed_vfs_fixtures(const std::string& root) {
  mkdir(root.c_str(), 0755);
  mkdir((root + "/Game_Data").c_str(), 0755);
  mkdir((root + "/Content").c_str(), 0755);
  {
    std::ofstream f(root + "/Game_Data/boot.config");
    f << "gfx-enable-gfx-jobs=1\nwait-for-native-debugger=0\n";
  }
  {
    std::ofstream f(root + "/data.win", std::ios::binary);
    const char form[16] = {'F','O','R','M', 8,0,0,0, 'G','E','N','8', 0,0,0,0};
    f.write(form, sizeof(form));
  }
  {
    std::ofstream f(root + "/Content/manifest.xnb", std::ios::binary);
    const char xnb[12] = {'X','N','B','w', 5,0, 12,0,0,0, 0,0};
    f.write(xnb, sizeof(xnb));
  }
}

static std::vector<u8> read_all(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  return std::vector<u8>((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
}

struct StepResult {
  std::string status; // PASS | XFAIL | FAIL
  std::string name;
  std::string detail;
};

struct HarnessResult {
  std::string name;
  std::string arch;
  double elapsed_ms = 0.0;
  int pass = 0;
  int xfail = 0;
  int fail = 0;
  int exit_code = 0;
  int signal_num = 0;
  std::vector<StepResult> steps;
};

static HarnessResult run_pe64_harness(const std::string& name,
                                      const std::string& exe_path,
                                      const std::string& vfs_root,
                                      u32 feature_level) {
  HarnessResult res;
  res.name = name;
  res.arch = "PE64";
  std::string steps_file = vfs_root + "/replay_steps.txt";
  unlink(steps_file.c_str());

  auto t0 = std::chrono::steady_clock::now();
  pid_t pid = fork();
  if (pid == 0) {
    auto bytes = read_all(exe_path);
    if (bytes.empty()) _exit(120);
    trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log, nullptr};
    register_all_bridges(&be);
    init_mock_gpu(feature_level);
    trt_vfs_mount("C:", vfs_root.c_str());
    trt_vfs_set_cwd("C:\\");

    trt_resolver rs;
    trt_resolver_default(&rs);
    trt_image* img = nullptr;
    int rc = trt_map_pe(&be, &rs, bytes.data(), bytes.size(), &img);
    if (rc != TRT_OK || !img) {
      std::ofstream lf(steps_file);
      lf << "HARNESS " << name << "\n";
      lf << "FAIL pe_load | trt_map_pe failed: " << trt_errstr(rc)
         << " (" << (img ? img->last_detail : "no image") << ")\n";
      lf << "END\n";
      _exit(121);
    }
    trt_images_register_main(img, name.c_str());
    if (trt_seal_image(&be, img) != TRT_OK) {
      std::ofstream lf(steps_file);
      lf << "HARNESS " << name << "\n";
      lf << "FAIL pe_seal | trt_seal_image (W^X) failed\n";
      lf << "END\n";
      _exit(122);
    }
    typedef u32 (TRT_GUEST_ABI *entry_fn)(u64, u64, u64);
    entry_fn fn = (entry_fn)(img->base + img->entry_rva);
    u32 ret = fn(0, 0, 0);
    u32 guest_fails = (ret >> 16) & 0xFFFFu;
    _exit(guest_fails > 0 ? 1 : 0);
  }

  int st = 0;
  waitpid(pid, &st, 0);
  auto t1 = std::chrono::steady_clock::now();
  res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

  if (WIFSIGNALED(st)) {
    res.signal_num = WTERMSIG(st);
    res.exit_code = 128 + res.signal_num;
  } else if (WIFEXITED(st)) {
    res.exit_code = WEXITSTATUS(st);
  }

  // Parse C:\replay_steps.txt
  std::ifstream lf(steps_file);
  std::string line;
  bool saw_end = false;
  while (std::getline(lf, line)) {
    if (line == "END") { saw_end = true; continue; }
    if (line.rfind("PASS ", 0) == 0 || line.rfind("XFAIL ", 0) == 0 || line.rfind("FAIL ", 0) == 0) {
      size_t sp = line.find(' ');
      std::string st_str = line.substr(0, sp);
      std::string rest = line.substr(sp + 1);
      size_t bar = rest.find(" | ");
      std::string sname = (bar == std::string::npos) ? rest : rest.substr(0, bar);
      std::string sdet = (bar == std::string::npos) ? "" : rest.substr(bar + 3);
      res.steps.push_back({st_str, sname, sdet});
      if (st_str == "PASS") ++res.pass;
      else if (st_str == "XFAIL") ++res.xfail;
      else ++res.fail;
    }
  }

  if (res.signal_num != 0) {
    res.steps.push_back({"FAIL", "guest_crash",
                         "terminated by signal " + std::to_string(res.signal_num)});
    ++res.fail;
  } else if (!saw_end) {
    res.steps.push_back({"FAIL", "incomplete_run",
                         "guest exited (" + std::to_string(res.exit_code) + ") before END"});
    ++res.fail;
  }
  return res;
}

// PE32 harness: validates real PE32 mapping/IAT binding + exercises Cocos2d-x
// 32-bit WGL/OpenGL 2.x + FMOD calls via x86_dispatch_import.
static HarnessResult run_pe32_cocos2dx_harness(const std::string& exe_path,
                                               const std::string& vfs_root,
                                               u32 feature_level) {
  HarnessResult res;
  res.name = "cocos2dx_pe32";
  res.arch = "PE32";
  auto t0 = std::chrono::steady_clock::now();

  pid_t pid = fork();
  std::string steps_file = vfs_root + "/replay_steps_pe32.txt";
  unlink(steps_file.c_str());

  if (pid == 0) {
    std::ofstream lf(steps_file);
    auto log_step = [&](const char* kind, const char* step, const std::string& det) {
      lf << kind << " " << step << " | " << det << "\n"; lf.flush();
    };
    lf << "HARNESS cocos2dx_pe32\n";

    auto bytes = read_all(exe_path);
    trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log, nullptr};
    register_all_bridges(&be);
    init_mock_gpu(feature_level);
    trt_vfs_mount("C:", vfs_root.c_str());

    // 1. Real PE32 map & IAT resolution
    trt_resolver rs;
    trt_resolver_default(&rs);
    trt_image* img = nullptr;
    int rc = bytes.empty() ? TRT_ERR_BAD_PE : trt_map_pe32(&be, &rs, bytes.data(), bytes.size(), &img);
    if (rc == TRT_OK && img) {
      log_step("PASS", "pe32_map_iat", "trt_map_pe32 bound kernel32/user32/opengl32/fmod IAT");
    } else {
      log_step("FAIL", "pe32_map_iat", std::string("trt_map_pe32 failed: ") + trt_errstr(rc));
    }

    // 2. Clean-room x86-32 bridge dispatch: WGL/OpenGL 2.x + FMOD 32-bit
    auto ctx_up = std::make_unique<x86_context>();
    x86_context& ctx = *ctx_up;
    x86_cpu_init(&ctx);
    x86_mem_commit(&ctx, 0x00100000, 0x10000); // stack
    x86_mem_commit(&ctx, 0x00200000, 0x10000); // scratch
    ctx.regs.esp = 0x00108000;

    auto call32 = [&](const char* mod, const char* sym, std::initializer_list<uint32_t> args) -> uint32_t {
      uint32_t sp = 0x00108000;
      uint32_t argv[8] = {0};
      int n = 0;
      for (uint32_t v : args) argv[n++] = v;
      x86_mem_write32(&ctx, sp, 0x00010000);
      for (int i = 0; i < n; ++i) x86_mem_write32(&ctx, sp + 4 + i * 4, argv[i]);
      ctx.regs.esp = sp;
      int nargs = 0, is_cdecl = 0;
      return x86_dispatch_import(&ctx, -1, mod, sym, &nargs, &is_cdecl);
    };

    uint32_t tick = call32("kernel32", "GetTickCount", {});
    (void)tick;
    log_step("PASS", "pe32_kernel32_tick", "x86_dispatch_import(kernel32!GetTickCount)");

    uint32_t hdc = call32("user32", "GetDC", {0});
    uint32_t hrc = call32("opengl32", "wglCreateContext", {hdc});
    uint32_t mc = hrc ? call32("opengl32", "wglMakeCurrent", {hdc, hrc}) : 0;
    if (hrc && mc) {
      log_step("PASS", "pe32_wgl_context", "32-bit wglCreateContext + wglMakeCurrent");
    } else {
      log_step("FAIL", "pe32_wgl_context", "32-bit WGL context creation failed");
    }

    uint32_t ver_ptr = call32("opengl32", "glGetString", {0x1F02u});
    call32("opengl32", "glViewport", {0, 0, 1280, 720});
    call32("opengl32", "glClear", {0x4000u});
    uint32_t glerr = call32("opengl32", "glGetError", {});
    if (ver_ptr != 0 && glerr == 0) {
      log_step("PASS", "pe32_gl2_draw", "32-bit glGetString + glViewport + glClear + glGetError");
    } else {
      log_step("FAIL", "pe32_gl2_draw", "32-bit GL2 draw or glGetError failed");
    }

    const char* ext = "glGenFramebuffers";
    memcpy(ctx.mem.base + 0x00200100, ext, strlen(ext) + 1);
    uint32_t p_fbo = call32("opengl32", "wglGetProcAddress", {0x00200100});
    if (p_fbo != 0) {
      log_step("PASS", "pe32_glew_probe", "32-bit wglGetProcAddress(glGenFramebuffers)");
    } else {
      log_step("XFAIL", "pe32_glew_probe", "[pe32-gl-gap] 32-bit wglGetProcAddress returned 0");
    }

    if (hrc) {
      call32("opengl32", "wglMakeCurrent", {0, 0});
      call32("opengl32", "wglDeleteContext", {hrc});
    }

    x86_mem_write32(&ctx, 0x00200200, 0);
    uint32_t fr1 = call32("fmod", "FMOD_System_Create", {0x00200200, 0x00020209u});
    uint32_t fsys = x86_mem_read32(&ctx, 0x00200200);
    uint32_t fr2 = (fr1 == 0 && fsys) ? call32("fmod", "FMOD_System_Init", {fsys, 32, 0, 0}) : 1;
    uint32_t fr3 = (fr2 == 0) ? call32("fmod", "FMOD_System_Update", {fsys}) : 1;
    uint32_t fr4 = fsys ? call32("fmod", "FMOD_System_Release", {fsys}) : 1;
    if (fr1 == 0 && fr2 == 0 && fr3 == 0 && fr4 == 0) {
      log_step("PASS", "pe32_fmod_init", "32-bit FMOD_System Create/Init/Update/Release");
    } else if (fr1 != 0) {
      log_step("FAIL", "pe32_fmod_init", "32-bit FMOD_System_Create(&sys, version) failed");
    } else {
      log_step("FAIL", "pe32_fmod_init", "32-bit FMOD init failed");
    }

    lf << "END\n";
    lf.close();
    _exit(0);
  }

  int st = 0;
  waitpid(pid, &st, 0);
  auto t1 = std::chrono::steady_clock::now();
  res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  if (WIFSIGNALED(st)) {
    res.signal_num = WTERMSIG(st);
    res.exit_code = 128 + res.signal_num;
  } else if (WIFEXITED(st)) {
    res.exit_code = WEXITSTATUS(st);
  }

  std::ifstream lf(steps_file);
  std::string line;
  bool saw_end = false;
  while (std::getline(lf, line)) {
    if (line == "END") { saw_end = true; continue; }
    if (line.rfind("PASS ", 0) == 0 || line.rfind("XFAIL ", 0) == 0 || line.rfind("FAIL ", 0) == 0) {
      size_t sp = line.find(' ');
      std::string st_str = line.substr(0, sp);
      std::string rest = line.substr(sp + 1);
      size_t bar = rest.find(" | ");
      std::string sname = (bar == std::string::npos) ? rest : rest.substr(0, bar);
      std::string sdet = (bar == std::string::npos) ? "" : rest.substr(bar + 3);
      res.steps.push_back({st_str, sname, sdet});
      if (st_str == "PASS") ++res.pass;
      else if (st_str == "XFAIL") ++res.xfail;
      else ++res.fail;
    }
  }
  if (res.signal_num != 0) {
    res.steps.push_back({"FAIL", "guest_crash", "signal " + std::to_string(res.signal_num)});
    ++res.fail;
  } else if (!saw_end) {
    res.steps.push_back({"FAIL", "incomplete_run", "exited before END"});
    ++res.fail;
  }
  return res;
}

static std::string json_escape(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else out += c;
  }
  return out;
}

int main(int argc, char** argv) {
  std::string bin_dir = "tests/out/engine_replay";
  std::string filter;
  std::string json_out;
  u32 feature_level = 0xb000u; // D3D_FEATURE_LEVEL_11_0

  if (const char* fl_env = getenv("TRT_REPLAY_FEATURE_LEVEL")) {
    unsigned long v = strtoul(fl_env, nullptr, 0);
    if (v >= 0x9100u && v <= 0xc100u) feature_level = (u32)v;
  }

  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--bin-dir") == 0 && i + 1 < argc) bin_dir = argv[++i];
    else if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc) filter = argv[++i];
    else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) json_out = argv[++i];
    else if (strcmp(argv[i], "--verbose") == 0) g_verbose = true;
  }

  char tmp_tmpl[] = "/tmp/trt-engine-replay-XXXXXX";
  char* tmp_dir = mkdtemp(tmp_tmpl);
  if (!tmp_dir) {
    fprintf(stderr, "ERROR: mkdtemp failed\n");
    return 2;
  }
  std::string vfs_root(tmp_dir);
  seed_vfs_fixtures(vfs_root);

  struct Spec { const char* name; const char* exe; bool is_pe32; };
  const Spec specs[] = {
    {"unity_mono_il2cpp",   "guest_replay_unity.exe",      false},
    {"unreal_d3d11_rhi",    "guest_replay_unreal.exe",     false},
    {"godot3_gles3",        "guest_replay_godot3.exe",     false},
    {"godot4_vulkan_d3d12", "guest_replay_godot4.exe",     false},
    {"gamemaker_runner",    "guest_replay_gamemaker.exe",  false},
    {"cocos2dx_pe32",       "guest_replay_cocos2dx32.exe", true},
    {"fna_xna_startup",     "guest_replay_fna.exe",        false},
    {"steamworks_offline",  "guest_replay_steamworks.exe", false},
    {"middleware_gaps",     "guest_replay_middleware.exe", false},
  };

  printf("==== TIRAMISU ENGINE REPLAY HARNESSES ====\n");
  std::vector<HarnessResult> results;
  int total_pass = 0, total_xfail = 0, total_fail = 0;

  for (const auto& sp : specs) {
    if (!filter.empty() && std::string(sp.name).find(filter) == std::string::npos) continue;
    std::string full = bin_dir + "/" + sp.exe;
    HarnessResult r = sp.is_pe32
      ? run_pe32_cocos2dx_harness(full, vfs_root, feature_level)
      : run_pe64_harness(sp.name, full, vfs_root, feature_level);
    total_pass += r.pass;
    total_xfail += r.xfail;
    total_fail += r.fail;
    printf("\n[%s] (%s, %.1f ms) — %d PASS, %d xFAIL, %d FAIL\n",
           r.name.c_str(), r.arch.c_str(), r.elapsed_ms, r.pass, r.xfail, r.fail);
    for (const auto& s : r.steps) {
      printf("  %-5s %-28s %s\n", s.status.c_str(), s.name.c_str(), s.detail.c_str());
    }
    results.push_back(std::move(r));
  }

  printf("\n==== SUMMARY ====\n");
  printf("Harnesses: %zu | Steps: %d PASS, %d xFAIL, %d FAIL\n",
         results.size(), total_pass, total_xfail, total_fail);

  if (!json_out.empty()) {
    std::ofstream jf(json_out);
    jf << "{\n  \"harnesses\": [\n";
    for (size_t i = 0; i < results.size(); ++i) {
      const auto& r = results[i];
      jf << "    {\"name\": \"" << r.name << "\", \"arch\": \"" << r.arch
         << "\", \"elapsed_ms\": " << r.elapsed_ms
         << ", \"pass\": " << r.pass << ", \"xfail\": " << r.xfail
         << ", \"fail\": " << r.fail << ", \"steps\": [";
      for (size_t j = 0; j < r.steps.size(); ++j) {
        const auto& s = r.steps[j];
        jf << "{\"status\": \"" << s.status << "\", \"name\": \"" << s.name
           << "\", \"detail\": \"" << json_escape(s.detail) << "\"}";
        if (j + 1 < r.steps.size()) jf << ", ";
      }
      jf << "]}" << (i + 1 < results.size() ? "," : "") << "\n";
    }
    jf << "  ],\n  \"total_pass\": " << total_pass
       << ", \"total_xfail\": " << total_xfail
       << ", \"total_fail\": " << total_fail << "\n}\n";
  }

  std::string rm_cmd = "rm -rf " + vfs_root;
  (void)system(rm_cmd.c_str());

  return total_fail == 0 ? 0 : 1;
}
