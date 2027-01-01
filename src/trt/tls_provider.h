// tiramisu/src/trt/tls_provider.h
// Portable, fully verifying TLS 1.2/1.3 client + server backend backed by
// vendored Mbed TLS 3.6.8 with an OS-backed CSPRNG and the bundled Mozilla
// CA root set. Transport is supplied by the caller through non-blocking
// send/recv callbacks over memory buffers, so the provider never owns a
// socket and works identically on Xbox UWP and the Linux test harness.
//
// Security invariants:
//  - peer certificates are always verified (chain + validity + hostname/SNI)
//  - entropy comes from BCryptGenRandom (Win32/UWP) or getrandom(2) (Linux)
//    and fails closed if the OS RNG fails
//  - DTLS/datagram transport is NOT implemented (returns a named error)
#ifndef TIRAMISU_TLS_PROVIDER_H
#define TIRAMISU_TLS_PROVIDER_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Return codes from the provider API (positive = retryable, negative = error).
#define TRT_TLS_OK 0
#define TRT_TLS_WANT_READ 1
#define TRT_TLS_WANT_WRITE 2
#define TRT_TLS_ERR_CONFIG (-1)
#define TRT_TLS_ERR_ENTROPY (-2)
#define TRT_TLS_ERR_TRANSPORT (-3)
#define TRT_TLS_ERR_PROTOCOL (-4)
#define TRT_TLS_ERR_CERT_EXPIRED (-5)
#define TRT_TLS_ERR_CERT_UNKNOWN_ISSUER (-6)
#define TRT_TLS_ERR_HOSTNAME (-7)
#define TRT_TLS_ERR_CERT_INVALID (-8)
#define TRT_TLS_ERR_TAMPERED (-9)
#define TRT_TLS_ERR_DATAGRAM_UNIMPLEMENTED (-10)
#define TRT_TLS_ERR_NO_MEMORY (-11)

// I/O callback return sentinels (negative; positive values mean bytes moved).
#define TRT_TLS_IO_WANT_READ (-1000)
#define TRT_TLS_IO_WANT_WRITE (-1001)
#define TRT_TLS_IO_ERROR (-1002)

// recv: >0 bytes read, 0 clean EOF, TRT_TLS_IO_WANT_READ when no bytes are
//       available yet, other negative on transport error.
// send: >=0 bytes accepted (partial allowed), TRT_TLS_IO_WANT_WRITE when the
//       transport cannot accept bytes now, other negative on error.
typedef struct trt_tls_io {
  void* ctx;
  int (*recv)(void* ctx, unsigned char* buf, size_t len);
  int (*send)(void* ctx, const unsigned char* buf, size_t len);
} trt_tls_io;

typedef struct trt_tls_options {
  // 0 = provider default. Values are TLS wire versions: 0x0303 (TLS 1.2),
  // 0x0304 (TLS 1.3). Requesting DTLS fails with the named error.
  unsigned min_version;
  unsigned max_version;
  // Optional PEM root override for tests/private CAs. NULL = bundled roots.
  // An explicit empty string means "no roots" (verification still required).
  const char* ca_pem;
  size_t ca_pem_len;  // 0 = NUL-terminated ca_pem
  // Optional DER root list (takes precedence over ca_pem). Used by the
  // Schannel SSPI bridge when SCHANNEL_CRED.hRootStore is supplied.
  const unsigned char* const* ca_der;
  const size_t* ca_der_len;
  size_t ca_der_count;
} trt_tls_options;

typedef struct trt_tls_session trt_tls_session;

// Client session: hostname is both SNI and the required certificate name.
// Returns NULL with a logged reason on configuration failure.
trt_tls_session* trt_tls_client_new(const trt_tls_io* io,
                                    const char* hostname,
                                    const trt_tls_options* opts);
// Server session: cert_pem (leaf + optional chain) and key_pem (unencrypted
// PKCS#8/RSA/EC key). Client certificates are not requested.
trt_tls_session* trt_tls_server_new(const trt_tls_io* io,
                                    const char* cert_pem,
                                    const char* key_pem,
                                    const trt_tls_options* opts);

// Drive the handshake. Returns TRT_TLS_OK when established,
// TRT_TLS_WANT_READ/WRITE when more transport data is needed, or a negative
// TRT_TLS_ERR_* code. Once TRT_TLS_OK is returned the session is established.
int trt_tls_handshake(trt_tls_session* s);
int trt_tls_write(trt_tls_session* s, const void* buf, size_t len,
                  size_t* written);
int trt_tls_read(trt_tls_session* s, void* buf, size_t cap, size_t* got);
int trt_tls_close_notify(trt_tls_session* s);
void trt_tls_session_free(trt_tls_session* s);

int trt_tls_session_error(const trt_tls_session* s);
unsigned trt_tls_session_version(const trt_tls_session* s);
const char* trt_tls_session_ciphersuite(const trt_tls_session* s);
// Peer leaf certificate DER (owned by the session, valid until free).
int trt_tls_session_peer_cert(const trt_tls_session* s,
                              const unsigned char** der, size_t* len);
const char* trt_tls_error_name(int err);

// Bundled trust roots (Mozilla CA extract, same set as crypt32 ROOT store).
int trt_tls_roots_count(void);
int trt_tls_roots_der(int index, const unsigned char** der, size_t* len);
int trt_tls_roots_trusted(const unsigned char* der, size_t len);
const char* trt_tls_roots_date(void);

// Stream framing constants shared with the Schannel SSPI bridge.
#define TRT_TLS_STREAM_HEADER_SIZE 5
#define TRT_TLS_STREAM_MAX_TRAILER 64
#define TRT_TLS_STREAM_MAX_MESSAGE 16384
#define TRT_TLS_MAX_TOKEN 18432

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_TLS_PROVIDER_H
