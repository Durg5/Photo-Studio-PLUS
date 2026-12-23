#pragma once

// Live words for one of our own text labels on photo mode's screen.
//
// The screen asset shows a label whose words live in the game's text table. A table
// entry is {vtable, pointer to the words}, and the game reads that pointer each time
// it resolves the label. On the script thread we point our label's entry at a buffer
// in this plugin; any thread can then change the words by writing the buffer, which
// matters because scripts (and so our fiber) are frozen while photo mode is open.

#include <cstdint>

namespace game {

// Finds the game's text table functions. Logs and returns false when they do not
// match this build; the label then keeps the words from the text table.
bool text_label_init() noexcept;

// Script thread only. About once a second, points the label's entry at our buffer
// (again, if the game reloaded its tables).
void text_label_tick() noexcept;

// Any thread. Sets the words shown (at most 47 bytes, ASCII).
void text_label_set(const char* words) noexcept;

// Hooks the text widgets' poll so the label's widget re-reads changed words on its own
// thread. Call once with the other hooks.
bool text_label_install_refresh() noexcept;

// Camera thread, every photo mode camera frame: refreshes the label's widget when the
// words changed. The widget's own poll is event-driven, so this is what makes the label
// live; it does nothing on frames where the words are unchanged.
void text_label_camera_frame() noexcept;

// Logs how often the widget was polled and re-bound (only when that changed).
void text_label_report() noexcept;

// The text widget that shows the camera label, or 0 before it has been seen. Any thread.
uintptr_t text_label_widget() noexcept;

// Whether photo mode's screen (menu, legend, reticle, corner label) is up, from the game's
// own visibility flags on the label and everything that holds it. Unknown until it has read
// "shown" once since photo mode opened, so a flag that means something else is never trusted.
enum class PhotoUi : uint8_t { Unknown, Hidden, Shown };
PhotoUi photo_ui_state() noexcept; // any thread

// Camera thread, once per frame.
void photo_ui_watch(bool fresh, bool shooting) noexcept;

// Camera thread: makes a text widget resolve its string again from the key in its +0x198
// field and redraw it. False when the widget is not a text widget of this build, or the
// call faulted. Used for every label whose words change while photo mode is open.
bool text_widget_reload(void* w) noexcept;

} // namespace game
