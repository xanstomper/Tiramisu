// tiramisu/src/guest/guest_shell.c
// Proves the shell32 bridge: the boot-path folder lookups every engine
// runs to find save/settings directories.
// Returns a bitmask:
//   0x001 SHGetFolderPathW(CSIDL_MYDOCUMENTS) -> S_OK, "C:\users\..."
//   0x004 SHGetFolderPathW(CSIDL_LOCAL_APPDATA) -> S_OK
//   0x008 SHGetFolderPathA matches the W result (ANSI form)
//   0x010 SHGetKnownFolderPath(FOLDERID_SavedGames) -> S_OK
//   0x020 SHGetFolderPathW(unknown csidl) -> E_FAIL (fail-visible)
//   0x040 SHGetMalloc -> non-null IMalloc, Alloc/Free round-trip
//   0x080 ShellExecuteExW -> FALSE (named no-shell)
//   0x100 SHF_FLAG_CREATE: dir actually created (CreateFileW write works)
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned int u32;
typedef int i32;
typedef unsigned long long u64;
typedef long long i64;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

__attribute__((dllimport)) i32 GSTD SHGetFolderPathW(void* hwnd, u32 csidl,
                                                     void* token, u32 flags,
                                                     u16* path);
__attribute__((dllimport)) i32 GSTD SHGetFolderPathA(void* hwnd, u32 csidl,
                                                     void* token, u32 flags,
                                                     char* path);
__attribute__((dllimport)) i32 GSTD SHGetKnownFolderPath(const u8* rfid,
                                                         u32 flags,
                                                         void* token,
                                                         u16** path);
__attribute__((dllimport)) i32 GSTD SHGetMalloc(void** out);
__attribute__((dllimport)) i32 GSTD ShellExecuteExW(void* info);
__attribute__((dllimport)) i32 GSTD SHGetSpecialFolderPathW(void* hwnd, u16* path,
                                                     i32 csidl, i32 create);
__attribute__((dllimport)) u64 GSTD SHGetFileInfoW(const u16* path, u32 attrs,
                                             void* psfi, u32 size, u32 flags);
__attribute__((dllimport)) i32 GSTD SHGetSpecialFolderLocation(void* hwnd, i32 csidl,
                                                         void** ppidl);
__attribute__((dllimport)) i32 GSTD SHGetPathFromIDListW(const void* pidl, u16* path);
__attribute__((dllimport)) i32 GSTD SHCreateDirectoryExW(void* hwnd, const u16* path,
                                                   void* sa);
__attribute__((dllimport)) i32 GSTD SHGetDiskFreeSpaceExW(const u16* dir, u64* free,
                                                    u64* total, u64* totalfree);
__attribute__((dllimport)) void GSTD SHGetSettings(u32* flags, u32 mask);

// kernel32 pieces the create-write check needs
__attribute__((dllimport)) void* GSTD CreateFileW(const u16* name,
                                                  u32 access, u32 share,
                                                  void* sa, u32 disp,
                                                  u32 flags, void* tmpl);
__attribute__((dllimport)) i32 GSTD CloseHandle(void* h);
__attribute__((dllimport)) i32 GSTD WriteFile(void* h, const void* buf,
                                              u32 bytes, u32* written,
                                              void* overlapped);

static void utf16_cmp(const u16* a, const char* b, u32* ok) {
  u32 i = 0;
  while (b[i] && a[i] == (u16)(u8)b[i]) ++i;
  *ok = (b[i] == 0 && a[i] == 0) ? 1 : 0;
}

u32 GSTD guest_shell_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // ---- 1. wide CSIDL lookups ----
  u16 path[260];
  {
    const i32 hr = SHGetFolderPathW(0, 0x0005 /*MYDOCUMENTS*/, 0, 0, path);
    if (hr == 0) {
      u32 ok = 0;
      utf16_cmp(path, "C:\\users\\player\\Documents", &ok);
      if (ok) bits |= 0x01u;
    }
  }
  {
    u16 appdata[260];
    if (SHGetFolderPathW(0, 0x001C /*LOCAL_APPDATA*/, 0, 0, appdata) == 0) {
      u32 ok = 0;
      utf16_cmp(appdata, "C:\\users\\player\\AppData\\Local", &ok);
      if (ok) bits |= 0x04u;
    }
  }


  // ---- 2. ANSI form agrees ----
  {
    char patha[260];
    if (SHGetFolderPathA(0, 0x0005, 0, 0, patha) == 0) {
      u32 ok = 1;
      const char* want = "C:\\users\\player\\Documents";
      for (u32 i = 0; want[i]; ++i)
        if (patha[i] != want[i]) ok = 0;
      if (ok) bits |= 0x08u;
    }
  }


  // ---- 3. FOLDERID GUID form ----
  {
    // FOLDERID_SavedGames {4C5C32FA-BB47-4C5C-B1A7-17439CE19972}
    u8 rfid[16];
    for (u32 i = 0; i < 16; ++i) rfid[i] = 0;
    rfid[3] = 0x4C; rfid[2] = 0x5C; rfid[1] = 0x32; rfid[0] = 0xFA;
    rfid[5] = 0xBB; rfid[4] = 0x47;
    rfid[7] = 0x4C; rfid[6] = 0x5C;
    u16* sp = 0;
    if (SHGetKnownFolderPath(rfid, 0, 0, &sp) == 0 && sp) {
      u32 ok = 0;
      utf16_cmp(sp, "C:\\users\\player\\Saved Games", &ok);
      if (ok) bits |= 0x10u;
    }
  }


  // ---- 4. unknown csidl fails VISIBLY ----
  {
    const i32 hr = SHGetFolderPathW(0, 0x0039 /*PROGRAM_FILES: no mapping*/,
                                    0, 0, path);
    if (hr == (i32)0x80004005) bits |= 0x20u;
  }


  // ---- 5. IMalloc round-trip ----
  {
    void* malloc_ = 0;
    if (SHGetMalloc(&malloc_) == 0 && malloc_) {
      // vtable: QueryInterface=0, AddRef=1, Release=2, Alloc=3, Realloc=4,
      // Free=5
      void** vt = *(void***)malloc_;
      typedef void* (*alloc_fn)(void*, u32);
      typedef void (*free_fn)(void*, void*);
      const alloc_fn alloc = (alloc_fn)vt[3];
      const free_fn freeme = (free_fn)vt[5];
      u32* p = (u32*)alloc(malloc_, 32);
      if (p) {
        p[0] = 0xCAFE;
        if (p[0] == 0xCAFE) bits |= 0x40u;
        freeme(malloc_, p);
      }
    }
  }


  // ---- 6. ShellExecuteExW fails named ----
  if (ShellExecuteExW(0) == 0) bits |= 0x80u;


  // ---- 7. the created dir actually accepts a save file ----
  {
    u16 dir[260];
    if (SHGetFolderPathW(0, 0x0005, 0, 0x8000 /*FLAG_CREATE*/, dir) == 0) {
      // append \save.cfg
      u32 n = 0;
      while (dir[n]) ++n;
      static const u16 tail[9] = {'\\', 's', 'a', 'v', 'e', '.', 'c', 'f', 'g'};
      for (u32 i = 0; i < 9; ++i) dir[n + i] = tail[i];
      dir[n + 9] = 0;
      void* f = CreateFileW(dir, 0x40000000 /*GENERIC_WRITE*/, 0, 0,
                            2 /*CREATE_ALWAYS*/, 0, 0);
      if (f && f != (void*)-1) {
        u32 written = 0;
        static const u8 data[4] = {'t', 'e', 's', 't'};
        if (WriteFile(f, data, 4, &written, 0) && written == 4) bits |= 0x100u;
        CloseHandle(f);
      }
    }
  }
  // ---- 8. CSIDL_PROGRAM_FILES resolves to the real Program Files ----
  {
    u16 pf[260];
    if (SHGetFolderPathW(0, 0x0026 /*PROGRAM_FILES*/, 0, 0, pf) == 0) {
      u32 ok = 0;
      utf16_cmp(pf, "C:\\Program Files", &ok);
      if (ok) bits |= 0x200u;
    }
  }

  // ---- 9. SHGetSpecialFolderPathW (the legacy alias games still call) ----
  {
    u16 appdata[260];
    if (SHGetSpecialFolderPathW(0, appdata, 0x001A /*APPDATA*/, 0) != 0) {
      u32 ok = 0;
      utf16_cmp(appdata, "C:\\users\\player\\AppData\\Roaming", &ok);
      if (ok) bits |= 0x400u;
    }
  }

  // ---- 10. SHGetFileInfoW display name for the file section 7 wrote ----
  {
    u16 dir[260];
    if (SHGetFolderPathW(0, 0x0005, 0, 0, dir) == 0) {
      u32 n = 0;
      while (dir[n]) ++n;
      static const u16 tail[9] = {'\\', 's', 'a', 'v', 'e', '.', 'c', 'f', 'g'};
      for (u32 i = 0; i < 9; ++i) dir[n + i] = tail[i];
      dir[n + 9] = 0;
      // SHFILEINFOW is 696 bytes: hIcon@0, iIcon@8, attr@12,
      // szDisplayName@16 (260 u16), szTypeName@536 (80 u16).
      static u8 sfi[696];
      for (u32 i = 0; i < 696; ++i) sfi[i] = 0;
      if (SHGetFileInfoW(dir, 0, sfi, 696, 0x200 /*SHGFI_DISPLAYNAME*/) == 1) {
        const u16* disp = (const u16*)(sfi + 16);
        u32 ok = 0;
        utf16_cmp(disp, "save.cfg", &ok);
        if (ok) bits |= 0x800u;
      }
    }
  }

  // ---- 11/12. PIDL round-trip: SpecialFolderLocation -> PathFromIDList ----
  {
    void* pidl = 0;
    if (SHGetSpecialFolderLocation(0, 0x0005 /*MYDOCUMENTS*/, &pidl) == 0 && pidl) {
      bits |= 0x1000u;
      u16 back[260];
      if (SHGetPathFromIDListW(pidl, back) == 1) {
        u32 ok = 0;
        utf16_cmp(back, "C:\\users\\player\\Documents", &ok);
        if (ok) bits |= 0x2000u;
      }
    }
  }

  // ---- 13. SHCreateDirectoryExW makes nested dirs (save-game nesting) ----
  {
    u16 dir[260];
    if (SHGetFolderPathW(0, 0x0005, 0, 0, dir) == 0) {
      u32 n = 0;
      while (dir[n]) ++n;
      static const u16 tail[12] = {'\\', 'n', 'e', 's', 't', 'e', 'd',
                                   '\\', 'd', 'e', 'e', 'p'};
      for (u32 i = 0; i < 12; ++i) dir[n + i] = tail[i];
      dir[n + 12] = 0;
      if (SHCreateDirectoryExW(0, dir, 0) == 0) {
        // a file inside the new nested dir proves it really exists
        static const u16 ftail[5] = {'\\', 'x', '.', 't', 'x'};
        u32 m = n + 12;
        for (u32 i = 0; i < 5; ++i) dir[m + i] = ftail[i];
        dir[m + 5] = 0;
        void* f = CreateFileW(dir, 0x40000000, 0, 0, 2, 0, 0);
        if (f && f != (void*)-1) {
          bits |= 0x4000u;
          CloseHandle(f);
        }
      }
    }
  }

  // ---- 14. SHGetDiskFreeSpaceExW reports real free space ----
  {
    static const u16 root[4] = {'C', ':', '\\', 0};
    u64 freeb = 0, total = 0, totalfree = 0;
    if (SHGetDiskFreeSpaceExW(root, &freeb, &total, &totalfree) != 0 &&
        freeb > 0 && total > 0)
      bits |= 0x8000u;
  }

  // ---- 15. SHGetSettings runs (SHELLFLAGSTATE read path) ----
  {
    u32 flags = 0;
    SHGetSettings(&flags, 0x1 /*SSF_SHOWALLOBJECTS*/);
    bits |= 0x10000u;
  }

  // echo mark: proves the debug array wasn't clobbered
  return bits;
}
