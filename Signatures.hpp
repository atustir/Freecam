#pragma once
// ---------------------------------------------------------------------------------------------
// REPLACE THIS FILE with the Signatures.hpp from your F5 Camera Noclip project (Noclip-cam repo).
//
// It holds the three byte patterns (SetupCamera, MatrixTop, CameraDeps) taken from
// SmoothPerspective 1.0.0-hf4. They are not reproduced here on purpose: they have to be exactly the
// ones that already work for you on 1.26.52 and 1.26.66.1. Until the three PASTE_ lines below are
// replaced, the build stops with an error instead of producing a mod that silently does nothing.
//
// Names used by main.cpp:  f5nc::sig::{SetupCamera, MatrixTop, CameraDeps}
//                          f5nc::off::{OwnerBase, PointABase, PointBBase, ViewCopyBase}
// ---------------------------------------------------------------------------------------------
#include <cstddef>
#include <string_view>

namespace f5nc {

namespace sig {
constexpr std::string_view SetupCamera = "PASTE_SETUPCAMERA_PATTERN";
constexpr std::string_view MatrixTop = "PASTE_MATRIXTOP_PATTERN";
constexpr std::string_view CameraDeps = "PASTE_CAMERADEPS_PATTERN";
}  // namespace sig

// Camera object layout of 1.26.52 (from the 1.26.66.1 notes). main.cpp shifts these by -8 on
// 1.26.66.1 after reading the shift out of the game's own setupCamera code.
namespace off {
constexpr std::size_t OwnerBase = 0x1100;
constexpr std::size_t PointABase = 0x61c;
constexpr std::size_t PointBBase = 0x628;
constexpr std::size_t ViewCopyBase = 0xef0;
constexpr int MatrixZ = 14;
constexpr std::size_t OwnerSlot = 0x578;  // only used by the old perspective lookup (not by Freecam)
constexpr std::size_t InnerSlot = 0x3c8;  // same
}  // namespace off

namespace detail {
constexpr bool isPlaceholder(std::string_view pattern) { return pattern.substr(0, 6) == "PASTE_"; }
}  // namespace detail

static_assert(!detail::isPlaceholder(sig::SetupCamera) && !detail::isPlaceholder(sig::MatrixTop) &&
                  !detail::isPlaceholder(sig::CameraDeps),
              "src/Signatures.hpp still has the PASTE_ placeholders: copy Signatures.hpp from the Noclip-cam repo over it.");

}  // namespace f5nc
