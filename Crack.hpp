#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace fc::crack {

struct Style {
    std::uint32_t crack1 = 0x35F2D0, crack2 = 0x7A5CFF, fill = 0x0A1F2E;  // 0xRRGGBB
    float opacity = 0.45f;  // strength of `fill` over the real skin, 0..1
    bool animate = true;
    bool operator==(const Style &o) const {
        return crack1 == o.crack1 && crack2 == o.crack2 && fill == o.fill && opacity == o.opacity && animate == o.animate;
    }
};

// Per output texel: crack strength and fade phase. Built once per skin size.
struct Map {
    int skinW = 0, skinH = 0, scale = 1;
    std::vector<std::uint8_t> strength, phase;
};

inline float hash(int x, int y, int z, int salt) {
    std::uint32_t h = static_cast<std::uint32_t>(x) * 374761393u + static_cast<std::uint32_t>(y) * 668265263u +
                      static_cast<std::uint32_t>(z) * 2147483647u + static_cast<std::uint32_t>(salt) * 1274126177u;
    h = (h ^ (h >> 13)) * 1103515245u;
    return static_cast<float>((h ^ (h >> 16)) & 0xFFFFu) / 65535.0f;
}

// F2 - F1 of a 3D Voronoi pattern: close to 0 on the borders between cells (= the cracks).
inline float voronoiEdge(float px, float py, float pz) {
    constexpr float kCell = 3.2f;  // model pixels
    const int cx = static_cast<int>(std::floor(px / kCell)), cy = static_cast<int>(std::floor(py / kCell)),
              cz = static_cast<int>(std::floor(pz / kCell));
    float f1 = 1e9f, f2 = 1e9f;
    for (int x = cx - 1; x <= cx + 1; ++x)
        for (int y = cy - 1; y <= cy + 1; ++y)
            for (int z = cz - 1; z <= cz + 1; ++z) {
                const float dx = (x + hash(x, y, z, 1)) * kCell - px, dy = (y + hash(x, y, z, 2)) * kCell - py,
                            dz = (z + hash(x, y, z, 3)) * kCell - pz;
                const float d = dx * dx + dy * dy + dz * dz;
                if (d < f1) { f2 = f1; f1 = d; }
                else if (d < f2) f2 = d;
            }
    return std::sqrt(f2) - std::sqrt(f1);
}

// Position on the standard player model of a point in 64-wide skin coordinates, so that cracks
// continue across the edges of the model. Unknown areas fall back to the flat texture position.
inline void modelPoint(float u, float v, float *p) {
    struct Box { int u, v, w, h, d; float x, y, z; };
    static constexpr Box kBoxes[] = {
        {0, 0, 8, 8, 8, -4, 24, -4},    {32, 0, 8, 8, 8, -4, 24, -4},                                  // head, hat
        {16, 16, 8, 12, 4, -4, 12, -2}, {16, 32, 8, 12, 4, -4, 12, -2},                                // body
        {40, 16, 4, 12, 4, -8, 12, -2}, {40, 32, 4, 12, 4, -8, 12, -2},                                // right arm
        {32, 48, 4, 12, 4, 4, 12, -2},  {48, 48, 4, 12, 4, 4, 12, -2},                                 // left arm
        {0, 16, 4, 12, 4, -4, 0, -2},   {0, 32, 4, 12, 4, -4, 0, -2},                                  // right leg
        {16, 48, 4, 12, 4, 0, 0, -2},   {0, 48, 4, 12, 4, 0, 0, -2},                                   // left leg
    };
    for (const Box &b : kBoxes) {
        float lx = u - b.u, ly = v - b.v;
        if (lx < 0 || ly < 0 || lx >= 2 * (b.w + b.d) || ly >= b.d + b.h) continue;
        float x, y, z;
        if (ly < b.d) {  // top, bottom
            if (lx >= b.d && lx < b.d + b.w) { x = lx - b.d; y = b.h; z = ly; }
            else if (lx >= b.d + b.w && lx < b.d + 2 * b.w) { x = lx - b.d - b.w; y = 0; z = ly; }
            else continue;
        } else {
            y = b.h - (ly - b.d);
            if (lx < b.d) { x = 0; z = lx; }                                              // right side
            else if (lx < b.d + b.w) { x = lx - b.d; z = b.d; }                            // front
            else if (lx < 2 * b.d + b.w) { x = b.w; z = b.d - (lx - b.d - b.w); }          // left side
            else { x = b.w - (lx - 2 * b.d - b.w); z = 0; }                                // back
        }
        p[0] = b.x + x; p[1] = b.y + y; p[2] = b.z + z;
        return;
    }
    p[0] = u; p[1] = v; p[2] = 0;
}

inline Map buildMap(int skinW, int skinH) {
    Map m;
    m.skinW = skinW;
    m.skinH = skinH;
    m.scale = std::clamp(512 / skinW, 1, 8);
    const int w = skinW * m.scale, h = skinH * m.scale;
    m.strength.resize(static_cast<std::size_t>(w) * h);
    m.phase.resize(m.strength.size());
    const float toModel = 64.0f / w;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float p[3];
            modelPoint((x + 0.5f) * toModel, (y + 0.5f) * toModel, p);
            const float e = voronoiEdge(p[0] + 0.13f, p[1] + 0.29f, p[2] + 0.41f);
            const float s = e < 0.28f ? 1.0f : 0.45f * std::exp(-(e - 0.28f) / 0.3f);
            const float f = (p[0] * 0.7f + p[1] + p[2] * 0.5f) / 18.0f;
            const std::size_t i = static_cast<std::size_t>(y) * w + x;
            m.strength[i] = static_cast<std::uint8_t>(s * 255.0f);
            m.phase[i] = static_cast<std::uint8_t>((f - std::floor(f)) * 255.0f);
        }
    return m;
}

inline int channel(std::uint32_t rgb, int c) { return static_cast<int>((rgb >> (16 - 8 * c)) & 0xFFu); }

// Writes the finished RGBA texture (skin size * map.scale). Transparent skin texels stay transparent.
inline void paint(const Map &m, const std::uint8_t *skin, const Style &st, float seconds, std::vector<std::uint8_t> &out) {
    const int w = m.skinW * m.scale, h = m.skinH * m.scale;
    out.resize(static_cast<std::size_t>(w) * h * 4);
    int lut[256][3];
    for (int i = 0; i < 256; ++i) {
        const float t = 0.5f + 0.5f * std::sin(i / 255.0f * 6.2831853f + (st.animate ? seconds * 1.6f : 0.0f));
        for (int c = 0; c < 3; ++c)
            lut[i][c] = static_cast<int>(channel(st.crack1, c) * (1 - t) + channel(st.crack2, c) * t);
    }
    const int op = static_cast<int>(std::clamp(st.opacity, 0.0f, 1.0f) * 256.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t *row = skin + static_cast<std::size_t>(y / m.scale) * m.skinW * 4;
        for (int x = 0; x < w; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * w + x;
            const std::uint8_t *src = row + (x / m.scale) * 4;
            std::uint8_t *dst = out.data() + i * 4;
            const int s = m.strength[i] + (m.strength[i] >> 7);
            for (int c = 0; c < 3; ++c) {
                const int base = (src[c] * (256 - op) + channel(st.fill, c) * op) >> 8;
                dst[c] = static_cast<std::uint8_t>((base * (256 - s) + lut[m.phase[i]][c] * s) >> 8);
            }
            dst[3] = src[3];
        }
    }
}

}  // namespace fc::crack
