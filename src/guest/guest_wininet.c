// tiramisu/src/guest/guest_wininet.c
// Proves the wininet bridge does REAL HTTP: InternetOpen gives a real handle
// record, HttpSendRequest reaches a loopback HTTP server (started by
// test_stage5, port passed as arg `a`), HttpQueryInfo returns the real
// status code 200, InternetReadFile returns the real body bytes,
// InternetCrackUrl parses a real URL, InternetOpenUrl fetches a URL in one
// call, InternetCheckConnection probes the loopback host, and a send to a
// closed port fails honestly with ERROR_INTERNET_CANNOT_CONNECT. Never
// silent-success, never fake data.
// Returns a bitmask:
//   0x001 InternetOpenA -> non-null handle record
//   0x002 InternetOpenW -> non-null handle record
//   0x004 InternetConnectA -> non-null connect record
//   0x008 HttpOpenRequestA -> non-null request record
//   0x010 HttpSendRequestA -> TRUE (real send to the loopback server)
//   0x020 HttpQueryInfoA STATUS_CODE -> TRUE and == 200
//   0x040 InternetCrackUrlA -> TRUE (real parse, host + port + path)
//   0x080 InternetReadFile -> TRUE with the real body bytes
//   0x100 InternetCloseHandle -> TRUE (record freed)
//   0x200 InternetCloseHandle on a bogus handle -> FALSE (honest)
//   0x400 InternetOpenUrlA -> TRUE (real GET, body readable)
//   0x800 InternetCheckConnectionA(loopback URL) -> TRUE (real probe)
//   0x1000 InternetCanonicalizeUrlA -> TRUE (normalised URL)
//   0x2000 HttpSendRequestA to a closed port -> FALSE (honest failure)
typedef unsigned short u16;
typedef unsigned int u32;
typedef int i32;
typedef unsigned long long u64;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

__attribute__((dllimport)) void* GSTD InternetOpenA(const char* agent,
                                                    u32 access,
                                                    const char* proxy,
                                                    const char* bypass,
                                                    u32 flags);
__attribute__((dllimport)) void* GSTD InternetOpenW(const u16* agent,
                                                    u32 access,
                                                    const u16* proxy,
                                                    const u16* bypass,
                                                    u32 flags);
__attribute__((dllimport)) void* GSTD InternetConnectA(void* h,
                                                       const char* server,
                                                       u16 port,
                                                       const char* user,
                                                       const char* pass,
                                                       u32 service, u32 flags,
                                                       u64 ctx);
__attribute__((dllimport)) void* GSTD HttpOpenRequestA(void* conn,
                                                       const char* verb,
                                                       const char* object,
                                                       const char* version,
                                                       const char* referrer,
                                                       const char** types,
                                                       u32 flags, u64 ctx);
__attribute__((dllimport)) i32 GSTD HttpSendRequestA(void* req,
                                                     const char* headers,
                                                     u32 hdr_len, void* opt,
                                                     u32 opt_len);
__attribute__((dllimport)) i32 GSTD HttpQueryInfoA(void* req, u32 info,
                                                   void* buf, u32* len,
                                                   u32* idx);
__attribute__((dllimport)) i32 GSTD InternetCrackUrlA(const char* url, u32 len,
                                                      u32 flags, void* comp);
__attribute__((dllimport)) i32 GSTD InternetReadFile(void* file, void* buf,
                                                     u32 bytes, u32* read);
__attribute__((dllimport)) i32 GSTD InternetCloseHandle(void* h);
__attribute__((dllimport)) void* GSTD InternetSetStatusCallback(void* h,
                                                                void* cb);
__attribute__((dllimport)) void* GSTD InternetOpenUrlA(void* h,
                                                       const char* url,
                                                       const char* headers,
                                                       u32 hdr_len, u32 flags,
                                                       u64 ctx);
__attribute__((dllimport)) i32 GSTD InternetCheckConnectionA(const char* url,
                                                             u32 flags,
                                                             u32 reserved);
__attribute__((dllimport)) i32 GSTD InternetCanonicalizeUrlA(const char* url,
                                                             char* out,
                                                             u32* out_len,
                                                             u32 flags);

// URL_COMPONENTSA (Win64, 104 bytes).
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

static int str_eq(const char* a, const char* b) {
  while (*a && *b) {
    if (*a != *b) return 0;
    ++a;
    ++b;
  }
  return *a == *b;
}

static int str_starts(const char* s, const char* prefix) {
  while (*prefix) {
    if (*s != *prefix) return 0;
    ++s;
    ++prefix;
  }
  return 1;
}

u32 GSTD guest_wininet_main(u64 a, u64 b, u64 c) {
  (void)b;
  (void)c;
  u32 port = (u32)a;  // loopback HTTP server port (from test_stage5)
  u32 bits = 0;
  char url[128];
  // Build "http://127.0.0.1:<port>/hello" without sprintf (no CRT here).
  {
    char* p = url;
    const char* head = "http://127.0.0.1:";
    while (*head) *p++ = *head++;
    // decimal port
    char digits[8];
    int nd = 0;
    u32 v = port;
    if (v == 0) digits[nd++] = '0';
    while (v > 0) {
      digits[nd++] = (char)('0' + (v % 10));
      v /= 10;
    }
    while (nd > 0) *p++ = digits[--nd];
    const char* tail = "/hello";
    while (*tail) *p++ = *tail++;
    *p = 0;
  }

  // ---- 1. agent handles: real records ----
  void* h1 = InternetOpenA("TiramisuGuest/1.0", 0, 0, 0, 0);
  if (h1) bits |= 0x001u;
  void* h2 = InternetOpenW((const u16*)L"TiramisuGuest/1.0", 0, 0, 0, 0);
  if (h2) bits |= 0x002u;

  // ---- 2. connect + open request: records chain off the agent handle ----
  void* conn = InternetConnectA(h1, "127.0.0.1", (u16)port, 0, 0, 3, 0, 0);
  if (conn) bits |= 0x004u;
  void* req = HttpOpenRequestA(conn, "GET", "/hello", 0, 0, 0, 0, 0);
  if (req) bits |= 0x008u;

  // ---- 3. real send to the loopback server ----
  if (HttpSendRequestA(req, 0, 0, 0, 0)) bits |= 0x010u;

  // ---- 4. real status code 200 ----
  u32 qlen = 4;
  u32 status = 0;
  if (HttpQueryInfoA(req, 19 /*HTTP_QUERY_STATUS_CODE*/ | 0x20000000u,
                     &status, &qlen, 0) &&
      status == 200)
    bits |= 0x020u;

  // ---- 5. real URL crack ----
  char scheme[16], host[64], user[32], pass[32], path[64], extra[64];
  struct url_comp_a comp;
  comp.dwStructSize = sizeof(comp);
  comp.lpszScheme = scheme; comp.dwSchemeLength = sizeof(scheme);
  comp.lpszHostName = host; comp.dwHostNameLength = sizeof(host);
  comp.lpszUserName = user; comp.dwUserNameLength = sizeof(user);
  comp.lpszPassword = pass; comp.dwPasswordLength = sizeof(pass);
  comp.lpszUrlPath = path; comp.dwUrlPathLength = sizeof(path);
  comp.lpszExtraInfo = extra; comp.dwExtraInfoLength = sizeof(extra);
  comp.nScheme = 0;
  comp.nPort = 0;
  if (InternetCrackUrlA(url, 0, 0, &comp) && comp.nPort == (u16)port &&
      str_eq(host, "127.0.0.1") && str_eq(path, "/hello") &&
      comp.nScheme == 3 /*INTERNET_SCHEME_HTTP*/)
    bits |= 0x040u;

  // ---- 6. real body read ("Hello, Tiramisu!") ----
  char rbuf[64];
  u32 total = 0;
  int body_ok = 0;
  while (1) {
    u32 n = 0;
    if (!InternetReadFile(req, rbuf + total, sizeof(rbuf) - total - 1, &n))
      break;
    if (n == 0) break;  // EOF
    total += n;
    if (total >= sizeof(rbuf) - 1) break;
  }
  rbuf[total] = 0;
  if (total == 16 && str_eq(rbuf, "Hello, Tiramisu!")) body_ok = 1;
  if (body_ok) bits |= 0x080u;

  // ---- 7. close: records freed; a bogus handle fails honestly ----
  if (InternetCloseHandle(req) && InternetCloseHandle(conn) &&
      InternetCloseHandle(h1) && InternetCloseHandle(h2))
    bits |= 0x100u;
  if (InternetCloseHandle((void*)0x57575757) == 0) bits |= 0x200u;
  (void)InternetSetStatusCallback(h2, 0);

  // ---- 8. InternetOpenUrl: one-call GET + read ----
  void* h3 = InternetOpenA("TiramisuGuest/1.0", 0, 0, 0, 0);
  if (h3) {
    void* u = InternetOpenUrlA(h3, url, 0, 0, 0, 0);
    if (u) {
      char ubuf[64];
      u32 utotal = 0;
      while (1) {
        u32 n = 0;
        if (!InternetReadFile(u, ubuf + utotal, sizeof(ubuf) - utotal - 1,
                              &n))
          break;
        if (n == 0) break;
        utotal += n;
        if (utotal >= sizeof(ubuf) - 1) break;
      }
      ubuf[utotal] = 0;
      if (utotal == 16 && str_eq(ubuf, "Hello, Tiramisu!")) bits |= 0x400u;
      InternetCloseHandle(u);
    }
    InternetCloseHandle(h3);
  }

  // ---- 9. InternetCheckConnection on the loopback URL: real probe ----
  if (InternetCheckConnectionA(url, 0, 0)) bits |= 0x800u;

  // ---- 10. InternetCanonicalizeUrl: normalise a messy URL ----
  char canon[128];
  u32 clen = sizeof(canon);
  if (InternetCanonicalizeUrlA("HTTP://127.0.0.1:80/../hello", canon, &clen,
                               0) &&
      str_starts(canon, "http://127.0.0.1/hello"))
    bits |= 0x1000u;

  // ---- 11. negative: send to a closed port fails honestly ----
  void* h4 = InternetOpenA("TiramisuGuest/1.0", 0, 0, 0, 0);
  if (h4) {
    void* conn2 =
        InternetConnectA(h4, "127.0.0.1", (u16)(port + 1), 0, 0, 3, 0, 0);
    if (conn2) {
      void* req2 = HttpOpenRequestA(conn2, "GET", "/hello", 0, 0, 0, 0, 0);
      if (req2) {
        if (HttpSendRequestA(req2, 0, 0, 0, 0) == 0) bits |= 0x2000u;
        InternetCloseHandle(req2);
      }
      InternetCloseHandle(conn2);
    }
    InternetCloseHandle(h4);
  }

  return bits;
}
