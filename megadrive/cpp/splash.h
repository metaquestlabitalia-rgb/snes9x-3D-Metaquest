#pragma once

#include <cstdint>
#include <vector>

// The opening title: "RETRO 16-BIT VR" with the console's name under it,
// floating in front of the player while a short sound plays, then gone.
namespace splash {

// Unpacks the logo.  False if it cannot be, in which case there is no title.
bool Load();

int Width();
int Height();

// How long the whole thing lasts, in seconds.
constexpr float kDuration = 4.5f;

// Draws the title as it looks `seconds` after it started, into `rgba`
// (Width() x Height(), premultiplied alpha, bottom row first).  False once it is over.
bool Compose(float seconds, uint8_t *rgba);

// The sound that goes with it: interleaved stereo at 48 kHz.
std::vector<int16_t> MakeSound();

} // namespace splash
