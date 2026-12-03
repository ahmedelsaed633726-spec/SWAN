#ifdef small
#undef small
#endif
// ============================================================================
//  SwanVision.h  -  Project SWAN : real-time screen vision (Wave 1)
//
//    primary screen -> GDI BitBlt -> HALFTONE downscale (max 1280 px wide) -> GDI+ JPEG (in memory) -> Base64
//
//  * Self-contained: only Windows headers + the C++ standard library (no cpr / nlohmann / other SWAN headers).
//  * Link: gdiplus (+ gdi32, user32, ole32).  MSVC links gdiplus.lib automatically through the pragma below.
//  * Privacy: a capture happens ONLY when the user explicitly asks (voice, typed phrase or the HUD "Vision"
//  button).
//    The JPEG lives in memory only: nothing is written to disk.
//  * SWAN's own window is excluded from the capture (WDA_EXCLUDEFROMCAPTURE, Windows 10 2004+) so SWAN sees what
//  is
//    BEHIND its HUD, not itself. main.cpp registers the window once through setHostWindow().
// ============================================================================
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>
#include <objidl.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// gdiplus.h uses unqualified min/max; NOMINMAX removed the macros, so provide them inside its namespace.
namespace Gdiplus {
using std::max;
using std::min;
} // namespace Gdiplus
#include <gdiplus.h>

#ifdef _MSC_VER
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#endif

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace swan::vision {

// ---------------------------------------------------------------------------
//  Base64 (standard alphabet, padded)
// ---------------------------------------------------------------------------
inline std::string base64(const uint8_t* d, size_t n) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (static_cast<uint32_t>(d[i]) << 16) |
                           (i + 1 < n ? static_cast<uint32_t>(d[i + 1]) << 8 : 0u) |
                           (i + 2 < n ? static_cast<uint32_t>(d[i + 2]) : 0u);
        out.push_back(T[(v >> 18) & 63]);
        out.push_back(T[(v >> 12) & 63]);
        out.push_back(i + 1 < n ? T[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < n ? T[v & 63] : '=');
    }
    return out;
}

// True when s is non-empty, a multiple of 4 long, and only holds Base64 characters with correct '=' padding.
inline bool isValidBase64(const std::string& s) {
    if (s.empty() || s.size() % 4 != 0)
        return false;
    size_t pad = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool alpha =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/';
        if (alpha) {
            if (pad)
                return false; // data after padding
        } else if (c == '=') {
            if (i < s.size() - 2)
                return false;
            ++pad;
        } else {
            return false;
        }
    }
    return pad <= 2;
}

// ---------------------------------------------------------------------------
//  GDI+ lifetime (started once per process, on first use; thread-safe via magic statics)
// ---------------------------------------------------------------------------
namespace detail {

struct GdiplusSession {
    ULONG_PTR token = 0;
    bool ok         = false;
    GdiplusSession() {
        Gdiplus::GdiplusStartupInput in;
        ok = Gdiplus::GdiplusStartup(&token, &in, nullptr) == Gdiplus::Ok;
    }
    ~GdiplusSession() {
        if (ok)
            Gdiplus::GdiplusShutdown(token);
    }
};
inline bool ensureGdiplus() {
    static GdiplusSession s;
    return s.ok;
}

inline bool jpegEncoderClsid(CLSID& clsid) {
    UINT num = 0, bytes = 0;
    if (Gdiplus::GetImageEncodersSize(&num, &bytes) != Gdiplus::Ok || bytes == 0)
        return false;
    std::vector<uint8_t> buf(bytes);
    auto* info = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
    if (Gdiplus::GetImageEncoders(num, bytes, info) != Gdiplus::Ok)
        return false;
    for (UINT i = 0; i < num; ++i) {
        if (info[i].MimeType && wcscmp(info[i].MimeType, L"image/jpeg") == 0) {
            clsid = info[i].Clsid;
            return true;
        }
    }
    return false;
}

// Encodes a GDI+ image as JPEG into memory.
inline bool encodeJpeg(Gdiplus::Image& img, int quality, std::vector<uint8_t>& out) {
    CLSID clsid{};
    if (!jpegEncoderClsid(clsid))
        return false;
    IStream* stream = nullptr;
    if (CreateStreamOnHGlobal(nullptr, TRUE, &stream) != S_OK || !stream)
        return false;
    ULONG q = static_cast<ULONG>(std::max(10, std::min(100, quality)));
    Gdiplus::EncoderParameters params{};
    params.Count                       = 1;
    params.Parameter[0].Guid           = Gdiplus::EncoderQuality;
    params.Parameter[0].Type           = Gdiplus::EncoderParameterValueTypeLong;
    params.Parameter[0].NumberOfValues = 1;
    params.Parameter[0].Value          = &q;
    bool ok                            = false;
    if (img.Save(stream, &clsid, &params) == Gdiplus::Ok) {
        HGLOBAL hg = nullptr;
        if (GetHGlobalFromStream(stream, &hg) == S_OK && hg) {
            const SIZE_T size = GlobalSize(hg);
            if (void* p = GlobalLock(hg)) {
                out.assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + size);
                GlobalUnlock(hg);
                // GlobalSize can exceed the real stream length: trim at the JPEG end-of-image marker if present.
                STATSTG st{};
                if (stream->Stat(&st, STATFLAG_NONAME) == S_OK && st.cbSize.QuadPart > 0 &&
                    static_cast<SIZE_T>(st.cbSize.QuadPart) <= out.size())
                    out.resize(static_cast<size_t>(st.cbSize.QuadPart));
                ok = !out.empty();
            }
        }
    }
    stream->Release();
    return ok;
}

} // namespace detail

// ---------------------------------------------------------------------------
//  The capture result
// ---------------------------------------------------------------------------
struct Capture {
    bool ok = false;
    std::vector<uint8_t> jpeg; // starts with FF D8 when ok
    std::string base64;        // Base64 of jpeg
    int srcWidth = 0, srcHeight = 0;
    int width = 0, height = 0; // size of the uploaded JPEG
    std::string error;
};

// The SWAN HUD window (set once by main.cpp). It is hidden from the capture while a screenshot is taken.
inline HWND& hostWindow() {
    static HWND h = nullptr;
    return h;
}
inline void setHostWindow(HWND h) {
    hostWindow() = h;
}

// Captures the PRIMARY screen, downscales it to at most maxWidth pixels wide (aspect ratio kept) and returns it as
// a JPEG + Base64.
inline Capture captureScreen(int maxWidth = 1280, int quality = 80) {
    Capture c;
    if (!detail::ensureGdiplus()) {
        c.error = "GDI+ could not start";
        return c;
    }
    // Hide SWAN's own window from the capture so the model sees the user's apps, not the HUD.
    HWND host     = hostWindow();
    bool excluded = false;
    if (host && IsWindow(host) && IsWindowVisible(host) && !IsIconic(host)) {
        excluded = SetWindowDisplayAffinity(host, WDA_EXCLUDEFROMCAPTURE) != FALSE;
        if (excluded)
            Sleep(160); // let DWM compose one frame without our window
    }

    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw <= 0 || sh <= 0) {
        c.error = "no primary screen";
        if (excluded)
            SetWindowDisplayAffinity(host, WDA_NONE);
        return c;
    }
    c.srcWidth  = sw;
    c.srcHeight = sh;
    int ow = sw, oh = sh;
    if (maxWidth > 0 && sw > maxWidth) {
        ow = maxWidth;
        oh = std::max(1, static_cast<int>(static_cast<long long>(sh) * maxWidth / sw));
    }

    HDC screen       = GetDC(nullptr);
    HDC full         = screen ? CreateCompatibleDC(screen) : nullptr;
    HBITMAP fullBmp  = screen ? CreateCompatibleBitmap(screen, sw, sh) : nullptr;
    HDC smallDC      = screen ? CreateCompatibleDC(screen) : nullptr;
    HBITMAP smallBmp = screen ? CreateCompatibleBitmap(screen, ow, oh) : nullptr;
    bool blitted     = false;
    if (full && fullBmp && smallDC && smallBmp) {
        HGDIOBJ oldFull  = SelectObject(full, fullBmp);
        HGDIOBJ oldSmall = SelectObject(smallDC, smallBmp);
        blitted          = BitBlt(full, 0, 0, sw, sh, screen, 0, 0, SRCCOPY | CAPTUREBLT) != FALSE;
        if (blitted) {
            if (ow == sw && oh == sh) {
                blitted = BitBlt(smallDC, 0, 0, sw, sh, full, 0, 0, SRCCOPY) != FALSE;
            } else {
                SetStretchBltMode(smallDC, HALFTONE);
                SetBrushOrgEx(smallDC, 0, 0, nullptr);
                blitted = StretchBlt(smallDC, 0, 0, ow, oh, full, 0, 0, sw, sh, SRCCOPY) != FALSE;
            }
        }
        SelectObject(full, oldFull);
        SelectObject(smallDC, oldSmall);
    }
    if (excluded)
        SetWindowDisplayAffinity(host, WDA_NONE); // SWAN is visible to screenshots again

    if (blitted) {
        std::vector<uint8_t> jpeg;
        {
            Gdiplus::Bitmap bmp(smallBmp, nullptr);
            if (bmp.GetLastStatus() == Gdiplus::Ok && detail::encodeJpeg(bmp, quality, jpeg)) {
                c.jpeg   = std::move(jpeg);
                c.width  = ow;
                c.height = oh;
            }
        }
    }
    if (smallBmp)
        DeleteObject(smallBmp);
    if (smallDC)
        DeleteDC(smallDC);
    if (fullBmp)
        DeleteObject(fullBmp);
    if (full)
        DeleteDC(full);
    if (screen)
        ReleaseDC(nullptr, screen);

    if (c.jpeg.size() < 4 || c.jpeg[0] != 0xFF || c.jpeg[1] != 0xD8) {
        c.jpeg.clear();
        c.error = blitted ? "JPEG encoding failed" : "screen capture failed";
        return c;
    }
    c.base64 = base64(c.jpeg.data(), c.jpeg.size());
    c.ok     = true;
    return c;
}

// A smallDC solid-colour JPEG (used by the self-test to exercise the multimodal API without a real screenshot).
inline std::vector<uint8_t> solidColorJpeg(uint8_t red, uint8_t green, uint8_t blue, int w = 64, int h = 64) {
    std::vector<uint8_t> out;
    if (!detail::ensureGdiplus())
        return out;
    Gdiplus::Bitmap bmp(w, h, PixelFormat24bppRGB);
    if (bmp.GetLastStatus() != Gdiplus::Ok)
        return out;
    {
        Gdiplus::Graphics gfx(&bmp);
        gfx.Clear(Gdiplus::Color(255, red, green, blue));
    }
    detail::encodeJpeg(bmp, 90, out);
    return out;
}

} // namespace swan::vision
