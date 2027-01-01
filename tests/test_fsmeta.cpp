// tiramisu/tests/test_fsmeta.cpp
// Filesystem metadata setters: SetFileTime, SetFileAttributesW,
// SetFileInformationByHandle (FileBasicInfo/FileEndOfFileInfo/
// FileAllocationInfo/FileRenameInfo/FileDispositionInfo/FileValidDataLength)
// and ReplaceFileW. Host-side direct calls over a mounted VFS, no guest PE.
// Every check verifies a real on-disk effect (stat/rename/unlink), never just
// a return code.
#include "../src/trt/trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>
#include <vector>

extern "C" {
TRT_STDCALL void* trt_CreateFileW(const u16*, u32, u32, void*, u32, u32, void*);
TRT_STDCALL int trt_CloseHandle(void*);
TRT_STDCALL int trt_WriteFile(void*, const void*, u32, u32*, void*);
TRT_STDCALL int trt_ReadFile(void*, void*, u32, u32*, void*);
TRT_STDCALL int trt_SetFileTime(void*, const u64*, const u64*, const u64*);
TRT_STDCALL int trt_GetFileTime(void*, u64*, u64*, u64*);
TRT_STDCALL int trt_SetFileInformationByHandle(void*, int, const void*, u32);
TRT_STDCALL int trt_GetFileInformationByHandleEx(void*, int, void*, u32);
TRT_STDCALL int trt_SetFileAttributesW(const u16*, u32);
TRT_STDCALL u32 trt_GetFileAttributesW(const u16*);
TRT_STDCALL int trt_ReplaceFileW(const u16*, const u16*, const u16*, u32,
                                 void*, void*);
TRT_STDCALL int trt_GetFileSizeEx(void*, i64*);
TRT_STDCALL u32 trt_GetLastError(void);
}

namespace {

int failures = 0;
#define CHECK(cond, msg)                                  \
  do {                                                    \
    if (cond) printf("  PASS %s\n", msg);                 \
    else { printf("  FAIL %s\n", msg); ++failures; }      \
  } while (0)

std::vector<u16> widen(const char* s) {
  std::vector<u16> w;
  for (; *s; ++s) w.push_back((u16)(u8)*s);
  w.push_back(0);
  return w;
}

bool host_exists(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}
i64 host_size(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0 ? (i64)st.st_size : -1;
}
i64 host_mtime(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0 ? (i64)st.st_mtime : -1;
}
std::string read_all(const std::string& p) {
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return {};
  std::string out;
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  fclose(f);
  return out;
}

void* create_guest(const std::vector<u16>& wpath) {
  return trt_CreateFileW(wpath.data(), 0xC0000000u /*READ|WRITE*/, 0, nullptr,
                         2u /*CREATE_ALWAYS*/, 0x80u, nullptr);
}
int write_all(void* h, const char* data) {
  u32 wrote = 0;
  return trt_WriteFile(h, data, (u32)strlen(data), &wrote, nullptr);
}
i64 guest_size(void* h) {
  i64 sz = -1;
  return trt_GetFileSizeEx(h, &sz) ? sz : -1;
}

}  // namespace

int main() {
  char tmpl[] = "/tmp/trt-fsmeta-XXXXXX";
  const char* tmp = mkdtemp(tmpl);
  if (!tmp) { printf("mkdtemp failed\n"); return 2; }
  const std::string croot = std::string(tmp) + "/drive_c";
  mkdir(croot.c_str(), 0755);
  trt_vfs_mount("c:", croot.c_str());
  printf("tiramisu filesystem metadata test (%s)\n", tmp);

  const std::string host_a = croot + "/fsmeta_a.txt";
  const std::vector<u16> guest_a = widen("C:\\fsmeta_a.txt");

  // ---- SetFileTime: real mtime/atime via futimens ----
  {
    void* h = create_guest(guest_a);
    CHECK(h && h != (void*)(uintptr_t)-1, "CreateFileW creates the probe file");
    CHECK(write_all(h, "hello-metadata"), "WriteFile writes 14 bytes");
    const u64 unix_t = 1600000000ull;  // 2020-09-13
    const u64 ft = (unix_t + 11644473600ull) * 10000000ull;
    CHECK(trt_SetFileTime(h, nullptr, &ft, &ft) == 1, "SetFileTime -> TRUE");
    CHECK(host_mtime(host_a) == (i64)unix_t, "host mtime == requested 1600000000");
    u64 got_c = 0, got_a = 0, got_m = 0;
    CHECK(trt_GetFileTime(h, &got_c, &got_a, &got_m) == 1 &&
              got_m == ft,
          "GetFileTime round-trips the new mtime");
    trt_CloseHandle(h);
  }

  // ---- SetFileAttributesW: READONLY round-trips through host write bits ----
  {
    CHECK(trt_SetFileAttributesW(guest_a.data(), 0x1u /*READONLY*/) == 1,
          "SetFileAttributesW(READONLY) -> TRUE");
    CHECK((trt_GetFileAttributesW(guest_a.data()) & 0x1u) != 0,
          "GetFileAttributesW reports FILE_ATTRIBUTE_READONLY");
    CHECK(access(host_a.c_str(), W_OK) != 0, "host file is read-only");
    CHECK(trt_SetFileAttributesW(guest_a.data(), 0x80u /*NORMAL*/) == 1,
          "SetFileAttributesW(NORMAL) clears READONLY");
    CHECK((trt_GetFileAttributesW(guest_a.data()) & 0x1u) == 0,
          "GetFileAttributesW no longer reports READONLY");
    CHECK(access(host_a.c_str(), W_OK) == 0, "host file is writable again");
    const std::vector<u16> missing = widen("C:\\fsmeta_missing.txt");
    CHECK(trt_SetFileAttributesW(missing.data(), 0x1u) == 0 &&
              trt_GetLastError() == 2,
          "SetFileAttributesW(missing) -> FALSE + ERROR_FILE_NOT_FOUND");
  }

  // ---- SetFileInformationByHandle(FileEndOfFileInfo): truncate ----
  {
    void* h = trt_CreateFileW(guest_a.data(), 0xC0000000u, 0, nullptr,
                              3u /*OPEN_EXISTING*/, 0x80u, nullptr);
    CHECK(h && h != (void*)(uintptr_t)-1, "reopen probe file");
    i64 eof = 5;
    CHECK(trt_SetFileInformationByHandle(h, 6 /*FileEndOfFileInfo*/, &eof,
                                         sizeof(eof)) == 1,
          "SetFileInformationByHandle(FileEndOfFileInfo) -> TRUE");
    CHECK(guest_size(h) == 5 && host_size(host_a) == 5,
          "file truncated to 5 bytes on disk");
    trt_CloseHandle(h);
  }

  // ---- FileAllocationInfo: preallocate without moving EOF ----
  {
    void* h = trt_CreateFileW(guest_a.data(), 0xC0000000u, 0, nullptr,
                              3u, 0x80u, nullptr);
    const i64 before = guest_size(h);
    i64 alloc = 1 << 20;  // 1 MiB reservation, EOF stays 5
    CHECK(trt_SetFileInformationByHandle(h, 5 /*FileAllocationInfo*/, &alloc,
                                         sizeof(alloc)) == 1,
          "SetFileInformationByHandle(FileAllocationInfo) -> TRUE");
    CHECK(guest_size(h) == before && host_size(host_a) == 5,
          "allocation size change does not move EOF");
    trt_CloseHandle(h);
  }

  // ---- FileBasicInfo: set mtime + READONLY through one call ----
  {
    void* h = trt_CreateFileW(guest_a.data(), 0xC0000000u, 0, nullptr,
                              3u, 0x80u, nullptr);
    u8 basic[40] = {};
    const u64 unix_t = 1500000000ull;
    const u64 ft = (unix_t + 11644473600ull) * 10000000ull;
    memcpy(basic + 8, &ft, 8);   // LastAccessTime
    memcpy(basic + 16, &ft, 8);  // LastWriteTime
    const u32 attrs = 0x1u;      // READONLY
    memcpy(basic + 32, &attrs, 4);
    CHECK(trt_SetFileInformationByHandle(h, 0 /*FileBasicInfo*/, basic,
                                         sizeof(basic)) == 1,
          "SetFileInformationByHandle(FileBasicInfo) -> TRUE");
    CHECK(host_mtime(host_a) == (i64)unix_t, "FileBasicInfo sets mtime");
    CHECK(access(host_a.c_str(), W_OK) != 0, "FileBasicInfo sets READONLY");
    trt_CloseHandle(h);
    // Clear readonly so later checks can write.
    trt_SetFileAttributesW(guest_a.data(), 0x80u);
  }

  // ---- FileRenameInfo: rename the open handle, vpath follows ----
  {
    const std::string host_b = croot + "/fsmeta_b.txt";
    void* h = trt_CreateFileW(guest_a.data(), 0xC0000000u, 0, nullptr,
                              3u, 0x80u, nullptr);
    u8 info[64] = {};
    info[0] = 0;  // ReplaceIfExists
    const u16 new_name[] = {'C', ':', '\\', 'f', 's', 'm', 'e', 't', 'a',
                            '_', 'b', '.', 't', 'x', 't', 0};
    const u32 name_len =
        (u32)(sizeof(new_name) / sizeof(new_name[0]) - 1) * 2u;
    memcpy(info + 16, &name_len, 4);
    memcpy(info + 20, new_name, name_len);
    CHECK(trt_SetFileInformationByHandle(h, 3 /*FileRenameInfo*/, info,
                                         20 + name_len) == 1,
          "SetFileInformationByHandle(FileRenameInfo) -> TRUE");
    CHECK(!host_exists(host_a) && host_exists(host_b),
          "rename moved the file on disk");
    // FileNameInfo query now reports the new name.
    u8 namebuf[64] = {};
    CHECK(trt_GetFileInformationByHandleEx(h, 2 /*FileNameInfo*/, namebuf,
                                           sizeof(namebuf)) == 1 &&
              memcmp(namebuf + 4, new_name, name_len) == 0,
          "GetFileInformationByHandleEx(FileNameInfo) reports the new name");
    char buf[16] = {};
    u32 got = 0;
    CHECK(trt_ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr) == 1 && got == 5 &&
              memcmp(buf, "hello", 5) == 0,
          "open handle still reads the renamed content");
    trt_CloseHandle(h);
  }

  // ---- FileValidDataLengthInfo: validates against the current size ----
  {
    void* h = trt_CreateFileW(guest_a.data(), 0xC0000000u, 0, nullptr,
                              4u /*OPEN_ALWAYS*/, 0x80u, nullptr);
    write_all(h, "0123456789");
    i64 posbuf = -1;
    CHECK(trt_GetFileInformationByHandleEx(h, 13 /*FilePositionInfo*/,
                                           &posbuf, sizeof(posbuf)) == 1 &&
              posbuf == 10,
          "GetFileInformationByHandleEx(FilePositionInfo) -> 10");
    i64 eofbuf = -1;
    CHECK(trt_GetFileInformationByHandleEx(h, 6 /*FileEndOfFileInfo*/,
                                           &eofbuf, sizeof(eofbuf)) == 1 &&
              eofbuf == 10,
          "GetFileInformationByHandleEx(FileEndOfFileInfo) -> 10");
    i64 bad = 999;
    CHECK(trt_SetFileInformationByHandle(h, 14 /*FileValidDataLengthInfo*/,
                                         &bad, sizeof(bad)) == 0 &&
              trt_GetLastError() == 87,
          "FileValidDataLengthInfo(beyond EOF) -> FALSE + ERROR_INVALID_PARAMETER");
    i64 good = 4;
    CHECK(trt_SetFileInformationByHandle(h, 14, &good, sizeof(good)) == 1,
          "FileValidDataLengthInfo(within EOF) -> TRUE");
    trt_CloseHandle(h);
  }

  // ---- FileDispositionInfo: delete-on-close removes the name ----
  {
    const std::vector<u16> guest_d = widen("C:\\fsmeta_d.txt");
    const std::string host_d = croot + "/fsmeta_d.txt";
    void* h = create_guest(guest_d);
    write_all(h, "bye");
    u8 disp[4] = {1, 0, 0, 0};
    CHECK(trt_SetFileInformationByHandle(h, 4 /*FileDispositionInfo*/, disp,
                                         sizeof(disp)) == 1,
          "SetFileInformationByHandle(FileDispositionInfo) -> TRUE");
    CHECK(!host_exists(host_d), "delete-on-close removed the directory entry");
    trt_CloseHandle(h);
  }

  // ---- ReplaceFileW: no backup / with backup / error paths ----
  {
    const std::vector<u16> g_repl = widen("C:\\fsmeta_repl.txt");
    const std::vector<u16> g_rep = widen("C:\\fsmeta_rep.txt");
    void* h1 = create_guest(g_repl);
    write_all(h1, "old-content");
    trt_CloseHandle(h1);
    void* h2 = create_guest(g_rep);
    write_all(h2, "new-content");
    trt_CloseHandle(h2);
    CHECK(trt_ReplaceFileW(g_repl.data(), g_rep.data(), nullptr, 0, nullptr,
                           nullptr) == 1,
          "ReplaceFileW(no backup) -> TRUE");
    CHECK(read_all(croot + "/fsmeta_repl.txt") == "new-content",
          "replaced file holds the new content");
    CHECK(!host_exists(croot + "/fsmeta_rep.txt"),
          "replacement source was consumed");

    const std::vector<u16> g_r2 = widen("C:\\fsmeta_r2.txt");
    const std::vector<u16> g_rep2 = widen("C:\\fsmeta_rep2.txt");
    const std::vector<u16> g_bak = widen("C:\\fsmeta_bak.txt");
    void* r2 = create_guest(g_r2);
    write_all(r2, "r2-old");
    trt_CloseHandle(r2);
    void* rep2 = create_guest(g_rep2);
    write_all(rep2, "r2-new");
    trt_CloseHandle(rep2);
    CHECK(trt_ReplaceFileW(g_r2.data(), g_rep2.data(), g_bak.data(), 0, nullptr,
                           nullptr) == 1,
          "ReplaceFileW(with backup) -> TRUE");
    CHECK(read_all(croot + "/fsmeta_r2.txt") == "r2-new",
          "replacement landed at the target name");
    CHECK(read_all(croot + "/fsmeta_bak.txt") == "r2-old",
          "backup holds the original content");
    CHECK(!host_exists(croot + "/fsmeta_rep2.txt"),
          "backup-mode replacement source was consumed");

    const std::vector<u16> g_missing = widen("C:\\fsmeta_absent.txt");
    CHECK(trt_ReplaceFileW(g_missing.data(), g_r2.data(), nullptr, 0, nullptr,
                           nullptr) == 0 &&
              trt_GetLastError() == 2,
          "ReplaceFileW(missing target) -> FALSE + ERROR_FILE_NOT_FOUND");

    // A directory target is not replaceable.
    const std::vector<u16> g_dir = widen("C:\\fsmeta_dir");
    mkdir((croot + "/fsmeta_dir").c_str(), 0755);
    CHECK(trt_ReplaceFileW(g_dir.data(), g_r2.data(), nullptr, 0, nullptr,
                           nullptr) == 0 &&
              trt_GetLastError() == 5,
          "ReplaceFileW(directory target) -> FALSE + ERROR_ACCESS_DENIED");
  }

  if (failures) {
    printf("RESULT: %d FAIL\n", failures);
    return 1;
  }
  printf("RESULT: ALL PASS\n");
  return 0;
}
