// tiramisu/tests/test_dinput2.cpp
// DirectInput 8, second wave: buffered input, properties, force feedback,
// GetObjectInfo, FindDevice, EnumDevicesBySemantics, multi-pad. Drives the
// COM vtables directly (host side), no guest PE needed.
#include "../src/trt/trt.h"
#include "../src/trt/input.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_dinput(void);
void TRT_GUEST_ABI trt_di_feed_move(i32 dx, i32 dy);
void TRT_GUEST_ABI trt_di_feed_button(i32 btn, u32 down);
void TRT_GUEST_ABI trt_di_feed_key(u16 dik, u32 down);
}

// Standard DirectInput GUIDs (dinput.h).
struct guid {
  u32 d1;
  u16 d2, d3;
  u8 d4[8];
};
static const guid GUID_SysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF,
                                   {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_SysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF,
                                      {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_XAxis = {0xA36D02E0, 0xC9F3, 0x11CF,
                                {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_YAxis = {0xA36D02E1, 0xC9F3, 0x11CF,
                                {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_ZAxis = {0xA36D02E2, 0xC9F3, 0x11CF,
                                {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_Button = {0xA36D02E7, 0xC9F3, 0x11CF,
                                 {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const guid GUID_ConstantForce = {0x13541C20, 0x8E33, 0x11D0,
                                        {0x9A, 0xD0, 0x00, 0xA0, 0xC9, 0xA0, 0x6E, 0x35}};
static const guid GUID_Spring = {0x13541C27, 0x8E33, 0x11D0,
                                 {0x9A, 0xD0, 0x00, 0xA0, 0xC9, 0xA0, 0x6E, 0x35}};

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

// DIDEVICEOBJECTDATA: 24 bytes.
struct dev_data {
  u32 ofs, data, timestamp, sequence;
  u64 app_data;
};

// DIDATAFORMAT: 32 bytes on 64-bit.
struct diobject_format {
  const guid* pguid;
  u32 ofs, type, flags;
};
struct data_format {
  u32 size, obj_size, flags, data_size, num_objs;
  const diobject_format* rgodf;
};

// DIPROPHEADER (16) + DIPROPDWORD (20) / DIPROPRANGE (24).
struct prop_dword {
  u32 size, header_size, obj, how;
  u32 data;
};
struct prop_range {
  u32 size, header_size, obj, how;
  i32 min, max;
};

static const guid* make_diprop(u32 id) {
  // MAKEDIPROP: the property id itself is passed in the GUID pointer.
  return (const guid*)(uintptr_t)id;
}

int main() {
  trt_backend be{nullptr, nullptr, nullptr, nullptr, nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_dinput();
  printf("tiramisu DirectInput 8 wave-2 test\n");

  using DI8Create_t = int(TRT_GUEST_ABI*)(void*, u32, const u8*, void**, void*);
  auto pDI8C = (DI8Create_t)trt_resolve_module(nullptr, "dinput8.dll", "DirectInput8Create", 0);
  CHECK(pDI8C != nullptr, "DirectInput8Create resolves");
  if (!pDI8C) { printf("\nRESULT: FAILURES\n"); return 1; }
  void* di8 = nullptr;
  CHECK(pDI8C(nullptr, 0x0800u, nullptr, &di8, nullptr) == 0 && di8 != nullptr,
        "DirectInput8Create returns the factory");
  if (!di8) { printf("\nRESULT: FAILURES\n"); return 1; }
  void** ivt = *(void***)di8;
  auto CreateDevice = (int(TRT_GUEST_ABI*)(void*, const guid*, void**, void*))ivt[3];
  auto EnumDevices = (int(TRT_GUEST_ABI*)(void*, u32, void*, void*, u32))ivt[4];
  auto GetDeviceStatus = (int(TRT_GUEST_ABI*)(void*, const guid*))ivt[5];
  auto FindDevice = (int(TRT_GUEST_ABI*)(void*, const guid*, const u16*, void*))ivt[8];
  auto EnumBySem = (int(TRT_GUEST_ABI*)(void*, const u16*, void*, void*, void*, u32))ivt[9];

  // ---- mouse device: buffered input -------------------------------------
  void* mouse = nullptr;
  CHECK(CreateDevice(di8, &GUID_SysMouse, &mouse, nullptr) == 0 && mouse != nullptr,
        "CreateDevice GUID_SysMouse succeeds");
  // The system keyboard GUID resolves to the keyboard device too.
  void* keyboard_dev = nullptr;
  CHECK(CreateDevice(di8, &GUID_SysKeyboard, &keyboard_dev, nullptr) == 0 &&
            keyboard_dev != nullptr,
        "CreateDevice GUID_SysKeyboard succeeds");
  if (keyboard_dev) {
    u8 kstate[256] = {};
    auto kbdGetState = (int(TRT_GUEST_ABI*)(void*, u32, void*))(*(void***)keyboard_dev)[9];
    CHECK(kbdGetState(keyboard_dev, sizeof(kstate), kstate) == 0,
          "keyboard GetDeviceState returns the 256-byte DIK table");
    ((u32(TRT_GUEST_ABI*)(void*))(*(void***)keyboard_dev)[2])(keyboard_dev);
  }
  void** mvt = mouse ? *(void***)mouse : nullptr;
  if (!mouse) { printf("\nRESULT: FAILURES\n"); return 1; }
  auto GetCaps = (int(TRT_GUEST_ABI*)(void*, void*))mvt[3];
  auto GetProperty = (int(TRT_GUEST_ABI*)(void*, const guid*, void*))mvt[5];
  auto SetProperty = (int(TRT_GUEST_ABI*)(void*, const guid*, const void*))mvt[6];
  auto Acquire = (int(TRT_GUEST_ABI*)(void*))mvt[7];
  auto GetDeviceState = (int(TRT_GUEST_ABI*)(void*, u32, void*))mvt[9];
  auto GetDeviceData = (int(TRT_GUEST_ABI*)(void*, u32, void*, u32*, u32))mvt[10];
  auto SetDataFormat = (int(TRT_GUEST_ABI*)(void*, const void*))mvt[11];
  auto SetCoop = (int(TRT_GUEST_ABI*)(void*, void*, u32))mvt[13];
  auto GetObjectInfo = (int(TRT_GUEST_ABI*)(void*, void*, u32, u32))mvt[14];
  auto Poll = (int(TRT_GUEST_ABI*)(void*))mvt[25];
  auto SendDeviceData = (int(TRT_GUEST_ABI*)(void*, u32, const void*, u32*, u32))mvt[26];
  auto ReleaseDev = (u32(TRT_GUEST_ABI*)(void*))mvt[2];

  // SetDataFormat: Wine's real c_dfDIMouse table is accepted; a bad shape is not.
  static const diobject_format mouse_fmt_objs[7] = {
      {&GUID_XAxis, 0, 0x00FFFF03u, 0},
      {&GUID_YAxis, 4, 0x00FFFF03u, 0},
      {&GUID_ZAxis, 8, 0x80FFFF03u, 0},
      {&GUID_Button, 12, 0x00FFFF0Cu, 0},
      {&GUID_Button, 13, 0x00FFFF0Cu, 0},
      {&GUID_Button, 14, 0x80FFFF0Cu, 0},
      {&GUID_Button, 15, 0x80FFFF0Cu, 0},
  };
  data_format mouse_fmt{32, 24, 2, 16, 7, mouse_fmt_objs};
  CHECK(SetDataFormat(mouse, &mouse_fmt) == 0, "SetDataFormat accepts the mouse shape");
  data_format bad_fmt{32, 24, 0, 8, 2, mouse_fmt_objs};
  CHECK(SetDataFormat(mouse, &bad_fmt) == (int)0x80070057u,
        "SetDataFormat rejects an unknown shape (DIERR_INVALIDPARAM)");
  CHECK(SetCoop(mouse, nullptr, 0x00000003u) == 0, "SetCooperativeLevel accepts");

  // Properties: BUFFERSIZE / AXISMODE round-trips; unknown GUID is unsupported.
  const guid* prop_buf = make_diprop(1);  // DIPROP_BUFFERSIZE
  prop_dword pd{20, 16, 0, 0, 16};
  CHECK(SetProperty(mouse, prop_buf, &pd) == 0, "SetProperty BUFFERSIZE=16 succeeds");
  prop_dword pd_get{20, 16, 0, 0, 0};
  CHECK(GetProperty(mouse, prop_buf, &pd_get) == 0 && pd_get.data == 16,
        "GetProperty BUFFERSIZE returns 16");
  const guid* prop_axis = make_diprop(2);  // DIPROP_AXISMODE
  prop_dword pa{20, 16, 0, 0, 0};
  CHECK(GetProperty(mouse, prop_axis, &pa) == 0 && pa.data == 1,
        "GetProperty AXISMODE defaults to relative (1) for the mouse");
  const guid* prop_bad = make_diprop(0x1234);
  CHECK(SetProperty(mouse, prop_bad, &pd) == (int)0x80004001u,
        "SetProperty unknown GUID returns DIERR_UNSUPPORTED");

  // Buffered data: feed a move, Poll, read the events back.
  CHECK(Acquire(mouse) == 0, "Acquire mouse succeeds");
  trt_di_feed_move(5, -3);
  CHECK(Poll(mouse) == 0, "Poll succeeds");
  dev_data events[8] = {};
  u32 count = 8;
  i32 hr = GetDeviceData(mouse, 24, events, &count, 0);
  CHECK(hr == 0 && count == 2, "GetDeviceData returns 2 events for a move");
  bool x_ok = false, y_ok = false;
  for (u32 i = 0; i < count; ++i) {
    if (events[i].ofs == 0 && (i32)events[i].data == 5) x_ok = true;
    if (events[i].ofs == 4 && (i32)events[i].data == -3) y_ok = true;
  }
  CHECK(x_ok && y_ok, "GetDeviceData events carry X=+5 and Y=-3");
  // Poll must not eat the relative motion before a state read: the real
  // 16-byte DIMOUSESTATE still carries the same interval, then clears it.
  i32 mouse_state[4] = {};
  CHECK(GetDeviceState(mouse, 16, mouse_state) == 0 &&
            mouse_state[0] == 5 && mouse_state[1] == -3,
        "GetDeviceState after Poll still carries X=+5 and Y=-3");
  // Second read: no new events.
  count = 8;
  CHECK(GetDeviceData(mouse, 24, events, &count, 0) == 0 && count == 0,
        "GetDeviceData returns 0 events when nothing moved");
  // Peek keeps the events.
  trt_di_feed_move(1, 1);
  Poll(mouse);
  count = 8;
  CHECK(GetDeviceData(mouse, 24, events, &count, 1 /*DIGDD_PEEK*/) == 0 && count == 2,
        "GetDeviceData with DIGDD_PEEK returns the events");
  count = 8;
  CHECK(GetDeviceData(mouse, 24, events, &count, 0) == 0 && count == 2,
        "GetDeviceData after PEEK still returns the events");
  count = 8;
  CHECK(GetDeviceData(mouse, 24, events, &count, 0) == 0 && count == 0,
        "GetDeviceData after a non-peek read is empty");
  // SendDeviceData injects an event.
  dev_data injected{8, 1, 0, 0, 0};
  u32 inj_count = 1;
  CHECK(SendDeviceData(mouse, 24, &injected, &inj_count, 0) == 0,
        "SendDeviceData injects an event");
  count = 8;
  CHECK(GetDeviceData(mouse, 24, events, &count, 0) == 0 && count == 1 &&
            events[0].ofs == 8 && events[0].data == 1,
        "GetDeviceData returns the injected Z event");
  // Buffer size 0 -> not buffered.
  prop_dword pd0{20, 16, 0, 0, 0};
  CHECK(SetProperty(mouse, prop_buf, &pd0) == 0, "SetProperty BUFFERSIZE=0 succeeds");
  count = 8;
  CHECK(GetDeviceData(mouse, 24, events, &count, 0) == (int)0x80040207u,
        "GetDeviceData with no buffer returns DIERR_NOTBUFFERED");
  CHECK(SetProperty(mouse, prop_buf, &pd) == 0, "SetProperty BUFFERSIZE=16 restored");

  // GetObjectInfo: BYOFFSET for X / button 0, BYID for button 0, unknown fails.
  u8 oi[580] = {};
  *(u32*)oi = 580;
  CHECK(GetObjectInfo(mouse, oi, 0, 1 /*DIPH_BYOFFSET*/) == 0,
        "GetObjectInfo BYOFFSET 0 succeeds");
  u32 oi_ofs = 0, oi_type = 0;
  memcpy(&oi_ofs, oi + 20, 4);
  memcpy(&oi_type, oi + 24, 4);
  CHECK(oi_ofs == 0 && (oi_type & 0xffu) == 0x03u,
        "GetObjectInfo BYOFFSET 0 is the X axis");
  u16 name0 = 0;
  memcpy(&name0, oi + 32, 2);
  CHECK(name0 == (u16)'X', "GetObjectInfo X axis name starts with 'X'");
  memset(oi, 0, sizeof(oi));
  *(u32*)oi = 580;
  CHECK(GetObjectInfo(mouse, oi, 12, 1 /*DIPH_BYOFFSET*/) == 0,
        "GetObjectInfo BYOFFSET 12 succeeds");
  memcpy(&oi_type, oi + 24, 4);
  CHECK((oi_type & 0xffu) == 0x0cu, "GetObjectInfo BYOFFSET 12 is a button");
  memset(oi, 0, sizeof(oi));
  *(u32*)oi = 580;
  CHECK(GetObjectInfo(mouse, oi, 0x0cu /*DIDFT_BUTTON*/, 2 /*DIPH_BYID*/) == 0,
        "GetObjectInfo BYID button succeeds");
  memset(oi, 0, sizeof(oi));
  *(u32*)oi = 580;
  CHECK(GetObjectInfo(mouse, oi, 999, 1) == (int)0x80070002u,
        "GetObjectInfo unknown offset returns DIERR_OBJECTNOTFOUND");

  // GetCapabilities: mouse is a pointer device, not force feedback.
  u8 caps[44] = {};
  *(u32*)caps = 44;
  CHECK(GetCaps(mouse, caps) == 0, "GetCapabilities mouse succeeds");
  u32 caps_flags = 0;
  memcpy(&caps_flags, caps + 4, 4);
  CHECK((caps_flags & 0x400u) == 0, "GetCapabilities mouse has no DIDC_FORCEFEEDBACK");

  // ---- gamepad: properties, force feedback, multi-pad --------------------
  trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0x1000u /*A*/, 0, 0);
  trt_input_pad_state_n(1, true, 0, 0, 0, 0, 0x2000u /*B*/, 0, 0);
  struct enum_ctx {
    int count, pads;
    u8 pad0_guid[16], pad1_guid[16];
  } ectx{0, 0, {}, {}};
  auto enum_cb = +[](const void* inst, void* user) TRT_GUEST_ABI -> int {
    auto* ctx = (enum_ctx*)user;
    ++ctx->count;
    u32 dev_type = 0;
    memcpy(&dev_type, (const u8*)inst + 36, 4);
    if ((dev_type & 0xFFu) == 0x15u) {
      if (ctx->pads == 0) memcpy(ctx->pad0_guid, (const u8*)inst + 4, 16);
      if (ctx->pads == 1) memcpy(ctx->pad1_guid, (const u8*)inst + 4, 16);
      ++ctx->pads;
    }
    return 1;
  };
  CHECK(EnumDevices(di8, 4 /*DI8DEVCLASS_GAMECTRL*/, (void*)enum_cb, &ectx, 0) == 0,
        "EnumDevices GAMECTRL succeeds");
  CHECK(ectx.pads == 2, "EnumDevices finds 2 connected gamepads");
  CHECK(GetDeviceStatus(di8, (const guid*)ectx.pad0_guid) == 0, "GetDeviceStatus pad 0 is OK");
  CHECK(GetDeviceStatus(di8, (const guid*)ectx.pad1_guid) == 0, "GetDeviceStatus pad 1 is OK");

  void* pad = nullptr;
  CHECK(CreateDevice(di8, (const guid*)ectx.pad0_guid, &pad, nullptr) == 0 && pad != nullptr,
        "CreateDevice pad 0 succeeds");
  void** pvt = pad ? *(void***)pad : nullptr;
  if (!pad) { printf("\nRESULT: FAILURES\n"); return 1; }
  auto padGetProperty = (int(TRT_GUEST_ABI*)(void*, const guid*, void*))pvt[5];
  auto padSetProperty = (int(TRT_GUEST_ABI*)(void*, const guid*, const void*))pvt[6];
  auto padAcquire = (int(TRT_GUEST_ABI*)(void*))pvt[7];
  auto padGetDeviceData = (int(TRT_GUEST_ABI*)(void*, u32, void*, u32*, u32))pvt[10];
  auto padCreateEffect = (int(TRT_GUEST_ABI*)(void*, const guid*, const void*, void**, void*))pvt[18];
  auto padEnumEffects = (int(TRT_GUEST_ABI*)(void*, void*, void*, u32))pvt[19];
  auto padGetFFState = (int(TRT_GUEST_ABI*)(void*, u32*))pvt[21];
  auto padSendFF = (int(TRT_GUEST_ABI*)(void*, u32))pvt[22];
  auto padPoll = (int(TRT_GUEST_ABI*)(void*))pvt[25];
  auto padRelease = (u32(TRT_GUEST_ABI*)(void*))pvt[2];
  auto padGetCaps = (int(TRT_GUEST_ABI*)(void*, void*))pvt[3];

  // Pad properties: RANGE / DEADZONE / SATURATION / FFGAIN round-trips.
  const guid* prop_rng = make_diprop(4);  // DIPROP_RANGE
  prop_range rg{24, 16, 0, 1, -1000, 1000};  // DIPH_BYOFFSET, X
  CHECK(padSetProperty(pad, prop_rng, &rg) == 0, "SetProperty RANGE succeeds");
  prop_range rg_get{24, 16, 0, 1, 0, 0};
  CHECK(padGetProperty(pad, prop_rng, &rg_get) == 0 && rg_get.min == -1000 &&
            rg_get.max == 1000,
        "GetProperty RANGE returns -1000/1000");
  const guid* prop_dead = make_diprop(5);  // DIPROP_DEADZONE
  prop_dword dz{20, 16, 0, 1, 1000};  // DIPH_BYOFFSET, X
  CHECK(padSetProperty(pad, prop_dead, &dz) == 0, "SetProperty DEADZONE succeeds");
  prop_dword dz_get{20, 16, 0, 1, 0};
  CHECK(padGetProperty(pad, prop_dead, &dz_get) == 0 && dz_get.data == 1000,
        "GetProperty DEADZONE returns 1000");
  const guid* prop_ffgain = make_diprop(7);  // DIPROP_FFGAIN
  prop_dword fg{20, 16, 0, 0, 5000};
  CHECK(padSetProperty(pad, prop_ffgain, &fg) == 0, "SetProperty FFGAIN succeeds");
  prop_dword fg_get{20, 16, 0, 0, 0};
  CHECK(padGetProperty(pad, prop_ffgain, &fg_get) == 0 && fg_get.data == 5000,
        "GetProperty FFGAIN returns 5000");

  // Pad capabilities: force feedback present.
  u8 pcaps[44] = {};
  *(u32*)pcaps = 44;
  CHECK(padGetCaps(pad, pcaps) == 0, "GetCapabilities pad succeeds");
  u32 pcaps_flags = 0;
  memcpy(&pcaps_flags, pcaps + 4, 4);
  CHECK((pcaps_flags & 0x400u) != 0, "GetCapabilities pad has DIDC_FORCEFEEDBACK");

  // Buffered pad data: acquire from neutral, feed A, Poll, read the event.
  trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0, 0, 0);
  CHECK(padAcquire(pad) == 0, "Acquire pad succeeds");
  prop_dword pbuf{20, 16, 0, 0, 16};
  CHECK(padSetProperty(pad, prop_buf, &pbuf) == 0, "SetProperty pad BUFFERSIZE=16 succeeds");
  trt_input_pad_state_n(0, true, 0, 0, 0, 0, 0x1000u, 0, 0);
  CHECK(padPoll(pad) == 0, "Poll pad succeeds");
  dev_data pevents[8] = {};
  u32 pcount = 8;
  CHECK(padGetDeviceData(pad, 24, pevents, &pcount, 0) == 0 && pcount >= 1,
        "GetDeviceData pad returns the button event");
  bool btn_ok = false;
  for (u32 i = 0; i < pcount; ++i)
    if (pevents[i].ofs == 48 && (pevents[i].data & 0x80u) != 0) btn_ok = true;
  CHECK(btn_ok, "GetDeviceData pad button event is at offset 48 with 0x80 set");

  // Force feedback: ConstantForce starts rumble, Stop clears it.
  struct dieffect {
    u32 size, flags, duration, sample_period, gain, trigger_button, trigger_repeat;
    u32 axes;
    const u32* rgdw_axes;
    const i32* rgl_direction;
    const void* envelope;
    u32 cb_params;
    const void* params;
    u32 start_delay;
  };
  i32 constant_mag = 10000;
  dieffect eff{80, 0, 0xFFFFFFFFu, 0, 10000, 0xFFFFFFFFu, 0, 0, nullptr, nullptr, nullptr,
               4, &constant_mag, 0};
  void* effect = nullptr;
  CHECK(padCreateEffect(pad, &GUID_ConstantForce, &eff, &effect, nullptr) == 0 &&
            effect != nullptr,
        "CreateEffect ConstantForce succeeds");
  if (effect) {
    void** evt = *(void***)effect;
    // IDirectInputEffect vtable (dinput.h): QI, AddRef, Release,
    // Initialize, GetEffectGuid, GetParameters, SetParameters, Start,
    // Stop, GetEffectStatus, Download, Unload, Escape.
    auto effStart = (int(TRT_GUEST_ABI*)(void*, u32, u32))evt[7];
    auto effStop = (int(TRT_GUEST_ABI*)(void*))evt[8];
    auto effStatus = (int(TRT_GUEST_ABI*)(void*, u32*))evt[9];
    auto effRelease = (u32(TRT_GUEST_ABI*)(void*))evt[2];
    CHECK(effStart(effect, 1, 0) == 0, "Effect Start succeeds");
    u16 vl = 0, vr = 0;
    CHECK(trt_pad_get_vibration(0, &vl, &vr) && vl > 0,
          "Effect Start drives the left motor");
    u32 status = 0;
    CHECK(effStatus(effect, &status) == 0 && status == 1,
          "Effect GetEffectStatus reports DIEGES_PLAYING");
    CHECK(effStop(effect) == 0, "Effect Stop succeeds");
    CHECK(trt_pad_get_vibration(0, &vl, &vr) && vl == 0 && vr == 0,
          "Effect Stop clears the vibration");
    effRelease(effect);
  }
  // Condition effects are honestly unsupported.
  void* effect2 = nullptr;
  CHECK(padCreateEffect(pad, &GUID_Spring, &eff, &effect2, nullptr) == (int)0x80004001u,
        "CreateEffect Spring returns DIERR_UNSUPPORTED");
  // EnumEffects finds the 7 rumble-mappable types.
  struct eff_ctx { int count; } fctx{0};
  auto eff_cb = +[](const void* info, void* user) TRT_GUEST_ABI -> int {
    (void)info;
    auto* ctx = (eff_ctx*)user;
    ++ctx->count;
    return 1;
  };
  CHECK(padEnumEffects(pad, (void*)eff_cb, &fctx, 0) == 0 && fctx.count == 7,
        "EnumEffects finds 7 rumble-mappable effects");
  // Force feedback state: actuators on + power on = 0x50.
  u32 ffstate = 0;
  CHECK(padGetFFState(pad, &ffstate) == 0 && ffstate == 0x50u,
        "GetForceFeedbackState returns 0x50 (actuators + power on)");
  // STOPALL clears vibration.
  trt_pad_set_vibration(0, 8000u, 8000u);
  CHECK(padSendFF(pad, 2 /*DISFFC_STOPALL*/) == 0, "SendForceFeedbackCommand STOPALL succeeds");
  u16 vl2 = 0, vr2 = 0;
  CHECK(trt_pad_get_vibration(0, &vl2, &vr2) && vl2 == 0 && vr2 == 0,
        "STOPALL zeroes the vibration");

  // FindDevice by GUID and by name.
  u8 inst[1080] = {};
  *(u32*)inst = 1080;
  CHECK(FindDevice(di8, &GUID_SysMouse, nullptr, inst) == 0,
        "FindDevice by mouse GUID succeeds");
  u16 name_mouse[16] = {};
  const char* nm = "Tiramisu Mouse";
  for (int i = 0; nm[i]; ++i) name_mouse[i] = (u16)nm[i];
  memset(inst, 0, sizeof(inst));
  *(u32*)inst = 1080;
  CHECK(FindDevice(di8, nullptr, name_mouse, inst) == 0,
        "FindDevice by name succeeds");
  guid unknown_guid{0xDEADBEEFu, 0, 0, {}};
  CHECK(FindDevice(di8, &unknown_guid, nullptr, inst) == (int)0x80070002u,
        "FindDevice unknown GUID returns DIERR_NOTFOUND");

  // EnumDevicesBySemantics walks the devices.
  struct sem_ctx { int count; } sctx{0};
  auto sem_cb = +[](const void* inst, void* dev, u32 flags, u32 remaining, void* user) TRT_GUEST_ABI -> int {
    (void)inst; (void)dev; (void)flags; (void)remaining;
    auto* ctx = (sem_ctx*)user;
    ++ctx->count;
    return 1;
  };
  CHECK(EnumBySem(di8, nullptr, nullptr, (void*)sem_cb, &sctx, 0) == 0 && sctx.count >= 3,
        "EnumDevicesBySemantics walks at least 3 devices");

  // ---- instance vs product GUIDs, one-controller enumeration, unplugged pad
  {
    struct guid_enum {
      int pads;
      u8 inst[2][16];
      u8 prod[2][16];
      int names_ok;
    } ge{0, {}, {}, 0};
    auto guid_cb = +[](const void* inst, void* user) TRT_GUEST_ABI -> int {
      auto* g = (guid_enum*)user;
      u32 dev_type = 0;
      memcpy(&dev_type, (const u8*)inst + 36, 4);
      if ((dev_type & 0xFFu) != 0x15u) return 1;
      if (g->pads < 2) {
        memcpy(g->inst[g->pads], (const u8*)inst + 4, 16);
        memcpy(g->prod[g->pads], (const u8*)inst + 20, 16);
        // tszProductName at +560 (UTF-16) must start with "Xbox Controller"
        u16 w0 = 0;
        memcpy(&w0, (const u8*)inst + 560, 2);
        if (w0 == (u16)'X') ++g->names_ok;
      }
      ++g->pads;
      return 1;
    };
    CHECK(EnumDevices(di8, 4 /*GAMECTRL*/, (void*)guid_cb, &ge, 0) == 0 && ge.pads == 2,
          "EnumDevices(GAMECTRL) reports both connected pads");
    CHECK(memcmp(ge.inst[0], ge.inst[1], 16) != 0,
          "each pad has its own guidInstance");
    CHECK(memcmp(ge.prod[0], ge.prod[1], 16) == 0,
          "both pads share one guidProduct (same controller model)");
    CHECK(memcmp(ge.inst[0], ge.prod[0], 16) != 0,
          "guidProduct differs from guidInstance for a pad");
    CHECK(ge.prod[0][0] == 0x5Eu && ge.prod[0][1] == 0x04u &&
              ge.prod[0][2] == 0xFFu && ge.prod[0][3] == 0x02u,
          "pad guidProduct carries VID 045E / PID 02FF");
    CHECK(ge.names_ok == 2, "pad enumeration reports 'Xbox Controller' product names");

    // The device's own GetDeviceInfo must agree with the enumeration entry.
    u8 dev_info2[1080] = {};
    *(u32*)dev_info2 = 1080;
    auto padGetDeviceInfo = (int(TRT_GUEST_ABI*)(void*, void*))pvt[15];
    CHECK(padGetDeviceInfo(pad, dev_info2) == 0 &&
              memcmp((const u8*)dev_info2 + 20, ge.prod[0], 16) == 0 &&
              memcmp((const u8*)dev_info2 + 4, ge.inst[0], 16) == 0,
          "GetDeviceInfo reports the same instance/product pair as EnumDevices");
    u16 prod_name0 = 0;
    memcpy(&prod_name0, dev_info2 + 560, 2);
    CHECK(prod_name0 == (u16)'X', "GetDeviceInfo product name matches the enum name");

    // DIEDFL_FORCEFEEDBACK (0x100): only rumble-capable devices (gamepads).
    struct ff_enum { int total, non_pad; } fe{0, 0};
    auto ff_cb = +[](const void* inst, void* user) TRT_GUEST_ABI -> int {
      auto* f = (ff_enum*)user;
      u32 dev_type = 0;
      memcpy(&dev_type, (const u8*)inst + 36, 4);
      ++f->total;
      if ((dev_type & 0xFFu) != 0x15u) ++f->non_pad;
      return 1;
    };
    CHECK(EnumDevices(di8, 0 /*ALL*/, (void*)ff_cb, &fe, 0x100u) == 0 &&
              fe.total == 2 && fe.non_pad == 0,
          "EnumDevices with DIEDFL_FORCEFEEDBACK yields only gamepads");

    // Unplug pad 1: it drops out of enumeration and reports disconnected.
    void* pad1 = nullptr;
    CHECK(CreateDevice(di8, (const guid*)ge.inst[1], &pad1, nullptr) == 0 && pad1 != nullptr,
          "CreateDevice for pad 1 succeeds while connected");
    auto pad1Acquire = (int(TRT_GUEST_ABI*)(void*))(*(void***)pad1)[7];
    auto pad1State = (int(TRT_GUEST_ABI*)(void*, u32, void*))(*(void***)pad1)[9];
    CHECK(pad1Acquire(pad1) == 0, "pad 1 acquire succeeds");
    trt_input_pad_state_n(1, false, 0, 0, 0, 0, 0, 0, 0);
    int pads_after = 0;
    auto count_cb = +[](const void* inst, void* user) TRT_GUEST_ABI -> int {
      u32 dev_type = 0;
      memcpy(&dev_type, (const u8*)inst + 36, 4);
      if ((dev_type & 0xFFu) == 0x15u) ++*(int*)user;
      return 1;
    };
    CHECK(EnumDevices(di8, 4 /*GAMECTRL*/, (void*)count_cb, &pads_after, 0) == 0 &&
              pads_after == 1,
          "EnumDevices reports exactly one controller once pad 1 is unplugged");
    CHECK(GetDeviceStatus(di8, (const guid*)ge.inst[1]) != 0,
          "GetDeviceStatus reports pad 1 disconnected (not DI_OK)");
    u8 joy[80] = {};
    CHECK(pad1State(pad1, sizeof(joy), joy) == (int)0x8007006Fu,
          "GetDeviceState on the unplugged pad returns DIERR_INPUTLOST");
    // Re-feed pad 1 neutral state so a stale disconnected slot can never
    // poison anything queued after us.
    padRelease((void*)pad1);
    trt_input_pad_state_n(1, true, 0, 0, 0, 0, 0, 0, 0);
    pads_after = 0;
    CHECK(EnumDevices(di8, 4 /*GAMECTRL*/, (void*)count_cb, &pads_after, 0) == 0 &&
              pads_after == 2,
          "EnumDevices sees both pads again after pad 1 reconnects");
  }

  padRelease(pad);
  ReleaseDev(mouse);
  ((u32(TRT_GUEST_ABI*)(void*))ivt[2])(di8);

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
