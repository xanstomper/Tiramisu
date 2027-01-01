// tiramisu/tests/test_xinput.cpp
// XInput bridge verification: real state/caps/vibration/battery/keystroke,
// ordinal aliases, multi-pad disconnect behaviour.
#include "../src/trt/trt.h"
#include "../src/trt/input.h"

#include <stdio.h>
#include <string.h>

extern "C" {
int trt_bridge_register_xinput(void);
int trt_bridge_register_gameinput(void);

u32 TRT_GUEST_ABI trt_XInputGetState(u32 user_index, void* state_out);
u32 TRT_GUEST_ABI trt_XInputGetStateEx(u32 user_index, void* state_out);
u32 TRT_GUEST_ABI trt_XInputSetState(u32 user_index, const void* vibration);
u32 TRT_GUEST_ABI trt_XInputGetCapabilities(u32 user_index, u32 flags, void* caps_out);
u32 TRT_GUEST_ABI trt_XInputGetCapabilitiesEx(u32 user_index, u32 flags, u32 size,
                                              void* caps_out);
void TRT_GUEST_ABI trt_XInputEnable(int enable);
u32 TRT_GUEST_ABI trt_XInputGetBatteryInformation(u32 user_index, u8 dev_type, void* bat_out);
u32 TRT_GUEST_ABI trt_XInputGetKeystroke(u32 user_index, u32 reserved, void* keystroke_out);
u32 TRT_GUEST_ABI trt_XInputGetAudioDeviceIds(u32 user_index, u16* render_id, u32* render_count,
                                              u16* capture_id, u32* capture_count);
u32 TRT_GUEST_ABI trt_XInputGetBaseBusInformation(u32 user_index, void* bus_info);
u32 TRT_GUEST_ABI trt_XInputPowerOffController(u32 user_index);
u32 TRT_GUEST_ABI trt_XInputWaitForGuideButton(u32 user_index, u32 flags, void* unreserved);
u32 TRT_GUEST_ABI trt_XInputCancelGuideButtonWait(u32 user_index);
u32 TRT_GUEST_ABI trt_XInputGetDSoundAudioDeviceGuids(u32 user_index, void* render_guid,
                                                      void* capture_guid);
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
  CHECK(caps.buttons == 0xF7FFu,
        "GetCapabilities reports the full button mask incl. Guide");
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

  // Battery: alkaline, full. Keystroke edges follow below.
  u8 bat[2] = {};
  CHECK(trt_XInputGetBatteryInformation(0, 0, bat) == 0 && bat[0] == 2 && bat[1] == 3,
        "GetBatteryInformation reports alkaline/full");
  CHECK(trt_XInputGetBatteryInformation(1, 0, bat) == 1167u,
        "GetBatteryInformation pad 1 returns 1167");
  // Keystroke: edges diffed from the live sample (A + DPadUp held, LT
  // pulled past threshold, RT at threshold), then ERROR_EMPTY drained.
  struct xkey {
    u16 vk, unicode, flags;
    u8 user, hid;
  };
  xkey ks{};
  CHECK(trt_XInputGetKeystroke(0, 0, &ks) == 0 && ks.vk == 0x5810 &&
            ks.flags == 1 && ks.user == 0,
        "GetKeystroke reports DPadUp press");
  CHECK(trt_XInputGetKeystroke(0, 0, &ks) == 0 && ks.vk == 0x5800 &&
            ks.flags == 1,
        "GetKeystroke reports A press");
  CHECK(trt_XInputGetKeystroke(0, 0, &ks) == 0 && ks.vk == 0x5806 &&
            ks.flags == 1,
        "GetKeystroke reports LT pull");
  CHECK(trt_XInputGetKeystroke(0, 0, &ks) == 4306u,
        "GetKeystroke returns ERROR_EMPTY (4306) once drained");
  // Release A, press B: both edges queue, A first (table order).
  trt_input_pad_state_n(0, true, 1000, -2000, 3000, -4000, 0x2001u, 200u,
                        30u);
  CHECK(trt_XInputGetKeystroke(0, 0, &ks) == 0 && ks.vk == 0x5800 &&
            ks.flags == 2,
        "GetKeystroke reports A release");
  CHECK(trt_XInputGetKeystroke(0, 0, &ks) == 0 && ks.vk == 0x5801 &&
            ks.flags == 1,
        "GetKeystroke reports B press");
  CHECK(trt_XInputGetKeystroke(1, 0, &ks) == 1167u,
        "GetKeystroke pad 1 (disconnected) returns 1167");
  trt_input_pad_state_n(0, true, 1000, -2000, 3000, -4000, 0x1001u, 200u,
                        30u);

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

  // ---- packet number: increments on change, holds while the sample is idle -
  {
    trt_input_pad_state_n(0, true, 1000, -2000, 3000, -4000, 0x1000u /*A*/, 200u, 30u);
    xstate a{}, b{}, c{};
    CHECK(trt_XInputGetState(0, &a) == 0, "GetState for packet #1 succeeds");
    trt_input_pad_state_n(0, true, 1000, -2000, 3000, -4000, 0x2000u /*B*/, 200u, 30u);
    CHECK(trt_XInputGetState(0, &b) == 0 && b.packet > a.packet,
          "dwPacketNumber increments when the pad state changes");
    CHECK(trt_XInputGetState(0, &c) == 0 && c.packet == b.packet,
          "dwPacketNumber holds while the sample is unchanged");
  }

  // ---- XInputGetStateEx (ordinal #100): live sample incl. Guide -----------
  {
    trt_input_pad_state_n(0, true, 1234, -4321, 1111, -2222,
                          0x1400u /*Guide + A*/, 180u, 20u);
    xstate ex{};
    CHECK(trt_XInputGetStateEx(0, &ex) == 0 && ex.buttons == 0x1400u &&
              ex.lx == 1234 && ex.ly == -4321 && ex.lt == 180u && ex.rt == 20u,
          "GetStateEx serves the live sample including the Guide bit (0x0400)");
    CHECK(trt_XInputGetStateEx(2, &ex) == 1167u,
          "GetStateEx pad 2 (disconnected) returns ERROR_DEVICE_NOT_CONNECTED");
    CHECK(trt_XInputGetStateEx(0, nullptr) == 87u,
          "GetStateEx with NULL state returns 87");
    // Guide button exported functions answer for pad 0 and refuse pad 1.
    CHECK(trt_XInputWaitForGuideButton(0, 0, nullptr) == 0 &&
              trt_XInputWaitForGuideButton(2, 0, nullptr) == 1167u,
          "WaitForGuideButton answers pad 0 and refuses pad 2");
    CHECK(trt_XInputCancelGuideButtonWait(0) == 0 &&
              trt_XInputCancelGuideButtonWait(2) == 1167u,
          "CancelGuideButtonWait answers pad 0 and refuses pad 2");
  }

  // ---- ordinals: every ordinal a title imports by number resolves ----------
  {
    // xinput1_3 / xinput1_4 shared layout (verified against Wine's .spec and
    // Microsoft's xinput1_4.def): 2..8 named exports, 100..104 + 108 hidden.
    CHECK(trt_module_query_ordinal("xinput1_4.dll", 100) &&
              trt_module_query_ordinal("xinput1_4.dll", 101) &&
              trt_module_query_ordinal("xinput1_4.dll", 102) &&
              trt_module_query_ordinal("xinput1_4.dll", 103) &&
              trt_module_query_ordinal("xinput1_4.dll", 104) &&
              trt_module_query_ordinal("xinput1_4.dll", 108),
          "xinput1_4 ordinals #100-#104 and #108 are registered");
    void* g100 = trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 100);
    void* g101 = trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 101);
    void* g102 = trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 102);
    void* g103 = trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 103);
    void* g104 = trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 104);
    void* g108 = trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 108);
    CHECK(g100 && g101 && g102 && g103 && g104 && g108,
          "xinput1_4 #100-#104/#108 resolve to real functions");
    CHECK(g100 == (void*)&trt_XInputGetStateEx &&
              g100 != (void*)&trt_XInputGetState,
          "ordinal #100 is XInputGetStateEx (distinct from XInputGetState)");
    CHECK(g100 == trt_resolve_module(nullptr, "xinput1_4.dll", "XInputGetStateEx", 0) &&
              g100 == trt_resolve_module(nullptr, "xinput1_3.dll", nullptr, 100),
          "GetStateEx resolves identically by name and ordinal on 1.3/1.4");
    CHECK(g101 == (void*)&trt_XInputWaitForGuideButton &&
              g102 == (void*)&trt_XInputCancelGuideButtonWait &&
              g103 == (void*)&trt_XInputPowerOffController,
          "ordinals #101/#102/#103 are the guide-button exports");
    CHECK(g104 == (void*)&trt_XInputGetBaseBusInformation &&
              g104 == trt_resolve_module(nullptr, "xinput1_4.dll",
                                         "XInputGetBaseBusInformation", 0),
          "ordinal #104 is XInputGetBaseBusInformation");
    CHECK(g108 == (void*)&trt_XInputGetCapabilitiesEx &&
              g108 == trt_resolve_module(nullptr, "xinput1_4.dll",
                                         "XInputGetCapabilitiesEx", 0),
          "ordinal #108 is XInputGetCapabilitiesEx (4-arg)");
    CHECK(trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 2) ==
              trt_resolve_module(nullptr, "xinput1_4.dll", "XInputGetState", 0) &&
              trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 3) ==
                  (void*)&trt_XInputSetState &&
              trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 4) ==
                  (void*)&trt_XInputGetCapabilities &&
              trt_resolve_module(nullptr, "xinput1_4.dll", nullptr, 10) ==
                  trt_resolve_module(nullptr, "xinput1_4.dll",
                                     "XInputGetAudioDeviceIds", 0),
          "xinput1_4 named-export ordinals #2/#3/#4/#10 are exact");
    CHECK(trt_resolve_module(nullptr, "xinput1_3.dll", nullptr, 6) ==
              (void*)&trt_XInputGetDSoundAudioDeviceGuids &&
              trt_resolve_module(nullptr, "xinput1_3.dll", nullptr, 7) ==
                  trt_resolve_module(nullptr, "xinput1_3.dll",
                                     "XInputGetBatteryInformation", 0) &&
              trt_resolve_module(nullptr, "xinput1_3.dll", nullptr, 8) ==
                  trt_resolve_module(nullptr, "xinput1_3.dll",
                                     "XInputGetKeystroke", 0),
          "xinput1_3 ordinals #6/#7/#8 map to DSoundGuids/battery/keystroke");
  }

  // ---- xinput9_1_0 has its own, older ordinal layout -----------------------
  {
    // Microsoft's xinput9_1_0.dll exports exactly: 1 DllMain,
    // 2 GetCapabilities, 3 GetDSoundAudioDeviceGuids, 4 GetState, 5 SetState.
    CHECK(trt_resolve_module(nullptr, "xinput9_1_0.dll", nullptr, 2) ==
              (void*)&trt_XInputGetCapabilities &&
              trt_resolve_module(nullptr, "xinput9_1_0.dll", nullptr, 3) ==
                  (void*)&trt_XInputGetDSoundAudioDeviceGuids &&
              trt_resolve_module(nullptr, "xinput9_1_0.dll", nullptr, 4) ==
                  (void*)&trt_XInputGetState &&
              trt_resolve_module(nullptr, "xinput9_1_0.dll", nullptr, 5) ==
                  (void*)&trt_XInputSetState,
          "xinput9_1_0 ordinals #2..#5 are caps/DSoundGuids/state/setstate");
    CHECK(trt_resolve_module(nullptr, "xinput9_1_0.dll", nullptr, 1) != nullptr,
          "xinput9_1_0 ordinal #1 (DllMain) resolves");
    CHECK(trt_resolve_module(nullptr, "xinput9_1_0.dll", nullptr, 100) == nullptr &&
              trt_module_query_ordinal("xinput9_1_0.dll", 100) == 0,
          "xinput9_1_0 does not claim ordinal #100 the real DLL lacks");
    // A 9_1_0 title calling ordinal 4 really gets GetState.
    using get_state_t = u32(TRT_GUEST_ABI*)(u32, xstate*);
    trt_input_pad_state_n(0, true, 7, -7, 0, 0, 0x1000u /*A*/, 0, 0);
    auto ord4 = (get_state_t)trt_resolve_module(nullptr, "xinput9_1_0.dll", nullptr, 4);
    xstate s{};
    CHECK(ord4 && ord4(0, &s) == 0 && s.buttons == 0x1000u && s.lx == 7,
          "xinput9_1_0 ordinal #4 returns live pad state");
  }

  // ---- XInputGetCapabilitiesEx (#108): 4 args, 28-byte struct --------------
  {
    u8 ex[28] = {};
    CHECK(trt_XInputGetCapabilitiesEx(0, 0, sizeof(ex), ex) == 0,
          "GetCapabilitiesEx succeeds for pad 0");
    u8 type = ex[0], subtype = ex[1];
    u16 buttons = 0, vid = 0, pid = 0;
    memcpy(&buttons, ex + 4, 2);
    memcpy(&vid, ex + 20, 2);
    memcpy(&pid, ex + 22, 2);
    CHECK(type == 1 && subtype == 1 && buttons == 0xF7FFu,
          "GetCapabilitiesEx carries the gamepad capabilities block");
    CHECK(vid == 0x045Eu && pid == 0x02FFu,
          "GetCapabilitiesEx reports Microsoft VID / Xbox One PID");
    CHECK(trt_XInputGetCapabilitiesEx(0, 0, 8, ex) == 87u,
          "GetCapabilitiesEx rejects a size smaller than XINPUT_CAPABILITIES");
    CHECK(trt_XInputGetCapabilitiesEx(2, 0, sizeof(ex), ex) == 1167u,
          "GetCapabilitiesEx pad 2 (disconnected) returns 1167");
  }

  // ---- GameInput device-changed enumeration: pad + keyboard + mouse ------
  {
    trt_bridge_register_gameinput();
    using gi_create_t = i32(TRT_GUEST_ABI*)(void**);
    auto create = (gi_create_t)trt_resolve_module(nullptr, "gameinput.dll",
                                                  "GameInputCreate", 0);
    void* engine = nullptr;
    CHECK(create && create(&engine) == 0 && engine != nullptr,
          "GameInputCreate returns an IGameInput");
    if (engine) {
      void** ivt = *(void***)engine;
      auto register_dev =
          (i32(TRT_GUEST_ABI*)(void*, void*, u32, u32, u32, void*, void*, u64*))ivt[9];
      using gi_get_info_t = const void*(TRT_GUEST_ABI*)(void*);
      struct seen {
        int pads, kbs, mice;
        u32 kb_supported, mouse_supported;
      } s{0, 0, 0, 0, 0};
      auto cb = +[](u64, void* ctx, void* dev, u64, u32 cur, u32) TRT_GUEST_ABI -> void {
        auto* seen = (struct seen*)ctx;
        void** dvt = *(void***)dev;
        auto info_fn = (gi_get_info_t)dvt[3];
        const u8* info = (const u8*)info_fn(dev);
        u32 sup = 0;
        memcpy(&sup, info + 88, 4);  // supportedInput
        if (cur != 0x3u) return;
        if (sup & 0x00010000u) ++seen->pads;
        else if (sup & 0x10u) { ++seen->kbs; seen->kb_supported = sup; }
        else if (sup & 0x20u) { ++seen->mice; seen->mouse_supported = sup; }
      };
      u64 tok = 0;
      CHECK(register_dev(engine, nullptr, 0x10u /*keyboard*/, 0, 1, &s,
                         (void*)cb, &tok) == 0,
            "RegisterDeviceCallback(keyboard) succeeds");
      CHECK(s.kbs == 1 && s.pads == 0,
            "keyboard enumeration yields one keyboard device and no gamepad");
      CHECK(register_dev(engine, nullptr, 0x10000u /*gamepad*/, 0, 1, &s,
                         (void*)cb, &tok) == 0 && s.pads >= 1,
            "gamepad enumeration yields the host controller");
      s.mice = 0;
      CHECK(register_dev(engine, nullptr, 0x20u /*mouse*/, 0, 1, &s,
                         (void*)cb, &tok) == 0 && s.mice == 1,
            "mouse enumeration yields one mouse device");
      auto rel = (u32(TRT_GUEST_ABI*)(void*))ivt[2];
      rel(engine);
    }
  }

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
