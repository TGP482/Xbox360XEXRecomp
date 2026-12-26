// the settings panel on F10
#include "app/panel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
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

#include "app/app.h"
#include "audio/xaudio2.h"
#include "core/input.h"
#include "gpu/backend.h"
#include "xam/achievements.h"
#include "xam/voice.h"

namespace app::panel {

namespace {

std::atomic<bool> g_open{false};
std::atomic<bool> g_confirming{false};  // Defaults is asking first
Colors g_colors;
std::vector<Tab> g_tabs;
std::vector<Rows> g_game_rows;
const char* g_hint = "";

constexpr uint32_t kAnisoValues[] = {0, 2, 4, 8, 16};
const char* const kAnisoNames[] = {"OFF", "2x", "4x", "8x", "16x"};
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
    Aniso,
    PauseOnFocusLoss,
    AchievementNotification,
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
    {RowId::Aniso, "ANISOTROPIC FILTERING"},
    {RowId::Heading, "GENERAL"},
    {RowId::PauseOnFocusLoss, "PAUSE ON FOCUS LOSS"},
    {RowId::AchievementNotification, "ACHIEVEMENT NOTIFICATION"},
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

// the player who had the controller gets this one's old one
void StepPlayer(Settings& s, int player, int step) {
    int old = s.players[player].pad;
    int pad = Wrap(old, step, kPorts);
    for (Port& p : s.players) {
        if (p.pad == pad) p.pad = old;
    }
    s.players[player].pad = pad;
}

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

// with the keyboard among the devices. An unplugged controller is left out unless the player has it now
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
        case RowId::MaxFps: StepTable(kFpsCaps, s.fps_cap, step); break;
        case RowId::Aniso: StepTable(kAnisoValues, s.aniso, step); break;
        case RowId::Language: StepLanguage(s, step); break;
        case RowId::Microphone: StepMicrophone(s, step); break;
        case RowId::Player1:
        case RowId::Player2:
        case RowId::Player3:
        case RowId::Player4:
            if (kGame.keyboard) StepDevices(s, PlayerOf(id), step);
            else StepPlayer(s, PlayerOf(id), step);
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

std::string PlayerText(const Port& p) {
    bool keyboard = kGame.keyboard && p.keyboard;
    if (p.pad < 0) return keyboard ? "KEYBOARD" : "NOT CONNECTED";
    std::string name = "CONTROLLER " + std::to_string(p.pad + 1);
    if (keyboard) return "KEYBOARD + " + name;
    return input::PadConnected(p.pad) ? name : name + " (UNPLUGGED)";
}

std::string Text(RowId id, Settings& s) {
    if (id == RowId::HdrOutput && !gpu::HdrOn()) return "NOT SUPPORTED";
    if (bool* flag = ToggleFlag(s, id)) return *flag ? "ON" : "OFF";
    switch (id) {
        case RowId::RenderResolution: return RenderText(s);
        case RowId::ColourBlind: return kColourBlindNames[std::min(s.colour_blind, 3u)];
        case RowId::MaxFps: return FpsCapText(kFpsCaps[NearestIndex(kFpsCaps, s.fps_cap)]);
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
    return id == RowId::DumpFormat && !Get().dump_textures;
}

// left out where the game colours the frame itself, keeps its own frame rate, has one language or no voice chat
bool Hidden(RowId id) {
    if (id == RowId::ColourBlind) return kGame.frame_colour != nullptr;
    if (id == RowId::MaxFps) return kGame.title_frame_rate;
    if (id == RowId::Language) return Languages().size() < 2;
    return (id == RowId::Microphone || id == RowId::PushToTalk) && !kGame.talk_key;
}

// The controller. SDL's pads, as ImGui's own support only knows the first XInput one

constexpr uint16_t kOpenButtons = input::kBack | input::kStart;  // held together, F10
uint16_t g_held_buttons = 0;
uint16_t g_sent_buttons = 0;     // to ImGui as keys
uint16_t g_pressed_buttons = 0;  // went down this frame
bool g_on_option = false;        // the focused row is an option
std::atomic<bool> g_controller{false};  // used last, not the keyboard or mouse
std::atomic<bool> g_show_focus{false};  // the controller or arrow keys pick the row, not the mouse
bool g_hidden_focus = false;            // a row in view has the focus and nothing shows it
bool g_first_arrow = false;             // this frame's key only showed the focus

bool Pressed(input::Button button) { return g_pressed_buttons & button; }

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

void ReadController() {
    bool front = GetForegroundWindow() == static_cast<HWND>(Window());
    uint16_t held = front ? input::HeldOnAnyControllerPad().buttons : 0;
    uint16_t pressed = held & ~g_held_buttons;
    g_held_buttons = held;
    if (pressed) g_controller = g_show_focus = true;
    if (OpenHeld(held) && (pressed & kOpenButtons)) Switch();
    g_pressed_buttons = IsOpen() ? pressed : 0;
    // a button held since before the panel opened does nothing on it
    SendKeys(IsOpen() ? held & (g_sent_buttons | pressed) : 0);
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
    if (step && !greyed) ChangeRow(r.id, step);
}

void DrawRows() {
    for (const Row& r : kRows) {
        if (!Hidden(r.id)) DrawRow(r);
        for (const Rows& rows : g_game_rows) {
            if (std::string_view(rows.after) == r.label) rows.draw();
        }
    }
}

// Pages, the settings first and then the game's tabs

int g_page = 0;
std::atomic<bool> g_focus_first{true};  // the page's first row takes the focus

int PageCount() { return int(g_tabs.size()) + 1; }

const char* PageTitle(int page) { return page ? g_tabs[size_t(page - 1)].title : "RECOMP SETTINGS"; }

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
            ImGuiTabItemFlags select = step && i == g_page ? ImGuiTabItemFlags_SetSelected : 0;
            if (ImGui::BeginTabItem(PageTitle(i), nullptr, select)) {
                if (!step) g_page = i;
                ImGui::EndTabItem();
            }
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
    bool reset = ImGui::Button("Reset", size);
    if (!question.lasting) ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    bool cancel = ImGui::Button("Cancel", size) || Pressed(input::kB);
    if (question.lasting) ImGui::SetItemDefaultFocus();
    if (reset) question.reset();
    if (reset || cancel) g_confirming = false;
    if (!g_confirming) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// with the button that does the same while the controller is used
bool FooterButton(const char* label, const char* button, float width) {
    std::string text = g_controller ? std::string(label) + " (" + button + ")" : label;
    return ImGui::Button((text + "###" + label).c_str(), ImVec2(width, 0));
}

// B, X and A press them too. On anything but an option A is that item's own press
void DrawButtons() {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(g_hint);
    ImGui::SameLine();
    const Tab* tab = GameTab();
    bool settings = !tab || tab->restore;
    int count = settings ? 3 : 1;
    float bw = ImGui::GetFontSize() * 8;
    float gaps = ImGui::GetStyle().ItemSpacing.x * float(count - 1);
    float pad = ImGui::GetContentRegionAvail().x - bw * float(count) - gaps;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(pad, 0.0f));
    bool asking = g_confirming;
    bool back = FooterButton("Back", "B", bw);
    if (back || (Pressed(input::kB) && !asking)) Toggle();
    if (!settings) return;
    ImGui::SameLine();
    bool defaults = FooterButton("Defaults", "X", bw);
    if (defaults || Pressed(input::kX)) g_confirming = true;
    ImGui::SameLine();
    ImGui::BeginDisabled(!g_display_held);
    bool apply = FooterButton("Apply", "A", bw);
    ImGui::EndDisabled();
    if (Pressed(input::kA) && g_on_option && !asking) apply = true;
    if (apply && g_display_held) ApplyHeld();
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
    float left = ImGui::GetCursorPosX();
    float right = left + ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("RB").x;
    float y = ImGui::GetCursorPosY();
    ImGui::TextUnformatted("LB");
    ImGui::SetCursorPos(ImVec2(right, y));
    ImGui::TextUnformatted("RB");
    ImGui::SetCursorPos(ImVec2(left, y));
}

// the first row brings the heading above it into view
void ShowTopHeading() {
    const ImGuiWindow* rows = ImGui::GetCurrentWindow();
    bool moved = ImGui::GetCurrentContext()->NavJustMovedToId && ImGui::IsWindowFocused();
    if (moved && rows->NavRectRel[ImGuiNavLayer_Main].Min.y < ImGui::GetFontSize() * 3) ImGui::SetScrollY(0);
}

// the rows between the title and a footer of one line
void BeginRows(bool rows_only) {
    float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetFontSize();
    ImGui::BeginChild("##rows", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
    g_hint = "";
    g_on_option = false;
    g_hidden_focus = false;
    bool off_rows = rows_only && !g_confirming && !ImGui::IsWindowFocused();
    if (g_focus_first || off_rows) ImGui::SetKeyboardFocusHere();
    g_focus_first = false;
}

void EndRows() {
    // past the last row is the first; the keyboard reaches the tabs and the footer there instead
    ImGui::NavMoveRequestTryWrapping(ImGui::GetCurrentWindow(), ImGuiNavMoveFlags_LoopY);
    ShowTopHeading();
    ImGui::EndChild();
    ImGui::Separator();
}

void DrawSettings() {
    // a controller has its own buttons for the tabs and the footer
    bool rows_only = g_controller;
    DrawShoulders();
    DrawTitle("SETTINGS");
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
    DrawConfirm({std::string("Reset ") + PageTitle(g_page) + " to default?", RestorePage, false});
}

// Achievements

std::atomic<bool> g_achievements{false};  // shown in place of the settings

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
    std::string name = hidden ? "SECRET ACHIEVEMENT" : a.name;
    std::string about = hidden ? "Unlock it to see what it is." : earned;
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
    ImGui::TextColored(g_colors.heading, "%zu OF %zu UNLOCKED", unlocked, list.size());
    ImGui::Separator();
    return unlocked;
}

// Back and Reset on the right
void DrawListButtons(bool any_unlocked) {
    float width = ImGui::GetFontSize() * 8;
    float both = width * 2 + ImGui::GetStyle().ItemSpacing.x;
    bool asking = g_confirming;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - both);
    bool back = FooterButton("Back", "B", width);
    if (back || (Pressed(input::kB) && !asking)) Toggle();
    ImGui::SameLine();
    ImGui::BeginDisabled(!any_unlocked);
    bool reset = FooterButton("Reset", "X", width);
    ImGui::EndDisabled();
    if (reset || (Pressed(input::kX) && any_unlocked)) g_confirming = true;
}

void DrawAchievements() {
    static std::vector<xam::Achievement> list;
    if (g_focus_first) list = xam::Achievements(BootLanguage());  // just opened or reset
    bool rows_only = g_controller;
    DrawTitle("ACHIEVEMENTS");
    size_t unlocked = DrawTotals(list);
    BeginRows(rows_only);
    DrawGroup("UNLOCKED", list, true);
    DrawGroup("LOCKED", list, false);
    EndRows();
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, rows_only);
    DrawListButtons(unlocked > 0);
    ImGui::PopItemFlag();
    DrawConfirm({"Lock all achievements again? This can't be undone.", LockAll, true});
}

// The achievement popup

constexpr float kPopupSeconds = 7.0f;
constexpr float kPopupFade = 0.5f;
std::deque<uint16_t> g_unlocked;  // ids waiting for the popup
xam::Achievement g_popup;
float g_popup_age = kPopupSeconds;

// false when there is none to show
bool StepPopup() {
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
    g_popup_age = 0;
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
    draw.AddText(font, small, ImVec2(x, y), heading, "ACHIEVEMENT UNLOCKED");
    draw.AddText(font, small, ImVec2(x + wrap - measure(small, score).x, y), heading, score.c_str());
    draw.AddText(font, em, ImVec2(x, y + small), text, g_popup.name.c_str());
    draw.AddText(font, about, ImVec2(x, y + small + em), text, g_popup.description.c_str(), nullptr, wrap);
    ImGui::PopStyleVar();
}

void DrawPanel() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    float em = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(em * 50, em * 32), ImGuiCond_Always);
    int colors = PushColors();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 1.6f, em * 1.2f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar;
    bool achievements = g_achievements;
    if (ImGui::Begin(achievements ? "##achievements" : "##settings", nullptr, kFlags)) {
        if (achievements) DrawAchievements();
        else DrawSettings();
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(colors);
}

}  // namespace

void SetColors(const Colors& colors) { g_colors = colors; }

const Colors& GetColors() { return g_colors; }

void AddTab(const Tab& tab) { g_tabs.push_back(tab); }

void AddRows(const Rows& rows) { g_game_rows.push_back(rows); }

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

void RowLabel(const RowBox& box, const char* label) {
    ImGui::SetCursorPos(ImVec2(box.row_x + ImGui::GetStyle().ItemInnerSpacing.x, box.row_y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
}

void EndRow(const RowBox& box) {
    ImGui::SetCursorPos(ImVec2(box.row_x, box.row_y));
    ImGui::Dummy(ImVec2(box.row_w, box.row_h));
}

bool ItemFocused() {
    // the arrow keys start from the row under the mouse, its own arrows included
    bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
    if (hovered && !g_show_focus) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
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
    ImGui::TextUnformatted(title);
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
    if (int clicked = ValueBlock(box, value, text, focused)) step = clicked;
    ImGui::PopID();
    EndRow(box);
    return step;
}

bool ButtonRow(const char* label) {
    RowBox box = MeasureRow();
    ImGui::PushID(label);
    bool picked = ImGui::Selectable("##row", false, ImGuiSelectableFlags_None, ImVec2(box.row_w, box.row_h));
    const ImVec4& text = TextOn(Lit());
    FillFocused();
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    RowLabel(box, label);
    ImGui::PopStyleColor();
    ImGui::PopID();
    EndRow(box);
    return picked;
}

bool IsOpen() { return g_open.load(std::memory_order_relaxed); }

void Toggle() {
    if (!IsOpen()) {
        g_focus_first = true;
        g_show_focus = g_controller.load();
    }
    g_open.store(!IsOpen(), std::memory_order_relaxed);
    input::HoldKeystrokes(IsOpen());
    g_display_held = false;
    if (!IsOpen() && g_achievements.exchange(false)) xam::UiClosed();
}

bool ShowAchievements() {
    if (IsOpen()) return false;
    g_achievements = true;
    xam::UiOpened();
    Toggle();
    return true;
}

void Draw(double fps) {
    ImGuiIO& io = ImGui::GetIO();
    ReadController();
    io.KeyRepeatRate = 0.1f;  // held arrows step ten times a second, ImGui's twenty is too fast for settings
    // whole pixels, or the rows' rounding makes the list longer as it scrolls and its end is never reached
    io.FontGlobalScale = PanelTextPixels(io.DisplaySize.y) / ImGui::GetFont()->FontSize;
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;  // ReadController does it
    ImGui::GetStyle().Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.5f);
    UpdateCursor();
    if (IsOpen()) UpdateFocus();
    if (Get().fps_counter) DrawFpsCounter(fps);
    if (IsOpen()) DrawPanel();
    if (StepPopup()) DrawPopup();
}

// F10 is a system key, so Windows' menu key handling is kept away from it
bool Message(void*, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    NoteMouseKeyboard(msg, lp);
    if (msg == WM_SYSKEYUP && wp == VK_F10) {
        *result = 0;
        return true;
    }
    bool pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lp & (1 << 30));  // bit 30: a held key's repeat
    if (!pressed || (wp != VK_F10 && !(wp == VK_ESCAPE && IsOpen()))) return false;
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
}

}  // namespace app::panel
