// tiramisu/tests/test_input.cpp
// Offline proof for the input bridge: host feed -> user32 getters + pump.
#include "../src/trt/input.h"
#include "../src/host/cursor_policy.h"
#include "../src/host/cursor_art.h"
#include "../src/host/input_policy.h"
#include "../src/trt/pe.h"  // TRT_STDCALL: these are guest-ABI bridge fns —
                            // the local declaration MUST match the
                            // definition's convention or the arguments
                            // arrive in the wrong registers (STAGE 6)

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "../src/trt/pad_remap.h"

// Test double for the settings weak hook input.cpp resolves: off (0)
// means identity, exactly like a binary without settings.cpp linked.
static trt_pad_remap_cfg g_test_remap = trt_pad_remap_identity();
static bool g_test_remap_on = false;
extern "C" int trt_settings_pad_remap_cfg(trt_pad_remap_cfg* out) {
  if (!g_test_remap_on || !out) return 0;
  *out = g_test_remap;
  return 1;
}

extern "C" {
u16 TRT_STDCALL trt_RegisterClassExW(const void*);
void* TRT_STDCALL trt_CreateWindowExW(u32, const u16*, const u16*, u32,
                                     int, int, int, int, void*, void*, void*, void*);
void* TRT_STDCALL trt_SetFocus(void*);
void* TRT_STDCALL trt_GetFocus(void);
void* TRT_STDCALL trt_GetForegroundWindow(void);
int TRT_STDCALL trt_ShowWindow(void*, int);
int TRT_STDCALL trt_DestroyWindow(void*);
int TRT_STDCALL trt_SetWindowPos(void*, void*, i32, i32, i32, i32, u32);
int TRT_STDCALL trt_PostMessageW(void*, u32, u64, i64);
int TRT_STDCALL trt_RegisterRawInputDevices(const void*, u32, u32);
u32 TRT_STDCALL trt_GetRawInputData(void*, u32, void*, u32*, u32);
u32 TRT_STDCALL trt_GetRawInputBuffer(void*, u32*, u32);
u32 TRT_STDCALL trt_GetRawInputDeviceList(void*, u32*, u32);
u32 TRT_STDCALL trt_GetRawInputDeviceInfoA(void*, u32, void*, u32*);
int TRT_STDCALL trt_EnableMouseInPointer(int);
int TRT_STDCALL trt_IsMouseInPointerEnabled(void);
int TRT_STDCALL trt_GetPointerInfo(u32, void*);
u32 TRT_STDCALL trt_MapVirtualKeyW(u32 code, u32 type);
void* TRT_STDCALL trt_RegisterDeviceNotificationW(void* recipient,
                                                  void* filter, u32 flags);
int TRT_STDCALL trt_UnregisterDeviceNotification(void* handle);
int TRT_STDCALL trt_ToUnicode(u32 vk, u32 scan, const u8* ks, u16* buf,
                              int cap, u32 flags);
i16 TRT_STDCALL trt_VkKeyScanW(u16 ch);
void TRT_STDCALL trt_PostQuitMessage(i32 code);
int TRT_STDCALL trt_GetInputState(void);
int TRT_STDCALL trt_GetMessageW(void* out, void* hwnd, u32 min, u32 max);
int TRT_STDCALL trt_PeekMessageW(void* out, void* hwnd, u32 min, u32 max,
                                 u32 remove);
int TRT_STDCALL trt_ClipCursor(const void* lpRect);
int TRT_STDCALL trt_GetClipCursor(void* lpRect);
int TRT_STDCALL trt_SetCursorPos(int x, int y);
int TRT_STDCALL trt_GetSystemMetrics(int idx);
void* TRT_STDCALL trt_LoadCursorW(void* inst, const u16* name);
void* TRT_STDCALL trt_SetCursor(void* hCursor);
void* TRT_STDCALL trt_SetCapture(void* hwnd);
void* TRT_STDCALL trt_GetCapture(void);
int TRT_STDCALL trt_ReleaseCapture(void);
int TRT_STDCALL trt_TrackMouseEvent(void* lpEventTrack);
u32 TRT_STDCALL trt_GetDoubleClickTime(void);
int TRT_STDCALL trt_GetKeyNameTextW(i32 lParam, u16* lpString, int cchSize);
i16 TRT_STDCALL trt_GetKeyState(int vk);
i16 TRT_STDCALL trt_GetAsyncKeyState(int vk);
int TRT_STDCALL trt_SystemParametersInfoW(u32, u32, void*, u32);
int TRT_STDCALL trt_SystemParametersInfoA(u32, u32, void*, u32);
u32 TRT_STDCALL trt_GetMessagePos(void);
u32 TRT_STDCALL trt_XInputGetState(u32 user_index, void* state_out);
u32 TRT_STDCALL trt_XInputSetState(u32 user_index, const void* vibration);
}

extern "C" {
int trt_bridge_register_user32(void);
void trt_bridge_boot(const void* be);
}

int failures = 0;
#define CHECK(cond, msg)                              \
  do {                                                \
    if (cond) printf("  PASS %s\n", msg);             \
    else { printf("  FAIL %s\n", msg); ++failures; }  \
  } while (0)

struct focus_notification { u64 window; u32 message; u64 other; i64 reserved; };
static focus_notification focus_events[8];
static unsigned focus_event_count = 0;
static u64 created_window[8]{};
static unsigned created_window_count = 0;
static u32 rejected_window_message = 0;
static i64 window_size_events[4]{};
static unsigned window_size_count = 0;


// Minimal proc for the cursor-capture test: accepts WM_NCCREATE and does not
// disturb the focus-test counters the later block relies on.
static i64 TRT_STDCALL grab_window_proc(u64 window, u32 message, u64 other,
                                        i64 reserved) {
  (void)window; (void)other; (void)reserved;
  return message == 0x0081u;  // WM_NCCREATE
}
static bool g_test_osk_visible = false;
static void test_osk_show(bool show) { g_test_osk_visible = show; }
static int test_osk_visible() { return g_test_osk_visible ? 1 : 0; }

static i64 TRT_STDCALL focus_window_proc(u64 window, u32 message, u64 other, i64 reserved) {
  if (message == 0x81u && rejected_window_message == message) return 0;
  if (message == 1) {
    if (rejected_window_message == message) return -1;
    if (created_window_count < 8) created_window[created_window_count++] = window;
  }
  if (message == 5 && window_size_count < 4)
    window_size_events[window_size_count++] = reserved;
  if ((message == 7 || message == 8) && focus_event_count < 8)
    focus_events[focus_event_count++] = {window, message, other, reserved};
  return message == 0x81;
}

int main() {
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("tiramisu offline input bridge test\n");
  trt_bridge_boot(nullptr);

  {
    trt_msg msg{};
    while (trt_msg_peek(&msg, true)) {}
    trt_msg_post(0x0200,0,0); // motion
    trt_msg_post(0x000f,0,0); // paint
    CHECK(!trt_GetInputState(), "motion and paint alone are not key/button input");
    trt_msg_post(0x020b,0,0); // X button
    CHECK(trt_GetInputState() && trt_GetInputState(), "pending button survives repeated queries");
    CHECK(trt_msg_peek(&msg,true) && msg.message==0x0200 &&
          trt_msg_peek(&msg,true) && msg.message==0x000f &&
          trt_msg_peek(&msg,true) && msg.message==0x020b && !trt_GetInputState(),
          "input query preserves posted order and detects drain");
    trt_msg_post(0x0104,0,0);
    CHECK(trt_GetInputState() && trt_msg_peek(&msg,true) && msg.message==0x0104,
          "system keys count as input");
  }

  // keyboard: feed W down/up, read async/sync; drain its queue, then test A
  trt_input_key_event('W', true);
  CHECK(trt_key_down('W'), "W down");
  CHECK(trt_key_async('W') < 0, "GetAsyncKeyState negative while down");
  u8 ks[256];
  (void)ks;
  trt_input_key_event('W', false);
  CHECK(!trt_key_down('W'), "W released");
  CHECK(trt_key_async('W') == 1, "GetAsyncKeyState edge bit after release frame");
  {  // drain W's keydown/keyup from the queue
    trt_msg t{};
    while (trt_msg_peek(&t, true)) {}
  }

  // mouse: absolute moves -> position + consumed deltas
  trt_input_mouse_move(100, 100);
  trt_input_mouse_move(112, 95);
  int x = 0, y = 0;
  trt_mouse_pos(&x, &y);
  CHECK(x == 112 && y == 95, "mouse position");
  int dx = 0, dy = 0;
  trt_mouse_delta(&dx, &dy);
  CHECK(dx == 12 && dy == -5, "mouse deltas accumulate + consume");
  trt_mouse_delta(&dx, &dy);
  CHECK(dx == 0 && dy == 0, "deltas empty after consume");

  // Multiple Xbox input providers can report the same physical edge.
  trt_msg queued{};
  while (trt_msg_peek(&queued, true)) {}
  CHECK(trt_input_mouse_button(0, true) && trt_mouse_button(0), "left button down");
  CHECK(!trt_input_mouse_button(0, true), "second provider's press is ignored");
  CHECK(trt_input_mouse_button(0, false) && !trt_mouse_button(0), "left button up");
  CHECK(!trt_input_mouse_button(0, false), "second provider's release is ignored");
  CHECK(trt_msg_peek(&queued, true) && queued.message == 0x0201 &&
            trt_msg_peek(&queued, true) && queued.message == 0x0202 &&
            !trt_msg_peek(&queued, true),
        "overlapping physical providers generate one click");

  // pad
  trt_input_pad_state(32767, 0, 0, -32768, 0x1000 /*RT*/, 0, 255);
  CHECK(trt_pad_down(0x1000), "pad RT bit");
  CHECK(trt_pad_stick(0) > 0.9f, "LX normalized high");
  CHECK(trt_pad_stick(3) < -0.9f, "RY normalized low");
  CHECK(trt_pad_trigger(1) == 255, "right trigger");

  // message queue: drain all (mouse/pad noise), then a clean A down/up pair
  { trt_msg t{}; while (trt_msg_peek(&t, true)) {} }
  trt_input_key_event('A', true);
  trt_input_key_event('A', false);
  CHECK(trt_msg_pending(), "queue pending");
  trt_msg m{};
  CHECK(trt_msg_peek(&m, true) && m.message == 0x0100 && m.wparam == 'A',
        "WM_KEYDOWN A");
  CHECK(trt_msg_peek(&m, true) && m.message == 0x0101 && m.wparam == 'A',
        "WM_KEYUP A");
  CHECK(!trt_msg_pending(), "queue drained");

  // ---- game-grade surface ----
  // scan codes ride WM_KEYDOWN lParam (games read lParam>>16)
  {
    trt_msg t{};
    while (trt_msg_peek(&t, true)) {}
    trt_input_key_event2(0x11 /*VK_W? no, VK 'W'=0x57*/, true, 0x11, 0, 0);
    CHECK(trt_msg_peek(&t, true) && t.message == 0x0100 &&
              (((u32)t.lparam) >> 16) == 0x11,
          "scan code in KEYDOWN lParam");
  }
  // WM_CHAR from char events
  {
    trt_msg t{};
    while (trt_msg_peek(&t, true)) {}
    trt_input_char_event('h');
    CHECK(trt_msg_peek(&t, true) && t.message == 0x0102 && t.wparam == 'h',
          "WM_CHAR posted");
  }
  // Raw Input: register mouse+keyboard, raw deltas synthesize WM_INPUT with a
  // handle that GetRawInputData decodes back to the deltas
  {
    struct rid { u16 page, usage; u32 flags; u64 hwnd; };
    rid devs[2] = {{1, 2, 0, 0}, {1, 6, 0, 0}};  // mouse + keyboard
    CHECK(trt_RegisterRawInputDevices(devs, 2, 16) == 1,
          "RegisterRawInputDevices");
    { trt_msg t{}; while (trt_msg_peek(&t, true)) {} }
    trt_input_mouse_delta_raw(9, -7);
    trt_msg t{};
    CHECK(trt_msg_peek(&t, true) && t.message == 0x00FF, "WM_INPUT posted");
    u8 buf[64];
    u32 sz = sizeof(buf);
    const u32 got =
        trt_GetRawInputData((void*)(uintptr_t)t.lparam, 0x10000003, buf, &sz, 24);
    CHECK(got == 48, "GetRawInputData returns RAWMOUSE size");
    int rdx = 0, rdy = 0;
    memcpy(&rdx, buf + 36, 4);
    memcpy(&rdy, buf + 40, 4);
    CHECK(rdx == 9 && rdy == -7, "RAWMOUSE lLastX/lLastY round-trip");
    // size query form
    u32 q = 0;
    CHECK(trt_GetRawInputData((void*)(uintptr_t)t.lparam, 0x10000003, nullptr,
                              &q, 24) == 0 && q == 48,
          "GetRawInputData size query writes the required size");
    // stale handle -> -1 (0xFFFFFFFF), no crash
    CHECK(trt_GetRawInputData((void*)(uintptr_t)0xdeadbeef, 0x10000003, buf,
                              &sz, 24) == 0xFFFFFFFFu,
          "stale hRawInput -> -1");
  }

  // Raw Input gamepad: SDL2/FNA engines (Celeste) find controllers only
  // through RawInput HID enumeration + WM_INPUT reports, never XInput.
  {
    struct rid { u16 page, usage; u32 flags; u64 hwnd; };
    rid devs[2] = {{1, 4, 0, 0}, {1, 5, 0, 0}};  // joystick + gamepad
    CHECK(trt_RegisterRawInputDevices(devs, 2, 16) == 1,
          "RegisterRawInputDevices gamepad usages");
    u32 ndev = 0;
    CHECK(trt_GetRawInputDeviceList(nullptr, &ndev, 16) == 0 && ndev >= 3,
          "raw device list count includes gamepad");
    struct rid_list { u64 h; u32 type; u32 pad; };
    rid_list list[8]{};
    u32 cap = 8;
    const u32 got_list = trt_GetRawInputDeviceList(list, &cap, 16);
    bool pad_listed = false;
    for (u32 i = 0; i < got_list && i < 8; ++i)
      if (list[i].type == 2 && list[i].h == 0x00060003ULL) pad_listed = true;
    CHECK(pad_listed, "raw device list has RIM_TYPEHID gamepad");
    char name[160]{};
    u32 nsz = sizeof(name);
    CHECK(trt_GetRawInputDeviceInfoA((void*)(uintptr_t)0x00060003ULL,
                                     0x20000007u, name, &nsz) > 0 &&
              strstr(name, "VID_045E&PID_02EA&IG_00") != nullptr,
          "raw gamepad name is XInput IG_00 path SDL recognises");
    u32 info[8]{};
    u32 isz = sizeof(info);
    CHECK(trt_GetRawInputDeviceInfoA((void*)(uintptr_t)0x00060003ULL,
                                     0x2000000bu, info, &isz) == sizeof(info) &&
              info[1] == 2 && info[2] == 0x045Eu && info[3] == 0x02EAu &&
              (info[5] & 0xFFFFu) == 1 && (info[5] >> 16) == 5,
          "raw gamepad device info usage page 1 usage 5");
    { trt_msg t{}; while (trt_msg_peek(&t, true)) {} }
    trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0x1000 /*A*/, 0, 0);
    trt_msg t{};
    CHECK(trt_msg_peek(&t, true) && t.message == 0x00FF,
          "pad change posts WM_INPUT");
    u8 buf[64]{};
    u32 sz = sizeof(buf);
    const u32 got =
        trt_GetRawInputData((void*)(uintptr_t)t.lparam, 0x10000003, buf, &sz, 24);
    u32 rtype = 0, size_hid = 0;
    memcpy(&rtype, buf, 4);
    memcpy(&size_hid, buf + 24, 4);
    CHECK(got == 45 && rtype == 2 && size_hid == 13 && (buf[32] & 0x01),
          "WM_INPUT HID report carries A button");
    trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0, 0, 0);
    { trt_msg d{}; while (trt_msg_peek(&d, true)) {} }
  }

  // Unity drains one WM_INPUT and then asks for the remaining raw messages.
  {
    trt_msg t{};
    while (trt_msg_peek(&t, true)) {}
    trt_input_mouse_button(0, true);
    trt_input_key_event2('Q', true, 0x10, 0, 0);
    trt_input_mouse_button(0, false);

    u32 bytes = 0;
    CHECK(trt_GetRawInputBuffer(nullptr, &bytes, 24) == 0 && bytes == 48,
          "raw buffer size query leaves the first record queued");
    alignas(u64) u8 packet[136]{};
    bytes = 8;
    CHECK(trt_GetRawInputBuffer(packet, &bytes, 24) == 0xFFFFFFFFu && bytes == 48,
          "short raw buffer leaves the first record queued");
    bytes = sizeof(packet);
    CHECK(trt_GetRawInputBuffer(packet, &bytes, 24) == 3,
          "raw buffer returns mouse, keyboard and mouse in order");
    u16 flags = 0;
    memcpy(&flags, packet + 28, sizeof(flags));
    CHECK(flags == 1, "buffered mouse down flags");
    memcpy(&flags, packet + 48 + 24, sizeof(flags));
    CHECK(flags == 0x10, "buffered key keeps scan code");
    memcpy(&flags, packet + 88 + 28, sizeof(flags));
    CHECK(flags == 2, "buffered mouse up flags");
    CHECK(trt_msg_peek_range(&t, 0x0100, 0x0101, true) &&
              t.message == 0x0100 && t.wparam == 'Q' && (t.lparam & 0xFFFF) == 1,
          "filtered key read skips mouse messages and keeps repeat count");
    CHECK(trt_msg_peek(&t, true) && t.message == 0x0201 &&
              trt_msg_peek(&t, true) && t.message == 0x0202 && !trt_msg_pending(),
          "buffered raw read preserves standard mouse messages");

    trt_input_release_all();
    CHECK(!trt_key_down('Q'), "focus loss clears held key state");
    trt_input_reset_cursor_mode(false);
    CHECK(trt_input_show_cursor(false) == -1 &&
              !trt_cursor_snapshot(&x, &y) &&
              trt_input_show_cursor(true) == 0 &&
              trt_cursor_snapshot(&x, &y),
          "ShowCursor counter hides and restores the cursor");
    trt_input_reset_cursor_mode(true);
    CHECK(trt_input_show_cursor(false) == -1 && trt_cursor_snapshot(&x, &y),
          "forced console pointer stays visible when the guest hides its cursor");
    trt_input_reset_cursor_mode(false);
  }

  // Win32 pointer messages carry the button state at the time of the event.
  {
    trt_msg msg{};
    while (trt_msg_peek(&msg, true)) {}
    CHECK(trt_EnableMouseInPointer(1) && trt_IsMouseInPointerEnabled(),
          "EnableMouseInPointer requests pointer messages");
    trt_input_mouse_move(640, 400);
    trt_input_mouse_button(0, true);
    trt_input_mouse_button(0, false);
    CHECK(trt_msg_peek_range(&msg, 0x0246, 0x0246, true),
          "WM_POINTERDOWN is queued");
    trt_input_accept_pointer(&msg, 0x1234, 17);
    alignas(u64) u8 info[96]{};
    CHECK(trt_GetPointerInfo(1, info), "GetPointerInfo returns mouse event");
    u32 type, flags, change;
    int px, py;
    memcpy(&type, info, 4);
    memcpy(&flags, info + 12, 4);
    memcpy(&px, info + 32, 4);
    memcpy(&py, info + 36, 4);
    memcpy(&change, info + 88, 4);
    CHECK(type == 4 && (flags & 0x10010u) == 0x10010u &&
              px == 640 && py == 400 && change == 1,
          "pointer down snapshots position and pressed button after release");
    CHECK(trt_msg_peek_range(&msg, 0x0247, 0x0247, true),
          "WM_POINTERUP is queued");
    trt_input_accept_pointer(&msg, 0x1234, 18);
    trt_mouse_pointer release{};
    CHECK(trt_input_get_mouse_pointer(1, &release) &&
              (release.flags & 0x40010u) == 0x40000u && release.change == 2,
          "pointer up snapshots released button");
    while (trt_msg_peek(&msg, true)) {}
    trt_input_mouse_button(0, true);
    trt_input_mouse_button(1, true);
    trt_input_mouse_move(641, 401);
    CHECK(trt_msg_peek_range(&msg, 0x0245, 0x0245, true) && msg.pointer_change == 3,
          "motion never overwrites a second button transition");
    trt_input_mouse_button(1, false);
    trt_input_mouse_button(0, false);
    CHECK(trt_EnableMouseInPointer(0) && !trt_IsMouseInPointerEnabled(),
          "disabling pointer messages restores legacy mouse messages");
  }

  // RawInput keyboard layout (MakeCode +24, Flags +26, VKey +30) & RIDEV_REMOVE
  {
    struct rid { u16 page, usage; u32 flags; u64 hwnd; };
    rid r = {1, 6, 0, 0};
    CHECK(trt_RegisterRawInputDevices(&r, 1, sizeof(r)) == 1,
          "RegisterRawInputDevices(keyboard)");
    { trt_msg t{}; while (trt_msg_peek(&t, true)) {} }

    trt_input_key_event2('W', true, 0x11, 0, 0);
    trt_msg tk1{}, ti1{};
    CHECK(trt_msg_peek(&tk1, true) && tk1.message == 0x0100u &&
          trt_msg_peek(&ti1, true) && ti1.message == 0x00FFu,
          "WM_KEYDOWN + WM_INPUT posted for raw keyboard");
    u8 kbuf[64] = {};
    u32 ksz = sizeof(kbuf);
    const u32 kgot =
        trt_GetRawInputData((void*)(uintptr_t)ti1.lparam, 0x10000003, kbuf, &ksz, 24);
    u64 kdev = 0;
    u16 mk = 0, kfl = 0, kres = 0, kvkey = 0;
    u32 kmsg = 0;
    memcpy(&kdev, kbuf + 8, 8);
    memcpy(&mk, kbuf + 24, 2);
    memcpy(&kfl, kbuf + 26, 2);
    memcpy(&kres, kbuf + 28, 2);
    memcpy(&kvkey, kbuf + 30, 2);
    memcpy(&kmsg, kbuf + 32, 4);
    CHECK(kgot == 40 && kdev == 0x00060002ULL && mk == 0x11 && kfl == 0 &&
              kres == 0 && kvkey == 'W' && kmsg == 0x0100u,
          "RAWKEYBOARD MakeCode/+26 Flags/+30 VKey keydown layout");

    trt_input_key_event2('W', false, 0x11, 1, 0);
    trt_msg tk2{}, ti2{};
    trt_msg_peek(&tk2, true);
    CHECK(trt_msg_peek(&ti2, true) && ti2.message == 0x00FFu,
          "WM_INPUT posted for raw keyboard keyup");
    ksz = sizeof(kbuf);
    trt_GetRawInputData((void*)(uintptr_t)ti2.lparam, 0x10000003, kbuf, &ksz, 24);
    memcpy(&kfl, kbuf + 26, 2);
    memcpy(&kvkey, kbuf + 30, 2);
    memcpy(&kmsg, kbuf + 32, 4);
    CHECK(kfl == 3 /*RI_KEY_BREAK|RI_KEY_E0*/ && kvkey == 'W' && kmsg == 0x0101u,
          "RAWKEYBOARD RI_KEY_BREAK + E0 + VKey(+30) keyup layout");

    rid rem = {1, 6, 1 /*RIDEV_REMOVE*/, 0};
    trt_RegisterRawInputDevices(&rem, 1, sizeof(rem));
    trt_input_key_event('W', true);
    trt_msg t1{}, t2{};
    CHECK(trt_msg_peek(&t1, true) && t1.message == 0x0100u &&
              !trt_msg_peek(&t2, true),
          "RIDEV_REMOVE stops raw WM_INPUT generation");
  }

  // Shift/Ctrl/Alt L<->R sync
  {
    trt_input_key_event2(0xA0 /*VK_LSHIFT*/, true, 0x2A, 0, 0);
    CHECK(trt_key_down(0x10 /*VK_SHIFT*/), "LSHIFT sets generic VK_SHIFT");
    trt_input_key_event2(0xA0, false, 0x2A, 0, 0);
    CHECK(!trt_key_down(0x10), "LSHIFT release clears generic VK_SHIFT");
    trt_input_key_event2(0x10 /*VK_SHIFT*/, true, 0x2A, 0, 0);
    CHECK(trt_key_down(0xA0 /*VK_LSHIFT*/), "VK_SHIFT sets VK_LSHIFT");
    trt_input_key_event2(0x10, false, 0x2A, 0, 0);
    CHECK(!trt_key_down(0xA0), "VK_SHIFT release clears VK_LSHIFT");
  }

  // MapVirtualKeyW (0/1/2/3/4), ToUnicode (Shift), VkKeyScanW
  {
    CHECK(trt_MapVirtualKeyW('W', 0) == 0x11u, "MapVirtualKeyW(0) VK->scan");
    CHECK(trt_MapVirtualKeyW(0x11, 1) == 'W', "MapVirtualKeyW(1) scan->VK");
    CHECK(trt_MapVirtualKeyW('W', 2) == 'W' &&
              trt_MapVirtualKeyW(0xBA /*VK_OEM_1*/, 2) == ';',
          "MapVirtualKeyW(2) VK->char uppercase & OEM");
    CHECK(trt_MapVirtualKeyW(0x36, 1) == 0x10u /*VK_SHIFT*/ &&
              trt_MapVirtualKeyW(0x36, 3) == 0xA1u /*VK_RSHIFT*/ &&
              trt_MapVirtualKeyW(0xE01D, 3) == 0xA3u /*VK_RCONTROL*/,
          "MapVirtualKeyW(1/3) generic vs extended L/R modifier");

    u8 ks[256] = {};
    u16 ch[8] = {};
    CHECK(trt_ToUnicode('A', 0, ks, ch, 8, 0) == 1 && ch[0] == 'a',
          "ToUnicode unshifted alpha -> lowercase");
    ks[0x10] = 0x80;  // VK_SHIFT down
    CHECK(trt_ToUnicode('A', 0, ks, ch, 8, 0) == 1 && ch[0] == 'A',
          "ToUnicode shifted alpha -> uppercase");
    CHECK(trt_ToUnicode('1', 0, ks, ch, 8, 0) == 1 && ch[0] == '!',
          "ToUnicode shifted digit -> symbol");
    CHECK(trt_ToUnicode(0xDB /*VK_OEM_4*/, 0, ks, ch, 8, 0) == 1 && ch[0] == '{',
          "ToUnicode shifted OEM -> '{'");
    CHECK(trt_VkKeyScanW('!') == (i16)('1' | 0x0100) &&
              trt_VkKeyScanW('a') == 'A' &&
              trt_VkKeyScanW('A') == (i16)('A' | 0x0100),
          "VkKeyScanW returns VK + shift state");
  }

  // ClipCursor + GetClipCursor
  {
    i32 rc[4] = {100, 100, 200, 200};
    i32 out[4] = {};
    CHECK(trt_ClipCursor(rc) == 1 && trt_GetClipCursor(out) == 1 &&
              out[0] == 100 && out[1] == 100 && out[2] == 200 && out[3] == 200,
          "ClipCursor + GetClipCursor round-trip");
    trt_input_mouse_move(500, 500);
    int px = 0, py = 0;
    trt_mouse_pos(&px, &py);
    CHECK(px == 199 && py == 199, "mouse_move clamps within ClipCursor rect");
    trt_input_pointer_move(150, 150, true);
    trt_mouse_pos(&px, &py);
    CHECK(px == 199 && py == 199,
          "suppress_delta pointer move does not snap under a normal clip");
    trt_ClipCursor(nullptr);
  }

  // FPS look (pad2kbm): while the cursor is hidden or pinned to a 1x1 centre
  // lock, WM_INPUT relative deltas from the right thumbstick stay exact even
  // when the virtual cursor would otherwise clamp at the screen edge, and a
  // SetCursorPos(center) recenter never injects a delta or WM_INPUT spike.
  {
    trt_input_reset_cursor_mode(false);
    trt_msg drain{};
    while (trt_msg_peek(&drain, true)) {}
    trt_input_display_size(1920, 1080);
    struct rid { u16 page, usage; u32 flags; u64 hwnd; } rm = {1, 2, 0, 0};
    CHECK(trt_RegisterRawInputDevices(&rm, 1, sizeof(rm)) == 1,
          "FPS raw mouse device registered");
    trt_input_set_cursor_pos(960, 540);
    trt_input_show_cursor(false);            // Unity CursorLockMode.Locked
    i32 lock_rc[4] = {960, 540, 961, 541};   // pinned 1x1 centre trap
    CHECK(trt_ClipCursor(lock_rc) == 1, "FPS ClipCursor pin enabled");

    // The look stream must not be clamped to the 1x1 trap: a GetCursorPos
    // based Unity FPS reads the roamed position between recenters.
    trt_input_mouse_delta_raw(200, 0);
    int rove_x = 0, rove_y = 0;
    trt_mouse_pos(&rove_x, &rove_y);
    CHECK(rove_x == 1160 && rove_y == 540,
          "pinned-lock delta roams the virtual cursor for GetCursorPos look");
    trt_input_set_cursor_pos(960, 540);
    trt_mouse_delta(&rove_x, &rove_y);
    while (trt_msg_peek(&drain, true)) {}

    // Drive the virtual cursor far past the right edge: every WM_INPUT must
    // carry the exact thumbstick delta, never an edge-clamped remainder.
    int raw_sum = 0, raw_msgs = 0, any_clamped = 0;
    for (int i = 0; i < 12; ++i) {
      trt_input_mouse_delta_raw(200, 0);
      trt_msg m{};
      while (trt_msg_peek(&m, true)) {
        if (m.message == 0x00FFu) {
          u8 buf[64]{};
          u32 sz = sizeof(buf);
          if (trt_GetRawInputData((void*)(uintptr_t)m.lparam, 0x10000003,
                                  buf, &sz, 24) == 48) {
            int rdx = 0;
            memcpy(&rdx, buf + 36, 4);
            raw_sum += rdx;
            ++raw_msgs;
            if (rdx != 200) ++any_clamped;
          }
        }
      }
    }
    CHECK(raw_msgs == 12 && raw_sum == 2400 && any_clamped == 0,
          "locked raw mouse deltas stay exact at the screen edge");

    // Recenter like a game's per-frame cursor warp: it must not add to the
    // delta accumulator nor post a synthetic WM_INPUT delta spike.
    int consumed_x = 0, consumed_y = 0;
    trt_mouse_delta(&consumed_x, &consumed_y);
    while (trt_msg_peek(&drain, true)) {}
    trt_input_set_cursor_pos(960, 540);
    int spike_x = 0, spike_y = 0;
    trt_mouse_delta(&spike_x, &spike_y);
    bool recenter_input = false;
    trt_msg m{};
    while (trt_msg_peek(&m, true)) {
      if (m.message == 0x00FFu) recenter_input = true;
    }
    CHECK(spike_x == 0 && spike_y == 0 && !recenter_input,
          "SetCursorPos recenter injects no delta and no WM_INPUT spike");

    // The next thumbstick delta after a recenter is still exact.
    trt_input_mouse_delta_raw(150, -40);
    bool saw_input = false;
    int post_dx = 0, post_dy = 0;
    while (trt_msg_peek(&m, true)) {
      if (m.message == 0x00FFu) {
        u8 buf[64]{};
        u32 sz = sizeof(buf);
        if (trt_GetRawInputData((void*)(uintptr_t)m.lparam, 0x10000003,
                                buf, &sz, 24) == 48) {
          memcpy(&post_dx, buf + 36, 4);
          memcpy(&post_dy, buf + 40, 4);
          saw_input = true;
        }
      }
    }
    CHECK(saw_input && post_dx == 150 && post_dy == -40,
          "post-recenter thumbstick delta is exact");

    // Hidden cursor with no clip: an absolute PointerMoved from the host
    // desktop applies as relative motion, so a recenter cannot snap aim back.
    trt_ClipCursor(nullptr);
    trt_input_set_cursor_pos(960, 540);
    trt_input_pointer_move(1900, 540, true);   // prime host position (dedup)
    int locked_before = 0, locked_y = 0;
    trt_mouse_pos(&locked_before, &locked_y);
    trt_input_pointer_move(1905, 540, false);  // host moved 5px right
    int locked_after = 0, locked_after_y = 0;
    trt_mouse_pos(&locked_after, &locked_after_y);
    CHECK(locked_after == locked_before + 5 && locked_after != 1905,
          "locked pointer move applies relative motion, not host absolute snap");

    // Releasing the lock (menu) restores Windows ClipCursor clamping.
    trt_input_show_cursor(true);
    i32 menu_rc[4] = {0, 0, 1000, 1000};
    trt_ClipCursor(menu_rc);
    trt_input_mouse_move(5000, 5000);
    int menu_x = 0, menu_y = 0;
    trt_mouse_pos(&menu_x, &menu_y);
    CHECK(menu_x == 999 && menu_y == 999,
          "unlocked menu mouse_move clamps to the window rect");
    trt_ClipCursor(nullptr);
    trt_input_reset_cursor_mode(false);
    while (trt_msg_peek(&drain, true)) {}
  }

  // LWJGL 2 cursor grab + window input surface (WindowsDisplay.c,
  // WindowsMouse.c, org_lwjgl_input_Cursor.c): capture, custom cursor,
  // hover tracking, metrics and key-name decoding.
  {
    struct {
      u32 size; u32 style; void* proc; i32 cls_extra; i32 win_extra;
      void* instance; void* icon; void* cursor; void* background;
      const u16* menu; const u16* name; void* small_icon;
    } grab_cls{};
    grab_cls.size = sizeof(grab_cls);
    grab_cls.name = reinterpret_cast<const u16*>(u"TiramisuGrabTest");
    grab_cls.proc = reinterpret_cast<void*>(&grab_window_proc);
    trt_RegisterClassExW(&grab_cls);
    void* grab_win = trt_CreateWindowExW(0, grab_cls.name, nullptr, 0, 0, 0,
                                         128, 128, nullptr, nullptr, nullptr,
                                         nullptr);
    CHECK(grab_win && trt_SetCapture(grab_win) == nullptr &&
              trt_GetCapture() == grab_win,
          "SetCapture/GetCapture track the grabbing window");
    CHECK(trt_ReleaseCapture() == 1 && trt_GetCapture() == nullptr,
          "ReleaseCapture clears the grab");
    trt_DestroyWindow(grab_win);

    void* arrow = trt_LoadCursorW(nullptr, (const u16*)(uintptr_t)32512 /*IDC_ARROW*/);
    void* prev = trt_SetCursor(arrow);
    CHECK(arrow != nullptr && prev != nullptr, "LoadCursorW/SetCursor install a cursor");
    CHECK(trt_SetCursor(nullptr) == arrow, "SetCursor returns the previous cursor");

    struct { u32 cbSize; u32 flags; u32 hover_time; void* hwnd; } tme = {20, 1, 0, nullptr};
    CHECK(trt_TrackMouseEvent(&tme) == 1,
          "TrackMouseEvent accepts TME_LEAVE tracking");

    CHECK(trt_GetSystemMetrics(0) > 0 && trt_GetSystemMetrics(1) > 0,
          "GetSystemMetrics screen bounds");
    CHECK(trt_GetSystemMetrics(19) == 1, "SM_MOUSEPRESENT is true");
    CHECK(trt_GetDoubleClickTime() > 0, "GetDoubleClickTime returns a window");

    u16 key_name[32] = {};
    const int name_len = trt_GetKeyNameTextW(0x11 << 16, key_name, 32);
    CHECK(name_len > 0 && key_name[0] != 0,
          "GetKeyNameTextW decodes a scan-code lParam");

    trt_input_key_event('K', true);
    CHECK(trt_GetKeyState('K') < 0 && trt_GetAsyncKeyState('K') < 0,
          "GetKeyState mirrors the held key");
    trt_input_key_event('K', false);
    CHECK(trt_GetKeyState('K') >= 0, "GetKeyState releases with the key");
  }

  // PostQuitMessage -> WM_QUIT with hwnd == 0 and GetMessageW == 0
  {
    trt_msg drain{};
    while (trt_msg_peek(&drain, true)) {}
    trt_PostQuitMessage(42);
    struct {
      u64 hwnd;
      u32 msg;
      u32 pad;
      u64 wp;
      i64 lp;
      u32 time;
      i32 pt[2];
    } gm = {};
    gm.hwnd = 0x12345678ULL;
    const int grc = trt_GetMessageW(&gm, nullptr, 0, 0);
    CHECK(grc == 0 && gm.hwnd == 0 && gm.msg == 0x0012u && gm.wp == 42u,
          "PostQuitMessage -> GetMessageW returns 0 with WM_QUIT hwnd==0");
    CHECK(trt_PeekMessageW(&gm, nullptr, 0, 0, 1) == 0,
          "WM_QUIT consumed cleanly after GetMessageW");
  }

  // Mouse X1/X2, MK_* wParam bits, raw-dedup PointerMoved, SetCursorPos, 4-pad XInput
  {
    struct rid_rem { u16 page, usage; u32 flags; u64 hwnd; } rem_m = {1, 2, 1, 0};
    trt_RegisterRawInputDevices(&rem_m, 1, sizeof(rem_m));
    trt_input_key_event(0x11, false);  // release held VK_CONTROL from earlier scan test
    trt_msg drain{};
    while (trt_msg_peek(&drain, true)) {}
    int dx = 0, dy = 0;
    trt_mouse_delta(&dx, &dy);

    trt_input_mouse_button(3 /*XBUTTON1*/, true);
    CHECK(trt_mouse_button(3) && trt_key_async(0x05 /*VK_XBUTTON1*/) < 0,
          "XBUTTON1 updates mouse button state and VK_XBUTTON1 async state");
    trt_msg m1{};
    CHECK(trt_msg_peek(&m1, true) && m1.message == 0x020Bu /*WM_XBUTTONDOWN*/ &&
              m1.wparam == ((1ULL << 16) | 0x0020u),
          "WM_XBUTTONDOWN carries XBUTTON1<<16 | MK_XBUTTON1");

    trt_input_mouse_button(0 /*L*/, true);
    trt_input_mouse_move(120, 80);
    trt_msg m2{}, m3{};
    trt_msg_peek(&m2, true);
    CHECK(trt_msg_peek(&m3, true) && m3.message == 0x0200u /*WM_MOUSEMOVE*/ &&
              m3.wparam == 0x0021u /*MK_LBUTTON|MK_XBUTTON1*/,
          "WM_MOUSEMOVE populates live MK_* button flags in wParam");

    trt_input_mouse_button(4 /*XBUTTON2*/, true);
    CHECK(trt_mouse_button(4) && trt_key_async(0x06 /*VK_XBUTTON2*/) < 0,
          "XBUTTON2 updates mouse button state and VK_XBUTTON2 async state");
    trt_input_mouse_button(4, false);
    trt_input_mouse_button(3, false);
    trt_input_mouse_button(0, false);
    while (trt_msg_peek(&drain, true)) {}
    trt_mouse_delta(&dx, &dy);

    // UWP raw-mouse dedup: suppress_delta=true updates cursor pos without adding delta
    trt_input_pointer_move(210, 160, true);
    int mx = 0, my = 0;
    trt_mouse_pos(&mx, &my);
    trt_mouse_delta(&dx, &dy);
    CHECK(mx == 210 && my == 160 && dx == 0 && dy == 0,
          "pointer_move(suppress_delta=true) updates pos without double-counting delta");

    // SetCursorPos warps without adding fake jump into delta accumulator
    CHECK(trt_SetCursorPos(100, 100) == 1, "SetCursorPos returns TRUE");
    trt_mouse_pos(&mx, &my);
    trt_mouse_delta(&dx, &dy);
    CHECK(mx == 100 && my == 100 && dx == 0 && dy == 0,
          "SetCursorPos moves cursor without injecting fake delta jump");
    {  // a warp must notify the window, like Windows does
      bool saw_move = false;
      trt_msg wm{};
      while (trt_msg_peek(&wm, true)) {
        if (wm.message == 0x0200u /*WM_MOUSEMOVE*/) saw_move = true;
      }
      CHECK(saw_move, "SetCursorPos posts WM_MOUSEMOVE for guests that wait on it");
    }
    {
      int previous_w, previous_h;
      trt_display_size(&previous_w, &previous_h);
      trt_input_display_size(1366, 768);
      CHECK(trt_GetSystemMetrics(78) == 1366 && trt_GetSystemMetrics(79) == 768 &&
                trt_GetSystemMetrics(16) == 1366 && trt_GetSystemMetrics(17) == 768,
            "Virtual desktop and fullscreen metrics follow the host client surface");
      for (auto spi : {trt_SystemParametersInfoW, trt_SystemParametersInfoA}) {
        int output[96];
        for (int& word : output) word = -1;
        CHECK(spi(0x0030, 0, output, 0) && output[0] == 0 && output[1] == 0 &&
                  output[2] == 1366 && output[3] == 768 && output[4] == -1,
              "SPI_GETWORKAREA fills exactly one RECT with the current work area");
        output[0] = 8; output[1] = -1; output[2] = -1;
        CHECK(spi(0x0048, 8, output, 0) && output[0] == 8 &&
                  output[1] == 0 && output[2] == -1,
              "SPI_GETANIMATION preserves cbSize and reports the virtual window policy");
        output[0] = 4;
        CHECK(!spi(0x0048, 4, output, 0) && output[0] == 4 &&
                  !spi(0x0030, 0, nullptr, 0), "Display queries reject invalid outputs");
      }
      trt_input_display_size(previous_w, previous_h);
    }
    // games gate mouse creation on these metrics
    {
      struct { int idx, want; } sm[] = {
          {19, 1}, {43, 5}, {75, 1}, {13, 32}, {14, 32}, {80, 1}, {23, 0}};
      bool ok = true;
      for (const auto& e : sm) ok = ok && trt_GetSystemMetrics(e.idx) == e.want;
      CHECK(ok, "GetSystemMetrics reports mouse, buttons, wheel and cursor metrics");
    }

    // Hidden/locked cursor refuses OS pointer snapback when raw mouse owns input
    trt_set_cursor_visible(false);
    trt_input_pointer_move(600, 600, true);
    trt_mouse_pos(&mx, &my);
    CHECK(mx == 100 && my == 100,
          "suppress_delta pointer move does not snap back cursor while hidden");
    trt_set_cursor_visible(true);

    // Multi-controller XInput (slots 0..3) + rumble round-trip
    trt_input_pad_state_n(0, true, 1111, -1111, 0, 0, 0x1000u, 11, 22);
    trt_input_pad_state_n(1, true, 2222, -2222, 333, -333, 0x2000u, 33, 44);
    trt_input_pad_state_n(2, false, 0, 0, 0, 0, 0, 0, 0);
    trt_input_pad_state_n(3, true, -3333, 3333, 0, 0, 0x4000u, 55, 66);

    struct {
      u32 pkt;
      u16 btns;
      u8 tl, tr;
      i16 lx, ly, rx, ry;
    } xs{};
    const u32 r0 = trt_XInputGetState(0, &xs);
    const i16 lx0 = xs.lx;
    const u32 r1 = trt_XInputGetState(1, &xs);
    const u16 b1 = xs.btns;
    const u32 r2 = trt_XInputGetState(2, &xs);
    const u32 r3 = trt_XInputGetState(3, &xs);
    CHECK(r0 == 0 && lx0 == 1111 && r1 == 0 && b1 == 0x2000u &&
              r2 == 1167u /*ERROR_DEVICE_NOT_CONNECTED*/ &&
              r3 == 0 && xs.lx == -3333,
          "XInputGetState supports 4 independent slots and disconnected detection");

    trt_XInputGetState(0, &xs);
    const u32 held = xs.pkt;
    trt_input_pad_state_n(0, true, 1111, -1111, 0, 0, 0x1000u, 11, 22);
    trt_XInputGetState(3, &xs);
    trt_XInputGetState(0, &xs);
    CHECK(xs.pkt == held, "Repeated samples and polling another pad preserve the packet number");
    trt_input_pad_state_n(0, true, 1111, -1111, 0, 0, 0x1010u, 11, 22);
    trt_XInputGetState(0, &xs);
    CHECK(xs.pkt != held && xs.btns == 0x1010u && xs.lx == 1111,
          "Pressing Start while holding A publishes a new controller packet");
    const u32 before_tap = xs.pkt;
    trt_input_pad_state_n(0, true, 1111, -1111, 0, 0, 0x1000u, 11, 22);
    trt_input_pad_state_n(0, true, 1111, -1111, 0, 0, 0x1010u, 11, 22);
    trt_XInputGetState(0, &xs);
    CHECK(xs.pkt != before_tap && xs.btns == 0x1010u,
          "A release and press between guest polls advances the packet number");
    const u32 before_suspend = xs.pkt;
    trt_input_release_all();
    trt_XInputGetState(0, &xs);
    CHECK(xs.pkt != before_suspend && !xs.btns && !xs.lx && !xs.tl,
          "Suspending publishes a neutral controller packet");

    u16 vib[2] = {12345u, 54321u};
    u16 got_l = 0, got_r = 0;
    CHECK(trt_XInputSetState(1, vib) == 0 &&
              trt_pad_get_vibration(1, &got_l, &got_r) &&
              got_l == 12345u && got_r == 54321u &&
              trt_XInputSetState(2, vib) == 1167u,
          "XInputSetState stores per-slot vibration and checks connection");
  }

  // A pad, mouse button or key held when the console suspends the app must
  // not look held after resume: the host re-polls the device on the way back.
  {
    trt_input_pad_state(32767, 32767, 0, 0, 0x1000, 255, 255);
    trt_input_mouse_button(0, true);
    trt_input_key_event('W', true);
    CHECK(trt_pad_down(0x1000) && trt_mouse_button(0) && trt_key_down('W'),
          "input held before suspend is visible");
    trt_input_release_all();
    CHECK(!trt_pad_down(0x1000) && trt_pad_thumb(0) == 0 &&
              trt_pad_trigger(0) == 0,
          "suspend releases every pad button, stick and trigger");
    CHECK(!trt_mouse_button(0) && !trt_key_down('W'),
          "suspend releases mouse buttons and keys");
  }

  {
    using longan::cursor_owner;
    longan::cursor_context cursor{true, false, false, false, true, false, true, false, false};
    CHECK(longan::choose_cursor(cursor) == cursor_owner::launcher,
          "hardware input keeps the dashboard arrow after the pointer stops");
    cursor.guest_running = true;
    CHECK(longan::choose_cursor(cursor) == cursor_owner::system,
          "a guest without a composited cursor leaves the shell arrow available");
    cursor.guest_can_draw = true;
    CHECK(longan::choose_cursor(cursor) == cursor_owner::guest,
          "a live guest overlay draws the Tiramisu arrow");
    cursor.quick_menu = true;
    CHECK(longan::choose_cursor(cursor) == cursor_owner::launcher,
          "opening the quick menu returns cursor ownership to the launcher");
    cursor.controller_active = true;
    CHECK(longan::choose_cursor(cursor) == cursor_owner::hidden,
          "controller-only UI can hide the pointer");
    cursor.virtual_pointer = true;
    CHECK(longan::choose_cursor(cursor) == cursor_owner::launcher,
          "virtual pointer remains visible when selected");
    cursor.focused = false;
    CHECK(longan::choose_cursor(cursor) == cursor_owner::system,
          "losing focus returns cursor ownership to the shell");
    CHECK(longan::pointer_event_recent(1000, 850, 300) &&
              !longan::pointer_event_recent(1000, 1001, 300) &&
              !longan::pointer_event_recent(1000, 700, 300),
          "arbitration handles idle and newly published event times");
  }
  {
    using namespace longan;
    const auto auto_mode = resolve_input_mode("auto", "");
    CHECK(route_gamepads(auto_mode, true, false) == guest_pad_route::physical &&
              route_gamepads(auto_mode, false, false) == guest_pad_route::physical,
          "Auto exposes physical pad slots with or without a controller connected");
    CHECK(resolve_input_mode("controller", "auto") == guest_input_mode::controller &&
              route_gamepads(guest_input_mode::controller, false, false) == guest_pad_route::keyboard &&
              route_gamepads(guest_input_mode::controller, true, false) == guest_pad_route::physical,
          "one global controller preference provides a keyboard fallback without merging devices");
    CHECK(route_gamepads(auto_mode, true, true) == guest_pad_route::disabled &&
              route_gamepads(resolve_input_mode("controller", "kbm"), true, false) ==
                  guest_pad_route::disabled,
          "explicit keyboard and mouse modes do not double-report controller input");
    CHECK(cursor_height(720) == 12 && cursor_height(1080) == 18 && cursor_height(2160) == 32,
          "cursor renderers share compact output-pixel sizes");
    const auto idle = gamepad_activity_mask(0, 800, -900, 0, 0, 12, 3);
    const auto held = gamepad_activity_mask(0x1000, 24000, 0, 0, 0, 0, 0);
    const auto held_moved = gamepad_activity_mask(0x1000, 25000, 0, 0, 0, 0, 0);
    const auto reversed = gamepad_activity_mask(0x1000, -24000, 0, 0, 0, 0, 0);
    const auto trigger = gamepad_activity_mask(0, 0, 0, 0, 0, 0, 255);
    CHECK(idle == 0 && new_gamepad_activity(idle, held),
          "controller activity ignores drift and recognizes a new press");
    CHECK(!new_gamepad_activity(held, held_moved) && !new_gamepad_activity(held, idle),
          "holding or releasing controller input leaves the latest KBM mode in place");
    CHECK(new_gamepad_activity(held, reversed) && new_gamepad_activity(idle, trigger),
          "a changed stick direction or newly pressed trigger selects controller mode");
  }
  {
    struct {
      u32 size, style;
      void* proc;
      int class_extra, window_extra;
      void* instance;
      void* icon;
      void* cursor;
      void* background;
      const u16* menu;
      const u16* name;
      void* small_icon;
    } cls{};
    cls.size = sizeof(cls);
    cls.name = reinterpret_cast<const u16*>(u"TiramisuFocusTest");
    cls.proc = reinterpret_cast<void*>(&focus_window_proc);
    CHECK(trt_RegisterClassExW(&cls) != 0, "registered a window procedure for focus tests");
    constexpr u32 visible = 0x10000000u;
    constexpr u32 child_style = 0x40000000u;
    auto* first = trt_CreateWindowExW(0, cls.name, nullptr, visible, 0, 0, 640, 480,
                                      nullptr, nullptr, nullptr, nullptr);
    auto* helper = trt_CreateWindowExW(0, cls.name, nullptr, 0, 0, 0, 320, 240,
                                       nullptr, nullptr, nullptr, nullptr);
    CHECK(helper && trt_GetFocus() == first,
          "a hidden helper window leaves the visible window focused");
    auto* child = trt_CreateWindowExW(0, cls.name, nullptr, visible | child_style,
                                      0, 0, 64, 64, first, nullptr, nullptr, nullptr);
    CHECK(child && trt_GetFocus() == first,
          "creating a visible child does not take keyboard focus");
    CHECK(trt_ShowWindow(helper, 8 /*SW_SHOWNA*/) == 0 && trt_GetFocus() == first,
          "showing a helper without activation keeps the existing focus");
    auto* second = trt_CreateWindowExW(0, cls.name, nullptr, 0, 0, 0, 640, 480,
                                       nullptr, nullptr, nullptr, nullptr);
    CHECK(trt_ShowWindow(second, 5 /*SW_SHOW*/) == 0 && trt_GetFocus() == second,
          "showing a top-level window with activation focuses it");
    focus_event_count = 0;
    CHECK(first && second && first != second, "created distinct guest windows");
    struct {
      u64 window;
      u32 message;
      u32 padding;
      u64 wp;
      i64 lp;
      u32 time;
      i32 point[2];
    } queued{};
    CHECK(created_window_count == 4 &&
              created_window[0] == reinterpret_cast<u64>(first) &&
              created_window[3] == reinterpret_cast<u64>(second),
          "CreateWindowEx sends WM_CREATE synchronously even without creation data");
    CHECK(!trt_PeekMessageW(&queued, nullptr, 1, 1, 1),
          "registered windows receive no duplicate queued WM_CREATE");
    CHECK(trt_SetWindowPos(first, nullptr, 0, 0, 1280, 720, 0x0002u) &&
              window_size_count == 2 &&
              window_size_events[0] == (640 | (480 << 16)) &&
              window_size_events[1] == (1280 | (720 << 16)),
          "Initial client dimensions arrive before the caller resizes a window");
    CHECK(!trt_PeekMessageW(&queued, first, 5, 5, 0),
          "No queued initial WM_SIZE survives a synchronous resize");
    rejected_window_message = 0x81u;
    CHECK(!trt_CreateWindowExW(0, cls.name, nullptr, visible, 0, 0, 640, 480,
                               nullptr, nullptr, nullptr, nullptr) && trt_GetFocus() == second,
          "WM_NCCREATE can reject a window without taking focus");
    rejected_window_message = 1;
    CHECK(!trt_CreateWindowExW(0, cls.name, nullptr, visible, 0, 0, 640, 480,
                               nullptr, nullptr, nullptr, nullptr) && trt_GetFocus() == second,
          "WM_CREATE returning minus one aborts window creation");
    rejected_window_message = 0;
    CHECK(trt_PostMessageW(first, 0x0401u, 42, 0) &&
              trt_PeekMessageW(&queued, nullptr, 0x0401u, 0x0401u, 1) &&
              queued.window == reinterpret_cast<u64>(first) && queued.wp == 42,
          "PostMessage delivers to the specified window despite a different focus");
    CHECK(trt_PostMessageW(nullptr, 0x0402u, 0, 0) &&
              trt_PeekMessageW(&queued, nullptr, 0x0402u, 0x0402u, 1) &&
              queued.window == 0,
          "PostMessage with a null window stays a thread message");
    CHECK(trt_SetFocus(first) == second && trt_GetFocus() == first,
          "SetFocus returns the previous window and updates the new focus");
    CHECK(focus_event_count == 2 &&
              focus_events[0].window == reinterpret_cast<u64>(second) &&
              focus_events[0].message == 8 &&
              focus_events[0].other == reinterpret_cast<u64>(first) &&
              focus_events[0].reserved == 0 &&
              focus_events[1].window == reinterpret_cast<u64>(first) &&
              focus_events[1].message == 7 &&
              focus_events[1].other == reinterpret_cast<u64>(second) &&
              focus_events[1].reserved == 0,
          "focus transfer synchronously notifies both windows with the counterpart HWND");
    CHECK(trt_SetFocus(first) == first && focus_event_count == 2,
          "retaining the same focus sends no duplicate notifications");
    CHECK(trt_SetFocus(reinterpret_cast<void*>(0xDEAD)) == nullptr &&
              trt_GetFocus() == first && focus_event_count == 2,
          "invalid focus target leaves the current window unchanged");
    CHECK(trt_SetFocus(nullptr) == first && trt_GetFocus() == nullptr &&
              focus_event_count == 3 &&
              focus_events[2].window == reinterpret_cast<u64>(first) &&
              focus_events[2].message == 8 && focus_events[2].other == 0,
          "clearing focus notifies the window that lost it");
  }

  // ---- issue #12 bug 3: virtual-pointer click with zero pointer devices ----
  // With no physical mouse (PointerDevices count=0) the pad-driven virtual
  // cursor is the only pointer. Its click path must never crash and must
  // report exactly one release transition per press.
  {
    // trt_input_accept_pointer must tolerate a null message: a click that
    // flows through the pointer-message path with no message is a no-op.
    trt_input_accept_pointer(nullptr, 0, 0);
    CHECK(true, "accept_pointer(null) is a safe no-op");
    trt_msg null_flag_msg{};
    trt_input_accept_pointer(&null_flag_msg, 0x1234, 17);
    CHECK(true, "accept_pointer(zero flags) is a safe no-op");

    // The user32 probe may only turn an OS button edge into a launcher
    // click when some pointer actually exists.
    CHECK(!longan::probe_click_allowed(false, false),
          "zero pointer devices: probe click disallowed");
    CHECK(longan::probe_click_allowed(true, false),
          "hardware pointer present: probe click allowed");
    CHECK(longan::probe_click_allowed(false, true),
          "physical pointer seen: probe click allowed");
    CHECK(longan::probe_click_allowed(true, true),
          "hardware pointer and seen pointer: probe click allowed");

    // Zero-device cursor policy: the pad-driven virtual cursor stays
    // visible (launcher owns it) even though no hardware pointer exists,
    // so the user can see where a click will land.
    {
      using longan::cursor_owner;
      longan::cursor_context vptr{true, false, false, false, true, false,
                                  false, true, true};
      CHECK(longan::choose_cursor(vptr) == cursor_owner::launcher,
            "virtual pointer owns the cursor with zero pointer devices");
      vptr.virtual_pointer = false;
      CHECK(longan::choose_cursor(vptr) == cursor_owner::system,
            "no virtual pointer and no hardware pointer: shell keeps the cursor");
    }

    // Pad-driven click sequence with ZERO physical pointer events fed:
    // RT press/release through the button bridge only. Exactly one
    // release transition per press, exactly one WM_LBUTTONDOWN and one
    // WM_LBUTTONUP per press, button state ends up.
    {
      trt_input_release_all();
      trt_msg drain{};
      while (trt_msg_peek(&drain, true)) {}
      CHECK(!trt_mouse_button(0), "virtual click starts with button up");
      CHECK(trt_input_mouse_button(0, true) && trt_mouse_button(0),
            "pad RT press transitions button down");
      CHECK(!trt_input_mouse_button(0, true), "duplicate pad RT press is ignored");
      CHECK(trt_input_mouse_button(0, false) && !trt_mouse_button(0),
            "pad RT release transitions button up");
      CHECK(!trt_input_mouse_button(0, false), "duplicate pad RT release is ignored");
      trt_msg m{};
      CHECK(trt_msg_peek(&m, true) && m.message == 0x0201 &&
                trt_msg_peek(&m, true) && m.message == 0x0202 &&
                !trt_msg_peek(&m, true),
            "one pad click posts exactly one down and one up message");
    }

    // Soak: rapid repeated virtual clicks with no pointer device and no
    // UI element under the cursor (position never moves, no physical
    // pointer event is ever fed). 1000 press/release cycles must each
    // produce exactly one down + one up, leave the button up, and drain
    // cleanly.
    {
      trt_input_release_all();
      trt_msg drain{};
      while (trt_msg_peek(&drain, true)) {}
      int downs = 0, ups = 0, down_msgs = 0, up_msgs = 0;
      for (int i = 0; i < 1000; ++i) {
        if (trt_input_mouse_button(0, true)) ++downs;
        if (trt_input_mouse_button(0, false)) ++ups;
        // Interleaved virtual-cursor motion with no target under it.
        trt_input_mouse_delta_raw(3, -2);
        trt_input_mouse_delta_raw(-3, 2);
        trt_msg m{};
        while (trt_msg_peek(&m, true)) {
          if (m.message == 0x0201) ++down_msgs;
          else if (m.message == 0x0202) ++up_msgs;
        }
      }
      CHECK(downs == 1000 && ups == 1000 && !trt_mouse_button(0),
            "1000 rapid virtual clicks: one down and one up each, button ends up");
      CHECK(down_msgs == 1000 && up_msgs == 1000,
            "1000 rapid virtual clicks: 1000 down and 1000 up messages queued");
      CHECK(!trt_msg_pending(), "message ring drained after soak");
    }
  }

  // ---- controller remap: parse, apply, guest-read transform ----
  {
    trt_pad_remap_cfg cfg = trt_pad_remap_identity();
    CHECK(trt_pad_remap_is_identity(cfg), "remap default config is identity");
    u16 btns = 0xF3FF;
    u8 tl = 200, tr = 30;
    i16 lx = -32768, ly = 32767, rx = 1234, ry = -5678;
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(btns == 0xF3FF && tl == 200 && tr == 30 && lx == -32768 &&
              ly == 32767 && rx == 1234 && ry == -5678,
          "identity remap leaves the sample untouched");

    const int applied = trt_pad_remap_parse_buttons(
        "a=b, B = A ,lb=none,bogus=x,a=zzz,menu=guide", cfg);
    CHECK(applied == 4, "button map applies valid pairs, skips garbage");
    CHECK(cfg.button_map[12] == 0x2000 && cfg.button_map[13] == 0x1000 &&
              cfg.button_map[8] == 0 && cfg.button_map[4] == 0x0400,
          "button map: a<->b swap, lb disabled, menu->guide");
    btns = 0x1000;
    tl = tr = 0;
    lx = ly = rx = ry = 0;
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(btns == 0x2000, "mapped A reads as B (no chaining)");
    btns = 0x3100;  // A+B+LB
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(btns == 0x3000, "A+B swap in place, disabled LB dropped");

    cfg = trt_pad_remap_identity();
    cfg.swap_sticks = true;
    cfg.invert_ly = true;
    btns = 0;
    tl = 10;
    tr = 250;
    lx = 1000;
    ly = 2000;
    rx = 3000;
    ry = -4000;
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(lx == 3000 && ly == 4000 && rx == 1000 && ry == 2000,
          "stick swap + invert guest LY");
    cfg = trt_pad_remap_identity();
    cfg.invert_lx = true;
    lx = -32768;
    ly = rx = ry = 0;
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(lx == 32767, "invert clamps -32768 to 32767");

    cfg = trt_pad_remap_identity();
    cfg.deadzone_pct = 50;
    lx = 16383;
    ly = 32767;
    rx = 24575;
    ry = -32768;
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(lx == 0 && ly == 32767 && rx == 16383 && ry == -32768,
          "50% deadzone zeroes centre, rescales, keeps full deflection");
    cfg = trt_pad_remap_identity();
    cfg.sensitivity_pct = 50;
    lx = 20000;
    ly = -20000;
    rx = 32767;
    ry = 0;
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(lx == 10000 && ly == -10000 && rx == 16383,
          "50% sensitivity halves axes");

    cfg = trt_pad_remap_identity();
    cfg.trigger_threshold = 127;
    cfg.swap_triggers = true;
    tl = 255;
    tr = 127;
    lx = ly = rx = ry = 0;
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(tl == 0 && tr == 255, "trigger swap, threshold eats at/below");
    cfg.swap_triggers = false;
    tl = 191;
    tr = 0;
    trt_pad_remap_apply(cfg, &btns, &tl, &tr, &lx, &ly, &rx, &ry);
    CHECK(tl == 127, "trigger above threshold rescales to full range");

    // Through the guest reads: the XInput sample and the per-control
    // reads (DInput/GameInput/WinRT/Steam) must agree.
    trt_input_set_guest_starved(false);
    trt_input_pad_state_n(0, true, 1000, -2000, 3000, -4000, 0x1000u, 200,
                          30);
    trt_pad_sample sample{};
    CHECK(trt_pad_read_sample(0, &sample) &&
              sample.controls.buttons == 0x1000 &&
              sample.controls.lx == 1000,
          "no remap profile: guest reads are the physical pad");
    g_test_remap = trt_pad_remap_identity();
    trt_pad_remap_parse_buttons("a=b", g_test_remap);
    g_test_remap.invert_ry = true;
    g_test_remap_on = true;
    CHECK(trt_pad_read_sample(0, &sample) &&
              sample.controls.buttons == 0x2000 &&
              sample.controls.ry == 4000 && sample.controls.lx == 1000,
          "remap profile applies to the XInput sample read");
    CHECK(trt_pad_down_n(0, 0x2000) && !trt_pad_down_n(0, 0x1000) &&
              trt_pad_thumb_n(0, 3) == 4000 &&
              trt_pad_trigger_n(0, 0) == 200,
          "remap applies to per-control reads (DInput/GameInput)");
    g_test_remap_on = false;
    CHECK(trt_pad_read_sample(0, &sample) &&
              sample.controls.buttons == 0x1000,
          "remap off restores physical reads");
  }

  // ---- SDL/FNA UWP lifecycle + controller hotplug notifications ----
  // These are the same trt_lifecycle_* entry points src/host/main.cpp calls
  // on CoreApplication Suspend/Resume/EnteredBackground/LeavingBackground
  // and CoreWindow Activated/VisibilityChanged. They must release held
  // input and queue the Win32 messages SDL2/FNA/native games read.
  {
    trt_msg drain{};
    while (trt_msg_peek(&drain, true)) {}

    struct {
      u32 size, style;
      void* proc;
      int class_extra, window_extra;
      void* instance;
      void* icon;
      void* cursor;
      void* background;
      const u16* menu;
      const u16* name;
      void* small_icon;
    } lcls{};
    lcls.size = sizeof(lcls);
    lcls.name = reinterpret_cast<const u16*>(u"TiramisuLifecycleTest");
    lcls.proc = reinterpret_cast<void*>(&focus_window_proc);
    CHECK(trt_RegisterClassExW(&lcls) != 0, "registered lifecycle test class");
    auto* win = trt_CreateWindowExW(0, lcls.name, nullptr, 0x10000000u,
                                    0, 0, 640, 480, nullptr, nullptr,
                                    nullptr, nullptr);
    CHECK(win && trt_GetFocus() == win,
          "lifecycle test window owns keyboard focus");
    const u64 win_hwnd = reinterpret_cast<u64>(win);

    // Focus loss: held key/mouse/pad release + SDL2 focus messages.
    trt_input_key_event2('K', true, 0x25, 0, 0);
    trt_input_mouse_button(0, true);
    trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0x1000, 0, 0);
    CHECK(trt_key_down('K') && trt_mouse_button(0) && trt_pad_down(0x1000),
          "inputs held before focus loss are visible");
    while (trt_msg_peek(&drain, true)) {}
    trt_lifecycle_focus(false);
    CHECK(!trt_lifecycle_focused() && !trt_key_down('K') &&
              !trt_mouse_button(0) && !trt_pad_down(0x1000),
          "focus loss releases held keys, buttons and pad state");
    CHECK(trt_GetForegroundWindow() == nullptr && trt_GetFocus() == nullptr,
          "focus loss clears guest foreground and focus");
    bool loss_app = false, loss_nc = false, loss_act = false, loss_kill = false;
    bool key_up = false, mouse_up = false;
    trt_msg m{};
    while (trt_msg_peek(&m, true)) {
      if (m.target_window == win_hwnd) {
        if (m.message == 0x001Cu && m.wparam == 0) loss_app = true;
        if (m.message == 0x0086u && m.wparam == 0) loss_nc = true;
        if (m.message == 0x0006u && m.wparam == 0) loss_act = true;
        if (m.message == 0x0008u && m.wparam == 0) loss_kill = true;
      }
      if (m.message == 0x0101u && m.wparam == 'K') key_up = true;
      if (m.message == 0x0202u) mouse_up = true;
    }
    CHECK(loss_app && loss_nc && loss_act && loss_kill,
          "focus loss queues WM_ACTIVATEAPP/NC/ACTIVATE/KILLFOCUS to window");
    CHECK(key_up && mouse_up,
          "focus loss queues key-up and mouse-up releases");

    trt_lifecycle_focus(true);
    CHECK(trt_lifecycle_focused() && trt_GetForegroundWindow() == win &&
              trt_GetFocus() == win,
          "focus regain restores guest foreground and focus");
    bool gain_app = false, gain_nc = false, gain_act = false, gain_set = false;
    while (trt_msg_peek(&m, true)) {
      if (m.target_window != win_hwnd) continue;
      if (m.message == 0x001Cu && m.wparam == 1) gain_app = true;
      if (m.message == 0x0086u && m.wparam == 1) gain_nc = true;
      if (m.message == 0x0006u && m.wparam == 1) gain_act = true;
      if (m.message == 0x0007u && m.wparam == 0) gain_set = true;
    }
    CHECK(gain_app && gain_nc && gain_act && gain_set,
          "focus regain queues WM_ACTIVATEAPP/NC/ACTIVATE/SETFOCUS");

    // Visibility: WM_SHOWWINDOW + WM_SIZE(SIZE_MINIMIZED/RESTORED), and
    // visibility false implies focus loss / true implies focus gain.
    while (trt_msg_peek(&drain, true)) {}
    trt_lifecycle_visibility(false);
    CHECK(!trt_lifecycle_visible() && !trt_lifecycle_focused(),
          "visibility false hides and deactivates the guest");
    bool hide_show = false, hide_size = false;
    while (trt_msg_peek(&m, true)) {
      if (m.target_window != win_hwnd) continue;
      if (m.message == 0x0018u && m.wparam == 0) hide_show = true;
      if (m.message == 0x0005u && m.wparam == 1) hide_size = true;
    }
    CHECK(hide_show && hide_size,
          "visibility false queues WM_SHOWWINDOW(FALSE) + SIZE_MINIMIZED");
    trt_lifecycle_visibility(true);
    CHECK(trt_lifecycle_visible() && trt_lifecycle_focused(),
          "visibility true shows and reactivates the guest");
    bool show_show = false, show_size = false;
    while (trt_msg_peek(&m, true)) {
      if (m.target_window != win_hwnd) continue;
      if (m.message == 0x0018u && m.wparam == 1) show_show = true;
      if (m.message == 0x0005u && m.wparam == 0) show_size = true;
    }
    CHECK(show_show && show_size,
          "visibility true queues WM_SHOWWINDOW(TRUE) + SIZE_RESTORED");

    // Suspend/resume: power broadcast + hidden/minimized/focus loss on
    // suspend, restored/focus gain on resume, inputs released both ways.
    trt_input_key_event2('J', true, 0x24, 0, 0);
    trt_input_mouse_button(0, true);
    trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0x2000, 0, 0);
    while (trt_msg_peek(&drain, true)) {}
    trt_lifecycle_suspend();
    CHECK(trt_lifecycle_suspended() && trt_lifecycle_in_background() &&
              !trt_lifecycle_visible() && !trt_lifecycle_focused(),
          "suspend marks lifecycle state and deactivates input");
    CHECK(!trt_key_down('J') && !trt_mouse_button(0) &&
              !trt_pad_down(0x2000),
          "suspend releases held keys, buttons and pad state");
    bool pwr_suspend = false, sus_hide = false, sus_focus = false;
    while (trt_msg_peek(&m, true)) {
      if (m.target_window != win_hwnd) continue;
      if (m.message == 0x0218u && m.wparam == 4) pwr_suspend = true;
      if (m.message == 0x0018u && m.wparam == 0) sus_hide = true;
      if (m.message == 0x0008u && m.wparam == 0) sus_focus = true;
    }
    CHECK(pwr_suspend && sus_hide && sus_focus,
          "suspend queues WM_POWERBROADCAST(PBT_APMSUSPEND) and focus loss");

    trt_lifecycle_resume();
    CHECK(!trt_lifecycle_suspended() && !trt_lifecycle_in_background() &&
              trt_lifecycle_visible() && trt_lifecycle_focused(),
          "resume clears suspend/background and restores focus");
    bool pwr_resume = false, res_show = false, res_focus = false;
    while (trt_msg_peek(&m, true)) {
      if (m.target_window != win_hwnd) continue;
      if (m.message == 0x0218u && m.wparam == 18) pwr_resume = true;
      if (m.message == 0x0018u && m.wparam == 1) res_show = true;
      if (m.message == 0x0007u && m.wparam == 0) res_focus = true;
    }
    CHECK(pwr_resume && res_show && res_focus,
          "resume queues PBT_APMRESUMEAUTOMATIC, WM_SHOWWINDOW + WM_SETFOCUS");

    while (trt_msg_peek(&drain, true)) {}
    trt_lifecycle_focus(true);
    trt_lifecycle_visibility(true);
    trt_lifecycle_suspend();
    trt_lifecycle_resume();
    while (trt_msg_peek(&drain, true)) {}
    trt_lifecycle_focus(true);
    trt_lifecycle_visibility(true);
    CHECK(!trt_msg_pending(),
          "repeated lifecycle edges do not duplicate queued messages");

    // Controller removal/reconnection: WM_DEVICECHANGE (registered window
    // + top-level broadcast) and WM_INPUT_DEVICE_CHANGE (RIDEV_DEVNOTIFY).
    struct dbdi {
      u32 size;
      u32 devicetype;
      u32 reserved;
      u8 guid[16];
    } filter{};
    filter.size = sizeof(filter);
    filter.devicetype = 5;  // DBT_DEVTYP_DEVICEINTERFACE
    static const u8 hid_guid[16] = {
        0xB2, 0x55, 0x1E, 0x4D, 0x6F, 0xF1, 0xCF, 0x11,
        0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30};
    memcpy(filter.guid, hid_guid, sizeof(filter.guid));
    // Use a message-only recipient like SDL2's joystick thread so the
    // registered WM_DEVICECHANGE can be distinguished from the ordinary
    // top-level broadcast (which Windows still sends after unregister).
    auto* msg_win = trt_CreateWindowExW(0, lcls.name, nullptr, 0,
                                        0, 0, 0, 0,
                                        reinterpret_cast<void*>(
                                            static_cast<uintptr_t>(-3)),
                                        nullptr, nullptr, nullptr);
    CHECK(msg_win != nullptr, "created message-only device notify window");
    const u64 msg_hwnd = reinterpret_cast<u64>(msg_win);
    void* note = trt_RegisterDeviceNotificationW(msg_win, &filter, 0);
    CHECK(note != nullptr, "RegisterDeviceNotificationW returns a token");
    struct rid_n { u16 page, usage; u32 flags; u64 hwnd; };
    rid_n raw_devs[2] = {{1, 4, 0x2000u /*RIDEV_DEVNOTIFY*/, win_hwnd},
                         {1, 5, 0x2000u /*RIDEV_DEVNOTIFY*/, win_hwnd}};
    CHECK(trt_RegisterRawInputDevices(raw_devs, 2, 16) == 1,
          "RegisterRawInputDevices gamepad DEVNOTIFY");
    while (trt_msg_peek(&drain, true)) {}

    trt_input_pad_state_n(0, false, 0, 0, 0, 0, 0, 0, 0);
    CHECK(!trt_pad_connected(0), "pad 0 reports disconnected");
    bool dev_remove = false, dev_broadcast = false, raw_remove = false;
    while (trt_msg_peek(&m, true)) {
      if (m.message == 0x0219u && m.wparam == 0x8004u) {
        const u32* hdr = reinterpret_cast<const u32*>(uintptr_t(m.lparam));
        if (hdr[0] >= 12 && hdr[1] == 5) {
          if (m.target_window == msg_hwnd) dev_remove = true;
          if (m.target_window == win_hwnd) dev_broadcast = true;
        }
      }
      if (m.message == 0x00FEu && m.wparam == 2 &&
          m.lparam == 0x00060003LL && m.target_window == win_hwnd)
        raw_remove = true;
    }
    CHECK(dev_remove,
          "disconnect queues WM_DEVICECHANGE removal to registered window");
    CHECK(dev_broadcast,
          "disconnect also broadcasts WM_DEVICECHANGE to top-level window");
    CHECK(raw_remove, "disconnect queues WM_INPUT_DEVICE_CHANGE removal");

    while (trt_msg_peek(&drain, true)) {}
    trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0x1000, 0, 0);
    CHECK(trt_pad_connected(0) && trt_pad_down(0x1000),
          "pad 0 reconnects with its sample");
    bool dev_arrive = false, raw_arrive = false;
    while (trt_msg_peek(&m, true)) {
      if (m.message == 0x0219u && m.wparam == 0x8000u) {
        const u32* hdr = reinterpret_cast<const u32*>(uintptr_t(m.lparam));
        if (hdr[0] >= 12 && hdr[1] == 5 && m.target_window == msg_hwnd)
          dev_arrive = true;
      }
      if (m.message == 0x00FEu && m.wparam == 1 &&
          m.lparam == 0x00060003LL && m.target_window == win_hwnd)
        raw_arrive = true;
    }
    CHECK(dev_arrive, "reconnect queues WM_DEVICECHANGE arrival");
    CHECK(raw_arrive, "reconnect queues WM_INPUT_DEVICE_CHANGE arrival");

    // Unregistering stops the registered/RAWINPUT delivery paths; the
    // ordinary top-level WM_DEVICECHANGE broadcast remains (as on Windows).
    CHECK(trt_UnregisterDeviceNotification(note) == 1,
          "UnregisterDeviceNotification accepts the token");
    rid_n raw_rem[2] = {{1, 4, 1 /*RIDEV_REMOVE*/, 0},
                        {1, 5, 1 /*RIDEV_REMOVE*/, 0}};
    CHECK(trt_RegisterRawInputDevices(raw_rem, 2, 16) == 1,
          "RegisterRawInputDevices removes DEVNOTIFY targets");
    while (trt_msg_peek(&drain, true)) {}
    trt_input_pad_state_n(0, false, 0, 0, 0, 0, 0, 0, 0);
    trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0, 0, 0);
    bool registered_dev = false, any_raw = false;
    while (trt_msg_peek(&m, true)) {
      if (m.message == 0x0219u && m.target_window == msg_hwnd)
        registered_dev = true;
      if (m.message == 0x00FEu) any_raw = true;
    }
    CHECK(!registered_dev && !any_raw,
          "unregistered device notifications deliver no further events");

    // On-screen keyboard hook contract: FNA StartTextInput uses this path;
    // offline without a host hook it fails visibly (false) instead of
    // pretending a keyboard was shown.
    trt_input_set_osk_hooks(&test_osk_show, &test_osk_visible);
    CHECK(!trt_input_osk_visible(), "OSK starts hidden");
    CHECK(trt_input_osk_show(true) && g_test_osk_visible &&
              trt_input_osk_visible(),
          "OSK show hook updates visible state");
    CHECK(trt_input_osk_show(false) && !g_test_osk_visible &&
              !trt_input_osk_visible(),
          "OSK hide hook clears visible state");
    trt_input_set_osk_hooks(nullptr, nullptr);
    CHECK(!trt_input_osk_show(true) && !trt_input_osk_visible(),
          "no OSK host hook reports unavailable/hidden, not fake success");
  }

  printf(failures ? "\nRESULT: %d FAILURES\n" : "\nRESULT: ALL PASS\n",
         failures);
  return failures ? 1 : 0;
}
