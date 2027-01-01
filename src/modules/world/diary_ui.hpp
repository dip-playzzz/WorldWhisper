// The diary screen: what to draw and where it can be tapped. No game code, so it runs on a PC.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace worldwhisper::diary {

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && py >= y && px <= x + w && py <= y + h; }
};
struct Place { float x, y; };  // fractions of the free space

inline float along(float f, float screen, float size) { return std::clamp(f, 0.0f, 1.0f) * std::max(0.0f, screen - size); }
inline float fractionOf(float p, float screen, float size) {
    return screen > size ? std::clamp(p / (screen - size), 0.0f, 1.0f) : 0.0f;
}
constexpr float BookW = 1130, BookH = 640;
inline float scaleFor(float sw, float sh) { return std::max(0.1f, std::min(sw * 0.8f / BookW, sh * 0.92f / BookH)); }
inline Rect bookRect(float sw, float sh, Place p) {
    const float s = scaleFor(sw, sh);
    return {along(p.x, sw, BookW * s), along(p.y, sh, BookH * s), BookW * s, BookH * s};
}
inline Rect buttonRect(float sw, float sh, Place p) {
    const float d = std::max(64.0f, sh * 0.115f);
    return {along(p.x, sw, d), along(p.y, sh, d), d, d};
}

enum class Act { None, Toggle, Drag, Block, Section, Filter, Select, Prev, Next, NewEntry, Close, Focus, Done,
                 Attach, Save, Cancel, Star, Edit, Delete, Slot };
enum class Field { None, Title, Text, Search };
enum class Kind { Rect, Text, Image };
enum class Art { Book, Closed, Open };

struct Item { Kind kind; Rect r; std::uint32_t color = 0; float size = 0; std::string text; Art art = Art::Book; };
struct Hit { Rect r; Act act; int arg = 0; };
struct Screen { std::vector<Item> items; std::vector<Hit> hits; };

struct Entry { std::string key, title, text, date, where; bool automatic = false, starred = false; long long when = 0; };

struct State {
    int section = 2;  // Overview, Biomes, Memories, Timeline, Milestones
    int filter = 0;   // All, Manual, Auto
    bool oldestFirst = false, starredOnly = false;
    int page = 0;
    std::string selected;  // key of the entry shown on the right
    bool form = false, attach = true, confirmDelete = false;
    std::string editing;  // key being edited, empty for a new entry
    std::string title, text, search;
    Field focus = Field::None;
};

struct Model {
    std::string world, message, status;  // message replaces the pages
    bool server = false;
    std::vector<Entry> entries;
    std::vector<std::string> rows;  // for the other sections
};

// ---- text helpers (UTF-8) ----
inline std::size_t glyphs(const std::string& s) {
    return static_cast<std::size_t>(std::count_if(s.begin(), s.end(), [](char c) { return (c & 0xC0) != 0x80; }));
}
inline void eraseLast(std::string& s) {
    while (!s.empty()) {
        const char c = s.back();
        s.pop_back();
        if ((c & 0xC0) != 0x80) break;
    }
}
inline std::size_t bytesFor(const std::string& s, std::size_t count) {
    std::size_t i = 0;
    while (i < s.size() && count) {
        ++i;
        while (i < s.size() && (s[i] & 0xC0) == 0x80) ++i;
        --count;
    }
    return i;
}
inline std::string fit(const std::string& s, std::size_t limit) {
    return glyphs(s) <= limit ? s : s.substr(0, bytesFor(s, limit > 2 ? limit - 2 : 0)) + "..";
}
inline std::vector<std::string> wrap(const std::string& s, std::size_t limit) {
    std::vector<std::string> lines(1);
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '\n') { lines.emplace_back(); ++i; continue; }
        if (s[i] == ' ') {
            if (!lines.back().empty() && glyphs(lines.back()) < limit) lines.back() += ' ';
            ++i;
            continue;
        }
        std::size_t end = s.find_first_of(" \n", i);
        if (end == std::string::npos) end = s.size();
        std::string word = s.substr(i, end - i);
        i = end;
        if (!lines.back().empty() && glyphs(lines.back()) + glyphs(word) > limit) lines.emplace_back();
        while (glyphs(word) > limit) {
            const auto cut = bytesFor(word, limit);
            lines.back() = word.substr(0, cut);
            word.erase(0, cut);
            lines.emplace_back();
        }
        lines.back() += word;
    }
    return lines;
}

// Entries left after filter and search, sorted.
inline std::vector<const Entry*> visible(const State& s, const Model& m) {
    const auto lower = [](std::string v) {
        for (auto& c : v) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        return v;
    };
    const auto needle = lower(s.search);
    std::vector<const Entry*> out;
    for (const auto& e : m.entries) {
        if ((s.filter == 1 && e.automatic) || (s.filter == 2 && !e.automatic) || (s.starredOnly && !e.starred)) continue;
        if (!needle.empty() && lower(e.title + " " + e.text).find(needle) == std::string::npos) continue;
        out.push_back(&e);
    }
    std::stable_sort(out.begin(), out.end(), [&](const Entry* a, const Entry* b) {
        return s.oldestFirst ? a->when < b->when : a->when > b->when;
    });
    return out;
}

inline Screen build(State& state, const Model& model, float sw, float sh, Place book, Place button, bool open) {
    Screen out;
    static constexpr std::uint32_t Ink = 0xFF3B2A1AU, Soft = 0xFF7A6242U, Light = 0xFFF3E6C4U, Field_ = 0xFFF6EBCBU,
                            Line = 0xFF8A6E45U, Chosen = 0xFFDCB974U, Leather = 0xFF5A3620U, Red = 0xFF8C2F22U;
    const float s = scaleFor(sw, sh);
    const Rect all = bookRect(sw, sh, book);
    const auto at = [&](float x, float y, float w, float h) { return Rect{all.x + (130 + x) * s, all.y + y * s, w * s, h * s}; };
    const auto fill = [&](Rect r, std::uint32_t c) { out.items.push_back({Kind::Rect, r, c, 0, {}}); };
    // The launcher centres text in its box, so the box width is the estimated text width.
    const auto textAt = [&](Rect r, const std::string& value, float size, std::uint32_t c, bool centre) {
        if (value.empty()) return;
        const float px = size, width = static_cast<float>(glyphs(value)) * px * 0.48f;
        const float x = centre ? r.x + (r.w - width) / 2 : r.x;
        out.items.push_back({Kind::Text, {x, r.y + (r.h - px) / 2, width, px}, c, px, value});
    };
    const auto label = [&](float x, float y, const std::string& v, float size, std::uint32_t c = 0xFF3B2A1AU) {
        textAt(at(x, y, 380, size * 1.3f), v, size * s, c, false);
    };
    const auto box = [&](float x, float y, float w, float h, std::uint32_t inside) {
        fill(at(x, y, w, h), Line);
        fill(at(x + 2, y + 2, w - 4, h - 4), inside);
    };
    const auto press = [&](float x, float y, float w, float h, const std::string& v, Act act, int arg = 0,
                           bool on = false) {
        box(x, y, w, h, on ? Chosen : Field_);
        textAt(at(x, y, w, h), v, 19 * s, Ink, true);
        out.hits.push_back({at(x, y, w, h), act, arg});
    };

    if (open) {
        static constexpr const char* Names[5]{"Overview", "Biomes", "Memories", "Timeline", "Milestones"};
        for (int i = 0; i < 5; ++i) {
            const Rect tab{all.x + (i == state.section ? 4.0f : 18.0f) * s, all.y + (90 + 72 * i) * s,
                           (i == state.section ? 140.0f : 126.0f) * s, 60 * s};
            fill(tab, 0xFF2B170CU);
            fill({tab.x + 3 * s, tab.y + 3 * s, tab.w - 3 * s, tab.h - 6 * s}, i == state.section ? Chosen : Leather);
            textAt(tab, Names[i], 20 * s, i == state.section ? Ink : Light, true);
            out.hits.push_back({tab, Act::Section, i});
        }
        out.items.push_back({Kind::Image, at(0, 0, 1000, 640), 0xFFFFFFFFU, 0, {}, Art::Book});
        // Order matters: the first matching hit wins, so the catch-all areas go last.
        press(720, 48, 110, 32, "+ Entry", Act::NewEntry);
        press(842, 48, 90, 32, "Close", Act::Close);
        label(74, 52, fit(model.world, 30), 24);

        if (!model.message.empty()) {
            label(74, 110, model.message, 22);
        } else if (state.section != 2) {
            label(540, 92, Names[state.section], 22, Soft);
            constexpr std::size_t PerPage = 11, PerSpread = 22;
            const int pages = static_cast<int>(std::max<std::size_t>(1, (model.rows.size() + PerSpread - 1) / PerSpread));
            state.page = std::clamp(state.page, 0, pages - 1);
            const auto first = static_cast<std::size_t>(state.page) * PerSpread;
            for (std::size_t i = first; i < model.rows.size() && i < first + PerSpread; ++i) {
                const auto n = i - first;
                label(n < PerPage ? 74 : 540, 124 + 36.0f * static_cast<float>(n % PerPage), fit(model.rows[i], 40), 20);
            }
            press(74, 540, 110, 32, "Previous", Act::Prev);
            label(250, 545, std::to_string(state.page + 1) + "/" + std::to_string(pages), 19);
            press(340, 540, 90, 32, "Next", Act::Next);
            if (state.section == 0 && model.server) {
                press(540, 540, 120, 32, "Slot -", Act::Slot, -1);
                press(672, 540, 120, 32, "Slot +", Act::Slot, 1);
            }
        } else {
            // left page: filters, search, list
            press(72, 92, 54, 30, "All", Act::Filter, 0, state.filter == 0);
            press(130, 92, 72, 30, "Manual", Act::Filter, 1, state.filter == 1);
            press(206, 92, 60, 30, "Auto", Act::Filter, 2, state.filter == 2);
            press(270, 92, 98, 30, state.oldestFirst ? "Oldest" : "Newest", Act::Filter, 3);
            press(372, 92, 66, 30, "Star", Act::Filter, 4, state.starredOnly);
            box(72, 130, 366, 34, Field_);
            label(82, 137, state.search.empty() ? "Search memories" : fit(state.search, 34), 18, state.search.empty() ? Soft : Ink);
            out.hits.push_back({at(72, 130, 366, 34), Act::Focus, static_cast<int>(Field::Search)});

            const auto list = visible(state, model);
            constexpr std::size_t PerPage = 6;
            const int pages = static_cast<int>(std::max<std::size_t>(1, (list.size() + PerPage - 1) / PerPage));
            state.page = std::clamp(state.page, 0, pages - 1);
            const auto first = static_cast<std::size_t>(state.page) * PerPage;
            for (std::size_t i = first; i < list.size() && i < first + PerPage; ++i) {
                const Entry& e = *list[i];
                const float y = 174 + 59.0f * static_cast<float>(i - first);
                if (e.key == state.selected && !state.form) box(72, y, 366, 56, Chosen);
                label(82, y + 5, fit((e.starred ? "* " : "") + e.title, 34), 20);
                label(82, y + 30, e.date + (e.automatic ? " - AUTO" : ""), 16, Soft);
                out.hits.push_back({at(72, y, 366, 56), Act::Select, static_cast<int>(i)});
            }
            if (list.empty()) label(82, 200, "Nothing here yet", 20, Soft);
            press(74, 540, 110, 32, "Previous", Act::Prev);
            label(250, 545, std::to_string(state.page + 1) + "/" + std::to_string(pages), 19);
            press(340, 540, 90, 32, "Next", Act::Next);

            // right page: the form, or the selected entry
            if (state.form) {
                label(548, 92, state.editing.empty() ? "NEW ENTRY" : "EDIT ENTRY", 20);
                label(548, 128, "TITLE", 18, Soft);
                box(548, 152, 378, 40, Field_);
                label(558, 161, fit(state.title, 36), 20);
                out.hits.push_back({at(548, 152, 378, 40), Act::Focus, static_cast<int>(Field::Title)});
                label(548, 204, "TEXT", 18, Soft);
                box(548, 228, 378, 216, Field_);
                const auto lines = wrap(state.text, 38);
                for (std::size_t i = 0; i < lines.size() && i < 8; ++i)
                    label(558, 236 + 25.0f * static_cast<float>(i), lines[i], 19);
                out.hits.push_back({at(548, 228, 378, 216), Act::Focus, static_cast<int>(Field::Text)});
                press(548, 458, 30, 30, state.attach ? "X" : "", Act::Attach);
                label(590, 463, "Attach coordinates", 19);
                out.hits.push_back({at(578, 458, 260, 30), Act::Attach});
                press(600, 540, 120, 34, "Cancel", Act::Cancel);
                press(734, 540, 120, 34, "Save", Act::Save);
            } else {
                const Entry* chosen = nullptr;
                for (const auto* e : list) if (e->key == state.selected) chosen = e;
                if (chosen) {
                    const auto title = wrap(chosen->title, 32);
                    for (std::size_t i = 0; i < title.size() && i < 2; ++i)
                        label(548, 94 + 30.0f * static_cast<float>(i), title[i], 24);
                    label(548, 160, chosen->date, 17, Soft);
                    const auto lines = wrap(chosen->text, 38);
                    for (std::size_t i = 0; i < lines.size() && i < 11; ++i)
                        label(548, 196 + 26.0f * static_cast<float>(i), lines[i], 19);
                    label(548, 500, chosen->where, 17, Soft);
                    press(548, 540, 100, 34, chosen->starred ? "Unstar" : "Star", Act::Star);
                    if (!chosen->automatic) {
                        press(660, 540, 100, 34, "Edit", Act::Edit);
                        press(772, 540, 150, 34, state.confirmDelete ? "Tap again" : "Delete", Act::Delete);
                        if (state.confirmDelete) fill(at(776, 568, 142, 3), Red);
                    }
                } else {
                    label(548, 200, "Pick a memory, or add one", 20, Soft);
                }
            }
        }
        if (!model.status.empty()) label(548, 582, model.status, 17, Red);
        out.hits.push_back({at(0, 0, 1000, 88), Act::Drag});
        out.hits.push_back({at(0, 0, 1000, 640), Act::Block});
    }

    const Rect b = buttonRect(sw, sh, button);
    out.items.push_back({Kind::Image, b, 0xFFFFFFFFU, 0, {}, open ? Art::Open : Art::Closed});
    out.hits.insert(out.hits.begin(), {b, Act::Toggle});

    // Typing bar at the top of the screen, above where the keyboard appears.
    if (state.focus != Field::None) {
        const Rect bar{sw * 0.08f, sh * 0.02f, sw * 0.84f, sh * 0.34f};
        const float size = std::max(18.0f, sh * 0.042f);
        fill(bar, 0xFF2B170CU);
        fill({bar.x + 4, bar.y + 4, bar.w - 8, bar.h - 8}, Field_);
        const std::string& value = state.focus == Field::Title ? state.title
                                 : state.focus == Field::Text ? state.text : state.search;
        textAt({bar.x + 20, bar.y + 10, bar.w, size},
               state.focus == Field::Title ? "Title" : state.focus == Field::Text ? "Text" : "Search", size * 0.8f, Soft, false);
        const auto lines = wrap(value + "_", static_cast<std::size_t>(std::max(10.0f, (bar.w - 40) / (size * 0.52f))));
        const std::size_t from = lines.size() > 4 ? lines.size() - 4 : 0;
        for (std::size_t i = from; i < lines.size(); ++i)
            textAt({bar.x + 20, bar.y + 12 + size * (1.1f + 1.15f * static_cast<float>(i - from)), bar.w, size},
                   lines[i], size, Ink, false);
        const Rect done{bar.x + bar.w - size * 4.5f, bar.y + 10, size * 4, size * 1.5f};
        fill(done, Leather);
        textAt(done, "Done", size, Light, true);
        // While typing, any tap outside the bar only closes the keyboard.
        out.hits = {{done, Act::Done}, {bar, Act::Block}, {{0, 0, sw, sh}, Act::Done}};
    }
    return out;
}

// One finger at a time. Android actions: 0 down, 1 up, 2 move, 3 cancel, 5/6 extra finger down/up.
struct Result { bool consume = false, redraw = false, save = false; Act act = Act::None; int arg = 0; };

class Gesture {
public:
    void reset() { mPointer = -1; mMoved = false; }

    Result handle(int action, int pointer, float x, float y, float sw, float sh, const Screen& screen,
                  Place& book, Place& button) {
        Result result;
        if (action == 0 || action == 5) {
            if (action == 0) reset();
            if (mPointer >= 0) return result;
            for (const auto& hit : screen.hits) {
                if (!hit.r.contains(x, y)) continue;
                mPointer = pointer;
                mHit = hit;
                mDownX = x;
                mDownY = y;
                const Rect grabbed = hit.act == Act::Toggle ? hit.r : bookRect(sw, sh, book);
                mOffsetX = x - grabbed.x;
                mOffsetY = y - grabbed.y;
                result.consume = true;
                break;
            }
            return result;
        }
        if (mPointer < 0) return result;
        const bool draggable = mHit.act == Act::Toggle || mHit.act == Act::Drag;
        if (action != 3 && pointer != mPointer) return result;
        result.consume = true;
        if (action == 2) {
            const float dx = x - mDownX, dy = y - mDownY, limit = std::max(12.0f, sh * 0.015f);
            if (dx * dx + dy * dy > limit * limit) mMoved = true;
            if (mMoved && draggable) {
                const bool small = mHit.act == Act::Toggle;
                const Rect size = small ? buttonRect(sw, sh, button) : bookRect(sw, sh, book);
                (small ? button : book) = Place{fractionOf(x - mOffsetX, sw, size.w), fractionOf(y - mOffsetY, sh, size.h)};
                result.redraw = true;
            }
        } else if (action == 1 || action == 6 || action == 3) {
            if (mMoved) result.save = draggable;
            else if (action != 3) {
                result.act = mHit.act;
                result.arg = mHit.arg;
                result.redraw = true;
            }
            reset();
        }
        return result;
    }

private:
    int mPointer = -1;
    Hit mHit{{}, Act::None};
    bool mMoved = false;
    float mDownX = 0, mDownY = 0, mOffsetX = 0, mOffsetY = 0;
};

}
