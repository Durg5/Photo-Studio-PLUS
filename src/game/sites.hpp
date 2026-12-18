#pragma once

// Every place in the supported game image this plugin reads or patches.
//
// Each code site carries the bytes it must start with; each data location is
// reached through an anchor instruction that addresses it RIP-relatively, so a
// data address is only trusted when the anchor's opcode bytes match AND the
// displacement resolves to the expected location. A site that fails its check
// switches its feature off; nothing is ever patched or read on trust.

#include <cstdint>
#include <span>

namespace game::sites {

// Identity of the one supported image.
inline constexpr uint64_t kImageSize = 0x0B06'D000;
inline constexpr uint32_t kImageStamp = 0x6AF7'83D4;

struct Code {
    const char* name;
    uint32_t rva;
    std::span<const uint8_t> expected;
};

struct Anchor {
    const char* name;
    uint32_t rva;                      // the instruction
    std::span<const uint8_t> opcode;   // its leading bytes
    uint8_t disp_offset;               // where the 32-bit displacement sits
    uint8_t length;                    // full instruction length (RIP = rva + length)
    uint32_t target;                   // where the displacement must resolve
};

namespace bytes {
inline constexpr uint8_t cam_update[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57,
                                         0x55, 0x53, 0x48, 0x81, 0xEC, 0x30, 0x01, 0x00};
inline constexpr uint8_t cam_collision[] = {0x88, 0x86, 0x70, 0x6F, 0x00, 0x00};
inline constexpr uint8_t time_module[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x70, 0xC5,
                                          0x78, 0x29, 0x4C, 0x24, 0x60, 0xC5, 0x78, 0x29};
inline constexpr uint8_t screenshot[] = {0x48, 0x8B, 0xC4, 0x57, 0x48, 0x83, 0xEC, 0x30,
                                         0x48, 0xC7, 0x40, 0xE8, 0xFE, 0xFF, 0xFF, 0xFF};
inline constexpr uint8_t op_movzx_word[] = {0x0F, 0xB7, 0x05};
inline constexpr uint8_t op_mov_rcx[] = {0x48, 0x8B, 0x0D};
inline constexpr uint8_t screenshot_worker[] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC,
                                                0x38, 0x01, 0x00, 0x00, 0xE8, 0x2F, 0x2F, 0xA5};
inline constexpr uint8_t take_state[] = {0x56, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x8B, 0x05};
inline constexpr uint8_t heap_leave[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                         0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x38};
inline constexpr uint8_t heap_enter[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57,
                                         0x53, 0x48, 0x83, 0xEC, 0x28, 0x8B, 0x05, 0xF9};
inline constexpr uint8_t control_to_binding[] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC,
                                                 0x28, 0x48, 0x89, 0xD6, 0x45, 0x85, 0xC0, 0x0F};
inline constexpr uint8_t control_read[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x89,
                                           0xD6, 0xE8, 0x62, 0x00, 0x00, 0x00, 0x48, 0x8D};
inline constexpr uint8_t op_mov_dil_byte[] = {0x40, 0x8A, 0x3D};
inline constexpr uint8_t op_mov_al_byte[] = {0x8A, 0x05};
inline constexpr uint8_t op_vmovss[] = {0xC5, 0xFA, 0x10, 0x35};
inline constexpr uint8_t op_cmp_byte_imm[] = {0x80, 0x3D};
inline constexpr uint8_t op_lea_rcx[] = {0x48, 0x8D, 0x0D};
inline constexpr uint8_t op_mov_rax[] = {0x48, 0x8B, 0x05};
// The upscaler API's dispatch import thunk: jmp [import slot], then int3 padding.
inline constexpr uint8_t upscale_dispatch[] = {0xFF, 0x25, 0x22, 0x40, 0x85, 0x00, 0xCC, 0xCC,
                                               0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
} // namespace bytes

// Code.
inline constexpr Code kCamUpdate{"photo camera update", 0x0322'2D50, bytes::cam_update};
inline constexpr Code kCamCollision{"photo camera collision store", 0x0322'3366, bytes::cam_collision};
inline constexpr Code kTimeModule{"pause/time-warp module", 0x0222'64D0, bytes::time_module};
inline constexpr Code kScreenshot{"platform screenshot call", 0x055D'E988, bytes::screenshot};
inline constexpr Code kScreenshotWorker{"screenshot worker", 0x0223'C9B0, bytes::screenshot_worker};
// Photo mode's take sequence, polled by its photo job: returns 1 while the shot is pending
// (the screen's UI stays hidden), 0 or 2 when done. Its state word is kTakeStateWord; state 3
// waits for the platform screenshot call to finish.
inline constexpr Code kTakeState{"photo take state", 0x028C'0050, bytes::take_state};
inline constexpr uint32_t kTakeStateWord = 0x0692'CF4C;
// The calling thread's game-heap participation (a shared hold on its heap context, TLS
// block +0x1470/+0x1460). leave(token, ctx) saves the current context into the 8-byte
// token, drops the shared hold and switches to ctx (4 = none); enter(token) switches back
// and takes the hold again, waiting out a collection in progress. The game brackets its
// own blocking work this way (screenshot completion 0x0223CAC0). A thread that blocks
// while it holds the shared side stalls every exclusive request - and the update thread
// queued behind one.
inline constexpr Code kHeapLeave{"game heap leave", 0x0064'4B10, bytes::heap_leave};
inline constexpr Code kHeapEnter{"game heap enter", 0x0064'4920, bytes::heap_enter};
// The upscaler's per-frame evaluate goes through this thunk (single caller, in the
// upscaler wrapper's frame function).
inline constexpr Code kUpscaleDispatch{"upscaler dispatch", 0x05F3'FFB0, bytes::upscale_dispatch};
// Control layer: every control id resolves to a pad binding here (map, out {u16 binding,
// u8 kind}, control id), and GET_CONTROL_NORMAL's body (pad index, control id) -> float.
inline constexpr Code kControlToBinding{"control to binding", 0x00B1'B050, bytes::control_to_binding};
inline constexpr Code kControlRead{"control read", 0x00A3'3560, bytes::control_read};

// Data, through anchors.
inline constexpr Anchor kThreadCount{"script thread count", 0x029D'5EB0, bytes::op_movzx_word, 3, 7, 0x09DF'7860};
inline constexpr Anchor kThreadArray{"script thread array", 0x029D'5EBC, bytes::op_mov_rcx, 3, 7, 0x09DF'7858};
// The time module's advance gate (read in the module itself):
//   advance = (held_latch == 0 && pause_bits == 0 && pause_mirror == 0) || forced
// pause_mirror is refreshed from pause_flag, and held_latch is set/cleared from the two
// one-frame latches, at the top of the same call.
inline constexpr Anchor kHeldLatch{"world-hold latch", 0x0222'6710, bytes::op_mov_dil_byte, 3, 7, 0x0ABB'E2E0};
inline constexpr Anchor kPauseMirror{"pause flag mirror", 0x0222'6729, bytes::op_mov_al_byte, 2, 6, 0x0ABB'E2E1};
inline constexpr Anchor kPauseBits{"pause bits", 0x04F7'B6A0, bytes::op_cmp_byte_imm, 2, 7, 0x0744'6278};
inline constexpr Anchor kPauseFlag{"pause flag", 0x0222'65C3, bytes::op_mov_al_byte, 2, 6, 0x0744'6279};
inline constexpr Anchor kPauseLatchSet{"pause latch (set)", 0x0222'65D7, bytes::op_cmp_byte_imm, 2, 7, 0x0744'627A};
inline constexpr Anchor kPauseLatchClear{"pause latch (clear)", 0x0222'65EE, bytes::op_cmp_byte_imm, 2, 7, 0x0744'627B};
inline constexpr Anchor kTimeScale{"time-scale channel 0", 0x03E9'57D1, bytes::op_vmovss, 4, 8, 0x06DD'88F0};
// Clock blocks the time module advances (+0x0C = this pass's dt in seconds): the main game
// clock (scaled, only while the world runs) and the render clock (unscaled, every pass).
inline constexpr Anchor kMainClock{"main game clock", 0x0222'6741, bytes::op_lea_rcx, 3, 7, 0x0ABB'EF40};
inline constexpr Anchor kRenderClock{"render clock", 0x0222'67BF, bytes::op_lea_rcx, 3, 7, 0x0A94'3788};
// Photo mode's state object (one per session, its class vtable kPhotoStateVtable): the
// getter is `mov rax, [rip+disp]; ret`, and the slot holds the object pointer.
inline constexpr Anchor kPhotoState{"photo state object", 0x04E6'BE00, bytes::op_mov_rax, 3, 7, 0x098C'14C8};
inline constexpr Anchor kTimeScaleLock{"time-scale lock", 0x03E9'57B9, bytes::op_cmp_byte_imm, 2, 7, 0x098F'8278};

// Plain constants.
inline constexpr uint32_t kCamVtable = 0x063D'96D0;       // photo camera class vtable (rva)
inline constexpr uint32_t kPhotoStateVtable = 0x063D'97E0; // photo state object vtable (rva)
inline constexpr uint32_t kPhotoModeScript = 0xE1B6'886F; // joaat of photo mode's script name

// Photo camera object layout (all written by the camera update, read back by rendering).
namespace cam {
inline constexpr uint32_t kRight = 0x20;    // f32[4], xyz used, w kept
inline constexpr uint32_t kForward = 0x30;  // f32[4]
inline constexpr uint32_t kUp = 0x40;       // f32[4]
// Position, packed: f32 rem_x, f32 rem_y, f32 z, then u32 = i16 cell_x | i16 cell_y << 16.
// World x = cell_x * kCellSize + rem_x (same for y); z is plain.
inline constexpr uint32_t kPosition = 0x50;
inline constexpr uint32_t kFov = 0x70;      // f32 degrees, the update clamps to [1, 130]
inline constexpr float kCellSize = 32.0f;
inline constexpr float kFovMin = 1.0f;
inline constexpr float kFovMax = 130.0f;
} // namespace cam

// Photo state object layout (the menu's own values).
namespace state {
// Focus Distance, metres, and the menu slider's position behind it, 0..1 over
// [kFocusMin, kFocusMax]. The slider position is the source: the metres and the photo
// camera's lens frame follow it.
inline constexpr uint32_t kFocusMetres = 0x94;  // f32
inline constexpr uint32_t kFocusSlider = 0x3A8; // f32
inline constexpr float kFocusMin = 0.2f;
inline constexpr float kFocusMax = 20.0f;
} // namespace state

// Script thread object layout.
inline constexpr uint32_t kThreadScriptHash = 0x2B8;
inline constexpr uint32_t kThreadId = 0x348;
inline constexpr uint32_t kMaxThreads = 2048;

} // namespace game::sites
