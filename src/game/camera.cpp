#include "game/camera.hpp"
#include "game/text_label.hpp"

#include "capture/grab.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "game/follow.hpp"
#include "game/resolve.hpp"
#include "game/sites.hpp"
#include "game/timeflow.hpp"
#include "input/pad.hpp"
#include "input/pad_mask.hpp"
#include "studio/menu.hpp"

#include <windows.h>

#include <xinput.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>

#include <atomic>
#include <string>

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
constexpr double kFovRate = 30.0;  // degrees per second at 50 degrees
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

    // Zoom: RT in (narrower), LT out (wider), over the full 1..130 degree range, faster
    // the wider it is so long lenses stay fine to adjust.
    const double rate = kFovRate * (0.15 + fc.fov / 60.0);
    double fov = fc.fov + (pad.lt - pad.rt) * rate * dt;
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

// The last pose apply_raw wrote, without the sub-pixel offset, for camera_pre_update.
FreeCam g_applied;
bool g_applied_now = false;  // apply_raw ran this camera frame

void apply_raw(uintptr_t cam_obj, const FreeCam& fc) noexcept
{
    g_applied = fc;
    g_applied_now = true;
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
        const bool accumulating = capture::grab_shooting() && capture::grab_exposure_us() > 0;
        target = accumulating ? 0.0f : static_cast<float>(want);
        g_mb_wrote = true;
    }
    if (cur != target)
        core::guarded_store(cam_obj + kMotionBlur, &target, sizeof target);
}

// --- Depth of field probe (Hermes 02 Â§2) -----------------------------------------------
// Aperture and focus reach the camera through two natives: _SET_CAM_FOCUS_DISTANCE writes
// +0x34C (and +0x350 = 1.0), _SET_CUSTOM_CAM_DOF_PARAMS keeps a 0x70-byte object at +0x280.
// What the fields mean is not mapped yet, so this logs them every time they change, with the
// view in use, until the Studio camera's depth of field can be checked against the game's.
constexpr uint32_t kDofObject = 0x280;
constexpr uint32_t kDofWindow = 0x330; // +0x330..+0x36F as floats, focus at +0x34C
uint8_t g_dof_last[0x70 + 0x40 + 8] = {};
uint32_t g_dof_lines = 0;
bool g_dof_last_view = false;

void dof_probe(uintptr_t cam_obj, bool fresh) noexcept
{
    if (fresh)
        g_dof_lines = 0;
    if (g_dof_lines >= 400)
        return;
    uint8_t now[sizeof g_dof_last] = {};
    uintptr_t obj = 0;
    if (!core::guarded_copy(&obj, cam_obj + kDofObject, sizeof obj))
        return;
    std::memcpy(now, &obj, sizeof obj);
    if (!core::guarded_copy(now + 8, cam_obj + kDofWindow, 0x40))
        return;
    if (obj)
        (void)core::guarded_copy(now + 8 + 0x40, obj, 0x70);
    if (!fresh && g_dof_last_view == g_fc.on && std::memcmp(now, g_dof_last, sizeof now) == 0)
        return;
    std::memcpy(g_dof_last, now, sizeof now);
    g_dof_last_view = g_fc.on;
    ++g_dof_lines;
    float w[16];
    std::memcpy(w, now + 8, sizeof w);
    PSP_INFO("dof: %s view, +0x330: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f "
             "[focus %.3f] | %.3f %.3f %.3f %.3f",
             g_fc.on ? "studio" : "game", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8],
             w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
    if (!obj) {
        PSP_INFO("dof: no params object at +0x280");
        return;
    }
    const uint8_t* o = now + 8 + 0x40;
    auto f = [o](uint32_t off) { float v; std::memcpy(&v, o + off, 4); return v; };
    auto u = [o](uint32_t off) { uint32_t v; std::memcpy(&v, o + off, 4); return v; };
    PSP_INFO("dof: params %p: +08 %.3f %.3f  +10 %08X  +20 %.3f %.3f %.3f %.3f  +30 %08X  "
             "+48 %02X %02X %02X  +50 %.3f %.3f %.3f %.3f  +60 %08X  +64 %02X %02X  +68 %08X",
             reinterpret_cast<void*>(obj), f(0x08), f(0x0C), u(0x10), f(0x20), f(0x24), f(0x28),
             f(0x2C), u(0x30), o[0x48], o[0x49], o[0x4A], f(0x50), f(0x54), f(0x58), f(0x5C),
             u(0x60), o[0x64], o[0x65], u(0x68));
}

// --- Pose-copy scan -----------------------------------------------------------------------
// Depth of field follows the game camera while the Studio camera is the view, so something
// the blur is computed from still holds the game's pose. While the Studio camera is on, this
// looks through the photo camera object for other copies of the game's own pose (the one its
// update just wrote, before ours replaced it): world position as three floats, the packed
// position's remainders, and the forward vector. Logged every 2 s, a few times a session.
ULONGLONG g_scan_at = 0;
uint32_t g_scan_count = 0;

void pose_copy_scan(uintptr_t cam_obj, const FreeCam& game, bool fresh) noexcept
{
    if (fresh)
        g_scan_count = 0;
    if (!g_fc.on || g_scan_count >= 8)
        return;
    const ULONGLONG now = GetTickCount64();
    if (now - g_scan_at < 2000)
        return;
    g_scan_at = now;
    ++g_scan_count;
    constexpr uint32_t kFrom = 0x80, kTo = 0x7400;
    static float buf[(kTo - kFrom) / 4];
    if (!core::guarded_copy(buf, cam_obj + kFrom, sizeof buf))
        return;
    const auto rem = [](double v) {
        const double c = std::trunc(v / cam::kCellSize);
        return v - c * cam::kCellSize;
    };
    const double px = game.pos.x, py = game.pos.y, pz = game.pos.z;
    const double rx = rem(px), ry = rem(py);
    const double sx = g_fc.pos.x, sy = g_fc.pos.y, sz = g_fc.pos.z;
    char line[1000];
    int len = std::snprintf(line, sizeof line,
                            "posescan #%u: game pos (%.2f, %.2f, %.2f) fwd (%.3f, %.3f, %.3f), studio pos "
                            "(%.2f, %.2f, %.2f):",
                            g_scan_count, px, py, pz, game.fwd.x, game.fwd.y, game.fwd.z, sx, sy, sz);
    int hits = 0;
    const auto near3 = [&](size_t i, double a, double b, double c, double tol) {
        return std::fabs(buf[i] - a) < tol && std::fabs(buf[i + 1] - b) < tol &&
               std::fabs(buf[i + 2] - c) < tol;
    };
    for (size_t i = 0; i + 2 < std::size(buf) && hits < 40; ++i) {
        const uint32_t off = kFrom + static_cast<uint32_t>(i) * 4;
        const char* what = nullptr;
        if (near3(i, px, py, pz, 0.05))
            what = "world";
        else if (near3(i, rx, ry, pz, 0.05))
            what = "packed";
        else if (near3(i, game.fwd.x, game.fwd.y, game.fwd.z, 0.002))
            what = "fwd";
        else if (near3(i, sx, sy, sz, 0.05))
            what = "STUDIOworld";
        if (!what)
            continue;
        ++hits;
        len += std::snprintf(line + len, sizeof line - static_cast<size_t>(len), " %s@+0x%X", what, off);
        if (len > static_cast<int>(sizeof line) - 32)
            break;
    }
    PSP_INFO("%s%s", line, hits ? "" : " none");
}

// --- Autofocus (L3 alone) ---------------------------------------------------------------
// Photo mode's own L3 action (reset the camera) is not sent, and its prompt reads "Autofocus"
// (studio/menu.cpp). A press of L3 on its own measures the distance to the player (or their
// vehicle) along the view and sets Focus Distance to it, on the slider's own steps: the photo
// state object's slider position (+0x3A8, 0..1 over 0.2..20 m), which the game turns into
// metres (+0x94) and the photo camera's lens frame (camera +0x4990 -> +0x144) itself, and the
// script's record for the row, which it pushes again whenever any camera setting changes
// (found live, Dec 18). So the blur, the focus guide and the slider all follow.
constexpr uint32_t kFocusSrc = 0x4990; // photo camera: focus distance the game copies each frame
constexpr double kFocusUp = 0.55; // metres above the entity origin: chest/face height on foot
constexpr int kFocusCheckFrames = 30;


struct Autofocus {
    bool l3_clean = false; // L3 went down without R3
    bool l3_down = false;
    int check_in = 0;      // frames until the follow-up log line
    float want = 0;
    int rewrites = 0;      // times the game had put another value back since the press
};
Autofocus g_af;

// The photo state object, or 0 when its slot or class does not check out.
uintptr_t photo_state() noexcept
{
    const uintptr_t slot = game::resolved().photo_state;
    if (!slot)
        return 0;
    uintptr_t obj = 0, vt = 0;
    if (!core::guarded_copy(&obj, slot, sizeof obj) || !obj)
        return 0;
    if (!core::guarded_copy(&vt, obj, sizeof vt) ||
        vt != core::image().at(game::sites::kPhotoStateVtable))
        return 0;
    return obj;
}

void autofocus_frame(const input::Pad& pad, uintptr_t cam_obj, bool fresh) noexcept
{
    namespace st = game::sites::state;
    if (fresh) {
        g_af = {};
        studio::menu_session_start();
    }
    const bool l3 = (pad.held & XINPUT_GAMEPAD_LEFT_THUMB) != 0;
    const bool r3 = (pad.held & XINPUT_GAMEPAD_RIGHT_THUMB) != 0;
    bool fire = false;
    if (l3 && !g_af.l3_down)
        g_af.l3_clean = !r3;
    if (l3 && r3)
        g_af.l3_clean = false;
    if (!l3 && g_af.l3_down && g_af.l3_clean)
        fire = true;
    if (l3 != g_af.l3_down)
        PSP_DEBUG("autofocus: L3 %s (R3 %s, clean %d, view %s)", l3 ? "down" : "up", r3 ? "held" : "up",
                 g_af.l3_clean ? 1 : 0, g_fc.on ? "studio" : "game");
    g_af.l3_down = l3;

    // The game may put its own value back over ours for a few frames after the press
    // (the native reset, the menu): hold ours until the follow-up line.
    if (g_af.check_in > 0) {
        if (const uintptr_t obj = photo_state()) {
            const float slider = std::round((g_af.want - st::kFocusMin) /
                                            (st::kFocusMax - st::kFocusMin) *
                                            static_cast<float>(studio::kFocusSteps)) /
                                 static_cast<float>(studio::kFocusSteps);
            float now = 0;
            if (core::guarded_copy(&now, obj + st::kFocusSlider, sizeof now) &&
                std::fabs(now - slider) > 1e-5f) {
                core::guarded_store(obj + st::kFocusSlider, &slider, sizeof slider);
                ++g_af.rewrites;
            }
        }
    }

    if (g_af.check_in > 0 && --g_af.check_in == 0) {
        float cam_focus = 0, metres = 0;
        core::guarded_copy(&cam_focus, cam_obj + kFocusSrc, sizeof cam_focus);
        if (const uintptr_t obj = photo_state())
            core::guarded_copy(&metres, obj + st::kFocusMetres, sizeof metres);
        PSP_DEBUG("autofocus: %d frames later Focus Distance %.2f m, camera %.2f m (wanted %.2f, "
                 "put back %d times)",
                 kFocusCheckFrames, metres, cam_focus, g_af.want, g_af.rewrites);
    }
    if (!fire)
        return;

    const uintptr_t obj = photo_state();
    if (!obj) {
        PSP_WARN("autofocus: photo state object not found; focus left alone");
        return;
    }
    FreeCam view = g_fc;
    if (g_shot.locked && g_view.load(std::memory_order_relaxed) == static_cast<uint8_t>(View::Shot))
        view = g_shot.pose;
    else if (!g_fc.on && !read_pose(cam_obj, view)) {
        PSP_WARN("autofocus: could not read the camera's pose");
        return;
    }
    FollowPose target;
    if (!follow_read(target)) {
        PSP_WARN("autofocus: no character to focus on");
        notice("Autofocus: no character to focus on");
        return;
    }
    const Vec3 aim = to_vec(target.pos) + kWorldUp * kFocusUp;
    const Vec3 d = aim - view.pos;
    double dist = dot(d, normalize(view.fwd)); // the focus plane is along the view
    if (dist < 0.1)
        dist = std::sqrt(dot(d, d));
    if (dist < 0.05 || dist > 2000.0) {
        notice("Autofocus: character is out of range");
        return;
    }
    const float metres = static_cast<float>(
        std::clamp(dist, static_cast<double>(st::kFocusMin), static_cast<double>(st::kFocusMax)));
    // On the slider's own steps, so the engine value, the slider and its readout agree.
    const uint32_t step = static_cast<uint32_t>(std::lround(
        std::clamp((metres - st::kFocusMin) / (st::kFocusMax - st::kFocusMin), 0.0f, 1.0f) *
        static_cast<float>(studio::kFocusSteps)));
    const float slider = static_cast<float>(step) / static_cast<float>(studio::kFocusSteps);
    float before = 0;
    core::guarded_copy(&before, obj + st::kFocusMetres, sizeof before);
    if (!core::guarded_store(obj + st::kFocusSlider, &slider, sizeof slider)) {
        PSP_WARN("autofocus: could not write the Focus Distance slider");
        return;
    }
    (void)studio::menu_set_focus_step(step);
    g_af.want = st::kFocusMin + slider * (st::kFocusMax - st::kFocusMin);
    g_af.check_in = kFocusCheckFrames;
    g_af.rewrites = 0;
    char words[48];
    if (metres < dist - 0.01)
        std::snprintf(words, sizeof words, "Autofocus - %.2f m (max)", metres);
    else
        std::snprintf(words, sizeof words, "Autofocus - %.2f m", metres);
    notice(words);
    PSP_INFO("autofocus: %.2f m to the character, Focus Distance %.2f -> %.2f m (slider %.4f)", dist,
             before, metres, slider);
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
    g_applied_now = false;
    g_camera_frames.fetch_add(1, std::memory_order_release);
    g_last_frame_ms.store(GetTickCount64(), std::memory_order_relaxed);
    motion_blur_frame(cam_obj, fresh);
    dof_probe(cam_obj, fresh);
    {
        FreeCam game_pose = g_fc;
        if (read_pose(cam_obj, game_pose))
            pose_copy_scan(cam_obj, game_pose, fresh);
    }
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
    autofocus_frame(pad, cam_obj, fresh);

    // The label in photo mode's top-right corner says which camera you look through.
    {
        char words[48];
        const uint32_t us = capture::grab_exposure_us();
        char exposure[20] = "";
        if (us > 0) {
            char t[16];
            capture::grab_exposure_words(us, t, sizeof t);
            std::snprintf(exposure, sizeof exposure, " - %s", t);
        }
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
                      : fmt == capture::OutputFormat::Dng    ? " - RAW"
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
        if (g_shot.locked && capture::grab_follow() && capture::grab_exposure_us() > 0 &&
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
            const uint32_t next = capture::grab_exposure_step(capture::grab_exposure_us(), step_dir);
            capture::grab_set_exposure_us(next);
            PSP_INFO("exposure: %u us", next);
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


// --- Driving the update's inputs ----------------------------------------------------------
// camPhoto::vf32 (0x03222D50, decompile) builds the pose it writes at +0x20..+0x50 from:
//   +0x3B50  position, packed like +0x50 (the plain path)
//   +0x35B0  position as world floats (the collision path, pulled back along +0x2F40)
//   +0x5980  the axis it writes to +0x40 (normalised)
//   +0x4310  the reference it crosses with that axis for +0x20, then +0x30 = +0x20 x +0x40
// Depth of field follows the game camera while only the result is overwritten, so the
// focus is measured from a pose the game computes from these. Writing the Studio pose here
// before the update moves the camera itself.
namespace src {
constexpr uint32_t kPacked = 0x3B50;
constexpr uint32_t kWorld = 0x35B0;
constexpr uint32_t kAxis40 = 0x5980;
constexpr uint32_t kRef = 0x4310;
} // namespace src

#pragma warning(push)
#pragma warning(disable : 4324) // padding after the 16-byte-aligned lanes is expected
struct SourceSave {
    bool have = false;
    Lane4 packed, world, axis, ref;
};
#pragma warning(pop)
SourceSave g_src_save;
int g_drive_source = -1; // -1 = not read yet

bool drive_source_enabled() noexcept
{
    if (g_drive_source < 0) {
        g_drive_source = 1;
        HMODULE self = nullptr;
        wchar_t path[MAX_PATH] = {};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&drive_source_enabled), &self) &&
            GetModuleFileNameW(self, path, MAX_PATH)) {
            std::wstring ini = path;
            const size_t dot = ini.find_last_of(L'.');
            ini = (dot == std::wstring::npos ? ini : ini.substr(0, dot)) + L".ini";
            g_drive_source = GetPrivateProfileIntW(L"studio", L"drive_source", 1, ini.c_str()) != 0;
        }
        PSP_INFO("camera: drive the update's inputs while the Studio/shot camera is the view: %s",
                 g_drive_source ? "on" : "off ([studio] drive_source=0)");
    }
    return g_drive_source == 1;
}

void camera_pre_update(uintptr_t cam_obj) noexcept
{
    if (!drive_source_enabled())
        return;
    const bool drive = g_applied_now; // our pose was the view on the last camera frame
    if (!drive) {
        if (g_src_save.have) {
            core::guarded_store(cam_obj + src::kPacked, &g_src_save.packed, sizeof(Lane4));
            core::guarded_store(cam_obj + src::kWorld, &g_src_save.world, sizeof(Lane4));
            core::guarded_store(cam_obj + src::kAxis40, &g_src_save.axis, sizeof(Lane4));
            core::guarded_store(cam_obj + src::kRef, &g_src_save.ref, sizeof(Lane4));
            g_src_save.have = false;
            PSP_INFO("camera: game camera inputs put back");
        }
        return;
    }
    if (!g_src_save.have) {
        const auto p = core::read<Lane4>(cam_obj + src::kPacked);
        const auto w = core::read<Lane4>(cam_obj + src::kWorld);
        const auto a = core::read<Lane4>(cam_obj + src::kAxis40);
        const auto r = core::read<Lane4>(cam_obj + src::kRef);
        if (!p || !w || !a || !r)
            return;
        g_src_save = {true, *p, *w, *a, *r};
        PSP_INFO("camera: driving the update's inputs; saved +3B50 (%.2f %.2f %.2f) +35B0 (%.2f %.2f %.2f) "
                 "+5980 (%.3f %.3f %.3f) +4310 (%.3f %.3f %.3f)",
                 p->v[0], p->v[1], p->v[2], w->v[0], w->v[1], w->v[2], a->v[0], a->v[1], a->v[2],
                 r->v[0], r->v[1], r->v[2]);
    }
    const FreeCam& fc = g_applied;
    // Packed position: the same layout and split as +0x50.
    {
        const double cx = std::trunc(fc.pos.x / cam::kCellSize);
        const double cy = std::trunc(fc.pos.y / cam::kCellSize);
        if (std::fabs(cx) <= 32767.0 && std::fabs(cy) <= 32767.0) {
            const PackedPos packed{static_cast<float>(fc.pos.x - cx * cam::kCellSize),
                                   static_cast<float>(fc.pos.y - cy * cam::kCellSize),
                                   static_cast<float>(fc.pos.z), static_cast<int16_t>(cx),
                                   static_cast<int16_t>(cy)};
            core::guarded_store(cam_obj + src::kPacked, &packed, sizeof packed);
        }
    }
    write_vec(cam_obj, src::kWorld, fc.pos, g_src_save.world.v[3]);
    write_vec(cam_obj, src::kAxis40, fc.up, g_src_save.axis.v[3]);
    write_vec(cam_obj, src::kRef, fc.fwd, g_src_save.ref.v[3]);
}

} // namespace game
