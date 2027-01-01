# Mozilla CA root bundle

- Upstream: https://curl.se/ca/cacert.pem (see https://curl.se/docs/caextract.html)
- Bundle date: Thu Dec  3 04:12:02 2026 GMT
- Certificates: 113
- SHA-256 of cacert.pem: e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12
- License: Mozilla Public License 2.0 (notice preserved in cacert.pem)

`cacert.pem` is the curl CA extract of Mozilla's root certificate store.
The same bytes are embedded into `src/trt/tls_provider.cpp` via the
generated `src/trt/tls_roots_data.inc` so Schannel/SSPI and the
crypt32 ROOT store share one updatable trust set. Regenerate with:

    python3 tools/update-ca-bundle.py --download
