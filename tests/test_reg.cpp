// tiramisu/tests/test_reg.cpp
// The registry bridge, proven offline.
//
// A guest (compiled like a PC game) opens/creates HKCU and HKLM keys,
// writes a string, reads it back, asks for a value that is not there (must
// fail VISIBLY) and enumerates subkeys. The test then checks the hive on
// disk: the value must have been persisted, and a second run must see it.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_reg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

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
      ok = ok && uname && ((const u16*)uname)[0] == 'P';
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

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
