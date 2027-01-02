#pragma once
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace input {
struct Action;
struct Pad;
}
namespace xam {
struct Prompt;
struct TextPrompt;
}

// the host side: window, settings
namespace app {

enum class DisplayMode : uint32_t { Fullscreen, Borderless, Windowed };
enum class Renderer : uint32_t { D3D11, D3D12, Vulkan };
inline const char* RendererName(Renderer r) {
    if (r == Renderer::D3D11) return "Direct3D 11";
    return r == Renderer::Vulkan ? "Vulkan" : "Direct3D 12";
}
bool OnWine();  // or Proton
Renderer DefaultRenderer();  // Vulkan on Wine and Proton, Direct3D 12 where it runs, else Direct3D 11
// fps_cap, 0 unlimited
inline constexpr uint32_t kFpsCapTitle = 1;    // the rate the title asks for, the refresh rate when not known
inline constexpr uint32_t kFpsCapRefresh = 2;  // the monitor's refresh rate
inline constexpr int kPorts = 4;
// the console's language ids, as XGetLanguage returns them
enum Language : uint32_t {
    kEnglish = 1, kJapanese, kGerman, kFrench, kSpanish, kItalian, kKorean, kChineseTraditional, kPortuguese,
    kChineseSimplified, kPolish, kRussian
};

// what a player's controller port has plugged in: the keyboard and mouse, a controller, or both
struct Port {
    bool keyboard = false;
    int pad = -1;  // controller slot 0-3, -1 for none
};

struct Settings {
    std::string monitor;  // a Monitor::device, empty for the primary
    DisplayMode display_mode = DisplayMode::Borderless;
    uint32_t width = 0, height = 0;  // 0 is the desktop mode
    uint32_t render_percent = 100;   // of the output height
    uint32_t fps_cap = kFpsCapTitle;
    bool fps_counter = false;        // drawn by the F10 panel, games with their own menu draw theirs
    uint32_t colour_blind = 0;       // 0 off, 1 protanopia, 2 deuteranopia, 3 tritanopia
    bool vsync = true;
    bool hdr_output = true;          // HDR10 on a display with Windows HDR on
    Renderer renderer = DefaultRenderer();  // one that fails to start, or loses the GPU, gives way to the others
    uint32_t aniso = 0;              // forced on every texture in place of the game's, 0 off
    uint32_t msaa = 0;               // samples of the title's multisampled targets, 0 off
    bool async_shaders = true;       // a draw whose shaders are still being built is skipped; settings file only
    bool custom_textures = true;     // images in textures\replacement\ beside the exe replace the game's
    bool dump_textures = false;      // each texture once into textures\dumps\ beside the exe
    uint32_t texture_dump_format = 0;  // 0 PNG, 1 DDS
    uint32_t audio_output = 0;         // audio::kOutputAuto, Stereo, Surround or Mono
    bool pause_on_focus_loss = true;   // the game and its sound stop while the window is in the background
    bool achievement_notification = true;  // the F10 panel's popup, games with their own menu draw theirs
    bool trial_version = false;        // an arcade game starts as its free trial
    uint32_t language = 0;             // 0 the Windows display language when the game has it, else a Language
    std::string gamertag;                  // the only profile's name in earlier builds, read and no longer written
    std::string join_ip;                   // system link: a host past the LAN the session search also asks
    std::string server_password;           // online: players who type the same one meet
    std::string microphone;                // the headset's recording device by name, empty the system default
    bool push_to_talk = false;             // the headset records only while GameInfo::talk_key is held
    Port players[kPorts] = {{true, 0}, {false, 1}, {false, 2}, {false, 3}};  // guest ports 0 to 3
};

Settings& Get();
void Load();
void Save();
void LogSettings();  // every setting, as the settings file has them
void LogSystem();    // the machine and the settings, at a run's start
void ApplyDisplay();  // any thread
struct Mode {
    uint32_t width, height;
};
Mode Desktop();
Mode Output();
Mode CachedOutput();  // Output for every frame: looked up again only when the setting or the window's monitor changes
struct Monitor {
    std::string device;  // \\.\DISPLAY1
    int number;          // Windows' own number for it
    Mode desktop;
    bool primary;
};
std::vector<Monitor> Monitors();               // the connected ones in number order, never empty
void* FindMonitor(const std::string& device);  // HMONITOR, the primary for empty or an unplugged one
float RenderScale(uint32_t guest_height);
// the Language ids the found release ships, else GameInfo::languages
const std::vector<uint32_t>& Languages();
// the Language a language setting gives: one Languages() has, else English, or the first when it ships no English
uint32_t ResolveLanguage(uint32_t setting);
// the language setting as this run started, resolved: the console's language, which titles read at boot
uint32_t BootLanguage();
// the output is 3:2 or wider: the console reports a widescreen TV and the frame is shown 16:9, else 4:3 as on a 4:3 TV
bool Widescreen();
// any thread: the shape the frame is shown at, GameInfo::frame_aspect, else the console's 16:9 or 4:3
float FrameAspect();

std::filesystem::path ExeDir();
// the game in assets (game_files.cpp): its folder and this executable's xex, from the extracted files, a disc
// image (.iso) or an arcade package, which it mounts as game:; false after telling the player what is missing
struct GameFiles {
    std::filesystem::path dir;
    std::vector<uint8_t> xex;
    std::vector<uint8_t> update;  // a title update package the config names, when assets holds one
    const char* config = nullptr;  // a release's config, null for the xex this executable was made from
};
bool FindGame(GameFiles& game);
std::string Sha1(const std::vector<uint8_t>& data);  // lower case hex
// the recompiled code, <exe>.dll, built from the game in assets when missing or out of date (game_code.cpp) and
// loaded; false after telling the player why the game cannot start, or when they chose not to start it yet
bool PrepareGameCode(const GameFiles& game);
// the first start builds the shaders config\pipelines.txt lists for every renderer this PC runs, behind a progress
// window. game stays alive, the other one reads it
void PrepareShaders(const GameFiles& game);
// before the game changes to r or its MSAA: the cached shaders for the pipelines, and any the first start left
void PrepareShaders(Renderer r);
// a launch question in the first start window's look: the heading over a button per choice, a controller's A, X and
// Y on the first three; the index picked, -1 when the player closed it
int Choose(const wchar_t* heading, const std::vector<std::wstring>& choices);
int Instance();  // --instance N on the command line, 0 without: a second copy on this PC for system link tests
void* Window();  // HWND
// boot splash: GameInfo::splash .bmp or .png beside the exe, up before the game window
bool OpenSplash();        // window thread, at launch; false without one, and the game window opens at once
void SplashFirstFrame();  // the game's first Swap: waits out the splash's minimum, then opens the game window
void CloseSplash();       // window thread
void OpenGameWindow(bool apply = true);  // any thread but the window thread's; returns once the window is up
// switching images (handover.cpp): the old process keeps its window and display mode on screen until the new one
// has drawn, then exits; the new one's window stays hidden until then
[[noreturn]] void HandOver(const std::filesystem::path& exe);  // any thread: starts exe, exits once it has drawn
void HoldHandedFrame();  // window thread, at launch: notes a handover, the game window starts hidden
bool HandingOver();
inline void (*g_carry_popup)() = nullptr;  // set by the panel: its achievement popups go on in the new process
void HandoverSwap();     // each Swap: opens the game window once the title has drawn, lets the old instance go

// achievement_pictures.cpp: the title's, for ImGui to draw. At boot, before a renderer takes ImGui's texture
void LoadAchievementPictures();
struct PictureCorners {  // in ImGui's font texture
    float left = 0;
    float top = 0;
    float right = 0;
    float bottom = 0;
};
bool AchievementPicture(uint32_t image, PictureCorners& out);  // false when the title has none

// ui_font.cpp: the game's own .ttf for ImGui, sized for the screen. At boot, before the pictures; none keeps ImGui's
void LoadUiFont(std::vector<uint8_t> ttf);
// a font the game keeps as a picture and a table of where its letters are
struct PictureFont {
    struct Letter {
        uint16_t code;
        uint16_t left;  // in the picture
        uint16_t top;
        uint16_t right;
        uint16_t bottom;
        int16_t before;  // room to its left, below 0 it starts left of the pen
        int16_t advance;
    };
    uint32_t width = 0;
    std::vector<uint8_t> alpha;  // the picture, width bytes a row
    float line = 0;              // a line's height in it
    std::vector<Letter> letters;
};
void LoadUiFont(PictureFont font);
void DrawUiFont();  // its letters into ImGui's texture, after everything that goes in it is added
bool ReadLetterTable(const std::vector<uint8_t>& abc, PictureFont& font);  // the XDK font maker's .abc
float PanelTextPixels(float screen_height);
float PopupTextPixels(float screen_height);  // the achievement popup's name, the same with any font

// held around ImGui: the window thread's messages and the renderer's frame
std::recursive_mutex& UiLock();
inline void (*g_dashboard)() = nullptr;  // set by the panel, any thread: opens the page that links players

// what the game repo defines once
// the first start windows' colours as 0xFFRRGGBB, the game's F10 menu ones; 0 keeps the default
struct WindowColours {
    uint32_t background = 0;
    uint32_t text = 0;
    uint32_t dim = 0;
    uint32_t bar_empty = 0;
    uint32_t bar_full = 0;
    uint32_t lit_text = 0;  // a lit button's label; 0 is the background colour
};
inline WindowColours g_panel_colours;  // panel::SetColors's, where GameInfo::compiler_colours is left out
struct Option {  // a setting in the settings file, flag or value
    const char* key;
    bool* flag;
    uint32_t* value;
};
// another release of the game the executable runs: its xex, that xex's SHA-1, the config it builds from (one with
// [xex] release_of, null for the game's own when only the xex header differs), its name when the player picks between
// it and the game, and its folder beside assets (null when it goes in assets as the game does). Found in assets or a
// disc image too, as the game is.
struct Release {
    const char* xex;
    const char* sha1;
    const char* config;
    const wchar_t* name;
    const char* folder;
    std::vector<uint32_t> languages;  // the Language ids it ships, empty for GameInfo::languages
};
struct GameInfo {
    const wchar_t* title;        // window and splash
    const wchar_t* short_title;  // message boxes
    const wchar_t* name;         // window classes, crash dumps, handover event
    const char* log;             // log prefix
    const char* settings;        // settings file beside the exe
    const wchar_t* splash;       // .bmp or .png beside the exe
    const wchar_t* missing;      // message when neither the game files nor a disc image are found
    std::vector<std::pair<const char*, const char*>> images;  // xex file name, executable name
    std::vector<Release> releases;
    std::vector<Option> options;
    // the settings file's toml::table, for what options cannot hold
    void (*load)(const void* table);
    void (*save)(void* table);
    void (*init)();                // after the settings load, before the window and boot
    void (*loaded)();              // image in memory, before its entry runs
    void (*window)(void* hwnd);    // the game window is up, before boot
    // window thread, each message after ImGui's; true returns result instead of the host's handling
    bool (*message)(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
    void (*ui)(double fps);        // each frame inside the ImGui frame, UiLock held
    void (*pad)(int port, input::Pad& pad);  // a polled pad before the game gets it
    void (*rumble)(int port, uint16_t& left, uint16_t& right);
    bool (*talk_key)();            // any thread: the game's push to talk key is held
    bool (*achievements)();        // guest thread: opens the list the title asks the console for, false when it can't
    // guest thread: asks for the profile's name, false when it can't. With it nobody is signed in until there is one
    bool (*sign_in)();
    bool (*message_box)(const xam::Prompt& box);  // guest thread: false when another screen is up
    bool (*type_text)(const xam::TextPrompt& ask);  // the same for text it wants typed
    std::vector<uint8_t> (*font)();  // at boot: a .ttf from the game's files for the F10 panel, empty for none
    PictureFont (*picture_font)();   // at boot: in place of font where the game has it as a picture, no letters for none
    WindowColours compiler_colours{};
    std::vector<uint32_t> languages;  // the Language ids the game ships, English alone when empty
    float (*frame_aspect)();  // any thread: a wider shape the title draws for, null for the console's
    // render thread: a 3x3 matrix on the shown frame's linear colour, false for none; null for the colour blind setting
    bool (*frame_colour)(float m[9]);
    // the title draws half a pixel up and left, as Direct3D 9 on a PC wants, so its screen passes end on pixel edges
    bool half_pixel_offset;
    // true: locked to the rate the title asks Direct3D for, with no MAX FRAME RATE setting. false: never locked. Unset:
    // locked, the setting dimmed, until its own clock is seen to follow shorter frames (app/frame_rate.cpp)
    std::optional<bool> title_frame_rate;
    bool keyboard;  // the game's repo feeds it the keyboard and mouse, in place of the runtime's (core/keys.h)
    // what its keys do, in place of a controller's buttons. Its repo reads them from the runtime, keyboard stays false
    std::span<const input::Action> (*keys)();
};
extern const GameInfo kGame;
const Release* FoundRelease();  // the release FindGame found, null for the game this executable was made from

// sleeps out the rest of the frame for the fps cap; the rate the title asks Direct3D for, 0 when not known
void Pace(uint32_t title_rate = 0);
bool FrameRateLocked();  // the title keeps its own rate, the fps cap is not used
uint32_t FpsCap();       // the cap in use: frames a second, 0 or kFpsCapRefresh
// each Swap: waits while the window is in the background or minimized, with the guest's clocks and sound stopped
void WaitWhileUnfocused();

}  // namespace app
