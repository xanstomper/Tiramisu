# Engine Replay Test Harnesses

`tools/engine-replay.sh` builds and runs a suite of small, freestanding synthetic
guest PE executables (PE64 and PE32) that replay the Win32, DirectX, OpenGL,
Vulkan, audio, input, and Steamworks API call sequences real game engines make
at startup and during their first frames.

No game binaries, assets, or demos are downloaded or required. Every guest is
original C source in `tests/engine_replay/`, cross-compiled with LLVM 19
(`clang --target=x86_64-pc-windows-msvc` / `i686-pc-windows-msvc` + `lld-link`)
and executed through Tiramisu's real PE loader, W^X sealing, VFS, and bridge
layer on Linux.

## What this catches — and its limits

These harnesses catch crashes, ABI mismatches, missing imports, and behavioral
regressions in high-demand engine startup paths before a build is packaged.

**They do not replace testing on real hardware.** Synthetic call sequences
cannot reproduce real-game timing quirks, shader compilation on real GPU
drivers, complex memory layouts, mod loaders, or OS-level sandbox enforcement.
Treat a green replay run as a fast pre-release regression floor, not a
compatibility guarantee for any title.

## Harness coverage and sources

| Harness | Arch | Engine / Path | API Sequence Covered | Sources |
| --- | --- | --- | --- | --- |
| `unity_mono_il2cpp` | PE64 | Unity (Mono x64 & IL2CPP) | `GetModuleFileNameW`, `CreateToolhelp32Snapshot`/`Module32FirstW`, TLS, `VirtualAlloc` reserve/commit + `VirtualProtect(RX)` + `FlushInstructionCache`, `GetWriteWatch`/`ResetWriteWatch`, worker thread TLS isolation, `AddVectoredExceptionHandler`, `_Data/boot.config` VFS probe, `D3D11CreateDeviceAndSwapChain` + RTV/Clear/Present, `XInputGetState` + `GetRawInputDeviceList`, `FMOD_System_Create`/Init/Update/Release | Unity `UnityPlayer` / Boehm GC docs; `tests/fixtures/logs/real-title-boot-failure.log`, `real-title-boot-after-mscoree-fix.log` |
| `unreal_d3d11_rhi` | PE64 | Unreal Engine 4/5 D3D11 RHI | `GetSystemInfo`/`GetLogicalProcessorInformation`/QPF/QPC, `CreateDXGIFactory1` -> `EnumAdapters`, `D3D11CreateDevice(BGRA_SUPPORT)`, `CreateDeferredContext`, DXGI `CreateSwapChain` -> RTV -> Present, `D3DCreateBlob`, 2 TaskGraph workers x 4 TLS slots + `CriticalSection` + `WaitForMultipleObjects` | UE4/5 `WindowsD3D11Device.cpp` (`FD3D11DynamicRHI::InitD3DDevice`), `FTaskGraphImplementation` |
| `godot3_gles3` | PE64 | Godot 3 GLES3 (WGL/OpenGL) | `CreateWindowExW` -> `ChoosePixelFormat`/`SetPixelFormat`, `wglCreateContext`/`wglMakeCurrent`/`wglCreateContextAttribsARB`, `glGetString`, `glGenTextures`/`glTexImage2D`/`glClear`, `glTexImage3D` probe (issue #31), GL 3.3 Core `glTexImage2DMultisample` + `glTexStorage3D` probes | Godot 3 `context_gl_windows.cpp`, `rasterizer_storage_gles3.cpp`, GitHub issue #31 |
| `godot4_vulkan_d3d12` | PE64 | Godot 4 (Vulkan & D3D12) | `vkCreateInstance` -> `vkEnumeratePhysicalDevices` -> queue families, `vkGetPhysicalDeviceImageFormatProperties` (`TRANSFER_SRC|INPUT_ATTACHMENT`), `vkCreateDevice` -> Win32 surface -> swapchain -> acquire -> present, D3D12 device/queue/alloc/cmdlist/fence/close/execute, `CoInitializeEx(STA)` | Godot 4 `rendering_device_driver_vulkan.cpp`, `rendering_device_driver_d3d12.cpp`, `tests/fixtures/logs/real-console-ultrapool-boot.log`, `real-console-spirv-failure.log` |
| `gamemaker_runner` | PE64 | GameMaker YYC/VM runner | `GetCurrentDirectoryW` + `data.win` IFF `FORM` header IO, runner window + `PeekMessageW`, `D3D11CreateDeviceAndSwapChain` -> Clear -> Present, `XAudio2Create` -> `CreateMasteringVoice`, `XInputGetState`, `timeBeginPeriod(1)`/QPC/`timeEndPeriod(1)` | GameMaker Studio 2 Windows runner startup, GitHub issue #22 |
| `cocos2dx_pe32` | PE32 | Cocos2d-x 32-bit (WGL/GL2 + FMOD) | Real PE32 cross-build mapped via `trt_map_pe32` + clean-room `x86_dispatch_import`: `GetTickCount`, 32-bit `wglCreateContext`/`wglMakeCurrent`, `glGetString`/`glViewport`/`glClear`/`glGetError`, `wglGetProcAddress("glGenFramebuffers")`, 32-bit `FMOD_System_Create`/Init/Update/Release | Cocos2d-x 2.x/3.x `CCEGLView` Windows startup |
| `fna_xna_startup` | PE64 | FNA / XNA (SDL2 + FNA3D + FAudio) | SDL2 platform init (QPF, `GetSystemTimeAsFileTime`, COM, `SDL_app` window), `XInputGetState` + `GetRawInputDeviceList`, FNA3D D3D11 + DXGI swapchain + CornflowerBlue clear + Present, FAudio `XAudio2Create` -> `CreateMasteringVoice`, `Content\manifest.xnb` IO | FNA `FNA3D_Driver_D3D11.c`, `FAudio_platform_win32.c`, SDL2 Windows backend |
| `steamworks_offline` | PE64 | Steamworks SDK (`steam_api64.dll`) | `SteamAPI_RestartAppIfNecessary`, `SteamAPI_Init`, `SteamAPI_IsSteamRunning`, `GetHSteamUser`/`GetHSteamPipe`/`GetSteamID`, `SetRichPresence`, `RunCallbacks`, `SteamAPI_InitFlat`, `SteamAPI_Shutdown` | Steamworks SDK `steam_api.h`, `src/guest/guest_steam.c` |
| `middleware_gaps` | PE64 | Cross-engine middleware | Media Foundation (`MFStartup`/`MFAllocateWorkQueue`/`MFUnlockWorkQueue`/`MFShutdown`), OpenAL Soft (`alcOpenDevice`/`alcCreateContext`/`alGetProcAddress("alGenEffects")`), XAudio2 2.7 COM `CoCreateInstance(CLSID_XAudio2)`, `CreateProcessW` denied boundary | Media Foundation, OpenAL Soft EFX, XAudio2 2.7 COM docs |

## Status semantics

Each step reports one of three outcomes (following the repo's fail-visible rule):

- **`PASS`** — the API call sequence succeeded and returned the expected state.
- **`XFAIL`** — a documented, pre-existing gap or known stub (always carries an issue or gap reference such as `[issue-#31]` or `[linux-pagemap]`). When the underlying bridge gap is fixed, the step automatically upgrades to `PASS`.
- **`FAIL`** — an unexpected failure, behavioral mismatch, or guest crash (signal). Any `FAIL` causes `tools/engine-replay.sh` to exit non-zero and blocks `tools/build-test.sh` and `tools/release.sh`.

## Running the suite

```bash
# Build (reusing tests/out/libtrt.a if present) and run all 9 harnesses:
bash tools/engine-replay.sh --reuse-libtrt

# Run a single harness with verbose bridge logs:
bash tools/engine-replay.sh --reuse-libtrt --filter godot3 --verbose

# Emit a structured JSON report:
bash tools/engine-replay.sh --reuse-libtrt --json out/replay.json
```

## CI and release integration

- **Offline test gate (`tools/build-test.sh`)**: Section 79 invokes `tools/engine-replay.sh --reuse-libtrt`.
- **Pre-release gate (`tools/release.sh`)**: Runs `tools/engine-replay.sh --reuse-libtrt` before `tools/build-host.sh` / `tools/pack.sh` and refuses to pack if any harness fails.
- **GitHub Actions (`.github/workflows/engine-replay.yml`)**: Runs on pushes/PRs to `main`/`master` and `workflow_dispatch`, installing LLVM 19 and uploading `engine-replay-report.json`.

## Adding a new harness

1. Add a freestanding guest C file `tests/engine_replay/guest_replay_<engine>.c` including `replay_common.h`, calling `replay_begin("<name>")`, `replay_pass` / `replay_xfail` / `replay_fail` per step, and returning `replay_end()`.
2. Add any new DLL exports to `tests/engine_replay/defs/replay_<dll>.def`.
3. Add a `build_pe64` (or PE32) invocation in `tools/engine-replay.sh` and register the spec in `tests/engine_replay/test_engine_replay.cpp`.
4. Document the public source(s) for the API sequence in the table above.
