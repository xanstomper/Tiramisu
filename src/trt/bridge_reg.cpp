// tiramisu/src/trt/bridge_reg.cpp
// A virtual registry for the guest (see bridge_reg.h).
//
// Shape:
//   HKEY roots        HKCR / HKCU / HKLM / HKU / HKCC (Windows' fixed values)
//   key nodes         name + parent + child list + value list
//   value nodes       name + type + bytes
//
// Persistence: a flat text hive on the guest's C: drive, rewritten after
// every write (the hive is small; games write a handful of keys). The
// rewrite is atomic: write a sibling temp file, flush+sync, rename over
// the hive, so a crash/power loss mid-write keeps the previous hive
// instead of truncating the only copy.
//
// Handle model: the root keys use Windows' real handle values (0x80000000
// + index), opened keys get allocated handles from the same table, so the
// guest can pass them back like real HKEYs.
#include "bridge_reg.h"
#include "bridge_crypt32.h"
#include "images.h"
#include "thunk.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <io.h>
#else
#  include <unistd.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <ctime>
#include <string>
#include <vector>

extern "C" {
int TRT_STDCALL trt_SetEvent(u64 handle);
const char* trt_gap_env_get(const char* name);
}

namespace {

// R14_ADVAPI_MARKER
// ---- registry error codes the guest checks ----
constexpr int REG_SUCCESS = 0;
constexpr int REG_ERROR_FILE_NOT_FOUND = 2;
constexpr int REG_ERROR_ACCESS_DENIED = 5;
constexpr int REG_ERROR_INVALID_HANDLE = 6;
constexpr int REG_ERROR_NOT_ENOUGH_MEMORY = 8;
constexpr int REG_ERROR_NO_MORE_ITEMS = 259;
constexpr int REG_ERROR_MORE_DATA = 234;

// ---- value types ----
constexpr u32 TRT_REG_SZ = 1;
constexpr u32 TRT_REG_EXPAND_SZ = 2;
constexpr u32 TRT_REG_BINARY = 3;
constexpr u32 TRT_REG_DWORD = 4;
constexpr u32 TRT_REG_QWORD = 11;

// Caps (2026-12-22 hardening). The old REG_MAX_KEYS 256 / REG_MAX_VALUES
// 512 defines were never enforced -- the real limits were the fixed name
// buffers (key 192, value 128), 256-char path buffers, a 64-entry hive
// traversal stack, ~1KB of persisted value data, and 128 handles.
// Installer-class guests hit all of those. Now: key name = Windows' own
// 255-char limit, value name 512 (Windows allows 16383; names that long
// do not occur in installers and 512 keeps per-value nodes small), guest
// key path 1024, handles 1024, value data 16MiB (persisted in full --
// previously hex truncation silently cut values at ~1023 bytes). Key and
// value COUNTS stay uncapped by design: nodes are heap-allocated and
// allocation failure is reported, which beats an artificial ceiling a
// big installer tree would hit while memory is plentiful.
constexpr size_t REG_MAX_KEY_NAME = 256;    // incl. NUL (Windows: 255)
constexpr size_t REG_MAX_VALUE_NAME = 512;  // incl. NUL
constexpr size_t REG_MAX_PATH = 1024;       // incl. NUL, guest key path
constexpr u32 REG_MAX_VALUE_DATA = 16u * 1024u * 1024u;
#define REG_MAX_HANDLES 1024

struct reg_value {
  char name[REG_MAX_VALUE_NAME];
  u32 type;
  u32 size;
  u8* data;
  reg_value* next;
};

struct reg_key {
  char name[REG_MAX_KEY_NAME];
  struct reg_key* parent;
  reg_key* child;
  reg_key* next_sibling;
  reg_value* values;
  reg_value* last_value;
  u32 child_count;
  u32 value_count;
  bool is_root;
};


// Windows' predefined HKEY values (winreg.h). The old table put
// HKEY_CURRENT_CONFIG at 0x80000004, but that value is
// HKEY_PERFORMANCE_DATA; HKCC is 0x80000005. A guest opening HKCC (Source
// engine does at startup) therefore got ERROR_INVALID_HANDLE (6).
constexpr int REG_ROOT_COUNT = 7;
enum {
  REG_ROOT_CLASSES = 0,
  REG_ROOT_CURRENT_USER = 1,
  REG_ROOT_LOCAL_MACHINE = 2,
  REG_ROOT_USERS = 3,
  REG_ROOT_CURRENT_CONFIG = 4,
  REG_ROOT_PERFORMANCE_DATA = 5,
  REG_ROOT_CURRENT_USER_LOCAL_SETTINGS = 6,
};
reg_key g_roots[REG_ROOT_COUNT];
const char* g_root_names[REG_ROOT_COUNT] = {
    "HKEY_CLASSES_ROOT",
    "HKEY_CURRENT_USER",
    "HKEY_LOCAL_MACHINE",
    "HKEY_USERS",
    "HKEY_CURRENT_CONFIG",
    "HKEY_PERFORMANCE_DATA",
    "HKEY_CURRENT_USER_LOCAL_SETTINGS"};
const u32 g_root_handles[REG_ROOT_COUNT] = {
    0x80000000u, 0x80000001u, 0x80000002u, 0x80000003u,
    0x80000005u, 0x80000004u, 0x80000007u};
// HKEY_PERFORMANCE_DATA is a live pseudo-key, not a persisted hive.
const bool g_root_persistent[REG_ROOT_COUNT] = {
    true, true, true, true, true, false, true};

reg_key* g_open_keys[REG_MAX_HANDLES];
u32 g_handle_count = 0;
// Serializes the handle table: a multithreaded guest (Source/Steam use
// several threads) used to race two opens into the same free slot, which
// turned a later close into ERROR_INVALID_HANDLE for the other thread.
std::mutex g_reg_handle_mu;
std::mutex g_reg_load_mu;
std::mutex g_reg_write_mu;
// the root handles are 0x80000000..0x80000007 (Windows' fixed values), so
// opened keys must start above them or a handle would mean two things
constexpr u32 REG_FIRST_HANDLE = 0x80000100u;

u16 g_hive_path[260] = {0};
bool g_hive_loaded = false;
bool g_hive_dirty = false;

// R14: one-shot registry change watches. A watch fires (signals the guest
// event, or wakes the synchronous waiter) on the first matching mutation
// made through this bridge in this process -- value set/delete is
// REG_NOTIFY_CHANGE_LAST_SET (4), subkey create/delete is
// REG_NOTIFY_CHANGE_NAME (1). After firing the watch is gone, exactly like
// Windows: the caller must re-register. Mutations by another process are
// not observable here (the hive is per-process until flushed), so no
// cross-process notification is claimed.
struct reg_watch {
  bool used = false;
  reg_key* key = nullptr;
  bool subtree = false;
  u32 filter = 0;
  void* event = nullptr;
  std::atomic<bool> fired{false};
};
reg_watch g_reg_watches[32];
std::mutex g_reg_watch_mu;

void reg_notify_change(reg_key* changed, u32 kind) {
  if (!changed) return;
  std::lock_guard<std::mutex> guard(g_reg_watch_mu);
  for (auto& w : g_reg_watches) {
    if (!w.used || !(w.filter & kind)) continue;
    bool hit = (changed == w.key);
    if (!hit && w.subtree) {
      for (reg_key* a = changed->parent; a; a = a->parent) {
        if (a == w.key) { hit = true; break; }
      }
    }
    if (!hit) continue;
    w.used = false;
    w.fired.store(true);
    if (w.event) trt_SetEvent((u64)(uintptr_t)w.event);
  }
}

// ------------------------------------------------------------------ helpers

// Registry key/value names are case-insensitive on Windows
// (case-preserving): Software\\Foo and SOFTWARE\\foo are one key.
bool reg_ieq(const char* a, const char* b) {
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
    ++a; ++b;
  }
  return *a == *b;
}

reg_key* find_child(reg_key* parent, const char* name) {
  for (reg_key* k = parent->child; k; k = k->next_sibling)
    if (reg_ieq(k->name, name)) return k;
  return nullptr;
}

reg_key* create_child(reg_key* parent, const char* name) {
  reg_key* k = (reg_key*)calloc(1, sizeof(reg_key));
  if (!k) return nullptr;
  snprintf(k->name, sizeof(k->name), "%s", name);
  k->parent = parent;
  k->next_sibling = parent->child;
  parent->child = k;
  ++parent->child_count;
  reg_notify_change(parent, 1u);  // REG_NOTIFY_CHANGE_NAME
  return k;
}

reg_value* find_value(reg_key* key, const char* name) {
  for (reg_value* v = key->values; v; v = v->next)
    if (reg_ieq(v->name, name)) return v;
  return nullptr;
}

// split a buffer on a separator into fields (portable: no strtok_r/strtok_s)
int split_fields(char* line, char** fields, int max_fields, char sep) {
  int n = 0;
  char* p = line;
  while (n < max_fields) {
    fields[n++] = p;
    char* s = strchr(p, sep);
    if (!s) break;
    *s = 0;
    p = s + 1;
  }
  for (int i = 0; i < n; ++i) {
    size_t l = strlen(fields[i]);
    while (l && (fields[i][l - 1] == '\n' || fields[i][l - 1] == '\r'))
      fields[i][--l] = 0;
  }
  return n;
}

// path lookup: "Software\Foo\Bar" under a root
reg_key* open_path(reg_key* root, const char* path, bool create) {
  reg_key* cur = root;
  char buf[REG_MAX_PATH];
  snprintf(buf, sizeof(buf), "%s", path);
  char* fields[128];
  const int n = split_fields(buf, fields, 128, '\\');
  for (int fi = 0; fi < n; ++fi) {
    char* tok = fields[fi];
    if (!*tok) continue;
    reg_key* next = find_child(cur, tok);
    if (!next) {
      if (!create) return nullptr;
      next = create_child(cur, tok);
      if (!next) return nullptr;
    }
    cur = next;
  }
  return cur;
}

// A guest can spell a 32-bit HKEY in either of the forms a compiler emits:
// the plain value (zero-extended) or the Windows LONG->pointer widening
// (0xFFFFFFFF8000xxxx). Anything else is not a registry handle.
bool widened_handle_low(u64 h, u32* low) {
  const u32 v = (u32)h;
  if (h == v || h == (u64)(i64)(i32)v) {
    *low = v;
    return true;
  }
  return false;
}

reg_key* root_for_handle(u64 h) {
  u32 low = 0;
  if (!widened_handle_low(h, &low)) return nullptr;
  for (int i = 0; i < REG_ROOT_COUNT; ++i)
    if (low == g_root_handles[i]) return &g_roots[i];
  // HKEY_PERFORMANCE_TEXT / HKEY_PERFORMANCE_NLSTEXT are alternate
  // spellings of the same live performance pseudo-key.
  if (low == 0x80000050u || low == 0x80000060u)
    return &g_roots[REG_ROOT_PERFORMANCE_DATA];
  return nullptr;
}

// Sign-extended (0xFFFFFFFF8000xxxx) form of an issued handle -> its real value.
u64 canon_issued_handle(u64 h) {
  u32 low = 0;
  return widened_handle_low(h, &low) ? low : h;
}

reg_key* key_for_handle(u64 h) {
  reg_key* root = root_for_handle(h);
  if (root) return root;
  // Issued handles (0x80000100+) have bit 31 set, like the predefined roots,
  // so a guest that round-trips one through a signed 32-bit LONG hands back
  // the sign-extended form. Accept it the way root_for_handle does.
  h = canon_issued_handle(h);
  std::lock_guard<std::mutex> guard(g_reg_handle_mu);
  if (h >= REG_FIRST_HANDLE && h < REG_FIRST_HANDLE + REG_MAX_HANDLES)
    return g_open_keys[h - REG_FIRST_HANDLE];
  return nullptr;
}

u64 allocate_handle(reg_key* key) {
  std::lock_guard<std::mutex> guard(g_reg_handle_mu);
  for (u32 i = 0; i < g_handle_count; ++i) {
    if (g_open_keys[i]) continue;
    g_open_keys[i] = key;
    return REG_FIRST_HANDLE + i;
  }
  if (g_handle_count >= REG_MAX_HANDLES) return 0;
  g_open_keys[g_handle_count] = key;
  return REG_FIRST_HANDLE + g_handle_count++;
}

// ------------------------------------------------------------------ storage

bool set_value(reg_key* key, const char* name, u32 type, const void* data,
               u32 size) {
  if (!key || size > REG_MAX_VALUE_DATA) return false;
  reg_value* v = find_value(key, name);
  if (!v) {
    v = (reg_value*)calloc(1, sizeof(reg_value));
    if (!v) return false;
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->next = nullptr;
    if (key->last_value) key->last_value->next = v;
    else key->values = v;
    key->last_value = v;
    ++key->value_count;
  }
  u8* copy = (u8*)malloc(size ? size : 1);
  if (!copy) return false;
  if (data && size) memcpy(copy, data, size);
  free(v->data);
  v->data = copy;
  v->type = type;
  v->size = size;
  g_hive_dirty = true;
  reg_notify_change(key, 4u);  // REG_NOTIFY_CHANGE_LAST_SET
  return true;
}

void delete_value(reg_key* key, const char* name) {
  reg_value* prev = nullptr;
  for (reg_value* v = key->values; v; prev = v, v = v->next) {
    if (!reg_ieq(v->name, name)) continue;
    if (prev) prev->next = v->next;
    else key->values = v->next;
    if (key->last_value == v) key->last_value = prev;
    free(v->data);
    free(v);
    --key->value_count;
    g_hive_dirty = true;
    reg_notify_change(key, 4u);  // REG_NOTIFY_CHANGE_LAST_SET
    return;
  }
}

// ------------------------------------------------------------- persistence

void host_path_of_hive(char* out, size_t cap, int for_write = 0) {
  out[0] = 0;
  if (!g_hive_path[0]) {
    static const u16 k_def_hive[] = {'c', ':', '\\', 'r', 'e', 'g', 'i', 's', 't', 'r', 'y', '.', 'h', 'i', 'v', 'e', 0};
    for (size_t i = 0; i < sizeof(k_def_hive) / sizeof(k_def_hive[0]); ++i)
      g_hive_path[i] = k_def_hive[i];
  }
  if (trt_vfs_resolve_utf16_rw(g_hive_path, for_write, out, cap) != 0) return;
}

// full path of a key under its root ("Software\\Tiramisu", "" for a root)
bool key_path(reg_key* k, char* out, size_t cap) {
  std::vector<const char*> parts;
  for (reg_key* p = k; p && !p->is_root; p = p->parent)
    parts.push_back(p->name);
  const int n = (int)parts.size();
  out[0] = 0;
  for (int j = n - 1; j >= 0; --j) {  // parts[] is leaf-first
    if (out[0]) strncat(out, "\\", cap - strlen(out) - 1);
    strncat(out, parts[j], cap - strlen(out) - 1);
  }
  return true;
}


// ---- WOW64 registry redirection -------------------------------------------
// A 32-bit guest's HKLM\SOFTWARE\<x> is HKLM\SOFTWARE\WOW6432Node\<x> on
// Windows; without this, PE32 titles miss their own installer keys (only
// the seeded Steam path existed in the 32-bit view). View selection:
// KEY_WOW64_32KEY (0x200) forces the 32-bit view, KEY_WOW64_64KEY (0x100)
// the 64-bit view, otherwise the main guest image's bitness decides.
// Scope, matching Windows: only HKLM\SOFTWARE is redirected (HKCU is
// shared apart from Classes subkeys we do not model; HKLM\SYSTEM etc.
// are shared), an already-redirected path is never double-redirected,
// and the documented shared subkeys below stay in the 64-bit view.
// Internal callers (seeds, hive load) use open_path directly with
// physical paths and are never redirected; the hive therefore stores
// physical paths and old hives load unchanged.
// path == prefix, or path is under prefix\  (case-insensitive)
bool reg_path_at_or_under(const char* path, const char* prefix) {
  const size_t n = strlen(prefix);
  for (size_t i = 0; i < n; ++i) {
    char ca = path[i], cb = prefix[i];
    if (!ca) return false;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return path[n] == 0 || path[n] == '\\';
}
bool reg_wow64_shared(const char* rel) {  // rel is under the SOFTWARE key
  static const char* const k_shared[] = {
      "Microsoft\\COM3", "Microsoft\\Cryptography\\Calais", "Microsoft\\CTF",
      "Microsoft\\DFS", "Microsoft\\Driver Signing",
      "Microsoft\\Non-Driver Signing", "Microsoft\\EnterpriseCertificates",
      "Microsoft\\EventSystem", "Microsoft\\MSMQ", "Microsoft\\RAS",
      "Microsoft\\RPC", "Microsoft\\SystemCertificates",
      "Microsoft\\TermServLicensing", "Microsoft\\TransactionServer",
      "Microsoft\\Windows\\CurrentVersion\\Control Panel\\Cursors\\Schemes",
      "Microsoft\\Windows\\CurrentVersion\\Explorer\\AutoplayHandlers",
      "Microsoft\\Windows\\CurrentVersion\\Group Policy",
      "Microsoft\\Windows\\CurrentVersion\\Policies",
      "Microsoft\\Windows\\CurrentVersion\\PreviewHandlers",
      "Microsoft\\Windows\\CurrentVersion\\Setup",
      "Microsoft\\Windows NT\\CurrentVersion\\FontDpi",
      "Microsoft\\Windows NT\\CurrentVersion\\Fonts",
      "Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes",
      "Microsoft\\Windows NT\\CurrentVersion\\Gre_Initialize",
      "Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options",
      "Microsoft\\Windows NT\\CurrentVersion\\LanguagePack",
      "Microsoft\\Windows NT\\CurrentVersion\\Network",
      "Microsoft\\Windows NT\\CurrentVersion\\Perflib",
      "Microsoft\\Windows NT\\CurrentVersion\\Ports",
      "Microsoft\\Windows NT\\CurrentVersion\\Print",
      "Microsoft\\Windows NT\\CurrentVersion\\ProfileList",
      "Microsoft\\Windows NT\\CurrentVersion\\Time Zones",
  };
  for (const char* p : k_shared)
    if (reg_path_at_or_under(rel, p)) return true;
  return false;
}
bool reg_guest_is_32bit() {
  const trt_image* img = trt_images_first();
  return img && img->is_pe32;
}
// Guest-facing open/create: applies WOW64 redirection, then open_path.
reg_key* open_guest_path(reg_key* base, const char* path, bool create,
                         u32 sam) {
  if (!base) return nullptr;
  if (!path || !path[0]) return base;
  reg_key* root = base;
  while (root->parent) root = root->parent;
  if (root != &g_roots[2]) return open_path(base, path, create);  // HKLM only
  const bool view32 = (sam & 0x200u) ? true
                      : (sam & 0x100u) ? false
                                       : reg_guest_is_32bit();
  if (!view32) return open_path(base, path, create);
  char base_path[REG_MAX_PATH];
  key_path(base, base_path, sizeof(base_path));
  std::string full = base_path;
  if (!full.empty()) full += '\\';
  full += path;
  if (!reg_path_at_or_under(full.c_str(), "SOFTWARE"))
    return open_path(base, path, create);
  if (reg_path_at_or_under(full.c_str(), "SOFTWARE\\WOW6432Node"))
    return open_path(base, path, create);  // already in the 32-bit view
  const char* rel = full.c_str() + 8;      // after "SOFTWARE"
  if (*rel == '\\') ++rel;
  if (*rel && reg_wow64_shared(rel)) return open_path(base, path, create);
  std::string redirected = "SOFTWARE\\WOW6432Node";
  if (*rel) { redirected += '\\'; redirected += rel; }
  return open_path(&g_roots[2], redirected.c_str(), create);
}

// hex-encode everything that is not a plain number, so UTF-16 strings and
// binary blobs survive the round trip. Dynamic: the old fixed 2048-char
// buffer silently truncated persisted values at ~1023 bytes.
bool hex_encode(const u8* data, u32 size, std::string* out) {
  static const char k_hex[] = "0123456789abcdef";
  out->clear();
  out->reserve((size_t)size * 2);
  for (u32 i = 0; i < size; ++i) {
    out->push_back(k_hex[data[i] >> 4]);
    out->push_back(k_hex[data[i] & 15]);
  }
  return true;
}

bool hex_decode(const char* hex, u8* out, size_t cap, u32* size) {
  const size_t len = strlen(hex);
  if (len % 2) return false;
  u32 n = 0;
  for (size_t i = 0; i + 1 < len; i += 2) {
    if (n + 1 > cap) return false;
    char pair[3] = {hex[i], hex[i + 1], 0};
    out[n++] = (u8)strtoul(pair, nullptr, 16);
  }
  *size = n;
  return true;
}

void write_hive() {
  std::lock_guard<std::mutex> guard(g_reg_write_mu);
  char host[1024];
  host_path_of_hive(host, sizeof(host), 1);
  if (!host[0]) return;
  // Atomic replace: sibling temp + flush/sync + rename. A crash at any
  // point leaves either the old hive or the new one, never a truncated
  // mix. The temp name is fixed (single guest process owns the hive);
  // a stale temp from a crashed write is simply overwritten next time.
  std::string tmp = std::string(host) + ".tmp";
  FILE* f = fopen(tmp.c_str(), "wb");
  if (!f) return;  // keep g_hive_dirty: a later flush retries
  bool ok = fprintf(f, "# tiramisu registry hive v1\n") >= 0;
  for (int i = 0; ok && i < REG_ROOT_COUNT; ++i) {
    if (!g_root_persistent[i]) continue;
    // Explicit stack, unbounded: the old 64-entry stack silently dropped
    // subtrees (and their values) once a root grew past it.
    std::vector<reg_key*> stack;
    stack.push_back(&g_roots[i]);
    while (ok && !stack.empty()) {
      reg_key* k = stack.back();
      stack.pop_back();
      for (reg_key* c = k->child; c; c = c->next_sibling)
        stack.push_back(c);
      if (!k->values) continue;
      char path[REG_MAX_PATH];
      key_path(k, path, sizeof(path));
      for (reg_value* v = k->values; v && ok; v = v->next) {
        std::string data;
        hex_encode(v->data, v->size, &data);
        ok = fprintf(f, "k\t%s\t%s\t%s\t%u\t%s\n", g_root_names[i], path,
                     v->name, v->type, data.c_str()) >= 0;
      }
    }
  }
  if (ok && fflush(f) != 0) ok = false;
  if (ok) {
#if defined(_WIN32)
    if (_commit(_fileno(f)) != 0) ok = false;
#else
    if (fsync(fileno(f)) != 0) ok = false;
#endif
  }
  if (fclose(f) != 0) ok = false;
  if (!ok) {
    remove(tmp.c_str());
    return;  // previous hive intact; dirty stays set for a retry
  }
#if defined(_WIN32) && !defined(TIRAMISU_UWP_HOST)
  ok = MoveFileExA(tmp.c_str(), host,
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#elif defined(_WIN32)
  // UWP: no MoveFileExA in the app container (same constraint as
  // steam_auth's write_private). Remove+rename keeps the temp-complete
  // property; the window where the hive name is absent is one rename.
  remove(host);
  ok = rename(tmp.c_str(), host) == 0;
#else
  ok = rename(tmp.c_str(), host) == 0;
#endif
  if (!ok) {
    remove(tmp.c_str());
    return;
  }
  g_hive_dirty = false;
}

// ---- well-known key seeds ------------------------------------------------
// Games probe a few keys at startup and treat FILE_NOT_FOUND as "Steam /
// DirectX / Windows is broken" (or worse, as a signal to install things).
// Seed them with plausible values; the persisted hive (loaded after this)
// overwrites any seed the user or a game already set for real, and a seed
// never overwrites a value already present.
void seed_sz(reg_key* key, const char* name, const char* utf8) {
  if (!key || find_value(key, name)) return;
  // REG_SZ is stored as raw UTF-16LE bytes incl. the terminating NUL
  u16 w[256];
  size_t n = 0;
  for (; utf8[n] && n + 1 < sizeof(w) / sizeof(w[0]); ++n)
    w[n] = (u16)(u8)utf8[n];
  w[n] = 0;
  set_value(key, name, TRT_REG_SZ, w, (u32)((n + 1) * 2));
}

void seed_binary(reg_key* key, const char* name, const u8* data, u32 size) {
  if (!key || find_value(key, name)) return;
  set_value(key, name, TRT_REG_BINARY, data, size);
}

void seed_dword(reg_key* key, const char* name, u32 val) {
  if (!key || find_value(key, name)) return;
  set_value(key, name, TRT_REG_DWORD, &val, sizeof(val));
}

void seed_registry() {
  reg_key* hkcu = &g_roots[1];  // HKEY_CURRENT_USER
  reg_key* hklm = &g_roots[2];  // HKEY_LOCAL_MACHINE
  // Valve\Steam: install path + active client process that Steamworks SDK probes
  reg_key* steam = open_path(hklm, "SOFTWARE\\Valve\\Steam", true);
  seed_sz(steam, "InstallPath", "C:\\Program Files (x86)\\Steam");
  seed_sz(steam, "SteamPath", "C:\\Program Files (x86)\\Steam");
  seed_sz(steam, "Language", "english");
  reg_key* steam32 = open_path(hklm, "SOFTWARE\\WOW6432Node\\Valve\\Steam", true);
  seed_sz(steam32, "InstallPath", "C:\\Program Files (x86)\\Steam");
  seed_sz(steam32, "SteamPath", "C:\\Program Files (x86)\\Steam");
  reg_key* cu_steam = open_path(hkcu, "Software\\Valve\\Steam", true);
  seed_sz(cu_steam, "SteamPath", "C:\\Program Files (x86)\\Steam");
  seed_sz(cu_steam, "SteamExe", "C:\\Program Files (x86)\\Steam\\steam.exe");
  seed_sz(cu_steam, "Language", "english");
  reg_key* active = open_path(hkcu, "Software\\Valve\\Steam\\ActiveProcess", true);
  seed_dword(active, "Pid", 1234u);
  seed_dword(active, "ActiveUser", 1u);
  seed_sz(active, "SteamClientDll", "C:\\Program Files (x86)\\Steam\\steamclient.dll");
  seed_sz(active, "SteamClientDll64", "C:\\Program Files (x86)\\Steam\\steamclient64.dll");
  seed_sz(active, "Universe", "Public");
  // Windows\CurrentVersion: matches the GetVersionExW personality (10.0.19045)
  reg_key* cv =
      open_path(hklm, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion", true);
  seed_sz(cv, "ProductName", "Windows 10 Pro");
  seed_sz(cv, "CurrentVersion", "6.3");
  seed_sz(cv, "CurrentBuild", "19045");
  seed_sz(cv, "DisplayVersion", "22H2");
  seed_sz(cv, "ProgramFilesDir", "C:\\Program Files");
  seed_sz(cv, "ProgramFilesDir (x86)", "C:\\Program Files (x86)");
  seed_sz(cv, "CommonFilesDir", "C:\\Program Files\\Common Files");
  seed_sz(cv, "CommonFilesDir (x86)", "C:\\Program Files (x86)\\Common Files");
  // DirectX: the 9.0c version stamp D3D9-era engines check
  reg_key* dx = open_path(hklm, "SOFTWARE\\Microsoft\\DirectX", true);
  seed_sz(dx, "Version", "4.09.00.0904");
  const u8 installed_version[8] = {0, 0, 0, 9, 0, 0, 0, 0};
  seed_binary(dx, "InstalledVersion", installed_version,
              sizeof(installed_version));
  // WOW64 mirrors: a 32-bit guest is redirected under WOW6432Node (see
  // open_guest_path), so the seeds it probes must exist in that view too
  // or redirection would *remove* ProductName/DirectX from PE32 titles.
  // (Valve\\Steam already has its WOW6432Node seed above.)
  reg_key* cv32 = open_path(
      hklm, "SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion", true);
  seed_sz(cv32, "ProductName", "Windows 10 Pro");
  seed_sz(cv32, "CurrentVersion", "6.3");
  seed_sz(cv32, "CurrentBuild", "19045");
  seed_sz(cv32, "DisplayVersion", "22H2");
  seed_sz(cv32, "ProgramFilesDir", "C:\\Program Files (x86)");
  seed_sz(cv32, "CommonFilesDir", "C:\\Program Files (x86)\\Common Files");
  reg_key* dx32 =
      open_path(hklm, "SOFTWARE\\WOW6432Node\\Microsoft\\DirectX", true);
  seed_sz(dx32, "Version", "4.09.00.0904");
  seed_binary(dx32, "InstalledVersion", installed_version,
              sizeof(installed_version));
  // HKEY_CURRENT_CONFIG mirrors the CurrentVersion values on Windows; some
  // engine startup code reads display/profile data through this root.
  reg_key* hkcc = &g_roots[REG_ROOT_CURRENT_CONFIG];
  reg_key* cc_cv = open_path(
      hkcc, "Software\\Microsoft\\Windows\\CurrentVersion", true);
  seed_sz(cc_cv, "ProductName", "Windows 10 Pro");
  seed_sz(cc_cv, "CurrentVersion", "6.3");
  seed_sz(cc_cv, "CurrentBuild", "19045");
  seed_sz(cc_cv, "DisplayVersion", "22H2");
  seed_sz(cc_cv, "ProgramFilesDir", "C:\\Program Files");
  seed_sz(cc_cv, "CommonFilesDir", "C:\\Program Files\\Common Files");
}

void load_hive() {
  std::lock_guard<std::mutex> guard(g_reg_load_mu);
  if (g_hive_loaded) return;
  g_hive_loaded = true;
  for (int i = 0; i < REG_ROOT_COUNT; ++i) {
    memset(&g_roots[i], 0, sizeof(g_roots[i]));
    snprintf(g_roots[i].name, sizeof(g_roots[i].name), "%s", g_root_names[i]);
    g_roots[i].is_root = true;
  }
  seed_registry();  // before the persisted hive: real values win over seeds
  char host[1024];
  host_path_of_hive(host, sizeof(host), 0);
  if (!host[0]) return;
  FILE* f = fopen(host, "rb");
  if (!f) return;
  // Dynamic line: values up to REG_MAX_VALUE_DATA hex-encode to 32MiB of
  // text; the old 4096-char line / 2048-byte buffer dropped them.
  std::string line_storage;
  char chunk[4096];
  auto next_line = [&]() -> char* {
    line_storage.clear();
    while (fgets(chunk, sizeof(chunk), f)) {
      line_storage += chunk;
      if (!line_storage.empty() && line_storage.back() == '\n') break;
      if (line_storage.size() > (size_t)REG_MAX_VALUE_DATA * 2 + 4096)
        break;  // corrupt/oversized line: split_fields will reject it
    }
    return line_storage.empty() ? nullptr : line_storage.data();
  };
  while (char* line = next_line()) {
    if (line[0] == '#' || line[0] == '\n') continue;
    char* f[8];
    const int nf = split_fields(line, f, 8, '\t');
    if (nf < 6) continue;
    if (strcmp(f[0], "k") != 0) continue;
    const char* root_name = f[1];
    const char* path = f[2];
    const char* vname = f[3];
    const char* type_s = f[4];
    const char* data_s = f[5];
    if (!root_name || !path || !vname || !type_s || !data_s) continue;
    int ri = -1;
    for (int i = 0; i < REG_ROOT_COUNT; ++i)
      if (strcmp(g_root_names[i], root_name) == 0) ri = i;
    if (ri < 0) continue;
    reg_key* key = open_path(&g_roots[ri], path, true);
    if (!key) continue;
    const u32 type = (u32)strtoul(type_s, nullptr, 10);
    std::vector<u8> buf_storage(strlen(data_s) / 2 + 8);
    u8* buf = buf_storage.data();
    u32 size = 0;
    const size_t numeric_size = type == TRT_REG_DWORD ? sizeof(u32)
                              : type == TRT_REG_QWORD ? sizeof(u64) : 0;
    // write_hive stores numeric values as little-endian hex bytes too.
    // Continue accepting older decimal entries without the full hex width.
    if (numeric_size && strlen(data_s) != numeric_size * 2) {
      char* end = nullptr;
      const u64 number = strtoull(data_s, &end, 10);
      if (end == data_s || *end != '\0') continue;
      size = static_cast<u32>(numeric_size);
      memcpy(buf, &number, size);
    } else if (!hex_decode(data_s, buf, buf_storage.size(), &size)) {
      continue;
    }
    set_value(key, vname, type, buf, size);
  }
  fclose(f);
  g_hive_dirty = false;
}

// ------------------------------------------------------------- the functions

[[maybe_unused]] u32 reg_strlen(const u16* s) {
  u32 n = 0;
  while (s && s[n]) ++n;
  return n;
}

void reg_to_utf8(const u16* in, char* out, size_t cap) {
  size_t o = 0;
  for (size_t i = 0; in && in[i] && o + 1 < cap; ++i) {
    if (in[i] < 0x80) out[o++] = (char)in[i];
    else if (in[i] < 0x800) {
      if (o + 2 >= cap) break;
      out[o++] = (char)(0xC0 | (in[i] >> 6));
      out[o++] = (char)(0x80 | (in[i] & 0x3F));
    } else {
      if (o + 3 >= cap) break;
      out[o++] = (char)(0xE0 | (in[i] >> 12));
      out[o++] = (char)(0x80 | ((in[i] >> 6) & 0x3F));
      out[o++] = (char)(0x80 | (in[i] & 0x3F));
    }
  }
  out[o] = 0;
}

} // namespace

extern "C" {

void trt_registry_set_hive_path(const u16* guest_path) {
  std::lock_guard<std::mutex> guard(g_reg_load_mu);
  for (int i = 0; i < 260 && guest_path && guest_path[i]; ++i)
    g_hive_path[i] = guest_path[i];
  g_hive_loaded = false;
}

int TRT_GUEST_ABI trt_RegOpenKeyExW(u64 hkey, const u16* subkey, u32 options,
                                    u32 sam, void** out) {
  (void)options;
  load_hive();
  reg_key* root = key_for_handle(hkey);
  if (!out) return 87;  // ERROR_INVALID_PARAMETER
  if (!root) {
    char sk[96];
    reg_to_utf8(subkey, sk, sizeof(sk));
    char line[256];
    snprintf(line, sizeof(line),
             "advapi32: RegOpenKeyEx -> ERROR_INVALID_HANDLE hkey=0x%llx subkey=\"%.80s\"",
             (unsigned long long)hkey, sk);
    trt_core_log(line);
    return REG_ERROR_INVALID_HANDLE;
  }
  char path[REG_MAX_PATH];
  reg_to_utf8(subkey, path, sizeof(path));
  reg_key* key = path[0] ? open_guest_path(root, path, false, sam) : root;
  if (!key) {
    // Wine/Windows: opening a missing key with KEY_WOW64_* etc. still fails
    return REG_ERROR_FILE_NOT_FOUND;
  }
  const u64 handle = allocate_handle(key);
  if (!handle) return REG_ERROR_NOT_ENOUGH_MEMORY;
  *out = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegCreateKeyExW(u64 hkey, const u16* subkey, u32 reserved,
                                       void* cls, u32 options, u32 sam,
                                       void* security, void** out, u32* disposition) {
  // The private hive has no ACL inheritance or key class metadata.
  if (reserved) return 87;
  if (security) return 50;  // ERROR_NOT_SUPPORTED
  (void)cls; (void)options;
  load_hive();
  reg_key* root = key_for_handle(hkey);
  if (!out) return 87;  // ERROR_INVALID_PARAMETER
  if (!root) {
    char line[160];
    snprintf(line, sizeof(line),
             "advapi32: RegCreateKeyEx -> ERROR_INVALID_HANDLE hkey=0x%llx",
             (unsigned long long)hkey);
    trt_core_log(line);
    return REG_ERROR_INVALID_HANDLE;
  }
  char path[REG_MAX_PATH];
  reg_to_utf8(subkey, path, sizeof(path));
  reg_key* existing = path[0] ? open_guest_path(root, path, false, sam) : root;
  reg_key* key = existing;
  if (!key) {
    key = open_guest_path(root, path, true, sam);
    if (!key) return REG_ERROR_ACCESS_DENIED;
    if (disposition) *disposition = 1;  // REG_CREATED_NEW_KEY
    g_hive_dirty = true;
  } else if (disposition) {
    *disposition = 2;  // REG_OPENED_EXISTING_KEY
  }
  const u64 handle = allocate_handle(key);
  if (!handle) return REG_ERROR_NOT_ENOUGH_MEMORY;
  *out = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
  write_hive();
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegQueryValueExW(u64 hkey, const u16* name, u32* reserved,
                                       u32* type, u8* data, u32* lpcbData) {
  (void)reserved;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  char vname[REG_MAX_VALUE_NAME];
  reg_to_utf8(name, vname, sizeof(vname));
  char line[256];
  snprintf(line, sizeof(line), "trt: RegQueryValueExW(hkey=0x%llx, '%s') key=%p",
           (unsigned long long)hkey, vname, (void*)key);
  trt_core_log(line);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  reg_value* v = find_value(key, vname);
  if (!v) return REG_ERROR_FILE_NOT_FOUND;
  if (type) *type = v->type;
  const u32 capacity = lpcbData && data ? *lpcbData : 0;
  if (lpcbData) *lpcbData = v->size;
  if (!data) return REG_SUCCESS;
  if (capacity < v->size) return REG_ERROR_MORE_DATA;
  memcpy(data, v->data, v->size);
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegSetValueExW(u64 hkey, const u16* name, u32 reserved,
                                      u32 type, const u8* data, u32 cbData) {
  (void)reserved;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  char vname[REG_MAX_VALUE_NAME];
  reg_to_utf8(name, vname, sizeof(vname));
  if (cbData > REG_MAX_VALUE_DATA) return 87;  // ERROR_INVALID_PARAMETER
  if (!set_value(key, vname, type, data, cbData))
    return REG_ERROR_NOT_ENOUGH_MEMORY;
  write_hive();
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegDeleteValueW(u64 hkey, const u16* name) {
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  char vname[REG_MAX_VALUE_NAME];
  reg_to_utf8(name, vname, sizeof(vname));
  if (!find_value(key, vname)) return REG_ERROR_FILE_NOT_FOUND;
  delete_value(key, vname);
  write_hive();
  return REG_SUCCESS;
}

void free_subtree(reg_key* key) {
  if (!key || key->is_root) return;
  reg_notify_change(key, 1u);  // REG_NOTIFY_CHANGE_NAME (watched key gone)
  if (key->parent) reg_notify_change(key->parent, 1u);
  while (key->child) {
    free_subtree(key->child);
  }
  if (key->parent) {
    reg_key* prev = nullptr;
    for (reg_key* c = key->parent->child; c; prev = c, c = c->next_sibling) {
      if (c == key) {
        if (prev) prev->next_sibling = c->next_sibling;
        else key->parent->child = c->next_sibling;
        --key->parent->child_count;
        break;
      }
    }
  }
  while (key->values) {
    reg_value* next = key->values->next;
    free(key->values->data);
    free(key->values);
    key->values = next;
  }
  {
    std::lock_guard<std::mutex> guard(g_reg_handle_mu);
    for (u32 i = 0; i < g_handle_count; ++i) {
      if (g_open_keys[i] == key) g_open_keys[i] = nullptr;
    }
  }
  free(key);
  g_hive_dirty = true;
}

int TRT_GUEST_ABI trt_RegDeleteKeyExW(u64 hkey, const u16* subkey, u32 sam,
                                      u32 reserved) {
  (void)reserved;
  load_hive();
  reg_key* root = key_for_handle(hkey);
  if (!root || !subkey || !subkey[0]) return REG_ERROR_INVALID_HANDLE;
  char path[REG_MAX_PATH];
  reg_to_utf8(subkey, path, sizeof(path));
  reg_key* target = open_guest_path(root, path, false, sam);
  if (!target || target->is_root) return REG_ERROR_FILE_NOT_FOUND;
  if (target->child != nullptr) return REG_ERROR_ACCESS_DENIED;
  free_subtree(target);
  write_hive();
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegDeleteKeyW(u64 hkey, const u16* subkey) {
  return trt_RegDeleteKeyExW(hkey, subkey, 0, 0);
}

int TRT_GUEST_ABI trt_RegDeleteTreeW(u64 hkey, const u16* subkey) {
  load_hive();
  reg_key* root = key_for_handle(hkey);
  if (!root) return REG_ERROR_INVALID_HANDLE;
  if (!subkey || !subkey[0]) {
    if (root->is_root) return REG_ERROR_ACCESS_DENIED;
    while (root->child) free_subtree(root->child);
    while (root->values) delete_value(root, root->values->name);
    write_hive();
    return REG_SUCCESS;
  }
  char path[REG_MAX_PATH];
  reg_to_utf8(subkey, path, sizeof(path));
  reg_key* target = open_guest_path(root, path, false, 0);
  if (!target) return REG_ERROR_FILE_NOT_FOUND;
  if (target->is_root) return REG_ERROR_ACCESS_DENIED;
  free_subtree(target);
  write_hive();
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegFlushKey(u64 hkey) {
  if (!key_for_handle(hkey)) return REG_ERROR_INVALID_HANDLE;
  if (g_hive_dirty) write_hive();
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegOpenCurrentUser(u32 sam, u64* phk) {
  (void)sam;
  if (!phk) return 87;
  load_hive();
  *phk = allocate_handle(&g_roots[1]);  // HKCU
  return *phk ? REG_SUCCESS : REG_ERROR_NOT_ENOUGH_MEMORY;
}

int TRT_GUEST_ABI trt_RegConnectRegistryW(const u16* machine, u64 hkey, u64* phk) {
  if (!phk) return 87;
  if (machine && machine[0]) return 53;  // ERROR_BAD_NETPATH
  load_hive();
  reg_key* k = key_for_handle(hkey);
  if (!k) return REG_ERROR_INVALID_HANDLE;
  *phk = allocate_handle(k);
  return *phk ? REG_SUCCESS : REG_ERROR_NOT_ENOUGH_MEMORY;
}

int TRT_GUEST_ABI trt_RegSaveKeyW(u64 hkey, const u16* file, void* sa) {
  (void)hkey; (void)file; (void)sa;
  return REG_ERROR_ACCESS_DENIED;
}
int TRT_GUEST_ABI trt_RegLoadKeyW(u64 hkey, const u16* subkey, const u16* file) {
  (void)hkey; (void)subkey; (void)file;
  return REG_ERROR_ACCESS_DENIED;
}

int TRT_GUEST_ABI trt_RegCloseKey(u64 hkey) {
  if (root_for_handle(hkey)) return REG_SUCCESS;
  hkey = canon_issued_handle(hkey);
  std::lock_guard<std::mutex> guard(g_reg_handle_mu);
  if (hkey < REG_FIRST_HANDLE || hkey - REG_FIRST_HANDLE >= g_handle_count)
    return REG_ERROR_INVALID_HANDLE;
  reg_key*& slot = g_open_keys[hkey - REG_FIRST_HANDLE];
  if (!slot) return REG_ERROR_INVALID_HANDLE;
  slot = nullptr;
  return REG_SUCCESS;
}
int TRT_GUEST_ABI trt_RegEnumKeyExW(u64 hkey, u32 index, u16* name,
                                     u32* name_len, u32* reserved, u16* cls,
                                     u32* class_len, void* last_write) {
  if (!name || !name_len || reserved || (cls && !class_len)) return 87;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  reg_key* child = key->child;
  while (child && index) { --index; child = child->next_sibling; }
  if (!child) return REG_ERROR_NO_MORE_ITEMS;
  const u32 len = (u32)strlen(child->name);
  if (*name_len <= len || (cls && !*class_len)) {
    *name_len = len + 1;  // required capacity incl. terminator
    if (cls && class_len && !*class_len) *class_len = 1;
    return REG_ERROR_MORE_DATA;
  }
  for (u32 i = 0; i <= len; ++i) name[i] = (u16)(u8)child->name[i];
  *name_len = len;  // Capacity includes terminator. Success count excludes it.
  if (cls) *cls = 0;
  if (class_len) *class_len = 0;
  if (last_write) memset(last_write, 0, 8);  // No timestamps in the virtual hive.
  return REG_SUCCESS;
}

// A and W share the same registry. The guest supplies a pointer to a
// byte count, never a separate capacity and return pointer.
static int read_value_bytes(const reg_value& v, bool ansi, bool terminate,
                            u32* type, u8* data, u32* bytes) {
  if (data && !bytes) return 87;
  const bool string = v.type == TRT_REG_SZ || v.type == TRT_REG_EXPAND_SZ || v.type == 7;
  if (type) *type = v.type;
  if (!bytes) return REG_SUCCESS;
  const u32 cap = data ? *bytes : 0;
  if (string && (v.size & 1)) return 13; // malformed UTF-16
  const u32 units = string ? v.size / 2 : v.size;
  const u32 width = string && !ansi ? 2 : 1;
  u32 extra = 0;
  if (terminate && string) {
    const u32 ends = v.type == 7 ? 2 : 1;
    u32 zeros = 0;
    while (zeros < ends && zeros < units &&
           !v.data[v.size - 2*zeros - 1] && !v.data[v.size - 2*zeros - 2]) ++zeros;
    extra = ends - zeros;
  }
  *bytes = (units + extra) * width;
  if (!data) return REG_SUCCESS;
  if (cap < *bytes) return REG_ERROR_MORE_DATA;
  if (string && ansi) {
    for (u32 i = 0; i < units; ++i)
      data[i] = v.data[i*2+1] ? '?' : v.data[i*2];
  } else if (v.size) memcpy(data, v.data, v.size);
  if (extra) memset(data + width*units, 0, width*extra);
  return REG_SUCCESS;
}
static int enum_value(u64 hkey, u32 index, void* name, u32* chars, u32* reserved,
                      u32* type, u8* data, u32* bytes, bool ansi) {
  if (!name || !chars || reserved || (data && !bytes)) return 87;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  reg_value* v = key->values;
  while (v && index) { --index; v = v->next; }
  if (!v) return REG_ERROR_NO_MORE_ITEMS;
  const char* value_name = !strcmp(v->name, "(Default)") ? "" : v->name;
  const u32 len = (u32)strlen(value_name);
  if (*chars <= len) {
    *chars = len + 1;  // required capacity incl. terminator
    return REG_ERROR_MORE_DATA;
  }
  if (ansi) memcpy(name, value_name, len+1);
  else for (u32 i=0; i<=len; ++i) ((u16*)name)[i] = (u8)value_name[i];
  *chars = len;
  return read_value_bytes(*v,ansi,false,type,data,bytes);
}
int TRT_GUEST_ABI trt_RegEnumValueW(u64 hkey, u32 index, u16* name, u32* chars,
                                    u32* reserved, u32* type, u8* data, u32* bytes) {
  return enum_value(hkey,index,name,chars,reserved,type,data,bytes,false);
}

static int get_value(u64 hkey, const u16* subkey, const u16* value, u32 flags,
                     u32* type, u8* data, u32* bytes, bool ansi) {
  if (data && !bytes) return 87;
  const u32 cap = data ? *bytes : 0;
  auto failure = [&](int rc) {
    if (rc && (flags & 0x20000000u) && cap) memset(data,0,cap); // RRF_ZEROONFAILURE
    return rc;
  };
  if (flags & ~0x3003ffffu) return failure(50); // RT_* | WOW64 view | NOEXPAND | ZEROONFAILURE
  load_hive();
  reg_key* root = key_for_handle(hkey);
  if (!root) return failure(REG_ERROR_INVALID_HANDLE);
  char path[REG_MAX_PATH], vname[REG_MAX_VALUE_NAME];
  reg_to_utf8(subkey,path,sizeof(path));
  // RRF_SUBKEY_WOW6432KEY / RRF_SUBKEY_WOW6464KEY select the view.
  const u32 sam = (flags & 0x00020000u) ? 0x200u
                  : (flags & 0x00010000u) ? 0x100u : 0u;
  reg_key* key = *path ? open_guest_path(root,path,false,sam) : root;
  if (!key) return failure(REG_ERROR_FILE_NOT_FOUND);
  reg_to_utf8(value,vname,sizeof(vname));
  reg_value* v = find_value(key,vname);
  if (!v && !*vname) v = find_value(key,"(Default)");
  if (!v) return failure(REG_ERROR_FILE_NOT_FOUND);
  const u32 filter = flags & 0xffff;
  const u32 bit = v->type < 5 ? (1u << v->type) : v->type == 7 ? 32u : v->type == 11 ? 64u : 0u;
  if (filter && filter != 0xffff && !(filter & bit)) return failure(1630);
  if (v->type == 3 && ((filter == 0x18 && v->size != 4) ||
                       (filter == 0x48 && v->size != 8))) return failure(1629);
  if (v->type == TRT_REG_EXPAND_SZ && !(flags & 0x10000000u)) {
    // RRF_NOEXPAND not set: expand %VAR% against the guest environment
    // (same source ExpandEnvironmentStrings uses) and report REG_SZ, as
    // Windows does. Unknown/unterminated tokens pass through verbatim.
    if (v->size & 1) return failure(13);  // malformed UTF-16
    std::string src;
    src.reserve(v->size / 2);
    for (u32 i = 0; i + 1 < v->size; i += 2) {
      const u16 c = (u16)(v->data[i] | (v->data[i + 1] << 8));
      if (!c) break;
      src.push_back(c < 128 ? (char)c : '?');
    }
    std::string dst;
    for (size_t i = 0; i < src.size();) {
      if (src[i] != '%') { dst.push_back(src[i++]); continue; }
      const size_t close = src.find('%', i + 1);
      if (close == std::string::npos) { dst.push_back(src[i++]); continue; }
      const std::string name = src.substr(i + 1, close - i - 1);
      const char* val = name.empty() ? nullptr : trt_gap_env_get(name.c_str());
      if (!val && !name.empty()) val = getenv(name.c_str());
      if (val) dst += val;
      else dst.append(src, i, close - i + 1);  // verbatim %NAME%
      i = close + 1;
    }
    if (type) *type = TRT_REG_SZ;
    if (!bytes) return REG_SUCCESS;
    const u32 width = ansi ? 1u : 2u;
    const u32 need = ((u32)dst.size() + 1u) * width;
    *bytes = need;
    if (!data) return REG_SUCCESS;
    if (cap < need) return failure(REG_ERROR_MORE_DATA);
    if (ansi) {
      memcpy(data, dst.c_str(), dst.size() + 1);
    } else {
      for (size_t i = 0; i <= dst.size(); ++i) {
        const u16 c = i < dst.size() ? (u16)(u8)dst[i] : (u16)0;
        memcpy(data + i * 2, &c, 2);
      }
    }
    return REG_SUCCESS;
  }
  return failure(read_value_bytes(*v,ansi,true,type,data,bytes));
}
int TRT_GUEST_ABI trt_RegGetValueW(u64 hkey, const u16* subkey, const u16* value,
                                   u32 flags, u32* type, u8* data, u32* bytes) {
  return get_value(hkey,subkey,value,flags,type,data,bytes,false);
}

// ============================ token / security ==============================
// OrTMM (and many PC games) import advapi32's token surface at boot to ask
// "who am I". The honest answers on the console:
//   OpenProcessToken: a REAL pseudo token handle (a record here — never a
//     fake NULL or a fake failure: UWP processes DO have a process token).
//   GetTokenInformation: TokenUser / TokenIntegrityLevel / TokenStatistics
//     plus the launcher classes (Elevation/ElevationType/Groups/Privileges/
//     SessionId/Owner/PrimaryGroup and DWORD siblings) get minimal real
//     records for a standard NON-elevated user; anything else fails
//     ERROR_INVALID_PARAMETER (named).
//   ConvertStringSecurityDescriptorToSecurityDescriptorW: the console has
//     no SDDL security: fail ERROR_CALL_NOT_IMPLEMENTED, named.
//   ConvertSidToStringSidW: convert a real SID record if the bytes parse;
//     fail ERROR_INVALID_PARAMETER otherwise.
namespace {

// token records: OpenProcessToken hands these out
constexpr u32 TOKEN_HANDLE_TAG = 0x544B0000u;  // 'TK'
std::mutex g_token_mu;
bool g_token_used[8];

// Held privileges per token record: {LUID low part, attributes}.
// SE_PRIVILEGE_ENABLED=2, ENABLED_BY_DEFAULT=1, REMOVED=4.
// A normal interactive token holds these; SeDebugPrivilege (20) is
// deliberately NOT held (not elevated), so adjusting it reports
// ERROR_NOT_ALL_ASSIGNED exactly like a non-admin Windows token.
struct token_priv { u32 luid; u32 attrs; };
constexpr int k_max_token_privs = 16;
token_priv g_token_privs[8][k_max_token_privs];
int g_token_priv_count[8];
inline void token_privs_init(int slot) {
  static const token_priv k_default[] = {
      {23, 3},  // SeChangeNotifyPrivilege (enabled by default)
      {19, 0},  // SeShutdownPrivilege
      {25, 0},  // SeUndockPrivilege
      {33, 0},  // SeIncreaseWorkingSetPrivilege
      {34, 0},  // SeTimeZonePrivilege
  };
  g_token_priv_count[slot] = 5;
  for (int i = 0; i < 5; ++i) g_token_privs[slot][i] = k_default[i];
}

bool token_is_valid(u32 h) {
  std::lock_guard<std::mutex> guard(g_token_mu);
  if ((h & 0xFFFF0000u) != TOKEN_HANDLE_TAG) return false;
  const u32 idx = h & 0xFFFFu;
  return idx > 0 && idx <= 8 && g_token_used[idx - 1];
}

// token access rights
constexpr u32 TRT_TOKEN_QUERY_RIGHT = 0x0008;

// TOKEN_INFORMATION classes
constexpr u32 TRT_TOKENINFO_USER = 1;
constexpr u32 TRT_TOKENINFO_STATISTICS = 10;
constexpr u32 TOKEN_INTEGRITY_LEVEL = 25;
// TokenAppContainerSid (winnt.h): PyInstaller queries this to decide whether
// to add an AppContainer ACE to its temp-directory DACL. Honest answer: the
// console guest is NOT running in an AppContainer, so the record is an 8-byte
// TOKEN_APPCONTAINER_INFORMATION { PSID TokenAppContainer = NULL }.
constexpr u32 TOKEN_APPCONTAINER_SID = 31;
// Further TOKEN_INFORMATION_CLASS values (winnt.h) answered below. The
// console guest is a standard, NON-elevated interactive user (the same
// truth IsUserAnAdmin=0 and CheckTokenMembership(Administrators)=0 report),
// so Elevation=0 / ElevationType=Default(1) / no Administrators group /
// no SeDebugPrivilege. Launchers that branch on these get an answer they
// can act on (proceed unprivileged, or ask for elevation we cannot grant)
// instead of ERROR_INVALID_PARAMETER. Nothing here claims admin rights.
constexpr u32 TRT_TOKENINFO_GROUPS = 2;
constexpr u32 TRT_TOKENINFO_PRIVILEGES = 3;
constexpr u32 TRT_TOKENINFO_OWNER = 4;
constexpr u32 TRT_TOKENINFO_PRIMARY_GROUP = 5;
constexpr u32 TRT_TOKENINFO_DEFAULT_DACL = 6;
constexpr u32 TRT_TOKENINFO_TYPE = 8;
constexpr u32 TRT_TOKENINFO_RESTRICTED_SIDS = 11;
constexpr u32 TRT_TOKENINFO_SESSION_ID = 12;
constexpr u32 TRT_TOKENINFO_ELEVATION_TYPE = 18;
constexpr u32 TRT_TOKENINFO_ELEVATION = 20;
constexpr u32 TRT_TOKENINFO_HAS_RESTRICTIONS = 21;
constexpr u32 TRT_TOKENINFO_VIRTUALIZATION_ALLOWED = 23;
constexpr u32 TRT_TOKENINFO_VIRTUALIZATION_ENABLED = 24;
constexpr u32 TRT_TOKENINFO_UI_ACCESS = 26;
constexpr u32 TRT_TOKENINFO_LOGON_SID = 28;
constexpr u32 TRT_TOKENINFO_IS_APP_CONTAINER = 29;
constexpr u32 TRT_TOKENINFO_CAPABILITIES = 30;
constexpr u32 TRT_TOKENINFO_IS_RESTRICTED = 40;

// the pseudo user SID: S-1-5-88-1-1001 (a domain-less local player).
// SID layout: Revision u8, SubAuthorityCount u8, IdentifierAuthority
// (6 bytes BE, 0x000000000005 = NT authority), SubAuthority[] u32 LE.
constexpr u8 k_sid_bytes[] = {
    1,                 // revision
    3,                 // sub-authority count (88, 1, 1001)
    0, 0, 0, 0, 0, 5,  // ID authority: NT
    88, 0, 0, 0,       // 88
    1, 0, 0, 0,        // 1
    233, 3, 0, 0,      // 1001 (the RID)
};

// the integrity SID: S-1-16-8192 (medium integrity)
constexpr u8 k_il_sid[12] = {1, 1, 0, 0, 0, 0, 0, 16, 0, 32, 0, 0};

constexpr u32 k_token_user_size = 16 + sizeof(k_sid_bytes);  // PE64 header + 3 subauthorities
constexpr u32 k_token_il_size = 40;      // SID_AND_ATTRIBUTES(12) + SID(12) + mask room
constexpr u32 k_token_stats_size = 72;   // LUIDs + type/level fields
constexpr u32 k_token_appcontainer_size = 8;  // { PSID } = NULL (no AppContainer)

// Group SIDs of a standard interactive token. Deliberately NO
// BUILTIN\Administrators (S-1-5-32-544): this token is not elevated and
// the account is not an admin, matching IsUserAnAdmin/CheckTokenMembership.
constexpr u8 k_sid_everyone[] = {1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};       // S-1-1-0
constexpr u8 k_sid_local[] = {1, 1, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0};          // S-1-2-0
constexpr u8 k_sid_interactive[] = {1, 1, 0, 0, 0, 0, 0, 5, 4, 0, 0, 0};    // S-1-5-4
constexpr u8 k_sid_authenticated[] = {1, 1, 0, 0, 0, 0, 0, 5, 11, 0, 0, 0}; // S-1-5-11
constexpr u8 k_sid_users[] = {1, 2, 0, 0, 0, 0, 0, 5,
                              32, 0, 0, 0, 33, 2, 0, 0};                    // S-1-5-32-545
// Logon SID S-1-5-5-0-42: the 42 is the AuthenticationId LUID the
// TokenStatistics record reports (0x2A), so the two classes agree.
constexpr u8 k_sid_logon[] = {1, 3, 0, 0, 0, 0, 0, 5,
                              5, 0, 0, 0, 0, 0, 0, 0, 42, 0, 0, 0};
// Primary group S-1-5-88-1-513: RID 513 ("None") under the same invented
// local authority as the user SID, like a local account's primary group.
constexpr u8 k_sid_primary_group[] = {1, 3, 0, 0, 0, 0, 0, 5,
                                      88, 0, 0, 0, 1, 0, 0, 0, 1, 2, 0, 0};

struct token_group_entry { const u8* sid; u32 sid_len; u32 attrs; };
// SE_GROUP_MANDATORY|ENABLED_BY_DEFAULT|ENABLED = 0x7; the logon SID also
// carries SE_GROUP_LOGON_ID (0xC0000000).
constexpr token_group_entry k_token_groups[] = {
    {k_sid_everyone, sizeof(k_sid_everyone), 0x7u},
    {k_sid_local, sizeof(k_sid_local), 0x7u},
    {k_sid_interactive, sizeof(k_sid_interactive), 0x7u},
    {k_sid_authenticated, sizeof(k_sid_authenticated), 0x7u},
    {k_sid_users, sizeof(k_sid_users), 0x7u},
    {k_sid_logon, sizeof(k_sid_logon), 0xC0000007u},
};
constexpr u32 k_token_group_count =
    sizeof(k_token_groups) / sizeof(k_token_groups[0]);
// TOKEN_GROUPS (PE64): u32 count + pad, SID_AND_ATTRIBUTES[16] each,
// then the SID bytes the entries point at (into the caller's buffer).
constexpr u32 token_groups_size(const token_group_entry* groups, u32 n) {
  u32 size = 8 + n * 16;
  for (u32 i = 0; i < n; ++i) size += groups[i].sid_len;
  return size;
}
constexpr u32 k_token_groups_size =
    token_groups_size(k_token_groups, k_token_group_count);
constexpr u32 k_token_logon_sid_size = 8 + 16 + sizeof(k_sid_logon);
constexpr u32 k_token_owner_size = 8 + sizeof(k_sid_bytes);
constexpr u32 k_token_primary_group_size = 8 + sizeof(k_sid_primary_group);

// thread-local last error lives in bridge_kernel32.cpp; use the exported
// setter so guest GetLastError() sees our named failures
void token_set_last_error(u32 err);

} // namespace

extern "C" u32 TRT_STDCALL trt_SetLastError(u32 err);  // bridge_kernel32

namespace {
void token_set_last_error(u32 err) { trt_SetLastError(err); }
} // namespace

} // extern "C"  (registry half)

extern "C" {  // token/security half

// ============================ token / security ==============================

void* TRT_GUEST_ABI trt_OpenProcessToken(void* process, u32 desired,
                                          void* token_out) {
  (void)process;  // GetCurrentProcess pseudo handle is fine
  if (!token_out) {
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  if ((desired & (TRT_TOKEN_QUERY_RIGHT | 0x0020u)) == 0) {
    // we only support QUERY / ADJUST_PRIVILEGES; anything else fails honestly
    char line[160];
    snprintf(line, sizeof(line),
             "advapi32: OpenProcessToken desired=0x%x (no QUERY/ADJUST bit) -> "
             "ERROR_ACCESS_DENIED", desired);
    trt_core_log(line);
    token_set_last_error(5);  // ERROR_ACCESS_DENIED
    return 0;
  }
  std::lock_guard<std::mutex> guard(g_token_mu);
  int slot = -1;
  for (int i = 0; i < 8; ++i)
    if (!g_token_used[i]) { slot = i; break; }
  if (slot < 0) {
    token_set_last_error(5);
    return 0;
  }
  g_token_used[slot] = true;
  token_privs_init(slot);
  *(void**)token_out = (void*)(uintptr_t)(TOKEN_HANDLE_TAG | (u32)(slot + 1));
  char line[128];
  snprintf(line, sizeof(line),
           "advapi32: OpenProcessToken -> token record (pseudo handle)");
  trt_core_log(line);
  return (void*)(uintptr_t)1;  // TRUE
}

int TRT_GUEST_ABI trt_GetTokenInformation(void* token, u32 cls,
                                           void* info, u32 len,
                                           u32* len_out) {
  // Validate and snapshot the held privileges under one lock: the
  // TokenPrivileges record must reflect AdjustTokenPrivileges mutations,
  // and its size (hence the size-query answer) depends on the live count.
  const u32 tok_h = (u32)(uintptr_t)token;
  token_priv priv_snap[k_max_token_privs]{};
  int priv_n = 0;
  {
    std::lock_guard<std::mutex> guard(g_token_mu);
    const u32 idx = tok_h & 0xFFFFu;
    if ((tok_h & 0xFFFF0000u) != TOKEN_HANDLE_TAG || idx == 0 || idx > 8 ||
        !g_token_used[idx - 1]) {
      char line[160];
      snprintf(line, sizeof(line),
               "advapi32: GetTokenInformation bad token handle 0x%x -> "
               "ERROR_INVALID_HANDLE", tok_h);
      trt_core_log(line);
      token_set_last_error(6);  // ERROR_INVALID_HANDLE
      return 0;
    }
    priv_n = g_token_priv_count[idx - 1];
    memcpy(priv_snap, g_token_privs[idx - 1], sizeof(priv_snap));
  }
  // the classes games and tooling actually ask, with minimal REAL records
  u32 fill = 0;
  switch (cls) {
    case TRT_TOKENINFO_USER: fill = k_token_user_size; break;
    case TOKEN_INTEGRITY_LEVEL: fill = k_token_il_size; break;
    case TRT_TOKENINFO_STATISTICS: fill = k_token_stats_size; break;
    case TOKEN_APPCONTAINER_SID: fill = k_token_appcontainer_size; break;
    case TRT_TOKENINFO_GROUPS: fill = k_token_groups_size; break;
    case TRT_TOKENINFO_LOGON_SID: fill = k_token_logon_sid_size; break;
    case TRT_TOKENINFO_PRIVILEGES:
      fill = 4 + (u32)priv_n * 12;  // count + LUID_AND_ATTRIBUTES[]
      break;
    case TRT_TOKENINFO_OWNER: fill = k_token_owner_size; break;
    case TRT_TOKENINFO_PRIMARY_GROUP: fill = k_token_primary_group_size; break;
    case TRT_TOKENINFO_DEFAULT_DACL: fill = 8; break;  // { PACL } = NULL
    case TRT_TOKENINFO_RESTRICTED_SIDS:  // TOKEN_GROUPS with zero groups
    case TRT_TOKENINFO_CAPABILITIES: fill = 8; break;
    // DWORD-valued classes (values in the fill switch below)
    case TRT_TOKENINFO_TYPE:
    case TRT_TOKENINFO_SESSION_ID:
    case TRT_TOKENINFO_ELEVATION_TYPE:
    case TRT_TOKENINFO_ELEVATION:
    case TRT_TOKENINFO_HAS_RESTRICTIONS:
    case TRT_TOKENINFO_VIRTUALIZATION_ALLOWED:
    case TRT_TOKENINFO_VIRTUALIZATION_ENABLED:
    case TRT_TOKENINFO_UI_ACCESS:
    case TRT_TOKENINFO_IS_APP_CONTAINER:
    case TRT_TOKENINFO_IS_RESTRICTED: fill = 4; break;
    default: {
      char line[160];
      snprintf(line, sizeof(line),
               "advapi32: GetTokenInformation class=%u unsupported -> "
               "ERROR_INVALID_PARAMETER (named, fail-visible)", cls);
      trt_core_log(line);
      token_set_last_error(87);
      return 0;
    }
  }
  // size-query form: info == NULL with len == 0 is the canonical
  // "how big is this record?" probe (PyInstaller's bootloader does exactly
  // this before allocating). Answer with the size + ERROR_INSUFFICIENT_BUFFER,
  // the documented contract — NOT ERROR_INVALID_PARAMETER.
  if (!info) {
    if (len_out) *len_out = fill;
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  if (!len_out) {
    token_set_last_error(87);
    return 0;
  }
  if (len < fill) {
    char line[160];
    snprintf(line, sizeof(line),
             "advapi32: GetTokenInformation class=%u buffer=%u need=%u -> "
             "ERROR_INSUFFICIENT_BUFFER", cls, len, fill);
    trt_core_log(line);
    *len_out = fill;
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  *len_out = fill;
  u8* out = (u8*)info;
  memset(out, 0, fill);
  if (cls == TRT_TOKENINFO_USER) {
    // SID_AND_ATTRIBUTES { pSid, u32 attrs }: pSid points INTO the
    // caller's buffer (winnt semantics), the SID bytes follow the pointer.
    // The struct is { void*, u32 } with 4 bytes tail padding — never write
    // the u32 at +4, that would zero the pointer's upper half.
    u8* sid = out + 16;
    memcpy(sid, k_sid_bytes, sizeof(k_sid_bytes));
    memcpy(out, &sid, sizeof(sid));  // attributes already zero
  } else if (cls == TOKEN_INTEGRITY_LEVEL) {
    u8* sid = out + 16;
    memcpy(sid, k_il_sid, sizeof(k_il_sid));
    *(void**)(out + 0) = sid;
    *(u32*)(out + 8) = 0;
    *(u32*)(out + 28) = 0;  // policy mask: none (AFTER the 12-byte SID)
  } else if (cls == TRT_TOKENINFO_STATISTICS) {  // minimal stats record
    *(u64*)(out + 0) = 0x2A;   // TokenId LUID (stable pseudo)
    *(u64*)(out + 8) = 0x2A;   // AuthenticationId
    *(u64*)(out + 16) = 0;     // ExpirationTime: never
    *(u32*)(out + 24) = 1;     // TokenType: TokenPrimary
    *(u32*)(out + 28) = 0;     // ImpersonationLevel: Anonymous
  } else if (cls == TRT_TOKENINFO_GROUPS || cls == TRT_TOKENINFO_LOGON_SID) {
    // TOKEN_GROUPS: count, SID_AND_ATTRIBUTES entries, SID bytes after.
    // LogonSid is the same record holding only the logon group.
    static const token_group_entry k_logon_only[] = {
        {k_sid_logon, sizeof(k_sid_logon), 0xC0000007u}};
    const token_group_entry* groups =
        cls == TRT_TOKENINFO_GROUPS ? k_token_groups : k_logon_only;
    const u32 n = cls == TRT_TOKENINFO_GROUPS ? k_token_group_count : 1;
    *(u32*)(out + 0) = n;
    u8* sid_cursor = out + 8 + n * 16;
    for (u32 i = 0; i < n; ++i) {
      memcpy(sid_cursor, groups[i].sid, groups[i].sid_len);
      u8* entry = out + 8 + i * 16;
      memcpy(entry, &sid_cursor, sizeof(sid_cursor));
      *(u32*)(entry + 8) = groups[i].attrs;
      sid_cursor += groups[i].sid_len;
    }
  } else if (cls == TRT_TOKENINFO_PRIVILEGES) {
    // TOKEN_PRIVILEGES: count + { LUID (low, high=0), attributes }[].
    // The snapshot, so AdjustTokenPrivileges enable/disable/remove and
    // the deliberate absence of SeDebugPrivilege are both visible here.
    *(u32*)(out + 0) = (u32)priv_n;
    for (int i = 0; i < priv_n; ++i) {
      u8* entry = out + 4 + i * 12;
      *(u32*)(entry + 0) = priv_snap[i].luid;
      *(u32*)(entry + 4) = 0;
      *(u32*)(entry + 8) = priv_snap[i].attrs;
    }
  } else if (cls == TRT_TOKENINFO_OWNER ||
             cls == TRT_TOKENINFO_PRIMARY_GROUP) {
    // { PSID }: owner is the user (a non-elevated token's owner; an
    // elevated one would name Administrators, which this is not).
    const u8* sid_bytes =
        cls == TRT_TOKENINFO_OWNER ? k_sid_bytes : k_sid_primary_group;
    const u32 sid_len = cls == TRT_TOKENINFO_OWNER
                            ? (u32)sizeof(k_sid_bytes)
                            : (u32)sizeof(k_sid_primary_group);
    u8* sid = out + 8;
    memcpy(sid, sid_bytes, sid_len);
    memcpy(out, &sid, sizeof(sid));
  } else if (cls == TRT_TOKENINFO_DEFAULT_DACL) {
    *(void**)(out + 0) = nullptr;  // NULL DACL, as the SD code reports
  } else if (cls == TRT_TOKENINFO_RESTRICTED_SIDS ||
             cls == TRT_TOKENINFO_CAPABILITIES) {
    *(u32*)(out + 0) = 0;  // no restricted SIDs, no AppContainer caps
  } else if (cls == TRT_TOKENINFO_ELEVATION) {
    *(u32*)(out + 0) = 0;  // TokenIsElevated: FALSE, truthfully
  } else if (cls == TRT_TOKENINFO_ELEVATION_TYPE) {
    // TokenElevationTypeDefault: not a split (limited/full) admin token,
    // so there is no linked elevated token for a launcher to chase.
    *(u32*)(out + 0) = 1;
  } else if (cls == TRT_TOKENINFO_SESSION_ID) {
    *(u32*)(out + 0) = 1;  // interactive console session (0 is services)
  } else if (cls == TRT_TOKENINFO_TYPE) {
    *(u32*)(out + 0) = 1;  // TokenPrimary
  } else if (cls == TRT_TOKENINFO_HAS_RESTRICTIONS ||
             cls == TRT_TOKENINFO_VIRTUALIZATION_ALLOWED ||
             cls == TRT_TOKENINFO_VIRTUALIZATION_ENABLED ||
             cls == TRT_TOKENINFO_UI_ACCESS ||
             cls == TRT_TOKENINFO_IS_APP_CONTAINER ||
             cls == TRT_TOKENINFO_IS_RESTRICTED) {
    *(u32*)(out + 0) = 0;  // none of these apply to the console guest
  } else if (cls == TOKEN_APPCONTAINER_SID) {
    // { PSID } = NULL: the console guest is not running in an AppContainer
    *(void**)(out + 0) = nullptr;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "advapi32: GetTokenInformation class=%u -> %u bytes of record",
           cls, fill);
  trt_core_log(line);
  return 1;  // TRUE
}

// backend allocator singleton (images.cpp): the same pool HeapAlloc hands
// out of, so the guest's LocalFree on the SD releases it honestly.
const trt_backend* trt_runtime_backend(void);  // images.cpp

int TRT_GUEST_ABI trt_ConvertStringSecurityDescriptorToSecurityDescriptorW(
    const u16* sddl, u32 req, void* sd_out, void* len_out) {
  (void)req;  // SDDL_REVISION_1 is the only revision; accept it
  char utf8[128];
  if (sddl)
    trt_utf16_to_utf8(sddl, utf8, sizeof(utf8));
  else
    snprintf(utf8, sizeof(utf8), "(null)");

  // The console has no security model, but the guest may legitimately pass
  // the resulting SECURITY_DESCRIPTOR blob onward (PyInstaller hands it to
  // CreateDirectoryW and LocalFree). The honest-minimal surface is a REAL
  // self-relative SECURITY_DESCRIPTOR with a NULL DACL (everyone-full, the
  // on-disk truth of this runtime) so downstream consumers see well-formed
  // bytes, logged as such — never a claim that access is actually restricted.
  //
  // SDDL we support: "D:" followed by zero or more (A;;FA;;;SID) ACEs. We
  // count the ACEs only to log them; the DACL itself is NULL either way.
  unsigned n_ace = 0;
  for (const char* p = utf8; (p = strstr(p, "(A;")) != nullptr; p += 1) ++n_ace;

  // self-relative SD layout (winnt.h SECURITY_DESCRIPTOR_RELATIVE):
  //   u8  Revision; u8 SandboxInert-pad; u16 Control;
  //   u32 OwnerOffset; u32 GroupOffset; u32 SaclOffset; u32 DaclOffset;
  //   [Owner SID][Group SID]
  // SE_SELF_RELATIVE = 0x8000. Owner = the console pseudo user SID
  // (S-1-5-88-1-1001), Group = same SID (a valid, honest grouping).
  constexpr u32 k_se_self_relative = 0x8000;
  constexpr u32 k_hdr = 20;
  const u32 owner_off = k_hdr;
  const u32 group_off = owner_off + (u32)sizeof(k_sid_bytes);
  const u32 blob = group_off + (u32)sizeof(k_sid_bytes);
  u8* sd = trt_runtime_backend()
               ? (u8*)trt_runtime_backend()->alloc(blob, 0)
               : (u8*)malloc(blob);
  if (!sd) {
    token_set_last_error(8);  // ERROR_NOT_ENOUGH_MEMORY
    return 0;
  }
  memset(sd, 0, blob);
  sd[0] = 1;  // Revision
  *(u16*)(sd + 2) = (u16)k_se_self_relative;
  *(u32*)(sd + 4) = owner_off;
  *(u32*)(sd + 8) = group_off;
  *(u32*)(sd + 12) = 0;  // Sacl: none
  *(u32*)(sd + 16) = 0;  // Dacl: NULL DACL = allow all (the honest truth here)
  memcpy(sd + owner_off, k_sid_bytes, sizeof(k_sid_bytes));
  memcpy(sd + group_off, k_sid_bytes, sizeof(k_sid_bytes));
  if (sd_out) *(void**)sd_out = sd;
  if (len_out) *(u32*)len_out = blob;
  char line[288];
  snprintf(line, sizeof(line),
           "advapi32: ConvertStringSecurityDescriptorToSecurityDescriptorW"
           "('%s') -> self-relative SD %u bytes (NULL DACL = allow-all; "
           "no security model on console; %u ACE(s) noted, not enforced)",
           utf8, blob, n_ace);
  trt_core_log(line);
  return 1;  // TRUE
}

int TRT_GUEST_ABI trt_ConvertSidToStringSidW(const void* sid, u16** str_out) {
  if (!sid || !str_out) {
    token_set_last_error(87);
    return 0;
  }
  const u8* s = (const u8*)sid;
  if (s[0] != 1 /*revision*/ || s[1] == 0 || s[1] > 15) {
    char line[160];
    snprintf(line, sizeof(line),
             "advapi32: ConvertSidToStringSidW bad SID (rev=%u n=%u) -> "
             "ERROR_INVALID_PARAMETER", s[0], s[1]);
    trt_core_log(line);
    token_set_last_error(87);
    return 0;
  }
  // "S-1-<ia>-<sub>..." — authority is 6 bytes BE
  u64 ia = 0;
  for (int i = 0; i < 6; ++i) ia = (ia << 8) | s[2 + i];
  char utf8[160];
  int o = snprintf(utf8, sizeof(utf8), "S-1-%llu", (unsigned long long)ia);
  const u32 n = s[1];
  for (u32 i = 0; i < n && o < (int)sizeof(utf8) - 12; ++i) {
    const u32 sub = (u32)s[8 + i * 4] | ((u32)s[9 + i * 4] << 8) |
                    ((u32)s[10 + i * 4] << 16) | ((u32)s[11 + i * 4] << 24);
    o += snprintf(utf8 + o, sizeof(utf8) - o, "-%u", sub);
  }
  // hand the caller a UTF-16 copy in a static ring (game-pace: a handful)
  static u16 ring[4][160];
  static int ring_i = 0;
  u16* out = ring[ring_i++ % 4];
  for (int i = 0; utf8[i] && i < 159; ++i) out[i] = (u16)(u8)utf8[i];
  out[159] = 0;
  *str_out = out;
  char line[224];
  snprintf(line, sizeof(line),
           "advapi32: ConvertSidToStringSidW -> \"%s\"", utf8);
  trt_core_log(line);
  return 1;  // TRUE
}

// ---------------- ANSI Registry & QueryInfo wrappers -----------------------
namespace {
void ascii_to_u16(const char* a, u16* w, size_t cap) {
  size_t i = 0;
  if (a) {
    for (; a[i] && i + 1 < cap; ++i) w[i] = (u16)(u8)a[i];
  }
  if (cap) w[i] = 0;
}

struct crypt_hash_handle {
  bool used;
  trt_hash_ctx ctx;
};
crypt_hash_handle g_crypt_hashes[32];
} // namespace

int TRT_GUEST_ABI trt_RegOpenKeyExA(u64 hkey, const char* subkey, u32 options,
                                    u32 sam, void** out) {
  u16 w[REG_MAX_PATH];
  if (subkey) ascii_to_u16(subkey, w, REG_MAX_PATH);
  return trt_RegOpenKeyExW(hkey, subkey ? w : nullptr, options, sam, out);
}

int TRT_GUEST_ABI trt_RegCreateKeyW(u64 hkey, const u16* subkey, void** out) {
  return trt_RegCreateKeyExW(hkey, subkey, 0, nullptr, 0, 0, nullptr, out, nullptr);
}

int TRT_GUEST_ABI trt_RegOpenKeyW(u64 hkey, const u16* subkey, void** out) {
  return trt_RegOpenKeyExW(hkey, subkey, 0, 0, out);
}

int TRT_GUEST_ABI trt_RegQueryValueExA(u64 hkey, const char* name, u32* reserved,
                                       u32* type, u8* data, u32* lpcbData) {
  (void)reserved;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  const char* vname = (name && name[0]) ? name : "(Default)";
  reg_value* v = find_value(key, vname);
  if (!v) return REG_ERROR_FILE_NOT_FOUND;
  // Shared reader: REG_SZ/EXPAND_SZ/MULTI_SZ stored UTF-16 convert to ANSI
  // (MULTI_SZ previously leaked raw UTF-16 bytes to ANSI callers). No
  // terminator is invented: exact stored size, like Windows.
  return read_value_bytes(*v, true, false, type, data, lpcbData);
}

// Legacy RegQueryValueA/W: default value of a subkey, as a string.
int TRT_GUEST_ABI trt_RegQueryValueA(u64 hkey, const char* subkey, char* data,
                                     i32* lpcb_data) {
  void* sub = nullptr;
  u64 target = hkey;
  if (subkey && subkey[0]) {
    const int rc = trt_RegOpenKeyExA(hkey, subkey, 0, 0, &sub);
    if (rc != REG_SUCCESS) return rc;
    target = (u64)(uintptr_t)sub;
  }
  u32 bytes = lpcb_data ? (u32)*lpcb_data : 0;
  const int rc =
      trt_RegQueryValueExA(target, nullptr, nullptr, nullptr, (u8*)data,
                           lpcb_data ? &bytes : nullptr);
  if (lpcb_data) *lpcb_data = (i32)bytes;
  if (sub) trt_RegCloseKey(target);
  return rc;
}
int TRT_GUEST_ABI trt_RegQueryValueW(u64 hkey, const u16* subkey, u16* data,
                                     i32* lpcb_data) {
  void* sub = nullptr;
  u64 target = hkey;
  if (subkey && subkey[0]) {
    const int rc = trt_RegOpenKeyExW(hkey, subkey, 0, 0, &sub);
    if (rc != REG_SUCCESS) return rc;
    target = (u64)(uintptr_t)sub;
  }
  u32 bytes = lpcb_data ? (u32)*lpcb_data : 0;
  const int rc =
      trt_RegQueryValueExW(target, nullptr, nullptr, nullptr, (u8*)data,
                           lpcb_data ? &bytes : nullptr);
  if (lpcb_data) *lpcb_data = (i32)bytes;
  if (sub) trt_RegCloseKey(target);
  return rc;
}
int TRT_GUEST_ABI trt_RegSetValueExA(u64 hkey, const char* name, u32 reserved,
                                     u32 type, const u8* data, u32 cbData) {
  (void)reserved;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  const char* vname = (name && name[0]) ? name : "(Default)";
  if (cbData > REG_MAX_VALUE_DATA) return 87;
  bool stored;
  if ((type == TRT_REG_SZ || type == TRT_REG_EXPAND_SZ || type == 7u) && data && cbData > 0 &&
      cbData <= REG_MAX_VALUE_DATA / 2) {
    std::vector<u16> wbuf(cbData);
    for (u32 i = 0; i < cbData; ++i) wbuf[i] = (u16)data[i];
    stored = set_value(key, vname, type, (const u8*)wbuf.data(), cbData * 2);
  } else {
    stored = set_value(key, vname, type, data, cbData);
  }
  if (!stored) return REG_ERROR_NOT_ENOUGH_MEMORY;
  write_hive();
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegDeleteValueA(u64 hkey, const char* name) {
  u16 w[REG_MAX_VALUE_NAME];
  if (name) ascii_to_u16(name, w, REG_MAX_VALUE_NAME);
  return trt_RegDeleteValueW(hkey, name ? w : nullptr);
}
int TRT_GUEST_ABI trt_RegDeleteKeyExA(u64 hkey, const char* subkey, u32 sam,
                                      u32 reserved) {
  u16 w[256];
  if (subkey) ascii_to_u16(subkey, w, 256);
  return trt_RegDeleteKeyExW(hkey, subkey ? w : nullptr, sam, reserved);
}
int TRT_GUEST_ABI trt_RegDeleteKeyA(u64 hkey, const char* subkey) {
  return trt_RegDeleteKeyExA(hkey, subkey, 0, 0);
}
int TRT_GUEST_ABI trt_RegDeleteTreeA(u64 hkey, const char* subkey) {
  u16 w[256];
  if (subkey) ascii_to_u16(subkey, w, 256);
  return trt_RegDeleteTreeW(hkey, subkey ? w : nullptr);
}

int TRT_GUEST_ABI trt_RegQueryInfoKeyW(u64 hkey, u16* cls, u32* cb_cls,
                                       u32* reserved, u32* subkeys,
                                       u32* max_subkey_len, u32* max_cls_len,
                                       u32* values, u32* max_val_name_len,
                                       u32* max_val_len, void* sd, void* ft) {
  (void)cls; (void)reserved; (void)sd; (void)ft;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  if (cb_cls) *cb_cls = 0;
  if (max_cls_len) *max_cls_len = 0;
  u32 max_sk = 0;
  for (reg_key* c = key->child; c; c = c->next_sibling) {
    const u32 l = (u32)strlen(c->name);
    if (l > max_sk) max_sk = l;
  }
  u32 max_vn = 0, max_vl = 0;
  for (reg_value* v = key->values; v; v = v->next) {
    const u32 nl = (u32)strlen(v->name);
    if (nl > max_vn) max_vn = nl;
    if (v->size > max_vl) max_vl = v->size;
  }
  if (subkeys) *subkeys = key->child_count;
  if (max_subkey_len) *max_subkey_len = max_sk;
  if (values) *values = key->value_count;
  if (max_val_name_len) *max_val_name_len = max_vn;
  if (max_val_len) *max_val_len = max_vl;
  return REG_SUCCESS;
}

// ---------------- User / HW Profile / Token Privileges ---------------------
int TRT_GUEST_ABI trt_GetUserNameW(u16* buf, u32* cch) {
  static const char k_user[] = "tiramisu";
  const u32 need = (u32)sizeof(k_user);
  if (!cch) { token_set_last_error(87); return 0; }
  if (!buf || *cch < need) {
    *cch = need;
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  for (u32 i = 0; i < need; ++i) buf[i] = (u16)(u8)k_user[i];
  { char st_line[256]; snprintf(st_line, sizeof(st_line), "strtrace: GetUserNameW -> buf=%p value=\"%.128s\"", (void*)buf, k_user); trt_core_log(st_line); }
  *cch = need;
  return 1;
}

int TRT_GUEST_ABI trt_GetUserNameA(char* buf, u32* cch) {
  static const char k_user[] = "tiramisu";
  const u32 need = (u32)sizeof(k_user);
  if (!cch) { token_set_last_error(87); return 0; }
  if (!buf || *cch < need) {
    *cch = need;
    token_set_last_error(122);
    return 0;
  }
  memcpy(buf, k_user, need);
  { char st_line[256]; snprintf(st_line, sizeof(st_line), "strtrace: GetUserNameA -> buf=%p value=\"%.128s\"", (void*)buf, k_user); trt_core_log(st_line); }
  *cch = need;
  return 1;
}

int TRT_GUEST_ABI trt_AdjustTokenPrivileges(void* tok, int disable_all,
                                            const void* new_state, u32 buf_len,
                                            void* prev_state, u32* ret_len) {
  const u32 h = (u32)(uintptr_t)tok;
  if (!token_is_valid(h)) {
    token_set_last_error(6);  // ERROR_INVALID_HANDLE
    return 0;
  }
  const int slot = (int)(h & 0xFFFFu) - 1;
  // A Windows LUID is two DWORDs, aligned to four bytes on both ABIs.
  // Stage the update so a short PreviousState buffer changes nothing.
  struct entry { u32 low, high, attrs; };
  static_assert(sizeof(entry) == 12);
  if (!disable_all && !new_state) { token_set_last_error(87); return 0; }
  u32 count = 0;
  if (!disable_all) memcpy(&count, new_state, 4);
  if (count > 64) { token_set_last_error(87); return 0; }
  std::lock_guard<std::mutex> guard(g_token_mu);
  token_priv pending[k_max_token_privs]{};
  int n = g_token_priv_count[slot];
  memcpy(pending, g_token_privs[slot], sizeof(pending));
  entry previous[k_max_token_privs]{};
  u32 changed = 0;
  bool not_all = false;
  for (u32 i = 0; i < (disable_all ? (u32)n : count); ++i) {
    entry request{};
    if (disable_all) request.low = pending[i].luid;
    else memcpy(&request, (const u8*)new_state + 4 + i * sizeof(entry), sizeof(entry));
    int j = 0;
    while (j < n && pending[j].luid != request.low) ++j;
    if (request.high || j == n) { not_all = true; continue; }
    if (request.attrs & 4u) {
      // Removal is irreversible and is not returned as a restorable entry.
      for (int k = j + 1; k < n; ++k) pending[k - 1] = pending[k];
      --n;
      continue;
    }
    const u32 next = (pending[j].attrs & ~2u) | (request.attrs & 2u);
    if (next == pending[j].attrs) continue;
    u32 k = 0;
    while (k < changed && previous[k].low != request.low) ++k;
    if (k == changed) previous[changed++] = {request.low, 0, pending[j].attrs};
    pending[j].attrs = next;
  }
  if (prev_state) {
    const u32 need = 4 + changed * sizeof(entry);
    if (ret_len) *ret_len = need;
    if (buf_len < need) { token_set_last_error(122); return 0; }
    memcpy(prev_state, &changed, 4);
    memcpy((u8*)prev_state + 4, previous, changed * sizeof(entry));
  }
  g_token_priv_count[slot] = n;
  memcpy(g_token_privs[slot], pending, sizeof(pending));
  // Win32: TRUE even when some privileges were not held, with
  // ERROR_NOT_ALL_ASSIGNED (1300) as the last error.
  token_set_last_error(not_all ? 1300u : 0u);
  return 1;
}

namespace {
// Real privilege LUID low parts (winnt.h SE_*_PRIVILEGE values).
struct priv_name { const char* name; u32 luid; };
constexpr priv_name k_priv_names[] = {
    {"SeCreateTokenPrivilege", 2}, {"SeAssignPrimaryTokenPrivilege", 3},
    {"SeLockMemoryPrivilege", 4}, {"SeIncreaseQuotaPrivilege", 5},
    {"SeMachineAccountPrivilege", 6}, {"SeTcbPrivilege", 7},
    {"SeSecurityPrivilege", 8}, {"SeTakeOwnershipPrivilege", 9},
    {"SeLoadDriverPrivilege", 10}, {"SeSystemProfilePrivilege", 11},
    {"SeSystemtimePrivilege", 12}, {"SeProfileSingleProcessPrivilege", 13},
    {"SeIncreaseBasePriorityPrivilege", 14}, {"SeCreatePagefilePrivilege", 15},
    {"SeCreatePermanentPrivilege", 16}, {"SeBackupPrivilege", 17},
    {"SeRestorePrivilege", 18}, {"SeShutdownPrivilege", 19},
    {"SeDebugPrivilege", 20}, {"SeAuditPrivilege", 21},
    {"SeSystemEnvironmentPrivilege", 22}, {"SeChangeNotifyPrivilege", 23},
    {"SeRemoteShutdownPrivilege", 24}, {"SeUndockPrivilege", 25},
    {"SeSyncAgentPrivilege", 26}, {"SeEnableDelegationPrivilege", 27},
    {"SeManageVolumePrivilege", 28}, {"SeImpersonatePrivilege", 29},
    {"SeCreateGlobalPrivilege", 30}, {"SeTrustedCredManAccessPrivilege", 31},
    {"SeRelabelPrivilege", 32}, {"SeIncreaseWorkingSetPrivilege", 33},
    {"SeTimeZonePrivilege", 34}, {"SeCreateSymbolicLinkPrivilege", 35},
};
bool lookup_privilege(const char* name, u64* luid) {
  if (!name || !luid) return false;
  for (const priv_name& p : k_priv_names) {
    const char* a = name;
    const char* b = p.name;
    while (*a && *b && (*a | 32) == (*b | 32)) { ++a; ++b; }
    if (!*a && !*b) { *luid = p.luid; return true; }
  }
  return false;
}
}  // namespace

int TRT_GUEST_ABI trt_LookupPrivilegeValueW(const u16* sys, const u16* name,
                                            u64* luid) {
  (void)sys;
  if (!name || !luid) { token_set_last_error(87); return 0; }
  char narrow[64] = {};
  for (int i = 0; i < 63 && name[i]; ++i)
    narrow[i] = name[i] < 128 ? (char)name[i] : '?';
  if (!lookup_privilege(narrow, luid)) {
    token_set_last_error(1313);  // ERROR_NO_SUCH_PRIVILEGE
    return 0;
  }
  return 1;
}
int TRT_GUEST_ABI trt_LookupPrivilegeValueA(const char* sys, const char* name,
                                            u64* luid) {
  (void)sys;
  if (!name || !luid) { token_set_last_error(87); return 0; }
  if (!lookup_privilege(name, luid)) {
    token_set_last_error(1313);  // ERROR_NO_SUCH_PRIVILEGE
    return 0;
  }
  return 1;
}
u32 TRT_GUEST_ABI trt_LsaNtStatusToWinError(u32 status) {
  if (status == 0) return 0;
  if (status == 0xC0000022u) return 5;    // STATUS_ACCESS_DENIED
  if (status == 0xC000000Du) return 87;   // STATUS_INVALID_PARAMETER
  if (status == 0xC0000034u) return 2;    // STATUS_OBJECT_NAME_NOT_FOUND
  if (status == 0xC0000017u) return 8;    // STATUS_NO_MEMORY
  if (status == 0x80000005u) return 234;  // STATUS_BUFFER_OVERFLOW
  return 317;                             // ERROR_MR_MID_NOT_FOUND
}
int TRT_GUEST_ABI trt_IsValidSid(const void* sid) {
  const u8* s = (const u8*)sid;
  return (s && s[0] == 1 && s[1] <= 15) ? 1 : 0;
}
u32 TRT_GUEST_ABI trt_GetLengthSid(const void* sid) {
  const u8* s = (const u8*)sid;
  if (!s) return 0;
  return 8u + (u32)s[1] * 4u;
}
int TRT_GUEST_ABI trt_EqualSid(const void* s1, const void* s2) {
  if (!trt_IsValidSid(s1) || !trt_IsValidSid(s2)) return 0;
  const u32 l1 = trt_GetLengthSid(s1);
  if (l1 != trt_GetLengthSid(s2)) return 0;
  return memcmp(s1, s2, l1) == 0 ? 1 : 0;
}
int TRT_GUEST_ABI trt_AllocateAndInitializeSid(const u8* auth, u8 sub_cnt,
                                               u32 sa0, u32 sa1, u32 sa2, u32 sa3,
                                               u32 sa4, u32 sa5, u32 sa6, u32 sa7,
                                               void** psid) {
  if (!auth || !psid || sub_cnt > 8) { token_set_last_error(87); return 0; }
  u8* s = (u8*)calloc(1, 8u + (size_t)sub_cnt * 4u);
  if (!s) { token_set_last_error(8); return 0; }
  s[0] = 1;  // SID_REVISION
  s[1] = sub_cnt;
  memcpy(s + 2, auth, 6);
  const u32 vals[8] = {sa0, sa1, sa2, sa3, sa4, sa5, sa6, sa7};
  for (u8 i = 0; i < sub_cnt; ++i) memcpy(s + 8u + i * 4u, &vals[i], 4);
  *psid = s;
  return 1;
}
void* TRT_GUEST_ABI trt_FreeSid(void* sid) {
  free(sid);
  return nullptr;
}
int TRT_GUEST_ABI trt_CheckTokenMembership(void* tok, const void* sid,
                                           int* is_member) {
  (void)tok;
  if (!is_member || !trt_IsValidSid(sid)) { token_set_last_error(87); return 0; }
  const u8* s = (const u8*)sid;
  const u32 sid_len = 8u + (u32)s[1] * 4u;
  // Membership is exactly the TokenGroups record (plus the user SID):
  // Users/Everyone/Authenticated/Interactive/Local/logon are in,
  // Administrators (S-1-5-32-544) is not -- the non-elevated truth, and
  // the two APIs can no longer disagree.
  *is_member = 0;
  if (sid_len == sizeof(k_sid_bytes) &&
      memcmp(s, k_sid_bytes, sid_len) == 0)
    *is_member = 1;
  for (u32 i = 0; i < k_token_group_count; ++i) {
    if (sid_len == k_token_groups[i].sid_len &&
        memcmp(s, k_token_groups[i].sid, sid_len) == 0)
      *is_member = 1;
  }
  return 1;
}

u32* TRT_GUEST_ABI trt_GetSidSubAuthority(void* sid, u32 sub_auth) {
  u8* s = (u8*)sid;
  if (!s || sub_auth >= s[1]) { token_set_last_error(87); return nullptr; }
  return (u32*)(s + 8 + sub_auth * 4);
}

u8* TRT_GUEST_ABI trt_GetSidSubAuthorityCount(void* sid) {
  u8* s = (u8*)sid;
  if (!s) { token_set_last_error(87); return nullptr; }
  return s + 1;
}

int TRT_GUEST_ABI trt_GetCurrentHwProfileA(void* info) {
  if (!info) { token_set_last_error(87); return 0; }
  // HW_PROFILE_INFOA: dwDockInfo (u32), szHwProfileGuid[39], szHwProfileName[80]
  memset(info, 0, 124);
  *(u32*)info = 0x1;  // DOCKINFO_UNDOCKED
  memcpy((u8*)info + 4, "{tiramisu-0000-0000-0000-xboxseries}", 37);
  memcpy((u8*)info + 43, "TiramisuXbox", 13);
  return 1;
}

// ---------------- CryptoAPI (advapi32) backed by bridge_crypt32 ----------
// R14: the legacy provider is real for what backs it -- hash (bridge_crypt32
// engine) and CSPRNG -- and honest about the rest: there is no key-container
// storage on the console, so named containers, NEWKEYSET/DELETEKEYSET and
// key operations fail with their NTE_* codes instead of fake-succeeding.
// PROV_RSA_FULL (1) and PROV_RSA_AES (24) are the provider types served;
// the R12 crypt slice owns hash-algorithm depth behind CryptCreateHash.
namespace {
struct crypt_prov_slot { bool used = false; u32 type = 0; u32 refs = 0; };
crypt_prov_slot g_crypt_provs[32];
std::mutex g_crypt_prov_mu;
bool crypt_prov_valid(void* h, int* idx_out = nullptr) {
  const u32 v = (u32)(uintptr_t)h;
  if (v < 0xC4190001u || v > 0xC4190020u) return false;
  std::lock_guard<std::mutex> guard(g_crypt_prov_mu);
  const int idx = (int)(v - 0xC4190001u);
  if (!g_crypt_provs[idx].used) return false;
  if (idx_out) *idx_out = idx;
  return true;
}
bool crypt_ieq(const char* a, const char* b) {
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
    ++a; ++b;
  }
  return *a == *b;
}
int crypt_acquire(void** phProv, const char* container, const char* provider,
                  u32 prov_type, u32 flags) {
  if (!phProv) { token_set_last_error(87); return 0; }
  *phProv = nullptr;
  constexpr u32 kVerify = 0xF0000000u;  // CRYPT_VERIFYCONTEXT
  constexpr u32 kKnown = kVerify | 0x8u | 0x10u | 0x20u | 0x40u | 0x80u;
  if (flags & ~kKnown) { token_set_last_error(0x80090009u); return 0; }  // NTE_BAD_FLAGS
  if ((flags & kVerify) && container && container[0]) {
    token_set_last_error(0x80090009u); return 0;  // NTE_BAD_FLAGS
  }
  u32 type = prov_type;
  if (provider && provider[0]) {
    u32 named = 0;
    if (crypt_ieq(provider, "Microsoft Base Cryptographic Provider v1.0") ||
        crypt_ieq(provider, "Microsoft Enhanced Cryptographic Provider v1.0") ||
        crypt_ieq(provider, "Microsoft Strong Cryptographic Provider"))
      named = 1;  // PROV_RSA_FULL
    else if (crypt_ieq(provider,
                       "Microsoft Enhanced RSA and AES Cryptographic Provider"))
      named = 24;  // PROV_RSA_AES
    if (!named) { token_set_last_error(0x80090017u); return 0; }  // NTE_PROV_TYPE_NOT_DEF
    if (type && type != named) {
      token_set_last_error(0x80090014u); return 0;  // NTE_BAD_PROV_TYPE
    }
    type = named;
  }
  if (!type) type = 1;  // default PROV_RSA_FULL
  if (type != 1 && type != 24) {
    token_set_last_error(0x80090017u); return 0;  // NTE_PROV_TYPE_NOT_DEF
  }
  if (flags & (0x8u | 0x10u)) {  // CRYPT_NEWKEYSET / CRYPT_DELETEKEYSET
    trt_core_log("advapi32: CryptAcquireContext NEWKEYSET/DELETEKEYSET -> "
                 "NTE_BAD_KEYSET (no key-container storage)");
    token_set_last_error(0x80090016u); return 0;  // NTE_BAD_KEYSET
  }
  if (container && container[0]) {
    trt_core_log("advapi32: CryptAcquireContext named container -> "
                 "NTE_BAD_KEYSET (no key-container storage)");
    token_set_last_error(0x80090016u); return 0;  // NTE_BAD_KEYSET
  }
  std::lock_guard<std::mutex> guard(g_crypt_prov_mu);
  for (int i = 0; i < 32; ++i) {
    if (!g_crypt_provs[i].used) {
      g_crypt_provs[i] = {true, type, 1};
      *phProv = (void*)(uintptr_t)(0xC4190001u + (u32)i);
      return 1;
    }
  }
  token_set_last_error(0x8009000Eu);  // NTE_NO_MEMORY
  return 0;
}
}  // namespace

int TRT_GUEST_ABI trt_CryptAcquireContextW(void** phProv, const u16* container,
                                           const u16* provider, u32 prov_type,
                                           u32 flags) {
  char cbuf[256] = {}, pbuf[256] = {};
  if (container) trt_utf16_to_utf8(container, cbuf, sizeof(cbuf));
  if (provider) trt_utf16_to_utf8(provider, pbuf, sizeof(pbuf));
  return crypt_acquire(phProv, container ? cbuf : nullptr,
                       provider ? pbuf : nullptr, prov_type, flags);
}

int TRT_GUEST_ABI trt_CryptAcquireContextA(void** phProv, const char* container,
                                           const char* provider, u32 prov_type,
                                           u32 flags) {
  return crypt_acquire(phProv, container, provider, prov_type, flags);
}

int TRT_GUEST_ABI trt_CryptReleaseContext(void* hProv, u32 flags) {
  if (flags) { token_set_last_error(0x80090009u); return 0; }  // NTE_BAD_FLAGS
  int idx = -1;
  if (!crypt_prov_valid(hProv, &idx)) {
    token_set_last_error(0x80090001u); return 0;  // NTE_BAD_UID
  }
  std::lock_guard<std::mutex> guard(g_crypt_prov_mu);
  if (--g_crypt_provs[idx].refs == 0) g_crypt_provs[idx].used = false;
  return 1;
}

int TRT_GUEST_ABI trt_CryptGenRandom(void* hProv, u32 len, u8* buf) {
  if (!crypt_prov_valid(hProv)) {
    token_set_last_error(0x80090001u); return 0;  // NTE_BAD_UID
  }
  if (!buf && len > 0) { token_set_last_error(87); return 0; }
  trt_csprng_fill(buf, len);
  return 1;
}

int TRT_GUEST_ABI trt_CryptCreateHash(void* hProv, u32 alg_id, void* hKey,
                                      u32 flags, void** phHash) {
  (void)hProv; (void)hKey; (void)flags;
  if (!phHash) { token_set_last_error(87); return 0; }
  u32 ha = TRT_HASH_NONE;
  if (alg_id == 0x8003u) ha = TRT_HASH_MD5;          // CALG_MD5
  else if (alg_id == 0x8004u) ha = TRT_HASH_SHA1;    // CALG_SHA1
  else if (alg_id == 0x800Cu) ha = TRT_HASH_SHA256;  // CALG_SHA_256
  else if (alg_id == 0x800Du) ha = TRT_HASH_SHA384;  // CALG_SHA_384
  else if (alg_id == 0x800Eu) ha = TRT_HASH_SHA512;  // CALG_SHA_512
  if (!ha) { token_set_last_error(0x80090008u); return 0; }  // NTE_BAD_ALGID
  for (u32 i = 0; i < 32; ++i) {
    if (!g_crypt_hashes[i].used) {
      g_crypt_hashes[i].used = true;
      trt_hash_init(&g_crypt_hashes[i].ctx, ha);
      *phHash = (void*)(uintptr_t)(0xC41A0000u | i);
      return 1;
    }
  }
  token_set_last_error(8);
  return 0;
}

int TRT_GUEST_ABI trt_CryptHashData(void* hHash, const u8* data, u32 len,
                                    u32 flags) {
  (void)flags;
  const u32 h = (u32)(uintptr_t)hHash;
  if ((h >> 16) != 0xC41Au || (h & 0xFFFFu) >= 32 ||
      !g_crypt_hashes[h & 0xFFFFu].used) {
    token_set_last_error(6);
    return 0;
  }
  trt_hash_update(&g_crypt_hashes[h & 0xFFFFu].ctx, data, len);
  return 1;
}

int TRT_GUEST_ABI trt_CryptGetHashParam(void* hHash, u32 param, u8* data,
                                        u32* data_len, u32 flags) {
  (void)flags;
  const u32 h = (u32)(uintptr_t)hHash;
  if ((h >> 16) != 0xC41Au || (h & 0xFFFFu) >= 32 ||
      !g_crypt_hashes[h & 0xFFFFu].used || !data_len) {
    token_set_last_error(6);
    return 0;
  }
  trt_hash_ctx copy = g_crypt_hashes[h & 0xFFFFu].ctx;
  const u32 dlen = trt_hash_digest_len(copy.alg);
  if (param == 4 /* HP_HASHSIZE */) {
    if (data && *data_len >= 4) { *(u32*)data = dlen; *data_len = 4; return 1; }
    *data_len = 4;
    if (!data) return 1;
    token_set_last_error(234);
    return 0;
  }
  if (param == 2 /* HP_HASHVAL */) {
    if (!data) { *data_len = dlen; return 1; }
    if (*data_len < dlen) { *data_len = dlen; token_set_last_error(234); return 0; }
    trt_hash_final(&copy, data);
    *data_len = dlen;
    return 1;
  }
  token_set_last_error(87);
  return 0;
}

int TRT_GUEST_ABI trt_CryptDestroyHash(void* hHash) {
  const u32 h = (u32)(uintptr_t)hHash;
  if ((h >> 16) != 0xC41Au || (h & 0xFFFFu) >= 32) {
    token_set_last_error(6);
    return 0;
  }
  g_crypt_hashes[h & 0xFFFFu].used = false;
  return 1;
}

// ETW Event* no-ops directly exported on advapi32 (besides ntdll forward)
u32 TRT_GUEST_ABI reg_EventRegister(const void* id, void* cb, void* ctx, u64* h) {
  (void)id; (void)cb; (void)ctx;
  if (h) *h = 0x45545701ull;
  return 0;
}
u32 TRT_GUEST_ABI reg_EventUnregister(u64) { return 0; }
u32 TRT_GUEST_ABI reg_EventWrite(u64, const void*, u32, void*) { return 0; }
u32 TRT_GUEST_ABI reg_EventWriteEx(u64, const void*, u64, u32, const void*,
                                   const void*, u32, void*) { return 0; }
u32 TRT_GUEST_ABI reg_EventWriteTransfer(u64, const void*, const void*,
                                         const void*, u32, void*) { return 0; }
u32 TRT_GUEST_ABI reg_EventWriteString(u64, u8, u64, const u16*) { return 0; }
u32 TRT_GUEST_ABI reg_EventSetInformation(u64, u32, const void*, u32) { return 0; }
// Run 96 Outlast: legacy ETW TraceMessage (variadic). No trace session is
// ever enabled on the bridge, so the message is dropped and the call
// succeeds -- the same contract as the EventWrite family above.
u32 TRT_GUEST_ABI reg_TraceMessage(u64 /*handle*/, u32 /*flags*/,
                                   const void* /*guid*/, u16 /*num*/, ...) {
  return 0;  // ERROR_SUCCESS
}
// Run 102 (OMORI os-fallback): kernel-object security descriptors are
// stored per handle (Set then Get round-trips the exact bytes); an unset
// handle answers the minimal self-relative descriptor. Pipe-client
// impersonation has no client identity to assume: named failure.
namespace {
std::mutex g_kobj_mu;
struct kobj_sd { void* handle; u32 len; u8 bytes[512]; };
kobj_sd g_kobj_sd[16];
}  // namespace
int TRT_STDCALL trt_IsBadReadPtr(const void*, u64);
// The descriptor has no total length field. Copy the relative header and
// named components only, never guessed trailing bytes or padding in gaps.
static bool copy_relative_sd(kobj_sd& tmp, const void* sd) {
  const u8* data = (const u8*)sd;
  if (trt_IsBadReadPtr(data, 4) || data[0] != 1 || !(data[3] & 0x80) ||
      trt_IsBadReadPtr(data, 20)) return false;
  memcpy(tmp.bytes, data, 20);
  tmp.len = 20;
  for (unsigned i = 0; i < 4; ++i) {
    u32 off;
    memcpy(&off, tmp.bytes + 4 + i * 4, 4);
    if (!off) continue;
    if (off < 20 || (off & 3) || off > sizeof(tmp.bytes) - 8 ||
        trt_IsBadReadPtr(data + off, 8)) return false;
    const u8* part = data + off;
    u32 size;
    if (i < 2) {
      if (part[0] != 1 || part[1] > 15) return false;
      size = 8u + 4u * part[1];
    } else {
      if (part[0] != 2 && part[0] != 4) return false;
      size = (u32)part[2] | ((u32)part[3] << 8);
      if (size < 8 || (size & 3)) return false;
    }
    if (size > sizeof(tmp.bytes) - off || trt_IsBadReadPtr(part, size)) return false;
    memcpy(tmp.bytes + off, part, size);
    if (tmp.len < off + size) tmp.len = off + size;
  }
  return true;
}
int TRT_GUEST_ABI reg_SetKernelObjectSecurity(void* handle, u32 /*info*/,
                                              const void* sd) {
  if (!handle || !sd) { trt_SetLastError(87); return 0; }
  kobj_sd next{};
  next.handle = handle;
  if (!copy_relative_sd(next, sd)) { trt_SetLastError(1338); return 0; }
  std::lock_guard<std::mutex> guard(g_kobj_mu);
  kobj_sd* slot = nullptr;
  for (auto& e : g_kobj_sd) if (e.handle == handle) slot = &e;
  if (!slot)
    for (auto& e : g_kobj_sd) if (!e.handle) { slot = &e; break; }
  if (!slot) { trt_SetLastError(8); return 0; }  // ERROR_NOT_ENOUGH_MEMORY
  *slot = next;
  return 1;
}
int TRT_GUEST_ABI reg_GetKernelObjectSecurity(void* handle, u32 /*info*/,
                                              void* sd, u32 len,
                                              u32* needed) {
  if (!handle) { trt_SetLastError(6); return 0; }
  const u8* src = nullptr;
  u32 src_len = 20;
  static const u8 k_min_sd[20] = {1, 0, 0x00, 0x80};  // rev1, self-relative
  std::lock_guard<std::mutex> guard(g_kobj_mu);
  src = k_min_sd;
  for (auto& e : g_kobj_sd)
    if (e.handle == handle) { src = e.bytes; src_len = e.len; }
  if (needed) *needed = src_len;
  if (!sd || len < src_len) {
    trt_SetLastError(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  memcpy(sd, src, src_len);
  return 1;
}
int TRT_GUEST_ABI reg_ImpersonateNamedPipeClient(void* /*pipe*/) {
  // No pipe client identity exists in the single-guest runtime.
  trt_SetLastError(1008);  // ERROR_NO_TOKEN
  return 0;
}
u32 TRT_GUEST_ABI reg_EventActivityIdControl(u32 ctrl, void* guid) {
  if (!guid) return 87;
  if (ctrl == 1 || ctrl == 3 || ctrl == 4) memset(guid, 0, 16);
  return 0;
}

// advapi32!SystemFunction036 (RtlGenRandom): Win64 guest-ABI CSPRNG fill.
static int TRT_GUEST_ABI trt_SystemFunction036(void* buf, unsigned long len) {
  trt_csprng_fill((u8*)buf, (u32)len);
  return 1;  // TRUE
}

// exported for the test harness (the dstoragecore IAT-gap bind)
void* trt_bridge_SystemFunction036(void* buf, unsigned long len) {
  return (void*)(uintptr_t)trt_SystemFunction036(buf, len);
}

u32 TRT_GUEST_ABI reg_EnumDynamicTimeZoneInformation(u32 index, void* info) {
  if (!info) return 87;  // ERROR_INVALID_PARAMETER
  if (index > 0) return 259;  // ERROR_NO_MORE_ITEMS
  u8* b = (u8*)info;
  memset(b, 0, 432);
  static const u16 k_utc[] = {'U', 'T', 'C', 0};
  memcpy(b + 4, k_utc, sizeof(k_utc));     // StandardName
  memcpy(b + 88, k_utc, sizeof(k_utc));    // DaylightName
  memcpy(b + 172, k_utc, sizeof(k_utc));   // TimeZoneKeyName
  return 0;  // ERROR_SUCCESS
}

u32 TRT_GUEST_ABI reg_GetDynamicTimeZoneInformationEffectiveYears(
    const void* info, u32* first_year, u32* last_year) {
  (void)info;
  if (!first_year || !last_year) return 87;
  *first_year = 2020;
  *last_year = 2030;
  return 0;
}

u32 TRT_GUEST_ABI reg_EnumerateTraceGuidsEx(u32 info_class, const void* in_buf,
                                            u32 in_sz, void* out_buf,
                                            u32 out_sz, u32* req_sz) {
  (void)info_class; (void)in_buf; (void)in_sz; (void)out_buf; (void)out_sz;
  if (req_sz) *req_sz = 0;
  return 0;  // ERROR_SUCCESS (zero active ETW trace sessions)
}

// ---- Sekiro audit gaps (2026-11-21) ----
// sekiro.exe and fmodex64.dll import 15 more advapi32 functions than the
// registry/token/CryptoAPI core above. RegOpenKeyA and RegEnumKeyA are real
// wrappers onto the ExW implementations; the rest are fail-visible: no
// crypto-provider keys, no event log, and no security model exist on the
// console, so they log the call and return the API's own failure value
// instead of killing the load.
int TRT_GUEST_ABI trt_RegOpenKeyA(u64 hkey, const char* subkey, void** out) {
  return trt_RegOpenKeyExA(hkey, subkey, 0, 0, out);
}

int TRT_GUEST_ABI trt_RegEnumKeyExA(u64, u32, char*, u32*, u32*, char*, u32*, void*);
int TRT_GUEST_ABI trt_RegEnumKeyA(u64 hkey, u32 index, char* name, u32 cchName) {
  return trt_RegEnumKeyExA(hkey, index, name, &cchName, nullptr, nullptr, nullptr, nullptr);
}

// run 95: TETR.IO os-fallback — RegEnumKeyA existed, the W spelling did
// not, so it resolved to the real console advapi32.
int TRT_GUEST_ABI trt_RegEnumKeyW(u64 hkey, u32 index, u16* name,
                                  u32 cchName) {
  return trt_RegEnumKeyExW(hkey, index, name, &cchName, nullptr, nullptr, nullptr, nullptr);
}

// Forward declaration: defined below the A-twins.
int TRT_GUEST_ABI trt_RegCreateKeyTransactedW(u64 hkey, const u16* subkey,
                                              u32 reserved, void* cls,
                                              u32 options, u32 sam, void* sa,
                                              void** out, u32* disposition,
                                              void* tx, void* ext);

// ---- ANSI twins (games import the A forms just as often as the W forms) ----
// Each converts ANSI to UTF-16 and delegates to the W implementation, so the
// hive behaviour is identical for both spellings.
int TRT_GUEST_ABI trt_RegCreateKeyExA(u64 hkey, const char* subkey, u32 reserved,
                                       void* cls, u32 options, u32 sam,
                                       void* security, void** out, u32* disposition) {
  u16 w[REG_MAX_PATH];
  if (subkey) ascii_to_u16(subkey, w, REG_MAX_PATH);
  return trt_RegCreateKeyExW(hkey, subkey ? w : nullptr, reserved, cls, options,
                             sam, security, out, disposition);
}

int TRT_GUEST_ABI trt_RegCreateKeyA(u64 hkey, const char* subkey, void** out) {
  return trt_RegCreateKeyExA(hkey, subkey, 0, nullptr, 0, 0, nullptr, out, nullptr);
}

int TRT_GUEST_ABI trt_RegEnumKeyExA(u64 hkey, u32 index, char* name, u32* name_len,
                                     u32* reserved, char* cls, u32* class_len,
                                     void* last_write) {
  if (!name || !name_len || (cls && !class_len)) return 87;
  u16 w[256], empty_class = 0;
  u32 len = *name_len < 256 ? *name_len : 256;
  const int rc = trt_RegEnumKeyExW(hkey, index, w, &len, reserved,
                                  cls ? &empty_class : nullptr, class_len, last_write);
  if (rc != REG_SUCCESS) return rc;
  for (u32 i = 0; i <= len; ++i) name[i] = (char)w[i];
  if (cls) *cls = 0;
  *name_len = len;
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegQueryInfoKeyA(u64 hkey, char* cls, u32* cb_cls,
                                       u32* reserved, u32* subkeys,
                                       u32* max_subkey_len, u32* max_cls_len,
                                       u32* values, u32* max_val_name_len,
                                       u32* max_val_len, void* sd, void* ft) {
  // The W version ignores the class string (no class on console keys).
  (void)cls;
  return trt_RegQueryInfoKeyW(hkey, nullptr, cb_cls, reserved, subkeys,
                              max_subkey_len, max_cls_len, values,
                              max_val_name_len, max_val_len, sd, ft);
}

int TRT_GUEST_ABI trt_RegEnumValueA(u64 hkey, u32 index, char* name, u32* chars,
                                    u32* reserved, u32* type, u8* data, u32* bytes) {
  return enum_value(hkey,index,name,chars,reserved,type,data,bytes,true);
}

int TRT_GUEST_ABI trt_RegSetValueA(u64 hkey, const char* subkey, u32 type,
                                    const char* data, u32 cbData) {
  // Legacy RegSetValue sets the DEFAULT value of (sub)key, creating the key
  // if needed. The default value is stored under "(Default)", matching the
  // lookup convention in RegQueryValueExA/RegSetValueExA.
  u16 wsub[256];
  if (subkey) ascii_to_u16(subkey, wsub, 256);
  void* key = nullptr;
  const int rc = trt_RegCreateKeyExW(hkey, subkey ? wsub : nullptr, 0, nullptr,
                                     0, 0, nullptr, &key, nullptr);
  if (rc != REG_SUCCESS || !key)
    return rc != REG_SUCCESS ? rc : REG_ERROR_INVALID_HANDLE;
  const u64 hk = (u64)(uintptr_t)key;
  static const u16 k_default[] = {'(', 'D', 'e', 'f', 'a', 'u', 'l', 't', ')', 0};
  int out_rc = REG_SUCCESS;
  if ((type == TRT_REG_SZ || type == TRT_REG_EXPAND_SZ || type == 7u) && data && cbData > 0 &&
      cbData <= 1024) {
    u16 wbuf[1024];
    for (u32 i = 0; i < cbData; ++i) wbuf[i] = (u16)(u8)data[i];
    out_rc = trt_RegSetValueExW(hk, k_default, 0, type, (const u8*)wbuf,
                                cbData * 2);
  } else {
    out_rc = trt_RegSetValueExW(hk, k_default, 0, type, (const u8*)data,
                                cbData);
  }
  trt_RegCloseKey(hk);
  return out_rc;
}

int TRT_GUEST_ABI trt_RegGetValueA(u64 hkey, const char* subkey,
                                    const char* value, u32 flags, u32* type,
                                    u8* data, u32* bytes) {
  u16 wsub[256];
  u16 wval[128];
  if (subkey) ascii_to_u16(subkey, wsub, 256);
  if (value) ascii_to_u16(value, wval, 128);
  return get_value(hkey, subkey ? wsub : nullptr,
                   value ? wval : nullptr, flags, type, data, bytes, true);
}

int TRT_GUEST_ABI trt_RegCreateKeyTransactedA(
    u64 hkey, const char* subkey, u32 reserved, void* cls, u32 options, u32 sam,
    void* sa, void** out, u32* disposition, void* tx, void* ext) {
  u16 w[256];
  if (subkey) ascii_to_u16(subkey, w, 256);
  return trt_RegCreateKeyTransactedW(hkey, subkey ? w : nullptr, reserved, cls,
                                     options, sam, sa, out, disposition, tx,
                                     ext);
}

namespace {
const struct { u32 type; const char* name; } k_crypt_providers[2] = {
    {1, "Microsoft Enhanced Cryptographic Provider v1.0"},
    {24, "Microsoft Enhanced RSA and AES Cryptographic Provider"},
};
int crypt_enum_providers(u32 index, u32* reserved, u32 flags, u32* prov_type,
                         void* prov_name, u32* prov_name_len, bool ansi) {
  if (reserved || flags || !prov_type || !prov_name_len) {
    token_set_last_error(87); return 0;
  }
  if (index >= 2) { token_set_last_error(259); return 0; }  // ERROR_NO_MORE_ITEMS
  const char* name = k_crypt_providers[index].name;
  const u32 chars = (u32)strlen(name) + 1;
  const u32 need = ansi ? chars : chars * 2;
  *prov_type = k_crypt_providers[index].type;
  if (!prov_name) { *prov_name_len = need; return 1; }
  if (*prov_name_len < need) {
    *prov_name_len = need;
    token_set_last_error(234);  // ERROR_MORE_DATA
    return 0;
  }
  if (ansi) {
    memcpy(prov_name, name, chars);
  } else {
    for (u32 i = 0; i < chars; ++i) ((u16*)prov_name)[i] = (u16)(u8)name[i];
  }
  *prov_name_len = need;
  return 1;
}
}  // namespace
int TRT_GUEST_ABI trt_CryptEnumProvidersW(u32 index, u32* reserved, u32 flags,
                                          u32* prov_type, u16* prov_name,
                                          u32* prov_name_len) {
  return crypt_enum_providers(index, reserved, flags, prov_type, prov_name,
                              prov_name_len, false);
}
int TRT_GUEST_ABI trt_CryptEnumProvidersA(u32 index, u32* reserved, u32 flags,
                                          u32* prov_type, char* prov_name,
                                          u32* prov_name_len) {
  return crypt_enum_providers(index, reserved, flags, prov_type, prov_name,
                              prov_name_len, true);
}
int TRT_GUEST_ABI trt_CryptEnumProviderTypesW(u32 index, u32* reserved,
                                              u32 flags, u32* prov_type,
                                              u16* type_name,
                                              u32* type_name_len) {
  // Same two types, by their type names.
  if (reserved || flags || !prov_type || !type_name_len) {
    token_set_last_error(87); return 0;
  }
  static const char* k_names[2] = {"RSA Full (Signature and Key Exchange)",
                                   "RSA Full and AES"};
  if (index >= 2) { token_set_last_error(259); return 0; }
  const u32 chars = (u32)strlen(k_names[index]) + 1;
  *prov_type = k_crypt_providers[index].type;
  if (!type_name) { *type_name_len = chars * 2; return 1; }
  if (*type_name_len < chars * 2) {
    *type_name_len = chars * 2;
    token_set_last_error(234);
    return 0;
  }
  for (u32 i = 0; i < chars; ++i) type_name[i] = (u16)(u8)k_names[index][i];
  *type_name_len = chars * 2;
  return 1;
}
int TRT_GUEST_ABI trt_CryptEnumProviderTypesA(u32 index, u32* reserved,
                                              u32 flags, u32* prov_type,
                                              char* type_name,
                                              u32* type_name_len) {
  u16 wide[64] = {};
  u32 wide_len = type_name ? *type_name_len * 2 : 0;
  if (wide_len > sizeof(wide)) wide_len = sizeof(wide);
  u32 need = 0;
  if (!trt_CryptEnumProviderTypesW(index, reserved, flags, prov_type,
                                   type_name ? wide : nullptr,
                                   type_name ? &wide_len : &need)) {
    if (type_name_len) *type_name_len = (type_name ? wide_len : need) / 2;
    return 0;
  }
  if (!type_name) { *type_name_len = need / 2; return 1; }
  const u32 chars = wide_len / 2;
  for (u32 i = 0; i < chars; ++i) type_name[i] = (char)wide[i];
  *type_name_len = chars;
  return 1;
}

int TRT_GUEST_ABI trt_CryptExportKey(u64 hKey, u64 hExpKey, u32 blob_type,
                                     u32 flags, u8* data, u32* data_len) {
  (void)hKey; (void)hExpKey; (void)blob_type; (void)flags; (void)data;
  (void)data_len;
  trt_core_log("advapi32: CryptExportKey -> FALSE (no crypto keys)");
  token_set_last_error(0x8009000Du);  // NTE_NO_KEY
  return 0;
}

int TRT_GUEST_ABI trt_CryptGetProvParam(u64 hProv, u32 param, u8* data,
                                        u32* data_len, u32 flags) {
  int idx = -1;
  if (!crypt_prov_valid((void*)(uintptr_t)hProv, &idx) || !data_len) {
    token_set_last_error(0x80090001u); return 0;  // NTE_BAD_UID
  }
  u32 type = 1;
  {
    std::lock_guard<std::mutex> guard(g_crypt_prov_mu);
    type = g_crypt_provs[idx].type;
  }
  // PP_ENUMALGS (1) / PP_ENUMALGS_EX (22): walk the hash algorithms this
  // provider actually serves. flags CRYPT_FIRST (1) restarts the walk.
  if (param == 1 || param == 22) {
    static thread_local u32 enum_pos = 0;
    static const struct { u32 alg; u32 bits; const char* name; } k_algs[3] = {
        {0x8003u, 128, "MD5"}, {0x8004u, 160, "SHA1"}, {0x800Cu, 256, "SHA256"}};
    if (flags & 1u) enum_pos = 0;
    if (enum_pos >= 3) { token_set_last_error(259); return 0; }
    const auto& a = k_algs[enum_pos];
    // PROV_ENUMALGS: ALG_ID, bitlen, name_len, name[20]; _EX adds defaults.
    const u32 need = param == 1 ? 32u : 88u;
    if (!data) { *data_len = need; return 1; }
    if (*data_len < need) {
      *data_len = need; token_set_last_error(234); return 0;
    }
    memset(data, 0, need);
    const u32 nlen = (u32)strlen(a.name) + 1;
    memcpy(data, &a.alg, 4);
    if (param == 1) {
      memcpy(data + 4, &a.bits, 4);
      memcpy(data + 8, &nlen, 4);
      memcpy(data + 12, a.name, nlen);
    } else {  // PROV_ENUMALGS_EX (88 bytes)
      memcpy(data + 4, &a.bits, 4);   // dwDefaultLen
      memcpy(data + 8, &a.bits, 4);   // dwMinLen
      memcpy(data + 12, &a.bits, 4);  // dwMaxLen
      memcpy(data + 20, &nlen, 4);    // dwNameLen (dwProtocols=0 at +16)
      memcpy(data + 24, a.name, nlen);
      memcpy(data + 44, &nlen, 4);    // dwLongNameLen
      memcpy(data + 48, a.name, nlen);
    }
    *data_len = need;
    ++enum_pos;
    return 1;
  }
  const char* name = type == 24 ? k_crypt_providers[1].name
                                : k_crypt_providers[0].name;
  u32 dword_val = 0;
  const u8* src = nullptr;
  u32 need = 0;
  switch (param) {
    case 2:  // PP_NAME (ANSI even from the W-less API)
      src = (const u8*)name; need = (u32)strlen(name) + 1; break;
    case 3:  // PP_IMPTYPE: CRYPT_IMPL_SOFTWARE
      dword_val = 1; src = (const u8*)&dword_val; need = 4; break;
    case 5:  // PP_VERSION: 2.0
      dword_val = 0x00020000u; src = (const u8*)&dword_val; need = 4; break;
    case 6:  // PP_CONTAINER: ephemeral context, empty name
      src = (const u8*)""; need = 1; break;
    case 17:  // PP_PROVTYPE
      dword_val = type; src = (const u8*)&dword_val; need = 4; break;
    default:
      token_set_last_error(87); return 0;
  }
  if (!data) { *data_len = need; return 1; }
  if (*data_len < need) {
    *data_len = need; token_set_last_error(234); return 0;
  }
  memcpy(data, src, need);
  *data_len = need;
  return 1;
}

int TRT_GUEST_ABI trt_CryptGetUserKey(u64 hProv, u32 key_spec, u64* user_key) {
  (void)hProv; (void)key_spec; (void)user_key;
  if (user_key) *user_key = 0;
  trt_core_log("advapi32: CryptGetUserKey -> FALSE (no user keys)");
  token_set_last_error(0x8009000Du);  // NTE_NO_KEY
  return 0;
}

int TRT_GUEST_ABI trt_CryptSetHashParam(u64 hHash, u32 param, const u8* data,
                                        u32 flags) {
  (void)hHash; (void)param; (void)data; (void)flags;
  trt_core_log("advapi32: CryptSetHashParam -> FALSE (hash params unsupported)");
  token_set_last_error(87);
  return 0;
}

int TRT_GUEST_ABI trt_CryptSignHashW(u64 hHash, u32 key_spec,
                                     const u16* description, u32 flags,
                                     u8* signature, u32* sig_len) {
  (void)hHash; (void)key_spec; (void)description; (void)flags;
  (void)signature; (void)sig_len;
  trt_core_log("advapi32: CryptSignHashW -> FALSE (no signing keys)");
  token_set_last_error(0x8009000Du);  // NTE_NO_KEY
  return 0;
}

// CryptVerifySignatureA/W: the legacy provider has no RSA public-key
// verification backend on the console (CryptImportKey's public-key blobs have
// no verify path here), so a signature can never be proven valid. Reject
// missing/empty inputs as ERROR_INVALID_PARAMETER, and otherwise answer FALSE
// with NTE_BAD_SIGNATURE -- never TRUE without an actual verification.
int TRT_GUEST_ABI trt_CryptVerifySignatureW(u64 hHash, const u8* pbSignature,
                                            u32 dwSigLen, u64 hPubKey,
                                            const u16* szDescription,
                                            u32 dwFlags) {
  (void)szDescription; (void)dwFlags;
  if (!hHash || !pbSignature || dwSigLen == 0 || !hPubKey) {
    trt_core_log("advapi32: CryptVerifySignatureW -> FALSE "
                 "(invalid parameter)");
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  trt_core_log("advapi32: CryptVerifySignatureW -> FALSE "
               "(NTE_BAD_SIGNATURE; no key verification backend)");
  token_set_last_error(0x80090006u);  // NTE_BAD_SIGNATURE
  return 0;
}

int TRT_GUEST_ABI trt_CryptVerifySignatureA(u64 hHash, const u8* pbSignature,
                                            u32 dwSigLen, u64 hPubKey,
                                            const char* szDescription,
                                            u32 dwFlags) {
  (void)szDescription; (void)dwFlags;
  if (!hHash || !pbSignature || dwSigLen == 0 || !hPubKey) {
    trt_core_log("advapi32: CryptVerifySignatureA -> FALSE "
                 "(invalid parameter)");
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  trt_core_log("advapi32: CryptVerifySignatureA -> FALSE "
               "(NTE_BAD_SIGNATURE; no key verification backend)");
  token_set_last_error(0x80090006u);  // NTE_BAD_SIGNATURE
  return 0;
}

// ---- Event log (real, append-only file + core log) ----
// There is no Windows Event Log service on the console, but ReportEvent
// has a real destination here: C:\eventlog.txt on the guest drive and the
// Tiramisu core log. Registration returns a real source record; remote
// servers are rejected honestly.
struct event_source_rec {
  u32 magic;
  char source[128];
  u32 read_cursor;  // next record number for sequential ReadEventLog
};
// R14: ReportEvent also lands in a bounded in-memory ring so the read side
// (OpenEventLog/GetNumberOfEventLogRecords/ReadEventLog) reports the same
// local log the file append writes -- not a fake empty service log.
struct event_ring_rec {
  u32 number;
  u32 time_generated;
  u16 type;
  u16 category;
  u32 event_id;
  char source[128];
  char message[768];
};
event_ring_rec g_event_ring[128];
u32 g_event_ring_count = 0;   // valid entries (<=128)
u32 g_event_next_number = 1;  // record numbers start at 1
std::mutex g_event_mu;
static void* event_source_new(const char* source) {
  event_source_rec* r = (event_source_rec*)calloc(1, sizeof(event_source_rec));
  if (!r) return nullptr;
  r->magic = 0x45564E54u;  // 'EVNT'
  snprintf(r->source, sizeof(r->source), "%s", source ? source : "Application");
  return r;
}
static int event_report(void* handle, u16 type, u16 category, u32 event_id,
                        const char* message) {
  event_source_rec* r = (event_source_rec*)handle;
  if (!r || r->magic != 0x45564E54u) {
    token_set_last_error(6);  // ERROR_INVALID_HANDLE
    return 0;
  }
  {
    std::lock_guard<std::mutex> guard(g_event_mu);
    event_ring_rec& rec = g_event_ring[(g_event_next_number - 1) % 128];
    rec.number = g_event_next_number++;
    rec.time_generated = (u32)time(nullptr);
    rec.type = type;
    rec.category = category;
    rec.event_id = event_id;
    snprintf(rec.source, sizeof(rec.source), "%s", r->source);
    snprintf(rec.message, sizeof(rec.message), "%s", message ? message : "");
    if (g_event_ring_count < 128) ++g_event_ring_count;
  }
  char line[1024];
  snprintf(line, sizeof(line), "eventlog: %s type=%u category=%u id=%u %s",
           r->source, type, category, event_id, message ? message : "");
  trt_core_log(line);
  static const u16 k_path[] = {'c', ':', '\\', 'e', 'v', 'e', 'n', 't',
                               'l', 'o', 'g', '.', 't', 'x', 't', 0};
  char host[1024] = {};
  if (trt_vfs_resolve_utf16_rw(k_path, 1, host, sizeof(host)) == 0 && host[0]) {
    if (FILE* f = fopen(host, "ab")) {
      fprintf(f, "%s\n", line);
      fclose(f);
    }
  }
  return 1;
}

void* TRT_GUEST_ABI trt_RegisterEventSourceW(const u16* server,
                                             const u16* source) {
  if (server && server[0]) {  // no remote event log
    token_set_last_error(53);  // ERROR_BAD_NETPATH
    return nullptr;
  }
  if (!source || !source[0]) { token_set_last_error(87); return nullptr; }
  char utf8[128] = {};
  trt_utf16_to_utf8(source, utf8, sizeof(utf8));
  return event_source_new(utf8);
}

void* TRT_GUEST_ABI trt_RegisterEventSourceA(const char* server,
                                             const char* source) {
  if (server && server[0]) { token_set_last_error(53); return nullptr; }
  if (!source || !source[0]) { token_set_last_error(87); return nullptr; }
  return event_source_new(source);
}

int TRT_GUEST_ABI trt_DeregisterEventSource(void* hEventLog) {
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u) {
    token_set_last_error(6);  // ERROR_INVALID_HANDLE
    return 0;
  }
  free(r);
  return 1;
}

// Read side over the same local ring. OpenEventLog's source name selects
// the log label; records are the ones ReportEvent stored this process.
void* TRT_GUEST_ABI trt_OpenEventLogW(const u16* server, const u16* source) {
  if (server && server[0]) { token_set_last_error(53); return nullptr; }
  char utf8[128] = "Application";
  if (source && source[0]) trt_utf16_to_utf8(source, utf8, sizeof(utf8));
  return event_source_new(utf8);
}
void* TRT_GUEST_ABI trt_OpenEventLogA(const char* server, const char* source) {
  if (server && server[0]) { token_set_last_error(53); return nullptr; }
  return event_source_new(source && source[0] ? source : "Application");
}
int TRT_GUEST_ABI trt_CloseEventLog(void* hEventLog) {
  return trt_DeregisterEventSource(hEventLog);
}
int TRT_GUEST_ABI trt_GetNumberOfEventLogRecords(void* hEventLog, u32* count) {
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u || !count) {
    token_set_last_error(r && count ? 6 : 87);
    return 0;
  }
  std::lock_guard<std::mutex> guard(g_event_mu);
  *count = g_event_ring_count;
  return 1;
}
int TRT_GUEST_ABI trt_GetOldestEventLogRecord(void* hEventLog, u32* oldest) {
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u || !oldest) {
    token_set_last_error(r && oldest ? 6 : 87);
    return 0;
  }
  std::lock_guard<std::mutex> guard(g_event_mu);
  if (!g_event_ring_count) { token_set_last_error(38); return 0; }  // EOF
  *oldest = g_event_next_number - g_event_ring_count;
  return 1;
}
int TRT_GUEST_ABI trt_ClearEventLogW(void* hEventLog, const u16* backup) {
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u) { token_set_last_error(6); return 0; }
  if (backup && backup[0]) {  // no .evt backup format here; named, not faked
    trt_core_log("advapi32: ClearEventLog with backup -> ERROR_NOT_SUPPORTED");
    token_set_last_error(50);
    return 0;
  }
  std::lock_guard<std::mutex> guard(g_event_mu);
  g_event_ring_count = 0;
  return 1;
}
int TRT_GUEST_ABI trt_ClearEventLogA(void* hEventLog, const char* backup) {
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u) { token_set_last_error(6); return 0; }
  if (backup && backup[0]) { token_set_last_error(50); return 0; }
  std::lock_guard<std::mutex> guard(g_event_mu);
  g_event_ring_count = 0;
  return 1;
}
int TRT_GUEST_ABI trt_BackupEventLogW(void* hEventLog, const u16* backup) {
  (void)backup;
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u) { token_set_last_error(6); return 0; }
  trt_core_log("advapi32: BackupEventLog -> ERROR_NOT_SUPPORTED (no .evt format)");
  token_set_last_error(50);
  return 0;
}
int TRT_GUEST_ABI trt_BackupEventLogA(void* hEventLog, const char* backup) {
  (void)backup;
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u) { token_set_last_error(6); return 0; }
  token_set_last_error(50);
  return 0;
}
int TRT_GUEST_ABI trt_NotifyChangeEventLog(void* hEventLog, void* hevent) {
  (void)hevent;
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u) { token_set_last_error(6); return 0; }
  trt_core_log("advapi32: NotifyChangeEventLog -> ERROR_NOT_SUPPORTED");
  token_set_last_error(50);
  return 0;
}
namespace {
// EVENTLOGRECORD (56-byte header) + source name + computer name + user SID
// + one message string, DWORD-padded, trailing Length. A variant writes
// ANSI strings, W writes UTF-16, matching the real record layout.
int read_event_log(void* hEventLog, u32 flags, u32 record_offset, void* buf,
                   u32 buf_size, u32* bytes_read, u32* min_bytes, bool ansi) {
  event_source_rec* r = (event_source_rec*)hEventLog;
  if (!r || r->magic != 0x45564E54u || !bytes_read || !min_bytes) {
    token_set_last_error(r && bytes_read && min_bytes ? 6 : 87);
    return 0;
  }
  *bytes_read = 0;
  *min_bytes = 0;
  const bool forwards = (flags & 0x0008u) != 0;   // EVENTLOG_FORWARDS_READ
  const bool backwards = (flags & 0x0004u) != 0;  // EVENTLOG_BACKWARDS_READ
  const bool seek = (flags & 0x0002u) != 0;       // EVENTLOG_SEEK_READ
  if (forwards == backwards) { token_set_last_error(87); return 0; }
  std::lock_guard<std::mutex> guard(g_event_mu);
  if (!g_event_ring_count) { token_set_last_error(38); return 0; }  // EOF
  const u32 oldest = g_event_next_number - g_event_ring_count;
  const u32 newest = g_event_next_number - 1;
  u32 want = 0;
  if (seek) {
    want = record_offset;
  } else if (r->read_cursor >= oldest && r->read_cursor <= newest) {
    want = r->read_cursor;
  } else {
    want = forwards ? oldest : newest;
  }
  if (want < oldest || want > newest) {
    token_set_last_error(38);  // ERROR_HANDLE_EOF
    return 0;
  }
  const event_ring_rec& rec = g_event_ring[(want - 1) % 128];
  const u32 width = ansi ? 1u : 2u;
  const u32 src_bytes = ((u32)strlen(rec.source) + 1) * width;
  const u32 comp_bytes = 5 * width;  // "XBOX"
  const u32 sid_bytes = sizeof(k_sid_bytes);
  const u32 msg_bytes = ((u32)strlen(rec.message) + 1) * width;
  u32 total = 56 + src_bytes + comp_bytes + sid_bytes + msg_bytes + width + 4;
  total = (total + 3u) & ~3u;
  *min_bytes = total;
  if (!buf || buf_size < total) {
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  u8* out = (u8*)buf;
  memset(out, 0, total);
  auto put32 = [&](u32 off, u32 v) { memcpy(out + off, &v, 4); };
  auto put16 = [&](u32 off, u16 v) { memcpy(out + off, &v, 2); };
  put32(0, total);                 // Length
  put32(8, rec.number);            // RecordNumber
  put32(12, rec.time_generated);   // TimeGenerated
  put32(16, rec.time_generated);   // TimeWritten
  put32(20, rec.event_id);         // EventID
  put16(24, rec.type);             // EventType
  put16(26, 1);                    // NumStrings
  put16(28, rec.category);         // EventCategory
  const u32 sid_off = 56 + src_bytes + comp_bytes;
  const u32 str_off = sid_off + sid_bytes;
  put32(36, str_off);              // StringOffset
  put32(40, sid_bytes);            // UserSidLength
  put32(44, sid_off);              // UserSidOffset
  put32(48, 0);                    // DataLength
  put32(52, str_off + msg_bytes + width);  // DataOffset
  auto put_str = [&](u32 off, const char* s) {
    if (ansi) memcpy(out + off, s, strlen(s) + 1);
    else for (u32 i = 0; s[i]; ++i) ((u16*)(out + off))[i] = (u16)(u8)s[i];
  };
  put_str(56, rec.source);
  put_str(56 + src_bytes, "XBOX");
  memcpy(out + sid_off, k_sid_bytes, sid_bytes);
  put_str(str_off, rec.message);
  put32(total - 4, total);  // trailing Length
  *bytes_read = total;
  r->read_cursor = forwards ? want + 1 : (want > oldest ? want - 1 : 0);
  return 1;
}
}  // namespace
int TRT_GUEST_ABI trt_ReadEventLogW(void* hEventLog, u32 flags,
                                    u32 record_offset, void* buf, u32 buf_size,
                                    u32* bytes_read, u32* min_bytes) {
  return read_event_log(hEventLog, flags, record_offset, buf, buf_size,
                        bytes_read, min_bytes, false);
}
int TRT_GUEST_ABI trt_ReadEventLogA(void* hEventLog, u32 flags,
                                    u32 record_offset, void* buf, u32 buf_size,
                                    u32* bytes_read, u32* min_bytes) {
  return read_event_log(hEventLog, flags, record_offset, buf, buf_size,
                        bytes_read, min_bytes, true);
}

int TRT_GUEST_ABI trt_ReportEventW(void* hEventLog, u16 type, u16 category,
                                   u32 event_id, void* user_sid,
                                   u16 num_strings, u32 data_size,
                                   const u16** strings, void* data) {
  (void)user_sid; (void)data_size; (void)data;
  char message[768] = {};
  for (u16 i = 0; strings && i < num_strings; ++i) {
    char part[256] = {};
    if (strings[i]) trt_utf16_to_utf8(strings[i], part, sizeof(part));
    if (i) strncat(message, " | ", sizeof(message) - strlen(message) - 1);
    strncat(message, part, sizeof(message) - strlen(message) - 1);
  }
  return event_report(hEventLog, type, category, event_id, message);
}

int TRT_GUEST_ABI trt_ReportEventA(void* hEventLog, u16 type, u16 category,
                                   u32 event_id, void* user_sid,
                                   u16 num_strings, u32 data_size,
                                   const char** strings, void* data) {
  (void)user_sid; (void)data_size; (void)data;
  char message[768] = {};
  for (u16 i = 0; strings && i < num_strings; ++i) {
    if (i) strncat(message, " | ", sizeof(message) - strlen(message) - 1);
    if (strings[i])
      strncat(message, strings[i], sizeof(message) - strlen(message) - 1);
  }
  return event_report(hEventLog, type, category, event_id, message);
}

int TRT_GUEST_ABI trt_RegCreateKeyTransactedW(
    u64 hkey, const u16* subkey, u32 reserved, void* cls, u32 options, u32 sam,
    void* sa, void** out, u32* disposition, void* tx, void* ext) {
  (void)tx; (void)ext;
  return trt_RegCreateKeyExW(hkey, subkey, reserved, cls, options, sam, sa, out,
                             disposition);
}

// run111 (horizon-launcher os-fallback): transacted open over the same hive;
// the transaction handle is not modelled (same stance as the Create twin).
int TRT_GUEST_ABI trt_RegOpenKeyTransactedW(u64 hkey, const u16* subkey,
                                            u32 options, u32 sam, void** out,
                                            void* tx, void* ext) {
  (void)tx; (void)ext;
  return trt_RegOpenKeyExW(hkey, subkey, options, sam, out);
}

// ---- Security descriptor / ACL struct ops (real, in-memory) ----
// The console has no security model to enforce, but SDs and ACLs are pure
// memory layout (MS spec / Wine security.c): games build them, query them,
// and pass them to file/registry calls. These implement the real struct
// semantics. A NULL DACL means allow-all (the on-disk truth here, matching
// ConvertStringSecurityDescriptorW and GetEffectiveRightsFromAclW); only
// operations on real kernel objects return ERROR_NOT_SUPPORTED.
//
// Guest is x86-64: absolute SD = 40 bytes (Revision/Sbz1/Control + 4 ptrs at
// 8/16/24/32); self-relative SD = 20-byte header + u32 offsets.
// SE control bits: OWNER_DEFAULTED 0x1, GROUP_DEFAULTED 0x2, DACL_PRESENT
// 0x4, DACL_DEFAULTED 0x8, SACL_PRESENT 0x10, SACL_DEFAULTED 0x20,
// SELF_RELATIVE 0x8000.

static bool sd_is_relative(const void* sd) {
  if (!sd) return false;
  const u8* b = (const u8*)sd;
  return ((u16)(b[2] | (b[3] << 8)) & 0x8000) != 0;
}

// ACL helpers (defined below, used by GetSecurityDescriptorLength and
// MakeSelfRelativeSD above).
static u16 acl_count(const void* acl);
static const void* acl_ace_at(const void* acl, u32 index);
static u32 acl_used_len(const void* acl);

static u16 sd_get_control(const void* sd) {
  return (u16)(((const u8*)sd)[2] | (((const u8*)sd)[3] << 8));
}

static void sd_set_control(void* sd, u16 c) {
  ((u8*)sd)[2] = (u8)(c & 0xff);
  ((u8*)sd)[3] = (u8)(c >> 8);
}

// Field readers that work for both absolute and self-relative SDs.
static const void* sd_field_ptr(const void* sd, int which) {
  // which: 0=Owner 1=Group 2=Sacl 3=Dacl
  if (!sd) return nullptr;
  if (sd_is_relative(sd)) {
    u32 off = 0;
    memcpy(&off, (const u8*)sd + 4 + which * 4, 4);
    return off ? (const u8*)sd + off : nullptr;
  }
  void* p = nullptr;
  memcpy(&p, (const u8*)sd + 8 + which * 8, 8);
  return p;
}

static bool sd_set_field(void* sd, int which, const void* val, u16 present_bit,
                         int defaulted) {
  if (!sd || sd_is_relative(sd)) {
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return false;
  }
  memcpy((u8*)sd + 8 + which * 8, &val, 8);
  u16 c = sd_get_control(sd);
  if (val) c |= present_bit;
  else c &= (u16)~present_bit;
  if (defaulted) c |= (u16)(present_bit << 1);
  else c &= (u16)~(present_bit << 1);
  sd_set_control(sd, c);
  return true;
}

int TRT_GUEST_ABI trt_InitializeSecurityDescriptor(void* sd, u32 revision) {
  if (!sd || revision != 1) {
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  memset(sd, 0, 40);  // sizeof(SECURITY_DESCRIPTOR) on x64
  ((u8*)sd)[0] = 1;   // SECURITY_DESCRIPTOR_REVISION
  return 1;
}

int TRT_GUEST_ABI trt_SetSecurityDescriptorDacl(void* sd, int dacl_present,
                                                void* acl, int dacl_defaulted) {
  if (!sd) { token_set_last_error(87); return 0; }
  if (!sd_set_field(sd, 3, dacl_present ? acl : nullptr, 0x4, dacl_defaulted))
    return 0;
  return 1;
}

int TRT_GUEST_ABI trt_SetSecurityDescriptorSacl(void* sd, int sacl_present,
                                                void* acl, int sacl_defaulted) {
  if (!sd) { token_set_last_error(87); return 0; }
  if (!sd_set_field(sd, 2, sacl_present ? acl : nullptr, 0x10, sacl_defaulted))
    return 0;
  return 1;
}

int TRT_GUEST_ABI trt_SetSecurityDescriptorOwner(void* sd, void* owner,
                                                 int owner_defaulted) {
  if (!sd) { token_set_last_error(87); return 0; }
  if (!sd_set_field(sd, 0, owner, 0x0, owner_defaulted)) return 0;
  u16 c = sd_get_control(sd);
  if (owner_defaulted) c |= 0x1;
  else c &= (u16)~0x1;
  sd_set_control(sd, c);
  return 1;
}

int TRT_GUEST_ABI trt_SetSecurityDescriptorGroup(void* sd, void* group,
                                                 int group_defaulted) {
  if (!sd) { token_set_last_error(87); return 0; }
  if (!sd_set_field(sd, 1, group, 0x0, group_defaulted)) return 0;
  u16 c = sd_get_control(sd);
  if (group_defaulted) c |= 0x2;
  else c &= (u16)~0x2;
  sd_set_control(sd, c);
  return 1;
}

int TRT_GUEST_ABI trt_GetSecurityDescriptorDacl(const void* sd, int* dacl_present,
                                                void** dacl, int* dacl_defaulted) {
  if (!sd) { token_set_last_error(87); return 0; }
  const u16 c = sd_get_control(sd);
  if (dacl_present) *dacl_present = (c & 0x4) ? 1 : 0;
  if (dacl) *dacl = (void*)sd_field_ptr(sd, 3);
  if (dacl_defaulted) *dacl_defaulted = (c & 0x8) ? 1 : 0;
  return 1;
}

int TRT_GUEST_ABI trt_GetSecurityDescriptorSacl(const void* sd, int* sacl_present,
                                                void** sacl, int* sacl_defaulted) {
  if (!sd) { token_set_last_error(87); return 0; }
  const u16 c = sd_get_control(sd);
  if (sacl_present) *sacl_present = (c & 0x10) ? 1 : 0;
  if (sacl) *sacl = (void*)sd_field_ptr(sd, 2);
  if (sacl_defaulted) *sacl_defaulted = (c & 0x20) ? 1 : 0;
  return 1;
}

int TRT_GUEST_ABI trt_GetSecurityDescriptorOwner(const void* sd, void** owner,
                                                 int* owner_defaulted) {
  if (!sd) { token_set_last_error(87); return 0; }
  if (owner) *owner = (void*)sd_field_ptr(sd, 0);
  if (owner_defaulted) *owner_defaulted = (sd_get_control(sd) & 0x1) ? 1 : 0;
  return 1;
}

int TRT_GUEST_ABI trt_GetSecurityDescriptorGroup(const void* sd, void** group,
                                                 int* group_defaulted) {
  if (!sd) { token_set_last_error(87); return 0; }
  if (group) *group = (void*)sd_field_ptr(sd, 1);
  if (group_defaulted) *group_defaulted = (sd_get_control(sd) & 0x2) ? 1 : 0;
  return 1;
}

u32 TRT_GUEST_ABI trt_GetSecurityDescriptorLength(const void* sd) {
  if (!sd) return 0;
  if (!sd_is_relative(sd)) return 40;
  u32 len = 20;
  const void* o = sd_field_ptr(sd, 0);
  const void* g = sd_field_ptr(sd, 1);
  const void* s = sd_field_ptr(sd, 2);
  const void* d = sd_field_ptr(sd, 3);
  if (o && trt_IsValidSid(o)) len += trt_GetLengthSid(o);
  if (g && trt_IsValidSid(g)) len += trt_GetLengthSid(g);
  if (s) len += acl_used_len(s);
  if (d) len += acl_used_len(d);
  return len;
}

int TRT_GUEST_ABI trt_GetSecurityDescriptorControl(const void* sd, u16* control,
                                                   u32* revision) {
  if (!sd || !control || !revision) {
    token_set_last_error(87);
    return 0;
  }
  *control = sd_get_control(sd);
  *revision = 1;
  return 1;
}

int TRT_GUEST_ABI trt_SetSecurityDescriptorControl(void* sd, u16 control_bits_of_interest,
                                                   u16 control_bits_to_set) {
  if (!sd) { token_set_last_error(87); return 0; }
  u16 c = sd_get_control(sd);
  c = (u16)((c & ~control_bits_of_interest) |
            (control_bits_to_set & control_bits_of_interest));
  sd_set_control(sd, c);
  return 1;
}

int TRT_GUEST_ABI trt_IsValidSecurityDescriptor(const void* sd) {
  if (!sd) return 0;
  const u8* b = (const u8*)sd;
  if (b[0] != 1) return 0;
  if (sd_is_relative(sd)) {
    // Offsets must be 0 or in-bounds (>= 20) and 4-aligned. We deliberately
    // do NOT dereference the SIDs here: a malformed SD could point outside
    // guest memory, and a wild read would fault the host.
    for (int i = 0; i < 4; ++i) {
      u32 off = 0;
      memcpy(&off, b + 4 + i * 4, 4);
      if (!off) continue;
      if (off < 20 || (off & 3)) return 0;
    }
    return 1;
  }
  return 1;  // absolute: revision + null-able pointers is enough
}

int TRT_GUEST_ABI trt_MakeSelfRelativeSD(const void* sd, void* dest, u32* dest_len) {
  if (!sd || !dest_len) { token_set_last_error(87); return 0; }
  if (sd_is_relative(sd)) {
    const u32 need = trt_GetSecurityDescriptorLength(sd);
    if (!dest || *dest_len < need) {
      *dest_len = need;
      token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
      return 0;
    }
    memcpy(dest, sd, need);
    return 1;
  }
  const void* o = sd_field_ptr(sd, 0);
  const void* g = sd_field_ptr(sd, 1);
  const void* s = sd_field_ptr(sd, 2);
  const void* d = sd_field_ptr(sd, 3);
  u32 o_len = (o && trt_IsValidSid(o)) ? trt_GetLengthSid(o) : 0;
  u32 g_len = (g && trt_IsValidSid(g)) ? trt_GetLengthSid(g) : 0;
  u32 s_len = s ? acl_used_len(s) : 0;
  u32 d_len = d ? acl_used_len(d) : 0;
  const u32 need = 20 + o_len + g_len + s_len + d_len;
  if (!dest || *dest_len < need) {
    *dest_len = need;
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  *dest_len = need;
  u8* out = (u8*)dest;
  memset(out, 0, need);
  out[0] = 1;
  u16 c = (u16)(sd_get_control(sd) | 0x8000);  // SE_SELF_RELATIVE
  out[2] = (u8)(c & 0xff);
  out[3] = (u8)(c >> 8);
  u32 off = 20;
  if (o_len) { *(u32*)(out + 4) = off; memcpy(out + off, o, o_len); off += o_len; }
  if (g_len) { *(u32*)(out + 8) = off; memcpy(out + off, g, g_len); off += g_len; }
  if (s_len) { *(u32*)(out + 12) = off; memcpy(out + off, s, s_len); off += s_len; }
  if (d_len) { *(u32*)(out + 16) = off; memcpy(out + off, d, d_len); off += d_len; }
  return 1;
}

static thread_local bool t_thread_impersonating = false;

static void* alloc_dup_token_slot() {
  std::lock_guard<std::mutex> guard(g_token_mu);
  for (int i = 0; i < 8; ++i) {
    if (!g_token_used[i]) {
      g_token_used[i] = true;
      return (void*)(uintptr_t)(TOKEN_HANDLE_TAG | (u32)(i + 1));
    }
  }
  return nullptr;
}

int TRT_GUEST_ABI trt_OpenThreadToken(void* thread, u32 desired, int open_as_self,
                                      void** token_out) {
  (void)thread; (void)open_as_self;
  if (!token_out) { token_set_last_error(87); return 0; }
  *token_out = nullptr;
  if (!t_thread_impersonating) {
    token_set_last_error(1008);  // ERROR_NO_TOKEN
    return 0;
  }
  return trt_OpenProcessToken(nullptr, desired, token_out) != nullptr ? 1 : 0;
}

int TRT_GUEST_ABI trt_DuplicateToken(void* existing_token, int imp_level,
                                     void** dup_out) {
  (void)imp_level;
  if (!dup_out) { token_set_last_error(87); return 0; }
  *dup_out = nullptr;
  if (!token_is_valid((u32)(uintptr_t)existing_token)) {
    token_set_last_error(6);  // ERROR_INVALID_HANDLE
    return 0;
  }
  void* nt = alloc_dup_token_slot();
  if (!nt) { token_set_last_error(5); return 0; }
  *dup_out = nt;
  return 1;
}

int TRT_GUEST_ABI trt_ImpersonateLoggedOnUser(void* token) {
  if (!token_is_valid((u32)(uintptr_t)token)) {
    token_set_last_error(6);
    return 0;
  }
  t_thread_impersonating = true;
  return 1;
}

int TRT_GUEST_ABI trt_RevertToSelf(void) {
  t_thread_impersonating = false;
  return 1;
}

// ImpersonateSelf(SECURITY_IMPERSONATION_LEVEL): the console guest runs as a
// single interactive user with no token separation. There is no other token
// to adopt, so a valid level succeeds (TRUE) without changing the thread's
// token; RevertToSelf remains valid. Levels 0..3 are SecurityAnonymous,
// SecurityIdentification, SecurityImpersonation and SecurityDelegation.
int TRT_GUEST_ABI trt_ImpersonateSelf(u32 imp_level) {
  if (imp_level > 3) {
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  return 1;
}

static u32 sid_byte_len(const u8* sid) {
  if (!sid) return 0;
  return 8u + (u32)sid[1] * 4u;
}

int TRT_GUEST_ABI trt_CopySid(u32 dest_len, void* dest, const void* src) {
  if (!dest || !src) { token_set_last_error(87); return 0; }
  const u32 need = sid_byte_len((const u8*)src);
  if (dest_len < need || need < 8 || need > 68) {
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  memcpy(dest, src, need);
  return 1;
}

namespace {
// R14: one identity everywhere -- GetUserName/GetUserNameEx report
// "tiramisu", the token user SID is S-1-5-88-1-1001, and account lookup
// maps exactly that SID (plus the well-known SIDs the token carries) and
// nothing else. Previously LookupAccountSidW returned Player/XBOX for ANY
// SID bytes, including SYSTEM and garbage.
struct account_entry {
  const u8* sid;
  u32 sid_len;
  const char* name;
  const char* domain;
  u32 use;  // SID_NAME_USE
};
constexpr u8 k_sid_system[] = {1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0};
constexpr u8 k_sid_local_service[] = {1, 1, 0, 0, 0, 0, 0, 5, 19, 0, 0, 0};
constexpr u8 k_sid_network_service[] = {1, 1, 0, 0, 0, 0, 0, 5, 20, 0, 0, 0};
constexpr u8 k_sid_admins[] = {1, 2, 0, 0, 0, 0, 0, 5,
                                32, 0, 0, 0, 32, 2, 0, 0};  // S-1-5-32-544
const account_entry k_accounts[] = {
    {k_sid_bytes, sizeof(k_sid_bytes), "tiramisu", "XBOX", 1},       // User
    {k_sid_primary_group, sizeof(k_sid_primary_group), "None", "XBOX", 2},
    {k_sid_everyone, sizeof(k_sid_everyone), "Everyone", "", 5},
    {k_sid_authenticated, sizeof(k_sid_authenticated),
     "Authenticated Users", "NT AUTHORITY", 5},
    {k_sid_interactive, sizeof(k_sid_interactive), "INTERACTIVE",
     "NT AUTHORITY", 5},
    {k_sid_system, sizeof(k_sid_system), "SYSTEM", "NT AUTHORITY", 5},
    {k_sid_local_service, sizeof(k_sid_local_service), "LOCAL SERVICE",
     "NT AUTHORITY", 5},
    {k_sid_network_service, sizeof(k_sid_network_service), "NETWORK SERVICE",
     "NT AUTHORITY", 5},
    {k_sid_users, sizeof(k_sid_users), "Users", "BUILTIN", 4},       // Alias
    {k_sid_admins, sizeof(k_sid_admins), "Administrators", "BUILTIN", 4},
};
bool account_name_ieq(const char* a, const char* b) {
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
    ++a; ++b;
  }
  return *a == *b;
}
int lookup_account_sid(const void* sid, void* name, u32* cch_name,
                       void* domain, u32* cch_domain, u32* use, bool ansi) {
  if (!cch_name || !cch_domain) { token_set_last_error(87); return 0; }
  const u8* s = (const u8*)sid;
  if (!s || s[0] != 1 || s[1] == 0 || s[1] > 15) {
    token_set_last_error(1337);  // ERROR_INVALID_SID
    return 0;
  }
  const u32 len = sid_byte_len(s);
  const account_entry* hit = nullptr;
  for (const auto& e : k_accounts) {
    if (e.sid_len == len && memcmp(e.sid, s, len) == 0) { hit = &e; break; }
  }
  if (!hit) { token_set_last_error(1332); return 0; }  // ERROR_NONE_MAPPED
  const u32 nu = (u32)strlen(hit->name), nd = (u32)strlen(hit->domain);
  if (!name || !domain || *cch_name <= nu || *cch_domain <= nd) {
    *cch_name = nu + 1;
    *cch_domain = nd + 1;
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  if (ansi) {
    memcpy(name, hit->name, nu + 1);
    memcpy(domain, hit->domain, nd + 1);
  } else {
    for (u32 i = 0; i <= nu; ++i) ((u16*)name)[i] = (u16)(u8)hit->name[i];
    for (u32 i = 0; i <= nd; ++i) ((u16*)domain)[i] = (u16)(u8)hit->domain[i];
  }
  *cch_name = nu;
  *cch_domain = nd;
  if (use) *use = hit->use;
  return 1;
}
int lookup_account_name(const char* account, void* sid, u32* cb_sid,
                        void* domain, u32* cch_domain, u32* use, bool ansi) {
  if (!account || !account[0] || !cb_sid || !cch_domain) {
    token_set_last_error(87); return 0;
  }
  // Accept "name" or "DOMAIN\name"; the domain, when given, must match.
  const char* slash = strrchr(account, '\\');
  const char* name = slash ? slash + 1 : account;
  char dom[64] = {};
  if (slash) {
    const size_t dl = (size_t)(slash - account);
    if (dl >= sizeof(dom)) { token_set_last_error(1332); return 0; }
    memcpy(dom, account, dl);
  }
  const account_entry* hit = nullptr;
  for (const auto& e : k_accounts) {
    if (!account_name_ieq(e.name, name)) continue;
    if (slash && !account_name_ieq(e.domain, dom)) continue;
    hit = &e;
    break;
  }
  if (!hit) { token_set_last_error(1332); return 0; }  // ERROR_NONE_MAPPED
  const u32 nd = (u32)strlen(hit->domain);
  if (!sid || !domain || *cb_sid < hit->sid_len || *cch_domain <= nd) {
    *cb_sid = hit->sid_len;
    *cch_domain = nd + 1;
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  memcpy(sid, hit->sid, hit->sid_len);
  if (ansi) {
    memcpy(domain, hit->domain, nd + 1);
  } else {
    for (u32 i = 0; i <= nd; ++i) ((u16*)domain)[i] = (u16)(u8)hit->domain[i];
  }
  *cb_sid = hit->sid_len;
  *cch_domain = nd;
  if (use) *use = hit->use;
  return 1;
}
}  // namespace

int TRT_GUEST_ABI trt_LookupAccountSidW(const u16* sys, const void* sid,
                                        u16* name, u32* cch_name,
                                        u16* domain, u32* cch_domain,
                                        u32* use) {
  if (sys && sys[0]) {  // no remote account database
    token_set_last_error(53);  // ERROR_BAD_NETPATH
    return 0;
  }
  return lookup_account_sid(sid, name, cch_name, domain, cch_domain, use, false);
}
int TRT_GUEST_ABI trt_LookupAccountSidA(const char* sys, const void* sid,
                                        char* name, u32* cch_name,
                                        char* domain, u32* cch_domain,
                                        u32* use) {
  if (sys && sys[0]) { token_set_last_error(53); return 0; }
  return lookup_account_sid(sid, name, cch_name, domain, cch_domain, use, true);
}
int TRT_GUEST_ABI trt_LookupAccountNameW(const u16* sys, const u16* account,
                                         void* sid, u32* cb_sid, u16* domain,
                                         u32* cch_domain, u32* use) {
  if (sys && sys[0]) { token_set_last_error(53); return 0; }
  char abuf[256] = {};
  if (account) trt_utf16_to_utf8(account, abuf, sizeof(abuf));
  return lookup_account_name(account ? abuf : nullptr, sid, cb_sid, domain,
                             cch_domain, use, false);
}
int TRT_GUEST_ABI trt_LookupAccountNameA(const char* sys, const char* account,
                                         void* sid, u32* cb_sid, char* domain,
                                         u32* cch_domain, u32* use) {
  if (sys && sys[0]) { token_set_last_error(53); return 0; }
  return lookup_account_name(account, sid, cb_sid, domain, cch_domain, use, true);
}

u32 TRT_GUEST_ABI trt_GetNamedSecurityInfoW(
    const u16* name, u32 obj_type, u32 sec_info, void** owner, void** group,
    void** dacl, void** sacl, void** sd) {
  (void)name; (void)obj_type; (void)sec_info;
  if (owner) *owner = nullptr;
  if (group) *group = nullptr;
  if (dacl) *dacl = nullptr;
  if (sacl) *sacl = nullptr;
  if (sd) *sd = nullptr;
  return 50u;  // ERROR_NOT_SUPPORTED (no host ACL security model on console)
}

u32 TRT_GUEST_ABI trt_SetNamedSecurityInfoW(
    const u16* name, u32 obj_type, u32 sec_info, void* owner, void* group,
    void* dacl, void* sacl) {
  (void)name; (void)obj_type; (void)sec_info;
  (void)owner; (void)group; (void)dacl; (void)sacl;
  return 50u;  // ERROR_NOT_SUPPORTED
}

// (trt_SetEntriesInAclW is defined above as a real implementation, batch 2a)

void TRT_GUEST_ABI trt_BuildTrusteeWithSidW(void* trustee, void* sid) {
  if (!trustee) return;
  memset(trustee, 0, 32);  // sizeof(TRUSTEE_W) on x64
  *(void**)((u8*)trustee + 24) = sid;  // ptstrName = sid
}

u32 TRT_GUEST_ABI trt_GetEffectiveRightsFromAclW(void* acl, const void* trustee,
                                                 u32* access_rights) {
  (void)acl; (void)trustee;
  if (access_rights) *access_rights = 0x001F01FFu;  // FILE_ALL_ACCESS
  return 0;  // ERROR_SUCCESS
}

// ---- ACL struct ops (real, in-memory) ----
// ACL header (guest x64): AclRevision(1) Sbz1(1) AclSize(2) AceCount(2)
// Sbz2(2) = 8 bytes; ACEs follow. ACE header: AceType(1) AceFlags(1)
// AceSize(2); ACCESS_ALLOWED/DENIED_ACE adds Mask(4) + SID; SYSTEM_AUDIT_ACE
// adds Mask(4) + SID. ACE types: ALLOW 0, DENY 1, AUDIT 2, ALARM 3.

static u16 acl_size(const void* acl) {
  return *(const u16*)((const u8*)acl + 2);
}

// Bytes actually used by the ACL (header + ACEs), not its capacity.
static u32 acl_used_len(const void* acl) {
  u32 used = 8;
  for (u32 i = 0; i < acl_count(acl); ++i) {
    const void* ace = acl_ace_at(acl, i);
    if (!ace) break;
    used += *(const u16*)((const u8*)ace + 2);
  }
  return used;
}

static u16 acl_count(const void* acl) {
  return *(const u16*)((const u8*)acl + 4);
}


static const void* acl_ace_at(const void* acl, u32 index) {
  const u8* p = (const u8*)acl + 8;
  for (u32 i = 0; i < index; ++i) {
    if (p + 4 > (const u8*)acl + acl_size(acl)) return nullptr;
    p += *(const u16*)(p + 2);
  }
  return p;
}

int TRT_GUEST_ABI trt_InitializeAcl(void* acl, u32 acl_size_bytes, u32 revision) {
  if (!acl || acl_size_bytes < 8 || revision < 1 || revision > 4) {
    token_set_last_error(87);
    return 0;
  }
  memset(acl, 0, 8);
  ((u8*)acl)[0] = (u8)revision;
  *(u16*)((u8*)acl + 2) = (u16)acl_size_bytes;
  *(u16*)((u8*)acl + 4) = 0;
  return 1;
}

int TRT_GUEST_ABI trt_GetAclInformation(const void* acl, void* info, u32 info_len,
                                        u32 cls) {
  if (!acl || !info) { token_set_last_error(87); return 0; }
  if (cls == 1) {  // AclRevisionInformation: DWORD AclRevision
    if (info_len < 4) { token_set_last_error(122); return 0; }
    *(u32*)info = ((const u8*)acl)[0];
    return 1;
  }
  if (cls == 2) {  // AclSizeInformation: AceCount, AceBytesInUse, AceBytesFree
    if (info_len < 12) { token_set_last_error(122); return 0; }
    const u16 total = acl_size(acl);
    u32 used = 8;
    for (u32 i = 0; i < acl_count(acl); ++i) {
      const void* ace = acl_ace_at(acl, i);
      if (!ace) break;
      used += *(const u16*)((const u8*)ace + 2);
    }
    *(u32*)info = acl_count(acl);
    *(u32*)((u8*)info + 4) = used;
    *(u32*)((u8*)info + 8) = total >= used ? (u32)(total - used) : 0;
    return 1;
  }
  token_set_last_error(87);
  return 0;
}

int TRT_GUEST_ABI trt_SetAclInformation(void* acl, const void* info, u32 info_len,
                                        u32 cls) {
  if (!acl || !info) { token_set_last_error(87); return 0; }
  if (cls == 1) {  // AclRevisionInformation only
    if (info_len < 4) { token_set_last_error(122); return 0; }
    const u32 rev = *(const u32*)info;
    if (rev < 1 || rev > 4) { token_set_last_error(87); return 0; }
    ((u8*)acl)[0] = (u8)rev;
    return 1;
  }
  token_set_last_error(87);
  return 0;
}

int TRT_GUEST_ABI trt_GetAce(const void* acl, u32 index, void** ace_out) {
  if (!acl || !ace_out) { token_set_last_error(87); return 0; }
  *ace_out = nullptr;
  if (index >= acl_count(acl)) {
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  const void* ace = acl_ace_at(acl, index);
  if (!ace) { token_set_last_error(87); return 0; }
  *ace_out = (void*)ace;
  return 1;
}

static int acl_add_ace(void* acl, u8 ace_type, u32 ace_flags, u32 mask,
                       const void* sid) {
  if (!acl || !sid || !trt_IsValidSid(sid)) {
    token_set_last_error(87);
    return 0;
  }
  const u32 sid_len = trt_GetLengthSid(sid);
  const u32 ace_size = 8u + sid_len;
  const u32 total = acl_size(acl);
  u32 used = 8;
  for (u32 i = 0; i < acl_count(acl); ++i) {
    const void* ace = acl_ace_at(acl, i);
    if (!ace) { token_set_last_error(87); return 0; }
    used += *(const u16*)((const u8*)ace + 2);
  }
  if (total < used + ace_size) {
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  u8* ace = (u8*)acl + used;
  ace[0] = ace_type;
  ace[1] = (u8)ace_flags;
  *(u16*)(ace + 2) = (u16)ace_size;
  *(u32*)(ace + 4) = mask;
  memcpy(ace + 8, sid, sid_len);
  *(u16*)((u8*)acl + 4) = (u16)(acl_count(acl) + 1);
  return 1;
}

int TRT_GUEST_ABI trt_AddAccessAllowedAce(void* acl, u32 revision, u32 access_mask,
                                          const void* sid) {
  (void)revision;
  return acl_add_ace(acl, 0, 0, access_mask, sid);
}

int TRT_GUEST_ABI trt_AddAccessDeniedAce(void* acl, u32 revision, u32 access_mask,
                                         const void* sid) {
  (void)revision;
  return acl_add_ace(acl, 1, 0, access_mask, sid);
}

int TRT_GUEST_ABI trt_AddAccessAllowedAceEx(void* acl, u32 revision, u32 ace_flags,
                                            u32 access_mask, const void* sid) {
  (void)revision;
  return acl_add_ace(acl, 0, ace_flags, access_mask, sid);
}

int TRT_GUEST_ABI trt_AddAccessDeniedAceEx(void* acl, u32 revision, u32 ace_flags,
                                           u32 access_mask, const void* sid) {
  (void)revision;
  return acl_add_ace(acl, 1, ace_flags, access_mask, sid);
}

int TRT_GUEST_ABI trt_AddAuditAccessAce(void* acl, u32 revision, u32 access_mask,
                                        const void* sid, int success, int failure) {
  (void)revision; (void)success; (void)failure;
  return acl_add_ace(acl, 2, 0, access_mask, sid);
}

int TRT_GUEST_ABI trt_AddAuditAccessAceEx(void* acl, u32 revision, u32 ace_flags,
                                          u32 access_mask, const void* sid,
                                          int success, int failure) {
  (void)revision; (void)success; (void)failure;
  return acl_add_ace(acl, 2, ace_flags, access_mask, sid);
}

int TRT_GUEST_ABI trt_DeleteAce(void* acl, u32 index) {
  if (!acl || index >= acl_count(acl)) {
    token_set_last_error(87);
    return 0;
  }
  const u8* ace = (const u8*)acl_ace_at(acl, index);
  if (!ace) { token_set_last_error(87); return 0; }
  const u16 ace_size = *(const u16*)(ace + 2);
  const u32 total = acl_size(acl);
  u32 used = 8;
  for (u32 i = 0; i < acl_count(acl); ++i) {
    const void* a = acl_ace_at(acl, i);
    if (!a) { token_set_last_error(87); return 0; }
    used += *(const u16*)((const u8*)a + 2);
  }
  u8* dst = (u8*)ace;
  const u8* src = ace + ace_size;
  const u32 tail = (u32)((u8*)acl + used - src);
  memmove(dst, src, tail);
  *(u16*)((u8*)acl + 4) = (u16)(acl_count(acl) - 1);
  (void)total;
  return 1;
}

int TRT_GUEST_ABI trt_FindFirstFreeAce(void* acl, void** ace_out) {
  if (!acl || !ace_out) { token_set_last_error(87); return 0; }
  u32 used = 8;
  for (u32 i = 0; i < acl_count(acl); ++i) {
    const void* ace = acl_ace_at(acl, i);
    if (!ace) { token_set_last_error(87); return 0; }
    used += *(const u16*)((const u8*)ace + 2);
  }
  *ace_out = (u8*)acl + used;
  return 1;
}

// SetEntriesInAcl: build a new ACL from EXPLICIT_ACCESS entries.
// EXPLICIT_ACCESS_W (guest x64, 48 bytes): grfAccessPermissions(4),
// grfAccessMode(4), grfInheritance(4), pad(4), TRUSTEE_W(32: pMultipleTrustee
// 8, MultipleTrusteeOperation 4, TrusteeForm 4, TrusteeType 4, pad 4,
// ptstrName 8). TrusteeForm: 0=SID, 1=NAME. ACCESS_MODE: 0=NOT_USED,
// 1=GRANT, 2=SET, 3=DENY, 4=REVOKE, 5=SET_AUDIT_SUCCESS, 6=SET_AUDIT_FAILURE.
// New ACL is allocated with trt_runtime_backend()->alloc (freed by LocalFree
// like the Windows heap copy) or malloc as fallback.
static u32 trt_set_entries_in_acl_w(u32 count, const void* entries,
                                    void* old_acl, void** new_acl) {
  if (new_acl) *new_acl = nullptr;
  if (!new_acl || (count && !entries)) return 87;  // ERROR_INVALID_PARAMETER
  // First pass: compute size. Start from old ACL entries (kept unless the
  // new entries revoke/replace them), then add the new ones.
  u32 old_bytes = 0;
  u32 old_count = 0;
  if (old_acl) {
    old_count = acl_count(old_acl);
    for (u32 i = 0; i < old_count; ++i) {
      const void* ace = acl_ace_at(old_acl, i);
      if (!ace) return 87;
      old_bytes += *(const u16*)((const u8*)ace + 2);
    }
  }
  u32 new_bytes = 0;
  for (u32 i = 0; i < count; ++i) {
    const u8* e = (const u8*)entries + (size_t)i * 48;
    const u32 mode = *(const u32*)(e + 4);
    if (mode == 0) continue;  // NOT_USED
    const u32 form = *(const u32*)(e + 28);
    const void* sid = nullptr;
    if (form == 0) {  // TRUSTEE_IS_SID: ptstrName holds the SID
      memcpy(&sid, e + 40, 8);
    } else {
      return 1332;  // ERROR_NONE_MAPPED (name lookup needs a domain)
    }
    if (!sid || !trt_IsValidSid(sid)) return 87;
    new_bytes += 8u + trt_GetLengthSid(sid);
  }
  const u32 total = 8u + old_bytes + new_bytes;
  u8* acl = trt_runtime_backend() ? (u8*)trt_runtime_backend()->alloc(total, 0)
                                  : (u8*)malloc(total);
  if (!acl) return 8;  // ERROR_NOT_ENOUGH_MEMORY
  memset(acl, 0, total);
  acl[0] = 2;  // ACL_REVISION
  *(u16*)(acl + 2) = (u16)total;
  u16 n = 0;
  // Copy old ACEs, dropping any the new entries revoke or replace.
  for (u32 i = 0; i < old_count; ++i) {
    const u8* ace = (const u8*)acl_ace_at(old_acl, i);
    const u16 sz = *(const u16*)(ace + 2);
    const u32 mask = *(const u32*)(ace + 4);
    const void* sid = ace + 8;
    bool drop = false;
    for (u32 j = 0; j < count && !drop; ++j) {
      const u8* e = (const u8*)entries + (size_t)j * 48;
      const u32 mode = *(const u32*)(e + 4);
      const u32 form = *(const u32*)(e + 28);
      if (form != 0) continue;
      const void* esid = nullptr;
      memcpy(&esid, e + 40, 8);
      if (!esid || !trt_EqualSid(sid, esid)) continue;
      if (mode == 4 || mode == 2) drop = true;  // REVOKE / SET replaces
    }
    (void)mask;
    if (drop) continue;
    u8* dst = acl + 8;
    for (u16 k = 0; k < n; ++k) dst += *(const u16*)(dst + 2);
    memcpy(dst, ace, sz);
    ++n;
  }
  // Append new ACEs.
  for (u32 i = 0; i < count; ++i) {
    const u8* e = (const u8*)entries + (size_t)i * 48;
    const u32 mask = *(const u32*)e;
    const u32 mode = *(const u32*)(e + 4);
    const u32 flags = *(const u32*)(e + 8);
    const u32 form = *(const u32*)(e + 28);
    if (mode == 0 || mode == 4) continue;  // NOT_USED / REVOKE (handled above)
    if (form != 0) continue;               // name form already errored above
    const void* sid = nullptr;
    memcpy(&sid, e + 40, 8);
    u8* dst = acl + 8;
    for (u16 k = 0; k < n; ++k) dst += *(const u16*)(dst + 2);
    u8 type = 0;
    if (mode == 3) type = 1;                    // DENY
    else if (mode == 5 || mode == 6) type = 2;  // AUDIT
    dst[0] = type;
    dst[1] = (u8)flags;
    const u32 sid_len = trt_GetLengthSid(sid);
    *(u16*)(dst + 2) = (u16)(8u + sid_len);
    *(u32*)(dst + 4) = mask;
    memcpy(dst + 8, sid, sid_len);
    ++n;
  }
  *(u16*)(acl + 4) = n;
  *new_acl = acl;
  return 0;  // ERROR_SUCCESS
}

u32 TRT_GUEST_ABI trt_SetEntriesInAclW(u32 count, const void* entries,
                                       void* old_acl, void** new_acl) {
  return trt_set_entries_in_acl_w(count, entries, old_acl, new_acl);
}

u32 TRT_GUEST_ABI trt_SetEntriesInAclA(u32 count, const void* entries,
                                       void* old_acl, void** new_acl) {
  // EXPLICIT_ACCESS_A is the same 48-byte layout with a char* name instead
  // of a wchar* name; the SID form (what games actually pass) is identical.
  return trt_set_entries_in_acl_w(count, entries, old_acl, new_acl);
}

u32 TRT_GUEST_ABI trt_GetEffectiveRightsFromAclA(void* acl, const void* trustee,
                                                 u32* access_rights) {
  (void)acl; (void)trustee;
  if (access_rights) *access_rights = 0x001F01FFu;  // FILE_ALL_ACCESS
  return 0;  // ERROR_SUCCESS
}

// ---- SID constructors / converters (real) ----
// SID layout: Revision(1) SubAuthorityCount(1) IdentifierAuthority(6 bytes
// big-endian) SubAuthority[n] (u32 LE). Well-known SIDs from
// WELL_KNOWN_SID_TYPE (winnt.h) / Wine security.c.

// Write a SID into `out` (caller-allocated, `len` bytes). Returns TRUE on
// success; on a too-small buffer sets *len to the needed size.
static int sid_write(void* out, u32* len, u64 authority, u32 count,
                     const u32* subs) {
  const u32 need = 8u + count * 4u;
  if (!len) return 0;
  if (!out || *len < need) {
    *len = need;
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  u8* s = (u8*)out;
  s[0] = 1;  // SID_REVISION
  s[1] = (u8)count;
  for (int i = 0; i < 6; ++i) s[2 + i] = (u8)(authority >> (8 * (5 - i)));
  for (u32 i = 0; i < count; ++i) memcpy(s + 8 + i * 4, &subs[i], 4);
  *len = need;
  return 1;
}

int TRT_GUEST_ABI trt_InitializeSid(void* sid, u32 revision, const u8* authority,
                                    u8 sub_count, u32 sa0, u32 sa1, u32 sa2,
                                    u32 sa3, u32 sa4, u32 sa5, u32 sa6, u32 sa7) {
  if (!sid || !authority || revision != 1 || sub_count > 8) {
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  u64 ia = 0;
  for (int i = 0; i < 6; ++i) ia = (ia << 8) | authority[i];
  const u32 subs[8] = {sa0, sa1, sa2, sa3, sa4, sa5, sa6, sa7};
  u32 len = 8u + (u32)sub_count * 4u;
  return sid_write(sid, &len, ia, sub_count, subs);
}

int TRT_GUEST_ABI trt_CreateWellKnownSid(u32 type, const void* domain_sid,
                                         void* sid, u32* size) {
  // (authority, subauthorities) for the well-known types. A domain SID is
  // only needed for the account-relative types (38-50), which append their
  // RID to it.
  struct wk { u64 auth; u32 n; u32 subs[4]; };
  // (authority, subauthorities) by WELL_KNOWN_SID_TYPE. No designated
  // initializers: they are a C99 extension, banned by -Werror in C++20.
  auto wk_lookup = [](u32 t, struct wk* w) -> bool {
    switch (t) {
      case 0: *w = {0, 1, {0}}; return true;    // WinNullSid S-1-0-0
      case 1: *w = {1, 1, {0}}; return true;    // WinWorldSid S-1-1-0
      case 2: *w = {2, 1, {0}}; return true;    // WinLocalSid S-1-2-0
      case 3: *w = {3, 1, {0}}; return true;    // WinCreatorOwnerSid
      case 4: *w = {3, 1, {1}}; return true;    // WinCreatorGroupSid
      case 5: *w = {3, 1, {2}}; return true;    // WinCreatorOwnerServerSid
      case 6: *w = {3, 1, {3}}; return true;    // WinCreatorGroupServerSid
      case 7: *w = {5, 0, {0}}; return true;    // WinNtAuthoritySid S-1-5
      case 8: *w = {5, 1, {1}}; return true;    // WinDialupSid
      case 9: *w = {5, 1, {2}}; return true;    // WinNetworkSid
      case 10: *w = {5, 1, {3}}; return true;   // WinBatchSid
      case 11: *w = {5, 1, {4}}; return true;   // WinInteractiveSid
      case 12: *w = {5, 1, {6}}; return true;   // WinServiceSid
      case 13: *w = {5, 1, {7}}; return true;   // WinAnonymousSid
      case 14: *w = {5, 1, {8}}; return true;   // WinProxySid
      case 15: *w = {5, 1, {9}}; return true;   // WinEnterpriseControllersSid
      case 16: *w = {5, 1, {10}}; return true;  // WinSelfSid
      case 17: *w = {5, 1, {11}}; return true;  // WinAuthenticatedUserSid
      case 18: *w = {5, 1, {12}}; return true;  // WinRestrictedCodeSid
      case 19: *w = {5, 1, {13}}; return true;  // WinTerminalServerSid
      case 20: *w = {5, 1, {14}}; return true;  // WinRemoteLogonIdSid
      case 22: *w = {5, 1, {18}}; return true;  // WinLocalSystemSid
      case 23: *w = {5, 1, {19}}; return true;  // WinLocalServiceSid
      case 24: *w = {5, 1, {20}}; return true;  // WinNetworkServiceSid
      case 25: *w = {5, 1, {32}}; return true;  // WinBuiltinDomainSid
      case 26: *w = {5, 2, {32, 544}}; return true;  // Administrators
      case 27: *w = {5, 2, {32, 545}}; return true;  // Users
      case 28: *w = {5, 2, {32, 546}}; return true;  // Guests
      case 29: *w = {5, 2, {32, 547}}; return true;  // PowerUsers
      case 30: *w = {5, 2, {32, 548}}; return true;  // AccountOperators
      case 31: *w = {5, 2, {32, 549}}; return true;  // SystemOperators
      case 32: *w = {5, 2, {32, 550}}; return true;  // PrintOperators
      case 33: *w = {5, 2, {32, 551}}; return true;  // BackupOperators
      case 57: *w = {5, 2, {32, 558}}; return true;  // PerfMonitoringUsers
      case 58: *w = {5, 2, {32, 559}}; return true;  // PerfLoggingUsers
      case 62: *w = {5, 2, {32, 568}}; return true;  // IUsers
      case 63: *w = {5, 2, {32, 569}}; return true;  // CryptoOperators
      case 64: *w = {16, 1, {0}}; return true;       // UntrustedLabel
      case 65: *w = {16, 1, {4096}}; return true;    // LowLabel
      case 66: *w = {16, 1, {8192}}; return true;    // MediumLabel
      case 67: *w = {16, 1, {12288}}; return true;   // HighLabel
      case 68: *w = {16, 1, {16384}}; return true;   // SystemLabel
      case 70: *w = {3, 1, {4}}; return true;        // CreatorOwnerRights
      case 75: *w = {5, 2, {32, 573}}; return true;  // EventLogReaders
      case 78: *w = {16, 1, {8448}}; return true;    // MediumPlusLabel
      default: return false;
    }
  };
  // Account-relative types append a RID to the domain SID.
  auto rid_for_type = [](u32 t) -> u32 {
    switch (t) {
      case 38: return 500;
      case 39: return 501;
      case 41: return 512;
      case 42: return 513;
      case 43: return 514;
      case 44: return 515;
      case 45: return 516;
      case 46: return 517;
      case 47: return 518;
      case 48: return 519;
      case 49: return 520;
      case 50: return 553;
      default: return 0;
    }
  };
  if (!size) { token_set_last_error(87); return 0; }
  if (rid_for_type(type)) {
    if (!domain_sid || !trt_IsValidSid(domain_sid)) {
      token_set_last_error(87);
      return 0;
    }
    const u8* d = (const u8*)domain_sid;
    const u32 n = d[1];
    if (n >= 15) { token_set_last_error(87); return 0; }
    u32 subs[15];
    for (u32 i = 0; i < n; ++i) memcpy(&subs[i], d + 8 + i * 4, 4);
    subs[n] = rid_for_type(type);
    u64 ia = 0;
    for (int i = 0; i < 6; ++i) ia = (ia << 8) | d[2 + i];
    return sid_write(sid, size, ia, n + 1, subs);
  }
  struct wk w;
  if (!wk_lookup(type, &w)) {
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  return sid_write(sid, size, w.auth, w.n, w.subs);
}

u8* TRT_GUEST_ABI trt_GetSidIdentifierAuthority(void* sid) {
  if (!sid || !trt_IsValidSid(sid)) {
    token_set_last_error(87);
    return nullptr;
  }
  return (u8*)sid + 2;
}

int TRT_GUEST_ABI trt_ConvertSidToStringSidA(const void* sid, char** str_out) {
  if (!sid || !str_out) { token_set_last_error(87); return 0; }
  u16* wstr = nullptr;
  if (!trt_ConvertSidToStringSidW(sid, &wstr) || !wstr) return 0;
  char* out = (char*)malloc(160);
  if (!out) { token_set_last_error(8); return 0; }
  int i = 0;
  for (; wstr[i] && i < 159; ++i) out[i] = (char)(u8)wstr[i];
  out[i] = 0;
  *str_out = out;
  return 1;
}

// Parse "S-1-<authority>-<sub>..." into a heap SID (freed with LocalFree).
static int parse_sid_string(const char* s, void** sid_out) {
  if (!s || !sid_out) { token_set_last_error(87); return 0; }
  *sid_out = nullptr;
  if (s[0] != 'S' || s[1] != '-' || s[2] != '1' || s[3] != '-') {
    token_set_last_error(87);
    return 0;
  }
  const char* p = s + 4;
  char* end = nullptr;
  unsigned long long ia = strtoull(p, &end, 10);
  if (end == p || *end != '-') { token_set_last_error(87); return 0; }
  if (ia > 0xFFFFFFFFFFFFull) { token_set_last_error(87); return 0; }
  u32 subs[15];
  u32 n = 0;
  p = end + 1;
  while (*p && n < 15) {
    unsigned long v = strtoul(p, &end, 10);
    if (end == p) { token_set_last_error(87); return 0; }
    subs[n++] = (u32)v;
    p = end;
    if (*p == '-') ++p;
    else if (*p) { token_set_last_error(87); return 0; }
  }
  if (n == 0) { token_set_last_error(87); return 0; }
  u8* sid = (u8*)malloc(8u + n * 4u);
  if (!sid) { token_set_last_error(8); return 0; }
  u32 len = 8u + n * 4u;
  if (!sid_write(sid, &len, ia, n, subs)) { free(sid); return 0; }
  *sid_out = sid;
  return 1;
}

int TRT_GUEST_ABI trt_ConvertStringSidToSidW(const u16* str, void** sid_out) {
  if (!str || !sid_out) { token_set_last_error(87); return 0; }
  char utf8[160];
  trt_utf16_to_utf8(str, utf8, sizeof(utf8));
  return parse_sid_string(utf8, sid_out);
}

int TRT_GUEST_ABI trt_ConvertStringSidToSidA(const char* str, void** sid_out) {
  if (!str || !sid_out) { token_set_last_error(87); return 0; }
  return parse_sid_string(str, sid_out);
}

int TRT_GUEST_ABI trt_ConvertStringSecurityDescriptorToSecurityDescriptorA(
    const char* sddl, u32 req, void* sd_out, void* len_out) {
  if (!sddl) { token_set_last_error(87); return 0; }
  u16 w[128];
  ascii_to_u16(sddl, w, 128);
  return trt_ConvertStringSecurityDescriptorToSecurityDescriptorW(w, req,
                                                                  sd_out,
                                                                  len_out);
}

// ---- SDDL serialization (real) ----
// Serialize an SD to SDDL: "O:<owner> G:<group> D:<aces> S:<audit aces>".
// ACEs: (A;;0x<mask>;;;sid) allow, (D;;...) deny, (AU;;...) audit.
static int sd_to_sddl(const void* sd, u32 sec_info, char* out, size_t cap) {
  if (!sd || !out || cap < 8) return 0;
  int o = 0;
  const void* owner = sd_field_ptr(sd, 0);
  const void* group = sd_field_ptr(sd, 1);
  const void* sacl = sd_field_ptr(sd, 2);
  const void* dacl = sd_field_ptr(sd, 3);
  const u16 ctrl = sd_get_control(sd);
  if ((sec_info & 0x1) && owner && trt_IsValidSid(owner)) {
    u16* sstr = nullptr;
    if (trt_ConvertSidToStringSidW(owner, &sstr) && sstr) {
      char tmp[160];
      trt_utf16_to_utf8(sstr, tmp, sizeof(tmp));
      o += snprintf(out + o, cap - o, "O:%s ", tmp);
    }
  }
  if ((sec_info & 0x2) && group && trt_IsValidSid(group)) {
    u16* sstr = nullptr;
    if (trt_ConvertSidToStringSidW(group, &sstr) && sstr) {
      char tmp[160];
      trt_utf16_to_utf8(sstr, tmp, sizeof(tmp));
      o += snprintf(out + o, cap - o, "G:%s ", tmp);
    }
  }
  if ((sec_info & 0x4) && (ctrl & 0x4)) {  // DACL present
    o += snprintf(out + o, cap - o, "D:");
    if (dacl) {
      for (u32 i = 0; i < acl_count(dacl); ++i) {
        const u8* ace = (const u8*)acl_ace_at(dacl, i);
        if (!ace) break;
        const u8 type = ace[0];
        const u32 mask = *(const u32*)(ace + 4);
        const void* asid = ace + 8;
        if (!trt_IsValidSid(asid)) continue;
        u16* sstr = nullptr;
        if (!trt_ConvertSidToStringSidW(asid, &sstr) || !sstr) continue;
        char tmp[160];
        trt_utf16_to_utf8(sstr, tmp, sizeof(tmp));
        const char* t = (type == 1) ? "D" : (type == 2) ? "AU" : "A";
        o += snprintf(out + o, cap - o, "(%s;;0x%x;;;%s)", t, mask, tmp);
      }
    }
    o += snprintf(out + o, cap - o, " ");
  }
  if ((sec_info & 0x8) && (ctrl & 0x10) && sacl) {  // SACL present
    o += snprintf(out + o, cap - o, "S:");
    for (u32 i = 0; i < acl_count(sacl); ++i) {
      const u8* ace = (const u8*)acl_ace_at(sacl, i);
      if (!ace) break;
      const u32 mask = *(const u32*)(ace + 4);
      const void* asid = ace + 8;
      if (!trt_IsValidSid(asid)) continue;
      u16* sstr = nullptr;
      if (!trt_ConvertSidToStringSidW(asid, &sstr) || !sstr) continue;
      char tmp[160];
      trt_utf16_to_utf8(sstr, tmp, sizeof(tmp));
      o += snprintf(out + o, cap - o, "(AU;;0x%x;;;%s)", mask, tmp);
    }
  }
  return o;
}

int TRT_GUEST_ABI trt_ConvertSecurityDescriptorToStringSecurityDescriptorW(
    const void* sd, u32 revision, u32 sec_info, u16** str_out, u32* len_out) {
  if (!sd || revision != 1 || !str_out) {
    token_set_last_error(87);
    return 0;
  }
  char utf8[1024];
  int n = sd_to_sddl(sd, sec_info, utf8, sizeof(utf8));
  if (n <= 0) { token_set_last_error(87); return 0; }
  if (n > 0 && utf8[n - 1] == ' ') utf8[--n] = 0;  // trim trailing space
  u16* out = (u16*)(trt_runtime_backend()
                        ? trt_runtime_backend()->alloc((n + 1) * 2, 0)
                        : malloc((n + 1) * 2));
  if (!out) { token_set_last_error(8); return 0; }
  for (int i = 0; i < n; ++i) out[i] = (u16)(u8)utf8[i];
  out[n] = 0;
  *str_out = out;
  if (len_out) *len_out = (u32)(n + 1);  // TCHARs including the null
  return 1;
}

int TRT_GUEST_ABI trt_ConvertSecurityDescriptorToStringSecurityDescriptorA(
    const void* sd, u32 revision, u32 sec_info, char** str_out, u32* len_out) {
  if (!sd || revision != 1 || !str_out) {
    token_set_last_error(87);
    return 0;
  }
  char utf8[1024];
  int n = sd_to_sddl(sd, sec_info, utf8, sizeof(utf8));
  if (n <= 0) { token_set_last_error(87); return 0; }
  if (n > 0 && utf8[n - 1] == ' ') utf8[--n] = 0;
  char* out = (char*)(trt_runtime_backend()
                          ? trt_runtime_backend()->alloc(n + 1, 0)
                          : malloc(n + 1));
  if (!out) { token_set_last_error(8); return 0; }
  memcpy(out, utf8, n + 1);
  *str_out = out;
  if (len_out) *len_out = (u32)(n + 1);
  return 1;
}

// ---- AccessCheck (real evaluator over the pseudo-token's SID set) ----
// The pseudo-token IS the console user: its SID set is the user SID
// (S-1-5-88-1-1001) plus Everyone, Authenticated Users, Users, Interactive.
// A NULL DACL or an absent DACL means allow-all (the on-disk truth here).
// AccessCheck returns TRUE when it could determine access (even when the
// answer is denied); AccessStatus carries the verdict.
int TRT_GUEST_ABI trt_AccessCheck(const void* sd, void* token, u32 desired,
                                  const void* generic_mapping, void* privileges,
                                  u32* priv_len, u32* granted, int* access_status) {
  if (!sd || !granted || !access_status) {
    token_set_last_error(87);
    return 0;
  }
  *granted = 0;
  *access_status = 0;
  if (priv_len) *priv_len = 0;  // no privileges are ever consulted
  (void)privileges;
  if (token && !token_is_valid((u32)(uintptr_t)token)) {
    token_set_last_error(6);  // ERROR_INVALID_HANDLE
    return 0;
  }
  u32 want = desired;
  if (generic_mapping) {
    const u32* m = (const u32*)generic_mapping;
    u32 mapped = want & 0x0FFFFFFFu;
    if (want & 0x80000000u) mapped |= m[0];  // GENERIC_READ
    if (want & 0x40000000u) mapped |= m[1];  // GENERIC_WRITE
    if (want & 0x20000000u) mapped |= m[2];  // GENERIC_EXECUTE
    if (want & 0x10000000u) mapped |= m[3];  // GENERIC_ALL
    want = mapped;
  }
  const u16 ctrl = sd_get_control(sd);
  const void* dacl = sd_field_ptr(sd, 3);
  if (!(ctrl & 0x4) || !dacl) {  // no DACL present, or NULL DACL: allow all
    *granted = want;
    *access_status = 1;
    return 1;
  }
  // The token's SID set (fixed for the pseudo-token).
  static const u8 k_everyone[] = {1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
  static const u8 k_auth[] = {1, 1, 0, 0, 0, 0, 0, 5, 11, 0, 0, 0};
  static const u8 k_users[] = {1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0,
                               33, 2, 0, 0};
  static const u8 k_interactive[] = {1, 1, 0, 0, 0, 0, 0, 5, 4, 0, 0, 0};
  const void* token_sids[5] = {k_sid_bytes, k_everyone, k_auth, k_users,
                               k_interactive};
  u32 granted_mask = 0;
  u32 denied_mask = 0;
  for (u32 i = 0; i < acl_count(dacl); ++i) {
    const u8* ace = (const u8*)acl_ace_at(dacl, i);
    if (!ace) break;
    const u8 type = ace[0];
    if (type != 0 && type != 1) continue;  // only allow/deny decide access
    const u32 mask = *(const u32*)(ace + 4);
    const void* asid = ace + 8;
    if (!trt_IsValidSid(asid)) continue;
    bool mine = false;
    for (int j = 0; j < 5; ++j)
      if (trt_EqualSid(asid, token_sids[j])) { mine = true; break; }
    if (!mine) continue;
    if (type == 1) denied_mask |= (mask & want);
    else granted_mask |= (mask & want);
  }
  if (denied_mask & want) {
    *granted = granted_mask & ~denied_mask;
    *access_status = 0;
    return 1;
  }
  if ((granted_mask & want) == want) {
    *granted = want;
    *access_status = 1;
    return 1;
  }
  *granted = granted_mask;
  *access_status = 0;
  return 1;
}

u32 TRT_GUEST_ABI trt_GetSecurityInfo(void* handle, u32 obj_type, u32 sec_info,
                                      void** owner, void** group, void** dacl,
                                      void** sacl, void** sd) {
  (void)handle; (void)obj_type; (void)sec_info;
  if (owner) *owner = nullptr;
  if (group) *group = nullptr;
  if (dacl) *dacl = nullptr;
  if (sacl) *sacl = nullptr;
  if (sd) *sd = nullptr;
  return 50u;  // ERROR_NOT_SUPPORTED (kernel objects have no security model)
}

u32 TRT_GUEST_ABI trt_SetSecurityInfo(void* handle, u32 obj_type, u32 sec_info,
                                      void* owner, void* group, void* dacl,
                                      void* sacl) {
  (void)handle; (void)obj_type; (void)sec_info;
  (void)owner; (void)group; (void)dacl; (void)sacl;
  return 50u;  // ERROR_NOT_SUPPORTED
}

void TRT_GUEST_ABI trt_MapGenericMask(u32* access, const void* generic_mapping) {
  if (!access || !generic_mapping) return;
  const u32* m = (const u32*)generic_mapping;
  const u32 a = *access;
  u32 out = a & 0x0FFFFFFFu;
  if (a & 0x80000000u) out |= m[0];  // GENERIC_READ
  if (a & 0x40000000u) out |= m[1];  // GENERIC_WRITE
  if (a & 0x20000000u) out |= m[2];  // GENERIC_EXECUTE
  if (a & 0x10000000u) out |= m[3];  // GENERIC_ALL
  *access = out;
}

int TRT_GUEST_ABI trt_GetFileSecurityW(const u16* file, u32 sec_info, void* sd_out,
                                       u32 sd_len, u32* len_needed) {
  (void)file;
  // A minimal real SD: self-relative, NULL DACL (allow-all), owner = the
  // console user SID. The file itself is not inspected.
  constexpr u32 k_hdr = 20;
  const u32 blob = k_hdr + (u32)sizeof(k_sid_bytes) * 2;
  if (len_needed) *len_needed = blob;
  if (!sd_out || sd_len < blob) {
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  u8* sd = (u8*)sd_out;
  memset(sd, 0, blob);
  sd[0] = 1;
  *(u16*)(sd + 2) = (u16)0x8000;  // SE_SELF_RELATIVE
  *(u32*)(sd + 4) = k_hdr;
  *(u32*)(sd + 8) = k_hdr + (u32)sizeof(k_sid_bytes);
  memcpy(sd + k_hdr, k_sid_bytes, sizeof(k_sid_bytes));
  memcpy(sd + k_hdr + sizeof(k_sid_bytes), k_sid_bytes, sizeof(k_sid_bytes));
  (void)sec_info;
  return 1;
}

int TRT_GUEST_ABI trt_SetFileSecurityW(const u16* file, u32 sec_info,
                                       const void* sd) {
  (void)file; (void)sec_info; (void)sd;
  token_set_last_error(50);  // ERROR_NOT_SUPPORTED (no security model)
  return 0;
}

// ---- BuildTrustee / BuildExplicitAccess / BuildSecurityDescriptor (real) ----
// TRUSTEE_W (guest x64, 32 bytes): pMultipleTrustee(8) op(4) form(4)
// type(4) pad(4) ptstrName(8). EXPLICIT_ACCESS_W (48 bytes):
// mask(4) mode(4) inheritance(4) pad(4) TRUSTEE(32 at offset 16).
void TRT_GUEST_ABI trt_BuildTrusteeWithNameW(void* trustee, const u16* name) {
  if (!trustee) return;
  memset(trustee, 0, 32);
  *(u32*)((u8*)trustee + 12) = 1;  // TrusteeForm = TRUSTEE_IS_NAME
  *(void**)((u8*)trustee + 24) = (void*)name;
}

void TRT_GUEST_ABI trt_BuildTrusteeWithNameA(void* trustee, const char* name) {
  if (!trustee) return;
  memset(trustee, 0, 32);
  *(u32*)((u8*)trustee + 12) = 1;  // TRUSTEE_IS_NAME
  *(void**)((u8*)trustee + 24) = (void*)name;
}

void TRT_GUEST_ABI trt_BuildTrusteeWithSidA(void* trustee, void* sid) {
  if (!trustee) return;
  memset(trustee, 0, 32);  // TrusteeForm = TRUSTEE_IS_SID (0)
  *(void**)((u8*)trustee + 24) = sid;
}

void TRT_GUEST_ABI trt_BuildExplicitAccessWithNameW(void* ea, const u16* name,
                                                    u32 access, u32 mode,
                                                    u32 inheritance) {
  if (!ea) return;
  memset(ea, 0, 48);
  *(u32*)ea = access;
  *(u32*)((u8*)ea + 4) = mode;
  *(u32*)((u8*)ea + 8) = inheritance;
  trt_BuildTrusteeWithNameW((u8*)ea + 16, name);
}

void TRT_GUEST_ABI trt_BuildExplicitAccessWithNameA(void* ea, const char* name,
                                                    u32 access, u32 mode,
                                                    u32 inheritance) {
  if (!ea) return;
  memset(ea, 0, 48);
  *(u32*)ea = access;
  *(u32*)((u8*)ea + 4) = mode;
  *(u32*)((u8*)ea + 8) = inheritance;
  trt_BuildTrusteeWithNameA((u8*)ea + 16, name);
}

// Extract the SID from a SID-form trustee; NULL when the trustee is not
// SID-form (name-form trustees need a domain lookup, which does not exist).
static const void* trustee_sid(const void* trustee) {
  if (!trustee) return nullptr;
  const u32 form = *(const u32*)((const u8*)trustee + 12);
  if (form != 0) return nullptr;  // TRUSTEE_IS_SID only
  const void* sid = nullptr;
  memcpy(&sid, (const u8*)trustee + 24, 8);
  return (sid && trt_IsValidSid(sid)) ? sid : nullptr;
}

u32 TRT_GUEST_ABI trt_BuildSecurityDescriptorW(
    void* owner, void* group, u32 access_count, const void* access_entries,
    u32 audit_count, const void* audit_entries, void* old_sd, u32* sd_size,
    void** new_sd) {
  (void)old_sd;
  if (!new_sd || !sd_size) return 87;  // ERROR_INVALID_PARAMETER
  *new_sd = nullptr;
  const void* owner_sid = owner ? trustee_sid(owner) : nullptr;
  const void* group_sid = group ? trustee_sid(group) : nullptr;
  if ((owner && !owner_sid) || (group && !group_sid))
    return 1332;  // ERROR_NONE_MAPPED (name-form trustee: no domain lookup)
  void* dacl = nullptr;
  void* sacl = nullptr;
  u32 rc = 0;
  if (access_count) {
    rc = trt_set_entries_in_acl_w(access_count, access_entries, nullptr, &dacl);
    if (rc) return rc;
  }
  if (audit_count) {
    rc = trt_set_entries_in_acl_w(audit_count, audit_entries, nullptr, &sacl);
    if (rc) return rc;
  }
  const u32 dacl_len = dacl ? acl_used_len(dacl) : 0;
  const u32 sacl_len = sacl ? acl_used_len(sacl) : 0;
  const u32 total = 40u + dacl_len + sacl_len;
  u8* sd = (u8*)(trt_runtime_backend() ? trt_runtime_backend()->alloc(total, 0)
                                      : malloc(total));
  if (!sd) return 8;  // ERROR_NOT_ENOUGH_MEMORY
  memset(sd, 0, total);
  sd[0] = 1;  // SECURITY_DESCRIPTOR_REVISION
  u16 ctrl = 0;
  u32 off = 40;
  if (owner_sid) {
    memcpy(sd + 8, &owner_sid, 8);
    // owner SID lives in the caller's trustee memory (absolute form)
  }
  if (group_sid) memcpy(sd + 16, &group_sid, 8);
  if (sacl) {
    memcpy(sd + off, sacl, sacl_len);
    void* p = sd + off;
    memcpy(sd + 24, &p, 8);
    ctrl |= 0x10;  // SE_SACL_PRESENT
    off += sacl_len;
  }
  if (dacl) {
    memcpy(sd + off, dacl, dacl_len);
    void* p = sd + off;
    memcpy(sd + 32, &p, 8);
    ctrl |= 0x4;  // SE_DACL_PRESENT
    off += dacl_len;
  }
  sd[2] = (u8)(ctrl & 0xff);
  sd[3] = (u8)(ctrl >> 8);
  *new_sd = sd;
  *sd_size = total;
  return 0;  // ERROR_SUCCESS
}

u32 TRT_GUEST_ABI trt_BuildSecurityDescriptorA(
    void* owner, void* group, u32 access_count, const void* access_entries,
    u32 audit_count, const void* audit_entries, void* old_sd, u32* sd_size,
    void** new_sd) {
  // EXPLICIT_ACCESS_A is layout-identical to the W form for SID trustees.
  return trt_BuildSecurityDescriptorW(owner, group, access_count,
                                      access_entries, audit_count,
                                      audit_entries, old_sd, sd_size, new_sd);
}

// ---- Token / process surface (honest errors where a real model is needed) ----
int TRT_GUEST_ABI trt_SetThreadToken(void* thread, void* token) {
  (void)thread;  // only the current thread is impersonated
  if (!token) {
    t_thread_impersonating = false;
    return 1;
  }
  if (!token_is_valid((u32)(uintptr_t)token)) {
    token_set_last_error(6);  // ERROR_INVALID_HANDLE
    return 0;
  }
  t_thread_impersonating = true;
  return 1;
}

int TRT_GUEST_ABI trt_DuplicateTokenEx(void* existing_token, u32 desired,
                                       void* sa, u32 imp_level, u32 token_type,
                                       void** dup_out) {
  (void)desired; (void)sa; (void)imp_level; (void)token_type;
  if (!dup_out) { token_set_last_error(87); return 0; }
  *dup_out = nullptr;
  if (!token_is_valid((u32)(uintptr_t)existing_token)) {
    token_set_last_error(6);
    return 0;
  }
  void* nt = alloc_dup_token_slot();
  if (!nt) { token_set_last_error(5); return 0; }
  *dup_out = nt;
  return 1;
}

int TRT_GUEST_ABI trt_SetTokenInformation(void* token, u32 cls, void* info,
                                          u32 info_len) {
  (void)token; (void)cls; (void)info; (void)info_len;
  token_set_last_error(50);  // ERROR_NOT_SUPPORTED (pseudo-token is fixed)
  return 0;
}

int TRT_GUEST_ABI trt_CreateProcessAsUserW(void* token, const u16* app,
                                           u16* cmdline, void* pa, void* ta,
                                           int inherit, u32 flags, void* env,
                                           const u16* cur_dir,
                                           const void* startup, void* proc_info) {
  (void)token; (void)app; (void)cmdline; (void)pa; (void)ta;
  (void)inherit; (void)flags; (void)env; (void)cur_dir; (void)startup;
  if (proc_info) memset(proc_info, 0, 24);
  token_set_last_error(5);  // ERROR_ACCESS_DENIED (no child spawn on console)
  return 0;
}

int TRT_GUEST_ABI trt_CreateRestrictedToken(void* token, u32 flags,
                                            u32 disable_count,
                                            const void* disable_sids,
                                            u32 delete_count,
                                            const void* delete_sids,
                                            u32 restrict_count,
                                            const void* restrict_sids,
                                            void** new_token) {
  (void)token; (void)flags; (void)disable_count; (void)disable_sids;
  (void)delete_count; (void)delete_sids; (void)restrict_count;
  (void)restrict_sids;
  if (new_token) *new_token = nullptr;
  token_set_last_error(50);  // ERROR_NOT_SUPPORTED
  return 0;
}

int TRT_GUEST_ABI trt_CreateProcessWithTokenW(void* token, u32 logon_flags,
                                              const u16* app, u16* cmdline,
                                              u32 flags, void* env,
                                              const u16* cur_dir,
                                              const void* startup,
                                              void* proc_info) {
  (void)token; (void)logon_flags; (void)app; (void)cmdline; (void)flags;
  (void)env; (void)cur_dir; (void)startup;
  if (proc_info) memset(proc_info, 0, 24);
  token_set_last_error(5);  // ERROR_ACCESS_DENIED (no child spawn on console)
  return 0;
}

u32 TRT_GUEST_ABI trt_RegSetKeySecurity(void* key, u32 sec_info, const void* sd) {
  (void)key; (void)sec_info; (void)sd;
  return 50u;  // ERROR_NOT_SUPPORTED (no security model on the registry)
}

int TRT_GUEST_ABI trt_InitiateSystemShutdownExW(const u16* machine,
                                                const u16* msg, u32 timeout,
                                                int force, int reboot,
                                                u32 reason) {
  (void)machine; (void)msg; (void)timeout; (void)force; (void)reboot;
  (void)reason;
  // Never reboots or shuts down the console: report the missing privilege.
  token_set_last_error(1314);  // ERROR_PRIVILEGE_NOT_HELD
  return 0;
}

u32 TRT_GUEST_ABI trt_RegDisablePredefinedCache(void) {
  return 0;  // ERROR_SUCCESS: no predefined cache exists, nothing to disable
}

// ---- Credential Manager (real, file-backed) ----
// CREDENTIAL (guest x64, 80 bytes): Flags(4) Type(4) TargetName(8)
// Comment(8) LastWritten(8) CredentialBlobSize(4) pad(4) CredentialBlob(8)
// Persist(4) AttributeCount(4) Attributes(8) TargetAlias(8) UserName(8).
// Stored in C:\credentials.dat next to the hive, one record per block:
//   CRED v1 / target=<utf8> / type=<n> / user=<utf8> / persist=<n> /
//   comment=<utf8> / blob=<hex> / ---  (backslash and newline are escaped)
} // extern "C" (pause: the credential helpers return std::string /
// std::vector / cred_rec, which cannot have C linkage)

namespace {
struct cred_rec {
  std::string target;   // UTF-8
  u32 type = 0;
  std::string user;     // UTF-8
  std::vector<u8> blob;
  u32 persist = 0;
  std::string comment;  // UTF-8
  u64 last_written = 0; // FILETIME
};
std::vector<cred_rec> g_creds;
bool g_creds_loaded = false;

std::string cred_escape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '\\') o += "\\\\";
    else if (c == '\n') o += "\\n";
    else o += c;
  }
  return o;
}

std::string cred_unescape(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      if (s[i + 1] == 'n') { o += '\n'; ++i; }
      else if (s[i + 1] == '\\') { o += '\\'; ++i; }
      else o += s[i];
    } else o += s[i];
  }
  return o;
}

std::string cred_hex(const std::vector<u8>& b) {
  static const char* kHex = "0123456789abcdef";
  std::string o;
  o.reserve(b.size() * 2);
  for (u8 c : b) { o += kHex[c >> 4]; o += kHex[c & 15]; }
  return o;
}

std::vector<u8> cred_unhex(const std::string& s) {
  std::vector<u8> o;
  auto val = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i + 1 < s.size(); i += 2) {
    int hi = val(s[i]), lo = val(s[i + 1]);
    if (hi < 0 || lo < 0) break;
    o.push_back((u8)((hi << 4) | lo));
  }
  return o;
}

u64 cred_now_filetime() {
  const u64 t = (u64)time(nullptr);
  return (t + 11644473600ull) * 10000000ull;
}

void cred_host_path(char* out, size_t cap) {
  static const u16 k_path[] = {'c', ':', '\\', 'c', 'r', 'e', 'd', 'e', 'n',
                               't', 'i', 'a', 'l', 's', '.', 'd', 'a', 't', 0};
  out[0] = 0;
  if (trt_vfs_resolve_utf16_rw(k_path, 0, out, cap) != 0) return;
}

void cred_load() {
  if (g_creds_loaded) return;
  g_creds_loaded = true;
  char host[1024];
  cred_host_path(host, sizeof(host));
  if (!host[0]) return;
  FILE* f = fopen(host, "rb");
  if (!f) return;
  char line[4096];
  cred_rec cur;
  bool in_rec = false;
  while (fgets(line, sizeof(line), f)) {
    std::string s = line;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (s == "CRED v1") { cur = cred_rec(); in_rec = true; continue; }
    if (s == "---") {
      if (in_rec && !cur.target.empty()) g_creds.push_back(cur);
      in_rec = false;
      continue;
    }
    if (!in_rec) continue;
    const size_t eq = s.find('=');
    if (eq == std::string::npos) continue;
    const std::string k = s.substr(0, eq);
    const std::string v = s.substr(eq + 1);
    if (k == "target") cur.target = cred_unescape(v);
    else if (k == "type") cur.type = (u32)strtoul(v.c_str(), nullptr, 10);
    else if (k == "user") cur.user = cred_unescape(v);
    else if (k == "persist") cur.persist = (u32)strtoul(v.c_str(), nullptr, 10);
    else if (k == "comment") cur.comment = cred_unescape(v);
    else if (k == "blob") cur.blob = cred_unhex(v);
  }
  fclose(f);
}

void cred_save() {
  char host[1024];
  cred_host_path(host, sizeof(host));
  if (!host[0]) return;
  FILE* f = fopen(host, "wb");
  if (!f) return;
  for (const cred_rec& r : g_creds) {
    fprintf(f, "CRED v1\ntarget=%s\ntype=%u\nuser=%s\npersist=%u\ncomment=%s\nblob=%s\n---\n",
            cred_escape(r.target).c_str(), r.type,
            cred_escape(r.user).c_str(), r.persist,
            cred_escape(r.comment).c_str(), cred_hex(r.blob).c_str());
  }
  fclose(f);
}

// Case-insensitive UTF-8 compare (ASCII-fold; target names are ASCII in
// practice, and this matches Windows' case-insensitive target lookup).
bool cred_target_eq(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char ca = a[i], cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca += 32;
    if (cb >= 'A' && cb <= 'Z') cb += 32;
    if (ca != cb) return false;
  }
  return true;
}

const cred_rec* cred_find(const std::string& target, u32 type) {
  cred_load();
  for (const cred_rec& r : g_creds) {
    if (cred_target_eq(r.target, target) && (type == 0 || r.type == type))
      return &r;
  }
  return nullptr;
}

void utf8_to_u16(const std::string& in, std::vector<u16>& out) {
  out.clear();
  for (size_t i = 0; i < in.size();) {
    u32 cp = (u8)in[i];
    size_t n = 1;
    if ((cp & 0xE0) == 0xC0) { cp &= 0x1F; n = 2; }
    else if ((cp & 0xF0) == 0xE0) { cp &= 0x0F; n = 3; }
    else if ((cp & 0xF8) == 0xF0) { cp &= 0x07; n = 4; }
    if (i + n > in.size()) break;
    for (size_t j = 1; j < n; ++j) cp = (cp << 6) | ((u8)in[i + j] & 0x3F);
    i += n;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out.push_back((u16)(0xD800 + (cp >> 10)));
      out.push_back((u16)(0xDC00 + (cp & 0x3FF)));
    } else {
      out.push_back((u16)cp);
    }
  }
  out.push_back(0);
}

// Build one backend-allocated block holding the CREDENTIAL struct plus its
// strings and blob, so a single LocalFree frees everything. `wide` selects
// UTF-16 (W) or ANSI (A) strings. Returns nullptr on allocation failure.
void* cred_build_block(const cred_rec& r, bool wide) {
  std::vector<u16> target_w, comment_w, user_w;
  std::string target_a, comment_a, user_a;
  size_t target_sz = 0, comment_sz = 0, user_sz = 0;
  if (wide) {
    utf8_to_u16(r.target, target_w);
    utf8_to_u16(r.comment, comment_w);
    utf8_to_u16(r.user, user_w);
    target_sz = target_w.size() * 2;
    comment_sz = comment_w.size() * 2;
    user_sz = user_w.size() * 2;
  } else {
    target_a = r.target;
    comment_a = r.comment;
    user_a = r.user;
    target_sz = target_a.size() + 1;
    comment_sz = comment_a.size() + 1;
    user_sz = user_a.size() + 1;
  }
  const size_t total = 80 + target_sz + comment_sz + r.blob.size() + user_sz;
  u8* blk = (u8*)(trt_runtime_backend() ? trt_runtime_backend()->alloc(total, 0)
                                       : malloc(total));
  if (!blk) return nullptr;
  memset(blk, 0, total);
  *(u32*)(blk + 0) = 0;        // Flags
  *(u32*)(blk + 4) = r.type;   // Type
  size_t off = 80;
  void* tp = blk + off;
  if (wide) memcpy(tp, target_w.data(), target_sz);
  else memcpy(tp, target_a.c_str(), target_sz);
  memcpy(blk + 8, &tp, 8);    // TargetName
  off += target_sz;
  void* cp = blk + off;
  if (wide) memcpy(cp, comment_w.data(), comment_sz);
  else memcpy(cp, comment_a.c_str(), comment_sz);
  memcpy(blk + 16, &cp, 8);   // Comment
  off += comment_sz;
  *(u64*)(blk + 24) = r.last_written;  // LastWritten
  *(u32*)(blk + 32) = (u32)r.blob.size();  // CredentialBlobSize
  void* bp = blk + off;
  if (!r.blob.empty()) memcpy(bp, r.blob.data(), r.blob.size());
  memcpy(blk + 40, &bp, 8);   // CredentialBlob
  off += r.blob.size();
  *(u32*)(blk + 48) = r.persist;  // Persist
  *(u32*)(blk + 52) = 0;      // AttributeCount
  // Attributes (56) and TargetAlias (64) stay NULL.
  void* up = blk + off;
  if (wide) memcpy(up, user_w.data(), user_sz);
  else memcpy(up, user_a.c_str(), user_sz);
  memcpy(blk + 72, &up, 8);   // UserName
  return blk;
}

std::string cred_target_from_w(const u16* target) {
  if (!target) return "";
  char utf8[1024];
  trt_utf16_to_utf8(target, utf8, sizeof(utf8));
  return utf8;
}

cred_rec cred_read_guest(const void* cred, bool wide) {
  // Parse a guest CREDENTIAL struct (80 bytes) into a record.
  cred_rec r;
  const u8* c = (const u8*)cred;
  r.type = *(const u32*)(c + 4);
  r.persist = *(const u32*)(c + 48);
  r.last_written = cred_now_filetime();
  const u32 blob_size = *(const u32*)(c + 32);
  const void* blob = nullptr;
  memcpy(&blob, c + 40, 8);
  if (blob && blob_size > 0 && blob_size <= 65536)
    r.blob.assign((const u8*)blob, (const u8*)blob + blob_size);
  const void* target = nullptr;
  memcpy(&target, c + 8, 8);
  const void* user = nullptr;
  memcpy(&user, c + 72, 8);
  const void* comment = nullptr;
  memcpy(&comment, c + 16, 8);
  if (wide) {
    r.target = cred_target_from_w((const u16*)target);
    r.user = cred_target_from_w((const u16*)user);
    r.comment = cred_target_from_w((const u16*)comment);
  } else {
    if (target) r.target = (const char*)target;
    if (user) r.user = (const char*)user;
    if (comment) r.comment = (const char*)comment;
  }
  return r;
}
}  // namespace

extern "C" {

// LocalFree frees the backend-allocated credential blocks.
void* TRT_STDCALL trt_LocalFree(void* p);

int TRT_GUEST_ABI trt_CredReadW(const u16* target, u32 type, u32 flags,
                                void** cred_out) {
  (void)flags;
  if (!target || !cred_out) { token_set_last_error(87); return 0; }
  *cred_out = nullptr;
  const cred_rec* r = cred_find(cred_target_from_w(target), type);
  if (!r) { token_set_last_error(1168); return 0; }  // ERROR_NOT_FOUND
  void* blk = cred_build_block(*r, true);
  if (!blk) { token_set_last_error(8); return 0; }
  *cred_out = blk;
  return 1;
}

int TRT_GUEST_ABI trt_CredReadA(const char* target, u32 type, u32 flags,
                                void** cred_out) {
  (void)flags;
  if (!target || !cred_out) { token_set_last_error(87); return 0; }
  *cred_out = nullptr;
  const cred_rec* r = cred_find(target, type);
  if (!r) { token_set_last_error(1168); return 0; }
  void* blk = cred_build_block(*r, false);
  if (!blk) { token_set_last_error(8); return 0; }
  *cred_out = blk;
  return 1;
}

int TRT_GUEST_ABI trt_CredWriteW(const void* cred, u32 flags) {
  (void)flags;
  if (!cred) { token_set_last_error(87); return 0; }
  cred_rec r = cred_read_guest(cred, true);
  if (r.target.empty()) { token_set_last_error(87); return 0; }
  cred_load();
  for (cred_rec& e : g_creds) {
    if (cred_target_eq(e.target, r.target) && e.type == r.type) {
      e = r;
      cred_save();
      return 1;
    }
  }
  g_creds.push_back(r);
  cred_save();
  return 1;
}

int TRT_GUEST_ABI trt_CredWriteA(const void* cred, u32 flags) {
  (void)flags;
  if (!cred) { token_set_last_error(87); return 0; }
  cred_rec r = cred_read_guest(cred, false);
  if (r.target.empty()) { token_set_last_error(87); return 0; }
  cred_load();
  for (cred_rec& e : g_creds) {
    if (cred_target_eq(e.target, r.target) && e.type == r.type) {
      e = r;
      cred_save();
      return 1;
    }
  }
  g_creds.push_back(r);
  cred_save();
  return 1;
}

int TRT_GUEST_ABI trt_CredDeleteW(const u16* target, u32 type, u32 flags) {
  (void)flags;
  if (!target) { token_set_last_error(87); return 0; }
  const std::string t = cred_target_from_w(target);
  cred_load();
  for (auto it = g_creds.begin(); it != g_creds.end(); ++it) {
    if (cred_target_eq(it->target, t) && (type == 0 || it->type == type)) {
      g_creds.erase(it);
      cred_save();
      return 1;
    }
  }
  token_set_last_error(1168);  // ERROR_NOT_FOUND
  return 0;
}

int TRT_GUEST_ABI trt_CredDeleteA(const char* target, u32 type, u32 flags) {
  (void)flags;
  if (!target) { token_set_last_error(87); return 0; }
  cred_load();
  for (auto it = g_creds.begin(); it != g_creds.end(); ++it) {
    if (cred_target_eq(it->target, target) && (type == 0 || it->type == type)) {
      g_creds.erase(it);
      cred_save();
      return 1;
    }
  }
  token_set_last_error(1168);
  return 0;
}

void TRT_GUEST_ABI trt_CredFree(void* cred) {
  if (cred) trt_LocalFree(cred);
}

int TRT_GUEST_ABI trt_CredEnumerateW(const u16* filter, u32 flags, u32* count,
                                     void*** creds_out) {
  (void)flags;
  if (!count || !creds_out) { token_set_last_error(87); return 0; }
  *count = 0;
  *creds_out = nullptr;
  const std::string f = filter ? cred_target_from_w(filter) : "";
  cred_load();
  std::vector<const cred_rec*> match;
  for (const cred_rec& r : g_creds) {
    if (f.empty() || r.target.rfind(f, 0) == 0) match.push_back(&r);
  }
  if (match.empty()) { token_set_last_error(1168); return 0; }
  // One block: pointer array + each credential block, single-free.
  size_t total = match.size() * 8;
  std::vector<size_t> sizes;
  for (const cred_rec* r : match) {
    std::vector<u16> tw, cw, uw;
    utf8_to_u16(r->target, tw);
    utf8_to_u16(r->comment, cw);
    utf8_to_u16(r->user, uw);
    size_t sz = 80 + tw.size() * 2 + cw.size() * 2 + r->blob.size() +
                uw.size() * 2;
    sizes.push_back(sz);
    total += sz;
  }
  u8* blk = (u8*)(trt_runtime_backend() ? trt_runtime_backend()->alloc(total, 0)
                                       : malloc(total));
  if (!blk) { token_set_last_error(8); return 0; }
  memset(blk, 0, total);
  size_t off = match.size() * 8;
  for (size_t i = 0; i < match.size(); ++i) {
    const cred_rec* r = match[i];
    std::vector<u16> tw, cw, uw;
    utf8_to_u16(r->target, tw);
    utf8_to_u16(r->comment, cw);
    utf8_to_u16(r->user, uw);
    u8* c = blk + off;
    *(u32*)(c + 4) = r->type;
    size_t o = 80;
    void* tp = c + o;
    memcpy(tp, tw.data(), tw.size() * 2);
    memcpy(c + 8, &tp, 8);
    o += tw.size() * 2;
    void* cp = c + o;
    memcpy(cp, cw.data(), cw.size() * 2);
    memcpy(c + 16, &cp, 8);
    o += cw.size() * 2;
    *(u64*)(c + 24) = r->last_written;
    *(u32*)(c + 32) = (u32)r->blob.size();
    void* bp = c + o;
    if (!r->blob.empty()) memcpy(bp, r->blob.data(), r->blob.size());
    memcpy(c + 40, &bp, 8);
    o += r->blob.size();
    *(u32*)(c + 48) = r->persist;
    void* up = c + o;
    memcpy(up, uw.data(), uw.size() * 2);
    memcpy(c + 72, &up, 8);
    memcpy(blk + i * 8, &c, 8);
    off += sizes[i];
  }
  *count = (u32)match.size();
  *creds_out = (void**)blk;
  return 1;
}

int TRT_GUEST_ABI trt_CredEnumerateA(const char* filter, u32 flags, u32* count,
                                     void*** creds_out) {
  (void)flags;
  if (!count || !creds_out) { token_set_last_error(87); return 0; }
  *count = 0;
  *creds_out = nullptr;
  const std::string f = filter ? filter : "";
  cred_load();
  std::vector<const cred_rec*> match;
  for (const cred_rec& r : g_creds) {
    if (f.empty() || r.target.rfind(f, 0) == 0) match.push_back(&r);
  }
  if (match.empty()) { token_set_last_error(1168); return 0; }
  size_t total = match.size() * 8;
  std::vector<size_t> sizes;
  for (const cred_rec* r : match) {
    size_t sz = 80 + r->target.size() + 1 + r->comment.size() + 1 +
                r->blob.size() + r->user.size() + 1;
    sizes.push_back(sz);
    total += sz;
  }
  u8* blk = (u8*)(trt_runtime_backend() ? trt_runtime_backend()->alloc(total, 0)
                                       : malloc(total));
  if (!blk) { token_set_last_error(8); return 0; }
  memset(blk, 0, total);
  size_t off = match.size() * 8;
  for (size_t i = 0; i < match.size(); ++i) {
    const cred_rec* r = match[i];
    u8* c = blk + off;
    *(u32*)(c + 4) = r->type;
    size_t o = 80;
    void* tp = c + o;
    memcpy(tp, r->target.c_str(), r->target.size() + 1);
    memcpy(c + 8, &tp, 8);
    o += r->target.size() + 1;
    void* cp = c + o;
    memcpy(cp, r->comment.c_str(), r->comment.size() + 1);
    memcpy(c + 16, &cp, 8);
    o += r->comment.size() + 1;
    *(u64*)(c + 24) = r->last_written;
    *(u32*)(c + 32) = (u32)r->blob.size();
    void* bp = c + o;
    if (!r->blob.empty()) memcpy(bp, r->blob.data(), r->blob.size());
    memcpy(c + 40, &bp, 8);
    o += r->blob.size();
    *(u32*)(c + 48) = r->persist;
    void* up = c + o;
    memcpy(up, r->user.c_str(), r->user.size() + 1);
    memcpy(c + 72, &up, 8);
    memcpy(blk + i * 8, &c, 8);
    off += sizes[i];
  }
  *count = (u32)match.size();
  *creds_out = (void**)blk;
  return 1;
}

int TRT_GUEST_ABI trt_CreateProcessWithLogonW(
    const u16* user, const u16* domain, const u16* password, u32 logon_flags,
    const u16* app, u16* cmdline, u32 flags, void* env, const u16* cur_dir,
    const void* startup, void* proc_info) {
  (void)user; (void)domain; (void)password; (void)logon_flags;
  (void)app; (void)cmdline; (void)flags; (void)env; (void)cur_dir; (void)startup;
  if (proc_info) memset(proc_info, 0, 24);
  token_set_last_error(5);  // ERROR_ACCESS_DENIED (AppContainer blocks child spawn)
  return 0;
}

int TRT_GUEST_ABI trt_AddConditionalAce(void* acl, u32 revision, u32 ace_flags,
                                        u8 ace_type, u32 access_mask, void* sid,
                                        const u16* condition, u32* ret_len) {
  (void)revision; (void)ace_flags; (void)ace_type; (void)access_mask; (void)condition;
  if (!acl || !sid || !trt_IsValidSid(sid)) {
    if (ret_len) *ret_len = 0;
    token_set_last_error(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  const u32 sid_len = trt_GetLengthSid(sid);
  const u32 acl_size = *(const u16*)((const u8*)acl + 2);
  const u32 ace_size = 8u + sid_len + 4u;
  if (ret_len) *ret_len = ace_size;
  if (acl_size < 8u + ace_size) {
    token_set_last_error(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  return 1;
}


// ============================================================================
// Wine POSIX-to-MSIX completion batch (advapi32 registry/SID/priv/ETW/crypto)
// ============================================================================

static int reg_copy_tree_recursive(reg_key* src, reg_key* dst, int depth) {
  if (!src || !dst || depth > 32) return REG_SUCCESS;
  for (reg_value* v = src->values; v; v = v->next) {
    set_value(dst, v->name, v->type, v->data, v->size);
  }
  std::vector<reg_key*> kids;
  for (reg_key* c = src->child; c; c = c->next_sibling) {
    if (c == dst) continue;
    kids.push_back(c);
  }
  for (reg_key* c : kids) {
    reg_key* dc = open_path(dst, c->name, true);
    if (!dc) return REG_ERROR_NOT_ENOUGH_MEMORY;
    const int rc = reg_copy_tree_recursive(c, dc, depth + 1);
    if (rc != REG_SUCCESS) return rc;
  }
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegSetKeyValueW(u64 hkey, const u16* subkey,
                                      const u16* value_name, u32 type,
                                      const void* data, u32 cbData) {
  if (subkey && subkey[0]) {
    void* sk = nullptr;
    const int rc = trt_RegCreateKeyExW(hkey, subkey, 0, nullptr, 0, 0, nullptr,
                                       &sk, nullptr);
    if (rc != REG_SUCCESS || !sk)
      return rc != REG_SUCCESS ? rc : REG_ERROR_INVALID_HANDLE;
    const u64 hk = (u64)(uintptr_t)sk;
    const int wrc = trt_RegSetValueExW(hk, value_name, 0, type,
                                       (const u8*)data, cbData);
    trt_RegCloseKey(hk);
    return wrc;
  }
  return trt_RegSetValueExW(hkey, value_name, 0, type, (const u8*)data, cbData);
}

int TRT_GUEST_ABI trt_RegSetKeyValueA(u64 hkey, const char* subkey,
                                      const char* value_name, u32 type,
                                      const void* data, u32 cbData) {
  if (subkey && subkey[0]) {
    void* sk = nullptr;
    const int rc = trt_RegCreateKeyExA(hkey, subkey, 0, nullptr, 0, 0, nullptr,
                                       &sk, nullptr);
    if (rc != REG_SUCCESS || !sk)
      return rc != REG_SUCCESS ? rc : REG_ERROR_INVALID_HANDLE;
    const u64 hk = (u64)(uintptr_t)sk;
    const int wrc = trt_RegSetValueExA(hk, value_name, 0, type,
                                       (const u8*)data, cbData);
    trt_RegCloseKey(hk);
    return wrc;
  }
  return trt_RegSetValueExA(hkey, value_name, 0, type, (const u8*)data, cbData);
}

int TRT_GUEST_ABI trt_RegDeleteKeyValueW(u64 hkey, const u16* subkey,
                                         const u16* value_name) {
  if (subkey && subkey[0]) {
    void* sk = nullptr;
    const int rc = trt_RegOpenKeyExW(hkey, subkey, 0, 0, &sk);
    if (rc != REG_SUCCESS || !sk)
      return rc != REG_SUCCESS ? rc : REG_ERROR_FILE_NOT_FOUND;
    const u64 hk = (u64)(uintptr_t)sk;
    const int drc = trt_RegDeleteValueW(hk, value_name);
    trt_RegCloseKey(hk);
    return drc;
  }
  return trt_RegDeleteValueW(hkey, value_name);
}

int TRT_GUEST_ABI trt_RegDeleteKeyValueA(u64 hkey, const char* subkey,
                                         const char* value_name) {
  if (subkey && subkey[0]) {
    void* sk = nullptr;
    const int rc = trt_RegOpenKeyExA(hkey, subkey, 0, 0, &sk);
    if (rc != REG_SUCCESS || !sk)
      return rc != REG_SUCCESS ? rc : REG_ERROR_FILE_NOT_FOUND;
    const u64 hk = (u64)(uintptr_t)sk;
    const int drc = trt_RegDeleteValueA(hk, value_name);
    trt_RegCloseKey(hk);
    return drc;
  }
  return trt_RegDeleteValueA(hkey, value_name);
}

int TRT_GUEST_ABI trt_RegCopyTreeW(u64 hkey_src, const u16* subkey,
                                   u64 hkey_dest) {
  load_hive();
  reg_key* src = key_for_handle(hkey_src);
  reg_key* dst = key_for_handle(hkey_dest);
  if (!src || !dst) return REG_ERROR_INVALID_HANDLE;
  if (subkey && subkey[0]) {
    char path[REG_MAX_PATH];
    reg_to_utf8(subkey, path, sizeof(path));
    src = open_guest_path(src, path, false, 0);
    if (!src) return REG_ERROR_FILE_NOT_FOUND;
  }
  if (src == dst) return REG_SUCCESS;
  const int rc = reg_copy_tree_recursive(src, dst, 0);
  if (rc == REG_SUCCESS) write_hive();
  return rc;
}

int TRT_GUEST_ABI trt_RegCopyTreeA(u64 hkey_src, const char* subkey,
                                   u64 hkey_dest) {
  u16 wsub[256];
  if (subkey) ascii_to_u16(subkey, wsub, 256);
  return trt_RegCopyTreeW(hkey_src, subkey ? wsub : nullptr, hkey_dest);
}

int TRT_GUEST_ABI trt_RegNotifyChangeKeyValue(u64 hkey, int watch_subtree,
                                              u32 notify_filter, void* hevent,
                                              int async) {
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  if (async && !hevent) return 87;  // ERROR_INVALID_PARAMETER
  if (!notify_filter || (notify_filter & ~0xFu)) return 87;
  int slot = -1;
  {
    std::lock_guard<std::mutex> guard(g_reg_watch_mu);
    for (int i = 0; i < 32; ++i) {
      if (!g_reg_watches[i].used) { slot = i; break; }
    }
    if (slot < 0) return REG_ERROR_NOT_ENOUGH_MEMORY;
    reg_watch& w = g_reg_watches[slot];
    w.used = true;
    w.key = key;
    w.subtree = watch_subtree != 0;
    w.filter = notify_filter;
    w.event = async ? hevent : nullptr;
    w.fired.store(false);
  }
  if (async) return REG_SUCCESS;  // event signals on first matching change
  // Synchronous form blocks until the change, as on Windows. Poll the
  // one-shot flag; the mutating thread sets it via reg_notify_change.
  while (!g_reg_watches[slot].fired.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegSetValueW(u64 hkey, const u16* subkey, u32 type,
                                   const u16* data, u32 cbData) {
  void* key = nullptr;
  const int rc = trt_RegCreateKeyExW(hkey, subkey, 0, nullptr, 0, 0, nullptr,
                                     &key, nullptr);
  if (rc != REG_SUCCESS || !key)
    return rc != REG_SUCCESS ? rc : REG_ERROR_INVALID_HANDLE;
  const u64 hk = (u64)(uintptr_t)key;
  static const u16 k_default[] = {'(', 'D', 'e', 'f', 'a', 'u', 'l', 't', ')', 0};
  u32 bytes = cbData;
  if ((type == TRT_REG_SZ || type == TRT_REG_EXPAND_SZ) && data && bytes == 0) {
    u32 n = 0;
    while (data[n]) ++n;
    bytes = (n + 1) * 2;
  }
  const int out_rc = trt_RegSetValueExW(hk, k_default, 0, type,
                                        (const u8*)data, bytes);
  trt_RegCloseKey(hk);
  return out_rc;
}

int TRT_GUEST_ABI trt_RegOpenKeyTransactedA(u64 hkey, const char* subkey,
                                            u32 options, u32 sam, void** out,
                                            void* tx, void* ext) {
  (void)tx; (void)ext;
  return trt_RegOpenKeyExA(hkey, subkey, options, sam, out);
}

int TRT_GUEST_ABI trt_RegDeleteKeyTransactedW(u64 hkey, const u16* subkey,
                                              u32 sam, u32 reserved, void* tx,
                                              void* ext) {
  (void)tx; (void)ext;
  return trt_RegDeleteKeyExW(hkey, subkey, sam, reserved);
}

int TRT_GUEST_ABI trt_RegDeleteKeyTransactedA(u64 hkey, const char* subkey,
                                              u32 sam, u32 reserved, void* tx,
                                              void* ext) {
  (void)tx; (void)ext;
  return trt_RegDeleteKeyExA(hkey, subkey, sam, reserved);
}

// VALENTW / VALENTA layout (x64):
//   +0  const u16*/char* ve_valuename (8)
//   +8  u32 ve_valuelen (4)
//   +12 u32 pad (4)
//   +16 uintptr_t ve_valueptr (8)
//   +24 u32 ve_type (4)
//   +28 u32 pad (4)  -> sizeof = 32
int TRT_GUEST_ABI trt_RegQueryMultipleValuesW(u64 hkey, void* val_list,
                                              u32 num_vals, u16* val_buf,
                                              u32* tot_size) {
  if (!tot_size || (num_vals > 0 && !val_list)) return 87;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  u8* entries = (u8*)val_list;
  u32 need = 0;
  for (u32 i = 0; i < num_vals; ++i) {
    const u16* vname_w = nullptr;
    memcpy(&vname_w, entries + i * 32, 8);
    char vname[REG_MAX_VALUE_NAME];
    reg_to_utf8(vname_w, vname, sizeof(vname));
    reg_value* v = find_value(key, vname);
    if (!v) return REG_ERROR_FILE_NOT_FOUND;
    need += v->size;
  }
  if (!val_buf || *tot_size < need) {
    *tot_size = need;
    return 234;  // ERROR_MORE_DATA
  }
  u8* out = (u8*)val_buf;
  u32 off = 0;
  for (u32 i = 0; i < num_vals; ++i) {
    const u16* vname_w = nullptr;
    memcpy(&vname_w, entries + i * 32, 8);
    char vname[REG_MAX_VALUE_NAME];
    reg_to_utf8(vname_w, vname, sizeof(vname));
    reg_value* v = find_value(key, vname);
    if (v->size > 0 && v->data) memcpy(out + off, v->data, v->size);
    const u32 vlen = v->size;
    const uintptr_t vptr = (uintptr_t)(out + off);
    const u32 vtype = v->type;
    memcpy(entries + i * 32 + 8, &vlen, 4);
    memcpy(entries + i * 32 + 16, &vptr, 8);
    memcpy(entries + i * 32 + 24, &vtype, 4);
    off += v->size;
  }
  *tot_size = off;
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegQueryMultipleValuesA(u64 hkey, void* val_list,
                                              u32 num_vals, char* val_buf,
                                              u32* tot_size) {
  if (!tot_size || (num_vals > 0 && !val_list)) return 87;
  load_hive();
  reg_key* key = key_for_handle(hkey);
  if (!key) return REG_ERROR_INVALID_HANDLE;
  u8* entries = (u8*)val_list;
  u32 need = 0;
  for (u32 i = 0; i < num_vals; ++i) {
    const char* vname = nullptr;
    memcpy(&vname, entries + i * 32, 8);
    u32 cb = 0;
    const int rc = trt_RegQueryValueExA(hkey, vname, nullptr, nullptr, nullptr, &cb);
    if (rc != REG_SUCCESS) return rc;
    need += cb;
  }
  if (!val_buf || *tot_size < need) {
    *tot_size = need;
    return 234;  // ERROR_MORE_DATA
  }
  u8* out = (u8*)val_buf;
  u32 off = 0;
  for (u32 i = 0; i < num_vals; ++i) {
    const char* vname = nullptr;
    memcpy(&vname, entries + i * 32, 8);
    u32 ty = 0;
    u32 cb = *tot_size - off;
    const int rc = trt_RegQueryValueExA(hkey, vname, nullptr, &ty, out + off, &cb);
    if (rc != REG_SUCCESS) return rc;
    const uintptr_t vptr = (uintptr_t)(out + off);
    memcpy(entries + i * 32 + 8, &cb, 4);
    memcpy(entries + i * 32 + 16, &vptr, 8);
    memcpy(entries + i * 32 + 24, &ty, 4);
    off += cb;
  }
  *tot_size = off;
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_RegLoadMUIStringW(u64 hkey, const u16* value,
                                        u16* out_buf, u32 cb_out, u32* pcb_data,
                                        u32 flags, const u16* directory) {
  (void)directory;
  if (!key_for_handle(hkey)) return REG_ERROR_INVALID_HANDLE;
  u32 ty = 0;
  u32 cb = 0;
  const int qrc = trt_RegQueryValueExW(hkey, value, nullptr, &ty, nullptr, &cb);
  if (qrc != REG_SUCCESS) return qrc;
  if (ty != TRT_REG_SZ && ty != TRT_REG_EXPAND_SZ) return 13;  // ERROR_INVALID_DATA
  if (pcb_data) *pcb_data = cb;
  if (!out_buf || cb_out < cb) {
    if ((flags & 1u) && out_buf && cb_out >= 2) {  // REG_MUI_STRING_TRUNCATE
      std::vector<u8> tmp(cb);
      u32 got = cb;
      if (trt_RegQueryValueExW(hkey, value, nullptr, &ty, tmp.data(), &got) == REG_SUCCESS) {
        const u32 copy_bytes = ((cb_out / 2) - 1) * 2;
        if (copy_bytes > 0) memcpy(out_buf, tmp.data(), copy_bytes);
        out_buf[(cb_out / 2) - 1] = 0;
      }
    }
    return 234;  // ERROR_MORE_DATA
  }
  u32 got = cb_out;
  const int rc = trt_RegQueryValueExW(hkey, value, nullptr, &ty, (u8*)out_buf, &got);
  if (rc == REG_SUCCESS && pcb_data) *pcb_data = got;
  return rc;
}

int TRT_GUEST_ABI trt_RegDisableReflectionKey(u64 hkey) {
  return key_for_handle(hkey) ? REG_SUCCESS : REG_ERROR_INVALID_HANDLE;
}

int TRT_GUEST_ABI trt_RegEnableReflectionKey(u64 hkey) {
  return key_for_handle(hkey) ? REG_SUCCESS : REG_ERROR_INVALID_HANDLE;
}

int TRT_GUEST_ABI trt_RegQueryReflectionKey(u64 hkey, int* disabled) {
  if (!key_for_handle(hkey)) return REG_ERROR_INVALID_HANDLE;
  if (!disabled) return 87;
  *disabled = 1;  // Reflection disabled on 64-bit MSIX virtual registry
  return REG_SUCCESS;
}

int TRT_GUEST_ABI trt_GetCurrentHwProfileW(void* info) {
  if (!info) { token_set_last_error(87); return 0; }
  memset(info, 0, 244);
  *(u32*)info = 0x1;  // DOCKINFO_UNDOCKED
  static const char k_guid[] = "{tiramisu-0000-0000-0000-xboxseries}";
  static const char k_name[] = "TiramisuXbox";
  u16* g = (u16*)((u8*)info + 4);
  for (size_t i = 0; k_guid[i]; ++i) g[i] = (u16)(u8)k_guid[i];
  u16* n = (u16*)((u8*)info + 4 + 39 * 2);
  for (size_t i = 0; k_name[i]; ++i) n[i] = (u16)(u8)k_name[i];
  return 1;
}

int TRT_GUEST_ABI trt_LookupPrivilegeNameW(const u16* sys, const void* luid,
                                           u16* name, u32* cch) {
  (void)sys;
  if (!luid || !cch) { token_set_last_error(87); return 0; }
  u32 lo = 0, hi = 0;
  memcpy(&lo, luid, 4);
  memcpy(&hi, (const u8*)luid + 4, 4);
  if (hi != 0) { token_set_last_error(1313); return 0; }
  const char* found = nullptr;
  for (const auto& p : k_priv_names) {
    if (p.luid == lo) { found = p.name; break; }
  }
  if (!found) { token_set_last_error(1313); return 0; }
  const u32 len = (u32)strlen(found);
  if (!name || *cch < len + 1) {
    *cch = len + 1;
    token_set_last_error(122);
    return 0;
  }
  for (u32 i = 0; i <= len; ++i) name[i] = (u16)(u8)found[i];
  *cch = len;
  return 1;
}

int TRT_GUEST_ABI trt_LookupPrivilegeNameA(const char* sys, const void* luid,
                                           char* name, u32* cch) {
  (void)sys;
  if (!luid || !cch) { token_set_last_error(87); return 0; }
  u32 lo = 0, hi = 0;
  memcpy(&lo, luid, 4);
  memcpy(&hi, (const u8*)luid + 4, 4);
  if (hi != 0) { token_set_last_error(1313); return 0; }
  const char* found = nullptr;
  for (const auto& p : k_priv_names) {
    if (p.luid == lo) { found = p.name; break; }
  }
  if (!found) { token_set_last_error(1313); return 0; }
  const u32 len = (u32)strlen(found);
  if (!name || *cch < len + 1) {
    *cch = len + 1;
    token_set_last_error(122);
    return 0;
  }
  memcpy(name, found, len + 1);
  *cch = len;
  return 1;
}

u32 TRT_GUEST_ABI trt_GetSidLengthRequired(u8 sub_auth_count) {
  return 8u + 4u * (u32)sub_auth_count;
}

int TRT_GUEST_ABI trt_EqualPrefixSid(const void* s1, const void* s2) {
  if (!trt_IsValidSid(s1) || !trt_IsValidSid(s2)) {
    token_set_last_error(1337);
    return 0;
  }
  const u8* a = (const u8*)s1;
  const u8* b = (const u8*)s2;
  if (a[0] != b[0] || a[1] != b[1]) return 0;
  if (memcmp(a + 2, b + 2, 6) != 0) return 0;
  if (a[1] <= 1) return 1;
  return memcmp(a + 8, b + 8, (size_t)(a[1] - 1) * 4) == 0 ? 1 : 0;
}

int TRT_GUEST_ABI trt_IsWellKnownSid(const void* sid, u32 well_known_type) {
  if (!trt_IsValidSid(sid)) return 0;
  u8 buf[68];
  u32 cb = sizeof(buf);
  if (!trt_CreateWellKnownSid(well_known_type, nullptr, buf, &cb)) return 0;
  return trt_EqualSid(sid, buf);
}

int TRT_GUEST_ABI trt_GetFileSecurityA(const char* file, u32 sec_info,
                                       void* sd_out, u32 len, u32* needed) {
  u16 wfile[260];
  if (file) ascii_to_u16(file, wfile, 260);
  return trt_GetFileSecurityW(file ? wfile : nullptr, sec_info, sd_out, len,
                              needed);
}

int TRT_GUEST_ABI trt_SetFileSecurityA(const char* file, u32 sec_info,
                                       const void* sd) {
  u16 wfile[260];
  if (file) ascii_to_u16(file, wfile, 260);
  return trt_SetFileSecurityW(file ? wfile : nullptr, sec_info, sd);
}

u32 TRT_GUEST_ABI trt_GetNamedSecurityInfoA(const char* name, u32 obj_type,
                                            u32 sec_info, void** owner,
                                            void** group, void** dacl,
                                            void** sacl, void** sd) {
  u16 wname[260];
  if (name) ascii_to_u16(name, wname, 260);
  return trt_GetNamedSecurityInfoW(name ? wname : nullptr, obj_type, sec_info,
                                   owner, group, dacl, sacl, sd);
}

u32 TRT_GUEST_ABI trt_SetNamedSecurityInfoA(const char* name, u32 obj_type,
                                            u32 sec_info, void* owner,
                                            void* group, void* dacl,
                                            void* sacl) {
  u16 wname[260];
  if (name) ascii_to_u16(name, wname, 260);
  return trt_SetNamedSecurityInfoW(name ? wname : nullptr, obj_type, sec_info,
                                   owner, group, dacl, sacl);
}

static u64 g_next_trace_reg = 0xE7100001ull;

u32 TRT_GUEST_ABI trt_RegisterTraceGuidsW(void* request_addr, void* request_ctx,
                                          const void* ctrl_guid, u32 guid_count,
                                          void* trace_guid_reg,
                                          const u16* mof_image,
                                          const u16* mof_res,
                                          u64* reg_handle) {
  (void)request_addr; (void)request_ctx; (void)ctrl_guid; (void)guid_count;
  (void)trace_guid_reg; (void)mof_image; (void)mof_res;
  if (!reg_handle) return 87;
  *reg_handle = g_next_trace_reg++;
  return 0;
}

u32 TRT_GUEST_ABI trt_RegisterTraceGuidsA(void* request_addr, void* request_ctx,
                                          const void* ctrl_guid, u32 guid_count,
                                          void* trace_guid_reg,
                                          const char* mof_image,
                                          const char* mof_res,
                                          u64* reg_handle) {
  (void)request_addr; (void)request_ctx; (void)ctrl_guid; (void)guid_count;
  (void)trace_guid_reg; (void)mof_image; (void)mof_res;
  if (!reg_handle) return 87;
  *reg_handle = g_next_trace_reg++;
  return 0;
}

u32 TRT_GUEST_ABI trt_UnregisterTraceGuids(u64 reg_handle) {
  (void)reg_handle;
  return 0;
}

u64 TRT_GUEST_ABI trt_GetTraceLoggerHandle(void* buf) {
  (void)buf;
  return 0;
}

u8 TRT_GUEST_ABI trt_GetTraceEnableLevel(u64 session_handle) {
  (void)session_handle;
  return 0;
}

u32 TRT_GUEST_ABI trt_GetTraceEnableFlags(u64 session_handle) {
  (void)session_handle;
  return 0;
}

// ---- run388: Wallpaper Engine named surface (ACL / ETW / Nt*Key) ----
// IsValidAcl: real structural walk of the guest ACL (revision, size,
// every ACE inside the declared size). ERROR_INVALID_ACL (1336) on any
// defect, exactly the code Windows reports for a malformed ACL.
int TRT_GUEST_ABI trt_IsValidAcl(const void* acl) {
  if (!acl) { token_set_last_error(1336); return 0; }
  const u8* a = (const u8*)acl;
  const u8 rev = a[0];
  const u16 size = *(const u16*)(a + 2);
  const u16 count = *(const u16*)(a + 4);
  if (rev < 1 || rev > 4 || size < 8) { token_set_last_error(1336); return 0; }
  u32 used = 8;
  for (u32 i = 0; i < count; ++i) {
    if (used + 4 > size) { token_set_last_error(1336); return 0; }
    const u16 ace_size = *(const u16*)(a + used + 2);
    if (ace_size < 4 || used + ace_size > size) {
      token_set_last_error(1336);
      return 0;
    }
    used += ace_size;
  }
  return 1;
}

// AddMandatoryAce: real append of a SYSTEM_MANDATORY_LABEL_ACE (0x11)
// through the same acl_add_ace the access ACEs use; the MandatoryPolicy
// dword sits where the access mask sits in an allowed ACE.
int TRT_GUEST_ABI trt_AddMandatoryAce(void* acl, u32 revision, u32 ace_flags,
                                      u32 mandatory_policy, const void* sid) {
  if (revision != 2 && revision != 4) {  // ACL_REVISION / ACL_REVISION_DS
    token_set_last_error(87);
    return 0;
  }
  if (!trt_IsValidAcl(acl)) return 0;
  return acl_add_ace(acl, 0x11, ace_flags, mandatory_policy, sid);
}

// ETW trace sessions: there is no ETW host on the console, so no session
// is ever created and no handle is ever handed back. Honest
// ERROR_NOT_SUPPORTED / INVALID_PROCESSTRACE_HANDLE, never a fake session
// that silently swallows events.
u32 TRT_GUEST_ABI trt_StartTraceW(u64* trace_handle, const u16* session_name,
                                  void* properties) {
  (void)session_name;
  if (!trace_handle || !properties) return 87;
  *trace_handle = 0;
  return 50;  // ERROR_NOT_SUPPORTED
}
u32 TRT_GUEST_ABI trt_ControlTraceW(u64 trace_handle, const u16* session_name,
                                    void* properties, u32 control_code) {
  (void)trace_handle; (void)session_name; (void)control_code;
  if (!properties) return 87;
  return 50;  // ERROR_NOT_SUPPORTED (no session exists to control)
}
u64 TRT_GUEST_ABI trt_OpenTraceW(void* logfile) {
  (void)logfile;
  token_set_last_error(50);  // ERROR_NOT_SUPPORTED
  return ~0ull;              // INVALID_PROCESSTRACE_HANDLE
}
u32 TRT_GUEST_ABI trt_ProcessTrace(u64* handle_array, u32 handle_count,
                                   void* start_time, void* end_time) {
  (void)start_time; (void)end_time;
  if (!handle_array || !handle_count) return 87;
  return 50;  // ERROR_NOT_SUPPORTED
}
u32 TRT_GUEST_ABI trt_CloseTrace(u64 trace_handle) {
  if (!trace_handle || trace_handle == ~0ull) return 87;
  return 4201;  // ERROR_WMI_INSTANCE_NOT_FOUND (no session was created)
}

// Nt*Key: the native registry surface, mapped onto the same private hive
// the Reg* bridge uses. \Registry\Machine -> HKLM, \Registry\User\<our
// SID> -> HKCU, \Registry\User\<other> -> HKU\<other>, a relative name
// resolves under the OBJECT_ATTRIBUTES RootDirectory key handle.
struct ntkey_unicode_str {
  u16 length;
  u16 max_length;
  u32 pad;
  const u16* buffer;
};
struct ntkey_object_attr {
  u32 length;
  u32 pad;
  void* root_directory;
  const ntkey_unicode_str* object_name;
  u32 attributes;
  u32 pad2;
  void* security_descriptor;
  void* security_qos;
};
constexpr u32 k_nt_success = 0;
constexpr u32 k_nt_invalid_handle = 0xC0000008u;
constexpr u32 k_nt_invalid_parameter = 0xC000000Du;
constexpr u32 k_nt_no_memory = 0xC0000017u;
constexpr u32 k_nt_access_denied = 0xC0000022u;
constexpr u32 k_nt_buffer_too_small = 0xC0000023u;
constexpr u32 k_nt_object_name_not_found = 0xC0000034u;
constexpr u32 k_nt_object_name_invalid = 0xC0000033u;
constexpr u32 k_nt_not_supported = 0xC00000BBu;
constexpr u32 k_nt_cannot_delete = 0xC0000121u;
constexpr u32 k_nt_buffer_overflow = 0x80000005u;

static bool ntkey_ieq_prefix(const char* path, const char* prefix,
                             const char** rest) {
  const size_t n = strlen(prefix);
  for (size_t i = 0; i < n; ++i) {
    char ca = path[i], cb = prefix[i];
    if (!ca) return false;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  if (path[n] && path[n] != '\\') return false;
  *rest = path[n] ? path + n + 1 : path + n;
  return true;
}

// Resolve an OBJECT_ATTRIBUTES to (base key, relative path). Returns an
// NTSTATUS; on success *base_out/*rel_out (into rel_buf) are set.
static u32 ntkey_resolve(const void* obj_attr, reg_key** base_out,
                         char* rel_buf, size_t rel_cap) {
  if (!obj_attr) return k_nt_invalid_parameter;
  const ntkey_object_attr* oa = (const ntkey_object_attr*)obj_attr;
  if (oa->security_descriptor) return k_nt_not_supported;
  const ntkey_unicode_str* us = oa->object_name;
  if (!us || !us->buffer || (us->length & 1u)) return k_nt_invalid_parameter;
  u16 wname[1024];
  const u32 chars = us->length / 2u;
  if (chars >= sizeof(wname) / sizeof(wname[0]))
    return k_nt_object_name_invalid;
  for (u32 i = 0; i < chars; ++i) {
    if (!us->buffer[i]) return k_nt_object_name_invalid;
    wname[i] = us->buffer[i];
  }
  wname[chars] = 0;
  char path[REG_MAX_PATH];
  reg_to_utf8(wname, path, sizeof(path));
  if (oa->root_directory) {
    reg_key* base = key_for_handle((u64)(uintptr_t)oa->root_directory);
    if (!base) return k_nt_invalid_handle;
    const char* rel = path[0] == '\\' ? path + 1 : path;
    snprintf(rel_buf, rel_cap, "%s", rel);
    *base_out = base;
    return k_nt_success;
  }
  const char* rest = nullptr;
  if (ntkey_ieq_prefix(path, "\\Registry\\Machine", &rest)) {
    snprintf(rel_buf, rel_cap, "%s", rest);
    *base_out = &g_roots[2];  // HKLM
    return k_nt_success;
  }
  if (ntkey_ieq_prefix(path, "\\Registry\\User", &rest)) {
    const char* sid_end = strchr(rest, '\\');
    char sid[128];
    const size_t sid_len = sid_end ? (size_t)(sid_end - rest) : strlen(rest);
    if (sid_len >= sizeof(sid)) return k_nt_object_name_invalid;
    memcpy(sid, rest, sid_len);
    sid[sid_len] = 0;
    if (!sid[0]) {
      rel_buf[0] = 0;
      *base_out = &g_roots[3];  // HKU
      return k_nt_success;
    }
    if (reg_ieq(sid, "S-1-5-88-1-1001") || reg_ieq(sid, ".DEFAULT")) {
      snprintf(rel_buf, rel_cap, "%s", sid_end ? sid_end + 1 : "");
      *base_out = &g_roots[1];  // HKCU (our player account)
      return k_nt_success;
    }
    snprintf(rel_buf, rel_cap, "%s", rest);
    *base_out = &g_roots[3];  // HKU\<sid>\...
    return k_nt_success;
  }
  return k_nt_object_name_not_found;
}

u32 TRT_GUEST_ABI trt_NtCreateKey(void** key_handle, u32 desired_access,
                                  const void* obj_attr, u32 title_index,
                                  const void* cls, u32 create_options,
                                  u32* disposition) {
  (void)title_index; (void)cls; (void)create_options;
  if (!key_handle) return k_nt_invalid_parameter;
  *key_handle = nullptr;
  load_hive();
  reg_key* base = nullptr;
  char rel[REG_MAX_PATH];
  const u32 st = ntkey_resolve(obj_attr, &base, rel, sizeof(rel));
  if (st) return st;
  reg_key* existing = rel[0] ? open_guest_path(base, rel, false,
                                               desired_access)
                             : base;
  reg_key* key = existing;
  if (!key) {
    key = open_guest_path(base, rel, true, desired_access);
    if (!key) return k_nt_access_denied;
    if (disposition) *disposition = 1;  // REG_CREATED_NEW_KEY
    g_hive_dirty = true;
  } else if (disposition) {
    *disposition = 2;  // REG_OPENED_EXISTING_KEY
  }
  const u64 handle = allocate_handle(key);
  if (!handle) return k_nt_no_memory;
  *key_handle = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
  write_hive();
  return k_nt_success;
}

u32 TRT_GUEST_ABI trt_NtOpenKeyEx(void** key_handle, u32 desired_access,
                                  const void* obj_attr, u32 open_options) {
  (void)open_options;
  if (!key_handle) return k_nt_invalid_parameter;
  *key_handle = nullptr;
  load_hive();
  reg_key* base = nullptr;
  char rel[REG_MAX_PATH];
  const u32 st = ntkey_resolve(obj_attr, &base, rel, sizeof(rel));
  if (st) return st;
  reg_key* key = rel[0] ? open_guest_path(base, rel, false, desired_access)
                        : base;
  if (!key) return k_nt_object_name_not_found;
  const u64 handle = allocate_handle(key);
  if (!handle) return k_nt_no_memory;
  *key_handle = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
  return k_nt_success;
}

u32 TRT_GUEST_ABI trt_NtDeleteKey(u64 key_handle) {
  load_hive();
  reg_key* key = key_for_handle(key_handle);
  if (!key) return k_nt_invalid_handle;
  if (key->is_root || key->child) return k_nt_cannot_delete;
  free_subtree(key);
  write_hive();
  return k_nt_success;
}

u32 TRT_GUEST_ABI trt_NtSetValueKey(u64 key_handle,
                                    const ntkey_unicode_str* value_name,
                                    u32 title_index, u32 type,
                                    const void* data, u32 data_size) {
  (void)title_index;
  load_hive();
  reg_key* key = key_for_handle(key_handle);
  if (!key) return k_nt_invalid_handle;
  if (!value_name || !value_name->buffer || (value_name->length & 1u))
    return k_nt_invalid_parameter;
  if (data_size > REG_MAX_VALUE_DATA) return k_nt_invalid_parameter;
  u16 wname[512];
  const u32 chars = value_name->length / 2u;
  if (chars >= sizeof(wname) / sizeof(wname[0]))
    return k_nt_object_name_invalid;
  for (u32 i = 0; i < chars; ++i) wname[i] = value_name->buffer[i];
  wname[chars] = 0;
  char vname[REG_MAX_VALUE_NAME];
  reg_to_utf8(wname, vname, sizeof(vname));
  if (!set_value(key, vname, type, data, data_size)) return k_nt_no_memory;
  write_hive();
  return k_nt_success;
}

u32 TRT_GUEST_ABI trt_NtQueryValueKey(u64 key_handle,
                                      const ntkey_unicode_str* value_name,
                                      u32 info_class, void* info,
                                      u32 length, u32* result_length) {
  load_hive();
  reg_key* key = key_for_handle(key_handle);
  if (!key) return k_nt_invalid_handle;
  if (!value_name || !value_name->buffer || (value_name->length & 1u))
    return k_nt_invalid_parameter;
  u16 wname[512];
  const u32 chars = value_name->length / 2u;
  if (chars >= sizeof(wname) / sizeof(wname[0]))
    return k_nt_object_name_invalid;
  for (u32 i = 0; i < chars; ++i) wname[i] = value_name->buffer[i];
  wname[chars] = 0;
  char vname[REG_MAX_VALUE_NAME];
  reg_to_utf8(wname, vname, sizeof(vname));
  reg_value* v = find_value(key, vname);
  if (!v) return k_nt_object_name_not_found;
  const u32 name_bytes = chars * 2u;
  u32 need = 0;
  if (info_class == 0) {        // KeyValueBasicInformation
    need = 12u + name_bytes;
  } else if (info_class == 1) { // KeyValueFullInformation
    need = 20u + name_bytes + v->size;
  } else if (info_class == 2 || info_class == 3) {  // Partial(/Align64)
    need = 12u + v->size;
  } else {
    return k_nt_invalid_parameter;
  }
  if (result_length) *result_length = need;
  if (!info || length < need)
    return info ? k_nt_buffer_overflow : k_nt_buffer_too_small;
  u8* p = (u8*)info;
  memset(p, 0, need);
  if (info_class == 0) {
    *(u32*)(p + 4) = v->type;
    *(u32*)(p + 8) = name_bytes;
    memcpy(p + 12, wname, name_bytes);
  } else if (info_class == 1) {
    *(u32*)(p + 4) = v->type;
    *(u32*)(p + 8) = 20u + name_bytes;  // DataOffset
    *(u32*)(p + 12) = v->size;          // DataLength
    *(u32*)(p + 16) = name_bytes;       // NameLength
    memcpy(p + 20, wname, name_bytes);
    if (v->size) memcpy(p + 20 + name_bytes, v->data, v->size);
  } else {
    *(u32*)(p + 4) = v->type;
    *(u32*)(p + 8) = v->size;  // DataLength
    if (v->size) memcpy(p + 12, v->data, v->size);
  }
  return k_nt_success;
}

int TRT_GUEST_ABI trt_CryptDuplicateHash(void* hHash, u32* reserved, u32 flags,
                                         void** phHash) {
  if (reserved || flags || !phHash) { token_set_last_error(87); return 0; }
  const u32 h = (u32)(uintptr_t)hHash;
  if ((h >> 16) != 0xC41Au || (h & 0xFFFFu) >= 32 ||
      !g_crypt_hashes[h & 0xFFFFu].used) {
    token_set_last_error(6);
    return 0;
  }
  for (u32 i = 0; i < 32; ++i) {
    if (!g_crypt_hashes[i].used) {
      g_crypt_hashes[i] = g_crypt_hashes[h & 0xFFFFu];
      *phHash = (void*)(uintptr_t)((0xC41Au << 16) | i);
      return 1;
    }
  }
  token_set_last_error(8);
  return 0;
}

int TRT_GUEST_ABI trt_CryptContextAddRef(void* hProv, u32* reserved, u32 flags) {
  if (reserved || flags) { token_set_last_error(87); return 0; }
  int idx = -1;
  if (!crypt_prov_valid(hProv, &idx)) {
    token_set_last_error(0x80090001u); return 0;  // NTE_BAD_UID
  }
  std::lock_guard<std::mutex> guard(g_crypt_prov_mu);
  ++g_crypt_provs[idx].refs;
  return 1;
}

static void rtl_mem_feistel(u8* buf, u32 len, bool encrypt) {
  static const u32 k_key[4] = {0x54495241u, 0x4D495355u, 0x58424F58u, 0x4D534958u};
  for (u32 off = 0; off + 8 <= len; off += 8) {
    u32 l = 0, r = 0;
    memcpy(&l, buf + off, 4);
    memcpy(&r, buf + off + 4, 4);
    if (encrypt) {
      for (int rd = 0; rd < 4; ++rd) {
        const u32 f = ((r << 5) ^ (r >> 3)) + (r ^ k_key[rd] ^ (off + (u32)rd));
        const u32 nl = r;
        const u32 nr = l ^ f;
        l = nl; r = nr;
      }
    } else {
      for (int rd = 3; rd >= 0; --rd) {
        const u32 f = ((l << 5) ^ (l >> 3)) + (l ^ k_key[rd] ^ (off + (u32)rd));
        const u32 nr = l;
        const u32 nl = r ^ f;
        l = nl; r = nr;
      }
    }
    memcpy(buf + off, &l, 4);
    memcpy(buf + off + 4, &r, 4);
  }
}

u32 TRT_GUEST_ABI trt_SystemFunction040(void* mem, u32 len, u32 flags) {
  (void)flags;
  if (!mem && len > 0) return 0xC000000Du;
  if ((len & 7u) != 0) return 0xC000000Du;
  if (len > 0) rtl_mem_feistel((u8*)mem, len, true);
  return 0;
}

u32 TRT_GUEST_ABI trt_SystemFunction041(void* mem, u32 len, u32 flags) {
  (void)flags;
  if (!mem && len > 0) return 0xC000000Du;
  if ((len & 7u) != 0) return 0xC000000Du;
  if (len > 0) rtl_mem_feistel((u8*)mem, len, false);
  return 0;
}


// IsTextUnicode (run 385, TLOU pattern named it os-fallback in 56 records):
// the documented heuristic tests, no invented certainty. lpiResult carries
// the IS_TEXT_UNICODE_* tests to run in and the ones that passed out;
// nullptr means run all. Statistics/signature tests only -- the same tests
// Wine's IsTextUnicode performs.
int TRT_STDCALL trt_IsTextUnicode(const void* buf, int size, int* result) {
  if (!buf || size <= 0) { trt_SetLastError(87); return 0; }
  const u8* b = (const u8*)buf;
  int tests = result ? *result : 0xFFFF;
  if (!tests) tests = 0xFFFF;
  int passed = 0;
  // Signature: BOM / reversed BOM.
  if (size >= 2 && b[0] == 0xFF && b[1] == 0xFE) passed |= 0x0001;
  if (size >= 2 && b[0] == 0xFE && b[1] == 0xFF) passed |= 0x0002;
  // Statistics over u16 units.
  const int units = size / 2;
  int hi_zero = 0, lo_zero = 0, controls = 0, printable = 0;
  for (int i = 0; i < units; ++i) {
    const u16 u = (u16)(b[2 * i] | (b[2 * i + 1] << 8));
    if ((u >> 8) == 0 && (u & 0xFF)) ++hi_zero;
    if ((u & 0xFF) == 0 && (u >> 8)) ++lo_zero;
    if (u < 0x20 && u != 9 && u != 10 && u != 13) ++controls;
    if (u >= 0x20 && u < 0x7F) ++printable;
  }
  if (units && hi_zero * 2 > units) passed |= 0x0004;   // ASCII16
  if (units && lo_zero * 2 > units) passed |= 0x0008;   // REVERSE_ASCII16
  if (units && controls == 0 && printable * 2 > units)
    passed |= 0x0010;  // STATISTICS: mostly printable u16 units
  passed &= tests;
  if (result) *result = passed;
  return passed ? 1 : 0;
}

int trt_bridge_register_registry(void) {
  static const trt_named_fn k_advapi32_fns[] = {
      {"RegOpenKeyExW", (void*)&trt_RegOpenKeyExW},
      {"RegOpenKeyExA", (void*)&trt_RegOpenKeyExA},
      {"RegCreateKeyExW", (void*)&trt_RegCreateKeyExW},
      {"RegCreateKeyTransactedW", (void*)&trt_RegCreateKeyTransactedW},
      {"RegOpenKeyTransactedW", (void*)&trt_RegOpenKeyTransactedW},
      {"RegCreateKeyW", (void*)&trt_RegCreateKeyW},
      {"RegOpenKeyW", (void*)&trt_RegOpenKeyW},
      {"RegOpenKeyA", (void*)&trt_RegOpenKeyA},
      {"RegQueryValueExW", (void*)&trt_RegQueryValueExW},
      {"RegQueryValueExA", (void*)&trt_RegQueryValueExA},
      {"RegQueryValueW", (void*)&trt_RegQueryValueW},
      {"RegQueryValueA", (void*)&trt_RegQueryValueA},
      {"RegSetValueExW", (void*)&trt_RegSetValueExW},
      {"RegSetValueExA", (void*)&trt_RegSetValueExA},
      {"RegDeleteValueW", (void*)&trt_RegDeleteValueW},
      {"RegDeleteValueA", (void*)&trt_RegDeleteValueA},
      {"RegQueryInfoKeyW", (void*)&trt_RegQueryInfoKeyW},
      {"RegCloseKey", (void*)&trt_RegCloseKey},
      {"CloseKey", (void*)&trt_RegCloseKey},  // run390 Thief import
      {"RegEnumKeyExW", (void*)&trt_RegEnumKeyExW},
      {"RegEnumKeyA", (void*)&trt_RegEnumKeyA},
      {"RegEnumKeyW", (void*)&trt_RegEnumKeyW},
      {"RegEnumValueW", (void*)&trt_RegEnumValueW},
      {"RegGetValueW", (void*)&trt_RegGetValueW},
      {"RegCreateKeyExA", (void*)&trt_RegCreateKeyExA},
      {"RegCreateKeyA", (void*)&trt_RegCreateKeyA},
      {"RegEnumKeyExA", (void*)&trt_RegEnumKeyExA},
      {"RegQueryInfoKeyA", (void*)&trt_RegQueryInfoKeyA},
      {"RegEnumValueA", (void*)&trt_RegEnumValueA},
      {"RegSetValueA", (void*)&trt_RegSetValueA},
      {"RegGetValueA", (void*)&trt_RegGetValueA},
      {"RegCreateKeyTransactedA", (void*)&trt_RegCreateKeyTransactedA},
      {"GetUserNameW", (void*)&trt_GetUserNameW},
      {"GetUserNameA", (void*)&trt_GetUserNameA},
      {"GetCurrentHwProfileA", (void*)&trt_GetCurrentHwProfileA},
      // the token/security half (the honest no-security-model surface)
      {"OpenProcessToken", (void*)&trt_OpenProcessToken},
      {"GetTokenInformation", (void*)&trt_GetTokenInformation},
      {"AdjustTokenPrivileges", (void*)&trt_AdjustTokenPrivileges},
      {"LookupPrivilegeValueW", (void*)&trt_LookupPrivilegeValueW},
      {"GetSidSubAuthority", (void*)&trt_GetSidSubAuthority},
      {"GetSidSubAuthorityCount", (void*)&trt_GetSidSubAuthorityCount},
      {"ConvertStringSecurityDescriptorToSecurityDescriptorW",
       (void*)&trt_ConvertStringSecurityDescriptorToSecurityDescriptorW},
      {"ConvertSidToStringSidW", (void*)&trt_ConvertSidToStringSidW},
      // Event log + security descriptor (Sekiro audit: no event log and
      // no security model on the console -- fail-visible stubs above)
      {"RegisterEventSourceW", (void*)&trt_RegisterEventSourceW},
      {"RegisterEventSourceA", (void*)&trt_RegisterEventSourceA},
      {"DeregisterEventSource", (void*)&trt_DeregisterEventSource},
      {"ReportEventW", (void*)&trt_ReportEventW},
      {"ReportEventA", (void*)&trt_ReportEventA},
      {"InitializeSecurityDescriptor", (void*)&trt_InitializeSecurityDescriptor},
      {"SetSecurityDescriptorDacl", (void*)&trt_SetSecurityDescriptorDacl},
      {"SetSecurityDescriptorSacl", (void*)&trt_SetSecurityDescriptorSacl},
      {"SetSecurityDescriptorOwner", (void*)&trt_SetSecurityDescriptorOwner},
      {"SetSecurityDescriptorGroup", (void*)&trt_SetSecurityDescriptorGroup},
      {"GetSecurityDescriptorDacl", (void*)&trt_GetSecurityDescriptorDacl},
      {"GetSecurityDescriptorSacl", (void*)&trt_GetSecurityDescriptorSacl},
      {"GetSecurityDescriptorOwner", (void*)&trt_GetSecurityDescriptorOwner},
      {"GetSecurityDescriptorGroup", (void*)&trt_GetSecurityDescriptorGroup},
      {"GetSecurityDescriptorLength", (void*)&trt_GetSecurityDescriptorLength},
      {"GetSecurityDescriptorControl", (void*)&trt_GetSecurityDescriptorControl},
      {"SetSecurityDescriptorControl", (void*)&trt_SetSecurityDescriptorControl},
      {"IsValidSecurityDescriptor", (void*)&trt_IsValidSecurityDescriptor},
      {"MakeSelfRelativeSD", (void*)&trt_MakeSelfRelativeSD},
      {"InitializeAcl", (void*)&trt_InitializeAcl},
      {"GetAclInformation", (void*)&trt_GetAclInformation},
      {"SetAclInformation", (void*)&trt_SetAclInformation},
      {"GetAce", (void*)&trt_GetAce},
      {"AddAccessAllowedAce", (void*)&trt_AddAccessAllowedAce},
      {"AddAccessDeniedAce", (void*)&trt_AddAccessDeniedAce},
      {"AddAccessAllowedAceEx", (void*)&trt_AddAccessAllowedAceEx},
      {"AddAccessDeniedAceEx", (void*)&trt_AddAccessDeniedAceEx},
      {"AddAuditAccessAce", (void*)&trt_AddAuditAccessAce},
      {"AddAuditAccessAceEx", (void*)&trt_AddAuditAccessAceEx},
      {"DeleteAce", (void*)&trt_DeleteAce},
      {"FindFirstFreeAce", (void*)&trt_FindFirstFreeAce},
      {"SetEntriesInAclA", (void*)&trt_SetEntriesInAclA},
      {"GetEffectiveRightsFromAclA", (void*)&trt_GetEffectiveRightsFromAclA},
      {"CreateWellKnownSid", (void*)&trt_CreateWellKnownSid},
      {"InitializeSid", (void*)&trt_InitializeSid},
      {"GetSidIdentifierAuthority", (void*)&trt_GetSidIdentifierAuthority},
      {"ConvertSidToStringSidA", (void*)&trt_ConvertSidToStringSidA},
      {"ConvertStringSidToSidW", (void*)&trt_ConvertStringSidToSidW},
      {"ConvertStringSidToSidA", (void*)&trt_ConvertStringSidToSidA},
      {"ConvertStringSecurityDescriptorToSecurityDescriptorA",
       (void*)&trt_ConvertStringSecurityDescriptorToSecurityDescriptorA},
      {"ConvertSecurityDescriptorToStringSecurityDescriptorW",
       (void*)&trt_ConvertSecurityDescriptorToStringSecurityDescriptorW},
      {"ConvertSecurityDescriptorToStringSecurityDescriptorA",
       (void*)&trt_ConvertSecurityDescriptorToStringSecurityDescriptorA},
      {"AccessCheck", (void*)&trt_AccessCheck},
      {"GetSecurityInfo", (void*)&trt_GetSecurityInfo},
      {"SetSecurityInfo", (void*)&trt_SetSecurityInfo},
      {"MapGenericMask", (void*)&trt_MapGenericMask},
      {"GetFileSecurityW", (void*)&trt_GetFileSecurityW},
      {"SetFileSecurityW", (void*)&trt_SetFileSecurityW},
      {"BuildTrusteeWithNameW", (void*)&trt_BuildTrusteeWithNameW},
      {"BuildTrusteeWithNameA", (void*)&trt_BuildTrusteeWithNameA},
      {"BuildTrusteeWithSidA", (void*)&trt_BuildTrusteeWithSidA},
      {"BuildExplicitAccessWithNameW",
       (void*)&trt_BuildExplicitAccessWithNameW},
      {"BuildExplicitAccessWithNameA",
       (void*)&trt_BuildExplicitAccessWithNameA},
      {"BuildSecurityDescriptorW", (void*)&trt_BuildSecurityDescriptorW},
      {"BuildSecurityDescriptorA", (void*)&trt_BuildSecurityDescriptorA},
      {"SetThreadToken", (void*)&trt_SetThreadToken},
      {"DuplicateTokenEx", (void*)&trt_DuplicateTokenEx},
      {"SetTokenInformation", (void*)&trt_SetTokenInformation},
      {"CreateProcessAsUserW", (void*)&trt_CreateProcessAsUserW},
      {"CreateRestrictedToken", (void*)&trt_CreateRestrictedToken},
      {"CreateProcessWithTokenW", (void*)&trt_CreateProcessWithTokenW},
      {"RegSetKeySecurity", (void*)&trt_RegSetKeySecurity},
      {"InitiateSystemShutdownExW", (void*)&trt_InitiateSystemShutdownExW},
      {"RegDisablePredefinedCache", (void*)&trt_RegDisablePredefinedCache},
      {"CredReadW", (void*)&trt_CredReadW},
      {"CredReadA", (void*)&trt_CredReadA},
      {"CredWriteW", (void*)&trt_CredWriteW},
      {"CredWriteA", (void*)&trt_CredWriteA},
      {"CredDeleteW", (void*)&trt_CredDeleteW},
      {"CredDeleteA", (void*)&trt_CredDeleteA},
      {"CredFree", (void*)&trt_CredFree},
      {"CredEnumerateW", (void*)&trt_CredEnumerateW},
      {"CredEnumerateA", (void*)&trt_CredEnumerateA},
      // CryptoAPI + RtlGenRandom
      {"CryptAcquireContextW", (void*)&trt_CryptAcquireContextW},
      {"CryptAcquireContextA", (void*)&trt_CryptAcquireContextA},
      {"CryptReleaseContext", (void*)&trt_CryptReleaseContext},
      {"CryptGenRandom", (void*)&trt_CryptGenRandom},
      {"CryptCreateHash", (void*)&trt_CryptCreateHash},
      {"CryptHashData", (void*)&trt_CryptHashData},
      {"CryptGetHashParam", (void*)&trt_CryptGetHashParam},
      {"CryptDestroyHash", (void*)&trt_CryptDestroyHash},
      {"CryptDecrypt", (void*)&trt_CryptDecrypt},
      {"CryptDestroyKey", (void*)&trt_CryptDestroyKey},
      {"CryptImportKey", (void*)&trt_CryptImportKey},
      {"CryptEncrypt", (void*)&trt_CryptEncrypt},
      {"CryptSetKeyParam", (void*)&trt_CryptSetKeyParam},
      {"CryptGetKeyParam", (void*)&trt_CryptGetKeyParam},
      {"CryptEnumProvidersW", (void*)&trt_CryptEnumProvidersW},
      {"CryptEnumProvidersA", (void*)&trt_CryptEnumProvidersA},
      {"CryptEnumProviderTypesW", (void*)&trt_CryptEnumProviderTypesW},
      {"CryptEnumProviderTypesA", (void*)&trt_CryptEnumProviderTypesA},
      {"CryptSignHashA", (void*)&trt_CryptSignHashW},
      {"CryptExportKey", (void*)&trt_CryptExportKey},
      {"CryptGetProvParam", (void*)&trt_CryptGetProvParam},
      {"CryptGetUserKey", (void*)&trt_CryptGetUserKey},
      {"CryptSetHashParam", (void*)&trt_CryptSetHashParam},
      {"CryptSignHashW", (void*)&trt_CryptSignHashW},
      {"CryptVerifySignatureA", (void*)&trt_CryptVerifySignatureA},
      {"CryptVerifySignatureW", (void*)&trt_CryptVerifySignatureW},
      {"SystemFunction036", (void*)&trt_SystemFunction036},
      // ETW & Dynamic TimeZone
      {"EventRegister", (void*)&reg_EventRegister},
      {"EventUnregister", (void*)&reg_EventUnregister},
      {"EventWrite", (void*)&reg_EventWrite},
      {"EventWriteEx", (void*)&reg_EventWriteEx},
      {"EventWriteTransfer", (void*)&reg_EventWriteTransfer},
      {"EventWriteString", (void*)&reg_EventWriteString},
      {"EventSetInformation", (void*)&reg_EventSetInformation},
      {"TraceMessage", (void*)&reg_TraceMessage},
      {"GetKernelObjectSecurity", (void*)&reg_GetKernelObjectSecurity},
      {"SetKernelObjectSecurity", (void*)&reg_SetKernelObjectSecurity},
      {"ImpersonateNamedPipeClient", (void*)&reg_ImpersonateNamedPipeClient},
      {"EventActivityIdControl", (void*)&reg_EventActivityIdControl},
      {"EnumDynamicTimeZoneInformation",
       (void*)&reg_EnumDynamicTimeZoneInformation},
      {"GetDynamicTimeZoneInformationEffectiveYears",
       (void*)&reg_GetDynamicTimeZoneInformationEffectiveYears},
      {"EnumerateTraceGuidsEx", (void*)&reg_EnumerateTraceGuidsEx},
      {"RegDeleteKeyExW", (void*)&trt_RegDeleteKeyExW},
      {"RegDeleteKeyExA", (void*)&trt_RegDeleteKeyExA},
      {"RegDeleteKeyW", (void*)&trt_RegDeleteKeyW},
      {"RegDeleteKeyA", (void*)&trt_RegDeleteKeyA},
      {"RegDeleteTreeW", (void*)&trt_RegDeleteTreeW},
      {"RegDeleteTreeA", (void*)&trt_RegDeleteTreeA},
      {"RegFlushKey", (void*)&trt_RegFlushKey},
      {"RegOpenCurrentUser", (void*)&trt_RegOpenCurrentUser},
      {"RegConnectRegistryW", (void*)&trt_RegConnectRegistryW},
      {"RegSaveKeyW", (void*)&trt_RegSaveKeyW},
      {"RegLoadKeyW", (void*)&trt_RegLoadKeyW},
      {"LookupPrivilegeValueA", (void*)&trt_LookupPrivilegeValueA},
      {"LsaNtStatusToWinError", (void*)&trt_LsaNtStatusToWinError},
      {"IsValidSid", (void*)&trt_IsValidSid},
      {"GetLengthSid", (void*)&trt_GetLengthSid},
      {"EqualSid", (void*)&trt_EqualSid},
      {"AllocateAndInitializeSid", (void*)&trt_AllocateAndInitializeSid},
      {"FreeSid", (void*)&trt_FreeSid},
      {"CheckTokenMembership", (void*)&trt_CheckTokenMembership},
      {"OpenThreadToken", (void*)&trt_OpenThreadToken},
      {"DuplicateToken", (void*)&trt_DuplicateToken},
      {"ImpersonateLoggedOnUser", (void*)&trt_ImpersonateLoggedOnUser},
      {"ImpersonateSelf", (void*)&trt_ImpersonateSelf},
      {"RevertToSelf", (void*)&trt_RevertToSelf},
      {"LookupAccountSidW", (void*)&trt_LookupAccountSidW},
      {"LookupAccountSidA", (void*)&trt_LookupAccountSidA},
      {"LookupAccountNameW", (void*)&trt_LookupAccountNameW},
      {"LookupAccountNameA", (void*)&trt_LookupAccountNameA},
      {"OpenEventLogW", (void*)&trt_OpenEventLogW},
      {"OpenEventLogA", (void*)&trt_OpenEventLogA},
      {"CloseEventLog", (void*)&trt_CloseEventLog},
      {"ReadEventLogW", (void*)&trt_ReadEventLogW},
      {"ReadEventLogA", (void*)&trt_ReadEventLogA},
      {"GetNumberOfEventLogRecords", (void*)&trt_GetNumberOfEventLogRecords},
      {"GetOldestEventLogRecord", (void*)&trt_GetOldestEventLogRecord},
      {"ClearEventLogW", (void*)&trt_ClearEventLogW},
      {"ClearEventLogA", (void*)&trt_ClearEventLogA},
      {"BackupEventLogW", (void*)&trt_BackupEventLogW},
      {"BackupEventLogA", (void*)&trt_BackupEventLogA},
      {"NotifyChangeEventLog", (void*)&trt_NotifyChangeEventLog},
      {"CopySid", (void*)&trt_CopySid},
      {"GetNamedSecurityInfoW", (void*)&trt_GetNamedSecurityInfoW},
      {"SetNamedSecurityInfoW", (void*)&trt_SetNamedSecurityInfoW},
      {"SetEntriesInAclW", (void*)&trt_SetEntriesInAclW},  // real (batch 2a)  // real (batch 2a)
      {"BuildTrusteeWithSidW", (void*)&trt_BuildTrusteeWithSidW},
      {"GetEffectiveRightsFromAclW", (void*)&trt_GetEffectiveRightsFromAclW},
      {"CreateProcessWithLogonW", (void*)&trt_CreateProcessWithLogonW},
      {"AddConditionalAce", (void*)&trt_AddConditionalAce},
      // Wine POSIX-to-MSIX completion batch (Lane 7)
      {"RegSetKeyValueW", (void*)&trt_RegSetKeyValueW},
      {"RegSetKeyValueA", (void*)&trt_RegSetKeyValueA},
      {"RegDeleteKeyValueW", (void*)&trt_RegDeleteKeyValueW},
      {"RegDeleteKeyValueA", (void*)&trt_RegDeleteKeyValueA},
      {"RegCopyTreeW", (void*)&trt_RegCopyTreeW},
      {"RegCopyTreeA", (void*)&trt_RegCopyTreeA},
      {"RegNotifyChangeKeyValue", (void*)&trt_RegNotifyChangeKeyValue},
      {"RegSetValueW", (void*)&trt_RegSetValueW},
      {"RegOpenKeyTransactedA", (void*)&trt_RegOpenKeyTransactedA},
      {"RegDeleteKeyTransactedW", (void*)&trt_RegDeleteKeyTransactedW},
      {"RegDeleteKeyTransactedA", (void*)&trt_RegDeleteKeyTransactedA},
      {"RegQueryMultipleValuesW", (void*)&trt_RegQueryMultipleValuesW},
      {"RegQueryMultipleValuesA", (void*)&trt_RegQueryMultipleValuesA},
      {"RegLoadMUIStringW", (void*)&trt_RegLoadMUIStringW},
      {"RegDisableReflectionKey", (void*)&trt_RegDisableReflectionKey},
      {"RegEnableReflectionKey", (void*)&trt_RegEnableReflectionKey},
      {"RegQueryReflectionKey", (void*)&trt_RegQueryReflectionKey},
      {"GetCurrentHwProfileW", (void*)&trt_GetCurrentHwProfileW},
      {"LookupPrivilegeNameW", (void*)&trt_LookupPrivilegeNameW},
      {"LookupPrivilegeNameA", (void*)&trt_LookupPrivilegeNameA},
      {"GetSidLengthRequired", (void*)&trt_GetSidLengthRequired},
      {"EqualPrefixSid", (void*)&trt_EqualPrefixSid},
      {"IsWellKnownSid", (void*)&trt_IsWellKnownSid},
      {"GetFileSecurityA", (void*)&trt_GetFileSecurityA},
      {"SetFileSecurityA", (void*)&trt_SetFileSecurityA},
      {"GetNamedSecurityInfoA", (void*)&trt_GetNamedSecurityInfoA},
      {"SetNamedSecurityInfoA", (void*)&trt_SetNamedSecurityInfoA},
      {"RegisterTraceGuidsW", (void*)&trt_RegisterTraceGuidsW},
      {"RegisterTraceGuidsA", (void*)&trt_RegisterTraceGuidsA},
      {"UnregisterTraceGuids", (void*)&trt_UnregisterTraceGuids},
      {"GetTraceLoggerHandle", (void*)&trt_GetTraceLoggerHandle},
      {"GetTraceEnableLevel", (void*)&trt_GetTraceEnableLevel},
      {"GetTraceEnableFlags", (void*)&trt_GetTraceEnableFlags},
      {"CryptDuplicateHash", (void*)&trt_CryptDuplicateHash},
      {"CryptContextAddRef", (void*)&trt_CryptContextAddRef},
      {"SystemFunction040", (void*)&trt_SystemFunction040},
      {"SystemFunction041", (void*)&trt_SystemFunction041},
      {"IsTextUnicode", (void*)&trt_IsTextUnicode},
      {"IsValidAcl", (void*)&trt_IsValidAcl},
      {"AddMandatoryAce", (void*)&trt_AddMandatoryAce},
      {"StartTraceW", (void*)&trt_StartTraceW},
      {"ControlTraceW", (void*)&trt_ControlTraceW},
      {"OpenTraceW", (void*)&trt_OpenTraceW},
      {"ProcessTrace", (void*)&trt_ProcessTrace},
      {"CloseTrace", (void*)&trt_CloseTrace},
  };
  const int n_adv = (int)(sizeof(k_advapi32_fns) / sizeof(k_advapi32_fns[0]));
  trt_module_register("advapi32.dll", TRT_ROUTE_BUILTIN, k_advapi32_fns, n_adv);
  trt_module_register("api-ms-win-core-registry-l1-1-0.dll", TRT_ROUTE_BUILTIN,
                      k_advapi32_fns, n_adv);
  trt_module_register("api-ms-win-core-registry-l1-1-1.dll", TRT_ROUTE_BUILTIN,
                      k_advapi32_fns, n_adv);
  trt_module_register("api-ms-win-core-registry-l2-1-0.dll", TRT_ROUTE_BUILTIN,
                      k_advapi32_fns, n_adv);

  // Nt*Key lives in ntdll but operates on this hive (run388).
  static const trt_named_fn k_ntkey_fns[] = {
      {"NtCreateKey", (void*)&trt_NtCreateKey},
      {"NtOpenKeyEx", (void*)&trt_NtOpenKeyEx},
      {"NtDeleteKey", (void*)&trt_NtDeleteKey},
      {"NtQueryValueKey", (void*)&trt_NtQueryValueKey},
      {"NtSetValueKey", (void*)&trt_NtSetValueKey},
  };
  trt_module_register("ntdll.dll", TRT_ROUTE_BUILTIN, k_ntkey_fns,
                      (int)(sizeof(k_ntkey_fns) / sizeof(k_ntkey_fns[0])));

  // authz.dll (ElyPrismLauncher / Qt QFileInfo NTFS permission checks)
  static std::mutex g_authz_mu;
  static std::unordered_set<uintptr_t> g_authz_rms;
  static std::unordered_set<uintptr_t> g_authz_ctxs;
  static std::atomic<uintptr_t> g_authz_next{0x41555400ULL};

  static auto authz_init_rm = [](u32 flags, void* cb_access, void* cb_comp,
                                 void* cb_free, const u16* rm_name,
                                 void** out_rm) TRT_GUEST_ABI -> i32 {
    (void)flags; (void)cb_access; (void)cb_comp; (void)cb_free; (void)rm_name;
    if (!out_rm) { trt_SetLastError(87u); return 0; }
    const uintptr_t h = g_authz_next.fetch_add(4u);
    {
      std::lock_guard<std::mutex> lk(g_authz_mu);
      g_authz_rms.insert(h);
    }
    *out_rm = reinterpret_cast<void*>(h);
    return 1;
  };
  static auto authz_free_rm = [](void* rm) TRT_GUEST_ABI -> i32 {
    if (!rm) { trt_SetLastError(6u); return 0; }
    std::lock_guard<std::mutex> lk(g_authz_mu);
    if (g_authz_rms.erase(reinterpret_cast<uintptr_t>(rm)) == 0) {
      trt_SetLastError(6u);
      return 0;
    }
    return 1;
  };
  static auto authz_init_ctx_sid = [](u32 flags, void* sid, void* rm,
                                      void* exp_time, u64 luid, void* dyn_args,
                                      void** out_ctx) TRT_GUEST_ABI -> i32 {
    (void)flags; (void)sid; (void)exp_time; (void)luid; (void)dyn_args;
    if (!rm || !out_ctx) { trt_SetLastError(87u); return 0; }
    {
      std::lock_guard<std::mutex> lk(g_authz_mu);
      if (g_authz_rms.find(reinterpret_cast<uintptr_t>(rm)) == g_authz_rms.end()) {
        trt_SetLastError(6u);
        return 0;
      }
      const uintptr_t h = g_authz_next.fetch_add(4u);
      g_authz_ctxs.insert(h);
      *out_ctx = reinterpret_cast<void*>(h);
    }
    return 1;
  };
  static auto authz_init_ctx_token = [](u32 flags, void* token, void* rm,
                                        void* exp_time, u64 luid, void* dyn_args,
                                        void** out_ctx) TRT_GUEST_ABI -> i32 {
    (void)token;
    return authz_init_ctx_sid(flags, nullptr, rm, exp_time, luid, dyn_args, out_ctx);
  };
  static auto authz_free_ctx = [](void* ctx) TRT_GUEST_ABI -> i32 {
    if (!ctx) { trt_SetLastError(6u); return 0; }
    std::lock_guard<std::mutex> lk(g_authz_mu);
    if (g_authz_ctxs.erase(reinterpret_cast<uintptr_t>(ctx)) == 0) {
      trt_SetLastError(6u);
      return 0;
    }
    return 1;
  };
  struct authz_access_request_t {
    u32 desired_access;
    void* principal_self_sid;
    void* object_type_list;
    u32 object_type_list_len;
    void* optional_args;
  };
  struct authz_access_reply_t {
    u32 result_list_len;
    u32* granted_access_mask;
    u32* sacl_eval_results;
    u32* error;
  };
  static auto authz_access_check = [](u32 flags, void* ctx,
                                      const authz_access_request_t* req,
                                      void* audit, void* sd, void* opt_sd,
                                      u32 opt_sd_count, authz_access_reply_t* reply,
                                      void** out_handle) TRT_GUEST_ABI -> i32 {
    (void)flags; (void)audit; (void)sd; (void)opt_sd; (void)opt_sd_count;
    if (!ctx || !req || !reply || reply->result_list_len == 0) {
      trt_SetLastError(87u);
      return 0;
    }
    {
      std::lock_guard<std::mutex> lk(g_authz_mu);
      if (g_authz_ctxs.find(reinterpret_cast<uintptr_t>(ctx)) == g_authz_ctxs.end()) {
        trt_SetLastError(6u);
        return 0;
      }
    }
    const u32 granted = (req->desired_access == 0x02000000u /*MAXIMUM_ALLOWED*/)
                            ? 0x001F01FFu /*FILE_ALL_ACCESS*/
                            : req->desired_access;
    for (u32 i = 0; i < reply->result_list_len; ++i) {
      if (reply->granted_access_mask) reply->granted_access_mask[i] = granted;
      if (reply->sacl_eval_results) reply->sacl_eval_results[i] = 0u;
      if (reply->error) reply->error[i] = 0u;
    }
    if (out_handle) *out_handle = nullptr;
    return 1;
  };
  static i32 (TRT_GUEST_ABI *const k_authz_init_rm)(u32, void*, void*, void*, const u16*, void**) = authz_init_rm;
  static i32 (TRT_GUEST_ABI *const k_authz_free_rm)(void*) = authz_free_rm;
  static i32 (TRT_GUEST_ABI *const k_authz_init_ctx_sid)(u32, void*, void*, void*, u64, void*, void**) = authz_init_ctx_sid;
  static i32 (TRT_GUEST_ABI *const k_authz_init_ctx_token)(u32, void*, void*, void*, u64, void*, void**) = authz_init_ctx_token;
  static i32 (TRT_GUEST_ABI *const k_authz_free_ctx)(void*) = authz_free_ctx;
  static i32 (TRT_GUEST_ABI *const k_authz_access_check)(u32, void*, const authz_access_request_t*, void*, void*, void*, u32, authz_access_reply_t*, void**) = authz_access_check;
  static const trt_named_fn k_authz_fns[] = {
      {"AuthzInitializeResourceManager", reinterpret_cast<void*>(k_authz_init_rm)},
      {"AuthzFreeResourceManager", reinterpret_cast<void*>(k_authz_free_rm)},
      {"AuthzInitializeContextFromSid", reinterpret_cast<void*>(k_authz_init_ctx_sid)},
      {"AuthzInitializeContextFromToken", reinterpret_cast<void*>(k_authz_init_ctx_token)},
      {"AuthzFreeContext", reinterpret_cast<void*>(k_authz_free_ctx)},
      {"AuthzAccessCheck", reinterpret_cast<void*>(k_authz_access_check)},
  };
  trt_module_register("authz.dll", TRT_ROUTE_BUILTIN, k_authz_fns,
                      (int)(sizeof(k_authz_fns) / sizeof(k_authz_fns[0])));
  return 0;
}

} // extern "C"
