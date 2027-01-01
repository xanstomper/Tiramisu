// tiramisu/src/trt/bridge_crypt32.cpp
// crypt32 bridge. See bridge_crypt32.h.
//
// No certificate store on console. Open verbs fail with ERROR-class codes
// and name the reason; Free/Close verbs succeed (freeing nothing is not a
// lie). UnityPlayer probes the cert surface at boot and an honest FALSE
// sends it down the no-cert path.
#ifndef _CRT_RAND_S
#  define _CRT_RAND_S
#endif
#include "bridge_crypt32.h"
#include "thunk.h"
#include "trt.h"

extern "C" {
void* TRT_STDCALL trt_LocalAlloc(u32 flags, u64 bytes);
void* TRT_STDCALL trt_LocalFree(void* p);
}

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <iterator>
#include <mutex>
#include <new>
#include <vector>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#endif

extern "C" void TRT_STDCALL trt_SetLastError(u32 error);
extern "C" const trt_backend* trt_runtime_backend(void);

namespace {
[[maybe_unused]] constexpr u32 k_err_invalid_parameter = 87;
[[maybe_unused]] constexpr u32 k_err_no_data = 232;

namespace cryptlog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) cryptlog::line(s_)

static inline u32 rotl32(u32 x, u32 n) { return (x << n) | (x >> (32 - n)); }
static inline u32 rotr32(u32 x, u32 n) { return (x >> n) | (x << (32 - n)); }
static inline u32 load_le32(const u8* p) {
  return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static inline u32 load_be32(const u8* p) {
  return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}
static inline void store_le32(u8* p, u32 v) {
  p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static inline void store_be32(u8* p, u32 v) {
  p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v;
}

void md5_block(u32 s[4], const u8 blk[64]) {
  static const u32 k[64] = {
    0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
    0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
    0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
    0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
    0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
    0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
    0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
    0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
  };
  static const u32 r[64] = {
    7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
    4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
  };
  u32 w[16];
  for (int i = 0; i < 16; ++i) w[i] = load_le32(blk + i * 4);
  u32 a = s[0], b = s[1], c = s[2], d = s[3];
  for (int i = 0; i < 64; ++i) {
    u32 f = 0, g = 0;
    if (i < 16)      { f = (b & c) | ((~b) & d); g = (u32)i; }
    else if (i < 32) { f = (d & b) | ((~d) & c); g = (u32)((5 * i + 1) & 15); }
    else if (i < 48) { f = b ^ c ^ d;            g = (u32)((3 * i + 5) & 15); }
    else             { f = c ^ (b | (~d));       g = (u32)((7 * i) & 15); }
    const u32 tmp = d;
    d = c; c = b;
    b = b + rotl32(a + f + k[i] + w[g], r[i]);
    a = tmp;
  }
  s[0] += a; s[1] += b; s[2] += c; s[3] += d;
}

void sha1_block(u32 s[5], const u8 blk[64]) {
  u32 w[80];
  for (int i = 0; i < 16; ++i) w[i] = load_be32(blk + i * 4);
  for (int i = 16; i < 80; ++i) w[i] = rotl32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
  u32 a = s[0], b = s[1], c = s[2], d = s[3], e = s[4];
  for (int i = 0; i < 80; ++i) {
    u32 f = 0, k = 0;
    if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
    else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
    else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
    else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
    const u32 t = rotl32(a, 5) + f + e + k + w[i];
    e = d; d = c; c = rotl32(b, 30); b = a; a = t;
  }
  s[0] += a; s[1] += b; s[2] += c; s[3] += d; s[4] += e;
}

void sha256_block(u32 s[8], const u8 blk[64]) {
  static const u32 k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
  };
  u32 w[64];
  for (int i = 0; i < 16; ++i) w[i] = load_be32(blk + i * 4);
  for (int i = 16; i < 64; ++i) {
    const u32 s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
    const u32 s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
    w[i] = w[i-16] + s0 + w[i-7] + s1;
  }
  u32 a=s[0], b=s[1], c=s[2], d=s[3], e=s[4], f=s[5], g=s[6], h=s[7];
  for (int i = 0; i < 64; ++i) {
    const u32 S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    const u32 ch = (e & f) ^ ((~e) & g);
    const u32 t1 = h + S1 + ch + k[i] + w[i];
    const u32 S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    const u32 maj = (a & b) ^ (a & c) ^ (b & c);
    const u32 t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  s[0]+=a; s[1]+=b; s[2]+=c; s[3]+=d; s[4]+=e; s[5]+=f; s[6]+=g; s[7]+=h;
}

static inline u64 rotr64(u64 x, u32 n) { return (x >> n) | (x << (64 - n)); }
static inline u64 load_be64(const u8* p) {
  return ((u64)load_be32(p) << 32) | load_be32(p + 4);
}
static inline void store_be64(u8* p, u64 v) {
  store_be32(p, (u32)(v >> 32)); store_be32(p + 4, (u32)v);
}

// SHA-512 compression (FIPS 180-4); SHA-384 is the same core with its own
// IV and a truncated output.
void sha512_block(u64 s[8], const u8 blk[128]) {
  static const u64 k[80] = {
    0x428a2f98d728ae22ull,0x7137449123ef65cdull,0xb5c0fbcfec4d3b2full,0xe9b5dba58189dbbcull,
    0x3956c25bf348b538ull,0x59f111f1b605d019ull,0x923f82a4af194f9bull,0xab1c5ed5da6d8118ull,
    0xd807aa98a3030242ull,0x12835b0145706fbeull,0x243185be4ee4b28cull,0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full,0x80deb1fe3b1696b1ull,0x9bdc06a725c71235ull,0xc19bf174cf692694ull,
    0xe49b69c19ef14ad2ull,0xefbe4786384f25e3ull,0x0fc19dc68b8cd5b5ull,0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull,0x4a7484aa6ea6e483ull,0x5cb0a9dcbd41fbd4ull,0x76f988da831153b5ull,
    0x983e5152ee66dfabull,0xa831c66d2db43210ull,0xb00327c898fb213full,0xbf597fc7beef0ee4ull,
    0xc6e00bf33da88fc2ull,0xd5a79147930aa725ull,0x06ca6351e003826full,0x142929670a0e6e70ull,
    0x27b70a8546d22ffcull,0x2e1b21385c26c926ull,0x4d2c6dfc5ac42aedull,0x53380d139d95b3dfull,
    0x650a73548baf63deull,0x766a0abb3c77b2a8ull,0x81c2c92e47edaee6ull,0x92722c851482353bull,
    0xa2bfe8a14cf10364ull,0xa81a664bbc423001ull,0xc24b8b70d0f89791ull,0xc76c51a30654be30ull,
    0xd192e819d6ef5218ull,0xd69906245565a910ull,0xf40e35855771202aull,0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull,0x1e376c085141ab53ull,0x2748774cdf8eeb99ull,0x34b0bcb5e19b48a8ull,
    0x391c0cb3c5c95a63ull,0x4ed8aa4ae3418acbull,0x5b9cca4f7763e373ull,0x682e6ff3d6b2b8a3ull,
    0x748f82ee5defb2fcull,0x78a5636f43172f60ull,0x84c87814a1f0ab72ull,0x8cc702081a6439ecull,
    0x90befffa23631e28ull,0xa4506cebde82bde9ull,0xbef9a3f7b2c67915ull,0xc67178f2e372532bull,
    0xca273eceea26619cull,0xd186b8c721c0c207ull,0xeada7dd6cde0eb1eull,0xf57d4f7fee6ed178ull,
    0x06f067aa72176fbaull,0x0a637dc5a2c898a6ull,0x113f9804bef90daeull,0x1b710b35131c471bull,
    0x28db77f523047d84ull,0x32caab7b40c72493ull,0x3c9ebe0a15c9bebcull,0x431d67c49c100d4cull,
    0x4cc5d4becb3e42b6ull,0x597f299cfc657e2aull,0x5fcb6fab3ad6faecull,0x6c44198c4a475817ull
  };
  u64 w[80];
  for (int i = 0; i < 16; ++i) w[i] = load_be64(blk + i * 8);
  for (int i = 16; i < 80; ++i) {
    const u64 s0 = rotr64(w[i-15], 1) ^ rotr64(w[i-15], 8) ^ (w[i-15] >> 7);
    const u64 s1 = rotr64(w[i-2], 19) ^ rotr64(w[i-2], 61) ^ (w[i-2] >> 6);
    w[i] = w[i-16] + s0 + w[i-7] + s1;
  }
  u64 a=s[0], b=s[1], c=s[2], d=s[3], e=s[4], f=s[5], g=s[6], h=s[7];
  for (int i = 0; i < 80; ++i) {
    const u64 S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
    const u64 ch = (e & f) ^ ((~e) & g);
    const u64 t1 = h + S1 + ch + k[i] + w[i];
    const u64 S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
    const u64 maj = (a & b) ^ (a & c) ^ (b & c);
    const u64 t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  s[0]+=a; s[1]+=b; s[2]+=c; s[3]+=d; s[4]+=e; s[5]+=f; s[6]+=g; s[7]+=h;
}

u32 hash_block_len(u32 alg) {
  return (alg == TRT_HASH_SHA384 || alg == TRT_HASH_SHA512) ? 128 : 64;
}

void hash_block(trt_hash_ctx* ctx, const u8* blk) {
  if (ctx->alg == TRT_HASH_MD5) md5_block(ctx->state, blk);
  else if (ctx->alg == TRT_HASH_SHA1) sha1_block(ctx->state, blk);
  else if (ctx->alg == TRT_HASH_SHA256) sha256_block(ctx->state, blk);
  else if (ctx->alg == TRT_HASH_SHA384 || ctx->alg == TRT_HASH_SHA512)
    sha512_block(ctx->state64, blk);
}

constexpr u32 BCRYPT_ALG_RNG = 0xBC010001u;
constexpr u32 BCRYPT_ALG_SHA256 = 0xBC010002u;
constexpr u32 BCRYPT_ALG_SHA1 = 0xBC010003u;
constexpr u32 BCRYPT_ALG_MD5 = 0xBC010004u;
constexpr u32 BCRYPT_ALG_SHA384 = 0xBC010005u;
constexpr u32 BCRYPT_ALG_SHA512 = 0xBC010006u;

u32 alg_handle_to_hash(u32 h) {
  switch (h) {
    case BCRYPT_ALG_SHA256: return TRT_HASH_SHA256;
    case BCRYPT_ALG_SHA1:   return TRT_HASH_SHA1;
    case BCRYPT_ALG_MD5:    return TRT_HASH_MD5;
    case BCRYPT_ALG_SHA384: return TRT_HASH_SHA384;
    case BCRYPT_ALG_SHA512: return TRT_HASH_SHA512;
    default:                return TRT_HASH_NONE;
  }
}

bool utf16_ieq_ascii(const u16* w, const char* a) {
  if (!w || !a) return false;
  while (*w && *a) {
    u16 cw = *w;
    u16 ca = (u16)(u8)*a;
    if (cw >= 'a' && cw <= 'z') cw = (u16)(cw - 'a' + 'A');
    if (ca >= 'a' && ca <= 'z') ca = (u16)(ca - 'a' + 'A');
    if (cw != ca) return false;
    ++w; ++a;
  }
  return *w == 0 && *a == 0;
}

struct bcrypt_hash_slot {
  bool used;
  trt_hash_ctx ctx;
  bool hmac = false;
  u8 opad[128] = {};  // HMAC block: 128 for SHA-384/512, 64 otherwise
};
bcrypt_hash_slot g_bcrypt_hashes[64];

constexpr u32 crypto_bad_data = 0x80090005u;
constexpr u32 crypto_bad_key = 0x80090003u;
constexpr u32 crypto_bad_flags = 0x80090009u;
constexpr u32 crypto_bad_provider = 0x80090001u;  // NTE_BAD_UID
constexpr u32 crypto_bad_type = 0x8009000au;
constexpr u32 crypto_bad_hash = 0x80090002u;
[[maybe_unused]] constexpr u32 crypto_no_backend = 50;
constexpr u64 crypto_provider = 0xC4190001u;

int crypto_fail(u32 error) {
  trt_SetLastError(error);
  return 0;
}

struct rsa_public_blob {
  u32 bits, exponent;
  const u8* modulus;
};

bool read_rsa_blob(const u8* data, u32 size, rsa_public_blob& key) {
  if (size < 20 || data[0] != 6 || data[1] != 2 || data[2] || data[3] ||
      load_le32(data + 8) != 0x31415352u) return false;  // PUBLICKEYBLOB, RSA1
  const u32 alg = load_le32(data + 4);
  key = {load_le32(data + 12), load_le32(data + 16), data + 20};
  return (alg == 0xa400u || alg == 0x2400u) && key.bits >= 384 &&
         key.bits <= 16384 && key.bits % 8 == 0 && size - 20 >= key.bits / 8 &&
         key.exponent >= 3 && (key.exponent & 1);
}

using der_bytes = std::vector<u8>;

void der_field(der_bytes& dest, u8 tag, const u8* bytes, size_t size) {
  dest.push_back(tag);
  if (size < 128) {
    dest.push_back(static_cast<u8>(size));
  } else {
    u8 length[sizeof(size_t)];
    size_t n = 0;
    for (size_t value = size; value; value >>= 8)
      length[n++] = static_cast<u8>(value);
    dest.push_back(static_cast<u8>(0x80 | n));
    while (n) dest.push_back(length[--n]);
  }
  if (size) dest.insert(dest.end(), bytes, bytes + size);
}

void der_field(der_bytes& dest, u8 tag, const der_bytes& bytes) {
  der_field(dest, tag, bytes.data(), bytes.size());
}

void der_base128(der_bytes& dest, u64 value) {
  u8 groups[10];
  unsigned n = 0;
  do {
    groups[n++] = static_cast<u8>(value & 0x7f);
    value >>= 7;
  } while (value);
  while (n > 1) dest.push_back(groups[--n] | 0x80);
  dest.push_back(groups[0]);
}

bool der_oid(const char* text, der_bytes& bytes) {
  if (!text) return false;
  u64 first = 0;
  unsigned part = 0;
  for (const char* cursor = text; ; ++part) {
    if (*cursor < '0' || *cursor > '9') return false;
    u64 value = 0;
    do {
      const unsigned digit = *cursor++ - '0';
      if (value > (UINT64_MAX - digit) / 10 || cursor - text > 256) return false;
      value = value * 10 + digit;
    } while (*cursor >= '0' && *cursor <= '9');
    if (part == 0) {
      if (value > 2) return false;
      first = value;
    } else if (part == 1) {
      if ((first != 2 && value > 39) || value > UINT64_MAX - first * 40)
        return false;
      der_base128(bytes, first * 40 + value);
    } else {
      der_base128(bytes, value);
    }
    if (*cursor == '\0') return part >= 1;
    if (*cursor++ != '.') return false;
  }
}

void der_rsa_integer(der_bytes& dest, const u8* little_endian, size_t size) {
  while (size > 1 && little_endian[size - 1] == 0) --size;
  der_bytes bytes;
  if (little_endian[size - 1] & 0x80) bytes.push_back(0);
  bytes.insert(bytes.end(), std::make_reverse_iterator(little_endian + size),
               std::make_reverse_iterator(little_endian));
  der_field(dest, 0x02, bytes);
}

bool valid_der_blob(const trt_crypt_blob& blob) {
  return blob.size <= 16 * 1024 * 1024 && (blob.bytes || !blob.size);
}

// The CryptoAPI key object is kept on every platform: the offline gate
// exercises CryptSetKeyParam/GetKeyParam and the AES-CBC vector with the
// software AES below, while the console keeps the raw key material so the
// IV and key length can be reported back before/after BCrypt owns the key.
struct legacy_key {
#ifdef _WIN32
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_KEY_HANDLE key = nullptr;
#endif
  u64 handle = 0;
  u32 rsa_bytes = 0;            // RSA modulus bytes (0 for AES)
  u32 aes_bytes = 0;            // AES key bytes (0 for RSA)
  u32 key_bits = 0;             // AES key bits (128/192/256)
  bool is_rsa = false;
  std::vector<u8> aes_key;      // raw AES key bytes (offline CBC + KP_KEYLEN)
  std::array<u8, 16> iv{};

  void reset() {
#ifdef _WIN32
    if (key) ::BCryptDestroyKey(key);
    if (algorithm) ::BCryptCloseAlgorithmProvider(algorithm, 0);
#endif
    *this = {};
  }
};

std::mutex g_legacy_key_mutex;
std::array<legacy_key, 64> g_legacy_keys;
u64 g_next_legacy_key = 0xC7000001u;

legacy_key* find_legacy_key(u64 handle) {
  if (!handle) return nullptr;
  const auto it = std::find_if(g_legacy_keys.begin(), g_legacy_keys.end(),
      [handle](const legacy_key& key) { return key.handle == handle; });
  return it == g_legacy_keys.end() ? nullptr : &*it;
}

#ifdef _WIN32
bool import_rsa(legacy_key& slot, const rsa_public_blob& key) {
  u8 exponent[4];
  store_be32(exponent, key.exponent);
  const u8* start = exponent;
  while (!*start) ++start;
  const auto exponent_bytes = static_cast<u32>(exponent + 4 - start);
  const u32 modulus_bytes = key.bits / 8;
  BCRYPT_RSAKEY_BLOB header{BCRYPT_RSAPUBLIC_MAGIC, key.bits, exponent_bytes,
                            modulus_bytes, 0, 0};
  std::array<u8, sizeof(header) + 4 + 2048> blob{};
  memcpy(blob.data(), &header, sizeof(header));
  memcpy(blob.data() + sizeof(header), start, exponent_bytes);
  std::reverse_copy(key.modulus, key.modulus + modulus_bytes,
                    blob.data() + sizeof(header) + exponent_bytes);
  if (::BCryptOpenAlgorithmProvider(&slot.algorithm, BCRYPT_RSA_ALGORITHM, nullptr, 0) < 0 ||
      ::BCryptImportKeyPair(slot.algorithm, nullptr, BCRYPT_RSAPUBLIC_BLOB, &slot.key,
          blob.data(), sizeof(header) + exponent_bytes + modulus_bytes, 0) < 0) return false;
  slot.rsa_bytes = modulus_bytes;
  return true;
}

bool import_aes(legacy_key& slot, const u8* key, u32 size) {
  // CNG owns the key object and its lifetime. Keep the algorithm provider
  // open until the corresponding synthetic CryptoAPI key is destroyed.
  WCHAR mode[] = BCRYPT_CHAIN_MODE_CBC;
  return ::BCryptOpenAlgorithmProvider(&slot.algorithm, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0 &&
      ::BCryptSetProperty(slot.algorithm, BCRYPT_CHAINING_MODE,
                         reinterpret_cast<PUCHAR>(mode), sizeof(mode), 0) >= 0 &&
      ::BCryptGenerateSymmetricKey(slot.algorithm, &slot.key, nullptr, 0,
                                  const_cast<u8*>(key), size, 0) >= 0;
}
#endif

// ---- Software AES (FIPS-197), self-contained ---------------------------
// The gate links no OpenSSL and the console exposes no usable CNG to the
// guest bridge, so BCrypt symmetric keys and DPAPI use this. S-boxes are
// generated from the GF(2^8) inverse + affine transform rather than typed
// as tables.
u8 aes_gf_mul(u8 a, u8 b) {
  u8 r = 0;
  while (b) {
    if (b & 1) r ^= a;
    const u8 hi = a & 0x80;
    a = (u8)(a << 1);
    if (hi) a ^= 0x1B;
    b = (u8)(b >> 1);
  }
  return r;
}
struct aes_tables {
  u8 sbox[256];
  u8 inv[256];
  aes_tables() {
    for (int i = 0; i < 256; ++i) {
      u8 x = 0;
      if (i) {
        // inverse = i^254
        u8 result = 1, base = (u8)i;
        int e = 254;
        while (e) {
          if (e & 1) result = aes_gf_mul(result, base);
          base = aes_gf_mul(base, base);
          e >>= 1;
        }
        x = result;
      }
      u8 s = x;
      for (int k = 0; k < 4; ++k) {
        x = (u8)((x << 1) | (x >> 7));
        s ^= x;
      }
      s ^= 0x63;
      sbox[i] = s;
      inv[s] = (u8)i;
    }
  }
};
const aes_tables& aes_tab() {
  static const aes_tables t;
  return t;
}
struct aes_key {
  u8 round[15][16];
  int rounds = 0;
  bool ok = false;
};
aes_key aes_expand(const u8* key, u32 len) {
  aes_key k;
  if (!key || (len != 16 && len != 24 && len != 32)) return k;
  const int nk = (int)len / 4;
  k.rounds = nk + 6;
  u8 w[240];
  memcpy(w, key, len);
  u8 rcon = 1;
  const aes_tables& t = aes_tab();
  for (int i = nk; i < 4 * (k.rounds + 1); ++i) {
    u8 tmp[4] = {w[(i - 1) * 4], w[(i - 1) * 4 + 1], w[(i - 1) * 4 + 2],
                 w[(i - 1) * 4 + 3]};
    if (i % nk == 0) {
      const u8 a = tmp[0];
      tmp[0] = (u8)(t.sbox[tmp[1]] ^ rcon);
      tmp[1] = t.sbox[tmp[2]];
      tmp[2] = t.sbox[tmp[3]];
      tmp[3] = t.sbox[a];
      rcon = aes_gf_mul(rcon, 2);
    } else if (nk > 6 && i % nk == 4) {
      for (u8& b : tmp) b = t.sbox[b];
    }
    for (int j = 0; j < 4; ++j)
      w[i * 4 + j] = (u8)(w[(i - nk) * 4 + j] ^ tmp[j]);
  }
  for (int r = 0; r <= k.rounds; ++r)
    memcpy(k.round[r], w + r * 16, 16);
  k.ok = true;
  return k;
}
void aes_add_round(u8 s[16], const u8 rk[16]) {
  for (int i = 0; i < 16; ++i) s[i] ^= rk[i];
}
void aes_shift_rows(u8 s[16], bool inverse) {
  u8 o[16];
  memcpy(o, s, 16);
  // State is column-major: s[col*4+row].
  for (int row = 0; row < 4; ++row)
    for (int col = 0; col < 4; ++col) {
      const int src = inverse ? (col - row + 4) % 4 : (col + row) % 4;
      s[col * 4 + row] = o[src * 4 + row];
    }
}
void aes_mix_columns(u8 s[16], bool inverse) {
  for (int c = 0; c < 4; ++c) {
    u8* a = s + c * 4;
    const u8 x[4] = {a[0], a[1], a[2], a[3]};
    if (!inverse) {
      a[0] = (u8)(aes_gf_mul(x[0], 2) ^ aes_gf_mul(x[1], 3) ^ x[2] ^ x[3]);
      a[1] = (u8)(x[0] ^ aes_gf_mul(x[1], 2) ^ aes_gf_mul(x[2], 3) ^ x[3]);
      a[2] = (u8)(x[0] ^ x[1] ^ aes_gf_mul(x[2], 2) ^ aes_gf_mul(x[3], 3));
      a[3] = (u8)(aes_gf_mul(x[0], 3) ^ x[1] ^ x[2] ^ aes_gf_mul(x[3], 2));
    } else {
      a[0] = (u8)(aes_gf_mul(x[0], 14) ^ aes_gf_mul(x[1], 11) ^
                  aes_gf_mul(x[2], 13) ^ aes_gf_mul(x[3], 9));
      a[1] = (u8)(aes_gf_mul(x[0], 9) ^ aes_gf_mul(x[1], 14) ^
                  aes_gf_mul(x[2], 11) ^ aes_gf_mul(x[3], 13));
      a[2] = (u8)(aes_gf_mul(x[0], 13) ^ aes_gf_mul(x[1], 9) ^
                  aes_gf_mul(x[2], 14) ^ aes_gf_mul(x[3], 11));
      a[3] = (u8)(aes_gf_mul(x[0], 11) ^ aes_gf_mul(x[1], 13) ^
                  aes_gf_mul(x[2], 9) ^ aes_gf_mul(x[3], 14));
    }
  }
}
void aes_encrypt_block(const aes_key& k, const u8 in[16], u8 out[16]) {
  u8 s[16];
  memcpy(s, in, 16);
  const aes_tables& t = aes_tab();
  aes_add_round(s, k.round[0]);
  for (int r = 1; r <= k.rounds; ++r) {
    for (u8& b : s) b = t.sbox[b];
    aes_shift_rows(s, false);
    if (r < k.rounds) aes_mix_columns(s, false);
    aes_add_round(s, k.round[r]);
  }
  memcpy(out, s, 16);
}
void aes_decrypt_block(const aes_key& k, const u8 in[16], u8 out[16]) {
  u8 s[16];
  memcpy(s, in, 16);
  const aes_tables& t = aes_tab();
  aes_add_round(s, k.round[k.rounds]);
  for (int r = k.rounds - 1; r >= 0; --r) {
    aes_shift_rows(s, true);
    for (u8& b : s) b = t.inv[b];
    aes_add_round(s, k.round[r]);
    if (r > 0) aes_mix_columns(s, true);
  }
  memcpy(out, s, 16);
}

// HMAC over the shared hash engine (block 128 for SHA-384/512, else 64).
bool hmac_hash(u32 alg, const u8* key, u32 key_len, const u8* data,
               u32 data_len, u8* out) {
  const u32 hlen = trt_hash_digest_len(alg);
  if (!hlen || !out || (!key && key_len) || (!data && data_len)) return false;
  const u32 blen = hash_block_len(alg);
  u8 k[128] = {};
  if (key_len > blen) {
    trt_hash_ctx c;
    trt_hash_init(&c, alg);
    trt_hash_update(&c, key, key_len);
    trt_hash_final(&c, k);
  } else if (key_len) {
    memcpy(k, key, key_len);
  }
  u8 pad[128];
  trt_hash_ctx c;
  for (u32 i = 0; i < blen; ++i) pad[i] = (u8)(k[i] ^ 0x36);
  trt_hash_init(&c, alg);
  trt_hash_update(&c, pad, blen);
  if (data_len) trt_hash_update(&c, data, data_len);
  u8 inner[64];
  trt_hash_final(&c, inner);
  for (u32 i = 0; i < blen; ++i) pad[i] = (u8)(k[i] ^ 0x5C);
  trt_hash_init(&c, alg);
  trt_hash_update(&c, pad, blen);
  trt_hash_update(&c, inner, hlen);
  trt_hash_final(&c, out);
  return true;
}

constexpr u32 k_bcrypt_alg_magic = 0xBC414C47u;
constexpr u32 k_bcrypt_key_magic = 0xBC4B4559u;
struct bcrypt_alg_obj {
  u32 magic = k_bcrypt_alg_magic;
  std::string name;       // "AES" / "SHA256" ...
  std::string mode = "ChainingModeCBC";
  u32 hash_alg = 0;
  bool hmac = false;
};
struct bcrypt_key_obj {
  u32 magic = k_bcrypt_key_magic;
  std::vector<u8> key;  // AES secret (empty for asymmetric public keys)
  std::string mode = "ChainingModeCBC";
  // RSA keys are public-only (no RSA private material is held, so RSA
  // SignHash/Decrypt stay named STATUS_NOT_SUPPORTED). EC keys may hold
  // a real private scalar (generated via the CSPRNG or imported from an
  // ECCPRIVATEBLOB): ECDSA SignHash and ECDH SecretAgreement run on it.
  std::string alg_name = "AES";  // AES / RSA / ECDSA_P256 / ECDH_P256 ...
  std::vector<u8> modulus;       // RSA, big-endian
  std::vector<u8> exponent;      // RSA, big-endian
  std::vector<u8> ec_x, ec_y;    // EC point, big-endian, cbKey each
  std::vector<u8> ec_d;          // EC private scalar, big-endian (or empty)
  bool ec_finalized = true;      // false between GenerateKeyPair/Finalize
  u32 key_bits = 0;
};
constexpr u32 k_bcrypt_secret_magic = 0xBC534543u;
struct bcrypt_secret_obj {
  u32 magic = k_bcrypt_secret_magic;
  std::vector<u8> secret;  // ECDH shared secret (X coordinate, big-endian)
};
bcrypt_secret_obj* bcrypt_secret_from(void* p) {
  if (!p || (uintptr_t)p < 0x10000u) return nullptr;
  auto* sec = (bcrypt_secret_obj*)p;
  return sec->magic == k_bcrypt_secret_magic ? sec : nullptr;
}
bcrypt_alg_obj* bcrypt_alg_from(void* p) {
  if (!p || (uintptr_t)p < 0x10000u ||
      ((uintptr_t)p <= 0xFFFFFFFFu && (((uintptr_t)p >> 16) == 0xBC01u || ((uintptr_t)p >> 16) == 0xBC02u)))
    return nullptr;
  auto* a = (bcrypt_alg_obj*)p;
  return a->magic == k_bcrypt_alg_magic ? a : nullptr;
}
// Defined after the bignum section; key is a bcrypt_key_obj*.
u32 bcrypt_rsa_encrypt(void* key, const u8* in, u32 cb_in, void* padding,
                       u8* out, u32 cb_out, u32* cb_res, u32 flags);
bcrypt_key_obj* bcrypt_key_from(void* p) {
  if (!p || (uintptr_t)p < 0x10000u) return nullptr;
  auto* k = (bcrypt_key_obj*)p;
  return k->magic == k_bcrypt_key_magic ? k : nullptr;
}


}  // namespace

extern "C" {

int TRT_GUEST_ABI trt_CryptImportKey(u64 provider, const u8* data, u32 size,
                                   u64 public_key, u32 flags, u64* key) {
  if (!key) return crypto_fail(k_err_invalid_parameter);
  *key = 0;
  if (provider != crypto_provider) return crypto_fail(crypto_bad_provider);
  if (flags & ~1u) return crypto_fail(crypto_bad_flags);  // CRYPT_EXPORTABLE
  if (public_key) return crypto_fail(crypto_bad_key);   // wrapped key blobs need a CSP
  if (!data || size < 8) return crypto_fail(crypto_bad_data);
  const bool rsa = data[0] == 6;
  rsa_public_blob public_blob{};
  u32 aes_bytes = 0;
  if (rsa) {
    if (!read_rsa_blob(data, size, public_blob)) return crypto_fail(crypto_bad_data);
  } else if (data[0] == 8) {  // PLAINTEXTKEYBLOB
    if (size < 12 || data[1] != 2 || data[2] || data[3]) return crypto_fail(crypto_bad_data);
    switch (load_le32(data + 4)) {
      case 0x660e: aes_bytes = 16; break;
      case 0x660f: aes_bytes = 24; break;
      case 0x6610: aes_bytes = 32; break;
      default: return crypto_fail(0x80090008u);  // NTE_BAD_ALGID
    }
    if (size != 12 + aes_bytes || load_le32(data + 8) != aes_bytes)
      return crypto_fail(crypto_bad_data);
  } else {
    return crypto_fail(crypto_bad_type);
  }
  std::lock_guard lock(g_legacy_key_mutex);
  const auto slot = std::find_if(g_legacy_keys.begin(), g_legacy_keys.end(),
      [](const legacy_key& entry) { return entry.handle == 0; });
  if (slot == g_legacy_keys.end() || g_next_legacy_key > 0xC7ffffffu) return crypto_fail(8);
  bool ok = true;
  if (rsa) {
    slot->is_rsa = true;
    slot->rsa_bytes = public_blob.bits / 8;
#ifdef _WIN32
    ok = import_rsa(*slot, public_blob);
#endif
  } else {
    slot->aes_bytes = aes_bytes;
    slot->key_bits = aes_bytes * 8;
    slot->aes_key.assign(data + 12, data + 12 + aes_bytes);
#ifdef _WIN32
    ok = import_aes(*slot, data + 12, aes_bytes);
#endif
  }
  if (!ok) {
    slot->reset();
    return crypto_fail(crypto_bad_data);
  }
  slot->handle = g_next_legacy_key++;
  *key = slot->handle;
  return 1;
}

// CryptoAPI key parameters. Only the two the AES-CBC path needs are
// honoured (KP_IV and KP_MODE=CBC); anything else fails visibly with
// NTE_BAD_TYPE instead of silently pretending to apply it.
int TRT_GUEST_ABI trt_CryptSetKeyParam(u64 hKey, u32 param, const u8* value,
                                       u32 flags) {
  if (!value) return crypto_fail(k_err_invalid_parameter);
  if (flags) return crypto_fail(crypto_bad_flags);
  std::lock_guard lock(g_legacy_key_mutex);
  auto* key = find_legacy_key(hKey);
  if (!key) return crypto_fail(crypto_bad_key);
  switch (param) {
    case 1: {  // KP_IV
      if (key->is_rsa) return crypto_fail(crypto_bad_type);
      memcpy(key->iv.data(), value, key->iv.size());
      return 1;
    }
    case 4: {  // KP_MODE: DWORD; only CRYPT_MODE_CBC (1) is implemented
      u32 mode = 0;
      memcpy(&mode, value, sizeof(mode));
      return mode == 1u ? 1 : crypto_fail(crypto_bad_type);
    }
    default:
      return crypto_fail(crypto_bad_type);
  }
}

int TRT_GUEST_ABI trt_CryptGetKeyParam(u64 hKey, u32 param, u8* value,
                                       u32* size, u32 flags) {
  if (!size) return crypto_fail(k_err_invalid_parameter);
  if (flags) return crypto_fail(crypto_bad_flags);
  std::lock_guard lock(g_legacy_key_mutex);
  auto* key = find_legacy_key(hKey);
  if (!key) return crypto_fail(crypto_bad_key);
  const auto write_blob = [&](const void* src, u32 n) -> int {
    if (!value) { *size = n; return 1; }
    if (*size < n) { *size = n; return crypto_fail(234); }
    memcpy(value, src, n);
    *size = n;
    return 1;
  };
  switch (param) {
    case 1: {  // KP_IV
      if (key->is_rsa) return crypto_fail(crypto_bad_type);
      return write_blob(key->iv.data(), (u32)key->iv.size());
    }
    case 4: {  // KP_MODE
      const u32 mode = 1u;  // CRYPT_MODE_CBC
      return write_blob(&mode, sizeof(mode));
    }
    case 7: {  // KP_ALGID
      const u32 alg = key->is_rsa
          ? 0xa400u  // CALG_RSA_KEYX
          : 0x660eu + (key->key_bits / 8 - 16u) / 8u;
      return write_blob(&alg, sizeof(alg));
    }
    case 8: {  // KP_BLOCKLEN
      const u32 block = key->is_rsa ? 0u : 16u;
      return write_blob(&block, sizeof(block));
    }
    case 9:    // KP_KEYLEN
    case 19: { // KP_EFFECTIVE_KEYLEN
      return write_blob(&key->key_bits, sizeof(key->key_bits));
    }
    default:
      return crypto_fail(crypto_bad_type);
  }
}

int TRT_GUEST_ABI trt_CryptEncrypt(u64 handle, u64 hash, int final, u32 flags,
                                  u8* data, u32* size, u32 capacity) {
  if (!size) return crypto_fail(k_err_invalid_parameter);
  if (hash) return crypto_fail(crypto_bad_hash);
  std::lock_guard lock(g_legacy_key_mutex);
  auto* key = find_legacy_key(handle);
  if (!key) return crypto_fail(crypto_bad_key);
  const u32 in = *size;
  u32 required;
  u32 written = 0;
  if (key->is_rsa) {
    if (flags & ~0x40u) return crypto_fail(crypto_bad_flags);  // CRYPT_OAEP
    required = key->rsa_bytes;
    const u32 overhead = flags ? 42 : 11;
    if (!final || required < overhead || in > required - overhead)
      return crypto_fail(crypto_bad_data);
    if (!data || capacity < required) {
      *size = required;
      return data ? crypto_fail(234) : 1;
    }
#ifdef _WIN32
    std::array<u8, 2048> cipher{};
    BCRYPT_OAEP_PADDING_INFO oaep{BCRYPT_SHA1_ALGORITHM, nullptr, 0};
    if (::BCryptEncrypt(key->key, data, in, flags ? &oaep : nullptr, nullptr, 0,
         cipher.data(), required, &written, flags ? BCRYPT_PAD_OAEP : BCRYPT_PAD_PKCS1) < 0)
      return crypto_fail(crypto_bad_data);
    // CryptoAPI represents RSA ciphertext in little-endian order.
    std::reverse_copy(cipher.data(), cipher.data() + written, data);
#else
    return crypto_fail(crypto_no_backend);
#endif
  } else {
    if (flags) return crypto_fail(crypto_bad_flags);
    if ((!final && in % 16) || (final && in > UINT32_MAX - 16))
      return crypto_fail(crypto_bad_data);
    required = final ? in - in % 16 + 16 : in;
    if (!data || capacity < required) {
      *size = required;
      return data ? crypto_fail(234) : 1;
    }
    if (!required) return 1;
    auto iv = key->iv;
#ifdef _WIN32
    ULONG bc_written = 0;
    if (::BCryptEncrypt(key->key, data, in, nullptr, iv.data(), sizeof(iv),
                        data, capacity, &bc_written, final ? BCRYPT_BLOCK_PADDING : 0) < 0)
      return crypto_fail(crypto_bad_data);
    written = bc_written;
    if (final) key->iv.fill(0);
    else memcpy(key->iv.data(), data + written - key->iv.size(), key->iv.size());
#else
    const aes_key ek = aes_expand(key->aes_key.data(), key->aes_bytes);
    if (final) {
      const u8 p = (u8)(required - in);
      memset(data + in, p, p);
    }
    for (u32 off = 0; off < required; off += 16) {
      u8 block[16], out[16];
      for (int i = 0; i < 16; ++i) block[i] = (u8)(data[off + i] ^ iv[i]);
      aes_encrypt_block(ek, block, out);
      memcpy(iv.data(), out, 16);
      memcpy(data + off, out, 16);
    }
    written = required;
    if (final) key->iv.fill(0);
    else key->iv = iv;
#endif
  }
  *size = written;
  return 1;
}

int TRT_GUEST_ABI trt_CryptDecrypt(u64 handle, u64 hash, int final, u32 flags,
                                  u8* data, u32* size) {
  if (!size || !data) return crypto_fail(k_err_invalid_parameter);
  if (hash) return crypto_fail(crypto_bad_hash);
  if (flags) return crypto_fail(crypto_bad_flags);
  std::lock_guard lock(g_legacy_key_mutex);
  auto* key = find_legacy_key(handle);
  if (!key || key->is_rsa) return crypto_fail(crypto_bad_key);
  if (*size % 16 || (final && !*size)) return crypto_fail(crypto_bad_data);
  if (!*size) return 1;
  auto iv = key->iv;
  std::array<u8, 16> next_iv;
  memcpy(next_iv.data(), data + *size - next_iv.size(), next_iv.size());
  u32 written = 0;
#ifdef _WIN32
  ULONG bc_written = 0;
  if (::BCryptDecrypt(key->key, data, *size, nullptr, iv.data(), sizeof(iv),
                      data, *size, &bc_written, final ? BCRYPT_BLOCK_PADDING : 0) < 0)
    return crypto_fail(crypto_bad_data);
  written = bc_written;
#else
  const aes_key ek = aes_expand(key->aes_key.data(), key->aes_bytes);
  for (u32 off = 0; off < *size; off += 16) {
    u8 block[16], out[16];
    memcpy(block, data + off, 16);
    aes_decrypt_block(ek, block, out);
    for (int i = 0; i < 16; ++i) out[i] ^= iv[i];
    memcpy(iv.data(), block, 16);
    memcpy(data + off, out, 16);
  }
  written = *size;
  if (final) {
    const u32 p = data[*size - 1];
    if (p == 0 || p > 16 || p > *size) return crypto_fail(crypto_bad_data);
    for (u32 i = *size - p; i < *size; ++i)
      if (data[i] != p) return crypto_fail(crypto_bad_data);
    written = *size - p;
  }
#endif
  if (final) key->iv.fill(0);
  else key->iv = next_iv;
  *size = written;
  return 1;
}

int TRT_GUEST_ABI trt_CryptDestroyKey(u64 handle) {
  std::lock_guard lock(g_legacy_key_mutex);
  if (auto* key = find_legacy_key(handle)) {
    key->reset();
    return 1;
  }
  return crypto_fail(crypto_bad_key);
}

void trt_crypto_keys_reset(void) {
  std::lock_guard lock(g_legacy_key_mutex);
  for (auto& key : g_legacy_keys) key.reset();
}

int TRT_GUEST_ABI trt_CryptEncodeObject(u32 encoding, const char* type,
                                      const void* info, u8* encoded, u32* size) {
  if (!(encoding & 1u) || !type || !info || !size)
    return crypto_fail(k_err_invalid_parameter);
  try {
    der_bytes bytes;
    switch (reinterpret_cast<uintptr_t>(type)) {
      case 8: {  // X509_PUBLIC_KEY_INFO
        const auto& key = *static_cast<const trt_crypt_public_key_info*>(info);
        if (!valid_der_blob(key.parameters) || !valid_der_blob(key.public_key) ||
            key.unused_bits > 7 || (!key.public_key.size && key.unused_bits))
          return crypto_fail(k_err_invalid_parameter);
        der_bytes oid, algorithm, sequence, bits;
        if (!der_oid(key.algorithm, oid)) return crypto_fail(k_err_invalid_parameter);
        der_field(algorithm, 0x06, oid);
        if (key.parameters.size)
          algorithm.insert(algorithm.end(), key.parameters.bytes,
                           key.parameters.bytes + key.parameters.size);
        der_field(sequence, 0x30, algorithm);
        bits.push_back(static_cast<u8>(key.unused_bits));
        if (key.public_key.size) {
          bits.insert(bits.end(), key.public_key.bytes, key.public_key.bytes + key.public_key.size);
          bits.back() &= static_cast<u8>(0xffu << key.unused_bits);
        }
        der_field(sequence, 0x03, bits);
        der_field(bytes, 0x30, sequence);
        break;
      }
      case 19: {  // RSA_CSP_PUBLICKEYBLOB
        const auto* blob = static_cast<const u8*>(info);
        const u32 bits = load_le32(blob + 12);
        rsa_public_blob key{};
        if (bits > 16384 || !read_rsa_blob(blob, 20 + bits / 8, key))
          return crypto_fail(crypto_bad_data);
        u8 exponent[4];
        store_le32(exponent, key.exponent);
        der_bytes sequence;
        der_rsa_integer(sequence, key.modulus, key.bits / 8);
        der_rsa_integer(sequence, exponent, sizeof(exponent));
        der_field(bytes, 0x30, sequence);
        break;
      }
      case 25: {  // X509_OCTET_STRING
        const auto& blob = *static_cast<const trt_crypt_blob*>(info);
        if (!valid_der_blob(blob)) return crypto_fail(k_err_invalid_parameter);
        der_field(bytes, 0x04, blob.bytes, blob.size);
        break;
      }
      default:
        return crypto_fail(0x80092004u);  // CRYPT_E_NOT_FOUND
    }
    const u32 capacity = encoded ? *size : 0;
    *size = static_cast<u32>(bytes.size());
    if (!encoded) return 1;
    if (capacity < *size) return crypto_fail(234);
    memcpy(encoded, bytes.data(), *size);
    return 1;
  } catch (const std::bad_alloc&) {
    return crypto_fail(8);
  }
}

// DXBC uses MD5's compression function with a different final block layout.
// The layout is documented by ComputeHashRetail in DirectXShaderCompiler.
void trt_dxbc_checksum(const u8* bytes, u32 size, u8 digest[16]) {
  u32 state[] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
  u32 remaining = size;
  while (remaining >= 64) {
    md5_block(state, bytes);
    bytes += 64;
    remaining -= 64;
  }

  u8 block[64]{};
  if (remaining >= 56) {
    memcpy(block, bytes, remaining);
    block[remaining] = 0x80;
    md5_block(state, block);
    memset(block, 0, sizeof(block));
  } else {
    memcpy(block + 4, bytes, remaining);
    block[4 + remaining] = 0x80;
  }
  store_le32(block, size << 3);
  store_le32(block + 60, 1u | (size << 1));
  md5_block(state, block);
  for (unsigned i = 0; i < 4; ++i) store_le32(digest + 4 * i, state[i]);
}

void trt_csprng_fill(u8* out, u32 len) {
  if (!out || !len) return;
#ifdef _WIN32
  u32 pos = 0;
  while (pos < len) {
    unsigned int val = 0;
    if (rand_s(&val) != 0) val = (unsigned int)clock() ^ 0x9E3779B9u;
    const u32 n = (len - pos < 4) ? (len - pos) : 4;
    memcpy(out + pos, &val, n);
    pos += n;
  }
#else
  FILE* f = fopen("/dev/urandom", "rb");
  u32 got = 0;
  if (f) {
    got = (u32)fread(out, 1, len, f);
    fclose(f);
  }
  if (got < len) {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    u64 st = (u64)ts.tv_nsec ^ ((u64)ts.tv_sec << 32) ^ 0xA5A55A5Au;
    for (u32 i = got; i < len; ++i) {
      st = st * 6364136223846793005ull + 1442695040888963407ull;
      out[i] = (u8)(st >> 56);
    }
  }
#endif
}

u32 trt_hash_digest_len(u32 alg) {
  switch (alg) {
    case TRT_HASH_MD5:    return 16;
    case TRT_HASH_SHA1:   return 20;
    case TRT_HASH_SHA256: return 32;
    case TRT_HASH_SHA384: return 48;
    case TRT_HASH_SHA512: return 64;
    default:              return 0;
  }
}

void trt_hash_init(trt_hash_ctx* ctx, u32 alg) {
  if (!ctx) return;
  memset(ctx, 0, sizeof(*ctx));
  ctx->alg = alg;
  if (alg == TRT_HASH_MD5) {
    ctx->state[0] = 0x67452301u; ctx->state[1] = 0xefcdab89u;
    ctx->state[2] = 0x98badcfeu; ctx->state[3] = 0x10325476u;
  } else if (alg == TRT_HASH_SHA1) {
    ctx->state[0] = 0x67452301u; ctx->state[1] = 0xefcdab89u;
    ctx->state[2] = 0x98badcfeu; ctx->state[3] = 0x10325476u;
    ctx->state[4] = 0xc3d2e1f0u;
  } else if (alg == TRT_HASH_SHA256) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
  } else if (alg == TRT_HASH_SHA512) {
    ctx->state64[0] = 0x6a09e667f3bcc908ull; ctx->state64[1] = 0xbb67ae8584caa73bull;
    ctx->state64[2] = 0x3c6ef372fe94f82bull; ctx->state64[3] = 0xa54ff53a5f1d36f1ull;
    ctx->state64[4] = 0x510e527fade682d1ull; ctx->state64[5] = 0x9b05688c2b3e6c1full;
    ctx->state64[6] = 0x1f83d9abfb41bd6bull; ctx->state64[7] = 0x5be0cd19137e2179ull;
  } else if (alg == TRT_HASH_SHA384) {
    ctx->state64[0] = 0xcbbb9d5dc1059ed8ull; ctx->state64[1] = 0x629a292a367cd507ull;
    ctx->state64[2] = 0x9159015a3070dd17ull; ctx->state64[3] = 0x152fecd8f70e5939ull;
    ctx->state64[4] = 0x67332667ffc00b31ull; ctx->state64[5] = 0x8eb44a8768581511ull;
    ctx->state64[6] = 0xdb0c2e0d64f98fa7ull; ctx->state64[7] = 0x47b5481dbefa4fa4ull;
  }
}

void trt_hash_update(trt_hash_ctx* ctx, const u8* data, u32 len) {
  if (!ctx || !data || !len) return;
  const u32 blen = hash_block_len(ctx->alg);
  ctx->total_bytes += len;
  u32 pos = 0;
  if (ctx->buf_len > 0) {
    const u32 room = blen - ctx->buf_len;
    const u32 take = len < room ? len : room;
    memcpy(ctx->buf + ctx->buf_len, data, take);
    ctx->buf_len += take;
    pos += take;
    if (ctx->buf_len == blen) {
      hash_block(ctx, ctx->buf);
      ctx->buf_len = 0;
    }
  }
  while (pos + blen <= len) {
    hash_block(ctx, data + pos);
    pos += blen;
  }
  if (pos < len) {
    memcpy(ctx->buf, data + pos, len - pos);
    ctx->buf_len = len - pos;
  }
}

void trt_hash_final(trt_hash_ctx* ctx, u8* out) {
  if (!ctx || !out) return;
  const u64 bits = ctx->total_bytes * 8ull;
  const bool wide = ctx->alg == TRT_HASH_SHA384 || ctx->alg == TRT_HASH_SHA512;
  u8 pad[136];
  memset(pad, 0, sizeof(pad));
  pad[0] = 0x80;
  const u32 rem = ctx->buf_len;
  // Length field: 16 bytes (SHA-384/512) or 8; pad to blen - lenfield.
  const u32 target = wide ? 112 : 56;
  const u32 blen = wide ? 128 : 64;
  const u32 pad_len = (rem < target) ? (target - rem) : (blen + target - rem);
  trt_hash_update(ctx, pad, pad_len);
  u8 len_blk[16] = {};
  if (ctx->alg == TRT_HASH_MD5) {
    store_le32(len_blk, (u32)(bits & 0xFFFFFFFFu));
    store_le32(len_blk + 4, (u32)(bits >> 32));
    trt_hash_update(ctx, len_blk, 8);
  } else if (wide) {
    store_be64(len_blk + 8, bits);  // high 64 bits zero at our sizes
    trt_hash_update(ctx, len_blk, 16);
  } else {
    store_be32(len_blk, (u32)(bits >> 32));
    store_be32(len_blk + 4, (u32)(bits & 0xFFFFFFFFu));
    trt_hash_update(ctx, len_blk, 8);
  }
  if (ctx->alg == TRT_HASH_MD5) {
    for (int i = 0; i < 4; ++i) store_le32(out + i * 4, ctx->state[i]);
  } else if (ctx->alg == TRT_HASH_SHA1) {
    for (int i = 0; i < 5; ++i) store_be32(out + i * 4, ctx->state[i]);
  } else if (ctx->alg == TRT_HASH_SHA256) {
    for (int i = 0; i < 8; ++i) store_be32(out + i * 4, ctx->state[i]);
  } else if (ctx->alg == TRT_HASH_SHA512) {
    for (int i = 0; i < 8; ++i) store_be64(out + i * 8, ctx->state64[i]);
  } else if (ctx->alg == TRT_HASH_SHA384) {
    for (int i = 0; i < 6; ++i) store_be64(out + i * 8, ctx->state64[i]);
  }
}

u32 TRT_GUEST_ABI trt_BCryptOpenAlgorithmProvider(void** out_alg,
                                                 const u16* alg_id,
                                                 const u16* impl, u32 flags) {
  (void)impl;
  if (!out_alg || !alg_id) return 0xC000000Du;
  *out_alg = nullptr;
  char name[64];
  trt_utf16_to_utf8(alg_id, name, sizeof(name));
  u32 hash = 0;
  if (utf16_ieq_ascii(alg_id, "SHA256")) hash = TRT_HASH_SHA256;
  else if (utf16_ieq_ascii(alg_id, "SHA384")) hash = TRT_HASH_SHA384;
  else if (utf16_ieq_ascii(alg_id, "SHA512")) hash = TRT_HASH_SHA512;
  else if (utf16_ieq_ascii(alg_id, "SHA1")) hash = TRT_HASH_SHA1;
  else if (utf16_ieq_ascii(alg_id, "MD5")) hash = TRT_HASH_MD5;
  // AES, RSA, ECDSA (mutable / key-carrying) and HMAC hashes are heap
  // objects. RSA is public-key verify + encrypt only; EC private
  // keys are real (generated/imported), RSA private ops named-fail.
  const bool asym = utf16_ieq_ascii(alg_id, "RSA") ||
                    utf16_ieq_ascii(alg_id, "ECDSA_P256") ||
                    utf16_ieq_ascii(alg_id, "ECDSA_P384") ||
                    utf16_ieq_ascii(alg_id, "ECDSA_P521") ||
                    utf16_ieq_ascii(alg_id, "ECDH_P256") ||
                    utf16_ieq_ascii(alg_id, "ECDH_P384") ||
                    utf16_ieq_ascii(alg_id, "ECDH_P521");
  if (utf16_ieq_ascii(alg_id, "AES") || asym || (hash && (flags & 8u))) {
    auto* a = new bcrypt_alg_obj();
    a->name = name;
    a->hash_alg = hash;
    a->hmac = (flags & 8u) != 0;  // BCRYPT_ALG_HANDLE_HMAC_FLAG
    *out_alg = a;
    return 0;
  }
  u32 h = 0;
  if (utf16_ieq_ascii(alg_id, "RNG")) h = BCRYPT_ALG_RNG;
  else if (hash == TRT_HASH_SHA256) h = BCRYPT_ALG_SHA256;
  else if (hash == TRT_HASH_SHA1) h = BCRYPT_ALG_SHA1;
  else if (hash == TRT_HASH_MD5) h = BCRYPT_ALG_MD5;
  else if (hash == TRT_HASH_SHA384) h = BCRYPT_ALG_SHA384;
  else if (hash == TRT_HASH_SHA512) h = BCRYPT_ALG_SHA512;
  if (!h) {
    char line[128];
    snprintf(line, sizeof(line),
             "bcrypt: BCryptOpenAlgorithmProvider('%s') -> STATUS_NOT_FOUND",
             name);
    log_line(line);
    return 0xC0000225u;
  }
  *out_alg = (void*)(uintptr_t)h;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptCloseAlgorithmProvider(void* alg, u32 flags) {
  (void)flags;
  if (bcrypt_alg_obj* a = bcrypt_alg_from(alg)) delete a;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptGenRandom(void* alg, u8* buf, u32 len, u32 flags) {
  const u32 h = (u32)(uintptr_t)alg;
  if (!buf && len > 0) return 0xC000000Du;
  if (alg && h != BCRYPT_ALG_RNG && !(flags & 0x2u)) return 0xC0000008u;
  trt_csprng_fill(buf, len);
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptGetProperty(void* obj, const u16* prop, u8* out,
                                        u32 cb_out, u32* cb_res, u32 flags) {
  (void)flags;
  if (!prop) return 0xC000000Du;
  const u32 h = (u32)(uintptr_t)obj;
  u32 alg = ((uintptr_t)obj <= 0xFFFFFFFFu) ? alg_handle_to_hash(h) : 0;
  bcrypt_alg_obj* aobj = nullptr;
  bcrypt_key_obj* kobj = nullptr;
  if (!alg && (uintptr_t)obj <= 0xFFFFFFFFu && (h >> 16) == 0xBC02u) {
    const u32 idx = h & 0xFFFFu;
    if (idx < 64 && g_bcrypt_hashes[idx].used) alg = g_bcrypt_hashes[idx].ctx.alg;
  } else if (!alg) {
    aobj = bcrypt_alg_from(obj);
    if (aobj) alg = aobj->hash_alg;
    else kobj = bcrypt_key_from(obj);
  }
  if (utf16_ieq_ascii(prop, "ChainingMode") ||
      utf16_ieq_ascii(prop, "AlgorithmName")) {
    std::string v;
    if (utf16_ieq_ascii(prop, "AlgorithmName"))
      v = aobj ? aobj->name : (kobj ? kobj->alg_name : "");
    else
      v = aobj ? aobj->mode : (kobj ? kobj->mode : "");
    if (v.empty()) return 0xC00000BBu;
    const u32 need = (u32)(v.size() + 1) * 2;
    if (cb_res) *cb_res = need;
    if (!out) return 0;
    if (cb_out < need) return 0xC0000023u;
    for (size_t i = 0; i <= v.size(); ++i) {
      const u16 c = i < v.size() ? (u16)(u8)v[i] : 0;
      memcpy(out + i * 2, &c, 2);
    }
    return 0;
  }
  if (utf16_ieq_ascii(prop, "AuthTagLength")) {
    // BCRYPT_AUTH_TAG_LENGTH {dwMinLength, dwMaxLength, dwIncrement}:
    // AES-GCM tags this bridge produces/verifies are 12..16 bytes.
    if (!((kobj && kobj->alg_name == "AES") ||
          (aobj && aobj->name == "AES")))
      return 0xC00000BBu;
    const u32 tag_len[3] = {12u, 16u, 1u};
    if (cb_res) *cb_res = 12;
    if (!out) return 0;
    if (cb_out < 12) return 0xC0000023u;
    memcpy(out, tag_len, 12);
    return 0;
  }
  u32 val = 0;
  if (utf16_ieq_ascii(prop, "HashDigestLength")) {
    val = trt_hash_digest_len(alg);
    if (!val) return 0xC00000BBu;
  } else if (utf16_ieq_ascii(prop, "BlockLength")) {
    if (!((kobj && kobj->alg_name == "AES") || (aobj && aobj->name == "AES")))
      return 0xC00000BBu;
    val = 16;
  } else if (utf16_ieq_ascii(prop, "KeyLength")) {
    if (!kobj) return 0xC00000BBu;
    val = kobj->alg_name == "AES" ? (u32)kobj->key.size() * 8 : kobj->key_bits;
  } else if (utf16_ieq_ascii(prop, "ObjectLength")) {
    val = (u32)sizeof(trt_hash_ctx);
  } else {
    return 0xC00000BBu;
  }
  if (cb_res) *cb_res = 4;
  if (!out) return 0;
  if (cb_out < 4) return 0xC0000023u;
  memcpy(out, &val, 4);
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptCreateHash(void* alg, void** out_hash,
                                       u8* hash_obj, u32 cb_hash_obj,
                                       u8* secret, u32 cb_secret, u32 flags) {
  (void)hash_obj; (void)cb_hash_obj; (void)flags;
  u32 ha = ((uintptr_t)alg <= 0xFFFFFFFFu)
               ? alg_handle_to_hash((u32)(uintptr_t)alg) : 0;
  bool hmac = false;
  if (bcrypt_alg_obj* a = bcrypt_alg_from(alg)) {
    ha = a->hash_alg;
    hmac = a->hmac;
  }
  if (!out_hash || !ha || (hmac && !secret && cb_secret)) return 0xC000000Du;
  for (u32 i = 0; i < 64; ++i) {
    if (!g_bcrypt_hashes[i].used) {
      bcrypt_hash_slot& slot = g_bcrypt_hashes[i];
      slot = bcrypt_hash_slot{};
      slot.used = true;
      slot.hmac = hmac;
      trt_hash_init(&slot.ctx, ha);
      if (hmac) {
        const u32 blen = hash_block_len(ha);
        u8 k[128] = {};
        if (cb_secret > blen) {
          trt_hash_ctx c;
          trt_hash_init(&c, ha);
          trt_hash_update(&c, secret, cb_secret);
          trt_hash_final(&c, k);
        } else if (cb_secret) {
          memcpy(k, secret, cb_secret);
        }
        u8 ipad[128];
        for (u32 j = 0; j < blen; ++j) {
          ipad[j] = (u8)(k[j] ^ 0x36);
          slot.opad[j] = (u8)(k[j] ^ 0x5C);
        }
        trt_hash_update(&slot.ctx, ipad, blen);
      }
      *out_hash = (void*)(uintptr_t)(0xBC020000u | i);
      return 0;
    }
  }
  return 0xC000009Au;
}

u32 TRT_GUEST_ABI trt_BCryptHashData(void* hash, const u8* in, u32 cb_in,
                                     u32 flags) {
  (void)flags;
  const u32 h = (u32)(uintptr_t)hash;
  if ((h >> 16) != 0xBC02u || (h & 0xFFFFu) >= 64 ||
      !g_bcrypt_hashes[h & 0xFFFFu].used)
    return 0xC0000008u;
  trt_hash_update(&g_bcrypt_hashes[h & 0xFFFFu].ctx, in, cb_in);
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptFinishHash(void* hash, u8* out, u32 cb_out,
                                       u32 flags) {
  (void)flags;
  const u32 h = (u32)(uintptr_t)hash;
  if ((h >> 16) != 0xBC02u || (h & 0xFFFFu) >= 64 ||
      !g_bcrypt_hashes[h & 0xFFFFu].used)
    return 0xC0000008u;
  trt_hash_ctx* ctx = &g_bcrypt_hashes[h & 0xFFFFu].ctx;
  const u32 need = trt_hash_digest_len(ctx->alg);
  if (!out || cb_out < need) return 0xC0000023u;
  bcrypt_hash_slot& slot = g_bcrypt_hashes[h & 0xFFFFu];
  if (slot.hmac) {
    u8 inner[64];
    trt_hash_final(ctx, inner);
    trt_hash_ctx c;
    trt_hash_init(&c, ctx->alg);
    trt_hash_update(&c, slot.opad, hash_block_len(ctx->alg));
    trt_hash_update(&c, inner, need);
    trt_hash_final(&c, out);
  } else {
    trt_hash_final(ctx, out);
  }
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptDestroyHash(void* hash) {
  const u32 h = (u32)(uintptr_t)hash;
  if ((h >> 16) != 0xBC02u || (h & 0xFFFFu) >= 64) return 0xC0000008u;
  g_bcrypt_hashes[h & 0xFFFFu].used = false;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptHash(void* alg, u8* secret, u32 cb_secret,
                                 const u8* in, u32 cb_in, u8* out, u32 cb_out) {
  u32 ha = ((uintptr_t)alg <= 0xFFFFFFFFu)
               ? alg_handle_to_hash((u32)(uintptr_t)alg) : 0;
  bool hmac = false;
  if (bcrypt_alg_obj* a = bcrypt_alg_from(alg)) {
    ha = a->hash_alg;
    hmac = a->hmac;
  }
  if (!ha || !out || cb_out < trt_hash_digest_len(ha)) return 0xC000000Du;
  if (hmac)
    return hmac_hash(ha, secret, cb_secret, in, cb_in, out) ? 0 : 0xC000000Du;
  trt_hash_ctx ctx;
  trt_hash_init(&ctx, ha);
  trt_hash_update(&ctx, in, cb_in);
  trt_hash_final(&ctx, out);
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptSetProperty(void* obj, const u16* prop,
                                        const u8* in, u32 cb_in, u32 flags) {
  (void)flags;
  if (!prop || !in || cb_in < 2) return 0xC000000Du;
  if (!utf16_ieq_ascii(prop, "ChainingMode")) return 0xC00000BBu;
  char mode[64];
  trt_utf16_to_utf8((const u16*)in, mode, sizeof(mode));
  if (strcmp(mode, "ChainingModeECB") && strcmp(mode, "ChainingModeCBC") &&
      strcmp(mode, "ChainingModeGCM"))
    return 0xC00000BBu;  // CFB/CCM: honest STATUS_NOT_SUPPORTED
  if (bcrypt_alg_obj* a = bcrypt_alg_from(obj)) {
    if (a->name != "AES") return 0xC00000BBu;
    a->mode = mode; return 0;
  }
  if (bcrypt_key_obj* k = bcrypt_key_from(obj)) {
    if (k->alg_name != "AES") return 0xC00000BBu;
    k->mode = mode; return 0;
  }
  return 0xC0000008u;
}

u32 TRT_GUEST_ABI trt_BCryptGenerateSymmetricKey(void* alg, void** out_key,
                                                 u8* key_obj, u32 cb_key_obj,
                                                 const u8* secret,
                                                 u32 cb_secret, u32 flags) {
  (void)key_obj; (void)cb_key_obj; (void)flags;
  bcrypt_alg_obj* a = bcrypt_alg_from(alg);
  if (!a || a->name != "AES" || !out_key || !secret) return 0xC000000Du;
  if (cb_secret != 16 && cb_secret != 24 && cb_secret != 32)
    return 0xC000000Du;
  auto* k = new bcrypt_key_obj();
  k->key.assign(secret, secret + cb_secret);
  k->mode = a->mode;
  *out_key = k;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptDestroyKey(void* key) {
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k) return 0xC0000008u;
  if (!k->key.empty()) memset(k->key.data(), 0, k->key.size());
  if (!k->ec_d.empty()) memset(k->ec_d.data(), 0, k->ec_d.size());
  delete k;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptImportKey(void* alg, void* import_key,
                                      const u16* blob_type, void** out_key,
                                      u8* key_obj, u32 cb_key_obj,
                                      const u8* in, u32 cb_in, u32 flags) {
  (void)import_key; (void)key_obj; (void)cb_key_obj; (void)flags;
  bcrypt_alg_obj* a = bcrypt_alg_from(alg);
  if (!a || a->name != "AES" || !out_key || !in || !blob_type)
    return 0xC000000Du;
  const u8* key = nullptr;
  u32 key_len = 0;
  if (utf16_ieq_ascii(blob_type, "KeyDataBlob")) {
    // BCRYPT_KEY_DATA_BLOB_HEADER: magic 'KDBM', version, cbKeyData.
    if (cb_in < 12 || load_le32(in) != 0x4D42444Bu || load_le32(in + 4) != 1)
      return 0xC000000Du;
    key_len = load_le32(in + 8);
    if (cb_in < 12 + key_len) return 0xC000000Du;
    key = in + 12;
  } else {
    return 0xC00000BBu;
  }
  if (key_len != 16 && key_len != 24 && key_len != 32) return 0xC000000Du;
  auto* k = new bcrypt_key_obj();
  k->key.assign(key, key + key_len);
  k->mode = a->mode;
  *out_key = k;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptExportKey(void* key, void* export_key,
                                      const u16* blob_type, u8* out,
                                      u32 cb_out, u32* cb_res, u32 flags) {
  (void)export_key; (void)flags;
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k || !blob_type || !cb_res) return 0xC000000Du;
  if (k->alg_name == "RSA" && utf16_ieq_ascii(blob_type, "RSAPUBLICBLOB")) {
    const u32 need = 24 + (u32)k->exponent.size() + (u32)k->modulus.size();
    *cb_res = need;
    if (!out) return 0;
    if (cb_out < need) return 0xC0000023u;
    store_le32(out, 0x31415352u);  // BCRYPT_RSAPUBLIC_MAGIC 'RSA1'
    store_le32(out + 4, k->key_bits);
    store_le32(out + 8, (u32)k->exponent.size());
    store_le32(out + 12, (u32)k->modulus.size());
    store_le32(out + 16, 0);
    store_le32(out + 20, 0);
    memcpy(out + 24, k->exponent.data(), k->exponent.size());
    memcpy(out + 24 + k->exponent.size(), k->modulus.data(), k->modulus.size());
    return 0;
  }
  const bool is_ec = k->alg_name.rfind("ECDSA_", 0) == 0 ||
                     k->alg_name.rfind("ECDH_", 0) == 0;
  if (is_ec && (utf16_ieq_ascii(blob_type, "ECCPUBLICBLOB") ||
                utf16_ieq_ascii(blob_type, "ECCPRIVATEBLOB"))) {
    const bool priv = utf16_ieq_ascii(blob_type, "ECCPRIVATEBLOB");
    if (priv && k->ec_d.empty()) return 0xC00000BBu;  // no private held
    if (k->ec_x.empty() || k->ec_y.empty()) return 0xC000000Du;
    const u32 cb_key = (u32)k->ec_x.size();
    const u32 need = 8 + (priv ? 3 : 2) * cb_key;
    *cb_res = need;
    if (!out) return 0;
    if (cb_out < need) return 0xC0000023u;
    // BCRYPT_ECCKEY_BLOB magic: 'ECK1'/'ECK2' (ECDH P-256 pub/priv),
    // 'ECS1'/'ECS2' (ECDSA), digits 3/4 = P-384, 5/6 = P-521.
    const bool ecdh = k->alg_name.rfind("ECDH_", 0) == 0;
    const u32 digit = (k->key_bits == 256 ? 1u : k->key_bits == 384 ? 3u : 5u) +
                      (priv ? 1u : 0u);
    const u32 magic = (ecdh ? 0x004B4345u : 0x00534345u) | (('0' + digit) << 24);
    store_le32(out, magic);
    store_le32(out + 4, cb_key);
    memcpy(out + 8, k->ec_x.data(), cb_key);
    memcpy(out + 8 + cb_key, k->ec_y.data(), cb_key);
    if (priv) memcpy(out + 8 + 2 * cb_key, k->ec_d.data(), cb_key);
    return 0;
  }
  if (k->alg_name != "AES" || !utf16_ieq_ascii(blob_type, "KeyDataBlob"))
    return 0xC00000BBu;
  const u32 need = 12 + (u32)k->key.size();
  *cb_res = need;
  if (!out) return 0;
  if (cb_out < need) return 0xC0000023u;
  store_le32(out, 0x4D42444Bu);
  store_le32(out + 4, 1);
  store_le32(out + 8, (u32)k->key.size());
  memcpy(out + 12, k->key.data(), k->key.size());
  return 0;
}

// ---- AES-GCM (NIST SP 800-38D) ----
// The padding argument is BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO in host
// layout (same convention as the PKCS1/PSS padding structs). Chained or
// partial calls (dwFlags != 0, mac-context chaining) are named
// STATUS_NOT_SUPPORTED rather than half-applied; a tampered tag, AAD or
// ciphertext fails decrypt with STATUS_AUTH_TAG_MISMATCH and no
// plaintext is written.
struct bcrypt_auth_info {
  u32 cb_size; u32 dw_info_version;
  const u8* pb_nonce; u32 cb_nonce; u32 pad0_;
  const u8* pb_auth_data; u32 cb_auth_data; u32 pad1_;
  u8* pb_tag; u32 cb_tag; u32 pad2_;
  u8* pb_mac_context; u32 cb_mac_context; u32 cb_aad;
  u64 cb_data; u32 dw_flags; u32 pad3_;
};
static_assert(sizeof(bcrypt_auth_info) == 88, "AUTHENTICATED_CIPHER_MODE_INFO");
static_assert(offsetof(bcrypt_auth_info, pb_nonce) == 8, "auth info layout");
static_assert(offsetof(bcrypt_auth_info, pb_tag) == 40, "auth info layout");
static_assert(offsetof(bcrypt_auth_info, dw_flags) == 80, "auth info layout");

void ghash_mul(u8 x[16], const u8 h[16]) {
  u8 z[16] = {};
  u8 v[16];
  memcpy(v, h, 16);
  for (int i = 0; i < 128; ++i) {
    if ((x[i / 8] >> (7 - i % 8)) & 1)
      for (int j = 0; j < 16; ++j) z[j] ^= v[j];
    const u8 carry = v[15] & 1;
    for (int j = 15; j > 0; --j) v[j] = (u8)((v[j] >> 1) | (v[j - 1] << 7));
    v[0] >>= 1;
    if (carry) v[0] ^= 0xE1;
  }
  memcpy(x, z, 16);
}
void ghash_absorb(u8 state[16], const u8 h[16], const u8* data, u32 len) {
  for (u32 off = 0; off < len; off += 16) {
    const u32 take = len - off < 16 ? len - off : 16;
    for (u32 i = 0; i < take; ++i) state[i] ^= data[off + i];
    ghash_mul(state, h);
  }
}
u32 bcrypt_aes_gcm(void* key, const u8* in, u32 cb_in, void* padding,
                   u8* out, u32 cb_out, u32* cb_res, u32 flags,
                   bool encrypt) {
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k || !cb_res || (!in && cb_in) || !padding) return 0xC000000Du;
  if (flags) return 0xC000000Du;  // no BLOCK_PADDING etc. for GCM
  const auto* info = (const bcrypt_auth_info*)padding;
  if (info->dw_info_version != 1 || info->cb_size < 88) return 0xC000000Du;
  if (info->dw_flags != 0 || info->cb_mac_context != 0) {
    log_line("bcrypt: AES-GCM chained/partial call -> "
             "STATUS_NOT_SUPPORTED");
    return 0xC00000BBu;
  }
  if (!info->pb_nonce || info->cb_nonce == 0 || !info->pb_tag ||
      info->cb_tag < 12 || info->cb_tag > 16 ||
      (!info->pb_auth_data && info->cb_auth_data))
    return 0xC000000Du;
  *cb_res = cb_in;
  if (!out) return 0;  // size query
  if (cb_out < cb_in) return 0xC0000023u;
  const aes_key ek = aes_expand(k->key.data(), (u32)k->key.size());
  if (!ek.ok) return 0xC000000Du;
  u8 h[16] = {};
  aes_encrypt_block(ek, h, h);  // H = AES_K(0^128)
  u8 j0[16] = {};
  if (info->cb_nonce == 12) {
    memcpy(j0, info->pb_nonce, 12);
    j0[15] = 1;
  } else {
    ghash_absorb(j0, h, info->pb_nonce, info->cb_nonce);
    u8 lenblk[16] = {};
    const u64 nbits = (u64)info->cb_nonce * 8;
    for (int i = 0; i < 8; ++i) lenblk[15 - i] = (u8)(nbits >> (8 * i));
    for (int i = 0; i < 16; ++i) j0[i] ^= lenblk[i];
    ghash_mul(j0, h);
  }
  std::vector<u8> buf(cb_in);
  u8 counter[16];
  memcpy(counter, j0, 16);
  for (u32 off = 0; off < cb_in; off += 16) {
    // inc32: increment the rightmost 32 bits modulo 2^32.
    u32 ctr = load_be32(counter + 12) + 1;
    store_be32(counter + 12, ctr);
    u8 stream[16];
    aes_encrypt_block(ek, counter, stream);
    const u32 take = cb_in - off < 16 ? cb_in - off : 16;
    for (u32 i = 0; i < take; ++i) buf[off + i] = in[off + i] ^ stream[i];
  }
  const u8* ct = encrypt ? buf.data() : in;
  u8 state[16] = {};
  ghash_absorb(state, h, info->pb_auth_data, info->cb_auth_data);
  ghash_absorb(state, h, ct, cb_in);
  u8 lenblk[16] = {};
  const u64 aad_bits = (u64)info->cb_auth_data * 8;
  const u64 ct_bits = (u64)cb_in * 8;
  for (int i = 0; i < 8; ++i) {
    lenblk[7 - i] = (u8)(aad_bits >> (8 * i));
    lenblk[15 - i] = (u8)(ct_bits >> (8 * i));
  }
  for (int i = 0; i < 16; ++i) state[i] ^= lenblk[i];
  ghash_mul(state, h);
  u8 s[16];
  aes_encrypt_block(ek, j0, s);
  u8 tag[16];
  for (int i = 0; i < 16; ++i) tag[i] = state[i] ^ s[i];
  if (encrypt) {
    memcpy(info->pb_tag, tag, info->cb_tag);
  } else {
    u8 diff = 0;
    for (u32 i = 0; i < info->cb_tag; ++i) diff |= tag[i] ^ info->pb_tag[i];
    if (diff != 0) return 0xC000A002u;  // STATUS_AUTH_TAG_MISMATCH
  }
  if (cb_in) memcpy(out, buf.data(), cb_in);
  return 0;
}

// Shared AES ECB/CBC path. flags bit 0 = BCRYPT_BLOCK_PADDING (PKCS#7).
u32 bcrypt_aes_crypt(void* key, const u8* in, u32 cb_in, u8* iv, u32 cb_iv,
                     u8* out, u32 cb_out, u32* cb_res, u32 flags,
                     bool encrypt) {
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k || !cb_res || (!in && cb_in)) return 0xC000000Du;
  const bool cbc = k->mode == "ChainingModeCBC";
  if (!cbc && k->mode != "ChainingModeECB") return 0xC00000BBu;
  if (cbc && iv && cb_iv < 16) return 0xC000000Du;
  const bool pad = (flags & 1u) != 0;
  u32 need;
  if (encrypt)
    need = pad ? (cb_in / 16 + 1) * 16 : cb_in;
  else
    need = cb_in;  // exact plaintext length known only after decrypting
  if (!pad && cb_in % 16) return 0xC000000Du;
  if (!encrypt && cb_in % 16) return 0xC000000Du;
  *cb_res = need;
  if (!out) return 0;
  if (cb_out < need) return 0xC0000023u;
  const aes_key ek = aes_expand(k->key.data(), (u32)k->key.size());
  if (!ek.ok) return 0xC000000Du;
  std::vector<u8> buf(need, 0);
  if (encrypt) {
    if (cb_in) memcpy(buf.data(), in, cb_in);
    if (pad) {
      const u8 p = (u8)(need - cb_in);
      for (u32 i = cb_in; i < need; ++i) buf[i] = p;
    }
  } else if (cb_in) {
    memcpy(buf.data(), in, cb_in);
  }
  u8 chain[16] = {};
  if (cbc && iv) memcpy(chain, iv, 16);
  for (u32 off = 0; off < need; off += 16) {
    u8 block[16], result[16];
    memcpy(block, buf.data() + off, 16);
    if (encrypt) {
      if (cbc) for (int i = 0; i < 16; ++i) block[i] ^= chain[i];
      aes_encrypt_block(ek, block, result);
      memcpy(chain, result, 16);
    } else {
      aes_decrypt_block(ek, block, result);
      if (cbc) {
        for (int i = 0; i < 16; ++i) result[i] ^= chain[i];
        memcpy(chain, block, 16);
      }
    }
    memcpy(buf.data() + off, result, 16);
  }
  if (!encrypt && pad) {
    if (need == 0) return 0xC000000Du;
    const u32 p = buf[need - 1];
    if (p == 0 || p > 16 || p > need) return 0xC000003Eu;  // STATUS_DATA_ERROR
    for (u32 i = need - p; i < need; ++i)
      if (buf[i] != p) return 0xC000003Eu;
    need -= p;
    *cb_res = need;
  }
  if (need) memcpy(out, buf.data(), need);
  if (cbc && iv && cb_in) memcpy(iv, chain, 16);
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptEncrypt(void* key, const u8* in, u32 cb_in,
                                    void* padding, u8* iv, u32 cb_iv, u8* out,
                                    u32 cb_out, u32* cb_res, u32 flags) {
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (k && k->alg_name == "RSA")
    return bcrypt_rsa_encrypt(key, in, cb_in, padding, out, cb_out, cb_res,
                              flags);
  if (k && k->alg_name != "AES") return 0xC00000BBu;
  if (k && k->mode == "ChainingModeGCM")
    return bcrypt_aes_gcm(key, in, cb_in, padding, out, cb_out, cb_res,
                          flags, true);
  (void)padding;
  return bcrypt_aes_crypt(key, in, cb_in, iv, cb_iv, out, cb_out, cb_res,
                          flags, true);
}
u32 TRT_GUEST_ABI trt_BCryptDecrypt(void* key, const u8* in, u32 cb_in,
                                    void* padding, u8* iv, u32 cb_iv, u8* out,
                                    u32 cb_out, u32* cb_res, u32 flags) {
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (k && k->alg_name != "AES") {
    // RSA/EC decryption needs an RSA private key we do not hold (EC keys
    // do not decrypt at all). Named, never fake-decrypted.
    log_line("bcrypt: BCryptDecrypt(asymmetric key) -> "
             "STATUS_NOT_SUPPORTED (no RSA private key held)");
    return 0xC00000BBu;
  }
  if (k && k->mode == "ChainingModeGCM")
    return bcrypt_aes_gcm(key, in, cb_in, padding, out, cb_out, cb_res,
                          flags, false);
  (void)padding;
  return bcrypt_aes_crypt(key, in, cb_in, iv, cb_iv, out, cb_out, cb_res,
                          flags, false);
}

u32 TRT_GUEST_ABI trt_BCryptDuplicateHash(void* hash, void** out_hash,
                                          u8* hash_obj, u32 cb_hash_obj,
                                          u32 flags) {
  (void)hash_obj; (void)cb_hash_obj; (void)flags;
  const u32 h = (u32)(uintptr_t)hash;
  if (!out_hash || (h >> 16) != 0xBC02u || (h & 0xFFFFu) >= 64 ||
      !g_bcrypt_hashes[h & 0xFFFFu].used)
    return 0xC0000008u;
  for (u32 i = 0; i < 64; ++i) {
    if (!g_bcrypt_hashes[i].used) {
      g_bcrypt_hashes[i] = g_bcrypt_hashes[h & 0xFFFFu];
      *out_hash = (void*)(uintptr_t)(0xBC020000u | i);
      return 0;
    }
  }
  return 0xC000009Au;
}

u32 TRT_GUEST_ABI trt_BCryptDeriveKeyPBKDF2(void* alg, const u8* password,
                                            u32 cb_password, const u8* salt,
                                            u32 cb_salt, u64 iterations,
                                            u8* out, u32 cb_out, u32 flags) {
  (void)flags;
  u32 ha = alg_handle_to_hash((u32)(uintptr_t)alg);
  if (bcrypt_alg_obj* a = bcrypt_alg_from(alg)) ha = a->hash_alg;
  const u32 hlen = trt_hash_digest_len(ha);
  if (!hlen || !out || iterations == 0 || (!password && cb_password) ||
      (!salt && cb_salt))
    return 0xC000000Du;
  u32 done = 0;
  for (u32 block = 1; done < cb_out; ++block) {
    std::vector<u8> first;
    if (cb_salt) first.insert(first.end(), salt, salt + cb_salt);
    u8 be[4];
    store_be32(be, block);
    first.insert(first.end(), be, be + 4);
    u8 u[64], t[64];
    hmac_hash(ha, password, cb_password, first.data(), (u32)first.size(), u);
    memcpy(t, u, hlen);
    for (u64 i = 1; i < iterations; ++i) {
      hmac_hash(ha, password, cb_password, u, hlen, u);
      for (u32 j = 0; j < hlen; ++j) t[j] ^= u[j];
    }
    const u32 take = cb_out - done < hlen ? cb_out - done : hlen;
    memcpy(out + done, t, take);
    done += take;
  }
  return 0;
}


void TRT_GUEST_ABI trt_BCryptFreeBuffer(void* buf) {
  free(buf);
}

u32 TRT_GUEST_ABI trt_BCryptEnumAlgorithms(u32 alg_ops, u32* alg_count,
                                           void** alg_list, u32 flags) {
  (void)flags;
  if (!alg_count || !alg_list) return 0xC000000Du;
  struct alg_desc { const char* name; u32 op_bit; u32 cls; };
  static const alg_desc k_algs[] = {
      {"AES",        0x00000001u, 1u},
      {"SHA256",     0x00000002u, 2u},
      {"SHA384",     0x00000002u, 2u},
      {"SHA512",     0x00000002u, 2u},
      {"SHA1",       0x00000002u, 2u},
      {"MD5",        0x00000002u, 2u},
      {"RSA",        0x00000014u, 3u},  // asym-enc | signature
      {"ECDSA_P256", 0x00000010u, 5u},
      {"ECDSA_P384", 0x00000010u, 5u},
      {"ECDSA_P521", 0x00000010u, 5u},
      {"ECDH_P256",  0x00000008u, 4u},  // secret agreement
      {"ECDH_P384",  0x00000008u, 4u},
      {"ECDH_P521",  0x00000008u, 4u},
      {"RNG",        0x00000020u, 6u},
  };
  std::vector<const alg_desc*> matched;
  for (const auto& a : k_algs) {
    if (alg_ops == 0 || (alg_ops & a.op_bit) != 0) matched.push_back(&a);
  }
  const size_t n = matched.size();
  size_t str_bytes = 0;
  for (const auto* a : matched) str_bytes += (strlen(a->name) + 1) * 2;
  u8* blk = (u8*)calloc(1, n * 16 + str_bytes + 16);
  if (!blk) return 0xC0000017u;
  u8* sptr = blk + n * 16;
  for (size_t i = 0; i < n; ++i) {
    const char* nm = matched[i]->name;
    const size_t slen = strlen(nm);
    u16* dst = (u16*)sptr;
    for (size_t j = 0; j <= slen; ++j) dst[j] = (u16)(u8)nm[j];
    const uintptr_t p = (uintptr_t)dst;
    const u32 cls = matched[i]->cls;
    const u32 fl = 0;
    memcpy(blk + i * 16 + 0, &p, 8);
    memcpy(blk + i * 16 + 8, &cls, 4);
    memcpy(blk + i * 16 + 12, &fl, 4);
    sptr += (slen + 1) * 2;
  }
  *alg_count = (u32)n;
  *alg_list = blk;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptDuplicateKey(void* key, void** new_key,
                                         u8* key_obj, u32 cb_key_obj,
                                         u32 flags) {
  (void)key_obj; (void)cb_key_obj; (void)flags;
  if (!new_key) return 0xC000000Du;
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k) return 0xC0000008u;
  auto* dup = new bcrypt_key_obj(*k);
  *new_key = dup;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptDestroySecret(void* secret) {
  bcrypt_secret_obj* sec = bcrypt_secret_from(secret);
  if (!sec) return 0xC0000008u;
  if (!sec->secret.empty())
    memset(sec->secret.data(), 0, sec->secret.size());
  delete sec;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptRegisterConfigChangeNotify(void** hevent) {
  if (!hevent) return 0xC000000Du;
  *hevent = (void*)(uintptr_t)0xBC900001u;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptUnregisterConfigChangeNotify(void* hevent) {
  (void)hevent;
  return 0;
}

u32 TRT_GUEST_ABI trt_BCryptImportKeyPair(void* alg, void* import_key,
                                          const u16* blob_type, void** out_key,
                                          const u8* in, u32 cb_in, u32 flags);
u32 TRT_GUEST_ABI trt_BCryptVerifySignature(void* key, void* padding,
                                            const u8* hash, u32 cb_hash,
                                            const u8* sig, u32 cb_sig,
                                            u32 flags);
u32 TRT_GUEST_ABI trt_BCryptSignHash(void* key, void* padding,
                                     const u8* hash, u32 cb_hash, u8* out,
                                     u32 cb_out, u32* cb_res, u32 flags);
u32 TRT_GUEST_ABI trt_BCryptGenerateKeyPair(void* alg, void** out_key,
                                            u32 key_length, u32 flags);
u32 TRT_GUEST_ABI trt_BCryptFinalizeKeyPair(void* key, u32 flags);
u32 TRT_GUEST_ABI trt_BCryptSecretAgreement(void* priv, void* pub,
                                            void** out_secret, u32 flags);
u32 TRT_GUEST_ABI trt_BCryptDeriveKey(void* secret, const u16* kdf,
                                      void* params, u8* out, u32 cb_out,
                                      u32* cb_res, u32 flags);
u32 TRT_GUEST_ABI trt_BCryptKeyDerivation(void* key, void* params, u8* out,
                                          u32 cb_out, u32* cb_res, u32 flags);

int trt_bridge_register_bcrypt(void) {
  static const trt_named_fn k_bcrypt_fns[] = {
      {"BCryptOpenAlgorithmProvider", (void*)&trt_BCryptOpenAlgorithmProvider},
      {"BCryptCloseAlgorithmProvider", (void*)&trt_BCryptCloseAlgorithmProvider},
      {"BCryptGenRandom", (void*)&trt_BCryptGenRandom},
      {"BCryptGetProperty", (void*)&trt_BCryptGetProperty},
      {"BCryptCreateHash", (void*)&trt_BCryptCreateHash},
      {"BCryptHashData", (void*)&trt_BCryptHashData},
      {"BCryptFinishHash", (void*)&trt_BCryptFinishHash},
      {"BCryptDestroyHash", (void*)&trt_BCryptDestroyHash},
      {"BCryptHash", (void*)&trt_BCryptHash},
      {"BCryptSetProperty", (void*)&trt_BCryptSetProperty},
      {"BCryptGenerateSymmetricKey", (void*)&trt_BCryptGenerateSymmetricKey},
      {"BCryptDestroyKey", (void*)&trt_BCryptDestroyKey},
      {"BCryptImportKey", (void*)&trt_BCryptImportKey},
      {"BCryptExportKey", (void*)&trt_BCryptExportKey},
      {"BCryptEncrypt", (void*)&trt_BCryptEncrypt},
      {"BCryptDecrypt", (void*)&trt_BCryptDecrypt},
      {"BCryptDuplicateHash", (void*)&trt_BCryptDuplicateHash},
      {"BCryptDeriveKeyPBKDF2", (void*)&trt_BCryptDeriveKeyPBKDF2},
      {"BCryptFreeBuffer", (void*)&trt_BCryptFreeBuffer},
      {"BCryptEnumAlgorithms", (void*)&trt_BCryptEnumAlgorithms},
      {"BCryptDuplicateKey", (void*)&trt_BCryptDuplicateKey},
      {"BCryptDestroySecret", (void*)&trt_BCryptDestroySecret},
      {"BCryptRegisterConfigChangeNotify",
       (void*)&trt_BCryptRegisterConfigChangeNotify},
      {"BCryptUnregisterConfigChangeNotify",
       (void*)&trt_BCryptUnregisterConfigChangeNotify},
      {"BCryptImportKeyPair", (void*)&trt_BCryptImportKeyPair},
      {"BCryptVerifySignature", (void*)&trt_BCryptVerifySignature},
      {"BCryptSignHash", (void*)&trt_BCryptSignHash},
      {"BCryptGenerateKeyPair", (void*)&trt_BCryptGenerateKeyPair},
      {"BCryptFinalizeKeyPair", (void*)&trt_BCryptFinalizeKeyPair},
      {"BCryptSecretAgreement", (void*)&trt_BCryptSecretAgreement},
      {"BCryptDeriveKey", (void*)&trt_BCryptDeriveKey},
      {"BCryptKeyDerivation", (void*)&trt_BCryptKeyDerivation},
  };
  trt_module_register("bcrypt.dll", TRT_ROUTE_BUILTIN, k_bcrypt_fns,
                      (int)(sizeof(k_bcrypt_fns) / sizeof(k_bcrypt_fns[0])));
  return 0;
}

}  // extern "C"

namespace {

// ---- X.509 DER parser + cert_info (real) ----
// Minimal DER reader for X.509 certificates (Wine crypt32 / OpenSSL layout).
// Only the tags certificates use: SEQUENCE/SET/INTEGER/OID/NULL/BIT STRING/
// OCTET STRING/UTCTime/GeneralizedTime/string forms/context [0]/[3].
struct der_tlv {
  u8 tag = 0;
  const u8* value = nullptr;
  u32 len = 0;
  const u8* next = nullptr;  // past this TLV
};

bool der_read(const u8* p, const u8* end, der_tlv* out) {
  if (!p || !out || p + 2 > end) return false;
  out->tag = p[0];
  u32 len = 0;
  const u8* q = p + 1;
  if ((*q & 0x80) == 0) {
    len = *q++;
  } else {
    const u32 nbytes = *q++ & 0x7F;
    if (nbytes == 0 || nbytes > 4 || q + nbytes > end) return false;
    for (u32 i = 0; i < nbytes; ++i) len = (len << 8) | *q++;
  }
  if (q + len > end) return false;
  out->value = q;
  out->len = len;
  out->next = q + len;
  return true;
}

std::string der_oid_string(const u8* v, u32 len) {
  if (!v || len == 0) return "";
  std::string o = std::to_string(v[0] / 40) + "." + std::to_string(v[0] % 40);
  u64 acc = 0;
  for (u32 i = 1; i < len; ++i) {
    acc = (acc << 7) | (v[i] & 0x7F);
    if ((v[i] & 0x80) == 0) {
      o += "." + std::to_string(acc);
      acc = 0;
    }
  }
  return o;
}

// Decode a DER string value (Printable/UTF8/IA5/Teletex/BMP) to UTF-8.
std::string der_string_to_utf8(u8 tag, const u8* v, u32 len) {
  if (!v) return "";
  if (tag == 0x1E) {  // BMPString (UTF-16BE)
    std::string o;
    for (u32 i = 0; i + 1 < len; i += 2) {
      u32 cp = ((u32)v[i] << 8) | v[i + 1];
      if (cp < 0x80) o += (char)cp;
      else if (cp < 0x800) {
        o += (char)(0xC0 | (cp >> 6));
        o += (char)(0x80 | (cp & 0x3F));
      } else {
        o += (char)(0xE0 | (cp >> 12));
        o += (char)(0x80 | ((cp >> 6) & 0x3F));
        o += (char)(0x80 | (cp & 0x3F));
      }
    }
    return o;
  }
  // PrintableString / UTF8String / IA5String / TeletexString: already
  // byte-compatible with UTF-8 for the ASCII names certificates carry.
  return std::string((const char*)v, len);
}

struct cert_ext {
  std::string oid;
  bool critical = false;
  std::vector<u8> value;  // OCTET STRING contents
};

struct cert_name_attr {
  std::string oid;
  std::string value;  // UTF-8
};

struct cert_info {
  bool valid = false;
  u32 version = 0;
  std::vector<u8> serial;       // INTEGER bytes (no leading zero)
  std::string sig_alg_oid;
  std::vector<cert_name_attr> issuer;
  std::vector<cert_name_attr> subject;
  std::string not_before;       // "YYMMDDHHMMSSZ" / "YYYYMMDDHHMMSSZ"
  std::string not_after;
  std::string pubkey_alg_oid;
  std::vector<u8> pubkey_modulus;   // RSA modulus (no leading zero)
  std::vector<u8> pubkey_exponent;  // RSA exponent
  std::vector<u8> pubkey_ec_point;  // EC public point
  std::string pubkey_ec_curve_oid;
  std::vector<cert_ext> extensions;
  std::vector<u8> tbs;          // raw TBSCertificate bytes
  std::vector<u8> signature;    // raw signature bytes
  std::string sig_hash_oid;     // hash OID from the signature algorithm
  std::vector<u8> issuer_der;   // raw issuer Name DER (for name compare)
  std::vector<u8> subject_der;  // raw subject Name DER
  std::vector<u8> spki_der;     // raw SubjectPublicKeyInfo DER
};

bool cert_parse_name(const u8* p, const u8* end,
                     std::vector<cert_name_attr>* out,
                     std::vector<u8>* raw_der) {
  der_tlv name;
  if (!der_read(p, end, &name) || name.tag != 0x30) return false;
  if (raw_der) raw_der->assign(p, name.next);
  const u8* q = name.value;
  const u8* qend = name.value + name.len;
  while (q < qend) {
    der_tlv set;
    if (!der_read(q, qend, &set) || set.tag != 0x31) return false;
    const u8* r = set.value;
    const u8* rend = set.value + set.len;
    while (r < rend) {
      der_tlv atv;
      if (!der_read(r, rend, &atv) || atv.tag != 0x30) return false;
      der_tlv oid, val;
      if (!der_read(atv.value, atv.value + atv.len, &oid) || oid.tag != 0x06)
        return false;
      if (!der_read(oid.next, atv.value + atv.len, &val)) return false;
      cert_name_attr a;
      a.oid = der_oid_string(oid.value, oid.len);
      a.value = der_string_to_utf8(val.tag, val.value, val.len);
      out->push_back(a);
      r = atv.next;
    }
    q = set.next;
  }
  return true;
}

std::string cert_name_to_string(const std::vector<cert_name_attr>& name) {
  // RDN display, most-specific first (CN, OU, O, ..., C), like Windows.
  std::string o;
  for (auto it = name.rbegin(); it != name.rend(); ++it) {
    std::string label = it->oid;
    if (it->oid == "2.5.4.3") label = "CN";
    else if (it->oid == "2.5.4.6") label = "C";
    else if (it->oid == "2.5.4.7") label = "L";
    else if (it->oid == "2.5.4.8") label = "S";
    else if (it->oid == "2.5.4.10") label = "O";
    else if (it->oid == "2.5.4.11") label = "OU";
    else if (it->oid == "2.5.4.5") label = "SERIALNUMBER";
    else if (it->oid == "1.2.840.113549.1.9.1") label = "E";
    if (!o.empty()) o += ", ";
    o += label + "=" + it->value;
  }
  return o;
}

// "YYMMDDHHMMSSZ" or "YYYYMMDDHHMMSSZ" -> FILETIME (100ns since 1601).
u64 cert_time_to_filetime(const std::string& s) {
  if (s.size() < 11) return 0;
  int year, mon, day, hour, min, sec;
  size_t off = 0;
  if (s.size() >= 15 && s[0] >= '1' && s[0] <= '2' && s[1] >= '9') {
    year = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 +
           (s[3] - '0');
    off = 4;
  } else {
    year = 2000 + (s[0] - '0') * 10 + (s[1] - '0');
    if (year >= 2050) year -= 100;
    off = 2;
  }
  mon = (s[off] - '0') * 10 + (s[off + 1] - '0');
  day = (s[off + 2] - '0') * 10 + (s[off + 3] - '0');
  hour = (s[off + 4] - '0') * 10 + (s[off + 5] - '0');
  min = (s[off + 6] - '0') * 10 + (s[off + 7] - '0');
  sec = (s[off + 8] - '0') * 10 + (s[off + 9] - '0');
  // days since civil (Howard Hinnant's algorithm), then to 1601 epoch.
  const int y = (mon <= 2) ? year - 1 : year;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned mp = (unsigned)((mon + 9) % 12);
  const unsigned doy = (153 * mp + 2) / 5 + (unsigned)day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const long long days = (long long)era * 146097 + (long long)doe - 719468;
  const long long unix = days * 86400ll + hour * 3600 + min * 60 + sec;
  return (u64)(unix + 11644473600ll) * 10000000ull;
}

bool cert_parse(const u8* der, u32 len, cert_info* out) {
  if (!der || !out || len < 10) return false;
  const u8* end = der + len;
  der_tlv cert;
  if (!der_read(der, end, &cert) || cert.tag != 0x30) return false;
  der_tlv tbs, sig_alg, sig;
  if (!der_read(cert.value, cert.value + cert.len, &tbs) || tbs.tag != 0x30)
    return false;
  if (!der_read(tbs.next, cert.value + cert.len, &sig_alg) ||
      sig_alg.tag != 0x30)
    return false;
  if (!der_read(sig_alg.next, cert.value + cert.len, &sig) ||
      sig.tag != 0x03)
    return false;
  // The raw TBS TLV spans from cert.value to tbs.next (the signature
  // is verified over exactly these bytes).
  out->tbs.assign(cert.value, tbs.next);
  if (sig.len < 1) return false;
  out->signature.assign(sig.value + 1, sig.value + sig.len);  // skip unused-bits byte
  // Signature algorithm OID + hash.
  {
    der_tlv oid;
    if (!der_read(sig_alg.value, sig_alg.value + sig_alg.len, &oid) ||
        oid.tag != 0x06)
      return false;
    out->sig_alg_oid = der_oid_string(oid.value, oid.len);
    // hash OID by signature algorithm
    if (out->sig_alg_oid == "1.2.840.113549.1.1.5") out->sig_hash_oid = "1.3.14.3.2.26";   // sha1WithRSA -> SHA-1
    else if (out->sig_alg_oid == "1.2.840.113549.1.1.11") out->sig_hash_oid = "2.16.840.1.101.3.4.2.1";  // sha256WithRSA
    else if (out->sig_alg_oid == "1.2.840.113549.1.1.12") out->sig_hash_oid = "2.16.840.1.101.3.4.2.2";  // sha384WithRSA
    else if (out->sig_alg_oid == "1.2.840.113549.1.1.13") out->sig_hash_oid = "2.16.840.1.101.3.4.2.3";  // sha512WithRSA
    else if (out->sig_alg_oid == "1.2.840.113549.1.1.4") out->sig_hash_oid = "1.2.840.113549.2.5";   // md5WithRSA -> MD5
    else if (out->sig_alg_oid == "1.2.840.10045.4.3.2") out->sig_hash_oid = "2.16.840.1.101.3.4.2.1";  // ecdsa-with-SHA256
    else if (out->sig_alg_oid == "1.2.840.10045.4.3.3") out->sig_hash_oid = "2.16.840.1.101.3.4.2.2";  // ecdsa-with-SHA384
    else if (out->sig_alg_oid == "1.2.840.10045.4.3.4") out->sig_hash_oid = "2.16.840.1.101.3.4.2.3";  // ecdsa-with-SHA512
    else if (out->sig_alg_oid == "1.2.840.10045.4.3.1") out->sig_hash_oid = "1.3.14.3.2.26";   // ecdsa-with-SHA1
  }
  // TBSCertificate fields.
  const u8* p = tbs.value;
  const u8* tend = tbs.value + tbs.len;
  der_tlv f;
  // Optional [0] version.
  if (!der_read(p, tend, &f)) return false;
  if (f.tag == 0xA0) {
    der_tlv v;
    if (!der_read(f.value, f.value + f.len, &v) || v.tag != 0x02) return false;
    out->version = 0;
    for (u32 i = 0; i < v.len; ++i) out->version = (out->version << 8) | v.value[i];
    p = f.next;
    if (!der_read(p, tend, &f)) return false;
  } else {
    out->version = 0;  // v1
  }
  // serialNumber INTEGER
  if (f.tag != 0x02) return false;
  {
    const u8* s = f.value;
    u32 n = f.len;
    while (n > 1 && s[0] == 0) { ++s; --n; }  // strip leading zero
    out->serial.assign(s, s + n);
  }
  p = f.next;
  // signature AlgorithmIdentifier (skip, already have it from the outer)
  if (!der_read(p, tend, &f) || f.tag != 0x30) return false;
  p = f.next;
  // issuer Name
  if (!cert_parse_name(p, tend, &out->issuer, &out->issuer_der)) return false;
  {
    der_tlv n;
    der_read(p, tend, &n);
    p = n.next;
  }
  // validity SEQUENCE { notBefore, notAfter }
  if (!der_read(p, tend, &f) || f.tag != 0x30) return false;
  {
    der_tlv nb, na;
    if (!der_read(f.value, f.value + f.len, &nb)) return false;
    if (!der_read(nb.next, f.value + f.len, &na)) return false;
    out->not_before.assign((const char*)nb.value, nb.len);
    out->not_after.assign((const char*)na.value, na.len);
  }
  p = f.next;
  // subject Name
  if (!cert_parse_name(p, tend, &out->subject, &out->subject_der)) return false;
  {
    der_tlv n;
    der_read(p, tend, &n);
    p = n.next;
  }
  // subjectPublicKeyInfo SEQUENCE { algorithm, subjectPublicKey BIT STRING }
  {
    der_tlv spki;
    if (!der_read(p, tend, &spki) || spki.tag != 0x30) return false;
    out->spki_der.assign(p, spki.next);
    der_tlv alg, key;
    if (!der_read(spki.value, spki.value + spki.len, &alg) || alg.tag != 0x30)
      return false;
    der_tlv aoid;
    if (!der_read(alg.value, alg.value + alg.len, &aoid) || aoid.tag != 0x06)
      return false;
    out->pubkey_alg_oid = der_oid_string(aoid.value, aoid.len);
    // EC parameters live in the algorithm params (OID).
    if (out->pubkey_alg_oid == "1.2.840.10045.2.1") {
      der_tlv params;
      if (der_read(aoid.next, alg.value + alg.len, &params) &&
          params.tag == 0x06)
        out->pubkey_ec_curve_oid = der_oid_string(params.value, params.len);
    }
    if (!der_read(alg.next, spki.value + spki.len, &key) || key.tag != 0x03)
      return false;
    if (key.len < 1) return false;
    const u8* kb = key.value + 1;  // skip unused-bits byte
    const u32 klen = key.len - 1;
    if (out->pubkey_alg_oid == "1.2.840.113549.1.1.1") {  // RSA
      der_tlv rsakey, mod, exp;
      if (!der_read(kb, kb + klen, &rsakey) || rsakey.tag != 0x30) return false;
      if (!der_read(rsakey.value, rsakey.value + rsakey.len, &mod) ||
          mod.tag != 0x02)
        return false;
      if (!der_read(mod.next, rsakey.value + rsakey.len, &exp) ||
          exp.tag != 0x02)
        return false;
      const u8* m = mod.value;
      u32 mn = mod.len;
      while (mn > 1 && m[0] == 0) { ++m; --mn; }
      out->pubkey_modulus.assign(m, m + mn);
      const u8* e = exp.value;
      u32 en = exp.len;
      while (en > 1 && e[0] == 0) { ++e; --en; }
      out->pubkey_exponent.assign(e, e + en);
    } else if (out->pubkey_alg_oid == "1.2.840.10045.2.1") {  // EC
      out->pubkey_ec_point.assign(kb, kb + klen);
    }
    p = spki.next;
  }
  // Optional [1]/[2] unique ids, then [3] extensions.
  while (p < tend) {
    if (!der_read(p, tend, &f)) return false;
    if (f.tag == 0xA3) {  // extensions [3] EXPLICIT SEQUENCE
      der_tlv exts;
      if (!der_read(f.value, f.value + f.len, &exts) || exts.tag != 0x30)
        return false;
      const u8* q = exts.value;
      const u8* qend = exts.value + exts.len;
      while (q < qend) {
        der_tlv ext;
        if (!der_read(q, qend, &ext) || ext.tag != 0x30) return false;
        der_tlv eoid, eval;
        if (!der_read(ext.value, ext.value + ext.len, &eoid) ||
            eoid.tag != 0x06)
          return false;
        cert_ext ce;
        ce.oid = der_oid_string(eoid.value, eoid.len);
        const u8* v = eoid.next;
        der_tlv maybe_bool;
        if (der_read(v, ext.value + ext.len, &maybe_bool) &&
            maybe_bool.tag == 0x01) {
          ce.critical = maybe_bool.len > 0 && maybe_bool.value[0] != 0;
          v = maybe_bool.next;
        }
        if (!der_read(v, ext.value + ext.len, &eval) || eval.tag != 0x04)
          return false;
        ce.value.assign(eval.value, eval.value + eval.len);
        out->extensions.push_back(ce);
        q = ext.next;
      }
    }
    p = f.next;
  }
  out->valid = true;
  return true;
}

const cert_ext* cert_find_ext(const cert_info& info, const char* oid) {
  for (const cert_ext& e : info.extensions)
    if (e.oid == oid) return &e;
  return nullptr;
}

// One-shot hash (MD5 / SHA-1 / SHA-256) over a buffer.
bool cert_hash(u32 alg, const u8* data, u32 len, u8* out) {
  if (!data || !out) return false;
  trt_hash_ctx ctx;
  trt_hash_init(&ctx, alg);
  trt_hash_update(&ctx, data, len);
  trt_hash_final(&ctx, out);
  return true;
}

// ---- Minimal bignum for RSA signature verification (self-contained) ----
// Limbs are u32 little-endian. Only what PKCS#1 v1.5 verify needs: multiply,
// shift-and-subtract mod, square-and-multiply modpow. The exponent is small
// (3 / 17 / 65537), so ~17 modmuls per verify — fast even with the simple
// bit-by-bit reduction. No platform dependency: works on the console and in
// the Linux gate alike.
using bn_limbs = std::vector<u32>;

bn_limbs bn_from_be(const u8* bytes, u32 len) {
  bn_limbs a;
  for (u32 i = 0; i < len; ++i) {
    const u32 limb = i / 4;
    if (a.size() <= limb) a.push_back(0);
    a[limb] |= (u32)bytes[len - 1 - i] << ((i % 4) * 8);
  }
  while (!a.empty() && a.back() == 0) a.pop_back();
  return a;
}

std::vector<u8> bn_to_be(const bn_limbs& a, u32 out_len) {
  std::vector<u8> o(out_len, 0);
  for (u32 i = 0; i < a.size() * 4 && i < out_len; ++i) {
    const u32 limb = i / 4;
    o[out_len - 1 - i] = (u8)(a[limb] >> ((i % 4) * 8));
  }
  return o;
}

int bn_cmp(const bn_limbs& a, const bn_limbs& b) {
  if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
  for (size_t i = a.size(); i-- > 0;) {
    if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  }
  return 0;
}

bn_limbs bn_sub(const bn_limbs& a, const bn_limbs& b) {  // requires a >= b
  bn_limbs r = a;
  u64 borrow = 0;
  for (size_t i = 0; i < r.size(); ++i) {
    const u64 bv = i < b.size() ? b[i] : 0;
    const u64 cur = (u64)r[i] - bv - borrow;
    r[i] = (u32)cur;
    borrow = (cur >> 63) & 1;  // 1 when the subtraction borrowed
  }
  while (!r.empty() && r.back() == 0) r.pop_back();
  return r;
}

bn_limbs bn_mul(const bn_limbs& a, const bn_limbs& b) {
  if (a.empty() || b.empty()) return {};
  bn_limbs r(a.size() + b.size(), 0);
  for (size_t i = 0; i < a.size(); ++i) {
    u64 carry = 0;
    for (size_t j = 0; j < b.size(); ++j) {
      const u64 cur = (u64)a[i] * b[j] + r[i + j] + carry;
      r[i + j] = (u32)cur;
      carry = cur >> 32;
    }
    size_t k = i + b.size();
    while (carry) {
      const u64 cur = (u64)r[k] + carry;
      r[k] = (u32)cur;
      carry = cur >> 32;
      ++k;
    }
  }
  while (!r.empty() && r.back() == 0) r.pop_back();
  return r;
}

bool bn_bit(const bn_limbs& a, u32 i) {
  const u32 limb = i / 32;
  if (limb >= a.size()) return false;
  return (a[limb] >> (i % 32)) & 1;
}

u32 bn_bits(const bn_limbs& a) {
  if (a.empty()) return 0;
  u32 n = (u32)(a.size() - 1) * 32;
  u32 top = a.back();
  while (top) { ++n; top >>= 1; }
  return n;
}

bn_limbs bn_mod(const bn_limbs& a, const bn_limbs& n) {
  if (bn_cmp(a, n) < 0) return a;
  bn_limbs rem;
  const u32 bits = bn_bits(a);
  for (u32 i = bits; i-- > 0;) {
    // rem = rem * 2 + bit_i(a)
    u32 carry = bn_bit(a, i) ? 1 : 0;
    for (size_t j = 0; j < rem.size(); ++j) {
      const u64 cur = ((u64)rem[j] << 1) | carry;
      rem[j] = (u32)cur;
      carry = (u32)(cur >> 32);
    }
    if (carry) rem.push_back(carry);
    if (bn_cmp(rem, n) >= 0) rem = bn_sub(rem, n);
  }
  return rem;
}

bn_limbs bn_modpow(const bn_limbs& base, const bn_limbs& exp,
                   const bn_limbs& mod) {
  bn_limbs result = {1};
  bn_limbs b = bn_mod(base, mod);
  const u32 bits = bn_bits(exp);
  for (u32 i = 0; i < bits; ++i) {
    if (bn_bit(exp, i)) result = bn_mod(bn_mul(result, b), mod);
    if (i + 1 < bits) b = bn_mod(bn_mul(b, b), mod);
  }
  return result;
}

// Verify an RSA PKCS#1 v1.5 signature: sig^e mod n must equal the DigestInfo
// for (hash_alg, hash(tbs)). Returns true on a match.
bool rsa_verify_pkcs1(const std::vector<u8>& modulus,
                      const std::vector<u8>& exponent,
                      const std::vector<u8>& signature,
                      const std::vector<u8>& tbs, const std::string& hash_oid) {
  if (modulus.empty() || exponent.empty() || signature.empty() || tbs.empty())
    return false;
  u32 hash_alg = 0;
  std::vector<u8> digest_info_prefix;
  if (hash_oid == "1.3.14.3.2.26") {  // SHA-1
    hash_alg = TRT_HASH_SHA1;
    digest_info_prefix = {0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2b,
                          0x0e, 0x03, 0x02, 0x1a, 0x05, 0x00, 0x04, 0x14};
  } else if (hash_oid == "2.16.840.1.101.3.4.2.1") {  // SHA-256
    hash_alg = TRT_HASH_SHA256;
    digest_info_prefix = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86,
                          0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05,
                          0x00, 0x04, 0x20};
  } else if (hash_oid == "2.16.840.1.101.3.4.2.2") {  // SHA-384
    hash_alg = TRT_HASH_SHA384;
    digest_info_prefix = {0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86,
                          0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02, 0x05,
                          0x00, 0x04, 0x30};
  } else if (hash_oid == "2.16.840.1.101.3.4.2.3") {  // SHA-512
    hash_alg = TRT_HASH_SHA512;
    digest_info_prefix = {0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86,
                          0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03, 0x05,
                          0x00, 0x04, 0x40};
  } else if (hash_oid == "1.2.840.113549.2.5") {  // MD5 (legacy certs)
    hash_alg = TRT_HASH_MD5;
    digest_info_prefix = {0x30, 0x20, 0x30, 0x0c, 0x06, 0x08, 0x2a, 0x86,
                          0x48, 0x86, 0xf7, 0x0d, 0x02, 0x05, 0x05, 0x00,
                          0x04, 0x10};
  } else {
    return false;  // unknown: not verified (never claim success)
  }
  u8 hash[64];
  if (!cert_hash(hash_alg, tbs.data(), (u32)tbs.size(), hash)) return false;
  const u32 hlen = trt_hash_digest_len(hash_alg);
  // Expected encoded message: 0x00 0x01 0xFF... 0x00 DigestInfo.
  const u32 k = (u32)modulus.size();
  if (signature.size() != k) return false;
  if (k < digest_info_prefix.size() + hlen + 11) return false;
  std::vector<u8> expected(k, 0);
  expected[0] = 0x00;
  expected[1] = 0x01;
  const u32 pad_len = k - digest_info_prefix.size() - hlen - 3;
  for (u32 i = 0; i < pad_len; ++i) expected[2 + i] = 0xFF;
  expected[2 + pad_len] = 0x00;
  memcpy(expected.data() + 3 + pad_len, digest_info_prefix.data(),
         digest_info_prefix.size());
  memcpy(expected.data() + 3 + pad_len + digest_info_prefix.size(), hash, hlen);
  const bn_limbs n = bn_from_be(modulus.data(), (u32)modulus.size());
  const bn_limbs e = bn_from_be(exponent.data(), (u32)exponent.size());
  const bn_limbs s = bn_from_be(signature.data(), (u32)signature.size());
  const bn_limbs m = bn_modpow(s, e, n);
  const std::vector<u8> got = bn_to_be(m, k);
  return got == expected;
}


// ---- R12: RSA digest verify (PKCS#1 v1.5 + PSS), RSA encrypt
// (PKCS#1 v1.5 + OAEP), ECDSA verify (P-256/384/521). Public keys only:
// no private material is imported, generated or stored, so signing and
// decryption named-fail in the wrappers below. Verification is exact
// bignum math -- a bad signature returns STATUS_INVALID_SIGNATURE, never
// a fake success.

bn_limbs bn_add(const bn_limbs& a, const bn_limbs& b) {
  bn_limbs r(std::max(a.size(), b.size()) + 1, 0);
  u64 carry = 0;
  for (size_t i = 0; i < r.size(); ++i) {
    const u64 cur = carry + (i < a.size() ? a[i] : 0) +
                    (i < b.size() ? b[i] : 0);
    r[i] = (u32)cur;
    carry = cur >> 32;
  }
  while (!r.empty() && r.back() == 0) r.pop_back();
  return r;
}
bn_limbs bn_addmod(const bn_limbs& a, const bn_limbs& b, const bn_limbs& p) {
  bn_limbs r = bn_add(a, b);
  if (bn_cmp(r, p) >= 0) r = bn_sub(r, p);
  return r;
}
bn_limbs bn_submod(const bn_limbs& a, const bn_limbs& b, const bn_limbs& p) {
  if (bn_cmp(a, b) >= 0) return bn_sub(a, b);
  return bn_sub(bn_add(a, p), b);
}
bn_limbs bn_mulmod(const bn_limbs& a, const bn_limbs& b, const bn_limbs& p) {
  if (a.empty() || b.empty()) return {};
  return bn_mod(bn_mul(a, b), p);
}
bn_limbs bn_invmod_prime(const bn_limbs& a, const bn_limbs& p) {
  // Fermat: a^(p-2) mod p (p prime: curve field and group order).
  return bn_modpow(a, bn_sub(p, bn_limbs{2}), p);
}
bn_limbs bn_from_hex(const char* hex) {
  std::vector<u8> bytes;
  int hi = -1;
  for (const char* c = hex; *c; ++c) {
    int v;
    if (*c >= '0' && *c <= '9') v = *c - '0';
    else if (*c >= 'a' && *c <= 'f') v = *c - 'a' + 10;
    else if (*c >= 'A' && *c <= 'F') v = *c - 'A' + 10;
    else continue;
    if (hi < 0) hi = v;
    else { bytes.push_back((u8)((hi << 4) | v)); hi = -1; }
  }
  return bn_from_be(bytes.data(), (u32)bytes.size());
}
bn_limbs bn_shr(const bn_limbs& a, u32 bits) {
  bn_limbs r;
  const u32 limbs = bits / 32, rem = bits % 32;
  for (size_t i = limbs; i < a.size(); ++i) {
    u32 v = a[i] >> rem;
    if (rem && i + 1 < a.size()) v |= a[i + 1] << (32 - rem);
    r.push_back(v);
  }
  while (!r.empty() && r.back() == 0) r.pop_back();
  return r;
}

struct ec_curve {
  const char* name;
  u32 bits;
  u32 cb_key;
  bn_limbs p, a, b, gx, gy, n;
};
const ec_curve* ec_curve_by_name(const std::string& name_in) {
  // ECDH_P256 and ECDSA_P256 are the same curve; normalize to the
  // ECDSA spelling the table below uses.
  std::string name = name_in;
  if (name.rfind("ECDH_", 0) == 0) name = "ECDSA_" + name.substr(5);
  static const ec_curve* curves[3] = {nullptr, nullptr, nullptr};
  struct def { const char* name; u32 bits, cb; const char *p,*a,*b,*gx,*gy,*n; };
  static const def defs[3] = {
    {"ECDSA_P256", 256, 32,
     "ffffffff00000001000000000000000000000000ffffffffffffffffffffffff",
     "ffffffff00000001000000000000000000000000fffffffffffffffffffffffc",
     "5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b",
     "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296",
     "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5",
     "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551"},
    {"ECDSA_P384", 384, 48,
     "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff0000000000000000ffffffff",
     "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff0000000000000000fffffffc",
     "b3312fa7e23ee7e4988e056be3f82d19181d9c6efe8141120314088f5013875ac656398d8a2ed19d2a85c8edd3ec2aef",
     "aa87ca22be8b05378eb1c71ef320ad746e1d3b628ba79b9859f741e082542a385502f25dbf55296c3a545e3872760ab7",
     "3617de4a96262c6f5d9e98bf9292dc29f8f41dbd289a147ce9da3113b5f0b8c00a60b1ce1d7e819d7a431d7c90ea0e5f",
     "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973"},
    {"ECDSA_P521", 521, 66,
     "01ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
     "01fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffc",
     "0051953eb9618e1c9a1f929a21a0b68540eea2da725b99b315f3b8b489918ef109e156193951ec7e937b1652c0bd3bb1bf073573df883d2c34f1ef451fd46b503f00",
     "00c6858e06b70404e9cd9e3ecb662395b4429c648139053fb521f828af606b4d3dbaa14b5e77efe75928fe1dc127a2ffa8de3348b3c1856a429bf97e7e31c2e5bd66",
     "011839296a789a3bc0045c8a5fb42c7d1bd998f54449579b446817afbd17273e662c97ee72995ef42640c550b9013fad0761353c7086a272c24088be94769fd16650",
     "01fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffa51868783bf2f966b7fcc0148f709a5d03bb5c9b8899c47aebb6fb71e91386409"},
  };
  for (int i = 0; i < 3; ++i) {
    if (name != defs[i].name) continue;
    if (!curves[i]) {
      auto* c = new ec_curve();
      c->name = defs[i].name; c->bits = defs[i].bits; c->cb_key = defs[i].cb;
      c->p = bn_from_hex(defs[i].p); c->a = bn_from_hex(defs[i].a);
      c->b = bn_from_hex(defs[i].b); c->gx = bn_from_hex(defs[i].gx);
      c->gy = bn_from_hex(defs[i].gy); c->n = bn_from_hex(defs[i].n);
      curves[i] = c;
    }
    return curves[i];
  }
  return nullptr;
}

struct ec_jacobian { bn_limbs x, y, z; bool inf = true; };

ec_jacobian ec_double(const ec_curve& c, const ec_jacobian& pt) {
  if (pt.inf || pt.y.empty()) return ec_jacobian{};
  const bn_limbs& p = c.p;
  const bn_limbs y2 = bn_mulmod(pt.y, pt.y, p);
  const bn_limbs s = bn_mulmod(bn_limbs{4}, bn_mulmod(pt.x, y2, p), p);
  const bn_limbs z2 = bn_mulmod(pt.z, pt.z, p);
  const bn_limbs m = bn_addmod(
      bn_mulmod(bn_limbs{3}, bn_mulmod(pt.x, pt.x, p), p),
      bn_mulmod(c.a, bn_mulmod(z2, z2, p), p), p);
  ec_jacobian r;
  r.inf = false;
  r.x = bn_submod(bn_mulmod(m, m, p), bn_addmod(s, s, p), p);
  const bn_limbs y4 = bn_mulmod(y2, y2, p);
  r.y = bn_submod(bn_mulmod(m, bn_submod(s, r.x, p), p),
                  bn_mulmod(bn_limbs{8}, y4, p), p);
  r.z = bn_mulmod(bn_limbs{2}, bn_mulmod(pt.y, pt.z, p), p);
  return r;
}
ec_jacobian ec_add(const ec_curve& c, const ec_jacobian& p1,
                   const ec_jacobian& p2) {
  if (p1.inf) return p2;
  if (p2.inf) return p1;
  const bn_limbs& p = c.p;
  const bn_limbs z1z1 = bn_mulmod(p1.z, p1.z, p);
  const bn_limbs z2z2 = bn_mulmod(p2.z, p2.z, p);
  const bn_limbs u1 = bn_mulmod(p1.x, z2z2, p);
  const bn_limbs u2 = bn_mulmod(p2.x, z1z1, p);
  const bn_limbs s1 = bn_mulmod(p1.y, bn_mulmod(p2.z, z2z2, p), p);
  const bn_limbs s2 = bn_mulmod(p2.y, bn_mulmod(p1.z, z1z1, p), p);
  if (bn_cmp(u1, u2) == 0) {
    if (bn_cmp(s1, s2) != 0) return ec_jacobian{};  // P + (-P)
    return ec_double(c, p1);
  }
  const bn_limbs h = bn_submod(u2, u1, p);
  const bn_limbs i = bn_mulmod(bn_limbs{4}, bn_mulmod(h, h, p), p);
  const bn_limbs j = bn_mulmod(h, i, p);
  const bn_limbs r = bn_mulmod(bn_limbs{2}, bn_submod(s2, s1, p), p);
  const bn_limbs v = bn_mulmod(u1, i, p);
  ec_jacobian out;
  out.inf = false;
  out.x = bn_submod(bn_submod(bn_mulmod(r, r, p), j, p),
                    bn_addmod(v, v, p), p);
  out.y = bn_submod(bn_mulmod(r, bn_submod(v, out.x, p), p),
                    bn_mulmod(bn_limbs{2}, bn_mulmod(s1, j, p), p), p);
  out.z = bn_mulmod(bn_submod(bn_submod(bn_mulmod(bn_addmod(p1.z, p2.z, p),
                                                    bn_addmod(p1.z, p2.z, p), p),
                                        z1z1, p), z2z2, p), h, p);
  return out;
}
ec_jacobian ec_mul(const ec_curve& c, const bn_limbs& qx, const bn_limbs& qy,
                   const bn_limbs& scalar) {
  ec_jacobian result;  // infinity
  ec_jacobian addend{qx, qy, bn_limbs{1}, false};
  const u32 bits = bn_bits(scalar);
  for (u32 i = 0; i < bits; ++i) {
    if (bn_bit(scalar, i)) result = ec_add(c, result, addend);
    if (i + 1 < bits) addend = ec_double(c, addend);
  }
  return result;
}
bool ec_on_curve(const ec_curve& c, const bn_limbs& x, const bn_limbs& y) {
  if (bn_cmp(x, c.p) >= 0 || bn_cmp(y, c.p) >= 0) return false;
  const bn_limbs lhs = bn_mulmod(y, y, c.p);
  const bn_limbs rhs = bn_addmod(
      bn_addmod(bn_mulmod(bn_mulmod(x, x, c.p), x, c.p),
                bn_mulmod(c.a, x, c.p), c.p), c.b, c.p);
  return bn_cmp(lhs, rhs) == 0;
}
// Exact ECDSA verification. hash is the message digest; sig is r||s
// (cb_key bytes each) or explicit r/s byte strings when sig is null.
bool ecdsa_verify_digest(const ec_curve& c, const u8* qx, const u8* qy,
                         const u8* hash, u32 cb_hash,
                         const u8* r_bytes, u32 cb_r,
                         const u8* s_bytes, u32 cb_s) {
  if (!qx || !qy || !hash || !cb_hash || !r_bytes || !s_bytes) return false;
  const bn_limbs qxb = bn_from_be(qx, c.cb_key);
  const bn_limbs qyb = bn_from_be(qy, c.cb_key);
  if (!ec_on_curve(c, qxb, qyb)) return false;
  const bn_limbs r = bn_from_be(r_bytes, cb_r);
  const bn_limbs s = bn_from_be(s_bytes, cb_s);
  if (r.empty() || s.empty() || bn_cmp(r, c.n) >= 0 || bn_cmp(s, c.n) >= 0)
    return false;
  bn_limbs e = bn_from_be(hash, cb_hash);
  const u32 ebits = bn_bits(e);
  if (ebits > c.bits) e = bn_shr(e, ebits - c.bits);
  const bn_limbs w = bn_invmod_prime(s, c.n);
  const bn_limbs u1 = bn_mulmod(e, w, c.n);
  const bn_limbs u2 = bn_mulmod(r, w, c.n);
  const ec_jacobian pt = ec_add(c, ec_mul(c, c.gx, c.gy, u1),
                                   ec_mul(c, qxb, qyb, u2));
  if (pt.inf || pt.z.empty()) return false;
  const bn_limbs zinv = bn_invmod_prime(pt.z, c.p);
  const bn_limbs x = bn_mulmod(pt.x, bn_mulmod(zinv, zinv, c.p), c.p);
  return bn_cmp(bn_mod(x, c.n), r) == 0;
}

// ---- EC private-key operations (ECDSA sign / ECDH agreement) ----
// Scalar multiplication reuses the Jacobian ec_mul above; it is not
// constant-time (same posture as the existing verify path), which is
// parked hardening, not a correctness claim.
bool ec_to_affine(const ec_curve& c, const ec_jacobian& pt, bn_limbs* x,
                  bn_limbs* y) {
  if (pt.inf || pt.z.empty()) return false;
  const bn_limbs zinv = bn_invmod_prime(pt.z, c.p);
  const bn_limbs zinv2 = bn_mulmod(zinv, zinv, c.p);
  *x = bn_mulmod(pt.x, zinv2, c.p);
  *y = bn_mulmod(pt.y, bn_mulmod(zinv2, zinv, c.p), c.p);
  return true;
}
bool ec_pub_from_private(const ec_curve& c, const bn_limbs& d,
                         std::vector<u8>* x, std::vector<u8>* y) {
  bn_limbs ax, ay;
  if (!ec_to_affine(c, ec_mul(c, c.gx, c.gy, d), &ax, &ay)) return false;
  *x = bn_to_be(ax, c.cb_key);
  *y = bn_to_be(ay, c.cb_key);
  return true;
}
// Uniform scalar in [1, n-1] from the real CSPRNG (rand_s on console,
// /dev/urandom on host) with rejection sampling; excess bits above the
// curve order (P-521: 66-byte field) are masked before the range check.
bn_limbs ec_random_scalar(const ec_curve& c, std::vector<u8>* bytes_out) {
  for (;;) {
    std::vector<u8> buf(c.cb_key);
    trt_csprng_fill(buf.data(), c.cb_key);
    const u32 excess = c.cb_key * 8 - c.bits;
    if (excess) buf[0] &= (u8)(0xFFu >> excess);
    const bn_limbs d = bn_from_be(buf.data(), c.cb_key);
    if (!d.empty() && bn_cmp(d, c.n) < 0) {
      if (bytes_out) *bytes_out = bn_to_be(d, c.cb_key);
      return d;
    }
  }
}

u32 hash_alg_from_name(const u16* name) {
  if (!name) return 0;
  if (utf16_ieq_ascii(name, "SHA1")) return TRT_HASH_SHA1;
  if (utf16_ieq_ascii(name, "SHA256")) return TRT_HASH_SHA256;
  if (utf16_ieq_ascii(name, "SHA384")) return TRT_HASH_SHA384;
  if (utf16_ieq_ascii(name, "SHA512")) return TRT_HASH_SHA512;
  if (utf16_ieq_ascii(name, "MD5")) return TRT_HASH_MD5;
  return 0;
}
u32 hash_alg_from_oid(const std::string& oid) {
  if (oid == "1.3.14.3.2.26") return TRT_HASH_SHA1;
  if (oid == "2.16.840.1.101.3.4.2.1") return TRT_HASH_SHA256;
  if (oid == "2.16.840.1.101.3.4.2.2") return TRT_HASH_SHA384;
  if (oid == "2.16.840.1.101.3.4.2.3") return TRT_HASH_SHA512;
  if (oid == "1.2.840.113549.2.5") return TRT_HASH_MD5;
  return 0;
}
bool digest_info_prefix(u32 alg, std::vector<u8>* prefix) {
  switch (alg) {
    case TRT_HASH_SHA1:
      *prefix = {0x30,0x21,0x30,0x09,0x06,0x05,0x2b,0x0e,0x03,0x02,0x1a,
                 0x05,0x00,0x04,0x14}; return true;
    case TRT_HASH_SHA256:
      *prefix = {0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,
                 0x03,0x04,0x02,0x01,0x05,0x00,0x04,0x20}; return true;
    case TRT_HASH_SHA384:
      *prefix = {0x30,0x41,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,
                 0x03,0x04,0x02,0x02,0x05,0x00,0x04,0x30}; return true;
    case TRT_HASH_SHA512:
      *prefix = {0x30,0x51,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,
                 0x03,0x04,0x02,0x03,0x05,0x00,0x04,0x40}; return true;
    case TRT_HASH_MD5:
      *prefix = {0x30,0x20,0x30,0x0c,0x06,0x08,0x2a,0x86,0x48,0x86,0xf7,
                 0x0d,0x02,0x05,0x05,0x00,0x04,0x10}; return true;
    default: return false;
  }
}
void mgf1(u32 alg, const u8* seed, u32 cb_seed, u8* out, u32 cb_out) {
  const u32 hlen = trt_hash_digest_len(alg);
  u32 done = 0;
  for (u32 counter = 0; done < cb_out; ++counter) {
    trt_hash_ctx ctx;
    trt_hash_init(&ctx, alg);
    if (cb_seed) trt_hash_update(&ctx, seed, cb_seed);
    u8 be[4]; store_be32(be, counter);
    trt_hash_update(&ctx, be, 4);
    u8 digest[64];
    trt_hash_final(&ctx, digest);
    const u32 take = cb_out - done < hlen ? cb_out - done : hlen;
    memcpy(out + done, digest, take);
    done += take;
  }
}
// RSA public operation: out = in^e mod n as k big-endian bytes.
bool rsa_public_op(const std::vector<u8>& modulus,
                   const std::vector<u8>& exponent,
                   const u8* in, u32 cb_in, std::vector<u8>* out) {
  const u32 k = (u32)modulus.size();
  if (!k || exponent.empty() || cb_in != k) return false;
  const bn_limbs n = bn_from_be(modulus.data(), k);
  const bn_limbs e = bn_from_be(exponent.data(), (u32)exponent.size());
  const bn_limbs m = bn_from_be(in, cb_in);
  if (bn_cmp(m, n) >= 0) return false;
  *out = bn_to_be(bn_modpow(m, e, n), k);
  return true;
}
// Verify RSA signature over a digest. pad_flags: 2=PKCS1, 8=PSS.
bool rsa_verify_digest(const std::vector<u8>& modulus,
                       const std::vector<u8>& exponent, u32 hash_alg,
                       const u8* hash, u32 cb_hash,
                       const u8* sig, u32 cb_sig,
                       u32 pad_flags, u32 salt_len) {
  const u32 hlen = trt_hash_digest_len(hash_alg);
  const u32 k = (u32)modulus.size();
  if (!hlen || cb_hash != hlen || cb_sig != k || !hash || !sig) return false;
  std::vector<u8> em;
  if (!rsa_public_op(modulus, exponent, sig, cb_sig, &em)) return false;
  if (pad_flags == 2) {  // BCRYPT_PAD_PKCS1
    std::vector<u8> prefix;
    if (!digest_info_prefix(hash_alg, &prefix)) return false;
    if (k < prefix.size() + hlen + 11) return false;
    std::vector<u8> expected(k, 0);
    expected[1] = 0x01;
    const u32 pad_len = k - (u32)prefix.size() - hlen - 3;
    for (u32 i = 0; i < pad_len; ++i) expected[2 + i] = 0xFF;
    memcpy(expected.data() + 3 + pad_len, prefix.data(), prefix.size());
    memcpy(expected.data() + 3 + pad_len + prefix.size(), hash, hlen);
    return em == expected;
  }
  if (pad_flags == 8) {  // BCRYPT_PAD_PSS, MGF1 with the same hash
    if (k < hlen + salt_len + 2 || em[k - 1] != 0xBC) return false;
    const u32 mod_bits = bn_bits(bn_from_be(modulus.data(), k));
    const u32 em_bits = mod_bits - 1;
    const u32 em_len = (em_bits + 7) / 8;
    if (em_len > k) return false;
    const u8* em_ptr = em.data() + (k - em_len);
    const u32 db_len = em_len - hlen - 1;
    if (db_len < salt_len + 1) return false;
    const u8 top_mask = (u8)(0xFFu << (8 - (8 * em_len - em_bits)));
    if (em_ptr[0] & top_mask) return false;
    std::vector<u8> db(em_ptr, em_ptr + db_len);
    std::vector<u8> mask(db_len);
    mgf1(hash_alg, em_ptr + db_len, hlen, mask.data(), db_len);
    for (u32 i = 0; i < db_len; ++i) db[i] ^= mask[i];
    db[0] &= (u8)~top_mask;
    const u32 ps_len = db_len - salt_len - 1;
    for (u32 i = 0; i < ps_len; ++i) if (db[i] != 0) return false;
    if (db[ps_len] != 0x01) return false;
    const u8* salt = db.data() + ps_len + 1;
    trt_hash_ctx ctx;
    trt_hash_init(&ctx, hash_alg);
    const u8 zeros[8] = {};
    trt_hash_update(&ctx, zeros, 8);
    trt_hash_update(&ctx, hash, hlen);
    if (salt_len) trt_hash_update(&ctx, salt, salt_len);
    u8 h2[64];
    trt_hash_final(&ctx, h2);
    return memcmp(h2, em_ptr + db_len, hlen) == 0;
  }
  return false;
}

// BCryptEncrypt on an RSA public key: PKCS#1 v1.5 / OAEP / raw block.
u32 bcrypt_rsa_encrypt(void* key, const u8* in, u32 cb_in, void* padding,
                       u8* out, u32 cb_out, u32* cb_res, u32 flags) {
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k || !cb_res || (!in && cb_in)) return 0xC000000Du;
  const u32 mod_len = (u32)k->modulus.size();
  *cb_res = mod_len;
  if (!out) return 0;
  if (cb_out < mod_len) return 0xC0000023u;
  std::vector<u8> em(mod_len, 0);
  if (flags == 0) {  // raw: input is the full encoded block
    if (cb_in != mod_len) return 0xC000000Du;
    memcpy(em.data(), in, cb_in);
  } else if (flags == 2) {  // BCRYPT_PAD_PKCS1
    if (mod_len < 11 || cb_in > mod_len - 11) return 0xC000000Du;
    em[1] = 0x02;
    const u32 ps_len = mod_len - cb_in - 3;
    trt_csprng_fill(em.data() + 2, ps_len);
    for (u32 i = 0; i < ps_len; ++i)
      while (em[2 + i] == 0) trt_csprng_fill(&em[2 + i], 1);
    em[2 + ps_len] = 0;
    if (cb_in) memcpy(em.data() + 3 + ps_len, in, cb_in);
  } else if (flags == 4) {  // BCRYPT_PAD_OAEP
    struct oaep_info { const u16* alg; const u8* label; u32 cb_label; };
    const oaep_info* info = (const oaep_info*)padding;
    const u32 alg = info ? hash_alg_from_name(info->alg) : 0;
    const u32 hlen = trt_hash_digest_len(alg);
    if (!hlen || mod_len < 2 * hlen + 2 || cb_in > mod_len - 2 * hlen - 2)
      return 0xC000000Du;
    std::vector<u8> db(mod_len - hlen - 1, 0);
    trt_hash_ctx ctx;
    trt_hash_init(&ctx, alg);
    if (info->cb_label) {
      if (!info->label) return 0xC000000Du;
      trt_hash_update(&ctx, info->label, info->cb_label);
    }
    trt_hash_final(&ctx, db.data());  // lHash
    const u32 msg_off = (u32)db.size() - cb_in;
    db[msg_off - 1] = 0x01;
    if (cb_in) memcpy(db.data() + msg_off, in, cb_in);
    u8 seed[64];
    trt_csprng_fill(seed, hlen);
    std::vector<u8> mask(db.size());
    mgf1(alg, seed, hlen, mask.data(), (u32)mask.size());
    for (size_t i = 0; i < db.size(); ++i) db[i] ^= mask[i];
    u8 seed_mask[64];
    mgf1(alg, db.data(), (u32)db.size(), seed_mask, hlen);
    em[0] = 0;
    for (u32 i = 0; i < hlen; ++i) em[1 + i] = (u8)(seed[i] ^ seed_mask[i]);
    memcpy(em.data() + 1 + hlen, db.data(), db.size());
  } else {
    return 0xC00000BBu;  // PSS is signature padding, not encryption
  }
  std::vector<u8> cipher;
  if (!rsa_public_op(k->modulus, k->exponent, em.data(), mod_len, &cipher))
    return 0xC000000Du;
  memcpy(out, cipher.data(), mod_len);
  return 0;
}

// ---- In-memory cert stores + contexts (real) ----
// A store is a heap object; its handle is the pointer. A context is a heap
// object; its handle is the address of its embedded CERT_CONTEXT struct,
// which the guest reads directly (host heap is guest-accessible, same as
// the SID / SD blobs the other bridges return).
struct win_crypt_blob { u32 cbData; const u8* pbData; };
struct win_crypt_bit_blob { u32 cbData; const u8* pbData; u32 cUnusedBits; };
struct win_crypt_alg_id { const char* pszObjId; win_crypt_blob Parameters; };
struct win_cert_public_key_info {
  win_crypt_alg_id Algorithm;
  win_crypt_bit_blob PublicKey;
};
struct win_cert_extension {
  const char* pszObjId;
  int fCritical;
  win_crypt_blob Value;
};
struct win_cert_info {
  u32 dwVersion;
  win_crypt_blob SerialNumber;
  win_crypt_alg_id SignatureAlgorithm;
  win_crypt_blob Issuer;
  u64 NotBefore;
  u64 NotAfter;
  win_crypt_blob Subject;
  win_cert_public_key_info SubjectPublicKeyInfo;
  win_crypt_bit_blob IssuerUniqueId;
  win_crypt_bit_blob SubjectUniqueId;
  u32 cExtension;
  win_cert_extension* rgExtension;
};
struct win_cert_context {
  u32 dwCertEncodingType;
  const u8* pbCertEncoded;
  u32 cbCertEncoded;
  win_cert_info* pCertInfo;
  void* hCertStore;
};
static_assert(sizeof(win_crypt_blob) == 16, "CRYPT_INTEGER_BLOB");
static_assert(sizeof(win_crypt_bit_blob) == 24, "CRYPT_BIT_BLOB");
static_assert(sizeof(win_crypt_alg_id) == 24, "CRYPT_ALGORITHM_IDENTIFIER");
static_assert(sizeof(win_cert_public_key_info) == 48, "CERT_PUBLIC_KEY_INFO");
static_assert(sizeof(win_cert_extension) == 32, "CERT_EXTENSION");
static_assert(sizeof(win_cert_info) == 208, "CERT_INFO");
static_assert(sizeof(win_cert_context) == 40, "CERT_CONTEXT");

struct cert_context;
struct cert_store {
  std::vector<cert_context*> certs;
  std::string name;
  u32 refcount = 1;
};

struct cert_context {
  std::vector<u8> der;
  cert_info info;
  u32 refcount = 1;
  std::map<u32, std::vector<u8>> props;  // CertSetCertificateContextProperty
  win_cert_context guest{};              // the guest-visible CERT_CONTEXT
  std::vector<u8> info_blob;             // owns the CERT_INFO + its strings
  cert_store* store = nullptr;
};

// Build the guest-visible CERT_INFO inside ctx->info_blob. Everything the
// guest reads (blobs, OID strings, extension array) lives in that one
// allocation, so it stays valid as long as the context lives.
void cert_build_guest_info(cert_context* ctx) {
  const cert_info& info = ctx->info;
  const size_t n_ext = info.extensions.size();
  // Layout: CERT_INFO (208) + extension array (n*32) + OID strings +
  // serial + issuer DER + subject DER + SPKI public-key bytes + ext values.
  size_t total = sizeof(win_cert_info) + n_ext * sizeof(win_cert_extension);
  auto oid_len = [](const std::string& s) { return s.size() + 1; };
  total += oid_len(info.sig_alg_oid) + oid_len(info.pubkey_alg_oid);
  for (const cert_ext& e : info.extensions) total += oid_len(e.oid);
  total += info.serial.size();
  total += info.issuer_der.size();
  total += info.subject_der.size();
  // SPKI public key: RSA modulus+exponent re-encoded as a BIT STRING is
  // complex; store the raw SPKI DER's key bytes instead (the BIT STRING
  // contents, without the unused-bits byte).
  std::vector<u8> spki_key;
  {
    der_tlv spki, alg, key;
    if (der_read(info.spki_der.data(),
                 info.spki_der.data() + info.spki_der.size(), &spki) &&
        der_read(spki.value, spki.value + spki.len, &alg) &&
        der_read(alg.next, spki.value + spki.len, &key) && key.tag == 0x03 &&
        key.len >= 1)
      spki_key.assign(key.value + 1, key.value + key.len);
  }
  total += spki_key.size();
  for (const cert_ext& e : info.extensions) total += e.value.size();
  ctx->info_blob.assign(total, 0);
  u8* blob = ctx->info_blob.data();
  win_cert_info* gi = (win_cert_info*)blob;
  gi->dwVersion = info.version;
  size_t off = sizeof(win_cert_info);
  win_cert_extension* ext_array = nullptr;
  if (n_ext) {
    ext_array = (win_cert_extension*)(blob + off);
    off += n_ext * sizeof(win_cert_extension);
  }
  auto put_str = [&](const std::string& s) -> const char* {
    char* p = (char*)(blob + off);
    memcpy(p, s.c_str(), s.size() + 1);
    off += s.size() + 1;
    return p;
  };
  auto put_bytes = [&](const std::vector<u8>& v) -> const u8* {
    u8* p = blob + off;
    if (!v.empty()) memcpy(p, v.data(), v.size());
    off += v.size();
    return p;
  };
  const char* sig_oid = put_str(info.sig_alg_oid);
  const char* spki_oid = put_str(info.pubkey_alg_oid);
  // Serial (strip a leading zero already done by the parser).
  const u8* serial_p = put_bytes(info.serial);
  gi->SerialNumber = {(u32)info.serial.size(), serial_p};
  gi->SignatureAlgorithm = {sig_oid, {0, nullptr}};
  const u8* issuer_p = put_bytes(info.issuer_der);
  gi->Issuer = {(u32)info.issuer_der.size(), issuer_p};
  gi->NotBefore = cert_time_to_filetime(info.not_before);
  gi->NotAfter = cert_time_to_filetime(info.not_after);
  const u8* subject_p = put_bytes(info.subject_der);
  gi->Subject = {(u32)info.subject_der.size(), subject_p};
  const u8* key_p = put_bytes(spki_key);
  gi->SubjectPublicKeyInfo.Algorithm = {spki_oid, {0, nullptr}};
  gi->SubjectPublicKeyInfo.PublicKey = {(u32)spki_key.size(), key_p, 0};
  gi->IssuerUniqueId = {0, nullptr, 0};
  gi->SubjectUniqueId = {0, nullptr, 0};
  gi->cExtension = (u32)n_ext;
  gi->rgExtension = ext_array;
  for (size_t i = 0; i < n_ext; ++i) {
    const cert_ext& e = info.extensions[i];
    ext_array[i].pszObjId = put_str(e.oid);
    ext_array[i].fCritical = e.critical ? 1 : 0;
    const u8* vp = put_bytes(e.value);
    ext_array[i].Value = {(u32)e.value.size(), vp};
  }
  ctx->guest.dwCertEncodingType = 0x00000001u;  // X509_ASN_ENCODING
  ctx->guest.pbCertEncoded = ctx->der.data();
  ctx->guest.cbCertEncoded = (u32)ctx->der.size();
  ctx->guest.pCertInfo = gi;
  ctx->guest.hCertStore = ctx->store;
}

cert_context* cert_context_from_der(const u8* der, u32 len) {
  cert_info info;
  if (!cert_parse(der, len, &info)) return nullptr;
  cert_context* ctx = new cert_context();
  ctx->der.assign(der, der + len);
  ctx->info = std::move(info);
  cert_build_guest_info(ctx);
  return ctx;
}

void cert_context_addref(cert_context* ctx) {
  if (ctx) ++ctx->refcount;
}

void cert_context_release(cert_context* ctx) {
  if (!ctx) return;
  if (--ctx->refcount == 0) {
    if (ctx->store) {
      auto& v = ctx->store->certs;
      v.erase(std::remove(v.begin(), v.end(), ctx), v.end());
    }
    delete ctx;
  }
}

// Find an extension by OID in a CERT_INFO (guest or host layout identical).
const win_cert_extension* cert_find_extension(const win_cert_info* info,
                                             const char* oid) {
  if (!info || !oid) return nullptr;
  for (u32 i = 0; i < info->cExtension; ++i) {
    if (info->rgExtension[i].pszObjId &&
        strcmp(info->rgExtension[i].pszObjId, oid) == 0)
      return &info->rgExtension[i];
  }
  return nullptr;
}


// CERT_ENHKEY_USAGE on x64: u32 + padding + pointer = 16 bytes.
struct win_cert_enhkey_usage {
  u32 cUsageIdentifier;
  const char** rgpszUsageIdentifier;
};
static_assert(sizeof(win_cert_enhkey_usage) == 16, "CERT_ENHKEY_USAGE");

uintptr_t cert_guest_offset() {
  static cert_context probe;
  static const uintptr_t off =
      (uintptr_t)&probe.guest - (uintptr_t)&probe;
  return off;
}
cert_context* cert_context_from_guest(void* p) {
  if (!p) return nullptr;
  return (cert_context*)((u8*)p - cert_guest_offset());
}
const cert_context* cert_context_from_guest(const void* p) {
  if (!p) return nullptr;
  return (const cert_context*)((const u8*)p - cert_guest_offset());
}

// EKU OIDs from extension 2.5.29.37; empty + false when absent.
bool cert_eku_oids(const cert_info& info, std::vector<std::string>* out) {
  const cert_ext* ext = cert_find_ext(info, "2.5.29.37");
  if (!ext) return false;
  der_tlv seq;
  if (!der_read(ext->value.data(), ext->value.data() + ext->value.size(), &seq) ||
      seq.tag != 0x30) return false;
  const u8* q = seq.value;
  const u8* end = seq.value + seq.len;
  while (q < end) {
    der_tlv oid;
    if (!der_read(q, end, &oid) || oid.tag != 0x06) return false;
    out->push_back(der_oid_string(oid.value, oid.len));
    q = oid.next;
  }
  return true;
}

std::string cert_attr(const std::vector<cert_name_attr>& name, const char* oid) {
  for (const auto& a : name) if (a.oid == oid) return a.value;
  return "";
}
// First GeneralName of a given context tag in SAN (2.5.29.17) / IAN (.18).
// Tags: 0x81 rfc822Name, 0x82 dNSName, 0x86 URI, 0xA0 otherName.
std::string cert_alt_name(const cert_info& info, bool issuer, u8 want) {
  const cert_ext* ext = cert_find_ext(info, issuer ? "2.5.29.18" : "2.5.29.17");
  if (!ext) return "";
  der_tlv seq;
  if (!der_read(ext->value.data(), ext->value.data() + ext->value.size(), &seq) ||
      seq.tag != 0x30) return "";
  const u8* q = seq.value;
  const u8* end = seq.value + seq.len;
  while (q < end) {
    der_tlv gn;
    if (!der_read(q, end, &gn)) break;
    if (gn.tag == want) return std::string((const char*)gn.value, gn.len);
    q = gn.next;
  }
  return "";
}

// CertGetNameString types (wincrypt.h): 1 email, 2 RDN, 3 attr OID,
// 4 simple display, 5 friendly, 6 DNS, 7 URL, 8 UPN.
std::string cert_name_string(const cert_context* ctx, u32 type, u32 flags,
                             void* type_para) {
  const bool issuer = (flags & 0x1u) != 0;  // CERT_NAME_ISSUER_FLAG
  const std::vector<cert_name_attr>& name =
      issuer ? ctx->info.issuer : ctx->info.subject;
  switch (type) {
    case 1: {  // EMAIL
      std::string v = cert_alt_name(ctx->info, issuer, 0x81);
      if (v.empty()) v = cert_attr(name, "1.2.840.113549.1.9.1");
      return v;
    }
    case 2:  // RDN (pvTypePara string-type flavours all render the DN here)
      return cert_name_to_string(name);
    case 3:  // ATTR: pvTypePara is the OID string
      return type_para ? cert_attr(name, (const char*)type_para) : std::string();
    case 6: return cert_alt_name(ctx->info, issuer, 0x82);  // DNS
    case 7: return cert_alt_name(ctx->info, issuer, 0x86);  // URL
    case 8: return std::string();  // UPN is an otherName; not decoded
    case 5: {  // FRIENDLY: CERT_FRIENDLY_NAME_PROP_ID (11), UTF-16LE
      auto it = ctx->props.find(11);
      if (it != ctx->props.end() && it->second.size() >= 2) {
        std::vector<u16> w(it->second.size() / 2 + 1, 0);
        memcpy(w.data(), it->second.data(), it->second.size() & ~size_t(1));
        char utf8[512];
        trt_utf16_to_utf8(w.data(), utf8, sizeof(utf8));
        if (utf8[0]) return utf8;
      }
      [[fallthrough]];
    }
    case 4:
    default: {  // SIMPLE_DISPLAY
      static const char* order[] = {"2.5.4.3", "2.5.4.11", "2.5.4.10",
                                    "1.2.840.113549.1.9.1"};
      for (const char* oid : order) {
        std::string v = cert_attr(name, oid);
        if (!v.empty()) return v;
      }
      std::string v = cert_alt_name(ctx->info, issuer, 0x81);
      if (!v.empty()) return v;
      return name.empty() ? std::string() : name[0].value;
    }
  }
}

std::vector<u16> utf8_to_utf16(const std::string& s) {
  std::vector<u16> w;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = (unsigned char)s[i];
    u32 cp = c;
    size_t adv = 1;
    if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = ((c & 0x1F) << 6) | ((unsigned char)s[i + 1] & 0x3F); adv = 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = ((c & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6) |
           ((unsigned char)s[i + 2] & 0x3F);
      adv = 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
      cp = ((c & 0x07) << 18) | (((unsigned char)s[i + 1] & 0x3F) << 12) |
           (((unsigned char)s[i + 2] & 0x3F) << 6) |
           ((unsigned char)s[i + 3] & 0x3F);
      adv = 4;
    }
    i += adv;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      w.push_back((u16)(0xD800 + (cp >> 10)));
      w.push_back((u16)(0xDC00 + (cp & 0x3FF)));
    } else {
      w.push_back((u16)cp);
    }
  }
  return w;
}


// ---- Certificate chain structures (wincrypt.h, x64) ----
struct win_cert_trust_status { u32 dwErrorStatus; u32 dwInfoStatus; };
struct win_cert_chain_element {
  u32 cbSize;
  win_cert_context* pCertContext;
  win_cert_trust_status TrustStatus;
  void* pRevocationInfo;
  void* pIssuanceUsage;
  void* pApplicationUsage;
  const u16* pwszExtendedErrorInfo;
};
struct win_cert_simple_chain {
  u32 cbSize;
  win_cert_trust_status TrustStatus;
  u32 cElement;
  win_cert_chain_element** rgpElement;
  void* pTrustListInfo;
  int fHasRevocationFreshnessTime;
  u32 dwRevocationFreshnessTime;
};
struct win_cert_chain_context {
  u32 cbSize;
  win_cert_trust_status TrustStatus;
  u32 cChain;
  win_cert_simple_chain** rgpChain;
  u32 cLowerQualityChainContext;
  win_cert_chain_context** rgpLowerQualityChainContext;
  int fHasRevocationFreshnessTime;
  u32 dwRevocationFreshnessTime;
};
static_assert(sizeof(win_cert_chain_element) == 56, "CERT_CHAIN_ELEMENT");
static_assert(sizeof(win_cert_simple_chain) == 40, "CERT_SIMPLE_CHAIN");
static_assert(sizeof(win_cert_chain_context) == 48, "CERT_CHAIN_CONTEXT");

struct cert_chain_obj {
  win_cert_chain_context guest{};
  win_cert_simple_chain simple{};
  win_cert_simple_chain* simple_ptr = nullptr;
  std::vector<win_cert_chain_element> elements;
  std::vector<win_cert_chain_element*> element_ptrs;
  std::vector<cert_context*> certs;  // one reference each
};
cert_chain_obj* cert_chain_from_guest(void* p) {
  if (!p) return nullptr;
  static cert_chain_obj probe;
  static const uintptr_t off = (uintptr_t)&probe.guest - (uintptr_t)&probe;
  return (cert_chain_obj*)((u8*)p - off);
}
struct cert_chain_engine {
  u32 magic = 0x43454E47u;  // 'CENG'
  cert_store* restricted_root = nullptr;
  cert_store* restricted_trust = nullptr;
  cert_store* restricted_other = nullptr;
};

bool cert_signature_ok(const cert_context* subject,
                       const cert_context* issuer) {
  if (issuer->info.pubkey_alg_oid == "1.2.840.113549.1.1.1")
    return rsa_verify_pkcs1(issuer->info.pubkey_modulus,
                            issuer->info.pubkey_exponent,
                            subject->info.signature, subject->info.tbs,
                            subject->info.sig_hash_oid);
  if (issuer->info.pubkey_alg_oid == "1.2.840.10045.2.1") {
    // ECDSA issuer: curve OID + uncompressed point, DER r/s signature.
    const char* curve_name =
        issuer->info.pubkey_ec_curve_oid == "1.2.840.10045.3.1.7"
            ? "ECDSA_P256"
            : issuer->info.pubkey_ec_curve_oid == "1.3.132.0.34"
                  ? "ECDSA_P384"
                  : issuer->info.pubkey_ec_curve_oid == "1.3.132.0.35"
                        ? "ECDSA_P521" : nullptr;
    const ec_curve* curve = curve_name ? ec_curve_by_name(curve_name)
                                       : nullptr;
    const u32 alg = hash_alg_from_oid(subject->info.sig_hash_oid);
    const auto& point = issuer->info.pubkey_ec_point;
    if (!curve || !alg || point.size() != 1 + 2 * curve->cb_key ||
        point[0] != 0x04)
      return false;
    const u8* q = subject->info.signature.data();
    const u8* qend = q + subject->info.signature.size();
    der_tlv seq, r_tlv, s_tlv;
    if (!der_read(q, qend, &seq) || seq.tag != 0x30 ||
        !der_read(seq.value, seq.value + seq.len, &r_tlv) ||
        r_tlv.tag != 0x02 ||
        !der_read(r_tlv.next, seq.value + seq.len, &s_tlv) ||
        s_tlv.tag != 0x02)
      return false;
    u8 hash[64];
    if (!cert_hash(alg, subject->info.tbs.data(),
                   (u32)subject->info.tbs.size(), hash))
      return false;
    return ecdsa_verify_digest(*curve, point.data() + 1,
                               point.data() + 1 + curve->cb_key, hash,
                               trt_hash_digest_len(alg), r_tlv.value,
                               r_tlv.len, s_tlv.value, s_tlv.len);
  }
  return false;  // unknown issuer key type: never claim success
}

u8* crypt_guest_alloc(size_t n) {
  u8* p = trt_runtime_backend()
              ? (u8*)trt_runtime_backend()->alloc(n ? n : 1, 0)
              : (u8*)malloc(n ? n : 1);
  if (p) memset(p, 0, n ? n : 1);
  return p;
}

// Base64 / hex decoding for CryptStringToBinary and CryptQueryObject.
bool decode_base64_text(const std::string& in, std::vector<u8>* out) {
  int val = 0, bits = -8;
  bool any = false;
  for (char ch : in) {
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
    if (ch == '=') break;
    int v;
    if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
    else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
    else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
    else if (ch == '+' || ch == '-') v = 62;
    else if (ch == '/' || ch == '_') v = 63;
    else return false;
    any = true;
    val = (val << 6) | v;
    bits += 6;
    if (bits >= 0) {
      out->push_back((u8)(val >> bits));
      val &= (1 << bits) - 1;
      bits -= 8;
    }
  }
  return any;
}
bool decode_pem_text(const std::string& in, std::vector<u8>* out) {
  const size_t b = in.find("-----BEGIN");
  if (b == std::string::npos) return false;
  const size_t line_end = in.find('\n', b);
  const size_t e = in.find("-----END", b);
  if (line_end == std::string::npos || e == std::string::npos ||
      e < line_end)
    return false;
  return decode_base64_text(in.substr(line_end + 1, e - line_end - 1), out);
}
bool decode_hex_text(const std::string& in, std::vector<u8>* out) {
  int hi = -1;
  for (char ch : in) {
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == ',' ||
        ch == ':' || ch == '-')
      continue;
    int v;
    if (ch >= '0' && ch <= '9') v = ch - '0';
    else if (ch >= 'a' && ch <= 'f') v = ch - 'a' + 10;
    else if (ch >= 'A' && ch <= 'F') v = ch - 'A' + 10;
    else return false;
    if (hi < 0) hi = v;
    else {
      out->push_back((u8)((hi << 4) | v));
      hi = -1;
    }
  }
  return hi < 0;
}



// ---- DPAPI (CryptProtectData / CryptUnprotectData) ----------------------
// Authenticated encryption, never a hardcoded key: a per-console 32-byte
// master key is generated with the OS CSPRNG on first use and stored in
// C:\dpapi.key. Blob: "TRTDPAPI1" | salt16 | iv16 | AES-256-CBC/PKCS#7
// ciphertext | HMAC-SHA256 over everything before it (encrypt-then-MAC).
// Optional entropy is mixed into both derived keys, so unprotecting with
// the wrong entropy fails the MAC. This is Tiramisu's own format: data a
// game protected on real Windows will not decrypt here, and fails honestly.
bool dpapi_master_key(u8 key[32]) {
  static u8 cached[32];
  static bool have = false;
  if (have) { memcpy(key, cached, 32); return true; }
  static const u16 k_path[] = {'c', ':', '\\', 'd', 'p', 'a', 'p', 'i', '.',
                               'k', 'e', 'y', 0};
  char host[1024] = {};
  if (trt_vfs_resolve_utf16_rw(k_path, 1, host, sizeof(host)) != 0 ||
      !host[0]) {
    // No writable C: in this process (offline harness): a process-lifetime
    // random key keeps round-trips real without pretending to persist.
    trt_csprng_fill(cached, 32);
    have = true;
    memcpy(key, cached, 32);
    return true;
  }
  if (FILE* f = fopen(host, "rb")) {
    const size_t n = fread(cached, 1, 32, f);
    fclose(f);
    if (n == 32) {
      have = true;
      memcpy(key, cached, 32);
      return true;
    }
    return false;  // truncated key file: do not silently rekey
  }
  trt_csprng_fill(cached, 32);
  FILE* f = fopen(host, "wb");
  if (!f) return false;
  const bool ok = fwrite(cached, 1, 32, f) == 32;
  fclose(f);
  if (!ok) return false;
  have = true;
  memcpy(key, cached, 32);
  return true;
}

void dpapi_derive(const u8 master[32], const u8 salt[16],
                  const win_crypt_blob* entropy, const char* label,
                  u8 out[32]) {
  std::vector<u8> msg(salt, salt + 16);
  if (entropy && entropy->pbData && entropy->cbData)
    msg.insert(msg.end(), entropy->pbData,
               entropy->pbData + entropy->cbData);
  msg.insert(msg.end(), label, label + strlen(label));
  hmac_hash(TRT_HASH_SHA256, master, 32, msg.data(), (u32)msg.size(), out);
}


// ---- CryptStringToBinary / CryptBinaryToStringW / CryptQueryObject ----
int crypt_string_to_binary(const std::string& text, u32 flags, u8* out,
                           u32* cb_out, u32* skip, u32* actual) {
  if (!cb_out) { trt_SetLastError(87); return 0; }
  const u32 fmt = flags & 0x0FFFFFFFu;
  std::vector<u8> bytes;
  u32 used = fmt;
  bool ok = false;
  if (fmt == 0 || fmt == 3 || fmt == 9) ok = decode_pem_text(text, &bytes);
  else if (fmt == 1) ok = decode_base64_text(text, &bytes);
  else if (fmt == 2) {
    bytes.assign(text.begin(), text.end());
    ok = true;
  } else if (fmt == 4 || fmt == 5 || fmt == 10 || fmt == 11 || fmt == 12) {
    ok = decode_hex_text(text, &bytes);
  } else if (fmt == 6 || fmt == 7) {  // BASE64_ANY / ANY
    if (decode_pem_text(text, &bytes)) { ok = true; used = 0; }
    else if (decode_base64_text(text, &bytes)) { ok = true; used = 1; }
    else if (fmt == 7) {
      bytes.assign(text.begin(), text.end());
      ok = true;
      used = 2;
    }
  } else if (fmt == 8) {  // HEX_ANY
    ok = decode_hex_text(text, &bytes);
    used = 4;
  }
  if (!ok) { trt_SetLastError(0x80092002u); return 0; }  // CRYPT_E_BAD_ENCODE
  if (skip) *skip = 0;
  if (actual) *actual = used;
  if (!out) { *cb_out = (u32)bytes.size(); return 1; }
  if (*cb_out < bytes.size()) {
    *cb_out = (u32)bytes.size();
    trt_SetLastError(234);
    return 0;
  }
  if (!bytes.empty()) memcpy(out, bytes.data(), bytes.size());
  *cb_out = (u32)bytes.size();
  return 1;
}


}  // namespace

extern "C" {

// ---- R12 asymmetric BCrypt surface (public keys only) ----
u32 TRT_GUEST_ABI trt_BCryptImportKeyPair(void* alg, void* import_key,
                                          const u16* blob_type, void** out_key,
                                          const u8* in, u32 cb_in, u32 flags) {
  (void)flags;
  if (out_key) *out_key = nullptr;
  bcrypt_alg_obj* a = bcrypt_alg_from(alg);
  if (!a || !out_key || !blob_type || !in) return 0xC000000Du;
  if (import_key) {
    log_line("bcrypt: BCryptImportKeyPair(wrapped) -> STATUS_NOT_SUPPORTED");
    return 0xC00000BBu;
  }
  if (utf16_ieq_ascii(blob_type, "RSAPRIVATEBLOB") ||
      utf16_ieq_ascii(blob_type, "RSAFULLPRIVATEBLOB")) {
    // RSA private material is not held (parked: no RSA key generation
    // or CRT private ops in this bridge yet).
    log_line("bcrypt: BCryptImportKeyPair(RSA private blob) -> "
             "STATUS_NOT_SUPPORTED (RSA public keys only)");
    return 0xC00000BBu;
  }
  if (a->name == "RSA" && utf16_ieq_ascii(blob_type, "RSAPUBLICBLOB")) {
    if (cb_in < 24 || load_le32(in) != 0x31415352u) return 0xC000000Du;
    const u32 bits = load_le32(in + 4);
    const u32 cb_exp = load_le32(in + 8);
    const u32 cb_mod = load_le32(in + 12);
    if (bits < 384 || bits > 16384 || bits % 8 || cb_mod != bits / 8 ||
        cb_exp < 1 || cb_exp > 8 || cb_in < 24 + cb_exp + cb_mod)
      return 0xC000000Du;
    auto* k = new bcrypt_key_obj();
    k->alg_name = "RSA";
    k->key_bits = bits;
    k->exponent.assign(in + 24, in + 24 + cb_exp);
    k->modulus.assign(in + 24 + cb_exp, in + 24 + cb_exp + cb_mod);
    const bn_limbs e = bn_from_be(k->exponent.data(), cb_exp);
    const bn_limbs n = bn_from_be(k->modulus.data(), cb_mod);
    if (e.empty() || bn_cmp(e, bn_limbs{3}) < 0 || !(e[0] & 1) ||
        n.empty() || !(n[0] & 1)) {
      delete k;
      return 0xC000000Du;
    }
    *out_key = k;
    return 0;
  }
  const ec_curve* curve = ec_curve_by_name(a->name);
  if (curve && (utf16_ieq_ascii(blob_type, "ECCPUBLICBLOB") ||
                utf16_ieq_ascii(blob_type, "ECCPRIVATEBLOB"))) {
    const bool priv = utf16_ieq_ascii(blob_type, "ECCPRIVATEBLOB");
    // Accept both family magics ('ECKn' ECDH / 'ECSn' ECDSA) for the
    // curve: earlier bridge versions exported ECDSA keys with the ECK
    // magic, and those blobs must keep importing.
    const u32 digit = (curve->bits == 256 ? 1u : curve->bits == 384 ? 3u : 5u) +
                      (priv ? 1u : 0u);
    const u32 magic_eck = 0x004B4345u | (('0' + digit) << 24);
    const u32 magic_ecs = 0x00534345u | (('0' + digit) << 24);
    const u32 need = 8 + (priv ? 3 : 2) * curve->cb_key;
    if (cb_in < need ||
        (load_le32(in) != magic_eck && load_le32(in) != magic_ecs) ||
        load_le32(in + 4) != curve->cb_key)
      return 0xC000000Du;
    auto* k = new bcrypt_key_obj();
    k->alg_name = a->name;
    k->key_bits = curve->bits;
    k->ec_x.assign(in + 8, in + 8 + curve->cb_key);
    k->ec_y.assign(in + 8 + curve->cb_key, in + 8 + 2 * curve->cb_key);
    if (priv) {
      k->ec_d.assign(in + 8 + 2 * curve->cb_key,
                     in + 8 + 3 * curve->cb_key);
      const bn_limbs d = bn_from_be(k->ec_d.data(), curve->cb_key);
      std::vector<u8> px, py;
      const bool pub_zero =
          std::all_of(k->ec_x.begin(), k->ec_x.end(),
                      [](u8 b) { return b == 0; }) &&
          std::all_of(k->ec_y.begin(), k->ec_y.end(),
                      [](u8 b) { return b == 0; });
      if (d.empty() || bn_cmp(d, curve->n) >= 0 ||
          !ec_pub_from_private(*curve, d, &px, &py) ||
          (!pub_zero && (px != k->ec_x || py != k->ec_y))) {
        // Scalar out of range, or public point does not match the
        // private scalar: reject, never import a mismatched pair.
        if (!k->ec_d.empty())
          memset(k->ec_d.data(), 0, k->ec_d.size());
        delete k;
        return 0xC000000Du;
      }
      if (pub_zero) { k->ec_x = px; k->ec_y = py; }
    } else if (!ec_on_curve(*curve,
                            bn_from_be(k->ec_x.data(), curve->cb_key),
                            bn_from_be(k->ec_y.data(), curve->cb_key))) {
      delete k;
      return 0xC000000Du;
    }
    *out_key = k;
    return 0;
  }
  return 0xC00000BBu;
}

u32 TRT_GUEST_ABI trt_BCryptVerifySignature(void* key, void* padding,
                                            const u8* hash, u32 cb_hash,
                                            const u8* sig, u32 cb_sig,
                                            u32 flags) {
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k) return 0xC0000008u;
  if (!hash || !sig) return 0xC000000Du;
  bool ok = false;
  if (k->alg_name == "RSA") {
    if (flags == 2) {  // BCRYPT_PAD_PKCS1, padding = BCRYPT_PKCS1_PADDING_INFO
      const u16* alg_name = padding ? *(const u16* const*)padding : nullptr;
      const u32 alg = hash_alg_from_name(alg_name);
      if (!alg) return 0xC000000Du;
      ok = rsa_verify_digest(k->modulus, k->exponent, alg, hash, cb_hash,
                             sig, cb_sig, 2, 0);
    } else if (flags == 8) {  // BCRYPT_PAD_PSS, BCRYPT_PSS_PADDING_INFO
      struct pss_info { const u16* alg; u32 cb_salt; };
      const pss_info* info = (const pss_info*)padding;
      const u32 alg = info ? hash_alg_from_name(info->alg) : 0;
      if (!alg) return 0xC000000Du;
      ok = rsa_verify_digest(k->modulus, k->exponent, alg, hash, cb_hash,
                             sig, cb_sig, 8, info->cb_salt);
    } else {
      return 0xC000000Du;
    }
  } else if (const ec_curve* curve = ec_curve_by_name(k->alg_name)) {
    if (flags != 0 || cb_sig != 2 * curve->cb_key) return 0xC000000Du;
    ok = ecdsa_verify_digest(*curve, k->ec_x.data(), k->ec_y.data(),
                             hash, cb_hash, sig, curve->cb_key,
                             sig + curve->cb_key, curve->cb_key);
  } else {
    return 0xC00000BBu;
  }
  // STATUS_INVALID_SIGNATURE on any mismatch: never fake success.
  return ok ? 0 : 0xC000A000u;
}

u32 TRT_GUEST_ABI trt_BCryptSignHash(void* key, void* padding,
                                     const u8* hash, u32 cb_hash, u8* out,
                                     u32 cb_out, u32* cb_res, u32 flags) {
  (void)padding;
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k) return 0xC0000008u;
  if (cb_res) *cb_res = 0;
  const ec_curve* curve = ec_curve_by_name(k->alg_name);
  if (!curve || k->alg_name.rfind("ECDSA_", 0) != 0 || k->ec_d.empty()) {
    // RSA signing (no RSA private key held) and ECDH keys cannot sign.
    log_line("bcrypt: BCryptSignHash -> STATUS_NOT_SUPPORTED "
             "(no signing private key held)");
    return 0xC00000BBu;
  }
  if (!hash || !cb_hash || flags != 0 || !cb_res) return 0xC000000Du;
  const u32 need = 2 * curve->cb_key;
  *cb_res = need;
  if (!out) return 0;  // size query
  if (cb_out < need) return 0xC0000023u;
  const bn_limbs d = bn_from_be(k->ec_d.data(), curve->cb_key);
  bn_limbs e = bn_from_be(hash, cb_hash);
  const u32 ebits = bn_bits(e);
  if (ebits > curve->bits) e = bn_shr(e, ebits - curve->bits);
  for (;;) {
    const bn_limbs nonce = ec_random_scalar(*curve, nullptr);
    bn_limbs rx, ry;
    if (!ec_to_affine(*curve, ec_mul(*curve, curve->gx, curve->gy, nonce),
                      &rx, &ry))
      continue;
    const bn_limbs r = bn_mod(rx, curve->n);
    if (r.empty()) continue;
    const bn_limbs s_val = bn_mulmod(
        bn_invmod_prime(nonce, curve->n),
        bn_addmod(e, bn_mulmod(r, d, curve->n), curve->n), curve->n);
    if (s_val.empty()) continue;
    const std::vector<u8> rb = bn_to_be(r, curve->cb_key);
    const std::vector<u8> sb = bn_to_be(s_val, curve->cb_key);
    memcpy(out, rb.data(), curve->cb_key);
    memcpy(out + curve->cb_key, sb.data(), curve->cb_key);
    return 0;
  }
}
u32 TRT_GUEST_ABI trt_BCryptGenerateKeyPair(void* alg, void** out_key,
                                            u32 key_length, u32 flags) {
  (void)flags;
  if (out_key) *out_key = nullptr;
  bcrypt_alg_obj* a = bcrypt_alg_from(alg);
  if (!a || !out_key) return 0xC000000Du;
  const ec_curve* curve = ec_curve_by_name(a->name);
  if (!curve) {
    // RSA key generation (prime search) is parked; named, not faked.
    log_line("bcrypt: BCryptGenerateKeyPair(non-EC) -> "
             "STATUS_NOT_SUPPORTED (RSA key generation parked)");
    return 0xC00000BBu;
  }
  if (key_length != 0 && key_length != curve->bits) return 0xC000000Du;
  auto* k = new bcrypt_key_obj();
  k->alg_name = a->name;
  k->key_bits = curve->bits;
  k->ec_finalized = false;  // material appears at FinalizeKeyPair
  *out_key = k;
  return 0;
}
u32 TRT_GUEST_ABI trt_BCryptFinalizeKeyPair(void* key, u32 flags) {
  (void)flags;
  bcrypt_key_obj* k = bcrypt_key_from(key);
  if (!k) return 0xC0000008u;
  const ec_curve* curve = ec_curve_by_name(k->alg_name);
  if (!curve) {
    log_line("bcrypt: BCryptFinalizeKeyPair(non-EC) -> "
             "STATUS_NOT_SUPPORTED (no RSA private key held)");
    return 0xC00000BBu;
  }
  if (k->ec_finalized) return 0;  // imported/generated pair already whole
  const bn_limbs d = ec_random_scalar(*curve, &k->ec_d);
  if (!ec_pub_from_private(*curve, d, &k->ec_x, &k->ec_y)) {
    memset(k->ec_d.data(), 0, k->ec_d.size());
    k->ec_d.clear();
    return 0xC000000Du;
  }
  k->ec_finalized = true;
  return 0;
}
u32 TRT_GUEST_ABI trt_BCryptSecretAgreement(void* priv, void* pub,
                                            void** out_secret, u32 flags) {
  if (out_secret) *out_secret = nullptr;
  bcrypt_key_obj* kp = bcrypt_key_from(priv);
  bcrypt_key_obj* kq = bcrypt_key_from(pub);
  if (!kp || !kq || !out_secret) return 0xC0000008u;
  if (flags != 0) return 0xC000000Du;
  const ec_curve* curve = ec_curve_by_name(kp->alg_name);
  if (!curve || kp->alg_name.rfind("ECDH_", 0) != 0 ||
      kq->alg_name != kp->alg_name || kp->ec_d.empty() ||
      kq->ec_x.size() != curve->cb_key) {
    log_line("bcrypt: BCryptSecretAgreement -> STATUS_NOT_SUPPORTED "
             "(needs ECDH private + same-curve ECDH public)");
    return 0xC00000BBu;
  }
  const bn_limbs qx = bn_from_be(kq->ec_x.data(), curve->cb_key);
  const bn_limbs qy = bn_from_be(kq->ec_y.data(), curve->cb_key);
  if (!ec_on_curve(*curve, qx, qy)) return 0xC000000Du;
  const bn_limbs d = bn_from_be(kp->ec_d.data(), curve->cb_key);
  bn_limbs sx, sy;
  if (!ec_to_affine(*curve, ec_mul(*curve, qx, qy, d), &sx, &sy))
    return 0xC000000Du;  // shared point at infinity: invalid peer key
  auto* sec = new bcrypt_secret_obj();
  sec->secret = bn_to_be(sx, curve->cb_key);
  *out_secret = sec;
  return 0;
}
u32 TRT_GUEST_ABI trt_BCryptDeriveKey(void* secret, const u16* kdf,
                                      void* params, u8* out, u32 cb_out,
                                      u32* cb_res, u32 flags) {
  (void)flags;
  if (cb_res) *cb_res = 0;
  bcrypt_secret_obj* sec = bcrypt_secret_from(secret);
  if (!sec || !kdf || !cb_res) return 0xC0000008u;
  const bool use_hash = utf16_ieq_ascii(kdf, "HASH");
  const bool use_hmac = utf16_ieq_ascii(kdf, "HMAC");
  if (!use_hash && !use_hmac) {
    // TLS_PRF / SP800_56A_CONCAT / HKDF etc. are parked named.
    log_line("bcrypt: BCryptDeriveKey(unsupported KDF) -> "
             "STATUS_NOT_SUPPORTED (HASH/HMAC only)");
    return 0xC00000BBu;
  }
  // BCryptBufferDesc {ULONG ulVersion; ULONG cBuffers; BCryptBuffer*}
  // BCryptBuffer {ULONG cbBuffer; ULONG BufferType; PVOID pvBuffer}
  struct kdf_buffer { u32 cb; u32 type; const void* pv; };
  struct kdf_desc { u32 version; u32 count; const kdf_buffer* buffers; };
  u32 hash_alg = TRT_HASH_SHA256;
  const u8* prepend = nullptr; u32 cb_prepend = 0;
  const u8* append = nullptr; u32 cb_append = 0;
  const u8* hmac_key = nullptr; u32 cb_hmac_key = 0;
  if (params) {
    const auto* desc = (const kdf_desc*)params;
    if (desc->version != 0 || (desc->count && !desc->buffers))
      return 0xC000000Du;
    for (u32 i = 0; i < desc->count; ++i) {
      const kdf_buffer& b = desc->buffers[i];
      switch (b.type) {
        case 0:  // KDF_HASH_ALGORITHM: wide hash name
          hash_alg = hash_alg_from_name((const u16*)b.pv);
          if (!hash_alg) return 0xC000000Du;
          break;
        case 1: prepend = (const u8*)b.pv; cb_prepend = b.cb; break;
        case 2: append = (const u8*)b.pv; cb_append = b.cb; break;
        case 3: hmac_key = (const u8*)b.pv; cb_hmac_key = b.cb; break;
        default:
          log_line("bcrypt: BCryptDeriveKey(unsupported KDF buffer) -> "
                   "STATUS_NOT_SUPPORTED");
          return 0xC00000BBu;
      }
    }
  }
  if (use_hmac && !hmac_key) return 0xC000000Du;  // KDF_HMAC_KEY required
  const u32 digest_len = trt_hash_digest_len(hash_alg);
  if (!digest_len) return 0xC000000Du;
  *cb_res = digest_len;
  if (!out) return 0;  // size query: one digest of key material
  if (cb_out > digest_len) {
    // HASH/HMAC KDFs yield exactly one digest; asking for more is
    // refused rather than stretched with an invented counter mode.
    log_line("bcrypt: BCryptDeriveKey(cb_out > digest) -> "
             "STATUS_INVALID_PARAMETER");
    return 0xC000000Du;
  }
  std::vector<u8> material;
  if (cb_prepend) material.insert(material.end(), prepend, prepend + cb_prepend);
  material.insert(material.end(), sec->secret.begin(), sec->secret.end());
  if (cb_append) material.insert(material.end(), append, append + cb_append);
  u8 digest[64];
  if (use_hmac) {
    if (!hmac_hash(hash_alg, hmac_key, cb_hmac_key, material.data(),
                   (u32)material.size(), digest))
      return 0xC000000Du;
  } else {
    trt_hash_ctx ctx;
    trt_hash_init(&ctx, hash_alg);
    trt_hash_update(&ctx, material.data(), (u32)material.size());
    trt_hash_final(&ctx, digest);
  }
  memcpy(out, digest, cb_out);
  *cb_res = cb_out;
  return 0;
}
u32 TRT_GUEST_ABI trt_BCryptKeyDerivation(void* key, void* params, u8* out,
                                          u32 cb_out, u32* cb_res, u32 flags) {
  (void)params; (void)out; (void)cb_out; (void)flags;
  if (cb_res) *cb_res = 0;
  if (!bcrypt_key_from(key)) return 0xC0000008u;
  log_line("bcrypt: BCryptKeyDerivation -> STATUS_NOT_SUPPORTED");
  return 0xC00000BBu;
}

void* TRT_GUEST_ABI crypt_CertOpenSystemStoreW(void* /*hprov*/, const u16* name) {
  // A system store is an in-memory store with a name (MY / ROOT / CA ...).
  // The console has no system certificates, so it starts empty; games add
  // their own certificates to it.
  char utf8[128] = "MY";
  if (name) trt_utf16_to_utf8(name, utf8, sizeof(utf8));
  cert_store* st = new cert_store();
  st->name = utf8;
  char line[160];
  snprintf(line, sizeof(line), "crypt32: CertOpenSystemStoreW(%s) -> store %p",
           utf8, (void*)st);
  log_line(line);
  return st;
}

void* TRT_GUEST_ABI crypt_CertOpenSystemStoreA(void* /*hprov*/, const char* name) {
  cert_store* st = new cert_store();
  st->name = name ? name : "MY";
  char line[160];
  snprintf(line, sizeof(line), "crypt32: CertOpenSystemStoreA(%s) -> store %p",
           st->name.c_str(), (void*)st);
  log_line(line);
  return st;
}

void* TRT_GUEST_ABI crypt_CertOpenStore(const void* provider, u32 encoding,
                                        void* hprov, u32 flags, const void* para) {
  (void)encoding; (void)hprov; (void)flags;
  // provider: a string ("Memory", "System", "SystemRegistry", "File",
  // "Filename") or a predefined provider id (small integer). para is the
  // store name for the System providers.
  std::string prov;
  const uintptr_t pval = (uintptr_t)provider;
  if (pval <= 0xFFFF) {
    switch (pval) {
      case 1: prov = "Memory"; break;       // CERT_STORE_PROV_MEMORY
      case 2: prov = "System"; break;       // CERT_STORE_PROV_SYSTEM
      case 3: prov = "SystemRegistry"; break;
      case 4: prov = "File"; break;
      case 5: prov = "Filename"; break;
      default: prov = ""; break;
    }
  } else if (provider) {
    prov = (const char*)provider;
  }
  if (prov == "File" || prov == "Filename") {
    log_line("crypt32: CertOpenStore(File) -> NULL (file stores not implemented)");
    trt_SetLastError(50);  // ERROR_NOT_SUPPORTED
    return nullptr;
  }
  if (prov != "Memory" && prov != "System" && prov != "SystemRegistry" &&
      prov != "Collection" && prov != "") {
    log_line("crypt32: CertOpenStore(unknown provider) -> NULL");
    trt_SetLastError(87);
    return nullptr;
  }
  cert_store* st = new cert_store();
  if (para && (prov == "System" || prov == "SystemRegistry")) {
    // para is the store name (ANSI or UTF-16 by flags; try UTF-16 first
    // when it looks wide, else ANSI).
    const u16* w = (const u16*)para;
    if (w[0] && w[1] == 0) {
      char utf8[128];
      trt_utf16_to_utf8(w, utf8, sizeof(utf8));
      st->name = utf8;
    } else {
      st->name = (const char*)para;
    }
  } else if (prov == "Memory") {
    st->name = "Memory";
  } else {
    st->name = "MY";
  }
  char line[160];
  snprintf(line, sizeof(line), "crypt32: CertOpenStore(%s) -> store %p",
           st->name.c_str(), (void*)st);
  log_line(line);
  return st;
}

int TRT_GUEST_ABI crypt_CertCloseStore(void* store, u32 flags) {
  (void)flags;
  if (!store) return 1;
  cert_store* st = (cert_store*)store;
  if (st->refcount > 1) {
    --st->refcount;
    return 1;
  }
  // The store holds one reference on each cert. Move the vector out so
  // the releases below cannot mutate the vector while we iterate it.
  std::vector<cert_context*> certs = std::move(st->certs);
  st->certs.clear();
  for (cert_context* ctx : certs) {
    ctx->store = nullptr;
    ctx->guest.hCertStore = nullptr;
    cert_context_release(ctx);  // release the store's reference
  }
  delete st;
  return 1;
}

int TRT_GUEST_ABI crypt_CertAddEncodedCertificateToStore(void* store,
                                                         u32 encoding,
                                                         const u8* cert,
                                                         u32 clen, u32 add,
                                                         void** ctx_out) {
  if (ctx_out) *ctx_out = nullptr;
  if (!store || !cert || clen == 0 || encoding != 0x00000001u) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  cert_context* ctx = cert_context_from_der(cert, clen);
  if (!ctx) {
    trt_SetLastError(0x80092004u);  // CRYPT_E_NOT_FOUND (bad DER)
    return 0;
  }
  cert_store* st = (cert_store*)store;
  // dwAddDisposition: 1=ADD_NEW (fail if present), 2=ADD_USE_EXISTING,
  // 3=ADD_REPLACE_EXISTING, 4=ADD_ALWAYS, 5=ADD_REPLACE_EXISTING_INHERIT_PROPERTIES
  const u32 disp = add ? add : 4;
  cert_context* existing = nullptr;
  for (cert_context* c : st->certs) {
    if (c->der == ctx->der) { existing = c; break; }
  }
  if (existing) {
    if (disp == 1) {  // CERT_STORE_ADD_NEW: duplicate is an error
      delete ctx;
      if (ctx_out) *ctx_out = nullptr;
      trt_SetLastError(0x80092005u);  // CRYPT_E_EXISTS
      return 0;
    }
    if (disp == 2) {  // ADD_USE_EXISTING: return the existing context
      delete ctx;
      cert_context_addref(existing);
      if (ctx_out) *ctx_out = &existing->guest;
      return 1;
    }
    // ADD_REPLACE_EXISTING / ADD_ALWAYS: replace the old one.
    auto& v = st->certs;
    v.erase(std::remove(v.begin(), v.end(), existing), v.end());
    existing->store = nullptr;
    cert_context_release(existing);
  }
  ctx->store = st;
  ctx->guest.hCertStore = st;
  st->certs.push_back(ctx);
  if (ctx_out) {
    cert_context_addref(ctx);  // the returned handle is a new reference
    *ctx_out = &ctx->guest;
  }
  return 1;
}

void* TRT_GUEST_ABI crypt_CertCreateCertificateContext(u32 encoding,
                                                       const u8* cert,
                                                       u32 clen) {
  if (!cert || clen == 0 || encoding != 0x00000001u) {
    trt_SetLastError(87);
    return nullptr;
  }
  cert_context* ctx = cert_context_from_der(cert, clen);
  if (!ctx) {
    trt_SetLastError(0x80092004u);  // CRYPT_E_NOT_FOUND (bad DER)
    return nullptr;
  }
  return &ctx->guest;
}

int TRT_GUEST_ABI crypt_CertAddCertificateContextToStore(void* store,
                                                         const void* ctx_in,
                                                         u32 add,
                                                         void** ctx_out) {
  if (ctx_out) *ctx_out = nullptr;
  if (!store || !ctx_in) { trt_SetLastError(87); return 0; }
  const win_cert_context* guest = (const win_cert_context*)ctx_in;
  // Recover the owning cert_context from the embedded guest struct.
  cert_context* ctx = cert_context_from_guest((void*)guest);
  cert_store* st = (cert_store*)store;
  const u32 disp = add ? add : 4;
  cert_context* existing = nullptr;
  for (cert_context* c : st->certs) {
    if (c->der == ctx->der) { existing = c; break; }
  }
  if (existing) {
    if (disp == 1) {
      trt_SetLastError(0x80092005u);
      return 0;
    }
    if (disp == 2) {
      cert_context_addref(existing);
      if (ctx_out) *ctx_out = &existing->guest;
      return 1;
    }
    auto& v = st->certs;
    v.erase(std::remove(v.begin(), v.end(), existing), v.end());
    existing->store = nullptr;
    cert_context_release(existing);
  }
  cert_context_addref(ctx);  // the store's reference
  ctx->store = st;
  ctx->guest.hCertStore = st;
  st->certs.push_back(ctx);
  if (ctx_out) {
    cert_context_addref(ctx);  // the returned handle is a new reference
    *ctx_out = &ctx->guest;
  }
  return 1;
}

int TRT_GUEST_ABI crypt_CertCreateCertificateChainEngine(const void* config,
                                                         void** engine_out) {
  if (!engine_out) { trt_SetLastError(87); return 0; }
  auto* e = new cert_chain_engine();
  if (config) {
    // CERT_CHAIN_ENGINE_CONFIG x64: cbSize, pad, hRestrictedRoot,
    // hRestrictedTrust, hRestrictedOther, ... (stores at 8/16/24)
    const u8* c = (const u8*)config;
    if (*(const u32*)c >= 32) {
      memcpy(&e->restricted_root, c + 8, 8);
      memcpy(&e->restricted_trust, c + 16, 8);
      memcpy(&e->restricted_other, c + 24, 8);
    }
  }
  *engine_out = e;
  return 1;
}

void TRT_GUEST_ABI crypt_CertFreeCertificateChainEngine(void* engine) {
  if (!engine) return;
  auto* e = (cert_chain_engine*)engine;
  if (e->magic == 0x43454E47u) delete e;
}

// Real issuer chaining over the additional store (and the leaf's own
// store), RSA signature verification, and time validity. The console has
// no trusted root store, so a root is reported CERT_TRUST_IS_UNTRUSTED_ROOT
// unless the caller restricted the engine to a root store containing it.
// Trust is never invented.
int TRT_GUEST_ABI crypt_CertGetCertificateChain(void* engine, const void* leaf,
                                                const void* time_in,
                                                void* store, const void* para,
                                                u32 flags, void* reserved,
                                                void** chain_out) {
  (void)para; (void)flags; (void)reserved;
  if (!leaf || !chain_out) { trt_SetLastError(87); return 0; }
  *chain_out = nullptr;
  cert_context* cur = cert_context_from_guest((void*)leaf);
  std::vector<cert_store*> pools;
  if (store) pools.push_back((cert_store*)store);
  if (cur->store && cur->store != store) pools.push_back(cur->store);
  cert_chain_engine* eng = nullptr;
  if (engine && ((cert_chain_engine*)engine)->magic == 0x43454E47u) {
    eng = (cert_chain_engine*)engine;
    if (eng->restricted_other) pools.push_back(eng->restricted_other);
    if (eng->restricted_trust) pools.push_back(eng->restricted_trust);
    if (eng->restricted_root) pools.push_back(eng->restricted_root);
  }
  std::vector<cert_context*> chain;
  bool partial = false;
  for (int depth = 0; depth < 16; ++depth) {
    chain.push_back(cur);
    if (cur->info.issuer_der == cur->info.subject_der) break;  // self-signed
    cert_context* issuer = nullptr;
    for (cert_store* st : pools) {
      for (cert_context* c : st->certs) {
        if (c->info.subject_der == cur->info.issuer_der &&
            std::find(chain.begin(), chain.end(), c) == chain.end()) {
          issuer = c;
          break;
        }
      }
      if (issuer) break;
    }
    if (!issuer) { partial = true; break; }
    cur = issuer;
  }
  const u64 now = time_in ? *(const u64*)time_in
                          : ((u64)time(nullptr) + 11644473600ull) * 10000000ull;
  auto* obj = new cert_chain_obj();
  obj->certs = chain;
  for (cert_context* c : chain) cert_context_addref(c);
  u32 chain_error = 0;
  obj->elements.resize(chain.size());
  for (size_t i = 0; i < chain.size(); ++i) {
    cert_context* c = chain[i];
    u32 err = 0;
    if (now < c->guest.pCertInfo->NotBefore ||
        now > c->guest.pCertInfo->NotAfter)
      err |= 0x00000001u;  // CERT_TRUST_IS_NOT_TIME_VALID
    cert_context* issuer = i + 1 < chain.size() ? chain[i + 1] : c;
    if (i + 1 < chain.size() || c->info.issuer_der == c->info.subject_der) {
      if (!cert_signature_ok(c, issuer))
        err |= 0x00000004u;  // CERT_TRUST_IS_NOT_SIGNATURE_VALID
    }
    if (i + 1 == chain.size()) {
      bool trusted = false;
      if (eng && eng->restricted_root) {
        for (cert_context* r : eng->restricted_root->certs)
          if (r->der == c->der) trusted = true;
      }
      if (partial) err |= 0x00010000u;  // CERT_TRUST_IS_PARTIAL_CHAIN
      else if (!trusted) err |= 0x00000020u;  // CERT_TRUST_IS_UNTRUSTED_ROOT
    }
    err |= 0x00000040u;  // CERT_TRUST_REVOCATION_STATUS_UNKNOWN
    chain_error |= err;
    win_cert_chain_element& el = obj->elements[i];
    el = win_cert_chain_element{};
    el.cbSize = (u32)sizeof(el);
    el.pCertContext = &c->guest;
    el.TrustStatus = {err, 0};
  }
  for (auto& el : obj->elements) obj->element_ptrs.push_back(&el);
  obj->simple.cbSize = (u32)sizeof(obj->simple);
  obj->simple.TrustStatus = {chain_error, 0};
  obj->simple.cElement = (u32)chain.size();
  obj->simple.rgpElement = obj->element_ptrs.data();
  obj->simple_ptr = &obj->simple;
  obj->guest.cbSize = (u32)sizeof(obj->guest);
  obj->guest.TrustStatus = {chain_error, 0};
  obj->guest.cChain = 1;
  obj->guest.rgpChain = &obj->simple_ptr;
  *chain_out = &obj->guest;
  return 1;
}

int TRT_GUEST_ABI crypt_CertVerifyCertificateChainPolicy(const void* policy,
                                                         const void* chain_in,
                                                         const void* para,
                                                         void* status_in) {
  (void)policy; (void)para;
  if (!chain_in || !status_in) { trt_SetLastError(87); return 0; }
  const win_cert_chain_context* chain =
      (const win_cert_chain_context*)chain_in;
  // CERT_CHAIN_POLICY_STATUS: cbSize, dwError, lChainIndex, lElementIndex, pv
  u8* st = (u8*)status_in;
  const u32 err = chain->TrustStatus.dwErrorStatus & ~0x00000040u;
  u32 dw_error = 0;
  if (err & 0x00000004u) dw_error = 0x80096004u;       // TRUST_E_CERT_SIGNATURE
  else if (err & 0x00000001u) dw_error = 0x800B0101u;  // CERT_E_EXPIRED
  else if (err & 0x00010000u) dw_error = 0x800B010Au;  // CERT_E_CHAINING
  else if (err & 0x00000020u) dw_error = 0x800B0109u;  // CERT_E_UNTRUSTEDROOT
  else if (err) dw_error = 0x800B010Au;
  *(u32*)(st + 4) = dw_error;
  *(int*)(st + 8) = 0;
  *(int*)(st + 12) = 0;
  return 1;  // policy was evaluated; dwError carries the verdict
}

void TRT_GUEST_ABI crypt_CertFreeCertificateContext(void* ctx_in) {
  if (!ctx_in) return;
  cert_context* ctx = cert_context_from_guest(ctx_in);
  cert_context_release(ctx);
}

void TRT_GUEST_ABI crypt_CertFreeCertificateChain(void* chain) {
  if (!chain) return;
  cert_chain_obj* obj = cert_chain_from_guest(chain);
  for (cert_context* c : obj->certs) cert_context_release(c);
  delete obj;
}

void* TRT_GUEST_ABI crypt_CertEnumCertificatesInStore(void* store,
                                                       void* prev) {
  if (!store) return nullptr;
  cert_store* st = (cert_store*)store;
  size_t idx = 0;
  if (prev) {
    cert_context* pc =
        cert_context_from_guest((void*)prev);
    bool found = false;
    for (size_t i = 0; i < st->certs.size(); ++i) {
      if (st->certs[i] == pc) { idx = i + 1; found = true; break; }
    }
    if (!found) return nullptr;
    cert_context_release(pc);  // the enum hands the ref to the next cert
  }
  if (idx >= st->certs.size()) return nullptr;
  cert_context* next = st->certs[idx];
  cert_context_addref(next);
  return &next->guest;
}

int TRT_GUEST_ABI crypt_CertGetCertificateContextProperty(void* ctx_in,
                                                          u32 prop_id,
                                                          void* data,
                                                          u32* data_size) {
  if (!ctx_in || !data_size) { trt_SetLastError(87); return 0; }
  cert_context* ctx =
      cert_context_from_guest((void*)ctx_in);
  // CERT_SHA1_HASH_PROP_ID (3): the SHA-1 hash of the encoded cert.
  if (prop_id == 3) {
    u8 hash[20];
    if (!cert_hash(TRT_HASH_SHA1, ctx->der.data(), (u32)ctx->der.size(), hash)) {
      trt_SetLastError(0x80092004u);
      return 0;
    }
    if (!data) { *data_size = 20; return 1; }
    if (*data_size < 20) { *data_size = 20; trt_SetLastError(234); return 0; }
    memcpy(data, hash, 20);
    *data_size = 20;
    return 1;
  }
  // CERT_MD5_HASH_PROP_ID (4): MD5 of the encoded cert.
  if (prop_id == 4) {
    u8 hash[16];
    if (!cert_hash(TRT_HASH_MD5, ctx->der.data(), (u32)ctx->der.size(), hash)) {
      trt_SetLastError(0x80092004u);
      return 0;
    }
    if (!data) { *data_size = 16; return 1; }
    if (*data_size < 16) { *data_size = 16; trt_SetLastError(234); return 0; }
    memcpy(data, hash, 16);
    *data_size = 16;
    return 1;
  }
  // A property previously set with CertSetCertificateContextProperty.
  auto it = ctx->props.find(prop_id);
  if (it == ctx->props.end()) {
    trt_SetLastError(0x80092004u);  // CRYPT_E_NOT_FOUND
    return 0;
  }
  const std::vector<u8>& v = it->second;
  if (!data) { *data_size = (u32)v.size(); return 1; }
  if (*data_size < v.size()) {
    *data_size = (u32)v.size();
    trt_SetLastError(234);  // ERROR_MORE_DATA
    return 0;
  }
  if (!v.empty()) memcpy(data, v.data(), v.size());
  *data_size = (u32)v.size();
  return 1;
}

int TRT_GUEST_ABI crypt_CertSetCertificateContextProperty(void* ctx_in,
                                                         u32 prop_id,
                                                         u32 flags,
                                                         const void* data) {
  (void)flags;
  if (!ctx_in) { trt_SetLastError(87); return 0; }
  cert_context* ctx =
      cert_context_from_guest((void*)ctx_in);
  // The hash properties are computed, not settable.
  if (prop_id == 3 || prop_id == 4) { trt_SetLastError(87); return 0; }
  if (!data) {
    ctx->props.erase(prop_id);
    return 1;
  }
  // The data is a CRYPT_DATA_BLOB (cbData + pbData) when flags has
  // CERT_SET_PROPERTY_IGNORE_PERSIST_FLAG semantics off; Windows passes a
  // CRYPT_DATA_BLOB pointer here. Take the blob.
  const win_crypt_blob* blob = (const win_crypt_blob*)data;
  std::vector<u8> v;
  if (blob->cbData && blob->pbData)
    v.assign(blob->pbData, blob->pbData + blob->cbData);
  ctx->props[prop_id] = std::move(v);
  return 1;
}

int TRT_GUEST_ABI crypt_CryptBinaryToStringA(const u8* bin, u32 cb_bin,
                                           u32 flags, char* str, u32* pcch) {
  if (!pcch || (!bin && cb_bin > 0)) {
    trt_SetLastError(87);
    return 0;
  }
  const u32 fmt = flags & 0x0FFFFFFFu;
  const bool nocrlf = (flags & 0x40000000u) != 0 || (flags & 0x80000000u) != 0;
  if (fmt == 0x04u /*CRYPT_STRING_HEX*/ || fmt == 0x0Cu /*CRYPT_STRING_HEXRAW*/) {
    static const char k_hex[] = "0123456789abcdef";
    const bool spaces = (fmt == 0x04u);
    const u32 chars = cb_bin ? (cb_bin * (spaces ? 3u : 2u) - (spaces ? 1u : 0u)) : 0u;
    const u32 need = chars + (nocrlf ? 1u : 3u);
    if (!str) { *pcch = need; return 1; }
    if (*pcch < need) { *pcch = need; trt_SetLastError(234); return 0; }
    u32 pos = 0;
    for (u32 i = 0; i < cb_bin; ++i) {
      if (spaces && i > 0) str[pos++] = ' ';
      str[pos++] = k_hex[(bin[i] >> 4) & 0xFu];
      str[pos++] = k_hex[bin[i] & 0xFu];
    }
    if (!nocrlf) { str[pos++] = '\r'; str[pos++] = '\n'; }
    str[pos] = 0;
    *pcch = pos;
    return 1;
  }
  if (fmt == 0x01u /*CRYPT_STRING_BASE64*/ || fmt == 0x00u /*BASE64HEADER*/) {
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const u32 body_len = ((cb_bin + 2u) / 3u) * 4u;
    const char* hdr = (fmt == 0x00u) ? "-----BEGIN CERTIFICATE-----\r\n" : "";
    const char* ftr = (fmt == 0x00u) ? "-----END CERTIFICATE-----\r\n" : "";
    const u32 hl = (u32)strlen(hdr), fl = (u32)strlen(ftr);
    const u32 crlf_len = (nocrlf || fmt == 0x00u) ? (fmt == 0x00u ? 2u : 0u) : 2u;
    const u32 need = hl + body_len + crlf_len + fl + 1u;
    if (!str) { *pcch = need; return 1; }
    if (*pcch < need) { *pcch = need; trt_SetLastError(234); return 0; }
    u32 pos = 0;
    if (hl) { memcpy(str + pos, hdr, hl); pos += hl; }
    for (u32 i = 0; i < cb_bin; i += 3u) {
      const u32 b0 = bin[i];
      const u32 b1 = (i + 1u < cb_bin) ? bin[i + 1u] : 0u;
      const u32 b2 = (i + 2u < cb_bin) ? bin[i + 2u] : 0u;
      const u32 t = (b0 << 16) | (b1 << 8) | b2;
      str[pos++] = k_b64[(t >> 18) & 0x3Fu];
      str[pos++] = k_b64[(t >> 12) & 0x3Fu];
      str[pos++] = (i + 1u < cb_bin) ? k_b64[(t >> 6) & 0x3Fu] : '=';
      str[pos++] = (i + 2u < cb_bin) ? k_b64[t & 0x3Fu] : '=';
    }
    if (crlf_len) { str[pos++] = '\r'; str[pos++] = '\n'; }
    if (fl) { memcpy(str + pos, ftr, fl); pos += fl; }
    str[pos] = 0;
    *pcch = pos;
    return 1;
  }
  log_line("crypt32: CryptBinaryToStringA unsupported format -> FALSE");
  trt_SetLastError(87);
  return 0;
}

// Search a real in-memory store; NULL means no further match.
void* TRT_GUEST_ABI crypt_CertFindCertificateInStore(void* store,
                                                      u32 encoding,
                                                      u32 find_flags,
                                                      u32 find_type,
                                                      const void* find_para,
                                                      void* prev) {
  (void)encoding; (void)find_flags;
  if (!store) return nullptr;
  cert_store* st = (cert_store*)store;
  size_t start = 0;
  if (prev) {
    cert_context* pc =
        cert_context_from_guest((void*)prev);
    bool found = false;
    for (size_t i = 0; i < st->certs.size(); ++i) {
      if (st->certs[i] == pc) { start = i + 1; found = true; break; }
    }
    if (!found) return nullptr;
    cert_context_release(pc);
  }
  // CERT_FIND_SHA1_HASH (0x10000): find_para is a CRYPT_HASH_BLOB.
  // CERT_FIND_SUBJECT_STR (0x80007) / CERT_FIND_ISSUER_STR (0x80004):
  // find_para is a substring of the subject/issuer display name.
  for (size_t i = start; i < st->certs.size(); ++i) {
    cert_context* c = st->certs[i];
    bool match = false;
    if (find_type == 0x10000) {  // CERT_FIND_SHA1_HASH
      const win_crypt_blob* hb = (const win_crypt_blob*)find_para;
      if (hb && hb->cbData == 20 && hb->pbData) {
        u8 hash[20];
        if (cert_hash(TRT_HASH_SHA1, c->der.data(), (u32)c->der.size(), hash) &&
            memcmp(hash, hb->pbData, 20) == 0)
          match = true;
      }
    } else if (find_type == 0x70007 || find_type == 0x80007 ||
               find_type == 0x70004 || find_type == 0x80004) {
      // CERT_FIND_SUBJECT_STR_A/W (0x70007/0x80007),
      // CERT_FIND_ISSUER_STR_A/W (0x70004/0x80004).
      if (find_para) {
        std::string hay = cert_name_to_string(
            (find_type & 0xFFFFu) == 7 ? c->info.subject : c->info.issuer);
        std::string n;
        if ((find_type >> 16) == 8) {
          char utf8[512];
          trt_utf16_to_utf8((const u16*)find_para, utf8, sizeof(utf8));
          n = utf8;
        } else {
          n = (const char*)find_para;
        }
        for (char& ch : hay) ch = (char)tolower((unsigned char)ch);
        for (char& ch : n) ch = (char)tolower((unsigned char)ch);
        if (!n.empty() && hay.find(n) != std::string::npos) match = true;
      }
    } else if (find_type == 0) {  // CERT_FIND_ANY
      match = true;
    }
    if (match) {
      cert_context_addref(c);
      return &c->guest;
    }
  }
  return nullptr;
}

void* TRT_GUEST_ABI crypt_CertFindExtension(const char* oid, u32 count,
                                            const void* exts) {
  // exts is an array of CERT_EXTENSION (32 bytes each).
  if (!oid || !exts) return nullptr;
  const win_cert_extension* arr = (const win_cert_extension*)exts;
  for (u32 i = 0; i < count; ++i) {
    if (arr[i].pszObjId && strcmp(arr[i].pszObjId, oid) == 0)
      return (void*)&arr[i];
  }
  return nullptr;
}

u32 TRT_GUEST_ABI crypt_CertGetNameStringW(const void* ctx_in, u32 type,
                                           u32 flags, void* type_para,
                                           u16* name, u32 size) {
  if (!ctx_in) { trt_SetLastError(87); return 0; }
  const cert_context* ctx = cert_context_from_guest(ctx_in);
  const std::vector<u16> w =
      utf8_to_utf16(cert_name_string(ctx, type, flags, type_para));
  const u32 need = (u32)w.size() + 1;
  if (!name || size == 0) return need;
  const u32 copy = size - 1 < w.size() ? size - 1 : (u32)w.size();
  for (u32 i = 0; i < copy; ++i) name[i] = w[i];
  name[copy] = 0;
  return need;
}

u32 TRT_GUEST_ABI crypt_CertGetNameStringA(const void* ctx_in, u32 type,
                                           u32 flags, void* type_para,
                                           char* name, u32 size) {
  if (!ctx_in) { trt_SetLastError(87); return 0; }
  const cert_context* ctx = cert_context_from_guest(ctx_in);
  const std::string s = cert_name_string(ctx, type, flags, type_para);
  const u32 need = (u32)s.size() + 1;
  if (!name || size == 0) return need;
  const u32 copy = size - 1 < s.size() ? size - 1 : (u32)s.size();
  if (copy) memcpy(name, s.data(), copy);
  name[copy] = 0;
  return need;
}

// Intersection of EKU extensions, following Wine dlls/crypt32/cert.c:
// no EKU on any certificate means all usages are valid (*cNumOIDs = -1);
// otherwise rghOIDs is one buffer holding the pointer array then strings.
int TRT_GUEST_ABI crypt_CertGetValidUsages(u32 count, const void** certs,
                                           int* num_oids,
                                           const char** oids,
                                           u32* cb_oids) {
  if (!num_oids || !cb_oids || (count && !certs)) {
    trt_SetLastError(87);
    return 0;
  }
  bool restricted = false;
  std::vector<std::string> valid;
  for (u32 i = 0; i < count; ++i) {
    if (!certs[i]) { trt_SetLastError(87); return 0; }
    std::vector<std::string> cur;
    if (!cert_eku_oids(cert_context_from_guest(certs[i])->info, &cur))
      continue;
    if (!restricted) {
      restricted = true;
      valid = cur;
    } else {
      std::vector<std::string> keep;
      for (const std::string& o : valid)
        if (std::find(cur.begin(), cur.end(), o) != cur.end()) keep.push_back(o);
      valid = keep;
    }
  }
  if (!restricted) {
    *num_oids = -1;
    *cb_oids = 0;
    return 1;
  }
  *num_oids = (int)valid.size();
  u32 need = (u32)(valid.size() * sizeof(const char*));
  for (const std::string& o : valid) need += (u32)o.size() + 1;
  if (!oids) { *cb_oids = need; return 1; }
  if (*cb_oids < need) {
    *cb_oids = need;
    trt_SetLastError(234);
    return 0;
  }
  char* next = (char*)oids + valid.size() * sizeof(const char*);
  for (size_t i = 0; i < valid.size(); ++i) {
    oids[i] = next;
    memcpy(next, valid[i].c_str(), valid[i].size() + 1);
    next += valid[i].size() + 1;
  }
  *cb_oids = need;
  return 1;
}

int TRT_GUEST_ABI crypt_CertGetEnhancedKeyUsage(const void* ctx_in, u32 flags,
                                                void* usage, u32* size) {
  (void)flags;  // extension form; no separate EKU property is stored
  if (!ctx_in || !size) { trt_SetLastError(87); return 0; }
  const cert_context* ctx = cert_context_from_guest(ctx_in);
  std::vector<std::string> oids;
  if (!cert_eku_oids(ctx->info, &oids)) {
    // Windows/Wine: absent EKU is CRYPT_E_NOT_FOUND, with an empty
    // usage structure when the caller supplied room for it.
    if (usage && *size >= sizeof(win_cert_enhkey_usage)) {
      win_cert_enhkey_usage* out = (win_cert_enhkey_usage*)usage;
      out->cUsageIdentifier = 0;
      out->rgpszUsageIdentifier = nullptr;
    }
    *size = (u32)sizeof(win_cert_enhkey_usage);
    trt_SetLastError(0x80092004u);
    return 0;
  }
  u32 need = (u32)(sizeof(win_cert_enhkey_usage) +
                   oids.size() * sizeof(const char*));
  for (const std::string& o : oids) need += (u32)o.size() + 1;
  if (!usage) { *size = need; return 1; }
  if (*size < need) { *size = need; trt_SetLastError(234); return 0; }
  win_cert_enhkey_usage* out = (win_cert_enhkey_usage*)usage;
  out->cUsageIdentifier = (u32)oids.size();
  const char** arr =
      (const char**)((u8*)usage + sizeof(win_cert_enhkey_usage));
  out->rgpszUsageIdentifier = arr;
  u8* strp = (u8*)usage + sizeof(win_cert_enhkey_usage) +
             oids.size() * sizeof(const char*);
  for (size_t i = 0; i < oids.size(); ++i) {
    memcpy(strp, oids[i].c_str(), oids[i].size() + 1);
    arr[i] = (const char*)strp;
    strp += oids[i].size() + 1;
  }
  *size = need;
  return 1;
}

// pbKeyUsage is a plain byte buffer, not a structure. The extension value
// is a DER BIT STRING TLV; copy its content bytes after the unused-bits
// byte, zero the remainder, and fail (buffer zeroed) when absent.
int TRT_GUEST_ABI crypt_CertGetIntendedKeyUsage(u32 encoding,
                                                const void* info_in,
                                                void* usage, u32 size) {
  (void)encoding;
  if (!info_in || (!usage && size)) { trt_SetLastError(87); return 0; }
  u8* out = (u8*)usage;
  if (size) memset(out, 0, size);
  const win_cert_info* info = (const win_cert_info*)info_in;
  const win_cert_extension* ext = cert_find_extension(info, "2.5.29.15");
  if (!ext) ext = cert_find_extension(info, "2.5.29.2");
  if (!ext || !ext->Value.pbData || ext->Value.cbData == 0) {
    trt_SetLastError(0x80092004u);
    return 0;
  }
  der_tlv bits;
  if (!der_read(ext->Value.pbData,
                ext->Value.pbData + ext->Value.cbData, &bits) ||
      bits.tag != 0x03 || bits.len < 1) {
    trt_SetLastError(0x80092004u);
    return 0;
  }
  const u32 have = bits.len - 1;
  const u32 copy = size < have ? size : have;
  if (copy) memcpy(out, bits.value + 1, copy);
  return 1;
}

int TRT_GUEST_ABI crypt_CertVerifySubjectCertificateContext(const void* subject,
                                                           const void* issuer,
                                                           u32* flags) {
  if (!subject || !issuer) { trt_SetLastError(87); return 0; }
  const win_cert_context* subj = (const win_cert_context*)subject;
  const win_cert_context* iss = (const win_cert_context*)issuer;
  const cert_context* sc =
      cert_context_from_guest((const void*)subj);
  const cert_context* ic =
      cert_context_from_guest((const void*)iss);
  // The issuer name must match the subject's issuer name, and the
  // signature must verify with the issuer's public key.
  if (sc->info.issuer_der != ic->info.subject_der) {
    if (flags) *flags = 0x00000001u;  // CERT_STORE_SIGNATURE_FLAG
    trt_SetLastError(0x80092004u);
    return 0;
  }
  if (ic->info.pubkey_alg_oid != "1.2.840.113549.1.1.1") {
    // Non-RSA issuer: cannot verify here (Batch 4 covers EC).
    if (flags) *flags = 0x00000001u;
    trt_SetLastError(0x80092004u);
    return 0;
  }
  if (!rsa_verify_pkcs1(ic->info.pubkey_modulus, ic->info.pubkey_exponent,
                        sc->info.signature, sc->info.tbs,
                        sc->info.sig_hash_oid)) {
    if (flags) *flags = 0x00000001u;
    trt_SetLastError(0x80092004u);
    return 0;
  }
  if (flags) *flags = 0;
  return 1;
}

void* TRT_GUEST_ABI crypt_CertDuplicateCertificateContext(void* ctx_in) {
  if (!ctx_in) return nullptr;
  cert_context* ctx = cert_context_from_guest((void*)ctx_in);
  cert_context_addref(ctx);
  return ctx_in;
}

int TRT_GUEST_ABI crypt_CryptProtectData(const void* in_in,
                                        const u16* descr,
                                        const void* entropy_in, void* reserved,
                                        void* prompt, u32 flags,
                                        void* out_in) {
  (void)reserved; (void)prompt; (void)flags;
  const win_crypt_blob* in = (const win_crypt_blob*)in_in;
  const win_crypt_blob* entropy = (const win_crypt_blob*)entropy_in;
  win_crypt_blob* out = (win_crypt_blob*)out_in;
  if (!in || !out || (!in->pbData && in->cbData)) {
    trt_SetLastError(87);
    return 0;
  }
  out->cbData = 0;
  out->pbData = nullptr;
  u8 master[32];
  if (!dpapi_master_key(master)) { trt_SetLastError(0x80090020u); return 0; }
  u8 salt[16], iv[16];
  trt_csprng_fill(salt, 16);
  trt_csprng_fill(iv, 16);
  u8 enc_key[32], mac_key[32];
  dpapi_derive(master, salt, entropy, "enc", enc_key);
  dpapi_derive(master, salt, entropy, "mac", mac_key);
  // Plaintext: u32 description bytes (UTF-16, no NUL) | description | data
  std::vector<u8> plain;
  u32 descr_bytes = 0;
  if (descr) while (descr[descr_bytes / 2]) descr_bytes += 2;
  u8 hdr[4];
  store_le32(hdr, descr_bytes);
  plain.insert(plain.end(), hdr, hdr + 4);
  if (descr_bytes)
    plain.insert(plain.end(), (const u8*)descr,
                 (const u8*)descr + descr_bytes);
  if (in->cbData)
    plain.insert(plain.end(), in->pbData, in->pbData + in->cbData);
  const size_t padded = (plain.size() / 16 + 1) * 16;
  const u8 p = (u8)(padded - plain.size());
  plain.resize(padded, p);
  const aes_key ek = aes_expand(enc_key, 32);
  u8 chain[16];
  memcpy(chain, iv, 16);
  for (size_t off = 0; off < plain.size(); off += 16) {
    u8 block[16];
    for (int i = 0; i < 16; ++i) block[i] = (u8)(plain[off + i] ^ chain[i]);
    aes_encrypt_block(ek, block, chain);
    memcpy(plain.data() + off, chain, 16);
  }
  std::vector<u8> blob;
  const char* magic = "TRTDPAPI1";
  blob.insert(blob.end(), magic, magic + 9);
  blob.insert(blob.end(), salt, salt + 16);
  blob.insert(blob.end(), iv, iv + 16);
  blob.insert(blob.end(), plain.begin(), plain.end());
  u8 mac[32];
  hmac_hash(TRT_HASH_SHA256, mac_key, 32, blob.data(), (u32)blob.size(), mac);
  blob.insert(blob.end(), mac, mac + 32);
  u8* mem = crypt_guest_alloc(blob.size());
  if (!mem) { trt_SetLastError(8); return 0; }
  memcpy(mem, blob.data(), blob.size());
  out->cbData = (u32)blob.size();
  out->pbData = mem;
  return 1;
}

int TRT_GUEST_ABI crypt_CryptUnprotectData(const void* in_in,
                                          u16** descr_out,
                                          const void* entropy_in,
                                          void* reserved, void* prompt,
                                          u32 flags, void* out_in) {
  (void)reserved; (void)prompt; (void)flags;
  const win_crypt_blob* in = (const win_crypt_blob*)in_in;
  const win_crypt_blob* entropy = (const win_crypt_blob*)entropy_in;
  win_crypt_blob* out = (win_crypt_blob*)out_in;
  if (descr_out) *descr_out = nullptr;
  if (!in || !out || !in->pbData) { trt_SetLastError(87); return 0; }
  out->cbData = 0;
  out->pbData = nullptr;
  const u32 n = in->cbData;
  if (n < 9 + 16 + 16 + 16 + 32 || memcmp(in->pbData, "TRTDPAPI1", 9) ||
      (n - 9 - 32 - 32) % 16) {
    trt_SetLastError(0x80090005u);  // NTE_BAD_DATA
    return 0;
  }
  u8 master[32];
  if (!dpapi_master_key(master)) { trt_SetLastError(0x80090020u); return 0; }
  const u8* salt = in->pbData + 9;
  const u8* iv = salt + 16;
  u8 enc_key[32], mac_key[32];
  dpapi_derive(master, salt, entropy, "enc", enc_key);
  dpapi_derive(master, salt, entropy, "mac", mac_key);
  u8 mac[32];
  hmac_hash(TRT_HASH_SHA256, mac_key, 32, in->pbData, n - 32, mac);
  u8 diff = 0;
  for (int i = 0; i < 32; ++i) diff |= (u8)(mac[i] ^ in->pbData[n - 32 + i]);
  if (diff) { trt_SetLastError(0x80090005u); return 0; }
  std::vector<u8> plain(iv + 16, in->pbData + n - 32);
  const aes_key ek = aes_expand(enc_key, 32);
  u8 chain[16];
  memcpy(chain, iv, 16);
  for (size_t off = 0; off < plain.size(); off += 16) {
    u8 block[16], dec[16];
    memcpy(block, plain.data() + off, 16);
    aes_decrypt_block(ek, block, dec);
    for (int i = 0; i < 16; ++i) dec[i] ^= chain[i];
    memcpy(chain, block, 16);
    memcpy(plain.data() + off, dec, 16);
  }
  const u32 p = plain.back();
  if (p == 0 || p > 16 || p > plain.size()) {
    trt_SetLastError(0x80090005u);
    return 0;
  }
  for (size_t i = plain.size() - p; i < plain.size(); ++i)
    if (plain[i] != p) { trt_SetLastError(0x80090005u); return 0; }
  plain.resize(plain.size() - p);
  if (plain.size() < 4) { trt_SetLastError(0x80090005u); return 0; }
  const u32 descr_bytes = load_le32(plain.data());
  if (4ull + descr_bytes > plain.size()) {
    trt_SetLastError(0x80090005u);
    return 0;
  }
  if (descr_out) {
    u8* mem = crypt_guest_alloc(descr_bytes + 2);
    if (!mem) { trt_SetLastError(8); return 0; }
    memcpy(mem, plain.data() + 4, descr_bytes);
    *descr_out = (u16*)mem;
  }
  const size_t data_len = plain.size() - 4 - descr_bytes;
  u8* mem = crypt_guest_alloc(data_len);
  if (!mem) { trt_SetLastError(8); return 0; }
  if (data_len) memcpy(mem, plain.data() + 4 + descr_bytes, data_len);
  out->cbData = (u32)data_len;
  out->pbData = mem;
  return 1;
}

int TRT_GUEST_ABI crypt_CryptStringToBinaryA(const char* str, u32 cch,
                                             u32 flags, u8* out, u32* cb_out,
                                             u32* skip, u32* actual) {
  if (!str) { trt_SetLastError(87); return 0; }
  return crypt_string_to_binary(cch ? std::string(str, cch) : std::string(str),
                                flags, out, cb_out, skip, actual);
}
int TRT_GUEST_ABI crypt_CryptStringToBinaryW(const u16* str, u32 cch,
                                             u32 flags, u8* out, u32* cb_out,
                                             u32* skip, u32* actual) {
  if (!str) { trt_SetLastError(87); return 0; }
  std::string text;
  for (u32 i = 0; str[i] && (!cch || i < cch); ++i)
    text += str[i] < 128 ? (char)str[i] : '?';
  return crypt_string_to_binary(text, flags, out, cb_out, skip, actual);
}

int TRT_GUEST_ABI crypt_CryptQueryObject(u32 object_type, const void* object,
                                         u32 expected_content,
                                         u32 expected_format, u32 flags,
                                         u32* encoding_out,
                                         u32* content_out, u32* format_out,
                                         void** store_out, void** msg_out,
                                         const void** context_out) {
  (void)expected_content; (void)expected_format; (void)flags;
  if (store_out) *store_out = nullptr;
  if (msg_out) *msg_out = nullptr;
  if (context_out) *context_out = nullptr;
  // CERT_QUERY_OBJECT_BLOB (2): a CRYPT_DATA_BLOB holding DER or PEM.
  // File objects need the VFS read path and are not claimed here.
  if (object_type != 2 || !object) { trt_SetLastError(50); return 0; }
  const win_crypt_blob* blob = (const win_crypt_blob*)object;
  if (!blob->pbData || !blob->cbData) { trt_SetLastError(87); return 0; }
  std::vector<u8> der(blob->pbData, blob->pbData + blob->cbData);
  u32 format = 1;  // CERT_QUERY_FORMAT_BINARY
  cert_context* ctx = cert_context_from_der(der.data(), (u32)der.size());
  if (!ctx) {
    std::vector<u8> pem;
    if (decode_pem_text(std::string((const char*)blob->pbData, blob->cbData),
                        &pem)) {
      ctx = cert_context_from_der(pem.data(), (u32)pem.size());
      format = 3;  // CERT_QUERY_FORMAT_BASE64_ENCODED
    }
  }
  if (!ctx) { trt_SetLastError(0x80092002u); return 0; }
  if (encoding_out) *encoding_out = 1;  // X509_ASN_ENCODING
  if (content_out) *content_out = 1;    // CERT_QUERY_CONTENT_CERT
  if (format_out) *format_out = format;
  if (context_out) *context_out = &ctx->guest;
  else cert_context_release(ctx);
  return 1;
}


// ---- CryptEncodeObject ---------------------------------------------------
// Telemetry (Master Key): CryptEncodeObject fell through to the OS. The
// struct types games actually encode are the two name forms below; both
// get real DER output. Anything else fails with ERROR_INVALID_PARAMETER,
// the API's own answer for an unknown struct type.
struct crypt32_blob {
  u32 cb;
  u8* pb;
};
struct crypt32_rdn_attr {
  const char* oid;
  u32 value_type;
  crypt32_blob value;
};
struct crypt32_rdn {
  u32 count;
  crypt32_rdn_attr* attrs;
};
struct crypt32_name_info {
  u32 count;
  crypt32_rdn* rdns;
};
struct crypt32_name_value {
  u32 value_type;
  crypt32_blob value;
};

struct der_buf {
  u8 data[8192];
  u32 len = 0;
  bool ok = true;
  void put(u8 b) {
    if (len < sizeof(data)) data[len++] = b;
    else ok = false;
  }
  void putn(const u8* p, u32 n) {
    for (u32 i = 0; i < n; ++i) put(p[i]);
  }
};
static void der_len(der_buf& b, u32 n) {
  if (n < 0x80) {
    b.put((u8)n);
  } else if (n < 256) {
    b.put(0x81);
    b.put((u8)n);
  } else {
    b.put(0x82);
    b.put((u8)(n >> 8));
    b.put((u8)n);
  }
}
static void der_oid(der_buf& out, const char* oid) {
  // Parse "a.b.c..." — content bytes only; caller writes tag + length.
  u32 arcs[16];
  u32 na = 0;
  const char* p = oid;
  while (*p && na < 16) {
    u32 v = 0;
    bool any = false;
    while (*p >= '0' && *p <= '9') {
      v = v * 10 + (u32)(*p - '0');
      ++p;
      any = true;
    }
    if (!any) break;
    arcs[na++] = v;
    if (*p == '.') ++p;
  }
  if (na < 2) {
    out.ok = false;
    return;
  }
  out.put((u8)(arcs[0] * 40 + arcs[1]));
  for (u32 i = 2; i < na; ++i) {
    u32 v = arcs[i];
    u8 tmp[5];
    int n = 0;
    do {
      tmp[n++] = (u8)(v & 0x7F);
      v >>= 7;
    } while (v);
    for (int k = n - 1; k >= 0; --k)
      out.put((u8)(tmp[k] | (k != 0 ? 0x80 : 0)));
  }
}
// Append one RDN attribute value (tag + length + content) to out.
// value_type is CERT_RDN_* (flags live above bit 15 and are masked off).
static void der_rdn_value(der_buf& out, u32 value_type, const u8* blob,
                          u32 blob_len) {
  const u32 t = value_type & 0xFFu;
  if (t == 0 || t == 1) {  // ANY_TYPE / ENCODED_BLOB: already DER
    out.putn(blob, blob_len);
    return;
  }
  u8 tag = 0;
  switch (t) {
    case 2: tag = 0x04; break;   // OCTET_STRING
    case 3: tag = 0x12; break;   // NUMERIC_STRING
    case 4: tag = 0x13; break;   // PRINTABLE_STRING
    case 5: tag = 0x14; break;   // TELETEX_STRING
    case 6: tag = 0x15; break;   // VIDEOTEX_STRING
    case 7: tag = 0x16; break;   // IA5_STRING
    case 8: tag = 0x19; break;   // GRAPHIC_STRING
    case 9: tag = 0x1A; break;   // VISIBLE_STRING
    case 10: tag = 0x1B; break;  // GENERAL_STRING
    case 11: tag = 0x1C; break;  // UNIVERSAL_STRING
    case 13: tag = 0x1E; break;  // UNICODE_STRING -> BMPString
    case 14: tag = 0x0C; break;  // UTF8_STRING
    default: out.ok = false; return;
  }
  out.put(tag);
  if (t == 13) {
    // Blob is UTF-16LE (a trailing NUL pair is not part of the value);
    // BMPString is the same code units big-endian.
    u32 n = blob_len / 2;
    if (n > 0 && blob[blob_len - 1] == 0 && blob[blob_len - 2] == 0) --n;
    der_len(out, n * 2);
    for (u32 i = 0; i < n; ++i) {
      out.put(blob[i * 2 + 1]);
      out.put(blob[i * 2]);
    }
    return;
  }
  der_len(out, blob_len);
  out.putn(blob, blob_len);
}
static bool der_encode_name(const crypt32_name_info* info, der_buf& out) {
  // Encode each RDN into its own buffer, then wrap: Name is a SEQUENCE OF
  // SET OF SEQUENCE { OID, value }.
  der_buf rdns;
  for (u32 r = 0; r < info->count; ++r) {
    der_buf set_body;
    for (u32 a = 0; a < info->rdns[r].count; ++a) {
      const crypt32_rdn_attr& at = info->rdns[r].attrs[a];
      der_buf atv;
      der_buf oid_body;
      der_oid(oid_body, at.oid ? at.oid : "");
      atv.put(0x06);
      der_len(atv, oid_body.len);
      atv.putn(oid_body.data, oid_body.len);
      der_rdn_value(atv, at.value_type, at.value.pb, at.value.cb);
      if (!atv.ok || !oid_body.ok) return false;
      set_body.put(0x30);
      der_len(set_body, atv.len);
      set_body.putn(atv.data, atv.len);
    }
    if (!set_body.ok) return false;
    rdns.put(0x31);
    der_len(rdns, set_body.len);
    rdns.putn(set_body.data, set_body.len);
  }
  if (!rdns.ok) return false;
  out.put(0x30);
  der_len(out, rdns.len);
  out.putn(rdns.data, rdns.len);
  return out.ok;
}

int TRT_GUEST_ABI crypt_CryptEncodeObject(u32 encoding, const char* struct_type,
                                          const void* pv, u8* out,
                                          u32* out_len) {
  (void)encoding;
  if (!out_len || !pv) {
    trt_SetLastError(87);
    return 0;
  }
  const uintptr_t id = (uintptr_t)struct_type;
  der_buf enc;
  bool done = false;
  if (id == 7) {  // X509_NAME
    done = der_encode_name((const crypt32_name_info*)pv, enc);
  } else {
    // Everything else (X509_PUBLIC_KEY_INFO and the rest) belongs to the
    // shipped encoder.
    return trt_CryptEncodeObject(encoding, struct_type, pv, out, out_len);
  }
  if (!done) {
    trt_SetLastError(87);  // unknown struct type / unsupported value type
    return 0;
  }
  if (!out) {
    *out_len = enc.len;
    return 1;
  }
  if (*out_len < enc.len) {
    *out_len = enc.len;
    trt_SetLastError(234);  // ERROR_MORE_DATA
    return 0;
  }
  memcpy(out, enc.data, enc.len);
  *out_len = enc.len;
  return 1;
}


// ---- CryptDecodeObjectEx / CryptDecodeObject (run 87, UnleashedRecomp) --
// Was an "os fallback" to the real console crypt32. X509_NAME (struct id
// 7, the mirror of crypt_CryptEncodeObject above) gets a real DER decode
// into CERT_NAME_INFO; other struct types fail honestly. Value types use
// this file's CERT_RDN_* numbering (see der_rdn_value).
namespace {
u32 der_tag_value_type(u8 tag) {
  switch (tag) {
    case 0x04: return 2;   // OCTET_STRING
    case 0x12: return 3;   // NUMERIC_STRING
    case 0x13: return 4;   // PRINTABLE_STRING
    case 0x14: return 5;   // TELETEX_STRING
    case 0x15: return 6;   // VIDEOTEX_STRING
    case 0x16: return 7;   // IA5_STRING
    case 0x19: return 8;   // GRAPHIC_STRING
    case 0x1A: return 9;   // VISIBLE_STRING
    case 0x1B: return 10;  // GENERAL_STRING
    case 0x1C: return 11;  // UNIVERSAL_STRING
    case 0x1E: return 13;  // UNICODE_STRING (BMPString)
    case 0x0C: return 14;  // UTF8_STRING
    default: return 1;     // ENCODED_BLOB: value is the full TLV
  }
}
struct decoded_attr {
  std::string oid;
  u32 value_type = 1;
  std::vector<u8> value;
};
bool der_decode_name(const u8* p, u32 len,
                     std::vector<std::vector<decoded_attr>>* out) {
  der_tlv name;
  if (!der_read(p, p + len, &name) || name.tag != 0x30) return false;
  const u8* q = name.value;
  const u8* end = name.value + name.len;
  while (q < end) {
    der_tlv set;
    if (!der_read(q, end, &set) || set.tag != 0x31) return false;
    std::vector<decoded_attr> rdn;
    const u8* r = set.value;
    const u8* rend = set.value + set.len;
    while (r < rend) {
      der_tlv atv;
      if (!der_read(r, rend, &atv) || atv.tag != 0x30) return false;
      der_tlv oid, val;
      if (!der_read(atv.value, atv.value + atv.len, &oid) ||
          oid.tag != 0x06)
        return false;
      if (!der_read(oid.next, atv.value + atv.len, &val)) return false;
      decoded_attr a;
      a.oid = der_oid_string(oid.value, oid.len);
      if (a.oid.empty()) return false;
      a.value_type = der_tag_value_type(val.tag);
      if (a.value_type == 1) {
        // ENCODED_BLOB carries the whole TLV, header included.
        const u8* tlv = oid.next;
        a.value.assign(tlv, val.next);
      } else if (val.tag == 0x1E) {
        // BMPString is UTF-16BE; CERT_RDN_UNIVERSAL/UNICODE blobs in this
        // bridge are UTF-16LE (see der_rdn_value), so byte-swap.
        if (val.len % 2) return false;
        a.value.resize(val.len);
        for (u32 i = 0; i + 1 < val.len; i += 2) {
          a.value[i] = val.value[i + 1];
          a.value[i + 1] = val.value[i];
        }
      } else {
        a.value.assign(val.value, val.value + val.len);
      }
      rdn.push_back(std::move(a));
      r = atv.next;
    }
    if (rdn.empty()) return false;
    out->push_back(std::move(rdn));
    q = set.next;
  }
  return true;
}
u32 align8(u32 n) { return (n + 7) & ~7u; }
}  // namespace

int TRT_GUEST_ABI crypt_CryptDecodeObjectEx(u32 encoding,
                                            const char* struct_type,
                                            const u8* encoded, u32 encoded_len,
                                            u32 flags, void* decode_para,
                                            void* struct_info,
                                            u32* struct_info_len) {
  (void)encoding;
  if (!encoded || !encoded_len || !struct_info_len) {
    trt_SetLastError(87);
    return 0;
  }
  if ((uintptr_t)struct_type != 7) {  // only X509_NAME is decoded here
    trt_SetLastError(87);
    return 0;
  }
  std::vector<std::vector<decoded_attr>> rdns;
  if (!der_decode_name(encoded, encoded_len, &rdns)) {
    trt_SetLastError(0x8009310Bu);  // CRYPT_E_ASN1_BADTAG
    return 0;
  }
  u32 total_attrs = 0, strings = 0;
  for (const auto& rdn : rdns)
    for (const auto& a : rdn) {
      ++total_attrs;
      strings += align8((u32)a.oid.size() + 1) + align8((u32)a.value.size());
    }
  const u32 needed = align8((u32)sizeof(crypt32_name_info)) +
                     align8((u32)rdns.size() * (u32)sizeof(crypt32_rdn)) +
                     total_attrs * (u32)sizeof(crypt32_rdn_attr) + strings;
  const bool alloc_flag = (flags & 0x8000u) != 0;  // CRYPT_DECODE_ALLOC_FLAG
  if (!struct_info) {
    *struct_info_len = needed;
    return 1;
  }
  u8* base = nullptr;
  if (alloc_flag) {
    using alloc_fn = void*(TRT_GUEST_ABI*)(u32);
    alloc_fn alloc = nullptr;
    if (decode_para) {
      // CRYPT_DECODE_PARA { u32 cbSize; pfnAlloc; pfnFree; }
      alloc = *(alloc_fn*)((u8*)decode_para + sizeof(void*));
    }
    base = (u8*)(alloc ? alloc(needed) : malloc(needed));
    if (!base) {
      trt_SetLastError(8);  // ERROR_NOT_ENOUGH_MEMORY
      return 0;
    }
    *(void**)struct_info = base;
  } else {
    if (*struct_info_len < needed) {
      *struct_info_len = needed;
      trt_SetLastError(234);  // ERROR_MORE_DATA
      return 0;
    }
    base = (u8*)struct_info;
  }
  memset(base, 0, needed);
  u8* cur = base;
  auto take = [&cur](u32 n) {
    u8* p = cur;
    cur += align8(n);
    return p;
  };
  crypt32_name_info* info =
      (crypt32_name_info*)take((u32)sizeof(crypt32_name_info));
  crypt32_rdn* rdn_arr =
      (crypt32_rdn*)take((u32)rdns.size() * (u32)sizeof(crypt32_rdn));
  info->count = (u32)rdns.size();
  info->rdns = rdn_arr;
  for (size_t i = 0; i < rdns.size(); ++i) {
    crypt32_rdn_attr* attrs = (crypt32_rdn_attr*)take(
        (u32)rdns[i].size() * (u32)sizeof(crypt32_rdn_attr));
    rdn_arr[i].count = (u32)rdns[i].size();
    rdn_arr[i].attrs = attrs;
    for (size_t j = 0; j < rdns[i].size(); ++j) {
      const decoded_attr& a = rdns[i][j];
      char* oid = (char*)take((u32)a.oid.size() + 1);
      memcpy(oid, a.oid.c_str(), a.oid.size() + 1);
      u8* value = take((u32)a.value.size());
      if (!a.value.empty()) memcpy(value, a.value.data(), a.value.size());
      attrs[j].oid = oid;
      attrs[j].value_type = a.value_type;
      attrs[j].value.cb = (u32)a.value.size();
      attrs[j].value.pb = value;
    }
  }
  *struct_info_len = needed;
  return 1;
}
int TRT_GUEST_ABI crypt_CryptDecodeObject(u32 encoding,
                                          const char* struct_type,
                                          const u8* encoded, u32 encoded_len,
                                          u32 flags, void* struct_info,
                                          u32* struct_info_len) {
  return crypt_CryptDecodeObjectEx(encoding, struct_type, encoded,
                                   encoded_len, flags, nullptr, struct_info,
                                   struct_info_len);
}

// ---- PFX (run 87, UnleashedRecomp): no PFX parser / cert store offline --
// PFXIsPFXBlob is a real DER check (SEQUENCE { INTEGER 3, ... }). Import
// and password verification cannot be done honestly without a parser, so
// they fail with NTE_FAIL and the caller takes its no-cert path, instead
// of the OS fallback parsing guest blobs in the real console crypt32.
int TRT_GUEST_ABI crypt_PFXIsPFXBlob(const void* pfx) {
  if (!pfx) return 0;
  const crypt32_blob* blob = (const crypt32_blob*)pfx;
  if (!blob->pb || !blob->cb) return 0;
  der_tlv seq, version;
  if (!der_read(blob->pb, blob->pb + blob->cb, &seq) || seq.tag != 0x30)
    return 0;
  if (!der_read(seq.value, seq.value + seq.len, &version) ||
      version.tag != 0x02 || version.len != 1 || version.value[0] != 3)
    return 0;
  return 1;
}
void* TRT_GUEST_ABI crypt_PFXImportCertStore(const void* pfx,
                                             const u16* password, u32 flags) {
  (void)password;
  (void)flags;
  if (!pfx || !((const crypt32_blob*)pfx)->pb ||
      !((const crypt32_blob*)pfx)->cb) {
    trt_SetLastError(87);
    return nullptr;
  }
  log_line("crypt32: PFXImportCertStore -> NULL (no PFX parser on console)");
  trt_SetLastError(0x80090020u);  // NTE_FAIL
  return nullptr;
}
int TRT_GUEST_ABI crypt_PFXVerifyPassword(const void* pfx,
                                          const u16* password, u32 flags) {
  (void)password;
  (void)flags;
  if (!pfx) {
    trt_SetLastError(87);
    return 0;
  }
  trt_SetLastError(0x80090020u);  // NTE_FAIL: cannot verify offline
  return 0;
}


// ============================================================================
// Wine POSIX-to-MSIX completion batch (crypt32)
// ============================================================================

int TRT_GUEST_ABI crypt_CryptBinaryToStringW(const u8* bin, u32 cb_bin,
                                             u32 flags, u16* str, u32* pcch) {
  if (!pcch || (!bin && cb_bin > 0)) {
    trt_SetLastError(87);
    return 0;
  }
  u32 need = 0;
  if (!crypt_CryptBinaryToStringA(bin, cb_bin, flags, nullptr, &need)) return 0;
  if (!str) {
    *pcch = need;
    return 1;
  }
  if (*pcch < need) {
    *pcch = need;
    trt_SetLastError(234);
    return 0;
  }
  std::vector<char> tmp(need);
  u32 got = need;
  if (!crypt_CryptBinaryToStringA(bin, cb_bin, flags, tmp.data(), &got))
    return 0;
  for (u32 i = 0; i <= got; ++i) str[i] = (u16)(u8)tmp[i];
  *pcch = got;
  return 1;
}

int TRT_GUEST_ABI crypt_CryptEncodeObjectEx(u32 encoding,
                                            const char* struct_type,
                                            const void* pv, u32 flags,
                                            const void* encode_para,
                                            void* out, u32* out_len) {
  (void)encode_para;
  if (!out_len) { trt_SetLastError(87); return 0; }
  const bool alloc_flag = (flags & 0x00008000u) != 0;
  if (!alloc_flag) {
    return crypt_CryptEncodeObject(encoding, struct_type, pv, (u8*)out, out_len);
  }
  if (!out) { trt_SetLastError(87); return 0; }
  u32 need = 0;
  if (!crypt_CryptEncodeObject(encoding, struct_type, pv, nullptr, &need))
    return 0;
  u8* buf = (u8*)trt_LocalAlloc(0, need ? need : 1u);
  if (!buf) { trt_SetLastError(8); return 0; }
  u32 got = need;
  if (!crypt_CryptEncodeObject(encoding, struct_type, pv, buf, &got)) {
    trt_LocalFree(buf);
    return 0;
  }
  *(void**)out = buf;
  *out_len = got;
  return 1;
}

static void crypt_mem_aes_cbc(u8* data, u32 cb, bool encrypt) {
  static const u8 k_mem_key[16] = {
      0x54, 0x49, 0x52, 0x41, 0x4D, 0x49, 0x53, 0x55,
      0x4D, 0x53, 0x49, 0x58, 0x43, 0x52, 0x59, 0x50};
  static const u8 k_mem_iv[16] = {
      0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93,
      0x23, 0x84, 0x62, 0x64, 0x33, 0x83, 0x27, 0x95};
  const aes_key ek = aes_expand(k_mem_key, 16);
  u8 chain[16];
  memcpy(chain, k_mem_iv, 16);
  for (u32 off = 0; off + 16 <= cb; off += 16) {
    u8 blk[16], out[16];
    memcpy(blk, data + off, 16);
    if (encrypt) {
      for (int i = 0; i < 16; ++i) blk[i] ^= chain[i];
      aes_encrypt_block(ek, blk, out);
      memcpy(chain, out, 16);
    } else {
      aes_decrypt_block(ek, blk, out);
      for (int i = 0; i < 16; ++i) out[i] ^= chain[i];
      memcpy(chain, blk, 16);
    }
    memcpy(data + off, out, 16);
  }
}

int TRT_GUEST_ABI crypt_CryptProtectMemory(void* data, u32 cb_data, u32 flags) {
  (void)flags;
  if (!data || cb_data == 0 || (cb_data & 15u) != 0) {
    trt_SetLastError(87);
    return 0;
  }
  crypt_mem_aes_cbc((u8*)data, cb_data, true);
  return 1;
}

int TRT_GUEST_ABI crypt_CryptUnprotectMemory(void* data, u32 cb_data, u32 flags) {
  (void)flags;
  if (!data || cb_data == 0 || (cb_data & 15u) != 0) {
    trt_SetLastError(87);
    return 0;
  }
  crypt_mem_aes_cbc((u8*)data, cb_data, false);
  return 1;
}

int TRT_GUEST_ABI crypt_CertDeleteCertificateFromStore(const void* cert_ctx) {
  if (!cert_ctx) { trt_SetLastError(87); return 0; }
  cert_context* ctx = cert_context_from_guest((void*)cert_ctx);
  if (ctx->store) {
    auto& v = ctx->store->certs;
    auto it = std::find(v.begin(), v.end(), ctx);
    if (it != v.end()) {
      v.erase(it);
      ctx->store = nullptr;
      ctx->guest.hCertStore = nullptr;
      cert_context_release(ctx);
    }
  }
  cert_context_release(ctx);
  return 1;
}

void* TRT_GUEST_ABI crypt_CertDuplicateStore(void* store) {
  if (!store) return nullptr;
  cert_store* st = (cert_store*)store;
  ++st->refcount;
  return store;
}

int TRT_GUEST_ABI crypt_CertControlStore(void* store, u32 flags, u32 ctrl_type,
                                         const void* ctrl_para) {
  (void)flags; (void)ctrl_type; (void)ctrl_para;
  if (!store) { trt_SetLastError(6); return 0; }
  return 1;
}

int TRT_GUEST_ABI crypt_CertCompareCertificateName(u32 encoding,
                                                   const void* name1,
                                                   const void* name2) {
  (void)encoding;
  if (!name1 || !name2) return 0;
  const auto* a = (const win_crypt_blob*)name1;
  const auto* b = (const win_crypt_blob*)name2;
  if (a->cbData != b->cbData) return 0;
  if (a->cbData == 0) return 1;
  if (!a->pbData || !b->pbData) return 0;
  return memcmp(a->pbData, b->pbData, a->cbData) == 0 ? 1 : 0;
}

int TRT_GUEST_ABI crypt_CertCompareCertificate(u32 encoding, const void* info1,
                                               const void* info2) {
  if (!info1 || !info2) return 0;
  const auto* a = (const win_cert_info*)info1;
  const auto* b = (const win_cert_info*)info2;
  if (!crypt_CertCompareCertificateName(encoding, &a->Issuer, &b->Issuer))
    return 0;
  if (a->SerialNumber.cbData != b->SerialNumber.cbData) return 0;
  if (a->SerialNumber.cbData == 0) return 1;
  if (!a->SerialNumber.pbData || !b->SerialNumber.pbData) return 0;
  return memcmp(a->SerialNumber.pbData, b->SerialNumber.pbData,
                a->SerialNumber.cbData) == 0 ? 1 : 0;
}

int TRT_GUEST_ABI crypt_CertVerifyTimeValidity(const void* time_to_verify,
                                               const void* cert_info_ptr) {
  if (!cert_info_ptr) return 0;
  const auto* ci = (const win_cert_info*)cert_info_ptr;
  u64 now_ft = 0;
  if (time_to_verify) {
    memcpy(&now_ft, time_to_verify, 8);
  } else {
    const u64 unix_s = (u64)time(nullptr);
    now_ft = (unix_s + 11644473600ull) * 10000000ull;
  }
  if (ci->NotBefore && now_ft < ci->NotBefore) return -1;
  if (ci->NotAfter && now_ft > ci->NotAfter) return 1;
  return 0;
}

void* TRT_GUEST_ABI crypt_CryptMemAlloc(u32 cb) {
  return malloc(cb ? cb : 1u);
}

void* TRT_GUEST_ABI crypt_CryptMemRealloc(void* pv, u32 cb) {
  return realloc(pv, cb ? cb : 1u);
}

void TRT_GUEST_ABI crypt_CryptMemFree(void* pv) {
  free(pv);
}

int TRT_GUEST_ABI crypt_CryptHashCertificate(void* hprov, u32 alg_id, u32 flags,
                                             const u8* encoded, u32 cb_encoded,
                                             u8* hash_out, u32* pcb_hash) {
  (void)hprov; (void)flags;
  if (!pcb_hash || (!encoded && cb_encoded > 0)) {
    trt_SetLastError(87);
    return 0;
  }
  u32 alg = TRT_HASH_SHA1;
  if (alg_id == 0x8003u) alg = TRT_HASH_MD5;
  else if (alg_id == 0x8004u || alg_id == 0) alg = TRT_HASH_SHA1;
  else if (alg_id == 0x800Cu) alg = TRT_HASH_SHA256;
  else if (alg_id == 0x800Du) alg = TRT_HASH_SHA384;  // CALG_SHA_384
  else if (alg_id == 0x800Eu) alg = TRT_HASH_SHA512;  // CALG_SHA_512
  else { trt_SetLastError(0x80090008u); return 0; }
  const u32 dlen = trt_hash_digest_len(alg);
  if (!hash_out) {
    *pcb_hash = dlen;
    return 1;
  }
  if (*pcb_hash < dlen) {
    *pcb_hash = dlen;
    trt_SetLastError(234);
    return 0;
  }
  trt_hash_ctx ctx{};
  trt_hash_init(&ctx, alg);
  if (cb_encoded > 0) trt_hash_update(&ctx, encoded, cb_encoded);
  trt_hash_final(&ctx, hash_out);
  *pcb_hash = dlen;
  return 1;
}


// Run 385 (TLOU pattern named CryptVerifyMessageSignature/CryptMsgGetParam
// os-fallback in 80 records): there is no PKCS#7 message-signing verifier
// in this bridge and no HCRYPTMSG handles exist, so these answer the real
// failure codes instead of resolving to the OS or faking a verified
// signature. A guest probing for a signer gets CRYPT_E_NO_SIGNER, the
// answer for an unsigned/unverifiable message.
int TRT_GUEST_ABI crypt_CryptVerifyMessageSignature(
    const void* para, u32 signer_index, const u8* blob, u32 cb_blob,
    u8* decoded, u32* pcb_decoded, void** signer_cert) {
  (void)para; (void)signer_index; (void)blob; (void)cb_blob; (void)decoded;
  if (pcb_decoded) *pcb_decoded = 0;
  if (signer_cert) *signer_cert = nullptr;
  log_line("crypt32: CryptVerifyMessageSignature -> CRYPT_E_NO_SIGNER "
           "(no message-signing verifier in bridge)");
  trt_SetLastError(0x8009200Eu);  // CRYPT_E_NO_SIGNER
  return 0;
}
int TRT_GUEST_ABI crypt_CryptMsgGetParam(void* msg, u32 type, u32 index,
                                         void* data, u32* pcb_data) {
  (void)msg; (void)type; (void)index; (void)data;
  if (pcb_data) *pcb_data = 0;
  log_line("crypt32: CryptMsgGetParam -> CRYPT_E_INVALID_MSG_TYPE "
           "(no HCRYPTMSG handles exist here)");
  trt_SetLastError(0x8009200Bu);  // CRYPT_E_INVALID_MSG_TYPE
  return 0;
}
// run390 (GTA Vice City Nextgen): no HCRYPTMSG handles exist in this
// bridge (CryptMsgGetParam already answers CRYPT_E_INVALID_MSG_TYPE),
// so closing one is an honest invalid-handle failure, never fake success.
int TRT_GUEST_ABI crypt_CryptMsgClose(void* msg) {
  (void)msg;
  log_line("crypt32: CryptMsgClose -> ERROR_INVALID_HANDLE "
           "(no HCRYPTMSG handles exist here)");
  trt_SetLastError(6u);  // ERROR_INVALID_HANDLE
  return 0;
}
void* TRT_GUEST_ABI crypt_CryptGetMessageCertificates(
    u32 encoding, void* provider, u32 flags, const u8* blob, u32 cb_blob) {
  (void)encoding; (void)provider; (void)flags; (void)blob; (void)cb_blob;
  log_line("crypt32: CryptGetMessageCertificates -> NULL "
           "(no message certificates in bridge)");
  trt_SetLastError(0x8009200Eu);  // CRYPT_E_NO_SIGNER
  return nullptr;
}

int trt_bridge_register_crypt32(void) {
  static const trt_named_fn k_fns[] = {
      {"CertOpenSystemStoreW", (void*)&crypt_CertOpenSystemStoreW},
      {"CertOpenSystemStoreA", (void*)&crypt_CertOpenSystemStoreA},
      {"CertOpenStore", (void*)&crypt_CertOpenStore},
      {"CryptEncodeObject", (void*)&crypt_CryptEncodeObject},
      {"CertCloseStore", (void*)&crypt_CertCloseStore},
      {"CertAddEncodedCertificateToStore",
       (void*)&crypt_CertAddEncodedCertificateToStore},
      {"CertGetCertificateChain", (void*)&crypt_CertGetCertificateChain},
      {"CertVerifyCertificateChainPolicy",
       (void*)&crypt_CertVerifyCertificateChainPolicy},
      {"CertFreeCertificateContext", (void*)&crypt_CertFreeCertificateContext},
      {"CertDuplicateCertificateContext", (void*)&crypt_CertDuplicateCertificateContext},
      {"CertFindCertificateInStore",
       (void*)&crypt_CertFindCertificateInStore},
      {"CertFreeCertificateChain", (void*)&crypt_CertFreeCertificateChain},
      {"CertEnumCertificatesInStore",
       (void*)&crypt_CertEnumCertificatesInStore},
      {"CertGetCertificateContextProperty",
       (void*)&crypt_CertGetCertificateContextProperty},
      {"CertSetCertificateContextProperty",
       (void*)&crypt_CertSetCertificateContextProperty},
      {"CertCreateCertificateContext",
       (void*)&crypt_CertCreateCertificateContext},
      {"CertAddCertificateContextToStore",
       (void*)&crypt_CertAddCertificateContextToStore},
      {"CertFindExtension", (void*)&crypt_CertFindExtension},
      {"CertGetNameStringA", (void*)&crypt_CertGetNameStringA},
      {"CertGetNameStringW", (void*)&crypt_CertGetNameStringW},
      {"CertGetValidUsages", (void*)&crypt_CertGetValidUsages},
      {"CertGetEnhancedKeyUsage", (void*)&crypt_CertGetEnhancedKeyUsage},
      {"CertGetIntendedKeyUsage", (void*)&crypt_CertGetIntendedKeyUsage},
      {"CertVerifySubjectCertificateContext",
       (void*)&crypt_CertVerifySubjectCertificateContext},
      {"CryptBinaryToStringA", (void*)&crypt_CryptBinaryToStringA},
      {"CertCreateCertificateChainEngine",
       (void*)&crypt_CertCreateCertificateChainEngine},
      {"CertFreeCertificateChainEngine",
       (void*)&crypt_CertFreeCertificateChainEngine},
      {"CryptProtectData", (void*)&crypt_CryptProtectData},
      {"CryptUnprotectData", (void*)&crypt_CryptUnprotectData},
      {"CryptStringToBinaryA", (void*)&crypt_CryptStringToBinaryA},
      {"CryptStringToBinaryW", (void*)&crypt_CryptStringToBinaryW},
      {"CryptQueryObject", (void*)&crypt_CryptQueryObject},
      {"CryptDecodeObjectEx", (void*)&crypt_CryptDecodeObjectEx},
      {"CryptDecodeObject", (void*)&crypt_CryptDecodeObject},
      {"PFXImportCertStore", (void*)&crypt_PFXImportCertStore},
      {"PFXIsPFXBlob", (void*)&crypt_PFXIsPFXBlob},
      {"PFXVerifyPassword", (void*)&crypt_PFXVerifyPassword},
      // Wine POSIX-to-MSIX completion batch (Lane 7)
      {"CryptBinaryToStringW", (void*)&crypt_CryptBinaryToStringW},
      {"CryptEncodeObjectEx", (void*)&crypt_CryptEncodeObjectEx},
      {"CryptProtectMemory", (void*)&crypt_CryptProtectMemory},
      {"CryptUnprotectMemory", (void*)&crypt_CryptUnprotectMemory},
      {"CertDeleteCertificateFromStore",
       (void*)&crypt_CertDeleteCertificateFromStore},
      {"CertDuplicateStore", (void*)&crypt_CertDuplicateStore},
      {"CertControlStore", (void*)&crypt_CertControlStore},
      {"CertCompareCertificate", (void*)&crypt_CertCompareCertificate},
      {"CertCompareCertificateName", (void*)&crypt_CertCompareCertificateName},
      {"CertVerifyTimeValidity", (void*)&crypt_CertVerifyTimeValidity},
      {"CryptMemAlloc", (void*)&crypt_CryptMemAlloc},
      {"CryptMemRealloc", (void*)&crypt_CryptMemRealloc},
      {"CryptMemFree", (void*)&crypt_CryptMemFree},
      {"CryptHashCertificate", (void*)&crypt_CryptHashCertificate},
      {"CryptVerifyMessageSignature",
       (void*)&crypt_CryptVerifyMessageSignature},
      {"CryptMsgGetParam", (void*)&crypt_CryptMsgGetParam},
      {"CryptMsgClose", (void*)&crypt_CryptMsgClose},
      {"CryptGetMessageCertificates",
       (void*)&crypt_CryptGetMessageCertificates},
  };
  trt_module_register("crypt32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
