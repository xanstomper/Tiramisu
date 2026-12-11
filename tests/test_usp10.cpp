// tiramisu/tests/test_usp10.cpp
// Uniscribe bridge: real itemization (Wine script ranges), compact bidi,
// UAX#14 line breaking, expanded script properties, missing exports.
#include "../src/trt/trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using usp_ScriptItemize_t = i32 (TRT_GUEST_ABI *)(const u16* chars, i32 cInChars, i32 cMaxItems, const void*, const void*, void* items_v, i32* pcItems);
static usp_ScriptItemize_t usp_ScriptItemize = nullptr;
using usp_ScriptItemizeOpenType_t = i32 (TRT_GUEST_ABI *)(const u16* chars, i32 cInChars, i32 cMaxItems, const void*, const void*, void* items_v, void* tags_v, i32* pcItems);
static usp_ScriptItemizeOpenType_t usp_ScriptItemizeOpenType = nullptr;
using usp_ScriptLayout_t = i32 (TRT_GUEST_ABI *)(i32 cRuns, const u8* pbLevel, i32* v2l, i32* l2v);
static usp_ScriptLayout_t usp_ScriptLayout = nullptr;
using usp_ScriptBreak_t = i32 (TRT_GUEST_ABI *)(const u16* chars, i32 cChars, const void*, u8* psla);
static usp_ScriptBreak_t usp_ScriptBreak = nullptr;
using usp_ScriptIsComplex_t = i32 (TRT_GUEST_ABI *)(const u16* chars, i32 cChars, u32 flags);
static usp_ScriptIsComplex_t usp_ScriptIsComplex = nullptr;
using usp_ScriptGetProperties_t = i32 (TRT_GUEST_ABI *)(const void*** ppSp, i32* piNum);
static usp_ScriptGetProperties_t usp_ScriptGetProperties = nullptr;
using usp_LpkPresent_t = i32 (TRT_GUEST_ABI *)();
static usp_LpkPresent_t usp_LpkPresent = nullptr;
using usp_ScriptGetFontScriptTags_t = i32 (TRT_GUEST_ABI *)(void*, void*, void*, i32, u32*, i32*);
static usp_ScriptGetFontScriptTags_t usp_ScriptGetFontScriptTags = nullptr;
using usp_UspAllocCache_t = void* (TRT_GUEST_ABI *)();
static usp_UspAllocCache_t usp_UspAllocCache = nullptr;
using usp_UspAllocTemp_t = void* (TRT_GUEST_ABI *)(u32 size);
static usp_UspAllocTemp_t usp_UspAllocTemp = nullptr;
using usp_UspFreeMem_t = void (TRT_GUEST_ABI *)(void* p);
static usp_UspFreeMem_t usp_UspFreeMem = nullptr;
using usp_ScriptStringAnalyse_t = i32 (TRT_GUEST_ABI *)(void*, const void* pString, i32 cString, i32, i32, u32, i32, void*, void*, const i32* piDx, void*, const u8*, void** pssa);
static usp_ScriptStringAnalyse_t usp_ScriptStringAnalyse = nullptr;
using usp_ScriptStringFree_t = i32 (TRT_GUEST_ABI *)(void** pssa);
static usp_ScriptStringFree_t usp_ScriptStringFree = nullptr;
using usp_ScriptStringGetOrder_t = i32 (TRT_GUEST_ABI *)(void* ssa, u32* order_out);
static usp_ScriptStringGetOrder_t usp_ScriptStringGetOrder = nullptr;
static void resolve_test_fns() {
  usp_ScriptItemize = (usp_ScriptItemize_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptItemize", 0);
  usp_ScriptItemizeOpenType = (usp_ScriptItemizeOpenType_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptItemizeOpenType", 0);
  usp_ScriptLayout = (usp_ScriptLayout_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptLayout", 0);
  usp_ScriptBreak = (usp_ScriptBreak_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptBreak", 0);
  usp_ScriptIsComplex = (usp_ScriptIsComplex_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptIsComplex", 0);
  usp_ScriptGetProperties = (usp_ScriptGetProperties_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptGetProperties", 0);
  usp_LpkPresent = (usp_LpkPresent_t)trt_resolve_module(nullptr, "usp10.dll", "LpkPresent", 0);
  usp_ScriptGetFontScriptTags = (usp_ScriptGetFontScriptTags_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptGetFontScriptTags", 0);
  usp_UspAllocCache = (usp_UspAllocCache_t)trt_resolve_module(nullptr, "usp10.dll", "UspAllocCache", 0);
  usp_UspAllocTemp = (usp_UspAllocTemp_t)trt_resolve_module(nullptr, "usp10.dll", "UspAllocTemp", 0);
  usp_UspFreeMem = (usp_UspFreeMem_t)trt_resolve_module(nullptr, "usp10.dll", "UspFreeMem", 0);
  usp_ScriptStringAnalyse = (usp_ScriptStringAnalyse_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptStringAnalyse", 0);
  usp_ScriptStringFree = (usp_ScriptStringFree_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptStringFree", 0);
  usp_ScriptStringGetOrder = (usp_ScriptStringGetOrder_t)trt_resolve_module(nullptr, "usp10.dll", "ScriptStringGetOrder", 0);
}

// SCRIPT_ITEM layout in the bridge (see bridge_sys_extras.cpp).
struct item {
  i32 iCharPos;
  u16 analysis_word;  // eScript bits 0-9, fRTL bit 10, fLayoutRTL bit 11, fLogicalOrder bit 14
  u16 state_word;     // uBidiLevel bits 0-4
};
static_assert(sizeof(item) == 8, "SCRIPT_ITEM size");

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

// ASCII -> UTF-16 helper (tests use BMP text only).
static size_t u16_from_ascii(const char* s, u16* out, size_t cap) {
  size_t n = 0;
  while (s[n] && n < cap) { out[n] = (u16)(unsigned char)s[n]; ++n; }
  return n;
}

int main() {
  trt_backend be{nullptr, nullptr, nullptr, nullptr, nullptr};
  trt_bridge_boot(&be);
  resolve_test_fns();
  printf("tiramisu usp10 test\n");

  // --- ScriptItemize: Latin / Arabic / Hebrew / digits split correctly ---
  {
    // "abc 123" -> Latin, then Numeric (digits), 2 items.
    u16 str[16];
    size_t n = u16_from_ascii("abc 123", str, 16);
    item items[8] = {};
    i32 n_items = 0;
    i32 hr = usp_ScriptItemize(str, (i32)n, 8, nullptr, nullptr, items, &n_items);
    CHECK(hr == 0 && n_items == 2, "Itemize splits Latin + digits into 2 items");
    CHECK(n_items == 2 && (items[0].analysis_word & 0x3ffu) == 0x01u,
          "Itemize first item is Latin (0x01)");
    CHECK(n_items == 2 && (items[1].analysis_word & 0x3ffu) == 0x03u,
          "Itemize second item is Numeric (0x03)");
    CHECK(n_items == 2 && items[0].iCharPos == 0 && items[1].iCharPos == 4,
          "Itemize item boundaries at the digit run");
    CHECK(n_items == 2 && items[2].iCharPos == (i32)n, "Itemize terminator at end");
  }
  {
    // Arabic text (U+0627 U+0644 U+0633 U+0627 U+0645 = "salam") -> one RTL item.
    u16 str[] = {0x0627, 0x0644, 0x0633, 0x0627, 0x0645};
    item items[8] = {};
    i32 n_items = 0;
    i32 hr = usp_ScriptItemize(str, 5, 8, nullptr, nullptr, items, &n_items);
    CHECK(hr == 0 && n_items == 1, "Itemize Arabic is a single item");
    CHECK(n_items == 1 && (items[0].analysis_word & 0x3ffu) == 0x06u,
          "Itemize Arabic item is script 0x06");
    CHECK(n_items == 1 && (items[0].analysis_word & (1u << 10)) != 0,
          "Itemize Arabic item has fRTL set");
    CHECK(n_items == 1 && (items[0].state_word & 0x1fu) == 1,
          "Itemize Arabic item has bidi level 1");
  }
  {
    // Hebrew (U+05E9 U+05DC U+05D5 U+05DD) -> one RTL item, script 0x08.
    u16 str[] = {0x05e9, 0x05dc, 0x05d5, 0x05dd};
    item items[8] = {};
    i32 n_items = 0;
    i32 hr = usp_ScriptItemize(str, 4, 8, nullptr, nullptr, items, &n_items);
    CHECK(hr == 0 && n_items == 1 && (items[0].analysis_word & 0x3ffu) == 0x08u &&
              (items[0].analysis_word & (1u << 10)) != 0,
          "Itemize Hebrew is a single RTL item (0x08)");
  }
  {
    // Mixed "abc" + Arabic + "def": 3 items, middle one RTL.
    u16 str[] = {'a', 'b', 'c', 0x0627, 0x0644, 'd', 'e', 'f'};
    item items[8] = {};
    i32 n_items = 0;
    i32 hr = usp_ScriptItemize(str, 8, 8, nullptr, nullptr, items, &n_items);
    CHECK(hr == 0 && n_items == 3, "Itemize mixed Latin/Arabic/Latin is 3 items");
    CHECK(n_items == 3 && items[0].iCharPos == 0 && items[1].iCharPos == 3 &&
              items[2].iCharPos == 5 && items[3].iCharPos == 8,
          "Itemize mixed item boundaries are 0/3/5/8");
    CHECK(n_items == 3 && (items[1].analysis_word & (1u << 10)) != 0 &&
              (items[0].analysis_word & (1u << 10)) == 0 &&
              (items[2].analysis_word & (1u << 10)) == 0,
          "Itemize only the Arabic item is RTL");
  }
  {
    // Too few item slots -> E_OUTOFMEMORY (0x8007000E).
    u16 str[] = {'a', 0x0627, 'b', 0x05e9, 'c'};
    item items[8] = {};
    i32 n_items = 0;
    i32 hr = usp_ScriptItemize(str, 5, 2, nullptr, nullptr, items, &n_items);
    CHECK(hr == (i32)0x8007000Eu, "Itemize returns E_OUTOFMEMORY when the buffer is too small");
    // Empty string -> one empty item (tolerant; Wine returns E_INVALIDARG).
    item items2[2] = {};
    i32 n2 = 0;
    i32 hr2 = usp_ScriptItemize(str, 0, 2, nullptr, nullptr, items2, &n2);
    CHECK(hr2 == 0 && n2 == 1, "Itemize empty string yields one empty item");
  }
  {
    // ScriptItemizeOpenType mirrors Itemize and fills script tags.
    u16 str[] = {'a', 'b', 0x0627, 0x0644};
    item items[8] = {};
    u32 tags[8] = {};
    i32 n_items = 0;
    i32 hr = usp_ScriptItemizeOpenType(str, 4, 8, nullptr, nullptr, items, tags, &n_items);
    CHECK(hr == 0 && n_items == 2, "ItemizeOpenType splits Latin + Arabic");
    CHECK(n_items == 2 && tags[0] != 0 && tags[1] != 0,
          "ItemizeOpenType fills non-zero script tags");
  }

  // --- ScriptLayout: compact bidi ---
  {
    // Levels [0,1,1,0]: the RTL run reverses: visual order 0,2,1,3.
    u8 levels[] = {0, 1, 1, 0};
    i32 v2l[4] = {}, l2v[4] = {};
    i32 hr = usp_ScriptLayout(4, levels, v2l, l2v);
    CHECK(hr == 0 && v2l[0] == 0 && v2l[1] == 2 && v2l[2] == 1 && v2l[3] == 3,
          "Layout reverses an RTL run (visual 0,2,1,3)");
    CHECK(l2v[0] == 0 && l2v[1] == 2 && l2v[2] == 1 && l2v[3] == 3,
          "Layout logical->visual is the inverse");
    // No levels -> identity.
    i32 v2l2[3] = {}, l2v2[3] = {};
    CHECK(usp_ScriptLayout(3, nullptr, v2l2, l2v2) == 0 && v2l2[1] == 1,
          "Layout with no levels is identity");
  }

  // --- ScriptBreak: UAX#14 subset ---
  {
    u16 str[16];
    size_t n = u16_from_ascii("a b-c", str, 16);
    u8 attr[16] = {};
    i32 hr = usp_ScriptBreak(str, (i32)n, nullptr, attr);
    CHECK(hr == 0, "Break returns S_OK");
    // ' ' (index 1): fWhiteSpace|fSoftBreak; 'b' (index 2): fWordStop;
    // '-' (index 3): fCharStop only; 'c' (index 4): fSoftBreak (after hyphen).
    CHECK((attr[1] & 0x03u) == 0x03u, "Break marks a space as whitespace + soft break");
    CHECK((attr[2] & 0x08u) != 0, "Break marks the word start after a space");
    CHECK((attr[4] & 0x01u) != 0, "Break marks a soft break after a hyphen");
    // CJK ideograph: break before and after.
    u16 cjk[] = {'a', 0x4e2d, 'b'};
    u8 attr2[3] = {};
    CHECK(usp_ScriptBreak(cjk, 3, nullptr, attr2) == 0 &&
              (attr2[1] & 0x01u) != 0 && (attr2[2] & 0x01u) != 0,
          "Break marks soft breaks around a CJK ideograph");
  }

  // --- ScriptIsComplex ---
  {
    u16 latin[8];
    size_t n = u16_from_ascii("hello", latin, 8);
    CHECK(usp_ScriptIsComplex(latin, (i32)n, 0) == 0, "IsComplex returns 0 for Latin");
    u16 arabic[] = {0x0627, 0x0644};
    CHECK(usp_ScriptIsComplex(arabic, 2, 0) == 1, "IsComplex returns 1 for Arabic");
    u16 deva[] = {0x0905, 0x0906};
    CHECK(usp_ScriptIsComplex(deva, 2, 0) == 1, "IsComplex returns 1 for Devanagari");
  }

  // --- ScriptGetProperties: 0x52 entries ---
  {
    const void** sp = nullptr;
    i32 n = 0;
    CHECK(usp_ScriptGetProperties(&sp, &n) == 0 && n == 0x52 && sp != nullptr,
          "GetProperties reports 0x52 scripts");
    // Entry 0x06 (Arabic) has fComplex (word0 bit 17); entry 0x03 (Numeric)
    // has fNumeric (bit 16); entry 0x01 (Latin) has neither.
    const u32* arabic = (const u32*)sp[0x06];
    const u32* numeric = (const u32*)sp[0x03];
    const u32* latin = (const u32*)sp[0x01];
    CHECK((arabic[0] & (1u << 17)) != 0, "GetProperties Arabic entry has fComplex");
    CHECK((numeric[0] & (1u << 16)) != 0, "GetProperties Numeric entry has fNumeric");
    CHECK((latin[0] & ((1u << 16) | (1u << 17))) == 0,
          "GetProperties Latin entry has neither fNumeric nor fComplex");
  }

  // --- Missing exports ---
  {
    CHECK(usp_LpkPresent() == 1, "LpkPresent returns TRUE");
    u32 tag = 0;
    i32 nt = 0;
    CHECK(usp_ScriptGetFontScriptTags(nullptr, nullptr, nullptr, 0, &tag, &nt) ==
              (i32)0x80004001u,
          "ScriptGetFontScriptTags returns E_NOTIMPL honestly");
    void* cache = usp_UspAllocCache();
    CHECK(cache != nullptr, "UspAllocCache returns a block");
    void* tmp = usp_UspAllocTemp(32);
    CHECK(tmp != nullptr, "UspAllocTemp returns a block");
    usp_UspFreeMem(tmp);
    usp_UspFreeMem(cache);
  }

  // --- ScriptStringAnalyse: real breaks + bidi order ---
  {
    // "ab" + Arabic "sal" + "cd": order should be visual->logical with the
    // Arabic run reversed: visual positions 0,1 = a,b; 2,3,4 = reversed
    // Arabic (logical 4,3,2); 5,6 = c,d. So order = {0,1,4,3,2,5,6}.
    u16 str[] = {'a', 'b', 0x0627, 0x0644, 0x0633, 'c', 'd'};
    void* ssa = nullptr;
    i32 hr = usp_ScriptStringAnalyse(nullptr, str, 7, 0, 0, 0, 0, nullptr, nullptr,
                                     nullptr, nullptr, nullptr, &ssa);
    CHECK(hr == 0 && ssa != nullptr, "StringAnalyse succeeds on mixed text");
    if (ssa) {
      u32 order[7] = {};
      CHECK(usp_ScriptStringGetOrder(ssa, order) == 0, "StringGetOrder succeeds");
      CHECK(order[0] == 0 && order[1] == 1 && order[2] == 4 && order[3] == 3 &&
                order[4] == 2 && order[5] == 5 && order[6] == 6,
            "StringGetOrder reverses the RTL run (0,1,4,3,2,5,6)");
      usp_ScriptStringFree(&ssa);
      CHECK(ssa == nullptr, "StringFree nulls the analysis");
    }
  }

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
