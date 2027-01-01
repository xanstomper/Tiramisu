#!/usr/bin/env bash
# Regenerate the TLS test certificates in tests/fixtures/tls/.
# These are test-only keys (no secrets); they are checked in so the offline
# tests never depend on the openssl binary at runtime.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
out="$here/tests/fixtures/tls"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$out"
rm -f "$out"/*.pem "$out"/*.key "$out"/*.srl "$out"/*.der

gen_key() {
  openssl ecparam -name prime256v1 -genkey -noout -out "$1"
}

cnf_ext() {
  local san="$1"
  printf '%s\n' \
    "basicConstraints=critical,CA:FALSE" \
    "keyUsage=critical,digitalSignature" \
    "extendedKeyUsage=serverAuth" \
    "subjectAltName=DNS:${san}" > "$2"
}

# Trusted test root CA.
gen_key "$tmp/root.key"
openssl req -x509 -new -key "$tmp/root.key" -out "$out/root.pem" \
  -subj "/CN=Tiramisu Test Root CA" \
  -not_before 20200101000000Z -not_after 20400101000000Z \
  -addext "basicConstraints=critical,CA:TRUE" \
  -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null
openssl x509 -in "$out/root.pem" -outform DER -out "$out/root.der"

sign_leaf() {
  local name="$1" cn="$2" san="$3" nb="$4" na="$5" ca_pem="$6" ca_key="$7"
  gen_key "$tmp/${name}.key"
  openssl req -new -key "$tmp/${name}.key" -out "$tmp/${name}.csr" \
    -subj "/CN=${cn}" >/dev/null
  cnf_ext "$san" "$tmp/${name}.ext"
  openssl x509 -req -in "$tmp/${name}.csr" -CA "$ca_pem" -CAkey "$ca_key" \
    -CAcreateserial -CAserial "$tmp/ca.srl" -out "$out/${name}.pem" \
    -not_before "$nb" -not_after "$na" -extfile "$tmp/${name}.ext" \
    -sha256 >/dev/null
  cp "$tmp/${name}.key" "$out/${name}.key"
}

# Valid leaf for localhost.
sign_leaf leaf localhost localhost 20250101000000Z 20400101000000Z \
  "$out/root.pem" "$tmp/root.key"

# Expired leaf for localhost.
sign_leaf expired localhost localhost 20200101000000Z 20210101000000Z \
  "$out/root.pem" "$tmp/root.key"

# Hostname-mismatch leaf (trusted root, wrong SAN).
sign_leaf wronghost wrong.example wrong.example 20250101000000Z 20400101000000Z \
  "$out/root.pem" "$tmp/root.key"

# Leaf signed by an unknown (untrusted) CA.
gen_key "$tmp/rogue.key"
openssl req -x509 -new -key "$tmp/rogue.key" -out "$tmp/rogue.pem" \
  -subj "/CN=Untrusted Rogue CA" \
  -not_before 20200101000000Z -not_after 20400101000000Z \
  -addext "basicConstraints=critical,CA:TRUE" \
  -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null
sign_leaf unknown localhost localhost 20250101000000Z 20400101000000Z \
  "$tmp/rogue.pem" "$tmp/rogue.key"
echo "generated TLS test fixtures in $out"
