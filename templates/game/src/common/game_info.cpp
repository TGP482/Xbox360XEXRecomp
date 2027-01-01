#include "app/app.h"
#include "app/panel.h"
#include "game_names.h"

// what the runtime asks of the game; strings must be set, hooks may stay null
// GAME_TITLE, GAME_EXE, GAME_XEX and GAME_LANGUAGES come from config/game.toml, L"" makes text wide
const app::GameInfo app::kGame = {
    .title = L"" GAME_TITLE " - XEX Recomp",        // window and splash
    .short_title = L"" GAME_TITLE " - XEX Recomp",  // message boxes
    .name = L"" GAME_EXE,                 // window classes, crash dumps, handover event
    .log = GAME_EXE,                      // log file prefix
    .settings = "settings.toml",          // settings file beside the exe
    .splash = L"splash",                  // optional splash.png or splash.bmp beside the exe
    .missing = L"Put the game in the assets folder: its disc image (.iso), its Xbox Live Arcade package, or " GAME_XEX
               " with its folders beside it.",
    .images = {{GAME_XEX, GAME_EXE}},     // each recompiled xex and its exe, for title launches
    .options = {},                        // game settings kept in the settings file
    .load = nullptr,                      // reads more from the settings file's toml::table
    .save = nullptr,                      // writes more into it
    .init = nullptr,                      // after the settings load, before the window and boot
    .loaded = nullptr,                    // image in memory, before its entry point runs
    .window = nullptr,                    // the game window is up
    .message = app::panel::Message,       // window messages first; true takes one
    .ui = app::panel::Draw,               // ImGui drawing each frame, the settings panel on F10
    .pad = app::panel::Pad,               // changes a polled pad
    .rumble = nullptr,                    // changes a rumble before it is set
    .achievements = app::panel::ShowAchievements,  // the list the game asks the console for
    .sign_in = app::panel::ShowSignIn,    // asks for a profile name when the game wants one signed in
    .live = nullptr,                      // app::panel::OpenDashboard for a game with Xbox LIVE menus
    .message_box = app::panel::ShowMessageBox,  // the questions it asks through the console
    .type_text = app::panel::ShowKeyboard,      // the text it asks for
    .font = nullptr,                      // reads a .ttf from the game's files for the F10 panel
    .picture_font = nullptr,              // or its letters as a picture
    .compiler_colours = {},               // first start compiler window, 0xFFRRGGBB as the F10 menu; 0 the default
    .languages = {GAME_LANGUAGES},        // the ones the game is translated to, English alone when empty
    .keyboard = false,                    // src feeds it the keyboard and mouse, not the runtime
};
