// x86_msvcp140.inc — Wine-port PE32 trap-lane msvcp140 iostream/locale/throw.
// Included from src/trt/x86_bridge.cpp alongside x86_crt_fileio.inc; all
// x86_* helpers, x86_crt_state, and trt_msvcp140_* (via bridge_msvcrt.h)
// are in scope. Wine pin: wine-mirror 42c95e676ec8 (Release 12.0-rc1).
//
// Design: x86_dispatch_import refuses 64-bit host CRT/C++ thunks for PE32
// callers, so every PE32 msvcp140 iostream call runs here on 32-bit guest VAs
// via trt_msvcp140_env (ptr_size = 4, guest memory via ctx->mem.base, guest
// alloc via x86_guest_alloc, mutexes shared with _Mtx_* in guest_mtx, C++
// throw via 0xE06D7363 x86_raise_guest_or_halt).

extern "C" u32 trt_pe32_bind_dynamic(const char* module, const char* symbol,
                                     u32 ordinal, void* host_fn);

namespace {

// PE32 MSVC ABI offsets (verified against Wine msvcp90.h / ios.c @ _MSVCP_VER=140
// and matching get_abi_offsets(false) in trt_msvcp140_core.inc).
constexpr uint32_t kX86SbPrbuf = 12u;
constexpr uint32_t kX86SbPwbuf = 16u;
constexpr uint32_t kX86SbPrpos = 28u;
constexpr uint32_t kX86SbPwpos = 32u;
constexpr uint32_t kX86SbPrsize = 44u;
constexpr uint32_t kX86SbPwsize = 48u;
constexpr uint32_t kX86SbLoc = 52u;
constexpr uint32_t kX86IbLoc = 48u;
constexpr uint32_t kX86BiosFillch = 64u;
constexpr uint32_t kX86LocSize = 8u;

u16 pe32_read_u16(void* user, u64 va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (!ctx || !a || !x86_span_mapped(ctx, a, 2u)) return 0;
  return x86_mem_read16(ctx, a);
}
void pe32_write_u16(void* user, u64 va, u16 val) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (ctx && a && x86_span_mapped(ctx, a, 2u))
    x86_mem_write16(ctx, a, val);
}

u64 pe32_read_ptr(void* user, u64 va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (!ctx || !a || !x86_span_mapped(ctx, a, 4u)) return 0;
  return static_cast<u64>(x86_mem_read32(ctx, a));
}
void pe32_write_ptr(void* user, u64 va, u64 val) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (ctx && a && x86_span_mapped(ctx, a, 4u))
    x86_mem_write32(ctx, a, static_cast<uint32_t>(val));
}
i32 pe32_read_i32(void* user, u64 va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (!ctx || !a || !x86_span_mapped(ctx, a, 4u)) return 0;
  return static_cast<i32>(x86_mem_read32(ctx, a));
}
void pe32_write_i32(void* user, u64 va, i32 val) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (ctx && a && x86_span_mapped(ctx, a, 4u))
    x86_mem_write32(ctx, a, static_cast<uint32_t>(val));
}
i64 pe32_read_i64(void* user, u64 va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (!ctx || !a || !x86_span_mapped(ctx, a, 8u)) return 0;
  const uint64_t lo = x86_mem_read32(ctx, a);
  const uint64_t hi = x86_mem_read32(ctx, a + 4u);
  return static_cast<i64>(lo | (hi << 32));
}
void pe32_write_i64(void* user, u64 va, i64 val) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (!ctx || !a || !x86_span_mapped(ctx, a, 8u)) return;
  const uint64_t bits = static_cast<uint64_t>(val);
  x86_mem_write32(ctx, a, static_cast<uint32_t>(bits & 0xffffffffULL));
  x86_mem_write32(ctx, a + 4u, static_cast<uint32_t>(bits >> 32));
}
u8 pe32_read_u8(void* user, u64 va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (!ctx || !a || !x86_span_mapped(ctx, a, 1u)) return 0;
  return x86_mem_read8(ctx, a);
}
void pe32_write_u8(void* user, u64 va, u8 val) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (ctx && a && x86_span_mapped(ctx, a, 1u)) x86_mem_write8(ctx, a, val);
}
void* pe32_host_ptr(void* user, u64 va, size_t bytes) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t a = static_cast<uint32_t>(va);
  if (!ctx || !ctx->mem.base || !a || bytes == 0 || bytes > 0x7fffffffULL) return nullptr;
  if (!x86_span_mapped(ctx, a, static_cast<uint32_t>(bytes))) return nullptr;
  return ctx->mem.base + a;
}
u64 pe32_alloc(void* user, size_t bytes) {
  auto* ctx = static_cast<x86_context*>(user);
  if (!ctx) return 0;
  const uint32_t sz = bytes ? static_cast<uint32_t>(bytes) : 1u;
  return static_cast<u64>(x86_guest_alloc(ctx, sz, 1));
}
void pe32_free(void* user, u64 va) {
  auto* ctx = static_cast<x86_context*>(user);
  if (ctx && va) x86_guest_free(ctx, static_cast<uint32_t>(va));
}

void pe32_mtx_lock(void* user, u64 key_va) {
  auto* ctx = static_cast<x86_context*>(user);
  if (!ctx || !key_va) return;
  x86_crt_state& st = x86_crt_for(ctx);
  std::shared_ptr<std::recursive_mutex> mtx;
  {
    std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
    auto& sp = st.guest_mtx[static_cast<uint32_t>(key_va)];
    if (!sp) sp = std::make_shared<std::recursive_mutex>();
    mtx = sp;
  }
  mtx->lock();
}
void pe32_mtx_unlock(void* user, u64 key_va) {
  auto* ctx = static_cast<x86_context*>(user);
  if (!ctx || !key_va) return;
  x86_crt_state& st = x86_crt_for(ctx);
  std::shared_ptr<std::recursive_mutex> mtx;
  {
    std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
    auto it = st.guest_mtx.find(static_cast<uint32_t>(key_va));
    if (it == st.guest_mtx.end()) return;
    mtx = it->second;
  }
  mtx->unlock();
}
void pe32_mtx_destroy(void* user, u64 key_va) {
  auto* ctx = static_cast<x86_context*>(user);
  if (!ctx || !key_va) return;
  x86_crt_state& st = x86_crt_for(ctx);
  std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
  st.guest_mtx.erase(static_cast<uint32_t>(key_va));
}
std::shared_ptr<std::recursive_mutex> pe32_mtx_find(void* user, u64 key_va) {
  auto* ctx = static_cast<x86_context*>(user);
  if (!ctx || !key_va) return nullptr;
  x86_crt_state& st = x86_crt_for(ctx);
  std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
  auto it = st.guest_mtx.find(static_cast<uint32_t>(key_va));
  return it == st.guest_mtx.end() ? nullptr : it->second;
}

trt_msvcp140_env make_pe32_cnd_env(x86_context* ctx) {
  trt_msvcp140_env env{};
  env.user = ctx;
  env.is_64 = false;
  env.ptr_size = 4;
  env.msvcp_ver = 140u;
  env.write_ptr = &pe32_write_ptr;
  env.read_i32 = &pe32_read_i32;
  env.read_i64 = &pe32_read_i64;
  env.host_ptr = &pe32_host_ptr;
  return env;
}

void pe32_throw_failure(void* user, const char* msg, bool reraise) {
  auto* ctx = static_cast<x86_context*>(user);
  if (!ctx) return;
  char buf[256];
  snprintf(buf, sizeof(buf), "msvcp140(x86): ios_base::failure(%s)",
           reraise ? "reraise" : (msg ? msg : ""));
  if (ctx->log) ctx->log(buf);
  uint32_t params[3] = {0x19930520u, 0u, 0u};
  x86_raise_guest_or_halt(ctx, 0xE06D7363u, 1u, 3u, params, "ios_base::failure");
}

void pe32_call_ios_pfunc(void* user, u64 fn_va, u64 ios_base_va) {
  auto* ctx = static_cast<x86_context*>(user);
  if (!ctx || !fn_va || !ios_base_va || !ctx->seh_sentinel || !ctx->running) return;
  const uint32_t saved_eax = ctx->regs.eax;
  const uint32_t saved_ecx = ctx->regs.ecx;
  const uint32_t saved_edx = ctx->regs.edx;
  uint32_t arg = static_cast<uint32_t>(ios_base_va);
  x86_call_guest(ctx, static_cast<uint32_t>(fn_va), &arg, 1);
  ctx->regs.eax = saved_eax;
  ctx->regs.ecx = saved_ecx;
  ctx->regs.edx = saved_edx;
}

void x86_msvcp140_ensure_tables(x86_context* ctx, x86_crt_state& st) {
  if (st.msvcp_vtable_sb || !ctx || !ctx->mem.base) return;
  static const char* const k_sb_slot_syms[15] = {
      "??_E?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEPAXI@Z",
      "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ",
      "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ",
      "?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z",
      "?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z",
      "?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JXZ",
      "?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",
      "?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",
      "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPAD_J@Z",
      "?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPBD_J@Z",
      "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@_JHH@Z",
      "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@V32@H@Z",
      "?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PAD_J@Z",
      "?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",
      "?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z",
  };
  const uint32_t vt_sb = x86_guest_alloc(ctx, 15u * 4u, 1);
  if (vt_sb) {
    for (size_t i = 0; i < 15; ++i) {
      const uint32_t trap =
          trt_pe32_bind_dynamic("msvcp140.dll", k_sb_slot_syms[i], 0, nullptr);
      st.msvcp_sb_traps[i] = trap;
      x86_mem_write32(ctx, vt_sb + static_cast<uint32_t>(i * 4u), trap);
    }
    st.msvcp_vtable_sb = vt_sb;
  }

  auto make_dtor_vtable = [&](const char* sym) -> uint32_t {
    const uint32_t va = x86_guest_alloc(ctx, 4u, 1);
    if (va) {
      const uint32_t trap = trt_pe32_bind_dynamic("msvcp140.dll", sym, 0, nullptr);
      x86_mem_write32(ctx, va, trap);
    }
    return va;
  };
  st.msvcp_vtable_ios =
      make_dtor_vtable("??_E?$basic_ios@DU?$char_traits@D@std@@@std@@UAEPAXI@Z");
  st.msvcp_vtable_istream =
      make_dtor_vtable("??_E?$basic_istream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z");
  st.msvcp_vtable_ostream =
      make_dtor_vtable("??_E?$basic_ostream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z");
  st.msvcp_vtable_iostream =
      make_dtor_vtable("??_E?$basic_iostream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z");

  auto make_vbtable = [&](int32_t d1) -> uint32_t {
    const uint32_t va = x86_guest_alloc(ctx, 8u, 1);
    if (va) {
      x86_mem_write32(ctx, va, 0u);
      x86_mem_write32(ctx, va + 4u, static_cast<uint32_t>(d1));
    }
    return va;
  };
  // Wine ios.c:408-450 @ _MSVCP_VER=140 (32-bit basic_ostream=8, istream=24, iostream=32/16).
  st.msvcp_vbtable_istream = make_vbtable(24);
  st.msvcp_vbtable_ostream = make_vbtable(8);
  st.msvcp_vbtable_iostream1 = make_vbtable(32);
  st.msvcp_vbtable_iostream2 = make_vbtable(16);
  st.msvcp_setprec_trap =
      trt_pe32_bind_dynamic("msvcp140.dll", "__tiramisu_setprecision_apply", 0, nullptr);

  // Module 3 (msvcp120) vtables + cout/cerr host-stream vtables
  auto alloc_vtable = [&](const char* mod, const char* const* syms, size_t count) -> uint32_t {
    const uint32_t va = x86_guest_alloc(ctx, static_cast<uint32_t>(count * 4u), 1);
    if (va) {
      for (size_t i = 0; i < count; ++i) {
        const uint32_t trap = trt_pe32_bind_dynamic(mod, syms[i], 0, nullptr);
        x86_mem_write32(ctx, va + static_cast<uint32_t>(i * 4u), trap);
      }
    }
    return va;
  };
  static const char* const k_locimp_syms[3] = {
      "??_E_Locimp@locale@std@@MAEPAXI@Z",
      "?_Incref@facet@locale@std@@UAEXXZ",
      "?_Decref@facet@locale@std@@UAEPAV123@XZ",
  };
  static const char* const k_codecvt_base_syms[6] = {
      "??_Ecodecvt_base@std@@MAEPAXI@Z",
      "?_Incref@facet@locale@std@@UAEXXZ",
      "?_Decref@facet@locale@std@@UAEPAV123@XZ",
      "?do_always_noconv@codecvt_base@std@@MBE_NXZ",
      "?do_max_length@codecvt_base@std@@MBEHXZ",
      "?do_encoding@codecvt_base@std@@MBEHXZ",
  };
  static const char* const k_codecvt_wchar_syms[10] = {
      "??_E?$codecvt@_WDH@std@@MAEPAXI@Z",
      "?_Incref@facet@locale@std@@UAEXXZ",
      "?_Decref@facet@locale@std@@UAEPAV123@XZ",
      "?do_always_noconv@?$codecvt@_WDH@std@@MBE_NXZ",
      "?do_max_length@?$codecvt@_WDH@std@@MBEHXZ",
      "?do_encoding@?$codecvt@_WDH@std@@MBEHXZ",
      "?do_in@?$codecvt@_WDH@std@@MBEHAAHPBD1AAPBDPA_W3AAPA_W@Z",
      "?do_out@?$codecvt@_WDH@std@@MBEHAAHPB_W1AAPB_WPAD3AAPAD@Z",
      "?do_unshift@?$codecvt@_WDH@std@@MBEHAAHPAD1AAPAD@Z",
      "?do_length@?$codecvt@_WDH@std@@MBEHAAHPBD1I@Z",
  };
  st.msvcp120_vtable_locimp = alloc_vtable("msvcp120.dll", k_locimp_syms, 3);
  st.msvcp120_vtable_codecvt_base = alloc_vtable("msvcp120.dll", k_codecvt_base_syms, 6);
  st.msvcp120_vtable_codecvt_wchar = alloc_vtable("msvcp120.dll", k_codecvt_wchar_syms, 10);

  auto make_std_sb_vtable = [&](const char* ov_sym, const char* xs_sym, const char* sy_sym) -> uint32_t {
    const uint32_t va = x86_guest_alloc(ctx, 15u * 4u, 1);
    if (va && st.msvcp_vtable_sb) {
      memcpy(ctx->mem.base + va, ctx->mem.base + st.msvcp_vtable_sb, 15u * 4u);
      x86_mem_write32(ctx, va + 3u * 4u, trt_pe32_bind_dynamic("msvcp120.dll", ov_sym, 0, nullptr));
      x86_mem_write32(ctx, va + 9u * 4u, trt_pe32_bind_dynamic("msvcp120.dll", xs_sym, 0, nullptr));
      x86_mem_write32(ctx, va + 13u * 4u, trt_pe32_bind_dynamic("msvcp120.dll", sy_sym, 0, nullptr));
    }
    return va;
  };
  st.msvcp120_vtable_cout_sb = make_std_sb_vtable(
      "__tiramisu_stdout_overflow", "__tiramisu_stdout_xsputn", "__tiramisu_stdout_sync");
  st.msvcp120_vtable_cerr_sb = make_std_sb_vtable(
      "__tiramisu_stderr_overflow", "__tiramisu_stderr_xsputn", "__tiramisu_stderr_sync");
}

trt_msvcp140_env make_pe32_msvcp_env(x86_context* ctx, u32 ver = 140);

void x86_msvcp120_ensure_data(x86_context* ctx, x86_crt_state& st) {
  if (!ctx || !ctx->mem.base) return;
  x86_msvcp140_ensure_tables(ctx, st);
  if (st.msvcp120_cout_va) return;

  st.msvcp120_cout_sb_va = x86_guest_alloc(ctx, 64u, 1);
  st.msvcp120_cerr_sb_va = x86_guest_alloc(ctx, 64u, 1);
  st.msvcp120_cout_va = x86_guest_alloc(ctx, 96u, 1);
  st.msvcp120_cerr_va = x86_guest_alloc(ctx, 96u, 1);
  st.msvcp120_codecvt_wchar_id_va = x86_guest_alloc(ctx, 4u, 1);
  st.msvcp120_finf_va = x86_guest_alloc(ctx, 4u, 1);
  st.msvcp120_fnan_va = x86_guest_alloc(ctx, 4u, 1);
  st.msvcp120_inf_va = x86_guest_alloc(ctx, 8u, 1);
  st.msvcp120_nan_va = x86_guest_alloc(ctx, 8u, 1);

  if (st.msvcp120_finf_va) x86_mem_write32(ctx, st.msvcp120_finf_va, 0x7f800000u);
  if (st.msvcp120_fnan_va) x86_mem_write32(ctx, st.msvcp120_fnan_va, 0x7fc00000u);
  if (st.msvcp120_inf_va) {
    x86_mem_write32(ctx, st.msvcp120_inf_va, 0u);
    x86_mem_write32(ctx, st.msvcp120_inf_va + 4u, 0x7ff00000u);
  }
  if (st.msvcp120_nan_va) {
    x86_mem_write32(ctx, st.msvcp120_nan_va, 0u);
    x86_mem_write32(ctx, st.msvcp120_nan_va + 4u, 0x7ff80000u);
  }

  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, 120u);
  if (st.msvcp120_cout_va && st.msvcp120_cout_sb_va) {
    trt_msvcp120_init_std_ostream(&env, st.msvcp120_cout_va, st.msvcp120_cout_sb_va,
                                  st.msvcp120_vtable_cout_sb, 0, false);
  }
  if (st.msvcp120_cerr_va && st.msvcp120_cerr_sb_va) {
    trt_msvcp120_init_std_ostream(&env, st.msvcp120_cerr_va, st.msvcp120_cerr_sb_va,
                                  st.msvcp120_vtable_cerr_sb, st.msvcp120_cout_va, true);
  }
}

uint32_t pe32_sb_override_slot(x86_context* ctx, uint32_t sb_va, size_t slot_idx) {
  if (!ctx || !sb_va || !x86_span_mapped(ctx, sb_va, 4u)) return 0;
  x86_crt_state& st = x86_crt_for(ctx);
  const uint32_t vptr = x86_mem_read32(ctx, sb_va);
  if (!vptr || vptr == st.msvcp_vtable_sb) return 0;
  const uint32_t slot_addr = vptr + static_cast<uint32_t>(slot_idx * 4u);
  if (!x86_span_mapped(ctx, slot_addr, 4u)) return 0;
  const uint32_t slot_va = x86_mem_read32(ctx, slot_addr);
  if (!slot_va || slot_va == st.msvcp_sb_traps[slot_idx]) return 0;
  if (!ctx->seh_sentinel || !ctx->running) return 0;
  if (!trt_pe32_is_trap(slot_va) && !x86_span_mapped(ctx, slot_va, 1u)) return 0;
  return slot_va;
}

uint64_t pe32_call_thiscall(x86_context* ctx, uint32_t fn_va, uint32_t self_va,
                            const uint32_t* args, int nargs) {
  const uint32_t saved_eax = ctx->regs.eax;
  const uint32_t saved_ecx = ctx->regs.ecx;
  const uint32_t saved_edx = ctx->regs.edx;
  ctx->regs.ecx = self_va;
  const uint32_t lo = x86_call_guest(ctx, fn_va, args, nargs);
  const uint32_t hi = ctx->regs.edx;
  ctx->regs.eax = saved_eax;
  ctx->regs.ecx = saved_ecx;
  ctx->regs.edx = saved_edx;
  return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
}

void pe32_vcall_sb_lock(void* user, u64 sb_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 1)) {
    pe32_call_thiscall(ctx, fn, sb, nullptr, 0);
    return;
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  trt_msvcp140_streambuf_lock(&env, sb_va);
}
void pe32_vcall_sb_unlock(void* user, u64 sb_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 2)) {
    pe32_call_thiscall(ctx, fn, sb, nullptr, 0);
    return;
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  trt_msvcp140_streambuf_unlock(&env, sb_va);
}
i32 pe32_emit_host_char(FILE* fp, i32 ch) {
  if (ch != EOF) fputc(ch & 0xff, fp);
  return ch & 0xff;
}
i64 pe32_emit_host_span(x86_context* ctx, FILE* fp, uint32_t src_va, i64 count) {
  if (!ctx || !src_va || count <= 0 || !x86_span_mapped(ctx, src_va, static_cast<uint32_t>(count)))
    return 0;
  return static_cast<i64>(fwrite(ctx->mem.base + src_va, 1, static_cast<size_t>(count), fp));
}

i32 pe32_vcall_sb_overflow(void* user, u64 sb_va, i32 ch) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (ctx && sb && x86_span_mapped(ctx, sb, 4u)) {
    const x86_crt_state& st = x86_crt_for(ctx);
    const uint32_t vptr = x86_mem_read32(ctx, sb);
    if (vptr && vptr == st.msvcp120_vtable_cout_sb) return pe32_emit_host_char(stdout, ch);
    if (vptr && vptr == st.msvcp120_vtable_cerr_sb) return pe32_emit_host_char(stderr, ch);
  }
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 3)) {
    const uint32_t a = static_cast<uint32_t>(ch);
    return static_cast<i32>(static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, sb, &a, 1)));
  }
  return -1;
}
i32 pe32_vcall_sb_pbackfail(void* user, u64 sb_va, i32 ch) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 4)) {
    const uint32_t a = static_cast<uint32_t>(ch);
    return static_cast<i32>(static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, sb, &a, 1)));
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  return trt_msvcp140_streambuf_pbackfail(&env, sb_va, ch);
}
i64 pe32_vcall_sb_showmanyc(void* user, u64 sb_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 5)) {
    return static_cast<i64>(pe32_call_thiscall(ctx, fn, sb, nullptr, 0));
  }
  return 0;
}
i32 pe32_vcall_sb_underflow(void* user, u64 sb_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 6)) {
    return static_cast<i32>(static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, sb, nullptr, 0)));
  }
  return -1;
}
i32 pe32_vcall_sb_uflow(void* user, u64 sb_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 7)) {
    return static_cast<i32>(static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, sb, nullptr, 0)));
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  return trt_msvcp140_streambuf_uflow(&env, sb_va);
}
i64 pe32_vcall_sb_xsgetn(void* user, u64 sb_va, u64 dst_va, i64 count) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 8)) {
    const uint64_t c = static_cast<uint64_t>(count);
    const uint32_t a[3] = {static_cast<uint32_t>(dst_va),
                           static_cast<uint32_t>(c & 0xffffffffULL),
                           static_cast<uint32_t>(c >> 32)};
    return static_cast<i64>(pe32_call_thiscall(ctx, fn, sb, a, 3));
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  return trt_msvcp140_streambuf_xsgetn(&env, sb_va, dst_va, count);
}
i64 pe32_vcall_sb_xsputn(void* user, u64 sb_va, u64 src_va, i64 count) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (ctx && sb && x86_span_mapped(ctx, sb, 4u)) {
    const x86_crt_state& st = x86_crt_for(ctx);
    const uint32_t vptr = x86_mem_read32(ctx, sb);
    if (vptr && vptr == st.msvcp120_vtable_cout_sb)
      return pe32_emit_host_span(ctx, stdout, static_cast<uint32_t>(src_va), count);
    if (vptr && vptr == st.msvcp120_vtable_cerr_sb)
      return pe32_emit_host_span(ctx, stderr, static_cast<uint32_t>(src_va), count);
  }
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 9)) {
    const uint64_t c = static_cast<uint64_t>(count);
    const uint32_t a[3] = {static_cast<uint32_t>(src_va),
                           static_cast<uint32_t>(c & 0xffffffffULL),
                           static_cast<uint32_t>(c >> 32)};
    return static_cast<i64>(pe32_call_thiscall(ctx, fn, sb, a, 3));
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  return trt_msvcp140_streambuf_xsputn(&env, sb_va, src_va, count);
}
u64 pe32_vcall_sb_seekoff(void* user, u64 sb_va, u64 ret_va, i64 off, i32 way, i32 mode) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 10)) {
    const uint64_t o = static_cast<uint64_t>(off);
    const uint32_t a[5] = {static_cast<uint32_t>(ret_va),
                           static_cast<uint32_t>(o & 0xffffffffULL),
                           static_cast<uint32_t>(o >> 32),
                           static_cast<uint32_t>(way),
                           static_cast<uint32_t>(mode)};
    return static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, sb, a, 5));
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  return trt_msvcp140_streambuf_seekoff(&env, sb_va, ret_va, off, way, mode);
}
u64 pe32_vcall_sb_seekpos(void* user, u64 sb_va, u64 ret_va, u64 pos_va, i32 mode) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 11)) {
    uint32_t a[8] = {0};
    a[0] = static_cast<uint32_t>(ret_va);
    if (pos_va && x86_span_mapped(ctx, static_cast<uint32_t>(pos_va), 24u)) {
      for (int i = 0; i < 6; ++i)
        a[1 + i] = x86_mem_read32(ctx, static_cast<uint32_t>(pos_va) + static_cast<uint32_t>(i * 4));
    }
    a[7] = static_cast<uint32_t>(mode);
    return static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, sb, a, 8));
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  return trt_msvcp140_streambuf_seekpos(&env, sb_va, ret_va, pos_va, mode);
}
u64 pe32_vcall_sb_setbuf(void* user, u64 sb_va, u64 buf_va, i64 count) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 12)) {
    const uint64_t c = static_cast<uint64_t>(count);
    const uint32_t a[3] = {static_cast<uint32_t>(buf_va),
                           static_cast<uint32_t>(c & 0xffffffffULL),
                           static_cast<uint32_t>(c >> 32)};
    return static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, sb, a, 3));
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  return trt_msvcp140_streambuf_setbuf(&env, sb_va, buf_va, count);
}
i32 pe32_vcall_sb_sync(void* user, u64 sb_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (ctx && sb && x86_span_mapped(ctx, sb, 4u)) {
    const x86_crt_state& st = x86_crt_for(ctx);
    const uint32_t vptr = x86_mem_read32(ctx, sb);
    if (vptr && vptr == st.msvcp120_vtable_cout_sb) return fflush(stdout) == 0 ? 0 : -1;
    if (vptr && vptr == st.msvcp120_vtable_cerr_sb) return fflush(stderr) == 0 ? 0 : -1;
  }
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 13)) {
    return static_cast<i32>(static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, sb, nullptr, 0)));
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  return trt_msvcp140_streambuf_sync(&env, sb_va);
}
void pe32_vcall_sb_imbue(void* user, u64 sb_va, u64 loc_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t sb = static_cast<uint32_t>(sb_va);
  if (const uint32_t fn = pe32_sb_override_slot(ctx, sb, 14)) {
    const uint32_t a = static_cast<uint32_t>(loc_va);
    pe32_call_thiscall(ctx, fn, sb, &a, 1);
    return;
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
  trt_msvcp140_streambuf_imbue(&env, sb_va, loc_va);
}

i32 pe32_vcall_codecvt_do_in(void* user, u64 self_va, u64 state_va, u64 from_va, u64 from_end_va,
                             u64 from_next_va, u64 to_va, u64 to_end_va, u64 to_next_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t self = static_cast<uint32_t>(self_va);
  if (ctx && self && ctx->seh_sentinel && ctx->running && x86_span_mapped(ctx, self, 4u)) {
    const x86_crt_state& st = x86_crt_for(ctx);
    const uint32_t vptr = x86_mem_read32(ctx, self);
    if (vptr && vptr != st.msvcp120_vtable_codecvt_wchar &&
        x86_span_mapped(ctx, vptr + 6u * 4u, 4u)) {
      const uint32_t fn = x86_mem_read32(ctx, vptr + 6u * 4u);
      if (fn && (trt_pe32_is_trap(fn) || x86_span_mapped(ctx, fn, 1u))) {
        const uint32_t a[7] = {
            static_cast<uint32_t>(state_va),     static_cast<uint32_t>(from_va),
            static_cast<uint32_t>(from_end_va),  static_cast<uint32_t>(from_next_va),
            static_cast<uint32_t>(to_va),        static_cast<uint32_t>(to_end_va),
            static_cast<uint32_t>(to_next_va),
        };
        return static_cast<i32>(static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, self, a, 7)));
      }
    }
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, 120u);
  return trt_msvcp120_codecvt_wchar_do_in(&env, self_va, state_va, from_va, from_end_va,
                                          from_next_va, to_va, to_end_va, to_next_va);
}

i32 pe32_vcall_codecvt_do_out(void* user, u64 self_va, u64 state_va, u64 from_va, u64 from_end_va,
                              u64 from_next_va, u64 to_va, u64 to_end_va, u64 to_next_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t self = static_cast<uint32_t>(self_va);
  if (ctx && self && ctx->seh_sentinel && ctx->running && x86_span_mapped(ctx, self, 4u)) {
    const x86_crt_state& st = x86_crt_for(ctx);
    const uint32_t vptr = x86_mem_read32(ctx, self);
    if (vptr && vptr != st.msvcp120_vtable_codecvt_wchar &&
        x86_span_mapped(ctx, vptr + 7u * 4u, 4u)) {
      const uint32_t fn = x86_mem_read32(ctx, vptr + 7u * 4u);
      if (fn && (trt_pe32_is_trap(fn) || x86_span_mapped(ctx, fn, 1u))) {
        const uint32_t a[7] = {
            static_cast<uint32_t>(state_va),     static_cast<uint32_t>(from_va),
            static_cast<uint32_t>(from_end_va),  static_cast<uint32_t>(from_next_va),
            static_cast<uint32_t>(to_va),        static_cast<uint32_t>(to_end_va),
            static_cast<uint32_t>(to_next_va),
        };
        return static_cast<i32>(static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, self, a, 7)));
      }
    }
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, 120u);
  return trt_msvcp120_codecvt_wchar_do_out(&env, self_va, state_va, from_va, from_end_va,
                                           from_next_va, to_va, to_end_va, to_next_va);
}

void pe32_vcall_facet_incref(void* user, u64 facet_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t f = static_cast<uint32_t>(facet_va);
  if (ctx && f && ctx->seh_sentinel && ctx->running && x86_span_mapped(ctx, f, 4u)) {
    const x86_crt_state& st = x86_crt_for(ctx);
    const uint32_t vptr = x86_mem_read32(ctx, f);
    if (vptr && vptr != st.msvcp120_vtable_locimp && vptr != st.msvcp120_vtable_codecvt_wchar &&
        vptr != st.msvcp120_vtable_codecvt_base && x86_span_mapped(ctx, vptr + 4u, 4u)) {
      const uint32_t fn = x86_mem_read32(ctx, vptr + 4u);
      if (fn && (trt_pe32_is_trap(fn) || x86_span_mapped(ctx, fn, 1u))) {
        pe32_call_thiscall(ctx, fn, f, nullptr, 0);
        return;
      }
    }
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, 120u);
  trt_msvcp120_locale_facet_incref(&env, facet_va);
}

u64 pe32_vcall_facet_decref(void* user, u64 facet_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t f = static_cast<uint32_t>(facet_va);
  if (ctx && f && ctx->seh_sentinel && ctx->running && x86_span_mapped(ctx, f, 4u)) {
    const x86_crt_state& st = x86_crt_for(ctx);
    const uint32_t vptr = x86_mem_read32(ctx, f);
    if (vptr && vptr != st.msvcp120_vtable_locimp && vptr != st.msvcp120_vtable_codecvt_wchar &&
        vptr != st.msvcp120_vtable_codecvt_base && x86_span_mapped(ctx, vptr + 8u, 4u)) {
      const uint32_t fn = x86_mem_read32(ctx, vptr + 8u);
      if (fn && (trt_pe32_is_trap(fn) || x86_span_mapped(ctx, fn, 1u))) {
        return static_cast<uint32_t>(pe32_call_thiscall(ctx, fn, f, nullptr, 0));
      }
    }
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, 120u);
  return trt_msvcp120_locale_facet_decref(&env, facet_va);
}

void pe32_vcall_facet_dtor(void* user, u64 facet_va) {
  auto* ctx = static_cast<x86_context*>(user);
  const uint32_t f = static_cast<uint32_t>(facet_va);
  if (ctx && f && ctx->seh_sentinel && ctx->running && x86_span_mapped(ctx, f, 4u)) {
    const uint32_t vptr = x86_mem_read32(ctx, f);
    if (vptr && x86_span_mapped(ctx, vptr, 4u)) {
      const uint32_t fn = x86_mem_read32(ctx, vptr);
      if (fn && (trt_pe32_is_trap(fn) || x86_span_mapped(ctx, fn, 1u))) {
        const uint32_t fl = 1u;
        pe32_call_thiscall(ctx, fn, f, &fl, 1);
        return;
      }
    }
  }
  const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, 120u);
  if (ctx && f && x86_span_mapped(ctx, f, 4u)) {
    const x86_crt_state& st = x86_crt_for(ctx);
    const uint32_t vptr = x86_mem_read32(ctx, f);
    if (vptr == st.msvcp120_vtable_locimp) trt_msvcp120_locimp_dtor(&env, facet_va);
    else if (vptr == st.msvcp120_vtable_codecvt_wchar) trt_msvcp120_codecvt_wchar_dtor(&env, facet_va);
  }
  if (ctx && f) x86_guest_free(ctx, f);
}

trt_msvcp140_env make_pe32_msvcp_env(x86_context* ctx, u32 ver) {
  x86_crt_state& st = x86_crt_for(ctx);
  x86_msvcp140_ensure_tables(ctx, st);
  trt_msvcp140_env env{};
  env.user = ctx;
  env.is_64 = false;
  env.ptr_size = 4;
  env.msvcp_ver = ver;
  env.read_ptr = &pe32_read_ptr;
  env.write_ptr = &pe32_write_ptr;
  env.read_i32 = &pe32_read_i32;
  env.write_i32 = &pe32_write_i32;
  env.read_i64 = &pe32_read_i64;
  env.write_i64 = &pe32_write_i64;
  env.read_u16 = &pe32_read_u16;
  env.write_u16 = &pe32_write_u16;
  env.read_u8 = &pe32_read_u8;
  env.write_u8 = &pe32_write_u8;
  env.host_ptr = &pe32_host_ptr;
  env.alloc = &pe32_alloc;
  env.free_mem = &pe32_free;
  env.mtx_lock = &pe32_mtx_lock;
  env.mtx_unlock = &pe32_mtx_unlock;
  env.mtx_destroy = &pe32_mtx_destroy;
  env.vcall_sb_lock = &pe32_vcall_sb_lock;
  env.vcall_sb_unlock = &pe32_vcall_sb_unlock;
  env.vcall_sb_overflow = &pe32_vcall_sb_overflow;
  env.vcall_sb_pbackfail = &pe32_vcall_sb_pbackfail;
  env.vcall_sb_showmanyc = &pe32_vcall_sb_showmanyc;
  env.vcall_sb_underflow = &pe32_vcall_sb_underflow;
  env.vcall_sb_uflow = &pe32_vcall_sb_uflow;
  env.vcall_sb_xsgetn = &pe32_vcall_sb_xsgetn;
  env.vcall_sb_xsputn = &pe32_vcall_sb_xsputn;
  env.vcall_sb_seekoff = &pe32_vcall_sb_seekoff;
  env.vcall_sb_seekpos = &pe32_vcall_sb_seekpos;
  env.vcall_sb_setbuf = &pe32_vcall_sb_setbuf;
  env.vcall_sb_sync = &pe32_vcall_sb_sync;
  env.vcall_sb_imbue = &pe32_vcall_sb_imbue;
  env.vcall_codecvt_do_in = &pe32_vcall_codecvt_do_in;
  env.vcall_codecvt_do_out = &pe32_vcall_codecvt_do_out;
  env.vcall_facet_incref = &pe32_vcall_facet_incref;
  env.vcall_facet_decref = &pe32_vcall_facet_decref;
  env.vcall_facet_dtor = &pe32_vcall_facet_dtor;
  env.call_ios_pfunc = &pe32_call_ios_pfunc;
  env.throw_failure = &pe32_throw_failure;
  env.vtable_sb = st.msvcp_vtable_sb;
  env.vtable_ios = st.msvcp_vtable_ios;
  env.vtable_istream = st.msvcp_vtable_istream;
  env.vtable_ostream = st.msvcp_vtable_ostream;
  env.vtable_iostream = st.msvcp_vtable_iostream;
  env.vtable_codecvt_base = st.msvcp120_vtable_codecvt_base;
  env.vtable_codecvt_wchar = st.msvcp120_vtable_codecvt_wchar;
  env.vtable_locimp = st.msvcp120_vtable_locimp;
  env.vbtable_istream = st.msvcp_vbtable_istream;
  env.vbtable_ostream = st.msvcp_vbtable_ostream;
  env.vbtable_iostream1 = st.msvcp_vbtable_iostream1;
  env.vbtable_iostream2 = st.msvcp_vbtable_iostream2;
  return env;
}

inline i64 pe32_i64_arg(uint32_t lo, uint32_t hi) {
  return static_cast<i64>(static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32));
}

inline void pe32_ret_i64(x86_context* ctx, uint32_t* out, i64 v) {
  const uint64_t bits = static_cast<uint64_t>(v);
  ctx->regs.edx = static_cast<uint32_t>(bits >> 32);
  *out = static_cast<uint32_t>(bits & 0xffffffffULL);
}

i64 pe32_sb_gnavail(x86_context* ctx, uint32_t sb_va) {
  const uint32_t prpos = static_cast<uint32_t>(pe32_read_ptr(ctx, sb_va + kX86SbPrpos));
  if (!prpos || !pe32_read_ptr(ctx, prpos)) return 0;
  const uint32_t prsize = static_cast<uint32_t>(pe32_read_ptr(ctx, sb_va + kX86SbPrsize));
  return prsize ? static_cast<i64>(pe32_read_i32(ctx, prsize)) : 0;
}

i64 pe32_sb_pnavail(x86_context* ctx, uint32_t sb_va) {
  const uint32_t pwpos = static_cast<uint32_t>(pe32_read_ptr(ctx, sb_va + kX86SbPwpos));
  if (!pwpos || !pe32_read_ptr(ctx, pwpos)) return 0;
  const uint32_t pwsize = static_cast<uint32_t>(pe32_read_ptr(ctx, sb_va + kX86SbPwsize));
  return pwsize ? static_cast<i64>(pe32_read_i32(ctx, pwsize)) : 0;
}

void pe32_sb_gbump(x86_context* ctx, uint32_t sb_va, i32 delta) {
  const uint32_t prpos = static_cast<uint32_t>(pe32_read_ptr(ctx, sb_va + kX86SbPrpos));
  const uint32_t prsize = static_cast<uint32_t>(pe32_read_ptr(ctx, sb_va + kX86SbPrsize));
  if (!prpos || !prsize) return;
  pe32_write_ptr(ctx, prpos, pe32_read_ptr(ctx, prpos) + static_cast<u64>(static_cast<i64>(delta)));
  pe32_write_i32(ctx, prsize, pe32_read_i32(ctx, prsize) - delta);
}

void pe32_sb_pbump(x86_context* ctx, uint32_t sb_va, i32 delta) {
  const uint32_t pwpos = static_cast<uint32_t>(pe32_read_ptr(ctx, sb_va + kX86SbPwpos));
  const uint32_t pwsize = static_cast<uint32_t>(pe32_read_ptr(ctx, sb_va + kX86SbPwsize));
  if (!pwpos || !pwsize) return;
  pe32_write_ptr(ctx, pwpos, pe32_read_ptr(ctx, pwpos) + static_cast<u64>(static_cast<i64>(delta)));
  pe32_write_i32(ctx, pwsize, pe32_read_i32(ctx, pwsize) - delta);
}

}  // namespace

static uint32_t x86_resolve_msvcp_data_export(x86_context* ctx, const char* module,
                                              const char* symbol) {
  if (!ctx || !ctx->mem.base || !module || !symbol) return 0;
  // Run 422: the VS2005/2008/2010 basic_string npos is a static DATA export
  // (`...@2IB`). GHWT_Definitive (PE32) imports the wchar_t one; a trap
  // lane cannot answer a data read, so the IAT gets the address of one guest
  // cell holding 0xFFFFFFFF. The char and wchar_t npos share that cell (the
  // value is the same, type precision included: unsigned int).
  const bool is_80_family = strncasecmp(module, "msvcp80", 7) == 0 ||
                            strncasecmp(module, "msvcp90", 7) == 0 ||
                            strncasecmp(module, "msvcp100", 8) == 0;
  if (is_80_family) {
    if (strncmp(symbol, "?npos@?$basic_string@", 21) != 0) return 0;
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.msvcp_npos_va) {
      st.msvcp_npos_va = x86_guest_alloc(ctx, 4u, 1);
      if (!st.msvcp_npos_va) return 0;
      x86_mem_write32(ctx, st.msvcp_npos_va, 0xFFFFFFFFu);
    }
    return st.msvcp_npos_va;
  }
  const bool is_120 = strncasecmp(module, "msvcp120", 8) == 0;
  const bool is_140 = strncasecmp(module, "msvcp140", 8) == 0;
  if (!is_120 && !is_140) return 0;
  x86_crt_state& st = x86_crt_for(ctx);
  if (is_140) {
    if (sym_eq(symbol, "?id@?$numpunct@D@std@@2V0locale@2@A")) {
      if (!st.msvcp140_numpunct_char_id_va) {
        st.msvcp140_numpunct_char_id_va = x86_guest_alloc(ctx, 4u, 1);
        if (st.msvcp140_numpunct_char_id_va) {
          x86_mem_write32(ctx, st.msvcp140_numpunct_char_id_va, 33u);
        }
      }
      return st.msvcp140_numpunct_char_id_va;
    }
    return 0;
  }
  x86_msvcp120_ensure_data(ctx, st);
  if (sym_eq(symbol, "??_7?$codecvt@_WDH@std@@6B@")) return st.msvcp120_vtable_codecvt_wchar;
  if (sym_eq(symbol, "??_7codecvt_base@std@@6B@")) return st.msvcp120_vtable_codecvt_base;
  if (sym_eq(symbol, "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A"))
    return st.msvcp120_cout_va;
  if (sym_eq(symbol, "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A"))
    return st.msvcp120_cerr_va;
  if (sym_eq(symbol, "?id@?$codecvt@_WDH@std@@2V0locale@2@A"))
    return st.msvcp120_codecvt_wchar_id_va;
  if (sym_eq(symbol, "_FInf")) return st.msvcp120_finf_va;
  if (sym_eq(symbol, "_FNan")) return st.msvcp120_fnan_va;
  if (sym_eq(symbol, "_Inf"))  return st.msvcp120_inf_va;
  if (sym_eq(symbol, "_Nan"))  return st.msvcp120_nan_va;
  return 0;
}

static int x86_special_msvcp140(x86_context* ctx, const char* module,
                                const char* symbol, const uint32_t* args,
                                uint32_t* out) {
  if (!ctx || !module || !symbol) return 0;
  if (x86_msvcp_clock(module, symbol)) {
    *out = x86_msvcp_clock_result(ctx, symbol);
    return 1;
  }
  const bool is_msvcp140 = strncasecmp(module, "msvcp140", 8) == 0;
  const bool is_msvcp120 = strncasecmp(module, "msvcp120", 8) == 0;
  if (!is_msvcp140 && !is_msvcp120 && symbol[0] != '?') return 0;
  // Run 422: msvcp80/90/100 stream state lives in the crt block's side
  // table, but this handler runs first and its sputc/clear spellings match
  // those modules too, writing msvcp140 streambuf state the ostringstream
  // str() there never reads. Fall through for exactly those two names.
  if (!is_msvcp140 && !is_msvcp120 &&
      (strncasecmp(module, "msvcp80", 7) == 0 ||
       strncasecmp(module, "msvcp90", 7) == 0 ||
       strncasecmp(module, "msvcp100", 8) == 0) &&
      (sym_eq(symbol, "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z") ||
       sym_eq(symbol, "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z")))
    return 0;
  const int math_args = x86_msvcp_math_arg_count(module, symbol);
  if (math_args == 1) {
    const bool single = sym_eq(symbol, "_FDtest");
    const u32 size = single ? sizeof(float) : sizeof(double);
    if (!x86_nt_span(ctx, args[0], size)) {
      const u32 params[] = {0, args[0]};
      x86_raise_guest_or_halt(ctx, 0xC0000005u, 0, 2, params, symbol);
      *out = 0;
    } else if (single) {
      float value;
      memcpy(&value, ctx->mem.base + args[0], sizeof(value));
      *out = u32(trt_msvcp_fdtest(&value));
    } else {
      double value = x86_crt_read_double(ctx, args[0]);
      *out = u32(trt_msvcp_dtest(&value));
    }
    return 1;
  }
  if (math_args == 2) {
    float value, scale;
    memcpy(&value, &args[0], sizeof(value));
    memcpy(&scale, &args[1], sizeof(scale));
    x86_crt_out_double(ctx, out, sym_eq(symbol, "_FCosh")
        ? trt_msvcp_fcosh(value, scale) : trt_msvcp_fsinh(value, scale));
    return 1;
  }
  if (math_args == 4) {
    const bool cosine = sym_eq(symbol, "_Cosh") || sym_eq(symbol, "_LCosh");
    const u32 stack = ctx->regs.esp + 4;
    const double value = x86_crt_read_double(ctx, stack);
    const double scale = x86_crt_read_double(ctx, stack + 8);
    x86_crt_out_double(ctx, out, cosine ? trt_msvcp_cosh(value, scale) : trt_msvcp_sinh(value, scale));
    return 1;
  }
  const u32 ver = is_msvcp120 ? 120u : 140u;

  const uint32_t self = ctx->regs.ecx;

  if (const uint32_t data_va = x86_resolve_msvcp_data_export(ctx, module, symbol)) {
    *out = data_va;
    return 1;
  }

  if (sym_eq(symbol, "?uncaught_exception@std@@YA_NXZ")) {
    *out = static_cast<uint32_t>(trt_msvcp120_uncaught_exception() ? 1u : 0u);
    return 1;
  }

  // Wine-port module 5: msvcp140 condition variables (dlls/msvcp90/misc.c:852-906
  // + msvcp_main.c:175-202 @ 42c95e676ec8) sharing trt_msvcp140_cnd_* core.
  if (is_msvcp140 && strncmp(symbol, "_Cnd_", 5) == 0) {
    x86_crt_state& st = x86_crt_for(ctx);
    const trt_msvcp140_env env = make_pe32_cnd_env(ctx);
    if (sym_eq(symbol, "_Cnd_init_in_situ")) {
      trt_msvcp140_cnd_init_in_situ(&env, &st.guest_msvcp_cnd, args[0]);
      *out = 0;
      return 1;
    }
    if (sym_eq(symbol, "_Cnd_destroy_in_situ")) {
      trt_msvcp140_cnd_destroy_in_situ(&st.guest_msvcp_cnd, args[0]);
      *out = 0;
      return 1;
    }
    if (sym_eq(symbol, "_Cnd_wait")) {
      *out = static_cast<uint32_t>(trt_msvcp140_cnd_wait(
          &env, &st.guest_msvcp_cnd, &pe32_mtx_find, args[0], args[1]));
      return 1;
    }
    if (sym_eq(symbol, "_Cnd_timedwait")) {
      *out = static_cast<uint32_t>(trt_msvcp140_cnd_timedwait(
          &env, &st.guest_msvcp_cnd, &pe32_mtx_find, args[0], args[1], args[2]));
      return 1;
    }
    if (sym_eq(symbol, "_Cnd_signal")) {
      *out = static_cast<uint32_t>(
          trt_msvcp140_cnd_signal(&st.guest_msvcp_cnd, args[0]));
      return 1;
    }
    if (sym_eq(symbol, "_Cnd_broadcast")) {
      *out = static_cast<uint32_t>(
          trt_msvcp140_cnd_broadcast(&st.guest_msvcp_cnd, args[0]));
      return 1;
    }
    return 0;
  }

  // Synthesized cout / cerr host-stream traps
  if (sym_eq(symbol, "__tiramisu_stdout_overflow")) {
    *out = static_cast<uint32_t>(pe32_emit_host_char(stdout, static_cast<i32>(args[0])));
    return 1;
  }
  if (sym_eq(symbol, "__tiramisu_stderr_overflow")) {
    *out = static_cast<uint32_t>(pe32_emit_host_char(stderr, static_cast<i32>(args[0])));
    return 1;
  }
  if (sym_eq(symbol, "__tiramisu_stdout_xsputn")) {
    pe32_ret_i64(ctx, out, pe32_emit_host_span(ctx, stdout, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "__tiramisu_stderr_xsputn")) {
    pe32_ret_i64(ctx, out, pe32_emit_host_span(ctx, stderr, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "__tiramisu_stdout_sync")) {
    *out = static_cast<uint32_t>(fflush(stdout) == 0 ? 0 : -1);
    return 1;
  }
  if (sym_eq(symbol, "__tiramisu_stderr_sync")) {
    *out = static_cast<uint32_t>(fflush(stderr) == 0 ? 0 : -1);
    return 1;
  }

  // _Yarn<char>::operator=(const char*)
  if (sym_eq(symbol, "??4?$_Yarn@D@std@@QAEAAV01@PBD@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_yarn_assign_cstr(&env, self, args[0]));
    return 1;
  }

  // locale::facet & _Locimp
  if (sym_eq(symbol, "?_Incref@facet@locale@std@@UAEXXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp120_locale_facet_incref(&env, self);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?_Decref@facet@locale@std@@UAEPAV123@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_locale_facet_decref(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?_New_Locimp@_Locimp@locale@std@@CAPAV123@ABV123@@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_locimp_new_copy(&env, args[0]));
    return 1;
  }
  if (sym_eq(symbol, "?_Locimp_Addfac@_Locimp@locale@std@@CAXPAV123@PAVfacet@23@I@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp120_locimp_addfac(&env, args[0], args[1], args[2]);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "??_E_Locimp@locale@std@@MAEPAXI@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp120_locimp_dtor(&env, self);
    if (args[0] & 1u) x86_guest_free(ctx, self);
    *out = self;
    return 1;
  }

  // codecvt<wchar_t, char, int> & codecvt_base
  if (sym_eq(symbol, "??0?$codecvt@_WDH@std@@QAE@I@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_codecvt_wchar_ctor(&env, self, args[0]));
    return 1;
  }
  if (sym_eq(symbol, "??_E?$codecvt@_WDH@std@@MAEPAXI@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp120_codecvt_wchar_dtor(&env, self);
    if (args[0] & 1u) x86_guest_free(ctx, self);
    *out = self;
    return 1;
  }
  if (sym_eq(symbol, "??_Ecodecvt_base@std@@MAEPAXI@Z")) {
    if (args[0] & 1u) x86_guest_free(ctx, self);
    *out = self;
    return 1;
  }
  if (sym_eq(symbol, "?_Getcat@?$codecvt@_WDH@std@@SAIPAPBVfacet@locale@2@PBV42@@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_codecvt_wchar_getcat(&env, args[0], args[1]));
    return 1;
  }
  if (sym_eq(symbol, "?in@?$codecvt@_WDH@std@@QBEHAAHPBD1AAPBDPA_W3AAPA_W@Z") ||
      sym_eq(symbol, "?do_in@?$codecvt@_WDH@std@@MBEHAAHPBD1AAPBDPA_W3AAPA_W@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    const bool virt = symbol[1] == 'i';
    *out = static_cast<uint32_t>(
        virt ? trt_msvcp120_codecvt_wchar_in(&env, self, args[0], args[1], args[2], args[3], args[4], args[5], args[6])
             : trt_msvcp120_codecvt_wchar_do_in(&env, self, args[0], args[1], args[2], args[3], args[4], args[5], args[6]));
    return 1;
  }
  if (sym_eq(symbol, "?out@?$codecvt@_WDH@std@@QBEHAAHPB_W1AAPB_WPAD3AAPAD@Z") ||
      sym_eq(symbol, "?do_out@?$codecvt@_WDH@std@@MBEHAAHPB_W1AAPB_WPAD3AAPAD@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    const bool virt = symbol[1] == 'o';
    *out = static_cast<uint32_t>(
        virt ? trt_msvcp120_codecvt_wchar_out(&env, self, args[0], args[1], args[2], args[3], args[4], args[5], args[6])
             : trt_msvcp120_codecvt_wchar_do_out(&env, self, args[0], args[1], args[2], args[3], args[4], args[5], args[6]));
    return 1;
  }
  if (sym_eq(symbol, "?do_always_noconv@codecvt_base@std@@MBE_NXZ") ||
      sym_eq(symbol, "?do_always_noconv@?$codecvt@_WDH@std@@MBE_NXZ")) {
    *out = 0u;
    return 1;
  }
  if (sym_eq(symbol, "?do_max_length@codecvt_base@std@@MBEHXZ")) { *out = 1u; return 1; }
  if (sym_eq(symbol, "?do_encoding@codecvt_base@std@@MBEHXZ")) { *out = 1u; return 1; }
  if (sym_eq(symbol, "?do_max_length@?$codecvt@_WDH@std@@MBEHXZ")) { *out = 5u; return 1; }
  if (sym_eq(symbol, "?do_encoding@?$codecvt@_WDH@std@@MBEHXZ")) { *out = 0u; return 1; }
  if (sym_eq(symbol, "?do_unshift@?$codecvt@_WDH@std@@MBEHAAHPAD1AAPAD@Z")) {
    if (args[3] && x86_span_mapped(ctx, args[3], 4u)) x86_mem_write32(ctx, args[3], args[1]);
    *out = 0u;
    return 1;
  }
  if (sym_eq(symbol, "?do_length@?$codecvt@_WDH@std@@MBEHAAHPBD1I@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    u32 max_chars = args[3];
    if (max_chars > 256u) max_chars = 256u;
    const u64 scratch = max_chars ? pe32_alloc(ctx, static_cast<size_t>(max_chars) * 2u) : 0;
    const u64 fn_va = pe32_alloc(ctx, 4u);
    const u64 tn_va = pe32_alloc(ctx, 4u);
    if (scratch && fn_va && tn_va) {
      x86_mem_write32(ctx, static_cast<uint32_t>(fn_va), args[1]);
      x86_mem_write32(ctx, static_cast<uint32_t>(tn_va), static_cast<uint32_t>(scratch));
      trt_msvcp120_codecvt_wchar_do_in(&env, self, args[0], args[1], args[2], fn_va,
                                       scratch, scratch + static_cast<u64>(max_chars) * 2u, tn_va);
      *out = x86_mem_read32(ctx, static_cast<uint32_t>(fn_va)) - args[1];
    } else {
      *out = 0u;
    }
    if (scratch) pe32_free(ctx, scratch);
    if (fn_va) pe32_free(ctx, fn_va);
    if (tn_va) pe32_free(ctx, tn_va);
    return 1;
  }

  // _Xlength_error: log + raise MSVC C++ exception (0xE06D7363).
  if (sym_eq(symbol, "?_Xlength_error@std@@YAXPBD@Z")) {
    char msg[256] = {0};
    if (args[0] && x86_span_mapped(ctx, args[0], 1u))
      x86_read_cstr(ctx, args[0], msg, sizeof(msg));
    trt_msvcp140_xlength_error_log(msg);
    uint32_t params[3] = {0x19930520u, 0u, 0u};
    x86_raise_guest_or_halt(ctx, 0xE06D7363u, 1u, 3u, params, "_Xlength_error");
    *out = 0;
    return 1;
  }

  // _Xout_of_range: same shape as _Xlength_error above (run107 Isaac).
  if (sym_eq(symbol, "?_Xout_of_range@std@@YAXPBD@Z")) {
    char msg[256] = {0};
    if (args[0] && x86_span_mapped(ctx, args[0], 1u))
      x86_read_cstr(ctx, args[0], msg, sizeof(msg));
    if (ctx->log) {
      char line[320];
      snprintf(line, sizeof(line), "msvcp140(x86): _Xout_of_range(%s)", msg);
      ctx->log(line);
    }
    uint32_t params[3] = {0x19930520u, 0u, 0u};
    x86_raise_guest_or_halt(ctx, 0xE06D7363u, 1u, 3u, params, "_Xout_of_range");
    *out = 0;
    return 1;
  }

  // setprecision + internal manipulator callback trap
  if (sym_eq(symbol, "?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    const x86_crt_state& st = x86_crt_for(ctx);
    *out = static_cast<uint32_t>(trt_msvcp140_setprecision(
        &env, args[0], st.msvcp_setprec_trap, pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "__tiramisu_setprecision_apply")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    trt_msvcp140_setprecision_apply(&env, args[0], pe32_i64_arg(args[1], args[2]));
    *out = 0;
    return 1;
  }

  // codecvt<char, char, _Mbstatet>
  if (sym_eq(symbol, "?in@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z") ||
      sym_eq(symbol, "?out@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z")) {
    u64 fn_va = 0, tn_va = 0;
    const i32 res = sym_eq(symbol, "?in@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z")
                        ? trt_msvcp140_codecvt_char_in(args[1], args[2], &fn_va, args[4], args[5], &tn_va)
                        : trt_msvcp140_codecvt_char_out(args[1], args[2], &fn_va, args[4], args[5], &tn_va);
    if (args[3] && x86_span_mapped(ctx, args[3], 4u))
      x86_mem_write32(ctx, args[3], static_cast<uint32_t>(fn_va));
    if (args[6] && x86_span_mapped(ctx, args[6], 4u))
      x86_mem_write32(ctx, args[6], static_cast<uint32_t>(tn_va));
    *out = static_cast<uint32_t>(res);
    return 1;
  }
  if (sym_eq(symbol, "?unshift@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PAD1AAPAD@Z")) {
    if (args[3] && x86_span_mapped(ctx, args[3], 4u))
      x86_mem_write32(ctx, args[3], args[1]);
    *out = 0u;
    return 1;
  }

  // locale::_Init, ios_base::getloc, _Locinfo::_Getcvt, ctype<wchar_t>, _Fiopen
  if (sym_eq(symbol, "?_Init@locale@std@@CAPAV_Locimp@12@_N@Z")) {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.msvcp140_locimp_va) {
      const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
      st.msvcp140_locimp_va = static_cast<uint32_t>(trt_msvcp120_locimp_new_copy(&env, 0));
    }
    *out = st.msvcp140_locimp_va;
    return 1;
  }
  if (sym_eq(symbol, "?getloc@ios_base@std@@QBE?AVlocale@2@XZ")) {
    const uint32_t ret_va = args[0];
    if (ret_va && x86_span_mapped(ctx, ret_va, kX86LocSize)) {
      const uint32_t loc_va = self ? (self + kX86IbLoc) : 0u;
      if (loc_va && x86_span_mapped(ctx, loc_va, kX86LocSize)) {
        memcpy(ctx->mem.base + ret_va, ctx->mem.base + loc_va, kX86LocSize);
      } else {
        memset(ctx->mem.base + ret_va, 0, kX86LocSize);
      }
    }
    *out = ret_va;
    return 1;
  }
  if (sym_eq(symbol, "?_Getcvt@_Locinfo@std@@QBE?AU_Cvtvec@@XZ")) {
    const uint32_t out_cvt = args[0];
    if (out_cvt && x86_span_mapped(ctx, out_cvt, 44u)) {
      memset(ctx->mem.base + out_cvt, 0, 44u);
      x86_mem_write32(ctx, out_cvt + 4u, 1u);
    }
    *out = out_cvt;
    return 1;
  }
  if (sym_eq(symbol, "?_Getcat@?$ctype@_W@std@@SAIPAPBVfacet@locale@2@PBV42@@Z")) {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.msvcp140_ctype_wchar_facet_va) {
      st.msvcp140_ctype_wchar_facet_va = x86_guest_alloc(ctx, 16u, 1);
    }
    if (args[0] && x86_span_mapped(ctx, args[0], 4u)) {
      x86_mem_write32(ctx, args[0], st.msvcp140_ctype_wchar_facet_va);
    }
    *out = 2u;  // LC_CTYPE
    return 1;
  }
  if (sym_eq(symbol, "?widen@?$ctype@_W@std@@QBE_WD@Z")) {
    *out = static_cast<uint32_t>(static_cast<u16>(static_cast<u8>(args[0] & 0xffu)));
    return 1;
  }
  if (sym_eq(symbol, "?_Fiopen@std@@YAPAU_iobuf@@PB_WHH@Z")) {
    char narrow[1024];
    size_t i = 0;
    const uint32_t wpath_va = args[0];
    if (wpath_va) {
      for (; i + 1 < sizeof(narrow); ++i) {
        if (!x86_span_mapped(ctx, wpath_va + static_cast<uint32_t>(i * 2u), 2u)) break;
        const u16 ch = x86_mem_read16(ctx, wpath_va + static_cast<uint32_t>(i * 2u));
        if (ch == 0) break;
        narrow[i] = (ch < 0x80u) ? static_cast<char>(ch) : '?';
      }
    }
    narrow[i] = '\0';
    char fmode[8];
    uint32_t file_va = 0;
    if (wpath_va && trt_msvcp140_fiopen_mode(static_cast<i32>(args[1]), fmode)) {
      x86_crt_state& st = x86_crt_for(ctx);
      std::lock_guard<std::mutex> lock(st.crt_files_mutex);
      int host_fd = -1;
      int err = 0;
      FILE* stream = trt_crt_open_vfs_stream(narrow, fmode, &host_fd, &err);
      if (stream) {
        file_va = x86_crt_alloc_iobuf(ctx, st.crt_next_fd);
        if (file_va) {
          const int fd = x86_crt_alloc_fd(ctx, host_fd, strchr(fmode, 'b') ? 0x8000 : 0x4000);
          st.crt_host_stream[fd] = stream;
        } else {
          trt_crt_close_host(stream, host_fd, nullptr);
        }
      }
    }
    *out = file_va;
    return 1;
  }

  // basic_ios<char> & basic_ios<wchar_t>
  if (sym_eq(symbol, "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ") ||
      sym_eq(symbol, "??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IAE@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_ios_ctor(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "??1?$basic_ios@DU?$char_traits@D@std@@@std@@UAE@XZ") ||
      sym_eq(symbol, "??1?$basic_ios@_WU?$char_traits@_W@std@@@std@@UAE@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_basic_ios_dtor(&env, self);
    *out = self;
    return 1;
  }
  if (sym_eq(symbol, "??_E?$basic_ios@DU?$char_traits@D@std@@@std@@UAEPAXI@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_basic_ios_dtor(&env, self);
    if (args[0] & 1u) x86_guest_free(ctx, self);
    *out = self;
    return 1;
  }
  if (sym_eq(symbol, "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_basic_ios_clear(&env, self, static_cast<i32>(args[0]), (args[1] & 0xffu) != 0);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_basic_ios_setstate(&env, self, static_cast<i32>(args[0]), (args[1] & 0xffu) != 0);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEPAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@XZ") ||
      sym_eq(symbol, "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEPAV?$basic_streambuf@DU?$char_traits@D@std@@@2@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_ios_rdbuf_get(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?tie@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEPAV?$basic_ostream@DU?$char_traits@D@std@@@std@@XZ") ||
      sym_eq(symbol, "?tie@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEPAV?$basic_ostream@DU?$char_traits@D@std@@@2@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_ios_tie_get(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEDD@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_basic_ios_widen(&env, self, static_cast<u8>(args[0] & 0xffu)));
    return 1;
  }
  if (sym_eq(symbol, "?fill@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEDXZ")) {
    *out = (self && x86_span_mapped(ctx, self + kX86BiosFillch, 1u))
               ? static_cast<uint32_t>(x86_mem_read8(ctx, self + kX86BiosFillch))
               : static_cast<uint32_t>(' ');
    return 1;
  }

  // basic_streambuf<char> & basic_streambuf<wchar_t>
  if (sym_eq(symbol, "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ") ||
      sym_eq(symbol, "??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IAE@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_streambuf_ctor(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAE@XZ") ||
      sym_eq(symbol, "??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAE@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_streambuf_dtor(&env, self);
    *out = self;
    return 1;
  }
  if (sym_eq(symbol, "??_E?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEPAXI@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_streambuf_dtor(&env, self);
    if (args[0] & 1u) x86_guest_free(ctx, self);
    *out = self;
    return 1;
  }
  if (sym_eq(symbol, "?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_streambuf_init_empty(&env, self);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ") ||
      sym_eq(symbol, "?_Lock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAEXXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_streambuf_lock(&env, self);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ") ||
      sym_eq(symbol, "?_Unlock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAEXXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_streambuf_unlock(&env, self);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z") ||
      sym_eq(symbol, "?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ")) {
    *out = static_cast<uint32_t>(-1);
    return 1;
  }
  if (sym_eq(symbol, "?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_streambuf_pbackfail(&env, self, static_cast<i32>(args[0])));
    return 1;
  }
  if (sym_eq(symbol, "?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JXZ") ||
      sym_eq(symbol, "?showmanyc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JXZ")) {
    pe32_ret_i64(ctx, out, 0);
    return 1;
  }
  if (sym_eq(symbol, "?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_streambuf_uflow(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?uflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEGXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(static_cast<u16>(trt_msvcp140_streambuf_uflow_w(&env, self)));
    return 1;
  }
  if (sym_eq(symbol, "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_streambuf_sgetc(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_streambuf_sbumpc(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_streambuf_snextc(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?sgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPAD_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    pe32_ret_i64(ctx, out, trt_msvcp120_streambuf_sgetn(&env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_streambuf_sputc(&env, self, static_cast<i32>(args[0] & 0xffu)));
    return 1;
  }
  if (sym_eq(symbol, "?sputc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QAEG_W@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(static_cast<u16>(
        trt_msvcp140_streambuf_sputc_w(&env, self, static_cast<u16>(args[0] & 0xffffu))));
    return 1;
  }
  if (sym_eq(symbol, "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    pe32_ret_i64(ctx, out, trt_msvcp140_streambuf_sputn(&env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?sputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QAE_JPB_W_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    pe32_ret_i64(ctx, out, trt_msvcp140_streambuf_sputn_w(&env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPBD_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    pe32_ret_i64(ctx, out, trt_msvcp140_streambuf_xsputn(&env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?xsputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JPB_W_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    pe32_ret_i64(ctx, out, trt_msvcp140_streambuf_xsputn_w(&env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPAD_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    pe32_ret_i64(ctx, out, trt_msvcp140_streambuf_xsgetn(&env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JPA_W_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    pe32_ret_i64(ctx, out, trt_msvcp140_streambuf_xsgetn_w(&env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@_JHH@Z") ||
      sym_eq(symbol, "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2") ||
      sym_eq(symbol, "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@_JHH@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_streambuf_seekoff(
        &env, self, args[0], pe32_i64_arg(args[1], args[2]),
        static_cast<i32>(args[3]), static_cast<i32>(args[4])));
    return 1;
  }
  if (sym_eq(symbol, "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@V32@H@Z") ||
      sym_eq(symbol, "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2") ||
      sym_eq(symbol, "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@V32@H@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    const uint32_t pos_va = ctx->regs.esp + 8u;
    *out = static_cast<uint32_t>(trt_msvcp140_streambuf_seekpos(
        &env, self, args[0], pos_va, static_cast<i32>(args[7])));
    return 1;
  }
  if (sym_eq(symbol, "?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PAD_J@Z") ||
      sym_eq(symbol, "?setbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEPAV12@PA_W_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    *out = static_cast<uint32_t>(trt_msvcp140_streambuf_setbuf(
        &env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ") ||
      sym_eq(symbol, "?sync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEHXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    *out = static_cast<uint32_t>(trt_msvcp140_streambuf_sync(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z") ||
      sym_eq(symbol, "?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEXABVlocale@2@@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    trt_msvcp140_streambuf_imbue(&env, self, args[0]);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    trt_msvcp140_streambuf_setg(&env, self, args[0], args[1], args[2]);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    trt_msvcp140_streambuf_setp(&env, self, args[0], args[1], args[2]);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD0@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    trt_msvcp140_streambuf_setp(&env, self, args[0], args[0], args[1]);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?_Gnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBE_JXZ")) {
    pe32_ret_i64(ctx, out, pe32_sb_gnavail(ctx, self));
    return 1;
  }
  if (sym_eq(symbol, "?_Pnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBE_JXZ")) {
    pe32_ret_i64(ctx, out, pe32_sb_pnavail(ctx, self));
    return 1;
  }
  if (sym_eq(symbol, "?eback@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBEPADXZ")) {
    const uint32_t p = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPrbuf));
    *out = p ? static_cast<uint32_t>(pe32_read_ptr(ctx, p)) : 0u;
    return 1;
  }
  if (sym_eq(symbol, "?gptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBEPADXZ")) {
    const uint32_t p = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPrpos));
    *out = p ? static_cast<uint32_t>(pe32_read_ptr(ctx, p)) : 0u;
    return 1;
  }
  if (sym_eq(symbol, "?egptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBEPADXZ")) {
    const uint32_t prpos = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPrpos));
    const uint32_t prsize = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPrsize));
    const uint32_t cur = prpos ? static_cast<uint32_t>(pe32_read_ptr(ctx, prpos)) : 0u;
    const i32 cnt = prsize ? pe32_read_i32(ctx, prsize) : 0;
    *out = prpos ? static_cast<uint32_t>(static_cast<int32_t>(cur) + cnt) : 0u;
    return 1;
  }
  if (sym_eq(symbol, "?pbase@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBEPADXZ")) {
    const uint32_t p = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPwbuf));
    *out = p ? static_cast<uint32_t>(pe32_read_ptr(ctx, p)) : 0u;
    return 1;
  }
  if (sym_eq(symbol, "?pptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBEPADXZ")) {
    const uint32_t p = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPwpos));
    *out = p ? static_cast<uint32_t>(pe32_read_ptr(ctx, p)) : 0u;
    return 1;
  }
  if (sym_eq(symbol, "?epptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBEPADXZ")) {
    const uint32_t pwpos = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPwpos));
    const uint32_t pwsize = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPwsize));
    const uint32_t cur = pwpos ? static_cast<uint32_t>(pe32_read_ptr(ctx, pwpos)) : 0u;
    const i32 cnt = pwsize ? pe32_read_i32(ctx, pwsize) : 0;
    *out = pwpos ? static_cast<uint32_t>(static_cast<int32_t>(cur) + cnt) : 0u;
    return 1;
  }
  if (sym_eq(symbol, "?gbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXH@Z")) {
    pe32_sb_gbump(ctx, self, static_cast<i32>(args[0]));
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?pbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXH@Z")) {
    pe32_sb_pbump(ctx, self, static_cast<i32>(args[0]));
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?_Gninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEPADXZ")) {
    const uint32_t prpos = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPrpos));
    const uint32_t cur = prpos ? static_cast<uint32_t>(pe32_read_ptr(ctx, prpos)) : 0u;
    pe32_sb_gbump(ctx, self, 1);
    *out = cur;
    return 1;
  }
  if (sym_eq(symbol, "?_Gndec@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEPADXZ")) {
    pe32_sb_gbump(ctx, self, -1);
    const uint32_t prpos = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPrpos));
    *out = prpos ? static_cast<uint32_t>(pe32_read_ptr(ctx, prpos)) : 0u;
    return 1;
  }
  if (sym_eq(symbol, "?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEPADXZ")) {
    const uint32_t pwpos = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPwpos));
    const uint32_t cur = pwpos ? static_cast<uint32_t>(pe32_read_ptr(ctx, pwpos)) : 0u;
    pe32_sb_pbump(ctx, self, 1);
    *out = cur;
    return 1;
  }
  if (sym_eq(symbol, "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    if (pe32_sb_gnavail(ctx, self) > 0) {
      const uint32_t prpos = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPrpos));
      const uint32_t cur = prpos ? static_cast<uint32_t>(pe32_read_ptr(ctx, prpos)) : 0u;
      *out = cur ? static_cast<uint32_t>(pe32_read_u8(ctx, cur)) : static_cast<uint32_t>(-1);
    } else {
      *out = static_cast<uint32_t>(env.vcall_sb_underflow ? env.vcall_sb_underflow(ctx, self) : -1);
    }
    return 1;
  }
  if (sym_eq(symbol, "?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    if (pe32_sb_gnavail(ctx, self) > 0) {
      const uint32_t prpos = static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbPrpos));
      const uint32_t cur = prpos ? static_cast<uint32_t>(pe32_read_ptr(ctx, prpos)) : 0u;
      const uint32_t ch = cur ? static_cast<uint32_t>(pe32_read_u8(ctx, cur)) : static_cast<uint32_t>(-1);
      if (cur) pe32_sb_gbump(ctx, self, 1);
      *out = ch;
    } else {
      *out = static_cast<uint32_t>(env.vcall_sb_uflow ? env.vcall_sb_uflow(ctx, self) : -1);
    }
    return 1;
  }
  if (sym_eq(symbol, "?getloc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QBE?AVlocale@2@XZ")) {
    const uint32_t ret_va = args[0];
    if (ret_va && x86_span_mapped(ctx, ret_va, kX86LocSize)) {
      const uint32_t loc_va = self ? static_cast<uint32_t>(pe32_read_ptr(ctx, self + kX86SbLoc)) : 0u;
      if (loc_va && x86_span_mapped(ctx, loc_va, kX86LocSize)) {
        memcpy(ctx->mem.base + ret_va, ctx->mem.base + loc_va, kX86LocSize);
      } else {
        memset(ctx->mem.base + ret_va, 0, kX86LocSize);
      }
    }
    *out = ret_va;
    return 1;
  }

  // basic_istream<char>
  if (sym_eq(symbol, "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z") ||
      sym_eq(symbol, "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N1@Z") ||
      sym_eq(symbol, "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z") ||
      sym_eq(symbol, "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z") ||
      sym_eq(symbol, "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_t")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    const bool has_noinit = strstr(symbol, "_N1@Z") != nullptr;
    const bool has_isstd = has_noinit || strstr(symbol, "_N@Z") != nullptr ||
                           sym_eq(symbol, "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_t");
    const bool isstd = has_isstd ? ((args[1] & 0xffu) != 0) : false;
    const bool noinit = has_noinit ? ((args[2] & 0xffu) != 0) : false;
    const bool virt_init = has_noinit ? (args[3] != 0) : (has_isstd ? (args[2] != 0) : (args[1] != 0));
    *out = static_cast<uint32_t>(
        trt_msvcp140_basic_istream_ctor(&env, self, args[0], isstd, noinit, virt_init));
    return 1;
  }
  if (sym_eq(symbol, "?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV12@PAD_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_istream_read(
        &env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV12@_JH@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_istream_seekg(
        &env, self, pe32_i64_arg(args[0], args[1]), static_cast<i32>(args[2])));
    return 1;
  }
  if (sym_eq(symbol, "?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@U_Mbstatet@@@2@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_istream_tellg(&env, self, args[0]));
    return 1;
  }
  if (sym_eq(symbol, "??_D?$basic_istream@DU?$char_traits@D@std@@@std@@QAEXXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp120_basic_istream_vbase_dtor(&env, self);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE_N_N@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = trt_msvcp120_basic_istream_ipfx(&env, self, (args[0] & 0xffu) != 0) ? 1u : 0u;
    return 1;
  }
  if (sym_eq(symbol, "?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEHXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_basic_istream_get(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAM@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_basic_istream_read_float(&env, self, args[0]));
    return 1;
  }
  if (sym_eq(symbol, "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAN@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_basic_istream_read_double(&env, self, args[0]));
    return 1;
  }
  if (sym_eq(symbol, "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AA_K@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(
        trt_msvcp120_basic_istream_read_ulonglong(&env, self, args[0]));
    return 1;
  }

  // basic_ostream<char>
  if (sym_eq(symbol, "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z") ||
      sym_eq(symbol, "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z") ||
      sym_eq(symbol, "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z") ||
      sym_eq(symbol, "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_t")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    const bool has_isstd = strstr(symbol, "_N@Z") != nullptr ||
                           sym_eq(symbol, "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_t");
    const bool isstd = has_isstd ? ((args[1] & 0xffu) != 0) : false;
    const bool virt_init = has_isstd ? (args[2] != 0) : (args[1] != 0);
    *out = static_cast<uint32_t>(
        trt_msvcp140_basic_ostream_ctor(&env, self, args[0], isstd, virt_init));
    return 1;
  }
  if (sym_eq(symbol, "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ") ||
      sym_eq(symbol, "?flush@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEAAV12@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_ostream_flush(&env, self));
    return 1;
  }
  if (sym_eq(symbol, "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ") ||
      sym_eq(symbol, "?_Osfx@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEXXZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    trt_msvcp140_basic_ostream_osfx(&env, self);
    *out = 0;
    return 1;
  }
  if (sym_eq(symbol, "?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@D@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(
        trt_msvcp120_basic_ostream_put(&env, self, static_cast<u8>(args[0] & 0xffu)));
    return 1;
  }
  if (sym_eq(symbol, "?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_basic_ostream_tellp(&env, self, args[0]));
    return 1;
  }
  if (sym_eq(symbol, "?write@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@PBD_J@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_ostream_write(
        &env, self, args[0], pe32_i64_arg(args[1], args[2])));
    return 1;
  }
  if (sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@G@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(
        trt_msvcp120_basic_ostream_print_ulong(&env, self, args[0] & 0xffffu));
    return 1;
  }
  if (sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@I@Z") ||
      sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@K@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(trt_msvcp120_basic_ostream_print_ulong(&env, self, args[0]));
    return 1;
  }
  if (sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@_N@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(
        trt_msvcp120_basic_ostream_print_bool(&env, self, (args[0] & 0xffu) != 0));
    return 1;
  }
  if (sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@N@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    const uint64_t bits = static_cast<uint64_t>(args[0]) | (static_cast<uint64_t>(args[1]) << 32);
    double d = 0.0;
    memcpy(&d, &bits, sizeof(d));
    *out = static_cast<uint32_t>(trt_msvcp140_basic_ostream_print_double(&env, self, d));
    return 1;
  }
  if (sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@M@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    float f = 0.0f;
    memcpy(&f, &args[0], sizeof(f));
    *out = static_cast<uint32_t>(
        trt_msvcp140_basic_ostream_print_double(&env, self, static_cast<double>(f)));
    return 1;
  }
  if (sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(
        trt_msvcp120_basic_ostream_print_func_ostream(&env, self, args[0]));
    return 1;
  }
  if (sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAVios_base@1@AAV21@@Z@Z") ||
      sym_eq(symbol, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAVios_base@1@AAV21@@Z@")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    *out = static_cast<uint32_t>(
        trt_msvcp140_basic_ostream_print_func_ios_base(&env, self, args[0]));
    return 1;
  }

  if (sym_eq(symbol, "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEAAV01@_K@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx, ver);
    const uint64_t val = static_cast<uint64_t>(args[0]) | (static_cast<uint64_t>(args[1]) << 32);
    *out = static_cast<uint32_t>(trt_msvcp140_basic_ostream_w_print_ulonglong(&env, self, val));
    return 1;
  }

  // basic_iostream<char> & basic_iostream<wchar_t>
  if (sym_eq(symbol, "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z") ||
      sym_eq(symbol, "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z") ||
      sym_eq(symbol, "??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QAE@PAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@@Z") ||
      sym_eq(symbol, "??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QAE@PAV?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@@Z")) {
    const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
    *out = static_cast<uint32_t>(
        trt_msvcp140_basic_iostream_ctor(&env, self, args[0], args[1] != 0));
    return 1;
  }
  if (sym_eq(symbol, "??1?$basic_istream@DU?$char_traits@D@std@@@std@@UAE@XZ") ||
      sym_eq(symbol, "??1?$basic_ostream@DU?$char_traits@D@std@@@std@@UAE@XZ") ||
      sym_eq(symbol, "??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UAE@XZ") ||
      sym_eq(symbol, "??1?$basic_iostream@_WU?$char_traits@_W@std@@@std@@UAE@XZ")) {
    *out = self;
    return 1;
  }
  if (sym_eq(symbol, "??_E?$basic_istream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z") ||
      sym_eq(symbol, "??_E?$basic_ostream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z") ||
      sym_eq(symbol, "??_E?$basic_iostream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z")) {
    if (self) {
      const trt_msvcp140_env env = make_pe32_msvcp_env(ctx);
      // ??_E receives the DERIVED object; basic_ios_dtor needs the virtual-base
      // subobject (vbtable displacement), else it frees fmtflags/precision as pointers.
      uint32_t ios_va = self;
      const uint32_t vptr = static_cast<uint32_t>(pe32_read_ptr(ctx, self));
      if (vptr && x86_span_mapped(ctx, vptr + 4u, 4u)) {
        const i32 disp = pe32_read_i32(ctx, vptr + 4u);
        if (disp > 0 && disp < 4096) ios_va = self + static_cast<uint32_t>(disp);
      }
      trt_msvcp140_basic_ios_dtor(&env, ios_va);
      if (args[0] & 1u) x86_guest_free(ctx, self);
    }
    *out = self;
    return 1;
  }

  return 0;
}
