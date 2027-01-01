// What the linked players send each other, as bytes.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "xam/system_ui.h"

namespace xam {

using Bytes = std::vector<uint8_t>;

inline uint16_t Be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t Be32(const uint8_t* p) { return uint32_t(Be16(p)) << 16 | Be16(p + 2); }
inline uint64_t Be64(const uint8_t* p) { return uint64_t(Be32(p)) << 32 | Be32(p + 4); }

template <class T>
void Put(Bytes& out, const T& value) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(T));
}

// a player's name as they sent it, without what a title could take for a line end or a format
inline std::string SentName(std::span<const uint8_t> sent) {
    std::string name(sent.begin(), sent.end());
    std::erase_if(name, [](char c) { return uint8_t(c) < ' ' || c == '%'; });
    name.resize(std::min(name.size(), kMaxGamertag));
    return name;
}

// what another player sent, so it can be anything
class Reader {
public:
    explicit Reader(std::span<const uint8_t> left) : left_(left) {}
    bool Ok() const { return ok_; }
    bool More() const { return ok_ && !left_.empty(); }

    Bytes Take(size_t size) {
        ok_ = ok_ && size <= left_.size();
        if (!ok_) return {};
        Bytes out(left_.begin(), left_.begin() + size);
        left_ = left_.subspan(size);
        return out;
    }

    template <class T>
    T Get() {
        T value{};
        Bytes bytes = Take(sizeof(T));
        if (ok_) std::memcpy(&value, bytes.data(), sizeof(T));
        return value;
    }

private:
    std::span<const uint8_t> left_;
    bool ok_ = true;
};

}  // namespace xam
