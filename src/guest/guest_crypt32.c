// tiramisu/src/guest/guest_crypt32.c
// Proves the real crypt32 bridge: in-memory cert stores, a real X.509
// certificate (self-signed RSA-2048 test cert, DER embedded below), name
// strings, SHA-1 hash find, extension lookup, and self-signature verify.
// Returns a bitmask:
//   0x001 CertOpenSystemStoreW -> store (empty, named MY)
//   0x002 CertOpenSystemStoreA -> store
//   0x004 CertOpenStore(Memory) -> store
//   0x008 CertCloseStore -> TRUE
//   0x010 CertGetCertificateChain(NULL leaf) -> FALSE
//   0x020 CertVerifyCertificateChainPolicy(NULL) -> FALSE
//   0x040 CertFreeCertificateContext/Chain -> no crash (defensive frees)
//   0x080 CertCreateCertificateContext + name string + self-verify
//   0x100 CertAddEncodedCertificateToStore + enum
//   0x200 CertFindCertificateInStore by SHA1 hash
//   0x400 CertFindExtension SKID found
//   0x800 CertGetCertificateContextProperty SHA1 hash matches
//  0x1000 real chain: 1 element, signature ok, untrusted root, policy verdict
//  0x2000 DPAPI round-trip + wrong-entropy and tamper rejection
//  0x4000 CryptStringToBinaryA (base64/hex) + CryptQueryObject (DER cert)
//  0x8000 BCrypt AES-128 ECB FIPS-197 vector + CBC pad round-trip + PBKDF2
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

// Self-signed RSA-2048 test cert (CN=Test Cert, O=Tiramisu Test, C=US).
// SHA-1 fingerprint: 19:D3:DE:59:88:30:5C:FB:91:F0:0A:F4:C5:5C:B0:80:
// 53:88:96:4E. The private key is not in the repo and is not needed.
static const unsigned char testcert_der[] = {
  0x30, 0x82, 0x03, 0x53, 0x30, 0x82, 0x02, 0x3b, 0xa0, 0x03, 0x02, 0x01,
  0x02, 0x02, 0x14, 0x3e, 0xa4, 0xff, 0x54, 0xa6, 0xa8, 0x9b, 0xda, 0xdf,
  0x5b, 0xa9, 0xb3, 0xd6, 0x9f, 0xd2, 0xb0, 0x9a, 0x94, 0x46, 0x8f, 0x30,
  0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b,
  0x05, 0x00, 0x30, 0x39, 0x31, 0x0b, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04,
  0x06, 0x13, 0x02, 0x55, 0x53, 0x31, 0x16, 0x30, 0x14, 0x06, 0x03, 0x55,
  0x04, 0x0a, 0x0c, 0x0d, 0x54, 0x69, 0x72, 0x61, 0x6d, 0x69, 0x73, 0x75,
  0x20, 0x54, 0x65, 0x73, 0x74, 0x31, 0x12, 0x30, 0x10, 0x06, 0x03, 0x55,
  0x04, 0x03, 0x0c, 0x09, 0x54, 0x65, 0x73, 0x74, 0x20, 0x43, 0x65, 0x72,
  0x74, 0x30, 0x1e, 0x17, 0x0d, 0x32, 0x36, 0x31, 0x32, 0x31, 0x31, 0x30,
  0x31, 0x31, 0x32, 0x35, 0x33, 0x5a, 0x17, 0x0d, 0x32, 0x37, 0x31, 0x32,
  0x31, 0x31, 0x30, 0x31, 0x31, 0x32, 0x35, 0x33, 0x5a, 0x30, 0x39, 0x31,
  0x0b, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13, 0x02, 0x55, 0x53,
  0x31, 0x16, 0x30, 0x14, 0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c, 0x0d, 0x54,
  0x69, 0x72, 0x61, 0x6d, 0x69, 0x73, 0x75, 0x20, 0x54, 0x65, 0x73, 0x74,
  0x31, 0x12, 0x30, 0x10, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x09, 0x54,
  0x65, 0x73, 0x74, 0x20, 0x43, 0x65, 0x72, 0x74, 0x30, 0x82, 0x01, 0x22,
  0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01,
  0x01, 0x05, 0x00, 0x03, 0x82, 0x01, 0x0f, 0x00, 0x30, 0x82, 0x01, 0x0a,
  0x02, 0x82, 0x01, 0x01, 0x00, 0xba, 0xce, 0x35, 0xc2, 0xf0, 0x55, 0xbe,
  0xf8, 0x4d, 0x6e, 0x26, 0x43, 0x11, 0xcb, 0x58, 0x29, 0xeb, 0xde, 0xb3,
  0x7f, 0x7a, 0xa3, 0xa0, 0x4a, 0xba, 0xcd, 0x93, 0xe8, 0xde, 0x99, 0xc4,
  0x95, 0xee, 0xd9, 0x43, 0x83, 0xa6, 0x82, 0x9e, 0xfd, 0xf7, 0xbf, 0x1e,
  0xeb, 0x54, 0x9c, 0xf1, 0x94, 0xfe, 0xf8, 0x0a, 0xde, 0x12, 0x66, 0x15,
  0xcb, 0xf4, 0x75, 0x91, 0x65, 0x03, 0x80, 0x93, 0x00, 0x66, 0x10, 0xc5,
  0x32, 0x87, 0xf9, 0x74, 0x8d, 0xf4, 0x9e, 0x3d, 0x75, 0x5e, 0x5b, 0xfa,
  0xdc, 0x3e, 0x61, 0x53, 0xca, 0x3a, 0x94, 0x5e, 0xf4, 0xfc, 0x7a, 0x8f,
  0x9c, 0x90, 0x12, 0xd7, 0xae, 0xa2, 0x2a, 0x5b, 0xf7, 0x04, 0x17, 0x24,
  0x4c, 0x6b, 0x4c, 0x07, 0x04, 0xb7, 0x8b, 0x2e, 0x37, 0xbc, 0x8d, 0x96,
  0xf9, 0x6d, 0x4e, 0x66, 0x8f, 0x1c, 0x69, 0x83, 0xb3, 0xc3, 0xee, 0xe1,
  0xb9, 0xd2, 0x99, 0x73, 0x11, 0xd9, 0x26, 0x91, 0xae, 0x71, 0x6b, 0x88,
  0xb0, 0x72, 0x08, 0x78, 0x08, 0xf7, 0x6f, 0xcd, 0x42, 0x94, 0xe2, 0xff,
  0x35, 0x73, 0x84, 0x7e, 0xfc, 0x70, 0x02, 0x10, 0xa9, 0x7c, 0xe2, 0x46,
  0xcc, 0xb6, 0x85, 0x62, 0xf1, 0x94, 0xa7, 0x59, 0x4c, 0x67, 0x45, 0x04,
  0xfa, 0x7a, 0x20, 0x9b, 0xd8, 0x93, 0xae, 0x0e, 0xa8, 0xac, 0x23, 0x27,
  0x4d, 0xf0, 0xc7, 0x79, 0xdd, 0x03, 0xfe, 0x46, 0xc6, 0xdf, 0x4d, 0x5c,
  0xc2, 0x18, 0xb5, 0x82, 0x09, 0x52, 0xca, 0x58, 0xf6, 0x46, 0xbd, 0xa6,
  0xf5, 0x37, 0x59, 0x53, 0x50, 0x88, 0x0a, 0xfc, 0x8a, 0x11, 0x26, 0xc0,
  0x8d, 0xa2, 0x3f, 0x48, 0xa4, 0x69, 0x73, 0x66, 0xf8, 0x75, 0x16, 0x3f,
  0xad, 0x11, 0x65, 0x40, 0xa8, 0x2d, 0xc1, 0xbd, 0xf5, 0xff, 0xc8, 0x3a,
  0x95, 0x7c, 0x26, 0x37, 0x67, 0x12, 0xe0, 0xee, 0xb5, 0x02, 0x03, 0x01,
  0x00, 0x01, 0xa3, 0x53, 0x30, 0x51, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d,
  0x0e, 0x04, 0x16, 0x04, 0x14, 0x7e, 0x23, 0xc9, 0xcb, 0xec, 0xc8, 0x9b,
  0x85, 0x27, 0xc6, 0xd6, 0x8f, 0x22, 0x35, 0x06, 0xea, 0x96, 0x4b, 0xdc,
  0x4a, 0x30, 0x1f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04, 0x18, 0x30, 0x16,
  0x80, 0x14, 0x7e, 0x23, 0xc9, 0xcb, 0xec, 0xc8, 0x9b, 0x85, 0x27, 0xc6,
  0xd6, 0x8f, 0x22, 0x35, 0x06, 0xea, 0x96, 0x4b, 0xdc, 0x4a, 0x30, 0x0f,
  0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04, 0x05, 0x30, 0x03,
  0x01, 0x01, 0xff, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7,
  0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00, 0x03, 0x82, 0x01, 0x01, 0x00, 0x00,
  0x93, 0x0a, 0xc3, 0xed, 0x61, 0xd9, 0x55, 0x58, 0x3a, 0x17, 0x74, 0xb9,
  0xe9, 0xcd, 0xe4, 0x44, 0x01, 0x2d, 0x28, 0x49, 0xc8, 0x3c, 0x21, 0x7a,
  0x48, 0x1e, 0xec, 0xe7, 0x7c, 0x66, 0x8c, 0xfb, 0xe6, 0x06, 0x83, 0x93,
  0xe1, 0x14, 0x6a, 0x4f, 0x45, 0x7a, 0xe1, 0x4e, 0x5f, 0x42, 0xfe, 0xa8,
  0x75, 0xc6, 0xc5, 0xc0, 0x27, 0xb7, 0xe0, 0x95, 0xd2, 0x83, 0x15, 0xe7,
  0x2a, 0x2f, 0x34, 0x51, 0xe4, 0x39, 0x55, 0x13, 0x19, 0x0f, 0x71, 0xe0,
  0xa2, 0x07, 0x14, 0xc2, 0xd6, 0x80, 0x90, 0x44, 0x25, 0x05, 0x01, 0xee,
  0xa9, 0x59, 0xa2, 0x1a, 0x0d, 0x39, 0xa3, 0x1c, 0x47, 0x57, 0xe9, 0xdb,
  0x05, 0xe9, 0x01, 0x94, 0x8f, 0x40, 0xde, 0xbd, 0x36, 0xea, 0x87, 0x40,
  0x3a, 0x6c, 0xc8, 0x93, 0xfd, 0x4d, 0xbe, 0x19, 0xee, 0x9a, 0xec, 0xe7,
  0x7c, 0xae, 0xcb, 0xc2, 0x1d, 0x07, 0x59, 0xd0, 0x5e, 0xd2, 0xe6, 0xa1,
  0x0b, 0xd5, 0x35, 0xda, 0x0b, 0x17, 0x4f, 0x82, 0x96, 0x12, 0xc0, 0x8c,
  0x96, 0xdb, 0xf1, 0xc2, 0xfb, 0xbb, 0x08, 0x14, 0xed, 0x11, 0x24, 0x47,
  0xf3, 0xd8, 0x05, 0x20, 0x55, 0x63, 0x37, 0xe1, 0xd7, 0xc0, 0xeb, 0xe8,
  0xe2, 0xbe, 0xd4, 0x05, 0x62, 0xdb, 0x3e, 0x5e, 0x66, 0x77, 0x31, 0x3b,
  0x46, 0xed, 0x25, 0x38, 0x83, 0x69, 0xc3, 0x33, 0xa2, 0xe0, 0x67, 0xd6,
  0xa1, 0x9d, 0x6e, 0x53, 0x70, 0xdd, 0x4e, 0x46, 0x77, 0xd3, 0xc3, 0x86,
  0xa1, 0xcd, 0x6a, 0xdb, 0x23, 0xfa, 0x35, 0x9e, 0x9d, 0xae, 0x60, 0x09,
  0x99, 0x15, 0x1f, 0xa2, 0xae, 0x52, 0x6b, 0x4b, 0xea, 0x0d, 0x43, 0x5b,
  0x29, 0xbb, 0x87, 0xc9, 0xc6, 0x60, 0x48, 0x8b, 0xcf, 0x67, 0x94, 0x49,
  0xe7, 0xf6, 0x9d, 0xec, 0xd9, 0x17, 0xe7, 0xb3, 0x0c, 0x77, 0x81, 0x07,
  0xf8, 0x5e, 0x20
};

typedef struct { u32 cbData; const unsigned char* pbData; } CRYPT_BLOB;
typedef struct { u32 cbData; const unsigned char* pbData; u32 cUnusedBits; } CRYPT_BIT_BLOB;
typedef struct { const char* pszObjId; CRYPT_BLOB Parameters; } CRYPT_ALG_ID;
typedef struct { CRYPT_ALG_ID Algorithm; CRYPT_BIT_BLOB PublicKey; } CERT_PUBKEY_INFO;
typedef struct { const char* pszObjId; i32 fCritical; CRYPT_BLOB Value; } CERT_EXTENSION;
typedef struct {
  u32 dwVersion;
  CRYPT_BLOB SerialNumber;
  CRYPT_ALG_ID SignatureAlgorithm;
  CRYPT_BLOB Issuer;
  u64 NotBefore;
  u64 NotAfter;
  CRYPT_BLOB Subject;
  CERT_PUBKEY_INFO SubjectPublicKeyInfo;
  CRYPT_BIT_BLOB IssuerUniqueId;
  CRYPT_BIT_BLOB SubjectUniqueId;
  u32 cExtension;
  CERT_EXTENSION* rgExtension;
} CERT_INFO;
typedef struct {
  u32 dwCertEncodingType;
  const unsigned char* pbCertEncoded;
  u32 cbCertEncoded;
  CERT_INFO* pCertInfo;
  void* hCertStore;
} CERT_CONTEXT;

__attribute__((dllimport)) void* GSTD CertOpenSystemStoreW(void* hprov,
                                                           const u16* name);
__attribute__((dllimport)) void* GSTD CertOpenSystemStoreA(void* hprov,
                                                           const char* name);
__attribute__((dllimport)) void* GSTD CertOpenStore(const void* provider,
                                                    u32 encoding, void* hprov,
                                                    u32 flags, const void* para);
__attribute__((dllimport)) i32 GSTD CertCloseStore(void* store, u32 flags);
__attribute__((dllimport)) i32 GSTD CertGetCertificateChain(void* engine,
                                                            void* leaf,
                                                            void* time,
                                                            void* store,
                                                            void* para,
                                                            u32 flags,
                                                            void* rsv,
                                                            void** chain);
__attribute__((dllimport)) i32 GSTD CertCreateCertificateChainEngine(
    const void* config, void** engine);
__attribute__((dllimport)) void GSTD CertFreeCertificateChainEngine(void* e);
__attribute__((dllimport)) i32 GSTD CryptProtectData(const void* in,
                                                     const u16* descr,
                                                     const void* entropy,
                                                     void* rsv, void* prompt,
                                                     u32 flags, void* out);
__attribute__((dllimport)) i32 GSTD CryptUnprotectData(const void* in,
                                                       u16** descr,
                                                       const void* entropy,
                                                       void* rsv, void* prompt,
                                                       u32 flags, void* out);
__attribute__((dllimport)) i32 GSTD CryptStringToBinaryA(const char* str,
                                                         u32 cch, u32 flags,
                                                         unsigned char* out,
                                                         u32* cb, u32* skip,
                                                         u32* actual);
__attribute__((dllimport)) i32 GSTD CryptQueryObject(
    u32 type, const void* object, u32 content, u32 format, u32 flags,
    u32* enc, u32* content_out, u32* format_out, void** store, void** msg,
    const void** context);
__attribute__((dllimport)) i32 GSTD CertVerifyCertificateChainPolicy(
    void* policy, void* chain, void* para, void* status);
__attribute__((dllimport)) void GSTD CertFreeCertificateContext(void* ctx);
__attribute__((dllimport)) void GSTD CertFreeCertificateChain(void* chain);
__attribute__((dllimport)) void* GSTD CertCreateCertificateContext(
    u32 encoding, const unsigned char* cert, u32 clen);
__attribute__((dllimport)) i32 GSTD CertAddEncodedCertificateToStore(
    void* store, u32 encoding, const unsigned char* cert, u32 clen, u32 add,
    void** ctx);
__attribute__((dllimport)) void* GSTD CertEnumCertificatesInStore(void* store,
                                                                   void* prev);
__attribute__((dllimport)) void* GSTD CertFindCertificateInStore(
    void* store, u32 encoding, u32 find_flags, u32 find_type,
    const void* find_para, void* prev);
__attribute__((dllimport)) void* GSTD CertFindExtension(const char* oid,
                                                        u32 count,
                                                        const void* exts);
__attribute__((dllimport)) u32 GSTD CertGetNameStringA(const void* ctx,
                                                       u32 type, u32 flags,
                                                       void* type_para,
                                                       char* name, u32 size);
__attribute__((dllimport)) u32 GSTD CertGetNameStringW(const void* ctx,
                                                       u32 type, u32 flags,
                                                       void* type_para,
                                                       u16* name, u32 size);
__attribute__((dllimport)) i32 GSTD CertGetCertificateContextProperty(
    void* ctx, u32 prop_id, void* data, u32* data_size);
__attribute__((dllimport)) i32 GSTD CertVerifySubjectCertificateContext(
    const void* subject, const void* issuer, u32* flags);

__attribute__((dllimport)) u32 GSTD BCryptOpenAlgorithmProvider(
    void** alg, const u16* id, const u16* impl, u32 flags);
__attribute__((dllimport)) u32 GSTD BCryptCloseAlgorithmProvider(void* alg,
                                                                  u32 flags);
__attribute__((dllimport)) u32 GSTD BCryptSetProperty(void* obj,
                                                      const u16* prop,
                                                      const unsigned char* in,
                                                      u32 cb, u32 flags);
__attribute__((dllimport)) u32 GSTD BCryptGenerateSymmetricKey(
    void* alg, void** key, unsigned char* obj, u32 cb_obj,
    const unsigned char* secret, u32 cb_secret, u32 flags);
__attribute__((dllimport)) u32 GSTD BCryptEncrypt(
    void* key, const unsigned char* in, u32 cb_in, void* padding,
    unsigned char* iv, u32 cb_iv, unsigned char* out, u32 cb_out, u32* res,
    u32 flags);
__attribute__((dllimport)) u32 GSTD BCryptDecrypt(
    void* key, const unsigned char* in, u32 cb_in, void* padding,
    unsigned char* iv, u32 cb_iv, unsigned char* out, u32 cb_out, u32* res,
    u32 flags);
__attribute__((dllimport)) u32 GSTD BCryptDestroyKey(void* key);
__attribute__((dllimport)) u32 GSTD BCryptDeriveKeyPBKDF2(
    void* alg, const unsigned char* password, u32 cb_password,
    const unsigned char* salt, u32 cb_salt, u64 iterations,
    unsigned char* out, u32 cb_out, u32 flags);
__attribute__((dllimport)) u32 GSTD BCryptGenRandom(void* alg,
                                                    unsigned char* buf,
                                                    u32 len, u32 flags);

static int mem_eq(const void* a, const void* b, u32 n) {
  const unsigned char* x = (const unsigned char*)a;
  const unsigned char* y = (const unsigned char*)b;
  for (u32 i = 0; i < n; ++i)
    if (x[i] != y[i]) return 0;
  return 1;
}

static int str_contains(const char* hay, const char* needle) {
  if (!*needle) return 1;
  for (const char* h = hay; *h; ++h) {
    const char* a = h;
    const char* b = needle;
    while (*a && *b && *a == *b) { ++a; ++b; }
    if (!*b) return 1;
  }
  return 0;
}

u32 GSTD guest_crypt32_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // ---- 1/2/3. open verbs: real (empty) stores ----
  void* storeW = CertOpenSystemStoreW(0, (const u16*)L"MY");
  if (storeW) bits |= 0x001u;
  void* storeA = CertOpenSystemStoreA(0, "MY");
  if (storeA) bits |= 0x002u;
  void* storeM = CertOpenStore((const void*)(u64)1, 0, 0, 0, 0);
  if (storeM) bits |= 0x004u;

  // ---- 4. close: succeeds ----
  if (CertCloseStore(storeA, 0)) bits |= 0x008u;

  // ---- 5/6. chain verbs reject NULL honestly ----
  void* no_chain = (void*)(u64)1;
  if (CertGetCertificateChain(0, 0, 0, 0, 0, 0, 0, &no_chain) == 0)
    bits |= 0x010u;
  if (CertVerifyCertificateChainPolicy(0, 0, 0, 0) == 0) bits |= 0x020u;

  // ---- 7. defensive frees: no crash, no lie ----
  CertFreeCertificateContext(0);
  CertFreeCertificateChain(0);
  bits |= 0x040u;

  // ---- 8. create a context from the embedded DER + name + self-verify ----
  void* ctx = CertCreateCertificateContext(1, testcert_der,
                                           (u32)sizeof(testcert_der));
  if (ctx) {
    char name[128];
    u32 nlen = CertGetNameStringA(ctx, 4, 0, 0, name, 128);
    u16 wname[128];
    u32 wlen = CertGetNameStringW(ctx, 4, 0, 0, wname, 128);
    u32 flags = 0xFFFFFFFFu;
    i32 verified = CertVerifySubjectCertificateContext(ctx, ctx, &flags);
    if (nlen > 0 && str_contains(name, "Test Cert") && wlen > 0 &&
        wname[0] == (u16)'T' && verified && flags == 0)
      bits |= 0x080u;
  }

  // ---- 9. add to the Memory store + enumerate ----
  void* added = 0;
  void* en = 0;
  if (storeM && CertAddEncodedCertificateToStore(
                    storeM, 1, testcert_der, (u32)sizeof(testcert_der), 4,
                    &added)) {
    en = CertEnumCertificatesInStore(storeM, 0);
    if (en) bits |= 0x100u;
  }

  // ---- 10. find by SHA-1 hash ----
  static const unsigned char sha1[20] = {
      0x19, 0xd3, 0xde, 0x59, 0x88, 0x30, 0x5c, 0xfb,
      0x91, 0xf0, 0x0a, 0xf4, 0xc5, 0x5c, 0xb0, 0x80,
      0x53, 0x88, 0x96, 0x4e};
  CRYPT_BLOB hashblob;
  hashblob.cbData = 20;
  hashblob.pbData = sha1;
  void* found = 0;
  if (storeM)
    found = CertFindCertificateInStore(storeM, 1, 0, 0x10000, &hashblob, 0);
  if (found) bits |= 0x200u;

  // ---- 11. find the SKID extension (2.5.29.14) in the cert info ----
  if (ctx) {
    CERT_CONTEXT* cc = (CERT_CONTEXT*)ctx;
    if (cc->pCertInfo &&
        CertFindExtension("2.5.29.14", cc->pCertInfo->cExtension,
                          cc->pCertInfo->rgExtension))
      bits |= 0x400u;
  }

  // ---- 12. SHA-1 hash property matches the known fingerprint ----
  if (ctx) {
    unsigned char prop[20];
    u32 psz = 20;
    if (CertGetCertificateContextProperty(ctx, 3, prop, &psz) && psz == 20 &&
        mem_eq(prop, sha1, 20))
      bits |= 0x800u;
  }


  // ---- 13. real chain for the self-signed cert ----
  if (ctx && storeM) {
    void* engine = 0;
    void* chain = 0;
    if (CertCreateCertificateChainEngine(0, &engine) && engine &&
        CertGetCertificateChain(engine, ctx, 0, storeM, 0, 0, 0, &chain) &&
        chain) {
      // CERT_CHAIN_CONTEXT: cbSize0 TrustStatus4 cChain12 rgpChain16
      unsigned char* ch = (unsigned char*)chain;
      u32 trust = *(u32*)(ch + 4);
      u32 cchain = *(u32*)(ch + 12);
      void** simple = *(void***)(ch + 16);
      u32 celement = simple ? *(u32*)((unsigned char*)simple[0] + 12) : 0;
      unsigned char status[24];
      for (int i = 0; i < 24; ++i) status[i] = 0;
      *(u32*)status = 24;
      i32 policy = CertVerifyCertificateChainPolicy(
          (void*)(u64)1, chain, 0, status);
      // Signature must verify (no 0x4), root must NOT be claimed trusted
      // (0x20 set), and policy must say CERT_E_UNTRUSTEDROOT. Time validity
      // is not asserted: the fixture cert has a fixed validity window.
      if (cchain == 1 && celement == 1 && !(trust & 0x4u) &&
          (trust & 0x20u) && policy &&
          (*(u32*)(status + 4) == 0x800B0109u ||
           *(u32*)(status + 4) == 0x800B0101u))
        bits |= 0x1000u;
      CertFreeCertificateChain(chain);
    }
    if (engine) CertFreeCertificateChainEngine(engine);
  }

  // ---- 14. DPAPI round-trip; wrong entropy and tampering must fail ----
  {
    static const unsigned char secret[] = "tiramisu save-game secret!";
    static const unsigned char entropy[] = {1, 2, 3, 4, 5};
    static const unsigned char wrong[] = {9, 9, 9};
    CRYPT_BLOB in, ent, bad, sealed, opened;
    in.cbData = (u32)sizeof(secret) - 1; in.pbData = secret;
    ent.cbData = 5; ent.pbData = entropy;
    bad.cbData = 3; bad.pbData = wrong;
    sealed.cbData = 0; sealed.pbData = 0;
    if (CryptProtectData(&in, (const u16*)L"save", &ent, 0, 0, 0, &sealed) &&
        sealed.cbData > in.cbData && sealed.pbData &&
        !mem_eq(sealed.pbData, secret, 9)) {
      u16* descr = 0;
      opened.cbData = 0; opened.pbData = 0;
      i32 ok = CryptUnprotectData(&sealed, &descr, &ent, 0, 0, 0, &opened);
      CRYPT_BLOB rejected;
      rejected.cbData = 0; rejected.pbData = 0;
      i32 wrong_ok =
          CryptUnprotectData(&sealed, 0, &bad, 0, 0, 0, &rejected);
      ((unsigned char*)sealed.pbData)[50] ^= 1;
      i32 tamper_ok =
          CryptUnprotectData(&sealed, 0, &ent, 0, 0, 0, &rejected);
      if (ok && opened.cbData == in.cbData &&
          mem_eq(opened.pbData, secret, in.cbData) && descr &&
          descr[0] == (u16)'s' && !wrong_ok && !tamper_ok)
        bits |= 0x2000u;
    }
  }

  // ---- 15. string decoding + query the DER cert as a blob ----
  {
    unsigned char bytes[16];
    u32 n = 16;
    i32 b64 = CryptStringToBinaryA("dGlyYW1pc3U=", 0, 1, bytes, &n, 0, 0);
    unsigned char hex[4];
    u32 hn = 4;
    i32 hx = CryptStringToBinaryA("de ad be ef", 0, 4, hex, &hn, 0, 0);
    CRYPT_BLOB der;
    der.cbData = (u32)sizeof(testcert_der);
    der.pbData = testcert_der;
    u32 enc = 0, content = 0, format = 0;
    const void* qctx = 0;
    i32 q = CryptQueryObject(2, &der, 0, 0, 0, &enc, &content, &format, 0, 0,
                             &qctx);
    if (b64 && n == 8 && mem_eq(bytes, "tiramisu", 8) && hx && hn == 4 &&
        hex[0] == 0xde && hex[3] == 0xef && q && enc == 1 && content == 1 &&
        qctx)
      bits |= 0x4000u;
    if (qctx) CertFreeCertificateContext((void*)qctx);
  }


  // ---- 16. BCrypt AES + PBKDF2 against published vectors ----
  {
    void* alg = 0;
    void* key = 0;
    unsigned char k[16], pt[16], ct[64], back[64];
    for (int i = 0; i < 16; ++i) { k[i] = (unsigned char)i; pt[i] = (unsigned char)(i * 0x11); }
    static const unsigned char want[16] = {
        0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
        0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    u32 n = 0;
    i32 ok = 0;
    if (BCryptOpenAlgorithmProvider(&alg, (const u16*)L"AES", 0, 0) == 0 &&
        BCryptSetProperty(alg, (const u16*)L"ChainingMode",
                          (const unsigned char*)L"ChainingModeECB", 34, 0) == 0 &&
        BCryptGenerateSymmetricKey(alg, &key, 0, 0, k, 16, 0) == 0 &&
        BCryptEncrypt(key, pt, 16, 0, 0, 0, ct, 64, &n, 0) == 0 && n == 16 &&
        mem_eq(ct, want, 16) &&
        BCryptDecrypt(key, ct, 16, 0, 0, 0, back, 64, &n, 0) == 0 &&
        mem_eq(back, pt, 16))
      ok = 1;
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    // CBC with PKCS#7 padding round-trip on a non-block length.
    alg = 0; key = 0;
    unsigned char iv[16], iv2[16];
    for (int i = 0; i < 16; ++i) iv[i] = iv2[i] = (unsigned char)(0xA0 + i);
    u32 clen = 0, plen = 0;
    if (!(BCryptOpenAlgorithmProvider(&alg, (const u16*)L"AES", 0, 0) == 0 &&
          BCryptGenerateSymmetricKey(alg, &key, 0, 0, k, 16, 0) == 0 &&
          BCryptEncrypt(key, (const unsigned char*)"hello tiramisu", 14, 0,
                        iv, 16, ct, 64, &clen, 1) == 0 && clen == 16 &&
          BCryptDecrypt(key, ct, clen, 0, iv2, 16, back, 64, &plen, 1) == 0 &&
          plen == 14 && mem_eq(back, "hello tiramisu", 14)))
      ok = 0;
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    void* halg = 0;
    unsigned char derived[32];
    static const unsigned char pbkdf2[8] = {0x12, 0x0f, 0xb6, 0xcf,
                                            0xfc, 0xf8, 0xb3, 0x2c};
    unsigned char r1[32], r2[32];
    if (!(BCryptOpenAlgorithmProvider(&halg, (const u16*)L"SHA256", 0, 8) == 0 &&
          BCryptDeriveKeyPBKDF2(halg, (const unsigned char*)"password", 8,
                                (const unsigned char*)"salt", 4, 1, derived,
                                32, 0) == 0 &&
          mem_eq(derived, pbkdf2, 8) &&
          BCryptGenRandom(0, r1, 32, 2) == 0 &&
          BCryptGenRandom(0, r2, 32, 2) == 0 && !mem_eq(r1, r2, 32)))
      ok = 0;
    if (halg) BCryptCloseAlgorithmProvider(halg, 0);
    if (ok) bits |= 0x8000u;
  }

  // ---- cleanup (every handle above is a real reference) ----
  if (found) CertFreeCertificateContext(found);
  if (en) CertFreeCertificateContext(en);
  if (added) CertFreeCertificateContext(added);
  if (ctx) CertFreeCertificateContext(ctx);
  if (storeM) CertCloseStore(storeM, 0);
  if (storeW) CertCloseStore(storeW, 0);
  return bits;
}
