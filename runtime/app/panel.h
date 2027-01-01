#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

namespace input {
struct Pad;
}
namespace xam {
struct Achievement;
struct Prompt;
struct TextPrompt;
}

// The settings panel on F10. A game turns it on with these in its GameInfo: ui = Draw, message = Message, pad = Pad.
// Its own colours and tabs are given in GameInfo::init
namespace app::panel {

void Draw(double fps);
bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);  // F10 toggles, Escape closes
void Pad(int port, input::Pad& pad);  // the game gets no buttons while the panel is open

bool IsOpen();
void Toggle();
void OpenPage(int page);  // 0 the settings, then the game's tabs in the order they were added
void OpenDashboard();     // the last tab, where players are linked
// the console's screens, in place of the settings
bool ShowAchievements();  // the title's list: achievements = ShowAchievements
bool ShowSignIn();        // a keyboard for a new profile's name: sign_in = ShowSignIn
bool ShowMessageBox(const xam::Prompt& box);  // message_box = ShowMessageBox
bool ShowKeyboard(const xam::TextPrompt& ask);  // type_text = ShowKeyboard

// the 2005 Xbox 360 logo's green, silver and grey on black
struct Colors {
    ImVec4 background{0.0f, 0.0f, 0.0f, 0.94f};
    ImVec4 border{0.58f, 0.58f, 0.60f, 0.90f};
    ImVec4 line{0.58f, 0.58f, 0.60f, 0.45f};
    ImVec4 text{0.90f, 0.91f, 0.91f, 1.0f};
    ImVec4 heading{0.55f, 0.78f, 0.25f, 1.0f};  // section titles and the open tab
    ImVec4 selected{0.23f, 0.35f, 0.08f, 1.0f};
    ImVec4 tab{0.12f, 0.12f, 0.13f, 1.0f};
    ImVec4 tab_hovered{0.18f, 0.28f, 0.06f, 1.0f};
    ImVec4 button{0.17f, 0.17f, 0.18f, 1.0f};
    ImVec4 button_hovered{0.29f, 0.45f, 0.10f, 1.0f};
    ImVec4 selected_text{};  // on the selected colour, left out it's text and the open tab's is heading
};
void SetColors(const Colors& colors);
const Colors& GetColors();

// a page beside RECOMP SETTINGS, left of the panel's own MOUSE AND KEYBOARD and DASHBOARD
struct Tab {
    const char* title;
    void (*draw)();
    void (*restore)();  // the Defaults button; null leaves out Defaults and Apply
};
void AddTab(const Tab& tab);

// a game's own rows on the settings page, below the heading or row labelled after
struct Rows {
    const char* after;
    void (*draw)();
    void (*restore)();  // on Defaults, may be null
    // in place of that row, a null draw leaves it out; the FPS counter and achievement popup are then the game's own
    bool instead = false;
};
void AddRows(const Rows& rows);

// the game's own menu sounds on the panel, which has none itself
enum class Sound {
    Move,    // another row, button or key lights up
    Change,  // an option stepped
    Press,
    Page,    // the panel opened or closed, or shows another page
};
void SetSounds(void (*play)(Sound sound));  // called from the frame; audio::PlayOver is heard while the game loads too
void Play(Sound sound);                     // for a row drawn by hand, the last one in a frame is heard

// for a game that lists its achievements differently or keeps its own record of them; either may be null
struct AchievementHooks {
    std::vector<xam::Achievement> (*list)() = nullptr;  // in place of the title's
    void (*reset)() = nullptr;                          // after they are locked again
};
void SetAchievementHooks(const AchievementHooks& hooks);

// The panel's text in the language the game booted with, where GameInfo::languages has French, German, Italian or
// Spanish. Rows, headings, tabs and hints go through it by themselves
struct Phrase {
    std::string_view english;
    std::string_view text[4];  // French, German, Italian, Spanish, in UTF-8
};
void AddPhrases(std::span<const Phrase> phrases);  // a game's own, from GameInfo::init; it keeps them
std::string Translate(std::string_view english);   // the longest phrases known at each word, the rest as it is

// What a tab draws with

const ImVec4& TextOn(bool selected);  // the text colour, on the selected colour or not
bool ItemFocused();  // ImGui::IsItemFocused, false while the mouse is used
void Section(const char* title);
int OptionRow(const char* label, const char* value);  // -1 or 1 when stepped, else 0
bool ButtonRow(const char* label, const char* id = nullptr);  // true when picked, with an id when its label changes
// ButtonRow with its texts left as they are, such as a player's name
bool NameRow(const char* name, const char* value, const char* id);
// typed on the panel's keyboard, which opens over the page; true once the player is done with a new text
bool TextRow(const char* label, std::string& setting, bool hidden = false);
void SetHint(const char* text);                       // beside the buttons, for this frame

// for a row drawn by hand: the label on the left, the value and its arrows on the right
struct RowBox {
    float row_w;
    float row_h;
    float value_w;
    float block_w;
    float row_x;
    float row_y;
};
RowBox MeasureRow();
void RowLabel(const RowBox& box, const char* label);
void RowTexts(const RowBox& box, const char* left, const char* right);  // never translated
void EndRow(const RowBox& box);  // moves the cursor past the row

int Wrap(int index, int step, int count);
// value clamped to lo to hi, stepped by inc and wrapping around
int StepRange(int value, int lo, int hi, int inc, int step);

}  // namespace app::panel
