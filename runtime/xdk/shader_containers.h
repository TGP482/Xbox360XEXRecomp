#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "core/gzip.h"
#include "core/lzma.h"

namespace d3d {

// where an XDK build's shader containers keep things (its layout.toml), all ones what it lacks
struct ContainerLayout {
    static constexpr uint32_t kNone = 0xFFFFFFFF;
    uint32_t magic = kNone;  // without its low byte, 1 for a vertex shader
    uint32_t info = kNone;
    uint32_t code_size = kNone;  // in the container, else in its info
    uint32_t info_code = kNone;
    uint32_t info_code_size = kNone;

    bool operator==(const ContainerLayout&) const = default;
};

struct ContainedShader {
    bool vertex = false;
    std::vector<uint32_t> code;
};

// calls add for each container in the bytes, as ReadContainer reads one in memory (d3d9.cpp)
template <class Add>
void EachContainer(const std::vector<uint8_t>& bytes, const ContainerLayout& l, Add add) {
    if (l.magic == l.kNone || l.info == l.kNone) return;
    constexpr uint32_t kMaxBytes = 0x100000;
    auto be = [&](uint64_t at) -> uint32_t {
        if (at + 4 > bytes.size()) return 0;
        const uint8_t* p = &bytes[at];
        return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    };
    const uint32_t magic = l.magic << 8;
    for (uint64_t c = 0; c + 4 <= bytes.size(); c++) {
        if (bytes[c] != uint8_t(magic >> 24) || (be(c) & ~1u) != magic) continue;
        uint32_t virtual_size = be(c + 4);
        uint32_t info_at = be(c + l.info);
        if (virtual_size > kMaxBytes || info_at >= virtual_size) continue;
        uint64_t info = c + info_at;
        uint64_t code_at = c + virtual_size;
        uint32_t code_bytes = 0;
        if (l.info_code != l.kNone) {
            code_at += be(info + l.info_code);
            code_bytes = be(info + l.info_code_size);
        } else {
            code_bytes = be(c + l.code_size);
        }
        if (!code_bytes || code_bytes % 4 || code_bytes > kMaxBytes || code_at + code_bytes > bytes.size()) continue;
        ContainedShader s;
        s.vertex = be(c) & 1;
        s.code.resize(code_bytes / 4);
        for (size_t i = 0; i < s.code.size(); i++) s.code[i] = be(code_at + i * 4);
        add(std::move(s));
    }
}

// calls visit with a file or an image, then with each gzip member, compressed zip file and LZMA stream in it unpacked
template <class Visit>
void EachPart(const std::vector<uint8_t>& bytes, Visit visit) {
    constexpr size_t kMaxUnpacked = 64 << 20;
    visit(bytes);
    // archives compress each file on its own (.farc, .pak, .dat)
    std::vector<uint8_t> member;
    for (size_t at = 0; at < bytes.size(); at++) {
        const uint8_t* p = &bytes[at];
        size_t left = bytes.size() - at;
        if (IsLzma(p, left)) {
            // one ends where the next starts at the latest
            size_t n = 1;
            while (n < left && !IsLzma(p + n, left - n)) n++;
            if (Unlzma(p, n, member, kMaxUnpacked)) visit(member);
            continue;
        }
        if (*p != 0x1F && *p != 'P') continue;
        if (Gunzip(p, left, member, kMaxUnpacked) || Unzip(p, left, member, kMaxUnpacked)) visit(member);
    }
}

}  // namespace d3d
