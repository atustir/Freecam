// Freecam - LeviLauncher (Android) native mod for Minecraft Bedrock 1.26.x
//
// A detached camera like the Java Edition freecam mods: press the toggle key and the camera
// stays where it is while you fly it around with the movement keys. Press the toggle key
// again and the view snaps back to the player. The fly speed is a slider (1 - 100 blocks/s).
//
// How it works: the hook, the three signatures and the camera layout detection are the same
// as in the F5 Camera Noclip mod (they come from SmoothPerspective 1.0.0-hf4). After the game's
// own setupCamera() has run, the view matrix is a pure rotation (the world is drawn relative to
// the camera). The mod keeps its own world position for the free camera, works out how far that
// is from where the game put the camera, and adds that offset to the translation column of the
// view matrix (and to the game's copy of it).
//
// The one other thing it touches: player+kPlayerRotationPtrOffset (found by the debug probe
// further down) is a pointer to the player's rotation (pitch/yaw + the previous-tick pair used
// for interpolation). setupCamera reads this to build the view matrix, and the player model's
// own rendering reads it too - that's why turning the freecam used to turn the player's body and
// head. The fix: snapshot those 4 floats when freecam turns on, then write that snapshot straight
// back every frame right after the original setupCamera() runs. The view matrix still gets this
// frame's turn (so the freecam keeps looking around freely); the player's own copy gets stomped
// back to the snapshot before anything else reads it, so the body/head stay still.
//
// Signatures.hpp (namespace f5nc) sits next to this file; it holds the byte patterns and offsets.

#include "Signatures.hpp"

#include <pl/Logger.hpp>
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

#include <nlohmann/json.hpp>

#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr const char *kModuleId = "freecam.detached";
constexpr const char *kLibrary = "libminecraftpe.so";
constexpr std::string_view kKeySpeed = "speed";
constexpr float kMinSpeed = 1.0f;     // blocks per second
constexpr float kMaxSpeed = 100.0f;
constexpr float kDefaultSpeed = 10.0f;

constexpr float kMaxStep = 0.1f;      // longest frame time that is used for movement (seconds)
constexpr float kRestartGap = 2.0f;   // no camera call for this long = world was left, start over
constexpr float kTeleportDistance = 64.0f;  // the game camera jumped this far = player teleported
constexpr long long kPulseMs = 200;   // see isHeld()

// One entry per key in the mod menu. Order matters: kToggle first.
enum Slot : int { kToggle, kForward, kBack, kLeft, kRight, kUp, kDown, kInside, kProbe, kSlotCount };
constexpr std::string_view kSlotId[kSlotCount] = {"toggle", "forward", "back", "left", "right", "up", "down", "inside",
                                                  "probe"};
constexpr const char *kSlotLabel[kSlotCount] = {"Toggle Freecam", "Move Forward", "Move Back", "Move Left",
                                                "Move Right",     "Move Up",      "Move Down",
                                                "Inside-Block View (experimental)",
                                                "Probe Player Rotation (debug)"};

// ---- state ----------------------------------------------------------------
std::atomic_bool gRuntimeEnabled{false};  // mod enabled in LeviLauncher
std::atomic_bool gMaster{true};           // module switch in the mod menu
std::atomic_bool gFreecamOn{false};       // flipped by the toggle key, never saved
std::atomic<float> gSpeed{kDefaultSpeed};
std::atomic_int gKeyCode[kSlotCount];     // 0 = unbound
std::atomic_bool gHeld[kSlotCount];
std::atomic<long long> gPressedAtMs[kSlotCount];
std::atomic_bool gSawRelease{false};

std::string gModId;
std::filesystem::path gConfigPath;
std::mutex gConfigMutex;

std::atomic_bool gGameLoaded{false};
std::atomic_bool gInstalled{false};
std::mutex gInstallMutex;
thread_local bool gInsideDlopenResolve = false;

using SetupCameraFn = void (*)(void *, void *, float);
using MatrixTopFn = float *(*)(void *);
using CameraDepsFn = void (*)(void *);
using DlopenFn = void *(*)(const char *, int);

SetupCameraFn gSetupCameraOriginal = nullptr;
MatrixTopFn gMatrixTop = nullptr;
CameraDepsFn gCameraDeps = nullptr;
DlopenFn gDlopenOriginal = nullptr;

pl::log::Logger &logger() { return pl::log::Logger::getOrCreate("Freecam"); }

bool effectActive() {
  return gRuntimeEnabled.load(std::memory_order_relaxed) && gMaster.load(std::memory_order_relaxed) &&
         gFreecamOn.load(std::memory_order_relaxed);
}

long long nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int slotFor(std::string_view key) {
  for (int i = 0; i < kSlotCount; ++i) {
    if (key == kSlotId[i]) return i;
  }
  return -1;
}

void releaseAllKeys() {
  for (int i = 0; i < kSlotCount; ++i) gHeld[i].store(false, std::memory_order_relaxed);
}

// Is a movement key down right now? If the mod menu never reports a key release (not seen so far,
// but it cannot be tested here), a press only counts as a short pulse so the camera cannot get
// stuck flying; key repeat then keeps refreshing it while the key is held.
bool isHeld(int slot) {
  if (!gHeld[slot].load(std::memory_order_relaxed)) return false;
  if (gSawRelease.load(std::memory_order_relaxed)) return true;
  return nowMs() - gPressedAtMs[slot].load(std::memory_order_relaxed) < kPulseMs;
}

// ---- config file ----------------------------------------------------------
void saveConfig() {
  std::lock_guard lock(gConfigMutex);
  if (gConfigPath.empty()) return;
  try {
    nlohmann::json j;
    j["master"] = gMaster.load();
    j["speed"] = gSpeed.load();
    for (int i = 0; i < kSlotCount; ++i) j["key_" + std::string(kSlotId[i])] = gKeyCode[i].load();
    std::error_code ec;
    std::filesystem::create_directories(gConfigPath.parent_path(), ec);
    std::ofstream out(gConfigPath, std::ios::trunc);
    out << j.dump(2);
  } catch (...) {
  }
}

void loadConfig() {
  std::lock_guard lock(gConfigMutex);
  if (gConfigPath.empty()) return;
  try {
    std::ifstream in(gConfigPath);
    if (!in) return;
    const auto j = nlohmann::json::parse(in);
    if (j.contains("master") && j["master"].is_boolean()) gMaster = j["master"].get<bool>();
    if (j.contains("speed") && j["speed"].is_number()) {
      gSpeed = std::clamp(j["speed"].get<float>(), kMinSpeed, kMaxSpeed);
    }
    for (int i = 0; i < kSlotCount; ++i) {
      const std::string name = "key_" + std::string(kSlotId[i]);
      if (j.contains(name) && j[name].is_number_integer()) gKeyCode[i] = j[name].get<int>();
    }
  } catch (...) {
  }
}

// ---- helpers --------------------------------------------------------------
template <typename T>
T *field(void *base, std::size_t byteOffset) {
  return reinterpret_cast<T *>(static_cast<char *>(base) + byteOffset);
}

std::uintptr_t gBase = 0;  // load address of libminecraftpe.so

std::uintptr_t rel(const void *p) {
  const auto v = reinterpret_cast<std::uintptr_t>(p);
  return (gBase && v >= gBase) ? v - gBase : v;
}

// ---- diagnostics ----------------------------------------------------------
// Every line goes to the log and to a text file (diag.txt next to config.json, and a copy in
// the Download folder when the app is allowed to write there), so it can be sent for analysis.
std::atomic_int gDiagLines{0};

void diag(const char *text) {
  logger().error("DIAG: {}", std::string(text));
  if (gDiagLines.fetch_add(1) > 400) return;
  const auto append = [&](const std::string &path) {
    if (FILE *file = std::fopen(path.c_str(), "a")) {
      std::fputs(text, file);
      std::fputc('\n', file);
      std::fclose(file);
    }
  };
  if (!gConfigPath.empty()) append((gConfigPath.parent_path() / "diag.txt").string());
  append("/storage/emulated/0/Download/Freecam-diag.txt");
}

// ---- safe memory access ---------------------------------------------------
bool safeRead(const void *address, void *out, std::size_t size) {
  if (!address) return false;
  struct iovec local{out, size};
  struct iovec remote{const_cast<void *>(address), size};
  const long got = syscall(SYS_process_vm_readv, getpid(), &local, 1UL, &remote, 1UL, 0UL);
  if (got == static_cast<long>(size)) return true;
  if (got >= 0 || errno == EFAULT) return false;
  if (errno != ENOSYS && errno != EPERM) return false;
  const auto value = reinterpret_cast<std::uintptr_t>(address);  // syscall unavailable here
  if (value < 0x10000 || (value & 0x3) != 0) return false;
  std::memcpy(out, address, size);
  return true;
}

bool safeWrite(void *address, const void *in, std::size_t size) {
  if (!address) return false;
  struct iovec local{const_cast<void *>(in), size};
  struct iovec remote{address, size};
  const long put = syscall(SYS_process_vm_writev, getpid(), &local, 1UL, &remote, 1UL, 0UL);
  if (put == static_cast<long>(size)) return true;
  if (put >= 0 || errno == EFAULT) return false;
  if (errno != ENOSYS && errno != EPERM) return false;
  const auto value = reinterpret_cast<std::uintptr_t>(address);
  if (value < 0x10000 || (value & 0x3) != 0) return false;
  std::memcpy(address, in, size);
  return true;
}

std::uintptr_t gCodeLow = 0, gCodeHigh = 0;  // executable part of libminecraftpe.so
std::uintptr_t gModLow = 0, gModHigh = 0;    // the whole library

int collectModule(struct dl_phdr_info *info, size_t, void *) {
  if (!info->dlpi_name || !std::strstr(info->dlpi_name, kLibrary)) return 0;
  gBase = info->dlpi_addr;
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD) continue;
    const std::uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
    const std::uintptr_t hi = lo + ph.p_memsz;
    if (!gModLow || lo < gModLow) gModLow = lo;
    if (hi > gModHigh) gModHigh = hi;
    if (ph.p_flags & PF_X) {
      if (!gCodeLow || lo < gCodeLow) gCodeLow = lo;
      if (hi > gCodeHigh) gCodeHigh = hi;
    }
  }
  return 1;
}

bool inGameCode(const void *address) {
  const auto value = reinterpret_cast<std::uintptr_t>(address);
  return gCodeLow && value >= gCodeLow && value < gCodeHigh;
}

// ---- layout detection -----------------------------------------------------
// The camera object is laid out differently in different game builds: between 1.26.52 and
// 1.26.66.1 the fields moved by 8 bytes. Instead of trusting a fixed number, the offsets are
// read out of the game's own setupCamera code (same method as the F5 Camera Noclip mod).
std::size_t gViewCopyOffset = 0;  // where setupCamera keeps its copy of the view matrix z (element 14)
std::size_t gOwnerOffset = 0;
std::size_t gPointAOffset = 0;    // camera world position (x, y, z floats)
std::size_t gPointBOffset = 0;

constexpr std::size_t kViewMatrixZ = 0x38;  // byte offset of element 14 inside a 4x4 float matrix

bool detectLayout(std::uintptr_t setupCamera) {
  const auto *code = reinterpret_cast<const std::uint32_t *>(setupCamera);
  constexpr std::size_t kWords = 0x700 / 4;

  std::size_t pairOffset = 0;   // from:  ldr s<n>, [x21, #0x38] ; str s<n>, [x19, #offset]
  std::size_t ownerOffset = 0;  // from:  ldr x<n>, [x19, #0x1100 or 0x10f8]
  for (std::size_t i = 0; i + 1 < kWords; ++i) {
    const std::uint32_t w = code[i];
    if (!pairOffset && (w & 0xFFC003E0u) == (0xBD400000u | (21u << 5)) &&
        ((w >> 10) & 0xFFFu) == (0x38u / 4u)) {
      const std::uint32_t n = code[i + 1];
      if ((n & 0xFFC003E0u) == (0xBD000000u | (19u << 5)) && (n & 0x1Fu) == (w & 0x1Fu)) {
        pairOffset = ((n >> 10) & 0xFFFu) * 4u;
      }
    }
    if (!ownerOffset && (w & 0xFFC003E0u) == (0xF9400000u | (19u << 5))) {
      const std::size_t imm = ((w >> 10) & 0xFFFu) * 8u;
      if (imm == f5nc::off::OwnerBase || imm == f5nc::off::OwnerBase - 8) ownerOffset = imm;
    }
  }
  if (!ownerOffset) return false;

  const std::size_t shift = ownerOffset - f5nc::off::OwnerBase;  // 0 or -8 (wraps, still exact)
  gOwnerOffset = ownerOffset;
  gPointAOffset = f5nc::off::PointABase + shift;
  gPointBOffset = f5nc::off::PointBBase + shift;
  gViewCopyOffset = (pairOffset >= 0xE00 && pairOffset <= 0x1000) ? pairOffset
                                                                   : f5nc::off::ViewCopyBase + shift;
  char line[200];
  std::snprintf(line, sizeof(line), "layout owner=%#zx pointA=%#zx pointB=%#zx viewCopy=%#zx (pair=%#zx)",
                gOwnerOffset, gPointAOffset, gPointBOffset, gViewCopyOffset, pairOffset);
  diag(line);
  return gViewCopyOffset >= 0xE00 && gViewCopyOffset <= 0x1000 && (gViewCopyOffset & 3) == 0;
}

// ---- camera math ----------------------------------------------------------
// The game's view matrix is column-major. Read as rows of the 3x3 part: row 0 (elements 0, 4, 8)
// is the camera's right axis in world space, row 1 (1, 5, 9) is up, row 2 (2, 6, 10) points
// backwards, so the camera looks along minus row 2. Elements 12..14 are the translation.

// Moves `pos` by `distance` blocks along the requested direction. forward/strafe/vertical are
// -1, 0 or 1. Forward follows the look direction including pitch, strafing is sideways, up and
// down are along the world Y axis. Diagonals are normalised so they are not faster.
void stepFreecam(const float *matrix, float forward, float strafe, float vertical, float distance, float *pos) {
  const float v[3] = {
      -matrix[2] * forward + matrix[0] * strafe,
      -matrix[6] * forward + matrix[4] * strafe + vertical,
      -matrix[10] * forward + matrix[8] * strafe,
  };
  const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  if (!(length > 1.0e-6f)) return;
  const float scale = distance / std::max(length, 1.0f);
  for (int i = 0; i < 3; ++i) pos[i] += v[i] * scale;
}

// Translation that makes the view act as if the camera had moved by `offset` (world space)
// from where the matrix was built:  t = -R * offset.
void viewTranslation(const float *matrix, const float *offset, float *out) {
  for (int i = 0; i < 3; ++i) {
    out[i] = -(matrix[i] * offset[0] + matrix[4 + i] * offset[1] + matrix[8 + i] * offset[2]);
  }
}

// ---- experimental: draw faces from inside blocks ----------------------------
// Why the screen goes black inside a block: the game only draws the outward side of each block face
// (back-face culling), and from inside a block every face points away from the camera. With culling
// switched off those faces are drawn from behind. The mod does that by wrapping glEnable/glDisable of
// the OpenGL ES library, and only while the freecam AND the "Inside-Block View" key are both on.
//
// What this cannot do: faces between two solid blocks are never built by the game, so deep inside
// solid rock there may still be nothing to see, and the game may skip whole chunks it thinks are not
// visible. It is a best effort and it is untested on a real device; the diag file says what happened.
// If the game uses Vulkan instead of OpenGL ES the key does nothing (the diag file says so).
constexpr unsigned kGlCullFace = 0x0B44;  // GL_CULL_FACE
using GlCapFn = void (*)(unsigned);
using GlIsEnabledFn = unsigned char (*)(unsigned);

std::atomic_bool gInsideView{false};  // flipped by the Inside-Block View key, never saved
std::atomic_bool gGlTried{false};
std::atomic_bool gGlReady{false};     // the OpenGL hooks are in place
GlIsEnabledFn gGlIsEnabled = nullptr;
std::atomic_int gGlSyncs{0};

// OpenGL state belongs to a context, and a context belongs to a thread, so what the game asked for
// is remembered per thread.
thread_local bool tKnown = false;      // do we know whether the game wants culling on this thread?
thread_local bool tWantsCull = true;   // what the game last asked for
thread_local bool tForcedOff = false;  // we have switched culling off on this thread

bool noCullWanted() {
  return gGlReady.load(std::memory_order_relaxed) && gInsideView.load(std::memory_order_relaxed) && effectActive();
}

template <int N>
struct GlCull {
  static inline GlCapFn enableOrig = nullptr;
  static inline GlCapFn disableOrig = nullptr;

  // Brings the real cull-face state in line with what is wanted. Runs inside every glEnable /
  // glDisable call, i.e. on the thread that owns the GL context, so calling GL here is safe.
  static void sync() {
    const bool wantOff = noCullWanted();
    if (wantOff == tForcedOff) return;
    if (wantOff) {
      if (!tKnown && gGlIsEnabled) {
        tWantsCull = gGlIsEnabled(kGlCullFace) != 0;
        tKnown = true;
      }
      if (disableOrig) disableOrig(kGlCullFace);
      tForcedOff = true;
    } else {
      if (tWantsCull && enableOrig) enableOrig(kGlCullFace);
      tForcedOff = false;
    }
    if (gGlSyncs.fetch_add(1) < 6) {
      char line[100];
      std::snprintf(line, sizeof(line), "cull face is now %s (game wants it %s)", wantOff ? "OFF" : "back to game",
                    tWantsCull ? "on" : "off");
      diag(line);
    }
  }

  static void enableDetour(unsigned cap) {
    if (cap == kGlCullFace) {
      tWantsCull = true;
      tKnown = true;
      if (noCullWanted()) {  // swallow the request, culling stays off
        if (!tForcedOff) sync();
        return;
      }
    }
    if (enableOrig) enableOrig(cap);
    sync();
  }

  static void disableDetour(unsigned cap) {
    if (cap == kGlCullFace) {
      tWantsCull = false;
      tKnown = true;
    }
    if (disableOrig) disableOrig(cap);
    sync();
  }
};

struct GraphicsScan {
  bool gles = false, egl = false, vulkan = false;
};

int scanGraphics(struct dl_phdr_info *info, size_t, void *data) {
  auto *scan = static_cast<GraphicsScan *>(data);
  if (!info->dlpi_name) return 0;
  if (std::strstr(info->dlpi_name, "libGLESv")) scan->gles = true;
  if (std::strstr(info->dlpi_name, "libEGL")) scan->egl = true;
  if (std::strstr(info->dlpi_name, "libvulkan")) scan->vulkan = true;
  return 0;
}

template <int N>
bool hookGlPair(void *enable, void *disable) {
  const int a = pl::memory::hook(enable, reinterpret_cast<void *>(&GlCull<N>::enableDetour),
                                 reinterpret_cast<void **>(&GlCull<N>::enableOrig));
  const int b = pl::memory::hook(disable, reinterpret_cast<void *>(&GlCull<N>::disableDetour),
                                 reinterpret_cast<void **>(&GlCull<N>::disableOrig));
  char line[100];
  std::snprintf(line, sizeof(line), "GL hook set %d: glEnable=%d glDisable=%d (0 = ok)", N, a, b);
  diag(line);
  return a == 0 && b == 0;
}

// Installed the first time the key is pressed, never at startup, so nothing changes for people who
// do not use it. Returns false if the game does not use OpenGL ES or the hooks could not be placed.
bool installGlHooks() {
  static std::mutex mutex;
  std::lock_guard lock(mutex);
  if (gGlTried.load()) return gGlReady.load();
  gGlTried.store(true);

  GraphicsScan scan;
  dl_iterate_phdr(scanGraphics, &scan);
  char line[160];
  std::snprintf(line, sizeof(line), "graphics libraries loaded: OpenGL ES=%d EGL=%d Vulkan=%d", scan.gles, scan.egl,
                scan.vulkan);
  diag(line);
  if (!scan.gles) {
    diag("OpenGL ES is not loaded, so the game is probably on Vulkan: inside-block view is not available");
    return false;
  }

  void *gles = dlopen("libGLESv3.so", RTLD_NOW | RTLD_NOLOAD);
  if (!gles) gles = dlopen("libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
  void *egl = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
  if (!gles) {
    diag("could not open the OpenGL ES library");
    return false;
  }
  using EglGetProcFn = void *(*)(const char *);
  const auto eglGet = egl ? reinterpret_cast<EglGetProcFn>(dlsym(egl, "eglGetProcAddress")) : nullptr;

  gGlIsEnabled = reinterpret_cast<GlIsEnabledFn>(dlsym(gles, "glIsEnabled"));
  void *enableA = dlsym(gles, "glEnable");
  void *disableA = dlsym(gles, "glDisable");
  // The game may fetch the functions through eglGetProcAddress, which can return other entry points.
  void *enableB = eglGet ? eglGet("glEnable") : nullptr;
  void *disableB = eglGet ? eglGet("glDisable") : nullptr;
  if (enableB == enableA) enableB = nullptr;
  if (disableB == disableA) disableB = nullptr;
  std::snprintf(line, sizeof(line), "GL entry points: lib %p/%p, egl %p/%p, glIsEnabled %p", enableA, disableA,
                enableB, disableB, reinterpret_cast<void *>(gGlIsEnabled));
  diag(line);

  bool any = false;
  if (enableA && disableA) any = hookGlPair<0>(enableA, disableA) || any;
  if (enableB && disableB) any = hookGlPair<1>(enableB, disableB) || any;
  gGlReady.store(any);
  diag(any ? "inside-block view is ready" : "inside-block view could not be set up");
  return any;
}

// ---- player / rotation lookup -----------------------------------------------
// Found via the probe below: player+kPlayerRotationPtrOffset is a pointer to the rotation
// component (4 floats: pitch, yaw, pitchOld, yawOld - the pair the game uses to interpolate
// the rendered body/head between ticks). Freezing all 4 while freecam is on keeps the player
// visually still even though setupCamera (and so the freecam view) keeps turning, because the
// original setupCamera call already captured this frame's turn into the view matrix before the
// freeze write below runs.
constexpr std::size_t kClientInstancePlayerSlot = 0x130;  // ClientInstance::getLocalPlayer in 1.26.66.1
constexpr std::size_t kPlayerRotationPtrOffset = 0x238;   // 1.26.66.1
constexpr std::size_t kPlayerRotationBytes = 16;

void *resolveLocalPlayer(void *camera) {
  void *owner = nullptr;
  void **vtable = nullptr;
  void *playerFn = nullptr;
  if (!safeRead(field<void *>(camera, gOwnerOffset), &owner, sizeof(owner)) || !owner) return nullptr;
  if (!safeRead(owner, &vtable, sizeof(vtable)) || !vtable) return nullptr;
  if (!safeRead(field<void *>(vtable, kClientInstancePlayerSlot), &playerFn, sizeof(playerFn)) ||
      !inGameCode(playerFn)) {
    return nullptr;
  }
  return reinterpret_cast<void *(*)(void *)>(playerFn)(owner);
}

void *resolvePlayerRotation(void *camera) {
  void *player = resolveLocalPlayer(camera);
  if (!player) return nullptr;
  void *rot = nullptr;
  if (!safeRead(field<void *>(player, kPlayerRotationPtrOffset), &rot, sizeof(rot))) return nullptr;
  return rot;
}

// ---- debug probe: dumps player memory so new offsets can be found this way --
// When the Probe key is pressed it records, 32 times over about ten seconds: the first 0x1800
// bytes of the local player object, the first 0x80 bytes of every object those bytes point to,
// and the rotation part of the view matrix. Everything goes to Freecam-probe.bin and is
// analysed offline by correlating candidate offsets against the view matrix's rotation.
// The probe only READS memory (safeRead cannot crash) and never writes to the game.
//
// File format (little endian), one record per sample:
//   u32 'FPB1' (0x31425046), u32 sample, u32 call, f32 matrix[12] (first 12 floats of the view matrix),
//   u64 playerPtr, u64 playerRegistry (player+0x10), u32 playerId (player+0x18), u32 blockCount,
//   blockCount x { u32 sourceOffset (0xFFFFFFFF = the player object itself), u32 length, u64 pointer, bytes }
constexpr std::size_t kProbePlayerBytes = 0x1800;
constexpr std::size_t kProbePointerBytes = 0x80;
constexpr std::size_t kProbeMaxPointers = 160;
constexpr int kProbeEvery = 15;    // setupCamera calls between two samples (about 4 per second)
constexpr int kProbeSamples = 32;

std::atomic_bool gProbeArmed{false};
std::atomic_bool gProbeRestart{false};
std::string gProbePath = "/storage/emulated/0/Download/Freecam-probe.bin";

struct ProbeState {
  bool running = false;
  int startCall = 0;
  int sample = 0;
  int failures = 0;
};
ProbeState gProbeState;  // render thread only

// safeRead falls back to a plain copy if the syscall is blocked, which would crash on a bad pointer.
// The probe follows pointers it knows nothing about, so it only runs if the syscall reports EFAULT
// for an address that cannot be read.
bool probeSyscallWorks() {
  char sink[8];
  struct iovec local{sink, sizeof(sink)};
  struct iovec remote{reinterpret_cast<void *>(0x1000), sizeof(sink)};
  const long got = syscall(SYS_process_vm_readv, getpid(), &local, 1UL, &remote, 1UL, 0UL);
  return got < 0 && errno == EFAULT;
}

void probeAppend(std::vector<std::uint8_t> &out, const void *data, std::size_t size) {
  const auto *bytes = static_cast<const std::uint8_t *>(data);
  out.insert(out.end(), bytes, bytes + size);
}

template <typename T>
void probeAppendValue(std::vector<std::uint8_t> &out, T value) {
  probeAppend(out, &value, sizeof(T));
}

void probeAppendBlock(std::vector<std::uint8_t> &out, std::uint32_t source, std::uint64_t pointer,
                      const std::uint8_t *data, std::uint32_t length) {
  probeAppendValue<std::uint32_t>(out, source);
  probeAppendValue<std::uint32_t>(out, length);
  probeAppendValue<std::uint64_t>(out, pointer);
  probeAppend(out, data, length);
}

// Reads in 0x100-byte pieces; a piece that cannot be read stays zero.
void probeReadChunked(const void *address, std::uint8_t *out, std::size_t size) {
  std::memset(out, 0, size);
  for (std::size_t at = 0; at < size; at += 0x100) {
    safeRead(static_cast<const std::uint8_t *>(address) + at, out + at, std::min<std::size_t>(0x100, size - at));
  }
}

void probeStep(void *camera, void *context, int call) {
  ProbeState &state = gProbeState;
  if (gProbeRestart.exchange(false)) {
    state = ProbeState{};
    if (!probeSyscallWorks()) {
      diag("probe cancelled: reading unknown pointers is not safe here (process_vm_readv is blocked)");
      gProbeArmed = false;
      return;
    }
    state.running = true;
    state.startCall = call;
    if (FILE *file = std::fopen(gProbePath.c_str(), "wb")) std::fclose(file);
    diag("probe started: turn the view slowly in every direction (left, right, up, down) for about 10 seconds");
  }
  if (!state.running) {
    gProbeArmed = false;
    return;
  }
  if ((call - state.startCall) % kProbeEvery != 0) return;

  float *matrix = gMatrixTop ? gMatrixTop(context) : nullptr;
  void *player = matrix ? resolveLocalPlayer(camera) : nullptr;
  if (!player) {
    if (++state.failures > 8) {
      diag("probe cancelled: the local player could not be found (are you inside a world?)");
      state.running = false;
      gProbeArmed = false;
    }
    return;
  }

  std::vector<std::uint8_t> player_bytes(kProbePlayerBytes);
  probeReadChunked(player, player_bytes.data(), kProbePlayerBytes);
  std::uint64_t registry = 0;
  std::uint32_t id = 0;
  std::memcpy(&registry, player_bytes.data() + 0x10, sizeof(registry));
  std::memcpy(&id, player_bytes.data() + 0x18, sizeof(id));

  std::vector<std::uint8_t> record;
  probeAppendValue<std::uint32_t>(record, 0x31425046u);
  probeAppendValue<std::uint32_t>(record, static_cast<std::uint32_t>(state.sample));
  probeAppendValue<std::uint32_t>(record, static_cast<std::uint32_t>(call));
  probeAppend(record, matrix, 12 * sizeof(float));
  probeAppendValue<std::uint64_t>(record, reinterpret_cast<std::uintptr_t>(player));
  probeAppendValue<std::uint64_t>(record, registry);
  probeAppendValue<std::uint32_t>(record, id);
  const std::size_t countAt = record.size();
  probeAppendValue<std::uint32_t>(record, 0);  // block count, filled in below

  std::uint32_t blocks = 0;
  probeAppendBlock(record, 0xFFFFFFFFu, reinterpret_cast<std::uintptr_t>(player), player_bytes.data(),
                   static_cast<std::uint32_t>(kProbePlayerBytes));
  ++blocks;

  std::vector<std::uint64_t> seen;
  for (std::size_t offset = 0; offset + 8 <= kProbePlayerBytes && seen.size() < kProbeMaxPointers; offset += 8) {
    std::uint64_t value = 0;
    std::memcpy(&value, player_bytes.data() + offset, sizeof(value));
    if (value < 0x10000 || (value & 7) != 0) continue;
    if (value >= gModLow && value < gModHigh) continue;  // vtables and other game data
    if (std::find(seen.begin(), seen.end(), value) != seen.end()) continue;
    std::uint8_t target[kProbePointerBytes];
    if (!safeRead(reinterpret_cast<const void *>(static_cast<std::uintptr_t>(value)), target, sizeof(target))) continue;
    seen.push_back(value);
    probeAppendBlock(record, static_cast<std::uint32_t>(offset), value, target, static_cast<std::uint32_t>(sizeof(target)));
    ++blocks;
  }
  std::memcpy(record.data() + countAt, &blocks, sizeof(blocks));

  if (FILE *file = std::fopen(gProbePath.c_str(), "ab")) {
    std::fwrite(record.data(), 1, record.size(), file);
    std::fclose(file);
  }
  if (state.sample == 0) {
    char line[200];
    std::snprintf(line, sizeof(line), "probe sample 0: player=%#llx registry=%#llx id=%u blocks=%u bytes=%zu",
                  static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(player)),
                  static_cast<unsigned long long>(registry), id, blocks, record.size());
    diag(line);
  }
  if (++state.sample >= kProbeSamples) {
    char line[200];
    std::snprintf(line, sizeof(line), "probe finished: %d samples written to %s", state.sample, gProbePath.c_str());
    diag(line);
    state.running = false;
    gProbeArmed = false;
  }
}

// ---- detour ---------------------------------------------------------------
// Only touched from the render thread.
struct FreecamState {
  bool active = false;
  bool copyChecked = false;
  bool copyIsFullMatrix = false;
  float pos[3] = {0, 0, 0};      // where the free camera is (world space)
  float lastCam[3] = {0, 0, 0};  // where the game put the camera on the previous call
  std::chrono::steady_clock::time_point last{};
  bool rotCaptured = false;
  float rot[4] = {0, 0, 0, 0};   // frozen pitch, yaw, pitchOld, yawOld
};
FreecamState gFc;

std::atomic_int gCalls{0};
std::atomic_int gReports{0};

void setupCameraDetour(void *camera, void *context, float extra) {
  if (gSetupCameraOriginal) gSetupCameraOriginal(camera, context, extra);
  if (!camera || !context || !gMatrixTop || !gViewCopyOffset) return;

  const int call = gCalls.fetch_add(1, std::memory_order_relaxed);
  if (call == 0) diag("setupCamera hook is running");
  if (gProbeArmed.load(std::memory_order_relaxed)) probeStep(camera, context, call);

  if (!effectActive()) {
    if (gFc.active) {
      gFc.active = false;
      diag("freecam off, the camera is back on the player");
    }
    return;
  }

  float *matrix = gMatrixTop(context);
  if (!matrix) return;

  float cam[3];
  if (!safeRead(field<float>(camera, gPointAOffset), cam, sizeof(cam))) return;
  if (!std::isfinite(cam[0]) || !std::isfinite(cam[1]) || !std::isfinite(cam[2])) return;

  const auto now = std::chrono::steady_clock::now();
  float dt = gFc.active ? std::chrono::duration<float>(now - gFc.last).count() : 0.0f;
  gFc.last = now;

  bool restart = !gFc.active;
  if (gFc.active) {
    const float jx = cam[0] - gFc.lastCam[0];
    const float jy = cam[1] - gFc.lastCam[1];
    const float jz = cam[2] - gFc.lastCam[2];
    if (dt > kRestartGap || jx * jx + jy * jy + jz * jz > kTeleportDistance * kTeleportDistance) restart = true;
  }
  std::memcpy(gFc.lastCam, cam, sizeof(cam));
  if (restart) {
    std::memcpy(gFc.pos, cam, sizeof(cam));  // start from wherever the game camera is now
    gFc.active = true;
    dt = 0.0f;
    void *rot = resolvePlayerRotation(camera);
    gFc.rotCaptured = rot && safeRead(rot, gFc.rot, kPlayerRotationBytes);
    char line[160];
    std::snprintf(line, sizeof(line), "freecam on at %.2f %.2f %.2f speed %.1f rotFreeze=%d", cam[0], cam[1], cam[2],
                  gSpeed.load(), gFc.rotCaptured ? 1 : 0);
    diag(line);
  }

  // The first time, check that the game's copy at viewCopy-0x38 really is the whole view matrix.
  float *copy = field<float>(camera, gViewCopyOffset - kViewMatrixZ);
  if (!gFc.copyChecked) {
    gFc.copyChecked = true;
    float stored[12];
    gFc.copyIsFullMatrix = safeRead(copy, stored, sizeof(stored));
    for (int i = 0; gFc.copyIsFullMatrix && i < 12; ++i) {
      if (!(std::fabs(stored[i] - matrix[i]) < 1.0e-3f)) gFc.copyIsFullMatrix = false;
    }
    char line[120];
    std::snprintf(line, sizeof(line), "view matrix copy at %#zx matches the matrix: %d",
                  gViewCopyOffset - kViewMatrixZ, gFc.copyIsFullMatrix ? 1 : 0);
    diag(line);
  }

  // Movement (uses the rotation only, so it does not matter that the translation is still 0).
  if (dt > 0.0f) {
    const float step = gSpeed.load(std::memory_order_relaxed) * std::min(dt, kMaxStep);
    const float forward = (isHeld(kForward) ? 1.0f : 0.0f) - (isHeld(kBack) ? 1.0f : 0.0f);
    const float strafe = (isHeld(kRight) ? 1.0f : 0.0f) - (isHeld(kLeft) ? 1.0f : 0.0f);
    const float vertical = (isHeld(kUp) ? 1.0f : 0.0f) - (isHeld(kDown) ? 1.0f : 0.0f);
    stepFreecam(matrix, forward, strafe, vertical, step, gFc.pos);
  }

  const float offset[3] = {gFc.pos[0] - cam[0], gFc.pos[1] - cam[1], gFc.pos[2] - cam[2]};
  float t[3];
  viewTranslation(matrix, offset, t);
  if (!std::isfinite(t[0]) || !std::isfinite(t[1]) || !std::isfinite(t[2])) return;

  matrix[12] += t[0];
  matrix[13] += t[1];
  matrix[14] += t[2];
  if (gFc.copyIsFullMatrix) {
    copy[12] += t[0];
    copy[13] += t[1];
  }
  *field<float>(camera, gViewCopyOffset) += t[2];
  if (gCameraDeps) gCameraDeps(context);

  if (gFc.rotCaptured) {
    if (void *rot = resolvePlayerRotation(camera)) safeWrite(rot, gFc.rot, kPlayerRotationBytes);
  }

  if (call % 300 == 0 && gReports.fetch_add(1) < 12) {
    char line[220];
    std::snprintf(line, sizeof(line), "FC cam=%.2f,%.2f,%.2f pos=%.2f,%.2f,%.2f offset=%.2f,%.2f,%.2f speed=%.1f",
                  cam[0], cam[1], cam[2], gFc.pos[0], gFc.pos[1], gFc.pos[2], offset[0], offset[1], offset[2],
                  gSpeed.load());
    diag(line);
  }
}

// ---- mod menu callbacks ---------------------------------------------------
void onModuleToggle(std::string_view, bool enabled) {
  gMaster = enabled;
  if (!enabled) {
    gFreecamOn = false;
    releaseAllKeys();
  }
  saveConfig();
}

void onModuleKeybind(std::string_view, std::string_view key, bool isDown) {
  const int slot = slotFor(key);
  if (slot < 0) return;

  static std::atomic_int logged{0};
  if (logged.fetch_add(1) < 20) {
    char line[100];
    std::snprintf(line, sizeof(line), "key event: %s %s", std::string(key).c_str(), isDown ? "down" : "up");
    diag(line);
  }

  if (!isDown) gSawRelease.store(true, std::memory_order_relaxed);
  if (slot == kToggle) {
    if (isDown) {
      const bool next = !gFreecamOn.load();
      gFreecamOn = next;
      if (!next) releaseAllKeys();
    }
    return;
  }
  if (slot == kProbe) {
    if (isDown) {
      gProbeRestart = true;
      gProbeArmed = true;
    }
    return;
  }
  if (slot == kInside) {
    if (isDown) {
      const bool next = !gInsideView.load();
      if (next && !installGlHooks()) {
        diag("inside-block view stays off");
        return;
      }
      gInsideView = next;
    }
    return;
  }
  if (isDown) gPressedAtMs[slot].store(nowMs(), std::memory_order_relaxed);
  gHeld[slot].store(isDown, std::memory_order_relaxed);
}

void onModuleConfigChanged(std::string_view, std::string_view key, std::string_view value) {
  const std::string text(value);
  char *end = nullptr;
  if (key == kKeySpeed) {
    const float parsed = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || !std::isfinite(parsed)) return;
    gSpeed = std::clamp(parsed, kMinSpeed, kMaxSpeed);
  } else {
    const int slot = slotFor(key);
    if (slot < 0) return;
    const long parsed = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str()) return;
    gKeyCode[slot] = static_cast<int>(parsed);
  }
  saveConfig();
}

bool registerMenu() {
  pl::modmenu::ModuleBuilder builder(kModuleId, "Freecam");
  builder.description("Detached camera like the Java Edition freecam. The toggle key leaves the camera in place "
                      "and the movement keys fly it around at the speed set below. Press the toggle key again to "
                      "return to the player. Bind all keys here first. The experimental Inside-Block View key "
                      "draws block faces from behind while the freecam is on, to avoid the black screen inside blocks.")
      .modId(gModId)
      .defaultEnabled(gMaster.load())
      .onToggle(onModuleToggle)
      .onConfigChanged(onModuleConfigChanged)
      .onKeybind(onModuleKeybind);

  for (int i = 0; i < kSlotCount; ++i) {
    builder.config(std::string(kSlotId[i]), kSlotLabel[i], pl::modmenu::ConfigType::Keybind,
                   std::to_string(gKeyCode[i].load()), "", "", "");
  }
  builder.config(std::string(kKeySpeed), "Fly Speed (blocks/sec)", pl::modmenu::ConfigType::SliderFloat,
                 std::to_string(gSpeed.load()), std::to_string(kMinSpeed), std::to_string(kMaxSpeed), "");

  if (!builder.registerModule()) {
    logger().error("mod menu registration failed");
    return false;
  }
  return true;
}

// ---- hook installation ----------------------------------------------------
bool install() {
  std::lock_guard lock(gInstallMutex);
  if (gInstalled.load(std::memory_order_acquire)) return true;

  struct Guard {
    bool previous;
    Guard() : previous(gInsideDlopenResolve) { gInsideDlopenResolve = true; }
    ~Guard() { gInsideDlopenResolve = previous; }
  } guard;

  std::vector<std::string> patterns{std::string(f5nc::sig::SetupCamera), std::string(f5nc::sig::MatrixTop),
                                    std::string(f5nc::sig::CameraDeps)};
  const auto resolved = pl::memory::resolveSignatures(patterns, kLibrary);
  const auto find = [&](std::string_view pattern) -> std::uintptr_t {
    const auto it = resolved.find(std::string(pattern));
    return it != resolved.end() ? it->second : 0;
  };

  gBase = 0;
  gCodeLow = gCodeHigh = gModLow = gModHigh = 0;
  dl_iterate_phdr(collectModule, nullptr);

  const std::uintptr_t setupCamera = find(f5nc::sig::SetupCamera);
  const std::uintptr_t matrixTop = find(f5nc::sig::MatrixTop);
  const std::uintptr_t cameraDeps = find(f5nc::sig::CameraDeps);
  {
    char line[160];
    std::snprintf(line, sizeof(line), "signatures setupCamera=%d matrixTop=%d cameraDeps=%d base=%#zx",
                  setupCamera ? 1 : 0, matrixTop ? 1 : 0, cameraDeps ? 1 : 0, rel(reinterpret_cast<void *>(gBase)));
    diag(line);
  }

  // Without setupCamera and the matrix accessor nothing can be done, so hook nothing.
  if (!setupCamera || !matrixTop) {
    logger().error("camera signatures not found for this game version; the camera is left untouched");
    registerMenu();
    return false;
  }
  if (!cameraDeps) logger().error("cameraDeps signature not found; continuing without it");

  if (!detectLayout(setupCamera)) {
    logger().error("camera layout not recognised for this game version; the camera is left untouched");
    registerMenu();
    return false;
  }

  gMatrixTop = reinterpret_cast<MatrixTopFn>(matrixTop);
  gCameraDeps = reinterpret_cast<CameraDepsFn>(cameraDeps);

  if (pl::memory::hook(reinterpret_cast<void *>(setupCamera), reinterpret_cast<void *>(setupCameraDetour),
                       reinterpret_cast<void **>(&gSetupCameraOriginal)) != 0) {
    logger().error("failed to hook setupCamera");
    registerMenu();
    return false;
  }

  diag("setupCamera hook installed");
  registerMenu();
  gInstalled.store(true, std::memory_order_release);
  return true;
}

// Minecraft's library is usually not loaded yet when LeviLauncher loads the mod,
// so (like BedrockTools) we watch dlopen and install once libminecraftpe.so appears.
void *dlopenDetour(const char *filename, int flags) {
  void *handle = gDlopenOriginal ? gDlopenOriginal(filename, flags) : nullptr;
  if (handle && filename && std::strstr(filename, kLibrary) && !gInsideDlopenResolve) {
    gGameLoaded.store(true, std::memory_order_release);
    if (gRuntimeEnabled.load(std::memory_order_acquire)) install();
  }
  return handle;
}

bool launcherContext() {
  const int fd = open("/proc/self/cmdline", O_RDONLY);
  if (fd < 0) return false;
  char command[256]{};
  const auto size = read(fd, command, sizeof(command) - 1);
  close(fd);
  if (size <= 0) return false;
  return std::strcmp(command, "org.levimc.launcher") == 0 ||
         std::strcmp(command, "org.levimc.launcher:minecraft") == 0 ||
         std::strcmp(command, "com.mojang.minecraftpe") == 0;
}

bool gameAlreadyLoaded() {
  void *handle = dlopen(kLibrary, RTLD_NOW | RTLD_NOLOAD);
  if (!handle) return false;
  dlclose(handle);
  return true;
}

}  // namespace

class FreecamMod {
public:
  static FreecamMod &instance() {
    static FreecamMod mod;
    return mod;
  }

  bool load(pl::mod::ModContext &context) {
    gModId = context.id();
    gConfigPath = context.configDir() / "config.json";
    loadConfig();
    if (!launcherContext()) return true;

    if (gameAlreadyLoaded()) {
      gGameLoaded.store(true, std::memory_order_release);
      return true;
    }

    void *libdl = dlopen("libdl.so", RTLD_NOW);
    if (!libdl) return true;
    void *symbol = dlsym(libdl, "dlopen");
    if (symbol) {
      pl::memory::hook(symbol, reinterpret_cast<void *>(dlopenDetour), reinterpret_cast<void **>(&gDlopenOriginal));
    }
    dlclose(libdl);
    return true;
  }

  bool enable(pl::mod::ModContext &) {
    gRuntimeEnabled.store(true, std::memory_order_release);
    if (!launcherContext()) return true;
    if (gGameLoaded.load(std::memory_order_acquire) || gameAlreadyLoaded()) install();
    return true;
  }

  bool disable(pl::mod::ModContext &) {
    // The hook stays in place but passes straight through while gRuntimeEnabled is false.
    gRuntimeEnabled.store(false, std::memory_order_release);
    gFreecamOn.store(false, std::memory_order_release);
    releaseAllKeys();
    saveConfig();
    return true;
  }

  bool unload(pl::mod::ModContext &) {
    gRuntimeEnabled.store(false, std::memory_order_release);
    gFreecamOn.store(false, std::memory_order_release);
    releaseAllKeys();
    saveConfig();
    return true;
  }
};

PL_REGISTER_MOD(FreecamMod, FreecamMod::instance())
