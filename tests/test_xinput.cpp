// tiramisu/tests/test_xinput.cpp
// XInput bridge verification: real state/caps/vibration/battery/keystroke,
// ordinal aliases, multi-pad disconnect behaviour.
#include "../src/trt/trt.h"
#include "../src/trt/input.h"

#include <stdio.h>
#include <string.h>

extern "C" {
int trt_bridge_register_xinput(void);

u32 TRT_GUEST_ABI trt_XInputGetState(u32 user_index, void* state_out);
u32 TRT_GUEST_ABI trt_XInputSetState(u32 user_index, const void* vibration);
u32 TRT_GUEST_ABI trt_XInputGetCapabilities(u32 user_index, u32 flags, void* caps_out);
void TRT_GUEST_ABI trt_XInputEnable(int enable);
u32 TRT_GUEST_ABI trt_XInputGetBatteryInformation(u32 user_index, u8 dev_type, void* bat_out);
u32 TRT_GUEST_ABI trt_XInputGetKeystroke(u32 user_index, u32 reserved, void* keystroke_out);
u32 TRT_GUEST_ABI trt_XInputGetAudioDeviceIds(u32 user_index, u16* render_id, u32* render_count,
                                              u16* capture_id, u32* capture_count);
u32 TRT_GUEST_ABI trt_XInputGetBaseBusInformation(u32 user_index, void* bus_info);
u32 TRT_GUEST_ABI trt_XInputPowerOffController(u32 user_index);
}

// XINPUT_STATE: dwPacketNumber(4) + XINPUT_GAMEPAD (wButtons 2, triggers 2,
// sticks 8) = 16 bytes.
struct xstate {
  u32 packet;
  u16 buttons;
  u8 lt, rt;
  i16 lx, ly, rx, ry;
};
static_assert(sizeof(xstate) == 16, "XINPUT_STATE size");

struct xcaps {
  u8 type, subtype;
  u16 flags;
  u16 buttons;
  u8 lt, rt;
  i16 lx, ly, rx, ry;
  u16 vib_l, vib_r;
};
static_assert(sizeof(xcaps) == 20, "XINPUT_CAPABILITIES size");

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

int main() {
  trt_backend be{nullptr, nullptr, nullptr, nullptr, nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_xinput();
  printf("tiramisu xinput test\n");

  // Pad 0 is connected by default (conn_known == false -> connected).
  trt_input_pad_state_n(0, true, 1000, -2000, 3000, -4000, 0x1001u /*A + DPadUp*/, 200u, 30u);
  xstate st{};
  CHECK(trt_XInputGetState(0, &st) == 0, "GetState pad 0 succeeds");
  CHECK(st.buttons == 0x1001u, "GetState carries the fed buttons");
  CHECK(st.lx == 1000 && st.ly == -2000 && st.rx == 3000 && st.ry == -4000,
        "GetState carries the fed sticks");
  CHECK(st.lt == 200u && st.rt == 30u, "GetState carries the fed triggers");

  // Disconnected pads report ERROR_DEVICE_NOT_CONNECTED (1167).
  CHECK(trt_XInputGetState(1, &st) == 1167u, "GetState pad 1 (disconnected) returns 1167");
  CHECK(trt_XInputGetState(3, &st) == 1167u, "GetState pad 3 (disconnected) returns 1167");
  CHECK(trt_XInputGetState(0, nullptr) == 87u, "GetState with NULL state returns 87");

  // SetState drives vibration; GetState on a disconnected pad fails.
  trt_XInputSetState(0, nullptr);  // no crash on NULL vibration
  u16 vib[2] = {0x1234u, 0x5678u};
  CHECK(trt_XInputSetState(0, vib) == 0, "SetState pad 0 succeeds");
  u16 vl = 0, vr = 0;
  CHECK(trt_pad_get_vibration(0, &vl, &vr) && vl == 0x1234u && vr == 0x5678u,
        "SetState stores the vibration levels");
  CHECK(trt_XInputSetState(1, vib) == 1167u, "SetState pad 1 (disconnected) returns 1167");

  // Capabilities: gamepad type/subtype, full button mask, full vibration.
  xcaps caps{};
  CHECK(trt_XInputGetCapabilities(0, 0, &caps) == 0, "GetCapabilities succeeds");
  CHECK(caps.type == 1 && caps.subtype == 1, "GetCapabilities reports gamepad type/subtype");
  CHECK(caps.buttons == 0xF3FFu, "GetCapabilities reports the full button mask");
  CHECK(caps.vib_l == 0xFFFFu && caps.vib_r == 0xFFFFu,
        "GetCapabilities reports full vibration range");
  CHECK(trt_XInputGetCapabilities(1, 0, &caps) == 1167u,
        "GetCapabilities pad 1 (disconnected) returns 1167");
  CHECK(trt_XInputGetCapabilities(0, 0, nullptr) == 87u,
        "GetCapabilities with NULL caps returns 87");

  // XInputEnable(false) neutralises state reads; re-enable restores them.
  trt_XInputEnable(0);
  xstate st2{};
  CHECK(trt_XInputGetState(0, &st2) == 0 && st2.buttons == 0,
        "XInputEnable(false) neutralises GetState");
  trt_XInputEnable(1);
  CHECK(trt_XInputGetState(0, &st2) == 0 && st2.buttons == 0x1001u,
        "XInputEnable(true) restores GetState");

  // Battery: alkaline, full. Keystroke: no keystroke queued (ERROR_EMPTY).
  u8 bat[2] = {};
  CHECK(trt_XInputGetBatteryInformation(0, 0, bat) == 0 && bat[0] == 2 && bat[1] == 3,
        "GetBatteryInformation reports alkaline/full");
  CHECK(trt_XInputGetBatteryInformation(1, 0, bat) == 1167u,
        "GetBatteryInformation pad 1 returns 1167");
  u8 ks[8] = {};
  CHECK(trt_XInputGetKeystroke(0, 0, ks) == 4306u, "GetKeystroke returns ERROR_EMPTY (4306)");

  // Audio device ids: no headset audio, counts zero.
  u16 rid[2] = {0xFFFFu, 0xFFFFu}, cid[2] = {0xFFFFu, 0xFFFFu};
  u32 rc = 9, cc = 9;
  CHECK(trt_XInputGetAudioDeviceIds(0, rid, &rc, cid, &cc) == 0 && rc == 0 && cc == 0,
        "GetAudioDeviceIds reports zero audio devices");

  // Base bus information (SDL2 ordinal #108): Microsoft VID, Xbox One PID.
  u8 bus[24] = {};
  CHECK(trt_XInputGetBaseBusInformation(0, bus) == 0, "GetBaseBusInformation succeeds");
  u16 vid = 0, pid = 0;
  memcpy(&vid, bus, 2);
  memcpy(&pid, bus + 2, 2);
  CHECK(vid == 0x045Eu && pid == 0x02FFu,
        "GetBaseBusInformation reports Microsoft VID / Xbox One PID");
  CHECK(trt_XInputGetBaseBusInformation(1, bus) == 1167u,
        "GetBaseBusInformation pad 1 returns 1167");

  // PowerOff on a connected pad succeeds; on a disconnected pad fails.
  CHECK(trt_XInputPowerOffController(0) == 0, "PowerOffController pad 0 succeeds");
  CHECK(trt_XInputPowerOffController(1) == 1167u, "PowerOffController pad 1 returns 1167");

  // Multi-pad: feed pad 1, it becomes connected and readable.
  trt_input_pad_state_n(1, true, 0, 0, 0, 0, 0x0002u /*B*/, 0, 0);
  xstate st1{};
  CHECK(trt_XInputGetState(1, &st1) == 0 && st1.buttons == 0x0002u,
        "GetState pad 1 succeeds once fed");

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
