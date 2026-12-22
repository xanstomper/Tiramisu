#!/usr/bin/env bash
# tools/gate_build.sh — shared parallel, content-addressed object building.
# Sourced by tools/build-test.sh, tools/corpus-smoke.sh and tools/corpus-run.sh;
# not executed directly.
#
# Why: the gate compiled ~150 src/trt objects twice per gate in a single clang++
# process each (SEC 6b/6c) and rebuilt all of them on every run even when the
# sources had not changed.  This builds each translation unit in parallel
# (TRT_JOBS, default 4) and reuses an object when its source, flags and
# compiler version are unchanged.  A changed source set cleans the object dir;
# a compile failure prints the offending source and returns nonzero (fail
# named, never silent).
#
# gate_build_archive OBJDIR LIB CPP_FLAGS SRCS...
#   SRCS: .cpp compiled with CPP_FLAGS; .c compiled with the gate's per-file C
#   flags (gate_c_flags).  Objects are archived in source order so link order
#   is unchanged.

gate_c_flags() {
  case "$(basename "$1")" in
    miniz_tinfl.c)       printf '%s' "-O2 -Wall -fno-pie" ;;
    mojo_hlsl.c)         printf '%s' "-std=gnu11 -O2 -fno-pie" ;;
    vendor_stb_vorbis.c) printf '%s' "-O2 -Wall -fno-pie -DSTB_VORBIS_NO_STDIO" ;;
    vendor_dr_mp3.c)     printf '%s' "-O2 -Wall -fno-pie" ;;
    *)                   printf '%s' "-O2 -Wall -fno-pie" ;;
  esac
}

_gate_build_job() {
  # $1 = tab-separated src<TAB>obj<TAB>hash<TAB>compile-template
  # $2 = object directory
  local line="$1" objdir="$2" src obj h tmpl out err
  IFS=$'\t' read -r src obj h tmpl <<< "$line"
  if [[ -f "$objdir/$obj" && "$(cat "$objdir/$obj.hash" 2>/dev/null)" == "$h" ]]; then
    return 0
  fi
  out="$objdir/$obj.tmp.$$"
  err="$objdir/$obj.err"
  if ! bash -c "$tmpl" _ "$src" "$out" 2>"$err"; then
    echo "GATE_BUILD_FAIL: $src" >&2
    sed -n '1,40p' "$err" >&2
    rm -f "$out"
    return 1
  fi
  mv -f "$out" "$objdir/$obj"
  printf '%s' "$h" > "$objdir/$obj.hash"
  rm -f "$err"
  return 0
}
export -f gate_c_flags _gate_build_job

gate_build_archive() {
  local objdir="$1" lib="$2" cpp_flags="$3"; shift 3
  local jobs="${TRT_JOBS:-4}"
  mkdir -p "$objdir" || return 1

  local src base obj h tmpl list order old new rc bad src2 obj2 h2 tmpl2
  list="$(mktemp "${TMPDIR:-/tmp}/gate_jobs.XXXXXX")" || return 1
  order="$objdir/.order"
  old="$objdir/.sources"
  new="$(mktemp "${TMPDIR:-/tmp}/gate_src.XXXXXX")" || { rm -f "$list"; return 1; }

  printf '%s\n' "$@" | grep -v '^[[:space:]]*$' | sort > "$new"
  if [[ -f "$old" ]] && ! cmp -s "$old" "$new"; then
    echo "gate_build_archive: source set changed; cleaning $objdir" >&2
    rm -rf "$objdir"
    mkdir -p "$objdir" || { rm -f "$list" "$new"; return 1; }
    : > "$order"
  fi
  cp "$new" "$old"
  rm -f "$new"

  : > "$list"
  for src in "$@"; do
    [[ -z "$src" ]] && continue
    base="$(basename "$src")"
    if [[ "$src" == *.c ]]; then
      tmpl="clang $(gate_c_flags "$src") -c \"\$1\" -o \"\$2\""
    else
      tmpl="clang++ $cpp_flags -c \"\$1\" -o \"\$2\""
    fi
    obj="${base%.*}.$(printf '%s' "$src" | sha256sum | cut -c1-8).o"
    h="$( { printf '%s\n' "$tmpl" "$(clang++ --version | head -1)"; cat "$src"; } | sha256sum | cut -d' ' -f1 )"
    printf '%s\t%s\t%s\t%s\n' "$src" "$obj" "$h" "$tmpl" >> "$list"
    printf '%s\n' "$objdir/$obj" >> "$order"
  done

  rc=0
  if [[ -s "$list" ]]; then
    xargs -P "$jobs" -a "$list" -I{} bash -c '_gate_build_job "$1" "$2"' _ {} "$objdir" || rc=1
  fi

  bad=0
  while IFS=$'\t' read -r src2 obj2 h2 tmpl2; do
    if [[ ! -f "$objdir/$obj2" || "$(cat "$objdir/$obj2.hash" 2>/dev/null)" != "$h2" ]]; then
      echo "GATE_BUILD_FAIL: $src2 (missing or stale object)" >&2
      bad=1
    fi
  done < "$list"
  rm -f "$list"

  if (( bad != 0 )); then
    rm -f "$lib"
    echo "gate_build_archive: object build failed; $lib not written" >&2
    return 1
  fi

  rm -f "$lib"
  xargs -a "$order" ar rcs "$lib" || return 1
  return 0
}

# Gate prebuild: compile the independent test binaries in parallel before the
# sequential sections run.  Commands are extracted from the given script (the
# same commands the sections would run, so there is no second source of truth);
# jobs needing objects built later (the two wx_miniz test links) are skipped and
# built inline by their section.  Prebuild failures are not fatal: the inline
# build (guarded by -x) retries them.  Returns always 0.
gate_prebuild_tests() {
  local script="${1:-tools/build-test.sh}" dir n
  dir="$(mktemp -d "${TMPDIR:-/tmp}/gate_pre.XXXXXX")" || return 0
  awk -v dir="$dir" '
    /^[[:space:]]*(clang\+\+|clang)([[:space:]]|$)/ && !inb { inb=1; n++; buf="" }
    inb { buf = (buf == "" ? $0 : buf "\n" $0) }
    inb && /-o "\$out\/test_[A-Za-z0-9_]*"[[:space:]]*$/ {
      inb=0
      if (buf !~ /wx_miniz\.o/) print buf > (dir "/cmd." n)
    }
  ' "$script"
  local cmds=("$dir"/cmd.*) f
  shopt -s nullglob
  cmds=("$dir"/cmd.*)
  shopt -u nullglob
  if (( ${#cmds[@]} > 0 )); then
    printf '%s\0' "${cmds[@]}" | xargs -0 -P "${TRT_JOBS:-4}" -I{} bash -c 'bash "$1" || true' _ {}
  fi
  rm -rf "$dir"
  return 0
}
