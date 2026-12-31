// Diary geometry and touch gestures. No game or launcher code, so it can be tested on a PC.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>

namespace worldwhisper::diary {

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && py >= y && px <= x + w && py <= y + h; }
};

// Saved positions are fractions of the free space, so they survive a screen size change.
struct Place { float x, y; };

inline float along(float fraction, float screen, float size) {
    return std::clamp(fraction, 0.0f, 1.0f) * std::max(0.0f, screen - size);
}

inline float fractionOf(float position, float screen, float size) {
    return screen > size ? std::clamp(position / (screen - size), 0.0f, 1.0f) : 0.0f;
}

constexpr int Tabs = 5;

struct Layout {
    float scale = 1;
    Rect bounds, cover, header, left, right, prev, next, tab[Tabs];
};

inline Layout layout(float screenW, float screenH, Place place) {
    constexpr float W = 1130, H = 560;
    Layout l;
    const float s = l.scale = std::max(0.1f, std::min(screenW * 0.75f / W, screenH * 0.85f / H));
    const float x = along(place.x, screenW, W * s), y = along(place.y, screenH, H * s);
    const auto rect = [&](float rx, float ry, float rw, float rh) { return Rect{x + rx * s, y + ry * s, rw * s, rh * s}; };
    l.bounds = rect(0, 0, W, H);
    l.cover = rect(150, 0, 900, H);
    l.header = rect(150, 0, 900, 64);
    l.left = rect(168, 64, 429, 478);
    l.right = rect(603, 64, 429, 478);
    l.prev = rect(1050, 180, 80, 90);
    l.next = rect(1050, 290, 80, 90);
    for (int i = 0; i < Tabs; ++i) l.tab[i] = rect(0, 72.0f + 80.0f * i, 150, 72);
    return l;
}

inline Rect button(float screenW, float screenH, Place place) {
    const float d = std::max(56.0f, screenH * 0.1f);
    return {along(place.x, screenW, d), along(place.y, screenH, d), d, d};
}

// Cuts a line to the page width without splitting a UTF-8 character.
inline std::string fit(const std::string& text, float width, float size) {
    const auto limit = static_cast<std::size_t>(std::max(4.0f, width / (size * 0.55f)));
    if (text.size() <= limit) return text;
    std::size_t end = limit - 3;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    return text.substr(0, end) + "...";
}

enum class Target { None, Button, Header, Page, Prev, Next, Tab };
enum class Action { None, Toggle, Prev, Next, Tab };

struct Result {
    bool consume = false;  // keep the touch away from the game
    bool redraw = false;
    bool save = false;     // a drag ended, store the new position
    Action action = Action::None;
    int tab = 0;
};

// One finger at a time. Android actions: 0 down, 1 up, 2 move, 3 cancel, 5/6 extra finger down/up.
class Gesture {
public:
    void reset() { mPointer = -1; mTarget = Target::None; mMoved = false; }

    Result handle(int action, int pointer, float px, float py, float screenW, float screenH,
                  bool open, Place& book, Place& atl) {
        Result result;
        if (action == 0 || action == 5) {
            if (action == 0) reset();  // a new first finger: forget any lost gesture
            if (mPointer >= 0) return result;
            const Rect b = button(screenW, screenH, atl);
            const Layout l = layout(screenW, screenH, book);
            Rect grabbed = b;
            if (b.contains(px, py)) mTarget = Target::Button;
            else if (!open) return result;
            else if (l.header.contains(px, py)) { mTarget = Target::Header; grabbed = l.bounds; }
            else if (l.prev.contains(px, py)) mTarget = Target::Prev;
            else if (l.next.contains(px, py)) mTarget = Target::Next;
            else if (l.cover.contains(px, py)) mTarget = Target::Page;
            else {
                for (int i = 0; i < Tabs; ++i)
                    if (l.tab[i].contains(px, py)) { mTarget = Target::Tab; mTab = i; }
                if (mTarget == Target::None) return result;
            }
            mPointer = pointer;
            mDownX = px;
            mDownY = py;
            mOffsetX = px - grabbed.x;
            mOffsetY = py - grabbed.y;
            result.consume = true;
            return result;
        }
        if (mPointer < 0) return result;
        const bool draggable = mTarget == Target::Button || mTarget == Target::Header;

        if (action == 3) {
            result.consume = true;
            result.save = mMoved;
            reset();
            return result;
        }
        // A move event may carry any finger; only follow ours.
        if (pointer != mPointer) return result;
        result.consume = true;

        if (action == 2) {
            const float dx = px - mDownX, dy = py - mDownY;
            const float threshold = std::max(12.0f, screenH * 0.015f);
            if (dx * dx + dy * dy > threshold * threshold) mMoved = true;
            if (mMoved && draggable) {
                const bool isButton = mTarget == Target::Button;
                const Rect size = isButton ? button(screenW, screenH, atl) : layout(screenW, screenH, book).bounds;
                Place& place = isButton ? atl : book;
                place = {fractionOf(px - mOffsetX, screenW, size.w), fractionOf(py - mOffsetY, screenH, size.h)};
                result.redraw = true;
            }
        } else if (action == 1 || action == 6) {
            if (mMoved) {
                result.save = draggable;
            } else if (mTarget == Target::Button) {
                result.action = Action::Toggle;
            } else if (mTarget == Target::Prev) {
                result.action = Action::Prev;
            } else if (mTarget == Target::Next) {
                result.action = Action::Next;
            } else if (mTarget == Target::Tab) {
                result.action = Action::Tab;
                result.tab = mTab;
            }
            result.redraw = result.action != Action::None;
            reset();
        }
        return result;
    }

private:
    int mPointer = -1, mTab = 0;
    Target mTarget = Target::None;
    bool mMoved = false;
    float mDownX = 0, mDownY = 0, mOffsetX = 0, mOffsetY = 0;
};

}
