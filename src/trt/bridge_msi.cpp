// tiramisu/src/trt/bridge_msi.cpp
// Windows Installer (msi.dll) for the guest.
//
// Ported from Wine's dlls/msi (LGPL-2.1+) at pinned commit d5fc2b8f6306
// (wine-mirror/wine master). What is ported, and what is honestly NOT:
//   - record.c (records + handle table semantics) and the [N]
//     field-substitution subset of format.c: PORTED, real, in-process.
//   - The installer service, MSI database engine, package actions
//     (action.c / package.c / database.c / msi.c): NOT ported. There is
//     no installer service and no installed-products registry on Xbox,
//     so those entry points return the truthful documented error
//     (ERROR_INSTALL_SERVICE_FAILURE, ERROR_UNKNOWN_PRODUCT,
//     INSTALLSTATE_UNKNOWN, ERROR_NO_MORE_ITEMS, or
//     ERROR_CALL_NOT_IMPLEMENTED), never fake success.
//   - MsiVerifyPackage / MsiOpenDatabase / MsiOpenPackage /
//     MsiGetSummaryInformation genuinely VALIDATE the file (OLE compound
//     magic D0CF11E0A1B11AE1 + MSI CLSID
//     {000C1084-0000-0000-C000-000000000046}): a missing file is
//     ERROR_FILE_NOT_FOUND, a non-MSI file is
//     ERROR_INSTALL_PACKAGE_INVALID, a real MSI file hits
//     ERROR_CALL_NOT_IMPLEMENTED (no engine to run it).
//
// Brawlhalla's updater imports msi.dll BY ORDINAL (telemetry: 24 distinct
// ordinals, all W variants); the table below registers both the named A/W
// exports and the "#N" ordinal aliases from Wine's dlls/msi/msi.spec.
#include "bridge_msi.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

// ---- Windows error / installer codes (documented values) ----
constexpr u32 kErrSuccess = 0;
constexpr u32 kErrFileNotFound = 2;
constexpr u32 kErrInvalidHandle = 6;
constexpr u32 kErrInvalidData = 13;
constexpr u32 kErrInvalidParameter = 87;
constexpr u32 kErrCallNotImplemented = 120;
constexpr u32 kErrMoreData = 234;
constexpr u32 kErrNoMoreItems = 259;
constexpr u32 kErrInvalidField = 1616;
constexpr u32 kErrInstallServiceFailure = 1619;
constexpr u32 kErrInstallPackageInvalid = 1620;
constexpr u32 kErrUnknownProduct = 1605;
constexpr u32 kErrInvalidDatatype = 1804;
constexpr i32 kInstallStateUnknown = -1;
constexpr i32 kMsiNullInteger = INT32_MIN;  // MSI_NULL_INTEGER
constexpr u32 kInstallUiLevelBasic = 3;     // INSTALLUILEVEL_BASIC

// ---- ANSI <-> UTF-16 helpers (CP_ACP Latin-1 mapping, as Wine does for
// the A variants on a Western system; ASCII is exact) ----
std::u16string ansi_to_u16(const char* s) {
  std::u16string out;
  if (!s) return out;
  for (const unsigned char* p = (const unsigned char*)s; *p; ++p)
    out += (char16_t)*p;
  return out;
}

std::string u16_to_ansi(const std::u16string& s) {
  std::string out;
  out.reserve(s.size());
  for (char16_t c : s) out += (c < 0x100) ? (char)c : '?';
  return out;
}

// ---- Records (Wine dlls/msi/record.c semantics) ----
// Field types mirror Wine's MSIFIELD_*.
enum : u8 { kFieldNull = 0, kFieldInt = 1, kFieldWstr = 3 };

struct MsiField {
  u8 type = kFieldNull;
  i32 ival = 0;
  std::u16string wstr;  // valid when type == kFieldWstr; len == wstr.size()
};

struct MsiRecord {
  u32 count = 0;                 // number of params; fields[0..count]
  std::vector<MsiField> fields;  // size count+1
};

// ---- MSI handle table ----
// Handles are 1-based indices into g_handles; slot 0 is never a handle.
// A slot holds a live object or nullptr (free). One mutex guards the table.
enum class ObjKind : u8 { kRecord };

struct MsiObj {
  ObjKind kind;
  MsiRecord* rec;  // owned when kind == kRecord
};

std::mutex g_mu;
std::vector<MsiObj*> g_handles;  // index i -> handle i+1

u32 alloc_handle(MsiObj* obj) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (size_t i = 0; i < g_handles.size(); ++i) {
    if (!g_handles[i]) {
      g_handles[i] = obj;
      return (u32)(i + 1);
    }
  }
  g_handles.push_back(obj);
  return (u32)g_handles.size();
}

// Looks a handle up WITHOUT taking ownership; caller must hold no lock
// (this takes g_mu briefly). Returns nullptr for an invalid handle.
MsiObj* lookup_handle(u32 h) {
  if (h == 0) return nullptr;
  std::lock_guard<std::mutex> lk(g_mu);
  if (h > g_handles.size()) return nullptr;
  return g_handles[h - 1];
}

MsiRecord* lookup_record(u32 h) {
  MsiObj* o = lookup_handle(h);
  if (!o || o->kind != ObjKind::kRecord) return nullptr;
  return o->rec;
}

// Frees a handle; returns true if it was live. The object is deleted.
bool free_handle(u32 h) {
  if (h == 0) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  if (h > g_handles.size() || !g_handles[h - 1]) return false;
  delete g_handles[h - 1]->rec;
  delete g_handles[h - 1];
  g_handles[h - 1] = nullptr;
  return true;
}

void free_all_handles() {
  std::lock_guard<std::mutex> lk(g_mu);
  for (MsiObj*& o : g_handles) {
    if (o) {
      delete o->rec;
      delete o;
      o = nullptr;
    }
  }
}

size_t live_handle_count() {
  std::lock_guard<std::mutex> lk(g_mu);
  size_t n = 0;
  for (MsiObj* o : g_handles)
    if (o) ++n;
  return n;
}

// ---- Record field accessors (no handle lookup; caller validated) ----

// Parses an optional leading '-' followed by digits, exactly like Wine's
// string2intW. Returns false on any non-digit.
bool string_to_int_w(const std::u16string& s, i32* out) {
  size_t i = 0;
  bool neg = false;
  if (i < s.size() && s[i] == u'-') {
    neg = true;
    ++i;
  }
  if (i >= s.size()) return false;
  i32 x = 0;
  for (; i < s.size(); ++i) {
    if (s[i] < u'0' || s[i] > u'9') return false;
    x = x * 10 + (i32)(s[i] - u'0');
  }
  *out = neg ? -x : x;
  return true;
}

// Field accessors on a live record (no handle lookup; caller validated).
i32 record_get_integer(const MsiRecord* rec, u32 field) {
  if (field > rec->count) return kMsiNullInteger;
  const MsiField& f = rec->fields[field];
  if (f.type == kFieldInt) return f.ival;
  if (f.type == kFieldWstr) {
    i32 v = 0;
    if (string_to_int_w(f.wstr, &v)) return v;
  }
  return kMsiNullInteger;
}

bool record_is_null(const MsiRecord* rec, u32 field) {
  return field > rec->count || rec->fields[field].type == kFieldNull;
}

// Wine's MSI_RecordGetStringW, reproduced exactly (including the
// ERROR_MORE_DATA rule: the caller's buffer size must exceed len, i.e.
// leave room for the NUL, or the result is truncated + MORE_DATA).
u32 record_get_string_w(const MsiRecord* rec, u32 field, u16* out,
                        u32* pcch) {
  u32 len = 0;
  u32 ret = kErrSuccess;
  if (field > rec->count) {
    if (out && pcch && *pcch > 0) out[0] = 0;
    if (pcch) *pcch = 0;
    return kErrSuccess;
  }
  const MsiField& f = rec->fields[field];
  if (f.type == kFieldInt) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d", f.ival);
    len = (u32)std::strlen(buf);
    if (out && pcch) {
      // lstrcpynW: at most *pcch-1 chars + NUL.
      u32 n = *pcch > 0 ? *pcch - 1 : 0;
      if (n > len) n = len;
      for (u32 i = 0; i < n; ++i) out[i] = (u16)(unsigned char)buf[i];
      if (*pcch > 0) out[n] = 0;
    }
  } else if (f.type == kFieldWstr) {
    len = (u32)f.wstr.size();
    if (out && pcch) {
      u32 n = len + 1;
      if (n > *pcch) n = *pcch;
      for (u32 i = 0; i < n; ++i) out[i] = (u16)f.wstr[i];
    }
  } else {  // NULL
    if (out && pcch && *pcch > 0) out[0] = 0;
  }
  if (out && pcch && *pcch <= len) ret = kErrMoreData;
  if (pcch) *pcch = len;
  return ret;
}

u32 record_set_string(MsiRecord* rec, u32 field, const std::u16string* val) {
  if (field > rec->count) return kErrInvalidField;
  MsiField& f = rec->fields[field];
  f = MsiField{};
  if (val && !val->empty()) {
    f.type = kFieldWstr;
    f.wstr = *val;
  }
  return kErrSuccess;
}

u32 record_set_integer(MsiRecord* rec, u32 field, i32 val) {
  if (field > rec->count) return kErrInvalidParameter;
  MsiField& f = rec->fields[field];
  f = MsiField{};
  if (val == kMsiNullInteger) {
    f.type = kFieldNull;
  } else {
    f.type = kFieldInt;
    f.ival = val;
  }
  return kErrSuccess;
}

// ---- FormatRecord subset (Wine dlls/msi/format.c, [N] substitution) ----
// Grammar handled: literal text, [N] (record field N; INT renders decimal,
// NULL/out-of-range renders empty), [[ -> literal '[', ]] -> literal ']',
// [Property] (non-numeric) -> dropped (no package on Xbox, so no property
// can resolve). '{' '}' groups are treated as literals (documented
// deviation from Wine's group handling; groups are rare in error records).
// If field 0 is empty, Wine's default format "1: [1] 2: [2] ... N: [N] "
// is used.
std::u16string format_record(const MsiRecord* rec) {
  std::u16string fmt;
  if (!record_is_null(rec, 0)) {
    // Field 0 as a string (INT renders decimal, like GetStringW).
    u32 sz = 0;
    record_get_string_w(rec, 0, nullptr, &sz);
    fmt.resize(sz);
    u32 cap = sz + 1;
    record_get_string_w(rec, 0, (u16*)fmt.data(), &cap);
  }
  if (fmt.empty()) {
    // Wine's default format; it still goes through [N] substitution below,
    // so the output is e.g. "1: 7 2:  3:  ", not the literal "[1]" text.
    for (u32 i = 1; i <= rec->count; ++i) {
      char tmp[32];
      std::snprintf(tmp, sizeof(tmp), "%u: [%u] ", i, i);
      for (char* p = tmp; *p; ++p) fmt += (char16_t)(unsigned char)*p;
    }
  }
  std::u16string out;
  for (size_t i = 0; i < fmt.size();) {
    char16_t c = fmt[i];
    if (c == u'[') {
      if (i + 1 < fmt.size() && fmt[i + 1] == u'[') {
        out += u'[';
        i += 2;
        continue;
      }
      size_t close = fmt.find(u']', i + 1);
      if (close == std::u16string::npos) {
        out += c;
        ++i;
        continue;
      }
      std::u16string inner = fmt.substr(i + 1, close - (i + 1));
      bool numeric = !inner.empty();
      u32 field = 0;
      for (char16_t d : inner) {
        if (d < u'0' || d > u'9') {
          numeric = false;
          break;
        }
        field = field * 10 + (u32)(d - u'0');
      }
      if (numeric) {
        // [N]: substitute field N's string (INT renders decimal).
        u32 sz = 0;
        record_get_string_w(rec, field, nullptr, &sz);
        if (sz > 0) {
          std::u16string val;
          val.resize(sz);
          u32 cap = sz + 1;
          record_get_string_w(rec, field, (u16*)val.data(), &cap);
          out += val;
        }
      }
      // Non-numeric [Property]: dropped (no package to resolve it).
      i = close + 1;
    } else if (c == u']' && i + 1 < fmt.size() && fmt[i + 1] == u']') {
      out += u']';
      i += 2;
    } else {
      out += c;
      ++i;
    }
  }
  return out;
}

// ---- MSI file validation ----
// OLE compound-document magic + the MSI CLSID
// {000C1084-0000-0000-C000-000000000046} in the CFB header.
bool is_msi_file(const char* host_path) {
  static const unsigned char kOleMagic[8] = {0xD0, 0xCF, 0x11, 0xE0,
                                             0xA1, 0xB1, 0x1A, 0xE1};
  static const unsigned char kMsiClsid[16] = {0x84, 0x10, 0x0C, 0x00, 0x00,
                                              0x00, 0x00, 0x00, 0xC0, 0x00,
                                              0x00, 0x00, 0x00, 0x00, 0x00,
                                              0x46};
  std::FILE* f = std::fopen(host_path, "rb");
  if (!f) return false;
  unsigned char hdr[512];
  size_t n = std::fread(hdr, 1, sizeof(hdr), f);
  std::fclose(f);
  if (n < 512) return false;
  if (std::memcmp(hdr, kOleMagic, 8) != 0) return false;
  if (std::memcmp(hdr + 8, kMsiClsid, 16) != 0) return false;
  return true;
}

// Validates a guest MSI path: ERROR_SUCCESS if it is a real MSI file,
// ERROR_FILE_NOT_FOUND if it cannot be opened, ERROR_INSTALL_PACKAGE_INVALID
// if it is not an MSI, ERROR_INVALID_PARAMETER for a NULL path.
u32 validate_package_w(const u16* guest_path) {
  if (!guest_path) return kErrInvalidParameter;
  char host[1024];
  if (trt_vfs_resolve_utf16(guest_path, host, sizeof(host)) != 0)
    return kErrFileNotFound;
  std::FILE* probe = std::fopen(host, "rb");
  if (!probe) return kErrFileNotFound;
  std::fclose(probe);
  return is_msi_file(host) ? kErrSuccess : kErrInstallPackageInvalid;
}

u32 validate_package_a(const char* guest_path) {
  if (!guest_path) return kErrInvalidParameter;
  std::u16string w = ansi_to_u16(guest_path);
  return validate_package_w((const u16*)w.c_str());
}

// ---- Install UI / logging state (real stored state, like Windows) ----
void* g_external_ui = nullptr;
u32 g_ui_level = kInstallUiLevelBasic;  // INSTALLUILEVEL_BASIC
u32 g_log_mode = 0;
std::u16string g_log_file;
u32 g_log_attrs = 0;

}  // namespace

extern "C" {

// ---- Records (real, Wine dlls/msi/record.c semantics) ----

u32 TRT_GUEST_ABI msi_CreateRecord(u32 cParams) {
  if (cParams > 65535) return 0;
  MsiRecord* rec = new MsiRecord();
  rec->count = cParams;
  rec->fields.resize(cParams + 1);
  MsiObj* obj = new MsiObj{ObjKind::kRecord, rec};
  return alloc_handle(obj);
}

u32 TRT_GUEST_ABI msi_RecordSetInteger(u32 h, u32 field, i32 val) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return kErrInvalidHandle;
  return record_set_integer(rec, field, val);
}

u32 TRT_GUEST_ABI msi_RecordSetStringW(u32 h, u32 field, const u16* val) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return kErrInvalidHandle;
  if (!val) return record_set_string(rec, field, nullptr);
  std::u16string s;
  for (const u16* p = val; *p; ++p) s += (char16_t)*p;
  return record_set_string(rec, field, &s);
}

u32 TRT_GUEST_ABI msi_RecordSetStringA(u32 h, u32 field, const char* val) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return kErrInvalidHandle;
  if (!val) return record_set_string(rec, field, nullptr);
  std::u16string s = ansi_to_u16(val);
  return record_set_string(rec, field, &s);
}

i32 TRT_GUEST_ABI msi_RecordGetInteger(u32 h, u32 field) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return kMsiNullInteger;
  return record_get_integer(rec, field);
}

u32 TRT_GUEST_ABI msi_RecordGetStringW(u32 h, u32 field, u16* out,
                                        u32* pcch) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return kErrInvalidHandle;
  if (!pcch) return kErrInvalidParameter;
  return record_get_string_w(rec, field, out, pcch);
}

u32 TRT_GUEST_ABI msi_RecordGetStringA(u32 h, u32 field, char* out,
                                        u32* pcch) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return kErrInvalidHandle;
  if (!pcch) return kErrInvalidParameter;
  // Get the wide value, then convert to ANSI (Latin-1, '?' fallback).
  u32 sz = 0;
  u32 r = record_get_string_w(rec, field, nullptr, &sz);
  if (r != kErrSuccess) return r;
  std::u16string w;
  w.resize(sz);
  u32 cap = sz + 1;
  r = record_get_string_w(rec, field, (u16*)w.data(), &cap);
  if (r != kErrSuccess && r != kErrMoreData) return r;
  std::string a = u16_to_ansi(w);
  u32 len = (u32)a.size();
  if (out) {
    u32 n = len + 1;
    if (n > *pcch) n = *pcch;
    for (u32 i = 0; i < n; ++i) out[i] = a[i];
  }
  u32 ret = kErrSuccess;
  if (out && *pcch <= len) ret = kErrMoreData;
  *pcch = len;
  return ret;
}

u32 TRT_GUEST_ABI msi_RecordGetFieldCount(u32 h) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return (u32)-1;
  return rec->count;
}

u32 TRT_GUEST_ABI msi_RecordClearData(u32 h) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return kErrInvalidHandle;
  for (MsiField& f : rec->fields) f = MsiField{};
  return kErrSuccess;
}

i32 TRT_GUEST_ABI msi_RecordIsNull(u32 h, u32 field) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return 1;
  return record_is_null(rec, field) ? 1 : 0;
}

u32 TRT_GUEST_ABI msi_RecordDataSize(u32 h, u32 field) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return 0;
  if (field > rec->count) return 0;
  const MsiField& f = rec->fields[field];
  if (f.type == kFieldInt) return 4;
  if (f.type == kFieldWstr) return (u32)f.wstr.size();
  return 0;
}

u32 TRT_GUEST_ABI msi_RecordReadStream(u32 h, u32 field, char* buf,
                                        u32* sz) {
  MsiRecord* rec = lookup_record(h);
  if (!rec) return kErrInvalidHandle;
  if (!sz) return kErrInvalidParameter;
  if (field > rec->count) return kErrInvalidParameter;
  // Our records never hold stream fields: a NULL field is INVALID_DATA,
  // any other field is the wrong datatype for a stream read.
  if (rec->fields[field].type == kFieldNull) {
    *sz = 0;
    return kErrInvalidData;
  }
  (void)buf;
  return kErrInvalidDatatype;
}

u32 TRT_GUEST_ABI msi_FormatRecordW(u32 hInstall, u32 hRecord, u16* out,
                                     u32* sz) {
  (void)hInstall;  // No package handle can exist on Xbox; format is
                   // record-only (properties resolve to empty).
  MsiRecord* rec = lookup_record(hRecord);
  if (!rec) return kErrInvalidHandle;
  if (!sz) {
    if (out) return kErrInvalidParameter;
    return kErrSuccess;
  }
  std::u16string formatted = format_record(rec);
  u32 len = (u32)formatted.size();
  if (out) {
    if (*sz > len) {
      for (u32 i = 0; i < len; ++i) out[i] = (u16)formatted[i];
      out[len] = 0;
      *sz = len;
      return kErrSuccess;
    }
    if (*sz > 0) {
      for (u32 i = 0; i < *sz; ++i) out[i] = (u16)formatted[i];
      out[*sz - 1] = 0;
    }
    *sz = len;
    return kErrMoreData;
  }
  *sz = len;
  return kErrSuccess;
}

u32 TRT_GUEST_ABI msi_FormatRecordA(u32 hInstall, u32 hRecord, char* out,
                                     u32* sz) {
  (void)hInstall;
  MsiRecord* rec = lookup_record(hRecord);
  if (!rec) return kErrInvalidHandle;
  if (!sz) {
    if (out) return kErrInvalidParameter;
    return kErrSuccess;
  }
  std::string formatted = u16_to_ansi(format_record(rec));
  u32 len = (u32)formatted.size();
  if (out) {
    if (*sz > len) {
      for (u32 i = 0; i < len; ++i) out[i] = formatted[i];
      out[len] = 0;
      *sz = len;
      return kErrSuccess;
    }
    if (*sz > 0) {
      for (u32 i = 0; i < *sz; ++i) out[i] = formatted[i];
      out[*sz - 1] = 0;
    }
    *sz = len;
    return kErrMoreData;
  }
  *sz = len;
  return kErrSuccess;
}

u32 TRT_GUEST_ABI msi_CloseHandle(u32 h) {
  return free_handle(h) ? kErrSuccess : kErrInvalidHandle;
}

u32 TRT_GUEST_ABI msi_CloseAllHandles() {
  free_all_handles();
  return kErrSuccess;
}

// ---- Installer service (truthful errors: no service on Xbox) ----

u32 TRT_GUEST_ABI msi_InstallProductW(const u16*, const u16*) {
  return kErrInstallServiceFailure;
}
u32 TRT_GUEST_ABI msi_InstallProductA(const char*, const char*) {
  return kErrInstallServiceFailure;
}
u32 TRT_GUEST_ABI msi_ConfigureProductW(const u16*, i32, i32) {
  return kErrInstallServiceFailure;
}
u32 TRT_GUEST_ABI msi_ConfigureProductA(const char*, i32, i32) {
  return kErrInstallServiceFailure;
}
u32 TRT_GUEST_ABI msi_ConfigureProductExW(const u16*, i32, i32, const u16*) {
  return kErrInstallServiceFailure;
}
u32 TRT_GUEST_ABI msi_ConfigureProductExA(const char*, i32, i32, const char*) {
  return kErrInstallServiceFailure;
}
u32 TRT_GUEST_ABI msi_InstallMissingComponentW(const u16*, const u16*, i32) {
  return kErrInstallServiceFailure;
}
u32 TRT_GUEST_ABI msi_InstallMissingComponentA(const char*, const char*, i32) {
  return kErrInstallServiceFailure;
}

i32 TRT_GUEST_ABI msi_QueryProductStateW(const u16*) {
  return kInstallStateUnknown;
}
i32 TRT_GUEST_ABI msi_QueryProductStateA(const char*) {
  return kInstallStateUnknown;
}

u32 TRT_GUEST_ABI msi_GetProductInfoW(const u16*, const u16*, u16*, u32*) {
  return kErrUnknownProduct;
}
u32 TRT_GUEST_ABI msi_GetProductInfoA(const char*, const char*, char*, u32*) {
  return kErrUnknownProduct;
}
u32 TRT_GUEST_ABI msi_GetProductInfoExW(const u16*, const u16*, i32,
                                         const u16*, u16*, u32*) {
  return kErrUnknownProduct;
}
u32 TRT_GUEST_ABI msi_GetProductInfoExA(const char*, const char*, i32,
                                         const char*, char*, u32*) {
  return kErrUnknownProduct;
}

u32 TRT_GUEST_ABI msi_EnumProductsW(u32, u16*) { return kErrNoMoreItems; }
u32 TRT_GUEST_ABI msi_EnumProductsA(u32, char*) { return kErrNoMoreItems; }
u32 TRT_GUEST_ABI msi_EnumProductsExW(const u16*, const u16*, u32, u32, u16*,
                                       u16*, u16*, u32*) {
  return kErrNoMoreItems;
}
u32 TRT_GUEST_ABI msi_EnumProductsExA(const char*, const char*, u32, u32,
                                       char*, char*, char*, u32*) {
  return kErrNoMoreItems;
}

u32 TRT_GUEST_ABI msi_EnumClientsW(const u16*, u32, u16*) {
  return kErrNoMoreItems;
}
u32 TRT_GUEST_ABI msi_EnumClientsA(const char*, u32, char*) {
  return kErrNoMoreItems;
}
u32 TRT_GUEST_ABI msi_EnumClientsExW(const u16*, const u16*, u32, u32, u16*,
                                      u16*, u16*, u32*) {
  return kErrNoMoreItems;
}
u32 TRT_GUEST_ABI msi_EnumClientsExA(const char*, const char*, u32, u32, char*,
                                      char*, char*, u32*) {
  return kErrNoMoreItems;
}

u32 TRT_GUEST_ABI msi_EnumRelatedProductsW(const u16*, u32, u32, u16*) {
  return kErrNoMoreItems;
}
u32 TRT_GUEST_ABI msi_EnumRelatedProductsA(const char*, u32, u32, char*) {
  return kErrNoMoreItems;
}

i32 TRT_GUEST_ABI msi_GetComponentPathW(const u16*, const u16*, u16* out,
                                         u32* pcch) {
  if (pcch) *pcch = 0;
  if (out) out[0] = 0;
  return kInstallStateUnknown;
}
i32 TRT_GUEST_ABI msi_GetComponentPathA(const char*, const char*, char* out,
                                         u32* pcch) {
  if (pcch) *pcch = 0;
  if (out) out[0] = 0;
  return kInstallStateUnknown;
}
i32 TRT_GUEST_ABI msi_GetComponentPathExW(const u16*, const u16*, const u16*,
                                           u32, u16* out, u32* pcch) {
  if (pcch) *pcch = 0;
  if (out) out[0] = 0;
  return kInstallStateUnknown;
}
i32 TRT_GUEST_ABI msi_GetComponentPathExA(const char*, const char*, const char*,
                                           u32, char* out, u32* pcch) {
  if (pcch) *pcch = 0;
  if (out) out[0] = 0;
  return kInstallStateUnknown;
}

i32 TRT_GUEST_ABI msi_LocateComponentW(const u16*, u16* out, u32* pcch) {
  if (pcch) *pcch = 0;
  if (out) out[0] = 0;
  return kInstallStateUnknown;
}
i32 TRT_GUEST_ABI msi_LocateComponentA(const char*, char* out, u32* pcch) {
  if (pcch) *pcch = 0;
  if (out) out[0] = 0;
  return kInstallStateUnknown;
}

u32 TRT_GUEST_ABI msi_GetProductPropertyW(u32, const u16*, u16*, u32*) {
  return kErrUnknownProduct;
}
u32 TRT_GUEST_ABI msi_GetProductPropertyA(u32, const char*, char*, u32*) {
  return kErrUnknownProduct;
}

u32 TRT_GUEST_ABI msi_OpenProductW(const u16*, u32*) {
  return kErrUnknownProduct;
}
u32 TRT_GUEST_ABI msi_OpenProductA(const char*, u32*) {
  return kErrUnknownProduct;
}

// ---- Database / package (file validation is real; no engine on Xbox) ----

u32 TRT_GUEST_ABI msi_OpenDatabaseW(const u16* path, const u16*, u32*) {
  u32 v = validate_package_w(path);
  if (v != kErrSuccess) return v;
  return kErrCallNotImplemented;  // Real MSI file, no database engine.
}
u32 TRT_GUEST_ABI msi_OpenDatabaseA(const char* path, const char*, u32*) {
  u32 v = validate_package_a(path);
  if (v != kErrSuccess) return v;
  return kErrCallNotImplemented;
}

u32 TRT_GUEST_ABI msi_OpenPackageW(const u16* path, u32*) {
  u32 v = validate_package_w(path);
  if (v != kErrSuccess) return v;
  return kErrCallNotImplemented;  // Real MSI file, no package engine.
}
u32 TRT_GUEST_ABI msi_OpenPackageA(const char* path, u32*) {
  u32 v = validate_package_a(path);
  if (v != kErrSuccess) return v;
  return kErrCallNotImplemented;
}
u32 TRT_GUEST_ABI msi_OpenPackageExW(const u16* path, u32, u32*) {
  u32 v = validate_package_w(path);
  if (v != kErrSuccess) return v;
  return kErrCallNotImplemented;
}
u32 TRT_GUEST_ABI msi_OpenPackageExA(const char* path, u32, u32*) {
  u32 v = validate_package_a(path);
  if (v != kErrSuccess) return v;
  return kErrCallNotImplemented;
}

u32 TRT_GUEST_ABI msi_DatabaseOpenViewW(u32, const u16*, u32*) {
  return kErrInvalidHandle;  // No valid database handle can exist.
}
u32 TRT_GUEST_ABI msi_DatabaseOpenViewA(u32, const char*, u32*) {
  return kErrInvalidHandle;
}
u32 TRT_GUEST_ABI msi_DatabaseCommit(u32) { return kErrInvalidHandle; }
u32 TRT_GUEST_ABI msi_ViewExecute(u32, u32) { return kErrInvalidHandle; }
u32 TRT_GUEST_ABI msi_ViewFetch(u32, u32*) { return kErrInvalidHandle; }

u32 TRT_GUEST_ABI msi_DoActionW(u32, const u16*) { return kErrInvalidHandle; }
u32 TRT_GUEST_ABI msi_DoActionA(u32, const char*) { return kErrInvalidHandle; }
u32 TRT_GUEST_ABI msi_SequenceW(u32, const u16*, u32) {
  return kErrInvalidHandle;
}
u32 TRT_GUEST_ABI msi_SequenceA(u32, const char*, u32) {
  return kErrInvalidHandle;
}
u32 TRT_GUEST_ABI msi_ProcessMessage(u32, u32, u32) {
  return kErrInvalidHandle;
}

u32 TRT_GUEST_ABI msi_VerifyPackageW(const u16* path) {
  return validate_package_w(path);  // Real validation; SUCCESS = real MSI.
}
u32 TRT_GUEST_ABI msi_VerifyPackageA(const char* path) {
  return validate_package_a(path);
}

// ---- Summary information (no summary handle can exist: no engine) ----

u32 TRT_GUEST_ABI msi_GetSummaryInformationW(u32 hDb, const u16* path,
                                              u32, u32*) {
  if (path) {
    u32 v = validate_package_w(path);
    return v == kErrSuccess ? kErrCallNotImplemented : v;
  }
  if (hDb != 0) return kErrInvalidHandle;
  return kErrInvalidParameter;
}
u32 TRT_GUEST_ABI msi_GetSummaryInformationA(u32 hDb, const char* path, u32,
                                              u32*) {
  if (path) {
    u32 v = validate_package_a(path);
    return v == kErrSuccess ? kErrCallNotImplemented : v;
  }
  if (hDb != 0) return kErrInvalidHandle;
  return kErrInvalidParameter;
}
u32 TRT_GUEST_ABI msi_SummaryInfoGetPropertyW(u32, u32, u32*, i32*, u32*,
                                               void*) {
  return kErrInvalidHandle;
}
u32 TRT_GUEST_ABI msi_SummaryInfoGetPropertyA(u32, u32, u32*, i32*, u32*,
                                               void*) {
  return kErrInvalidHandle;
}
u32 TRT_GUEST_ABI msi_SummaryInfoGetPropertyCount(u32, u32*) {
  return kErrInvalidHandle;
}
u32 TRT_GUEST_ABI msi_SummaryInfoPersist(u32) { return kErrInvalidHandle; }
u32 TRT_GUEST_ABI msi_SummaryInfoSetPropertyW(u32, u32, u32, i32, u32,
                                               const void*) {
  return kErrInvalidHandle;
}
u32 TRT_GUEST_ABI msi_SummaryInfoSetPropertyA(u32, u32, u32, i32, u32,
                                               const void*) {
  return kErrInvalidHandle;
}

// ---- UI / logging (real stored state) ----

void* TRT_GUEST_ABI msi_SetExternalUIW(void* handler, u32, void*) {
  void* prev = g_external_ui;
  g_external_ui = handler;
  return prev;
}
void* TRT_GUEST_ABI msi_SetExternalUIA(void* handler, u32, void*) {
  void* prev = g_external_ui;
  g_external_ui = handler;
  return prev;
}
void* TRT_GUEST_ABI msi_SetExternalUIRecord(void* handler, u32, void*, void*) {
  void* prev = g_external_ui;
  g_external_ui = handler;
  return prev;
}

u32 TRT_GUEST_ABI msi_SetInternalUI(u32 level, void**) {
  u32 prev = g_ui_level;
  if (level <= 5) g_ui_level = level;  // 0 NOCHANGE .. 5 ENDDIALOG
  return prev;
}

u32 TRT_GUEST_ABI msi_EnableLogW(u32 mode, const u16* file, u32 attrs) {
  if (mode != 0 && !file) return kErrInvalidParameter;
  g_log_mode = mode;
  g_log_file.clear();
  if (file)
    for (const u16* p = file; *p; ++p) g_log_file += (char16_t)*p;
  g_log_attrs = attrs;
  return kErrSuccess;
}
u32 TRT_GUEST_ABI msi_EnableLogA(u32 mode, const char* file, u32 attrs) {
  if (mode != 0 && !file) return kErrInvalidParameter;
  g_log_mode = mode;
  g_log_file = ansi_to_u16(file ? file : "");
  g_log_attrs = attrs;
  return kErrSuccess;
}

// ---- Registration ----
static const trt_named_fn k_msi_fns[] = {
    // Records (real).
    {"MsiCreateRecord", (void*)&msi_CreateRecord},
    {"#17", (void*)&msi_CreateRecord},
    {"MsiRecordSetInteger", (void*)&msi_RecordSetInteger},
    {"#121", (void*)&msi_RecordSetInteger},
    {"MsiRecordSetStringA", (void*)&msi_RecordSetStringA},
    {"#124", (void*)&msi_RecordSetStringA},
    {"MsiRecordSetStringW", (void*)&msi_RecordSetStringW},
    {"#125", (void*)&msi_RecordSetStringW},
    {"MsiRecordGetInteger", (void*)&msi_RecordGetInteger},
    {"#116", (void*)&msi_RecordGetInteger},
    {"MsiRecordGetStringA", (void*)&msi_RecordGetStringA},
    {"#117", (void*)&msi_RecordGetStringA},
    {"MsiRecordGetStringW", (void*)&msi_RecordGetStringW},
    {"#118", (void*)&msi_RecordGetStringW},
    {"MsiRecordGetFieldCount", (void*)&msi_RecordGetFieldCount},
    {"#115", (void*)&msi_RecordGetFieldCount},
    {"MsiRecordClearData", (void*)&msi_RecordClearData},
    {"#167", (void*)&msi_RecordClearData},
    {"MsiRecordIsNull", (void*)&msi_RecordIsNull},
    {"#119", (void*)&msi_RecordIsNull},
    {"MsiRecordDataSize", (void*)&msi_RecordDataSize},
    {"#114", (void*)&msi_RecordDataSize},
    {"MsiRecordReadStream", (void*)&msi_RecordReadStream},
    {"#120", (void*)&msi_RecordReadStream},
    {"MsiFormatRecordA", (void*)&msi_FormatRecordA},
    {"#170", (void*)&msi_FormatRecordA},
    {"MsiFormatRecordW", (void*)&msi_FormatRecordW},
    {"#171", (void*)&msi_FormatRecordW},
    {"MsiCloseHandle", (void*)&msi_CloseHandle},
    {"#8", (void*)&msi_CloseHandle},
    {"MsiCloseAllHandles", (void*)&msi_CloseAllHandles},
    {"#7", (void*)&msi_CloseAllHandles},
    // Installer service (truthful errors).
    {"MsiInstallProductA", (void*)&msi_InstallProductA},
    {"#87", (void*)&msi_InstallProductA},
    {"MsiInstallProductW", (void*)&msi_InstallProductW},
    {"#88", (void*)&msi_InstallProductW},
    {"MsiConfigureProductA", (void*)&msi_ConfigureProductA},
    {"#15", (void*)&msi_ConfigureProductA},
    {"MsiConfigureProductW", (void*)&msi_ConfigureProductW},
    {"#16", (void*)&msi_ConfigureProductW},
    {"MsiConfigureProductExA", (void*)&msi_ConfigureProductExA},
    {"#189", (void*)&msi_ConfigureProductExA},
    {"MsiConfigureProductExW", (void*)&msi_ConfigureProductExW},
    {"#190", (void*)&msi_ConfigureProductExW},
    {"MsiInstallMissingComponentA", (void*)&msi_InstallMissingComponentA},
    {"#83", (void*)&msi_InstallMissingComponentA},
    {"MsiInstallMissingComponentW", (void*)&msi_InstallMissingComponentW},
    {"#84", (void*)&msi_InstallMissingComponentW},
    {"MsiQueryProductStateA", (void*)&msi_QueryProductStateA},
    {"#112", (void*)&msi_QueryProductStateA},
    {"MsiQueryProductStateW", (void*)&msi_QueryProductStateW},
    {"#113", (void*)&msi_QueryProductStateW},
    {"MsiGetProductInfoA", (void*)&msi_GetProductInfoA},
    {"#67", (void*)&msi_GetProductInfoA},
    {"MsiGetProductInfoW", (void*)&msi_GetProductInfoW},
    {"#70", (void*)&msi_GetProductInfoW},
    {"MsiGetProductInfoExA", (void*)&msi_GetProductInfoExA},
    {"#247", (void*)&msi_GetProductInfoExA},
    {"MsiGetProductInfoExW", (void*)&msi_GetProductInfoExW},
    {"#248", (void*)&msi_GetProductInfoExW},
    {"MsiEnumProductsA", (void*)&msi_EnumProductsA},
    {"#44", (void*)&msi_EnumProductsA},
    {"MsiEnumProductsW", (void*)&msi_EnumProductsW},
    {"#45", (void*)&msi_EnumProductsW},
    {"MsiEnumProductsExA", (void*)&msi_EnumProductsExA},
    {"#245", (void*)&msi_EnumProductsExA},
    {"MsiEnumProductsExW", (void*)&msi_EnumProductsExW},
    {"#246", (void*)&msi_EnumProductsExW},
    {"MsiEnumClientsA", (void*)&msi_EnumClientsA},
    {"#36", (void*)&msi_EnumClientsA},
    {"MsiEnumClientsW", (void*)&msi_EnumClientsW},
    {"#37", (void*)&msi_EnumClientsW},
    {"MsiEnumClientsExA", (void*)&msi_EnumClientsExA},
    {"#291", (void*)&msi_EnumClientsExA},
    {"MsiEnumClientsExW", (void*)&msi_EnumClientsExW},
    {"#292", (void*)&msi_EnumClientsExW},
    {"MsiEnumRelatedProductsA", (void*)&msi_EnumRelatedProductsA},
    {"#204", (void*)&msi_EnumRelatedProductsA},
    {"MsiEnumRelatedProductsW", (void*)&msi_EnumRelatedProductsW},
    {"#205", (void*)&msi_EnumRelatedProductsW},
    {"MsiGetComponentPathA", (void*)&msi_GetComponentPathA},
    {"#172", (void*)&msi_GetComponentPathA},
    {"MsiGetComponentPathW", (void*)&msi_GetComponentPathW},
    {"#173", (void*)&msi_GetComponentPathW},
    {"MsiGetComponentPathExA", (void*)&msi_GetComponentPathExA},
    {"#293", (void*)&msi_GetComponentPathExA},
    {"MsiGetComponentPathExW", (void*)&msi_GetComponentPathExW},
    {"#294", (void*)&msi_GetComponentPathExW},
    {"MsiLocateComponentA", (void*)&msi_LocateComponentA},
    {"#89", (void*)&msi_LocateComponentA},
    {"MsiLocateComponentW", (void*)&msi_LocateComponentW},
    {"#90", (void*)&msi_LocateComponentW},
    {"MsiGetProductPropertyA", (void*)&msi_GetProductPropertyA},
    {"#71", (void*)&msi_GetProductPropertyA},
    {"MsiGetProductPropertyW", (void*)&msi_GetProductPropertyW},
    {"#72", (void*)&msi_GetProductPropertyW},
    {"MsiOpenProductA", (void*)&msi_OpenProductA},
    {"#95", (void*)&msi_OpenProductA},
    {"MsiOpenProductW", (void*)&msi_OpenProductW},
    {"#96", (void*)&msi_OpenProductW},
    // Database / package (validation is real; no engine).
    {"MsiOpenDatabaseA", (void*)&msi_OpenDatabaseA},
    {"#91", (void*)&msi_OpenDatabaseA},
    {"MsiOpenDatabaseW", (void*)&msi_OpenDatabaseW},
    {"#92", (void*)&msi_OpenDatabaseW},
    {"MsiOpenPackageA", (void*)&msi_OpenPackageA},
    {"#93", (void*)&msi_OpenPackageA},
    {"MsiOpenPackageW", (void*)&msi_OpenPackageW},
    {"#94", (void*)&msi_OpenPackageW},
    {"MsiOpenPackageExA", (void*)&msi_OpenPackageExA},
    {"#231", (void*)&msi_OpenPackageExA},
    {"MsiOpenPackageExW", (void*)&msi_OpenPackageExW},
    {"#232", (void*)&msi_OpenPackageExW},
    {"MsiDatabaseOpenViewA", (void*)&msi_DatabaseOpenViewA},
    {"#31", (void*)&msi_DatabaseOpenViewA},
    {"MsiDatabaseOpenViewW", (void*)&msi_DatabaseOpenViewW},
    {"#32", (void*)&msi_DatabaseOpenViewW},
    {"MsiDatabaseCommit", (void*)&msi_DatabaseCommit},
    {"#20", (void*)&msi_DatabaseCommit},
    {"MsiViewExecute", (void*)&msi_ViewExecute},
    {"#159", (void*)&msi_ViewExecute},
    {"MsiViewFetch", (void*)&msi_ViewFetch},
    {"#160", (void*)&msi_ViewFetch},
    {"MsiDoActionA", (void*)&msi_DoActionA},
    {"#33", (void*)&msi_DoActionA},
    {"MsiDoActionW", (void*)&msi_DoActionW},
    {"#34", (void*)&msi_DoActionW},
    {"MsiSequenceA", (void*)&msi_SequenceA},
    {"#132", (void*)&msi_SequenceA},
    {"MsiSequenceW", (void*)&msi_SequenceW},
    {"#133", (void*)&msi_SequenceW},
    {"MsiProcessMessage", (void*)&msi_ProcessMessage},
    {"#103", (void*)&msi_ProcessMessage},
    {"MsiVerifyPackageA", (void*)&msi_VerifyPackageA},
    {"#156", (void*)&msi_VerifyPackageA},
    {"MsiVerifyPackageW", (void*)&msi_VerifyPackageW},
    {"#157", (void*)&msi_VerifyPackageW},
    // Summary information (no handle can exist).
    {"MsiGetSummaryInformationA", (void*)&msi_GetSummaryInformationA},
    {"#77", (void*)&msi_GetSummaryInformationA},
    {"MsiGetSummaryInformationW", (void*)&msi_GetSummaryInformationW},
    {"#78", (void*)&msi_GetSummaryInformationW},
    {"MsiSummaryInfoGetPropertyA", (void*)&msi_SummaryInfoGetPropertyA},
    {"#148", (void*)&msi_SummaryInfoGetPropertyA},
    {"MsiSummaryInfoGetPropertyW", (void*)&msi_SummaryInfoGetPropertyW},
    {"#150", (void*)&msi_SummaryInfoGetPropertyW},
    {"MsiSummaryInfoGetPropertyCount",
     (void*)&msi_SummaryInfoGetPropertyCount},
    {"#149", (void*)&msi_SummaryInfoGetPropertyCount},
    {"MsiSummaryInfoPersist", (void*)&msi_SummaryInfoPersist},
    {"#151", (void*)&msi_SummaryInfoPersist},
    {"MsiSummaryInfoSetPropertyA", (void*)&msi_SummaryInfoSetPropertyA},
    {"#152", (void*)&msi_SummaryInfoSetPropertyA},
    {"MsiSummaryInfoSetPropertyW", (void*)&msi_SummaryInfoSetPropertyW},
    {"#153", (void*)&msi_SummaryInfoSetPropertyW},
    // UI / logging (real stored state).
    {"MsiSetExternalUIA", (void*)&msi_SetExternalUIA},
    {"#136", (void*)&msi_SetExternalUIA},
    {"MsiSetExternalUIW", (void*)&msi_SetExternalUIW},
    {"#137", (void*)&msi_SetExternalUIW},
    {"MsiSetExternalUIRecord", (void*)&msi_SetExternalUIRecord},
    {"#281", (void*)&msi_SetExternalUIRecord},
    {"MsiSetInternalUI", (void*)&msi_SetInternalUI},
    {"#141", (void*)&msi_SetInternalUI},
    {"MsiEnableLogA", (void*)&msi_EnableLogA},
    {"#168", (void*)&msi_EnableLogA},
    {"MsiEnableLogW", (void*)&msi_EnableLogW},
    {"#169", (void*)&msi_EnableLogW},
};

int trt_bridge_register_msi(void) {
  trt_module_register("msi.dll", TRT_ROUTE_BUILTIN, k_msi_fns,
                      (int)(sizeof(k_msi_fns) / sizeof(k_msi_fns[0])));
  return 0;
}

// Test-only hooks (SysV).
int trt_msi_test_live_handles(void) { return (int)live_handle_count(); }
void trt_msi_test_close_all(void) { free_all_handles(); }

}  // extern "C"
