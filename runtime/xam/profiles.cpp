// The player's profiles. Each has its own saves, title settings, achievements, leaderboards and XUIDs, as on the
// console
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <random>
#include <utility>

#include "app/app.h"
#include "core/log.h"
#include "xam/link.h"
#include "xam/xam.h"

namespace xam {

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kSignedOut = std::chrono::seconds(1);  // at least this long nobody is signed in during a switch
constexpr uint64_t kFirstXuid = 0xE000000000000001;   // offline, the next profile's is one more

std::mutex g_lock;
bool g_loaded = false;
std::vector<std::string> g_names;
size_t g_chosen = 0;       // kept for the next start
size_t g_current = 0;      // whose files and XUIDs the title gets, the chosen one's once a switch is done
uint64_t g_live_xuid = 0;  // the current one's, 0 until it is asked for
bool g_switching = false;
std::optional<Clock::time_point> g_heard;  // when the title heard the old profile sign out

std::string File() { return kernel::DataDir() + "/profiles.txt"; }

// the chosen one's number, then the names
void Save() {
    std::ofstream f(File());
    f << g_chosen + 1 << "\n";
    for (const std::string& name : g_names) f << name << "\n";
}

void Load() {
    if (std::exchange(g_loaded, true)) return;
    std::ifstream f(File());
    std::string line;
    std::getline(f, line);
    size_t number = std::strtoul(line.c_str(), nullptr, 10);
    while (std::getline(f, line) && !line.empty()) g_names.push_back(line.substr(0, kMaxGamertag));
    if (number && number <= g_names.size()) g_chosen = number - 1;
    g_current = g_chosen;
    // earlier builds had one, named in the settings
    const std::string& name = app::Get().gamertag;
    if (!g_names.empty() || name.empty()) return;
    g_names.push_back(name.substr(0, kMaxGamertag));
    Save();
}

// the first keeps its files where they were before there were more, the others have them beside their saves
std::string Dir() {
    Load();
    if (!g_current) return kernel::DataDir();
    char folder[40];
    std::snprintf(folder, sizeof(folder), "/hdd/Content/%016llX", (unsigned long long)(kFirstXuid + g_current));
    std::string dir = kernel::DataDir() + folder;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

// random, so no two players have the same one, and kept for the next time
uint64_t LiveXuid() {
    constexpr uint64_t kLiveAccount = 0x0009;  // the top 16 bits, a guest has more of them set
    std::lock_guard lock(g_lock);
    if (g_live_xuid) return g_live_xuid;
    std::string path = Dir() + "/xuid.bin";
    uint64_t id = 0;
    std::ifstream(path, std::ios::binary).read(reinterpret_cast<char*>(&id), sizeof(id));
    if (id >> 48 != kLiveAccount) {
        std::random_device windows;
        id = kLiveAccount << 48 | uint64_t(windows() & 0xFFFF) << 32 | windows();
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(&id), sizeof(id));
    }
    return g_live_xuid = id;
}

void SignInChosen() {
    {
        std::lock_guard lock(g_lock);
        g_current = g_chosen;
        g_live_xuid = 0;
        g_switching = false;
        LOGR("profile %zu signed in", g_current + 1);
    }
    UseAchievementsFile("");
    UseStatsFile("");
    ReloadTitleSettings();
    Notify(kNotifySigninChanged, kUserZero);
}

}  // namespace

std::vector<std::string> Profiles() {
    std::lock_guard lock(g_lock);
    Load();
    return g_names;
}

std::string ChosenProfile() {
    std::lock_guard lock(g_lock);
    Load();
    return g_names.empty() ? "" : g_names[g_chosen];
}

std::string Gamertag() {
    std::lock_guard lock(g_lock);
    Load();
    return g_names.empty() ? "Player" : g_names[g_current];
}

bool SignedIn(uint32_t user) {
    std::lock_guard lock(g_lock);
    Load();
    return user == 0 && !g_switching && (!app::kGame.sign_in || !g_names.empty());
}

// a title played with others turns their consoles' addresses into ones to send to
bool PlaysOnline() {
    constexpr uint16_t kXNetXnAddrToInAddr = 0x39;
    static const bool plays = [] {
        for (const xex::ImportLibrary& lib : kernel::LoadedImage().import_libraries) {
            if (kernel::LibraryFromName(lib.name.c_str()) != kernel::Library::Xam) continue;
            for (const xex::Import& im : lib.imports)
                if (im.ordinal == kXNetXnAddrToInAddr) return true;
        }
        return false;
    }();
    return plays;
}

bool OnLive() { return PlaysOnline() && link::On() && SignedIn(0); }

void LiveChanged() {
    if (!PlaysOnline()) return;
    Notify(kNotifySigninChanged, kUserZero);
    Notify(kNotifyLiveConnectionChanged, OnLive() ? kLiveConnected : kLiveDisconnected);
    ShareStats();
}

uint64_t OfflineXuid() {
    std::lock_guard lock(g_lock);
    Load();
    return kFirstXuid + g_current;
}

uint64_t Xuid() { return OnLive() ? LiveXuid() : OfflineXuid(); }

bool Ours(uint64_t xuid) { return xuid == OfflineXuid() || (PlaysOnline() && xuid == LiveXuid()); }

std::string ProfileDir() {
    std::lock_guard lock(g_lock);
    return Dir();
}

void SignIn(const std::string& name) {
    bool signed_in = SignedIn(0);
    {
        std::lock_guard lock(g_lock);
        size_t at = size_t(std::find(g_names.begin(), g_names.end(), name) - g_names.begin());
        bool known = at < g_names.size();
        if (known && at == g_chosen) return;
        if (!known) g_names.push_back(name);
        g_chosen = at;
        Save();
        if (g_switching) return;
        g_switching = signed_in;
        g_heard.reset();
    }
    // titles drop a profile's progress only when they hear it sign out
    if (!signed_in || !Notify(kNotifySigninChanged, 0)) SignInChosen();
}

void HeardSignIn() {
    std::lock_guard lock(g_lock);
    if (g_switching && !g_heard) g_heard = Clock::now();
}

void FinishSwitch() {
    {
        std::lock_guard lock(g_lock);
        if (!g_heard || Clock::now() - *g_heard < kSignedOut) return;
        g_heard.reset();
    }
    SignInChosen();
}

}  // namespace xam
