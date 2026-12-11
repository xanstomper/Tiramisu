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
  };
  trt_module_register("iphlpapi.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  static const trt_named_fn k_dns_fns[] = {
      {"DnsFree", (void*)&dns_DnsFree},
      {"DnsRecordListFree", (void*)&dns_DnsRecordListFree},
      {"DnsQuery_A", (void*)&dns_DnsQuery_A},
      {"DnsQuery_W", (void*)&dns_DnsQuery_W},
      {"DnsQuery_UTF8", (void*)&dns_DnsQuery_UTF8},
      {"DnsValidateName_A", (void*)&dns_DnsValidateName_A},
      {"DnsValidateName_UTF8", (void*)&dns_DnsValidateName_UTF8},
      {"DnsValidateName_W", (void*)&dns_DnsValidateName_W},
  };
  trt_module_register("dnsapi.dll", TRT_ROUTE_BUILTIN, k_dns_fns,
                      (int)(sizeof(k_dns_fns) / sizeof(k_dns_fns[0])));
  return 0;
}

}  // extern "C"
