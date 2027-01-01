// The matches a title hosts, joins and searches for on Live. It runs them itself over its own sockets. From Live it
// wants each one's id, key and host address, who is in it, and the open ones the linked players host.
#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "core/log.h"
#include "xam/bytes.h"
#include "xam/link.h"
#include "xam/user_data.h"
#include "xam/xam.h"

namespace xam {

using namespace kernel;

namespace {

// what the messages set, and their arguments
constexpr uint32_t kMsgContext = 0xB0006;   // user, 64 bit XUID at 8, context, value
constexpr uint32_t kMsgProperty = 0xB0007;  // user, 64 bit XUID at 8, property, size, value
// the ones of a session, and their arguments after it
constexpr uint32_t kMsgCreate = 0xB0010;    // flags, public slots, private slots, user, XSESSION_INFO, nonce
constexpr uint32_t kMsgDelete = 0xB0011;
constexpr uint32_t kMsgJoin = 0xB0012;      // count, XUIDs or 0 for users here, the users, private slot flags
constexpr uint32_t kMsgLeave = 0xB0013;     // count, XUIDs or 0 for users here, the users
constexpr uint32_t kMsgStart = 0xB0014;
constexpr uint32_t kMsgEnd = 0xB0015;
constexpr uint32_t kMsgModify = 0xB0018;    // flags, public slots, private slots
constexpr uint32_t kMsgRegister = 0xB001A;  // flags, 64 bit nonce, 300, size, XSESSION_REGISTRATION_RESULTS
// query, user, most results, 16 bit property and context counts, properties, contexts, size, results
constexpr uint32_t kMsgSearch = 0xB0016;
constexpr uint32_t kMsgSearchFor = 0xB001C;  // and how many players join together

// XSESSION_CREATE flags
constexpr uint32_t kHost = 0x01;
constexpr uint32_t kMatchmaking = 0x08;
constexpr uint32_t kLive = 0x1E;  // presence, stats, matchmaking or arbitration, none of them on system link
constexpr uint32_t kNoLateJoin = 0x400;
// XSESSION_INFO: XNKID, XNADDR, XNKEY
constexpr uint32_t kInfoAddress = 0x08;
constexpr uint32_t kInfoKey = 0x2C;
// XSESSION_REGISTRATION_RESULTS: count, registrants; one is a 64 bit machine id, trust, player count, XUIDs
constexpr uint32_t kListHeader = 8;  // a count and where the list is, of search results too
constexpr uint32_t kRegistrantSize = 24;
// XSESSION_SEARCHRESULT: XSESSION_INFO, the slots, property and context counts, properties, contexts
constexpr uint32_t kResultSize = 0x5C;
constexpr uint32_t kResultSlots = 0x3C;
constexpr uint32_t kResultCounts = 0x4C;
constexpr uint32_t kResultLists = 0x54;
constexpr uint32_t kContextSize = 8;
constexpr uint32_t kHostName = 0x40008109;  // X_PROPERTY_GAMER_HOSTNAME, which Live fills in, never the host
// the SPA's lists: a count, then each context's id, string, highest and default value, each property's id, string, size
constexpr uint32_t kSpaContexts = 0x58435854;    // XCXT
constexpr uint32_t kSpaProperties = 0x58505250;  // XPRP
constexpr uint32_t kSpaCount = 12;
constexpr uint32_t kSpaContextSize = 16;
constexpr uint32_t kSpaPropertySize = 8;

struct Member {
    uint64_t xuid;
    bool reserved;  // in a private slot
};

struct Session {
    uint32_t flags = 0;
    uint32_t public_slots = 0;
    uint32_t private_slots = 0;
    std::array<uint8_t, 8> id{};
    std::array<uint8_t, 16> key{};
    std::vector<Member> players;
    bool started = false;
    uint32_t host = 0;  // the linked player's address, 0 when it is ours
};

// an open match as its host tells the others. Its contexts follow, then each property's id, size and value
struct Open {
    std::array<uint8_t, 8> id{};
    std::array<uint8_t, 16> key{};
    std::array<uint32_t, 4> slots{};  // open public, open private, filled public, filled private
    uint32_t contexts = 0;
    uint32_t properties = 0;
};

struct Match {
    Open open;
    std::array<uint8_t, kXnAddrSize> address{};
    std::map<uint32_t, uint32_t> contexts;
    std::map<uint32_t, Bytes> properties;
};

std::mutex g_lock;
std::map<uint32_t, Session> g_sessions;  // by the title's object
// what the title says about its match, and a search goes by
std::map<uint32_t, uint32_t> g_contexts;
std::map<uint32_t, Bytes> g_properties;

// Hosting

// whoever joins brings the host's id, key and nonce along
void Create(uint32_t args) {
    constexpr uint8_t kLiveId = 0x80;  // in the top four bits, 0 for system link
    uint32_t info = R32(args + 0x14);
    Session s;
    s.flags = R32(args + 4);
    s.public_slots = R32(args + 8);
    s.private_slots = R32(args + 12);
    bool host = s.flags & kHost;
    LOGR("session: %s, flags %X, %u public and %u private slots", host ? "hosting" : "joining", s.flags,
         s.public_slots, s.private_slots);
    if (host) {
        Random(info, 8);
        W8(info, uint8_t((R8(info) & 0x0F) | (s.flags & kLive ? kLiveId : 0)));
        OwnXnAddr(static_cast<uint8_t*>(HostPtr(info + kInfoAddress)));
        Random(info + kInfoKey, 16);
        Random(R32(args + 0x18), 8);
    } else {
        s.host = link::AddressOf(static_cast<const uint8_t*>(HostPtr(info + kInfoAddress)));
    }
    std::memcpy(s.id.data(), HostPtr(info), s.id.size());
    std::memcpy(s.key.data(), HostPtr(info + kInfoKey), s.key.size());
    g_sessions[R32(args)] = s;
}

// the host stays the host, whatever the new flags say
void Modify(uint32_t args) {
    auto it = g_sessions.find(R32(args));
    if (it == g_sessions.end()) return;
    Session& s = it->second;
    s.flags = R32(args + 4) | (s.flags & kHost);
    s.public_slots = R32(args + 8);
    s.private_slots = R32(args + 12);
    LOGR("session: changed, flags %X, %u public and %u private slots", s.flags, s.public_slots, s.private_slots);
}

void JoinOrLeave(uint32_t args, bool join) {
    std::vector<Member>& players = g_sessions[R32(args)].players;
    uint32_t xuids = R32(args + 8);
    uint32_t reserved = join ? R32(args + 16) : 0;
    for (uint32_t i = 0; i < R32(args + 4); i++) {
        uint64_t xuid = xuids ? R64(xuids + i * 8) : Xuid();
        std::erase_if(players, [&](const Member& m) { return m.xuid == xuid; });
        if (join) players.push_back({xuid, reserved && R32(reserved + i * 4)});
    }
    LOGR("session: players %zu", players.size());
}

// Ranked matches start with whoever is on this list. Each player's XUID stands in for the machine id.
void Register(uint32_t args) {
    const std::vector<Member>& players = g_sessions[R32(args)].players;
    uint32_t results = R32(args + 0x18);
    uint32_t room = (R32(args + 0x14) - kListHeader) / (kRegistrantSize + 8);
    uint32_t count = std::min(uint32_t(players.size()), room);
    uint32_t registrants = results + kListHeader;
    uint32_t xuids = registrants + count * kRegistrantSize;
    W32(results, count);
    W32(results + 4, registrants);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t registrant = registrants + i * kRegistrantSize;
        W64(registrant, players[i].xuid);
        W32(registrant + 8, 1);
        W32(registrant + 12, 1);
        W32(registrant + 16, xuids + i * 8);
        W64(xuids + i * 8, players[i].xuid);
    }
    LOGR("session: players on the ranked list %u", count);
}

void SetProperty(uint32_t args) {
    const auto* value = static_cast<const uint8_t*>(HostPtr(R32(args + 0x18)));
    g_properties[R32(args + 0x10)].assign(value, value + R32(args + 0x14));
}

// private slots fill up first with who they are kept for
std::array<uint32_t, 4> Slots(const Session& s) {
    auto reserved = std::count_if(s.players.begin(), s.players.end(), [](const Member& m) { return m.reserved; });
    uint32_t filled_private = std::min(uint32_t(reserved), s.private_slots);
    uint32_t filled_public = std::min(uint32_t(s.players.size()) - filled_private, s.public_slots);
    return {s.public_slots - filled_public, s.private_slots - filled_private, filled_public, filled_private};
}

// shows the linked players every match of ours they can join
void Share() {
    Bytes out;
    for (const auto& [object, s] : g_sessions) {
        Open open{s.id, s.key, Slots(s), uint32_t(g_contexts.size()), uint32_t(g_properties.size())};
        bool listed = (s.flags & kHost) && (s.flags & kMatchmaking);
        bool closed = !open.slots[0] || (s.started && (s.flags & kNoLateJoin));
        if (!listed || closed) continue;
        Put(out, open);
        for (const auto& context : g_contexts) {
            Put(out, context.first);
            Put(out, context.second);
        }
        for (const auto& [id, value] : g_properties) {
            Put(out, id);
            Put(out, uint32_t(value.size()));
            out.insert(out.end(), value.begin(), value.end());
        }
    }
    link::Share(out);
}

// Searching

Bytes HostName(const std::string& gamertag) {
    Bytes name;
    for (char c : gamertag) name.insert(name.end(), {0, uint8_t(c)});
    name.insert(name.end(), {0, 0});
    return name;
}

// by id: the highest value of each context the title has, and the size of each property
struct Declared {
    std::map<uint32_t, uint32_t> contexts;
    std::map<uint32_t, uint32_t> properties;
};

Declared ReadDeclared() {
    Declared out;
    std::span<const uint8_t> part = SpaPart(kSpaContexts);
    for (size_t at = kSpaCount + 4; at + kSpaContextSize <= part.size(); at += kSpaContextSize)
        out.contexts[Be32(&part[at])] = Be32(&part[at + 8]);
    part = SpaPart(kSpaProperties);
    for (size_t at = kSpaCount + 2; at + kSpaPropertySize <= part.size(); at += kSpaPropertySize)
        out.properties[Be32(&part[at])] = Be16(&part[at + 6]);
    return out;
}

// a host can send any map number or a text of any length, and titles look them up and copy them unchecked
void Check(Match& m) {
    static const Declared declared = ReadDeclared();
    auto fits = [](const std::map<uint32_t, uint32_t>& most, uint32_t id, uint32_t value) {
        auto it = most.find(id);
        return it != most.end() && value <= it->second;
    };
    std::erase_if(m.contexts, [&](const auto& c) { return !fits(declared.contexts, c.first, c.second); });
    std::erase_if(m.properties,
                  [&](const auto& p) { return !fits(declared.properties, p.first, uint32_t(p.second.size())); });
}

std::vector<Match> Matches() {
    std::vector<Match> out;
    for (const auto& [address, name, shown] : link::Matches()) {
        Reader reader(shown);
        while (reader.More()) {
            Match m;
            m.open = reader.Get<Open>();
            for (uint32_t i = 0; i < m.open.contexts && reader.Ok(); i++) {
                uint32_t id = reader.Get<uint32_t>();
                m.contexts[id] = reader.Get<uint32_t>();
            }
            for (uint32_t i = 0; i < m.open.properties && reader.Ok(); i++) {
                uint32_t id = reader.Get<uint32_t>();
                m.properties[id] = reader.Take(reader.Get<uint32_t>());
            }
            Check(m);
            m.properties[kHostName] = HostName(name);
            if (reader.Ok() && link::XnAddrOf(address, m.address.data())) out.push_back(std::move(m));
        }
    }
    return out;
}

bool Pointed(uint32_t property) {
    return TypeOfProperty(property) == kUnicode || TypeOfProperty(property) == kBinary;
}

Bytes ReadValue(uint32_t property, uint32_t data) {
    uint8_t type = TypeOfProperty(property);
    uint32_t value = data + kDataValue;
    uint32_t size = type == kInt32 || type == kFloat ? 4 : 8;
    if (Pointed(property)) {
        size = R32(value);
        value = R32(value + 4);
    }
    const auto* bytes = static_cast<const uint8_t*>(HostPtr(value));
    return Bytes(bytes, bytes + size);
}

// everything the title asks for is the same. A query that compares another way says so only in the title's XLAST file
bool Wanted(uint32_t args, const Match& m) {
    for (uint32_t i = 0; i < R16(args + 0xE); i++) {
        uint32_t context = R32(args + 0x14) + i * kContextSize;
        auto it = m.contexts.find(R32(context));
        if (it == m.contexts.end() || it->second != R32(context + 4)) return false;
    }
    for (uint32_t i = 0; i < R16(args + 0xC); i++) {
        uint32_t property = R32(args + 0x10) + i * kPropertySize;
        auto it = m.properties.find(R32(property));
        if (it == m.properties.end() || it->second != ReadValue(R32(property), property + kPropertyData)) return false;
    }
    return true;
}

void PutValue(Space& space, uint32_t property, uint32_t data, const Bytes& value) {
    W8(data + kDataType, TypeOfProperty(property));
    if (!Pointed(property)) {
        std::memcpy(HostPtr(data + kDataValue), value.data(), std::min<size_t>(value.size(), 8));
        return;
    }
    uint32_t at = space.Take(uint32_t(value.size()) + 2);  // with a zero after it, as the host may have left it out
    if (!at) return;
    std::memcpy(HostPtr(at), value.data(), value.size());
    W32(data + kDataValue, uint32_t(value.size()));
    W32(data + kDataValue + 4, at);
}

void PutMatch(Space& space, uint32_t result, const Match& m) {
    std::memcpy(HostPtr(result), m.open.id.data(), m.open.id.size());
    std::memcpy(HostPtr(result + kInfoAddress), m.address.data(), m.address.size());
    std::memcpy(HostPtr(result + kInfoKey), m.open.key.data(), m.open.key.size());
    for (uint32_t i = 0; i < 4; i++) W32(result + kResultSlots + i * 4, m.open.slots[i]);
    uint32_t property = space.Take(uint32_t(m.properties.size()) * kPropertySize);
    uint32_t context = space.Take(uint32_t(m.contexts.size()) * kContextSize);
    if (!property || !context) return;
    W32(result + kResultCounts, uint32_t(m.properties.size()));
    W32(result + kResultCounts + 4, uint32_t(m.contexts.size()));
    W32(result + kResultLists, property);
    W32(result + kResultLists + 4, context);
    for (const auto& [id, value] : m.properties) {
        W32(property, id);
        PutValue(space, id, property + kPropertyData, value);
        property += kPropertySize;
    }
    for (const auto& [id, value] : m.contexts) {
        W32(context, id);
        W32(context + 4, value);
        context += kContextSize;
    }
}

void Search(uint32_t args, uint32_t players) {
    std::vector<Match> found = Matches();
    size_t open = found.size();
    std::erase_if(found, [&](const Match& m) { return m.open.slots[0] < players || !Wanted(args, m); });
    if (found.size() > R32(args + 8)) found.resize(R32(args + 8));
    static size_t told = ~size_t(0);  // quick match asks again and again until there is one
    if (std::exchange(told, found.size()) != found.size())
        LOGR("session: search found %zu of %zu open matches", found.size(), open);
    uint32_t results = R32(args + 0x1C);
    Space space{results, results + R32(args + 0x18)};
    uint32_t header = space.Take(kListHeader);
    uint32_t result = space.Take(uint32_t(found.size()) * kResultSize);
    if (!header || !result) return;
    W32(header, uint32_t(found.size()));
    W32(header + 4, result);
    for (const Match& m : found) {
        PutMatch(space, result, m);
        result += kResultSize;
    }
}

}  // namespace

bool SessionMessage(uint32_t message, uint32_t args) {
    std::lock_guard lock(g_lock);
    switch (message) {
        case kMsgContext: if (R32(args) == 0) g_contexts[R32(args + 0x10)] = R32(args + 0x14); break;
        case kMsgProperty: if (R32(args) == 0) SetProperty(args); break;
        case kMsgCreate: Create(args); break;
        case kMsgDelete: g_sessions.erase(R32(args)); break;
        case kMsgModify: Modify(args); break;
        case kMsgJoin: JoinOrLeave(args, true); break;
        case kMsgLeave: JoinOrLeave(args, false); break;
        case kMsgStart:
        case kMsgEnd:
            g_sessions[R32(args)].started = message == kMsgStart;
            if (message == kMsgStart) MatchStarted();
            LOGR("session: match %s", message == kMsgStart ? "started" : "over");
            break;
        case kMsgRegister: Register(args); return true;
        case kMsgSearch: Search(args, 1); return true;
        case kMsgSearchFor: Search(args, R32(args + 0x20)); return true;
        default: return false;
    }
    Share();
    return true;
}

bool HostsMatch(uint32_t object) {
    std::lock_guard lock(g_lock);
    auto it = g_sessions.find(object);
    return it != g_sessions.end() && (it->second.flags & kHost);
}

bool HostedBy(uint32_t address) {
    std::lock_guard lock(g_lock);
    return std::any_of(g_sessions.begin(), g_sessions.end(), [&](const auto& s) { return s.second.host == address; });
}

}  // namespace xam
