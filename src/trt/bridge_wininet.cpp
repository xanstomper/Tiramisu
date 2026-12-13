// tiramisu/src/trt/bridge_wininet.cpp
// WinINet bridge. See bridge_wininet.h.
//
// REAL HTTP over the shared transport (src/trt/net_http.cpp): InternetOpen /
// InternetConnect / HttpOpenRequest / HttpSendRequest / InternetReadFile /
// HttpQueryInfo work end-to-end against real HTTP servers. Wine reference
// (structure + URL/cookie semantics only): dlls/wininet/internet.c,
// dlls/wininet/http.c, dlls/wininet/cookie.c, dlls/wininet/utility.c.
// Pinned Wine commit: d5fc2b8f6306fa5f82a9c4a1f1c77255e3defd3a.
//
// What is real: plain HTTP/1.1 (content-length + chunked + close-delimited
// bodies), URL crack/canonicalize/create/combine, cookies (shared jar),
// proxy (named proxy, absolute-form request), timeouts, status codes,
// raw-header queries, InternetGetConnectedState (real TCP probe),
// InternetCheckConnection / InternetAttemptConnect (real probes),
// InternetTimeFrom/ToSystemTime (RFC 1123).
// What is honest: HTTPS returns ERROR_INTERNET_SECURITY_CHANNEL_ERROR
// (12057) — no TLS wired yet; FTP/Gopher/URL-cache/dial-up return
// ERROR_INTERNET_CANNOT_CONNECT (12029) with a log line naming the function.
// Async status callbacks are stored and returned but never fired — the bridge
// has no guest-callback invocation path; a game that depends on async
// notifications will see no events (documented, not faked).
//
// Handle records keep the 0x57 tag scheme from the original stub (handle =
// 0x57000000 | index into g_inet[32]).
#include "bridge_wininet.h"
#include "net_http.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
constexpr u32 k_err_cannot_connect = 12029;  // ERROR_INTERNET_CANNOT_CONNECT
constexpr u32 k_err_invalid_handle = 6;      // ERROR_INVALID_HANDLE
constexpr u32 k_err_invalid_parameter = 87;  // ERROR_INVALID_PARAMETER
constexpr u32 k_err_insufficient_buffer = 122;  // ERROR_INSUFFICIENT_BUFFER
constexpr u32 k_err_invalid_option = 12009;  // ERROR_INTERNET_INVALID_OPTION
constexpr u32 k_err_header_not_found = 12150;  // ERROR_HTTP_HEADER_NOT_FOUND
constexpr u32 k_err_incorrect_handle_type = 12036;
constexpr u32 k_err_tls = 12057;  // ERROR_INTERNET_SECURITY_CHANNEL_ERROR
constexpr u32 k_err_no_more_items = 259;  // ERROR_NO_MORE_ITEMS

// WinINet option codes (subset we honour).
constexpr u32 k_opt_connect_timeout = 2;
constexpr u32 k_opt_send_timeout = 5;
constexpr u32 k_opt_receive_timeout = 6;
constexpr u32 k_opt_data_receive_timeout = 8;
constexpr u32 k_opt_username = 28;
constexpr u32 k_opt_password = 29;
constexpr u32 k_opt_proxy = 38;
constexpr u32 k_opt_user_agent = 41;

// HttpQueryInfo info levels (low 16 bits) + flags.
constexpr u32 k_qry_status_code = 19;
constexpr u32 k_qry_status_text = 20;
constexpr u32 k_qry_content_length = 5;
constexpr u32 k_qry_content_type = 1;
constexpr u32 k_qry_raw_headers = 22;
constexpr u32 k_qry_raw_headers_crlf = 23;
constexpr u32 k_qry_version = 3;
constexpr u32 k_qry_flag_number = 0x20000000u;
constexpr u32 k_qry_flag_request_headers = 0x80000000u;

// ---- handle records (tag 0x57) ----
struct inet_rec {
  u32 tag;  // 0x57 when allocated
  u32 kind;  // 0=internet 1=connect 2=request
  // internet (kind 0)
  char agent[128];
  u32 access_type;  // 1=DIRECT 3=NAMED_PROXY
  char proxy[256];
  u16 proxy_port;
  u32 connect_timeout_ms;
  u32 send_timeout_ms;
  u32 recv_timeout_ms;
  char user[128];
  char pass[128];
  void* status_cb;
  uintptr_t status_ctx;
  // connect (kind 1) / request parent
  char server[256];
  u16 port;
  u32 service;  // 1=FTP 3=HTTP
  void* parent;  // connect->internet, request->connect
  // request (kind 2)
  char verb[32];
  char object[1024];
  char version[16];
  char referrer[256];
  u32 flags;
  char headers[2048];  // accumulated request headers, CRLF lines, no blank
  char* body;          // pending upload body (WriteFile / SendRequest data)
  u32 body_len;
  u32 body_cap;
  struct trt_http_conn* conn;  // live connection after send
  int status;                  // HTTP status code
  int sent;                    // 1 after do_send
  int secure;                  // https requested
  char url[1024];              // InternetOpenUrl: full URL
};
inet_rec g_inet[32];
char g_last_resp_text[256];
u32 g_inet_lasterr = 0;

// Set the thread's guest last error (kernel32 GetLastError) AND the WinINet
// last-response store. Mirrors bridge_ws2.cpp's set_wsa_err pattern.
void inet_seterr(u32 e, const char* text) {
  g_inet_lasterr = e;
  if (text) {
    snprintf(g_last_resp_text, sizeof(g_last_resp_text), "%s", text);
  } else {
    g_last_resp_text[0] = 0;
  }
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

void* inet_alloc(u32 kind) {
  for (u32 i = 0; i < 32; ++i) {
    if (g_inet[i].tag == 0) {
      memset(&g_inet[i], 0, sizeof(g_inet[i]));
      g_inet[i].tag = 0x57u;
      g_inet[i].kind = kind;
      g_inet[i].connect_timeout_ms = 10000;
      g_inet[i].send_timeout_ms = 30000;
      g_inet[i].recv_timeout_ms = 30000;
      return (void*)(uintptr_t)(0x57000000u | i);
    }
  }
  return nullptr;
}

inet_rec* inet_rec_of(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  if ((v >> 24) != 0x57u || (v & 0xFFFFFFu) >= 32) return nullptr;
  inet_rec* r = &g_inet[v & 0xFFFFFFu];
  return r->tag == 0x57u ? r : nullptr;
}

bool inet_valid(void* h) { return inet_rec_of(h) != nullptr; }

void inet_free(void* h) {
  inet_rec* r = inet_rec_of(h);
  if (!r) return;
  if (r->conn) trt_http_close(r->conn);
  free(r->body);
  r->tag = 0;
}

// unique name, file scope, OUTSIDE extern "C" (the log collision rule)
namespace wininetlog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) wininetlog::line(s_)

// utf16 <-> utf8 helpers (ASCII-lossy, the bridge's existing convention).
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

// ---- shared cookie jar (WinINet keeps one store per process) ----
struct cookie_ent {
  char domain[256];
  char path[256];
  char name[128];
  char value[512];
  int used;
};
cookie_ent g_cookies[64];

void cookie_set(const char* domain, const char* path, const char* name,
                const char* value) {
  if (!domain || !name || !value) return;
  // Replace an existing cookie with the same domain/path/name.
  for (int i = 0; i < 64; ++i) {
    if (g_cookies[i].used && strcmp(g_cookies[i].domain, domain) == 0 &&
        strcmp(g_cookies[i].path, path) == 0 &&
        strcmp(g_cookies[i].name, name) == 0) {
      snprintf(g_cookies[i].value, sizeof(g_cookies[i].value), "%s", value);
      return;
    }
  }
  for (int i = 0; i < 64; ++i) {
    if (!g_cookies[i].used) {
      g_cookies[i].used = 1;
      snprintf(g_cookies[i].domain, sizeof(g_cookies[i].domain), "%s", domain);
      snprintf(g_cookies[i].path, sizeof(g_cookies[i].path), "%s",
               path && path[0] ? path : "/");
      snprintf(g_cookies[i].name, sizeof(g_cookies[i].name), "%s", name);
      snprintf(g_cookies[i].value, sizeof(g_cookies[i].value), "%s", value);
      return;
    }
  }
}

// Parse one Set-Cookie header value into the jar (domain defaults to host,
// path defaults to the request path's directory).
void cookie_from_set_cookie(const char* host, const char* req_path,
                            const char* set_cookie) {
  if (!set_cookie) return;
  char buf[1024];
  snprintf(buf, sizeof(buf), "%s", set_cookie);
  // name=value is the first ';'-separated token.
  char* semi = strchr(buf, ';');
  if (semi) *semi = 0;
  char* eq = strchr(buf, '=');
  if (!eq) return;
  *eq = 0;
  char name[128], value[512];
  snprintf(name, sizeof(name), "%s", buf);
  snprintf(value, sizeof(value), "%s", eq + 1);
  // trim spaces
  while (name[0] == ' ') memmove(name, name + 1, strlen(name));
  while (value[0] == ' ') memmove(value, value + 1, strlen(value));
  char domain[256];
  snprintf(domain, sizeof(domain), "%s", host);
  char path[256];
  // default path = request path up to the last '/'
  const char* slash = req_path ? strrchr(req_path, '/') : nullptr;
  if (slash && slash != req_path) {
    size_t plen = (size_t)(slash - req_path);
    if (plen >= sizeof(path)) plen = sizeof(path) - 1;
    memcpy(path, req_path, plen);
    path[plen] = 0;
  } else {
    snprintf(path, sizeof(path), "/");
  }
  // scan attributes for Domain=/Path=/Expires(past => delete)
  int expired = 0;
  if (semi) {
    char* attr = semi + 1;
    while (attr) {
      char* next = strchr(attr, ';');
      if (next) *next = 0;
      while (*attr == ' ') ++attr;
      if (strncmp(attr, "Domain=", 7) == 0) {
        const char* d = attr + 7;
        if (*d == '.') ++d;
        snprintf(domain, sizeof(domain), "%s", d);
      } else if (strncmp(attr, "Path=", 5) == 0) {
        snprintf(path, sizeof(path), "%s", attr + 5);
      } else if (strncmp(attr, "Expires=", 8) == 0) {
        // Any Expires in the past deletes the cookie; a future date keeps it.
        // We do not parse dates here: treat an Expires attribute as
        // "session cookie" (kept) unless it is the epoch.
        if (strstr(attr, "1970")) expired = 1;
      }
      attr = next ? next + 1 : nullptr;
    }
  }
  if (expired) {
    for (int i = 0; i < 64; ++i) {
      if (g_cookies[i].used && strcmp(g_cookies[i].domain, domain) == 0 &&
          strcmp(g_cookies[i].path, path) == 0 &&
          strcmp(g_cookies[i].name, name) == 0)
        g_cookies[i].used = 0;
    }
    return;
  }
  cookie_set(domain, path, name, value);
}

// Build the "Cookie: a=b; c=d" header value for host/path ("" when none).
void cookie_header_for(const char* host, const char* path, char* out,
                       u32 cap) {
  out[0] = 0;
  if (!host) return;
  u32 o = 0;
  for (int i = 0; i < 64; ++i) {
    if (!g_cookies[i].used) continue;
    // domain match: exact or suffix ".domain"
    const char* d = g_cookies[i].domain;
    size_t dl = strlen(d), hl = strlen(host);
    int domain_ok = 0;
    if (hl == dl && strcmp(host, d) == 0) domain_ok = 1;
    if (hl > dl && hl > 0 && strcmp(host + hl - dl, d) == 0 &&
        host[hl - dl - 1] == '.')
      domain_ok = 1;
    if (!domain_ok) continue;
    // path match: request path starts with the cookie path
    if (path && strncmp(path, g_cookies[i].path,
                        strlen(g_cookies[i].path)) != 0)
      continue;
    if (o > 0 && o + 2 < cap) {
      out[o++] = ';';
      out[o++] = ' ';
    }
    u32 need = (u32)strlen(g_cookies[i].name) + 1 +
               (u32)strlen(g_cookies[i].value);
    if (o + need >= cap) break;
    o += (u32)snprintf(out + o, cap - o, "%s=%s", g_cookies[i].name,
                       g_cookies[i].value);
  }
  out[o] = 0;
}

// Store every Set-Cookie header from a response into the jar.
void cookie_store_from_response(inet_rec* req) {
  if (!req || !req->conn) return;
  // trt_http_header NUL-terminates in place, so iterate the raw block.
  char* p = req->conn->headers;
  if (!p) return;
  while (*p) {
    char* eol = strchr(p, '\n');
    if (!eol) break;
    // case-insensitive "Set-Cookie:" match
    if ((eol - p) > 11 &&
        (p[0] == 'S' || p[0] == 's') && (p[1] == 'e' || p[1] == 'E') &&
        (p[2] == 't' || p[2] == 'T') && p[3] == '-' &&
        (p[4] == 'C' || p[4] == 'c')) {
      char* colon = strchr(p, ':');
      if (colon && colon < eol) {
        char val[1024];
        const char* v = colon + 1;
        while (v < eol && (*v == ' ' || *v == '\t')) ++v;
        size_t vl = (size_t)(eol - v);
        if (vl >= sizeof(val)) vl = sizeof(val) - 1;
        memcpy(val, v, vl);
        val[vl] = 0;
        // strip trailing \r
        if (vl > 0 && val[vl - 1] == '\r') val[vl - 1] = 0;
        cookie_from_set_cookie(req->server, req->object, val);
      }
    }
    p = eol + 1;
  }
}

// ---- request send (shared by HttpSendRequest/Ex, HttpEndRequest, OpenUrl) ----
int do_send(inet_rec* req) {
  if (!req || req->sent) return req && req->conn ? 1 : 0;
  // Resolve the effective host/port: proxy mode goes through the proxy.
  // The request's parent is the connect handle (kind 1, whose parent is the
  // internet handle) — except for InternetOpenUrl requests, whose parent IS
  // the internet handle (kind 0).
  inet_rec* parent = inet_rec_of(req->parent);
  inet_rec* internet = nullptr;
  if (parent) {
    if (parent->kind == 1)
      internet = inet_rec_of(parent->parent);
    else if (parent->kind == 0)
      internet = parent;
  }
  const char* host = req->server;
  u16 port = req->port;
  int use_proxy = 0;
  if (internet && internet->access_type == 3 && internet->proxy[0]) {
    host = internet->proxy;
    port = internet->proxy_port ? internet->proxy_port : 8080;
    use_proxy = 1;
  }
  // Build the request.
  char reqbuf[8192];
  char target[1280];
  if (use_proxy) {
    snprintf(target, sizeof(target), "http://%s%s", req->server, req->object);
    if (req->port != 80)
      snprintf(target, sizeof(target), "http://%s:%u%s", req->server,
               req->port, req->object);
  } else {
    snprintf(target, sizeof(target), "%s", req->object);
  }
  const char* agent =
      (internet && internet->agent[0]) ? internet->agent : "Tiramisu";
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
  char cookies[1024];
  cookie_header_for(req->server, req->object, cookies, sizeof(cookies));
  if (cookies[0])
    w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "Cookie: %s\r\n",
                       cookies);
  if (req->body_len > 0)
    w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w,
                       "Content-Length: %u\r\n", req->body_len);
  w += (u32)snprintf(reqbuf + w, sizeof(reqbuf) - w, "\r\n");
  // Append the body (bounded by the request buffer; large bodies go through
  // InternetWriteFile in chunks, so this path is the small-body case).
  if (req->body_len > 0) {
    if (w + req->body_len >= sizeof(reqbuf)) {
      inet_seterr(k_err_cannot_connect, "request body too large for buffer");
      return 0;
    }
    memcpy(reqbuf + w, req->body, req->body_len);
    w += req->body_len;
  }
  u32 timeout = internet ? internet->recv_timeout_ms : 30000;
  int terr = 0;
  if (req->secure && use_proxy) {
    inet_seterr(k_err_tls, "HTTPS via named proxy: CONNECT not supported");
    log_line("wininet: HttpSendRequest HTTPS+proxy -> FALSE (12057)");
    return 0;
  }
  struct trt_http_conn* c = trt_http_open_tls(
      host, port, req->secure, reqbuf, w, timeout, &terr);
  if (!c) {
    inet_seterr((u32)terr, "could not connect to the HTTP server");
    char line[256];
    snprintf(line, sizeof(line),
             "wininet: HttpSendRequest %s %s -> FALSE (transport error %d)",
             req->verb, req->object, terr);
    log_line(line);
    return 0;
  }
  req->conn = c;
  req->status = c->status;
  req->sent = 1;
  cookie_store_from_response(req);
  inet_seterr(0, nullptr);
  return 1;
}

// Append bytes to a request's pending upload body. Returns 1 on success.
int body_append(inet_rec* req, const void* data, u32 len) {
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

// Guest ABI layouts (64-bit pointers) for URL_COMPONENTS and INTERNET_BUFFERS.
struct url_comp_a {
  u32 dwStructSize;
  char* lpszScheme;
  u32 dwSchemeLength;
  u32 nScheme;
  char* lpszHostName;
  u32 dwHostNameLength;
  u16 nPort;
  u16 _pad0;
  char* lpszUserName;
  u32 dwUserNameLength;
  char* lpszPassword;
  u32 dwPasswordLength;
  char* lpszUrlPath;
  u32 dwUrlPathLength;
  char* lpszExtraInfo;
  u32 dwExtraInfoLength;
};
struct url_comp_w {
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

// Fill a URL_COMPONENTSA from cracked parts. url_path_out receives
// path+query+fragment (the "extra info" split happens here).
int fill_url_comp_a(struct url_comp_a* comp, const struct trt_url_parts* p,
                    const char* full_url) {
  if (!comp || comp->dwStructSize < sizeof(*comp)) return 0;
  // Split path into urlPath + extraInfo at '?'.
  char path_only[1024], extra[1024];
  const char* q = strchr(p->path, '?');
  if (q) {
    size_t plen = (size_t)(q - p->path);
    if (plen >= sizeof(path_only)) plen = sizeof(path_only) - 1;
    memcpy(path_only, p->path, plen);
    path_only[plen] = 0;
    snprintf(extra, sizeof(extra), "%s", q);
  } else {
    snprintf(path_only, sizeof(path_only), "%s", p->path);
    extra[0] = 0;
  }
  (void)full_url;
  struct {
    char* buf;
    u32 len;
    const char* val;
  } fields[7] = {
      {comp->lpszScheme, comp->dwSchemeLength, p->scheme},
      {comp->lpszHostName, comp->dwHostNameLength, p->host},
      {comp->lpszUserName, comp->dwUserNameLength, p->user},
      {comp->lpszPassword, comp->dwPasswordLength, p->pass},
      {comp->lpszUrlPath, comp->dwUrlPathLength, path_only},
      {comp->lpszExtraInfo, comp->dwExtraInfoLength, extra},
      {nullptr, 0, nullptr},
  };
  // A buffer length of 0 means "return the required length only".
  for (int i = 0; fields[i].val; ++i) {
    u32 need = (u32)strlen(fields[i].val) + 1;
    if (!fields[i].buf) {
      // caller asked for the length only: report it
      switch (i) {
        case 0: comp->dwSchemeLength = need; break;
        case 1: comp->dwHostNameLength = need; break;
        case 2: comp->dwUserNameLength = need; break;
        case 3: comp->dwPasswordLength = need; break;
        case 4: comp->dwUrlPathLength = need; break;
        case 5: comp->dwExtraInfoLength = need; break;
        default: break;
      }
      continue;
    }
    if (fields[i].len < need) {
      inet_seterr(k_err_insufficient_buffer, "URL component buffer too small");
      return 0;
    }
    memcpy(fields[i].buf, fields[i].val, need);
    switch (i) {
      case 0: comp->dwSchemeLength = need - 1; break;
      case 1: comp->dwHostNameLength = need - 1; break;
      case 2: comp->dwUserNameLength = need - 1; break;
      case 3: comp->dwPasswordLength = need - 1; break;
      case 4: comp->dwUrlPathLength = need - 1; break;
      case 5: comp->dwExtraInfoLength = need - 1; break;
      default: break;
    }
  }
  comp->nScheme = scheme_to_enum(p->scheme);
  comp->nPort = p->port;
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
  return (h + 6) % 7;  // Zeller: 0=Saturday -> 0=Sunday
}

}  // namespace

extern "C" {

// ---- agent creation ----
void* TRT_GUEST_ABI wininet_InternetOpenW(const u16* agent, u32 access,
                                          const u16* proxy, const u16* bypass,
                                          u32 flags) {
  (void)bypass;
  (void)flags;
  char agent8[128], proxy8[256];
  w2a(agent, agent8, sizeof(agent8));
  w2a(proxy, proxy8, sizeof(proxy8));
  void* h = inet_alloc(0);
  if (!h) {
    inet_seterr(k_err_invalid_parameter, "out of WinINet handles");
    return nullptr;
  }
  inet_rec* r = inet_rec_of(h);
  snprintf(r->agent, sizeof(r->agent), "%s", agent8);
  r->access_type = access ? access : 1;
  if (proxy8[0]) {
    // "proxy.example.com:8080" or just "proxy.example.com"
    char* colon = strrchr(proxy8, ':');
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
  char line[192];
  snprintf(line, sizeof(line), "wininet: InternetOpenW agent=%s -> handle",
           agent8);
  log_line(line);
  inet_seterr(0, nullptr);
  return h;
}

void* TRT_GUEST_ABI wininet_InternetOpenA(const char* agent, u32 access,
                                          const char* proxy,
                                          const char* bypass, u32 flags) {
  (void)bypass;
  (void)flags;
  void* h = inet_alloc(0);
  if (!h) {
    inet_seterr(k_err_invalid_parameter, "out of WinINet handles");
    return nullptr;
  }
  inet_rec* r = inet_rec_of(h);
  snprintf(r->agent, sizeof(r->agent), "%s", agent ? agent : "");
  r->access_type = access ? access : 1;
  if (proxy && proxy[0]) {
    const char* colon = strrchr(proxy, ':');
    if (colon && strchr(colon + 1, '.') == nullptr) {
      size_t plen = (size_t)(colon - proxy);
      if (plen >= sizeof(r->proxy)) plen = sizeof(r->proxy) - 1;
      memcpy(r->proxy, proxy, plen);
      r->proxy[plen] = 0;
      r->proxy_port = (u16)atoi(colon + 1);
    } else {
      snprintf(r->proxy, sizeof(r->proxy), "%s", proxy);
    }
  }
  char line[192];
  snprintf(line, sizeof(line), "wininet: InternetOpenA agent=%s -> handle",
           agent ? agent : "?");
  log_line(line);
  inet_seterr(0, nullptr);
  return h;
}

// ---- connect ----
void* TRT_GUEST_ABI wininet_InternetConnectW(void* h, const u16* server,
                                             u16 port, const u16* user,
                                             const u16* pass, u32 service,
                                             u32 flags, uintptr_t ctx) {
  (void)flags;
  (void)ctx;
  char server8[256], user8[128], pass8[128];
  w2a(server, server8, sizeof(server8));
  w2a(user, user8, sizeof(user8));
  w2a(pass, pass8, sizeof(pass8));
  inet_rec* parent = inet_rec_of(h);
  if (!parent || parent->kind != 0) {
    inet_seterr(k_err_invalid_handle, "InternetConnect: bad HINTERNET");
    return nullptr;
  }
  void* c = inet_alloc(1);
  if (!c) {
    inet_seterr(k_err_invalid_parameter, "out of WinINet handles");
    return nullptr;
  }
  inet_rec* r = inet_rec_of(c);
  snprintf(r->server, sizeof(r->server), "%s", server8);
  r->port = port;
  r->service = service ? service : 3;
  r->parent = h;
  snprintf(r->user, sizeof(r->user), "%s", user8);
  snprintf(r->pass, sizeof(r->pass), "%s", pass8);
  inet_seterr(0, nullptr);
  return c;
}

void* TRT_GUEST_ABI wininet_InternetConnectA(void* h, const char* server,
                                             u16 port, const char* user,
                                             const char* pass, u32 service,
                                             u32 flags, uintptr_t ctx) {
  (void)flags;
  (void)ctx;
  inet_rec* parent = inet_rec_of(h);
  if (!parent || parent->kind != 0) {
    inet_seterr(k_err_invalid_handle, "InternetConnect: bad HINTERNET");
    return nullptr;
  }
  void* c = inet_alloc(1);
  if (!c) {
    inet_seterr(k_err_invalid_parameter, "out of WinINet handles");
    return nullptr;
  }
  inet_rec* r = inet_rec_of(c);
  snprintf(r->server, sizeof(r->server), "%s", server ? server : "");
  r->port = port;
  r->service = service ? service : 3;
  r->parent = h;
  snprintf(r->user, sizeof(r->user), "%s", user ? user : "");
  snprintf(r->pass, sizeof(r->pass), "%s", pass ? pass : "");
  inet_seterr(0, nullptr);
  return c;
}

// ---- request ----
void* TRT_GUEST_ABI wininet_HttpOpenRequestW(void* conn, const u16* verb,
                                             const u16* object,
                                             const u16* version,
                                             const u16* referrer,
                                             const u16** types, u32 flags,
                                             uintptr_t ctx) {
  (void)types;
  (void)ctx;
  char verb8[32], obj8[1024], ver8[16], ref8[256];
  w2a(verb, verb8, sizeof(verb8));
  w2a(object, obj8, sizeof(obj8));
  w2a(version, ver8, sizeof(ver8));
  w2a(referrer, ref8, sizeof(ref8));
  inet_rec* parent = inet_rec_of(conn);
  if (!parent || parent->kind != 1) {
    inet_seterr(k_err_invalid_handle, "HttpOpenRequest: bad connect handle");
    return nullptr;
  }
  if (parent->service == 1) {  // FTP connect: wrong handle type for HTTP
    inet_seterr(k_err_incorrect_handle_type,
                "HttpOpenRequest on an FTP connect handle");
    return nullptr;
  }
  void* r = inet_alloc(2);
  if (!r) {
    inet_seterr(k_err_invalid_parameter, "out of WinINet handles");
    return nullptr;
  }
  inet_rec* rec = inet_rec_of(r);
  snprintf(rec->verb, sizeof(rec->verb), "%s", verb8[0] ? verb8 : "GET");
  snprintf(rec->object, sizeof(rec->object), "%s",
           obj8[0] ? obj8 : "/");
  snprintf(rec->version, sizeof(rec->version), "%s",
           ver8[0] ? ver8 : "HTTP/1.1");
  snprintf(rec->referrer, sizeof(rec->referrer), "%s", ref8);
  snprintf(rec->server, sizeof(rec->server), "%s", parent->server);
  rec->port = parent->port;
  rec->service = parent->service;
  rec->parent = conn;
  rec->flags = flags;
  rec->secure = (flags & 0x00800000u) != 0;  // INTERNET_FLAG_SECURE
  inet_seterr(0, nullptr);
  return r;
}

void* TRT_GUEST_ABI wininet_HttpOpenRequestA(void* conn, const char* verb,
                                             const char* object,
                                             const char* version,
                                             const char* referrer,
                                             const char** types, u32 flags,
                                             uintptr_t ctx) {
  (void)types;
  (void)ctx;
  inet_rec* parent = inet_rec_of(conn);
  if (!parent || parent->kind != 1) {
    inet_seterr(k_err_invalid_handle, "HttpOpenRequest: bad connect handle");
    return nullptr;
  }
  if (parent->service == 1) {
    inet_seterr(k_err_incorrect_handle_type,
                "HttpOpenRequest on an FTP connect handle");
    return nullptr;
  }
  void* r = inet_alloc(2);
  if (!r) {
    inet_seterr(k_err_invalid_parameter, "out of WinINet handles");
    return nullptr;
  }
  inet_rec* rec = inet_rec_of(r);
  snprintf(rec->verb, sizeof(rec->verb), "%s", verb && verb[0] ? verb : "GET");
  snprintf(rec->object, sizeof(rec->object), "%s",
           object && object[0] ? object : "/");
  snprintf(rec->version, sizeof(rec->version), "%s",
           version && version[0] ? version : "HTTP/1.1");
  snprintf(rec->referrer, sizeof(rec->referrer), "%s",
           referrer ? referrer : "");
  snprintf(rec->server, sizeof(rec->server), "%s", parent->server);
  rec->port = parent->port;
  rec->service = parent->service;
  rec->parent = conn;
  rec->flags = flags;
  rec->secure = (flags & 0x00800000u) != 0;
  inet_seterr(0, nullptr);
  return r;
}

int TRT_GUEST_ABI wininet_HttpAddRequestHeadersA(void* req,
                                                 const char* headers,
                                                 u32 hdr_len, u32 modifiers) {
  (void)modifiers;
  inet_rec* r = inet_rec_of(req);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "HttpAddRequestHeaders: bad handle");
    return 0;
  }
  if (r->sent) {
    inet_seterr(k_err_invalid_parameter,
                "HttpAddRequestHeaders after send");
    return 0;
  }
  if (!headers) return 1;
  u32 len = hdr_len == 0xFFFFFFFFu ? (u32)strlen(headers) : hdr_len;
  // Append as CRLF-separated lines (strip a trailing CRLF from the input).
  while (len > 0 && headers[len - 1] == '\n') --len;
  if (len > 0 && headers[len - 1] == '\r') --len;
  u32 cur = (u32)strlen(r->headers);
  if (cur + len + 3 > sizeof(r->headers)) {
    inet_seterr(k_err_insufficient_buffer, "request headers overflow");
    return 0;
  }
  if (cur > 0) {
    r->headers[cur++] = '\r';
    r->headers[cur++] = '\n';
  }
  memcpy(r->headers + cur, headers, len);
  r->headers[cur + len] = 0;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_HttpAddRequestHeadersW(void* req,
                                                 const u16* headers,
                                                 u32 hdr_len, u32 modifiers) {
  char headers8[2048];
  w2a(headers, headers8, sizeof(headers8));
  u32 len = (u32)strlen(headers8);
  if (hdr_len != 0xFFFFFFFFu && hdr_len < len) {
    headers8[hdr_len] = 0;
    len = hdr_len;
  }
  return wininet_HttpAddRequestHeadersA(req, headers8, len, modifiers);
}

int TRT_GUEST_ABI wininet_HttpSendRequestA(void* req, const char* headers,
                                           u32 hdr_len, void* opt,
                                           u32 opt_len) {
  inet_rec* r = inet_rec_of(req);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "HttpSendRequest: bad handle");
    return 0;
  }
  if (headers && hdr_len > 0)
    if (!wininet_HttpAddRequestHeadersA(req, headers, hdr_len, 0)) return 0;
  if (opt && opt_len > 0)
    if (!body_append(r, opt, opt_len)) {
      inet_seterr(k_err_cannot_connect, "out of memory for request body");
      return 0;
    }
  return do_send(r) ? 1 : 0;
}

int TRT_GUEST_ABI wininet_HttpSendRequestW(void* req, const u16* headers,
                                           u32 hdr_len, void* opt,
                                           u32 opt_len) {
  inet_rec* r = inet_rec_of(req);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "HttpSendRequest: bad handle");
    return 0;
  }
  if (headers && hdr_len > 0) {
    char headers8[2048];
    w2a(headers, headers8, sizeof(headers8));
    if (!wininet_HttpAddRequestHeadersA(req, headers8,
                                        (u32)strlen(headers8), 0))
      return 0;
  }
  if (opt && opt_len > 0)
    if (!body_append(r, opt, opt_len)) {
      inet_seterr(k_err_cannot_connect, "out of memory for request body");
      return 0;
    }
  return do_send(r) ? 1 : 0;
}

// INTERNET_BUFFERSA (guest ABI): header + body buffers for Ex variants.
struct inet_buffers_a {
  u32 dwStructSize;
  char* lpszHeader;
  u32 dwHeadersLength;
  u32 dwHeadersTotal;
  void* lpvBuffer;
  u32 dwBufferLength;
  u32 dwBufferTotal;
  u32 dwOffsetLow;
  u32 dwOffsetHigh;
};

int TRT_GUEST_ABI wininet_HttpSendRequestExA(void* req,
                                             struct inet_buffers_a* in,
                                             struct inet_buffers_a* out,
                                             u32 flags, uintptr_t ctx) {
  (void)out;
  (void)flags;
  (void)ctx;
  inet_rec* r = inet_rec_of(req);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "HttpSendRequestEx: bad handle");
    return 0;
  }
  // Buffer headers/body; the actual send happens at HttpEndRequest (after
  // InternetWriteFile chunks), matching the WinINet Ex flow.
  if (in) {
    if (in->lpszHeader && in->dwHeadersLength > 0)
      if (!wininet_HttpAddRequestHeadersA(req, in->lpszHeader,
                                          in->dwHeadersLength, 0))
        return 0;
    if (in->lpvBuffer && in->dwBufferLength > 0)
      if (!body_append(r, in->lpvBuffer, in->dwBufferLength)) {
        inet_seterr(k_err_cannot_connect, "out of memory for request body");
        return 0;
      }
  }
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_HttpEndRequestA(void* req,
                                          struct inet_buffers_a* out,
                                          u32 flags, uintptr_t ctx) {
  (void)out;
  (void)flags;
  (void)ctx;
  inet_rec* r = inet_rec_of(req);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "HttpEndRequest: bad handle");
    return 0;
  }
  if (r->sent) return 1;
  return do_send(r) ? 1 : 0;
}

int TRT_GUEST_ABI wininet_HttpEndRequestW(void* req, void* out, u32 flags,
                                          uintptr_t ctx) {
  return wininet_HttpEndRequestA(req, (struct inet_buffers_a*)out, flags, ctx);
}

int TRT_GUEST_ABI wininet_InternetWriteFile(void* file, const void* buf,
                                            u32 bytes, u32* written) {
  inet_rec* r = inet_rec_of(file);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "InternetWriteFile: bad handle");
    return 0;
  }
  if (r->sent) {
    // Headers already went out; we do not support mid-stream chunked writes.
    inet_seterr(k_err_cannot_connect,
                "InternetWriteFile after send is not supported");
    return 0;
  }
  if (!body_append(r, buf, bytes)) {
    inet_seterr(k_err_cannot_connect, "out of memory for request body");
    return 0;
  }
  if (written) *written = bytes;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetReadFile(void* file, void* buf, u32 bytes,
                                           u32* read) {
  inet_rec* r = inet_rec_of(file);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "InternetReadFile: bad handle");
    return 0;
  }
  if (!r->sent && !do_send(r)) return 0;
  if (!r->conn) {
    inet_seterr(k_err_cannot_connect, "InternetReadFile: no connection");
    return 0;
  }
  u32 got = 0;
  if (!trt_http_read(r->conn, (char*)buf, bytes, &got)) {
    inet_seterr((u32)trt_http_last_error(), "read failed");
    return 0;
  }
  if (read) *read = got;
  inet_seterr(0, nullptr);
  return 1;
}

struct inet_buffers_a;  // (declared above)
int TRT_GUEST_ABI wininet_InternetReadFileExA(void* file,
                                              struct inet_buffers_a* buf,
                                              u32 flags, uintptr_t ctx) {
  (void)flags;
  (void)ctx;
  if (!buf || !buf->lpvBuffer) {
    inet_seterr(k_err_invalid_parameter, "InternetReadFileEx: bad buffer");
    return 0;
  }
  u32 got = 0;
  int ok = wininet_InternetReadFile(file, buf->lpvBuffer, buf->dwBufferLength,
                                    &got);
  if (ok) buf->dwBufferLength = got;
  return ok;
}

int TRT_GUEST_ABI wininet_InternetReadFileExW(void* file, void* buf,
                                              u32 flags, uintptr_t ctx) {
  return wininet_InternetReadFileExA(file, (struct inet_buffers_a*)buf, flags,
                                     ctx);
}

int TRT_GUEST_ABI wininet_InternetQueryDataAvailable(void* file, u32* avail,
                                                     u32 flags,
                                                     uintptr_t ctx) {
  (void)flags;
  (void)ctx;
  inet_rec* r = inet_rec_of(file);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "InternetQueryDataAvailable: bad handle");
    return 0;
  }
  if (!r->sent && !do_send(r)) return 0;
  if (!r->conn) {
    inet_seterr(k_err_cannot_connect, "no connection");
    return 0;
  }
  if (avail) *avail = trt_http_available(r->conn);
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_HttpQueryInfoA(void* req, u32 info, void* buf,
                                         u32* len, u32* idx) {
  inet_rec* r = inet_rec_of(req);
  if (!r || r->kind != 2) {
    inet_seterr(k_err_invalid_handle, "HttpQueryInfo: bad handle");
    return 0;
  }
  if (!r->sent && !do_send(r)) return 0;
  if (!r->conn) {
    inet_seterr(k_err_cannot_connect, "HttpQueryInfo: no connection");
    return 0;
  }
  u32 query = info & 0xFFFFu;
  int want_number = (info & k_qry_flag_number) != 0;
  int want_req_headers = (info & k_qry_flag_request_headers) != 0;
  if (idx && *idx != 0) {
    inet_seterr(k_err_header_not_found, "header index out of range");
    return 0;
  }
  char val[4096];
  val[0] = 0;
  u32 num = 0;
  int is_num = 0;
  if (want_req_headers) {
    snprintf(val, sizeof(val), "%s", r->headers);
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
      inet_seterr(k_err_header_not_found, "no Content-Length");
      return 0;
    }
  } else if (query == k_qry_content_type) {
    char ct[256] = {0};
    if (trt_http_header(r->conn, "Content-Type", ct, sizeof(ct)))
      snprintf(val, sizeof(val), "%s", ct);
    else {
      inet_seterr(k_err_header_not_found, "no Content-Type");
      return 0;
    }
  } else if (query == k_qry_raw_headers || query == k_qry_raw_headers_crlf) {
    snprintf(val, sizeof(val), "HTTP/1.1 %d\r\n%s", r->status,
             r->conn->headers ? r->conn->headers : "");
  } else if (query == k_qry_version) {
    snprintf(val, sizeof(val), "HTTP/1.1");
  } else {
    // Generic header-by-name queries are not in the query enum; treat an
    // unknown level as "header not found" rather than inventing data.
    inet_seterr(k_err_header_not_found, "unknown HttpQueryInfo level");
    return 0;
  }
  if (want_number && is_num) {
    if (!buf || !len || *len < 4) {
      if (len) *len = 4;
      inet_seterr(k_err_insufficient_buffer, "HttpQueryInfo buffer too small");
      return 0;
    }
    *(u32*)buf = num;
    *len = 4;
    inet_seterr(0, nullptr);
    return 1;
  }
  u32 need = (u32)strlen(val) + 1;
  if (!buf || !len || *len < need) {
    if (len) *len = need;
    inet_seterr(k_err_insufficient_buffer, "HttpQueryInfo buffer too small");
    return 0;
  }
  memcpy(buf, val, need);
  *len = need - 1;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_HttpQueryInfoW(void* req, u32 info, void* buf,
                                         u32* len, u32* idx) {
  // Query as A (with the NUMBER flag intact), then convert the result.
  char val[4096];
  u32 alen = sizeof(val);
  u32 aidx = idx ? *idx : 0;
  int ok = wininet_HttpQueryInfoA(req, info, val, &alen, &aidx);
  if (!ok) return 0;
  if (info & k_qry_flag_number) {
    // The A call wrote the DWORD into val and set alen=4.
    if (!buf || !len || *len < 4) {
      if (len) *len = 4;
      inet_seterr(k_err_insufficient_buffer, "HttpQueryInfo buffer too small");
      return 0;
    }
    memcpy(buf, val, 4);
    *len = 4;
    return 1;
  }
  u32 need = alen + 1;  // UTF-16 chars
  if (!buf || !len || *len < need * 2) {
    if (len) *len = need * 2;
    inet_seterr(k_err_insufficient_buffer, "HttpQueryInfo buffer too small");
    return 0;
  }
  a2w(val, (u16*)buf, need);
  *len = alen * 2;
  return 1;
}

void* TRT_GUEST_ABI wininet_InternetOpenUrlA(void* h, const char* url,
                                             const char* headers,
                                             u32 hdr_len, u32 flags,
                                             uintptr_t ctx) {
  (void)flags;
  (void)ctx;
  inet_rec* parent = inet_rec_of(h);
  if (!parent || parent->kind != 0) {
    inet_seterr(k_err_invalid_handle, "InternetOpenUrl: bad HINTERNET");
    return nullptr;
  }
  if (!url) {
    inet_seterr(k_err_invalid_parameter, "InternetOpenUrl: NULL url");
    return nullptr;
  }
  struct trt_url_parts p;
  if (trt_url_crack(url, &p) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetOpenUrl: bad URL");
    return nullptr;
  }
  void* r = inet_alloc(2);
  if (!r) {
    inet_seterr(k_err_invalid_parameter, "out of WinINet handles");
    return nullptr;
  }
  inet_rec* rec = inet_rec_of(r);
  snprintf(rec->verb, sizeof(rec->verb), "GET");
  snprintf(rec->object, sizeof(rec->object), "%s", p.path);
  snprintf(rec->version, sizeof(rec->version), "HTTP/1.1");
  snprintf(rec->server, sizeof(rec->server), "%s", p.host);
  rec->port = p.port;
  rec->service = 3;
  rec->parent = h;
  rec->secure = p.is_https;
  snprintf(rec->url, sizeof(rec->url), "%s", url);
  if (headers && hdr_len > 0)
    wininet_HttpAddRequestHeadersA(r, headers, hdr_len, 0);
  if (!do_send(rec)) {
    inet_free(r);
    return nullptr;
  }
  return r;
}

void* TRT_GUEST_ABI wininet_InternetOpenUrlW(void* h, const u16* url,
                                             const u16* headers,
                                             u32 hdr_len, u32 flags,
                                             uintptr_t ctx) {
  char url8[1024], headers8[2048];
  w2a(url, url8, sizeof(url8));
  if (headers && hdr_len != 0xFFFFFFFFu) {
    // Bounded: the header string is hdr_len wide chars, not NUL-terminated.
    u16 tmp[1024];
    u32 n = hdr_len < 1023u ? hdr_len : 1023u;
    for (u32 i = 0; i < n; ++i) tmp[i] = headers[i];
    tmp[n] = 0;
    w2a(tmp, headers8, sizeof(headers8));
  } else {
    w2a(headers, headers8, sizeof(headers8));
  }
  return wininet_InternetOpenUrlA(h, url8, headers8,
                                  headers ? (u32)strlen(headers8) : 0, flags,
                                  ctx);
}

int TRT_GUEST_ABI wininet_InternetCanonicalizeUrlA(const char* url, char* out,
                                                   u32* out_len, u32 flags) {
  (void)flags;
  if (!url || !out_len) {
    inet_seterr(k_err_invalid_parameter, "InternetCanonicalizeUrl: bad args");
    return 0;
  }
  char tmp[1408];
  if (trt_url_canonicalize(url, tmp, sizeof(tmp)) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetCanonicalizeUrl: bad URL");
    return 0;
  }
  u32 need = (u32)strlen(tmp) + 1;
  if (!out || *out_len < need) {
    *out_len = need;
    inet_seterr(k_err_insufficient_buffer,
                "InternetCanonicalizeUrl buffer too small");
    return 0;
  }
  memcpy(out, tmp, need);
  *out_len = need - 1;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetCanonicalizeUrlW(const u16* url, u16* out,
                                                   u32* out_len, u32 flags) {
  char url8[1024];
  w2a(url, url8, sizeof(url8));
  char tmp[1408];
  u32 alen = sizeof(tmp);
  if (!wininet_InternetCanonicalizeUrlA(url8, tmp, &alen, flags)) return 0;
  u32 need = alen + 1;  // UTF-16 chars
  if (!out || !out_len || *out_len < need * 2) {
    if (out_len) *out_len = need * 2;
    inet_seterr(k_err_insufficient_buffer,
                "InternetCanonicalizeUrl buffer too small");
    return 0;
  }
  a2w(tmp, out, need);
  *out_len = alen * 2;
  return 1;
}

int TRT_GUEST_ABI wininet_InternetCrackUrlA(const char* url, u32 len,
                                            u32 flags, void* comp) {
  (void)len;
  (void)flags;
  if (!url || !comp) {
    inet_seterr(k_err_invalid_parameter, "InternetCrackUrl: bad args");
    return 0;
  }
  struct trt_url_parts p;
  if (trt_url_crack(url, &p) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetCrackUrl: bad URL");
    return 0;
  }
  struct url_comp_a* c = (struct url_comp_a*)comp;
  if (!fill_url_comp_a(c, &p, url)) return 0;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetCrackUrlW(const u16* url, u32 len,
                                            u32 flags, void* comp) {
  (void)len;
  (void)flags;
  char url8[1024];
  w2a(url, url8, sizeof(url8));
  if (!url || !comp) {
    inet_seterr(k_err_invalid_parameter, "InternetCrackUrl: bad args");
    return 0;
  }
  struct trt_url_parts p;
  if (trt_url_crack(url8, &p) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetCrackUrl: bad URL");
    return 0;
  }
  struct url_comp_w* c = (struct url_comp_w*)comp;
  if (!c || c->dwStructSize < sizeof(*c)) {
    inet_seterr(k_err_invalid_parameter, "InternetCrackUrl: bad struct");
    return 0;
  }
  // Reuse the A filler into scratch buffers, then convert.
  char scheme[16], host[256], user[128], pass[128], path[1024], extra[1024];
  snprintf(scheme, sizeof(scheme), "%s", p.scheme);
  snprintf(host, sizeof(host), "%s", p.host);
  snprintf(user, sizeof(user), "%s", p.user);
  snprintf(pass, sizeof(pass), "%s", p.pass);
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
      {c->lpszScheme, c->dwSchemeLength, scheme, &c->dwSchemeLength},
      {c->lpszHostName, c->dwHostNameLength, host, &c->dwHostNameLength},
      {c->lpszUserName, c->dwUserNameLength, user, &c->dwUserNameLength},
      {c->lpszPassword, c->dwPasswordLength, pass, &c->dwPasswordLength},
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
      inet_seterr(k_err_insufficient_buffer, "URL component buffer too small");
      return 0;
    }
    a2w(fields[i].val, fields[i].buf, need);
    *fields[i].outlen = need - 1;
  }
  c->nScheme = scheme_to_enum(p.scheme);
  c->nPort = p.port;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetCreateUrlA(void* comp, u32 flags,
                                             char* out, u32* out_len) {
  (void)flags;
  if (!comp || !out_len) {
    inet_seterr(k_err_invalid_parameter, "InternetCreateUrl: bad args");
    return 0;
  }
  struct url_comp_a* c = (struct url_comp_a*)comp;
  if (c->dwStructSize < sizeof(*c)) {
    inet_seterr(k_err_invalid_parameter, "InternetCreateUrl: bad struct");
    return 0;
  }
  struct trt_url_parts p;
  memset(&p, 0, sizeof(p));
  if (c->lpszScheme) snprintf(p.scheme, sizeof(p.scheme), "%s", c->lpszScheme);
  if (c->lpszHostName)
    snprintf(p.host, sizeof(p.host), "%s", c->lpszHostName);
  if (c->lpszUserName)
    snprintf(p.user, sizeof(p.user), "%s", c->lpszUserName);
  if (c->lpszPassword)
    snprintf(p.pass, sizeof(p.pass), "%s", c->lpszPassword);
  if (c->lpszUrlPath)
    snprintf(p.path, sizeof(p.path), "%s", c->lpszUrlPath);
  if (c->lpszExtraInfo) {
    size_t plen = strlen(p.path);
    snprintf(p.path + plen, sizeof(p.path) - plen, "%s", c->lpszExtraInfo);
  }
  p.port = c->nPort;
  if (p.scheme[0] == 0) snprintf(p.scheme, sizeof(p.scheme), "http");
  if (p.port == 0)
    p.port = strcmp(p.scheme, "https") == 0 ? 443 : 80;
  p.is_https = strcmp(p.scheme, "https") == 0;
  char tmp[1408];
  if (trt_url_create(&p, tmp, sizeof(tmp)) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetCreateUrl: bad components");
    return 0;
  }
  u32 need = (u32)strlen(tmp) + 1;
  if (!out || *out_len < need) {
    *out_len = need;
    inet_seterr(k_err_insufficient_buffer, "InternetCreateUrl buffer too small");
    return 0;
  }
  memcpy(out, tmp, need);
  *out_len = need - 1;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetCombineUrlA(const char* base,
                                              const char* relative, char* out,
                                              u32* out_len, u32 flags) {
  (void)flags;
  if (!base || !relative || !out_len) {
    inet_seterr(k_err_invalid_parameter, "InternetCombineUrl: bad args");
    return 0;
  }
  struct trt_url_parts bp;
  if (trt_url_crack(base, &bp) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetCombineUrl: bad base URL");
    return 0;
  }
  char combined[1408];
  if (strstr(relative, "://")) {
    snprintf(combined, sizeof(combined), "%s", relative);
  } else if (relative[0] == '/') {
    snprintf(combined, sizeof(combined), "%s://%s%s", bp.scheme, bp.host,
             relative);
    if (bp.port != 80 && bp.port != 443 && bp.port != 21) {
      // rebuild with the port
      snprintf(combined, sizeof(combined), "%s://%s:%u%s", bp.scheme, bp.host,
               bp.port, relative);
    }
  } else {
    // Merge with the base path's directory, then canonicalize (.. / .).
    const char* slash = strrchr(bp.path, '/');
    char dir[1024];
    if (slash) {
      size_t dlen = (size_t)(slash - bp.path) + 1;
      if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
      memcpy(dir, bp.path, dlen);
      dir[dlen] = 0;
    } else {
      snprintf(dir, sizeof(dir), "/");
    }
    snprintf(combined, sizeof(combined), "%s://%s%s%s", bp.scheme, bp.host,
             dir, relative);
    if (bp.port != 80 && bp.port != 443 && bp.port != 21) {
      snprintf(combined, sizeof(combined), "%s://%s:%u%s%s", bp.scheme,
               bp.host, bp.port, dir, relative);
    }
  }
  // Canonicalize to resolve ".." / "." segments.
  char canon[1408];
  if (trt_url_canonicalize(combined, canon, sizeof(canon)) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetCombineUrl: bad result");
    return 0;
  }
  u32 need = (u32)strlen(canon) + 1;
  if (!out || *out_len < need) {
    *out_len = need;
    inet_seterr(k_err_insufficient_buffer,
                "InternetCombineUrl buffer too small");
    return 0;
  }
  memcpy(out, canon, need);
  *out_len = need - 1;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetGetConnectedState(u32* flags, u32 reserved) {
  (void)reserved;
  // Real probe: a TCP connect to a public DNS server with a 1s timeout.
  int up = trt_net_probe("8.8.8.8", 53, 1000);
  if (flags) *flags = up ? 0x01u : 0;  // INTERNET_CONNECTION_LAN
  inet_seterr(0, nullptr);
  return up ? 1 : 0;
}

int TRT_GUEST_ABI wininet_InternetGetConnectedStateExA(u32* flags, char* name,
                                                       u32 name_len,
                                                       u32 reserved) {
  (void)name;
  (void)name_len;
  (void)reserved;
  return wininet_InternetGetConnectedState(flags, 0);
}

int TRT_GUEST_ABI wininet_InternetGetConnectedStateExW(u32* flags, u16* name,
                                                       u32 name_len,
                                                       u32 reserved) {
  (void)name;
  (void)name_len;
  (void)reserved;
  return wininet_InternetGetConnectedState(flags, 0);
}

int TRT_GUEST_ABI wininet_InternetSetOptionA(void* h, u32 option, void* buf,
                                             u32 len) {
  inet_rec* r = inet_rec_of(h);
  if (!r) {
    inet_seterr(k_err_invalid_handle, "InternetSetOption: bad handle");
    return 0;
  }
  if (!buf) {
    inet_seterr(k_err_invalid_parameter, "InternetSetOption: NULL buffer");
    return 0;
  }
  switch (option) {
    case k_opt_connect_timeout:
      if (len < 4) break;
      r->connect_timeout_ms = *(u32*)buf;
      inet_seterr(0, nullptr);
      return 1;
    case k_opt_send_timeout:
      if (len < 4) break;
      r->send_timeout_ms = *(u32*)buf;
      inet_seterr(0, nullptr);
      return 1;
    case k_opt_receive_timeout:
    case k_opt_data_receive_timeout:
      if (len < 4) break;
      r->recv_timeout_ms = *(u32*)buf;
      inet_seterr(0, nullptr);
      return 1;
    case k_opt_username:
      snprintf(r->user, sizeof(r->user), "%s", (const char*)buf);
      inet_seterr(0, nullptr);
      return 1;
    case k_opt_password:
      snprintf(r->pass, sizeof(r->pass), "%s", (const char*)buf);
      inet_seterr(0, nullptr);
      return 1;
    case k_opt_user_agent:
      snprintf(r->agent, sizeof(r->agent), "%s", (const char*)buf);
      inet_seterr(0, nullptr);
      return 1;
    case k_opt_proxy: {
      // INTERNET_PROXY_INFOA: dwAccessType, lpszProxy, lpszProxyBypass
      struct proxy_info_a {
        u32 access;
        const char* proxy;
        const char* bypass;
      };
      struct proxy_info_a* pi = (struct proxy_info_a*)buf;
      r->access_type = pi->access;
      if (pi->proxy) {
        const char* colon = strrchr(pi->proxy, ':');
        if (colon && strchr(colon + 1, '.') == nullptr) {
          size_t plen = (size_t)(colon - pi->proxy);
          if (plen >= sizeof(r->proxy)) plen = sizeof(r->proxy) - 1;
          memcpy(r->proxy, pi->proxy, plen);
          r->proxy[plen] = 0;
          r->proxy_port = (u16)atoi(colon + 1);
        } else {
          snprintf(r->proxy, sizeof(r->proxy), "%s", pi->proxy);
        }
      }
      inet_seterr(0, nullptr);
      return 1;
    }
    default:
      break;
  }
  inet_seterr(k_err_invalid_option, "InternetSetOption: unknown option");
  return 0;
}

int TRT_GUEST_ABI wininet_InternetSetOptionW(void* h, u32 option, void* buf,
                                             u32 len) {
  if (option == k_opt_username || option == k_opt_password ||
      option == k_opt_user_agent) {
    char buf8[256];
    w2a((const u16*)buf, buf8, sizeof(buf8));
    return wininet_InternetSetOptionA(h, option, buf8, (u32)strlen(buf8) + 1);
  }
  if (option == k_opt_proxy && buf) {
    // INTERNET_PROXY_INFOW: dwAccessType, lpszProxy, lpszProxyBypass (u16*).
    struct proxy_info_w {
      u32 access;
      const u16* proxy;
      const u16* bypass;
    };
    struct proxy_info_w* pi = (struct proxy_info_w*)buf;
    char proxy8[256], bypass8[256];
    w2a(pi->proxy, proxy8, sizeof(proxy8));
    w2a(pi->bypass, bypass8, sizeof(bypass8));
    struct proxy_info_a {
      u32 access;
      const char* proxy;
      const char* bypass;
    };
    struct proxy_info_a pia;
    pia.access = pi->access;
    pia.proxy = proxy8;
    pia.bypass = bypass8;
    return wininet_InternetSetOptionA(h, option, &pia, sizeof(pia));
  }
  return wininet_InternetSetOptionA(h, option, buf, len);
}

int TRT_GUEST_ABI wininet_InternetQueryOptionA(void* h, u32 option, void* buf,
                                               u32* len) {
  inet_rec* r = inet_rec_of(h);
  if (!r || !len) {
    inet_seterr(k_err_invalid_handle, "InternetQueryOption: bad handle");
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
    case k_opt_data_receive_timeout:
      num = r->recv_timeout_ms;
      is_num = 1;
      break;
    case k_opt_username:
      str = r->user;
      break;
    case k_opt_password:
      str = r->pass;
      break;
    case k_opt_user_agent:
      str = r->agent;
      break;
    default:
      inet_seterr(k_err_invalid_option, "InternetQueryOption: unknown option");
      return 0;
  }
  if (is_num) {
    if (!buf || *len < 4) {
      *len = 4;
      inet_seterr(k_err_insufficient_buffer,
                  "InternetQueryOption buffer too small");
      return 0;
    }
    *(u32*)buf = num;
    *len = 4;
    inet_seterr(0, nullptr);
    return 1;
  }
  u32 need = (u32)strlen(str) + 1;
  if (!buf || *len < need) {
    *len = need;
    inet_seterr(k_err_insufficient_buffer,
                "InternetQueryOption buffer too small");
    return 0;
  }
  memcpy(buf, str, need);
  *len = need - 1;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetQueryOptionW(void* h, u32 option, void* buf,
                                               u32* len) {
  char tmp[256];
  u32 alen = sizeof(tmp);
  if (!wininet_InternetQueryOptionA(h, option, tmp, &alen)) return 0;
  if (option == k_opt_connect_timeout || option == k_opt_send_timeout ||
      option == k_opt_receive_timeout || option == k_opt_data_receive_timeout) {
    if (!buf || !len || *len < 4) {
      if (len) *len = 4;
      inet_seterr(k_err_insufficient_buffer,
                  "InternetQueryOption buffer too small");
      return 0;
    }
    memcpy(buf, tmp, 4);
    *len = 4;
    return 1;
  }
  u32 need = alen + 1;
  if (!buf || !len || *len < need * 2) {
    if (len) *len = need * 2;
    inet_seterr(k_err_insufficient_buffer,
                "InternetQueryOption buffer too small");
    return 0;
  }
  a2w(tmp, (u16*)buf, need);
  *len = alen * 2;
  return 1;
}

u32 TRT_GUEST_ABI wininet_InternetSetStatusCallback(void* h, void* cb) {
  inet_rec* r = inet_rec_of(h);
  if (!r) {
    inet_seterr(k_err_invalid_handle, "InternetSetStatusCallback: bad handle");
    return 0;
  }
  u32 prev = (u32)(uintptr_t)r->status_cb;
  r->status_cb = cb;
  // Stored, never fired: the bridge has no guest-callback invocation path.
  // A game that depends on async notifications will see no events.
  inet_seterr(0, nullptr);
  return prev;
}

int TRT_GUEST_ABI wininet_InternetCloseHandle(void* h) {
  if (!inet_valid(h)) {
    inet_seterr(k_err_invalid_handle, "InternetCloseHandle: bad handle");
    return 0;
  }
  inet_free(h);
  inet_seterr(0, nullptr);
  return 1;
}

u32 TRT_GUEST_ABI wininet_InternetAttemptConnect(u32 reserved) {
  (void)reserved;
  int up = trt_net_probe("8.8.8.8", 53, 1000);
  if (up) {
    inet_seterr(0, nullptr);
    return 0;  // ERROR_SUCCESS
  }
  inet_seterr(k_err_cannot_connect, "InternetAttemptConnect: no network");
  return k_err_cannot_connect;
}

int TRT_GUEST_ABI wininet_InternetCheckConnectionA(const char* url, u32 flags,
                                                   u32 reserved) {
  (void)flags;
  (void)reserved;
  if (!url) {
    inet_seterr(k_err_invalid_parameter, "InternetCheckConnection: NULL url");
    return 0;
  }
  struct trt_url_parts p;
  if (trt_url_crack(url, &p) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetCheckConnection: bad URL");
    return 0;
  }
  int up = trt_net_probe(p.host, p.port, 2000);
  if (up) {
    inet_seterr(0, nullptr);
    return 1;
  }
  inet_seterr(k_err_cannot_connect, "InternetCheckConnection: host down");
  return 0;
}

int TRT_GUEST_ABI wininet_InternetCheckConnectionW(const u16* url, u32 flags,
                                                   u32 reserved) {
  char url8[1024];
  w2a(url, url8, sizeof(url8));
  return wininet_InternetCheckConnectionA(url8, flags, reserved);
}

// SYSTEMTIME (guest ABI): 8 x u16.
struct sys_time {
  u16 year, month, dow, day, hour, minute, second, ms;
};

int TRT_GUEST_ABI wininet_InternetTimeFromSystemTime(const struct sys_time* st,
                                                     u32 format, char* out,
                                                     u32* out_len) {
  (void)format;  // only RFC1123 is supported
  if (!st || !out || !out_len) {
    inet_seterr(k_err_invalid_parameter, "InternetTimeFromSystemTime: bad args");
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
  u32 need = (u32)strlen(tmp) + 1;
  if (*out_len < need) {
    *out_len = need;
    inet_seterr(k_err_insufficient_buffer,
                "InternetTimeFromSystemTime buffer too small");
    return 0;
  }
  memcpy(out, tmp, need);
  *out_len = need - 1;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetTimeToSystemTime(const char* str,
                                                   struct sys_time* out,
                                                   u32 reserved) {
  (void)reserved;
  if (!str || !out) {
    inet_seterr(k_err_invalid_parameter, "InternetTimeToSystemTime: bad args");
    return 0;
  }
  // "Wed, 09 Dec 2026 19:00:00 GMT"
  char day_name[8], mon_name[8];
  int day = 0, year = 0, hour = 0, min = 0, sec = 0;
  if (sscanf(str, "%7[^,], %d %7s %d %d:%d:%d", day_name, &day, mon_name,
             &year, &hour, &min, &sec) != 7) {
    inet_seterr(k_err_invalid_parameter, "InternetTimeToSystemTime: bad date");
    return 0;
  }
  static const char* k_months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  int month = 0;
  for (int i = 0; i < 12; ++i)
    if (strncmp(mon_name, k_months[i], 3) == 0) month = i + 1;
  if (month == 0) {
    inet_seterr(k_err_invalid_parameter, "InternetTimeToSystemTime: bad month");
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
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetGetLastResponseInfoA(u32* err, char* buf,
                                                       u32* len) {
  if (err) *err = g_inet_lasterr;
  u32 need = (u32)strlen(g_last_resp_text) + 1;
  if (!buf || !len || *len < need) {
    if (len) *len = need;
    return 0;
  }
  memcpy(buf, g_last_resp_text, need);
  *len = need - 1;
  return 1;
}

int TRT_GUEST_ABI wininet_InternetGetLastResponseInfoW(u32* err, u16* buf,
                                                       u32* len) {
  if (err) *err = g_inet_lasterr;
  u32 need = (u32)strlen(g_last_resp_text) + 1;
  if (!buf || !len || *len < need * 2) {
    if (len) *len = need * 2;
    return 0;
  }
  a2w(g_last_resp_text, buf, need);
  *len = (need - 1) * 2;
  return 1;
}

// ---- cookies ----
int TRT_GUEST_ABI wininet_InternetGetCookieExA(const char* url, const char* name,
                                               char* data, u32* size,
                                               u32 flags, void* reserved) {
  (void)name;
  (void)flags;
  (void)reserved;
  if (!url || !size) {
    inet_seterr(k_err_invalid_parameter, "InternetGetCookieEx: bad args");
    return 0;
  }
  struct trt_url_parts p;
  if (trt_url_crack(url, &p) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetGetCookieEx: bad URL");
    return 0;
  }
  char tmp[2048];
  cookie_header_for(p.host, p.path, tmp, sizeof(tmp));
  u32 need = (u32)strlen(tmp) + 1;
  if (!data || *size < need) {
    *size = need;
    inet_seterr(k_err_insufficient_buffer, "cookie buffer too small");
    return 0;
  }
  memcpy(data, tmp, need);
  *size = need - 1;
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetGetCookieExW(const u16* url, const u16* name,
                                               u16* data, u32* size,
                                               u32 flags, void* reserved) {
  char url8[1024], name8[128];
  w2a(url, url8, sizeof(url8));
  w2a(name, name8, sizeof(name8));
  char tmp[2048];
  u32 alen = sizeof(tmp);
  if (!wininet_InternetGetCookieExA(url8, name8, tmp, &alen, flags, reserved))
    return 0;
  u32 need = alen + 1;
  if (!data || !size || *size < need * 2) {
    if (size) *size = need * 2;
    inet_seterr(k_err_insufficient_buffer, "cookie buffer too small");
    return 0;
  }
  a2w(tmp, data, need);
  *size = alen * 2;
  return 1;
}

int TRT_GUEST_ABI wininet_InternetSetCookieExA(const char* url,
                                               const char* name,
                                               const char* data, u32 flags,
                                               uintptr_t reserved) {
  (void)name;
  (void)flags;
  (void)reserved;
  if (!url || !data) {
    inet_seterr(k_err_invalid_parameter, "InternetSetCookieEx: bad args");
    return 0;
  }
  struct trt_url_parts p;
  if (trt_url_crack(url, &p) != TRT_HTTP_E_OK) {
    inet_seterr(k_err_invalid_parameter, "InternetSetCookieEx: bad URL");
    return 0;
  }
  cookie_from_set_cookie(p.host, p.path, data);
  inet_seterr(0, nullptr);
  return 1;
}

int TRT_GUEST_ABI wininet_InternetSetCookieExW(const u16* url, const u16* name,
                                               const u16* data, u32 flags,
                                               uintptr_t reserved) {
  char url8[1024], name8[128], data8[1024];
  w2a(url, url8, sizeof(url8));
  w2a(name, name8, sizeof(name8));
  w2a(data, data8, sizeof(data8));
  return wininet_InternetSetCookieExA(url8, name8, data8, flags, reserved);
}

int TRT_GUEST_ABI wininet_InternetGetCookieA(const char* url, const char* name,
                                             char* data, u32* size) {
  return wininet_InternetGetCookieExA(url, name, data, size, 0, nullptr);
}

int TRT_GUEST_ABI wininet_InternetGetCookieW(const u16* url, const u16* name,
                                             u16* data, u32* size) {
  return wininet_InternetGetCookieExW(url, name, data, size, 0, nullptr);
}

int TRT_GUEST_ABI wininet_InternetSetCookieA(const char* url,
                                             const char* name,
                                             const char* data) {
  return wininet_InternetSetCookieExA(url, name, data, 0, 0);
}

int TRT_GUEST_ABI wininet_InternetSetCookieW(const u16* url, const u16* name,
                                             const u16* data) {
  return wininet_InternetSetCookieExW(url, name, data, 0, 0);
}

// ---- FTP / Gopher / URL cache: honest errors, no fake success ----
int TRT_GUEST_ABI wininet_FtpGetFileA(void* /*s*/, const char* /*remote*/,
                                      const char* /*local*/, int /*fail*/,
                                      u32 /*attr*/, u32 /*flags*/,
                                      uintptr_t /*ctx*/) {
  log_line("wininet: FtpGetFileA -> FALSE (FTP is not implemented)");
  inet_seterr(k_err_cannot_connect, "FTP is not implemented");
  return 0;
}

int TRT_GUEST_ABI wininet_FtpPutFileA(void* /*s*/, const char* /*local*/,
                                      const char* /*remote*/, u32 /*flags*/,
                                      uintptr_t /*ctx*/) {
  log_line("wininet: FtpPutFileA -> FALSE (FTP is not implemented)");
  inet_seterr(k_err_cannot_connect, "FTP is not implemented");
  return 0;
}

int TRT_GUEST_ABI wininet_FtpFindFirstFileA(void* /*s*/, const char* /*file*/,
                                            void* /*data*/, u32 /*flags*/,
                                            uintptr_t /*ctx*/) {
  log_line("wininet: FtpFindFirstFileA -> FALSE (FTP is not implemented)");
  inet_seterr(k_err_cannot_connect, "FTP is not implemented");
  return 0;
}

int TRT_GUEST_ABI wininet_InternetFindNextFileA(void* /*h*/, void* /*data*/) {
  inet_seterr(k_err_no_more_items, "no more files");
  return 0;
}

int trt_bridge_register_wininet(void) {
  static const trt_named_fn k_fns[] = {
      {"InternetOpenW", (void*)&wininet_InternetOpenW},
      {"InternetOpenA", (void*)&wininet_InternetOpenA},
      {"InternetConnectW", (void*)&wininet_InternetConnectW},
      {"InternetConnectA", (void*)&wininet_InternetConnectA},
      {"HttpOpenRequestW", (void*)&wininet_HttpOpenRequestW},
      {"HttpOpenRequestA", (void*)&wininet_HttpOpenRequestA},
      {"HttpAddRequestHeadersA", (void*)&wininet_HttpAddRequestHeadersA},
      {"HttpAddRequestHeadersW", (void*)&wininet_HttpAddRequestHeadersW},
      {"HttpSendRequestW", (void*)&wininet_HttpSendRequestW},
      {"HttpSendRequestA", (void*)&wininet_HttpSendRequestA},
      {"HttpSendRequestExA", (void*)&wininet_HttpSendRequestExA},
      {"HttpEndRequestA", (void*)&wininet_HttpEndRequestA},
      {"HttpEndRequestW", (void*)&wininet_HttpEndRequestW},
      {"InternetReadFile", (void*)&wininet_InternetReadFile},
      {"InternetReadFileExA", (void*)&wininet_InternetReadFileExA},
      {"InternetReadFileExW", (void*)&wininet_InternetReadFileExW},
      {"InternetQueryDataAvailable", (void*)&wininet_InternetQueryDataAvailable},
      {"InternetWriteFile", (void*)&wininet_InternetWriteFile},
      {"InternetCloseHandle", (void*)&wininet_InternetCloseHandle},
      {"HttpQueryInfoA", (void*)&wininet_HttpQueryInfoA},
      {"HttpQueryInfoW", (void*)&wininet_HttpQueryInfoW},
      {"InternetOpenUrlA", (void*)&wininet_InternetOpenUrlA},
      {"InternetOpenUrlW", (void*)&wininet_InternetOpenUrlW},
      {"InternetCanonicalizeUrlA", (void*)&wininet_InternetCanonicalizeUrlA},
      {"InternetCanonicalizeUrlW", (void*)&wininet_InternetCanonicalizeUrlW},
      {"InternetCrackUrlA", (void*)&wininet_InternetCrackUrlA},
      {"InternetCrackUrlW", (void*)&wininet_InternetCrackUrlW},
      {"InternetCreateUrlA", (void*)&wininet_InternetCreateUrlA},
      {"InternetCombineUrlA", (void*)&wininet_InternetCombineUrlA},
      {"InternetGetConnectedState", (void*)&wininet_InternetGetConnectedState},
      {"InternetGetConnectedStateExA",
       (void*)&wininet_InternetGetConnectedStateExA},
      {"InternetGetConnectedStateExW",
       (void*)&wininet_InternetGetConnectedStateExW},
      {"InternetSetOptionA", (void*)&wininet_InternetSetOptionA},
      {"InternetSetOptionW", (void*)&wininet_InternetSetOptionW},
      {"InternetQueryOptionA", (void*)&wininet_InternetQueryOptionA},
      {"InternetQueryOptionW", (void*)&wininet_InternetQueryOptionW},
      {"InternetSetStatusCallback", (void*)&wininet_InternetSetStatusCallback},
      // Run 96 Outlast: the A/W macro forms are the real exports.
      {"InternetSetStatusCallbackA", (void*)&wininet_InternetSetStatusCallback},
      {"InternetSetStatusCallbackW", (void*)&wininet_InternetSetStatusCallback},
      {"InternetAttemptConnect", (void*)&wininet_InternetAttemptConnect},
      {"InternetCheckConnectionA", (void*)&wininet_InternetCheckConnectionA},
      {"InternetCheckConnectionW", (void*)&wininet_InternetCheckConnectionW},
      {"InternetTimeFromSystemTime", (void*)&wininet_InternetTimeFromSystemTime},
      {"InternetTimeToSystemTime", (void*)&wininet_InternetTimeToSystemTime},
      {"InternetGetLastResponseInfoA",
       (void*)&wininet_InternetGetLastResponseInfoA},
      {"InternetGetLastResponseInfoW",
       (void*)&wininet_InternetGetLastResponseInfoW},
      {"InternetGetCookieExA", (void*)&wininet_InternetGetCookieExA},
      {"InternetGetCookieExW", (void*)&wininet_InternetGetCookieExW},
      {"InternetSetCookieExA", (void*)&wininet_InternetSetCookieExA},
      {"InternetSetCookieExW", (void*)&wininet_InternetSetCookieExW},
      {"InternetGetCookieA", (void*)&wininet_InternetGetCookieA},
      {"InternetGetCookieW", (void*)&wininet_InternetGetCookieW},
      {"InternetSetCookieA", (void*)&wininet_InternetSetCookieA},
      {"InternetSetCookieW", (void*)&wininet_InternetSetCookieW},
      {"FtpGetFileA", (void*)&wininet_FtpGetFileA},
      {"FtpPutFileA", (void*)&wininet_FtpPutFileA},
      {"FtpFindFirstFileA", (void*)&wininet_FtpFindFirstFileA},
      {"InternetFindNextFileA", (void*)&wininet_InternetFindNextFileA},
  };
  trt_module_register("wininet.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
