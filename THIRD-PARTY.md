# Third-party components

Vendored, with licenses preserved in their directories:

| Component | Where | License | Why |
|---|---|---|---|
| miniz | `src/host/vendor/` | MIT | PNG inflate, zip (phone transfer) |
| Zstandard | `third_party/zstd.h`, `third_party/zstddeclib.c` | BSD-3-Clause | Decoder-only Zstd 1.5.6 for Steam `VSZa` depot chunks |
| stb_image | `src/host/vendor/stb_image.h` | public domain / MIT | image-format fallback loader |
| mojoshader | `third_party/mojoshader` | zlib | GLSL → HLSL translation |
| d3d8to9 | `third_party/d3d8to9` | MIT | D3D8 semantics reference for the d3d8 bridge |
| gl4es | `third_party/gl4es` | MIT | OpenGL surface semantics reference |
| FNA | `third_party/fna-src`, built as `Microsoft.Xna.Framework` 4.0.0.0 in `third_party/fna/out` | MS-PL | XNA 4.0 reimplementation; Celeste's XNA stack under Mono (Path B) |
| FNA3D | `third_party/fna3d-src`, built in `third_party/fna3d/out` | zlib | FNA's 3D renderer (OpenGL offline; D3D11 adaptation is a later step) |
| FAudio | `third_party/faudio-src`, built in `third_party/faudio/out` (Linux, SDL2) and compiled into the UWP host (`third_party/faudio/uwp/`, XAudio2) | zlib | FNA's XAudio2 reimplementation (audio-device dependency; FNA audio backend on the console) |
| Mono 6.8.0.105 | `third_party/mono` (Ubuntu noble `.deb`s, extracted, never installed); `third_party/mono-uwp` (stock 6.8.0.105 source built as a static UWP lib, incl. a TEB fallback typedef from the Unity mono fork) | MIT | Embedding headers + SGen runtime for `src/trt/mono_host.cpp` (shared lib on Linux, static lib on UWP) |
| stb_vorbis | `src/trt/vendor_stb_vorbis.c` | public domain | Ogg Vorbis decoder (v1.24) for FSB5 sample playback in the FMOD Studio bridge |
| dr_mp3 | `src/trt/vendor_dr_mp3.h`, `vendor_dr_mp3.c` | public domain / MIT-0 | MP3 decoder (v0.7.5) for FMOD payloads; closes the last common legacy-FMOD container class |
| TriMO-FSB5 Vorbis setup packets | `src/trt/fsb_vorbis_setups.h` | Apache-2.0 | FSB Vorbis setup-header packets for the 2 CRC32s Celeste banks need (fork of python-fsb5, MIT) |
| AMD FidelityFX FSR 1 | `src/trt/fsr1/ffx_a.h`, `src/trt/fsr1/ffx_fsr1.h` | MIT | EASU spatial upscaling and RCAS contrast-adaptive sharpening shaders for TFX spatial upscaling (`GPUOpen-Effects/FidelityFX-FSR`) |
| AMD FidelityFX SDK v1.1.4 (`ffx_opticalflow`, `ffx_frameinterpolation`, `ffx_spd`) | `src/trt/fsr3_fg/` | MIT | FSR 3.1 optical-flow pyramid, scene-change divergence, vector-field projection, and frame-interpolation shaders for TFX frame generation (`GPUOpen-LibrariesAndSDKs/FidelityFX-SDK` `v1.1.4`, formerly `GPUOpen-Effects/FidelityFX-SDK`) |
| Mbed TLS 3.6.8 | `third_party/mbedtls/` (`include/`, `library/`, `3rdparty/`, `trt_compat/`) | Apache-2.0 (elected from Apache-2.0 OR GPL-2.0-or-later) | Portable TLS 1.2/1.3 client/server provider for Schannel SSPI on Xbox UWP and Linux; vendoring record in `third_party/mbedtls/VENDORING.md` |
| Mozilla CA root bundle (curl CA extract) | `third_party/ca-bundle/cacert.pem`, generated `src/trt/tls_roots_data.inc` | MPL-2.0 (Mozilla data; notice preserved and date recorded in `third_party/ca-bundle/README.md`) | Bundled trust roots shared by the Mbed TLS provider and the read-only crypt32 ROOT store |
| Wine (`dlls/msvcrt`, `dlls/msvcp90` / `msvcp120` / `msvcp140`, adapted) | `src/trt/trt_crt_core.inc`, `src/trt/x86_crt_fileio.inc`, `src/trt/trt_msvcp140_core.inc`, `src/trt/x86_msvcp140.inc`, `src/trt/bridge_msvcrt.cpp`, `src/trt/bridge_thread.cpp`, `src/trt/x86_bridge.cpp` | LGPL-2.1 | C-runtime implementation (`dlls/msvcrt`: file IO, time, formatted IO, errno, exception filter, `__p__*` accessors, `math.c` `__libm_sse2_*` register thunks, `except_i386.c` `_EH_prolog` / `_except_handler3` disposition) and C++ iostream/locale/exception/condvar/Concurrency core (`dlls/msvcp90/{ios.c,locale.c,string.c,exception.c,misc.c,msvcp_main.c,msvcp90.h}` compiled for `_MSVCP_VER=120 / 140`, `_Cnd_*` + `_Xtime_diff_to_millis*`, `dlls/msvcrt/{exception_ptr.c,cppexcept.h,cxx.h,except.c}`, `dlls/concrt140/details.c`) adapted from Wine @ 42c95e676ec8 (Release 12.0-rc1) for the Wine-port "having" engine; full notice in `THIRD_PARTY_NOTICES.md` |

Everything else in this repository is original code, MIT licensed — see
`LICENSE`. D3D9/D3D8/DDraw bridges follow the published semantics of
D3D9On12 and cnc-ddraw (both MIT) without shipping their code.

No game files, game assets, SDK binaries, or credentials are committed.
