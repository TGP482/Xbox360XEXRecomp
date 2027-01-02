#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <thread>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "xam/bytes.h"
#include "xam/link.h"
#include "xam/xam.h"

namespace xam::link {

namespace {

using Clock = std::chrono::steady_clock;
using View = std::span<const uint8_t>;
using Id = std::array<uint8_t, 16>;
using Key = std::array<uint8_t, 32>;
using Point = std::array<uint8_t, 64>;  // a P-256 public key, x and y

constexpr uint16_t kPort = 30740;  // the first free one of kPorts, as two copies can run on a PC
constexpr int kPorts = 8;
constexpr size_t kMaxPlayers = 31;
constexpr size_t kMaxMet = 16;
constexpr size_t kMaxPast = 4096;
constexpr auto kBeat = std::chrono::seconds(1);
constexpr auto kGone = std::chrono::seconds(10);
constexpr auto kQuiet = std::chrono::seconds(3);  // with nothing straight from a player, go through another one
// players who look for a match at the same time and find none: long enough for a packet there and back, when one that
// stopped looking is forgotten, and when the others stop waiting for the one whose turn it is
constexpr auto kSettle = std::chrono::milliseconds(500);
constexpr auto kLookedLately = std::chrono::seconds(1);
constexpr auto kWaitedLong = std::chrono::seconds(5);
constexpr auto kPause = std::chrono::milliseconds(250);  // between a player's parcels, as each is written to disk
// strangers get this many wrong passwords between them, then nobody hears one until the time is up
constexpr size_t kMostGuesses = 16;
constexpr auto kGuessTime = std::chrono::minutes(10);
constexpr char kResume[] = "XEX_LINK";  // in the environment while the link is on, which a restarted title inherits

// a greeting: kHello, public key, and an HMAC only someone with the password can make
constexpr uint8_t kHello = 0xE1;
constexpr size_t kHelloBody = 1 + sizeof(Point);
constexpr size_t kHelloSize = kHelloBody + sizeof(Key);
// anything else: kSealed, the first bytes of the sender's id, a counter, then AES-256-GCM's text and tag
constexpr uint8_t kSealed = 0xE2;
constexpr size_t kMark = 4;
constexpr size_t kHeader = 1 + kMark + 8;
constexpr size_t kTag = 16;
// its text starts with one of these
enum Kind : uint8_t { kPing, kPong, kData, kBye, kOthers, kPassOn, kPassed, kMatches, kLooking, kPart, kTaken };
constexpr size_t kPingBody = 8 + kernel::kXnAddrSize;  // the sender's clock and XNADDR, then its name
constexpr size_t kDataBody = 4;                        // from and to, then the title's packet
constexpr size_t kOther = sizeof(Id) + 6;              // kOthers: id, address and port of each player we hear
// kPassOn: an id and a packet for that player, who gets the packet alone as kPassed
// kPart: this, then some of a parcel. kTaken: the number of one that is all there
struct PartHead {
    uint32_t number;
    uint16_t part;
    uint16_t parts;
};
constexpr size_t kPartSize = 1000;  // fits in a packet on any route
constexpr size_t kMaxParts = 256;

// Windows' crypto

// random when Windows fails, so nothing matches it
Key Hmac(const Key& key, std::initializer_list<View> parts) {
    Key out{};
    BCryptGenRandom(nullptr, out.data(), ULONG(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    BCRYPT_HASH_HANDLE hash = nullptr;
    BCryptCreateHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, &hash, nullptr, 0, PUCHAR(key.data()), ULONG(key.size()), 0);
    for (View part : parts) BCryptHashData(hash, PUCHAR(part.data()), ULONG(part.size()), 0);
    BCryptFinishHash(hash, out.data(), ULONG(out.size()), 0);
    BCryptDestroyHash(hash);
    return out;
}

// takes as long wherever they differ
bool Same(View a, View b) {
    uint8_t differ = a.size() != b.size();
    for (size_t i = 0; i < std::min(a.size(), b.size()); i++) differ |= a[i] ^ b[i];
    return !differ;
}

// one way between two players
class Cipher {
public:
    explicit Cipher(const Key& key) {
        BCryptGenerateSymmetricKey(BCRYPT_AES_GCM_ALG_HANDLE, &key_, nullptr, 0, PUCHAR(key.data()), ULONG(key.size()),
                                   0);
    }
    ~Cipher() { BCryptDestroyKey(key_); }
    Cipher(const Cipher&) = delete;

    // the counter in the header is the nonce, so it never comes twice
    bool Run(bool seal, const uint8_t* header, View in, uint8_t* out, uint8_t* tag) {
        uint8_t nonce[12] = {};
        std::memcpy(nonce, header + 1 + kMark, 8);
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO mode;
        BCRYPT_INIT_AUTH_MODE_INFO(mode);
        mode.pbNonce = nonce;
        mode.cbNonce = sizeof(nonce);
        mode.pbAuthData = PUCHAR(header);
        mode.cbAuthData = kHeader;
        mode.pbTag = tag;
        mode.cbTag = kTag;
        ULONG size = ULONG(in.size());
        ULONG done = 0;
        auto run = seal ? BCryptEncrypt : BCryptDecrypt;
        return run(key_, PUCHAR(in.data()), size, &mode, nullptr, 0, out, size, &done, 0) == 0 && done == size;
    }

private:
    BCRYPT_KEY_HANDLE key_ = nullptr;
};

// our half of every pair's key, new each time we connect
class KeyPair {
public:
    Point point{};

    KeyPair() {
        uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + sizeof(Point)];
        ULONG size = 0;
        ok_ = BCryptOpenAlgorithmProvider(&curve_, BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0) == 0 &&
              BCryptGenerateKeyPair(curve_, &key_, 256, 0) == 0 && BCryptFinalizeKeyPair(key_, 0) == 0 &&
              BCryptExportKey(key_, nullptr, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof(blob), &size, 0) == 0;
        if (ok_) std::memcpy(point.data(), blob + sizeof(BCRYPT_ECCKEY_BLOB), sizeof(Point));
    }
    ~KeyPair() {
        if (key_) BCryptDestroyKey(key_);
        if (curve_) BCryptCloseAlgorithmProvider(curve_, 0);
    }
    KeyPair(const KeyPair&) = delete;
    bool Ok() const { return ok_; }

    // what only we and the owner of theirs can work out; false when theirs is no point on the curve
    bool Agree(View theirs, Key& out) const {
        uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + sizeof(Point)];
        BCRYPT_ECCKEY_BLOB head{BCRYPT_ECDH_PUBLIC_P256_MAGIC, 32};
        std::memcpy(blob, &head, sizeof(head));
        std::memcpy(blob + sizeof(head), theirs.data(), sizeof(Point));
        BCRYPT_KEY_HANDLE key = nullptr;
        if (BCryptImportKeyPair(curve_, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, blob, sizeof(blob), 0)) return false;
        wchar_t sha[] = BCRYPT_SHA256_ALGORITHM;
        BCryptBuffer hash{sizeof(sha), KDF_HASH_ALGORITHM, sha};
        BCryptBufferDesc with{BCRYPTBUFFER_VERSION, 1, &hash};
        BCRYPT_SECRET_HANDLE secret = nullptr;
        ULONG size = 0;
        bool ok = BCryptSecretAgreement(key_, key, &secret, 0) == 0 &&
                  BCryptDeriveKey(secret, BCRYPT_KDF_HASH, &with, out.data(), ULONG(out.size()), &size, 0) == 0;
        if (secret) BCryptDestroySecret(secret);
        BCryptDestroyKey(key);
        return ok && size == out.size();
    }

private:
    BCRYPT_ALG_HANDLE curve_ = nullptr;
    BCRYPT_KEY_HANDLE key_ = nullptr;
    bool ok_ = false;
};

// slow on purpose, so a captured greeting is no quick way to try passwords. Another game or version gets another one
bool MakeSecret(const std::string& password, Key& out) {
    constexpr ULONGLONG kRounds = 600000;
    const xex::Image& game = kernel::LoadedImage();
    std::string typed = "link " + password;  // never empty, in case Windows minds
    std::string salt = "xex recomp link 2 " + std::to_string(game.title_id) + " " + std::to_string(game.version);
    return BCryptDeriveKeyPBKDF2(BCRYPT_HMAC_SHA256_ALG_HANDLE, PUCHAR(typed.data()), ULONG(typed.size()),
                                 PUCHAR(salt.data()), ULONG(salt.size()), kRounds, out.data(), ULONG(out.size()),
                                 0) == 0;
}

// a player's id comes from their key, so nobody can pass for somebody else
Id IdOf(const Key& secret, View point) {
    Key hash = Hmac(secret, {point});
    Id id;
    std::memcpy(id.data(), hash.data(), sizeof(Id));
    return id;
}

// Players

// something that has to arrive. Its parts go out with every beat until the player says they are all there
struct Parcel {
    uint32_t number = 0;
    bool boards = false;
    Bytes data;
};

struct Peer {
    Peer(const Key& out, const Key& in) : out(out), in(in) {}

    Id id{};
    uint32_t address = 0;
    sockaddr_in at{};            // where its packets come from, or may
    Clock::time_point direct{};  // when one last came straight from there
    Id via{};                    // a player who hears us both, and passes packets on while nothing comes straight
    Cipher out;
    Cipher in;
    uint64_t sent = 0;
    uint64_t newest = 0;
    uint64_t seen = ~0ull;  // the newest and the 63 before it, a bit each
    Clock::time_point heard = Clock::now();
    bool linked = false;  // it proved it has the key
    bool met = false;     // remembered
    std::array<uint8_t, kernel::kXnAddrSize> xnaddr{};
    std::string name;
    int ping = 0;
    Bytes matches;  // the open ones it hosts
    Clock::time_point looked{};  // for a match, and found none
    std::deque<Parcel> outbox;  // the first one is on its way
    uint32_t coming = 0;        // the number of the one on its way here
    std::vector<Bytes> parts;   // what is here of it
    uint32_t taken = 0;         // the last whole one
    Clock::time_point took{};
};

// where a player's counters stood when it went. One that returns has the same key, and a counter must never repeat
struct Past {
    uint64_t sent = 0;
    uint64_t newest = 0;
    uint32_t taken = 0;
};

// a player another one told us about
struct Other {
    sockaddr_in at{};
    Id via{};
    Clock::time_point told{};
};

struct Group {
    ~Group() {
        if (socket != INVALID_SOCKET) ::closesocket(socket);
    }

    Key secret{};
    KeyPair pair;
    Id id{};
    SOCKET socket = INVALID_SOCKET;
    std::vector<sockaddr_in> tries;  // where others may be, greeted every beat
    std::vector<kernel::Card> cards;
    std::set<Key> guesses;  // proofs made with a wrong password. A player who mistyped it sends the same one every time
    Clock::time_point guessed{};
    std::vector<std::unique_ptr<Peer>> peers;
    std::map<Id, Past> past;
    std::map<Id, Other> others;
    std::vector<sockaddr_in> met;  // to be remembered
    uint32_t parcels = 0;  // their numbers
    Clock::time_point beat{};
    // for a match, and found none
    Clock::time_point looked{};
    Clock::time_point looking_since{};
    Clock::time_point told{};
};

std::mutex g_lock;
std::unique_ptr<Group> g_group;
Bytes g_matches;  // ours
Bytes g_boards;
uint32_t g_given = 0;  // made up addresses, never one twice as stats.cpp remembers them
int g_run = 0;  // counts Connect and Disconnect, so the thread of an old one ends
std::atomic<bool> g_on{false};

int64_t Now() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count(); }

void SendRaw(View packet, const sockaddr_in& to) {
    ::sendto(g_group->socket, reinterpret_cast<const char*>(packet.data()), int(packet.size()), 0,
             reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

Peer* ById(const uint8_t* id) {
    for (auto& p : g_group->peers)
        if (!std::memcmp(p->id.data(), id, sizeof(Id))) return p.get();
    return nullptr;
}

bool Direct(const Peer& p) { return Clock::now() - p.direct < kQuiet; }

// the player with this id, when it can pass packets on
Peer* Between(const Id& id) {
    Peer* p = ById(id.data());
    return p && p->linked && Direct(*p) ? p : nullptr;
}

Bytes Sealed(Peer& p, Kind kind, std::initializer_list<View> parts) {
    Bytes text{kind};
    for (View part : parts) text.insert(text.end(), part.begin(), part.end());
    Bytes packet(kHeader + text.size() + kTag);
    uint64_t counter = ++p.sent;
    packet[0] = kSealed;
    std::memcpy(&packet[1], g_group->id.data(), kMark);
    std::memcpy(&packet[1 + kMark], &counter, sizeof(counter));
    p.out.Run(true, packet.data(), text, &packet[kHeader], &packet[kHeader + text.size()]);
    return packet;
}

void SendTo(const Peer& p, View packet) {
    Peer* between = Direct(p) ? nullptr : Between(p.via);
    if (between)
        SendRaw(Sealed(*between, kPassOn, {p.id, packet}), between->at);
    else if (p.at.sin_port)
        SendRaw(packet, p.at);
}

void Seal(Peer& p, Kind kind, std::initializer_list<View> parts) { SendTo(p, Sealed(p, kind, parts)); }

Bytes Hello() {
    Bytes packet{kHello};
    packet.insert(packet.end(), g_group->pair.point.begin(), g_group->pair.point.end());
    Key proof = Hmac(g_group->secret, {packet});
    packet.insert(packet.end(), proof.begin(), proof.end());
    return packet;
}

Bytes Ping(Peer& p) {
    int64_t now = Now();
    uint8_t own[kernel::kXnAddrSize];
    kernel::OwnXnAddr(own);
    std::string name = Gamertag();
    return Sealed(p, kPing, {View(reinterpret_cast<uint8_t*>(&now), sizeof(now)), own,
                             View(reinterpret_cast<const uint8_t*>(name.data()), name.size())});
}

void Drop(const Peer& p) {
    Group& g = *g_group;
    g.past[p.id] = {p.sent, p.newest, p.taken};
    std::erase_if(g.peers, [&](const std::unique_ptr<Peer>& other) { return other.get() == &p; });
}

// 127.77.x.x, never .0 or .255
uint32_t NewAddress() {
    uint32_t n = g_given++ % 50000;
    return htonl(0x7F4D0000u | (n / 250) << 8 | (n % 250 + 1));
}

Peer* AddPeer(const Id& id, View point) {
    Group& g = *g_group;
    Key shared;
    bool full = g.peers.size() >= kMaxPlayers || (g.past.size() >= kMaxPast && !g.past.contains(id));
    if (full || !g.pair.Agree(point, shared)) return nullptr;
    Key out = Hmac(g.secret, {shared, g.id, id, g.pair.point, point});
    Key in = Hmac(g.secret, {shared, id, g.id, point, g.pair.point});
    Peer& p = *g.peers.emplace_back(std::make_unique<Peer>(out, in));
    p.id = id;
    p.address = NewAddress();
    p.sent = g.past[p.id].sent;
    p.newest = g.past[p.id].newest;
    p.taken = g.past[p.id].taken;
    return &p;
}

// how a packet came: straight from an address, or through another player
struct From {
    sockaddr_in at{};
    const Peer* between = nullptr;
};

void Heard(Peer& p, const From& from, bool newest) {
    if (from.between) {
        p.via = from.between->id;
        return;
    }
    if (newest || !Direct(p)) p.at = from.at;  // its router may have moved it to another port
    p.direct = Clock::now();
}

// not on our networks, nobody typed the address in, and no player told us about it
bool Stranger(const sockaddr_in& at) {
    Group& g = *g_group;
    uint32_t address = at.sin_addr.s_addr;
    auto tried = [&](const sockaddr_in& other) { return other.sin_addr.s_addr == address; };
    auto told = [&](const auto& other) { return tried(other.second.at); };
    return !kernel::Private(address) && !kernel::OnNetworkOf(g.cards, address) &&
           std::none_of(g.tries.begin(), g.tries.end(), tried) && std::none_of(g.others.begin(), g.others.end(), told);
}

void Guessed(View proof) {
    Group& g = *g_group;
    Key guess;
    std::memcpy(guess.data(), proof.data(), guess.size());
    g.guesses.insert(guess);
    if (g.guesses.size() == kMostGuesses) LOGR("link: strangers are guessing the password, not heard for a while");
}

void OnHello(View packet, const From& from) {
    Group& g = *g_group;
    if (packet.size() != kHelloSize) return;
    bool stranger = !from.between && Stranger(from.at);
    if (stranger && g.guesses.size() >= kMostGuesses) return;
    View proof = packet.subspan(kHelloBody);
    if (!Same(Hmac(g.secret, {packet.first(kHelloBody)}), proof)) {
        if (stranger) Guessed(proof);
        return;
    }
    View point = packet.subspan(1, sizeof(Point));
    Id id = IdOf(g.secret, point);
    if (id == g.id) return;
    Peer* p = ById(id.data());
    if (p && p->linked) return;
    bool met = p != nullptr;
    if (!met) p = AddPeer(id, point);
    if (!p) return;
    Heard(*p, from, true);
    if (!met) SendTo(*p, Hello());
    SendTo(*p, Ping(*p));
}

// false for a packet that came before, or is older than the last 64
bool Fresh(Peer& p, uint64_t counter) {
    if (counter > p.newest) {
        uint64_t step = counter - p.newest;
        p.seen = step < 64 ? p.seen << step | 1 : 1;
        p.newest = counter;
        return true;
    }
    uint64_t back = p.newest - counter;
    if (back >= 64 || p.seen >> back & 1) return false;
    p.seen |= 1ull << back;
    return true;
}

// a title's packet on its way to it
struct Delivery {
    uint32_t address;
    uint16_t from;
    uint16_t to;
    Bytes data;
};

void SendParcel(Peer& p) {
    const Parcel& parcel = p.outbox.front();
    View left = parcel.data;
    PartHead head{parcel.number, 0, uint16_t((left.size() + kPartSize - 1) / kPartSize)};
    for (; !left.empty(); head.part++) {
        View part = left.first(std::min(left.size(), kPartSize));
        Seal(p, kPart, {View(reinterpret_cast<uint8_t*>(&head), sizeof(head)), part});
        left = left.subspan(part.size());
    }
}

void Post(Peer& p, bool boards, const Bytes& data) {
    if (data.empty() || data.size() > kPartSize * kMaxParts) return;
    // newer leaderboards take the place of ones that have not left yet
    if (boards)
        std::erase_if(p.outbox, [first = p.outbox.empty() ? 0 : p.outbox[0].number](const Parcel& old) {
            return old.boards && old.number != first;
        });
    p.outbox.push_back({++g_group->parcels, boards, data});
    if (p.outbox.size() == 1) SendParcel(p);
}

// what came, for after the lock
struct Arrived {
    std::vector<Delivery> packets;
    std::vector<std::pair<uint32_t, Bytes>> stats;  // and whose address it came from
};

void OnPart(Peer& p, View body, Arrived& out) {
    PartHead head;
    if (!p.linked || body.size() <= sizeof(head) || body.size() > sizeof(head) + kPartSize) return;
    std::memcpy(&head, body.data(), sizeof(head));
    if (head.number > p.taken) {
        if (head.parts > kMaxParts || head.part >= head.parts || Clock::now() - p.took < kPause) return;
        if (head.number != p.coming) p.parts.clear();
        p.coming = head.number;
        p.parts.resize(head.parts);
        p.parts[head.part].assign(body.begin() + sizeof(head), body.end());
        if (std::any_of(p.parts.begin(), p.parts.end(), [](const Bytes& part) { return part.empty(); })) return;
        Bytes& whole = out.stats.emplace_back(p.address, Bytes()).second;
        for (const Bytes& part : p.parts) whole.insert(whole.end(), part.begin(), part.end());
        p.parts.clear();
        p.taken = head.number;
        p.took = Clock::now();
    }
    Seal(p, kTaken, {body.first(sizeof(head.number))});
}

void OnTaken(Peer& p, View body) {
    uint32_t number;
    if (body.size() != sizeof(number) || p.outbox.empty()) return;
    std::memcpy(&number, body.data(), sizeof(number));
    if (p.outbox.front().number != number) return;
    p.outbox.pop_front();
    if (!p.outbox.empty()) SendParcel(p);
}

// by the ethernet address, as two homes often give their PCs the same IP
bool SameConsole(const uint8_t* xnaddr, const uint8_t* other) {
    constexpr size_t kEnet = 0x0A;
    constexpr size_t kEnetSize = 6;
    return !std::memcmp(xnaddr + kEnet, other + kEnet, kEnetSize);
}

Peer* ByXnAddr(const uint8_t* xnaddr) {
    for (auto& p : g_group->peers)
        if (p->linked && SameConsole(p->xnaddr.data(), xnaddr)) return p.get();
    return nullptr;
}

void OnPing(Peer& p, View body) {
    if (body.size() < kPingBody) return;
    Seal(p, kPong, {body.first(8)});
    p.name = SentName(body.subspan(kPingBody));
    if (p.linked) return;
    const uint8_t* xnaddr = &body[8];
    uint8_t own[kernel::kXnAddrSize];
    kernel::OwnXnAddr(own);
    if (SameConsole(xnaddr, own) || ByXnAddr(xnaddr)) return;  // or the title sends them what's meant for another
    std::memcpy(p.xnaddr.data(), xnaddr, p.xnaddr.size());
    p.linked = true;
    LOGR("link: %s joined", p.name.c_str());
    Post(p, true, g_boards);
}

// the players we hear ourselves, for p to greet. They all get this at once, and two that greet each other at the same
// time open both routers
void TellOthers(Peer& p) {
    Bytes list;
    for (auto& other : g_group->peers) {
        if (other.get() == &p || !Between(other->id)) continue;
        size_t at = list.size();
        list.resize(at + kOther);
        std::memcpy(&list[at], other->id.data(), sizeof(Id));
        std::memcpy(&list[at + sizeof(Id)], &other->at.sin_addr, 4);
        std::memcpy(&list[at + sizeof(Id) + 4], &other->at.sin_port, 2);
    }
    if (!list.empty()) Seal(p, kOthers, {list});
}

// an address from a list, no port when it means nothing here. Routers give players none below 1024, where servers are
sockaddr_in Listed(View other) {
    constexpr uint16_t kLowest = 1024;
    sockaddr_in at{};
    at.sin_family = AF_INET;
    std::memcpy(&at.sin_addr, &other[sizeof(Id)], 4);
    std::memcpy(&at.sin_port, &other[sizeof(Id) + 4], 2);
    uint8_t first = other[sizeof(Id)];
    bool multicast = first >= 224;
    bool usable = first && !multicast && ntohs(at.sin_port) >= kLowest && !kernel::Private(at.sin_addr.s_addr);
    if (!usable) at.sin_port = 0;
    return at;
}

void OnOthers(const Peer& from, View list) {
    Group& g = *g_group;
    for (; list.size() >= kOther; list = list.subspan(kOther)) {
        Id id;
        std::memcpy(id.data(), list.data(), sizeof(Id));
        sockaddr_in at = Listed(list);
        if (id == g.id) continue;
        if (Peer* p = ById(id.data())) {
            p->via = from.id;
            if (!Direct(*p) && at.sin_port) p->at = at;
        } else if (g.others.contains(id) || g.others.size() < kMaxPlayers) {
            g.others[id] = {at, from.id, Clock::now()};
        }
    }
}

void PassOn(View body) {
    if (body.size() <= sizeof(Id)) return;
    Id id;
    std::memcpy(id.data(), body.data(), sizeof(Id));
    if (Peer* to = Between(id)) Seal(*to, kPassed, {body.subspan(sizeof(Id))});
}

void OnData(Peer& p, View body, Arrived& out) {
    if (!p.linked || body.size() < kDataBody) return;
    uint16_t ports[2];
    std::memcpy(ports, body.data(), sizeof(ports));
    out.packets.push_back({p.address, ports[0], ports[1], Bytes(body.begin() + kDataBody, body.end())});
}

void OnPacket(View packet, const From& from, Arrived& out);

void OnSealed(View packet, const From& from, Arrived& out) {
    if (packet.size() < kHeader + 1 + kTag) return;
    auto& peers = g_group->peers;
    auto sender = [&](const std::unique_ptr<Peer>& p) { return !std::memcmp(p->id.data(), &packet[1], kMark); };
    auto it = std::find_if(peers.begin(), peers.end(), sender);
    if (it == peers.end()) return;
    Peer& p = **it;
    Bytes text(packet.size() - kHeader - kTag);
    uint8_t tag[kTag];
    std::memcpy(tag, &packet[packet.size() - kTag], kTag);
    if (!p.in.Run(false, packet.data(), packet.subspan(kHeader, text.size()), text.data(), tag)) return;
    uint64_t counter;
    std::memcpy(&counter, &packet[1 + kMark], sizeof(counter));
    bool newest = counter > p.newest;
    if (!Fresh(p, counter)) return;
    p.heard = Clock::now();
    Heard(p, from, newest);
    View body = View(text).subspan(1);
    switch (text[0]) {
        case kPing: OnPing(p, body); break;
        case kData: OnData(p, body, out); break;
        case kPong:
            int64_t then;
            if (body.size() != sizeof(then)) break;
            std::memcpy(&then, body.data(), sizeof(then));
            p.ping = int(std::clamp<int64_t>(Now() - then, 0, 9999));
            break;
        case kBye:
            LOGR("link: %s left", p.name.c_str());
            Drop(p);
            break;
        case kOthers:
            if (p.linked) OnOthers(p, body);
            break;
        case kMatches: p.matches.assign(body.begin(), body.end()); break;
        case kLooking: p.looked = Clock::now(); break;
        case kPart: OnPart(p, body, out); break;
        case kTaken: OnTaken(p, body); break;
        // one player in between at most
        case kPassOn:
            if (p.linked && !from.between) PassOn(body);
            break;
        case kPassed:
            if (p.linked && !from.between) OnPacket(body, {{}, &p}, out);
            break;
    }
}

void OnPacket(View packet, const From& from, Arrived& out) {
    if (packet.empty()) return;
    if (packet[0] == kHello) OnHello(packet, from);
    if (packet[0] == kSealed) OnSealed(packet, from, out);
}

void Beat() {
    Group& g = *g_group;
    Clock::time_point now = Clock::now();
    if (now - g.beat < kBeat) return;
    g.beat = now;
    g.cards = kernel::Cards();
    if (now - g.guessed > kGuessTime) {
        g.guesses.clear();
        g.guessed = now;
    }
    for (size_t i = g.peers.size(); i-- > 0;) {
        Peer& p = *g.peers[i];
        if (now - p.heard <= kGone) {
            SendTo(p, Ping(p));
            if (!Direct(p) && p.at.sin_port) SendRaw(Ping(p), p.at);
            if (p.linked) TellOthers(p);
            if (p.linked) Seal(p, kMatches, {g_matches});
            if (!p.outbox.empty()) SendParcel(p);
            bool remember = p.linked && Direct(p) && !p.met && !kernel::Private(p.at.sin_addr.s_addr);
            if (remember) g.met.push_back(p.at);
            p.met |= remember;
            continue;
        }
        if (p.linked) LOGR("link: %s is gone", p.name.c_str());
        Drop(p);
    }
    Bytes hello = Hello();
    for (const sockaddr_in& at : g.tries) SendRaw(hello, at);
    for (auto& p : g.peers)
        if (!p->linked) SendTo(*p, hello);  // the first one may have got lost
    std::erase_if(g.others, [&](const auto& other) { return now - other.second.told > kQuiet; });
    for (auto& [id, other] : g.others) {
        if (ById(id.data())) continue;
        if (other.at.sin_port) SendRaw(hello, other.at);
        if (Peer* between = Between(other.via)) Seal(*between, kPassOn, {id, hello});
    }
}

// where players past the LAN were last met, the latest first: an address, a port and which password they had, so they
// only hear from us again with that one
struct Met {
    sockaddr_in at{};
    uint32_t password = 0;
};

std::string MetFile() { return kernel::DataDir() + "/players.txt"; }

uint32_t MarkOf(const Key& secret) {
    constexpr uint8_t kMet[] = {'m', 'e', 't'};
    Key hash = Hmac(secret, {kMet});
    uint32_t mark;
    std::memcpy(&mark, hash.data(), sizeof(mark));
    return mark;
}

std::vector<Met> ReadMet() {
    std::vector<Met> met;
    std::ifstream file(MetFile());
    std::string address;
    uint16_t port = 0;
    Met m;
    while (met.size() < kMaxMet && file >> address >> port >> m.password) {
        m.at.sin_family = AF_INET;
        m.at.sin_port = htons(port);
        if (inet_pton(AF_INET, address.c_str(), &m.at.sin_addr) == 1) met.push_back(m);
    }
    return met;
}

void Remember(const Met& player) {
    std::vector<Met> met = ReadMet();
    std::erase_if(met, [&](const Met& old) {
        bool same = old.at.sin_addr.s_addr == player.at.sin_addr.s_addr && old.at.sin_port == player.at.sin_port;
        return same && old.password == player.password;
    });
    met.insert(met.begin(), player);
    std::ofstream file(MetFile());
    for (const Met& m : met) {
        char address[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &m.at.sin_addr, address, sizeof(address));
        file << address << ' ' << ntohs(m.at.sin_port) << ' ' << m.password << '\n';
    }
}

void AddPlace(Group& g, uint32_t address) {
    for (int i = 0; address && i < kPorts; i++) {
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_port = htons(uint16_t(kPort + i));
        at.sin_addr.s_addr = address;
        g.tries.push_back(at);
    }
}

// every network, other copies on this PC, the friend's IP, and where players with this password were before
void AddTries(Group& g) {
    AddPlace(g, INADDR_BROADCAST);
    // Windows sends that through one network card only
    g.cards = kernel::Cards();
    for (const kernel::Card& card : g.cards) AddPlace(g, card.address | ~card.mask);
    AddPlace(g, htonl(INADDR_LOOPBACK));
    AddPlace(g, kernel::JoinAddress());
    uint32_t password = MarkOf(g.secret);
    for (const Met& m : ReadMet())
        if (m.password == password) g.tries.push_back(m.at);
}

bool OpenSocket(Group& g) {
    constexpr DWORD kUdpConnReset = 0x9800000C;  // off, or a greeting nobody hears fails the next receive
    g.socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL on = TRUE;
    BOOL off = FALSE;
    DWORD got = 0;
    u_long nonblocking = 1;
    ::setsockopt(g.socket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char*>(&on), sizeof(on));
    ::ioctlsocket(g.socket, FIONBIO, &nonblocking);
    WSAIoctl(g.socket, kUdpConnReset, &off, sizeof(off), nullptr, 0, &got, nullptr, nullptr);
    for (int i = 0; i < kPorts; i++) {
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_port = htons(uint16_t(kPort + i));
        if (::bind(g.socket, reinterpret_cast<sockaddr*>(&at), sizeof(at)) == 0) return true;
    }
    return false;
}

void Receive(Arrived& out) {
    constexpr int kAtOnce = 256;  // a flood must not hold the lock
    static uint8_t buffer[65536];
    for (int i = 0; i < kAtOnce; i++) {
        sockaddr_in from{};
        int size = sizeof(from);
        int n = ::recvfrom(g_group->socket, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                           reinterpret_cast<sockaddr*>(&from), &size);
        if (n <= 0) return;
        OnPacket(View(buffer, size_t(n)), {from, nullptr}, out);
    }
}

void Run(int run, const std::string& password) {
    auto group = std::make_unique<Group>();
    bool made = MakeSecret(password, group->secret) && group->pair.Ok() && OpenSocket(*group);
    group->id = IdOf(group->secret, group->pair.point);
    AddTries(*group);
    SOCKET s = group->socket;
    uint32_t mark = MarkOf(group->secret);
    {
        std::lock_guard lock(g_lock);
        if (run != g_run) return;
        LOGR("link: %s", made ? "looking for players" : "could not start");
        g_on = made;
        if (made) g_group = std::move(group);
    }
    if (!made) {
        LiveChanged();
        return;
    }
    for (;;) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        timeval wait{0, 50000};
        ::select(0, &set, nullptr, nullptr, &wait);
        Arrived out;
        std::vector<sockaddr_in> met;
        {
            std::lock_guard lock(g_lock);
            if (run != g_run) return;
            Receive(out);
            Beat();
            met.swap(g_group->met);
        }
        for (const sockaddr_in& at : met) Remember({at, mark});
        // without the lock, as net.cpp asks the link things while it holds its own
        for (const Delivery& d : out.packets) kernel::ToTitle(d.address, d.from, d.to, d.data.data(), int(d.data.size()));
        for (const auto& [address, sent] : out.stats) TakeStats(address, sent);
    }
}

Peer* Find(uint32_t address) {
    if (!g_group) return nullptr;
    for (auto& p : g_group->peers)
        if (p->linked && p->address == address) return p.get();
    return nullptr;
}

}  // namespace

bool HardToGuess(const std::string& password) {
    constexpr size_t kShortest = 8;
    bool capital = std::any_of(password.begin(), password.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
    bool symbol = std::any_of(password.begin(), password.end(), [](char c) { return std::ispunct(uint8_t(c)); });
    return password.size() >= kShortest && capital && symbol;
}

void Connect(const std::string& password) {
    {
        std::lock_guard lock(g_lock);
        if (g_on || !HardToGuess(password)) return;
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        g_on = true;
        SetEnvironmentVariableA(kResume, "1");
        std::thread(Run, ++g_run, password).detach();
    }
    LiveChanged();
}

// on a thread of its own, a host name can take seconds to look up
void AddFriend() {
    std::lock_guard lock(g_lock);
    std::thread([run = g_run] {
        uint32_t address = kernel::JoinAddress();
        std::lock_guard lock(g_lock);
        if (g_group && run == g_run) AddPlace(*g_group, address);
    }).detach();
}

void Resume() {
    std::lock_guard ui(app::UiLock());
    if (GetEnvironmentVariableA(kResume, nullptr, 0)) Connect(app::Get().server_password);
}

void Disconnect() {
    SetEnvironmentVariableA(kResume, nullptr);
    Close();
}

void Close() {
    {
        std::lock_guard lock(g_lock);
        if (!g_on) return;
        if (g_group)
            for (auto& p : g_group->peers) Seal(*p, kBye, {});
        g_group.reset();
        g_run++;
        g_on = false;
        LOGR("link: off");
    }
    LiveChanged();
}

bool On() { return g_on; }

std::vector<Player> Players() {
    std::lock_guard lock(g_lock);
    std::vector<Player> out;
    if (!g_group) return out;
    for (auto& p : g_group->peers)
        if (p->linked) out.push_back({p->name, p->ping});
    return out;
}

std::set<std::string> Secrets() {
    std::set<std::string> out;
    auto address = [&](const in_addr& at) {
        bool anyone = !at.s_addr || at.s_addr == INADDR_BROADCAST || kernel::Private(at.s_addr);
        if (!anyone) out.emplace(reinterpret_cast<const char*>(&at), sizeof(at));
    };
    for (const std::string& text : {app::Get().server_password, app::Get().join_ip}) {
        if (text.empty()) continue;
        std::wstring wide(text.size(), 0);  // as F10 keeps what is typed
        int letters = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), wide.data(), int(wide.size()));
        wide.resize(size_t(letters));
        out.insert(text);
        out.emplace(reinterpret_cast<const char*>(wide.data()), wide.size() * sizeof(wchar_t));
    }
    in_addr typed{};
    if (inet_pton(AF_INET, app::Get().join_ip.c_str(), &typed) == 1) address(typed);

    // the crashed thread may hold the lock. Then nobody changes the group, and it is read without
    std::unique_lock lock(g_lock, std::defer_lock);
    for (int i = 0; i < 200 && !lock.try_lock(); i++) Sleep(1);
    if (!g_group) return out;
    out.emplace(reinterpret_cast<const char*>(g_group->secret.data()), g_group->secret.size());
    for (const sockaddr_in& at : g_group->tries) address(at.sin_addr);
    for (const auto& p : g_group->peers) address(p->at.sin_addr);
    for (const auto& [id, other] : g_group->others) address(other.at.sin_addr);
    return out;
}

// at once, and again with every beat in case it got lost
void Share(const Bytes& matches) {
    std::lock_guard lock(g_lock);
    if (matches == g_matches) return;
    g_matches = matches;
    if (!g_group) return;
    for (auto& p : g_group->peers)
        if (p->linked) Seal(*p, kMatches, {g_matches});
}

std::vector<Host> Matches() {
    std::lock_guard lock(g_lock);
    std::vector<Host> out;
    if (!g_group) return out;
    for (auto& p : g_group->peers)
        if (p->linked && !p->matches.empty()) out.push_back({p->address, p->name, p->matches});
    return out;
}

void ShareStats(const Bytes& stats) {
    std::lock_guard lock(g_lock);
    g_boards = stats;
    if (!g_group) return;
    for (auto& p : g_group->peers)
        if (p->linked) Post(*p, true, g_boards);
}

void SendStats(uint32_t address, const Bytes& results) {
    std::lock_guard lock(g_lock);
    if (Peer* p = Find(address)) Post(*p, false, results);
}

// of the players looking at the same time it is the one with the lowest id
bool OursToHost() {
    constexpr auto kTell = std::chrono::milliseconds(100);
    std::lock_guard lock(g_lock);
    if (!g_group) return false;
    Group& g = *g_group;
    Clock::time_point now = Clock::now();
    if (now - g.looked > kLookedLately) g.looking_since = now;
    g.looked = now;
    bool tell = now - g.told >= kTell;
    if (tell) g.told = now;
    bool first = true;
    for (auto& p : g.peers) {
        if (!p->linked) continue;
        if (tell) Seal(*p, kLooking, {});
        if (now - p->looked < kLookedLately && p->id < g.id) first = false;
    }
    Clock::duration waited = now - g.looking_since;
    return waited > (first ? Clock::duration(kSettle) : Clock::duration(kWaitedLong));
}

bool MadeUp(uint32_t address) { return ntohl(address) >> 16 == 0x7F4D; }

bool Present(uint32_t address) {
    std::lock_guard lock(g_lock);
    return Find(address) != nullptr;
}

uint32_t AddressOf(const uint8_t* xnaddr) {
    std::lock_guard lock(g_lock);
    Peer* p = g_group ? ByXnAddr(xnaddr) : nullptr;
    return p ? p->address : 0;
}

bool XnAddrOf(uint32_t address, uint8_t* out) {
    std::lock_guard lock(g_lock);
    Peer* p = Find(address);
    if (p) std::memcpy(out, p->xnaddr.data(), p->xnaddr.size());
    return p != nullptr;
}

int PingOf(uint32_t address) {
    std::lock_guard lock(g_lock);
    Peer* p = Find(address);
    return p ? p->ping : -1;
}

void Send(uint32_t address, uint16_t from, uint16_t to, const uint8_t* data, int len) {
    uint16_t ports[2] = {from, to};
    View head(reinterpret_cast<uint8_t*>(ports), sizeof(ports));
    View packet(data, size_t(std::max(len, 0)));
    std::lock_guard lock(g_lock);
    if (!g_group) return;
    for (auto& p : g_group->peers)
        if (p->linked && (address == INADDR_BROADCAST || p->address == address)) Seal(*p, kData, {head, packet});
}

}  // namespace xam::link
