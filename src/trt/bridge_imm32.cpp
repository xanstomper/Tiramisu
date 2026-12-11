// tiramisu/src/trt/bridge_imm32.cpp
// IMM32 bridge. See bridge_imm32.h.
//
// Ported from Wine 12.0-rc1 (commit 42c95e6, dlls/imm32/imm.c + imm32.spec).
// The console has no IME installed, so this is Wine's behaviour with no IME
// present — NOT a set of stubs:
//
//   * Real input-method contexts: ImmCreateContext allocates one,
//     ImmGetContext returns the thread default context (a real handle, as on
//     Windows — games must use ImmIsIME/ImmGetProperty, not a NULL context,
//     to detect IME presence), ImmAssociateContext tracks per-window
//     contexts, ImmLockIMC hands out a real INPUTCONTEXT struct with the
//     documented layout, and conversion/sentence/open/composition state is
//     stored per context.
//   * Real IMCC heap blocks: ImmCreateIMCC/LockIMCC/UnlockIMCC/GetIMCCSize/
//     ReSizeIMCC/DestroyIMCC with lock counts, as in Wine.
//   * Everything that needs an actual IME (composition strings, candidate
//     lists, conversion lists, key processing, IME installation) returns
//     Wine's no-IME answer: FALSE / 0 / empty. A game that guards on those
//     values behaves exactly as it does on a Windows box with no IME.
//   * The CtfImm*/ImmWINNLS*/ImmIMP* entries are `stub` in Wine itself —
//     unknown-arity ones are not registered, so PE32 dispatch never guesses.
//
// Behaviour changes vs the previous bridge (all deliberate, Wine-faithful):
//   * ImmGetContext now returns the default context instead of NULL.
//   * ImmGetCompositionString returns 0 (no composition data) instead of -1;
//     Wine's ImmGetCompositionStringT returns FALSE when no hCompStr exists.
#include "bridge_imm32.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
namespace immlog {
}
#define log_line(s_) immlog::line(s_)
}  // namespace

namespace {

// ---- INPUTCONTEXT, documented Windows layout (INPUTCONTEXT in imm.h) ----
// LOGFONTW is 92 bytes, LOGFONTA 60; COMPOSITIONFORM 28; CANDIDATEFORM 32.
struct imm_point { i32 x, y; };
struct imm_rect { i32 left, top, right, bottom; };
struct imm_logfont_w {
  i32 lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
  u8 lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision,
      lfClipPrecision, lfQuality, lfPitchAndFamily;
  u16 lfFaceName[32];
};
struct imm_comp_form {
  u32 dwStyle;
  imm_point ptCurrentPos;
  imm_rect rcArea;
};
struct imm_cand_form {
  u32 dwIndex, dwStyle;
  imm_point ptCurrentPos;
  imm_rect rcArea;
};
struct imm_input_context {
  void* hWnd;
  i32 fOpen;
  imm_point ptStatusWndPos;
  imm_point ptSoftKbdPos;
  u32 fdwConversion;
  u32 fdwSentence;
  imm_logfont_w lfFont;             // union A/W; W is the larger member
  imm_comp_form cfCompForm;
  imm_cand_form cfCandForm[4];
  void* hCompStr;
  void* hCandInfo;
  void* hGuideLine;
  void* hPrivate;
  u32 dwNumMsgBuf;
  void* hMsgBuf;
  u32 fdwGcs;
  u32 fdwError;
};
static_assert(sizeof(imm_input_context) == 344,
              "INPUTCONTEXT must match the Windows layout");
static_assert(sizeof(imm_logfont_w) == 92, "LOGFONTW is 92 bytes");

// ---- IMC table ----
// Handles are tagged pointers, the codebase's established pattern
// (cf. devinfo 'SD' tags in bridge_hid.cpp): 0x494D0000 ('IM') | slot+1.
constexpr u32 k_imc_tag = 0x494D0000u;
constexpr int k_max_imc = 16;
struct imm_ctx {
  bool used = false;
  bool is_default = false;
  u32 lock_count = 0;
  imm_input_context data{};
};
imm_ctx g_imcs[k_max_imc];
bool g_default_made = false;

void* imm_handle_for(int slot) {
  return (void*)(uintptr_t)(k_imc_tag | (u32)(slot + 1));
}
imm_ctx* imm_from_handle(void* h) {
  if (!h) return nullptr;
  const u32 v = (u32)(uintptr_t)h;
  if ((v & 0xFFFF0000u) != k_imc_tag) return nullptr;
  const u32 idx = v & 0xFFFFu;
  if (idx == 0 || idx > (u32)k_max_imc) return nullptr;
  imm_ctx* c = &g_imcs[idx - 1];
  return c->used ? c : nullptr;
}
imm_ctx* imm_default() {
  if (!g_default_made) {
    g_imcs[0].used = true;
    g_imcs[0].is_default = true;
    g_imcs[0].data.fOpen = 0;
    g_imcs[0].data.fdwConversion = 0;
    g_imcs[0].data.fdwSentence = 0;
    g_default_made = true;
  }
  return &g_imcs[0];
}

// ---- per-window context association ----
constexpr int k_max_wnd_assoc = 32;
struct wnd_assoc {
  void* hwnd = nullptr;
  void* himc = nullptr;
};
wnd_assoc g_wnd_assoc[k_max_wnd_assoc];

void* imm_assoc_get(void* hwnd) {
  for (int i = 0; i < k_max_wnd_assoc; ++i)
    if (g_wnd_assoc[i].hwnd == hwnd) return g_wnd_assoc[i].himc;
  return nullptr;
}
void* imm_assoc_set(void* hwnd, void* himc) {
  void* old = nullptr;
  for (int i = 0; i < k_max_wnd_assoc; ++i) {
    if (g_wnd_assoc[i].hwnd == hwnd) {
      old = g_wnd_assoc[i].himc;
      g_wnd_assoc[i].himc = himc;
      return old;
    }
  }
  for (int i = 0; i < k_max_wnd_assoc; ++i) {
    if (!g_wnd_assoc[i].hwnd) {
      g_wnd_assoc[i].hwnd = hwnd;
      g_wnd_assoc[i].himc = himc;
      return nullptr;
    }
  }
  return nullptr;  // table full: association silently dropped (no IME anyway)
}

// ---- IMCC heap blocks ----
// Handles: 0x43430000 ('CC') | slot+1.
constexpr u32 k_imcc_tag = 0x43430000u;
constexpr int k_max_imcc = 32;
struct imm_imcc {
  bool used = false;
  u32 size = 0;
  u32 lock_count = 0;
  void* data = nullptr;
};
imm_imcc g_imccs[k_max_imcc];

void* imcc_handle_for(int slot) {
  return (void*)(uintptr_t)(k_imcc_tag | (u32)(slot + 1));
}
imm_imcc* imcc_from_handle(void* h) {
  if (!h) return nullptr;
  const u32 v = (u32)(uintptr_t)h;
  if ((v & 0xFFFF0000u) != k_imcc_tag) return nullptr;
  const u32 idx = v & 0xFFFFu;
  if (idx == 0 || idx > (u32)k_max_imcc) return nullptr;
  imm_imcc* b = &g_imccs[idx - 1];
  return b->used ? b : nullptr;
}

}  // namespace

extern "C" {

// ---- contexts ----
void* TRT_GUEST_ABI imm_ImmGetContext(void* hwnd) {
  imm_default();  // materialise the default context before handing its handle out
  void* assoc = imm_assoc_get(hwnd);
  if (assoc && imm_from_handle(assoc)) return assoc;
  return imm_handle_for(0);  // slot 0 == the default context
}

void* TRT_GUEST_ABI imm_ImmCreateContext() {
  for (int i = 1; i < k_max_imc; ++i) {
    if (!g_imcs[i].used) {
      g_imcs[i].used = true;
      g_imcs[i].is_default = false;
      g_imcs[i].lock_count = 0;
      memset(&g_imcs[i].data, 0, sizeof(g_imcs[i].data));
      return imm_handle_for(i);
    }
  }
  return nullptr;
}

int TRT_GUEST_ABI imm_ImmDestroyContext(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || c->is_default) return 0;
  // Drop any window associations pointing at this context.
  for (int i = 0; i < k_max_wnd_assoc; ++i)
    if (g_wnd_assoc[i].himc == himc) g_wnd_assoc[i].himc = nullptr;
  c->used = false;
  return 1;
}

void* TRT_GUEST_ABI imm_ImmAssociateContext(void* hwnd, void* himc) {
  imm_default();  // the "old" handle below must validate
  void* old = imm_assoc_get(hwnd);
  if (!old) old = imm_handle_for(0);
  if (himc && !imm_from_handle(himc)) return nullptr;
  imm_assoc_set(hwnd, himc);
  return old;
}

int TRT_GUEST_ABI imm_ImmAssociateContextEx(void* hwnd, void* himc,
                                             u32 flags) {
  if (!hwnd) return 0;
  if (flags == 0x0001u) return 1;  // IACE_CHILDREN: no child IME state here
  imm_default();
  if (flags & 0x0010u) {  // IACE_DEFAULT
    imm_assoc_set(hwnd, nullptr);
    return 1;
  }
  if (himc && !imm_from_handle(himc)) return 0;
  imm_assoc_set(hwnd, himc);
  return 1;
}

int TRT_GUEST_ABI imm_ImmReleaseContext(void* hwnd, void* himc) {
  (void)hwnd;
  return imm_from_handle(himc) ? 1 : 0;
}

int TRT_GUEST_ABI imm_ImmSetActiveContext(void* hwnd, void* himc, int active) {
  (void)active;
  if (!imm_from_handle(himc)) return 0;
  imm_assoc_set(hwnd, himc);
  return 1;
}

void* TRT_GUEST_ABI imm_ImmLockIMC(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return nullptr;
  ++c->lock_count;
  return &c->data;
}

int TRT_GUEST_ABI imm_ImmUnlockIMC(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  if (c->lock_count) --c->lock_count;
  return 1;
}

u32 TRT_GUEST_ABI imm_ImmGetIMCLockCount(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  return c ? c->lock_count : 0;
}

int TRT_GUEST_ABI imm_ImmEnumInputContext(void* hkl, void* callback,
                                          u64 lparam) {
  (void)hkl;
  if (!callback) return 0;
  using cb_t = int (TRT_GUEST_ABI*)(void*, u64);
  imm_default();
  for (int i = 0; i < k_max_imc; ++i) {
    if (!g_imcs[i].used) continue;
    if (!((cb_t)callback)(imm_handle_for(i), lparam)) return 1;
  }
  return 1;
}

// ---- IMCC blocks ----
void* TRT_GUEST_ABI imm_ImmCreateIMCC(u32 size) {
  for (int i = 0; i < k_max_imcc; ++i) {
    if (!g_imccs[i].used) {
      g_imccs[i].used = true;
      g_imccs[i].size = size;
      g_imccs[i].lock_count = 0;
      g_imccs[i].data = malloc(size ? size : 1);
      if (!g_imccs[i].data) {
        g_imccs[i].used = false;
        return nullptr;
      }
      memset(g_imccs[i].data, 0, size ? size : 1);
      return imcc_handle_for(i);
    }
  }
  return nullptr;
}

int TRT_GUEST_ABI imm_ImmDestroyIMCC(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  if (!b) return 0;
  free(b->data);
  b->used = false;
  b->data = nullptr;
  return 1;
}

void* TRT_GUEST_ABI imm_ImmLockIMCC(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  if (!b) return nullptr;
  ++b->lock_count;
  return b->data;
}

int TRT_GUEST_ABI imm_ImmUnlockIMCC(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  if (!b) return 0;
  if (b->lock_count) --b->lock_count;
  return 1;
}

u32 TRT_GUEST_ABI imm_ImmGetIMCCSize(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  return b ? b->size : 0;
}

u32 TRT_GUEST_ABI imm_ImmGetIMCCLockCount(void* himcc) {
  imm_imcc* b = imcc_from_handle(himcc);
  return b ? b->lock_count : 0;
}

void* TRT_GUEST_ABI imm_ImmReSizeIMCC(void* himcc, u32 size) {
  imm_imcc* b = imcc_from_handle(himcc);
  if (!b) return nullptr;
  void* nd = realloc(b->data, size ? size : 1);
  if (!nd) return nullptr;
  if (size > b->size) memset((u8*)nd + b->size, 0, size - b->size);
  b->data = nd;
  b->size = size;
  return himcc;
}

// ---- composition / conversion state (stored per context; no IME fills it) ----
i32 TRT_GUEST_ABI imm_ImmGetCompositionStringW(void* himc, u32 index,
                                               void* buf, u32 len) {
  // Wine's ImmGetCompositionStringT returns FALSE when the context has no
  // composition string (hCompStr == NULL) — which is always, with no IME.
  (void)himc; (void)index; (void)buf; (void)len;
  return 0;
}

i32 TRT_GUEST_ABI imm_ImmGetCompositionStringA(void* himc, u32 index,
                                               void* buf, u32 len) {
  return imm_ImmGetCompositionStringW(himc, index, buf, len);
}

int TRT_GUEST_ABI imm_ImmSetCompositionStringW(void* himc, u32 index,
                                               void* comp, u32 clen,
                                               void* read, u32 rlen) {
  (void)himc; (void)index; (void)comp; (void)clen; (void)read; (void)rlen;
  return 0;  // no IME to accept a composition string
}

int TRT_GUEST_ABI imm_ImmSetCompositionStringA(void* himc, u32 index,
                                               void* comp, u32 clen,
                                               void* read, u32 rlen) {
  return imm_ImmSetCompositionStringW(himc, index, comp, clen, read, rlen);
}

int TRT_GUEST_ABI imm_ImmNotifyIME(void* himc, u32 action, u32 index,
                                   u32 value) {
  (void)himc; (void)action; (void)index; (void)value;
  return 0;  // no IME to notify
}

int TRT_GUEST_ABI imm_ImmGetConversionStatus(void* himc, u32* conv,
                                             u32* sentence) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  if (conv) *conv = c->data.fdwConversion;
  if (sentence) *sentence = c->data.fdwSentence;
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetConversionStatus(void* himc, u32 conversion,
                                             u32 sentence) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  c->data.fdwConversion = conversion;
  c->data.fdwSentence = sentence;
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetOpenStatus(void* himc, int open) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c) return 0;
  c->data.fOpen = open ? 1 : 0;
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetOpenStatus(void* himc) {
  imm_ctx* c = imm_from_handle(himc);
  return c ? c->data.fOpen : 0;
}

// ---- composition / candidate windows and fonts (per-context state) ----
int TRT_GUEST_ABI imm_ImmSetCandidateWindow(void* himc, const void* cand) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !cand) return 0;
  memcpy(&c->data.cfCandForm[0], cand, sizeof(imm_cand_form));
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetCandidateWindow(void* himc, u32 de_index,
                                            void* cand_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !cand_out || de_index >= 4) return 0;
  memcpy(cand_out, &c->data.cfCandForm[de_index], sizeof(imm_cand_form));
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetCompositionWindow(void* himc, const void* form) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !form) return 0;
  memcpy(&c->data.cfCompForm, form, sizeof(imm_comp_form));
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetCompositionWindow(void* himc, void* form_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !form_out) return 0;
  memcpy(form_out, &c->data.cfCompForm, sizeof(imm_comp_form));
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetCompositionFontW(void* himc, const void* lf) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !lf) return 0;
  memcpy(&c->data.lfFont, lf, sizeof(imm_logfont_w));
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetCompositionFontA(void* himc, const void* lf) {
  // LOGFONTA is 60 bytes; store it into the low part of the W font slot.
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !lf) return 0;
  memcpy(&c->data.lfFont, lf, 60);
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetCompositionFontW(void* himc, void* lf_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !lf_out) return 0;
  memcpy(lf_out, &c->data.lfFont, sizeof(imm_logfont_w));
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetCompositionFontA(void* himc, void* lf_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !lf_out) return 0;
  memcpy(lf_out, &c->data.lfFont, 60);
  return 1;
}

int TRT_GUEST_ABI imm_ImmGetStatusWindowPos(void* himc, void* pos_out) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !pos_out) return 0;
  memcpy(pos_out, &c->data.ptStatusWndPos, sizeof(imm_point));
  return 1;
}

int TRT_GUEST_ABI imm_ImmSetStatusWindowPos(void* himc, const void* pos) {
  imm_ctx* c = imm_from_handle(himc);
  if (!c || !pos) return 0;
  memcpy(&c->data.ptStatusWndPos, pos, sizeof(imm_point));
  return 1;
}

// ---- candidate lists / conversion lists (empty: no IME) ----
u32 TRT_GUEST_ABI imm_ImmGetCandidateListW(void* himc, u32 de_index,
                                           void* cand_list, u32 buf_len) {
  (void)himc; (void)de_index; (void)cand_list; (void)buf_len;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetCandidateListA(void* himc, u32 de_index,
                                           void* cand_list, u32 buf_len) {
  return imm_ImmGetCandidateListW(himc, de_index, cand_list, buf_len);
}

u32 TRT_GUEST_ABI imm_ImmGetCandidateListCountW(void* himc, u32* count_out) {
  (void)himc;
  if (count_out) *count_out = 0;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetCandidateListCountA(void* himc, u32* count_out) {
  return imm_ImmGetCandidateListCountW(himc, count_out);
}

u32 TRT_GUEST_ABI imm_ImmGetConversionListA(void* hkl, u32 src, const char* src_str,
                                            void* dst, u32 dst_len, u32 action) {
  (void)hkl; (void)src; (void)src_str; (void)dst; (void)dst_len; (void)action;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetConversionListW(void* hkl, u32 src, const u16* src_str,
                                            void* dst, u32 dst_len, u32 action) {
  (void)hkl; (void)src; (void)src_str; (void)dst; (void)dst_len; (void)action;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetGuideLineA(void* himc, u32 index, void* buf,
                                       u32 buf_len) {
  (void)himc; (void)index; (void)buf; (void)buf_len;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetGuideLineW(void* himc, u32 index, void* buf,
                                       u32 buf_len) {
  return imm_ImmGetGuideLineA(himc, index, buf, buf_len);
}

// ---- queries that need an IME (always the no-IME answer) ----
u32 TRT_GUEST_ABI imm_ImmGetVirtualKey(void* hwnd) {
  (void)hwnd;
  return 0;
}

int TRT_GUEST_ABI imm_ImmIsIME(void* hkl) {
  (void)hkl;
  return 0;
}

int TRT_GUEST_ABI imm_ImmDisableIME(u32 id_thread) {
  (void)id_thread;
  return 1;
}

int TRT_GUEST_ABI imm_ImmDisableIme(u32 id_thread) {
  return imm_ImmDisableIME(id_thread);
}

int TRT_GUEST_ABI imm_ImmDisableLegacyIME() { return 1; }

// ImmDisableTextFrameService: no Text Services Framework exists on the
// console; CEF helpers import this to opt their threads out of TSF, which is
// already the effective state, so report success.
int TRT_GUEST_ABI imm_ImmDisableTextFrameService(u32 id_thread) {
  (void)id_thread;
  return 1;
}

void* TRT_GUEST_ABI imm_ImmGetDefaultIMEWnd(void* hwnd) {
  (void)hwnd;
  return nullptr;
}

// ImmGetIMEFileNameA/W: no IME is installed on the console, so there is no
// IME file name. SDL treats "no IME file" as "IME absent" and uses raw
// keyboard input.
u32 TRT_GUEST_ABI imm_ImmGetIMEFileNameA(void* hwnd, char* buf, u32 max_len) {
  (void)hwnd; (void)buf; (void)max_len;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetIMEFileNameW(void* hwnd, u16* buf, u32 max_len) {
  (void)hwnd; (void)buf; (void)max_len;
  return 0;
}

// ImmGetProperty. With no IME installed there are no property flags to report;
// 0 is the documented "no properties" answer, not a failure. SDL asks this to
// decide whether to enable IME handling at all.
u32 TRT_GUEST_ABI imm_ImmGetProperty(void* hkl, u32 prop) {
  (void)hkl; (void)prop;
  return 0;
}

int TRT_GUEST_ABI imm_ImmIsUIMessageA(void* hwnd, u32 msg, u64 wp, i64 lp) {
  (void)hwnd; (void)msg; (void)wp; (void)lp;
  return 0;
}

int TRT_GUEST_ABI imm_ImmIsUIMessageW(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return imm_ImmIsUIMessageA(hwnd, msg, wp, lp);
}

u32 TRT_GUEST_ABI imm_ImmGetDescriptionA(void* hkl, char* buf, u32 len) {
  (void)hkl; (void)buf; (void)len;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetDescriptionW(void* hkl, u16* buf, u32 len) {
  (void)hkl; (void)buf; (void)len;
  return 0;
}

int TRT_GUEST_ABI imm_ImmGetHotKey(u32 id, u32* modifiers, u32* vk,
                                   void* hkl_out) {
  (void)id;
  if (modifiers) *modifiers = 0;
  if (vk) *vk = 0;
  if (hkl_out) *(void**)hkl_out = nullptr;
  return 0;
}

int TRT_GUEST_ABI imm_ImmProcessKey(void* hwnd, u32 vk, i64 lparam, u64 a,
                                    u64 b) {
  (void)hwnd; (void)vk; (void)lparam; (void)a; (void)b;
  return 0;  // no IME to process the key
}

int TRT_GUEST_ABI imm_ImmTranslateMessage(void* hwnd, u32 msg, u64 wp,
                                          i64 lp) {
  (void)hwnd; (void)msg; (void)wp; (void)lp;
  return 0;  // no IME to translate the message
}

int TRT_GUEST_ABI imm_ImmRequestMessageA(void* himc, u64 wp, i64 lp) {
  (void)himc; (void)wp; (void)lp;
  return 0;
}

int TRT_GUEST_ABI imm_ImmRequestMessageW(void* himc, u64 wp, i64 lp) {
  return imm_ImmRequestMessageA(himc, wp, lp);
}

int TRT_GUEST_ABI imm_ImmGenerateMessage(void* himc) {
  (void)himc;
  return 0;
}

// ---- IME installation / configuration (cannot install an IME on console) ----
void* TRT_GUEST_ABI imm_ImmInstallIMEA(const char* file, const char* layout) {
  (void)file; (void)layout;
  return nullptr;
}

void* TRT_GUEST_ABI imm_ImmInstallIMEW(const u16* file, const u16* layout) {
  (void)file; (void)layout;
  return nullptr;
}

void* TRT_GUEST_ABI imm_ImmLoadIME(void* hkl) {
  (void)hkl;
  return nullptr;
}

int TRT_GUEST_ABI imm_ImmConfigureIMEA(void* hkl, u32 hwnd, u32 mode,
                                       void* data) {
  (void)hkl; (void)hwnd; (void)mode; (void)data;
  return 0;
}

int TRT_GUEST_ABI imm_ImmConfigureIMEW(void* hkl, u32 hwnd, u32 mode,
                                       void* data) {
  return imm_ImmConfigureIMEA(hkl, hwnd, mode, data);
}

int TRT_GUEST_ABI imm_ImmActivateLayout(u32 hkl) {
  (void)hkl;
  return 0;
}

int TRT_GUEST_ABI imm_ImmFreeLayout(u32 hkl) {
  (void)hkl;
  return 0;
}

// ---- register words / dictionary (no IME dictionary exists) ----
int TRT_GUEST_ABI imm_ImmRegisterWordA(void* hkl, const char* reading,
                                       u32 style, const char* word) {
  (void)hkl; (void)reading; (void)style; (void)word;
  return 0;
}

int TRT_GUEST_ABI imm_ImmRegisterWordW(void* hkl, const u16* reading,
                                       u32 style, const u16* word) {
  (void)hkl; (void)reading; (void)style; (void)word;
  return 0;
}

int TRT_GUEST_ABI imm_ImmUnregisterWordA(void* hkl, const char* reading,
                                         u32 style, const char* word) {
  (void)hkl; (void)reading; (void)style; (void)word;
  return 0;
}

int TRT_GUEST_ABI imm_ImmUnregisterWordW(void* hkl, const u16* reading,
                                         u32 style, const u16* word) {
  (void)hkl; (void)reading; (void)style; (void)word;
  return 0;
}

int TRT_GUEST_ABI imm_ImmEnumRegisterWordA(void* hkl, void* callback,
                                           const char* reading, u32 style,
                                           const char* word, void* lparam) {
  (void)hkl; (void)callback; (void)reading; (void)style; (void)word;
  (void)lparam;
  return 0;
}

int TRT_GUEST_ABI imm_ImmEnumRegisterWordW(void* hkl, void* callback,
                                           const u16* reading, u32 style,
                                           const u16* word, void* lparam) {
  (void)hkl; (void)callback; (void)reading; (void)style; (void)word;
  (void)lparam;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetRegisterWordStyleA(void* hkl, u32 count,
                                               void* style) {
  (void)hkl; (void)count; (void)style;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetRegisterWordStyleW(void* hkl, u32 count,
                                               void* style) {
  (void)hkl; (void)count; (void)style;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetImeMenuItemsA(void* himc, u32 flags, u32 type,
                                          void* menu, void* items, u32 size) {
  (void)himc; (void)flags; (void)type; (void)menu; (void)items; (void)size;
  return 0;
}

u32 TRT_GUEST_ABI imm_ImmGetImeMenuItemsW(void* himc, u32 flags, u32 type,
                                          void* menu, void* items, u32 size) {
  return imm_ImmGetImeMenuItemsA(himc, flags, type, menu, items, size);
}

int TRT_GUEST_ABI imm_ImmEscapeA(void* hkl, u32 himc, u32 escape,
                                 void* data) {
  (void)hkl; (void)himc; (void)escape; (void)data;
  return 0;
}

int TRT_GUEST_ABI imm_ImmEscapeW(void* hkl, u32 himc, u32 escape,
                                 void* data) {
  return imm_ImmEscapeA(hkl, himc, escape, data);
}

// ---- soft keyboard ----
int TRT_GUEST_ABI imm_ImmCreateSoftKeyboard(u32 type, u32 hwnd, u32 x,
                                            u32 y) {
  (void)type; (void)hwnd; (void)x; (void)y;
  return 0;
}

int TRT_GUEST_ABI imm_ImmDestroySoftKeyboard(u32 hwnd) {
  (void)hwnd;
  return 0;
}

int TRT_GUEST_ABI imm_ImmShowSoftKeyboard(u32 type, u32 hwnd) {
  (void)type; (void)hwnd;
  return 0;
}

int TRT_GUEST_ABI imm_ImmSimulateHotKey(void* hwnd, u32 hotkey) {
  (void)hwnd; (void)hotkey;
  return 0;
}

// ---- Cicero / Text Services (Wine marks these `stub` in imm32.spec) ----
int TRT_GUEST_ABI imm_CtfImmHideToolbarWnd() { return 1; }
int TRT_GUEST_ABI imm_CtfImmIsCiceroEnabled() { return 0; }
int TRT_GUEST_ABI imm_CtfImmRestoreToolbarWnd(u32 hwnd) {
  (void)hwnd;
  return 1;
}

int trt_bridge_register_imm32(void) {
  static const trt_named_fn k_fns[] = {
      {"ImmGetContext", (void*)&imm_ImmGetContext},
      {"ImmCreateContext", (void*)&imm_ImmCreateContext},
      {"ImmDestroyContext", (void*)&imm_ImmDestroyContext},
      {"ImmAssociateContext", (void*)&imm_ImmAssociateContext},
      {"ImmAssociateContextEx", (void*)&imm_ImmAssociateContextEx},
      {"ImmSetActiveContext", (void*)&imm_ImmSetActiveContext},
      {"ImmReleaseContext", (void*)&imm_ImmReleaseContext},
      {"ImmLockIMC", (void*)&imm_ImmLockIMC},
      {"ImmUnlockIMC", (void*)&imm_ImmUnlockIMC},
      {"ImmGetIMCLockCount", (void*)&imm_ImmGetIMCLockCount},
      {"ImmEnumInputContext", (void*)&imm_ImmEnumInputContext},
      {"ImmCreateIMCC", (void*)&imm_ImmCreateIMCC},
      {"ImmDestroyIMCC", (void*)&imm_ImmDestroyIMCC},
      {"ImmLockIMCC", (void*)&imm_ImmLockIMCC},
      {"ImmUnlockIMCC", (void*)&imm_ImmUnlockIMCC},
      {"ImmGetIMCCSize", (void*)&imm_ImmGetIMCCSize},
      {"ImmGetIMCCLockCount", (void*)&imm_ImmGetIMCCLockCount},
      {"ImmReSizeIMCC", (void*)&imm_ImmReSizeIMCC},
      {"ImmGetProperty", (void*)&imm_ImmGetProperty},
      {"ImmIsUIMessageA", (void*)&imm_ImmIsUIMessageA},
      {"ImmIsUIMessageW", (void*)&imm_ImmIsUIMessageW},
      {"ImmGetCompositionString", (void*)&imm_ImmGetCompositionStringA},
      {"ImmGetCompositionStringW", (void*)&imm_ImmGetCompositionStringW},
      {"ImmGetCompositionStringA", (void*)&imm_ImmGetCompositionStringA},
      {"ImmSetCompositionStringW", (void*)&imm_ImmSetCompositionStringW},
      {"ImmSetCompositionStringA", (void*)&imm_ImmSetCompositionStringA},
      {"ImmNotifyIME", (void*)&imm_ImmNotifyIME},
      {"ImmGetConversionStatus", (void*)&imm_ImmGetConversionStatus},
      {"ImmSetConversionStatus", (void*)&imm_ImmSetConversionStatus},
      {"ImmSetOpenStatus", (void*)&imm_ImmSetOpenStatus},
      {"ImmGetOpenStatus", (void*)&imm_ImmGetOpenStatus},
      {"ImmSetCandidateWindow", (void*)&imm_ImmSetCandidateWindow},
      {"ImmGetCandidateWindow", (void*)&imm_ImmGetCandidateWindow},
      {"ImmSetCompositionWindow", (void*)&imm_ImmSetCompositionWindow},
      {"ImmGetCompositionWindow", (void*)&imm_ImmGetCompositionWindow},
      {"ImmGetCandidateListW", (void*)&imm_ImmGetCandidateListW},
      {"ImmGetCandidateListA", (void*)&imm_ImmGetCandidateListA},
      {"ImmGetCandidateListCountW", (void*)&imm_ImmGetCandidateListCountW},
      {"ImmGetCandidateListCountA", (void*)&imm_ImmGetCandidateListCountA},
      {"ImmGetConversionListA", (void*)&imm_ImmGetConversionListA},
      {"ImmGetConversionListW", (void*)&imm_ImmGetConversionListW},
      {"ImmGetGuideLineA", (void*)&imm_ImmGetGuideLineA},
      {"ImmGetGuideLineW", (void*)&imm_ImmGetGuideLineW},
      {"ImmSetCompositionFontW", (void*)&imm_ImmSetCompositionFontW},
      {"ImmSetCompositionFontA", (void*)&imm_ImmSetCompositionFontA},
      {"ImmGetCompositionFontW", (void*)&imm_ImmGetCompositionFontW},
      {"ImmGetCompositionFontA", (void*)&imm_ImmGetCompositionFontA},
      {"ImmGetStatusWindowPos", (void*)&imm_ImmGetStatusWindowPos},
      {"ImmSetStatusWindowPos", (void*)&imm_ImmSetStatusWindowPos},
      {"ImmGetVirtualKey", (void*)&imm_ImmGetVirtualKey},
      {"ImmIsIME", (void*)&imm_ImmIsIME},
      {"ImmDisableIME", (void*)&imm_ImmDisableIME},
      {"ImmDisableIme", (void*)&imm_ImmDisableIme},
      {"ImmDisableLegacyIME", (void*)&imm_ImmDisableLegacyIME},
      {"ImmDisableTextFrameService", (void*)&imm_ImmDisableTextFrameService},
      {"ImmGetDefaultIMEWnd", (void*)&imm_ImmGetDefaultIMEWnd},
      {"ImmGetIMEFileNameA", (void*)&imm_ImmGetIMEFileNameA},
      {"ImmGetIMEFileNameW", (void*)&imm_ImmGetIMEFileNameW},
      {"ImmGetDescriptionA", (void*)&imm_ImmGetDescriptionA},
      {"ImmGetDescriptionW", (void*)&imm_ImmGetDescriptionW},
      {"ImmGetHotKey", (void*)&imm_ImmGetHotKey},
      {"ImmProcessKey", (void*)&imm_ImmProcessKey},
      {"ImmTranslateMessage", (void*)&imm_ImmTranslateMessage},
      {"ImmRequestMessageA", (void*)&imm_ImmRequestMessageA},
      {"ImmRequestMessageW", (void*)&imm_ImmRequestMessageW},
      {"ImmGenerateMessage", (void*)&imm_ImmGenerateMessage},
      {"ImmInstallIMEA", (void*)&imm_ImmInstallIMEA},
      {"ImmInstallIMEW", (void*)&imm_ImmInstallIMEW},
      {"ImmLoadIME", (void*)&imm_ImmLoadIME},
      {"ImmConfigureIMEA", (void*)&imm_ImmConfigureIMEA},
      {"ImmConfigureIMEW", (void*)&imm_ImmConfigureIMEW},
      {"ImmActivateLayout", (void*)&imm_ImmActivateLayout},
      {"ImmFreeLayout", (void*)&imm_ImmFreeLayout},
      {"ImmRegisterWordA", (void*)&imm_ImmRegisterWordA},
      {"ImmRegisterWordW", (void*)&imm_ImmRegisterWordW},
      {"ImmUnregisterWordA", (void*)&imm_ImmUnregisterWordA},
      {"ImmUnregisterWordW", (void*)&imm_ImmUnregisterWordW},
      {"ImmEnumRegisterWordA", (void*)&imm_ImmEnumRegisterWordA},
      {"ImmEnumRegisterWordW", (void*)&imm_ImmEnumRegisterWordW},
      {"ImmGetRegisterWordStyleA", (void*)&imm_ImmGetRegisterWordStyleA},
      {"ImmGetRegisterWordStyleW", (void*)&imm_ImmGetRegisterWordStyleW},
      {"ImmGetImeMenuItemsA", (void*)&imm_ImmGetImeMenuItemsA},
      {"ImmGetImeMenuItemsW", (void*)&imm_ImmGetImeMenuItemsW},
      {"ImmEscapeA", (void*)&imm_ImmEscapeA},
      {"ImmEscapeW", (void*)&imm_ImmEscapeW},
      {"ImmCreateSoftKeyboard", (void*)&imm_ImmCreateSoftKeyboard},
      {"ImmDestroySoftKeyboard", (void*)&imm_ImmDestroySoftKeyboard},
      {"ImmShowSoftKeyboard", (void*)&imm_ImmShowSoftKeyboard},
      {"ImmSimulateHotKey", (void*)&imm_ImmSimulateHotKey},
      {"CtfImmHideToolbarWnd", (void*)&imm_CtfImmHideToolbarWnd},
      {"CtfImmIsCiceroEnabled", (void*)&imm_CtfImmIsCiceroEnabled},
      {"CtfImmRestoreToolbarWnd", (void*)&imm_CtfImmRestoreToolbarWnd},
      // Wine `stub` entries in imm32.spec: exported, unimplemented in Wine.
  };
  trt_module_register("imm32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
