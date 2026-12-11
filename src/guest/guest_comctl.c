// tiramisu/src/guest/guest_comctl.c
// Proves the comctl32 bridge: the boot-time common-controls acceptance a
// dialog-based game runs. Returns a bitmask:
//   0x01 InitCommonControls() ran (no crash, returns nothing)
//   0x02 InitCommonControlsEx(ICC_BAR_CLASSES) -> TRUE
//   0x04 InitCommonControlsEx(ICC_STANDARD_CLASSES|ICC_DATE_CLASSES) -> TRUE
//   0x08 InitCommonControlsEx(NULL) -> FALSE (fail-visible)
// The dwICC flags must appear in the host log (checked host-side by the
// log observer in tests/test_comctl.cpp).
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned long long u64;
typedef int i32;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

__attribute__((dllimport)) void GSTD InitCommonControls(void);

// INITCOMMONCONTROLSEX (x64): dwSize u32, dwICC u32
struct iccx { u32 dwSize; u32 dwICC; };

__attribute__((dllimport)) i32 GSTD InitCommonControlsEx(const struct iccx* c);

__attribute__((dllimport)) void* GSTD ImageList_Create(i32 cx, i32 cy, u32 flags,
                                                i32 initial, i32 grow);
__attribute__((dllimport)) i32 GSTD ImageList_Destroy(void* himl);
__attribute__((dllimport)) i32 GSTD ImageList_Add(void* himl, void* hbm, void* mask);
__attribute__((dllimport)) i32 GSTD ImageList_GetImageCount(void* himl);
__attribute__((dllimport)) i32 GSTD ImageList_GetIconSize(void* himl, i32* cx, i32* cy);
__attribute__((dllimport)) i32 GSTD ImageList_SetIconSize(void* himl, i32 cx, i32 cy);
__attribute__((dllimport)) void* GSTD ImageList_GetIcon(void* himl, i32 i, u32 flags);
__attribute__((dllimport)) i32 GSTD ImageList_GetImageInfo(void* himl, i32 i, void* info);
__attribute__((dllimport)) i32 GSTD ImageList_ReplaceIcon(void* himl, i32 i, void* hicon);
__attribute__((dllimport)) i32 GSTD ImageList_Remove(void* himl, i32 i);
__attribute__((dllimport)) u32 GSTD ImageList_GetBkColor(void* himl);
__attribute__((dllimport)) u32 GSTD ImageList_SetBkColor(void* himl, u32 clr);
__attribute__((dllimport)) i32 GSTD ImageList_BeginDrag(void* himl, i32 track,
                                                  i32 dx, i32 dy);
__attribute__((dllimport)) i32 GSTD ImageList_DragEnter(void* hwnd, i32 x, i32 y);
__attribute__((dllimport)) i32 GSTD ImageList_DragMove(i32 x, i32 y);
__attribute__((dllimport)) i32 GSTD ImageList_DragLeave(void* hwnd);
__attribute__((dllimport)) void GSTD ImageList_EndDrag(void);
__attribute__((dllimport)) i32 GSTD ImageList_Draw(void* himl, i32 i, void* hdc,
                                             i32 x, i32 y, u32 style);
__attribute__((dllimport)) i32 GSTD ImageList_DrawEx(void* himl, i32 i, void* hdc,
                                               i32 x, i32 y, i32 dx, i32 dy,
                                               u32 bk, u32 fg, u32 style);

// IMAGEINFO (x64): hbmImage@0, hbmMask@8, Unused1@16, Unused2@20,
// rcImage RECT@24 (left, top, right, bottom). 40 bytes.
struct imageinfo { void* hbmImage; void* hbmMask; i32 u1; i32 u2;
                   i32 left; i32 top; i32 right; i32 bottom; };

u32 GSTD guest_comctl_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // 1. the classic no-arg call
  InitCommonControls();
  bits |= 0x01u;

  // 2. the OrTMM-shaped call (ordinal #380 on x64 — the .def imports the
  //    NAME, the corpus PE imports the ORDINAL; both bind to the bridge)
  struct iccx bar;
  bar.dwSize = 8;
  bar.dwICC = 0x00000004u /*ICC_BAR_CLASSES*/;
  if (InitCommonControlsEx(&bar) == 1) bits |= 0x02u;

  // 3. multi-flag request
  struct iccx multi;
  multi.dwSize = 8;
  multi.dwICC = 0x00004000u /*ICC_STANDARD_CLASSES*/ |
                0x00000100u /*ICC_DATE_CLASSES*/;
  if (InitCommonControlsEx(&multi) == 1) bits |= 0x04u;

  // 4. NULL fails visibly (FALSE, never silent success)
  if (InitCommonControlsEx(0) == 0) bits |= 0x08u;

  // 5. ImageList_Create returns a real list handle
  void* himl = ImageList_Create(32, 32, 0x1 /*ILC_COLOR*/, 4, 4);
  if (himl) bits |= 0x10u;

  if (himl) {
    // 6. Add + count + default cell size
    i32 idx = ImageList_Add(himl, 0, 0);
    i32 cx = 0, cy = 0;
    if (idx == 0 && ImageList_GetImageCount(himl) == 1 &&
        ImageList_GetIconSize(himl, &cx, &cy) == 1 && cx == 32 && cy == 32)
      bits |= 0x20u;

    // 7. SetIconSize changes the cell
    if (ImageList_SetIconSize(himl, 16, 16) == 1 &&
        ImageList_GetIconSize(himl, &cx, &cy) == 1 && cx == 16 && cy == 16)
      bits |= 0x40u;

    // 8. GetIcon + GetImageInfo (rcImage matches the 16x16 cell)
    void* ico = ImageList_GetIcon(himl, 0, 0);
    struct imageinfo ii;
    if (ico && ImageList_GetImageInfo(himl, 0, &ii) == 1 &&
        ii.left == 0 && ii.top == 0 && ii.right == 16 && ii.bottom == 16)
      bits |= 0x80u;

    // 9. ReplaceIcon then Remove empties the list
    if (ImageList_ReplaceIcon(himl, 0, ico) == 0 &&
        ImageList_Remove(himl, 0) == 1 &&
        ImageList_GetImageCount(himl) == 0)
      bits |= 0x100u;

    // 10. BkColor: first Set returns CLR_NONE, Get returns the new colour
    if (ImageList_SetBkColor(himl, 0x0000FF00u) == 0xFFFFFFFFu &&
        ImageList_GetBkColor(himl) == 0x0000FF00u)
      bits |= 0x200u;

    // 11. drag sequence on a fresh image
    if (ImageList_Add(himl, 0, 0) == 0 &&
        ImageList_BeginDrag(himl, 0, 0, 0) == 1 &&
        ImageList_DragEnter(0, 10, 20) == 1 &&
        ImageList_DragMove(30, 40) == 1 &&
        ImageList_DragLeave(0) == 1) {
      ImageList_EndDrag();
      bits |= 0x400u;
    }

    // 12. Draw/DrawEx accept a valid index, Destroy frees the list
    if (ImageList_Draw(himl, 0, 0, 0, 0, 0) == 1 &&
        ImageList_DrawEx(himl, 0, 0, 0, 0, 16, 16, 0xFFFFFFFFu, 0, 0) == 1 &&
        ImageList_Destroy(himl) == 1)
      bits |= 0x800u;
  }

  return bits;
}
