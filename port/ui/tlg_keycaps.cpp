// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// Button icons: keyboard and mouse (issue #136); see tlg_keycaps.h. Keys are black caps with a
// white outline and the bound key's name; the move keys (left stick) are always the four-key
// upside-down T with a small yellow arrow per cap, whatever keys are bound; the camera (right
// stick) is a mouse with four arrows.

#include "tlg_keycaps.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "gpu/third_party/imgui/imstb_truetype.h"
#pragma clang diagnostic pop

extern "C" const unsigned char tlg_font_ttf[]; // tlg_overlay.cpp
extern "C" const unsigned char tlg_font_ttf_end[];

namespace TlgKeycaps {
namespace {

std::mutex mutex;
std::map<std::string, std::vector<std::string>> keys; ///< hint button -> bound key names
std::map<std::string, std::string> pad_places;          ///< hint button -> where it glows
std::string keys_text, pad_text;
std::atomic<uint32_t> version{1};
std::vector<std::string> sets; ///< slot -> button set

std::vector<std::string> Split(std::string_view text, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = std::min(text.find(sep, start), text.size());
        out.emplace_back(text.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

// ---- Drawing ----------------------------------------------------------------------------------

struct Color {
    float r, g, b, a;
};
constexpr Color CapFill{0.055f, 0.055f, 0.055f, 0.93f};
constexpr Color Outline{0.92f, 0.92f, 0.92f, 1.f};
constexpr Color Inner{0.36f, 0.36f, 0.36f, 1.f};
constexpr Color White{1.f, 1.f, 1.f, 1.f};
constexpr Color Arrow{1.f, 0.82f, 0.35f, 1.f};

struct Canvas {
    int w, h;
    std::vector<float> px; // premultiplied RGBA
    Canvas(int w_, int h_) : w(w_), h(h_), px(size_t(w_) * h_ * 4, 0.f) {}
    void Blend(int x, int y, Color c, float cover) {
        if (x < 0 || y < 0 || x >= w || y >= h || cover <= 0.f) return;
        const float a = c.a * std::min(cover, 1.f);
        float* p = &px[(size_t(y) * w + x) * 4];
        p[0] = c.r * a + p[0] * (1 - a);
        p[1] = c.g * a + p[1] * (1 - a);
        p[2] = c.b * a + p[2] * (1 - a);
        p[3] = a + p[3] * (1 - a);
    }
    // Signed distance to a rounded rectangle (negative inside).
    static float RoundRect(float px_, float py, float x0, float y0, float x1, float y1, float r) {
        const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
        const float hx = (x1 - x0) * 0.5f - r, hy = (y1 - y0) * 0.5f - r;
        const float qx = std::fabs(px_ - cx) - hx, qy = std::fabs(py - cy) - hy;
        const float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - r;
    }
    void FillRound(float x0, float y0, float x1, float y1, float r, Color c) {
        for (int y = int(y0) - 1; y <= int(y1) + 1; ++y)
            for (int x = int(x0) - 1; x <= int(x1) + 1; ++x)
                Blend(x, y, c, 0.5f - RoundRect(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r));
    }
    void StrokeRound(float x0, float y0, float x1, float y1, float r, float width, Color c) {
        for (int y = int(y0) - 2; y <= int(y1) + 2; ++y)
            for (int x = int(x0) - 2; x <= int(x1) + 2; ++x) {
                const float d = std::fabs(RoundRect(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r));
                Blend(x, y, c, width * 0.5f + 0.5f - d);
            }
    }
    void Line(float x0, float y0, float x1, float y1, float width, Color c) {
        const float dx = x1 - x0, dy = y1 - y0, len2 = std::max(dx * dx + dy * dy, 1e-6f);
        for (int y = int(std::min(y0, y1)) - 2; y <= int(std::max(y0, y1)) + 2; ++y)
            for (int x = int(std::min(x0, x1)) - 2; x <= int(std::max(x0, x1)) + 2; ++x) {
                const float t = std::clamp(((x + 0.5f - x0) * dx + (y + 0.5f - y0) * dy) / len2, 0.f, 1.f);
                const float ex = x + 0.5f - (x0 + dx * t), ey = y + 0.5f - (y0 + dy * t);
                Blend(x, y, c, width * 0.5f + 0.5f - std::sqrt(ex * ex + ey * ey));
            }
    }
    // A small filled triangle pointing along (dx, dy).
    void Arrowhead(float cx, float cy, float dx, float dy, float s, Color c) {
        const float px_ = -dy, py = dx;
        const float ax = cx + dx * s, ay = cy + dy * s;
        const float bx = cx - dx * s + px_ * s, by = cy - dy * s + py * s;
        const float qx = cx - dx * s - px_ * s, qy = cy - dy * s - py * s;
        auto edge = [](float x0, float y0, float x1, float y1, float x, float y) {
            const float ex = x1 - x0, ey = y1 - y0;
            return ((x - x0) * ey - (y - y0) * ex) / std::sqrt(ex * ex + ey * ey);
        };
        const float sign = edge(ax, ay, bx, by, qx, qy) > 0 ? 1.f : -1.f;
        for (int y = int(cy - s) - 2; y <= int(cy + s) + 2; ++y)
            for (int x = int(cx - s) - 2; x <= int(cx + s) + 2; ++x) {
                const float X = x + 0.5f, Y = y + 0.5f;
                const float d = std::min({sign * edge(ax, ay, bx, by, X, Y),
                                          sign * edge(bx, by, qx, qy, X, Y),
                                          sign * edge(qx, qy, ax, ay, X, Y)});
                Blend(x, y, c, d + 0.5f);
            }
    }
};

stbtt_fontinfo* Font() {
    static stbtt_fontinfo font;
    static const bool ok = stbtt_InitFont(&font, tlg_font_ttf, stbtt_GetFontOffsetForIndex(tlg_font_ttf, 0)) != 0;
    return ok ? &font : nullptr;
}

std::vector<int> Codepoints(const std::string& text) {
    std::vector<int> out;
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = text[i];
        int cp = c, n = 1;
        if (c >= 0xf0) cp = c & 7, n = 4;
        else if (c >= 0xe0) cp = c & 15, n = 3;
        else if (c >= 0xc0) cp = c & 31, n = 2;
        for (int k = 1; k < n && i + k < text.size(); ++k) cp = cp << 6 | (text[i + k] & 63);
        out.push_back(cp);
        i += n;
    }
    return out;
}

float TextWidth(const std::string& text, float size) {
    stbtt_fontinfo* font = Font();
    if (!font) return 0;
    const float scale = stbtt_ScaleForPixelHeight(font, size);
    float w = 0;
    for (int cp : Codepoints(text)) {
        int advance, lsb;
        stbtt_GetCodepointHMetrics(font, cp, &advance, &lsb);
        w += advance * scale;
    }
    return w;
}

// Text centred on (cx, cy); a light bold look from a second pass half a pixel to the right.
void Text(Canvas& c, const std::string& text, float size, float cx, float cy, Color color) {
    stbtt_fontinfo* font = Font();
    if (!font) return;
    const float scale = stbtt_ScaleForPixelHeight(font, size);
    int ascent, descent, gap;
    stbtt_GetFontVMetrics(font, &ascent, &descent, &gap);
    const float cap_h = ascent * scale * 0.72f; // capital height, about
    float x = cx - TextWidth(text, size) * 0.5f;
    const float base = cy + cap_h * 0.5f;
    for (int cp : Codepoints(text)) {
        int advance, lsb;
        stbtt_GetCodepointHMetrics(font, cp, &advance, &lsb);
        int w, h, xo, yo;
        unsigned char* bmp = stbtt_GetCodepointBitmapSubpixel(font, scale, scale, x - std::floor(x), 0, cp,
                                                              &w, &h, &xo, &yo);
        if (bmp) {
            for (int y = 0; y < h; ++y)
                for (int i = 0; i < w; ++i) {
                    const float cover = bmp[y * w + i] / 255.f;
                    c.Blend(int(std::floor(x)) + xo + i, int(base) + yo + y, color, cover);
                    c.Blend(int(std::floor(x)) + xo + i + 1, int(base) + yo + y, color, cover * 0.45f);
                }
            stbtt_FreeBitmap(bmp, nullptr);
        }
        x += advance * scale;
    }
}

// The name on the cap: SDL's key names made short.
std::string Label(const std::string& name) {
    static const std::pair<const char*, const char*> shorter[] = {
        {"Left Shift", "Shift"}, {"Right Shift", "Shift"}, {"Left Ctrl", "Ctrl"}, {"Right Ctrl", "Ctrl"},
        {"Left Alt", "Alt"}, {"Right Alt", "Alt"}, {"Left GUI", "Win"}, {"Right GUI", "Win"},
        {"Return", "Enter"}, {"Escape", "Esc"}, {"Backspace", "Bksp"}, {"CapsLock", "Caps"},
        {"PageUp", "PgUp"}, {"PageDown", "PgDn"}, {"Delete", "Del"}, {"Insert", "Ins"},
        {"Up", "\xe2\x86\x91"}, {"Down", "\xe2\x86\x93"}, {"Left", "\xe2\x86\x90"}, {"Right", "\xe2\x86\x92"},
        {"Mouse X1", "M4"}, {"Mouse X2", "M5"}, {"Wheel Up", "Wheel\xe2\x86\x91"},
        {"Wheel Down", "Wheel\xe2\x86\x93"}, {"Wheel Left", "Wheel\xe2\x86\x90"}, {"Wheel Right", "Wheel\xe2\x86\x92"},
    };
    for (const auto& [from, to] : shorter)
        if (name == from) return to;
    if (name.rfind("Keypad ", 0) == 0) return "Num" + name.substr(7);
    return name.empty() ? "?" : name;
}

bool IsMouseButton(const std::string& name) {
    return name == "Mouse Left" || name == "Mouse Right" || name == "Mouse Middle";
}

// ---- Layout (game picture space, 256x128) -----------------------------------------------------

constexpr float CapH = 28, CapMin = 28, Gap = 3;
constexpr float MouseW = 30, MouseH = 44;

float CapWidth(const std::string& label) {
    const float size = Codepoints(label).size() <= 2 ? 15.f : 11.f;
    return std::max(CapMin, TextWidth(label, size) + 12);
}

// One thing on the picture: a key or mouse (one of the hint button's sources) or a cluster.
struct Item {
    enum Kind { Cap, Mouse, Cluster, MouseMove, Slash } kind;
    std::string label;                  ///< Cap: the label; Mouse: which button
    std::array<std::string, 4> dirs{};  ///< Cluster: up, left, down, right labels
    float w = 0, h = 0, x = 0, y = 0;   ///< placed: top left
};
struct Element {
    std::string button; ///< hint button name (glow)
    std::vector<Item> items;
    bool stick = false; ///< glows with the big (stick) blob
    float w = 0, h = 0;
};

Item MakeCap(const std::string& source) {
    if (IsMouseButton(source)) return {Item::Mouse, source, {}, MouseW, MouseH};
    const std::string label = Label(source);
    return {Item::Cap, label, {}, CapWidth(label), CapH};
}

std::string FirstKey(const std::string& button) {
    const auto it = keys.find(button);
    // A mouse button cannot sit in the T: the first key bound, else the mouse name.
    if (it == keys.end() || it->second.empty()) return "?";
    for (const auto& s : it->second)
        if (s.rfind("Mouse", 0) != 0 && s.rfind("Wheel", 0) != 0) return Label(s);
    return Label(it->second.front());
}

Item MakeCluster(const char* up, const char* left, const char* down, const char* right) {
    Item item{Item::Cluster, "", {FirstKey(up), FirstKey(left), FirstKey(down), FirstKey(right)}};
    float kw = CapMin;
    for (const auto& d : item.dirs) kw = std::max(kw, CapWidth(d));
    item.w = kw * 3 + Gap * 2;
    item.h = CapH * 2 + Gap;
    return item;
}

std::vector<Element> Layout(const std::string& set) {
    std::vector<std::string> buttons = Split(set, '+');
    auto has = [&](const char* b) { return std::find(buttons.begin(), buttons.end(), b) != buttons.end(); };
    const bool dpad = has("Up") && has("Down") && has("Left") && has("Right");
    std::vector<Element> out;
    if (has("StickBaseL"))
        out.push_back({"StickBaseL", {MakeCluster("MoveUp", "MoveLeft", "MoveDown", "MoveRight")}, true});
    if (has("StickBaseR")) out.push_back({"StickBaseR", {{Item::MouseMove, "", {}, MouseW, MouseH}}, true});
    if (dpad) out.push_back({"Up", {MakeCluster("Up", "Left", "Down", "Right")}, true});
    static const char* const order[] = {"Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2",
                                        "Push", "Start", "Select", "PS", "Up", "Down", "Left", "Right"};
    for (const char* b : order) {
        if (!has(b) || (dpad && (!std::strcmp(b, "Up") || !std::strcmp(b, "Down") ||
                                 !std::strcmp(b, "Left") || !std::strcmp(b, "Right"))))
            continue;
        Element e{b};
        const auto it = keys.find(b);
        std::vector<std::string> sources = it != keys.end() ? it->second : std::vector<std::string>{};
        if (sources.empty()) sources.push_back("?");
        if (sources.size() > 2) sources.resize(2); // two at most: the picture is small
        for (size_t i = 0; i < sources.size(); ++i) {
            if (i) e.items.push_back({Item::Slash, "/", {}, 10, CapH});
            e.items.push_back(MakeCap(sources[i]));
        }
        out.push_back(std::move(e));
    }
    for (Element& e : out) {
        for (const Item& item : e.items) {
            e.w += item.w + (&item != &e.items.front() ? 2 : 0);
            e.h = std::max(e.h, item.h);
        }
    }
    return out;
}

// Places the elements in a row centred on the picture; returns the scale used (fits 248x120).
float Place(std::vector<Element>& elements) {
    float w = 0, h = 0;
    for (const Element& e : elements) w += e.w, h = std::max(h, e.h);
    w += 14 * (elements.size() > 0 ? elements.size() - 1 : 0);
    const float scale = std::min({1.f, 248.f / std::max(w, 1.f), 120.f / std::max(h, 1.f)});
    float x = 128 - w * scale * 0.5f;
    for (Element& e : elements) {
        float ix = x;
        for (Item& item : e.items) {
            item.x = ix;
            item.y = 64 - item.h * scale * 0.5f;
            ix += (item.w + 2) * scale;
        }
        x += (e.w + 14) * scale;
    }
    return scale;
}

void DrawCap(Canvas& c, float x, float y, float w, float h, const std::string& label, float s0, int arrow) {
    // s0: pixels per game-picture unit; s: that times the cap's own scale (the layout may shrink).
    const float s = s0 * h / CapH;
    const float X0 = x * s0, Y0 = y * s0, X1 = (x + w) * s0, Y1 = (y + h) * s0;
    c.FillRound(X0, Y0, X1, Y1, 5 * s, CapFill);
    c.StrokeRound(X0, Y0, X1, Y1, 5 * s, 1.1f * s, Outline);
    c.StrokeRound(X0 + 2.5f * s, Y0 + 2.5f * s, X1 - 2.5f * s, Y1 - 5 * s, 3.5f * s, 0.8f * s, Inner);
    const size_t chars = Codepoints(label).size();
    float size = (chars <= 2 ? 15.f : 11.f) * s;
    float ty = (Y0 + Y1) * 0.5f - 1.2f * s, tx = (X0 + X1) * 0.5f;
    if (arrow >= 0) {
        static const float dirs[4][2] = {{0, -1}, {-1, 0}, {0, 1}, {1, 0}};
        const float ax = (X0 + X1) * 0.5f;
        if (dirs[arrow][0] != 0) // sideways: beside the label, so it stays readable
            c.Arrowhead(dirs[arrow][0] < 0 ? X0 + 5.5f * s : X1 - 5.5f * s, ty, dirs[arrow][0], 0, 2.4f * s, Arrow);
        else
            c.Arrowhead(ax, dirs[arrow][1] < 0 ? Y0 + 6 * s : Y1 - 8.5f * s, 0, dirs[arrow][1], 2.4f * s, Arrow);
        if (dirs[arrow][1] < 0) ty += 3.5f * s;
        if (dirs[arrow][1] > 0) ty -= 3 * s;
        tx += dirs[arrow][0] * -2.5f * s;
        if (chars > 2) size *= 0.85f;
    }
    Text(c, label, size, tx, ty, White);
}

void DrawMouse(Canvas& c, float x, float y, float w, float h, const std::string& lit, bool arrows, float s) {
    const float X0 = x * s, Y0 = y * s, X1 = (x + w) * s, Y1 = (y + h) * s, split = Y0 + h * 0.4f * s;
    const float mx = (X0 + X1) * 0.5f;
    c.FillRound(X0, Y0, X1, Y1, w * 0.45f * s, CapFill);
    if (lit == "Mouse Left") c.FillRound(X0 + 2 * s, Y0 + 2 * s, mx - 1 * s, split - 1 * s, 6 * s, Arrow);
    if (lit == "Mouse Right") c.FillRound(mx + 1 * s, Y0 + 2 * s, X1 - 2 * s, split - 1 * s, 6 * s, Arrow);
    c.StrokeRound(X0, Y0, X1, Y1, w * 0.45f * s, 1.1f * s, Outline);
    c.Line(mx, Y0, mx, split, 1.1f * s, Outline);
    c.Line(X0 + 1 * s, split, X1 - 1 * s, split, 1.1f * s, Outline);
    c.FillRound(mx - 2.5f * s, Y0 + 5 * s, mx + 2.5f * s, Y0 + 13 * s, 2.5f * s,
                lit == "Mouse Middle" ? Arrow : Outline);
    if (arrows) {
        const float cy = (Y0 + Y1) * 0.5f + 2 * s;
        c.Arrowhead(X0 - 7 * s, cy, -1, 0, 4 * s, Arrow);
        c.Arrowhead(X1 + 7 * s, cy, 1, 0, 4 * s, Arrow);
        c.Arrowhead(mx, Y0 - 6 * s, 0, -1, 4 * s, Arrow);
        c.Arrowhead(mx, Y1 + 6 * s, 0, 1, 4 * s, Arrow);
    }
}

void DrawItem(Canvas& c, const Item& item, float scale, float s) {
    const float w = item.w * scale, h = item.h * scale;
    switch (item.kind) {
    case Item::Cap:
        DrawCap(c, item.x, item.y, w, h, item.label, s, -1);
        break;
    case Item::Mouse:
        DrawMouse(c, item.x, item.y, w, h, item.label, false, s);
        break;
    case Item::MouseMove:
        DrawMouse(c, item.x + 4 * scale, item.y + 4 * scale, w - 8 * scale, h - 8 * scale, "", true, s);
        break;
    case Item::Slash:
        Text(c, "/", 16 * scale * s, (item.x + w * 0.5f) * s, (item.y + h * 0.5f) * s, White);
        break;
    case Item::Cluster: {
        const float kw = (w - Gap * 2 * scale) / 3, kh = (h - Gap * scale) / 2;
        const float g = Gap * scale;
        DrawCap(c, item.x + kw + g, item.y, kw, kh, item.dirs[0], s, 0);
        DrawCap(c, item.x, item.y + kh + g, kw, kh, item.dirs[1], s, 1);
        DrawCap(c, item.x + kw + g, item.y + kh + g, kw, kh, item.dirs[2], s, 2);
        DrawCap(c, item.x + 2 * (kw + g), item.y + kh + g, kw, kh, item.dirs[3], s, 3);
        break;
    }
    }
}

// The glow places for Guide_SetButtonData: the top left of the glow (16 units, or 24 for the
// stick blob) so it sits on the first key or mouse of each element.
std::string GlowLua(const std::vector<Element>& elements, float scale) {
    std::string out = "{";
    char line[160];
    for (const Element& e : elements) {
        const Item& item = e.items.front();
        float cx = item.x + item.w * scale * 0.5f, cy = item.y + item.h * scale * 0.5f;
        if (item.kind == Item::Mouse) {
            const float qx = item.w * scale * 0.25f;
            cx += item.label == "Mouse Left" ? -qx : item.label == "Mouse Right" ? qx : 0;
            cy = item.y + item.h * scale * 0.2f;
        }
        // The engine draws the glow at its uv size on a 128x64 sheet: 24 units for the stick
        // blob, 16 for a button (checked in game: the PlayStation places match a 256x128 pad).
        const float half = e.stick ? 12.f : 8.f;
        std::snprintf(line, sizeof(line), "%s={%.1f,%.1f,%s},", e.button.c_str(), cx - half, cy - half,
                      e.stick ? "true" : "false");
        out += line;
        if (e.button == "Up" && e.items.front().kind == Item::Cluster) // the d-pad T: one glow for all four
            for (const char* d : {"Down", "Left", "Right"}) {
                std::snprintf(line, sizeof(line), "%s={%.1f,%.1f,true},", d, cx - half, cy - half);
                out += line;
            }
    }
    return out + "}";
}

} // namespace

void SetMaps(const std::string& keys_in, const std::string& pad_in) {
    std::scoped_lock lock{mutex};
    if (keys_in == keys_text && pad_in == pad_text) return;
    keys_text = keys_in;
    pad_text = pad_in;
    keys.clear();
    pad_places.clear();
    for (const std::string& line : Split(keys_in, '\n')) {
        std::vector<std::string> parts = Split(line, '\t');
        if (parts.empty() || parts[0].empty()) continue;
        keys[parts[0]].assign(parts.begin() + 1, parts.end());
    }
    for (const std::string& line : Split(pad_in, '\n')) {
        std::vector<std::string> parts = Split(line, '\t');
        if (parts.size() == 2 && !parts[0].empty()) pad_places[parts[0]] = parts[1];
    }
    ++version;
    std::printf("Button icons: key map for the hint pictures updated (%zu buttons, %zu pad buttons moved)\n",
                keys.size(), pad_places.size());
}

uint32_t Version() { return version.load(); }

std::string PadRemapLua() {
    std::scoped_lock lock{mutex};
    std::string out = "{";
    for (const auto& [hint, place] : pad_places) out += hint + "='" + place + "',";
    return out + "}";
}

std::string SlotLua(std::string_view set_in) {
    std::scoped_lock lock{mutex};
    const std::string set{set_in};
    int slot = int(std::find(sets.begin(), sets.end(), set) - sets.begin());
    if (slot == int(sets.size())) {
        if (slot >= Slots) return "return nil";
        sets.push_back(set);
    }
    std::vector<Element> elements = Layout(set);
    const float scale = Place(elements);
    return "return " + std::to_string(slot) + "," + GlowLua(elements, scale);
}

bool Picture(int slot, std::vector<uint8_t>& rgba) {
    std::scoped_lock lock{mutex};
    if (slot < 0 || slot >= int(sets.size())) return false;
    std::vector<Element> elements = Layout(sets[slot]);
    const float scale = Place(elements);
    Canvas c(Width, Height);
    const float s = float(Width) / 256.f;
    for (Element& e : elements)
        for (Item& item : e.items) DrawItem(c, item, scale, s);
    rgba.resize(size_t(Width) * Height * 4);
    for (size_t i = 0; i < size_t(Width) * Height; ++i) {
        const float a = c.px[i * 4 + 3];
        for (int k = 0; k < 3; ++k)
            rgba[i * 4 + k] = uint8_t(std::clamp(a > 0 ? c.px[i * 4 + k] / a : 0.f, 0.f, 1.f) * 255.f + 0.5f);
        rgba[i * 4 + 3] = uint8_t(std::clamp(a, 0.f, 1.f) * 255.f + 0.5f);
    }
    return true;
}

} // namespace TlgKeycaps
