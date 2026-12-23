#pragma once

#include <cstdint>
#include <vector>

namespace audio {

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;

bool Start();
void Stop();

// Appends interleaved stereo samples.  `count` is the number of int16 values,
// not frames.  Drops the tail if the ring is full rather than blocking.
void Push(const int16_t *samples, int count);

// Blocks until the ring has room for roughly one emulated frame of audio.  This is
// what paces the emulation thread.
void WaitForRoom();

// Plays `samples` (interleaved stereo) once, mixed over the emulator's sound.
// Call once; the samples are kept until the app ends.
void PlayOnce(std::vector<int16_t> samples);

// Releases anyone blocked in WaitForRoom, for shutdown.
void WakeAll();

} // namespace audio
