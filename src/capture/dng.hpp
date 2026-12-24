#pragma once

// DNG output: a synthetic camera raw written from the finished linear picture.
//
// The input is scene-referred linear light (Rec.709 primaries, 1.0 = paper white), the
// same picture the PNG is tone mapped from, so whatever photo mode's own settings did to
// the frame comes along. It is mosaicked RGGB through a neutral virtual sensor, given
// shot and read noise that the file declares in NoiseProfile, and written as 16-bit words
// over a 14-bit range (black 512, white 16383) with paper white at 75% of green, so a raw
// converter has about 0.4 stop of headroom above white. A picture with brighter highlights
// (up to 16 times white) is stored darker so they fit, and BaselineExposure says by how much.
// No tone curve, contrast or saturation is applied.

#include <cstdint>
#include <functional>
#include <string>

namespace capture {

struct DngShot {
    uint32_t width = 0, height = 0;
    uint32_t iso = 100;
    float exposure_seconds = 0.0f; // 0 = written as 1/125 s
    bool hdr_source = false;       // false: highlights were already tone mapped by the game
    float peak = 1.0f;             // brightest value in the picture; paper white is 1
};

// Fills `rgb` (width * 3 floats) with row `y` in linear light.
using DngRows = std::function<void(uint32_t y, float* rgb)>;

// Writes the DNG. False (with a log line) on failure.
bool dng_write(const std::wstring& path, const DngShot& shot, const DngRows& rows) noexcept;

} // namespace capture
