// ============================================================================
//  SwanGemini.h  -  Project SWAN : shared plumbing for the Google Gemini API
//
//   * API key: DPAPI-encrypted gemini.key in %LOCALAPPDATA%\SWAN, or gemini_key.enc / gemini_key.txt there,
//     or the GEMINI_API_KEY / GOOGLE_API_KEY env var. Both "AIza..." (39 chars) and "AQ...." keys work.
//     The key travels in the x-goog-api-key HEADER, never in the URL, so it cannot leak
//     into proxies' or servers' URL logs.
//   * What is sent: the user's typed/spoken request and (for voice) the recorded utterance.
//     NEVER file names, file contents or folder listings - and never anything from a
//     Protected Zone (those paths are not even reachable from here).
//   * base64, 16 kHz PCM16 WAV encoding, hidden-process runner (PowerShell speech fallback).
// ============================================================================
#pragma once

#include "SwanSecurity.h"

#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace swan::ai {

using json      = nlohmann::json;
namespace store = swan::security::store;

// ---------------------------------------------------------------------------
//  base64 / WAV
// ---------------------------------------------------------------------------
inline std::string base64Encode(const uint8_t* d, size_t n) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (static_cast<uint32_t>(d[i]) << 16) |
                           (i + 1 < n ? static_cast<uint32_t>(d[i + 1]) << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        out.push_back(T[(v >> 18) & 63]);
        out.push_back(T[(v >> 12) & 63]);
        out.push_back(i + 1 < n ? T[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < n ? T[v & 63] : '=');
    }
    return out;
}

inline bool base64Decode(const std::string& s, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(s.size() * 3 / 4);
    uint32_t buf = 0;
    int bits     = 0;
    for (char c : s) {
        int v;
        if (c >= 'A' && c <= 'Z')
            v = c - 'A';
        else if (c >= 'a' && c <= 'z')
            v = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            v = c - '0' + 52;
        else if (c == '+' || c == '-')
            v = 62;
        else if (c == '/' || c == '_')
            v = 63;
        else if (c == '=' || c == '\n' || c == '\r' || c == ' ')
            continue;
        else
            return false;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buf >> bits) & 0xFF));
        }
    }
    return true;
}

// float [-1,1] mono -> RIFF/WAVE PCM16. O(n)
inline std::vector<uint8_t> wavFromFloat(const std::vector<float>& pcm, uint32_t sampleRate = 16000) {
    const uint32_t dataBytes = static_cast<uint32_t>(pcm.size() * 2);
    std::vector<uint8_t> w(44 + dataBytes);
    auto p32 = [&](size_t o, uint32_t v) { util::put32le(&w[o], v); };
    auto p16 = [&](size_t o, uint16_t v) {
        w[o]     = static_cast<uint8_t>(v);
        w[o + 1] = static_cast<uint8_t>(v >> 8);
    };
    std::memcpy(&w[0], "RIFF", 4);
    p32(4, 36 + dataBytes);
    std::memcpy(&w[8], "WAVEfmt ", 8);
    p32(16, 16);
    p16(20, 1);
    p16(22, 1);
    p32(24, sampleRate);
    p32(28, sampleRate * 2);
    p16(32, 2);
    p16(34, 16);
    std::memcpy(&w[36], "data", 4);
    p32(40, dataBytes);
    for (size_t i = 0; i < pcm.size(); ++i) {
        const float c = std::max(-1.0f, std::min(1.0f, pcm[i]));
        p16(44 + i * 2, static_cast<uint16_t>(static_cast<int16_t>(c * 32767.0f)));
    }
    return w;
}

// Speech-to-text upload format: PCM16 WAV that is safe for VERY short clips (one-word commands).
//  * trailing digital silence pads the clip to >= 0.8 s (tiny clips make Gemini return empty/odd text),
//  * quiet microphones are lifted to a peak of ~0.5 (gain capped at 8x) so soft speech is recognised.
inline std::vector<uint8_t> sttWavFromFloat(std::vector<float> pcm, uint32_t sampleRate = 16000) {
    float peak = 0.0f;
    for (float v : pcm)
        peak = std::max(peak, std::fabs(v));
    if (peak > 1e-4f && peak < 0.25f) {
        const float g = std::min(8.0f, 0.5f / peak);
        for (float& v : pcm)
            v *= g;
    }
    const size_t minSamples = static_cast<size_t>(sampleRate) * 8 / 10;
    if (pcm.size() < minSamples)
        pcm.resize(minSamples, 0.0f);
    return wavFromFloat(pcm, sampleRate);
}

// ---------------------------------------------------------------------------
//  Hidden process with captured stdout (used for the Windows speech fallback)
// ---------------------------------------------------------------------------
inline std::string utf16Base64(const std::wstring& script) {
    std::vector<uint8_t> b(script.size() * 2);
    for (size_t i = 0; i < script.size(); ++i) {
        b[i * 2]     = static_cast<uint8_t>(script[i] & 0xFF);
        b[i * 2 + 1] = static_cast<uint8_t>((script[i] >> 8) & 0xFF);
    }
    return base64Encode(b.data(), b.size());
}

// Runs `powershell -EncodedCommand` hidden; returns exit code (or -1) and stdout (UTF-8). Kills after timeout.
inline int runPowerShell(const std::wstring& script, std::string& stdoutText, DWORD timeoutMs,
                         std::atomic<bool>* cancel = nullptr) {
    stdoutText.clear();
    const std::string enc = utf16Base64(script);
    std::wstring cmd      = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " +
                            util::fromUtf8(enc);
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0))
        return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput  = wr;
    si.hStdError   = wr;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    const BOOL ok =
        CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        return -1;
    }
    const ULONGLONG t0 = GetTickCount64();
    int exitCode       = -1;
    for (;;) {
        DWORD avail = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char tmp[4096];
            DWORD got = 0;
            if (!ReadFile(rd, tmp, sizeof(tmp), &got, nullptr) || got == 0)
                break;
            stdoutText.append(tmp, got);
        }
        if (WaitForSingleObject(pi.hProcess, 25) == WAIT_OBJECT_0) {
            DWORD ec = 0;
            GetExitCodeProcess(pi.hProcess, &ec);
            exitCode = static_cast<int>(ec);
            break;
        }
        if (GetTickCount64() - t0 > timeoutMs || (cancel && cancel->load())) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }
    }
    DWORD avail = 0;
    while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
        char tmp[4096];
        DWORD got = 0;
        if (!ReadFile(rd, tmp, sizeof(tmp), &got, nullptr) || got == 0)
            break;
        stdoutText.append(tmp, got);
    }
    CloseHandle(rd);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    while (!stdoutText.empty() && (stdoutText.back() == '\n' || stdoutText.back() == '\r'))
        stdoutText.pop_back();
    return exitCode;
}

// ---------------------------------------------------------------------------
//  API key sanitising / validation
//    "AIza..." legacy keys : exactly 39 characters
//    "AQ...." new-style keys: ~53 characters (accepted range 30..120 so a future length change is fine)
//  Tolerates what real files/pastes contain: UTF-8/UTF-16 BOMs (PowerShell 5 `>` writes UTF-16), CR/LF,
//  quotes, "GEMINI_API_KEY=" / "export " / "Bearer " prefixes, zero-width and non-breaking spaces.
// ---------------------------------------------------------------------------
struct KeyCheck {
    bool ok = false;
    std::string key;
    std::string kind;    // "AIza" or "AQ."
    std::string problem; // human-readable, never contains the key
};

inline bool isKeyChar(unsigned char c) {
    return std::isalnum(c) || c == '_' || c == '-' || c == '.';
}

inline bool keyShapeOk(const std::string& t, std::string* kind = nullptr) {
    if (t.size() == 39 && t.compare(0, 4, "AIza") == 0) {
        if (kind)
            *kind = "AIza";
        return true;
    }
    if (t.size() >= 30 && t.size() <= 120 && t.compare(0, 3, "AQ.") == 0) {
        if (kind)
            *kind = "AQ.";
        return true;
    }
    return false;
}

inline KeyCheck checkKey(const std::string& raw) {
    KeyCheck r;
    std::string txt;
    txt.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == 0)
            continue; // UTF-16 text becomes plain ASCII; BOM bytes are non-key chars below
        // zero-width characters that web pages / chat apps hide inside copied text: drop them so the key stays in
        // one piece
        if (c == 0xE2 && i + 2 < raw.size() && static_cast<unsigned char>(raw[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(raw[i + 2]) >= 0x8B && static_cast<unsigned char>(raw[i + 2]) <= 0x8D)) {
            i += 2;
            continue;
        }
        if (c == 0xE2 && i + 2 < raw.size() && static_cast<unsigned char>(raw[i + 1]) == 0x81 &&
            static_cast<unsigned char>(raw[i + 2]) == 0xA0) {
            i += 2;
            continue;
        }
        txt.push_back(static_cast<char>(c));
    }
    std::string tok;
    std::vector<std::string> tokens;
    for (char c : txt) {
        if (isKeyChar(static_cast<unsigned char>(c)))
            tok.push_back(c);
        else {
            if (!tok.empty())
                tokens.push_back(tok);
            tok.clear();
        }
    }
    if (!tok.empty())
        tokens.push_back(tok);
    if (tokens.empty()) {
        r.problem = "empty";
        return r;
    }
    for (const auto& t : tokens)
        if (keyShapeOk(t, &r.kind)) {
            r.ok  = true;
            r.key = t;
            return r;
        }
    for (const auto& t : tokens) {
        if (t.compare(0, 4, "AIza") == 0)
            r.problem = "looks like an AIza key but has " + std::to_string(t.size()) +
                        " characters (expected 39) - re-copy it fully";
        else if (t.compare(0, 3, "AQ.") == 0)
            r.problem =
                "looks like an AQ. key but has " + std::to_string(t.size()) + " characters - re-copy it fully";
        if (!r.problem.empty())
            return r;
    }
    r.problem = "not a Gemini API key (it should start with AIza or AQ.)";
    return r;
}

// Returns the clean key, or "" when `raw` holds no valid key.
inline std::string sanitizeKey(const std::string& raw) {
    return checkKey(raw).key;
}

// ---------------------------------------------------------------------------
//  Gemini client
// ---------------------------------------------------------------------------
struct GeminiReply {
    bool ok    = false;
    int status = 0;
    json body;
    std::string error;         // short, never contains the key
    bool authFailed   = false; // bad / revoked key or no permission: retrying cannot help
    bool rateLimited  = false; // HTTP 429 (quota / requests-per-minute)
    bool transient    = false; // network error, 429 or 5xx: worth retrying later
    long retryAfterMs = 0;     // server hint for 429
    std::string modelUsed;
    int attempts = 0;
};

class GeminiClient {
  public:
    static GeminiClient& instance() {
        static GeminiClient c;
        return c;
    }

    std::string textModel         = "gemini-3-flash-preview"; // chat + function calling + speech-to-text
    std::string fallbackTextModel = "gemini-2.5-flash";       // only used when the primary model 404s for this key
    std::string ttsModel = "gemini-2.5-flash-preview-tts"; // kept for compatibility; SwanVoice has its own chain
    std::string ttsVoice = "Kore"; // unused by SwanVoice (voice comes from the Salma/Shakir profile)

    // Finds a key. Order: gemini.key (DPAPI) -> gemini_key.enc (DPAPI or plain) -> gemini_key.txt ->
    // GEMINI_API_KEY -> GOOGLE_API_KEY, all validated with checkKey(). An invalid source is skipped, never fatal,
    // and a key already in memory is NEVER cleared by a failed reload (so a mid-session load() cannot drop auth).
    bool load() {
        std::string found, source, notes;
        auto consider = [&](const std::string& raw, const char* src) {
            if (!found.empty())
                return;
            const KeyCheck k = checkKey(raw);
            if (k.ok) {
                found  = k.key;
                source = src;
            } else if (k.problem != "empty") {
                notes += std::string(src) + ": " + k.problem + "; ";
            }
        };
        const auto dir     = util::dataDir();
        auto protectedFile = [&](const wchar_t* name, const char* label) {
            std::vector<uint8_t> plain;
            if (store::loadProtected(dir / name, plain) == store::LoadState::Ok && !plain.empty())
                consider(std::string(plain.begin(), plain.end()), label);
        };
        auto plainFile = [&](const wchar_t* name, const char* label) {
            std::vector<uint8_t> bytes;
            if (util::readWholeFile(dir / name, bytes, 4096) && !bytes.empty())
                consider(std::string(bytes.begin(), bytes.end()), label);
        };
        auto envVar = [&](const wchar_t* name, const char* label) {
            const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
            if (need == 0 || need > 4096)
                return;
            std::wstring w(need, L'\0');
            const DWORD n = GetEnvironmentVariableW(name, w.data(), need);
            w.resize(n);
            consider(util::toUtf8(w), label);
        };
        protectedFile(L"gemini.key", "gemini.key");
        protectedFile(L"gemini_key.enc", "gemini_key.enc");
        plainFile(L"gemini_key.enc", "gemini_key.enc");
        plainFile(L"gemini_key.txt", "gemini_key.txt");
        envVar(L"GEMINI_API_KEY", "GEMINI_API_KEY");
        envVar(L"GOOGLE_API_KEY", "GOOGLE_API_KEY");

        {
            std::lock_guard<std::mutex> lk(mu_);
            loadNote_ = notes;
            if (found.empty())
                return !key_.empty();
            key_        = found;
            loadSource_ = source;
        }
        if (source != "gemini.key" && source != "GEMINI_API_KEY" && source != "GOOGLE_API_KEY")
            store::saveProtected(dir / L"gemini.key", std::vector<uint8_t>(found.begin(), found.end()),
                                 false); // migrate, best effort
        return true;
    }
    bool hasKey() const {
        std::lock_guard<std::mutex> lk(mu_);
        return !key_.empty();
    }
    // Validates, activates and persists (DPAPI) a key typed/pasted by the user. Returns false when the text is not
    // a valid key (the current key is left untouched) - `why` explains. If only persisting fails the key still
    // works for this session and `why` says so.
    bool save(const std::string& raw, std::string* why = nullptr) {
        const KeyCheck k = checkKey(raw);
        if (!k.ok) {
            if (why)
                *why = k.problem;
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            key_        = k.key;
            loadSource_ = "saved";
        }
        if (!store::saveProtected(util::dataDir() / L"gemini.key",
                                  std::vector<uint8_t>(k.key.begin(), k.key.end()), false)) {
            if (why)
                *why = "could not write the encrypted key file; the key works until SWAN is closed";
            return false;
        }
        return true;
    }
    bool setKey(const std::string& k, bool persist = true) { // never wipes the key on empty input (use clearKey)
        if (persist)
            return save(k);
        const KeyCheck c = checkKey(k);
        if (!c.ok)
            return false;
        std::lock_guard<std::mutex> lk(mu_);
        key_ = c.key;
        return true;
    }
    void clearKey() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            key_.clear();
        }
        std::error_code ec;
        std::filesystem::remove(util::dataDir() / L"gemini.key", ec);
    }
    std::string maskedKey() const {
        std::lock_guard<std::mutex> lk(mu_);
        if (key_.size() < 8)
            return key_.empty() ? "" : "****";
        return key_.substr(0, 4) + "********" + key_.substr(key_.size() - 3);
    }
    std::string keyKind() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::string kind;
        keyShapeOk(key_, &kind);
        return kind;
    }
    std::string lastLoadSource() const {
        std::lock_guard<std::mutex> lk(mu_);
        return loadSource_;
    }
    std::string lastLoadNote() const {
        std::lock_guard<std::mutex> lk(mu_);
        return loadNote_;
    }

    // GET /models : cheap authentication check (used by the live self-test).
    GeminiReply ping() const {
        GeminiReply out;
        const std::string key = copyKey();
        if (key.empty()) {
            out.error = "no API key";
            return out;
        }
        const cpr::Response r =
            cpr::Get(cpr::Url{"https://generativelanguage.googleapis.com/v1beta/models?pageSize=1"},
                     cpr::Header{{"x-goog-api-key", key}}, cpr::Timeout{10000}, cpr::ConnectTimeout{6000});
        out.status = static_cast<int>(r.status_code);
        if (r.error) {
            out.error     = "network: " + r.error.message;
            out.transient = true;
            return out;
        }
        out.ok = out.status == 200;
        if (!out.ok) {
            out.authFailed = out.status == 400 || out.status == 401 || out.status == 403;
            out.error      = out.authFailed ? "API key rejected (HTTP " + std::to_string(out.status) + ")"
                                            : "HTTP " + std::to_string(out.status);
        }
        return out;
    }

    // POST .../models/{model}:generateContent. Blocking: call from a worker thread.
    //  * maxAttempts > 1 retries network errors / HTTP 429 / 5xx with backoff (429 honours the server's
    //  retryDelay, capped),
    //  * HTTP 404 on the primary text model switches (stickily) to fallbackTextModel,
    //  * Gemini-3 specifics are applied here: thinkingLevel "minimal" (fast), no sub-1.0 temperature.
    GeminiReply generate(const std::string& model, const json& body, long timeoutMs = 20000, int maxAttempts = 1,
                         const std::atomic<bool>* cancel                        = nullptr,
                         const std::function<void(const std::string&)>& onRetry = {}) const {
        GeminiReply out;
        const std::string key = copyKey();
        if (key.empty()) {
            out.error      = "no API key";
            out.authFailed = true;
            return out;
        }
        std::string m      = (model == textModel && degraded_.load()) ? fallbackTextModel : model;
        bool stripThinking = false, switched = (m != model);
        int attempt = 0;
        for (;;) {
            out           = post(key, m, adapt(body, m, stripThinking), timeoutMs);
            out.attempts  = attempt + 1;
            out.modelUsed = m;
            if (out.ok)
                return out;
            const std::string low = lower(out.error);
            if (!switched && m == textModel && !fallbackTextModel.empty() &&
                (out.status == 404 || low.find("not found") != std::string::npos)) {
                degraded_ = true;
                m         = fallbackTextModel;
                switched  = true;
                continue;
            }
            if (out.status == 400 && !stripThinking && low.find("thinking") != std::string::npos) {
                stripThinking = true;
                continue;
            }
            if (!out.transient || ++attempt >= maxAttempts)
                return out;
            long wait = out.retryAfterMs > 0 ? std::min<long>(out.retryAfterMs + 250, 15000)
                                             : 500L * (1L << (attempt - 1));
            if (onRetry)
                onRetry(out.rateLimited ? "rate limit - retrying in " + std::to_string((wait + 999) / 1000) + " s"
                                        : "connection problem - retrying");
            for (long w = 0; w < wait; w += 50) {
                if (cancel && cancel->load())
                    return out;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    }

  private:
    GeminiClient() = default;

    std::string copyKey() const {
        std::lock_guard<std::mutex> lk(mu_);
        return key_;
    }
    static std::string lower(std::string s) {
        for (char& c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }
    static json adapt(const json& in, const std::string& model, bool stripThinking) {
        json b = in;
        if (model.find("tts") != std::string::npos)
            return b;
        if (model.rfind("gemini-3", 0) == 0) {
            if (b.contains("generationConfig"))
                b["generationConfig"].erase("temperature"); // Google: keep default 1.0 on Gemini 3
            if (!stripThinking && model.find("flash") != std::string::npos &&
                !(b.contains("generationConfig") && b["generationConfig"].contains("thinkingConfig")))
                b["generationConfig"]["thinkingConfig"]["thinkingLevel"] = "minimal";
        } else if (model.rfind("gemini-2.5-flash", 0) == 0 && !stripThinking &&
                   !(b.contains("generationConfig") && b["generationConfig"].contains("thinkingConfig"))) {
            b["generationConfig"]["thinkingConfig"]["thinkingBudget"] = 0;
        }
        return b;
    }
    static GeminiReply post(const std::string& key, const std::string& model, const json& body, long timeoutMs) {
        GeminiReply out;
        const cpr::Response r = cpr::Post(
            cpr::Url{"https://generativelanguage.googleapis.com/v1beta/models/" + model + ":generateContent"},
            cpr::Header{{"Content-Type", "application/json"}, {"x-goog-api-key", key}}, cpr::Body{body.dump()},
            cpr::Timeout{timeoutMs}, cpr::ConnectTimeout{6000});
        out.status = static_cast<int>(r.status_code);
        if (r.error) {
            out.error     = "network: " + r.error.message;
            out.transient = true;
            return out;
        }
        try {
            out.body = json::parse(r.text);
        } catch (...) {
            out.error     = "bad response (HTTP " + std::to_string(out.status) + ")";
            out.transient = out.status >= 500 || out.status == 0;
            return out;
        }
        if (out.status != 200) {
            std::string msg =
                out.body.value("/error/message"_json_pointer, std::string("HTTP ") + std::to_string(out.status));
            if (msg.size() > 160)
                msg.resize(160);
            const std::string low = lower(msg);
            if (out.status == 429) {
                out.rateLimited = out.transient = true;
                msg                             = "rate limit / quota reached (HTTP 429)";
                try {
                    for (const auto& d : out.body["error"]["details"])
                        if (d.contains("retryDelay") && d["retryDelay"].is_string())
                            out.retryAfterMs =
                                static_cast<long>(std::atof(d["retryDelay"].get<std::string>().c_str()) * 1000.0);
                } catch (...) {
                }
            } else if (out.status >= 500) {
                out.transient = true;
            } else if (out.status == 401 || out.status == 403 ||
                       (out.status == 400 &&
                        (low.find("api key") != std::string::npos || low.find("api_key") != std::string::npos))) {
                out.authFailed = true;
                msg            = "API key rejected (HTTP " + std::to_string(out.status) + ") - " + msg;
                if (msg.size() > 160)
                    msg.resize(160);
            }
            out.error = msg;
            return out;
        }
        out.ok = true;
        return out;
    }

    mutable std::mutex mu_;
    std::string key_, loadSource_, loadNote_;
    mutable std::atomic<bool> degraded_{false};
};

inline GeminiClient& Gemini() {
    return GeminiClient::instance();
}

} // namespace swan::ai
