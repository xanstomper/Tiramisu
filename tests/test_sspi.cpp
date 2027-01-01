// tiramisu/tests/test_sspi.cpp
// SSPI (secur32) used to answer SEC_E_UNSUPPORTED_FUNCTION for everything.
// It now implements real NTLMv2 client+server for the NTLM and Negotiate
// (SPNEGO) packages. This checks the parts that must not be faked:
// enumeration lists only implemented packages (no Kerberos/Schannel),
// a loopback handshake with synthetic credentials establishes, the
// Type3 NTProofStr matches the MS-NLMP known-answer NTOWFv2 vector,
// sign/seal round-trips both ways, and wrong-password / tampered-MIC /
// tampered-signature / tampered-sealed-message all fail.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_sys_extras.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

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

// ---- Schannel (TLS) loopback ----------------------------------------------
// The Linux bridge drives a real TLS client through OpenSSL (memory BIOs).
// The peer here is a raw OpenSSL server so the test never needs the bridge's
// inbound Schannel path (which is honestly unimplemented). The certificate is
// a throwaway self-signed P-256 fixture, not a secret.
static const char kTestCertPem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBmjCCAT+gAwIBAgIUCxxnrQ6gnHYR/Sy0CQF2S1/JalswCgYIKoZIzj0EAwIw\n"
    "FDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTI3MDEwMTA0NDgyMFoXDTM2MTIyOTA0\n"
    "NDgyMFowFDESMBAGA1UEAwwJbG9jYWxob3N0MFkwEwYHKoZIzj0CAQYIKoZIzj0D\n"
    "AQcDQgAEHlwEv0e/hgqjjbE5E13ouXyYsX5U6vY8mr27N9UokJ5K3oArrVWJo1pj\n"
    "5Y23W7s/LFi52NOzoFCalYpgA6Hg/KNvMG0wHQYDVR0OBBYEFKGqayUJE6OkoPCb\n"
    "8NjUCnnB2eHgMB8GA1UdIwQYMBaAFKGqayUJE6OkoPCb8NjUCnnB2eHgMA8GA1Ud\n"
    "EwEB/wQFMAMBAf8wGgYDVR0RBBMwEYIJbG9jYWxob3N0hwR/AAABMAoGCCqGSM49\n"
    "BAMCA0kAMEYCIQDbEkSufu2GkeGkgdqLTh9A3MwZYLugotzvhsJCO0niCAIhAO2X\n"
    "LJh61VBdr8Dgd5IGyiclIIvbFjCBL1JWeT2G+2t2\n"
    "-----END CERTIFICATE-----\n";
static const char kTestKeyPem[] =
    "-----BEGIN EC PRIVATE KEY-----\n"
    "MHcCAQEEIAyw1w2j73MvNEf+9EKzNZCOtJ/sScCqAYU/rhUlr1u4oAoGCCqGSM49\n"
    "AwEHoUQDQgAEHlwEv0e/hgqjjbE5E13ouXyYsX5U6vY8mr27N9UokJ5K3oArrVWJ\n"
    "o1pj5Y23W7s/LFi52NOzoFCalYpgA6Hg/A==\n"
    "-----END EC PRIVATE KEY-----\n";

struct SchBuf {
  std::vector<u8> storage = std::vector<u8>(65536);
  SecBuffer buf{0, 2, nullptr};
  SecBufferDesc desc{0, 1, &buf};
  SchBuf() { buf.pv = storage.data(); }
  void reset() { buf.cb = (u32)storage.size(); buf.pv = storage.data(); }
  std::vector<u8> token() const {
    return std::vector<u8>(storage.begin(), storage.begin() + buf.cb);
  }
  void set(const std::vector<u8>& t) {
    if (t.size() > storage.size()) storage.resize(t.size());
    if (!t.empty()) memcpy(storage.data(), t.data(), t.size());
    buf.cb = (u32)t.size();
    buf.pv = storage.data();
  }
};

struct OsslPeer {
  SSL_CTX* ctx = nullptr;
  SSL* ssl = nullptr;
  BIO* rbio = nullptr;
  BIO* wbio = nullptr;
  ~OsslPeer() {
    if (ssl) SSL_free(ssl);  // releases the attached memory BIOs
    if (ctx) SSL_CTX_free(ctx);
  }
};

static void drain_bio(BIO* b, std::vector<u8>* out) {
  out->clear();
  char tmp[4096];
  for (;;) {
    int pend = (int)BIO_ctrl(b, BIO_CTRL_PENDING, 0, nullptr);
    if (pend <= 0) break;
    int n = BIO_read(b, tmp, (int)sizeof(tmp));
    if (n <= 0) break;
    out->insert(out->end(), tmp, tmp + n);
  }
}

static bool ossl_peer_init(OsslPeer* p) {
  p->ctx = SSL_CTX_new(TLS_server_method());
  if (!p->ctx) return false;
  BIO* cb = BIO_new_mem_buf(kTestCertPem, -1);
  X509* cert = cb ? PEM_read_bio_X509(cb, nullptr, nullptr, nullptr) : nullptr;
  if (cb) BIO_free(cb);
  BIO* kb = BIO_new_mem_buf(kTestKeyPem, -1);
  EVP_PKEY* key =
      kb ? PEM_read_bio_PrivateKey(kb, nullptr, nullptr, nullptr) : nullptr;
  if (kb) BIO_free(kb);
  bool ok = cert && key && SSL_CTX_use_certificate(p->ctx, cert) == 1 &&
            SSL_CTX_use_PrivateKey(p->ctx, key) == 1;
  if (cert) X509_free(cert);
  if (key) EVP_PKEY_free(key);
  if (!ok) return false;
  p->ssl = SSL_new(p->ctx);
  if (!p->ssl) return false;
  p->rbio = BIO_new(BIO_s_mem());
  p->wbio = BIO_new(BIO_s_mem());
  if (!p->rbio || !p->wbio) return false;
  SSL_set_bio(p->ssl, p->rbio, p->wbio);
  SSL_set_accept_state(p->ssl);
  return true;
}

// 1 = handshake done, 0 = needs more, -1 = fatal.
static int ossl_peer_step(OsslPeer* p, const std::vector<u8>& in,
                          std::vector<u8>* out) {
  if (!in.empty()) BIO_write(p->rbio, in.data(), (int)in.size());
  int r = SSL_accept(p->ssl);
  drain_bio(p->wbio, out);
  if (r == 1) return 1;
  int e = SSL_get_error(p->ssl, r);
  if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return 0;
  return -1;
}

static void test_schannel() {
  auto acquire = resolve_fn<AcquireFn>("AcquireCredentialsHandleW");
  auto isc = resolve_fn<IscFn>("InitializeSecurityContextW");
  auto free_cred = resolve_fn<FreeHandleFn>("FreeCredentialsHandle");
  auto delete_ctx = resolve_fn<FreeHandleFn>("DeleteSecurityContext");
  auto query_ctx = resolve_fn<QueryCtxFn>("QueryContextAttributesW");
  auto query_pkg = resolve_fn<QueryPkgFn>("QuerySecurityPackageInfoW");
  auto encrypt = resolve_fn<MsgFn>("EncryptMessage");
  auto decrypt = resolve_fn<VerifyFn>("DecryptMessage");
  auto free_buf = resolve_fn<FreeBufFn>("FreeContextBuffer");
  if (!acquire || !isc || !query_ctx || !encrypt || !decrypt) {
    CHECK(false, "secur32 Schannel exports resolve");
    return;
  }
  auto unisp = u16s("Microsoft Unified Security Protocol Provider");
  auto sch = u16s("Schannel");
  auto target = u16s("localhost");
  const u32 req = 0x10 | 0x10000;  // CONFIDENTIALITY | INTEGRITY

  void* info = nullptr;
  CHECK(query_pkg(unisp.data(), &info) == 0 &&
            pkg_name(info) == "Microsoft Unified Security Protocol Provider",
        "QuerySecurityPackageInfo(UNISP) -> Schannel package info");
  free_buf(info);

  // SCH_CREDENTIALS v5 blob: dwVersion@0, dwFlags@52.
  std::vector<u8> cred_blob(72, 0);
  u32 ver = 5;
  memcpy(cred_blob.data(), &ver, 4);
  u32 flags = 0x8;  // SCH_CRED_MANUAL_CRED_VALIDATION
  memcpy(cred_blob.data() + 52, &flags, 4);
  SecHandle cred{};
  CHECK(acquire(nullptr, sch.data(), 2, nullptr, cred_blob.data(), nullptr,
                nullptr, &cred, nullptr) == 0,
        "AcquireCredentialsHandle(Schannel outbound, manual validation)");
  SecHandle in_cred{};
  CHECK(acquire(nullptr, sch.data(), 1, nullptr, nullptr, nullptr, nullptr,
                &in_cred, nullptr) == (i32)0x80090302u,
        "AcquireCredentialsHandle(Schannel inbound) -> UNSUPPORTED (no server)");

  OsslPeer peer;
  CHECK(ossl_peer_init(&peer), "OpenSSL loopback server initialised");
  SecHandle ctx{};
  u32 attr = 0;
  SchBuf in_tok, out_tok;
  bool done = false;
  i32 st = 0;
  std::vector<u8> post_handshake;  // server NewSessionTicket after the flight
  for (int i = 0; i < 40; ++i) {
    out_tok.reset();
    st = isc(&cred, &ctx, target.data(), req, 0, 0,
             i == 0 ? nullptr : &in_tok.desc, 0, &ctx, &out_tok.desc, &attr,
             nullptr);
    std::vector<u8> c2s = out_tok.token();
    if (st != 0 && st != (i32)0x00090312) break;
    std::vector<u8> srv_out;
    int sr = ossl_peer_step(&peer, c2s, &srv_out);
    if (sr < 0) break;
    if (st == 0 && SSL_is_init_finished(peer.ssl)) {
      post_handshake = srv_out;
      done = true;
      break;
    }
    if (st == (i32)0x00090312 && srv_out.empty()) break;  // stalled
    in_tok.set(srv_out);
  }
  CHECK(done, "Schannel loopback handshake completes (TLS)");

  u32 sizes[5] = {};
  CHECK(query_ctx(&ctx, 4, sizes) == 0 && sizes[0] >= 5 && sizes[1] > 0 &&
            sizes[2] >= 1024 && sizes[4] >= 1,
        "SECPKG_ATTR_STREAM_SIZES(Schannel) is sane");

  auto encrypt_msg = [&](const char* msg) {
    std::vector<u8> plain(msg, msg + strlen(msg));
    std::vector<u8> hdr(64, 0), data(16384, 0), trl(64, 0);
    memcpy(data.data(), plain.data(), plain.size());
    SecBuffer bufs[4] = {{(u32)hdr.size(), 7, hdr.data()},
                         {(u32)plain.size(), 1, data.data()},
                         {(u32)trl.size(), 6, trl.data()},
                         {0, 0, nullptr}};
    SecBufferDesc desc{0, 4, bufs};
    i32 e = encrypt(&ctx, 0, &desc, 0);
    std::vector<u8> wire;
    for (int k = 0; k < 4; ++k)
      if (bufs[k].type && bufs[k].cb)
        wire.insert(wire.end(), (u8*)bufs[k].pv, (u8*)bufs[k].pv + bufs[k].cb);
    return std::pair<i32, std::vector<u8>>(e, wire);
  };

  // client -> server
  {
    const char* msg = "hello schannel";
    std::vector<u8> plain(msg, msg + strlen(msg));
    auto r = encrypt_msg(msg);
    CHECK(r.first == 0, "EncryptMessage over Schannel context");
    BIO_write(peer.rbio, r.second.data(), (int)r.second.size());
    char out[16384];
    int n = SSL_read(peer.ssl, out, sizeof(out));
    CHECK(n == (int)plain.size() && !memcmp(out, plain.data(), plain.size()),
          "client EncryptMessage -> TLS peer decrypts");
  }

  // The server's post-handshake NewSessionTicket is a separate TLS record the
  // client must drain before application data; a token with no application
  // data yet is honestly INCOMPLETE_MESSAGE, not success.
  if (!post_handshake.empty()) {
    std::vector<u8> d0(16384, 0);
    memcpy(d0.data(), post_handshake.data(), post_handshake.size());
    SecBuffer b0[1] = {{(u32)post_handshake.size(), 1, d0.data()}};
    SecBufferDesc desc0{0, 1, b0};
    i32 d = decrypt(&ctx, &desc0, 0, nullptr);
    CHECK(d == (i32)0x80090318u,
          "post-handshake record alone -> SEC_E_INCOMPLETE_MESSAGE");
  }

  // server -> client application data
  {
    const char* msg = "reply schannel";
    std::vector<u8> plain(msg, msg + strlen(msg));
    CHECK(SSL_write(peer.ssl, plain.data(), (int)plain.size()) ==
              (int)plain.size(),
          "TLS peer writes application data");
    std::vector<u8> wire;
    drain_bio(peer.wbio, &wire);
    std::vector<u8> d2(16384, 0);
    memcpy(d2.data(), wire.data(), wire.size());
    SecBuffer b2[1] = {{(u32)wire.size(), 1, d2.data()}};
    SecBufferDesc desc2{0, 1, b2};
    i32 d = decrypt(&ctx, &desc2, 0, nullptr);
    CHECK(d == 0 && b2[0].cb == plain.size() &&
              !memcmp(d2.data(), plain.data(), plain.size()),
          "Schannel DecryptMessage single feed -> plaintext");
  }

  // a truncated record must report INCOMPLETE_MESSAGE, then complete
  {
    const char* msg = "truncated feed";
    std::vector<u8> plain(msg, msg + strlen(msg));
    SSL_write(peer.ssl, plain.data(), (int)plain.size());
    std::vector<u8> wire;
    drain_bio(peer.wbio, &wire);
    CHECK(wire.size() > 4, "peer produced a record to split");
    size_t half = wire.size() / 2;
    std::vector<u8> first(wire.begin(), wire.begin() + half);
    std::vector<u8> fbuf(16384, 0);
    memcpy(fbuf.data(), first.data(), first.size());
    SecBuffer fb[1] = {{(u32)first.size(), 1, fbuf.data()}};
    SecBufferDesc fdesc{0, 1, fb};
    i32 df = decrypt(&ctx, &fdesc, 0, nullptr);
    CHECK(df == (i32)0x80090318u,
          "truncated Schannel record -> SEC_E_INCOMPLETE_MESSAGE");
    std::vector<u8> rest(wire.begin() + half, wire.end());
    std::vector<u8> rbuf(16384, 0);
    memcpy(rbuf.data(), rest.data(), rest.size());
    SecBuffer rb[1] = {{(u32)rest.size(), 1, rbuf.data()}};
    SecBufferDesc rdesc{0, 1, rb};
    i32 dr = decrypt(&ctx, &rdesc, 0, nullptr);
    CHECK(dr == 0 && rb[0].cb == plain.size() &&
              !memcmp(rbuf.data(), plain.data(), plain.size()),
          "completed Schannel record -> plaintext");
  }

  // tampered ciphertext must fail integrity
  {
    const char* msg = "tamper schannel";
    std::vector<u8> plain(msg, msg + strlen(msg));
    SSL_write(peer.ssl, plain.data(), (int)plain.size());
    std::vector<u8> wire;
    drain_bio(peer.wbio, &wire);
    if (!wire.empty()) wire[wire.size() - 1] ^= 0xff;
    std::vector<u8> data(16384, 0);
    memcpy(data.data(), wire.data(), wire.size());
    SecBuffer bufs[1] = {{(u32)wire.size(), 1, data.data()}};
    SecBufferDesc desc{0, 1, bufs};
    i32 d = decrypt(&ctx, &desc, 0, nullptr);
    CHECK(d == (i32)0x8009030Fu,
          "tampered Schannel ciphertext -> SEC_E_MESSAGE_ALTERED");
  }

  // untrusted certificate must fail when manual validation is NOT requested
  {
    OsslPeer peer2;
    ossl_peer_init(&peer2);
    SecHandle cred2{};
    acquire(nullptr, sch.data(), 2, nullptr, nullptr, nullptr, nullptr, &cred2,
            nullptr);
    SecHandle ctx2{};
    SchBuf in2, out2;
    bool cert_failed = false;
    for (int i = 0; i < 20; ++i) {
      out2.reset();
      i32 s = isc(&cred2, &ctx2, target.data(), req, 0, 0,
                  i == 0 ? nullptr : &in2.desc, 0, &ctx2, &out2.desc, &attr,
                  nullptr);
      if (s == (i32)0x80090327u) { cert_failed = true; break; }
      if (s != 0 && s != (i32)0x00090312) break;
      std::vector<u8> so;
      int sr = ossl_peer_step(&peer2, out2.token(), &so);
      if (sr < 0) break;
      in2.set(so);
    }
    CHECK(cert_failed,
          "Schannel client rejects untrusted cert -> SEC_E_CERT_UNKNOWN");
    delete_ctx(&ctx2);
    free_cred(&cred2);
  }

  // The older SCHANNEL_CRED v4 blob carries SCH_CRED_MANUAL_CRED_VALIDATION at
  // offset 72 (dwFlags), distinct from SCH_CREDENTIALS v5 (offset 52). Both
  // must honour the manual flag, so this handshake against the same untrusted
  // cert succeeds instead of returning SEC_E_CERT_UNKNOWN.
  {
    OsslPeer peer4;
    CHECK(ossl_peer_init(&peer4), "OpenSSL loopback server initialised (v4)");
    std::vector<u8> cred_blob(80, 0);
    u32 ver = 4;  // SCHANNEL_CRED_VERSION
    memcpy(cred_blob.data(), &ver, 4);
    u32 flags = 0x8;  // SCH_CRED_MANUAL_CRED_VALIDATION
    memcpy(cred_blob.data() + 72, &flags, 4);
    SecHandle cred4{};
    CHECK(acquire(nullptr, sch.data(), 2, nullptr, cred_blob.data(), nullptr,
                  nullptr, &cred4, nullptr) == 0,
          "AcquireCredentialsHandle(Schannel, SCHANNEL_CRED v4)");
    SecHandle ctx4{};
    SchBuf in4, out4;
    bool v4_ok = false;
    for (int i = 0; i < 40; ++i) {
      out4.reset();
      i32 s = isc(&cred4, &ctx4, target.data(), req, 0, 0,
                  i == 0 ? nullptr : &in4.desc, 0, &ctx4, &out4.desc, &attr,
                  nullptr);
      if (s == 0) { v4_ok = true; break; }
      if (s != (i32)0x00090312) break;
      std::vector<u8> so;
      int sr = ossl_peer_step(&peer4, out4.token(), &so);
      if (sr < 0) break;
      in4.set(so);
    }
    CHECK(v4_ok,
          "SCHANNEL_CRED v4 manual-validation flag honoured (TLS handshake)");
    delete_ctx(&ctx4);
    free_cred(&cred4);
  }

  CHECK(delete_ctx(&ctx) == 0, "DeleteSecurityContext(Schannel)");
  CHECK(free_cred(&cred) == 0, "FreeCredentialsHandle(Schannel)");
}

int main() {
  trt_bridge_register_sys_extras();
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

  // --- enumeration truthfulness: NTLM + Negotiate + Schannel ---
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
  CHECK(query_pkg(kerb.data(), &info) == (i32)0x80090305u && !info,
        "QuerySecurityPackageInfo(Kerberos) -> SECPKG_NOT_FOUND");
  CHECK(query_pkg(schannel.data(), &info) == 0 && info &&
            pkg_name(info) == "Microsoft Unified Security Protocol Provider",
        "QuerySecurityPackageInfo(Schannel) -> Schannel package info");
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
  CHECK(acquire(nullptr, schannel.data(), 2, nullptr, nullptr, nullptr,
                nullptr, &bad_cred, nullptr) == 0,
        "AcquireCredentialsHandle(Schannel outbound) succeeds (host TLS)");
  free_cred(&bad_cred);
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

  CHECK(free_cred(&client_cred) == 0 && free_cred(&server_cred) == 0,
        "FreeCredentialsHandle");

  test_schannel();

  printf("%s: %d/%d checks passed\n", failures ? "FAIL" : "PASS",
         checks - failures, checks);
  return failures ? 1 : 0;
}
