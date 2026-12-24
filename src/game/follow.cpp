#include "game/follow.hpp"

#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "game/photo_mode.hpp"
#include "game/sites.hpp"

#include <vise_game.hpp>

#include <array>
#include <atomic>
#include <cmath>

namespace game {

namespace {

// object* lookup(const handle*): handle to entity object (05g).
constexpr uint32_t kHandleToObjectRva = 0x00D3'6970;
constexpr std::array<uint8_t, 16> kHandleToObjectBytes = {0x48, 0x83, 0xEC, 0x38, 0x48, 0x8B,
                                                          0x01, 0x48, 0x8B, 0x49, 0x08, 0x48,
                                                          0x89, 0x44, 0x24, 0x28};
using HandleToObjectFn = void*(const vise::NativeHandle* handle);

// Where an entity keeps its pose: a packed position (rem_x, rem_y, z, i16 cell_x, i16 cell_y)
// with the basis rows right / forward / up just before it, the same shape as the camera's.
// Expected at +0x70 / +0x40; checked against the natives and searched for otherwise.
constexpr uint32_t kGuessPos = 0x70;
constexpr uint32_t kScanEnd = 0x300;

std::atomic<uintptr_t> g_obj{0};
std::atomic<uint32_t> g_pos_off{0};
std::atomic<uint32_t> g_fwd_off{0}; // 0: position only; right = fwd - 0x10, up = fwd + 0x10
std::atomic<bool> g_in_vehicle{false}; // the last resolved target was the player's vehicle
// The player's person object and, in a vehicle, the vehicle's control-property object (10c
// §4.1: 0x4EC2D10(vehicle id at +0x9C) holds throttle/brake/steering/handbrake/yaw).
std::atomic<uintptr_t> g_player_ped{0};
std::atomic<uintptr_t> g_vehicle_ctrl{0};
std::atomic<uintptr_t> g_vehicle_gearbox{0};
constexpr uint32_t kCtrlObjectRva = 0x04EC'2D10;
constexpr std::array<uint8_t, 16> kCtrlObjectBytes = {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D,
                                                      0x00, 0x00, 0x04, 0x00, 0x75, 0x3A, 0x81, 0xE1};
using CtrlObjectFn = void*(uint32_t entity_id);
// The same kind of lookup for the part with the gearbox state, which starts at +0x10 of it.
constexpr uint32_t kGearboxPartRva = 0x0505'6860;

bool read_packed(uintptr_t at, double out[3]) noexcept
{
    struct {
        float rx, ry, z;
        int16_t cx, cy;
    } p{};
    if (!core::guarded_copy(&p, at, sizeof p))
        return false;
    if (!std::isfinite(p.rx) || !std::isfinite(p.ry) || !std::isfinite(p.z))
        return false;
    out[0] = p.cx * static_cast<double>(sites::cam::kCellSize) + p.rx;
    out[1] = p.cy * static_cast<double>(sites::cam::kCellSize) + p.ry;
    out[2] = p.z;
    return true;
}

bool read_vec(uintptr_t at, double out[3]) noexcept
{
    float v[3] = {};
    if (!core::guarded_copy(v, at, sizeof v))
        return false;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(v[i]))
            return false;
        out[i] = v[i];
    }
    return true;
}

double dot3(const double a[3], const double b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

bool unit(const double v[3]) { return std::fabs(dot3(v, v) - 1.0) < 0.02; }

// Finds the packed position near `want` and the forward row matching `fwd`.
void locate(uintptr_t obj, const vise::Vec3& want, const vise::Vec3& fwd, uint32_t& pos_off,
            uint32_t& fwd_off) noexcept
{
    pos_off = fwd_off = 0;
    const double w[3] = {want.x, want.y, want.z};
    auto near_want = [&](uint32_t off, double tol) {
        double p[3];
        if (!read_packed(obj + off, p))
            return false;
        const double d[3] = {p[0] - w[0], p[1] - w[1], p[2] - w[2]};
        return dot3(d, d) < tol * tol;
    };
    if (near_want(kGuessPos, 2.0)) {
        pos_off = kGuessPos;
    } else {
        for (uint32_t off = 0x10; off < kScanEnd; off += 0x10)
            if (near_want(off, 2.0)) {
                pos_off = off;
                break;
            }
    }
    if (!pos_off)
        return;
    const double f[3] = {fwd.x, fwd.y, fwd.z};
    for (uint32_t off = 0x10; off + 0x10 <= pos_off && off >= 0x10 && pos_off - off <= 0x60;
         off += 0x10) {
        double v[3], r[3], u[3];
        if (!read_vec(obj + off, v) || !unit(v) || dot3(v, f) < 0.99)
            continue;
        if (!read_vec(obj + off - 0x10, r) || !read_vec(obj + off + 0x10, u) || !unit(r) ||
            !unit(u) || std::fabs(dot3(r, v)) > 0.02 || std::fabs(dot3(u, v)) > 0.02 ||
            std::fabs(dot3(r, u)) > 0.02)
            continue;
        fwd_off = off;
        return;
    }
}

} // namespace

void follow_tick(const vise::Host& host) noexcept
{
    static bool checked = false, usable = false;
    if (!checked) {
        checked = true;
        usable = core::image_matches(kHandleToObjectRva, kHandleToObjectBytes);
        if (!usable)
            PSP_WARN("follow: handle lookup bytes differ; following the player is off");
    }
    if (!usable)
        return;
    // Nothing is looked up while photo mode is open: the player cannot change vehicle then,
    // and the script fiber only runs during a long exposure's world updates, where no extra
    // native or entity lookup should share the update with the world.
    if (photo_camera_live())
        return;
    static uint32_t frame = 0;
    if (++frame % 10 != 1)
        return;
    const auto player = vise::game::Player::local(host);
    vise::NativeHandle target = player.current_vehicle().handle();
    const bool in_vehicle = target.valid();
    g_in_vehicle.store(in_vehicle, std::memory_order_release);
    auto* fn = reinterpret_cast<HandleToObjectFn*>(core::image().at(kHandleToObjectRva));
    {
        const vise::NativeHandle ped_handle = player.ped_handle();
        g_player_ped.store(ped_handle.valid() ? reinterpret_cast<uintptr_t>(fn(&ped_handle)) : 0,
                           std::memory_order_release);
    }
    if (!in_vehicle)
        target = player.ped_handle();
    if (!target.valid()) {
        g_obj.store(0, std::memory_order_release);
        g_vehicle_ctrl.store(0, std::memory_order_release);
        g_vehicle_gearbox.store(0, std::memory_order_release);
        return;
    }
    const auto obj = reinterpret_cast<uintptr_t>(fn(&target));
    {
        static const bool ctrl_ok = core::image_matches(kCtrlObjectRva, kCtrlObjectBytes);
        uintptr_t ctrl = 0;
        uint32_t id = 0;
        if (in_vehicle && obj && ctrl_ok && core::guarded_copy(&id, obj + 0x9C, sizeof id) && id)
            ctrl = reinterpret_cast<uintptr_t>(
                reinterpret_cast<CtrlObjectFn*>(core::image().at(kCtrlObjectRva))(id));
        if (ctrl != g_vehicle_ctrl.load(std::memory_order_relaxed))
            PSP_INFO("follow: vehicle control object 0x%llX (id %08X)",
                     static_cast<unsigned long long>(ctrl), id);
        g_vehicle_ctrl.store(ctrl, std::memory_order_release);
        static const bool gearbox_ok = core::image_matches(kGearboxPartRva, kCtrlObjectBytes);
        uintptr_t part = 0;
        if (in_vehicle && obj && gearbox_ok && id)
            part = reinterpret_cast<uintptr_t>(
                reinterpret_cast<CtrlObjectFn*>(core::image().at(kGearboxPartRva))(id));
        g_vehicle_gearbox.store(part ? part + 0x10 : 0, std::memory_order_release);
    }
    if (!obj) {
        g_obj.store(0, std::memory_order_release);
        return;
    }
    // Re-check the layout whenever the target changes, and once in a while otherwise.
    static uintptr_t s_checked_obj = 0;
    if (obj == s_checked_obj && frame % 300 != 1)
        return;
    const vise::game::Entity ent(host, target);
    const vise::Vec3 coords = ent.coords(false);
    const vise::Vec3 fwd = ent.forward();
    uint32_t pos_off = 0, fwd_off = 0;
    locate(obj, coords, fwd, pos_off, fwd_off);
    if (obj != s_checked_obj || pos_off != g_pos_off.load() || fwd_off != g_fwd_off.load())
        PSP_INFO("follow: %s object 0x%llX, position at +0x%X, basis %s (+0x%X), coords (%.2f, %.2f, %.2f)",
                 in_vehicle ? "vehicle" : "player", static_cast<unsigned long long>(obj), pos_off,
                 fwd_off ? "found" : "not found", fwd_off, coords.x, coords.y, coords.z);
    s_checked_obj = obj;
    g_pos_off.store(pos_off, std::memory_order_relaxed);
    g_fwd_off.store(fwd_off, std::memory_order_relaxed);
    g_obj.store(pos_off ? obj : 0, std::memory_order_release);
}

bool follow_read(FollowPose& out) noexcept
{
    const uintptr_t obj = g_obj.load(std::memory_order_acquire);
    const uint32_t pos_off = g_pos_off.load(std::memory_order_relaxed);
    const uint32_t fwd_off = g_fwd_off.load(std::memory_order_relaxed);
    if (!obj || !pos_off || !read_packed(obj + pos_off, out.pos))
        return false;
    out.rotation = fwd_off && read_vec(obj + fwd_off - 0x10, out.right) &&
                   read_vec(obj + fwd_off, out.fwd) && read_vec(obj + fwd_off + 0x10, out.up) &&
                   unit(out.right) && unit(out.fwd) && unit(out.up);
    return true;
}

uintptr_t follow_player_ped() noexcept { return g_player_ped.load(std::memory_order_acquire); }

uintptr_t follow_vehicle_ctrl() noexcept
{
    return g_in_vehicle.load(std::memory_order_acquire) ? g_vehicle_ctrl.load(std::memory_order_acquire)
                                                         : 0;
}

uintptr_t follow_vehicle_gearbox() noexcept
{
    return g_in_vehicle.load(std::memory_order_acquire)
               ? g_vehicle_gearbox.load(std::memory_order_acquire)
               : 0;
}

bool follow_in_vehicle() noexcept
{
    return g_in_vehicle.load(std::memory_order_acquire);
}

} // namespace game
