#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "kernel/exports.h"
#include "xam/achievements.h"
#include "xam/system_ui.h"

// Shared by the XAM exports: Win32 results, overlapped completion, enumerators, the signed in user.
namespace xam {

enum : uint32_t {
    kErrorSuccess = 0,
    kErrorPathNotFound = 3,
    kErrorAccessDenied = 5,
    kErrorNoMoreFiles = 18,
    kErrorFileExists = 80,
    kErrorInvalidParameter = 87,
    kErrorInsufficientBuffer = 122,
    kErrorAlreadyExists = 183,
    kErrorIoIncomplete = 996,
    kErrorIoPending = 997,
    kErrorDeviceNotConnected = 1167,
    kErrorNotFound = 1168,
    kErrorCancelled = 1223,
    kErrorNoSuchUser = 1317,
    kErrorFunctionFailed = 1627,
    kErrorEmpty = 4306,
};

// XNotify ids of the system area
enum : uint32_t {
    kNotifyUi = 0x09,
    kNotifySigninChanged = 0x0A,
    kNotifyStorageDevicesChanged = 0x0B,
};
// and of the Live area
constexpr uint32_t kNotifyLiveConnectionChanged = 0x02000001;
constexpr uint32_t kLiveConnected = 0x001510F0;     // XONLINE_S_LOGON_CONNECTION_ESTABLISHED
constexpr uint32_t kLiveDisconnected = 0x001510F1;  // XONLINE_S_LOGON_DISCONNECTED

constexpr uint32_t kUserIndexNone = 0xFF;
constexpr uint32_t kUserZero = 1;  // its bit in a notification
// user 0 is; nobody until the player names a profile, in a game that asks for one, and while another takes over
bool SignedIn(uint32_t user);
bool PlaysOnline();    // the title has multiplayer
bool OnLive();         // on Live too: the title plays there and the link is on
void LiveChanged();    // the link went on or off
uint64_t Xuid();       // the one the title sees now, a Live account's or the offline profile's
uint64_t OfflineXuid();
bool Ours(uint64_t xuid);  // either
std::string ProfileDir();  // the host folder of the signed in profile's files
void ReloadTitleSettings();  // the profile's, on next use
// a switch to another profile (profiles.cpp), told when the title hears of a sign in change and when it polls
void HeardSignIn();
void FinishSwitch();

// XOVERLAPPED: the result is written, the event set and the completion routine queued, before the call returns
// ERROR_IO_PENDING; without one the result is the return value
uint32_t Complete(uint32_t overlapped, uint32_t result, uint32_t length = 0);
uint32_t Complete(uint32_t overlapped, uint32_t result, uint32_t length, uint32_t extended_error);

// XamEnumerate hands out fixed size items in order
struct Enumerator : kernel::Object {
    uint32_t item_size = 0;
    uint32_t per_call = 1;
    std::vector<std::vector<uint8_t>> items;
    size_t next = 0;
    Enumerator() : kernel::Object(kernel::ObjType::Other) {}
};
uint32_t NewEnumerator(std::shared_ptr<Enumerator> e);

// XN_SYS_UI shown, then gone once the title polled past it
void ShowUi();
bool Notify(uint32_t id, uint32_t param);  // false when the title has no listener for it

// system link sockets closed, before another executable takes over
void CloseSockets();
// the title sent to another machine in the last few seconds
bool InNetSession();

// a content type's packages kept in a host folder of the game's, for every user
void MountContent(uint32_t type, const std::string& host);
// downloadable content packages in dir installed on the hard disk as the console downloads them, where every
// profile lists them; one already installed is kept
void InstallContent(const std::string& dir);
// the title's licence from its arcade package in dir; the full version when there is none to ask
void ReadLicense(const std::string& dir);
bool TrialChoice();  // an arcade game the player has the full version of
bool InTrial();      // it started as the trial
// those of its new packages whose file name starts with prefix kept in another; both are listed and opened;
// set again, that prefix moves to the new host
void SplitContent(uint32_t type, const std::string& prefix, const std::string& host);

// the music player app's messages (XMP), false for any other message
constexpr uint32_t kAppMusicPlayer = 0xFA;
bool MusicMessage(uint32_t message, uint32_t block, uint32_t& result);
// the player's playlists for the music player's enumerator, as many a call as count
void ListUserPlaylists(Enumerator& e, uint32_t count);

std::span<const uint8_t> SpaPart(uint32_t letters);  // of the title's SPA, by its four letters. Empty when it has none

// the stats messages of XMsgStartIORequest, false for any other message
bool StatsMessage(uint32_t message, uint32_t args, uint32_t& result);
// the file the signed in player's stats are kept in, empty for stats.bin beside the profile; read on next use
void UseStatsFile(const std::string& path);
void ShareStats();    // with the linked players
void TakeStats(uint32_t address, const std::vector<uint8_t>& sent);  // from the linked player with this address
void MatchStarted();  // whoever writes our results first, the title or its host, writes them all

// the session messages of XMsgStartIORequest, false for any other message
bool SessionMessage(uint32_t message, uint32_t args);
bool HostsMatch(uint32_t object);  // the title does, by its session object
bool HostedBy(uint32_t address);   // a match we are in, by this linked player

// the XUserWriteAchievements message of XMsgStartIORequest, false for any other message
bool AchievementsMessage(uint32_t message, uint32_t args, uint32_t& result);

}  // namespace xam
