#pragma once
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

    // channels in streams of two, an odd one last
    XmaDecoder(uint32_t rate, uint32_t channels);
    ~XmaDecoder();
    // one XMA packet; the frames it completes, 16 bit and interleaved, appended to pcm
    void Packet(const uint8_t* packet, std::vector<int16_t>& pcm);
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

}  // namespace audio
