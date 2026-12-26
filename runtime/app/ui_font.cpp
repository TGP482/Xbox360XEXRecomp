// The game's own font in place of ImGui's, drawn into its texture at the size the screen shows it so it stays sharp
#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "core/log.h"

namespace app {

namespace {

// on a screen 720 high, and no smaller below it
float g_panel_size = 13.0f;  // ImGui's own font's
constexpr float kPopupSize = 19.5f;

float Scaled(float size, float screen_height) { return std::round(size * std::max(1.0f, screen_height / 720.0f)); }

// Latin-1, then dashes, curly quotes and the ellipsis
constexpr ImWchar kGlyphs[] = {0x20, 0xFF, 0x2013, 0x2026, 0};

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
    g_panel_size = 16.0f;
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

}  // namespace app
