#include "xam/xam.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <thread>

#include "app/app.h"

namespace xam {

using namespace kernel;

namespace {

// XOVERLAPPED: InternalLow, InternalHigh, InternalContext, hEvent, CompletionRoutine, CompletionContext, ExtendedError
constexpr uint32_t kResult = 0x0;
constexpr uint32_t kLength = 0x4;
constexpr uint32_t kEvent = 0xC;
constexpr uint32_t kRoutine = 0x10;
constexpr uint32_t kRoutineContext = 0x14;
constexpr uint32_t kExtendedError = 0x18;

}  // namespace

uint32_t Complete(uint32_t overlapped, uint32_t result, uint32_t length) {
    return Complete(overlapped, result, length, result);
}

namespace {

void Finish(Thread* thread, uint32_t overlapped, uint32_t result, uint32_t length, uint32_t extended_error) {
    W32(overlapped + kLength, length);
    W32(overlapped + kExtendedError, extended_error);
    AtomicStore32(overlapped + kResult, result);  // last, another thread may poll it
    if (ObjectRef e = FromHandle(R32(overlapped + kEvent))) SetEvent(*e);
    if (uint32_t routine = R32(overlapped + kRoutine))
        QueueApc(*thread, routine, result, length, R32(overlapped + kRoutineContext));
}

}  // namespace

uint32_t Complete(uint32_t overlapped, uint32_t result, uint32_t length, uint32_t extended_error) {
    if (!overlapped) return result;
    Finish(Current(), overlapped, result, length, extended_error);
    return kErrorIoPending;
}

void AnswerPrompt(const Prompt& box, int button) {
    LOGR("message box: %s, answered with button %d", box.title.c_str(), button);
    uint32_t result = button == kNoButton ? kErrorCancelled : kErrorSuccess;
    if (button != kNoButton) W32(box.result, uint32_t(button));
    Finish(box.thread.get(), box.overlapped, result, 0, result);
}

void WriteText(const TextPrompt& ask, const std::wstring& text) {
    size_t length = std::min(text.size(), ask.most);
    for (size_t i = 0; i < length; i++) W16(ask.result + uint32_t(i) * 2, uint16_t(text[i]));
    W16(ask.result + uint32_t(length) * 2, 0);
}

void AnswerText(const TextPrompt& ask, const std::wstring* typed) {
    LOGR("keyboard: %s, %s", ask.title.c_str(), typed ? "answered" : "backed out");
    uint32_t result = typed ? kErrorSuccess : kErrorCancelled;
    if (typed) WriteText(ask, *typed);
    Finish(ask.thread.get(), ask.overlapped, result, 0, result);
}

uint32_t NewEnumerator(std::shared_ptr<Enumerator> e) { return NewHandle(std::move(e)); }

}  // namespace xam

namespace kernel {

using namespace xam;

// enumeration

// (handle, flags, buffer, buffer size, items out, overlapped)
XAM_EXPORT(0x250, XamEnumerate) {
    constexpr uint32_t kNoMoreFiles = 0x80070012;  // ERROR_NO_MORE_FILES as an HRESULT
    ObjectRef o = FromHandle(a[0]);
    auto* e = dynamic_cast<Enumerator*>(o.get());
    if (!e) return kInvalidHandle;
    uint32_t fit = e->item_size ? a[3] / e->item_size : 0;
    uint32_t count = uint32_t(std::min<size_t>({e->per_call, fit, e->items.size() - e->next}));
    for (uint32_t i = 0; i < count; i++) {
        const std::vector<uint8_t>& item = e->items[e->next++];
        std::memcpy(HostPtr(a[2] + i * e->item_size), item.data(), item.size());
    }
    if (a[4]) W32(a[4], count);
    if (!count) return Complete(a[5], kErrorNoMoreFiles, 0, kNoMoreFiles);
    return Complete(a[5], kErrorSuccess, count);
}

namespace {

constexpr uint32_t kPrivateHeader = 0x18;  // titles write their extra data past it

// an app's enumerator keeps a block in guest memory for the title's extra data
struct AppEnumerator : Enumerator {
    uint32_t block = 0;
    ~AppEnumerator() override {
        if (block) mem::FreeSystem(block);
    }
};

}  // namespace

// (user, app, open message, close message, extra size, item count, flags, handle out): an app's enumerator, empty
// but for the music player's playlists
XAM_EXPORT(0x24E, XamCreateEnumeratorHandle) {
    LOGR("XamCreateEnumeratorHandle app %08X message %08X", a[1], a[2]);
    auto e = std::make_shared<AppEnumerator>();
    e->item_size = std::max(a[4], 1u);
    e->block = mem::AllocSystem(kPrivateHeader + a[4]);
    if (!e->block) return kNoMemory;
    std::memset(HostPtr(e->block), 0, kPrivateHeader + a[4]);
    if (a[1] == kAppMusicPlayer) ListUserPlaylists(*e, a[5]);
    W32(a[7], NewEnumerator(e));
    return kErrorSuccess;
}

// (handle, block out): the block XamCreateEnumeratorHandle made
XAM_EXPORT(0x24F, XamGetPrivateEnumStructureFromHandle) {
    ObjectRef o = FromHandle(a[0]);
    auto* e = dynamic_cast<AppEnumerator*>(o.get());
    if (!e) return kInvalidHandle;
    W32(a[1], e->block);
    return kErrorSuccess;
}

// memory: small blocks from the system pool, large ones as their own virtual allocation

namespace {

constexpr uint32_t kSmallAlloc = 0x10000;

bool InSystemPool(uint32_t va) { return va >= mem::kSystemBase && va < mem::kSystemEnd; }

}  // namespace

// (flags, size, address out)
XAM_EXPORT(0x1EA, XamAlloc) {
    uint32_t size = std::max(a[1], 1u);
    uint32_t address = 0;
    if (size <= kSmallAlloc) {
        address = mem::AllocSystem(size, 16);
    } else {
        uint32_t region = size;
        if (mem::AllocateVirtual(address, region, mem::kMemCommit | mem::kMemReserve, 4)) address = 0;
    }
    W32(a[2], address);
    if (!address) return kNoMemory;
    return kErrorSuccess;
}

XAM_EXPORT(0x1EC, XamFree) {
    uint32_t va = a[0];
    if (InSystemPool(va)) {
        mem::FreeSystem(va);
        return kErrorSuccess;
    }
    uint32_t size = 0;
    mem::FreeVirtual(va, size, mem::kMemRelease);
    return kErrorSuccess;
}

// app messages: the music player's are answered by music.cpp; other system apps (Live) are not there, so each request
// ends at once with no data

namespace {

void ReportMessage(uint32_t app, uint32_t message) {
    static std::mutex lock;
    static std::set<uint64_t> seen;
    std::lock_guard<std::mutex> guard(lock);
    bool first = seen.insert(uint64_t(app) << 32 | message).second;
    if (first) LOGR("XMsg app %08X message %08X answered empty", app, message);
}

}  // namespace

// the invite app's accepted invite query (XInviteGetAcceptedInfo): none is ever accepted, which the console answers with
// a failure, else the title offers to join a session that is not there
constexpr uint32_t kMsgInviteAccepted = 0x58023;
constexpr uint32_t kHresultFail = 0x80004005;

// XUserMuteListQuery ({user, XUID}, muted out)
constexpr uint32_t kMsgMuteListQuery = 0x5800E;

// XFriendsCreateEnumerator (user, first, count, buffer size out, handle out): an empty list
constexpr uint32_t kMsgFriends = 0x58020;
constexpr uint32_t kFriendSize = 0xC4;  // XONLINE_FRIEND

// Live takes its arguments as a list of 16 bytes each, a pointer to the value in the last 4
uint32_t LiveArg(uint32_t list, uint32_t index) { return R32(list + index * 0x10 + 0xC); }

// XContentQueryVolumeDeviceType (type out): where the title runs from
constexpr uint32_t kMsgVolumeDeviceType = 0x22005;
constexpr uint32_t kHardDisk = 1;

XAM_EXPORT(0x1F4, XMsgInProcessCall) {
    if (a[1] == kMsgInviteAccepted) return kHresultFail;
    if (a[1] == kMsgMuteListQuery) {
        W32(a[3], 0);
        return kErrorSuccess;
    }
    if (a[1] == kMsgFriends) {
        auto friends = std::make_shared<Enumerator>();
        friends->item_size = kFriendSize;
        W32(LiveArg(a[3], 3), R32(LiveArg(a[3], 2)) * kFriendSize);
        W32(LiveArg(a[3], 4), NewEnumerator(friends));
        return kErrorSuccess;
    }
    uint32_t result = kErrorSuccess;
    if (MusicMessage(a[1], a[2], result)) return result;
    ReportMessage(a[0], a[1]);
    return kErrorSuccess;
}

// (app, message, overlapped, buffer, size)
XAM_EXPORT(0x1F7, XMsgStartIORequest) {
    uint32_t result = kErrorSuccess;
    if (StatsMessage(a[1], a[3], result)) return Complete(a[2], result);
    if (AchievementsMessage(a[1], a[3], result)) return Complete(a[2], result);
    if (SessionMessage(a[1], a[3])) return Complete(a[2], kErrorSuccess);
    if (MusicMessage(a[1], a[3], result)) return Complete(a[2], result);
    if (a[1] == kMsgVolumeDeviceType) {
        W32(R32(a[3]), kHardDisk);
        return Complete(a[2], kErrorSuccess);
    }
    ReportMessage(a[0], a[1]);
    if (a[3]) std::memset(HostPtr(a[3]), 0, a[4]);
    return Complete(a[2], kErrorSuccess);
}

XAM_EXPORT(0x1F8, XMsgCancelIORequest) { return kErrorSuccess; }

// (overlapped, result, extended error, length): a request the title's own code answers, on a task's thread
XAM_EXPORT(0x1F5, XMsgCompleteIORequest) {
    Complete(a[0], a[1], a[3], a[2]);
    RunApcs(*Current());  // the task ends before it would wait
    return kErrorSuccess;
}

// (overlapped, length out, wait)
XAM_EXPORT(0x1FB, XamGetOverlappedResult) {
    uint32_t overlapped = a[0];
    ObjectRef event = FromHandle(R32(overlapped + xam::kEvent));
    while (R32(overlapped + xam::kResult) == kErrorIoPending) {
        if (!a[2]) return kErrorIoIncomplete;
        if (event) Wait({event}, false, INT64_MAX, false);
        else std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (a[1]) W32(a[1], R32(overlapped + xam::kLength));
    return R32(overlapped + xam::kResult);
}

XAM_EXPORT(0x1FC, XMsgStartIORequestEx) {
    uint32_t result = kErrorSuccess;
    if (MusicMessage(a[1], a[3], result)) return Complete(a[2], result);
    ReportMessage(a[0], a[1]);
    if (a[3]) std::memset(HostPtr(a[3]), 0, a[4]);
    return Complete(a[2], kErrorSuccess);
}

// tasks: work the title hands the system, each on a thread of its own

// (routine, context, attributes, handle out)
XAM_EXPORT(0x1AF, XamTaskSchedule) {
    ThreadStart start;
    start.stack_size = LoadedImage().stack_size;
    start.start_routine = a[0];
    start.start_context = a[1];
    ThreadRef t = CreateThread(start);
    if (a[3]) W32(a[3], NewHandle(t));
    StartThread(t);
    return kErrorSuccess;
}

XAM_EXPORT(0x1B1, XamTaskCloseHandle) { return CloseHandle(a[0]) ? uint32_t(kErrorSuccess) : uint32_t(kInvalidHandle); }

// the system never asks a task to stop
XAM_EXPORT(0x1B3, XamTaskShouldExit) { return 0; }

// system

// (mode): when downloads may run beside the title, there are none
XAM_EXPORT(0x9C4, XamBackgroundDownloadSetMode) { return kErrorSuccess; }

XAM_EXPORT(0x497, XamIsNuiUIActive) { return 0; }

// (index, text, flags): the title's own entry in the guide, which nobody opens here
XAM_EXPORT(0x1D8, XamCustomSetAction) { return kErrorSuccess; }

// (user out, index out, XUID out): whether one was picked
XAM_EXPORT(0x1D9, XamCustomGetLastActionPress) { return 0; }

XAM_EXPORT(0x280, XamGetExecutionId) {
    constexpr uint32_t kExecutionInfo = 0x00040006;
    uint32_t info = XexHeaderField(kExecutionInfo);
    W32(a[0], info);
    return info ? kErrorSuccess : kErrorNotFound;
}

// 2.0.17559.0 as major, minor, build, qfe in 4, 4, 16, 8 bits
XAM_EXPORT(0x282, XamGetSystemVersion) { return 0x20449700; }

// (handle out, offset out) of the advertising cache file; none here, so the ad library stays idle
XAM_EXPORT(0xAE7, AdCacheOpen) { return kNoSuchFile; }

XAM_EXPORT(0x3CD, XGetLanguage) { return app::BootLanguage(); }
XAM_EXPORT(0x3CC, XGetGameRegion) { return 0xFF; }  // North America
XAM_EXPORT(0x5D7, XGetLocale) { return 36; }  // United States
XAM_EXPORT(0x3CB, XGetAVPack) { return 1; }  // component, high definition

// XVIDEO_MODE: width, height, interlaced, widescreen, high definition, refresh rate, standard
XAM_EXPORT(0x3D1, XGetVideoMode) {
    constexpr uint32_t kNtsc = 1;
    float refresh = 60.0f;
    uint32_t bits;
    std::memcpy(&bits, &refresh, 4);
    uint32_t m = a[0];
    W32(m, 1280);
    W32(m + 4, 720);
    W32(m + 8, 0);
    W32(m + 0xC, 1);
    W32(m + 0x10, 1);
    W32(m + 0x14, bits);
    W32(m + 0x18, kNtsc);
    return 0;
}

XAM_EXPORT(0x1A1, XamResetInactivity) { return kErrorSuccess; }

// (type, enabled): the screen saver, which here is the display turning off
XAM_EXPORT(0x1A0, XamEnableInactivityProcessing) {
    SetThreadExecutionState(a[1] ? ES_CONTINUOUS : ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
    return kErrorSuccess;
}

// the loader: launch data outlives a switch to another image of the game, as it outlives the console's reboot

namespace {

std::mutex g_launch_lock;
std::vector<uint8_t> g_launch_data;
bool g_launch_read = false;

std::filesystem::path LaunchFile() {
    std::string suffix = app::Instance() ? std::to_string(app::Instance()) : std::string();
    return app::ExeDir() / ("launch" + suffix + ".bin");
}

// what the previous image left, read once; caller holds g_launch_lock
std::vector<uint8_t>& LaunchData() {
    if (g_launch_read) return g_launch_data;
    g_launch_read = true;
    std::ifstream f(LaunchFile(), std::ios::binary);
    if (f) g_launch_data.assign(std::istreambuf_iterator<char>(f), {});
    f.close();
    std::error_code ec;
    std::filesystem::remove(LaunchFile(), ec);
    return g_launch_data;
}

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(uint8_t(c)));
    return s;
}

// the executable GameInfo::images names for an image path such as game:\level.xex, null when none
const char* ExeFor(const std::string& path) {
    std::string name = Lower(path.substr(path.find_last_of("\\/:") + 1));
    for (const auto& [xex, exe] : app::kGame.images) {
        if (Lower(xex) == name) return exe;
    }
    return nullptr;
}

}  // namespace

XAM_EXPORT(0x1A6, XamLoaderSetLaunchData) {
    std::lock_guard<std::mutex> lock(g_launch_lock);
    auto* p = static_cast<const uint8_t*>(HostPtr(a[0]));
    LaunchData().assign(p, p + a[1]);
    return kErrorSuccess;
}

XAM_EXPORT(0x1A7, XamLoaderGetLaunchDataSize) {
    std::lock_guard<std::mutex> lock(g_launch_lock);
    W32(a[0], uint32_t(LaunchData().size()));
    return LaunchData().empty() ? kErrorNotFound : kErrorSuccess;
}

XAM_EXPORT(0x1A8, XamLoaderGetLaunchData) {
    std::lock_guard<std::mutex> lock(g_launch_lock);
    if (LaunchData().empty()) return kErrorNotFound;
    std::memcpy(HostPtr(a[0]), LaunchData().data(), std::min<size_t>(a[1], LaunchData().size()));
    return kErrorSuccess;
}

// (path, flags): the image's own executable takes over with the launch data; without one this executable restarts
// to its first screen, and an empty path is the dashboard
XAM_EXPORT(0x1A4, XamLoaderLaunchTitle) {
    std::string path = a[0] ? ReadCString(a[0]) : std::string();
    if (path.empty()) {
        LOGR("XamLoaderLaunchTitle: the dashboard, exiting");
        Shutdown(0);
    }
    const char* exe = ExeFor(path);
    bool runs = ExecutableExists(exe);
    {
        std::lock_guard<std::mutex> lock(g_launch_lock);
        if (runs) {
            std::ofstream f(LaunchFile(), std::ios::binary);
            f.write(reinterpret_cast<const char*>(LaunchData().data()), std::streamsize(LaunchData().size()));
        } else {
            std::error_code ec;
            std::filesystem::remove(LaunchFile(), ec);
        }
    }
    if (runs) LOGR("XamLoaderLaunchTitle %s: %s takes over", path.c_str(), exe);
    else LOGE("XamLoaderLaunchTitle %s: no executable of this game runs it, restarting this one", path.c_str());
    Relaunch(exe);
}

XAM_EXPORT(0x1A9, XamLoaderTerminateTitle) { Shutdown(0); }

// system UI: what the host doesn't draw closes at once with its default answer

// (panes, flags): with a profile signed in already the title wants Live or another one, both on the same page
XAM_EXPORT(0x2BC, XamShowSigninUI) {
    bool signed_in = PlaysOnline() && app::g_dashboard && SignedIn(0);
    if (signed_in) app::g_dashboard();
    if (signed_in || !app::kGame.sign_in || !app::kGame.sign_in()) ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2BF, XamShowFriendsUI) {
    ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2C6, XamShowPlayerReviewUI) {
    ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2C7, XamShowMarketplaceUI) {
    ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2D5, XamShowGamerCardUIForXUID) {
    ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2C0, XamShowMessagesUI) {
    ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2CC, XamShowMessageComposeUI) {
    ShowUi();
    return kErrorSuccess;
}

// the game's own list where it has one, which tells the title when it closes
XAM_EXPORT(0x2C5, XamShowAchievementsUI) {
    if (!app::kGame.achievements || !app::kGame.achievements()) ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2C8, XamShowPlayersUI) {
    ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2CD, XamShowGameInviteUI) {
    ShowUi();
    return kErrorSuccess;
}

XAM_EXPORT(0x2CE, XamShowFriendRequestUI) {
    ShowUi();
    return kErrorSuccess;
}

// (user, content type, content flags, bytes requested, device out, overlapped): the hard disk
XAM_EXPORT(0x2CB, XamShowDeviceSelectorUI) {
    ShowUi();
    W32(a[4], kHardDisk);
    return Complete(a[5], kErrorSuccess);
}

namespace {

std::wstring ReadWide(uint32_t va) {
    std::wstring wide;
    for (uint32_t i = 0; va && i < 1024 && R16(va + i * 2); i++) wide += wchar_t(R16(va + i * 2));
    return wide;
}

// as UTF-8
std::string ReadWideText(uint32_t va) {
    std::wstring wide = ReadWide(va);
    if (wide.empty()) return "";
    int length = WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string text(size_t(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), text.data(), length, nullptr, nullptr);
    return text;
}

// (user, title, text, button count, buttons, focus button, flags, then these two)
Prompt ReadPrompt(const Args& a, uint32_t result, uint32_t overlapped) {
    Prompt box{.title = ReadWideText(a[1]), .text = ReadWideText(a[2])};
    for (uint32_t i = 0; i < a[3]; i++) box.buttons.push_back(ReadWideText(R32(a[4] + i * 4)));
    box.focus = a[5];
    box.result = result;
    box.overlapped = overlapped;
    box.thread = CurrentRef();
    LOGR("message box: %s: %s", box.title.c_str(), box.text.c_str());
    return box;
}

// until the player answers
void SetPending(uint32_t overlapped) {
    W32(overlapped + kResult, kErrorIoPending);
    if (ObjectRef e = FromHandle(R32(overlapped + kEvent))) ResetEvent(*e);
}

// answered with its first pick
uint32_t PickFocused(const Prompt& box) {
    ShowUi();
    if (!box.overlapped) {
        W32(box.result, box.focus);
        return kErrorSuccess;
    }
    AnswerPrompt(box, int(box.focus));
    return kErrorIoPending;
}

}  // namespace

// (.., result out, overlapped): denied while another screen is up, as on the console
XAM_EXPORT(0x2CA, XamShowMessageBoxUI) {
    Prompt box = ReadPrompt(a, a[7], a[8]);
    if (!app::kGame.message_box || !box.overlapped) return PickFocused(box);
    SetPending(box.overlapped);
    return app::kGame.message_box(box) ? kErrorIoPending : kErrorAccessDenied;
}

// (.., unknown, result out, overlapped): the library's own, some wait on it before the title draws a frame
XAM_EXPORT(0x2DC, XamShowMessageBoxUIEx) { return PickFocused(ReadPrompt(a, a[8], a[9])); }

// (user, flags, default text, title, description, result, result length, overlapped): denied while another screen is
// up. A game without the keyboard gets the default text back
XAM_EXPORT(0x2C1, XamShowKeyboardUI) {
    constexpr uint32_t kGamertagKeys = 0x4;
    constexpr uint32_t kSelectDefault = 0x20000000;
    if (!a[6]) return kErrorInvalidParameter;
    TextPrompt ask{.title = ReadWideText(a[3]), .text = ReadWideText(a[4]), .start = ReadWide(a[2])};
    ask.most = a[6] - 1;  // the last is the terminator
    ask.selected = a[1] & kSelectDefault;
    ask.ascii = a[1] & kGamertagKeys;
    ask.result = a[5];
    ask.overlapped = a[7];
    ask.thread = CurrentRef();
    LOGR("keyboard: %s: %s, %u letters, flags %X", ask.title.c_str(), ask.text.c_str(), a[6] - 1, a[1]);
    if (!app::kGame.type_text || !ask.overlapped) {
        ShowUi();
        WriteText(ask, ask.start);
        return Complete(ask.overlapped, kErrorSuccess);
    }
    SetPending(ask.overlapped);
    return app::kGame.type_text(ask) ? kErrorIoPending : kErrorAccessDenied;
}

// the console shows the error and the title ends
XAM_EXPORT(0x2D9, XamShowDirtyDiscErrorUI) {
    LOGE("the title reported a disc read error");
    Shutdown(1);
}

// sessions: session.cpp knows each by its object's address

XAM_EXPORT(0x316, XamSessionCreateHandle) {
    auto o = std::make_shared<Object>(ObjType::Other);
    Bind(o, mem::AllocSystem(16));
    W32(a[0], NewHandle(o));
    return kErrorSuccess;
}

// (handle, object out)
XAM_EXPORT(0x317, XamSessionRefObjByHandle) {
    ObjectRef o = FromHandle(a[0]);
    if (!o) return kInvalidHandle;
    W32(a[1], o->guest);
    return kErrorSuccess;
}

}  // namespace kernel
