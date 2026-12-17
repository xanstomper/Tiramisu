#include "../src/trt/trt.h"
#include "../src/trt/images.h"
#include <cstdio>
#include <cstring>
extern "C" {
int TRT_STDCALL trt_WideCharToMultiByte(u32, u32, const u16*, int, char*, int,
                                         const char*, void*);
u32 TRT_STDCALL trt_GetLastError();
int TRT_GUEST_ABI psapi_K32EnumProcessModules(void*, void**, u32, u32*);
int TRT_GUEST_ABI psapi_K32GetModuleFileNameExA(void*, void*, char*, u32);
int TRT_GUEST_ABI psapi_K32GetModuleFileNameExW(void*, void*, u16*, u32);
}
int main() {
  char out[512]; int fail = 0;
  trt_vfs_mount("z:", "/games/foo");
  trt_vfs_mount("c:", "/games/foo/overlay");
  auto check=[&](const char* path, const char* want) {
    int rc=trt_vfs_host_to_guest(path,out,sizeof(out));
    if ((want && (rc || strcmp(out,want))) || (!want && rc==0)) {
      printf("FAIL path=%s rc=%d got=%s\n",path,rc,rc ? "<none>" : out); ++fail;
    }
  };
  check("/games/foo/Cuphead_Data/Mono/EmbedRuntime/mono.dll", "Z:\\Cuphead_Data\\Mono\\EmbedRuntime\\mono.dll");
  check("/games/foo/overlay/sub/a.dll", "C:\\sub\\a.dll");
  check("/games/foo/overlay/_z_write/sub/a.dll", R"(Z:\sub\a.dll)");
  check("/games/foo/overlay/_z_write_extra/a.dll", R"(C:\_z_write_extra\a.dll)");
  check("/games/foo/overlay/_d_write/sub/a.dll", R"(C:\_d_write\sub\a.dll)");
  trt_vfs_mount("d:", "/games/disc");
  check("/games/foo/overlay/_d_write/sub/a.dll", R"(D:\sub\a.dll)");
  check("/games/foo2/a.dll", nullptr);
  check("/games/foo", "Z:\\");
  if (!trt_vfs_host_to_guest("/games/foo/sub/a.dll",out,4)) { puts("FAIL buffer overflow"); ++fail; }
  trt_image image{};
  image.base = reinterpret_cast<u8*>(0x140000000ULL);
  trt_images_register_main_with_path(&image, "client.exe", "/games/foo/client.exe");
  trt_bridge_set_exe_path(R"(Z:\client.exe)");
  u32 required = 0;
  void* untouched = nullptr;
  if (!psapi_K32EnumProcessModules(nullptr, &untouched, 0, &required) ||
      required != sizeof(void*) || untouched) {
    puts("FAIL PSAPI module count with a short buffer"); ++fail;
  }
  u16 unicode[512]{};
  if (!psapi_K32GetModuleFileNameExW(nullptr, nullptr, unicode, 512) ||
      std::memcmp(unicode, uR"(Z:\client.exe)", sizeof(uR"(Z:\client.exe)"))) {
    puts("FAIL PSAPI full Unicode module path"); ++fail;
  }
  if (!psapi_K32GetModuleFileNameExA(nullptr, image.base, out, sizeof(out)) ||
      std::strcmp(out, R"(Z:\client.exe)")) {
    puts("FAIL PSAPI full ANSI module path"); ++fail;
  }
  const u16 exe_path[] = {'Z', ':', 92, 'g', 'a', 'm', 'e', '.', 'e', 'x', 'e', 0};
  char reused[64] = "C:/cached/older/install/game.exe";
  const int path_size = trt_WideCharToMultiByte(65001, 0, exe_path, -1,
                                              nullptr, 0, nullptr, nullptr);
  const int converted = trt_WideCharToMultiByte(65001, 0, exe_path, -1,
                                              reused, sizeof(reused), nullptr, nullptr);
  if (path_size != 12 || converted != 12 || std::strcmp(reused, R"(Z:\game.exe)")) {
    puts("FAIL conversion terminates a shorter path in a reused buffer"); ++fail;
  }
  const u16 emoji[] = {0xD83D, 0xDE00, 0};
  const unsigned char expected[] = {0xF0, 0x9F, 0x98, 0x80, 0};
  char utf8[5]{};
  if (trt_WideCharToMultiByte(65001, 0, emoji, -1, nullptr, 0, nullptr, nullptr) != 5 ||
      trt_WideCharToMultiByte(65001, 0, emoji, -1, utf8, 5, nullptr, nullptr) != 5 ||
      std::memcmp(utf8, expected, sizeof(expected))) {
    puts("FAIL conversion sizes and encodes a supplementary character"); ++fail;
  }
  if (trt_WideCharToMultiByte(65001, 0, emoji, -1, utf8, 4, nullptr, nullptr) ||
      trt_GetLastError() != 122) {
    puts("FAIL conversion reports insufficient output space"); ++fail;
  }
  const u16 ansi[] = {0x20AC, 0};
  if (trt_WideCharToMultiByte(0, 0, ansi, -1, utf8, 5, nullptr, nullptr) != 2 ||
      static_cast<unsigned char>(utf8[0]) != 0x80 || utf8[1] != 0) {
    puts("FAIL conversion uses the advertised ANSI code page"); ++fail;
  }
  printf("module path mount checks: %s\n",fail ? "FAILED" : "PASS");
  return fail ? 1 : 0;
}
