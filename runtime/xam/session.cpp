// The matches a title makes or joins with XSessionCreate. It runs them itself over its own sockets. From Live it wants
// each one's id, key and host address, and who is in it.
#include <algorithm>
#include <map>
#include <mutex>
#include <vector>

#include "core/log.h"
#include "xam/link.h"
#include "xam/xam.h"

namespace xam {

using namespace kernel;

namespace {

// the messages, and their arguments after the session
constexpr uint32_t kMsgCreate = 0xB0010;    // flags, public slots, private slots, user, XSESSION_INFO, nonce
constexpr uint32_t kMsgDelete = 0xB0011;
constexpr uint32_t kMsgJoin = 0xB0012;      // count, XUIDs or 0 for users here, the users, private slot flags
constexpr uint32_t kMsgLeave = 0xB0013;     // count, XUIDs or 0 for users here, the users
constexpr uint32_t kMsgStart = 0xB0014;
constexpr uint32_t kMsgEnd = 0xB0015;
constexpr uint32_t kMsgRegister = 0xB001A;  // flags, 64 bit nonce, 300, size, XSESSION_REGISTRATION_RESULTS

// XSESSION_CREATE flags
constexpr uint32_t kHost = 0x01;
constexpr uint32_t kLive = 0x1E;  // presence, stats, matchmaking or arbitration, none of them on system link
// XSESSION_INFO: XNKID, XNADDR, XNKEY
constexpr uint32_t kInfoAddress = 0x08;
constexpr uint32_t kInfoKey = 0x2C;
// XSESSION_REGISTRATION_RESULTS: count, registrants; one is a 64 bit machine id, trust, player count, XUIDs
constexpr uint32_t kResultsSize = 8;
constexpr uint32_t kRegistrantSize = 24;

std::mutex g_lock;
std::map<uint32_t, std::vector<uint64_t>> g_players;  // the XUIDs in each session

// whoever joins brings the host's id, key and nonce along
void Create(uint32_t args) {
    constexpr uint8_t kLiveId = 0x80;  // in the top four bits, 0 for system link
    uint32_t flags = R32(args + 4);
    uint32_t info = R32(args + 0x14);
    bool host = flags & kHost;
    g_players[R32(args)].clear();
    LOGR("session: %s, flags %X, %u public and %u private slots", host ? "hosting" : "joining", flags, R32(args + 8),
         R32(args + 12));
    if (!host) return;
    Random(info, 8);
    W8(info, uint8_t((R8(info) & 0x0F) | (flags & kLive ? kLiveId : 0)));
    OwnXnAddr(static_cast<uint8_t*>(HostPtr(info + kInfoAddress)));
    Random(info + kInfoKey, 16);
    Random(R32(args + 0x18), 8);
}

// the players a join or leave is about
std::vector<uint64_t> Named(uint32_t args) {
    std::vector<uint64_t> named(R32(args + 4), Xuid());
    uint32_t xuids = R32(args + 8);
    for (uint32_t i = 0; xuids && i < named.size(); i++) named[i] = R64(xuids + i * 8);
    return named;
}

void JoinOrLeave(uint32_t args, bool join) {
    std::vector<uint64_t>& players = g_players[R32(args)];
    for (uint64_t xuid : Named(args)) {
        std::erase(players, xuid);
        if (join) players.push_back(xuid);
    }
    LOGR("session: players %zu", players.size());
}

// Ranked matches start with whoever is on this list. Each player's XUID stands in for the machine id.
void Register(uint32_t args) {
    const std::vector<uint64_t>& players = g_players[R32(args)];
    uint32_t results = R32(args + 0x18);
    uint32_t room = (R32(args + 0x14) - kResultsSize) / (kRegistrantSize + 8);
    uint32_t count = std::min(uint32_t(players.size()), room);
    uint32_t registrants = results + kResultsSize;
    uint32_t xuids = registrants + count * kRegistrantSize;
    W32(results, count);
    W32(results + 4, registrants);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t registrant = registrants + i * kRegistrantSize;
        W64(registrant, players[i]);
        W32(registrant + 8, 1);
        W32(registrant + 12, 1);
        W32(registrant + 16, xuids + i * 8);
        W64(xuids + i * 8, players[i]);
    }
    LOGR("session: players on the ranked list %u", count);
}

}  // namespace

bool SessionMessage(uint32_t message, uint32_t args) {
    std::lock_guard lock(g_lock);
    switch (message) {
        case kMsgCreate: Create(args); return true;
        case kMsgDelete: g_players.erase(R32(args)); return true;
        case kMsgJoin: JoinOrLeave(args, true); return true;
        case kMsgLeave: JoinOrLeave(args, false); return true;
        case kMsgStart: LOGR("session: match started"); return true;
        case kMsgEnd: LOGR("session: match over"); return true;
        case kMsgRegister: Register(args); return true;
        default: return false;
    }
}

}  // namespace xam
