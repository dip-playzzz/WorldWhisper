// Paints the diary textures in code (RGBA), so no image files are needed.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace worldwhisper::art {

struct Image {
    int w = 0, h = 0;
    std::vector<std::uint8_t> rgba;

    Image(int width, int height) : w(width), h(height), rgba(static_cast<std::size_t>(width) * height * 4, 0) {}

    void put(int x, int y, std::uint32_t rgb, int noise = 0) {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        const auto hash = (static_cast<unsigned>(x) * 73856093U) ^ (static_cast<unsigned>(y) * 19349663U);
        const int n = noise ? static_cast<int>(((hash >> 7) ^ hash) % (2 * noise + 1)) - noise : 0;
        auto* p = &rgba[(static_cast<std::size_t>(y) * w + x) * 4];
        for (int i = 0; i < 3; ++i)
            p[i] = static_cast<std::uint8_t>(std::clamp(static_cast<int>((rgb >> (16 - 8 * i)) & 255) + n, 0, 255));
        p[3] = 255;
    }

    void round(int x, int y, int rw, int rh, int r, std::uint32_t rgb, int noise = 0) {
        for (int j = 0; j < rh; ++j)
            for (int i = 0; i < rw; ++i) {
                const int dx = std::max({r - i, 0, i - (rw - 1 - r)}), dy = std::max({r - j, 0, j - (rh - 1 - r)});
                if (dx * dx + dy * dy <= r * r) put(x + i, y + j, rgb, noise);
            }
    }

    // Black line around everything painted so far.
    void outline(int thickness) {
        const auto source = rgba;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                if (source[(static_cast<std::size_t>(y) * w + x) * 4 + 3]) continue;
                bool near = false;
                for (int dy = -thickness; dy <= thickness && !near; ++dy)
                    for (int dx = -thickness; dx <= thickness && !near; ++dx) {
                        const int sx = x + dx, sy = y + dy;
                        near = sx >= 0 && sy >= 0 && sx < w && sy < h && dx * dx + dy * dy <= thickness * thickness &&
                               source[(static_cast<std::size_t>(sy) * w + sx) * 4 + 3];
                    }
                if (near) put(x, y, 0x000000);
            }
    }
};

// Open book, 1000 x 640: leather cover, curved parchment pages, ring binding, brass corners.
inline Image book() {
    Image im(1000, 640);
    im.round(6, 6, 988, 628, 30, 0x2B170C);
    im.round(12, 12, 976, 616, 26, 0x6B3F22, 9);
    im.round(30, 30, 940, 580, 16, 0x4A2A16, 7);
    for (int x = 46; x < 954; ++x) {
        const bool left = x < 500;
        const float t = left ? (x - 46) / 454.0f : (953 - x) / 453.0f;  // 0 outer edge, 1 spine
        const int top = 42 + static_cast<int>(-14.0f * std::sin(t * 3.14159f) + 10.0f * t * t * t);
        const int bottom = 590 + static_cast<int>(-8.0f * std::sin(t * 3.14159f) + 8.0f * t * t * t);
        const float shade = 1.0f - 0.28f * std::pow(t, 6.0f) - 0.10f * std::pow(1.0f - t, 10.0f);
        const auto tone = static_cast<std::uint32_t>(0xEC * shade) << 16 |
                          static_cast<std::uint32_t>(0xDA * shade) << 8 | static_cast<std::uint32_t>(0xB4 * shade);
        for (int y = top; y < bottom; ++y) im.put(x, y, tone, 5);
        for (int y = bottom; y < bottom + 10; ++y) im.put(x, y, (y - bottom) % 3 == 2 ? 0x9E8560 : 0xD2BC90);
    }
    for (int y = 44; y < 604; ++y) im.put(499, y, 0x6E5436), im.put(500, y, 0x6E5436);
    for (int y = 70; y < 580; y += 36) {
        im.round(470, y - 2, 12, 14, 6, 0x5A4228);
        im.round(518, y - 2, 12, 14, 6, 0x5A4228);
        im.round(474, y, 52, 10, 5, 0x3A2114);
        im.round(478, y + 2, 44, 3, 1, 0x8C5A38);
    }
    for (int cx : {0, 1}) for (int cy : {0, 1})
        for (int j = 0; j < 60; ++j)
            for (int i = 0; i < 60 - j; ++i) {
                const int x = cx ? 993 - i : 6 + i, y = cy ? 633 - j : 6 + j;
                const bool edge = i < 3 || j < 3 || i + j > 55;
                im.put(x, y, edge ? 0x6E5018 : 0xC29A45, 8);
                if ((i - 14) * (i - 14) + (j - 14) * (j - 14) < 20) im.put(x, y, 0x6E5018);
            }
    return im;
}

// Book button, 96 x 96, with a black outline.
inline Image icon(bool open) {
    Image im(96, 96);
    if (open) {
        im.round(8, 22, 80, 56, 8, 0x7A4A2A, 6);
        im.round(13, 18, 33, 52, 4, 0xECDAB4);
        im.round(50, 18, 33, 52, 4, 0xECDAB4);
        im.round(46, 22, 4, 52, 1, 0x3E2414);
        for (int i = 0; i < 4; ++i) im.round(19, 28 + 9 * i, 21, 3, 1, 0xA8926C), im.round(56, 28 + 9 * i, 21, 3, 1, 0xA8926C);
        im.round(60, 68, 8, 18, 1, 0xC9A25A);
    } else {
        im.round(22, 16, 58, 72, 7, 0x3E2414);
        im.round(26, 20, 50, 64, 3, 0xECDAB4);
        im.round(18, 10, 56, 68, 7, 0x7A4A2A, 6);
        im.round(18, 10, 13, 68, 6, 0x57321C, 4);
        im.round(55, 10, 9, 32, 1, 0xC9A25A);
    }
    im.outline(4);
    return im;
}

}
