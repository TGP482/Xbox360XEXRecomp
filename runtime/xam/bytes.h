// What the linked players send each other, as bytes.
#pragma once
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace xam {

using Bytes = std::vector<uint8_t>;

template <class T>
void Put(Bytes& out, const T& value) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(T));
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
