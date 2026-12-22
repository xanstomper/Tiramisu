# Xbox renderer for the web

Pinned source [xanstomper/Tiramisu f046040](https://github.com/xanstomper/Tiramisu/tree/f046040ce84319f6b833b5864676d0b38d9d4f09/src/host).

The TV dashboard is implemented in C++ with Direct2D and DirectWrite. The HTML pages are separate network tools. The standalone React dashboard preview is also independent. This module compiles the TV screen functions, rather than mounting the standalone dashboard.

* renderer.inc contains the actual draw_home_screen, draw_library_screen and draw_settings_screen functions, plus shelf and grid geometry, menu navigation, settings meter and controller prompts from ui.cpp. The top navigation is cut at the status block, where the browser supplies a local clock, mark and Wi-Fi glyph. Wide printf placeholders are adapted to WASI.
* types.inc and defaults.inc compile the runtime's game and setting types, settings navigator, help text, menu groups, choices, nine theme definitions and Appearance row setup. dashboard_icons.inl contains the original Fluent paths.
* adapter.cpp binds browser inputs to sample hardware state and forwards the drawing primitives and animation timings to dist/display.js. The browser implements Canvas drawing, text measurement, highlights and ambient backgrounds. These can differ from Direct2D. Hit-testing for covers and top-level tabs uses the compiled layouts. Settings changes are local to this preview.
* Only Home, Library and Settings → Appearance are exposed. No Windows runtime, game, console filesystem, Steam login, device storage or telemetry is connected. The Motion editor action plays a recording from docs/showcase/animations-editor.gif. The actual startup animation and other console actions aren't executed.
* dist/media/native contains fallback captures rendered by the same WASM build. These are used when WebAssembly is blocked. The app and icon licenses are included under dist/media.

Rebuild using WASI SDK 25 and Python 3. In this folder set WASI_SDK_PATH to your SDK directory, then run ./build and copy launcher.wasm to ../dist/media/launcher.wasm. extract.py fetches the pinned sources if missing. Keep their line ranges pinned when regenerating. To compile the checked-in includes offline, run the compiler command from build without the extraction step. Run node tests/wasm.cjs from the website root after installing the development dependencies documented there.
