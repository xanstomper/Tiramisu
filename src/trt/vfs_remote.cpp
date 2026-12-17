// tiramisu/src/trt/vfs_remote.cpp
// Read-only LAN HTTP/1.1 Range Virtual File Streamer for Z: game assets.
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef _WINSOCK_DEPRECATED_NO_WARNINGS
#    define _WINSOCK_DEPRECATED_NO_WARNINGS
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <sys/socket.h>
#  include <sys/time.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

#include "vfs_remote.h"
#include "thunk.h"

#include <algorithm>
#include <atomic>
#include <ctype.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct trt_remote_file {
  u32 file_id;
  u64 size;
  std::string rel_exact;
  std::mutex pos_mu;
  u64 pos;
};

namespace {

#ifdef _WIN32
using sock_t = SOCKET;
constexpr sock_t k_invalid_sock = INVALID_SOCKET;
void sock_close(sock_t s) {
  if (s != INVALID_SOCKET) ::closesocket(s);
}
void ensure_net_init() {
  static std::once_flag once;
  std::call_once(once, [] {
    WSADATA wsa{};
    ::WSAStartup(MAKEWORD(2, 2), &wsa);
  });
}
#else
using sock_t = int;
constexpr sock_t k_invalid_sock = -1;
void sock_close(sock_t s) {
  if (s >= 0) ::close(s);
}
void ensure_net_init() {}
#endif

struct remote_entry {
  u32 file_id;
  u64 size;
  std::string rel_exact;
};

// 64 x 256 KiB = 16 MiB LRU block cache shared across all remote handles.
constexpr size_t k_block_shift = 18;
constexpr size_t k_block_size = 1u << k_block_shift;  // 262144 bytes
constexpr size_t k_cache_slots = 64;
constexpr size_t k_direct_threshold = 512 * 1024;  // >512 KiB streams directly
constexpr size_t k_max_pool_socks = 4;

struct cache_slot {
  u64 key = 0;  // ((u64)file_id << 32) | block_idx
  u64 stamp = 0;
  size_t valid_len = 0;
  bool occupied = false;
  u8 data[k_block_size];
};

std::mutex g_index_mu;
bool g_active = false;
std::string g_host;
std::string g_port;
std::string g_prefix;  // "" or "/subpath" without trailing slash
std::unordered_map<std::string, remote_entry> g_files;
std::unordered_set<std::string> g_dirs;

std::mutex g_pool_mu;
std::vector<sock_t> g_sock_pool;

std::mutex g_cache_mu;
std::vector<cache_slot> g_cache;
u64 g_cache_clock = 0;

bool ascii_starts_with_ci(const char* s, size_t len, const char* prefix) {
  const size_t plen = strlen(prefix);
  if (len < plen) return false;
  for (size_t i = 0; i < plen; ++i) {
    if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i]))
      return false;
  }
  return true;
}

std::string url_encode_path(const std::string& s) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() + 16);
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' ||
        c == '.' || c == '~') {
      out.push_back((char)c);
    } else {
      out.push_back('%');
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 0xF]);
    }
  }
  return out;
}

bool send_all(sock_t s, const void* buf, size_t len) {
  const char* p = (const char*)buf;
  size_t left = len;
  while (left > 0) {
    int n = (int)::send(s, p, (int)(left > 65536 ? 65536 : left), 0);
    if (n <= 0) return false;
    p += n;
    left -= (size_t)n;
  }
  return true;
}

bool recv_exact(sock_t s, void* dst, size_t len) {
  char* p = (char*)dst;
  size_t left = len;
  while (left > 0) {
    int n = (int)::recv(s, p, (int)(left > 65536 ? 65536 : left), 0);
    if (n <= 0) return false;
    p += n;
    left -= (size_t)n;
  }
  return true;
}

sock_t connect_new_socket(const std::string& host, const std::string& port) {
  ensure_net_init();
  struct addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* res = nullptr;
  if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
    return k_invalid_sock;
  }
  sock_t s = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s == k_invalid_sock) {
    ::freeaddrinfo(res);
    return k_invalid_sock;
  }
  int one = 1;
  ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
#ifdef _WIN32
  DWORD tv_ms = 15000;
  ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv_ms, sizeof(tv_ms));
  ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv_ms, sizeof(tv_ms));
#else
  struct timeval tv{};
  tv.tv_sec = 15;
  tv.tv_usec = 0;
  ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
  if (::connect(s, res->ai_addr, (int)res->ai_addrlen) != 0) {
    sock_close(s);
    ::freeaddrinfo(res);
    return k_invalid_sock;
  }
  ::freeaddrinfo(res);
  return s;
}

sock_t acquire_socket(const std::string& host, const std::string& port) {
  {
    std::lock_guard<std::mutex> lk(g_pool_mu);
    if (!g_sock_pool.empty()) {
      sock_t s = g_sock_pool.back();
      g_sock_pool.pop_back();
      return s;
    }
  }
  return connect_new_socket(host, port);
}

void release_socket(sock_t s, bool reusable) {
  if (s == k_invalid_sock) return;
  if (reusable) {
    std::lock_guard<std::mutex> lk(g_pool_mu);
    if (g_sock_pool.size() < k_max_pool_socks) {
      g_sock_pool.push_back(s);
      return;
    }
  }
  sock_close(s);
}

void close_all_pooled_sockets() {
  std::lock_guard<std::mutex> lk(g_pool_mu);
  for (sock_t s : g_sock_pool) sock_close(s);
  g_sock_pool.clear();
}

// Execute a single HTTP/1.1 GET (optionally with Range) over socket `s`.
// If `body_dst != nullptr`, reads up to `body_cap` bytes into `body_dst`;
// otherwise appends full body into `*body_str`.
bool http_get_once(sock_t s, const std::string& host, const std::string& port,
                   const std::string& path, bool has_range, u64 range_start,
                   u64 range_end, int* status_out, void* body_dst,
                   size_t body_cap, size_t* body_got_out,
                   std::string* body_str, bool* keep_alive_out) {
  if (status_out) *status_out = 0;
  if (body_got_out) *body_got_out = 0;
  if (keep_alive_out) *keep_alive_out = false;

  char req[2048];
  int nreq = 0;
  if (has_range) {
    nreq = snprintf(req, sizeof(req),
                    "GET %s HTTP/1.1\r\n"
                    "Host: %s:%s\r\n"
                    "Range: bytes=%llu-%llu\r\n"
                    "Connection: keep-alive\r\n\r\n",
                    path.c_str(), host.c_str(), port.c_str(),
                    (unsigned long long)range_start,
                    (unsigned long long)range_end);
  } else {
    nreq = snprintf(req, sizeof(req),
                    "GET %s HTTP/1.1\r\n"
                    "Host: %s:%s\r\n"
                    "Connection: keep-alive\r\n\r\n",
                    path.c_str(), host.c_str(), port.c_str());
  }
  if (nreq <= 0 || (size_t)nreq >= sizeof(req)) return false;
  if (!send_all(s, req, (size_t)nreq)) return false;

  // Read response header up to \r\n\r\n (may also capture initial body bytes).
  char hdr[4096];
  size_t hdr_len = 0;
  size_t hdr_end = 0;
  while (hdr_len < sizeof(hdr)) {
    int n = (int)::recv(s, hdr + hdr_len, (int)(sizeof(hdr) - hdr_len), 0);
    if (n <= 0) return false;
    hdr_len += (size_t)n;
    // Search for "\r\n\r\n"
    for (size_t i = (hdr_len > (size_t)n + 3 ? hdr_len - (size_t)n - 3 : 0);
         i + 3 < hdr_len; ++i) {
      if (hdr[i] == '\r' && hdr[i + 1] == '\n' && hdr[i + 2] == '\r' &&
          hdr[i + 3] == '\n') {
        hdr_end = i + 4;
        break;
      }
    }
    if (hdr_end != 0) break;
  }
  if (hdr_end == 0) return false;

  // Parse status line: HTTP/1.x NNN ...
  int status = 0;
  const char* sp = (const char*)memchr(hdr, ' ', hdr_end);
  if (sp && (size_t)(sp - hdr) + 4 <= hdr_end) {
    status = atoi(sp + 1);
  }
  if (status_out) *status_out = status;

  // Parse Content-Length and Connection headers.
  i64 content_length = -1;
  bool conn_close = false;
  size_t line_start = 0;
  while (line_start < hdr_end) {
    size_t line_end = line_start;
    while (line_end < hdr_end && hdr[line_end] != '\n') ++line_end;
    size_t len = line_end - line_start;
    if (len > 0 && hdr[line_start + len - 1] == '\r') --len;
    if (ascii_starts_with_ci(hdr + line_start, len, "Content-Length:")) {
      content_length = (i64)strtoull(hdr + line_start + 15, nullptr, 10);
    } else if (ascii_starts_with_ci(hdr + line_start, len, "Connection:")) {
      std::string val(hdr + line_start + 11, len - 11);
      for (char& c : val) c = (char)tolower((unsigned char)c);
      if (val.find("close") != std::string::npos) conn_close = true;
    }
    line_start = line_end + 1;
  }

  const size_t extra_len = hdr_len - hdr_end;
  const char* extra_ptr = hdr + hdr_end;

  if (content_length < 0) {
    // Read until EOF (non-keep-alive fallback).
    if (body_str) {
      body_str->assign(extra_ptr, extra_len);
      char tmp[8192];
      for (;;) {
        int n = (int)::recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        body_str->append(tmp, (size_t)n);
      }
      if (body_got_out) *body_got_out = body_str->size();
    } else if (body_dst) {
      size_t copied = std::min(extra_len, body_cap);
      if (copied) memcpy(body_dst, extra_ptr, copied);
      size_t total = copied;
      while (total < body_cap) {
        int n = (int)::recv(s, (char*)body_dst + total,
                            (int)std::min(body_cap - total, (size_t)65536), 0);
        if (n <= 0) break;
        total += (size_t)n;
      }
      if (body_got_out) *body_got_out = total;
    }
    if (keep_alive_out) *keep_alive_out = false;
    return true;
  }

  const size_t cl = (size_t)content_length;
  if (body_str) {
    body_str->resize(cl);
    const size_t take = std::min(extra_len, cl);
    if (take) memcpy(&(*body_str)[0], extra_ptr, take);
    if (take < cl && !recv_exact(s, &(*body_str)[take], cl - take)) {
      return false;
    }
    if (body_got_out) *body_got_out = cl;
  } else if (body_dst) {
    const size_t want = std::min(cl, body_cap);
    const size_t take = std::min(extra_len, want);
    if (take) memcpy(body_dst, extra_ptr, take);
    if (take < want && !recv_exact(s, (char*)body_dst + take, want - take)) {
      return false;
    }
    // Drain any excess bytes if server returned more than body_cap (shouldn't happen on 206).
    size_t consumed = std::max(extra_len, want);
    if (cl > consumed) {
      size_t skip = cl - consumed;
      char sink[4096];
      while (skip > 0) {
        size_t chunk = std::min(skip, sizeof(sink));
        if (!recv_exact(s, sink, chunk)) return false;
        skip -= chunk;
      }
    }
    if (body_got_out) *body_got_out = want;
  } else {
    // Discard body
    if (cl > extra_len) {
      size_t skip = cl - extra_len;
      char sink[4096];
      while (skip > 0) {
        size_t chunk = std::min(skip, sizeof(sink));
        if (!recv_exact(s, sink, chunk)) return false;
        skip -= chunk;
      }
    }
  }

  if (keep_alive_out) *keep_alive_out = !conn_close;
  return true;
}

bool http_fetch_range(const std::string& rel_exact, u64 offset, void* dst,
                      size_t want, size_t* got_out) {
  if (got_out) *got_out = 0;
  if (want == 0) return true;

  std::string host, port, prefix;
  {
    std::lock_guard<std::mutex> lk(g_index_mu);
    if (!g_active) return false;
    host = g_host;
    port = g_port;
    prefix = g_prefix;
  }
  const std::string req_path = prefix + "/" + url_encode_path(rel_exact);

  constexpr size_t k_chunk_size = 1024 * 1024;  // 1 MB chunks for heavy asset streaming
  size_t total_got = 0;
  while (total_got < want) {
    const size_t chunk_want = std::min(want - total_got, k_chunk_size);
    const u64 cur_off = offset + (u64)total_got;
    const u64 cur_end = cur_off + (u64)chunk_want - 1;
    char* cur_dst = reinterpret_cast<char*>(dst) + total_got;

    bool chunk_ok = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
      sock_t s = (attempt == 0) ? acquire_socket(host, port)
                                : connect_new_socket(host, port);
      if (s == k_invalid_sock) continue;
      int status = 0;
      size_t got = 0;
      bool ka = false;
      const bool ok = http_get_once(s, host, port, req_path, true, cur_off, cur_end,
                                    &status, cur_dst, chunk_want, &got, nullptr, &ka);
      if (ok && (status == 206 || status == 200) && got > 0) {
        release_socket(s, ka);
        total_got += got;
        chunk_ok = true;
        break;
      }
      release_socket(s, false);
    }
    if (!chunk_ok) break;
  }
  if (got_out) *got_out = total_got;
  return total_got > 0;
}

// Normalize a guest UTF-16 path to a lowercase relative path under Z: (with '/').
// Returns false if the path is not on Z: or is empty.
bool guest_utf16_to_z_rel(const u16* guest_path, std::string* rel_lower_out) {
  if (!guest_path || !rel_lower_out) return false;
  char norm[1024];
  if (trt_vfs_normalize_guest_utf16(guest_path, norm, sizeof(norm)) != 0) {
    return false;
  }
  if (!((norm[0] == 'Z' || norm[0] == 'z') && norm[1] == ':')) return false;
  const char* p = norm + 2;
  while (*p == '\\' || *p == '/') ++p;
  if (!*p) return false;
  std::string rel;
  rel.reserve(strlen(p));
  for (; *p; ++p) {
    char c = (*p == '\\') ? '/' : (char)tolower((unsigned char)*p);
    if (c == '/' && !rel.empty() && rel.back() == '/') continue;
    rel.push_back(c);
  }
  while (!rel.empty() && rel.back() == '/') rel.pop_back();
  if (rel.empty()) return false;
  *rel_lower_out = std::move(rel);
  return true;
}

bool parse_http_url(const std::string& raw, std::string* host_out,
                    std::string* port_out, std::string* prefix_out) {
  std::string s = raw;
  // Trim whitespace / CR / LF
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n' ||
                        s.back() == ' ' || s.back() == '\t')) {
    s.pop_back();
  }
  size_t start = 0;
  while (start < s.size() && (s[start] == ' ' || s[start] == '\t')) ++start;
  s = s.substr(start);
  if (s.rfind("http://", 0) == 0) s = s.substr(7);
  if (s.empty()) return false;

  std::string hostport;
  std::string prefix;
  size_t slash = s.find('/');
  if (slash == std::string::npos) {
    hostport = s;
  } else {
    hostport = s.substr(0, slash);
    prefix = s.substr(slash);
    while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
  }
  std::string host = hostport;
  std::string port = "80";
  size_t colon = hostport.rfind(':');
  if (colon != std::string::npos) {
    host = hostport.substr(0, colon);
    port = hostport.substr(colon + 1);
  }
  if (host.empty() || port.empty()) return false;
  *host_out = host;
  *port_out = port;
  *prefix_out = prefix;
  return true;
}

}  // namespace

extern "C" {

void trt_vfs_remote_clear(void) {
  {
    std::lock_guard<std::mutex> lk(g_index_mu);
    g_active = false;
    g_host.clear();
    g_port.clear();
    g_prefix.clear();
    g_files.clear();
    g_dirs.clear();
  }
  close_all_pooled_sockets();
  {
    std::lock_guard<std::mutex> lk(g_cache_mu);
    for (auto& slot : g_cache) slot.occupied = false;
    g_cache_clock = 0;
  }
}

int trt_vfs_remote_active(void) {
  std::lock_guard<std::mutex> lk(g_index_mu);
  return g_active ? 1 : 0;
}

void trt_vfs_remote_init(const char* game_dir) {
  trt_vfs_remote_clear();
  if (!game_dir || !game_dir[0]) return;

  std::string cfg = std::string(game_dir);
  if (!cfg.empty() && cfg.back() != '/' && cfg.back() != '\\') cfg.push_back('/');
  cfg += "tiramisu_remote.txt";
  FILE* fp = fopen(cfg.c_str(), "rb");
  if (!fp) return;
  char url_buf[512]{};
  const size_t n = fread(url_buf, 1, sizeof(url_buf) - 1, fp);
  fclose(fp);
  if (n == 0) return;

  // Use only the first non-empty line.
  std::string raw(url_buf, n);
  size_t nl = raw.find_first_of("\r\n");
  if (nl != std::string::npos) raw.resize(nl);

  std::string host, port, prefix;
  if (!parse_http_url(raw, &host, &port, &prefix)) {
    trt_core_log("vfs_remote: invalid URL in tiramisu_remote.txt");
    return;
  }

  sock_t s = connect_new_socket(host, port);
  if (s == k_invalid_sock) {
    char msg[256];
    snprintf(msg, sizeof(msg),
             "vfs_remote: failed to connect to http://%s:%s%s",
             host.c_str(), port.c_str(), prefix.c_str());
    trt_core_log(msg);
    return;
  }

  std::string body;
  int status = 0;
  bool ka = false;
  const std::string idx_path = prefix + "/__index__";
  const bool ok = http_get_once(s, host, port, idx_path, false, 0, 0, &status,
                                nullptr, 0, nullptr, &body, &ka);
  release_socket(s, ok && ka);
  if (!ok || status != 200) {
    char msg[256];
    snprintf(msg, sizeof(msg),
             "vfs_remote: GET %s failed (ok=%d status=%d)",
             idx_path.c_str(), ok ? 1 : 0, status);
    trt_core_log(msg);
    return;
  }

  std::unordered_map<std::string, remote_entry> files;
  std::unordered_set<std::string> dirs;
  u32 next_id = 1;
  u64 total_bytes = 0;

  size_t pos = 0;
  while (pos < body.size()) {
    size_t end = body.find('\n', pos);
    if (end == std::string::npos) end = body.size();
    std::string line = body.substr(pos, end - pos);
    pos = end + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;

    // Format: <rel_lower>\t<rel_exact>\t<size>
    size_t t1 = line.find('\t');
    if (t1 == std::string::npos) continue;
    size_t t2 = line.find('\t', t1 + 1);
    if (t2 == std::string::npos) continue;

    std::string rel_lower = line.substr(0, t1);
    std::string rel_exact = line.substr(t1 + 1, t2 - (t1 + 1));
    u64 sz = (u64)strtoull(line.substr(t2 + 1).c_str(), nullptr, 10);
    if (rel_lower.empty() || rel_exact.empty()) continue;

    remote_entry e{};
    e.file_id = next_id++;
    e.size = sz;
    e.rel_exact = std::move(rel_exact);
    total_bytes += sz;

    // Record all virtual parent directories.
    size_t slash = rel_lower.find('/');
    while (slash != std::string::npos) {
      dirs.insert(rel_lower.substr(0, slash));
      slash = rel_lower.find('/', slash + 1);
    }

    files.emplace(std::move(rel_lower), std::move(e));
  }

  if (files.empty()) {
    trt_core_log("vfs_remote: server returned empty /__index__");
    return;
  }

  {
    std::lock_guard<std::mutex> lk(g_cache_mu);
    if (g_cache.size() != k_cache_slots) {
      g_cache.resize(k_cache_slots);
    }
    for (auto& slot : g_cache) slot.occupied = false;
    g_cache_clock = 0;
  }

  const size_t nfiles = files.size();
  const size_t ndirs = dirs.size();
  {
    std::lock_guard<std::mutex> lk(g_index_mu);
    g_host = host;
    g_port = port;
    g_prefix = prefix;
    g_files = std::move(files);
    g_dirs = std::move(dirs);
    g_active = true;
  }

  char msg[320];
  snprintf(msg, sizeof(msg),
           "vfs_remote: mounted http://%s:%s%s (%zu files, %zu dirs, %llu MiB)",
           host.c_str(), port.c_str(), prefix.c_str(), nfiles, ndirs,
           (unsigned long long)(total_bytes / (1024ULL * 1024ULL)));
  trt_core_log(msg);
}

int trt_vfs_remote_stat_utf16(const u16* guest_path, u64* size_out,
                              int* is_dir_out) {
  if (size_out) *size_out = 0;
  if (is_dir_out) *is_dir_out = 0;
  std::string rel;
  if (!guest_utf16_to_z_rel(guest_path, &rel)) return 0;

  std::lock_guard<std::mutex> lk(g_index_mu);
  if (!g_active) return 0;
  auto it = g_files.find(rel);
  if (it != g_files.end()) {
    if (size_out) *size_out = it->second.size;
    if (is_dir_out) *is_dir_out = 0;
    return 1;
  }
  if (g_dirs.find(rel) != g_dirs.end()) {
    if (size_out) *size_out = 0;
    if (is_dir_out) *is_dir_out = 1;
    return 1;
  }
  return 0;
}

struct trt_remote_file* trt_vfs_remote_open_utf16(const u16* guest_path) {
  std::string rel;
  if (!guest_utf16_to_z_rel(guest_path, &rel)) return nullptr;

  remote_entry entry{};
  {
    std::lock_guard<std::mutex> lk(g_index_mu);
    if (!g_active) return nullptr;
    auto it = g_files.find(rel);
    if (it == g_files.end()) return nullptr;
    entry = it->second;
  }

  auto* f = new trt_remote_file();
  f->file_id = entry.file_id;
  f->size = entry.size;
  f->rel_exact = std::move(entry.rel_exact);
  f->pos = 0;
  return f;
}

void trt_vfs_remote_close(struct trt_remote_file* f) {
  delete f;
}

u64 trt_vfs_remote_size(const struct trt_remote_file* f) {
  return f ? f->size : 0;
}

u64 trt_vfs_remote_tell(const struct trt_remote_file* f) {
  if (!f) return 0;
  auto* mf = const_cast<trt_remote_file*>(f);
  std::lock_guard<std::mutex> lk(mf->pos_mu);
  return mf->pos;
}

i64 trt_vfs_remote_seek(struct trt_remote_file* f, i64 dist, int whence) {
  if (!f) return -1;
  std::lock_guard<std::mutex> lk(f->pos_mu);
  if (whence < 0 || whence > 2) return -1;
  const u64 anchor = whence == 1 ? f->pos : whence == 2 ? f->size : 0;
  if (anchor > INT64_MAX) return -1;
  const i64 base = static_cast<i64>(anchor);
  if (dist < -base || dist > INT64_MAX - base) return -1;
  const i64 next = base + dist;
  f->pos = (u64)next;
  return next;
}

int trt_vfs_remote_pread(struct trt_remote_file* f, u64 offset, void* dst,
                         size_t bytes, size_t* got_out) {
  if (got_out) *got_out = 0;
  if (!f) return 0;
  if (bytes == 0 || offset >= f->size) return 1;
  if (!dst) return 0;

  const size_t total_want =
      (u64)bytes <= (f->size - offset) ? bytes : (size_t)(f->size - offset);

  // Large contiguous reads bypass the 256 KiB block cache and stream directly.
  if (total_want > k_direct_threshold) {
    size_t got = 0;
    if (!http_fetch_range(f->rel_exact, offset, dst, total_want, &got)) {
      return 0;
    }
    if (got_out) *got_out = got;
    return 1;
  }

  u8* out = (u8*)dst;
  size_t done = 0;
  while (done < total_want) {
    const u64 cur_off = offset + done;
    const u64 block_idx = cur_off >> k_block_shift;
    const size_t in_block = (size_t)(cur_off & (k_block_size - 1));
    const u64 key = ((u64)f->file_id << 32) | (block_idx & 0xFFFFFFFFULL);

    // Check LRU cache first.
    bool hit = false;
    {
      std::lock_guard<std::mutex> lk(g_cache_mu);
      for (auto& slot : g_cache) {
        if (slot.occupied && slot.key == key) {
          slot.stamp = ++g_cache_clock;
          if (in_block < slot.valid_len) {
            const size_t avail = slot.valid_len - in_block;
            const size_t take = std::min(total_want - done, avail);
            memcpy(out + done, slot.data + in_block, take);
            done += take;
            hit = true;
          }
          break;
        }
      }
    }
    if (hit) continue;

    // Cache miss: fetch the 256 KiB block outside the cache lock.
    const u64 block_start = block_idx << k_block_shift;
    const size_t block_want =
        (u64)k_block_size <= (f->size - block_start)
            ? k_block_size
            : (size_t)(f->size - block_start);
    std::vector<u8> tmp(block_want);
    size_t got = 0;
    if (!http_fetch_range(f->rel_exact, block_start, tmp.data(), block_want,
                          &got) ||
        got == 0) {
      return 0;
    }

    // Insert into LRU cache and copy requested slice.
    {
      std::lock_guard<std::mutex> lk(g_cache_mu);
      if (g_cache.size() != k_cache_slots) g_cache.resize(k_cache_slots);
      size_t victim = 0;
      u64 best_stamp = ~0ULL;
      for (size_t i = 0; i < g_cache.size(); ++i) {
        if (!g_cache[i].occupied || g_cache[i].key == key) {
          victim = i;
          break;
        }
        if (g_cache[i].stamp < best_stamp) {
          best_stamp = g_cache[i].stamp;
          victim = i;
        }
      }
      auto& slot = g_cache[victim];
      slot.occupied = true;
      slot.key = key;
      slot.stamp = ++g_cache_clock;
      slot.valid_len = got;
      memcpy(slot.data, tmp.data(), got);
    }

    if (in_block >= got) break;
    const size_t take = std::min(total_want - done, got - in_block);
    memcpy(out + done, tmp.data() + in_block, take);
    done += take;
  }

  if (got_out) *got_out = done;
  return 1;
}

int trt_vfs_remote_read(struct trt_remote_file* f, void* dst, size_t bytes,
                        size_t* got_out) {
  if (got_out) *got_out = 0;
  if (!f) return 0;
  u64 cur = 0;
  {
    std::lock_guard<std::mutex> lk(f->pos_mu);
    cur = f->pos;
  }
  size_t got = 0;
  if (!trt_vfs_remote_pread(f, cur, dst, bytes, &got)) return 0;
  {
    std::lock_guard<std::mutex> lk(f->pos_mu);
    f->pos = cur + got;
  }
  if (got_out) *got_out = got;
  return 1;
}

}  // extern "C"
