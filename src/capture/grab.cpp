// Saves photos by capturing the game window with Windows' own window capture.
//
// The game's image only exists, finished, in the runner's swapchain; capturing the
// window gets exactly that without hooking anyone's Present. Frames are taken as
// 16-bit float (scRGB) so HDR output is captured faithfully, then tone mapped to
// 8-bit sRGB and written as PNG or JPG with WIC. When the game runs in HDR, the picture is
// also written as it was, in 16-bit float, as JPEG XR.

#include "capture/grab.hpp"
#include "capture/crop.hpp"
#include "capture/dng.hpp"
#include "capture/still.hpp"
#include "capture/super.hpp"
#include "capture/tone.hpp"

#include "core/log.hpp"
#include "core/settings.hpp"
#include "core/trace.hpp"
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
#include <DirectXPackedVector.h>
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
#include <optional>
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

// Linear (SDR white = 1) to an sRGB byte.
uint8_t srgb8(float x) noexcept
{
    if (!(x > 0.0f))
        return 0;
    const float s = x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
    const float v = s * 255.0f + 0.5f;
    return static_cast<uint8_t>(v >= 255.0f ? 255.0f : v);
}

// The same with a soft shoulder above 0.8 so
// HDR highlights roll off instead of clipping hard.
uint8_t to_srgb8(float x) noexcept
{
    constexpr float knee = 0.8f;
    if (x > knee)
        x = knee + (1.0f - knee) * (1.0f - std::exp(-(x - knee) / (1.0f - knee)));
    return srgb8(x);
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
std::wstring data_dir() noexcept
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
    return data;
}

std::wstring photo_dir() noexcept
{
    const std::wstring data = data_dir();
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

// The runner's own HDR switch, from the settings.ini it keeps in its data directory (one
// folder per game copy; the one saved last is the one in use). It is applied when the game
// starts, so it is read once, then.
std::optional<bool> read_game_hdr() noexcept
{
    const std::wstring data = data_dir();
    if (data.empty())
        return std::nullopt;
    std::wstring best;
    ULONGLONG newest = 0;
    const auto look = [&](const std::wstring& path) {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) ||
            (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return;
        const ULONGLONG t = (static_cast<ULONGLONG>(a.ftLastWriteTime.dwHighDateTime) << 32) |
                            a.ftLastWriteTime.dwLowDateTime;
        if (best.empty() || t > newest) {
            best = path;
            newest = t;
        }
    };
    look(data + L"\\settings.ini");
    WIN32_FIND_DATAW f{};
    const HANDLE find = FindFirstFileW((data + L"\\*").c_str(), &f);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if ((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && f.cFileName[0] != L'.')
                look(data + L"\\" + f.cFileName + L"\\settings.ini");
        } while (FindNextFileW(find, &f));
        FindClose(find);
    }
    if (best.empty())
        return std::nullopt;
    const HANDLE file = CreateFileW(best.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return std::nullopt;
    std::string text(256 * 1024, '\0');
    DWORD got = 0;
    const bool ok = ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &got, nullptr);
    CloseHandle(file);
    text.resize(ok ? got : 0);
    return hdr_switch(core::ini_decode(text));
}
std::optional<bool> g_game_hdr;

const char* game_hdr_words() noexcept
{
    return !g_game_hdr ? "unknown" : *g_game_hdr ? "on" : "off";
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

enum class MetaIn { Png, Jpg, Jxr };

void write_meta(IWICBitmapFrameEncode* frame, MetaIn in) noexcept
{
    winrt::com_ptr<IWICMetadataQueryWriter> q;
    if (FAILED(frame->GetMetadataQueryWriter(q.put())) || !q)
        return;
    const std::string software = std::string(studio::kName) + " " + studio::kVersion;
    if (in == MetaIn::Png) {
        put_text(q.get(), L"/tEXt/{str=Software}", software);
        if (!g_meta.empty())
            put_text(q.get(), L"/tEXt/{str=Description}", g_meta);
    } else if (in == MetaIn::Jxr) {
        put_text(q.get(), L"/ifd/{ushort=305}", software);
        if (!g_meta.empty())
            put_text(q.get(), L"/ifd/{ushort=270}", g_meta);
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
    write_meta(frame.get(), MetaIn::Png);
    if (FAILED(frame->WritePixels(h, w * 4, static_cast<UINT>(bgra.size()),
                                  const_cast<BYTE*>(bgra.data()))) ||
        FAILED(frame->Commit()) || FAILED(enc->Commit()))
        return false;
    return true;
}

// Encodes the accumulated sum (already linear) as BGRA. Used for the final image and for
// the partial dump a long capture leaves behind if it dies.
// `fit` brings an HDR picture into SDR first; `exact` writes an SDR picture as it was shown.
bool encode_bgra(const std::vector<float>& sum, int n, UINT w, UINT h, float white,
                 std::vector<uint8_t>& bgra, const HdrToSdr* fit = nullptr, bool exact = false) noexcept
{
    if (n <= 0 || sum.size() != static_cast<size_t>(w) * h * 3)
        return false;
    bgra.resize(static_cast<size_t>(w) * h * 4);
    const float scale = 1.0f / (white * static_cast<float>(n));
    if (fit) {
        for (size_t i = 0, px = static_cast<size_t>(w) * h; i < px; ++i) {
            const float r = sum[i * 3 + 0] * scale, g = sum[i * 3 + 1] * scale,
                        b = sum[i * 3 + 2] * scale;
            const float k = fit->gain(std::max({r, g, b}));
            bgra[i * 4 + 0] = srgb8(b * k);
            bgra[i * 4 + 1] = srgb8(g * k);
            bgra[i * 4 + 2] = srgb8(r * k);
            bgra[i * 4 + 3] = 255;
        }
        return true;
    }
    for (size_t i = 0, px = static_cast<size_t>(w) * h; i < px; ++i) {
        for (int c = 0; c < 3; ++c) {
            const float v = sum[i * 3 + 2 - c] * scale;
            bgra[i * 4 + c] = exact ? srgb8(v) : to_srgb8(v);
        }
        bgra[i * 4 + 3] = 255;
    }
    return true;
}

// The partial images of the photo being taken (capture thread only), removed once it is saved.
std::vector<std::wstring> g_partials;

void drop_partials() noexcept
{
    for (const std::wstring& path : g_partials)
        if (!DeleteFileW(path.c_str()))
            PSP_WARN("photo: could not remove a partial image (error %lu)", GetLastError());
    g_partials.clear();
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
    else {
        PSP_INFO("photo: partial image written after %d samples", n);
        try {
            g_partials.push_back(path);
        } catch (...) { // then it stays
        }
    }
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
    write_meta(frame.get(), MetaIn::Jpg);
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

// --- HDR --------------------------------------------------------------------

// The picture as captured: linear, 1.0 = 80 nits, 16-bit float, as JPEG XR. Windows' own HDR
// screenshots are the same kind of file, so Photos shows it in HDR.
bool write_jxr(const std::wstring& path, UINT w, UINT h, const std::vector<float>& sum, int n) noexcept
{
    if (n <= 0 || sum.size() != static_cast<size_t>(w) * h * 3)
        return false;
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
        FAILED(wic->CreateEncoder(GUID_ContainerFormatWmp, nullptr, enc.put())) ||
        FAILED(enc->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(frame.put(), props.put())))
        return false;
    if (props) {
        PROPBAG2 bag{};
        bag.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT value{};
        value.vt = VT_R4;
        value.fltVal = 0.95f;
        props->Write(1, &bag, &value);
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat64bppRGBAHalf;
    if (FAILED(frame->Initialize(props.get())) || FAILED(frame->SetSize(w, h)) ||
        FAILED(frame->SetPixelFormat(&fmt)) || fmt != GUID_WICPixelFormat64bppRGBAHalf)
        return false;
    write_meta(frame.get(), MetaIn::Jxr);
    constexpr UINT kRows = 64;
    std::vector<float> line(static_cast<size_t>(w) * 4);
    std::vector<uint16_t> strip(static_cast<size_t>(w) * 4 * kRows);
    const float scale = 1.0f / static_cast<float>(n);
    for (UINT y = 0; y < h; y += kRows) {
        const UINT rows = std::min(kRows, h - y);
        for (UINT r = 0; r < rows; ++r) {
            const float* src = sum.data() + static_cast<size_t>(y + r) * w * 3;
            for (UINT x = 0; x < w; ++x) {
                for (int c = 0; c < 3; ++c)
                    line[x * 4 + c] = src[x * 3 + c] * scale;
                line[x * 4 + 3] = 1.0f;
            }
            DirectX::PackedVector::XMConvertFloatToHalfStream(
                strip.data() + static_cast<size_t>(r) * w * 4, sizeof(uint16_t), line.data(),
                sizeof(float), line.size());
        }
        if (FAILED(frame->WritePixels(rows, w * 8, rows * w * 8, reinterpret_cast<BYTE*>(strip.data()))))
            return false;
    }
    return SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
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

// SDR white in this capture, measured: a small white window behind the game, on the same
// display, captured the same way. What Windows reports can be wrong or missing, and then every
// photo is too bright or too dark by that factor. Nothing when no frame came in time.
std::optional<float> measure_white(Device& dev, HWND game) noexcept
{
    constexpr int kSide = 64;
    static const ATOM cls = [] {
        WNDCLASSW c{};
        c.lpfnWndProc = DefWindowProcW;
        c.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
        c.hInstance = GetModuleHandleW(nullptr);
        c.lpszClassName = L"PhotoStudioPlusWhite";
        return RegisterClassW(&c);
    }();
    RECT r{};
    if (!cls || !GetWindowRect(game, &r))
        return std::nullopt;
    struct Window {
        HWND h = nullptr;
        ~Window()
        {
            if (h)
                DestroyWindow(h);
        }
    } win;
    win.h = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"PhotoStudioPlusWhite", L"",
                            WS_POPUP, (r.left + r.right - kSide) / 2, (r.top + r.bottom - kSide) / 2,
                            kSide, kSide, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!win.h)
        return std::nullopt;
    SetWindowPos(win.h, HWND_BOTTOM, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    UpdateWindow(win.h);
    try {
        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem,
                                                     IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        winrt::check_hresult(interop->CreateForWindow(
            win.h, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item)));
        auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            dev.winrt_device, wgd::DirectXPixelFormat::R16G16B16A16Float, 1, item.Size());
        auto session = pool.CreateCaptureSession(item);
        try {
            session.IsBorderRequired(false);
        } catch (...) {
        }
        session.StartCapture();
        std::optional<float> white;
        const ULONGLONG started = GetTickCount64();
        while (!white && GetTickCount64() - started < 600) {
            MSG m;
            while (PeekMessageW(&m, win.h, 0, 0, PM_REMOVE))
                DispatchMessageW(&m);
            auto frame = pool.TryGetNextFrame();
            if (!frame) {
                Sleep(2);
                continue;
            }
            auto access =
                frame.Surface()
                    .as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            winrt::com_ptr<ID3D11Texture2D> tex, staging;
            winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(tex.put())));
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags = 0;
            winrt::check_hresult(dev.d3d->CreateTexture2D(&d, nullptr, staging.put()));
            dev.ctx->CopyResource(staging.get(), tex.get());
            D3D11_MAPPED_SUBRESOURCE map{};
            winrt::check_hresult(dev.ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &map));
            const auto* p = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(map.pData) +
                                                              d.Height / 2 * map.RowPitch) +
                            d.Width / 2 * 4;
            const float v = half(p[1]);
            // The first frame can be from before the window was painted.
            if (v > 0.5f && std::fabs(half(p[0]) - v) < 0.02f * v && std::fabs(half(p[2]) - v) < 0.02f * v)
                white = v;
            dev.ctx->Unmap(staging.get(), 0);
            frame.Close();
        }
        session.Close();
        pool.Close();
        return white;
    } catch (...) {
        return std::nullopt;
    }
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
// Super debug: how long each part of a photo took.
class Stages {
public:
    void done(const char* what) noexcept
    {
        LARGE_INTEGER now{}, hz{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&hz);
        PSP_TRACE("stage: %s took %.1f ms", what,
                  static_cast<double>(now.QuadPart - last_.QuadPart) * 1000.0 / static_cast<double>(hz.QuadPart));
        last_ = now;
    }

private:
    LARGE_INTEGER last_ = [] {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return t;
    }();
};

void save_one(Device& dev, HWND hwnd)
{
    Stages stages;
    g_partials.clear(); // those of a photo that was not saved stay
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

    const uint32_t exposure_set = grab_exposure_us();
    // In a vehicle the exposure can run in real time (`vehicle_real_time` under [photo]): the
    // game drives on at normal speed with its own hair and physics, and every frame it shows
    // is kept. Below 1/8 s that is only two or three frames, so those are sliced as before.
    constexpr uint32_t kRealTimeFromUs = 125000;
    const bool real_time = exposure_set >= kRealTimeFromUs && game::follow_in_vehicle() &&
                           core::setting_on(core::Setting::RealTime);
    const auto size = item.Size();
    // Real time does not wait for this thread, so frames may queue up.
    auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        dev.winrt_device, wgd::DirectXPixelFormat::R16G16B16A16Float, real_time ? 3 : 1, size);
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
    // Kept for a minute, so photos taken in a row do not wait for it again.
    static std::optional<float> s_measured;
    static ULONGLONG s_measured_at = 0;
    static float s_reported = 0.0f;
    static HMONITOR s_monitor = nullptr;
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!s_measured || GetTickCount64() - s_measured_at > 60'000 || s_reported != display.white ||
        s_monitor != monitor) {
        s_measured = measure_white(dev, hwnd);
        s_measured_at = GetTickCount64();
        s_reported = display.white;
        s_monitor = monitor;
    }
    const std::optional<float> reported =
        display.read ? std::optional<float>(display.white) : std::nullopt;
    float white = sdr_white(s_measured, reported, g_game_hdr, 1.0f);
    PSP_INFO("photo: display HDR %s, game HDR %s, SDR white %.2f (measured %.2f, reported %.2f %s)",
             display.hdr, game_hdr_words(), white, s_measured.value_or(0.0f), display.white,
             display.read ? "from Windows" : "default, not readable");
    uint32_t exposure_us = exposure_set;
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
    // when slowed (floor at 0x6847660), and nothing visibly moves in under a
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
            game::timeflow_set_real_time(false);
        }
    } release_guard{released};

    // One sample is one presented frame. Windows repeats the current frame when nothing new
    // was rendered, and counting a repeat twice silently halves the sample count, so a
    // frame only counts when its timestamp differs from the last one taken.
    int64_t last_stamp = -1;
    int64_t first_stamp = -1;
    // Super debug keeps the first frame by itself, to hold against the finished photo.
    std::vector<float> first_frame;
    UINT first_w = 0, first_h = 0;
    Super sr;
    const uint32_t sr_asked = grab_super();
    const uint32_t sr_want = game::camera_owns_pose() && !real_time ? sr_asked : 1;
    if (sr_asked > 1 && real_time)
        PSP_WARN("photo: no super resolution in a real-time exposure (joining is too slow for it)");
    else if (sr_asked > 1 && sr_want == 1)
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
    stages.done("setting up");
    const int64_t clear_from = wait_for_clear_screen(dev, pool);
    stages.done("waiting for a clear screen");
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
                if (released && !s_dumped && core::log_debug() &&
                    game::timeflow_ms_since_pass() > 2500) {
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
            const int64_t gap = last_stamp < 0 ? 0 : stamp - last_stamp;
            last_stamp = stamp;
            if (first_stamp < 0)
                first_stamp = stamp;
            const int64_t taken_at = now_100ns();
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
                        sr.anchor = true;
                        sr.match = exposure_us == 0;
                        sr.agree = exposure_us != 0;
                        if (exposure_us != 0)
                            sr.sq.assign(static_cast<size_t>(sr.bw) * sr.bh, 0.0f);
                    }
                }
            }
            if (sum.size() != static_cast<size_t>(w) * h * 3)
                sum.assign(static_cast<size_t>(w) * h * 3, 0.0f);
            in_bands(0, h, [&](size_t, UINT from, UINT to) {
            for (UINT y = from; y < to; ++y) {
                const uint16_t* row = row_at(y);
                float* acc = sum.data() + static_cast<size_t>(y) * w * 3;
                for (UINT x = 0; x < w; ++x) {
                    for (int c = 0; c < 3; ++c) {
                        const float v = half(row[x * 4 + c]);
                        acc[x * 3 + c] += linear_source ? v : srgb_to_linear(v);
                    }
                }
            }
            });
            // Long exposures are joined too, with a motion map: where things move, each fine
            // pixel would average only the frames whose shift landed near it (a different
            // slice of time: a mesh), so there the enlarged plain average is used instead.
            if (sr.factor > 1 && w == sr.w && h == sr.h)
                super_add(sr, [&](UINT x, UINT y, int c) { return half(row_at(y)[x * 4 + c]); });
            if (core::trace_on()) {
                double mean = 0.0;
                float most = 0.0f;
                for (UINT gy = 0; gy < 54; ++gy) {
                    const uint16_t* row = row_at((2 * gy + 1) * h / 108);
                    for (UINT gx = 0; gx < 96; ++gx) {
                        const uint16_t* q = row + static_cast<size_t>((2 * gx + 1) * w / 192) * 4;
                        const float l = 0.2126f * half(q[0]) + 0.7152f * half(q[1]) + 0.0722f * half(q[2]);
                        mean += l / (54.0 * 96.0);
                        most = std::max(most, l);
                    }
                }
                core::trace("frame %d (%d seen): shown at %+.1f ms, %.1f ms after the last, picked up %.1f ms "
                            "late, handled in %.1f ms; mean %.5f max %.2f; pass %u, game time %.5f s, camera "
                            "frame %llu, upscales %u; joined %d skipped %d, shift %.3f %.3f px",
                            averaged + 1, frames, static_cast<double>(stamp - first_stamp) / 1e4,
                            static_cast<double>(gap) / 1e4, static_cast<double>(taken_at - stamp) / 1e4,
                            static_cast<double>(now_100ns() - taken_at) / 1e4, mean / white, most / white,
                            game::timeflow_passes(), game::timeflow_game_seconds(),
                            static_cast<unsigned long long>(game::camera_frames()), game::upscaler_dispatches(),
                            sr.joined, sr.skipped, sr.at_x, sr.at_y);
                if (averaged == 0) {
                    first_frame = sum;
                    first_w = w;
                    first_h = h;
                }
            }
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
        game::timeflow_set_vehicle_hair_sync(core::setting(core::Setting::VehicleHairSync));
        game::timeflow_set_freeze_all(core::setting(core::Setting::FreezeAllHair));
        game::timeflow_set_pose_freeze(real_time ? 0 : core::setting(core::Setting::FreezePose));
        if (real_time)
            game::timeflow_set_hair_fix(0);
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
                // Screen size: at most half a pixel either way, or the average gets soft.
                // Super resolution lines the frames up, so it can use the wider pattern.
                const bool joins = sr_want > 1 && static_cast<size_t>(size.Width) * size.Height * 4 <=
                                                      kSuperMaxPixels;
                const double reach = joins ? 2.0 : 1.0;
                const double jx = (halton(i + 1, 2) - 0.5) * reach;
                const double jy = (halton(i + 1, 3) - 0.5) * reach;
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
    } else if (real_time) {
        const double exposure_s = exposure_us / 1e6;
        game::timeflow_set_slice(0.0f);
        game::timeflow_set_real_time(true);
        // next_frame drops the capture's first three frames; drop them while still held.
        const ULONGLONG warm_deadline = GetTickCount64() + 500;
        while (frames < 3 && GetTickCount64() < warm_deadline) {
            if (auto f = pool.TryGetNextFrame()) {
                f.Close();
                ++frames;
            } else {
                Sleep(1);
            }
        }
        game::timeflow_release(true);
        released = true;
        // A frame reaches the screen a few passes after the world made it, and one still frame
        // among a dozen shows as a ghost: the first passes are never kept. `exposure_preroll_ms`
        // makes this run longer, for hair that still has to settle.
        constexpr uint32_t kLeadPasses = 4;
        const double lead_s = core::setting(core::Setting::Preroll) / 1000.0;
        const ULONGLONG lead_deadline = GetTickCount64() + 5000;
        while ((game::timeflow_passes() < kLeadPasses || game::timeflow_game_seconds() < lead_s) &&
               GetTickCount64() < lead_deadline) {
            if (auto f = pool.TryGetNextFrame()) {
                f.Close();
                continue;
            }
            game::timeflow_stall_rescue();
            Sleep(1);
        }
        while (auto f = pool.TryGetNextFrame())
            f.Close();
        start_s = game::timeflow_game_seconds();
        const uint32_t lead_passes = game::timeflow_passes();
        const int frames_before = frames;
        LARGE_INTEGER from{}, to{};
        QueryPerformanceCounter(&from);
        double longest_gap = 0.0;
        LARGE_INTEGER last = from;
        // A slow computer only gets as long as it needs at 1/5 of normal speed.
        const ULONGLONG deadline = GetTickCount64() + 5000 + static_cast<ULONGLONG>(exposure_s * 5000.0);
        while (next_frame(deadline)) {
            QueryPerformanceCounter(&to);
            longest_gap = std::max(longest_gap, static_cast<double>(to.QuadPart - last.QuadPart) / qpc_hz);
            last = to;
            if (game::timeflow_game_seconds() - start_s >= exposure_s)
                break;
        }
        QueryPerformanceCounter(&to);
        const double took = static_cast<double>(to.QuadPart - from.QuadPart) / qpc_hz;
        PSP_INFO("photo: real-time exposure: %.3f s of game time in %.3f s, %u passes, %d frames kept "
                 "of %d shown (%.1f a second), longest wait %.0f ms; %.3f s and %u passes before it",
                 game::timeflow_game_seconds() - start_s, took, game::timeflow_passes() - lead_passes,
                 averaged, frames - frames_before, took > 0.0 ? averaged / took : 0.0,
                 longest_gap * 1000.0, start_s, lead_passes);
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
        // Frozen hair and cloth have nothing to settle: the run would only let the people and
        // the vehicle move on from the moment that was framed, so it is left out.
        const game::HairMotion hair = game::timeflow_hair_motion();
        const bool at_once = hair != game::HairMotion::Loose;
        const int preroll_ms = at_once ? 0 : core::setting(core::Setting::Preroll);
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
        game::timeflow_set_exposure(static_cast<float>(exposure_s));
        if (at_once) {
            PSP_INFO("photo: settle run skipped (hair frozen), no ramp");
            // next_frame drops the capture's first three frames. Drop them while the world is
            // still held, so they do not cost the start of the exposure.
            PictureMoved picture;
            std::vector<float> cells;
            winrt::com_ptr<ID3D11Texture2D> cell_staging;
            D3D11_TEXTURE2D_DESC cell_have{};
            const auto read_cells = [&](wgc::Direct3D11CaptureFrame& f) {
                auto access = f.Surface()
                                  .as<::Windows::Graphics::DirectX::Direct3D11::
                                          IDirect3DDxgiInterfaceAccess>();
                winrt::com_ptr<ID3D11Texture2D> tex;
                winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(tex.put())));
                frame_cells(dev, tex.get(), cell_staging, cell_have, cells);
                f.Close();
            };
            const ULONGLONG warm_deadline = GetTickCount64() + 500;
            while (frames < 3 && GetTickCount64() < warm_deadline) {
                if (auto f = pool.TryGetNextFrame()) {
                    read_cells(f);
                    picture.held(cells);
                    ++frames;
                } else {
                    Sleep(1);
                }
            }
            game::timeflow_dump_jobs("before release");
            game::timeflow_release(true);
            released = true;
            // Frames shown before the world moved are not part of the exposure.
            const ULONGLONG first_deadline = GetTickCount64() + 3000;
            while (game::timeflow_passes() == 0 && GetTickCount64() < first_deadline) {
                game::timeflow_stall_rescue();
                Sleep(1);
            }
            // The next few pictures still show the framed moment (0.4.42 kept them: a sign left
            // one copy several times as strong as the others). The exposure starts with the
            // first one that has moved. Where nothing in view moves it does not matter which.
            constexpr uint32_t kLeadMost = 8;
            int waited = 0;
            bool moved = false;
            while (!moved && game::timeflow_passes() < kLeadMost &&
                   GetTickCount64() < first_deadline) {
                if (auto f = pool.TryGetNextFrame()) {
                    read_cells(f);
                    moved = picture.moved(cells);
                    waited += moved ? 0 : 1;
                } else {
                    game::timeflow_stall_rescue();
                    Sleep(1);
                }
            }
            start_s = game::timeflow_game_seconds();
            PSP_INFO("photo: %d still pictures left out, exposure from pass %u (%.4f s, %s)",
                     waited, game::timeflow_passes(), start_s,
                     moved ? "the picture moved" : "no movement seen");
        }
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
                // Half a pixel either way: what moves is averaged without lining it up.
                const double jx = halton(i, 2) - 0.5, jy = halton(i, 3) - 0.5;
                sr.asked.emplace_back(jx, jy);
                game::camera_jitter_px(static_cast<float>(jx), static_cast<float>(jy),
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
    stages.done("taking the frames");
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
            // Undoes the known blur of joining screen pixels onto the finer grid. `sr_sharpen`
            // (percent, 0 = off, 60 = closest to the scene offline) under [photo].
            const int pct = core::setting(core::Setting::Sharpen);
            super_sharpen(sr, sum, static_cast<float>(pct) / 100.0f);
            if (exposure_us != 0) {
                const double still = super_blend_motion(sr, sum, enlarged);
                PSP_INFO("photo: long exposure: camera offsets seen %d frames later, direction %s",
                         sr.guess_best / 2, sr.guess_best >= kAskedDelays * 2 ? "none"
                                            : sr.guess_best % 2 ? "reversed" : "as asked");
                PSP_INFO("photo: long exposure: %.0f%% of the picture still with detail (joined), the rest "
                         "from the enlarged average", still * 100.0);
            }
            w = sr.bw;
            h = sr.bh;
        } else {
            PSP_WARN("photo: too few frames to join; this photo is screen size");
        }
        sr = Super{};
    } else if (jittered && averaged > 1) {
        still_restore(sum, w, h);
    }
    stages.done("joining and sharpening");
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

    // The brightest value, and the brightness only 1 pixel in 5000 exceeds: single sparkles must
    // not decide how the rest of the picture is fitted into SDR.
    float peak = 0.0f, bright = 0.0f;
    {
        const float n_scale = 1.0f / (white * static_cast<float>(averaged));
        std::vector<uint32_t> bins(4096); // 256 an octave, 1/16 to 4096 times white
        const size_t px = static_cast<size_t>(w) * h;
        for (size_t i = 0; i < px; ++i) {
            const float m = std::max({sum[i * 3 + 0], sum[i * 3 + 1], sum[i * 3 + 2]}) * n_scale;
            if (!std::isfinite(m) || m <= 0.0f)
                continue;
            peak = std::max(peak, m);
            if (m > 0.0625f)
                ++bins[std::min<size_t>(static_cast<size_t>(std::log2(m * 16.0f) * 256.0f), 4095)];
        }
        size_t over = 0;
        for (size_t i = bins.size(); i-- > 0 && bright == 0.0f;)
            if ((over += bins[i]) > px / 5000)
                bright = std::exp2(static_cast<float>(i + 1) / 256.0f) / 16.0f;
    }
    if (!s_measured && !reported) {
        const float better = sdr_white(s_measured, reported, g_game_hdr, bright * white);
        if (better != white)
            PSP_WARN("photo: SDR white is not known; %.2f is taken from the picture", better);
        peak *= white / better;
        bright *= white / better;
        white = better;
    }
    // HDR on the desktop shows in the measured white too, when Windows does not say.
    const bool desktop_hdr = std::string_view(display.hdr) == "on" ||
                             (std::string_view(display.hdr) == "unknown" && white > 1.001f);
    const bool is_hdr = hdr_picture(desktop_hdr, g_game_hdr, bright);
    const OutputFormat format = grab_format();
    const bool hdr_copy =
        is_hdr && core::setting_on(core::Setting::HdrPhotos) && format != OutputFormat::Dng;
    PSP_INFO("photo: %s picture, brightest %.2f, highlights %.2f of SDR white%s",
             is_hdr ? "HDR" : "SDR", peak, bright, hdr_copy ? "; an HDR copy is saved too" : "");
    {
        const char* cam = game::camera_shot_locked() ? "shot camera (locked)"
                          : game::camera_studio_on() ? "studio camera"
                                                     : "game camera";
        char m[1280];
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
            "Picture: %s (game HDR %s, highlights %.2f of SDR white)\n"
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
            s_measured ? "measured" : display.read ? "from Windows" : "default", display.hdr, is_hdr ? "HDR" : "SDR",
            game_hdr_words(), bright,
            exposure_us ? game::timeflow_rescues() : 0u,
            exposure_us ? game::timeflow_block_waits() : 0u);
        g_meta = m;
        PSP_TRACE("in the file: %s", m);
    }
    stages.done("cropping and measuring");
    // Both files share one name so they sort together.
    const std::wstring png_path = photo_path(nullptr);
    if (png_path.empty()) {
        PSP_WARN("photo: no Pictures folder");
        return;
    }
    char narrow[MAX_PATH * 2] = {};
    std::optional<HdrToSdr> fit;
    if (is_hdr)
        fit.emplace(white * 80.0f, bright);
    const auto keep_first = [&] {
        const std::wstring side = core::trace_side_path(L" first frame.png");
        std::vector<uint8_t> pixels;
        if (first_frame.empty() || side.empty())
            return;
        if (encode_bgra(first_frame, 1, first_w, first_h, white, pixels, fit ? &*fit : nullptr, !is_hdr) &&
            write_png(side, first_w, first_h, pixels))
            core::trace("first frame kept (%ux%u)", first_w, first_h);
        stages.done("keeping the first frame");
    };

    if (format == OutputFormat::DngPng || format == OutputFormat::DngJpg ||
        format == OutputFormat::Dng) {
        // The raw gets the linear picture itself, before any tone mapping.
        const std::wstring dng_path = png_path.substr(0, png_path.size() - 3) + L"dng";
        DngShot shot;
        shot.width = w;
        shot.height = h;
        shot.exposure_seconds = static_cast<float>(exposure_asked / 1e6);
        shot.hdr_source = is_hdr;
        shot.peak = peak;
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
        core::trace_photo(dng_path);
        stages.done("writing the DNG");
        if (format == OutputFormat::Dng) {
            if (ok)
                drop_partials();
            keep_first();
            return; // raw only: no display file
        }
    }

    if (hdr_copy) {
        const std::wstring jxr_path = png_path.substr(0, png_path.size() - 3) + L"jxr";
        const bool ok = write_jxr(jxr_path, w, h, sum, averaged);
        WideCharToMultiByte(CP_UTF8, 0, jxr_path.c_str(), -1, narrow, sizeof narrow, nullptr, nullptr);
        if (ok)
            PSP_INFO("photo saved: %ux%u HDR %s", w, h, narrow);
        else
            PSP_WARN("photo: could not write the HDR copy %s", narrow);
        core::trace_photo(jxr_path);
        stages.done("writing the HDR copy");
    }

    PSP_INFO("photo: encoding %ux%u", w, h);
    std::vector<uint8_t> bgra;
    if (!encode_bgra(sum, averaged, w, h, white, bgra, fit ? &*fit : nullptr, !is_hdr)) {
        PSP_WARN("photo: nothing to encode");
        return;
    }
    stages.done("tone mapping");
    if (format == OutputFormat::Jpg || format == OutputFormat::DngJpg) {
        const std::wstring jpg_path = png_path.substr(0, png_path.size() - 3) + L"jpg";
        WideCharToMultiByte(CP_UTF8, 0, jpg_path.c_str(), -1, narrow, sizeof narrow, nullptr, nullptr);
        if (!write_jpg(jpg_path, w, h, bgra)) {
            PSP_WARN("photo: could not write the JPG");
            return;
        }
        PSP_INFO("photo saved: %ux%u (sdr white %.2f) %s", w, h, white, narrow);
        core::trace_photo(jpg_path);
        stages.done("writing the JPG");
        drop_partials();
        keep_first();
        return;
    }
    PSP_INFO("photo: writing the PNG");
    if (!write_png(png_path, w, h, bgra)) {
        PSP_WARN("photo: could not write the PNG");
        return;
    }
    WideCharToMultiByte(CP_UTF8, 0, png_path.c_str(), -1, narrow, sizeof narrow, nullptr, nullptr);
    PSP_INFO("photo saved: %ux%u (sdr white %.2f) %s", w, h, white, narrow);
    core::trace_photo(png_path);
    stages.done("writing the PNG");
    drop_partials();
    keep_first();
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
        core::trace_shot_begin();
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
        core::trace_shot_end();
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
    core::trace_start(photo_dir());
    if (g_thread.joinable())
        return;
    try {
        g_game_hdr = read_game_hdr();
        PSP_INFO("photo: HDR is %s in the game's settings", game_hdr_words());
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
