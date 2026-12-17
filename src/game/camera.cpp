#include "game/camera.hpp"
#include "game/text_label.hpp"

#include "capture/grab.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "game/follow.hpp"
#include "game/sites.hpp"
#include "game/timeflow.hpp"
#include "input/pad.hpp"
#include "input/pad_mask.hpp"
#include "studio/menu.hpp"

#include <windows.h>

#include <xinput.h>

#include <cmath>
#include <cstdio>
#include <iterator>

#include <atomic>

namespace game {

namespace {

namespace cam = sites::cam;

struct Vec3 {
    double x = 0, y = 0, z = 0;
};

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b)
{
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
Vec3 normalize(Vec3 a)
{
    const double l = std::sqrt(dot(a, a));
    return l > 1e-9 ? a * (1.0 / l) : a;
}

// Rotates v about unit axis k by angle a (Rodrigues).
Vec3 rotate(Vec3 v, Vec3 k, double a)
{
    const double c = std::cos(a), s = std::sin(a);
    return v * c + cross(k, v) * s + k * (dot(k, v) * (1.0 - c));
}

struct alignas(16) Lane4 {
    float v[4];
};

struct alignas(16) PackedPos {
    float rem_x, rem_y, z;
    int16_t cell_x, cell_y;
};
static_assert(sizeof(PackedPos) == 16);

bool read_vec(uintptr_t cam_obj, uint32_t off, Vec3& out, float& w) noexcept
{
    const auto l = core::read<Lane4>(cam_obj + off);
    if (!l)
        return false;
    out = {l->v[0], l->v[1], l->v[2]};
    w = l->v[3];
    return true;
}

void write_vec(uintptr_t cam_obj, uint32_t off, Vec3 v, float w) noexcept
{
    const Lane4 l{{static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z), w}};
    core::guarded_store(cam_obj + off, &l, sizeof l);
}

bool read_position(uintptr_t cam_obj, Vec3& out) noexcept
{
    const auto p = core::read<PackedPos>(cam_obj + cam::kPosition);
    if (!p)
        return false;
    out = {p->cell_x * static_cast<double>(cam::kCellSize) + p->rem_x,
           p->cell_y * static_cast<double>(cam::kCellSize) + p->rem_y, p->z};
    return true;
}

void write_position(uintptr_t cam_obj, Vec3 p) noexcept
{
    // Same split as the game: truncate toward zero, remainder in (-cell, cell).
    const double cx = std::trunc(p.x / cam::kCellSize);
    const double cy = std::trunc(p.y / cam::kCellSize);
    if (std::fabs(cx) > 32767.0 || std::fabs(cy) > 32767.0)
        return;
    const PackedPos packed{static_cast<float>(p.x - cx * cam::kCellSize),
                           static_cast<float>(p.y - cy * cam::kCellSize), static_cast<float>(p.z),
                           static_cast<int16_t>(cx), static_cast<int16_t>(cy)};
    core::guarded_store(cam_obj + cam::kPosition, &packed, sizeof packed);
}

// Free camera state. Lives only on the game thread that runs the camera update.
struct FreeCam {
    bool on = false;      // our pose replaces the game's
    bool placed = false;  // has a pose this session
    Vec3 pos, right, fwd, up;
    float w_right = 0, w_fwd = 0, w_up = 0;
    double handed = 1.0; // +1 if up == cross(right, fwd) in the game's basis, else -1
    float fov = 50.0f;
    double speed = 8.0; // metres per second at full stick (R3 + d-pad up/down changes it)
    LARGE_INTEGER last{};
};

FreeCam g_fc;

// The Studio camera's state for other threads (the row's value text reads it).
std::atomic<bool> g_studio_view{false};
// The view the menu row asked for; Shot only applies while a shot camera is locked.
std::atomic<uint8_t> g_view{0};          // game::View
std::atomic<bool> g_shot_locked{false};  // mirrors Shot::locked for other threads

// The shot camera: a pose locked for photos while you look around with either camera.
struct Shot {
    bool locked = false;
    FreeCam pose;
};
Shot g_shot;

// Sub-pixel offset for the current capture sample, in pixels, and the viewport height it
// is measured against. Set by the capture thread, applied by apply() on the game thread.
std::atomic<float> g_jitter_px_x{0.0f};
std::atomic<float> g_jitter_px_y{0.0f};
std::atomic<float> g_jitter_view_h{0.0f};
// Counts camera frames, so the capture thread can wait for the pose to reach the screen.
std::atomic<uint64_t> g_camera_frames{0};
std::atomic<ULONGLONG> g_last_frame_ms{0}; // last photo camera frame, for camera_owns_pose

// L3 + R3: a tap switches cameras, a hold locks or unlocks the shot camera.
constexpr ULONGLONG kHoldMs = 600;
ULONGLONG g_combo_since = 0;
bool g_combo_used = false;
double g_qpc_hz = 0;

constexpr Vec3 kWorldUp{0, 0, 1}; // z is the plain (non-cell) axis of the position
constexpr double kLookRate = 1.8;  // radians per second at full stick
constexpr double kFovRate = 30.0;  // degrees per second
constexpr double kMinSpeed = 0.25, kMaxSpeed = 64.0;

bool read_pose(uintptr_t cam_obj, FreeCam& fc) noexcept
{
    if (!read_vec(cam_obj, cam::kRight, fc.right, fc.w_right) ||
        !read_vec(cam_obj, cam::kForward, fc.fwd, fc.w_fwd) ||
        !read_vec(cam_obj, cam::kUp, fc.up, fc.w_up) || !read_position(cam_obj, fc.pos))
        return false;
    const auto fov = core::read<float>(cam_obj + cam::kFov);
    if (!fov)
        return false;
    fc.fov = *fov;
    fc.handed = dot(cross(fc.right, fc.fwd), fc.up) >= 0 ? 1.0 : -1.0;
    return true;
}

bool capture(uintptr_t cam_obj) noexcept
{
    FreeCam fc = g_fc;
    if (!read_pose(cam_obj, fc))
        return false;
    g_fc = fc;
    return true;
}

double frame_dt() noexcept
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_qpc_hz == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpc_hz = static_cast<double>(f.QuadPart);
    }
    double dt = g_fc.last.QuadPart ? (now.QuadPart - g_fc.last.QuadPart) / g_qpc_hz : 0.0;
    g_fc.last = now;
    // A long gap (alt-tab, hitch) must not fling the camera.
    return dt > 0.1 ? 0.1 : dt;
}

void step(const input::Pad& pad, double dt) noexcept
{
    FreeCam& fc = g_fc;

    // The Studio camera answers to the same controls as photo mode's own camera
    // (its legend: MOVE left stick, ANGLE right stick, ZOOM LT/RT), so the d-pad and
    // bumpers stay with photo mode's menu. Holding R3 turns the d-pad into Studio keys:
    // up/down speed, left/right exposure (see camera_frame).

    // Look: yaw about world up, pitch about the camera's right axis.
    const double yaw = -pad.rx * kLookRate * dt;
    const double pitch = pad.ry * kLookRate * dt;
    if (yaw != 0) {
        fc.right = rotate(fc.right, kWorldUp, yaw);
        fc.fwd = rotate(fc.fwd, kWorldUp, yaw);
        fc.up = rotate(fc.up, kWorldUp, yaw);
    }
    if (pitch != 0) {
        const Vec3 f = rotate(fc.fwd, fc.right, pitch);
        // Stop just short of straight up/down so yaw stays defined.
        if (std::fabs(dot(normalize(f), kWorldUp)) < 0.995) {
            fc.fwd = f;
            fc.up = rotate(fc.up, fc.right, pitch);
        }
    }
    // Keep the basis orthonormal with the game's handedness.
    fc.fwd = normalize(fc.fwd);
    fc.right = normalize(fc.right - fc.fwd * dot(fc.right, fc.fwd));
    fc.up = cross(fc.right, fc.fwd) * fc.handed;

    // Move: left stick up/down goes straight toward / away from what the camera looks at
    // (point it at the player and push up to get closer), left/right slides sideways.
    // Holding R3 turns stick up/down into rise/lower. The triggers stay the lens zoom.
    const double s = fc.speed * dt;
    const bool lift = (pad.held & XINPUT_GAMEPAD_RIGHT_THUMB) != 0;
    const Vec3 along = lift ? kWorldUp : fc.fwd;
    Vec3 side = fc.right - kWorldUp * dot(fc.right, kWorldUp);
    side = dot(side, side) < 1e-6 ? fc.right : normalize(side);
    fc.pos = fc.pos + along * (pad.ly * s) + side * (pad.lx * s);

    // Zoom: RT in (narrower), LT out (wider), like photo mode's ZOOM.
    double fov = fc.fov + (pad.lt - pad.rt) * kFovRate * dt;
    fc.fov = static_cast<float>(fov < cam::kFovMin ? cam::kFovMin
                                : fov > cam::kFovMax ? cam::kFovMax
                                                     : fov);
}

// Following the player during a long exposure: the pose is carried rigidly with the
// target, as if the camera were bolted to it where it stood when the exposure began.
constexpr double kFollowMaxDistance = 30.0;

// A short message shown in the corner label for a few seconds instead of the usual words.
char g_notice[48] = "";
ULONGLONG g_notice_until = 0;
void notice(const char* words) noexcept
{
    std::snprintf(g_notice, sizeof g_notice, "%s", words);
    g_notice_until = GetTickCount64() + 4000;
}
struct Follow {
    bool distant = false;
    bool active = false;
    bool rotation = false;
    bool have_last = false;
    FollowPose start;
    FreeCam last; // the pose applied on the last followed frame
};
Follow g_follow;

bool following_now() noexcept
{
    return capture::grab_follow() && capture::grab_shooting() && timeflow_released();
}

Vec3 to_vec(const double v[3]) { return {v[0], v[1], v[2]}; }

// World vector `v` taken from the start pose's frame into the current one.
Vec3 carry(const FollowPose& a, const FollowPose& b, Vec3 v)
{
    const double x = dot(v, to_vec(a.right)), y = dot(v, to_vec(a.fwd)), z = dot(v, to_vec(a.up));
    return to_vec(b.right) * x + to_vec(b.fwd) * y + to_vec(b.up) * z;
}

// After a followed exposure the camera stays with the player: the pose it had on the last
// followed frame becomes the camera's own (user, 2026-12-16: "the camera should end up with
// the player in the same position after a long exposure"). `src` is the pose being applied
// (Studio camera, locked shot camera, or the game camera's held pose) and is updated.
FreeCam follow_adjust(FreeCam& src) noexcept
{
    const FreeCam& fc = src;
    if (!following_now()) {
        if (g_follow.active && g_follow.have_last && !g_follow.distant) {
            src.pos = g_follow.last.pos;
            src.right = g_follow.last.right;
            src.fwd = g_follow.last.fwd;
            src.up = g_follow.last.up;
            PSP_INFO("follow: exposure over; camera stays with the player at (%.2f, %.2f, %.2f)",
                     src.pos.x, src.pos.y, src.pos.z);
        }
        g_follow.active = false;
        g_follow.have_last = false;
        return src;
    }
    FollowPose now;
    if (!follow_read(now))
        return fc;
    if (!g_follow.active) {
        g_follow.active = true;
        g_follow.start = now;
        g_follow.rotation = now.rotation;
        // A camera far from the target (a shot locked somewhere else) is not carried: a turn
        // of the car would swing it tens of metres.
        const Vec3 lever = fc.pos - to_vec(now.pos);
        const double dist = std::sqrt(dot(lever, lever));
        if (dist > kFollowMaxDistance) {
            g_follow.rotation = false;
            g_follow.distant = true;
            PSP_WARN("follow: camera is %.0f m from the target; not following this exposure", dist);
            return fc;
        }
        g_follow.distant = false;
        PSP_INFO("follow: riding along (%s) from (%.2f, %.2f, %.2f)",
                 now.rotation ? "position and turn" : "position only", now.pos[0], now.pos[1],
                 now.pos[2]);
        return fc;
    }
    if (g_follow.distant)
        return fc;
    FreeCam out = fc;
    const FollowPose& s = g_follow.start;
    if (g_follow.rotation && now.rotation) {
        out.pos = to_vec(now.pos) + carry(s, now, fc.pos - to_vec(s.pos));
        out.right = carry(s, now, fc.right);
        out.fwd = carry(s, now, fc.fwd);
        out.up = carry(s, now, fc.up);
    } else {
        out.pos = fc.pos + (to_vec(now.pos) - to_vec(s.pos));
    }
    g_follow.last = out;
    g_follow.have_last = true;
    return out;
}

void apply_raw(uintptr_t cam_obj, const FreeCam& fc) noexcept;

void apply(uintptr_t cam_obj, FreeCam& in) noexcept
{
    apply_raw(cam_obj, follow_adjust(in));
}

void apply_raw(uintptr_t cam_obj, const FreeCam& fc) noexcept
{
    // Sub-pixel sampling. A small rotation of the applied basis moves the whole image by a
    // fraction of a pixel and nothing else: unlike a sideways translation it has no
    // parallax between near and far geometry, so every sample is the same picture, shifted.
    float jx = g_jitter_px_x.load(std::memory_order_relaxed);
    float jy = g_jitter_px_y.load(std::memory_order_relaxed);
    const float view_h = g_jitter_view_h.load(std::memory_order_relaxed);
    if ((jx != 0.0f || jy != 0.0f) && view_h > 0.0f) {
        const double per_px = 2.0 * std::tan(static_cast<double>(fc.fov) * 3.14159265358979 / 360.0) / view_h;
        const Vec3 yaw_axis = normalize(fc.up);
        FreeCam out = fc;
        out.fwd = normalize(rotate(fc.fwd, yaw_axis, -static_cast<double>(jx) * per_px));
        out.right = normalize(rotate(fc.right, yaw_axis, -static_cast<double>(jx) * per_px));
        out.fwd = normalize(rotate(out.fwd, out.right, static_cast<double>(jy) * per_px));
        out.up = normalize(rotate(fc.up, out.right, static_cast<double>(jy) * per_px));
        write_vec(cam_obj, cam::kRight, out.right, out.w_right);
        write_vec(cam_obj, cam::kForward, out.fwd, out.w_fwd);
        write_vec(cam_obj, cam::kUp, out.up, out.w_up);
        write_position(cam_obj, out.pos);
        core::guarded_store(cam_obj + cam::kFov, &out.fov, sizeof out.fov);
        return;
    }
    write_vec(cam_obj, cam::kRight, fc.right, fc.w_right);
    write_vec(cam_obj, cam::kForward, fc.fwd, fc.w_fwd);
    write_vec(cam_obj, cam::kUp, fc.up, fc.w_up);
    write_position(cam_obj, fc.pos);
    core::guarded_store(cam_obj + cam::kFov, &fc.fov, sizeof fc.fov);
}

// Switches the view. The camera thread only: it reads and writes the free camera's state.
// The Studio camera starts from the game's view the first time in a session and then
// remembers where it was left.
bool set_studio(bool on, uintptr_t cam_obj) noexcept
{
    if (on == g_fc.on)
        return g_fc.on;
    if (on) {
        if (!g_fc.placed) {
            if (capture(cam_obj))
                g_fc.placed = true;
            else {
                PSP_WARN("studio camera: could not read the camera");
                return g_fc.on;
            }
        }
        g_fc.on = true;
        PSP_INFO("view: studio camera at (%.2f, %.2f, %.2f) fov %.1f", g_fc.pos.x, g_fc.pos.y,
                 g_fc.pos.z, g_fc.fov);
    } else {
        g_fc.on = false;
        PSP_INFO("view: game camera");
    }
    g_studio_view.store(g_fc.on, std::memory_order_relaxed);
    return g_fc.on;
}

// --- Motion blur in shots (05t route E) ----------------------------------------------
// The camera's motion blur strength is the f32 at +0xC0, 0..100 (SET_CAM_MOTION_BLUR_STRENGTH
// 0x3CDE890 clamps and stores it there; verified in the exe). The photo camera shares the
// base camera layout (pose +0x20..+0x50, FOV +0x70), so its +0xC0 should be the same field;
// the value is checked to be a strength before anything is written, and the session's first
// frame logs it. -1 = the game's own value (nothing written). During a long exposure the
// strength is 0, so each averaged frame stays sharp and the average does the blurring.
constexpr uint32_t kMotionBlur = 0xC0;
std::atomic<int> g_mb_pct{-1};
float g_mb_game = 0.0f;  // the game's value before our first write this session
bool g_mb_wrote = false;

void motion_blur_frame(uintptr_t cam_obj, bool fresh) noexcept
{
    float cur = 0.0f;
    if (!core::guarded_copy(&cur, cam_obj + kMotionBlur, sizeof cur))
        return;
    if (fresh) {
        g_mb_wrote = false;
        g_mb_game = cur;
        PSP_INFO("camera: photo camera %p, motion blur strength (+0xC0) %.2f",
                 reinterpret_cast<void*>(cam_obj), cur);
    }
    if (!(cur >= 0.0f && cur <= 100.0f))
        return; // not a strength: leave the field alone
    const int want = g_mb_pct.load(std::memory_order_relaxed);
    float target = 0.0f;
    if (want < 0) {
        if (!g_mb_wrote)
            return;
        target = g_mb_game; // back to the game's own value once
        g_mb_wrote = false;
    } else {
        if (!g_mb_wrote)
            g_mb_game = cur;
        const bool accumulating = capture::grab_shooting() && capture::grab_exposure() > 0;
        target = accumulating ? 0.0f : static_cast<float>(want);
        g_mb_wrote = true;
    }
    if (cur != target)
        core::guarded_store(cam_obj + kMotionBlur, &target, sizeof target);
}

} // namespace

// Counts every camera frame, before any of the paths below can return early: the capture
// thread waits on this to know its sub-pixel offset reached the screen.
void camera_frame(uintptr_t cam_obj, bool fresh) noexcept
{
    if (fresh) {
        g_fc.on = false;
        g_fc.placed = false;
        g_fc.last = {};
        g_shot.locked = false;
        g_combo_since = 0;
        // One line per session to check the pose decoding against the scene.
        if (capture(cam_obj))
            PSP_INFO("camera at open: pos (%.2f, %.2f, %.2f) fwd (%.3f, %.3f, %.3f) "
                     "up (%.3f, %.3f, %.3f) fov %.1f handed %+.0f",
                     g_fc.pos.x, g_fc.pos.y, g_fc.pos.z, g_fc.fwd.x, g_fc.fwd.y, g_fc.fwd.z,
                     g_fc.up.x, g_fc.up.y, g_fc.up.z, g_fc.fov, g_fc.handed);
    }
    g_camera_frames.fetch_add(1, std::memory_order_release);
    g_last_frame_ms.store(GetTickCount64(), std::memory_order_relaxed);
    motion_blur_frame(cam_obj, fresh);
    // Published before anything else this frame reads it: the row's value text follows this.
    g_studio_view.store(g_fc.on, std::memory_order_relaxed);
    const double dt = frame_dt();
    const input::Pad pad = input::pad_poll();
    // Photo mode's menu rows: which one is selected, its left/right presses, its value text.
    // Runs first so the row can add the inputs it owns to this frame's mask.
    const uint32_t menu_hide = studio::menu_camera_frame(pad, cam_obj);
    // Photo mode's menu must not see the buttons the Studio camera is using.
    {
        // Hidden from the game while the Studio camera drives: its sticks, triggers and
        // stick clicks, and the d-pad while R3 (the Studio modifier) is held. Plus whatever
        // a Studio row owns this frame.
        uint32_t hide = g_fc.on ? input::kHideCamera : 0;
        if (pad.held & XINPUT_GAMEPAD_RIGHT_THUMB)
            hide |= input::kHideDpad | input::kHideBumpers | 0x0080u /*R3*/;
        hide |= menu_hide;
        input::pad_mask_frame(pad, hide);
    }

    // L3 + R3: a tap switches between the Studio camera and the game's camera; holding
    // both locks the shot camera where the current view is (or unlocks it). The Studio
    // camera starts from the game's view the first time in a session and then remembers
    // where it was left.
    constexpr uint16_t kCombo = XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
    const bool combo = (pad.held & kCombo) == kCombo;
    const ULONGLONG now = GetTickCount64();
    bool tapped = false;
    if (combo) {
        if (g_combo_since == 0) {
            g_combo_since = now;
            g_combo_used = false;
        } else if (!g_combo_used && now - g_combo_since >= kHoldMs) {
            g_combo_used = true;
            if (g_shot.locked) {
                g_shot.locked = false;
                PSP_INFO("shot camera: unlocked");
            } else {
                FreeCam pose = g_fc;
                if (g_fc.on || read_pose(cam_obj, pose)) {
                    g_shot.pose = pose;
                    g_shot.locked = true;
                    PSP_INFO("shot camera: locked at (%.2f, %.2f, %.2f) fov %.1f", pose.pos.x,
                             pose.pos.y, pose.pos.z, pose.fov);
                } else {
                    PSP_WARN("shot camera: could not read the camera");
                }
            }
        }
    } else if (g_combo_since != 0) {
        tapped = !g_combo_used;
        g_combo_since = 0;
    }
    if (tapped)
        set_studio(!g_fc.on, cam_obj);

    // The label in photo mode's top-right corner says which camera you look through.
    {
        char words[48];
        const uint32_t ms = capture::grab_exposure();
        char exposure[16] = "";
        if (ms >= 1000)
            std::snprintf(exposure, sizeof exposure, " - %u s", ms / 1000);
        else if (ms > 0)
            std::snprintf(exposure, sizeof exposure, " - 1/%u s", 1000 / ms);
        const capture::OutputFormat fmt = capture::grab_format();
        const ULONGLONG notice_until = g_notice_until;
        if (notice_until && GetTickCount64() < notice_until) {
            text_label_set(g_notice);
        } else {
        g_notice_until = 0;
        std::snprintf(words, sizeof words, "%s%s%s%s", g_fc.on ? "Studio camera" : "Game camera",
                      g_shot.locked ? " - shot locked" : "", exposure,
                      fmt == capture::OutputFormat::DngPng  ? " - RAW+PNG"
                      : fmt == capture::OutputFormat::DngJpg ? " - RAW+JPG"
                      : fmt == capture::OutputFormat::Jpg    ? " - JPG"
                                                            : "");
        text_label_set(words);
        }
    }

    g_shot_locked.store(g_shot.locked, std::memory_order_relaxed);
    // Viewing through the shot camera: the locked pose is applied every frame, and the
    // Studio camera's controls stay out of it.
    if (g_view.load(std::memory_order_relaxed) == static_cast<uint8_t>(View::Shot)) {
        if (g_shot.locked) {
            apply(cam_obj, g_shot.pose);
            return;
        }
        g_view.store(static_cast<uint8_t>(View::Game), std::memory_order_relaxed);
    }

    // A photo taken while the shot camera is locked is taken from the locked pose,
    // whichever camera you are looking through.
    static bool shooting_from_shot = false;
    // When the shutter opens, settings that cannot work together are sorted out once: a
    // shot camera far from the player is left out of a followed exposure (the photo is
    // taken from where you are looking instead), and the corner label says so.
    static bool s_was_shooting = false;
    static bool s_ignore_shot = false;
    const bool shooting = capture::grab_shooting();
    if (shooting && !s_was_shooting) {
        s_ignore_shot = false;
        FollowPose target;
        if (g_shot.locked && capture::grab_follow() && capture::grab_exposure() > 0 &&
            follow_read(target)) {
            const Vec3 d = g_shot.pose.pos - to_vec(target.pos);
            const double dist = std::sqrt(dot(d, d));
            if (dist > kFollowMaxDistance) {
                s_ignore_shot = true;
                notice("Shot camera skipped: following you");
                PSP_INFO("plan: shot camera is %.0f m from the player; photo taken from the "
                         "current view so it can follow", dist);
            }
        }
    }
    s_was_shooting = shooting;
    if (g_shot.locked && shooting && !s_ignore_shot) {
        if (!shooting_from_shot)
            PSP_INFO("shot camera: photo taken from the shot camera");
        shooting_from_shot = true;
        apply(cam_obj, g_shot.pose);
        return;
    }
    shooting_from_shot = false;

    // Hold R3 + RB/LB: photo format PNG -> RAW -> RAW+PNG (either camera).
    if ((pad.held & XINPUT_GAMEPAD_RIGHT_THUMB) &&
        (pad.pressed & (XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_LEFT_SHOULDER))) {
        const int dir = (pad.pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) ? 1 : 2;
        const auto next = static_cast<capture::OutputFormat>(
            (static_cast<int>(capture::grab_format()) + dir) % 3);
        capture::grab_set_format(next);
        PSP_INFO("format: %s", capture::grab_format_name(next));
    }

    if (!g_fc.on) {
        // The game's camera follows too: its pose when the exposure began is carried along.
        static bool s_base_set = false;
        static FreeCam s_base;
        // During any photo the game's camera is held where it was when the shutter opened,
        // so sub-pixel samples (super resolution) and following work through it too.
        if (capture::grab_shooting()) {
            if (!s_base_set)
                s_base_set = read_pose(cam_obj, s_base);
            if (s_base_set)
                apply(cam_obj, s_base);
        } else {
            if (s_base_set) {
                apply(cam_obj, s_base); // put the game's own pose back
                s_base_set = false;
            }
        }
        return;
    }

    // Hold R3: d-pad up/down = speed, left/right = exposure (the d-pad is hidden from
    // photo mode's menu while R3 is held).
    if ((pad.held & XINPUT_GAMEPAD_RIGHT_THUMB) && !(pad.held & XINPUT_GAMEPAD_LEFT_THUMB)) {
        if (pad.pressed & XINPUT_GAMEPAD_DPAD_UP)
            g_fc.speed = g_fc.speed * 2.0 > kMaxSpeed ? kMaxSpeed : g_fc.speed * 2.0;
        if (pad.pressed & XINPUT_GAMEPAD_DPAD_DOWN)
            g_fc.speed = g_fc.speed * 0.5 < kMinSpeed ? kMinSpeed : g_fc.speed * 0.5;
        const int step_dir = (pad.pressed & XINPUT_GAMEPAD_DPAD_RIGHT) ? 1
                             : (pad.pressed & XINPUT_GAMEPAD_DPAD_LEFT) ? -1
                                                                         : 0;
        if (step_dir != 0) {
            constexpr uint32_t kPresets[] = {0, 250, 500, 1000, 2000, 4000};
            constexpr int n = static_cast<int>(std::size(kPresets));
            const uint32_t cur = capture::grab_exposure();
            int at = 0;
            for (int i = 0; i < n; ++i)
                if (kPresets[i] == cur)
                    at = i;
            const uint32_t next = kPresets[(at + step_dir + n) % n];
            capture::grab_set_exposure(next);
            PSP_INFO("exposure: %u ms", next);
        }
    }

    if (!combo)
        step(pad, dt);
    apply(cam_obj, g_fc);
}

void camera_jitter_px(float x, float y, float view_height) noexcept
{
    g_jitter_view_h.store(view_height > 0.0f ? view_height : 0.0f, std::memory_order_relaxed);
    g_jitter_px_x.store(x, std::memory_order_relaxed);
    g_jitter_px_y.store(y, std::memory_order_relaxed);
}

uint64_t camera_frames() noexcept { return g_camera_frames.load(std::memory_order_acquire); }

bool camera_owns_pose() noexcept
{
    // The game's own camera is held by the plugin during a photo (camera_frame), so any
    // open photo mode camera can take sub-pixel offsets.
    return g_fc.on || g_shot.locked || GetTickCount64() - g_last_frame_ms.load(std::memory_order_relaxed) < 500;
}

void camera_set_studio(bool on, uintptr_t cam_obj) noexcept { (void)set_studio(on, cam_obj); }

bool camera_studio_on() noexcept { return g_studio_view.load(std::memory_order_relaxed); }

void camera_set_view(View v, uintptr_t cam_obj) noexcept
{
    switch (v) {
    case View::Shot:
        if (!g_shot.locked) {
            PSP_WARN("view: no shot camera is set; staying on the game camera");
            v = View::Game;
        }
        (void)set_studio(false, cam_obj);
        break;
    case View::Studio:
        (void)set_studio(true, cam_obj);
        break;
    case View::Game:
    default:
        (void)set_studio(false, cam_obj);
        break;
    }
    g_view.store(static_cast<uint8_t>(v), std::memory_order_relaxed);
}

View camera_view() noexcept
{
    const auto v = g_view.load(std::memory_order_relaxed);
    if (v == static_cast<uint8_t>(View::Shot) && g_shot.locked)
        return View::Shot;
    if (g_fc.on)
        return View::Studio;
    return View::Game;
}

bool camera_shot_locked() noexcept { return g_shot.locked; }

void camera_shot_reset() noexcept
{
    g_shot.locked = false;
    if (g_view.load(std::memory_order_relaxed) == static_cast<uint8_t>(View::Shot))
        g_view.store(static_cast<uint8_t>(View::Game), std::memory_order_relaxed);
    g_shot_locked.store(false, std::memory_order_relaxed);
    PSP_INFO("view: shot camera cleared");
}

bool camera_shot_lock_here(uintptr_t cam_obj) noexcept
{
    FreeCam pose = g_fc;
    if (!g_fc.on && !read_pose(cam_obj, pose))
        return false;
    g_shot.pose = pose;
    g_shot.locked = true;
    g_shot_locked.store(true, std::memory_order_relaxed);
    PSP_INFO("shot camera: locked at (%.2f, %.2f, %.2f) fov %.1f", pose.pos.x, pose.pos.y,
             pose.pos.z, pose.fov);
    return true;
}

// --- noclip ------------------------------------------------------------------------
//
// The photo camera's update runs a shape test and, on a hit, pushes the camera back
// along the hit normal (the bump at walls and bodies). The test's result is stored at
// camera+0x6F70 and branched on right after; storing 0 instead leaves the camera
// unclamped, for both the game's and the Studio's camera. Same length, verified site.
namespace {
constexpr uint32_t kCollisionRva = 0x0322'3366;
constexpr uint8_t kCollisionOriginal[] = {0x88, 0x86, 0x70, 0x6F, 0x00, 0x00};
constexpr uint8_t kCollisionPatched[] = {0x31, 0xC0, 0x90, 0x90, 0x90, 0x90};
bool g_noclip = false;
} // namespace

bool camera_noclip(bool on) noexcept
{
    const uintptr_t site = core::image().at(kCollisionRva);
    const auto& want = on ? kCollisionPatched : kCollisionOriginal;
    const auto& from = on ? kCollisionOriginal : kCollisionPatched;
    if (core::image_matches(kCollisionRva, want)) {
        g_noclip = on;
        return true;
    }
    if (!core::image_matches(kCollisionRva, from)) {
        PSP_WARN("camera: collision site at rva 0x%X is not as expected; noclip not changed", kCollisionRva);
        return false;
    }
    if (!core::write_protected(site, want)) {
        PSP_WARN("camera: could not write the collision site");
        return false;
    }
    g_noclip = on;
    PSP_INFO("camera: noclip %s (photo camera collision push %s)", on ? "on" : "off",
             on ? "bypassed" : "restored");
    return true;
}

bool camera_noclip_on() noexcept { return g_noclip; }

void camera_notice(const char* words) noexcept
{
    notice(words);
}

void camera_set_motion_blur(int pct) noexcept
{
    g_mb_pct.store(pct < 0 ? -1 : (pct > 100 ? 100 : pct), std::memory_order_relaxed);
}

int camera_motion_blur() noexcept
{
    return g_mb_pct.load(std::memory_order_relaxed);
}

} // namespace game
