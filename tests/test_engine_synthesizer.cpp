// tiramisu/tests/test_engine_synthesizer.cpp
// Verification of the Autonomous Engine Synthesizer & Dynamic API Synthesizer.
#include "../src/trt/engine_synthesizer.h"
#include "../src/trt/needs_live.h"
#include "../src/host/steam_install.h"
#include "../src/trt/bridge_opengl32.h"
#include "../src/trt/dynamic_api.h"
#include "../src/trt/thunk.h"
#include "../src/trt/trt.h"
#include "../src/trt/pe.h"
#include "../src/trt/images.h"
#include "../src/trt/bridge_sys_extras.h"
#include "../src/trt/input.h"
#include "../src/trt/x86_cpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fstream>
#include <filesystem>
#include <algorithm>

#define CHECK(cond, msg) \
  do { \
    if (!(cond)) { \
      fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
      exit(1); \
    } else { \
      printf("  PASS: %s\n", msg); \
    } \
  } while (0)

extern "C" {
void* TRT_STDCALL trt_GetProcAddress(void* handle, const char* name);
u32 TRT_STDCALL trt_GetLastError();
u32 TRT_STDCALL trt_MsgWaitForMultipleObjects(u32 count, const u64* handles, int wait_all, u32 ms, u32 mask);
u32 TRT_STDCALL trt_MsgWaitForMultipleObjectsEx(u32 count, const u64* handles, u32 ms, u32 mask, u32 flags);
void* TRT_STDCALL trt_CreateWindowExW(u32 exstyle, const u16* cls, const u16* title, u32 style, int x, int y, int w, int h, void* parent, void* menu, void* inst, void* param);
uint32_t x86_dispatch_import(x86_context* ctx, int trap_index, const char* module,
                             const char* symbol, int* out_nargs, int* out_cdecl);
}

namespace {

void* test_alloc(size_t bytes, u64 preferred_base) {
  void* p = mmap(preferred_base ? (void*)(uintptr_t)preferred_base : nullptr,
                 bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return (p == MAP_FAILED) ? nullptr : p;
}

int test_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(page - 1);
  return mprotect((void*)b, len, p);
}

void test_release(void* base, size_t bytes) {
  munmap(base, bytes);
}

void make_fake_file(const std::string& path, const std::string& content) {
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return;
  fwrite(content.data(), 1, content.size(), f);
  fclose(f);
}

// Builds a minimal but structurally real PE whose import directory names the
// given modules, so the scanner is exercised on actual import tables rather
// than on file names.
void make_pe_with_imports(const std::string& path, uint16_t magic,
                          const std::vector<std::string>& modules,
                          uint32_t raw_ptr = 0x400,
                          const char* delay_module = nullptr) {
  const bool pe32 = (magic == 0x10b);
  const uint32_t name_rva = 0x1050;
  std::vector<unsigned char> buf(0x600, 0);

  buf[0] = 'M';
  buf[1] = 'Z';
  const uint32_t e_lfanew = 0x80;
  memcpy(&buf[0x3C], &e_lfanew, 4);

  buf[e_lfanew] = 'P';
  buf[e_lfanew + 1] = 'E';

  const uint16_t machine = pe32 ? TRT_PE_MACHINE_I386 : TRT_PE_MACHINE_X64;
  memcpy(&buf[e_lfanew + 4], &machine, 2);
  const uint16_t nsec = 1;
  const uint16_t opt_size = pe32 ? 224 : 240;
  memcpy(&buf[e_lfanew + 4 + 2], &nsec, 2);
  memcpy(&buf[e_lfanew + 4 + 16], &opt_size, 2);

  const size_t opt = e_lfanew + 24;
  memcpy(&buf[opt], &magic, 2);

  // data directory 1 = import table (RVA/size), at +96 (PE32) / +112 (PE64)
  const size_t dirs = opt + (pe32 ? 96 : 112);
  const uint32_t dir_count = 16;
  memcpy(&buf[dirs - 4], &dir_count, 4);
  const uint32_t imp_rva = 0x1000, imp_size = 3 * 20;
  memcpy(&buf[dirs + 1 * 8], &imp_rva, 4);
  memcpy(&buf[dirs + 1 * 8 + 4], &imp_size, 4);

  // one section mapping RVA 0x1000 -> file offset 0x400
  const size_t sec = opt + opt_size;
  memcpy(&buf[sec], ".idata", 6);
  const uint32_t vsize = 0x200, va = 0x1000, raw_size = 0x200;
  memcpy(&buf[sec + 8], &vsize, 4);
  memcpy(&buf[sec + 12], &va, 4);
  memcpy(&buf[sec + 16], &raw_size, 4);
  memcpy(&buf[sec + 20], &raw_ptr, 4);

  // import descriptors: module name RVAs advance by one 16-byte slot
  for (size_t i = 0; i < modules.size() && i < 8; ++i) {
    const size_t d = 0x400 + i * 20;
    const uint32_t n = (uint32_t)(name_rva + i * 16);
    memcpy(&buf[d + 12], &n, 4);
    const size_t noff = 0x400 + (n - va);
    if (noff + modules[i].size() + 1 < buf.size()) {
      memcpy(&buf[noff], modules[i].c_str(), modules[i].size());
    }
  }

  if (delay_module) {
    const uint32_t delay_rva = 0x1100;
    const uint32_t delay_size = 2 * sizeof(trt_delayload_descriptor);
    memcpy(&buf[dirs + TRT_PE_DIR_DELAY_IMPORT * 8], &delay_rva, 4);
    memcpy(&buf[dirs + TRT_PE_DIR_DELAY_IMPORT * 8 + 4], &delay_size, 4);
    trt_delayload_descriptor delay{};
    delay.attributes = 1;
    delay.name_rva = 0x1180;
    memcpy(&buf[0x500], &delay, sizeof(delay));
    CHECK(strlen(delay_module) < 0x80, "delay import fits in the fixture");
    memcpy(&buf[0x580], delay_module, strlen(delay_module));
  }

  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return;
  fwrite(buf.data(), 1, 0x400, f);
  if (fseek(f, raw_ptr, SEEK_SET) == 0)
    fwrite(buf.data() + 0x400, 1, buf.size() - 0x400, f);
  fclose(f);
}

void make_fake_pe(const std::string& path, uint16_t magic) {
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return;

  uint8_t buf[1024];
  memset(buf, 0, sizeof(buf));

  // DOS header
  buf[0] = 'M'; buf[1] = 'Z';
  uint32_t e_lfanew = 0x80;
  memcpy(buf + 0x3C, &e_lfanew, 4);

  // PE signature
  buf[e_lfanew] = 'P'; buf[e_lfanew + 1] = 'E';

  const uint16_t machine = magic == TRT_PE_OPT32_MAGIC ? TRT_PE_MACHINE_I386
                                                       : TRT_PE_MACHINE_X64;
  memcpy(buf + e_lfanew + 4, &machine, 2);
  const uint16_t opt_size = magic == TRT_PE_OPT32_MAGIC ? 224 : 240;
  memcpy(buf + e_lfanew + 4 + 16, &opt_size, 2);
  // Optional header starts at e_lfanew + 24
  memcpy(buf + e_lfanew + 24, &magic, 2);

  fwrite(buf, 1, sizeof(buf), f);
  fclose(f);
}

} // namespace

int main() {
  trt_backend be = {};
  be.alloc = test_alloc;
  be.protect = test_protect;
  be.release = test_release;
  be.log = [](const char* s) { printf("  [trt] %s\n", s); };
  trt_core_set_backend(&be);

  printf("== 1. Honest-Fail Return Values & Arity Deduction (R1) ==\n");
  {
    uint64_t h = trt_dynamic_deduce_return_val("kernel32.dll", "CreateCustomDevice");
    CHECK(h == 0, "CreateCustomDevice honest-fails NULL, no pseudo-handle");

    uint64_t b = trt_dynamic_deduce_return_val("user32.dll", "SetCustomFeatureEnabled");
    CHECK(b == 0, "SetCustomFeatureEnabled honest-fails FALSE (0)");

    uint64_t hr = trt_dynamic_deduce_return_val("d3d11.dll", "D3D11CustomCall");
    CHECK((uint32_t)hr == 0x80004001u, "D3D11CustomCall honest-fails E_NOTIMPL");

    uint64_t v = trt_dynamic_deduce_return_val("kernel32.dll", "GetVersionExW");
    CHECK(v == 0, "GetVersionExW honest-fails FALSE, no invented version");

    CHECK(trt_dynamic_honest_fail_return("kernel32.dll", "CreateFileW") == (uint64_t)-1,
          "CreateFileW honest-fails INVALID_HANDLE_VALUE");
    CHECK(trt_dynamic_honest_fail_return("ole32.dll", "CoCreateInstance") ==
              (uint64_t)(int64_t)(int32_t)0x80004001,
          "CoCreateInstance honest-fails E_NOTIMPL (no universal COM)");
    CHECK(trt_dynamic_honest_fail_return("dxgi.dll", "CreateDXGIFactory") ==
              (uint64_t)(int64_t)(int32_t)0x80004001,
          "CreateDXGIFactory honest-fails E_NOTIMPL, not NULL-handle success");
    CHECK(trt_dynamic_honest_fail_return("advapi32.dll", "RegOpenKeyExW") == 50,
          "RegOpenKeyExW honest-fails ERROR_NOT_SUPPORTED (50)");
    CHECK(trt_dynamic_honest_fail_return("ws2_32.dll", "WSAStartup") == 10093,
          "WSAStartup honest-fails WSANOTINITIALISED (10093)");
    CHECK(trt_dynamic_is_not_supported_module("EasyAntiCheat_x64.dll") == 1 &&
              trt_dynamic_is_not_supported_module("BEClient_x64.dll") == 1 &&
              trt_dynamic_is_not_supported_module("kernel32.dll") == 0,
          "anti-cheat modules are named NOT SUPPORTED, ordinary modules are not");

    int a1 = trt_dynamic_deduce_arg_count("kernel32.dll", "CloseHandle");
    CHECK(a1 == 1, "CloseHandle deduced arity 1");

    int a2 = trt_dynamic_deduce_arg_count("kernel32.dll", "GetProcAddress");
    CHECK(a2 == 2, "GetProcAddress deduced arity 2");

    int a7 = trt_dynamic_deduce_arg_count("kernel32.dll", "CreateFileW");
    CHECK(a7 == 7, "CreateFileW deduced arity 7");

    int a12 = trt_dynamic_deduce_arg_count("user32.dll", "CreateWindowExW");
    CHECK(a12 == 12, "CreateWindowExW deduced arity 12");
  }

  printf("== 2. Dynamic Thunk Synthesis & Invocation ==\n");
  {
    void* thunk = trt_dynamic_synthesize_api("mycustom.dll", "CreateMagicPortal", 0);
    CHECK(thunk != nullptr, "synthesized thunk is non-null");
    CHECK(trt_dynamic_is_synthesized("mycustom.dll", "CreateMagicPortal") == 1,
          "symbol marked as synthesized");

    // Call the thunk through a generic Win64 callable
    typedef uint64_t (TRT_STDCALL *portal_fn)(void);
    portal_fn pfn = (portal_fn)thunk;
    uint64_t res = pfn();
    CHECK(res == 0, "invoking honest-fail thunk returns NULL, not a pseudo-handle");
  }

  printf("== 2b. Dynamic lookup stays honest for missing exports ==\n");
  {
    CHECK(trt_resolve_module(nullptr, "mystery_middleware.dll", "MysteryInit", 0) == nullptr,
          "an unknown module lookup returns NULL (GetProcAddress contract)");

    trt_module_register("mystery_builtin.dll", TRT_ROUTE_BUILTIN, nullptr, 0);
    CHECK(trt_resolve_module(nullptr, "mystery_builtin.dll", "MissingExport", 0) == nullptr,
          "an unknown BUILTIN export lookup returns NULL");
  }

  printf("== 2c. Synthesized shims.txt is consumed by the loader ==\n");
  {
    std::string shim_dir = "tests/out/test_synth_shims";
    mkdir(shim_dir.c_str(), 0755);
    mkdir((shim_dir + "/.tiramisu").c_str(), 0755);
    make_fake_file(shim_dir + "/.tiramisu/shims.txt",
                   "# generated by engine synthesizer\nmycustom.dll:bridge_custom\n");
    trt_runtime_init(&be, shim_dir.c_str());
    CHECK(trt_module_route("mycustom.dll") == TRT_ROUTE_STUB,
          "module:bridge shim registers the module before load");
    void* shim = trt_resolve_module(nullptr, "mycustom.dll", "CreateMagicPortal", 0);
    CHECK(shim != nullptr, "a synthesized shim module binds instead of failing");
    CHECK(trt_dynamic_is_synthesized("mycustom.dll", "CreateMagicPortal") == 1,
          "the shim module is serviced by the dynamic synthesizer");
    const auto handle = trt_images_synthetic_handle("mycustom.dll");
    CHECK(handle && !trt_GetProcAddress(handle, "CreateMagicPortal") &&
              trt_GetLastError() == 127,
          "GetProcAddress fails a generated-only export and sets ERROR_PROC_NOT_FOUND");
    CHECK(!trt_runtime_export_resolver()->resolve(nullptr, "mycustom.dll",
                                                   "CreateMagicPortal", 0),
          "the forwarder resolver also refuses a generated-only export");

    const trt_named_fn exports[] = {{"#23", reinterpret_cast<void*>(&trt_stub_thunk)}};
    trt_module_register("ordinal_fixture.dll", TRT_ROUTE_BUILTIN, exports, 1);
    const auto ordinal_handle = trt_images_synthetic_handle("ordinal_fixture.dll");
    CHECK(trt_GetProcAddress(ordinal_handle, reinterpret_cast<const char*>(23)) ==
              reinterpret_cast<void*>(&trt_stub_thunk),
          "a registered export can be looked up by ordinal on a synthetic module");
  }

  printf("== 3. Autonomous Engine Introspection & Profile Synthesis ==\n");
  {
    std::string test_dir = "tests/out/test_synth_unity";
    mkdir("tests/out", 0755);
    mkdir(test_dir.c_str(), 0755);
    unlink((test_dir + "/steam_appid.txt").c_str());
    unlink((test_dir + "/steam_emu.ini").c_str());

    // Create Unity IL2CPP file signatures
    make_fake_pe(test_dir + "/Game.exe", 0x20b); // PE64
    make_fake_file(test_dir + "/UnityPlayer.dll", "fake unity player");
    make_fake_file(test_dir + "/GameAssembly.dll", "fake il2cpp assembly");
    make_fake_file(test_dir + "/steam_api64.dll", "fake steam");

    trt_engine_profile prof;
    bool ok = trt_synthesize_engine(test_dir.c_str(), nullptr, &prof);
    CHECK(ok, "engine synthesis succeeded for Unity IL2CPP game");
    CHECK(prof.engine_type == TRT_ENGINE_UNITY_IL2CPP, "classified as Unity IL2CPP");
    CHECK(prof.is_pe64 && !prof.is_pe32, "detected PE64 architecture");
    CHECK(prof.preferred_gfx == TRT_GFX_D3D11, "preferred graphics is D3D11");
    CHECK(prof.has_steam, "detected Steam API dependency");
    CHECK(prof.steam_appid == 0, "Steam integration does not invent an AppID");
    const std::string appid_file = test_dir + "/steam_appid.txt";
    CHECK(access(appid_file.c_str(), F_OK) != 0, "synthesis does not create an AppID file");
    make_fake_file(test_dir + "/steam_emu.ini", "AppId=123456\n");
    CHECK(trt_synthesize_engine(test_dir.c_str(), nullptr, &prof) && prof.steam_appid == 0,
          "emulator configuration cannot establish the Steam identity");
    make_fake_file(appid_file, "480\n");
    CHECK(trt_synthesize_engine(test_dir.c_str(), nullptr, &prof) && prof.steam_appid == 0,
          "legacy Spacewar placeholder does not authorize another title");
    make_fake_file(appid_file, "526870\r\n");
    CHECK(trt_synthesize_engine(test_dir.c_str(), nullptr, &prof) && prof.steam_appid == 526870,
          "explicit install metadata supplies the Steam AppID");
    unlink(appid_file.c_str());
    unlink((test_dir + "/steam_emu.ini").c_str());

    // Check that .tiramisu/profile.json was created
    FILE* pf = fopen((test_dir + "/.tiramisu/profile.json").c_str(), "r");
    CHECK(pf != nullptr, ".tiramisu/profile.json was auto-generated");
    if (pf) fclose(pf);

    // Verify command line arguments
    bool has_force_d3d11 = false;
    for (const auto& arg : prof.cmdline_args) {
      if (arg == "-force-d3d11") has_force_d3d11 = true;
    }
    CHECK(has_force_d3d11, "synthesized -force-d3d11 command line argument");
    CHECK(trt_autonomous_provision_runtime(&be, &prof) == 0,
          "autonomous runtime provisioning succeeds for the synthesized profile");
  }

  printf("== 4. Engine Synthesis on 32-bit GameMaker Game ==\n");
  {
    std::string gm_dir = "tests/out/test_synth_gm";
    mkdir(gm_dir.c_str(), 0755);

    make_fake_pe(gm_dir + "/RetroGame.exe", 0x10b); // PE32
    make_fake_file(gm_dir + "/data.win", "gamemaker bytecode data");
    make_fake_file(gm_dir + "/audiogroup1.dat", "audio data");

    trt_engine_profile prof;
    bool ok = trt_synthesize_engine(gm_dir.c_str(), nullptr, &prof);
    CHECK(ok, "engine synthesis succeeded for GameMaker game");
    CHECK(prof.engine_type == TRT_ENGINE_GAMEMAKER, "classified as GameMaker");
    CHECK(prof.is_pe32 && !prof.is_pe64, "detected 32-bit PE32 architecture");
  }

  printf("== 5. Real PE import-table scanning ==\n");
  {
    std::string imp_dir = "tests/out/test_synth_imports";
    mkdir(imp_dir.c_str(), 0755);
    const std::string exe = imp_dir + "/Game.exe";
    make_pe_with_imports(exe, 0x10b, {"D3D11.dll", "steam_api.dll"});

    char csv[512] = {};
    int n = trt_pe_scan_import_modules(exe.c_str(), csv, sizeof(csv));
    CHECK(n == 2, "import scanner found exactly 2 modules");
    CHECK(strcmp(csv, "d3d11.dll,steam_api.dll") == 0,
          "scanner reports lower-case module CSV");
    CHECK(trt_pe_scan_import_modules("tests/out/does_not_exist.exe", csv, sizeof(csv)) == -1,
          "missing file reports -1, never a fake success");

    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(imp_dir.c_str(), nullptr, &prof),
          "synthesis succeeded from a real import table");
    CHECK(prof.is_pe32 && !prof.is_pe64, "import fixture is PE32");
    CHECK(prof.preferred_gfx == TRT_GFX_D3D11, "d3d11.dll import selects D3D11");
    CHECK(prof.has_steam, "steam_api.dll import flags Steam");
    CHECK(prof.imported_modules.size() == 2, "profile carries the imported modules");

    bool has_d3d11_shim = false, has_steam_shim = false;
    for (const auto& s : prof.synthetic_shims) {
      if (s == "d3d11.dll:bridge_d3d") has_d3d11_shim = true;
      if (s == "steam_api64.dll:bridge_steam") has_steam_shim = true;
    }
    CHECK(has_d3d11_shim, "synthesized the D3D11 bridge shim");
    CHECK(has_steam_shim, "synthesized the Steam bridge shim");

    std::ifstream pj(imp_dir + "/.tiramisu/profile.json");
    std::string js((std::istreambuf_iterator<char>(pj)), std::istreambuf_iterator<char>());
    CHECK(js.find("\"imports\"") != std::string::npos &&
              js.find("d3d11.dll") != std::string::npos,
          "profile.json records the real imports");
    CHECK(js.find("\"shims\"") != std::string::npos, "profile.json records the shims");
    CHECK(js.find("\"architecture\": \"PE32 (x86)\"") != std::string::npos,
          "profile.json records the architecture");

    std::ifstream sh(imp_dir + "/.tiramisu/shims.txt");
    CHECK(sh.good(), "shims.txt was written");
  }

  printf("== Bundled engine DLL import scanning ==\n");
  {
    const std::string root = "tests/out/test_synth_bundle";
    const std::string bin = root + "/Bin";
    mkdir(root.c_str(), 0755);
    mkdir(bin.c_str(), 0755);
    const auto exe = bin + "/Game.exe";
    make_pe_with_imports(exe, 0x20b, {"UnityPlayer.dll", "WrongArch.dll"});
    make_pe_with_imports(bin + "/UnityPlayer.dll", 0x20b, {"gamegfx.dll", "OpenAL32.dll"});
    make_pe_with_imports(root + "/GameGfx.dll", 0x20b,
                         {"UnityPlayer.dll", "d3d12.dll", "dxgi.dll"}, 160u << 20);
    make_pe_with_imports(bin + "/WrongArch.dll", 0x10b, {"d3d11.dll"});
    make_pe_with_imports(bin + "/Unused.dll", 0x20b, {"vulkan-1.dll"});

    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(root.c_str(), "Bin/Game.exe", &prof),
          "synthesis follows DLL imports across the executable and game directories");
    CHECK(prof.preferred_gfx == TRT_GFX_D3D12 && prof.preferred_audio == TRT_AUDIO_OPENAL,
          "DLL imports select D3D12 and OpenAL without treating DXGI as D3D11");
    const auto has_import = [&](const std::string& name) {
      return std::binary_search(prof.imported_modules.begin(), prof.imported_modules.end(), name);
    };
    CHECK(has_import("d3d12.dll") && has_import("openal32.dll") &&
              !has_import("d3d11.dll") && !has_import("vulkan-1.dll"),
          "wrong architecture and unreferenced DLLs do not affect launch imports");
    CHECK(std::count(prof.imported_modules.begin(), prof.imported_modules.end(),
                     "unityplayer.dll") == 1,
          "cyclic imports are recorded once");
    CHECK(std::find(prof.cmdline_args.begin(), prof.cmdline_args.end(),
                    "-force-d3d11") == prof.cmdline_args.end(),
          "Unity launch does not force a renderer absent from the dependency chain");
  }

  printf("== Steam hint outside the executable discovery scan ==\n");
  {
    const std::string root = "tests/out/test_synth_deep_hint";
    const std::string bin = "Content/Windows/Engine/Runtime/Build/Client/Win64";
    std::filesystem::create_directories(root + "/" + bin);
    std::filesystem::create_directories(root + "/Unrelated");
    make_pe_with_imports(root + "/Helper.exe", 0x20b, {"d3d11.dll"});
    make_pe_with_imports(root + "/" + bin + "/Game.exe", 0x20b, {"Render.dll"});
    make_pe_with_imports(root + "/" + bin + "/Render.DLL", 0x20b,
                         {"d3d12.dll", "Audio.dll"});
    make_pe_with_imports(root + "/Audio.dll", 0x20b, {"openal32.dll"});
    make_pe_with_imports(root + "/Unrelated/Render.dll", 0x20b, {"vulkan-1.dll"});

    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(root.c_str(), (bin + "/Game.exe").c_str(), &prof),
          "Steam launch hint selects a valid executable beyond discovery depth");
    CHECK(prof.main_exe_rel == bin + "/Game.exe", "root helper is not selected");
    CHECK(prof.preferred_gfx == TRT_GFX_D3D12 && prof.preferred_audio == TRT_AUDIO_OPENAL,
          "deep executable finds its renderer DLL and the game-root audio DLL");
    CHECK(!std::binary_search(prof.imported_modules.begin(), prof.imported_modules.end(),
                              "vulkan-1.dll"),
          "unrelated DLL of the same name does not affect launch imports");
  }

  printf("== 6. D3D9-only title resolves to the D3D9 bridge ==\n");
  {
    std::string d9_dir = "tests/out/test_synth_d3d9";
    mkdir(d9_dir.c_str(), 0755);
    make_pe_with_imports(d9_dir + "/OldGame.exe", 0x10b, {"d3d9.dll", "dsound.dll"});

    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(d9_dir.c_str(), nullptr, &prof), "D3D9 synthesis succeeded");
    CHECK(prof.preferred_gfx == TRT_GFX_D3D9, "d3d9.dll import selects the D3D9 bridge");
  }

  printf("== 7. options.ini alone is not GameMaker ==\n");
  {
    std::string opt_dir = "tests/out/test_synth_options";
    mkdir(opt_dir.c_str(), 0755);
    make_fake_pe(opt_dir + "/PlainGame.exe", 0x20b);
    make_fake_file(opt_dir + "/options.ini", "[video]\nwidth=1280\n");
    make_fake_file(opt_dir + "/assets.pak", "archive from an unknown engine");

    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(opt_dir.c_str(), nullptr, &prof), "plain game synthesis succeeded");
    CHECK(prof.engine_type != TRT_ENGINE_GAMEMAKER,
          "a generic options.ini no longer misclassifies as GameMaker");
    // Policy (host/main.cpp has a dedicated TRT_ENGINE_UNIVERSAL launch path):
    // an unmanaged binary with no engine evidence is the universal guest.
    // Custom Native is for binaries that carry evidence of an in-house engine,
    // not for "the scanner found nothing".
    CHECK(prof.engine_type == TRT_ENGINE_UNIVERSAL,
          "a generic .pak archive resolves to the universal guest without engine evidence");
    CHECK((prof.universal_flags & TRT_UNIV_CLEAR_PC) != 0,
          "universal classification sets the PC clear flag");
    CHECK(prof.cmdline_args.empty(), "generic archives do not inject Unreal arguments");

    const std::string pak_dir = "tests/out/test_synth_ue_content";
    mkdir(pak_dir.c_str(), 0755);
    mkdir((pak_dir + "/Content").c_str(), 0755);
    mkdir((pak_dir + "/Content/Paks").c_str(), 0755);
    make_fake_pe(pak_dir + "/Game.exe", 0x20b);
    make_fake_file(pak_dir + "/Content/Paks/pakchunk0.pak", "fixture");
    CHECK(trt_synthesize_engine(pak_dir.c_str(), nullptr, &prof) &&
              prof.engine_type == TRT_ENGINE_UNREAL,
          "Content/Paks layout supplies Unreal engine evidence");
  }

  printf("== 8. Engine byte-signature detection (stripped imports) ==\n");
  {
    std::string ue_dir = "tests/out/test_synth_ue";
    mkdir(ue_dir.c_str(), 0755);
    make_fake_pe(ue_dir + "/Shipped.exe", 0x20b);
    // A shipping exe whose engine is only visible as its own build tag, the
    // case that file names and imports both miss.
    FILE* af = fopen((ue_dir + "/Shipped.exe").c_str(), "ab");
    CHECK(af != nullptr, "marker exe opened for append");
    if (af) {
      const char* tag = "++UE4+Release-4.27-CL-18319896\0";
      fwrite(tag, 1, strlen(tag) + 1, af);
      fclose(af);
    }

    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(ue_dir.c_str(), nullptr, &prof),
          "signature-only synthesis succeeded");
    CHECK(prof.engine_type == TRT_ENGINE_UNREAL,
          "++UE4+Release tag classifies as Unreal");
    bool has_windowed = false;
    for (const auto& a : prof.cmdline_args) {
      if (a == "-windowed") has_windowed = true;
    }
    CHECK(has_windowed, "Unreal profile carries -windowed");
  }

  printf("== 9. No Universal COM Object (R1) ==\n");
  {
    // The universal COM object (QI-any-IID S_OK, 256 S_OK slots) is
    // deleted: interface getters honest-fail NULL so callers take their
    // no-interface fallback instead of probing a fake object.
    CHECK(trt_dynamic_honest_fail_return("steam_api64.dll", "SteamInternal_CreateInterface") == 0,
          "SteamInternal_CreateInterface honest-fails NULL");
    CHECK(trt_dynamic_honest_fail_return("steam_api64.dll", "SteamFriends") == 0,
          "SteamFriends honest-fails NULL");
    CHECK(trt_dynamic_honest_fail_return("ole32.dll", "CoGetClassObject") ==
              (uint64_t)(int64_t)(int32_t)0x80004001,
          "CoGetClassObject honest-fails E_NOTIMPL");
  }

  printf("== 10. Middleware Honest-Fail Return Values (R1) ==\n");
  {
    CHECK(trt_dynamic_deduce_return_val("fmod.dll", "FMOD_System_Create") == 64, "FMOD_System_Create -> FMOD_ERR_UNSUPPORTED (64)");
    CHECK(trt_dynamic_deduce_return_val("AkSoundEngine.dll", "AK::SoundEngine::Init") == 2, "AK::SoundEngine::Init -> AK_Fail (2)");
    CHECK(trt_dynamic_deduce_return_val("steam_api64.dll", "SteamAPI_Init") == 0, "SteamAPI_Init -> false (0), never fake success");
    CHECK(trt_dynamic_deduce_return_val("steam_api64.dll", "SteamAPI_InitFlat") == 1, "SteamAPI_InitFlat -> k_ESteamAPIInitResult_FailedGeneric (1)");
    CHECK(trt_dynamic_deduce_return_val("steam_api64.dll", "SteamAPI_IsSteamRunning") == 0, "SteamAPI_IsSteamRunning -> false (0)");
    CHECK(trt_dynamic_deduce_return_val("steam_api64.dll", "SteamAPI_RestartAppIfNecessary") == 0, "SteamAPI_RestartAppIfNecessary -> false (0, documented exception; Init fails next)");
    CHECK(trt_dynamic_deduce_return_val("steam_api64.dll", "SteamInternal_CreateInterface") == 0, "SteamInternal_CreateInterface -> NULL");
    CHECK(trt_dynamic_deduce_return_val("steam_api64.dll", "SteamFriends") == 0, "SteamFriends -> NULL");
    CHECK(trt_dynamic_deduce_return_val("steam_api64.dll", "SteamAPI_GetHSteamUser") == 0, "SteamAPI_GetHSteamUser -> invalid handle (0)");
    CHECK(trt_dynamic_deduce_return_val("amd_ags_x64.dll", "agsInitialize") == 1, "agsInitialize -> AGS_FAILURE (1)");
    CHECK(trt_dynamic_deduce_return_val("GFSDK_SSAO_D3D11.win64.dll", "GFSDK_SSAO_D3D11_CreateContext") == 1, "GFSDK_SSAO_D3D11_CreateContext -> nonzero GFSDK failure");
    CHECK(trt_dynamic_deduce_return_val("crashpad.dll", "Crashpad_Initialize") == 1, "Crashpad_Initialize -> failure (1), reporter not faked running");
    CHECK(trt_dynamic_deduce_return_val("EOSSDK-Win64-Shipping.dll", "EOS_Initialize") == 17, "EOS_Initialize -> EOS_NotConfigured (17)");
    CHECK(trt_dynamic_deduce_return_val("EOSSDK-Win64-Shipping.dll", "EOS_Platform_Create") == 0, "EOS_Platform_Create -> NULL");
    CHECK(trt_dynamic_deduce_return_val("discord_game_sdk.dll", "DiscordCreate") == 1, "DiscordCreate -> DiscordResult_ServiceUnavailable (1)");
    CHECK(trt_dynamic_deduce_return_val("nvapi64.dll", "NvAPI_Initialize") == (uint64_t)(int64_t)-160, "NvAPI_Initialize -> NVAPI_NVIDIA_NOT_FOUND (-160)");
    CHECK(trt_dynamic_deduce_return_val("nvapi64.dll", "NvAPI_D3D11_CreateDevice") == (uint64_t)(int64_t)-178, "NvAPI_* -> NVAPI_API_NOT_INITIALIZED (-178)");
    CHECK(trt_dynamic_deduce_return_val("bink2w64.dll", "BinkOpen") == 0, "BinkOpen -> NULL, no pseudo-handle");
    CHECK(trt_dynamic_deduce_return_val("kernel32.dll", "VirtualAlloc") == 0, "VirtualAlloc -> NULL, no pseudo-handle");
    CHECK(trt_dynamic_deduce_return_val("kernel32.dll", "VirtualFree") == 0, "VirtualFree -> FALSE (0)");
  }

  printf("== 11. Runtime Provisioning & Provider Lookup ==\n");
  {
    trt_engine_profile test_prof;
    test_prof.game_name = "SyntheticGame";
    test_prof.engine_type = TRT_ENGINE_CUSTOM_NATIVE;
    test_prof.preferred_gfx = TRT_GFX_VULKAN;
    test_prof.preferred_audio = TRT_AUDIO_WWISE;
    test_prof.imported_modules = {"unknown_physics_engine.dll", "aksoundengine.dll", "my_custom_telemetry.dll"};

    int rc = trt_autonomous_provision_runtime(&be, &test_prof);
    CHECK(rc == 0, "trt_autonomous_provision_runtime succeeded");

    static int host_symbol;
    trt_set_system_loader(+[](const char* module, const char* symbol) -> void* {
      if (symbol && strcmp(module, "unknown_physics_engine.dll") == 0 &&
          strcmp(symbol, "Init") == 0)
        return &host_symbol;
      if (symbol && strcmp(module, "msvcrt.dll") == 0 &&
          (strcmp(symbol, "malloc") == 0 || strcmp(symbol, "#37") == 0))
        return &host_symbol;
      return nullptr;
    });
    trt_resolver resolver{};
    trt_resolver_default(&resolver);
    void* resolved = resolver.resolve(resolver.user, "unknown_physics_engine.dll", "Init", 0);
    CHECK(trt_resolve_system_export("msvcrt.dll", "malloc", 0) == &host_symbol &&
              trt_resolve_system_export("msvcrt.dll", nullptr, 37) == &host_symbol &&
              trt_resolve_system_export("msvcrt.dll", "free", 0) == nullptr,
          "a system-only CRT never combines guest exports with the host provider");
    trt_set_system_loader(nullptr);
    CHECK(resolved == &host_symbol, "the static binder can find an available host provider");
    CHECK(trt_module_route("unknown_physics_engine.dll") == TRT_ROUTE_MISSING,
          "an uncataloged import does not register a global placeholder");
    CHECK(trt_module_route("aksoundengine.dll") == TRT_ROUTE_BUILTIN,
          "known Wwise module stays on the real bridge, never downgraded to STUB");

    // A BUILTIN route is not the same as a real implementation. A bridge that
    // decodes nothing must say NAMED_SILENT or a title can read as fully
    // supported while silent — but the calls that DO hold real state (Bink's
    // container parse, Miles' decoded sample buffers) must read REAL, or the
    // classification hides work that exists.
    int impl_cls = -1;
    CHECK(trt_symbol_class("aksoundengine.dll", "AK_SoundEngine_Init", &impl_cls) == 1 &&
              impl_cls == TRT_IMPL_NAMED_SILENT,
          "Wwise bridge is classified NAMED_SILENT, not REAL");
    CHECK(trt_symbol_class("bink2w64.dll", "BinkOpen", &impl_cls) == 1 &&
              impl_cls == TRT_IMPL_REAL,
          "BinkOpen is REAL: it opens the .bik and parses its header");
    CHECK(trt_symbol_class("bink2w64.dll", "BinkCopyToBuffer", &impl_cls) == 1 &&
              impl_cls == TRT_IMPL_NAMED_SILENT,
          "BinkCopyToBuffer stays NAMED_SILENT: no frame decodes");
    CHECK(trt_symbol_class("mss32.dll", "AIL_startup", &impl_cls) == 1 &&
              impl_cls == TRT_IMPL_NAMED_SILENT,
          "Miles fallback is classified NAMED_SILENT, not REAL");

    CHECK(trt_module_route("my_custom_telemetry.dll") == TRT_ROUTE_MISSING,
          "an unavailable module stays missing");

    // These are the modules a profile can select before its imports bind.
    const char* kProvisionedModules[] = {
        "d3d11.dll", "d3d12.dll", "d3d9.dll", "vulkan-1.dll",
        "opengl32.dll", "xaudio2.dll", "fmod.dll", "dsound.dll",
        "openal32.dll", "aksoundengine.dll"};
    for (const char* mod : kProvisionedModules) {
      CHECK(trt_module_route(mod) != TRT_ROUTE_MISSING,
            "provisioning leaves the graphics/audio module bound");
    }

    // Dynamic lookup must still report missing modules and exports.
    CHECK(trt_resolve_module(nullptr, "never_provisioned_middleware.dll", "Init", 0) == nullptr,
          "unprovisioned module lookup stays NULL for GetProcAddress");
    CHECK(trt_resolve_module(nullptr, "aksoundengine.dll", "AK::SoundEngine::Init", 0) == nullptr,
          "missing Wwise export lookup stays NULL for GetProcAddress");
  }

  printf("== 12. Single-File Engine Synthesis & Extended API Deductions ==\n");
  {
    std::string test_dir = "tests/out/test_synth_single";
    mkdir(test_dir.c_str(), 0755);
    std::string fake_game = test_dir + "/SingleGame.exe";
    make_pe_with_imports(fake_game, 0x20b, {"d3d12.dll", "xaudio2_9.dll", "steam_api64.dll"});

    trt_engine_profile sf_prof;
    bool sf_ok = trt_synthesize_engine_for_file(fake_game.c_str(), &sf_prof);
    CHECK(sf_ok, "trt_synthesize_engine_for_file succeeded");
    CHECK(sf_prof.is_pe64, "detected PE64 binary");
    CHECK(sf_prof.preferred_gfx == TRT_GFX_D3D12, "preferred gfx is D3D12");
    CHECK(sf_prof.has_steam, "detected Steam integration");

    CHECK(!trt_synthesize_engine_for_file((test_dir + "/missing.exe").c_str(), &sf_prof),
          "single-file synthesis does not substitute a different executable");
    mkdir((test_dir + "/Bin").c_str(), 0755);
    make_fake_pe(test_dir + "/Bin/SingleGame.exe", TRT_PE_OPT32_MAGIC);
    CHECK(trt_synthesize_engine(test_dir.c_str(), "Bin\\SingleGame.exe", &sf_prof) &&
              sf_prof.is_pe32 && sf_prof.main_exe_rel == "Bin/SingleGame.exe",
          "the complete Steam path wins over a root executable with the same name");

    CHECK(trt_dynamic_deduce_return_val("kernel32.dll", "QueryPerformanceCounter") == 0,
          "QueryPerformanceCounter -> FALSE (0)");
    CHECK(trt_dynamic_deduce_return_val("kernel32.dll", "QueryPerformanceFrequency") == 0,
          "QueryPerformanceFrequency -> FALSE (0)");
    CHECK(trt_dynamic_deduce_return_val("user32.dll", "GetSystemMetrics") == 0,
          "GetSystemMetrics -> 0, no invented dimension");
    CHECK(trt_dynamic_deduce_return_val("user32.dll", "GetClientRect") == 0,
          "GetClientRect -> FALSE (0)");
    CHECK(trt_dynamic_deduce_return_val("user32.dll", "AdjustWindowRectEx") == 0,
          "AdjustWindowRectEx -> FALSE (0)");
  }

  printf("== 13. Middleware Routes & Module Alias Tests ==\n");
  {
    trt_engine_profile prof;
    prof.engine_type = TRT_ENGINE_UNIVERSAL;
    prof.preferred_gfx = TRT_GFX_D3D12;
    prof.preferred_audio = TRT_AUDIO_WASAPI;
    trt_autonomous_provision_runtime(nullptr, &prof);

    for (const char* module : {"discord_game_sdk.dll", "nvngx_dlss.dll", "sentry.dll"}) {
      CHECK(trt_module_route(module) == TRT_ROUTE_MISSING,
            "unimplemented middleware does not preempt a real provider");
    }

    // Verify expanded Oodle, Bink, Wwise, EOS, and GOG Galaxy built-in modules
    CHECK(trt_module_route("oo2core_9_win64.dll") == TRT_ROUTE_BUILTIN,
          "oo2core_9_win64.dll is provisioned as BUILTIN");
    CHECK(trt_module_route("oo2core_7_win64.dll") == TRT_ROUTE_BUILTIN,
          "oo2core_7_win64.dll is provisioned as BUILTIN");
    CHECK(trt_module_route("binkw32.dll") == TRT_ROUTE_BUILTIN,
          "binkw32.dll is provisioned as BUILTIN");
    CHECK(trt_module_route("AkSoundEngineP.dll") == TRT_ROUTE_BUILTIN,
          "AkSoundEngineP.dll is provisioned as BUILTIN");
    CHECK(trt_module_route("eossdk-win64-shipping.dll") == TRT_ROUTE_BUILTIN,
          "EOSSDK-Win64-Shipping.dll is provisioned as BUILTIN");
    CHECK(trt_module_route("Galaxy64.dll") == TRT_ROUTE_BUILTIN,
          "Galaxy64.dll is provisioned as BUILTIN");

    // Test image alias registration
    trt_image fake_img = {};
    fake_img.base = (u8*)0x140000000ull;
    fake_img.size_of_image = 0x100000;
    trt_images_register_main(&fake_img, "Binaries\\Win64\\ShippingGame.exe");
    trt_images_register_alias(&fake_img, "Launcher.exe");

    CHECK(trt_images_find("ShippingGame.exe") == &fake_img,
          "trt_images_find resolves primary image name");
    CHECK(trt_images_find("Launcher.exe") == &fake_img,
          "trt_images_find resolves registered alias");
  }

  printf("== 14. Native Game DLL Preservation (No Blanket Stubbing) ==\n");
  {
    std::string cup_dir = "tests/out/test_synth_cuphead";
    mkdir(cup_dir.c_str(), 0755);
    make_pe_with_imports(cup_dir + "/Cuphead.exe", 0x20b,
                         {"UnityPlayer.dll", "d3d11.dll", "missing_middleware.dll"});
    make_fake_file(cup_dir + "/UnityPlayer.dll", "fake unity player binary");

    trt_engine_profile cup_prof;
    CHECK(trt_synthesize_engine(cup_dir.c_str(), "Cuphead.exe", &cup_prof),
          "synthesized engine profile for Cuphead fixture");
    CHECK(cup_prof.engine_type == TRT_ENGINE_UNITY_MONO,
          "classified as Unity Mono");
    CHECK(trt_autonomous_provision_runtime(&be, &cup_prof) == 0,
          "provisioned runtime for Cuphead fixture");

    // UnityPlayer.dll exists physically on disk: MUST NOT be stubbed!
    CHECK(trt_module_route("unityplayer.dll") != TRT_ROUTE_STUB,
          "UnityPlayer.dll is preserved as native DLL and NOT stubbed out");
    CHECK(trt_module_route("missing_middleware.dll") == TRT_ROUTE_MISSING,
          "an unavailable external module stays missing");
  }

  printf("== 15. Payload Closure & Launch Preflight ==\n");
  {
    // A Unity Mono game whose engine data sits beside the exe: payload closes.
    std::string ok_dir = "tests/out/test_synth_payload_ok";
    mkdir(ok_dir.c_str(), 0755);
    std::string ok_data = ok_dir + "/Payload_Data";
    mkdir(ok_data.c_str(), 0755);
    std::string ok_managed = ok_data + "/Managed";
    mkdir(ok_managed.c_str(), 0755);
    make_pe_with_imports(ok_dir + "/Payload.exe", 0x20b,
                         {"unityplayer.dll", "d3d11.dll"});
    make_fake_file(ok_managed + "/Assembly-CSharp.dll", "fake managed assembly");

    trt_engine_profile ok_prof;
    CHECK(trt_synthesize_engine(ok_dir.c_str(), "Payload.exe", &ok_prof),
          "synthesized payload fixture");
    CHECK(ok_prof.payload_complete && ok_prof.missing_payload.empty(),
          "engine payload closure: complete when *_Data/Managed is present");

    // The same exe with the data folder removed: classified, but refused by
    // name before the engine's own "Failed to load mono".
    std::string bare_dir = "tests/out/test_synth_payload_bare";
    mkdir(bare_dir.c_str(), 0755);
    make_pe_with_imports(bare_dir + "/Payload.exe", 0x20b,
                         {"unityplayer.dll", "d3d11.dll"});
    trt_engine_profile bare_prof;
    CHECK(trt_synthesize_engine(bare_dir.c_str(), "Payload.exe", &bare_prof),
          "synthesized exe-only fixture (classification still succeeds)");
    CHECK(!bare_prof.payload_complete && !bare_prof.missing_payload.empty(),
          "payload closure: incomplete without *_Data");
    bool names_data = false;
    for (const auto& m : bare_prof.missing_payload)
      if (m.find("Payload_Data") != std::string::npos) names_data = true;
    CHECK(names_data, "missing payload entry names the expected *_Data folder");

    // Preflight: no caps = named blockers, all caps = runnable, and the
    // verdict is persisted next to the profile.
    trt_host_caps none{};
    trt_preflight_report rep;
    const int nblock = trt_engine_launch_preflight(&ok_prof, &none, &rep);
    CHECK(nblock > 0 && !rep.runnable, "preflight reports blockers with no host caps");
    bool names_device = false, names_payload = false;
    for (const auto& l : rep.lines) {
      if (l.find("no_gfx_device") != std::string::npos) names_device = true;
      if (l.find("payload_missing") != std::string::npos) names_payload = true;
    }
    CHECK(names_device, "preflight names the missing D3D11 host device");
    CHECK(!names_payload, "preflight does not invent a payload blocker when the data is present");

    trt_host_caps full{};
    full.d3d11_device = 1;
    full.d3d12_device = 1;
    full.mono_host = 1;
    full.compositor = 1;
    full.audio_device = 1;
    trt_preflight_report rep2;
    CHECK(trt_engine_launch_preflight(&ok_prof, &full, &rep2) == 0 && rep2.runnable,
          "preflight keeps an unimported engine runtime hint advisory");
#ifndef _WIN32
    make_pe_with_imports(ok_dir + "/Payload.exe", 0x20b,
                         {"unityplayer.dll", "d3d11.dll", "msvcp140.dll"});
    trt_engine_profile crt_prof;
    CHECK(trt_synthesize_engine(ok_dir.c_str(), "Payload.exe", &crt_prof),
          "synthesized payload with an actual VC runtime import");
    trt_preflight_report crt_pre;
    trt_engine_launch_preflight(&crt_prof, &full, &crt_pre);
    // 0.2.42.0: msvcp140.dll is provider-serviced (dll_alias table), so the
    // launch is not flagged at all — the old assertion recorded the
    // false-unmet bug the serviceability fix removes.
    CHECK((crt_pre.blockers & TRT_PRE_UNMET_NEEDS) == 0 &&
              !std::any_of(crt_pre.notes.begin(), crt_pre.notes.end(),
                           [](const std::string& s) {
                             return s.find("synthesized shims") != std::string::npos &&
                                    s.find("vcrun2022") != std::string::npos;
                           }),
          "preflight does not flag an alias-serviced VC runtime import as unmet");
#endif

    auto gl_prof = ok_prof;
    gl_prof.preferred_gfx = TRT_GFX_OPENGL;
    trt_preflight_report gl_rep;
    trt_gl_set_hooks(nullptr);
    full.opengl_renderer = trt_gl_render_hooks_present();
    CHECK(trt_engine_launch_preflight(&gl_prof, &full, &gl_rep) > 0 &&
              (gl_rep.blockers & TRT_PRE_GFX_NOT_EXECUTED),
          "OpenGL preflight reports the missing render backend");
    trt_gl_hooks gl_hooks{};
    gl_hooks.draw = [](const trt_gl_draw_cmd*, void*) {};
    gl_hooks.swap_buffers = [](u64, void*) {};
    trt_gl_set_hooks(&gl_hooks);
    full.opengl_renderer = trt_gl_render_hooks_present();
    CHECK(trt_engine_launch_preflight(&gl_prof, &full, &gl_rep) == 0 &&
              gl_rep.runnable,
          "OpenGL preflight accepts a live render and present backend");
    trt_gl_set_hooks(nullptr);

    trt_preflight_report rep3;
    CHECK(trt_engine_launch_preflight(&bare_prof, &full, &rep3) > 0,
          "preflight blocks the exe-only fixture");
    bool bare_named = false;
    for (const auto& l : rep3.lines)
      if (l.find("payload_missing") != std::string::npos &&
          l.find("Payload_Data") != std::string::npos)
        bare_named = true;
    CHECK(bare_named, "preflight line names the missing engine data");

    std::ifstream pj(ok_dir + "/.tiramisu/profile.json");
    std::string json((std::istreambuf_iterator<char>(pj)),
                     std::istreambuf_iterator<char>());
    CHECK(json.find("\"preflight\"") != std::string::npos,
          "profile.json carries the preflight verdict");
    CHECK(json.find("\"payload_complete\": true") != std::string::npos,
          "profile.json records payload completeness");
  }

  printf("== 16. Screen Synthesis & Engine User Settings ==\n");
  {
    // Unreal: args carry the size, and the engine's own settings file does too
    // (Unreal is the engine that reads GameUserSettings.ini back on start).
    std::string ue_dir = "tests/out/test_synth_ue_screen";
    mkdir(ue_dir.c_str(), 0755);
    make_pe_with_imports(ue_dir + "/Game-Win64-Shipping.exe", 0x20b,
                         {"d3d11.dll", "xaudio2_9.dll"});
    make_fake_file(ue_dir + "/pakchunk0-WindowsNoEditor.pak", "fake pak");

    trt_engine_profile ue;
    CHECK(trt_synthesize_engine(ue_dir.c_str(), "Game-Win64-Shipping.exe", &ue),
          "synthesized Unreal fixture for screen synthesis");
    CHECK(ue.engine_type == TRT_ENGINE_UNREAL, "classified the fixture as Unreal");
    CHECK(ue.payload_complete, "Unreal payload closes on a .pak");
    CHECK(ue.screen_width == 1280 && ue.screen_height == 720,
          "default screen is 1280x720 (console budget)");
    bool has_resx = false, has_resy = false, has_windowed = false;
    for (const auto& a : ue.cmdline_args) {
      if (a == "-ResX=1280") has_resx = true;
      if (a == "-ResY=720") has_resy = true;
      if (a == "-windowed") has_windowed = true;
    }
    CHECK(has_resx && has_resy && has_windowed,
          "Unreal args carry -ResX/-ResY/-windowed");

    char drive_template[] = "tests/out/test_synth_drive_c_XXXXXX";
    const char* drive = mkdtemp(drive_template);
    CHECK(drive != nullptr, "created an isolated guest drive");
    char ini_path[1200] = {};
    CHECK(trt_engine_write_user_settings(&ue, drive, ini_path,
                                         sizeof(ini_path)) == 1,
          "wrote the Unreal user settings file");
    CHECK(strstr(ini_path, "GameUserSettings.ini") != nullptr,
          "settings path names GameUserSettings.ini");
    std::ifstream uf(ini_path);
    std::string body((std::istreambuf_iterator<char>(uf)),
                     std::istreambuf_iterator<char>());
    CHECK(body.find("ResolutionSizeX=1280") != std::string::npos &&
              body.find("ResolutionSizeY=720") != std::string::npos,
          "settings file carries the synthesized resolution");
    CHECK(body.find("FullscreenMode=2") != std::string::npos,
          "settings file asks for windowed mode");

    constexpr const char* saved = "[CustomSettings]\nSavedPreference=42\n";
    {
      std::ofstream settings(ini_path, std::ios::trunc);
      settings << saved;
      CHECK(settings.good(), "wrote the game's saved preferences");
    }
    CHECK(trt_engine_write_user_settings(&ue, drive, nullptr, 0) == 0,
          "later Play preserves both existing Unreal settings files");
    std::ifstream persisted(ini_path);
    CHECK(std::string(std::istreambuf_iterator<char>(persisted), {}) == saved,
          "later Play preserves the game's preferences byte for byte");

    // Unity: same screen on the command line, and TRT_SCREEN overrides it.
    std::string u_dir = "tests/out/test_synth_unity_screen";
    mkdir(u_dir.c_str(), 0755);
    make_pe_with_imports(u_dir + "/U.exe", 0x20b,
                         {"unityplayer.dll", "d3d11.dll"});
    std::string u_data = u_dir + "/U_Data";
    mkdir(u_data.c_str(), 0755);
    std::string u_managed = u_data + "/Managed";
    mkdir(u_managed.c_str(), 0755);
    make_fake_file(u_managed + "/Assembly-CSharp.dll", "fake managed assembly");

    trt_engine_profile un;
    CHECK(trt_synthesize_engine(u_dir.c_str(), "U.exe", &un),
          "synthesized Unity fixture for screen synthesis");
    bool has_w = false, has_h = false, has_fs = false;
    for (const auto& a : un.cmdline_args) {
      if (a == "-screen-width") has_w = true;
      if (a == "-screen-height") has_h = true;
      if (a == "-screen-fullscreen") has_fs = true;
    }
    CHECK(has_w && has_h && has_fs,
          "Unity args carry -screen-width/-screen-height/-screen-fullscreen");

    setenv("TRT_SCREEN", "1920x1080", 1);
    trt_engine_profile un2;
    CHECK(trt_synthesize_engine(u_dir.c_str(), "U.exe", &un2) &&
              un2.screen_width == 1920 && un2.screen_height == 1080,
          "TRT_SCREEN=1920x1080 overrides the synthesized screen");
    unsetenv("TRT_SCREEN");

    char no_ini[256] = {};
    CHECK(trt_engine_write_user_settings(&un2, drive, no_ini,
                                         sizeof(no_ini)) == 0,
          "no user-settings file is invented for an engine that has none");
  }

  printf("== 17. Steam Install Readiness ==\n");
  {
    using longan::inspect_steam_install;
    using longan::steam_install_state;
    namespace fs = std::filesystem;
    char install_template[] = "tests/out/test_steam_install_XXXXXX";
    const char* install = mkdtemp(install_template);
    CHECK(install != nullptr, "created isolated Steam install");
    const fs::path root(install);
    const fs::path metadata = root / ".tiramisu";
    const fs::path launch = metadata / "steam-launch-exe.txt";
    const fs::path pending = metadata / "steam-install-pending";
    CHECK(fs::create_directories(root / "Binaries" / "Win64"), "created nested executable directory");
    CHECK(fs::create_directory(metadata), "created Steam metadata directory");

    make_fake_file((root / "steam_appid.txt").string(), "987654\n");
    CHECK(inspect_steam_install(install).state == steam_install_state::missing_executable,
          "an AppID alone does not make a downloaded title ready to play");
    make_pe_with_imports((root / "dxsetup.exe").string(), 0x20b, {"kernel32.dll"});
    CHECK(inspect_steam_install(install).state == steam_install_state::missing_executable,
          "a redistributable installer does not make the title playable");
    make_pe_with_imports((root / "Binaries" / "Win64" / "Title.exe").string(), 0x20b,
                         {"d3d11.dll"});
    const auto legacy = inspect_steam_install(install);
    CHECK(legacy.app_id == 987654 && legacy.state == steam_install_state::ready &&
              legacy.executable == "Binaries\\Win64\\Title.exe",
          "a completed legacy install discovers its real nested executable");
    CHECK(!fs::exists(metadata / "profile.json"), "readiness never writes an engine profile");

    make_fake_file(launch.string(), "Missing.exe\n.\n-option\n");
    CHECK(inspect_steam_install(install).state == steam_install_state::missing_executable,
          "stale published launch metadata cannot fall back to other executables");
    make_fake_file((root / "Truncated.exe").string(), "MZ");
    make_fake_file(launch.string(), "Truncated.exe\n");
    CHECK(inspect_steam_install(install).state == steam_install_state::missing_executable,
          "a partial executable does not make an install ready");
    make_fake_file(launch.string(), "..\\OtherGame.exe\n");
    CHECK(inspect_steam_install(install).state == steam_install_state::missing_executable,
          "launch metadata cannot escape the install");
    make_fake_file(launch.string(), "Binaries\\Win64\\Title.exe\r\n.\r\n-option\r\n");
    make_fake_file(pending.string(), "987654\n");
    CHECK(inspect_steam_install(install).state == steam_install_state::incomplete,
          "a pending install remains hidden even after its executable arrives");
    CHECK(fs::remove(pending), "simulated final publication of the Steam install");
    const auto published = inspect_steam_install(install);
    CHECK(published.app_id == 987654 && published.state == steam_install_state::ready &&
              published.executable == "Binaries\\Win64\\Title.exe",
          "the published launch metadata becomes ready once");
  }

  printf("== 18. Startup and delay-loaded graphics ==\n");
  {
    char directory[] = "tests/out/test_optional_graphics_XXXXXX";
    CHECK(mkdtemp(directory), "created isolated delay import fixture");
    const std::string root = directory;
    make_pe_with_imports(root + "/Game.exe", 0x10b, {"d3d9.dll"}, 0x400, "d3d12.dll");
    trt_engine_profile profile;
    CHECK(trt_synthesize_engine(root.c_str(), "Game.exe", &profile) &&
              profile.preferred_gfx == TRT_GFX_D3D9,
          "a delayed D3D12 import cannot override the startup D3D9 API");

    make_pe_with_imports(root + "/Game.exe", 0x10b, {"RenderCore.dll"}, 0x400, "OptionalFx.dll");
    make_pe_with_imports(root + "/RenderCore.dll", 0x10b, {"d3d9.dll"});
    make_pe_with_imports(root + "/OptionalFx.dll", 0x10b, {"d3d12.dll"});
    CHECK(trt_synthesize_engine(root.c_str(), "Game.exe", &profile) &&
              profile.preferred_gfx == TRT_GFX_D3D9,
          "ordinary imports of a delay-loaded DLL stay optional");
    CHECK(std::binary_search(profile.imported_modules.begin(), profile.imported_modules.end(),
                             std::string("d3d12.dll")),
          "optional capabilities remain visible for diagnosis");
    CHECK(profile.import_roles_scanned &&
              !std::binary_search(profile.startup_modules.begin(), profile.startup_modules.end(),
                                  std::string("d3d12.dll")),
          "optional capabilities are absent from the startup import closure");

    make_pe_with_imports(root + "/RenderCore.dll", 0x10b, {"d3d9.dll", "OptionalFx.dll"});
    CHECK(trt_synthesize_engine(root.c_str(), "Game.exe", &profile) &&
              std::binary_search(profile.startup_modules.begin(), profile.startup_modules.end(),
                                 std::string("d3d12.dll")),
          "a dependency referenced by both graphs remains in the startup graph");

    make_pe_with_imports(root + "/Game.exe", 0x10b, {"kernel32.dll"}, 0x400, "d3d12.dll");
    CHECK(trt_synthesize_engine(root.c_str(), "Game.exe", &profile) &&
              profile.preferred_gfx == TRT_GFX_D3D12 && profile.graphics_from_delay_imports,
          "a delay-only renderer is preserved as a hint");
    trt_host_caps caps{};
    caps.compositor = caps.d3d11_device = caps.audio_device = 1;
    trt_preflight_report report;
    CHECK(trt_engine_launch_preflight(&profile, &caps, &report) == 0 && report.runnable &&
              std::any_of(report.notes.begin(), report.notes.end(), [](const std::string& note) {
                return note.find("Delay-loaded graphics hint") != std::string::npos;
              }),
          "an unavailable delay-only renderer yields a preflight note");

  }

  printf("== 19. Dependency evidence from the selected executable ==\n");
  {
    char directory[] = "tests/out/test_dependency_evidence_XXXXXX";
    CHECK(mkdtemp(directory), "created isolated dependency evidence fixture");
    const std::string root = directory;
    make_pe_with_imports(root + "/Game.exe", 0x10b,
                         {"Renderer.dll", "Wrong.dll", "Incomplete.dll"}, 0x400,
                         "Optional.dll");
    make_pe_with_imports(root + "/Renderer.dll", 0x10b, {"d3d9.dll"});
    make_pe_with_imports(root + "/Optional.dll", 0x10b, {"vulkan-1.dll"});
    make_pe_with_imports(root + "/Wrong.dll", 0x20b, {"d3d12.dll"});
    make_fake_file(root + "/Incomplete.dll", "unfinished download");

    trt_engine_profile profile;
    CHECK(trt_synthesize_engine(root.c_str(), "Game.exe", &profile),
          "synthesizer discovered the fixture");
    const auto has = [&](const char* requester, const char* module, const char* candidate,
                         bool startup, trt_import_probe probe) {
      return std::any_of(profile.dependencies.begin(), profile.dependencies.end(),
                         [&](const trt_import_dependency& edge) {
        return edge.requester == requester && edge.module == module &&
               edge.candidate == candidate && edge.startup == startup && edge.probe == probe;
      });
    };
    CHECK(has("Game.exe", "renderer.dll", "Renderer.dll", true, trt_import_probe::bundled),
          "the executable records the selected game-supplied DLL");
    CHECK(has("Renderer.dll", "d3d9.dll", "", true, trt_import_probe::runtime_resolution),
          "an import records the requesting DLL and requires runtime resolution");
    CHECK(has("Optional.dll", "vulkan-1.dll", "", false, trt_import_probe::runtime_resolution),
          "imports through a delay-load edge stay optional and retain their requester");
    CHECK(has("Game.exe", "wrong.dll", "Wrong.dll", true, trt_import_probe::wrong_architecture) &&
              has("Game.exe", "incomplete.dll", "Incomplete.dll", true, trt_import_probe::invalid_image),
          "the report distinguishes wrong architecture from an incomplete DLL");
    CHECK(profile.preferred_gfx == TRT_GFX_D3D9 &&
              !std::binary_search(profile.imported_modules.begin(), profile.imported_modules.end(),
                                  std::string("d3d12.dll")),
          "a wrong-architecture DLL cannot influence renderer selection");

    trt_host_caps caps{};
    caps.compositor = caps.d3d11_device = caps.audio_device = 1;
    trt_preflight_report report;
    trt_engine_launch_preflight(&profile, &caps, &report);
    CHECK(std::any_of(report.notes.begin(), report.notes.end(), [](const std::string& note) {
            return note.find("Game.exe -> Wrong.dll") != std::string::npos;
          }), "preflight reports the requester and wrong-architecture candidate");
    std::ifstream plan(root + "/.tiramisu/profile.json");
    const std::string json((std::istreambuf_iterator<char>(plan)), {});
    CHECK(json.find("\"dependencies\"") != std::string::npos &&
              json.find("\"probe\":\"invalid_image\"") != std::string::npos &&
              json.find("\"dependency_edges_omitted\": 0") != std::string::npos,
          "preflight persists dependency evidence in the launch profile");
  }

  printf("== Runtime depot source and architecture isolation ==\n");
  {
    char directory[] = "tests/out/test_runtime_depot_XXXXXX";
    CHECK(mkdtemp(directory), "created isolated runtime depot fixture");
    const std::string root = directory, depot = root + "/depot", game = root + "/game";
    std::filesystem::create_directories(depot + "/x86");
    std::filesystem::create_directories(depot + "/x64");
    std::filesystem::create_directory(game);
    const std::string module = "d3dcompiler_42.dll";
    make_fake_pe(depot + "/x86/" + module, TRT_PE_OPT32_MAGIC);
    make_fake_pe(depot + "/x64/" + module, TRT_PE_OPT64_MAGIC);
    make_fake_pe(depot + "/x86/user32.dll", TRT_PE_OPT32_MAGIC);
    make_fake_pe(game + "/Wrong.dll", TRT_PE_OPT64_MAGIC);
    trt_runtime_init(&be, game.c_str());
    trt_runtime_set_depot(depot.c_str(), TRT_PE_MACHINE_I386);
    char path[1024];
    CHECK(trt_runtime_find_dll("D3DCompiler_42", path, sizeof(path)) == 0 &&
              path == depot + "/x86/" + module,
          "PE32 resolves only its architecture's cataloged DLL");
    CHECK(trt_runtime_find_dll("user32.dll", path, sizeof(path)) != 0 &&
              trt_runtime_find_dll("../x86/d3dcompiler_42.dll", path, sizeof(path)) != 0,
          "depot refuses an uncataloged module or path-qualified request");
    CHECK(!trt_load_pe((game + "/Wrong.dll").c_str(), "Wrong.dll", 0),
          "the active PE32 process refuses a PE64 dependency");
    const std::string fake = depot + "/x86/" + module;
    {
      std::fstream dll(fake, std::ios::binary | std::ios::in | std::ios::out);
      dll.seekp(0x80 + 23);
      dll.put(0x20);  // Mark the correct architecture fixture as a DLL.
    }
    CHECK(!trt_load_pe(fake.c_str(), module.c_str(), 0),
          "a correctly named and shaped DLL with an unexpected digest cannot load");
    std::string source_path, cache_path;
    CHECK(trt_runtime_depot_paths("D3DCompiler_42", &source_path, &cache_path) &&
              source_path == "x86/" + module && cache_path == fake,
          "the launch worker requests only the canonical catalog path for the guest architecture");
    CHECK(!trt_runtime_depot_paths("../x86/d3dcompiler_42.dll", &source_path, &cache_path) &&
              !trt_runtime_verify_depot_file(module.c_str(), fake.c_str()),
          "the launch worker rejects arbitrary requests and won't publish a substituted binary");
    trt_runtime_set_depot(depot.c_str(), TRT_PE_MACHINE_X64);
    CHECK(trt_runtime_find_dll(module.c_str(), path, sizeof(path)) == 0 &&
              path == depot + "/x64/" + module,
          "PE64 selects the x64 DLL");
    make_fake_pe(game + "/" + module, TRT_PE_OPT64_MAGIC);
    CHECK(trt_runtime_find_dll(module.c_str(), path, sizeof(path)) == 0 &&
              path == game + "/" + module,
          "the game-supplied DLL takes precedence over a depot copy");
    make_pe_with_imports(game + "/Game.exe", 0x20b, {"d3dx10_42.dll"});
    trt_engine_profile profile;
    CHECK(trt_synthesize_engine(game.c_str(), "Game.exe", &profile),
          "the synthesizer accepts the cataloged runtime dependency");
    CHECK(std::find(profile.synthesized_modules.begin(), profile.synthesized_modules.end(),
                    "d3dx10_42.dll") == profile.synthesized_modules.end(),
          "a cataloged downloadable DLL is never planned as a placeholder");
    std::ifstream plan(game + "/.tiramisu/profile.json");
    const std::string json((std::istreambuf_iterator<char>(plan)), {});
    CHECK(json.find("\"provider\":\"directx_june_2010\"") != std::string::npos,
          "the dependency report names the exact redistributable source");
    trt_runtime_init(&be, nullptr);
    CHECK(trt_runtime_find_dll(module.c_str(), path, sizeof(path)) != 0,
          "runtime reinitialization clears the previous title's depot and architecture");
    constexpr const char* module_one = "fixture-middleware-library-with-a-shared-long-prefix-one.dll";
    constexpr const char* module_two = "fixture-middleware-library-with-a-shared-long-prefix-two.dll";
    constexpr const char* shared_prefix = "fixture-middleware-library-with";
    trt_module_register(module_one, TRT_ROUTE_BUILTIN, nullptr, 0);
    trt_module_register(module_two, TRT_ROUTE_SYSTEM, nullptr, 0);
    CHECK(trt_module_catalog_route(module_one) == TRT_ROUTE_BUILTIN &&
              trt_module_catalog_route(module_two) == TRT_ROUTE_SYSTEM &&
              trt_module_catalog_route(shared_prefix) == TRT_ROUTE_MISSING,
          "long module names retain independent registry keys");
  }

  printf("== 20. Comprehensive Engine Profiles & Title Tweaks ==\n");
  {
    // A. TPM Base Services (tbs.dll) & Crash Reporter dynamic deductions
    CHECK(trt_dynamic_deduce_return_val("tbs.dll", "Tbsi_Context_Create") == 0x80284001u,
          "Tbsi_Context_Create deduces TBS_E_TPM_NOT_FOUND (0x80284001)");
    CHECK(trt_dynamic_deduce_return_val("tbs.dll", "Tbsi_GetDeviceInfo") == 0x80284001u,
          "Tbsi_GetDeviceInfo deduces TBS_E_TPM_NOT_FOUND");
    CHECK(trt_dynamic_deduce_return_val("tbs.dll", "Tbsi_Get_TCG_Log") == 0x80284001u,
          "Tbsi_Get_TCG_Log deduces TBS_E_TPM_NOT_FOUND");
    CHECK(trt_dynamic_deduce_return_val("tbs.dll", "Tbsip_Context_Close") == 0x80284001u,
          "Tbsip_Context_Close deduces TBS_E_TPM_NOT_FOUND");
    CHECK(trt_dynamic_deduce_return_val(nullptr, "crs_start_handler") == 0,
          "crs_start_handler deduces 0 (false) to cleanly disable out-of-process crash reporters");

    // B. tbs.dll BUILTIN runtime execution
    trt_bridge_register_sys_extras();
    typedef uint32_t (TRT_GUEST_ABI *pfn_tbs_create)(void*, void**);
    typedef uint32_t (TRT_GUEST_ABI *pfn_tbs_info)(uint32_t, void*);
    typedef uint32_t (TRT_GUEST_ABI *pfn_tbs_log)(void*, uint8_t*, uint32_t*);
    typedef uint32_t (TRT_GUEST_ABI *pfn_tbs_close)(void*);

    pfn_tbs_create fn_create = (pfn_tbs_create)trt_resolve_module(nullptr, "tbs.dll", "Tbsi_Context_Create", 0);
    CHECK(fn_create != nullptr, "tbs.dll!Tbsi_Context_Create resolves BUILTIN");
    void* dummy_ctx = (void*)(uintptr_t)0x12345678;
    uint32_t ret_create = fn_create(nullptr, &dummy_ctx);
    CHECK(ret_create == 0x80284001u && dummy_ctx == nullptr,
          "Tbsi_Context_Create clears out-parameter context and returns TBS_E_TPM_NOT_FOUND");

    pfn_tbs_info fn_info = (pfn_tbs_info)trt_resolve_module(nullptr, "tbs.dll", "Tbsi_GetDeviceInfo", 0);
    CHECK(fn_info != nullptr, "tbs.dll!Tbsi_GetDeviceInfo resolves BUILTIN");
    uint8_t info_buf[32];
    memset(info_buf, 0xEE, sizeof(info_buf));
    uint32_t ret_info = fn_info((uint32_t)sizeof(info_buf), info_buf);
    bool all_zero = true;
    for (size_t b = 0; b < sizeof(info_buf); ++b) if (info_buf[b] != 0) all_zero = false;
    CHECK(ret_info == 0x80284001u && all_zero,
          "Tbsi_GetDeviceInfo zeroes out-parameter buffer and returns TBS_E_TPM_NOT_FOUND");

    pfn_tbs_log fn_log = (pfn_tbs_log)trt_resolve_module(nullptr, "tbs.dll", "Tbsi_Get_TCG_Log", 0);
    CHECK(fn_log != nullptr, "tbs.dll!Tbsi_Get_TCG_Log resolves BUILTIN");
    uint32_t log_len = 500;
    uint32_t ret_log = fn_log(nullptr, nullptr, &log_len);
    CHECK(ret_log == 0x80284001u && log_len == 0,
          "Tbsi_Get_TCG_Log zeroes out-parameter length and returns TBS_E_TPM_NOT_FOUND");

    pfn_tbs_close fn_close = (pfn_tbs_close)trt_resolve_module(nullptr, "tbs.dll", "Tbsip_Context_Close", 0);
    CHECK(fn_close != nullptr, "tbs.dll!Tbsip_Context_Close resolves BUILTIN");
    CHECK(fn_close(nullptr) == 0x80284001u, "Tbsip_Context_Close returns TBS_E_TPM_NOT_FOUND");

    // C. Half-Life (AppID 70, GoldSrc, PE32)
    const std::string hl_root = "tests/out/fixture_hl";
    std::filesystem::remove_all(hl_root);
    std::filesystem::create_directories(hl_root);
    make_pe_with_imports(hl_root + "/hl.exe", 0x10b, {"kernel32.dll", "dsound.dll"});
    make_fake_file(hl_root + "/steam_appid.txt", "70\n");
    trt_engine_profile prof_hl{};
    CHECK(trt_synthesize_engine(hl_root.c_str(), nullptr, &prof_hl), "synthesize Half-Life");
    CHECK(prof_hl.engine_type == TRT_ENGINE_SOURCE, "Half-Life classifies as TRT_ENGINE_SOURCE");
    CHECK(prof_hl.preferred_gfx == TRT_GFX_D3D9, "Half-Life prefers D3D9");
    CHECK(prof_hl.default_input_mode == "pad2kbm", "Half-Life defaults input to pad2kbm");
    auto has_arg = [](const std::vector<std::string>& args, const std::string& want) {
      return std::find(args.begin(), args.end(), want) != args.end();
    };
    CHECK(has_arg(prof_hl.cmdline_args, "-game") && has_arg(prof_hl.cmdline_args, "valve") &&
          has_arg(prof_hl.cmdline_args, "-soft") && has_arg(prof_hl.cmdline_args, "-condebug") &&
          has_arg(prof_hl.cmdline_args, "-novid"),
          "Half-Life receives -game valve -soft -condebug -novid");

    // D. Half-Life 2 (AppID 220, Source, PE32)
    const std::string hl2_root = "tests/out/fixture_hl2";
    std::filesystem::remove_all(hl2_root);
    std::filesystem::create_directories(hl2_root + "/hl2");
    make_pe_with_imports(hl2_root + "/hl2.exe", 0x10b, {"tier0.dll", "vstdlib.dll", "d3d9.dll"});
    make_fake_file(hl2_root + "/steam_appid.txt", "220\n");
    trt_engine_profile prof_hl2{};
    CHECK(trt_synthesize_engine(hl2_root.c_str(), nullptr, &prof_hl2), "synthesize Half-Life 2");
    CHECK(prof_hl2.engine_type == TRT_ENGINE_SOURCE, "Half-Life 2 classifies as TRT_ENGINE_SOURCE");
    CHECK(prof_hl2.preferred_gfx == TRT_GFX_D3D9, "Half-Life 2 prefers D3D9");
    CHECK(prof_hl2.default_input_mode == "pad2kbm", "Half-Life 2 defaults input to pad2kbm");
    CHECK(has_arg(prof_hl2.cmdline_args, "-game") && has_arg(prof_hl2.cmdline_args, "hl2") &&
          has_arg(prof_hl2.cmdline_args, "-condebug") && has_arg(prof_hl2.cmdline_args, "-novid"),
          "Half-Life 2 receives -game hl2 -condebug -novid");

    // E. Portal (AppID 400, Source, PE32)
    const std::string portal_root = "tests/out/fixture_portal";
    std::filesystem::remove_all(portal_root);
    std::filesystem::create_directories(portal_root + "/portal");
    make_pe_with_imports(portal_root + "/hl2.exe", 0x10b, {"tier0.dll", "vstdlib.dll", "d3d9.dll"});
    make_fake_file(portal_root + "/steam_appid.txt", "400\n");
    trt_engine_profile prof_portal{};
    CHECK(trt_synthesize_engine(portal_root.c_str(), nullptr, &prof_portal), "synthesize Portal");
    CHECK(prof_portal.engine_type == TRT_ENGINE_SOURCE, "Portal classifies as TRT_ENGINE_SOURCE");
    CHECK(has_arg(prof_portal.cmdline_args, "-game") && has_arg(prof_portal.cmdline_args, "portal"),
          "Portal receives -game portal");

    // F. Garry's Mod (AppID 4000, Source, bin/win64/gmod.exe)
    const std::string gmod_root = "tests/out/fixture_gmod";
    std::filesystem::remove_all(gmod_root);
    std::filesystem::create_directories(gmod_root + "/bin/win64");
    make_pe_with_imports(gmod_root + "/gmod.exe", 0x10b, {"tier0.dll"});
    make_pe_with_imports(gmod_root + "/bin/win64/gmod.exe", 0x20b, {"tier0.dll", "d3d9.dll"});
    make_fake_file(gmod_root + "/steam_appid.txt", "4000\n");
    trt_engine_profile prof_gmod{};
    CHECK(trt_synthesize_engine(gmod_root.c_str(), nullptr, &prof_gmod), "synthesize Garry's Mod");
    CHECK(prof_gmod.engine_type == TRT_ENGINE_SOURCE, "Garry's Mod classifies as TRT_ENGINE_SOURCE");
    CHECK(has_arg(prof_gmod.cmdline_args, "-condebug") &&
          has_arg(prof_gmod.cmdline_args, "--single-process") &&
          has_arg(prof_gmod.cmdline_args, "--no-sandbox"),
          "Garry's Mod receives -condebug --single-process --no-sandbox");

    // G. Super Fancy Pants Adventure (AppID 668210, Adobe AIR / Flash)
    const std::string sfpa_root = "tests/out/fixture_sfpa";
    std::filesystem::remove_all(sfpa_root);
    std::filesystem::create_directories(sfpa_root + "/Adobe AIR/Versions/1.0");
    make_pe_with_imports(sfpa_root + "/SFPA.exe", 0x10b, {"kernel32.dll", "dsound.dll"});
    make_fake_file(sfpa_root + "/Adobe AIR/Versions/1.0/Adobe AIR.dll", "fake air dll");
    make_fake_file(sfpa_root + "/steam_appid.txt", "668210\n");
    trt_engine_profile prof_sfpa{};
    CHECK(trt_synthesize_engine(sfpa_root.c_str(), nullptr, &prof_sfpa), "synthesize SFPA");
    CHECK(prof_sfpa.engine_type == TRT_ENGINE_ADOBE_AIR, "SFPA classifies as TRT_ENGINE_ADOBE_AIR");
    CHECK(prof_sfpa.default_input_mode == "controller", "SFPA defaults input to controller");
    auto has_shim = [](const std::vector<std::string>& shims, const std::string& want) {
      return std::find(shims.begin(), shims.end(), want) != shims.end();
    };
    CHECK(has_shim(prof_sfpa.synthetic_shims, "dsound.dll:bridge_dsound") &&
          has_shim(prof_sfpa.synthetic_shims, "winmm.dll:bridge_winmm"),
          "SFPA receives dsound and winmm shims");

    // H. 20XX (AppID 322110, Adobe AIR / Flash wrapper)
    const std::string xx_root = "tests/out/fixture_20xx";
    std::filesystem::remove_all(xx_root);
    std::filesystem::create_directories(xx_root);
    make_pe_with_imports(xx_root + "/20XX.exe", 0x10b, {"kernel32.dll", "dsound.dll", "flash.ocx"});
    make_fake_file(xx_root + "/steam_appid.txt", "322110\n");
    trt_engine_profile prof_xx{};
    CHECK(trt_synthesize_engine(xx_root.c_str(), nullptr, &prof_xx), "synthesize 20XX");
    CHECK(prof_xx.engine_type == TRT_ENGINE_ADOBE_AIR, "20XX classifies as TRT_ENGINE_ADOBE_AIR");
    CHECK(prof_xx.default_input_mode == "controller", "20XX defaults input to controller");

    // I. Ghost of Tsushima (AppID 2215430, Decima, D3D12, tbs.dll)
    const std::string tsushima_root = "tests/out/fixture_tsushima";
    std::filesystem::remove_all(tsushima_root);
    std::filesystem::create_directories(tsushima_root);
    make_pe_with_imports(tsushima_root + "/GhostOfTsushima.exe", 0x20b, {"kernel32.dll", "d3d12.dll"});
    make_fake_file(tsushima_root + "/steam_appid.txt", "2215430\n");
    trt_engine_profile prof_tsushima{};
    CHECK(trt_synthesize_engine(tsushima_root.c_str(), nullptr, &prof_tsushima), "synthesize Ghost of Tsushima");
    CHECK(prof_tsushima.preferred_gfx == TRT_GFX_D3D12, "Ghost of Tsushima prefers D3D12");
    CHECK(has_arg(prof_tsushima.cmdline_args, "-nolauncher"), "Ghost of Tsushima receives -nolauncher");
    CHECK(has_shim(prof_tsushima.synthetic_shims, "tbs.dll:bridge_sys_extras"),
          "Ghost of Tsushima provisions tbs.dll:bridge_sys_extras shim");

    // J. Marvel's Spider-Man Remastered (AppID 1817070, D3D12, -nolauncher)
    const std::string spiderman_root = "tests/out/fixture_spiderman";
    std::filesystem::remove_all(spiderman_root);
    std::filesystem::create_directories(spiderman_root);
    make_pe_with_imports(spiderman_root + "/Spider-Man.exe", 0x20b, {"kernel32.dll", "d3d12.dll"});
    make_fake_file(spiderman_root + "/steam_appid.txt", "1817070\n");
    trt_engine_profile prof_spiderman{};
    CHECK(trt_synthesize_engine(spiderman_root.c_str(), nullptr, &prof_spiderman), "synthesize Spider-Man");
    CHECK(prof_spiderman.preferred_gfx == TRT_GFX_D3D12, "Spider-Man prefers D3D12");
    CHECK(has_arg(prof_spiderman.cmdline_args, "-nolauncher"), "Spider-Man receives -nolauncher");
    CHECK(has_shim(prof_spiderman.synthetic_shims, "tbs.dll:bridge_sys_extras"),
          "Spider-Man provisions tbs.dll:bridge_sys_extras shim");

    // K. Fears to Fathom - Scratch Creek (AppID 4121170, Unity D3D12)
    const std::string sc_root = "tests/out/fixture_scratchcreek";
    std::filesystem::remove_all(sc_root);
    std::filesystem::create_directories(sc_root + "/Fears to Fathom - Scratch Creek_Data/Managed");
    make_pe_with_imports(sc_root + "/Fears to Fathom - Scratch Creek.exe", 0x20b, {"UnityPlayer.dll", "d3d12.dll"});
    make_fake_file(sc_root + "/steam_appid.txt", "4121170\n");
    trt_engine_profile prof_sc{};
    CHECK(trt_synthesize_engine(sc_root.c_str(), nullptr, &prof_sc), "synthesize Scratch Creek");
    CHECK(prof_sc.preferred_gfx == TRT_GFX_D3D12, "Scratch Creek prefers D3D12");
    CHECK(has_arg(prof_sc.cmdline_args, "-force-d3d12"), "Scratch Creek receives -force-d3d12");

    // L. RV There Yet? (AppID 3949040, Unreal Engine)
    const std::string rv_root = "tests/out/fixture_rvthereyet";
    std::filesystem::remove_all(rv_root);
    std::filesystem::create_directories(rv_root + "/Content/Paks");
    make_pe_with_imports(rv_root + "/RVThereYet-Win64-Shipping.exe", 0x20b, {"kernel32.dll", "d3d11.dll"});
    make_fake_file(rv_root + "/steam_appid.txt", "3949040\n");
    make_fake_file(rv_root + "/Content/Paks/RVThereYet.pak", "fake pak");
    trt_engine_profile prof_rv{};
    CHECK(trt_synthesize_engine(rv_root.c_str(), nullptr, &prof_rv), "synthesize RV There Yet?");
    CHECK(prof_rv.engine_type == TRT_ENGINE_UNREAL, "RV There Yet? classifies as TRT_ENGINE_UNREAL");
    CHECK(has_arg(prof_rv.cmdline_args, "-windowed") && has_arg(prof_rv.cmdline_args, "-NoVerifyGC") &&
          has_arg(prof_rv.cmdline_args, "-dx11"),
          "RV There Yet? receives Unreal arguments");
  }

  // == 21. Advanced Desktop Message Loops & Subsystem Lowering ==
  {
    printf("\n== 21. Advanced Desktop Message Loops & Subsystem Lowering ==\n");

    // Clear any messages
    trt_msg m{};
    while (trt_msg_peek(&m, true)) {}

    // 1. MsgWaitForMultipleObjects timeout on empty queue
    u32 r_timeout = trt_MsgWaitForMultipleObjects(0, nullptr, 0, 0, 0);
    CHECK(r_timeout == 0x102u, "MsgWaitForMultipleObjects returns WAIT_TIMEOUT on empty queue with timeout=0");

    // 2. Post message and verify immediate wake-up
    CHECK(trt_msg_post(0x0400, 123, 456), "post test message");
    CHECK(trt_msg_pending(), "queue reports pending message");

    u32 r_msg = trt_MsgWaitForMultipleObjects(0, nullptr, 0, 0, 0);
    CHECK(r_msg == 0, "MsgWaitForMultipleObjects(count=0) returns 0 (WAIT_OBJECT_0) when message is pending");

    u64 dummy[2] = {0, 0};
    u32 r_msg_handles = trt_MsgWaitForMultipleObjects(2, dummy, 0, 0, 0);
    CHECK(r_msg_handles == 2, "MsgWaitForMultipleObjects(count=2) returns 2 (WAIT_OBJECT_0 + count)");

    u32 r_msg_ex = trt_MsgWaitForMultipleObjectsEx(2, dummy, 0, 0, 0);
    CHECK(r_msg_ex == 2, "MsgWaitForMultipleObjectsEx(count=2) returns 2 (WAIT_OBJECT_0 + count)");

    // Drain test message
    CHECK(trt_msg_peek(&m, true), "peek/drain message from queue");
    CHECK(m.message == 0x0400, "drained message matches posted opcode");

    // 3. HWND_MESSAGE offscreen message-only window creation
    void* msg_wnd = trt_CreateWindowExW(0, reinterpret_cast<const u16*>(u"STATIC"),
                                        reinterpret_cast<const u16*>(u"MsgOnlyWnd"),
                                        0, 0, 0, 0, 0,
                                       (void*)(uintptr_t)-3, nullptr, nullptr, nullptr);
    CHECK(msg_wnd != nullptr, "CreateWindowExW succeeds for HWND_MESSAGE parent");

    // 4. dxil_lower.py modified MD5 hash check
    int py_rc = system("python3 tools/dxil_lower.py --test-hash >/dev/null 2>&1");
    CHECK(py_rc == 0, "tools/dxil_lower.py modified MD5 container validator hash executes cleanly");
  }

  // == 22. Title Profiles, Factorio Discovery & Unreal Engine.ini Synthesis ==
  {
    printf("\n== 22. Title Profiles, Factorio Discovery & Unreal Engine.ini Synthesis ==\n");

    // 1. Factorio (AppID 427520, bin/x64/factorio.exe)
    const std::string fac_root = "tests/out/fixture_factorio";
    std::filesystem::remove_all(fac_root);
    std::filesystem::create_directories(fac_root + "/bin/x64");
    make_pe_with_imports(fac_root + "/bin/x64/factorio.exe", 0x20b, {"kernel32.dll", "d3d11.dll"});
    make_fake_file(fac_root + "/steam_appid.txt", "427520\n");
    trt_engine_profile prof_fac{};
    CHECK(trt_synthesize_engine(fac_root.c_str(), nullptr, &prof_fac), "synthesize Factorio");
    CHECK(prof_fac.main_exe_rel == "bin/x64/factorio.exe" || prof_fac.main_exe_rel == "bin\\x64\\factorio.exe",
          "Factorio candidate discovery picks bin/x64/factorio.exe");
    CHECK(prof_fac.preferred_gfx == TRT_GFX_D3D11, "Factorio prefers D3D11");

    // 2. Unreal Engine.ini XInput controller polling synthesis
    const std::string ue_c = "tests/out/fixture_ue_c";
    std::filesystem::remove_all(ue_c);
    std::filesystem::create_directories(ue_c);
    trt_engine_profile prof_ue{};
    prof_ue.engine_type = TRT_ENGINE_UNREAL;
    prof_ue.game_name = "TestUEGame";
    prof_ue.screen_width = 1280;
    prof_ue.screen_height = 720;
    prof_ue.fullscreen = false;

    char out_path[1024] = {};
    int wrote = trt_engine_write_user_settings(&prof_ue, ue_c.c_str(), out_path, sizeof(out_path));
    CHECK(wrote > 0, "trt_engine_write_user_settings writes platform user settings");

    const std::string ue_ini_path = ue_c + "/Users/Player/AppData/Local/TestUEGame/Saved/Config/Windows/Engine.ini";
    FILE* fe = fopen(ue_ini_path.c_str(), "rb");
    CHECK(fe != nullptr, "Engine.ini synthesized under Saved/Config/Windows");
    if (fe) {
      char buf[1024] = {};
      fread(buf, 1, sizeof(buf) - 1, fe);
      fclose(fe);
      CHECK(strstr(buf, "XInput.ForceControllerStateUpdate=1") != nullptr,
            "Engine.ini contains XInput.ForceControllerStateUpdate=1");
    }
  }

  printf("== 21. Game-needs knowledge layer ==\n");
  {
    trt_game_needs n;
    CHECK(trt_game_needs_lookup("Muck", nullptr, &n) && n.found &&
              std::string(n.engine_detail) == "Unity Mono" &&
              std::string(n.runtimes).find("vcrun2022") != std::string::npos &&
              !n.anticheat,
          "needs-db: Muck matches with Unity Mono detail and vcrun2022");
    CHECK(trt_game_needs_lookup("ELDEN RING!", nullptr, &n) && n.anticheat,
          "needs-db: name normalization finds Elden Ring and its anti-cheat");
    CHECK(trt_game_needs_lookup("Some Folder", "Muck.exe", &n) &&
              std::string(n.engine_detail) == "Unity Mono",
          "needs-db: executable stem is the fallback key");
    CHECK(!trt_game_needs_lookup("Definitely Not A Game 98765", nullptr, &n),
          "needs-db: unknown titles do not match");
    CHECK(trt_game_needs_lookup_for_app(3146520, "Muck", "Muck.exe", &n) &&
              !n.anticheat && std::string(n.sources).find("steamdb.info") != std::string::npos,
          "needs-db: the installed Steam AppID wins and keeps its provenance");
    CHECK(!trt_game_needs_lookup_for_app(99999999, "ELDEN RING!", "EldenRing.exe", &n),
          "needs-db: an unknown explicit AppID cannot inherit a different game's profile");
    CHECK(trt_game_needs_lookup("Rivals of Aether II", nullptr, &n),
          "needs-db: alternate title names remain associated with the same AppID");

    mkdir("tests/out/needs_games", 0755);
    const std::string root = "tests/out/needs_games/Muck";
    mkdir(root.c_str(), 0755);
    make_pe_with_imports(root + "/Muck.exe", 0x20b,
                         {"UnityPlayer.dll", "d3d11.dll"});
    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(root.c_str(), "Muck.exe", &prof),
          "needs-db: synthesis runs for a database title");
    CHECK(prof.needs_engine_detail == "Unity Mono" &&
              std::find(prof.needs_runtimes.begin(), prof.needs_runtimes.end(),
                        "vcrun2022") != prof.needs_runtimes.end(),
          "needs-db: profile carries the record's runtimes");
    CHECK(std::find(prof.needs_bridge_hints.begin(), prof.needs_bridge_hints.end(),
                    "msvcp140.dll:bridge_msvcrt") != prof.needs_bridge_hints.end() &&
              std::find(prof.synthetic_shims.begin(), prof.synthetic_shims.end(),
                        "msvcp140.dll:bridge_msvcrt") == prof.synthetic_shims.end(),
          "needs-db: recipe hints are separate from active translation layers");

    const std::string overlay = "tests/out/needs_games/overlay";
    const std::string reports = "tests/out/needs_games/reports";
    std::filesystem::create_directories(overlay);
    std::filesystem::create_directories(reports);
    const auto altered = overlay + "/Engine.exe";
    make_pe_with_imports(altered, 0x10b, {"opengl32.dll", "Helper.dll"});
    make_pe_with_imports(overlay + "/Helper.dll", 0x10b, {"d3dcompiler_42.dll"});
    trt_mounted_launch launch{
        "Mounted title", root.c_str(), "bin/Engine.exe", altered.c_str(),
        reports.c_str(), 3146520, false,
    };
    trt_engine_profile mounted_profile;
    CHECK(trt_synthesize_mounted_launch(&launch, &mounted_profile) &&
              mounted_profile.is_pe32 &&
              mounted_profile.main_exe_rel == "bin/Engine.exe" &&
              mounted_profile.main_exe_abs == altered &&
              mounted_profile.game_name == "Mounted title" &&
              mounted_profile.steam_appid == 3146520 &&
              std::binary_search(mounted_profile.startup_modules.begin(),
                                 mounted_profile.startup_modules.end(), "d3dcompiler_42.dll"),
          "mounted launch scans the override and its sibling DLL while keeping install identity");
    CHECK(std::filesystem::exists(reports + "/.tiramisu/profile.json"),
          "mounted launch stores diagnostics in its writable profile");
    launch.disc_image = true;
    CHECK(trt_synthesize_mounted_launch(&launch, &mounted_profile) &&
              mounted_profile.main_exe_rel == "bin/Engine.exe" &&
              mounted_profile.main_exe_abs == altered &&
              mounted_profile.steam_appid == 3146520 &&
              std::binary_search(mounted_profile.startup_modules.begin(),
                                 mounted_profile.startup_modules.end(), "d3dcompiler_42.dll"),
          "mounted disc follows materialized sibling DLL imports while keeping install identity");
    const auto disc_base = overlay + "/disc-original";
    std::filesystem::create_directories(disc_base);
    make_pe_with_imports(altered, 0x10b, {"Helper.dll", "Other.dll"});
    make_pe_with_imports(disc_base + "/Helper.dll", 0x10b, {"unused.dll"});
    make_pe_with_imports(disc_base + "/Other.dll", 0x10b, {"dsound.dll"});
    launch.disc_exe_dir = disc_base.c_str();
    CHECK(trt_synthesize_mounted_launch(&launch, &mounted_profile) &&
              std::binary_search(mounted_profile.startup_modules.begin(),
                                 mounted_profile.startup_modules.end(), "d3dcompiler_42.dll") &&
              std::binary_search(mounted_profile.startup_modules.begin(),
                                 mounted_profile.startup_modules.end(), "dsound.dll") &&
              !std::binary_search(mounted_profile.startup_modules.begin(),
                                  mounted_profile.startup_modules.end(), "unused.dll"),
          "disc overlays take precedence and retain access to original sibling DLLs");

    const std::string er = "tests/out/needs_games/Elden Ring";
    mkdir(er.c_str(), 0755);
    make_pe_with_imports(er + "/EldenRing.exe", 0x20b,
                         {"d3d12.dll", "dxgi.dll"});
    trt_engine_profile er_prof;
    CHECK(trt_synthesize_engine(er.c_str(), "EldenRing.exe", &er_prof) &&
              er_prof.needs_anticheat,
          "needs-db: Elden Ring profile is flagged for anti-cheat");
    trt_host_caps none{};
    trt_preflight_report rep;
    trt_engine_launch_preflight(&er_prof, &none, &rep);
    CHECK((rep.blockers & TRT_PRE_ANTI_CHEAT) != 0,
          "needs-db: preflight blocks on database-known anti-cheat");
  }

  printf("== 22. Game-needs enforcement (preflight) ==\n");
  {
    trt_game_needs n;
    CHECK(trt_game_needs_lookup("Hades", nullptr, &n) &&
              std::string(n.runtimes).find("d3dcompiler_47") !=
                  std::string::npos,
          "needs-db: mined record merged in (Hades carries d3dcompiler_47)");
    CHECK(trt_game_needs_lookup("Rivals of Aether 2", nullptr, &n),
          "needs-db: digit alias finds the roman-numeral record");

    const std::string root = "tests/out/needs_games/Terraria";
    mkdir(root.c_str(), 0755);
    make_pe_with_imports(root + "/Terraria.exe", 0x20b,
                         {"Microsoft.Xna.Framework.dll", "d3d9.dll"});
    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(root.c_str(), "Terraria.exe", &prof) &&
              std::find(prof.needs_runtimes.begin(), prof.needs_runtimes.end(),
                        "xna") != prof.needs_runtimes.end(),
          "needs-db: Terraria profile carries the xna runtime");
    trt_host_caps none{};
    trt_preflight_report rep;
    trt_engine_launch_preflight(&prof, &none, &rep);
    CHECK((rep.blockers & TRT_PRE_UNMET_NEEDS) != 0,
          "needs-db: xna is unmet without a Mono host");
    trt_host_caps with_mono{};
    with_mono.mono_host = 1;
    trt_preflight_report rep2;
    trt_engine_launch_preflight(&prof, &with_mono, &rep2);
    CHECK((rep2.blockers & TRT_PRE_UNMET_NEEDS) == 0,
          "needs-db: the Mono host satisfies the xna need");

    trt_engine_profile muck;
    CHECK(trt_synthesize_engine("tests/out/needs_games/Muck", "Muck.exe",
                                &muck),
          "needs-db: Muck re-synthesizes");
    trt_preflight_report rep3;
    trt_engine_launch_preflight(&muck, &none, &rep3);
    CHECK((rep3.blockers & TRT_PRE_UNMET_NEEDS) == 0,
          "needs-db: Muck fixture has no startup import requiring vcrun2022");
  }

  printf("== 23. Mount composition (general, not per-game) ==\n");
  {
    const std::string root = "tests/out/needs_games/Some Unity Game";
    mkdir(root.c_str(), 0755);
    make_pe_with_imports(root + "/SomeUnityGame.exe", 0x20b,
                         {"UnityPlayer.dll", "d3d11.dll"});
    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(root.c_str(), "SomeUnityGame.exe", &prof),
          "compose: unknown Unity title synthesizes");
    CHECK(std::find(prof.needs_runtimes.begin(), prof.needs_runtimes.end(),
                    "vcrun2022") != prof.needs_runtimes.end(),
          "compose: engine profile supplies vcrun2022 without a game record");

    const std::string root2 = "tests/out/needs_games/Unknown Quest";
    mkdir(root2.c_str(), 0755);
    make_pe_with_imports(root2 + "/UnknownQuest.exe", 0x20b,
                         {"d3d11.dll", "zlib99.dll"});
    trt_engine_profile prof2;
    CHECK(trt_synthesize_engine(root2.c_str(), "UnknownQuest.exe", &prof2),
          "compose: unknown title synthesizes");
    CHECK(std::find(prof2.synthesized_modules.begin(),
                    prof2.synthesized_modules.end(), "zlib99.dll") !=
              prof2.synthesized_modules.end(),
          "compose: unserviceable import is mounted on a synthesized shim");
    CHECK(std::find(prof2.synthetic_shims.begin(), prof2.synthetic_shims.end(),
                    "zlib99.dll:synth_stub") != prof2.synthetic_shims.end(),
          "compose: shim list carries the synthesized mount for the loader");
    CHECK(std::find(prof2.synthesized_modules.begin(),
                    prof2.synthesized_modules.end(), "d3d11.dll") ==
              prof2.synthesized_modules.end(),
          "compose: serviced modules are not shimmed");
  }

  printf("== 24. Per-game overrides wired + unmet runtimes launch on shims ==\n");
  {
    // (a) Old records parse with the new columns (empty, no behavior change).
    trt_game_needs n;
    CHECK(trt_game_needs_lookup("Muck", nullptr, &n) && n.found &&
              (!n.dll_overrides || !n.dll_overrides[0]) &&
              (!n.env_flags || !n.env_flags[0]),
          "overrides: old records parse with empty dll_overrides/env_flags");

    // (b) Fixture record merges end to end: overrides reach the mount and
    // the profile; env flags reach the profile for the host to apply.
    const std::string root = "tests/out/needs_games/Override Test Game";
    mkdir(root.c_str(), 0755);
    make_pe_with_imports(root + "/OverrideTestGame.exe", 0x20b, {"d3d11.dll"});
    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(root.c_str(), "OverrideTestGame.exe", &prof),
          "overrides: fixture title synthesizes");
    CHECK(std::find(prof.needs_dll_overrides.begin(), prof.needs_dll_overrides.end(),
                    "zlib99.dll:bridge_zlib") != prof.needs_dll_overrides.end(),
          "overrides: profile carries the record's dll_overrides");
    CHECK(std::find(prof.needs_env_flags.begin(), prof.needs_env_flags.end(),
                    "TIRAMISU_TEST_FLAG=override-24") != prof.needs_env_flags.end(),
          "overrides: profile carries the record's env_flags");
    CHECK(std::find(prof.synthetic_shims.begin(), prof.synthetic_shims.end(),
                    "zlib99.dll:bridge_zlib") != prof.synthetic_shims.end(),
          "overrides: dll_override reaches the mount as a shim");
    {
      FILE* pj = fopen((root + "/.tiramisu/profile.json").c_str(), "r");
      CHECK(pj != nullptr, "overrides: profile.json is written for the fixture");
      std::string text;
      if (pj) {
        char buf[1024];
        size_t got;
        while ((got = fread(buf, 1, sizeof(buf), pj)) > 0) text.append(buf, got);
        fclose(pj);
      }
      CHECK(text.find("zlib99.dll:bridge_zlib") != std::string::npos &&
                text.find("TIRAMISU_TEST_FLAG=override-24") != std::string::npos,
            "overrides: profile.json records dll_overrides and env_flags");
    }

    // (c) Module-runtime unmet no longer blocks: physx has no bridge, so a
    // title needing it launches on synthesized shims with a note.
    trt_engine_profile phys;
    CHECK(trt_synthesize_engine("tests/out/needs_games/Unknown Quest",
                                "UnknownQuest.exe", &phys),
          "unmet-soft: unknown title re-synthesizes");
    phys.needs_runtimes.push_back("physx");
    phys.startup_modules.push_back("physxloader.dll");
    std::sort(phys.startup_modules.begin(), phys.startup_modules.end());
    trt_host_caps caps{};
    trt_preflight_report rep;
    trt_engine_launch_preflight(&phys, &caps, &rep);
    CHECK((rep.blockers & TRT_PRE_UNMET_NEEDS) == 0,
          "unmet-soft: unserviceable module runtime no longer blocks the launch");
    CHECK(std::any_of(rep.notes.begin(), rep.notes.end(),
                      [](const std::string& s) {
                        return s.find("synthesized shims") != std::string::npos;
                      }),
          "unmet-soft: the launch notes it runs on synthesized shims");

    // (d) The serviceable fix: a Unity game importing msvcp140.dll (serviced
    // via the dll_alias table) must not count vcrun2022 as unmet at all.
    const std::string root2 = "tests/out/needs_games/Unity CRT Game";
    mkdir(root2.c_str(), 0755);
    make_pe_with_imports(root2 + "/UnityCrtGame.exe", 0x20b,
                         {"UnityPlayer.dll", "d3d11.dll", "msvcp140.dll"});
    trt_engine_profile crt;
    CHECK(trt_synthesize_engine(root2.c_str(), "UnityCrtGame.exe", &crt),
          "serviceable: Unity game importing msvcp140 synthesizes");
    trt_preflight_report rep2;
    trt_engine_launch_preflight(&crt, &caps, &rep2);
    CHECK((rep2.blockers & TRT_PRE_UNMET_NEEDS) == 0 &&
              !std::any_of(rep2.notes.begin(), rep2.notes.end(),
                           [](const std::string& s) {
                             return s.find("synthesized shims") != std::string::npos &&
                                    s.find("vcrun2022") != std::string::npos;
                           }),
          "serviceable: alias-serviced CRT modules do not count as unmet");
  }

  printf("== 24b. Verdict honesty: anti-cheat/DRM/DirectPlay bits + stamp ==\n");
  {
    const std::string dir = "tests/out/verdict_honesty";
    mkdir(dir.c_str(), 0755);
    make_pe_with_imports(dir + "/Honest.exe", 0x20b, {"d3d11.dll"});
    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(dir.c_str(), "Honest.exe", &prof),
          "verdict-honesty: fixture synthesizes");
    trt_host_caps caps{};
    caps.d3d11_device = 1;
    caps.compositor = 1;
    caps.audio_device = 1;
    trt_preflight_report rep;
    trt_engine_launch_preflight(&prof, &caps, &rep);
    CHECK((rep.blockers & (TRT_PRE_ANTI_CHEAT | TRT_PRE_COPY_PROTECTION |
                           TRT_PRE_DIRECTPLAY)) == 0,
          "verdict-honesty: clean title gets no honesty blocker");

    trt_engine_profile ac = prof;
    ac.imported_modules.push_back("vanguard.dll");
    trt_engine_launch_preflight(&ac, &caps, &rep);
    CHECK((rep.blockers & TRT_PRE_ANTI_CHEAT) != 0,
          "verdict-honesty: Vanguard import blocks as anti-cheat");
    ac = prof;
    ac.anti_cheat_files.push_back("XIGNCODE3.xem");
    trt_engine_launch_preflight(&ac, &caps, &rep);
    CHECK((rep.blockers & TRT_PRE_ANTI_CHEAT) != 0,
          "verdict-honesty: XIGNCODE folder file blocks as anti-cheat");
    ac = prof;
    ac.copy_protection_markers.push_back("section .vmp0");
    trt_engine_launch_preflight(&ac, &caps, &rep);
    CHECK((rep.blockers & TRT_PRE_COPY_PROTECTION) != 0 &&
              std::string(trt_preflight_blocker_name(
                              TRT_PRE_COPY_PROTECTION)) == "copy_protection",
          "verdict-honesty: protector marker blocks as copy protection");
    ac = prof;
    ac.imported_modules.push_back("dpnet.dll");
    trt_engine_launch_preflight(&ac, &caps, &rep);
    CHECK((rep.blockers & TRT_PRE_DIRECTPLAY) != 0 &&
              std::string(trt_preflight_blocker_name(TRT_PRE_DIRECTPLAY)) ==
                  "directplay",
          "verdict-honesty: DirectPlay import blocks by name");

    // The stamp lands in profile.json with build + feed + detector.
    trt_preflight_set_build_version("0.0.0-test");
    trt_engine_launch_preflight(&prof, &caps, &rep);
    trt_preflight_set_build_version("");
    std::string text;
    if (FILE* pj = fopen((dir + "/.tiramisu/profile.json").c_str(), "r")) {
      char buf[1024];
      size_t got;
      while ((got = fread(buf, 1, sizeof(buf), pj)) > 0) text.append(buf, got);
      fclose(pj);
    }
    CHECK(text.find("\"stamp\"") != std::string::npos &&
              text.find("\"build\": \"0.0.0-test\"") != std::string::npos &&
              text.find("\"feed\"") != std::string::npos &&
              text.find("\"detector\"") != std::string::npos &&
              text.find("\"exe_size\"") != std::string::npos,
          "verdict-honesty: profile.json preflight carries the stamp");
  }

  printf("== 25. Live needs feed (fetched, overrides baked table) ==\n");
  {
    std::ifstream published("data/game-needs-feed.json", std::ios::binary);
    const std::string published_text((std::istreambuf_iterator<char>(published)),
                                     std::istreambuf_iterator<char>());
    CHECK(trt_needs_live_validate(published_text), "live-feed: published catalog validates");
    CHECK(trt_needs_live_validate(" [{\"notes\":\"\\\"game\\\"\",\"game\":\"Caf\\u00e9\"}]\n"),
          "live-feed: keys inside values and Unicode escapes are parsed correctly");
    for (const char* invalid : {R"([])", R"([{"game":"A"},])", R"([{"game":"A"}] trailing)",
                                R"([{"game":"A","runtimes":["xna",]}])",
                                R"([{"game":"A","aliases":["B"]},{"game":"B"}])",
                                R"([{"game":"A","steam_appid":9},{"game":"B","steam_appid":9}])",
                                R"([{"game":"A","game":"B"}])", R"([{"game":"\q"}])"}) {
      CHECK(!trt_needs_live_validate(invalid), "live-feed: invalid or ambiguous catalog is rejected");
    }
    CHECK(!trt_needs_live_validate(std::string(trt_needs_live_max_bytes + 1, ' ')),
          "live-feed: oversized catalog is rejected");
    const std::string feed = "tests/out/needs_games/live-feed.json";
    {
      FILE* f = fopen(feed.c_str(), "w");
      CHECK(f != nullptr, "live-feed: fixture file opens for writing");
      fputs("[{\"game\": \"Muck\", \"steam_appid\": 3146520, "
            "\"engine_detail\": \"Unity Mono (live)\", \"scripting\": \"Mono\", "
            "\"anticheat\": \"none\", \"runtimes\": [\"physx\"], "
            "\"shims\": [\"physxloader.dll:bridge_physx\"], \"notes\": \"live\", "
            "\"sources\": [\"live-test\"], \"aliases\": [], "
            "\"dll_overrides\": [], \"env_flags\": []}, "
            "{\"game\": \"Live Test Game\", \"steam_appid\": 0, "
            "\"engine_detail\": \"Live only\", \"anticheat\": \"none\", "
            "\"runtimes\": [], \"shims\": [], \"notes\": \"live\", "
            "\"sources\": [\"live-test\"], \"aliases\": [], "
            "\"dll_overrides\": [\"zlib99.dll:bridge_zlib\"], "
            "\"env_flags\": [\"TIRAMISU_TEST_FLAG=live-25\"]}]",
            f);
      fclose(f);
    }
    trt_needs_live_set_cache_path(feed.c_str());
    CHECK(trt_needs_live_generation().rfind("feed-", 0) == 0,
          "live-feed: generation identifies the loaded feed for verdict stamps");
    trt_game_needs n;
    CHECK(trt_game_needs_lookup("Muck", nullptr, &n) && n.found &&
              std::string(n.runtimes).find("physx") != std::string::npos,
          "live-feed: live record wins over the baked table for the same title");
    CHECK(trt_game_needs_lookup("Live Test Game", nullptr, &n) && n.found &&
              std::string(n.dll_overrides).find("zlib99.dll:bridge_zlib") !=
                  std::string::npos &&
              std::string(n.env_flags).find("TIRAMISU_TEST_FLAG=live-25") !=
                  std::string::npos,
          "live-feed: a title only in the live feed resolves with overrides");
    {
      FILE* bad = fopen(feed.c_str(), "w");
      CHECK(bad != nullptr, "live-feed: fixture file reopens for the corrupt case");
      fputs("this is not json", bad);
      fclose(bad);
    }
    CHECK(trt_game_needs_lookup("Muck", nullptr, &n) && n.found &&
              std::string(n.runtimes).find("vcrun2022") != std::string::npos,
          "live-feed: a corrupt live file falls back to the baked table");
    CHECK(trt_needs_live_generation() == "baked",
          "live-feed: corrupt feed generation falls back to baked");
    trt_needs_live_reset_for_test();
    CHECK(trt_needs_live_generation() == "baked",
          "live-feed: reset generation is baked");
  }

  printf("== 26. Per-game TFX defaults in needs DB + live feed ==\n");
  {
    // (a) Default/legacy baked records leave TFX off while preserving per-game mode hints.
    trt_game_needs n;
    CHECK(trt_game_needs_lookup("Muck", nullptr, &n) && n.found &&
              !n.tfx_upscale && n.tfx_mode && strcmp(n.tfx_mode, "auto") == 0 &&
              n.tfx_internal_width == 0 && n.tfx_internal_height == 0,
          "tfx-needs: legacy baked record defaults to tfx_upscale=false, mode=auto");
    CHECK(trt_game_needs_lookup("Undertale", nullptr, &n) && n.found &&
              !n.tfx_upscale && n.tfx_mode && strcmp(n.tfx_mode, "integer") == 0 &&
              n.tfx_internal_width == 0 && n.tfx_internal_height == 0,
          "tfx-needs: pixel-art baked record keeps tfx_upscale=false with integer mode hint");

    // (b) TFX fixture row ("tfxtestgame"): lookup returns TFX fields and
    // trt_synthesize_engine records them on the profile + profile.json.
    CHECK(trt_game_needs_lookup("TFX Test Game", nullptr, &n) && n.found &&
              n.tfx_upscale && n.tfx_mode && strcmp(n.tfx_mode, "fsr1") == 0 &&
              n.tfx_internal_width == 1280 && n.tfx_internal_height == 720,
          "tfx-needs: fixture lookup returns tfx_upscale=true, mode=fsr1, 1280x720");

    const std::string root = "tests/out/needs_games/TFX Test Game";
    mkdir(root.c_str(), 0755);
    make_pe_with_imports(root + "/TfxTestGame.exe", 0x20b, {"d3d11.dll"});
    trt_engine_profile prof;
    CHECK(trt_synthesize_engine(root.c_str(), "TfxTestGame.exe", &prof),
          "tfx-needs: fixture title synthesizes");
    CHECK(prof.needs_tfx_upscale == true &&
              prof.needs_tfx_mode == "fsr1" &&
              prof.needs_tfx_internal_width == 1280 &&
              prof.needs_tfx_internal_height == 720,
          "tfx-needs: profile records TFX defaults from needs DB");
    {
      FILE* pj = fopen((root + "/.tiramisu/profile.json").c_str(), "r");
      CHECK(pj != nullptr, "tfx-needs: profile.json is written for TFX fixture");
      std::string text;
      if (pj) {
        char buf[1024];
        size_t got;
        while ((got = fread(buf, 1, sizeof(buf), pj)) > 0) text.append(buf, got);
        fclose(pj);
      }
      CHECK(text.find("\"tfx\": { \"upscale\": true, \"mode\": \"fsr1\", "
                      "\"internal_width\": 1280, \"internal_height\": 720 }") !=
                std::string::npos,
            "tfx-needs: profile.json records TFX fields");
    }

    // (c) Live-feed validation + override for TFX fields.
    CHECK(!trt_needs_live_validate(R"([{"game":"BadMode","tfx_mode":"dlss"}])"),
          "tfx-needs: live feed rejects invalid tfx_mode");
    CHECK(!trt_needs_live_validate(R"([{"game":"BadWidth","tfx_internal_width":7680}])"),
          "tfx-needs: live feed rejects out-of-range tfx_internal_width");
    const std::string feed = "tests/out/needs_games/live-tfx-feed.json";
    {
      FILE* f = fopen(feed.c_str(), "w");
      CHECK(f != nullptr, "tfx-needs: live TFX fixture opens for writing");
      if (f) {
        fputs("[{\"game\": \"TFX Live Game\", \"steam_appid\": 0, "
              "\"engine_detail\": \"Live TFX\", \"anticheat\": \"none\", "
              "\"runtimes\": [], \"shims\": [], \"notes\": \"live\", "
              "\"sources\": [\"live-test\"], \"aliases\": [], "
              "\"dll_overrides\": [], \"env_flags\": [], "
              "\"tfx_upscale\": true, \"tfx_mode\": \"integer\", "
              "\"tfx_internal_width\": 960, \"tfx_internal_height\": 540}]",
              f);
        fclose(f);
      }
    }
    trt_needs_live_set_cache_path(feed.c_str());
    CHECK(trt_game_needs_lookup("TFX Live Game", nullptr, &n) && n.found &&
              n.tfx_upscale && n.tfx_mode && strcmp(n.tfx_mode, "integer") == 0 &&
              n.tfx_internal_width == 960 && n.tfx_internal_height == 540,
          "tfx-needs: live feed resolves TFX overrides");
    trt_needs_live_reset_for_test();
  }

  // ---- Phase 3: Data-driven TFX Frame Generation profiles ------------------
  {
    trt_game_needs cuphead{}, celeste{}, ror2{}, tfx_test{};
    CHECK(trt_game_needs_lookup("Cuphead", nullptr, &cuphead) && cuphead.found &&
              cuphead.tfx_fg_enabled && cuphead.tfx_fg_depth &&
              strcmp(cuphead.tfx_fg_depth, "flow-only") == 0 &&
              cuphead.tfx_fg_reason && cuphead.tfx_fg_reason[0] != '\0',
          "tfx-fg-profiles: Cuphead seeded enabled (flow-only) with reason");
    CHECK(trt_game_needs_lookup("Celeste", nullptr, &celeste) && celeste.found &&
              !celeste.tfx_fg_enabled && celeste.tfx_fg_depth &&
              strcmp(celeste.tfx_fg_depth, "flow-only") == 0 &&
              celeste.tfx_fg_reason && strstr(celeste.tfx_fg_reason, "60fps") != nullptr,
          "tfx-fg-profiles: Celeste seeded disabled (60fps FNA) with reason");
    CHECK(trt_game_needs_lookup("Risk of Rain 2", nullptr, &ror2) && ror2.found &&
              ror2.tfx_fg_enabled && ror2.tfx_fg_depth &&
              strcmp(ror2.tfx_fg_depth, "depth") == 0 &&
              ror2.tfx_fg_reason && ror2.tfx_fg_reason[0] != '\0',
          "tfx-fg-profiles: Risk of Rain 2 seeded enabled (depth) with reason");
    CHECK(trt_game_needs_lookup("TFX Test Game", nullptr, &tfx_test) && tfx_test.found &&
              tfx_test.tfx_fg_enabled && tfx_test.tfx_fg_depth &&
              strcmp(tfx_test.tfx_fg_depth, "depth") == 0,
          "tfx-fg-profiles: TFX Test Game seeded enabled (depth)");

    // Live validation accepts valid tfx_fg_* fields and rejects invalid depth token
    CHECK(trt_needs_live_validate(
              R"([{"game":"FGValid","tfx_fg_enabled":true,"tfx_fg_depth":"depth","tfx_fg_reason":"verified 30fps"}])"),
          "tfx-fg-profiles: live feed accepts valid tfx_fg_enabled/depth/reason");
    CHECK(!trt_needs_live_validate(
              R"([{"game":"FGBadDepth","tfx_fg_enabled":true,"tfx_fg_depth":"stereo"}])"),
          "tfx-fg-profiles: live feed rejects invalid tfx_fg_depth value");

    // Profile synthesizer propagates tfx_fg fields and writes "tfx_fg" block into profile.json
    const std::string cup_dir = "tests/out/test_synth_tfx_cuphead";
    mkdir(cup_dir.c_str(), 0755);
    const std::string cup_exe = cup_dir + "/Cuphead.exe";
    make_pe_with_imports(cup_exe, 0x20b, {"UnityPlayer.dll", "d3d11.dll"});
    trt_engine_profile cup_prof{};
    CHECK(trt_synthesize_engine(cup_dir.c_str(), "Cuphead.exe", &cup_prof) &&
              cup_prof.needs_tfx_fg_enabled &&
              cup_prof.needs_tfx_fg_depth == "flow-only" &&
              !cup_prof.needs_tfx_fg_reason.empty(),
          "tfx-fg-profiles: Cuphead synthesized profile enables TFX FG (flow-only)");
    std::string cup_json;
    {
      FILE* f = fopen((cup_dir + "/.tiramisu/profile.json").c_str(), "rb");
      CHECK(f != nullptr, "tfx-fg-profiles: Cuphead profile.json written");
      if (f) {
        char buf[8192];
        size_t nread = fread(buf, 1, sizeof(buf) - 1, f);
        buf[nread] = 0;
        cup_json = buf;
        fclose(f);
      }
    }
    CHECK(cup_json.find("\"tfx_fg\": { \"enabled\": true, \"depth\": \"flow-only\"") !=
              std::string::npos,
          "tfx-fg-profiles: profile.json records tfx_fg metadata without breaking tfx block");

    const std::string cel_dir = "tests/out/test_synth_tfx_celeste";
    mkdir(cel_dir.c_str(), 0755);
    const std::string cel_exe = cel_dir + "/Celeste.exe";
    make_pe_with_imports(cel_exe, 0x20b, {"mscoree.dll"});
    trt_engine_profile cel_prof{};
    CHECK(trt_synthesize_engine(cel_dir.c_str(), "Celeste.exe", &cel_prof) &&
              !cel_prof.needs_tfx_fg_enabled &&
              cel_prof.needs_tfx_fg_depth == "flow-only" &&
              cel_prof.needs_tfx_fg_reason.find("60fps") != std::string::npos,
          "tfx-fg-profiles: Celeste synthesized profile keeps TFX FG disabled");

    const std::string ror_dir = "tests/out/test_synth_tfx_ror2";
    mkdir(ror_dir.c_str(), 0755);
    const std::string ror_exe = ror_dir + "/Risk of Rain 2.exe";
    make_pe_with_imports(ror_exe, 0x20b, {"UnityPlayer.dll", "d3d11.dll"});
    trt_engine_profile ror_prof{};
    CHECK(trt_synthesize_engine(ror_dir.c_str(), "Risk of Rain 2.exe", &ror_prof) &&
              ror_prof.needs_tfx_fg_enabled &&
              ror_prof.needs_tfx_fg_depth == "depth",
          "tfx-fg-profiles: Risk of Rain 2 synthesized profile records depth mode");
  }


  // --- W2 Lane E hardening: uppercase .EXE stem scoring & legacy VA delay-load scan ---
  {
    const std::string up_dir = "tests/out/MyUpperGame";
    mkdir(up_dir.c_str(), 0755);
    const std::string up_exe = up_dir + "/MyUpperGame.EXE";
    const std::string helper_exe = up_dir + "/HelperTool.exe";
    make_pe_with_imports(up_exe, 0x20b, {"d3d11.dll"});
    make_pe_with_imports(helper_exe, 0x20b, {"kernel32.dll"});
    trt_engine_profile up_prof{};
    CHECK(trt_synthesize_engine(up_dir.c_str(), nullptr, &up_prof) &&
              up_prof.main_exe_rel == "MyUpperGame.EXE",
          "w2-hardening: uppercase .EXE filename matches game name stem");
  }
  {
    // Legacy VA-based (attributes==0) PE32 delay-load descriptor scanned by trt_pe_scan_import_modules
    const std::string va_path = "tests/out/test_synth_legacy_delay.exe";
    std::vector<u8> pe(0x1000, 0);
    pe[0] = 'M'; pe[1] = 'Z';
    const u32 lfanew = 0x80u;
    memcpy(pe.data() + 0x3C, &lfanew, 4);
    memcpy(pe.data() + 0x80, "PE\0\0", 4);
    const u16 machine = 0x014cu, nsec = 1u, opt_sz = 224u, fchars = 0x0102u;
    memcpy(pe.data() + 0x84, &machine, 2);
    memcpy(pe.data() + 0x86, &nsec, 2);
    memcpy(pe.data() + 0x94, &opt_sz, 2);
    memcpy(pe.data() + 0x96, &fchars, 2);
    const u16 magic = 0x010bu;
    const u32 img_base = 0x00400000u, sec_align = 0x1000u, file_align = 0x200u;
    const u32 sz_img = 0x2000u, sz_hdr = 0x400u, n_rva = 16u;
    memcpy(pe.data() + 0x98, &magic, 2);
    memcpy(pe.data() + 0x98 + 28, &img_base, 4);
    memcpy(pe.data() + 0x98 + 32, &sec_align, 4);
    memcpy(pe.data() + 0x98 + 36, &file_align, 4);
    memcpy(pe.data() + 0x98 + 56, &sz_img, 4);
    memcpy(pe.data() + 0x98 + 60, &sz_hdr, 4);
    memcpy(pe.data() + 0x98 + 92, &n_rva, 4);
    // Delay-import directory (index 13) at RVA 0x1000, size 64
    const u32 dd_va = 0x1000u, dd_sz = 64u;
    memcpy(pe.data() + 0x98 + 96 + 13 * 8, &dd_va, 4);
    memcpy(pe.data() + 0x98 + 96 + 13 * 8 + 4, &dd_sz, 4);
    const size_t sh_off = 0x98 + 224;
    memcpy(pe.data() + sh_off, ".rdata\0", 8);
    const u32 vsize = 0x1000u, vaddr = 0x1000u, rsize = 0x600u, roff = 0x400u, sch = 0x40000040u;
    memcpy(pe.data() + sh_off + 8, &vsize, 4);
    memcpy(pe.data() + sh_off + 12, &vaddr, 4);
    memcpy(pe.data() + sh_off + 16, &rsize, 4);
    memcpy(pe.data() + sh_off + 20, &roff, 4);
    memcpy(pe.data() + sh_off + 36, &sch, 4);
    // Delay descriptor at file 0x400 (RVA 0x1000): attributes=0 (VA-based), name_va=0x00401080
    const u32 attrs = 0u, name_va = img_base + 0x1080u;
    memcpy(pe.data() + 0x400u + 0, &attrs, 4);
    memcpy(pe.data() + 0x400u + 4, &name_va, 4);
    memcpy(pe.data() + 0x480u, "xinput1_3.dll", 14);
    FILE* vf = fopen(va_path.c_str(), "wb");
    if (vf) {
      fwrite(pe.data(), 1, pe.size(), vf);
      fclose(vf);
    }
    char csv[256] = {};
    const int nmods = trt_pe_scan_import_modules(va_path.c_str(), csv, sizeof(csv));
    CHECK(nmods == 1 && strcmp(csv, "xinput1_3.dll") == 0,
          "w2-hardening: legacy VA-based delay-load descriptor module scanned");
  }

  printf("== 25. .NET 6/8 CoreCLR apphost detection & W^X env ==\n");
  {
    const std::string dotnet_root = "tests/out/dotnet_core";
    std::filesystem::remove_all(dotnet_root);
    auto has_flag = [](const trt_engine_profile& p, const char* flag) {
      return std::find(p.needs_env_flags.begin(), p.needs_env_flags.end(),
                       flag) != p.needs_env_flags.end();
    };

    // (a) Stardew Valley 1.6-style self-contained .NET 6 apphost: native
    //     apphost imports hostfxr.dll, hostfxr imports coreclr.dll, and a
    //     runtimeconfig.json sits beside the exe.
    const std::string stardew = dotnet_root + "/Stardew Valley";
    std::filesystem::create_directories(stardew + "/Content");
    make_pe_with_imports(stardew + "/Stardew Valley.exe", 0x20b,
                         {"hostfxr.dll", "d3d11.dll"});
    make_pe_with_imports(stardew + "/hostfxr.dll", 0x20b, {"coreclr.dll"});
    make_pe_with_imports(stardew + "/coreclr.dll", 0x20b, {"kernel32.dll"});
    make_pe_with_imports(stardew + "/MonoGame.Framework.dll", 0x20b,
                         {"kernel32.dll"});
    make_fake_file(stardew + "/Stardew Valley.runtimeconfig.json",
                   "{\"runtimeOptions\":{\"tfm\":\"net6.0\",\"framework\":"
                   "{\"name\":\"Microsoft.NETCore.App\",\"version\":\"6.0.0\"}}}");
    make_fake_file(stardew + "/steam_appid.txt", "413150\n");
    trt_engine_profile stardew_prof{};
    CHECK(trt_synthesize_engine(stardew.c_str(), nullptr, &stardew_prof),
          "dotnet-core: Stardew Valley 1.6 apphost synthesizes");
    CHECK(stardew_prof.is_dotnet_core &&
              stardew_prof.dotnet_runtimeconfig ==
                  "Stardew Valley.runtimeconfig.json",
          "dotnet-core: runtimeconfig.json detects the .NET 6 apphost");
    CHECK(has_flag(stardew_prof, "DOTNET_EnableWriteXorExecute=1") &&
              has_flag(stardew_prof, "COMPlus_EnableWriteXorExecute=1") &&
              has_flag(stardew_prof, "DOTNET_TieredCompilation=0"),
          "dotnet-core: CoreCLR title gets W^X guest env flags");
    bool hostfxr_bundled = false, coreclr_bundled = false;
    for (const auto& dep : stardew_prof.dependencies) {
      if (dep.module == "hostfxr.dll" &&
          dep.probe == trt_import_probe::bundled)
        hostfxr_bundled = true;
      if (dep.module == "coreclr.dll" &&
          dep.probe == trt_import_probe::bundled &&
          dep.requester == "hostfxr.dll")
        coreclr_bundled = true;
    }
    CHECK(hostfxr_bundled && coreclr_bundled,
          "dotnet-core: hostfxr.dll and coreclr.dll imports resolve as bundled DLLs");
    CHECK(std::find(stardew_prof.synthesized_modules.begin(),
                    stardew_prof.synthesized_modules.end(),
                    "hostfxr.dll") == stardew_prof.synthesized_modules.end() &&
              std::find(stardew_prof.synthesized_modules.begin(),
                        stardew_prof.synthesized_modules.end(),
                        "coreclr.dll") == stardew_prof.synthesized_modules.end(),
          "dotnet-core: bundled CoreCLR modules are not replaced by stubs");
    {
      std::ifstream pj(stardew + "/.tiramisu/profile.json");
      std::string js((std::istreambuf_iterator<char>(pj)),
                     std::istreambuf_iterator<char>());
      CHECK(js.find("\"dotnet_core\": {\"detected\": true, "
                    "\"runtimeconfig\": \"Stardew Valley.runtimeconfig.json\"}") !=
                std::string::npos,
            "dotnet-core: profile.json records CoreCLR detection and evidence");
      CHECK(js.find("DOTNET_EnableWriteXorExecute=1") != std::string::npos &&
                js.find("COMPlus_EnableWriteXorExecute=1") != std::string::npos,
            "dotnet-core: profile.json records the injected W^X guest env flags");
    }

    // (b) Modern MonoGame on .NET 8: runtimeconfig.json alone, no bundled
    //     hostfxr/coreclr DLLs yet.
    const std::string net8 = dotnet_root + "/ModernMonoGame";
    std::filesystem::create_directories(net8);
    make_pe_with_imports(net8 + "/ModernMonoGame.exe", 0x20b, {"d3d11.dll"});
    make_fake_file(net8 + "/ModernMonoGame.runtimeconfig.json",
                   "{\"runtimeOptions\":{\"tfm\":\"net8.0\"}}");
    trt_engine_profile net8_prof{};
    CHECK(trt_synthesize_engine(net8.c_str(), "ModernMonoGame.exe", &net8_prof) &&
              net8_prof.is_dotnet_core,
          "dotnet-core: .NET 8 runtimeconfig-only title is detected");
    CHECK(has_flag(net8_prof, "DOTNET_EnableWriteXorExecute=1") &&
              has_flag(net8_prof, "COMPlus_EnableWriteXorExecute=1"),
          "dotnet-core: .NET 8 runtimeconfig-only title gets W^X guest env flags");

    // (c) hostfxr.dll / coreclr.dll presence alone (no runtimeconfig).
    const std::string fxr = dotnet_root + "/HostFxrOnly";
    std::filesystem::create_directories(fxr);
    make_pe_with_imports(fxr + "/HostFxrOnly.exe", 0x20b, {"d3d11.dll"});
    make_pe_with_imports(fxr + "/hostfxr.dll", 0x20b, {"d3d11.dll"});
    make_pe_with_imports(fxr + "/coreclr.dll", 0x20b, {"d3d11.dll"});
    trt_engine_profile fxr_prof{};
    CHECK(trt_synthesize_engine(fxr.c_str(), "HostFxrOnly.exe", &fxr_prof) &&
              fxr_prof.is_dotnet_core &&
              fxr_prof.dotnet_runtimeconfig.empty(),
          "dotnet-core: hostfxr.dll/coreclr.dll presence alone detects CoreCLR");
    CHECK(has_flag(fxr_prof, "DOTNET_EnableWriteXorExecute=1") &&
              has_flag(fxr_prof, "COMPlus_EnableWriteXorExecute=1"),
          "dotnet-core: hostfxr/coreclr-only title gets W^X guest env flags");

    // (d) Plain native title stays unflagged.
    const std::string vanilla = dotnet_root + "/VanillaNative";
    std::filesystem::create_directories(vanilla);
    make_pe_with_imports(vanilla + "/VanillaNative.exe", 0x20b, {"d3d11.dll"});
    trt_engine_profile vanilla_prof{};
    CHECK(trt_synthesize_engine(vanilla.c_str(), "VanillaNative.exe",
                                &vanilla_prof) &&
              !vanilla_prof.is_dotnet_core,
          "dotnet-core: plain native title is not flagged as CoreCLR");
    CHECK(!has_flag(vanilla_prof, "DOTNET_EnableWriteXorExecute=1") &&
              !has_flag(vanilla_prof, "COMPlus_EnableWriteXorExecute=1"),
          "dotnet-core: plain native title gets no CoreCLR W^X env flags");
  }

  printf("== 27. Fake-success audit: unresolved imports, STUB routes, COM, PE32 ==\n");
  {
    typedef uint64_t (TRT_STDCALL *audit_fn)();
    auto no_pseudo = [](uint64_t v) {
      return (v & 0xFF000000ULL) != 0x77000000ULL;
    };

    // (a) Direct honest-fail values: no pseudo-handle, no blanket TRUE, no
    // S_OK for COM/HRESULT families, no universal-COM interface pointer.
    CHECK(trt_dynamic_honest_fail_return("audit_fake.dll", "CreateMagicPortal") == 0 &&
              trt_dynamic_honest_fail_return("audit_fake.dll", "OpenMagicPortal") == 0 &&
              trt_dynamic_honest_fail_return("audit_fake.dll", "VirtualAlloc") == 0 &&
              trt_dynamic_honest_fail_return("bink2w64.dll", "BinkOpen") == 0,
          "audit: handle creators honest-fail NULL (no 0x77000000 pseudo-handle)");
    CHECK(trt_dynamic_honest_fail_return("audit_fake.dll", "IsMagicEnabled") == 0 &&
              trt_dynamic_honest_fail_return("audit_fake.dll", "SetMagicFeature") == 0 &&
              trt_dynamic_honest_fail_return("kernel32.dll", "QueryPerformanceCounter") == 0 &&
              trt_dynamic_honest_fail_return("user32.dll", "GetSystemMetrics") == 0 &&
              trt_dynamic_honest_fail_return("kernel32.dll", "GetVersionExW") == 0,
          "audit: BOOL/query/property calls honest-fail FALSE/0 (no blanket TRUE/version)");
    CHECK(trt_dynamic_honest_fail_return("ole32.dll", "CoCreateInstance") ==
              (uint64_t)(int64_t)(int32_t)0x80004001 &&
              trt_dynamic_honest_fail_return("ole32.dll", "CoGetClassObject") ==
              (uint64_t)(int64_t)(int32_t)0x80004001 &&
              trt_dynamic_honest_fail_return("ole32.dll", "CoCreateFreeThreadedMarshaler") ==
              (uint64_t)(int64_t)(int32_t)0x80004001 &&
              trt_dynamic_honest_fail_return("d3d11.dll", "D3D11CreateDevice") ==
              (uint64_t)(int64_t)(int32_t)0x80004001 &&
              trt_dynamic_honest_fail_return("dxgi.dll", "CreateDXGIFactory2") ==
              (uint64_t)(int64_t)(int32_t)0x80004001 &&
              trt_dynamic_honest_fail_return("xaudio2_9.dll", "XAudio2Create") ==
              (uint64_t)(int64_t)(int32_t)0x80004001 &&
              trt_dynamic_honest_fail_return("mfplat.dll", "MFStartup") ==
              (uint64_t)(int64_t)(int32_t)0x80004001,
          "audit: missing COM/HRESULT creators honest-fail E_NOTIMPL (no universal S_OK)");
    CHECK(trt_dynamic_honest_fail_return("steam_api64.dll", "SteamAPI_Init") == 0 &&
              trt_dynamic_honest_fail_return("steam_api64.dll", "SteamInternal_CreateInterface") == 0 &&
              trt_dynamic_honest_fail_return("steam_api64.dll", "SteamFriends") == 0 &&
              trt_dynamic_honest_fail_return("steam_api64.dll", "SteamAPI_RestartAppIfNecessary") == 0 &&
              trt_dynamic_honest_fail_return("steam_api64.dll", "SteamAPI_InitFlat") == 1,
          "audit: Steam auth/import surface never returns a COM pointer or live client");
    CHECK(trt_dynamic_honest_fail_return("fmod.dll", "FMOD_System_Create") == 64 &&
              trt_dynamic_honest_fail_return("AkSoundEngine.dll", "AK::SoundEngine::Init") == 2 &&
              trt_dynamic_honest_fail_return("EOSSDK-Win64-Shipping.dll", "EOS_Initialize") == 17 &&
              trt_dynamic_honest_fail_return("EOSSDK-Win64-Shipping.dll", "EOS_Platform_Create") == 0 &&
              trt_dynamic_honest_fail_return("discord_game_sdk.dll", "DiscordCreate") == 1 &&
              trt_dynamic_honest_fail_return("nvapi64.dll", "NvAPI_Initialize") ==
              (uint64_t)(int64_t)-160 &&
              trt_dynamic_honest_fail_return("nvapi64.dll", "NvAPI_QueryInterface") == 0 &&
              trt_dynamic_honest_fail_return("GFSDK_SSAO_D3D11.win64.dll", "GFSDK_SSAO_D3D11_CreateContext") == 1 &&
              trt_dynamic_honest_fail_return("crashpad.dll", "Crashpad_Initialize") == 1,
          "audit: middleware families return documented failure codes (never success)");
    CHECK(trt_dynamic_honest_fail_return("amd_ags_x64.dll", "agsInitialize") == 1 &&
              trt_dynamic_honest_fail_return("amd_ags_x64.dll", "agsGetVersion") == 1 &&
              trt_dynamic_honest_fail_return("amd_ags_x64.dll", "agsDriverExtensionsDX12_CreateDevice") == 1,
          "audit: AGS calls (including agsGetVersion) return AGS_FAILURE, never AGS_SUCCESS");
    CHECK(trt_dynamic_honest_fail_return("tbs.dll", "Tbsi_Context_Create") == 0x80284001u &&
              trt_dynamic_honest_fail_return("tbs.dll", "Tbsip_Context_Close") == 0x80284001u &&
              trt_dynamic_honest_fail_return(nullptr, "crs_start_handler") == 0,
          "audit: TPM Base Services fails TBS_E_TPM_NOT_FOUND; crash reporter disable stays explicit");

    // (b) Thunks the loader binds for unresolved imports invoke honestly.
    struct audit_case { const char* module; const char* symbol; uint32_t want; };
    const audit_case cases[] = {
        {"audit_fake.dll", "CreateMagicPortal", 0},
        {"audit_fake.dll", "SetMagicFeature", 0},
        {"audit_fake.dll", "D3D11MagicCall", 0x80004001u},
        {"audit_fake.dll", "CoCreateInstance", 0x80004001u},
        {"amd_ags_x64.dll", "agsGetVersion", 1},
    };
    for (const audit_case& c : cases) {
      void* th = trt_dynamic_synthesize_api(c.module, c.symbol, 0);
      CHECK(th != nullptr, "audit: unresolved import binds a named thunk");
      const uint64_t got = ((audit_fn)th)();
      CHECK((uint32_t)got == c.want && no_pseudo(got),
            "audit: bound thunk returns the documented honest failure (never pseudo-handle/S_OK)");
    }
    void* ord_th = trt_dynamic_synthesize_api("audit_fake.dll", nullptr, 99);
    const uint64_t ord_got = ord_th ? ((audit_fn)ord_th)() : 0;
    CHECK(ord_th != nullptr && ord_got == 0 && no_pseudo(ord_got),
          "audit: ordinal-only import honest-fails NULL");

    // (c) TRT_ROUTE_STUB module resolution uses the same honest-fail thunk;
    // unknown modules still return NULL for the GetProcAddress contract.
    const char* stub_mod = "audit_stub_fake.dll";
    trt_module_register(stub_mod, TRT_ROUTE_STUB, nullptr, 0);
    void* stub_create = trt_resolve_module(nullptr, stub_mod, "CreateStubFake", 0);
    CHECK(stub_create != nullptr &&
              trt_dynamic_is_synthesized(stub_mod, "CreateStubFake") == 1 &&
              ((audit_fn)stub_create)() == 0,
          "audit: STUB module import resolves to a NULL-returning honest-fail thunk");
    void* stub_d3d = trt_resolve_module(nullptr, stub_mod, "D3DStubFake", 0);
    CHECK(stub_d3d != nullptr &&
              (uint32_t)((audit_fn)stub_d3d)() == 0x80004001u,
          "audit: STUB module D3D-family import honest-fails E_NOTIMPL");
    void* stub_ags = trt_resolve_module(nullptr, stub_mod, "agsGetVersion", 0);
    CHECK(stub_ags != nullptr && ((audit_fn)stub_ags)() == 1,
          "audit: STUB module AGS version probe honest-fails AGS_FAILURE");
    CHECK(trt_resolve_module(nullptr, "audit_never_registered.dll", "CreateStubFake", 0) == nullptr,
          "audit: unknown module still returns NULL (GetProcAddress contract)");

    // (d) PE64 loader binds missing static imports to the same honest thunk.
    {
      std::vector<u8> pe(0x2000, 0);
      auto* dos = reinterpret_cast<trt_dos_header*>(pe.data());
      dos->e_magic = 0x5A4D;
      dos->e_lfanew = 0x80;
      auto* nt = reinterpret_cast<trt_nt_headers64*>(pe.data() + 0x80);
      nt->signature = 0x00004550u;
      nt->file_header.machine = TRT_PE_MACHINE_X64;
      nt->file_header.number_of_sections = 1;
      nt->file_header.size_of_optional_header = sizeof(trt_optional_header64);
      nt->file_header.characteristics = 0x0022u;
      nt->optional_header.magic = TRT_PE_OPT64_MAGIC;
      nt->optional_header.image_base = 0x140000000ull;
      nt->optional_header.section_alignment = 0x1000;
      nt->optional_header.file_alignment = 0x200;
      nt->optional_header.size_of_image = 0x2000;
      nt->optional_header.size_of_headers = 0x400;
      nt->optional_header.dll_characteristics = 0x0040u;
      nt->optional_header.number_of_rva_and_sizes = TRT_PE_NUM_DIRECTORIES;
      auto* sec = reinterpret_cast<trt_section_header*>(
          pe.data() + 0x80 + sizeof(trt_nt_headers64));
      memcpy(sec->name, ".rdata\0\0", 8);
      sec->virtual_address = 0x1000;
      sec->virtual_size = 0x1000;
      sec->pointer_to_raw_data = 0x1000;
      sec->size_of_raw_data = 0x1000;
      sec->characteristics = TRT_SCN_CNT_DATA | TRT_SCN_MEM_READ | TRT_SCN_MEM_WRITE;
      nt->optional_header.directories[TRT_PE_DIR_IMPORT] = {
          0x1000, u32(2 * sizeof(trt_import_descriptor))};
      auto* desc = reinterpret_cast<trt_import_descriptor*>(pe.data() + 0x1000);
      const char* mod = "audit_missing_pe64.dll";
      const char* sym = "D3D11MissingPe64";
      memcpy(pe.data() + 0x1100, mod, strlen(mod) + 1);
      memcpy(pe.data() + 0x1182, sym, strlen(sym) + 1);
      desc->original_first_thunk = 0x1140;
      desc->name = 0x1100;
      desc->first_thunk = 0x1160;
      const u64 hint_name = 0x1180;
      memcpy(pe.data() + 0x1140, &hint_name, 8);
      trt_resolver rs{};
      trt_resolver_default(&rs);
      trt_image* img = nullptr;
      const int rc = trt_map_pe(&be, &rs, pe.data(), pe.size(), &img);
      CHECK(rc == TRT_OK && img != nullptr,
            "audit: PE64 with an unresolved static import maps via a named thunk");
      if (img) {
        u64 iat_fn = 0;
        memcpy(&iat_fn, img->base + 0x1160, 8);
        CHECK(iat_fn != 0 && no_pseudo(iat_fn),
              "audit: PE64 IAT holds a real thunk pointer, never 0x77000000");
        CHECK((uint32_t)((audit_fn)(uintptr_t)iat_fn)() == 0x80004001u,
              "audit: PE64 unresolved D3D-family import calls honest-fail thunk -> E_NOTIMPL");
        trt_unmap(&be, img);
      }
    }

    // (e) PE32 dispatch and the legacy direct-call path both honest-fail.
    {
      x86_context ctx{};
      x86_cpu_init(&ctx);
      CHECK(x86_mem_commit(&ctx, 0x10000, 0x10000) == 0,
            "audit: PE32 dispatch fixture memory committed");
      ctx.regs.esp = 0x1F000;
      x86_mem_write32(&ctx, ctx.regs.esp, 0xDEADBEEF);
      int nargs = -1, cdecl = 0;
      const uint32_t d3d = x86_dispatch_import(&ctx, -1, "audit_pe32_fake.dll",
                                               "D3D11MagicCall", &nargs, &cdecl);
      CHECK(d3d == 0x80004001u,
            "audit: PE32 unresolved D3D-family import honest-fails E_NOTIMPL");
      const uint32_t ags = x86_dispatch_import(&ctx, -1, "amd_ags_x64.dll",
                                               "agsGetVersion", &nargs, &cdecl);
      CHECK(ags == 1,
            "audit: PE32 unresolved AGS version probe honest-fails AGS_FAILURE");
      const uint32_t handle = x86_dispatch_import(&ctx, -1, "audit_pe32_fake.dll",
                                                  "CreateMagicPortal", &nargs, &cdecl);
      CHECK(handle == 0 && (handle & 0x77000000u) != 0x77000000u,
            "audit: PE32 unresolved handle creator honest-fails NULL");
      uint32_t args[1] = {0};
      const uint32_t legacy_d3d = x86_call_bridge(
          &ctx, "audit_legacy_pe32.dll", "D3D11LegacyMissing", args, 0);
      CHECK(legacy_d3d == 0x80004001u,
            "audit: legacy PE32 direct-call path honest-fails E_NOTIMPL");
      const uint32_t legacy_handle = x86_call_bridge(
          &ctx, "audit_legacy_pe32.dll", "CreateLegacyMissing", args, 0);
      CHECK(legacy_handle == 0 && (legacy_handle & 0x77000000u) != 0x77000000u,
            "audit: legacy PE32 direct-call path honest-fails NULL");
      x86_cpu_reset(&ctx);
    }
  }

  printf("ALL ENGINE SYNTHESIZER CHECKS PASSED CLEANLY.\n");
  return 0;
}
