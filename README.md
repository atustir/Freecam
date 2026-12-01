# Freecam (LeviLauncher native mod)

Detached camera for Minecraft Bedrock 1.26.x, like the Java Edition freecam mods.
Toggle it on, the camera stays where it is and flies with your movement keys. Toggle it off and the
view is back on the player. Fly speed is a slider in the mod menu, 1 to 100 blocks/sec.

Built on the same hook, signatures and layout detection as F5 Camera Noclip. Target: 1.26.66.1
(also expected to work wherever F5 Camera Noclip works, since it uses the same three signatures).

## Setup in the mod menu (first time)

Every key starts unbound. Open the mod menu in game, find **Freecam**, and bind:

| Setting | What it does |
|---|---|
| Toggle Freecam | Turns the freecam on and off |
| Move Forward / Back | Flies along where you look (pitch included) |
| Move Left / Right | Sideways |
| Move Up / Down | Straight up / down (world Y) |
| Fly Speed (blocks/sec) | Slider, 1 - 100 |

Mouse look turns the camera as usual. Diagonals are not faster than straight lines.

## Known limits (v1.0.0)

- **The player still reacts to the game's own movement keys.** The mod does not block the game's
  input yet. Bind the freecam movement keys to keys the game does not use for walking (for example
  the arrow keys or IJKL), and do not press WASD while the freecam is on. Blocking the player's input
  needs the move-input function from libminecraftpe.so 1.26.66.1, which is not in the notes yet.
- Touch controls cannot fly the camera; the mod menu keys need a keyboard.
- The camera only sees what the game has loaded and draws: chunks beyond your render distance are empty.
- The game's own culling still works from the player's position, so parts of the world can be missing
  when the freecam is far from the player (untested).
- Inside solid blocks the screen goes black (no faces are drawn from inside a block), same as F5 Camera Noclip.
- In first person your own body is not drawn. Switch to F5 first if you want to see your player.
- Not saved on purpose: the freecam is always off after a restart.

## Build

1. Copy this folder's `main.cpp` and `package_levipack.py` into the F5 Camera Noclip project (or a copy of it),
   next to its existing `Signatures.hpp` (used unchanged) and `xmake.lua`.
2. In `xmake.lua` (and the GitHub Actions workflow) rename the target from `F5CameraNoclip` to `Freecam`,
   so the build produces `libFreecam.so`. Everything else stays the same.
3. Build with xmake + NDK r28c as before, then package:

```
python package_levipack.py --library <path>/libFreecam.so --output Freecam-1.0.0.levipack
```

The manifest entry uses the file name of the library you pass, so a different target name also works.

## Diagnostics

The mod writes `diag.txt` next to its config.json and `/storage/emulated/0/Download/Freecam-diag.txt`.
Useful lines: `layout ...` (camera layout found), `key event: ...` (what the mod menu reports for
key presses and releases), `freecam on at ...`, and `FC ...` position samples.
If something is off, send that file.

## Credits

Batu (SmoothPerspective), RadiantByte (BedrockTools), LeviLauncher, LiteLDev. License: GPL-3.0.
This mod is AI-generated (Claude); you may modify and share it under the license above.
