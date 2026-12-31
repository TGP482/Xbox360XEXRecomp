#include "core/lzma.h"

#include <algorithm>

namespace {

constexpr size_t kHeader = 5;  // the properties and the dictionary size
constexpr size_t kStart = 5;   // a zero, then the range decoder's first word
constexpr uint32_t kStates = 12;
constexpr uint32_t kLiteralStates = 7;  // those after a literal
constexpr uint32_t kMinMatch = 2;

using Prob = uint16_t;
constexpr uint32_t kProbBits = 11;
constexpr uint32_t kAdapt = 5;

template <size_t N>
struct Probs {
    Prob p[N];
    Probs() { std::fill(p, p + N, Prob(1 << (kProbBits - 1))); }
    Prob& operator[](size_t i) { return p[i]; }
};

struct Range {
    const uint8_t* p;
    const uint8_t* end;
    uint32_t range = 0xFFFFFFFF;
    uint32_t code = 0;
    bool over = false;  // read past the end

    void Refill() {
        if (range >> 24) return;
        over = over || p == end;
        code = code << 8 | (over ? 0 : *p++);
        range <<= 8;
    }

    uint32_t Bit(Prob& prob) {
        Refill();
        uint32_t bound = (range >> kProbBits) * prob;
        if (code < bound) {
            range = bound;
            prob = Prob(prob + (((1 << kProbBits) - prob) >> kAdapt));
            return 0;
        }
        range -= bound;
        code -= bound;
        prob = Prob(prob - (prob >> kAdapt));
        return 1;
    }

    // n bits as likely 0 as 1, the highest first
    uint32_t Direct(uint32_t n) {
        uint32_t v = 0;
        while (n--) {
            Refill();
            range >>= 1;
            uint32_t bit = code >= range;
            if (bit) code -= range;
            v = v << 1 | bit;
        }
        return v;
    }

    // n bits through a tree, the highest first
    uint32_t Tree(Prob* tree, uint32_t n) {
        uint32_t at = 1;
        for (uint32_t i = 0; i < n; i++) at = at << 1 | Bit(tree[at]);
        return at - (1u << n);
    }

    // the same, the lowest first
    uint32_t LowTree(Prob* tree, uint32_t n) {
        uint32_t at = 1;
        uint32_t v = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t bit = Bit(tree[at]);
            at = at << 1 | bit;
            v |= bit << i;
        }
        return v;
    }
};

struct Length {
    Probs<2> choice;
    Probs<16 * 8> low;
    Probs<16 * 8> mid;
    Probs<256> high;

    uint32_t Read(Range& r, uint32_t place) {
        if (!r.Bit(choice[0])) return r.Tree(&low[place * 8], 3);
        if (!r.Bit(choice[1])) return 8 + r.Tree(&mid[place * 8], 3);
        return 16 + r.Tree(&high[0], 8);
    }
};

struct Decoder {
    Range r;
    uint32_t context_bits;  // of the byte before, for a literal
    uint32_t literal_mask;
    uint32_t place_mask;
    std::vector<Prob> literals;
    Probs<kStates * 16> match;
    Probs<kStates> repeat;
    Probs<kStates> repeat_older;
    Probs<kStates> repeat_third;
    Probs<kStates> repeat_fourth;
    Probs<kStates * 16> repeat_long;
    Probs<4 * 64> slots;
    Probs<128> near_bits;
    Probs<16> low_bits;
    Length match_length;
    Length repeat_length;
    uint32_t distances[4] = {};  // the last ones less 1, the newest first
    uint32_t state = 0;

    Decoder(const uint8_t* p, size_t n)
        : r{p + kHeader + 1, p + n}, context_bits(p[0] % 9), literal_mask((1u << (p[0] / 9 % 5)) - 1),
          place_mask((1u << (p[0] / 45)) - 1),
          literals(size_t(0x300) * (literal_mask + 1) << context_bits, Prob(1 << (kProbBits - 1))) {
        for (int i = 0; i < 4; i++) r.code = r.code << 8 | *r.p++;
    }

    uint8_t Literal(const std::vector<uint8_t>& out) {
        uint32_t before = out.empty() ? 0 : out.back();
        size_t context = (out.size() & literal_mask) << context_bits | before >> (8 - context_bits);
        Prob* probs = &literals[context * 0x300];
        uint32_t at = 1;
        if (state >= kLiteralStates) {
            // the byte the last match would have gone on with guides it until they differ
            uint32_t guide = out[out.size() - distances[0] - 1];
            while (at < 0x100) {
                uint32_t expected = guide >> 7 & 1;
                guide <<= 1;
                uint32_t bit = r.Bit(probs[(1 + expected) << 8 | at]);
                at = at << 1 | bit;
                if (bit != expected) break;
            }
        }
        while (at < 0x100) at = at << 1 | r.Bit(probs[at]);
        return uint8_t(at);
    }

    uint32_t Distance(uint32_t length) {
        constexpr uint32_t kLowBits = 4;
        uint32_t slot = r.Tree(&slots[std::min(length, 3u) * 64], 6);
        if (slot < 4) return slot;
        uint32_t bits = (slot >> 1) - 1;
        uint32_t base = (2 | (slot & 1)) << bits;
        if (slot < 14) return base + r.LowTree(&near_bits[base - slot], bits);
        base += r.Direct(bits - kLowBits) << kLowBits;
        return base + r.LowTree(&low_bits[0], kLowBits);
    }

    // moves the i-th last distance to the front
    void Use(uint32_t i) { std::rotate(distances, distances + i, distances + i + 1); }

    // a match's length, 0 for one byte of the last distance's
    uint32_t Match(uint32_t place) {
        bool after_literal = state < kLiteralStates;
        if (!r.Bit(repeat[state])) {
            uint32_t length = match_length.Read(r, place);
            Use(3);
            distances[0] = Distance(length);
            state = after_literal ? 7 : 10;
            return length + kMinMatch;
        }
        if (!r.Bit(repeat_older[state])) {
            if (!r.Bit(repeat_long[state * 16 + place])) {
                state = after_literal ? 9 : 11;
                return 1;
            }
        } else if (!r.Bit(repeat_third[state])) {
            Use(1);
        } else {
            Use(2 + r.Bit(repeat_fourth[state]));
        }
        uint32_t length = repeat_length.Read(r, place);
        state = after_literal ? 8 : 11;
        return length + kMinMatch;
    }

    void Run(std::vector<uint8_t>& out, size_t most) {
        while (out.size() < most) {
            uint32_t place = uint32_t(out.size()) & place_mask;
            if (!r.Bit(match[state * 16 + place])) {
                uint8_t v = Literal(out);
                if (r.over) return;
                out.push_back(v);
                state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
                continue;
            }
            uint32_t length = Match(place);
            // the end mark's distance is past any output too
            if (r.over || distances[0] >= out.size()) return;
            length = uint32_t(std::min<size_t>(length, most - out.size()));
            while (length--) out.push_back(out[out.size() - distances[0] - 1]);
        }
    }
};

}  // namespace

bool IsLzma(const uint8_t* p, size_t n) {
    constexpr uint8_t kUsual = 0x5D;  // 3 context bits, 2 position bits
    if (n <= kHeader + kStart || p[0] != kUsual || p[1] || p[2] || p[4] || p[kHeader]) return false;
    return p[3] && !(p[3] & (p[3] - 1));  // a dictionary of 64 KB to 8 MB
}

bool Unlzma(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t most) {
    out.clear();
    if (!IsLzma(p, n)) return false;
    Decoder(p, n).Run(out, most);
    return !out.empty();
}
