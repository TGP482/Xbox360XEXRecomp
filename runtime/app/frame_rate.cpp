// MAX FRAME RATE, and whether a game may run above the rate it asks Direct3D for. A game that times its frames holds
// the last one's length somewhere: frames are made longer, then shorter, and the numbers in guest memory that follow
// each step are kept. With one left the cap is the player's, without one the game keeps its own rate.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"

namespace app {

namespace {

using Clock = std::chrono::steady_clock;

struct Range {
    double low = 0;
    double high = 0;
    double Middle() const { return (low + high) / 2; }
};

constexpr size_t kJudged = 6;      // frames a step is judged by
constexpr uint32_t kSettle = 12;   // frames before them, for engines that work some frames ahead
constexpr double kSlack = 0.08;    // of a frame, well under the gap between two steps
constexpr double kSteady = 1.2;    // longest over shortest of the judged frames
constexpr double kShorter = 0.9;   // of the game's own frame, else something else holds the rate
constexpr auto kStepLimit = std::chrono::seconds(5);
// frame lengths tried, the longer ones first as they are safe for any game
constexpr double kSteps[] = {1.25, 1, 1.5, 0.8, 0.4};
constexpr uint32_t kTries[] = {60, 300, 900, 1800, 3600, 7200};  // Swaps a try starts at, intros may run another loop

std::atomic<uint32_t> g_title_rate{0};  // what the title asks Direct3D for, 0 when not known
std::atomic<bool> g_free{false};
std::atomic<double> g_step{0};  // the frame length a try holds, seconds, 0 for none
std::mutex g_frames_lock;
std::array<double, kJudged> g_frames{};
uint32_t g_swaps = 0;

// the game window's monitor's refresh rate, read again each second (a mode change, a move to another monitor); 0
// when unreadable
uint32_t RefreshRate() {
    static uint32_t rate = 0;
    static ULONGLONG next = 0;
    if (ULONGLONG now = GetTickCount64(); now >= next) {
        next = now + 1000;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        HMONITOR monitor = MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY);
        rate = GetMonitorInfoW(monitor, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
                       mode.dmDisplayFrequency > 1
                   ? mode.dmDisplayFrequency
                   : 0;
    }
    return rate;
}

uint32_t Swaps() {
    std::lock_guard lock(g_frames_lock);
    return g_swaps;
}

// the last frames' lengths once they are steady, false when they do not get there
bool MeasureFrames(Range& frames) {
    uint32_t ready = Swaps() + kSettle + kJudged;
    auto limit = Clock::now() + kStepLimit;
    while (Clock::now() < limit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        std::lock_guard lock(g_frames_lock);
        if (g_swaps < ready) continue;
        auto [low, high] = std::minmax_element(g_frames.begin(), g_frames.end());
        frames = {*low, *high};
        if (frames.high < frames.low * kSteady) return true;
    }
    return false;
}

// a float of seconds or milliseconds inside the range; positive floats sort as their bits do
class Match {
public:
    explicit Match(Range frames)
        : seconds_(Bits(frames.low * (1 - kSlack))),
          seconds_span_(Bits(frames.high * (1 + kSlack)) - seconds_),
          millis_(Bits(frames.low * 1000 * (1 - kSlack))),
          millis_span_(Bits(frames.high * 1000 * (1 + kSlack)) - millis_) {}

    bool operator()(uint32_t va) const {
        uint32_t value = kernel::R32(va);
        return value - seconds_ <= seconds_span_ || value - millis_ <= millis_span_;
    }

private:
    static uint32_t Bits(double value) { return std::bit_cast<uint32_t>(float(value)); }
    uint32_t seconds_;
    uint32_t seconds_span_;
    uint32_t millis_;
    uint32_t millis_span_;
};

std::vector<uint32_t> FindAll(const Match& match) {
    std::vector<uint32_t> found;
    mem::EachCommitted([&](uint32_t va, uint32_t size) {
        for (uint32_t at = 0; at < size; at += 4) {
            if (match(va + at)) found.push_back(va + at);
        }
    });
    return found;
}

// clocks in address order, as FindAll leaves them; one whose memory is gone is dropped
void KeepMatching(std::vector<uint32_t>& clocks, const Match& match) {
    std::vector<uint32_t> kept;
    auto next = clocks.begin();
    mem::EachCommitted([&](uint32_t va, uint32_t size) {
        next = std::lower_bound(next, clocks.end(), va);
        for (; next != clocks.end() && *next - va < size; ++next) {
            if (match(*next)) kept.push_back(*next);
        }
    });
    clocks = std::move(kept);
}

// null when the game's clock followed every step, else what stopped it
const char* TrySteps(std::vector<uint32_t>& clocks, Range& frames) {
    Range own;
    if (!MeasureFrames(own)) return "its frames are not steady";
    for (double step : kSteps) {
        double length = own.Middle() * step;
        g_step = length;
        if (!MeasureFrames(frames)) return "its frames are not steady";
        if (step < 1 && frames.high > own.Middle() * kShorter) return "something else holds its frames";
        if (step >= 1 && std::abs(frames.Middle() / length - 1) > kSlack) return "its frames do not take a length";
        Match match(frames);
        if (step == kSteps[0]) clocks = FindAll(match);
        else KeepMatching(clocks, match);
        if (clocks.empty()) return "nothing in it follows their length";
    }
    return nullptr;
}

// a thread of its own, from the first Swap on
void Probe() {
    for (uint32_t swaps : kTries) {
        while (Swaps() < swaps) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::vector<uint32_t> clocks;
        Range frames;
        const char* stopped = TrySteps(clocks, frames);
        g_step = 0;
        if (!stopped) {
            g_free = true;
            LOGR("Frame rate: unlocked, %zu clocks from %08X follow the frames down to %.1f ms", clocks.size(),
                 clocks[0], frames.Middle() * 1000);
            return;
        }
        LOGR("Frame rate: the game keeps its own, %s", stopped);
    }
}

// at the end of each paced Swap
void NoteFrame() {
    if (kGame.title_frame_rate || g_free) return;
    static Clock::time_point last = Clock::now();
    std::lock_guard lock(g_frames_lock);
    auto now = Clock::now();
    g_frames[g_swaps % kJudged] = std::chrono::duration<double>(now - last).count();
    last = now;
    if (!g_swaps++) std::thread(Probe).detach();
}

}  // namespace

bool FrameRateLocked() { return kGame.title_frame_rate.value_or(g_title_rate && !g_free); }

uint32_t FpsCap() {
    uint32_t cap = Get().fps_cap;
    if (g_title_rate && (FrameRateLocked() || cap == kFpsCapTitle)) return g_title_rate;
    return cap == kFpsCapTitle ? kFpsCapRefresh : cap;
}

void Pace(uint32_t title_rate) {
    static Clock::time_point next = Clock::now();
    g_title_rate = title_rate;
    uint32_t cap = FpsCap();
    if (cap == kFpsCapRefresh) cap = RefreshRate();
    std::chrono::nanoseconds period(cap ? 1000000000ull / cap : 0);
    if (double step = g_step) period = std::chrono::nanoseconds(int64_t(step * 1e9));
    auto now = Clock::now();
    next += period;
    if (next < now - period) next = now;
    while (Clock::now() + std::chrono::milliseconds(2) < next) Sleep(1);
    while (Clock::now() < next) std::this_thread::yield();
    if (title_rate) NoteFrame();
}

}  // namespace app
