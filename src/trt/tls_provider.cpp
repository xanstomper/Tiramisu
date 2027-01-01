// tiramisu/src/trt/tls_provider.cpp
// See tls_provider.h. Backed by vendored Mbed TLS 3.6.8.
#include "tls_provider.h"

#include "thunk.h"

#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/threading.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <bcrypt.h>
#else
#  include <errno.h>
#  include <sys/random.h>
#endif

// Generated from third_party/ca-bundle/cacert.pem by tools/update-ca-bundle.py.
#include "tls_roots_data.inc"

namespace {

// ---- alternate threading (MBEDTLS_THREADING_ALT) --------------------------
void trt_mutex_init(mbedtls_threading_mutex_t* m) {
  if (!m) return;
#if defined(_WIN32)
  InitializeSRWLock(&m->lock);
  m->initialized = 1;
#else
  m->initialized = (pthread_mutex_init(&m->lock, nullptr) == 0) ? 1 : 0;
#endif
}

void trt_mutex_free(mbedtls_threading_mutex_t* m) {
  if (!m || !m->initialized) return;
#if defined(_WIN32)
  // SRWLOCK has no destroy operation.
#else
  pthread_mutex_destroy(&m->lock);
#endif
  m->initialized = 0;
}

int trt_mutex_lock(mbedtls_threading_mutex_t* m) {
  if (!m || !m->initialized) return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
#if defined(_WIN32)
  AcquireSRWLockExclusive(&m->lock);
  return 0;
#else
  return pthread_mutex_lock(&m->lock) == 0 ? 0
                                           : MBEDTLS_ERR_THREADING_MUTEX_ERROR;
#endif
}

int trt_mutex_unlock(mbedtls_threading_mutex_t* m) {
  if (!m || !m->initialized) return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
#if defined(_WIN32)
  ReleaseSRWLockExclusive(&m->lock);
  return 0;
#else
  return pthread_mutex_unlock(&m->lock) == 0 ? 0
                                             : MBEDTLS_ERR_THREADING_MUTEX_ERROR;
#endif
}

// ---- OS cryptographic RNG (fail closed) -----------------------------------
int trt_os_random(unsigned char* out, size_t len) {
  if (!out && len) return -1;
  size_t off = 0;
#if defined(_WIN32)
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > 0x40000000ull) chunk = 0x40000000ull;
    if (BCryptGenRandom(nullptr, out + off, (ULONG)chunk,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
      return -1;
    off += chunk;
  }
#else
  while (off < len) {
    ssize_t n = getrandom(out + off, len - off, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) return -1;
    off += (size_t)n;
  }
#endif
  return 0;
}

int trt_rng_cb(void*, unsigned char* out, size_t len) {
  return trt_os_random(out, len) == 0 ? 0 : MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
}

// ---- process-wide Mbed TLS init -------------------------------------------
std::once_flag g_tls_once;
int g_tls_init_rc = TRT_TLS_ERR_ENTROPY;

void trt_tls_init_once() {
  // Threading must be installed before any Mbed TLS call that may use a
  // global mutex (certificate date parsing uses gmtime mutex).
  mbedtls_threading_set_alt(trt_mutex_init, trt_mutex_free, trt_mutex_lock,
                            trt_mutex_unlock);
  psa_status_t st = psa_crypto_init();
  g_tls_init_rc = (st == PSA_SUCCESS) ? 0 : TRT_TLS_ERR_ENTROPY;
  if (g_tls_init_rc != 0) trt_core_log("tls: psa_crypto_init failed (OS RNG)");
}

bool trt_tls_runtime_ready() {
  std::call_once(g_tls_once, trt_tls_init_once);
  return g_tls_init_rc == 0;
}

// ---- bundled trust roots ---------------------------------------------------
std::once_flag g_roots_once;
mbedtls_x509_crt g_roots;
int g_roots_rc = TRT_TLS_ERR_CONFIG;
int g_roots_count = 0;

void trt_roots_init_once() {
  mbedtls_x509_crt_init(&g_roots);
  if (!trt_tls_runtime_ready()) {
    g_roots_rc = TRT_TLS_ERR_ENTROPY;
    return;
  }
  std::string pem;
  for (size_t i = 0; i < k_trt_ca_bundle_chunk_count; ++i)
    pem += k_trt_ca_bundle_chunks[i];
  int ret = mbedtls_x509_crt_parse(
      &g_roots, (const unsigned char*)pem.c_str(), pem.size() + 1);
  if (ret != 0) {
    char line[128];
    snprintf(line, sizeof(line),
             "tls: bundled CA root parse failed (rc=%d) -> fail closed", ret);
    trt_core_log(line);
    mbedtls_x509_crt_free(&g_roots);
    g_roots_rc = TRT_TLS_ERR_CONFIG;
    return;
  }
  int n = 0;
  for (const mbedtls_x509_crt* c = &g_roots; c; c = c->next) ++n;
  g_roots_count = n;
  g_roots_rc = n > 0 ? 0 : TRT_TLS_ERR_CONFIG;
}

bool trt_roots_ready() {
  std::call_once(g_roots_once, trt_roots_init_once);
  return g_roots_rc == 0;
}

int trt_map_verify_flags(uint32_t flags) {
  if (flags & (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE))
    return TRT_TLS_ERR_CERT_EXPIRED;
  if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) return TRT_TLS_ERR_HOSTNAME;
  if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED)
    return TRT_TLS_ERR_CERT_UNKNOWN_ISSUER;
  return TRT_TLS_ERR_CERT_INVALID;
}

void trt_fail_log(const char* what, int rc) {
  char line[160];
  snprintf(line, sizeof(line), "tls: %s (rc=%d)", what, rc);
  trt_core_log(line);
}

}  // namespace

// PSA external RNG hook (MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG).
extern "C" psa_status_t mbedtls_psa_external_get_random(
    mbedtls_psa_external_random_context_t* context, uint8_t* output,
    size_t output_size, size_t* output_length) {
  (void)context;
  if (output_length) *output_length = 0;
  if (!output_length || (!output && output_size)) return PSA_ERROR_INVALID_ARGUMENT;
  if (trt_os_random(output, output_size) != 0)
    return PSA_ERROR_INSUFFICIENT_ENTROPY;
  *output_length = output_size;
  return PSA_SUCCESS;
}

struct trt_tls_session {
  mbedtls_ssl_config conf{};
  mbedtls_ssl_context ssl{};
  mbedtls_x509_crt ca{};
  mbedtls_x509_crt cert{};
  mbedtls_pk_context key{};
  bool have_conf = false;
  bool have_ssl = false;
  bool have_ca = false;
  bool have_cert = false;
  bool have_key = false;
  bool is_server = false;
  bool established = false;
  bool use_bundled_roots = false;
  bool io_error = false;
  int error = 0;
  uint32_t verify_flags = 0;
  trt_tls_io io{};
};

namespace {

int trt_bio_send(void* ctx, const unsigned char* buf, size_t len) {
  trt_tls_session* s = (trt_tls_session*)ctx;
  if (!s || !s->io.send) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  int n = s->io.send(s->io.ctx, buf, len);
  if (n == TRT_TLS_IO_WANT_WRITE) return MBEDTLS_ERR_SSL_WANT_WRITE;
  if (n == TRT_TLS_IO_WANT_READ) return MBEDTLS_ERR_SSL_WANT_READ;
  if (n < 0) {
    s->io_error = true;
    return MBEDTLS_ERR_NET_SEND_FAILED;
  }
  if ((size_t)n > len) {
    s->io_error = true;
    return MBEDTLS_ERR_NET_SEND_FAILED;
  }
  return n;
}

int trt_bio_recv(void* ctx, unsigned char* buf, size_t len) {
  trt_tls_session* s = (trt_tls_session*)ctx;
  if (!s || !s->io.recv) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  int n = s->io.recv(s->io.ctx, buf, len);
  if (n == TRT_TLS_IO_WANT_READ) return MBEDTLS_ERR_SSL_WANT_READ;
  if (n == TRT_TLS_IO_WANT_WRITE) return MBEDTLS_ERR_SSL_WANT_WRITE;
  if (n < 0) {
    s->io_error = true;
    return MBEDTLS_ERR_NET_RECV_FAILED;
  }
  if ((size_t)n > len) {
    s->io_error = true;
    return MBEDTLS_ERR_NET_RECV_FAILED;
  }
  return n;
}

int trt_verify_cb(void* p, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
  (void)crt;
  trt_tls_session* s = (trt_tls_session*)p;
  if (s && flags) {
    if (depth == 0) s->verify_flags = *flags;
    else s->verify_flags |= *flags;
  }
  // Never clear flags: Mbed TLS must fail the handshake on any violation.
  return 0;
}

int trt_map_ssl_error(trt_tls_session* s, int ret) {
  if (ret == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
    uint32_t flags = mbedtls_ssl_get_verify_result(&s->ssl);
    if (!flags) flags = s->verify_flags;
    return flags ? trt_map_verify_flags(flags) : TRT_TLS_ERR_CERT_INVALID;
  }
  if (ret == MBEDTLS_ERR_SSL_INVALID_MAC) return TRT_TLS_ERR_TAMPERED;
  if (ret == MBEDTLS_ERR_SSL_ALLOC_FAILED) return TRT_TLS_ERR_NO_MEMORY;
  if (s->io_error ||
      ret == MBEDTLS_ERR_NET_SEND_FAILED || ret == MBEDTLS_ERR_NET_RECV_FAILED ||
      ret == MBEDTLS_ERR_NET_CONN_RESET || ret == MBEDTLS_ERR_SSL_CONN_EOF)
    return TRT_TLS_ERR_TRANSPORT;
  if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return TRT_TLS_OK;
  return TRT_TLS_ERR_PROTOCOL;
}

int trt_apply_version_opts(mbedtls_ssl_config* conf,
                           const trt_tls_options* opts) {
  if (!opts) return 0;
  unsigned lo = opts->min_version, hi = opts->max_version;
  auto is_dtls = [](unsigned v) {
    return v == 0xFEFFu || v == 0xFEFDu || v == 0xFEFCu;
  };
  if (is_dtls(lo) || is_dtls(hi)) {
    trt_core_log("tls: DTLS/datagram transport is unimplemented");
    return TRT_TLS_ERR_DATAGRAM_UNIMPLEMENTED;
  }
  if (lo && lo != 0x0303u && lo != 0x0304u) return TRT_TLS_ERR_CONFIG;
  if (hi && hi != 0x0303u && hi != 0x0304u) return TRT_TLS_ERR_CONFIG;
  if (lo && hi && lo > hi) return TRT_TLS_ERR_CONFIG;
  if (lo) mbedtls_ssl_conf_min_tls_version(
      conf, (mbedtls_ssl_protocol_version)lo);
  if (hi) mbedtls_ssl_conf_max_tls_version(
      conf, (mbedtls_ssl_protocol_version)hi);
  return 0;
}

trt_tls_session* trt_session_alloc(const trt_tls_io* io) {
  trt_tls_session* s = new (std::nothrow) trt_tls_session();
  if (!s) return nullptr;
  s->io = *io;
  mbedtls_ssl_config_init(&s->conf);
  mbedtls_ssl_init(&s->ssl);
  mbedtls_x509_crt_init(&s->ca);
  mbedtls_x509_crt_init(&s->cert);
  mbedtls_pk_init(&s->key);
  s->have_conf = s->have_ssl = s->have_ca = s->have_cert = s->have_key = true;
  return s;
}

void trt_session_destroy(trt_tls_session* s) {
  if (!s) return;
  if (s->have_ssl) mbedtls_ssl_free(&s->ssl);
  if (s->have_conf) mbedtls_ssl_config_free(&s->conf);
  if (s->have_key) mbedtls_pk_free(&s->key);
  if (s->have_cert) mbedtls_x509_crt_free(&s->cert);
  if (s->have_ca) mbedtls_x509_crt_free(&s->ca);
  delete s;
}

int trt_parse_ca_override(trt_tls_session* s, const trt_tls_options* opts) {
  if (opts && opts->ca_der_count) {
    if (!opts->ca_der || !opts->ca_der_len) return TRT_TLS_ERR_CONFIG;
    for (size_t i = 0; i < opts->ca_der_count; ++i) {
      if (!opts->ca_der[i] || !opts->ca_der_len[i]) return TRT_TLS_ERR_CONFIG;
      if (mbedtls_x509_crt_parse_der(
              &s->ca, opts->ca_der[i], opts->ca_der_len[i]) != 0)
        return TRT_TLS_ERR_CONFIG;
    }
    return 0;
  }
  if (!opts || !opts->ca_pem) {
    if (!trt_roots_ready()) return TRT_TLS_ERR_CONFIG;
    s->use_bundled_roots = true;
    return 0;
  }
  size_t len = opts->ca_pem_len ? opts->ca_pem_len : strlen(opts->ca_pem);
  if (len == 0) return 0;  // explicit empty root set, verification required
  std::string pem(opts->ca_pem, len);
  int ret = mbedtls_x509_crt_parse(
      &s->ca, (const unsigned char*)pem.c_str(), pem.size() + 1);
  if (ret != 0) return TRT_TLS_ERR_CONFIG;
  return 0;
}

}  // namespace

extern "C" {

trt_tls_session* trt_tls_client_new(const trt_tls_io* io, const char* hostname,
                                    const trt_tls_options* opts) {
  if (!io || !io->recv || !io->send || !hostname || !hostname[0]) {
    trt_core_log("tls: client config missing io/hostname");
    return nullptr;
  }
  if (!trt_tls_runtime_ready()) return nullptr;
  trt_tls_session* s = trt_session_alloc(io);
  if (!s) return nullptr;
  s->is_server = false;
  if (mbedtls_ssl_config_defaults(&s->conf, MBEDTLS_SSL_IS_CLIENT,
                                  MBEDTLS_SSL_TRANSPORT_STREAM,
                                  MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
    trt_fail_log("client config_defaults failed", 0);
    trt_session_destroy(s);
    return nullptr;
  }
  int vrc = trt_apply_version_opts(&s->conf, opts);
  if (vrc != 0) {
    trt_fail_log("client version options rejected", vrc);
    trt_session_destroy(s);
    return nullptr;
  }
  int carc = trt_parse_ca_override(s, opts);
  if (carc != 0) {
    trt_fail_log("client CA roots unusable", carc);
    trt_session_destroy(s);
    return nullptr;
  }
  mbedtls_ssl_conf_rng(&s->conf, trt_rng_cb, nullptr);
  mbedtls_ssl_conf_authmode(&s->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
  mbedtls_ssl_conf_verify(&s->conf, trt_verify_cb, s);
  if (s->use_bundled_roots) {
    mbedtls_ssl_conf_ca_chain(&s->conf, &g_roots, nullptr);
  } else if (s->ca.raw.len != 0) {
    mbedtls_ssl_conf_ca_chain(&s->conf, &s->ca, nullptr);
  } else {
    mbedtls_ssl_conf_ca_chain(&s->conf, nullptr, nullptr);
  }
  if (mbedtls_ssl_setup(&s->ssl, &s->conf) != 0) {
    trt_fail_log("client ssl_setup failed", 0);
    trt_session_destroy(s);
    return nullptr;
  }
  if (mbedtls_ssl_set_hostname(&s->ssl, hostname) != 0) {
    trt_fail_log("client set_hostname failed", 0);
    trt_session_destroy(s);
    return nullptr;
  }
  mbedtls_ssl_set_bio(&s->ssl, s, trt_bio_send, trt_bio_recv, nullptr);
  return s;
}

trt_tls_session* trt_tls_server_new(const trt_tls_io* io, const char* cert_pem,
                                    const char* key_pem,
                                    const trt_tls_options* opts) {
  if (!io || !io->recv || !io->send || !cert_pem || !key_pem) {
    trt_core_log("tls: server config missing io/cert/key");
    return nullptr;
  }
  if (!trt_tls_runtime_ready()) return nullptr;
  trt_tls_session* s = trt_session_alloc(io);
  if (!s) return nullptr;
  s->is_server = true;
  if (mbedtls_ssl_config_defaults(&s->conf, MBEDTLS_SSL_IS_SERVER,
                                  MBEDTLS_SSL_TRANSPORT_STREAM,
                                  MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
    trt_fail_log("server config_defaults failed", 0);
    trt_session_destroy(s);
    return nullptr;
  }
  int vrc = trt_apply_version_opts(&s->conf, opts);
  if (vrc != 0) {
    trt_fail_log("server version options rejected", vrc);
    trt_session_destroy(s);
    return nullptr;
  }
  int crc = mbedtls_x509_crt_parse(
      &s->cert, (const unsigned char*)cert_pem, strlen(cert_pem) + 1);
  if (crc != 0) {
    trt_fail_log("server certificate parse failed", crc);
    trt_session_destroy(s);
    return nullptr;
  }
  int krc = mbedtls_pk_parse_key(
      &s->key, (const unsigned char*)key_pem, strlen(key_pem) + 1, nullptr, 0,
      trt_rng_cb, nullptr);
  if (krc != 0) {
    trt_fail_log("server private key parse failed", krc);
    trt_session_destroy(s);
    return nullptr;
  }
  if (mbedtls_ssl_conf_own_cert(&s->conf, &s->cert, &s->key) != 0) {
    trt_fail_log("server own cert rejected", 0);
    trt_session_destroy(s);
    return nullptr;
  }
  mbedtls_ssl_conf_rng(&s->conf, trt_rng_cb, nullptr);
  mbedtls_ssl_conf_authmode(&s->conf, MBEDTLS_SSL_VERIFY_NONE);
  if (mbedtls_ssl_setup(&s->ssl, &s->conf) != 0) {
    trt_fail_log("server ssl_setup failed", 0);
    trt_session_destroy(s);
    return nullptr;
  }
  mbedtls_ssl_set_bio(&s->ssl, s, trt_bio_send, trt_bio_recv, nullptr);
  return s;
}

int trt_tls_handshake(trt_tls_session* s) {
  if (!s || !s->have_ssl) return TRT_TLS_ERR_CONFIG;
  if (s->established) return TRT_TLS_OK;
  if (!trt_tls_runtime_ready()) return TRT_TLS_ERR_ENTROPY;
  s->io_error = false;
  int ret = mbedtls_ssl_handshake(&s->ssl);
  if (ret == 0) {
    if (!s->is_server) {
      uint32_t flags = mbedtls_ssl_get_verify_result(&s->ssl);
      if (flags) {
        s->error = trt_map_verify_flags(flags);
        trt_fail_log("client peer certificate rejected", s->error);
        return s->error;
      }
    }
    s->established = true;
    s->error = TRT_TLS_OK;
    return TRT_TLS_OK;
  }
  if (ret == MBEDTLS_ERR_SSL_WANT_READ) return TRT_TLS_WANT_READ;
  if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) return TRT_TLS_WANT_WRITE;
  s->error = trt_map_ssl_error(s, ret);
  char line[160];
  snprintf(line, sizeof(line),
           "tls: handshake failed (%s, mbedtls=0x%x)",
           trt_tls_error_name(s->error), -ret);
  trt_core_log(line);
  return s->error;
}

int trt_tls_write(trt_tls_session* s, const void* buf, size_t len,
                  size_t* written) {
  if (written) *written = 0;
  if (!s || !s->established) return TRT_TLS_ERR_CONFIG;
  if (!buf && len) return TRT_TLS_ERR_CONFIG;
  if (len == 0) return TRT_TLS_OK;
  s->io_error = false;
  int ret = mbedtls_ssl_write(&s->ssl, (const unsigned char*)buf, len);
  if (ret > 0) {
    if (written) *written = (size_t)ret;
    return TRT_TLS_OK;
  }
  if (ret == MBEDTLS_ERR_SSL_WANT_READ) return TRT_TLS_WANT_READ;
  if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) return TRT_TLS_WANT_WRITE;
  s->error = trt_map_ssl_error(s, ret);
  return s->error;
}

int trt_tls_read(trt_tls_session* s, void* buf, size_t cap, size_t* got) {
  if (got) *got = 0;
  if (!s || !s->established) return TRT_TLS_ERR_CONFIG;
  if (!buf && cap) return TRT_TLS_ERR_CONFIG;
  if (cap == 0) return TRT_TLS_OK;
  s->io_error = false;
  int ret = mbedtls_ssl_read(&s->ssl, (unsigned char*)buf, cap);
  if (ret > 0) {
    if (got) *got = (size_t)ret;
    return TRT_TLS_OK;
  }
  if (ret == 0 || ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return TRT_TLS_OK;
  if (ret == MBEDTLS_ERR_SSL_WANT_READ) return TRT_TLS_WANT_READ;
  if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) return TRT_TLS_WANT_WRITE;
  s->error = trt_map_ssl_error(s, ret);
  return s->error;
}

int trt_tls_close_notify(trt_tls_session* s) {
  if (!s || !s->have_ssl) return TRT_TLS_ERR_CONFIG;
  if (!s->established) return TRT_TLS_OK;
  s->io_error = false;
  int ret = mbedtls_ssl_close_notify(&s->ssl);
  if (ret == 0) return TRT_TLS_OK;
  if (ret == MBEDTLS_ERR_SSL_WANT_READ) return TRT_TLS_WANT_READ;
  if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) return TRT_TLS_WANT_WRITE;
  s->error = trt_map_ssl_error(s, ret);
  return s->error;
}

void trt_tls_session_free(trt_tls_session* s) { trt_session_destroy(s); }

int trt_tls_session_error(const trt_tls_session* s) {
  return s ? s->error : TRT_TLS_ERR_CONFIG;
}

unsigned trt_tls_session_version(const trt_tls_session* s) {
  if (!s || !s->established) return 0;
  return (unsigned)mbedtls_ssl_get_version_number(&s->ssl);
}

const char* trt_tls_session_ciphersuite(const trt_tls_session* s) {
  if (!s || !s->established) return "";
  const char* name = mbedtls_ssl_get_ciphersuite(&s->ssl);
  return name ? name : "";
}

int trt_tls_session_peer_cert(const trt_tls_session* s,
                              const unsigned char** der, size_t* len) {
  if (der) *der = nullptr;
  if (len) *len = 0;
  if (!s || !s->established) return TRT_TLS_ERR_CONFIG;
  const mbedtls_x509_crt* peer = mbedtls_ssl_get_peer_cert(&s->ssl);
  if (!peer || !peer->raw.p || !peer->raw.len) return TRT_TLS_ERR_CERT_INVALID;
  if (der) *der = peer->raw.p;
  if (len) *len = peer->raw.len;
  return TRT_TLS_OK;
}

const char* trt_tls_error_name(int err) {
  switch (err) {
    case TRT_TLS_OK: return "ok";
    case TRT_TLS_WANT_READ: return "want-read";
    case TRT_TLS_WANT_WRITE: return "want-write";
    case TRT_TLS_ERR_CONFIG: return "config";
    case TRT_TLS_ERR_ENTROPY: return "entropy";
    case TRT_TLS_ERR_TRANSPORT: return "transport";
    case TRT_TLS_ERR_PROTOCOL: return "protocol";
    case TRT_TLS_ERR_CERT_EXPIRED: return "cert-expired";
    case TRT_TLS_ERR_CERT_UNKNOWN_ISSUER: return "cert-unknown-issuer";
    case TRT_TLS_ERR_HOSTNAME: return "hostname-mismatch";
    case TRT_TLS_ERR_CERT_INVALID: return "cert-invalid";
    case TRT_TLS_ERR_TAMPERED: return "tampered-record";
    case TRT_TLS_ERR_DATAGRAM_UNIMPLEMENTED: return "datagram-unimplemented";
    case TRT_TLS_ERR_NO_MEMORY: return "no-memory";
    default: return "unknown";
  }
}

int trt_tls_roots_count(void) {
  return trt_roots_ready() ? g_roots_count : 0;
}

int trt_tls_roots_der(int index, const unsigned char** der, size_t* len) {
  if (der) *der = nullptr;
  if (len) *len = 0;
  if (index < 0 || !trt_roots_ready()) return 0;
  int i = 0;
  for (const mbedtls_x509_crt* c = &g_roots; c; c = c->next, ++i) {
    if (i != index) continue;
    if (!c->raw.p || !c->raw.len) return 0;
    if (der) *der = c->raw.p;
    if (len) *len = c->raw.len;
    return 1;
  }
  return 0;
}

int trt_tls_roots_trusted(const unsigned char* der, size_t len) {
  if (!der || !len || !trt_roots_ready()) return 0;
  for (const mbedtls_x509_crt* c = &g_roots; c; c = c->next) {
    if (c->raw.p && c->raw.len == len && memcmp(c->raw.p, der, len) == 0)
      return 1;
  }
  return 0;
}

const char* trt_tls_roots_date(void) { return k_trt_ca_bundle_date; }

}  // extern "C"
