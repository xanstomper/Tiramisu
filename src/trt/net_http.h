// tiramisu/src/trt/net_http.h
// Minimal HTTP/1.1 client over real sockets, shared by the WinINet and
// WinHTTP bridges.
//
// Wine reference (structure only; the transport here is a compact blocking
// client, not a port of Wine's async state machines):
//   dlls/wininet/netconnection.c — connection + read/write + TLS hooks
//   dlls/winhttp/net.c           — socket + SSL session handling
//   dlls/wininet/utility.c       — URL crack / canonicalize logic
//   dlls/winhttp/url.c           — WinHttpCrackUrl / CreateUrl logic
// Pinned Wine commit: d5fc2b8f6306fa5f82a9c4a1f1c77255e3defd3a
// (wine-mirror/wine, Wine 12.0-rc1 era).
//
// HTTPS goes through the OS TLS stack: WinRT Windows.Web.Http on the
// UWP console host (Schannel-backed, certificate validation by the OS),
// WinHTTP on desktop Windows. The Linux test harness has no TLS stack
// and returns TRT_HTTP_E_TLS honestly. TLS responses are buffered whole
// (body in memory); plain HTTP streams over the socket as before.
//
// The transport uses the host socket API directly (#ifdef _WIN32 Winsock,
// else POSIX) — the same calls bridge_ws2.cpp's Windows half makes — so it
// works both on the console (UWP, internetClient + privateNetworkClientServer
// capabilities are declared in the manifest) and in the Linux test harness
// (loopback + real sockets).
#ifndef TIRAMISU_NET_HTTP_H
#define TIRAMISU_NET_HTTP_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// WinINet-style error codes returned by the transport.
#define TRT_HTTP_E_OK 0
#define TRT_HTTP_E_CANNOT_CONNECT 12029  // ERROR_INTERNET_CANNOT_CONNECT
#define TRT_HTTP_E_TIMEOUT 12002         // ERROR_INTERNET_TIMEOUT
#define TRT_HTTP_E_NAME_NOT_RESOLVED 12007  // ERROR_INTERNET_NAME_NOT_RESOLVED
#define TRT_HTTP_E_TLS 12057  // ERROR_INTERNET_SECURITY_CHANNEL_ERROR
#define TRT_HTTP_E_INVALID_URL 12005  // ERROR_INTERNET_UNRECOGNIZED_SCHEME
#define TRT_HTTP_E_NO_MEMORY 8        // ERROR_NOT_ENOUGH_MEMORY

// ---- URL parsing (shared by wininet + winhttp) ----
struct trt_url_parts {
  char scheme[16];   // "http" / "https" / "ftp" (lowercase)
  char host[256];
  u16 port;          // defaulted by scheme when absent
  char path[1024];   // always starts with '/' ("/" when absent)
  char user[128];
  char pass[128];
  int is_https;      // 1 when scheme is https
};

// Parse url into parts. Returns 0 on success, TRT_HTTP_E_INVALID_URL when
// the scheme is missing/unknown or the host is empty.
int trt_url_crack(const char* url, struct trt_url_parts* out);

// Normalise url (lowercase scheme+host, drop default port, resolve "." and
// ".." segments, percent-encode unsafe bytes). Returns 0 on success.
int trt_url_canonicalize(const char* url, char* out, u32 cap);

// Compose a URL from parts. Returns 0 on success.
int trt_url_create(const struct trt_url_parts* parts, char* out, u32 cap);

// ---- HTTP connection (streaming body reader) ----
struct trt_http_conn {
  intptr_t sock;  // host socket (SOCKET on Windows, fd on Linux); -1 closed
  int status;  // HTTP status code from the status line (0 when not yet read)
  char* headers;     // raw header block (no status line), NUL-terminated
  u32 headers_len;
  // body reader state
  int body_mode;       // 0 = content-length, 1 = chunked, 2 = close-delimited
  u64 body_remaining;  // content-length mode: bytes left
  u64 chunk_remaining; // chunked mode: bytes left in current chunk
  int chunk_done;      // chunked mode: final chunk seen
  char buf[8192];      // read-ahead buffer
  u32 buf_len, buf_pos;
  int eof;             // 1 when the body is fully consumed
  int err;             // last transport error (TRT_HTTP_E_*)
  // TLS path: whole response body buffered by the OS HTTP stack.
  char* tls_body;
  u64 tls_body_len;
  u64 tls_body_pos;
};

// Open a connection and send the full request text (request line + headers +
// blank line + optional body prefix). Reads the status line and headers.
// Returns NULL on failure (err_out gets the TRT_HTTP_E_* code); on success
// the caller reads the body with trt_http_read().
struct trt_http_conn* trt_http_open(const char* host, u16 port,
                                    const char* request, u32 req_len,
                                    u32 timeout_ms, int* err_out);
// use_tls=1: request target must be origin-form; host/port are the TLS
// endpoint (SNI + certificate name). Proxy CONNECT is not supported.
struct trt_http_conn* trt_http_open_tls(const char* host, u16 port, int use_tls,
                                        const char* request, u32 req_len,
                                        u32 timeout_ms, int* err_out);

// Read up to len body bytes. Returns 1 on success (*got may be 0 at EOF),
// 0 on transport error (use trt_http_last_error()).
int trt_http_read(struct trt_http_conn* c, char* buf, u32 len, u32* got);

// How many body bytes are already buffered and available without a recv().
u32 trt_http_available(struct trt_http_conn* c);

// Find a response header value by name (case-insensitive) and copy it into
// out (NUL-terminated). Returns 1 when found, 0 when absent. Does not modify
// the stored header block, so repeated lookups keep working.
int trt_http_header(struct trt_http_conn* c, const char* name, char* out,
                    u32 cap);

void trt_http_close(struct trt_http_conn* c);

// Last transport error for this thread (TRT_HTTP_E_*).
int trt_http_last_error(void);

// Raw socket access on an open connection (WebSocket upgrade path): read
// returns buffered-then-live bytes with no HTTP body interpretation; send
// writes bytes directly. Returns 1 on success, 0 on error/EOF.
int trt_http_read_raw(struct trt_http_conn* c, char* buf, u32 len, u32* got);
int trt_http_send_raw(struct trt_http_conn* c, const char* buf, u32 len);

// Quick TCP reachability probe: 1 when host:port accepts a connection
// within timeout_ms, 0 otherwise. Used by InternetGetConnectedState and
// InternetCheckConnection (real probe, not a constant).
int trt_net_probe(const char* host, u16 port, u32 timeout_ms);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_NET_HTTP_H
