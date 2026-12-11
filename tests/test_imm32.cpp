// tiramisu/tests/test_imm32.cpp
// Imm32 (Input Method Manager) bridge: real context / IMCC store, honest
// no-IME answers. Direct host-side calls into the bridge functions.
#include "../src/trt/trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
int trt_bridge_register_imm32(void);

void* TRT_GUEST_ABI imm_ImmGetContext(void* hwnd);
void* TRT_GUEST_ABI imm_ImmCreateContext();
int TRT_GUEST_ABI imm_ImmDestroyContext(void* himc);
void* TRT_GUEST_ABI imm_ImmAssociateContext(void* hwnd, void* himc);
int TRT_GUEST_ABI imm_ImmReleaseContext(void* hwnd, void* himc);
void* TRT_GUEST_ABI imm_ImmLockIMC(void* himc);
int TRT_GUEST_ABI imm_ImmUnlockIMC(void* himc);
u32 TRT_GUEST_ABI imm_ImmGetIMCLockCount(void* himc);
void* TRT_GUEST_ABI imm_ImmCreateIMCC(u32 size);
int TRT_GUEST_ABI imm_ImmDestroyIMCC(void* himcc);
void* TRT_GUEST_ABI imm_ImmLockIMCC(void* himcc);
int TRT_GUEST_ABI imm_ImmUnlockIMCC(void* himcc);
u32 TRT_GUEST_ABI imm_ImmGetIMCCSize(void* himcc);
u32 TRT_GUEST_ABI imm_ImmGetIMCCLockCount(void* himcc);
void* TRT_GUEST_ABI imm_ImmReSizeIMCC(void* himcc, u32 size);
i32 TRT_GUEST_ABI imm_ImmGetCompositionStringW(void* himc, u32 index, void* buf, u32 len);
int TRT_GUEST_ABI imm_ImmGetConversionStatus(void* himc, u32* conv, u32* sentence);
int TRT_GUEST_ABI imm_ImmSetConversionStatus(void* himc, u32 conversion, u32 sentence);
int TRT_GUEST_ABI imm_ImmSetOpenStatus(void* himc, int open);
int TRT_GUEST_ABI imm_ImmGetOpenStatus(void* himc);
int TRT_GUEST_ABI imm_ImmSetCandidateWindow(void* himc, const void* cand);
int TRT_GUEST_ABI imm_ImmGetCandidateWindow(void* himc, u32 de_index, void* cand_out);
int TRT_GUEST_ABI imm_ImmSetCompositionWindow(void* himc, const void* form);
int TRT_GUEST_ABI imm_ImmGetCompositionWindow(void* himc, void* form_out);
int TRT_GUEST_ABI imm_ImmSetCompositionFontW(void* himc, const void* lf);
int TRT_GUEST_ABI imm_ImmGetCompositionFontW(void* himc, void* lf_out);
int TRT_GUEST_ABI imm_ImmGetStatusWindowPos(void* himc, void* pos_out);
int TRT_GUEST_ABI imm_ImmSetStatusWindowPos(void* himc, const void* pos);
u32 TRT_GUEST_ABI imm_ImmGetCandidateListCountW(void* himc, u32* count_out);
int TRT_GUEST_ABI imm_ImmGetVirtualKey(void* hwnd);
int TRT_GUEST_ABI imm_ImmIsIME(void* hkl);
int TRT_GUEST_ABI imm_ImmDisableIME(u32 id_thread);
}

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

int main() {
  trt_backend be{nullptr, nullptr, nullptr, nullptr, nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_imm32();
  printf("tiramisu imm32 test\n");

  void* hwnd1 = (void*)0x1001;
  void* hwnd2 = (void*)0x1002;

  // Default context: ImmGetContext returns a real context, not NULL.
  void* def1 = imm_ImmGetContext(hwnd1);
  void* def2 = imm_ImmGetContext(hwnd2);
  CHECK(def1 != nullptr && def1 == def2, "ImmGetContext returns the shared default context");
  CHECK(((u64)def1 & 0xFFFF0000u) == 0x494D0000u, "default context handle is tagged 0x494D....");

  // Create / destroy a real context.
  void* himc = imm_ImmCreateContext();
  CHECK(himc != nullptr && himc != def1, "ImmCreateContext returns a distinct handle");
  CHECK(((u64)himc & 0xFFFF0000u) == 0x494D0000u, "created context handle is tagged");

  // Associate: old context comes back, GetContext then returns the new one.
  void* old = imm_ImmAssociateContext(hwnd1, himc);
  CHECK(old == def1, "ImmAssociateContext returns the previous context");
  CHECK(imm_ImmGetContext(hwnd1) == himc, "ImmGetContext returns the associated context");
  CHECK(imm_ImmGetContext(hwnd2) == def1, "other windows keep the default context");
  CHECK(imm_ImmReleaseContext(hwnd1, himc) == 1, "ImmReleaseContext succeeds");

  // IMC lock: returns a real INPUTCONTEXT pointer; lock count tracks.
  void* imc = imm_ImmLockIMC(himc);
  CHECK(imc != nullptr, "ImmLockIMC returns a pointer");
  CHECK(imm_ImmGetIMCLockCount(himc) == 1, "IMC lock count is 1 after lock");
  CHECK(imm_ImmUnlockIMC(himc) == 1, "ImmUnlockIMC succeeds");
  CHECK(imm_ImmGetIMCLockCount(himc) == 0, "IMC lock count is 0 after unlock");

  // IMCC heap blocks: alloc / size / lock round-trip / resize / destroy.
  void* himcc = imm_ImmCreateIMCC(64);
  CHECK(himcc != nullptr, "ImmCreateIMCC returns a handle");
  CHECK(((u64)himcc & 0xFFFF0000u) == 0x43430000u, "IMCC handle is tagged 0x4343....");
  CHECK(imm_ImmGetIMCCSize(himcc) == 64, "ImmGetIMCCSize returns the requested size");
  u32* block = (u32*)imm_ImmLockIMCC(himcc);
  CHECK(block != nullptr, "ImmLockIMCC returns a pointer");
  CHECK(imm_ImmGetIMCCLockCount(himcc) == 1, "IMCC lock count is 1 after lock");
  block[0] = 0xDEADBEEFu;
  CHECK(imm_ImmUnlockIMCC(himcc) == 1, "ImmUnlockIMCC succeeds");
  CHECK(imm_ImmGetIMCCLockCount(himcc) == 0, "IMCC lock count is 0 after unlock");
  void* resized = imm_ImmReSizeIMCC(himcc, 128);
  CHECK(resized == himcc, "ImmReSizeIMCC keeps the handle");
  CHECK(imm_ImmGetIMCCSize(himcc) == 128, "ImmGetIMCCSize reflects the resize");
  CHECK(imm_ImmDestroyIMCC(himcc) == 1, "ImmDestroyIMCC succeeds");

  // No composition data exists with no IME: returns 0, not -1.
  CHECK(imm_ImmGetCompositionStringW(himc, 0x0008u /*GCS_COMPSTR*/, nullptr, 0) == 0,
        "ImmGetCompositionStringW returns 0 with no composition");

  // Conversion / sentence / open status round-trips.
  CHECK(imm_ImmSetConversionStatus(himc, 0x0001u, 0x0002u) == 1, "ImmSetConversionStatus succeeds");
  u32 conv = 0, sent = 0;
  CHECK(imm_ImmGetConversionStatus(himc, &conv, &sent) == 1 && conv == 0x0001u && sent == 0x0002u,
        "ImmGetConversionStatus returns the stored values");
  CHECK(imm_ImmSetOpenStatus(himc, 1) == 1 && imm_ImmGetOpenStatus(himc) == 1,
        "ImmSetOpenStatus/ImmGetOpenStatus round-trips");

  // Candidate (32-byte) / composition (28-byte) window round-trips.
  u8 cand[32] = {};
  *(u32*)cand = 0;  // dwIndex
  *(u32*)(cand + 4) = 0x0001u;  // dwStyle
  *(i32*)(cand + 8) = 11; *(i32*)(cand + 12) = 22;  // ptCurrentPos
  CHECK(imm_ImmSetCandidateWindow(himc, cand) == 1, "ImmSetCandidateWindow succeeds");
  u8 cand_out[32] = {};
  CHECK(imm_ImmGetCandidateWindow(himc, 0, cand_out) == 1 &&
            *(i32*)(cand_out + 8) == 11 && *(i32*)(cand_out + 12) == 22,
        "ImmGetCandidateWindow returns the stored window");
  u8 form[28] = {};
  *(u32*)form = 0x0020u;  // CFS_POINT
  *(i32*)(form + 4) = 33; *(i32*)(form + 8) = 44;  // ptCurrentPos
  CHECK(imm_ImmSetCompositionWindow(himc, form) == 1, "ImmSetCompositionWindow succeeds");
  u8 form_out[28] = {};
  CHECK(imm_ImmGetCompositionWindow(himc, form_out) == 1 &&
            *(i32*)(form_out + 4) == 33 && *(i32*)(form_out + 8) == 44,
        "ImmGetCompositionWindow returns the stored form");

  // Composition font round-trip (LOGFONTW, 92 bytes).
  u8 lf[92] = {};
  *(i32*)lf = 24;  // lfHeight
  CHECK(imm_ImmSetCompositionFontW(himc, lf) == 1, "ImmSetCompositionFontW succeeds");
  u8 lf_out[92] = {};
  CHECK(imm_ImmGetCompositionFontW(himc, lf_out) == 1 && *(i32*)lf_out == 24,
        "ImmGetCompositionFontW returns the stored font");

  // Status window position round-trip (POINT, 8 bytes).
  i32 pos[2] = {7, 8};
  CHECK(imm_ImmSetStatusWindowPos(himc, pos) == 1, "ImmSetStatusWindowPos succeeds");
  i32 pos_out[2] = {};
  CHECK(imm_ImmGetStatusWindowPos(himc, pos_out) == 1 && pos_out[0] == 7 && pos_out[1] == 8,
        "ImmGetStatusWindowPos returns the stored position");

  // Candidate lists are empty with no IME; no-IME queries answer honestly.
  u32 cand_count = 99;
  CHECK(imm_ImmGetCandidateListCountW(himc, &cand_count) == 0 && cand_count == 0,
        "ImmGetCandidateListCountW reports zero candidates");
  CHECK(imm_ImmGetVirtualKey(hwnd1) == 0, "ImmGetVirtualKey returns 0 with no IME");
  CHECK(imm_ImmIsIME(nullptr) == 0, "ImmIsIME returns 0 (no IME installed)");
  CHECK(imm_ImmDisableIME(0) == 1, "ImmDisableIME succeeds");

  // Restore the default context, then destroy the created one.
  CHECK(imm_ImmAssociateContext(hwnd1, def1) == himc, "ImmAssociateContext restores the default");
  CHECK(imm_ImmGetContext(hwnd1) == def1, "context restored to default");
  CHECK(imm_ImmDestroyContext(himc) == 1, "ImmDestroyContext succeeds");

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
