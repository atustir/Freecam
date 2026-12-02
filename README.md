# Freecam (LeviLauncher native mod)

Detached camera for Minecraft Bedrock 1.26.x on Android, like the Java Edition freecam mods.
Toggle it on and the camera stays where it is and flies with your movement keys; toggle it off and the
view is back on the player. Fly speed is a slider in the mod menu, 1 to 100 blocks/sec.

Built on the same hook, signatures and layout detection as F5 Camera Noclip. Target: 1.26.66.1.

## Get the .so / .levipack from GitHub

1. Copy `Signatures.hpp` from your Noclip-cam repo over `src/Signatures.hpp` (the placeholder one stops the build on purpose).
2. Push this repo to GitHub (branch `main`). The **Build** workflow runs by itself; you can also start it from the Actions tab (Run workflow).
3. When it is green, open the run and download the **Freecam** artifact. It contains `libFreecam.so` and `Freecam.levipack`.
4. Optional: push a tag like `v1.0.0` and the same files are attached to a GitHub Release.
5. Import `Freecam.levipack` in LeviLauncher.

Build by hand: `xmake f -y -p android -a arm64-v8a -m release --ndk=/path/to/android-ndk-r28c` then `xmake -y`.
Output is in `build/android/arm64-v8a/release/`.

## Repo layout

```
.github/workflows/build.yml   GitHub Actions: NDK r28c + xmake, uploads the artifact
scripts/package_levipack.py   zips manifest.json + the library into a .levipack
src/main.cpp                  the mod
src/Signatures.hpp            byte patterns + offsets (copy yours over this)
xmake.lua                     build script
```

## Use in game

Every key starts unbound. Open the mod menu in game, find **Freecam**, and bind:

| Setting | What it does |
|---|---|
| Toggle Freecam | Turns the freecam on and off |
| Move Forward / Back | Flies along where you look (pitch included) |
| Move Left / Right | Sideways |
| Move Up / Down | Straight up / down (world Y) |
| Inside-Block View (experimental) | Draws block faces from behind while the freecam is on, to avoid the black screen inside blocks. Off at every start |
| Probe Player Rotation (debug) | Records data so the "player head stays still" feature can be built (see below). Does not change the game |
| Fly Speed (blocks/sec) | Slider, 1 - 100 |

## Known limits (v1.0.0)

- **The player still reacts to the game's own movement keys.** The mod does not block the game's input yet.
  Bind the freecam keys to keys the game does not use for walking (arrows, IJKL) and do not press WASD while it is on.
- Needs a keyboard; touch controls cannot fly the camera.
- Only what the game has loaded is visible: chunks beyond your render distance are empty, and the game's own culling still works from the player's position (untested far away).
- Inside solid blocks the screen goes black: the game only draws the outward side of block faces.
  The experimental **Inside-Block View** key switches that culling off (OpenGL ES only, installed the first time
  you press it). It is untested on a device. Faces between two solid blocks are never built by the game, so deep inside
  solid rock there may still be little or nothing to see, and the game may skip chunks it thinks are hidden.
  If the game runs on Vulkan the key does nothing. The diag file lines `graphics libraries loaded`, `GL hook set`
  and `cull face is now` show what happened.
- In first person your body is not drawn; switch to F5 first to see your player.
- **Looking around still turns the player's head and body.** The game applies your look input to the player, and the
  place where 1.26.66.1 stores that rotation is not known yet. The probe below finds it.
- The freecam is always off after a restart.

## Probe (to find where the game stores the player's look rotation)

1. Bind **Probe Player Rotation (debug)** in the Freecam menu.
2. Join a world in **first person**, with the freecam **off**, and stand still.
3. Press the probe key, then for about 10 seconds turn the view slowly all the way around and up and down.
4. The diag file says `probe finished`. Send `/storage/emulated/0/Download/Freecam-probe.bin` (about 1 MB) together
   with `Freecam-diag.txt`.

The probe only reads memory (the local player object and the objects it points to) and never writes to the game.
It refuses to run if the system call it needs for safe reads is blocked. Format of the file: see the comment above
`probeStep` in `main.cpp`.

## Diagnostics

The mod writes `diag.txt` next to its config.json and `/storage/emulated/0/Download/Freecam-diag.txt`.
Useful lines: `layout ...`, `key event: ...`, `freecam on at ...`, `FC ...`. Send that file if something is off.

## Credits

Batu (SmoothPerspective), RadiantByte (BedrockTools), LeviLauncher, LiteLDev. License: GPL-3.0.
AI-generated (Claude); you may modify and share it under the license above.
