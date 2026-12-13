// tiramisu/src/trt/bridge_winhttp.cpp
// WinHTTP bridge (winhttp.dll). Real HTTP over the shared transport
// (src/trt/net_http.cpp), mirroring the WinINet bridge's design. Wine
// reference (structure + URL/auth semantics only): dlls/winhttp/session.c,
// dlls/winhttp/request.c, dlls/winhttp/url.c, dlls/winhttp/cookie.c,
// dlls/winhttp/websocket.c. Pinned Wine commit:
// d5fc2b8f6306fa5f82a9c4a1f1c77255e3defd3a.
//
// What is real: plain HTTP/1.1 (content-length + chunked + close-delimited),
// URL crack/create, Basic auth, proxy (named proxy), timeouts, status codes,
// raw-header queries, WebSocket framing (RFC 6455 client frames, masked),
// WinHttpGetProxyForUrl (direct when no proxy is configured),
// WinHttpCheckPlatform (TRUE), WinHttpTimeFrom/ToSystemTime (RFC 1123).
// HTTPS uses the OS TLS stack (net_http); secure+proxy CONNECT is
// ERROR_WINHTTP_SECURE_CHANNEL_ERROR (12157), named.
// — no TLS wired yet; auto-proxy detection returns an honest error;
// async status callbacks are stored and returned but never fired (the bridge
// has no guest-callback invocation path).
//
// Handle records use tag 0x48 ('H'): handle = 0x48000000 | index.
#include "bridge_winhttp.h"
#include "net_http.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
constexpr u32 k_err_cannot_connect = 12029;  // ERROR_WINHTTP_CANNOT_CONNECT
constexpr u32 k_err_invalid_handle = 6;
constexpr u32 k_err_invalid_parameter = 87;
constexpr u32 k_err_insufficient_buffer = 122;
constexpr u32 k_err_invalid_option = 12009;
constexpr u32 k_err_header_not_found = 12150;
constexpr u32 k_err_incorrect_handle_state = 12019;
constexpr u32 k_err_tls = 12157;  // ERROR_WINHTTP_SECURE_CHANNEL_ERROR
constexpr u32 k_err_not_supported = 50;

// WinHTTP option codes.
constexpr u32 k_opt_connect_timeout = 3;
constexpr u32 k_opt_send_timeout = 5;
constexpr u32 k_opt_receive_timeout = 6;
constexpr u32 k_opt_user_agent = 41;
constexpr u32 k_opt_proxy = 38;
constexpr u32 k_opt_username = 0x1000;
constexpr u32 k_opt_password = 0x1001;

// WinHTTP query levels (subset).
constexpr u32 k_qry_status_code = 19;
constexpr u32 k_qry_status_text = 20;
constexpr u32 k_qry_content_length = 5;
constexpr u32 k_qry_content_type = 1;
constexpr u32 k_qry_raw_headers = 22;
constexpr u32 k_qry_raw_headers_crlf = 23;
constexpr u32 k_qry_flag_number = 0x20000000u;
constexpr u32 k_qry_flag_request_headers = 0x80000000u;

// WebSocket buffer types (WINHTTP_WEB_SOCKET_*_BUFFER_TYPE).
constexpr u32 k_ws_binary_message = 0;
constexpr u32 k_ws_binary_fragment = 1;
constexpr u32 k_ws_utf8_message = 2;
constexpr u32 k_ws_utf8_fragment = 3;
constexpr u32 k_ws_close = 4;
constexpr u32 k_ws_ping = 5;
constexpr u32 k_ws_pong = 6;

// ---- handle records (tag 0x48) ----
struct http_rec {
  u32 tag;  // 0x48 when allocated
  u32 kind;  // 0=session 1=connect 2=request 3=websocket
  // session (kind 0)
  char agent[128];
  u32 access_type;  // 0=DEFAULT_PROXY 1=DIRECT 3=NAMED_PROXY
  char proxy[256];
  u16 proxy_port;
  u32 resolve_timeout_ms;
  u32 connect_timeout_ms;
  u32 send_timeout_ms;
  u32 recv_timeout_ms;
  void* status_cb;
  uintptr_t status_ctx;
  // connect (kind 1)
  char server[256];
  u16 port;
  void* parent;  // connect->session, request->connect, ws->request
  // request (kind 2)
  char verb[32];
  char object[1024];
  char version[16];
  char referrer[256];
  u32 flags;
  char headers[2048];
  char* body;
  u32 body_len;
  u32 body_cap;
  struct trt_http_conn* conn;
  int status;
  int sent;
  int secure;
  char auth_user[128];
  char auth_pass[128];
  int auth_basic;  // 1 when Basic credentials are set
  // websocket (kind 3)
  u16 close_code;
  char close_reason[128];
  int ws_closed;
};
http_rec g_http[32];
u32 g_http_lasterr = 0;

void http_seterr(u32 e) {
  g_http_lasterr = e;
  typedef void(TRT_GUEST_ABI * SetLastErrorFn)(u32);
  static SetLastErrorFn fn = nullptr;
  static int looked_up = 0;
  if (!looked_up) {
    fn = (SetLastErrorFn)trt_resolve_module(nullptr, "kernel32.dll",
                                            "SetLastError", 0);
    looked_up = 1;
  }
  if (fn) fn(e);
}

void* http_alloc(u32 kind) {
  for (u32 i = 0; i < 32; ++i) {
    if (g_http[i].tag == 0) {
      memset(&g_http[i], 0, sizeof(g_http[i]));
      g_http[i].tag = 0x48u;
      g_http[i].kind = kind;
      g_http[i].connect_timeout_ms = 10000;
      g_http[i].send_timeout_ms = 30000;
      g_http[i].recv_timeout_ms = 30000;
      return (void*)(uintptr_t)(0x48000000u | i);
    }
  }
  return nullptr;
}

http_rec* http_rec_of(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  if ((v >> 24) != 0x48u || (v & 0xFFFFFFu) >= 32) return nullptr;
  http_rec* r = &g_http[v & 0xFFFFFFu];
  return r->tag == 0x48u ? r : nullptr;
}

bool http_valid(void* h) { return http_rec_of(h) != nullptr; }

void http_free(void* h) {
  http_rec* r = http_rec_of(h);
  if (!r) return;
  if (r->conn) trt_http_close(r->conn);
  free(r->body);
  r->tag = 0;
}

namespace winhttplog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) winhttplog::line(s_)

void w2a(const u16* in, char* out, u32 cap) {
  u32 o = 0;
  if (in)
    for (; in[o] && o + 1 < cap; ++o) out[o] = (char)in[o];
  out[o] = 0;
}

void a2w(const char* in, u16* out, u32 cap) {
  u32 o = 0;
  if (in)
    for (; in[o] && o + 1 < cap; ++o) out[o] = (u16)(unsigned char)in[o];
  out[o] = 0;
}

// Base64 (for Basic auth). Returns the encoded length.
u32 b64_encode(const char* in, u32 in_len, char* out, u32 cap) {
  static const char* k_b64 =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  u32 o = 0;
  for (u32 i = 0; i < in_len; i += 3) {
    u32 n = in_len - i;
    u32 v = (u32)(unsigned char)in[i] << 16;
    if (n > 1) v |= (u32)(unsigned char)in[i + 1] << 8;
    if (n > 2) v |= (u32)(unsigned char)in[i + 2];
    if (o + 4 >= cap) break;
    out[o++] = k_b64[(v >> 18) & 63];
    out[o++] = k_b64[(v >> 12) & 63];
    out[o++] = n > 1 ? k_b64[(v >> 6) & 63] : '=';
    out[o++] = n > 2 ? k_b64[v & 63] : '=';
  }
  out[o] = 0;
  return o;
}

// Simple xorshift PRNG for WebSocket mask keys (not cryptographic; a mask
// key only needs to be unpredictable to intermediaries).
u32 ws_rand(void) {
  static u32 s = 0;
  if (!s) s = 0x9E3779B9u ^ (u32)(uintptr_t)&s;
  s ^= s << 13;
  s ^= s >> 17;
  s ^= s << 5;
  return s;
}

int body_append(http_rec* req, const void* data, u32 len) {
  if (!req || !data || len == 0) return 1;
  if (req->body_len + len > req->body_cap) {
    u32 ncap = req->body_cap ? req->body_cap * 2 : 4096;
    while (ncap < req->body_len + len) ncap *= 2;
    char* nb = (char*)realloc(req->body, ncap);
    if (!nb) return 0;
    req->body = nb;
    req->body_cap = ncap;
  }
  memcpy(req->body + req->body_len, data, len);
  req->body_len += len;
  return 1;
}

// ---- request send (shared by SendRequest, ReceiveResponse, ReadData) ----
int do_send(http_rec* req) {
  if (!req || req->sent) return req && req->conn ? 1 : 0;
  http_rec* parent = http_rec_of(req->parent);
  http_rec* session = parent ? http_rec_of(parent->parent) : nullptr;
  const char* host = req->server;
  u16 port = req->port;
  int use_proxy = 0;
  if (session && session->access_type == 3 && session->proxy[0]) {
    host = session->proxy;
    port = session->proxy_port ? session->proxy_port : 8080;
    use_proxy = 1;
  }
  char reqbuf[8192];
  char target[1280];
  if (use_proxy) {
    if (req->port != 80)
      snprintf(target, sizeof(target), "http://%s:%u%s", req->server,
               req->port, req->object);
    else
      snprintf(target, sizeof(target), "http://%s%s", req->server,
               req->object);
  } else {
    snprintf(target, sizeof(target), "%s", req->object);
  }
  const char* agent =
      (session && session->agent[0]) ? session->agent : "Tiramisu";
  u32 w = 0;
  w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "%s %s %s\r\n",
                     req->verb[0] ? req->verb : "GET", target,
                     req->version[0] ? req->version : "HTTP/1.1");
  if (req->port != 80 && req->port != 443)
    w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "Host: %s:%u\r\n",
                       req->server, req->port);
  else
    w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "Host: %s\r\n",
                       req->server);
  w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "User-Agent: %s\r\n",
                     agent);
  w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "Accept: */*\r\n");
  if (req->referrer[0])
    w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "Referer: %s\r\n",
                       req->referrer);
  w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "Connection: close\r\n");
  if (req->headers[0])
    w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "%s\r\n", req->headers);
  if (req->auth_basic && req->auth_user[0]) {
    char creds[256], enc[384];
    snprintf(creds, sizeof(creds), "%s:%s", req->auth_user, req->auth_pass);
    b64_encode(creds, (u32)strlen(creds), enc, sizeof(enc));
    w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w,
                       "Authorization: Basic %s\r\n", enc);
  }
  if (req->body_len > 0)
    w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w,
                       "Content-Length: %u\r\n", req->body_len);
  w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "\r\n");
  if (req->body_len > 0) {
    if (w + req->body_len >= sizeof(reqbuf)) {
      http_seterr(k_err_cannot_connect);
      return 0;
    }
    memcpy(reqbuf + w, req->body, req->body_len);
    w += req->body_len;
  }
  u32 timeout = session ? session->recv_timeout_ms : 30000;
  int terr = 0;
  if (req->secure && use_proxy) {
    http_seterr(k_err_tls);
    log_line("winhttp: HTTPS via named proxy -> FALSE (12157: proxy CONNECT "
             "not supported)");
    return 0;
  }
  struct trt_http_conn* c = trt_http_open_tls(
      host, port, req->secure, reqbuf, w, timeout, &terr);
  if (!c) {
    http_seterr((u32)terr);
    char line[256];
    snprintf(line, sizeof(line),
             "winhttp: WinHttpSendRequest %s %s -> FALSE (transport %d)",
             req->verb, req->object, terr);
    log_line(line);
    return 0;
  }
  req->conn = c;
  req->status = c->status;
  req->sent = 1;
  http_seterr(0);
  return 1;
}

// Weekday from a civil date (Zeller's congruence): 0=Sunday.
int weekday_from_date(int y, int m, int d) {
  if (m < 3) {
    m += 12;
    --y;
  }
  int k = y % 100;
  int j = y / 100;
  int h = (d + (13 * (m + 1)) / 5 + k + k / 4 + j / 4 + 5 * j) % 7;
  return (h + 6) % 7;
}

// Read exactly len bytes from a WebSocket connection (raw reads may be short).
int ws_read_exact(http_rec* ws, char* buf, u32 len) {
  u32 got = 0;
  while (got < len) {
    u32 n = 0;
    if (!trt_http_read_raw(ws->conn, buf + got, len - got, &n)) return 0;
    got += n;
  }
  return 1;
}

// Send one WebSocket frame (client frames are always masked).
int ws_send_frame(http_rec* ws, u8 opcode, int fin, const char* payload,
                  u32 payload_len) {
  if (!ws || !ws->conn || ws->ws_closed) return 0;
  char hdr[14];
  u32 hlen = 0;
  hdr[hlen++] = (char)((fin ? 0x80 : 0) | (opcode & 0x0F));
  u32 mask = ws_rand();
  if (payload_len < 126) {
    hdr[hlen++] = (char)(0x80 | payload_len);
  } else if (payload_len <= 0xFFFF) {
    hdr[hlen++] = (char)(0x80 | 126);
    hdr[hlen++] = (char)((payload_len >> 8) & 0xFF);
    hdr[hlen++] = (char)(payload_len & 0xFF);
  } else {
    hdr[hlen++] = (char)(0x80 | 127);
    for (int i = 7; i >= 0; --i)
      hdr[hlen++] = (char)((payload_len >> (i * 8)) & 0xFF);
  }
  hdr[hlen++] = (char)((mask >> 24) & 0xFF);
  hdr[hlen++] = (char)((mask >> 16) & 0xFF);
  hdr[hlen++] = (char)((mask >> 8) & 0xFF);
  hdr[hlen++] = (char)(mask & 0xFF);
  if (!trt_http_send_raw(ws->conn, hdr, hlen)) return 0;
  if (payload_len > 0) {
    // Mask the payload in chunks.
    char chunk[1024];
    u32 off = 0;
    unsigned char mask_bytes[4] = {(unsigned char)((mask >> 24) & 0xFF),
                                   (unsigned char)((mask >> 16) & 0xFF),
                                   (unsigned char)((mask >> 8) & 0xFF),
                                   (unsigned char)(mask & 0xFF)};
    while (off < payload_len) {
      u32 take = payload_len - off;
      if (take > sizeof(chunk)) take = sizeof(chunk);
      for (u32 i = 0; i < take; ++i)
        chunk[i] = payload[off + i] ^ mask_bytes[(off + i) & 3];
      if (!trt_http_send_raw(ws->conn, chunk, take)) return 0;
      off += take;
    }
  }
  return 1;
}

}  // namespace

extern "C" {

void* TRT_GUEST_ABI winhttp_WinHttpOpen(const u16* agent, u32 access,
                                        const u16* proxy, const u16* bypass,
                                        u32 flags) {
  (void)bypass;
  (void)flags;
  char agent8[128], proxy8[256];
  w2a(agent, agent8, sizeof(agent8));
  w2a(proxy, proxy8, sizeof(proxy8));
  void* h = http_alloc(0);
  if (!h) {
    http_seterr(k_err_invalid_parameter);
    return nullptr;
  }
  http_rec* r = http_rec_of(h);
  snprintf(r->agent, sizeof(r->agent), "%s", agent8);
  r->access_type = access;  // 0=DEFAULT_PROXY 1=DIRECT 3=NAMED_PROXY
  if (proxy8[0]) {
    const char* colon = strrchr(proxy8, ':');
    if (colon && strchr(colon + 1, '.') == nullptr) {
      size_t plen = (size_t)(colon - proxy8);
      if (plen >= sizeof(r->proxy)) plen = sizeof(r->proxy) - 1;
      memcpy(r->proxy, proxy8, plen);
      r->proxy[plen] = 0;
      r->proxy_port = (u16)atoi(colon + 1);
    } else {
      snprintf(r->proxy, sizeof(r->proxy), "%s", proxy8);
    }
  }
  http_seterr(0);
  return h;
}

void* TRT_GUEST_ABI winhttp_WinHttpConnect(void* session, const u16* server,
                                           u16 port, u32 reserved) {
  (void)reserved;
  char server8[256];
  w2a(server, server8, sizeof(server8));
  http_rec* parent = http_rec_of(session);
  if (!parent || parent->kind != 0) {
    http_seterr(k_err_invalid_handle);
    return nullptr;
  }
  void* c = http_alloc(1);
  if (!c) {
    http_seterr(k_err_invalid_parameter);
    return nullptr;
  }
  http_rec* r = http_rec_of(c);
  snprintf(r->server, sizeof(r->server), "%s", server8);
  r->port = port;
  r->parent = session;
  http_seterr(0);
  return c;
}

void* TRT_GUEST_ABI winhttp_WinHttpOpenRequest(void* conn, const u16* verb,
                                               const u16* object,
                                               const u16* version,
                                               const u16* referrer,
                                               const u16** accept, u32 flags) {
  (void)accept;
  char verb8[32], obj8[1024], ver8[16], ref8[256];
  w2a(verb, verb8, sizeof(verb8));
  w2a(object, obj8, sizeof(obj8));
  w2a(version, ver8, sizeof(ver8));
  w2a(referrer, ref8, sizeof(ref8));
  http_rec* parent = http_rec_of(conn);
  if (!parent || parent->kind != 1) {
    http_seterr(k_err_invalid_handle);
    return nullptr;
  }
  void* r = http_alloc(2);
  if (!r) {
    http_seterr(k_err_invalid_parameter);
    return nullptr;
  }
  http_rec* rec = http_rec_of(r);
  snprintf(rec->verb, sizeof(rec->verb), "%s", verb8[0] ? verb8 : "GET");
  snprintf(rec->object, sizeof(rec->object), "%s", obj8[0] ? obj8 : "/");
  snprintf(rec->version, sizeof(rec->version), "%s",
           ver8[0] ? ver8 : "HTTP/1.1");
  snprintf(rec->referrer, sizeof(rec->referrer), "%s", ref8);
  snprintf(rec->server, sizeof(rec->server), "%s", parent->server);
  rec->port = parent->port;
  rec->parent = conn;
  rec->flags = flags;
  rec->secure = (flags & 0x00800000u) != 0;  // WINHTTP_FLAG_SECURE
  http_seterr(0);
  return r;
}

int TRT_GUEST_ABI winhttp_WinHttpAddRequestHeaders(void* req,
                                                   const u16* headers,
                                                   u32 hdr_len, u32 modifiers) {
  (void)modifiers;
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (r->sent) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  if (!headers) return 1;
  char headers8[2048];
  w2a(headers, headers8, sizeof(headers8));
  u32 len = hdr_len == 0xFFFFFFFFu ? (u32)strlen(headers8) : hdr_len;
  if (len > sizeof(headers8) - 1) len = (u32)strlen(headers8);
  while (len > 0 && headers8[len - 1] == '\n') --len;
  if (len > 0 && headers8[len - 1] == '\r') --len;
  u32 cur = (u32)strlen(r->headers);
  if (cur + len + 3 > sizeof(r->headers)) {
    http_seterr(k_err_insufficient_buffer);
    return 0;
  }
  if (cur > 0) {
    r->headers[cur++] = '\r';
    r->headers[cur++] = '\n';
  }
  memcpy(r->headers + cur, headers8, len);
  r->headers[cur + len] = 0;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpSendRequest(void* req, const u16* headers,
                                             u32 hdr_len, void* optional,
                                             u32 opt_len, u32 total_len,
                                             uintptr_t ctx) {
  (void)total_len;
  (void)ctx;
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (headers && hdr_len > 0)
    if (!winhttp_WinHttpAddRequestHeaders(req, headers, hdr_len, 0)) return 0;
  if (optional && opt_len > 0)
    if (!body_append(r, optional, opt_len)) {
      http_seterr(k_err_cannot_connect);
      return 0;
    }
  // If total_len exceeds the optional data, the rest arrives via
  // WinHttpWriteData — but only when the caller actually writes it; a
  // request whose body is fully supplied here goes out immediately.
  if (total_len > opt_len) {
    http_seterr(0);
    return 1;  // deferred: WinHttpWriteData + WinHttpReceiveResponse
  }
  return do_send(r) ? 1 : 0;
}

int TRT_GUEST_ABI winhttp_WinHttpWriteData(void* req, const void* buf,
                                           u32 len, u32* written) {
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (r->sent) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  if (!body_append(r, buf, len)) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  if (written) *written = len;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpReceiveResponse(void* req, void* reserved) {
  (void)reserved;
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (r->sent) return 1;  // response headers already read by do_send
  return do_send(r) ? 1 : 0;
}

int TRT_GUEST_ABI winhttp_WinHttpReadData(void* req, void* buf, u32 len,
                                          u32* read) {
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (!r->sent && !do_send(r)) return 0;
  if (!r->conn) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  u32 got = 0;
  if (!trt_http_read(r->conn, (char*)buf, len, &got)) {
    http_seterr((u32)trt_http_last_error());
    return 0;
  }
  if (read) *read = got;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpQueryDataAvailable(void* req, u32* avail) {
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (!r->sent && !do_send(r)) return 0;
  if (!r->conn) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  if (avail) *avail = trt_http_available(r->conn);
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpQueryHeaders(void* req, u32 level,
                                              const u16* name, void* buf,
                                              u32* len, u32* idx) {
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (!r->sent && !do_send(r)) return 0;
  if (!r->conn) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  u32 query = level & 0xFFFFu;
  int want_number = (level & k_qry_flag_number) != 0;
  int want_req_headers = (level & k_qry_flag_request_headers) != 0;
  if (idx && *idx != 0) {
    http_seterr(k_err_header_not_found);
    return 0;
  }
  char val[4096];
  val[0] = 0;
  u32 num = 0;
  int is_num = 0;
  if (want_req_headers) {
    snprintf(val, sizeof(val), "%s", r->headers);
  } else if (name) {
    // Named header query.
    char name8[128];
    w2a(name, name8, sizeof(name8));
    if (!trt_http_header(r->conn, name8, val, sizeof(val))) {
      http_seterr(k_err_header_not_found);
      return 0;
    }
    if (strcmp(name8, "Content-Length") == 0) {
      num = (u32)strtoul(val, nullptr, 10);
      is_num = 1;
    }
  } else if (query == k_qry_status_code) {
    num = (u32)r->status;
    is_num = 1;
    snprintf(val, sizeof(val), "%u", num);
  } else if (query == k_qry_status_text) {
    const char* t = "OK";
    switch (r->status) {
      case 200: t = "OK"; break;
      case 201: t = "Created"; break;
      case 204: t = "No Content"; break;
      case 301: t = "Moved Permanently"; break;
      case 302: t = "Found"; break;
      case 304: t = "Not Modified"; break;
      case 400: t = "Bad Request"; break;
      case 401: t = "Unauthorized"; break;
      case 403: t = "Forbidden"; break;
      case 404: t = "Not Found"; break;
      case 500: t = "Internal Server Error"; break;
      case 503: t = "Service Unavailable"; break;
      default: t = "OK"; break;
    }
    snprintf(val, sizeof(val), "%s", t);
  } else if (query == k_qry_content_length) {
    char cl[64] = {0};
    if (trt_http_header(r->conn, "Content-Length", cl, sizeof(cl))) {
      num = (u32)strtoul(cl, nullptr, 10);
      is_num = 1;
      snprintf(val, sizeof(val), "%s", cl);
    } else {
      http_seterr(k_err_header_not_found);
      return 0;
    }
  } else if (query == k_qry_content_type) {
    char ct[256] = {0};
    if (trt_http_header(r->conn, "Content-Type", ct, sizeof(ct)))
      snprintf(val, sizeof(val), "%s", ct);
    else {
      http_seterr(k_err_header_not_found);
      return 0;
    }
  } else if (query == k_qry_raw_headers || query == k_qry_raw_headers_crlf) {
    snprintf(val, sizeof(val), "HTTP/1.1 %d\r\n%s", r->status,
             r->conn->headers ? r->conn->headers : "");
  } else {
    http_seterr(k_err_header_not_found);
    return 0;
  }
  if (want_number && is_num) {
    if (!buf || !len || *len < 4) {
      if (len) *len = 4;
      http_seterr(k_err_insufficient_buffer);
      return 0;
    }
    *(u32*)buf = num;
    *len = 4;
    http_seterr(0);
    return 1;
  }
  // Wide-char output: convert the UTF-8 value to UTF-16.
  u32 need_chars = (u32)strlen(val) + 1;
  if (!buf || !len || *len < need_chars * 2) {
    if (len) *len = need_chars * 2;
    http_seterr(k_err_insufficient_buffer);
    return 0;
  }
  a2w(val, (u16*)buf, need_chars);
  *len = (need_chars - 1) * 2;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpSetOption(void* h, u32 option, void* buf,
                                           u32 len) {
  http_rec* r = http_rec_of(h);
  if (!r || !buf) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  switch (option) {
    case k_opt_connect_timeout:
      if (len < 4) break;
      r->connect_timeout_ms = *(u32*)buf;
      http_seterr(0);
      return 1;
    case k_opt_send_timeout:
      if (len < 4) break;
      r->send_timeout_ms = *(u32*)buf;
      http_seterr(0);
      return 1;
    case k_opt_receive_timeout:
      if (len < 4) break;
      r->recv_timeout_ms = *(u32*)buf;
      http_seterr(0);
      return 1;
    case k_opt_user_agent:
      if (r->kind != 0) break;
      w2a((const u16*)buf, r->agent, sizeof(r->agent));
      http_seterr(0);
      return 1;
    case k_opt_username:
      w2a((const u16*)buf, r->auth_user, sizeof(r->auth_user));
      r->auth_basic = 1;
      http_seterr(0);
      return 1;
    case k_opt_password:
      w2a((const u16*)buf, r->auth_pass, sizeof(r->auth_pass));
      r->auth_basic = 1;
      http_seterr(0);
      return 1;
    case k_opt_proxy: {
      // WINHTTP_PROXY_INFO: dwAccessType, lpszProxy, lpszProxyBypass
      struct proxy_info {
        u32 access;
        const u16* proxy;
        const u16* bypass;
      };
      struct proxy_info* pi = (struct proxy_info*)buf;
      r->access_type = pi->access;
      if (pi->proxy) {
        char proxy8[256];
        w2a(pi->proxy, proxy8, sizeof(proxy8));
        const char* colon = strrchr(proxy8, ':');
        if (colon && strchr(colon + 1, '.') == nullptr) {
          size_t plen = (size_t)(colon - proxy8);
          if (plen >= sizeof(r->proxy)) plen = sizeof(r->proxy) - 1;
          memcpy(r->proxy, proxy8, plen);
          r->proxy[plen] = 0;
          r->proxy_port = (u16)atoi(colon + 1);
        } else {
          snprintf(r->proxy, sizeof(r->proxy), "%s", proxy8);
        }
      }
      http_seterr(0);
      return 1;
    }
    default:
      break;
  }
  http_seterr(k_err_invalid_option);
  return 0;
}

int TRT_GUEST_ABI winhttp_WinHttpQueryOption(void* h, u32 option, void* buf,
                                             u32* len) {
  http_rec* r = http_rec_of(h);
  if (!r || !len) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  u32 num = 0;
  const char* str = nullptr;
  int is_num = 0;
  switch (option) {
    case k_opt_connect_timeout:
      num = r->connect_timeout_ms;
      is_num = 1;
      break;
    case k_opt_send_timeout:
      num = r->send_timeout_ms;
      is_num = 1;
      break;
    case k_opt_receive_timeout:
      num = r->recv_timeout_ms;
      is_num = 1;
      break;
    case k_opt_user_agent:
      str = r->agent;
      break;
    case k_opt_username:
      str = r->auth_user;
      break;
    case k_opt_password:
      str = r->auth_pass;
      break;
    default:
      http_seterr(k_err_invalid_option);
      return 0;
  }
  if (is_num) {
    if (!buf || *len < 4) {
      *len = 4;
      http_seterr(k_err_insufficient_buffer);
      return 0;
    }
    *(u32*)buf = num;
    *len = 4;
    http_seterr(0);
    return 1;
  }
  u32 need_chars = (u32)strlen(str) + 1;
  if (!buf || *len < need_chars * 2) {
    *len = need_chars * 2;
    http_seterr(k_err_insufficient_buffer);
    return 0;
  }
  a2w(str, (u16*)buf, need_chars);
  *len = (need_chars - 1) * 2;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpSetTimeouts(void* h, int resolve, int connect,
                                             int send, int receive) {
  http_rec* r = http_rec_of(h);
  if (!r) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (resolve >= 0) r->resolve_timeout_ms = (u32)resolve;
  if (connect >= 0) r->connect_timeout_ms = (u32)connect;
  if (send >= 0) r->send_timeout_ms = (u32)send;
  if (receive >= 0) r->recv_timeout_ms = (u32)receive;
  http_seterr(0);
  return 1;
}

u32 TRT_GUEST_ABI winhttp_WinHttpSetStatusCallback(void* h, void* cb,
                                                   u32 flags,
                                                   uintptr_t reserved) {
  (void)flags;
  (void)reserved;
  http_rec* r = http_rec_of(h);
  if (!r) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  u32 prev = (u32)(uintptr_t)r->status_cb;
  r->status_cb = cb;
  // Stored, never fired: the bridge has no guest-callback invocation path.
  http_seterr(0);
  return prev;
}

int TRT_GUEST_ABI winhttp_WinHttpCloseHandle(void* h) {
  if (!http_valid(h)) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  http_free(h);
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpCheckPlatform(void) {
  http_seterr(0);
  return 1;
}

// URL_COMPONENTS (WinHTTP, same 104-byte layout as WinINet's).
struct url_comp {
  u32 dwStructSize;
  u16* lpszScheme;
  u32 dwSchemeLength;
  u32 nScheme;
  u16* lpszHostName;
  u32 dwHostNameLength;
  u16 nPort;
  u16 _pad0;
  u16* lpszUserName;
  u32 dwUserNameLength;
  u16* lpszPassword;
  u32 dwPasswordLength;
  u16* lpszUrlPath;
  u32 dwUrlPathLength;
  u16* lpszExtraInfo;
  u32 dwExtraInfoLength;
};

u32 scheme_to_enum(const char* scheme) {
  if (!scheme) return 0;
  if (strcmp(scheme, "ftp") == 0) return 1;
  if (strcmp(scheme, "gopher") == 0) return 2;
  if (strcmp(scheme, "http") == 0) return 3;
  if (strcmp(scheme, "https") == 0) return 4;
  if (strcmp(scheme, "file") == 0) return 5;
  return 0;
}

int TRT_GUEST_ABI winhttp_WinHttpCrackUrl(const u16* url, u32 len, u32 flags,
                                          void* comp) {
  (void)len;
  (void)flags;
  char url8[1024];
  w2a(url, url8, sizeof(url8));
  if (!url || !comp) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  struct trt_url_parts p;
  if (trt_url_crack(url8, &p) != TRT_HTTP_E_OK) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  struct url_comp* c = (struct url_comp*)comp;
  if (!c || c->dwStructSize < sizeof(*c)) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  char path[1024], extra[1024];
  const char* q = strchr(p.path, '?');
  if (q) {
    size_t plen = (size_t)(q - p.path);
    if (plen >= sizeof(path)) plen = sizeof(path) - 1;
    memcpy(path, p.path, plen);
    path[plen] = 0;
    snprintf(extra, sizeof(extra), "%s", q);
  } else {
    snprintf(path, sizeof(path), "%s", p.path);
    extra[0] = 0;
  }
  struct {
    u16* buf;
    u32 len;
    const char* val;
    u32* outlen;
  } fields[6] = {
      {c->lpszScheme, c->dwSchemeLength, p.scheme, &c->dwSchemeLength},
      {c->lpszHostName, c->dwHostNameLength, p.host, &c->dwHostNameLength},
      {c->lpszUserName, c->dwUserNameLength, p.user, &c->dwUserNameLength},
      {c->lpszPassword, c->dwPasswordLength, p.pass, &c->dwPasswordLength},
      {c->lpszUrlPath, c->dwUrlPathLength, path, &c->dwUrlPathLength},
      {c->lpszExtraInfo, c->dwExtraInfoLength, extra, &c->dwExtraInfoLength},
  };
  for (int i = 0; i < 6; ++i) {
    u32 need = (u32)strlen(fields[i].val) + 1;
    if (!fields[i].buf) {
      *fields[i].outlen = need;
      continue;
    }
    if (fields[i].len < need) {
      http_seterr(k_err_insufficient_buffer);
      return 0;
    }
    a2w(fields[i].val, fields[i].buf, need);
    *fields[i].outlen = need - 1;
  }
  c->nScheme = scheme_to_enum(p.scheme);
  c->nPort = p.port;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpCreateUrl(void* comp, u32 flags, u16* out,
                                           u32* out_len) {
  (void)flags;
  if (!comp || !out_len) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  struct url_comp* c = (struct url_comp*)comp;
  if (c->dwStructSize < sizeof(*c)) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  struct trt_url_parts p;
  memset(&p, 0, sizeof(p));
  if (c->lpszScheme) w2a(c->lpszScheme, p.scheme, sizeof(p.scheme));
  if (c->lpszHostName) w2a(c->lpszHostName, p.host, sizeof(p.host));
  if (c->lpszUserName) w2a(c->lpszUserName, p.user, sizeof(p.user));
  if (c->lpszPassword) w2a(c->lpszPassword, p.pass, sizeof(p.pass));
  if (c->lpszUrlPath) w2a(c->lpszUrlPath, p.path, sizeof(p.path));
  if (c->lpszExtraInfo) {
    char extra[1024];
    w2a(c->lpszExtraInfo, extra, sizeof(extra));
    size_t plen = strlen(p.path);
    snprintf(p.path + plen, sizeof(p.path) - plen, "%s", extra);
  }
  p.port = c->nPort;
  if (p.scheme[0] == 0) snprintf(p.scheme, sizeof(p.scheme), "http");
  if (p.port == 0) p.port = strcmp(p.scheme, "https") == 0 ? 443 : 80;
  p.is_https = strcmp(p.scheme, "https") == 0;
  char tmp[1408];
  if (trt_url_create(&p, tmp, sizeof(tmp)) != TRT_HTTP_E_OK) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  u32 need = (u32)strlen(tmp) + 1;
  if (!out || *out_len < need * 2) {
    *out_len = need * 2;
    http_seterr(k_err_insufficient_buffer);
    return 0;
  }
  a2w(tmp, out, need);
  *out_len = (need - 1) * 2;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpSetCredentials(void* req, u32 target,
                                                u32 scheme, const u16* user,
                                                const u16* pass,
                                                void* params) {
  (void)target;
  (void)params;
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (scheme != 1) {  // only BASIC (1) is implemented; NTLM/Negotiate: no
    log_line("winhttp: WinHttpSetCredentials -> FALSE (only Basic auth)");
    http_seterr(k_err_not_supported);
    return 0;
  }
  w2a(user, r->auth_user, sizeof(r->auth_user));
  w2a(pass, r->auth_pass, sizeof(r->auth_pass));
  r->auth_basic = 1;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpQueryAuthSchemes(void* req, u32* supported,
                                                  u32* first_scheme,
                                                  u32* target) {
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (!r->sent || !r->conn) {
    http_seterr(k_err_incorrect_handle_state);
    return 0;
  }
  char auth[256] = {0};
  if (!trt_http_header(r->conn, "WWW-Authenticate", auth, sizeof(auth))) {
    http_seterr(k_err_header_not_found);
    return 0;
  }
  u32 schemes = 0;
  if (strstr(auth, "Basic") || strstr(auth, "basic")) schemes |= 1;
  if (strstr(auth, "NTLM")) schemes |= 2;
  if (strstr(auth, "Negotiate")) schemes |= 4;
  if (schemes == 0) {
    http_seterr(k_err_header_not_found);
    return 0;
  }
  if (supported) *supported = schemes;
  if (first_scheme) *first_scheme = schemes & 1 ? 1 : (schemes & 2 ? 2 : 4);
  if (target) *target = 1;  // WINHTTP_AUTH_TARGET_SERVER
  http_seterr(0);
  return 1;
}

// SYSTEMTIME (guest ABI): 8 x u16.
struct sys_time {
  u16 year, month, dow, day, hour, minute, second, ms;
};

int TRT_GUEST_ABI winhttp_WinHttpTimeFromSystemTime(const struct sys_time* st,
                                                    u16* out) {
  if (!st || !out) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  static const char* k_days[7] = {"Sun", "Mon", "Tue", "Wed",
                                  "Thu", "Fri", "Sat"};
  static const char* k_months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  int dow = weekday_from_date(st->year, st->month, st->day);
  char tmp[64];
  snprintf(tmp, sizeof(tmp), "%s, %02d %s %04d %02d:%02d:%02d GMT",
           k_days[dow], st->day, k_months[(st->month - 1) % 12], st->year,
           st->hour, st->minute, st->second);
  a2w(tmp, out, 64);
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpTimeToSystemTime(const u16* str,
                                                  struct sys_time* out) {
  if (!str || !out) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  char str8[64];
  w2a(str, str8, sizeof(str8));
  char day_name[8], mon_name[8];
  int day = 0, year = 0, hour = 0, min = 0, sec = 0;
  if (sscanf(str8, "%7[^,], %d %7s %d %d:%d:%d", day_name, &day, mon_name,
             &year, &hour, &min, &sec) != 7) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  static const char* k_months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  int month = 0;
  for (int i = 0; i < 12; ++i)
    if (strncmp(mon_name, k_months[i], 3) == 0) month = i + 1;
  if (month == 0) {
    http_seterr(k_err_invalid_parameter);
    return 0;
  }
  out->year = (u16)year;
  out->month = (u16)month;
  out->day = (u16)day;
  out->dow = (u16)weekday_from_date(year, month, day);
  out->hour = (u16)hour;
  out->minute = (u16)min;
  out->second = (u16)sec;
  out->ms = 0;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpGetProxyForUrl(void* session, const u16* url,
                                                void* options, void* info) {
  (void)url;
  (void)options;
  http_rec* s = http_rec_of(session);
  if (!s || s->kind != 0 || !info) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  // WINHTTP_PROXY_INFO: dwAccessType, lpszProxy, lpszProxyBypass.
  struct proxy_info {
    u32 access;
    u16* proxy;
    u16* bypass;
  };
  struct proxy_info* pi = (struct proxy_info*)info;
  if (s->access_type == 3 && s->proxy[0]) {
    pi->access = 3;
    if (pi->proxy) {
      char tmp[300];
      if (s->proxy_port)
        snprintf(tmp, sizeof(tmp), "%s:%u", s->proxy, s->proxy_port);
      else
        snprintf(tmp, sizeof(tmp), "%s", s->proxy);
      a2w(tmp, pi->proxy, 300);
    }
  } else {
    pi->access = 1;  // DIRECT: no proxy configured
    if (pi->proxy) pi->proxy[0] = 0;
  }
  if (pi->bypass) pi->bypass[0] = 0;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpGetIEProxyConfigForCurrentUser(void* config) {
  (void)config;
  log_line("winhttp: WinHttpGetIEProxyConfigForCurrentUser -> FALSE (no IE "
           "config on Xbox)");
  http_seterr(k_err_not_supported);
  return 0;
}

int TRT_GUEST_ABI winhttp_WinHttpDetectAutoProxyConfigUrl(u32 flags,
                                                          u16* out) {
  (void)flags;
  (void)out;
  log_line("winhttp: WinHttpDetectAutoProxyConfigUrl -> FALSE (no WPAD on "
           "Xbox)");
  http_seterr(k_err_not_supported);
  return 0;
}

// ---- WebSocket (RFC 6455 client framing over the upgraded connection) ----
void* TRT_GUEST_ABI winhttp_WinHttpWebSocketCompleteUpgrade(void* req,
                                                            uintptr_t ctx) {
  (void)ctx;
  http_rec* r = http_rec_of(req);
  if (!r || r->kind != 2) {
    http_seterr(k_err_invalid_handle);
    return nullptr;
  }
  if (!r->sent && !do_send(r)) return nullptr;
  if (!r->conn || r->status != 101) {
    http_seterr(k_err_incorrect_handle_state);
    return nullptr;
  }
  void* w = http_alloc(3);
  if (!w) {
    http_seterr(k_err_invalid_parameter);
    return nullptr;
  }
  http_rec* ws = http_rec_of(w);
  ws->conn = r->conn;  // transfer ownership of the connection
  r->conn = nullptr;
  ws->parent = req;
  http_seterr(0);
  return w;
}

int TRT_GUEST_ABI winhttp_WinHttpWebSocketSend(void* ws_h, u32 type,
                                               void* buf, u32 len) {
  http_rec* ws = http_rec_of(ws_h);
  if (!ws || ws->kind != 3 || !ws->conn) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  u8 opcode = 2;  // binary
  int fin = 1;
  switch (type) {
    case k_ws_binary_message:
      opcode = 2;
      fin = 1;
      break;
    case k_ws_binary_fragment:
      opcode = 2;
      fin = 0;
      break;
    case k_ws_utf8_message:
      opcode = 1;
      fin = 1;
      break;
    case k_ws_utf8_fragment:
      opcode = 1;
      fin = 0;
      break;
    case k_ws_close: {
      // Close payload: 2-byte status code (big-endian) + reason.
      char payload[128];
      u16 code = 1000;
      if (len >= 2) code = (u16)(((unsigned char*)buf)[0] << 8 |
                                 ((unsigned char*)buf)[1]);
      payload[0] = (char)((code >> 8) & 0xFF);
      payload[1] = (char)(code & 0xFF);
      u32 plen = 2;
      if (len > 2) {
        u32 rlen = len - 2;
        if (rlen > sizeof(payload) - 2) rlen = sizeof(payload) - 2;
        memcpy(payload + 2, (char*)buf + 2, rlen);
        plen += rlen;
      }
      if (!ws_send_frame(ws, 8, 1, payload, plen)) {
        http_seterr(k_err_cannot_connect);
        return 0;
      }
      ws->ws_closed = 1;
      http_seterr(0);
      return 1;
    }
    case k_ws_ping:
      opcode = 9;
      fin = 1;
      break;
    case k_ws_pong:
      opcode = 10;
      fin = 1;
      break;
    default:
      http_seterr(k_err_invalid_parameter);
      return 0;
  }
  if (!ws_send_frame(ws, opcode, fin, (const char*)buf, len)) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpWebSocketReceive(void* ws_h, void* buf,
                                                  u32 len, u32* read,
                                                  u32* type) {
  http_rec* ws = http_rec_of(ws_h);
  if (!ws || ws->kind != 3 || !ws->conn || !buf) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  // Frame header: 2 bytes, then optional extended length.
  char hdr[2];
  if (!ws_read_exact(ws, hdr, 2)) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  u8 b0 = (u8)hdr[0];
  u8 b1 = (u8)hdr[1];
  int fin = (b0 & 0x80) != 0;
  u8 opcode = b0 & 0x0F;
  u64 payload_len = b1 & 0x7F;
  if (payload_len == 126) {
    char ext[2];
    if (!ws_read_exact(ws, ext, 2)) {
      http_seterr(k_err_cannot_connect);
      return 0;
    }
    payload_len = ((u64)(unsigned char)ext[0] << 8) | (unsigned char)ext[1];
  } else if (payload_len == 127) {
    char ext[8];
    if (!ws_read_exact(ws, ext, 8)) {
      http_seterr(k_err_cannot_connect);
      return 0;
    }
    payload_len = 0;
    for (int i = 0; i < 8; ++i)
      payload_len = (payload_len << 8) | (unsigned char)ext[i];
  }
  // Server frames are not masked (mask bit must be 0); read the payload.
  // If the caller's buffer is smaller than the frame, read what fits and
  // drain the rest so the next Receive starts at a frame boundary.
  u32 want = payload_len > len ? len : (u32)payload_len;
  u32 got = 0;
  if (payload_len > 0) {
    u32 need = (u32)payload_len;
    u32 off = 0;
    while (off < need) {
      if (off < len) {
        u32 chunk = need - off;
        u32 room = len - off;
        if (chunk > room) chunk = room;
        u32 gn = 0;
        if (!trt_http_read_raw(ws->conn, (char*)buf + off, chunk, &gn)) {
          http_seterr(k_err_cannot_connect);
          return 0;
        }
        off += gn;
      } else {
        char drain[512];
        u32 d = need - off;
        if (d > sizeof(drain)) d = sizeof(drain);
        u32 gn = 0;
        if (!trt_http_read_raw(ws->conn, drain, d, &gn)) {
          http_seterr(k_err_cannot_connect);
          return 0;
        }
        off += gn;
      }
    }
    got = want;
  }
  if (read) *read = got;
  if (type) {
    switch (opcode) {
      case 1:
        *type = fin ? k_ws_utf8_message : k_ws_utf8_fragment;
        break;
      case 2:
        *type = fin ? k_ws_binary_message : k_ws_binary_fragment;
        break;
      case 8: {
        *type = k_ws_close;
        // Record the close code/reason for QueryCloseStatus.
        if (got >= 2) {
          ws->close_code =
              (u16)(((unsigned char*)buf)[0] << 8 | ((unsigned char*)buf)[1]);
          if (got > 2) {
            u32 rlen = got - 2;
            if (rlen >= sizeof(ws->close_reason))
              rlen = sizeof(ws->close_reason) - 1;
            memcpy(ws->close_reason, (char*)buf + 2, rlen);
            ws->close_reason[rlen] = 0;
          }
        } else {
          ws->close_code = 1005;  // no status received
        }
        ws->ws_closed = 1;
        break;
      }
      case 9:
        *type = k_ws_ping;
        break;
      case 10:
        *type = k_ws_pong;
        break;
      default:
        *type = k_ws_binary_message;
        break;
    }
  }
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpWebSocketClose(void* ws_h, u16 code,
                                                const void* reason,
                                                u32 reason_len) {
  http_rec* ws = http_rec_of(ws_h);
  if (!ws || ws->kind != 3 || !ws->conn) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  char payload[128];
  payload[0] = (char)((code >> 8) & 0xFF);
  payload[1] = (char)(code & 0xFF);
  u32 plen = 2;
  if (reason && reason_len > 0) {
    u32 rlen = reason_len;
    if (rlen > sizeof(payload) - 2) rlen = sizeof(payload) - 2;
    memcpy(payload + 2, reason, rlen);
    plen += rlen;
  }
  if (!ws_send_frame(ws, 8, 1, payload, plen)) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  ws->ws_closed = 1;
  trt_http_close(ws->conn);
  ws->conn = nullptr;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpWebSocketShutdown(void* ws_h, u16 code,
                                                   const void* reason,
                                                   u32 reason_len) {
  http_rec* ws = http_rec_of(ws_h);
  if (!ws || ws->kind != 3 || !ws->conn) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  char payload[128];
  payload[0] = (char)((code >> 8) & 0xFF);
  payload[1] = (char)(code & 0xFF);
  u32 plen = 2;
  if (reason && reason_len > 0) {
    u32 rlen = reason_len;
    if (rlen > sizeof(payload) - 2) rlen = sizeof(payload) - 2;
    memcpy(payload + 2, reason, rlen);
    plen += rlen;
  }
  if (!ws_send_frame(ws, 8, 1, payload, plen)) {
    http_seterr(k_err_cannot_connect);
    return 0;
  }
  // Shutdown only starts the close handshake; the handle stays readable so
  // the caller can receive the peer close frame and query its status.
  ws->ws_closed = 1;
  http_seterr(0);
  return 1;
}

int TRT_GUEST_ABI winhttp_WinHttpWebSocketQueryCloseStatus(void* ws_h,
                                                           u16* code,
                                                           void* reason,
                                                           u32 reason_len,
                                                           u32* code_len) {
  http_rec* ws = http_rec_of(ws_h);
  if (!ws || ws->kind != 3) {
    http_seterr(k_err_invalid_handle);
    return 0;
  }
  if (code) *code = ws->close_code;
  u32 need = (u32)strlen(ws->close_reason) + 1;
  if (reason && reason_len >= need * 2) {
    a2w(ws->close_reason, (u16*)reason, need);
  }
  if (code_len) *code_len = (need - 1) * 2;
  http_seterr(0);
  return 1;
}

int trt_bridge_register_winhttp(void) {
  static const trt_named_fn k_fns[] = {
      {"WinHttpOpen", (void*)&winhttp_WinHttpOpen},
      {"WinHttpConnect", (void*)&winhttp_WinHttpConnect},
      {"WinHttpOpenRequest", (void*)&winhttp_WinHttpOpenRequest},
      {"WinHttpAddRequestHeaders", (void*)&winhttp_WinHttpAddRequestHeaders},
      {"WinHttpSendRequest", (void*)&winhttp_WinHttpSendRequest},
      {"WinHttpWriteData", (void*)&winhttp_WinHttpWriteData},
      {"WinHttpReceiveResponse", (void*)&winhttp_WinHttpReceiveResponse},
      {"WinHttpReadData", (void*)&winhttp_WinHttpReadData},
      {"WinHttpQueryDataAvailable", (void*)&winhttp_WinHttpQueryDataAvailable},
      {"WinHttpQueryHeaders", (void*)&winhttp_WinHttpQueryHeaders},
      {"WinHttpSetOption", (void*)&winhttp_WinHttpSetOption},
      {"WinHttpQueryOption", (void*)&winhttp_WinHttpQueryOption},
      {"WinHttpSetTimeouts", (void*)&winhttp_WinHttpSetTimeouts},
      {"WinHttpSetStatusCallback", (void*)&winhttp_WinHttpSetStatusCallback},
      {"WinHttpCloseHandle", (void*)&winhttp_WinHttpCloseHandle},
      {"WinHttpCheckPlatform", (void*)&winhttp_WinHttpCheckPlatform},
      {"WinHttpCrackUrl", (void*)&winhttp_WinHttpCrackUrl},
      {"WinHttpCreateUrl", (void*)&winhttp_WinHttpCreateUrl},
      {"WinHttpSetCredentials", (void*)&winhttp_WinHttpSetCredentials},
      {"WinHttpQueryAuthSchemes", (void*)&winhttp_WinHttpQueryAuthSchemes},
      {"WinHttpTimeFromSystemTime", (void*)&winhttp_WinHttpTimeFromSystemTime},
      {"WinHttpTimeToSystemTime", (void*)&winhttp_WinHttpTimeToSystemTime},
      {"WinHttpGetProxyForUrl", (void*)&winhttp_WinHttpGetProxyForUrl},
      {"WinHttpGetIEProxyConfigForCurrentUser",
       (void*)&winhttp_WinHttpGetIEProxyConfigForCurrentUser},
      {"WinHttpDetectAutoProxyConfigUrl",
       (void*)&winhttp_WinHttpDetectAutoProxyConfigUrl},
      {"WinHttpWebSocketCompleteUpgrade",
       (void*)&winhttp_WinHttpWebSocketCompleteUpgrade},
      {"WinHttpWebSocketSend", (void*)&winhttp_WinHttpWebSocketSend},
      {"WinHttpWebSocketReceive", (void*)&winhttp_WinHttpWebSocketReceive},
      {"WinHttpWebSocketClose", (void*)&winhttp_WinHttpWebSocketClose},
      {"WinHttpWebSocketShutdown", (void*)&winhttp_WinHttpWebSocketShutdown},
      {"WinHttpWebSocketQueryCloseStatus",
       (void*)&winhttp_WinHttpWebSocketQueryCloseStatus},
  };
  trt_module_register("winhttp.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
