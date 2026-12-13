#!/usr/bin/env python3
"""Merge late desktop registrations into the PE32 arity table offline.

Pass a text file of module!symbol lines and an i686 MinGW-w64 lib directory.
Decorated import-library names give the actual number of stack *bytes*.
Never infer wide or pointer types from the host's sizeof(void*). No downloads.
"""
import argparse
from pathlib import Path
import re
import subprocess
import gen_abi_entries as abi

# SDK signatures outside the installed i686 import libraries. Counts are
# DWORDs. By-value IORING_CREATE_FLAGS is two DWORDs. IORING_BUFFER_REF
# contains a type, pointer/index and offset. File offsets are LARGE_INTEGER.
EXTRA = {
    'BuildIoRingReadFile': 11, 'BuildIoRingRegisterBuffers': 4,
    'BuildIoRingRegisterFileHandles': 4, 'CloseIoRing': 1,
    'CloseToolhelp32Snapshot': 1, 'CompareObjectHandles': 2,
    'CopyFileFromAppW': 3, 'CreateDirectoryFromAppW': 2,
    'CreateFile2FromAppW': 5, 'CreateFileFromAppW': 7, 'CreateIoRing': 6,
    'DeleteFileFromAppW': 1, 'FindFirstFileExFromAppW': 6,
    'GetFileAttributesExFromAppW': 3, 'GetFileInformationByName': 4,
    'GetGuiResources': 2, 'GetThreadStackGuarantee': 1,
    'InterlockedCompareExchange64': 5, 'InterlockedDecrement64': 1,
    'InterlockedExchangeAdd64': 3, 'InterlockedIncrement64': 1,
    'IsIoRingOpSupported': 2, 'MoveFileFromAppW': 2,
    'PathCchAddBackslash': 2, 'PathCchAddBackslashEx': 4,
    'PathCchAppend': 3, 'PathCchAppendEx': 4, 'PathCchCanonicalize': 3,
    'PathCchCanonicalizeEx': 4, 'PathCchCombine': 4, 'PathCchCombineEx': 5,
    'PathCchFindExtension': 3, 'PathCchIsRoot': 1, 'PathCchRemoveBackslash': 2,
    'PathCchRemoveBackslashEx': 4, 'PathCchRemoveExtension': 2,
    'PathCchRemoveFileSpec': 2, 'PathCchRenameExtension': 3, 'PathCchSkipRoot': 2,
    'PathCchStripPrefix': 2, 'PathCchStripToRoot': 2, 'PopIoRingCompletion': 2,
    'QueryInterruptTime': 1, 'QueryInterruptTimePrecise': 1, 'QueryIoRingCapabilities': 1,
    'QueryUnbiasedInterruptTimePrecise': 1, 'RtlAddFunctionTable': 4,
    'RtlCopyMemory': 3, 'RtlDeleteFunctionTable': 1, 'RtlLookupFunctionEntry': 4,
    'RtlUnwindEx': 6, 'RtlVirtualUnwind': 10, 'SetIoRingCompletionEvent': 2,
    'SubmitIoRing': 4, 'WaitOnAddress': 4, 'WakeByAddressAll': 1,
    'WakeByAddressSingle': 1, '__C_specific_handler': 4, '__C_specific_handler_impl': 4,
    '__chkstk': 0, 'ProcessPrng': 2,
}
WIDE = {'InterlockedCompareExchange64': 6, 'InterlockedExchangeAdd64': 2,
        'RtlAddFunctionTable': 4, 'RtlLookupFunctionEntry': 1, 'RtlVirtualUnwind': 6,
        'CreateIoRing': 2, 'WindowFromPoint': 1, 'MonitorFromPoint': 1,
        'ChildWindowFromPoint': 2, 'ChildWindowFromPointEx': 2, 'PtInRect': 2}
# Caller-cleaned vendor entry points. No claim of GPU support.
VENDORS = {'nvapi', 'nvapi64', 'nvml', 'atiadlxx', 'atiadlxy', 'amd_ags_x86', 'amd_ags_x64'}
VENDOR = {
    'NvAPI_Initialize': 0, 'NvAPI_Unload': 0, 'NvAPI_QueryInterface': 1,
    'nvapi_QueryInterface': 1, 'nvmlInit': 0, 'nvmlInit_v2': 0, 'nvmlShutdown': 0,
    'nvmlDeviceGetHandleByIndex': 2, 'nvmlDeviceGetHandleByIndex_v2': 2,
    'ADL2_Main_Control_Create': 3, 'ADL2_Main_Control_Destroy': 1,
    'ADL2_Adapter_NumberOfAdapters_Get': 2, 'ADL_Adapter_NumberOfAdapters_Get': 1,
    'ADL2_Adapter_AdapterInfo_Get': 3, 'agsInit': 3, 'agsDeInit': 1,
    'agsInitialize': 4, 'agsDeInitialize': 1, 'agsSetDisplayMode': 4,
    'agsDriverExtensionsDX11_CreateDevice': 4, 'agsDriverExtensionsDX11_DestroyDevice': 5,
    'agsDriverExtensionsDX11_SetMaxAsyncCompileQueueDepth': 2,
}

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('gaps', type=Path)
    parser.add_argument('libs', type=Path)
    args = parser.parse_args()
    counts = {}
    for mod in ('kernel32', 'ntdll', 'user32'):
        output = subprocess.check_output(['i686-w64-mingw32-nm', '-g', '--defined-only',
                                          str(args.libs / ('lib' + mod + '.a'))], text=True)
        counts[mod] = {s: int(n)//4 for s, n in re.findall(r' T _(\w+)@(\d+)$', output, re.M)}
    entries = abi.load_previous()
    before = len(entries)
    for line in args.gaps.read_text().splitlines():
        if not line or line.startswith('#'):
            continue
        name, sym = line.split('!', 1)
        mod = abi.canonical(abi.norm_module(name))
        if mod in VENDORS:
            value = ('cdecl', VENDOR[sym], 0)
        else:
            lookup = re.sub(r'LongPtr([AW])$', r'Long\1', sym) if mod == 'user32' else sym
            n = counts.get(mod, {}).get(lookup, EXTRA.get(sym))
            if n is None or mod not in {*counts, 'bcryptprimitives'}:
                raise ValueError('Needs a declaration: ' + line)
            value = ('stdcall', n, WIDE.get(sym, 0))
        if entries.setdefault((mod, sym), value) != value:
            raise ValueError('Conflicting declaration: ' + line)
    path = Path(abi.OUT)
    content = path.read_text().splitlines()
    lines = [s for s in content if s.startswith('//')]
    for (mod, sym), (conv, n, mask) in sorted(entries.items()):
        kind = 'CDECL' if conv == 'cdecl' else 'WIDE' if mask else 'ENTRY'
        extra = f', {mask}' if mask else ''
        lines.append(f'ABI_{kind}("{mod}", "{sym}", {n}{extra})')
    if lines != content:
        path.write_text('\n'.join(lines)+'\n')
    print(f'{len(entries)-before} added entries after alias resolution')

if __name__ == '__main__':
    main()
