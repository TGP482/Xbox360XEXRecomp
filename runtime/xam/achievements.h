#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace xam {

// the title's SPA achievements, unlocked when it writes them
struct Achievement {
    uint16_t id = 0;
    uint16_t gamerscore = 0;
    uint32_t image = 0;  // the SPA picture's id
    std::string name;
    std::string description;
    std::string locked_description;
    bool secret = false;  // the console names it only once it is unlocked
    uint64_t unlocked = 0;  // seconds since 1970, 0 while locked
};
// the SPA's order, its texts UTF-8 in a console language (app::Language), English where the SPA lacks it
std::vector<Achievement> Achievements(uint32_t language = 1);
std::vector<uint8_t> AchievementImage(uint32_t image);  // the PNG, empty if the SPA has none
std::vector<uint16_t> TakeUnlocked();  // ids unlocked since the last call
void ResetAchievements();
// the file the signed in player's achievements are kept in, empty for achievements.bin beside the profile
void UseAchievementsFile(const std::string& path);

// the title hears the console's UI open, then close, around a list the host shows
void UiOpened();
void UiClosed();

// where the title wants the console's popups, as XNotifyPositionUI takes it: a side left out is the middle
enum PopupSide : uint32_t { kPopupTop = 1, kPopupBottom = 2, kPopupLeft = 4, kPopupRight = 8 };
uint32_t PopupPosition();  // any thread, bottom centre until the title moves it

}  // namespace xam
