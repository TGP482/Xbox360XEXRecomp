// the settings panel on F10
#include "app/panel.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <imgui_internal.h>

#include "app/achievement_sound.h"
#include "app/app.h"
#include "app/keys_page.h"
#include "app/server_page.h"
#include "audio/xaudio2.h"
#include "core/input.h"
#include "core/keys.h"
#include "gpu/backend.h"
#include "kernel/kernel.h"
#include "xam/achievements.h"
#include "xam/system_ui.h"
#include "xam/voice.h"
#include "xam/xam.h"

namespace app::panel {

namespace {

// what the panel shows, the console's screens in place of the settings
enum class Screen { Settings, Achievements, Profile, Entry, Text, Message };
std::atomic<bool> g_open{false};
std::atomic<Screen> g_screen{Screen::Settings};
bool OnKeyboard() {
    Screen screen = g_screen;
    return screen == Screen::Profile || screen == Screen::Entry || screen == Screen::Text;
}
bool g_over_settings = false;           // that screen closes back to them
std::atomic<bool> g_confirming{false};  // Defaults is asking first
Colors g_colors;
std::vector<Tab> g_tabs;
std::vector<Rows> g_game_rows;
AchievementHooks g_achievement_hooks;
const char* g_hint = "";
void (*g_play)(Sound) = nullptr;
std::optional<Sound> g_sound;  // this frame's
ImGuiID g_lit = 0;             // the last item lit

constexpr uint32_t kAnisoValues[] = {0, 2, 4, 8, 16};
const char* const kAnisoNames[] = {"OFF", "2x", "4x", "8x", "16x"};
constexpr uint32_t kMsaaValues[] = {0, 2, 4, 8};
const char* const kMsaaNames[] = {"OFF", "2x", "4x", "8x"};
constexpr Renderer kRenderers[] = {Renderer::D3D12, Renderer::D3D11, Renderer::Vulkan};
const char* const kRendererNames[] = {"DIRECTX 12", "DIRECTX 11", "VULKAN"};
constexpr uint32_t kFpsCaps[] = {30, 60, 75, 90, 120, 144, 165, 240, 360, kFpsCapRefresh, 0};
// in DisplayMode order
const char* const kDisplayModeNames[] = {"FULLSCREEN", "BORDERLESS", "WINDOWED"};
const char* const kColourBlindNames[] = {"OFF", "PROTANOPIA", "DEUTERANOPIA", "TRITANOPIA"};
// in Language order
const char* const kLanguageNames[] = {"AUTOMATIC", "ENGLISH", "JAPANESE", "GERMAN", "FRENCH", "SPANISH", "ITALIAN",
                                      "KOREAN", "TRADITIONAL CHINESE", "PORTUGUESE", "SIMPLIFIED CHINESE", "POLISH",
                                      "RUSSIAN"};
const char* const kDumpFormatNames[] = {"PNG", "DDS"};
constexpr uint32_t kAudioOutputs[] = {audio::kOutputAuto, audio::kOutputMono, audio::kOutputStereo,
                                      audio::kOutputSurround};
const char* const kAudioOutputNames[] = {"AUTOMATIC", "MONO", "2.0 STEREO", "5.1 SURROUND"};

// render resolution in percent of the output
constexpr int kRenderMin = 20;
constexpr int kRenderMax = 200;
constexpr int kRenderStep = 5;

enum class RowId {
    Heading,
    Monitor,
    DisplayMode,
    Resolution,
    RenderResolution,
    Vsync,
    HdrOutput,
    MaxFps,
    FpsCounter,
    ColourBlind,
    Renderer,
    Msaa,
    Aniso,
    PauseOnFocusLoss,
    AchievementNotification,
    GameVersion,
    Language,
    AudioOutput,
    Microphone,
    PushToTalk,
    Player1,  // the four in order
    Player2,
    Player3,
    Player4,
    TextureReplacement,
    TextureDumping,
    DumpFormat,
};

struct Row {
    RowId id;
    const char* label;
};

constexpr Row kRows[] = {
    {RowId::Heading, "DISPLAY"},
    {RowId::Monitor, "MONITOR"},
    {RowId::DisplayMode, "DISPLAY MODE"},
    {RowId::Resolution, "RESOLUTION"},
    {RowId::RenderResolution, "RENDER RESOLUTION"},
    {RowId::Vsync, "VERTICAL SYNC"},
    {RowId::HdrOutput, "HDR OUTPUT"},
    {RowId::MaxFps, "MAX FRAME RATE"},
    {RowId::FpsCounter, "FPS COUNTER"},
    {RowId::ColourBlind, "COLOUR BLIND MODE"},
    {RowId::Heading, "GRAPHICS"},
    {RowId::Renderer, "RENDERER"},
    {RowId::Msaa, "MSAA"},
    {RowId::Aniso, "ANISOTROPIC FILTERING"},
    {RowId::Heading, "GENERAL"},
    {RowId::PauseOnFocusLoss, "PAUSE ON FOCUS LOSS"},
    {RowId::AchievementNotification, "ACHIEVEMENT NOTIFICATION"},
    {RowId::GameVersion, "GAME VERSION"},
    {RowId::Language, "LANGUAGE"},
    {RowId::AudioOutput, "AUDIO OUTPUT"},
    {RowId::Microphone, "MICROPHONE"},
    {RowId::PushToTalk, "PUSH TO TALK"},
    {RowId::Heading, "INPUT DEVICES"},
    {RowId::Player1, "PLAYER 1"},
    {RowId::Player2, "PLAYER 2"},
    {RowId::Player3, "PLAYER 3"},
    {RowId::Player4, "PLAYER 4"},
    {RowId::Heading, "TEXTURES"},
    {RowId::TextureReplacement, "TEXTURE REPLACEMENT"},
    {RowId::TextureDumping, "TEXTURE DUMPING"},
    {RowId::DumpFormat, "DUMP FORMAT"},
};

// Values

template <size_t N>
int NearestIndex(const uint32_t (&values)[N], uint32_t value) {
    int best = 0;
    uint32_t best_d = UINT32_MAX;
    for (int i = 0; i < int(N); i++) {
        uint32_t d = values[i] > value ? values[i] - value : value - values[i];
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best;
}

template <size_t N>
void StepTable(const uint32_t (&values)[N], uint32_t& value, int step) {
    value = values[Wrap(NearestIndex(values, value), step, int(N))];
}

// a value missing from the list steps from the first
template <class T>
void StepList(const std::vector<T>& list, T& value, int step) {
    auto at = std::find(list.begin(), list.end(), value);
    int index = at == list.end() ? 0 : int(at - list.begin());
    value = list[size_t(Wrap(index, step, int(list.size())))];
}

bool SameMode(const Mode& a, const Mode& b) { return a.width == b.width && a.height == b.height; }

std::string ModeText(const Mode& m) { return std::to_string(m.width) + "x" + std::to_string(m.height); }

// the settings that wait for Apply on the panel
struct DisplayChoice {
    std::string monitor;
    DisplayMode mode;
    uint32_t width;
    uint32_t height;
    Renderer renderer;
    bool operator==(const DisplayChoice&) const = default;
};

DisplayChoice CurrentDisplay() {
    const Settings& s = Get();
    return {s.monitor, s.display_mode, s.width, s.height, s.renderer};
}

// where the monitor is in the list, or the primary if it's unplugged
size_t MonitorIndex(const std::vector<Monitor>& list, const std::string& monitor) {
    size_t primary = 0;
    for (size_t i = 0; i < list.size(); i++) {
        if (list[i].device == monitor) return i;
        if (list[i].primary) primary = i;
    }
    return primary;
}

Monitor ChosenMonitor(const DisplayChoice& d) {
    std::vector<Monitor> list = Monitors();
    return list[MonitorIndex(list, d.monitor)];
}

void StepMonitor(DisplayChoice& d, int step) {
    std::vector<Monitor> list = Monitors();
    if (list.size() < 2) return;
    int index = Wrap(int(MonitorIndex(list, d.monitor)), step, int(list.size()));
    const Monitor& next = list[size_t(index)];
    d.monitor = next.primary ? "" : next.device;
    // the old resolution may not exist there
    d.width = 0;
    d.height = 0;
}

std::string MonitorText(const Monitor& m) {
    std::string text = std::to_string(m.number) + ": " + ModeText(m.desktop);
    return m.primary ? text + " (PRIMARY)" : text;
}

// smallest first so Left steps down
std::vector<Mode> ReadModes(const std::wstring& monitor) {
    std::vector<Mode> modes;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(monitor.c_str(), i, &dm); i++) {
        if (dm.dmBitsPerPel < 32 || dm.dmPelsWidth < 640) continue;
        Mode m{dm.dmPelsWidth, dm.dmPelsHeight};
        auto same = [&](const Mode& o) { return SameMode(o, m); };
        if (std::none_of(modes.begin(), modes.end(), same)) modes.push_back(m);
    }
    std::sort(modes.begin(), modes.end(), [](const Mode& a, const Mode& b) {
        return a.width != b.width ? a.width < b.width : a.height < b.height;
    });
    return modes;
}

const std::vector<Mode>& Modes(const std::string& monitor) {
    static std::map<std::string, std::vector<Mode>> cache;
    auto [it, fresh] = cache.try_emplace(monitor);
    if (fresh) it->second = ReadModes(std::wstring(monitor.begin(), monitor.end()));
    return it->second;
}

Mode ShownMode(const DisplayChoice& d) {
    return d.width && d.height ? Mode{d.width, d.height} : ChosenMonitor(d).desktop;
}

void StepResolution(DisplayChoice& d, int step) {
    Monitor monitor = ChosenMonitor(d);
    const std::vector<Mode>& modes = Modes(monitor.device);
    if (modes.empty()) return;
    Mode now = ShownMode(d);
    int index = 0;
    for (size_t i = 0; i < modes.size(); i++) {
        if (SameMode(modes[i], now)) index = int(i);
    }
    Mode m = modes[size_t(Wrap(index, step, int(modes.size())))];
    // the desktop's own mode is kept as 0, which follows the desktop
    bool native = SameMode(m, monitor.desktop);
    d.width = native ? 0 : m.width;
    d.height = native ? 0 : m.height;
}

// the setting an ON / OFF row flips, nullptr for any other row
bool* ToggleFlag(Settings& s, RowId id) {
    switch (id) {
        case RowId::Vsync: return &s.vsync;
        case RowId::HdrOutput: return &s.hdr_output;
        case RowId::FpsCounter: return &s.fps_counter;
        case RowId::PauseOnFocusLoss: return &s.pause_on_focus_loss;
        case RowId::AchievementNotification: return &s.achievement_notification;
        case RowId::GameVersion: return &s.trial_version;
        case RowId::PushToTalk: return &s.push_to_talk;
        case RowId::TextureReplacement: return &s.custom_textures;
        case RowId::TextureDumping: return &s.dump_textures;
        default: return nullptr;
    }
}

bool RendererChoice() {
    return std::count_if(std::begin(kRenderers), std::end(kRenderers), gpu::Supported) > 1;
}

int RendererIndex(Renderer r) {
    return int(std::find(std::begin(kRenderers), std::end(kRenderers), r) - std::begin(kRenderers));
}

// once applied the game swaps to it at its next frame
void StepRenderer(Renderer& r, int step) {
    int i = RendererIndex(r);
    do {
        i = Wrap(i, step, int(std::size(kRenderers)));
    } while (!gpu::Supported(kRenderers[i]));
    r = kRenderers[i];
}

std::string DisplayText(RowId id, const DisplayChoice& d) {
    if (id == RowId::Monitor) return MonitorText(ChosenMonitor(d));
    if (id == RowId::DisplayMode) return kDisplayModeNames[std::min(uint32_t(d.mode), 2u)];
    if (id == RowId::Renderer) return kRendererNames[RendererIndex(d.renderer)];
    return ModeText(ShownMode(d));
}

void StepLanguage(Settings& s, int step) {
    std::vector<uint32_t> list = Languages();
    list.insert(list.begin(), 0);  // automatic
    StepList(list, s.language, step);
}

void StepMicrophone(Settings& s, int step) {
    std::vector<std::string> list = xam::Microphones();
    list.insert(list.begin(), "");  // the system default
    StepList(list, s.microphone, step);
}

int PlayerOf(RowId id) { return int(id) - int(RowId::Player1); }

bool Empty(const Port& p) { return !p.keyboard && p.pad < 0; }

// a port's devices without those a choice takes
Port Without(Port p, const Port& choice) {
    if (choice.keyboard) p.keyboard = false;
    if (choice.pad == p.pad) p.pad = -1;
    return p;
}

// a choice takes its devices from the other players. One that leaves player 1 none hands over the chooser's old ones,
// and is refused when there are none
bool SetPlayer(Settings& s, int player, const Port& choice) {
    Port next[kPorts];
    for (int i = 0; i < kPorts; i++) next[i] = i == player ? choice : Without(s.players[i], choice);
    if (Empty(next[0])) next[0] = Without(s.players[player], choice);
    if (Empty(next[0])) return false;
    std::copy(std::begin(next), std::end(next), s.players);
    return true;
}

// an unplugged controller is left out unless the player has it now
void StepDevices(Settings& s, int player, int step) {
    Port now = s.players[player];
    std::vector<Port> list;
    int index = 0;
    for (bool keyboard : {true, false}) {
        for (int pad : {0, 1, 2, 3, -1}) {
            Port p{keyboard, pad};
            if (player == 0 && Empty(p)) continue;
            bool current = keyboard == now.keyboard && pad == now.pad;
            if (current) index = int(list.size());
            if (current || pad < 0 || input::PadConnected(pad)) list.push_back(p);
        }
    }
    for (size_t tries = 1; tries < list.size(); tries++) {
        index = Wrap(index, step, int(list.size()));
        if (SetPlayer(s, player, list[size_t(index)])) return;
    }
}

void Step(RowId id, int step, Settings& s) {
    if (bool* flag = ToggleFlag(s, id)) {
        *flag = !*flag;
        return;
    }
    switch (id) {
        case RowId::RenderResolution:
            s.render_percent = uint32_t(StepRange(int(s.render_percent), kRenderMin, kRenderMax, kRenderStep, step));
            break;
        case RowId::ColourBlind: s.colour_blind = uint32_t(Wrap(int(s.colour_blind), step, 4)); break;
        case RowId::MaxFps:
            s.fps_cap = FpsCap();
            StepTable(kFpsCaps, s.fps_cap, step);
            break;
        case RowId::Msaa: StepTable(kMsaaValues, s.msaa, step); break;
        case RowId::Aniso: StepTable(kAnisoValues, s.aniso, step); break;
        case RowId::Language: StepLanguage(s, step); break;
        case RowId::Microphone: StepMicrophone(s, step); break;
        case RowId::Player1:
        case RowId::Player2:
        case RowId::Player3:
        case RowId::Player4:
            StepDevices(s, PlayerOf(id), step);
            break;
        case RowId::AudioOutput:
            StepTable(kAudioOutputs, s.audio_output, step);
            audio::SetOutputMode(s.audio_output);
            break;
        case RowId::DumpFormat: s.texture_dump_format = uint32_t(Wrap(int(s.texture_dump_format), step, 2)); break;
        default: break;
    }
}

std::string FpsCapText(uint32_t cap) {
    if (cap == kFpsCapRefresh) return "REFRESH RATE";
    return cap ? std::to_string(cap) : "UNLIMITED";
}

std::string RenderText(const Settings& s) {
    Mode out = ShownMode(CurrentDisplay());
    Mode render{out.width * s.render_percent / 100, out.height * s.render_percent / 100};
    return std::to_string(s.render_percent) + "% (" + ModeText(render) + ")";
}

// the game reads its language once, at boot
std::string LanguageText(uint32_t language) {
    std::string name = kLanguageNames[std::min(language, uint32_t(kRussian))];
    return ResolveLanguage(language) == BootLanguage() ? name : name + " (RESTART)";
}

// the same goes for its licence
std::string VersionText(bool trial) {
    std::string name = trial ? "TRIAL" : "FULL";
    return trial == xam::InTrial() ? name : name + " (RESTART)";
}

std::string PlayerText(const Port& p) {
    if (p.pad < 0) return p.keyboard ? "KEYBOARD" : "NOT CONNECTED";
    std::string name = "CONTROLLER " + std::to_string(p.pad + 1);
    if (p.keyboard) return "KEYBOARD + " + name;
    return input::PadConnected(p.pad) ? name : name + " (UNPLUGGED)";
}

std::string Text(RowId id, Settings& s) {
    if (id == RowId::HdrOutput && !gpu::HdrOn()) return "NOT SUPPORTED";
    if (id == RowId::GameVersion) return VersionText(s.trial_version);
    if (bool* flag = ToggleFlag(s, id)) return *flag ? "ON" : "OFF";
    switch (id) {
        case RowId::RenderResolution: return RenderText(s);
        case RowId::ColourBlind: return kColourBlindNames[std::min(s.colour_blind, 3u)];
        case RowId::MaxFps: return FpsCapText(FpsCap());
        case RowId::Msaa: return kMsaaNames[NearestIndex(kMsaaValues, s.msaa)];
        case RowId::Aniso: return kAnisoNames[NearestIndex(kAnisoValues, s.aniso)];
        case RowId::Language: return LanguageText(s.language);
        case RowId::Microphone: return s.microphone.empty() ? "SYSTEM DEFAULT" : s.microphone;
        case RowId::Player1:
        case RowId::Player2:
        case RowId::Player3:
        case RowId::Player4: return PlayerText(s.players[PlayerOf(id)]);
        case RowId::AudioOutput: return kAudioOutputNames[NearestIndex(kAudioOutputs, s.audio_output)];
        case RowId::DumpFormat: return kDumpFormatNames[std::min(s.texture_dump_format, 1u)];
        default: return "";
    }
}

// Changes

// closing the panel drops them
std::atomic<bool> g_display_held{false};
DisplayChoice g_held;

bool WaitsForApply(RowId id) {
    bool display = id == RowId::Monitor || id == RowId::DisplayMode || id == RowId::Resolution;
    return display || id == RowId::Renderer;
}

void HoldDisplay(RowId id, int step) {
    if (!g_display_held) g_held = CurrentDisplay();
    if (id == RowId::Monitor) StepMonitor(g_held, step);
    else if (id == RowId::DisplayMode) g_held.mode = DisplayMode(Wrap(int(g_held.mode), step, 3));
    else if (id == RowId::Renderer) StepRenderer(g_held.renderer, step);
    else StepResolution(g_held, step);
    g_display_held = !(g_held == CurrentDisplay());
}

void ApplyHeld() {
    Settings& s = Get();
    s.renderer = g_held.renderer;
    bool display = !(g_held == CurrentDisplay());
    s.monitor = g_held.monitor;
    s.display_mode = g_held.mode;
    s.width = g_held.width;
    s.height = g_held.height;
    g_display_held = false;
    if (display) ApplyDisplay();
    Save();
}

void ChangeRow(RowId id, int step) {
    if (WaitsForApply(id)) {
        HoldDisplay(id, step);
        return;
    }
    Step(id, step, Get());
    Save();
}

void RestoreDefaults() {
    Settings fresh;
    // no row on the panel
    fresh.join_ip = Get().join_ip;
    fresh.server_password = Get().server_password;
    fresh.async_shaders = Get().async_shaders;
    Get() = fresh;
    audio::SetOutputMode(Get().audio_output);
    g_display_held = false;
    ApplyDisplay();
    for (const Rows& rows : g_game_rows) {
        if (rows.restore) rows.restore();
    }
    Save();
}

// shown dimmed and left as it is
bool Greyed(RowId id) {
    if (id == RowId::Renderer) return !RendererChoice();
    if (id == RowId::HdrOutput) return !gpu::HdrOn();
    if (id == RowId::MaxFps) return FrameRateLocked();
    return id == RowId::DumpFormat && !Get().dump_textures;
}

bool Replaced(std::string_view label) {
    return std::any_of(g_game_rows.begin(), g_game_rows.end(),
                       [&](const Rows& rows) { return rows.instead && label == rows.after; });
}

// left out where the game colours the frame itself, has a fixed frame rate, no trial, one language or no voice chat
bool Hidden(RowId id) {
    if (id == RowId::ColourBlind) return kGame.frame_colour != nullptr;
    if (id == RowId::MaxFps) return kGame.title_frame_rate.value_or(false);
    if (id == RowId::GameVersion) return !xam::TrialChoice();
    if (id == RowId::Language) return Languages().size() < 2;
    return (id == RowId::Microphone || id == RowId::PushToTalk) && !kGame.talk_key;
}

// The controller. SDL's pads, as ImGui's own support only knows the first XInput one

constexpr uint16_t kOpenButtons = input::kBack | input::kStart;  // held together, F10
uint16_t g_held_buttons = 0;
uint16_t g_sent_buttons = 0;     // to ImGui as keys
uint16_t g_pressed_buttons = 0;  // went down this frame
bool g_trigger_held = false;     // the left one
bool g_trigger_pressed = false;
float g_held_time = 0;           // seconds since a button last changed
std::atomic<bool> g_caps_lock{false};
bool g_on_option = false;        // the focused row is an option
std::atomic<bool> g_controller{false};  // used last, not the keyboard or mouse
bool g_playstation = false;             // and it's a PlayStation's
std::atomic<bool> g_show_focus{false};  // the controller or arrow keys pick the row, not the mouse
bool g_hidden_focus = false;            // a row in view has the focus and nothing shows it
bool g_first_arrow = false;             // this frame's key only showed the focus

bool Pressed(input::Button button) { return g_pressed_buttons & button; }

// and again while it is held, as a keyboard's key
bool Repeating(input::Button button) {
    if (Pressed(button)) return true;
    if (!(g_sent_buttons & button) || g_held_time <= 0) return false;
    const ImGuiIO& io = ImGui::GetIO();
    float before = g_held_time - io.DeltaTime;
    return ImGui::CalcTypematicRepeatAmount(before, g_held_time, io.KeyRepeatDelay, io.KeyRepeatRate) > 0;
}

bool OpenHeld(uint16_t buttons) { return (buttons & kOpenButtons) == kOpenButtons; }

// F10, Escape or the buttons; a question is taken back first
void Switch() {
    if (g_confirming) g_confirming = false;
    else Toggle();
}

// the dpad and A as the keys ImGui moves and presses with
void SendKeys(uint16_t buttons) {
    constexpr std::pair<input::Button, ImGuiKey> kKeys[] = {
        {input::kDpadUp, ImGuiKey_UpArrow},
        {input::kDpadDown, ImGuiKey_DownArrow},
        {input::kDpadLeft, ImGuiKey_LeftArrow},
        {input::kDpadRight, ImGuiKey_RightArrow},
        {input::kA, ImGuiKey_Space},
    };
    // changes only, or an idle controller would let go of the keyboard's keys
    for (auto [button, key] : kKeys) {
        if ((buttons ^ g_sent_buttons) & button) ImGui::GetIO().AddKeyEvent(key, buttons & button);
    }
    g_sent_buttons = buttons;
}

// the way the left stick points
uint16_t StickAsDpad(const input::Pad& pad) {
    constexpr int kFar = 0x4000;  // half way out
    int x = std::abs(int(pad.lx));
    int y = std::abs(int(pad.ly));
    if (std::max(x, y) < kFar) return 0;
    if (x > y) return pad.lx > 0 ? input::kDpadRight : input::kDpadLeft;
    return pad.ly > 0 ? input::kDpadUp : input::kDpadDown;
}

void ReadController() {
    bool front = GetForegroundWindow() == static_cast<HWND>(Window());
    input::Pad pad = front ? input::HeldOnAnyControllerPad() : input::Pad{};
    uint16_t held = pad.buttons;
    uint16_t stick = StickAsDpad(pad);
    // sideways it only moves over the keyboard, it steps no option
    if (!OnKeyboard()) stick &= input::kDpadUp | input::kDpadDown;
    held |= stick;
    bool trigger = pad.left_trigger >= 0x80;
    g_trigger_pressed = trigger && !g_trigger_held && IsOpen();
    g_trigger_held = trigger;
    uint16_t pressed = held & ~g_held_buttons;
    g_held_buttons = held;
    if (pressed || g_trigger_pressed) {
        g_controller = g_show_focus = true;
        g_playstation = pad.playstation;
    }
    if (OpenHeld(held) && (pressed & kOpenButtons)) Switch();
    g_pressed_buttons = IsOpen() ? pressed : 0;
    // a button held since before the panel opened does nothing on it
    uint16_t before = g_sent_buttons;
    SendKeys(IsOpen() ? held & (g_sent_buttons | pressed) : 0);
    g_held_time = g_sent_buttons == before ? g_held_time + ImGui::GetIO().DeltaTime : 0;
}

// what the game gets from a port. Back and Start come late, so the first one down waits to see if the other follows
constexpr std::chrono::milliseconds kOpenWait{100};

struct Change {
    std::chrono::steady_clock::time_point at;
    uint16_t buttons;
};
struct GamePort {
    std::mutex lock;
    bool kept = false;  // nothing until every button is let go
    uint16_t now = 0;
    uint16_t shown = 0;
    std::deque<Change> waiting;
};
GamePort g_ports[kPorts];

uint16_t Late(GamePort& p, uint16_t buttons) {
    auto time = std::chrono::steady_clock::now();
    if (buttons != p.now) p.waiting.push_back({time, buttons});
    p.now = buttons;
    // one a poll, so the game never misses a short tap
    if (!p.waiting.empty() && time - p.waiting.front().at >= kOpenWait) {
        p.shown = p.waiting.front().buttons;
        p.waiting.pop_front();
    }
    return p.shown;
}

// window thread
void NoteMouseKeyboard(uint32_t msg, intptr_t lp) {
    constexpr int kNudge = 4;  // pixels; a controller rumbling on the desk moves the mouse
    static int rest_x = 0;
    static int rest_y = 0;
    g_caps_lock = GetKeyState(VK_CAPITAL) & 1;
    switch (msg) {
        case WM_MOUSEMOVE: {
            int x = int16_t(lp);
            int y = int16_t(lp >> 16);
            if (g_show_focus && std::abs(x - rest_x) + std::abs(y - rest_y) <= kNudge) return;
            g_controller = g_show_focus = false;
            rest_x = x;
            rest_y = y;
            break;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: g_controller = false; break;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_MOUSEWHEEL: g_controller = g_show_focus = false; break;
    }
}

// the panel's cursor goes, and nothing lights up under it, while the controller is used
void UpdateCursor() {
    static bool was_open = false;
    static bool was_hidden = false;
    bool open = IsOpen();
    bool hide = open && g_controller;
    ImGuiIO& io = ImGui::GetIO();
    // the cursor is ImGui's only over the panel
    if (open) io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    else io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    if (hide) {
        io.ConfigFlags |= ImGuiConfigFlags_NoMouse;
        ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    } else {
        io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
    }
    // Windows only asks for the cursor once the mouse moves
    HWND hwnd = static_cast<HWND>(Window());
    if (open != was_open || hide != was_hidden) {
        PostMessageW(hwnd, WM_SETCURSOR, WPARAM(hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
    was_open = open;
    was_hidden = hide;
}

// an arrow key with no row lit only shows the one it starts from
void UpdateFocus() {
    bool arrow = false;
    for (ImGuiKey key : {ImGuiKey_UpArrow, ImGuiKey_DownArrow, ImGuiKey_LeftArrow, ImGuiKey_RightArrow}) {
        arrow |= ImGui::IsKeyPressed(key);
    }
    g_first_arrow = arrow && !g_show_focus && g_hidden_focus;
    if (g_first_arrow) ImGui::NavMoveRequestCancel();
    if (arrow) g_show_focus = true;
    ImGui::GetCurrentContext()->NavDisableHighlight = !g_show_focus;
}

// Drawing

constexpr float kValueEms = 16.0f;  // the value column's width

// the last item has the selected colour, focused or under the mouse
bool Lit() { return ItemFocused() || ImGui::IsItemHovered(); }

// for the sound of moving to the last item. The mouse doesn't light one while the arrow keys are used
void NoteLit() {
    bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
    if (g_show_focus ? ImGui::IsItemFocused() : hovered) g_lit = ImGui::GetItemID();
}

// the last item's background when it is the focused row
bool FillFocused() {
    if (!ItemFocused()) return false;
    ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                              ImGui::GetColorU32(ImGuiCol_Header));
    return true;
}

// the focused row's arrow keys, as a step
int FocusedStep() {
    if (g_first_arrow) return 0;
    return int(ImGui::IsKeyPressed(ImGuiKey_RightArrow)) - int(ImGui::IsKeyPressed(ImGuiKey_LeftArrow));
}

// lit as under the mouse while the focused row's key or dpad is held
bool Arrow(const char* id, ImGuiDir dir, bool lit) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(lit ? ImGuiCol_ButtonHovered : ImGuiCol_Button));
    bool clicked = ImGui::ArrowButton(id, dir);
    ImGui::PopStyleColor();
    return clicked;
}

// the value centred between its arrows; a click on one is a step
int ValueBlock(const RowBox& box, const char* value, const ImVec4& text, bool focused) {
    const ImGuiStyle& style = ImGui::GetStyle();
    int step = 0;
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav | ImGuiItemFlags_ButtonRepeat, true);  // held arrows keep stepping
    float block_x = box.row_x + box.row_w - box.block_w;
    ImGui::SetCursorPos(ImVec2(block_x, box.row_y));
    if (Arrow("##dec", ImGuiDir_Left, focused && ImGui::IsKeyDown(ImGuiKey_LeftArrow))) step = -1;
    float value_x = block_x + box.row_h + style.ItemSpacing.x;
    float pad = (box.value_w - ImGui::CalcTextSize(value).x) * 0.5f;
    ImGui::SetCursorPos(ImVec2(value_x, box.row_y));
    // a microphone's name can be wider than the column
    ImVec2 from = ImGui::GetCursorScreenPos();
    ImGui::PushClipRect(from, ImVec2(from.x + box.value_w, from.y + box.row_h), true);
    ImGui::SetCursorPos(ImVec2(value_x + std::max(pad, 0.0f), box.row_y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(text, "%s", value);
    ImGui::PopClipRect();
    ImGui::SetCursorPos(ImVec2(value_x + box.value_w + style.ItemSpacing.x, box.row_y));
    if (Arrow("##inc", ImGuiDir_Right, focused && ImGui::IsKeyDown(ImGuiKey_RightArrow))) step = 1;
    ImGui::PopItemFlag();
    return step;
}

void DrawRow(const Row& r) {
    if (r.id == RowId::Heading) {
        Section(r.label);
        return;
    }
    std::string value = Text(r.id, Get());
    if (WaitsForApply(r.id)) value = DisplayText(r.id, g_display_held ? g_held : CurrentDisplay());
    bool greyed = Greyed(r.id);
    // only dimmed: ImGui would jump over a disabled row, the last one included
    const ImGuiStyle& style = ImGui::GetStyle();
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, greyed ? style.Alpha * style.DisabledAlpha : style.Alpha);
    int step = OptionRow(r.label, value.c_str());
    ImGui::PopStyleVar();
    if (!step) return;
    if (greyed) g_sound.reset();
    else ChangeRow(r.id, step);
}

void DrawRows() {
    for (const Row& r : kRows) {
        if (!Hidden(r.id) && !Replaced(r.label)) DrawRow(r);
        for (const Rows& rows : g_game_rows) {
            if (rows.draw && std::string_view(rows.after) == r.label) rows.draw();
        }
    }
}

// Pages, the settings first and then the game's tabs

int g_page = 0;
bool g_page_set = false;  // by OpenPage, the tab bar goes there on its next frame
std::atomic<bool> g_focus_first{true};  // the page's first row takes the focus

int PageCount() { return int(g_tabs.size()) + 1; }

const char* PageTitle(int page) { return page ? g_tabs[size_t(page - 1)].title : "RECOMP SETTINGS"; }

// after the game's, which its GameInfo::init added
void AddOwnTabs() {
    static bool added = false;
    if (std::exchange(added, true)) return;
    if (input::KeysOn()) AddTab({"MOUSE AND KEYBOARD", DrawKeysPage, RestoreKeysPage});
    AddTab({"DASHBOARD", DrawDashboard, nullptr});
}

const Tab* GameTab() { return g_page ? &g_tabs[size_t(g_page - 1)] : nullptr; }

// one tab a page, as wide as they share the line; LB / RB step them
void DrawTabs() {
    int count = PageCount();
    int step = int(Pressed(input::kRightShoulder)) - int(Pressed(input::kLeftShoulder));
    if (count < 2 || g_confirming) step = 0;
    if (step) {
        g_page = Wrap(g_page, step, count);
        g_focus_first = true;
    }
    bool set = std::exchange(g_page_set, false) || step;
    ImGui::PushStyleColor(ImGuiCol_Tab, g_colors.tab);
    ImGui::PushStyleColor(ImGuiCol_TabHovered, g_colors.tab_hovered);
    ImGui::PushStyleColor(ImGuiCol_TabSelected, g_colors.selected);
    ImGui::PushStyleColor(ImGuiCol_TabSelectedOverline, g_colors.border);
    ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_TabBarBorderSize, 0.0f);  // the line under the tabs sticks out past them
    if (ImGui::BeginTabBar("##pages")) {
        float gaps = ImGui::GetStyle().ItemInnerSpacing.x * float(count - 1);
        float w = (ImGui::GetContentRegionAvail().x - gaps) / float(count);
        for (int i = 0; i < count; i++) {
            ImGui::SetNextItemWidth(w);
            const ImVec4& open = g_colors.selected_text.w > 0 ? g_colors.selected_text : g_colors.heading;
            ImGui::PushStyleColor(ImGuiCol_Text, i == g_page ? open : g_colors.text);
            ImGuiTabItemFlags select = set && i == g_page ? ImGuiTabItemFlags_SetSelected : 0;
            std::string title = Translate(PageTitle(i));
            if (ImGui::BeginTabItem(title.c_str(), nullptr, select)) {
                if (!set) g_page = i;
                ImGui::EndTabItem();
            }
            NoteLit();
            ImGui::PopStyleColor();
        }
        ImGui::EndTabBar();
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
}

void RestorePage() {
    if (const Tab* tab = GameTab()) tab->restore();
    else RestoreDefaults();
}

std::string RestoreQuestion() {
    std::string text = Translate("Reset * to default?");
    return text.replace(text.find('*'), 1, Translate(PageTitle(g_page)));
}

// what the popup asks before a reset
struct Question {
    std::string text;
    void (*reset)();
    bool lasting;  // Cancel has the focus first
};

void DrawConfirm(const Question& question) {
    constexpr const char* kPopup = "##confirm";
    if (g_confirming && !ImGui::IsPopupOpen(kPopup)) ImGui::OpenPopup(kPopup);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize;
    if (!ImGui::BeginPopupModal(kPopup, nullptr, kFlags)) return;
    float em = ImGui::GetFontSize();
    ImGui::TextUnformatted(question.text.c_str());
    ImGui::Dummy(ImVec2(0, em * 0.5f));
    ImVec2 size(em * 10, 0);
    float spare = ImGui::CalcTextSize(question.text.c_str()).x - size.x * 2 - ImGui::GetStyle().ItemSpacing.x;
    if (spare > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::floor(spare / 2));  // centres the two
    bool reset = ImGui::Button(Translate("Reset").c_str(), size);
    NoteLit();
    if (!question.lasting) ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    bool cancel = ImGui::Button(Translate("Cancel").c_str(), size) || Pressed(input::kB);
    NoteLit();
    if (question.lasting) ImGui::SetItemDefaultFocus();
    if (reset) question.reset();
    if (reset || cancel) g_confirming = false;
    if (!g_confirming) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void DrawCentred(ImVec2 at, const std::string& text, ImU32 colour) {
    ImVec2 size = ImGui::CalcTextSize(text.c_str());
    ImVec2 from(std::round(at.x - size.x * 0.5f), std::round(at.y - size.y * 0.5f));
    ImGui::GetWindowDrawList()->AddText(from, colour, text.c_str());
}

ImVec4 LetterColour(char button) {
    switch (button) {
        case 'A': return ImVec4(0.53f, 0.62f, 0.18f, 1.0f);
        case 'B': return ImVec4(0.76f, 0.15f, 0.05f, 1.0f);
        case 'X': return ImVec4(0.00f, 0.49f, 0.74f, 1.0f);
        default: return ImVec4(0.96f, 0.67f, 0.00f, 1.0f);  // Y
    }
}

ImVec4 SymbolColour(char button) {
    switch (button) {
        case 'A': return ImVec4(0.59f, 0.70f, 0.91f, 1.0f);  // cross
        case 'B': return ImVec4(0.91f, 0.34f, 0.33f, 1.0f);  // circle
        case 'X': return ImVec4(0.98f, 0.52f, 0.75f, 1.0f);  // square
        default: return ImVec4(0.00f, 0.88f, 0.80f, 1.0f);   // triangle
    }
}

float DiscRadius() { return ImGui::GetFontSize() * 0.55f; }

// what is on a button's picture, measured in units from the middle
struct Picture {
    ImDrawList& draw;
    ImVec2 middle;
    float unit;  // pixels, a disc's radius
    ImU32 colour;
    ImU32 mark;

    ImVec2 At(ImVec2 p) const { return ImVec2(middle.x + p.x * unit, middle.y + p.y * unit); }

    void Fill(ImU32 with, std::initializer_list<ImVec2> points) const {
        for (ImVec2 p : points) draw.PathLineTo(At(p));
        draw.PathFillConvex(with);
    }

    void Bowl(ImU32 with, ImVec2 from, ImVec2 to, float round,
              ImDrawFlags corners = ImDrawFlags_RoundCornersRight) const {
        draw.AddRectFilled(At(from), At(to), with, round * unit, corners);
    }

    void Line(std::initializer_list<ImVec2> points, float width, ImDrawFlags closed = 0) const {
        for (ImVec2 p : points) draw.PathLineTo(At(p));
        draw.PathStroke(mark, closed, width * unit);
    }
};

void DrawLetter(const Picture& d, char letter) {
    switch (letter) {
        case 'A':
            d.Fill(d.mark, {{-0.12f, -0.54f}, {0.12f, -0.54f}, {0.51f, 0.54f}, {-0.51f, 0.54f}});
            d.Fill(d.colour, {{0.00f, -0.24f}, {0.11f, 0.08f}, {-0.11f, 0.08f}});
            d.Fill(d.colour, {{-0.18f, 0.30f}, {0.18f, 0.30f}, {0.27f, 0.58f}, {-0.27f, 0.58f}});
            break;
        case 'B':
            d.Bowl(d.mark, {-0.39f, -0.54f}, {0.39f, 0.08f}, 0.28f);
            d.Bowl(d.mark, {-0.39f, -0.06f}, {0.43f, 0.54f}, 0.28f);
            d.Bowl(d.colour, {-0.16f, -0.32f}, {0.17f, -0.11f}, 0.09f);
            d.Bowl(d.colour, {-0.16f, 0.11f}, {0.20f, 0.32f}, 0.09f);
            break;
        case 'L':
            d.Bowl(d.mark, {-0.33f, -0.54f}, {0.33f, 0.54f}, 0.36f, ImDrawFlags_RoundCornersBottomLeft);
            d.Bowl(d.colour, {-0.10f, -0.60f}, {0.40f, 0.32f}, 0.16f, ImDrawFlags_RoundCornersBottomLeft);
            break;
        case 'R':
            d.Bowl(d.mark, {-0.39f, -0.54f}, {0.42f, 0.14f}, 0.32f);
            d.Bowl(d.colour, {-0.16f, -0.32f}, {0.20f, -0.08f}, 0.11f);
            d.Fill(d.mark, {{-0.39f, 0.00f}, {-0.16f, 0.00f}, {-0.16f, 0.54f}, {-0.39f, 0.54f}});
            d.Fill(d.mark, {{0.00f, 0.08f}, {0.25f, 0.08f}, {0.49f, 0.54f}, {0.23f, 0.54f}});
            break;
        case 'X':
            d.Fill(d.mark, {{-0.46f, -0.54f}, {-0.19f, -0.54f}, {0.46f, 0.54f}, {0.19f, 0.54f}});
            d.Fill(d.mark, {{0.19f, -0.54f}, {0.46f, -0.54f}, {-0.19f, 0.54f}, {-0.46f, 0.54f}});
            break;
        default:
            d.Fill(d.mark, {{-0.48f, -0.54f}, {-0.21f, -0.54f}, {0.12f, 0.02f}, {-0.12f, 0.06f}});
            d.Fill(d.mark, {{0.21f, -0.54f}, {0.48f, -0.54f}, {0.12f, 0.06f}, {-0.12f, 0.02f}});
            d.Fill(d.mark, {{-0.12f, 0.00f}, {0.12f, 0.00f}, {0.12f, 0.54f}, {-0.12f, 0.54f}});
            break;
    }
}

constexpr float kThin = 0.14f;  // a PlayStation's lines

void DrawSymbol(const Picture& d, char button) {
    switch (button) {
        case 'A':
            d.Line({{-0.49f, -0.49f}, {0.49f, 0.49f}}, kThin);
            d.Line({{0.49f, -0.49f}, {-0.49f, 0.49f}}, kThin);
            break;
        case 'B':
            d.draw.AddCircle(d.middle, d.unit * 0.47f, d.mark, 0, d.unit * kThin);
            break;
        case 'X':
            d.Line({{-0.47f, -0.47f}, {0.47f, -0.47f}, {0.47f, 0.47f}, {-0.47f, 0.47f}}, kThin, ImDrawFlags_Closed);
            break;
        default:
            d.Line({{0.00f, -0.45f}, {0.43f, 0.41f}, {-0.43f, 0.41f}}, kThin, ImDrawFlags_Closed);
            break;
    }
}

void DrawThinLetter(const Picture& d, char letter) {
    switch (letter) {
        case 'L':
            d.Line({{-0.23f, -0.54f}, {-0.23f, 0.47f}, {0.30f, 0.47f}}, kThin);
            break;
        case 'R':
            d.draw.PathRect(d.At({-0.26f, -0.47f}), d.At({0.27f, 0.03f}), d.unit * 0.25f,
                            ImDrawFlags_RoundCornersRight);
            d.draw.PathStroke(d.mark, ImDrawFlags_Closed, d.unit * kThin);
            d.Line({{-0.26f, -0.10f}, {-0.26f, 0.54f}}, kThin);
            d.Fill(d.mark, {{0.02f, 0.03f}, {0.18f, 0.03f}, {0.40f, 0.54f}, {0.24f, 0.54f}});
            break;
        default:  // 1
            d.Line({{0.10f, -0.54f}, {0.10f, 0.54f}}, kThin);
            d.Fill(d.mark, {{-0.17f, -0.34f}, {0.05f, -0.54f}, {0.10f, -0.34f}, {-0.13f, -0.21f}});
            break;
    }
}

// greyed out by mixing, as half clear parts would show where they overlap
ImU32 Mixed(const ImVec4& c) {
    return ImGui::ColorConvertFloat4ToU32(ImLerp(g_colors.background, c, ImGui::GetStyle().Alpha));
}

// the controller's A, B, X or Y, or what a PlayStation's has in its place
void DrawDisc(char button, ImVec2 middle) {
    ImU32 colour = Mixed(g_playstation ? ImVec4(0.15f, 0.15f, 0.16f, 1.0f) : LetterColour(button));
    ImU32 mark = Mixed(g_playstation ? SymbolColour(button) : ImVec4(1, 1, 1, 1));
    Picture disc{*ImGui::GetWindowDrawList(), middle, DiscRadius(), colour, mark};
    disc.draw.AddCircleFilled(middle, disc.unit, disc.colour);
    if (g_playstation) DrawSymbol(disc, button);
    else DrawLetter(disc, button);
}

// LB or RB, L1 or R1 on a PlayStation's: as high as a disc and twice as wide
void DrawBumper(bool right, ImVec2 middle) {
    float half = DiscRadius();  // of its height
    ImU32 colour = Mixed(g_playstation ? ImVec4(0.17f, 0.17f, 0.18f, 1.0f) : ImVec4(0.24f, 0.24f, 0.24f, 1.0f));
    ImU32 mark = Mixed(g_playstation ? ImVec4(0.71f, 0.71f, 0.71f, 1.0f) : ImVec4(0.96f, 0.95f, 0.95f, 1.0f));
    Picture letter{*ImGui::GetWindowDrawList(), middle, half * 1.31f, colour, mark};
    ImVec2 from(middle.x - half * 2, middle.y - half);
    ImVec2 to(middle.x + half * 2, middle.y + half);
    char side = right ? 'R' : 'L';
    if (g_playstation) {
        letter.draw.AddRectFilled(from, to, colour, half * 0.5f);
        letter.middle.x = middle.x - half * 0.35f;
        DrawThinLetter(letter, side);
        letter.middle.x = middle.x + half * (right ? 0.72f : 0.54f);
        DrawThinLetter(letter, '1');
        return;
    }
    ImDrawFlags outer = right ? ImDrawFlags_RoundCornersTopRight : ImDrawFlags_RoundCornersTopLeft;
    letter.draw.AddRectFilled(from, to, colour, half, outer);
    letter.middle.x = middle.x - half * (right ? 0.82f : 0.42f);
    DrawLetter(letter, side);
    letter.middle.x = middle.x + half * (right ? 0.42f : 0.61f);
    DrawLetter(letter, 'B');
}

// of a button without a picture, from its name on the Xbox's
std::string ButtonName(std::string_view name) {
    constexpr std::pair<std::string_view, std::string_view> kPlayStation[] = {
        {"LT", "L2"}, {"LS", "L3"}};
    for (auto [xbox, playstation] : kPlayStation) {
        if (g_playstation && name == xbox) return "(" + std::string(playstation) + ")";
    }
    return "(" + std::string(name) + ")";
}

// with the button that does the same while the controller is used
bool FooterButton(const char* label, char button, float width) {
    bool controller = g_controller;
    std::string text = Translate(label);
    std::string id = std::string("###") + label;
    bool pressed = ImGui::Button((controller ? id : text + id).c_str(), ImVec2(width, 0));
    NoteLit();
    if (!controller) return pressed;
    // the two together in the middle
    ImVec2 middle = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()).GetCenter();
    float half_gap = ImGui::GetFontSize() * 0.2f;
    float half_text = ImGui::CalcTextSize(text.c_str()).x * 0.5f;
    DrawCentred(ImVec2(middle.x - half_gap - DiscRadius(), middle.y), text, ImGui::GetColorU32(ImGuiCol_Text));
    DrawDisc(button, ImVec2(middle.x + half_gap + half_text, middle.y));
    return pressed;
}

// B, X and A press them too. On anything but an option A is that item's own press
void DrawButtons() {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(Translate(g_hint).c_str());
    ImGui::SameLine();
    const Tab* tab = GameTab();
    bool settings = !tab || tab->restore;
    int count = settings ? 3 : 1;
    float bw = ImGui::GetFontSize() * 8;
    float gaps = ImGui::GetStyle().ItemSpacing.x * float(count - 1);
    float pad = ImGui::GetContentRegionAvail().x - bw * float(count) - gaps;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(pad, 0.0f));
    bool asking = g_confirming;
    bool back = FooterButton("Back", 'B', bw);
    if (back || (Pressed(input::kB) && !asking)) Toggle();
    if (!settings) return;
    ImGui::SameLine();
    bool defaults = FooterButton("Defaults", 'X', bw);
    if (defaults || Pressed(input::kX)) g_confirming = true;
    ImGui::SameLine();
    ImGui::BeginDisabled(!g_display_held);
    bool apply = FooterButton("Apply", 'A', bw);
    ImGui::EndDisabled();
    if (Pressed(input::kA) && g_on_option && !asking) apply = true;
    if (!apply || !g_display_held) return;
    ApplyHeld();
    Play(Sound::Press);
}

int PushColors() {
    const Colors& c = g_colors;
    const std::pair<ImGuiCol, ImVec4> colors[] = {
        {ImGuiCol_WindowBg, c.background}, {ImGuiCol_PopupBg, c.background}, {ImGuiCol_Border, c.border},
        {ImGuiCol_Text, c.text},
        {ImGuiCol_Header, c.selected}, {ImGuiCol_HeaderHovered, c.selected}, {ImGuiCol_HeaderActive, c.selected},
        {ImGuiCol_Button, c.button}, {ImGuiCol_ButtonHovered, c.button_hovered},
        {ImGuiCol_ButtonActive, c.button_hovered}, {ImGuiCol_FrameBg, c.tab}, {ImGuiCol_FrameBgHovered, c.tab_hovered},
        {ImGuiCol_FrameBgActive, c.selected}, {ImGuiCol_ScrollbarGrab, c.selected},
        {ImGuiCol_ScrollbarBg, ImVec4()},
        {ImGuiCol_ScrollbarGrabHovered, c.button_hovered}, {ImGuiCol_ScrollbarGrabActive, c.border},
        {ImGuiCol_Separator, c.line}, {ImGuiCol_NavHighlight, c.border}, {ImGuiCol_TextSelectedBg, c.button_hovered},
    };
    for (const auto& [slot, color] : colors) ImGui::PushStyleColor(slot, color);
    return int(std::size(colors));
}

// top left, 12 high and 8 in on a frame 480 high, as the other recomps draw theirs
void DrawFpsCounter(double fps) {
    constexpr float kSize = 12;
    constexpr float kMargin = 8;
    float unit = ImGui::GetIO().DisplaySize.y / 480;
    char text[32];
    std::snprintf(text, sizeof(text), "FPS: %.1f", fps);
    auto draw = [&](float at, ImU32 colour) {
        ImVec2 pos(at * unit, at * unit);
        ImGui::GetForegroundDrawList()->AddText(ImGui::GetFont(), kSize * unit, pos, colour, text);
    };
    draw(kMargin + 1, IM_COL32_BLACK);
    draw(kMargin, IM_COL32_WHITE);
}

void DrawTitle(const char* title) {
    float pad = (ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(title).x) * 0.5f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(pad, 0.0f));
    ImGui::TextUnformatted(title);
}

// at the ends of the title's line, over the tabs they step
void DrawShoulders() {
    if (PageCount() < 2 || !g_controller) return;
    ImVec2 at = ImGui::GetCursorScreenPos();
    float half = DiscRadius() * 2;  // of a bumper's width
    float right = at.x + ImGui::GetContentRegionAvail().x;
    float y = at.y + ImGui::GetTextLineHeight() * 0.5f;
    DrawBumper(false, ImVec2(at.x + half, y));
    DrawBumper(true, ImVec2(right - half, y));
}

// a page starts at its top, and the first row brings the heading above it into view. Before the rows are drawn, or they
// show where they were for a frame
void UpdateScroll() {
    static int shown = 0;
    bool turned = std::exchange(shown, g_page) != g_page;
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    const ImGuiWindow* rows = g.NavWindow;
    bool focused = rows && (rows->Flags & ImGuiWindowFlags_ChildWindow) &&
                   rows->ParentWindow == ImGui::GetCurrentWindow();
    bool first = focused && g.NavJustMovedToId &&
                 rows->NavRectRel[ImGuiNavLayer_Main].Min.y < ImGui::GetFontSize() * 3;
    if (turned || g_focus_first || first) ImGui::SetNextWindowScroll(ImVec2(-1, 0));
}

// the rows between the title and a footer of one line
void BeginRows(bool rows_only) {
    float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetFontSize();
    UpdateScroll();
    ImGui::BeginChild("##rows", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
    // a page too short to scroll keeps the scrollbar's room, so the rows are as wide on every page
    ImGuiWindow* rows = ImGui::GetCurrentWindow();
    if (!rows->ScrollbarY) rows->ContentRegionRect.Max.x -= ImGui::GetStyle().ScrollbarSize;
    rows->WorkRect.Max.x = rows->ContentRegionRect.Max.x;
    g_hint = "";
    g_on_option = false;
    g_hidden_focus = false;
    bool off_rows = rows_only && !g_confirming && !ImGui::IsWindowFocused();
    if (g_focus_first || off_rows) {
        ImGui::SetKeyboardFocusHere();
        ImGui::GetCurrentContext()->NavMoveFlags &= ~ImGuiNavMoveFlags_Activate;  // no typing in a text row yet
    }
    g_focus_first = false;
}

void EndRows() {
    // past the last row is the first; the keyboard reaches the tabs and the footer there instead
    ImGui::NavMoveRequestTryWrapping(ImGui::GetCurrentWindow(), ImGuiNavMoveFlags_LoopY);
    ImGui::EndChild();
    ImGui::Separator();
}

void DrawSettings() {
    // a controller has its own buttons for the tabs and the footer
    bool rows_only = g_controller;
    DrawShoulders();
    DrawTitle(Translate("SETTINGS").c_str());
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, rows_only);
    DrawTabs();
    ImGui::PopItemFlag();
    BeginRows(rows_only);
    if (const Tab* tab = GameTab()) tab->draw();
    else DrawRows();
    EndRows();
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, rows_only);
    DrawButtons();
    ImGui::PopItemFlag();
    DrawConfirm({RestoreQuestion(), RestorePage, false});
}

// false while another of the console's screens is up; the settings make way
bool Open(Screen screen) {
    std::lock_guard lock(UiLock());
    if (IsOpen() && g_screen != Screen::Settings) return false;
    bool over_settings = IsOpen();
    if (over_settings) Toggle();
    g_over_settings = over_settings;
    g_confirming = false;
    g_screen = screen;
    xam::UiOpened();
    Toggle();
    return true;
}

// Achievements

// text ending at x
void DrawTextLeftOf(float x, float y, const std::string& text, ImU32 colour) {
    ImGui::GetWindowDrawList()->AddText(ImVec2(x - ImGui::CalcTextSize(text.c_str()).x, y), colour, text.c_str());
}

// as the player's Windows writes it
std::string DateText(uint64_t seconds) {
    constexpr uint64_t kTicksPerSecond = 10000000;    // FILETIME counts 100 ns from 1601
    constexpr uint64_t kUnixEpoch = 11644473600;      // seconds from there to 1970
    uint64_t ticks = (seconds + kUnixEpoch) * kTicksPerSecond;
    FILETIME utc{DWORD(ticks), DWORD(ticks >> 32)};
    FILETIME local;
    SYSTEMTIME date;
    char text[32] = "";
    if (!FileTimeToLocalFileTime(&utc, &local) || !FileTimeToSystemTime(&local, &date)) return "UNLOCKED";
    GetDateFormatA(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &date, nullptr, text, int(sizeof(text)));
    return text;
}

void DrawPicture(ImDrawList& draw, const xam::Achievement& a, ImVec2 from, float side) {
    ImVec2 to(from.x + side, from.y + side);
    PictureCorners at;
    if (AchievementPicture(a.image, at) && (a.unlocked || !a.secret)) {
        draw.AddImage(ImGui::GetIO().Fonts->TexID, from, to, ImVec2(at.left, at.top), ImVec2(at.right, at.bottom),
                      ImGui::GetColorU32(ImVec4(1, 1, 1, 1)));
        return;
    }
    ImVec2 mark = ImGui::CalcTextSize("?");
    draw.AddRectFilled(from, to, ImGui::GetColorU32(g_colors.tab));
    draw.AddText(ImVec2(from.x + (side - mark.x) * 0.5f, from.y + (side - mark.y) * 0.5f),
                 ImGui::GetColorU32(g_colors.text), "?");
}

constexpr float kRowEms = 4.0f;
constexpr float kPictureEms = 3.4f;

// picture, name over description, then the gamerscore over the date; faded while locked
void DrawAchievement(const xam::Achievement& a) {
    constexpr float kScoreEms = 7.0f;
    float em = ImGui::GetFontSize();
    float height = std::round(em * kRowEms);
    float side = std::round(em * kPictureEms);
    float margin = std::round((height - side) * 0.5f);
    ImVec2 at = ImGui::GetCursorScreenPos();
    float right = at.x + ImGui::GetContentRegionAvail().x - margin;
    ImGui::PushID(a.id);
    ImGui::Selectable("##row", false, ImGuiSelectableFlags_None, ImVec2(0, height));
    const ImVec4& text = TextOn(Lit());
    FillFocused();
    ImGui::PopID();

    bool hidden = a.secret && !a.unlocked;
    const std::string& earned = a.unlocked || a.locked_description.empty() ? a.description : a.locked_description;
    std::string name = hidden ? Translate("SECRET ACHIEVEMENT") : a.name;
    std::string about = hidden ? Translate("Unlock it to see what it is.") : earned;
    float left = at.x + height + em * 0.5f;
    float wrap = right - em * kScoreEms - left;
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a.unlocked ? 1.0f : ImGui::GetStyle().DisabledAlpha);
    ImU32 colour = ImGui::GetColorU32(text);
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    DrawPicture(draw, a, ImVec2(at.x + margin, at.y + margin), side);
    draw.AddText(ImVec2(left, at.y + margin), colour, name.c_str());
    draw.AddText(nullptr, 0.0f, ImVec2(left, at.y + margin + em * 1.3f), colour, about.c_str(), nullptr, wrap);
    DrawTextLeftOf(right, at.y + margin, std::to_string(a.gamerscore) + " G", colour);
    if (a.unlocked) DrawTextLeftOf(right, at.y + margin + em * 1.3f, DateText(a.unlocked), colour);
    ImGui::PopStyleVar();
}

// those unlocked or those still locked, under a heading when there are any
void DrawGroup(const char* title, const std::vector<xam::Achievement>& list, bool unlocked) {
    bool empty = true;
    for (const xam::Achievement& a : list) {
        if ((a.unlocked != 0) != unlocked) continue;
        if (empty) Section(title);
        empty = false;
        DrawAchievement(a);
    }
}

void LockAll() {
    xam::ResetAchievements();
    if (g_achievement_hooks.reset) g_achievement_hooks.reset();
    g_focus_first = true;  // reads the list again
}

// returns how many are unlocked
size_t DrawTotals(const std::vector<xam::Achievement>& list) {
    size_t unlocked = 0;
    uint32_t score = 0;
    uint32_t total = 0;
    for (const xam::Achievement& a : list) {
        total += a.gamerscore;
        if (!a.unlocked) continue;
        unlocked++;
        score += a.gamerscore;
    }
    ImVec2 at = ImGui::GetCursorScreenPos();
    float right = at.x + ImGui::GetContentRegionAvail().x;
    ImU32 colour = ImGui::GetColorU32(g_colors.heading);
    DrawTextLeftOf(right, at.y, std::to_string(score) + " / " + std::to_string(total) + " G", colour);
    std::string counted = std::to_string(unlocked) + " OF " + std::to_string(list.size()) + " UNLOCKED";
    ImGui::TextColored(g_colors.heading, "%s", Translate(counted).c_str());
    ImGui::Separator();
    return unlocked;
}

// Back and Reset on the right
void DrawListButtons(bool any_unlocked) {
    float width = ImGui::GetFontSize() * 8;
    float both = width * 2 + ImGui::GetStyle().ItemSpacing.x;
    bool asking = g_confirming;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - both);
    bool back = FooterButton("Back", 'B', width);
    if (back || (Pressed(input::kB) && !asking)) Toggle();
    ImGui::SameLine();
    ImGui::BeginDisabled(!any_unlocked);
    bool reset = FooterButton("Reset", 'X', width);
    ImGui::EndDisabled();
    if (reset || (Pressed(input::kX) && any_unlocked)) g_confirming = true;
}

void DrawAchievements() {
    static std::vector<xam::Achievement> list;
    if (g_focus_first) {  // just opened or reset
        list = g_achievement_hooks.list ? g_achievement_hooks.list() : xam::Achievements(BootLanguage());
    }
    bool rows_only = g_controller;
    DrawTitle(Translate("ACHIEVEMENTS").c_str());
    size_t unlocked = DrawTotals(list);
    BeginRows(rows_only);
    DrawGroup("UNLOCKED", list, true);
    DrawGroup("LOCKED", list, false);
    EndRows();
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, rows_only);
    DrawListButtons(unlocked > 0);
    ImGui::PopItemFlag();
    DrawConfirm({Translate("Lock all achievements again? This can't be undone."), LockAll, true});
}

// The keyboard, with the Xbox's layout and buttons: for the profile's name, a TextRow and any text the title asks for

enum class KeyAction { Type, Space, Symbols, Shift, Left, Right, Erase, Done };
struct Key {
    KeyAction action;
    int column;  // in cells
    int row;
    int columns;
    int rows;
    const char* label;
    uint16_t button;   // the controller's own for it
    const char* name;  // of that button
    char c;
};
// beside and below the ten columns that type
constexpr Key kActionKeys[] = {
    {KeyAction::Symbols, 0, 0, 1, 2, "#+=", 0, "LT"},  // a trigger, not a button
    {KeyAction::Left, 0, 2, 1, 1, "<", input::kLeftShoulder, "LB"},
    {KeyAction::Shift, 0, 3, 1, 2, "Shift", input::kLeftThumb, "LS"},
    {KeyAction::Space, 1, 4, 10, 1, "Space", input::kY, "Y"},
    {KeyAction::Erase, 11, 0, 1, 2, "Del", input::kX, "X"},
    {KeyAction::Right, 11, 2, 1, 1, ">", input::kRightShoulder, "RB"},
    {KeyAction::Done, 11, 3, 1, 2, "Done", input::kStart, "START"},
};
constexpr const char* kLetters[] = {"1234567890", "qwertyuiop", "asdfghjkl\"", "zxcvbnm;:!"};
constexpr const char* kSymbols[] = {"1234567890", "@#$%&*()-+", "=_/\\[]{}<>", "'`~^|.,?!:"};
constexpr int kKeyColumns = 12;
constexpr int kKeyRows = 5;

enum class Shift { Off, Once, Locked };
xam::TextPrompt g_ask;   // the title's
struct {
    const char* label;
    std::string* setting;
    bool closed;  // this and changed since its row was last drawn
    bool changed;
} g_entry;               // a TextRow's
bool g_done = false;     // not backed out
std::wstring g_typed;
size_t g_most = 0;       // letters
bool g_ascii = false;    // no others
bool g_hidden = false;   // a password
float g_scroll = 0;      // pixels, of a text wider than its bar
size_t g_caret = 0;
size_t g_mark = 0;  // where the selection starts, the caret when there is none
Shift g_shift = Shift::Once;
bool g_symbols = false;
int g_key_column = 1;
int g_key_row = 0;

std::string Utf8(std::wstring_view text) {
    std::string out;
    char letter[5];
    for (wchar_t c : text) out += ImTextCharToUtf8(letter, c);
    return out;
}

std::wstring FromUtf8(const char* text) {
    std::wstring out;
    while (*text) {
        unsigned int c = 0;
        text += ImTextCharFromUtf8(&c, text, nullptr);
        out += wchar_t(c);
    }
    return out;
}

// what types comes out as capitals: the PC's own Shift and Caps Lock count while its keyboard is used
bool Capitals() {
    return g_shift != Shift::Off || (!g_controller && ImGui::GetIO().KeyShift != g_caps_lock);
}

// a word starts with a capital on a controller, as on the console
void UpdateShift() {
    if (g_shift == Shift::Locked) return;
    bool start = g_caret == 0 || g_typed[g_caret - 1] == ' ';
    g_shift = start && g_controller ? Shift::Once : Shift::Off;
}

void StartTyping(const std::wstring& text, size_t most, bool ascii, bool hidden = false) {
    g_typed = text.substr(0, most);
    g_most = most;
    g_ascii = ascii;
    g_hidden = hidden;
    g_done = false;
    g_scroll = 0;
    g_caret = g_typed.size();
    g_mark = g_caret;
    g_shift = Shift::Off;
    UpdateShift();
    g_symbols = false;
    g_key_column = 1;
    g_key_row = 0;
}

Key KeyAt(int column, int row) {
    for (const Key& key : kActionKeys) {
        bool across = column >= key.column && column < key.column + key.columns;
        if (across && row >= key.row && row < key.row + key.rows) return key;
    }
    char c = (g_symbols ? kSymbols : kLetters)[row][column - 1];
    if (Capitals()) c = char(std::toupper(c));
    return {KeyAction::Type, column, row, 1, 1, "", 0, "", c};
}

bool SameKey(const Key& a, const Key& b) { return a.column == b.column && a.row == b.row; }

// both ways loop, over all the cells of a wide or tall key
void MoveKey() {
    if (!g_controller) return;  // the PC's arrow keys move the caret
    int down = int(ImGui::IsKeyPressed(ImGuiKey_DownArrow)) - int(ImGui::IsKeyPressed(ImGuiKey_UpArrow));
    int right = int(ImGui::IsKeyPressed(ImGuiKey_RightArrow)) - int(ImGui::IsKeyPressed(ImGuiKey_LeftArrow));
    Key from = KeyAt(g_key_column, g_key_row);
    while (down && SameKey(from, KeyAt(g_key_column, g_key_row))) g_key_row = Wrap(g_key_row, down, kKeyRows);
    from = KeyAt(g_key_column, g_key_row);
    while (right && SameKey(from, KeyAt(g_key_column, g_key_row))) {
        g_key_column = Wrap(g_key_column, right, kKeyColumns);
    }
}

void MoveCaret(size_t to, bool select) {
    g_caret = to;
    if (!select) g_mark = to;
}

void SelectAll() {
    g_mark = 0;
    g_caret = g_typed.size();
}

// a selection is left at the side stepped to
void StepCaret(int step, bool select) {
    size_t to = g_caret;
    if (g_mark != g_caret && !select) to = step < 0 ? std::min(g_mark, g_caret) : std::max(g_mark, g_caret);
    else if (step < 0 ? to > 0 : to < g_typed.size()) to += size_t(step);
    MoveCaret(to, select);
}

// what is selected, else as many letters after the caret
void EraseAt(size_t letters) {
    size_t from = std::min(g_mark, g_caret);
    if (g_mark != g_caret) letters = std::max(g_mark, g_caret) - from;
    g_typed.erase(from, letters);
    MoveCaret(from, false);
    UpdateShift();
}

void Erase() {
    if (g_mark == g_caret) StepCaret(-1, true);
    EraseAt(0);
}

void Type(wchar_t c) {
    bool control = c < ' ' || (c > '~' && c < 0xA0);
    if (control || (g_ascii && c > '~')) return;
    if (g_mark != g_caret) EraseAt(0);
    bool leads = c == ' ' && g_caret == 0 && g_screen == Screen::Profile;
    if (g_typed.size() >= g_most || leads) return;
    g_typed.insert(g_caret, 1, c);
    MoveCaret(g_caret + 1, false);
    UpdateShift();
}

bool NameMissing() { return g_screen == Screen::Profile && g_typed.empty(); }

void FinishTyping() {
    if (g_screen == Screen::Profile) {
        g_typed.erase(0, g_typed.find_first_not_of(' '));
        g_typed.erase(g_typed.find_last_not_of(' ') + 1);
        if (g_typed.empty()) return;
        xam::SignIn(Utf8(g_typed));
    }
    g_done = true;
    Toggle();
}

void PressKey(const Key& key) {
    switch (key.action) {
        case KeyAction::Type: Type(wchar_t(key.c)); break;
        case KeyAction::Space: Type(' '); break;
        case KeyAction::Symbols: g_symbols = !g_symbols; break;
        case KeyAction::Shift: g_shift = Shift((int(g_shift) + 1) % 3); break;
        case KeyAction::Left: StepCaret(-1, false); break;
        case KeyAction::Right: StepCaret(1, false); break;
        case KeyAction::Erase: Erase(); break;
        case KeyAction::Done: FinishTyping(); break;
    }
}

// from the keyboard's top left, all of them as wide as the settings and those that type square
ImRect KeyBox(const Key& key) {
    float em = ImGui::GetFontSize();
    float gap = ImGui::GetStyle().ItemSpacing.y;  // the same both ways
    float side = std::round(em * 4.8f);
    float step = std::round((em * 46.8f - side * 2 - gap) / 10);  // a key and its gap
    float left = key.column ? side + gap + step * float(key.column - 1) : 0;
    if (key.column == 0 || key.column == kKeyColumns - 1) {
        // three share the height: the rows they start on, 0, 2 and 3, are only for moving between keys
        float third = step * kKeyRows / 3;
        int place = (key.row + 1) / 2;
        return ImRect(left, std::round(third * float(place)), left + side, std::round(third * float(place + 1)) - gap);
    }
    float top = step * float(key.row);
    return ImRect(left, top, left + step * float(key.columns) - gap, top + step - gap);
}

std::string KeyLabel(const Key& key) {
    if (key.action == KeyAction::Type) return std::string(1, key.c);
    if (key.action == KeyAction::Symbols && g_symbols) return "abc";
    bool locked = g_shift == Shift::Locked || (!g_controller && g_caps_lock);
    if (key.action == KeyAction::Shift && locked) return "Caps";
    return key.label;
}

// the controller's button goes under the label
void DrawKeyText(const Key& key, ImVec2 at, ImU32 colour) {
    float half = 0;
    if (g_controller && *key.name) {
        half = ImGui::GetFontSize() * 0.55f;
        ImVec2 under(at.x, at.y + half);
        std::string_view name = key.name;
        if (name.size() == 1) DrawDisc(name[0], under);  // X or Y
        else if (name == "LB" || name == "RB") DrawBumper(name == "RB", under);
        else DrawCentred(under, ButtonName(name), colour);
    }
    DrawCentred(ImVec2(at.x, at.y - half), KeyLabel(key), colour);
}

bool Repeats(const Key& key) {
    return key.action != KeyAction::Symbols && key.action != KeyAction::Shift && key.action != KeyAction::Done;
}

// the lit one as the settings' focused row, shift as their open tab while it is on
bool DrawKey(const Key& key, bool lit) {
    ImVec2 origin = ImGui::GetCursorPos();
    ImRect box = KeyBox(key);
    bool on = key.action == KeyAction::Shift && Capitals();
    ImGui::BeginDisabled(key.action == KeyAction::Done && NameMissing());
    ImGui::SetCursorPos(ImVec2(origin.x + box.Min.x, origin.y + box.Min.y));
    ImGui::PushID(key.row * kKeyColumns + key.column);
    ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, Repeats(key));
    bool clicked = ImGui::InvisibleButton("##key", box.GetSize());
    if (lit || ImGui::IsItemHovered()) g_lit = ImGui::GetItemID();
    ImGui::PopItemFlag();
    ImGui::PopID();
    ImGui::SetCursorPos(origin);

    ImVec2 from = ImGui::GetItemRectMin();
    ImVec2 to = ImGui::GetItemRectMax();
    ImVec4 fill = on ? g_colors.selected : g_colors.button;
    if (ImGui::IsItemHovered()) fill = g_colors.button_hovered;
    if (lit) fill = g_colors.selected;
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    draw.AddRectFilled(from, to, ImGui::GetColorU32(fill));
    if (lit) draw.AddRect(from, to, ImGui::GetColorU32(g_colors.border));
    const ImVec4& open = g_colors.selected_text.w > 0 ? g_colors.selected_text : g_colors.heading;
    ImU32 text = ImGui::GetColorU32(on ? open : TextOn(lit));
    DrawKeyText(key, ImVec2((from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f), text);
    ImGui::EndDisabled();
    return clicked;
}

// one press a frame, after they are all drawn, as Done closes them
void DrawKeys() {
    MoveKey();
    Key lit = KeyAt(g_key_column, g_key_row);
    Key pressed = lit;
    bool press = false;
    g_hidden_focus = false;
    for (int row = 0; row < kKeyRows; row++) {
        for (int column = 0; column < kKeyColumns; column++) {
            Key key = KeyAt(column, row);
            if (key.column != column || key.row != row) continue;
            bool on = g_controller && SameKey(key, lit);
            uint16_t buttons = key.button | (on ? input::kA : 0);
            auto down = Repeats(key) ? Repeating : Pressed;
            if (!DrawKey(key, on) && !(buttons && down(input::Button(buttons)))) continue;
            pressed = key;
            press = true;
        }
    }
    if (g_trigger_pressed) g_symbols = !g_symbols;
    if (!press) return;
    Play(Sound::Press);
    PressKey(pressed);
}

std::string Selected() {
    size_t from = std::min(g_mark, g_caret);
    return Utf8(g_typed.substr(from, std::max(g_mark, g_caret) - from));
}

void Paste() {
    const char* text = ImGui::GetClipboardText();
    for (wchar_t c : FromUtf8(text ? text : "")) Type(c);
}

// the PC's keyboard types and edits as in any text box
void ReadTyping() {
    for (ImWchar c : ImGui::GetIO().InputQueueCharacters) Type(c);
    if (g_controller) return;
    bool select = ImGui::GetIO().KeyShift;
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) StepCaret(-1, select);
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) StepCaret(1, select);
    if (ImGui::IsKeyPressed(ImGuiKey_Home)) MoveCaret(0, select);
    if (ImGui::IsKeyPressed(ImGuiKey_End)) MoveCaret(g_typed.size(), select);
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace)) Erase();
    if (ImGui::IsKeyPressed(ImGuiKey_Delete)) EraseAt(1);
    if (!ImGui::GetIO().KeyCtrl) return;
    if (ImGui::IsKeyPressed(ImGuiKey_A, false)) SelectAll();
    bool cut = !g_hidden && ImGui::IsKeyPressed(ImGuiKey_X, false);
    bool copy = cut || (!g_hidden && ImGui::IsKeyPressed(ImGuiKey_C, false));
    if (copy && g_mark != g_caret) ImGui::SetClipboardText(Selected().c_str());
    if (cut && g_mark != g_caret) EraseAt(0);
    if (ImGui::IsKeyPressed(ImGuiKey_V, false)) Paste();
}

// the first letters as they are drawn
std::string Shown(size_t letters) {
    return g_hidden ? std::string(letters, '*') : Utf8(g_typed.substr(0, letters));
}

float WidthTo(size_t letter) { return ImGui::CalcTextSize(Shown(letter).c_str()).x; }

// a click puts the caret there, a drag selects and a double click selects it all
void PointAtText(ImVec2 size, float left) {
    ImGui::InvisibleButton("##text", size);
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
    if (!ImGui::IsItemActive()) return;
    size_t at = 0;
    float mouse = ImGui::GetIO().MousePos.x - left;
    while (at < g_typed.size() && mouse > (WidthTo(at) + WidthTo(at + 1)) * 0.5f) at++;
    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        SelectAll();
    } else if (ImGui::IsItemActivated()) {
        MoveCaret(at, ImGui::GetIO().KeyShift);
    } else if (ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
        MoveCaret(at, true);
    }
}

// a text wider than room moves along with the caret
void ScrollToCaret(float room, float caret_width) {
    float caret = WidthTo(g_caret) + caret_width;
    float end = std::max(room, WidthTo(g_typed.size()) + caret_width);
    g_scroll = std::clamp(g_scroll, caret - room, caret - caret_width);
    g_scroll = std::clamp(g_scroll, 0.0f, end - room);
}

// on a bar like the settings' tabs
void DrawTyped(float width) {
    constexpr float kCaretWidth = 2;
    float em = ImGui::GetFontSize();
    float height = ImGui::GetFrameHeight();
    float inset = ImGui::GetStyle().ItemInnerSpacing.x;
    ImVec2 at = ImGui::GetCursorScreenPos();
    float left = at.x + inset;
    float y = at.y + ImGui::GetStyle().FramePadding.y;
    PointAtText(ImVec2(width, height), left - g_scroll);
    std::string count = std::to_string(g_typed.size()) + " / " + std::to_string(g_most);
    float room = std::floor(width - inset * 2 - em - ImGui::CalcTextSize(count.c_str()).x);
    ScrollToCaret(room, kCaretWidth);
    float x = left - g_scroll;
    ImU32 text = ImGui::GetColorU32(TextOn(true));
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    draw.AddRectFilled(at, ImVec2(at.x + width, at.y + height), ImGui::GetColorU32(g_colors.selected));
    DrawTextLeftOf(at.x + width - inset, y, count, text);
    draw.PushClipRect(ImVec2(left, at.y), ImVec2(left + room, at.y + height), true);
    ImVec2 from(x + WidthTo(std::min(g_mark, g_caret)), y);
    ImVec2 to(x + WidthTo(std::max(g_mark, g_caret)), y + em);
    std::string typed = Shown(g_typed.size());
    draw.AddText(ImVec2(x, y), text, typed.c_str());
    if (g_mark != g_caret) {  // the bar's two colours swapped, so it stands out in any game's
        draw.AddRectFilled(from, to, text);
        draw.PushClipRect(from, to, true);
        draw.AddText(ImVec2(x, y), ImGui::GetColorU32(g_colors.selected), typed.c_str());
        draw.PopClipRect();
    }
    float caret = std::round(x + WidthTo(g_caret));
    bool shown = std::fmod(ImGui::GetTime(), 1.0) < 0.5;
    if (shown) draw.AddRectFilled(ImVec2(caret, y), ImVec2(caret + kCaretWidth, y + em), text);
    draw.PopClipRect();
}

// the title's own words for what it wants
void DrawAsked(float width) {
    if (!g_ask.title.empty()) DrawTitle(g_ask.title.c_str());
    if (g_ask.text.empty()) return;
    if (ImGui::CalcTextSize(g_ask.text.c_str()).x <= width) return DrawTitle(g_ask.text.c_str());
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
    ImGui::TextUnformatted(g_ask.text.c_str());
    ImGui::PopTextWrapPos();
}

void DrawKeyboard() {
    static bool controller = false;
    if (controller != g_controller) UpdateShift();
    controller = g_controller;
    ImVec2 size = KeyBox(KeyAt(kKeyColumns - 1, kKeyRows - 1)).Max;
    bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter, false);
    g_focus_first = false;
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);  // MoveKey does it
    ReadTyping();
    if (g_screen == Screen::Profile) DrawTitle(Translate("PROFILE NAME").c_str());
    else if (g_screen == Screen::Entry) DrawTitle(Translate(g_entry.label).c_str());
    else DrawAsked(size.x);
    DrawTyped(size.x);
    ImGui::Dummy(ImVec2(0, std::round(ImGui::GetFontSize() * 0.2f)));
    DrawKeys();
    ImGui::Dummy(size);
    ImGui::PopItemFlag();
    ImGui::GetCurrentContext()->NavId = 0;  // or a typed space presses the button clicked last
    if (!OnKeyboard()) return;  // Done was pressed
    if (enter) FinishTyping();
    else if (Pressed(input::kB)) Toggle();
}

// The title's questions

xam::Prompt g_message;
int g_answer = xam::kNoButton;

// lit as under the mouse while the controller or arrow keys are on it
bool LitButton(const char* label, ImVec2 size, bool lit) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(lit ? ImGuiCol_ButtonHovered : ImGuiCol_Button));
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor();
    return clicked;
}

void DrawMessage() {
    float em = ImGui::GetFontSize();
    bool refocus = g_focus_first || (g_controller && !ImGui::IsWindowFocused());
    g_focus_first = false;
    g_hidden_focus = false;
    DrawTitle(g_message.title.c_str());
    ImGui::Separator();
    ImGui::TextWrapped("%s", g_message.text.c_str());
    ImGui::Dummy(ImVec2(0, em * 0.5f));
    bool answered = Pressed(input::kB);
    for (size_t i = 0; i < g_message.buttons.size(); i++) {
        const char* label = g_message.buttons[i].c_str();
        ImGui::PushID(int(i));
        if (refocus && i == g_message.focus) ImGui::SetKeyboardFocusHere();
        bool lit = g_show_focus && ImGui::GetFocusID() == ImGui::GetID(label);
        if (LitButton(label, ImVec2(ImGui::GetContentRegionAvail().x, 0), lit)) {
            g_answer = int(i);
            answered = true;
        }
        ItemFocused();
        ImGui::PopID();
    }
    ImGui::NavMoveRequestTryWrapping(ImGui::GetCurrentWindow(), ImGuiNavMoveFlags_LoopY);
    if (answered) Toggle();
}

// The achievement popup

constexpr float kPopupSeconds = 7.0f;
constexpr float kPopupFade = 0.5f;
constexpr const char* kCarried = "XEX_RECOMP_POPUP";  // environment: the shown popup's age, then the ids
float g_carried_age = 0;

// what the process before a relaunch had left to show
std::deque<uint16_t> Carried() {
    std::deque<uint16_t> ids;
    const char* text = std::getenv(kCarried);
    std::istringstream in(text ? text : "");
    in >> g_carried_age;
    for (uint16_t id; in >> id;) ids.push_back(id);
    return ids;
}

std::deque<uint16_t> g_unlocked = Carried();  // ids waiting for the popup
xam::Achievement g_popup;
float g_popup_age = kPopupSeconds;

void CarryPopup() {
    std::lock_guard lock(UiLock());
    for (uint16_t id : xam::TakeUnlocked()) g_unlocked.push_back(id);
    bool shown = g_popup_age < kPopupSeconds;
    if (shown) g_unlocked.push_front(g_popup.id);
    std::string text = std::to_string(shown ? g_popup_age : 0.0f);
    for (uint16_t id : g_unlocked) text += " " + std::to_string(id);
    _putenv_s(kCarried, g_unlocked.empty() ? "" : text.c_str());
}

const bool g_carries = (g_carry_popup = CarryPopup, true);
const bool g_keys = (input::g_panel_keys = true, true);

// false when there is none to show
bool StepPopup() {
    if (kernel::g_relaunching) return g_popup_age < kPopupSeconds;  // held, the new process goes on with it
    for (uint16_t id : xam::TakeUnlocked()) g_unlocked.push_back(id);
    if (!Get().achievement_notification) {
        g_unlocked.clear();  // not shown later once it is on again
        g_popup_age = kPopupSeconds;
        return false;
    }
    g_popup_age += std::min(ImGui::GetIO().DeltaTime, 0.1f);  // a load's long frame counts no more than this
    if (g_popup_age < kPopupSeconds) return true;
    if (g_unlocked.empty()) return false;
    for (const xam::Achievement& a : xam::Achievements(BootLanguage())) {
        if (a.id == g_unlocked.front()) g_popup = a;
    }
    g_unlocked.pop_front();
    // one carried over a relaunch already had its sound
    if (g_carried_age == 0) PlayAchievementSound();
    g_popup_age = std::exchange(g_carried_age, 0.0f);
    return true;
}

// at the low side, the high side or neither
float Place(bool low, bool high, float room, float margin) {
    if (low == high) return std::round(room * 0.5f);
    return low ? margin : room - margin;
}

// where the title asks for it, one size whatever the text: a larger row of the list with a heading
void DrawPopup() {
    constexpr float kTextEms = 21.0f;
    ImVec2 screen = ImGui::GetIO().DisplaySize;
    ImFont* font = ImGui::GetIO().Fonts->Fonts.back();  // the larger one when the game gave its own
    float em = PopupTextPixels(screen.y);
    float height = std::round(em * kRowEms);
    float side = std::round(em * kPictureEms);
    float inset = std::round((height - side) * 0.5f);
    float gap = std::round(em * 0.5f);
    float wrap = std::round(em * kTextEms);
    float width = height + gap + wrap + gap;
    float rounding = std::round(em * 0.4f);
    float margin = std::round(18 * screen.y / 480);
    uint32_t at_side = xam::PopupPosition();
    ImVec2 at(Place(at_side & xam::kPopupLeft, at_side & xam::kPopupRight, screen.x - width, margin),
              Place(at_side & xam::kPopupTop, at_side & xam::kPopupBottom, screen.y - height, margin));
    ImVec2 end(at.x + width, at.y + height);

    float small = std::round(em * 0.8f);
    auto measure = [&](float size, const std::string& text) {
        return font->CalcTextSizeA(size, FLT_MAX, wrap, text.c_str());
    };
    float about = small;  // smaller still when the description needs a third line
    while (measure(about, g_popup.description).y > about * 2) about--;
    float text_h = small + em + measure(about, g_popup.description).y;
    std::string score = std::to_string(g_popup.gamerscore) + " G";

    ImDrawList& draw = *ImGui::GetForegroundDrawList();
    float fade = std::min(g_popup_age, kPopupSeconds - g_popup_age) / kPopupFade;
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::clamp(fade, 0.0f, 1.0f));
    ImU32 heading = ImGui::GetColorU32(g_colors.heading);
    ImU32 text = ImGui::GetColorU32(g_colors.text);
    draw.AddRectFilled(at, end, ImGui::GetColorU32(g_colors.background), rounding);
    draw.AddRect(at, end, ImGui::GetColorU32(g_colors.border), rounding, 0, 2.0f);
    DrawPicture(draw, g_popup, ImVec2(at.x + inset, at.y + inset), side);
    float x = at.x + height + gap;
    float y = std::round(at.y + (height - text_h) * 0.5f);
    draw.AddText(font, small, ImVec2(x, y), heading, Translate("ACHIEVEMENT UNLOCKED").c_str());
    draw.AddText(font, small, ImVec2(x + wrap - measure(small, score).x, y), heading, score.c_str());
    draw.AddText(font, em, ImVec2(x, y + small), text, g_popup.name.c_str());
    draw.AddText(font, about, ImVec2(x, y + small + em), text, g_popup.description.c_str(), nullptr, wrap);
    ImGui::PopStyleVar();
}

struct View {
    bool open = false;
    Screen screen = Screen::Settings;
    int page = 0;
    bool asking = false;
    bool operator==(const View&) const = default;
};

// one sound a frame at most. What a new page lights up first is not heard
void PlayFrameSound() {
    static View was;
    static ImGuiID was_lit = 0;
    View now{IsOpen(), g_screen, g_page, g_confirming};
    bool asked = now.asking != was.asking;
    if (now != was) {
        g_sound = asked && now.open ? Sound::Press : Sound::Page;
        g_lit = 0;
    } else if (!g_sound && was_lit && g_lit != was_lit) {
        g_sound = Sound::Move;
    }
    was = now;
    was_lit = g_lit;
    std::optional<Sound> sound = std::exchange(g_sound, std::nullopt);
    if (sound && g_play) g_play(*sound);
}

void DrawPanel() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    float em = ImGui::GetFontSize();
    constexpr const char* kWindows[] = {"##settings", "##achievements", "##profile",
                                          "##entry", "##text", "##message"};
    Screen screen = g_screen;
    ImVec2 size(em * 50, em * 32);
    if (OnKeyboard()) size = ImVec2();  // 0 fits what is in it
    if (screen == Screen::Message) size = ImVec2(em * 30, 0);
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    int colors = PushColors();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 1.6f, em * 1.2f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar;
    if (ImGui::Begin(kWindows[int(screen)], nullptr, kFlags)) {
        switch (screen) {
            case Screen::Settings: DrawSettings(); break;
            case Screen::Achievements: DrawAchievements(); break;
            case Screen::Profile:
            case Screen::Entry:
            case Screen::Text: DrawKeyboard(); break;
            case Screen::Message: DrawMessage(); break;
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(colors);
}

uint32_t Argb(const ImVec4& c) {
    auto byte = [](float v) { return uint32_t(v * 255.0f + 0.5f); };
    return 0xFF000000 | byte(c.x) << 16 | byte(c.y) << 8 | byte(c.z);
}

}  // namespace

void SetColors(const Colors& colors) {
    g_colors = colors;
    const ImVec4& back = colors.background;
    const ImVec4& text = colors.text;
    auto fade = [](float from, float to) { return from + (to - from) * 0.6f; };
    ImVec4 dim(fade(back.x, text.x), fade(back.y, text.y), fade(back.z, text.z), 1);
    g_panel_colours = {.background = Argb(back),
                       .text = Argb(text),
                       .dim = Argb(dim),
                       .bar_empty = Argb(colors.button),
                       .bar_full = Argb(colors.selected),
                       .lit_text = Argb(TextOn(true))};
}

const Colors& GetColors() { return g_colors; }

void AddTab(const Tab& tab) { g_tabs.push_back(tab); }

void AddRows(const Rows& rows) { g_game_rows.push_back(rows); }

void SetAchievementHooks(const AchievementHooks& hooks) { g_achievement_hooks = hooks; }

void SetSounds(void (*play)(Sound sound)) { g_play = play; }

void Play(Sound sound) { g_sound = sound; }

void SetHint(const char* text) { g_hint = text; }

int Wrap(int index, int step, int count) {
    index = (index + step) % count;
    return index < 0 ? index + count : index;
}

int StepRange(int value, int lo, int hi, int inc, int step) {
    int count = (hi - lo) / inc + 1;
    return lo + inc * Wrap((std::clamp(value, lo, hi) - lo) / inc, step, count);
}

RowBox MeasureRow() {
    const ImGuiStyle& style = ImGui::GetStyle();
    RowBox box;
    box.row_w = ImGui::GetContentRegionAvail().x;
    box.row_h = ImGui::GetFrameHeight();
    box.value_w = ImGui::GetFontSize() * kValueEms;
    box.block_w = box.row_h * 2 + box.value_w + style.ItemSpacing.x * 2;
    box.row_x = ImGui::GetCursorPosX();
    box.row_y = ImGui::GetCursorPosY();
    return box;
}

void RowTexts(const RowBox& box, const char* left, const char* right) {
    float inset = ImGui::GetStyle().ItemInnerSpacing.x;
    ImGui::SetCursorPos(ImVec2(box.row_x + inset, box.row_y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(left);
    if (!*right) return;
    ImGui::SetCursorPos(ImVec2(box.row_x + box.row_w - inset - ImGui::CalcTextSize(right).x, box.row_y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(right);
}

void RowLabel(const RowBox& box, const char* label) { RowTexts(box, Translate(label).c_str(), ""); }

void EndRow(const RowBox& box) {
    ImGui::SetCursorPos(ImVec2(box.row_x, box.row_y));
    ImGui::Dummy(ImVec2(box.row_w, box.row_h));
}

bool ItemFocused() {
    // the arrow keys start from the row under the mouse, its own arrows included
    bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
    if (hovered && !g_show_focus) {
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        // set by it after a press by key or button, a mouse that stays still could then click nothing on the row
        ImGui::GetCurrentContext()->NavDisableMouseHover = false;
    }
    NoteLit();
    if (!ImGui::IsItemFocused()) return false;
    g_hidden_focus = ImGui::IsItemVisible() && !hovered;
    return g_show_focus;
}

const ImVec4& TextOn(bool selected) {
    return selected && g_colors.selected_text.w > 0 ? g_colors.selected_text : g_colors.text;
}

void Section(const char* title) {
    float em = ImGui::GetFontSize();
    ImGui::Dummy(ImVec2(0, std::round(em * 0.5f)));
    ImGui::PushStyleColor(ImGuiCol_Text, g_colors.heading);
    ImGui::TextUnformatted(Translate(title).c_str());
    ImGui::PopStyleColor();
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, std::round(em * 0.2f)));
}

int OptionRow(const char* label, const char* value) {
    RowBox box = MeasureRow();
    ImGui::PushID(label);
    int step = 0;
    ImGui::Selectable("##row", false, ImGuiSelectableFlags_AllowOverlap, ImVec2(box.row_w, box.row_h));
    const ImVec4& text = TextOn(Lit());
    bool focused = FillFocused();
    if (focused) {
        step = FocusedStep();
        g_on_option = true;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    RowLabel(box, label);
    ImGui::PopStyleColor();
    if (int clicked = ValueBlock(box, Translate(value).c_str(), text, focused)) step = clicked;
    if (step) Play(Sound::Change);
    ImGui::PopID();
    EndRow(box);
    return step;
}

bool NameRow(const char* name, const char* value, const char* id) {
    RowBox box = MeasureRow();
    ImGui::PushID(id);
    bool picked = ImGui::Selectable("##row", false, ImGuiSelectableFlags_None, ImVec2(box.row_w, box.row_h));
    const ImVec4& text = TextOn(Lit());
    FillFocused();
    if (picked) Play(Sound::Press);
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    RowTexts(box, name, value);
    ImGui::PopStyleColor();
    ImGui::PopID();
    EndRow(box);
    return picked;
}

bool ButtonRow(const char* label, const char* id) { return NameRow(Translate(label).c_str(), "", id ? id : label); }

bool TextRow(const char* label, std::string& setting, bool hidden) {
    constexpr size_t kMostLetters = 63;
    RowBox box = MeasureRow();
    ImVec2 corner = ImGui::GetCursorScreenPos();
    ImVec2 from(corner.x + box.row_w - box.block_w, corner.y);
    ImVec2 to(corner.x + box.row_w, corner.y + box.row_h);
    bool ours = g_entry.setting == &setting;
    if (ours && std::exchange(g_entry.closed, false)) ImGui::SetKeyboardFocusHere();
    bool picked = NameRow(Translate(label).c_str(), "", label);
    std::string text = hidden ? std::string(setting.size(), '*') : setting;
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    draw.AddRectFilled(from, to, ImGui::GetColorU32(ImGuiCol_FrameBg));
    draw.PushClipRect(from, to, true);
    ImVec2 inset = ImGui::GetStyle().FramePadding;
    draw.AddText(ImVec2(from.x + inset.x, from.y + inset.y), ImGui::GetColorU32(g_colors.text), text.c_str());
    draw.PopClipRect();
    if (picked && Open(Screen::Entry)) {
        g_entry = {label, &setting, false, false};
        StartTyping(FromUtf8(setting.c_str()), kMostLetters, false, hidden);
    }
    return ours && std::exchange(g_entry.changed, false);
}

bool IsOpen() { return g_open.load(std::memory_order_relaxed); }

void Toggle() {
    std::lock_guard lock(UiLock());
    if (!IsOpen()) {
        g_focus_first = true;
        g_show_focus = g_controller.load();
    }
    g_open.store(!IsOpen(), std::memory_order_relaxed);
    input::HoldKeystrokes(IsOpen());
    input::HoldKeys(IsOpen());
    g_display_held = false;
    if (IsOpen()) return;
    Screen closed = g_screen.exchange(Screen::Settings);
    if (closed != Screen::Settings) xam::UiClosed();
    if (closed == Screen::Message) xam::AnswerPrompt(g_message, g_answer);
    if (closed == Screen::Text) xam::AnswerText(g_ask, g_done ? &g_typed : nullptr);
    g_entry.closed = closed == Screen::Entry;
    if (closed == Screen::Entry && g_done) {
        std::string typed = Utf8(g_typed);
        g_entry.changed = typed != *g_entry.setting;
        *g_entry.setting = typed;
        Save();
    }
    if (std::exchange(g_over_settings, false)) Toggle();
}

void OpenPage(int page) {
    std::lock_guard lock(UiLock());
    if (IsOpen() && g_screen != Screen::Settings) return;
    if (!IsOpen()) Toggle();
    g_page = std::clamp(page, 0, PageCount() - 1);
    g_page_set = true;
    g_focus_first = true;
}

void OpenDashboard() {
    std::lock_guard lock(UiLock());
    AddOwnTabs();
    OpenPage(PageCount() - 1);
}

const bool g_links = (g_dashboard = OpenDashboard, true);

bool ShowAchievements() { return Open(Screen::Achievements); }

bool ShowSignIn() {
    std::lock_guard lock(UiLock());
    if (!Open(Screen::Profile)) return false;
    StartTyping(L"", xam::kMaxGamertag, true);
    return true;
}

bool ShowKeyboard(const xam::TextPrompt& ask) {
    std::lock_guard lock(UiLock());
    if (!Open(Screen::Text)) return false;
    g_ask = ask;
    StartTyping(ask.start, ask.most, ask.ascii);
    if (ask.selected) SelectAll();
    return true;
}

bool ShowMessageBox(const xam::Prompt& box) {
    std::lock_guard lock(UiLock());
    if (!Open(Screen::Message)) return false;
    g_message = box;
    g_answer = xam::kNoButton;
    return true;
}

void Draw(double fps) {
    AddOwnTabs();
    ImGuiIO& io = ImGui::GetIO();
    ReadController();
    io.KeyRepeatRate = 0.1f;  // held arrows step ten times a second, ImGui's twenty is too fast for settings
    // whole pixels, or the rows' rounding makes the list longer as it scrolls and its end is never reached
    io.FontGlobalScale = PanelTextPixels(io.DisplaySize.y) / ImGui::GetFont()->FontSize;
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;  // ReadController does it
    ImGui::GetStyle().Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.5f);
    UpdateCursor();
    if (IsOpen()) UpdateFocus();
    if (Get().fps_counter && !Replaced("FPS COUNTER")) DrawFpsCounter(fps);
    if (IsOpen()) DrawPanel();
    PlayFrameSound();
    if (!Replaced("ACHIEVEMENT NOTIFICATION") && StepPopup()) DrawPopup();
}

// F10 is a system key, so Windows' menu key handling is kept away from it
bool Message(void*, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    NoteMouseKeyboard(msg, lp);
    if (input::KeysMessage(msg, wp, lp, result)) return true;
    if (msg == WM_SYSKEYUP && wp == VK_F10) {
        *result = 0;
        return true;
    }
    bool pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lp & (1 << 30));  // bit 30: a held key's repeat
    if (!pressed || (wp != VK_F10 && !(wp == VK_ESCAPE && IsOpen() && !BindingKey()))) return false;
    Switch();
    *result = 0;
    return true;
}

void Pad(int port, input::Pad& pad) {
    if (port < 0 || port >= kPorts) return;
    GamePort& p = g_ports[port];
    std::lock_guard lock(p.lock);
    // the buttons that opened or closed the panel stay from the game until they are let go
    if (IsOpen() || OpenHeld(pad.buttons)) p.kept = true;
    else if (!pad.buttons) p.kept = false;
    if (p.kept) {
        p.waiting.clear();
        p.now = 0;
        p.shown = 0;
        pad = input::Pad{.connected = pad.connected};
        return;
    }
    pad.buttons = uint16_t((pad.buttons & ~kOpenButtons) | Late(p, pad.buttons & kOpenButtons));
    input::ApplyKeys(port, pad);
}

}  // namespace app::panel
