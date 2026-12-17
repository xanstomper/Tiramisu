# Graphics Diagnosis — Celeste renders in GREYSCALE on the Xbox

Date: 2026-11-21 ~05:30 EST. Diagnosed offline (no console touch; footage agent holds the lock).
Ben's report: 05:08 "Fix the graphics it's rendering wrong"; 05:11 "It's grey it has no color";
05:17 sent the definitive comparison (Xbox greyscale vs correct full-color reference).

## 1. Symptom (measured, not eyeballed)

The **level** renders in greyscale. The **UI** renders in full correct color.

| Element | Xbox (wrong) | Correct reference |
|---|---|---|
| Mean saturation, gameplay frame | **0.132–0.143** | **0.473** (reference game region) |
| Night sky | (127, 119, 132) sat 0.10 — light grey | (0, 6, 16) sat 1.00 — dark navy |
| Pine trees | grey | (14, 50, 64) sat 0.78 — dark teal-green |
| Snow / ice | (88, 81, 88) sat 0.08 — grey | bright blue-white |
| Terrain | (43, 31, 45) — dark grey | brown |
| Madeline's hair | **GREEN (28–46, 197–211, 28–46)** | RED |
| Title screen | sat 0.591 — correct | correct |
| Menu | sat 0.586 — correct | correct |
| CLIMB popup (drawn during gameplay) | (7, 23, 36) sat 0.81 — correct dark blue | correct |

Two facts that constrain every hypothesis:
- **The scene is also much BRIGHTER than it should be.** The night sky reads (127,119,132)
  instead of (0,6,16). Dark things got brighter, bright things got darker — contrast is
  compressed toward mid-grey. This is not a pure desaturation.
- **Madeline's hair is GREEN, not grey.** Only 8 saturated pixels exist in the entire
  1280×720 gameplay frame, all vivid green, all at Madeline's position, tracking her across
  all 12 MP4 frames. Consistent with an R↔G swap of a red source (215,40,40 → 35,205,35).
  Any theory of the defect must explain BOTH the greyscale scene AND the green hair.

Evidence files: `~/workspace/goals/tiramisu-xbox-pe64-runtime/files/celeste-gameplay-1.mp4`
(frames f01–f12 in `/tmp/c3mp4/` on the Muse VM), Ben's comparison images
(`~/workspace/user/files/329959B7-...jpg` Xbox, `3AD67D21-...jpg` reference).

## 2. What was verified CORRECT (so the defect is NOT here)

All in `~/tiramisu-brown-merge` on mineplex unless noted. Every item below was read and
checked against the standard FNA3D / XNA behavior.

- **Format mapping** (`third_party/fna3d-src/src/FNA3D_Driver_D3D11.c:403-431`):
  SurfaceFormat.Color → DXGI_FORMAT_R8G8B8A8_UNORM; ColorBgraEXT → B8G8R8A8_UNORM;
  ColorSrgbEXT → R8G8B8A8_UNORM_SRGB. Standard.
- **Texture creation** (`D3D11_CreateTexture2D`, ~line 3676): same `desc.Format` for the
  texture, the SRV (NULL desc = inherits), and the RTV. Standard, no Tiramisu change.
- **Texture upload** (`D3D11_SetTextureData2D`, ~line 3975): plain `UpdateSubresource`
  with `BytesPerRow`, no swizzle. Standard.
- **PNG decoder** (`src/trt/bridge_img.cpp:40-170`, `trt_img_parse`/`parse_png`): correct
  RGBA order for all color types (ch==4 memcpy; ch==3 R/G/B + A=0xFF; grey+alpha).
  No channel swap.
- **Faux blit** (`D3D11_INTERNAL_BlitFauxBackbuffer`, ~line 1372): standard FNA3D.
  The UI proves the blit works (UI is correct through it).
- **Swapchain**: DXGI_FORMAT_B8G8R8A8_UNORM, 2 buffers, FLIP_SEQUENTIAL; RTV format read
  from the host swapchain desc (BGRA8) — the Tiramisu fix at line ~3444 is correct.
  The UI renders correctly through this RTV, so the swapchain/backbuffer path is fine.
- **Tiramisu driver modifications** (all `TIRAMISU` markers in FNA3D_Driver_D3D11.c):
  host-device adoption, frame-time measurement, RTV format fix. NONE touch texture
  sampling, shaders, render targets, or color handling.
- **MojoShader**: stock, vendored (`third_party/mojoshader/`, "tiramisu-vendored").
  No Tiramisu modifications (grep for TIRAMISU returns nothing).
- **Color-grading LUT data** (`~/celeste-xbox/Celeste/Content/Graphics/ColorGrading/`):
  `none.png` (256×16) is a proper identity LUT; `cold.png` is colorful. Layout verified:
  x = B_block(16)×16 + R_offset, y = G. Measured lookups: identity maps red→(221,34,34),
  navy→(17,17,34), green→(17,85,68), brown→(119,68,34), snow→(187,204,238).
  Cold maps red→(184,26,108), navy→(5,5,66). Neither LUT maps red→green or produces grey.
- **ColorGrade shader — BOTH passes, BOTH profiles**: the effect XNB
  (`Content/Effects/ColorGrade.xnb`, 2688 bytes) contains two ps_2_0 pixel shaders.
  Both were translated with the vendored MojoShader (built on mineplex, CMake +
  a manual HLSL-profile build) to **GLSL and HLSL**. The HLSL is the exact code path
  the Xbox uses (MojoShader HLSL profile → D3DCompile).
  - Pass 1 (708 bytes, single LUT): samples s0 (gameplay buffer), computes LUT UVs
    from R/G/B with the correct trilinear interpolation (two B-slices, lerp by
    fract(B*16)), multiplies by alpha, outputs. **Correct.**
  - Pass 2 (904 bytes, two-LUT blend): same LUT lookup done twice (s1 = LUT A,
    s2 = LUT B), lerps between them by uniform c0.x, multiplies by alpha.
    **Correct.**
  - The shader math was traced by hand: u = B_level/16 + R*15/256 + 0.5/256,
    v = G*0.9375 + 0.03125, slice lerp by fract(B*16). All correct for the verified
    LUT layout. The shader preserves color; it does not desaturate.
- **Atlas data**: `Gameplay0.data` is 4096×4096 with ARGB color entries (e.g.
  `ff 99 96 ab` grey-purple, `ff 38 16 59` dark purple). The atlas files contain color.

## 3. The narrowed defect

The color loss happens **UPSTREAM of the color grading — in the gameplay buffer itself**
(the 320×180 render target the level is drawn into).

Reasoning: the grading shader is verified correct (it faithfully grades whatever is in
the buffer), the LUTs are correct, and the driver/blit/swapchain are correct (the UI,
which bypasses the gameplay buffer, renders in full color). If the buffer held a
full-color scene, the graded output would be full color. The output is grey, so the
buffer is grey. The grading of a grey input through the identity LUT yields grey output
(and through the cold LUT, a slightly blue-tinted grey — the Xbox image does carry a
faint purple-blue tint, B slightly > R, consistent with this).

The green hair is the one element that does NOT fit a pure "buffer is grey" story:
in the buffer, the terrain/sky/snow are grey but Madeline's hair is green (R↔G).
The hair is drawn as a white/grey hair-shaped sprite TINTED red (vertex color); the
terrain is drawn with a white tint. A defect that (a) returns luminance from texture
samples AND (b) swaps R↔G in the vertex-color tint would produce exactly this:
grey terrain (grey texture × white tint) + green hair (white texture × red-tint-swapped-to-green).
But the SAME sprite shader (SpriteEffect) draws the UI correctly — so if the sprite
shader is the defect, it must be triggered by something specific to rendering INTO the
gameplay render target (the RT itself, its format, or its RTV/SRV), not by the shader
code alone. That trigger was NOT found in the code examined.

## 4. Ranked hypotheses (all unproven)

- **H1 — The gameplay RT is created with a non-Color SurfaceFormat.** If Celeste
  requests something other than SurfaceFormat.Color for the gameplay buffer (e.g. a
  single-channel, float, or sRGB format), the driver mapping or the RTV/SRV handling
  could mishandle it. **Could not determine**: monodis segfaults on Celeste.exe
  (it cannot resolve the XNA framework assembly for signatures), so the game's
  VirtualRenderTarget/GameplayBuffers code could not be decompiled offline.
  Monocle's VirtualRenderTarget defaults to Color, but Celeste may override it.
- **H2 — A render-target-specific defect in FNA3D's D3D11 RT handling.**
  Something about rendering INTO the 320×180 RT (vs the backbuffer) corrupts color:
  the RTV format, the GENERATE_MIPS misc flag set for RTs, the SRV, or the
  SetRenderTargets path. The code read as standard, but the RT path was not exhaustively
  traced (in particular, whether the RTV for the gameplay RT is created from the same
  desc path as the swapchain RTV).
- **H3 — The lighting system.** Celeste's night lighting (darkness overlay + lights)
  could be misapplied (wrong blend, wrong texture), washing the scene toward grey and
  brightening it. Does NOT explain the green hair, and the brightness pattern (dark
  brighter, bright darker) is only partially consistent. Weak.
- **H4 — The Mono interpreter miscomputes a render parameter.** The game runs under
  Mono 6.8.0.105 in interpreter mode. If a float/color/matrix used in render setup is
  computed wrong, the render would be wrong. No evidence for this; untestable offline.

## 5. No patch ready

The defect is narrowed to the gameplay render target, but it is NOT pinned to a specific
code change. No ready patch is included with this report — writing one would be guessing.
The console test below settles it.

## 6. The console test that settles it

Run after the footage agent releases the lock. One diagnostic build, three checks,
in this order (each is decisive on its own):

**Test A (decisive, easiest) — bypass the ColorGrade effect.** Draw the gameplay buffer
directly to the backbuffer without the grade effect (one-line change in the game's
render path, or a config flag if one exists).
- Scene still grey → the buffer is grey; the defect is in sprite rendering into the RT
  or the RT itself (H1/H2). Proceed to Test B.
- Scene colorful → the grading is the defect (contradicts this analysis, but the test
  rules). Re-examine the effect parameter binding (which LUT is bound to s1/s2, what
  c0.x is, what vertex color v0 is passed).

**Test B — log the gameplay RT's format at creation.** In `D3D11_CreateTexture2D`
(`third_party/fna3d-src/src/FNA3D_Driver_D3D11.c`), log one line per render-target
creation: `width, height, SurfaceFormat, DXGI format, isRenderTarget, BindFlags`.
Find the 320×180 entry. If its SurfaceFormat is not Color (or its DXGI format is not
R8G8B8A8_UNORM), that is the defect — fix the format mapping or the RT creation for
that format.

**Test C — read back the gameplay RT.** After a frame, copy the 320×180 RT to a staging
texture (or use `D3D11_INTERNAL_GetTextureData2D` if it exists) and log the RGB values
of a few known pixels (sky at top-center, ground, Madeline's position). If the buffer
is grey here, the defect is in the sprite draw into the RT (H2). If the buffer is
colorful here but grey on screen, the defect is in the composite (re-examine Test A).

**Test D (if B and C are inconclusive) — render a known RGB test pattern.** Draw a
red quad, a green quad, and a blue quad into the gameplay RT (via the game's sprite
batch or a host test hook) and read the RT back. If red reads back as grey or green,
the RT write path is corrupting channels; the readback values identify the exact
transformation (luminance collapse vs channel swap vs single-channel store).

## 7. Artifacts from this diagnosis

- MojoShader testoutput binaries (mineplex): `/tmp/mojoshader-build/testoutput`
  (GLSL profile) and `/tmp/testoutput_hlsl` (GLSL + HLSL profiles).
- Extracted shader blobs (mineplex): `/tmp/cg_ps1.bin` (708 B, single-LUT pass),
  `/tmp/cg_ps2.bin` (904 B, two-LUT blend pass).
- ColorGrade XNB (Muse VM): `/tmp/ColorGrade.xnb` (2688 B).
- MP4 frames (Muse VM): `/tmp/c3mp4/f01.png`–`f12.png`; enlarged hair crops
  `/tmp/c3mp4/madeline-f06.png`, `/tmp/c3mp4/madeline-green.png`.
- HLSL/GLSL translations of both ColorGrade passes are reproduced in §2's analysis;
  re-run with: `/tmp/testoutput_hlsl hlsl /tmp/cg_ps1.bin` (or `glsl`).
