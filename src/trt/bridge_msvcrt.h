// tiramisu/src/trt/bridge_msvcrt.h
// MSVCRT (msvcrt.dll) C-runtime bridge for MinGW / GCC / legacy Win64 PEs.
#ifndef TIRAMISU_BRIDGE_MSVCRT_H
#define TIRAMISU_BRIDGE_MSVCRT_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

int trt_bridge_register_msvcrt(void);
int trt_bridge_register_vcruntime_fallback(void);
int trt_bridge_register_msvcp120(void);
int trt_bridge_register_msvcp90(void);
int trt_bridge_register_msvcp60(void);
int trt_bridge_register_vccorlib110(void);
i64 TRT_GUEST_ABI trt_msvcp_query_perf_counter(void);
i64 TRT_GUEST_ABI trt_msvcp_query_perf_frequency(void);
u32 trt_crt_type_hash32(const char* name);

// Shared CRT types & host primitives used by both PE64 tables
// (bridge_msvcrt.cpp) and the PE32 trap lane (x86_bridge.cpp).
#include <stddef.h>
#include <stdio.h>

struct trt_crt_tm {
  i32 tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};

struct trt_crt_stat64 {
  u32 st_dev;
  u16 st_ino;
  u16 st_mode;
  i16 st_nlink;
  i16 st_uid;
  i16 st_gid;
  u16 _pad1;
  u32 st_rdev;
  u32 _pad2;
  i64 st_size;
  i64 w_atime;
  i64 w_mtime;
  i64 w_ctime;
};

struct trt_crt_va_reader {
  void* user;
  bool ptr_64;
  u64 (*next_u32_or_u64)(void* user, bool is_64);
  u64 (*next_f64_bits)(void* user);
  const char* (*map_cstr)(void* user, u64 ptr_val);
  const u16* (*map_wstr)(void* user, u64 ptr_val);
};

struct trt_crt_scan_reader {
  void* user;
  void* (*next_out_ptr)(void* user, size_t min_bytes, u64* cap_out, bool need_cap);
};

// Shared Wine-ported VFS / fd / stream / time / format / scan core
FILE* trt_crt_open_vfs_stream(const char* path, const char* mode, int* host_fd_out, int* err_out);
int   trt_crt_open_vfs_fd(const char* path, i32 oflags, i32 pmode, i32* textmode_out, int* err_out);
FILE* trt_crt_fdopen_host(int host_fd, const char* mode, int* err_out);
int   trt_crt_close_host(FILE* stream, int host_fd, int* err_out);
i32   trt_crt_read_host(int host_fd, void* buf, u32 cnt, int* err_out);
i32   trt_crt_write_host(int host_fd, const void* buf, u32 cnt, int* err_out);
i64   trt_crt_lseeki64_host(int host_fd, i64 off, i32 origin, int* err_out);
i32   trt_crt_filelength_host(int host_fd, int* err_out);
i32   trt_crt_fstat64_host(int host_fd, trt_crt_stat64* out, int* err_out);
i32   trt_crt_valid_setmode(i32 mode);
i64   trt_crt_osfhandle_host(int host_fd);
i32   trt_crt_localtime64_fill(const i64* secs, trt_crt_tm* out, int* err_out);
i32   trt_crt_gmtime64_fill(const i64* secs, trt_crt_tm* out);
i64   trt_crt_mktime64(trt_crt_tm* tm_in, int* err_out);
i64   trt_crt_mkgmtime64(trt_crt_tm* tm_in, int* err_out);
i32   trt_crt_daylight(void);
i32   trt_crt_format_va(char* out, size_t cap, const char* fmt, bool terminate,
                        const trt_crt_va_reader* rd);
i32   trt_crt_format_secure(char* out, size_t size, size_t count, const char* fmt,
                            const trt_crt_va_reader* rd, i32* error);
i32   trt_crt_copy_secure(char* out, size_t size, const char* source, size_t count,
                          bool truncate);
i32   trt_crt_sscanf_va(const char* str, const char* fmt, bool secure_sizes,
                        const trt_crt_scan_reader* rd);

// Shared scalar / string / ctype / math / CRT implementations
u16 TRT_GUEST_ABI trt_crt_byteswap16(u16 value);
u32 TRT_GUEST_ABI trt_crt_byteswap32(u32 value);
u64 TRT_GUEST_ABI trt_crt_byteswap64(u64 value);
u32 TRT_GUEST_ABI trt_crt_rotl32(u32 value, i32 shift);
u32 TRT_GUEST_ABI trt_crt_rotr32(u32 value, i32 shift);
u64 TRT_GUEST_ABI trt_crt_rotl64(u64 value, i32 shift);
u64 TRT_GUEST_ABI trt_crt_rotr64(u64 value, i32 shift);
i16 TRT_GUEST_ABI trt_msvcp_dtest(const double* value);
i16 TRT_GUEST_ABI trt_msvcp_fdtest(const float* value);
double TRT_GUEST_ABI trt_msvcp_cosh(double value, double scale);
double TRT_GUEST_ABI trt_msvcp_sinh(double value, double scale);
float TRT_GUEST_ABI trt_msvcp_fcosh(float value, float scale);
float TRT_GUEST_ABI trt_msvcp_fsinh(float value, float scale);
i32   trt_crt_errno_get(void);
void  trt_crt_errno_set(i32 err);
i32   trt_crt_timezone(void);
i32   trt_crt_sys_nerr(void);
void* TRT_GUEST_ABI trt_crt_encoded_null(void);
i32   TRT_GUEST_ABI trt_crt_CppXcptFilter(u32 ex, void* ptrs);
i32   TRT_GUEST_ABI trt_crt_C_specific_handler(void* rec, void* frame, void* ctx, void* disp);
u32   TRT_STDCALL trt_CxxFrameHandler3(u64 rec, u64 frame, u64 ctx, u64 disp);
u32   TRT_STDCALL trt_CxxFrameHandler4(u64 rec, u64 frame, u64 ctx, u64 disp);
i32   TRT_GUEST_ABI trt_crt_chmod(const char* p, i32 mode);
i32   TRT_GUEST_ABI trt_crt_mkdir(const char* p);
i64   TRT_GUEST_ABI trt_crt_time64(i64* t);
i32   TRT_GUEST_ABI trt_crt_clock(void);
char* TRT_GUEST_ABI trt_crt_strerror(i32 e);
i32   TRT_GUEST_ABI trt_crt_atoi(const char* s);
double TRT_GUEST_ABI trt_crt_atof(const char* s);
i32   TRT_GUEST_ABI trt_crt_abs(i32 x);
i32   TRT_GUEST_ABI trt_crt_labs(i32 x);
double TRT_GUEST_ABI trt_crt_floor(double x);
double TRT_GUEST_ABI trt_crt_ldexp(double x, i32 e);
i32   TRT_GUEST_ABI trt_crt_ftol_val(double x);
void  TRT_GUEST_ABI trt_crt_srand(u32 s);
i32   TRT_GUEST_ABI trt_crt_rand(void);
void* TRT_GUEST_ABI trt_crt_memchr(const void* s, i32 c, u64 n);
i32   TRT_GUEST_ABI trt_crt_strncmp(const char* a, const char* b, u64 n);
i32   TRT_GUEST_ABI trt_crt_stricmp(const char* a, const char* b);
i32   TRT_GUEST_ABI trt_crt_strnicmp(const char* a, const char* b, u64 n);
char* TRT_GUEST_ABI trt_crt_strrchr(const char* s, i32 c);
char* TRT_GUEST_ABI trt_crt_strncat(char* d, const char* s, u64 n);
i64   TRT_GUEST_ABI trt_crt_strtol(const char* s, char** end, i32 base);
i64   TRT_GUEST_ABI trt_crt_strtoi64(const char* s, char** end, i32 base);
u64   TRT_GUEST_ABI trt_crt_strtoui64(const char* s, char** end, i32 base);
i32   TRT_GUEST_ABI trt_crt_isalpha(i32 c);
i32   TRT_GUEST_ABI trt_crt_isdigit(i32 c);
i32   TRT_GUEST_ABI trt_crt_isgraph(i32 c);
i32   TRT_GUEST_ABI trt_crt_islower(i32 c);
i32   TRT_GUEST_ABI trt_crt_isprint(i32 c);
i32   TRT_GUEST_ABI trt_crt_isspace(i32 c);
i32   TRT_GUEST_ABI trt_crt_isupper(i32 c);
i32   TRT_GUEST_ABI trt_crt_isxdigit(i32 c);
i32   TRT_GUEST_ABI trt_crt_tolower(i32 c);
i32   TRT_GUEST_ABI trt_crt_toupper(i32 c);
const char* trt_crt_lconv_decimal_point(void);
const char* trt_crt_lconv_empty(void);

// ---- Wine-port module 2: msvcp140 shared iostream / locale / MP core ----
// Guest-agnostic environment adapter used by BOTH PE64 (direct 64-bit VAs in
// bridge_msvcrt.cpp) and PE32 (32-bit guest VAs via x86_bridge.cpp).
// One shared implementation per trt_msvcp140_* function; never duplicate logic.
struct trt_msvcp140_env {
  void* user;
  bool is_64;
  u32 ptr_size;
  u32 msvcp_ver;  // 0 or 140 => _MSVCP_VER=140, 120 => _MSVCP_VER=120

  u64  (*read_ptr)(void* user, u64 va);
  void (*write_ptr)(void* user, u64 va, u64 val);
  i32  (*read_i32)(void* user, u64 va);
  void (*write_i32)(void* user, u64 va, i32 val);
  i64  (*read_i64)(void* user, u64 va);
  void (*write_i64)(void* user, u64 va, i64 val);
  u16  (*read_u16)(void* user, u64 va);
  void (*write_u16)(void* user, u64 va, u16 val);
  u8   (*read_u8)(void* user, u64 va);
  void (*write_u8)(void* user, u64 va, u8 val);
  void* (*host_ptr)(void* user, u64 va, size_t bytes);
  u64  (*alloc)(void* user, size_t bytes);
  void (*free_mem)(void* user, u64 va);

  void (*mtx_lock)(void* user, u64 key_va);
  void (*mtx_unlock)(void* user, u64 key_va);
  void (*mtx_destroy)(void* user, u64 key_va);

  // Virtual / callback dispatchers: when a subclass overrode the guest
  // vtable slot, invoke the guest override; otherwise invoke the shared base.
  void (*vcall_sb_lock)(void* user, u64 sb_va);
  void (*vcall_sb_unlock)(void* user, u64 sb_va);
  i32  (*vcall_sb_overflow)(void* user, u64 sb_va, i32 ch);
  i32  (*vcall_sb_pbackfail)(void* user, u64 sb_va, i32 ch);
  i64  (*vcall_sb_showmanyc)(void* user, u64 sb_va);
  i32  (*vcall_sb_underflow)(void* user, u64 sb_va);
  i32  (*vcall_sb_uflow)(void* user, u64 sb_va);
  i64  (*vcall_sb_xsgetn)(void* user, u64 sb_va, u64 dst_va, i64 count);
  i64  (*vcall_sb_xsputn)(void* user, u64 sb_va, u64 src_va, i64 count);
  u64  (*vcall_sb_seekoff)(void* user, u64 sb_va, u64 ret_va, i64 off, i32 way, i32 mode);
  u64  (*vcall_sb_seekpos)(void* user, u64 sb_va, u64 ret_va, u64 pos_va, i32 mode);
  u64  (*vcall_sb_setbuf)(void* user, u64 sb_va, u64 buf_va, i64 count);
  i32  (*vcall_sb_sync)(void* user, u64 sb_va);
  void (*vcall_sb_imbue)(void* user, u64 sb_va, u64 loc_va);
  i32  (*vcall_codecvt_do_in)(void* user, u64 self_va, u64 state_va,
                              u64 from_va, u64 from_end_va, u64 from_next_va,
                              u64 to_va, u64 to_end_va, u64 to_next_va);
  i32  (*vcall_codecvt_do_out)(void* user, u64 self_va, u64 state_va,
                               u64 from_va, u64 from_end_va, u64 from_next_va,
                               u64 to_va, u64 to_end_va, u64 to_next_va);
  void (*vcall_facet_incref)(void* user, u64 facet_va);
  u64  (*vcall_facet_decref)(void* user, u64 facet_va);
  void (*vcall_facet_dtor)(void* user, u64 facet_va);
  void (*call_ios_pfunc)(void* user, u64 fn_va, u64 arg_va);
  void (*throw_failure)(void* user, const char* msg, bool reraise);

  u64 vtable_sb;
  u64 vtable_ios;
  u64 vtable_istream;
  u64 vtable_ostream;
  u64 vtable_iostream;
  u64 vtable_codecvt_base;
  u64 vtable_codecvt_wchar;
  u64 vtable_codecvt_char;
  u64 vtable_locimp;
  u64 vbtable_istream;
  u64 vbtable_ostream;
  u64 vbtable_iostream1;
  u64 vbtable_iostream2;
};

void trt_msvcp140_mp_mul(u64* arr, u64 m0, u64 m1);
void trt_msvcp140_mp_add(u64* arr, u64 val);
void trt_msvcp140_mp_rem(u64* arr, u64 d);
u64  trt_msvcp140_mp_get(const u64* arr);

i32  trt_msvcp140_codecvt_char_in(u64 from_va, u64 from_end_va, u64* from_next_out,
                                  u64 to_va, u64 to_end_va, u64* to_next_out);
i32  trt_msvcp140_codecvt_char_out(u64 from_va, u64 from_end_va, u64* from_next_out,
                                   u64 to_va, u64 to_end_va, u64* to_next_out);
u64  trt_msvcp140_codecvt_char_getcat(const trt_msvcp140_env* env, u64 pfacet_va, u64 loc_va);
void trt_msvcp140_xlength_error_log(const char* msg);

u64  trt_msvcp140_setprecision(const trt_msvcp140_env* env, u64 ret_va, u64 pfunc_va, i64 prec);
void trt_msvcp140_setprecision_apply(const trt_msvcp140_env* env, u64 ios_base_va, i64 prec);

u64  trt_msvcp140_streambuf_ctor(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp140_streambuf_init_empty(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp140_streambuf_init(const trt_msvcp140_env* env, u64 self_va,
                                 u64 gf, u64 gn, u64 gc, u64 pf, u64 pn, u64 pc);
void trt_msvcp140_streambuf_dtor(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp140_streambuf_setp(const trt_msvcp140_env* env, u64 self_va, u64 first, u64 next, u64 last);
void trt_msvcp140_streambuf_setg(const trt_msvcp140_env* env, u64 self_va, u64 first, u64 next, u64 last);
void trt_msvcp140_streambuf_lock(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp140_streambuf_unlock(const trt_msvcp140_env* env, u64 self_va);
i32  trt_msvcp140_streambuf_sputc(const trt_msvcp140_env* env, u64 self_va, i32 ch);
i32  trt_msvcp140_streambuf_sputc_w(const trt_msvcp140_env* env, u64 self_va, u16 ch);
i64  trt_msvcp140_streambuf_sputn(const trt_msvcp140_env* env, u64 self_va, u64 ptr_va, i64 count);
i64  trt_msvcp140_streambuf_xsputn(const trt_msvcp140_env* env, u64 self_va, u64 ptr_va, i64 count);
i64  trt_msvcp140_streambuf_xsgetn(const trt_msvcp140_env* env, u64 self_va, u64 ptr_va, i64 count);
i64  trt_msvcp140_streambuf_xsgetn_w(const trt_msvcp140_env* env, u64 self_va, u64 dst_va, i64 count);
i64  trt_msvcp140_streambuf_xsputn_w(const trt_msvcp140_env* env, u64 self_va, u64 ptr_va, i64 count);
i64  trt_msvcp140_streambuf_sputn_w(const trt_msvcp140_env* env, u64 self_va, u64 ptr_va, i64 count);
i32  trt_msvcp140_streambuf_uflow(const trt_msvcp140_env* env, u64 self_va);
i32  trt_msvcp140_streambuf_uflow_w(const trt_msvcp140_env* env, u64 self_va);
i32  trt_msvcp140_streambuf_pbackfail(const trt_msvcp140_env* env, u64 self_va, i32 ch);
u64  trt_msvcp140_streambuf_seekoff(const trt_msvcp140_env* env, u64 self_va, u64 ret_va, i64 off, i32 way, i32 mode);
u64  trt_msvcp140_streambuf_seekpos(const trt_msvcp140_env* env, u64 self_va, u64 ret_va, u64 pos_va, i32 mode);
u64  trt_msvcp140_streambuf_setbuf(const trt_msvcp140_env* env, u64 self_va, u64 buf_va, i64 count);
i32  trt_msvcp140_streambuf_sync(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp140_streambuf_imbue(const trt_msvcp140_env* env, u64 self_va, u64 loc_va);

u64  trt_msvcp140_basic_ios_ctor(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp140_basic_ios_init(const trt_msvcp140_env* env, u64 self_va, u64 strbuf_va, bool isstd);
void trt_msvcp140_basic_ios_dtor(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp140_basic_ios_clear(const trt_msvcp140_env* env, u64 self_va, i32 state, bool reraise);
void trt_msvcp140_basic_ios_setstate(const trt_msvcp140_env* env, u64 self_va, i32 state, bool reraise);
u64  trt_msvcp140_basic_ios_rdbuf_get(const trt_msvcp140_env* env, u64 self_va);
u64  trt_msvcp140_basic_ios_rdbuf_set(const trt_msvcp140_env* env, u64 self_va, u64 sb_va);
u64  trt_msvcp140_basic_ios_tie_get(const trt_msvcp140_env* env, u64 self_va);
bool trt_msvcp140_ios_base_bad(const trt_msvcp140_env* env, u64 self_va);
i64  trt_msvcp140_basic_istream_gcount(const trt_msvcp140_env* env, u64 self_va);
u64  trt_msvcp140_basic_istream_seekg_fpos(const trt_msvcp140_env* env, u64 self_va, u64 fpos_va);

u64  trt_msvcp140_basic_istream_ctor(const trt_msvcp140_env* env, u64 self_va, u64 strbuf_va,
                                     bool isstd, bool noinit, bool virt_init);
u64  trt_msvcp140_basic_istream_read(const trt_msvcp140_env* env, u64 self_va, u64 dst_va, i64 count);
u64  trt_msvcp140_basic_istream_read_w(const trt_msvcp140_env* env, u64 self_va, u64 dst_va, i64 count);
u64  trt_msvcp140_basic_istream_seekg(const trt_msvcp140_env* env, u64 self_va, i64 off, i32 dir);
u64  trt_msvcp140_basic_istream_tellg(const trt_msvcp140_env* env, u64 self_va, u64 ret_va);

u64  trt_msvcp140_basic_ostream_ctor(const trt_msvcp140_env* env, u64 self_va, u64 strbuf_va,
                                     bool isstd, bool virt_init);
u64  trt_msvcp140_basic_ostream_ctor_uninit(const trt_msvcp140_env* env, u64 self_va, i32 uninit,
                                            bool addstd, bool virt_init);
u64  trt_msvcp140_basic_ostream_flush(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp140_basic_ostream_osfx(const trt_msvcp140_env* env, u64 self_va);
u64  trt_msvcp140_basic_ostream_write(const trt_msvcp140_env* env, u64 self_va, u64 src_va, i64 count);
u64  trt_msvcp140_basic_ostream_write_w(const trt_msvcp140_env* env, u64 self_va, u64 src_va, i64 count);
u64  trt_msvcp140_basic_ostream_print_double(const trt_msvcp140_env* env, u64 self_va, double val);
u64  trt_msvcp140_basic_ostream_w_print_ulonglong(const trt_msvcp140_env* env, u64 self_va, u64 val);
u64  trt_msvcp140_basic_ostream_print_func_ios_base(const trt_msvcp140_env* env, u64 self_va, u64 pfunc_va);
bool trt_msvcp140_fiopen_mode(i32 mode, char out[8]);

u64  trt_msvcp140_basic_iostream_ctor(const trt_msvcp140_env* env, u64 self_va, u64 strbuf_va, bool virt_init);
u64  trt_msvcp140_basic_iostream_ctor_init(const trt_msvcp140_env* env, u64 self_va, u64 strbuf_va,
                                           bool noinit, bool virt_init);

// ---- Wine-port module 3: msvcp120 extensions (shared core) ----------------
i32  trt_msvcp120_uncaught_exception(void);
i32  trt_msvcp120_streambuf_sgetc(const trt_msvcp140_env* env, u64 self_va);
i32  trt_msvcp120_streambuf_sbumpc(const trt_msvcp140_env* env, u64 self_va);
i32  trt_msvcp120_streambuf_snextc(const trt_msvcp140_env* env, u64 self_va);
i64  trt_msvcp120_streambuf_sgetn(const trt_msvcp140_env* env, u64 self_va, u64 dst_va, i64 count);

u8   trt_msvcp120_basic_ios_widen(const trt_msvcp140_env* env, u64 self_va, u8 ch);
void trt_msvcp120_basic_istream_vbase_dtor(const trt_msvcp140_env* env, u64 self_va);
bool trt_msvcp120_basic_istream_ipfx(const trt_msvcp140_env* env, u64 self_va, bool noskip);
i32  trt_msvcp120_basic_istream_get(const trt_msvcp140_env* env, u64 self_va);
u64  trt_msvcp120_basic_istream_read_float(const trt_msvcp140_env* env, u64 self_va, u64 dst_va);
u64  trt_msvcp120_basic_istream_read_double(const trt_msvcp140_env* env, u64 self_va, u64 dst_va);
u64  trt_msvcp120_basic_istream_read_uint(const trt_msvcp140_env* env, u64 self_va, u64 dst_va);
u64  trt_msvcp120_basic_istream_read_ulonglong(const trt_msvcp140_env* env, u64 self_va, u64 dst_va);

u64  trt_msvcp120_basic_ostream_put(const trt_msvcp140_env* env, u64 self_va, u8 ch);
u64  trt_msvcp120_basic_ostream_tellp(const trt_msvcp140_env* env, u64 self_va, u64 ret_va);
u64  trt_msvcp120_basic_ostream_print_ulong(const trt_msvcp140_env* env, u64 self_va, u32 val);
u64  trt_msvcp120_basic_ostream_print_long(const trt_msvcp140_env* env, u64 self_va, i32 val);
u64  trt_msvcp120_basic_ostream_print_int64(const trt_msvcp140_env* env, u64 self_va, i64 val);
u64  trt_msvcp120_basic_ostream_print_streambuf(const trt_msvcp140_env* env, u64 self_va,
                                                u64 src_sb_va);
u64  trt_msvcp120_basic_ostream_print_bool(const trt_msvcp140_env* env, u64 self_va, bool val);
u64  trt_msvcp120_basic_ostream_print_func_ostream(const trt_msvcp140_env* env, u64 self_va, u64 pfunc_va);
void trt_msvcp120_init_std_ostream(const trt_msvcp140_env* env, u64 ostr_va, u64 sb_va,
                                   u64 sb_vtable_va, u64 tie_va, bool unitbuf);

u64  trt_msvcp120_yarn_assign_cstr(const trt_msvcp140_env* env, u64 self_va, u64 str_va);
void trt_msvcp120_locale_facet_incref(const trt_msvcp140_env* env, u64 self_va);
u64  trt_msvcp120_locale_facet_decref(const trt_msvcp140_env* env, u64 self_va);
u64  trt_msvcp120_locimp_new_copy(const trt_msvcp140_env* env, u64 copy_va);
void trt_msvcp120_locimp_dtor(const trt_msvcp140_env* env, u64 self_va);
void trt_msvcp120_locimp_addfac(const trt_msvcp140_env* env, u64 locimp_va, u64 facet_va, u64 id);

u64  trt_msvcp120_codecvt_wchar_ctor(const trt_msvcp140_env* env, u64 self_va, u64 refs);
void trt_msvcp120_codecvt_wchar_dtor(const trt_msvcp140_env* env, u64 self_va);
u64  trt_msvcp120_codecvt_wchar_getcat(const trt_msvcp140_env* env, u64 pfacet_va, u64 loc_va);
i32  trt_msvcp120_codecvt_wchar_do_in(const trt_msvcp140_env* env, u64 self_va, u64 state_va,
                                      u64 from_va, u64 from_end_va, u64 from_next_va,
                                      u64 to_va, u64 to_end_va, u64 to_next_va);
i32  trt_msvcp120_codecvt_wchar_do_out(const trt_msvcp140_env* env, u64 self_va, u64 state_va,
                                       u64 from_va, u64 from_end_va, u64 from_next_va,
                                       u64 to_va, u64 to_end_va, u64 to_next_va);
i32  trt_msvcp120_codecvt_wchar_in(const trt_msvcp140_env* env, u64 self_va, u64 state_va,
                                   u64 from_va, u64 from_end_va, u64 from_next_va,
                                   u64 to_va, u64 to_end_va, u64 to_next_va);
i32  trt_msvcp120_codecvt_wchar_out(const trt_msvcp140_env* env, u64 self_va, u64 state_va,
                                    u64 from_va, u64 from_end_va, u64 from_next_va,
                                    u64 to_va, u64 to_end_va, u64 to_next_va);

// ---- Wine-port module 5: msvcp140 _Cnd_* & _Xtime_diff_to_millis* --------
i32  trt_msvcp140_xtime_diff_to_millis2(i64 t1_sec, i32 t1_nsec, i64 t2_sec, i32 t2_nsec);
i32  trt_msvcp140_xtime_diff_to_millis(const trt_msvcp140_env* env, u64 xt_va);
void trt_msvcp140_pe64_mtx_lock(u64 key_va);
void trt_msvcp140_pe64_mtx_unlock(u64 key_va);
void trt_msvcp140_pe64_mtx_destroy(u64 key_va);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>

// Host-side condvar table keyed by guest _Cnd_t VA (PE64: g_pe64_msvcp_cnd;
// PE32: x86_crt_state::guest_msvcp_cnd). Never writes host pointers into guest memory.
struct trt_msvcp_cnd_table {
  std::mutex guard;
  std::unordered_map<u64, std::shared_ptr<std::condition_variable_any>> map;
};

using trt_msvcp_mtx_finder =
    std::shared_ptr<std::recursive_mutex> (*)(void* user, u64 mtx_va);

void trt_msvcp140_cnd_init_in_situ(const trt_msvcp140_env* env,
                                   trt_msvcp_cnd_table* tbl, u64 cnd_va);
void trt_msvcp140_cnd_destroy_in_situ(trt_msvcp_cnd_table* tbl, u64 cnd_va);
i32 trt_msvcp140_cnd_wait(const trt_msvcp140_env* env,
                          trt_msvcp_cnd_table* tbl,
                          trt_msvcp_mtx_finder find_mtx,
                          u64 cnd_va, u64 mtx_va);
i32 trt_msvcp140_cnd_timedwait(const trt_msvcp140_env* env,
                               trt_msvcp_cnd_table* tbl,
                               trt_msvcp_mtx_finder find_mtx,
                               u64 cnd_va, u64 mtx_va, u64 xt_va);
i32 trt_msvcp140_cnd_signal(trt_msvcp_cnd_table* tbl, u64 cnd_va);
i32 trt_msvcp140_cnd_broadcast(trt_msvcp_cnd_table* tbl, u64 cnd_va);
void trt_msvcp140_cnd_register_at_thread_exit(u64 cnd_va, u64 mtx_va, u64 owned_va);
void trt_msvcp140_cnd_unregister_at_thread_exit(u64 mtx_va);
void trt_msvcp140_cnd_do_broadcast_at_thread_exit(const trt_msvcp140_env* env,
                                                  trt_msvcp_cnd_table* tbl);
#endif

#endif
