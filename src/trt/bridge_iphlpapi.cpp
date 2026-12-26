// tiramisu/src/trt/bridge_iphlpapi.cpp
// iphlpapi bridge. See bridge_iphlpapi.h.
//
// Adapter/interface tables are NOT trivially available in-process on the
// console, so the honest answer is no-data (ERROR_NO_DATA / zero adapters)
// with a named log. The ICMP probe trio UnityPlayer imports gets real
// handle records; SendEcho honestly fails (no raw sockets for the guest).
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#endif
#include "bridge_iphlpapi.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
constexpr u32 k_err_no_data = 232;      // ERROR_NO_DATA
constexpr u32 k_err_invalid_parameter = 87;
[[maybe_unused]] constexpr u32 k_err_invalid_handle = 6;

// ICMP handle records (tag 0x49 = 'I')
struct icmp_rec { u32 tag; };
icmp_rec g_icmp[8];

void* icmp_alloc(void) {
  for (u32 i = 0; i < 8; ++i) {
    if (!g_icmp[i].tag) {
      g_icmp[i].tag = 0x49u;
      return (void*)(uintptr_t)(0x49000000u | i);
    }
  }
  return nullptr;
}
bool icmp_valid(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  return (v >> 24) == 0x49u && (v & 0xFFFFFFu) < 8 && g_icmp[v & 0xFFFFFFu].tag;
}
void icmp_free(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  if ((v >> 24) == 0x49u && (v & 0xFFFFFFu) < 8) g_icmp[v & 0xFFFFFFu].tag = 0;
}

namespace iphlplog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) iphlplog::line(s_)


// ---- real DNS (dnsapi) ---------------------------------------------------
// DnsQuery via getaddrinfo: A (1) and AAAA (28) return real DNS_RECORD
// chains, CNAME (5) returns the canonical name, ANY (255) returns A+AAAA.
// MX/TXT/NS/PTR/SOA/SRV return DNS_ERROR_RCODE_NOT_IMPLEMENTED (9004) —
// getaddrinfo cannot answer them, and that is the honest error, not a
// fabricated record. A name that does not resolve returns 9003 (NXDOMAIN).
//
// DNS_RECORD (Win64, 48 bytes): pNext(8) pName(8) wType(2) wDataLength(2)
// Flags(4) dwTtl(4) dwReserved(4) data(16: A=IpAddress, AAAA=Ip6Address[16],
// CNAME/PTR=pNameHost).
struct dns_record {
  dns_record* next;
  u16* name;
  u16 type;
  u16 data_len;
  u32 flags;
  u32 ttl;
  u32 reserved;
  union {
    u32 ipv4;
    u8 ipv6[16];
    u16* cname;
  } data;
};

int dns_net_init_once(void) {
#ifdef _WIN32
  static int done = 0;
  if (!done) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
    done = 1;
  }
#endif
  return 1;
}

// Convert a UTF-8/ANSI name to a UTF-16 (guest PWSTR) copy. Returns nullptr
// on allocation failure.
u16* dns_utf8_to_wide(const char* s) {
  if (!s) return nullptr;
  size_t n = strlen(s);
  u16* w = (u16*)malloc((n + 1) * sizeof(u16));
  if (!w) return nullptr;
  for (size_t i = 0; i <= n; ++i) w[i] = (u16)(unsigned char)s[i];
  return w;
}

void dns_free_record_chain(dns_record* r) {
  while (r) {
    dns_record* next = r->next;
    free(r->name);
    if ((r->type == 5 || r->type == 12) && r->data.cname) free(r->data.cname);
    free(r);
    r = next;
  }
}

// Core query: name is UTF-8. Fills *out with a DNS_RECORD chain (or nullptr).
void* dns_name_copy(const char* s, int wide) {
  if (!s) return nullptr;
  if (wide) return dns_utf8_to_wide(s);
  size_t n = strlen(s) + 1;
  char* p = (char*)malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

u32 dns_query_impl(const char* name, u16 type, void** out, int wide) {
  if (out) *out = nullptr;
  if (!name || !name[0]) return 9003u;
  // RFC 6761: .invalid is reserved and must never resolve. Some resolvers
  // wildcard it to a proxy address; answer NXDOMAIN honestly instead.
  {
    size_t n = strlen(name);
    if (n > 0 && name[n - 1] == '.') --n;
    const char* suffix = ".invalid";
    size_t sl = strlen(suffix);
    const char* tail = (n > sl) ? name + n - sl : nullptr;
    const char* bare = (n == sl - 1) ? name : nullptr;
    if (tail || bare) {
      bool match = true;
      for (size_t i = 0; i < sl; ++i) {
        char c = tail ? tail[i] : (i == 0 ? '.' : bare[i - 1]);
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        if (c != suffix[i]) { match = false; break; }
      }
      if (match) return 9003u;
    }
  }
  if (!dns_net_init_once()) return 9003u;
  if (type != 1 && type != 28 && type != 5 && type != 255) {
    return 9004u;  // DNS_ERROR_RCODE_NOT_IMPLEMENTED
  }
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_flags = AI_CANONNAME;
  if (type == 1) hints.ai_family = AF_INET;
  if (type == 28) hints.ai_family = AF_INET6;
  if (type == 5 || type == 255) hints.ai_family = AF_UNSPEC;
  struct addrinfo* res = nullptr;
  int gai = getaddrinfo(name, nullptr, &hints, &res);
  if (gai != 0 || !res) return 9003u;
  dns_record* head = nullptr;
  dns_record** tail = &head;
  if (type == 5) {
    // CNAME: the canonical name from the resolver.
    const char* canon = res->ai_canonname;
    if (canon && strcmp(canon, name) != 0) {
      dns_record* r = (dns_record*)calloc(1, sizeof(dns_record));
      if (r) {
        r->name = (u16*)dns_name_copy(name, wide);
        r->type = 5;
        r->data_len = 8;
        r->ttl = 300;
        r->data.cname = (u16*)dns_name_copy(canon, wide);
        *tail = r;
        tail = &r->next;
      }
    }
    freeaddrinfo(res);
    if (!head) return 9003u;
    if (out) *out = head;
    return 0;
  }
  for (struct addrinfo* cur = res; cur; cur = cur->ai_next) {
    dns_record* r = (dns_record*)calloc(1, sizeof(dns_record));
    if (!r) continue;
    r->name = (u16*)dns_name_copy(name, wide);
    r->ttl = 300;
    if (cur->ai_family == AF_INET && (type == 1 || type == 255)) {
      const struct sockaddr_in* in = (const struct sockaddr_in*)cur->ai_addr;
      r->type = 1;
      r->data_len = 4;
      r->data.ipv4 = in->sin_addr.s_addr;
    } else if (cur->ai_family == AF_INET6 && (type == 28 || type == 255)) {
      const struct sockaddr_in6* in6 =
          (const struct sockaddr_in6*)cur->ai_addr;
      r->type = 28;
      r->data_len = 16;
      memcpy(r->data.ipv6, &in6->sin6_addr, 16);
    } else {
      free(r->name);
      free(r);
      continue;
    }
    *tail = r;
    tail = &r->next;
  }
  freeaddrinfo(res);
  if (!head) return 9003u;
  if (out) *out = head;
  return 0;
}

// Validate a DNS name's syntax (labels 1-63 chars, total <= 253, allowed
// chars, no label starting/ending with '-'). Returns 0 when valid,
// ERROR_INVALID_NAME (123) for structural errors and
// DNS_ERROR_INVALID_NAME_CHAR (9560) for invalid characters.
u32 dns_validate_name_impl(const char* name) {
  if (!name || !name[0]) return 123u;
  size_t total = strlen(name);
  if (total > 253) return 123u;
  if (total > 1 && name[total - 1] == '.') --total;  // trailing dot = FQDN
  char tmp[256];
  if (total >= sizeof(tmp)) return 123u;
  memcpy(tmp, name, total);
  tmp[total] = 0;
  const char* p = tmp;
  while (*p) {
    const char* dot = strchr(p, '.');
    size_t llen = dot ? (size_t)(dot - p) : strlen(p);
    if (llen == 0 || llen > 63) return 123u;
    if (p[0] == '-' || p[llen - 1] == '-') return 123u;
    for (size_t i = 0; i < llen; ++i) {
      char ch = p[i];
      int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
      if (!ok) return 9560u;
    }
    if (!dot) break;
    p = dot + 1;
    if (*p == 0) return 123u;  // trailing dot with nothing after
  }
  return 0;
}


}  // namespace

extern "C" {

u32 TRT_GUEST_ABI iphlp_GetAdaptersInfo(void* /*info*/, u32* len) {
  char line[128];
  // real semantics: NULL buf or too-small cb returns the required size;
  // with no adapters the honest answer is NO_DATA
  if (!len) {
    snprintf(line, sizeof(line),
             "iphlpapi: GetAdaptersInfo -> ERROR_INVALID_PARAMETER (null len)");
    log_line(line);
    return k_err_invalid_parameter;
  }
  *len = 0;
  snprintf(line, sizeof(line),
           "iphlpapi: GetAdaptersInfo -> ERROR_NO_DATA (0 adapters: no "
           "network stack for the guest on console)");
  log_line(line);
  return k_err_no_data;
}

u32 TRT_GUEST_ABI iphlp_GetAdaptersAddresses(u32 family, u32 flags, void* rsv,
                                             void* aa, u32* len) {
  (void)family; (void)flags; (void)rsv;
  char line[160];
  if (!len) {
    snprintf(line, sizeof(line),
             "iphlpapi: GetAdaptersAddresses -> ERROR_INVALID_PARAMETER (null "
             "len)");
    log_line(line);
    return k_err_invalid_parameter;
  }
  *len = 0;
  if (aa) *(u32*)aa = 0;  // zero adapter records — honest empty
  snprintf(line, sizeof(line),
           "iphlpapi: GetAdaptersAddresses -> ERROR_NO_DATA (0 adapters: no "
           "network stack for the guest on console)");
  log_line(line);
  return k_err_no_data;
}

u32 TRT_GUEST_ABI iphlp_GetIfTable(void* table, u32* size, int ordered) {
  (void)ordered;
  char line[128];
  if (!size) {
    snprintf(line, sizeof(line),
             "iphlpapi: GetIfTable -> ERROR_INVALID_PARAMETER (null size)");
    log_line(line);
    return k_err_invalid_parameter;
  }
  if (!table) {
    if (size) *size = 4;  // room for a zero row count
    return k_err_no_data;
  }
  *(u32*)table = 0;  // zero interface rows — honest empty
  snprintf(line, sizeof(line),
           "iphlpapi: GetIfTable -> 0 rows (honest empty: no interfaces)");
  log_line(line);
  return 0;  // NO_ERROR with an empty table is the real Windows shape
}

// ---- ICMP probe surface (UnityPlayer imports it) ----
void* TRT_GUEST_ABI iphlp_IcmpCreateFile(void) {
  char line[128];
  void* h = icmp_alloc();
  snprintf(line, sizeof(line),
           "iphlpapi: IcmpCreateFile -> %s (handle record; echo honestly "
           "fails)", h ? "handle" : "NULL");
  log_line(line);
  return h;
}

int TRT_GUEST_ABI iphlp_IcmpCloseHandle(void* h) {
  char line[128];
  if (!icmp_valid(h)) {
    snprintf(line, sizeof(line),
             "iphlpapi: IcmpCloseHandle -> FALSE (invalid handle)");
    log_line(line);
    return 0;
  }
  icmp_free(h);
  snprintf(line, sizeof(line), "iphlpapi: IcmpCloseHandle -> freed record");
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI iphlp_IcmpSendEcho(void* h, u32 dest, void* send, u16 ssize,
                                     void* opts, void* reply, u32 /*rsize*/,
                                     u32 timeout) {
  char line[160];
  (void)ssize; (void)opts; (void)reply; (void)timeout;
  if (!icmp_valid(h)) {
    snprintf(line, sizeof(line),
             "iphlpapi: IcmpSendEcho -> 0 (invalid handle)");
    log_line(line);
    return 0;
  }
  (void)send;
  snprintf(line, sizeof(line),
           "iphlpapi: IcmpSendEcho -> 0 (ERROR_NO_DATA: no raw sockets for "
           "the guest on console; dest=0x%08x)", dest);
  log_line(line);
  return 0;
}

// GetNetworkParams: no network stack for the guest -> honest NO_DATA.
u32 TRT_GUEST_ABI iphlp_GetNetworkParams(void* /*fixed_info*/, u32* len) {
  char line[128];
  if (!len) {
    snprintf(line, sizeof(line),
             "iphlpapi: GetNetworkParams -> ERROR_INVALID_PARAMETER (null len)");
    log_line(line);
    return k_err_invalid_parameter;
  }
  *len = 0;
  snprintf(line, sizeof(line),
           "iphlpapi: GetNetworkParams -> ERROR_NO_DATA (no network stack "
           "for the guest on console)");
  log_line(line);
  return k_err_no_data;
}

// GetIfEntry: same honest surface as GetIfTable — a single MIB_IFROW-shaped
// read the guest may do per adapter; with no interfaces, fail with NO_DATA.
u32 TRT_GUEST_ABI iphlp_GetIfEntry(void* row) {
  char line[128];
  if (!row) {
    snprintf(line, sizeof(line),
             "iphlpapi: GetIfEntry -> ERROR_INVALID_PARAMETER (null row)");
    log_line(line);
    return k_err_invalid_parameter;
  }
  snprintf(line, sizeof(line),
           "iphlpapi: GetIfEntry -> ERROR_NO_DATA (no interfaces: no network "
           "stack for the guest on console)");
  log_line(line);
  return k_err_no_data;
}

u32 TRT_GUEST_ABI iphlp_GetBestInterfaceEx(const void* dest_addr, u32* best_if) {
  if (!dest_addr || !best_if) return k_err_invalid_parameter;
  *best_if = 0;
  return 50;  // ERROR_NOT_SUPPORTED (fail-visible: offline network bridge)
}

u32 TRT_GUEST_ABI iphlp_if_nametoindex(const char* ifname) {
  (void)ifname;
  return 0;  // 0 = interface not found
}

u32 TRT_GUEST_ABI iphlp_GetIpAddrTable(void* table, u32* size, int order) {
  (void)order;
  if (!size) return k_err_invalid_parameter;
  // MIB_IPADDRTABLE { DWORD dwNumEntries; MIB_IPADDRROW table[1]; } = 28 bytes min
  const u32 need = 28u;
  if (!table || *size < need) {
    *size = need;
    return 122u;  // ERROR_INSUFFICIENT_BUFFER
  }
  memset(table, 0, need);
  u8* p = (u8*)table;
  *(u32*)(p + 0) = 1u;              // dwNumEntries
  *(u32*)(p + 4) = 0x0100007Fu;     // dwAddr = 127.0.0.1 (network byte order)
  *(u32*)(p + 8) = 1u;              // dwIndex = 1
  *(u32*)(p + 12) = 0x000000FFu;    // dwMask = 255.0.0.0
  *(u32*)(p + 16) = 0xFF00007Fu;    // dwBCastAddr = 127.255.255.255
  *(u32*)(p + 20) = 65535u;         // dwReasmSize
  *(u16*)(p + 24) = 1u;             // wType = MIB_IPADDR_PRIMARY
  *size = need;
  return 0u;  // NO_ERROR
}


void TRT_GUEST_ABI dns_DnsFree(void* data, u32 free_type) {
  // free_type: 0=DnsFreeFlat (single record), 1=DnsFreeRecordList,
  // 2=DnsFreeParsed. Our records are flat allocations, so Flat frees one
  // record and the other two free the whole chain.
  dns_record* r = (dns_record*)data;
  if (!r) return;
  if (free_type == 0) {
    free(r->name);
    if ((r->type == 5 || r->type == 12) && r->data.cname) free(r->data.cname);
    free(r);
    return;
  }
  dns_free_record_chain(r);
}

void TRT_GUEST_ABI dns_DnsRecordListFree(void* data, u32 free_type) {
  dns_DnsFree(data, free_type == 0 ? 1u : free_type);
}

u32 TRT_GUEST_ABI dns_DnsQuery_A(const char* name, u16 type, u32 opts,
                                 void* extra, void** results, void* reserved) {
  (void)opts;
  (void)extra;
  (void)reserved;
  return dns_query_impl(name, type, results, 0);
}

u32 TRT_GUEST_ABI dns_DnsQuery_W(const u16* name, u16 type, u32 opts,
                                 void* extra, void** results, void* reserved) {
  (void)opts;
  (void)extra;
  (void)reserved;
  if (!name) return 9003u;
  char name8[256];
  size_t o = 0;
  for (; name[o] && o + 1 < sizeof(name8); ++o)
    name8[o] = (char)name[o];
  name8[o] = 0;
  return dns_query_impl(name8, type, results, 1);
}

// Run 418 (rpcs3): DnsQueryEx(request, result, cancel) -- complete
// synchronously over the same resolver as DnsQuery_W and invoke the
// completion callback before returning ERROR_SUCCESS, which is a legal
// DnsQueryEx completion mode. DNS_QUERY_REQUEST/RESULT are the x64 layouts
// (rpcs3 is PE64): request Version@0 QueryName@8 QueryType@16
// QueryOptions@20 callback@40 context@48; result Version@0 QueryStatus@4
// QueryOptions@8 pQueryRecords@16.
u32 TRT_GUEST_ABI dns_DnsQueryEx(const u8* request, u8* result,
                                 void* /*cancel*/) {
  if (!request || !result) return 87u;  // ERROR_INVALID_PARAMETER
  const u32 version = *(const u32*)(request + 0);
  const u16* qname = *(const u16* const*)(request + 8);
  const u16 qtype = *(const u16*)(request + 16);
  const u64 qopts = *(const u64*)(request + 20);
  void* callback = *(void* const*)(request + 40);
  void* context = *(void* const*)(request + 48);
  if (version < 1 || !qname) return 87u;
  char name8[256];
  size_t o = 0;
  for (; qname[o] && o + 1 < sizeof(name8); ++o) name8[o] = (char)qname[o];
  name8[o] = 0;
  void* records = nullptr;
  const u32 status = dns_query_impl(name8, qtype, &records, 1);
  *(u32*)(result + 0) = 1;               // Version
  *(u32*)(result + 4) = status;          // QueryStatus
  *(u64*)(result + 8) = qopts;           // QueryOptions
  *(void**)(result + 16) = records;      // pQueryRecords
  if (callback) {
    typedef void (TRT_GUEST_ABI *dns_cb)(void*, void*);
    ((dns_cb)callback)(context, result);
  }
  return 0u;  // ERROR_SUCCESS: completed synchronously
}

u32 TRT_GUEST_ABI dns_DnsQuery_UTF8(const char* name, u16 type, u32 opts,
                                    void* extra, void** results,
                                    void* reserved) {
  (void)opts;
  (void)extra;
  (void)reserved;
  return dns_query_impl(name, type, results, 0);
}

u32 TRT_GUEST_ABI dns_DnsValidateName_A(const char* name, u32 format) {
  (void)format;
  return dns_validate_name_impl(name);
}

u32 TRT_GUEST_ABI dns_DnsValidateName_UTF8(const char* name, u32 format) {
  (void)format;
  return dns_validate_name_impl(name);
}

u32 TRT_GUEST_ABI dns_DnsValidateName_W(const u16* name, u32 format) {
  (void)format;
  if (!name) return 123u;
  char name8[256];
  size_t o = 0;
  for (; name[o] && o + 1 < sizeof(name8); ++o)
    name8[o] = (char)name[o];
  name8[o] = 0;
  return dns_validate_name_impl(name8);
}

// ---- interface / adapter gaps --------------------------------------------
// The loopback adapter is the one real interface: index 1, LUID with
// NetLuidIndex 1 / IfType 24 (LOOPBACK), name "Loopback". GetAdaptersInfo /
// GetAdaptersAddresses / GetIfTable stay at their stage5-frozen honest
// no-data answers (do not change them); these newer entry points return the
// loopback adapter, which is what GetIpAddrTable already reports.

// NET_LUID: bits [24..47] NetLuidIndex, [48..63] IfType (24 = LOOPBACK).
u64 loopback_luid(void) {
  return ((u64)1 << 24) | ((u64)24 << 48);
}

int luid_is_loopback(u64 luid) { return luid == loopback_luid(); }

// A fixed, stable GUID for the synthetic loopback adapter (consistent
// across calls, which is what callers use it for).
const u8 k_loopback_guid[16] = {0x12, 0x34, 0x56, 0x78, 0x12, 0x34, 0x12,
                                0x34, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC,
                                0xDE, 0xF0};

void wide_from_ascii(const char* s, u16* out, u32 cap) {
  u32 o = 0;
  if (s)
    for (; s[o] && o + 1 < cap; ++o) out[o] = (u16)(unsigned char)s[o];
  out[o] = 0;
}

// MIB_IF_ROW2 (full 1352-byte layout; fields after ConnectionType are
// 64-bit counters, all zero for the loopback adapter).
struct mib_if_row2 {
  u64 luid;                // 0
  u32 index;               // 8
  u8 guid[16];             // 12
  u16 alias[257];          // 28
  u16 desc[257];           // 542
  u32 phys_len;            // 1056
  u8 phys[32];             // 1060
  u8 perm_phys[32];        // 1092
  u32 mtu;                 // 1124
  u32 type;                // 1128
  u32 tunnel_type;         // 1132
  u32 media_type;          // 1136
  u32 phys_medium_type;    // 1140
  u32 access_type;         // 1144
  u32 direction_type;      // 1148
  u8 op_flags;             // 1152
  u8 _pad0[3];             // 1153
  u32 oper_status;         // 1156 (1 = IfOperStatusUp)
  u32 admin_status;        // 1160 (1 = NET_IF_ADMIN_STATUS_UP)
  u32 media_state;         // 1164 (1 = Connected)
  u8 net_guid[16];         // 1168
  u32 conn_type;           // 1184 (1 = dedicated)
  u64 tx_speed;            // 1192
  u64 rx_speed;            // 1200
  u64 in_octets;           // 1208
  u64 in_ucast_pkts;       // 1216
  u64 in_nucast_pkts;      // 1224
  u64 in_discards;         // 1232
  u64 in_errors;           // 1240
  u64 in_unknown_protos;   // 1248
  u64 in_ucast_octets;     // 1256
  u64 in_mcast_octets;     // 1264
  u64 in_bcast_octets;     // 1272
  u64 out_octets;          // 1280
  u64 out_ucast_pkts;      // 1288
  u64 out_nucast_pkts;     // 1296
  u64 out_discards;        // 1304
  u64 out_errors;          // 1312
  u64 out_ucast_octets;    // 1320
  u64 out_mcast_octets;    // 1328
  u64 out_bcast_octets;    // 1336
  u64 out_qlen;            // 1344
};

void fill_loopback_row(struct mib_if_row2* row) {
  memset(row, 0, sizeof(*row));
  row->luid = loopback_luid();
  row->index = 1;
  memcpy(row->guid, k_loopback_guid, 16);
  wide_from_ascii("Loopback", row->alias, 257);
  wide_from_ascii("Loopback", row->desc, 257);
  row->phys_len = 0;
  row->mtu = 65536;
  row->type = 24;  // IF_TYPE_SOFTWARE_LOOPBACK
  row->tunnel_type = 0;
  row->media_type = 0;
  row->phys_medium_type = 0;
  row->access_type = 1;  // NET_IF_ACCESS_LOOPBACK
  row->direction_type = 0;
  row->op_flags = 0;
  row->oper_status = 1;   // IfOperStatusUp
  row->admin_status = 1;  // NET_IF_ADMIN_STATUS_UP
  row->media_state = 1;   // MediaConnectStateConnected
  memcpy(row->net_guid, k_loopback_guid, 16);
  row->conn_type = 1;  // NET_IF_CONNECTION_DEDICATED
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceIndexToLuid(u32 index, u64* luid) {
  if (!luid) return k_err_invalid_parameter;
  if (index != 1) return 2u;  // ERROR_FILE_NOT_FOUND
  *luid = loopback_luid();
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceLuidToIndex(const u64* luid,
                                                     u32* index) {
  if (!luid || !index) return k_err_invalid_parameter;
  if (!luid_is_loopback(*luid)) return 2u;
  *index = 1;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceLuidToNameW(const u64* luid,
                                                    u16* name, u32 len) {
  if (!luid || !name || len == 0) return k_err_invalid_parameter;
  if (!luid_is_loopback(*luid)) return 2u;
  wide_from_ascii("Loopback", name, len);
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceLuidToNameA(const u64* luid,
                                                    char* name, u32 len) {
  if (!luid || !name || len == 0) return k_err_invalid_parameter;
  if (!luid_is_loopback(*luid)) return 2u;
  snprintf(name, len, "Loopback");
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceNameToLuidW(const u16* name,
                                                    u64* luid) {
  if (!name || !luid) return k_err_invalid_parameter;
  char name8[64];
  size_t o = 0;
  for (; name[o] && o + 1 < sizeof(name8); ++o)
    name8[o] = (char)name[o];
  name8[o] = 0;
  if (strcmp(name8, "Loopback") != 0) return 2u;
  *luid = loopback_luid();
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceNameToLuidA(const char* name,
                                                    u64* luid) {
  if (!name || !luid) return k_err_invalid_parameter;
  if (strcmp(name, "Loopback") != 0) return 2u;
  *luid = loopback_luid();
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetIfEntry2(void* row) {
  if (!row) return k_err_invalid_parameter;
  // The caller passes InterfaceIndex (or Luid) in the row; honour index 1.
  struct mib_if_row2* r = (struct mib_if_row2*)row;
  if (r->index != 0 && r->index != 1) return k_err_no_data;
  if (r->luid != 0 && !luid_is_loopback(r->luid)) return k_err_no_data;
  fill_loopback_row(r);
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetIfTable2Ex(u32 level, void** table) {
  (void)level;
  if (!table) return k_err_invalid_parameter;
  // MIB_IF_TABLE2: DWORD NumEntries (4) + padding (4) + MIB_IF_ROW2 Table[1].
  const u32 need = 8u + (u32)sizeof(struct mib_if_row2);
  u8* buf = (u8*)malloc(need);
  if (!buf) return 8u;  // ERROR_NOT_ENOUGH_MEMORY
  memset(buf, 0, need);
  *(u32*)buf = 1u;
  fill_loopback_row((struct mib_if_row2*)(buf + 8));
  *table = buf;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetIfTable2(void** table) {
  return iphlp_GetIfTable2Ex(0, table);
}

void TRT_GUEST_ABI iphlp_FreeMibTable(void* table) { free(table); }

u32 TRT_GUEST_ABI iphlp_GetBestInterface(u32 dest, u32* best_if) {
  (void)dest;
  if (!best_if) return k_err_invalid_parameter;
  *best_if = 1;  // the loopback adapter is the only interface
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetIpForwardTable(void* table, u32* size, int order) {
  (void)order;
  if (!size) return k_err_invalid_parameter;
  // MIB_IPFORWARDTABLE: DWORD dwNumEntries + MIB_IPFORWARDROW[1] (56 bytes).
  const u32 need = 4u + 56u;
  if (!table || *size < need) {
    *size = need;
    return 122u;  // ERROR_INSUFFICIENT_BUFFER
  }
  memset(table, 0, need);
  u8* p = (u8*)table;
  *(u32*)(p + 0) = 1u;   // dwNumEntries
  u8* r = p + 4;
  *(u32*)(r + 0) = 0u;            // dwForwardDest = 0.0.0.0 (default route)
  *(u32*)(r + 4) = 0u;            // dwForwardMask = 0.0.0.0
  *(u32*)(r + 8) = 0u;            // dwForwardPolicy
  *(u32*)(r + 12) = 0x0100007Fu;  // dwForwardNextHop = 127.0.0.1
  *(u32*)(r + 16) = 1u;           // dwForwardIfIndex = 1 (loopback)
  *(u32*)(r + 20) = 4u;           // dwForwardType = remote
  *(u32*)(r + 24) = 3u;           // dwForwardProto = netmgmt
  *(u32*)(r + 28) = 0u;           // dwForwardAge
  *(u32*)(r + 32) = 0u;           // dwForwardNextHopAS
  *(u32*)(r + 36) = 1u;           // dwForwardMetric1
  *(u32*)(r + 40) = 0xFFFFFFFFu;  // dwForwardMetric2 (not used)
  *(u32*)(r + 44) = 0xFFFFFFFFu;  // dwForwardMetric3
  *(u32*)(r + 48) = 0xFFFFFFFFu;  // dwForwardMetric4
  *(u32*)(r + 52) = 0xFFFFFFFFu;  // dwForwardMetric5
  *size = need;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetExtendedTcpTable(void* table, u32* size, int order,
                                            u32 family, u32 table_class,
                                            u32 reserved) {
  (void)table; (void)size; (void)order; (void)family; (void)table_class;
  (void)reserved;
  // The bridge does not track the guest's TCP connection table; an empty
  // table would be a lie (the guest does have sockets open), so this is an
  // honest NOT_SUPPORTED.
  return 50u;  // ERROR_NOT_SUPPORTED
}

u32 TRT_GUEST_ABI iphlp_GetExtendedUdpTable(void* table, u32* size, int order,
                                            u32 family, u32 table_class,
                                            u32 reserved) {
  (void)table; (void)size; (void)order; (void)family; (void)table_class;
  (void)reserved;
  return 50u;  // ERROR_NOT_SUPPORTED
}

void* TRT_GUEST_ABI iphlp_Icmp6CreateFile(void) {
  return icmp_alloc();  // same handle records as IcmpCreateFile
}

int TRT_GUEST_ABI iphlp_Icmp6SendEcho2(void* h, void* event, void* apc,
                                       void* apc_ctx, void* src, void* dst,
                                       void* req, u16 req_size, void* opts,
                                       void* reply, u32 reply_size,
                                       u32 timeout) {
  (void)event; (void)apc; (void)apc_ctx; (void)src; (void)dst; (void)req;
  (void)req_size; (void)opts; (void)reply; (void)reply_size; (void)timeout;
  if (!icmp_valid(h)) return 0;
  // No raw ICMP sockets for the guest: zero replies, honestly.
  return 0;
}

// ---- MIB change notifications (handle tag 0x4E = 'N') --------------------
namespace {
struct mib_notify_rec { u32 tag; };
mib_notify_rec g_mib_notify[32];

void* mib_notify_alloc(void) {
  for (u32 i = 0; i < 32; ++i) {
    if (!g_mib_notify[i].tag) {
      g_mib_notify[i].tag = 0x4Eu;
      return (void*)(uintptr_t)(0x4E000000u | i);
    }
  }
  return nullptr;
}
bool mib_notify_free(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  if ((v >> 24) == 0x4Eu && (v & 0xFFFFFFu) < 32 && g_mib_notify[v & 0xFFFFFFu].tag) {
    g_mib_notify[v & 0xFFFFFFu].tag = 0;
    return true;
  }
  return false;
}

// DNS context handles (tag 0x44 = 'D')
struct dns_ctx_rec { u32 tag; };
dns_ctx_rec g_dns_ctx[16];

void* dns_ctx_alloc(void) {
  for (u32 i = 0; i < 16; ++i) {
    if (!g_dns_ctx[i].tag) {
      g_dns_ctx[i].tag = 0x44u;
      return (void*)(uintptr_t)(0x44000000u | i);
    }
  }
  return nullptr;
}
void dns_ctx_free(void* h) {
  const u32 v = (u32)(uintptr_t)h;
  if ((v >> 24) == 0x44u && (v & 0xFFFFFFu) < 16) g_dns_ctx[v & 0xFFFFFFu].tag = 0;
}

static char ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int dns_cmp_ascii(const char* a, const char* b) {
  if (!a || !b) return 0;
  size_t la = strlen(a);
  size_t lb = strlen(b);
  if (la > 0 && a[la - 1] == '.') --la;
  if (lb > 0 && b[lb - 1] == '.') --lb;
  if (la != lb) return 0;
  for (size_t i = 0; i < la; ++i) {
    if (ascii_lower(a[i]) != ascii_lower(b[i])) return 0;
  }
  return 1;
}

static int dns_cmp_wide(const u16* a, const u16* b) {
  if (!a || !b) return 0;
  size_t la = 0, lb = 0;
  while (a[la]) ++la;
  while (b[lb]) ++lb;
  if (la > 0 && a[la - 1] == (u16)'.') --la;
  if (lb > 0 && b[lb - 1] == (u16)'.') --lb;
  if (la != lb) return 0;
  for (size_t i = 0; i < la; ++i) {
    u16 ca = a[i];
    u16 cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = (u16)(ca + ('a' - 'A'));
    if (cb >= 'A' && cb <= 'Z') cb = (u16)(cb + ('a' - 'A'));
    if (ca != cb) return 0;
  }
  return 1;
}

static u16* dup_wstr(const u16* s) {
  if (!s) return nullptr;
  size_t n = 0;
  while (s[n]) ++n;
  u16* out = (u16*)malloc((n + 1) * sizeof(u16));
  if (!out) return nullptr;
  memcpy(out, s, (n + 1) * sizeof(u16));
  return out;
}
}  // namespace

u32 TRT_GUEST_ABI iphlp_NotifyIpInterfaceChange(u32 family, void* callback,
                                                void* caller_ctx,
                                                int initial_notification,
                                                void** handle) {
  (void)family; (void)caller_ctx; (void)initial_notification;
  if (!callback || !handle) return k_err_invalid_parameter;
  void* h = mib_notify_alloc();
  if (!h) return 8u;  // ERROR_NOT_ENOUGH_MEMORY
  *handle = h;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_CancelMibChangeNotify2(void* handle) {
  if (!handle) return k_err_invalid_parameter;
  return mib_notify_free(handle) ? 0u : k_err_invalid_parameter;
}

u32 TRT_GUEST_ABI iphlp_NotifyUnicastIpAddressChange(u32 family, void* callback,
                                                     void* caller_ctx,
                                                     int initial_notification,
                                                     void** handle) {
  return iphlp_NotifyIpInterfaceChange(family, callback, caller_ctx,
                                       initial_notification, handle);
}

u32 TRT_GUEST_ABI iphlp_NotifyRouteChange2(u32 family, void* callback,
                                           void* caller_ctx,
                                           int initial_notification,
                                           void** handle) {
  return iphlp_NotifyIpInterfaceChange(family, callback, caller_ctx,
                                       initial_notification, handle);
}

u32 TRT_GUEST_ABI iphlp_GetNumberOfInterfaces(u32* num_if) {
  if (!num_if) return k_err_invalid_parameter;
  *num_if = 1u;  // loopback interface
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetFriendlyIfIndex(u32 if_index) {
  return if_index;
}

char* TRT_GUEST_ABI iphlp_if_indextoname(u32 if_index, char* if_name) {
  if (!if_name || if_index != 1u) return nullptr;
  memcpy(if_name, "lo", 3);
  return if_name;
}

u32 TRT_GUEST_ABI iphlp_ConvertLengthToIpv4Mask(u32 mask_len, u32* mask) {
  if (!mask) return k_err_invalid_parameter;
  if (mask_len > 32u) {
    *mask = 0xFFFFFFFFu;
    return k_err_invalid_parameter;
  }
  if (mask_len == 0u) {
    *mask = 0u;
    return 0;
  }
  const u32 host_mask = ~0u << (32u - mask_len);
  *mask = htonl(host_mask);
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertIpv4MaskToLength(u32 mask, u8* mask_len) {
  if (!mask_len) return k_err_invalid_parameter;
  const u32 h = ntohl(mask);
  // Check contiguous leading 1s: (~h + 1) & (~h) == 0.
  const u32 inv = ~h;
  if ((inv & (inv + 1u)) != 0u) return k_err_invalid_parameter;
  u8 bits = 0;
  for (u32 m = 0x80000000u; m && (h & m); m >>= 1) ++bits;
  *mask_len = bits;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetBestRoute(u32 dest_addr, u32 src_addr,
                                     void* best_route) {
  (void)dest_addr; (void)src_addr;
  if (!best_route) return k_err_invalid_parameter;
  u8* r = (u8*)best_route;
  memset(r, 0, 56);
  *(u32*)(r + 0) = 0u;            // dwForwardDest = 0.0.0.0
  *(u32*)(r + 4) = 0u;            // dwForwardMask = 0.0.0.0
  *(u32*)(r + 8) = 0u;            // dwForwardPolicy
  *(u32*)(r + 12) = 0x0100007Fu;  // dwForwardNextHop = 127.0.0.1
  *(u32*)(r + 16) = 1u;           // dwForwardIfIndex = 1
  *(u32*)(r + 20) = 4u;           // dwForwardType = remote
  *(u32*)(r + 24) = 3u;           // dwForwardProto = netmgmt
  *(u32*)(r + 36) = 1u;           // dwForwardMetric1
  *(u32*)(r + 40) = 0xFFFFFFFFu;
  *(u32*)(r + 44) = 0xFFFFFFFFu;
  *(u32*)(r + 48) = 0xFFFFFFFFu;
  *(u32*)(r + 52) = 0xFFFFFFFFu;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetUnicastIpAddressTable(u32 family, void** table) {
  if (!table) return k_err_invalid_parameter;
  if (family != 0 /* AF_UNSPEC */ && family != 2 /* AF_INET */ &&
      family != 23 /* AF_INET6 */) {
    return k_err_invalid_parameter;
  }
  // MIB_UNICASTIPADDRESS_ROW is 80 bytes (SOCKADDR_INET 28 + pad 4 + LUID 8 +
  // IfIndex 4 + PrefixOrigin 4 + SuffixOrigin 4 + ValidLifetime 4 +
  // PreferredLifetime 4 + OnLinkPrefixLength 1 + SkipAsSource 1 + pad 2 +
  // DadState 4 + ScopeId 4 + CreationTimeStamp 8).
  constexpr u32 k_row_sz = 80u;
  const u32 count = (family == 0) ? 2u : 1u;
  const u32 need = 8u + count * k_row_sz;
  u8* buf = (u8*)calloc(1, need);
  if (!buf) return 8u;
  *(u32*)buf = count;
  u32 idx = 0;
  if (family == 0 || family == 2) {
    u8* row = buf + 8u + idx * k_row_sz;
    *(u16*)(row + 0) = 2;              // AF_INET
    *(u32*)(row + 4) = 0x0100007Fu;    // 127.0.0.1
    *(u64*)(row + 32) = loopback_luid();
    *(u32*)(row + 40) = 1u;            // InterfaceIndex
    *(u32*)(row + 44) = 1u;            // IpPrefixOriginManual
    *(u32*)(row + 48) = 1u;            // IpSuffixOriginManual
    *(u32*)(row + 52) = 0xFFFFFFFFu;   // ValidLifetime
    *(u32*)(row + 56) = 0xFFFFFFFFu;   // PreferredLifetime
    row[60] = 8u;                      // OnLinkPrefixLength (/8)
    *(u32*)(row + 64) = 4u;            // IpDadStatePreferred
    ++idx;
  }
  if (family == 0 || family == 23) {
    u8* row = buf + 8u + idx * k_row_sz;
    *(u16*)(row + 0) = 23;             // AF_INET6
    row[23] = 1u;                      // ::1 (offset 8 + 15)
    *(u64*)(row + 32) = loopback_luid();
    *(u32*)(row + 40) = 1u;
    *(u32*)(row + 44) = 1u;
    *(u32*)(row + 48) = 1u;
    *(u32*)(row + 52) = 0xFFFFFFFFu;
    *(u32*)(row + 56) = 0xFFFFFFFFu;
    row[60] = 128u;                    // /128
    *(u32*)(row + 64) = 4u;            // IpDadStatePreferred
    ++idx;
  }
  *table = buf;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetIpForwardTable2(u32 family, void** table) {
  if (!table) return k_err_invalid_parameter;
  if (family != 0 && family != 2 && family != 23) return k_err_invalid_parameter;
  // MIB_IPFORWARD_ROW2 is 104 bytes.
  constexpr u32 k_row_sz = 104u;
  const u32 need = 8u + k_row_sz;
  u8* buf = (u8*)calloc(1, need);
  if (!buf) return 8u;
  *(u32*)buf = 1u;
  u8* row = buf + 8u;
  *(u64*)(row + 0) = loopback_luid();
  *(u32*)(row + 8) = 1u;               // InterfaceIndex
  const u16 af = (family == 23) ? 23 : 2;
  *(u16*)(row + 12) = af;              // DestinationPrefix.Prefix.si_family
  *(u16*)(row + 44) = af;              // NextHop.si_family
  if (af == 2) *(u32*)(row + 48) = 0x0100007Fu;
  else row[44 + 8 + 15] = 1u;
  *(u32*)(row + 76) = 1u;              // Metric
  *(u32*)(row + 80) = 3u;              // Protocol = MIB_IPPROTO_NETMGMT
  *(u32*)(row + 84) = 1u;              // Loopback = TRUE
  *table = buf;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetTcpTable(void* table, u32* size, int order) {
  (void)order;
  if (!size) return k_err_invalid_parameter;
  if (!table || *size < 4u) {
    *size = 4u;
    return 122u;  // ERROR_INSUFFICIENT_BUFFER
  }
  *(u32*)table = 0u;
  *size = 4u;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetUdpTable(void* table, u32* size, int order) {
  (void)order;
  if (!size) return k_err_invalid_parameter;
  if (!table || *size < 4u) {
    *size = 4u;
    return 122u;  // ERROR_INSUFFICIENT_BUFFER
  }
  *(u32*)table = 0u;
  *size = 4u;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetIpStatisticsEx(void* stats, u32 family) {
  if (!stats) return k_err_invalid_parameter;
  if (family != 2 && family != 23) return k_err_invalid_parameter;
  // MIB_IPSTATS is 92 bytes (23 DWORDs).
  memset(stats, 0, 92);
  u32* d = (u32*)stats;
  d[0] = 2u;   // MIB_IP_NOT_FORWARDING
  d[1] = 64u;  // dwDefaultTTL
  d[19] = 1u;  // dwNumIf
  d[20] = 1u;  // dwNumAddr
  d[21] = 1u;  // dwNumRoutes
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetIpStatistics(void* stats) {
  return iphlp_GetIpStatisticsEx(stats, 2 /* AF_INET */);
}

u32 TRT_GUEST_ABI iphlp_GetTcpStatisticsEx(void* stats, u32 family) {
  if (!stats) return k_err_invalid_parameter;
  if (family != 2 && family != 23) return k_err_invalid_parameter;
  // MIB_TCPSTATS is 60 bytes (15 DWORDs).
  memset(stats, 0, 60);
  u32* d = (u32*)stats;
  d[0] = 4u;           // MIB_TCP_RTO_VANJ
  d[1] = 300u;         // dwRtoMin
  d[2] = 120000u;      // dwRtoMax
  d[3] = 0xFFFFFFFFu;  // dwMaxConn
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetTcpStatistics(void* stats) {
  return iphlp_GetTcpStatisticsEx(stats, 2 /* AF_INET */);
}

u32 TRT_GUEST_ABI iphlp_GetUdpStatisticsEx(void* stats, u32 family) {
  if (!stats) return k_err_invalid_parameter;
  if (family != 2 && family != 23) return k_err_invalid_parameter;
  // MIB_UDPSTATS is 20 bytes (5 DWORDs).
  memset(stats, 0, 20);
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetUdpStatistics(void* stats) {
  return iphlp_GetUdpStatisticsEx(stats, 2 /* AF_INET */);
}

u32 TRT_GUEST_ABI iphlp_GetIcmpStatisticsEx(void* stats, u32 family) {
  if (!stats) return k_err_invalid_parameter;
  if (family != 2 && family != 23) return k_err_invalid_parameter;
  // MIB_ICMP_EX is 2064 bytes (2 * (2 + 256) DWORDs).
  memset(stats, 0, 2064);
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetIcmpStatistics(void* stats) {
  if (!stats) return k_err_invalid_parameter;
  // MIB_ICMP is 104 bytes (2 * 13 DWORDs).
  memset(stats, 0, 104);
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetInterfaceInfo(void* table, u32* size) {
  if (!size) return k_err_invalid_parameter;
  // IP_INTERFACE_INFO: LONG NumAdapters (4) + IP_ADAPTER_INDEX_MAP (4 + 256 = 260).
  constexpr u32 need = 4u + 260u;
  if (!table || *size < need) {
    *size = need;
    return 122u;  // ERROR_INSUFFICIENT_BUFFER
  }
  memset(table, 0, need);
  u8* p = (u8*)table;
  *(u32*)(p + 0) = 1u;  // NumAdapters
  *(u32*)(p + 4) = 1u;  // Adapter[0].Index
  wide_from_ascii("\\DEVICE\\TCPIP_lo", (u16*)(p + 8), 128);
  *size = need;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_GetPerAdapterInfo(u32 if_index, void* info, u32* size) {
  if (!size) return k_err_invalid_parameter;
  if (if_index != 1u) return k_err_no_data;
  // IP_PER_ADAPTER_INFO (Win64): AutoconfigEnabled(4) + AutoconfigActive(4) +
  // CurrentDnsServer(8) + DnsServerList(IP_ADDR_STRING = 48) = 64 bytes.
  constexpr u32 need = 64u;
  if (!info || *size < need) {
    *size = need;
    return 111u;  // ERROR_BUFFER_OVERFLOW
  }
  memset(info, 0, need);
  *size = need;
  return 0;
}

u32 TRT_GUEST_ABI iphlp_SendARP(u32 dest_ip, u32 src_ip, void* mac_addr,
                                u32* phy_addr_len) {
  (void)src_ip;
  if (!mac_addr || !phy_addr_len) return k_err_invalid_parameter;
  if (*phy_addr_len < 6u) {
    *phy_addr_len = 6u;
    return 122u;
  }
  if (dest_ip == 0x0100007Fu) {
    memset(mac_addr, 0, 6);
    *phy_addr_len = 6u;
    return 0;
  }
  return 67u;  // ERROR_BAD_NET_NAME (no raw ARP on MSIX/console)
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceLuidToGuid(const u64* luid, u8* guid) {
  if (!luid || !guid) return k_err_invalid_parameter;
  if (!luid_is_loopback(*luid)) return 2u;  // ERROR_FILE_NOT_FOUND
  memcpy(guid, k_loopback_guid, 16);
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceGuidToLuid(const u8* guid, u64* luid) {
  if (!guid || !luid) return k_err_invalid_parameter;
  if (memcmp(guid, k_loopback_guid, 16) != 0) return 2u;
  *luid = loopback_luid();
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceLuidToAlias(const u64* luid, u16* alias,
                                                    u32 len) {
  if (!luid || !alias || len == 0) return k_err_invalid_parameter;
  if (!luid_is_loopback(*luid)) return 2u;
  constexpr const char* k_alias = "Loopback";
  if (len < strlen(k_alias) + 1) return 122u;
  wide_from_ascii(k_alias, alias, len);
  return 0;
}

u32 TRT_GUEST_ABI iphlp_ConvertInterfaceAliasToLuid(const u16* alias,
                                                    u64* luid) {
  if (!alias || !luid) return k_err_invalid_parameter;
  char a8[64];
  size_t i = 0;
  for (; alias[i] && i + 1 < sizeof(a8); ++i) a8[i] = (char)(alias[i] & 0x7F);
  a8[i] = 0;
  if (strcmp(a8, "Loopback") != 0 && strcmp(a8, "lo") != 0) return 2u;
  *luid = loopback_luid();
  return 0;
}

// ---- additional dnsapi.dll exports ---------------------------------------
int TRT_GUEST_ABI dns_DnsNameCompare_A(const char* n1, const char* n2) {
  return dns_cmp_ascii(n1, n2);
}

int TRT_GUEST_ABI dns_DnsNameCompare_W(const u16* n1, const u16* n2) {
  return dns_cmp_wide(n1, n2);
}

int TRT_GUEST_ABI dns_DnsFlushResolverCache(void) { return 1; }

int TRT_GUEST_ABI dns_DnsFlushResolverCacheEntry_A(const char* name) {
  return (name && name[0]) ? 1 : 0;
}

int TRT_GUEST_ABI dns_DnsFlushResolverCacheEntry_W(const u16* name) {
  return (name && name[0]) ? 1 : 0;
}

int TRT_GUEST_ABI dns_DnsFlushResolverCacheEntry_UTF8(const char* name) {
  return (name && name[0]) ? 1 : 0;
}

u32 TRT_GUEST_ABI dns_DnsAcquireContextHandle_A(u32 flags, void* creds,
                                                void** ctx) {
  (void)flags; (void)creds;
  if (!ctx) return k_err_invalid_parameter;
  void* h = dns_ctx_alloc();
  if (!h) return 8u;
  *ctx = h;
  return 0;
}

u32 TRT_GUEST_ABI dns_DnsAcquireContextHandle_W(u32 flags, void* creds,
                                                void** ctx) {
  return dns_DnsAcquireContextHandle_A(flags, creds, ctx);
}

void TRT_GUEST_ABI dns_DnsReleaseContextHandle(void* ctx) {
  if (ctx) dns_ctx_free(ctx);
}

int TRT_GUEST_ABI dns_DnsRecordCompare(const void* r1, const void* r2) {
  if (!r1 || !r2) return 0;
  const dns_record* a = (const dns_record*)r1;
  const dns_record* b = (const dns_record*)r2;
  if (a->type != b->type || a->data_len != b->data_len) return 0;
  if (!dns_cmp_wide(a->name, b->name)) return 0;
  if (a->type == 1 /* A */) return a->data.ipv4 == b->data.ipv4 ? 1 : 0;
  if (a->type == 28 /* AAAA */)
    return memcmp(a->data.ipv6, b->data.ipv6, 16) == 0 ? 1 : 0;
  if (a->type == 5 /* CNAME */ || a->type == 12 /* PTR */)
    return dns_cmp_wide(a->data.cname, b->data.cname);
  return memcmp(&a->data, &b->data,
                a->data_len < sizeof(a->data) ? a->data_len : sizeof(a->data)) == 0
             ? 1
             : 0;
}

void* TRT_GUEST_ABI dns_DnsRecordCopyEx(const void* rec, u32 char_in,
                                        u32 char_out) {
  (void)char_in; (void)char_out;
  if (!rec) return nullptr;
  const dns_record* in = (const dns_record*)rec;
  dns_record* out = (dns_record*)calloc(1, sizeof(dns_record));
  if (!out) return nullptr;
  out->next = nullptr;
  out->name = dup_wstr(in->name);
  out->type = in->type;
  out->data_len = in->data_len;
  out->flags = in->flags;
  out->ttl = in->ttl;
  out->reserved = in->reserved;
  if (in->type == 5 || in->type == 12) {
    out->data.cname = dup_wstr(in->data.cname);
  } else {
    memcpy(&out->data, &in->data, sizeof(out->data));
  }
  return out;
}

void* TRT_GUEST_ABI dns_DnsRecordSetCopyEx(const void* rec, u32 char_in,
                                           u32 char_out) {
  const dns_record* cur = (const dns_record*)rec;
  dns_record* head = nullptr;
  dns_record* tail = nullptr;
  while (cur) {
    dns_record* copy = (dns_record*)dns_DnsRecordCopyEx(cur, char_in, char_out);
    if (!copy) {
      dns_DnsRecordListFree(head, 1);
      return nullptr;
    }
    if (!head) head = copy;
    else tail->next = copy;
    tail = copy;
    cur = cur->next;
  }
  return head;
}

int trt_bridge_register_iphlpapi(void) {
  static const trt_named_fn k_fns[] = {
      {"GetAdaptersInfo", (void*)&iphlp_GetAdaptersInfo},
      {"GetAdaptersAddresses", (void*)&iphlp_GetAdaptersAddresses},
      {"GetIfTable", (void*)&iphlp_GetIfTable},
      {"GetIpAddrTable", (void*)&iphlp_GetIpAddrTable},
      {"GetNetworkParams", (void*)&iphlp_GetNetworkParams},
      {"GetIfEntry", (void*)&iphlp_GetIfEntry},
      {"IcmpCreateFile", (void*)&iphlp_IcmpCreateFile},
      {"IcmpCloseHandle", (void*)&iphlp_IcmpCloseHandle},
      {"IcmpSendEcho", (void*)&iphlp_IcmpSendEcho},
      {"GetBestInterfaceEx", (void*)&iphlp_GetBestInterfaceEx},
      {"if_nametoindex", (void*)&iphlp_if_nametoindex},
      {"ConvertInterfaceIndexToLuid", (void*)&iphlp_ConvertInterfaceIndexToLuid},
      {"ConvertInterfaceLuidToIndex", (void*)&iphlp_ConvertInterfaceLuidToIndex},
      {"ConvertInterfaceLuidToNameW", (void*)&iphlp_ConvertInterfaceLuidToNameW},
      {"ConvertInterfaceLuidToNameA", (void*)&iphlp_ConvertInterfaceLuidToNameA},
      {"ConvertInterfaceNameToLuidW", (void*)&iphlp_ConvertInterfaceNameToLuidW},
      {"ConvertInterfaceNameToLuidA", (void*)&iphlp_ConvertInterfaceNameToLuidA},
      {"GetIfEntry2", (void*)&iphlp_GetIfEntry2},
      {"GetIfTable2", (void*)&iphlp_GetIfTable2},
      {"GetIfTable2Ex", (void*)&iphlp_GetIfTable2Ex},
      {"FreeMibTable", (void*)&iphlp_FreeMibTable},
      {"GetBestInterface", (void*)&iphlp_GetBestInterface},
      {"GetIpForwardTable", (void*)&iphlp_GetIpForwardTable},
      {"GetExtendedTcpTable", (void*)&iphlp_GetExtendedTcpTable},
      {"GetExtendedUdpTable", (void*)&iphlp_GetExtendedUdpTable},
      {"Icmp6CreateFile", (void*)&iphlp_Icmp6CreateFile},
      {"Icmp6SendEcho2", (void*)&iphlp_Icmp6SendEcho2},
      {"NotifyIpInterfaceChange", (void*)&iphlp_NotifyIpInterfaceChange},
      {"CancelMibChangeNotify2", (void*)&iphlp_CancelMibChangeNotify2},
      {"NotifyUnicastIpAddressChange", (void*)&iphlp_NotifyUnicastIpAddressChange},
      {"NotifyRouteChange2", (void*)&iphlp_NotifyRouteChange2},
      {"GetNumberOfInterfaces", (void*)&iphlp_GetNumberOfInterfaces},
      {"GetFriendlyIfIndex", (void*)&iphlp_GetFriendlyIfIndex},
      {"if_indextoname", (void*)&iphlp_if_indextoname},
      {"ConvertLengthToIpv4Mask", (void*)&iphlp_ConvertLengthToIpv4Mask},
      {"ConvertIpv4MaskToLength", (void*)&iphlp_ConvertIpv4MaskToLength},
      {"GetBestRoute", (void*)&iphlp_GetBestRoute},
      {"GetUnicastIpAddressTable", (void*)&iphlp_GetUnicastIpAddressTable},
      {"GetIpForwardTable2", (void*)&iphlp_GetIpForwardTable2},
      {"GetTcpTable", (void*)&iphlp_GetTcpTable},
      {"GetUdpTable", (void*)&iphlp_GetUdpTable},
      {"GetIpStatistics", (void*)&iphlp_GetIpStatistics},
      {"GetIpStatisticsEx", (void*)&iphlp_GetIpStatisticsEx},
      {"GetTcpStatistics", (void*)&iphlp_GetTcpStatistics},
      {"GetTcpStatisticsEx", (void*)&iphlp_GetTcpStatisticsEx},
      {"GetUdpStatistics", (void*)&iphlp_GetUdpStatistics},
      {"GetUdpStatisticsEx", (void*)&iphlp_GetUdpStatisticsEx},
      {"GetIcmpStatistics", (void*)&iphlp_GetIcmpStatistics},
      {"GetIcmpStatisticsEx", (void*)&iphlp_GetIcmpStatisticsEx},
      {"GetInterfaceInfo", (void*)&iphlp_GetInterfaceInfo},
      {"GetPerAdapterInfo", (void*)&iphlp_GetPerAdapterInfo},
      {"SendARP", (void*)&iphlp_SendARP},
      {"ConvertInterfaceLuidToGuid", (void*)&iphlp_ConvertInterfaceLuidToGuid},
      {"ConvertInterfaceGuidToLuid", (void*)&iphlp_ConvertInterfaceGuidToLuid},
      {"ConvertInterfaceLuidToAlias", (void*)&iphlp_ConvertInterfaceLuidToAlias},
      {"ConvertInterfaceAliasToLuid", (void*)&iphlp_ConvertInterfaceAliasToLuid},
  };
  trt_module_register("iphlpapi.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  static const trt_named_fn k_dns_fns[] = {
      {"DnsFree", (void*)&dns_DnsFree},
      {"DnsRecordListFree", (void*)&dns_DnsRecordListFree},
      {"DnsQuery_A", (void*)&dns_DnsQuery_A},
      {"DnsQuery_W", (void*)&dns_DnsQuery_W},
      {"DnsQuery_UTF8", (void*)&dns_DnsQuery_UTF8},
      {"DnsQueryEx", (void*)&dns_DnsQueryEx},
      {"DnsValidateName_A", (void*)&dns_DnsValidateName_A},
      {"DnsValidateName_UTF8", (void*)&dns_DnsValidateName_UTF8},
      {"DnsValidateName_W", (void*)&dns_DnsValidateName_W},
      {"DnsNameCompare_A", (void*)&dns_DnsNameCompare_A},
      {"DnsNameCompare_W", (void*)&dns_DnsNameCompare_W},
      {"DnsFlushResolverCache", (void*)&dns_DnsFlushResolverCache},
      {"DnsFlushResolverCacheEntry_A", (void*)&dns_DnsFlushResolverCacheEntry_A},
      {"DnsFlushResolverCacheEntry_W", (void*)&dns_DnsFlushResolverCacheEntry_W},
      {"DnsFlushResolverCacheEntry_UTF8", (void*)&dns_DnsFlushResolverCacheEntry_UTF8},
      {"DnsAcquireContextHandle_A", (void*)&dns_DnsAcquireContextHandle_A},
      {"DnsAcquireContextHandle_W", (void*)&dns_DnsAcquireContextHandle_W},
      {"DnsReleaseContextHandle", (void*)&dns_DnsReleaseContextHandle},
      {"DnsRecordCompare", (void*)&dns_DnsRecordCompare},
      {"DnsRecordCopyEx", (void*)&dns_DnsRecordCopyEx},
      {"DnsRecordSetCopyEx", (void*)&dns_DnsRecordSetCopyEx},
  };
  trt_module_register("dnsapi.dll", TRT_ROUTE_BUILTIN, k_dns_fns,
                      (int)(sizeof(k_dns_fns) / sizeof(k_dns_fns[0])));
  return 0;
}

}  // extern "C"
