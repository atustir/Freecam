#pragma once

#include <cstddef>
#include <string_view>

// Everything here was taken from SmoothPerspective 1.0.0-hf4 (by Batu). The mod is
// confirmed in game on Minecraft Bedrock 1.26.52 (Android arm64-v8a). All three patterns
// also match exactly once in the 1.26.66.1 library, and the camera field offsets below
// appear in that build's setupCamera. Patterns are copied byte for byte; "??" is a wildcard.

namespace f5nc::sig {

// void setupCamera(void* camera, void* renderContext, float)
// The game function that builds the third-person camera and its view matrix.
inline constexpr std::string_view SetupCamera =
    "FF 03 04 D1 EE 3B 00 FD ED 33 08 6D EB 2B 09 6D E9 23 0A 6D FD 7B 0B A9 FA 67 0C A9 F8 5F 0D A9 F6 57 0E A9 F4 4F 0F A9 FD C3 02 91 59 D0 3B D5 F3 03 00 AA E0 03 01 AA 28 17 40 F9 F7 03 01 AA";

// float* matrixTop(void* renderContext): returns the current view matrix (16 floats).
inline constexpr std::string_view MatrixTop =
    "0A ?? 42 A9 E8 03 00 AA 0B 04 40 F9 29 01 0A 8B";

// void cameraDeps(void* renderContext): SmoothPerspective calls this after it edits the
// matrix, so this mod does the same.
inline constexpr std::string_view CameraDeps =
    "FF 43 05 D1 FD 7B 11 A9 FC 93 00 F9 F6 57 13 A9 F4 4F 14 A9 FD 43 04 91 55 D0 3B D5 F3 03 00 AA A8 16 40 F9 A8 83 1F F8 ?? ?? ?? ?? E8 03 01 91 ?? ?? ?? ?? E0 07 42 AD 76 F2 04 91 E3 33 40 FD";

}  // namespace f5nc::sig

// Camera object offsets as they are in 1.26.52 (the base values). main.cpp reads the real
// ones out of setupCamera itself, because they differ between builds: in 1.26.66.1 every one
// of them is 8 bytes lower.
namespace f5nc::off {
inline constexpr std::size_t PointABase = 0x61c;      // float[3]
inline constexpr std::size_t PointBBase = 0x628;      // float[3]; |B - A| is the camera distance
inline constexpr std::size_t OwnerBase = 0x1100;     // pointer used to read the perspective
inline constexpr std::size_t OwnerSlot = 0x578;      // vtable byte offset: owner -> inner
inline constexpr std::size_t InnerSlot = 0x3c8;      // vtable byte offset: inner -> int perspective
inline constexpr std::size_t ViewCopyBase = 0xef0;   // game's copy of the view matrix z translation
inline constexpr std::size_t MatrixZ = 14;           // index of the z translation in the matrix
}  // namespace f5nc::off
