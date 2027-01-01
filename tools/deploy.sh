#!/usr/bin/env bash
# deploy.sh — Xbox Device Portal client (single script, no dependencies beyond curl/python3)
#
# Env (all overridable):
#   DP_HOST   console IP                        (default 192.168.15.96 — SET YOURS)
#   DP_USER   portal username                   (default: dev set in Dev Home)
#   DP_PASS   portal password                   (required; never printed)
#   DP_PORT   portal HTTPS port                 (default 11443 — Xbox standard)
#
# Commands:
#   install PKG.msix [CERT.cer]   upload + install, poll to completion
#   launch FAMILY!App FULLNAME    activate (rid + package full name)
#   kill FULLNAME                 force stop
#   state                         install-state poll (last result)
#   ps                            running app list
#   info                          OS info (auth sanity check)
#   screenshot OUT.png            grab the TV
#   dumps [FULLNAME]              list user-mode crash dumps (ETW API is 404 on Xbox)
#   uninstall FULLNAME
#   info-file FULLNAME REMOTEPATH  stat a file in the package's sandbox
#
# Endpoint behavior verified against a real Series S by jobucaldas/xboxnative:
#   - CSRF token required, taken from the login cookie jar
#   - taskmanager params are base64-encoded
#   - /api/etw/* does NOT exist on Xbox Dev Mode; use dumps + app log files
set -euo pipefail
DP_HOST="${DP_HOST:?set DP_HOST=<console ip>}"
DP_USER="${DP_USER:-jewboy420}"
DP_PASS="${DP_PASS:?set DP_PASS=<device portal password>}"
DP_PORT="${DP_PORT:-11443}"
BASE="https://$DP_HOST:$DP_PORT"
JAR="$(mktemp)"; PKG_JSON="/tmp/dp-packages.$$"
trap 'rm -f "$JAR" "$PKG_JSON" /tmp/dp-install.$$' EXIT

urlenc() { python3 -c 'import urllib.parse,sys;print(urllib.parse.quote(sys.argv[1],safe=""))' "$1"; }
b64()    { printf %s "$1" | base64 -w0; }

# curl_dp PATH [curl args...] — authenticated; CSRF header from cookie jar
curl_dp() {
  local p="$1"; shift
  if [[ ! -s "$JAR" ]]; then
    curl -sk -m 30 -c "$JAR" -o /dev/null -u "$DP_USER:$DP_PASS" "$BASE/api/os/info" \
      || { echo "ERROR: cannot reach $BASE (console on? dev mode on? IP right?)" >&2; exit 2; }
  fi
  local csrf; csrf=$(awk '$6=="CSRF-Token"{print $7}' "$JAR" | tail -1)
  curl -sk -m "${DP_TIMEOUT:-120}" -b "$JAR" -u "$DP_USER:$DP_PASS" \
    -H "X-CSRF-Token: $csrf" "$@" "$BASE$p"
}

pkg_identity() {
  python3 - "$1" <<'PKG_ID'
import sys
import xml.etree.ElementTree as ET
import zipfile
try:
    with zipfile.ZipFile(sys.argv[1]) as archive:
        root = ET.fromstring(archive.read("AppxManifest.xml"))
except Exception as exc:
    print(f"ERROR: {sys.argv[1]} is not a readable MSIX: {exc}", file=sys.stderr)
    raise SystemExit(2)
ident = root.find("{*}Identity")
values = [ident.get(k) if ident is not None else None
          for k in ("Name", "Version", "ProcessorArchitecture")]
if not all(values):
    print(f"ERROR: {sys.argv[1]} has no complete Identity", file=sys.stderr)
    raise SystemExit(2)
print("\t".join(values))
PKG_ID
}

pkg_list() {
  curl_dp "/api/app/packagemanager/packages" > "$PKG_JSON"
}

pkg_find() {
  python3 - "$1" "$2" "$3" "$PKG_JSON" <<'PKG_FIND'
import json
import sys
try:
    with open(sys.argv[4], encoding="utf-8") as handle:
        data = json.load(handle)
except Exception:
    raise SystemExit(1)
name, version, arch = sys.argv[1:4]
prefix = f"{name}_{version}_{arch}__"
for pkg in data.get("InstalledPackages", []):
    full = pkg.get("PackageFullName", "")
    if full.startswith(prefix) or (
            pkg.get("Name") == name and pkg.get("Version") == version
            and f"_{arch}_" in full):
        print(full)
        raise SystemExit(0)
raise SystemExit(1)
PKG_FIND
}

cmd="${1:-}"; shift || true
case "$cmd" in
  info)
    curl_dp "/api/os/info" -w '\nHTTP %{http_code}\n' ;;
  ps)
    curl_dp "/api/taskmanager/list" -w '\nHTTP %{http_code}\n' ;;
  state)
    curl_dp "/api/app/packagemanager/state" -w '\nHTTP %{http_code}\n' ;;
  install)
    pkg="$1"; cer="${2:-}"
    [[ -f "$pkg" ]] || { echo "usage: deploy.sh install PKG.msix [CERT.cer]" >&2; exit 2; }
    [[ -s "$pkg" ]] || { echo "ERROR: $pkg is empty" >&2; exit 2; }
    [[ -z "$cer" || -s "$cer" ]] || { echo "ERROR: $cer is empty" >&2; exit 2; }
    identity="$(pkg_identity "$pkg")"
    IFS=$'\t' read -r pkg_name pkg_version pkg_arch <<< "$identity"
    pkg_list
    existing="$(pkg_find "$pkg_name" "$pkg_version" "$pkg_arch" || true)"
    if [[ -n "$existing" ]]; then
      echo "ERROR: $existing is already installed at the same version."
      echo "Xbox Dev Mode refuses a same-version reinstall and can leave a 0 MB shell."
      echo "Back up saves, uninstall it (deploy.sh uninstall '$existing'), then rerun."
      if [[ "${DP_FORCE_REINSTALL:-0}" != "1" ]]; then
        exit 2
      fi
      echo "DP_FORCE_REINSTALL=1: removing $existing (LocalState is wiped) ..."
      curl_dp "/api/app/packagemanager/package?package=$(urlenc "$existing")" -X DELETE -w '\nuninstall HTTP %{http_code}\n'
      for i in $(seq 1 60); do
        pkg_list
        if pkg_find "$pkg_name" "$pkg_version" "$pkg_arch" >/dev/null; then
          sleep 2
          continue
        fi
        break
      done
    fi
    args=(-F "$(basename "$pkg")=@$pkg")
    [[ -n "$cer" ]] && args+=(-F "$(basename "$cer")=@$cer")
    curl_dp "/api/app/packagemanager/package?package=$(basename "$pkg")" \
      -X POST "${args[@]}" -o /tmp/dp-install.$$ -w 'upload HTTP %{http_code}\n'
    head -c 400 /tmp/dp-install.$$ 2>/dev/null; echo; rm -f /tmp/dp-install.$$
    installed=0
    for i in $(seq 1 60); do
      s=$(curl_dp "/api/app/packagemanager/state")
      echo "state: $s"
      case "$s" in
        *'"Code" : 0'*|*'"Code": 0'*|*'"Success" : true'*|*'"Success": true'*|*'"Success":true'*) installed=1; break ;;
        *'"Code" : 80'*|*'"Code" : -'*|*'"Success" : false'*|*'"Success": false'*|*'"Success":false'*) echo "INSTALL FAILED"; exit 1 ;;
      esac
      sleep 3
    done
    [[ "$installed" == "1" ]] || { echo "INSTALL TIMEOUT"; exit 1; }
    verified=""
    for i in $(seq 1 30); do
      pkg_list
      if verified="$(pkg_find "$pkg_name" "$pkg_version" "$pkg_arch")"; then
        break
      fi
      sleep 2
    done
    if [[ -n "$verified" ]]; then
      echo "INSTALL OK (verified $verified)"
      exit 0
    fi
    echo "INSTALL FAILED: portal reported success but $pkg_name $pkg_version $pkg_arch is not in the installed package list." >&2
    echo "That is the stale/0 MB registration: uninstall Tiramisu, restart the console, and install again." >&2
    exit 1 ;;
  launch)
    rid="$1"; full="$2"
    curl_dp "/api/taskmanager/app?appid=$(b64 "$rid")&package=$(b64 "$full")" \
      -X POST -H 'Content-Length: 0' -w '\nlaunch HTTP %{http_code}\n'
    echo "(now: deploy.sh screenshot out.png — LOOK at the TV)" ;;
  kill)
    curl_dp "/api/taskmanager/app?package=$(b64 "$1")&forcestop=yes" -X DELETE -w '\nkill HTTP %{http_code}\n' ;;
  uninstall)
    curl_dp "/api/app/packagemanager/package?package=$(urlenc "$1")" -X DELETE -w '\nHTTP %{http_code}\n' ;;
  screenshot)
    curl_dp "/ext/screenshot" -f -o "${1:-shot.png}" -w "\nshot HTTP %{http_code} bytes=%{size_download}\n" ;;
  dumps)
    pkg="${1:-}"
    q=""; [[ -n "$pkg" ]] && q="?packageFullName=$(urlenc "$pkg")"
    curl_dp "/api/debug/dump/usermode/dumps$q" -w '\nHTTP %{http_code}\n' ;;
  info-file)
    pkg="$1"; rp="$2"
    curl_dp "/api/app/packagemanager/info?package=$(urlenc "$pkg")" -w '\nHTTP %{http_code}\n' ;;
  *)
    grep '^#' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
