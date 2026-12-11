// tiramisu/src/guest/guest_shlwapi.c
// Proves the shlwapi bridge: the path-string work every engine does while
// assembling asset/config paths at boot, plus a VFS-backed existence check.
// Returns a bitmask:
//   0x001 PathCombineW("C:\dir", "file.txt") -> "C:\dir\file.txt"
//   0x002 PathFindFileNameW finds "engine.dll" after the last backslash
//   0x004 PathAppendW appends with the separator
//   0x008 PathStripPathW keeps only the file name
//   0x010 PathFindExtensionW points at ".cfg"
//   0x020 PathRemoveExtensionW strips it
//   0x040 PathIsRelativeW: "C:\x" no, "x\y" yes
//   0x080 PathFileExistsW TRUE for a file the guest created itself
//   0x100 PathFileExistsW FALSE for a missing file
//   0x200 PathIsDirectoryW: TRUE dir, FALSE file
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned int u32;
typedef int i32;
typedef unsigned long long u64;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

__attribute__((dllimport)) u16* GSTD PathCombineW(u16* dst, const u16* dir,
                                                   const u16* file);
__attribute__((dllimport)) const u16* GSTD PathFindFileNameW(const u16* path);
__attribute__((dllimport)) u16* GSTD PathAppendW(u16* path, const u16* more);
__attribute__((dllimport)) void GSTD PathStripPathW(u16* path);
__attribute__((dllimport)) const u16* GSTD PathFindExtensionW(const u16* path);
__attribute__((dllimport)) void GSTD PathRemoveExtensionW(u16* path);
__attribute__((dllimport)) i32 GSTD PathIsRelativeW(const u16* path);
__attribute__((dllimport)) i32 GSTD PathFileExistsW(const u16* path);
__attribute__((dllimport)) i32 GSTD PathIsDirectoryW(const u16* path);
__attribute__((dllimport)) i32 GSTD StrCmpW(const u16* a, const u16* b);
__attribute__((dllimport)) i32 GSTD StrCmpIW(const u16* a, const u16* b);
__attribute__((dllimport)) const u16* GSTD StrStrW(const u16* hay, const u16* needle);
__attribute__((dllimport)) u16* GSTD StrChrW(const u16* s, u16 c);
__attribute__((dllimport)) i32 GSTD PathIsUNCW(const u16* path);
__attribute__((dllimport)) i32 GSTD PathIsRootW(const u16* path);
__attribute__((dllimport)) i32 GSTD UrlCanonicalizeW(const u16* url, u16* out,
                                               u32* len, u32 flags);
__attribute__((dllimport)) char* GSTD PathAppendA(char* path, const char* more);
__attribute__((dllimport)) i32 GSTD StrToIntW(const u16* s);
__attribute__((dllimport)) const u16* GSTD PathGetArgsW(const u16* path);
__attribute__((dllimport)) i32 GSTD UrlIsW(const u16* url, u32 type);

__attribute__((dllimport)) void* GSTD CreateFileW(const u16* name,
                                                  u32 access, u32 share,
                                                  void* sa, u32 disp,
                                                  u32 flags, void* tmpl);
__attribute__((dllimport)) i32 GSTD CloseHandle(void* h);

static u32 weq(const u16* a, const char* b) {
  u32 i = 0;
  while (b[i] && a[i] == (u16)(u8)b[i]) ++i;
  return b[i] == 0 && a[i] == 0;
}

u32 GSTD guest_shlwapi_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // ---- 1. combine ----
  {
    static const u16 dir[10] = {'C', ':', '\\', 'd', 'i', 'r', 0};
    static const u16 file[9] = {'f', 'i', 'l', 'e', '.', 't', 'x', 't', 0};
    u16 out[260];
    if (PathCombineW(out, dir, file) && weq(out, "C:\\dir\\file.txt"))
      bits |= 0x01u;
  }

  // ---- 2. find file name ----
  {
    static const u16 p[24] = {'C',  ':',  '\\', 'g', 'a', 'm', 'e',
                              '\\', 'b', 'i', 'n', '\\', 'e', 'n',
                              'g',  'i', 'n', 'e', '.', 'd', 'l', 'l', 0};
    const u16* fn = PathFindFileNameW(p);
    if (fn && weq(fn, "engine.dll")) bits |= 0x02u;
  }

  // ---- 3. append ----
  {
    u16 p[260];
    static const u16 base[6] = {'C', ':', '\\', 's', 'v', 0};
    static const u16 more[7] = {'c', 'o', 'n', 'f', 'i', 'g', 0};
    u32 i = 0;
    for (; base[i]; ++i) p[i] = base[i];
    p[i] = 0;
    if (PathAppendW(p, more) && weq(p, "C:\\sv\\config")) bits |= 0x04u;
  }

  // ---- 4. strip path ----
  {
    u16 p[20];
    static const u16 src[14] = {'C', ':',  '\\', 'x', '\\', 'd', 'a',
                                't', 'a',  '.',  'b', 'i',  'n', 0};
    u32 i = 0;
    for (; src[i]; ++i) p[i] = src[i];
    p[i] = 0;
    PathStripPathW(p);
    if (weq(p, "data.bin")) bits |= 0x08u;
  }

  // ---- 5/6. extension find + remove ----
  {
    static const u16 p[12] = {'s', 'e', 't', 't', 'i', 'n',
                              'g', 's', '.',  'c', 'f', 0};
    static u16 buf[12];
    u32 i = 0;
    for (; p[i]; ++i) buf[i] = p[i];
    buf[i] = 0;
    const u16* ext = PathFindExtensionW(buf);
    if (ext && ext[0] == '.' && ext[1] == 'c') bits |= 0x10u;
    PathRemoveExtensionW(buf);
    if (weq(buf, "settings")) bits |= 0x20u;
  }

  // ---- 7. relative vs absolute ----
  {
    static const u16 abs[6] = {'C', ':', '\\', 'x', 'y', 0};
    static const u16 rel[4] = {'x', '\\', 'y', 0};
    if (!PathIsRelativeW(abs) && PathIsRelativeW(rel)) bits |= 0x40u;
  }

  // ---- 8/9. existence: real file vs missing ----
  {
    static const u16 name[13] = {'C', ':', '\\', 'e', 'x', 'i', 's',
                                 't', 's', '.',  'b', 'i', 'n', 0};
    void* f = CreateFileW(name, 0x40000000 /*GENERIC_WRITE*/, 0, 0,
                          2 /*CREATE_ALWAYS*/, 0, 0);
    if (f && f != (void*)-1) {
      CloseHandle(f);
      if (PathFileExistsW(name)) bits |= 0x80u;
      if (!PathIsDirectoryW(name)) bits |= 0x200u;
    }
    static const u16 missing[11] = {'C', ':', '\\', 'n', 'o', 'p',
                                    'e', '.',  'o',  'g', 0};
    if (!PathFileExistsW(missing)) bits |= 0x100u;
  }

  // ---- 10. StrCmpW / StrCmpIW ----
  {
    static const u16 abc[4] = {'a', 'b', 'c', 0};
    static const u16 abd[4] = {'a', 'b', 'd', 0};
    static const u16 ABC[4] = {'A', 'B', 'C', 0};
    if (StrCmpW(abc, abc) == 0 && StrCmpW(abc, abd) < 0 &&
        StrCmpW(abd, abc) > 0 && StrCmpIW(abc, ABC) == 0)
      bits |= 0x400u;
  }

  // ---- 11. StrStrW / StrChrW ----
  {
    static const u16 hay[12] = {'h', 'e', 'l', 'l', 'o', ' ', 'w',
                                'o', 'r', 'l', 'd', 0};
    static const u16 needle[6] = {'w', 'o', 'r', 'l', 'd', 0};
    const u16* hit = StrStrW(hay, needle);
    u16* ch = StrChrW(hay, 'w');
    if (hit && hit == hay + 6 && ch && ch == hay + 6) bits |= 0x800u;
  }

  // ---- 12. PathIsUNCW ----
  {
    static const u16 unc[15] = {'\\', '\\', 's', 'e', 'r', 'v', 'e', 'r',
                                '\\', 's', 'h', 'a', 'r', 'e', 0};
    static const u16 local[6] = {'C', ':', '\\', 'x', 'y', 0};
    if (PathIsUNCW(unc) && !PathIsUNCW(local)) bits |= 0x1000u;
  }

  // ---- 13. PathIsRootW ----
  {
    static const u16 root[4] = {'C', ':', '\\', 0};
    static const u16 notroot[6] = {'C', ':', '\\', 'x', 'y', 0};
    if (PathIsRootW(root) && !PathIsRootW(notroot)) bits |= 0x2000u;
  }

  // ---- 14. UrlCanonicalizeW resolves dot segments ----
  {
    static const u16 url[29] = {'h', 't', 't', 'p', ':', '/', '/', 'e', 'x',
                                'a', 'm', 'p', 'l', 'e', '.', 'c', 'o', 'm',
                                '/', 'a', '/', '.', '.', '/', 'b', 0};
    u16 out[260];
    u32 len = 260;
    if (UrlCanonicalizeW(url, out, &len, 0) == 0 &&
        weq(out, "http://example.com/b"))
      bits |= 0x4000u;
  }

  // ---- 15. PathAppendA (ANSI form) ----
  {
    char p[260];
    p[0] = 'C'; p[1] = ':'; p[2] = '\\'; p[3] = 's'; p[4] = 'v'; p[5] = 0;
    if (PathAppendA(p, "config")) {
      u32 ok = 1;
      const char* want = "C:\\sv\\config";
      for (u32 i = 0; want[i]; ++i)
        if (p[i] != want[i]) ok = 0;
      if (ok && p[12] == 0) bits |= 0x8000u;
    }
  }

  // ---- 16. StrToIntW ----
  {
    static const u16 n42[3] = {'4', '2', 0};
    static const u16 nneg[3] = {'-', '7', 0};
    if (StrToIntW(n42) == 42 && StrToIntW(nneg) == -7) bits |= 0x10000u;
  }

  // ---- 17. PathGetArgsW ----
  {
    static const u16 cmd[17] = {'n', 'o', 't', 'e', 'p', 'a', 'd', '.',
                                'e', 'x', 'e', ' ', '/', 'a', ' ', 'b', 0};
    const u16* args = PathGetArgsW(cmd);
    if (args && weq(args, "/a b")) bits |= 0x20000u;
  }

  // ---- 18. UrlIsW ----
  {
    static const u16 web[9] = {'h', 't', 't', 'p', ':', '/', '/', 'x', 0};
    static const u16 loc[6] = {'C', ':', '\\', 'x', 'y', 0};
    if (UrlIsW(web, 0 /*URLIS_URL*/) && !UrlIsW(loc, 0)) bits |= 0x40000u;
  }

  return bits;
}
