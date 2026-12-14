#pragma once
#include <cstring>

// Only interpreter implementations are listed. These are never native
// function pointers. Counts are PE32 stack words, excluding ECX on thiscall,
// and excluding optional arguments on variadic calls. See the i686 CRT
// headers (stdlib.h, string.h, wchar.h, math.h, setjmp.h), x86_crt_fileio.inc
// and the exact decorated methods handled in x86_msvcp140.inc.
inline int trt_legacy_slots(const char* module, const char* name) {
    if (!module || !name) return -1;
    struct Entry { const char* symbol; int words; };
    const auto equal_ci=[](const char* a,const char* b,size_t n) {
        for (size_t i=0;i<n;i++) {
            char c=a[i];
            if (c>='A' && c<='Z') c+=32;
            if (c!=b[i]) return false;
        }
        return true;
    };
    const size_t len = std::strcspn(module, ".");
    if (module[len] && !equal_ci(module+len,".dll",5)) return -1;
    const auto is = [&](const char* dll) {
        return len == std::strlen(dll) && equal_ci(module,dll,len);
    };
    if (is("vcomp120")) {
        static constexpr Entry entries[] = {
            {"_vcomp_barrier",0}, {"_vcomp_enter_critsect",1},
            {"_vcomp_for_dynamic_init",5}, {"_vcomp_for_dynamic_next",2},
            {"_vcomp_for_static_end",0}, {"_vcomp_for_static_simple_init",6},
            {"_vcomp_fork",3}, {"_vcomp_leave_critsect",1}, {"omp_get_thread_num",0},
        };
        for (const auto& e : entries)
            if (std::strcmp(e.symbol,name)==0) return e.words;
    }
    if (is("msvcr100")) {
        static constexpr Entry entries[] = {
            {"??2@YAPAXI@Z", 1},
            {"??3@YAXPAX@Z", 1},
            {"??_V@YAXPAX@Z", 1},
            {"__RTDynamicCast", 5},
            {"__getmainargs", 5},
            {"_atoi64", 1},
            {"_copysign", 4},
            {"_except_handler3", 4},
            {"_gcvt", 4},
            {"_i64toa", 4},
            {"_isatty", 1},
            {"_ismbblead", 1},
            {"_itow", 3},
            {"_itow_s", 4},
            {"_localtime64", 1},
            {"_lseek", 3},
            {"_ltow", 3},
            {"_makepath_s", 5},
            {"_strupr", 1},
            {"_strupr_s", 2},
            {"_vswprintf_c_l", 5},
            {"_wcslwr_s", 2},
            {"_wcsupr_s", 2},
            {"_wputenv", 1},
            {"_write", 3},
            {"_wsplitpath", 5},
            {"_wtoi", 1},
            {"abs", 1},
            {"atoi", 1},
            {"cos", 2},
            {"getc", 1},
            {"iswspace", 1},
            {"ldexp", 3},
            {"longjmp", 2},
            {"memchr", 3},
            {"memcmp", 3},
            {"memmove", 3},
            {"modf", 3},
            {"printf", 1},
            {"qsort_s", 5},
            {"remove", 1},
            {"sin", 2},
            {"sprintf_s", 3},
            {"sscanf_s", 2},
            {"strcat", 2},
            {"strcpy", 2},
            {"strftime", 4},
            {"strlen", 1},
            {"strpbrk", 2},
            {"strtod", 2},
            {"toupper", 1},
            {"wcschr", 2},
            {"wcscpy_s", 3},
            {"wcsncmp", 3},
            {"wprintf", 1},
        };
        for (const auto& e : entries)
            if (std::strcmp(e.symbol, name) == 0) return e.words;
    }
    if (is("msvcr120")) {
        static constexpr Entry entries[] = {
            {"_CxxThrowException", 2},
            {"__crtTerminateProcess", 1},
            {"__CxxFrameHandler3", 4},
            {"__clean_type_info_names_internal", 1},
            {"__crtUnhandledException", 1},
            {"_crt_debugger_hook", 1},
            {"_except_handler4_common", 6},
            {"_except1", 8},
            {"_calloc_crt", 2},
            {"_initterm", 2},
            {"_initterm_e", 2},
            {"_isnan", 2},
            {"_itow", 3},
            {"_libm_sse2_acos_precise", 0},
            {"_libm_sse2_atan_precise", 0},
            {"_libm_sse2_cos_precise", 0},
            {"_libm_sse2_exp_precise", 0},
            {"_libm_sse2_log_precise", 0},
            {"_libm_sse2_pow_precise", 0},
            {"_libm_sse2_sin_precise", 0},
            {"_libm_sse2_sqrt_precise", 0},
            {"_lock", 1},
            {"_malloc_crt", 1},
            {"_onexit", 1},
            {"_purecall", 0},
            {"_ultow", 3},
            {"_unlock", 1},
            {"_vsnprintf", 4},
            {"_vsnwprintf", 4},
            {"_wcsicmp", 2},
            {"_wcsnicmp", 3},
            {"_wcsupr", 1},
            {"_wtoi", 1},
            {"_wtoll", 1},
            {"calloc", 2},
            {"free", 1},
            {"malloc", 1},
            {"memcpy", 3},
            {"memmove", 3},
            {"memset", 3},
            {"qsort", 4},
            {"realloc", 2},
            {"wcschr", 2},
            {"wcsncmp", 3},
            {"wcsncpy", 3},
            {"wcsstr", 2},
            {"wcstok", 2},
            {"wcstoul", 3},
        };
        for (const auto& e : entries)
            if (std::strcmp(e.symbol, name) == 0) return e.words;
    }
    if (is("vcruntime140")) {
        static constexpr Entry entries[] = {
            {"_except_handler4_common", 6},
            {"_setjmp3", 2},
        };
        for (const auto& e : entries)
            if (std::strcmp(e.symbol, name) == 0) return e.words;
    }
    if (is("msvcp100")) {
        static constexpr Entry entries[] = {
            {"?_Xlength_error@std@@YAXPBD@Z", 1},
            {"?_Xout_of_range@std@@YAXPBD@Z", 1},
        };
        for (const auto& e : entries)
            if (std::strcmp(e.symbol, name) == 0) return e.words;
    }
    if (is("msvcp140")) {
        static constexpr Entry entries[] = {
            // Full constructor names only. The hidden virtual-base flag
            // follows basic_streambuf*, with this in ECX.
            {"??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", 2},
            {"??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z", 2},
            {"??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ", 0},
            {"??1?$basic_ios@DU?$char_traits@D@std@@@std@@UAE@XZ", 0},
            {"??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UAE@XZ", 0},
            {"??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAE@XZ", 0},
            {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AA_K@Z", 1},
            {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@K@Z", 1},
            {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z", 1},
            {"?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE_N_N@Z", 1},
            {"?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEPADXZ", 0},
            {"?_Xout_of_range@std@@YAXPBD@Z", 1},
            {"?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@D@Z", 1},
            {"?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", 0},
            {"?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", 0},
            {"?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JXZ", 0},
            {"?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", 0},
            {"?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEDD@Z", 1},
            {"?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPAD_J@Z", 3},
            {"?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPBD_J@Z", 3},
        };
        for (const auto& e : entries)
            if (std::strcmp(e.symbol, name) == 0) return e.words;
    }
    return -1;
}
