// tiramisu/tests/test_pe32.cpp
// Offline PE32 loader and interpreter coverage on Linux:
//   1. map a real PE32 guest DLL (guest_lib32.dll) at its preferred base
//   2. map a real PE32 guest EXE (guest_hello32.exe) whose preferred base
//      is taken -> guest-VA relocation, HIGHLOW fixups verified byte-wise
//      against the file's own .reloc directory
//   3. bind its imports: kernel32/delay symbols -> trap addresses from the
//      reserved range (deduped across images), the sibling DLL export ->
//      the export's GUEST VA (not a trap)
//   4. seal (W^X) and audit (trt_audit_imports, 4-byte variant)
//   5. negative: bad magic, machine/magic mismatch, truncation, insane
//      import/reloc/TLS RVAs, DIR64 in a PE32 image -> NAMED errors, no crash
//   6. run a PE32 entry point that calls a real sibling DLL export
// Console runs the same loader and interpreter through the UWP backend.
#include "../src/trt/trt.h"
#include "../src/trt/images.h"
#include "../src/trt/x86_cpu.h"
#include "../src/trt/x86_32.h"
#include "../src/trt/pe_exports.h"
#include "../src/trt/delay_load.h"
#include "../src/trt/bridge_ddraw.h"
#include "../src/trt/bridge_dsound.h"
#include "../src/trt/bridge_winmm.h"
#include "../src/trt/bridge_d3d9.h"
#include "../src/trt/bridge_audio.h"
extern "C" void* trt_pe32_trap_host_fn(int index);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
#include <string>

// ---------------- mmap backend (overlap-checked: a fixed preferred-base
// allocation FAILS when the range is taken — the console contract) --------
namespace {

struct extent { void* base; size_t len; };
extent g_extents[64];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  if (preferred_base) {
    const uintptr_t want = (uintptr_t)preferred_base;
    const uintptr_t want_end = want + bytes;
    for (int i = 0; i < g_extent_count; ++i) {
      if (!g_extents[i].base) continue;
      const uintptr_t b = (uintptr_t)g_extents[i].base;
      const uintptr_t e = b + g_extents[i].len;
      if (want < e && b < want_end) return nullptr;
    }
  }
  void* p = mmap(preferred_base ? (void*)(uintptr_t)preferred_base : nullptr,
                 bytes, PROT_READ | PROT_WRITE,
                 preferred_base ? (MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS)
                                : (MAP_PRIVATE | MAP_ANONYMOUS),
                 -1, 0);
  if (p == MAP_FAILED) return nullptr;
  int slot = -1;
  for (int i = 0; i < g_extent_count; ++i) {
    if (!g_extents[i].base) { slot = i; break; }
  }
  if (slot < 0 && g_extent_count < 64) slot = g_extent_count++;
  if (slot >= 0) {
    g_extents[slot].base = p;
    g_extents[slot].len = bytes;
  }
  return p;
}

int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}

void linux_release(void* base, size_t bytes) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  (void)bytes;
}

void linux_log(const char* line) { printf("  [trt] %s\n", line); }

// ---------------- import plumbing ----------------
// The mapped lib32 image: its exports resolve to host pointers INTO the
// mapped image, and the PE32 loader must translate them to guest VAs.
trt_image* g_lib32_img = nullptr;

bool ieq(const char* a, const char* b) {
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
    ++a; ++b;
  }
  return *a == *b;
}

void* pe32_test_resolve(void* user, const char* module, const char* symbol,
                        u16 ordinal) {
  (void)user;
  if (ieq(module, "guest_lib32.dll") && g_lib32_img) {
    void* fn = trt_pe_find_export(nullptr, nullptr, g_lib32_img, symbol, ordinal);
    if (fn) return fn;
  }
  // kernel32 + delay-loaded guest_delay32.dll: bindable bridge symbols
  // (a dummy non-null address — the loader turns it into a trap; the
  // address itself is never called in this load-only test).
  if (ieq(module, "kernel32.dll") || ieq(module, "guest_delay32.dll"))
    return (void*)(uintptr_t)0x1000;
  return nullptr;
}

int failures = 0;
#define CHECK(cond, msg)                                              \
  do {                                                                \
    if (cond) { printf("  PASS %s\n", msg); }                          \
    else { printf("  FAIL %s\n", msg); ++failures; }                   \
  } while (0)

u8* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* buf = (u8*)malloc((size_t)n ? (size_t)n : 1);
  if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf); fclose(f); return nullptr;
  }
  fclose(f);
  *size = (size_t)n;
  return buf;
}

u16 rd16b(const u8* p) { u16 v; memcpy(&v, p, 2); return v; }
u32 rd32b(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }

// ---- PE32 file parsing helpers (operate on the FILE bytes) ----
// Returns the file offset of an RVA via the section table, or 0.
u64 file_rva2off(const u8* file, size_t size, u64 rva) {
  const u32 nt_off = rd32b(file + 0x3C);
  const u16 nsec = rd16b(file + nt_off + 6);
  const u16 opt_sz = rd16b(file + nt_off + 20);
  const u8* secs = file + nt_off + 24 + opt_sz;
  for (u32 i = 0; i < nsec; ++i) {
    const u8* sh = secs + (size_t)i * 40;
    if (sh + 40 > file + size) break;
    const u32 va = rd32b(sh + 12);
    const u32 vsz = rd32b(sh + 8);
    const u32 rsz = rd32b(sh + 16);
    const u32 roff = rd32b(sh + 20);
    const u32 span = vsz ? vsz : rsz;
    if (rva >= va && rva < (u64)va + span) {
      const u64 delta = rva - va;
      if (delta < rsz && roff + delta < size) return roff + delta;
      return 0;
    }
  }
  if (rva < size) return rva;  // headers region
  return 0;
}

// Verify every HIGHLOW fixup the loader applied: mapped_value must equal
// file_value + delta32. Entries whose target is an IAT slot (static or
// delay) are SKIPPED, not failed: the loader relocates first and then
// binds the import, legitimately overwriting the slot with a trap address
// or a sibling guest VA (the import-walk checks verify those slots
// separately). Returns the number of HIGHLOW entries verified, or -1 on a
// structural problem; *skipped_out counts the skipped IAT-slot entries.
int verify_highlow(const u8* file, size_t size, const trt_image* img,
                   u32 delta32, int* skipped_out) {
  *skipped_out = 0;
  const u32 nt_off = rd32b(file + 0x3C);
  const u8* opt = file + nt_off + 24;
  const trt_data_directory* dirs = trt_pe_directories(opt, TRT_PE_OPT32_MAGIC);

  // collect the IAT slot ranges (static + delay) from the FILE's import
  // descriptors: any HIGHLOW target inside one is a bound slot, not a
  // plain relocated pointer.
  struct range { u64 lo, hi; };
  range iat_ranges[16];
  int n_ranges = 0;
  auto add_iat_range = [&](u32 iat_rva, u32 int_rva) {
    if (!iat_rva || !int_rva || n_ranges >= 16) return;
    int count = 0;
    for (u64 t = 0; t < 1024; t += 4) {
      const u64 off = file_rva2off(file, size, int_rva + t);
      if (!off) break;
      if (rd32b(file + off) == 0) break;
      ++count;
    }
    if (count > 0) {
      iat_ranges[n_ranges].lo = iat_rva;
      iat_ranges[n_ranges].hi = iat_rva + (u64)count * 4;
      ++n_ranges;
    }
  };
  const u32 imp_va = dirs[TRT_PE_DIR_IMPORT].virtual_address;
  const u32 imp_sz = dirs[TRT_PE_DIR_IMPORT].size;
  if (imp_va && imp_sz) {
    const u64 imp_off = file_rva2off(file, size, imp_va);
    if (imp_off) {
      for (u64 d = 0; d + 20 <= imp_sz; d += 20) {
        const u8* desc = file + imp_off + d;
        const u32 oft = rd32b(desc);
        const u32 name_rva = rd32b(desc + 12);
        const u32 iat_rva = rd32b(desc + 16);
        if (!iat_rva && !name_rva) break;
        add_iat_range(iat_rva, oft ? oft : iat_rva);
      }
    }
  }
  const u32 dd_va = dirs[TRT_PE_DIR_DELAY_IMPORT].virtual_address;
  const u32 dd_sz = dirs[TRT_PE_DIR_DELAY_IMPORT].size;
  if (dd_va && dd_sz) {
    const u64 dd_off = file_rva2off(file, size, dd_va);
    if (dd_off) {
      for (u64 d = 0; d + 32 <= dd_sz; d += 32) {
        const u8* dd = file + dd_off + d;
        const u32 name_rva = rd32b(dd + 4);
        const u32 iat_rva = rd32b(dd + 12);
        const u32 int_rva = rd32b(dd + 16);
        if (!name_rva && !iat_rva) break;
        add_iat_range(iat_rva, int_rva);
      }
    }
  }

  const u32 reloc_va = dirs[TRT_PE_DIR_RELOC].virtual_address;
  const u32 reloc_sz = dirs[TRT_PE_DIR_RELOC].size;
  if (!reloc_va || !reloc_sz) return -1;
  const u64 reloc_off = file_rva2off(file, size, reloc_va);
  if (!reloc_off) return -1;
  int checked = 0;
  u64 off = 0;
  while (off + 8 <= reloc_sz) {
    const u8* blk = file + reloc_off + off;
    const u32 page_rva = rd32b(blk);
    const u32 block_size = rd32b(blk + 4);
    if (block_size < 8 || off + block_size > reloc_sz) return -1;
    const u32 n_entries = (block_size - 8) / 2;
    for (u32 e = 0; e < n_entries; ++e) {
      const u16 entry = rd16b(blk + 8 + (size_t)e * 2);
      const u32 type = entry >> 12;
      const u32 fo = entry & 0x0FFF;
      if (type == TRT_RELOC_ABSOLUTE) continue;
      if (type != TRT_RELOC_HIGHLOW) return -1;  // guest must be HIGHLOW-only
      const u64 tgt_rva = page_rva + fo;
      if (tgt_rva + 4 > img->size_of_image) return -1;
      // a HIGHLOW target inside a bound IAT slot: the binder overwrote it
      // after the reloc pass — verified by the import walk, not here
      bool in_iat = false;
      for (int i = 0; i < n_ranges; ++i) {
        if (tgt_rva >= iat_ranges[i].lo && tgt_rva < iat_ranges[i].hi) {
          in_iat = true;
          break;
        }
      }
      if (in_iat) {
        ++(*skipped_out);
        continue;
      }
      const u64 f_off = file_rva2off(file, size, tgt_rva);
      if (!f_off) return -1;
      const u32 file_v = rd32b(file + f_off);
      const u32 mapped_v = rd32b(img->base + tgt_rva);
      if (mapped_v != file_v + delta32) {
        printf("  info HIGHLOW mismatch at rva=%llx file=%08x mapped=%08x delta=%08x\n",
               (unsigned long long)tgt_rva, file_v, mapped_v, delta32);
        return -1;
      }
      ++checked;
    }
    off += block_size;
  }
  return checked;
}

// Walk the MAPPED image's import table (4-byte thunks). For each import,
// calls fn(mod, sym, ordinal, slot_value). Returns the import count.
template <typename F>
int walk_mapped_imports(const trt_image* img, F&& fn) {
  const u8* base = img->base;
  const u32 lfanew = rd32b(base + 0x3C);
  const u8* opt = base + lfanew + 24;
  const u16 magic = rd16b(opt);
  const trt_data_directory* dirs = trt_pe_directories(opt, magic);
  const u32 imp_va = dirs[TRT_PE_DIR_IMPORT].virtual_address;
  const u32 imp_sz = dirs[TRT_PE_DIR_IMPORT].size;
  if (!imp_va || !imp_sz) return 0;
  int count = 0;
  for (u64 d = 0; d + 20 <= imp_sz; d += 20) {
    const u8* desc = base + imp_va + d;
    const u32 oft = rd32b(desc);
    const u32 name_rva = rd32b(desc + 12);
    const u32 iat_rva = rd32b(desc + 16);
    if (!iat_rva && !name_rva) break;
    const char* mod = (const char*)(base + name_rva);
    const u64 int_rva = oft ? oft : iat_rva;
    for (u64 t = 0;; t += 4) {
      if (int_rva + t + 4 > img->size_of_image ||
          iat_rva + t + 4 > img->size_of_image)
        break;
      const u32 thunk = rd32b(base + int_rva + t);
      if (thunk == 0) break;
      const u32 slot = rd32b(base + iat_rva + t);
      if (thunk & 0x80000000u) {
        fn(mod, nullptr, (u16)(thunk & 0xFFFF), slot);
      } else {
        const char* sym = (const char*)(base + thunk + 2);
        fn(mod, sym, 0, slot);
      }
      ++count;
    }
  }
  return count;
}

// Walk the MAPPED image's delay-import table. Returns the delay count.
template <typename F>
int walk_mapped_delay_imports(const trt_image* img, F&& fn) {
  const u8* base = img->base;
  const u32 lfanew = rd32b(base + 0x3C);
  const u8* opt = base + lfanew + 24;
  const u16 magic = rd16b(opt);
  const trt_data_directory* dirs = trt_pe_directories(opt, magic);
  const u32 dd_va = dirs[TRT_PE_DIR_DELAY_IMPORT].virtual_address;
  const u32 dd_sz = dirs[TRT_PE_DIR_DELAY_IMPORT].size;
  if (!dd_va || !dd_sz) return 0;
  int count = 0;
  for (u64 d = 0; d + 32 <= dd_sz; d += 32) {
    const u8* dd = base + dd_va + d;
    const u32 attrs = rd32b(dd);
    const u32 name_rva = rd32b(dd + 4);
    const u32 iat_rva = rd32b(dd + 12);
    const u32 int_rva = rd32b(dd + 16);
    if (!name_rva && !iat_rva) break;
    (void)attrs;  // lld-link emits RVA-based descriptors
    const char* mod = (const char*)(base + name_rva);
    for (u64 t = 0;; t += 4) {
      if (int_rva + t + 4 > img->size_of_image ||
          iat_rva + t + 4 > img->size_of_image)
        break;
      const u32 thunk = rd32b(base + int_rva + t);
      if (thunk == 0) break;
      const u32 slot = rd32b(base + iat_rva + t);
      if (thunk & 0x80000000u) {
        fn(mod, nullptr, (u16)(thunk & 0xFFFF), slot);
      } else {
        const char* sym = (const char*)(base + thunk + 2);
        fn(mod, sym, 0, slot);
      }
      ++count;
    }
  }
  return count;
}

// Find a trap binding by module!symbol in the registry. Returns 1 + the
// trap VA, or 0 when absent.
int find_trap(const char* mod, const char* sym, u32* out_va) {
  const int n = trt_pe32_trap_count();
  for (int i = 0; i < n; ++i) {
    char m[64] = "", s[128] = "";
    u16 ord = 0;
    u32 va = 0;
    if (trt_pe32_trap_info(i, m, sizeof(m), s, sizeof(s), &ord, &va) != 0)
      continue;
    if (ieq(m, mod) && sym && strcmp(s, sym) == 0) {
      *out_va = va;
      return 1;
    }
  }
  return 0;
}

int g_media_presents = 0;
u32* g_media_tex = nullptr;
u32 g_media_px0[8];
u32 g_media_px8[8];
int g_media_npx = 0;
u32 g_media_w = 0, g_media_h = 0;
int g_media_ds_submits = 0;
u32 g_media_ds_bytes = 0, g_media_ds_rate = 0, g_media_ds_ch = 0,
    g_media_ds_bps = 0;
u8 g_media_ds_head[8];
int g_media_wm_submits = 0;
u32 g_media_wm_bytes = 0, g_media_wm_rate = 0, g_media_wm_ch = 0,
    g_media_wm_bps = 0;
u8 g_media_wm_head[8];

int media_ds_sink(const void* pcm, u32 bytes, u32 rate, u32 channels,
                  u32 bps, void* user) {
  (void)user;
  ++g_media_ds_submits;
  g_media_ds_bytes = bytes;
  g_media_ds_rate = rate;
  g_media_ds_ch = channels;
  g_media_ds_bps = bps;
  if (pcm && bytes >= sizeof(g_media_ds_head))
    memcpy(g_media_ds_head, pcm, sizeof(g_media_ds_head));
  return 0;
}

int media_wm_sink(const void* pcm, u32 bytes, u32 rate, u32 channels,
                  u32 bps, void* user) {
  (void)user;
  ++g_media_wm_submits;
  g_media_wm_bytes = bytes;
  g_media_wm_rate = rate;
  g_media_wm_ch = channels;
  g_media_wm_bps = bps;
  if (pcm && bytes >= sizeof(g_media_wm_head))
    memcpy(g_media_wm_head, pcm, sizeof(g_media_wm_head));
  return 0;
}

int run_pe32_media_case(const trt_backend& be, const char* media_path) {
  size_t media_size = 0;
  u8* media_file = read_file(media_path, &media_size);
  if (!media_file) {
    printf("cannot read media guest %s\n", media_path);
    ++failures;
    return 0;
  }
  d3d9_hooks hk{};
  hk.width = 64;
  hk.height = 64;
  hk.user = nullptr;
  hk.create_tex = [](u32 w, u32 h, u32, u32, u32, void*) -> d3d9_handle {
    free(g_media_tex);
    g_media_tex = (u32*)calloc((size_t)w * h, 4);
    g_media_w = w;
    g_media_h = h;
    return g_media_tex ? 1 : 0;
  };
  hk.lock = [](d3d9_handle, u32, u32, u32, void*) -> void* {
    return g_media_tex;
  };
  hk.unlock = [](d3d9_handle, void*) {};
  hk.release = [](d3d9_handle, void*) {
    free(g_media_tex);
    g_media_tex = nullptr;
  };
  hk.draw_up = [](u32, const void*, u32, u32, const void*, u32, u32, u32,
                  void*) {};
  hk.present = [](void*) {
    ++g_media_presents;
    if (g_media_tex && g_media_h == 32 && g_media_w == 32) {
      if (g_media_npx < 8) {
        g_media_px0[g_media_npx] = g_media_tex[0];
        g_media_px8[g_media_npx] = g_media_tex[8 * 32 + 8];
        ++g_media_npx;
      }
    }
  };
  trt_d3d9_set_hooks(&hk);
  trt_dsound_bind_sink(&media_ds_sink, nullptr);
  trt_audio_set_hooks(&media_wm_sink, nullptr);

  trt_bridge_register_ddraw();
  trt_bridge_register_dsound();
  trt_bridge_register_winmm();

  const std::string media_s(media_path);
  const auto sep = media_s.find_last_of('/');
  const std::string dir = sep == std::string::npos ? "." : media_s.substr(0, sep + 1);
  trt_runtime_init(&be, dir.c_str());
  trt_image* mimg = nullptr;
  int rc = trt_map_pe(&be, trt_runtime_resolver(), media_file, media_size, &mimg);
  CHECK(rc == TRT_OK && mimg != nullptr, "PE32 media guest maps");
  if (rc == TRT_OK && mimg) {
    x86_context mctx{};
    mctx.log = &linux_log;
    const int r = x86_run_pe32(&mctx, mimg->base, mimg->size_of_image,
                               mimg->guest_base, mimg->entry_rva, 0x00100000,
                               0x00100000, mimg);
    printf("  info media rc=%d eax=0x%08x eip=0x%08x\n", r, mctx.regs.eax,
           mctx.regs.eip);
    CHECK(r == X86_EXEC_OK && mctx.regs.eax == 0x3FFFFFFFu,
          "PE32 DDraw7/DSound8/waveOut guest bitmask exact");
    CHECK(mimg->entry_rva != 0, "media guest entry present");
    x86_mem_free(&mctx);
    trt_unmap(&be, mimg);
  }
  trt_images_reset();

  CHECK(g_media_presents == 2, "ddraw PE32: Unlock + Flip presented twice");
  CHECK(g_media_npx == 2 && g_media_px0[0] == 0xFF102030u &&
            g_media_px0[1] == 0xFF0000FFu,
        "ddraw PE32: Lock/Unlock and Blt COLORFILL pixels presented");
  CHECK(g_media_npx == 2 && g_media_px8[1] == 0xFF00FF00u,
        "ddraw PE32: BltFast/Blt offscreen pixels presented");
  CHECK(g_media_ds_submits >= 1 && g_media_ds_rate == 44100 &&
            g_media_ds_ch == 2 && g_media_ds_bps == 2 &&
            g_media_ds_bytes >= 1024 && g_media_ds_head[0] == 3 &&
            g_media_ds_head[1] == 10,
        "dsound PE32: Lock/Unlock/Play PCM reached the sink");
  CHECK(g_media_wm_submits >= 1 && g_media_wm_rate == 48000 &&
            g_media_wm_ch == 2 && g_media_wm_bps == 2 &&
            g_media_wm_bytes == 2400 && g_media_wm_head[0] == 1,
        "winmm PE32: waveOut WAVEHDR32 PCM reached the sink");

  d3d9_hooks none{};
  trt_d3d9_set_hooks(&none);
  trt_dsound_bind_sink(nullptr, nullptr);
  trt_audio_set_hooks(nullptr, nullptr);
  free(media_file);
  return 0;
}

}  // namespace

extern "C" uint32_t x86_dispatch_import(x86_context* ctx, int trap_index,
                                        const char* module, const char* symbol,
                                        int* out_nargs, int* out_cdecl);

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (argc < 4) {
    fprintf(stderr,
            "usage: %s <guest_hello32.exe> <guest_lib32.dll> "
            "<guest_libcaller32.exe> [guest_media32.exe]\n",
            argv[0]);
    return 2;
  }
  size_t exe_size = 0, lib_size = 0;
  u8* exe_file = read_file(argv[1], &exe_size);
  u8* lib_file = read_file(argv[2], &lib_size);
  if (!exe_file || !lib_file) {
    fprintf(stderr, "cannot read guest files\n");
    return 2;
  }
  printf("tiramisu offline PE32 loader test — guest %s (%zu bytes)\n",
         argv[1], exe_size);

  trt_backend be = {&linux_alloc, &linux_protect, &linux_release, &linux_log,
                    nullptr};
  trt_resolver rs = {nullptr, &pe32_test_resolve};

  // Bridge boot so the audit resolves kernel32 through the real module
  // table; the synthetic guest DLLs register STUB (they exist as files the
  // audit cannot see — the live loader resolves them through the resolver).
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_module_register("guest_lib32.dll", TRT_ROUTE_STUB, nullptr, 0);
  trt_module_register("guest_delay32.dll", TRT_ROUTE_STUB, nullptr, 0);
  trt_pe32_guest_reset();

  // ---- 1. map the DLL at its preferred guest base ----
  printf("case: lib32 at preferred guest base\n");
  trt_image* lib_img = nullptr;
  int rc = trt_map_pe(&be, &rs, lib_file, lib_size, &lib_img);
  CHECK(rc == TRT_OK, "lib32 map returns OK (routed to PE32 path)");
  if (rc != TRT_OK || !lib_img) { printf("RESULT: FAILURES\n"); return 1; }
  CHECK(lib_img->is_pe32 == 1, "lib32 is_pe32 == 1");
  CHECK(lib_img->guest_base == 0x10000000u, "lib32 guest_base == preferred 0x10000000");
  CHECK(lib_img->reloc_fixups == 0, "lib32 reloc_fixups == 0 at preferred base");
  CHECK(lib_img->entry_rva == 0, "lib32 entry_rva == 0 (/NOENTRY)");
  g_lib32_img = lib_img;

  // the export the exe will bind: host pointer + RVA
  void* lib_add_fn = trt_pe_find_export(nullptr, nullptr, lib_img, "Lib32Add", 0);
  CHECK(lib_add_fn != nullptr, "Lib32Add export found in mapped lib32");
  const u32 lib_add_rva =
      lib_add_fn ? (u32)((u8*)lib_add_fn - lib_img->base) : 0;
  printf("  info Lib32Add rva=%x guest_va=%08x\n", lib_add_rva,
         lib_img->guest_base + lib_add_rva);

  // ---- 2. map the EXE: preferred guest base is taken -> relocate ----
  printf("case: exe relocated in guest space (HIGHLOW pass)\n");
  trt_image* exe_img = nullptr;
  rc = trt_map_pe(&be, &rs, exe_file, exe_size, &exe_img);
  CHECK(rc == TRT_OK, "exe map returns OK");
  if (rc != TRT_OK || !exe_img) { printf("RESULT: FAILURES\n"); return 1; }
  CHECK(exe_img->is_pe32 == 1, "exe is_pe32 == 1");
  CHECK(exe_img->guest_base != 0x10000000u, "exe guest_base != preferred (relocated)");
  CHECK(exe_img->guest_base >= 0x10000000u && exe_img->guest_base < 0x70000000u,
        "exe guest_base inside the guest image range");
  CHECK(exe_img->reloc_fixups > 0, "exe reloc_fixups > 0");
  CHECK(exe_img->entry_rva != 0, "exe entry_rva non-zero");
  const u32 delta32 = exe_img->guest_base - 0x10000000u;
  int n_hl_skipped = 0;
  const int n_hl = verify_highlow(exe_file, exe_size, exe_img, delta32,
                                  &n_hl_skipped);
  CHECK(n_hl > 0, "HIGHLOW entries verified against the file");
  printf("  info HIGHLOW verified=%d skipped(IAT slots)=%d loader fixups=%u\n",
         n_hl, n_hl_skipped, exe_img->reloc_fixups);
  CHECK(n_hl + n_hl_skipped == (int)exe_img->reloc_fixups,
        "verified + skipped HIGHLOW == loader reloc_fixups");

  // ---- 3. import binds: traps for bridges, guest VA for the sibling ----
  printf("case: import binds (traps + sibling guest VA)\n");
  u32 tick_trap = 0, err_trap = 0, lib_slot = 0;
  int n_imp = walk_mapped_imports(
      exe_img, [&](const char* mod, const char* sym, u16 ord, u32 slot) {
        (void)ord;
        if (sym && strcmp(sym, "GetTickCount64") == 0) tick_trap = slot;
        if (sym && strcmp(sym, "GetLastError") == 0) err_trap = slot;
        if (sym && strcmp(sym, "Lib32Add") == 0) lib_slot = slot;
        printf("  info import %s!%s -> %08x%s\n", mod, sym ? sym : "#ord",
               slot, trt_pe32_is_trap(slot) ? " (trap)" : " (guest VA)");
      });
  CHECK(n_imp == 3, "exe has 3 static imports");
  CHECK(trt_pe32_is_trap(tick_trap), "GetTickCount64 bound to a trap address");
  CHECK(trt_pe32_is_trap(err_trap), "GetLastError bound to a trap address");
  CHECK(tick_trap != err_trap, "distinct traps per symbol");
  CHECK(lib_slot == lib_img->guest_base + lib_add_rva,
        "Lib32Add bound to the sibling export's GUEST VA (not a trap)");
  CHECK(!trt_pe32_is_trap(lib_slot), "Lib32Add slot is not a trap address");
  CHECK(exe_img->pe32_trap_count == 3,
        "exe pe32_trap_count == 3 (2 static + 1 delay)");
  CHECK(exe_img->pe32_guestva_count == 1, "exe pe32_guestva_count == 1");

  // trap registry names the bindings
  u32 found_va = 0;
  CHECK(find_trap("kernel32.dll", "GetTickCount64", &found_va) &&
            found_va == tick_trap,
        "trap registry names kernel32!GetTickCount64");
  CHECK(find_trap("kernel32.dll", "GetLastError", &found_va) &&
            found_va == err_trap,
        "trap registry names kernel32!GetLastError");

  // delay imports: Delay32Fn -> trap
  u32 delay_slot = 0;
  int n_delay = walk_mapped_delay_imports(
      exe_img, [&](const char* mod, const char* sym, u16 ord, u32 slot) {
        (void)mod; (void)ord;
        if (sym && strcmp(sym, "Delay32Fn") == 0) delay_slot = slot;
      });
  CHECK(n_delay == 1, "exe has 1 delay import");
  CHECK(trt_pe32_is_trap(delay_slot), "Delay32Fn bound to a trap address");
  CHECK(find_trap("guest_delay32.dll", "Delay32Fn", &found_va) &&
            found_va == delay_slot,
        "trap registry names guest_delay32.dll!Delay32Fn");
  {
    const int delay_idx = (int)((delay_slot - TRT_PE32_TRAP_BASE) / 4u);
    CHECK(trt_pe32_trap_is_delay(delay_idx) == 1,
          "Delay32Fn trap armed lazy (is_delay)");
    CHECK(trt_pe32_trap_host_fn(delay_idx) == nullptr,
          "Delay32Fn trap unresolved at load (host_fn NULL, no eager bind)");
    void* resolved = trt_pe32_delay_resolve(delay_idx);
    CHECK(resolved == (void*)(uintptr_t)0x1000 &&
              trt_pe32_trap_host_fn(delay_idx) == resolved,
          "Delay32Fn resolves at first dispatch and patches trap host_fn");
  }

  // ---- 4. seal + audit ----
  printf("case: seal + audit\n");
  CHECK(trt_seal_image(&be, exe_img) == TRT_OK, "seal OK (W^X flip, no .pdata)");
  {
    std::vector<std::string> missing;
    rc = trt_audit_imports(exe_file, exe_size, &missing);
    CHECK(rc == TRT_OK, "audit runs (TRT_OK)");
    if (!missing.empty()) {
      for (const auto& m : missing) printf("  info audit missing: %s\n", m.c_str());
    }
    CHECK(missing.empty(), "audit: no missing imports");
  }
  {
    std::vector<std::string> missing;
    rc = trt_audit_imports(lib_file, lib_size, &missing);
    CHECK(rc == TRT_OK, "audit runs on the DLL");
    CHECK(missing.empty(), "audit: DLL has no missing imports");
  }

  // ---- 5. dedup: a second map reuses the same trap addresses ----
  printf("case: trap dedup across images\n");
  trt_image* exe_img2 = nullptr;
  rc = trt_map_pe(&be, &rs, exe_file, exe_size, &exe_img2);
  CHECK(rc == TRT_OK, "second exe map returns OK");
  if (rc == TRT_OK && exe_img2) {
    CHECK(exe_img2->guest_base != exe_img->guest_base,
          "second exe gets a distinct guest base");
    u32 tick_trap2 = 0;
    walk_mapped_imports(
        exe_img2, [&](const char* mod, const char* sym, u16 ord, u32 slot) {
          (void)mod; (void)ord;
          if (sym && strcmp(sym, "GetTickCount64") == 0) tick_trap2 = slot;
        });
    CHECK(tick_trap2 == tick_trap, "GetTickCount64 trap is deduped (same VA)");
    trt_unmap(&be, exe_img2);
  }

  // ---- 6. negative cases: malformed PE32s fail NAMED, never crash ----
  printf("case: malformed PE32 inputs fail named\n");
  {
    // bad optional magic (0x10b -> 0x9999)
    std::vector<u8> m(exe_file, exe_file + exe_size);
    const u32 nt_off = rd32b(m.data() + 0x3C);
    m[nt_off + 24] = 0x99; m[nt_off + 25] = 0x99;
    trt_image* img = nullptr;
    rc = trt_map_pe(&be, &rs, m.data(), m.size(), &img);
    CHECK(rc == TRT_ERR_NOT_PE64, "bad magic -> TRT_ERR_NOT_PE64");
    CHECK(img == nullptr, "no image leaked on bad magic");
  }
  {
    // machine 0x14c + PE32+ magic 0x20b: neither path accepts it
    std::vector<u8> m(exe_file, exe_file + exe_size);
    const u32 nt_off = rd32b(m.data() + 0x3C);
    m[nt_off + 24] = 0x0b; m[nt_off + 25] = 0x02;
    trt_image* img = nullptr;
    rc = trt_map_pe(&be, &rs, m.data(), m.size(), &img);
    CHECK(rc == TRT_ERR_NOT_PE64, "machine/magic mismatch -> TRT_ERR_NOT_PE64");
    CHECK(img == nullptr, "no image leaked on mismatch");
  }
  {
    // truncated mid-optional-header
    std::vector<u8> m(exe_file, exe_file + exe_size);
    const u32 nt_off = rd32b(m.data() + 0x3C);
    m.resize(nt_off + 100);
    trt_image* img = nullptr;
    rc = trt_map_pe(&be, &rs, m.data(), m.size(), &img);
    CHECK(rc == TRT_ERR_BAD_DOS, "truncated headers -> TRT_ERR_BAD_DOS");
    CHECK(img == nullptr, "no image leaked on truncation");
  }
  {
    // insane import directory RVA (PE32 dirs at opt + 96, import = dir 1)
    std::vector<u8> m(exe_file, exe_file + exe_size);
    const u32 nt_off = rd32b(m.data() + 0x3C);
    const u32 dir_off = nt_off + 24 + 96 + 1 * 8;
    const u32 big = 0x7FFFF000u;
    memcpy(m.data() + dir_off, &big, 4);
    trt_image* img = nullptr;
    rc = trt_map_pe(&be, &rs, m.data(), m.size(), &img);
    CHECK(rc == TRT_ERR_IMPORT, "insane import RVA -> TRT_ERR_IMPORT");
    CHECK(img == nullptr, "no image leaked on insane import RVA");
  }
  {
    // insane reloc directory RVA (dir 5); needs delta != 0, so map while
    // the preferred guest base is taken (the live exe holds a bumped base,
    // and this copy's preferred base is taken by lib32)
    std::vector<u8> m(exe_file, exe_file + exe_size);
    const u32 nt_off = rd32b(m.data() + 0x3C);
    const u32 dir_off = nt_off + 24 + 96 + 5 * 8;
    const u32 big = 0x7FFFF000u;
    memcpy(m.data() + dir_off, &big, 4);
    trt_image* img = nullptr;
    rc = trt_map_pe(&be, &rs, m.data(), m.size(), &img);
    CHECK(rc == TRT_ERR_RELOC_BOUNDS, "insane reloc RVA -> TRT_ERR_RELOC_BOUNDS");
    CHECK(img == nullptr, "no image leaked on insane reloc RVA");
  }
  {
    // DIR64 reloc type in a PE32 image: flip the first HIGHLOW entry
    std::vector<u8> m(exe_file, exe_file + exe_size);
    const u32 nt_off = rd32b(m.data() + 0x3C);
    const u8* opt = m.data() + nt_off + 24;
    const trt_data_directory* dirs =
        trt_pe_directories(opt, TRT_PE_OPT32_MAGIC);
    const u64 reloc_off =
        file_rva2off(m.data(), m.size(), dirs[TRT_PE_DIR_RELOC].virtual_address);
    bool patched = false;
    if (reloc_off && reloc_off + 10 <= m.size()) {
      const u16 e = rd16b(m.data() + reloc_off + 8);
      if ((e >> 12) == TRT_RELOC_HIGHLOW) {
        const u16 bad = (u16)((TRT_RELOC_DIR64 << 12) | (e & 0x0FFF));
        memcpy(m.data() + reloc_off + 8, &bad, 2);
        patched = true;
      }
    }
    CHECK(patched, "DIR64 test: reloc entry patched");
    trt_image* img = nullptr;
    rc = trt_map_pe(&be, &rs, m.data(), m.size(), &img);
    CHECK(rc == TRT_ERR_RELOC_BADTYPE, "DIR64 in PE32 -> TRT_ERR_RELOC_BADTYPE");
    CHECK(img == nullptr, "no image leaked on DIR64 reloc");
  }
  {
    // insane TLS directory RVA (dir 9): the guest has no TLS dir, so
    // setting one creates a TLS_BOUNDS failure
    std::vector<u8> m(exe_file, exe_file + exe_size);
    const u32 nt_off = rd32b(m.data() + 0x3C);
    const u32 dir_off = nt_off + 24 + 96 + 9 * 8;
    const u32 big = 0x7FFFF000u;
    const u32 sz = 24;
    memcpy(m.data() + dir_off, &big, 4);
    memcpy(m.data() + dir_off + 4, &sz, 4);
    trt_image* img = nullptr;
    rc = trt_map_pe(&be, &rs, m.data(), m.size(), &img);
    CHECK(rc == TRT_ERR_TLS_BOUNDS, "insane TLS RVA -> TRT_ERR_TLS_BOUNDS");
    CHECK(img == nullptr, "no image leaked on insane TLS RVA");
  }

  trt_unmap(&be, exe_img);
  trt_unmap(&be, lib_img);
  g_lib32_img = nullptr;

  printf("case: PE32 entry calls its mapped sibling DLL\n");
  const std::string dll_file = argv[2];
  const auto separator = dll_file.find_last_of('/');
  const std::string dll_dir = separator == std::string::npos
      ? "." : dll_file.substr(0, separator + 1);
  trt_runtime_init(&be, dll_dir.c_str());
  size_t caller_size = 0;
  u8* caller_file = read_file(argv[3], &caller_size);
  trt_image* caller = nullptr;
  rc = trt_map_pe(&be, trt_runtime_resolver(), caller_file, caller_size, &caller);
  free(caller_file);
  trt_image* sibling = trt_images_find("guest_lib32.dll");
  CHECK(rc == TRT_OK && caller && sibling &&
            caller->guest_base != sibling->guest_base && caller->pe32_guestva_count == 1,
        "the runtime imports a sibling DLL and uses separate guest ranges");
  if (rc == TRT_OK && caller && sibling && trt_seal_image(&be, caller) == TRT_OK) {
    trt_images_register_main_with_path(caller, "guest_libcaller32.exe", argv[3]);
    CHECK(trt_images_by_handle(trt_images_handle(sibling)) == sibling &&
              trt_images_by_handle(trt_images_handle(caller)) == caller &&
              (uintptr_t)trt_images_handle(caller) == caller->guest_base,
          "PE32 main and DLL handles resolve by guest base");
    x86_context context{};
    context.log = &linux_log;
    const int run_result = x86_run_pe32(&context, caller->base, caller->size_of_image,
                                       caller->guest_base, caller->entry_rva,
                                       0x00100000, 0x00100000, caller);
    printf("  info interpreter result=%d eax=%u eip=%08x\n",
           run_result, context.regs.eax, context.regs.eip);
    CHECK(run_result == X86_EXEC_OK && context.regs.eax == 42 &&
              x86_mem_read16(&context, sibling->guest_base) == 0x5A4D,
          "a PE32 executable calls its sibling export and returns 42");
    const u32 allocation = x86_guest_alloc(&context, 64, 1);
    CHECK(caller->guest_base == 0x20000000u &&
              allocation >= caller->guest_base + caller->size_of_image &&
              x86_mem_read16(&context, caller->guest_base) == 0x5A4D,
          "the guest heap preserves images mapped within its address range");
    if (allocation) x86_guest_free(&context, allocation);
    x86_mem_free(&context);
  } else {
    CHECK(false, "the PE32 executable is ready to run");
  }

  printf("case: legacy trap path translates a cross-image guest pointer (issue #12)\n");
  {
    // Undertale crashed right after the KERNEL32.dll!GetSystemTimeAsFileTime
    // trap: a DLL's DllMain passed a FILETIME* into another mapped image (a
    // data import), the legacy translator only knew the running image's
    // private window, and the raw guest VA reached the host bridge, which
    // wrote the FILETIME through it (host fault at 0x1020efa8). The
    // translator now falls back to the mapped-image table.
    //
    // The target is scratch space at the tail of the mapped sibling DLL's
    // extent; the caller is a fabricated image at a free guest slot whose
    // entry pushes that address and calls GetSystemTimeAsFileTime through a
    // trap. The FILETIME must land in the sibling's host mapping.
    trt_image* target = sibling;  // guest_lib32.dll at 0x10000000, unsealed (RW)
    CHECK(target && target->size_of_image > 8, "sibling image has room for a scratch FILETIME");
    if (target && target->size_of_image > 8) {
      const u32 ft_va = target->guest_base + (u32)target->size_of_image - 8;
      uint8_t* ft_host = target->base + target->size_of_image - 8;
      memset(ft_host, 0, 8);
      void* fn = trt_resolve_module(nullptr, "kernel32",
                                    "GetSystemTimeAsFileTime", 0);
      CHECK(fn != nullptr, "kernel32!GetSystemTimeAsFileTime resolves for the trap");
      uint32_t trap_va = fn
          ? trt_pe32_bind_dynamic("kernel32", "GetSystemTimeAsFileTime", 0, fn) : 0;
      CHECK(trap_va != 0 && trt_pe32_is_trap(trap_va),
            "trap bound for the cross-image call");
      // A free guest slot for the fabricated caller image.
      u32 dll2_base = 0x30000000u;
      for (;;) {
        const u32 end = trt_pe32_image_overlap_end(dll2_base, 0x10000);
        if (!end) break;
        dll2_base = (end + 0xFFFFu) & ~0xFFFFu;
      }
      const u32 iat_va = dll2_base + 0x1000;
      // Guest entry code (built at runtime: addresses depend on the slot):
      //   push ft_va; call dword ptr [iat_va]; add esp, 4;
      //   mov eax, 0x5EED; ret
      uint8_t code[20];
      code[0] = 0x68; memcpy(code + 1, &ft_va, 4);
      code[5] = 0xFF; code[6] = 0x15; memcpy(code + 7, &iat_va, 4);
      code[11] = 0x83; code[12] = 0xC4; code[13] = 0x04;
      code[14] = 0xB8; const u32 ok = 0x5EED; memcpy(code + 15, &ok, 4);
      code[19] = 0xC3;
      static uint8_t imgbuf2[0x10000];
      memset(imgbuf2, 0, sizeof(imgbuf2));
      memcpy(imgbuf2, code, sizeof(code));
      memcpy(imgbuf2 + 0x1000, &trap_va, 4);
      trt_image img2{};
      img2.base = imgbuf2;
      img2.size_of_image = 0x10000;
      img2.guest_base = dll2_base;
      img2.entry_rva = 0;
      img2.is_pe32 = 1;
      uint32_t eax = 0;
      const int rc = trt_x86_run_cdecl(&img2, dll2_base, nullptr, 200000, &eax);
      CHECK(rc == 1 && eax == 0x5EED,
            "cross-image trap call returned normally (no host fault)");
      uint64_t ft_written = 0;
      memcpy(&ft_written, ft_host, 8);
      CHECK(ft_written != 0,
            "FILETIME landed in the sibling image's host mapping, not the raw guest VA");
    }
  }
  trt_images_reset();
  trt_unmap(&be, caller);
  trt_unmap(&be, sibling);

  printf("case: PE32 runtime LoadLibrary maps real sibling DLL and resolves exports\n");
  {
    trt_runtime_init(&be, dll_dir.c_str());
    x86_context dyn_ctx{};
    x86_cpu_init(&dyn_ctx);
    x86_mem_commit(&dyn_ctx, 0x00070000u, 0x2000u);
    x86_mem_commit(&dyn_ctx, 0x0010E000u, 0x2000u);
    const char* dll_name = "guest_lib32.dll";
    const char* exp_name = "Lib32Add";
    for (size_t i = 0; ; ++i) {
      x86_mem_write8(&dyn_ctx, 0x00070000u + (u32)i, (uint8_t)dll_name[i]);
      x86_mem_write16(&dyn_ctx, 0x00070100u + (u32)(i * 2), (uint16_t)(uint8_t)dll_name[i]);
      if (!dll_name[i]) break;
    }
    for (size_t i = 0; ; ++i) {
      x86_mem_write8(&dyn_ctx, 0x00070200u + (u32)i, (uint8_t)exp_name[i]);
      if (!exp_name[i]) break;
    }
    int nargs = -1, is_cdecl = -1;
    dyn_ctx.regs.esp = 0x0010F000u;
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp, 0xDEADBEEFu);
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp + 4u, 0x00070000u);
    const u32 h = x86_dispatch_import(&dyn_ctx, -1, "kernel32.dll", "LoadLibraryA", &nargs, &is_cdecl);
    trt_image* dyn_img = trt_images_find("guest_lib32.dll");
    CHECK(dyn_img != nullptr && h == dyn_img->guest_base && h >= 0x10000000u &&
              x86_mem_read16(&dyn_ctx, h) == 0x5A4Du,
          "LoadLibraryA maps real PE32 DLL into x86 guest memory with MZ header");

    dyn_ctx.regs.esp = 0x0010F000u;
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp, 0xDEADBEEFu);
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp + 4u, 0x00070100u);
    const u32 hw = x86_dispatch_import(&dyn_ctx, -1, "kernel32.dll", "GetModuleHandleW", &nargs, &is_cdecl);
    CHECK(hw == h, "GetModuleHandleW reads UTF-16 name and returns mapped PE32 handle");

    dyn_ctx.regs.esp = 0x0010F000u;
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp, 0xDEADBEEFu);
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp + 4u, h);
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp + 8u, 0x00070400u);
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp + 12u, 128u);
    const u32 fnlen = x86_dispatch_import(&dyn_ctx, -1, "kernel32.dll", "GetModuleFileNameA", &nargs, &is_cdecl);
    char got_mod[128] = {0};
    for (u32 i = 0; i < fnlen && i + 1 < sizeof(got_mod); ++i)
      got_mod[i] = (char)x86_mem_read8(&dyn_ctx, 0x00070400u + i);
    CHECK(strcmp(got_mod, "guest_lib32.dll") == 0,
          "GetModuleFileNameA returns mapped PE32 DLL name");

    dyn_ctx.regs.esp = 0x0010F000u;
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp, 0xDEADBEEFu);
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp + 4u, h);
    x86_mem_write32(&dyn_ctx, dyn_ctx.regs.esp + 8u, 0x00070200u);
    const u32 va = x86_dispatch_import(&dyn_ctx, -1, "kernel32.dll", "GetProcAddress", &nargs, &is_cdecl);
    CHECK(dyn_img && va >= h && va < h + dyn_img->size_of_image,
          "GetProcAddress resolves real PE32 guest export VA inside DLL range");

    x86_mem_free(&dyn_ctx);
    trt_images_reset();
    if (dyn_img) trt_unmap(&be, dyn_img);
  }


  printf("case: x86-32 interpreter hardening (flags, sign extension, bounds, divides, strings)\n");
  {
    struct Hard {
      static int run(const uint8_t* code, size_t n, trt_x86_ctx& c, uint8_t* mem, size_t mem_size) {
        memset(mem, 0, 0x2000);
        memcpy(mem, code, n);
        memset(&c, 0, sizeof c);
        c.mem = mem; c.mem_va = 0x10000; c.mem_size = (u32)mem_size;
        c.eip = 0x10000; c.r[X86_ESP] = 0x10000 + 0x1f00;
        return trt_x86_run(&c, 1000);
      }
    };
    static uint8_t hmem[0x2000];
    trt_x86_ctx c{};
    const u32 CF = 1, ZF = 0x40, SF = 0x80;

    { const uint8_t k[] = {0xb8,0xff,0xff,0xff,0xff, 0x83,0xc0,0x01, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 0 &&
            (c.eflags & CF) && (c.eflags & ZF),
            "ADD 0xFFFFFFFF + 1 sets CF (carry test was inverted)"); }
    { const uint8_t k[] = {0xf9, 0x40, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 1 && (c.eflags & CF),
            "INC preserves CF"); }
    { const uint8_t k[] = {0xf9, 0xb8,0xff,0xff,0xff,0x7f, 0x40, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && (c.eflags & 0x800) && (c.eflags & CF),
            "INC 0x7FFFFFFF sets OF and keeps CF"); }
    { const uint8_t k[] = {0xb0,0x7f, 0xb3,0x01, 0x00,0xd8, 0xf4};  // add al, bl (bl=1) -> 0x80
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && (c.r[X86_EAX] & 0xff) == 0x80 &&
            (c.eflags & SF) && (c.eflags & 0x800),
            "8-bit ADD sets SF/OF from bit 7"); }
    { const uint8_t k[] = {0xb8,0x00,0x00,0x00,0x80, 0xbb,0x00,0x00,0x00,0x80, 0x85,0xd8, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && (c.eflags & SF) && !(c.eflags & ZF),
            "TEST EAX,EBX compares all 32 bits (was decoded as 8-bit)"); }
    { const uint8_t k[] = {0xb8,3,0,0,0, 0x83,0xf8,0x02, 0x77,0x07, 0xbb,1,0,0,0, 0xeb,0x05, 0xbb,2,0,0,0, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EBX] == 2,
            "JA is taken when CF=0 and ZF=0"); }
    { const uint8_t k[] = {0xb8,0xff,0xff,0xff,0xff, 0x85,0xc0, 0x78,0x07, 0xbb,1,0,0,0, 0xeb,0x05, 0xbb,2,0,0,0, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EBX] == 2,
            "JS is taken when SF=1"); }
    { const uint8_t k[] = {0xb8,5,0,0,0, 0x83,0xf8,0x05, 0x76,0x07, 0xbb,1,0,0,0, 0xeb,0x05, 0xbb,2,0,0,0, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EBX] == 2,
            "JBE is taken when ZF=1"); }
    { const uint8_t k[] = {0xbb,0x80,0x00,0x34,0x12, 0x0f,0xbe,0xc3, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 0xffffff80u,
            "MOVSX EAX,BL ignores the upper bits of EBX"); }
    { const uint8_t k[] = {0xbb,0x80,0x00,0x34,0x12, 0x0f,0xb6,0xc3, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 0x80u,
            "MOVZX EAX,BL ignores the upper bits of EBX"); }
    { const uint8_t k[] = {0xbb,0x01,0x00,0x34,0x12, 0x0f,0xbf,0xc3, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 1u,
            "MOVSX EAX,BX ignores the upper bits of EBX"); }
    { const uint8_t k[] = {0xbb,0x00,0x80,0x34,0x12, 0x0f,0xb7,0xc3, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 0x8000u,
            "MOVZX EAX,BX ignores the upper bits of EBX"); }
    { const uint8_t k[] = {0xbd,0x00,0x00,0x00,0x00, 0xc9, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 2,
            "LEAVE with an unmapped EBP is a named fault, not a silent pop"); }
    { const uint8_t k[] = {0xa3,0x00,0x00,0x00,0x00, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 2,
            "MOV [moffs],EAX outside the window is a named fault"); }
    { const uint8_t k[] = {0xb8,1,0,0,0, 0xa3,0xfe,0x1f,0x01,0x00, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 2,
            "MOV [moffs],EAX straddling the window end is a named fault"); }
    { const uint8_t k[] = {0xc7,0x05,0xfe,0x1f,0x01,0x00, 1,0,0,0, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 2,
            "MOV [disp32],imm32 straddling the window end is a named fault"); }
    { const uint8_t k[] = {0xb8,0x01};  // mov eax, imm32 truncated by the window end
      CHECK(Hard::run(k, sizeof k, c, hmem, 2) == 2, "truncated MOV EAX,imm32 at the window end faults"); }
    { const uint8_t k[] = {0x8b,0x04};  // mov eax,[eax+SIB] missing SIB byte
      CHECK(Hard::run(k, sizeof k, c, hmem, 2) == 2, "truncated ModRM/SIB at the window end faults"); }
    { const uint8_t k[] = {0xf7,0xf3, 0xf4};  // div ebx, EBX = 0
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 2 && c.stop_code == 0xC0000094u,
            "DIV by zero stops with STATUS_INTEGER_DIVIDE_BY_ZERO"); }
    { const uint8_t k[] = {0xb8,0x11,0,0,0, 0x31,0xd2, 0xbb,5,0,0,0, 0xf7,0xf3, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 3 && c.r[X86_EDX] == 2,
            "DIV EBX computes quotient and remainder"); }
    { const uint8_t k[] = {0xb8,0xf7,0xff,0xff,0xff, 0xbb,3,0,0,0, 0xf7,0xeb, 0xf4};  // imul ebx
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 0xffffffe5u &&
            c.r[X86_EDX] == 0xffffffffu,
            "IMUL r/m32 treats a negative memory/register operand as signed"); }
    { const uint8_t k[] = {0xf9, 0xb8,1,0,0,0, 0xbb,1,0,0,0, 0x13,0xc3, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && c.r[X86_EAX] == 3,
            "ADC EAX,EBX adds the incoming carry"); }
    { const uint8_t k[] = {0xbe,0x00,0x10,0x01,0x00, 0xbf,0x00,0x11,0x01,0x00, 0xb9,4,0,0,0, 0xfc, 0xf3,0xa4, 0xf4};
      memset(hmem, 0, sizeof hmem);
      memcpy(hmem, k, sizeof k);
      memcpy(hmem + 0x1000, "abcd", 4);
      memset(&c, 0, sizeof c);
      c.mem = hmem; c.mem_va = 0x10000; c.mem_size = sizeof hmem;
      c.eip = 0x10000; c.r[X86_ESP] = 0x11f00;
      const int rc = trt_x86_run(&c, 1000);
      CHECK(rc == 0 && memcmp(hmem + 0x1100, "abcd", 4) == 0 && c.r[X86_ECX] == 0 &&
            c.r[X86_ESI] == 0x11004 && c.r[X86_EDI] == 0x11104,
            "REP MOVSB copies ECX bytes forward and clears ECX"); }
    { // repe cmpsb stops at the first difference
      const uint8_t k[] = {0xbe,0x00,0x10,0x01,0x00, 0xbf,0x00,0x11,0x01,0x00, 0xb9,4,0,0,0, 0xf3,0xa6, 0xf4};
      memset(hmem, 0, sizeof hmem);
      memcpy(hmem, k, sizeof k);
      memcpy(hmem + 0x1000, "abXd", 4);
      memcpy(hmem + 0x1100, "abcd", 4);
      memset(&c, 0, sizeof c);
      c.mem = hmem; c.mem_va = 0x10000; c.mem_size = sizeof hmem;
      c.eip = 0x10000; c.r[X86_ESP] = 0x11f00;
      const int rc = trt_x86_run(&c, 1000);
      CHECK(rc == 0 && c.r[X86_ECX] == 1 && !(c.eflags & ZF),
            "REPE CMPSB stops at the first mismatch with ZF=0"); }
    { // rep movsb running off the window faults instead of wrapping
      const uint8_t k[] = {0xbe,0x00,0x10,0x01,0x00, 0xbf,0x00,0x20,0x01,0x00, 0xb9,4,0,0,0, 0xf3,0xa4, 0xf4};
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 2,
            "REP MOVSB writing past the window end is a named fault"); }
    { const uint8_t k[] = {0xb0,0x81, 0xb1,0x09, 0xd2,0xc0, 0xf4};  // mov al,0x81; mov cl,9; rol al,cl
      CHECK(Hard::run(k, sizeof k, c, hmem, sizeof hmem) == 0 && (c.r[X86_EAX] & 0xff) == 0x03,
            "ROL AL,CL with CL=9 rotates by 1 (defined count)"); }
  }

  printf("case: main x86 interpreter division faults and 16-bit string ops\n");
  {
    x86_context xc{};
    xc.log = &linux_log;
    x86_cpu_init(&xc);
    const u32 CODE = 0x00400000u, DATA = 0x00500000u;
    x86_mem_commit(&xc, CODE, 0x1000);
    x86_mem_commit(&xc, DATA, 0x1000);
    auto load = [&](const uint8_t* k, size_t n) {
      memcpy(xc.mem.base + CODE, k, n);
      xc.regs = x86_regs{};
      xc.regs.eip = CODE; xc.regs.esp = DATA + 0x800; xc.regs.eflags = 2;
      xc.running = 1; xc.execution = X86_EXEC_OK;
    };
    auto steps = [&](int n) { for (int i = 0; i < n && xc.running; ++i) x86_step(&xc); };

    { const uint8_t k[] = {0xb8,0xe8,0x03,0,0, 0xb3,7, 0xf6,0xf3};  // ax=1000; bl=7; div bl
      load(k, sizeof k); steps(3);
      CHECK((xc.regs.eax & 0xffff) == 0x068e, "DIV BL: AL=quotient 142, AH=remainder 6"); }
    { const uint8_t k[] = {0xb8,0x9c,0xff,0,0, 0xb3,7, 0xf6,0xfb};  // ax=-100; bl=7; idiv bl
      load(k, sizeof k); steps(3);
      CHECK((xc.regs.eax & 0xffff) == 0xfef2, "IDIV BL: AL=-14 (0xF2), AH=-2 (0xFE)"); }
    { const uint8_t k[] = {0xb8,0xe8,0x03,0,0, 0x30,0xdb, 0xf6,0xf3, 0x90};
      load(k, sizeof k); steps(4);
      CHECK(!xc.running && xc.execution == X86_EXEC_GUEST_ERROR && xc.regs.eip >= CODE + 7,
            "8-bit DIV by zero stops with a named guest error at the DIV"); }
    { const uint8_t k[] = {0x31,0xdb, 0xf7,0xf3, 0x90};
      load(k, sizeof k); steps(3);
      CHECK(!xc.running && xc.execution == X86_EXEC_GUEST_ERROR,
            "32-bit DIV by zero stops with a named guest error (not X86_EXEC_OK)"); }
    { const uint8_t k[] = {0xba,1,0,0,0, 0xbb,1,0,0,0, 0xf7,0xf3};
      load(k, sizeof k); steps(3);
      CHECK(!xc.running && xc.execution == X86_EXEC_GUEST_ERROR,
            "32-bit DIV quotient overflow is a divide fault"); }
    { const uint8_t k[] = {0x66,0xa5};  // movsw
      load(k, sizeof k);
      xc.regs.esi = DATA; xc.regs.edi = DATA + 0x100;
      x86_mem_write32(&xc, DATA, 0x44332211u); x86_mem_write32(&xc, DATA + 0x100, 0xaaaaaaaau);
      steps(1);
      CHECK(x86_mem_read32(&xc, DATA + 0x100) == 0xaaaa2211u && xc.regs.esi == DATA + 2,
            "66 A5 MOVSW moves one word, not a dword"); }
    { const uint8_t k[] = {0xb0,0x81, 0xc0,0xc0,0x09};  // rol al, 9
      load(k, sizeof k); steps(2);
      CHECK((xc.regs.eax & 0xff) == 0x03, "ROL AL,9 rotates by 1"); }
    { const uint8_t k[] = {0xb0,0xff, 0xc0,0xe8,0x0c};  // shr al, 12
      load(k, sizeof k); steps(2);
      CHECK((xc.regs.eax & 0xff) == 0x00, "SHR AL,12 yields 0"); }
    x86_mem_free(&xc);
  }


  printf("case: legacy PE32 trap path stops on a missing import\n");
  {
    extern char trt_pe32_missing_import_marker;
    const u32 base = 0x3a000000u;
    const u32 trap_va = trt_pe32_bind_dynamic("nosuch_pe32w6.dll", "NoSuchExport", 0,
                                              &trt_pe32_missing_import_marker);
    CHECK(trap_va != 0 && trt_pe32_is_trap(trap_va), "missing-import marker bound to a trap");
    // call dword ptr [base+0x1000]; mov eax, 0x1234; ret
    uint8_t code[12] = {0xFF, 0x15, 0, 0, 0, 0, 0xB8, 0x34, 0x12, 0, 0, 0xC3};
    const u32 iat = base + 0x1000;
    memcpy(code + 2, &iat, 4);
    static uint8_t imgbuf3[0x2000];
    memset(imgbuf3, 0, sizeof imgbuf3);
    memcpy(imgbuf3, code, sizeof code);
    memcpy(imgbuf3 + 0x1000, &trap_va, 4);
    trt_image img3{};
    img3.base = imgbuf3; img3.size_of_image = sizeof imgbuf3;
    img3.guest_base = base; img3.entry_rva = 0; img3.is_pe32 = 1;
    u32 eax = 0;
    char trap_name[160] = {0};
    const int rc = trt_x86_run_image(&img3, base, 0x10000, 1000, &eax, trap_name, sizeof trap_name);
    printf("  info rc=%d eax=%x trap=%s\n", rc, eax, trap_name);
    CHECK(rc == 1 && eax != 0x1234 && strstr(trap_name, "unresolved import") != nullptr,
          "reaching a missing PE32 import stops the guest and names it (no fake EAX=0 success)");
  }

  if (argc >= 5) {
    printf("case: PE32 DDraw7/DSound8/waveOut marshaling\n");
    run_pe32_media_case(be, argv[4]);
  }

  free(exe_file);
  free(lib_file);
  printf(failures ? "\nRESULT: %d FAILURES\n" : "\nRESULT: ALL PASS\n",
         failures);
  return failures ? 1 : 0;
}
