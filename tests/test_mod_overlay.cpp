// tiramisu/tests/test_mod_overlay.cpp
// Automated test suite for VFS mod overlay, mod loader subtree redirects,
// loose-file tombstone (.shim-removed) masking, C:\Windows\Fonts pass-through,
// and GDI region hit-testing.
#include "../src/trt/trt.h"
#include "../src/host/mod_manager.h"
#include "../src/host/vendor/miniz.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#  include <direct.h>
#  include <windows.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_gdi(void);
}

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                            \
  do {                                                              \
    if (cond) {                                                     \
      ++g_pass;                                                     \
      printf("  ok: %s\n", (msg));                                  \
    } else {                                                        \
      ++g_fail;                                                     \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__);            \
    }                                                               \
  } while (0)

static std::vector<u16> u16_lit(const char* s) {
  std::vector<u16> out;
  while (*s) out.push_back((u16)(u8)*s++);
  out.push_back(0);
  return out;
}

static std::string u16_to_str(const u16* w) {
  std::string out;
  while (w && *w) {
    out.push_back((char)(*w < 128 ? *w : '?'));
    ++w;
  }
  return out;
}

static void make_test_file(const std::string& path, const std::string& content) {
  size_t last_slash = path.find_last_of("/\\");
  if (last_slash != std::string::npos) {
    std::string dir = path.substr(0, last_slash);
    trt_vfs_mkdir_p(dir.c_str());
  }
  FILE* f = fopen(path.c_str(), "wb");
  if (f) {
    fwrite(content.data(), 1, content.size(), f);
    fclose(f);
  }
}

static std::string read_test_file(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return {};
  char buf[4096];
  size_t n = fread(buf, 1, sizeof(buf), f);
  fclose(f);
  return std::string(buf, n);
}

int main() {
  printf("=== VFS Mod Overlay, Redirects, Fonts, and Region Tests ===\n");

  const std::string test_root = "/tmp/tiramisu_mod_test";
  (void)system(("rm -rf " + test_root).c_str());
  trt_vfs_mkdir_p(test_root.c_str());

  const std::string base_game_dir = test_root + "/base_game";
  const std::string mod_dir = test_root + "/mods/cool_mod";
  const std::string redirect_dir = test_root + "/shimloader_mods";
  const std::string drive_c = test_root + "/drive_c";

  // 1. Create base game files
  make_test_file(base_game_dir + "/paks/game.pak", "BASE_PAK_CONTENT");
  make_test_file(base_game_dir + "/config.ini", "resolution=1080p");
  make_test_file(base_game_dir + "/intro.mp4", "VIDEO_CONTENT");
  make_test_file(base_game_dir + "/unmodified.txt", "ORIGINAL_TEXT");

  // 2. Create mod files
  make_test_file(mod_dir + "/paks/game.pak", "MODDED_PAK_CONTENT");
  make_test_file(mod_dir + "/mod_info.txt", "Mod v1.0 by community");
  // Tombstone intro.mp4 to skip intro
  make_test_file(mod_dir + "/intro.mp4.shim-removed", "");

  // 3. Create redirect directory files (e.g. shimloader /Mods)
  make_test_file(redirect_dir + "/script.lua", "print('hello from mod script')");

  // Mount VFS
  trt_vfs_mount("c:", drive_c.c_str());
  trt_vfs_mount("z:", base_game_dir.c_str());

  // Mount mod overlays
  CHECK(trt_vfs_mount_mod_overlay("z:", mod_dir.c_str(), 0) == 0,
        "Mount loose-file mod overlay for Z:");
  CHECK(trt_vfs_mount_mod_overlay("z:\\Mods", redirect_dir.c_str(), 1) == 0,
        "Mount subtree redirect for Z:\\Mods");
  trt_vfs_set_mod_profile("cool_mod");
  CHECK(strcmp(trt_vfs_get_mod_profile(), "cool_mod") == 0,
        "Mod profile name matches set value");
  CHECK(trt_vfs_mod_overlay_count() == 2, "2 mod overlays registered");

  // ---- Test 1: Loose-file overlay shadowing ----
  {
    char resolved[1024] = {};
    auto w_pak = u16_lit("Z:\\paks\\game.pak");
    CHECK(trt_vfs_resolve_utf16(w_pak.data(), resolved, sizeof(resolved)) == 0,
          "Resolve Z:\\paks\\game.pak");
    CHECK(read_test_file(resolved) == "MODDED_PAK_CONTENT",
          "Mod overlay file shadows base game file (MODDED_PAK_CONTENT)");

    auto w_new = u16_lit("Z:\\mod_info.txt");
    CHECK(trt_vfs_resolve_utf16(w_new.data(), resolved, sizeof(resolved)) == 0,
          "Resolve Z:\\mod_info.txt from mod overlay");
    CHECK(read_test_file(resolved) == "Mod v1.0 by community",
          "New mod file correctly read from mod overlay");

    auto w_base = u16_lit("Z:\\unmodified.txt");
    CHECK(trt_vfs_resolve_utf16(w_base.data(), resolved, sizeof(resolved)) == 0,
          "Resolve Z:\\unmodified.txt from base game");
    CHECK(read_test_file(resolved) == "ORIGINAL_TEXT",
          "Unmodified file falls through to base game");
  }

  // ---- Test 2: Tombstone (.shim-removed) masking ----
  {
    CHECK(trt_vfs_is_mod_tombstoned("intro.mp4") == 1,
          "intro.mp4 recognized as tombstoned by .shim-removed");
    CHECK(trt_vfs_is_z_deleted_rel("intro.mp4", 0) == 1,
          "intro.mp4 treated as deleted in VFS");

    char resolved[1024] = {};
    auto w_intro = u16_lit("Z:\\intro.mp4");
    trt_vfs_resolve_utf16(w_intro.data(), resolved, sizeof(resolved));
    int is_dir = 0;
    CHECK(trt_vfs_stat(resolved, &is_dir, nullptr) != 0,
          "Stat on tombstoned intro.mp4 returns ENOENT");
  }

  // ---- Test 3: Subtree redirect (Z:\Mods) ----
  {
    char resolved[1024] = {};
    auto w_script = u16_lit("Z:\\Mods\\script.lua");
    CHECK(trt_vfs_resolve_utf16(w_script.data(), resolved, sizeof(resolved)) == 0,
          "Resolve Z:\\Mods\\script.lua via subtree redirect");
    CHECK(read_test_file(resolved) == "print('hello from mod script')",
          "Subtree redirect reads directly from redirect target directory");

    auto w_log = u16_lit("Z:\\Mods\\output.log");
    CHECK(trt_vfs_resolve_utf16_rw(w_log.data(), 1, resolved, sizeof(resolved)) == 0,
          "Resolve write path for Z:\\Mods\\output.log");
    make_test_file(resolved, "LOG_OK");
    CHECK(read_test_file(redirect_dir + "/output.log") == "LOG_OK",
          "Writes to redirected subtree write directly to redirect host target");
  }

  // ---- Test 4: FindFirstFileW / FindNextFileW directory enumeration ----
  {
    trt_bridge_register_kernel32();
    using FindFirstW_t = void*(TRT_STDCALL*)(const u16*, void*);
    using FindNextW_t = int(TRT_STDCALL*)(void*, void*);
    using FindClose_t = int(TRT_STDCALL*)(void*);

    auto pFind1W = (FindFirstW_t)trt_resolve_module(nullptr, "kernel32.dll", "FindFirstFileW", 0);
    auto pFindNW = (FindNextW_t)trt_resolve_module(nullptr, "kernel32.dll", "FindNextFileW", 0);
    auto pFindClose = (FindClose_t)trt_resolve_module(nullptr, "kernel32.dll", "FindClose", 0);

    CHECK(pFind1W != nullptr && pFindNW != nullptr && pFindClose != nullptr,
          "Kernel32 FindFirstFileW functions resolved");

    if (pFind1W && pFindNW && pFindClose) {
      auto w_pat = u16_lit("Z:\\*");
      u8 wfd[592] = {};
      std::vector<std::string> found;
      void* hf = pFind1W(w_pat.data(), wfd);
      if (hf != (void*)(intptr_t)-1) {
        do {
          found.push_back(u16_to_str((const u16*)(wfd + 44)));
        } while (pFindNW(hf, wfd));
        pFindClose(hf);
      }

      auto has = [&](const std::string& s) {
        int count = 0;
        for (const auto& item : found) if (item == s) ++count;
        return count == 1;
      };
      auto absent = [&](const std::string& s) {
        for (const auto& item : found) if (item == s) return false;
        return true;
      };

      CHECK(has("config.ini"), "Enumeration finds config.ini from base game");
      CHECK(has("unmodified.txt"), "Enumeration finds unmodified.txt from base game");
      CHECK(has("mod_info.txt"), "Enumeration finds mod_info.txt from mod overlay");
      CHECK(absent("intro.mp4"), "Tombstoned intro.mp4 is absent from enumeration");
      CHECK(absent("intro.mp4.shim-removed"), ".shim-removed tombstone files hidden from guest");

      auto make_opaque = u16_lit("Z:\\recreated");
      auto search_child = u16_lit(R"(\\?\Z:\recreated\nested\*)");
      auto w_child = u16_lit("Z:\\recreated\\nested");
      char overlay_path[1024] = {}, base_path[1024] = {};
      CHECK(trt_vfs_resolve_z_pair_utf16(w_child.data(), overlay_path, sizeof(overlay_path),
                                    base_path, sizeof(base_path), nullptr, 0) == 0,
            "resolve the writable and inherited roots of a nested directory");
      make_test_file(std::string(overlay_path) + "/new.bin", "updated");
      make_test_file(std::string(base_path) + "/hidden.bin", "old");
      trt_vfs_mark_z_deleted_utf16(make_opaque.data(), 0, 1);
      void* writable = pFind1W(search_child.data(), wfd);
      std::vector<std::string> names;
      if (writable != (void*)(intptr_t)-1) {
        do {
          names.push_back(u16_to_str((const u16*)(wfd + 44)));
        } while (pFindNW(writable, wfd));
        pFindClose(writable);
      }
      CHECK(names.size() == 1 && names[0] == "new.bin",
            "extended-length search enumerates recreated overlay directories under an opaque parent");
      using SetCwdW = int(TRT_STDCALL*)(const u16*);
      auto set_cwd = (SetCwdW)trt_resolve_module(nullptr, "kernel32.dll", "SetCurrentDirectoryW", 0);
      CHECK(set_cwd && set_cwd(w_child.data()),
            "working directory can enter a recreated overlay child");
      if (set_cwd) set_cwd(u16_lit("Z:\\").data());

      // Verify subfolder enumeration with overlay overriding pak
      auto w_subpat = u16_lit("Z:\\paks\\*");
      std::vector<std::string> sub_found;
      void* hf_sub = pFind1W(w_subpat.data(), wfd);
      if (hf_sub != (void*)(intptr_t)-1) {
        do {
          sub_found.push_back(u16_to_str((const u16*)(wfd + 44)));
        } while (pFindNW(hf_sub, wfd));
        pFindClose(hf_sub);
      }
      int pak_count = 0;
      for (const auto& item : sub_found) if (item == "game.pak") ++pak_count;
      CHECK(pak_count == 1, "game.pak appears exactly once (no duplicates between overlay and base)");
    }
  }

  // ---- Test 5: C:\Windows\Fonts pass-through ----
  {
    char resolved[1024] = {};
    auto w_fonts = u16_lit("C:\\Windows\\Fonts");
    CHECK(trt_vfs_resolve_utf16(w_fonts.data(), resolved, sizeof(resolved)) == 0,
          "Resolve C:\\Windows\\Fonts");
#if !defined(_WIN32)
    CHECK(strcmp(resolved, "/usr/share/fonts") == 0,
          "C:\\Windows\\Fonts maps to host /usr/share/fonts on Linux");
#endif
  }

  // ---- Test 6: GDI Region Hit-Testing (PtInRegion, RectInRegion, CombineRgn) ----
  {
    trt_bridge_register_gdi();
    using CreateRectRgn_t = void*(TRT_GUEST_ABI*)(i32, i32, i32, i32);
    using PtInRegion_t = int(TRT_GUEST_ABI*)(void*, int, int);
    using RectInRegion_t = int(TRT_GUEST_ABI*)(void*, const void*);
    using CombineRgn_t = int(TRT_GUEST_ABI*)(void*, void*, void*, int);
    using DeleteObject_t = int(TRT_GUEST_ABI*)(void*);

    auto pCreateRectRgn = (CreateRectRgn_t)trt_resolve_module(nullptr, "gdi32.dll", "CreateRectRgn", 0);
    auto pPtInRegion = (PtInRegion_t)trt_resolve_module(nullptr, "gdi32.dll", "PtInRegion", 0);
    auto pRectInRegion = (RectInRegion_t)trt_resolve_module(nullptr, "gdi32.dll", "RectInRegion", 0);
    auto pCombineRgn = (CombineRgn_t)trt_resolve_module(nullptr, "gdi32.dll", "CombineRgn", 0);
    auto pDeleteObject = (DeleteObject_t)trt_resolve_module(nullptr, "gdi32.dll", "DeleteObject", 0);

    CHECK(pCreateRectRgn && pPtInRegion && pRectInRegion && pCombineRgn,
          "GDI region functions resolved");

    if (pCreateRectRgn && pPtInRegion && pRectInRegion && pCombineRgn) {
      void* r1 = pCreateRectRgn(50, 50, 150, 150);
      void* r2 = pCreateRectRgn(100, 100, 200, 200);
      void* rdst = pCreateRectRgn(0, 0, 0, 0);

      // Hit-testing point
      CHECK(pPtInRegion(r1, 100, 100) == 1, "PtInRegion(100,100) inside [50,150)");
      CHECK(pPtInRegion(r1, 50, 50) == 1, "PtInRegion(50,50) on top-left edge inside [50,150)");
      CHECK(pPtInRegion(r1, 150, 150) == 0, "PtInRegion(150,150) on bottom-right boundary outside");
      CHECK(pPtInRegion(r1, 20, 20) == 0, "PtInRegion(20,20) outside");

      // Hit-testing rect
      i32 rect_inside[4] = {60, 60, 140, 140};
      i32 rect_overlap[4] = {120, 120, 180, 180};
      i32 rect_outside[4] = {200, 200, 300, 300};
      CHECK(pRectInRegion(r1, rect_inside) == 1, "RectInRegion inside");
      CHECK(pRectInRegion(r1, rect_overlap) == 1, "RectInRegion overlapping");
      CHECK(pRectInRegion(r1, rect_outside) == 0, "RectInRegion outside");

      // CombineRgn: AND
      int mode_and = pCombineRgn(rdst, r1, r2, 1);
      CHECK(mode_and == 2, "CombineRgn(AND) -> SIMPLEREGION");
      CHECK(pPtInRegion(rdst, 125, 125) == 1, "Combined AND region contains [100,150)");
      CHECK(pPtInRegion(rdst, 75, 75) == 0, "Combined AND region excludes [50,100)");

      if (pDeleteObject) {
        pDeleteObject(r1);
        pDeleteObject(r2);
        pDeleteObject(rdst);
      }
    }
  }

  // ---- 4. Multi-Mod Stacking, Priority Override & Universal Mod Manager ----
  {
    printf("=== Multi-Mod Stacking & Universal Mod Manager Tests ===\n");
    std::string stack1 = test_root + "/stack_mod1";
    std::string stack2 = test_root + "/stack_mod2";
    trt_vfs_mkdir_p(stack1.c_str());
    trt_vfs_mkdir_p(stack2.c_str());
    make_test_file(stack1 + "/layer.txt", "LAYER_1");
    make_test_file(stack1 + "/shared.txt", "FROM_MOD_1");
    make_test_file(stack2 + "/shared.txt", "FROM_MOD_2");
    make_test_file(stack2 + "/unmodified.txt.shim-removed", "");

    trt_vfs_clear_mod_overlays();
    CHECK(trt_vfs_mount_mod_overlay("z:", stack1.c_str(), 0) == 0,
          "Mount first Z: overlay");
    CHECK(trt_vfs_mount_mod_overlay("z:", stack2.c_str(), 0) == 0,
          "Stack second Z: overlay (no overwrite)");
    CHECK(trt_vfs_mod_overlay_count() == 2,
          "Both Z: mod overlays stay stacked");

    char out[1024];
    auto wshared = u16_lit("Z:\\shared.txt");
    CHECK(trt_vfs_resolve_utf16(wshared.data(), out, sizeof(out)) == 0 &&
              read_test_file(out) == "FROM_MOD_2",
          "Higher-priority stacked mod beats lower mod");

    // Disable mod2 -> falls cleanly back to mod1
    CHECK(trt_vfs_set_mod_overlay_enabled(1, 0) == 0,
          "Disable higher-priority overlay slot 1");
    CHECK(trt_vfs_resolve_utf16(wshared.data(), out, sizeof(out)) == 0 &&
              read_test_file(out) == "FROM_MOD_1",
          "Disabling top mod falls back cleanly to lower mod");
    CHECK(trt_vfs_set_mod_overlay_enabled(1, 1) == 0,
          "Re-enable higher-priority overlay slot 1");

    // Higher-priority tombstone masks base file
    auto wunmod = u16_lit("Z:\\unmodified.txt");
    int d_unmod = 0;
    CHECK(trt_vfs_resolve_utf16(wunmod.data(), out, sizeof(out)) == 0 &&
              trt_vfs_stat(out, &d_unmod, nullptr) != 0,
          "Stacked mod2 .shim-removed hides base unmodified.txt");

    // Universal Mod Manager zip install, loader classification, conflicts, reorder, profiles
    std::string mgr_state = test_root + "/mgr_local_state";
    std::string mgr_game = test_root + "/mgr_game";
    trt_vfs_mkdir_p((mgr_game + "/MyUE/Content/Paks").c_str());
    make_test_file(mgr_game + "/base_cfg.ini", "BASE_CFG");

    // Build real zip archive with outer wrapper folder + BepInEx payload
    std::string zip1 = test_root + "/cool_bepinex.zip";
    mz_zip_archive za{};
    CHECK(mz_zip_writer_init_file(&za, zip1.c_str(), 0) != 0,
          "Create temp mod zip archive");
    const char* dll_bytes = "FAKE_MOD_DLL";
    const char* tex1_bytes = "HERO_TEX_V1";
    mz_zip_writer_add_mem(&za, "CoolMod-v1/BepInEx/plugins/Sample.dll",
                          dll_bytes, strlen(dll_bytes), MZ_DEFAULT_COMPRESSION);
    mz_zip_writer_add_mem(&za, "CoolMod-v1/textures/hero.png",
                          tex1_bytes, strlen(tex1_bytes), MZ_DEFAULT_COMPRESSION);
    mz_zip_writer_add_mem(&za, "CoolMod-v1/base_cfg.ini",
                          "MOD1_CFG", 8, MZ_DEFAULT_COMPRESSION);
    CHECK(mz_zip_writer_finalize_archive(&za) != 0, "Finalize mod zip archive");
    mz_zip_writer_end(&za);

    std::string znote;
    CHECK(longan::mod_mgr_install_zip(mgr_state, mgr_game, "DemoGame",
                                      "CoolMod", zip1, &znote),
          "mod_mgr_install_zip extracts wrapper-stripped BepInEx zip");

    // Build second mod zip (loose root Unreal .pak + conflicting hero.png)
    std::string zip2 = test_root + "/ue_pak_patch.zip";
    mz_zip_archive za2{};
    mz_zip_writer_init_file(&za2, zip2.c_str(), 0);
    const char* pak_bytes = "FAKE_UE_PAK";
    const char* tex2_bytes = "HERO_TEX_V2";
    mz_zip_writer_add_mem(&za2, "CustomShader_P.pak", pak_bytes, strlen(pak_bytes),
                          MZ_DEFAULT_COMPRESSION);
    mz_zip_writer_add_mem(&za2, "textures/hero.png", tex2_bytes, strlen(tex2_bytes),
                          MZ_DEFAULT_COMPRESSION);
    mz_zip_writer_finalize_archive(&za2);
    mz_zip_writer_end(&za2);
    CHECK(longan::mod_mgr_install_zip(mgr_state, mgr_game, "DemoGame",
                                      "ShaderPatch", zip2, &znote),
          "mod_mgr_install_zip extracts Unreal .pak + conflict zip");

    longan::mod_game_state mst;
    CHECK(longan::mod_mgr_load_state(mgr_state, mgr_game, "DemoGame", &mst),
          "mod_mgr_load_state succeeds");
    CHECK(mst.mods.size() == 2, "2 mods tracked in mods.ini");
    CHECK(mst.mods[0].loader_kind == "bepinex", "CoolMod classified as bepinex");
    CHECK(mst.mods[1].loader_kind == "unreal", "ShaderPatch classified as unreal");
    CHECK(mst.conflicts.size() == 1 &&
              mst.conflicts[0].rel_path == "textures/hero.png" &&
              mst.conflicts[0].winner_mod == "ShaderPatch",
          "Conflict detector reports ShaderPatch overriding textures/hero.png");

    // Arm VFS -> ShaderPatch wins textures/hero.png and mounts UE ~mods redirect!
    trt_vfs_mount("z:", mgr_game.c_str());
    std::string arm_sum;
    CHECK(longan::mod_mgr_arm_vfs(mgr_state, mgr_game, "DemoGame", false, true,
                                  "", "", &arm_sum) == 2,
          "mod_mgr_arm_vfs arms both enabled mods");
    auto whero = u16_lit("Z:\\textures\\hero.png");
    CHECK(trt_vfs_resolve_utf16(whero.data(), out, sizeof(out)) == 0 &&
              read_test_file(out) == "HERO_TEX_V2",
          "Higher priority ShaderPatch wins textures/hero.png in VFS");
    auto wuepak = u16_lit("Z:\\MyUE\\Content\\Paks\\~mods\\CustomShader_P.pak");
    CHECK(trt_vfs_resolve_utf16(wuepak.data(), out, sizeof(out)) == 0 &&
              read_test_file(out) == "FAKE_UE_PAK",
          "Root-loose Unreal .pak auto-maps to MyUE/Content/Paks/~mods");

    // Swap load order: move ShaderPatch down so CoolMod becomes highest priority
    CHECK(longan::mod_mgr_move_mod(mgr_state, mgr_game, "DemoGame", "ShaderPatch", -1),
          "mod_mgr_move_mod lowers ShaderPatch priority");
    longan::mod_mgr_arm_vfs(mgr_state, mgr_game, "DemoGame", false, true, "", "");
    CHECK(trt_vfs_resolve_utf16(whero.data(), out, sizeof(out)) == 0 &&
              read_test_file(out) == "HERO_TEX_V1",
          "After reordering, CoolMod now wins textures/hero.png");

    // Switch to vanilla profile -> 0 mods armed, base_cfg returns vanilla bytes
    CHECK(longan::mod_mgr_set_profile(mgr_state, mgr_game, "DemoGame", "vanilla"),
          "Switch mod profile to vanilla");
    CHECK(longan::mod_mgr_arm_vfs(mgr_state, mgr_game, "DemoGame", false, true, "", "") == 0,
          "Vanilla profile arms 0 mod overlays");
    auto wcfg = u16_lit("Z:\\base_cfg.ini");
    CHECK(trt_vfs_resolve_utf16(wcfg.data(), out, sizeof(out)) == 0 &&
              read_test_file(out) == "BASE_CFG",
          "Vanilla profile restores clean base game file");

    // Restore default profile & delete a mod cleanly
    CHECK(longan::mod_mgr_set_profile(mgr_state, mgr_game, "DemoGame", "default"),
          "Switch mod profile back to default");

    // Doorstop / Mono mod discovery + modded EXE VFS resolution + mod_mgr_install_dir
    make_test_file(mgr_game + "/Demo.exe", "VANILLA_EXE");
    std::string doorstop_src = test_root + "/doorstop_src";
    make_test_file(doorstop_src + "/doorstop_config.ini",
                   "[General]\nenabled=true\ntarget_assembly=BepInEx\\core\\CustomPreloader.dll\n");
    make_test_file(doorstop_src + "/BepInEx/core/CustomPreloader.dll", "FAKE_PRELOADER");
    make_test_file(doorstop_src + "/Demo.exe", "MODDED_EXE");
    std::string dnote;
    CHECK(longan::mod_mgr_install_dir(mgr_state, mgr_game, "DemoGame",
                                      "DoorstopMod", doorstop_src, &dnote),
          "mod_mgr_install_dir copies unpacked mod directory");
    longan::mod_mgr_arm_vfs(mgr_state, mgr_game, "DemoGame", false, true, "", "");
    std::vector<std::string> mono_dirs;
    std::string preloader, resolved_exe;
    longan::mod_mgr_collect_mono_config(mgr_state, mgr_game, "DemoGame",
                                        "Z:\\Demo.exe", mgr_game + "/Demo.exe",
                                        &mono_dirs, &preloader, &resolved_exe);
    CHECK(!mono_dirs.empty(), "mod_mgr_collect_mono_config collects enabled mod dirs");
    CHECK(preloader.find("CustomPreloader.dll") != std::string::npos &&
              read_test_file(preloader) == "FAKE_PRELOADER",
          "mod_mgr_collect_mono_config parses doorstop_config.ini target_assembly");
    CHECK(read_test_file(resolved_exe) == "MODDED_EXE",
          "mod_mgr_collect_mono_config resolves modded EXE replacement via VFS");
    CHECK(longan::mod_mgr_delete_mod(mgr_state, mgr_game, "DemoGame", "DoorstopMod"),
          "Delete DoorstopMod removes files");

    CHECK(longan::mod_mgr_delete_mod(mgr_state, mgr_game, "DemoGame", "ShaderPatch"),
          "Delete mod removes files and updates manifest");
    longan::mod_mgr_load_state(mgr_state, mgr_game, "DemoGame", &mst);
    CHECK(mst.mods.size() == 1 && mst.mods[0].name == "CoolMod",
          "1 mod remains after deletion");
  }

  // Cleanup
  (void)system(("rm -rf " + test_root).c_str());

  printf("=== Test Summary: %d passed, %d failed ===\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
