#!/usr/bin/env python3
"""Generate the PE32 ABI table from Wine's DLL spec files.

The trap dispatcher in src/trt/x86_bridge.cpp has to pop the right number of
arguments for every __stdcall export a 32-bit guest imports.  When it has no
entry it guesses (4 args), which pops the guest's return address and jumps into
garbage - the failure that killed OpenTTD.  tests/test_conformance.cpp fails
whenever a registered BUILTIN symbol has no exact answer.

Hand-writing ~4k entries is not tractable, and guessing is not acceptable, so
this tool reads the calling convention and parameter list for each export from
Wine's spec files (the same lineage the conformance ratchet models) and emits
src/trt/gen/gen_abi_arity.inc.

Where a spec line is a bare `@ stub` (Wine never implemented the function,
so it never learned the signature), the same module's public header in Wine's
include/ directory still declares the real prototype, and the vendor
registries (Vulkan's vk.xml, GL's glext.h) declare every command exactly.
Those are consulted next, and Tiramisu's own bridge definition is the last
resort - it is the ABI the bridge actually reads.

Usage:
    tools/gen_abi_entries.py            # fetch missing specs, regenerate the include
    tools/gen_abi_entries.py --report   # only show how many gaps each source covers
    tools/gen_abi_entries.py --why      # per-gap list of what stopped a symbol

Specs, headers and registries are cached in ~/.cache/tiramisu (never
committed).
"""
from __future__ import annotations

import argparse
import os
import re
import sys
import urllib.request
import xml.etree.ElementTree as ET

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GAPS = os.path.join(ROOT, "tests", "abi-gaps.baseline")
OUT = os.path.join(ROOT, "src", "trt", "gen", "gen_abi_arity.inc")
CACHE = os.path.expanduser("~/.cache/tiramisu/wine-specs")
INCLUDE_CACHE = os.path.expanduser("~/.cache/tiramisu/wine-include")
VENDOR_CACHE = os.path.expanduser("~/.cache/tiramisu/vendor")
WINE_RAW = "https://raw.githubusercontent.com/wine-mirror/wine/{ref}"
SPEC_URL = WINE_RAW.format(ref="master") + "/dlls/{dll}/{name}.spec"
# Older Wine releases still carry the per-generation xinput specs (1_3, and
# the 9_1_0 layout) that master folded into xinput1_4; those are the only
# record of the ordinal an Xbox 360-era game imports.
OLD_SPEC_URL = WINE_RAW.format(ref="wine-6.0") + "/dlls/{dll}/{dll}.spec"
INCLUDE_URL = WINE_RAW.format(ref="master") + "/include/{file}"
VK_XML_URL = "https://raw.githubusercontent.com/KhronosGroup/Vulkan-Headers/main/registry/vk.xml"
GL_GLEXT = os.path.join(ROOT, "third_party", "gl4es", "include", "GL", "glext.h")

# Tiramisu module (lowercase, no extension) -> Wine spec dll directory.
# Several arch-suffixed DLLs (d3dx9_30..43, xinput1_1..1_4, ...) export the
# identical surface, so one spec answers for every variant in its family.
SPEC_FOR_MODULE = {
    "advapi32": "advapi32",
    "avicap32": "avicap32",
    "avifil32": "avifil32",
    "avrt": "avrt",
    "bcrypt": "bcrypt",
    "cfgmgr32": "cfgmgr32",
    "comctl32": "comctl32",
    "comdlg32": "comdlg32",
    "credui": "credui",
    "crypt32": "crypt32",
    "cryptui": "cryptui",
    "d3d8": "d3d8",
    "d3d9": "d3d9",
    "d3d10": "d3d10",
    "d3d10_1": "d3d10_1",
    "d3d10core": "d3d10core",
    "d3d11": "d3d11",
    # Tiramisu's own d3d9 surface lives in a module that Windows has no spec
    # for; it exports exactly what d3d9.dll does.
    "d3d9core": "d3d9",
    # Wine implements the D3DX runtime as d3dx9_36; every 9_30..9_43 build
    # exports the same 26 helpers, and likewise for 10/11.
    "d3dx9_30": "d3dx9_36",
    # Wine implements the D3DX runtime as d3dx9_36; every 9_24..9_43 build
    # exports the same 26 helpers, and likewise for 10/11.
    "d3dx9_24": "d3dx9_36",
    "d3dx9_25": "d3dx9_36",
    "d3dx9_26": "d3dx9_36",
    "d3dx9_27": "d3dx9_36",
    "d3dx9_28": "d3dx9_36",
    "d3dx9_29": "d3dx9_36",
    "d3dx9_30": "d3dx9_36",
    "d3dx9_31": "d3dx9_36",
    "d3dx9_32": "d3dx9_36",
    "d3dx9_33": "d3dx9_36",
    "d3dx9_34": "d3dx9_36",
    "d3dx9_35": "d3dx9_36",
    "d3dx9_36": "d3dx9_36",
    "d3dx9_37": "d3dx9_36",
    "d3dx9_38": "d3dx9_36",
    "d3dx9_39": "d3dx9_36",
    "d3dx9_40": "d3dx9_36",
    "d3dx9_41": "d3dx9_36",
    "d3dx9_42": "d3dx9_36",
    "d3dx9_43": "d3dx9_36",
    "d3dx10_33": "d3dx10_43",
    "d3dx10_34": "d3dx10_43",
    "d3dx10_35": "d3dx10_43",
    "d3dx10_36": "d3dx10_43",
    "d3dx10_37": "d3dx10_43",
    "d3dx10_38": "d3dx10_43",
    "d3dx10_39": "d3dx10_43",
    "d3dx10_43": "d3dx10_43",
    "d3dx11_43": "d3dx11_43",
    "d3dx11_47": "d3dx11_43",
    "dbgcore": "dbghelp",  # the crash dumper's exports live in dbghelp's spec
    "dbghelp": "dbghelp",
    "imagehlp": "dbghelp",  # imagehlp exports live in dbghelp's spec
    "odbc32": "odbc32",
    "ddraw": "ddraw",
    "dhcpcsvc": "dhcpcsvc",
    "dinput": "dinput",
    "dinput8": "dinput8",
    "dnsapi": "dnsapi",
    "dsound": "dsound",
    "dwmapi": "dwmapi",
    "dwrite": "dwrite",
    "dxcore": "dxcore",
    "dxgi": "dxgi",
    "dxva2": "dxva2",
    "faultrep": "faultrep",
    "gdi32": "gdi32",
    "gdiplus": "gdiplus",
    "gameinput": "gameinput",
    "hid": "hid",
    "imm32": "imm32",
    "iphlpapi": "iphlpapi",
    "ktmw32": "ktmw32",
    "mfplat": "mfplat",
    "mfreadwrite": "mfreadwrite",
    "msi": "msi",
    "mpr": "mpr",
    "mscoree": "mscoree",
    "msvcrt": "msvcrt",
    "msxml": "msxml3",
    "msxml3": "msxml3",
    "msxml6": "msxml6",
    "dmusic": "dmusic",
    "dmsynth": "dmsynth",
    "dmloader": "dmloader",
    "dmime": "dmime",
    "dmstyle": "dmstyle",
    "dmband": "dmband",
    "dmcompos": "dmcompos",
    "dmusic32": "dmusic32",
    "dmscript": "dmscript",
    # R11 net services: Wine specs exist for all four; hand
    # ARGENTRYs in x86_bridge.cpp answer arity until a regen
    # fetches the specs.
    "sensapi": "sensapi",
    "rasapi32": "rasapi32",
    "httpapi": "httpapi",
    "websocket": "websocket",
    "msvfw32": "msvfw32",
    "mswsock": "mswsock",
    "ncrypt": "ncrypt",
    "netapi32": "netapi32",
    "normaliz": "normaliz",
    "ntdll": "ntdll",
    "oleacc": "oleacc",
    "ole32": "ole32",
    "oledlg": "oledlg",
    "oleaut32": "oleaut32",
    "opengl32": "opengl32",
    "pdh": "pdh",
    "powrprof": "powrprof",
    "propsys": "propsys",
    "psapi": "psapi",
    # DirectShow slice 1 (R5): Wine specs exist for these; strmiids
    # has no spec (GUID data module, no exports). Hand ARGENTRYs in
    # x86_bridge.cpp answer arity until a regen fetches the specs.
    "quartz": "quartz",
    "devenum": "devenum",
    "qcap": "qcap",
    "qedit": "qedit",
    "amstream": "amstream",
    "msdmo": "msdmo",
    "secur32": "secur32",
    "setupapi": "setupapi",
    "shcore": "shcore",
    "shell32": "shell32",
    "shfolder": "shfolder",
    "shlwapi": "shlwapi",
    "sspicli": "secur32",  # sspicli forwards to secur32's surface
    "uiautomationcore": "uiautomationcore",
    "userenv": "userenv",
    "user32": "user32",
    "usp10": "usp10",
    "vulkan-1": "vulkan-1",
    "wer": "wer",
    "winhttp": "winhttp",
    "urlmon": "urlmon",
    "wininet": "wininet",
    "winmm": "winmm",
    # The spec and the gap baseline both squash the extension away, so the key
    # has to be the bare module name (norm_module strips everything after '.').
    "winspool": "winspool.drv",
    "wintrust": "wintrust",
    "wtsapi32": "wtsapi32",
    "x3daudio1_4": "x3daudio1_7",
    "x3daudio1_5": "x3daudio1_7",
    "x3daudio1_6": "x3daudio1_7",
    "x3daudio1_7": "x3daudio1_7",
    "xapofx1_1": "xapofx1_5",
    "xapofx1_2": "xapofx1_5",
    "xapofx1_3": "xapofx1_5",
    "xapofx1_4": "xapofx1_5",
    "xapofx1_5": "xapofx1_5",
    "xaudio2": "xaudio2_7",
    "xaudio2_0": "xaudio2_7",
    "xaudio2_1": "xaudio2_7",
    "xaudio2_2": "xaudio2_7",
    "xaudio2_3": "xaudio2_7",
    "xaudio2_4": "xaudio2_7",
    "xaudio2_5": "xaudio2_7",
    "xaudio2_6": "xaudio2_7",
    "xaudio2_7": "xaudio2_7",
    "xaudio2_8": "xaudio2_7",
    "xaudio2_9": "xaudio2_7",
    "xaudio2_9redist": "xaudio2_7",
    "xinput1_1": "xinput1_4",
    "xinput1_2": "xinput1_4",
    "xinput1_3": "xinput1_4",
    "xinput1_4": "xinput1_4",
    "xinput9_1_0": "xinput9_1_0",
    "xinputuap": "xinput1_4",
}

# Names Wine spells differently from the Microsoft export, or that only exist
# in the -arch=win32 line.  Nothing here needs a hint today; kept as the place
# to record an override when a spec rename needs one.
SYMBOL_ALIAS: dict[tuple[str, str], str] = {
    # Wine odbc32.spec stubs the A spellings; the unsuffixed export is
    # the ANSI function with the identical signature.
    ("odbc32", "SQLColAttributesA"): "SQLColAttributes",
    ("odbc32", "SQLConnectA"): "SQLConnect",
    ("odbc32", "SQLDescribeColA"): "SQLDescribeCol",
    ("odbc32", "SQLErrorA"): "SQLError",
    ("odbc32", "SQLExecDirectA"): "SQLExecDirect",
    ("odbc32", "SQLGetCursorNameA"): "SQLGetCursorName",
    ("odbc32", "SQLPrepareA"): "SQLPrepare",
    ("odbc32", "SQLSetCursorNameA"): "SQLSetCursorName",
    ("odbc32", "SQLColAttributeA"): "SQLColAttribute",
    ("odbc32", "SQLGetConnectAttrA"): "SQLGetConnectAttr",
    ("odbc32", "SQLGetDescFieldA"): "SQLGetDescField",
    ("odbc32", "SQLGetDescRecA"): "SQLGetDescRec",
    ("odbc32", "SQLGetDiagFieldA"): "SQLGetDiagField",
    ("odbc32", "SQLGetStmtAttrA"): "SQLGetStmtAttr",
    ("odbc32", "SQLSetConnectAttrA"): "SQLSetConnectAttr",
    ("odbc32", "SQLColumnsA"): "SQLColumns",
    ("odbc32", "SQLGetConnectOptionA"): "SQLGetConnectOption",
    ("odbc32", "SQLGetInfoA"): "SQLGetInfo",
    ("odbc32", "SQLGetTypeInfoA"): "SQLGetTypeInfo",
    ("odbc32", "SQLSetConnectOptionA"): "SQLSetConnectOption",
    ("odbc32", "SQLSpecialColumnsA"): "SQLSpecialColumns",
    ("odbc32", "SQLStatisticsA"): "SQLStatistics",
    ("odbc32", "SQLTablesA"): "SQLTables",
    ("odbc32", "SQLBrowseConnectA"): "SQLBrowseConnect",
    ("odbc32", "SQLColumnPrivilegesA"): "SQLColumnPrivileges",
    ("odbc32", "SQLForeignKeysA"): "SQLForeignKeys",
    ("odbc32", "SQLNativeSqlA"): "SQLNativeSql",
    ("odbc32", "SQLPrimaryKeysA"): "SQLPrimaryKeys",
    ("odbc32", "SQLProcedureColumnsA"): "SQLProcedureColumns",
    ("odbc32", "SQLProceduresA"): "SQLProcedures",
    ("odbc32", "SQLTablePrivilegesA"): "SQLTablePrivileges",
    ("odbc32", "SQLDriversA"): "SQLDrivers",
    ("odbc32", "SQLSetDescFieldA"): "SQLSetDescField",
    ("odbc32", "SQLSetStmtAttrA"): "SQLSetStmtAttr",
}

# Extra specs to consult when the module registers a neighbour's exports too
# (the d3dx10 runtimes ship the D3DX11 entry points as well).
SPEC_FALLBACK: dict[str, list[str]] = {
    "dinput8": ["dinput"],
    "d3dx10_33": ["d3dx11_43"],
    "d3dx10_34": ["d3dx11_43"],
    "d3dx10_35": ["d3dx11_43"],
    "d3dx10_36": ["d3dx11_43"],
    "d3dx10_37": ["d3dx11_43"],
    "d3dx10_38": ["d3dx11_43"],
    "d3dx10_39": ["d3dx11_43"],
    "d3dx10_43": ["d3dx11_43"],
    # XAudio2CreateWithVersionInfo only appeared in the 2.8/2.9 line; the
    # older runtimes export it too, with the same signature.
    "xaudio2": ["xaudio2_9"],
    "xaudio2_0": ["xaudio2_9"],
    "xaudio2_1": ["xaudio2_9"],
    "xaudio2_2": ["xaudio2_9"],
    "xaudio2_3": ["xaudio2_9"],
    "xaudio2_4": ["xaudio2_9"],
    "xaudio2_5": ["xaudio2_9"],
    "xaudio2_6": ["xaudio2_9"],
    "xaudio2_7": ["xaudio2_9"],
    "xaudio2_8": ["xaudio2_9"],
}

# Older Wine tags still describe the xinput generations master no longer ships,
# including the ordinal table.  Kept separate from SPEC_FALLBACK because a
# fallback spec's ordinals are meaningful too (#6 is XInputGetDSoundAudio-
# DeviceGuids in every pre-1_4 build).
OLD_SPEC_FALLBACK: dict[str, list[str]] = {
    "xinput1_1": ["xinput1_3"],
    "xinput1_2": ["xinput1_3"],
    "xinput1_3": ["xinput1_3"],
    "xinput1_4": ["xinput1_3"],
    "xinput9_1_0": ["xinput1_3"],
    "xinputuap": ["xinput1_3"],
}

# Forwarder modules the dispatcher rewrites before it searches the table
# (abi_module_alias() in src/trt/x86_bridge.cpp).  An entry written under the
# forwarder's own name is unreachable - the search only ever sees the
# canonical name - so every entry is stored under canonical(mod).
MODULE_ALIAS = {
    "kernelbase": "kernel32",
    "winmmbase": "winmm",
    "wsock32": "ws2_32",
    "dstoragecore": "dstorage",
    "sechost": "advapi32",
    "d3d12core": "d3d12",
    "shfolder": "shell32",
    "dbgcore": "dbghelp",
    "imagehlp": "dbghelp",
    "xaudio2_9redist": "xaudio2_9",
    "sspicli": "secur32",
}


def canonical(mod: str) -> str:
    return MODULE_ALIAS.get(mod, mod)


# Modules whose exports Wine only ever stubbed still have a real prototype in
# Wine's own public headers (the same declarations the SDK models).
HEADERS_FOR_MODULE: dict[str, list[str]] = {
    "credui": ["wincred"],
    "cryptui": ["cryptui"],
    "dbgcore": ["dbghelp"],
    "dbghelp": ["dbghelp"],
    "imagehlp": ["dbghelp"],
    "mswsock": ["mswsock", "winsock2"],
    "ntdll": ["evntprov", "errhandlingapi"],
    "ncrypt": ["ncrypt"],
    "powrprof": ["powrprof", "winbase"],
    "psapi": ["psapi"],
    "wer": ["werapi"],
    "winspool": ["winspool"],
    "dhcpcsvc": ["dhcpcsvc6", "dhcpcsdk"],
}

# Arch-suffixed runtimes share a header each.  Wine's d3dx9_36 spec never
# listed the D3DX math helpers, and d3dx11's spec only has the A/W spellings,
# but include/ declares all of them with the exact prototype.
HEADERS_FOR_PREFIX: dict[str, list[str]] = {
    "d3dx9_": ["d3dx9math", "d3dx9math.inl", "d3dx9tex"],
    "d3dx10_": ["d3dx10math", "d3dx10tex", "d3dx10async",
                "d3dx11tex", "d3dx11async"],
    "d3dx11_": ["d3dx10math", "d3dx10tex", "d3dx10async",
                "d3dx11tex", "d3dx11async"],
}


def headers_for(mod: str) -> list[str]:
    names = list(HEADERS_FOR_MODULE.get(mod, []))
    for prefix, extra in HEADERS_FOR_PREFIX.items():
        if mod.startswith(prefix):
            names += [h for h in extra if h not in names]
    return names

# Exports that no machine-readable source declares - Wine stubs them without a
# parameter list and its headers do not declare them.  Each is read off the
# published reference and pinned here with the page it came from, so the answer
# is auditable instead of guessed.  (module-independent: these names belong to
# one API each.)
PINNED: dict[str, tuple[str, int, int, str]] = {
    # run385: TLOU/Wallpaper named surface (Win32 headers, WINAPI stdcall;
    # mask = pointer-arg bits for the x86 trap dispatcher).
    "LocalLock": ("stdcall", 1, 0, "winbase.h LocalLock(HLOCAL)"),
    "LocalUnlock": ("stdcall", 1, 0, "winbase.h LocalUnlock(HLOCAL)"),
    "LocalFlags": ("stdcall", 1, 0, "winbase.h LocalFlags(HLOCAL)"),
    "LocalHandle": ("stdcall", 1, 0, "winbase.h LocalHandle(LPCVOID)"),
    "GetProfileIntW": ("stdcall", 3, 0x3, "winbase.h GetProfileIntW(LPCWSTR,LPCWSTR,INT)"),
    "GetThreadUILanguage": ("stdcall", 0, 0, "winnls.h GetThreadUILanguage(void)"),
    "SetThreadUILanguage": ("stdcall", 1, 0, "winnls.h SetThreadUILanguage(LANGID)"),
    "DiscardVirtualMemory": ("stdcall", 3, 0x1, "memoryapi.h DiscardVirtualMemory(PVOID,SIZE_T,ULONG)"),
    "IsTextUnicode": ("stdcall", 3, 0x5, "winbase.h IsTextUnicode(CONST VOID*,int,LPINT)"),
    "SetMapperFlags": ("stdcall", 2, 0, "wingdi.h SetMapperFlags(HDC,DWORD)"),
    "SetTextJustification": ("stdcall", 3, 0, "wingdi.h SetTextJustification(HDC,int,int)"),
    "SetColorAdjustment": ("stdcall", 2, 0x2, "wingdi.h SetColorAdjustment(HDC,CONST COLORADJUSTMENT*)"),
    "GetColorAdjustment": ("stdcall", 2, 0x2, "wingdi.h GetColorAdjustment(HDC,LPCOLORADJUSTMENT)"),
    "DrawFrameControl": ("stdcall", 4, 0x2, "winuser.h DrawFrameControl(HDC,LPRECT,UINT,UINT)"),
    "DrawStateA": ("stdcall", 10, 0x8, "winuser.h DrawStateA(HDC,HBRUSH,DRAWSTATEPROC,LPARAM,WPARAM,int,int,int,int,UINT)"),
    "DrawStateW": ("stdcall", 10, 0x8, "winuser.h DrawStateW(HDC,HBRUSH,DRAWSTATEPROC,LPARAM,WPARAM,int,int,int,int,UINT)"),
    "GrayStringA": ("stdcall", 9, 0x8, "winuser.h GrayStringA(HDC,HBRUSH,GRAYSTRINGPROC,LPARAM,int,int,int,int,int)"),
    "GrayStringW": ("stdcall", 9, 0x8, "winuser.h GrayStringW(HDC,HBRUSH,GRAYSTRINGPROC,LPARAM,int,int,int,int,int)"),
    "DuplicateIcon": ("stdcall", 2, 0, "winuser.h DuplicateIcon(HINSTANCE,HICON)"),
    "CryptVerifyMessageSignature": ("stdcall", 7, 0x75, "wincrypt.h CryptVerifyMessageSignature(PCRYPT_VERIFY_MESSAGE_PARA,DWORD,const BYTE*,DWORD,BYTE*,DWORD*,PCCERT_CONTEXT*)"),
    "CryptMsgGetParam": ("stdcall", 5, 0x18, "wincrypt.h CryptMsgGetParam(HCRYPTMSG,DWORD,DWORD,void*,DWORD*)"),
    "CryptGetMessageCertificates": ("stdcall", 5, 0x8, "wincrypt.h CryptGetMessageCertificates(DWORD,HCRYPTPROV,DWORD,const BYTE*,DWORD)"),
    "CM_Get_Device_ID_List_SizeA": ("stdcall", 3, 0x3, "cfgmgr32.h CM_Get_Device_ID_List_SizeA(PULONG,PCSTR,ULONG)"),
    "CM_Get_Device_ID_List_SizeW": ("stdcall", 3, 0x3, "cfgmgr32.h CM_Get_Device_ID_List_SizeW(PULONG,PCWSTR,ULONG)"),
    "CM_Get_Device_ID_ListA": ("stdcall", 4, 0x3, "cfgmgr32.h CM_Get_Device_ID_ListA(PCSTR,PZZSTR,ULONG,ULONG)"),
    "CM_Get_Device_ID_ListW": ("stdcall", 4, 0x3, "cfgmgr32.h CM_Get_Device_ID_ListW(PCWSTR,PZZWSTR,ULONG,ULONG)"),
    "SetupGetInfDriverStoreLocationA": ("stdcall", 6, 0x2F, "setupapi.h SetupGetInfDriverStoreLocationA(PCSTR,PSP_ALTPLATFORM_INFO,PCSTR,PSTR,DWORD,PDWORD)"),
    "SetupGetInfDriverStoreLocationW": ("stdcall", 6, 0x2F, "setupapi.h SetupGetInfDriverStoreLocationW(PCWSTR,PSP_ALTPLATFORM_INFO,PCWSTR,PWSTR,DWORD,PDWORD)"),
    # run82: ICU ustring (unicode/ustring.h, U_EXPORT2 = __cdecl on Windows)
    # + IMM32 context verbs (Windows SDK imm.h, WINAPI = __stdcall).
    "u_strlen": ("cdecl", 1, 0, "ICU unicode/ustring.h u_strlen(const UChar*)"),
    "u_strcpy": ("cdecl", 2, 0, "ICU unicode/ustring.h u_strcpy(UChar*, const UChar*)"),
    "u_strncpy": ("cdecl", 3, 0, "ICU unicode/ustring.h u_strncpy(UChar*, const UChar*, int32_t)"),
    "u_strcat": ("cdecl", 2, 0, "ICU unicode/ustring.h u_strcat(UChar*, const UChar*)"),
    "u_strcmp": ("cdecl", 2, 0, "ICU unicode/ustring.h u_strcmp(const UChar*, const UChar*)"),
    "u_strncmp": ("cdecl", 3, 0, "ICU unicode/ustring.h u_strncmp(const UChar*, const UChar*, int32_t)"),
    "u_strchr": ("cdecl", 2, 0, "ICU unicode/ustring.h u_strchr(const UChar*, UChar)"),
    "u_strrchr": ("cdecl", 2, 0, "ICU unicode/ustring.h u_strrchr(const UChar*, UChar)"),
    "u_strstr": ("cdecl", 2, 0, "ICU unicode/ustring.h u_strstr(const UChar*, const UChar*)"),
    "u_memcpy": ("cdecl", 3, 0, "ICU unicode/ustring.h u_memcpy(UChar*, const UChar*, int32_t)"),
    "u_memmove": ("cdecl", 3, 0, "ICU unicode/ustring.h u_memmove(UChar*, const UChar*, int32_t)"),
    "u_memset": ("cdecl", 3, 0, "ICU unicode/ustring.h u_memset(UChar*, UChar, int32_t)"),
    "u_memcmp": ("cdecl", 3, 0, "ICU unicode/ustring.h u_memcmp(const UChar*, const UChar*, int32_t)"),
    "u_memchr": ("cdecl", 3, 0, "ICU unicode/ustring.h u_memchr(const UChar*, UChar, int32_t)"),
    # run412: ICU calendar/enumeration (unicode/ucal.h, unicode/uenum.h,
    # U_EXPORT2 = __cdecl; slots = 32-bit stack dwords, double = 2 slots,
    # mask = pointer-arg slot bits).
    "ucal_open": ("cdecl", 5, 0x15, "ICU unicode/ucal.h ucal_open(const UChar*, int32_t, const char*, UCalendarType, UErrorCode*)"),
    "ucal_close": ("cdecl", 1, 0x1, "ICU unicode/ucal.h ucal_close(UCalendar*)"),
    "ucal_setMillis": ("cdecl", 4, 0x9, "ICU unicode/ucal.h ucal_setMillis(UCalendar*, UDate, UErrorCode*)"),
    "ucal_getMillis": ("cdecl", 2, 0x3, "ICU unicode/ucal.h ucal_getMillis(const UCalendar*, UErrorCode*)"),
    "ucal_get": ("cdecl", 3, 0x5, "ICU unicode/ucal.h ucal_get(const UCalendar*, UCalendarDateFields, UErrorCode*)"),
    "ucal_inDaylightTime": ("cdecl", 2, 0x3, "ICU unicode/ucal.h ucal_inDaylightTime(const UCalendar*, UErrorCode*)"),
    "ucal_getTimeZoneDisplayName": ("cdecl", 6, 0x2D, "ICU unicode/ucal.h ucal_getTimeZoneDisplayName(const UCalendar*, UCalendarDisplayNameType, const char*, UChar*, int32_t, UErrorCode*)"),
    "ucal_getTZDataVersion": ("cdecl", 1, 0x1, "ICU unicode/ucal.h ucal_getTZDataVersion(UErrorCode*)"),
    "ucal_getDefaultTimeZone": ("cdecl", 3, 0x5, "ICU unicode/ucal.h ucal_getDefaultTimeZone(UChar*, int32_t, UErrorCode*)"),
    "ucal_getCanonicalTimeZoneID": ("cdecl", 6, 0x35, "ICU unicode/ucal.h ucal_getCanonicalTimeZoneID(const UChar*, int32_t, UChar*, int32_t, UBool*, UErrorCode*)"),
    "ucal_getTimeZoneTransitionDate": ("cdecl", 4, 0xD, "ICU unicode/ucal.h ucal_getTimeZoneTransitionDate(const UCalendar*, UTimeZoneTransitionType, UBool*, UErrorCode*)"),
    "ucal_openTimeZoneIDEnumeration": ("cdecl", 4, 0xE, "ICU unicode/ucal.h ucal_openTimeZoneIDEnumeration(USystemTimeZoneType, const char*, const int32_t*, UErrorCode*)"),
    "uenum_close": ("cdecl", 1, 0x1, "ICU unicode/uenum.h uenum_close(UEnumeration*)"),
    "uenum_count": ("cdecl", 2, 0x3, "ICU unicode/uenum.h uenum_count(UEnumeration*, UErrorCode*)"),
    "uenum_unext": ("cdecl", 3, 0x7, "ICU unicode/uenum.h uenum_unext(UEnumeration*, int32_t*, UErrorCode*)"),
    "uenum_next": ("cdecl", 3, 0x7, "ICU unicode/uenum.h uenum_next(UEnumeration*, int32_t*, UErrorCode*)"),
    "uenum_reset": ("cdecl", 2, 0x3, "ICU unicode/uenum.h uenum_reset(UEnumeration*, UErrorCode*)"),
    # run412: qwave QoS (Windows SDK qos2.h, WINAPI = __stdcall) +
    # MFCreateMFByteStreamOnStream (mfapi.h, WINAPI = __stdcall).
    "QOSCreateHandle": ("stdcall", 2, 0x3, "Windows SDK qos2.h QOSCreateHandle(PQOS_VERSION, PHANDLE)"),
    "QOSAddSocketToFlow": ("stdcall", 6, 0x35, "Windows SDK qos2.h QOSAddSocketToFlow(HANDLE, SOCKET, PSOCKADDR, QOS_TRAFFIC_TYPE, DWORD, PQOS_FLOWID)"),
    "QOSRemoveSocketFromFlow": ("stdcall", 4, 0x1, "Windows SDK qos2.h QOSRemoveSocketFromFlow(HANDLE, SOCKET, QOS_FLOWID, DWORD)"),
    "QOSCloseHandle": ("stdcall", 1, 0x1, "Windows SDK qos2.h QOSCloseHandle(HANDLE)"),
    "QOSSetFlow": ("stdcall", 7, 0x51, "Windows SDK qos2.h QOSSetFlow(HANDLE, QOS_FLOWID, QOS_SET_FLOW, ULONG, PVOID, DWORD, LPOVERLAPPED)"),
    "QOSQueryFlow": ("stdcall", 7, 0x59, "Windows SDK qos2.h QOSQueryFlow(HANDLE, QOS_FLOWID, QOS_QUERY_FLOW, PULONG, PVOID, DWORD, LPOVERLAPPED)"),
    "MFCreateMFByteStreamOnStream": ("stdcall", 2, 0x3, "Windows SDK mfapi.h MFCreateMFByteStreamOnStream(IStream*, IMFByteStream**)"),
    # run413: Stick Fight / Megabonk / ilomilo named surface.
    "CryptVerifySignatureA": ("stdcall", 6, 0x2A, "Windows SDK wincrypt.h CryptVerifySignatureA(HCRYPTHASH, const BYTE*, DWORD, HCRYPTKEY, LPCSTR, DWORD)"),
    "CryptVerifySignatureW": ("stdcall", 6, 0x2A, "Windows SDK wincrypt.h CryptVerifySignatureW(HCRYPTHASH, const BYTE*, DWORD, HCRYPTKEY, LPCWSTR, DWORD)"),
    "OpenInputDesktop": ("stdcall", 3, 0, "Windows SDK winuser.h OpenInputDesktop(DWORD, BOOL, ACCESS_MASK)"),
    "StackWalkEx": ("stdcall", 10, 0x1F8, "Windows SDK dbghelp.h StackWalkEx(DWORD, HANDLE, HANDLE, LPSTACKFRAME_EX, PVOID, PREAD_PROCESS_MEMORY_ROUTINE64, PFUNCTION_TABLE_ACCESS_ROUTINE64, PGET_MODULE_BASE_ROUTINE64, PTRANSLATE_ADDRESS_ROUTINE64, DWORD)"),
    "__crtSetUnhandledExceptionFilter": ("cdecl", 1, 0x1, "MSVC CRT internal __crtSetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER)"),
    # run416: Spider-Man Remastered console font + SetupDi interface surface.
    "SetCurrentConsoleFontEx": ("stdcall", 3, 0x4, "Windows SDK wincon.h SetCurrentConsoleFontEx(HANDLE, BOOL, PCONSOLE_FONT_INFOEX)"),
    "GetCurrentConsoleFontEx": ("stdcall", 3, 0x4, "Windows SDK wincon.h GetCurrentConsoleFontEx(HANDLE, BOOL, PCONSOLE_FONT_INFOEX)"),
    "SetupDiOpenDeviceInterfaceW": ("stdcall", 4, 0xB, "Windows SDK setupapi.h SetupDiOpenDeviceInterfaceW(HDEVINFO, LPCWSTR, DWORD, PSP_DEVICE_INTERFACE_DATA)"),
    "SetupDiGetDeviceInterfacePropertyW": ("stdcall", 8, 0x5F, "Windows SDK setupapi.h SetupDiGetDeviceInterfacePropertyW(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, const DEVPROPKEY*, DEVPROPTYPE*, PBYTE, DWORD, PDWORD, DWORD)"),
    "ImmCreateContext": ("stdcall", 0, 0, "Windows SDK imm.h ImmCreateContext(void)"),
    "ConvertIpv4MaskToLength": ("stdcall", 2, 0, "Windows SDK netioapi.h NETIOAPI_API ConvertIpv4MaskToLength(ULONG Mask, PUCHAR MaskLength)"),
    "ImmDestroyContext": ("stdcall", 1, 0, "Windows SDK imm.h ImmDestroyContext(HIMC)"),
    "D3DX10CreateFontW": (
        "stdcall", 12, 0, "Microsoft DirectX SDK d3dx10core.h (device, font fields, face name, output)"),
    "D3DXMatrixScaling": (
        "stdcall", 4, 0, "Microsoft DirectX SDK d3dx10math.h (output, sx, sy, sz)"),
    "D3DXMatrixOrthoOffCenterLH": (
        "stdcall", 7, 0, "Microsoft DirectX SDK d3dx10math.h (output and six float bounds)"),
    "DirectXSetupGetVersion": (
        "stdcall", 2, 0, "Microsoft DirectX SDK dsetup.h (version, revision)"),
    "GdipCreateHBITMAPFromBitmap": (
        "stdcall", 3, 0, "Microsoft Windows SDK gdiplusflat.h (bitmap, HBITMAP output, background)"),
    "GdipGetGenericFontFamilySansSerif": (
        "stdcall", 1, 0, "Microsoft Windows SDK gdiplusflat.h (font family output)"),
    "GdipSetStringFormatLineAlign": (
        "stdcall", 2, 0, "Microsoft Windows SDK gdiplusflat.h (format, alignment)"),
    "GdipStringFormatGetGenericTypographic": (
        "stdcall", 1, 0, "Microsoft Windows SDK gdiplusflat.h (format output)"),
    "OleUIPromtUserA": (
        "cdecl", 2, 0, "Microsoft Windows SDK oledlg.h (varargs prompt dialog; the SDK misspelling of OleUIPromptUserA, exported by oledlg.dll)"),
    "OleUIPromtUserW": (
        "cdecl", 2, 0, "Microsoft Windows SDK oledlg.h (varargs prompt dialog; the SDK misspelling of OleUIPromptUserW, exported by oledlg.dll)"),
    "D3DX11CreateShaderResourceViewFromFileA": (
        "stdcall", 6, 0,
        "learn.microsoft.com/windows/win32/direct3d11/"
        "d3dx11createshaderresourceviewfromfile"),
    "D3DX11CreateShaderResourceViewFromFileW": (
        "stdcall", 6, 0,
        "learn.microsoft.com/windows/win32/direct3d11/"
        "d3dx11createshaderresourceviewfromfile"),
    "D3DX10CreateShaderResourceViewFromMemory": (
        "stdcall", 7, 0,
        "learn.microsoft.com/windows/win32/direct3d10/"
        "d3dx10createshaderresourceviewfrommemory"),
    "PowerCreateRequest": (
        "stdcall", 1, 0,
        "learn.microsoft.com/windows/win32/api/winbase/"
        "nf-winbase-powercreaterequest"),
    "PowerSetRequest": (
        "stdcall", 2, 0,
        "learn.microsoft.com/windows/win32/api/winbase/"
        "nf-winbase-powersetrequest"),
    "PowerClearRequest": (
        "stdcall", 2, 0,
        "learn.microsoft.com/windows/win32/api/winbase/"
        "nf-winbase-powerclearrequest"),
    # Wine's evntprov.h stops at EventWrite; these two are published under
    # evntprov.h too, and the 64-bit REGHANDLE/ULONG64 parameters make them
    # two slots each.
    "EventWriteEx": (
        "stdcall", 10, 5,
        "learn.microsoft.com/windows/win32/api/evntprov/"
        "nf-evntprov-eventwriteex"),
    "EventActivityIdControl": (
        "stdcall", 2, 0,
        "learn.microsoft.com/windows/win32/api/evntprov/"
        "nf-evntprov-eventactivityidcontrol"),
    "CryptUIDlgViewSignerInfoW": (
        "stdcall", 1, 0,
        "wine cryptui.spec: CryptUIDlgViewSignerInfoA(ptr) / cryptuiapi.h"),
    "CryptUIWizFreeDigitalSignContext": (
        "stdcall", 1, 0,
        "xwin SDK cryptuiapi.h:559 (PCCRYPTUI_WIZ_DIGITAL_SIGN_CONTEXT)"),
    "DhcpDeRegisterParamChange": (
        "stdcall", 3, 0,
        "xwin SDK DhcpCSdk.h:276 (Flags, Reserved, Event)"),
    "DhcpRegisterParamChange": (
        "stdcall", 7, 16,
        "xwin SDK DhcpCSdk.h:264 (Flags, Reserved, AdapterName, ClassId, DHCPCAPI_PARAMS_ARRAY[2 slots], Handle)"),
    "DhcpUndoRequestParams": (
        "stdcall", 4, 0,
        "xwin SDK DhcpCSdk.h:254 (Flags, Reserved, AdapterName, RequestIdStr)"),
    "XMVerifyCPUSupport": (
        "stdcall", 0, 0,
        "xwin SDK DirectXMath.h / bridge_sys_extras.cpp:2336 (void)"),
    "AVISendMessage": (
        "stdcall", 4, 0,
        "src/trt/bridge_mmedia.cpp:237 (void*, u32, u32, u32)"),
    "NCryptDeriveKey": (
        "stdcall", 7, 0,
        "xwin SDK ncrypt.h:1584 (hSharedSecret, pwszKDF, pParameterList, pbDerivedKey, cbDerivedKey, pcbResult, dwFlags)"),
    "NCryptEnumStorageProviders": (
        "stdcall", 3, 0,
        "xwin SDK ncrypt.h:803 (pdwProviderCount, ppProviderList, dwFlags)"),
    "NCryptKeyDerivation": (
        "stdcall", 6, 0,
        "xwin SDK ncrypt.h:1600 (hKey, pParameterList, pbDerivedKey, cbDerivedKey, pcbResult, dwFlags)"),
    "NCryptSecretAgreement": (
        "stdcall", 4, 0,
        "xwin SDK ncrypt.h:1573 (hPrivKey, hPubKey, phAgreedSecret, dwFlags)"),
    "PowerCloseRequest": (
        "stdcall", 1, 0,
        "src/trt/bridge_sys_extras.cpp:118 (void* handle)"),
    "SHGetKnownFolderPath": (
        "stdcall", 4, 0,
        "xwin SDK ShlObj_core.h:1046 (rfid, dwFlags, hToken, ppszPath)"),
    "XAudio2CreateWithVersionInfo": (
        "stdcall", 4, 0,
        "xwin SDK xaudio2.h:1270 (ppXAudio2, Flags, XAudio2Processor, ntddiVersion)"),
    "XInputGetStateEx": (
        "stdcall", 2, 0,
        "wine xinput1_3.spec ordinal 100 (dwUserIndex, pState)"),
}

# Module-scoped ordinal pins (ordinals are per-DLL, never global).
PINNED_MOD: dict[tuple[str, str], tuple[str, int, int, str]] = {
    # D3DX8 subset symbols absent from Wine's d3dx9_36 spec (arity from
    # d3dx8 headers; identical in d3dx9).
    **{
        (m, sym): ("stdcall", n, 0, "d3dx8 headers (shared d3dx9 subset)")
        for m in ("d3dx8_92", "d3dx8_81")
        for sym, n in (
            ("D3DXCreateMatrixStack", 2),
            ("D3DXCreateTextureFromFileExA", 14),
            ("D3DXGetShaderVersion", 1),
            ("D3DXMatrixOrthoOffCenterRH", 7),
            ("D3DXMatrixPerspectiveOffCenterRH", 7),
            ("D3DXMatrixPerspectiveRH", 5),
            ("D3DXPlaneNormalize", 2),
            ("D3DXPlaneTransform", 3),
            ("D3DXSaveTextureToFileInMemory", 4),
            ("D3DXSaveTextureToFileW", 4),
            ("D3DXVec3TransformCoord", 3),
            ("D3DXVec4Normalize", 2),
        )
    },
    ("ntdll", "VerSetConditionMask"): (
        "stdcall", 4, 1,
        "winnt.h VerSetConditionMask(ULONGLONG, DWORD, BYTE)"),
    ("kernel32", "ClearCommBreak"): (
        "stdcall", 1, 0, "winbase.h ClearCommBreak(HANDLE)"),
    ("kernel32", "SetCommBreak"): (
        "stdcall", 1, 0, "winbase.h SetCommBreak(HANDLE)"),
    ("comctl32", "#380"): (
        "stdcall", 1, 0,
        "src/trt/bridge_comctl.cpp:170 (#380 -> trt_InitCommonControlsEx(const void*))"),
    **{
        (m, "#100"): ("stdcall", 2, 0, "src/trt/bridge_xinput.cpp:218 (XInputGetStateEx)")
        for m in ("xinput1_1", "xinput1_2", "xinput1_3", "xinput1_4", "xinput9_1_0", "xinputuap")
    },
    **{
        (m, "#101"): ("stdcall", 3, 0, "src/trt/bridge_xinput.cpp:219 (XInputWaitForGuideButton)")
        for m in ("xinput1_1", "xinput1_2", "xinput1_3", "xinput1_4", "xinput9_1_0", "xinputuap")
    },
    **{
        (m, "#102"): ("stdcall", 1, 0, "src/trt/bridge_xinput.cpp:220 (XInputCancelGuideButtonWait)")
        for m in ("xinput1_1", "xinput1_2", "xinput1_3", "xinput1_4", "xinput9_1_0", "xinputuap")
    },
    **{
        (m, "#103"): ("stdcall", 1, 0, "src/trt/bridge_xinput.cpp:221 (XInputPowerOffController)")
        for m in ("xinput1_1", "xinput1_2", "xinput1_3", "xinput1_4", "xinput9_1_0", "xinputuap")
    },
    **{
        (m, "#1"): ("stdcall", 3, 0,
                    "xaudio2_9redist/xaudio2_9 ordinal 1 = XAudio2Create"
                    "(ppXAudio2, Flags, XAudio2Processor)")
        for m in ("xaudio2", "xaudio2_0", "xaudio2_1", "xaudio2_2",
                  "xaudio2_3", "xaudio2_4", "xaudio2_5", "xaudio2_6",
                  "xaudio2_7", "xaudio2_8", "xaudio2_9", "xaudio2_9redist")
    },
    # ODBC A-variant ordinals (Wine spec stubs them; arity is the
    # unsuffixed ANSI export's, from odbc32.spec).
    ("odbc32", "#206"): ("stdcall", 7, 0, "wine odbc32.spec SQLColAttributes"),
    ("odbc32", "#207"): ("stdcall", 7, 0, "wine odbc32.spec SQLConnect"),
    ("odbc32", "#208"): ("stdcall", 9, 0, "wine odbc32.spec SQLDescribeCol"),
    ("odbc32", "#210"): ("stdcall", 8, 0, "wine odbc32.spec SQLError"),
    ("odbc32", "#211"): ("stdcall", 3, 0, "wine odbc32.spec SQLExecDirect"),
    ("odbc32", "#217"): ("stdcall", 4, 0, "wine odbc32.spec SQLGetCursorName"),
    ("odbc32", "#219"): ("stdcall", 3, 0, "wine odbc32.spec SQLPrepare"),
    ("odbc32", "#221"): ("stdcall", 3, 0, "wine odbc32.spec SQLSetCursorName"),
    ("odbc32", "#227"): ("stdcall", 7, 0, "wine odbc32.spec SQLColAttribute"),
    ("odbc32", "#232"): ("stdcall", 5, 0, "wine odbc32.spec SQLGetConnectAttr"),
    ("odbc32", "#233"): ("stdcall", 6, 0, "wine odbc32.spec SQLGetDescField"),
    ("odbc32", "#234"): ("stdcall", 11, 0, "wine odbc32.spec SQLGetDescRec"),
    ("odbc32", "#235"): ("stdcall", 7, 0, "wine odbc32.spec SQLGetDiagField"),
    ("odbc32", "#238"): ("stdcall", 5, 0, "wine odbc32.spec SQLGetStmtAttr"),
    ("odbc32", "#239"): ("stdcall", 4, 0, "wine odbc32.spec SQLSetConnectAttr"),
    ("odbc32", "#240"): ("stdcall", 9, 0, "wine odbc32.spec SQLColumns"),
    ("odbc32", "#242"): ("stdcall", 3, 0, "wine odbc32.spec SQLGetConnectOption"),
    ("odbc32", "#245"): ("stdcall", 5, 0, "wine odbc32.spec SQLGetInfo"),
    ("odbc32", "#247"): ("stdcall", 2, 0, "wine odbc32.spec SQLGetTypeInfo"),
    ("odbc32", "#250"): ("stdcall", 3, 0, "wine odbc32.spec SQLSetConnectOption"),
    ("odbc32", "#252"): ("stdcall", 10, 0, "wine odbc32.spec SQLSpecialColumns"),
    ("odbc32", "#253"): ("stdcall", 9, 0, "wine odbc32.spec SQLStatistics"),
    ("odbc32", "#254"): ("stdcall", 9, 0, "wine odbc32.spec SQLTables"),
    ("odbc32", "#255"): ("stdcall", 6, 0, "wine odbc32.spec SQLBrowseConnect"),
    ("odbc32", "#256"): ("stdcall", 9, 0, "wine odbc32.spec SQLColumnPrivileges"),
    ("odbc32", "#260"): ("stdcall", 13, 0, "wine odbc32.spec SQLForeignKeys"),
    ("odbc32", "#262"): ("stdcall", 6, 0, "wine odbc32.spec SQLNativeSql"),
    ("odbc32", "#265"): ("stdcall", 7, 0, "wine odbc32.spec SQLPrimaryKeys"),
    ("odbc32", "#266"): ("stdcall", 9, 0, "wine odbc32.spec SQLProcedureColumns"),
    ("odbc32", "#267"): ("stdcall", 7, 0, "wine odbc32.spec SQLProcedures"),
    ("odbc32", "#270"): ("stdcall", 7, 0, "wine odbc32.spec SQLTablePrivileges"),
    ("odbc32", "#271"): ("stdcall", 8, 0, "wine odbc32.spec SQLDrivers"),
    ("odbc32", "#273"): ("stdcall", 5, 0, "wine odbc32.spec SQLSetDescField"),
    ("odbc32", "#276"): ("stdcall", 4, 0, "wine odbc32.spec SQLSetStmtAttr"),
    ("user32", "CreateIcon"): (
        "stdcall", 7, 0x60, "winuser.h CreateIcon(HINSTANCE,int,int,BYTE,BYTE,const BYTE*,const BYTE*)"),
    ("imagehlp", "ImageEnumerateCertificates"): (
        "stdcall", 5, 0, "imagehlp.h ImageEnumerateCertificates(HANDLE, WORD, PDWORD, PDWORD, DWORD)"),
    ("imagehlp", "ImageGetCertificateHeader"): (
        "stdcall", 3, 0, "imagehlp.h ImageGetCertificateHeader(HANDLE, DWORD, LPWIN_CERTIFICATE)"),
    ("imagehlp", "ImageGetCertificateData"): (
        "stdcall", 4, 0, "imagehlp.h ImageGetCertificateData(HANDLE, DWORD, LPWIN_CERTIFICATE, PDWORD)"),
    ("steamclient64", "CreateInterface"): (
        "cdecl", 1, 0, "src/trt/bridge_steam.h:133 (trt_SteamInternal_CreateInterface(version))"),
    ("steamclient64", "SteamClient"): (
        "cdecl", 0, 0, "src/trt/bridge_steam.h:134 (trt_SteamClient(void))"),
    ("steamclient64", "SteamClient"): (
        "cdecl", 0, 0, "src/trt/bridge_steam.h:134 (trt_SteamClient(void))"),
    ("rpcrt4", "UuidCreate"): (
        "stdcall", 1, 0,
        "src/trt/bridge_sys_extras.cpp (sysx_UuidCreate(void*))"),
    ("rpcrt4", "UuidToStringW"): (
        "stdcall", 2, 0,
        "src/trt/bridge_sys_extras.cpp (sysx_UuidToStringW(const void*, u16**))"),
}

# A parameter of one of these types occupies two 32-bit stack slots (or, for
# an aggregate, some whole number of them).  The dispatcher moves one 4-byte
# slot per parameter today, so a symbol with one of these stays visible in the
# gap baseline instead of being counted wrongly.
WIDE_TYPES = {
    "int64", "__int64", "unsigned int64", "double", "LONGLONG", "ULONGLONG",
    "DWORD64", "UINT64", "INT64", "PVOID64", "LONG64", "ULONG64",
    "REGHANDLE",
    "LARGE_INTEGER", "ULARGE_INTEGER", "POINT", "POINTL", "SIZE", "RECT",
    "GUID", "VARIANT", "D3DXVECTOR2", "D3DXVECTOR3", "D3DXVECTOR4",
    "D3DXMATRIX", "D3DXQUATERNION", "D3DXPLANE", "uint64_t", "int64_t",
    "uintptr_t", "VkDeviceSize", "VkDeviceAddress",
}

# Register-derived counts (Vulkan/GL) accept wide values as long as the
# parameter is a pointer; only a parameter passed *by value* changes the slot
# arithmetic.
VK_WIDE_PARAM_TYPES = {"uint64_t", "int64_t", "VkDeviceSize", "VkDeviceAddress"}

# Vulkan promotes extensions into core under a vendor suffix and guarantees the
# promoted entry point has the identical signature, so vkFooKHR answers as
# vkFoo when the core symbol is known.
VK_SUFFIXES = {"KHR", "EXT", "NV", "NVX", "AMD", "GOOGLE", "INTEL", "QCOM",
               "SEC", "VALVE", "MESA", "KHX"}
# Same idea for the GL extensions that were promoted verbatim into the core
# (glBindBufferARB answers exactly like glBindBuffer).  An extension whose
# core name does not exist simply does not resolve.
GL_SUFFIXES = {"ARB", "EXT", "NV", "SGI"}

CONVENTIONS = {"stub", "stdcall", "cdecl", "varargs", "thiscall", "fastcall", "syscall"}
# Conventions the trap dispatcher can represent.  thiscall/fastcall put
# arguments in registers the 32-bit dispatcher does not model, so those
# exports stay visible in the gap baseline instead of being guessed.
USABLE_CONV = {"stdcall", "cdecl", "varargs"}
NAME_RE = re.compile(r"^(?P<name>[A-Za-z_?$][\w?$@.]*|\?[\w?$@.]*)\s*\((?P<args>[^)]*)\)"
                     r"(?:\s+(?P<alias>[A-Za-z_?$][\w?$@.]*|\w+\.\w+))?$")

# A Wine spec of one of these types occupies 8 bytes of 32-bit stack, so a
# parameter *count* is not a byte count and the dispatcher (one 4-byte slot
# per parameter) cannot pop it correctly.  Note that Wine spells a 32-bit
# Windows LONG/DWORD/HWND as `long`, so only these are wide.
WIDE_ARGS = ("int64", "double", "ptr64")


def _cached(url: str, path: str, label: str) -> str | None:
    """Download url to path once; return path or None (404/offline)."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if os.path.exists(path) and os.path.getsize(path) > 0:
        return path
    try:
        with urllib.request.urlopen(url, timeout=60) as resp:
            data = resp.read()
    except Exception as exc:  # network or 404
        print(f"  ! {label}: {exc}", file=sys.stderr)
        return None
    with open(path, "wb") as f:
        f.write(data)
    return path


def fetch_spec(dll: str) -> str | None:
    return _cached(SPEC_URL.format(dll=dll, name=dll),
                   os.path.join(CACHE, dll + ".spec"), dll)


def fetch_old_spec(dll: str) -> str | None:
    return _cached(OLD_SPEC_URL.format(dll=dll),
                   os.path.join(CACHE, "wine-6.0-" + dll + ".spec"),
                   "wine-6.0/" + dll)


def fetch_include(name: str) -> str | None:
    # A name that already carries an extension (d3dx9math.inl) is fetched as
    # written; everything else is a .h header.
    file = name if "." in name else name + ".h"
    return _cached(INCLUDE_URL.format(file=file),
                   os.path.join(INCLUDE_CACHE, file), "include/" + file)


def fetch_vk_xml() -> str | None:
    return _cached(VK_XML_URL, os.path.join(VENDOR_CACHE, "vk.xml"), "vk.xml")


def parse_spec(path: str, with_ordinals: bool = False):
    """symbol -> (convention, arg count); optionally ordinal -> same.

    The export name is always the name on the line.  A trailing token with a
dot is a forward target in another module ("gdi32.ScriptCPtoX"); a trailing
token without one is Wine's own implementation function (psapi's
`EnumProcessModules(...) K32EnumProcessModules` is still exported as
EnumProcessModules), which is why it must never replace the export name.
    The -arch=win32 line wins for the 32-bit ABI.
    """
    lines: list[tuple[str, str, list[str], re.Match]] = []
    counts: dict[str, int] = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\n")
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            toks = line.split()
            if len(toks) < 3 or (toks[0] != "@" and not toks[0].isdigit()):
                continue
            ord_tok = toks[0]
            i = 1
            flags: list[str] = []
            # Flags may sit before and after the convention keyword.
            while i < len(toks) and toks[i].startswith("-"):
                flags.append(toks[i])
                i += 1
            if i >= len(toks) or toks[i] not in CONVENTIONS:
                continue
            conv = toks[i]
            i += 1
            while i < len(toks) and toks[i].startswith("-"):
                flags.append(toks[i])
                i += 1
            m = NAME_RE.match(" ".join(toks[i:]))
            if not m:
                continue
            lines.append((ord_tok, conv, flags, m))
            if conv != "stub":
                counts[conv] = counts.get(conv, 0) + 1

    # Wine writes a full signature on a `stub` line when it knows the export's
    # parameters but never implemented it (`@ stub D3DX10CreateShaderResource-
    # ViewFromMemory(ptr ptr long ptr ptr ptr ptr)`).  The convention is still
    # the module's: every export of the module follows the one its real DLL uses.
    dominant = max(counts, key=counts.get) if counts else None

    generic: dict[str, tuple[str, int]] = {}
    win32: dict[str, tuple[str, int]] = {}
    ordinals: dict[int, tuple[str, int]] = {}
    wide: set[str] = set()
    for ord_tok, conv, flags, m in lines:
        # -arch= lists the architectures the line applies to.
        archs: list[str] = []
        for fl in flags:
            if fl.startswith("-arch="):
                archs += [a.strip() for a in fl[len("-arch="):].split(",")]
        is_win32 = bool(archs) and any(a in ("win32", "i386") for a in archs)
        if archs and not is_win32:
            continue  # a 64-bit/ARM variant only
        if conv == "stub":
            if not dominant:
                continue  # no convention anywhere in this spec: unknowable
            conv = dominant
        if conv not in USABLE_CONV:
            continue
        # The trailing token is Wine's implementation, not a rename.  Only a
        # dotted one names another module's export.
        export = m.group("name")
        args = m.group("args").strip()
        parts = [a for a in args.split() if a]
        # A 64-bit value passed by value occupies two 4-byte slots on the
        # guest stack; `wide` records which parameters those are (by parameter
        # index) so the dispatcher can merge the two slots into one host value.
        slots, mask = 0, 0
        for idx, tok in enumerate(parts):
            if tok in WIDE_ARGS:
                mask |= 1 << idx
                slots += 2
            else:
                slots += 1
        if mask:
            wide.add(export)
        target = win32 if is_win32 else generic
        target[export] = (conv, slots, mask)
        if is_win32 and with_ordinals and ord_tok != "@":
            ordinals[int(ord_tok)] = (conv, slots, mask)
        elif with_ordinals and ord_tok != "@" and export not in ordinals:
            ordinals[int(ord_tok)] = (conv, slots, mask)
    merged = dict(generic)
    merged.update(win32)
    return merged, ordinals, wide


def _strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def _arg_list(text: str, open_idx: int) -> tuple[list[str], int] | None:
    """Split the parenthesised list whose '(' is at open_idx.

    Returns the arguments and the index of the closing parenthesis.
    """
    depth = 0
    args: list[str] = []
    start = open_idx + 1
    i = open_idx
    while i < len(text):
        ch = text[i]
        if ch == '"':
            i = text.find('"', i + 1)
            if i < 0:
                return None
        elif ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
            if depth == 0:
                args.append(text[start:i])
                return args, i
        elif ch == "," and depth == 1:
            args.append(text[start:i])
            start = i + 1
        i += 1
    return None


def _slot_count(params: list[str]) -> tuple[str, int, int] | None:
    """(convention, 4-byte stack slots, wide-parameter mask) for a prototype.

    Returns None when a parameter list cannot be modelled at all: a varargs
    tail.  A wide or aggregate value passed by value is fine - it is two slots
    and gets a bit in the mask - but a pointer stays one slot whatever it
    points at.
    """
    if not params or params == ["void"]:
        return ("stdcall", 0, 0)
    slots, mask = 0, 0
    for idx, p in enumerate(params):
        if "..." in p:
            return None
        if "*" in p or "&" in p or "[ ]" in p or "[]" in p:
            slots += 1  # a pointer is one slot whatever it points at
            continue
        toks = re.findall(r"[A-Za-z_][A-Za-z0-9_]*", p)
        if any(t in WIDE_TYPES for t in toks):
            mask |= 1 << idx
            slots += 2
        else:
            slots += 1
    return ("stdcall", slots, mask)


# The name may follow the convention token (`BOOL WINAPI Foo(...)`) or
# precede it (`D3DXMATRIX *WINAPI D3DXMatrixIdentity(...)`); both spellings
# are in Wine's headers.  APIENTRYP (the function-pointer spelling) is not
# matched.  IMAGEAPI/DHPAPI are dbghelp's spelling of WINAPI.
CONV_TOKENS = ["WINAPI", "APIENTRY", "NTAPI", "WSAAPI", "IMAGEAPI",
               "DHPAPI", "DBGHELPAPI"]
# Headers spell the convention with their own macro (`EVNTAPI` in evntprov.h,
# which is `#define EVNTAPI DECLSPEC_IMPORT WINAPI`).  Any macro defined in
# terms of a known token is a convention token for that header.
CONV_DEFINE_RE = re.compile(
    r"#\s*define\s+([A-Za-z_]\w*)\s+[^\n]*\b(?:WINAPI|APIENTRY|NTAPI|WSAAPI)\b")


def _prototype_patterns(conv_tokens: list[str]):
    group = "|".join(conv_tokens)
    return (re.compile(r"\b(?:" + group + r")\b\s*([A-Za-z_]\w*)\s*\("),
            re.compile(r"([A-Za-z_]\w*)\s+(?:" + group + r")\s*\("))
# `typedef BOOL (WINAPI *LPFN_CONNECTEX)(SOCKET, ...)`: the extension entry
# points (ConnectEx, TransmitPackets, WSARecvMsg) only exist as an
# extension function pointer, and Windows never declared a prototype, so the
# typedef is the authority for those exports' ABI.
FUNC_PTR_RE = re.compile(
    r"\(\s*(?:WINAPI|APIENTRY|NTAPI|WSAAPI)\s*\*\s*(LPFN_[A-Za-z0-9_]+)\s*\)\s*\(")
# Wine implements some exports only as `static inline` bodies in a .inl header
# that the public header includes (the whole D3DX math surface: the DLL export
# and the inline body take exactly the same parameters).
INLINE_RE = re.compile(r"\bstatic\s+inline\b[^\n(]*?\b([A-Za-z_]\w*)\s*\(")


def prototypes_from_text(text: str) -> dict[str, tuple[str, int]]:
    out: dict[str, tuple[str, int]] = {}
    text = _strip_comments(text)
    conv_tokens = CONV_TOKENS + [m.group(1) for m in CONV_DEFINE_RE.finditer(text)
                                 if m.group(1) not in CONV_TOKENS]
    patterns = (*_prototype_patterns(conv_tokens), FUNC_PTR_RE, INLINE_RE)
    for pattern in patterns:
        for m in pattern.finditer(text):
            sym = m.group(1)
            span = _arg_list(text, m.end() - 1)
            if span is None:
                continue
            hit = _slot_count([a.strip() for a in span[0] if a.strip()])
            if hit:
                out.setdefault(sym, hit)
    return out


_HEADER_CACHE: dict[str, dict[str, tuple[str, int]]] = {}


def header_prototypes(modules: list[str]) -> dict[str, tuple[str, int]]:
    """symbol -> (convention, slot count) from Wine's public headers.

    Wine never implemented some modules at all (wer, powrprof, the cred UI
    helpers): their spec line is a bare `@ stub` with no argument list, but
    include/*.h still declares the real prototype.
    """
    out: dict[str, tuple[str, int]] = {}
    for name in modules:
        if name not in _HEADER_CACHE:
            path = fetch_include(name)
            _HEADER_CACHE[name] = (
                prototypes_from_text(open(path, encoding="utf-8",
                                          errors="replace").read())
                if path else {})
        for sym, hit in _HEADER_CACHE[name].items():
            out.setdefault(sym, hit)
    return out


def header_lookup(table: dict[str, tuple[str, int]], sym: str):
    """Answer sym from a header table, following the macro spellings.

    An A/W pair always agrees on everything but the string type, so one
    declared variant answers the other; the unsuffixed name answers from
    either.  A WinSock extension's export answers from its LPFN_ typedef.
    """
    hit = table.get(sym)
    if hit:
        return hit
    hit = table.get("LPFN_" + sym.upper())
    if hit:
        return hit
    # dbghelp's *64 entry points are #define aliases of the base name on a
    # 32-bit build.
    if sym.endswith("64"):
        hit = table.get(sym[:-2])
        if hit:
            return hit
    if sym.endswith("A"):
        hit = table.get(sym[:-1] + "W") or table.get(sym[:-1])
    elif sym.endswith("W"):
        hit = table.get(sym[:-1] + "A") or table.get(sym[:-1])
    else:
        hit = table.get(sym + "W") or table.get(sym + "A")
    return hit


def gl_prototypes() -> dict[str, tuple[str, int]]:
    """GL extension entry points from the local glext.h.

    The extensions (glCreateShaderObjectARB and friends) are not exports of any
    Windows DLL, so no spec lists them, but the header's prototype is exact and
    the OpenGL bridge implements them.
    """
    if not os.path.exists(GL_GLEXT):
        return {}
    text = open(GL_GLEXT, encoding="utf-8", errors="replace").read()
    return prototypes_from_text(text)


def vulkan_commands() -> dict[str, tuple[str, int]]:
    """Vulkan entry points from the Khronos registry (vk.xml).

    Every promoted extension carries the signature of its core command, and
    vk.xml states the alias explicitly, so no suffix guessing is involved.
    """
    path = fetch_vk_xml()
    if not path:
        return {}
    root = ET.parse(path).getroot()
    direct: dict[str, tuple[str, int]] = {}
    alias: dict[str, str] = {}
    for cmd in root.iter("command"):
        name = cmd.get("name")
        if not name:
            # Vulkan-Headers writes the entry point inside <proto><name> for
            # core commands; the name attribute is only used for aliases and
            # extension placeholders. Reading only the attribute drops every
            # core command and lets the empty placeholder overwrite it with 0.
            proto = cmd.find("proto")
            if proto is not None:
                name_el = proto.find("name")
                if name_el is not None:
                    name = (name_el.text or "").strip()
        if not name:
            continue
        target = cmd.get("alias")
        if target:
            alias[name] = target
            continue
        params = cmd.findall("param")
        if not params:
            # Extension <require> placeholder (<command name="vkFoo" />) with no
            # body; the real definition carries the parameters. Emitting the
            # placeholder would stamp a 0-argument arity over the real entry.
            continue
        if any((p.findtext("type") or "").strip() in VK_WIDE_PARAM_TYPES
               for p in params):
            continue  # 64-bit by value: the dispatcher cannot marshal it
        direct[name] = ("stdcall", len(params), 0)
    out = dict(direct)
    for name, target in alias.items():
        seen = set()
        while target in alias and target not in seen:
            seen.add(target)
            target = alias[target]
        if target in direct:
            out.setdefault(name, direct[target])
    return out


def bridge_signatures() -> dict[str, tuple[str, int]]:
    """symbol -> (convention, parameter count) from Tiramisu's own bridges.

    Extensions that neither Wine's spec nor a vendor SDK lists (GL 1.2+
    entry points, Vulkan beyond the loader, middleware) still have a real
    prototype in src/trt, and that prototype is the ABI the bridge expects.
    Both the declared name and its `trt_`-stripped form are recorded: the
    bridge defines `trt_di_feed_button` for an export of that same name.
    """
    import glob

    out: dict[str, tuple[str, int]] = {}
    pat = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
    for path in glob.glob(os.path.join(ROOT, "src", "trt", "*.cpp")):
        text = open(path, encoding="utf-8", errors="replace").read()
        for m in pat.finditer(text):
            span = _arg_list(text, m.end() - 1)
            if span is None:
                continue
            args, close = span
            # Only a definition (body follows) carries the real signature.
            if not text[close + 1:close + 80].lstrip().startswith("{"):
                continue
            params = [a.strip() for a in args if a.strip()]
            if any("..." in p for p in params):
                hit = ("varargs", len(params) - 1, 0)
            else:
                hit = _slot_count(params)
            if not hit:
                continue
            name = m.group(1)
            out.setdefault(name, hit)
            for prefix in ("trt_", "cri_", "shell_", "shw_", "ps_"):
                if name.startswith(prefix):
                    out.setdefault(name[len(prefix):], hit)
                    break
    return out


def norm_module(mod: str) -> str:
    return mod.lower().split(".")[0]


def load_previous() -> dict[tuple[str, str], tuple[str, int, int]]:
    """Entries already in the include. Regenerating must never lose coverage:
    a symbol that stopped being a gap is still an export that needs an answer.
    """
    out: dict[tuple[str, str], tuple[str, int, int]] = {}
    if not os.path.exists(OUT):
        return out
    pat = re.compile(r'ABI_(ENTRY|CDECL|WIDE)\("([^"]+)", "([^"]+)", (\d+)'
                     r'(?:, (\d+))?\)')
    with open(OUT, encoding="utf-8") as f:
        for line in f:
            m = pat.match(line.strip())
            if m:
                kind = m.group(1)
                out[(m.group(2), m.group(3))] = (
                    "cdecl" if kind == "CDECL" else "stdcall",
                    int(m.group(4)),
                    int(m.group(5) or 0),
                )
    return out


def load_gaps() -> dict[str, set[str]]:
    gaps: dict[str, set[str]] = {}
    with open(GAPS, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            mod, _, sym = line.partition("!")
            if not sym:
                continue
            gaps.setdefault(norm_module(mod), set()).add(sym)
    return gaps


def lookup(spec, mod: str, sym: str, ordinals=None):
    if (mod, sym) in SYMBOL_ALIAS:
        sym = SYMBOL_ALIAS[(mod, sym)]
    hit = spec.get(sym)
    if hit:
        return hit
    # The unsuffixed spelling of an A/W pair is a header macro that resolves to
    # one of them, so its ABI is the pair's - only when both agree, otherwise
    # the name is not a macro alias and nothing is assumed.
    if not sym.endswith(("A", "W")):
        a, w = spec.get(sym + "A"), spec.get(sym + "W")
        if a and a == w:
            return a
    if mod in ("vulkan-1", "opengl32") and "_" in sym:
        base, _, suffix = sym.rpartition("_")
        suffixes = VK_SUFFIXES if mod == "vulkan-1" else GL_SUFFIXES
        if suffix in suffixes:
            hit = spec.get(base)
            if hit:
                return hit
    if ordinals and sym.startswith("#") and sym[1:].isdigit():
        return ordinals.get(int(sym[1:]))
    return None


def update_legacy_gl(entries):
    # Explicitly refresh old inferred entries, even if no longer reported as gaps.
    for family, minimum in (("Vertex", 2), ("TexCoord", 1), ("RasterPos", 2)):
        for count in range(minimum, 5):
            for kind in "dfis":
                name = f"gl{family}{count}{kind}"
                wide = kind == "d"
                entries["opengl32", name] = ("stdcall", count * (2 if wide else 1),
                                               (1 << count) - 1 if wide else 0)
                entries["opengl32", name + "v"] = ("stdcall", 1, 0)
    for name, slots in (("BlitFramebuffer", 10), ("DeleteRenderbuffers", 2),
                        ("FramebufferTexture1D", 5), ("FramebufferTexture3D", 6),
                        ("FramebufferTextureLayer", 5), ("GetRenderbufferParameteriv", 3),
                        ("IsFramebuffer", 1), ("IsRenderbuffer", 1)):
        for suffix in ("", "EXT"):
            entries["opengl32", "gl" + name + suffix] = ("stdcall", slots, 0)



def fmod_cpp_entries():
    """Mangled FMOD C++ exports -> ("stdcall", wrapper arity, 0).

    bridge_fmod.cpp maps each mangled Ex export to a generated fmodcpp_*
    wrapper and bridge_fmod_event.cpp maps the EventSystem members to fe_*
    implementations; the wrapper's own parameter list is the count the
    dispatcher must deliver. The x86 dispatcher aliases the FMOD module
    names onto "fmod"; EventSystem entries key on "fmod_event64".
    """
    entries = {}
    for rel, table_name, mod in (
            ("bridge_fmod.cpp", "k_fmod_cpp_fns", "fmod"),
            ("bridge_fmod_event.cpp", "k_event_fns", "fmod_event64")):
        path = os.path.join(ROOT, "src", "trt", rel)
        if not os.path.exists(path):
            continue
        text = open(path, encoding="utf-8", errors="replace").read()
        table = re.search(table_name + r"\[\]\s*=\s*\{(.*?)\n\s*\};",
                          text, re.S)
        if not table:
            continue
        for mangled, fn in re.findall(
                r'\{\s*"(\?[^"]+)"\s*,\s*\(void\s*\*\)\s*&([A-Za-z0-9_]+)\s*\}',
                table.group(1)):
            m = re.search(r"\b" + re.escape(fn) + r"\s*\(", text)
            if not m:
                continue
            i = m.end() - 1
            depth, j = 0, i
            while j < len(text):
                if text[j] == "(":
                    depth += 1
                elif text[j] == ")":
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            params = text[i + 1:j]
            params = re.split(r"\b(noexcept|throw)\b", params)[0]
            parts, cur, depth = [], [], 0
            for ch in params:
                if ch in "([<{":
                    depth += 1
                elif ch in ")]>}":
                    depth -= 1
                if ch == "," and depth == 0:
                    parts.append("".join(cur).strip())
                    cur = []
                else:
                    cur.append(ch)
            if "".join(cur).strip():
                parts.append("".join(cur).strip())
            entries[(mod, mangled)] = ("stdcall", len(parts), 0)
    return entries


def wwise_cpp_entries():
    """Mangled Wwise C++ exports -> ("stdcall", wrapper arity, 0).

    bridge_wwise.cpp maps each mangled AK::SoundEngine/MemoryMgr/StreamMgr/
    MusicEngine export to a wwisecpp_* wrapper; the wrapper's own parameter
    list is the count the dispatcher must deliver. The x86 dispatcher
    aliases the Wwise module names onto "wwise" (abi_module_alias() in
    src/trt/x86_bridge.cpp).
    """
    entries = {}
    rel, table_name, mod = ("bridge_wwise.cpp", "k_wwise_cpp_fns", "wwise")
    path = os.path.join(ROOT, "src", "trt", rel)
    if not os.path.exists(path):
        return entries
    text = open(path, encoding="utf-8", errors="replace").read()
    table = re.search(table_name + r"\[\]\s*=\s*\{(.*?)\n\s*\};",
                      text, re.S)
    if not table:
        return entries
    for mangled, fn in re.findall(
            r'\{\s*"(\?[^"]+)"\s*,\s*\(void\s*\*\)\s*&([A-Za-z0-9_]+)\s*\}',
            table.group(1)):
        m = re.search(r"\b" + re.escape(fn) + r"\s*\(", text)
        if not m:
            continue
        i = m.end() - 1
        depth, j = 0, i
        while j < len(text):
            if text[j] == "(":
                depth += 1
            elif text[j] == ")":
                depth -= 1
                if depth == 0:
                    break
            j += 1
        params = text[i + 1:j]
        params = re.split(r"\b(noexcept|throw)\b", params)[0]
        parts, cur, depth = [], [], 0
        for ch in params:
            if ch in "([<{": 
                depth += 1
            elif ch in ")]>}":
                depth -= 1
            if ch == "," and depth == 0:
                parts.append("".join(cur).strip())
                cur = []
            else:
                cur.append(ch)
        if "".join(cur).strip():
            parts.append("".join(cur).strip())
        entries[(mod, mangled)] = ("stdcall", len(parts), 0)
    return entries


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--report", action="store_true")
    ap.add_argument("--why", action="store_true",
                    help="list the sources tried per remaining gap")
    args = ap.parse_args()

    gaps = load_gaps()
    entries: dict[tuple[str, str], tuple[str, int]] = load_previous()
    kept = len(entries)

    # Per-module declaration tables, most authoritative first.  Ordinals are
    # only meaningful inside the module's own generation: the numbered layout
    # differs between XInput 1_3 and 1_4, so a family sibling's ordinals are
    # consulted only where the family really shares them.
    specs: dict[str, list[tuple[dict, dict]]] = {}
    wide: dict[str, set[str]] = {}
    for mod in sorted(gaps):
        dll = SPEC_FOR_MODULE.get(mod)
        if not dll:
            continue
        path = fetch_spec(dll)
        if not path:
            continue
        own = (mod == dll.lower().split(".")[0] or dll.lower() == mod or
               (mod.startswith("xinput") and dll in ("xinput1_4", "xinput9_1_0")))
        table, ordinals, wideset = parse_spec(path, with_ordinals=own)
        specs[mod] = [(table, ordinals)]
        wide[mod] = set(wideset)
        for extra in SPEC_FALLBACK.get(mod, []):
            p = fetch_spec(extra)
            if p:
                table, ordinals, wideset = parse_spec(p)
                specs[mod].append((table, ordinals))
                wide[mod] |= wideset
        for extra in OLD_SPEC_FALLBACK.get(mod, []):
            p = fetch_old_spec(extra)
            if p:
                table, ordinals, wideset = parse_spec(p, with_ordinals=True)
                specs[mod].append((table, ordinals))
                wide[mod] |= wideset

    headers: dict[str, dict[str, tuple[str, int]]] = {}
    for mod in sorted(gaps):
        names = headers_for(mod)
        if names:
            headers[mod] = header_prototypes(names)
    gl = gl_prototypes()
    vk = vulkan_commands()
    sigs = bridge_signatures()

    by_source = {"spec": 0, "header": 0, "registry": 0, "pinned": 0,
                 "bridge": 0}
    unresolved: dict[str, list[str]] = {}
    reasons: dict[str, list[str]] = {}
    for mod in sorted(gaps):
        for sym in sorted(gaps[mod]):
            hit, source = None, ""
            for table, ordinals in specs.get(mod, []):
                hit = lookup(table, mod, sym, ordinals)
                if hit:
                    source = "spec"
                    break
            if not hit and mod in headers:
                hit, source = header_lookup(headers[mod], sym), "header"
            if not hit and mod == "opengl32":
                hit, source = gl.get(sym), "registry"
            if not hit and mod == "vulkan-1":
                hit, source = vk.get(sym), "registry"
            if not hit and (mod, sym) in PINNED_MOD:
                conv, slots, mask, _ = PINNED_MOD[(mod, sym)]
                hit, source = (conv, slots, mask), "pinned"
            if not hit and sym in PINNED:
                conv, slots, mask, _ = PINNED[sym]
                hit, source = (conv, slots, mask), "pinned"
            if not hit:
                hit, source = sigs.get(sym), "bridge"
            if hit:
                entries[(canonical(mod), sym)] = hit
                by_source[source] += 1
                continue
            unresolved.setdefault(mod, []).append(sym)
            key = ("64-bit parameter" if sym in wide.get(mod, ())
                   else "ordinal-only" if sym.startswith("#")
                   else "no declaration")
            reasons.setdefault(key, []).append(f"{mod}!{sym}")

    update_legacy_gl(entries)
    # FMOD Ex/EventSystem C++ mangled exports: wrapper arity is the ABI.
    entries.update(fmod_cpp_entries())
    # Wwise C++ mangled exports: wrapper arity is the ABI.
    entries.update(wwise_cpp_entries())
    # A KHR/EXT alias can be emitted with n=0 when the registry lookup does
    # not resolve (placeholder/parser gap). Re-assert the arity from the
    # registry or the bridge prototype before writing so a rebuild cannot
    # reintroduce the dispatcher's 0-argument pop.
    for (mod, sym), _val in list(entries.items()):
        conv, n = _val[0], _val[1]
        if mod != "vulkan-1" or n != 0:
            continue
        if not any(sym.endswith(sfx) for sfx in VK_SUFFIXES):
            continue
        hit = vk.get(sym) or sigs.get(sym)
        if not hit and sym.endswith("KHR"):
            base = entries.get(("vulkan-1", sym[:-3]))
            if base and base[1] != 0:
                hit = base
        if hit:
            entries[(mod, sym)] = (hit[0], hit[1], 0)

    cdecl = [k for k, v in entries.items() if v[0] in ("cdecl", "varargs")]
    stdcall = [k for k, v in entries.items() if v[0] not in ("cdecl", "varargs")]
    remaining = sum(len(v) for v in unresolved.values())

    if args.report or args.why:
        print(f"  resolved by source: " +
              ", ".join(f"{k}={v}" for k, v in by_source.items()))
        print(f"  entries: {len(stdcall)} stdcall, {len(cdecl)} cdecl "
              f"({kept} carried over); {remaining} gaps left")
        for key, syms in sorted(reasons.items()):
            print(f"  {key}: {len(syms)}")
            if args.why:
                for s in syms:
                    print(f"     {s}")
        return 0

    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    lines = [
        "// GENERATED by tools/gen_abi_entries.py - do not edit.",
        "// Source: Wine DLL specs (https://github.com/wine-mirror/wine) for the",
        "// standard Win32 surface and Tiramisu's own bridge prototypes for the",
        "// extensions those specs do not list. ABI_ENTRY: __stdcall, the trap",
        "// dispatcher pops n arguments. ABI_CDECL: caller-cleaned, the dispatcher",
        "// pops none and the bridge still receives n arguments.",
    ]
    for (mod, sym), (conv, n, mask) in sorted(entries.items()):
        if conv in ("cdecl", "varargs"):
            lines.append(f"ABI_CDECL(\"{mod}\", \"{sym}\", {n})")
        elif mask:
            lines.append(f"ABI_WIDE(\"{mod}\", \"{sym}\", {n}, {mask})")
        else:
            lines.append(f"ABI_ENTRY(\"{mod}\", \"{sym}\", {n})")
    with open(OUT, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")

    print(f"wrote {OUT}: {len(stdcall)} stdcall, {len(cdecl)} cdecl "
          f"({kept} carried over)")
    print(f"  resolved by source: " +
          ", ".join(f"{k}={v}" for k, v in by_source.items()))
    for key, syms in sorted(reasons.items()):
        print(f"  left visible - {key}: {len(syms)}")
    for mod, syms in sorted(unresolved.items(), key=lambda kv: -len(kv[1]))[:12]:
        print(f"  {mod}: {len(syms)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
