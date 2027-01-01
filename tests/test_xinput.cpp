// tiramisu/tests/test_xinput.cpp
// XInput bridge verification: real state/caps/vibration/battery/keystroke,
// ordinal aliases, multi-pad disconnect behaviour.
#include "../src/trt/trt.h"
#include "../src/trt/input.h"
#include "../src/trt/images.h"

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

void* TRT_STDCALL trt_GetProcAddress(void* handle, const char* name);
int x86_arg_count(const char* module, const char* symbol);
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


// SDL2 resolves the XInput surface by DLL name and by ordinal: it probes
// xinput1_4.dll first, then xinput1_3.dll, then xinput9_1_0.dll, calling
// GetProcAddress(hMod, (LPCSTR)100) for XInputGetStateEx. PE32 traps carry
// the ordinal in a separate field and leave the symbol empty, so the matrix
// below exercises both the named and the empty-symbol ordinal lookup, plus
// the x86 dispatcher's arity answer for each spelling.
static void test_alias_ordinal_matrix() {
  static const char* const k_mods[] = {
      "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
  using get_state_fn = u32(TRT_GUEST_ABI*)(u32, void*);
  using set_state_fn = u32(TRT_GUEST_ABI*)(u32, const void*);
  using get_caps_fn = u32(TRT_GUEST_ABI*)(u32, u32, void*);
  using wait_guide_fn = u32(TRT_GUEST_ABI*)(u32, u32, void*);
  using cancel_guide_fn = u32(TRT_GUEST_ABI*)(u32);
  using power_off_fn = u32(TRT_GUEST_ABI*)(u32);
  using bus_info_fn = u32(TRT_GUEST_ABI*)(u32, void*);

  // A fresh connected pad 0 sample for the calls made through each spelling.
  trt_input_pad_state_n(0, true, 1234, -4321, 567, -765, 0x1000u /*A*/,
                        180u, 40u);

  for (size_t mi = 0; mi < sizeof(k_mods) / sizeof(k_mods[0]); ++mi) {
    const char* mod = k_mods[mi];
    char msg[256];
    snprintf(msg, sizeof(msg), "%s routes BUILTIN", mod);
    CHECK(trt_module_route(mod) == TRT_ROUTE_BUILTIN, msg);
    snprintf(msg, sizeof(msg), "%s is serviceable", mod);
    CHECK(trt_module_serviceable(mod), msg);

    void* p_get_state =
        trt_resolve_module(nullptr, mod, "XInputGetState", 0);
    void* p_set_state =
        trt_resolve_module(nullptr, mod, "XInputSetState", 0);
    void* p_caps =
        trt_resolve_module(nullptr, mod, "XInputGetCapabilities", 0);
    void* p_ord100 = trt_resolve_module(nullptr, mod, nullptr, 100);
    // PE32 pe_loader stores "" for an ordinal-only trap; x86_image passes
    // that empty string through to the resolver.
    void* p_ord100_empty = trt_resolve_module(nullptr, mod, "", 100);
    void* p_ord101 = trt_resolve_module(nullptr, mod, nullptr, 101);
    void* p_ord102 = trt_resolve_module(nullptr, mod, nullptr, 102);
    void* p_ord103 = trt_resolve_module(nullptr, mod, nullptr, 103);
    void* p_bus =
        trt_resolve_module(nullptr, mod, "XInputGetBaseBusInformation", 0);
    void* p_ord108 = trt_resolve_module(nullptr, mod, nullptr, 108);

    snprintf(msg, sizeof(msg),
             "%s resolves GetState/SetState/GetCapabilities by name", mod);
    CHECK(p_get_state && p_set_state && p_caps, msg);
    snprintf(msg, sizeof(msg),
             "%s resolves #100 by NULL and by PE32 empty symbol", mod);
    CHECK(p_ord100 && p_ord100 == p_get_state && p_ord100_empty == p_ord100,
          msg);
    snprintf(msg, sizeof(msg),
             "%s resolves #101/#102/#103 guide ordinals", mod);
    CHECK(p_ord101 && p_ord102 && p_ord103, msg);
    snprintf(msg, sizeof(msg),
             "%s #108 equals the named BaseBusInformation export", mod);
    CHECK(p_bus && p_ord108 && p_ord108 == p_bus, msg);

    snprintf(msg, sizeof(msg), "%s module query accepts the surface", mod);
    CHECK(trt_module_query(mod, "XInputGetState") &&
              trt_module_query(mod, "XInputSetState") &&
              trt_module_query(mod, "XInputGetCapabilities") &&
              trt_module_query_ordinal(mod, 100) &&
              trt_module_query_ordinal(mod, 101) &&
              trt_module_query_ordinal(mod, 102) &&
              trt_module_query_ordinal(mod, 103) &&
              trt_module_query_ordinal(mod, 108),
          msg);

    // PE32 dispatcher: same arity for every spelling, both lookups.
    snprintf(msg, sizeof(msg), "%s PE32 ABI arities are correct", mod);
    CHECK(trt_abi_arg_count(mod, "XInputGetState") == 2 &&
              trt_abi_arg_count(mod, "XInputSetState") == 2 &&
              trt_abi_arg_count(mod, "XInputGetCapabilities") == 3 &&
              trt_abi_arg_count(mod, "#100") == 2 &&
              trt_abi_arg_count(mod, "#101") == 3 &&
              trt_abi_arg_count(mod, "#102") == 1 &&
              trt_abi_arg_count(mod, "#103") == 1 &&
              trt_abi_arg_count(mod, "#108") == 2 &&
              x86_arg_count(mod, "#100") == 2 &&
              x86_arg_count(mod, "#108") == 2,
          msg);

    // The dynamic path SDL2 uses: GetProcAddress(hMod, (LPCSTR)100) on the
    // synthetic module handle must hand back the same GetStateEx bridge.
    void* h = trt_images_synthetic_handle(mod);
    auto dynamic_ex = (get_state_fn)trt_GetProcAddress(
        h, reinterpret_cast<const char*>(static_cast<uintptr_t>(100)));
    snprintf(msg, sizeof(msg),
             "%s GetProcAddress(#100) reaches XInputGetStateEx", mod);
    CHECK(h && dynamic_ex == (get_state_fn)p_ord100, msg);

    xstate st{};
    auto get_state = (get_state_fn)p_get_state;
    snprintf(msg, sizeof(msg), "%s XInputGetState reads live pad state", mod);
    CHECK(get_state && get_state(0, &st) == 0 && st.buttons == 0x1000u,
          msg);

    // Vary the levels per DLL: trt_pad_get_vibration reports the dirty flag,
    // which is only set when the stored levels actually change, so reusing one
    // pair across the loop would read back "not dirty" on the second spelling.
    u16 vib[2] = {(u16)(0x1100u + mi), (u16)(0x2200u + mi)};
    auto set_state = (set_state_fn)p_set_state;
    snprintf(msg, sizeof(msg), "%s XInputSetState stores vibration", mod);
    CHECK(set_state && set_state(0, vib) == 0, msg);
    u16 vl = 0, vr = 0;
    snprintf(msg, sizeof(msg), "%s vibration levels read back", mod);
    CHECK(trt_pad_get_vibration(0, &vl, &vr) && vl == vib[0] && vr == vib[1],
          msg);

    xcaps caps{};
    auto get_caps = (get_caps_fn)p_caps;
    snprintf(msg, sizeof(msg), "%s XInputGetCapabilities reports a gamepad",
             mod);
    CHECK(get_caps && get_caps(0, 0, &caps) == 0 && caps.type == 1 &&
              caps.buttons == 0xF7FFu,
          msg);

    auto wait_guide = (wait_guide_fn)p_ord101;
    auto cancel_guide = (cancel_guide_fn)p_ord102;
    auto power_off = (power_off_fn)p_ord103;
    snprintf(msg, sizeof(msg), "%s guide ordinals call the bridge", mod);
    CHECK(wait_guide && wait_guide(0, 0, nullptr) == 0 && cancel_guide &&
              cancel_guide(0) == 0 && power_off && power_off(0) == 0,
          msg);

    auto bus_info = (bus_info_fn)p_ord108;
    u8 bus[24] = {};
    u16 vid = 0, pid = 0;
    if (bus_info && bus_info(0, bus) == 0) {
      memcpy(&vid, bus, 2);
      memcpy(&pid, bus + 2, 2);
    }
    snprintf(msg, sizeof(msg),
             "%s #108 reports Microsoft VID / Xbox One PID", mod);
    CHECK(vid == 0x045Eu && pid == 0x02FFu, msg);
  }
}

int main() {
  trt_backend be{nullptr, nullptr, nullptr, nullptr, nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_xinput();
  printf("tiramisu xinput test\n");

  test_alias_ordinal_matrix();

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

  printf("\nRESULT: %s\n", failures ? "FAILURES" : "ALL PASS");
  return failures ? 1 : 0;
}
