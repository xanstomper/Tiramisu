# Mbed TLS 3.6.8 vendoring record

- Upstream: https://github.com/Mbed-TLS/mbedtls
- Tag: `mbedtls-3.6.8` (3.6 LTS)
- Commit: `82e69999f91126589a28b70dd75b69fbcabe2711`
- Tarball: https://github.com/Mbed-TLS/mbedtls/archive/refs/tags/mbedtls-3.6.8.tar.gz
- License: Mbed TLS is dual-licensed Apache-2.0 OR GPL-2.0-or-later.
  Tiramisu explicitly elects **Apache-2.0** for this vendored copy.
  The upstream `LICENSE` (both full texts) is preserved in this directory.

## Vendored subset

Copied byte-for-byte from the upstream tag:

- `include/`
- `library/`
- `3rdparty/` (Project Everest Curve25519, Apache-2.0; p256-m,
  Apache-2.0 OR GPL-2.0-or-later; both dependencies' notices are in their
  `README.md` files and the Apache-2.0 text is included as `LICENSE` /
  `LICENSE-APACHE-2.0`)
- `LICENSE`, `README.md`, `ChangeLog`

Not vendored (not needed to build the memory-to-memory TLS provider):
`tests/`, `programs/`, `docs/`, `scripts/`, `configs/`, `.github/`, and the
`framework` test submodule (`https://github.com/Mbed-TLS/mbedtls-framework`).
The behaviour tested by those suites is not part of the Tiramisu build.

## Local changes (all outside upstream files except one shim)

- `include/mbedtls/mbedtls_config.h` is replaced by a small shim that
  includes `../../trt_compat/trt_mbedtls_config.h`. The original upstream
  default configuration remains available in the release tarball.
- `trt_compat/trt_mbedtls_config.h` enables TLS 1.2 + TLS 1.3 stream client
  and server, X.509 parse/verify, PSA crypto with `MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG`,
  `MBEDTLS_THREADING_C` + `MBEDTLS_THREADING_ALT`, and the primitives needed
  for certificate generation in tests. DTLS and socket I/O are disabled.
- `trt_compat/threading_alt.h` defines the alternate mutex type
  (`SRWLOCK` on Win32/UWP, `pthread_mutex_t` on POSIX). The callback
  implementation lives in `src/trt/tls_provider.cpp`.
- `3rdparty/everest/LICENSE` and `3rdparty/p256-m/LICENSE-APACHE-2.0` carry
  the full Apache-2.0 text for the included third-party dependencies.

No upstream library source file was modified.
