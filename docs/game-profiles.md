# Game Profiles — Per-Game Settings Overrides

Use a profile for settings that should apply to one title. For the full
workflow from diagnosing a game to opening a pull request, copy the
[per-game tweak master prompt](game-tweak-master-prompt.md).

## Profile file format

Put `tiramisu.profile.ini` in the detected game root. Use one `key=value` line
per override and put comments on separate lines. Omit settings you want to
inherit. This example requests one frame pacing change:

```ini
# tiramisu.profile.ini
frame_rate_cap=60
```

The launch layers, in order of increasing precedence, are:

1. Global `LocalState/settings.ini`.
2. The title's game-root `tiramisu.profile.ini`.
3. The writable `LocalState/profiles/title-<source-path-hash>/tiramisu.profile.ini`.
   Use the writable profile when the game is on a disc or read-only source.
4. Supported `TIRAMISU_*` environment overrides when present in a development
   environment.

Tiramisu loads the layers at each launch and restores the global settings
after the guest exits. Inspect the effective setting in the code path you
tested. The number of loaded keys just confirms parsing.
[Settings parser and profile layering](../src/host/settings.cpp) · [Launch path](../src/host/main.cpp)

## Launch and input sidecars

| Setting | Current launch behavior |
| --- | --- |
| `tiramisu_exe.txt` | One relative path matching an executable found in the game folder. Verify the final entry executable in the launch log. [Library selection](../src/host/game_library.cpp) |
| `tiramisu_args.txt` | Takes precedence over INI `launch_args` and synthesized flags. Keep arguments the title needs, and remove the sidecar to restore the normal fallback chain. [Argument handling](../src/host/main.cpp) |
| `tiramisu_input.txt` | Set `controller`, `kbm`, or `pad2kbm` for a title, or `auto` to inherit the global preference. The library or dashboard can set the same override. Normal Play reads this choice before applying the title INI. [Input policy](../src/host/input_policy.h) · [Launch path](../src/host/main.cpp) |
| `steam_appid.txt` | The genuine Steam AppID for the installed title. Steam account access is handled separately. [Launch path](../src/host/main.cpp) |

Controller mode passes through a physical controller and can supply a
keyboard-backed gamepad when none is connected. In KBM mode the guest
gamepad route is disabled. Verify the intended input source on the console.
[Input policy](../src/host/input_policy.h)

## Controller remap

Remap keys work globally in `settings.ini` and per title in a profile;
defaults are identity, so a title with no remap keys sees the physical
pad unchanged. Remap is guest-facing only (XInput, DirectInput,
GameInput, WinRT and Steam pad reads all see the same remapped pad);
dashboard navigation and pad-as-mouse are not remapped.

| Key | Effect |
| --- | --- |
| `pad_remap=a=b,b=a` | Button map. Names: `a b x y lb rb ls rs start back dpad_up dpad_down dpad_left dpad_right guide` (aliases `menu view l3 r3 l1 r1`); target `none` disables a button. Resolved in one step, so swaps do not chain. |
| `pad_swap_sticks=1` | Left and right sticks swap. |
| `pad_invert_lx/ly/rx/ry=1` | Invert that guest-visible axis (after the stick swap). |
| `pad_swap_triggers=1` | LT and RT swap. |
| `pad_trigger_threshold=0..254` | Pull at or below the threshold reads released; above it rescales so full pull still reads full. `0` is off. |
| `pad_deadzone=0..50` | Extra axial deadzone (%) on the raw axes games see, rescaled. `0` is off (games apply their own). |
| `pad_sensitivity=10..200` | Raw-axis sensitivity (%). `100` is unchanged. |

Swap/invert-Y/trigger/deadzone/sensitivity are also rows in the TV
Input settings and the web dashboard; the button map and invert-X are
profile/web only.

## Settings to test on the title's route

| Setting | What to measure |
|---|---|
| `frame_rate_cap`, `vsync` | Frame pacing on the exercised Present path. `frame_rate_cap=0` requests no cap. |
| `resolution_scale` | Actual guest and output dimensions. The host reads the scale at swapchain creation. |
| `texture_quality` | Anisotropy on the built-in D3D12 sampler path if the title uses it. |
| `memory_budget_mb` | Guest commit and the Xbox's separate app usage and limit. Runtime headroom can lower the effective guest budget. |
| `shader_cache`, `write_watch`, `os_build` | The relevant backend's cache behavior, allocation contract, or version check. |
| `audio_buffer_ms`, `fsb_decode` | Output latency, stability and audible sound. Treat FSB5 decode as an opt-in test for the affected codec path. |
| `usb_import_mode` | How a title on external media is brought into the library: Win32 copy, broker-only copy, or staged ZIP/ISO import. Keep this concrete and tied to a real path; do not claim an import path is available unless it is usable for that title. |

[Presentation and scale](../src/host/swapchain.cpp) ·
[D3D12 sampler settings](../src/trt/bridge_d3d12.cpp) ·
[Launch budget and audio setup](../src/host/main.cpp)

## Known game profiles

These example values are starting points. Include only overrides with a
measured benefit when contributing a profile.

### Ultra Pool

```ini
frame_rate_cap=60
resolution_scale=100
```

### RACCOIN

```ini
frame_rate_cap=60
memory_budget_mb=4096
os_build=19045
```

### Cuphead (TFX Phase 1 prototype — PROVISIONAL, off by default)

Chosen from `data/game-needs.json` as the Phase 1 frame-generation prototype candidate:

- **Status:** **PROVISIONAL** (headroom, displayed FPS, pacing jitter, added latency, and GPU ms are `CONSOLE-PENDING` until the game is launched on the console by Ben on the TV; `:9127` is NOT required — portal deploy + log + screenshots).
- **Why selected:**
  - **D3D11 + clean runtime:** Unity Mono (`PE32+ x64`), verified rendering on Xbox Series S in [cuphead-720p-02512](proof/xbox-series-s-2026-11-28-cuphead-720p-02512.json) at `1280x720`, `anticheat=none`, all dependencies (`corefonts`, `vcrun2019`) already serviced, zero host/guest fault pattern in recent telemetry.
  - **Simple scene:** 2D layered hand-drawn sprites with fixed-corner card HUDs — ideal for isolating flow-only motion artifacts (ghosting, disocclusion smear, HUD text smear, edge shimmer) in `docs/tfx-artifact-catalog.md`.
  - **30fps-locked / GPU headroom note (provisional):** No title in `data/game-needs.json` or offline telemetry has both verified D3D11 console output and a proven native 30fps lock with headroom (`Ghost of Tsushima` has `frame_rate_cap=30` in `settings.cpp` but is D3D12; `Undertale` has a remaining host-fault pattern in telemetry). Cuphead runs ~60.1 presents/sec natively on Series S at 720p, so Phase 1 provisionally caps the guest at 30fps (`frame_rate_cap=30`) to provide half-rate GPU headroom for testing `30 -> 60` optical-flow generation.
- **Default safety:** `tfx_upscale` remains `false` by default; enable per-title only when testing Phase 1:

```ini
frame_rate_cap=30
tfx_upscale=1
tfx_mode=fsr1
tfx_internal_width=1280
tfx_internal_height=720
```

- **Phase 2 depth note (offline-proven, console-pending for this title):** the depth-disocclusion path is implemented and proven offline on a synthetic D3D11 scene (D24S8 depth DSV identified, disocclusion wake MAE 0.0000, reversed-Z == standard-Z). Whether Cuphead itself binds a usable scene depth view is `CONSOLE-PENDING` — if no depth view is bound the pipeline falls back to flow-only automatically (`depth_fallback_flow_only=1`, logged) and never pretends depth is working. HUD compositing is proven offline byte-identical (diff_px=0); Cuphead HUD detection precision on console is `CONSOLE-PENDING`.

## Contributing profiles

Submit the exact profile contents or sidecar values and where they belong.
Include the game edition, executable, engine, Tiramisu build and console or
dev host. Record the baseline and candidate results for boot, visible
output, input and any performance claims. Include a rollback that removes
only the tested override. [Contributor workflow](../CONTRIBUTING.md)
