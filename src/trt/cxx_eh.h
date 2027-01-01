// tiramisu/src/trt/cxx_eh.h
// MSVC x64 C++ exception-handling tables (ehdata.h; Wine dlls/msvcrt/except.c)
// and the catch-finding entry point used by the real __CxxFrameHandler3/4
// personality (bridge_kernel32.cpp) and its regression test.
// All table RVAs are relative to the image base in the dispatcher context.
#ifndef TIRAMISU_CXX_EH_H
#define TIRAMISU_CXX_EH_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Classic x64 FuncInfo (the "cxx_function_descr"). The counts are NOT
// optional on x64: TryBlockMap and IPToStateMap have no sentinel entries,
// so the counts bound the arrays (LLVM WinException.cpp / MSVC ehdata.h).
// The same header precedes magic 0x19930520/21/22 on x64; __CxxFrameHandler4
// uses a separate compressed (FH4) encoding, not this struct.
typedef struct cxx_func_info {
  u32 magic;
  i32 max_state;         // also the unwind-map entry count
  u32 unwind_map;        // RVA -> cxx_unwind_entry[]
  u32 n_try_blocks;      // TryBlockMap count
  u32 try_map;           // RVA -> cxx_try_entry[]
  u32 n_ip_map_entries;  // IPToStateMap count
  u32 ip_map;            // RVA -> cxx_ip_entry[]
  i32 unwind_help;       // frame offset to unwind-help var
  u32 expect_list;       // RVA -> ESTypeList (0 when absent)
  u32 flags;             // EHFlags (1 = synchronous)
} cxx_func_info;

typedef struct cxx_unwind_entry {
  i32 to_state;
  u32 action;  // RVA -> destructor/finally, 0 = none
} cxx_unwind_entry;

typedef struct cxx_try_entry {
  i32 try_low;
  i32 try_high;
  i32 catch_high;
  i32 n_catches;
  u32 handlers;  // RVA -> cxx_catch_clause[]
} cxx_try_entry;

typedef struct cxx_catch_clause {
  u32 adjectives;  // 0x01 const, 0x02 volatile, 0x04 unnamed, 0x08 reference
  u32 type_rva;    // RVA -> _TypeDescriptor; 0 = catch(...)
  i32 disp_catch_obj;  // frame offset to the catch object
  u32 handler_rva;     // RVA -> catch funclet
  i32 parent_frame_offset;  // x64: offset in the parent frame (funclet link)
} cxx_catch_clause;

typedef struct cxx_ip_entry {
  u32 ip;  // RVA
  i32 state;
} cxx_ip_entry;

typedef struct cxx_throw_info {
  u32 attributes;
  u32 unwind_rva;
  u32 forward_compat_rva;
  u32 catchable_array_rva;  // RVA -> cxx_catchable_array
} cxx_throw_info;

typedef struct cxx_catchable_type {
  u32 properties;  // 0x01 const, 0x02 volatile
  u32 type_rva;    // RVA -> _TypeDescriptor
  i32 mdisp;
  i32 pdisp;
  i32 vdisp;
  i32 size_or_offset;
  u32 copy_fn_rva;  // RVA -> copy ctor, 0 = none
} cxx_catchable_type;

#define CXX_EH_MAGIC_EH3 0x19930520u
#define CXX_EH_MAGIC_EH4 0x19930522u
#define CXX_EH_CODE 0xE06D7363u
#define CXX_CATCH_CONST 0x01u
#define CXX_CATCH_VOLATILE 0x02u
#define CXX_CATCH_REFERENCE 0x08u

// Find the catch clause for `state` in `fi` that matches the thrown
// exception described by `throw_info` (ThrowInfo pointer, absolute) and
// `throw_image` (the throwing module's image base, 0 when unknown).
// `image_base` is the catching frame's image base (for RVA resolution).
// Returns 1 and fills `clause_out` / `catchable_out` on a match, else 0.
// Exposed for the regression test (tests/test_telemetry_fixes.cpp).
int trt_cxx_find_catch(const cxx_func_info* fi, u64 image_base, i32 state,
                       u64 throw_info, u64 throw_image,
                       cxx_catch_clause* clause_out,
                       cxx_catchable_type* catchable_out);

// State for the PC (RVA) from the IP-to-state map. `n_entries` is
// FuncInfo.n_ip_map_entries (the x64 map has no sentinel). Returns -1 when
// the PC is before the first entry (no try block active). Exposed for the test.
i32 trt_cxx_state_for_pc(u64 image_base, u32 ip_map_rva, u32 n_entries,
                         u32 pc_rva);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_CXX_EH_H
