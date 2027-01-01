// tiramisu/tests/test_wine_networking.cpp
// Unit tests for Lane 8 Wine networking POSIX-to-MSIX exports across
// ws2_32.dll, iphlpapi.dll, dnsapi.dll, winhttp.dll, wininet.dll, wldap32.dll.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_ws2.h"
#include "../src/trt/bridge_iphlpapi.h"
#include "../src/trt/bridge_winhttp.h"
#include "../src/trt/bridge_wininet.h"
#include "../src/trt/bridge_wldap32.h"
#include "../src/trt/bridge_msvcrt.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
void* TRT_GUEST_ABI trt_GetStdHandle(u32 handle_id);
int TRT_STDCALL trt_WriteFile(void* h, const void* buf, u32 bytes, u32* written, void* ov);
int TRT_STDCALL trt_ReadFile(void* h, void* buf, u32 bytes, u32* read, void* ov);
u32 TRT_STDCALL trt_GetFileType(void* h);
}

static int g_pass = 0;
static int g_fail = 0;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (cond) {                                                                \
      ++g_pass;                                                                \
    } else {                                                                   \
      ++g_fail;                                                                \
      printf("  FAIL: %s (line %d)\n", msg, __LINE__);                         \
    }                                                                          \
  } while (0)

template <typename Fn>
static Fn sym_mod(const char* mod, const char* name) {
  void* p = trt_resolve_export(mod, name, 0);
  if (!p) printf("  MISSING SYMBOL: %s!%s\n", mod, name);
  return reinterpret_cast<Fn>(p);
}

template <typename Fn>
static Fn sym_ws2(const char* name) {
  void* p = trt_ws2_resolve(name);
  if (!p) printf("  MISSING WS2 SYMBOL: %s\n", name);
  return reinterpret_cast<Fn>(p);
}

static void ascii_to_w(const char* s, u16* out, size_t cap) {
  size_t i = 0;
  for (; s[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)s[i];
  out[i] = 0;
}

static bool w_eq_ascii(const u16* w, const char* a) {
  size_t i = 0;
  while (w[i] && a[i]) {
    if (w[i] != (u16)(u8)a[i]) return false;
    ++i;
  }
  return w[i] == 0 && a[i] == 0;
}

static void test_ws2() {
  printf("[ws2_32.dll]\n");
  using WSAStringToAddressAFn = i32(TRT_GUEST_ABI*)(const char*, i32, const void*, u8*, i32*);
  using WSAStringToAddressWFn = i32(TRT_GUEST_ABI*)(const u16*, i32, const void*, u8*, i32*);
  using WSAAddressToStringAFn = i32(TRT_GUEST_ABI*)(const u8*, u32, const void*, char*, u32*);
  using WSAAddressToStringWFn = i32(TRT_GUEST_ABI*)(const u8*, u32, const void*, u16*, u32*);
  using WSAGetLastErrorFn = i32(TRT_GUEST_ABI*)(void);
  using SocketFn = u64(TRT_GUEST_ABI*)(i32, i32, i32);
  using BindFn = i32(TRT_GUEST_ABI*)(u64, const u8*, i32);
  using GetsocknameFn = i32(TRT_GUEST_ABI*)(u64, u8*, i32*);
  using ListenFn = i32(TRT_GUEST_ABI*)(u64, i32);
  using ConnectFn = i32(TRT_GUEST_ABI*)(u64, const u8*, i32);
  using ClosesocketFn = i32(TRT_GUEST_ABI*)(u64);
  using WSAAcceptFn = u64(TRT_GUEST_ABI*)(u64, u8*, i32*, void*, uintptr_t);
  using WSARecvDisconnectFn = i32(TRT_GUEST_ABI*)(u64, void*);
  using WSADuplicateSocketWFn = i32(TRT_GUEST_ABI*)(u64, u32, void*);
  using GetHostNameWFn = i32(TRT_GUEST_ABI*)(u16*, i32);
  using GetAddrInfoExAFn = i32(TRT_GUEST_ABI*)(const char*, const char*, u32, void*, const void*, void**, void*, void*, void*, void**);
  using FreeAddrInfoExFn = void(TRT_GUEST_ABI*)(void*);
  using WSAEnumProtocolsFn = i32(TRT_GUEST_ABI*)(const i32*, void*, u32*);

  struct wsabuf { u32 len; u32 _pad; void* buf; };
  using WSASendToFn = i32(TRT_GUEST_ABI*)(u64, const wsabuf*, u32, u32*, u32, const u8*, i32, void*, void*);
  using WSARecvFromFn = i32(TRT_GUEST_ABI*)(u64, const wsabuf*, u32, u32*, u32*, u8*, i32*, void*, void*);

  auto pStrToAddrA = sym_ws2<WSAStringToAddressAFn>("WSAStringToAddressA");
  auto pStrToAddrW = sym_ws2<WSAStringToAddressWFn>("WSAStringToAddressW");
  auto pAddrToStrA = sym_ws2<WSAAddressToStringAFn>("WSAAddressToStringA");
  auto pAddrToStrW = sym_ws2<WSAAddressToStringWFn>("WSAAddressToStringW");
  auto pGetLastErr = sym_ws2<WSAGetLastErrorFn>("WSAGetLastError");
  auto pSocket = sym_ws2<SocketFn>("socket");
  auto pBind = sym_ws2<BindFn>("bind");
  auto pGetsockname = sym_ws2<GetsocknameFn>("getsockname");
  auto pListen = sym_ws2<ListenFn>("listen");
  auto pConnect = sym_ws2<ConnectFn>("connect");
  auto pClose = sym_ws2<ClosesocketFn>("closesocket");
  auto pWSAAccept = sym_ws2<WSAAcceptFn>("WSAAccept");
  auto pWSARecvDisc = sym_ws2<WSARecvDisconnectFn>("WSARecvDisconnect");
  auto pWSASendTo = sym_ws2<WSASendToFn>("WSASendTo");
  auto pWSARecvFrom = sym_ws2<WSARecvFromFn>("WSARecvFrom");
  auto pDupW = sym_ws2<WSADuplicateSocketWFn>("WSADuplicateSocketW");
  auto pHostW = sym_ws2<GetHostNameWFn>("GetHostNameW");
  auto pGetAddrExA = sym_ws2<GetAddrInfoExAFn>("GetAddrInfoExA");
  auto pFreeAddrEx = sym_ws2<FreeAddrInfoExFn>("FreeAddrInfoEx");
  auto pFreeAddrExA = sym_ws2<FreeAddrInfoExFn>("FreeAddrInfoExA");
  auto pEnumA = sym_ws2<WSAEnumProtocolsFn>("WSAEnumProtocolsA");
  auto pEnumW = sym_ws2<WSAEnumProtocolsFn>("WSAEnumProtocolsW");

  CHECK(pStrToAddrA && pStrToAddrW && pAddrToStrA && pAddrToStrW, "ws2 address string fns resolved");
  CHECK(pWSASendTo && pWSARecvFrom && pWSAAccept && pWSARecvDisc, "ws2 socket IO fns resolved");
  CHECK(pDupW && pHostW && pGetAddrExA && pFreeAddrEx && pFreeAddrExA && pEnumA && pEnumW, "ws2 misc fns resolved");

  // IPv4 + port parse & format roundtrip
  u8 sa4[16];
  i32 sa4_len = 16;
  CHECK(pStrToAddrA("127.0.0.1:8080", 2, nullptr, sa4, &sa4_len) == 0, "WSAStringToAddressA IPv4:port");
  CHECK(sa4_len == 16 && *(u16*)sa4 == 2 && ntohs(*(u16*)(sa4 + 2)) == 8080, "IPv4 sockaddr fields");
  char outA[64];
  u32 outA_len = sizeof(outA);
  CHECK(pAddrToStrA(sa4, 16, nullptr, outA, &outA_len) == 0, "WSAAddressToStringA IPv4:port");
  CHECK(strcmp(outA, "127.0.0.1:8080") == 0, "WSAAddressToStringA exact text");

  // IPv6 + port roundtrip (W variants)
  u16 w6[64];
  ascii_to_w("[::1]:9000", w6, 64);
  u8 sa6[28];
  i32 sa6_len = 28;
  CHECK(pStrToAddrW(w6, 23, nullptr, sa6, &sa6_len) == 0, "WSAStringToAddressW IPv6:port");
  CHECK(sa6_len == 28 && *(u16*)sa6 == 23 && ntohs(*(u16*)(sa6 + 2)) == 9000, "IPv6 sockaddr fields");
  u16 outW[64];
  u32 outW_len = 64;
  CHECK(pAddrToStrW(sa6, 28, nullptr, outW, &outW_len) == 0, "WSAAddressToStringW IPv6:port");
  CHECK(w_eq_ascii(outW, "[::1]:9000"), "WSAAddressToStringW exact text");

  // Buffer-too-small WSAEFAULT
  u32 tiny = 2;
  CHECK(pAddrToStrA(sa4, 16, nullptr, outA, &tiny) == -1 && pGetLastErr() == 10014 && tiny > 10,
        "WSAAddressToStringA small buffer WSAEFAULT");

  // Real loopback UDP WSASendTo -> WSARecvFrom
  u64 srv = pSocket(2, 2, 17);
  u64 cli = pSocket(2, 2, 17);
  CHECK(srv != ~(u64)0 && cli != ~(u64)0, "UDP sockets created");
  u8 bind_sa[16];
  i32 bind_len = 16;
  pStrToAddrA("127.0.0.1:0", 2, nullptr, bind_sa, &bind_len);
  CHECK(pBind(srv, bind_sa, 16) == 0, "UDP bind loopback");
  u8 actual_sa[16];
  i32 actual_len = 16;
  CHECK(pGetsockname(srv, actual_sa, &actual_len) == 0, "UDP getsockname");
  char p1[] = "Hello ";
  char p2[] = "MSIX!";
  wsabuf sbufs[2] = {{6, 0, p1}, {5, 0, p2}};
  u32 sent = 0;
  CHECK(pWSASendTo(cli, sbufs, 2, &sent, 0, actual_sa, 16, nullptr, nullptr) == 0 && sent == 11,
        "WSASendTo scatter-gather");
  char rbuf[32] = {};
  wsabuf rwsab = {sizeof(rbuf), 0, rbuf};
  u32 recvd = 0, rflags = 0;
  u8 from_sa[16];
  i32 from_len = 16;
  CHECK(pWSARecvFrom(srv, &rwsab, 1, &recvd, &rflags, from_sa, &from_len, nullptr, nullptr) == 0 &&
            recvd == 11 && memcmp(rbuf, "Hello MSIX!", 11) == 0,
        "WSARecvFrom received exact payload");
  pClose(srv);
  pClose(cli);

  // Real loopback TCP WSAAccept + WSARecvDisconnect
  u64 lsn = pSocket(2, 1, 6);
  u64 tc = pSocket(2, 1, 6);
  CHECK(pBind(lsn, bind_sa, 16) == 0 && pListen(lsn, 4) == 0, "TCP bind+listen");
  actual_len = 16;
  pGetsockname(lsn, actual_sa, &actual_len);
  CHECK(pConnect(tc, actual_sa, 16) == 0, "TCP connect");
  u8 peer[16];
  i32 peer_len = 16;
  u64 acc = pWSAAccept(lsn, peer, &peer_len, nullptr, 0);
  CHECK(acc != ~(u64)0, "WSAAccept succeeded");
  CHECK(pWSARecvDisc(acc, nullptr) == 0, "WSARecvDisconnect succeeded");
  CHECK(pDupW(acc, 0, nullptr) != 0, "WSADuplicateSocketW honest failure");
  pClose(acc);
  pClose(tc);
  pClose(lsn);

  // GetHostNameW
  u16 hbuf[128];
  CHECK(pHostW(hbuf, 128) == 0 && hbuf[0] != 0, "GetHostNameW non-empty");

  // GetAddrInfoExA + FreeAddrInfoEx
  void* res_ai = nullptr;
  CHECK(pGetAddrExA("127.0.0.1", "80", 0, nullptr, nullptr, &res_ai, nullptr, nullptr, nullptr, nullptr) == 0 &&
            res_ai != nullptr,
        "GetAddrInfoExA resolved 127.0.0.1");
  pFreeAddrEx(res_ai);

  // WSAEnumProtocolsA / W
  u32 buflen = 0;
  CHECK(pEnumA(nullptr, nullptr, &buflen) == -1 && buflen == 4u * 372u, "WSAEnumProtocolsA size query");
  u8 pbufA[4 * 372];
  CHECK(pEnumA(nullptr, pbufA, &buflen) == 4, "WSAEnumProtocolsA returns 4 entries");
  i32 tcp_only[2] = {6, 0};
  u32 buflenW = 4u * 628u;
  u8 pbufW[4 * 628];
  CHECK(pEnumW(tcp_only, pbufW, &buflenW) == 2, "WSAEnumProtocolsW TCP filter returns 2 entries");
}

static void test_iphlpapi_and_dnsapi() {
  printf("[iphlpapi.dll & dnsapi.dll]\n");
  using NotifyFn = u32(TRT_GUEST_ABI*)(u32, void*, void*, int, void**);
  using CancelFn = u32(TRT_GUEST_ABI*)(void*);
  using GetNumIfFn = u32(TRT_GUEST_ABI*)(u32*);
  using FriendlyFn = u32(TRT_GUEST_ABI*)(u32);
  using IdxToNameFn = char*(TRT_GUEST_ABI*)(u32, char*);
  using LenToMaskFn = u32(TRT_GUEST_ABI*)(u32, u32*);
  using MaskToLenFn = u32(TRT_GUEST_ABI*)(u32, u8*);
  using BestRouteFn = u32(TRT_GUEST_ABI*)(u32, u32, void*);
  using GetTbl2Fn = u32(TRT_GUEST_ABI*)(u32, void**);
  using FreeMibFn = void(TRT_GUEST_ABI*)(void*);
  using GetTblFn = u32(TRT_GUEST_ABI*)(void*, u32*, int);
  using StatsFn = u32(TRT_GUEST_ABI*)(void*);
  using StatsExFn = u32(TRT_GUEST_ABI*)(void*, u32);
  using GetIfInfoFn = u32(TRT_GUEST_ABI*)(void*, u32*);
  using GetPerAdpFn = u32(TRT_GUEST_ABI*)(u32, void*, u32*);
  using SendArpFn = u32(TRT_GUEST_ABI*)(u32, u32, void*, u32*);
  using LuidToGuidFn = u32(TRT_GUEST_ABI*)(const u64*, u8*);
  using GuidToLuidFn = u32(TRT_GUEST_ABI*)(const u8*, u64*);
  using LuidToAliasFn = u32(TRT_GUEST_ABI*)(const u64*, u16*, u32);
  using AliasToLuidFn = u32(TRT_GUEST_ABI*)(const u16*, u64*);
  using IdxToLuidFn = u32(TRT_GUEST_ABI*)(u32, u64*);

  auto pNotIf = sym_mod<NotifyFn>("iphlpapi.dll", "NotifyIpInterfaceChange");
  auto pNotUni = sym_mod<NotifyFn>("iphlpapi.dll", "NotifyUnicastIpAddressChange");
  auto pNotRt = sym_mod<NotifyFn>("iphlpapi.dll", "NotifyRouteChange2");
  auto pCancel = sym_mod<CancelFn>("iphlpapi.dll", "CancelMibChangeNotify2");
  auto pNumIf = sym_mod<GetNumIfFn>("iphlpapi.dll", "GetNumberOfInterfaces");
  auto pFriendly = sym_mod<FriendlyFn>("iphlpapi.dll", "GetFriendlyIfIndex");
  auto pIdxName = sym_mod<IdxToNameFn>("iphlpapi.dll", "if_indextoname");
  auto pLenMask = sym_mod<LenToMaskFn>("iphlpapi.dll", "ConvertLengthToIpv4Mask");
  auto pMaskLen = sym_mod<MaskToLenFn>("iphlpapi.dll", "ConvertIpv4MaskToLength");
  auto pBestRt = sym_mod<BestRouteFn>("iphlpapi.dll", "GetBestRoute");
  auto pUniTbl = sym_mod<GetTbl2Fn>("iphlpapi.dll", "GetUnicastIpAddressTable");
  auto pFwdTbl2 = sym_mod<GetTbl2Fn>("iphlpapi.dll", "GetIpForwardTable2");
  auto pFreeMib = sym_mod<FreeMibFn>("iphlpapi.dll", "FreeMibTable");
  auto pTcpTbl = sym_mod<GetTblFn>("iphlpapi.dll", "GetTcpTable");
  auto pUdpTbl = sym_mod<GetTblFn>("iphlpapi.dll", "GetUdpTable");
  auto pIpSt = sym_mod<StatsFn>("iphlpapi.dll", "GetIpStatistics");
  auto pIpStEx = sym_mod<StatsExFn>("iphlpapi.dll", "GetIpStatisticsEx");
  auto pTcpSt = sym_mod<StatsFn>("iphlpapi.dll", "GetTcpStatistics");
  auto pTcpStEx = sym_mod<StatsExFn>("iphlpapi.dll", "GetTcpStatisticsEx");
  auto pUdpSt = sym_mod<StatsFn>("iphlpapi.dll", "GetUdpStatistics");
  auto pUdpStEx = sym_mod<StatsExFn>("iphlpapi.dll", "GetUdpStatisticsEx");
  auto pIcmpSt = sym_mod<StatsFn>("iphlpapi.dll", "GetIcmpStatistics");
  auto pIcmpStEx = sym_mod<StatsExFn>("iphlpapi.dll", "GetIcmpStatisticsEx");
  auto pIfInfo = sym_mod<GetIfInfoFn>("iphlpapi.dll", "GetInterfaceInfo");
  auto pPerAdp = sym_mod<GetPerAdpFn>("iphlpapi.dll", "GetPerAdapterInfo");
  auto pSendArp = sym_mod<SendArpFn>("iphlpapi.dll", "SendARP");
  auto pIdxLuid = sym_mod<IdxToLuidFn>("iphlpapi.dll", "ConvertInterfaceIndexToLuid");
  auto pLuidGuid = sym_mod<LuidToGuidFn>("iphlpapi.dll", "ConvertInterfaceLuidToGuid");
  auto pGuidLuid = sym_mod<GuidToLuidFn>("iphlpapi.dll", "ConvertInterfaceGuidToLuid");
  auto pLuidAlias = sym_mod<LuidToAliasFn>("iphlpapi.dll", "ConvertInterfaceLuidToAlias");
  auto pAliasLuid = sym_mod<AliasToLuidFn>("iphlpapi.dll", "ConvertInterfaceAliasToLuid");

  void* h1 = nullptr; void* h2 = nullptr; void* h3 = nullptr;
  CHECK(pNotIf(0, (void*)0x1, nullptr, 0, &h1) == 0 && h1 != nullptr, "NotifyIpInterfaceChange");
  CHECK(pNotUni(2, (void*)0x1, nullptr, 0, &h2) == 0 && h2 != nullptr, "NotifyUnicastIpAddressChange");
  CHECK(pNotRt(23, (void*)0x1, nullptr, 0, &h3) == 0 && h3 != nullptr, "NotifyRouteChange2");
  CHECK(pCancel(h1) == 0 && pCancel(h1) == 87, "CancelMibChangeNotify2 + double-cancel error");
  CHECK(pCancel(h2) == 0 && pCancel(h3) == 0, "Cancel remaining notifications");

  u32 nif = 0;
  CHECK(pNumIf(&nif) == 0 && nif == 1, "GetNumberOfInterfaces == 1");
  CHECK(pFriendly(7) == 7, "GetFriendlyIfIndex identity");
  char ifname[16];
  CHECK(pIdxName(1, ifname) == ifname && strcmp(ifname, "lo") == 0, "if_indextoname(1) == lo");
  CHECK(pIdxName(99, ifname) == nullptr, "if_indextoname(99) == NULL");

  u32 mask = 0; u8 plen = 0;
  CHECK(pLenMask(24, &mask) == 0 && mask == htonl(0xFFFFFF00u), "ConvertLengthToIpv4Mask(24)");
  CHECK(pMaskLen(mask, &plen) == 0 && plen == 24, "ConvertIpv4MaskToLength(/24)");
  CHECK(pLenMask(33, &mask) == 87, "ConvertLengthToIpv4Mask(33) invalid");
  CHECK(pMaskLen(htonl(0xFF00FF00u), &plen) == 87, "ConvertIpv4MaskToLength non-contiguous invalid");

  u8 route[56];
  CHECK(pBestRt(0x0100007Fu, 0, route) == 0 && *(u32*)(route + 16) == 1u, "GetBestRoute loopback");

  void* uni = nullptr;
  CHECK(pUniTbl(0, &uni) == 0 && uni && *(u32*)uni == 2u, "GetUnicastIpAddressTable(AF_UNSPEC) == 2");
  pFreeMib(uni);
  void* fwd2 = nullptr;
  CHECK(pFwdTbl2(2, &fwd2) == 0 && fwd2 && *(u32*)fwd2 == 1u, "GetIpForwardTable2(AF_INET) == 1");
  pFreeMib(fwd2);

  u32 tsz = 0; u32 tbuf = 99;
  CHECK(pTcpTbl(nullptr, &tsz, 0) == 122 && tsz == 4, "GetTcpTable size query");
  CHECK(pTcpTbl(&tbuf, &tsz, 0) == 0 && tbuf == 0, "GetTcpTable empty");
  tsz = 4; tbuf = 99;
  CHECK(pUdpTbl(&tbuf, &tsz, 0) == 0 && tbuf == 0, "GetUdpTable empty");

  u8 st[2064];
  CHECK(pIpSt(st) == 0 && pIpStEx(st, 23) == 0, "GetIpStatistics / Ex");
  CHECK(pTcpSt(st) == 0 && pTcpStEx(st, 23) == 0, "GetTcpStatistics / Ex");
  CHECK(pUdpSt(st) == 0 && pUdpStEx(st, 23) == 0, "GetUdpStatistics / Ex");
  CHECK(pIcmpSt(st) == 0 && pIcmpStEx(st, 23) == 0, "GetIcmpStatistics / Ex");

  u32 isz = 0; u8 ibuf[512];
  CHECK(pIfInfo(nullptr, &isz) == 122 && isz == 264, "GetInterfaceInfo size query");
  CHECK(pIfInfo(ibuf, &isz) == 0 && *(u32*)ibuf == 1u, "GetInterfaceInfo 1 adapter");
  u32 psz = 0; u8 pbuf[128];
  CHECK(pPerAdp(1, nullptr, &psz) == 111 && psz == 64, "GetPerAdapterInfo size query");
  CHECK(pPerAdp(1, pbuf, &psz) == 0, "GetPerAdapterInfo ok");

  u8 mac[8]; u32 mlen = 6;
  CHECK(pSendArp(0x0100007Fu, 0, mac, &mlen) == 0, "SendARP loopback");
  CHECK(pSendArp(0x08080808u, 0, mac, &mlen) == 67, "SendARP remote honest failure");

  u64 luid = 0, luid2 = 0; u8 guid[16]; u16 alias[64];
  CHECK(pIdxLuid(1, &luid) == 0, "ConvertInterfaceIndexToLuid(1)");
  CHECK(pLuidGuid(&luid, guid) == 0 && pGuidLuid(guid, &luid2) == 0 && luid2 == luid, "LUID<->GUID roundtrip");
  CHECK(pLuidAlias(&luid, alias, 64) == 0 && pAliasLuid(alias, &luid2) == 0 && luid2 == luid, "LUID<->Alias roundtrip");

  // dnsapi.dll
  using DnsCmpAFn = int(TRT_GUEST_ABI*)(const char*, const char*);
  using DnsCmpWFn = int(TRT_GUEST_ABI*)(const u16*, const u16*);
  using DnsFlushFn = int(TRT_GUEST_ABI*)(void);
  using DnsFlushAFn = int(TRT_GUEST_ABI*)(const char*);
  using DnsFlushWFn = int(TRT_GUEST_ABI*)(const u16*);
  using DnsAcqFn = u32(TRT_GUEST_ABI*)(u32, void*, void**);
  using DnsRelFn = void(TRT_GUEST_ABI*)(void*);
  using DnsRecCmpFn = int(TRT_GUEST_ABI*)(const void*, const void*);
  using DnsRecCopyFn = void*(TRT_GUEST_ABI*)(const void*, u32, u32);
  using DnsFreeListFn = void(TRT_GUEST_ABI*)(void*, u32);

  auto pDnsCmpA = sym_mod<DnsCmpAFn>("dnsapi.dll", "DnsNameCompare_A");
  auto pDnsCmpW = sym_mod<DnsCmpWFn>("dnsapi.dll", "DnsNameCompare_W");
  auto pDnsFlush = sym_mod<DnsFlushFn>("dnsapi.dll", "DnsFlushResolverCache");
  auto pDnsFlushA = sym_mod<DnsFlushAFn>("dnsapi.dll", "DnsFlushResolverCacheEntry_A");
  auto pDnsFlushW = sym_mod<DnsFlushWFn>("dnsapi.dll", "DnsFlushResolverCacheEntry_W");
  auto pDnsFlushU = sym_mod<DnsFlushAFn>("dnsapi.dll", "DnsFlushResolverCacheEntry_UTF8");
  auto pDnsAcqA = sym_mod<DnsAcqFn>("dnsapi.dll", "DnsAcquireContextHandle_A");
  auto pDnsAcqW = sym_mod<DnsAcqFn>("dnsapi.dll", "DnsAcquireContextHandle_W");
  auto pDnsRel = sym_mod<DnsRelFn>("dnsapi.dll", "DnsReleaseContextHandle");
  auto pDnsRecCmp = sym_mod<DnsRecCmpFn>("dnsapi.dll", "DnsRecordCompare");
  auto pDnsRecCopy = sym_mod<DnsRecCopyFn>("dnsapi.dll", "DnsRecordCopyEx");
  auto pDnsSetCopy = sym_mod<DnsRecCopyFn>("dnsapi.dll", "DnsRecordSetCopyEx");
  auto pDnsFreeList = sym_mod<DnsFreeListFn>("dnsapi.dll", "DnsRecordListFree");

  CHECK(pDnsCmpA("Example.COM.", "example.com") == 1, "DnsNameCompare_A case + trailing dot");
  CHECK(pDnsCmpA("a.com", "b.com") == 0, "DnsNameCompare_A mismatch");
  u16 dw1[32], dw2[32];
  ascii_to_w("LOCALHOST.", dw1, 32);
  ascii_to_w("localhost", dw2, 32);
  CHECK(pDnsCmpW(dw1, dw2) == 1, "DnsNameCompare_W case + trailing dot");
  CHECK(pDnsFlush() == 1 && pDnsFlushA("x") == 1 && pDnsFlushW(dw1) == 1 && pDnsFlushU("x") == 1, "DnsFlush*");

  void* dctx1 = nullptr; void* dctx2 = nullptr;
  CHECK(pDnsAcqA(0, nullptr, &dctx1) == 0 && dctx1 != nullptr, "DnsAcquireContextHandle_A");
  CHECK(pDnsAcqW(0, nullptr, &dctx2) == 0 && dctx2 != nullptr, "DnsAcquireContextHandle_W");
  pDnsRel(dctx1);
  pDnsRel(dctx2);

  struct dns_rec_t {
    dns_rec_t* next; u16* name; u16 type; u16 data_len; u32 flags; u32 ttl; u32 reserved;
    union { u32 ipv4; u8 ipv6[16]; u16* cname; } data;
  };
  dns_rec_t r1 = {};
  r1.name = dw2; r1.type = 1; r1.data_len = 4; r1.data.ipv4 = 0x0100007Fu;
  void* rcopy = pDnsRecCopy(&r1, 0, 0);
  CHECK(rcopy != nullptr && pDnsRecCmp(&r1, rcopy) == 1, "DnsRecordCopyEx + DnsRecordCompare");
  void* scopy = pDnsSetCopy(rcopy, 0, 0);
  CHECK(scopy != nullptr && pDnsRecCmp(&r1, scopy) == 1, "DnsRecordSetCopyEx + DnsRecordCompare");
  pDnsFreeList(rcopy, 1);
  pDnsFreeList(scopy, 1);
}

static void test_winhttp() {
  printf("[winhttp.dll]\n");
  using OpenFn = void*(TRT_GUEST_ABI*)(const u16*, u32, const u16*, const u16*, u32);
  using CloseFn = int(TRT_GUEST_ABI*)(void*);
  using DefProxyFn = int(TRT_GUEST_ABI*)(void*);
  using CreateResFn = u32(TRT_GUEST_ABI*)(void*, void**);
  using GetProxyExFn = u32(TRT_GUEST_ABI*)(void*, const u16*, void*, uintptr_t);
  using GetProxyResFn = u32(TRT_GUEST_ABI*)(void*, void*);
  using FreeProxyResFn = void(TRT_GUEST_ABI*)(void*);
  using ResetAutoFn = u32(TRT_GUEST_ABI*)(void*, u32);

  auto pOpen = sym_mod<OpenFn>("winhttp.dll", "WinHttpOpen");
  auto pClose = sym_mod<CloseFn>("winhttp.dll", "WinHttpCloseHandle");
  auto pGetDef = sym_mod<DefProxyFn>("winhttp.dll", "WinHttpGetDefaultProxyConfiguration");
  auto pSetDef = sym_mod<DefProxyFn>("winhttp.dll", "WinHttpSetDefaultProxyConfiguration");
  auto pCreateRes = sym_mod<CreateResFn>("winhttp.dll", "WinHttpCreateProxyResolver");
  auto pGetProxyEx = sym_mod<GetProxyExFn>("winhttp.dll", "WinHttpGetProxyForUrlEx");
  auto pGetProxyRes = sym_mod<GetProxyResFn>("winhttp.dll", "WinHttpGetProxyResult");
  auto pFreeProxyRes = sym_mod<FreeProxyResFn>("winhttp.dll", "WinHttpFreeProxyResult");
  auto pResetAuto = sym_mod<ResetAutoFn>("winhttp.dll", "WinHttpResetAutoProxy");

  struct { u32 access; u16* proxy; u16* bypass; } pinfo = {99, nullptr, nullptr};
  CHECK(pGetDef(&pinfo) == 1 && pinfo.access == 1u, "WinHttpGetDefaultProxyConfiguration direct");
  CHECK(pSetDef(&pinfo) == 1, "WinHttpSetDefaultProxyConfiguration");

  u16 agent[32], url[64];
  ascii_to_w("TiramisuTest/1.0", agent, 32);
  ascii_to_w("https://example.com/", url, 64);
  void* sess = pOpen(agent, 1, nullptr, nullptr, 0);
  CHECK(sess != nullptr, "WinHttpOpen");
  CHECK(pResetAuto(sess, 0) == 0, "WinHttpResetAutoProxy");
  void* resv = nullptr;
  CHECK(pCreateRes(sess, &resv) == 0 && resv != nullptr, "WinHttpCreateProxyResolver");
  CHECK(pGetProxyEx(resv, url, nullptr, 0) == 0, "WinHttpGetProxyForUrlEx");
  struct { u32 cEntries; u32 _pad; void* pEntries; } pres = {};
  CHECK(pGetProxyRes(resv, &pres) == 0 && pres.cEntries == 1 && pres.pEntries != nullptr, "WinHttpGetProxyResult");
  pFreeProxyRes(&pres);
  CHECK(pres.cEntries == 0 && pres.pEntries == nullptr, "WinHttpFreeProxyResult");
  CHECK(pClose(resv) == 1 && pClose(sess) == 1, "WinHttpCloseHandle resolver + session");
}

static void test_wininet() {
  printf("[wininet.dll]\n");
  using CreateUrlWFn = int(TRT_GUEST_ABI*)(void*, u32, u16*, u32*);
  using CombineUrlWFn = int(TRT_GUEST_ABI*)(const u16*, const u16*, u16*, u32*, u32);
  using TimeFromWFn = int(TRT_GUEST_ABI*)(const void*, u32, u16*, u32);
  using TimeToWFn = int(TRT_GUEST_ABI*)(const u16*, void*, u32);
  using ConfirmFn = u32(TRT_GUEST_ABI*)(void*, const char*, const char*, int);
  using ConfirmWFn = u32(TRT_GUEST_ABI*)(void*, const u16*, const u16*, int);
  using ErrDlgFn = u32(TRT_GUEST_ABI*)(void*, void*, u32, u32, void**);
  using DialFn = int(TRT_GUEST_ABI*)(u32, void*);
  using HangupFn = int(TRT_GUEST_ABI*)(u32);
  using DelCacheAFn = int(TRT_GUEST_ABI*)(const char*);
  using DelCacheWFn = int(TRT_GUEST_ABI*)(const u16*);
  using GetCacheAFn = int(TRT_GUEST_ABI*)(const char*, void*, u32*);
  using GetCacheWFn = int(TRT_GUEST_ABI*)(const u16*, void*, u32*);
  using FindCloseFn = int(TRT_GUEST_ABI*)(void*);
  using OpenWFn = void*(TRT_GUEST_ABI*)(const u16*, u32, const u16*, const u16*, u32);
  using ConnWFn = void*(TRT_GUEST_ABI*)(void*, const u16*, u16, const u16*, const u16*, u32, u32, uintptr_t);
  using OpenReqWFn = void*(TRT_GUEST_ABI*)(void*, const u16*, const u16*, const u16*, const u16*, const u16**, u32, uintptr_t);
  using SendReqExWFn = int(TRT_GUEST_ABI*)(void*, void*, void*, u32, uintptr_t);
  using SetFpFn = u32(TRT_GUEST_ABI*)(void*, i32, void*, u32, uintptr_t);
  using LockFn = int(TRT_GUEST_ABI*)(void*, void**);
  using UnlockFn = int(TRT_GUEST_ABI*)(void*);
  using CloseFn = int(TRT_GUEST_ABI*)(void*);

  auto pCreateUrlW = sym_mod<CreateUrlWFn>("wininet.dll", "InternetCreateUrlW");
  auto pCombineUrlW = sym_mod<CombineUrlWFn>("wininet.dll", "InternetCombineUrlW");
  auto pTimeFromW = sym_mod<TimeFromWFn>("wininet.dll", "InternetTimeFromSystemTimeW");
  auto pTimeToW = sym_mod<TimeToWFn>("wininet.dll", "InternetTimeToSystemTimeW");
  auto pConfirm = sym_mod<ConfirmFn>("wininet.dll", "InternetConfirmZoneCrossingA");
  auto pConfirmW = sym_mod<ConfirmWFn>("wininet.dll", "InternetConfirmZoneCrossingW");
  auto pErrDlg = sym_mod<ErrDlgFn>("wininet.dll", "InternetErrorDlg");
  auto pDial = sym_mod<DialFn>("wininet.dll", "InternetAutodial");
  auto pHangup = sym_mod<HangupFn>("wininet.dll", "InternetAutodialHangup");
  auto pDelA = sym_mod<DelCacheAFn>("wininet.dll", "DeleteUrlCacheEntryA");
  auto pDelW = sym_mod<DelCacheWFn>("wininet.dll", "DeleteUrlCacheEntryW");
  auto pGetCA = sym_mod<GetCacheAFn>("wininet.dll", "GetUrlCacheEntryInfoA");
  auto pGetCW = sym_mod<GetCacheWFn>("wininet.dll", "GetUrlCacheEntryInfoW");
  auto pFindClose = sym_mod<FindCloseFn>("wininet.dll", "FindCloseUrlCache");
  auto pOpenW = sym_mod<OpenWFn>("wininet.dll", "InternetOpenW");
  auto pConnW = sym_mod<ConnWFn>("wininet.dll", "InternetConnectW");
  auto pOpenReqW = sym_mod<OpenReqWFn>("wininet.dll", "HttpOpenRequestW");
  auto pSendExW = sym_mod<SendReqExWFn>("wininet.dll", "HttpSendRequestExW");
  auto pSetFp = sym_mod<SetFpFn>("wininet.dll", "InternetSetFilePointer");
  auto pLock = sym_mod<LockFn>("wininet.dll", "InternetLockRequestFile");
  auto pUnlock = sym_mod<UnlockFn>("wininet.dll", "InternetUnlockRequestFile");
  auto pClose = sym_mod<CloseFn>("wininet.dll", "InternetCloseHandle");

  struct url_comp_w {
    u32 dwStructSize; u32 _p0;
    u16* lpszScheme; u32 dwSchemeLength; u32 nScheme;
    u16* lpszHostName; u32 dwHostNameLength;
    u16 nPort; u16 _p1;
    u16* lpszUserName; u32 dwUserNameLength; u32 _p2;
    u16* lpszPassword; u32 dwPasswordLength; u32 _p3;
    u16* lpszUrlPath; u32 dwUrlPathLength; u32 _p4;
    u16* lpszExtraInfo; u32 dwExtraInfoLength;
  };
  u16 sch[16], host[32], path[32], out[128];
  ascii_to_w("https", sch, 16);
  ascii_to_w("example.com", host, 32);
  ascii_to_w("/v1/ping", path, 32);
  url_comp_w uc = {};
  uc.dwStructSize = sizeof(uc);
  uc.lpszScheme = sch;
  uc.lpszHostName = host;
  uc.nPort = 443;
  uc.lpszUrlPath = path;
  u32 olen = 128;
  CHECK(pCreateUrlW(&uc, 0, out, &olen) == 1 && w_eq_ascii(out, "https://example.com/v1/ping"),
        "InternetCreateUrlW");

  u16 base[64], rel[32], comb[128];
  ascii_to_w("https://example.com/a/b", base, 64);
  ascii_to_w("c.json", rel, 32);
  u32 clen = 128;
  CHECK(pCombineUrlW(base, rel, comb, &clen, 0) == 1 && w_eq_ascii(comb, "https://example.com/a/c.json"),
        "InternetCombineUrlW");

  struct sys_time { u16 y, m, dow, d, H, M, S, ms; };
  sys_time st1 = {2026, 12, 0, 20, 4, 15, 30, 0};
  sys_time st2 = {};
  u16 tbuf[64];
  CHECK(pTimeFromW(&st1, 0, tbuf, sizeof(tbuf)) == 1, "InternetTimeFromSystemTimeW");
  CHECK(pTimeToW(tbuf, &st2, 0) == 1 && st2.y == 2026 && st2.m == 12 && st2.d == 20 && st2.H == 4 && st2.M == 15 && st2.S == 30,
        "InternetTimeToSystemTimeW roundtrip");

  CHECK(pConfirm(nullptr, "a", "b", 0) == 0 && pConfirmW(nullptr, base, rel, 0) == 0, "InternetConfirmZoneCrossing A/W");
  CHECK(pErrDlg(nullptr, nullptr, 0, 0, nullptr) == 0, "InternetErrorDlg");
  CHECK(pDial(0, nullptr) == 1 && pHangup(0) == 1, "InternetAutodial / Hangup");
  CHECK(pDelA("http://x") == 0 && pDelW(base) == 0 && pGetCA("http://x", nullptr, nullptr) == 0 && pGetCW(base, nullptr, nullptr) == 0,
        "URL cache empty honest failures");
  CHECK(pFindClose(nullptr) == 1, "FindCloseUrlCache");

  u16 ag[16], verb[8];
  ascii_to_w("Test/1", ag, 16);
  ascii_to_w("POST", verb, 8);
  void* hInt = pOpenW(ag, 1, nullptr, nullptr, 0);
  void* hConn = pConnW(hInt, host, 443, nullptr, nullptr, 3, 0, 0);
  void* hReq = pOpenReqW(hConn, verb, path, nullptr, nullptr, nullptr, 0, 0);
  CHECK(hReq != nullptr, "WinINet request handle created");
  CHECK(pSendExW(hReq, nullptr, nullptr, 0, 0) == 1, "HttpSendRequestExW");
  CHECK(pSetFp(hReq, 0, nullptr, 0, 0) == 0, "InternetSetFilePointer");
  void* lh = nullptr;
  CHECK(pLock(hReq, &lh) == 1 && lh == hReq && pUnlock(lh) == 1, "InternetLock/UnlockRequestFile");
  pClose(hReq); pClose(hConn); pClose(hInt);
}

static void test_minecraft_server() {
  printf("[minecraft headless server: port 25565 + console stdio]\n");
  using StrToAddrAFn = i32(TRT_GUEST_ABI*)(const char*, i32, const void*, u8*, i32*);
  using GetLastErrFn = i32(TRT_GUEST_ABI*)(void);
  using SocketFn = u64(TRT_GUEST_ABI*)(i32, i32, i32);
  using BindFn = i32(TRT_GUEST_ABI*)(u64, const u8*, i32);
  using ListenFn = i32(TRT_GUEST_ABI*)(u64, i32);
  using GetsocknameFn = i32(TRT_GUEST_ABI*)(u64, u8*, i32*);
  using ConnectFn = i32(TRT_GUEST_ABI*)(u64, const u8*, i32);
  using AcceptFn = u64(TRT_GUEST_ABI*)(u64, u8*, i32*);
  using SendFn = i32(TRT_GUEST_ABI*)(u64, const char*, i32, i32);
  using RecvFn = i32(TRT_GUEST_ABI*)(u64, char*, i32, i32);
  using CloseFn = i32(TRT_GUEST_ABI*)(u64);
  using SetSockOptFn = i32(TRT_GUEST_ABI*)(u64, i32, i32, const char*, i32);
  using CreateEventFn = void*(TRT_GUEST_ABI*)(void);
  using EventSelectFn = i32(TRT_GUEST_ABI*)(u64, void*, i32);
  using EnumEventsFn = i32(TRT_GUEST_ABI*)(u64, void*, void*);
  using WaitEventsFn = u32(TRT_GUEST_ABI*)(u32, void* const*, i32, u32, i32);
  using CloseEventFn = i32(TRT_GUEST_ABI*)(void*);

  auto pStrToAddrA = sym_ws2<StrToAddrAFn>("WSAStringToAddressA");
  auto pGetLastErr = sym_ws2<GetLastErrFn>("WSAGetLastError");
  auto pSocket = sym_ws2<SocketFn>("socket");
  auto pBind = sym_ws2<BindFn>("bind");
  auto pListen = sym_ws2<ListenFn>("listen");
  auto pGetsockname = sym_ws2<GetsocknameFn>("getsockname");
  auto pConnect = sym_ws2<ConnectFn>("connect");
  auto pAccept = sym_ws2<AcceptFn>("accept");
  auto pSend = sym_ws2<SendFn>("send");
  auto pRecv = sym_ws2<RecvFn>("recv");
  auto pClose = sym_ws2<CloseFn>("closesocket");
  auto pSetSockOpt = sym_ws2<SetSockOptFn>("setsockopt");
  auto pCreateEvent = sym_ws2<CreateEventFn>("WSACreateEvent");
  auto pEventSelect = sym_ws2<EventSelectFn>("WSAEventSelect");
  auto pEnumEvents = sym_ws2<EnumEventsFn>("WSAEnumNetworkEvents");
  auto pWaitEvents = sym_ws2<WaitEventsFn>("WSAWaitForMultipleEvents");
  auto pCloseEvent = sym_ws2<CloseEventFn>("WSACloseEvent");

  CHECK(pStrToAddrA && pSocket && pBind && pListen && pGetsockname && pConnect &&
            pAccept && pSend && pRecv && pClose && pSetSockOpt && pCreateEvent &&
            pEventSelect && pEnumEvents && pWaitEvents && pCloseEvent,
        "server socket exports resolved");

  u8 any_sa[16];
  i32 any_len = 16;
  CHECK(pStrToAddrA("0.0.0.0:25565", 2, nullptr, any_sa, &any_len) == 0 &&
            any_len == 16 && ntohs(*(u16*)(any_sa + 2)) == 25565,
        "wildcard 25565 sockaddr parse");

  u64 srv = pSocket(2, 1, 6);
  CHECK(srv != ~(u64)0, "listener socket created");
  i32 reuse = 1;
  pSetSockOpt(srv, 0xffff, 0x0004, (const char*)&reuse, 4);
  CHECK(pBind(srv, any_sa, 16) == 0, "bind wildcard 0.0.0.0:25565");
  CHECK(pListen(srv, 16) == 0, "listen on 25565");
  u8 bound[16];
  i32 bound_len = 16;
  CHECK(pGetsockname(srv, bound, &bound_len) == 0 &&
            *(u16*)bound == 2 && ntohs(*(u16*)(bound + 2)) == 25565,
        "getsockname reports port 25565");

  u8 loop_sa[16];
  i32 loop_len = 16;
  pStrToAddrA("127.0.0.1:25565", 2, nullptr, loop_sa, &loop_len);
  u64 cli = pSocket(2, 1, 6);
  CHECK(cli != ~(u64)0 && pConnect(cli, loop_sa, 16) == 0,
        "LAN client connects to 127.0.0.1:25565");

  void* ev = pCreateEvent();
  CHECK(ev != nullptr, "WSA event created");
  CHECK(ev && pEventSelect(srv, ev, 1 << 3 /*FD_ACCEPT*/) == 0,
        "WSAEventSelect(FD_ACCEPT)");
  u32 wait_rc = pWaitEvents(1, &ev, 0, 2000, 0);
  CHECK(wait_rc == 0, "accept readiness signalled");
  struct { i32 events; i32 codes[10]; } ne = {};
  CHECK(pEnumEvents(srv, ev, &ne) == 0 && (ne.events & (1 << 3)) != 0,
        "WSAEnumNetworkEvents reports FD_ACCEPT");

  u8 peer[16];
  i32 peer_len = 16;
  u64 acc = pAccept(srv, peer, &peer_len);
  CHECK(acc != ~(u64)0, "accept on 25565 succeeded");
  CHECK(peer_len == 16 && *(u16*)peer == 2 && ntohs(*(u16*)(peer + 2)) != 0,
        "accepted peer address populated");

  const char hello[7] = {'M', 'C', '|', 'P', 'I', 'N', 'G'};
  const char response[2] = {'O', 'K'};
  char rbuf[16] = {};
  CHECK(acc != ~(u64)0 && pSend(cli, hello, 7, 0) == 7, "client sends handshake");
  CHECK(acc != ~(u64)0 && pRecv(acc, rbuf, sizeof(rbuf), 0) == 7 &&
            memcmp(rbuf, hello, 7) == 0,
        "server reads client handshake");
  memset(rbuf, 0, sizeof(rbuf));
  CHECK(acc != ~(u64)0 && pSend(acc, response, 2, 0) == 2, "server sends response");
  CHECK(pRecv(cli, rbuf, sizeof(rbuf), 0) == 2 &&
            memcmp(rbuf, response, 2) == 0,
        "client reads server response");

  CHECK(acc != ~(u64)0 && pAccept(srv, nullptr, nullptr) == ~(u64)0 &&
            pGetLastErr() == 10035,
        "nonblocking accept reports WSAEWOULDBLOCK");

  if (acc != ~(u64)0) pClose(acc);
  pClose(cli);
  pClose(srv);
  if (ev) pCloseEvent(ev);

  CHECK(trt_GetStdHandle(0xFFFFFFF6u) == (void*)(intptr_t)-10 &&
            trt_GetStdHandle(0xFFFFFFF5u) == (void*)(intptr_t)-11 &&
            trt_GetStdHandle(0xFFFFFFF4u) == (void*)(intptr_t)-12,
        "GetStdHandle returns std pseudo-handles");
  CHECK(trt_GetFileType((void*)(intptr_t)-10) == 2u &&
            trt_GetFileType((void*)(intptr_t)-11) == 2u &&
            trt_GetFileType((void*)(intptr_t)-12) == 2u,
        "GetFileType reports FILE_TYPE_CHAR for std streams");
  u32 written = 0;
  CHECK(trt_WriteFile((void*)(intptr_t)-11, "server started\n", 15, &written, nullptr) == 1 &&
            written == 15,
        "WriteFile(stdout) logs console output");
  CHECK(trt_WriteFile((void*)(intptr_t)-12, "warn\n", 5, &written, nullptr) == 1 &&
            written == 5,
        "WriteFile(stderr) logs console output");

  int saved_stdin = dup(0);
  int in_pipe[2] = {-1, -1};
  CHECK(saved_stdin >= 0 && pipe(in_pipe) == 0, "stdin pipe created");
  if (saved_stdin >= 0 && in_pipe[0] >= 0) {
    const char *stop = "stop\n";
    ssize_t pw = write(in_pipe[1], stop, 5);
    int dr = dup2(in_pipe[0], 0);
    char ibuf[16] = {};
    u32 got = 0;
    CHECK(pw == 5 && dr >= 0, "stdin pipe wired to fd 0");
    CHECK(trt_ReadFile((void*)(intptr_t)-10, ibuf, sizeof(ibuf), &got, nullptr) == 1 &&
              got == 5 && memcmp(ibuf, stop, 5) == 0,
          "ReadFile(stdin) reads console command");
    close(in_pipe[1]);
    in_pipe[1] = -1;
    got = 99;
    CHECK(trt_ReadFile((void*)(intptr_t)-10, ibuf, sizeof(ibuf), &got, nullptr) == 1 &&
              got == 0,
          "ReadFile(stdin) returns EOF success");
  }

  trt_bridge_register_msvcrt();
  using IobFn = void*(TRT_GUEST_ABI*)(void);
  using FreadFn = u64(TRT_GUEST_ABI*)(void*, u64, u64, void*);
  using FwriteFn = u64(TRT_GUEST_ABI*)(const void*, u64, u64, void*);
  using FgetsFn = char*(TRT_GUEST_ABI*)(char*, i32, void*);
  using FeofFn = i32(TRT_GUEST_ABI*)(void*);
  using ReadFn = i32(TRT_GUEST_ABI*)(i32, void*, u32);
  using WriteFn = i32(TRT_GUEST_ABI*)(i32, const void*, u32);
  using GetOsfFn = i64(TRT_GUEST_ABI*)(i32);
  auto pIob = sym_mod<IobFn>("msvcrt.dll", "__iob_func");
  auto pFread = sym_mod<FreadFn>("msvcrt.dll", "fread");
  auto pFwrite = sym_mod<FwriteFn>("msvcrt.dll", "fwrite");
  auto pFgets = sym_mod<FgetsFn>("msvcrt.dll", "fgets");
  auto pFeof = sym_mod<FeofFn>("msvcrt.dll", "feof");
  auto pRead = sym_mod<ReadFn>("msvcrt.dll", "_read");
  auto pWrite = sym_mod<WriteFn>("msvcrt.dll", "_write");
  auto pGetOsf = sym_mod<GetOsfFn>("msvcrt.dll", "_get_osfhandle");
  CHECK(pIob && pFread && pFwrite && pFgets && pFeof && pRead && pWrite && pGetOsf,
        "msvcrt stdio exports resolved");
  if (pIob && pFread && pFwrite && pFgets && pFeof && pRead && pWrite && pGetOsf) {
    u8* iob = (u8*)pIob();
    void* f_in = iob;
    void* f_out = iob + 48;
    void* f_err = iob + 96;
    CHECK(pGetOsf(0) == -10 && pGetOsf(1) == -11 && pGetOsf(2) == -12,
          "CRT _get_osfhandle maps std fds to pseudo-handles");
    CHECK(pWrite(1, "log via fd\n", 11) == 11 && pWrite(2, "err via fd\n", 11) == 11,
          "CRT _write routes stdout/stderr to console log");
    const char *out = "msvcrt stdout\n";
    CHECK(pFwrite(out, 1, 14, f_out) == 14 &&
              pFwrite("msvcrt stderr\n", 1, 14, f_err) == 14,
          "CRT fwrite routes stdout/stderr to console log");

    int cpipe[2] = {-1, -1};
    CHECK(pipe(cpipe) == 0, "CRT stdin pipe created");
    if (cpipe[0] >= 0 && dup2(cpipe[0], 0) >= 0) {
      const char *line = "say hi\n";
      CHECK(write(cpipe[1], line, 7) == 7, "CRT stdin data written");
      char cbuf[16] = {};
      CHECK(pFread(cbuf, 1, 7, f_in) == 7 && memcmp(cbuf, line, 7) == 0,
            "CRT fread reads stdin");
      CHECK(write(cpipe[1], "list\n", 5) == 5, "CRT stdin line written");
      char lbuf[16] = {};
      char* lr = pFgets(lbuf, sizeof(lbuf), f_in);
      CHECK(lr == lbuf && strcmp(lbuf, "list\n") == 0,
            "CRT fgets reads console command line");
      close(cpipe[1]);
      cpipe[1] = -1;
      CHECK(pRead(0, cbuf, sizeof(cbuf)) == 0, "CRT _read stdin reports EOF");
      CHECK(pFeof(f_in) == 1, "CRT feof(stdin) after EOF");
      if (cpipe[1] >= 0) close(cpipe[1]);
    }
    if (cpipe[0] >= 0) close(cpipe[0]);
  }

  if (saved_stdin >= 0) {
    dup2(saved_stdin, 0);
    close(saved_stdin);
  }
  if (in_pipe[0] >= 0) close(in_pipe[0]);
  if (in_pipe[1] >= 0) close(in_pipe[1]);
}

static void test_wldap32() {
  printf("[wldap32.dll]\n");
  using InitFn = void*(TRT_GUEST_ABI*)(const void*, u32);
  using SslInitFn = void*(TRT_GUEST_ABI*)(const void*, u32, int);
  using Err2StrWFn = const u16*(TRT_GUEST_ABI*)(int);
  using GetLastErrFn = u32(TRT_GUEST_ABI*)(void);
  using MapErrFn = u32(TRT_GUEST_ABI*)(u32);
  using UnbindFn = u32(TRT_GUEST_ABI*)(void*);
  using CountFn = u32(TRT_GUEST_ABI*)(void*, void*);

  auto pInitW = sym_mod<InitFn>("wldap32.dll", "ldap_initW");
  auto pSslW = sym_mod<SslInitFn>("wldap32.dll", "ldap_sslinitW");
  auto pErrW = sym_mod<Err2StrWFn>("wldap32.dll", "ldap_err2stringW");
  auto pLast = sym_mod<GetLastErrFn>("wldap32.dll", "LdapGetLastError");
  auto pMap = sym_mod<MapErrFn>("wldap32.dll", "LdapMapErrorToWin32");
  auto pUnbind = sym_mod<UnbindFn>("wldap32.dll", "ldap_unbind");
  auto pCnt = sym_mod<CountFn>("wldap32.dll", "ldap_count_entries");

  CHECK(pInitW(nullptr, 389) == nullptr && pLast() == 0x51, "ldap_initW sets LDAP_SERVER_DOWN");
  CHECK(pSslW(nullptr, 636, 1) == nullptr && pLast() == 0x51, "ldap_sslinitW");
  CHECK(pErrW(0x51) != nullptr && w_eq_ascii(pErrW(0x51), "LDAP server down"), "ldap_err2stringW");
  CHECK(pMap(0x00) == 0 && pMap(0x51) == 1232 && pMap(0x59) == 87 && pMap(0x5A) == 8, "LdapMapErrorToWin32");
  CHECK(pCnt(nullptr, nullptr) == 0, "ldap_count_entries == 0");
  CHECK(pUnbind(nullptr) == 0 && pLast() == 0, "ldap_unbind clears last error");
}

int main() {
  trt_bridge_boot(nullptr);
  trt_bridge_register_kernel32();
  trt_bridge_register_ws2();
  trt_bridge_register_iphlpapi();
  trt_bridge_register_winhttp();
  trt_bridge_register_wininet();
  trt_bridge_register_wldap32();

  test_ws2();
  test_iphlpapi_and_dnsapi();
  test_winhttp();
  test_wininet();
  test_wldap32();
  test_minecraft_server();

  printf("test_wine_networking: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
