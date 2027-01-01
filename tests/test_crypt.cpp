// tiramisu/tests/test_crypt.cpp
// R12 crypt slice 1, proven offline against known-answer vectors:
// SHA-384/512 (+HMAC, legacy CALG), AES ECB/CBC FIPS/NIST vectors with
// padding honesty, RSA PKCS#1 v1.5 + PSS verify and PKCS#1/OAEP encrypt,
// ECDSA P-256/384/521 verify (bad signatures must fail), base64/hex,
// honest-empty memory cert store, DPAPI local-only round-trip, ncrypt
// honest named-fails. RSA/ECDSA vectors generated with OpenSSL over the
// message "tiramisu-r12-test-message" (public keys + signatures only).
#include "../src/trt/trt.h"

#include <stdio.h>
#include <string.h>

extern "C" {
int trt_bridge_register_bcrypt(void);
int trt_bridge_register_registry(void);
int trt_bridge_register_sys_extras(void);
}

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond, msg)                                        \
  do {                                                          \
    ++g_checks;                                                 \
    if (!(cond)) {                                              \
      ++g_failures;                                             \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);            \
    }                                                           \
  } while (0)

static void* resolve(const char* dll, const char* sym) {
  return trt_resolve_module(nullptr, dll, sym, 0);
}
template <typename T> static T fn(const char* dll, const char* sym) {
  return (T)resolve(dll, sym);
}
static bool hex_eq(const u8* data, u32 len, const char* hex) {
  if (strlen(hex) != len * 2) return false;
  for (u32 i = 0; i < len; ++i) {
    char buf[3];
    snprintf(buf, sizeof(buf), "%02x", data[i]);
    if (buf[0] != hex[2 * i] || buf[1] != hex[2 * i + 1]) return false;
  }
  return true;
}
struct Wide {
  u16 buf[64];
  Wide(const char* s) {
    size_t i = 0;
    for (; s[i] && i < 63; ++i) buf[i] = (u16)(u8)s[i];
    buf[i] = 0;
  }
  operator const u16*() const { return buf; }
};

typedef u32 (TRT_GUEST_ABI* pfn_OpenAlg)(void**, const u16*, const u16*, u32);
typedef u32 (TRT_GUEST_ABI* pfn_CloseAlg)(void*, u32);
typedef u32 (TRT_GUEST_ABI* pfn_CreateHash)(void*, void**, u8*, u32, u8*, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_HashData)(void*, const u8*, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_FinishHash)(void*, u8*, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_DestroyHash)(void*);
typedef u32 (TRT_GUEST_ABI* pfn_BCryptHash)(void*, u8*, u32, const u8*, u32, u8*, u32);
typedef u32 (TRT_GUEST_ABI* pfn_GenRandom)(void*, u8*, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_GetProp)(void*, const u16*, u8*, u32, u32*, u32);
typedef u32 (TRT_GUEST_ABI* pfn_SetProp)(void*, const u16*, const u8*, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_GenSymKey)(void*, void**, u8*, u32, const u8*, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_DestroyKey)(void*);
typedef u32 (TRT_GUEST_ABI* pfn_Crypt)(void*, const u8*, u32, void*, u8*, u32, u8*, u32, u32*, u32);
typedef u32 (TRT_GUEST_ABI* pfn_ImportKeyPair)(void*, void*, const u16*, void**, const u8*, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_VerifySig)(void*, void*, const u8*, u32, const u8*, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_SignHash)(void*, void*, const u8*, u32, u8*, u32, u32*, u32);
typedef u32 (TRT_GUEST_ABI* pfn_GenKeyPair)(void*, void**, u32, u32);
typedef u32 (TRT_GUEST_ABI* pfn_ExportKey)(void*, void*, const u16*, u8*, u32, u32*, u32);
typedef int (TRT_GUEST_ABI* pfn_CryptCreateHash)(void*, u32, void*, u32, void**);
typedef int (TRT_GUEST_ABI* pfn_CryptHashData)(void*, const u8*, u32, u32);
typedef int (TRT_GUEST_ABI* pfn_CryptGetHashParam)(void*, u32, u8*, u32*, u32);
typedef int (TRT_GUEST_ABI* pfn_CryptDestroyHash)(void*);
typedef int (TRT_GUEST_ABI* pfn_StrToBinA)(const char*, u32, u32, u8*, u32*, u32*, u32*);
typedef int (TRT_GUEST_ABI* pfn_BinToStrA)(const u8*, u32, u32, char*, u32*);
typedef void* (TRT_GUEST_ABI* pfn_CertOpenStore)(const void*, u32, void*, u32, const void*);
typedef int (TRT_GUEST_ABI* pfn_CertCloseStore)(void*, u32);
typedef void* (TRT_GUEST_ABI* pfn_CertFind)(void*, u32, u32, u32, const void*, void*);
typedef int (TRT_GUEST_ABI* pfn_Protect)(const void*, const u16*, const void*, void*, void*, u32, void*);
typedef int (TRT_GUEST_ABI* pfn_Unprotect)(const void*, u16**, const void*, void*, void*, u32, void*);
typedef void* (TRT_GUEST_ABI* pfn_CertCreateCtx)(u32, const u8*, u32);
typedef int (TRT_GUEST_ABI* pfn_CertGetChain)(void*, const void*, const void*, void*, const void*, u32, void*, void**);
typedef int (TRT_GUEST_ABI* pfn_CertVerifyPolicy)(const void*, const void*, const void*, void*);
typedef void* (TRT_GUEST_ABI* pfn_CertOpenSystemStoreW)(void*, const u16*);
typedef void* (TRT_GUEST_ABI* pfn_CertEnum)(void*, void*);
typedef int (TRT_GUEST_ABI* pfn_CertAddEnc)(void*, u32, const u8*, u32, u32, void**);
typedef void (TRT_GUEST_ABI* pfn_CertFreeCtx)(void*);
typedef int (TRT_GUEST_ABI* pfn_CertDelete)(const void*);
typedef void (TRT_GUEST_ABI* pfn_CertFreeChain)(void*);
typedef i32 (TRT_GUEST_ABI* pfn_NCryptOpen)(u64*, const u16*, u32);
typedef i32 (TRT_GUEST_ABI* pfn_NCryptOpenKey)(u64, void**, const u16*, u32, u32);
typedef i32 (TRT_GUEST_ABI* pfn_NCryptFreeObj)(u64);
typedef i32 (TRT_GUEST_ABI* pfn_NCryptNotify)(u64, void*, u32);

struct Blob { u32 cb; const u8* pb; };
static const u8 k_ec_cert_der[399] = {
  0x30, 0x82, 0x01, 0x8b, 0x30, 0x82, 0x01, 0x31, 0xa0, 0x03, 0x02, 0x01,
  0x02, 0x02, 0x14, 0x68, 0x22, 0x5f, 0x91, 0x0a, 0x7c, 0xcd, 0xa0, 0xb4,
  0x52, 0xf4, 0xf8, 0xf5, 0x6d, 0xee, 0x1e, 0x56, 0x48, 0x82, 0xc2, 0x30,
  0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02, 0x30,
  0x1b, 0x31, 0x19, 0x30, 0x17, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x10,
  0x54, 0x69, 0x72, 0x61, 0x6d, 0x69, 0x73, 0x75, 0x20, 0x45, 0x43, 0x20,
  0x54, 0x65, 0x73, 0x74, 0x30, 0x1e, 0x17, 0x0d, 0x32, 0x36, 0x31, 0x32,
  0x32, 0x32, 0x30, 0x39, 0x34, 0x32, 0x32, 0x37, 0x5a, 0x17, 0x0d, 0x33,
  0x36, 0x31, 0x32, 0x31, 0x39, 0x30, 0x39, 0x34, 0x32, 0x32, 0x37, 0x5a,
  0x30, 0x1b, 0x31, 0x19, 0x30, 0x17, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c,
  0x10, 0x54, 0x69, 0x72, 0x61, 0x6d, 0x69, 0x73, 0x75, 0x20, 0x45, 0x43,
  0x20, 0x54, 0x65, 0x73, 0x74, 0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a,
  0x86, 0x48, 0xce, 0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce,
  0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00, 0x04, 0x14, 0x53, 0x88, 0x96,
  0x76, 0xb5, 0xa9, 0x76, 0xe4, 0x1b, 0x2e, 0xa8, 0xb1, 0x2e, 0x5c, 0x8b,
  0xf6, 0x47, 0x4d, 0xb7, 0xb1, 0xd6, 0x5f, 0x69, 0xc3, 0xa6, 0x41, 0x13,
  0x86, 0xc6, 0x94, 0xa5, 0x76, 0x25, 0x3f, 0x44, 0x8c, 0x8f, 0x0d, 0x12,
  0x7c, 0xdb, 0xdf, 0xc0, 0x6e, 0x19, 0xe1, 0xcd, 0x4b, 0x9d, 0x03, 0x5e,
  0x09, 0xe7, 0xed, 0xdc, 0x44, 0xb0, 0x04, 0xa9, 0xdf, 0x1e, 0x91, 0x06,
  0xa3, 0x53, 0x30, 0x51, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d, 0x0e, 0x04,
  0x16, 0x04, 0x14, 0x7a, 0x76, 0xc8, 0x8a, 0x29, 0xef, 0x5c, 0x7b, 0x77,
  0x55, 0x73, 0xc8, 0x10, 0xce, 0x2c, 0xa4, 0xdb, 0x55, 0x40, 0x44, 0x30,
  0x1f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04, 0x18, 0x30, 0x16, 0x80, 0x14,
  0x7a, 0x76, 0xc8, 0x8a, 0x29, 0xef, 0x5c, 0x7b, 0x77, 0x55, 0x73, 0xc8,
  0x10, 0xce, 0x2c, 0xa4, 0xdb, 0x55, 0x40, 0x44, 0x30, 0x0f, 0x06, 0x03,
  0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04, 0x05, 0x30, 0x03, 0x01, 0x01,
  0xff, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03,
  0x02, 0x03, 0x48, 0x00, 0x30, 0x45, 0x02, 0x21, 0x00, 0x88, 0xb7, 0xa8,
  0xf8, 0x09, 0xd6, 0x3a, 0x13, 0x0e, 0x6e, 0x53, 0xde, 0x38, 0x4d, 0x05,
  0x72, 0xbb, 0xde, 0x2e, 0xe1, 0x24, 0x6f, 0x73, 0x6c, 0x26, 0x5b, 0x06,
  0xa7, 0x09, 0x39, 0x8a, 0x4c, 0x02, 0x20, 0x32, 0x75, 0x02, 0xfe, 0xee,
  0x73, 0x9b, 0x2e, 0x11, 0x8e, 0x89, 0xdc, 0x62, 0x37, 0x4d, 0x0a, 0x1b,
  0x32, 0xbe, 0x1f, 0xdb, 0xdc, 0xec, 0x43, 0xd7, 0xf1, 0x45, 0x6d, 0xcc,
  0x46, 0x33, 0x96,
};


static const u8 k_rsa_modulus[256] = {
  0xbc, 0x5f, 0xb8, 0xf2, 0xed, 0xf4, 0x0e, 0xb7, 0x97, 0x1e, 0xfb, 0xb7,
  0x6d, 0xb9, 0x81, 0x35, 0xe0, 0x95, 0x6f, 0xf8, 0x7f, 0x0e, 0xb7, 0x93,
  0x8a, 0xcb, 0xf3, 0xb8, 0x58, 0x53, 0x32, 0x5c, 0xff, 0x13, 0x59, 0x34,
  0x75, 0x2b, 0xb8, 0xcc, 0x5a, 0xec, 0xf7, 0x6c, 0x86, 0x97, 0x9a, 0xcd,
  0xd2, 0x98, 0xd2, 0x17, 0x7f, 0xa0, 0xc0, 0xa8, 0x2d, 0x37, 0x13, 0x12,
  0x56, 0x76, 0x69, 0x44, 0x04, 0x62, 0xa8, 0x57, 0xf3, 0xda, 0xa5, 0x89,
  0xf7, 0x76, 0x64, 0x15, 0x92, 0x7f, 0xf7, 0xfa, 0xed, 0x57, 0x16, 0x42,
  0x0e, 0xe3, 0x46, 0x80, 0xec, 0xc6, 0x5a, 0xaf, 0x8d, 0x66, 0xd1, 0x05,
  0xaa, 0x92, 0xf0, 0xd2, 0x4e, 0x3e, 0x4f, 0xf1, 0x03, 0xe0, 0xb9, 0x20,
  0xef, 0x95, 0x26, 0x4c, 0xa9, 0xd9, 0xbb, 0x8e, 0x21, 0x9d, 0xa5, 0xcb,
  0xff, 0xab, 0x9c, 0x30, 0x97, 0xeb, 0x5c, 0x7f, 0x11, 0xcf, 0x6b, 0xb7,
  0x97, 0xeb, 0xb7, 0xaa, 0xe1, 0xbb, 0x89, 0x01, 0x47, 0x8f, 0xf6, 0xe2,
  0xbe, 0xd0, 0x91, 0xca, 0x89, 0xf1, 0x17, 0x21, 0x42, 0x7e, 0x0b, 0xa5,
  0xba, 0x7d, 0xc1, 0xd7, 0xd8, 0xdf, 0x50, 0x21, 0x0a, 0x31, 0x20, 0xe8,
  0x41, 0xd7, 0x46, 0x8d, 0x7c, 0x50, 0x12, 0x12, 0xfa, 0x17, 0x55, 0xda,
  0xf3, 0x66, 0x97, 0xa0, 0x41, 0xd7, 0x9c, 0x2a, 0x89, 0xc1, 0xc6, 0xec,
  0x42, 0xc0, 0x73, 0x52, 0xc6, 0xdc, 0xfe, 0x6f, 0xa6, 0x06, 0x86, 0x6b,
  0x25, 0xbe, 0xbc, 0x65, 0x82, 0x50, 0x58, 0xd6, 0xe4, 0xba, 0x3e, 0x11,
  0x2f, 0x02, 0x7a, 0xb7, 0x94, 0x7a, 0x6a, 0xaf, 0x20, 0x17, 0x66, 0x4e,
  0x6e, 0xcb, 0xc9, 0x23, 0xb2, 0x0c, 0xb6, 0xd0, 0xa9, 0xe7, 0xce, 0xe7,
  0xc3, 0x42, 0xbf, 0xed, 0x4b, 0xef, 0x90, 0xcd, 0x2d, 0x1d, 0xde, 0x4e,
  0x49, 0x75, 0xf2, 0x3f,
};

static const u8 k_rsa_sig_pkcs1_sha256[256] = {
  0x95, 0xd7, 0x65, 0xba, 0x8a, 0xd0, 0xc6, 0xf8, 0xf8, 0x53, 0xe8, 0x03,
  0x47, 0xa5, 0x7c, 0x54, 0xd8, 0x78, 0x8b, 0xa6, 0x43, 0x59, 0xdc, 0xd0,
  0xc1, 0xe7, 0xba, 0xb0, 0xf8, 0x55, 0x47, 0x2f, 0xe8, 0xaf, 0x08, 0x2f,
  0x93, 0x3c, 0x91, 0xb3, 0xc0, 0xa0, 0x21, 0x10, 0x79, 0x54, 0x65, 0x51,
  0x3a, 0xa6, 0x4b, 0xb5, 0xbc, 0x65, 0x93, 0x42, 0x15, 0x43, 0x20, 0xcd,
  0xa8, 0x9f, 0x9f, 0x94, 0x1c, 0xfd, 0x2b, 0x7b, 0xc5, 0x8a, 0x1b, 0x9c,
  0x28, 0xb0, 0x52, 0x08, 0x1c, 0x28, 0x5e, 0x1b, 0x34, 0xd2, 0xf8, 0x5c,
  0x50, 0x37, 0xd0, 0xd2, 0xa0, 0xfa, 0x52, 0xce, 0x82, 0x36, 0x47, 0x32,
  0xba, 0x2e, 0xf0, 0x6d, 0xc3, 0xc5, 0x57, 0x2b, 0x2f, 0xef, 0x62, 0x84,
  0xdb, 0x36, 0xd6, 0x70, 0xca, 0x51, 0x37, 0xc9, 0x2a, 0x54, 0x28, 0xf8,
  0xf5, 0x40, 0xd8, 0x5a, 0xd0, 0x38, 0xc9, 0xa1, 0xb1, 0x07, 0xd7, 0x7b,
  0x17, 0xe3, 0x4c, 0x5d, 0x47, 0x06, 0x3b, 0xe9, 0xb7, 0xcb, 0x15, 0xc8,
  0x53, 0x99, 0x54, 0xed, 0xee, 0xd7, 0x6c, 0x22, 0x08, 0xd7, 0xe3, 0xe2,
  0x4a, 0xd1, 0xef, 0xaa, 0xa1, 0x28, 0x51, 0x4f, 0x3a, 0x61, 0x0f, 0x96,
  0x38, 0xfc, 0x2b, 0xcc, 0x20, 0x83, 0xa3, 0xe6, 0x27, 0x67, 0x7e, 0x0e,
  0xd4, 0x8b, 0xeb, 0x68, 0xf9, 0xaf, 0x86, 0x1d, 0xe0, 0x09, 0x9d, 0xdb,
  0x76, 0x4a, 0xc6, 0x5c, 0x23, 0x41, 0xdf, 0xcf, 0x75, 0x0e, 0xd8, 0x20,
  0xb3, 0xf1, 0xcb, 0xd9, 0xea, 0x8a, 0xa6, 0x81, 0x43, 0xe4, 0xc7, 0xed,
  0x3d, 0x0d, 0x28, 0xc2, 0xae, 0x5d, 0x94, 0xaa, 0xec, 0xc3, 0x17, 0xe4,
  0xd0, 0x04, 0xec, 0x92, 0x67, 0xc1, 0xc9, 0xc3, 0x53, 0xa9, 0x93, 0x3d,
  0x7e, 0x6c, 0xc2, 0x05, 0x92, 0xa7, 0x7d, 0x22, 0x0d, 0x9c, 0xc2, 0xae,
  0xd6, 0xac, 0x41, 0x2c,
};

static const u8 k_rsa_sig_pkcs1_sha512[256] = {
  0x45, 0x51, 0x76, 0x3c, 0xe8, 0x91, 0x57, 0x50, 0xa5, 0x1f, 0x3b, 0x89,
  0xf2, 0xc8, 0x9a, 0x52, 0x78, 0x66, 0x74, 0x4c, 0xca, 0x69, 0xbf, 0xe9,
  0x04, 0xdc, 0xd6, 0xbb, 0xdd, 0xf7, 0x9e, 0x32, 0x99, 0xf6, 0xae, 0xc9,
  0x6d, 0x6f, 0x72, 0xd6, 0x26, 0x7a, 0xbf, 0xe7, 0xbe, 0xff, 0x4a, 0x1d,
  0xd5, 0xf0, 0xb0, 0x21, 0xd4, 0x91, 0x65, 0x75, 0x1e, 0x3c, 0x4b, 0x33,
  0x38, 0xe4, 0x33, 0x64, 0x41, 0xb8, 0x3b, 0xa8, 0x09, 0x35, 0x58, 0x9a,
  0xfa, 0x99, 0x73, 0xc1, 0x57, 0xc4, 0x76, 0xfc, 0x48, 0x6d, 0xf8, 0x2a,
  0x00, 0x86, 0x41, 0x33, 0x32, 0x36, 0x3e, 0xb9, 0x9d, 0x36, 0x07, 0x6e,
  0x7d, 0x71, 0x28, 0x9a, 0x3a, 0xba, 0x25, 0x0a, 0x3e, 0x1a, 0x4e, 0xbb,
  0x2e, 0x1a, 0x52, 0x90, 0xe7, 0xe0, 0x06, 0x26, 0x47, 0x5a, 0x9d, 0x57,
  0x98, 0x0d, 0x60, 0xdd, 0x65, 0x9d, 0x7d, 0xde, 0xa2, 0x18, 0x12, 0x28,
  0x48, 0x92, 0x63, 0xa2, 0x58, 0xd6, 0xd0, 0xb2, 0x1f, 0x66, 0xf8, 0x97,
  0x4d, 0xe9, 0xf4, 0x3d, 0xab, 0x19, 0xeb, 0x10, 0x4a, 0x47, 0xf4, 0xdc,
  0x95, 0x23, 0x55, 0xb5, 0x13, 0x33, 0xbc, 0xad, 0xe5, 0x51, 0x40, 0x41,
  0xf6, 0x09, 0xb1, 0x6b, 0xd3, 0xb4, 0xe1, 0xc7, 0x44, 0xc2, 0x08, 0xb4,
  0x8f, 0x94, 0x23, 0x1b, 0x30, 0x11, 0x27, 0xa9, 0x90, 0x73, 0xe0, 0x70,
  0xb4, 0x27, 0xbd, 0xc3, 0x10, 0x12, 0x06, 0x46, 0x8f, 0x4d, 0x78, 0x60,
  0x4f, 0x9d, 0x14, 0xc9, 0x74, 0x2f, 0x18, 0xa7, 0xfc, 0x76, 0xaa, 0x8a,
  0xae, 0x54, 0x5b, 0x06, 0x00, 0x7e, 0x11, 0x35, 0x08, 0xe6, 0x66, 0x1c,
  0x20, 0x75, 0x7c, 0x35, 0x8a, 0x54, 0xf1, 0x76, 0xc5, 0xf7, 0x55, 0x31,
  0x5f, 0x58, 0x78, 0x10, 0x97, 0xf3, 0xd2, 0x15, 0x3a, 0x8e, 0x4b, 0x58,
  0xcd, 0xb0, 0x69, 0x38,
};

static const u8 k_rsa_sig_pss_sha256[256] = {
  0x1c, 0x24, 0xd9, 0xae, 0xa0, 0x43, 0x15, 0xe9, 0x41, 0xd5, 0x51, 0x95,
  0x6d, 0x89, 0x9e, 0x54, 0x5d, 0x89, 0xda, 0xf0, 0xbf, 0x5b, 0xaa, 0xe3,
  0x45, 0x75, 0xad, 0xee, 0x6d, 0x1b, 0x04, 0xa8, 0x52, 0x6a, 0x89, 0xea,
  0x44, 0xb0, 0x76, 0x01, 0x90, 0xe1, 0x6c, 0x78, 0x2f, 0x4e, 0x4d, 0x85,
  0xc4, 0x60, 0x40, 0xeb, 0x37, 0x61, 0xa2, 0xc8, 0x29, 0x13, 0xa3, 0x83,
  0x59, 0x74, 0x96, 0xe3, 0xe8, 0x1c, 0xbe, 0x09, 0xc1, 0x65, 0x63, 0x15,
  0x05, 0x2f, 0xa4, 0xbf, 0x01, 0x66, 0xad, 0xb6, 0x76, 0x64, 0x19, 0x21,
  0x70, 0xac, 0x44, 0x91, 0xb9, 0xa9, 0x9a, 0x19, 0x81, 0x41, 0x4d, 0xec,
  0xd8, 0x76, 0x3c, 0x19, 0x22, 0x95, 0x1b, 0x27, 0x3e, 0xb9, 0xaa, 0x13,
  0xe4, 0x53, 0x3a, 0x71, 0x4d, 0x1d, 0x2b, 0x11, 0xec, 0x08, 0xb1, 0x5f,
  0xe2, 0x4e, 0xfa, 0xef, 0x9a, 0xe2, 0xbc, 0xe6, 0x91, 0x59, 0xb7, 0x9c,
  0xc5, 0xbd, 0x83, 0x4d, 0x42, 0x67, 0x6c, 0xcb, 0x7b, 0xad, 0xe3, 0x27,
  0x58, 0xc4, 0x61, 0x2f, 0xa1, 0x18, 0x20, 0x8c, 0x75, 0xca, 0xf5, 0xee,
  0xd6, 0xcd, 0x4d, 0x3a, 0xbf, 0xa0, 0x03, 0xab, 0xb3, 0x5a, 0x76, 0xb0,
  0xb6, 0x31, 0x5a, 0xf1, 0xad, 0xa0, 0x49, 0x46, 0x98, 0xe6, 0xc1, 0x12,
  0x77, 0x07, 0x2f, 0x56, 0xdc, 0xa5, 0x67, 0x45, 0xeb, 0xd3, 0xda, 0x9d,
  0x96, 0x05, 0x23, 0x22, 0x38, 0x2a, 0xb6, 0x28, 0x7c, 0x1e, 0x60, 0xce,
  0x16, 0xc9, 0x1b, 0x21, 0x93, 0xd9, 0x2c, 0x83, 0x4e, 0xe5, 0xe2, 0x33,
  0xf3, 0x5d, 0x34, 0x0d, 0x91, 0x6d, 0xb4, 0x35, 0x17, 0x90, 0x81, 0x8b,
  0x4e, 0xdc, 0x41, 0x0b, 0x1c, 0x5f, 0xa1, 0x0e, 0xbb, 0x68, 0x09, 0x5c,
  0xe4, 0x15, 0x72, 0xb5, 0x19, 0x49, 0x20, 0x1c, 0xb6, 0x76, 0x20, 0x6c,
  0xaa, 0x4c, 0x25, 0x6c,
};

static const u8 k_msg_sha256[32] = {
  0xff, 0x8c, 0x7d, 0x43, 0xd0, 0x1a, 0xa7, 0xc8, 0xa1, 0xdc, 0xe9, 0xeb,
  0x90, 0x4f, 0xb9, 0xcf, 0x65, 0xd9, 0x57, 0x94, 0x10, 0xa5, 0xa0, 0x8f,
  0x94, 0x17, 0xb5, 0xd2, 0xde, 0x6e, 0x89, 0xdc,
};

static const u8 k_msg_sha384[48] = {
  0xa6, 0x99, 0x74, 0xa2, 0x10, 0xfc, 0x7a, 0xe7, 0xa6, 0x52, 0xb9, 0x10,
  0x32, 0xcd, 0xf0, 0x49, 0x9b, 0xfc, 0x1a, 0x28, 0xb7, 0x53, 0x74, 0x7c,
  0x67, 0x91, 0x20, 0xed, 0xe5, 0xa5, 0x58, 0xa6, 0x34, 0x37, 0x75, 0xbc,
  0x91, 0xfa, 0x51, 0xa4, 0x76, 0xa5, 0x16, 0xda, 0xc6, 0xfd, 0xe7, 0xd5,
};

static const u8 k_msg_sha512[64] = {
  0x7d, 0xc7, 0x1e, 0x52, 0x80, 0xe0, 0x62, 0x1b, 0xe5, 0x5f, 0xf5, 0x7c,
  0xe1, 0xd4, 0xa3, 0x9b, 0xf3, 0xab, 0x83, 0x8e, 0xba, 0x10, 0x93, 0xb8,
  0x0a, 0x76, 0xd7, 0xc6, 0x68, 0xd9, 0xe6, 0xb9, 0x25, 0xd2, 0xd8, 0x6f,
  0x75, 0x96, 0xa7, 0xac, 0xef, 0xbc, 0x84, 0x7a, 0x78, 0x10, 0xc7, 0x70,
  0xa8, 0x81, 0x49, 0x4f, 0x6a, 0xce, 0xd7, 0x12, 0x15, 0x3b, 0x90, 0x83,
  0xae, 0xd3, 0x4d, 0x64,
};

static const u8 k_ec256_x[32] = {
  0x14, 0x53, 0x88, 0x96, 0x76, 0xb5, 0xa9, 0x76, 0xe4, 0x1b, 0x2e, 0xa8,
  0xb1, 0x2e, 0x5c, 0x8b, 0xf6, 0x47, 0x4d, 0xb7, 0xb1, 0xd6, 0x5f, 0x69,
  0xc3, 0xa6, 0x41, 0x13, 0x86, 0xc6, 0x94, 0xa5,
};

static const u8 k_ec256_y[32] = {
  0x76, 0x25, 0x3f, 0x44, 0x8c, 0x8f, 0x0d, 0x12, 0x7c, 0xdb, 0xdf, 0xc0,
  0x6e, 0x19, 0xe1, 0xcd, 0x4b, 0x9d, 0x03, 0x5e, 0x09, 0xe7, 0xed, 0xdc,
  0x44, 0xb0, 0x04, 0xa9, 0xdf, 0x1e, 0x91, 0x06,
};

static const u8 k_ec256_sig[64] = {
  0x40, 0x58, 0x6e, 0x4c, 0x23, 0x1d, 0xc4, 0xae, 0xfe, 0x94, 0x5c, 0xab,
  0x2b, 0xfd, 0xb6, 0x99, 0xfe, 0x6f, 0x61, 0xe9, 0xdb, 0x63, 0x37, 0x6d,
  0x59, 0x4e, 0x1b, 0x0e, 0xe5, 0xc6, 0xa9, 0xa7, 0x6c, 0x4d, 0xf8, 0x89,
  0x69, 0x54, 0x9b, 0xe0, 0x8b, 0x91, 0xeb, 0x09, 0x5e, 0xd8, 0x62, 0xc3,
  0xec, 0x2c, 0x3f, 0xf6, 0x15, 0x5c, 0x97, 0x89, 0x95, 0x48, 0x9e, 0x96,
  0x1c, 0x0c, 0x4f, 0x23,
};

static const u8 k_ec384_x[48] = {
  0xc2, 0x97, 0x3d, 0x41, 0x90, 0x65, 0x7a, 0x78, 0xd0, 0xf3, 0x0c, 0x29,
  0xd3, 0x3b, 0xfd, 0x51, 0x23, 0x51, 0x37, 0x4a, 0x11, 0xac, 0x91, 0xf3,
  0xdf, 0x23, 0x3c, 0x4d, 0x76, 0x31, 0x29, 0x37, 0x8e, 0x3a, 0x3d, 0x69,
  0xa8, 0x9a, 0x54, 0x18, 0x3c, 0xd9, 0x45, 0x69, 0xef, 0x08, 0x6f, 0xab,
};

static const u8 k_ec384_y[48] = {
  0xda, 0x01, 0xb3, 0xce, 0x7f, 0xa4, 0x3f, 0xd7, 0x72, 0xa0, 0xf9, 0x9c,
  0x03, 0x43, 0xae, 0x36, 0xfa, 0x95, 0xbe, 0xa6, 0x7f, 0xe6, 0x67, 0x9f,
  0x3a, 0x91, 0xcc, 0x8d, 0xc3, 0x1c, 0x5c, 0xfe, 0x46, 0x88, 0xb6, 0x87,
  0x08, 0x9f, 0xe0, 0x58, 0x5a, 0xa7, 0x54, 0xa8, 0xf3, 0x2d, 0x82, 0xa3,
};

static const u8 k_ec384_sig[96] = {
  0x07, 0x3b, 0xaf, 0xec, 0x3d, 0x61, 0x72, 0xcc, 0x11, 0x11, 0x5a, 0x6d,
  0xac, 0xe3, 0xac, 0x5b, 0x20, 0xc6, 0xa8, 0xb6, 0xd5, 0xe9, 0xa0, 0x9b,
  0xec, 0x4a, 0xe8, 0xed, 0x1a, 0x5e, 0x1a, 0x6b, 0x9a, 0xea, 0x71, 0x49,
  0xe9, 0x2d, 0x13, 0x65, 0x79, 0xd2, 0x8a, 0xd7, 0xe3, 0xa1, 0x3a, 0x55,
  0x28, 0x59, 0x3b, 0x6f, 0xa1, 0x56, 0x3d, 0x6c, 0xbb, 0x76, 0xd8, 0xed,
  0x9e, 0xcd, 0x76, 0x3c, 0x6e, 0xa7, 0x6a, 0x58, 0xa8, 0x78, 0x4a, 0x33,
  0x9a, 0xef, 0x54, 0x87, 0xa7, 0x61, 0x6d, 0x92, 0x77, 0x17, 0x6b, 0x04,
  0x4d, 0x7c, 0x93, 0xe7, 0x46, 0xa2, 0xbd, 0x35, 0x7f, 0x24, 0xf6, 0x7d,
};

static const u8 k_ec521_x[66] = {
  0x00, 0x7e, 0x2d, 0x57, 0x18, 0xb0, 0x47, 0xa3, 0xb5, 0xf9, 0x02, 0xb6,
  0xaf, 0x3a, 0xd9, 0xfa, 0xfa, 0x32, 0xdc, 0xc7, 0x53, 0x2e, 0xa3, 0x3f,
  0x0a, 0x8a, 0xd7, 0x2e, 0x84, 0xd4, 0xd5, 0x9c, 0x88, 0x7d, 0xeb, 0x96,
  0xe4, 0xab, 0xc6, 0xdf, 0x93, 0x86, 0x61, 0x35, 0x3b, 0x23, 0xc8, 0x12,
  0xb8, 0x50, 0x0a, 0xba, 0xea, 0x69, 0x1e, 0xe1, 0x4b, 0x19, 0xca, 0xde,
  0x6f, 0xe3, 0xf7, 0x07, 0xae, 0xf7,
};

static const u8 k_ec521_y[66] = {
  0x01, 0x37, 0x8a, 0xf2, 0x3c, 0x4c, 0xb1, 0xf5, 0xff, 0xe4, 0x7f, 0x88,
  0x89, 0x7d, 0xa2, 0x22, 0xff, 0x27, 0x6d, 0xd3, 0x5b, 0x33, 0xfa, 0x04,
  0x0f, 0xe6, 0x31, 0x39, 0x3a, 0x34, 0xc9, 0xf8, 0x93, 0xfa, 0xa5, 0xf3,
  0x95, 0xe0, 0x13, 0xe9, 0x8b, 0x66, 0xbf, 0xe3, 0x2e, 0x85, 0x19, 0xde,
  0xbc, 0x59, 0x97, 0x8d, 0xea, 0x90, 0x20, 0x8f, 0xeb, 0xe0, 0x7b, 0x7b,
  0x46, 0x7d, 0xe2, 0x4a, 0x65, 0x73,
};

static const u8 k_ec521_sig[132] = {
  0x01, 0xb0, 0x39, 0xcb, 0x1a, 0xdf, 0xeb, 0xce, 0xe3, 0x8e, 0x48, 0x42,
  0x36, 0x4a, 0x49, 0x2f, 0x96, 0x97, 0xce, 0x08, 0xd3, 0x7d, 0xb2, 0xb2,
  0x3b, 0xb8, 0x81, 0x86, 0x41, 0x99, 0xfd, 0xb9, 0xee, 0x84, 0xd1, 0xc0,
  0x1c, 0x44, 0xc8, 0x32, 0xe0, 0x22, 0xca, 0x87, 0xcb, 0x7c, 0xd3, 0xe2,
  0x9e, 0xbe, 0x1b, 0x45, 0x0f, 0xe1, 0xb7, 0x38, 0x06, 0xce, 0x40, 0xc6,
  0x6a, 0x9f, 0xfe, 0x69, 0x75, 0x97, 0x00, 0x59, 0xb3, 0xb5, 0x40, 0x8e,
  0x41, 0x2d, 0x06, 0x00, 0xf4, 0xd8, 0xca, 0x40, 0xc4, 0xd7, 0x73, 0xf8,
  0x47, 0x13, 0x0a, 0x81, 0x30, 0x94, 0x28, 0x96, 0xf9, 0xcd, 0x81, 0xc9,
  0x67, 0xc8, 0x66, 0x68, 0xe4, 0x38, 0x9f, 0x8f, 0x55, 0x14, 0xbe, 0x31,
  0x39, 0x7d, 0xc1, 0x7f, 0x3b, 0x8a, 0x1d, 0x0e, 0xd8, 0x2f, 0xa4, 0x67,
  0xa6, 0x2f, 0xfe, 0x5c, 0x79, 0x60, 0xe5, 0x82, 0x46, 0x61, 0x6c, 0x80,
};


int main() {
  trt_bridge_register_crypt32();
  trt_bridge_register_bcrypt();
  trt_bridge_register_registry();
  trt_bridge_register_sys_extras();

  auto OpenAlg = fn<pfn_OpenAlg>("bcrypt.dll", "BCryptOpenAlgorithmProvider");
  auto CloseAlg = fn<pfn_CloseAlg>("bcrypt.dll", "BCryptCloseAlgorithmProvider");
  auto CreateHash = fn<pfn_CreateHash>("bcrypt.dll", "BCryptCreateHash");
  auto HashData = fn<pfn_HashData>("bcrypt.dll", "BCryptHashData");
  auto FinishHash = fn<pfn_FinishHash>("bcrypt.dll", "BCryptFinishHash");
  auto DestroyHash = fn<pfn_DestroyHash>("bcrypt.dll", "BCryptDestroyHash");
  auto BCryptHash = fn<pfn_BCryptHash>("bcrypt.dll", "BCryptHash");
  auto GenRandom = fn<pfn_GenRandom>("bcrypt.dll", "BCryptGenRandom");
  auto GetProp = fn<pfn_GetProp>("bcrypt.dll", "BCryptGetProperty");
  auto SetProp = fn<pfn_SetProp>("bcrypt.dll", "BCryptSetProperty");
  auto GenSymKey = fn<pfn_GenSymKey>("bcrypt.dll", "BCryptGenerateSymmetricKey");
  auto DestroyKey = fn<pfn_DestroyKey>("bcrypt.dll", "BCryptDestroyKey");
  auto Encrypt = fn<pfn_Crypt>("bcrypt.dll", "BCryptEncrypt");
  auto Decrypt = fn<pfn_Crypt>("bcrypt.dll", "BCryptDecrypt");
  auto ImportKeyPair = fn<pfn_ImportKeyPair>("bcrypt.dll", "BCryptImportKeyPair");
  auto VerifySig = fn<pfn_VerifySig>("bcrypt.dll", "BCryptVerifySignature");
  auto SignHash = fn<pfn_SignHash>("bcrypt.dll", "BCryptSignHash");
  auto GenKeyPair = fn<pfn_GenKeyPair>("bcrypt.dll", "BCryptGenerateKeyPair");
  auto ExportKey = fn<pfn_ExportKey>("bcrypt.dll", "BCryptExportKey");
  CHECK(OpenAlg && CreateHash && HashData && FinishHash && BCryptHash &&
        GenRandom && ImportKeyPair && VerifySig && SignHash && GenKeyPair,
        "bcrypt R12 exports resolve");

  // ---- Hash known-answer vectors (NIST "abc" + empty, streaming) ----
  struct HashVec { const char* alg; u32 dlen; const char* abc; const char* empty; };
  static const HashVec k_hashes[] = {
    {"MD5", 16, "900150983cd24fb0d6963f7d28e17f72",
     "d41d8cd98f00b204e9800998ecf8427e"},
    {"SHA1", 20, "a9993e364706816aba3e25717850c26c9cd0d89d",
     "da39a3ee5e6b4b0d3255bfef95601890afd80709"},
    {"SHA256", 32,
     "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
     "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
    {"SHA384", 48,
     "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7",
     "38b060a751ac96384cd9327eb1b1e36a21fdb71114be07434c0cc7bf63f6e1da274edebfe76f65fbd51ad2f14898b95b"},
    {"SHA512", 64,
     "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
     "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e"},
  };
  for (const HashVec& v : k_hashes) {
    void* alg = nullptr;
    CHECK(OpenAlg(&alg, Wide(v.alg), nullptr, 0) == 0 && alg, "open hash alg");
    u32 dlen = 0, res = 0;
    CHECK(GetProp(alg, Wide("HashDigestLength"), (u8*)&dlen, 4, &res, 0) == 0 &&
          dlen == v.dlen, "HashDigestLength");
    void* hash = nullptr;
    CHECK(CreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0 && hash,
          "create hash");
    CHECK(HashData(hash, (const u8*)"a", 1, 0) == 0 &&
          HashData(hash, (const u8*)"bc", 2, 0) == 0, "hash data streaming");
    u8 out[64] = {};
    CHECK(FinishHash(hash, out, sizeof(out), 0) == 0 &&
          hex_eq(out, v.dlen, v.abc), "digest of abc matches vector");
    DestroyHash(hash);
    u8 out2[64] = {};
    CHECK(BCryptHash(alg, nullptr, 0, (const u8*)"", 0, out2, sizeof(out2)) == 0 &&
          hex_eq(out2, v.dlen, v.empty), "one-shot empty digest matches");
    CloseAlg(alg, 0);
  }
  // Long-input streaming across block boundaries (SHA-512, 200 bytes).
  {
    void* alg = nullptr;
    OpenAlg(&alg, Wide("SHA512"), nullptr, 0);
    void* hash = nullptr;
    CreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    u8 buf[200];
    memset(buf, 'a', sizeof(buf));
    HashData(hash, buf, 100, 0);
    HashData(hash, buf + 100, 100, 0);
    u8 out[64];
    CHECK(FinishHash(hash, out, 64, 0) == 0 &&
          hex_eq(out, 64, "4b11459c33f52a22ee8236782714c150a3b2c60994e9acee17fe68947a3e6789f31e7668394592da7bef827cddca88c4e6f86e4df7ed1ae6cba71f3e98faee9f"),
          "SHA512 streaming 200 bytes across blocks");
    DestroyHash(hash);
    CloseAlg(alg, 0);
  }
  // HMAC-SHA384/512 known answers.
  {
    struct HmacVec { const char* alg; u32 dlen; const char* hex; };
    static const HmacVec k_hmac[] = {
      {"SHA384", 48,
       "d7f4727e2c0b39ae0f1e40cc96f60242d5b7801841cea6fc592c5d3e1ae50700582a96cf35e1e554995fe4e03381c237"},
      {"SHA512", 64,
       "b42af09057bac1e2d41708e48a902e09b5ff7f12ab428a4fe86653c73dd248fb82f948a549f7b791a5b41915ee4d1ec3935357e4e2317250d0372afa2ebeeb3a"},
    };
    const char* msg = "The quick brown fox jumps over the lazy dog";
    for (const HmacVec& v : k_hmac) {
      void* alg = nullptr;
      CHECK(OpenAlg(&alg, Wide(v.alg), nullptr, 8 /*HMAC flag*/) == 0,
            "open HMAC alg");
      u8 out[64] = {};
      CHECK(BCryptHash(alg, (u8*)"key", 3, (const u8*)msg,
                       (u32)strlen(msg), out, sizeof(out)) == 0 &&
            hex_eq(out, v.dlen, v.hex), "HMAC matches vector");
      CloseAlg(alg, 0);
    }
  }
  // CSPRNG: fills, distinct outputs.
  {
    u8 a[32] = {}, b[32] = {};
    CHECK(GenRandom(nullptr, a, 32, 2 /*USE_SYSTEM_PREFERRED_RNG*/) == 0 &&
          GenRandom(nullptr, b, 32, 2) == 0 && memcmp(a, b, 32) != 0,
          "BCryptGenRandom real CSPRNG");
  }

  // ---- AES vectors ----
  {
    void* alg = nullptr;
    CHECK(OpenAlg(&alg, Wide("AES"), nullptr, 0) == 0, "open AES");
    // FIPS-197 AES-128 ECB.
    static const u8 k128[16] = {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
                                0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
    static const u8 pt[16] = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,
                              0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    CHECK(SetProp(alg, Wide("ChainingMode"), (const u8*)Wide("ChainingModeECB").buf,
                  32, 0) == 0, "set ECB");
    void* key = nullptr;
    CHECK(GenSymKey(alg, &key, nullptr, 0, k128, 16, 0) == 0 && key,
          "AES-128 key");
    u8 ct[32] = {}; u32 res = 0;
    CHECK(Encrypt(key, pt, 16, nullptr, nullptr, 0, ct, 32, &res, 0) == 0 &&
          res == 16 && hex_eq(ct, 16, "69c4e0d86a7b0430d8cdb78070b4c55a"),
          "AES-128 ECB FIPS-197 vector");
    u8 back[32] = {};
    CHECK(Decrypt(key, ct, 16, nullptr, nullptr, 0, back, 32, &res, 0) == 0 &&
          memcmp(back, pt, 16) == 0, "AES ECB decrypt inverts");
    // Padding honesty: non-multiple without pad fails; bad pad fails.
    CHECK(Encrypt(key, pt, 15, nullptr, nullptr, 0, ct, 32, &res, 0) != 0,
          "no-pad non-multiple encrypt fails");
    CHECK(Encrypt(key, pt, 15, nullptr, nullptr, 0, ct, 32, &res, 1) == 0 &&
          res == 16, "PKCS7 pad encrypt");
    ct[15] ^= 0xFF;
    CHECK(Decrypt(key, ct, 16, nullptr, nullptr, 0, back, 32, &res, 1) != 0,
          "corrupt PKCS7 pad decrypt fails (no fake plaintext)");
    DestroyKey(key);
    // NIST SP 800-38A AES-256 CBC first block.
    CHECK(SetProp(alg, Wide("ChainingMode"), (const u8*)Wide("ChainingModeCBC").buf,
                  32, 0) == 0, "set CBC");
    static const u8 k256[32] = {
      0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
      0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4};
    static const u8 cbc_pt[16] = {0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,
                                  0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a};
    u8 iv[16] = {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
                 0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
    key = nullptr;
    CHECK(GenSymKey(alg, &key, nullptr, 0, k256, 32, 0) == 0, "AES-256 key");
    u8 iv2[16]; memcpy(iv2, iv, 16);
    CHECK(Encrypt(key, cbc_pt, 16, nullptr, iv2, 16, ct, 32, &res, 0) == 0 &&
          hex_eq(ct, 16, "f58c4c04d6e5f1ba779eabfb5f7bfbd6"),
          "AES-256 CBC SP800-38A vector");
    memcpy(iv2, iv, 16);
    CHECK(Decrypt(key, ct, 16, nullptr, iv2, 16, back, 32, &res, 0) == 0 &&
          memcmp(back, cbc_pt, 16) == 0, "AES CBC decrypt inverts");
    DestroyKey(key);
    CloseAlg(alg, 0);
  }

  // ---- RSA verify / encrypt ----
  {
    void* alg = nullptr;
    CHECK(OpenAlg(&alg, Wide("RSA"), nullptr, 0) == 0 && alg, "open RSA");
    u8 blob[24 + 3 + 256] = {};
    memcpy(blob, "\x52\x53\x41\x31", 4);  // RSA1 magic LE
    u32 bits = 2048, cb_exp = 3, cb_mod = 256;
    memcpy(blob + 4, &bits, 4); memcpy(blob + 8, &cb_exp, 4);
    memcpy(blob + 12, &cb_mod, 4);
    blob[24] = 0x01; blob[25] = 0x00; blob[26] = 0x01;  // 65537
    memcpy(blob + 27, k_rsa_modulus, 256);
    void* key = nullptr;
    CHECK(ImportKeyPair(alg, nullptr, Wide("RSAPUBLICBLOB"), &key, blob,
                        sizeof(blob), 0) == 0 && key, "import RSA public");
    struct Pkcs1Info { const u16* alg; };
    Pkcs1Info info256{nullptr};
    // Wide temporaries die; keep stable wide strings.
    static const u16 w_sha256[] = {'S','H','A','2','5','6',0};
    static const u16 w_sha512[] = {'S','H','A','5','1','2',0};
    info256.alg = w_sha256;
    CHECK(VerifySig(key, &info256, k_msg_sha256, 32, k_rsa_sig_pkcs1_sha256,
                    256, 2 /*PAD_PKCS1*/) == 0,
          "RSA PKCS1 SHA256 verify");
    Pkcs1Info info512{w_sha512};
    CHECK(VerifySig(key, &info512, k_msg_sha512, 64, k_rsa_sig_pkcs1_sha512,
                    256, 2) == 0, "RSA PKCS1 SHA512 verify");
    u8 bad_sig[256]; memcpy(bad_sig, k_rsa_sig_pkcs1_sha256, 256);
    bad_sig[200] ^= 1;
    CHECK(VerifySig(key, &info256, k_msg_sha256, 32, bad_sig, 256, 2) ==
          0xC000A000u, "RSA bad signature -> STATUS_INVALID_SIGNATURE");
    u8 bad_hash[32]; memcpy(bad_hash, k_msg_sha256, 32); bad_hash[0] ^= 1;
    CHECK(VerifySig(key, &info256, bad_hash, 32, k_rsa_sig_pkcs1_sha256,
                    256, 2) == 0xC000A000u, "RSA wrong digest fails");
    struct PssInfo { const u16* alg; u32 salt; };
    PssInfo pss{w_sha256, 32};
    CHECK(VerifySig(key, &pss, k_msg_sha256, 32, k_rsa_sig_pss_sha256, 256,
                    8 /*PAD_PSS*/) == 0, "RSA PSS SHA256 verify");
    PssInfo pss_bad_salt{w_sha256, 16};
    CHECK(VerifySig(key, &pss_bad_salt, k_msg_sha256, 32,
                    k_rsa_sig_pss_sha256, 256, 8) == 0xC000A000u,
          "RSA PSS wrong salt length fails");
    // Encrypt PKCS1 + OAEP: ciphertext is a full block, not plaintext.
    const char* secret = "hello rsa";
    u8 cipher[256] = {}; u32 res = 0;
    CHECK(Encrypt(key, (const u8*)secret, 9, nullptr, nullptr, 0, cipher,
                  256, &res, 2) == 0 && res == 256 &&
          memcmp(cipher, secret, 9) != 0, "RSA PKCS1 encrypt");
    struct OaepInfo { const u16* alg; const u8* label; u32 cb_label; };
    OaepInfo oaep{w_sha256, nullptr, 0};
    memset(cipher, 0, sizeof(cipher));
    CHECK(Encrypt(key, (const u8*)secret, 9, &oaep, nullptr, 0, cipher, 256,
                  &res, 4 /*PAD_OAEP*/) == 0 && res == 256,
          "RSA OAEP-SHA256 encrypt");
    CHECK(Decrypt(key, cipher, 256, &oaep, nullptr, 0, cipher, 256, &res,
                  4) == 0xC00000BBu,
          "RSA decrypt public-only named NOT_SUPPORTED");
    u8 sig_out[256]; u32 sig_res = 0;
    CHECK(SignHash(key, &info256, k_msg_sha256, 32, sig_out, 256, &sig_res,
                   2) == 0xC00000BBu, "SignHash named NOT_SUPPORTED");
    void* gen = (void*)1;
    CHECK(GenKeyPair(alg, &gen, 2048, 0) == 0xC00000BBu && gen == nullptr,
          "GenerateKeyPair named NOT_SUPPORTED");
    // Export round-trips the public blob.
    u8 exported[24 + 3 + 256] = {}; u32 exp_res = 0;
    CHECK(ExportKey(key, nullptr, Wide("RSAPUBLICBLOB"), exported,
                    sizeof(exported), &exp_res, 0) == 0 &&
          exp_res == sizeof(blob) && memcmp(exported, blob, sizeof(blob)) == 0,
          "RSA public blob export round-trip");
    // Private blob import named-fails.
    void* priv = (void*)1;
    CHECK(ImportKeyPair(alg, nullptr, Wide("RSAFULLPRIVATEBLOB"), &priv, blob,
                        sizeof(blob), 0) == 0xC00000BBu && priv == nullptr,
          "private blob import named NOT_SUPPORTED");
    DestroyKey(key);
    CloseAlg(alg, 0);
  }

  // ---- ECDSA verify ----
  {
    struct EcVec { const char* alg; u32 cb; const u8* x; const u8* y;
                   const u8* sig; const u8* hash; u32 cb_hash; u32 magic; };
    static const EcVec k_ec[] = {
      {"ECDSA_P256", 32, k_ec256_x, k_ec256_y, k_ec256_sig, k_msg_sha256, 32,
       0x314B4345u},
      {"ECDSA_P384", 48, k_ec384_x, k_ec384_y, k_ec384_sig, k_msg_sha384, 48,
       0x334B4345u},
      {"ECDSA_P521", 66, k_ec521_x, k_ec521_y, k_ec521_sig, k_msg_sha512, 64,
       0x354B4345u},
    };
    for (const EcVec& v : k_ec) {
      void* alg = nullptr;
      CHECK(OpenAlg(&alg, Wide(v.alg), nullptr, 0) == 0, "open ECDSA alg");
      u8 blob[8 + 132] = {};
      memcpy(blob, &v.magic, 4);
      memcpy(blob + 4, &v.cb, 4);
      memcpy(blob + 8, v.x, v.cb);
      memcpy(blob + 8 + v.cb, v.y, v.cb);
      void* key = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPUBLICBLOB"), &key, blob,
                          8 + 2 * v.cb, 0) == 0 && key, "import ECDSA public");
      CHECK(VerifySig(key, nullptr, v.hash, v.cb_hash, v.sig, 2 * v.cb, 0) == 0,
            "ECDSA verify");
      u8 bad[132]; memcpy(bad, v.sig, 2 * v.cb); bad[2 * v.cb - 1] ^= 1;
      CHECK(VerifySig(key, nullptr, v.hash, v.cb_hash, bad, 2 * v.cb, 0) ==
            0xC000A000u, "ECDSA bad signature fails");
      DestroyKey(key);
      CloseAlg(alg, 0);
    }
  }

  // ---- Legacy CryptoAPI hashes ----
  {
    auto LegacyCreate = fn<pfn_CryptCreateHash>("advapi32.dll", "CryptCreateHash");
    auto LegacyData = fn<pfn_CryptHashData>("advapi32.dll", "CryptHashData");
    auto LegacyParam = fn<pfn_CryptGetHashParam>("advapi32.dll", "CryptGetHashParam");
    auto LegacyDestroy = fn<pfn_CryptDestroyHash>("advapi32.dll", "CryptDestroyHash");
    CHECK(LegacyCreate && LegacyData && LegacyParam, "legacy hash exports");
    struct { u32 calg; u32 dlen; const char* abc; } vecs[] = {
      {0x800D, 48,
       "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7"},
      {0x800E, 64,
       "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"},
    };
    for (auto& v : vecs) {
      void* hash = nullptr;
      CHECK(LegacyCreate(nullptr, v.calg, nullptr, 0, &hash) == 1 && hash,
            "CryptCreateHash CALG_SHA_384/512");
      CHECK(LegacyData(hash, (const u8*)"abc", 3, 0) == 1, "CryptHashData");
      u8 out[64] = {}; u32 olen = sizeof(out);
      CHECK(LegacyParam(hash, 2 /*HP_HASHVAL*/, out, &olen, 0) == 1 &&
            olen == v.dlen && hex_eq(out, v.dlen, v.abc),
            "legacy digest matches vector");
      if (LegacyDestroy) LegacyDestroy(hash);
    }
  }

  // ---- Base64 / hex ----
  {
    auto StrToBin = fn<pfn_StrToBinA>("crypt32.dll", "CryptStringToBinaryA");
    auto BinToStr = fn<pfn_BinToStrA>("crypt32.dll", "CryptBinaryToStringA");
    CHECK(StrToBin && BinToStr, "string conversion exports");
    char str[128] = {}; u32 slen = sizeof(str);
    const u8 raw[6] = {'f','o','o','b','a','r'};
    CHECK(BinToStr(raw, 6, 0x40000001u /*BASE64|NOCRLF*/, str, &slen) == 1 &&
          strcmp(str, "Zm9vYmFy") == 0, "base64 encode");
    u8 back[16] = {}; u32 blen = sizeof(back), skip = 0, actual = 0;
    CHECK(StrToBin("Zm9vYmFy", 0, 1 /*BASE64*/, back, &blen, &skip, &actual) == 1 &&
          blen == 6 && memcmp(back, raw, 6) == 0, "base64 decode");
    slen = sizeof(str);
    CHECK(BinToStr(raw, 3, 0x4000000Cu /*HEXRAW|NOCRLF*/, str, &slen) == 1 &&
          strcmp(str, "666f6f") == 0, "hex encode");
    blen = sizeof(back);
    CHECK(StrToBin("66 6f 6f", 0, 4 /*HEX*/, back, &blen, &skip, &actual) == 1 &&
          blen == 3 && memcmp(back, raw, 3) == 0, "hex decode");
    blen = sizeof(back);
    CHECK(StrToBin("!!!not-base64!!!", 0, 1, back, &blen, &skip, &actual) == 0,
          "invalid base64 fails honestly");
  }

  // ---- Memory cert store honest-empty + DPAPI local round-trip ----
  {
    auto CertOpenStore = fn<pfn_CertOpenStore>("crypt32.dll", "CertOpenStore");
    auto CertCloseStore = fn<pfn_CertCloseStore>("crypt32.dll", "CertCloseStore");
    auto CertFind = fn<pfn_CertFind>("crypt32.dll", "CertFindCertificateInStore");
    void* store = CertOpenStore((const void*)(uintptr_t)2 /*MEMORY*/, 1,
                                nullptr, 0, nullptr);
    CHECK(store != nullptr, "CertOpenStore(Memory)");
    CHECK(CertFind(store, 1, 0, 0 /*CERT_FIND_ANY*/, nullptr, nullptr) == nullptr,
          "empty store find returns NULL (honest empty)");
    CHECK(CertCloseStore(store, 0) == 1, "CertCloseStore");

    auto Protect = fn<pfn_Protect>("crypt32.dll", "CryptProtectData");
    auto Unprotect = fn<pfn_Unprotect>("crypt32.dll", "CryptUnprotectData");
    const char* secret = "dpapi-secret";
    Blob in{11, (const u8*)secret}, out{0, nullptr};
    CHECK(Protect(&in, nullptr, nullptr, nullptr, nullptr, 0, &out) == 1 &&
          out.cb > 11 && memcmp(out.pb, secret, 11) != 0,
          "CryptProtectData local-only encrypts");
    Blob back{0, nullptr};
    CHECK(Unprotect(&out, nullptr, nullptr, nullptr, nullptr, 0, &back) == 1 &&
          back.cb == 11 && memcmp(back.pb, secret, 11) == 0,
          "CryptUnprotectData round-trip");
    u8 tampered[512];
    memcpy(tampered, out.pb, out.cb);
    tampered[out.cb - 1] ^= 1;
    Blob bad{out.cb, tampered}, bad_out{0, nullptr};
    CHECK(Unprotect(&bad, nullptr, nullptr, nullptr, nullptr, 0, &bad_out) == 0,
          "tampered DPAPI blob rejected");
  }


  // ---- ECDSA cert chain: signature verifies, root honestly untrusted ----
  {
    auto CertCreateCtx = fn<pfn_CertCreateCtx>("crypt32.dll", "CertCreateCertificateContext");
    auto CertGetChain = fn<pfn_CertGetChain>("crypt32.dll", "CertGetCertificateChain");
    auto CertVerifyPolicy = fn<pfn_CertVerifyPolicy>("crypt32.dll", "CertVerifyCertificateChainPolicy");
    void* ctx = CertCreateCtx(1, k_ec_cert_der, sizeof(k_ec_cert_der));
    CHECK(ctx != nullptr, "ECDSA cert context parses");
    void* chain = nullptr;
    CHECK(CertGetChain(nullptr, ctx, nullptr, nullptr, nullptr, 0, nullptr,
                       &chain) == 1 && chain != nullptr,
          "ECDSA cert chain builds");
    if (chain) {
      const u32 trust = *(const u32*)((const u8*)chain + 4);
      CHECK((trust & 0x04u) == 0,
            "ECDSA cert signature valid (no CERT_TRUST_IS_NOT_SIGNATURE_VALID)");
      CHECK((trust & 0x20u) != 0,
            "self-signed EC root honestly CERT_TRUST_IS_UNTRUSTED_ROOT");
      u8 status[32] = {};
      *(u32*)status = sizeof(status);
      CHECK(CertVerifyPolicy(nullptr, chain, nullptr, status) == 1 &&
            *(u32*)(status + 4) == 0x800B0109u,
            "chain policy verdict CERT_E_UNTRUSTEDROOT (never fake trust)");
    }
  }

  // ---- bundled read-only ROOT store (same Mozilla roots as TLS) ----
  {
    auto CertOpenSystemStoreW =
        fn<pfn_CertOpenSystemStoreW>("crypt32.dll", "CertOpenSystemStoreW");
    auto CertEnum = fn<pfn_CertEnum>("crypt32.dll", "CertEnumCertificatesInStore");
    auto CertAddEnc =
        fn<pfn_CertAddEnc>("crypt32.dll", "CertAddEncodedCertificateToStore");
    auto CertFreeCtx =
        fn<pfn_CertFreeCtx>("crypt32.dll", "CertFreeCertificateContext");
    auto CertDelete =
        fn<pfn_CertDelete>("crypt32.dll", "CertDeleteCertificateFromStore");
    auto CertGetChain =
        fn<pfn_CertGetChain>("crypt32.dll", "CertGetCertificateChain");
    auto CertFreeChain =
        fn<pfn_CertFreeChain>("crypt32.dll", "CertFreeCertificateChain");
    auto CertCloseStore =
        fn<pfn_CertCloseStore>("crypt32.dll", "CertCloseStore");
    Wide root_name("ROOT");
    void* root_store = CertOpenSystemStoreW(nullptr, root_name);
    CHECK(root_store != nullptr, "CertOpenSystemStoreW(ROOT) opens");
    int root_count = 0;
    void* ctx = nullptr;
    while ((ctx = CertEnum(root_store, ctx)) != nullptr) {
      if (root_count == 0) {
        void* chain = nullptr;
        CHECK(CertGetChain(nullptr, ctx, nullptr, nullptr, nullptr, 0, nullptr,
                           &chain) == 1 && chain != nullptr,
              "bundled root builds a chain");
        if (chain) {
          const u32 trust = *(const u32*)((const u8*)chain + 4);
          CHECK((trust & 0x20u) == 0,
                "bundled root is trusted (no UNTRUSTED_ROOT)");
          if (CertFreeChain) CertFreeChain(chain);
        }
      }
      ++root_count;
    }
    CHECK(root_count > 50, "ROOT store enumerates bundled roots (>50)");
    void* added = nullptr;
    CHECK(CertAddEnc && CertAddEnc(root_store, 1, k_ec_cert_der,
                                   sizeof(k_ec_cert_der), 4, &added) == 0 &&
          added == nullptr,
          "ROOT store rejects add (read-only)");
    void* ro_ctx = CertEnum(root_store, nullptr);
    CHECK(ro_ctx != nullptr, "ROOT store enumerates a context");
    if (ro_ctx) {
      CHECK(CertDelete && CertDelete(ro_ctx) == 0,
            "ROOT store rejects delete (read-only)");
      CertFreeCtx(ro_ctx);
    }
    CHECK(CertCloseStore(root_store, 0) == 1, "close ROOT store");

    // A memory store still accepts certificates (existing behavior intact).
    auto CertOpenStore = fn<pfn_CertOpenStore>("crypt32.dll", "CertOpenStore");
    void* mem = CertOpenStore((const void*)"Memory", 1, nullptr, 0, nullptr);
    void* mem_ctx = nullptr;
    CHECK(mem != nullptr &&
          CertAddEnc(mem, 1, k_ec_cert_der, sizeof(k_ec_cert_der), 4,
                     &mem_ctx) == 1 && mem_ctx != nullptr,
          "memory store still accepts added certificates");
    if (mem_ctx) CertFreeCtx(mem_ctx);
    if (mem) CertCloseStore(mem, 0);
  }

  // ---- ncrypt honest minimal ----
  {
    auto NCryptOpen = fn<pfn_NCryptOpen>("ncrypt.dll", "NCryptOpenStorageProvider");
    auto NCryptOpenKey = fn<pfn_NCryptOpenKey>("ncrypt.dll", "NCryptOpenKey");
    auto NCryptFreeObj = fn<pfn_NCryptFreeObj>("ncrypt.dll", "NCryptFreeObject");
    auto NCryptNotify = fn<pfn_NCryptNotify>("ncrypt.dll", "NCryptNotifyChangeKey");
    CHECK(NCryptOpen && NCryptOpenKey && NCryptNotify, "ncrypt exports");
    u64 prov = 0;
    CHECK(NCryptOpen(&prov, Wide("Microsoft Software Key Storage Provider"),
                     0) == 0 && prov != 0, "NCryptOpenStorageProvider");
    void* key = (void*)1;
    CHECK(NCryptOpenKey(prov, &key, Wide("no-such-key"), 0, 0) ==
          (i32)0x80090011u && key == nullptr,
          "NCryptOpenKey honest NTE_NOT_FOUND (no key storage)");
    CHECK(NCryptNotify(prov, nullptr, 0) == (i32)0x80090029u,
          "NCryptNotifyChangeKey named NTE_NOT_SUPPORTED");
    CHECK(NCryptFreeObj(prov) == 0, "NCryptFreeObject");
  }


  // ---- AES-GCM known-answer vectors (NIST SP 800-38D / McGrew-Viega,
  // cross-checked against OpenSSL) + tamper must fail ----
  {
    struct AuthInfo {
      u32 cb_size; u32 dw_info_version;
      const u8* pb_nonce; u32 cb_nonce; u32 pad0;
      const u8* pb_auth_data; u32 cb_auth_data; u32 pad1;
      u8* pb_tag; u32 cb_tag; u32 pad2;
      u8* pb_mac_context; u32 cb_mac_context; u32 cb_aad;
      u64 cb_data; u32 dw_flags; u32 pad3;
    };
    auto unhex = [](const char* hex, u8* out) {
      auto nib = [](char c) {
        return c <= '9' ? c - '0' : c <= 'f' ? c - 'a' + 10 : c - 'A' + 10;
      };
      u32 n = 0;
      for (; hex[2 * n]; ++n)
        out[n] = (u8)((nib(hex[2 * n]) << 4) | nib(hex[2 * n + 1]));
      return n;
    };
    void* alg = nullptr;
    CHECK(OpenAlg(&alg, Wide("AES"), nullptr, 0) == 0, "open AES (GCM)");
    CHECK(SetProp(alg, Wide("ChainingMode"),
                  (const u8*)Wide("ChainingModeGCM").buf, 32, 0) == 0,
          "SetProperty ChainingModeGCM");
    CHECK(SetProp(alg, Wide("ChainingMode"),
                  (const u8*)Wide("ChainingModeCCM").buf, 32, 0) ==
              0xC00000BBu,
          "ChainingModeCCM named NOT_SUPPORTED");
    u32 tag_len[3] = {}; u32 res = 0;
    CHECK(GetProp(alg, Wide("AuthTagLength"), (u8*)tag_len, 12, &res, 0) ==
                  0 &&
              tag_len[0] == 12 && tag_len[1] == 16,
          "AuthTagLength property 12..16");
    // Vector 1: AES-128, zero key/nonce/plaintext block.
    {
      u8 zero_key[16] = {}, zero_iv[12] = {}, zero_pt[16] = {};
      void* key = nullptr;
      CHECK(GenSymKey(alg, &key, nullptr, 0, zero_key, 16, 0) == 0,
            "GCM zero key");
      u8 ct[16] = {}, tag[16] = {};
      AuthInfo info{};
      info.cb_size = sizeof(info); info.dw_info_version = 1;
      info.pb_nonce = zero_iv; info.cb_nonce = 12;
      info.pb_tag = tag; info.cb_tag = 16;
      CHECK(Encrypt(key, zero_pt, 16, &info, nullptr, 0, ct, 16, &res,
                    0) == 0 &&
                res == 16 &&
                hex_eq(ct, 16, "0388dace60b6a392f328c2b971b2fe78") &&
                hex_eq(tag, 16, "ab6e47d42cec13bdf53a67b21257bddf"),
            "AES-128-GCM zero vector ct+tag");
      u8 back[16] = {};
      CHECK(Decrypt(key, ct, 16, &info, nullptr, 0, back, 16, &res, 0) ==
                    0 &&
                memcmp(back, zero_pt, 16) == 0,
            "AES-128-GCM decrypt round-trip");
      u8 bad_tag[16]; memcpy(bad_tag, tag, 16); bad_tag[0] ^= 1;
      info.pb_tag = bad_tag;
      memset(back, 0xA5, 16);
      CHECK(Decrypt(key, ct, 16, &info, nullptr, 0, back, 16, &res, 0) ==
                    0xC000A002u &&
                back[0] == 0xA5,
            "GCM tampered tag -> STATUS_AUTH_TAG_MISMATCH, no plaintext");
      info.pb_tag = tag;
      u8 bad_ct[16]; memcpy(bad_ct, ct, 16); bad_ct[15] ^= 1;
      CHECK(Decrypt(key, bad_ct, 16, &info, nullptr, 0, back, 16, &res,
                    0) == 0xC000A002u,
            "GCM tampered ciphertext fails");
      // Truncated 12-byte tag: encrypt + verify + tamper.
      info.cb_tag = 12;
      memset(tag, 0, 16);
      CHECK(Encrypt(key, zero_pt, 16, &info, nullptr, 0, ct, 16, &res,
                    0) == 0 &&
                hex_eq(tag, 12, "ab6e47d42cec13bdf53a67b2"),
            "GCM 12-byte tag");
      CHECK(Decrypt(key, ct, 16, &info, nullptr, 0, back, 16, &res, 0) ==
                0,
            "GCM 12-byte tag decrypt");
      tag[11] ^= 1;
      CHECK(Decrypt(key, ct, 16, &info, nullptr, 0, back, 16, &res, 0) ==
                0xC000A002u,
            "GCM tampered truncated tag fails");
      // Chained/partial calls named-fail; missing auth info invalid.
      info.cb_tag = 16; info.dw_flags = 1;
      CHECK(Encrypt(key, zero_pt, 16, &info, nullptr, 0, ct, 16, &res,
                    0) == 0xC00000BBu,
            "GCM chained call named NOT_SUPPORTED");
      info.dw_flags = 0;
      CHECK(Encrypt(key, zero_pt, 16, nullptr, nullptr, 0, ct, 16, &res,
                    0) == 0xC000000Du,
            "GCM without auth info invalid");
      DestroyKey(key);
    }
    // Vector 2: AES-128 with AAD (McGrew-Viega test case 4 shape).
    {
      u8 k[16], iv[12], pt[60], aad[20];
      unhex("feffe9928665731c6d6a8f9467308308", k);
      unhex("cafebabefacedbaddecaf888", iv);
      const u32 pt_len = unhex(
          "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
          "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39", pt);
      unhex("feedfacedeadbeeffeedfacedeadbeefabaddad2", aad);
      void* key = nullptr;
      CHECK(GenSymKey(alg, &key, nullptr, 0, k, 16, 0) == 0, "GCM AAD key");
      u8 ct[60] = {}, tag[16] = {};
      AuthInfo info{};
      info.cb_size = sizeof(info); info.dw_info_version = 1;
      info.pb_nonce = iv; info.cb_nonce = 12;
      info.pb_auth_data = aad; info.cb_auth_data = 20;
      info.pb_tag = tag; info.cb_tag = 16;
      CHECK(Encrypt(key, pt, pt_len, &info, nullptr, 0, ct, 60, &res, 0) ==
                    0 &&
                hex_eq(ct, pt_len,
                       "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e"
                       "2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0"
                       "aac973d58e091") &&
                hex_eq(tag, 16, "5bc94fbc3221a5db94fae95ae7121a47"),
            "AES-128-GCM AAD vector ct+tag");
      u8 back[60] = {};
      CHECK(Decrypt(key, ct, pt_len, &info, nullptr, 0, back, 60, &res,
                    0) == 0 &&
                memcmp(back, pt, pt_len) == 0,
            "AES-GCM AAD decrypt round-trip");
      aad[0] ^= 1;
      CHECK(Decrypt(key, ct, pt_len, &info, nullptr, 0, back, 60, &res,
                    0) == 0xC000A002u,
            "GCM tampered AAD fails");
      DestroyKey(key);
    }
    // Vector 3: AES-256, empty plaintext (GMAC tag only).
    {
      u8 zero_key[32] = {}, zero_iv[12] = {};
      void* key = nullptr;
      CHECK(GenSymKey(alg, &key, nullptr, 0, zero_key, 32, 0) == 0,
            "GCM AES-256 key");
      u8 tag[16] = {}, dummy = 0;
      AuthInfo info{};
      info.cb_size = sizeof(info); info.dw_info_version = 1;
      info.pb_nonce = zero_iv; info.cb_nonce = 12;
      info.pb_tag = tag; info.cb_tag = 16;
      CHECK(Encrypt(key, &dummy, 0, &info, nullptr, 0, &dummy, 0, &res,
                    0) == 0 &&
                hex_eq(tag, 16, "530f8afbc74536b9a963b4f1c4cb738b"),
            "AES-256-GCM empty-plaintext tag");
      CHECK(Decrypt(key, &dummy, 0, &info, nullptr, 0, &dummy, 0, &res,
                    0) == 0,
            "AES-256-GCM empty decrypt verifies");
      tag[15] ^= 1;
      CHECK(Decrypt(key, &dummy, 0, &info, nullptr, 0, &dummy, 0, &res,
                    0) == 0xC000A002u,
            "AES-256-GCM empty tampered tag fails");
      DestroyKey(key);
    }
    CloseAlg(alg, 0);
  }

  // ---- EC private keys: ECDH agreement + DeriveKey, ECDSA sign ----
  {
    typedef u32 (TRT_GUEST_ABI* pfn_Finalize)(void*, u32);
    typedef u32 (TRT_GUEST_ABI* pfn_SecretAgreement)(void*, void*, void**,
                                                     u32);
    typedef u32 (TRT_GUEST_ABI* pfn_DeriveKey)(void*, const u16*, void*,
                                               u8*, u32, u32*, u32);
    typedef u32 (TRT_GUEST_ABI* pfn_DestroySecret)(void*);
    typedef u32 (TRT_GUEST_ABI* pfn_EnumAlgs)(u32, u32*, void**, u32);
    typedef void (TRT_GUEST_ABI* pfn_FreeBuffer)(void*);
    auto Finalize = fn<pfn_Finalize>("bcrypt.dll", "BCryptFinalizeKeyPair");
    auto SecretAgreement =
        fn<pfn_SecretAgreement>("bcrypt.dll", "BCryptSecretAgreement");
    auto DeriveKey = fn<pfn_DeriveKey>("bcrypt.dll", "BCryptDeriveKey");
    auto DestroySecret =
        fn<pfn_DestroySecret>("bcrypt.dll", "BCryptDestroySecret");
    auto EnumAlgs = fn<pfn_EnumAlgs>("bcrypt.dll", "BCryptEnumAlgorithms");
    auto FreeBuffer = fn<pfn_FreeBuffer>("bcrypt.dll", "BCryptFreeBuffer");
    CHECK(Finalize && SecretAgreement && DeriveKey && DestroySecret &&
              EnumAlgs,
          "EC private-key exports resolve");
    auto unhex = [](const char* hex, u8* out) {
      auto nib = [](char c) {
        return c <= '9' ? c - '0' : c <= 'f' ? c - 'a' + 10 : c - 'A' + 10;
      };
      u32 n = 0;
      for (; hex[2 * n]; ++n)
        out[n] = (u8)((nib(hex[2 * n]) << 4) | nib(hex[2 * n + 1]));
      return n;
    };
    struct KdfBuffer { u32 cb; u32 type; const void* pv; };
    struct KdfDesc { u32 version; u32 count; const KdfBuffer* buffers; };

    // Enumeration truthfulness: secret-agreement ops list ECDH curves.
    {
      u32 count = 0; void* list = nullptr;
      CHECK(EnumAlgs(0x8 /*SECRET_AGREEMENT*/, &count, &list, 0) == 0 &&
                count == 3 && list,
            "EnumAlgorithms(secret agreement) = ECDH P-256/384/521");
      if (list && FreeBuffer) FreeBuffer(list);
    }

    // Known-answer ECDH P-256: private d=1 (pub = G), peer pub = 2G, so
    // the shared secret X is 2G.x; DeriveKey HASH/HMAC over it are
    // pinned to independently computed digests.
    {
      void* alg = nullptr;
      CHECK(OpenAlg(&alg, Wide("ECDH_P256"), nullptr, 0) == 0,
            "open ECDH_P256");
      u8 blob[8 + 96] = {};
      const u32 magic_priv = 0x324B4345u;  // ECK2
      memcpy(blob, &magic_priv, 4);
      const u32 cb = 32; memcpy(blob + 4, &cb, 4);
      unhex("6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c"
            "296", blob + 8);
      unhex("4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf"
            "51f5", blob + 8 + 32);
      blob[8 + 96 - 1] = 1;  // d = 1
      void* priv = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPRIVATEBLOB"), &priv, blob,
                          sizeof(blob), 0) == 0 && priv,
            "import ECDH private blob d=1");
      u8 peer[8 + 64] = {};
      const u32 magic_pub = 0x314B4345u;  // ECK1
      memcpy(peer, &magic_pub, 4); memcpy(peer + 4, &cb, 4);
      unhex("7cf27b188d034f7e8a52380304b51ac3c08969e277f21b35a60b48fc47669"
            "978", peer + 8);
      unhex("07775510db8ed040293d9ac69f7430dbba7dade63ce982299e04b79d22787"
            "3d1", peer + 8 + 32);
      void* pub = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPUBLICBLOB"), &pub, peer,
                          sizeof(peer), 0) == 0 && pub,
            "import ECDH public blob 2G");
      void* secret = nullptr;
      CHECK(SecretAgreement(priv, pub, &secret, 0) == 0 && secret,
            "ECDH secret agreement d=1 x 2G");
      u8 derived[32] = {}; u32 res = 0;
      CHECK(DeriveKey(secret, Wide("HASH"), nullptr, derived, 32, &res,
                      0) == 0 &&
                hex_eq(derived, 32,
                       "23775201799b2234a18e8071e409cec80d42632fe77534180afd"
                       "c533c9b76f81"),
            "DeriveKey HASH SHA256(shared X) vector");
      u8 hmac_key[20]; memset(hmac_key, 0x0B, 20);
      KdfBuffer bufs[2] = {{20, 3 /*KDF_HMAC_KEY*/, hmac_key},
                           {0, 0 /*KDF_HASH_ALGORITHM*/, nullptr}};
      // Wide temporaries die at end of full expression; keep one alive.
      Wide sha256_name("SHA256");
      bufs[1].pv = sha256_name.buf;
      KdfDesc desc{0, 2, bufs};
      CHECK(DeriveKey(secret, Wide("HMAC"), &desc, derived, 32, &res, 0) ==
                    0 &&
                hex_eq(derived, 32,
                       "be9575f3b504242b7ae65be9a1aa05a3af0ff3abd0468bdce856"
                       "4f9a0380e38e"),
            "DeriveKey HMAC vector");
      CHECK(DeriveKey(secret, Wide("TLS_PRF"), nullptr, derived, 32, &res,
                      0) == 0xC00000BBu,
            "DeriveKey TLS_PRF named NOT_SUPPORTED");
      CHECK(DeriveKey(secret, Wide("HASH"), nullptr, derived, 33, &res,
                      0) == 0xC000000Du,
            "DeriveKey beyond one digest refused");
      CHECK(DestroySecret(secret) == 0, "DestroySecret");
      CHECK(DestroySecret(secret) == 0xC0000008u,
            "double DestroySecret invalid handle");
      // Public-only key cannot agree; ECDH key cannot sign.
      void* bad_secret = (void*)1;
      CHECK(SecretAgreement(pub, pub, &bad_secret, 0) == 0xC00000BBu &&
                bad_secret == nullptr,
            "SecretAgreement public-only named NOT_SUPPORTED");
      u8 sig[64]; u32 sig_res = 0;
      u8 digest[32] = {};
      CHECK(SignHash(priv, nullptr, digest, 32, sig, 64, &sig_res, 0) ==
                0xC00000BBu,
            "ECDH SignHash named NOT_SUPPORTED");
      // Private blob export round-trips byte-for-byte.
      u8 exported[8 + 96] = {}; u32 exp_res = 0;
      CHECK(ExportKey(priv, nullptr, Wide("ECCPRIVATEBLOB"), exported,
                      sizeof(exported), &exp_res, 0) == 0 &&
                exp_res == sizeof(blob) &&
                memcmp(exported, blob, sizeof(blob)) == 0,
            "ECCPRIVATEBLOB export round-trip");
      CHECK(ExportKey(pub, nullptr, Wide("ECCPRIVATEBLOB"), exported,
                      sizeof(exported), &exp_res, 0) == 0xC00000BBu,
            "export private from public-only named NOT_SUPPORTED");
      // Mismatched / out-of-range private blobs are rejected.
      u8 bad[8 + 96]; memcpy(bad, blob, sizeof(bad));
      bad[8 + 96 - 1] = 2;  // d=2 but pub still G
      void* bad_key = (void*)1;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPRIVATEBLOB"), &bad_key,
                          bad, sizeof(bad), 0) == 0xC000000Du &&
                bad_key == nullptr,
            "private blob pub/d mismatch rejected");
      memcpy(bad, blob, sizeof(bad));
      memset(bad + 8 + 64, 0, 32);  // d=0
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPRIVATEBLOB"), &bad_key,
                          bad, sizeof(bad), 0) == 0xC000000Du,
            "private blob d=0 rejected");
      DestroyKey(priv); DestroyKey(pub); CloseAlg(alg, 0);
    }

    // Known-answer ECDH P-384: d=1 x 2G, HASH KDF pinned.
    {
      void* alg = nullptr;
      CHECK(OpenAlg(&alg, Wide("ECDH_P384"), nullptr, 0) == 0,
            "open ECDH_P384");
      u8 blob[8 + 144] = {};
      const u32 magic_priv = 0x344B4345u;  // ECK4
      memcpy(blob, &magic_priv, 4);
      const u32 cb = 48; memcpy(blob + 4, &cb, 4);
      unhex("aa87ca22be8b05378eb1c71ef320ad746e1d3b628ba79b9859f741e082542"
            "a385502f25dbf55296c3a545e3872760ab7", blob + 8);
      unhex("3617de4a96262c6f5d9e98bf9292dc29f8f41dbd289a147ce9da3113b5f0"
            "b8c00a60b1ce1d7e819d7a431d7c90ea0e5f", blob + 8 + 48);
      blob[8 + 144 - 1] = 1;
      void* priv = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPRIVATEBLOB"), &priv, blob,
                          sizeof(blob), 0) == 0 && priv,
            "import ECDH P-384 private d=1");
      u8 peer[8 + 96] = {};
      const u32 magic_pub = 0x334B4345u;  // ECK3
      memcpy(peer, &magic_pub, 4); memcpy(peer + 4, &cb, 4);
      unhex("08d999057ba3d2d969260045c55b97f089025959a6f434d651d207d19fb96"
            "e9e4fe0e86ebe0e64f85b96a9c75295df61", peer + 8);
      unhex("8e80f1fa5b1b3cedb7bfe8dffd6dba74b275d875bc6cc43e904e505f256a"
            "b4255ffd43e94d39e22d61501e700a940e80", peer + 8 + 48);
      void* pub = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPUBLICBLOB"), &pub, peer,
                          sizeof(peer), 0) == 0 && pub,
            "import ECDH P-384 public 2G");
      void* secret = nullptr;
      CHECK(SecretAgreement(priv, pub, &secret, 0) == 0 && secret,
            "ECDH P-384 agreement");
      u8 derived[32] = {}; u32 res = 0;
      CHECK(DeriveKey(secret, Wide("HASH"), nullptr, derived, 32, &res,
                      0) == 0 &&
                hex_eq(derived, 32,
                       "dcd0450bdd77be6fd640b942fa005876503577a05a940c875bd8"
                       "deae661d4351"),
            "ECDH P-384 DeriveKey HASH vector");
      DestroySecret(secret);
      DestroyKey(priv); DestroyKey(pub); CloseAlg(alg, 0);
    }

    // Generated ECDH pair: agreement is symmetric, exported public and
    // private blobs re-import to the same agreement.
    {
      void* alg = nullptr;
      CHECK(OpenAlg(&alg, Wide("ECDH_P256"), nullptr, 0) == 0,
            "open ECDH_P256 (gen)");
      void* a = nullptr; void* b = nullptr;
      CHECK(GenKeyPair(alg, &a, 256, 0) == 0 && a, "GenerateKeyPair ECDH A");
      CHECK(GenKeyPair(alg, &b, 255, 0) == 0xC000000Du,
            "GenerateKeyPair wrong length invalid");
      CHECK(GenKeyPair(alg, &b, 256, 0) == 0 && b, "GenerateKeyPair ECDH B");
      CHECK(Finalize(a, 0) == 0 && Finalize(b, 0) == 0, "FinalizeKeyPair");
      u8 pub_a[8 + 64] = {}, pub_b[8 + 64] = {}; u32 res = 0;
      CHECK(ExportKey(a, nullptr, Wide("ECCPUBLICBLOB"), pub_a,
                      sizeof(pub_a), &res, 0) == 0 &&
                ExportKey(b, nullptr, Wide("ECCPUBLICBLOB"), pub_b,
                          sizeof(pub_b), &res, 0) == 0 &&
                memcmp(pub_a, pub_b, sizeof(pub_a)) != 0,
            "generated ECDH publics differ");
      void* a_pub = nullptr; void* b_pub = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPUBLICBLOB"), &a_pub,
                          pub_a, sizeof(pub_a), 0) == 0 &&
                ImportKeyPair(alg, nullptr, Wide("ECCPUBLICBLOB"), &b_pub,
                              pub_b, sizeof(pub_b), 0) == 0,
            "re-import generated publics");
      void* s1 = nullptr; void* s2 = nullptr;
      CHECK(SecretAgreement(a, b_pub, &s1, 0) == 0 &&
                SecretAgreement(b, a_pub, &s2, 0) == 0,
            "generated ECDH agreements");
      u8 d1[32] = {}, d2[32] = {};
      CHECK(DeriveKey(s1, Wide("HASH"), nullptr, d1, 32, &res, 0) == 0 &&
                DeriveKey(s2, Wide("HASH"), nullptr, d2, 32, &res, 0) == 0 &&
                memcmp(d1, d2, 32) == 0,
            "ECDH agreement symmetric");
      DestroySecret(s1); DestroySecret(s2);
      DestroyKey(a); DestroyKey(b); DestroyKey(a_pub); DestroyKey(b_pub);
      CloseAlg(alg, 0);
    }

    // Generated ECDSA P-256: sign/verify round-trip, tamper fails;
    // imported ECS2 private (d=1) signs and verifies against G.
    {
      void* alg = nullptr;
      CHECK(OpenAlg(&alg, Wide("ECDSA_P256"), nullptr, 0) == 0,
            "open ECDSA_P256 (sign)");
      void* key = nullptr;
      CHECK(GenKeyPair(alg, &key, 256, 0) == 0 && key &&
                Finalize(key, 0) == 0,
            "Generate+Finalize ECDSA P-256");
      u8 digest[32];
      unhex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f200"
            "15ad", digest);  // SHA256("abc")
      u8 sig[64] = {}; u32 res = 0;
      CHECK(SignHash(key, nullptr, digest, 32, nullptr, 0, &res, 0) == 0 &&
                res == 64,
            "ECDSA SignHash size query");
      CHECK(SignHash(key, nullptr, digest, 32, sig, 64, &res, 0) == 0 &&
                res == 64,
            "ECDSA SignHash");
      u8 pub_blob[8 + 64] = {};
      CHECK(ExportKey(key, nullptr, Wide("ECCPUBLICBLOB"), pub_blob,
                      sizeof(pub_blob), &res, 0) == 0,
            "export generated ECDSA public");
      void* pub = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPUBLICBLOB"), &pub,
                          pub_blob, sizeof(pub_blob), 0) == 0 && pub,
            "re-import generated ECDSA public");
      CHECK(VerifySig(pub, nullptr, digest, 32, sig, 64, 0) == 0,
            "ECDSA generated signature verifies");
      u8 bad_sig[64]; memcpy(bad_sig, sig, 64); bad_sig[63] ^= 1;
      CHECK(VerifySig(pub, nullptr, digest, 32, bad_sig, 64, 0) ==
                0xC000A000u,
            "ECDSA tampered signature fails");
      u8 bad_digest[32]; memcpy(bad_digest, digest, 32); bad_digest[0] ^= 1;
      CHECK(VerifySig(pub, nullptr, bad_digest, 32, sig, 64, 0) ==
                0xC000A000u,
            "ECDSA signature over other digest fails");
      DestroyKey(key); DestroyKey(pub);
      // ECS2 (ECDSA family magic) private import, d=1.
      u8 blob[8 + 96] = {};
      const u32 magic_priv = 0x32534345u;  // ECS2
      memcpy(blob, &magic_priv, 4);
      const u32 cb = 32; memcpy(blob + 4, &cb, 4);
      unhex("6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c"
            "296", blob + 8);
      unhex("4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf"
            "51f5", blob + 8 + 32);
      blob[8 + 96 - 1] = 1;
      void* priv = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPRIVATEBLOB"), &priv, blob,
                          sizeof(blob), 0) == 0 && priv,
            "import ECDSA ECS2 private d=1");
      CHECK(SignHash(priv, nullptr, digest, 32, sig, 64, &res, 0) == 0,
            "ECDSA imported-private SignHash");
      u8 g_blob[8 + 64] = {};
      const u32 magic_pub = 0x31534345u;  // ECS1
      memcpy(g_blob, &magic_pub, 4); memcpy(g_blob + 4, &cb, 4);
      memcpy(g_blob + 8, blob + 8, 64);
      void* g_pub = nullptr;
      CHECK(ImportKeyPair(alg, nullptr, Wide("ECCPUBLICBLOB"), &g_pub,
                          g_blob, sizeof(g_blob), 0) == 0 && g_pub,
            "import ECDSA ECS1 public G");
      CHECK(VerifySig(g_pub, nullptr, digest, 32, sig, 64, 0) == 0,
            "ECDSA d=1 signature verifies against G");
      DestroyKey(priv); DestroyKey(g_pub); CloseAlg(alg, 0);
    }
  }

  printf("test_crypt: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
