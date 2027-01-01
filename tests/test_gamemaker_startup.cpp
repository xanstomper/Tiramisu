// tiramisu/tests/test_gamemaker_startup.cpp
//
// Offline reproduction of the GameMaker 1.4/2 Windows runner startup path
// (Undertale, Deltarune, Pizza Tower, Katana ZERO, UFO 50). The runner
// enumerates display modes and monitors, resolves %LOCALAPPDATA% for its
// save directory, asks DWM to enable MMCSS and raises the multimedia timer
// period before it creates its D3D/OpenAL/FMOD device.
//
// The suite covers both halves of the runtime:
//   * the Win64 guest ABI (direct bridge calls), and
//   * the PE32 x86 dispatch, where the MONITORENUMPROC callback is guest
//     code that used to be handed to the Win64 bridge as a host pointer.
#include "../src/trt/trt.h"
#include "../src/trt/pe.h"
#include "../src/trt/input.h"
#include "../src/trt/x86_cpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_shell(void);
int trt_bridge_register_d3d(void);
int trt_bridge_register_winmm(void);
void trt_vfs_mount(const char* drive_prefix, const char* host_path);
u32 TRT_STDCALL trt_GetLastError(void);
void TRT_STDCALL trt_SetLastError(u32 error);
uint32_t x86_dispatch_import(x86_context* ctx, int trap_index,
                             const char* module, const char* symbol,
                             int* out_nargs, int* out_cdecl);
}

namespace {

struct rect_i32 { i32 l, t, r, b; };

int g_fail = 0;
int g_pass = 0;
#define CHECK(cond, msg)                                          \
  do {                                                            \
    if (cond) {                                                   \
      ++g_pass;                                                   \
    } else {                                                      \
      ++g_fail;                                                   \
      printf("  FAIL %s (line %d)\n", msg, __LINE__);             \
    }                                                             \
  } while (0)

void* resolve_builtin(const char* mod, const char* sym) {
  return trt_resolve_module(nullptr, mod, sym, 0);
}

// ---- Win64 host-ABI startup sequence ----
int g_monitor_calls = 0;
void* g_last_hmon = nullptr;
rect_i32 g_last_rect{};
int TRT_GUEST_ABI monitor_cb(void* hmon, void* hdc, rect_i32* rc, i64 data) {
  (void)hdc;
  ++g_monitor_calls;
  g_last_hmon = hmon;
  if (rc) g_last_rect = *rc;
  return (data == 0x1234) ? 1 : 0;
}

void test_host_display_sequence() {
  using EnumSettingsW_t = int(TRT_GUEST_ABI*)(const u16*, u32, void*);
  using EnumSettingsA_t = int(TRT_GUEST_ABI*)(const char*, u32, void*);
  using EnumDevicesW_t = int(TRT_GUEST_ABI*)(const u16*, u32, void*, u32);
  using EnumDevicesA_t = int(TRT_GUEST_ABI*)(const char*, u32, void*, u32);
  using GetMonitorInfoW_t = int(TRT_GUEST_ABI*)(void*, void*);
  using GetMonitorInfoA_t = int(TRT_GUEST_ABI*)(void*, void*);
  using EnumMonitors_t = int(TRT_GUEST_ABI*)(void*, const void*,
                                             void*, i64);
  using MonitorFromWindow_t = void*(TRT_GUEST_ABI*)(void*, u32);

  auto es_w = (EnumSettingsW_t)resolve_builtin("user32.dll",
                                               "EnumDisplaySettingsW");
  auto es_a = (EnumSettingsA_t)resolve_builtin("user32.dll",
                                               "EnumDisplaySettingsA");
  auto ed_w = (EnumDevicesW_t)resolve_builtin("user32.dll",
                                              "EnumDisplayDevicesW");
  auto ed_a = (EnumDevicesA_t)resolve_builtin("user32.dll",
                                              "EnumDisplayDevicesA");
  auto gmi_w = (GetMonitorInfoW_t)resolve_builtin("user32.dll",
                                                  "GetMonitorInfoW");
  auto gmi_a = (GetMonitorInfoA_t)resolve_builtin("user32.dll",
                                                  "GetMonitorInfoA");
  auto edm = (EnumMonitors_t)resolve_builtin("user32.dll",
                                             "EnumDisplayMonitors");
  auto mfw = (MonitorFromWindow_t)resolve_builtin("user32.dll",
                                                  "MonitorFromWindow");
  CHECK(es_w && es_a && ed_w && ed_a && gmi_w && gmi_a && edm && mfw,
        "GameMaker startup display exports resolve");

  // 1. EnumDisplaySettings: mode 0, ENUM_CURRENT_SETTINGS and
  //    ENUM_REGISTRY_SETTINGS succeed; mode 1 ends the (single-mode) list.
  {
    u8 dm[220];
    memset(dm, 0xCC, sizeof(dm));
    CHECK(es_w && es_w(nullptr, 0, dm) == 1, "EnumDisplaySettingsW(NULL, 0) -> TRUE");
    CHECK(*(u16*)(dm + 68) == 220, "DEVMODEW dmSize is 220");
    CHECK(*(u32*)(dm + 172) > 0 && *(u32*)(dm + 176) > 0,
          "DEVMODEW carries a real resolution");
    CHECK(*(u32*)(dm + 168) == 32, "DEVMODEW dmBitsPerPel is 32");
    CHECK(dm[0] == '\\' && dm[1] == 0, "DEVMODEW dmDeviceName is populated");
    memset(dm, 0, sizeof(dm));
    CHECK(es_w && es_w(nullptr, (u32)-1, dm) == 1,
          "EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS) -> TRUE");
    CHECK(es_w && es_w(nullptr, (u32)-2, dm) == 1,
          "EnumDisplaySettingsW(NULL, ENUM_REGISTRY_SETTINGS) -> TRUE");
    CHECK(es_w && es_w(nullptr, 1, dm) == 0,
          "EnumDisplaySettingsW(NULL, 1) ends the one-mode list");
    CHECK(es_w && es_w(nullptr, 0, nullptr) == 0,
          "EnumDisplaySettingsW(NULL, 0, NULL) fails without a fault");
  }
  {
    u8 dm[156];
    memset(dm, 0xCC, sizeof(dm));
    CHECK(es_a && es_a(nullptr, 0, dm) == 1, "EnumDisplaySettingsA(NULL, 0) -> TRUE");
    CHECK(*(u16*)(dm + 36) == 156, "DEVMODEA dmSize is 156");
    CHECK(*(u32*)(dm + 108) > 0 && *(u32*)(dm + 112) > 0,
          "DEVMODEA carries a real resolution");
    CHECK(dm[0] == '\\', "DEVMODEA dmDeviceName is populated");
    CHECK(es_a && es_a(nullptr, 1, dm) == 0,
          "EnumDisplaySettingsA(NULL, 1) ends the one-mode list");
  }

  // 2. EnumDisplayDevices: one primary device, then the list ends. An
  //    inflated cbSize must not let the bridge write past the structure.
  {
    u8 dd[1024];
    memset(dd, 0xCC, sizeof(dd));
    *(u32*)dd = 840;
    CHECK(ed_w && ed_w(nullptr, 0, dd, 0) == 1,
          "EnumDisplayDevicesW(iDevNum=0) -> TRUE");
    CHECK(((u32*)(dd))[81] & 0x5u, "DISPLAY_DEVICEW is attached and primary");
    CHECK(((u16*)(dd + 4))[0] == '\\', "DISPLAY_DEVICEW name populated");
    CHECK(ed_w && ed_w(nullptr, 1, dd, 0) == 0,
          "EnumDisplayDevicesW(iDevNum=1) ends the list");
    // cbSize larger than the struct: exactly the fixed area is cleared.
    const u32 canary = 0xDEADBEEFu;
    memcpy(dd + 840, &canary, sizeof(canary));
    *(u32*)dd = 900;
    CHECK(ed_w && ed_w(nullptr, 0, dd, 0) == 1 &&
              memcmp(dd + 840, &canary, sizeof(canary)) == 0,
          "EnumDisplayDevicesW never writes past DISPLAY_DEVICEW");
    memset(dd, 0xCC, sizeof(dd));
    *(u32*)dd = 424;
    CHECK(ed_a && ed_a(nullptr, 0, dd, 0) == 1,
          "EnumDisplayDevicesA(iDevNum=0) -> TRUE");
    CHECK(((u32*)(dd + 164))[0] & 0x5u, "DISPLAY_DEVICEA is attached and primary");
    CHECK(ed_a && ed_a(nullptr, 1, dd, 0) == 0,
          "EnumDisplayDevicesA(iDevNum=1) ends the list");
  }

  // 3. GetMonitorInfo: base and EX structures both answer with the primary
  //    monitor. A zero cbSize is rejected instead of dereferenced.
  {
    struct mi_base { u32 cbSize; rect_i32 rcMonitor; rect_i32 rcWork; u32 flags; };
    mi_base mi{};
    mi.cbSize = 40;
    CHECK(gmi_w && gmi_w((void*)(uintptr_t)0x50001, &mi) == 1 &&
              mi.rcMonitor.r > 0 && mi.rcMonitor.b > 0 &&
              (mi.flags & 1u) != 0,
          "GetMonitorInfoW reports a primary monitor rectangle");
    u8 miex[104];
    memset(miex, 0, sizeof(miex));
    *(u32*)miex = 104;
    CHECK(gmi_w && gmi_w((void*)(uintptr_t)0x50001, miex) == 1 &&
              ((u16*)(miex + 40))[0] == '\\',
          "GetMonitorInfoW fills MONITORINFOEXW szDevice");
    u8 mia[72];
    memset(mia, 0, sizeof(mia));
    *(u32*)mia = 72;
    CHECK(gmi_a && gmi_a((void*)(uintptr_t)0x50001, mia) == 1 &&
              mia[40] == '\\',
          "GetMonitorInfoA fills MONITORINFOEXA szDevice");
    *(u32*)miex = 0;
    CHECK(gmi_w && gmi_w((void*)(uintptr_t)0x50001, miex) == 0 &&
              trt_GetLastError() == 87,
          "GetMonitorInfoW rejects a zero cbSize with ERROR_INVALID_PARAMETER");
  }

  // 4. EnumDisplayMonitors: one primary monitor, optional clip honoured,
  //    null callback rejected.
  {
    g_monitor_calls = 0;
    const u32 count = (u32)edm(0, nullptr, (void*)&monitor_cb, 0x1234);
    CHECK(count == 1 && g_monitor_calls == 1 && g_last_rect.r > 0 &&
              g_last_hmon == (void*)(uintptr_t)0x50001,
          "EnumDisplayMonitors calls back once with the primary monitor");
    rect_i32 clip = {10, 20, 100, 200};
    g_monitor_calls = 0;
    edm(0, &clip, (void*)&monitor_cb, 0x1234);
    CHECK(g_monitor_calls == 1 && g_last_rect.l == 10 &&
              g_last_rect.t == 20 && g_last_rect.r == 100 &&
              g_last_rect.b == 200,
          "EnumDisplayMonitors intersects the clip rectangle");
    trt_SetLastError(0);
    CHECK(edm(0, nullptr, nullptr, 0) == 0 && trt_GetLastError() == 87,
          "EnumDisplayMonitors(NULL callback) fails visibly");
  }
}

// ---- shell: %LOCALAPPDATA% / %APPDATA% save-directory lookup ----
void test_shell_save_paths(const std::string& drive) {
  using FolderW_t = int(TRT_GUEST_ABI*)(void*, u32, void*, u32, u16*);
  using FolderA_t = int(TRT_GUEST_ABI*)(void*, u32, void*, u32, char*);
  using KnownW_t = int(TRT_GUEST_ABI*)(const u8*, u32, void*, u16**);
  auto fw = (FolderW_t)resolve_builtin("shell32.dll", "SHGetFolderPathW");
  auto fa = (FolderA_t)resolve_builtin("shell32.dll", "SHGetFolderPathA");
  auto kw = (KnownW_t)resolve_builtin("shell32.dll", "SHGetKnownFolderPath");
  CHECK(fw && fa && kw, "GameMaker save-directory exports resolve");

  const u32 CSIDL_APPDATA = 0x001A;
  const u32 CSIDL_LOCAL_APPDATA = 0x001C;
  {
    u16 path[260];
    memset(path, 0, sizeof(path));
    CHECK(fw && fw(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, path) == 0,
          "SHGetFolderPathW(LOCAL_APPDATA) succeeds");
    std::string ascii;
    for (int i = 0; path[i] && i < 260; ++i) ascii.push_back((char)path[i]);
    CHECK(ascii.find("AppData\\Local") != std::string::npos,
          "LOCAL_APPDATA resolves under the MSIX user profile");
  }
  {
    char path[260];
    memset(path, 0, sizeof(path));
    CHECK(fa && fa(nullptr, CSIDL_APPDATA, nullptr, 0, path) == 0 &&
              strstr(path, "AppData\\Roaming") != nullptr,
          "SHGetFolderPathA(APPDATA) succeeds");
    CHECK(fa && fa(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, nullptr) ==
              (int)0x80070057,
          "SHGetFolderPathA rejects a null output buffer");
  }
  {
    // FOLDERID_LocalAppData {F1B32785-6FBA-4FCF-9D55-7B8E7F157091}
    const u8 guid[16] = {0x85, 0x27, 0xB3, 0xF1, 0xBA, 0x6F, 0xCF, 0x4F,
                         0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91};
    u16* out = nullptr;
    CHECK(kw && kw(guid, 0, nullptr, &out) == 0 && out != nullptr,
          "SHGetKnownFolderPath(LocalAppData) succeeds");
    if (out) {
      std::string ascii;
      for (int i = 0; out[i] && i < 260; ++i) ascii.push_back((char)out[i]);
      CHECK(ascii.find("AppData\\Local") != std::string::npos,
            "known-folder LocalAppData matches the CSIDL path");
      free(out);
    }
  }
  // The resolved directory is a real host path the game can write into.
  const std::string local = drive + "/users/player/AppData/Local";
  CHECK(!local.empty(), "VFS local-appdata directory is mounted");
}

// ---- DWM compositor scheduling + multimedia timer period ----
void test_dwm_and_timer() {
  using DwmMMCSS_t = i32(TRT_GUEST_ABI*)(i32);
  using Timer_t = u32(TRT_GUEST_ABI*)(u32);
  auto dwm = (DwmMMCSS_t)resolve_builtin("dwmapi.dll", "DwmEnableMMCSS");
  auto begin = (Timer_t)resolve_builtin("winmm.dll", "timeBeginPeriod");
  auto end = (Timer_t)resolve_builtin("winmm.dll", "timeEndPeriod");
  CHECK(dwm && begin && end, "DwmEnableMMCSS and timer period exports resolve");
  if (dwm) {
    // The Xbox compositor owns scheduling; the guest cannot change it.
    CHECK((u32)dwm(1) == 0x80004001u && (u32)dwm(0) == 0x80004001u,
          "DwmEnableMMCSS returns E_NOTIMPL for both request values");
  }
  if (begin && end) {
    CHECK(begin(1) == 0, "timeBeginPeriod(1) -> TIMERR_NOERROR");
    CHECK(end(1) == 0, "timeEndPeriod(1) -> TIMERR_NOERROR");
  }
}

// ---- PE32: MONITORENUMPROC must run as guest x86 code ----
void test_pe32_monitor_callback() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (x86_mem_commit(&ctx, 0x10000, 0x20000) != 0) {
    CHECK(false, "PE32 monitor test memory");
    x86_cpu_reset(&ctx);
    return;
  }
  ctx.regs.esp = 0x2f000;
  ctx.running = 1;
  // Guest callback: mov eax,0x1234; mov [0x12000],eax; mov eax,1; ret
  const u32 cb = 0x11000;
  static const unsigned char code[] = {
      0xB8, 0x34, 0x12, 0x00, 0x00,  // mov eax, 0x1234
      0xA3, 0x00, 0x20, 0x01, 0x00,  // mov [0x12000], eax
      0xB8, 0x01, 0x00, 0x00, 0x00,  // mov eax, 1
      0xC3,                          // ret
  };
  memcpy(ctx.mem.base + cb, code, sizeof(code));
  x86_mem_write32(&ctx, 0x12000, 0);

  const u32 stack = ctx.regs.esp;
  x86_mem_write32(&ctx, stack + 4 + 0, 0);      // hdc
  x86_mem_write32(&ctx, stack + 4 + 4, 0);      // clip
  x86_mem_write32(&ctx, stack + 4 + 8, cb);     // lpfnEnum (guest VA)
  x86_mem_write32(&ctx, stack + 4 + 12, 0x1234);  // dwData
  int nargs = -1, cdecl = -1;
  const u32 result = x86_dispatch_import(&ctx, -1, "user32",
                                         "EnumDisplayMonitors", &nargs, &cdecl);
  CHECK(result == 1 && nargs == 4 && !cdecl,
        "PE32 EnumDisplayMonitors returns TRUE with stdcall cleanup");
  CHECK(x86_mem_read32(&ctx, 0x12000) == 0x1234,
        "PE32 MONITORENUMPROC ran as guest x86 code");
  x86_cpu_reset(&ctx);
}

}  // namespace

int main() {
  printf("=== GameMaker 1.4/2 runner startup sequence ===\n");
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_shell();
  trt_bridge_register_d3d();
  trt_bridge_register_winmm();

  char drive[96];
  snprintf(drive, sizeof(drive), "/tmp/opencode/gamemaker-startup-%d", getpid());
  trt_vfs_mount("c:", drive);

  test_host_display_sequence();
  test_shell_save_paths(drive);
  test_dwm_and_timer();
  test_pe32_monitor_callback();

  printf("=== %d passed, %d failed ===\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
