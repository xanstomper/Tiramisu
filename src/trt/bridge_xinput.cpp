// tiramisu/src/trt/bridge_xinput.cpp
// XInput bridge. See bridge_xinput.h.
#include "bridge_xinput.h"
#include "input.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <mutex>
#include <stdio.h>
#include <string.h>

namespace xinputlog {
static void line(const char* s) { trt_core_log(s); }
}  // namespace xinputlog

extern "C" void trt_telemetry_funnel_input(void) __attribute__((weak));

namespace {

constexpr u32 k_err_success = 0u;
constexpr u32 k_err_empty = 4306u;  // ERROR_EMPTY
constexpr u32 k_err_device_not_connected = 1167u;

struct xinput_gamepad {
  u16 wButtons;
  u8 bLeftTrigger;
  u8 bRightTrigger;
  i16 sThumbLX;
  i16 sThumbLY;
  i16 sThumbRX;
  i16 sThumbRY;
};

static_assert(sizeof(trt_pad_sample) == 16, "XINPUT_STATE size mismatch");

struct xinput_vibration {
  u16 wLeftMotorSpeed;
  u16 wRightMotorSpeed;
};

struct xinput_capabilities {
  u8 Type;
  u8 SubType;
  u16 Flags;
  xinput_gamepad Gamepad;
  xinput_vibration Vibration;
};
static_assert(sizeof(xinput_capabilities) == 20,
              "XINPUT_CAPABILITIES size mismatch");

struct xinput_battery_info {
  u8 BatteryType;
  u8 BatteryLevel;
};

struct xinput_keystroke {
  u16 VirtualKey;
  u16 Unicode;
  u16 Flags;
  u8 UserIndex;
  u8 HidCode;
};

std::atomic<bool> g_enabled{true};
// Poll serial and last-seen buttons, shared by GetState and GetStateEx so
// the two entry points produce one coherent poll trace.
std::atomic<unsigned> g_state_polls{0};
std::atomic<u16> g_last_buttons[4]{};

// XInputGetKeystroke edge queue. Edges are diffed from the same
// remapped sample GetState serves, at poll time: a title that calls
// GetKeystroke rarely still receives every press/release since its
// last call, in order. Buttons plus trigger pulls (VK_PAD_LTRIGGER /
// RTRIGGER past the XInput trigger threshold); thumbstick directions
// are not synthesized (their repeat semantics belong to the title).
struct keystroke_event {
  u16 vk;
  u16 flags;  // 1=KEYDOWN, 2=KEYUP
  u8 user;
};
struct keystroke_state {
  u16 prev_buttons[4] = {};
  bool prev_lt[4] = {};
  bool prev_rt[4] = {};
  keystroke_event queue[64];
  int head = 0;
  int count = 0;
};
keystroke_state g_keystrokes;
std::mutex g_keystroke_mu;

constexpr struct {
  u16 bit;
  u16 vk;
} k_pad_keys[] = {
    {0x0001u, 0x5810u},  // DPAD_UP
    {0x0002u, 0x5811u},  // DPAD_DOWN
    {0x0004u, 0x5812u},  // DPAD_LEFT
    {0x0008u, 0x5813u},  // DPAD_RIGHT
    {0x0010u, 0x5814u},  // START
    {0x0020u, 0x5815u},  // BACK
    {0x0040u, 0x5816u},  // LTHUMB_PRESS
    {0x0080u, 0x5817u},  // RTHUMB_PRESS
    {0x0100u, 0x5805u},  // LSHOULDER
    {0x0200u, 0x5804u},  // RSHOULDER
    {0x1000u, 0x5800u},  // A
    {0x2000u, 0x5801u},  // B
    {0x4000u, 0x5802u},  // X
    {0x8000u, 0x5803u},  // Y
};

// Caller holds g_keystroke_mu. A full queue drops the newest edge
// rather than the oldest: the title is behind either way, and the
// press it is about to read stays paired with its release order.
void keystroke_push(u16 vk, bool down, u8 user) {
  if (g_keystrokes.count >= 64) return;
  keystroke_event& e =
      g_keystrokes.queue[(g_keystrokes.head + g_keystrokes.count) % 64];
  e.vk = vk;
  e.flags = down ? (u16)1 : (u16)2;
  e.user = user;
  ++g_keystrokes.count;
}

// Caller holds g_keystroke_mu.
void keystroke_poll(u32 index) {
  trt_pad_sample state{};
  if (!trt_pad_read_sample(index, &state)) {
    // Pad gone: forget its edges and drop anything still queued for it.
    g_keystrokes.prev_buttons[index] = 0;
    g_keystrokes.prev_lt[index] = false;
    g_keystrokes.prev_rt[index] = false;
    int kept = 0;
    for (int i = 0; i < g_keystrokes.count; ++i) {
      const keystroke_event e =
          g_keystrokes.queue[(g_keystrokes.head + i) % 64];
      if (e.user != index)
        g_keystrokes.queue[(g_keystrokes.head + kept++) % 64] = e;
    }
    g_keystrokes.count = kept;
    return;
  }
  if (!g_enabled.load(std::memory_order_relaxed)) state.controls = {};
  const u16 buttons = state.controls.buttons;
  const u16 changed = (u16)(buttons ^ g_keystrokes.prev_buttons[index]);
  for (const auto& k : k_pad_keys)
    if (changed & k.bit)
      keystroke_push(k.vk, (buttons & k.bit) != 0, (u8)index);
  const bool lt = state.controls.tl > 30;  // XINPUT_GAMEPAD_TRIGGER_THRESHOLD
  const bool rt = state.controls.tr > 30;
  if (lt != g_keystrokes.prev_lt[index])
    keystroke_push(0x5806u, lt, (u8)index);
  if (rt != g_keystrokes.prev_rt[index])
    keystroke_push(0x5807u, rt, (u8)index);
  g_keystrokes.prev_buttons[index] = buttons;
  g_keystrokes.prev_lt[index] = lt;
  g_keystrokes.prev_rt[index] = rt;
}

// Shared GetState core. XInputGetState (ordinal #2) and XInputGetStateEx
// (ordinal #100) read the same remapped sample; they differ only in their
// exported entry point and trace label. Guide (0x0400) stays in the sample
// for both: the host feeds it and the per-title remap can place a face
// button on it, so masking it in GetState would silently kill that remap.
// Titles that import GetStateEx by ordinal get a real function, not an alias.
u32 xinput_state_core(u32 user_index, void* state_out, const char* label) {
  const unsigned poll_no = g_state_polls.fetch_add(1, std::memory_order_relaxed);
  trt_pad_sample state{};
  if (!trt_pad_read_sample(user_index, &state)) {
    if (poll_no < 16) {
      char line[128];
      snprintf(line, sizeof(line),
               "xinput: %s #%u user=%u disconnected", label,
               poll_no + 1, user_index);
      xinputlog::line(line);
    }
    return k_err_device_not_connected;
  }
  if (!state_out) return 87u;  // ERROR_INVALID_PARAMETER
  if (!g_enabled.load(std::memory_order_relaxed)) state = {};
  memcpy(state_out, &state, sizeof(state));
  const auto& pad = state.controls;
  const bool button_changed = g_last_buttons[user_index].exchange(
      pad.buttons, std::memory_order_relaxed) != pad.buttons;
  if (poll_no < 16 || button_changed) {
    char line[144];
    snprintf(line, sizeof(line),
             "xinput: %s #%u user=%u buttons=%04x lx=%d ly=%d", label,
             poll_no + 1, user_index, pad.buttons, pad.lx, pad.ly);
    xinputlog::line(line);
  }
  // Funnel input: only reads returning real activity (button, trigger
  // past threshold, or stick past the XInput deadzone). A connected pad
  // polling neutral is an idle poll and never counts.
  const bool active =
      pad.buttons != 0 || pad.tl > 30 || pad.tr > 30 ||
      pad.lx > 7849 || pad.lx < -7849 || pad.ly > 7849 || pad.ly < -7849 ||
      pad.rx > 8689 || pad.rx < -8689 || pad.ry > 8689 || pad.ry < -8689;
  if (active && trt_telemetry_funnel_input) trt_telemetry_funnel_input();
  return k_err_success;
}

// XINPUT_CAPABILITIES filled for a live host pad: gamepad, guide included
// in the button mask, full trigger/thumb ranges, both motors at full scale.
void xinput_fill_capabilities(xinput_capabilities* c) {
  memset(c, 0, sizeof(*c));
  c->Type = 1;     // XINPUT_DEVTYPE_GAMEPAD
  c->SubType = 1;  // XINPUT_DEVSUBTYPE_GAMEPAD
  c->Flags = 0;
  // Includes Guide (0x0400): reachable when the host feeds it or a
  // per-title remap maps another button onto it (pad_remap=back=guide).
  c->Gamepad.wButtons = 0xF7FFu;
  c->Gamepad.bLeftTrigger = 0xFFu;
  c->Gamepad.bRightTrigger = 0xFFu;
  c->Gamepad.sThumbLX = -64;
  c->Gamepad.sThumbLY = -64;
  c->Gamepad.sThumbRX = -64;
  c->Gamepad.sThumbRY = -64;
  c->Vibration.wLeftMotorSpeed = 0xFFFFu;
  c->Vibration.wRightMotorSpeed = 0xFFFFu;
}

}  // namespace

extern "C" void trt_telemetry_funnel_input(void) __attribute__((weak));

extern "C" {

u32 TRT_GUEST_ABI trt_XInputGetState(u32 user_index, void* state_out) {
  gap_trace_record("XInputGetState");
  return xinput_state_core(user_index, state_out, "GetState");
}

// Ordinal #100 (xinput1_3 / xinput1_4 / xinputuap). Distinct entry point so
// a title that imports it by ordinal (SDL2, Unity input plugins) resolves a
// real function with its own trace, not a name-table alias.
u32 TRT_GUEST_ABI trt_XInputGetStateEx(u32 user_index, void* state_out) {
  gap_trace_record("XInputGetStateEx");
  return xinput_state_core(user_index, state_out, "GetStateEx");
}

u32 TRT_GUEST_ABI trt_XInputSetState(u32 user_index, const void* vibration) {
  if (!trt_pad_connected(user_index)) return k_err_device_not_connected;
  if (vibration) {
    const xinput_vibration* v = (const xinput_vibration*)vibration;
    trt_pad_set_vibration(user_index, v->wLeftMotorSpeed, v->wRightMotorSpeed);
  }
  return k_err_success;
}

u32 TRT_GUEST_ABI trt_XInputGetCapabilities(u32 user_index, u32 flags,
                                            void* caps_out) {
  (void)flags;
  if (!trt_pad_connected(user_index)) return k_err_device_not_connected;
  if (!caps_out) return 87u;
  xinput_fill_capabilities((xinput_capabilities*)caps_out);
  return k_err_success;
}

// XINPUT_CAPABILITIES_EX (28 bytes): XINPUT_CAPABILITIES + the controller's
// USB identity. Ordinal #108 in xinput1_4/xinputuap, 4 args — SDL2 calls it
// as (userIndex, dwFlags, capabilitiesSize, pCapabilities). Serving the
// 2-arg base-bus shape here wrote 20 bytes over the caller's dwFlags: a real
// fault, not just a wrong value.
struct xinput_capabilities_ex {
  xinput_capabilities caps;
  u16 vendor_id;
  u16 product_id;
  u16 revision;
  u8 unknown1;
  u8 unknown2;
};
static_assert(sizeof(xinput_capabilities_ex) == 28,
              "XINPUT_CAPABILITIES_EX size mismatch");
u32 TRT_GUEST_ABI trt_XInputGetCapabilitiesEx(u32 user_index, u32 flags,
                                              u32 size, void* caps_out) {
  (void)flags;
  if (!trt_pad_connected(user_index)) return k_err_device_not_connected;
  if (!caps_out || size < sizeof(xinput_capabilities)) {
    return 87u;  // ERROR_INVALID_PARAMETER
  }
  xinput_capabilities_ex ex{};
  xinput_fill_capabilities(&ex.caps);
  ex.vendor_id = 0x045Eu;   // Microsoft
  ex.product_id = 0x02FFu;  // Xbox One / Series Controller
  ex.revision = 0x0001u;
  const size_t n = size < sizeof(ex) ? (size_t)size : sizeof(ex);
  memcpy(caps_out, &ex, n);
  return k_err_success;
}

void TRT_GUEST_ABI trt_XInputEnable(int enable) {
  g_enabled = (enable != 0);
  char buf[96];
  snprintf(buf, sizeof(buf), "xinput: XInputEnable(%d)", enable);
  xinputlog::line(buf);
}

u32 TRT_GUEST_ABI trt_XInputGetBatteryInformation(u32 user_index, u8 dev_type,
                                                  void* bat_out) {
  (void)dev_type;
  if (!trt_pad_connected(user_index)) return k_err_device_not_connected;
  if (!bat_out) return 87u;
  xinput_battery_info* b = (xinput_battery_info*)bat_out;
  b->BatteryType = 2;   // BATTERY_TYPE_ALKALINE
  b->BatteryLevel = 3;  // BATTERY_LEVEL_FULL
  return k_err_success;
}

u32 TRT_GUEST_ABI trt_XInputGetKeystroke(u32 user_index, u32 reserved,
                                         void* keystroke_out) {
  (void)reserved;
  if (user_index != 0xFFu && !trt_pad_connected(user_index)) {
    if (user_index < 4) {  // forget the gone pad's edges/queue
      std::lock_guard<std::mutex> lk(g_keystroke_mu);
      keystroke_poll(user_index);
    }
    return k_err_device_not_connected;
  }
  if (!keystroke_out) return k_err_empty;  // never pop into the void
  std::lock_guard<std::mutex> lk(g_keystroke_mu);
  if (user_index == 0xFFu) {  // XUSER_INDEX_ANY
    for (u32 i = 0; i < 4; ++i) keystroke_poll(i);
  } else {
    keystroke_poll(user_index);
  }
  if (g_keystrokes.count == 0) {
    memset(keystroke_out, 0, sizeof(xinput_keystroke));
    return k_err_empty;
  }
  const keystroke_event e = g_keystrokes.queue[g_keystrokes.head];
  g_keystrokes.head = (g_keystrokes.head + 1) % 64;
  --g_keystrokes.count;
  xinput_keystroke* ks = (xinput_keystroke*)keystroke_out;
  memset(ks, 0, sizeof(*ks));
  ks->VirtualKey = e.vk;
  ks->Flags = e.flags;
  ks->UserIndex = e.user;
  return k_err_success;
}

u32 TRT_GUEST_ABI trt_XInputGetAudioDeviceIds(u32 user_index, u16* render_id,
                                              u32* render_count,
                                              u16* capture_id,
                                              u32* capture_count) {
  if (!trt_pad_connected(user_index)) return k_err_device_not_connected;
  if (render_id && render_count && *render_count > 0) render_id[0] = 0;
  if (render_count) *render_count = 0;
  if (capture_id && capture_count && *capture_count > 0) capture_id[0] = 0;
  if (capture_count) *capture_count = 0;
  return k_err_success;
}

u32 TRT_GUEST_ABI trt_XInputGetDSoundAudioDeviceGuids(u32 user_index,
                                                      void* render_guid,
                                                      void* capture_guid) {
  if (!trt_pad_connected(user_index)) return k_err_device_not_connected;
  if (render_guid) memset(render_guid, 0, 16);
  if (capture_guid) memset(capture_guid, 0, 16);
  return k_err_success;
}

u32 TRT_GUEST_ABI trt_XInputWaitForGuideButton(u32 user_index, u32 flags, void* unreserved) {
  (void)flags;
  (void)unreserved;
  return trt_pad_connected(user_index) ? k_err_success : k_err_device_not_connected;
}

u32 TRT_GUEST_ABI trt_XInputCancelGuideButtonWait(u32 user_index) {
  return trt_pad_connected(user_index) ? k_err_success : k_err_device_not_connected;
}

u32 TRT_GUEST_ABI trt_XInputPowerOffController(u32 user_index) {
  return trt_pad_connected(user_index) ? k_err_success : k_err_device_not_connected;
}

// XInput 1.4 undocumented ordinal #104 (XInputGetBaseBusInformation), queried by SDL2
struct xinput_base_bus_info {
  u16 VendorId;
  u16 ProductId;
  u16 InputTypes;
  u16 Unknown;
  u8 Reserved[12];
};
u32 TRT_GUEST_ABI trt_XInputGetBaseBusInformation(u32 user_index, void* bus_info) {
  if (!trt_pad_connected(user_index)) return k_err_device_not_connected;
  if (!bus_info) return 87u;  // ERROR_INVALID_PARAMETER
  xinput_base_bus_info* info = (xinput_base_bus_info*)bus_info;
  memset(info, 0, sizeof(*info));
  info->VendorId = 0x045Eu;   // Microsoft
  info->ProductId = 0x02FFu;  // Xbox One Controller
  info->InputTypes = 0x0003u;
  return k_err_success;
}

// XInput 1.1/1.2/1.3/1.4/uap export one layout: the named exports sit at
// ordinals 2..8 (1.3: 6 = GetDSoundAudioDeviceGuids, 7 = battery,
// 8 = keystroke; 1.4 moved GetAudioDeviceIds to #10 and has no #6, so #6
// and #10 both answer here), the undocumented exports at #100..#104 and
// #108. Checked against Wine's xinput1_3.spec / xinput1_4.spec and the
// xinput1_4.def ordinal table.
int TRT_GUEST_ABI trt_XInputDllMain(void* module, u32 reason, void* reserved) {
  (void)module; (void)reason; (void)reserved;
  return 1;  // TRUE: the module stays loaded
}

int trt_bridge_register_xinput(void) {
  static const trt_named_fn k_fns_1x[] = {
      {"XInputGetState", (void*)&trt_XInputGetState},
      {"XInputGetStateEx", (void*)&trt_XInputGetStateEx},
      {"XInputSetState", (void*)&trt_XInputSetState},
      {"XInputGetCapabilities", (void*)&trt_XInputGetCapabilities},
      {"XInputGetCapabilitiesEx", (void*)&trt_XInputGetCapabilitiesEx},
      {"XInputEnable", (void*)&trt_XInputEnable},
      {"XInputGetBatteryInformation", (void*)&trt_XInputGetBatteryInformation},
      {"XInputGetKeystroke", (void*)&trt_XInputGetKeystroke},
      {"XInputGetAudioDeviceIds", (void*)&trt_XInputGetAudioDeviceIds},
      {"XInputGetDSoundAudioDeviceGuids",
       (void*)&trt_XInputGetDSoundAudioDeviceGuids},
      {"XInputWaitForGuideButton", (void*)&trt_XInputWaitForGuideButton},
      {"XInputCancelGuideButtonWait", (void*)&trt_XInputCancelGuideButtonWait},
      {"XInputPowerOffController", (void*)&trt_XInputPowerOffController},
      {"XInputGetBaseBusInformation", (void*)&trt_XInputGetBaseBusInformation},
      // Ordinals imported directly by UnityPlayer.dll (#2, #3) and SDL2
      // (#100..#103, #108), plus every named export's own ordinal.
      {"#1", (void*)&trt_XInputDllMain},
      {"#2", (void*)&trt_XInputGetState},
      {"#3", (void*)&trt_XInputSetState},
      {"#4", (void*)&trt_XInputGetCapabilities},
      {"#5", (void*)&trt_XInputEnable},
      {"#6", (void*)&trt_XInputGetDSoundAudioDeviceGuids},
      {"#7", (void*)&trt_XInputGetBatteryInformation},
      {"#8", (void*)&trt_XInputGetKeystroke},
      {"#10", (void*)&trt_XInputGetAudioDeviceIds},
      {"#100", (void*)&trt_XInputGetStateEx},
      {"#101", (void*)&trt_XInputWaitForGuideButton},
      {"#102", (void*)&trt_XInputCancelGuideButtonWait},
      {"#103", (void*)&trt_XInputPowerOffController},
      {"#104", (void*)&trt_XInputGetBaseBusInformation},
      {"#108", (void*)&trt_XInputGetCapabilitiesEx},
  };
  // xinput9_1_0 has its own, older layout (Microsoft's DLL exports exactly
  // five symbols): 1 DllMain, 2 GetCapabilities, 3 GetDSoundAudioDeviceGuids,
  // 4 GetState, 5 SetState. Serving it the 1.4 table handed ordinal-importing
  // 9_1_0 titles GetState where they asked for GetCapabilities and vice
  // versa, and claimed entry points (GetKeystroke, #100) the real DLL lacks.
  static const trt_named_fn k_fns_9_1_0[] = {
      {"XInputGetState", (void*)&trt_XInputGetState},
      {"XInputSetState", (void*)&trt_XInputSetState},
      {"XInputGetCapabilities", (void*)&trt_XInputGetCapabilities},
      {"XInputGetDSoundAudioDeviceGuids",
       (void*)&trt_XInputGetDSoundAudioDeviceGuids},
      {"#1", (void*)&trt_XInputDllMain},
      {"#2", (void*)&trt_XInputGetCapabilities},
      {"#3", (void*)&trt_XInputGetDSoundAudioDeviceGuids},
      {"#4", (void*)&trt_XInputGetState},
      {"#5", (void*)&trt_XInputSetState},
  };
  const int n = (int)(sizeof(k_fns_1x) / sizeof(k_fns_1x[0]));
  trt_module_register("xinput1_4.dll", TRT_ROUTE_BUILTIN, k_fns_1x, n);
  trt_module_register("xinput1_3.dll", TRT_ROUTE_BUILTIN, k_fns_1x, n);
  trt_module_register("xinput1_2.dll", TRT_ROUTE_BUILTIN, k_fns_1x, n);
  trt_module_register("xinput1_1.dll", TRT_ROUTE_BUILTIN, k_fns_1x, n);
  trt_module_register("xinputuap.dll", TRT_ROUTE_BUILTIN, k_fns_1x, n);
  trt_module_register("xinput9_1_0.dll", TRT_ROUTE_BUILTIN, k_fns_9_1_0,
                      (int)(sizeof(k_fns_9_1_0) / sizeof(k_fns_9_1_0[0])));
  return 0;
}

}  // extern "C"
