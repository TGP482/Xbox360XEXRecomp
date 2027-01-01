#include "audio/xma_file.h"

#include <algorithm>
#include <cstring>

#include "audio/resampler.h"
#include "audio/xaudio2.h"
#include "audio/xma_decoder.h"

namespace audio {

namespace {

using Bytes = std::span<const uint8_t>;

constexpr size_t kChunkHead = 8;  // a chunk's name and size
constexpr size_t kRiffHead = 12;

// in the fmt chunk, an XMA2WAVEFORMATEX
constexpr size_t kFormatBytes = 52;
constexpr uint16_t kXma2 = 0x166;
constexpr size_t kChannelCount = 2;
constexpr size_t kRate = 4;
constexpr size_t kPlayBegin = 32;
constexpr size_t kPlayLength = 36;

template <typename T>
T Get(Bytes b, size_t at) {
    T v;
    std::memcpy(&v, &b[at], sizeof(v));
    return v;
}

Bytes Chunk(Bytes file, const char* name) {
    for (size_t at = kRiffHead; at + kChunkHead <= file.size();) {
        size_t size = Get<uint32_t>(file, at + 4);
        size_t from = at + kChunkHead;
        if (size > file.size() - from) break;
        if (!std::memcmp(&file[at], name, 4)) return file.subspan(from, size);
        at = from + size + size % 2;
    }
    return {};
}

}  // namespace

std::vector<float> ReadXma(Bytes file) {
    if (file.size() < kRiffHead || std::memcmp(file.data(), "RIFF", 4)) return {};
    Bytes format = Chunk(file, "fmt ");
    Bytes data = Chunk(file, "data");
    if (format.size() < kFormatBytes || Get<uint16_t>(format, 0) != kXma2) return {};
    uint32_t channels = Get<uint16_t>(format, kChannelCount);
    uint32_t rate = Get<uint32_t>(format, kRate);
    if (channels < 1 || channels > 2 || !rate) return {};

    std::vector<int16_t> pcm;
    XmaDecoder xma(rate, channels);
    for (; data.size() >= XmaDecoder::kPacketBytes; data = data.subspan(XmaDecoder::kPacketBytes))
        xma.Packet(data.data(), pcm);
    xma.Finish(nullptr, 0, pcm);

    size_t frames = pcm.size() / channels;
    size_t begin = std::min(frames, size_t(XmaDecoder::kLate) + Get<uint32_t>(format, kPlayBegin));
    frames -= begin;
    if (uint32_t length = Get<uint32_t>(format, kPlayLength)) frames = std::min(frames, size_t(length));
    constexpr size_t kSilence = 128;  // pushes the last samples out of the resampler
    std::vector<float> in((frames + kSilence) * 2);
    for (size_t i = 0; i < frames * 2; i++) in[i] = float(pcm[(begin + i / 2) * channels + i % channels]) / 32768;

    Resampler resampler(rate, kOutputRate, 2);
    std::vector<float> out(size_t(resampler.Most(uint32_t(frames + kSilence))) * 2);
    out.resize(size_t(resampler.Process(in.data(), uint32_t(frames + kSilence), out.data())) * 2);
    return out;
}

}  // namespace audio
