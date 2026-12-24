#pragma once
#include <cstdint>

// XMA contexts for the playback library titles link (runtime/xdk/xma.cpp), which on the console drives the decoder
// itself. One decodes while it is enabled, as far as its input and free output allow
namespace kernel::xma {

struct Output {
    uint32_t buffer;  // a ring
    uint32_t blocks;  // of 256 bytes
    uint32_t channels;
    uint32_t rate;  // 0 to 3: 24000, 32000, 44100, 48000
};

uint32_t Open(const Output& output);  // the context, 0 when it can't be made
void Close(uint32_t context);
void Enable(uint32_t context, bool on);
bool TakesInput(uint32_t context);
bool Submit(uint32_t context, uint32_t data, uint32_t packets);  // false while both input buffers hold data
bool Idle(uint32_t context);                                     // nothing is left to decode
uint32_t Available(uint32_t context);                            // bytes decoded and not consumed
// takes up to that many bytes, no further than the ring's end; returns how many, and where they are
uint32_t Consume(uint32_t context, uint32_t bytes, uint32_t& at);
void Flush(uint32_t context);               // empties input and output, the next data is another sound
void Seek(uint32_t context, uint32_t bits);  // in the input buffer being read

}  // namespace kernel::xma
