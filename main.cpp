// Freecam - LeviLauncher (Android) native mod for Minecraft Bedrock 1.26.70.3.
//
// main.cpp   detached camera (view matrix translation), mod menu, installation
// Player.cpp own player while the freecam is on: third person so the game draws the real body
//            (all animations come from the game), frozen look, plain tint fallback
// SkinLook.cpp / Crack.hpp  cracked look: swaps the skin texture in OpenGL ES
//
// Camera hook, its signatures and layout detection come from F5 Camera Noclip / SmoothPerspective.
// Not confirmed on a device; every step writes a line to Freecam-diag.txt.

#include "Signatures.hpp"
#include "Memory.hpp"
#include "Player.hpp"
#include "SkinLook.hpp"

#include <pl/Logger.hpp>
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

#include <nlohmann/json.hpp>

#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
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
constexpr float kMinSpeed = 1.0f;  // blocks per second
constexpr float kMaxSpeed = 100.0f;
constexpr float kDefaultSpeed = 10.0f;
using fc::safeRead;
using fc::crack::Style;

constexpr float kMaxStep = 0.1f;            // longest frame time that is used for movement (seconds)
constexpr float kRestartGap = 2.0f;         // no camera call for this long = world was left, start over
constexpr float kTeleportDistance = 64.0f;  // the game camera jumped this far = player teleported
constexpr long long kPulseMs = 200;         // see isHeld()

// One entry per key in the mod menu. Order matters: kToggle first.
enum Slot : int { kToggle, kForward, kBack, kLeft, kRight, kUp, kDown, kInside, kSlotCount };
constexpr std::string_view kSlotId[kSlotCount] = {"toggle", "forward", "back", "left",  "right",
                                                  "up",     "down",    "inside"};
constexpr const char *kSlotLabel[kSlotCount] = {"Toggle Freecam", "Move Forward", "Move Back",
                                                "Move Left",      "Move Right",   "Move Up",
                                                "Move Down",      "Inside-Block View (experimental)"};

// ---- state ----------------------------------------------------------------
std::atomic_bool gRuntimeEnabled{false};  // mod enabled in LeviLauncher
std::atomic_bool gMaster{true};           // module switch in the mod menu
std::atomic_bool gFreecamOn{false};       // flipped by the toggle key, never saved
std::atomic<float> gSpeed{kDefaultSpeed};
std::atomic_int gKeyCode[kSlotCount];  // 0 = unbound
std::atomic_bool gHeld[kSlotCount];
std::atomic<long long> gPressedAtMs[kSlotCount];
std::atomic_bool gSawRelease{false};
std::atomic_uint gEpoch{0};  // counts switch-ons

// Fake player settings (colours are 0xRRGGBB)
std::atomic_bool gFake{true}, gLook{true}, gAnimate{true};
std::atomic<std::uint32_t> gCrack1{Style{}.crack1}, gCrack2{Style{}.crack2}, gFill{Style{}.fill};
std::atomic<float> gOpacity{Style{}.opacity};

struct BoolSetting { const char *key, *label; std::atomic_bool *value; };
struct ColorSetting { const char *key, *label; std::atomic<std::uint32_t> *value; };
const BoolSetting kBools[] = {{"fake", "Show Your Player In Freecam", &gFake},
                              {"look", "Crack Look", &gLook},
                              {"animate", "Animate Cracks", &gAnimate}};
const ColorSetting kColors[] = {{"crack1", "Crack Colour", &gCrack1},
                                {"crack2", "Crack Fade Colour", &gCrack2},
                                {"fill", "Body Colour (between cracks)", &gFill}};

void pushStyle() {
    fc::skin::setStyle({gCrack1.load(), gCrack2.load(), gFill.load(), gOpacity.load(), gAnimate.load()});
}

bool parseColor(std::string text, std::uint32_t &out) {
    const bool hashed = !text.empty() && text[0] == '#';
    if (hashed) text.erase(0, 1);
    const bool hex = (hashed || text.size() == 6 || text.size() == 8) &&
                     text.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
    char *end = nullptr;
    const long long value = std::strtoll(text.c_str(), &end, hex ? 16 : 10);
    if (end == text.c_str() || *end) return false;
    out = static_cast<std::uint32_t>(value) & 0xFFFFFFu;
    return true;
}

std::string colorText(std::uint32_t rgb) {
    char text[10];
    std::snprintf(text, sizeof(text), "#%06X", rgb & 0xFFFFFFu);
    return text;
}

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
        for (const auto &b : kBools) j[b.key] = b.value->load();
        for (const auto &c : kColors) j[c.key] = colorText(c.value->load());
        j["opacity"] = gOpacity.load();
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
        for (const auto &b : kBools) {
            if (j.contains(b.key) && j[b.key].is_boolean()) *b.value = j[b.key].get<bool>();
        }
        for (const auto &c : kColors) {
            std::uint32_t rgb = 0;
            if (j.contains(c.key) && j[c.key].is_string() && parseColor(j[c.key].get<std::string>(), rgb)) *c.value = rgb;
        }
        if (j.contains("opacity") && j["opacity"].is_number()) gOpacity = std::clamp(j["opacity"].get<float>(), 0.0f, 1.0f);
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

// ---- layout detection -----------------------------------------------------
// The camera object is laid out differently in different game builds: between 1.26.52 and
// 1.26.66.1 the fields moved by 8 bytes (1.26.70.3 is back to the 1.26.52 values). Instead of trusting a fixed number, the offsets are
// read out of the game's own setupCamera code (same method as the F5 Camera Noclip mod).
std::size_t gViewCopyOffset = 0;  // where setupCamera keeps its copy of the view matrix z (element 14)
std::size_t gOwnerOffset = 0;
std::size_t gPointAOffset = 0;  // camera world position (x, y, z floats)
std::size_t gPointBOffset = 0;

constexpr std::size_t kViewMatrixZ = 0x38;  // byte offset of element 14 inside a 4x4 float matrix

bool detectLayout(std::uintptr_t setupCamera) {
    const auto *code = reinterpret_cast<const std::uint32_t *>(setupCamera);
    constexpr std::size_t kWords = 0x700 / 4;

    std::size_t pairOffset = 0;   // from: ldr s<n>, [x21, #0x38] ; str s<n>, [x19, #offset]
    std::size_t ownerOffset = 0;  // from: ldr x<n>, [x19, #0x1100 or 0x10f8]
    for (std::size_t i = 0; i + 1 < kWords; ++i) {
        const std::uint32_t w = code[i];
        if (!pairOffset && (w & 0xFFC003E0u) == (0xBD400000u | (21u << 5)) && ((w >> 10) & 0xFFFu) == (0x38u / 4u)) {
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
    gViewCopyOffset = (pairOffset >= 0xE00 && pairOffset <= 0x1000) ? pairOffset : f5nc::off::ViewCopyBase + shift;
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
// from where the matrix was built: t = -R * offset.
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
std::atomic_bool gGlReady{false};  // the OpenGL hooks are in place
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
            std::snprintf(line, sizeof(line), "cull face is now %s (game wants it %s)",
                          wantOff ? "OFF" : "back to game", tWantsCull ? "on" : "off");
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

// ---- own body while the freecam is on ------------------------------------
bool bodyShown() { return effectActive() && gFake.load(std::memory_order_relaxed); }
unsigned lookSession() { return effectActive() ? gEpoch.load(std::memory_order_relaxed) : 0; }

// Plain colour instead of cracks when the skin texture has not been replaced after a few seconds
// (unreadable skin, different renderer, ...).
std::atomic_int gUncracked{0};

bool plainTint(float *rgba) {
    if (!bodyShown() || !gLook.load(std::memory_order_relaxed) || gUncracked.load() < 240) return false;
    const std::uint32_t fill = gFill.load();
    for (int i = 0; i < 3; ++i) rgba[i] = fc::crack::channel(fill, i) / 255.0f;
    rgba[3] = gOpacity.load();
    return true;
}

void updateBody(void *camera) {
    void *client = nullptr;
    if (safeRead(field<void *>(camera, gOwnerOffset), &client, sizeof(client)) && client) fc::player::refresh(client);

    const bool cracked = bodyShown() && gLook.load(std::memory_order_relaxed);
    fc::skin::setActive(cracked);
    static unsigned frame = 0;
    static bool was = false;
    if (cracked && (!was || frame % 60 == 0)) {
        static std::vector<std::uint8_t> pixels;
        int width = 0, height = 0;
        if (fc::player::readSkin(pixels, width, height)) fc::skin::setSkin(pixels.data(), width, height);
    }
    was = cracked;
    ++frame;
    gUncracked = cracked && !fc::skin::applied() ? gUncracked.load() + 1 : 0;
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
    float offCam[3] = {0, 0, 0};  // game camera of the last normal frame (the eyes in first person)
    std::chrono::steady_clock::time_point offTime{};
};
FreecamState gFc;

std::atomic_int gCalls{0};
std::atomic_int gReports{0};

void setupCameraDetour(void *camera, void *context, float extra) {
    if (gSetupCameraOriginal) gSetupCameraOriginal(camera, context, extra);
    if (!camera || !context || !gMatrixTop || !gViewCopyOffset) return;

    const int call = gCalls.fetch_add(1, std::memory_order_relaxed);
    if (call == 0) diag("setupCamera hook is running");
    updateBody(camera);

    float cam[3];
    if (!safeRead(field<float>(camera, gPointAOffset), cam, sizeof(cam))) return;
    if (!std::isfinite(cam[0]) || !std::isfinite(cam[1]) || !std::isfinite(cam[2])) return;
    const auto now = std::chrono::steady_clock::now();

    if (!effectActive()) {
        if (gFc.active) {
            gFc.active = false;
            diag("freecam off, the camera is back on the player");
        }
        std::memcpy(gFc.offCam, cam, sizeof(cam));
        gFc.offTime = now;
        return;
    }

    float *matrix = gMatrixTop(context);
    if (!matrix) return;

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
        // On switch-on start at the eyes, not at the third-person camera that shows the body.
        const bool fromEyes = !gFc.active && now - gFc.offTime < std::chrono::milliseconds(500);
        std::memcpy(gFc.pos, fromEyes ? gFc.offCam : cam, sizeof(cam));
        gFc.active = true;
        dt = 0.0f;
        char line[160];
        std::snprintf(line, sizeof(line), "freecam on at %.2f %.2f %.2f (game camera %.2f %.2f %.2f) speed %.1f",
                      gFc.pos[0], gFc.pos[1], gFc.pos[2], cam[0], cam[1], cam[2], gSpeed.load());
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

    // Set (not add): in third person the game's own translation must not stay in the matrix.
    const float delta[3] = {t[0] - matrix[12], t[1] - matrix[13], t[2] - matrix[14]};
    matrix[12] = t[0];
    matrix[13] = t[1];
    matrix[14] = t[2];
    if (gFc.copyIsFullMatrix) {
        copy[12] += delta[0];
        copy[13] += delta[1];
    }
    *field<float>(camera, gViewCopyOffset) += delta[2];
    if (gCameraDeps) gCameraDeps(context);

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
            if (next) gEpoch.fetch_add(1);
            gFreecamOn = next;
            if (!next) releaseAllKeys();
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
    } else if (key == "opacity") {
        const float parsed = std::strtof(text.c_str(), &end);
        if (end == text.c_str() || !std::isfinite(parsed)) return;
        gOpacity = std::clamp(parsed, 0.0f, 1.0f);
        pushStyle();
    } else if (const auto *b = std::find_if(std::begin(kBools), std::end(kBools),
                                            [&](const BoolSetting &e) { return key == e.key; });
               b != std::end(kBools)) {
        *b->value = text == "true" || text == "1";
        pushStyle();
    } else if (const auto *c = std::find_if(std::begin(kColors), std::end(kColors),
                                            [&](const ColorSetting &e) { return key == e.key; });
               c != std::end(kColors)) {
        std::uint32_t rgb = 0;
        if (!parseColor(text, rgb)) return;
        *c->value = rgb;
        pushStyle();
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
    builder
        .description(
            "Detached camera like the Java Edition freecam. While it is on your own player stays visible with "
            "a cracked crystal look. Bind the keys here first. The look settings only change what you see.")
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

    for (const auto &b : kBools) {
        builder.config(b.key, b.label, pl::modmenu::ConfigType::Toggle, b.value->load() ? "true" : "false", "", "", "");
    }
    for (const auto &c : kColors) {
        builder.config(c.key, c.label, pl::modmenu::ConfigType::Color, colorText(c.value->load()), "", "", "");
    }
    builder.config("opacity", "Body Colour Opacity", pl::modmenu::ConfigType::SliderFloat,
                   std::to_string(gOpacity.load()), "0.0", "1.0", "");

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

    const std::string_view own[] = {fc::sig::Perspective,     fc::sig::LocalPlayer,     fc::sig::UpdatePlayer,
                                    fc::sig::TurnDelta,       fc::sig::GetHeadRotation, fc::sig::SetHeadRotation,
                                    fc::sig::ActorShaderParams};
    std::vector<std::string> patterns{std::string(f5nc::sig::SetupCamera), std::string(f5nc::sig::MatrixTop),
                                      std::string(f5nc::sig::CameraDeps)};
    for (const auto pattern : own) patterns.emplace_back(pattern);
    const auto resolved = pl::memory::resolveSignatures(patterns, kLibrary);
    const auto find = [&](std::string_view pattern) -> std::uintptr_t {
        const auto it = resolved.find(std::string(pattern));
        return it != resolved.end() ? it->second : 0;
    };

    const std::uintptr_t setupCamera = find(f5nc::sig::SetupCamera);
    const std::uintptr_t matrixTop = find(f5nc::sig::MatrixTop);
    const std::uintptr_t cameraDeps = find(f5nc::sig::CameraDeps);
    {
        int found = 0;
        for (const auto pattern : own) found += find(pattern) ? 1 : 0;
        char line[140];
        std::snprintf(line, sizeof(line), "signatures setupCamera=%d matrixTop=%d cameraDeps=%d player=%d/7",
                      setupCamera ? 1 : 0, matrixTop ? 1 : 0, cameraDeps ? 1 : 0, found);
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

    fc::player::install({find(fc::sig::Perspective), find(fc::sig::LocalPlayer), find(fc::sig::UpdatePlayer),
                         find(fc::sig::TurnDelta), find(fc::sig::GetHeadRotation), find(fc::sig::SetHeadRotation),
                         find(fc::sig::ActorShaderParams)},
                        {lookSession, bodyShown, plainTint, diag});
    pushStyle();
    fc::skin::install(diag);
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
            pl::memory::hook(symbol, reinterpret_cast<void *>(dlopenDetour),
                             reinterpret_cast<void **>(&gDlopenOriginal));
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
        fc::skin::setActive(false);
        releaseAllKeys();
        saveConfig();
        return true;
    }

    bool unload(pl::mod::ModContext &) {
        gRuntimeEnabled.store(false, std::memory_order_release);
        gFreecamOn.store(false, std::memory_order_release);
        fc::skin::setActive(false);
        releaseAllKeys();
        saveConfig();
        return true;
    }
};

PL_REGISTER_MOD(FreecamMod, FreecamMod::instance())