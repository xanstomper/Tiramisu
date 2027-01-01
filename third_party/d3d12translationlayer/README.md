# D3D12TranslationLayer — portable DXBC parser subset

Upstream: https://github.com/microsoft/D3D12TranslationLayer
Pinned commit: `637158945a99` ("Round tight row pitches up to a DWORD")
License: MIT (see `LICENSE`)

This directory vendors only the portable DXBC container parser from
`DxbcParser/`, which Tiramisu uses to validate shader blobs produced by
`D3DCompile` before handing them to D3D11:

- `DxbcParser/include/BlobContainer.h` (verbatim)
- `DxbcParser/src/BlobContainer.cpp` (one local include change)
- `DxbcParser/include/pch.h` (local portable replacement for the upstream
  `#include <d3d11_3.h>`)
- `DxbcParser/include/DXBCPortable.h` (local helper extracted from
  `DXBCUtils.cpp` for the one function `BlobContainer.cpp` calls)

## Local changes

1. `DxbcParser/include/pch.h` keeps `<d3d11_3.h>` on Windows and defines the
   needed Windows integer/HRESULT types on non-Windows builds.
2. `DxbcParser/src/BlobContainer.cpp` includes `DXBCPortable.h` instead of
   `<dxbcutils.h>`. Upstream `DXBCUtils.h` pulls in the WDK-only
   `d3d12TokenizedProgramFormat.hpp`, which is absent from the public repo and
   is not needed by the container parser. `DXBCPortable.h` reimplements the
   single 3-line `DXBCGetSizeAssumingValidPointer` helper from
   `DxbcParser/src/DXBCUtils.cpp`.

No other source changes were made; the LICENSE file is copied verbatim.

## Portability findings (checked 8edda2de8a21 / 637158945a99)

- D3D9On12 is a D3D9 user-mode driver (DDI) implementation, not a public
  `d3d9.dll`. Its `9on12PixelStage.h`, `9on12VertexStage.h`,
  `9on12InputLayout.h`, `9on12Query.h` and `9on12FastUploadAllocator.h` are
  thin D3D12/DDI state wrappers and `ShaderConverter/` targets D3D10/D3D11
  tokenized shaders with Windows-only headers (`windows.h`, `d3d9.h`,
  `d3dhal.h`, `d3d10umddi.h`, ATL/strsafe, WDK token enums). They cannot be
  built for the Linux offline gate as-is, so nothing else from D3D9On12 was
  imported; its D3D9 state/mapping semantics remain a clean-room reference.
- D3D12TranslationLayer's `ResourceState.hpp` and `FormatDesc.hpp` depend on
  the full D3D12/DXGI headers and translation-layer internals; only
  `DxbcParser` is self-contained enough to vendor portably.
- An optional D3D12 D3D9 bridge backend is not feasible without a D3D12
  device/compiler path and the full D3D9On12 ShaderConverter; the existing
  D3D11 backend stays the default.
