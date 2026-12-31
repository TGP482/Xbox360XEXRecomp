// The keyboard and mouse as a controller, for a game that reads none itself: keys on its buttons, triggers and left
// stick, the mouse on its right stick. On with the F10 panel, until GameInfo::keyboard says the game's repo has its own
#pragma once
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>

#include "core/input.h"

namespace input {

// what a key moves; the sticks and triggers go all the way
enum class Part { Button, LeftTrigger, RightTrigger, StickX, StickY };

struct Action {
    const char* id;        // in the settings file
    const char* label;     // on the F10 panel
    const char* defaults;  // key names, the key and an alternate. Letters and symbols bind by position as the US key
    Part part;
    int value;             // the button's mask, or the way the stick goes
};

inline constexpr Action kActions[] = {
    {"left_stick_up", "LEFT STICK UP", "W", Part::StickY, 1},
    {"left_stick_down", "LEFT STICK DOWN", "S", Part::StickY, -1},
    {"left_stick_left", "LEFT STICK LEFT", "A", Part::StickX, -1},
    {"left_stick_right", "LEFT STICK RIGHT", "D", Part::StickX, 1},
    {"a", "A", "Space", Part::Button, kA},
    {"b", "B", "C", Part::Button, kB},
    {"x", "X", "F", Part::Button, kX},
    {"y", "Y", "E", Part::Button, kY},
    {"left_trigger", "LEFT TRIGGER", "RMB", Part::LeftTrigger, 0},
    {"right_trigger", "RIGHT TRIGGER", "LMB", Part::RightTrigger, 0},
    {"left_bumper", "LEFT BUMPER", "Q", Part::Button, kLeftShoulder},
    {"right_bumper", "RIGHT BUMPER", "R", Part::Button, kRightShoulder},
    {"left_stick_click", "LEFT STICK CLICK", "Shift", Part::Button, kLeftThumb},
    {"right_stick_click", "RIGHT STICK CLICK", "V", Part::Button, kRightThumb},
    {"start", "START", "Escape", Part::Button, kStart},
    {"back", "BACK", "Tab", Part::Button, kBack},
    {"dpad_up", "D-PAD UP", "1", Part::Button, kDpadUp},
    {"dpad_down", "D-PAD DOWN", "2", Part::Button, kDpadDown},
    {"dpad_left", "D-PAD LEFT", "3", Part::Button, kDpadLeft},
    {"dpad_right", "D-PAD RIGHT", "4", Part::Button, kDpadRight},
};
inline constexpr size_t kActionCount = std::size(kActions);

constexpr float kMinSensitivity = 0.1f;
constexpr float kMaxSensitivity = 20.0f;
constexpr int kMaxDeadZone = 50;

struct MouseSettings {
    float horizontal = 5.0f;  // 0.01 degrees a count for each
    float vertical = 5.0f;
    int dead_zone = 27;  // percent of the stick the game ignores, the XDK's 8689 of 32767
    bool invert_y = false;
};
MouseSettings& Mouse();

std::string Binding(size_t action, int slot);  // the key as the player's keyboard labels it, empty for none
void Bind(size_t action, int vk, int slot);    // vk 0 clears the slot; a key the other slot has moves
int PressedKey();                              // a bindable key held now, 0 for none
void ResetKeys();

inline bool g_panel_keys = false;  // set by the F10 panel, a game with its own menu reads the keyboard itself
bool KeysOn();

void LoadKeys(const void* table);  // the settings file's toml::table
void SaveKeys(void* table);
void StartKeys(void* hwnd);        // window thread, once the game window is up
bool KeysMessage(uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);  // window thread, true takes it
void HoldKeys(bool hold);          // the game gets none while an overlay is open, nor those still held after it
void ApplyKeys(int port, Pad& pad);  // any thread: over what a controller on the port holds

}  // namespace input
