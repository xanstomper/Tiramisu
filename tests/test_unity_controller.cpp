// tiramisu/tests/test_unity_controller.cpp
// Offline integration test for Unity controller discovery: the sequences
// SDL2, Rewired and InControl run against an Xbox pad on Windows.
// Verifies RawInput HID identity (VID_045E&PID_02EA&IG_00, usage 1/5,
// RIDI_PREPARSEDDATA), HID open/preparsed caps, and DirectInput 8 identity
// properties (GUIDANDPATH/VIDPID/PRODUCTNAME), DIDEVICEINSTANCE product
// GUID, c_dfDIJoystick2, and live DIJOYSTATE2 polling from one shared pad
// sample (no duplicate or dead input).
#include "../src/trt/trt.h"
#include "../src/trt/input.h"
#include "../src/trt/bridge_hid.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C" {
int trt_bridge_register_dinput(void);
int trt_bridge_register_hid(void);
u32 TRT_STDCALL trt_RegisterRawInputDevices(const void*, u32, u32);
u32 TRT_STDCALL trt_GetRawInputDeviceList(void*, u32*, u32);
u32 TRT_STDCALL trt_GetRawInputDeviceInfoA(void*, u32, void*, u32*);
u32 TRT_STDCALL trt_GetRawInputDeviceInfoW(void*, u32, void*, u32*);
}

namespace {

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

struct guid {
  u32 d1;
  u16 d2, d3;
  u8 d4[8];
};
static_assert(sizeof(guid) == 16, "GUID is 16 bytes");

static const guid GUID_XAxis = {0xA36D02E0, 0xC9F3, 0x11CF,
                                {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_YAxis = {0xA36D02E1, 0xC9F3, 0x11CF,
                                {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_ZAxis = {0xA36D02E2, 0xC9F3, 0x11CF,
                                {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_RxAxis = {0xA36D02E3, 0xC9F3, 0x11CF,
                                 {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_RyAxis = {0xA36D02E4, 0xC9F3, 0x11CF,
                                 {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_RzAxis = {0xA36D02E5, 0xC9F3, 0x11CF,
                                 {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_Button = {0xA36D02E7, 0xC9F3, 0x11CF,
                                 {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_POV = {0xA36D02E9, 0xC9F3, 0x11CF,
                              {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
// GUID_DEVCLASS_HIDCLASS {4D1E55B2-F16F-11CF-88CB-001111000030}
static const guid GUID_DEVCLASS_HIDCLASS = {
    0x4D1E55B2, 0xF16F, 0x11CF, {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};

struct diobject_format {
  const guid* pguid;
  u32 ofs, type, flags;
};
struct data_format {
  u32 size, obj_size, flags, data_size, num_objs;
  const diobject_format* rgodf;
};
struct prop_header {
  u32 size, header_size, obj, how;
};
struct prop_dword {
  prop_header h;
  u32 data;
};
struct prop_string {
  prop_header h;
  u16 wsz[260];
};
struct prop_guidpath {
  prop_header h;
  guid guid_class;
  u16 path[260];
};
static_assert(sizeof(prop_dword) == 20, "DIPROPDWORD is 20 bytes");
static_assert(sizeof(prop_string) == 536, "DIPROPSTRING is 536 bytes");
static_assert(sizeof(prop_guidpath) == 552, "DIPROPGUIDANDPATH is 552 bytes");

struct hidp_caps {
  u16 usage, usage_page;
  u16 in_len, out_len, feat_len;
  u16 reserved[17];
  u16 n_link, n_in_btn, n_in_val, n_in_idx;
  u16 n_out_btn, n_out_val, n_out_idx;
  u16 n_feat_btn, n_feat_val, n_feat_idx;
};
struct hidd_attributes {
  u32 size;
  u16 vid, pid, version;
};

const guid* make_diprop(u32 id) {
  return reinterpret_cast<const guid*>(static_cast<uintptr_t>(id));
}
void wide_to_ascii(const u16* in, char* out, size_t cap) {
  size_t i = 0;
  if (in) for (; in[i] && i + 1 < cap; ++i)
    out[i] = (in[i] < 0x80) ? (char)in[i] : '?';
  out[i] = 0;
}
bool wide_equals(const u16* a, const u16* b) {
  if (!a || !b) return false;
  while (*a && *b) {
    if (*a != *b) return false;
    ++a; ++b;
  }
  return *a == *b;
}
bool wide_contains(const u16* s, const char* needle) {
  char buf[512];
  wide_to_ascii(s, buf, sizeof(buf));
  return strstr(buf, needle) != nullptr;
}
bool guid_eq(const guid& a, const guid& b) {
  return memcmp(&a, &b, sizeof(guid)) == 0;
}

}  // namespace

int main() {
  trt_bridge_boot(nullptr);
  trt_bridge_register_dinput();
  trt_bridge_register_hid();
  printf("tiramisu Unity Rewired/InControl/InputSystem+SDL2 controller test\n");

  using DI8Create_t = int(TRT_GUEST_ABI*)(void*, u32, const u8*, void**, void*);
  auto pDI8C = (DI8Create_t)trt_resolve_module(nullptr, "dinput8.dll",
                                               "DirectInput8Create", 0);
  using HidP_GetCaps_t = u32(TRT_GUEST_ABI*)(void*, void*);
  auto pHidPGetCaps = (HidP_GetCaps_t)trt_resolve_module(nullptr, "hid.dll",
                                                          "HidP_GetCaps", 0);
  using HidD_GetAttributes_t = int(TRT_GUEST_ABI*)(void*, void*);
  auto pHidDGetAttributes =
      (HidD_GetAttributes_t)trt_resolve_module(nullptr, "hid.dll",
                                               "HidD_GetAttributes", 0);
  CHECK(pDI8C && pHidPGetCaps && pHidDGetAttributes,
        "dinput8 and hid entry points resolve");

  // Only pad 0 is present for the deterministic enumeration sequence.
  for (u32 i = 0; i < 4; ++i)
    trt_input_pad_state_n(i, false, 0, 0, 0, 0, 0, 0, 0);
  trt_input_pad_state_n(0, true, 30000, 0, 0, -20000, 0x1001u /*A+DpadUp*/,
                        200, 0);

  // ---- SDL2 RawInput HID probe -------------------------------------------
  struct rid { u16 page, usage; u32 flags; u64 hwnd; };
  rid gamepad_reg[2] = {{1, 4, 0, 0}, {1, 5, 0, 0}};  // joystick + gamepad
  CHECK(trt_RegisterRawInputDevices(gamepad_reg, 2, sizeof(rid)) == 1,
        "SDL2 registers RawInput joystick/gamepad usages");
  u32 ndev = 0;
  CHECK(trt_GetRawInputDeviceList(nullptr, &ndev, 16) == 0 && ndev >= 3,
        "RawInput device list includes the virtual gamepad");
  struct rid_list { u64 h; u32 type; u32 pad; };
  rid_list list[8] = {};
  u32 cap = 8;
  const u32 listed = trt_GetRawInputDeviceList(list, &cap, 16);
  u64 pad_handle = 0;
  for (u32 i = 0; i < listed && i < 8; ++i)
    if (list[i].type == 2 /*RIM_TYPEHID*/) pad_handle = list[i].h;
  CHECK(pad_handle == 0x00060003ULL, "RawInput RIM_TYPEHID handle is pad 0");

  // SDL2 looks for the IG_ marker in RIDI_DEVICENAME via the W form.
  u16 raw_path_w[160] = {};
  u32 raw_path_chars = 160;
  CHECK(trt_GetRawInputDeviceInfoW((void*)(uintptr_t)pad_handle,
                                   0x20000007u /*RIDI_DEVICENAME*/,
                                   raw_path_w, &raw_path_chars) > 0 &&
            wide_contains(raw_path_w, "VID_045E&PID_02EA&IG_00"),
        "RIDI_DEVICENAMEW advertises VID_045E&PID_02EA&IG_00");
  char raw_path_a[160] = {};
  u32 raw_path_bytes = sizeof(raw_path_a);
  CHECK(trt_GetRawInputDeviceInfoA((void*)(uintptr_t)pad_handle,
                                   0x20000007u, raw_path_a,
                                   &raw_path_bytes) > 0 &&
            strstr(raw_path_a, "HID#VID_045E&PID_02EA&IG_00#") != nullptr,
        "RIDI_DEVICENAMEA carries the canonical IG_00 HID path");

  u32 info[8] = {};
  u32 isz = sizeof(info);
  CHECK(trt_GetRawInputDeviceInfoA((void*)(uintptr_t)pad_handle,
                                   0x2000000bu /*RIDI_DEVICEINFO*/,
                                   info, &isz) == sizeof(info) &&
            info[0] == sizeof(info) && info[1] == 2 &&
            info[2] == 0x045Eu && info[3] == 0x02EAu &&
            (info[5] & 0xFFFFu) == 0x0001u && (info[5] >> 16) == 0x0005u,
        "RIDI_DEVICEINFO reports Microsoft 045E:02EA usage page 1 usage 5");

  // RIDI_PREPARSEDDATA + HidP_GetCaps (SDL2 HIDAPI / raw HID readers).
  u32 psz = 0;
  CHECK(trt_GetRawInputDeviceInfoA((void*)(uintptr_t)pad_handle,
                                   0x20000005u /*RIDI_PREPARSEDDATA*/,
                                   nullptr, &psz) == 0 && psz > 0,
        "RIDI_PREPARSEDDATA size query reports a blob");
  alignas(8) u8 preparsed[4096] = {};
  u32 pgot = psz;
  CHECK(pgot <= sizeof(preparsed) &&
            trt_GetRawInputDeviceInfoA((void*)(uintptr_t)pad_handle,
                                       0x20000005u, preparsed, &pgot) == psz &&
            pgot == psz,
        "RIDI_PREPARSEDDATA copies the HID preparsed blob");
  u32 psmall = 4;
  CHECK(trt_GetRawInputDeviceInfoA((void*)(uintptr_t)pad_handle,
                                   0x20000005u, preparsed, &psmall) ==
                0xFFFFFFFFu &&
            psmall == psz,
        "RIDI_PREPARSEDDATA short buffer fails with the required size");
  hidp_caps pcaps{};
  CHECK(pHidPGetCaps(preparsed, &pcaps) == 0 &&
            pcaps.usage_page == 0x0001 && pcaps.usage == 0x0005 &&
            pcaps.in_len == 13,
        "RawInput preparsed data yields Gamepad caps via HidP_GetCaps");

  // The RawInput path must open through CreateFileW/HID as the same device.
  void* hid_handle = nullptr;
  CHECK(trt_hid_try_open(raw_path_w, &hid_handle) == 1 &&
            hid_handle && hid_handle != (void*)(uintptr_t)-1,
        "RawInput device path opens the synthesized HID gamepad");
  hidd_attributes hattr{};
  hattr.size = sizeof(hattr);
  CHECK(hid_handle && pHidDGetAttributes(hid_handle, &hattr) == 1 &&
            hattr.vid == 0x045Eu && hattr.pid == 0x02EAu,
        "HidD_GetAttributes agrees with RawInput VID/PID");

  // ---- DirectInput 8 (SDL2 duplicate check + Rewired/InControl) ----------
  void* di8 = nullptr;
  CHECK(pDI8C(nullptr, 0x0800u, nullptr, &di8, nullptr) == 0 && di8 != nullptr,
        "DirectInput8Create returns the factory");
  if (!di8) {
    printf("\nRESULT: FAILURES\n");
    return 1;
  }
  void** ivt = *(void***)di8;
  auto EnumDevices =
      (int(TRT_GUEST_ABI*)(void*, u32, void*, void*, u32))ivt[4];
  auto CreateDevice =
      (int(TRT_GUEST_ABI*)(void*, const guid*, void**, void*))ivt[3];

  struct enum_ctx {
    int gamepads;
    guid inst_guid;
    guid prod_guid;
    char name[260];
    char product[260];
  } ectx{0, {}, {}, {}, {}};
  auto enum_cb = +[](const void* inst, void* user) TRT_GUEST_ABI -> int {
    auto* ctx = (enum_ctx*)user;
    u32 dev_type = 0;
    memcpy(&dev_type, (const u8*)inst + 36, 4);
    if ((dev_type & 0xFFu) != 0x15u) return 1;
    ++ctx->gamepads;
    memcpy(&ctx->inst_guid, (const u8*)inst + 4, 16);
    memcpy(&ctx->prod_guid, (const u8*)inst + 20, 16);
    const u16* wname = (const u16*)((const u8*)inst + 40);
    const u16* wprod = (const u16*)((const u8*)inst + 560);
    wide_to_ascii(wname, ctx->name, sizeof(ctx->name));
    wide_to_ascii(wprod, ctx->product, sizeof(ctx->product));
    return 1;
  };
  CHECK(EnumDevices(di8, 4 /*DI8DEVCLASS_GAMECTRL*/, (void*)enum_cb, &ectx,
                    0) == 0 &&
            ectx.gamepads == 1 && strstr(ectx.name, "Xbox") != nullptr,
        "Rewired/InControl EnumDevices(GAMECTRL) finds exactly one pad");
  u32 prod_data1 = 0;
  memcpy(&prod_data1, &ectx.prod_guid, 4);
  CHECK(prod_data1 == 0x02EA045Eu &&
            memcmp(ectx.prod_guid.d4 + 2, "PIDVID", 6) == 0,
        "DIDEVICEINSTANCE guidProduct encodes VID/PID + PIDVID");

  void* pad = nullptr;
  CHECK(CreateDevice(di8, &ectx.inst_guid, &pad, nullptr) == 0 && pad != nullptr,
        "CreateDevice(guidInstance) succeeds");
  if (!pad) {
    printf("\nRESULT: FAILURES\n");
    return 1;
  }
  void** pvt = *(void***)pad;
  auto GetProperty =
      (int(TRT_GUEST_ABI*)(void*, const guid*, void*))pvt[5];
  auto Acquire = (int(TRT_GUEST_ABI*)(void*))pvt[7];
  auto GetDeviceState =
      (int(TRT_GUEST_ABI*)(void*, u32, void*))pvt[9];
  auto SetDataFormat =
      (int(TRT_GUEST_ABI*)(void*, const void*))pvt[11];
  auto SetCoop = (int(TRT_GUEST_ABI*)(void*, void*, u32))pvt[13];
  auto GetDeviceInfo = (int(TRT_GUEST_ABI*)(void*, void*))pvt[15];
  auto Poll = (int(TRT_GUEST_ABI*)(void*))pvt[25];
  auto ReleaseDev = (u32(TRT_GUEST_ABI*)(void*))pvt[2];
  auto ReleaseFactory = (u32(TRT_GUEST_ABI*)(void*))ivt[2];

  u8 dev_info[1080] = {};
  *(u32*)dev_info = sizeof(dev_info);
  CHECK(GetDeviceInfo(pad, dev_info) == 0 &&
            memcmp(dev_info + 4, &ectx.inst_guid, 16) == 0 &&
            memcmp(dev_info + 20, &ectx.prod_guid, 16) == 0 &&
            *(u32*)(dev_info + 36) == 0x00010215u &&
            wide_contains((const u16*)(dev_info + 560), "Xbox"),
        "GetDeviceInfo carries the product GUID and Xbox product name");

  prop_guidpath gp{};
  gp.h.size = sizeof(gp);
  gp.h.header_size = sizeof(prop_header);
  gp.h.obj = 0;
  gp.h.how = 0;  // DIPH_DEVICE
  CHECK(GetProperty(pad, make_diprop(12 /*DIPROP_GUIDANDPATH*/), &gp) == 0 &&
            guid_eq(gp.guid_class, GUID_DEVCLASS_HIDCLASS),
        "GetProperty(DIPROP_GUIDANDPATH) succeeds with HID class GUID");
  CHECK(wide_contains(gp.path, "VID_045E&PID_02EA&IG_00") &&
            wide_equals(gp.path, raw_path_w),
        "DirectInput GUIDANDPATH matches RawInput IG_00 path (SDL2 dedup)");

  prop_dword vp{};
  vp.h.size = sizeof(vp);
  vp.h.header_size = sizeof(prop_header);
  CHECK(GetProperty(pad, make_diprop(24 /*DIPROP_VIDPID*/), &vp) == 0 &&
            vp.data == 0x02EA045Eu,
        "GetProperty(DIPROP_VIDPID) returns MAKELONG(045E, 02EA)");

  prop_string pn{};
  pn.h.size = sizeof(pn);
  pn.h.header_size = sizeof(prop_header);
  CHECK(GetProperty(pad, make_diprop(14 /*DIPROP_PRODUCTNAME*/), &pn) == 0 &&
            wide_contains(pn.wsz, "Xbox"),
        "GetProperty(DIPROP_PRODUCTNAME) returns the Xbox product name");
  prop_string iname{};
  iname.h.size = sizeof(iname);
  iname.h.header_size = sizeof(prop_header);
  CHECK(GetProperty(pad, make_diprop(13 /*DIPROP_INSTANCENAME*/), &iname) == 0 &&
            wide_contains(iname.wsz, "Xbox"),
        "GetProperty(DIPROP_INSTANCENAME) returns the instance name");
  prop_string tname{};
  tname.h.size = sizeof(tname);
  tname.h.header_size = sizeof(prop_header);
  CHECK(GetProperty(pad, make_diprop(26 /*DIPROP_TYPENAME*/), &tname) == 0 &&
            wide_contains(tname.wsz, "Gamepad"),
        "GetProperty(DIPROP_TYPENAME) reports Gamepad");
  prop_dword jid{};
  jid.h.size = sizeof(jid);
  jid.h.header_size = sizeof(prop_header);
  CHECK(GetProperty(pad, make_diprop(15 /*DIPROP_JOYSTICKID*/), &jid) == 0 &&
            jid.data == 0u,
        "GetProperty(DIPROP_JOYSTICKID) reports pad 0");

  // c_dfDIJoystick2 shape: 164 objects, 272-byte DIJOYSTATE2.
  static diobject_format joy2_objs[164] = {};
  static const guid* const axes[6] = {&GUID_XAxis, &GUID_YAxis, &GUID_ZAxis,
                                      &GUID_RxAxis, &GUID_RyAxis, &GUID_RzAxis};
  for (int i = 0; i < 6; ++i)
    joy2_objs[i] = {axes[i], (u32)(i * 4), 0x00FFFF03u, 0};
  joy2_objs[6] = {&GUID_POV, 32, 0x00000010u, 0};
  for (int i = 0; i < 12; ++i)
    joy2_objs[7 + i] = {&GUID_Button, (u32)(48 + i), 0x00FFFF0Cu, 0};
  data_format joy2_fmt{32, 24, 1 /*DIDF_ABSAXIS*/, 272, 164, joy2_objs};
  CHECK(SetDataFormat(pad, &joy2_fmt) == 0,
        "SetDataFormat(&c_dfDIJoystick2) accepted");
  CHECK(SetCoop(pad, nullptr, 0x00000005u /*BACKGROUND|NONEXCLUSIVE*/) == 0,
        "SetCooperativeLevel succeeds");
  CHECK(Acquire(pad) == 0, "Acquire succeeds");

  alignas(8) u8 joy[272] = {};
  CHECK(GetDeviceState(pad, sizeof(joy), joy) == 0,
        "GetDeviceState(sizeof(DIJOYSTATE2)) succeeds");
  i32 lX = 0, lY = 0, lZ = 0, lRx = 0, lRy = 0, lRz = 0;
  u32 pov = 0xFFFFFFFFu;
  memcpy(&lX, joy + 0, 4);
  memcpy(&lY, joy + 4, 4);
  memcpy(&lZ, joy + 8, 4);
  memcpy(&lRx, joy + 12, 4);
  memcpy(&lRy, joy + 16, 4);
  memcpy(&lRz, joy + 20, 4);
  memcpy(&pov, joy + 32, 4);
  CHECK(lX > 60000 && lY == 32768 && lRx == 32768 && lRy > 50000 &&
            lZ == 32768 + 200 * 128 && lRz == 0 &&
            pov == 0u && (joy[48] & 0x80u) != 0 && (joy[58] & 0x80u) != 0,
        "DIJOYSTATE2 maps sticks, combined trigger Z, POV and A/LT buttons");

  // Polling sequence: release A, press B, see only B on the next state.
  trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0x2000u /*B*/, 0, 0);
  CHECK(Poll(pad) == 0 && GetDeviceState(pad, sizeof(joy), joy) == 0 &&
            (joy[48] & 0x80u) == 0 && (joy[49] & 0x80u) != 0 &&
            joy[58] == 0,
        "DirectInput Poll/GetDeviceState tracks A release + B press");

  // Hot-unplug: both enumerations must see zero controllers.
  trt_input_pad_state_n(0, false, 0, 0, 0, 0, 0, 0, 0);
  u32 ndev2 = 0;
  CHECK(trt_GetRawInputDeviceList(nullptr, &ndev2, 16) == 0 && ndev2 == 2,
        "RawInput list drops the gamepad when disconnected");
  struct only_ctx { int gamepads; } octx{0};
  auto only_cb = +[](const void*, void* user) TRT_GUEST_ABI -> int {
    ++((only_ctx*)user)->gamepads;
    return 1;
  };
  CHECK(EnumDevices(di8, 4, (void*)only_cb, &octx, 0) == 0 &&
            octx.gamepads == 0,
        "DirectInput EnumDevices(GAMECTRL) reports zero disconnected pads");

  ReleaseDev(pad);
  ReleaseFactory(di8);
  (void)raw_path_chars;
  (void)raw_path_bytes;
  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
