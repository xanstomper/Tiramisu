# Third-party notices

## DesktopMode_uwp / Win32Bridge — Pedro1234-code (Pdawg11239)

Source: https://github.com/Pedro1234-code/DesktopMode_uwp (`Win32Bridge/`)
License: MIT — Copyright (c) 2023 Pdawg11239

Win32Bridge is an experimental compatibility layer that runs native Windows
x64 applications inside a UWP shell on Windows and Xbox Developer Mode. Its
design was studied and the following Tiramisu components are clean-room
rewrites **mapped from** it (new code, Tiramisu conventions: u16 strings, VFS,
resource bridge, Win64-ABI thunks — no source is copied verbatim):

| Tiramisu | Derived from (Win32Bridge) | What was taken |
| --- | --- | --- |
| `src/trt/bridge_actctx.{h,cpp}` | `Bridge/ActivationContext.{h,cpp}` | Activation-context model: manifest identity/dependency/run-level/supportedOS/WindowsSettings parsing, per-thread activation stack with cookies, process-default context, `QueryActCtxW`/`QueryActCtxSettingsW` information classes |
| `src/trt/shell_link.{h,cpp}` | `Bridge/ShellLinkReader.h` | MS-SHLLINK reader hardening rules: size cap, CLSID check, bounded reads, LinkInfo local-path assembly, StringData order |

Full MIT text follows (required by the license):

```
MIT License

Copyright (c) 2023 Pdawg11239

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## D3D12TranslationLayer (DxbcParser subset)

Source: https://github.com/microsoft/D3D12TranslationLayer (pinned commit `637158945a99`)
License: MIT — Copyright (c) Microsoft Corporation

Selected portable subset vendored under `third_party/d3d12translationlayer/`:
`DxbcParser/include/BlobContainer.h`, `DxbcParser/src/BlobContainer.cpp`,
`DxbcParser/include/pch.h` (local portable replacement for `<d3d11_3.h>` on
non-Windows builds), and `DxbcParser/include/DXBCPortable.h` (local extraction of
the single `DXBCGetSizeAssumingValidPointer` helper from `DXBCUtils.cpp`). The
upstream `LICENSE` file is preserved verbatim; local changes are recorded in
`third_party/d3d12translationlayer/README.md`.

Tiramisu uses this parser to validate DXBC shader containers produced by
`D3DCompile` in the D3D9 host backend before creating D3D11 shaders.

```
Copyright (c) Microsoft Corporation.

MIT License

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED *AS IS*, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## AMD FidelityFX Super Resolution 1 (FSR 1)

Source: https://github.com/GPUOpen-Effects/FidelityFX-FSR (`ffx-fsr/ffx_a.h`, `ffx-fsr/ffx_fsr1.h`)
License: MIT — Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Vendored verbatim as shader source under `src/trt/fsr1/` and integrated by TFX
(Tiramisu Flux) via `src/trt/fsr1/tfx_fsr1.hlsl` and `src/trt/tfx_policy.h` for
spatial EASU upscaling and RCAS sharpening.

```
Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## AMD FidelityFX SDK v1.1.4 (FSR 3.1 Optical Flow + Frame Interpolation)

Source: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK (tag `v1.1.4`,
commit `c6efa6bf7f2027b3ec94f28578bb9e55`; upstream org moved from
`GPUOpen-Effects/FidelityFX-SDK`)
Files: `src/trt/fsr3_fg/{ffx_*,spd/,opticalflow/,frameinterpolation/}`
License: MIT — Copyright (c) 2024 Advanced Micro Devices, Inc.

Vendored as shader source under `src/trt/fsr3_fg/` and integrated by TFX
(Tiramisu Flux) via `src/trt/fsr3_fg/tfx_fg.hlsl`, `src/trt/tfx_policy.h`, and
`src/trt/tfx_framegen.h` for optical-flow frame generation (flow-only Phase 1
pipeline, tuned for game content and Direct3D 11 SM 5.0 compute shaders).

```
This file is part of the FidelityFX SDK.

Copyright (C) 2024 Advanced Micro Devices, Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files(the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions :

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## Wine (LGPL-2.1)

Source: https://github.com/wine-mirror/wine (`dlls/msvcrt`, `dlls/msvcp90`,
`dlls/msvcp120`, `dlls/msvcp140`, commit 42c95e676ec8, Release 12.0-rc1, 2026-12-04)
License: GNU Lesser General Public License, version 2.1

Portions of the C-runtime implementation in `src/trt/trt_crt_core.inc` and
`src/trt/x86_crt_fileio.inc` (file IO, time, formatted IO, errno, exception
filter, `__p__*` accessors), the x86 SSE2 libm / SEH contract helpers in
`src/trt/x86_bridge.cpp` (`dlls/msvcrt/math.c` `__libm_sse2_*`,
`dlls/msvcrt/except_i386.c` `_EH_prolog` / `_except_handler3` disposition),
and the MSVCP120 / MSVCP140 iostream/locale/exception/condition-variable/
Concurrency core in
`src/trt/trt_msvcp140_core.inc`, `src/trt/bridge_msvcrt.cpp`, `src/trt/bridge_thread.cpp`,
and `src/trt/x86_msvcp140.inc`
(`dlls/msvcp90/{ios.c,locale.c,string.c,exception.c,misc.c,msvcp_main.c,msvcp90.h}` built with
`_MSVCP_VER=120` and `_MSVCP_VER=140`, `dlls/msvcrt/{exception_ptr.c,cppexcept.h,cxx.h,except.c}`,
`dlls/concrt140/details.c`) are adapted from Wine's implementation,
pinned to wine-mirror commit `42c95e676ec8`.

Wine is free software; you can redistribute it and/or modify it under the
terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 2.1 of the License, or (at your option)
any later version. Wine is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU Lesser
General Public License for more details.

The adapted code in this project is provided under the same LGPL-2.1 terms
for those portions; the project as a whole remains open source (see
`LICENSE`). The Wine source is available at
https://github.com/wine-mirror/wine.

## Wine WinMM message resources

The English MCI error strings in `src/trt/bridge_winmm.cpp` are adapted from Wine's `dlls/winmm/winmm.rc`, copyright 1999 Eric Pouech, under LGPL-2.1-or-later. [Upstream source](https://github.com/wine-mirror/wine/blob/42c95e676ec8d00245af5839d39ba330dc6576d0/dlls/winmm/winmm.rc)

## Codepage mapping tables

The conversion tables in src/trt/codepage_tables.inc are generated by tools/gen_codepage_tables.py from Python stdlib codec mapping data (Unicode Consortium / vendor codepage mappings, PSF License for the Python distribution), plus the documented Microsoft-table overrides in the generator. No Wine or Windows source code is copied.
