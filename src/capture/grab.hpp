#pragma once

#include <cstdint>

namespace capture {

// Starts the background thread that saves photos. Call once at load.
void grab_start() noexcept;

// Asks for the next frame shown in the game window to be saved as a PNG.
// Returns at once; the save happens on the background thread. Safe from any thread.
void grab_request() noexcept;

// Requests a photo and waits until that capture has finished, up to `timeout_ms`.
// Photo mode hides its own menu, legend and reticle only while it takes a photo, so the
// game's shutter call must not return before the frames are taken: returning at once is
// what let the menu reappear in the middle of an accumulation. True when the capture
// finished inside the wait.
bool grab_capture_blocking(uint32_t timeout_ms) noexcept;

// Starts a capture without waiting for it; the returned ticket is done once
// grab_capture_done(ticket) is true.
uint64_t grab_capture_start() noexcept;
bool grab_capture_done(uint64_t ticket) noexcept;

// What a photo is saved as. Dng* write a linear raw (for a raw converter) and the matching
// display file beside it under the same name.
enum class OutputFormat : uint8_t { Png, Jpg, DngPng, DngJpg };
void grab_set_format(OutputFormat f) noexcept;
OutputFormat grab_format() noexcept;

// Short words for a format, and how many formats there are ("PNG", "JPG", "RAW + PNG",
// "RAW + JPG"), for the row that picks one.
const char* grab_format_name(OutputFormat f) noexcept;
constexpr uint32_t kFormatCount = 4;

// Exposure for the next photos, in milliseconds. 0 = a single frame. Above 0 the
// world is let run for that long (even while photo mode holds it) and every frame
// shown meanwhile is averaged into the photo.
void grab_set_exposure(uint32_t ms) noexcept;
uint32_t grab_exposure() noexcept;

// Super resolution factor for the next photos: 1 = screen size, 2..4 = the picture rendered
// that many times wider and taller as one view (no tiles): frames rendered without temporal
// history, each with the camera moved a fraction of a pixel, joined on a finer grid.
void grab_set_super(uint32_t factor) noexcept;
uint32_t grab_super() noexcept;

// Long exposures follow the player: the camera rides along with the player's vehicle (or
// the player on foot), so it stays sharp while the world around it blurs. Saved.
void grab_set_follow(bool on) noexcept;
bool grab_follow() noexcept;

// True while a photo is being taken (from the first frame read to the file written).
bool grab_shooting() noexcept;

// Stops the background thread (waits for a save in progress). Call at unload.
void grab_stop() noexcept;

} // namespace capture
