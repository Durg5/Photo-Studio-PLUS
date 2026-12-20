// Saves photos by capturing the game window with Windows' own window capture.
//
// The game's image only exists, finished, in the runner's swapchain; capturing the
// window gets exactly that without hooking anyone's Present. Frames are taken as
// 16-bit float (scRGB) so HDR output is captured faithfully, then tone mapped to
// 8-bit sRGB and written as PNG with WIC.

#include "capture/grab.hpp"
#include "capture/dng.hpp"
#include "capture/super.hpp"

#include "core/log.hpp"
#include "game/camera.hpp"
#include "game/follow.hpp"
#include "game/timeflow.hpp"
#include "game/upscaler.hpp"
#include "studio/version.hpp"

#include <windows.h>

#include <dwmapi.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <shlobj.h>
#include <wincodec.h>

#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <iterator>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "dwmapi.lib")

namespace capture {

namespace {

std::wstring settings_path() noexcept;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

std::thread g_thread;
std::mutex g_mutex;
std::condition_variable g_cv;
unsigned g_pending = 0;
// Captures asked for and captures finished, so the game's shutter call can wait for the
// frames it asked for instead of returning while they are still being taken.
std::atomic<uint64_t> g_seq{0};
std::atomic<uint64_t> g_finished{0};
std::mutex g_fin_mutex;
std::condition_variable g_fin_cv;
std::atomic<OutputFormat> g_format{OutputFormat::Png};
std::atomic<uint32_t> g_exposure_us{0};
std::atomic<uint32_t> g_super{1};
std::atomic<bool> g_follow{false};
std::atomic<bool> g_shooting{false};
bool g_stop = false;

// --- window ---------------------------------------------------------------

struct FindCtx {
    DWORD pid;
    HWND best;
    long long best_area;
};

BOOL CALLBACK find_window_cb(HWND hwnd, LPARAM lp)
{
    auto* ctx = reinterpret_cast<FindCtx*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER))
        return TRUE;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc))
        return TRUE;
    const long long area = static_cast<long long>(rc.right) * rc.bottom;
    if (area > ctx->best_area) {
        ctx->best = hwnd;
        ctx->best_area = area;
    }
    return TRUE;
}

// The largest visible top-level window of this process: the game's output window.
HWND game_window() noexcept
{
    FindCtx ctx{GetCurrentProcessId(), nullptr, 0};
    EnumWindows(find_window_cb, reinterpret_cast<LPARAM>(&ctx));
    return ctx.best;
}

// --- HDR ------------------------------------------------------------------

// Linear scRGB value of SDR white on the window's display (1.0 when not HDR).
float sdr_white(HWND hwnd) noexcept
{
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(mon, &mi))
        return 1.0f;

    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS)
        return 1.0f;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(),
                           nullptr) != ERROR_SUCCESS)
        return 1.0f;
    for (UINT32 i = 0; i < np; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof src;
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS ||
            lstrcmpiW(src.viewGdiDeviceName, mi.szDevice) != 0)
            continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof white;
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel)
            return static_cast<float>(white.SDRWhiteLevel) / 1000.0f;
    }
    return 1.0f;
}

float half_to_float(uint16_t h) noexcept;

// All 65536 half values, converted once.
const float* half_table() noexcept
{
    static const std::vector<float> table = [] {
        std::vector<float> t(65536);
        for (uint32_t i = 0; i < 65536; ++i)
            t[i] = half_to_float(static_cast<uint16_t>(i));
        return t;
    }();
    return table.data();
}

inline float half(uint16_t h) noexcept { return half_table()[h]; }

float half_to_float(uint16_t h) noexcept
{
    const uint32_t sign = (h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1F;
    uint32_t mant = h & 0x3FF;
    uint32_t bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else { // subnormal
            exp = 1;
            while (!(mant & 0x400)) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x3FF;
            bits = sign | ((exp + 112) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112) << 23) | (mant << 13);
    }
    float f;
    std::memcpy(&f, &bits, sizeof f);
    return f;
}

// Linear (SDR white = 1) to an sRGB byte, with a soft shoulder above 0.8 so
// HDR highlights roll off instead of clipping hard.
uint8_t to_srgb8(float x) noexcept
{
    if (!(x > 0.0f))
        return 0;
    constexpr float knee = 0.8f;
    if (x > knee)
        x = knee + (1.0f - knee) * (1.0f - std::exp(-(x - knee) / (1.0f - knee)));
    const float s = x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
    const float v = s * 255.0f + 0.5f;
    return static_cast<uint8_t>(v >= 255.0f ? 255.0f : v);
}

// --- where photos go ---------------------------------------------------------

std::wstring env_dir(const wchar_t* name) noexcept
{
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    return n && n < std::size(buf) ? std::wstring(buf, n) : std::wstring();
}

bool is_dir(const std::wstring& p) noexcept
{
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// The runner keeps its own screenshots in "<data directory>\screenshots", and photos go
// beside them. Its data directory comes from its data-directory variable when set, else a "data" folder beside
// the running executable when one exists (a portable install), else
// the per-user data folder under %LOCALAPPDATA%. If none of that works, Pictures\Photo Studio PLUS.
std::wstring photo_dir() noexcept
{
    std::wstring data = env_dir(L"LARP_DATA_DIR");
    if (data.empty()) {
        wchar_t exe[MAX_PATH * 2];
        const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
        if (n && n < std::size(exe)) {
            std::wstring dir(exe, n);
            dir = dir.substr(0, dir.find_last_of(L"\\/"));
            if (is_dir(dir + L"\\data"))
                data = dir + L"\\data";
        }
    }
    if (data.empty()) {
        const std::wstring local = env_dir(L"LOCALAPPDATA");
        if (!local.empty())
            data = local + L"\\larp\\data";
    }
    if (!data.empty()) {
        const std::wstring dir = data + L"\\screenshots";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        if (is_dir(dir))
            return dir;
    }
    PWSTR pictures = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, KF_FLAG_CREATE, nullptr, &pictures)))
        dir = pictures;
    CoTaskMemFree(pictures);
    if (dir.empty())
        return {};
    dir += L"\\Photo Studio PLUS";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

// --- shot settings in the file ------------------------------------------------

// The settings and outcome of the photo being written, one "key: value" per line. Set by
// save_one before the files are written and stored in each of them (PNG text chunks, JPEG
// EXIF), so a photo says how it was taken.
std::string g_meta;

void put_text(IWICMetadataQueryWriter* q, const wchar_t* name, const std::string& text) noexcept
{
    PROPVARIANT v;
    PropVariantInit(&v);
    v.vt = VT_LPSTR;
    v.pszVal = const_cast<char*>(text.c_str());
    q->SetMetadataByName(name, &v);
}

void write_meta(IWICBitmapFrameEncode* frame, bool png) noexcept
{
    winrt::com_ptr<IWICMetadataQueryWriter> q;
    if (FAILED(frame->GetMetadataQueryWriter(q.put())) || !q)
        return;
    const std::string software = std::string(studio::kName) + " " + studio::kVersion;
    if (png) {
        put_text(q.get(), L"/tEXt/{str=Software}", software);
        if (!g_meta.empty())
            put_text(q.get(), L"/tEXt/{str=Description}", g_meta);
    } else {
        put_text(q.get(), L"/app1/ifd/{ushort=305}", software);
        if (!g_meta.empty())
            put_text(q.get(), L"/app1/ifd/{ushort=270}", g_meta);
    }
}

// --- PNG ------------------------------------------------------------------

std::wstring photo_path(const wchar_t* suffix, const wchar_t* ext = L"png") noexcept
{
    const std::wstring dir = photo_dir();
    if (dir.empty())
        return {};

    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[96];
    swprintf_s(name, L"\\Photo %04u-%02u-%02u %02u.%02u.%02u.%03u%s.%s", t.wYear, t.wMonth,
               t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
               suffix ? suffix : L"", ext);
    return dir + name;
}

bool write_png(const std::wstring& path, UINT w, UINT h, const std::vector<uint8_t>& bgra) noexcept
{
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.put()))))
        return false;
    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapEncoder> enc;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateStream(stream.put())) ||
        FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.put())) ||
        FAILED(enc->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(frame.put(), nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(w, h)))
        return false;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt)))
        return false;
    if (fmt != GUID_WICPixelFormat32bppBGRA)
        return false;
    write_meta(frame.get(), true);
    if (FAILED(frame->WritePixels(h, w * 4, static_cast<UINT>(bgra.size()),
                                  const_cast<BYTE*>(bgra.data()))) ||
        FAILED(frame->Commit()) || FAILED(enc->Commit()))
        return false;
    return true;
}

// Encodes the accumulated sum (already linear) as BGRA. Used for the final image and for
// the partial dump a long capture leaves behind if it dies.
bool encode_bgra(const std::vector<float>& sum, int n, UINT w, UINT h, float white,
                 std::vector<uint8_t>& bgra) noexcept
{
    if (n <= 0 || sum.size() != static_cast<size_t>(w) * h * 3)
        return false;
    bgra.resize(static_cast<size_t>(w) * h * 4);
    const float scale = 1.0f / (white * static_cast<float>(n));
    for (size_t i = 0, px = static_cast<size_t>(w) * h; i < px; ++i) {
        bgra[i * 4 + 0] = to_srgb8(sum[i * 3 + 2] * scale);
        bgra[i * 4 + 1] = to_srgb8(sum[i * 3 + 1] * scale);
        bgra[i * 4 + 2] = to_srgb8(sum[i * 3 + 0] * scale);
        bgra[i * 4 + 3] = 255;
    }
    return true;
}

void write_partial(const std::vector<float>& sum, int n, UINT w, UINT h, float white,
                   const wchar_t* suffix) noexcept
{
    std::vector<uint8_t> bgra;
    if (!encode_bgra(sum, n, w, h, white, bgra))
        return;
    const std::wstring path = photo_path(suffix);
    if (path.empty() || !write_png(path, w, h, bgra))
        PSP_WARN("photo: could not write the partial image");
    else
        PSP_INFO("photo: partial image written after %d samples", n);
}

// --- JPG -------------------------------------------------------------------

bool write_jpg(const std::wstring& path, UINT w, UINT h, const std::vector<uint8_t>& bgra) noexcept
{
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.put()))))
        return false;
    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapEncoder> enc;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    winrt::com_ptr<IPropertyBag2> props;
    if (FAILED(wic->CreateStream(stream.put())) ||
        FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, enc.put())) ||
        FAILED(enc->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(frame.put(), props.put())) || FAILED(frame->Initialize(props.get())))
        return false;
    // Quality first, then the pixel format: the encode is 4:4:4 at 0.95, which keeps colour
    // detail the way a photo wants it.
    if (props) {
        PROPBAG2 bag{};
        bag.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT value{};
        value.vt = VT_R4;
        value.fltVal = 0.95f;
        props->Write(1, &bag, &value);
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&fmt)))
        return false;
    if (fmt != GUID_WICPixelFormat24bppBGR)
        return false;
    if (FAILED(frame->SetSize(w, h)))
        return false;
    write_meta(frame.get(), false);
    // 24bpp BGR: the encoder wants the pixels without the alpha byte.
    std::vector<uint8_t> bgr(static_cast<size_t>(w) * h * 3);
    for (size_t i = 0, px = static_cast<size_t>(w) * h; i < px; ++i) {
        bgr[i * 3 + 0] = bgra[i * 4 + 0];
        bgr[i * 3 + 1] = bgra[i * 4 + 1];
        bgr[i * 3 + 2] = bgra[i * 4 + 2];
    }
    if (FAILED(frame->WritePixels(h, w * 3, static_cast<UINT>(bgr.size()), bgr.data())) ||
        FAILED(frame->Commit()) || FAILED(enc->Commit()))
        return false;
    return true;
}

// --- capture --------------------------------------------------------------

// Accumulation sampling (see the CSP protocol this follows): a still photo is taken as
// several complete frames, each rendered a fraction of a pixel off, and summed. The extra
// samples land where a single frame only had one sample per pixel, so edges resolve
// instead of stair-stepping.
constexpr int kSamples = 24;      // samples per still photo (one per rendered frame)
constexpr int kSettleFrames = 3;  // frames thrown away after each sub-pixel move, for TAA
// Super resolution on a still: after each sub-pixel move the game's temporal upscaler is
// given this many frames to converge again, so every joined frame has the full detail the
// game's own image has (frames rendered without history come out of the upscaler soft).
constexpr int kSrSettleFrames = 8;
constexpr ULONGLONG kPartialEveryMs = 30'000; // write the partial sum this often

// Halton(2,3), centred: a low-discrepancy sub-pixel pattern instead of a grid.
double halton(int i, int base) noexcept
{
    double f = 1.0, r = 0.0;
    while (i > 0) {
        f /= base;
        r += f * (i % base);
        i /= base;
    }
    return r;
}

// sRGB-encoded value to linear. Only used when the desktop composes in SDR, where the
// float frames carry gamma-encoded values and summing them would bias the result dark.
float srgb_to_linear(float x) noexcept
{
    if (!(x > 0.0f))
        return 0.0f;
    return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
}

struct Device {
    winrt::com_ptr<ID3D11Device> d3d;
    winrt::com_ptr<ID3D11DeviceContext> ctx;
    wgd::Direct3D11::IDirect3DDevice winrt_device{nullptr};
};

bool make_device(Device& dev)
{
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                 dev.d3d.put(), nullptr, dev.ctx.put())))
        return false;
    auto dxgi = dev.d3d.as<IDXGIDevice>();
    winrt::com_ptr<::IInspectable> insp;
    if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), insp.put())))
        return false;
    dev.winrt_device = insp.as<wgd::Direct3D11::IDirect3DDevice>();
    return true;
}

// Captures one frame of `hwnd` and saves it. Runs on the capture thread.
void save_one(Device& dev, HWND hwnd)
{
    g_shooting.store(true, std::memory_order_release);
    struct ShootingGuard {
        ~ShootingGuard() { g_shooting.store(false, std::memory_order_release); }
    } shooting_guard;
    auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem,
                                                 IGraphicsCaptureItemInterop>();
    wgc::GraphicsCaptureItem item{nullptr};
    winrt::check_hresult(interop->CreateForWindow(
        hwnd, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item)));

    const auto size = item.Size();
    auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        dev.winrt_device, wgd::DirectXPixelFormat::R16G16B16A16Float, 1, size);
    auto session = pool.CreateCaptureSession(item);
    try {
        session.IsCursorCaptureEnabled(false);
    } catch (...) {
    }
    try {
        session.IsBorderRequired(false);
    } catch (...) {
    }
    session.StartCapture();

    // Frames are read until one is not black: the first frames of a new capture
    // session, and the game's own shutter blackout, can arrive as all-black images.
    // For a long exposure the world is then let run and every frame that arrives
    // during the exposure is averaged.
    const float white = sdr_white(hwnd);
    uint32_t exposure_us = g_exposure_us.load(std::memory_order_relaxed);
    const uint32_t exposure_asked = exposure_us;
    g_meta.clear();
    // Safety switch: a long exposure in a vehicle used to wedge the world update (fixed by
    // the shared-block wait in timeflow). Set true to fall back to a plain photo in a
    // vehicle if that ever comes back.
    constexpr bool kRefuseVehicleExposure = false;
    if (kRefuseVehicleExposure && exposure_us && game::follow_in_vehicle()) {
        game::camera_notice("Long exposure needs you on foot for now");
        PSP_WARN("photo: long exposure refused while the player is in a vehicle; "
                 "taking a plain photo instead");
        exposure_us = 0;
    }
    // Shutters faster than 1/1000 s: the game's clocks step no finer than 1/3000 s per frame
    // when slowed (floor at 0x6847660, Hermes 09a Q5), and nothing visibly moves in under a
    // millisecond anyway, so these are taken as a still frame (with its sub-pixel
    // accumulation). The time asked for still goes in the metadata.
    if (exposure_us > 0 && exposure_us < 1000)
        exposure_us = 0;
    // HDR output composes in linear scRGB; an SDR desktop hands over the same floats with
    // sRGB-encoded values. Summing those biases the result dark, so each sample is
    // linearised on the way in and tone mapped once at the end either way.
    // R16G16B16A16Float frames are scRGB: linear, whatever the desktop composes in. Treating
    // an SDR desktop's frames as sRGB-encoded linearised them a second time, which is what
    // made photos dark and over-saturated (picture mean ~0.04 on scenes the screen showed
    // far brighter).
    const bool linear_source = true;
    (void)white;
    winrt::com_ptr<ID3D11Texture2D> staging;
    D3D11_TEXTURE2D_DESC desc{};
    std::vector<float> sum; // linear rgb
    UINT w = 0, h = 0;
    int frames = 0, black = 0, averaged = 0, repeats = 0;
    bool released = false;
    // Hands the world back to photo mode on every way out, exceptions included.
    struct ReleaseGuard {
        bool& on;
        ~ReleaseGuard()
        {
            if (on)
                game::timeflow_release(false);
        }
    } release_guard{released};

    // One sample is one presented frame. Windows repeats the current frame when nothing new
    // was rendered, and counting a repeat twice silently halves the sample count, so a
    // frame only counts when its timestamp differs from the last one taken.
    int64_t last_stamp = -1;
    int64_t first_stamp = -1;
    Super sr;
    const uint32_t sr_want = game::camera_owns_pose() ? g_super.load(std::memory_order_relaxed) : 1;
    if (g_super.load(std::memory_order_relaxed) > 1 && sr_want == 1)
        PSP_WARN("photo: super resolution needs photo mode's camera; this photo is screen size");
    // The upscaler keeps its history: frames rendered without it are aliased and carry a
    // fixed screen pattern that a moving long exposure locks onto (a fine mesh in the photo).
    // `sr_fresh_frames=1` under [photo] in the settings file renders every frame fresh.
    bool sr_fresh = false;
    if (sr_want > 1) {
        const std::wstring ini = settings_path();
        sr_fresh = !ini.empty() &&
                   GetPrivateProfileIntW(L"photo", L"sr_fresh_frames", 0, ini.c_str()) != 0;
    }
    struct ResetGuard {
        bool on;
        ~ResetGuard()
        {
            if (on)
                game::upscaler_force_reset(false);
        }
    } reset_guard{sr_want > 1 && sr_fresh && game::upscaler_live()};
    if (reset_guard.on)
        game::upscaler_force_reset(true);
    else if (sr_want > 1 && sr_fresh)
        PSP_WARN("photo: upscaler hook not live; super resolution frames share history (softer)");
    const auto next_frame = [&](ULONGLONG deadline) -> bool {
        while (GetTickCount64() < deadline) {
            auto frame = pool.TryGetNextFrame();
            if (!frame) {
                if (released)
                    game::timeflow_stall_rescue();
                // A long exposure that stopped the game: say where it stopped, once.
                static bool s_dumped = false;
                if (released && !s_dumped && game::timeflow_ms_since_pass() > 2500) {
                    s_dumped = true;
                    game::timeflow_dump_jobs("at the stall");
                    game::timeflow_dump_update_thread();
                    game::timeflow_dump_all_threads();
                    Sleep(500);
                    game::timeflow_dump_jobs("0.5 s later");
                    game::timeflow_dump_update_thread();
                    game::timeflow_dump_all_threads();
                }
                Sleep(1);
                continue;
            }
            const int64_t stamp = frame.SystemRelativeTime().count();
            ++frames;
            if (frames < 4 || stamp == last_stamp) {
                if (frames >= 4)
                    ++repeats;
                frame.Close();
                if (stamp == last_stamp)
                    Sleep(1);
                continue;
            }
            last_stamp = stamp;
            if (first_stamp < 0)
                first_stamp = stamp;
            auto access =
                frame.Surface()
                    .as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            winrt::com_ptr<ID3D11Texture2D> tex;
            winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(tex.put())));
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            if (!staging || d.Width != desc.Width || d.Height != desc.Height) {
                if (staging && averaged)
                    return false; // size changed mid capture: keep what we have
                desc = d;
                desc.Usage = D3D11_USAGE_STAGING;
                desc.BindFlags = 0;
                desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                desc.MiscFlags = 0;
                staging = nullptr;
                winrt::check_hresult(dev.d3d->CreateTexture2D(&desc, nullptr, staging.put()));
                w = desc.Width;
                h = desc.Height;
            }
            frame.Close();
            dev.ctx->CopyResource(staging.get(), tex.get());

            D3D11_MAPPED_SUBRESOURCE map{};
            winrt::check_hresult(dev.ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &map));
            const auto row_at = [&](UINT y) {
                return reinterpret_cast<const uint16_t*>(
                    static_cast<const uint8_t*>(map.pData) + static_cast<size_t>(y) * map.RowPitch);
            };
            if (averaged == 0) {
                float peak = 0.0f;
                for (UINT gy = 0; gy < 18; ++gy) {
                    const uint16_t* row = row_at((2 * gy + 1) * h / 36);
                    for (UINT gx = 0; gx < 32; ++gx) {
                        const uint16_t* p = row + static_cast<size_t>((2 * gx + 1) * w / 64) * 4;
                        for (int c = 0; c < 3; ++c)
                            peak = half(p[c]) > peak ? half(p[c]) : peak;
                    }
                }
                if (peak < 0.002f) {
                    ++black;
                    dev.ctx->Unmap(staging.get(), 0);
                    continue;
                }
                sum.assign(static_cast<size_t>(w) * h * 3, 0.0f);
                if (sr_want > 1) {
                    sr.factor = sr_want;
                    while (sr.factor > 1 &&
                           static_cast<size_t>(w) * h * sr.factor * sr.factor > kSuperMaxPixels)
                        --sr.factor;
                    if (sr.factor != sr_want)
                        PSP_WARN("photo: super resolution limited to %ux at %ux%u (memory)",
                                 sr.factor, w, h);
                    if (sr.factor > 1) {
                        sr.w = w;
                        sr.h = h;
                        sr.bw = w * sr.factor;
                        sr.bh = h * sr.factor;
                        sr.rgb.assign(static_cast<size_t>(sr.bw) * sr.bh * 3, 0.0f);
                        sr.weight.assign(static_cast<size_t>(sr.bw) * sr.bh, 0.0f);
                        if (exposure_us != 0)
                            sr.sq.assign(static_cast<size_t>(sr.bw) * sr.bh, 0.0f);
                    }
                }
            }
            if (sum.size() != static_cast<size_t>(w) * h * 3)
                sum.assign(static_cast<size_t>(w) * h * 3, 0.0f);
            for (UINT y = 0; y < h; ++y) {
                const uint16_t* row = row_at(y);
                float* acc = sum.data() + static_cast<size_t>(y) * w * 3;
                for (UINT x = 0; x < w; ++x) {
                    for (int c = 0; c < 3; ++c) {
                        const float v = half(row[x * 4 + c]);
                        acc[x * 3 + c] += linear_source ? v : srgb_to_linear(v);
                    }
                }
            }
            // Long exposures are joined too, with a motion map: where things move, each fine
            // pixel would average only the frames whose shift landed near it (a different
            // slice of time: a mesh), so there the enlarged plain average is used instead.
            if (sr.factor > 1 && w == sr.w && h == sr.h)
                super_add(sr, [&](UINT x, UINT y, int c) { return half(row_at(y)[x * 4 + c]); });
            dev.ctx->Unmap(staging.get(), 0);
            ++averaged;
            return true;
        }
        return false;
    };

    // Drops whatever is already queued, so the next frame taken was rendered after the
    // current sub-pixel offset was applied.
    const auto drain = [&] {
        for (int i = 0; i < 4; ++i) {
            auto frame = pool.TryGetNextFrame();
            if (!frame)
                break;
            last_stamp = frame.SystemRelativeTime().count();
            frame.Close();
        }
    };

    const bool jittered = exposure_us == 0 && game::camera_owns_pose();
    const int sr_samples = sr_fresh
                               ? std::clamp(static_cast<int>(12 * sr_want * sr_want), kSamples, 160)
                               : std::clamp(static_cast<int>(8 * sr_want * sr_want), kSamples, 96);
    // A long exposure renders this many frames per second of game time, each advancing the
    // world by 1/fps: more frames, smoother trails (moving lights become one beam instead
    // of a row of dots) and a longer wait. `exposure_fps` under [photo], 30..480.
    UINT exposure_fps = 240;
    if (exposure_us != 0) {
        const std::wstring ini = settings_path();
        if (!ini.empty())
            exposure_fps = std::clamp(GetPrivateProfileIntW(L"photo", L"exposure_fps", 240, ini.c_str()),
                                      30u, 480u);
        // In a vehicle every world pass is a chance for the game's vehicle jobs to trip over
        // the held world (rescued stalls), so fewer, longer passes there for now.
        // `exposure_fps_vehicle` under [photo], 30..480.
        if (game::follow_in_vehicle()) {
            const UINT cap = ini.empty() ? 120u
                                         : std::clamp(GetPrivateProfileIntW(L"photo", L"exposure_fps_vehicle",
                                                                            120, ini.c_str()),
                                                      30u, 480u);
            exposure_fps = std::min(exposure_fps, cap);
        }
    }
    const int samples = exposure_us == 0
                            ? (jittered ? (sr_want > 1 ? sr_samples : kSamples) : 1)
                            : std::clamp(static_cast<int>(static_cast<uint64_t>(exposure_us) *
                                                          exposure_fps / 1000000),
                                         std::min(sr_want > 1 ? sr_samples / 2 : 16,
                                                  // no frame advances less than 1/3000 s
                                                  std::max(1, static_cast<int>(exposure_us / 334))),
                                         1000);
    // Frames without history need no settling after a sub-pixel move.
    const int settle = reset_guard.on ? 1 : (sr_want > 1 ? kSrSettleFrames : kSettleFrames);
    LARGE_INTEGER qpc_freq{};
    QueryPerformanceFrequency(&qpc_freq);
    const double qpc_hz = static_cast<double>(qpc_freq.QuadPart);
    LARGE_INTEGER last_frame_at{};
    double real_dt = 0;
    ULONGLONG last_partial = GetTickCount64();

    PSP_INFO("photo: %d sample%s, %s, %ux%u, sdr white %.2f%s", samples,
             samples == 1 ? "" : "s", jittered ? "sub-pixel accumulation" : "single frame",
             size.Width, size.Height, white,
             linear_source ? "" : " (sRGB source: linearised per sample)");

    if (exposure_us == 0) {
        // Accumulation: the same still frame, rendered kSamples times with the camera moved
        // a fraction of a pixel each time, summed. This is what removes the stair-stepping
        // a single frame has, without any post-process blur.
        const ULONGLONG deadline = GetTickCount64() + 5000 + static_cast<ULONGLONG>(samples) * 400;
        for (int i = 0; i < samples; ++i) {
            if (jittered) {
                const double jx = (halton(i + 1, 2) - 0.5) * 2.0;
                const double jy = (halton(i + 1, 3) - 0.5) * 2.0;
                game::camera_jitter_px(static_cast<float>(jx), static_cast<float>(jy),
                                       static_cast<float>(size.Height));
                const uint64_t mark = game::camera_frames();
                const ULONGLONG settle_deadline = GetTickCount64() + 150 + 60 * settle;
                while (game::camera_frames() < mark + static_cast<uint64_t>(settle) &&
                       GetTickCount64() < settle_deadline)
                    Sleep(1);
                drain();
            }
            if (!next_frame(deadline))
                break;
            if (averaged > 2 && GetTickCount64() - last_partial >= kPartialEveryMs) {
                last_partial = GetTickCount64();
                write_partial(sum, averaged, w, h, white, L"-partial");
            }
        }
        if (jittered)
            game::camera_jitter_px(0.0f, 0.0f, 0.0f);
    } else {
        // A long exposure timed by the engine: every pass of the game's time module advances
        // the world by exposure / samples of game time (the time module scales each pass by
        // the engine's own frame time and reads back what the game clock really advanced),
        // and every frame shown meanwhile is one sample. The exposure ends when the game
        // clock says the full exposure has passed, whatever the frame rate was.
        const double exposure_s = exposure_us / 1e6;
        game::timeflow_set_slice(static_cast<float>(exposure_s / samples));
        const ULONGLONG deadline = GetTickCount64() + 5000 + static_cast<ULONGLONG>(samples) * 200;
        while (GetTickCount64() < deadline) {
            if (!released) {
                game::timeflow_dump_jobs("before release");
                game::timeflow_release(true);
                released = true;
            }
            {
                static ULONGLONG s_release_at = 0;
                static bool s_logged = false;
                if (!s_release_at)
                    s_release_at = GetTickCount64();
                if (!s_logged && GetTickCount64() - s_release_at > 700) {
                    s_logged = true;
                    game::timeflow_dump_jobs("0.7 s into the exposure");
                }
            }
            if (sr_want > 1) {
                const int i = averaged + 1;
                game::camera_jitter_px(static_cast<float>((halton(i, 2) - 0.5) * 2.0),
                                       static_cast<float>((halton(i, 3) - 0.5) * 2.0),
                                       static_cast<float>(size.Height));
            }
            if (!next_frame(deadline))
                break;
            if (game::timeflow_game_seconds() >= exposure_s)
                break;
            if (averaged > 2 && GetTickCount64() - last_partial >= kPartialEveryMs) {
                last_partial = GetTickCount64();
                write_partial(sum, averaged, w, h, white, L"-partial");
            }
        }
        if (sr_want > 1)
            game::camera_jitter_px(0.0f, 0.0f, 0.0f);
        PSP_INFO("photo: engine-timed exposure: %.3f s of game time in %u passes, %d frames",
                 game::timeflow_game_seconds(), game::timeflow_passes(), averaged);
        (void)real_dt;
        (void)last_frame_at;
        (void)qpc_hz;
    }
    if (released) {
        game::timeflow_release(false);
        released = false;
    }
    session.Close();
    pool.Close();
    if (averaged == 0) {
        PSP_WARN("photo: no usable frame (%d frames, %d black, %d repeats)", frames, black, repeats);
        return;
    }
    if (reset_guard.on) {
        game::upscaler_force_reset(false);
        reset_guard.on = false;
        PSP_INFO("photo: %u of %u upscale passes had no history", game::upscaler_forced(),
                 game::upscaler_dispatches());
    }
    const uint32_t sr_factor_used = sr.factor;
    const int sr_joined = sr.joined;
    if (sr.factor > 1) {
        PSP_INFO("photo: super resolution %ux: %d frames joined, %d skipped, shifts x %.2f..%.2f "
                 "y %.2f..%.2f px, %ux%u -> %ux%u",
                 sr.factor, sr.joined, sr.skipped, sr.spread_x0, sr.spread_x1, sr.spread_y0,
                 sr.spread_y1, sr.w, sr.h, sr.bw, sr.bh);
        if (sr.joined >= 2 && w == sr.w && h == sr.h) {
            std::vector<float> enlarged;
            if (exposure_us != 0) {
                enlarged = sum;
                super_enlarge(sr, enlarged);
            }
            super_finish(sr, sum, averaged);
            // Takes back the blur of joining screen pixels onto the finer grid (amount 0.6
            // was best in the offline test). `sr_sharpen` (percent, 0 = off) under [photo].
            const std::wstring ini = settings_path();
            // Not on long exposures: motion has no fine detail to bring back, and sharpening
            // would only lift noise in the streaks.
            const UINT pct = ini.empty() ? 60u
                                         : GetPrivateProfileIntW(L"photo", L"sr_sharpen", 60, ini.c_str());
            super_sharpen(sr, sum, static_cast<float>(std::min(pct, 200u)) / 100.0f);
            if (exposure_us != 0) {
                const double still = super_blend_motion(sr, sum, enlarged, averaged);
                PSP_INFO("photo: long exposure: %.0f%% of the picture still with detail (joined), the rest "
                         "from the enlarged average", still * 100.0);
            }
            w = sr.bw;
            h = sr.bh;
        } else {
            PSP_WARN("photo: too few frames to join; this photo is screen size");
        }
        sr = Super{};
    }
    // A windowed game is captured with its frame and title bar; the photo is only the
    // client area. The capture covers the window's visible frame (DWM's extended frame
    // bounds), so the client rect is cut out of it, scaled if the two sizes differ.
    {
        RECT frame{}, client{};
        POINT origin{0, 0};
        if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame,
                                            sizeof frame)) &&
            GetClientRect(hwnd, &client) && ClientToScreen(hwnd, &origin) &&
            frame.right > frame.left && frame.bottom > frame.top) {
            const double fx = static_cast<double>(w) / (frame.right - frame.left);
            const double fy = static_cast<double>(h) / (frame.bottom - frame.top);
            const long cx = std::lround((origin.x - frame.left) * fx);
            const long cy = std::lround((origin.y - frame.top) * fy);
            const long cw = std::lround(client.right * fx);
            const long ch = std::lround(client.bottom * fy);
            if (cx >= 0 && cy >= 0 && cw > 16 && ch > 16 && cx + cw <= static_cast<long>(w) &&
                cy + ch <= static_cast<long>(h) && (cw != static_cast<long>(w) ||
                                                    ch != static_cast<long>(h))) {
                std::vector<float> cut(static_cast<size_t>(cw) * ch * 3);
                for (long y = 0; y < ch; ++y)
                    std::copy_n(sum.data() + (static_cast<size_t>(cy + y) * w + cx) * 3,
                                static_cast<size_t>(cw) * 3,
                                cut.data() + static_cast<size_t>(y) * cw * 3);
                PSP_INFO("photo: window frame cut off (%ux%u -> %ldx%ld at %ld,%ld)", w, h, cw,
                         ch, cx, cy);
                sum.swap(cut);
                w = static_cast<UINT>(cw);
                h = static_cast<UINT>(ch);
            }
        }
    }
    PSP_INFO("photo: %d frame%s %s (%u us of shutter, %d black, %d repeats, %s source)",
             averaged, averaged == 1 ? "" : "s", jittered ? "accumulated" : "averaged",
             exposure_us, black, repeats, linear_source ? "linear" : "sRGB");
    // What the picture actually holds, against SDR white: the numbers to judge the capture's
    // exposure and colour handling by, without having to open the file.
    {
        const float n_scale = 1.0f / (white * static_cast<float>(averaged));
        double sum_r = 0, sum_g = 0, sum_b = 0;
        float max_r = 0, max_g = 0, max_b = 0;
        size_t count = 0;
        const size_t px = static_cast<size_t>(w) * h;
        for (size_t i = 0; i < px; i += 97) {
            const float r = sum[i * 3 + 0] * n_scale;
            const float g = sum[i * 3 + 1] * n_scale;
            const float b = sum[i * 3 + 2] * n_scale;
            sum_r += r;
            sum_g += g;
            sum_b += b;
            max_r = r > max_r ? r : max_r;
            max_g = g > max_g ? g : max_g;
            max_b = b > max_b ? b : max_b;
            ++count;
        }
        if (count)
            PSP_INFO("photo: picture mean %.3f/%.3f/%.3f max %.2f/%.2f/%.2f of SDR white "
                     "(sdr white %.2f, %s)",
                     sum_r / count, sum_g / count, sum_b / count, max_r, max_g, max_b, white,
                     linear_source ? "linear source, tone mapped once" : "sRGB source, linearised");
    }

    const OutputFormat format = g_format.load(std::memory_order_relaxed);
    {
        const char* cam = game::camera_shot_locked() ? "shot camera (locked)"
                          : game::camera_studio_on() ? "studio camera"
                                                     : "game camera";
        char m[1024];
        std::snprintf(
            m, sizeof m,
            "%s %s\n"
            "Exposure: %.6f s%s\n"
            "Game time captured: %.3f s in %u world passes\n"
            "Frames: %d %s (%d black, %d repeats)\n"
            "Super resolution: %ux requested, %ux used, %d frames joined, %s frames\n"
            "Follow player: %s\n"
            "In vehicle: %s\n"
            "Camera: %s\n"
            "Motion blur: %d%%\n"
            "Size: %ux%u\n"
            "Format: %s\n"
            "SDR white: %.2f (%s source)\n"
            "Stall rescues: %u\n"
            "Shared-block waits: %u",
            studio::kName, studio::kVersion, exposure_asked / 1e6,
            exposure_asked != exposure_us ? (exposure_us == 0 && exposure_asked < 1000 ? " (still frame: under 1 ms)" : " (long exposure refused)") : "",
            exposure_us ? game::timeflow_game_seconds() : 0.0,
            exposure_us ? game::timeflow_passes() : 0u, averaged,
            jittered ? "accumulated" : "averaged", black, repeats,
            g_super.load(std::memory_order_relaxed), sr_factor_used ? sr_factor_used : 1u,
            sr_joined, exposure_us ? "long exposure, motion-blended" : sr_fresh ? "fresh" : "converged", g_follow.load(std::memory_order_relaxed) ? "on" : "off",
            game::follow_in_vehicle() ? "yes" : "no", cam, game::camera_motion_blur(), w, h,
            grab_format_name(format), white, linear_source ? "linear" : "sRGB",
            exposure_us ? game::timeflow_rescues() : 0u,
            exposure_us ? game::timeflow_block_waits() : 0u);
        g_meta = m;
    }
    // Both files share one name so they sort together.
    const std::wstring png_path = photo_path(nullptr);
    if (png_path.empty()) {
        PSP_WARN("photo: no Pictures folder");
        return;
    }
    char narrow[MAX_PATH * 2] = {};

    if (format == OutputFormat::DngPng || format == OutputFormat::DngJpg ||
        format == OutputFormat::Dng) {
        // The raw gets the linear picture itself, before any tone mapping.
        const std::wstring dng_path = png_path.substr(0, png_path.size() - 3) + L"dng";
        DngShot shot;
        shot.width = w;
        shot.height = h;
        shot.exposure_seconds = static_cast<float>(exposure_asked / 1e6);
        shot.hdr_source = white > 1.001f;
        const float scale = 1.0f / (white * static_cast<float>(averaged));
        const bool ok = dng_write(dng_path, shot, [&](uint32_t y, float* rgb) {
            const float* src = sum.data() + static_cast<size_t>(y) * w * 3;
            for (size_t i = 0; i < static_cast<size_t>(w) * 3; ++i)
                rgb[i] = src[i] * scale;
        });
        WideCharToMultiByte(CP_UTF8, 0, dng_path.c_str(), -1, narrow, sizeof narrow, nullptr, nullptr);
        if (ok)
            PSP_INFO("photo saved: %ux%u raw %s", w, h, narrow);
        else
            PSP_WARN("photo: could not write the DNG %s", narrow);
        if (format == OutputFormat::Dng)
            return; // raw only: no display file
    }

    PSP_INFO("photo: encoding %ux%u", w, h);
    std::vector<uint8_t> bgra;
    if (!encode_bgra(sum, averaged, w, h, white, bgra)) {
        PSP_WARN("photo: nothing to encode");
        return;
    }
    if (format == OutputFormat::Jpg || format == OutputFormat::DngJpg) {
        const std::wstring jpg_path = png_path.substr(0, png_path.size() - 3) + L"jpg";
        WideCharToMultiByte(CP_UTF8, 0, jpg_path.c_str(), -1, narrow, sizeof narrow, nullptr, nullptr);
        if (!write_jpg(jpg_path, w, h, bgra)) {
            PSP_WARN("photo: could not write the JPG");
            return;
        }
        PSP_INFO("photo saved: %ux%u (sdr white %.2f) %s", w, h, white, narrow);
        return;
    }
    PSP_INFO("photo: writing the PNG");
    if (!write_png(png_path, w, h, bgra)) {
        PSP_WARN("photo: could not write the PNG");
        return;
    }
    WideCharToMultiByte(CP_UTF8, 0, png_path.c_str(), -1, narrow, sizeof narrow, nullptr, nullptr);
    PSP_INFO("photo saved: %ux%u (sdr white %.2f) %s", w, h, white, narrow);
}

void thread_main()
{
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
    }
    Device dev;
    bool have_device = false;
    for (;;) {
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait(lock, [] { return g_stop || g_pending > 0; });
            if (g_stop)
                break;
            g_pending = 0; // presses that arrive while saving become one photo
        }
        const uint64_t ticket = g_seq.load(std::memory_order_acquire);
        try {
            if (!have_device)
                have_device = make_device(dev);
            HWND hwnd = game_window();
            if (!have_device || !hwnd) {
                PSP_WARN("photo: %s", have_device ? "game window not found"
                                                  : "could not create a capture device");
            } else {
                save_one(dev, hwnd);
            }
        } catch (const winrt::hresult_error& e) {
            PSP_WARN("photo: capture failed (0x%08X)", static_cast<unsigned>(e.code().value));
        } catch (...) {
            PSP_WARN("photo: capture failed");
        }
        // Whoever asked for this capture may be holding the game's shutter open, waiting for
        // it to finish (see grab_capture_blocking).
        g_finished.store(ticket, std::memory_order_release);
        g_fin_cv.notify_all();
    }
    dev = {};
    winrt::uninit_apartment();
}

} // namespace

namespace {

// Settings live in PhotoStudioPlus.ini next to the plugin, so a choice survives restarts.
std::wstring settings_path() noexcept
{
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&settings_path), &self) ||
        !GetModuleFileNameW(self, path, MAX_PATH))
        return {};
    std::wstring p = path;
    const size_t dot = p.find_last_of(L'.');
    return (dot == std::wstring::npos ? p : p.substr(0, dot)) + L".ini";
}

void save_setting(const wchar_t* key, uint32_t value) noexcept
{
    const std::wstring path = settings_path();
    wchar_t text[16];
    swprintf_s(text, L"%u", value);
    if (!path.empty())
        WritePrivateProfileStringW(L"photo", key, text, path.c_str());
}

void load_settings() noexcept
{
    const std::wstring path = settings_path();
    if (path.empty())
        return;
    const UINT fmt = GetPrivateProfileIntW(L"photo", L"format", 0, path.c_str());
    // exposure_us since 0.2; exposure_ms is what 0.1 saved.
    UINT us = GetPrivateProfileIntW(L"photo", L"exposure_us", UINT_MAX, path.c_str());
    if (us == UINT_MAX)
        us = GetPrivateProfileIntW(L"photo", L"exposure_ms", 0, path.c_str()) * 1000u;
    g_format.store(fmt < kFormatCount ? static_cast<OutputFormat>(fmt) : OutputFormat::Png,
                   std::memory_order_relaxed);
    g_exposure_us.store(us <= 60000000u ? us : 0, std::memory_order_relaxed);
    g_follow.store(GetPrivateProfileIntW(L"photo", L"follow_player", 0, path.c_str()) != 0,
                   std::memory_order_relaxed);
    const UINT sr = GetPrivateProfileIntW(L"photo", L"super_resolution", 1, path.c_str());
    g_super.store(sr >= 1 && sr <= 4 ? sr : 1, std::memory_order_relaxed);
    PSP_INFO("settings: format %u, exposure %u us, super resolution %ux",
             fmt < kFormatCount ? fmt : 0, g_exposure_us.load(), g_super.load());
}

} // namespace

void grab_start() noexcept
{
    load_settings();
    if (g_thread.joinable())
        return;
    try {
        g_thread = std::thread(thread_main);
    } catch (...) {
        PSP_WARN("photo: could not start the capture thread");
    }
}

const char* grab_format_name(OutputFormat f) noexcept
{
    switch (f) {
    case OutputFormat::Png: return "PNG";
    case OutputFormat::Jpg: return "JPG";
    case OutputFormat::DngPng: return "RAW + PNG";
    case OutputFormat::DngJpg: return "RAW + JPG";
    case OutputFormat::Dng: return "RAW";
    }
    return "PNG";
}

void grab_set_format(OutputFormat f) noexcept
{
    g_format.store(f, std::memory_order_relaxed);
    save_setting(L"format", static_cast<uint32_t>(f));
}

OutputFormat grab_format() noexcept
{
    return g_format.load(std::memory_order_relaxed);
}

void grab_set_super(uint32_t factor) noexcept
{
    const uint32_t f = factor < 1 ? 1 : (factor > 4 ? 4 : factor);
    g_super.store(f, std::memory_order_relaxed);
    save_setting(L"super_resolution", f);
}

uint32_t grab_super() noexcept { return g_super.load(std::memory_order_relaxed); }

void grab_set_follow(bool on) noexcept
{
    g_follow.store(on, std::memory_order_relaxed);
    save_setting(L"follow_player", on ? 1u : 0u);
}

bool grab_follow() noexcept { return g_follow.load(std::memory_order_relaxed); }

void grab_set_exposure_us(uint32_t us) noexcept
{
    g_exposure_us.store(us, std::memory_order_relaxed);
    save_setting(L"exposure_us", us);
}

uint32_t grab_exposure_us() noexcept { return g_exposure_us.load(std::memory_order_relaxed); }

uint32_t grab_exposure_step(uint32_t us, int dir) noexcept
{
    constexpr int n = static_cast<int>(std::size(kExposurePresetsUs));
    // From a time that is not a preset (an ini edit), step from the nearest one below it.
    int at = 0;
    for (int k = 0; k < n; ++k)
        if (kExposurePresetsUs[k] <= us)
            at = k;
    return kExposurePresetsUs[((at + dir) % n + n) % n];
}

void grab_exposure_words(uint32_t us, char* out, unsigned cap) noexcept
{
    if (us == 0)
        std::snprintf(out, cap, "Off");
    else if (us >= 1000000 && us % 1000000 == 0)
        std::snprintf(out, cap, "%u s", us / 1000000);
    else if (us >= 300000)
        std::snprintf(out, cap, "%.1f s", us / 1e6);
    else
        std::snprintf(out, cap, "1/%u s", static_cast<unsigned>(1e6 / us + 0.5));
}

bool grab_shooting() noexcept { return g_shooting.load(std::memory_order_acquire); }

void grab_request() noexcept
{
    {
        std::lock_guard lock(g_mutex);
        ++g_pending;
    }
    g_seq.fetch_add(1, std::memory_order_release);
    g_cv.notify_one();
}

uint64_t grab_capture_start() noexcept
{
    uint64_t target = 0;
    {
        std::lock_guard lock(g_mutex);
        ++g_pending;
        target = g_seq.fetch_add(1, std::memory_order_release) + 1;
    }
    g_cv.notify_one();
    return target;
}

bool grab_capture_done(uint64_t ticket) noexcept
{
    return g_finished.load(std::memory_order_acquire) >= ticket;
}

bool grab_capture_blocking(uint32_t timeout_ms) noexcept
{
    uint64_t target = 0;
    {
        std::lock_guard lock(g_mutex);
        ++g_pending;
        target = g_seq.fetch_add(1, std::memory_order_release) + 1;
    }
    g_cv.notify_one();
    std::unique_lock lock(g_fin_mutex);
    return g_fin_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                             [target] { return g_finished.load(std::memory_order_acquire) >= target; });
}

void grab_stop() noexcept
{
    {
        std::lock_guard lock(g_mutex);
        g_stop = true;
    }
    g_cv.notify_one();
    if (g_thread.joinable())
        g_thread.join();
}

} // namespace capture
