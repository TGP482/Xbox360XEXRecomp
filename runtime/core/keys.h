// The keyboard and mouse. A game that reads none itself gets them as a controller: keys on its buttons, triggers and
// left stick, the mouse on its right stick. One whose repo lists its own actions (GameInfo::keys) reads them from here.
// On with the F10 panel, until GameInfo::keyboard says the repo does it all
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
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
    const char* section = nullptr;  // heading above it on the F10 panel
};

std::span<const Action> Actions();  // the game's own, else the controller's buttons

// a wheel notch is a key too, on codes Windows leaves unassigned
constexpr int kWheelUp = 0x0E;
constexpr int kWheelDown = 0x0F;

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
bool KeysInUse();                  // the keyboard or mouse was used last, not a controller

// for a game with its own actions, on its thread
void SampleKeys(bool start_over);  // once a frame. Starting over leaves out what is down until it is let go
bool Held(size_t action);          // in the last sample
bool HeldKey(int vk);              // the US key at that position
struct Look {
    float right = 0;
    float down = 0;
};
Look TakeLook();                   // degrees the mouse has turned since the last call
void KeysAsPad(bool on);           // they are a controller's after all, for a network game that only sends that

}  // namespace input
