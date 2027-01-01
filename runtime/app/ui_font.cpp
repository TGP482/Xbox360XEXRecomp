// The game's own font in place of ImGui's, drawn into its texture at the size the screen shows it so it stays sharp
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "core/log.h"

namespace app {

namespace {

// on a screen 720 high, and no smaller below it
float g_panel_size = 13.0f;  // ImGui's own font's
constexpr float kGameSize = 16.0f;
constexpr float kPopupSize = 19.5f;

float Scaled(float size, float screen_height) { return std::round(size * std::max(1.0f, screen_height / 720.0f)); }

// Latin-1, then dashes, curly quotes and the ellipsis
constexpr ImWchar kGlyphs[] = {0x20, 0xFF, 0x2013, 0x2026, 0};

// a picture font's letters, each with its place in ImGui's texture
struct Placed {
    PictureFont::Letter letter;
    float scale;  // screen pixels to one of the picture's
    int rect;
};
PictureFont g_picture;
std::vector<Placed> g_placed;

// its whole pixels on the screen, room to its left included
int PlacedWidth(const PictureFont::Letter& l, float scale) {
    return std::max(1, int(std::ceil(float(std::max<int>(l.before, 0) + l.right - l.left) * scale)));
}

// how much of the picture is ink over the part from (x0, y0) to (x1, y1) of a letter, 0 to 255
uint8_t Coverage(const PictureFont::Letter& l, float x0, float y0, float x1, float y1) {
    float sum = 0;
    for (int y = int(y0); float(y) < y1 && y < l.bottom - l.top; y++) {
        float high = std::min(y1, float(y + 1)) - std::max(y0, float(y));
        for (int x = std::max(0, int(x0)); float(x) < x1 && x < l.right - l.left; x++) {
            float wide = std::min(x1, float(x + 1)) - std::max(x0, float(x));
            size_t at = size_t(l.top + y) * g_picture.width + size_t(l.left + x);
            sum += std::max(wide, 0.0f) * high * float(g_picture.alpha[at]);
        }
    }
    return uint8_t(std::min(255.0f, sum / ((x1 - x0) * (y1 - y0)) + 0.5f));
}

uint32_t Be(const std::vector<uint8_t>& b, size_t at, size_t bytes) {
    uint32_t v = 0;
    for (size_t i = 0; i < bytes; i++) v = v << 8 | b[at + i];
    return v;
}

}  // namespace

float PanelTextPixels(float screen_height) { return Scaled(g_panel_size, screen_height); }

float PopupTextPixels(float screen_height) { return Scaled(kPopupSize, screen_height); }

void LoadUiFont(std::vector<uint8_t> ttf) {
    if (ttf.empty()) {
        LOGE("ui font: the game's could not be read, ImGui's stays");
        return;
    }
    static std::vector<uint8_t> file;  // ImGui reads it later, when it draws the texture
    file = std::move(ttf);
    g_panel_size = kGameSize;
    ImFontConfig config;
    config.FontDataOwnedByAtlas = false;
    std::lock_guard lock(UiLock());
    ImFontAtlas& atlas = *ImGui::GetIO().Fonts;
    float height = float(Output().height);
    for (float pixels : {PanelTextPixels(height), PopupTextPixels(height)}) {
        atlas.AddFontFromMemoryTTF(file.data(), int(file.size()), pixels, &config, kGlyphs);
    }
    LOGR("ui font: %zu bytes, %.0f pixels", file.size(), PanelTextPixels(height));
}

void LoadUiFont(PictureFont font) {
    auto outside = [&](const PictureFont::Letter& l) {
        bool whole = l.left <= l.right && l.right <= font.width && l.top <= l.bottom;
        return !whole || size_t(l.bottom) * font.width > font.alpha.size();
    };
    std::erase_if(font.letters, outside);
    if (font.letters.empty() || font.line <= 0) {
        LOGE("ui font: the game's could not be read, ImGui's stays");
        return;
    }
    g_picture = std::move(font);
    g_panel_size = kGameSize;
    std::lock_guard lock(UiLock());
    ImFontAtlas& atlas = *ImGui::GetIO().Fonts;
    float height = float(Output().height);
    for (float pixels : {PanelTextPixels(height), PopupTextPixels(height)}) {
        static constexpr ImWchar kSpace[] = {' ', ' ', 0};
        ImFontConfig config;
        config.SizePixels = pixels;
        config.GlyphRanges = kSpace;  // ImGui's own font only carries the letters added to it
        ImFont* to = atlas.AddFontDefault(&config);
        float scale = pixels / g_picture.line;
        for (const PictureFont::Letter& l : g_picture.letters) {
            float advance = std::round(float(l.advance) * scale);  // whole pixels keep the letters sharp
            int width = PlacedWidth(l, scale);
            ImVec2 back(std::round(float(std::min<int>(l.before, 0)) * scale), 0);  // some start left of the pen
            int rect = atlas.AddCustomRectFontGlyph(to, l.code, width, int(pixels), advance, back);
            g_placed.push_back({l, scale, rect});
        }
    }
    LOGR("ui font: %zu letters, %.0f pixels", g_picture.letters.size(), PanelTextPixels(height));
}

void DrawUiFont() {
    if (g_placed.empty()) return;
    std::lock_guard lock(UiLock());
    ImFontAtlas& atlas = *ImGui::GetIO().Fonts;
    unsigned char* texels = nullptr;
    int width = 0;
    int height = 0;
    atlas.GetTexDataAsRGBA32(&texels, &width, &height);  // the renderers get these same texels
    for (const Placed& p : g_placed) {
        const ImFontAtlasCustomRect& rect = *atlas.GetCustomRectByIndex(p.rect);
        float step = 1.0f / p.scale;
        float before = float(std::max<int>(p.letter.before, 0));
        for (int y = 0; y < rect.Height; y++) {
            for (int x = 0; x < rect.Width; x++) {
                float from = float(x) * step - before;
                uint8_t ink = Coverage(p.letter, from, float(y) * step, from + step, float(y + 1) * step);
                const uint8_t texel[] = {255, 255, 255, ink};
                std::memcpy(texels + (size_t(rect.Y + y) * size_t(width) + size_t(rect.X + x)) * 4, texel, 4);
            }
        }
    }
    g_placed.clear();
    g_picture = {};
}

// version, four floats of which the first is the line's height, the last code, each code's letter, then the letters
bool ReadLetterTable(const std::vector<uint8_t>& abc, PictureFont& font) {
    constexpr uint32_t kVersion = 5;
    constexpr size_t kLastCode = 20;
    constexpr size_t kLetterBytes = 16;
    if (abc.size() < kLastCode + 2 || Be(abc, 0, 4) != kVersion) return false;
    size_t codes = Be(abc, kLastCode, 2) + 1;
    size_t map = kLastCode + 2;
    size_t count_at = (map + codes * 2 + 3) & ~size_t(3);
    if (abc.size() < count_at + 4) return false;
    size_t count = Be(abc, count_at, 4);
    size_t letters = count_at + 4;
    if (count > (abc.size() - letters) / kLetterBytes) return false;
    uint32_t line = Be(abc, 4, 4);
    std::memcpy(&font.line, &line, sizeof(font.line));
    for (size_t code = ' '; code < codes; code++) {
        size_t letter = Be(abc, map + code * 2, 2);
        if (letter >= count || (letter == 0 && code != ' ')) continue;  // 0 is what the font lacks
        size_t at = letters + letter * kLetterBytes;
        auto field = [&](size_t i) { return uint16_t(Be(abc, at + i * 2, 2)); };
        PictureFont::Letter l{uint16_t(code), field(0), field(1), field(2), field(3)};
        l.before = int16_t(field(4));
        l.advance = int16_t(field(6));  // the one between is its width again
        font.letters.push_back(l);
    }
    return true;
}

}  // namespace app
