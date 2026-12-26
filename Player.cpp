// Own-player handling while the freecam is on. Perspective forcing and the look freeze follow
// BedrockTools' Freelook (MIT, RadiantByte); so do the skin offsets.
#include "Player.hpp"
#include "Memory.hpp"

#include <pl/memory/Hook.hpp>

#include <atomic>
#include <cstdio>
#include <mutex>

namespace fc::player {
namespace {

constexpr std::size_t kLocalPlayerSlot = 0x70;   // ClientInstance vtable
constexpr std::size_t kLevel = 0x1F0;            // Actor
constexpr std::size_t kRotationPtr = 0x240;      // Actor -> float pitch, yaw, pitchOld, yawOld
constexpr std::size_t kSkinRef = 0xA30;          // Player
constexpr std::size_t kSkinImage = 0x60;         // SerializedSkinImpl
constexpr std::size_t kCameraOrientation = 0x30; // CameraComponent quaternion

struct Vec2 { float x, y; };
struct Color { float r, g, b, a; };

using PerspectiveFn = int (*)(void *);
using LocalPlayerFn = void *(*)(void *);
using UpdatePlayerFn = void (*)(void *, void *, void *);
using TurnDeltaFn = void (*)(void *, void *);
using GetHeadFn = Vec2 (*)(void *);
using SetHeadFn = void (*)(void *, float, float);
using ShaderFn = void (*)(void *, void *, void *, const Color *, const Color *, const Color *, const Color *, float, float,
                          float, float, const void *, const void *, float, std::uint8_t, const void *);

Addresses gAddr{};
Callbacks gCb{};
PerspectiveFn gPerspective = nullptr;
UpdatePlayerFn gUpdate = nullptr;
TurnDeltaFn gTurn = nullptr;
ShaderFn gShader = nullptr;
GetHeadFn gGetHead = nullptr;
SetHeadFn gSetHead = nullptr;
std::atomic<void *> gPlayer{nullptr};

struct View {
    void *camera = nullptr;
    float q[4] = {};
};
struct Frozen {
    unsigned id = 0;
    void *player = nullptr, *level = nullptr;
    float rot[4] = {};
    Vec2 head{};
    int offTurns = 0;
    View before, during;  // camera used before the freecam, camera used while it is on
};
std::recursive_mutex gMutex;
Frozen gFrozen;
struct {
    void *player = nullptr, *level = nullptr;
    View view;
} gLast;

void say(const char *text) {
    if (gCb.log) gCb.log(text);
}

// Both hooks only ever get the local player; the lookup is a second check when it works.
bool isLocal(void *player) {
    void *known = gPlayer.load(std::memory_order_relaxed);
    return !known || known == player;
}

float *orientation(void *camera) {
    return reinterpret_cast<float *>(static_cast<char *>(camera) + kCameraOrientation);
}

bool holds(void *player) {
    return gFrozen.player == player && gFrozen.level == readAt<void *>(player, kLevel);
}

void restore(void *player) {
    if (void *rot = readAt<void *>(player, kRotationPtr)) safeWrite(rot, gFrozen.rot, sizeof(gFrozen.rot));
    gSetHead(player, gFrozen.head.x, gFrozen.head.y);
}

bool begin(void *player, unsigned id) {
    if (gFrozen.id == id && holds(player)) return true;
    gFrozen = {};
    const void *rot = readAt<void *>(player, kRotationPtr);
    if (!rot || !safeRead(rot, gFrozen.rot, sizeof(gFrozen.rot))) return false;
    gFrozen.id = id;
    gFrozen.player = player;
    gFrozen.level = readAt<void *>(player, kLevel);
    gFrozen.head = gGetHead(player);
    if (gLast.player == player && gLast.level == gFrozen.level) gFrozen.before = gLast.view;
    char line[100];
    std::snprintf(line, sizeof(line), "look frozen at pitch %.1f yaw %.1f", gFrozen.rot[0], gFrozen.rot[1]);
    say(line);
    return true;
}

void updateDetour(void *camera, void *component, void *player) {
    std::lock_guard lock(gMutex);
    if (!camera || !player || !isLocal(player)) return gUpdate(camera, component, player);
    float *q = orientation(camera);
    const unsigned id = gCb.session();
    if (id && begin(player, id)) {
        if (gFrozen.during.camera != camera) {
            gFrozen.during.camera = camera;
            std::memcpy(gFrozen.during.q, q, sizeof(gFrozen.during.q));
        }
        float visible[4];
        std::memcpy(visible, q, sizeof(visible));
        std::memcpy(q, gFrozen.during.q, sizeof(visible));
        gUpdate(camera, component, player);
        std::memcpy(q, visible, sizeof(visible));
        restore(player);
        return;
    }
    if (!id && holds(player)) {
        restore(player);
        if (gFrozen.before.camera == camera) std::memcpy(q, gFrozen.before.q, sizeof(gFrozen.before.q));
        else if (gFrozen.during.camera == camera) std::memcpy(q, gFrozen.during.q, sizeof(gFrozen.during.q));
        gFrozen = {};
        say("look restored");
    }
    gUpdate(camera, component, player);
    gLast.player = player;
    gLast.level = readAt<void *>(player, kLevel);
    gLast.view.camera = camera;
    std::memcpy(gLast.view.q, q, sizeof(gLast.view.q));
}

void turnDetour(void *player, void *delta) {
    std::lock_guard lock(gMutex);
    const bool mine = player && isLocal(player);
    const unsigned id = mine ? gCb.session() : 0;
    const bool active = id && delta && begin(player, id);
    if (mine && !id && holds(player)) {
        restore(player);
        if (++gFrozen.offTurns > 2) gFrozen = {};  // never keep the view locked if the camera hook stays silent
    }
    gTurn(player, delta);
    if (active) restore(player);
}

int perspectiveDetour(void *self) {
    const int real = gPerspective(self);
    if (real != 0 || !gCb.showBody()) return real;
    static std::atomic_bool logged{false};
    if (!logged.exchange(true)) say("third person forced: the body is drawn");
    return 1;
}

void shaderDetour(void *screen, void *entity, void *actor, const Color *overlay, const Color *change,
                  const Color *change2, const Color *glint, float u1, float u2, float r1, float r2,
                  const void *glintScale, const void *uvAnim, float br, std::uint8_t emission, const void *emissionColor) {
    Color mine;
    float c[4];
    if (actor && actor == gPlayer.load(std::memory_order_relaxed) && (!overlay || overlay->a == 0.0f) && gCb.tint(c)) {
        mine = {c[0], c[1], c[2], c[3]};
        overlay = &mine;  // a hurt flash keeps its own colour
    }
    gShader(screen, entity, actor, overlay, change, change2, glint, u1, u2, r1, r2, glintScale, uvAnim, br, emission,
            emissionColor);
}

template <typename F>
bool hook(std::uintptr_t target, void *detour, F &original) {
    return target && pl::memory::hook(reinterpret_cast<void *>(target), detour, reinterpret_cast<void **>(&original)) == 0;
}

bool readImage(const void *player, std::size_t refOffset, std::vector<std::uint8_t> &rgba, int &width, int &height) {
    const void *ref = readAt<void *>(player, refOffset);
    const void *impl = ref ? readAt<void *>(ref, 0) : nullptr;
    if (!impl) return false;
    const auto w = readAt<std::uint32_t>(impl, kSkinImage + 0x4);
    const auto h = readAt<std::uint32_t>(impl, kSkinImage + 0x8);
    if ((w != 64 && w != 128 && w != 256) || (h != w && h * 2 != w)) return false;
    const void *pixels = readAt<void *>(impl, kSkinImage + 0x18);
    if (!pixels || readAt<std::size_t>(impl, kSkinImage + 0x28) != std::size_t{w} * h * 4) return false;
    rgba.resize(std::size_t{w} * h * 4);
    if (!safeRead(pixels, rgba.data(), rgba.size())) return false;
    width = static_cast<int>(w);
    height = static_cast<int>(h);
    return true;
}

}  // namespace

void install(const Addresses &a, const Callbacks &callbacks) {
    gAddr = a;
    gCb = callbacks;
    gGetHead = reinterpret_cast<GetHeadFn>(a.getHead);
    gSetHead = reinterpret_cast<SetHeadFn>(a.setHead);
    const bool view = hook(a.perspective, reinterpret_cast<void *>(perspectiveDetour), gPerspective);
    bool look = a.getLocalPlayer && a.getHead && a.setHead;
    if (look) {
        look = hook(a.updatePlayer, reinterpret_cast<void *>(updateDetour), gUpdate);
        look = look && hook(a.turnDelta, reinterpret_cast<void *>(turnDetour), gTurn);
    }
    const bool tint = hook(a.shaderParams, reinterpret_cast<void *>(shaderDetour), gShader);
    char line[120];
    std::snprintf(line, sizeof(line), "player hooks: perspective=%d lookFreeze=%d tint=%d", view, look, tint);
    say(line);
}

void refresh(void *clientInstance) {
    void *player = nullptr;
    const void *table = readAt<void *>(clientInstance, 0);
    const void *fn = table ? readAt<void *>(table, kLocalPlayerSlot) : nullptr;
    if (fn && reinterpret_cast<std::uintptr_t>(fn) == gAddr.getLocalPlayer) {
        player = reinterpret_cast<LocalPlayerFn>(gAddr.getLocalPlayer)(clientInstance);
    }
    static bool logged = false;
    if (!logged && clientInstance) {
        logged = true;
        say(player ? "local player found" : "local player NOT found");
    }
    gPlayer.store(player, std::memory_order_relaxed);
}

bool readSkin(std::vector<std::uint8_t> &rgba, int &width, int &height) {
    const void *player = gPlayer.load(std::memory_order_relaxed);
    if (!player) return false;
    static std::size_t offset = kSkinRef;
    static bool scanned = false;
    if (readImage(player, offset, rgba, width, height)) return true;
    if (scanned) return false;
    scanned = true;
    for (std::size_t at = 0x800; at < 0x1800; at += 8) {
        if (readImage(player, at, rgba, width, height)) {
            offset = at;
            char line[80];
            std::snprintf(line, sizeof(line), "skin found by scan at player+%#zx", at);
            say(line);
            return true;
        }
    }
    say("skin not readable");
    return false;
}

}  // namespace fc::player
