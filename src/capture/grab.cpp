// Saves photos by capturing the game window with Windows' own window capture.
//
// The game's image only exists, finished, in the runner's swapchain; capturing the
// window gets exactly that without hooking anyone's Present. Frames are taken as
// 16-bit float (scRGB) so HDR output is captured faithfully, then tone mapped to
// 8-bit sRGB and written as PNG with WIC.

#include "capture/grab.hpp"
#include "capture/crop.hpp"
#include "capture/dng.hpp"
#include "capture/still.hpp"
#include "capture/super.hpp"

#include "core/log.hpp"
#include "core/settings.hpp"
#include "game/camera.hpp"
#include "game/follow.hpp"
#include "game/text_label.hpp"
#include "game/timeflow.hpp"
#include "game/upscaler.hpp"
#include "studio/overlay.hpp"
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

struct DisplayWhite {
    float white = 1.0f;          // linear scRGB value of SDR white
    bool read = false;           // Windows answered; otherwise `white` is only the default
    const char* hdr = "unknown"; // HDR on the display: "on", "off"
};

DisplayWhite display_white(HWND hwnd) noexcept
{
    DisplayWhite out;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(mon, &mi))
        return out;

    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS)
        return out;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(),
                           nullptr) != ERROR_SUCCESS)
        return out;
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
        if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel) {
            out.white = static_cast<float>(white.SDRWhiteLevel) / 1000.0f;
            out.read = true;
        }
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{};
        color.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        color.header.size = sizeof color;
        color.header.adapterId = paths[i].targetInfo.adapterId;
        color.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&color.header) == ERROR_SUCCESS)
            out.hdr = color.advancedColorEnabled ? "on" : "off";
        return out;
    }
    return out;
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

int64_t now_100ns() noexcept // the clock window capture stamps its frames with
{
    LARGE_INTEGER t{}, f{};
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return t.QuadPart / f.QuadPart * 10'000'000 + t.QuadPart % f.QuadPart * 10'000'000 / f.QuadPart;
}

// Brightness of a frame in StillPicture's cells: a few pixels averaged in each.
void frame_cells(Device& dev, ID3D11Texture2D* tex, winrt::com_ptr<ID3D11Texture2D>& staging,
                 D3D11_TEXTURE2D_DESC& have, std::vector<float>& cells)
{
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (!staging || d.Width != have.Width || d.Height != have.Height) {
        have = d;
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.MiscFlags = 0;
        staging = nullptr;
        winrt::check_hresult(dev.d3d->CreateTexture2D(&d, nullptr, staging.put()));
    }
    dev.ctx->CopyResource(staging.get(), tex);
    D3D11_MAPPED_SUBRESOURCE map{};
    winrt::check_hresult(dev.ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &map));
    constexpr UINT kN = 6; // pixels per cell and direction
    constexpr UINT kX = StillPicture::kCols * kN, kY = StillPicture::kRows * kN;
    cells.assign(static_cast<size_t>(StillPicture::kCols) * StillPicture::kRows, 0.0f);
    for (UINT y = 0; y < kY; ++y) {
        const auto* row = reinterpret_cast<const uint16_t*>(
            static_cast<const uint8_t*>(map.pData) +
            static_cast<size_t>((2 * y + 1) * have.Height / (2 * kY)) * map.RowPitch);
        float* out = cells.data() + static_cast<size_t>(y / kN) * StillPicture::kCols;
        for (UINT x = 0; x < kX; ++x) {
            const uint16_t* p = row + static_cast<size_t>((2 * x + 1) * have.Width / (2 * kX)) * 4;
            out[x / kN] += (half(p[0]) + half(p[1]) + half(p[2])) / (3.0f * kN * kN);
        }
    }
    dev.ctx->Unmap(staging.get(), 0);
}

// Waits until photo mode's menu, legend and label, and this plugin's own menu, are gone from
// the screen, whatever the frame rate. The game says "hidden" before that is on screen: the
// frame has to be rendered and presented first, and the menu may fade. Returns the capture
// time from which frames may be kept.
int64_t wait_for_clear_screen(Device& dev, wgc::Direct3D11CaptureFramePool& pool)
{
    const ULONGLONG started = GetTickCount64();
    const auto past = [&](ULONGLONG ms) { return GetTickCount64() - started >= ms; };

    // 1. The game's own state: every widget above the corner label visible, or not.
    const game::PhotoUi before = game::photo_ui_state();
    while (game::photo_ui_state() == game::PhotoUi::Shown && !past(1000))
        Sleep(1);
    const bool stuck = game::photo_ui_state() == game::PhotoUi::Shown;
    const ULONGLONG hidden_ms = GetTickCount64() - started;

    // 2. Frames made after that: several, because the renderer and frame generation run
    // behind the game.
    const uint64_t cam = game::camera_frames(), shown = studio::overlay_presents();
    const bool counted = studio::overlay_counts_presents();
    const ULONGLONG from = GetTickCount64();
    while (GetTickCount64() - from < 500 &&
           (game::camera_frames() < cam + 4 || (counted ? studio::overlay_presents() < shown + 6
                                                        : GetTickCount64() - from < 60)))
        Sleep(1);
    const int64_t first = now_100ns();
    const ULONGLONG frames_ms = GetTickCount64() - started;

    // 3. The picture itself has stopped changing, which a fading menu has not.
    StillPicture still;
    std::vector<float> cells;
    winrt::com_ptr<ID3D11Texture2D> staging;
    D3D11_TEXTURE2D_DESC have{};
    bool settled = false;
    const ULONGLONG look = GetTickCount64();
    while (!settled && GetTickCount64() - look < 700) {
        auto frame = pool.TryGetNextFrame();
        if (!frame) {
            Sleep(1);
            continue;
        }
        const int64_t at = frame.SystemRelativeTime().count();
        if (at < first) {
            frame.Close();
            continue;
        }
        auto access =
            frame.Surface()
                .as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        winrt::com_ptr<ID3D11Texture2D> tex;
        winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(tex.put())));
        frame_cells(dev, tex.get(), staging, have, cells);
        frame.Close();
        settled = still.add(cells, at);
    }
    PSP_INFO("photo: screen clear after %llu ms (menu %s, hidden at %llu ms, new frames at %llu "
             "ms, picture %s)",
             static_cast<unsigned long long>(GetTickCount64() - started),
             before == game::PhotoUi::Shown    ? "was up"
             : before == game::PhotoUi::Hidden ? "already hidden"
                                               : "state not readable",
             static_cast<unsigned long long>(hidden_ms), static_cast<unsigned long long>(frames_ms),
             settled ? "still" : "kept moving");
    if (stuck)
        PSP_WARN("photo: the game still says its menu is up; it may be in this photo");
    return now_100ns();
}

// Captures one frame of `hwnd` and saves it. Runs on the capture thread.
void save_one(Device& dev, HWND hwnd)
{
    g_shooting.store(true, std::memory_order_release);
    struct ShootingGuard {
        ~ShootingGuard() { g_shooting.store(false, std::memory_order_release); }
    } shooting_guard;
    // Commit any live grade fade before the first frame (pass 11): the fade runs on the
    // always-advanced stamp clock and would otherwise drift the look through the shot.
    game::timeflow_look_commit();
    // Series S: stock photo mode renders at 2/3 and upscales. Pin the game's own scale
    // constant to native for the capture window so every accumulated frame carries full
    // detail; ledger-restored when the photo is done. `pin_native_scale=0` under [photo]
    // keeps the stock behaviour.
    struct PinGuard {
        bool on = false;
        ~PinGuard()
        {
            if (on)
                game::upscaler_pin_native(false);
        }
    } pin_guard;
    if (core::setting_on(core::Setting::NativeScale)) {
        pin_guard.on = game::upscaler_pin_native(true);
        if (!pin_guard.on)
            PSP_WARN("photo: native render scale not pinned (constant not as expected)");
    }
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
    const DisplayWhite display = display_white(hwnd);
    const float white = display.white;
    PSP_INFO("photo: display HDR %s, SDR white %.2f (%s)", display.hdr, white,
             display.read ? "from Windows" : "default, not readable");
    uint32_t exposure_us = grab_exposure_us();
    const uint32_t exposure_asked = exposure_us;
    g_meta.clear();
    // Safety switch: a long exposure in a vehicle used to wedge the world update (fixed by
    // the shared-block wait in timeflow). Set true to fall back to a plain photo in a
    // vehicle if that ever comes back.
    // Safety switch (off). Folded behind `if constexpr`: a constexpr-off && chain is a
    // constant conditional and MSVC /W4+/WX rejects it (C4127).
    constexpr bool kRefuseVehicleExposure = false;
    if constexpr (kRefuseVehicleExposure) {
        if (exposure_us && game::follow_in_vehicle()) {
            game::camera_notice("Long exposure needs you on foot for now");
            PSP_WARN("photo: long exposure refused while the player is in a vehicle; "
                     "taking a plain photo instead");
            exposure_us = 0;
        }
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
    const uint32_t sr_asked = grab_super();
    const uint32_t sr_want = game::camera_owns_pose() ? sr_asked : 1;
    if (sr_asked > 1 && sr_want == 1)
        PSP_WARN("photo: super resolution needs photo mode's camera; this photo is screen size");
    // The upscaler keeps its history: frames rendered without it are aliased and carry a
    // fixed screen pattern that a moving long exposure locks onto (a fine mesh in the photo).
    // `sr_fresh_frames=1` under [photo] in the settings file renders every frame fresh.
    const bool sr_fresh = sr_want > 1 && core::setting_on(core::Setting::FreshFrames);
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
    const int64_t clear_from = wait_for_clear_screen(dev, pool);
    const ULONGLONG clear_tick = GetTickCount64();
    // Only a state that was seen to work says anything about the menu coming back.
    const bool ui_known = game::photo_ui_state() == game::PhotoUi::Hidden;
    bool ui_back = false;
    const auto next_frame = [&](ULONGLONG deadline) -> bool {
        while (GetTickCount64() < deadline) {
            if (ui_known && averaged && game::photo_ui_state() == game::PhotoUi::Shown) {
                if (!ui_back)
                    PSP_WARN("photo: photo mode's menu came back during the photo; keeping the "
                             "%d frames taken before it", averaged);
                ui_back = true;
                return false;
            }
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
            // Nothing from before the screen was clear. The time limit is for a system whose
            // capture times could not be compared.
            const bool early = stamp < clear_from && GetTickCount64() < clear_tick + 1000;
            if (frames < 4 || early || stamp == last_stamp) {
                if (frames >= 4 && !early)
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
    uint32_t exposure_fps = 240;
    double start_s = 0.0; // game time the settle run took, before the exposure proper
    if (exposure_us != 0) {
        exposure_fps = static_cast<uint32_t>(core::setting(core::Setting::ExposureFps));
        // `hair_dt`: 0 (default) leaves hair/cloth alone during a shot - freeze_all_hair
        // covers it. 1 = follow the world's step (opt-in for freeze_all_hair=0 experiments;
        // only sane with frame-sized slices).
        game::timeflow_set_hair_fix(core::setting(core::Setting::HairStep));
        game::timeflow_set_freeze(core::setting(core::Setting::FreezePlayerHair),
                                  core::setting(core::Setting::HoldControls));
        // freeze_all_hair: skip every secondary-motion step for the whole shot (the
        // 2026-12-20 log proved the player-owner heuristic matches nothing, and a missed
        // component whips through 25..90 ms steps per pass). freeze_player_pose: hold the
        // body's anim rate at 0.0 so the pose cannot drift from the frozen strands.
        // `vehicle_hair` (default 1): in a vehicle the hair is stepped at the world step
        // instead of frozen; 0 freezes it as on foot.
        game::timeflow_set_vehicle_hair(core::setting(core::Setting::VehicleHair));
        game::timeflow_set_freeze_all(core::setting(core::Setting::FreezeAllHair));
        game::timeflow_set_pose_freeze(core::setting(core::Setting::FreezePose));
        // In a vehicle every world pass is a chance for the game's vehicle jobs to trip over
        // the held world (rescued stalls), so fewer, longer passes there for now.
        if (game::follow_in_vehicle())
            exposure_fps = std::min(
                exposure_fps, static_cast<uint32_t>(core::setting(core::Setting::ExposureFpsVehicle)));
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
        // Hard cap (pass 11): the exposure is bounded even if the game-time end condition
        // misbehaves (a runaway pass count is stopped and named in the log).
        const uint32_t pass_cap = static_cast<uint32_t>(samples) * 2 + 64;
        // Settle run: the world runs this much game time at the normal exposure step before any
        // frame is kept. Hair and cloth come out of photo mode's hold with a kick (they jump
        // forward, frizz or clip, then settle); recording only after they settle keeps that
        // out of the photo. In a moving car this is just a few metres more of the drive.
        // `exposure_preroll_ms` under [photo], 0..2000, default 400.
        const int preroll_ms = core::setting(core::Setting::Preroll);
        if (preroll_ms > 0) {
            const double preroll_s = preroll_ms / 1000.0;
            game::timeflow_set_slice(1.0f / static_cast<float>(exposure_fps));
            game::timeflow_dump_jobs("before release");
            game::timeflow_release(true);
            released = true;
            const ULONGLONG pre_deadline =
                GetTickCount64() + 3000 + static_cast<ULONGLONG>(preroll_s * exposure_fps) * 200;
            while (GetTickCount64() < pre_deadline && game::timeflow_game_seconds() < preroll_s) {
                if (auto f = pool.TryGetNextFrame()) {
                    f.Close();
                    continue;
                }
                game::timeflow_stall_rescue();
                Sleep(1);
            }
            start_s = game::timeflow_game_seconds();
            PSP_INFO("photo: settle run %.3f s of game time in %u passes before recording", start_s,
                     game::timeflow_passes());
            // Frames rendered during the settle run must not be kept.
            while (auto f = pool.TryGetNextFrame())
                f.Close();
        }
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
            if (game::timeflow_game_seconds() - start_s >= exposure_s)
                break;
            if (game::timeflow_passes() > pass_cap) {
                PSP_WARN("photo: pass cap %u hit at %.3f s of %.3f asked for; stopping early",
                         pass_cap, game::timeflow_game_seconds() - start_s, exposure_s);
                break;
            }
            if (averaged > 2 && GetTickCount64() - last_partial >= kPartialEveryMs) {
                last_partial = GetTickCount64();
                write_partial(sum, averaged, w, h, white, L"-partial");
            }
        }
        if (sr_want > 1)
            game::camera_jitter_px(0.0f, 0.0f, 0.0f);
        PSP_INFO("photo: engine-timed exposure: %.3f s of game time in %u passes, %d frames",
                 game::timeflow_game_seconds() - start_s, game::timeflow_passes(), averaged);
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
            // Not on long exposures: motion has no fine detail to bring back, and sharpening
            // would only lift noise in the streaks.
            const int pct = core::setting(core::Setting::Sharpen);
            super_sharpen(sr, sum, static_cast<float>(pct) / 100.0f);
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
    // bounds), so the client rect is cut out of it, scaled if the two sizes differ. DWM
    // always answers in real pixels; the client area does so only because this thread is
    // DPI aware (see thread_main).
    {
        RECT frame{}, client{};
        POINT origin{0, 0};
        if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame,
                                            sizeof frame)) &&
            GetClientRect(hwnd, &client) && ClientToScreen(hwnd, &origin)) {
            const Crop crop = client_crop(
                {frame.left, frame.top, frame.right, frame.bottom},
                {origin.x, origin.y, origin.x + client.right, origin.y + client.bottom},
                static_cast<long>(w), static_cast<long>(h));
            if (crop.kind == Crop::Kind::Refused) {
                PSP_WARN("photo: kept the whole %ux%u picture; the window's inside (%ldx%ld at "
                         "%ld,%ld) does not fit its frame (%ldx%ld at %ld,%ld)",
                         w, h, client.right, client.bottom, origin.x, origin.y,
                         frame.right - frame.left, frame.bottom - frame.top, frame.left,
                         frame.top);
            } else if (crop.kind == Crop::Kind::Cut) {
                std::vector<float> cut(static_cast<size_t>(crop.w) * crop.h * 3);
                for (long y = 0; y < crop.h; ++y)
                    std::copy_n(sum.data() + (static_cast<size_t>(crop.y + y) * w + crop.x) * 3,
                                static_cast<size_t>(crop.w) * 3,
                                cut.data() + static_cast<size_t>(y) * crop.w * 3);
                PSP_INFO("photo: window frame cut off (%ux%u -> %ldx%ld at %ld,%ld)", w, h,
                         crop.w, crop.h, crop.x, crop.y);
                sum.swap(cut);
                w = static_cast<UINT>(crop.w);
                h = static_cast<UINT>(crop.h);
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

    const OutputFormat format = grab_format();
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
            "SDR white: %.2f (%s source, %s, HDR %s)\n"
            "Stall rescues: %u\n"
            "Shared-block waits: %u",
            studio::kName, studio::kVersion, exposure_asked / 1e6,
            exposure_asked != exposure_us ? (exposure_us == 0 && exposure_asked < 1000 ? " (still frame: under 1 ms)" : " (long exposure refused)") : "",
            exposure_us ? game::timeflow_game_seconds() - start_s : 0.0,
            exposure_us ? game::timeflow_passes() : 0u, averaged,
            jittered ? "accumulated" : "averaged", black, repeats,
            sr_asked, sr_factor_used ? sr_factor_used : 1u,
            sr_joined, exposure_us ? "long exposure, motion-blended" : sr_fresh ? "fresh" : "converged", grab_follow() ? "on" : "off",
            game::follow_in_vehicle() ? "yes" : "no", cam, game::camera_motion_blur(), w, h,
            grab_format_name(format), white, linear_source ? "linear" : "sRGB",
            display.read ? "from Windows" : "default", display.hdr,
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
    // Window sizes in real pixels. The host makes only its own window thread DPI aware, so
    // on a scaled desktop (175 %, say) this thread would be told a 3840x2160 window is
    // 2194x1234 and cut the photo down to that corner.
    if (!SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        PSP_WARN("photo: capture thread is not DPI aware; window sizes may be scaled");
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

void grab_start() noexcept
{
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
    core::setting_set(core::Setting::Format, static_cast<int>(f));
}

OutputFormat grab_format() noexcept
{
    return static_cast<OutputFormat>(core::setting(core::Setting::Format));
}

void grab_set_super(uint32_t factor) noexcept
{
    core::setting_set(core::Setting::SuperRes, static_cast<int>(factor));
}

uint32_t grab_super() noexcept
{
    return static_cast<uint32_t>(core::setting(core::Setting::SuperRes));
}

void grab_set_follow(bool on) noexcept
{
    core::setting_set(core::Setting::Follow, on ? 1 : 0);
}

bool grab_follow() noexcept { return core::setting_on(core::Setting::Follow); }

void grab_set_exposure_us(uint32_t us) noexcept
{
    core::setting_set(core::Setting::Exposure, static_cast<int>(us));
}

uint32_t grab_exposure_us() noexcept
{
    return static_cast<uint32_t>(core::setting(core::Setting::Exposure));
}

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
    std::snprintf(out, cap, "%s",
                  core::setting_words(core::spec(core::Setting::Exposure), static_cast<int>(us)).c_str());
}

void* grab_window() noexcept { return game_window(); }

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
