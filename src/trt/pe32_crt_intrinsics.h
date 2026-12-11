// PE32 compiler-generated x87 calls. The PE64 export table cannot represent
// these calls, which have no C stack parameters or native host entry point.
// Wine dlls/msvcrt/math.c CREATE_FPU_FUNC1/2, commit 42c95e676ec8.
#pragma once

#include <cmath>
#include <cstring>

struct trt_ci_intrinsic {
    const char* name;
    double (*unary)(double);
    double (*binary)(double, double);
};

inline const trt_ci_intrinsic* trt_pe32_find_ci(const char* name) {
    if (!name || std::strncmp(name, "_CI", 3) != 0) return nullptr;
    static const trt_ci_intrinsic helpers[] = {
        {"_CIacos", std::acos, nullptr}, {"_CIasin", std::asin, nullptr},
        {"_CIatan", std::atan, nullptr}, {"_CIatan2", nullptr, std::atan2},
        {"_CIcos", std::cos, nullptr}, {"_CIcosh", std::cosh, nullptr},
        {"_CIexp", std::exp, nullptr}, {"_CIfmod", nullptr, std::fmod},
        {"_CIlog", std::log, nullptr}, {"_CIlog10", std::log10, nullptr},
        {"_CIpow", nullptr, std::pow}, {"_CIsin", std::sin, nullptr},
        {"_CIsinh", std::sinh, nullptr}, {"_CIsqrt", std::sqrt, nullptr},
        {"_CItan", std::tan, nullptr}, {"_CItanh", std::tanh, nullptr},
    };
    for (const auto& helper : helpers)
        if (std::strcmp(name, helper.name) == 0) return &helper;
    return nullptr;
}
