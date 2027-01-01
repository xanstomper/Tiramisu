// tiramisu/src/trt/bridge_crypt32.h
// crypt32 + bcrypt + shared CSPRNG / hash engine for the guest (bridge_crypt32.cpp).
//
// The console has no certificate store. CertOpenSystemStore/CertOpenStore
// fail (ERROR_INVALID_PARAMETER-class, named log: no cert store on console),
// chain verbs fail honestly, the *Free* verbs succeed (freeing nothing is
// not a lie). UnityPlayer probes the cert surface at boot; an honest FALSE
// sends it down its no-cert path instead of dying at load.
// bcrypt.dll provides BCryptGenRandom and MD5/SHA-1/SHA-256/384/512 hashing backed
// by OS CSPRNG (/dev/urandom on Linux, rand_s on UWP) + pure-C digest impls.
#ifndef TIRAMISU_BRIDGE_CRYPT32_H
#define TIRAMISU_BRIDGE_CRYPT32_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register crypt32.dll as BUILTIN.
int trt_bridge_register_crypt32(void);
// Register bcrypt.dll as BUILTIN (also routes api-ms-win-security-basecrypt).
int trt_bridge_register_bcrypt(void);

// Retail DXBC container checksum of the bytes following the magic and digest.
void trt_dxbc_checksum(const u8* bytes, u32 size, u8 digest[16]);

// Shared CSPRNG + hash primitives reused by advapi32 (SystemFunction036 / CryptoAPI).
enum trt_hash_alg {
  TRT_HASH_NONE = 0,
  TRT_HASH_MD5 = 1,
  TRT_HASH_SHA1 = 2,
  TRT_HASH_SHA256 = 3,
  TRT_HASH_SHA384 = 4,
  TRT_HASH_SHA512 = 5,
};

struct trt_hash_ctx {
  u32 alg;
  u64 total_bytes;
  u32 state[8];    // MD5 / SHA-1 / SHA-256
  u64 state64[8];  // SHA-384 / SHA-512
  u8  buf[128];    // 128-byte blocks for SHA-384/512, 64 otherwise
  u32 buf_len;
};

void trt_csprng_fill(u8* out, u32 len);
u32 trt_hash_digest_len(u32 alg);
void trt_hash_init(trt_hash_ctx* ctx, u32 alg);
void trt_hash_update(trt_hash_ctx* ctx, const u8* data, u32 len);
void trt_hash_final(trt_hash_ctx* ctx, u8* out);

int TRT_GUEST_ABI trt_CryptImportKey(u64 provider, const u8* data, u32 size,
                                   u64 public_key, u32 flags, u64* key);
int TRT_GUEST_ABI trt_CryptEncrypt(u64 key, u64 hash, int final, u32 flags,
                                  u8* data, u32* size, u32 capacity);
int TRT_GUEST_ABI trt_CryptDecrypt(u64 key, u64 hash, int final, u32 flags,
                                  u8* data, u32* size);
int TRT_GUEST_ABI trt_CryptDestroyKey(u64 key);
int TRT_GUEST_ABI trt_CryptSetKeyParam(u64 key, u32 param, const u8* value,
                                       u32 flags);
int TRT_GUEST_ABI trt_CryptGetKeyParam(u64 key, u32 param, u8* value,
                                       u32* size, u32 flags);
void trt_crypto_keys_reset(void);

struct trt_crypt_blob {
  u32 size;
  const u8* bytes;
};

struct trt_crypt_public_key_info {
  const char* algorithm;
  struct trt_crypt_blob parameters;
  struct trt_crypt_blob public_key;
  u32 unused_bits;
};

int TRT_GUEST_ABI trt_CryptEncodeObject(u32 encoding, const char* type,
                                       const void* info, u8* encoded, u32* size);

#ifdef __cplusplus
}
#endif

#endif
