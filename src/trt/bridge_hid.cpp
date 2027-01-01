// tiramisu/src/trt/bridge_hid.cpp
// HID (hid.dll) + SetupAPI (setupapi.dll) device-enumeration bridge.
// Ported from Wine 12.0-rc1 (commit 42c95e676ec8d00245af5839d39ba330dc6576d0):
//   dlls/hid/hidp.c   -- HidP_* preparsed-data API (behaviour, error codes)
//   dlls/hid/hidd.c   -- HidD_* device API (behaviour, error codes)
//   dlls/hid/hid.spec -- export table (38 exports + 6 Wine stubs)
//   include/ddk/hidpi.h -- HIDP_CAPS / HIDP_BUTTON_CAPS / HIDP_VALUE_CAPS /
//                           HIDP_DATA / HIDP_LINK_COLLECTION_NODE layouts
//
// What "port" means here: there is no HID hardware on an Xbox UWP app, and
// Wine's own preparsed data is built by the kernel HID bus driver from real
// device descriptors. Tiramisu instead synthesizes the three device classes
// a PC game can actually see through this bridge -- a keyboard, a mouse, and
// up to 4 gamepads -- and implements the HidP_* parser API against hand-built
// caps derived from the standard report descriptors below. The caps, the
// descriptors and the live reports are kept consistent by construction:
// HidP_GetCaps/GetButtonCaps/GetValueCaps describe exactly the reports that
// HidD_GetInputReport builds, bit for bit. A general descriptor parser (the
// Wine kernel-side job) would only ever see these same three fixed
// descriptors, so hand-built caps are the whole port, not a shortcut.
//
// Live state comes from the same input layer as dinput/xinput
// (src/trt/input.h): keyboard DIK state, mouse deltas/buttons/wheel, and
// trt_pad_read_sample() for pads 0-3. Gamepads also route through XInput;
// this HID surface is the second path engines (Unity, Godot, SDL2) probe.
//
// Device handles are tagged pointers 0x48494400 | (index+1) ("HID") --
// CreateFileW on a \\?\HID#... path returns them (see trt_hid_try_open,
// called from bridge_kernel32.cpp), and HidD_* take them directly.
// Preparsed-data pointers are heap copies of the device's template; the
// caller frees them with HidD_FreePreparsedData. The format is opaque to
// games (they only hand the pointer back to HidP_*); magic "TRT-HID\0".
//
// Behaviour notes (all match Wine / real Windows where checked):
//  - HidD_GetAttributes / GetManufacturerString / GetProductString /
//    GetSerialNumberString / GetIndexedString return real per-device data.
//  - HidD_GetPreparsedData returns a heap copy; FreePreparsedData frees it.
//  - HidD_GetInputReport builds a live snapshot report (keyboard 8 bytes,
//    mouse 4 bytes, gamepad 13 bytes). HidD_SetOutputReport on a gamepad
//    drives rumble via trt_pad_set_vibration.
//  - HidP_GetUsages / GetUsageValue / GetScaledUsageValue / GetData and the
//    Set* mirrors read/write bits at the caps' bit offsets (little-endian,
//    sign-extended per LogicalMin/LogicalMax, scaled per PhysicalMin/Max).
//  - HidP_TranslateUsagesToI8042ScanCodes uses the standard USB-HID-usage
//    -> PS/2 scan-code table (keyboard usages 0x04..0xE7), the same table
//    Wine's hidp.c carries.
//  - SetupDi enumerates ONLY the HID class GUID; other classes still get an
//    empty set (ERROR_NO_MORE_ITEMS). Device paths are stable per device:
//  - R10 slice 1: CM_* tree is present-devices-only (unknown ID/devinst
//    fails, nothing invented), CM_Get_DevNode_Status/Child/Sibling,
//    interface-list multi-SZ, DEVPKEY properties, INF parser subset.
//    \\?\HID#VID_045E&PID_xxxx#6&<idx>&0&0000#{4D1E55B2-F16F-11CF-88CB-001111000030}
//  - Exports Wine itself leaves as `stub` (HidD_GetConfiguration,
//    HidD_GetMsGenreDescriptor, HidD_Hello, HidD_SetConfiguration,
//    HidP_GetExtendedAttributes, HidP_UsageListDifference) return 0 here too.
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "trt.h"
#include "bridge_hid.h"
#include "input.h"
#include "pe_exports.h"

namespace {

// ---------------------------------------------------------------------------
// HIDP structs (layouts from Wine include/ddk/hidpi.h, verified by
// static_assert below). All sizes are the documented Windows sizes.
// ---------------------------------------------------------------------------
struct hidp_caps {  // 64 bytes
  u16 usage, usage_page;
  u16 input_len, output_len, feature_len;
  u16 reserved[17];
  u16 n_link_nodes;
  u16 n_in_btn, n_in_val, n_in_data;
  u16 n_out_btn, n_out_val, n_out_data;
  u16 n_feat_btn, n_feat_val, n_feat_data;
};
struct hidp_button_caps {  // 72 bytes
  u16 usage_page;
  u8 report_id, is_alias;
  u16 bit_field, link_collection, link_usage, link_usage_page;
  u8 is_range, is_string_range, is_designator_range, is_absolute;
  u32 reserved[10];
  u16 usage_min, usage_max;      // Range form (is_range != 0)
  u16 string_min, string_max;
  u16 designator_min, designator_max;
  u16 data_index_min, data_index_max;
};
struct hidp_value_caps {  // 72 bytes
  u16 usage_page;
  u8 report_id, is_alias;
  u16 bit_field, link_collection, link_usage, link_usage_page;
  u8 is_range, is_string_range, is_designator_range, is_absolute;
  u8 has_null, reserved1;
  u16 bit_size, report_count;
  u16 reserved2[5];
  u32 units_exp, units;
  i32 logical_min, logical_max, physical_min, physical_max;
  u16 usage_min, usage_max;      // Range form (is_range != 0)
  u16 string_min, string_max;
  u16 designator_min, designator_max;
  u16 data_index_min, data_index_max;
};
struct hidp_data {  // 8 bytes
  u16 data_index, reserved;
  union { u32 raw_value; u8 on; } v;
};
struct hidp_link_node {  // 24 bytes
  u16 link_usage, link_usage_page;
  u16 parent, n_children, next_sibling, first_child;
  u32 collection_type : 8, is_alias : 1, reserved : 23;
  void* user_context;
};
struct usage_and_page { u16 usage, usage_page; };  // 4 bytes
struct hidd_attributes {  // 10 bytes of fields, 12 with alignment
  u32 size;
  u16 vendor_id, product_id, version_number;
};

static_assert(sizeof(hidp_caps) == 64, "HIDP_CAPS is 64 bytes");
static_assert(sizeof(hidp_button_caps) == 72, "HIDP_BUTTON_CAPS is 72 bytes");
static_assert(sizeof(hidp_value_caps) == 72, "HIDP_VALUE_CAPS is 72 bytes");
static_assert(sizeof(hidp_data) == 8, "HIDP_DATA is 8 bytes");
static_assert(sizeof(hidp_link_node) == 24, "HIDP_LINK_COLLECTION_NODE is 24 bytes");
static_assert(sizeof(hidd_attributes) == 12, "HIDD_ATTRIBUTES is 12 bytes");

// HidP status codes (hidpi.h HIDP_STATUS_*).
enum : u32 {
  kHidOk = 0x00000000,
  kHidInvalidPreparsed = 0xC0110001,
  kHidInvalidReportType = 0xC0110002,
  kHidInvalidReportLength = 0xC0110003,
  kHidUsageNotFound = 0xC0110004,
  kHidValueOutOfRange = 0xC0110005,
  kHidBufferTooSmall = 0xC0110007,
  kHidI8042TransUnknown = 0xC0110009,
  kHidIncompatibleReportId = 0xC011000A,
  kHidNotValueArray = 0xC011000B,
  kHidIsValueArray = 0xC011000C,
  kHidDataIndexNotFound = 0xC011000D,
  kHidDataIndexOutOfRange = 0xC011000E,
  kHidButtonNotPressed = 0xC011000F,
  kHidReportDoesNotExist = 0xC0110010,
  kHidNotImplemented = 0xC0110020,
};

// ---------------------------------------------------------------------------
// Caps model. One entry per (range of) usages in a report. bit_pos is the
// bit offset from the start of the report payload (report-ID byte excluded --
// none of these descriptors uses a report ID).
// ---------------------------------------------------------------------------
struct hid_btn_cap {
  u16 usage_page, usage_min, usage_max;
  u16 link_collection;  // 0 = top-level collection
  u32 bit_pos;          // first bit
  u16 data_index;       // data index of usage_min (usage_max follows)
  u8 is_absolute;
};
struct hid_val_cap {
  u16 usage_page, usage_min, usage_max;
  u16 link_collection;
  u32 bit_pos;
  u16 bit_size, report_count;
  i32 logical_min, logical_max, physical_min, physical_max;
  u16 data_index;
  u8 is_absolute, has_null, is_array;
};
struct hid_link {
  u16 usage, usage_page, parent, n_children, next_sibling, first_child;
  u8 collection_type;  // 1 = Application, 2 = Physical
};
struct hid_preparsed {
  char magic[8];  // "TRT-HID\0"
  u16 usage, usage_page;
  u16 input_len, output_len, feature_len;
  u8 n_links;
  hid_link links[4];
  u8 n_in_btn, n_in_val, n_out_btn, n_out_val;
  hid_btn_cap in_btn[16], out_btn[4];
  hid_val_cap in_val[16], out_val[4];
};

bool hid_preparsed_ok(const hid_preparsed* p) {
  return p && memcmp(p->magic, "TRT-HID", 7) == 0;
}

// Data-index accounting: buttons first, then values, per report type --
// the same order HidP_GetData enumerates in.
u16 hid_data_count(const hid_preparsed* p, int type) {
  u16 n = 0;
  const hid_btn_cap* b = nullptr; const hid_val_cap* v = nullptr;
  u8 nb = 0, nv = 0;
  if (type == 0) { b = p->in_btn; v = p->in_val; nb = p->n_in_btn; nv = p->n_in_val; }
  else if (type == 1) { b = p->out_btn; v = p->out_val; nb = p->n_out_btn; nv = p->n_out_val; }
  else return 0;
  for (u8 i = 0; i < nb; ++i) n += (u16)(b[i].usage_max - b[i].usage_min + 1);
  for (u8 i = 0; i < nv; ++i) n += v[i].report_count;
  return n;
}

// ---------------------------------------------------------------------------
// Standard report descriptors (the source of truth for the caps below).
// Keyboard: boot protocol, 8-byte input report.
//   [0] modifiers  [1] reserved  [2..7] up to 6 key usages
// Mouse: boot protocol + wheel, 4-byte input report.
//   [0] buttons  [1] X (-127..127)  [2] Y (-127..127)  [3] wheel (-127..127)
// Gamepad: Xbox-style, 13-byte input report + 4-byte output (rumble) report.
//   [0..1] buttons (16)  [2..3] X  [4..5] Y  [6..7] Rx  [8..9] Ry (16-bit)
//   [10] LT  [11] RT  [12] hat (low nibble, 0..7, 8 = neutral)
// ---------------------------------------------------------------------------
const u8 k_desc_keyboard[] = {
  0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
  0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01,
  0x75, 0x08, 0x81, 0x03, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
  0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
};
const u8 k_desc_mouse[] = {
  0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09,
  0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01,
  0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x03, 0x05, 0x01, 0x09, 0x30,
  0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
  0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
  0xC0, 0xC0,
};
const u8 k_desc_gamepad[] = {
  0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29, 0x10,
  0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x10, 0x81, 0x02, 0x05, 0x01,
  0x09, 0x30, 0x09, 0x31, 0x09, 0x33, 0x09, 0x34, 0x16, 0x00, 0x00, 0x26,
  0xFF, 0xFF, 0x75, 0x10, 0x95, 0x04, 0x81, 0x02, 0x05, 0x01, 0x09, 0x32,
  0x09, 0x35, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x02, 0x81,
  0x02, 0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46,
  0x3B, 0x01, 0x65, 0x14, 0x75, 0x04, 0x95, 0x01, 0x81, 0x02, 0x75, 0x04,
  0x95, 0x01, 0x81, 0x03, 0xC0,
};

// Caps for the keyboard descriptor. Data indices: buttons 1..8 (modifiers),
// value array 9..14 (keys, usages 0x00..0x65).
const hid_preparsed k_preparsed_keyboard = {
  "TRT-HID", 0x0006, 0x0001, 8, 0, 0,
  1, { { 0x0006, 0x0001, 0, 0, 0, 0, 1 } },
  1, 1, 0, 0,
  { { 0x0007, 0x00E0, 0x00E7, 0, 0, 1, 1 } },   // modifiers, bits 0..7
  { },
  { { 0x0007, 0x0000, 0x0065, 0, 16, 8, 6, 0, 0x65, 0, 0, 9, 1, 0, 1 } },
  { },
};
const hid_preparsed k_preparsed_mouse = {
  "TRT-HID", 0x0002, 0x0001, 4, 0, 0,
  1, { { 0x0002, 0x0001, 0, 0, 0, 0, 1 } },
  1, 3, 0, 0,
  { { 0x0009, 0x0001, 0x0003, 0, 0, 1, 1 } },   // buttons, bits 0..2
  { },
  { { 0x0001, 0x0030, 0x0030, 0, 8, 8, 1, -127, 127, -127, 127, 4, 1, 0, 0 },
    { 0x0001, 0x0031, 0x0031, 0, 16, 8, 1, -127, 127, -127, 127, 5, 1, 0, 0 },
    { 0x0001, 0x0038, 0x0038, 0, 24, 8, 1, -127, 127, -127, 127, 6, 1, 0, 0 } },
  { },
};
// Gamepad caps. Data indices: buttons 1..16, values 17..23 (X,Y,Rx,Ry,LT,RT,
// hat). Output caps (PID page 0x000F): left/right rumble, 16-bit, indices 1..2.
const hid_preparsed k_preparsed_gamepad = {
  "TRT-HID", 0x0005, 0x0001, 13, 4, 0,
  1, { { 0x0005, 0x0001, 0, 0, 0, 0, 1 } },
  1, 7, 0, 2,
  { { 0x0009, 0x0001, 0x0010, 0, 0, 1, 1 } },   // buttons, bits 0..15
  { },
  { { 0x0001, 0x0030, 0x0030, 0, 16, 16, 1, 0, 65535, 0, 65535, 17, 1, 0, 0 },
    { 0x0001, 0x0031, 0x0031, 0, 32, 16, 1, 0, 65535, 0, 65535, 18, 1, 0, 0 },
    { 0x0001, 0x0033, 0x0033, 0, 48, 16, 1, 0, 65535, 0, 65535, 19, 1, 0, 0 },
    { 0x0001, 0x0034, 0x0034, 0, 64, 16, 1, 0, 65535, 0, 65535, 20, 1, 0, 0 },
    { 0x0001, 0x0032, 0x0032, 0, 80, 8, 1, 0, 255, 0, 255, 21, 1, 0, 0 },
    { 0x0001, 0x0035, 0x0035, 0, 88, 8, 1, 0, 255, 0, 255, 22, 1, 0, 0 },
    { 0x0001, 0x0039, 0x0039, 0, 96, 4, 1, 0, 8, 0, 8, 23, 1, 1, 0 } },
  { { 0x000F, 0x0001, 0x0001, 0, 0, 16, 1, 0, 65535, 0, 65535, 1, 1, 0, 0 },
    { 0x000F, 0x0002, 0x0002, 0, 16, 16, 1, 0, 65535, 0, 65535, 2, 1, 0, 0 } },
};

// ---------------------------------------------------------------------------
// Synthesized devices.
// ---------------------------------------------------------------------------
enum : int { kDevKeyboard = 0, kDevMouse = 1, kDevPad0 = 2, kDevPad1 = 3, kDevPad2 = 4, kDevPad3 = 5 };
constexpr u32 kHidHandleTag = 0x48494400u;  // "HID"
// {4D1E55B2-F16F-11CF-88CB-001111000030}
struct guid_bytes { u32 d1; u16 d2, d3; u8 d4[8]; };
const guid_bytes kGuidHid = { 0x4D1E55B2, 0xF16F, 0x11CF, { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } };

struct hid_device {
  u16 vid, pid, version;
  const char* manufacturer;  // UTF-8, converted to UTF-16 on demand
  const char* product;
  const char* serial;
  const hid_preparsed* preparsed;
  const u8* descriptor;
  u32 descriptor_len;
  int pad_index;  // -1 keyboard/mouse, 0..3 gamepad
  u32 num_buffers;  // HidD_GetNumInputBuffers / SetNumInputBuffers (default 32)
};

hid_device g_hid_devices[] = {
  { 0x045E, 0x0752, 0x0100, "Microsoft", "Microsoft Keyboard", "KB-0001",
    &k_preparsed_keyboard, k_desc_keyboard, sizeof(k_desc_keyboard), -1, 32 },
  { 0x045E, 0x0040, 0x0100, "Microsoft", "Microsoft Mouse", "MS-0001",
    &k_preparsed_mouse, k_desc_mouse, sizeof(k_desc_mouse), -1, 32 },
  { 0x045E, 0x02EA, 0x0100, "Microsoft", "Xbox Wireless Controller", "XB-0000",
    &k_preparsed_gamepad, k_desc_gamepad, sizeof(k_desc_gamepad), 0, 32 },
  { 0x045E, 0x02EA, 0x0100, "Microsoft", "Xbox Wireless Controller", "XB-0001",
    &k_preparsed_gamepad, k_desc_gamepad, sizeof(k_desc_gamepad), 1, 32 },
  { 0x045E, 0x02EA, 0x0100, "Microsoft", "Xbox Wireless Controller", "XB-0002",
    &k_preparsed_gamepad, k_desc_gamepad, sizeof(k_desc_gamepad), 2, 32 },
  { 0x045E, 0x02EA, 0x0100, "Microsoft", "Xbox Wireless Controller", "XB-0003",
    &k_preparsed_gamepad, k_desc_gamepad, sizeof(k_desc_gamepad), 3, 32 },
};
constexpr int kHidDeviceCount = 6;

int hid_dev_from_handle(void* h) {
  u32 v = (u32)(uintptr_t)h;
  if ((v & 0xFFFFFF00u) != kHidHandleTag) return -1;
  int idx = (int)(v & 0xFFu) - 1;
  if (idx < 0 || idx >= kHidDeviceCount) return -1;
  return idx;
}
void* hid_handle_for(int idx) { return (void*)(uintptr_t)(kHidHandleTag | (u32)(idx + 1)); }

// A gamepad node only exists while its pad is connected; keyboard/mouse
// always exist.
bool hid_device_present(int idx) {
  const hid_device& d = g_hid_devices[idx];
  if (d.pad_index < 0) return true;
  return trt_pad_connected((u32)d.pad_index);
}

// Stable device path / instance ID per device. Gamepads carry the XInput
// correlation marker IG_00 (Microsoft XInput/DirectInput spec): SDL2,
// Rewired and InControl recognize the HID node as an XInput device and
// correlate it with XInput instead of double-enumerating it.
//   path: \\?\HID#VID_045E&PID_02EA&IG_00#6&<idx>&0&0000#{4D1E55B2-...}
//   id:   HID\VID_045E&PID_02EA&IG_00\6&<idx>&0&0000
const char* hid_device_ig_suffix(const hid_device& d) {
  return d.pad_index >= 0 ? "&IG_00" : "";
}
void hid_device_path(int idx, u16* out, u32 out_chars) {
  const hid_device& d = g_hid_devices[idx];
  char tmp[160];
  snprintf(tmp, sizeof(tmp),
           "\\\\?\\HID#VID_%04X&PID_%04X%s#6&%d&0&0000#"
           "{4D1E55B2-F16F-11CF-88CB-001111000030}",
           d.vid, d.pid, hid_device_ig_suffix(d), idx);
  u32 i = 0;
  for (; tmp[i] && i + 1 < out_chars; ++i) out[i] = (u16)(u8)tmp[i];
  out[i] = 0;
}
void hid_device_id(int idx, u16* out, u32 out_chars) {
  const hid_device& d = g_hid_devices[idx];
  char tmp[96];
  snprintf(tmp, sizeof(tmp), "HID\\VID_%04X&PID_%04X%s\\6&%d&0&0000",
           d.vid, d.pid, hid_device_ig_suffix(d), idx);
  u32 i = 0;
  for (; tmp[i] && i + 1 < out_chars; ++i) out[i] = (u16)(u8)tmp[i];
  out[i] = 0;
}
// Parse a \\?\HID#VID_xxxx&PID_yyyy#6&<idx>&0&0000#{...} path back to a device
// index; -1 if it is not one of our paths, -2 if HID-shaped but unknown.
int hid_dev_from_path(const u16* path) {
  if (!path) return -1;
  auto eq_ci = [](const u16* s, const char* lit) {
    for (int i = 0; lit[i]; ++i) {
      u16 c = s[i];
      if (c >= 'a' && c <= 'z') c -= 32;
      char l = lit[i];
      if (l >= 'a' && l <= 'z') l -= 32;
      if (c != (u16)(u8)l) return false;
    }
    return true;
  };
  if (!eq_ci(path, "\\\\?\\HID#") && !eq_ci(path, "\\\\.\\HID#")) return -1;
  for (int i = 0; i < kHidDeviceCount; ++i) {
    u16 want[160];
    hid_device_path(i, want, 160);
    bool same = true;
    for (int j = 0; want[j] || path[j]; ++j) {
      u16 a = want[j], b = path[j];
      if (a >= 'a' && a <= 'z') a -= 32;
      if (b >= 'a' && b <= 'z') b -= 32;
      if (a != b) { same = false; break; }
    }
    if (same) return i;
  }
  return -2;
}

// ---------------------------------------------------------------------------
// Bit reader/writer (little-endian, HID order). All HidP value access goes
// through these two helpers.
// ---------------------------------------------------------------------------
u32 hid_read_bits(const u8* report, u32 bit_pos, u32 bit_size) {
  u32 v = 0;
  for (u32 i = 0; i < bit_size; ++i) {
    u32 bit = bit_pos + i;
    if (report[bit >> 3] & (1u << (bit & 7))) v |= (1u << i);
  }
  return v;
}
void hid_write_bits(u8* report, u32 bit_pos, u32 bit_size, u32 value) {
  for (u32 i = 0; i < bit_size; ++i) {
    u32 bit = bit_pos + i;
    if (value & (1u << i)) report[bit >> 3] |= (u8)(1u << (bit & 7));
    else report[bit >> 3] &= (u8)~(1u << (bit & 7));
  }
}
i32 hid_sign_extend(u32 v, u32 bits) {
  if (bits == 0 || bits >= 32) return (i32)v;
  if (v & (1u << (bits - 1))) return (i32)(v | (~0u << bits));
  return (i32)v;
}

// Find the value cap covering (page, usage); returns the cap and the element
// index within its range (0 for a single-usage cap).
const hid_val_cap* hid_find_value_cap(const hid_preparsed* p, int type,
                                      u16 page, u16 usage, u16 link,
                                      u32* elem_out) {
  const hid_val_cap* caps = nullptr; u8 n = 0;
  if (type == 0) { caps = p->in_val; n = p->n_in_val; }
  else if (type == 1) { caps = p->out_val; n = p->n_out_val; }
  else return nullptr;
  for (u8 i = 0; i < n; ++i) {
    const hid_val_cap& c = caps[i];
    if (c.usage_page != page) continue;
    if (link != 0 && c.link_collection != link) continue;
    if (usage >= c.usage_min && usage <= c.usage_max) {
      if (elem_out) *elem_out = (u32)(usage - c.usage_min);
      return &c;
    }
  }
  return nullptr;
}
const hid_btn_cap* hid_find_button_cap(const hid_preparsed* p, int type,
                                       u16 page, u16 usage, u16 link) {
  const hid_btn_cap* caps = nullptr; u8 n = 0;
  if (type == 0) { caps = p->in_btn; n = p->n_in_btn; }
  else if (type == 1) { caps = p->out_btn; n = p->n_out_btn; }
  else return nullptr;
  for (u8 i = 0; i < n; ++i) {
    const hid_btn_cap& c = caps[i];
    if (c.usage_page != page) continue;
    if (link != 0 && c.link_collection != link) continue;
    if (usage >= c.usage_min && usage <= c.usage_max) return &c;
  }
  return nullptr;
}

// ---------------------------------------------------------------------------
// Live input reports. Keyboard usages are USB HID keyboard usages
// (0x04..0x65); the DIK state is indexed by scan code, so the map below is
// scan-code -> HID usage for the keys games actually press.
// ---------------------------------------------------------------------------
u16 hid_scan_to_usage(u8 scan) {
  // Letters A-Z: scan 0x10..0x19,0x1E..0x26,0x2C..0x32 -> usage 0x04..0x1D
  static const u8 k_letters[26] = {
    0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24,
    0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14,
    0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C };
  for (int i = 0; i < 26; ++i) if (k_letters[i] == scan) return (u16)(0x04 + i);
  switch (scan) {
    case 0x02: return 0x1E;  // 1
    case 0x03: return 0x1F;  // 2
    case 0x04: return 0x20;  // 3
    case 0x05: return 0x21;  // 4
    case 0x06: return 0x22;  // 5
    case 0x07: return 0x23;  // 6
    case 0x08: return 0x24;  // 7
    case 0x09: return 0x25;  // 8
    case 0x0A: return 0x26;  // 9
    case 0x0B: return 0x27;  // 0
    case 0x1C: return 0x28;  // Enter
    case 0x01: return 0x29;  // Escape
    case 0x0E: return 0x2A;  // Backspace
    case 0x0F: return 0x2B;  // Tab
    case 0x39: return 0x2C;  // Space
    case 0x0C: return 0x2D;  // -  (minus)
    case 0x0D: return 0x2E;  // =
    case 0x1A: return 0x2F;  // [
    case 0x1B: return 0x30;  // ]
    case 0x2B: return 0x31;  // backslash
    case 0x27: return 0x33;  // ;
    case 0x28: return 0x34;  // '
    case 0x29: return 0x35;  // `
    case 0x33: return 0x36;  // ,
    case 0x34: return 0x37;  // .
    case 0x35: return 0x38;  // /
    case 0x3A: return 0x39;  // Caps Lock
    case 0x3B: return 0x3A;  // F1
    case 0x3C: return 0x3B;  // F2
    case 0x3D: return 0x3C;  // F3
    case 0x3E: return 0x3D;  // F4
    case 0x3F: return 0x3E;  // F5
    case 0x40: return 0x3F;  // F6
    case 0x41: return 0x40;  // F7
    case 0x42: return 0x41;  // F8
    case 0x43: return 0x42;  // F9
    case 0x44: return 0x43;  // F10
    case 0x57: return 0x44;  // F11
    case 0x58: return 0x45;  // F12
    case 0x37: return 0x55;  // keypad *
    case 0xB5: return 0x54;  // keypad / (E0)
    case 0x9C: return 0x58;  // keypad Enter (E0)
    case 0x4A: return 0x56;  // keypad -
    case 0x4E: return 0x57;  // keypad +
    case 0x47: return 0x59;  // keypad 7 / Home
    case 0x48: return 0x5A;  // keypad 8 / Up
    case 0x49: return 0x5B;  // keypad 9 / PageUp
    case 0x4B: return 0x5C;  // keypad 4 / Left
    case 0x4C: return 0x5D;  // keypad 5
    case 0x4D: return 0x5E;  // keypad 6 / Right
    case 0x4F: return 0x5F;  // keypad 1 / End
    case 0x50: return 0x60;  // keypad 2 / Down
    case 0x51: return 0x61;  // keypad 3 / PageDown
    case 0x52: return 0x62;  // keypad 0 / Insert
    case 0x53: return 0x63;  // keypad . / Delete
    case 0xC7: return 0x4A;  // Home
    case 0xCF: return 0x4D;  // End
    case 0xC9: return 0x4B;  // Page Up
    case 0xD1: return 0x4E;  // Page Down
    case 0xD2: return 0x49;  // Insert
    case 0xD3: return 0x4C;  // Delete
    case 0xC8: return 0x52;  // Up arrow
    case 0xCB: return 0x50;  // Left arrow
    case 0xCD: return 0x4F;  // Right arrow
    case 0xD0: return 0x51;  // Down arrow
    case 0x45: return 0x53;  // Num Lock
    case 0x46: return 0x47;  // Scroll Lock
    case 0xDD: return 0x65;  // Application (menu) key
    default: return 0;
  }
}

i32 hid_clamp(i32 v, i32 lo, i32 hi) { return v < lo ? lo : (v > hi ? hi : v); }

// Build a live input report for device idx into out (out_len >= report len).
// Returns the report length, or 0 if the device is not present.
u32 hid_build_input_report(int idx, u8* out, u32 out_len) {
  const hid_device& d = g_hid_devices[idx];
  if (!hid_device_present(idx)) return 0;
  u32 len = d.preparsed->input_len;
  if (out_len < len) return 0;
  memset(out, 0, len);
  if (idx == kDevKeyboard) {
    u8 dik[256];
    trt_input_copy_dik_state(dik);
    // Modifiers: DIK_LCONTROL 0x1D, DIK_LSHIFT 0x2A, DIK_LMENU 0x38,
    // DIK_RCONTROL 0x9D, DIK_RSHIFT 0x36, DIK_RMENU 0xB8, DIK_LWIN 0xDB,
    // DIK_RWIN 0xDC (scan codes as stored by the input layer).
    u8 mods = 0;
    if (dik[0x1D]) mods |= 0x01;  // LCtrl
    if (dik[0x2A]) mods |= 0x02;  // LShift
    if (dik[0x38]) mods |= 0x04;  // LAlt
    if (dik[0xDB]) mods |= 0x08;  // LGUI
    if (dik[0x9D]) mods |= 0x10;  // RCtrl
    if (dik[0x36]) mods |= 0x20;  // RShift
    if (dik[0xB8]) mods |= 0x40;  // RAlt
    if (dik[0xDC]) mods |= 0x80;  // RGUI
    out[0] = mods;
    int slot = 2;
    for (int scan = 0; scan < 256 && slot < 8; ++scan) {
      if (!dik[scan]) continue;
      u16 usage = hid_scan_to_usage((u8)scan);
      if (!usage) continue;
      // Modifiers are reported in byte 0, not as keys.
      if (usage >= 0xE0) continue;
      out[slot++] = (u8)usage;
    }
  } else if (idx == kDevMouse) {
    u8 buttons = 0;
    if (trt_mouse_button(0)) buttons |= 0x01;
    if (trt_mouse_button(1)) buttons |= 0x02;
    if (trt_mouse_button(2)) buttons |= 0x04;
    out[0] = buttons;
    int dx = 0, dy = 0;
    trt_mouse_delta_raw(&dx, &dy);  // non-consuming snapshot
    out[1] = (u8)(signed char)hid_clamp(dx, -127, 127);
    out[2] = (u8)(signed char)hid_clamp(dy, -127, 127);
    out[3] = (u8)(signed char)hid_clamp(trt_mouse_wheel(), -127, 127);
  } else {
    trt_pad_sample s;
    if (!trt_pad_read_sample((u32)d.pad_index, &s)) return 0;
    u16 xb = s.controls.buttons;
    u16 buttons = 0;
    if (xb & 0x1000) buttons |= 0x0001;  // A
    if (xb & 0x2000) buttons |= 0x0002;  // B
    if (xb & 0x4000) buttons |= 0x0004;  // X
    if (xb & 0x8000) buttons |= 0x0008;  // Y
    if (xb & 0x0100) buttons |= 0x0010;  // LB
    if (xb & 0x0200) buttons |= 0x0020;  // RB
    if (xb & 0x0020) buttons |= 0x0040;  // Back
    if (xb & 0x0010) buttons |= 0x0080;  // Start
    if (xb & 0x0040) buttons |= 0x0100;  // LStick
    if (xb & 0x0080) buttons |= 0x0200;  // RStick
    if (xb & 0x0400) buttons |= 0x0400;  // Guide
    out[0] = (u8)(buttons & 0xFF);
    out[1] = (u8)(buttons >> 8);
    auto put16 = [&](int off, i16 v) {
      u16 u = (u16)((i32)v + 32768);
      out[off] = (u8)(u & 0xFF); out[off + 1] = (u8)(u >> 8);
    };
    put16(2, s.controls.lx);
    put16(4, s.controls.ly);
    put16(6, s.controls.rx);
    put16(8, s.controls.ry);
    out[10] = s.controls.tl;
    out[11] = s.controls.tr;
    // DPad -> hat (0=up, 1=up-right, 2=right, 3=down-right, 4=down,
    // 5=down-left, 6=left, 7=up-left, 8=neutral).
    bool up = xb & 0x0001, down = xb & 0x0002, left = xb & 0x0004, right = xb & 0x0008;
    u8 hat = 8;
    if (up && right) hat = 1; else if (right && down) hat = 3;
    else if (down && left) hat = 5; else if (left && up) hat = 7;
    else if (up) hat = 0; else if (right) hat = 2;
    else if (down) hat = 4; else if (left) hat = 6;
    out[12] = (u8)(hat & 0x0F);
  }
  return len;
}

}  // namespace
namespace {

extern "C" void TRT_GUEST_ABI trt_SetLastError(u32 e);
void hid_set_error(u32 e) { trt_SetLastError(e); }
// Device index for a HidD handle, or -1 with the error set: ERROR_INVALID_
// HANDLE for a foreign handle, ERROR_DEVICE_NOT_CONNECTED (1167) when the
// pad behind a once-valid handle has gone away.
int hid_live_dev(void* dev) {
  int idx = hid_dev_from_handle(dev);
  if (idx < 0) { hid_set_error(6); return -1; }
  if (!hid_device_present(idx)) { hid_set_error(1167); return -1; }
  return idx;
}

// Copy a UTF-8 string into a guest UTF-16 buffer. Returns TRUE on success;
// FALSE with ERROR_INSUFFICIENT_BUFFER when the buffer is too small.
int hid_copy_string(const char* utf8, u16* out, u32 out_bytes) {
  if (!out || out_bytes < 2) { hid_set_error(122); return 0; }
  u32 need = 0;
  for (const char* p = utf8; *p; ++p) ++need;
  need += 1;  // NUL
  if (need * 2 > out_bytes) { hid_set_error(122); return 0; }
  u32 i = 0;
  for (; utf8[i]; ++i) out[i] = (u16)(u8)utf8[i];
  out[i] = 0;
  return 1;
}

// ---------------------------------------------------------------------------
// HidD_* (hid.dll). Signatures match the existing bridge's thunk table.
// ---------------------------------------------------------------------------
int TRT_GUEST_ABI trt_HidD_GetAttributes(void* dev, void* attrib) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  if (!attrib) { hid_set_error(6); return 0; }
  hidd_attributes* a = (hidd_attributes*)attrib;
  if (a->size < sizeof(hidd_attributes)) { hid_set_error(87); return 0; }
  const hid_device& d = g_hid_devices[idx];
  a->vendor_id = d.vid;
  a->product_id = d.pid;
  a->version_number = d.version;
  return 1;
}

int TRT_GUEST_ABI trt_HidD_GetPreparsedData(void* dev, void** preparsed) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  if (!preparsed) { hid_set_error(6); return 0; }
  hid_preparsed* copy = (hid_preparsed*)malloc(sizeof(hid_preparsed));
  if (!copy) { hid_set_error(8); return 0; }
  memcpy(copy, g_hid_devices[idx].preparsed, sizeof(hid_preparsed));
  *preparsed = copy;
  return 1;
}

int TRT_GUEST_ABI trt_HidD_FreePreparsedData(void* preparsed) {
  if (!hid_preparsed_ok((hid_preparsed*)preparsed)) return 0;
  free(preparsed);
  return 1;
}

int TRT_GUEST_ABI trt_HidD_GetManufacturerString(void* dev, u16* buf, u32 len) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  return hid_copy_string(g_hid_devices[idx].manufacturer, buf, len);
}
int TRT_GUEST_ABI trt_HidD_GetProductString(void* dev, u16* buf, u32 len) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  return hid_copy_string(g_hid_devices[idx].product, buf, len);
}
int TRT_GUEST_ABI trt_HidD_GetSerialNumberString(void* dev, u16* buf, u32 len) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  return hid_copy_string(g_hid_devices[idx].serial, buf, len);
}
int TRT_GUEST_ABI trt_HidD_GetIndexedString(void* dev, u32 index, u16* buf, u32 len) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  // String indices follow the descriptor convention: 1 = manufacturer,
  // 2 = product, 3 = serial number. Anything else is not present.
  const char* s = nullptr;
  if (index == 1) s = g_hid_devices[idx].manufacturer;
  else if (index == 2) s = g_hid_devices[idx].product;
  else if (index == 3) s = g_hid_devices[idx].serial;
  else { hid_set_error(1168); return 0; }
  return hid_copy_string(s, buf, len);
}
int TRT_GUEST_ABI trt_HidD_GetPhysicalDescriptor(void* dev, void* buf, u32 len) {
  (void)dev; (void)buf; (void)len;
  // No physical descriptor is defined for these synthesized devices.
  hid_set_error(1168);
  return 0;
}
int TRT_GUEST_ABI trt_HidD_FlushQueue(void* dev) {
  if (hid_live_dev(dev) < 0) return 0;
  return 1;
}
int TRT_GUEST_ABI trt_HidD_SetNumInputBuffers(void* dev, u32 num) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  g_hid_devices[idx].num_buffers = num;
  return 1;
}
int TRT_GUEST_ABI trt_HidD_GetNumInputBuffers(void* dev, u32* num) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  if (!num) { hid_set_error(6); return 0; }
  *num = g_hid_devices[idx].num_buffers;
  return 1;
}

// Read/write a whole report through the device. HidD_GetInputReport builds
// the live snapshot; GetFeature/SetFeature have no feature data on these
// devices (FALSE, ERROR_NOT_FOUND); SetOutputReport on a gamepad is rumble.
int TRT_GUEST_ABI trt_HidD_GetInputReport(void* dev, void* buf, u32 len) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  if (!buf) { hid_set_error(6); return 0; }
  u32 need = g_hid_devices[idx].preparsed->input_len;
  if (len < need) { hid_set_error(122); return 0; }
  if (!hid_build_input_report(idx, (u8*)buf, len)) { hid_set_error(1168); return 0; }
  return 1;
}
int TRT_GUEST_ABI trt_HidD_GetFeature(void* dev, void* buf, u32 len) {
  (void)dev; (void)buf; (void)len;
  hid_set_error(1168);  // no feature report exists on these devices
  return 0;
}
int TRT_GUEST_ABI trt_HidD_SetFeature(void* dev, void* buf, u32 len) {
  (void)dev; (void)buf; (void)len;
  hid_set_error(1168);
  return 0;
}
int TRT_GUEST_ABI trt_HidD_SetOutputReport(void* dev, void* buf, u32 len) {
  int idx = hid_live_dev(dev);
  if (idx < 0) return 0;
  if (!buf) { hid_set_error(6); return 0; }
  const hid_device& d = g_hid_devices[idx];
  if (d.pad_index < 0) { hid_set_error(1168); return 0; }  // kb/mouse: no output
  if (len < d.preparsed->output_len) { hid_set_error(122); return 0; }
  const u8* r = (const u8*)buf;
  u16 left = (u16)(r[0] | (r[1] << 8));
  u16 right = (u16)(r[2] | (r[3] << 8));
  trt_pad_set_vibration((u32)d.pad_index, left, right);
  return 1;
}

void TRT_GUEST_ABI trt_HidD_GetHidGuid(void* guid_out) {
  if (guid_out) memcpy(guid_out, &kGuidHid, sizeof(kGuidHid));
}

// Wine stubs (hid.spec `stub` entries) return 0.
int TRT_GUEST_ABI trt_HidD_GetConfiguration(void* a, void* b) { (void)a; (void)b; return 0; }
int TRT_GUEST_ABI trt_HidD_GetMsGenreDescriptor(void* a, void* b, u32 c) { (void)a; (void)b; (void)c; return 0; }
int TRT_GUEST_ABI trt_HidD_Hello(void* a, void* b) { (void)a; (void)b; return 0; }
int TRT_GUEST_ABI trt_HidD_SetConfiguration(void* a, void* b, u32 c) { (void)a; (void)b; (void)c; return 0; }

// ---------------------------------------------------------------------------
// HidP_* (hid.dll). NTSTATUS returns; 0 == HIDP_STATUS_SUCCESS.
// ---------------------------------------------------------------------------
u32 TRT_GUEST_ABI trt_HidP_GetCaps(void* preparsed, void* caps) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !caps) return kHidInvalidPreparsed;
  hidp_caps* c = (hidp_caps*)caps;
  memset(c, 0, sizeof(*c));
  c->usage = p->usage;
  c->usage_page = p->usage_page;
  c->input_len = p->input_len;
  c->output_len = p->output_len;
  c->feature_len = p->feature_len;
  c->n_link_nodes = p->n_links;
  c->n_in_btn = p->n_in_btn;
  c->n_in_val = p->n_in_val;
  c->n_in_data = hid_data_count(p, 0);
  c->n_out_btn = p->n_out_btn;
  c->n_out_val = p->n_out_val;
  c->n_out_data = hid_data_count(p, 1);
  c->n_feat_btn = 0;
  c->n_feat_val = 0;
  c->n_feat_data = 0;
  return kHidOk;
}

void hid_fill_button_caps(const hid_btn_cap* src, hidp_button_caps* dst) {
  memset(dst, 0, sizeof(*dst));
  dst->usage_page = src->usage_page;
  dst->report_id = 0;
  dst->is_alias = 0;
  dst->bit_field = 0x02;  // Data | Variable | Absolute
  dst->link_collection = src->link_collection;
  dst->link_usage = 0;
  dst->link_usage_page = 0;
  dst->is_range = 1;
  dst->is_string_range = 0;
  dst->is_designator_range = 0;
  dst->is_absolute = src->is_absolute;
  dst->usage_min = src->usage_min;
  dst->usage_max = src->usage_max;
  dst->string_min = 0; dst->string_max = 0;
  dst->designator_min = 0; dst->designator_max = 0;
  dst->data_index_min = src->data_index;
  dst->data_index_max = (u16)(src->data_index + (src->usage_max - src->usage_min));
}
void hid_fill_value_caps(const hid_val_cap* src, hidp_value_caps* dst) {
  memset(dst, 0, sizeof(*dst));
  dst->usage_page = src->usage_page;
  dst->report_id = 0;
  dst->is_alias = 0;
  dst->bit_field = src->is_array ? 0x00 : 0x02;  // array: Data|Array|Absolute; else Data|Variable|Absolute
  dst->link_collection = src->link_collection;
  dst->link_usage = 0;
  dst->link_usage_page = 0;
  dst->is_range = 1;
  dst->is_string_range = 0;
  dst->is_designator_range = 0;
  dst->is_absolute = src->is_absolute;
  dst->has_null = src->has_null;
  dst->bit_size = src->bit_size;
  dst->report_count = src->report_count;
  dst->units_exp = 0;
  dst->units = 0;
  dst->logical_min = src->logical_min;
  dst->logical_max = src->logical_max;
  dst->physical_min = src->physical_min;
  dst->physical_max = src->physical_max;
  dst->usage_min = src->usage_min;
  dst->usage_max = src->usage_max;
  dst->string_min = 0; dst->string_max = 0;
  dst->designator_min = 0; dst->designator_max = 0;
  dst->data_index_min = src->data_index;
  dst->data_index_max = (u16)(src->data_index + src->report_count - 1);
}

u32 TRT_GUEST_ABI trt_HidP_GetButtonCaps(int type, void* caps, u16* len, void* preparsed) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !caps || !len) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  const hid_btn_cap* src = nullptr; u8 n = 0;
  if (type == 0) { src = p->in_btn; n = p->n_in_btn; }
  else if (type == 1) { src = p->out_btn; n = p->n_out_btn; }
  else { *len = 0; return kHidOk; }  // feature: no button caps
  u16 want = *len;
  u16 give = want < n ? want : n;
  for (u16 i = 0; i < give; ++i)
    hid_fill_button_caps(&src[i], &((hidp_button_caps*)caps)[i]);
  *len = give;
  return give < n ? kHidBufferTooSmall : kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_GetValueCaps(int type, void* caps, u16* len, void* preparsed) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !caps || !len) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  const hid_val_cap* src = nullptr; u8 n = 0;
  if (type == 0) { src = p->in_val; n = p->n_in_val; }
  else if (type == 1) { src = p->out_val; n = p->n_out_val; }
  else { *len = 0; return kHidOk; }  // feature: no value caps
  u16 want = *len;
  u16 give = want < n ? want : n;
  for (u16 i = 0; i < give; ++i)
    hid_fill_value_caps(&src[i], &((hidp_value_caps*)caps)[i]);
  *len = give;
  return give < n ? kHidBufferTooSmall : kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_GetSpecificButtonCaps(int type, u16 page, u16 link, u16 usage,
                                                void* caps, u16* len, void* preparsed) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !caps || !len) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  const hid_btn_cap* src = nullptr; u8 n = 0;
  if (type == 0) { src = p->in_btn; n = p->n_in_btn; }
  else if (type == 1) { src = p->out_btn; n = p->n_out_btn; }
  else return kHidUsageNotFound;
  u16 want = *len, gave = 0;
  bool found = false;
  for (u8 i = 0; i < n; ++i) {
    if (src[i].usage_page != page) continue;
    if (link != 0 && src[i].link_collection != link) continue;
    if (usage != 0 && (usage < src[i].usage_min || usage > src[i].usage_max)) continue;
    found = true;
    if (gave < want) hid_fill_button_caps(&src[i], &((hidp_button_caps*)caps)[gave]);
    ++gave;
  }
  if (!found) return kHidUsageNotFound;
  *len = gave < want ? gave : want;
  return gave > want ? kHidBufferTooSmall : kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_GetSpecificValueCaps(int type, u16 page, u16 link, u16 usage,
                                               void* caps, u16* len, void* preparsed) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !caps || !len) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  const hid_val_cap* src = nullptr; u8 n = 0;
  if (type == 0) { src = p->in_val; n = p->n_in_val; }
  else if (type == 1) { src = p->out_val; n = p->n_out_val; }
  else return kHidUsageNotFound;
  u16 want = *len, gave = 0;
  bool found = false;
  for (u8 i = 0; i < n; ++i) {
    if (src[i].usage_page != page) continue;
    if (link != 0 && src[i].link_collection != link) continue;
    if (usage != 0 && (usage < src[i].usage_min || usage > src[i].usage_max)) continue;
    found = true;
    if (gave < want) hid_fill_value_caps(&src[i], &((hidp_value_caps*)caps)[gave]);
    ++gave;
  }
  if (!found) return kHidUsageNotFound;
  *len = gave < want ? gave : want;
  return gave > want ? kHidBufferTooSmall : kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_GetLinkCollectionNodes(void* nodes, u32* count, void* preparsed) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !nodes || !count) return kHidInvalidPreparsed;
  u32 want = *count;
  u32 give = want < p->n_links ? want : p->n_links;
  for (u32 i = 0; i < give; ++i) {
    hidp_link_node* n = &((hidp_link_node*)nodes)[i];
    memset(n, 0, sizeof(*n));
    const hid_link& l = p->links[i];
    n->link_usage = l.usage;
    n->link_usage_page = l.usage_page;
    n->parent = l.parent;
    n->n_children = l.n_children;
    n->next_sibling = l.next_sibling;
    n->first_child = l.first_child;
    n->collection_type = l.collection_type;
    n->is_alias = 0;
    n->user_context = nullptr;
  }
  *count = give;
  return give < p->n_links ? kHidBufferTooSmall : kHidOk;
}

// Report-length validation shared by the Get/Set report readers.
bool hid_report_len_ok(const hid_preparsed* p, int type, u32 rlen) {
  u16 need = 0;
  if (type == 0) need = p->input_len;
  else if (type == 1) need = p->output_len;
  else if (type == 2) need = p->feature_len;
  else return false;
  return rlen >= need;
}

u32 TRT_GUEST_ABI trt_HidP_GetUsages(int type, u16 page, u16 link, u16* list, u32* len,
                                    void* preparsed, const char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !list || !len || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  const hid_btn_cap* caps = nullptr; u8 n = 0;
  if (type == 0) { caps = p->in_btn; n = p->n_in_btn; }
  else if (type == 1) { caps = p->out_btn; n = p->n_out_btn; }
  else return kHidUsageNotFound;
  u32 want = *len, gave = 0;
  bool found = false;
  for (u8 i = 0; i < n; ++i) {
    const hid_btn_cap& c = caps[i];
    if (c.usage_page != page) continue;
    if (link != 0 && c.link_collection != link) continue;
    found = true;
    for (u16 u = c.usage_min; u <= c.usage_max; ++u) {
      u32 bit = c.bit_pos + (u - c.usage_min);
      if (hid_read_bits((const u8*)report, bit, 1)) {
        if (gave < want) list[gave] = u;
        ++gave;
      }
    }
  }
  // Array fields carry usages too (keyboard keys are usage values in slots).
  const hid_val_cap* vcaps = type == 0 ? p->in_val : p->out_val;
  u8 nv = type == 0 ? p->n_in_val : p->n_out_val;
  for (u8 i = 0; i < nv; ++i) {
    const hid_val_cap& c = vcaps[i];
    if (!c.is_array || c.usage_page != page) continue;
    if (link != 0 && c.link_collection != link) continue;
    found = true;
    for (u16 e = 0; e < c.report_count; ++e) {
      u16 u = (u16)hid_read_bits((const u8*)report,
                                 c.bit_pos + e * c.bit_size, c.bit_size);
      if (u && u >= c.usage_min && u <= c.usage_max) {
        if (gave < want) list[gave] = u;
        ++gave;
      }
    }
  }
  if (!found) return kHidUsageNotFound;
  *len = gave < want ? gave : want;
  return gave > want ? kHidBufferTooSmall : kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_GetUsagesEx(int type, u16 link, void* list, u32* len,
                                      void* preparsed, const char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !list || !len || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  const hid_btn_cap* caps = nullptr; u8 n = 0;
  if (type == 0) { caps = p->in_btn; n = p->n_in_btn; }
  else if (type == 1) { caps = p->out_btn; n = p->n_out_btn; }
  else return kHidUsageNotFound;
  u32 want = *len, gave = 0;
  for (u8 i = 0; i < n; ++i) {
    const hid_btn_cap& c = caps[i];
    if (link != 0 && c.link_collection != link) continue;
    for (u16 u = c.usage_min; u <= c.usage_max; ++u) {
      u32 bit = c.bit_pos + (u - c.usage_min);
      if (hid_read_bits((const u8*)report, bit, 1)) {
        if (gave < want) {
          usage_and_page* e = &((usage_and_page*)list)[gave];
          e->usage = u; e->usage_page = c.usage_page;
        }
        ++gave;
      }
    }
  }
  const hid_val_cap* vcaps = type == 0 ? p->in_val : p->out_val;
  u8 nv = type == 0 ? p->n_in_val : p->n_out_val;
  for (u8 i = 0; i < nv; ++i) {
    const hid_val_cap& c = vcaps[i];
    if (!c.is_array) continue;
    if (link != 0 && c.link_collection != link) continue;
    for (u16 e = 0; e < c.report_count; ++e) {
      u16 u = (u16)hid_read_bits((const u8*)report,
                                 c.bit_pos + e * c.bit_size, c.bit_size);
      if (u && u >= c.usage_min && u <= c.usage_max) {
        if (gave < want) {
          usage_and_page* e2 = &((usage_and_page*)list)[gave];
          e2->usage = u; e2->usage_page = c.usage_page;
        }
        ++gave;
      }
    }
  }
  *len = gave < want ? gave : want;
  return gave > want ? kHidBufferTooSmall : kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_GetUsageValue(int type, u16 page, u16 link, u16 usage, u32* val,
                                        void* preparsed, const char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !val || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  u32 elem = 0;
  const hid_val_cap* c = hid_find_value_cap(p, type, page, usage, link, &elem);
  if (!c) return kHidUsageNotFound;
  if (c->is_array) return kHidIsValueArray;
  u32 raw = hid_read_bits((const u8*)report, c->bit_pos + elem * c->bit_size, c->bit_size);
  *val = (u32)hid_sign_extend(raw, c->bit_size);
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_GetScaledUsageValue(int type, u16 page, u16 link, u16 usage, i32* val,
                                              void* preparsed, const char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !val || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  u32 elem = 0;
  const hid_val_cap* c = hid_find_value_cap(p, type, page, usage, link, &elem);
  if (!c) return kHidUsageNotFound;
  if (c->is_array) return kHidIsValueArray;
  u32 raw = hid_read_bits((const u8*)report, c->bit_pos + elem * c->bit_size, c->bit_size);
  i32 logical = hid_sign_extend(raw, c->bit_size);
  // Scale logical -> physical. When the ranges are equal (or degenerate),
  // the physical value is the logical value.
  i32 lmin = c->logical_min, lmax = c->logical_max;
  i32 pmin = c->physical_min, pmax = c->physical_max;
  if (lmax == lmin || (pmax - pmin) == (lmax - lmin)) { *val = logical; return kHidOk; }
  if (pmax == pmin) return kHidNotImplemented;  // bad log/phy values
  i64 scaled = (i64)(logical - lmin) * (pmax - pmin) / (lmax - lmin) + pmin;
  *val = (i32)scaled;
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_GetUsageValueArray(int type, u16 page, u16 link, u16 usage,
                                             void* buffer, u16 buffer_byte_len,
                                             void* preparsed, const char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !buffer || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  u32 elem = 0;
  const hid_val_cap* c = hid_find_value_cap(p, type, page, usage, link, &elem);
  if (!c) return kHidUsageNotFound;
  if (!c->is_array) return kHidNotValueArray;
  u32 need = (u32)c->report_count * c->bit_size / 8;
  if (buffer_byte_len < need) return kHidBufferTooSmall;
  for (u32 i = 0; i < c->report_count; ++i) {
    u32 raw = hid_read_bits((const u8*)report, c->bit_pos + i * c->bit_size, c->bit_size);
    u32 bytes = c->bit_size / 8;
    for (u32 b = 0; b < bytes; ++b) ((u8*)buffer)[i * bytes + b] = (u8)(raw >> (8 * b));
  }
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_MaxUsageListLength(int type, u16 page, void* preparsed) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p)) return 0;
  if (type < 0 || type > 2) return 0;
  const hid_btn_cap* caps = nullptr; u8 n = 0;
  if (type == 0) { caps = p->in_btn; n = p->n_in_btn; }
  else if (type == 1) { caps = p->out_btn; n = p->n_out_btn; }
  else return 0;
  u32 total = 0;
  for (u8 i = 0; i < n; ++i)
    if (caps[i].usage_page == page) total += (u32)(caps[i].usage_max - caps[i].usage_min + 1);
  const hid_val_cap* vcaps = type == 0 ? p->in_val : p->out_val;
  u8 nv = type == 0 ? p->n_in_val : p->n_out_val;
  for (u8 i = 0; i < nv; ++i)
    if (vcaps[i].is_array && vcaps[i].usage_page == page)
      total += vcaps[i].report_count;
  return total;
}
u32 TRT_GUEST_ABI trt_HidP_GetData(int type, void* data_list, u32* data_len,
                                  void* preparsed, const char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !data_list || !data_len || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  u32 want = *data_len, gave = 0;
  const hid_btn_cap* bcaps = nullptr; const hid_val_cap* vcaps = nullptr;
  u8 nb = 0, nv = 0;
  if (type == 0) { bcaps = p->in_btn; vcaps = p->in_val; nb = p->n_in_btn; nv = p->n_in_val; }
  else if (type == 1) { bcaps = p->out_btn; vcaps = p->out_val; nb = p->n_out_btn; nv = p->n_out_val; }
  else return kHidOk;
  auto put = [&](u16 data_index, u32 raw, bool on) {
    if (gave < want) {
      hidp_data* d = &((hidp_data*)data_list)[gave];
      d->data_index = data_index;
      d->reserved = 0;
      d->v.raw_value = raw;
      (void)on;
    }
    ++gave;
  };
  for (u8 i = 0; i < nb; ++i) {
    const hid_btn_cap& c = bcaps[i];
    for (u16 u = c.usage_min; u <= c.usage_max; ++u) {
      u32 bit = c.bit_pos + (u - c.usage_min);
      if (hid_read_bits((const u8*)report, bit, 1))
        put((u16)(c.data_index + (u - c.usage_min)), 1, true);
    }
  }
  for (u8 i = 0; i < nv; ++i) {
    const hid_val_cap& c = vcaps[i];
    for (u16 e = 0; e < c.report_count; ++e) {
      u32 raw = hid_read_bits((const u8*)report, c.bit_pos + e * c.bit_size, c.bit_size);
      put((u16)(c.data_index + e), (u32)hid_sign_extend(raw, c.bit_size), false);
    }
  }
  *data_len = gave < want ? gave : want;
  return gave > want ? kHidBufferTooSmall : kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_MaxDataListLength(int type, void* preparsed) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p)) return 0;
  if (type < 0 || type > 2) return 0;
  return hid_data_count(p, type);
}
u32 TRT_GUEST_ABI trt_HidP_InitializeReportForID(int type, u8 report_id, void* preparsed,
                                                char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  u16 need = 0;
  if (type == 0) need = p->input_len;
  else if (type == 1) need = p->output_len;
  else need = p->feature_len;
  if (rlen < need) return kHidInvalidReportLength;
  if (report_id != 0) return kHidIncompatibleReportId;  // no report IDs here
  memset(report, 0, need);
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_SetUsages(int type, u16 page, u16 link, u16* list, u32* len,
                                    void* preparsed, char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !list || !len || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  // Clear all buttons on this page/link first, then set the listed ones.
  const hid_btn_cap* caps = nullptr; u8 n = 0;
  if (type == 0) { caps = p->in_btn; n = p->n_in_btn; }
  else if (type == 1) { caps = p->out_btn; n = p->n_out_btn; }
  else return kHidUsageNotFound;
  for (u8 i = 0; i < n; ++i) {
    const hid_btn_cap& c = caps[i];
    if (c.usage_page != page) continue;
    if (link != 0 && c.link_collection != link) continue;
    for (u16 u = c.usage_min; u <= c.usage_max; ++u)
      hid_write_bits((u8*)report, c.bit_pos + (u - c.usage_min), 1, 0);
  }
  const hid_val_cap* vcaps = type == 0 ? p->in_val : p->out_val;
  u8 nv = type == 0 ? p->n_in_val : p->n_out_val;
  for (u8 i = 0; i < nv; ++i) {
    const hid_val_cap& c = vcaps[i];
    if (!c.is_array || c.usage_page != page) continue;
    if (link != 0 && c.link_collection != link) continue;
    for (u16 e = 0; e < c.report_count; ++e)
      hid_write_bits((u8*)report, c.bit_pos + e * c.bit_size, c.bit_size, 0);
  }
  for (u32 i = 0; i < *len; ++i) {
    const hid_btn_cap* c = hid_find_button_cap(p, type, page, list[i], link);
    if (c) {
      hid_write_bits((u8*)report, c->bit_pos + (list[i] - c->usage_min), 1, 1);
      continue;
    }
    bool placed = false, known = false;
    for (u8 j = 0; j < nv && !placed; ++j) {
      const hid_val_cap& a = vcaps[j];
      if (!a.is_array || a.usage_page != page) continue;
      if (link != 0 && a.link_collection != link) continue;
      if (list[i] < a.usage_min || list[i] > a.usage_max) continue;
      known = true;
      for (u16 e = 0; e < a.report_count; ++e) {
        if (!hid_read_bits((const u8*)report, a.bit_pos + e * a.bit_size,
                           a.bit_size)) {
          hid_write_bits((u8*)report, a.bit_pos + e * a.bit_size,
                         a.bit_size, list[i]);
          placed = true;
          break;
        }
      }
    }
    if (!known) return kHidUsageNotFound;
    if (!placed) return kHidBufferTooSmall;
  }
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_UnsetUsages(int type, u16 page, u16 link, u16* list, u32* len,
                                      void* preparsed, char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !list || !len || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  const hid_val_cap* vcaps = type == 0 ? p->in_val : p->out_val;
  u8 nv = type == 0 ? p->n_in_val : p->n_out_val;
  for (u32 i = 0; i < *len; ++i) {
    const hid_btn_cap* c = hid_find_button_cap(p, type, page, list[i], link);
    if (c) {
      hid_write_bits((u8*)report, c->bit_pos + (list[i] - c->usage_min), 1, 0);
      continue;
    }
    bool known = false;
    for (u8 j = 0; j < nv; ++j) {
      const hid_val_cap& a = vcaps[j];
      if (!a.is_array || a.usage_page != page) continue;
      if (link != 0 && a.link_collection != link) continue;
      if (list[i] < a.usage_min || list[i] > a.usage_max) continue;
      known = true;
      for (u16 e = 0; e < a.report_count; ++e)
        if (hid_read_bits((const u8*)report, a.bit_pos + e * a.bit_size,
                          a.bit_size) == list[i])
          hid_write_bits((u8*)report, a.bit_pos + e * a.bit_size,
                         a.bit_size, 0);
    }
    if (!known) return kHidUsageNotFound;
  }
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_SetUsageValue(int type, u16 page, u16 link, u16 usage, u32 val,
                                        void* preparsed, char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  u32 elem = 0;
  const hid_val_cap* c = hid_find_value_cap(p, type, page, usage, link, &elem);
  if (!c) return kHidUsageNotFound;
  if (c->is_array) return kHidIsValueArray;
  i32 sval = (i32)val;
  if (sval < c->logical_min || sval > c->logical_max) return kHidValueOutOfRange;
  hid_write_bits((u8*)report, c->bit_pos + elem * c->bit_size, c->bit_size, val);
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_SetScaledUsageValue(int type, u16 page, u16 link, u16 usage, i32 val,
                                              void* preparsed, char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  u32 elem = 0;
  const hid_val_cap* c = hid_find_value_cap(p, type, page, usage, link, &elem);
  if (!c) return kHidUsageNotFound;
  if (c->is_array) return kHidIsValueArray;
  i32 lmin = c->logical_min, lmax = c->logical_max;
  i32 pmin = c->physical_min, pmax = c->physical_max;
  i32 logical = val;
  if (pmax != pmin && (pmax - pmin) != (lmax - lmin)) {
    if (val < pmin || val > pmax) return kHidValueOutOfRange;
    logical = (i32)((i64)(val - pmin) * (lmax - lmin) / (pmax - pmin) + lmin);
  }
  if (logical < lmin || logical > lmax) return kHidValueOutOfRange;
  hid_write_bits((u8*)report, c->bit_pos + elem * c->bit_size, c->bit_size, (u32)logical);
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_SetUsageValueArray(int type, u16 page, u16 link, u16 usage,
                                             void* usage_value, u16 byte_len,
                                             void* preparsed, char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !usage_value || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  u32 elem = 0;
  const hid_val_cap* c = hid_find_value_cap(p, type, page, usage, link, &elem);
  if (!c) return kHidUsageNotFound;
  if (!c->is_array) return kHidNotValueArray;
  u32 need = (u32)c->report_count * c->bit_size / 8;
  if (byte_len < need) return kHidBufferTooSmall;
  for (u32 i = 0; i < c->report_count; ++i) {
    u32 bytes = c->bit_size / 8, raw = 0;
    for (u32 b = 0; b < bytes; ++b) raw |= (u32)((const u8*)usage_value)[i * bytes + b] << (8 * b);
    hid_write_bits((u8*)report, c->bit_pos + i * c->bit_size, c->bit_size, raw);
  }
  return kHidOk;
}
u32 TRT_GUEST_ABI trt_HidP_SetData(int type, void* data_list, u32* data_len,
                                  void* preparsed, char* report, u32 rlen) {
  const hid_preparsed* p = (const hid_preparsed*)preparsed;
  if (!hid_preparsed_ok(p) || !data_list || !data_len || !report) return kHidInvalidPreparsed;
  if (type < 0 || type > 2) return kHidInvalidReportType;
  if (!hid_report_len_ok(p, type, rlen)) return kHidInvalidReportLength;
  for (u32 i = 0; i < *data_len; ++i) {
    const hidp_data* d = &((const hidp_data*)data_list)[i];
    bool done = false;
    const hid_btn_cap* bcaps = nullptr; const hid_val_cap* vcaps = nullptr;
    u8 nb = 0, nv = 0;
    if (type == 0) { bcaps = p->in_btn; vcaps = p->in_val; nb = p->n_in_btn; nv = p->n_in_val; }
    else if (type == 1) { bcaps = p->out_btn; vcaps = p->out_val; nb = p->n_out_btn; nv = p->n_out_val; }
    else return kHidDataIndexNotFound;
    for (u8 j = 0; j < nb && !done; ++j) {
      const hid_btn_cap& c = bcaps[j];
      u16 span = (u16)(c.usage_max - c.usage_min + 1);
      if (d->data_index >= c.data_index && d->data_index < c.data_index + span) {
        u32 bit = c.bit_pos + (d->data_index - c.data_index);
        hid_write_bits((u8*)report, bit, 1, d->v.on ? 1 : 0);
        done = true;
      }
    }
    for (u8 j = 0; j < nv && !done; ++j) {
      const hid_val_cap& c = vcaps[j];
      if (d->data_index >= c.data_index && d->data_index < c.data_index + c.report_count) {
        u16 e = (u16)(d->data_index - c.data_index);
        hid_write_bits((u8*)report, c.bit_pos + e * c.bit_size, c.bit_size, d->v.raw_value);
        done = true;
      }
    }
    if (!done) return kHidDataIndexNotFound;
  }
  return kHidOk;
}

// Wine stubs.
u32 TRT_GUEST_ABI trt_HidP_GetExtendedAttributes(int a, int b, void* c, void* d, u32* e) {
  (void)a; (void)b; (void)c; (void)d; (void)e; return 0;
}
u32 TRT_GUEST_ABI trt_HidP_UsageListDifference(void* a, void* b, void* c, void* d, u32 e) {
  (void)a; (void)b; (void)c; (void)d; (void)e; return 0;
}

// ---------------------------------------------------------------------------
// HidP_TranslateUsagesToI8042ScanCodes. Signature (hidpi.h):
//   (USAGE* usages, ULONG count, HIDP_KEYBOARD_DIRECTION dir,
//    HIDP_KEYBOARD_MODIFIER_STATE* mods, PHIDP_INSERT_SCANCODES insert, void* ctx)
// The callback receives the scan-code byte stream; we build it in a scratch
// buffer and hand it over in one call. Make = usage scan code; Break = the
// same code with 0x80 set (set-1 make/break), except the extended keys
// (0xE0-prefixed) which are emitted as E0 xx / E0 xx with break bit.
// ---------------------------------------------------------------------------
u16 hid_usage_to_scancode(u16 usage) {
  // Inverse of hid_scan_to_usage, extended to the full keyboard usage range.
  // Index = HID keyboard usage (0x00..0x6B); value = PS/2 set-1 scan code.
  static const u8 k_scan_for_usage[0x6C] = {
    0x00, 0x00, 0x00, 0x00, 0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23,
    0x17, 0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14,
    0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0A, 0x0B, 0x1C, 0x01, 0x0E, 0x0F, 0x39, 0x0C, 0x0D, 0x1A,
    0x1B, 0x2B, 0x2B, 0x27, 0x28, 0x29, 0x33, 0x34, 0x35, 0x3A, 0x3B, 0x3C,
    0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58, 0x47, 0x48,
    0x49, 0x4B, 0x4C, 0x4D, 0x4F, 0x50, 0x51, 0x52, 0x53, 0x35, 0x37, 0x4A,
    0x4E, 0x1C, 0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49, 0x52,
    0x53, 0x56, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  if (usage < 0x04 || usage > 0x6B) return 0;
  return k_scan_for_usage[usage];
}
bool hid_usage_is_extended(u16 usage) {
  // Usages whose PS/2 codes are E0-prefixed: arrows, Home/End, PageUp/
  // PageDown, Insert/Delete, keypad / and keypad Enter.
  switch (usage) {
    case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E:
    case 0x4F: case 0x50: case 0x51: case 0x52: case 0x54: case 0x58:
      return true;
    default: return false;
  }
}
typedef int (*hid_insert_scancodes_fn)(void* ctx, const char* codes, u32 len);
u32 TRT_GUEST_ABI trt_HidP_TranslateUsagesToI8042ScanCodes(u16* usages, u32 count, u32 key_action,
                                                          void* mods, void* insert_fn, void* ctx) {
  (void)mods;
  if (!usages || !insert_fn) return kHidInvalidPreparsed;
  char codes[512];
  u32 n = 0;
  for (u32 i = 0; i < count; ++i) {
    u16 usage = usages[i];
    u16 scan = hid_usage_to_scancode(usage);
    if (!scan) return kHidI8042TransUnknown;
    bool ext = hid_usage_is_extended(usage);
    bool brk = (key_action != 0);  // 0 = Make, 1 = Break
    if (ext) {
      if (n + 2 > sizeof(codes)) return kHidBufferTooSmall;
      codes[n++] = (char)0xE0;
      codes[n++] = (char)(brk ? (scan | 0x80) : scan);
    } else {
      if (n + 1 > sizeof(codes)) return kHidBufferTooSmall;
      codes[n++] = (char)(brk ? (scan | 0x80) : scan);
    }
  }
  auto fn = (hid_insert_scancodes_fn)insert_fn;
  if (!fn(ctx, codes, n)) return kHidNotImplemented;
  return kHidOk;
}

}  // namespace
namespace {

// ---------------------------------------------------------------------------
// setupapi.dll -- enumerate the synthesized HID devices.
// ---------------------------------------------------------------------------
constexpr int k_max_devinfo = 32;
constexpr u32 k_devinfo_tag = 0x53440000u;  // 'SD'
struct devinfo_set {
  bool used;
  guid_bytes class_guid;
  u32 flags;
  bool hid_only;  // class GUID was the HID GUID (or NULL = all classes)
  int last_iface_idx;  // device index from the last EnumDeviceInterfaces call
};
devinfo_set g_devsets[k_max_devinfo];

bool guid_is_hid(const void* g) {
  return g && memcmp(g, &kGuidHid, sizeof(kGuidHid)) == 0;
}
bool hid_enumerator_matches(const char* enumerator) {
  if (!enumerator || !enumerator[0]) return true;
  const char* want = "HID";
  for (int i = 0;; ++i) {
    char a = enumerator[i], b = want[i];
    if (a >= 'a' && a <= 'z') a = (char)(a - 32);
    if (a != b) return false;
    if (!a) return true;
  }
}
void* alloc_devset(const void* guid, u32 flags, const char* enumerator) {
  for (int i = 0; i < k_max_devinfo; ++i) {
    if (!g_devsets[i].used) {
      g_devsets[i].used = true;
      if (guid) memcpy(&g_devsets[i].class_guid, guid, sizeof(guid_bytes));
      else memset(&g_devsets[i].class_guid, 0, sizeof(guid_bytes));
      g_devsets[i].flags = flags;
      // DIGCF_ALLCLASSES (0x4) includes every class we have (HID) whatever
      // GUID was passed; a non-HID enumerator (USB/PCI/...) matches nothing.
      g_devsets[i].hid_only =
          (!guid || guid_is_hid(guid) || (flags & 0x4u)) &&
          hid_enumerator_matches(enumerator);
      g_devsets[i].last_iface_idx = -1;
      return (void*)(uintptr_t)(k_devinfo_tag | (u32)(i + 1));
    }
  }
  return (void*)(uintptr_t)-1;
}
devinfo_set* find_devset(void* h) {
  if (!h || h == (void*)(uintptr_t)-1) return nullptr;
  u32 v = (u32)(uintptr_t)h;
  if ((v & 0xFFFF0000u) != k_devinfo_tag) return nullptr;
  u32 idx = v & 0xFFFFu;
  if (idx == 0 || idx > (u32)k_max_devinfo) return nullptr;
  return g_devsets[idx - 1].used ? &g_devsets[idx - 1] : nullptr;
}

// Synthetic devinst: FNV-1a of the device instance ID (same scheme the old
// CM_Locate_DevNodeA used, so SetupDi and CM agree on the number).
u32 hid_fnv1a(const char* s) {
  u32 h = 2166136261u;
  for (const char* p = s; p && *p; ++p) { h ^= (u8)*p; h *= 16777619u; }
  return h ? h : 1u;
}
u32 hid_devinst_for(int idx) {
  char tmp[96];
  const hid_device& d = g_hid_devices[idx];
  snprintf(tmp, sizeof(tmp), "HID\\VID_%04X&PID_%04X\\6&%d&0&0000", d.vid, d.pid, idx);
  return hid_fnv1a(tmp);
}
int hid_idx_from_devinst(u32 devinst) {
  for (int i = 0; i < kHidDeviceCount; ++i)
    if (hid_devinst_for(i) == devinst) return i;
  return -1;
}
// nth present device in enumeration order (keyboard, mouse, connected pads).
int hid_nth_present(int n) {
  int seen = -1;
  for (int i = 0; i < kHidDeviceCount; ++i) {
    if (!hid_device_present(i)) continue;
    ++seen;
    if (seen == n) return i;
  }
  return -1;
}

struct sp_devinfo_data {  // 28 bytes
  u32 cb_size;
  guid_bytes class_guid;
  u32 dev_inst, reserved;
};
struct sp_device_interface_data {  // 32 bytes on 64-bit
  u32 cb_size;
  guid_bytes iface_class_guid;
  u32 flags;
  void* reserved;
};
static_assert(sizeof(sp_devinfo_data) == 28, "SP_DEVINFO_DATA is 28 bytes");
static_assert(sizeof(sp_device_interface_data) == 32, "SP_DEVICE_INTERFACE_DATA is 32 bytes");

void* TRT_GUEST_ABI trt_SetupDiCreateDeviceInfoList(const void* cls_guid, void* hwnd_parent) {
  (void)hwnd_parent;
  void* h = alloc_devset(cls_guid, 0, nullptr);
  if (h == (void*)(uintptr_t)-1) hid_set_error(87);
  return h;
}
void* TRT_GUEST_ABI trt_SetupDiGetClassDevsW(const void* cls_guid, const u16* enumerator,
                                             void* hwnd_parent, u32 flags) {
  (void)hwnd_parent;
  char enum_ascii[64];
  u32 ei = 0;
  if (enumerator)
    for (; enumerator[ei] && ei + 1 < sizeof(enum_ascii); ++ei)
      enum_ascii[ei] = (enumerator[ei] < 0x80) ? (char)enumerator[ei] : '?';
  enum_ascii[ei] = 0;
  void* h = alloc_devset(cls_guid, flags, enumerator ? enum_ascii : nullptr);
  if (h == (void*)(uintptr_t)-1) { hid_set_error(87); return h; }
  return h;
}
void* TRT_GUEST_ABI trt_SetupDiGetClassDevsA(const void* cls_guid, const char* enumerator,
                                             void* hwnd_parent, u32 flags) {
  (void)hwnd_parent;
  void* h = alloc_devset(cls_guid, flags, enumerator);
  if (h == (void*)(uintptr_t)-1) hid_set_error(87);
  return h;
}
int TRT_GUEST_ABI trt_SetupDiDestroyDeviceInfoList(void* dev_info) {
  devinfo_set* s = find_devset(dev_info);
  if (!s) { hid_set_error(6); return 0; }
  s->used = false;
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiEnumDeviceInfo(void* dev_info, u32 index, void* data_out) {
  devinfo_set* s = find_devset(dev_info);
  if (!s) { hid_set_error(6); return 0; }
  if (!data_out) { hid_set_error(87); return 0; }
  sp_devinfo_data* d = (sp_devinfo_data*)data_out;
  if (d->cb_size != sizeof(sp_devinfo_data)) { hid_set_error(87); return 0; }
  if (!s->hid_only) { hid_set_error(259); return 0; }
  int idx = hid_nth_present((int)index);
  if (idx < 0) { hid_set_error(259); return 0; }
  d->class_guid = kGuidHid;
  d->dev_inst = hid_devinst_for(idx);
  d->reserved = 0;
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiEnumDeviceInterfaces(void* dev_info, void* dev_data,
                                                 const void* iface_guid, u32 index,
                                                 void* iface_data_out) {
  devinfo_set* s = find_devset(dev_info);
  if (!s) { hid_set_error(6); return 0; }
  if (!iface_data_out) { hid_set_error(87); return 0; }
  sp_device_interface_data* d = (sp_device_interface_data*)iface_data_out;
  if (d->cb_size != sizeof(sp_device_interface_data) && d->cb_size != 28) {
    hid_set_error(87); return 0;
  }
  // If the caller asked for a specific interface class, it must be HID.
  if (iface_guid && !guid_is_hid(iface_guid)) { hid_set_error(259); return 0; }
  if (!s->hid_only) { hid_set_error(259); return 0; }
  // dev_data (optional) selects a device; otherwise index counts across
  // all present devices.
  int idx = -1;
  if (dev_data) {
    sp_devinfo_data* dd = (sp_devinfo_data*)dev_data;
    idx = hid_idx_from_devinst(dd->dev_inst);
    if (idx < 0 || !hid_device_present(idx) || index != 0) {
      hid_set_error(259);
      return 0;
    }
  } else {
    idx = hid_nth_present((int)index);
    if (idx < 0) { hid_set_error(259); return 0; }
  }
  d->iface_class_guid = kGuidHid;
  d->flags = 1;  // SPINT_ACTIVE: the interface is present and usable
  // Reserved is opaque to the caller; carry the device index so
  // GetDeviceInterfaceDetail resolves THIS interface even when the caller
  // enumerates several before asking for details (the old code resolved
  // via the last enumeration, and the A variant always used device 0).
  d->reserved = (void*)(uintptr_t)(idx + 1);
  s->last_iface_idx = idx;
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiGetDeviceInterfaceDetailW(void* dev_info, void* iface_data,
                                                       void* detail, u32 detail_size,
                                                       u32* required, void* dev_data) {
  devinfo_set* s = find_devset(dev_info);
  if (!s) { hid_set_error(6); return 0; }
  if (!iface_data) { hid_set_error(87); return 0; }
  // The iface_data we filled carries no device index; the caller enumerates
  // interfaces in order, so resolve via dev_data when given, else via the
  // last EnumDeviceInterfaces result on this set.
  int idx = -1;
  {
    uintptr_t r = (uintptr_t)((sp_device_interface_data*)iface_data)->reserved;
    if (r >= 1 && r <= (uintptr_t)kHidDeviceCount) idx = (int)r - 1;
  }
  if (idx < 0 && dev_data)
    idx = hid_idx_from_devinst(((sp_devinfo_data*)dev_data)->dev_inst);
  if (idx < 0) idx = s->last_iface_idx;
  if (idx < 0 || !hid_device_present(idx)) { hid_set_error(259); return 0; }
  u16 path[160];
  hid_device_path(idx, path, 160);
  u32 path_chars = 0;
  while (path[path_chars]) ++path_chars;
  // Wine: bytesNeeded = offsetof(DevicePath) + (len+1)*sizeof(WCHAR);
  // DevicePath sits at offset 4 (after cbSize).
  u32 need = 4 + (path_chars + 1) * 2;
  if (required) *required = need;
  if (!detail) {
    if (detail_size != 0) { hid_set_error(1784); return 0; }
    hid_set_error(122);
    return 0;
  }
  u32 cb_size = *(u32*)detail;
  if (cb_size < 6 || cb_size > 8) { hid_set_error(1784); return 0; }
  if (detail_size < need) { hid_set_error(122); return 0; }
  memcpy((u8*)detail + 4, path, (path_chars + 1) * 2);
  if (dev_data) {
    sp_devinfo_data* dd = (sp_devinfo_data*)dev_data;
    dd->class_guid = kGuidHid;
    dd->dev_inst = hid_devinst_for(idx);
    dd->reserved = 0;
  }
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiGetDeviceInterfaceDetailA(void* dev_info, void* iface_data,
                                                       void* detail, u32 detail_size,
                                                       u32* required, void* dev_data) {
  // Same layout, but the path is ANSI.
  devinfo_set* s = find_devset(dev_info);
  if (!s) { hid_set_error(6); return 0; }
  if (!iface_data) { hid_set_error(87); return 0; }
  int idx = -1;
  {
    uintptr_t r = (uintptr_t)((sp_device_interface_data*)iface_data)->reserved;
    if (r >= 1 && r <= (uintptr_t)kHidDeviceCount) idx = (int)r - 1;
  }
  if (idx < 0 && dev_data)
    idx = hid_idx_from_devinst(((sp_devinfo_data*)dev_data)->dev_inst);
  if (idx < 0) idx = s->last_iface_idx;
  if (idx < 0 || !hid_device_present(idx)) { hid_set_error(259); return 0; }
  u16 wpath[160];
  hid_device_path(idx, wpath, 160);
  u32 n = 0;
  while (wpath[n]) ++n;
  u32 need = 4 + n + 1;
  if (required) *required = need;
  if (!detail) {
    if (detail_size != 0) { hid_set_error(1784); return 0; }
    hid_set_error(122);
    return 0;
  }
  u32 cb_size = *(u32*)detail;
  if (cb_size < 5 || cb_size > 8) { hid_set_error(1784); return 0; }
  if (detail_size < need) { hid_set_error(122); return 0; }
  char* out = (char*)detail + 4;
  for (u32 i = 0; i <= n; ++i) out[i] = (char)(u8)wpath[i];
  if (dev_data) {
    sp_devinfo_data* dd = (sp_devinfo_data*)dev_data;
    dd->class_guid = kGuidHid;
    dd->dev_inst = hid_devinst_for(idx);
    dd->reserved = 0;
  }
  return 1;
}

// SPDRP_* property codes.
enum : u32 {
  kSpdrpDevicedesc = 0x00000000, kSpdrpHardwareid = 0x00000001,
  kSpdrpClass = 0x00000007, kSpdrpClassguid = 0x00000008,
  kSpdrpMfg = 0x0000000B, kSpdrpFriendlyname = 0x0000000C,
};
int hid_get_reg_property(int idx, u32 prop, u32* reg_type, u8* buf, u32 size, u32* required) {
  const hid_device& d = g_hid_devices[idx];
  char tmp[512];
  u32 type = 1;  // REG_SZ
  const char* val = nullptr;
  u32 val_len = 0;  // bytes incl. final NUL (multi: incl. both NULs)
  u32 dword_val = 0;
  bool is_dword = false;
  auto set_str = [&](const char* v) {
    val = v;
    val_len = (u32)strlen(v) + 1;
  };
  switch (prop) {
    case kSpdrpDevicedesc: set_str(d.product); break;
    case kSpdrpClass: set_str("HIDClass"); break;
    case kSpdrpClassguid: set_str("{4D1E55B2-F16F-11CF-88CB-001111000030}"); break;
    case kSpdrpMfg: set_str(d.manufacturer); break;
    case kSpdrpFriendlyname: set_str(d.product); break;
    case 22: set_str("HID"); break;  // SPDRP_ENUMERATOR_NAME
    case kSpdrpHardwareid: {
      type = 7;  // REG_MULTI_SZ: most specific first, as Windows reports
      const char* ig = hid_device_ig_suffix(d);
      int n = snprintf(tmp, sizeof(tmp),
                       "HID\\VID_%04X&PID_%04X%s&REV_%04X", d.vid, d.pid,
                       ig, d.version);
      n += 1 + snprintf(tmp + n + 1, sizeof(tmp) - (size_t)n - 1,
                        "HID\\VID_%04X&PID_%04X%s", d.vid, d.pid, ig);
      val = tmp;
      val_len = (u32)n + 2;  // last string NUL + list-terminating NUL
      break;
    }
    case 2: {  // SPDRP_COMPATIBLEIDS
      type = 7;
      const char* usage = (idx == kDevKeyboard) ? "0006"
                          : (idx == kDevMouse)  ? "0002" : "0005";
      const char* sys = (idx == kDevKeyboard) ? "HID_DEVICE_SYSTEM_KEYBOARD"
                        : (idx == kDevMouse)  ? "HID_DEVICE_SYSTEM_MOUSE"
                                              : "HID_DEVICE_SYSTEM_GAME";
      int n = snprintf(tmp, sizeof(tmp), "HID_DEVICE_UP:0001_U:%s", usage);
      n += 1 + snprintf(tmp + n + 1, sizeof(tmp) - (size_t)n - 1, "%s", sys);
      n += 1 + snprintf(tmp + n + 1, sizeof(tmp) - (size_t)n - 1, "HID_DEVICE");
      val = tmp;
      val_len = (u32)n + 2;
      break;
    }
    case 10:  // SPDRP_CONFIGFLAGS: no config flags set
    case 15:  // SPDRP_CAPABILITIES: no removable/ejectable claims
    case 34:  // SPDRP_INSTALL_STATE: 0 = installed
      type = 4;  // REG_DWORD
      is_dword = true;
      dword_val = 0;
      val_len = 4;
      break;
    default:
      if (reg_type) *reg_type = 0;
      if (required) *required = 0;
      hid_set_error(13);  // ERROR_INVALID_DATA: property not present
      return 0;
  }
  if (reg_type) *reg_type = type;
  if (required) *required = val_len;
  if (!buf || size < val_len) { hid_set_error(122); return 0; }
  if (is_dword) memcpy(buf, &dword_val, 4);
  else {
    memcpy(buf, val, val_len - 1);
    buf[val_len - 1] = 0;
  }
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiGetDeviceRegistryPropertyW(void* dev_info, void* dev_data, u32 prop,
                                                       u32* reg_type, u8* buf, u32 size,
                                                       u32* required) {
  devinfo_set* s = find_devset(dev_info);
  if (!s || !dev_data) { hid_set_error(6); return 0; }
  int idx = hid_idx_from_devinst(((sp_devinfo_data*)dev_data)->dev_inst);
  if (idx < 0) { hid_set_error(1168); return 0; }
  // Fetch the ANSI value, then widen it.
  u8 ansi[512];
  u32 rtype = 0, rneed = 0;
  int rc = hid_get_reg_property(idx, prop, &rtype, ansi, sizeof(ansi), &rneed);
  if (!rc) {
    if (reg_type) *reg_type = rtype;
    if (required) *required = (rtype == 4) ? rneed : rneed * 2;
    return 0;
  }
  if (reg_type) *reg_type = rtype;
  if (rtype == 4) {  // REG_DWORD: same 4 bytes in both variants
    if (required) *required = 4;
    if (!buf || size < 4) { hid_set_error(122); return 0; }
    memcpy(buf, ansi, 4);
    return 1;
  }
  u32 need = rneed * 2;
  if (required) *required = need;
  if (!buf || size < need) { hid_set_error(122); return 0; }
  u16* out = (u16*)buf;
  u32 i = 0;
  for (; i < rneed; ++i) out[i] = (u16)ansi[i];
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiGetDeviceRegistryPropertyA(void* dev_info, void* dev_data, u32 prop,
                                                       u32* reg_type, u8* buf, u32 size,
                                                       u32* required) {
  devinfo_set* s = find_devset(dev_info);
  if (!s || !dev_data) { hid_set_error(6); return 0; }
  int idx = hid_idx_from_devinst(((sp_devinfo_data*)dev_data)->dev_inst);
  if (idx < 0) { hid_set_error(1168); return 0; }
  return hid_get_reg_property(idx, prop, reg_type, buf, size, required);
}
int TRT_GUEST_ABI trt_SetupDiGetDeviceInstanceIdW(void* dev_info, void* dev_data, u16* id_out,
                                                 u32 size, u32* required) {
  devinfo_set* s = find_devset(dev_info);
  if (!s || !dev_data) { hid_set_error(6); return 0; }
  int idx = hid_idx_from_devinst(((sp_devinfo_data*)dev_data)->dev_inst);
  if (idx < 0) { hid_set_error(1168); return 0; }
  u16 id[96];
  hid_device_id(idx, id, 96);
  u32 n = 0;
  while (id[n]) ++n;
  u32 need = n + 1;
  if (required) *required = need;
  if (!id_out || size < need) { hid_set_error(122); return 0; }
  memcpy(id_out, id, need * 2);
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiGetDeviceInstanceIdA(void* dev_info, void* dev_data, char* id_out,
                                                 u32 size, u32* required) {
  devinfo_set* s = find_devset(dev_info);
  if (!s || !dev_data) { hid_set_error(6); return 0; }
  int idx = hid_idx_from_devinst(((sp_devinfo_data*)dev_data)->dev_inst);
  if (idx < 0) { hid_set_error(1168); return 0; }
  u16 wid[96];
  hid_device_id(idx, wid, 96);
  u32 n = 0;
  while (wid[n]) ++n;
  u32 need = n + 1;
  if (required) *required = need;
  if (!id_out || size < need) { hid_set_error(122); return 0; }
  for (u32 i = 0; i < need; ++i) id_out[i] = (char)(u8)wid[i];
  return 1;
}
void* TRT_GUEST_ABI trt_SetupDiOpenDevRegKey(void* dev_info, void* dev_data,
                                            u32 scope, u32 hw_profile,
                                            u32 key_type, u32 sam) {
  (void)dev_info; (void)dev_data; (void)scope; (void)hw_profile;
  (void)key_type; (void)sam;
  hid_set_error(1168);
  return (void*)(uintptr_t)-1;
}

// ---- CFGMGR32-style device-node queries (imported by SDL3 via SETUPAPI) ----
// R10: present-devices-only tree (see the R10 block below). Locating an ID
// that is not a present device (or the root) fails CR_NO_SUCH_DEVNODE; the
// old bridge synthesized a devinst for any string and a TRT\DEVINST ID for
// any number, inventing hardware that is not there.
i32 hid_cm_locate_ascii(u32* devinst, const char* device_id);
i32 TRT_GUEST_ABI hid_CM_Locate_DevNodeA(u32* devinst, const char* device_id, u32 /*flags*/) {
  return hid_cm_locate_ascii(devinst, device_id);
}
i32 TRT_GUEST_ABI hid_CM_Locate_DevNodeW(u32* devinst, const u16* device_id, u32 /*flags*/) {
  if (!devinst || !device_id || !device_id[0]) return 0x05;  // CR_INVALID_DEVINST
  char ascii[256];
  size_t i = 0;
  for (; device_id[i] && i + 1 < sizeof(ascii); ++i)
    ascii[i] = (device_id[i] < 0x80) ? (char)device_id[i] : '?';
  ascii[i] = 0;
  return hid_cm_locate_ascii(devinst, ascii);
}
// Run 418 (Door Kickers 2): CM_Open_DevNode_Key -- this bridge has no
// per-devnode registry key to hand out, so answer CR_NO_REGISTRY_HANDLE
// with the out handle nulled instead of inventing a key.
i32 TRT_GUEST_ABI hid_CM_Open_DevNode_Key(u32 /*devinst*/, u32 /*sam*/,
                                          u32 /*profile*/,
                                          u32 /*disposition*/, void** phk,
                                          u32 flags) {
  if (!phk) return 0x03;  // CR_INVALID_POINTER
  *phk = nullptr;
  if (flags & ~0x301u) return 0x04;  // CR_INVALID_FLAG
  return 0x1B;  // CR_NO_REGISTRY_HANDLE
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_IDA(u32 devinst, char* buf, u32 buf_len, u32 flags);
i32 TRT_GUEST_ABI hid_CM_Get_Device_IDW(u32 devinst, u16* buf, u32 buf_len, u32 flags) {
  if (!buf || buf_len == 0) return 0x03;  // CR_INVALID_POINTER
  char tmp[128];
  i32 cr = hid_CM_Get_Device_IDA(devinst, tmp, sizeof(tmp), flags);
  if (cr != 0) return cr;
  size_t len = strlen(tmp);
  if (len + 1 > buf_len) return 0x1A;  // CR_BUFFER_SMALL
  for (size_t i = 0; i <= len; ++i) buf[i] = (u16)(u8)tmp[i];
  return 0;  // CR_SUCCESS
}
i32 TRT_GUEST_ABI hid_CM_Get_Parent(u32* parent_devinst, u32 devinst, u32 flags);
i32 TRT_GUEST_ABI hid_CM_Get_Device_IDA(u32 devinst, char* buf, u32 buf_len, u32 /*flags*/) {
  if (!buf || buf_len == 0) return 0x03;  // CR_INVALID_POINTER
  char id[128];
  if (devinst == hid_fnv1a("HTREE\\ROOT\\0")) {
    snprintf(id, sizeof(id), "HTREE\\ROOT\\0");
  } else {
    int idx = hid_idx_from_devinst(devinst);
    if (idx < 0 || !hid_device_present(idx)) return 0x05;  // CR_INVALID_DEVINST
    u16 wid[96];
    hid_device_id(idx, wid, 96);
    int i = 0;
    for (; wid[i] && i < 120; ++i) id[i] = (char)(u8)wid[i];
    id[i] = 0;
  }
  if (strlen(id) + 1 > buf_len) return 0x1A;  // CR_BUFFER_SMALL
  memcpy(buf, id, strlen(id) + 1);
  return 0;  // CR_SUCCESS
}
// CM_MapCrToWin32Err mapping verified against Wine's
// dlls/cfgmgr32/tests/cfgmgr32.c test_CM_MapCrToWin32Err.
u32 TRT_GUEST_ABI hid_CM_MapCrToWin32Err(u32 cr, u32 def) {
  switch (cr) {
    case 0x00: return 0;
    case 0x02: return 8;
    case 0x03: return 1784;
    case 0x04: return 1004;
    case 0x05: return 13;
    case 0x0D: return 1168;
    case 0x10: return 183;
    case 0x1A: return 122;
    case 0x1C: return 6;
    case 0x1D: return 1015;
    case 0x24: return 2;
    case 0x25: return 1168;
    default: return def;
  }
}


// ---------------------------------------------------------------------------
// R10 slice 1 (2026-12-22): cfgmgr32 device-tree honesty + DEVPKEY properties
// + SetupAPI INF parsing subset.
//
// Device tree model (truthful, present devices only): a root devnode
// HTREE\ROOT\0 whose children are exactly the present HID devices
// (keyboard, mouse, connected pads). No other devnode exists: locating an
// unknown instance ID fails CR_NO_SUCH_DEVNODE, an unknown devinst fails
// CR_INVALID_DEVINST -- the old bridge invented a devinst for ANY ID string
// and a TRT\DEVINST_%08x ID for any number, which made absent hardware look
// present. Disconnected pads are not phantom/phantom-locatable either: we
// keep no install history, so CM_LOCATE_DEVNODE_PHANTOM sees the same
// present-only set.
// ---------------------------------------------------------------------------
constexpr u32 kCrSuccess = 0x00, kCrInvalidPointer = 0x03,
              kCrInvalidDevinst = 0x05, kCrNoSuchDevnode = 0x0D,
              kCrBufferSmall = 0x1A, kCrNoSuchValue = 0x25;
u32 hid_root_devinst() { return hid_fnv1a("HTREE\\ROOT\\0"); }
bool hid_is_root(u32 dn) { return dn == hid_root_devinst(); }
// Present-device index for a devinst, -1 unknown/not present, -2 root.
int hid_present_idx_from_devinst(u32 dn) {
  if (hid_is_root(dn)) return -2;
  int idx = hid_idx_from_devinst(dn);
  if (idx < 0 || !hid_device_present(idx)) return -1;
  return idx;
}
bool hid_ascii_eq_ci(const char* a, const char* b) {
  for (;; ++a, ++b) {
    char x = *a, y = *b;
    if (x >= 'a' && x <= 'z') x = (char)(x - 32);
    if (y >= 'a' && y <= 'z') y = (char)(y - 32);
    if (x != y) return false;
    if (!x) return true;
  }
}
void hid_device_id_ascii(int idx, char* out, u32 cap) {
  u16 wid[96];
  hid_device_id(idx, wid, 96);
  u32 i = 0;
  for (; wid[i] && i + 1 < cap; ++i) out[i] = (char)(u8)wid[i];
  out[i] = 0;
}
i32 hid_cm_locate_ascii(u32* devinst, const char* device_id) {
  if (!devinst || !device_id || !device_id[0]) return (i32)kCrInvalidDevinst;
  if (hid_ascii_eq_ci(device_id, "HTREE\\ROOT\\0")) {
    *devinst = hid_root_devinst();
    return (i32)kCrSuccess;
  }
  for (int i = 0; i < kHidDeviceCount; ++i) {
    if (!hid_device_present(i)) continue;
    char id[96];
    hid_device_id_ascii(i, id, sizeof(id));
    if (hid_ascii_eq_ci(device_id, id)) {
      *devinst = hid_devinst_for(i);
      return (i32)kCrSuccess;
    }
  }
  return (i32)kCrNoSuchDevnode;
}


i32 TRT_GUEST_ABI hid_CM_Get_Parent(u32* parent_devinst, u32 devinst, u32 flags) {
  (void)flags;
  if (!parent_devinst) return (i32)kCrInvalidPointer;
  int idx = hid_present_idx_from_devinst(devinst);
  if (idx == -1) return (i32)kCrInvalidDevinst;
  if (idx == -2) return (i32)kCrNoSuchDevnode;  // root has no parent
  *parent_devinst = hid_root_devinst();
  return (i32)kCrSuccess;
}

i32 TRT_GUEST_ABI hid_CM_Get_DevNode_Status(u32* status, u32* problem,
                                            u32 dn, u32 flags) {
  (void)flags;
  if (!status || !problem) return (i32)kCrInvalidPointer;
  int idx = hid_present_idx_from_devinst(dn);
  if (idx == -1) return (i32)kCrInvalidDevinst;
  // DN_ROOT_ENUMERATED=0x1, DN_DRIVER_LOADED=0x2, DN_ENUM_LOADED=0x4,
  // DN_STARTED=0x8. No DN_HAS_PROBLEM: problem number is 0.
  *status = (idx == -2) ? (0x1u | 0x8u) : (0x2u | 0x4u | 0x8u);
  *problem = 0;
  return (i32)kCrSuccess;
}
i32 TRT_GUEST_ABI hid_CM_Get_Child(u32* child, u32 dn, u32 flags) {
  (void)flags;
  if (!child) return (i32)kCrInvalidPointer;
  int idx = hid_present_idx_from_devinst(dn);
  if (idx == -1) return (i32)kCrInvalidDevinst;
  if (idx != -2) return (i32)kCrNoSuchDevnode;  // HID devices have no children
  int first = hid_nth_present(0);
  if (first < 0) return (i32)kCrNoSuchDevnode;
  *child = hid_devinst_for(first);
  return (i32)kCrSuccess;
}
i32 TRT_GUEST_ABI hid_CM_Get_Sibling(u32* sibling, u32 dn, u32 flags) {
  (void)flags;
  if (!sibling) return (i32)kCrInvalidPointer;
  int idx = hid_present_idx_from_devinst(dn);
  if (idx < 0) return (i32)(idx == -2 ? kCrNoSuchDevnode : kCrInvalidDevinst);
  for (int i = idx + 1; i < kHidDeviceCount; ++i) {
    if (hid_device_present(i)) {
      *sibling = hid_devinst_for(i);
      return (i32)kCrSuccess;
    }
  }
  return (i32)kCrNoSuchDevnode;
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_ID_Size(u32* size, u32 dn, u32 flags) {
  (void)flags;
  if (!size) return (i32)kCrInvalidPointer;
  int idx = hid_present_idx_from_devinst(dn);
  if (idx == -1) return (i32)kCrInvalidDevinst;
  char id[96];
  if (idx == -2) snprintf(id, sizeof(id), "HTREE\\ROOT\\0");
  else hid_device_id_ascii(idx, id, sizeof(id));
  *size = (u32)strlen(id);  // characters, excluding the NUL (per docs)
  return (i32)kCrSuccess;
}

// CM_Get_Device_Interface_List{,_Size}{A,W}: multi-SZ of interface paths for
// the HID interface class over present devices. Other interface classes are
// an empty list (success, one NUL) -- no such interface exists here. An
// optional device instance ID filters to that one device; an ID that is not
// a present device yields the empty list, never an invented path.
int hid_iface_list_devices(const void* guid, const char* dev_id_ascii,
                           int* out_idx, int max_out) {
  if (!guid_is_hid(guid)) return 0;
  int n = 0;
  for (int i = 0; i < kHidDeviceCount && n < max_out; ++i) {
    if (!hid_device_present(i)) continue;
    if (dev_id_ascii && dev_id_ascii[0]) {
      char id[96];
      hid_device_id_ascii(i, id, sizeof(id));
      if (!hid_ascii_eq_ci(dev_id_ascii, id)) continue;
    }
    out_idx[n++] = i;
  }
  return n;
}
u32 hid_iface_list_chars(const int* idxs, int n) {
  u32 total = 1;  // terminating empty string
  for (int i = 0; i < n; ++i) {
    u16 path[160];
    hid_device_path(idxs[i], path, 160);
    u32 len = 0;
    while (path[len]) ++len;
    total += len + 1;
  }
  return total;
}
void hid_wide_to_ascii(const u16* in, char* out, u32 cap) {
  u32 i = 0;
  if (in) for (; in[i] && i + 1 < cap; ++i)
    out[i] = (in[i] < 0x80) ? (char)in[i] : '?';
  out[i] = 0;
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_Interface_List_SizeW(
    u32* out_len, const void* guid, const u16* dev_id, u32 flags) {
  (void)flags;  // PRESENT and ALL_DEVICES both see present-only (no phantoms)
  if (!out_len || !guid) return (i32)kCrInvalidPointer;
  char id[256];
  hid_wide_to_ascii(dev_id, id, sizeof(id));
  int idxs[kHidDeviceCount];
  int n = hid_iface_list_devices(guid, dev_id ? id : nullptr, idxs,
                                 kHidDeviceCount);
  *out_len = hid_iface_list_chars(idxs, n);
  return (i32)kCrSuccess;
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_Interface_List_SizeA(
    u32* out_len, const void* guid, const char* dev_id, u32 flags) {
  (void)flags;
  if (!out_len || !guid) return (i32)kCrInvalidPointer;
  int idxs[kHidDeviceCount];
  int n = hid_iface_list_devices(guid, dev_id, idxs, kHidDeviceCount);
  *out_len = hid_iface_list_chars(idxs, n);
  return (i32)kCrSuccess;
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_Interface_ListW(
    const void* guid, const u16* dev_id, u16* buf, u32 buf_len, u32 flags) {
  (void)flags;
  if (!guid) return (i32)kCrInvalidPointer;
  char id[256];
  hid_wide_to_ascii(dev_id, id, sizeof(id));
  int idxs[kHidDeviceCount];
  int n = hid_iface_list_devices(guid, dev_id ? id : nullptr, idxs,
                                 kHidDeviceCount);
  if (!buf || buf_len < hid_iface_list_chars(idxs, n))
    return (i32)kCrBufferSmall;
  u32 pos = 0;
  for (int i = 0; i < n; ++i) {
    u16 path[160];
    hid_device_path(idxs[i], path, 160);
    for (u32 j = 0; path[j]; ++j) buf[pos++] = path[j];
    buf[pos++] = 0;
  }
  buf[pos] = 0;
  return (i32)kCrSuccess;
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_Interface_ListA(
    const void* guid, const char* dev_id, char* buf, u32 buf_len, u32 flags) {
  (void)flags;
  if (!guid) return (i32)kCrInvalidPointer;
  int idxs[kHidDeviceCount];
  int n = hid_iface_list_devices(guid, dev_id, idxs, kHidDeviceCount);
  if (!buf || buf_len < hid_iface_list_chars(idxs, n))
    return (i32)kCrBufferSmall;
  u32 pos = 0;
  for (int i = 0; i < n; ++i) {
    u16 path[160];
    hid_device_path(idxs[i], path, 160);
    for (u32 j = 0; path[j]; ++j) buf[pos++] = (char)(u8)path[j];
    buf[pos++] = 0;
  }
  buf[pos] = 0;
  return (i32)kCrSuccess;
}

// DEVPKEY device properties: fmtid {a45c254e-df1c-4efd-8020-67d146a850e0},
// pid = SPDRP code + 2 (devpkey.h). DEVPROP types: STRING=0x12,
// STRING_LIST=0x2012 (STRING|LIST mod), UINT32=0x07, GUID=0x0D.
const guid_bytes kGuidDevpkeyDevice = {0xa45c254e, 0xdf1c, 0x4efd,
                                       {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8,
                                        0x50, 0xe0}};
struct devpropkey { guid_bytes fmtid; u32 pid; };
// Returns 1 ok, 0 unknown property, -1 buffer too small. Value is UTF-16
// (strings/multi) or 4-byte LE (uint32); *need is bytes required.
int hid_devprop_value(int idx, const devpropkey* key, u32* type_out,
                      u8* buf, u32 size, u32* need_out) {
  if (!key || memcmp(&key->fmtid, &kGuidDevpkeyDevice, sizeof(guid_bytes)))
    return 0;
  if (key->pid < 2) return 0;
  u32 spdrp = key->pid - 2;
  u8 ansi[512];
  u32 rtype = 0, rneed = 0;
  if (!hid_get_reg_property(idx, spdrp, &rtype, ansi, sizeof(ansi), &rneed))
    return 0;
  u32 dtype = (rtype == 7) ? 0x2012u : (rtype == 4) ? 0x07u : 0x12u;
  u32 need = (rtype == 4) ? 4u : rneed * 2u;
  if (type_out) *type_out = dtype;
  if (need_out) *need_out = need;
  if (!buf || size < need) return -1;
  if (rtype == 4) {
    memcpy(buf, ansi, 4);
  } else {
    u16* out = (u16*)buf;
    for (u32 i = 0; i < rneed; ++i) out[i] = (u16)ansi[i];
  }
  return 1;
}
i32 TRT_GUEST_ABI hid_CM_Get_DevNode_PropertyW(u32 dn, const void* key,
                                               u32* ptype, u8* buf,
                                               u32* buflen, u32 flags) {
  (void)flags;
  if (!key || !buflen) return (i32)kCrInvalidPointer;
  int idx = hid_present_idx_from_devinst(dn);
  if (idx < 0) return (i32)kCrInvalidDevinst;
  u32 need = 0;
  int rc = hid_devprop_value(idx, (const devpropkey*)key, ptype, buf,
                             *buflen, &need);
  if (rc == 0) { *buflen = 0; return (i32)kCrNoSuchValue; }
  *buflen = need;
  return (i32)(rc < 0 ? kCrBufferSmall : kCrSuccess);
}
// run401 (FieldOrders035 Godot, 0.2.71.0): cfgmgr32 notification +
// device-interface property surface named in telemetry os-fallback.
// CM_Get_Device_Interface_Property{W,A}: resolves the interface path to a
// present HID device (hid_dev_from_path) and answers DEVPKEY_Device_*
// properties through the same value table as CM_Get_DevNode_PropertyW.
// A path that is not one of our present interfaces is
// CR_NO_SUCH_DEVICE_INTERFACE (0x37); a known interface with an unknown
// key is CR_NO_SUCH_VALUE. Nothing is invented.
// CM_Register_Notification / CM_Unregister_Notification: validated handle
// registry. The runtime has no device arrival/removal, so a registered
// callback honestly never fires; unregistering a live handle succeeds,
// a stale/foreign handle fails CR_INVALID_POINTER.
constexpr u32 kCrNoSuchDeviceInterface = 0x37;
constexpr u32 kCrInvalidStructureSize = 0x3B;
i32 TRT_GUEST_ABI hid_CM_Get_Device_Interface_PropertyW(
    const u16* iface, const void* key, u32* ptype, u8* buf, u32* buflen,
    u32 flags) {
  (void)flags;
  if (!iface || !key || !buflen) return (i32)kCrInvalidPointer;
  int idx = hid_dev_from_path(iface);
  if (idx < 0 || !hid_device_present(idx)) {
    *buflen = 0;
    return (i32)kCrNoSuchDeviceInterface;
  }
  u32 need = 0;
  int rc = hid_devprop_value(idx, (const devpropkey*)key, ptype, buf,
                             *buflen, &need);
  if (rc == 0) { *buflen = 0; return (i32)kCrNoSuchValue; }
  *buflen = need;
  return (i32)(rc < 0 ? kCrBufferSmall : kCrSuccess);
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_Interface_PropertyA(
    const char* iface, const void* key, u32* ptype, u8* buf, u32* buflen,
    u32 flags) {
  if (!iface) return (i32)kCrInvalidPointer;
  u16 wide[256];
  u32 i = 0;
  for (; iface[i] && i + 1 < 256; ++i) wide[i] = (u16)(u8)iface[i];
  wide[i] = 0;
  return hid_CM_Get_Device_Interface_PropertyW(wide, key, ptype, buf,
                                               buflen, flags);
}
struct cm_notification {
  u32 magic;  // 'TRTN'
  void* callback;
  void* context;
  u32 filter_type;
};
constexpr u32 kCmNotifyMagic = 0x4E545254u;
cm_notification g_cm_notifications[64];
i32 TRT_GUEST_ABI hid_CM_Register_Notification(const void* filter,
                                               void* context,
                                               void* callback,
                                               void** out_handle) {
  if (!filter || !callback || !out_handle) return (i32)kCrInvalidPointer;
  const u32* f = (const u32*)filter;  // cbSize, Flags, FilterType, ...
  if (f[0] < 16) return (i32)kCrInvalidStructureSize;
  if (f[2] > 2) return (i32)kCrInvalidStructureSize;  // DEVICEINTERFACE/HANDLE/INSTANCE
  for (auto& n : g_cm_notifications) {
    if (n.magic == kCmNotifyMagic) continue;
    n.magic = kCmNotifyMagic;
    n.callback = callback;
    n.context = context;
    n.filter_type = f[2];
    *out_handle = &n;
    return (i32)kCrSuccess;
  }
  return (i32)0x02;  // CR_OUT_OF_MEMORY: registry full
}
i32 TRT_GUEST_ABI hid_CM_Unregister_Notification(void* handle) {
  if (!handle) return (i32)kCrInvalidPointer;
  for (auto& n : g_cm_notifications) {
    if (&n != (cm_notification*)handle) continue;
    if (n.magic != kCmNotifyMagic) return (i32)kCrInvalidPointer;
    n.magic = 0;
    n.callback = nullptr;
    n.context = nullptr;
    return (i32)kCrSuccess;
  }
  return (i32)kCrInvalidPointer;
}
int TRT_GUEST_ABI trt_SetupDiGetDevicePropertyW(void* dev_info, void* dev_data,
                                                const void* key, u32* ptype,
                                                u8* buf, u32 size,
                                                u32* required, u32 flags) {
  (void)flags;
  devinfo_set* s = find_devset(dev_info);
  if (!s || !dev_data || !key) { hid_set_error(6); return 0; }
  int idx = hid_idx_from_devinst(((sp_devinfo_data*)dev_data)->dev_inst);
  if (idx < 0 || !hid_device_present(idx)) { hid_set_error(1168); return 0; }
  u32 need = 0;
  int rc = hid_devprop_value(idx, (const devpropkey*)key, ptype, buf, size,
                             &need);
  if (rc == 0) { hid_set_error(1168); return 0; }  // ERROR_NOT_FOUND
  if (required) *required = need;
  if (rc < 0) { hid_set_error(122); return 0; }
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiGetDevicePropertyA(void* dev_info, void* dev_data,
                                                const void* key, u32* ptype,
                                                u8* buf, u32 size,
                                                u32* required, u32 flags) {
  // Property values are always UTF-16 in the unified model, even via the
  // A entry point (documented SetupDiGetDeviceProperty behaviour).
  return trt_SetupDiGetDevicePropertyW(dev_info, dev_data, key, ptype, buf,
                                       size, required, flags);
}
int TRT_GUEST_ABI trt_SetupDiOpenDeviceInterfaceW(void* dev_info,
                                                  const u16* path,
                                                  u32 open_flags,
                                                  void* iface_data_out) {
  // run416 (Spider-Man Remastered os-fallback): resolve a device-interface
  // path against the HID interfaces this bridge enumerates. Only a present
  // HID interface opens; an unknown path is ERROR_FILE_NOT_FOUND.
  (void)open_flags;
  devinfo_set* s = find_devset(dev_info);
  if (!s) { hid_set_error(6); return 0; }
  if (!path || !iface_data_out) { hid_set_error(87); return 0; }
  sp_device_interface_data* d = (sp_device_interface_data*)iface_data_out;
  if (d->cb_size != sizeof(sp_device_interface_data) && d->cb_size != 28) {
    hid_set_error(87); return 0;
  }
  int idx = hid_dev_from_path(path);
  if (!s->hid_only || idx < 0 || idx >= kHidDeviceCount ||
      !hid_device_present(idx)) {
    hid_set_error(2);  // ERROR_FILE_NOT_FOUND
    return 0;
  }
  d->iface_class_guid = kGuidHid;
  d->flags = 1;  // SPINT_ACTIVE
  d->reserved = (void*)(uintptr_t)(idx + 1);
  s->last_iface_idx = idx;
  return 1;
}
int TRT_GUEST_ABI trt_SetupDiGetDeviceInterfacePropertyW(
    void* dev_info, void* iface_data, const void* key, u32* ptype,
    u8* buf, u32 size, u32* required, u32 flags) {
  // run416: same property table as SetupDiGetDevicePropertyW, resolved to
  // the device carried by the SP_DEVICE_INTERFACE_DATA.
  (void)flags;
  devinfo_set* s = find_devset(dev_info);
  if (!s) { hid_set_error(6); return 0; }
  if (!iface_data || !key) { hid_set_error(87); return 0; }
  int idx = -1;
  {
    uintptr_t r = (uintptr_t)((sp_device_interface_data*)iface_data)->reserved;
    if (r >= 1 && r <= (uintptr_t)kHidDeviceCount) idx = (int)r - 1;
  }
  if (idx < 0) idx = s->last_iface_idx;
  if (idx < 0 || !hid_device_present(idx)) { hid_set_error(1168); return 0; }
  u32 need = 0;
  int rc = hid_devprop_value(idx, (const devpropkey*)key, ptype, buf, size,
                             &need);
  if (rc == 0) { hid_set_error(1168); return 0; }  // ERROR_NOT_FOUND
  if (required) *required = need;
  if (rc < 0) { hid_set_error(122); return 0; }  // ERROR_INSUFFICIENT_BUFFER
  return 1;
}

// ---------------------------------------------------------------------------
// SetupAPI INF parsing subset (real parser over the guest file).
// Sections, key = field,field lines, bare field lines, ';' comments outside
// quotes, quoted fields ("" = literal quote), '\' line continuation,
// %StringKey% substitution from [Strings] / [Strings.xxxx], ANSI/UTF-8 and
// UTF-16LE-BOM input. Field 0 is the key (empty for bare lines), fields
// 1..n are the values. Handles are heap objects tagged 'INF' in a registry
// so a stale/foreign handle fails instead of dereferencing guest memory.
// ---------------------------------------------------------------------------
struct inf_line {
  char* key;        // "" when the line has no '='
  char** fields;    // value fields (unquoted, trimmed)
  int n_fields;
};
struct inf_section {
  char* name;
  inf_line* lines;
  int n_lines, cap_lines;
};
struct inf_file {
  u32 magic;  // 'TRTI'
  inf_section* sections;
  int n_sections, cap_sections;
};
constexpr u32 kInfMagic = 0x49525454u;  // "TRTI"
inf_file* g_inf_files[32];

char* inf_strdup_range(const char* s, size_t n) {
  char* out = (char*)malloc(n + 1);
  if (!out) return nullptr;
  memcpy(out, s, n);
  out[n] = 0;
  return out;
}
char* inf_trim_dup(const char* s, size_t n) {
  while (n && (*s == ' ' || *s == '\t')) { ++s; --n; }
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
    --n;
  // Strip one pair of surrounding quotes, unescaping "" -> ".
  if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
    char* out = (char*)malloc(n + 1);
    if (!out) return nullptr;
    size_t w = 0;
    for (size_t i = 1; i + 1 < n; ++i) {
      out[w++] = s[i];
      if (s[i] == '"' && i + 2 < n && s[i + 1] == '"') ++i;
    }
    out[w] = 0;
    return out;
  }
  return inf_strdup_range(s, n);
}
inf_section* inf_get_section(inf_file* f, const char* name, size_t nlen) {
  for (int i = 0; i < f->n_sections; ++i) {
    if (strlen(f->sections[i].name) == nlen &&
        [&] {
          for (size_t j = 0; j < nlen; ++j) {
            char a = f->sections[i].name[j], b = name[j];
            if (a >= 'a' && a <= 'z') a = (char)(a - 32);
            if (b >= 'a' && b <= 'z') b = (char)(b - 32);
            if (a != b) return false;
          }
          return true;
        }())
      return &f->sections[i];
  }
  if (f->n_sections == f->cap_sections) {
    int cap = f->cap_sections ? f->cap_sections * 2 : 8;
    inf_section* ns = (inf_section*)realloc(f->sections,
                                            (size_t)cap * sizeof(inf_section));
    if (!ns) return nullptr;
    f->sections = ns;
    f->cap_sections = cap;
  }
  inf_section* s = &f->sections[f->n_sections++];
  memset(s, 0, sizeof(*s));
  s->name = inf_trim_dup(name, nlen);
  return s;
}
const inf_section* inf_find_section(const inf_file* f, const char* name) {
  if (!f || !name) return nullptr;
  for (int i = 0; i < f->n_sections; ++i)
    if (hid_ascii_eq_ci(f->sections[i].name, name)) return &f->sections[i];
  return nullptr;
}
// Split a value list on commas outside quotes; append fields to the line.
bool inf_parse_fields(inf_line* line, const char* s, size_t n) {
  int cap = 0;
  size_t start = 0;
  bool in_quote = false;
  for (size_t i = 0; i <= n; ++i) {
    if (i < n && s[i] == '"') {
      if (in_quote && i + 1 < n && s[i + 1] == '"') { ++i; continue; }
      in_quote = !in_quote;
      continue;
    }
    if (i == n || (s[i] == ',' && !in_quote)) {
      if (line->n_fields == cap) {
        cap = cap ? cap * 2 : 4;
        char** nf = (char**)realloc(line->fields, (size_t)cap * sizeof(char*));
        if (!nf) return false;
        line->fields = nf;
      }
      line->fields[line->n_fields++] = inf_trim_dup(s + start, i - start);
      start = i + 1;
    }
  }
  return true;
}
bool inf_parse(inf_file* f, char* text) {
  inf_section* cur = nullptr;
  char* p = text;
  while (*p) {
    char* eol = p;
    while (*eol && *eol != '\n') ++eol;
    size_t len = (size_t)(eol - p);
    // '\' continuation: join with the next physical line.
    char joined[8192];
    size_t jlen = 0;
    for (;;) {
      size_t take = len;
      bool cont = take && p[take - 1] == '\\' &&
                  !(take >= 2 && p[take - 2] == '\\');
      if (cont) --take;
      if (jlen + take >= sizeof(joined)) take = sizeof(joined) - 1 - jlen;
      memcpy(joined + jlen, p, take);
      jlen += take;
      p = *eol ? eol + 1 : eol;
      if (!cont || !*p) break;
      eol = p;
      while (*eol && *eol != '\n') ++eol;
      len = (size_t)(eol - p);
    }
    joined[jlen] = 0;
    // Strip ';' comment outside quotes.
    bool in_q = false;
    for (size_t i = 0; i < jlen; ++i) {
      if (joined[i] == '"') in_q = !in_q;
      else if (joined[i] == ';' && !in_q) { joined[i] = 0; jlen = i; break; }
    }
    // Trim.
    char* s = joined;
    while (*s == ' ' || *s == '\t' || *s == '\r') ++s;
    size_t slen = strlen(s);
    while (slen && (s[slen - 1] == ' ' || s[slen - 1] == '\t' ||
                    s[slen - 1] == '\r'))
      s[--slen] = 0;
    if (!slen) continue;
    if (s[0] == '[') {
      char* close = strchr(s, ']');
      if (!close) return false;
      cur = inf_get_section(f, s + 1, (size_t)(close - (s + 1)));
      if (!cur) return false;
      continue;
    }
    if (!cur) continue;  // lines before the first section are ignored
    if (cur->n_lines == cur->cap_lines) {
      int cap = cur->cap_lines ? cur->cap_lines * 2 : 16;
      inf_line* nl = (inf_line*)realloc(cur->lines,
                                        (size_t)cap * sizeof(inf_line));
      if (!nl) return false;
      cur->lines = nl;
      cur->cap_lines = cap;
    }
    inf_line* line = &cur->lines[cur->n_lines];
    memset(line, 0, sizeof(*line));
    // Find '=' outside quotes.
    char* eq = nullptr;
    in_q = false;
    for (size_t i = 0; i < slen; ++i) {
      if (s[i] == '"') in_q = !in_q;
      else if (s[i] == '=' && !in_q) { eq = s + i; break; }
    }
    if (eq) {
      line->key = inf_trim_dup(s, (size_t)(eq - s));
      if (!inf_parse_fields(line, eq + 1, slen - (size_t)(eq + 1 - s)))
        return false;
    } else {
      line->key = inf_strdup_range("", 0);
      if (!inf_parse_fields(line, s, slen)) return false;
    }
    ++cur->n_lines;
  }
  return f->n_sections > 0;
}
void inf_free(inf_file* f) {
  if (!f) return;
  for (int i = 0; i < f->n_sections; ++i) {
    inf_section* s = &f->sections[i];
    free(s->name);
    for (int j = 0; j < s->n_lines; ++j) {
      free(s->lines[j].key);
      for (int k = 0; k < s->lines[j].n_fields; ++k)
        free(s->lines[j].fields[k]);
      free(s->lines[j].fields);
    }
    free(s->lines);
  }
  free(f->sections);
  f->magic = 0;
  free(f);
}
inf_file* inf_from_handle(void* h) {
  if (!h || h == (void*)(uintptr_t)-1) return nullptr;
  for (int i = 0; i < 32; ++i)
    if (g_inf_files[i] == (inf_file*)h && g_inf_files[i]->magic == kInfMagic)
      return g_inf_files[i];
  return nullptr;
}
// %Key% substitution from [Strings] / [Strings.xxxx] (first match wins,
// language sections searched after the plain one is absent for that key).
const char* inf_string_lookup(const inf_file* f, const char* key) {
  const inf_section* plain = inf_find_section(f, "Strings");
  auto search = [&](const inf_section* s) -> const char* {
    if (!s) return nullptr;
    for (int i = 0; i < s->n_lines; ++i)
      if (hid_ascii_eq_ci(s->lines[i].key, key) && s->lines[i].n_fields > 0)
        return s->lines[i].fields[0];
    return nullptr;
  };
  if (const char* v = search(plain)) return v;
  for (int i = 0; i < f->n_sections; ++i) {
    const char* name = f->sections[i].name;
    if (strlen(name) > 8 && name[7] == '.') {
      char head[8];
      memcpy(head, name, 7);
      head[7] = 0;
      if (hid_ascii_eq_ci(head, "Strings"))
        if (const char* v = search(&f->sections[i])) return v;
    }
  }
  return nullptr;
}
void inf_expand(const inf_file* f, const char* in, char* out, u32 cap) {
  u32 w = 0;
  for (u32 i = 0; in[i] && w + 1 < cap;) {
    if (in[i] == '%') {
      const char* close = strchr(in + i + 1, '%');
      if (close && close > in + i + 1 && close - (in + i) < 128) {
        char key[128];
        size_t klen = (size_t)(close - (in + i + 1));
        memcpy(key, in + i + 1, klen);
        key[klen] = 0;
        if (const char* v = inf_string_lookup(f, key)) {
          for (u32 j = 0; v[j] && w + 1 < cap; ++j) out[w++] = v[j];
          i = (u32)(close - in) + 1;
          continue;
        }
      }
    }
    out[w++] = in[i++];
  }
  out[w] = 0;
}
struct inf_context {  // INFCONTEXT: 24 bytes on 64-bit
  void* inf;
  void* current_inf;
  u32 section;
  u32 line;
};
static_assert(sizeof(inf_context) == 24, "INFCONTEXT is 24 bytes");
bool inf_context_line(void* ctx_v, const inf_file** f_out,
                      const inf_section** s_out, const inf_line** l_out) {
  if (!ctx_v) return false;
  inf_context* c = (inf_context*)ctx_v;
  inf_file* f = inf_from_handle(c->inf);
  if (!f || c->section >= (u32)f->n_sections) return false;
  const inf_section* s = &f->sections[c->section];
  if (c->line >= (u32)s->n_lines) return false;
  *f_out = f;
  *s_out = s;
  *l_out = &s->lines[c->line];
  return true;
}
int inf_find_line(inf_file* f, const char* section, const char* key,
                  u32 start_line, void* ctx_out) {
  const inf_section* s = inf_find_section(f, section);
  if (!s) { hid_set_error(0x800F0100u); return 0; }  // SPAPI_E_SECTION_NOT_FOUND
  for (int i = (int)start_line; i < s->n_lines; ++i) {
    if (!key || hid_ascii_eq_ci(s->lines[i].key, key)) {
      inf_context* c = (inf_context*)ctx_out;
      c->inf = f;
      c->current_inf = f;
      c->section = (u32)(s - f->sections);
      c->line = (u32)i;
      return 1;
    }
  }
  hid_set_error(0x800F0102u);  // SPAPI_E_LINE_NOT_FOUND
  return 0;
}
void* inf_open_common(const u16* guest_path, u32* error_line) {
  if (error_line) *error_line = 0;
  if (!guest_path || !guest_path[0]) {
    hid_set_error(87);
    return (void*)(uintptr_t)-1;
  }
  char host[1024];
  FILE* fp = nullptr;
  if (trt_vfs_resolve_utf16(guest_path, host, sizeof(host)) == 0)
    fp = fopen(host, "rb");
  if (!fp) {
    // Literal-path fallback (host tests / already-host paths). On console a
    // guest path that does not resolve simply does not exist here either.
    char lit[1024];
    hid_wide_to_ascii(guest_path, lit, sizeof(lit));
    fp = fopen(lit, "rb");
  }
  if (!fp) {
    hid_set_error(2);  // ERROR_FILE_NOT_FOUND
    return (void*)(uintptr_t)-1;
  }
  size_t cap = 1 << 16, len = 0;
  char* data = (char*)malloc(cap);
  if (!data) { fclose(fp); hid_set_error(8); return (void*)(uintptr_t)-1; }
  for (;;) {
    if (len == cap) {
      if (cap >= (8u << 20)) break;  // 8 MiB ceiling, INFs are small
      cap *= 2;
      char* nd = (char*)realloc(data, cap);
      if (!nd) { free(data); fclose(fp); hid_set_error(8);
                 return (void*)(uintptr_t)-1; }
      data = nd;
    }
    size_t got = fread(data + len, 1, cap - len, fp);
    if (!got) break;
    len += got;
  }
  fclose(fp);
  // Normalize to NUL-terminated ANSI/UTF-8 text.
  char* text = nullptr;
  if (len >= 2 && (u8)data[0] == 0xFF && (u8)data[1] == 0xFE) {
    text = (char*)malloc(len / 2 + 1);
    if (text) {
      size_t w = 0;
      for (size_t i = 2; i + 1 < len; i += 2) {
        u16 ch = (u16)((u8)data[i] | ((u8)data[i + 1] << 8));
        text[w++] = (ch < 0x80) ? (char)ch : '?';
      }
      text[w] = 0;
    }
  } else {
    size_t off = (len >= 3 && (u8)data[0] == 0xEF && (u8)data[1] == 0xBB &&
                  (u8)data[2] == 0xBF) ? 3 : 0;
    text = inf_strdup_range(data + off, len - off);
  }
  free(data);
  if (!text) { hid_set_error(8); return (void*)(uintptr_t)-1; }
  inf_file* f = (inf_file*)calloc(1, sizeof(inf_file));
  if (!f) { free(text); hid_set_error(8); return (void*)(uintptr_t)-1; }
  f->magic = kInfMagic;
  bool ok = inf_parse(f, text);
  free(text);
  int slot = -1;
  for (int i = 0; i < 32; ++i)
    if (!g_inf_files[i]) { slot = i; break; }
  if (!ok || slot < 0) {
    inf_free(f);
    hid_set_error(ok ? 8u : 13u);  // ERROR_INVALID_DATA for a non-INF file
    return (void*)(uintptr_t)-1;
  }
  g_inf_files[slot] = f;
  return f;
}
void* TRT_GUEST_ABI trt_SetupOpenInfFileW(const u16* file, const u16* cls,
                                          u32 style, u32* error_line) {
  (void)cls; (void)style;  // INF_STYLE_* accepted; parsing is style-agnostic
  return inf_open_common(file, error_line);
}
void* TRT_GUEST_ABI trt_SetupOpenInfFileA(const char* file, const char* cls,
                                          u32 style, u32* error_line) {
  (void)cls; (void)style;
  if (!file) { hid_set_error(87); return (void*)(uintptr_t)-1; }
  u16 wide[1024];
  u32 i = 0;
  for (; file[i] && i + 1 < 1024; ++i) wide[i] = (u16)(u8)file[i];
  wide[i] = 0;
  return inf_open_common(wide, error_line);
}
void TRT_GUEST_ABI trt_SetupCloseInfFile(void* inf) {
  inf_file* f = inf_from_handle(inf);
  if (!f) return;
  for (int i = 0; i < 32; ++i)
    if (g_inf_files[i] == f) g_inf_files[i] = nullptr;
  inf_free(f);
}
int TRT_GUEST_ABI trt_SetupFindFirstLineW(void* inf, const u16* section,
                                          const u16* key, void* ctx) {
  inf_file* f = inf_from_handle(inf);
  if (!f || !section || !ctx) { hid_set_error(87); return 0; }
  char sec[256], k[256];
  hid_wide_to_ascii(section, sec, sizeof(sec));
  hid_wide_to_ascii(key, k, sizeof(k));
  return inf_find_line(f, sec, key ? k : nullptr, 0, ctx);
}
int TRT_GUEST_ABI trt_SetupFindFirstLineA(void* inf, const char* section,
                                          const char* key, void* ctx) {
  inf_file* f = inf_from_handle(inf);
  if (!f || !section || !ctx) { hid_set_error(87); return 0; }
  return inf_find_line(f, section, key, 0, ctx);
}
int TRT_GUEST_ABI trt_SetupFindNextLine(void* ctx_in, void* ctx_out) {
  const inf_file* f; const inf_section* s; const inf_line* l;
  if (!inf_context_line(ctx_in, &f, &s, &l) || !ctx_out) {
    hid_set_error(87);
    return 0;
  }
  inf_context* c = (inf_context*)ctx_in;
  if (c->line + 1 >= (u32)s->n_lines) {
    hid_set_error(0x800F0102u);
    return 0;
  }
  inf_context* o = (inf_context*)ctx_out;
  *o = *c;
  o->line = c->line + 1;
  return 1;
}
int TRT_GUEST_ABI trt_SetupFindNextMatchLineW(void* ctx_in, const u16* key,
                                              void* ctx_out) {
  const inf_file* f; const inf_section* s; const inf_line* l;
  if (!inf_context_line(ctx_in, &f, &s, &l) || !ctx_out || !key) {
    hid_set_error(87);
    return 0;
  }
  char k[256];
  hid_wide_to_ascii(key, k, sizeof(k));
  inf_context* c = (inf_context*)ctx_in;
  return inf_find_line((inf_file*)f, s->name, k, c->line + 1, ctx_out);
}
int TRT_GUEST_ABI trt_SetupFindNextMatchLineA(void* ctx_in, const char* key,
                                              void* ctx_out) {
  const inf_file* f; const inf_section* s; const inf_line* l;
  if (!inf_context_line(ctx_in, &f, &s, &l) || !ctx_out || !key) {
    hid_set_error(87);
    return 0;
  }
  inf_context* c = (inf_context*)ctx_in;
  return inf_find_line((inf_file*)f, s->name, key, c->line + 1, ctx_out);
}
i32 TRT_GUEST_ABI trt_SetupGetLineCountW(void* inf, const u16* section) {
  inf_file* f = inf_from_handle(inf);
  if (!f || !section) { hid_set_error(87); return -1; }
  char sec[256];
  hid_wide_to_ascii(section, sec, sizeof(sec));
  const inf_section* s = inf_find_section(f, sec);
  if (!s) { hid_set_error(0x800F0100u); return -1; }
  return s->n_lines;
}
i32 TRT_GUEST_ABI trt_SetupGetLineCountA(void* inf, const char* section) {
  inf_file* f = inf_from_handle(inf);
  if (!f || !section) { hid_set_error(87); return -1; }
  const inf_section* s = inf_find_section(f, section);
  if (!s) { hid_set_error(0x800F0100u); return -1; }
  return s->n_lines;
}
u32 TRT_GUEST_ABI trt_SetupGetFieldCount(void* ctx) {
  const inf_file* f; const inf_section* s; const inf_line* l;
  if (!inf_context_line(ctx, &f, &s, &l)) { hid_set_error(87); return 0; }
  return (u32)l->n_fields;
}
bool inf_field_expanded(void* ctx, u32 index, char* out, u32 cap) {
  const inf_file* f; const inf_section* s; const inf_line* l;
  if (!inf_context_line(ctx, &f, &s, &l)) return false;
  const char* raw = nullptr;
  if (index == 0) raw = l->key;
  else if (index <= (u32)l->n_fields) raw = l->fields[index - 1];
  else return false;
  inf_expand(f, raw, out, cap);
  return true;
}
int TRT_GUEST_ABI trt_SetupGetStringFieldA(void* ctx, u32 index, char* buf,
                                           u32 size, u32* required) {
  char val[4096];
  if (!inf_field_expanded(ctx, index, val, sizeof(val))) {
    hid_set_error(87);
    return 0;
  }
  u32 need = (u32)strlen(val) + 1;
  if (required) *required = need;
  if (!buf || size < need) { hid_set_error(122); return 0; }
  memcpy(buf, val, need);
  return 1;
}
int TRT_GUEST_ABI trt_SetupGetStringFieldW(void* ctx, u32 index, u16* buf,
                                           u32 size, u32* required) {
  char val[4096];
  if (!inf_field_expanded(ctx, index, val, sizeof(val))) {
    hid_set_error(87);
    return 0;
  }
  u32 need = (u32)strlen(val) + 1;
  if (required) *required = need;
  if (!buf || size < need) { hid_set_error(122); return 0; }
  for (u32 i = 0; i < need; ++i) buf[i] = (u16)(u8)val[i];
  return 1;
}
int TRT_GUEST_ABI trt_SetupGetIntField(void* ctx, u32 index, i32* value) {
  char val[256];
  if (!value || !inf_field_expanded(ctx, index, val, sizeof(val))) {
    hid_set_error(87);
    return 0;
  }
  char* end = nullptr;
  long v = strtol(val, &end, 0);
  if (end == val) { hid_set_error(13); return 0; }
  *value = (i32)v;
  return 1;
}
int inf_line_text(void* ctx, char* out, u32 cap, u32* required) {
  const inf_file* f; const inf_section* s; const inf_line* l;
  if (!inf_context_line(ctx, &f, &s, &l)) { hid_set_error(87); return 0; }
  char joined[4096];
  u32 w = 0;
  auto append = [&](const char* t) {
    for (u32 i = 0; t[i] && w + 1 < sizeof(joined); ++i) joined[w++] = t[i];
  };
  if (l->key[0]) { append(l->key); append(" = "); }
  for (int i = 0; i < l->n_fields; ++i) {
    if (i) append(", ");
    append(l->fields[i]);
  }
  joined[w] = 0;
  char expanded[4096];
  inf_expand(f, joined, expanded, sizeof(expanded));
  u32 need = (u32)strlen(expanded) + 1;
  if (required) *required = need;
  if (!out || cap < need) { hid_set_error(122); return 0; }
  memcpy(out, expanded, need);
  return 1;
}
int TRT_GUEST_ABI trt_SetupGetLineTextA(void* ctx, void* inf, const char* section,
                                        const char* key, char* buf, u32 size,
                                        u32* required) {
  (void)inf; (void)section; (void)key;  // context form (the common one)
  return inf_line_text(ctx, buf, size, required);
}
int TRT_GUEST_ABI trt_SetupGetLineTextW(void* ctx, void* inf, const u16* section,
                                        const u16* key, u16* buf, u32 size,
                                        u32* required) {
  (void)inf; (void)section; (void)key;
  char tmp[4096];
  u32 need = 0;
  if (!inf_line_text(ctx, tmp, sizeof(tmp), &need)) {
    if (required) *required = need;
    return 0;
  }
  if (required) *required = need;
  if (!buf || size < need) { hid_set_error(122); return 0; }
  for (u32 i = 0; i < need; ++i) buf[i] = (u16)(u8)tmp[i];
  return 1;
}

}  // namespace

extern "C" {

// CreateFileW hook (called from bridge_kernel32.cpp): a \\?\HID#... or
// \\.\HID#... path that matches one of our synthesized devices returns its
// tagged handle. Returns 1 if the path was HID-shaped (handled, handle_out
// set or an error to report), 0 if it is not a HID path at all.
int trt_hid_try_open(const u16* path, void** handle_out) {
  if (!path || !handle_out) return 0;
  int idx = hid_dev_from_path(path);
  if (idx == -1) return 0;
  if (idx == -2) { trt_SetLastError(2); *handle_out = (void*)(uintptr_t)-1; return 1; }
  if (!hid_device_present(idx)) { trt_SetLastError(2); *handle_out = (void*)(uintptr_t)-1; return 1; }
  *handle_out = hid_handle_for(idx);
  return 1;
}

// RawInput RIDI_PREPARSEDDATA needs the same opaque HIDP_PREPARSED_DATA
// blob HidD_GetPreparsedData hands out, so HidP_* calls on a RawInput
// device buffer see identical caps. All synthesized devices share the
// build-compatible template size; copy only for a present device.
u32 trt_hid_preparsed_blob_size(void) { return (u32)sizeof(hid_preparsed); }
int trt_hid_copy_preparsed_blob(u32 device_index, void* out) {
  if (!out || device_index >= (u32)kHidDeviceCount) return 0;
  if (!hid_device_present((int)device_index)) return 0;
  memcpy(out, g_hid_devices[device_index].preparsed, sizeof(hid_preparsed));
  return 1;
}

// Run 385 (TLOU pattern named CM_Get_Device_ID_List{,_Size}W and
// SetupGetInfDriverStoreLocationW os-fallback in 80 records):
// CM_Get_Device_ID_List over the same present-device universe as the rest
// of this bridge (HTREE root + present HID devices). FILTER_NONE lists
// all, FILTER_ENUMERATOR matches the enumerator prefix, FILTER_SERVICE
// and the relation filters have no members here (empty list, success --
// nothing invented). There is no driver store, so
// SetupGetInfDriverStoreLocation answers ERROR_FILE_NOT_FOUND.
int hid_id_list_match(const char* id, const char* filter, u32 flags) {
  if (flags == 0) return 1;                       // FILTER_NONE
  if (flags == 1) {                               // FILTER_ENUMERATOR
    if (!filter || !filter[0]) return 0;
    u32 i = 0;
    for (; filter[i]; ++i) {
      char a = id[i], b = filter[i];
      if (a >= 'a' && a <= 'z') a -= 32;
      if (b >= 'a' && b <= 'z') b -= 32;
      if (a != b) return 0;
    }
    return id[i] == '\\' || id[i] == 0;
  }
  return 0;  // SERVICE / EJECT / REMOVAL / POWER / BUS relations: none here
}
int hid_id_list_collect(const char* filter, u32 flags, char (*ids)[96],
                        int max_ids) {
  int n = 0;
  const char* root = "HTREE\\ROOT\\0";
  if (n < max_ids && hid_id_list_match(root, filter, flags)) {
    snprintf(ids[n], 96, "%s", root); ++n;
  }
  for (int i = 0; i < kHidDeviceCount && n < max_ids; ++i) {
    if (!hid_device_present(i)) continue;
    u16 wid[96];
    hid_device_id(i, wid, 96);
    char id[96];
    int j = 0;
    for (; wid[j] && j < 95; ++j) id[j] = (char)(u8)wid[j];
    id[j] = 0;
    if (hid_id_list_match(id, filter, flags)) {
      snprintf(ids[n], 96, "%s", id); ++n;
    }
  }
  return n;
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_ID_List_SizeA(u32* out_len,
                                                  const char* filter,
                                                  u32 flags) {
  if (!out_len) return (i32)kCrInvalidPointer;
  if (flags & ~0x3Fu) return 0x04;  // CR_INVALID_FLAG
  char ids[16][96];
  const int n = hid_id_list_collect(filter, flags, ids, 16);
  u32 total = 1;
  for (int i = 0; i < n; ++i) total += (u32)strlen(ids[i]) + 1;
  *out_len = total;
  return (i32)kCrSuccess;
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_ID_List_SizeW(u32* out_len,
                                                  const u16* filter,
                                                  u32 flags) {
  char f[128];
  hid_wide_to_ascii(filter, f, sizeof(f));
  return hid_CM_Get_Device_ID_List_SizeA(out_len, filter ? f : nullptr,
                                         flags);
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_ID_ListA(const char* filter, char* buf,
                                             u32 buf_len, u32 flags) {
  if (flags & ~0x3Fu) return 0x04;
  char ids[16][96];
  const int n = hid_id_list_collect(filter, flags, ids, 16);
  u32 need = 1;
  for (int i = 0; i < n; ++i) need += (u32)strlen(ids[i]) + 1;
  if (!buf || buf_len < need) return (i32)kCrBufferSmall;
  u32 pos = 0;
  for (int i = 0; i < n; ++i) {
    const u32 len = (u32)strlen(ids[i]) + 1;
    memcpy(buf + pos, ids[i], len);
    pos += len;
  }
  buf[pos] = 0;
  return (i32)kCrSuccess;
}
i32 TRT_GUEST_ABI hid_CM_Get_Device_ID_ListW(const u16* filter, u16* buf,
                                             u32 buf_len, u32 flags) {
  if (flags & ~0x3Fu) return 0x04;
  char f[128];
  hid_wide_to_ascii(filter, f, sizeof(f));
  char ids[16][96];
  const int n = hid_id_list_collect(filter ? f : nullptr, flags, ids, 16);
  u32 need = 1;
  for (int i = 0; i < n; ++i) need += (u32)strlen(ids[i]) + 1;
  if (!buf || buf_len < need) return (i32)kCrBufferSmall;
  u32 pos = 0;
  for (int i = 0; i < n; ++i) {
    for (u32 j = 0; ids[i][j]; ++j) buf[pos++] = (u16)(u8)ids[i][j];
    buf[pos++] = 0;
  }
  buf[pos] = 0;
  return (i32)kCrSuccess;
}
int TRT_GUEST_ABI trt_SetupGetInfDriverStoreLocationW(
    const u16* file, void* alt_platform, const u16* locale, u16* buf,
    u32 buf_size, u32* required) {
  (void)file; (void)alt_platform; (void)locale; (void)buf; (void)buf_size;
  if (required) *required = 0;
  hid_set_error(2);  // ERROR_FILE_NOT_FOUND: no driver store on console
  return 0;
}
int TRT_GUEST_ABI trt_SetupGetInfDriverStoreLocationA(
    const char* file, void* alt_platform, const char* locale, char* buf,
    u32 buf_size, u32* required) {
  (void)file; (void)alt_platform; (void)locale; (void)buf; (void)buf_size;
  if (required) *required = 0;
  hid_set_error(2);
  return 0;
}


int trt_bridge_register_hid(void) {
  static const trt_named_fn k_hid_fns[] = {
      {"HidD_GetHidGuid", (void*)&trt_HidD_GetHidGuid},
      {"HidD_GetAttributes", (void*)&trt_HidD_GetAttributes},
      {"HidD_GetPreparsedData", (void*)&trt_HidD_GetPreparsedData},
      {"HidD_FreePreparsedData", (void*)&trt_HidD_FreePreparsedData},
      {"HidD_GetManufacturerString", (void*)&trt_HidD_GetManufacturerString},
      {"HidD_GetProductString", (void*)&trt_HidD_GetProductString},
      {"HidD_GetSerialNumberString", (void*)&trt_HidD_GetSerialNumberString},
      {"HidD_GetPhysicalDescriptor", (void*)&trt_HidD_GetPhysicalDescriptor},
      {"HidD_GetIndexedString", (void*)&trt_HidD_GetIndexedString},
      {"HidD_GetFeature", (void*)&trt_HidD_GetFeature},
      {"HidD_SetFeature", (void*)&trt_HidD_SetFeature},
      {"HidD_GetInputReport", (void*)&trt_HidD_GetInputReport},
      {"HidD_SetOutputReport", (void*)&trt_HidD_SetOutputReport},
      {"HidD_FlushQueue", (void*)&trt_HidD_FlushQueue},
      {"HidD_SetNumInputBuffers", (void*)&trt_HidD_SetNumInputBuffers},
      {"HidD_GetNumInputBuffers", (void*)&trt_HidD_GetNumInputBuffers},
      {"HidD_GetConfiguration", (void*)&trt_HidD_GetConfiguration},
      {"HidD_GetMsGenreDescriptor", (void*)&trt_HidD_GetMsGenreDescriptor},
      {"HidD_Hello", (void*)&trt_HidD_Hello},
      {"HidD_SetConfiguration", (void*)&trt_HidD_SetConfiguration},
      {"HidP_GetCaps", (void*)&trt_HidP_GetCaps},
      {"HidP_GetButtonCaps", (void*)&trt_HidP_GetButtonCaps},
      {"HidP_GetValueCaps", (void*)&trt_HidP_GetValueCaps},
      {"HidP_GetUsages", (void*)&trt_HidP_GetUsages},
      {"HidP_GetUsagesEx", (void*)&trt_HidP_GetUsagesEx},
      {"HidP_GetUsageValue", (void*)&trt_HidP_GetUsageValue},
      {"HidP_GetUsageValueArray", (void*)&trt_HidP_GetUsageValueArray},
      {"HidP_GetScaledUsageValue", (void*)&trt_HidP_GetScaledUsageValue},
      {"HidP_MaxUsageListLength", (void*)&trt_HidP_MaxUsageListLength},
      {"HidP_GetData", (void*)&trt_HidP_GetData},
      {"HidP_MaxDataListLength", (void*)&trt_HidP_MaxDataListLength},
      {"HidP_GetSpecificButtonCaps", (void*)&trt_HidP_GetSpecificButtonCaps},
      {"HidP_GetSpecificValueCaps", (void*)&trt_HidP_GetSpecificValueCaps},
      {"HidP_GetLinkCollectionNodes", (void*)&trt_HidP_GetLinkCollectionNodes},
      {"HidP_SetUsages", (void*)&trt_HidP_SetUsages},
      {"HidP_UnsetUsages", (void*)&trt_HidP_UnsetUsages},
      {"HidP_SetUsageValue", (void*)&trt_HidP_SetUsageValue},
      {"HidP_SetScaledUsageValue", (void*)&trt_HidP_SetScaledUsageValue},
      {"HidP_SetUsageValueArray", (void*)&trt_HidP_SetUsageValueArray},
      {"HidP_SetData", (void*)&trt_HidP_SetData},
      {"HidP_TranslateUsagesToI8042ScanCodes", (void*)&trt_HidP_TranslateUsagesToI8042ScanCodes},
      {"HidP_InitializeReportForID", (void*)&trt_HidP_InitializeReportForID},
      {"HidP_GetExtendedAttributes", (void*)&trt_HidP_GetExtendedAttributes},
      {"HidP_UsageListDifference", (void*)&trt_HidP_UsageListDifference},
  };
  static const trt_named_fn k_setupapi_fns[] = {
      {"SetupDiCreateDeviceInfoList", (void*)&trt_SetupDiCreateDeviceInfoList},
      {"SetupDiGetClassDevsW", (void*)&trt_SetupDiGetClassDevsW},
      {"SetupDiGetClassDevsA", (void*)&trt_SetupDiGetClassDevsA},
      {"SetupDiDestroyDeviceInfoList", (void*)&trt_SetupDiDestroyDeviceInfoList},
      {"SetupDiEnumDeviceInfo", (void*)&trt_SetupDiEnumDeviceInfo},
      {"SetupDiEnumDeviceInterfaces", (void*)&trt_SetupDiEnumDeviceInterfaces},
      {"SetupDiGetDeviceInterfaceDetailW", (void*)&trt_SetupDiGetDeviceInterfaceDetailW},
      {"SetupDiGetDeviceInterfaceDetailA", (void*)&trt_SetupDiGetDeviceInterfaceDetailA},
      {"SetupDiGetDeviceRegistryPropertyW", (void*)&trt_SetupDiGetDeviceRegistryPropertyW},
      {"SetupDiGetDeviceRegistryPropertyA", (void*)&trt_SetupDiGetDeviceRegistryPropertyA},
      {"SetupDiGetDeviceInstanceIdW", (void*)&trt_SetupDiGetDeviceInstanceIdW},
      {"SetupDiGetDeviceInstanceIdA", (void*)&trt_SetupDiGetDeviceInstanceIdA},
      {"SetupDiOpenDevRegKey", (void*)&trt_SetupDiOpenDevRegKey},
      {"SetupDiGetDevicePropertyW", (void*)&trt_SetupDiGetDevicePropertyW},
      {"SetupDiGetDevicePropertyA", (void*)&trt_SetupDiGetDevicePropertyA},
      {"SetupDiOpenDeviceInterfaceW", (void*)&trt_SetupDiOpenDeviceInterfaceW},
      {"SetupDiGetDeviceInterfacePropertyW", (void*)&trt_SetupDiGetDeviceInterfacePropertyW},
      {"SetupOpenInfFileW", (void*)&trt_SetupOpenInfFileW},
      {"SetupOpenInfFileA", (void*)&trt_SetupOpenInfFileA},
      {"SetupCloseInfFile", (void*)&trt_SetupCloseInfFile},
      {"SetupFindFirstLineW", (void*)&trt_SetupFindFirstLineW},
      {"SetupFindFirstLineA", (void*)&trt_SetupFindFirstLineA},
      {"SetupFindNextLine", (void*)&trt_SetupFindNextLine},
      {"SetupFindNextMatchLineW", (void*)&trt_SetupFindNextMatchLineW},
      {"SetupFindNextMatchLineA", (void*)&trt_SetupFindNextMatchLineA},
      {"SetupGetLineCountW", (void*)&trt_SetupGetLineCountW},
      {"SetupGetLineCountA", (void*)&trt_SetupGetLineCountA},
      {"SetupGetFieldCount", (void*)&trt_SetupGetFieldCount},
      {"SetupGetStringFieldW", (void*)&trt_SetupGetStringFieldW},
      {"SetupGetStringFieldA", (void*)&trt_SetupGetStringFieldA},
      {"SetupGetIntField", (void*)&trt_SetupGetIntField},
      {"SetupGetLineTextW", (void*)&trt_SetupGetLineTextW},
      {"SetupGetLineTextA", (void*)&trt_SetupGetLineTextA},
      {"SetupGetInfDriverStoreLocationW",
       (void*)&trt_SetupGetInfDriverStoreLocationW},
      {"SetupGetInfDriverStoreLocationA",
       (void*)&trt_SetupGetInfDriverStoreLocationA},
      {"CM_Locate_DevNodeA", (void*)&hid_CM_Locate_DevNodeA},
      {"CM_Locate_DevNodeW", (void*)&hid_CM_Locate_DevNodeW},
      {"CM_Open_DevNode_Key", (void*)&hid_CM_Open_DevNode_Key},
      {"CM_Get_Parent", (void*)&hid_CM_Get_Parent},
      {"CM_Get_Device_IDA", (void*)&hid_CM_Get_Device_IDA},
      {"CM_Get_Device_IDW", (void*)&hid_CM_Get_Device_IDW},
      {"CM_Get_DevNode_PropertyW", (void*)&hid_CM_Get_DevNode_PropertyW},
      {"CM_Get_Device_Interface_PropertyW", (void*)&hid_CM_Get_Device_Interface_PropertyW},
      {"CM_Get_Device_Interface_PropertyA", (void*)&hid_CM_Get_Device_Interface_PropertyA},
      {"CM_Register_Notification", (void*)&hid_CM_Register_Notification},
      {"CM_Unregister_Notification", (void*)&hid_CM_Unregister_Notification},
      {"CM_Get_Device_Interface_List_SizeW", (void*)&hid_CM_Get_Device_Interface_List_SizeW},
      {"CM_Get_Device_Interface_ListW", (void*)&hid_CM_Get_Device_Interface_ListW},
      {"CM_Get_Device_Interface_List_SizeA", (void*)&hid_CM_Get_Device_Interface_List_SizeA},
      {"CM_Get_Device_Interface_ListA", (void*)&hid_CM_Get_Device_Interface_ListA},
      {"CM_Get_DevNode_Status", (void*)&hid_CM_Get_DevNode_Status},
      {"CM_Get_Child", (void*)&hid_CM_Get_Child},
      {"CM_Get_Sibling", (void*)&hid_CM_Get_Sibling},
      {"CM_Get_Device_ID_Size", (void*)&hid_CM_Get_Device_ID_Size},
      {"CM_Get_Device_ID_List_SizeW", (void*)&hid_CM_Get_Device_ID_List_SizeW},
      {"CM_Get_Device_ID_ListW", (void*)&hid_CM_Get_Device_ID_ListW},
      {"CM_Get_Device_ID_List_SizeA", (void*)&hid_CM_Get_Device_ID_List_SizeA},
      {"CM_Get_Device_ID_ListA", (void*)&hid_CM_Get_Device_ID_ListA},
  };
  static const trt_named_fn k_cfgmgr32_fns[] = {
      {"CM_Locate_DevNodeA", (void*)&hid_CM_Locate_DevNodeA},
      {"CM_Locate_DevNodeW", (void*)&hid_CM_Locate_DevNodeW},
      {"CM_Open_DevNode_Key", (void*)&hid_CM_Open_DevNode_Key},
      {"CM_Get_Parent", (void*)&hid_CM_Get_Parent},
      {"CM_Get_Device_IDA", (void*)&hid_CM_Get_Device_IDA},
      {"CM_Get_Device_IDW", (void*)&hid_CM_Get_Device_IDW},
      {"CM_MapCrToWin32Err", (void*)&hid_CM_MapCrToWin32Err},
      {"CM_Get_DevNode_PropertyW", (void*)&hid_CM_Get_DevNode_PropertyW},
      {"CM_Get_Device_Interface_PropertyW", (void*)&hid_CM_Get_Device_Interface_PropertyW},
      {"CM_Get_Device_Interface_PropertyA", (void*)&hid_CM_Get_Device_Interface_PropertyA},
      {"CM_Register_Notification", (void*)&hid_CM_Register_Notification},
      {"CM_Unregister_Notification", (void*)&hid_CM_Unregister_Notification},
      {"CM_Get_Device_Interface_List_SizeW", (void*)&hid_CM_Get_Device_Interface_List_SizeW},
      {"CM_Get_Device_Interface_ListW", (void*)&hid_CM_Get_Device_Interface_ListW},
      {"CM_Get_Device_Interface_List_SizeA", (void*)&hid_CM_Get_Device_Interface_List_SizeA},
      {"CM_Get_Device_Interface_ListA", (void*)&hid_CM_Get_Device_Interface_ListA},
      {"CM_Get_DevNode_Status", (void*)&hid_CM_Get_DevNode_Status},
      {"CM_Get_Child", (void*)&hid_CM_Get_Child},
      {"CM_Get_Sibling", (void*)&hid_CM_Get_Sibling},
      {"CM_Get_Device_ID_Size", (void*)&hid_CM_Get_Device_ID_Size},
      {"CM_Get_Device_ID_List_SizeW", (void*)&hid_CM_Get_Device_ID_List_SizeW},
      {"CM_Get_Device_ID_ListW", (void*)&hid_CM_Get_Device_ID_ListW},
      {"CM_Get_Device_ID_List_SizeA", (void*)&hid_CM_Get_Device_ID_List_SizeA},
      {"CM_Get_Device_ID_ListA", (void*)&hid_CM_Get_Device_ID_ListA},
  };
  trt_module_register("hid.dll", TRT_ROUTE_BUILTIN, k_hid_fns,
                      (int)(sizeof(k_hid_fns) / sizeof(k_hid_fns[0])));
  trt_module_register("setupapi.dll", TRT_ROUTE_BUILTIN, k_setupapi_fns,
                      (int)(sizeof(k_setupapi_fns) / sizeof(k_setupapi_fns[0])));
  trt_module_register("cfgmgr32.dll", TRT_ROUTE_BUILTIN, k_cfgmgr32_fns,
                      (int)(sizeof(k_cfgmgr32_fns) / sizeof(k_cfgmgr32_fns[0])));
  return 0;
}

}  // extern "C"
