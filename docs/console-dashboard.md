# Tiramisu dashboard 0.2.63

## Find a game

On Home, press **A** to launch or install the selected game. **Y** opens Details.
On Home and the Games view in Library, **left stick click** or **F3** also opens Details.
With a pointer, select a tile and click it again to see Details. The Play button still launches directly.

Press **Menu** or **F2**, or click the mascot, to open the quick menu. Choose from up to
three recently played titles, Steam Friends, Downloads, Audio, Performance, Appearance
and power instructions. **B** or **Esc** backs out. The system owns the Xbox button and
console power actions. In a running game the existing in-game menu shortcuts still apply.

## Details

- Manage opens the selected game's Library inspector. Input mode shows the configured input
  mapping. It does not certify gamepad support.
- Play time counts visible sessions from the first successful presentation. Time and local
  Steam achievement summaries are saved on return to the dashboard. Activity starts with
  this build. Hidden and suspended time is excluded. The latest unlock is taken from the
  game's local Steam bridge when an identifiable app reports data.
- Media appears with a resolved Steam app ID. Opening it requests up to four preview images
  from Steam. The QR code opens the game's Steam page for trailers on another device.
- Frame artwork lets you adjust the crop per title. Use the D-pad or arrows, X to center,
  A to save, or Back to discard. Only the axis that overflows the display changes visibly.
  Framing and activity are stored together in LocalState in `dashboard_activity.txt`.
- For custom still artwork, place `hero.jpg` or `hero.png` in the game folder before scanning.

## Preferences

- Appearance controls the artwork crop motion, sampling of accent colors, dimming, and
  idle gallery. After 15 seconds of inactivity on full-screen Home, controls fade to reveal
  the selected game's artwork, logo and clock. A wake press is consumed. Background
  animation must be enabled for artwork motion. Reduced motion disables panning and fades.
- Enable both Controller vibration and Navigation vibration under Input for short focus
  pulses. Navigation vibration defaults to off.
- Audio offers Glass, Velvet and Silent. Silent covers UI sounds and startup audio.
- Under Appearance, enable Play startup animation for the 1.35-second logo and chord.
  Disable Short startup to play the full movie. An optional `LocalState/startup.tanim`
  takes priority over the packaged movie. Use the same TANM format as the bundled intro.
  The long movie has a 64 MiB limit and supports up to 2400 frames.
