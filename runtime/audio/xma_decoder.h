#pragma once
#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace audio {

// XMA to PCM through libavcodec's WMA Pro decoder, each frame out once it is whole, the stream carried across packets
// as on the console; silence where FFmpeg's libraries are missing
class XmaDecoder {
public:
    static constexpr uint32_t kPacketBytes = 2048;
    static constexpr uint32_t kFrameSamples = 512;
    static constexpr uint32_t kSubframeSamples = 128;
    // libavcodec gives a sample this much later than the console's decoder, by whose count loops and starts go
    static constexpr uint32_t kLate = 192;
    // a loop to a sound's first frame, silent up to there, has the end die away over its start for this long
    static constexpr uint32_t kTail = 128;

    // channels in streams of two, an odd one last
    XmaDecoder(uint32_t rate, uint32_t channels);
    ~XmaDecoder();
    // one XMA packet; the frames it completes, 16 bit and interleaved, appended to pcm
    void Packet(const uint8_t* packet, std::vector<int16_t>& pcm);
    // the last frame's late samples and its tail, appended to pcm: they come with the frame after it, which is looked
    // up in the packets that follow (null without any); those still have to be given to Packet
    void Finish(const uint8_t* next, uint32_t bytes, std::vector<int16_t>& pcm);
    // what sounds on over the start of a loop from end back to start, samples of the pcm by the console's count
    static std::vector<int16_t> TailAt(const std::vector<int16_t>& pcm, uint32_t end, uint32_t start,
                                       uint32_t channels);
    // the next packet does not follow the last one: the frame left open is dropped
    void Jump();
    // another sound begins, nothing of the last one is left
    void Restart();
    // loop points are bits into a buffer: the number of the frame that starts there, in the buffer's first stream
    static uint32_t FrameAt(const uint8_t* buffer, uint32_t bytes, uint32_t bit);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// a tail on top of the samples at out
template <typename Samples>
void AddTail(const std::vector<int16_t>& tail, Samples out) {
    for (int16_t t : tail) {
        *out = int16_t(std::clamp(*out + t, -32768, 32767));
        ++out;
    }
}

}  // namespace audio
