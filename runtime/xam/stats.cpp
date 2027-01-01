// Leaderboards kept on the PC. What the title writes with XSessionWriteStats is added into a stats file beside the
// profile as its SPA's leaderboard columns aggregate, and XUserReadStats and the stats enumerators read it back. Linked
// players send each other theirs, and stay listed here while they are away.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/log.h"
#include "kernel/memory.h"
#include "xam/bytes.h"
#include "xam/link.h"
#include "xam/user_data.h"
#include "xam/xam.h"

namespace xam {

using namespace kernel;

namespace {

// XDBF: magic, version, entries, entries used, free entries, free used; entries of namespace, id, offset, length
constexpr uint32_t kXdbfHeader = 24;
constexpr uint32_t kXdbfEntry = 18;
constexpr uint32_t kXdbfFree = 8;
constexpr uint16_t kNamespaceMetadata = 1;
constexpr uint64_t kStatsViews = 0x58564332;  // XVC2
// XVC2: magic, version, size, shared view count, the shared views, view count, the views
constexpr uint32_t kViewsHeader = 12;
constexpr uint32_t kSharedHeader = 12;   // column count, row count
constexpr uint32_t kSharedColumn = 32;   // size, property id, 0, attribute id, string id, aggregation
constexpr uint32_t kSharedRow = 32;
constexpr uint32_t kPropertyBagSize = 8;  // XPBM: magic, version, size from the version on
constexpr uint32_t kView = 16;            // view id, flags, shared view index, string id
constexpr uint8_t kAggregateSum = 3;      // the low byte of a column's aggregation

constexpr uint16_t kColumnRank = 0xFFFF;
constexpr uint16_t kColumnRating = 0xFFFE;
constexpr uint16_t kColumnGamertag = 0xFFFD;

// XSESSION_VIEW_PROPERTIES: view id, property count, properties
constexpr uint32_t kWrittenView = 12;
// XUSER_STATS_SPEC: view id, column count, 64 column ids
constexpr uint32_t kSpecSize = 136;
constexpr uint32_t kSpecColumns = 0x8;
// XUSER_STATS_READ_RESULTS: view count, views; VIEW: id, total rows, rows, row array
constexpr uint32_t kResultsSize = 8;
constexpr uint32_t kViewSize = 16;
// ROW: XUID, rank, rating at 16, gamertag at 24, column count at 40, columns at 44; COLUMN: id, XUSER_DATA at 8
constexpr uint32_t kRowSize = 48;
constexpr uint32_t kRowRank = 8;
constexpr uint32_t kRowRating = 16;
constexpr uint32_t kRowGamertag = 24;
constexpr uint32_t kGamertagChars = 16;
constexpr uint32_t kRowColumnCount = 40;
constexpr uint32_t kRowColumns = 44;
constexpr uint32_t kColumnSize = 24;
constexpr uint32_t kColumnData = 0x8;

// the session messages' arguments
constexpr uint32_t kMsgWriteStats = 0xB0025;  // session, 0, XUID, view count, views
constexpr uint32_t kMsgReadStats = 0xB0021;   // title, XUID count, XUIDs, spec count, specs, size, results

struct Column {
    uint16_t attribute;
    uint32_t property;
    uint16_t aggregation;
};

struct Value {
    uint8_t type = 0;
    uint64_t bits = 0;  // int32, float and int64 as their bits, double as its bits
};

using Stats = std::map<uint32_t, std::map<uint32_t, Value>>;  // view id, property id

// a stat in the files and between players. Older files have anything in the type's upper bytes
struct Record {
    uint32_t view;
    uint32_t property;
    uint64_t type;
    uint64_t bits;
};

struct Player {
    uint64_t xuid = 0;
    std::string name;
    Stats stats;
    uint32_t address = 0;  // on the link, when last heard
};
constexpr size_t kMaxOthers = 500;

// what a player sends: their leaderboards, or as the host of a match what it gave somebody in it
enum Kind : uint8_t { kBoards, kResults };

// whoever reports our results for the match, so they are not counted twice where everyone in it does
enum class Writer { Nobody, Title, Host };
std::atomic<Writer> g_writer{Writer::Nobody};

std::mutex g_lock;
std::map<uint32_t, std::vector<Column>> g_views;  // the SPA's leaderboards by view id
Stats g_stats;                                    // ours
std::vector<Player> g_others;                     // everyone met online, the last one first
std::string g_file;
bool g_loaded = false;

uint16_t Be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t Be32(const uint8_t* p) { return uint32_t(Be16(p)) << 16 | Be16(p + 2); }
uint64_t Be64(const uint8_t* p) { return uint64_t(Be32(p)) << 32 | Be32(p + 4); }

// the shared views' columns, then the views naming them
void ReadViews(const uint8_t* p, const uint8_t* end) {
    std::vector<std::vector<Column>> shared(Be16(p + kViewsHeader));
    p += kViewsHeader + 2;
    for (std::vector<Column>& columns : shared) {
        uint16_t count = Be16(p);
        uint16_t rows = Be16(p + 2);
        p += kSharedHeader;
        for (uint16_t i = 0; i < count; i++, p += kSharedColumn) columns.push_back({Be16(p + 12), Be32(p + 4), Be16(p + 16)});
        p += rows * kSharedRow;
        p += 4 + Be32(p + kPropertyBagSize);
        if (p > end) return;
    }
    for (uint16_t i = 0, count = Be16(p); i < count && p + 2 + (i + 1) * kView <= end; i++) {
        const uint8_t* view = p + 2 + i * kView;
        uint16_t index = Be16(view + 8);
        if (index < shared.size()) g_views[Be32(view)] = shared[index];
    }
}

// the SPA is the XEX resource named after the title id
void LoadViews() {
    const xex::Image& image = LoadedImage();
    char name[9];
    std::snprintf(name, sizeof(name), "%08X", image.title_id);
    for (const xex::Resource& r : image.resources) {
        if (r.name != name || !image.Contains(r.va, r.size) || r.size < kXdbfHeader) continue;
        const uint8_t* xdbf = image.Ptr(r.va);
        uint32_t entries = Be32(xdbf + 8);
        const uint8_t* data = xdbf + kXdbfHeader + entries * kXdbfEntry + Be32(xdbf + 16) * kXdbfFree;
        for (uint32_t i = 0; i < Be32(xdbf + 12); i++) {
            const uint8_t* e = xdbf + kXdbfHeader + i * kXdbfEntry;
            if (Be16(e) == kNamespaceMetadata && Be64(e + 2) == kStatsViews)
                ReadViews(data + Be32(e + 10), data + Be32(e + 10) + Be32(e + 14));
        }
    }
    LOGR("stats: %zu leaderboards in the title's SPA", g_views.size());
}

std::string DefaultFile() { return ProfileDir() + "/stats.bin"; }
std::string OthersFile() { return DataDir() + "/leaderboards.bin"; }

Bytes ReadFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

void WriteFile(const std::string& path, const Bytes& bytes) {
    std::ofstream f(path, std::ios::binary);
    if (!f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size())))
        LOGE("stats: %s could not be written", path.c_str());
}

void PutStats(Bytes& out, const Stats& stats) {
    for (const auto& [view, properties] : stats)
        for (const auto& [property, v] : properties) Put(out, Record{view, property, v.type, v.bits});
}

Stats GetStats(Reader& reader) {
    Stats stats;
    while (reader.More()) {
        Record r = reader.Get<Record>();
        if (reader.Ok()) stats[r.view][r.property] = {uint8_t(r.type), r.bits};
    }
    return stats;
}

void PutPlayer(Bytes& out, uint64_t xuid, const std::string& name, const Stats& stats) {
    std::array<char, kGamertagChars> text{};
    name.copy(text.data(), text.size() - 1);
    Put(out, xuid);
    Put(out, text);
    PutStats(out, stats);
}

Player GetPlayer(Reader& reader) {
    Player p;
    p.xuid = reader.Get<uint64_t>();
    p.name = SentName(reader.Take(kGamertagChars));
    p.stats = GetStats(reader);
    return p;
}

void LoadOthers() {
    Bytes file = ReadFile(OthersFile());
    Reader reader(file);
    while (reader.More()) {
        Bytes player = reader.Take(reader.Get<uint32_t>());
        Reader one(player);
        Player p = GetPlayer(one);
        if (one.Ok()) g_others.push_back(std::move(p));
    }
}

void SaveOthers() {
    Bytes file;
    for (const Player& p : g_others) {
        Bytes player;
        PutPlayer(player, p.xuid, p.name, p.stats);
        Put(file, uint32_t(player.size()));
        file.insert(file.end(), player.begin(), player.end());
    }
    WriteFile(OthersFile(), file);
}

void Load() {
    if (g_loaded) return;
    g_loaded = true;
    if (g_views.empty()) LoadViews();
    if (g_file.empty()) g_file = DefaultFile();
    Bytes file = ReadFile(g_file);
    Reader reader(file);
    g_stats = GetStats(reader);
    if (g_others.empty()) LoadOthers();
}

void Save() {
    Bytes file;
    PutStats(file, g_stats);
    WriteFile(g_file, file);
}

const Column* FindColumn(uint32_t view, uint32_t property) {
    auto it = g_views.find(view);
    if (it == g_views.end()) return nullptr;
    for (const Column& c : it->second)
        if (c.property == property) return &c;
    return nullptr;
}

Value Add(const Value& a, const Value& b) {
    Value out = b;
    switch (b.type) {
        case kInt32: out.bits = uint32_t(a.bits + b.bits); break;
        case kInt64: out.bits = a.bits + b.bits; break;
        case kDouble: out.bits = std::bit_cast<uint64_t>(std::bit_cast<double>(a.bits) + std::bit_cast<double>(b.bits)); break;
        case kFloat: {
            float sum = std::bit_cast<float>(uint32_t(a.bits)) + std::bit_cast<float>(uint32_t(b.bits));
            out.bits = std::bit_cast<uint32_t>(sum);
            break;
        }
        default: break;
    }
    return out;
}

Value ReadValue(uint32_t data) {
    Value v;
    v.type = R8(data + kDataType);
    bool narrow = v.type == kInt32 || v.type == kFloat;
    v.bits = narrow ? R32(data + kDataValue) : R64(data + kDataValue);
    return v;
}

void Store(uint32_t view, uint32_t property, const Value& v) {
    Value& kept = g_stats[view][property];
    const Column* c = FindColumn(view, property);
    bool sum = c && uint8_t(c->aggregation) == kAggregateSum && kept.type == v.type;
    kept = sum ? Add(kept, v) : v;
}

void Share() {
    if (!OnLive()) return;
    Bytes out{kBoards};
    PutPlayer(out, Xuid(), Gamertag(), g_stats);
    link::ShareStats(out);
}

// a match's results for our player
void AddResults(const Stats& results, Writer writer) {
    Writer first = Writer::Nobody;
    if (!g_writer.compare_exchange_strong(first, writer) && first != writer) return;
    for (const auto& [view, properties] : results)
        for (const auto& [property, v] : properties) Store(view, property, v);
    Save();
    Share();
    LOGR("stats: %zu views written%s", results.size(), writer == Writer::Host ? " by the host" : "");
}

// Live kept what a host reports for the others in its match, here each of them does
void SendResults(uint64_t xuid, const Stats& results) {
    auto p = std::find_if(g_others.begin(), g_others.end(), [&](const Player& other) { return other.xuid == xuid; });
    if (p == g_others.end()) return;
    Bytes out{kResults};
    PutPlayer(out, xuid, "", results);
    link::SendStats(p->address, out);
}

uint32_t WriteStats(uint32_t args) {
    uint64_t xuid = R64(args + 8);
    uint32_t views = R32(args + 20);
    Stats results;
    for (uint32_t i = 0; i < R32(args + 16); i++) {
        uint32_t view = views + i * kWrittenView;
        uint32_t properties = R32(view + 8);
        for (uint32_t j = 0; j < R32(view + 4); j++) {
            uint32_t p = properties + j * kPropertySize;
            results[R32(view)][R32(p)] = ReadValue(p + kPropertyData);
        }
    }
    if (Ours(xuid)) AddResults(results, Writer::Title);
    else if (HostsMatch(R32(args))) SendResults(xuid, results);
    return kErrorSuccess;
}

// only what this title's leaderboards have
void Check(Stats& stats) {
    for (auto& [view, properties] : stats)
        std::erase_if(properties, [view = view](const auto& stat) {
            return !FindColumn(view, stat.first) || stat.second.type != TypeOfProperty(stat.first);
        });
    std::erase_if(stats, [](const auto& view) { return view.second.empty(); });
}

void TakeBoards(Player&& p) {
    constexpr uint64_t kLiveAccount = 0x0009;  // the top 16 bits
    if (p.xuid >> 48 != kLiveAccount || Ours(p.xuid)) return;
    auto known = std::find_if(g_others.begin(), g_others.end(), [&](const Player& o) { return o.xuid == p.xuid; });
    bool taken = known != g_others.end() && known->address != p.address && link::Present(known->address);
    if (taken) return;  // the player it belongs to is here
    LOGR("stats: %zu leaderboards from %s", p.stats.size(), p.name.c_str());
    std::erase_if(g_others, [&](const Player& other) { return other.xuid == p.xuid; });
    g_others.insert(g_others.begin(), std::move(p));
    if (g_others.size() > kMaxOthers) g_others.pop_back();
    SaveOthers();
}

const Stats* StatsOf(uint64_t xuid) {
    if (Ours(xuid)) return &g_stats;
    for (const Player& p : g_others)
        if (p.xuid == xuid) return &p.stats;
    return nullptr;
}

std::string NameOf(uint64_t xuid) {
    if (Ours(xuid)) return Gamertag();
    for (const Player& p : g_others)
        if (p.xuid == xuid) return p.name;
    return "";
}

// a column's value for a player, or its type at zero for one with none
Value Stat(uint32_t view, uint16_t attribute, const Stats* player) {
    auto it = g_views.find(view);
    if (it == g_views.end()) return {};
    for (const Column& c : it->second) {
        if (c.attribute != attribute) continue;
        Value zero{TypeOfProperty(c.property), 0};
        if (!player) return zero;
        auto stats = player->find(view);
        if (stats == player->end()) return zero;
        auto kept = stats->second.find(c.property);
        return kept != stats->second.end() ? kept->second : zero;
    }
    return {};
}

// everyone with stats in a leaderboard, the best first
std::vector<uint64_t> Ranked(uint32_t view) {
    std::vector<std::pair<int64_t, uint64_t>> rated;
    auto add = [&](uint64_t xuid, const Stats& stats) {
        if (stats.contains(view)) rated.push_back({int64_t(Stat(view, kColumnRating, &stats).bits), xuid});
    };
    add(Xuid(), g_stats);
    for (const Player& p : g_others) add(p.xuid, p.stats);
    std::stable_sort(rated.begin(), rated.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<uint64_t> out;
    for (const auto& player : rated) out.push_back(player.second);
    return out;
}

// where a player is in that list, its size when not there
size_t PlaceOf(const std::vector<uint64_t>& ranked, uint64_t xuid) {
    return size_t(std::find(ranked.begin(), ranked.end(), Ours(xuid) ? Xuid() : xuid) - ranked.begin());
}

void PutString(Space& space, uint32_t data, const char* text) {
    uint32_t bytes = uint32_t(std::strlen(text) + 1) * 2;
    uint32_t at = space.Take(bytes);
    W8(data + kDataType, kUnicode);
    if (!at) return;
    for (uint32_t i = 0; i < bytes / 2; i++) W16(at + i * 2, uint8_t(text[i]));
    W32(data + kDataValue, bytes);
    W32(data + kDataValue + 4, at);
}

void PutColumn(Space& space, uint32_t column, uint32_t view, uint16_t attribute, uint32_t rank, uint64_t xuid) {
    W16(column, attribute);
    uint32_t data = column + kColumnData;
    if (attribute == kColumnGamertag) {
        PutString(space, data, NameOf(xuid).c_str());
        return;
    }
    Value v = attribute == kColumnRank ? Value{kInt32, rank} : Stat(view, attribute, StatsOf(xuid));
    W8(data + kDataType, v.type);
    if (v.type == kInt32 || v.type == kFloat) W32(data + kDataValue, uint32_t(v.bits));
    else W64(data + kDataValue, v.bits);
}

// rank 0 for a player who is not on the leaderboard
void PutRow(Space& space, uint32_t row, uint32_t spec, uint32_t rank, uint64_t xuid) {
    uint32_t view = R32(spec);
    uint32_t count = R32(spec + 4);
    W64(row, xuid);
    W32(row + kRowRank, rank);
    W64(row + kRowRating, Stat(view, kColumnRating, StatsOf(xuid)).bits);
    std::string name = NameOf(xuid);
    std::memcpy(HostPtr(row + kRowGamertag), name.c_str(), std::min<size_t>(name.size() + 1, kGamertagChars));
    uint32_t columns = space.Take(count * kColumnSize);
    if (!columns) return;
    W32(row + kRowColumnCount, count);
    W32(row + kRowColumns, columns);
    for (uint32_t i = 0; i < count; i++)
        PutColumn(space, columns + i * kColumnSize, view, R16(spec + kSpecColumns + i * 2), rank, xuid);
}

// XUSER_STATS_READ_RESULTS at the space's start: a view per spec, a row per XUID
void PutResults(Space& space, uint32_t specs, uint32_t spec_count, const std::vector<uint64_t>& xuids) {
    uint32_t results = space.Take(kResultsSize);
    uint32_t views = space.Take(spec_count * kViewSize);
    if (!results || !views) return;
    W32(results, spec_count);
    W32(results + 4, views);
    for (uint32_t i = 0; i < spec_count; i++) {
        uint32_t spec = specs + i * kSpecSize;
        uint32_t view = views + i * kViewSize;
        uint32_t rows = space.Take(uint32_t(xuids.size()) * kRowSize);
        std::vector<uint64_t> ranked = Ranked(R32(spec));
        W32(view, R32(spec));
        W32(view + 4, uint32_t(ranked.size()));
        if (!rows) continue;
        W32(view + 8, uint32_t(xuids.size()));
        W32(view + 12, rows);
        for (size_t r = 0; r < xuids.size(); r++) {
            size_t place = PlaceOf(ranked, xuids[r]);
            uint32_t rank = place < ranked.size() ? uint32_t(place) + 1 : 0;
            PutRow(space, rows + uint32_t(r) * kRowSize, spec, rank, xuids[r]);
        }
    }
}

uint32_t ReadStats(uint32_t args) {
    std::vector<uint64_t> xuids;
    for (uint32_t i = 0; i < R32(args + 4); i++) xuids.push_back(R64(R32(args + 8) + i * 8));
    uint32_t results = R32(args + 24);
    Space space{results, results + R32(args + 20)};
    PutResults(space, R32(args + 16), R32(args + 12), xuids);
    return kErrorSuccess;
}

// a leaderboard enumerator's one item points into a block it frees with it
struct StatsEnumerator : Enumerator {
    uint32_t block = 0;
    ~StatsEnumerator() override {
        if (block) mem::FreeSystem(block);
    }
};

}  // namespace

bool StatsMessage(uint32_t message, uint32_t args, uint32_t& result) {
    if (message != kMsgWriteStats && message != kMsgReadStats) return false;
    std::lock_guard lock(g_lock);
    Load();
    result = message == kMsgWriteStats ? WriteStats(args) : ReadStats(args);
    return true;
}

void UseStatsFile(const std::string& path) {
    {
        std::lock_guard lock(g_lock);
        g_file = path.empty() ? DefaultFile() : path;
        g_loaded = false;
    }
    ShareStats();
}

void ShareStats() {
    if (!OnLive()) return;
    std::lock_guard lock(g_lock);
    Load();
    Share();
}

void TakeStats(uint32_t address, const Bytes& sent) {
    std::lock_guard lock(g_lock);
    Load();
    Reader reader(sent);
    uint8_t kind = reader.Get<uint8_t>();
    Player p = GetPlayer(reader);
    if (!reader.Ok()) return;
    Check(p.stats);
    p.address = address;
    if (kind == kBoards) TakeBoards(std::move(p));
    if (kind == kResults && Ours(p.xuid) && HostedBy(address)) AddResults(p.stats, Writer::Host);
}

void MatchStarted() { g_writer = Writer::Nobody; }

}  // namespace xam

namespace kernel {

using namespace xam;

// (title, by rank, rank or XUID, rows, spec count, specs, buffer size out, handle out): the first spec's leaderboard
// from a rank on, or with a player in the middle
XAM_EXPORT(0x2F7, XamUserCreateStatsEnumerator) {
    constexpr uint32_t kTextBytes = 64;  // the gamertag column's text, room for each
    bool by_rank = a[1] != 0;
    uint64_t key = a.Wide(2);
    uint32_t specs = a[5];
    uint32_t spec_count = a[4];
    std::lock_guard lock(g_lock);
    Load();
    std::vector<uint64_t> xuids;
    if (spec_count) xuids = Ranked(R32(specs));
    size_t place = by_rank ? std::max<uint64_t>(key, 1) - 1 : PlaceOf(xuids, key);
    size_t rows = a[3];
    size_t first = std::min(by_rank || place == xuids.size() ? place : place - std::min(place, rows / 2), xuids.size());
    xuids = {xuids.begin() + first, xuids.begin() + std::min(first + rows, xuids.size())};
    uint32_t bytes = kResultsSize + spec_count * kViewSize;
    for (uint32_t i = 0; i < spec_count; i++)
        bytes += uint32_t(xuids.size()) * (kRowSize + R32(specs + i * kSpecSize + 4) * (kColumnSize + kTextBytes));
    auto e = std::make_shared<StatsEnumerator>();
    e->block = mem::AllocSystem(bytes);
    Space space{e->block, e->block + bytes};
    PutResults(space, specs, spec_count, xuids);
    e->item_size = kResultsSize;
    e->items.push_back(std::vector<uint8_t>(static_cast<uint8_t*>(HostPtr(e->block)),
                                            static_cast<uint8_t*>(HostPtr(e->block)) + kResultsSize));
    if (a[6]) W32(a[6], kResultsSize);
    W32(a[7], NewEnumerator(e));
    return kErrorSuccess;
}

}  // namespace kernel
