// The game's renderer draws the real player model; this only swaps the skin texture while active.
// The skin's GL texture is found by comparing what glBindTexture uses with the skin pixels read
// from the player, so no texture offsets of the game are needed.
#include "SkinLook.hpp"

#include <pl/memory/Hook.hpp>

#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <mutex>
#include <vector>

namespace fc::skin {
namespace {

constexpr int kMaxIds = 65536;
constexpr int kMaxMatches = 4;
constexpr int kTestsPerFrame = 8;
constexpr int kGiveUpFrames = 180;
constexpr int kSearchFrames = 900;

using BindFn = void (*)(GLenum, GLuint);
using DeleteFn = void (*)(GLsizei, const GLuint *);
using SwapFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
using LevelParamFn = void (*)(GLenum, GLint, GLenum, GLint *);
BindFn gBind = nullptr;
SwapFn gSwap = nullptr;
DeleteFn gDelete = nullptr;
LevelParamFn gLevelParam = nullptr;
Log gLog = nullptr;

std::atomic_bool gActive{false}, gApplied{false}, gRescan{false};
std::atomic<std::uint32_t> gSeen[kMaxIds / 32];
std::atomic<GLuint> gGameTex[kMaxMatches];
std::atomic<GLuint> gOurTex{0};

std::mutex gMutex;  // guards the three below
std::vector<std::uint8_t> gSkin;
int gSkinW = 0, gSkinH = 0;
unsigned gSkinGen = 0;
crack::Style gStyle;

// GL thread only
struct Local {
    unsigned gen = 0;
    std::vector<std::uint8_t> skin, painted, readback;
    crack::Map map;
    crack::Style style;
    std::uint32_t tested[kMaxIds / 32] = {};
    GLint format = GL_RGBA8;
    int matches = 0, frames = 0;
    bool swapRB = false, allocated = false;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now(), lastPaint{};
} g;

void bindDetour(GLenum target, GLuint texture) {
    if (target == GL_TEXTURE_2D && texture && texture < kMaxIds && gActive.load(std::memory_order_relaxed)) {
        gSeen[texture / 32].fetch_or(1u << (texture % 32), std::memory_order_relaxed);
        const GLuint ours = gOurTex.load(std::memory_order_acquire);
        if (ours) {
            for (const auto &m : gGameTex) {
                if (m.load(std::memory_order_relaxed) == texture) {
                    gBind(target, ours);
                    return;
                }
            }
        }
    }
    gBind(target, texture);
}

// A replaced texture that the game deletes must not be matched again under a reused id.
void deleteDetour(GLsizei n, const GLuint *textures) {
    for (GLsizei i = 0; textures && i < n; ++i) {
        for (auto &m : gGameTex) {
            if (textures[i] && m.load(std::memory_order_relaxed) == textures[i]) {
                m.store(0);
                gApplied = false;
                gRescan = true;
            }
        }
    }
    gDelete(n, textures);
}

// Saves every piece of GL state the work below touches and puts it back afterwards.
struct StateGuard {
    static constexpr GLenum kStore[8] = {GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS,
                                         GL_UNPACK_SKIP_PIXELS, GL_PACK_ALIGNMENT,  GL_PACK_ROW_LENGTH,
                                         GL_PACK_SKIP_ROWS,     GL_PACK_SKIP_PIXELS};
    GLint store[8], tex = 0, fbo = 0, unpack = 0, pack = 0;
    StateGuard() {
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &fbo);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        for (int i = 0; i < 8; ++i) {
            glGetIntegerv(kStore[i], &store[i]);
            glPixelStorei(kStore[i], (i == 0 || i == 4) ? 1 : 0);
        }
    }
    ~StateGuard() {
        for (int i = 0; i < 8; ++i) glPixelStorei(kStore[i], store[i]);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(unpack));
        glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(pack));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(fbo));
        gBind(GL_TEXTURE_2D, static_cast<GLuint>(tex));
        for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i) {
        }
    }
};

void forget() {
    for (auto &m : gGameTex) m.store(0);
    std::memset(g.tested, 0, sizeof(g.tested));
    g.matches = 0;
    g.frames = 0;
    g.allocated = false;
    gApplied = false;
}

// Is texture `id` a copy of the skin? Compares the fully opaque texels.
bool isSkin(GLuint id, int w, int h, GLuint fbo, bool &swapRB, GLint &format) {
    gBind(GL_TEXTURE_2D, id);
    GLint fmt = GL_RGBA8;
    if (gLevelParam) {
        GLint tw = 0, th = 0;
        gLevelParam(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
        gLevelParam(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
        gLevelParam(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &fmt);
        if (tw != w || th != h) return false;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, id, 0);
    if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;
    g.readback.assign(static_cast<std::size_t>(w) * h * 4, 0);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g.readback.data());
    int opaque = 0, same = 0, swapped = 0;
    for (std::size_t i = 0; i < g.readback.size(); i += 4) {
        if (g.skin[i + 3] != 255) continue;
        ++opaque;
        const std::uint8_t *a = &g.readback[i], *b = &g.skin[i];
        if (a[3] != 255 || std::abs(a[1] - b[1]) > 2) continue;
        if (std::abs(a[0] - b[0]) <= 2 && std::abs(a[2] - b[2]) <= 2) ++same;
        if (std::abs(a[0] - b[2]) <= 2 && std::abs(a[2] - b[0]) <= 2) ++swapped;
    }
    if (opaque < 100) return false;
    const int need = opaque - opaque / 50;
    if (same < need && swapped < need) return false;
    swapRB = same < need;
    format = fmt == GL_SRGB8_ALPHA8 ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    return true;
}

void upload(float seconds) {
    if (g.map.skinW != gSkinW || g.map.skinH != gSkinH) g.map = crack::buildMap(gSkinW, gSkinH);
    crack::paint(g.map, g.skin.data(), g.style, seconds, g.painted);
    if (g.swapRB) {
        for (std::size_t i = 0; i < g.painted.size(); i += 4) std::swap(g.painted[i], g.painted[i + 2]);
    }
    const int w = g.map.skinW * g.map.scale, h = g.map.skinH * g.map.scale;
    GLuint ours = gOurTex.load();
    if (!ours) glGenTextures(1, &ours);
    gBind(GL_TEXTURE_2D, ours);
    if (!g.allocated) {
        glTexImage2D(GL_TEXTURE_2D, 0, g.format, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, g.painted.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g.allocated = true;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g.painted.data());
    }
    glGenerateMipmap(GL_TEXTURE_2D);
    gOurTex.store(ours, std::memory_order_release);
}

void onFrame() {
    if (!gActive.load(std::memory_order_relaxed) || eglGetCurrentContext() == EGL_NO_CONTEXT) return;
    std::lock_guard lock(gMutex);
    if (gSkin.empty()) return;
    StateGuard guard;
    if (g.gen != gSkinGen) {
        forget();
        g.gen = gSkinGen;
        g.skin = gSkin;
        g.map = {};
    }
    if (gRescan.exchange(false)) forget();
    ++g.frames;
    bool repaint = false;

    if (g.matches < kMaxMatches && g.frames < kSearchFrames) {
        GLuint fbo = 0;
        glGenFramebuffers(1, &fbo);
        int tests = 0;
        for (int word = 0; word < kMaxIds / 32 && tests < kTestsPerFrame; ++word) {
            std::uint32_t fresh = gSeen[word].load(std::memory_order_relaxed) & ~g.tested[word];
            while (fresh && tests < kTestsPerFrame && g.matches < kMaxMatches) {
                const int bit = __builtin_ctz(fresh);
                fresh &= fresh - 1;
                g.tested[word] |= 1u << bit;
                const GLuint id = word * 32 + bit;
                if (id == gOurTex.load() || !glIsTexture(id)) continue;
                ++tests;
                bool swapRB = false;
                GLint format = GL_RGBA8;
                if (!isSkin(id, gSkinW, gSkinH, fbo, swapRB, format)) continue;
                if (!g.matches) {
                    g.swapRB = swapRB;
                    g.format = format;
                    repaint = true;
                }
                gGameTex[g.matches++].store(id);
                char line[120];
                std::snprintf(line, sizeof(line), "skin texture found: id=%u %dx%d swapRB=%d srgb=%d", id, gSkinW,
                              gSkinH, swapRB ? 1 : 0, format == GL_SRGB8_ALPHA8 ? 1 : 0);
                if (gLog) gLog(line);
            }
        }
        glDeleteFramebuffers(1, &fbo);
    }

    if (!g.matches) {
        if (g.frames == kGiveUpFrames && gLog) gLog("skin texture not found yet: cracks unavailable");
        return;
    }
    gApplied = true;
    const auto now = std::chrono::steady_clock::now();
    if (!(g.style == gStyle)) {
        g.style = gStyle;
        repaint = true;
    }
    if (repaint || (g.style.animate && now - g.lastPaint > std::chrono::milliseconds(66))) {
        g.lastPaint = now;
        upload(std::chrono::duration<float>(now - g.start).count());
    }
}

EGLBoolean swapDetour(EGLDisplay display, EGLSurface surface) {
    onFrame();
    return gSwap(display, surface);
}

}  // namespace

bool install(Log log) {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [&] {
        gLog = log;
        void *gles = dlopen("libGLESv2.so", RTLD_NOW);
        void *egl = dlopen("libEGL.so", RTLD_NOW);
        void *bind = gles ? dlsym(gles, "glBindTexture") : nullptr;
        void *swap = egl ? dlsym(egl, "eglSwapBuffers") : nullptr;
        void *del = gles ? dlsym(gles, "glDeleteTextures") : nullptr;
        gLevelParam = reinterpret_cast<LevelParamFn>(eglGetProcAddress("glGetTexLevelParameteriv"));
        ok = bind && swap && del &&
             pl::memory::hook(del, reinterpret_cast<void *>(deleteDetour), reinterpret_cast<void **>(&gDelete)) == 0 &&
             pl::memory::hook(bind, reinterpret_cast<void *>(bindDetour), reinterpret_cast<void **>(&gBind)) == 0 &&
             pl::memory::hook(swap, reinterpret_cast<void *>(swapDetour), reinterpret_cast<void **>(&gSwap)) == 0;
        if (log) log(ok ? "skin look hooks installed" : "skin look hooks FAILED");
    });
    return ok;
}

void setSkin(const std::uint8_t *rgba, int width, int height) {
    std::lock_guard lock(gMutex);
    const std::size_t size = static_cast<std::size_t>(width) * height * 4;
    if (width == gSkinW && height == gSkinH && gSkin.size() == size && std::memcmp(gSkin.data(), rgba, size) == 0) return;
    gSkin.assign(rgba, rgba + size);
    gSkinW = width;
    gSkinH = height;
    ++gSkinGen;
}

void setStyle(const crack::Style &style) {
    std::lock_guard lock(gMutex);
    gStyle = style;
}

void setActive(bool active) {
    if (gActive.exchange(active, std::memory_order_relaxed) != active && active) gRescan = true;  // ids may be stale
}

bool applied() { return gApplied.load(std::memory_order_relaxed); }

}  // namespace fc::skin
