// ============================================================================
//  SwanLocalEngine.h  -  Project SWAN : offline speech engine + semantic understanding + TTS fallbacks
//
//  * WhisperRuntime : keeps whisper-server.exe resident (model stays in RAM -> sub-second replies),
//                     falls back to whisper-cli.exe automatically. Silero VAD (ggml-silero-*.bin) is
//                     passed to whisper so silence / noise never reaches the decoder.
//  * Audio prep     : DC/rumble high-pass, loudness based auto-gain, soft limiter, 300 ms padding.
//  * Semantic engine: Arabic (Egyptian + MSA) / English concept matching with stemming and ASR-error
//                     tolerant fuzzy matching; never fires a destructive command from a question.
//  * TTS helpers    : gender-strict web fallback + local playback.
//
//  Save this file as UTF-8 with BOM (MSVC).  Header-only, C++17.
// ============================================================================
#pragma once
#include "SwanIntent.h"
#include "miniaudio.h"

#include <windows.h>
#include <winhttp.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "winmm.lib")

namespace swan::local_engine {

// Set by the voice engine from Settings (Male / Female). Never changed by any fallback.
inline std::atomic<bool> g_isMaleVoice{true};
// When true SWAN raises the Windows microphone level (only if it is muted / very low) on its own.
inline std::atomic<bool> g_autoMicLevel{true};

// ----------------------------------------------------------------------------
//  Windows audio helpers
// ----------------------------------------------------------------------------
inline void forceVolume100() {
    HRESULT hr                 = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IMMDeviceEnumerator* pEnum = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&pEnum)) &&
        pEnum) {
        IMMDevice* pDev = nullptr;
        if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDev)) && pDev) {
            IAudioSessionManager2* pMgr = nullptr;
            if (SUCCEEDED(pDev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&pMgr)) &&
                pMgr) {
                IAudioSessionEnumerator* pSess = nullptr;
                if (SUCCEEDED(pMgr->GetSessionEnumerator(&pSess)) && pSess) {
                    int count = 0;
                    pSess->GetCount(&count);
                    const DWORD myPid = GetCurrentProcessId();
                    for (int i = 0; i < count; ++i) {
                        IAudioSessionControl* pCtrl = nullptr;
                        if (SUCCEEDED(pSess->GetSession(i, &pCtrl)) && pCtrl) {
                            IAudioSessionControl2* pCtrl2 = nullptr;
                            if (SUCCEEDED(
                                    pCtrl->QueryInterface(__uuidof(IAudioSessionControl2), (void**)&pCtrl2)) &&
                                pCtrl2) {
                                DWORD pid = 0;
                                pCtrl2->GetProcessId(&pid);
                                if (pid == myPid) {
                                    ISimpleAudioVolume* pVol = nullptr;
                                    if (SUCCEEDED(
                                            pCtrl->QueryInterface(__uuidof(ISimpleAudioVolume), (void**)&pVol)) &&
                                        pVol) {
                                        pVol->SetMute(FALSE, nullptr);
                                        pVol->SetMasterVolume(1.0f, nullptr);
                                        pVol->Release();
                                    }
                                }
                                pCtrl2->Release();
                            }
                            pCtrl->Release();
                        }
                    }
                    pSess->Release();
                }
                pMgr->Release();
            }
            pDev->Release();
        }
        pEnum->Release();
    }
    if (SUCCEEDED(hr))
        CoUninitialize();
}

// Automatic microphone calibration: un-mutes the default capture device and, if its Windows level is
// low, raises it. Many "SWAN doesn't hear me" cases are simply a 20-40 % laptop mic level.
// Returns the level after the call (or -1 if it could not be read).
inline float ensureMicUsable(float minLevel = 0.60f, float setTo = 0.80f) {
    if (!g_autoMicLevel.load())
        return -1.0f;
    float level                = -1.0f;
    HRESULT hr                 = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IMMDeviceEnumerator* pEnum = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&pEnum)) &&
        pEnum) {
        IMMDevice* pDev = nullptr;
        if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eCapture, eConsole, &pDev)) && pDev) {
            IAudioEndpointVolume* pVol = nullptr;
            if (SUCCEEDED(pDev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&pVol)) &&
                pVol) {
                BOOL muted = FALSE;
                if (SUCCEEDED(pVol->GetMute(&muted)) && muted)
                    pVol->SetMute(FALSE, nullptr);
                float cur = 0.0f;
                if (SUCCEEDED(pVol->GetMasterVolumeLevelScalar(&cur))) {
                    level = cur;
                    if (cur < minLevel && SUCCEEDED(pVol->SetMasterVolumeLevelScalar(setTo, nullptr)))
                        level = setTo;
                }
                pVol->Release();
            }
            pDev->Release();
        }
        pEnum->Release();
    }
    if (SUCCEEDED(hr))
        CoUninitialize();
    return level;
}

// ----------------------------------------------------------------------------
//  UTF-8 / Arabic text helpers
// ----------------------------------------------------------------------------
inline std::wstring utf8ToWide(const std::string& s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

inline std::string sanitizeUtf8(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF)
        i = 3;
    while (i < raw.size()) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '\r' || c == '\n' || c == '\t') {
            out.push_back(' ');
            ++i;
        } else if (c >= 0x20 && c <= 0x7E) {
            out.push_back(static_cast<char>(c));
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < raw.size() &&
                   (static_cast<unsigned char>(raw[i + 1]) & 0xC0) == 0x80) {
            out.append(raw, i, 2);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < raw.size() &&
                   (static_cast<unsigned char>(raw[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(raw[i + 2]) & 0xC0) == 0x80) {
            out.append(raw, i, 3);
            i += 3;
        } else {
            ++i;
        }
    }
    std::string collapsed;
    bool prevSp = true;
    for (char ch : out) {
        if (ch == ' ') {
            if (!prevSp)
                collapsed.push_back(' ');
            prevSp = true;
        } else {
            collapsed.push_back(ch);
            prevSp = false;
        }
    }
    while (!collapsed.empty() && collapsed.back() == ' ')
        collapsed.pop_back();
    return collapsed;
}

inline void replaceBytes(std::string& s, const char* from, const char* to) {
    const size_t fLen = std::strlen(from);
    const size_t tLen = std::strlen(to);
    if (!fLen)
        return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, fLen, to);
        pos += tLen;
    }
}

inline std::vector<uint32_t> toCodepoints(const std::string& s) {
    std::vector<uint32_t> cps;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            cps.push_back(c);
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cps.push_back(((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu));
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cps.push_back(((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 2]) & 0x3Fu));
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cps.push_back(((c & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                          ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 3]) & 0x3Fu));
            i += 4;
        } else {
            ++i;
        }
    }
    return cps;
}

// Folds spelling variants so that ASR output, user typing and the synonym tables compare equal.
inline std::string normalizeArabic(std::string s) {
    std::string noDiac;
    noDiac.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0xD9 && i + 1 < s.size()) {
            const unsigned char c2 = static_cast<unsigned char>(s[i + 1]);
            if (c2 >= 0x8B && c2 <= 0x9F) {
                i += 2;
                continue;
            }                               // tashkeel
            if (c2 >= 0xA0 && c2 <= 0xA9) { // Arabic-Indic digits -> ASCII
                noDiac.push_back(static_cast<char>('0' + (c2 - 0xA0)));
                i += 2;
                continue;
            }
        }
        if (c == 0xD8 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80) {
            i += 2;
            continue;
        } // tatweel
        noDiac.push_back(s[i++]);
    }
    s = std::move(noDiac);

    replaceBytes(s, "أ", "ا");
    replaceBytes(s, "إ", "ا");
    replaceBytes(s, "آ", "ا");
    replaceBytes(s, "ٱ", "ا");
    replaceBytes(s, "ء", "ا");
    replaceBytes(s, "ؤ", "ا");
    replaceBytes(s, "ئ", "ا");
    replaceBytes(s, "ة", "ه");
    replaceBytes(s, "ى", "ي");
    replaceBytes(s, "ظ", "ز");
    replaceBytes(s, "ذ", "ز");
    replaceBytes(s, "ث", "س"); // Egyptian pronunciation
    // Persian / Urdu letters Whisper sometimes emits for Arabic speech
    replaceBytes(s, "ک", "ك");
    replaceBytes(s, "ی", "ي");
    replaceBytes(s, "پ", "ب");
    replaceBytes(s, "گ", "ج");
    replaceBytes(s, "ڤ", "ف");
    replaceBytes(s, "چ", "ج");
    replaceBytes(s, "ژ", "ز");
    replaceBytes(s, "،", " ");
    replaceBytes(s, "؟", " ");
    replaceBytes(s, "؛", " ");
    replaceBytes(s, "…", " ");

    for (char& c : s) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        else if (c == '.' || c == ',' || c == '!' || c == '?' || c == '"' || c == '\'' || c == '-' || c == '_' ||
                 c == ':' || c == ';' || c == '(' || c == ')' || c == '[' || c == ']' || c == '/' || c == '\\')
            c = ' ';
    }
    std::string out;
    bool sp = true;
    for (char c : s) {
        if (c == ' ') {
            if (!sp)
                out.push_back(' ');
            sp = true;
        } else {
            out.push_back(c);
            sp = false;
        }
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

inline bool containsArabicScript(const std::string& s) {
    for (unsigned char c : s)
        if (c >= 0xD8 && c <= 0xDB)
            return true;
    return false;
}

// ----------------------------------------------------------------------------
//  Locating whisper.cpp binaries / models (D:\swan\whisper, <exe>\whisper, <exe>\..\whisper)
// ----------------------------------------------------------------------------
inline std::vector<std::filesystem::path> whisperDirs() {
    namespace fs = std::filesystem;
    std::vector<fs::path> d;
    d.push_back(fs::path(L"D:\\swan\\whisper"));
    wchar_t buf[MAX_PATH * 2] = {};
    if (GetModuleFileNameW(nullptr, buf, MAX_PATH * 2)) {
        const fs::path e = fs::path(buf).parent_path();
        d.push_back(e / L"whisper");
        d.push_back(e.parent_path() / L"whisper");
        d.push_back(e.parent_path().parent_path() / L"whisper");
    }
    return d;
}

inline std::wstring findFileInWhisper(const std::vector<std::wstring>& names, uintmax_t minSize = 0,
                                      bool recursive = false) {
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const auto& dir : whisperDirs()) {
        if (!fs::exists(dir, ec))
            continue;
        for (const auto& n : names) {
            for (const fs::path& cand : {dir / n, dir / L"Release" / n, dir / L"bin" / L"Release" / n}) {
                if (fs::is_regular_file(cand, ec) && (minSize == 0 || fs::file_size(cand, ec) >= minSize))
                    return cand.wstring();
            }
        }
        if (recursive) {
            for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (!it->is_regular_file(ec))
                    continue;
                const std::wstring fn = it->path().filename().wstring();
                for (const auto& n : names)
                    if (_wcsicmp(fn.c_str(), n.c_str()) == 0 && (minSize == 0 || it->file_size(ec) >= minSize))
                        return it->path().wstring();
            }
        }
    }
    return {};
}

inline std::wstring findWhisperExe() {
    static std::mutex mu;
    static std::wstring cached;
    std::lock_guard<std::mutex> lk(mu);
    std::error_code ec;
    if (!cached.empty() && std::filesystem::exists(cached, ec))
        return cached;
    cached = findFileInWhisper({L"whisper-cli.exe"}, 0, true);
    if (cached.empty())
        cached = findFileInWhisper({L"main.exe"}, 0, false);
    return cached;
}

inline std::wstring findWhisperServerExe() {
    static std::mutex mu;
    static std::wstring cached;
    std::lock_guard<std::mutex> lk(mu);
    std::error_code ec;
    if (!cached.empty() && std::filesystem::exists(cached, ec))
        return cached;
    cached = findFileInWhisper({L"whisper-server.exe"}, 0, true);
    return cached;
}

// Quantised large-v3-turbo (q5_0, ~547 MB on disk, ~850 MB RAM) first: same architecture and the same
// Egyptian-Arabic accuracy as the full 1.6 GB file, but about a quarter of the RAM and faster on the CPU. The full
// model and smaller ones are only fallbacks.
inline std::wstring findWhisperModel() {
    static std::mutex mu;
    static std::wstring cached;
    std::lock_guard<std::mutex> lk(mu);
    std::error_code ec;
    if (!cached.empty() && std::filesystem::exists(cached, ec))
        return cached;
    for (const wchar_t* n : {L"ggml-large-v3-turbo.bin", L"ggml-large-v3-turbo-q5_0.bin", L"ggml-medium.bin",
                             L"ggml-small.bin", L"ggml-base.bin"}) {
        cached = findFileInWhisper({n}, 50ull * 1000 * 1000, false);
        if (!cached.empty())
            return cached;
    }
    return cached;
}

inline std::wstring findVadModel() {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::wstring r = findFileInWhisper({L"ggml-silero-v5.1.2.bin"}, 100000, false);
    if (!r.empty())
        return r;
    for (const auto& dir : whisperDirs()) {
        if (!fs::exists(dir, ec))
            continue;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const std::wstring fn = it->path().filename().wstring();
            if (fn.rfind(L"ggml-silero", 0) == 0 && it->path().extension() == L".bin")
                return it->path().wstring();
        }
    }
    return {};
}

inline bool hasWhisperEngine() {
    return (!findWhisperServerExe().empty() || !findWhisperExe().empty()) && !findWhisperModel().empty();
}

// ----------------------------------------------------------------------------
//  Audio preparation for Whisper: high-pass, loudness-based auto-gain, soft limiter, padding
// ----------------------------------------------------------------------------
// Returns false when the clip is (almost) digital silence, i.e. the microphone delivered nothing.
inline bool prepareForWhisper(const std::vector<float>& in, std::vector<int16_t>& out) {
    out.clear();
    if (in.size() < 1600)
        return false;
    std::vector<float> x(in.size());
    const float a = 0.973f; // ~70 Hz high-pass @16 kHz: removes DC and desk/keyboard rumble
    float px = 0.0f, py = 0.0f;
    for (size_t i = 0; i < in.size(); ++i) {
        const float v = in[i];
        const float y = v - px + a * py;
        px            = v;
        py            = y;
        x[i]          = y;
    }
    const size_t fr = 320;
    std::vector<float> rms;
    rms.reserve(x.size() / fr + 1);
    for (size_t i = 0; i + fr <= x.size(); i += fr) {
        double s = 0.0;
        for (size_t k = 0; k < fr; ++k)
            s += static_cast<double>(x[i + k]) * x[i + k];
        rms.push_back(static_cast<float>(std::sqrt(s / fr)));
    }
    if (rms.empty())
        return false;
    std::vector<float> sorted = rms;
    size_t k                  = static_cast<size_t>(static_cast<double>(sorted.size()) * 0.90);
    if (k >= sorted.size())
        k = sorted.size() - 1;
    std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(k), sorted.end());
    const float loud = sorted[k]; // loudness of the speech part, robust against clicks
    if (loud < 0.0008f)
        return false;
    const float gain = (std::max)(0.6f, (std::min)(30.0f, 0.10f / loud));

    const size_t pad = 4800; // 300 ms of silence so the first / last syllable is never clipped by the decoder
    out.assign(pad + x.size() + pad, 0);
    for (size_t i = 0; i < x.size(); ++i) {
        float v        = x[i] * gain;
        const float av = std::fabs(v);
        if (av > 0.8f)
            v = std::copysign(0.8f + 0.2f * std::tanh((av - 0.8f) / 0.2f), v); // soft limiter
        out[pad + i] = static_cast<int16_t>((std::max)(-1.0f, (std::min)(1.0f, v)) * 32767.0f);
    }
    return true;
}

inline std::string buildWav16k(const std::vector<int16_t>& s16) {
    const uint32_t dataBytes = static_cast<uint32_t>(s16.size() * sizeof(int16_t));
    const uint32_t riffSize = 36 + dataBytes, fmtLen = 16, sampleRate = 16000, byteRate = 32000;
    const uint16_t pcmFmt = 1, channels = 1, blockAlign = 2, bits = 16;
    std::string w;
    w.reserve(44 + dataBytes);
    auto put = [&](const void* p, size_t n) { w.append(static_cast<const char*>(p), n); };
    put("RIFF", 4);
    put(&riffSize, 4);
    put("WAVE", 4);
    put("fmt ", 4);
    put(&fmtLen, 4);
    put(&pcmFmt, 2);
    put(&channels, 2);
    put(&sampleRate, 4);
    put(&byteRate, 4);
    put(&blockAlign, 2);
    put(&bits, 2);
    put("data", 4);
    put(&dataBytes, 4);
    if (dataBytes)
        put(s16.data(), dataBytes);
    return w;
}

// Whisper "hallucinations" on silence / noise (YouTube-style outro lines, subtitle credits, loops).
inline bool isJunkTranscript(const std::string& t) {
    if (t.empty())
        return true;
    if ((t.front() == '[' && t.back() == ']') || (t.front() == '(' && t.back() == ')') ||
        (t.front() == '*' && t.back() == '*'))
        return true;
    size_t real = 0;
    for (size_t i = 0; i < t.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(t[i]);
        if (c >= 0xD8 && c <= 0xDB) {
            real += 2;
            ++i;
        } else if (std::isalpha(c))
            ++real;
    }
    if (real < 2)
        return true;

    const std::string n      = normalizeArabic(t);
    static const char* bad[] = {"اشترك في القناه",
                                "اشتركوا في القناه",
                                "اشترك بالقناه",
                                "ترجمه نانسي",
                                "نانسي قنقر",
                                "شكرا لمشاهدتكم",
                                "شكرا على المشاهده",
                                "لا تنسوا الاشتراك",
                                "اشتركوا في",
                                "ترجمه",
                                "thanks for watching",
                                "thank you for watching",
                                "please subscribe",
                                "subscribe to",
                                "subtitles by",
                                "amara org",
                                "www ",
                                "http",
                                "like and subscribe",
                                "see you in the next"};
    for (const char* b : bad)
        if (n.find(normalizeArabic(b)) != std::string::npos)
            return true;
    if (n == "you" || n == "bye" || n == "uh" || n == "um" || n == "hmm" || n == "mm" || n == "ah")
        return true;

    // repetition loops ("نعم نعم نعم نعم ...")
    std::map<std::string, int> freq;
    int tokens = 0, run = 1, maxRun = 1;
    std::string cur, last;
    auto flush = [&] {
        if (cur.empty())
            return;
        ++freq[cur];
        ++tokens;
        if (cur == last)
            maxRun = (std::max)(maxRun, ++run);
        else
            run = 1;
        last = cur;
        cur.clear();
    };
    for (char c : n) {
        if (c == ' ')
            flush();
        else
            cur.push_back(c);
    }
    flush();
    if (tokens >= 6) {
        int top = 0;
        for (auto& kv : freq)
            top = (std::max)(top, kv.second);
        if (maxRun >= 5 || top * 10 >= tokens * 6)
            return true;
    }
    return false;
}

// Persian / Urdu / other-script output means Whisper mis-detected the language -> caller re-runs with "ar".
inline bool transcriptScriptSuspicious(const std::string& t) {
    for (uint32_t cp : toCodepoints(t)) {
        if (cp < 0x250)
            continue; // Latin
        if (cp >= 0x2000 && cp <= 0x206F)
            continue; // general punctuation
        if (cp >= 0x0600 && cp <= 0x06FF) {
            switch (cp) {
            case 0x067E:
            case 0x0686:
            case 0x06AF:
            case 0x0698:
            case 0x0679:
            case 0x0688:
            case 0x06BA:
            case 0x06D2:
            case 0x06A9:
            case 0x06CC:
            case 0x06BE:
            case 0x06C1:
            case 0x0691:
                return true;
            default:
                continue;
            }
        }
        if (cp >= 0x0750 && cp <= 0x077F)
            continue;
        if (cp >= 0xFB50 && cp <= 0xFEFF)
            continue;
        return true;
    }
    return false;
}

} // namespace swan::local_engine

namespace swan::local_engine {

// ----------------------------------------------------------------------------
//  Tiny WinHTTP client for the local whisper-server (127.0.0.1, never leaves the machine)
// ----------------------------------------------------------------------------
inline int httpLocal(const wchar_t* method, int port, const std::wstring& path, const std::wstring& extraHeaders,
                     const std::string& body, std::string& response, DWORD timeoutMs) {
    response.clear();
    HINTERNET hS =
        WinHttpOpen(L"SWAN/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hS)
        return 0;
    WinHttpSetTimeouts(hS, 1500, 1500, static_cast<int>(timeoutMs), static_cast<int>(timeoutMs));
    int status   = 0;
    HINTERNET hC = WinHttpConnect(hS, L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0);
    if (hC) {
        HINTERNET hR = WinHttpOpenRequest(hC, method, path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (hR) {
            const BOOL sent =
                WinHttpSendRequest(hR, extraHeaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extraHeaders.c_str(),
                                   extraHeaders.empty() ? 0 : static_cast<DWORD>(-1L),
                                   body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                                   static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);
            if (sent && WinHttpReceiveResponse(hR, nullptr)) {
                DWORD code = 0, sz = sizeof(code);
                WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
                status      = static_cast<int>(code);
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(hR, &avail) && avail > 0) {
                    const size_t old = response.size();
                    response.resize(old + avail);
                    DWORD rd = 0;
                    if (!WinHttpReadData(hR, response.data() + old, avail, &rd)) {
                        response.resize(old);
                        break;
                    }
                    response.resize(old + rd);
                }
            }
            WinHttpCloseHandle(hR);
        }
        WinHttpCloseHandle(hC);
    }
    WinHttpCloseHandle(hS);
    return status;
}

// Extracts the first top-level string value for `key` from a JSON body (handles \n \" \\ \uXXXX + surrogates).
inline std::string jsonGetString(const std::string& body, const char* key) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t p              = body.find(pat);
    if (p == std::string::npos)
        return {};
    p = body.find(':', p + pat.size());
    if (p == std::string::npos)
        return {};
    p = body.find('"', p);
    if (p == std::string::npos)
        return {};
    ++p;
    std::string out;
    auto appendCp = [&](uint32_t cp) {
        if (cp < 0x80)
            out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    auto hex4 = [&](size_t at, uint32_t& v) {
        if (at + 4 > body.size())
            return false;
        v = 0;
        for (size_t i = 0; i < 4; ++i) {
            const char c = body[at + i];
            v <<= 4;
            if (c >= '0' && c <= '9')
                v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                v |= static_cast<uint32_t>(c - 'A' + 10);
            else
                return false;
        }
        return true;
    };
    for (; p < body.size(); ++p) {
        const char c = body[p];
        if (c == '"')
            break;
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (++p >= body.size())
            break;
        switch (body[p]) {
        case 'n':
        case 'r':
        case 't':
            out.push_back(' ');
            break;
        case 'u': {
            uint32_t cp = 0;
            if (!hex4(p + 1, cp))
                break;
            p += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && p + 6 < body.size() && body[p + 1] == '\\' && body[p + 2] == 'u') {
                uint32_t lo = 0;
                if (hex4(p + 3, lo) && lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    p += 6;
                }
            }
            appendCp(cp);
            break;
        }
        default:
            out.push_back(body[p]);
            break;
        }
    }
    return out;
}

struct SttResult {
    bool ok        = false; // engine ran (text may still be empty = no speech)
    bool tooQuiet  = false; // microphone delivered (almost) nothing
    bool cancelled = false;
    std::string text;
    std::string err;
    std::string engine; // "server" | "cli"
    int ms = 0;
};

// Initial prompt: biases Whisper towards Egyptian-dialect command vocabulary (mixed AR/EN so English stays
// English).
inline const char* sttPromptUtf8() {
    return "سوان. افتح كروم. نظم الملفات. رتبها. نضف الجهاز. تراجع. Open Chrome. Organize files. Clean my PC. "
           "Undo.";
}

class WhisperRuntime {
  public:
    static WhisperRuntime& get() {
        static WhisperRuntime w;
        return w;
    }
    WhisperRuntime(const WhisperRuntime&)            = delete;
    WhisperRuntime& operator=(const WhisperRuntime&) = delete;
    ~WhisperRuntime() { shutdown(); }

    enum State : int { Idle = 0, Starting = 1, Ready = 2, Failed = 3 };

    bool serverReady() const { return state_.load() == Ready; }
    bool serverStarting() const { return state_.load() == Starting; }
    std::string status() const {
        std::lock_guard<std::mutex> lk(statusMu_);
        return status_;
    }

    // Starts whisper-server.exe in the background (idempotent, returns immediately).
    void warmup() {
        if (noServer_.load() || quit_.load())
            return;
        unloadReq_ = false; // somebody wants the engine again: cancel any pending "sleep"
        noteActivity();
        const int st = state_.load();
        if (st == Starting || st == Ready)
            return;
        if (st == Failed && GetTickCount64() - lastFail_.load() < 30000)
            return;
        const std::wstring exe = findWhisperServerExe(), model = findWhisperModel();
        if (exe.empty() || model.empty()) {
            noServer_ = true;
            setStatus(model.empty() ? "no Whisper model found"
                                    : "whisper-server.exe not found - using whisper-cli");
            return;
        }
        std::lock_guard<std::mutex> lk(ctlMu_);
        if (state_.load() == Starting || state_.load() == Ready)
            return;
        if (!idleThread_.joinable())
            idleThread_ = std::thread([this] { idleLoop(); });
        if (startThread_.joinable())
            startThread_.join();
        state_ = Starting;
        setStatus("loading speech model...");
        startThread_ = std::thread([this, exe, model] { launchBlocking(exe, model); });
    }

    // ---- Smart Idle Unload ---------------------------------------------------------------------------
    // The resident whisper-server holds the model in RAM. It is closed (0 MB) after kIdleUnloadMs without speech,
    // or as soon as hands-free mode is turned off (requestUnload), and is started again automatically by warmup()
    // / the next transcribe().
    void noteActivity() { lastActivity_ = GetTickCount64(); }
    void requestUnload() { unloadReq_ = true; }

    void restart() {
        killServer();
        state_    = Idle;
        lastFail_ = 0;
        warmup();
    }

    void shutdown() {
        quit_ = true;
        std::thread t, ti;
        {
            std::lock_guard<std::mutex> lk(ctlMu_);
            t  = std::move(startThread_);
            ti = std::move(idleThread_);
        }
        killServer();
        if (t.joinable())
            t.join();
        if (ti.joinable())
            ti.join();
        if (job_) {
            CloseHandle(job_);
            job_ = nullptr;
        }
        quit_  = false;
        state_ = Idle;
    }

    // partial=true: live-subtitle pass (server only, never blocks the final pass).
    SttResult transcribe(const std::vector<float>& pcm, bool partial, const std::atomic<bool>* cancel) {
        SttResult r;
        struct ActivityGuard { // the idle clock restarts when a transcription starts AND when it ends
            WhisperRuntime* w;
            explicit ActivityGuard(WhisperRuntime* p) : w(p) { w->noteActivity(); }
            ~ActivityGuard() { w->noteActivity(); }
        } activityGuard(this);
        if (!partial)
            unloadReq_ = false; // a real utterance is being processed: never put the engine to sleep underneath it
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<int16_t> s16;
        if (!prepareForWhisper(pcm, s16)) {
            r.ok       = true;
            r.tooQuiet = true;
            return r;
        }
        const std::string wav = buildWav16k(s16);
        auto isCancelled      = [&] { return cancel && cancel->load(); };

        if (partial) {
            if (state_.load() != Ready) {
                r.err = "not ready";
                return r;
            }
            std::unique_lock<std::mutex> lk(sttMu_, std::try_to_lock);
            if (!lk.owns_lock()) {
                r.err = "busy";
                return r;
            }
            r = viaServer(wav, "auto", 9000, cancel);
        } else {
            // Final pass: wait (cancellably) for the resident server to finish loading instead of loading a 2nd
            // model copy.
            if (state_.load() == Idle)
                warmup();
            const ULONGLONG waitUntil = GetTickCount64() + 90000;
            while (state_.load() == Starting && !isCancelled() && GetTickCount64() < waitUntil)
                Sleep(40);
            if (isCancelled()) {
                r.cancelled = true;
                return r;
            }

            std::unique_lock<std::mutex> lk(sttMu_, std::defer_lock);
            while (!lk.try_lock()) {
                if (isCancelled()) {
                    r.cancelled = true;
                    return r;
                }
                Sleep(15);
            }
            r = runOnce(wav, "auto", cancel);
            if (r.ok && !r.text.empty() && transcriptScriptSuspicious(r.text)) {
                SttResult r2 = runOnce(wav, "ar", cancel); // language mis-detected -> force Arabic
                if (r2.ok && !r2.text.empty())
                    r = r2;
            }
        }
        if (r.ok && !r.text.empty()) {
            r.text = sanitizeUtf8(r.text);
            if (isJunkTranscript(r.text))
                r.text.clear();
        }
        r.ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        return r;
    }

  private:
    WhisperRuntime() = default;

    void setStatus(const std::string& s) {
        std::lock_guard<std::mutex> lk(statusMu_);
        status_ = s;
    }

    // ---- Smart Idle Unload (private part) ----------------------------------------------------
    static constexpr ULONGLONG kIdleUnloadMs = 120000; // 2 minutes without speech

    void idleLoop() {
        while (!quit_.load()) {
            Sleep(250);
            if (quit_.load())
                break;
            if (state_.load() != Ready) {
                unloadReq_ = false;
                continue;
            }
            const bool idleLong = GetTickCount64() - lastActivity_.load() > kIdleUnloadMs;
            if (unloadReq_.load() || idleLong)
                unloadNow();
        }
    }

    void unloadNow() {
        std::unique_lock<std::mutex> lk(sttMu_, std::try_to_lock);
        if (!lk.owns_lock())
            return; // a transcription is running right now: try again on the next tick
        if (state_.load() != Ready)
            return;
        killServer(); // frees the whole model (~850 MB) immediately
        state_     = Idle;
        unloadReq_ = false;
        setStatus("speech engine asleep (memory released)");
    }

    // ---- whisper-server lifecycle -----------------------------------------------------------
    void ensureJob() {
        if (job_)
            return;
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (!job_)
            return;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE; // server dies with SWAN, never orphaned
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }

    static int threadCount() {
        // 4 threads: sub-second replies without pinning every core (keeps the CPU cool and the laptop fans quiet).
        const unsigned hw = std::thread::hardware_concurrency();
        return static_cast<int>((std::min)(4u, hw ? hw : 4u));
    }

    bool spawnServer(const std::wstring& exe, const std::wstring& model, const std::wstring& vadArgs, int port) {
        ensureJob();
        const std::wstring cmd = L"\"" + exe + L"\" -m \"" + model + L"\" -t " + std::to_wstring(threadCount()) +
                                 L" --host 127.0.0.1 --port " + std::to_wstring(port) + L" -l auto" +
                                 (vadArgs.empty() ? L"" : L" " + vadArgs);
        wchar_t tmp[MAX_PATH]  = {};
        GetTempPathW(MAX_PATH, tmp);
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE hLog =
            CreateFileW((std::wstring(tmp) + L"swan_whisper_server.log").c_str(), GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{};
        si.cb          = sizeof(si);
        si.dwFlags     = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput  = hLog != INVALID_HANDLE_VALUE ? hLog : nullptr;
        si.hStdError   = si.hStdOutput;
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');
        const std::wstring dir = std::filesystem::path(exe).parent_path().wstring();
        const BOOL ok  = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        dir.c_str(), &si, &pi);
        const BOOL ok2 = ok;
        if (hLog != INVALID_HANDLE_VALUE)
            CloseHandle(hLog);
        if (!ok2)
            return false;
        if (job_)
            AssignProcessToJobObject(job_, pi.hProcess);
        CloseHandle(pi.hThread);
        {
            std::lock_guard<std::mutex> lk(procMu_);
            proc_ = pi.hProcess;
        }
        port_ = port;
        return true;
    }

    void killServer() {
        HANDLE h = nullptr;
        {
            std::lock_guard<std::mutex> lk(procMu_);
            h     = proc_;
            proc_ = nullptr;
        }
        if (h) {
            TerminateProcess(h, 0);
            WaitForSingleObject(h, 2000);
            CloseHandle(h);
        }
        if (state_.load() == Ready)
            state_ = Idle;
    }

    bool serverProcessAlive() {
        std::lock_guard<std::mutex> lk(procMu_);
        return proc_ && WaitForSingleObject(proc_, 0) == WAIT_TIMEOUT;
    }

    enum class Wait { Ready, Died, Timeout, Quit };
    Wait waitReady(DWORD timeoutMs) {
        const ULONGLONG until = GetTickCount64() + timeoutMs;
        std::string resp;
        while (GetTickCount64() < until) {
            if (quit_.load())
                return Wait::Quit;
            if (!serverProcessAlive())
                return Wait::Died;
            if (httpLocal(L"GET", port_.load(), L"/", L"", "", resp, 1500) == 200)
                return Wait::Ready;
            Sleep(250);
        }
        return Wait::Timeout;
    }

    void launchBlocking(const std::wstring& exe, const std::wstring& model) {
        const std::wstring vad = findVadModel();
        std::vector<std::wstring> variants;
        if (!vad.empty()) {
            variants.push_back(L"--vad --vad-model \"" + vad + L"\" --vad-threshold 0.35 --vad-speech-pad-ms 200");
            variants.push_back(L"--vad --vad-model \"" + vad + L"\"");
        }
        variants.push_back(L"");
        int portBase = 18178;
        for (size_t v = 0; v < variants.size(); ++v) {
            if (quit_.load())
                break;
            if (!spawnServer(exe, model, variants[v], portBase))
                continue;
            const Wait w = waitReady(120000);
            if (w == Wait::Ready) {
                vadActive_ = !variants[v].empty();
                setStatus(vadActive_ ? "speech engine ready (Silero VAD)" : "speech engine ready");
                noteActivity();
                state_ = Ready;
                return;
            }
            killServer();
            if (w == Wait::Quit)
                break;
            ++portBase; // port may be taken, or the flags were rejected: try the next variant on a new port
        }
        killServer();
        lastFail_ = GetTickCount64();
        setStatus("whisper-server failed - using whisper-cli");
        state_ = Failed;
    }

    // ---- one transcription via server or CLI --------------------------------------------------
    SttResult runOnce(const std::string& wav, const char* lang, const std::atomic<bool>* cancel) {
        if (state_.load() == Ready) {
            if (!serverProcessAlive()) {
                state_ = Idle;
                setStatus("speech server stopped - restarting");
                warmup();
            } else {
                SttResult r = viaServer(wav, lang, 45000, cancel);
                if (r.ok || r.cancelled)
                    return r;
                if (!serverProcessAlive()) {
                    state_ = Idle;
                    warmup();
                }
            }
        }
        return viaCli(wav, lang, cancel);
    }

    SttResult viaServer(const std::string& wav, const char* lang, DWORD timeoutMs,
                        const std::atomic<bool>* cancel) {
        SttResult r;
        r.engine                   = "server";
        const std::string boundary = "----swanBoundary7f3a9c21";
        std::string body;
        auto field = [&](const char* name, const std::string& value) {
            body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name + "\"\r\n\r\n" + value +
                    "\r\n";
        };
        field("response_format", "json");
        field("language", lang);
        field("temperature", "0.0");
        field("prompt", sttPromptUtf8());
        body += "--" + boundary +
                "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"utt.wav\"\r\nContent-Type: "
                "audio/wav\r\n\r\n";
        body += wav;
        body += "\r\n--" + boundary + "--\r\n";

        struct Job {
            std::atomic<bool> done{false};
            int status = 0;
            std::string resp;
        };
        auto job               = std::make_shared<Job>();
        const int port         = port_.load();
        const std::wstring hdr = L"Content-Type: multipart/form-data; boundary=" + utf8ToWide(boundary);
        std::thread([job, port, hdr, body = std::move(body), timeoutMs] {
            job->status = httpLocal(L"POST", port, L"/inference", hdr, body, job->resp, timeoutMs);
            job->done   = true;
        }).detach(); // owns everything it touches: safe to abandon on cancel

        const ULONGLONG until = GetTickCount64() + timeoutMs + 2000;
        while (!job->done.load()) {
            if (cancel && cancel->load()) {
                r.cancelled = true;
                return r;
            }
            if (GetTickCount64() > until) {
                r.err = "speech server timeout";
                return r;
            }
            Sleep(15);
        }
        if (job->status != 200) {
            r.err = "speech server HTTP " + std::to_string(job->status);
            return r;
        }
        r.ok   = true;
        r.text = job->resp.empty() || job->resp[0] != '{' ? job->resp : jsonGetString(job->resp, "text");
        return r;
    }

    SttResult viaCli(const std::string& wav, const char* lang, const std::atomic<bool>* cancel) {
        SttResult r;
        r.engine               = "cli";
        const std::wstring exe = findWhisperExe(), model = findWhisperModel();
        if (exe.empty() || model.empty()) {
            r.err = "whisper engine not found";
            return r;
        }
        namespace fs          = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        std::error_code ec;
        const fs::path dir = fs::path(tmp) / L"swan_stt";
        fs::create_directories(dir, ec);
        const std::wstring id  = std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(GetCurrentThreadId());
        const fs::path wavPath = dir / (L"utt_" + id + L".wav");
        const fs::path outBase = dir / (L"out_" + id);
        const fs::path outTxt  = dir / (L"out_" + id + L".txt");
        {
            std::ofstream f(wavPath, std::ios::binary);
            if (!f) {
                r.err = "cannot write temp wav";
                return r;
            }
            f.write(wav.data(), static_cast<std::streamsize>(wav.size()));
        }
        const std::wstring vad = findVadModel();
        const bool tryVad      = !vad.empty() && !cliVadBroken_.load();
        for (int attempt = 0; attempt < (tryVad ? 2 : 1); ++attempt) {
            const bool useVad = tryVad && attempt == 0;
            std::wstring cmd  = L"\"" + exe + L"\" -m \"" + model + L"\" -f \"" + wavPath.wstring() +
                                L"\" -otxt -of \"" + outBase.wstring() + L"\" -nt -np -t " +
                                std::to_wstring(threadCount()) + L" -bs 1 -bo 1 -l " + utf8ToWide(lang) +
                                L" --prompt \"" + utf8ToWide(sttPromptUtf8()) + L"\"";
            if (useVad)
                cmd += L" --vad --vad-model \"" + vad + L"\" --vad-threshold 0.35 --vad-speech-pad-ms 200";
            fs::remove(outTxt, ec);

            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
            HANDLE hNul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                      OPEN_EXISTING, 0, nullptr);
            STARTUPINFOW si{};
            si.cb          = sizeof(si);
            si.dwFlags     = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
            si.wShowWindow = SW_HIDE;
            si.hStdOutput  = hNul != INVALID_HANDLE_VALUE ? hNul : nullptr;
            si.hStdError   = si.hStdOutput;
            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> buf(cmd.begin(), cmd.end());
            buf.push_back(L'\0');
            const std::wstring wd = fs::path(exe).parent_path().wstring();
            const BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                           wd.c_str(), &si, &pi);
            if (hNul != INVALID_HANDLE_VALUE)
                CloseHandle(hNul);
            if (!ok) {
                r.err = "cannot start whisper-cli";
                break;
            }

            const ULONGLONG until = GetTickCount64() + 90000;
            bool timedOut         = false;
            while (WaitForSingleObject(pi.hProcess, 40) == WAIT_TIMEOUT) {
                if (cancel && cancel->load()) {
                    TerminateProcess(pi.hProcess, 1);
                    r.cancelled = true;
                    break;
                }
                if (GetTickCount64() > until) {
                    TerminateProcess(pi.hProcess, 1);
                    timedOut = true;
                    break;
                } // never leave orphans behind
            }
            DWORD rc = 1;
            GetExitCodeProcess(pi.hProcess, &rc);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            if (r.cancelled)
                break;
            if (timedOut) {
                r.err = "whisper-cli timeout";
                break;
            }
            if (rc != 0 && useVad) {
                cliVadBroken_ = true;
                continue;
            } // this build rejects the VAD flags -> retry without
            if (rc != 0) {
                r.err = "whisper-cli exit code " + std::to_string(rc);
                break;
            }
            std::string raw;
            std::ifstream tf(outTxt, std::ios::binary);
            if (tf)
                raw.assign((std::istreambuf_iterator<char>(tf)), std::istreambuf_iterator<char>());
            r.ok   = true;
            r.text = raw;
            break;
        }
        fs::remove(wavPath, ec);
        fs::remove(outTxt, ec);
        return r;
    }

    std::atomic<int> state_{Idle}, port_{18178};
    std::atomic<bool> noServer_{false}, quit_{false}, vadActive_{false}, cliVadBroken_{false};
    std::atomic<ULONGLONG> lastFail_{0}, lastActivity_{0};
    std::atomic<bool> unloadReq_{false};
    mutable std::mutex ctlMu_, procMu_, statusMu_, sttMu_;
    std::thread startThread_, idleThread_;
    HANDLE proc_ = nullptr;
    HANDLE job_  = nullptr;
    std::string status_;
};

// Backwards-compatible entry point (used to be called by SwanVoice.h).
inline std::string transcribeLocalWhisperFloat(const std::vector<float>& pcm) {
    const SttResult r = WhisperRuntime::get().transcribe(pcm, false, nullptr);
    return r.ok ? r.text : std::string();
}

} // namespace swan::local_engine

namespace swan::local_engine {

// ============================================================================
//  Semantic Concept & Stemming Engine
//
//  1. normalizeArabic()           folds spelling / dialect variants (hamza, ta-marbuta, ظ/ذ/ث -> ز/ز/س ...).
//  2. candidateStems()            strips Egyptian & MSA clitics: prefixes (ال، وال، بال، لل، ب، هـ، حـ، ت، ي ...)
//  and
//                                 suffixes (لي، لك، لنا، ها، هم، وا، ات، ين ...) so "رتبلي"، "هترتب"، "الملفات" ->
//                                 رتب / ملف. English: ing / ed / es / s / ly / er.
//  3. weightedSim()               ASR-error tolerant similarity (ت/ط/د/ض ، س/ص/ز ، ك/ق/غ/خ ، ح/ه ، ا/ع are cheap
//                                 substitutions; dropped weak letters ا و ي ه are cheap deletions).
//  4. analyzeUtterance()          scores concept clusters (verbs / objects / targets) into intents. Questions,
//  negations and
//                                 bare nouns can never trigger a destructive command (clean / organize / undo).
// ============================================================================
namespace sem {

struct Tok {
    std::vector<uint32_t> raw;
    std::vector<std::vector<uint32_t>> stems; // always contains raw
    bool latin = false;
};

inline const std::vector<std::vector<uint32_t>>& prefixes() {
    static const std::vector<std::vector<uint32_t>> p = [] {
        std::vector<std::vector<uint32_t>> v;
        for (const char* s :
             {"وال", "بال", "كال", "فال", "لل", "ال", "هت", "هي", "هن", "ها", "بت", "بي", "بن", "حت", "حي",
              "حن",  "مت",  "و",   "ف",   "ب",  "ل",  "ك",  "ع",  "ه",  "ح",  "ت",  "ي",  "ن",  "ا",  "م"})
            v.push_back(toCodepoints(normalizeArabic(s)));
        return v;
    }();
    return p;
}
inline const std::vector<std::vector<uint32_t>>& suffixes() {
    static const std::vector<std::vector<uint32_t>> p = [] {
        std::vector<std::vector<uint32_t>> v;
        for (const char* s : {"كم", "لنا", "لهم", "لها", "له", "لك", "لي", "ني", "نا", "ها",
                              "هم", "هن",  "ون",  "ين",  "ات", "ان", "وا", "ي",  "ه",  "ك"})
            v.push_back(toCodepoints(normalizeArabic(s)));
        return v;
    }();
    return p;
}

inline bool startsWith(const std::vector<uint32_t>& w, const std::vector<uint32_t>& p) {
    return w.size() >= p.size() && std::equal(p.begin(), p.end(), w.begin());
}
inline bool endsWith(const std::vector<uint32_t>& w, const std::vector<uint32_t>& p) {
    return w.size() >= p.size() && std::equal(p.begin(), p.end(), w.end() - static_cast<std::ptrdiff_t>(p.size()));
}
inline void addStem(std::vector<std::vector<uint32_t>>& v, std::vector<uint32_t> s, size_t minLen) {
    if (s.size() < minLen)
        return;
    if (std::find(v.begin(), v.end(), s) == v.end())
        v.push_back(std::move(s));
}

inline Tok makeTok(const std::string& normWord) {
    Tok t;
    t.raw   = toCodepoints(normWord);
    t.latin = true;
    for (uint32_t c : t.raw)
        if (c >= 0x80)
            t.latin = false;
    t.stems.push_back(t.raw);
    if (t.latin) {
        const std::string& w = normWord;
        auto strip           = [&](const char* suf) {
            const size_t n = std::strlen(suf);
            if (w.size() > n + 2 && w.compare(w.size() - n, n, suf) == 0) {
                std::string base = w.substr(0, w.size() - n);
                addStem(t.stems, toCodepoints(base), 3);
                addStem(t.stems, toCodepoints(base + "e"), 3);
                if (base.size() > 3 && base[base.size() - 1] == base[base.size() - 2])
                    addStem(t.stems, toCodepoints(base.substr(0, base.size() - 1)), 3);
            }
        };
        for (const char* s : {"ing", "ed", "es", "s", "ly", "er"})
            strip(s);
        if (w.size() > 4 && w.back() == 'e')
            addStem(t.stems, toCodepoints(w.substr(0, w.size() - 1)), 3);
        return t;
    }
    // Arabic: one optional prefix x one optional suffix (derived stems keep >= 3 letters)
    std::vector<std::vector<uint32_t>> afterPre;
    afterPre.push_back(t.raw);
    for (const auto& p : prefixes())
        if (startsWith(t.raw, p) && t.raw.size() >= p.size() + 3)
            afterPre.emplace_back(t.raw.begin() + static_cast<std::ptrdiff_t>(p.size()), t.raw.end());
    for (const auto& base : afterPre) {
        addStem(t.stems, base, 3);
        for (const auto& s : suffixes())
            if (endsWith(base, s) && base.size() >= s.size() + 3)
                addStem(t.stems,
                        std::vector<uint32_t>(base.begin(), base.end() - static_cast<std::ptrdiff_t>(s.size())),
                        3);
    }
    return t;
}

inline bool confusable(uint32_t a, uint32_t b) {
    static const std::vector<std::vector<uint32_t>> groups = [] {
        std::vector<std::vector<uint32_t>> g;
        for (const char* s : {"تطدض", "سصز", "كقغخ", "حهخ", "اع", "عه"})
            g.push_back(toCodepoints(normalizeArabic(s)));
        return g;
    }();
    for (const auto& g : groups)
        if (std::find(g.begin(), g.end(), a) != g.end() && std::find(g.begin(), g.end(), b) != g.end())
            return true;
    return false;
}

inline double weightedSim(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, bool latin) {
    const size_t n = a.size(), m = b.size();
    if (!n || !m)
        return 0.0;
    auto weak = [&](uint32_t c) { return !latin && (c == 0x0627 || c == 0x0648 || c == 0x064A || c == 0x0647); };
    std::vector<double> prev(m + 1), cur(m + 1);
    prev[0] = 0.0;
    for (size_t j = 1; j <= m; ++j)
        prev[j] = prev[j - 1] + (weak(b[j - 1]) ? 0.6 : 1.0);
    for (size_t i = 1; i <= n; ++i) {
        cur[0] = prev[0] + (weak(a[i - 1]) ? 0.6 : 1.0);
        for (size_t j = 1; j <= m; ++j) {
            const double sub = a[i - 1] == b[j - 1] ? 0.0 : (!latin && confusable(a[i - 1], b[j - 1]) ? 0.4 : 1.0);
            cur[j] = (std::min)({prev[j] + (weak(a[i - 1]) ? 0.6 : 1.0), cur[j - 1] + (weak(b[j - 1]) ? 0.6 : 1.0),
                                 prev[j - 1] + sub});
        }
        std::swap(prev, cur);
    }
    return 1.0 - prev[m] / static_cast<double>((std::max)(n, m));
}

// token vs one lexicon entry: 1.0 exact, 0.97 same stem, <= 0.9 fuzzy, 0 otherwise
inline double matchTok(const Tok& t, const Tok& e) {
    if (t.raw == e.raw)
        return 1.0;
    for (const auto& s : t.stems)
        if (s.size() >= 3 && std::find(e.stems.begin(), e.stems.end(), s) != e.stems.end())
            return 0.97;
    if (t.latin != e.latin)
        return 0.0;
    const size_t minLen = t.latin ? 5 : 4;
    const double thr    = t.latin ? 0.80 : 0.78;
    double best         = 0.0;
    for (const auto& a : t.stems) {
        if (a.size() < minLen)
            continue;
        for (const auto& b : e.stems) {
            if (b.size() < minLen)
                continue;
            if ((std::max)(a.size(), b.size()) - (std::min)(a.size(), b.size()) > 2)
                continue;
            const double s = weightedSim(a, b, t.latin);
            if (s >= thr)
                best = (std::max)(best, s * 0.9);
        }
    }
    return best;
}

struct Lex {
    std::vector<Tok> words;
};

inline Lex makeLex(std::initializer_list<const char*> ws) {
    Lex l;
    for (const char* w : ws) {
        const std::string n = normalizeArabic(w);
        if (!n.empty() && n.find(' ') == std::string::npos)
            l.words.push_back(makeTok(n));
    }
    return l;
}

inline std::vector<Tok> tokenize(const std::string& norm) {
    std::vector<Tok> out;
    std::string cur;
    auto flush = [&] {
        if (cur.empty())
            return;
        Tok t = makeTok(cur);
        if (t.raw.size() >= 2 || (t.raw.size() == 1 && t.latin))
            out.push_back(std::move(t));
        cur.clear();
    };
    for (char c : norm) {
        if (c == ' ')
            flush();
        else
            cur.push_back(c);
    }
    flush();
    return out;
}

// best score of any token against the cluster; pos = index of that token
inline double scoreLex(const std::vector<Tok>& toks, const Lex& lex, int* pos = nullptr) {
    double best = 0.0;
    int bp      = -1;
    for (size_t i = 0; i < toks.size(); ++i)
        for (const auto& e : lex.words) {
            const double s = matchTok(toks[i], e);
            if (s > best) {
                best = s;
                bp   = static_cast<int>(i);
            }
        }
    if (pos)
        *pos = bp;
    return best >= 0.78 ? best : 0.0;
}

struct Lexicon {
    Lex orgStrong =
        makeLex({"رتب",      "رتبها", "رتبهم",   "رتبه",     "نظم",       "نظمها",      "نظمهم",   "نظمه",
                 "وضب",      "ظبطها", "صنف",     "اورجنايز", "ترتيب",     "تنظيم",      "تصنيف",   "organize",
                 "organise", "sort",  "arrange", "tidy",     "declutter", "categorize", "classify"});
    Lex orgWeak   = makeLex({"لم", "لملم", "لمل", "order", "جمع", "وزع", "نقل", "انقل", "نزل", "حط", "فرز", "ظبط",
                             "نسق", "سستم", "move", "group", "gather", "collect"});
    Lex files     = makeLex({"ملف",     "ملفات",  "فولدر", "فولدرات", "مجلد",    "مجلدات", "كركبه", "دنيا",
                             "حاجات",   "حاجه",   "اغراض", "مبعثر",   "ملخبط",   "بعثره",  "خربطه", "فوضي",
                             "كل",      "كله",    "الكل",  "وبس",     "بس",      "عادي",   "files", "file",
                             "folders", "folder", "stuff", "things",  "clutter", "mess",   "messy", "everything"});
    Lex desktop   = makeLex({"ديسكتوب", "ديسك", "سطح", "desktop"});
    Lex downloads = makeLex(
        {"داونلود", "داونلودز", "داونلودس", "دونلود", "دونلودز", "تنزيلات", "تحميلات", "downloads", "download"});
    Lex documents =
        makeLex({"مستندات", "مستند", "دوكيومنت", "دوكيومنتس", "دوكمنت", "اوراق", "documents", "document", "docs"});
    Lex pictures =
        makeLex({"صور", "صوره", "بيكتشرز", "بيكتشر", "بكتشر", "pictures", "photos", "images", "pics", "picture"});
    Lex music       = makeLex({"موسيقي", "اغاني", "ميوزك", "music", "songs"});
    Lex videos      = makeLex({"فيديو", "فيديوهات", "افلام", "videos", "video", "movies"});
    Lex cleanStrong = makeLex(
        {"نضف", "نظف", "تنضيف", "تنظيف", "كلين", "nadaf", "nazzaf", "clean", "cleanup", "cleaning", "cleanse"});
    Lex cleanWeak = makeLex({"امسح", "مسح", "فضي", "فضل", "روق", "شيل", "احذف", "حذف", "فرغ", "delete", "remove",
                             "wipe", "purge", "clear", "empty", "free"});
    Lex junk =
        makeLex({"جهاز",   "لاب",       "لابتوب", "كمبيوتر", "حاسوب", "pc",      "computer", "laptop",  "machine",
                 "system", "زباله",     "زبالات", "مهملات",  "مؤقتة", "مؤقتات",  "كاش",      "تيمب",    "تمب",
                 "temp",   "temporary", "cache",  "junk",    "trash", "garbage", "recycle",  "ريسايكل", "سله"});
    Lex space      = makeLex({"مساحه", "سعه", "space", "storage", "تخزين"});
    Lex undoStrong = makeLex({"تراجع", "اندو", "undo", "revert", "rollback"});
    Lex undoWeak   = makeLex({"رجع", "ارجع", "الغي", "عكس", "restore"});
    Lex undoCtx = makeLex({"اخر", "الاخيره", "اللي", "عملته", "عملت", "السابق", "previous", "last", "that", "them",
                           "it", "everything", "كل", "كله", "حاجه", "ملفات"});
    Lex status =
        makeLex({"حاله",    "اداء",    "رام",       "رامات",  "رم",          "رامز",   "معالج", "بروسيسور",
                 "استهلاك", "مواصفات", "امكانيات",  "status", "performance", "usage",  "specs", "cpu",
                 "ram",     "memory",  "processor", "health", "بطاريه",      "battery"});
    Lex drives = makeLex({"درايف",  "درايفات", "درايفز", "قرص",       "اقراص",  "هارد",   "هاردات",
                          "بارتشن", "تخزين",   "مساحه",  "سعه",       "drive",  "drives", "disk",
                          "disks",  "storage", "space",  "partition", "volume", "hdd",    "ssd"});
    Lex scan   = makeLex({"افحص", "فحص", "سكان", "اسكان", "فهرس", "فهرسه", "scan", "index", "reindex", "rescan"});
    Lex openV  = makeLex({"افتح", "فتح", "شغل", "هات", "وريني", "ورني", "اعرض", "عرض", "روح", "open", "launch",
                          "start", "show", "run", "bring"});
    Lex closeV = makeLex(
        {"اقفل", "قفل", "اغلق", "سكر", "انهي", "اطفي", "اقتل", "close", "kill", "exit", "quit", "terminate"});
    Lex chrome   = makeLex({"كروم", "جوجل", "متصفح", "كرووم", "chrome", "crome", "browser", "google", "chromium"});
    Lex vscode   = makeLex({"فيجوال", "فيجول", "vscode", "كود", "visual", "code"});
    Lex calc     = makeLex({"حاسبه", "كالكيوليتر", "كالك", "كالكوليتر", "calculator", "calc"});
    Lex notepad  = makeLex({"نوتباد", "نوت", "مفكره", "notepad"});
    Lex stopW    = makeLex({"اسكت", "كفايه", "اصمت", "اصمتي", "كفي", "silence", "quiet", "enough", "shush"});
    Lex stopVerb = makeLex({"وقف", "وقفي", "ابطل", "بطل", "stop", "mute", "pause", "disable", "off"});
    Lex listen   = makeLex({"سماع", "استماع", "اسمع", "بتسمع", "ميكروفون", "مايك", "ميك", "listening", "listen",
                            "mic", "microphone", "hearing"});
    Lex qw       = makeLex({"كام", "ايه", "ازاي", "ليه",  "امتي", "هل",   "فين",   "كم",    "ماذا",  "لماذا",
                            "كيف", "مين", "how",  "what", "why",  "when", "where", "which", "whats", "قد"});
    Lex request  = makeLex({"سمحت", "فضلك", "please", "عايز", "عاوز", "عايزه", "اريد", "محتاج", "نفسي"});
    Lex filler =
        makeLex({"ممكن", "تقدر", "هتقدر", "لو",  "سمحت", "فضلك", "please", "can", "could", "would", "يا",
                 "سوان", "swan", "hey",   "ok",  "okay", "طيب",  "بقي",    "يلا", "عايز",  "عاوز",  "اريد",
                 "the",  "my",   "me",    "for", "to",   "a",    "ل",      "لي",  "انت",   "you"});
    Lex neg = makeLex({"لا", "لن", "مش", "مو", "dont", "don", "not", "never", "no", "بدون"});
};
inline const Lexicon& lexicon() {
    static const Lexicon l;
    return l;
}

} // namespace sem

struct SemanticResult {
    bool hasOpenVerb        = false;
    bool negatedDestructive = false; // "don't clean" / "متنضفش": the user explicitly said NOT to do it
    std::string intent;  // organize | clean | undo | status | drives | scan | open_app | close_app | open_folder |
                         // open_drive | stop_listening
    std::string command; // canonical English command understood by intent::parse()
    double confidence = 0.0;
};

inline SemanticResult analyzeUtterance(const std::string& raw) {
    using namespace sem;
    SemanticResult res;
    const auto toks = tokenize(normalizeArabic(raw));
    if (toks.empty())
        return res;
    const Lexicon& L = lexicon();

    struct Hit {
        double s;
        int pos;
    };
    auto hit = [&](const Lex& l) {
        int p          = -1;
        const double s = scoreLex(toks, l, &p);
        return Hit{s, p};
    };
    // number of "content" tokens (politeness / filler words do not count)
    int core = 0;
    for (const auto& t : toks) {
        std::vector<Tok> one{t};
        if (scoreLex(one, L.filler) < 0.97)
            ++core;
    }

    const Hit orgS = hit(L.orgStrong), orgW = hit(L.orgWeak), files = hit(L.files);
    const Hit tDesk = hit(L.desktop), tDown = hit(L.downloads), tDocs = hit(L.documents), tPics = hit(L.pictures),
              tMus = hit(L.music), tVid = hit(L.videos);
    const Hit clS = hit(L.cleanStrong), clW = hit(L.cleanWeak), junk = hit(L.junk), space = hit(L.space);
    const Hit unS = hit(L.undoStrong), unW = hit(L.undoWeak), unC = hit(L.undoCtx);
    const Hit stat = hit(L.status), drv = hit(L.drives), scn = hit(L.scan);
    const Hit opn = hit(L.openV), cls = hit(L.closeV);
    const Hit chrome = hit(L.chrome), vsc = hit(L.vscode), calc = hit(L.calc), note = hit(L.notepad);
    const Hit stopW = hit(L.stopW), stopV = hit(L.stopVerb), lis = hit(L.listen);
    const Hit qw = hit(L.qw), req = hit(L.request);

    res.hasOpenVerb       = opn.s > 0.0;
    const bool isQuestion = qw.s > 0.0 && req.s == 0.0;
    const bool anyTarget  = tDesk.s > 0 || tDown.s > 0 || tDocs.s > 0 || tPics.s > 0 || tMus.s > 0 || tVid.s > 0;

    auto negated          = [&](int verbPos) {
        if (verbPos < 0)
            return false;
        for (int k = (std::max)(0, verbPos - 2); k < verbPos; ++k) {
            std::vector<Tok> one{toks[static_cast<size_t>(k)]};
            if (scoreLex(one, L.neg) >= 0.97)
                return true;
        }
        const auto& v = toks[static_cast<size_t>(verbPos)].raw; // "متنضفش" / "ماترتبش"
        return v.size() >= 5 && v.back() == 0x0634 && v[0] == 0x0645;
    };

    struct Cand {
        std::string intent, cmd;
        double score;
        int pos;
    };
    std::vector<Cand> c;
    auto add = [&](const char* intent, const std::string& cmd, double score, int pos) {
        c.push_back({intent, cmd, score, pos < 0 ? 0 : pos});
    };

    // ---- organize --------------------------------------------------------------------------
    {
        const bool strong = orgS.s > 0.0;
        const bool weak   = orgW.s > 0.0;
        if ((strong || weak) && !isQuestion && !negated(strong ? orgS.pos : orgW.pos)) {
            const bool objOk   = files.s > 0.0 || anyTarget;
            std::string folder = "all";
            double best        = 0.0;
            auto pick          = [&](const Hit& h, const char* name) {
                if (h.s > best) {
                    best   = h.s;
                    folder = name;
                }
            };
            pick(tDesk, "desktop");
            pick(tDown, "downloads");
            pick(tDocs, "documents");
            pick(tPics, "pictures");
            pick(tMus, "music");
            pick(tVid, "videos");
            const std::string cmd = "organize " + folder;
            if (strong && (objOk || (core >= 2 && !toks[static_cast<size_t>(orgS.pos)].latin)))
                add("organize", cmd, 0.82 + 0.18 * orgS.s * (objOk ? 1.0 : 0.9), orgS.pos);
            else if (weak && objOk)
                add("organize", cmd, 0.78 + 0.2 * orgW.s * (files.s > 0 || anyTarget ? 1.0 : 0.0), orgW.pos);
        }
    }
    // ---- clean -----------------------------------------------------------------------------
    {
        const bool junkObj = junk.s > 0.0 || space.s > 0.0;
        if (!isQuestion) {
            if (clS.s > 0.0 && !negated(clS.pos) && (junkObj || files.s > 0.0 || core >= 2))
                add("clean", "clean now", 0.82 + 0.18 * clS.s, clS.pos);
            else if (clW.s > 0.0 && !negated(clW.pos) && junkObj)
                add("clean", "clean now", 0.80 + 0.2 * clW.s, clW.pos);
        }
    }
    // ---- undo ------------------------------------------------------------------------------
    if (!isQuestion) {
        if (unS.s > 0.0 && !negated(unS.pos))
            add("undo", "undo", 0.85 + 0.15 * unS.s, unS.pos);
        else if (unW.s > 0.0 && !negated(unW.pos) && (unC.s > 0.0 || core <= 1))
            add("undo", "undo", 0.80 + 0.2 * unW.s, unW.pos);
    }
    // ---- status / drives ----------------------------------------------------------------------
    const bool openDriveForm = opn.s > 0.0 && drv.s > 0.0 && space.s == 0.0;
    if (stat.s > 0.0 && !(opn.s > 0.0 && anyTarget))
        add("status", "pc status", (isQuestion ? 0.95 : 0.84) + 0.05 * stat.s, stat.pos);
    if (drv.s > 0.0 && !openDriveForm)
        add("drives", "list drives", (isQuestion ? 0.95 : 0.83) + 0.05 * drv.s, drv.pos);
    // ---- scan ------------------------------------------------------------------------------
    if (scn.s > 0.0 && !isQuestion && (junk.s > 0 || files.s > 0 || drv.s > 0 || core <= 2))
        add("scan", "scan my pc", 0.80 + 0.2 * scn.s, scn.pos);
    // ---- apps / folders / drives -------------------------------------------------------------------
    {
        auto appCmd = [&](const Hit& app, const char* name, bool needVerb) {
            if (app.s <= 0.0)
                return;
            if (cls.s > 0.0 && cls.s >= opn.s)
                add("close_app", std::string("close ") + name, 0.86 + 0.1 * app.s, cls.pos);
            else if (opn.s > 0.0 ||
                     (!needVerb && core <= 2 && clW.s == 0.0 && clS.s == 0.0 && orgS.s == 0.0 && unS.s == 0.0))
                add("open_app", std::string("open ") + name, 0.84 + 0.1 * app.s, opn.pos >= 0 ? opn.pos : app.pos);
        };
        appCmd(chrome, "chrome", false);
        appCmd(vsc, "vscode", true);
        appCmd(calc, "calculator", false);
        appCmd(note, "notepad", false);
        if (opn.s > 0.0 && anyTarget && files.s == 0.0 && orgS.s == 0.0 && drv.s == 0.0) {
            const char* name = "downloads";
            double best      = 0.0;
            auto pick        = [&](const Hit& h, const char* n) {
                if (h.s > best) {
                    best = h.s;
                    name = n;
                }
            };
            pick(tDesk, "desktop");
            pick(tDown, "downloads");
            pick(tDocs, "documents");
            pick(tPics, "pictures");
            pick(tMus, "music");
            pick(tVid, "videos");
            add("open_folder", std::string("open ") + name, 0.86 + 0.1 * best, opn.pos);
        }
        if (openDriveForm) {
            static const std::vector<std::pair<std::string, char>> letters = {
                {"سي", 'C'}, {"c", 'C'}, {"دي", 'D'}, {"d", 'D'}, {"اي", 'E'},  {"e", 'E'},
                {"اف", 'F'}, {"f", 'F'}, {"جي", 'G'}, {"g", 'G'}, {"اتش", 'H'}, {"h", 'H'}};
            for (const auto& t : toks) {
                for (const auto& lt : letters) {
                    if (t.raw == toCodepoints(normalizeArabic(lt.first))) {
                        add("open_drive", std::string("open ") + lt.second + " drive", 0.9, opn.pos);
                        goto drive_done;
                    }
                }
            }
        drive_done:;
        }
    }
    // ---- stop listening (short utterances only) ------------------------------------------------------
    if (core <= 3 && junk.s == 0.0 &&
        ((stopW.s > 0.0 && core <= 2) || (lis.s > 0.0 && (stopV.s > 0.0 || cls.s > 0.0))))
        add("stop_listening", "stop listening", 0.9, (std::max)(stopW.pos, lis.pos));

    // ---- explicit negation of a destructive verb (so the main parser can never execute it) ---------------
    {
        auto cpsToUtf8 = [](const std::vector<uint32_t>& v) {
            std::string o;
            for (uint32_t cp : v) {
                if (cp < 0x80)
                    o.push_back(static_cast<char>(cp));
                else if (cp < 0x800) {
                    o.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    o.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
            }
            return o;
        };
        auto destructive = [&](const std::vector<Tok>& one) {
            return scoreLex(one, L.orgStrong) > 0 || scoreLex(one, L.orgWeak) > 0 ||
                   scoreLex(one, L.cleanStrong) > 0 || scoreLex(one, L.cleanWeak) > 0 ||
                   scoreLex(one, L.undoStrong) > 0 || scoreLex(one, L.undoWeak) > 0;
        };
        for (size_t i = 0; i < toks.size() && !res.negatedDestructive; ++i) {
            const auto& r = toks[i].raw;
            if (r.size() >= 5 && r.back() == 0x0634) { // Egyptian circumfix: ما + verb + ش
                std::vector<uint32_t> base(r.begin(), r.end() - 1);
                if (base.size() >= 2 && base[0] == 0x0645 && base[1] == 0x0627)
                    base.erase(base.begin(), base.begin() + 2);
                else if (base[0] == 0x0645)
                    base.erase(base.begin());
                std::vector<Tok> one{makeTok(cpsToUtf8(base))};
                if (destructive(one))
                    res.negatedDestructive = true;
            }
        }
        // negated verbs are dropped from the candidate list above; detect them directly here
        const Hit all[] = {orgS, orgW, clS, clW, unS, unW};
        for (const Hit& h : all)
            if (h.s > 0.0 && negated(h.pos))
                res.negatedDestructive = true;
    }
    if (c.empty())
        return res;
    std::stable_sort(c.begin(), c.end(), [](const Cand& a, const Cand& b) {
        if (std::fabs(a.score - b.score) > 0.06)
            return a.score > b.score;
        return a.pos < b.pos; // near tie: the verb the user said first wins
    });
    res.hasOpenVerb = opn.s > 0.0;
    res.intent      = c[0].intent;
    res.command     = c[0].cmd;
    res.confidence  = (std::min)(1.0, c[0].score);
    return res;
}

// Pre-processor used by SwanAgent: turns colloquial / mis-heard phrasing into a canonical command, or returns the
// input unchanged when it is not confident (the regular parser and Gemini then handle it).
inline std::string mapColloquialCommand(const std::string& rawInput) {
    if (rawInput.empty())
        return rawInput;
    const intent::ParsedIntent pi = intent::parse(rawInput);
    const SemanticResult s        = analyzeUtterance(rawInput);
    if (s.negatedDestructive)
        return "no action"; // "don't clean my pc": never run it, whatever the parser thinks
    // The main parser is authoritative when it is sure - except when it mistook an "organize / clean / undo"
    // sentence for a plain "open folder" request (e.g. "حط الصور في فولدر") and the user never said an open-verb.
    const bool parserSure  = pi.kind != intent::Kind::None && pi.confidence >= 0.95f;
    const bool openMisread = pi.kind == intent::Kind::OpenTarget && !s.hasOpenVerb &&
                             (s.intent == "organize" || s.intent == "clean" || s.intent == "undo") &&
                             s.confidence >= 0.9;
    if (parserSure && !openMisread)
        return rawInput;
    if (!s.command.empty() && s.confidence >= 0.80)
        return s.command;
    return rawInput;
}

inline double conceptScore(const std::string& input, std::initializer_list<const char*> words) {
    const auto toks = sem::tokenize(normalizeArabic(input));
    return sem::scoreLex(toks, sem::makeLex(words));
}

inline void localizeActionReply(const std::string& originalInput, std::string& reply) {
    if (!containsArabicScript(originalInput))
        return;
    if (reply.find("sorted") != std::string::npos || reply.find("I sorted") != std::string::npos)
        reply = "تمام، نظمت ورتبتلك الملفات في المجلدات المناسبة بنجاح. تقدر تقولي تراجع لو حابب ترجعهم.";
    else if (reply.find("Cleaned") != std::string::npos || reply.find("quarantine") != std::string::npos)
        reply = "تمام، نضفت الجهاز ونقلت الملفات المؤقتة للحجر الآمن بنجاح.";
    else if (reply.find("Restored") != std::string::npos || reply.find("Undid") != std::string::npos)
        reply = "تمام، عملت تراجع ورجّعت الملفات مكانها الأصلي.";
    else if (reply.find("Opened") != std::string::npos || reply.find("Opening") != std::string::npos)
        reply = "تمام، فتحتهولك دلوقتي.";
    else if (reply.find("Closed") != std::string::npos)
        reply = "تمام، قفلتهولك دلوقتي.";
    else if (reply.find("Scanning") != std::string::npos || reply.find("Indexed") != std::string::npos)
        reply = "تمام، بدأت فحص وفهرسة ملفات الجهاز بالكامل.";
}

inline std::string smartOfflineReply(const std::string& input, intent::Style style) {
    const bool isAr = (style != intent::Style::English);
    const bool male = g_isMaleVoice.load();
    const double sIntro =
        conceptScore(input, {"عرف", "نفسك", "مين", "انت", "اتكلم", "اشرح", "هويه", "introduce", "who"});
    const double sDs = conceptScore(
        input, {"داتا", "ستركتشر", "هياكل", "خوارزميات", "هاش", "تري", "جراف", "هيب", "structure", "algorithm"});
    const double sGreet =
        conceptScore(input, {"اخبار", "عامل", "ازيك", "اهلا", "مرحبا", "السلام", "صباح", "مساء", "hello", "hi"});
    const double sThanks =
        conceptScore(input, {"شكرا", "تسلم", "عاش", "حلو", "جميل", "ممتاز", "تمام", "thank", "thanks"});

    if (sIntro > 0.0) {
        if (!isAr)
            return "Hello! I am SWAN, an intelligent local desktop assistant and file manager engineered in C++, "
                   "powered by custom Hash Tables, Tries, Graphs, and Max-Heaps to index hundreds of thousands of "
                   "files in milliseconds with voice control.";
        return male ? "أهلاً بيك. أنا سوان، مساعد نظام ذكي ومدير ملفات مطوّر بالكامل بلغة سي بلس بلس. بشتغل محلياً "
                      "على جهازك باستخدام هياكل بيانات مخصصة زي الـ Hash Tables والـ Tries والـ Graphs والـ "
                      "Max-Heaps لفهرسة مئات الآلاف من الملفات في أجزاء من الثانية، وبقدر أنظم ملفاتك وأنضف "
                      "الجهاز وأتابع حالة النظام بالتحكم الصوتي."
                    : "أهلاً بيك. أنا سوان، مساعدة نظام ذكية ومديرة ملفات مطوّرة بالكامل بلغة سي بلس بلس. بشتغل "
                      "محلياً على جهازك باستخدام هياكل بيانات مخصصة زي الـ Hash Tables والـ Tries والـ Graphs والـ "
                      "Max-Heaps لفهرسة مئات الآلاف من الملفات في أجزاء من الثانية، وبقدر أنظم ملفاتك وأنضف "
                      "الجهاز وأتابع حالة النظام بالتحكم الصوتي.";
    }
    if (sDs > 0.0) {
        if (!isAr)
            return "I use four custom C++ data structures: a Hash Table for O(1) instant lookup, a Trie for "
                   "prefix autocomplete, a Graph for directory hierarchy, and a Max-Heap to prioritize junk files "
                   "by size.";
        return "بعتمد على أربع هياكل بيانات مبنية من الصفر في C++: Hash Table للبحث الفوري بالاسم في O(1)، و Trie "
               "للإكمال التلقائي السريع، و Graph لتمثيل شجرة المجلدات، و Max-Heap لترتيب الملفات المؤقتة حسب "
               "الحجم أثناء التنظيف.";
    }
    if (sGreet > 0.0) {
        if (!isAr)
            return "Hey! I am online and ready. Ask me to clean your PC, organize files, open apps, or check "
                   "system status.";
        return male
                   ? "أهلاً بيك! أنا جاهز، قولي تحب أنضف الجهاز، أرتب الملفات، أفتح برنامج، ولا أعرض حالة النظام؟"
                   : "أهلاً بيك! أنا جاهزة، قولي تحب أنضف الجهاز، أرتب الملفات، أفتح برنامج، ولا أعرض حالة النظام؟";
    }
    if (sThanks > 0.0)
        return isAr ? "العفو، تحت أمرك في أي وقت!" : "You are very welcome!";
    if (!isAr)
        return "I heard: \"" + input +
               "\". Try saying clean now, organize my files, open chrome, or introduce yourself.";
    return "سمعتك بتقول: \"" + input + "\". قولي تحب أنضف الجهاز، أرتب الملفات، أفتح جوجل كروم، ولا أعرف نفسي؟";
}

} // namespace swan::local_engine

namespace swan::local_engine {

// ----------------------------------------------------------------------------
//  TTS helpers
// ----------------------------------------------------------------------------
inline std::string urlEncodeUtf8(const std::string& s) {
    std::string out;
    char hex[4];
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out.push_back(static_cast<char>(c));
        else {
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    return out;
}

// Pitch-down (WSOLA time-stretch + resample). Used ONLY when the user selected "Male" and the engine has no native
// male voice.
inline std::vector<int16_t> toMaleVoicePcm(const std::vector<int16_t>& in, uint32_t rate) {
    if (in.size() < 2048)
        return in;
    const float pitchFactor = 0.76f;
    const size_t win        = rate / 30;
    const size_t hopOut     = win / 2;
    const double hopIn      = static_cast<double>(hopOut) * static_cast<double>(pitchFactor);
    const int searchRad     = static_cast<int>(rate / 160);
    std::vector<float> acc(in.size() + win * 2, 0.0f), norm(in.size() + win * 2, 0.0f);
    double inPos  = 0.0;
    size_t outPos = 0, prevIp = 0;
    bool first = true;
    while (static_cast<size_t>(inPos) + win < in.size() && outPos + win < acc.size()) {
        size_t bestIp = static_cast<size_t>(inPos);
        if (!first) {
            const size_t naturalNext = prevIp + hopOut;
            if (naturalNext + hopOut < in.size()) {
                double bestCorr = -1e30;
                const int base  = static_cast<int>(bestIp);
                for (int d = -searchRad; d <= searchRad; d += 2) {
                    const int cand = base + d;
                    if (cand < 0 || static_cast<size_t>(cand) + win >= in.size())
                        continue;
                    double dot = 0.0, e1 = 0.0, e2 = 0.0;
                    for (size_t k = 0; k < hopOut; k += 2) {
                        const double a = in[naturalNext + k], b = in[static_cast<size_t>(cand) + k];
                        dot += a * b;
                        e1 += a * a;
                        e2 += b * b;
                    }
                    const double score = dot / (std::sqrt(e1 * e2) + 1e-6);
                    if (score > bestCorr) {
                        bestCorr = score;
                        bestIp   = static_cast<size_t>(cand);
                    }
                }
            }
        }
        first  = false;
        prevIp = bestIp;
        for (size_t i = 0; i < win; ++i) {
            const float w =
                0.5f * (1.0f - std::cos(2.0f * 3.14159265f * static_cast<float>(i) / static_cast<float>(win - 1)));
            acc[outPos + i] += static_cast<float>(in[bestIp + i]) * w;
            norm[outPos + i] += w;
        }
        inPos += hopIn;
        outPos += hopOut;
    }
    const size_t validOut = (std::min)(outPos, acc.size());
    if (validOut < 1024)
        return in;
    std::vector<float> shifted(validOut, 0.0f);
    for (size_t i = 0; i < validOut; ++i)
        shifted[i] = (norm[i] > 1e-4f) ? (acc[i] / norm[i]) : 0.0f;
    std::vector<int16_t> finalOut(in.size(), 0);
    const double ratio = static_cast<double>(validOut - 1) / static_cast<double>(in.size() - 1);
    float prevSample   = 0.0f;
    for (size_t i = 0; i < in.size(); ++i) {
        const double src = static_cast<double>(i) * ratio;
        const size_t idx = static_cast<size_t>(src);
        const float frac = static_cast<float>(src - static_cast<double>(idx));
        const float s0 = shifted[idx], s1 = (idx + 1 < validOut) ? shifted[idx + 1] : s0;
        const float cur   = s0 + (s1 - s0) * frac;
        const float crisp = (cur - 0.24f * prevSample) * 1.28f;
        prevSample        = cur;
        finalOut[i]       = static_cast<int16_t>((std::max)(-32767.0f, (std::min)(32767.0f, crisp)));
    }
    return finalOut;
}

struct TtsPlayState {
    const int16_t* data = nullptr;
    size_t total        = 0;
    std::atomic<size_t> pos{0};
    std::atomic<bool> done{false};
};

inline void playTtsPcm(const std::vector<int16_t>& pcmIn, uint32_t rate,
                       const std::function<bool()>& isCancelled) {
    if (pcmIn.empty())
        return;
    std::vector<int16_t> pcm = pcmIn;
    pcm.insert(pcm.end(), rate / 5,
               0); // 200 ms of silence: the device buffer drains before we tear it down (no clipped last word)
    TtsPlayState ps;
    ps.data               = pcm.data();
    ps.total              = pcm.size();
    ma_device_config cfg  = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format   = ma_format_s16;
    cfg.playback.channels = 1;
    cfg.sampleRate        = rate;
    cfg.dataCallback      = [](ma_device* dev, void* out, const void*, ma_uint32 frames) {
        auto* s        = static_cast<TtsPlayState*>(dev->pUserData);
        const size_t p = s->pos.load();
        const size_t n = (std::min)(static_cast<size_t>(frames), s->total > p ? s->total - p : 0);
        if (n)
            std::memcpy(out, s->data + p, n * sizeof(int16_t));
        if (n < frames)
            std::memset(static_cast<int16_t*>(out) + n, 0, (frames - n) * sizeof(int16_t));
        s->pos = p + n;
        if (p + n >= s->total)
            s->done = true;
    };
    cfg.pUserData = &ps;
    auto dev      = std::make_unique<ma_device>();
    if (ma_device_init(nullptr, &cfg, dev.get()) != MA_SUCCESS)
        return;
    if (ma_device_start(dev.get()) != MA_SUCCESS) {
        ma_device_uninit(dev.get());
        return;
    }
    forceVolume100();
    const ULONGLONG limit = GetTickCount64() + static_cast<ULONGLONG>(pcm.size() * 1000ull / rate) + 4000;
    while (!ps.done && !(isCancelled && isCancelled()) && GetTickCount64() < limit)
        Sleep(15);
    if (!(isCancelled && isCancelled()))
        Sleep(150);
    ma_device_uninit(dev.get());
}

inline bool fetchWebTtsMp3(const std::string& part, const char* lang, const wchar_t* host, const char* client,
                           std::vector<uint8_t>& mp3) {
    mp3.clear();
    const std::string enc   = urlEncodeUtf8(part);
    const std::wstring path = std::wstring(L"/translate_tts?ie=UTF-8&client=") + utf8ToWide(client) + L"&tl=" +
                              utf8ToWide(lang) + L"&q=" + utf8ToWide(enc);
    HINTERNET hS            = WinHttpOpen(L"Mozilla/5.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                          WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hS)
        return false;
    WinHttpSetTimeouts(hS, 4000, 4000, 5000, 8000);
    HINTERNET hC = WinHttpConnect(hS, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (hC) {
        HINTERNET hR = WinHttpOpenRequest(hC, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (hR) {
            if (WinHttpSendRequest(hR, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hR, nullptr)) {
                DWORD sz = 0;
                while (WinHttpQueryDataAvailable(hR, &sz) && sz > 0) {
                    const size_t old = mp3.size();
                    mp3.resize(old + sz);
                    DWORD rd = 0;
                    if (!WinHttpReadData(hR, mp3.data() + old, sz, &rd)) {
                        mp3.resize(old);
                        break;
                    }
                    mp3.resize(old + rd);
                }
            }
            WinHttpCloseHandle(hR);
        }
        WinHttpCloseHandle(hC);
    }
    WinHttpCloseHandle(hS);
    return mp3.size() >= 256;
}

// Last-resort online voice (lang = "ar" | "en"). The upstream voice is female: for "Female" it is played as is,
// for "Male" it is pitch-shifted. It is never used to answer a Male setting with an unmodified female voice.
inline bool speakWebFallback(const std::string& text, const char* lang, bool isMale,
                             const std::function<bool()>& isCancelled) {
    g_isMaleVoice = isMale;
    if (text.empty())
        return true;
    forceVolume100();
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t len = (std::min)(static_cast<size_t>(180), text.size() - pos);
        if (pos + len < text.size()) {
            while (len > 20 && (static_cast<unsigned char>(text[pos + len]) & 0xC0) == 0x80)
                --len;
            const size_t sp = text.rfind(' ', pos + len);
            if (sp != std::string::npos && sp > pos + 40)
                len = sp - pos;
        }
        parts.push_back(text.substr(pos, len));
        pos += len;
        while (pos < text.size() && text[pos] == ' ')
            ++pos;
    }
    static std::atomic<int> endpoint{0};
    struct Ep {
        const wchar_t* host;
        const char* client;
    };
    static const Ep eps[] = {{L"translate.googleapis.com", "gtx"}, {L"translate.google.com", "tw-ob"}};
    bool anyPlayed        = false;
    for (const std::string& part : parts) {
        if (isCancelled && isCancelled())
            return true;
        std::vector<uint8_t> mp3;
        bool got = false;
        for (int k = 0; k < 2 && !got; ++k) {
            const int e = (endpoint.load() + k) % 2;
            if (fetchWebTtsMp3(part, lang, eps[e].host, eps[e].client, mp3)) {
                got      = true;
                endpoint = e;
            }
        }
        if (!got)
            return anyPlayed;
        ma_decoder_config decCfg = ma_decoder_config_init(ma_format_s16, 1, 24000);
        ma_decoder decoder;
        if (ma_decoder_init_memory(mp3.data(), mp3.size(), &decCfg, &decoder) != MA_SUCCESS)
            return anyPlayed;
        std::vector<int16_t> pcm;
        int16_t chunk[4096];
        ma_uint64 readFrames = 0;
        while (ma_decoder_read_pcm_frames(&decoder, chunk, 4096, &readFrames) == MA_SUCCESS && readFrames > 0)
            pcm.insert(pcm.end(), chunk, chunk + readFrames);
        ma_decoder_uninit(&decoder);
        if (pcm.empty())
            return anyPlayed;
        playTtsPcm(isMale ? toMaleVoicePcm(pcm, 24000) : pcm, 24000, isCancelled);
        anyPlayed = true;
    }
    return true;
}

inline bool speakArabicWebFallback(const std::string& text, bool isMale,
                                   const std::function<bool()>& isCancelled) {
    return speakWebFallback(text, "ar", isMale, isCancelled);
}

} // namespace swan::local_engine
