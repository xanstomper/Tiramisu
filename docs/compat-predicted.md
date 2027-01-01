# Tiramisu — Predicted Game Compatibility (Offline Scorer)

> **IMPORTANT CAVEAT — PREDICTED, NOT CONSOLE-VERIFIED:**
> Every rating below is a **static prediction** generated offline by
> `tools/compat_score.py`. Catalog mode scores the engine-family
> baseline readiness, open engine/middleware gap penalties, the cached
> ProtonDB tier, the RAM budget, and DRM/anti-cheat blockers. It does
> **not** scan PE imports or measure `src/trt/` bridge coverage
> (that import-level scan runs only for `--pe` / `--game-dir`).
> Community facts are cached in `data/compat-community-cache.json`.
> **Only console-proven artifacts in
> [docs/title-matrix.md](title-matrix.md) count as boots/playable.**

Generated from `2026-12-31` community cache (66 titles scored).

## Summary counts (PREDICTED)

| Predicted Rating | Count | Meaning |
|---|---:|---|
| **Likely** | 16 | High engine readiness & a proven engine family; realistic for a future release once listed gaps land (PREDICTED) |
| **Possible** | 31 | Engine path largely ready, but 2-4 engine/middleware gaps remain open (PREDICTED) |
| **Unlikely** | 9 | Major runtime/JIT/architecture gap (.NET 6 CoreCLR, NW.js/Chromium, JVM) — later release (PREDICTED) |
| **Unsupported-DRM** | 10 | Kernel anti-cheat, Denuvo, or SteamStub encrypted EXE — permanently unsupported (PREDICTED) |

## Predicted Compatibility Table

| Title | Engine | Arch | Graphics | Predicted | Score | Console-Proven Status | Open Gaps / Skip Reason |
|---|---|---|---|---|---:|---|---|
| Fez | FNA / MonoGame (.NET 4.x) | x64 | OpenGL 3.0, D3D11 | **Likely** | 90 | untested | `pb-fna-xna-assembly-redirect-audio` |
| Streets of Rage 4 | FNA / MonoGame (.NET 4.x) | x64 | D3D11, OpenGL 3.0 | **Likely** | 90 | untested | `pb-fna-xna-assembly-redirect-audio` |
| Axiom Verge | FNA / MonoGame (.NET 4.x) | x64 | D3D11, OpenGL 3.0 | **Likely** | 85 | untested | `pb-fna-xna-assembly-redirect-audio`, `pb-xaudio27-com-clsid` |
| Celeste | FNA / MonoGame (.NET 4.x) | x64 | D3D11, OpenGL 3.0 | **Likely** | 85 | blocked on 0.2.71.0 (Mono facade packaging regression); historical playable Tier S [XBOX] on 0.2.54.0 (audio silent pending fsb_decode) | `pb-fna-xna-assembly-redirect-audio`, `verify-mono-facade-packaging` |
| TowerFall Ascension | FNA / MonoGame (.NET 4.x) | x64 | D3D11, OpenGL 3.0 | **Likely** | 85 | untested | `pb-fna-xna-assembly-redirect-audio`, `pb-xaudio27-com-clsid` |
| RACCOIN | Unity 6 (IL2CPP) | x64 | D3D11 | **Likely** | 82 | playable (Tier S [XBOX]) | `pb-unity-invalid-handle-module-walk` |
| Among Us | Unity (IL2CPP x64) | x64 | D3D11 | **Likely** | 78 | untested | `pb-unity-rewired-incontrol-hid`, `pb-vcruntime-msvcp140-alias-audit` |
| Terraria | XNA 4.0 (Win PE32) / FNA | x86 | D3D9, OpenGL 3.0, Vulkan 1.0 | **Likely** | 76 | untested | `pb-fna-xna-assembly-redirect-audio`, `pb-xaudio27-com-clsid`, `pb-d3d9-swapchain-stateblock-source`, `pb-steamworks-csteamworks-appid` |
| Factorio | Custom Native C++ (x64) | x64 | D3D11, OpenGL 3.3 | **Likely** | 75 | untested (named 60 UPS target; preset exists) | `pb-sdl2-gamepad-db-builtin-bridge`, `pb-vcruntime-msvcp140-alias-audit` |
| Cuphead | Unity 5 (Mono) | x64 | D3D11 | **Likely** | 74 | playable (Tier S [XBOX]) | `pb-host-smart-exe-selection` |
| Tunic | Unity (IL2CPP x64) | x64 | D3D11 | **Likely** | 74 | untested | `pb-wwise-soundengine-streaming`, `pb-unity-rewired-incontrol-hid`, `pb-vcruntime-msvcp140-alias-audit` |
| Vampire Survivors | Unity (IL2CPP x64) | x64 | D3D11 | **Likely** | 74 | untested | `pb-unity-rewired-incontrol-hid`, `pb-vcruntime-msvcp140-alias-audit`, `pb-steamworks-csteamworks-appid` |
| Katana ZERO | GameMaker Studio 2 (x64) | x64 | D3D11 | **Likely** | 72 | untested | `pb-gamemaker-runner-av-triage` |
| DUSK | Unity (Mono x64) | x64 | D3D11 | **Likely** | 71 | untested | `pb-wx-jit-writeback-demote`, `pb-ultrakill-unity-dx11-fps-loop` |
| Superhot | Unity (Mono x64) | x64 | D3D11 | **Likely** | 71 | untested | `pb-wx-jit-writeback-demote`, `pb-ultrakill-unity-dx11-fps-loop` |
| Rain World | Unity (Mono x64) | x64 | D3D11 | **Likely** | 70 | untested | `pb-wx-jit-writeback-demote`, `pb-unity-rewired-incontrol-hid` |
| Deltarune | GameMaker Studio 2 (x64) | x64 | D3D11 | **Possible** | 68 | untested | `pb-gamemaker-runner-av-triage`, `pb-steamworks-csteamworks-appid` |
| UFO 50 | GameMaker Studio 2 (x64) | x64 | D3D11 | **Possible** | 68 | untested | `pb-gamemaker-runner-av-triage`, `pb-steamworks-csteamworks-appid` |
| Ori and the Will of the Wisps | Unity (IL2CPP x64) | x64 | D3D11 | **Possible** | 68 | untested | `pb-wwise-soundengine-streaming`, `pb-mfplat-video-queues-dxgi`, `pb-vcruntime-msvcp140-alias-audit` |
| Blasphemous | Unity (Mono x64) | x64 | D3D11 | **Possible** | 66 | untested (Galaxy64 worker-thread crash in issue #20) | `issue-20-blasphemous-galaxy64`, `pb-wx-jit-writeback-demote`, `pb-unity-rewired-incontrol-hid` |
| Outer Wilds | Unity 2019 (Mono x64) | x64 | D3D11 | **Possible** | 66 | untested | `pb-wx-jit-writeback-demote`, `pb-unity-rewired-incontrol-hid`, `pb-mfplat-video-queues-dxgi` |
| R.E.P.O. | Unity 2022 (Mono x64) | x64 | D3D11 | **Possible** | 66 | untested (built-in preset exists) | `pb-wx-jit-writeback-demote`, `pb-unity-invalid-handle-module-walk`, `pb-steamworks-csteamworks-appid` |
| Stick Fight: The Game | Unity (Mono x64) | x64 | D3D11 | **Possible** | 66 | untested (CSteamworks.dll+0xa380 AV in issue #32) | `pb-steamworks-csteamworks-appid`, `pb-wx-jit-writeback-demote`, `pb-unity-rewired-incontrol-hid` |
| God of War (2018) | Santa Monica Engine (x64) | x64 | D3D11 | **Possible** | 65 | renders (Tier A [XBOX] — opening forest renders across 4 boots) | `pb-wwise-soundengine-streaming`, `pb-bink2-video-frame-buffers-info` |
| Hades | Supergiant Engine (x64) | x64 | D3D11, Vulkan 1.1 | **Possible** | 65 | untested | `pb-fmod-core2-cpp-exports`, `pb-bink2-video-frame-buffers-info`, `pb-sdl2-gamepad-db-builtin-bridge`, `pb-host-smart-exe-selection` |
| Dead Cells | Heaps / HashLink (x64) | x64 | D3D11, D3D9, OpenGL 3.2 | **Possible** | 64 | untested | `pb-openal-soft-efx-streaming`, `pb-sdl2-gamepad-db-builtin-bridge`, `pb-opengl33-core-msaa-ubo-tfb` |
| Pizza Tower | GameMaker Studio 2 (x64) | x64 | D3D11 | **Possible** | 64 | untested | `pb-gamemaker-runner-av-triage`, `pb-fmod-core2-cpp-exports`, `pb-steamworks-csteamworks-appid` |
| Dome Keeper | Godot 3/4 (x64) | x64 | OpenGL 3.3, Vulkan 1.1 | **Possible** | 62 | untested | `issue-31-glteximage3d`, `pb-opengl33-core-msaa-ubo-tfb`, `pb-vulkan-image-usage-transfer-input` |
| Muck | Unity (Mono x64) | x64 | D3D11 | **Possible** | 62 | untested (exit-127 telemetry on v0.2.36.0; preset exists) | `pb-wx-jit-writeback-demote`, `pb-ultrakill-unity-dx11-fps-loop`, `pb-steamworks-csteamworks-appid` |
| Brotato | Godot 3 (GLES3 x64) | x64 | OpenGL 3.3 | **Possible** | 62 | untested (Legacy Demo crashed on missing glTexImage3D in issue #31) | `issue-31-glteximage3d`, `pb-opengl33-core-msaa-ubo-tfb`, `pb-glsl-hlsl-godot3-love2d-shaders` |
| Cruelty Squad | Godot 3 (GLES3 x64) | x64 | OpenGL 3.3 | **Possible** | 62 | untested | `issue-31-glteximage3d`, `pb-opengl33-core-msaa-ubo-tfb`, `pb-glsl-hlsl-godot3-love2d-shaders` |
| Hollow Knight | Unity (Mono x64) | x64 | D3D11, OpenGL 3.0, Vulkan | **Possible** | 61 | untested | `pb-wx-jit-writeback-demote`, `pb-unity-rewired-incontrol-hid`, `pb-mfplat-video-queues-dxgi`, `pb-steamworks-csteamworks-appid` |
| Lethal Company | Unity 2022 (Mono x64) | x64 | D3D11 | **Possible** | 61 | untested (Unity invalid-handle telemetry on v0.2.36.0) | `pb-wx-jit-writeback-demote`, `pb-unity-invalid-handle-module-walk`, `pb-steamworks-csteamworks-appid`, `pb-unity-rewired-incontrol-hid` |
| Risk of Rain 2 | Unity 2021 (Mono x64) | x64 | D3D11 | **Possible** | 61 | untested | `pb-wx-jit-writeback-demote`, `pb-wwise-soundengine-streaming`, `pb-unity-rewired-incontrol-hid`, `pb-mfplat-video-queues-dxgi` |
| Subnautica | Unity 2019 (Mono x64) | x64 | D3D11 | **Possible** | 61 | untested | `pb-wx-jit-writeback-demote`, `pb-fmod-core2-cpp-exports`, `pb-mfplat-video-queues-dxgi`, `pb-unity-rewired-incontrol-hid` |
| ULTRAKILL | Unity (Mono x64) | x64 | D3D11 | **Possible** | 61 | untested (Demo hit exit-127 on v0.2.36.0) | `pb-wx-jit-writeback-demote`, `pb-ultrakill-unity-dx11-fps-loop`, `pb-mfplat-video-queues-dxgi`, `pb-steamworks-csteamworks-appid` |
| Ultra Pool | Godot 4 (Vulkan x64) | x64 | Vulkan 1.1 | **Possible** | 61 | boots (Tier A — full lifecycle, exits cleanly) | `pb-vulkan-image-usage-transfer-input`, `pb-godot4-spirv-reflection-hlsl` |
| Buckshot Roulette | Godot 4 (Vulkan x64) | x64 | Vulkan 1.1, OpenGL 3.3 | **Possible** | 60 | untested (faulted in d3d11on12 on v0.2.32.0) | `pb-vulkan-image-usage-transfer-input`, `pb-godot4-spirv-reflection-hlsl` |
| Half-Life 2 | Source Engine | x86 | D3D9 | **Possible** | 59 | untested (built-in preset exists) | `pb-d3d9-swapchain-stateblock-source`, `pb-pe32-string-copy-halflife-av` |
| Left 4 Dead 2 | Source Engine | x86 | D3D9 | **Possible** | 59 | untested | `pb-d3d9-swapchain-stateblock-source`, `pb-pe32-string-copy-halflife-av` |
| Portal | Source Engine (x64/PE32) | x64 | D3D9 | **Possible** | 59 | untested (built-in preset exists) | `pb-d3d9-swapchain-stateblock-source`, `pb-steamworks-csteamworks-appid` |
| WEBFISHING | Godot 3 (GLES3 x64) | x64 | OpenGL 3.3 | **Possible** | 57 | untested (telemetry on v0.2.36.0) | `issue-31-glteximage3d`, `pb-opengl33-core-msaa-ubo-tfb`, `pb-glsl-hlsl-godot3-love2d-shaders`, `pb-steamworks-csteamworks-appid` |
| Geometry Dash | Cocos2d-x (2.206/2.207 x64; PE32 before 2.206) | x86 (<2.206) / x64 (2.206+) | OpenGL 2.1 | **Possible** | 55 | untested | `pb-fmod-core2-cpp-exports`, `pb-gd-x64-cocos2dx-opengl-fmod`, `pb-gd-pe32-x86-opcodes`, `pb-gd-input-steam-pe32`, `pb-gd-fmod-pe32-audio`, `pb-steamworks-csteamworks-appid` |
| Portal 2 | Source Engine | x86 | D3D9 | **Possible** | 54 | untested | `pb-d3d9-swapchain-stateblock-source`, `pb-pe32-string-copy-halflife-av`, `pb-bink2-video-frame-buffers-info` |
| Garry's Mod | Source Engine (x64 branch) | x64 | D3D9 | **Possible** | 50 | untested (failed invalid registry handle in issue #24) | `issue-24-gmod-registry`, `pb-d3d9-swapchain-stateblock-source`, `pb-steamworks-csteamworks-appid` |
| Hotline Miami 2: Wrong Number | GameMaker (PE32) | x86 | D3D9 | **Possible** | 50 | untested (PE32 AV telemetry on v0.2.27.0) | `pb-gamemaker-runner-av-triage`, `pb-pe32-string-copy-halflife-av`, `pb-d3d9-swapchain-stateblock-source` |
| Hyper Light Drifter | GameMaker 1.4 (PE32) | x86 | D3D9 | **Possible** | 50 | untested | `pb-gamemaker-runner-av-triage`, `pb-d3d9-swapchain-stateblock-source`, `pb-openal-soft-efx-streaming` |
| Hotline Miami | GameMaker (PE32) | x86 | D3D9 | **Unlikely** | 50 | untested | `pb-gamemaker-runner-av-triage`, `pb-pe32-string-copy-halflife-av`, `pb-d3d9-swapchain-stateblock-source` |
| Balatro | Love2D (LuaJIT x64) | x64 | OpenGL 2.1 | **Unlikely** | 49 | untested | `pb-wx-jit-writeback-demote`, `pb-opengl33-core-msaa-ubo-tfb`, `pb-glsl-hlsl-godot3-love2d-shaders`, `pb-openal-soft-efx-streaming`, `pb-sdl2-gamepad-db-builtin-bridge` |
| The Binding of Isaac: Rebirth | Custom C++ (OpenGL/PE32) | x86 | OpenGL 2.1 | **Unlikely** | 48 | untested | `pb-pe32-string-copy-halflife-av`, `pb-openal-soft-efx-streaming`, `pb-opengl33-core-msaa-ubo-tfb` |
| Undertale | GameMaker Studio 1.4 (PE32) | x86 | D3D9, OpenGL 2.0 | **Unlikely** | 45 | untested | `pb-gamemaker-runner-av-triage`, `pb-d3d9-swapchain-stateblock-source`, `pb-openal-soft-efx-streaming`, `pb-pe32-string-copy-halflife-av` |
| Deep Rock Galactic | Unreal Engine 4 (x64) | x64 | D3D11, D3D12 | **Unlikely** | 42 | untested | `pb-ue4-d3d11-deferred-context-rhi`, `pb-mfplat-video-queues-dxgi`, `pb-vcruntime-msvcp140-alias-audit` |
| Stray | Unreal Engine 4 (x64) | x64 | D3D11, D3D12 | **Unlikely** | 40 | untested | `pb-ue4-d3d11-deferred-context-rhi`, `pb-wwise-soundengine-streaming`, `pb-mfplat-video-queues-dxgi` |
| Slay the Spire | libGDX (Java / LWJGL) | x64 | OpenGL 2.1 | **Unlikely** | 38 | untested | `issue-26-jdk-tls-teb`, `pb-wx-jit-writeback-demote`, `pb-openal-soft-efx-streaming` |
| Stardew Valley | MonoGame (.NET 6 x64) | x64 | D3D9, OpenGL 2.0 | **Unlikely** | 34 | untested | `pb-dotnet-coreclr-hostfxr-spike`, `pb-wx-jit-writeback-demote`, `pb-sdl2-gamepad-db-builtin-bridge` |
| OMORI | RPG Maker MV (NW.js / Chromium) | x64 | OpenGL 2.1, D3D11 (ANGLE) | **Unlikely** | 34 | untested | `pb-wx-jit-writeback-demote`, `pb-steamworks-csteamworks-appid` |
| 911 Operator | Unity | x64 | D3D11 | **Unsupported-DRM** | 0 | unsupported (Steam application load error 3:0000065432 in issue #32) | SteamStub encrypted EXE (error 3:0000065432) requires real Steam client — no DRM circumvention. |
| Apex Legends | Source (modified) | x64 | D3D11, D3D12 | **Unsupported-DRM** | 0 | unsupported | Kernel anti-cheat (EasyAntiCheat) + >5 GB RAM — permanently unsupported. |
| Destiny 2 | Tiger Engine | x64 | D3D11 | **Unsupported-DRM** | 0 | unsupported | Kernel anti-cheat (BattlEye) + always-online — permanently unsupported. |
| Flashing Lights | Unity | x64 | D3D11 | **Unsupported-DRM** | 0 | unsupported (Steam application load error 3:0000065438 in issue #32) | SteamStub encrypted EXE (error 3:0000065438) requires real Steam client — no DRM circumvention. |
| Fortnite | Unreal Engine 5 | x64 | D3D11, D3D12 | **Unsupported-DRM** | 0 | unsupported | Kernel anti-cheat (EAC/BattlEye) + >5 GB RAM — permanently unsupported. |
| Helldivers 2 | Autodesk Stingray | x64 | D3D12, D3D11 | **Unsupported-DRM** | 0 | unsupported | Kernel anti-cheat (nProtect GameGuard) + 8 GB RAM — unsupported in UWP AppContainer. |
| Persona 5 Royal | P5 Engine | x64 | D3D11 | **Unsupported-DRM** | 0 | unsupported | Denuvo Anti-Tamper DRM — unsupported; no DRM circumvention. |
| Rainbow Six Siege | AnvilNext 2.0 | x64 | D3D11, Vulkan | **Unsupported-DRM** | 0 | unsupported | Kernel anti-cheat (BattlEye) + Ubisoft Connect DRM — permanently unsupported. |
| Rust | Unity (IL2CPP x64) | x64 | D3D11 | **Unsupported-DRM** | 0 | unsupported | Kernel anti-cheat (EasyAntiCheat) + 10 GB RAM exceeds 5 GB Dev Mode budget. |
| Valorant | Unreal Engine 4 | x64 | D3D11 | **Unsupported-DRM** | 0 | unsupported | Kernel anti-cheat (Riot Vanguard) — permanently unsupported; no anti-cheat circumvention. |

## Regenerating this report

```bash
python3 tools/compat_score.py --catalog --out docs/compat-predicted.md
python3 tools/compat_score.py --pe path/to/Game.exe
python3 tools/compat_score.py --game-dir path/to/GameFolder
```
