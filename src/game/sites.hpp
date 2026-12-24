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
inline constexpr uint8_t pad_update[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                         0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xF8};
inline constexpr uint8_t op_cmp_dword_imm[] = {0x83, 0x3D};
inline constexpr uint8_t op_mov_dil_byte[] = {0x40, 0x8A, 0x3D};
inline constexpr uint8_t op_mov_al_byte[] = {0x8A, 0x05};
inline constexpr uint8_t op_vmovss[] = {0xC5, 0xFA, 0x10, 0x35};
inline constexpr uint8_t op_cmp_byte_imm[] = {0x80, 0x3D};
inline constexpr uint8_t op_lea_rcx[] = {0x48, 0x8D, 0x0D};
inline constexpr uint8_t op_mov_rax[] = {0x48, 0x8B, 0x05};
inline constexpr uint8_t op_mov_rdx[] = {0x48, 0x8B, 0x15};
inline constexpr uint8_t op_mov_r15[] = {0x4C, 0x8B, 0x3D};
inline constexpr uint8_t op_mov_eax[] = {0x8B, 0x05};
inline constexpr uint8_t op_mov_edx[] = {0x8B, 0x15};
inline constexpr uint8_t op_mov_esi[] = {0x8B, 0x35};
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
// One controller slot's per-frame update (a class method, called for each slot in turn): it
// merges the slot's devices and writes the pad object described by namespace pad below.
inline constexpr Code kPadUpdate{"controller update", 0x007A'4150, bytes::pad_update};

// Data, through anchors.
// The controller slot the game is played with (i32, below 0 until one is used).
inline constexpr Anchor kActivePad{"active controller slot", 0x0053'8BF4, bytes::op_cmp_dword_imm, 2, 7, 0x06DD'5858};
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

// What keeps photo mode shut (unlock.cpp). The running mode's script id sits in the mission
// state; feature locks are a sorted {u32 id, u32 holders} list; contexts are ids the game
// turns on and off, one table for those that are on and one for the callbacks listening.
inline constexpr Anchor kMissionState{"mission state", 0x0235'6827, bytes::op_mov_rdx, 3, 7, 0x0AAE'3B70};
inline constexpr Anchor kFeatureLocks{"feature locks", 0x0235'680A, bytes::op_mov_rax, 3, 7, 0x0A02'D008};
inline constexpr Anchor kContextOnGroups{"active contexts (size)", 0x02A2'06F3, bytes::op_mov_esi, 2, 6, 0x07BC'5D10};
inline constexpr Anchor kContextOn{"active contexts", 0x02A2'0713, bytes::op_mov_r15, 3, 7, 0x07BC'5D18};
inline constexpr Anchor kContextCallsGroups{"context callbacks (size)", 0x02A2'04D4, bytes::op_mov_edx, 2, 6, 0x07BC'5D40};
inline constexpr Anchor kContextCalls{"context callbacks", 0x02A2'04DA, bytes::op_mov_rcx, 3, 7, 0x07BC'5D48};
inline constexpr Anchor kCutscene{"running cutscene", 0x04DA'3590, bytes::op_mov_eax, 2, 6, 0x0800'2EDC};
// Which photo mode is asked for: bit 5 the full one, bit 4 the phone's.
inline constexpr Anchor kPhotoRequest{"photo mode request", 0x0088'5D90, bytes::op_mov_al_byte, 2, 6, 0x0A02'CF1C};

// Plain constants.
inline constexpr uint32_t kCamVtable = 0x063D'96D0;       // photo camera class vtable (rva)
inline constexpr uint32_t kPhotoStateVtable = 0x063D'97E0; // photo state object vtable (rva)
inline constexpr uint32_t kPhotoModeScript = 0xE1B6'886F; // joaat of photo mode's script name

// Filter/look record on the photo-state object (class 1463d97e0, the slot above): two
// 8-float banks plus the fade state. Apply 0x03224290 (mode <= 0: instant copy into
// kBankA and zero the fade; mode > 0: commit, copy the new values into kBankB, alpha 0,
// stamp = clock now, duration = mode ticks). FadeUpdate 0x03223E70 computes
// alpha = (clock - kFadeStamp) / kFadeDuration and copies kBankB into kBankA at alpha >= 1,
// zeroing the stamp. Commit 0x032237E0 lerps the two banks by alpha into camPhoto+0x6F28.
// (pass 11)
namespace filter {
inline constexpr uint32_t kBankA = 0x390;        // f32[8], committed look
inline constexpr uint32_t kBankB = 0x3B0;        // f32[8], target look
inline constexpr uint32_t kFadeAlpha = 0x414;    // f32
inline constexpr uint32_t kFadeStamp = 0x424;    // u32, ticks of kStampClock
inline constexpr uint32_t kFadeDuration = 0x428; // u32, same ticks
} // namespace filter
// The UI/filter stamp clock (u32 frame counter; unbacked .data, zero-fill): advances every
// rendered frame even while the world is held, and filter fade stamps/durations are
// expressed in its ticks (pass 11, 05q S6.1).
inline constexpr uint32_t kStampClock = 0x0A95'8380;
// FSR render-scale constants read by 0x028EF680
// (its object +0x90 is the Series-S flag): 2/3 on Series S, 1.0 elsewhere. The f32 values
// were verified against the pinned exe (kFsrScaleSeriesS reads 0x3F2AAAAB in the file).
inline constexpr uint32_t kFsrScaleSeriesS = 0x0615'D95C;
inline constexpr uint32_t kFsrScaleDefault = 0x05FC'6ED8;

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
// Focus Distance, metres, and the menu slider's position behind it, 0..1 over the range
// lens_range.cpp keeps. The slider position is the source: the metres and the photo
// camera's lens frame follow it.
inline constexpr uint32_t kFocusMetres = 0x94;  // f32
inline constexpr uint32_t kFocusSlider = 0x3A8; // f32
} // namespace state

// Pad object layout, as the controller update leaves it. A slot with no device is zeroed.
namespace pad {
inline constexpr uint32_t kSlots = 4;
inline constexpr uint32_t kSlot = 0x2C;         // u32, 0..3
inline constexpr uint32_t kButtons = 0x30;      // u32 bits: 2 LB, 3 RB, 4 Y, 5 B, 6 A, 7 X, 8 view,
                                                // 9 L3, 10 R3, 11 menu, 12 up, 13 right, 14 down, 15 left
inline constexpr uint32_t kSticks = 0x38;       // f32[4]: the sticks as the game reads them
inline constexpr uint32_t kLeftTrigger = 0x48;  // f32 0..1
inline constexpr uint32_t kRightTrigger = 0x4C; // f32 0..1
inline constexpr uint32_t kConnected = 0x45C;   // u8
inline constexpr uint32_t kRawSticks = 0x498;   // f32[4]: left x, left y, right x, right y (down = +y)
} // namespace pad

// Photo mode's native lens sliders (lens_range.cpp). Each camera frame the photo camera
// director turns the eight slider positions into lens values, reading the limits from its
// range record; as photo mode opens it does the reverse once. The script gets a copy of
// the limits for its readouts, and sends its own copy of the positions on every change.
namespace lens {
inline constexpr uint32_t kApplyRva = 0x0425'C8C0; // (director, f32[8]): positions -> values
inline constexpr uint8_t kApplyBytes[] = {0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xC0, 0x00,
                                          0x00, 0x00, 0xC5, 0x78, 0x29, 0xBC, 0x24, 0xB0};
inline constexpr uint32_t kInverseRva = 0x0425'D790; // (director, f32[8] out): values -> positions
inline constexpr uint8_t kInverseBytes[] = {0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xD0, 0x00,
                                            0x00, 0x00, 0xC5, 0x78, 0x29, 0xBC, 0x24, 0xC0};
inline constexpr uint32_t kRangesRva = 0x0451'72D0; // bool(f32[10] out), for the script
inline constexpr uint8_t kRangesBytes[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE,
                                           0xE8, 0x23, 0x4B, 0x95, 0x00, 0x48, 0x85, 0xC0};
inline constexpr uint32_t kPushRva = 0x0450'70E0; // the script's "set camera settings" call
inline constexpr uint8_t kPushBytes[] = {0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48,
                                         0x8D, 0x6C, 0x24, 0x40, 0x48, 0x83, 0xE4, 0xE0};
inline constexpr uint32_t kTextRva = 0x0375'8AE0; // the script's "text from key and values"
inline constexpr uint8_t kTextBytes[] = {0x48, 0x83, 0xEC, 0x28, 0x4C, 0x89, 0x4C, 0x24,
                                         0x20, 0x45, 0x31, 0xC9, 0xE8, 0x0F, 0x00, 0x00};
inline constexpr uint32_t kEaseRva = 0x03CD'03C0; // the script's "easing curve between two values"
inline constexpr uint8_t kEaseBytes[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0x79,
                                         0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x49, 0x48};
inline constexpr uint32_t kEaseRowCurve = 0x16; // the menu rows' hold-to-repeat curve

// The eight positions.
inline constexpr uint32_t kLaneAperture = 2;
inline constexpr uint32_t kLaneFocus = 6;
// Director object.
inline constexpr uint32_t kDirRange = 0x48;         // range record
inline constexpr uint32_t kDirAperture = 0x1E8;     // f32 f-number
inline constexpr uint32_t kDirFocus = 0x208;        // f32 metres
inline constexpr uint32_t kDirEntryAperture = 0x428; // f32, the game's own as photo mode opened
inline constexpr uint32_t kDirApertureKnee = 0x440; // f32, slider^2 where the range ends
// Range record.
inline constexpr uint32_t kRangeApertureMin = 0x74;
inline constexpr uint32_t kRangeApertureMax = 0x78;
inline constexpr uint32_t kRangeApertureOff = 0x7C; // past the knee
// The script's copy: aperture, field of view, roll, focus, distance, lowest then highest.
inline constexpr uint32_t kOutFocusMin = 6;
inline constexpr uint32_t kOutFocusMax = 7;
// Script arrays and boxed values.
inline constexpr uint32_t kArrayCount = 0x8;  // u32
inline constexpr uint32_t kArrayFirst = 0x28; // first element
inline constexpr uint32_t kTypeKind = 0x1C;   // u32 in the type record at a box's +0
inline constexpr uint32_t kKindFloat = 0x8000'000F;
inline constexpr uint32_t kBoxValue = 0x8;
inline constexpr uint32_t kMetresText = 0x0691'52B8; // text key of "<number> m"
} // namespace lens

// Photo mode's locks (unlock.cpp).
namespace unlock {
// (menu data, u8 available): the pause menu's "photo mode available" value.
inline constexpr uint32_t kMenuEntryRva = 0x023A'D350;
inline constexpr uint8_t kMenuEntryBytes[] = {0x48, 0x83, 0xC1, 0x09, 0x41, 0xB8, 0xD2, 0x6A,
                                              0xC4, 0x01, 0xE9, 0xE1, 0xFE, 0xFF, 0xFF};
inline constexpr uint32_t kRegisterRva = 0x02A1'F960; // (context, on clear, on set)
inline constexpr uint8_t kRegisterBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                             0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xC8};
inline constexpr uint32_t kDeleteRva = 0x02A2'0110; // (context)
inline constexpr uint8_t kDeleteBytes[] = {0x56, 0x57, 0x8B, 0x15, 0x28, 0x5C, 0x1A, 0x05,
                                           0x85, 0xD2, 0x0F, 0x84, 0xDF, 0x00, 0x00, 0x00};
// (photo state, u8 on): counts who wants the photo camera restricted.
inline constexpr uint32_t kRestrictRva = 0x0321'1BF0;
inline constexpr uint8_t kRestrictBytes[] = {0x8B, 0x81, 0x2C, 0x04, 0x00, 0x00, 0x84, 0xD2,
                                             0x74, 0x04, 0xFF, 0xC0, 0xEB, 0x0F, 0x83, 0xF8};
// (photo state): each frame, decides between the free photo camera and one that only holds
// the view photo mode was opened from. The view must come from the usual third person camera
// to get the free one, so every cutscene got the other.
inline constexpr uint32_t kChooseRva = 0x0322'3910;
inline constexpr uint8_t kChooseBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                           0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x58};
inline constexpr uint32_t kRequestFull = 0x20;       // bits of kPhotoRequest
inline constexpr uint32_t kRequestPhone = 0x10;
inline constexpr uint32_t kCamera = 0x2D0;           // pointer
inline constexpr uint32_t kRestrictCount = 0x42C;    // u32 in the photo state
inline constexpr uint32_t kStateFlags = 0x434;       // u8
inline constexpr uint8_t kStateActive = 0x02;
inline constexpr uint8_t kStateWasActive = 0x04;     // the camera already exists
inline constexpr uint32_t kChoiceFlags = 0x435;      // u8
inline constexpr uint8_t kChoiceFixed = 0x02;
inline constexpr uint8_t kChoiceFree = 0x04;
inline constexpr uint8_t kChoiceLens = 0x40;         // the lens rows may be used
inline constexpr uint32_t kLensFlags = 0x436;        // u8
inline constexpr uint8_t kLensSceneView = 0x01;      // locks them: opened from a scene's camera
inline constexpr uint8_t kLensLocked = 0x02;
inline constexpr uint32_t kLensRestrictCount = 0x430; // i32, locks them above 0
inline constexpr uint32_t kContextBlocked = 0x8FF4'F449;    // on: photo mode may not start
inline constexpr uint32_t kContextRestricted = 0x2DA5'7B6E; // on: it starts with a restricted camera
inline constexpr uint32_t kPhotoModeLock = 0xE3EE'EB5E;     // the feature lock the first one holds
inline constexpr uint32_t kStoryScript = 0x5B5E'EFFE;
inline constexpr uint32_t kModeScript = 0x40; // u32 in the mission state
inline constexpr uint32_t kLockList = 0x08;   // pointer
inline constexpr uint32_t kLockCount = 0x10;  // u16
inline constexpr uint32_t kOnStride = 24;
inline constexpr uint32_t kCallsStride = 16;
inline constexpr uint32_t kMaxGroups = 4096;
} // namespace unlock

// Script thread object layout.
inline constexpr uint32_t kThreadScriptHash = 0x2B8;
inline constexpr uint32_t kThreadId = 0x348;
inline constexpr uint32_t kMaxThreads = 2048;

} // namespace game::sites
