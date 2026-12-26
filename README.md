# Freecam (LeviLauncher native mod)

Detached camera for Minecraft Bedrock **1.26.70.3** on Android, like the Java Edition freecam mods.
While it is on, your own player stays visible where you left it, with a cracked crystal look.

## Build
Upload all files to the repo (branch `main`). The **Build** action makes `Freecam.levipack`; import it in LeviLauncher.

## Settings (mod menu > Freecam)
| Setting | Default |
|---|---|
| Keys: toggle, move, up/down | unbound, bind them first |
| Fly Speed | 10 blocks/s (1 - 100) |
| Show Your Player In Freecam | on |
| Crack Look | on |
| Crack Colour / Crack Fade Colour | #35F2D0 / #7A5CFF |
| Body Colour / Opacity | #0A1F2E / 0.45 (0 = normal skin between the cracks) |
| Animate Cracks | on (turn off if FPS drops) |

## How the fake player works
The game is told it is in third person, so it draws your real body with all its animations. Only the
skin texture is swapped (OpenGL ES), so other players see nothing. If the texture cannot be swapped,
a plain colour tint is used after a few seconds.

## Known limits
- Not confirmed on a device yet. If something is wrong, send `Download/Freecam-diag.txt`.
- Opacity covers the skin with the body colour; it does not make the body see-through.
- Armour and held items keep their normal look.
- The player still reacts to the game's own movement keys, so bind freecam movement to other keys.
- Touch controls cannot fly the camera (keyboard needed).

## Credits
- **F5 Camera Noclip / SmoothPerspective** (Batu): camera hook, signatures, layout detection.
- **[BedrockTools](https://github.com/QYCottage/BedrockTools)** (RadiantByte, MIT): signatures, third-person forcing, look freeze (from Freelook), skin offsets.
- **[preloader-android](https://github.com/LiteLDev/preloader-android)** (LiteLDev / LeviLauncher): mod SDK.
- **nlohmann/json**.

License: GPL-3.0. AI-generated (Claude). Third-party notices: `THIRD_PARTY_LICENSES.md`.
