#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "xex/xex.h"

namespace xex {

// An STFS package (CON, LIVE or PIRS), the container arcade games, title updates and downloadable content come in. Read
// only packages keep each file in consecutive blocks, the only layout read here.

// a package's files, read from it as they are wanted
class PackageReader {
public:
    static constexpr uint16_t kRoot = 0xFFFF;
    struct Entry {
        std::string name;
        uint64_t at = 0;  // in the package's data, which leaves out the hash tables between its blocks
        uint32_t size = 0;
        uint16_t parent = kRoot;  // its folder's place in entries
        bool folder = false;
    };
    // the bytes read from a position in the package file
    using Source = std::function<uint32_t(uint64_t at, void* out, uint32_t len)>;

    bool Open(Source source, std::string& error);
    uint32_t Read(uint64_t at, void* out, uint32_t len) const;  // from the package's data, short at the file's end

    uint32_t title_id = 0;
    std::vector<Entry> entries;

private:
    uint64_t FilePosition(uint64_t block) const;

    Source source_;
    uint64_t start_ = 0;   // of the first hash table
    uint64_t tables_ = 1;  // copies of each hash table
};

// a whole package in memory
struct Package {
    struct File {
        std::string name;  // inside a folder as "folder\name"
        std::vector<uint8_t> data;
    };
    uint32_t title_id = 0;
    std::vector<File> files;

    bool Load(const std::vector<uint8_t>& file, std::string& error);
    const File* Find(const std::string& name) const;  // any case
};

// a package's content type
constexpr uint32_t kMarketplaceContent = 0x2;  // downloadable content
constexpr uint32_t kInstallerContent = 0xB0000;  // as title updates come
constexpr uint32_t kArcadeTitle = 0xD0000;  // an Xbox Live Arcade game

// the header fields read without loading the package
struct PackageInfo {
    uint32_t content_type = 0;
    uint32_t title_id = 0;
    std::string content_id;    // hex, the file name it is installed under
    std::string display_name;  // in the first language
    uint32_t license = 0;      // the bits its licences give, 1 the full version; none on a trial
};

// a name that stays in its folder on the host: no path, no drive, and not only the dots and spaces Windows drops
bool PlainName(const std::string& name);
bool IsPackage(const uint8_t* p, size_t size);  // by its magic
bool ReadPackageInfo(const std::filesystem::path& path, PackageInfo& info);
bool ReadPackageInfo(const std::vector<uint8_t>& package, PackageInfo& info);
std::vector<std::filesystem::path> PackagesIn(const std::filesystem::path& dir);  // sorted by name
// the arcade games in dir, and in the folders a console keeps them in: <title id>\000D0000
std::vector<std::filesystem::path> ArcadeGamesIn(const std::filesystem::path& dir);
// a game's file, or when it is missing the one an arcade game in its folder holds under that name
bool ReadGameFile(const std::filesystem::path& path, std::vector<uint8_t>& out);

// the update's patch for xex_name (default.xex takes default.xexp) applied to img
bool ApplyUpdate(const Package& update, const std::string& xex_name, Image& img, std::string& error);

}  // namespace xex
