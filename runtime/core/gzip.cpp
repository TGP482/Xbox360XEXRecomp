#include "core/gzip.h"

#include <array>

namespace {

struct Bits {
    const uint8_t* p;
    const uint8_t* end;
    uint32_t held = 0;
    uint32_t count = 0;
    bool bad = false;

    uint32_t Take(uint32_t n) {
        while (count < n) {
            if (p == end) {
                bad = true;
                return 0;
            }
            held |= uint32_t(*p++) << count;
            count += 8;
        }
        uint32_t v = held & ((1u << n) - 1);
        held >>= n;
        count -= n;
        return v;
    }
};

constexpr uint32_t kMaxLength = 15;

// a canonical Huffman code: how many codes each length has, the symbols in code order
struct Code {
    uint16_t counts[kMaxLength + 1] = {};
    uint16_t symbols[288] = {};

    // false when more codes than the lengths leave room for
    bool Make(const uint8_t* lengths, uint32_t n) {
        *this = {};
        for (uint32_t i = 0; i < n; i++) counts[lengths[i]]++;
        counts[0] = 0;
        int left = 1;
        uint16_t at[kMaxLength + 2] = {};
        for (uint32_t l = 1; l <= kMaxLength; l++) {
            left = left * 2 - counts[l];
            if (left < 0) return false;
            at[l + 1] = uint16_t(at[l] + counts[l]);
        }
        for (uint32_t i = 0; i < n; i++)
            if (lengths[i]) symbols[at[lengths[i]]++] = uint16_t(i);
        return true;
    }

    uint32_t Read(Bits& b) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (uint32_t l = 1; l <= kMaxLength; l++) {
            code |= int(b.Take(1));
            if (b.bad) return 0;
            if (code - counts[l] < first) return symbols[index + (code - first)];
            index += counts[l];
            first = (first + counts[l]) * 2;
            code *= 2;
        }
        b.bad = true;
        return 0;
    }
};

bool ReadCodes(Bits& b, Code& literals, Code& distances) {
    constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint32_t literal_count = b.Take(5) + 257;
    uint32_t distance_count = b.Take(5) + 1;
    uint32_t length_count = b.Take(4) + 4;
    if (b.bad || literal_count > 286 || distance_count > 30) return false;
    uint8_t lengths[320] = {};
    for (uint32_t i = 0; i < length_count; i++) lengths[kOrder[i]] = uint8_t(b.Take(3));
    Code code;
    if (b.bad || !code.Make(lengths, 19)) return false;
    for (uint32_t i = 0; i < literal_count + distance_count;) {
        uint32_t s = code.Read(b);
        uint32_t repeat = 1;
        uint8_t length = uint8_t(s);
        if (s == 16) {
            if (!i) return false;
            length = lengths[i - 1];
            repeat = 3 + b.Take(2);
        } else if (s == 17) {
            length = 0;
            repeat = 3 + b.Take(3);
        } else if (s == 18) {
            length = 0;
            repeat = 11 + b.Take(7);
        }
        if (b.bad || i + repeat > literal_count + distance_count) return false;
        while (repeat--) lengths[i++] = length;
    }
    return literals.Make(lengths, literal_count) && distances.Make(lengths + literal_count, distance_count);
}

void FixedCodes(Code& literals, Code& distances) {
    uint8_t lengths[288];
    for (uint32_t i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    literals.Make(lengths, 288);
    for (uint32_t i = 0; i < 30; i++) lengths[i] = 5;
    distances.Make(lengths, 30);
}

bool Block(Bits& b, const Code& literals, const Code& distances, std::vector<uint8_t>& out, size_t most) {
    constexpr uint16_t kLengths[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                       31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    constexpr uint8_t kLengthBits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    constexpr uint16_t kDistances[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                         193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    for (;;) {
        uint32_t s = literals.Read(b);
        if (b.bad) return false;
        if (s == 256) return true;
        if (s < 256) {
            if (out.size() == most) return false;
            out.push_back(uint8_t(s));
            continue;
        }
        if (s > 285) return false;
        uint32_t length = kLengths[s - 257] + b.Take(kLengthBits[s - 257]);
        uint32_t d = distances.Read(b);
        if (b.bad || d > 29) return false;
        uint32_t distance = kDistances[d] + b.Take(d < 4 ? 0 : d / 2 - 1);
        if (b.bad || distance > out.size() || length > most - out.size()) return false;
        while (length--) out.push_back(out[out.size() - distance]);
    }
}

bool Inflate(Bits& b, std::vector<uint8_t>& out, size_t most) {
    Code literals;
    Code distances;
    for (bool last = false; !last;) {
        last = b.Take(1);
        uint32_t kind = b.Take(2);
        if (b.bad || kind == 3) return false;
        if (kind == 0) {
            // stored: from the next whole byte, its length and the length's complement
            b.held = b.count = 0;
            if (b.end - b.p < 4) return false;
            uint32_t length = b.p[0] | b.p[1] << 8;
            if ((length ^ 0xFFFF) != uint32_t(b.p[2] | b.p[3] << 8)) return false;
            b.p += 4;
            if (size_t(b.end - b.p) < length || length > most - out.size()) return false;
            out.insert(out.end(), b.p, b.p + length);
            b.p += length;
            continue;
        }
        if (kind == 1) FixedCodes(literals, distances);
        else if (!ReadCodes(b, literals, distances)) return false;
        if (!Block(b, literals, distances, out, most)) return false;
    }
    return true;
}

uint32_t Crc32(const std::vector<uint8_t>& data) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            t[i] = i;
            for (int k = 0; k < 8; k++) t[i] = t[i] >> 1 ^ (t[i] & 1 ? 0xEDB88320u : 0);
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (uint8_t v : data) c = c >> 8 ^ table[(c ^ v) & 0xFF];
    return ~c;
}

uint32_t Adler32(const std::vector<uint8_t>& data) {
    constexpr uint32_t kPrime = 65521;
    uint32_t a = 1;
    uint32_t b = 0;
    for (uint8_t v : data) {
        a = (a + v) % kPrime;
        b = (b + a) % kPrime;
    }
    return b << 16 | a;
}

}  // namespace

bool Gunzip(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t most) {
    out.clear();
    const uint8_t* end = p + n;
    if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8 || p[3] & 0xE0) return false;
    uint8_t flags = p[3];
    p += 10;
    if (flags & 4) {  // extra field
        size_t size = p[0] | p[1] << 8;
        if (size_t(end - p) < size + 2) return false;
        p += size + 2;
    }
    for (uint8_t text : {8, 16}) {  // file name, comment
        if (!(flags & text)) continue;
        while (p != end && *p) p++;
        if (p == end) return false;
        p++;
    }
    if (flags & 2) {  // header checksum
        if (end - p < 2) return false;
        p += 2;
    }
    Bits b{p, end};
    if (!Inflate(b, out, most)) return false;
    // whole bytes read ahead belong to the trailer
    p = b.p - b.count / 8;
    if (end - p < 8) return false;
    auto word = [](const uint8_t* q) {
        return uint32_t(q[0]) | uint32_t(q[1]) << 8 | uint32_t(q[2]) << 16 | uint32_t(q[3]) << 24;
    };
    return word(p) == Crc32(out) && word(p + 4) == uint32_t(out.size());
}

bool Unzip(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t most) {
    constexpr size_t kHeader = 30;
    out.clear();
    if (n < kHeader || p[0] != 'P' || p[1] != 'K' || p[2] != 3 || p[3] != 4) return false;
    auto half = [&](size_t at) { return uint32_t(p[at]) | uint32_t(p[at + 1]) << 8; };
    auto word = [&](size_t at) { return half(at) | half(at + 2) << 16; };
    bool encrypted = half(6) & 1;
    bool deflated = half(8) == 8;
    size_t data = kHeader + half(26) + half(28);  // past the name and the extra field
    if (encrypted || !deflated || data > n) return false;
    Bits b{p + data, p + n};
    if (!Inflate(b, out, most)) return false;
    bool checks_follow = half(6) & 8;  // left at 0 in the header
    return checks_follow || (word(14) == Crc32(out) && word(22) == uint32_t(out.size()));
}

bool Unzlib(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t most) {
    constexpr size_t kHeader = 2;
    constexpr size_t kTrailer = 4;
    out.clear();
    if (n < kHeader + kTrailer) return false;
    bool deflated = (p[0] & 15) == 8 && (p[0] << 8 | p[1]) % 31 == 0;
    bool needs_dictionary = p[1] & 32;
    if (!deflated || needs_dictionary) return false;
    const uint8_t* end = p + n;
    Bits b{p + kHeader, end};
    if (!Inflate(b, out, most)) return false;
    // whole bytes read ahead belong to the trailer
    p = b.p - b.count / 8;
    if (end - p < ptrdiff_t(kTrailer)) return false;
    uint32_t sum = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
    return sum == Adler32(out);
}
