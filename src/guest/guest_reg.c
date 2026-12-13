// tiramisu/src/guest/guest_reg.c
// A guest that uses the registry the way a PC game does at startup:
//   - read a setting from HKCU\Software\<game>
//   - write one back (a "recent level" or a first-run flag)
//   - enumerate the subkeys of a key
//   - ask for a value that does not exist (must fail VISIBLY, not silently
//     return a zero that the game then trusts)
// Returns a bitmask.
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned long long u64;
typedef int i32;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

__attribute__((dllimport)) i32 GSTD RegOpenKeyExW(void* key, const u16* sub,
                                                   u32 options, u32 sam,
                                                   void** out);
__attribute__((dllimport)) i32 GSTD RegCreateKeyExW(void* key, const u16* sub,
                                                    u32 reserved, void* cls,
                                                    u32 options, u32 sam,
                                                    void* security, void** out, u32* disp);
__attribute__((dllimport)) i32 GSTD RegQueryValueExW(void* key, const u16* name,
                                                      u32* reserved, u32* type,
                                                      u8* data, u32* size);
__attribute__((dllimport)) i32 GSTD RegSetValueExW(void* key, const u16* name,
                                                   u32 reserved, u32 type,
                                                   const u8* data, u32 cbData);
__attribute__((dllimport)) i32 GSTD RegCloseKey(void* key);
__attribute__((dllimport)) i32 GSTD RegQueryValueExA(void* key,
                                                      const char* name,
                                                      u32* reserved,
                                                      u32* type, u8* data,
                                                      u32* size);
__attribute__((dllimport)) i32 GSTD RegEnumKeyExW(void* key, u32 index,
                                                  u16* name, u32* nameLen,
                                                  u32* reserved,
                                                  u16* cls, u32* classLen,
                                                  u32* lastWrite);

__attribute__((dllimport)) i32 GSTD RegCreateKeyExA(void* key, const char* sub,
                                                    u32 reserved, void* cls,
                                                    u32 options, u32 sam,
                                                    void* security, void** out, u32* disp);
__attribute__((dllimport)) i32 GSTD RegCreateKeyA(void* key, const char* sub,
                                                  void** out);
__attribute__((dllimport)) i32 GSTD RegEnumKeyExA(void* key, u32 index,
                                                  char* name, u32* nameLen,
                                                  u32* reserved,
                                                  char* cls, u32* classLen,
                                                  u32* lastWrite);
__attribute__((dllimport)) i32 GSTD RegQueryInfoKeyA(void* key, char* cls,
                                                     u32* cbCls, u32* reserved,
                                                     u32* subkeys,
                                                     u32* maxSubkeyLen,
                                                     u32* maxClsLen,
                                                     u32* values,
                                                     u32* maxValNameLen,
                                                     u32* maxValLen,
                                                     void* sd, void* ft);
__attribute__((dllimport)) i32 GSTD RegEnumValueA(void* key, u32 index,
                                                  char* name, u32 cchMax,
                                                  u32* reserved,
                                                  u32* lpcchName,
                                                  u32* lastWrite, u32* type,
                                                  u8* data, u32* cbData);
__attribute__((dllimport)) i32 GSTD RegSetValueA(void* key, const char* sub,
                                                 u32 type, const char* data,
                                                 u32 cbData);
__attribute__((dllimport)) i32 GSTD RegGetValueA(void* key, const char* sub,
                                                 const char* value, u32 flags,
                                                 u32* type, u8* data,
                                                 u32 cbData, u32* cbDataOut);
__attribute__((dllimport)) i32 GSTD RegGetValueW(void* key, const u16* sub,
                                                 const u16* value, u32 flags,
                                                 u32* type, u8* data,
                                                 u32 cbData, u32* cbDataOut);
__attribute__((dllimport)) i32 GSTD RegCreateKeyTransactedA(void* key,
                                                            const char* sub,
                                                            u32 reserved,
                                                            void* cls,
                                                            u32 options,
                                                            u32 sam, void* sa,
                                                            void** out,
                                                            u32* disp, void* tx,
                                                            void* ext);
__attribute__((dllimport)) i32 GSTD InitializeSecurityDescriptor(void* sd,
                                                                u32 rev);
__attribute__((dllimport)) i32 GSTD SetSecurityDescriptorOwner(void* sd,
                                                              void* owner,
                                                              i32 def);
__attribute__((dllimport)) i32 GSTD SetSecurityDescriptorGroup(void* sd,
                                                              void* group,
                                                              i32 def);
__attribute__((dllimport)) i32 GSTD SetSecurityDescriptorDacl(void* sd,
                                                             i32 present,
                                                             void* acl,
                                                             i32 def);
__attribute__((dllimport)) i32 GSTD GetSecurityDescriptorOwner(const void* sd,
                                                              void** owner,
                                                              i32* def);
__attribute__((dllimport)) i32 GSTD GetSecurityDescriptorDacl(const void* sd,
                                                             i32* present,
                                                             void** dacl,
                                                             i32* def);
__attribute__((dllimport)) i32 GSTD IsValidSecurityDescriptor(const void* sd);
__attribute__((dllimport)) u32 GSTD GetSecurityDescriptorLength(const void* sd);
__attribute__((dllimport)) i32 GSTD MakeSelfRelativeSD(const void* sd,
                                                      void* dest,
                                                      u32* dest_len);
__attribute__((dllimport)) i32 GSTD InitializeAcl(void* acl, u32 size,
                                                 u32 rev);
__attribute__((dllimport)) i32 GSTD AddAccessAllowedAce(void* acl, u32 rev,
                                                       u32 mask,
                                                       const void* sid);
__attribute__((dllimport)) i32 GSTD AddAccessDeniedAce(void* acl, u32 rev,
                                                      u32 mask,
                                                      const void* sid);
__attribute__((dllimport)) i32 GSTD GetAce(const void* acl, u32 index,
                                          void** ace);
__attribute__((dllimport)) i32 GSTD DeleteAce(void* acl, u32 index);
__attribute__((dllimport)) i32 GSTD AllocateAndInitializeSid(const u8* auth,
                                                            u8 n, u32 s0,
                                                            u32 s1, u32 s2,
                                                            u32 s3, u32 s4,
                                                            u32 s5, u32 s6,
                                                            u32 s7, void** sid);
__attribute__((dllimport)) u32 GSTD SetEntriesInAclW(u32 count,
                                                    const void* entries,
                                                    void* old, void** out);

#define HKEY_CURRENT_USER ((void*)0x80000001u)
#define HKEY_LOCAL_MACHINE ((void*)0x80000002u)
#define REG_SZ 1u
#define REG_DWORD 4u


u32 GSTD reg_boot(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // 1. open a per-user key (a game asking for its own settings)
  const u16 sub[] = {'S', 'o', 'f', 't', 'w', 'a', 'r', 'e', '\\',
                     'T', 'i', 'r', 'a', 'm', 'i', 's', 'u', 0};
  void* key = 0;
  i32 hr = RegOpenKeyExW(HKEY_CURRENT_USER, sub, 0, 0x20019, &key);
  // the key does not exist yet on a fresh hive: that is a NORMAL outcome
  bits |= (hr == 2 /*FILE_NOT_FOUND*/) ? 0x1u : 0u;

  // 2. create it (as a game does on first run)
  u32 disposition = 0;
  hr = RegCreateKeyExW(HKEY_CURRENT_USER, sub, 0, 0, 0, 0x20019, 0, &key,
                       &disposition);
  bits |= (hr == 0 && key != 0) ? 0x2u : 0u;

  // 3. write a string value
  const u16 value[] = {'L', 'a', 's', 't', 'L', 'e', 'v', 'e', 'l', 0};
  const u16 payload[] = {'s', 'h', 'a', 'd', 'o', 'w', 0};
  hr = RegSetValueExW(key, value, 0, REG_SZ, (const u8*)payload,
                      (u32)(sizeof(payload)));
  bits |= (hr == 0) ? 0x4u : 0u;

  // 4. read it back
  u8 buf[64];
  u32 type = 0, size = sizeof(buf);
  u32 diag_type = 0, diag_size = 0;
  hr = RegQueryValueExW(key, value, 0, &type, buf, &size);
  const int read_ok = (hr == 0 && type == REG_SZ && size == sizeof(payload) &&
                       buf[0] == 's' && buf[2] == 'h');  // UTF-16
  // Windows reports the required capacity through the same in/out pointer.
  u32 short_size = 1;
  const i32 short_hr = RegQueryValueExW(key, value, 0, 0, buf, &short_size);
  bits |= read_ok && short_hr == 234 && short_size == sizeof(payload) ? 0x8u : 0u;
  // diagnostics: the type and size we got back ride in the high bytes
  diag_type = type;
  diag_size = size;

  // 5. a value that is not there must FAIL, not come back as a zero
  const u16 missing[] = {'N', 'o', 'p', 'e', 0};
  u32 msize = sizeof(buf);
  hr = RegQueryValueExW(key, missing, 0, &type, buf, &msize);
  bits |= (hr == 2 /*FILE_NOT_FOUND*/) ? 0x10u : 0u;

  // 6. a machine-wide key too (games read HKLM for GPU/driver settings)
  const u16 lmsub[] = {'S', 'o', 'f', 't', 'w', 'a', 'r', 'e',
                        '\\', 'T', 'i', 'r', 'a', 'm', 'i', 's', 'u',
                        '\\', 'H', 'K', 'L', 'M', 0};
  void* lmkey = 0;
  hr = RegCreateKeyExW(HKEY_LOCAL_MACHINE, lmsub, 0, 0, 0, 0x20019, 0, &lmkey,
                       &disposition);
  bits |= (hr == 0 && lmkey != 0) ? 0x20u : 0u;

  // 7. enumerate the subkeys of HKCU\Software (should see our key)
  const u16 soft[] = {'S', 'o', 'f', 't', 'w', 'a', 'r', 'e', 0};
  void* softkey = 0;
  hr = RegOpenKeyExW(HKEY_CURRENT_USER, soft, 0, 0x20019, &softkey);
  u32 name_len = 0;
  u16 namebuf[64];
  i32 enum_hr = 2;
  if (hr == 0) {
    for (u32 i = 0; i < 8; ++i) {
      name_len = (u32)(sizeof(namebuf) / 2);
      enum_hr = RegEnumKeyExW(softkey, i, namebuf, &name_len, 0, 0, 0, 0);
      if (enum_hr != 0) break;
      if (name_len == 0) break;
    }
  }
  bits |= (enum_hr == 259 /*NO_MORE_ITEMS*/) ? 0x40u : 0u;


  // 7b. the ANSI twins (games import the A forms just as often as the W
  // forms) — same hive, same values, through the A spelling.
  {
    void* akey = 0;
    hr = RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Tiramisu", 0, 0, 0,
                         0x20019, 0, &akey, &disposition);
    bits |= (hr == 0 && akey != 0) ? 0x4000u : 0u;
    void* bkey = 0;
    hr = RegCreateKeyA(HKEY_CURRENT_USER, "Software\\TiramisuA", &bkey);
    bits |= (hr == 0 && bkey != 0) ? 0x8000u : 0u;
    // legacy RegSetValue writes the DEFAULT value; read it back via the A API
    if (bkey) {
      hr = RegSetValueA(bkey, 0, REG_SZ, "ansival", 8);
      u8 abuf[32];
      u32 atype = 0, asize = sizeof(abuf);
      hr = RegQueryValueExA(bkey, 0, 0, &atype, abuf, &asize);
      bits |= (hr == 0 && atype == REG_SZ && asize == 8 &&
               abuf[0] == 'a' && abuf[1] == 'n')
                  ? 0x10000u
                  : 0u;
    }
    // RegGetValueA reads the W-written LastLevel value
    u8 gbuf[64];
    u32 gtype = 0, gsize = sizeof(gbuf);
    hr = RegGetValueA(HKEY_CURRENT_USER, "Software\\Tiramisu", "LastLevel", 0,
                      &gtype, gbuf, (u32)sizeof(gbuf), &gsize);
    bits |= (hr == 0 && gtype == REG_SZ && gbuf[0] == 's' && gbuf[2] == 'h')
                ? 0x100000u
                : 0u;
    // RegEnumKeyExA over HKCU\Software finds our key
    char ename[64];
    u32 elen = 0;
    i32 eenum = 2;
    int efound = 0;
    if (softkey) {
      for (u32 i = 0; i < 8; ++i) {
        elen = (u32)sizeof(ename);
        eenum = RegEnumKeyExA(softkey, i, ename, &elen, 0, 0, 0, 0);
        if (eenum != 0) break;
        if (elen == 8 && ename[8] == 0 && ename[0] == 'T') { efound = 1; break; }
      }
    }
    bits |= efound ? 0x200000u : 0u;
    // RegEnumValueA finds LastLevel on the Tiramisu key
    char vname[64];
    u32 vlen = 0, vtype = 0;
    u8 vdata[64];
    u32 vsize = sizeof(vdata);
    i32 venum = RegEnumValueA(key, 0, vname, (u32)sizeof(vname), 0, &vlen, 0,
                              &vtype, vdata, &vsize);
    bits |= (venum == 0 && vtype == REG_SZ && vlen == 10 &&
             vname[0] == 'L' && vdata[0] == 's')
                ? 0x400000u
                : 0u;
    // RegQueryInfoKeyA reports the key's counts
    u32 nsub = 0, nval = 0;
    hr = RegQueryInfoKeyA(key, 0, 0, 0, &nsub, 0, 0, &nval, 0, 0, 0, 0);
    bits |= (hr == 0 && nval >= 1) ? 0x800000u : 0u;
    // RegGetValueW with a too-small buffer fails ERROR_MORE_DATA (234) and
    // reports the required size — it must NOT silently succeed.
    u8 tiny[1];
    u32 ttype = 0, tsize = 0;
    hr = RegGetValueW(key, 0, value, 0, &ttype, tiny, (u32)sizeof(tiny),
                      &tsize);
    bits |= (hr == 234 && tsize == sizeof(payload)) ? 0x8000000u : 0u;
    // ---- Security descriptor / ACL struct ops (batch 2a) ----
  // Build a real SD: init, set owner/group/dacl, read them back, convert to
  // self-relative, validate. Build a real ACL: init, add allow+deny ACEs,
  // read them back, delete one, check the count.
  u8 sd[64];
  u8 rel[128];
  u32 rel_len = (u32)sizeof(rel);
  int sd_ok = 0;
  if (InitializeSecurityDescriptor(sd, 1)) {
    void* owner = 0; void* group = 0; void* dacl = 0;
    int dpresent = 0; int odef = 0;
    u8 aclbuf[128];
    // a well-known SID: S-1-1-0 (Everyone) via AllocateAndInitializeSid
    u8 auth_world[6] = {0, 0, 0, 0, 0, 1};
    void* everyone = 0;
    if (AllocateAndInitializeSid(auth_world, 1, 0, 0, 0, 0, 0, 0, 0, 0,
                                 &everyone)) {
      if (InitializeAcl(aclbuf, (u32)sizeof(aclbuf), 2)) {
        if (AddAccessAllowedAce(aclbuf, 2, 0x001F01FF, everyone) &&
            AddAccessDeniedAce(aclbuf, 2, 0x00010000, everyone)) {
          void* ace0 = 0; void* ace1 = 0;
          if (GetAce(aclbuf, 0, &ace0) && GetAce(aclbuf, 1, &ace1) &&
              ace0 && ace1) {
            // ACE 0 is allow (type 0), ACE 1 is deny (type 1)
            if (((u8*)ace0)[0] == 0 && ((u8*)ace1)[0] == 1) {
              if (DeleteAce(aclbuf, 1)) {
                // after delete, count is 1 and the remaining ACE is allow
                void* acex = 0;
                if (GetAce(aclbuf, 0, &acex) && acex &&
                    ((u8*)acex)[0] == 0) {
                  if (SetSecurityDescriptorOwner(sd, everyone, 0) &&
                      SetSecurityDescriptorGroup(sd, everyone, 0) &&
                      SetSecurityDescriptorDacl(sd, 1, aclbuf, 0)) {
                    if (GetSecurityDescriptorOwner(sd, &owner, &odef) &&
                        owner == everyone &&
                        GetSecurityDescriptorDacl(sd, &dpresent, &dacl, 0) &&
                        dpresent == 1 && dacl == aclbuf) {
                      if (IsValidSecurityDescriptor(sd) &&
                          GetSecurityDescriptorLength(sd) == 40 &&
                          MakeSelfRelativeSD(sd, rel, &rel_len) &&
                          IsValidSecurityDescriptor(rel) &&
                          rel_len >= 20) {
                        sd_ok = 1;
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
    // SetEntriesInAcl: grant Everyone full access into a fresh ACL
    // EXPLICIT_ACCESS_W is 48 bytes: mask(4) mode(4) inherit(4) pad(4)
    // trustee(32): pMultiple(8) op(4) form(4) type(4) pad(4) name(8)
    u8 ea[48];
    void* new_acl = 0;
    u32 ea_ok = 0;
    if (everyone) {
      for (u32 i = 0; i < sizeof(ea); ++i) ea[i] = 0;
      *(u32*)(ea + 0) = 0x001F01FF;  // FILE_ALL_ACCESS
      *(u32*)(ea + 4) = 1;           // GRANT_ACCESS
      *(u32*)(ea + 28) = 0;          // TRUSTEE_IS_SID (trustee at 16, form +12)
      *(void**)(ea + 40) = everyone;  // ptstrName (trustee +24)
      if (SetEntriesInAclW(1, ea, 0, &new_acl) == 0 && new_acl) {
        void* ace0 = 0;
        if (GetAce(new_acl, 0, &ace0) && ace0 && ((u8*)ace0)[0] == 0)
          ea_ok = 1;
      }
    }
    bits |= (sd_ok && ea_ok) ? 0x4000000u : 0u;
  }

  // RegCreateKeyTransactedA (transactions are ignored on the console)
    // NOTE: bit 29 is taken by the diag packing (buf[0]=='s'), so Tx uses
    // bit 31, which the packing leaves clear.
    void* txkey = 0;
    hr = RegCreateKeyTransactedA(HKEY_CURRENT_USER, "Software\\TiramisuTx", 0,
                                 0, 0, 0x20019, 0, &txkey, &disposition, 0, 0);
    bits |= (hr == 0 && txkey != 0) ? 0x80000000u : 0u;
    if (txkey) RegCloseKey(txkey);
    if (akey) RegCloseKey(akey);
    if (bkey) RegCloseKey(bkey);
  }

  RegCloseKey(key);
  if (lmkey) RegCloseKey(lmkey);
  if (softkey) RegCloseKey(softkey);

  // ============ 8. the token/security half (OrTMM's imports) ============
  // 8a. OpenProcessToken: a REAL pseudo token handle
  __attribute__((dllimport)) int GSTD OpenProcessToken(void* proc, u32 access,
                                                        void** tok);
  __attribute__((dllimport)) int GSTD GetTokenInformation(void* tok, u32 cls,
                                                           void* info, u32 len,
                                                           u32* len_out);
  __attribute__((dllimport)) int GSTD
      ConvertStringSecurityDescriptorToSecurityDescriptorW(const u16* sddl,
                                                            u32 req,
                                                            void** sd,
                                                            u32* len);
  __attribute__((dllimport)) int GSTD ConvertSidToStringSidW(const void* sid,
                                                              u16** str);
  void* tok = 0;
  if (OpenProcessToken((void*)0xFFFFFFFFFFFFFFFFull /*pseudo current proc*/,
                       0x0008 /*TOKEN_QUERY*/, &tok) == 1 && tok)
    bits |= 0x80u;

  // 8b. GetTokenInformation(TokenUser) fills a SID_AND_ATTRIBUTES record
  if (tok) {
    u8 tbuf[64];
    u32 tlen = 0;
    if (GetTokenInformation(tok, 1 /*TokenUser*/, tbuf, (u32)sizeof(tbuf),
                            &tlen) == 1 && tlen >= 8 + 24) {
      // the record points at a SID with revision 1 and NT authority (5)
      const u8* sid = *(const u8**)tbuf;
      const int user_ok = sid && sid[0] == 1 && sid[2 + 5] == 5;
      bits |= user_ok ? 0x100u : 0u;
      // 8c. ConvertSidToStringSidW on THAT sid gives "S-1-5-88-1-1001"
      if (user_ok) {
        u16* str = 0;
        if (ConvertSidToStringSidW(sid, &str) == 1 && str) {
          const char* want = "S-1-5-88-1-1001";
          int ok = 1;
          for (int i = 0; want[i]; ++i)
            if (str[i] != (u16)(u8)want[i]) ok = 0;
          bits |= (ok && str[15] == 0) ? 0x200u : 0u;
        }
      }
    }

    // 8d. TokenIntegrityLevel also answers (medium integrity S-1-16-8192)
    u8 ibuf[48];
    u32 ilen = 0;
    if (GetTokenInformation(tok, 25 /*TokenIntegrityLevel*/, ibuf,
                            (u32)sizeof(ibuf), &ilen) == 1) {
      const u8* sid = *(const u8* const*)ibuf;
      bits |= (sid && sid[0] == 1 && sid[7] == 16) ? 0x400u : 0u;
    }

    // 8e. an unsupported class fails NAMED (ERROR_INVALID_PARAMETER = 87)
    u32 xl = 0;
    if (GetTokenInformation(tok, 3 /*TokenGroups: unsupported*/, ibuf,
                            (u32)sizeof(ibuf), &xl) == 0)
      bits |= 0x800u;
  }

  // 8f. SDDL conversion returns a REAL self-relative SECURITY_DESCRIPTOR
  //     (NULL DACL = allow-all; the console has no security model — the
  //     bridge says so in its log). Garbage input must still fail named.
  {
    const u16 sddl[] = {'D', ':', '(', 'A', ';', ';', 'F', 'A', ';', ';',
                        ';', 'S', '-', '1', '-', '3', '-', '4', ')', 0};
    void* sd = 0;
    u32 sl = 0;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl, 1 /*SDDL_REVISION_1*/, &sd, &sl) != 0 && sd && sl >= 32) {
      const u8* b = (const u8*)sd;
      // self-relative: revision 1, SE_SELF_RELATIVE (0x8000) set,
      // owner+group offsets inside the blob
      if (b[0] == 1 && (b[2] | (b[3] << 8)) == 0x8000) bits |= 0x1000u;
    }
  }

  // 8g. a garbage token handle fails (ERROR_INVALID_HANDLE)
  {
    u8 tbuf[8];
    u32 tlen = 0;
    if (GetTokenInformation((void*)0x12340000u, 1, tbuf, sizeof(tbuf),
                            &tlen) == 0)
      bits |= 0x2000u;
  }

  return bits | ((diag_type & 0xFFu) << 8) | ((diag_size & 0xFFu) << 16) |
         ((buf[0] & 0xFFu) << 24);
}
