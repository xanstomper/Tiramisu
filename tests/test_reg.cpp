// tiramisu/tests/test_reg.cpp
// The registry bridge, proven offline.
//
// A guest (compiled like a PC game) opens/creates HKCU and HKLM keys,
// writes a string, reads it back, asks for a value that is not there (must
// fail VISIBLY) and enumerates subkeys. The test then checks the hive on
// disk: the value must have been persisted, and a second run must see it.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_reg.h"
#include "../src/trt/bridge_crypt32.h"
#include "../src/trt/bridge_ktmw32.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <vector>

extern "C" {
TRT_GUEST_ABI int trt_RegEnumKeyExA(u64, u32, char*, u32*, u32*, char*, u32*, void*);
TRT_GUEST_ABI int trt_RegEnumKeyExW(u64, u32, u16*, u32*, u32*, u16*, u32*, void*);
TRT_GUEST_ABI int trt_RegOpenKeyExA(u64 hkey, const char* subkey, u32 options,
                                    u32 sam, void** out);
TRT_GUEST_ABI int trt_RegCreateKeyExA(u64 hkey, const char* subkey, u32 reserved,
                                      void* cls, u32 options, u32 sam,
                                      void* security, void** out, u32* disposition);
TRT_GUEST_ABI int trt_RegSetValueExA(u64 hkey, const char* name, u32 reserved,
                                     u32 type, const u8* data, u32 size);
TRT_GUEST_ABI int trt_RegQueryValueExA(u64 hkey, const char* name, u32* reserved,
                                       u32* type, u8* data, u32* cb);
TRT_GUEST_ABI int trt_RegCloseKey(u64 hkey);
TRT_GUEST_ABI int trt_RegOpenKeyTransactedW(u64 hkey, const u16* subkey, u32 options,
                                            u32 sam, void** out, void* tx, void* ext);
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_sys_extras(void);
TRT_GUEST_ABI void* trt_RegisterEventSourceA(const char* server,
                                             const char* source);
TRT_GUEST_ABI int trt_ReportEventA(void* log, u16 type, u16 category,
                                   u32 event_id, void* sid, u16 num_strings,
                                   u32 data_size, const char** strings,
                                   void* data);
TRT_GUEST_ABI int trt_DeregisterEventSource(void* log);
// Batch 2b bridge functions, called directly from the host test.
TRT_GUEST_ABI int trt_CreateWellKnownSid(u32 type, const void* domain,
                                         void* sid, u32* size);
TRT_GUEST_ABI int trt_InitializeSid(void* sid, u32 revision,
                                    const u8* authority, u8 sub_count,
                                    u32 sa0, u32 sa1, u32 sa2, u32 sa3,
                                    u32 sa4, u32 sa5, u32 sa6, u32 sa7);
TRT_GUEST_ABI u8* trt_GetSidIdentifierAuthority(void* sid);
TRT_GUEST_ABI int trt_ConvertSidToStringSidW(const void* sid, u16** str_out);
TRT_GUEST_ABI int trt_ConvertSidToStringSidA(const void* sid, char** str_out);
TRT_GUEST_ABI int trt_ConvertStringSidToSidW(const u16* str, void** sid_out);
TRT_GUEST_ABI int trt_ConvertStringSidToSidA(const char* str, void** sid_out);
TRT_GUEST_ABI int trt_EqualSid(const void* s1, const void* s2);
TRT_GUEST_ABI int trt_InitializeSecurityDescriptor(void* sd, u32 revision);
TRT_GUEST_ABI int trt_InitializeAcl(void* acl, u32 size, u32 revision);
TRT_GUEST_ABI int trt_AddAccessAllowedAce(void* acl, u32 rev, u32 mask,
                                          const void* sid);
TRT_GUEST_ABI int trt_AddAccessDeniedAce(void* acl, u32 rev, u32 mask,
                                         const void* sid);
TRT_GUEST_ABI int trt_SetSecurityDescriptorDacl(void* sd, int present,
                                                void* acl, int def);
TRT_GUEST_ABI int trt_IsValidSecurityDescriptor(const void* sd);
TRT_GUEST_ABI int trt_ConvertSecurityDescriptorToStringSecurityDescriptorW(
    const void* sd, u32 revision, u32 sec_info, u16** str_out, u32* len_out);
TRT_GUEST_ABI int trt_AccessCheck(const void* sd, void* token, u32 desired,
                                  const void* generic_mapping, void* privileges,
                                  u32* priv_len, u32* granted,
                                  int* access_status);
TRT_GUEST_ABI void trt_MapGenericMask(u32* access, const void* generic_mapping);
TRT_GUEST_ABI u32 trt_GetSecurityInfo(void* handle, u32 obj_type, u32 sec_info,
                                      void** owner, void** group, void** dacl,
                                      void** sacl, void** sd);
TRT_GUEST_ABI u32 trt_SetSecurityInfo(void* handle, u32 obj_type, u32 sec_info,
                                      void* owner, void* group, void* dacl,
                                      void* sacl);
TRT_GUEST_ABI void trt_BuildTrusteeWithNameW(void* trustee, const u16* name);
TRT_GUEST_ABI void trt_BuildTrusteeWithSidW(void* trustee, void* sid);
TRT_GUEST_ABI void trt_BuildExplicitAccessWithNameW(void* ea, const u16* name,
                                                    u32 access, u32 mode,
                                                    u32 inheritance);
TRT_GUEST_ABI u32 trt_BuildSecurityDescriptorW(
    void* owner, void* group, u32 access_count, const void* access_entries,
    u32 audit_count, const void* audit_entries, void* old_sd, u32* sd_size,
    void** new_sd);
TRT_GUEST_ABI u32 trt_RegSetKeySecurity(void* key, u32 sec_info,
                                        const void* sd);
TRT_GUEST_ABI int trt_InitiateSystemShutdownExW(const u16* machine,
                                                const u16* msg, u32 timeout,
                                                int force, int reboot,
                                                u32 reason);
TRT_GUEST_ABI u32 trt_RegDisablePredefinedCache(void);
TRT_GUEST_ABI void* trt_OpenProcessToken(void* process, u32 desired,
                                         void* token_out);
TRT_GUEST_ABI int trt_GetTokenInformation(void* token, u32 cls, void* info,
                                          u32 len, u32* len_out);
TRT_GUEST_ABI int trt_AdjustTokenPrivileges(void* tok, int disable_all,
                                            const void* new_state,
                                            u32 buf_len, void* prev_state,
                                            u32* ret_len);
TRT_GUEST_ABI int trt_CheckTokenMembership(void* tok, const void* sid,
                                           int* is_member);
u32 TRT_STDCALL trt_GetLastError(void);
TRT_GUEST_ABI int trt_DuplicateTokenEx(void* existing_token, u32 desired,
                                       void* sa, u32 imp_level, u32 token_type,
                                       void** dup_out);
TRT_GUEST_ABI int trt_SetThreadToken(void* thread, void* token);
TRT_GUEST_ABI int trt_CredReadW(const u16* target, u32 type, u32 flags,
                                void** cred_out);
TRT_GUEST_ABI int trt_CredWriteW(const void* cred, u32 flags);
TRT_GUEST_ABI int trt_CredDeleteW(const u16* target, u32 type, u32 flags);
TRT_GUEST_ABI void trt_CredFree(void* cred);
TRT_GUEST_ABI int trt_CredEnumerateW(const u16* filter, u32 flags, u32* count,
                                     void*** creds_out);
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
void linux_release(void* base, size_t bytes) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  (void)bytes;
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

} // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    printf("usage: test_reg <guest.exe> <drive_c_dir>\n");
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

  // the guest's C: drive (the hive lives there, like a game's saves)
  trt_vfs_mount("c:", argv[2]);
  const u16 hive_guest_path[] = {'C', ':', '\\', 'r', 'e', 'g', 'i', 's',
                                 't', 'r', 'y', '.', 'h', 'i', 'v', 0};
  trt_registry_set_hive_path(hive_guest_path);

  printf("tiramisu registry bridge test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (advapi32 imports bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s (%s)\n", trt_errstr(rc),
           img ? img->last_detail : "no image");
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (bits want 0x3fff)\n", (unsigned long long)ret);
  // the high bytes carry diagnostics (the value type/size/first byte)
  CHECK((ret & 0x7Full) == 0x7Full, "guest did the whole registry dance");
  CHECK((ret & 0x80ull) != 0, "OpenProcessToken -> real pseudo token handle");
  CHECK((ret & 0x100ull) != 0, "GetTokenInformation(TokenUser) -> SID record");
  CHECK((ret & 0x200ull) != 0,
        "ConvertSidToStringSidW -> \"S-1-5-88-1-1001\"");
  CHECK((ret & 0x400ull) != 0,
        "GetTokenInformation(TokenIntegrityLevel) -> medium-integrity SID");
  CHECK((ret & 0x800ull) != 0,
        "GetTokenInformation(unsupported class) fails named");
  CHECK((ret & 0x1000ull) != 0,
        "SDDL conversion -> real self-relative SD (NULL DACL, logged "
        "no-security-model)");
  CHECK((ret & 0x2000ull) != 0, "garbage token handle fails (INVALID_HANDLE)");
  CHECK((ret & 0x4000ull) != 0, "RegCreateKeyExA opens the W-created key");
  CHECK((ret & 0x8000ull) != 0, "RegCreateKeyA creates a key");
  CHECK((ret & 0x10000ull) != 0,
        "RegSetValueA writes default value, RegQueryValueExA reads it back");
  CHECK((ret & 0x100000ull) != 0, "RegGetValueA reads the W-written value");
  CHECK((ret & 0x200000ull) != 0, "RegEnumKeyExA finds the Tiramisu key");
  CHECK((ret & 0x400000ull) != 0, "RegEnumValueA finds LastLevel");
  CHECK((ret & 0x800000ull) != 0, "RegQueryInfoKeyA reports value count");
  CHECK((ret & 0x8000000ull) != 0,
        "RegGetValueW too-small buffer fails ERROR_MORE_DATA with size");
  CHECK((ret & 0x80000000ull) != 0, "RegCreateKeyTransactedA creates a key");
  CHECK((ret & 0x4000000ull) != 0,
        "SD/ACL struct ops + SetEntriesInAclW grant ACE");

  // ---- Batch 2b: SID / AccessCheck / Build* (host-side, direct calls) ----
  {
    u8 sidbuf[64];
    u32 slen = sizeof(sidbuf);
    bool ok = trt_CreateWellKnownSid(1 /*WinWorldSid*/, nullptr, sidbuf,
                                     &slen) == 1 &&
              slen == 12 && sidbuf[0] == 1 && sidbuf[1] == 1 &&
              sidbuf[7] == 1;
    CHECK(ok, "CreateWellKnownSid(WinWorldSid) -> S-1-1-0");
    slen = sizeof(sidbuf);
    ok = trt_CreateWellKnownSid(26 /*WinBuiltinAdministratorsSid*/, nullptr,
                                sidbuf, &slen) == 1 &&
         slen == 16 && sidbuf[1] == 2;
    u16* sstr = nullptr;
    ok = ok && trt_ConvertSidToStringSidW(sidbuf, &sstr) == 1 && sstr;
    if (sstr) {
      const char* want = "S-1-5-32-544";
      for (int i = 0; want[i]; ++i)
        if (sstr[i] != (u16)(u8)want[i]) ok = false;
      ok = ok && sstr[12] == 0;
    }
    CHECK(ok, "CreateWellKnownSid(Administrators) -> S-1-5-32-544");
    const u16 in[] = {'S', '-', '1', '-', '5', '-', '3', '2', '-', '5', '4',
                      '4', 0};
    void* parsed = nullptr;
    ok = trt_ConvertStringSidToSidW(in, &parsed) == 1 && parsed &&
         trt_EqualSid(parsed, sidbuf) == 1;
    CHECK(ok, "ConvertStringSidToSidW parses S-1-5-32-544");
    char* astr = nullptr;
    ok = trt_ConvertSidToStringSidA(sidbuf, &astr) == 1 && astr &&
         strcmp(astr, "S-1-5-32-544") == 0;
    CHECK(ok, "ConvertSidToStringSidA -> S-1-5-32-544");
    void* parsed_a = nullptr;
    ok = trt_ConvertStringSidToSidA("S-1-1-0", &parsed_a) == 1 && parsed_a;
    CHECK(ok, "ConvertStringSidToSidA parses S-1-1-0");
    u8 isid[32];
    const u8 auth5[6] = {0, 0, 0, 0, 0, 5};
    ok = trt_InitializeSid(isid, 1, auth5, 2, 32, 545, 0, 0, 0, 0, 0, 0) == 1 &&
         trt_EqualSid(isid, sidbuf) == 0;  // 32-545 != 32-544
    CHECK(ok, "InitializeSid builds S-1-5-32-545");
    u8* ia = trt_GetSidIdentifierAuthority(sidbuf);
    CHECK(ia && ia[5] == 5, "GetSidIdentifierAuthority -> NT authority");
  }

  {
    // SDDL round-trip + AccessCheck over a real SD.
    u8 sd[64];
    u8 aclbuf[128];
    u8 evbuf[32];
    u32 elen = sizeof(evbuf);
    bool ok = trt_CreateWellKnownSid(1, nullptr, evbuf, &elen) == 1;
    ok = ok && trt_InitializeSecurityDescriptor(sd, 1) == 1;
    ok = ok && trt_InitializeAcl(aclbuf, sizeof(aclbuf), 2) == 1;
    ok = ok && trt_AddAccessAllowedAce(aclbuf, 2, 0x001F01FF, evbuf) == 1;
    ok = ok && trt_SetSecurityDescriptorDacl(sd, 1, aclbuf, 0) == 1;
    u16* sddl = nullptr;
    u32 slen = 0;
    ok = ok && trt_ConvertSecurityDescriptorToStringSecurityDescriptorW(
                    sd, 1, 0xF, &sddl, &slen) == 1 &&
         sddl;
    if (sddl) {
      bool has_ace = false, has_sid = false;
      for (int i = 0; sddl[i]; ++i) {
        if (sddl[i] == 'A' && sddl[i + 1] == ';' && sddl[i + 2] == ';')
          has_ace = true;
        if (sddl[i] == 'S' && sddl[i + 1] == '-') has_sid = true;
      }
      ok = ok && has_ace && has_sid;
    }
    CHECK(ok, "SDDL round-trip carries the allow ACE + Everyone SID");
    u32 granted = 0;
    int status = 0;
    ok = trt_AccessCheck(sd, nullptr, 0x001F01FF, nullptr, nullptr, nullptr,
                         &granted, &status) == 1 &&
         status == 1 && granted == 0x001F01FF;
    CHECK(ok, "AccessCheck grants Everyone full access");
    u8 acl2[128];
    ok = trt_InitializeAcl(acl2, sizeof(acl2), 2) == 1 &&
         trt_AddAccessDeniedAce(acl2, 2, 0x001F01FF, evbuf) == 1 &&
         trt_SetSecurityDescriptorDacl(sd, 1, acl2, 0) == 1;
    granted = 0;
    status = 1;
    ok = ok && trt_AccessCheck(sd, nullptr, 0x001F01FF, nullptr, nullptr,
                               nullptr, &granted, &status) == 1 &&
         status == 0;
    CHECK(ok, "AccessCheck denies when Everyone is denied");
    ok = trt_SetSecurityDescriptorDacl(sd, 0, nullptr, 0) == 1;
    granted = 0;
    status = 0;
    ok = ok && trt_AccessCheck(sd, nullptr, 0x001F01FF, nullptr, nullptr,
                               nullptr, &granted, &status) == 1 &&
         status == 1;
    CHECK(ok, "AccessCheck allows all with NULL DACL");
    u32 gm[4] = {0x1, 0x2, 0x4, 0x7};
    u32 acc = 0x80000000u;  // GENERIC_READ
    trt_MapGenericMask(&acc, gm);
    CHECK(acc == 0x1, "MapGenericMask maps GENERIC_READ");
    acc = 0x10000000u;  // GENERIC_ALL
    trt_MapGenericMask(&acc, gm);
    CHECK(acc == 0x7, "MapGenericMask maps GENERIC_ALL");
  }

  {
    // BuildTrustee / BuildExplicitAccess / BuildSecurityDescriptor.
    u8 trustee[32];
    const u16 name[] = {'E', 'v', 'e', 'r', 'y', 'o', 'n', 'e', 0};
    trt_BuildTrusteeWithNameW(trustee, name);
    CHECK(*(u32*)(trustee + 12) == 1,
          "BuildTrusteeWithNameW sets TRUSTEE_IS_NAME");
    u8 evbuf[32];
    u32 elen = sizeof(evbuf);
    bool ok = trt_CreateWellKnownSid(1, nullptr, evbuf, &elen) == 1;
    u8 owner_tr[32];
    trt_BuildTrusteeWithSidW(owner_tr, evbuf);
    u8 ea[48];
    trt_BuildExplicitAccessWithNameW(ea, name, 0x001F01FF, 1, 0);
    void* new_sd = nullptr;
    u32 new_size = 0;
    u32 rc = trt_BuildSecurityDescriptorW(owner_tr, nullptr, 1, ea, 0,
                                          nullptr, nullptr, &new_size,
                                          &new_sd);
    // A NAME-form entry cannot be resolved without a domain: the honest
    // answer is ERROR_NONE_MAPPED, not a fabricated SID.
    CHECK(rc == 1332, "BuildSecurityDescriptorW rejects name-form entries");
    u8 ea2[48];
    memset(ea2, 0, sizeof(ea2));
    *(u32*)ea2 = 0x001F01FF;
    *(u32*)(ea2 + 4) = 1;  // GRANT_ACCESS
    trt_BuildTrusteeWithSidW(ea2 + 16, evbuf);
    rc = trt_BuildSecurityDescriptorW(owner_tr, nullptr, 1, ea2, 0, nullptr,
                                      nullptr, &new_size, &new_sd);
    CHECK(rc == 0 && new_sd && trt_IsValidSecurityDescriptor(new_sd) == 1,
          "BuildSecurityDescriptorW builds a valid SD from SID entries");
    (void)ok;
  }

  {
    // Honest-error remainder + token helpers.
    CHECK(trt_GetSecurityInfo(nullptr, 0, 0, nullptr, nullptr, nullptr,
                              nullptr, nullptr) == 50,
          "GetSecurityInfo -> ERROR_NOT_SUPPORTED");
    CHECK(trt_SetSecurityInfo(nullptr, 0, 0, nullptr, nullptr, nullptr,
                              nullptr) == 50,
          "SetSecurityInfo -> ERROR_NOT_SUPPORTED");
    CHECK(trt_RegSetKeySecurity(nullptr, 0, nullptr) == 50,
          "RegSetKeySecurity -> ERROR_NOT_SUPPORTED");
    CHECK(trt_InitiateSystemShutdownExW(nullptr, nullptr, 0, 0, 0, 0) == 0,
          "InitiateSystemShutdownExW refuses (never reboots)");
    CHECK(trt_RegDisablePredefinedCache() == 0,
          "RegDisablePredefinedCache -> SUCCESS");
    void* tok = nullptr;
    bool ok = trt_OpenProcessToken((void*)0xFFFFFFFFFFFFFFFFull, 0x8, &tok) !=
                  nullptr &&
              tok != nullptr;
    CHECK(ok, "OpenProcessToken (host) -> pseudo token");
    if (ok) {
      void* dup = nullptr;
      CHECK(trt_DuplicateTokenEx(tok, 0, nullptr, 0, 0, &dup) == 1 && dup,
            "DuplicateTokenEx duplicates the pseudo token");
      CHECK(trt_SetThreadToken(nullptr, tok) == 1,
            "SetThreadToken impersonates");
      CHECK(trt_SetThreadToken(nullptr, nullptr) == 1,
            "SetThreadToken(NULL) reverts");
    }
  }

  {
    // Credential Manager: write, read back, enumerate, delete. The C:
    // drive is mounted at argv[2], so the store lands next to the hive.
    const u16 target[] = {'T', 'i', 'r', 'a', 'm', 'i', 's', 'u', 'T', 'e',
                          's', 't', 0};
    const u16 user[] = {'P', 'l', 'a', 'y', 'e', 'r', 0};
    const u8 blob[] = {'s', '3', 'c', 'r', '3', 't', 0};
    // CREDENTIAL (80 bytes): Type(4) TargetName(8) LastWritten(8)
    // CredentialBlobSize(4) CredentialBlob(8) Persist(4) UserName(8).
    u8 cred[80];
    memset(cred, 0, sizeof(cred));
    *(u32*)(cred + 4) = 1;  // CRED_TYPE_GENERIC
    void* tp = (void*)target;
    memcpy(cred + 8, &tp, 8);
    *(u32*)(cred + 32) = 7;  // CredentialBlobSize
    void* bp = (void*)blob;
    memcpy(cred + 40, &bp, 8);
    *(u32*)(cred + 48) = 1;  // CRED_PERSIST_LOCAL_MACHINE
    void* up = (void*)user;
    memcpy(cred + 72, &up, 8);
    CHECK(trt_CredWriteW(cred, 0) == 1, "CredWriteW stores a credential");
    void* out = nullptr;
    bool ok = trt_CredReadW(target, 1, 0, &out) == 1 && out;
    if (out) {
      const u8* c = (const u8*)out;
      const u32 bsz = *(const u32*)(c + 32);
      const void* bptr = nullptr;
      memcpy(&bptr, c + 40, 8);
      const void* uname = nullptr;
      memcpy(&uname, c + 72, 8);
      ok = ok && bsz == 7 && bptr && memcmp(bptr, blob, 7) == 0;
      u16 uname0 = 0;  // the stored username may be unaligned
      if (uname) memcpy(&uname0, uname, 2);
      ok = ok && uname && uname0 == 'P';
      trt_CredFree(out);
    }
    CHECK(ok, "CredReadW returns the stored blob + username");
    // Overwrite with a different blob, read it back.
    const u8 blob2[] = {'n', 'e', 'w', 0};
    *(u32*)(cred + 32) = 4;
    void* bp2 = (void*)blob2;
    memcpy(cred + 40, &bp2, 8);
    CHECK(trt_CredWriteW(cred, 0) == 1, "CredWriteW overwrites a credential");
    out = nullptr;
    ok = trt_CredReadW(target, 1, 0, &out) == 1 && out;
    if (out) {
      const u8* c = (const u8*)out;
      const u32 bsz = *(const u32*)(c + 32);
      const void* bptr = nullptr;
      memcpy(&bptr, c + 40, 8);
      ok = ok && bsz == 4 && bptr && memcmp(bptr, blob2, 4) == 0;
      trt_CredFree(out);
    }
    CHECK(ok, "CredReadW returns the overwritten blob");
    u32 count = 0;
    void** list = nullptr;
    ok = trt_CredEnumerateW(nullptr, 0, &count, &list) == 1 && count >= 1 &&
         list;
    CHECK(ok, "CredEnumerateW lists the stored credential");
    if (list) trt_CredFree(list);
    CHECK(trt_CredDeleteW(target, 1, 0) == 1, "CredDeleteW removes it");
    out = nullptr;
    CHECK(trt_CredReadW(target, 1, 0, &out) == 0 && !out,
          "CredReadW after delete fails ERROR_NOT_FOUND");
  }

  {
    void* log = trt_RegisterEventSourceA(nullptr, "TiramisuTest");
    const char* strings[] = {"event log regression"};
    CHECK(log != nullptr, "RegisterEventSourceA -> real source record");
    CHECK(log && trt_ReportEventA(log, 4, 0, 4242, nullptr, 1, 0, strings,
                                  nullptr) == 1,
          "ReportEventA writes the event");
    CHECK(trt_RegisterEventSourceA("remote", "X") == nullptr,
          "remote event log rejected honestly");
    CHECK(log && trt_DeregisterEventSource(log) == 1,
          "DeregisterEventSource frees the record");
  }

  // Handle-table behaviour (GitHub #24): predefined roots in every widened
  // form, subkey-of-returned-handle, sign-extended issued handles, query,
  // close, and use-after-close.
  {
    void* h = nullptr;
    CHECK(trt_RegCreateKeyExA(0x80000002ull, "Software\\Valve\\Steam", 0, nullptr,
                              0, 0xF003F, nullptr, &h, nullptr) == 0 && h,
          "RegCreateKeyExA(HKLM) returns an issued handle");
    const u64 hv = (u64)(uintptr_t)h;
    const u8 lang[] = "english";
    CHECK(trt_RegSetValueExA(hv, "Language", 0, 1, lang, sizeof(lang)) == 0,
          "RegSetValueExA on issued handle");
    void* h32 = nullptr;
    CHECK(trt_RegOpenKeyExA(0xFFFFFFFF80000002ull, "Software\\Valve", 0, 1, &h32) == 0 && h32,
          "RegOpenKeyExA(sign-extended HKLM)");
    const u64 parent = (u64)(uintptr_t)h32;
    char name[7] = "------", cls[2] = "x";
    u32 n = 5, nc = 2;
    u64 stamp = ~0ull;
    CHECK(trt_RegEnumKeyExA(parent, 0, name, &n, nullptr, cls, &nc, &stamp) == 234 &&
          !strcmp(name,"------"), "no partial write without terminator space");
    n = 6;
    CHECK(trt_RegEnumKeyExA(parent, 0, name, &n, nullptr, cls, &nc, &stamp) == 0 &&
          n == 5 && !strcmp(name,"Steam") && !nc && !cls[0] && !stamp,
          "RegEnumKeyExA counts characters, writes class and FILETIME through correct slots");
    u16 wide[7] = {0,0,0,0,0,1,77};
    n = 6;
    CHECK(trt_RegEnumKeyExW(parent, 0, wide, &n, nullptr, nullptr, nullptr, nullptr) == 0 &&
          n == 5 && wide[0] == 'S' && wide[4] == 'm' && !wide[5] && wide[6] == 77,
          "RegEnumKeyExW measures WCHARs and preserves sentinel");
    CHECK(trt_RegEnumKeyExA(parent, 0, name, nullptr, nullptr, nullptr, nullptr, nullptr) == 87,
          "RegEnumKeyExA requires a length pointer");
    void* h2 = nullptr;
    CHECK(trt_RegOpenKeyExA((u64)(uintptr_t)h32, "Steam", 0, 1, &h2) == 0 && h2,
          "RegOpenKeyExA(subkey of a returned handle)");
    void* h3 = nullptr;
    CHECK(trt_RegOpenKeyExA(0x80000002ull, "Software\\Valve\\Steam", 0, 0x101, &h3) == 0 && h3,
          "RegOpenKeyExA with KEY_WOW64_32KEY succeeds");
    void* h4 = nullptr;
    CHECK(trt_RegOpenKeyExA(0x80000002ull, nullptr, 0, 1, &h4) == 0 && h4,
          "RegOpenKeyExA with NULL subkey reopens the key");
    // the sign-extended spelling of an issued handle must still resolve
    const u64 sx = 0xFFFFFFFF00000000ull | (u32)hv;
    u8 buf[32] = {0};
    u32 cb = sizeof(buf), ty = 0;
    CHECK(trt_RegQueryValueExA(sx, "Language", nullptr, &ty, buf, &cb) == 0 &&
              ty == 1 && strcmp((const char*)buf, "english") == 0,
          "query Language through sign-extended issued handle");
    cb = sizeof(buf);
    CHECK(trt_RegQueryValueExA(hv, "Language", nullptr, &ty, buf, &cb) == 0 &&
              strcmp((const char*)buf, "english") == 0,
          "query Language through the returned handle");
    CHECK(trt_RegCloseKey(sx) == 0, "RegCloseKey accepts sign-extended issued handle");
    CHECK(trt_RegCloseKey(hv) == 6, "second RegCloseKey -> ERROR_INVALID_HANDLE");
    cb = sizeof(buf);
    CHECK(trt_RegQueryValueExA(hv, "Language", nullptr, &ty, buf, &cb) == 6,
          "query after close -> ERROR_INVALID_HANDLE");
    CHECK(trt_RegOpenKeyExA(0x80000002ull, "Software", 0, 1, nullptr) == 87,
          "NULL out pointer -> ERROR_INVALID_PARAMETER, not INVALID_HANDLE");
    void* bad = nullptr;
    CHECK(trt_RegOpenKeyExA(0x1234ull, "Software", 0, 1, &bad) == 6,
          "garbage hkey -> ERROR_INVALID_HANDLE");
    {
      static const u16 sub[] = {'S','o','f','t','w','a','r','e','\\','V','a','l','v','e',0};
      void* ht = nullptr;
      CHECK(trt_RegOpenKeyTransactedW(0x80000002ull, sub, 0, 1, &ht, nullptr, nullptr) == 0 && ht,
            "RegOpenKeyTransactedW opens an existing key");
      void* hm = nullptr;
      static const u16 nosuch[] = {'N','o','S','u','c','h',0};
      CHECK(trt_RegOpenKeyTransactedW(0x80000002ull, nosuch, 0, 1, &hm, nullptr, nullptr) == 2,
            "RegOpenKeyTransactedW missing key -> FILE_NOT_FOUND");
      if (ht) trt_RegCloseKey((u64)(uintptr_t)ht);
    }
    trt_RegCloseKey((u64)(uintptr_t)h32);
    trt_RegCloseKey((u64)(uintptr_t)h2);
    trt_RegCloseKey((u64)(uintptr_t)h3);
    trt_RegCloseKey((u64)(uintptr_t)h4);
  }

  // ---- GitHub #24: the predefined-HKEY contract, offline ----
  // A guest passes the real Win32 constant. The bridge must resolve every
  // winreg.h predefined key (0x80000000..0x80000006); before the fix only
  // five roots existed and HKEY_CURRENT_CONFIG was mis-keyed at 0x80000004
  // (which is really HKEY_PERFORMANCE_DATA), so a game reading the
  // hardware-profile/display hive got ERROR_INVALID_HANDLE (6) and aborted.
  {
    static const struct {
      u64 hkey;
      const char* name;
    } k_predefs[7] = {{0x80000000ull, "HKCR"},
                      {0x80000001ull, "HKCU"},
                      {0x80000002ull, "HKLM"},
                      {0x80000003ull, "HKU"},
                      {0x80000004ull, "HKPD"},
                      {0x80000005ull, "HKCC"},
                      {0x80000006ull, "HKDD"}};
    bool all_open = true;
    for (const auto& r : k_predefs) {
      void* h = nullptr;
      const int rc = trt_RegOpenKeyExA(r.hkey, nullptr, 0, 1, &h);
      if (rc != 0 || !h) {
        printf("  FAIL predefined %s (0x%llx) -> %d\n", r.name,
               (unsigned long long)r.hkey, rc);
        all_open = false;
      }
      if (h) trt_RegCloseKey((u64)(uintptr_t)h);
    }
    CHECK(all_open, "predefined HKCR/HKCU/HKLM/HKU/HKPD/HKCC/HKDD all open");

    // Sign-extended spellings (a 32-bit LONG widened to a pointer) resolve
    // too -- the old code accepted them for issued handles but a root like
    // 0xFFFFFFFF80000002 must not depend on which side of the widening the
    // compiler picked.
    static const u64 k_signed[3] = {0xFFFFFFFF80000000ull,
                                    0xFFFFFFFF80000002ull,
                                    0xFFFFFFFF80000005ull};
    bool signed_ok = true;
    for (u64 hk : k_signed) {
      void* h = nullptr;
      if (trt_RegOpenKeyExA(hk, nullptr, 0, 1, &h) != 0 || !h) signed_ok = false;
      if (h) trt_RegCloseKey((u64)(uintptr_t)h);
    }
    CHECK(signed_ok, "sign-extended 0x80000000/0x80000002/0x80000005 roots open");

    // Create -> set -> close -> reopen keeps the value and yields a fresh
    // valid handle.
    void* hc = nullptr;
    bool rt = trt_RegCreateKeyExA(0x80000001ull, "Software\\TiramisuIssue24",
                                  0, nullptr, 0, 0xF003F, nullptr, &hc,
                                  nullptr) == 0 && hc;
    const u64 hcv = (u64)(uintptr_t)hc;
    const u8 rtval[] = "issue24";
    rt = rt && trt_RegSetValueExA(hcv, "V", 0, 1, rtval, sizeof(rtval)) == 0;
    rt = rt && trt_RegCloseKey(hcv) == 0;
    void* hr = nullptr;
    rt = rt && trt_RegOpenKeyExA(0x80000001ull, "Software\\TiramisuIssue24", 0,
                                 1, &hr) == 0 && hr;
    const u64 hrv = (u64)(uintptr_t)hr;
    u8 rbuf[16] = {0};
    u32 rcb = sizeof(rbuf), rty = 0;
    rt = rt && trt_RegQueryValueExA(hrv, "V", nullptr, &rty, rbuf, &rcb) == 0 &&
         rty == 1 && strcmp((const char*)rbuf, "issue24") == 0;
    if (hr) trt_RegCloseKey(hrv);
    CHECK(rt, "create -> set -> close -> reopen round-trips the value");

    // Closed handle stays invalid; an absent key is FILE_NOT_FOUND, not 6.
    void* hdead = nullptr;
    bool dead = trt_RegCreateKeyExA(0x80000001ull,
                                    "Software\\TiramisuIssue24Dead", 0, nullptr,
                                    0, 0xF003F, nullptr, &hdead,
                                    nullptr) == 0 && hdead;
    const u64 deadv = (u64)(uintptr_t)hdead;
    dead = dead && trt_RegCloseKey(deadv) == 0;
    dead = dead && trt_RegCloseKey(deadv) == 6;
    void* dummy = nullptr;
    dead = dead && trt_RegOpenKeyExA(deadv, nullptr, 0, 1, &dummy) == 6;
    dead = dead && trt_RegOpenKeyExA(0x80000002ull, "No\\Such\\Path\\Here", 0,
                                     1, &dummy) == 2;
    CHECK(dead, "closed handle -> 6; absent subkey -> 2");

    // Closing one key must not invalidate a sibling handle.
    void* ha = nullptr;
    void* hb = nullptr;
    bool sib = trt_RegCreateKeyExA(0x80000001ull, "Software\\TiramisuI24A", 0,
                                   nullptr, 0, 0xF003F, nullptr, &ha,
                                   nullptr) == 0 && ha &&
               trt_RegCreateKeyExA(0x80000001ull, "Software\\TiramisuI24B", 0,
                                   nullptr, 0, 0xF003F, nullptr, &hb,
                                   nullptr) == 0 && hb;
    const u64 hbv = (u64)(uintptr_t)hb;
    if (ha) trt_RegCloseKey((u64)(uintptr_t)ha);
    u8 four[4] = {4, 0, 0, 0};
    sib = sib && trt_RegSetValueExA(hbv, "Four", 0, 4, four, 4) == 0;
    u8 gbuf[4] = {0};
    u32 gcb = sizeof(gbuf), gty = 0;
    sib = sib && trt_RegQueryValueExA(hbv, "Four", nullptr, &gty, gbuf, &gcb) ==
                   0 && gty == 4 && gbuf[0] == 4;
    if (hb) trt_RegCloseKey(hbv);
    CHECK(sib, "sibling handle survives RegCloseKey of another key");
  }

  // Stress: 256 simultaneously open keys -- no aliasing, no invalidation of
  // live handles, every handle closes exactly once.
  {
    static void* hs[256];
    int n = 0;
    bool created = true;
    for (int i = 0; i < 256; ++i) {
      char path[64];
      snprintf(path, sizeof(path), "Software\\TiramisuI24Stress\\K%03d", i);
      void* h = nullptr;
      if (trt_RegCreateKeyExA(0x80000001ull, path, 0, nullptr, 0, 0xF003F,
                              nullptr, &h, nullptr) != 0 || !h) {
        created = false;
        break;
      }
      hs[n++] = h;
    }
    CHECK(created, "stress: 256 keys created/open at once");
    std::vector<u64> vals(n);
    for (int i = 0; i < n; ++i) vals[i] = (u64)(uintptr_t)hs[i];
    std::sort(vals.begin(), vals.end());
    bool distinct = true;
    for (int i = 1; i < n; ++i)
      if (vals[i] == vals[i - 1]) distinct = false;
    CHECK(distinct, "stress: 256 handle values are distinct");
    bool usable = true;
    for (int i = 0; i < n; ++i) {
      u32 v = 0x24u;
      if (trt_RegSetValueExA((u64)(uintptr_t)hs[i], "N", 0, 4,
                             (const u8*)&v, 4) != 0) {
        usable = false;
        break;
      }
    }
    CHECK(usable, "stress: all 256 handles accept writes");
    bool closed = true;
    for (int i = 0; i < n; ++i)
      if (trt_RegCloseKey((u64)(uintptr_t)hs[i]) != 0) closed = false;
    CHECK(closed, "stress: all 256 handles close exactly once");
  }

  // the hive must exist on disk and carry the value
  char hive_path[512];
  snprintf(hive_path, sizeof(hive_path), "%s/registry.hiv", argv[2]);
  size_t hsize = 0;
  u8* hive = read_file(hive_path, &hsize);
  CHECK(hive != nullptr && hsize > 0, "hive written to the guest's C: drive");
  if (hive) {
    // the hive stores strings hex-encoded (UTF-16 survives the round trip)
    const char* needle = "73006800610064006f007700";
    bool found = false;
    for (size_t i = 0; i + strlen(needle) <= hsize; ++i)
      if (memcmp(hive + i, needle, strlen(needle)) == 0) { found = true; break; }
    CHECK(found, "the written value is persisted in the hive");
    free(hive);
  }


  // ---- Lane 7: Wine POSIX-to-MSIX advapi32 / bcrypt / crypt32 / ktmw32 tests ----
  {
    // Register bcrypt, crypt32, ktmw32 (idempotent with advapi32)
    trt_bridge_register_bcrypt();
    trt_bridge_register_crypt32();
    trt_bridge_register_ktmw32();

    auto resolve = [](const char* dll, const char* sym) -> void* {
      return trt_resolve_module(nullptr, dll, sym, 0);
    };

    // 1. Registry: RegSetKeyValueW/A, RegDeleteKeyValueW/A, RegCopyTreeW/A,
    //    RegNotifyChangeKeyValue, RegSetValueW, RegOpenKeyTransactedA,
    //    RegDeleteKeyTransactedW/A, RegQueryMultipleValuesW/A,
    //    RegLoadMUIStringW, RegDisable/Enable/QueryReflectionKey
    typedef int (TRT_GUEST_ABI* pfn_RegSetKeyValueW)(u64, const u16*, const u16*, u32, const void*, u32);
    typedef int (TRT_GUEST_ABI* pfn_RegSetKeyValueA)(u64, const char*, const char*, u32, const void*, u32);
    typedef int (TRT_GUEST_ABI* pfn_RegDeleteKeyValueW)(u64, const u16*, const u16*);
    typedef int (TRT_GUEST_ABI* pfn_RegDeleteKeyValueA)(u64, const char*, const char*);
    typedef int (TRT_GUEST_ABI* pfn_RegCopyTreeW)(u64, const u16*, u64);
    typedef int (TRT_GUEST_ABI* pfn_RegCopyTreeA)(u64, const char*, u64);
    typedef int (TRT_GUEST_ABI* pfn_RegNotifyChangeKeyValue)(u64, int, u32, void*, int);
    typedef int (TRT_GUEST_ABI* pfn_RegSetValueW)(u64, const u16*, u32, const u16*, u32);
    typedef int (TRT_GUEST_ABI* pfn_RegOpenKeyTransactedA)(u64, const char*, u32, u32, void**, void*, void*);
    typedef int (TRT_GUEST_ABI* pfn_RegDeleteKeyTransactedW)(u64, const u16*, u32, u32, void*, void*);
    typedef int (TRT_GUEST_ABI* pfn_RegDeleteKeyTransactedA)(u64, const char*, u32, u32, void*, void*);
    typedef int (TRT_GUEST_ABI* pfn_RegQueryMultipleValuesW)(u64, void*, u32, u16*, u32*);
    typedef int (TRT_GUEST_ABI* pfn_RegQueryMultipleValuesA)(u64, void*, u32, char*, u32*);
    typedef int (TRT_GUEST_ABI* pfn_RegLoadMUIStringW)(u64, const u16*, u16*, u32, u32*, u32, const u16*);
    typedef int (TRT_GUEST_ABI* pfn_RegRefl)(u64);
    typedef int (TRT_GUEST_ABI* pfn_RegQueryRefl)(u64, int*);

    auto fn_SetKVW = (pfn_RegSetKeyValueW)resolve("advapi32.dll", "RegSetKeyValueW");
    auto fn_SetKVA = (pfn_RegSetKeyValueA)resolve("advapi32.dll", "RegSetKeyValueA");
    auto fn_DelKVW = (pfn_RegDeleteKeyValueW)resolve("advapi32.dll", "RegDeleteKeyValueW");
    auto fn_DelKVA = (pfn_RegDeleteKeyValueA)resolve("advapi32.dll", "RegDeleteKeyValueA");
    auto fn_CopyW  = (pfn_RegCopyTreeW)resolve("advapi32.dll", "RegCopyTreeW");
    auto fn_CopyA  = (pfn_RegCopyTreeA)resolve("advapi32.dll", "RegCopyTreeA");
    auto fn_Notify = (pfn_RegNotifyChangeKeyValue)resolve("advapi32.dll", "RegNotifyChangeKeyValue");
    auto fn_SetVW  = (pfn_RegSetValueW)resolve("advapi32.dll", "RegSetValueW");
    auto fn_OpenTA = (pfn_RegOpenKeyTransactedA)resolve("advapi32.dll", "RegOpenKeyTransactedA");
    auto fn_DelTW  = (pfn_RegDeleteKeyTransactedW)resolve("advapi32.dll", "RegDeleteKeyTransactedW");
    auto fn_DelTA  = (pfn_RegDeleteKeyTransactedA)resolve("advapi32.dll", "RegDeleteKeyTransactedA");
    auto fn_QMVW   = (pfn_RegQueryMultipleValuesW)resolve("advapi32.dll", "RegQueryMultipleValuesW");
    auto fn_QMVA   = (pfn_RegQueryMultipleValuesA)resolve("advapi32.dll", "RegQueryMultipleValuesA");
    auto fn_MUIW   = (pfn_RegLoadMUIStringW)resolve("advapi32.dll", "RegLoadMUIStringW");
    auto fn_DisRef = (pfn_RegRefl)resolve("advapi32.dll", "RegDisableReflectionKey");
    auto fn_EnRef  = (pfn_RegRefl)resolve("advapi32.dll", "RegEnableReflectionKey");
    auto fn_QRef   = (pfn_RegQueryRefl)resolve("advapi32.dll", "RegQueryReflectionKey");

    CHECK(fn_SetKVW && fn_SetKVA && fn_DelKVW && fn_DelKVA && fn_CopyW && fn_CopyA &&
          fn_Notify && fn_SetVW && fn_OpenTA && fn_DelTW && fn_DelTA &&
          fn_QMVW && fn_QMVA && fn_MUIW && fn_DisRef && fn_EnRef && fn_QRef,
          "all 17 new advapi32 registry exports resolve");

    if (fn_SetKVW && fn_SetKVA && fn_DelKVW && fn_DelKVA && fn_CopyW && fn_CopyA) {
      static const u16 wsub[] = {'S','o','f','t','w','a','r','e','\\','L','a','n','e','7','S','r','c',0};
      static const u16 wval[] = {'G','r','e','e','t',0};
      static const u16 wdat[] = {'H','e','l','l','o',0};
      CHECK(fn_SetKVW(0x80000001ull, wsub, wval, 1, wdat, sizeof(wdat)) == 0,
            "RegSetKeyValueW creates subkey and writes REG_SZ");
      u32 dw = 0x12345678u;
      CHECK(fn_SetKVA(0x80000001ull, "Software\\Lane7Src", "Num", 4, &dw, 4) == 0,
            "RegSetKeyValueA writes REG_DWORD");

      // RegCopyTreeA into Software\Lane7Dst
      void* hdst = nullptr;
      CHECK(trt_RegCreateKeyExA(0x80000001ull, "Software\\Lane7Dst", 0, nullptr, 0, 0, nullptr, &hdst, nullptr) == 0 && hdst,
            "create destination key for RegCopyTreeA");
      CHECK(fn_CopyA(0x80000001ull, "Software\\Lane7Src", (u64)(uintptr_t)hdst) == 0,
            "RegCopyTreeA copies subtree");
      u32 got_dw = 0, cb_dw = 4, ty_dw = 0;
      CHECK(trt_RegQueryValueExA((u64)(uintptr_t)hdst, "Num", nullptr, &ty_dw, (u8*)&got_dw, &cb_dw) == 0 &&
            got_dw == 0x12345678u, "RegCopyTreeA preserved DWORD value");

      // RegLoadMUIStringW
      u16 mui[16] = {};
      u32 mui_cb = 0;
      CHECK(fn_MUIW((u64)(uintptr_t)hdst, wval, mui, sizeof(mui), &mui_cb, 0, nullptr) == 0 &&
            mui[0] == 'H' && mui[4] == 'o' && mui[5] == 0,
            "RegLoadMUIStringW reads wide string value");

      // RegQueryMultipleValuesW & A
      struct valent { const void* name; u32 len; u32 pad0; uintptr_t ptr; u32 type; u32 pad1; };
      valent vw[1] = {{wval, 0, 0, 0, 0, 0}};
      u16 mbufW[32] = {};
      u32 mszW = sizeof(mbufW);
      CHECK(fn_QMVW((u64)(uintptr_t)hdst, vw, 1, mbufW, &mszW) == 0 && vw[0].type == 1 && vw[0].len == sizeof(wdat),
            "RegQueryMultipleValuesW returns value and type");
      valent va[1] = {{"Num", 0, 0, 0, 0, 0}};
      char mbufA[32] = {};
      u32 mszA = sizeof(mbufA);
      CHECK(fn_QMVA((u64)(uintptr_t)hdst, va, 1, mbufA, &mszA) == 0 && va[0].type == 4 && va[0].len == 4,
            "RegQueryMultipleValuesA returns DWORD value");

      // RegNotifyChangeKeyValue + Reflection (sync form blocks until a
      // change now -- proven in the R14 block; here: validation only)
      CHECK(fn_Notify((u64)(uintptr_t)hdst, 1, 0, nullptr, 1) == 87 &&
            fn_Notify((u64)(uintptr_t)hdst, 1, 0xF, nullptr, 1) == 87 &&
            fn_Notify(0xdead, 1, 0xF, nullptr, 1) == 6,
            "RegNotifyChangeKeyValue validates filter/async event/handle");
      int refl_dis = 0;
      CHECK(fn_DisRef((u64)(uintptr_t)hdst) == 0 && fn_EnRef((u64)(uintptr_t)hdst) == 0 &&
            fn_QRef((u64)(uintptr_t)hdst, &refl_dis) == 0 && refl_dis == 1,
            "Reg*ReflectionKey helpers succeed");

      // RegSetValueW + RegOpenKeyTransactedA + RegDeleteKeyValueW/A + RegDeleteKeyTransactedA/W
      static const u16 wdef[] = {'D','e','f',0};
      static const u16 wtmp[] = {'S','o','f','t','w','a','r','e','\\','L','a','n','e','7','T','m','p',0};
      CHECK(fn_SetVW(0x80000001ull, wtmp, 1, wdef, 0) == 0, "RegSetValueW sets default value");
      void* hta = nullptr;
      CHECK(fn_OpenTA(0x80000001ull, "Software\\Lane7Tmp", 0, 1, &hta, nullptr, nullptr) == 0 && hta,
            "RegOpenKeyTransactedA opens key");
      if (hta) trt_RegCloseKey((u64)(uintptr_t)hta);
      CHECK(fn_DelTW(0x80000001ull, wtmp, 0, 0, nullptr, nullptr) == 0, "RegDeleteKeyTransactedW deletes key");
      CHECK(fn_DelKVW(0x80000001ull, wsub, wval) == 0 &&
            fn_DelKVA(0x80000001ull, "Software\\Lane7Src", "Num") == 0,
            "RegDeleteKeyValueW/A remove values");
      trt_RegCloseKey((u64)(uintptr_t)hdst);
      CHECK(fn_DelTA(0x80000001ull, "Software\\Lane7Src", 0, 0, nullptr, nullptr) == 0 &&
            fn_DelTA(0x80000001ull, "Software\\Lane7Dst", 0, 0, nullptr, nullptr) == 0,
            "RegDeleteKeyTransactedA cleans up keys");
    }

    // 2. advapi32 Privilege / SID / HWProfileW / FileSecurityA / ETW / CryptoAPI / SystemFunction040/041
    typedef int (TRT_GUEST_ABI* pfn_GetCurrentHwProfileW)(void*);
    typedef int (TRT_GUEST_ABI* pfn_LookupPrivW)(const u16*, const void*, u16*, u32*);
    typedef int (TRT_GUEST_ABI* pfn_LookupPrivA)(const char*, const void*, char*, u32*);
    typedef u32 (TRT_GUEST_ABI* pfn_GetSidLenReq)(u8);
    typedef int (TRT_GUEST_ABI* pfn_EqualPrefixSid)(const void*, const void*);
    typedef int (TRT_GUEST_ABI* pfn_IsWellKnownSid)(const void*, u32);
    typedef int (TRT_GUEST_ABI* pfn_CreateWKSid)(u32, const void*, void*, u32*);
    typedef u32 (TRT_GUEST_ABI* pfn_RegTraceW)(void*, void*, const void*, u32, void*, const u16*, const u16*, u64*);
    typedef u32 (TRT_GUEST_ABI* pfn_UnregTrace)(u64);
    typedef u32 (TRT_GUEST_ABI* pfn_SysFn40)(void*, u32, u32);

    auto fn_HwW   = (pfn_GetCurrentHwProfileW)resolve("advapi32.dll", "GetCurrentHwProfileW");
    auto fn_LPW   = (pfn_LookupPrivW)resolve("advapi32.dll", "LookupPrivilegeNameW");
    auto fn_LPA   = (pfn_LookupPrivA)resolve("advapi32.dll", "LookupPrivilegeNameA");
    auto fn_SidLR = (pfn_GetSidLenReq)resolve("advapi32.dll", "GetSidLengthRequired");
    auto fn_EqPre = (pfn_EqualPrefixSid)resolve("advapi32.dll", "EqualPrefixSid");
    auto fn_IsWK  = (pfn_IsWellKnownSid)resolve("advapi32.dll", "IsWellKnownSid");
    auto fn_CrWK  = (pfn_CreateWKSid)resolve("advapi32.dll", "CreateWellKnownSid");
    auto fn_RTGW  = (pfn_RegTraceW)resolve("advapi32.dll", "RegisterTraceGuidsW");
    auto fn_UTG   = (pfn_UnregTrace)resolve("advapi32.dll", "UnregisterTraceGuids");
    auto fn_SF40  = (pfn_SysFn40)resolve("advapi32.dll", "SystemFunction040");
    auto fn_SF41  = (pfn_SysFn40)resolve("advapi32.dll", "SystemFunction041");

    CHECK(fn_HwW && fn_LPW && fn_LPA && fn_SidLR && fn_EqPre && fn_IsWK &&
          fn_RTGW && fn_UTG && fn_SF40 && fn_SF41 &&
          resolve("advapi32.dll", "GetFileSecurityA") &&
          resolve("advapi32.dll", "SetFileSecurityA") &&
          resolve("advapi32.dll", "GetNamedSecurityInfoA") &&
          resolve("advapi32.dll", "SetNamedSecurityInfoA") &&
          resolve("advapi32.dll", "RegisterTraceGuidsA") &&
          resolve("advapi32.dll", "GetTraceLoggerHandle") &&
          resolve("advapi32.dll", "GetTraceEnableLevel") &&
          resolve("advapi32.dll", "GetTraceEnableFlags") &&
          resolve("advapi32.dll", "CryptDuplicateHash") &&
          resolve("advapi32.dll", "CryptContextAddRef"),
          "all 20 new advapi32 security/ETW/crypto exports resolve");

    u8 hw[256] = {};
    CHECK(fn_HwW(hw) == 1 && *(u32*)hw == 1 && *(u16*)(hw + 4) == '{',
          "GetCurrentHwProfileW populates dock info & GUID");
    u32 luid_dbg[2] = {20u, 0u};  // SeDebugPrivilege
    char pnameA[64] = {}; u32 pA = sizeof(pnameA);
    u16 pnameW[64] = {}; u32 pW = 64;
    CHECK(fn_LPA(nullptr, luid_dbg, pnameA, &pA) == 1 && strcmp(pnameA, "SeDebugPrivilege") == 0 &&
          fn_LPW(nullptr, luid_dbg, pnameW, &pW) == 1 && pnameW[0] == 'S' && pnameW[2] == 'D',
          "LookupPrivilegeNameA/W resolve LUID 20 -> SeDebugPrivilege");
    CHECK(fn_SidLR(4) == 24, "GetSidLengthRequired(4) == 24");
    u8 sid1[68] = {}, sid2[68] = {}; u32 s1 = 68, s2 = 68;
    CHECK(fn_CrWK(1 /*WinWorldSid*/, nullptr, sid1, &s1) == 1 &&
          fn_CrWK(1 /*WinWorldSid*/, nullptr, sid2, &s2) == 1 &&
          fn_IsWK(sid1, 1) == 1 && fn_EqPre(sid1, sid2) == 1,
          "IsWellKnownSid & EqualPrefixSid match WinWorldSid");
    u64 tr_h = 0;
    CHECK(fn_RTGW(nullptr, nullptr, nullptr, 0, nullptr, nullptr, nullptr, &tr_h) == 0 &&
          tr_h != 0 && fn_UTG(tr_h) == 0,
          "RegisterTraceGuidsW/UnregisterTraceGuids round-trip");
    u8 mem_buf[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    u8 mem_orig[16]; memcpy(mem_orig, mem_buf, 16);
    CHECK(fn_SF40(mem_buf, 16, 0) == 0 && memcmp(mem_buf, mem_orig, 16) != 0 &&
          fn_SF41(mem_buf, 16, 0) == 0 && memcmp(mem_buf, mem_orig, 16) == 0,
          "SystemFunction040/041 encrypt and decrypt in place");

    // 3. bcrypt.dll: 6 new exports
    typedef u32 (TRT_GUEST_ABI* pfn_BCryptEnumAlgorithms)(u32, u32*, void**, u32);
    typedef void (TRT_GUEST_ABI* pfn_BCryptFreeBuffer)(void*);
    typedef u32 (TRT_GUEST_ABI* pfn_BCryptRegCfg)(void**);
    typedef u32 (TRT_GUEST_ABI* pfn_BCryptUnregCfg)(void*);
    auto fn_BCEnum = (pfn_BCryptEnumAlgorithms)resolve("bcrypt.dll", "BCryptEnumAlgorithms");
    auto fn_BCFree = (pfn_BCryptFreeBuffer)resolve("bcrypt.dll", "BCryptFreeBuffer");
    auto fn_BCRegC = (pfn_BCryptRegCfg)resolve("bcrypt.dll", "BCryptRegisterConfigChangeNotify");
    auto fn_BCUnrC = (pfn_BCryptUnregCfg)resolve("bcrypt.dll", "BCryptUnregisterConfigChangeNotify");
    CHECK(fn_BCEnum && fn_BCFree && fn_BCRegC && fn_BCUnrC &&
          resolve("bcrypt.dll", "BCryptDuplicateKey") &&
          resolve("bcrypt.dll", "BCryptDestroySecret"),
          "all 6 new bcrypt exports resolve");
    u32 acnt = 0; void* alist = nullptr;
    CHECK(fn_BCEnum(0, &acnt, &alist, 0) == 0 && acnt == 14 && alist != nullptr,
          "BCryptEnumAlgorithms returns 14 supported algorithms");
    fn_BCFree(alist);
    void* cfg_ev = nullptr;
    CHECK(fn_BCRegC(&cfg_ev) == 0 && cfg_ev != nullptr && fn_BCUnrC(cfg_ev) == 0,
          "BCryptRegister/UnregisterConfigChangeNotify round-trip");

    // 4. crypt32.dll: 14 new exports
    typedef int (TRT_GUEST_ABI* pfn_CryptBinaryToStringW)(const u8*, u32, u32, u16*, u32*);
    typedef int (TRT_GUEST_ABI* pfn_CryptProtectMemory)(void*, u32, u32);
    typedef void* (TRT_GUEST_ABI* pfn_CertOpenStore)(const char*, u32, void*, u32, const void*);
    typedef void* (TRT_GUEST_ABI* pfn_CertDupStore)(void*);
    typedef int (TRT_GUEST_ABI* pfn_CertCtrlStore)(void*, u32, u32, const void*);
    typedef int (TRT_GUEST_ABI* pfn_CertCloseStore)(void*, u32);
    typedef void* (TRT_GUEST_ABI* pfn_CryptMemAlloc)(u32);
    typedef void* (TRT_GUEST_ABI* pfn_CryptMemRealloc)(void*, u32);
    typedef void (TRT_GUEST_ABI* pfn_CryptMemFree)(void*);
    typedef int (TRT_GUEST_ABI* pfn_CryptHashCertificate)(void*, u32, u32, const u8*, u32, u8*, u32*);

    auto fn_Bin2W = (pfn_CryptBinaryToStringW)resolve("crypt32.dll", "CryptBinaryToStringW");
    auto fn_ProtM = (pfn_CryptProtectMemory)resolve("crypt32.dll", "CryptProtectMemory");
    auto fn_UnprM = (pfn_CryptProtectMemory)resolve("crypt32.dll", "CryptUnprotectMemory");
    auto fn_COpen = (pfn_CertOpenStore)resolve("crypt32.dll", "CertOpenStore");
    auto fn_CDup  = (pfn_CertDupStore)resolve("crypt32.dll", "CertDuplicateStore");
    auto fn_CCtrl = (pfn_CertCtrlStore)resolve("crypt32.dll", "CertControlStore");
    auto fn_CCls  = (pfn_CertCloseStore)resolve("crypt32.dll", "CertCloseStore");
    auto fn_MAlc  = (pfn_CryptMemAlloc)resolve("crypt32.dll", "CryptMemAlloc");
    auto fn_MRea  = (pfn_CryptMemRealloc)resolve("crypt32.dll", "CryptMemRealloc");
    auto fn_MFre  = (pfn_CryptMemFree)resolve("crypt32.dll", "CryptMemFree");
    auto fn_HashC = (pfn_CryptHashCertificate)resolve("crypt32.dll", "CryptHashCertificate");

    CHECK(fn_Bin2W && fn_ProtM && fn_UnprM && fn_CDup && fn_CCtrl &&
          fn_MAlc && fn_MRea && fn_MFre && fn_HashC &&
          resolve("crypt32.dll", "CryptEncodeObjectEx") &&
          resolve("crypt32.dll", "CertDeleteCertificateFromStore") &&
          resolve("crypt32.dll", "CertCompareCertificate") &&
          resolve("crypt32.dll", "CertCompareCertificateName") &&
          resolve("crypt32.dll", "CertVerifyTimeValidity"),
          "all 14 new crypt32 exports resolve");

    const u8 raw3[3] = {'a', 'b', 'c'};
    u16 b64w[16] = {}; u32 b64len = 16;
    CHECK(fn_Bin2W(raw3, 3, 0x40000001u /*BASE64|NOCRLF*/, b64w, &b64len) == 1 &&
          b64len == 4 && b64w[0] == 'Y' && b64w[1] == 'W' && b64w[2] == 'J' && b64w[3] == 'j',
          "CryptBinaryToStringW encodes Base64");
    u8 pmem[32]; for (u32 i = 0; i < 32; ++i) pmem[i] = (u8)(i * 7 + 3);
    u8 pmem_orig[32]; memcpy(pmem_orig, pmem, 32);
    CHECK(fn_ProtM(pmem, 32, 0) == 1 && memcmp(pmem, pmem_orig, 32) != 0 &&
          fn_UnprM(pmem, 32, 0) == 1 && memcmp(pmem, pmem_orig, 32) == 0,
          "CryptProtectMemory/CryptUnprotectMemory AES-128-CBC round-trip");
    void* cst = fn_COpen((const char*)(uintptr_t)2 /*CERT_STORE_PROV_MEMORY*/, 0, nullptr, 0, nullptr);
    CHECK(cst != nullptr && fn_CDup(cst) == cst && fn_CCtrl(cst, 0, 1, nullptr) == 1 &&
          fn_CCls(cst, 0) == 1 && fn_CCls(cst, 0) == 1,
          "CertDuplicateStore/CertControlStore/CertCloseStore refcounted round-trip");
    void* cm = fn_MAlc(16);
    cm = fn_MRea(cm, 64);
    CHECK(cm != nullptr, "CryptMemAlloc/CryptMemRealloc succeed");
    fn_MFre(cm);
    u8 digest[32] = {}; u32 dlen = 32;
    CHECK(fn_HashC(nullptr, 0x800Cu /*CALG_SHA_256*/, 0, raw3, 3, digest, &dlen) == 1 &&
          dlen == 32 && digest[0] == 0xBA && digest[1] == 0x78 && digest[2] == 0x16 && digest[3] == 0xBF,
          "CryptHashCertificate computes exact SHA-256('abc')");

    // 5. ktmw32.dll: 5 new exports
    typedef void* (TRT_STDCALL* pfn_CreateTx)(void*, const void*, u32, u32, u32, u32, const u16*);
    typedef void* (TRT_STDCALL* pfn_OpenTx)(u32, const void*);
    typedef int (TRT_STDCALL* pfn_GetTxId)(void*, void*);
    typedef int (TRT_STDCALL* pfn_GetTxInfo)(void*, u32*, u32*, u32*, u32*, u32, u16*);
    typedef int (TRT_STDCALL* pfn_SetTxInfo)(void*, u32, u32, u32, const u16*);
    typedef int (TRT_STDCALL* pfn_CommitTxAsync)(void*);
    auto fn_CrTx = (pfn_CreateTx)resolve("ktmw32.dll", "CreateTransaction");
    auto fn_OpTx = (pfn_OpenTx)resolve("ktmw32.dll", "OpenTransaction");
    auto fn_IdTx = (pfn_GetTxId)resolve("ktmw32.dll", "GetTransactionId");
    auto fn_GtTx = (pfn_GetTxInfo)resolve("ktmw32.dll", "GetTransactionInformation");
    auto fn_StTx = (pfn_SetTxInfo)resolve("ktmw32.dll", "SetTransactionInformation");
    auto fn_CmTA = (pfn_CommitTxAsync)resolve("ktmw32.dll", "CommitTransactionAsync");
    CHECK(fn_CrTx && fn_OpTx && fn_IdTx && fn_GtTx && fn_StTx && fn_CmTA &&
          resolve("ktmw32.dll", "RollbackTransactionAsync"),
          "all 5 new ktmw32 exports resolve");
    static const u16 txdesc1[] = {'L','a','n','e','7',0};
    static const u16 txdesc2[] = {'U','p','d',0};
    void* tx = fn_CrTx(nullptr, nullptr, 0, 1, 2, 5000, txdesc1);
    u8 guid[16] = {};
    u32 outc = 0, isol = 0, isofl = 0, tout = 0; u16 dgot[16] = {};
    CHECK(tx != (void*)(uintptr_t)~0ull && fn_IdTx(tx, guid) == 1 &&
          fn_OpTx(0, guid) == tx &&
          fn_GtTx(tx, &outc, &isol, &isofl, &tout, sizeof(dgot), dgot) == 1 &&
          outc == 1 && isol == 1 && tout == 5000 && dgot[0] == 'L' &&
          fn_StTx(tx, 3, 4, 9000, txdesc2) == 1 &&
          fn_CmTA(tx) == 1 &&
          fn_GtTx(tx, &outc, &isol, &isofl, &tout, sizeof(dgot), dgot) == 1 &&
          outc == 2 && isol == 3 && tout == 9000 && dgot[0] == 'U',
          "ktmw32 OpenTransaction/Get&SetTransactionInformation/CommitTransactionAsync round-trip");
  }

  // ---- core-smalls token classes (audit fix 5) ----
  // The launcher classes must report a standard NON-elevated user:
  // Elevation=0, ElevationType=Default, Users group present,
  // Administrators absent, no SeDebugPrivilege held.
  {
    void* tok = nullptr;
    bool ok = trt_OpenProcessToken((void*)0xFFFFFFFFFFFFFFFFull,
                                   0x0008 | 0x0020, &tok) != nullptr && tok;
    CHECK(ok, "token classes: OpenProcessToken QUERY|ADJUST");
    auto dword_class = [&](u32 cls, u32* value) {
      u32 need = 0;
      if (!ok || trt_GetTokenInformation(tok, cls, nullptr, 0, &need) != 0 ||
          need != 4)
        return false;
      u32 got = 0;
      *value = 0xdeadbeef;
      return trt_GetTokenInformation(tok, cls, value, 4, &got) == 1 &&
             got == 4;
    };
    u32 v = 0;
    CHECK(dword_class(20 /*TokenElevation*/, &v) && v == 0,
          "TokenElevation -> 0 (not elevated, truthfully)");
    CHECK(dword_class(18 /*TokenElevationType*/, &v) && v == 1,
          "TokenElevationType -> Default (no split admin token)");
    CHECK(dword_class(12 /*TokenSessionId*/, &v) && v == 1,
          "TokenSessionId -> 1 (interactive session)");
    CHECK(dword_class(8 /*TokenType*/, &v) && v == 1,
          "TokenType -> TokenPrimary");
    CHECK(dword_class(29 /*TokenIsAppContainer*/, &v) && v == 0 &&
              dword_class(21 /*TokenHasRestrictions*/, &v) && v == 0 &&
              dword_class(40 /*TokenIsRestricted*/, &v) && v == 0,
          "TokenIsAppContainer/HasRestrictions/IsRestricted -> 0");

    // TokenGroups: Users in, Administrators out, pointers into buffer.
    u8 gbuf[256];
    u32 glen = 0;
    ok = trt_GetTokenInformation(tok, 2 /*TokenGroups*/, nullptr, 0,
                                 &glen) == 0 &&
         glen > 8 && glen <= sizeof(gbuf);
    u32 ggot = 0;
    ok = ok && trt_GetTokenInformation(tok, 2, gbuf, glen, &ggot) == 1 &&
         ggot == glen;
    const u32 group_count = ok ? *(u32*)gbuf : 0;
    bool has_users = false, has_admins = false, ptrs_in_buf = ok;
    for (u32 i = 0; i < group_count; ++i) {
      const u8* entry = gbuf + 8 + i * 16;
      const u8* sid = *(const u8* const*)entry;
      if (sid < gbuf || sid >= gbuf + glen) ptrs_in_buf = false;
      u32 rid0 = 0, rid1 = 0;
      if (sid[1] >= 1) memcpy(&rid0, sid + 8, 4);
      if (sid[1] >= 2) memcpy(&rid1, sid + 12, 4);
      if (rid0 == 32 && rid1 == 545) has_users = true;
      if (rid0 == 32 && rid1 == 544) has_admins = true;
    }
    CHECK(ok && group_count == 6 && has_users && !has_admins && ptrs_in_buf,
          "TokenGroups -> 6 groups, Users yes, Administrators no");
    u32 short_len = 0;
    CHECK(trt_GetTokenInformation(tok, 2, gbuf, 8, &short_len) == 0 &&
              short_len == glen,
          "TokenGroups short buffer -> INSUFFICIENT_BUFFER + need");

    // TokenPrivileges reflects the held set and Adjust mutations.
    u8 pbuf[128];
    u32 plen = 0;
    auto priv_attrs = [&](u32 luid, u32* attrs) {
      u32 got = 0;
      if (trt_GetTokenInformation(tok, 3 /*TokenPrivileges*/, pbuf,
                                  sizeof(pbuf), &got) != 1)
        return false;
      const u32 n = *(u32*)pbuf;
      for (u32 i = 0; i < n; ++i) {
        const u8* e = pbuf + 4 + i * 12;
        if (*(const u32*)e == luid) {
          *attrs = *(const u32*)(e + 8);
          return true;
        }
      }
      return false;
    };
    u32 attrs = 0;
    CHECK(trt_GetTokenInformation(tok, 3, nullptr, 0, &plen) == 0 &&
              plen == 4 + 5 * 12 &&
              priv_attrs(23 /*SeChangeNotifyPrivilege*/, &attrs) &&
              attrs == 3 &&
              !priv_attrs(20 /*SeDebugPrivilege*/, &attrs),
          "TokenPrivileges -> 5 held, SeDebugPrivilege not held");
    // Enable SeShutdownPrivilege (19), then see it in the record.
    u8 adj[16] = {};
    *(u32*)adj = 1;
    *(u32*)(adj + 4) = 19;
    *(u32*)(adj + 12) = 2;  // SE_PRIVILEGE_ENABLED
    CHECK(trt_AdjustTokenPrivileges(tok, 0, adj, 0, nullptr, nullptr) == 1 &&
              priv_attrs(19, &attrs) && attrs == 2,
          "TokenPrivileges reflects AdjustTokenPrivileges enable");
    // Adjusting a privilege the token does not hold: TRUE + 1300.
    *(u32*)(adj + 4) = 20;  // SeDebugPrivilege
    CHECK(trt_AdjustTokenPrivileges(tok, 0, adj, 0, nullptr, nullptr) == 1 &&
              trt_GetLastError() == 1300,
          "Adjust SeDebugPrivilege -> TRUE + ERROR_NOT_ALL_ASSIGNED");

    // Owner / PrimaryGroup / DefaultDacl / empty group classes / LogonSid.
    u8 obuf[64];
    u32 olen = 0;
    ok = trt_GetTokenInformation(tok, 4 /*TokenOwner*/, obuf, sizeof(obuf),
                                 &olen) == 1;
    const u8* owner_sid = ok ? *(const u8* const*)obuf : nullptr;
    u32 owner_rid = 0;
    if (owner_sid) memcpy(&owner_rid, owner_sid + 16, 4);
    CHECK(ok && owner_sid && owner_rid == 1001,
          "TokenOwner -> the user SID (non-elevated owner)");
    ok = trt_GetTokenInformation(tok, 5 /*TokenPrimaryGroup*/, obuf,
                                 sizeof(obuf), &olen) == 1;
    const u8* pg_sid = ok ? *(const u8* const*)obuf : nullptr;
    u32 pg_rid = 0;
    if (pg_sid) memcpy(&pg_rid, pg_sid + 16, 4);
    CHECK(ok && pg_sid && pg_rid == 513,
          "TokenPrimaryGroup -> local None group (RID 513)");
    void* dacl = (void*)(uintptr_t)0xdead;
    CHECK(trt_GetTokenInformation(tok, 6 /*TokenDefaultDacl*/, &dacl, 8,
                                  &olen) == 1 &&
              dacl == nullptr,
          "TokenDefaultDacl -> NULL DACL");
    *(u32*)obuf = 0xdead;
    CHECK(trt_GetTokenInformation(tok, 11 /*TokenRestrictedSids*/, obuf, 8,
                                  &olen) == 1 &&
              *(u32*)obuf == 0 &&
              trt_GetTokenInformation(tok, 30 /*TokenCapabilities*/, obuf, 8,
                                      &olen) == 1 &&
              *(u32*)obuf == 0,
          "TokenRestrictedSids/TokenCapabilities -> zero groups");
    ok = trt_GetTokenInformation(tok, 28 /*TokenLogonSid*/, gbuf,
                                 sizeof(gbuf), &ggot) == 1 &&
         *(u32*)gbuf == 1;
    const u8* logon_sid = ok ? *(const u8* const*)(gbuf + 8) : nullptr;
    u32 logon_auth = 0;
    if (logon_sid) memcpy(&logon_auth, logon_sid + 16, 4);
    CHECK(ok && logon_sid && logon_auth == 42,
          "TokenLogonSid -> S-1-5-5-0-42 (matches Statistics AuthId)");

    // Membership agrees with the groups record.
    static const u8 sid_users[16] = {1, 2, 0, 0, 0, 0, 0, 5,
                                     32, 0, 0, 0, 33, 2, 0, 0};
    static const u8 sid_admins[16] = {1, 2, 0, 0, 0, 0, 0, 5,
                                      32, 0, 0, 0, 32, 2, 0, 0};
    static const u8 sid_everyone[12] = {1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
    int member = -1;
    CHECK(trt_CheckTokenMembership(tok, sid_users, &member) == 1 &&
              member == 1 &&
              trt_CheckTokenMembership(tok, sid_admins, &member) == 1 &&
              member == 0 &&
              trt_CheckTokenMembership(tok, sid_everyone, &member) == 1 &&
              member == 1,
          "CheckTokenMembership agrees with TokenGroups");
    CHECK(trt_GetTokenInformation(tok, 999, gbuf, sizeof(gbuf), &ggot) == 0,
          "unknown token class still fails named");
  }


  // ---- R14_ADVAPI_MARKER advapi32 depth ----
  {
    trt_bridge_register_sys_extras();
    auto resolve = [](const char* dll, const char* sym) -> void* {
      return trt_resolve_module(nullptr, dll, sym, 0);
    };
    // Registry types: MULTI_SZ A<->W, EXPAND_SZ RegGetValue expansion
    void* hk = nullptr;
    CHECK(trt_RegCreateKeyExA(0x80000001ull, "Software\\R14Advapi", 0, nullptr,
                              0, 0, nullptr, &hk, nullptr) == 0 && hk,
          "R14 create key");
    const u64 hku = (u64)(uintptr_t)hk;
    const char multi_a[] = "one\0two\0\0";
    CHECK(trt_RegSetValueExA(hku, "Multi", 0, 7, (const u8*)multi_a,
                             sizeof(multi_a)) == 0,
          "R14 RegSetValueExA MULTI_SZ");
    char mbuf[32] = {}; u32 mcb = sizeof(mbuf), mty = 0;
    CHECK(trt_RegQueryValueExA(hku, "Multi", nullptr, &mty, (u8*)mbuf, &mcb) == 0 &&
              mty == 7 && mcb == sizeof(multi_a) &&
              memcmp(mbuf, multi_a, sizeof(multi_a)) == 0,
          "R14 RegQueryValueExA MULTI_SZ ANSI roundtrip (no UTF-16 leak)");
    typedef int (TRT_GUEST_ABI* pfn_QExW)(u64, const u16*, u32*, u32*, u8*, u32*);
    auto fn_QExW = (pfn_QExW)resolve("advapi32.dll", "RegQueryValueExW");
    static const u16 w_multi[] = {'M','u','l','t','i',0};
    u16 mw[16] = {}; u32 mwcb = sizeof(mw);
    CHECK(fn_QExW && fn_QExW(hku, w_multi, nullptr, &mty, (u8*)mw, &mwcb) == 0 &&
              mw[0] == 'o' && mw[4] == 't' && mw[7] == 0 && mw[8] == 0,
          "R14 MULTI_SZ stored UTF-16 for W readers");
    const char expand_a[] = "%SystemRoot%\\r14";
    CHECK(trt_RegSetValueExA(hku, "Exp", 0, 2, (const u8*)expand_a,
                             sizeof(expand_a)) == 0,
          "R14 RegSetValueExA EXPAND_SZ");
    typedef int (TRT_GUEST_ABI* pfn_GetValA)(u64, const char*, const char*, u32,
                                             u32*, u8*, u32*);
    auto fn_GetValA = (pfn_GetValA)resolve("advapi32.dll", "RegGetValueA");
    char ebuf[128] = {}; u32 ecb = sizeof(ebuf), ety = 0;
    CHECK(fn_GetValA &&
              fn_GetValA(hku, nullptr, "Exp", 0x4 /*RRF_RT_REG_EXPAND_SZ*/,
                         &ety, (u8*)ebuf, &ecb) == 0 &&
              ety == 1 && strcmp(ebuf, "C:\\Windows\\r14") == 0,
          "R14 RegGetValue expands %SystemRoot% and reports REG_SZ");
    memset(ebuf, 0, sizeof(ebuf)); ecb = sizeof(ebuf);
    CHECK(fn_GetValA &&
              fn_GetValA(hku, nullptr, "Exp",
                         0x4 | 0x10000000u /*RRF_NOEXPAND*/, &ety,
                         (u8*)ebuf, &ecb) == 0 &&
              ety == 2 && strcmp(ebuf, expand_a) == 0,
          "R14 RegGetValue RRF_NOEXPAND returns raw EXPAND_SZ");
    // Enum required-size reporting
    typedef int (TRT_GUEST_ABI* pfn_EnumValA)(u64, u32, char*, u32*, u32*,
                                              u32*, u8*, u32*);
    auto fn_EnumValA = (pfn_EnumValA)resolve("advapi32.dll", "RegEnumValueA");
    char tiny[2] = {}; u32 tiny_chars = sizeof(tiny);
    CHECK(fn_EnumValA &&
              fn_EnumValA(hku, 0, tiny, &tiny_chars, nullptr, nullptr, nullptr,
                          nullptr) == 234 &&
              tiny_chars > sizeof(tiny),
          "R14 RegEnumValueA MORE_DATA reports required name size");
    // Notify: async event signals on matching mutation, one-shot
    typedef void* (TRT_GUEST_ABI* pfn_CreateEventW)(void*, int, int, const u16*);
    typedef int (TRT_GUEST_ABI* pfn_Wait)(void*, u32);
    typedef int (TRT_GUEST_ABI* pfn_Notify)(u64, int, u32, void*, int);
    auto fn_CreateEvent = (pfn_CreateEventW)resolve("kernel32.dll", "CreateEventW");
    auto fn_Wait = (pfn_Wait)resolve("kernel32.dll", "WaitForSingleObject");
    auto fn_Notify = (pfn_Notify)resolve("advapi32.dll", "RegNotifyChangeKeyValue");
    void* ev = fn_CreateEvent ? fn_CreateEvent(nullptr, 1, 0, nullptr) : nullptr;
    CHECK(ev && fn_Wait && fn_Notify, "R14 notify fixtures resolve");
    if (ev && fn_Wait && fn_Notify) {
      CHECK(fn_Notify(hku, 0, 4, ev, 1) == 0 &&
                fn_Wait(ev, 0) == 258 /*WAIT_TIMEOUT: not yet*/,
            "R14 RegNotify async armed, not signalled");
      u32 dwv = 7;
      trt_RegSetValueExA(hku, "Ping", 0, 4, (const u8*)&dwv, 4);
      CHECK(fn_Wait(ev, 1000) == 0, "R14 RegNotify signals on value set");
    }
    // Identity: LookupAccountSid/Name + GetUserNameEx consistency
    typedef int (TRT_GUEST_ABI* pfn_LookSidA)(const char*, const void*, char*,
                                              u32*, char*, u32*, u32*);
    typedef int (TRT_GUEST_ABI* pfn_LookNameA)(const char*, const char*, void*,
                                               u32*, char*, u32*, u32*);
    auto fn_LookSidA = (pfn_LookSidA)resolve("advapi32.dll", "LookupAccountSidA");
    auto fn_LookNameA = (pfn_LookNameA)resolve("advapi32.dll", "LookupAccountNameA");
    static const u8 sid_player[20] = {1, 3, 0, 0, 0, 0, 0, 5, 88, 0, 0, 0,
                                      1, 0, 0, 0, 233, 3, 0, 0};
    static const u8 sid_system[12] = {1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0};
    static const u8 sid_unknown[12] = {1, 1, 0, 0, 0, 0, 0, 5, 99, 0, 0, 0};
    char nm[64] = {}, dom[64] = {}; u32 cnm = sizeof(nm), cdom = sizeof(dom), use = 0;
    CHECK(fn_LookSidA &&
              fn_LookSidA(nullptr, sid_player, nm, &cnm, dom, &cdom, &use) == 1 &&
              strcmp(nm, "tiramisu") == 0 && strcmp(dom, "XBOX") == 0 && use == 1,
          "R14 LookupAccountSidA player SID -> tiramisu/XBOX (token-consistent)");
    cnm = sizeof(nm); cdom = sizeof(dom);
    CHECK(fn_LookSidA &&
              fn_LookSidA(nullptr, sid_system, nm, &cnm, dom, &cdom, &use) == 1 &&
              strcmp(nm, "SYSTEM") == 0 && use == 5,
          "R14 LookupAccountSidA SYSTEM is SYSTEM, not the player");
    cnm = sizeof(nm); cdom = sizeof(dom);
    CHECK(fn_LookSidA &&
              fn_LookSidA(nullptr, sid_unknown, nm, &cnm, dom, &cdom, &use) == 0 &&
              trt_GetLastError() == 1332,
          "R14 LookupAccountSidA unknown SID -> ERROR_NONE_MAPPED");
    u8 sid_out[68] = {}; u32 cb_sid = sizeof(sid_out);
    cdom = sizeof(dom);
    CHECK(fn_LookNameA &&
              fn_LookNameA(nullptr, "XBOX\\tiramisu", sid_out, &cb_sid, dom,
                           &cdom, &use) == 1 &&
              cb_sid == sizeof(sid_player) &&
              memcmp(sid_out, sid_player, sizeof(sid_player)) == 0,
          "R14 LookupAccountNameA XBOX\\tiramisu -> token SID");
    cb_sid = sizeof(sid_out); cdom = sizeof(dom);
    CHECK(fn_LookNameA &&
              fn_LookNameA(nullptr, "Administrator", sid_out, &cb_sid, dom,
                           &cdom, &use) == 0 &&
              trt_GetLastError() == 1332,
          "R14 LookupAccountNameA no fake Administrator account");
    typedef int (TRT_GUEST_ABI* pfn_UserExA)(int, char*, u32*);
    auto fn_UserExA = (pfn_UserExA)resolve("secur32.dll", "GetUserNameExA");
    char ubuf[64] = {}; u32 ulen = sizeof(ubuf);
    CHECK(fn_UserExA && fn_UserExA(2, ubuf, &ulen) == 1 &&
              strcmp(ubuf, "XBOX\\tiramisu") == 0,
          "R14 GetUserNameEx SamCompatible = XBOX\\tiramisu");
    ulen = sizeof(ubuf);
    CHECK(fn_UserExA && fn_UserExA(8, ubuf, &ulen) == 0 &&
              trt_GetLastError() == 1332,
          "R14 GetUserNameEx UserPrincipal -> NONE_MAPPED (no UPN invented)");
    // SCM: truthful empty database, never a running service
    typedef void* (TRT_GUEST_ABI* pfn_OpenSCMA)(const char*, const char*, u32);
    typedef void* (TRT_GUEST_ABI* pfn_OpenSvcA)(void*, const char*, u32);
    typedef int (TRT_GUEST_ABI* pfn_EnumSvcA)(void*, u32, u32, void*, u32, u32*,
                                              u32*, u32*);
    typedef int (TRT_GUEST_ABI* pfn_CloseSvc)(void*);
    typedef int (TRT_GUEST_ABI* pfn_QSvcStatus)(void*, void*);
    auto fn_OpenSCM = (pfn_OpenSCMA)resolve("advapi32.dll", "OpenSCManagerA");
    auto fn_OpenSvc = (pfn_OpenSvcA)resolve("advapi32.dll", "OpenServiceA");
    auto fn_EnumSvc = (pfn_EnumSvcA)resolve("advapi32.dll", "EnumServicesStatusA");
    auto fn_CloseSvc = (pfn_CloseSvc)resolve("advapi32.dll", "CloseServiceHandle");
    auto fn_QStatus = (pfn_QSvcStatus)resolve("advapi32.dll", "QueryServiceStatus");
    void* scm = fn_OpenSCM ? fn_OpenSCM(nullptr, nullptr, 0x1 | 0x4) : nullptr;
    CHECK(scm != nullptr, "R14 OpenSCManager connect/enumerate succeeds");
    u32 need = 99, returned = 99, resume = 99;
    CHECK(scm && fn_EnumSvc &&
              fn_EnumSvc(scm, 0x30, 3, nullptr, 0, &need, &returned, &resume) == 1 &&
              need == 0 && returned == 0,
          "R14 EnumServicesStatus truthful empty (0 services)");
    CHECK(scm && fn_OpenSvc && fn_OpenSvc(scm, "Spooler", 0x4) == nullptr &&
              trt_GetLastError() == 1060,
          "R14 OpenService -> ERROR_SERVICE_DOES_NOT_EXIST");
    u8 status[28] = {};
    CHECK(fn_QStatus && fn_QStatus((void*)(uintptr_t)0x1234, status) == 0 &&
              trt_GetLastError() == 6,
          "R14 QueryServiceStatus bogus handle -> INVALID_HANDLE, no fake running");
    CHECK(fn_OpenSCM && fn_OpenSCM(nullptr, nullptr, 0x2) == nullptr &&
              trt_GetLastError() == 5,
          "R14 OpenSCManager CREATE_SERVICE -> ACCESS_DENIED (non-elevated)");
    CHECK(scm && fn_CloseSvc && fn_CloseSvc(scm) == 1 &&
              fn_CloseSvc(scm) == 0 && trt_GetLastError() == 6,
          "R14 CloseServiceHandle validates (double-close fails)");
    // LSA: validated handle + real domain info + named remainder
    typedef int (TRT_GUEST_ABI* pfn_LsaOpen)(void*, void*, u32, void**);
    typedef int (TRT_GUEST_ABI* pfn_LsaQuery)(void*, u32, void**);
    typedef int (TRT_GUEST_ABI* pfn_LsaClose)(void*);
    auto fn_LsaOpen = (pfn_LsaOpen)resolve("advapi32.dll", "LsaOpenPolicy");
    auto fn_LsaQuery = (pfn_LsaQuery)resolve("advapi32.dll", "LsaQueryInformationPolicy");
    auto fn_LsaClose = (pfn_LsaClose)resolve("advapi32.dll", "LsaClose");
    void* lsa = nullptr;
    CHECK(fn_LsaOpen && fn_LsaOpen(nullptr, nullptr, 0x800, &lsa) == 0 && lsa,
          "R14 LsaOpenPolicy local handle");
    void* dominfo = nullptr;
    CHECK(lsa && fn_LsaQuery && fn_LsaQuery(lsa, 5, &dominfo) == 0 && dominfo,
          "R14 LsaQueryInformationPolicy account domain");
    if (dominfo) {
      const u16* dname = *(const u16* const*)((const u8*)dominfo + 8);
      const u8* dsid = *(const u8* const*)((const u8*)dominfo + 16);
      CHECK(dname && dname[0] == 'X' && dname[3] == 'X' && dsid &&
                dsid[8] == 88 && dsid[12] == 1,
            "R14 LSA domain = XBOX / S-1-5-88-1 (token-consistent)");
      free(dominfo);
    }
    void* junk = (void*)(uintptr_t)0x1;
    CHECK(fn_LsaQuery && fn_LsaQuery(lsa, 1, &junk) == (int)0xC0000022 &&
              junk == nullptr,
          "R14 LsaQueryInformationPolicy audit class named ACCESS_DENIED");
    CHECK(lsa && fn_LsaClose && fn_LsaClose(lsa) == 0 &&
              fn_LsaClose(lsa) == (int)0xC0000008,
          "R14 LsaClose validates handle");
    // CryptoAPI legacy provider validation
    typedef int (TRT_GUEST_ABI* pfn_CryptAcqA)(void**, const char*, const char*,
                                               u32, u32);
    typedef int (TRT_GUEST_ABI* pfn_CryptEnumA)(u32, u32*, u32, u32*, char*, u32*);
    auto fn_CryptAcq = (pfn_CryptAcqA)resolve("advapi32.dll", "CryptAcquireContextA");
    auto fn_CryptEnum = (pfn_CryptEnumA)resolve("advapi32.dll", "CryptEnumProvidersA");
    void* prov = nullptr;
    CHECK(fn_CryptAcq &&
              fn_CryptAcq(&prov, nullptr, nullptr, 1, 0xF0000000u) == 1 && prov,
          "R14 CryptAcquireContext VERIFYCONTEXT RSA_FULL");
    void* prov2 = (void*)(uintptr_t)0x1;
    CHECK(fn_CryptAcq &&
              fn_CryptAcq(&prov2, "MyContainer", nullptr, 1, 0) == 0 &&
              prov2 == nullptr && trt_GetLastError() == 0x80090016u,
          "R14 CryptAcquireContext named container -> NTE_BAD_KEYSET");
    CHECK(fn_CryptAcq &&
              fn_CryptAcq(&prov2, nullptr, nullptr, 99, 0xF0000000u) == 0 &&
              trt_GetLastError() == 0x80090017u,
          "R14 CryptAcquireContext unknown prov type -> NTE_PROV_TYPE_NOT_DEF");
    u32 ptype = 0; char pname[128] = {}; u32 plen = sizeof(pname);
    CHECK(fn_CryptEnum && fn_CryptEnum(0, nullptr, 0, &ptype, pname, &plen) == 1 &&
              ptype == 1 && pname[0] == 'M',
          "R14 CryptEnumProvidersA lists the served provider");
    plen = sizeof(pname);
    CHECK(fn_CryptEnum && fn_CryptEnum(9, nullptr, 0, &ptype, pname, &plen) == 0 &&
              trt_GetLastError() == 259,
          "R14 CryptEnumProvidersA end -> ERROR_NO_MORE_ITEMS");
    // Event log read-back over the local ring
    void* esrc = trt_RegisterEventSourceA(nullptr, "R14Test");
    const char* msg = "r14 event";
    CHECK(esrc && trt_ReportEventA(esrc, 4, 0, 4242, nullptr, 1, 0, &msg,
                                   nullptr) == 1,
          "R14 ReportEvent local log");
    typedef void* (TRT_GUEST_ABI* pfn_OpenEvA)(const char*, const char*);
    typedef int (TRT_GUEST_ABI* pfn_EvCount)(void*, u32*);
    typedef int (TRT_GUEST_ABI* pfn_ReadEvA)(void*, u32, u32, void*, u32, u32*,
                                             u32*);
    auto fn_OpenEv = (pfn_OpenEvA)resolve("advapi32.dll", "OpenEventLogA");
    auto fn_EvCount = (pfn_EvCount)resolve("advapi32.dll", "GetNumberOfEventLogRecords");
    auto fn_ReadEv = (pfn_ReadEvA)resolve("advapi32.dll", "ReadEventLogA");
    void* elog = fn_OpenEv ? fn_OpenEv(nullptr, "Application") : nullptr;
    u32 evcount = 0;
    CHECK(elog && fn_EvCount && fn_EvCount(elog, &evcount) == 1 && evcount >= 1,
          "R14 GetNumberOfEventLogRecords counts reported events");
    u8 rec[1024] = {}; u32 bread = 0, bmin = 0;
    const int rd = (elog && fn_ReadEv)
                       ? fn_ReadEv(elog, 0x1 | 0x8, 0, rec, sizeof(rec), &bread,
                                   &bmin)
                       : 0;
    u32 rec_id = 0;
    if (rd) memcpy(&rec_id, rec + 20, 4);
    CHECK(rd == 1 && bread >= 56 && bmin == bread,
          "R14 ReadEventLogA returns a real EVENTLOGRECORD");
    if (esrc) trt_DeregisterEventSource(esrc);
    typedef int (TRT_GUEST_ABI* pfn_CloseEv)(void*);
    auto fn_CloseEv = (pfn_CloseEv)resolve("advapi32.dll", "CloseEventLog");
    if (elog && fn_CloseEv) fn_CloseEv(elog);
    trt_RegCloseKey(hku);
  }

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
