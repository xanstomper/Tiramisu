// MSVCR100 i386 thiscall exports, with stack words excluding ECX (this).
// Reference: Wine dlls/msvcr100/msvcr100.spec and dlls/msvcrt/cppexcept.h,
// commit 42c95e676ec8d00245af5839d39ba330dc6576d0.
#pragma once

#include <cstring>

enum class trt_vc10_exception_op {
    construct, borrow, copy, empty, destroy, what, assign, delete_virtual
};

struct trt_vc10_exception_method {
    const char* name;
    trt_vc10_exception_op op;
    int stack_words;
};

inline constexpr const char* trt_vc10_exception_what = "?what@exception@std@@UBEPBDXZ";
inline constexpr const char* trt_vc10_exception_delete = "??_Eexception@std@@UAEPAXI@Z";

inline const trt_vc10_exception_method* trt_pe32_find_vc10_exception(
    const char* name, bool include_vtable_target = false) {
    if (!name || name[0] != '?') return nullptr;
    using Op = trt_vc10_exception_op;
    static constexpr trt_vc10_exception_method methods[] = {
        {"??0exception@std@@QAE@ABQBD@Z", Op::construct, 1},
        {"??0exception@std@@QAE@ABQBDH@Z", Op::borrow, 2},
        {"??0exception@std@@QAE@ABV01@@Z", Op::copy, 1},
        {"??0exception@std@@QAE@XZ", Op::empty, 0},
        {"??1exception@std@@UAE@XZ", Op::destroy, 0},
        {trt_vc10_exception_what, Op::what, 0},
        {"??4exception@std@@QAEAAV01@ABV01@@Z", Op::assign, 1},
    };
    static constexpr trt_vc10_exception_method deleting_dtor = {
        trt_vc10_exception_delete, Op::delete_virtual, 1
    };
    for (const auto& method : methods)
        if (std::strcmp(name, method.name) == 0) return &method;
    if (include_vtable_target && std::strcmp(name, deleting_dtor.name) == 0)
        return &deleting_dtor;
    return nullptr;
}
