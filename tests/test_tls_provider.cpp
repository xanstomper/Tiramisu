// tiramisu/tests/test_tls_provider.cpp
// Offline loopback tests for the Mbed TLS memory-to-memory TLS 1.2/1.3
// provider and bundled root set: successful TLS 1.2 and 1.3 handshakes,
// fragmented input, extra bytes after handshake, expired certificate,
// unknown issuer, hostname mismatch, tampered record, and datagram honesty.
#include "../src/trt/tls_provider.h"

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

using u8 = unsigned char;

static bool load_file(const std::string& path, std::string* out) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  out->clear();
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out->append(buf, n);
  fclose(f);
  return !out->empty();
}

// One direction of an in-memory byte pipe.
struct Wire {
  std::vector<u8> data;
  size_t pos = 0;
  size_t max_chunk = 0;   // 0 = no limit
  bool tamper = false;    // flip the last byte of the next pushed chunk
  bool tamper_once = false;

  void push(const u8* p, size_t n) {
    if (tamper && n) {
      data.insert(data.end(), p, p + n);
      data.back() ^= 0x01;
      if (tamper_once) tamper = false;
      return;
    }
    data.insert(data.end(), p, p + n);
  }
  int read(u8* out, size_t cap) {
    size_t avail = data.size() - pos;
    if (avail == 0) return TRT_TLS_IO_WANT_READ;
    size_t n = avail < cap ? avail : cap;
    if (max_chunk && n > max_chunk) n = max_chunk;
    memcpy(out, data.data() + pos, n);
    pos += n;
    if (pos == data.size()) {
      data.clear();
      pos = 0;
    } else if (pos > 8192) {
      data.erase(data.begin(), data.begin() + (long)pos);
      pos = 0;
    }
    return (int)n;
  }
  void append_extra(const u8* p, size_t n) { data.insert(data.end(), p, p + n); }
};

struct Endpoint {
  Wire* rx = nullptr;
  Wire* tx = nullptr;
  trt_tls_session* s = nullptr;
  std::string peer_cert;
};

static int ep_send(void* ctx, const u8* buf, size_t len) {
  Endpoint* e = (Endpoint*)ctx;
  e->tx->push(buf, len);
  return (int)len;
}
static int ep_recv(void* ctx, u8* buf, size_t len) {
  Endpoint* e = (Endpoint*)ctx;
  return e->rx->read(buf, len);
}

struct Loop {
  Wire c2s, s2c;
  Endpoint client, server;
  trt_tls_session* cs = nullptr;
  trt_tls_session* ss = nullptr;

  ~Loop() {
    if (cs) trt_tls_session_free(cs);
    if (ss) trt_tls_session_free(ss);
  }
};

static trt_tls_session* make_client(Loop& l, const char* host,
                                    const std::string& ca_pem,
                                    const trt_tls_options* extra = nullptr,
                                    const char* ca_override = nullptr) {
  trt_tls_io io{&l.client, ep_recv, ep_send};
  trt_tls_options opts{};
  if (extra) opts = *extra;
  if (ca_override) {
    opts.ca_pem = ca_override;
    opts.ca_pem_len = strlen(ca_override);
  } else if (!ca_pem.empty()) {
    opts.ca_pem = ca_pem.c_str();
    opts.ca_pem_len = ca_pem.size();
  }
  (void)host;
  return trt_tls_client_new(&io, host, &opts);
}

static trt_tls_session* make_server(Loop& l, const std::string& cert,
                                    const std::string& key,
                                    const trt_tls_options* extra = nullptr) {
  trt_tls_io io{&l.server, ep_recv, ep_send};
  trt_tls_options opts{};
  if (extra) opts = *extra;
  return trt_tls_server_new(&io, cert.c_str(), key.c_str(), &opts);
}

static Loop* make_loop(const std::string& cert_pem, const std::string& key_pem,
                       const std::string& ca_pem, const char* host,
                       const trt_tls_options* extra = nullptr) {
  Loop* l = new Loop();
  l->client.rx = &l->s2c;
  l->client.tx = &l->c2s;
  l->server.rx = &l->c2s;
  l->server.tx = &l->s2c;
  l->server.s = make_server(*l, cert_pem, key_pem, extra);
  l->cs = make_client(*l, host, ca_pem, extra);
  l->client.s = l->cs;
  l->ss = l->server.s;
  return l;
}

// Pump both endpoints until both complete or an error surfaces.
static int drive_loop(Loop& l, bool* both_ok = nullptr) {
  if (both_ok) *both_ok = false;
  if (!l.cs || !l.ss) return TRT_TLS_ERR_CONFIG;
  for (int i = 0; i < 1000; ++i) {
    int cr = trt_tls_handshake(l.cs);
    if (cr < 0) return cr;
    int sr = trt_tls_handshake(l.ss);
    if (sr < 0) return sr;
    if (cr == TRT_TLS_OK && sr == TRT_TLS_OK) {
      if (both_ok) *both_ok = true;
      return TRT_TLS_OK;
    }
  }
  return TRT_TLS_ERR_PROTOCOL;
}

static bool write_all(trt_tls_session* s, const std::string& msg) {
  size_t off = 0;
  for (int i = 0; i < 100; ++i) {
    size_t w = 0;
    int rc = trt_tls_write(s, msg.data() + off, msg.size() - off, &w);
    if (rc == TRT_TLS_WANT_WRITE || rc == TRT_TLS_WANT_READ) continue;
    if (rc != TRT_TLS_OK) return false;
    off += w;
    if (off == msg.size()) return true;
  }
  return false;
}

static int read_some(trt_tls_session* s, std::string* out) {
  char buf[256];
  size_t got = 0;
  int rc = trt_tls_read(s, buf, sizeof(buf), &got);
  if (rc == TRT_TLS_OK && got) out->append(buf, got);
  return rc;
}

int main() {
  std::string root_pem, leaf_pem, leaf_key, expired_pem, expired_key;
  std::string unknown_pem, unknown_key, wrong_pem, wrong_key;
  bool fx_ok =
      load_file("tests/fixtures/tls/root.pem", &root_pem) &&
      load_file("tests/fixtures/tls/leaf.pem", &leaf_pem) &&
      load_file("tests/fixtures/tls/leaf.key", &leaf_key) &&
      load_file("tests/fixtures/tls/expired.pem", &expired_pem) &&
      load_file("tests/fixtures/tls/expired.key", &expired_key) &&
      load_file("tests/fixtures/tls/unknown.pem", &unknown_pem) &&
      load_file("tests/fixtures/tls/unknown.key", &unknown_key) &&
      load_file("tests/fixtures/tls/wronghost.pem", &wrong_pem) &&
      load_file("tests/fixtures/tls/wronghost.key", &wrong_key);
  CHECK(fx_ok, "TLS test certificate fixtures load");
  if (!fx_ok) {
    printf("FAIL: %d/%d checks passed\n", failures, checks);
    return 1;
  }

  // ---- bundled trust roots ----
  int root_n = trt_tls_roots_count();
  CHECK(root_n > 50, "bundled Mozilla root set parsed (>50 roots)");
  const char* rdate = trt_tls_roots_date();
  CHECK(rdate && rdate[0] && strstr(rdate, "GMT"), "bundle date recorded");
  const u8* der = nullptr;
  size_t der_len = 0;
  CHECK(trt_tls_roots_der(0, &der, &der_len) == 1 && der && der_len > 200,
        "bundled root DER is accessible");
  CHECK(der && trt_tls_roots_trusted(der, der_len) == 1,
        "bundled root matches trusted set");
  CHECK(trt_tls_roots_trusted((const u8*)"not-a-cert", 10) == 0,
        "non-root bytes are not trusted");
  CHECK(trt_tls_roots_der(root_n, &der, &der_len) == 0,
        "out-of-range root index fails visibly");

  // ---- successful TLS 1.3 handshake + data both ways ----
  {
    Loop* l = make_loop(leaf_pem, leaf_key, root_pem, "localhost");
    CHECK(l->cs && l->ss, "TLS 1.3 client/server sessions construct");
    if (l->cs && l->ss) {
      bool both = false;
      int rc = drive_loop(*l, &both);
      CHECK(rc == TRT_TLS_OK && both, "TLS 1.3 loopback handshake succeeds");
      CHECK(trt_tls_session_version(l->cs) == 0x0304u &&
            trt_tls_session_version(l->ss) == 0x0304u,
            "negotiated TLS 1.3 on both ends");
      CHECK(trt_tls_session_ciphersuite(l->cs)[0] != 0,
            "TLS 1.3 cipher suite reported");
      const u8* pc = nullptr; size_t pl = 0;
      CHECK(trt_tls_session_peer_cert(l->cs, &pc, &pl) == TRT_TLS_OK &&
            pc && pl > 0,
            "client exposes verified peer certificate DER");
      CHECK(write_all(l->cs, "hello from client") &&
            [&]{
              std::string got;
              for (int i = 0; i < 50 && got.size() < 17; ++i) {
                int r = read_some(l->ss, &got);
                if (r < 0) return false;
              }
              return got == "hello from client";
            }(),
            "TLS 1.3 client->server application data");
      CHECK(write_all(l->ss, "hello from server") &&
            [&]{
              std::string got;
              for (int i = 0; i < 50 && got.size() < 17; ++i) {
                int r = read_some(l->cs, &got);
                if (r < 0) return false;
              }
              return got == "hello from server";
            }(),
            "TLS 1.3 server->client application data");
    }
    delete l;
  }

  // ---- forced TLS 1.2 handshake ----
  {
    trt_tls_options o{};
    o.min_version = 0x0303u;
    o.max_version = 0x0303u;
    Loop* l = make_loop(leaf_pem, leaf_key, root_pem, "localhost", &o);
    bool both = false;
    int rc = l->cs && l->ss ? drive_loop(*l, &both) : -1;
    CHECK(rc == TRT_TLS_OK && both, "TLS 1.2 loopback handshake succeeds");
    CHECK(trt_tls_session_version(l->cs) == 0x0303u &&
          trt_tls_session_version(l->ss) == 0x0303u,
          "negotiated TLS 1.2 on both ends");
    CHECK(write_all(l->cs, "tls12-payload") &&
          [&]{
            std::string got;
            for (int i = 0; i < 50 && got.size() < 13; ++i) {
              int r = read_some(l->ss, &got);
              if (r < 0) return false;
            }
            return got == "tls12-payload";
          }(),
          "TLS 1.2 application data round-trip");
    delete l;
  }

  // ---- fragmented input (1-byte chunks) ----
  {
    Loop* l = make_loop(leaf_pem, leaf_key, root_pem, "localhost");
    l->s2c.max_chunk = 1;
    l->c2s.max_chunk = 3;
    bool both = false;
    int rc = drive_loop(*l, &both);
    CHECK(rc == TRT_TLS_OK && both,
          "fragmented TLS 1.3 handshake survives 1-byte chunks");
    CHECK(write_all(l->ss, "fragmented payload") &&
          [&]{
            std::string got;
            for (int i = 0; i < 200 && got.size() < 18; ++i) {
              int r = read_some(l->cs, &got);
              if (r < 0) return false;
            }
            return got == "fragmented payload";
          }(),
          "fragmented application data reassembles");
    delete l;
  }

  // ---- extra bytes after handshake are preserved ----
  {
    Loop* l = make_loop(leaf_pem, leaf_key, root_pem, "localhost");
    bool both = false;
    int rc = drive_loop(*l, &both);
    CHECK(rc == TRT_TLS_OK && both, "handshake for extra-bytes test");
    // Write two messages back to back before the client reads anything.
    bool wrote = write_all(l->ss, "first-after-handshake") &&
                 write_all(l->ss, "second-after-handshake");
    std::string got;
    for (int i = 0; i < 100 && got.size() < 42; ++i) {
      int r = read_some(l->cs, &got);
      if (r < 0) break;
    }
    CHECK(wrote && got == "first-after-handshakesecond-after-handshake",
          "extra bytes after handshake are not dropped");
    delete l;
  }

  // ---- expired certificate ----
  {
    Loop* l = make_loop(expired_pem, expired_key, root_pem, "localhost");
    int rc = l->cs && l->ss ? drive_loop(*l) : -1;
    CHECK(rc == TRT_TLS_ERR_CERT_EXPIRED,
          "expired certificate rejected with CERT_EXPIRED");
    delete l;
  }

  // ---- unknown issuer ----
  {
    Loop* l = make_loop(unknown_pem, unknown_key, root_pem, "localhost");
    int rc = l->cs && l->ss ? drive_loop(*l) : -1;
    CHECK(rc == TRT_TLS_ERR_CERT_UNKNOWN_ISSUER,
          "certificate from unknown issuer rejected");
    delete l;
  }

  // ---- hostname mismatch ----
  {
    Loop* l = make_loop(wrong_pem, wrong_key, root_pem, "localhost");
    int rc = l->cs && l->ss ? drive_loop(*l) : -1;
    CHECK(rc == TRT_TLS_ERR_HOSTNAME,
          "hostname mismatch rejected with HOSTNAME error");
    delete l;
  }

  // ---- tampered record ----
  {
    Loop* l = make_loop(leaf_pem, leaf_key, root_pem, "localhost");
    bool both = false;
    int rc = drive_loop(*l, &both);
    CHECK(rc == TRT_TLS_OK && both, "handshake for tampered-record test");
    l->s2c.tamper = true;
    l->s2c.tamper_once = true;
    CHECK(write_all(l->ss, "tamper-me-please"),
          "server writes record to be tampered");
    std::string got;
    int first = read_some(l->cs, &got);
    if (first >= 0) first = read_some(l->cs, &got);
    CHECK(first == TRT_TLS_ERR_TAMPERED,
          "tampered TLS 1.3 record rejected with TAMPERED error");
    delete l;
  }

  // ---- TLS 1.2 tampered record ----
  {
    trt_tls_options o{};
    o.min_version = 0x0303u;
    o.max_version = 0x0303u;
    Loop* l = make_loop(leaf_pem, leaf_key, root_pem, "localhost", &o);
    bool both = false;
    int rc = drive_loop(*l, &both);
    CHECK(rc == TRT_TLS_OK && both, "TLS 1.2 handshake for tampered test");
    l->s2c.tamper = true;
    l->s2c.tamper_once = true;
    write_all(l->ss, "tamper-tls12");
    std::string got;
    int first = read_some(l->cs, &got);
    if (first >= 0) first = read_some(l->cs, &got);
    CHECK(first == TRT_TLS_ERR_TAMPERED,
          "tampered TLS 1.2 record rejected with TAMPERED error");
    delete l;
  }

  // ---- datagram transport honestly unimplemented ----
  {
    trt_tls_options o{};
    o.min_version = 0xFEFDu;  // DTLS 1.2
    Loop l;
    l.client.rx = &l.s2c; l.client.tx = &l.c2s;
    trt_tls_io io{&l.client, ep_recv, ep_send};
    trt_tls_session* s = trt_tls_client_new(&io, "localhost", &o);
    CHECK(s == nullptr, "DTLS request fails visibly (not implemented)");
    CHECK(strstr(trt_tls_error_name(TRT_TLS_ERR_DATAGRAM_UNIMPLEMENTED),
                 "datagram") != nullptr,
          "datagram-unimplemented error is named");
  }

  // ---- bundled roots reject the private test root unless overridden ----
  {
    Loop* l = make_loop(leaf_pem, leaf_key, "", "localhost");
    int rc = l->cs && l->ss ? drive_loop(*l) : -1;
    CHECK(rc == TRT_TLS_ERR_CERT_UNKNOWN_ISSUER,
          "bundled roots do not trust a private test root");
    delete l;
  }

  printf("%s: %d/%d checks passed\n", failures ? "FAIL" : "PASS",
         checks - failures, checks);
  return failures ? 1 : 0;
}
