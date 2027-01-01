// The launcher functions the diary needs, looked up at run time (same layout as LeviTunes).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace worldwhisper::launcher {

struct DrawCommand {
    int type;  // 0 text, 3 filled rectangle, 6 image
    float x, y, w, h, x3, y3;
    std::uint32_t color;
    float size;
    std::string text, fontId, imageId;  // the mod and the launcher both use libc++
};
#ifdef _LIBCPP_VERSION
static_assert(sizeof(DrawCommand) == 112, "draw command layout mismatch");
#endif

struct Input {
    void (*registerTouch)(bool (*)(int, int, float, float));
    void (*registerKey)(bool (*)(int, unsigned, bool));
    void (*showKeyboard)();
    void (*hideKeyboard)();
    void (*registerMouse)(bool (*)(int, bool));
    void (*registerText)(bool (*)(const char*, std::size_t));
};

struct Api {
    Input* input = nullptr;
    void (*submit)(const char*, std::size_t, const DrawCommand*, std::size_t) = nullptr;
    bool (*image)(const char*, std::size_t, const std::uint8_t*, std::size_t, int, int) = nullptr;
};

}
