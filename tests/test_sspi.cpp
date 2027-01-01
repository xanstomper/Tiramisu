// tiramisu/tests/test_sspi.cpp
// SSPI (secur32): real NTLMv2 client+server for NTLM/Negotiate (SPNEGO)
// plus Schannel TLS 1.2/1.3 client contexts backed by the Mbed TLS provider.
// Checks the parts that must not be faked: enumeration lists implemented
// packages (no Kerberos), NTLM loopback + known-answer NTOWFv2, sign/seal
// round-trips and tamper rejection, and a Schannel client handshake /
// EncryptMessage / DecryptMessage loopback against a provider server with
// the same bundled-roots crypt32 ROOT store mechanism.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_sys_extras.h"
#include "../src/trt/tls_provider.h"

extern "C" int trt_bridge_register_crypt32(void);

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0, checks = 0;
#define CHECK(cond, what)                                                  \
  do {                                                                     \
    ++checks;                                                              \
    if (cond) printf("PASS %s\n", what);                                   \
    else { printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);          \
           ++failures; }                                                   \
  } while (0)

template <typename Fn> static Fn resolve_fn(const char* sym) {
  return reinterpret_cast<Fn>(trt_resolve_module(nullptr, "secur32.dll", sym, 0));
}

struct SecHandle { void* lo = nullptr; void* hi = nullptr; };
struct SecBuffer { u32 cb = 0, type = 0; void* pv = nullptr; };
struct SecBufferDesc { u32 version = 0, count = 0; SecBuffer* bufs = nullptr; };
struct AuthIdentityW {
  const u16* user; u32 user_len; u32 pad0;
  const u16* domain; u32 domain_len; u32 pad1;
  const u16* password; u32 password_len; u32 flags;
};
// Offsets must match the bridge's 64-bit layout reading.
static_assert(sizeof(AuthIdentityW) == 48, "auth identity layout");

using AcquireFn = i32(TRT_GUEST_ABI*)(void*, const u16*, u32, void*, void*,
                                       void*, void*, SecHandle*, void*);
using IscFn = i32(TRT_GUEST_ABI*)(SecHandle*, SecHandle*, const u16*, u32, u32,
                                  u32, SecBufferDesc*, u32, SecHandle*,
                                  SecBufferDesc*, u32*, void*);
using AscFn = i32(TRT_GUEST_ABI*)(SecHandle*, SecHandle*, SecBufferDesc*, u32,
                                  u32, SecHandle*, SecBufferDesc*, u32*, void*);
using EnumFn = i32(TRT_GUEST_ABI*)(u32*, void**);
using FreeBufFn = i32(TRT_GUEST_ABI*)(void*);
using FreeHandleFn = i32(TRT_GUEST_ABI*)(SecHandle*);
using QueryPkgFn = i32(TRT_GUEST_ABI*)(const u16*, void**);
using QueryCtxFn = i32(TRT_GUEST_ABI*)(SecHandle*, u32, void*);
using MsgFn = i32(TRT_GUEST_ABI*)(SecHandle*, u32, SecBufferDesc*, u64);
using VerifyFn = i32(TRT_GUEST_ABI*)(SecHandle*, SecBufferDesc*, u64, u32*);
using CertOpenStoreFn = void*(TRT_GUEST_ABI*)(const void*, u32, void*, u32,
                                              const void*);
using CertAddEncFn = int(TRT_GUEST_ABI*)(void*, u32, const u8*, u32, u32,
                                         void**);
using CertCloseStoreFn = int(TRT_GUEST_ABI*)(void*, u32);
using CertFreeCtxFn = void(TRT_GUEST_ABI*)(void*);

template <typename Fn> static Fn resolve_crypt32(const char* sym) {
  return reinterpret_cast<Fn>(
      trt_resolve_module(nullptr, "crypt32.dll", sym, 0));
}

static bool load_bytes(const char* path, std::vector<u8>* out) {
  FILE* f = fopen(path, "rb");
  if (!f) return false;
  out->clear();
  u8 buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    out->insert(out->end(), buf, buf + n);
  fclose(f);
  return !out->empty();
}
static std::string bytes_to_string(const std::vector<u8>& v) {
  return std::string(v.begin(), v.end());
}

// ---- provider peer server for the Schannel SSPI loopback ----------------
struct TlsWire {
  std::vector<u8> data;
  size_t pos = 0;
  void push(const u8* p, size_t n) { data.insert(data.end(), p, p + n); }
  std::vector<u8> take_all() {
    std::vector<u8> o(data.begin() + (long)pos, data.end());
    data.clear();
    pos = 0;
    return o;
  }
  int read(u8* out, size_t cap) {
    size_t avail = data.size() - pos;
    if (!avail) return TRT_TLS_IO_WANT_READ;
    size_t n = avail < cap ? avail : cap;
    memcpy(out, data.data() + pos, n);
    pos += n;
    if (pos == data.size()) { data.clear(); pos = 0; }
    return (int)n;
  }
};
struct TlsServerPeer {
  TlsWire* rx = nullptr;
  TlsWire* tx = nullptr;
};
static int tls_server_send(void* ctx, const unsigned char* buf, size_t len) {
  TlsServerPeer* p = (TlsServerPeer*)ctx;
  p->tx->push(buf, len);
  return (int)len;
}
static int tls_server_recv(void* ctx, unsigned char* buf, size_t len) {
  TlsServerPeer* p = (TlsServerPeer*)ctx;
  return p->rx->read(buf, len);
}

static std::vector<u16> u16s(const char* s) {
  std::vector<u16> o; for (; *s; ++s) o.push_back((u16)(u8)*s);
  o.push_back(0); return o;
}
static std::string pkg_name(void* info) {
  const u16* n = nullptr; memcpy(&n, (u8*)info + 16, sizeof(n));
  std::string o; if (n) for (int i = 0; i < 64 && n[i]; ++i) o += (char)n[i];
  return o;
}

// Independent MD5/HMAC for the known-answer check (not shared with bridge).
static u32 rol32(u32 v, int n) { return (v << n) | (v >> (32 - n)); }
static void test_md5(const u8* data, size_t len, u8 out[16]) {
  static const u32 K[64] = {
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
    0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
    0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
    0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
    0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
  static const int S[64] = {7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,4,11,16,23,4,11,16,23,
    4,11,16,23,4,11,16,23,6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
  std::vector<u8> m(data, data + len);
  u64 bits = (u64)len * 8;
  m.push_back(0x80);
  while (m.size() % 64 != 56) m.push_back(0);
  for (int i = 0; i < 8; ++i) m.push_back((u8)(bits >> (8 * i)));
  u32 a0=0x67452301,b0=0xefcdab89,c0=0x98badcfe,d0=0x10325476;
  for (size_t off = 0; off < m.size(); off += 64) {
    u32 x[16];
    for (int i = 0; i < 16; ++i)
      x[i] = (u32)m[off+4*i] | ((u32)m[off+4*i+1]<<8) |
             ((u32)m[off+4*i+2]<<16) | ((u32)m[off+4*i+3]<<24);
    u32 a=a0,b=b0,c=c0,d=d0;
    for (int i = 0; i < 64; ++i) {
      u32 f; int g;
      if (i<16){f=(b&c)|(~b&d);g=i;} else if (i<32){f=(d&b)|(~d&c);g=(5*i+1)%16;}
      else if (i<48){f=b^c^d;g=(3*i+5)%16;} else {f=c^(b|~d);g=(7*i)%16;}
      u32 t=d; d=c; c=b; b=b+rol32(a+f+K[i]+x[g],S[i]); a=t;
    }
    a0+=a;b0+=b;c0+=c;d0+=d;
  }
  u32 s[4]={a0,b0,c0,d0};
  for (int i=0;i<4;++i) for (int j=0;j<4;++j) out[4*i+j]=(u8)(s[i]>>(8*j));
}
static void test_hmac(const u8* key, const u8* d1, size_t n1,
                      const u8* d2, size_t n2, u8 out[16]) {
  std::vector<u8> buf;
  for (int i=0;i<64;++i) buf.push_back((u8)((i<16?key[i]:0)^0x36));
  buf.insert(buf.end(),d1,d1+n1); buf.insert(buf.end(),d2,d2+n2);
  u8 inner[16]; test_md5(buf.data(),buf.size(),inner);
  buf.clear();
  for (int i=0;i<64;++i) buf.push_back((u8)((i<16?key[i]:0)^0x5c));
  buf.insert(buf.end(),inner,inner+16);
  test_md5(buf.data(),buf.size(),out);
}

struct TokenBuf {
  std::vector<u8> storage = std::vector<u8>(4096);
  SecBuffer buf{4096, 2, nullptr};
  SecBufferDesc desc{0, 1, &buf};
  TokenBuf() { buf.pv = storage.data(); }
  void reset() { buf.cb = 4096; buf.pv = storage.data(); }
  std::vector<u8> token() const {
    return std::vector<u8>(storage.begin(), storage.begin() + buf.cb);
  }
  void set(const std::vector<u8>& t) {
    memcpy(storage.data(), t.data(), t.size()); buf.cb = (u32)t.size();
  }
};

int main() {
  trt_bridge_register_sys_extras();
  trt_bridge_register_crypt32();
  auto enumerate = resolve_fn<EnumFn>("EnumerateSecurityPackagesW");
  auto free_buf = resolve_fn<FreeBufFn>("FreeContextBuffer");
  auto acquire = resolve_fn<AcquireFn>("AcquireCredentialsHandleW");
  auto isc = resolve_fn<IscFn>("InitializeSecurityContextW");
  auto asc = resolve_fn<AscFn>("AcceptSecurityContext");
  auto free_cred = resolve_fn<FreeHandleFn>("FreeCredentialsHandle");
  auto delete_ctx = resolve_fn<FreeHandleFn>("DeleteSecurityContext");
  auto query_pkg = resolve_fn<QueryPkgFn>("QuerySecurityPackageInfoW");
  auto query_ctx = resolve_fn<QueryCtxFn>("QueryContextAttributesW");
  auto make_sig = resolve_fn<MsgFn>("MakeSignature");
  auto verify_sig = resolve_fn<VerifyFn>("VerifySignature");
  auto encrypt = resolve_fn<MsgFn>("EncryptMessage");
  auto decrypt = resolve_fn<VerifyFn>("DecryptMessage");
  CHECK(enumerate && acquire && isc && asc && make_sig && encrypt,
        "secur32 exports resolve");

  // --- enumeration truthfulness: only NTLM + Negotiate, nothing else ---
  u32 count = 0; void* pkgs = nullptr;
  CHECK(enumerate(&count, &pkgs) == 0 && count == 3 && pkgs,
        "EnumerateSecurityPackages lists exactly 3 packages");
  std::string names;
  for (u32 i = 0; i < count; ++i) names += pkg_name((u8*)pkgs + i * 32) + ",";
  CHECK(names == "NTLM,Negotiate,Microsoft Unified Security Protocol Provider,",
        "enumerated packages are NTLM,Negotiate,Schannel (no Kerberos)");
  CHECK(free_buf(pkgs) == 0, "FreeContextBuffer frees enumeration");
  void* info = nullptr;
  auto kerb = u16s("Kerberos"), schannel = u16s("Schannel"), ntlm_name = u16s("NTLM");
  auto unisp = u16s("Microsoft Unified Security Protocol Provider");
  CHECK(query_pkg(kerb.data(), &info) == (i32)0x80090305u && !info,
        "QuerySecurityPackageInfo(Kerberos) -> SECPKG_NOT_FOUND");
  CHECK(query_pkg(schannel.data(), &info) == 0 && info &&
        pkg_name(info) == "Microsoft Unified Security Protocol Provider",
        "QuerySecurityPackageInfo(Schannel) resolves to Schannel package");
  free_buf(info);
  CHECK(query_pkg(unisp.data(), &info) == 0 && info &&
        pkg_name(info) == "Microsoft Unified Security Protocol Provider",
        "QuerySecurityPackageInfo(UNISP name) works");
  free_buf(info);
  CHECK(query_pkg(ntlm_name.data(), &info) == 0 && pkg_name(info) == "NTLM",
        "QuerySecurityPackageInfo(NTLM) works");
  free_buf(info);

  // Synthetic credentials matching the MS-NLMP 4.2 worked example:
  // User / Domain / Password, NTOWFv2 = 0c868a403bfd7a93a3001ef22ef02e3f.
  auto user = u16s("User"), domain = u16s("Domain"), password = u16s("Password");
  AuthIdentityW auth{user.data(), 4, 0, domain.data(), 6, 0,
                     password.data(), 8, 2};
  SecHandle client_cred{}, server_cred{};
  CHECK(acquire(nullptr, ntlm_name.data(), 2, nullptr, &auth, nullptr,
                nullptr, &client_cred, nullptr) == 0,
        "AcquireCredentialsHandle outbound NTLM");
  CHECK(acquire(nullptr, ntlm_name.data(), 1, nullptr, &auth, nullptr,
                nullptr, &server_cred, nullptr) == 0,
        "AcquireCredentialsHandle inbound NTLM");
  SecHandle bad_cred{};
  CHECK(acquire(nullptr, kerb.data(), 2, nullptr, &auth, nullptr, nullptr,
                &bad_cred, nullptr) == (i32)0x80090305u,
        "AcquireCredentialsHandle(Kerberos) -> SECPKG_NOT_FOUND (no KDC)");
  CHECK(acquire(nullptr, schannel.data(), 1, nullptr, nullptr, nullptr,
                nullptr, &bad_cred, nullptr) == (i32)0x80090302u,
        "AcquireCredentialsHandle(Schannel inbound) -> UNSUPPORTED (client-only)");
  CHECK(acquire(nullptr, ntlm_name.data(), 2, nullptr, nullptr, nullptr,
                nullptr, &bad_cred, nullptr) == (i32)0x8009030Eu,
        "outbound NTLM without credentials -> NO_CREDENTIALS (no invented pw)");

  // --- NTLM loopback handshake ---
  SecHandle client_ctx{}, server_ctx{};
  TokenBuf out1, in2, out2, in3, out3, final_tok;
  u32 attr = 0;
  const u32 req = 0x10 /*CONFIDENTIALITY*/ | 0x10000 /*INTEGRITY*/;
  i32 st = isc(&client_cred, nullptr, nullptr, req, 0, 0x10, nullptr, 0,
               &client_ctx, &out1.desc, &attr, nullptr);
  CHECK(st == 0x00090312 && out1.buf.cb > 32, "ISC #1 -> CONTINUE + Type1");
  std::vector<u8> type1 = out1.token();
  CHECK(!memcmp(type1.data(), "NTLMSSP", 8) &&
        *(u32*)(type1.data() + 8) == 1, "Type1 signature/type");
  in2.set(type1);
  st = asc(&server_cred, nullptr, &in2.desc, req, 0x10, &server_ctx,
           &out2.desc, &attr, nullptr);
  CHECK(st == 0x00090312 && out2.buf.cb > 48, "ASC #1 -> CONTINUE + Type2");
  std::vector<u8> type2 = out2.token();
  CHECK(!memcmp(type2.data(), "NTLMSSP", 8) &&
        *(u32*)(type2.data() + 8) == 2, "Type2 signature/type");
  in3.set(type2);
  st = isc(&client_cred, &client_ctx, nullptr, req, 0, 0x10, &in3.desc, 0,
           &client_ctx, &out3.desc, &attr, nullptr);
  CHECK(st == 0 && out3.buf.cb > 88, "ISC #2 -> OK + Type3");
  std::vector<u8> type3 = out3.token();

  // Known-answer: NTProofStr = HMAC-MD5(NTOWFv2, ServerChallenge || blob)
  // with the MS-NLMP published NTOWFv2 for User/Domain/Password.
  {
    static const u8 ntowfv2[16] = {0x0c,0x86,0x8a,0x40,0x3b,0xfd,0x7a,0x93,
                                   0xa3,0x00,0x1e,0xf2,0x2e,0xf0,0x2e,0x3f};
    u16 nt_len = *(u16*)(type3.data() + 20);
    u32 nt_off = *(u32*)(type3.data() + 24);
    u8 expected[16];
    test_hmac(ntowfv2, type2.data() + 24, 8,
              type3.data() + nt_off + 16, nt_len - 16, expected);
    CHECK(nt_len > 44 && !memcmp(expected, type3.data() + nt_off, 16),
          "Type3 NTProofStr matches MS-NLMP known-answer NTOWFv2");
  }

  final_tok.set(type3);
  TokenBuf server_out;
  st = asc(&server_cred, &server_ctx, &final_tok.desc, req, 0x10, &server_ctx,
           &server_out.desc, &attr, nullptr);
  CHECK(st == 0, "ASC #2 verifies Type3 -> OK (handshake established)");

  // --- QueryContextAttributes truthfulness ---
  u32 sizes[4] = {};
  CHECK(query_ctx(&client_ctx, 0, sizes) == 0 && sizes[1] == 16 &&
        sizes[3] == 16 && sizes[0] >= 1024, "SECPKG_ATTR_SIZES sane");
  u32 stream_sizes[8] = {};
  CHECK(query_ctx(&client_ctx, 4, stream_sizes) == (i32)0x80090302u,
        "STREAM_SIZES on NTLM -> UNSUPPORTED (not fabricated TLS sizes)");
  struct { u32 len; u32 pad; u8* key; } sess{0, 0, nullptr};
  struct { u32 len; u32 pad; u8* key; } sess_s{0, 0, nullptr};
  CHECK(query_ctx(&client_ctx, 9, &sess) == 0 && sess.len == 16 && sess.key,
        "SESSION_KEY returns exported key (client)");
  CHECK(query_ctx(&server_ctx, 9, &sess_s) == 0 && sess_s.len == 16 &&
        !memcmp(sess.key, sess_s.key, 16),
        "client/server session keys agree");
  free_buf(sess.key); free_buf(sess_s.key);
  const u16* ctx_name = nullptr;
  CHECK(query_ctx(&server_ctx, 1, &ctx_name) == 0 && ctx_name &&
        ctx_name[0] == 'D', "SECPKG_ATTR_NAMES is authenticated identity");
  free_buf((void*)ctx_name);

  // --- sign/verify + seal/unseal, both directions ---
  auto sign_and_verify = [&](SecHandle* from, SecHandle* to,
                             const char* msg, const char* what) {
    std::vector<u8> data(msg, msg + strlen(msg));
    u8 sig[16] = {};
    SecBuffer bufs[2] = {{(u32)data.size(), 1, data.data()},
                         {16, 2, sig}};
    SecBufferDesc desc{0, 2, bufs};
    i32 s1 = make_sig(from, 0, &desc, 0);
    SecBuffer vbufs[2] = {{(u32)data.size(), 1, data.data()},
                          {16, 2, sig}};
    SecBufferDesc vdesc{0, 2, vbufs};
    u32 qop = 99;
    i32 s2 = verify_sig(to, &vdesc, 0, &qop);
    CHECK(s1 == 0 && s2 == 0, what);
    return std::vector<u8>(sig, sig + 16);
  };
  sign_and_verify(&client_ctx, &server_ctx, "hello server",
                  "MakeSignature/VerifySignature client->server");
  sign_and_verify(&server_ctx, &client_ctx, "hello client",
                  "MakeSignature/VerifySignature server->client");

  auto seal_and_open = [&](SecHandle* from, SecHandle* to, const char* msg,
                           const char* what) {
    std::vector<u8> data(msg, msg + strlen(msg));
    std::vector<u8> plain = data;
    u8 sig[16] = {};
    SecBuffer bufs[2] = {{(u32)data.size(), 1, data.data()},
                         {16, 2, sig}};
    SecBufferDesc desc{0, 2, bufs};
    i32 s1 = encrypt(from, 0, &desc, 0);
    bool sealed_differs = data != plain;
    SecBuffer dbufs[2] = {{(u32)data.size(), 1, data.data()},
                          {16, 2, sig}};
    SecBufferDesc ddesc{0, 2, dbufs};
    u32 qop = 0;
    i32 s2 = decrypt(to, &ddesc, 0, &qop);
    CHECK(s1 == 0 && sealed_differs && s2 == 0 && data == plain, what);
  };
  seal_and_open(&client_ctx, &server_ctx, "secret payload 123",
                "EncryptMessage/DecryptMessage client->server");
  seal_and_open(&server_ctx, &client_ctx, "reply payload 456",
                "EncryptMessage/DecryptMessage server->client");

  // --- tamper: signature ---
  {
    const char* msg = "tamper me";
    std::vector<u8> data(msg, msg + strlen(msg));
    u8 sig[16] = {};
    SecBuffer bufs[2] = {{(u32)data.size(), 1, data.data()}, {16, 2, sig}};
    SecBufferDesc desc{0, 2, bufs};
    CHECK(make_sig(&client_ctx, 0, &desc, 0) == 0, "sign for tamper test");
    data[0] ^= 1;
    SecBuffer vbufs[2] = {{(u32)data.size(), 1, data.data()}, {16, 2, sig}};
    SecBufferDesc vdesc{0, 2, vbufs};
    CHECK(verify_sig(&server_ctx, &vdesc, 0, nullptr) == (i32)0x8009030Fu,
          "tampered message -> SEC_E_MESSAGE_ALTERED");
  }

  CHECK(delete_ctx(&client_ctx) == 0 && delete_ctx(&server_ctx) == 0,
        "DeleteSecurityContext");
  CHECK(delete_ctx(&client_ctx) == (i32)0x80090301u,
        "double DeleteSecurityContext -> INVALID_HANDLE");

  // --- wrong password must fail authentication ---
  {
    auto wrong = u16s("WrongPassword");
    AuthIdentityW bad_auth{user.data(), 4, 0, domain.data(), 6, 0,
                           wrong.data(), 13, 2};
    SecHandle bc{}, bs{}, bctx_c{}, bctx_s{};
    acquire(nullptr, ntlm_name.data(), 2, nullptr, &bad_auth, nullptr,
            nullptr, &bc, nullptr);
    acquire(nullptr, ntlm_name.data(), 1, nullptr, &auth, nullptr, nullptr,
            &bs, nullptr);
    TokenBuf t1, t2, t3, tout;
    isc(&bc, nullptr, nullptr, req, 0, 0x10, nullptr, 0, &bctx_c, &t1.desc,
        &attr, nullptr);
    t2.set(t1.token());
    asc(&bs, nullptr, &t2.desc, req, 0x10, &bctx_s, &tout.desc, &attr, nullptr);
    t3.set(tout.token());
    TokenBuf t3out;
    i32 s = isc(&bc, &bctx_c, nullptr, req, 0, 0x10, &t3.desc, 0, &bctx_c,
                &t3out.desc, &attr, nullptr);
    CHECK(s == 0, "wrong-password client still produces Type3");
    TokenBuf fin; fin.set(t3out.token());
    TokenBuf sout;
    s = asc(&bs, &bctx_s, &fin.desc, req, 0x10, &bctx_s, &sout.desc, &attr,
            nullptr);
    CHECK(s == (i32)0x8009030Cu,
          "wrong password -> SEC_E_LOGON_DENIED at server");
    delete_ctx(&bctx_c); delete_ctx(&bctx_s);
    free_cred(&bc); free_cred(&bs);
  }

  // --- tampered MIC must fail ---
  {
    SecHandle mc{}, ms{}, mctx_c{}, mctx_s{};
    acquire(nullptr, ntlm_name.data(), 2, nullptr, &auth, nullptr, nullptr,
            &mc, nullptr);
    acquire(nullptr, ntlm_name.data(), 1, nullptr, &auth, nullptr, nullptr,
            &ms, nullptr);
    TokenBuf t1, t2, t3, tout, t3out, fin, sout;
    isc(&mc, nullptr, nullptr, req, 0, 0x10, nullptr, 0, &mctx_c, &t1.desc,
        &attr, nullptr);
    t2.set(t1.token());
    asc(&ms, nullptr, &t2.desc, req, 0x10, &mctx_s, &tout.desc, &attr, nullptr);
    t3.set(tout.token());
    isc(&mc, &mctx_c, nullptr, req, 0, 0x10, &t3.desc, 0, &mctx_c,
        &t3out.desc, &attr, nullptr);
    std::vector<u8> bad = t3out.token();
    bad[72] ^= 0xff;  // MIC first byte
    fin.set(bad);
    i32 s = asc(&ms, &mctx_s, &fin.desc, req, 0x10, &mctx_s, &sout.desc,
                &attr, nullptr);
    CHECK(s == (i32)0x8009030Fu, "tampered MIC -> SEC_E_MESSAGE_ALTERED");
    delete_ctx(&mctx_c); delete_ctx(&mctx_s);
    free_cred(&mc); free_cred(&ms);
  }

  // --- Negotiate (SPNEGO) loopback ---
  {
    auto nego = u16s("Negotiate");
    SecHandle nc{}, ns{}, nctx_c{}, nctx_s{};
    CHECK(acquire(nullptr, nego.data(), 2, nullptr, &auth, nullptr, nullptr,
                  &nc, nullptr) == 0, "Acquire Negotiate outbound");
    CHECK(acquire(nullptr, nego.data(), 1, nullptr, &auth, nullptr, nullptr,
                  &ns, nullptr) == 0, "Acquire Negotiate inbound");
    TokenBuf t1, t2, t3, tout, t3out, fin, sout;
    i32 s = isc(&nc, nullptr, nullptr, req, 0, 0x10, nullptr, 0, &nctx_c,
                &t1.desc, &attr, nullptr);
    CHECK(s == 0x00090312 && t1.buf.cb > 40 && t1.storage[0] == 0x60,
          "Negotiate ISC #1 -> SPNEGO NegTokenInit (APPLICATION 0)");
    t2.set(t1.token());
    s = asc(&ns, nullptr, &t2.desc, req, 0x10, &nctx_s, &tout.desc, &attr,
            nullptr);
    CHECK(s == 0x00090312 && tout.storage[0] == 0xa1,
          "Negotiate ASC #1 -> NegTokenResp with Type2");
    t3.set(tout.token());
    s = isc(&nc, &nctx_c, nullptr, req, 0, 0x10, &t3.desc, 0, &nctx_c,
            &t3out.desc, &attr, nullptr);
    CHECK(s == 0 && t3out.storage[0] == 0xa1,
          "Negotiate ISC #2 -> OK + NegTokenResp Type3");
    fin.set(t3out.token());
    s = asc(&ns, &nctx_s, &fin.desc, req, 0x10, &nctx_s, &sout.desc, &attr,
            nullptr);
    CHECK(s == 0, "Negotiate ASC #2 -> OK (SPNEGO handshake established)");
    // Sign/seal over the Negotiate context too.
    const char* msg = "spnego sealed";
    std::vector<u8> data(msg, msg + strlen(msg)), plain = data;
    u8 sig[16] = {};
    SecBuffer bufs[2] = {{(u32)data.size(), 1, data.data()}, {16, 2, sig}};
    SecBufferDesc desc{0, 2, bufs};
    i32 s1 = encrypt(&nctx_c, 0, &desc, 0);
    SecBuffer dbufs[2] = {{(u32)data.size(), 1, data.data()}, {16, 2, sig}};
    SecBufferDesc ddesc{0, 2, dbufs};
    i32 s2 = decrypt(&nctx_s, &ddesc, 0, nullptr);
    CHECK(s1 == 0 && s2 == 0 && data == plain,
          "Encrypt/Decrypt over Negotiate context");
    // Tampered sealed message must fail integrity.
    {
      std::vector<u8> d2(msg, msg + strlen(msg));
      u8 sig2[16] = {};
      SecBuffer b2[2] = {{(u32)d2.size(), 1, d2.data()}, {16, 2, sig2}};
      SecBufferDesc desc2{0, 2, b2};
      encrypt(&nctx_c, 0, &desc2, 0);
      d2[3] ^= 0x40;
      SecBuffer db2[2] = {{(u32)d2.size(), 1, d2.data()}, {16, 2, sig2}};
      SecBufferDesc ddesc2{0, 2, db2};
      CHECK(decrypt(&nctx_s, &ddesc2, 0, nullptr) == (i32)0x8009030Fu,
            "tampered sealed message -> SEC_E_MESSAGE_ALTERED");
    }
    delete_ctx(&nctx_c); delete_ctx(&nctx_s);
    free_cred(&nc); free_cred(&ns);
  }

  // --- Schannel TLS 1.3 client loopback against provider server ---
  {
    std::vector<u8> leaf_v, key_v, root_der;
    bool fx = load_bytes("tests/fixtures/tls/leaf.pem", &leaf_v) &&
              load_bytes("tests/fixtures/tls/leaf.key", &key_v) &&
              load_bytes("tests/fixtures/tls/root.der", &root_der);
    CHECK(fx, "Schannel test cert fixtures load");
    if (fx) {
      std::string leaf_pem = bytes_to_string(leaf_v);
      std::string leaf_key = bytes_to_string(key_v);
      auto cert_open = resolve_crypt32<CertOpenStoreFn>("CertOpenStore");
      auto cert_add = resolve_crypt32<CertAddEncFn>(
          "CertAddEncodedCertificateToStore");
      auto cert_close = resolve_crypt32<CertCloseStoreFn>("CertCloseStore");
      auto cert_free =
          resolve_crypt32<CertFreeCtxFn>("CertFreeCertificateContext");
      CHECK(cert_open && cert_add && cert_close && cert_free,
            "crypt32 store exports resolve for Schannel root");
      void* root_store = cert_open ? cert_open("Memory", 1, nullptr, 0, nullptr)
                                   : nullptr;
      CHECK(root_store != nullptr, "Schannel test root memory store opens");
      CHECK(cert_add && root_store &&
            cert_add(root_store, 1, root_der.data(), (u32)root_der.size(),
                     4, nullptr) == 1,
            "test root added to memory store");

      struct SchannelCred {
        u32 version = 4;
        u32 cCreds = 0;
        void* paCred = nullptr;
        void* hRootStore = nullptr;
        u32 rest[8] = {};
      };
      SchannelCred sc;
      sc.hRootStore = root_store;
      SecHandle sch_cred{};
      CHECK(acquire(nullptr, schannel.data(), 2, nullptr, &sc, nullptr,
                    nullptr, &sch_cred, nullptr) == 0,
            "AcquireCredentialsHandle(Schannel outbound) with root store");
      CHECK(acquire(nullptr, schannel.data(), 2, nullptr, nullptr, nullptr,
                    nullptr, &bad_cred, nullptr) == 0,
            "AcquireCredentialsHandle(Schannel outbound) bundled defaults");
      if (bad_cred.lo) free_cred(&bad_cred);

      TlsWire c2s, s2c;
      TlsServerPeer peer;
      peer.rx = &c2s;
      peer.tx = &s2c;
      trt_tls_io sio{&peer, tls_server_recv, tls_server_send};
      trt_tls_session* srv = trt_tls_server_new(
          &sio, leaf_pem.c_str(), leaf_key.c_str(), nullptr);
      CHECK(srv != nullptr, "provider peer server constructs");

      auto host = u16s("localhost");
      const u32 req = 0x10 /*CONFIDENTIALITY*/ | 0x10000 /*INTEGRITY*/;
      SecHandle cctx{};
      TokenBuf out_tok;
      u32 attr = 0;
      bool client_done = false, server_done = false;
      if (srv) {
        i32 st = isc(&sch_cred, nullptr, host.data(), req, 0, 0, nullptr, 0,
                     &cctx, &out_tok.desc, &attr, nullptr);
        CHECK(st == 0x00090312 && out_tok.buf.cb > 0,
              "Schannel ISC #1 -> CONTINUE + ClientHello token");
        std::vector<u8> client_tok = out_tok.token();
        for (int round = 0; round < 12; ++round) {
          if (!client_tok.empty()) {
            c2s.push(client_tok.data(), client_tok.size());
            client_tok.clear();
          }
          int sr = trt_tls_handshake(srv);
          if (sr < 0) {
            CHECK(false, "provider server handshake step failed");
            break;
          }
          if (sr == TRT_TLS_OK) server_done = true;
          std::vector<u8> server_tok = s2c.take_all();
          if (client_done && server_done) break;
          if (!server_tok.empty()) {
            TokenBuf in_tok;
            in_tok.set(server_tok);
            out_tok.reset();
            st = isc(&sch_cred, &cctx, host.data(), req, 0, 0, &in_tok.desc,
                     0, &cctx, &out_tok.desc, &attr, nullptr);
            if (st == 0) client_done = true;
            else if (st == 0x00090312) { /* continue */ }
            else {
              char msg[128];
              snprintf(msg, sizeof(msg),
                       "Schannel ISC failed (0x%08x)", (unsigned)st);
              CHECK(false, msg);
              break;
            }
            client_tok = out_tok.token();
            continue;
          }
          if (client_tok.empty()) break;
        }
        CHECK(client_done && server_done, "Schannel TLS 1.3 handshake completes");
        CHECK(trt_tls_session_version(srv) == 0x0304u,
              "Schannel peer negotiated TLS 1.3");

        u32 stream_sizes[5] = {};
        CHECK(query_ctx(&cctx, 4, stream_sizes) == 0 &&
              stream_sizes[0] == 5 && stream_sizes[1] == 64 &&
              stream_sizes[2] == 16384 && stream_sizes[3] == 4,
              "Schannel SECPKG_ATTR_STREAM_SIZES sane");
        void* remote_cert = nullptr;
        CHECK(query_ctx(&cctx, 0x53, &remote_cert) == 0 && remote_cert,
              "Schannel REMOTE_CERT_CONTEXT returns a cert context");
        if (remote_cert && cert_free) cert_free(remote_cert);

        // EncryptMessage -> provider server decrypts.
        const char* plain = "schannel secret payload";
        size_t plen = strlen(plain);
        std::vector<u8> wbuf(5 + plen + 64, 0);
        SecBuffer ebufs[4] = {
          {5, 7, wbuf.data()},
          {(u32)plen, 1, wbuf.data() + 5},
          {64, 6, wbuf.data() + 5 + plen},
          {0, 0, nullptr}};
        SecBufferDesc edesc{0, 4, ebufs};
        memcpy(ebufs[1].pv, plain, plen);
        i32 er = encrypt(&cctx, 0, &edesc, 0);
        size_t rec_len = ebufs[0].cb + ebufs[1].cb + ebufs[2].cb;
        CHECK(er == 0 && rec_len > plen + 5,
              "Schannel EncryptMessage produces a TLS record");
        if (er == 0) {
          c2s.push(wbuf.data(), rec_len);
          char rbuf[128];
          size_t got = 0;
          int rr = trt_tls_read(srv, rbuf, sizeof(rbuf), &got);
          CHECK(rr == TRT_TLS_OK && got == plen &&
                memcmp(rbuf, plain, plen) == 0,
                "provider server decrypts Schannel EncryptMessage record");
        }

        // Provider server writes -> Schannel DecryptMessage.
        const char* reply = "reply from provider server";
        size_t rlen = strlen(reply);
        size_t written = 0;
        int wr = trt_tls_write(srv, reply, rlen, &written);
        CHECK(wr == TRT_TLS_OK && written == rlen,
              "provider server writes TLS record");
        std::vector<u8> drec = s2c.take_all();
        std::vector<u8> dbuf = drec;
        SecBuffer dbufs[4] = {
          {(u32)dbuf.size(), 1, dbuf.data()},
          {0, 0, nullptr}, {0, 0, nullptr}, {0, 0, nullptr}};
        SecBufferDesc ddesc{0, 4, dbufs};
        u32 qop = 0;
        i32 dr = decrypt(&cctx, &ddesc, 0, &qop);
        bool got_plain = false;
        for (u32 i = 0; i < 4; ++i)
          if (dbufs[i].type == 1 && dbufs[i].cb == rlen &&
              dbufs[i].pv && memcmp(dbufs[i].pv, reply, rlen) == 0)
            got_plain = true;
        CHECK(dr == 0 && got_plain,
              "Schannel DecryptMessage recovers provider server plaintext");

        // Tampered record must fail integrity.
        const char* tamper = "tamper this record";
        size_t tlen = strlen(tamper);
        written = 0;
        wr = trt_tls_write(srv, tamper, tlen, &written);
        std::vector<u8> trec = s2c.take_all();
        if (!trec.empty()) trec.back() ^= 0x01;
        std::vector<u8> tbuf = trec;
        SecBuffer tbufs[4] = {
          {(u32)tbuf.size(), 1, tbuf.data()},
          {0, 0, nullptr}, {0, 0, nullptr}, {0, 0, nullptr}};
        SecBufferDesc tdesc{0, 4, tbufs};
        dr = decrypt(&cctx, &tdesc, 0, nullptr);
        CHECK(wr == TRT_TLS_OK && dr == (i32)0x8009030Fu,
              "Schannel DecryptMessage rejects tampered record");

        CHECK(delete_ctx(&cctx) == 0, "DeleteSecurityContext(Schannel)");
        trt_tls_session_free(srv);
      }
      if (sch_cred.lo) CHECK(free_cred(&sch_cred) == 0,
                             "FreeCredentialsHandle(Schannel)");
      if (root_store && cert_close) cert_close(root_store, 0);
    }
  }

  CHECK(free_cred(&client_cred) == 0 && free_cred(&server_cred) == 0,
        "FreeCredentialsHandle");
  printf("%s: %d/%d checks passed\n", failures ? "FAIL" : "PASS",
         checks - failures, checks);
  return failures ? 1 : 0;
}
