# Tiramisu — troubleshooting

## Staging / deploy

- **"32-bit exe refused"** — Tiramisu runs PE32+ only. There is no 32-bit path yet.
- **Install fails with 401** — check credentials in `~/.hermes/.env` / dashboard login
  (`admin` / `terminus` by default). `devportal.py` prints the portal's response.
- **Connect error prints `ERROR: …`** — the portal is unreachable or TLS failed.
  Confirm `XBOX_IP`/portal URL and that the device is in Dev Mode.
- **Install says "successfully installed" but the app shows 0 MB and never launches, or launch shows Xbox error `0x8004090A`** — this is the stale-registration shape: the console keeps a previous failed install entry, so the new deployment reports success while the payload was never unpacked. The released 0.2.45.0 archive itself was checked offline (signature matches `dev.cer`; manifest, assets and Mono payload are present), so remove the console-side shell instead of reinstalling over it:
  1. Back up saves (Saves & Support → Backup Saves), then uninstall Tiramisu from Device Portal. Removing the package wipes LocalState.
  2. Restart the console from Dev Home, then install the `.msix` + `.cer` fresh. Do not install the same version twice over itself; Dev Mode refuses that and can leave the 0 MB shell. Use a newer version or uninstall first.
  3. From a PC, `WinAppDeployCmd uninstall` the package, then install. Never run pasted PowerShell one-liners from strangers that download and execute remote scripts — that is not a fix, it is remote code execution.
  4. `tools/deploy.sh install` and `tools/console.py install` now read the uploaded MSIX identity and require the new package to appear in `/api/app/packagemanager/packages` after the state endpoint says success. A stale state answer exits non-zero with `stale/0 MB registration`, not `INSTALL OK`. `DP_FORCE_REINSTALL=1` / `--replace` removes the same version first (LocalState is wiped).
  Build-side assertions live in `tools/check_package_layout.py`: manifest identity/assets, real PE32+ GUI executable, no symlinks or zero-byte files, and real Mono facades. They run from `build-host.sh`, `pack.sh` (layout and packed MSIX round-trip), and the offline gate.
- **Missing game directory after stage** — `game-stage.py` records `staging.json`;
  re-run with `--set key=value` to write `tiramisu.profile.ini`.

## Runtime

- **Celeste audio is loud noise / crashes when a level opens** — fixed in
  master (ships in the next release): the XAudio2 bridge read
  bits-per-sample from the wrong WAVEFORMATEX word, so float voices reached
  the mixer as 16-bit — full-scale noise, reading past the submitted buffer.
  If audio is still wrong on the next release, file an issue with the console
  log.
- **Crash on launch** — check the local log (always written). Named refusal
  messages in the log point at the failing bridge; file an issue with the log
  excerpt (no PII).
- **D3D12 title fails to render** — only the triangle gate is proven; real
  draw paths may be unimplemented. See `docs/known-issues.md`.

## Build / dev

- **`build-test.sh` fails at §34 (settings)** — `settings.cpp` must not reference
  the engine; push FSB-decode state from `main.cpp` instead.
- **Stale `tests/out/libtrt.a`** — the gate starts with `rm -rf trt_objs libtrt.a`;
  a killed run leaves it missing. Re-run the gate.
- **`TRT_JOBS>=3` OOMs** — use `TRT_JOBS=2`.
- **Matrix out of date** — run `tools/title-matrix.py --check`; regenerate with
  `tools/title-matrix.py` after adding a row to `docs/proof/titles.json`.