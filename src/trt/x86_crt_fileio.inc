// x86_crt_fileio.inc — Wine-port PE32 trap-lane CRT file IO (msvcr80/100/120).
// Included from src/trt/x86_bridge.cpp just before special_import; all
// x86_* helpers, x86_crt_state, and trt_crt_* (via bridge_msvcrt.h) are in
// scope. Wine pin: wine-mirror 42c95e676ec8 (Release 12.0-rc1, 2026-12-04).
//
// Scope: the versioned CRTs ONLY (msvcr80/100/120). The msvcrt.dll module
// already reaches the PE64 bridge via x86_call_fn and is NOT shadowed here.
// The dispatch in x86_dispatch_import refuses 64-bit host CRT thunks for
// PE32 callers of msvcr100/msvcp*/vcruntime*, so these symbols must be
// answered here, against the guest-memory model: args are guest VAs in
// args[], results via *out (EAX) + ctx->regs.edx for 64-bit returns, guest
// memory via ctx->mem.base, guest allocation via x86_guest_alloc.
//
// Guest FILE* is a guest-VA _iobuf (MSVC layout, 32 bytes) whose _file field
// (+16) is a small int fd. The per-context fd table (x86_crt_state) maps
// that fd to a host FILE* (from _fdopen) and/or a host fd (from _open).
// No host pointer and no Unix fd ever appears in guest memory.

// Guest _iobuf (MSVC _iobuf, 32 bytes): _ptr, _cnt, _base, _flag, _file,
// _charbuf, _bufsiz, _tmpfname. _file is at offset 16.
static const uint32_t kX86IobufSize = 32;
static const uint32_t kX86IobufFileOff = 16;

// Read a guest C string into a host buffer (bounded, NUL-terminated).
static bool x86_crt_read_str(x86_context* ctx, uint32_t va, char* out, size_t cap) {
  if (!va || !ctx->mem.base || cap == 0) return false;
  return x86_read_cstr(ctx, va, out, cap);
}

// Host FILE* / host fd for a small int fd. -1 / nullptr when unknown.
static int x86_crt_host_fd(x86_context* ctx, int fd) {
  x86_crt_state& st = x86_crt_for(ctx);
  auto it = st.crt_host_fd.find(fd);
  return it == st.crt_host_fd.end() ? -1 : it->second;
}
static FILE* x86_crt_host_stream(x86_context* ctx, int fd) {
  x86_crt_state& st = x86_crt_for(ctx);
  auto it = st.crt_host_stream.find(fd);
  return it == st.crt_host_stream.end() ? nullptr : it->second;
}

// Guest FILE[3] backing for both __iob_func and the legacy _iob data export.
static uint32_t x86_crt_standard_iob(x86_context* ctx) {
  // rc: VC10 locking + zeroing kept inside the dot helper
  std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
  x86_crt_state& st = x86_crt_for(ctx);
  if (st.iob_va) return st.iob_va;
  const uint32_t va = x86_guest_alloc(ctx, 3 * kX86IobufSize, 1);
  if (!va) return 0;
  for (uint32_t i = 0; i < 3 * kX86IobufSize; i += 4) x86_mem_write32(ctx, va + i, 0);
  for (uint32_t fd = 0; fd < 3; ++fd) {
    x86_mem_write32(ctx, va + fd * kX86IobufSize + kX86IobufFileOff, fd);
    st.crt_host_fd[fd] = fd;
    st.crt_host_stream[fd] = fd == 0 ? stdin : fd == 1 ? stdout : stderr;
    st.crt_textmode[fd] = 0x4000;
  }
  st.iob_va = va;
  return va;
}

// The small int fd stored in a guest _iobuf, or -1.
static int x86_crt_iobuf_fd(x86_context* ctx, uint32_t file_va) {
  if (!file_va || !ctx->mem.base) return -1;
  if (!x86_span_mapped(ctx, file_va, kX86IobufSize)) return -1;
  return (int)x86_mem_read32(ctx, file_va + kX86IobufFileOff);
}

// Allocate a guest _iobuf for a small int fd; returns its VA (0 on failure).
static uint32_t x86_crt_alloc_iobuf(x86_context* ctx, int fd) {
  uint32_t va = x86_guest_alloc(ctx, kX86IobufSize, 1);
  if (!va) return 0;
  // Zero the struct, then set _file. _flag/_cnt/_base stay 0 (unbuffered
  // is fine — the host FILE* does the real buffering).
  for (uint32_t i = 0; i < kX86IobufSize; i += 4) x86_mem_write32(ctx, va + i, 0);
  x86_mem_write32(ctx, va + kX86IobufFileOff, (uint32_t)fd);
  return va;
}

// Allocate the next small int fd (>= 3) and record its host fd + text mode.
// The mode comes from _open (flag, else the bridge _fmode) — never hardcoded,
// so the trap lane agrees with the PE64 lane.
static int x86_crt_alloc_fd(x86_context* ctx, int host_fd, i32 textmode) {
  x86_crt_state& st = x86_crt_for(ctx);
  int fd = st.crt_next_fd++;
  st.crt_host_fd[fd] = host_fd;
  st.crt_textmode[fd] = textmode;
  return fd;
}

// 64-bit result: EAX = low, EDX = high (same as the _telli64 pattern).
static void x86_crt_out64(x86_context* ctx, uint32_t* out, uint64_t v) {
  *out = (uint32_t)v;
  ctx->regs.edx = (uint32_t)(v >> 32);
}
static void x86_crt_out_double(x86_context* ctx, uint32_t* out, double d) {
  ctx->regs.fpu_top = (ctx->regs.fpu_top + 7) & 7;
  ctx->regs.fpu[ctx->regs.fpu_top] = d;
  ctx->regs.fpu_tags[ctx->regs.fpu_top] = 0;
  *out = 0;
}
// Read a guest double (two little-endian u32s) at va.
static double x86_crt_read_double(x86_context* ctx, uint32_t va) {
  uint64_t bits = (uint64_t)x86_mem_read32(ctx, va) |
                  ((uint64_t)x86_mem_read32(ctx, va + 4) << 32);
  double d = 0;
  memcpy(&d, &bits, sizeof(d));
  return d;
}
// Read a guest i64 (two little-endian u32s) at va.
static int64_t x86_crt_read_i64(x86_context* ctx, uint32_t va) {
  return (int64_t)((uint64_t)x86_mem_read32(ctx, va) |
                   ((uint64_t)x86_mem_read32(ctx, va + 4) << 32));
}
// Write a guest i64 (two little-endian u32s) at va.
static void x86_crt_write_i64(x86_context* ctx, uint32_t va, int64_t v) {
  x86_mem_write32(ctx, va, (uint32_t)v);
  x86_mem_write32(ctx, va + 4, (uint32_t)((uint64_t)v >> 32));
}

static uint32_t x86_crt_errno_cell(x86_context* ctx) {
  auto& st = x86_crt_for(ctx);
  if (!st.errno_va) st.errno_va = x86_guest_alloc(ctx, 4, 1);
  return st.errno_va;
}

static uint32_t x86_crt_gmtime64_s(x86_context* ctx, uint32_t dest, uint32_t source) {
  const bool dest_ok = dest && x86_span_mapped(ctx, dest, 36);
  const bool source_ok = source && x86_span_mapped(ctx, source, 8);
  const int64_t seconds = source_ok ? x86_crt_read_i64(ctx, source) : -1;
  constexpr int64_t kLastWinTime = 32535215999LL;  // 3000-12-31 23:59:59 UTC
  trt_crt_tm tm{};
  if (!dest_ok || seconds < 0 || seconds > kLastWinTime ||
      trt_crt_gmtime64_fill(&seconds, &tm) != 0) {
    if (dest_ok)
      for (uint32_t i = 0; i < 36; i += 4) x86_mem_write32(ctx, dest + i, UINT32_MAX);
    if (const auto cell = x86_crt_errno_cell(ctx)) x86_mem_write32(ctx, cell, EINVAL);
    return EINVAL;
  }
  const int32_t fields[] = {tm.tm_sec, tm.tm_min, tm.tm_hour, tm.tm_mday,
                            tm.tm_mon, tm.tm_year, tm.tm_wday, tm.tm_yday, tm.tm_isdst};
  for (uint32_t i = 0; i < 9; ++i) x86_mem_write32(ctx, dest + i * 4, (uint32_t)fields[i]);
  return 0;
}

// ---- vararg readers for trt_crt_format_va / trt_crt_sscanf_va ----
// The reader cursor is a guest stack address; each next_u32 reads one u32
// there and advances. A 64-bit value (i64/double) reads two u32s, low first.
struct x86_va_cursor {
  x86_context* ctx;
  uint32_t cur;  // guest VA of the next vararg slot
  bool valid = true;
};
// Scan (sscanf) output pointers come from the same vararg stream; the
// secure-capacity value (for %s/%c with _s) follows the pointer.
static void* x86_scan_next_out(void* user, size_t min_bytes, uint64_t* cap_out,
                               bool need_cap) {
  auto* c = static_cast<x86_va_cursor*>(user);
  if (!c->valid || !x86_nt_span(c->ctx,c->cur,need_cap ? 8 : 4)) {
    c->valid = false;
    return nullptr;
  }
  uint32_t va = x86_mem_read32(c->ctx, c->cur);
  c->cur += 4;
  if (need_cap && cap_out) {
    *cap_out = x86_mem_read32(c->ctx, c->cur);
    c->cur += 4;
  }
  if (need_cap && cap_out) min_bytes = *cap_out;
  if (!min_bytes || min_bytes > UINT32_MAX || !x86_nt_span(c->ctx,va,u32(min_bytes))) {
    c->valid = false;
    return nullptr;
  }
  return (void*)(c->ctx->mem.base + va);
}

// Expand x86 varargs into a host u64 array, by parsing the printf format
// string. trt_crt_format_va reads every integer/pointer vararg as a u64
// (the PE64/ms_abi world, where vararg slots are 8 bytes), but x86 cdecl
// varargs are 4-byte slots (8 bytes only for double/i64). So the trap lane
// must expand first: read each vararg at its true x86 width and store it
// zero-extended as a u64. Mirrors trt_crt_format_va's parse (flags, *
// width/prec, I64/I32/ll/l/h/z length modifiers). Returns the count stored.
static size_t x86_crt_expand_va(x86_context* ctx, const char* fmt, uint32_t cur,
                                uint64_t* out, size_t cap) {
  size_t n = 0;
  for (const char* p = fmt; p && *p; ++p) {
    if (*p != '%') continue;
    ++p;
    if (*p == '%') continue;
    while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') ++p;
    if (*p == '*') {
      if (n < cap) out[n++] = (uint64_t)(uint32_t)x86_mem_read32(ctx, cur);
      cur += 4;
      ++p;
    } else {
      while (isdigit((unsigned char)*p)) ++p;
    }
    if (*p == '.') {
      ++p;
      if (*p == '*') {
        if (n < cap) out[n++] = (uint64_t)(uint32_t)x86_mem_read32(ctx, cur);
        cur += 4;
        ++p;
      } else {
        while (isdigit((unsigned char)*p)) ++p;
      }
    }
    int len_mod = 0;  // 0 = 32-bit, 2 = 64-bit
    if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { len_mod = 2; p += 3; }
    else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') { p += 3; }
    else if (p[0] == 'l' && p[1] == 'l') { len_mod = 2; p += 2; }
    else if (*p == 'l') { ++p; }
    else if (*p == 'h') { ++p; if (*p == 'h') ++p; }
    else if (*p == 'j') { len_mod = 2; ++p; }
    else if (*p == 'z' || *p == 't' || *p == 'I') { ++p; }
    else if (*p == 'L' || *p == 'w') { ++p; }
    char conv = *p;
    if (!conv) break;
    if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
        conv == 'g' || conv == 'G' || conv == 'a' || conv == 'A') {
      if (n < cap) {
        out[n++] = (uint64_t)x86_mem_read32(ctx, cur) |
                   ((uint64_t)x86_mem_read32(ctx, cur + 4) << 32);
      }
      cur += 8;
    } else if (len_mod == 2) {
      if (n < cap) {
        out[n++] = (uint64_t)x86_mem_read32(ctx, cur) |
                   ((uint64_t)x86_mem_read32(ctx, cur + 4) << 32);
      }
      cur += 8;
    } else {
      if (n < cap) out[n++] = (uint64_t)(uint32_t)x86_mem_read32(ctx, cur);
      cur += 4;
    }
  }
  return n;
}

// Reader over the expanded u64 array (for trt_crt_format_va).
struct x86_fmt_reader {
  x86_context* ctx;
  const uint64_t* va;
  size_t count;
  size_t ai;
};
static uint64_t x86_fmt_next_u64(void* user, bool) {
  auto* c = static_cast<x86_fmt_reader*>(user);
  return (c->ai < c->count) ? c->va[c->ai++] : 0;
}
static uint64_t x86_fmt_next_f64(void* user) {
  return x86_fmt_next_u64(user, true);
}
static const char* x86_fmt_map_cstr(void* user, uint64_t ptr_val) {
  auto* c = static_cast<x86_fmt_reader*>(user);
  uint32_t va = (uint32_t)ptr_val;
  if (!va || !c->ctx->mem.base || !x86_span_mapped(c->ctx, va, 1)) return "";
  return (const char*)(c->ctx->mem.base + va);
}
static const uint16_t* x86_fmt_map_wstr(void* user, uint64_t ptr_val) {
  auto* c = static_cast<x86_fmt_reader*>(user);
  uint32_t va = (uint32_t)ptr_val;
  if (!va || !c->ctx->mem.base || !x86_span_mapped(c->ctx, va, 2)) {
    static const uint16_t kEmpty = 0;
    return &kEmpty;
  }
  return (const uint16_t*)(c->ctx->mem.base + va);
}

// Validate a bounded guest string in page-sized spans before handing it to
// the shared CRT. Read at most the number of bytes the operation can consume.
static const char* x86_crt_bounded_source(x86_context* ctx, u32 va, size_t count) {
  if (!va || !ctx->mem.base) return nullptr;
  const char* source = reinterpret_cast<const char*>(ctx->mem.base + va);
  for (size_t offset = 0; offset < count;) {
    const u64 address = u64(va) + offset;
    if (address > UINT32_MAX || !x86_page_mapped(ctx, u32(address) >> X86_PAGE_SHIFT))
      return nullptr;
    const size_t bytes = std::min(count - offset,
        size_t(X86_PAGE_SIZE - (address & (X86_PAGE_SIZE - 1))));
    if (memchr(source + offset, 0, bytes)) return source;
    offset += bytes;
  }
  return source;
}

static u32 x86_crt_set_errno(x86_context* ctx, i32 error) {
  auto& st = x86_crt_for(ctx);
  if (!st.errno_va) st.errno_va = x86_guest_alloc(ctx, 4, 1);
  if (st.errno_va) x86_mem_write32(ctx, st.errno_va, u32(error));
  return u32(error);
}

struct x86_secure_fmt_reader {
  x86_context* ctx;
  u64 next_arg;
  bool valid = true;
};

static u64 x86_secure_fmt_int(void* user, bool wide) {
  auto& reader = *static_cast<x86_secure_fmt_reader*>(user);
  const u32 bytes = wide ? sizeof(u64) : sizeof(u32);
  if (reader.next_arg > UINT32_MAX || !x86_nt_span(reader.ctx, u32(reader.next_arg), bytes)) {
    reader.valid = false;
    return 0;
  }
  const u32 address = u32(reader.next_arg);
  reader.next_arg += bytes;
  return wide ? u64(x86_crt_read_i64(reader.ctx, address)) : x86_mem_read32(reader.ctx, address);
}

static u64 x86_secure_fmt_double(void* user) {
  return x86_secure_fmt_int(user, true);
}

static const char* x86_secure_fmt_string(void* user, u64 address) {
  if (!address) return nullptr;
  auto& reader = *static_cast<x86_secure_fmt_reader*>(user);
  u64 end = 0;
  if (x86_ansi_string_end(reader.ctx, u32(address), &end))
    return reinterpret_cast<const char*>(reader.ctx->mem.base + u32(address));
  reader.valid = false;
  return nullptr;
}

static const u16* x86_secure_fmt_wstring(void* user, u64 address) {
  if (!address) return nullptr;
  auto& reader = *static_cast<x86_secure_fmt_reader*>(user);
  // The shared formatter converts at most 511 UTF-16 code units.
  for (u32 i = 0; i < 512; ++i) {
    const u64 pos = address + i * sizeof(u16);
    if (pos > UINT32_MAX || !x86_nt_span(reader.ctx, u32(pos), sizeof(u16))) {
      reader.valid = false;
      return nullptr;
    }
    if (!x86_mem_read16(reader.ctx, u32(pos))) break;
  }
  return reinterpret_cast<const u16*>(reader.ctx->mem.base + u32(address));
}

static int x86_special_secure_crt(x86_context* ctx, const char* symbol,
                                 const u32* args, u32* out) {
  const bool copy = sym_eq(symbol, "strcpy_s");
  const bool copy_n = sym_eq(symbol, "strncpy_s");
  const bool format = sym_eq(symbol, "_vsnprintf_s");
  if (!copy && !copy_n && !format) return 0;

  const u32 size = args[1];
  char* dest = x86_nt_span(ctx, args[0], size) && ctx->mem.base
      ? reinterpret_cast<char*>(ctx->mem.base + args[0]) : nullptr;
  const u32 count = copy_n ? args[3] : format ? args[2] : UINT32_MAX;
  if (copy_n && !count) {
    if (dest) dest[0] = 0;
    *out = 0;
    return 1;
  }
  if (!format) {
    const char* source = x86_crt_bounded_source(ctx, args[2], std::min(size, count));
    const i32 result = trt_crt_copy_secure(dest, size, source, count,
                                          copy_n && count == UINT32_MAX);
    if (result == EINVAL || result == ERANGE) x86_crt_set_errno(ctx, result);
    *out = u32(result);
    return 1;
  }

  // Use the guest vararg reader. The slot widths of PE32 and PE64 differ.
  u64 fmt_end = 0;
  if (!x86_ansi_string_end(ctx, args[3], &fmt_end) || (!dest && args[0])) {
    if (dest) dest[0] = 0;
    x86_crt_set_errno(ctx, EINVAL);
    *out = UINT32_MAX;
    return 1;
  }
  const char* fmt = reinterpret_cast<const char*>(ctx->mem.base + args[3]);
  x86_secure_fmt_reader fr{ctx, args[4]};
  const trt_crt_va_reader reader{&fr, false, &x86_secure_fmt_int, &x86_secure_fmt_double,
                                  &x86_secure_fmt_string, &x86_secure_fmt_wstring};
  i32 error = 0;
  *out = u32(trt_crt_format_secure(dest, size, count == UINT32_MAX ? SIZE_MAX : count,
                                   fmt, &reader, &error));
  if (!fr.valid) {
    if (dest) dest[0] = 0;
    *out = UINT32_MAX;
    error = EINVAL;
  }
  if (error) x86_crt_set_errno(ctx, error);
  return 1;
}

// The trap-lane CRT file-IO helper. Returns 1 when the symbol was answered,
// 0 when it is not ours. Only msvcr80/100/120 are handled here.
static int x86_special_crt_fileio(x86_context* ctx, const char* module,
                                  const char* symbol, const uint32_t* args,
                                  uint32_t* out) {
  if (!ctx || !symbol || !module) return 0;
  if (strncasecmp(module, "msvcr", 5) != 0) return 0;
  // msvcrt.dll already reaches the PE64 bridge via x86_call_fn; only the
  // versioned CRTs (80/100/120) are refused there and need this lane.
  if (x86_special_secure_crt(ctx, symbol, args, out)) return 1;
  if (mod_eq(module, "msvcrt")) return 0;

  char buf_a[1024], buf_b[1024], path[4096], fmt[2048];

  // ---- pure scalars (no pointers, no state) ----
  if (sym_eq(symbol, "_byteswap_ushort")) { *out = trt_crt_byteswap16(u16(args[0])); return 1; }
  if (sym_eq(symbol, "_byteswap_ulong")) { *out = trt_crt_byteswap32(args[0]); return 1; }
  if (sym_eq(symbol, "_rotl") || sym_eq(symbol, "_lrotl")) {
    *out = trt_crt_rotl32(args[0], i32(args[1]));
    return 1;
  }
  if (sym_eq(symbol, "_rotr") || sym_eq(symbol, "_lrotr")) {
    *out = trt_crt_rotr32(args[0], i32(args[1]));
    return 1;
  }
  if (sym_eq(symbol, "_byteswap_uint64") || sym_eq(symbol, "_rotl64") || sym_eq(symbol, "_rotr64")) {
    const u64 value = u64(args[0]) | (u64(args[1]) << 32);
    const i32 shift = i32(args[2]);
    const u64 result = sym_eq(symbol, "_byteswap_uint64") ? trt_crt_byteswap64(value)
        : sym_eq(symbol, "_rotl64") ? trt_crt_rotl64(value, shift) : trt_crt_rotr64(value, shift);
    x86_crt_out64(ctx, out, result);
    return 1;
  }
  if (sym_eq(symbol, "abs")) { *out = (uint32_t)trt_crt_abs((i32)args[0]); return 1; }
  if (sym_eq(symbol, "labs")) { *out = (uint32_t)trt_crt_labs((i32)args[0]); return 1; }
  if (sym_eq(symbol, "atoi")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a))) { *out = 0; return 1; }
    *out = (uint32_t)trt_crt_atoi(buf_a);
    return 1;
  }
  if (sym_eq(symbol, "atof")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a))) {
      x86_crt_out_double(ctx, out, 0.0);
      return 1;
    }
    x86_crt_out_double(ctx, out, trt_crt_atof(buf_a));
    return 1;
  }
  if (sym_eq(symbol, "floor")) {
    // double arrives as two u32s on the stack (low, high).
    double d = x86_crt_read_double(ctx, ctx->regs.esp + 4);
    x86_crt_out_double(ctx, out, trt_crt_floor(d));
    return 1;
  }
  if (sym_eq(symbol, "_CIsqrt")) {
    double d = x86_crt_read_double(ctx, ctx->regs.esp + 4);
    x86_crt_out_double(ctx, out, std::sqrt(d));
    return 1;
  }
  if (sym_eq(symbol, "_CIsin")) {
    double d = x86_crt_read_double(ctx, ctx->regs.esp + 4);
    x86_crt_out_double(ctx, out, std::sin(d));
    return 1;
  }
  if (sym_eq(symbol, "_CIpow")) {
    double x = x86_crt_read_double(ctx, ctx->regs.esp + 4);
    double y = x86_crt_read_double(ctx, ctx->regs.esp + 4 + 8);
    x86_crt_out_double(ctx, out, std::pow(x, y));
    return 1;
  }
  if (sym_eq(symbol, "ldexp")) {
    double d = x86_crt_read_double(ctx, ctx->regs.esp + 4);
    x86_crt_out_double(ctx, out, trt_crt_ldexp(d, (i32)args[2]));
    return 1;
  }
  if (sym_eq(symbol, "rand")) { *out = (uint32_t)trt_crt_rand(); return 1; }
  if (sym_eq(symbol, "srand")) { trt_crt_srand(args[0]); *out = 0; return 1; }
  if (sym_eq(symbol, "toupper")) { *out = (uint32_t)toupper((int)args[0]); return 1; }
  if (sym_eq(symbol, "tolower")) { *out = (uint32_t)tolower((int)args[0]); return 1; }
  if (sym_eq(symbol, "isalpha")) { *out = isalpha((int)args[0]) ? 1u : 0u; return 1; }
  if (sym_eq(symbol, "isdigit")) { *out = isdigit((int)args[0]) ? 1u : 0u; return 1; }
  if (sym_eq(symbol, "isgraph")) { *out = isgraph((int)args[0]) ? 1u : 0u; return 1; }
  if (sym_eq(symbol, "islower")) { *out = islower((int)args[0]) ? 1u : 0u; return 1; }
  if (sym_eq(symbol, "isprint")) { *out = isprint((int)args[0]) ? 1u : 0u; return 1; }
  if (sym_eq(symbol, "isspace")) { *out = isspace((int)args[0]) ? 1u : 0u; return 1; }
  if (sym_eq(symbol, "isupper")) { *out = isupper((int)args[0]) ? 1u : 0u; return 1; }
  if (sym_eq(symbol, "isxdigit")) { *out = isxdigit((int)args[0]) ? 1u : 0u; return 1; }
  if (sym_eq(symbol, "clock")) { *out = (uint32_t)trt_crt_clock(); return 1; }
  if (sym_eq(symbol, "_amsg_exit")) {
    // Fatal CRT error path: log and stop the guest (it cannot continue).
    if (ctx->log) ctx->log("x86: guest called _amsg_exit");
    ctx->execution = X86_EXEC_GUEST_ERROR;
    ctx->running = 0;
    *out = 0;
    return 1;
  }

  // ---- strings (guest VAs; results are guest VAs, never host pointers) ----
  if (sym_eq(symbol, "memchr")) {
    if (!args[0] || !x86_span_mapped(ctx, args[0], args[2])) { *out = 0; return 1; }
    void* p = trt_crt_memchr(ctx->mem.base + args[0], (i32)args[1], args[2]);
    *out = p ? (uint32_t)((const uint8_t*)p - (const uint8_t*)ctx->mem.base - args[0]) + args[0] : 0;
    return 1;
  }
  if (sym_eq(symbol, "strncmp")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a)) ||
        !x86_crt_read_str(ctx, args[1], buf_b, sizeof(buf_b))) { *out = 0; return 1; }
    *out = (uint32_t)trt_crt_strncmp(buf_a, buf_b, args[2]);
    return 1;
  }
  if (sym_eq(symbol, "strrchr")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a))) { *out = 0; return 1; }
    char* p = trt_crt_strrchr(buf_a, (i32)args[1]);
    *out = p ? args[0] + (uint32_t)(p - buf_a) : 0;
    return 1;
  }
  if (sym_eq(symbol, "strncat")) {
    // strncat(dst, src, n): appends in guest memory, returns dst.
    if (!args[0] || !x86_span_mapped(ctx, args[0], 1) ||
        !x86_crt_read_str(ctx, args[1], buf_b, sizeof(buf_b))) { *out = args[0]; return 1; }
    char* d = (char*)(ctx->mem.base + args[0]);
    trt_crt_strncat(d, buf_b, args[2]);
    *out = args[0];
    return 1;
  }
  if (sym_eq(symbol, "strcpy_s")) {
    // strcpy_s(dst, dstsz, src): 0 on success; 34 (ERANGE) + dst[0]=0
    // when the source does not fit (including the NUL).
    if (!args[0] || !args[1] ||
        !x86_crt_read_str(ctx, args[2], buf_b, sizeof(buf_b))) {
      *out = 22;  // EINVAL
      return 1;
    }
    size_t l = strlen(buf_b);
    if (l + 1 > (size_t)args[1]) {
      if (x86_span_mapped(ctx, args[0], 1)) ctx->mem.base[args[0]] = 0;
      *out = 34;  // ERANGE
      return 1;
    }
    if (!x86_span_mapped(ctx, args[0], (uint32_t)l + 1)) { *out = 22; return 1; }
    memcpy(ctx->mem.base + args[0], buf_b, l + 1);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "strncpy_s")) {
    // strncpy_s(dst, dstsz, src, count): copies min(strlen, count) + NUL.
    if (!args[0] || !args[1] ||
        !x86_crt_read_str(ctx, args[2], buf_b, sizeof(buf_b))) {
      *out = 22;  // EINVAL
      return 1;
    }
    size_t l = strlen(buf_b);
    if (l > (size_t)args[3]) l = (size_t)args[3];
    if (l + 1 > (size_t)args[1]) {
      if (x86_span_mapped(ctx, args[0], 1)) ctx->mem.base[args[0]] = 0;
      *out = 34;  // ERANGE
      return 1;
    }
    if (!x86_span_mapped(ctx, args[0], (uint32_t)l + 1)) { *out = 22; return 1; }
    memcpy(ctx->mem.base + args[0], buf_b, l);
    ctx->mem.base[args[0] + (uint32_t)l] = 0;
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "strcspn")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a)) ||
        !x86_crt_read_str(ctx, args[1], buf_b, sizeof(buf_b))) { *out = 0; return 1; }
    *out = (uint32_t)strcspn(buf_a, buf_b);
    return 1;
  }
  if (sym_eq(symbol, "strtol")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a))) { *out = 0; return 1; }
    char* end = nullptr;
    long v = strtol(buf_a, &end, (int)args[2]);
    if (args[1] && x86_span_mapped(ctx, args[1], 4))
      x86_mem_write32(ctx, args[1], end ? args[0] + (uint32_t)(end - buf_a) : args[0]);
    *out = (uint32_t)v;
    return 1;
  }
  if (sym_eq(symbol, "_strtoi64")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a))) {
      x86_crt_out64(ctx, out, 0);
      return 1;
    }
    char* end = nullptr;
    int64_t v = strtoll(buf_a, &end, (int)args[2]);
    if (args[1] && x86_span_mapped(ctx, args[1], 4))
      x86_mem_write32(ctx, args[1], end ? args[0] + (uint32_t)(end - buf_a) : args[0]);
    x86_crt_out64(ctx, out, (uint64_t)v);
    return 1;
  }
  if (sym_eq(symbol, "_strtoui64")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a))) {
      x86_crt_out64(ctx, out, 0);
      return 1;
    }
    char* end = nullptr;
    uint64_t v = strtoull(buf_a, &end, (int)args[2]);
    if (args[1] && x86_span_mapped(ctx, args[1], 4))
      x86_mem_write32(ctx, args[1], end ? args[0] + (uint32_t)(end - buf_a) : args[0]);
    x86_crt_out64(ctx, out, v);
    return 1;
  }
  if (sym_eq(symbol, "_stricmp")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a)) ||
        !x86_crt_read_str(ctx, args[1], buf_b, sizeof(buf_b))) { *out = 0; return 1; }
    *out = (uint32_t)trt_crt_stricmp(buf_a, buf_b);
    return 1;
  }
  if (sym_eq(symbol, "_strnicmp")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a)) ||
        !x86_crt_read_str(ctx, args[1], buf_b, sizeof(buf_b))) { *out = 0; return 1; }
    *out = (uint32_t)trt_crt_strnicmp(buf_a, buf_b, args[2]);
    return 1;
  }
  if (sym_eq(symbol, "_strdup")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a))) { *out = 0; return 1; }
    size_t l = strlen(buf_a);
    uint32_t va = x86_guest_alloc(ctx, (uint32_t)l + 1, 1);
    if (va) memcpy(ctx->mem.base + va, buf_a, l + 1);
    *out = va;
    return 1;
  }
  if (sym_eq(symbol, "strerror")) {
    // Returns a fresh guest string each call (reclaimed with the context).
    x86_crt_state& st = x86_crt_for(ctx);
    char* msg = trt_crt_strerror((i32)args[0]);
    size_t l = msg ? strlen(msg) : 0;
    uint32_t va = x86_guest_alloc(ctx, (uint32_t)l + 1, 1);
    if (va && msg) memcpy(ctx->mem.base + va, msg, l + 1);
    (void)st;
    *out = va;
    return 1;
  }

  // ---- time ----
  if (sym_eq(symbol, "_gmtime64_s")) {
    *out = x86_crt_gmtime64_s(ctx, args[0], args[1]);
    return 1;
  }
  if (sym_eq(symbol, "_time64")) {
    int64_t t = trt_crt_time64(nullptr);
    if (args[0] && x86_span_mapped(ctx, args[0], 8)) x86_crt_write_i64(ctx, args[0], t);
    x86_crt_out64(ctx, out, (uint64_t)t);
    return 1;
  }
  if (sym_eq(symbol, "_gmtime64") || sym_eq(symbol, "_localtime64")) {
    // args[0] = time64_t* (i64 secs), args[1] = struct tm* (36 bytes).
    if (!args[0] || !args[1] || !x86_span_mapped(ctx, args[0], 8) ||
        !x86_span_mapped(ctx, args[1], 36)) { *out = 0; return 1; }
    int64_t secs = x86_crt_read_i64(ctx, args[0]);
    trt_crt_tm tmv{};
    int err = 0;
    int rc = sym_eq(symbol, "_gmtime64")
                 ? trt_crt_gmtime64_fill(&secs, &tmv)
                 : trt_crt_localtime64_fill(&secs, &tmv, &err);
    if (rc != 0) { *out = 0; return 1; }
    const i32* f = &tmv.tm_sec;
    for (int i = 0; i < 9; i++) x86_mem_write32(ctx, args[1] + (uint32_t)i * 4, (uint32_t)f[i]);
    *out = args[1];
    return 1;
  }
  if (sym_eq(symbol, "_timezone")) {
    // Data export: the guest reads the int at the returned VA.
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.timezone_va) {
      st.timezone_va = x86_guest_alloc(ctx, 4, 1);
      if (st.timezone_va) x86_mem_write32(ctx, st.timezone_va, (uint32_t)trt_crt_timezone());
    }
    *out = st.timezone_va;
    return 1;
  }

  // ---- data exports / __p__* accessors (guest cells, stable VAs) ----
  if (sym_eq(symbol, "__p__timezone")) {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.timezone_va) {
      st.timezone_va = x86_guest_alloc(ctx, 4, 1);
      if (st.timezone_va) x86_mem_write32(ctx, st.timezone_va, (uint32_t)trt_crt_timezone());
    }
    *out = st.timezone_va;
    return 1;
  }
  if (sym_eq(symbol, "__p__tzname")) {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.tzname_va) {
      // char* tzname[2] = {"UTC", "UTC"}; two guest strings + the array.
      uint32_t s0 = x86_guest_alloc(ctx, 4, 1);
      uint32_t s1 = x86_guest_alloc(ctx, 4, 1);
      uint32_t arr = x86_guest_alloc(ctx, 8, 1);
      if (s0 && s1 && arr) {
        memcpy(ctx->mem.base + s0, "UTC", 4);
        memcpy(ctx->mem.base + s1, "UTC", 4);
        x86_mem_write32(ctx, arr, s0);
        x86_mem_write32(ctx, arr + 4, s1);
        st.tzname_va = arr;
      }
    }
    *out = st.tzname_va;
    return 1;
  }
  if (sym_eq(symbol, "_errno")) {
    *out = x86_crt_errno_cell(ctx);
    return 1;
  }
  if (sym_eq(symbol, "__sys_nerr")) {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.sys_nerr_va) {
      st.sys_nerr_va = x86_guest_alloc(ctx, 4, 1);
      if (st.sys_nerr_va) x86_mem_write32(ctx, st.sys_nerr_va, (uint32_t)trt_crt_sys_nerr());
    }
    *out = st.sys_nerr_va;
    return 1;
  }
  if (sym_eq(symbol, "_environ")) {
    // The environ data export: same VA as __p__environ (the env block).
    x86_crt_state& st = x86_crt_for(ctx);
    x86_crt_ensure_argv(ctx, st);
    *out = st.env_va;
    return 1;
  }
  if (sym_eq(symbol, "_encoded_null")) {
    // EncodePointer(NULL) is the identity encoder here, so NULL.
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "__iob_func")) {
    *out = x86_crt_standard_iob(ctx);
    return 1;
  }

  // ---- EH / exit ----
  if (sym_eq(symbol, "__CppXcptFilter")) {
    *out = trt_crt_CppXcptFilter(args[0], nullptr);
    return 1;
  }
  if (sym_eq(symbol, "__C_specific_handler")) {
    // Same as the PE64 bridge's crt___C_specific_handler: ContinueSearch.
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "??1type_info@@UAE@XZ") ||
      sym_eq(symbol, "?_type_info_dtor_internal_method@type_info@@QEAAXXZ") ||
      sym_eq(symbol, "?_type_info_dtor_internal_method@type_info@@QAEXXZ")) {
    // type_info dtor: the bridge does not own type_info names — no-op.
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "__dllonexit")) {
    // (func, start, end): register func to run at exit; return func.
    x86_crt_state& st = x86_crt_for(ctx);
    if (args[0]) st.atexit_fns.push_back(args[0]);
    *out = args[0];
    return 1;
  }

  // ---- file IO (fd model) ----
  if (sym_eq(symbol, "fopen") || sym_eq(symbol, "fopen_s")) {
    const bool secure = sym_eq(symbol, "fopen_s");
    const u32 out_va = secure ? args[0] : 0;
    const u32 path_va = args[secure ? 1 : 0];
    const u32 mode_va = args[secure ? 2 : 1];
    if (secure && !x86_nt_span(ctx, out_va, sizeof(u32))) {
      *out = x86_crt_set_errno(ctx, EINVAL);
      return 1;
    }
    if (secure) x86_mem_write32(ctx, out_va, 0);
    int error = EINVAL;
    u32 file_va = 0;
    if (x86_crt_read_str(ctx, path_va, path, sizeof(path)) &&
        x86_crt_read_str(ctx, mode_va, buf_a, sizeof(buf_a)) &&
        buf_a[0] && strchr("rwa", buf_a[0])) {
      x86_crt_state& st = x86_crt_for(ctx);
      std::lock_guard<std::mutex> lock(st.crt_files_mutex);
      int host_fd = -1;
      FILE* stream = trt_crt_open_vfs_stream(path, buf_a, &host_fd, &error);
      if (stream) {
        file_va = x86_crt_alloc_iobuf(ctx, st.crt_next_fd);
        if (file_va) {
          const int fd = x86_crt_alloc_fd(ctx, host_fd, strchr(buf_a, 'b') ? 0x8000 : 0x4000);
          st.crt_host_stream[fd] = stream;
        } else {
          trt_crt_close_host(stream, host_fd, nullptr);
          error = ENOMEM;
        }
      }
    }
    if (!file_va) x86_crt_set_errno(ctx, error);
    if (secure) x86_mem_write32(ctx, out_va, file_va);
    *out = secure ? (file_va ? 0 : u32(error)) : file_va;
    return 1;
  }
  if (sym_eq(symbol, "_open")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    if (!x86_crt_read_str(ctx, args[0], path, sizeof(path))) { *out = (uint32_t)-1; return 1; }
    int err = 0;
    i32 tmode = 0x8000;
    int host_fd = trt_crt_open_vfs_fd(path, (i32)args[1], (i32)args[2], &tmode, &err);
    if (host_fd < 0) {
      x86_crt_state& st = x86_crt_for(ctx);
      if (st.errno_va) x86_mem_write32(ctx, st.errno_va, (uint32_t)err);
      *out = (uint32_t)-1;
      return 1;
    }
    *out = (uint32_t)x86_crt_alloc_fd(ctx, host_fd, tmode);
    return 1;
  }
  if (sym_eq(symbol, "_fdopen")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = (int)args[0];
    if (x86_crt_host_stream(ctx, fd)) { *out = 0; return 1; }
    if (!x86_crt_read_str(ctx, args[1], buf_a, sizeof(buf_a))) { *out = 0; return 1; }
    int err = 0;
    FILE* stream = trt_crt_fdopen_host(x86_crt_host_fd(ctx, fd), buf_a, &err);
    if (!stream) { *out = 0; return 1; }
    x86_crt_state& st = x86_crt_for(ctx);
    st.crt_host_stream[fd] = stream;
    *out = x86_crt_alloc_iobuf(ctx, fd);
    return 1;
  }
  if (sym_eq(symbol, "fopen_s")) {
    // (FILE** out, path, mode): 0 on success with *out = guest FILE* VA,
    // errno on failure with *out = NULL. The mode string is translated to
    // MSVC open flags (_O_RDONLY 0, _O_WRONLY 1, _O_RDWR 2, _O_APPEND
    // 0x0008, _O_CREAT 0x0100, _O_TRUNC 0x0200, _O_EXCL 0x0400), then the
    // file is opened and wrapped exactly like _open + _fdopen above.
    uint32_t out_va = args[0];
    if (!x86_crt_read_str(ctx, args[1], path, sizeof(path)) ||
        !x86_crt_read_str(ctx, args[2], buf_a, sizeof(buf_a))) {
      if (out_va && x86_span_mapped(ctx, out_va, 4)) x86_mem_write32(ctx, out_va, 0);
      *out = 22;  // EINVAL
      return 1;
    }
    i32 oflags = 0;
    i32 tmode = 0x4000;  // _O_TEXT unless the mode says binary
    const char* mp = buf_a;
    if (mp[0] == 'r') oflags = 0;
    else if (mp[0] == 'w') oflags = 1 | 0x0100 | 0x0200;
    else if (mp[0] == 'a') oflags = 1 | 0x0100 | 0x0008;
    else {
      if (out_va && x86_span_mapped(ctx, out_va, 4)) x86_mem_write32(ctx, out_va, 0);
      *out = 22;  // EINVAL
      return 1;
    }
    for (const char* p = mp + 1; *p; ++p) {
      if (*p == '+') oflags = (oflags & ~3) | 2;
      else if (*p == 'b') tmode = 0x8000;  // _O_BINARY
      else if (*p == 't') tmode = 0x4000;
      else if (*p == 'x') oflags |= 0x0400;
    }
    int err = 0;
    i32 tm = tmode;
    int host_fd = trt_crt_open_vfs_fd(path, oflags, 0666, &tm, &err);
    if (host_fd < 0) {
      if (out_va && x86_span_mapped(ctx, out_va, 4)) x86_mem_write32(ctx, out_va, 0);
      x86_crt_state& st = x86_crt_for(ctx);
      if (st.errno_va) x86_mem_write32(ctx, st.errno_va, (uint32_t)err);
      *out = (uint32_t)(err ? err : 2);  // ENOENT
      return 1;
    }
    FILE* stream = trt_crt_fdopen_host(host_fd, buf_a, &err);
    if (!stream) {
      if (out_va && x86_span_mapped(ctx, out_va, 4)) x86_mem_write32(ctx, out_va, 0);
      *out = (uint32_t)(err ? err : 2);
      return 1;
    }
    int fd = x86_crt_alloc_fd(ctx, host_fd, tm);
    x86_crt_state& st = x86_crt_for(ctx);
    st.crt_host_stream[fd] = stream;
    uint32_t va = x86_crt_alloc_iobuf(ctx, fd);
    if (out_va && x86_span_mapped(ctx, out_va, 4)) x86_mem_write32(ctx, out_va, va);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "_read")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = (int)args[0];
    if (!args[1] || !x86_span_mapped(ctx, args[1], args[2])) { *out = (uint32_t)-1; return 1; }
    int err = 0;
    i32 n = trt_crt_read_host(x86_crt_host_fd(ctx, fd), ctx->mem.base + args[1], args[2], &err);
    if (n < 0) {
      x86_crt_state& st = x86_crt_for(ctx);
      if (st.errno_va) x86_mem_write32(ctx, st.errno_va, (uint32_t)err);
    }
    *out = (uint32_t)n;
    return 1;
  }
  if (sym_eq(symbol, "_lseeki64")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = (int)args[0];
    int64_t off = x86_crt_read_i64(ctx, ctx->regs.esp + 4 + 4);
    int err = 0;
    i64 r = trt_crt_lseeki64_host(x86_crt_host_fd(ctx, fd), off, (i32)args[3], &err);
    if (r < 0) {
      x86_crt_state& st = x86_crt_for(ctx);
      if (st.errno_va) x86_mem_write32(ctx, st.errno_va, (uint32_t)err);
    }
    x86_crt_out64(ctx, out, (uint64_t)r);
    return 1;
  }
  if (sym_eq(symbol, "_fstat64")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = (int)args[0];
    if (!args[1] || !x86_span_mapped(ctx, args[1], sizeof(trt_crt_stat64))) {
      *out = (uint32_t)-1;
      return 1;
    }
    trt_crt_stat64 st64{};
    int err = 0;
    i32 rc = trt_crt_fstat64_host(x86_crt_host_fd(ctx, fd), &st64, &err);
    if (rc != 0) {
      x86_crt_state& st = x86_crt_for(ctx);
      if (st.errno_va) x86_mem_write32(ctx, st.errno_va, (uint32_t)err);
      *out = (uint32_t)-1;
      return 1;
    }
    memcpy(ctx->mem.base + args[1], &st64, sizeof(st64));
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "_filelength")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = (int)args[0];
    int err = 0;
    i32 n = trt_crt_filelength_host(x86_crt_host_fd(ctx, fd), &err);
    if (n < 0) {
      x86_crt_state& st = x86_crt_for(ctx);
      if (st.errno_va) x86_mem_write32(ctx, st.errno_va, (uint32_t)err);
    }
    *out = (uint32_t)n;
    return 1;
  }
  if (sym_eq(symbol, "_fileno")) {
    int fd = x86_crt_iobuf_fd(ctx, args[0]);
    *out = (uint32_t)fd;
    return 1;
  }
  if (sym_eq(symbol, "_get_osfhandle")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = (int)args[0];
    i64 h = trt_crt_osfhandle_host(x86_crt_host_fd(ctx, fd));
    x86_crt_out64(ctx, out, (uint64_t)h);
    return 1;
  }
  if (sym_eq(symbol, "_setmode")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = (int)args[0];
    i32 mode = (i32)args[1];
    x86_crt_state& st = x86_crt_for(ctx);
    i32 old = 0x4000;
    auto it = st.crt_textmode.find(fd);
    if (it != st.crt_textmode.end()) old = it->second;
    if (trt_crt_valid_setmode(mode)) {
      st.crt_textmode[fd] = mode;
      *out = (uint32_t)old;
    } else {
      *out = (uint32_t)-1;
    }
    return 1;
  }
  if (sym_eq(symbol, "_chmod")) {
    if (!x86_crt_read_str(ctx, args[0], path, sizeof(path))) { *out = (uint32_t)-1; return 1; }
    *out = (uint32_t)trt_crt_chmod(path, (i32)args[1]);
    return 1;
  }
  if (sym_eq(symbol, "_mkdir")) {
    if (!x86_crt_read_str(ctx, args[0], path, sizeof(path))) { *out = (uint32_t)-1; return 1; }
    *out = (uint32_t)trt_crt_mkdir(path);
    return 1;
  }
  if (sym_eq(symbol, "fread") || sym_eq(symbol, "fwrite")) {
    const u64 bytes = u64(args[1]) * args[2];
    *out = 0;
    if (!bytes) return 1;
    if (bytes > UINT32_MAX || !x86_nt_span(ctx, args[0], u32(bytes))) {
      x86_crt_set_errno(ctx, EINVAL);
      return 1;
    }
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    FILE* stream = x86_crt_host_stream(ctx, x86_crt_iobuf_fd(ctx, args[3]));
    if (!stream) {
      x86_crt_set_errno(ctx, EBADF);
      return 1;
    }
    void* buffer = ctx->mem.base + args[0];
    *out = u32(sym_eq(symbol, "fread")
        ? fread(buffer, args[1], args[2], stream) : fwrite(buffer, args[1], args[2], stream));
    return 1;
  }
  const bool at_eof = sym_eq(symbol, "feof");
  const bool has_error = sym_eq(symbol, "ferror");
  const bool clear_error = sym_eq(symbol, "clearerr");
  const bool tell = sym_eq(symbol, "ftell");
  const bool seek = sym_eq(symbol, "fseek");
  const bool close_stream = sym_eq(symbol, "fclose");
  if (at_eof || has_error || clear_error || tell || seek || close_stream) {
    x86_crt_state& st = x86_crt_for(ctx);
    std::lock_guard<std::mutex> lock(st.crt_files_mutex);
    const int fd = x86_crt_iobuf_fd(ctx, args[0]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream) {
      x86_crt_set_errno(ctx, EBADF);
      *out = tell || seek || close_stream ? UINT32_MAX : 0;
      return 1;
    }
    if (at_eof) *out = u32(feof(stream));
    else if (has_error) *out = u32(ferror(stream));
    else if (clear_error) {
      clearerr(stream);
      *out = 0;
    } else if (tell) {
      const long offset = ftell(stream);
      *out = UINT32_MAX;
      if (offset < 0) x86_crt_set_errno(ctx, errno);
      else if (u64(offset) > INT32_MAX) x86_crt_set_errno(ctx, ERANGE);
      else *out = u32(offset);
    } else if (seek) {
      const int result = fseek(stream, i32(args[1]), i32(args[2]));
      if (result) x86_crt_set_errno(ctx, errno);
      *out = result ? UINT32_MAX : 0;
    } else if (fd < 3) {
      x86_crt_set_errno(ctx, EBADF);
      *out = UINT32_MAX;
    } else {
      int error = 0;
      const int result = trt_crt_close_host(stream, -1, &error);
      st.crt_host_stream.erase(fd);
      st.crt_host_fd.erase(fd);
      st.crt_textmode.erase(fd);
      x86_mem_write32(ctx, args[0] + kX86IobufFileOff, UINT32_MAX);
      if (error) x86_crt_set_errno(ctx, error);
      *out = u32(result);
    }
    return 1;
  }
  if (sym_eq(symbol, "ferror")) {
    int fd = x86_crt_iobuf_fd(ctx, args[0]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream) { *out = 0; return 1; }
    *out = (uint32_t)ferror(stream);
    return 1;
  }
  if (sym_eq(symbol, "clearerr")) {
    int fd = x86_crt_iobuf_fd(ctx, args[0]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (stream) clearerr(stream);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "ftell")) {
    int fd = x86_crt_iobuf_fd(ctx, args[0]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream) { *out = (uint32_t)-1; return 1; }
    *out = (uint32_t)ftell(stream);
    return 1;
  }
  if (sym_eq(symbol, "fgetc")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = x86_crt_iobuf_fd(ctx, args[0]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream) { *out = (uint32_t)-1; return 1; }
    *out = (uint32_t)fgetc(stream);
    return 1;
  }
  if (sym_eq(symbol, "fgets")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = x86_crt_iobuf_fd(ctx, args[2]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream || !args[0] || !x86_span_mapped(ctx, args[0], args[1])) { *out = 0; return 1; }
    char* r = fgets((char*)(ctx->mem.base + args[0]), (int)args[1], stream);
    *out = r ? args[0] : 0;
    return 1;
  }
  if (sym_eq(symbol, "fflush")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    FILE* stream = args[0] ? x86_crt_host_stream(ctx, x86_crt_iobuf_fd(ctx, args[0])) : nullptr;
    *out = (uint32_t)(args[0] ? (stream ? fflush(stream) : -1) : fflush(nullptr));
    return 1;
  }
  if (sym_eq(symbol, "fputc")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = x86_crt_iobuf_fd(ctx, args[1]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream) { *out = (uint32_t)-1; return 1; }
    *out = (uint32_t)fputc((int)args[0], stream);
    return 1;
  }
  if (sym_eq(symbol, "fputs")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    int fd = x86_crt_iobuf_fd(ctx, args[1]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream || !x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a))) {
      *out = (uint32_t)-1;
      return 1;
    }
    *out = (uint32_t)fputs(buf_a, stream);
    return 1;
  }
  if (sym_eq(symbol, "fwrite")) {
    int fd = x86_crt_iobuf_fd(ctx, args[3]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream || !args[0] || args[1] == 0 || args[2] == 0) { *out = 0; return 1; }
    uint64_t total = (uint64_t)args[1] * (uint64_t)args[2];
    if (total > 0xFFFFFFFFull ||
        !x86_span_mapped(ctx, args[0], (uint32_t)total)) { *out = 0; return 1; }
    *out = (uint32_t)fwrite(ctx->mem.base + args[0], (size_t)args[1],
                            (size_t)args[2], stream);
    return 1;
  }

  // ---- formatted IO (shared trt_crt_format_va / trt_crt_sscanf_va) ----
  if (sym_eq(symbol, "fprintf") || sym_eq(symbol, "vfprintf")) {
    std::lock_guard<std::mutex> lock(x86_crt_for(ctx).crt_files_mutex);
    const bool is_v = sym_eq(symbol, "vfprintf");
    int fd = x86_crt_iobuf_fd(ctx, args[0]);
    FILE* stream = x86_crt_host_stream(ctx, fd);
    if (!stream || !x86_crt_read_str(ctx, args[1], fmt, sizeof(fmt))) { *out = (uint32_t)-1; return 1; }
    uint64_t u64args[32];
    uint32_t va_start = is_v ? args[2] : (ctx->regs.esp + 4 + 2 * 4);
    size_t cnt = x86_crt_expand_va(ctx, fmt, va_start, u64args, 32);
    x86_fmt_reader fr{ctx, u64args, cnt, 0};
    const trt_crt_va_reader rd{&fr, false, &x86_fmt_next_u64,
                               &x86_fmt_next_f64, &x86_fmt_map_cstr,
                               &x86_fmt_map_wstr};
    char tmp[8192];
    i32 n = trt_crt_format_va(tmp, sizeof(tmp), fmt, true, &rd);
    if (n < 0) { *out = (uint32_t)-1; return 1; }
    if ((size_t)n < sizeof(tmp)) {
      *out = (uint32_t)fwrite(tmp, 1, (size_t)n, stream);
      return 1;
    }
    // Output exceeded the stack buffer: re-format into a heap buffer
    // (same pattern as the PE64 crt_fprintf/crt_vfprintf) — never read
    // past tmp. The reader is re-created from the intact u64 array.
    std::unique_ptr<char[]> big(new (std::nothrow) char[(size_t)n + 1]);
    if (!big) { *out = (uint32_t)-1; return 1; }
    x86_fmt_reader fr2{ctx, u64args, cnt, 0};
    const trt_crt_va_reader rd2{&fr2, false, &x86_fmt_next_u64,
                                &x86_fmt_next_f64, &x86_fmt_map_cstr,
                                &x86_fmt_map_wstr};
    if (trt_crt_format_va(big.get(), (size_t)n + 1, fmt, true, &rd2) < 0) {
      *out = (uint32_t)-1;
      return 1;
    }
    *out = (uint32_t)fwrite(big.get(), 1, (size_t)n, stream);
    return 1;
  }
  if (sym_eq(symbol, "_snprintf") || sym_eq(symbol, "_vsnprintf") ||
      sym_eq(symbol, "vsprintf")) {
    const bool is_vs = sym_eq(symbol, "_vsnprintf") || sym_eq(symbol, "vsprintf");
    const bool is_sn = sym_eq(symbol, "_snprintf") || sym_eq(symbol, "_vsnprintf");
    uint32_t dst = args[0];
    uint32_t cap = is_sn ? args[1] : 0;
    uint32_t fmt_va = is_sn ? args[2] : args[1];
    if (!dst || !x86_crt_read_str(ctx, fmt_va, fmt, sizeof(fmt))) { *out = (uint32_t)-1; return 1; }
    uint64_t u64args[32];
    uint32_t va_start =
        is_vs ? (is_sn ? args[3] : args[2]) : (ctx->regs.esp + 4 + 3 * 4);
    size_t cnt = x86_crt_expand_va(ctx, fmt, va_start, u64args, 32);
    x86_fmt_reader fr{ctx, u64args, cnt, 0};
    const trt_crt_va_reader rd{&fr, false, &x86_fmt_next_u64,
                               &x86_fmt_next_f64, &x86_fmt_map_cstr,
                               &x86_fmt_map_wstr};
    // Format into a host buffer, then copy. MS _snprintf/_vsnprintf: -1 when
    // truncated (no NUL terminator), NUL-terminated when it fits. vsprintf
    // has no cap. A formatted output longer than the stack buffer is
    // re-formatted into a heap buffer — never read past tmp.
    char tmp[8192];
    i32 n = trt_crt_format_va(tmp, sizeof(tmp), fmt, true, &rd);
    if (n < 0) { *out = (uint32_t)-1; return 1; }
    const char* text = tmp;
    std::unique_ptr<char[]> big;
    if ((size_t)n >= sizeof(tmp)) {
      big.reset(new (std::nothrow) char[(size_t)n + 1]);
      if (!big) { *out = (uint32_t)-1; return 1; }
      x86_fmt_reader fr2{ctx, u64args, cnt, 0};
      const trt_crt_va_reader rd2{&fr2, false, &x86_fmt_next_u64,
                                  &x86_fmt_next_f64, &x86_fmt_map_cstr,
                                  &x86_fmt_map_wstr};
      if (trt_crt_format_va(big.get(), (size_t)n + 1, fmt, true, &rd2) < 0) {
        *out = (uint32_t)-1;
        return 1;
      }
      text = big.get();
    }
    if (is_sn) {
      if ((size_t)n >= (size_t)cap) {
        // Truncated: MS returns -1 and does NOT NUL-terminate.
        if (cap && x86_span_mapped(ctx, dst, cap))
          memcpy(ctx->mem.base + dst, text, cap);
        *out = (uint32_t)-1;
      } else {
        if (x86_span_mapped(ctx, dst, (uint32_t)n + 1))
          memcpy(ctx->mem.base + dst, text, (size_t)n + 1);
        *out = (uint32_t)n;
      }
    } else {
      if (x86_span_mapped(ctx, dst, (uint32_t)n + 1))
        memcpy(ctx->mem.base + dst, text, (size_t)n + 1);
      *out = (uint32_t)n;
    }
    return 1;
  }
  if (sym_eq(symbol, "_vsnprintf_s")) {
    // (dst, cap, fmt, va): like _vsnprintf, but the secure form — on
    // truncation it returns -1 AND empties the buffer (dst[0] = NUL).
    uint32_t dst = args[0];
    uint32_t cap = args[1];
    uint32_t fmt_va = args[2];
    if (!dst || !cap || !x86_crt_read_str(ctx, fmt_va, fmt, sizeof(fmt))) {
      *out = (uint32_t)-1;
      return 1;
    }
    uint64_t u64args[32];
    uint32_t va_start = args[3];
    size_t cnt = x86_crt_expand_va(ctx, fmt, va_start, u64args, 32);
    x86_fmt_reader fr{ctx, u64args, cnt, 0};
    const trt_crt_va_reader rd{&fr, false, &x86_fmt_next_u64,
                               &x86_fmt_next_f64, &x86_fmt_map_cstr,
                               &x86_fmt_map_wstr};
    char tmp[8192];
    i32 n = trt_crt_format_va(tmp, sizeof(tmp), fmt, true, &rd);
    if (n < 0) { *out = (uint32_t)-1; return 1; }
    const char* text = tmp;
    std::unique_ptr<char[]> big;
    if ((size_t)n >= sizeof(tmp)) {
      big.reset(new (std::nothrow) char[(size_t)n + 1]);
      if (!big) { *out = (uint32_t)-1; return 1; }
      x86_fmt_reader fr2{ctx, u64args, cnt, 0};
      const trt_crt_va_reader rd2{&fr2, false, &x86_fmt_next_u64,
                                  &x86_fmt_next_f64, &x86_fmt_map_cstr,
                                  &x86_fmt_map_wstr};
      if (trt_crt_format_va(big.get(), (size_t)n + 1, fmt, true, &rd2) < 0) {
        *out = (uint32_t)-1;
        return 1;
      }
      text = big.get();
    }
    if ((size_t)n >= (size_t)cap) {
      if (x86_span_mapped(ctx, dst, 1)) ctx->mem.base[dst] = 0;
      *out = (uint32_t)-1;
    } else {
      if (x86_span_mapped(ctx, dst, (uint32_t)n + 1))
        memcpy(ctx->mem.base + dst, text, (size_t)n + 1);
      *out = (uint32_t)n;
    }
    return 1;
  }
  if (sym_eq(symbol, "sscanf")) {
    if (!x86_crt_read_str(ctx, args[0], buf_a, sizeof(buf_a)) ||
        !x86_crt_read_str(ctx, args[1], fmt, sizeof(fmt))) { *out = (uint32_t)-1; return 1; }
    x86_va_cursor cur{ctx, ctx->regs.esp + 4 + 2 * 4};  // after str and fmt
    const trt_crt_scan_reader rd{&cur, &x86_scan_next_out};
    *out = (uint32_t)trt_crt_sscanf_va(buf_a, fmt, false, &rd);
    return 1;
  }

  // localeconv: the bridge's locale is the C locale; return a guest struct
  // (all pointers NULL except decimal_point "."). The guest struct is
  // 10 pointers (40 bytes); we fill it once per context.
  if (sym_eq(symbol, "localeconv")) {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.locale_va) {
      uint32_t dp = x86_guest_alloc(ctx, 2, 1);
      uint32_t lc = x86_guest_alloc(ctx, 40, 1);
      if (dp && lc) {
        memcpy(ctx->mem.base + dp, ".", 2);
        for (uint32_t i = 0; i < 40; i += 4) x86_mem_write32(ctx, lc + i, 0);
        x86_mem_write32(ctx, lc + 0, dp);  // decimal_point
        st.locale_va = lc;
      }
    }
    *out = st.locale_va;
    return 1;
  }

  return 0;
}
