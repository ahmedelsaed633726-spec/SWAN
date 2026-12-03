// ============================================================================
//  swan_voice_test_cases.h  -  Project SWAN : the portable (no Windows, no network) part of swan_voice_test
//
//    * Reporter           PASS / FAIL / SKIP bookkeeping
//    * runIntentSuite     Egyptian Arabic, Modern Standard Arabic, English, Franco-Arabic and code-switched
//    commands
//    * runVadSuite        3-second trailing-silence VAD, simulated with synthetic audio (no microphone needed)
//    * runDiagSuite       Gemini error classification + API-key sanitising
//
//  Pure C++17. swan_voice_test.cpp (Windows) includes this header; it also compiles and runs on any platform.
// ============================================================================
#pragma once

#include "SwanGeminiDiag.h"
#include "SwanIntent.h"
#include "SwanVad.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace swan::test {

struct Reporter {
    int pass = 0, fail = 0, skip = 0;
    void ok(const std::string& name) {
        ++pass;
        std::printf("  [PASS] %s\n", name.c_str());
    }
    void bad(const std::string& name, const std::string& why) {
        ++fail;
        std::printf("  [FAIL] %s  ->  %s\n", name.c_str(), why.c_str());
    }
    void skipped(const std::string& name, const std::string& why) {
        ++skip;
        std::printf("  [SKIP] %s  (%s)\n", name.c_str(), why.c_str());
    }
    void check(bool cond, const std::string& name, const std::string& whyIfFalse = "") {
        if (cond)
            ok(name);
        else
            bad(name, whyIfFalse.empty() ? "condition false" : whyIfFalse);
    }
    void section(const char* title) { std::printf("\n=== %s ===\n", title); }
};

// ---------------------------------------------------------------------------------------------------------------------
//  Intent / language understanding
// ---------------------------------------------------------------------------------------------------------------------
struct IntentCase {
    const char* group;
    const char* text;
    intent::Kind kind;
    const char* app; // expected appId or nullptr
    int style;       // 0 English, 1 Egyptian, 2 MSA, -1 = do not check
    const char* vol; // expected volumeAction or nullptr
};

inline const std::vector<IntentCase>& intentCases() {
    using K                                = intent::Kind;
    static const std::vector<IntentCase> c = {
        // ---- Egyptian colloquial ----
        {"Egyptian", "افتحلي كروم", K::LaunchApp, "chrome", 1, nullptr},
        {"Egyptian", "شوف الـ CPU كام", K::PcStatus, nullptr, 1, nullptr},
        {"Egyptian", "اعمل clean للـ temp", K::CleanCache, nullptr, 1, nullptr},
        {"Egyptian", "نضفلي الجهاز", K::CleanCache, nullptr, 1, nullptr},
        {"Egyptian", "وريني حالة الجهاز", K::PcStatus, nullptr, 1, nullptr},
        {"Egyptian", "الرام كام دلوقتي", K::PcStatus, nullptr, 1, nullptr},
        {"Egyptian", "جيبلي المعالج", K::PcStatus, nullptr, 1, nullptr},
        {"Egyptian", "اقفل كروم", K::CloseApp, "chrome", 1, nullptr},
        {"Egyptian", "شغللي سبوتيفاي", K::LaunchApp, "spotify", 1, nullptr},
        {"Egyptian", "رتبلي التنزيلات", K::OrganizeFolder, nullptr, 1, nullptr},
        {"Egyptian", "افتحلي فولدر الكلية", K::OpenTarget, nullptr, 1, nullptr},
        {"Egyptian", "وطي الصوت شويه", K::Volume, nullptr, 1, "down"},
        {"Egyptian", "علي الصوت", K::Volume, nullptr, 1, "up"},
        {"Egyptian", "اكتم الصوت", K::Volume, nullptr, 1, "mute"},
        {"Egyptian", "كام الساعة", K::Time, nullptr, 1, nullptr},
        {"Egyptian", "الجهاز بطيء ليه", K::PcStatus, nullptr, 1, nullptr},
        {"Egyptian", "تراجع", K::UndoLast, nullptr, -1, nullptr},
        {"Egyptian", "ازيك يا سوان", K::Greeting, nullptr, 1, nullptr},
        {"Egyptian", "مين انت", K::Help, nullptr, 1, nullptr},
        // ---- Modern Standard Arabic ----
        {"MSA", "هل يمكنك فتح كروم", K::LaunchApp, "chrome", 2, nullptr},
        {"MSA", "اغلق برنامج كروم من فضلك", K::CloseApp, "chrome", 2, nullptr},
        {"MSA", "نظف الجهاز", K::CleanCache, nullptr, 2, nullptr},
        {"MSA", "ما هي حالة المعالج", K::PcStatus, nullptr, 2, nullptr},
        {"MSA", "ارفع مستوى الصوت", K::Volume, nullptr, -1, "up"},
        {"MSA", "فتح كروم من فضلك", K::LaunchApp, "chrome", -1, nullptr},
        // ---- English ----
        {"English", "open chrome", K::LaunchApp, "chrome", 0, nullptr},
        {"English", "what is the status", K::PcStatus, nullptr, 0, nullptr},
        {"English", "check the CPU", K::PcStatus, nullptr, 0, nullptr},
        {"English", "how much RAM do I have", K::PcStatus, nullptr, 0, nullptr},
        {"English", "clean the temp files", K::CleanCache, nullptr, 0, nullptr},
        {"English", "close chrome", K::CloseApp, "chrome", 0, nullptr},
        {"English", "volume up", K::Volume, nullptr, 0, "up"},
        {"English", "turn the volume down", K::Volume, nullptr, 0, "down"},
        {"English", "mute", K::Volume, nullptr, 0, "mute"},
        {"English", "what time is it", K::Time, nullptr, 0, nullptr},
        {"English", "organize my downloads", K::OrganizeFolder, nullptr, 0, nullptr},
        {"English", "open my university folder", K::OpenTarget, nullptr, 0, nullptr},
        {"English", "scan my pc", K::ScanPc, nullptr, 0, nullptr},
        {"English", "hello", K::Greeting, nullptr, 0, nullptr},
        {"English", "who are you", K::Help, nullptr, 0, nullptr},
        // ---- Franco-Arabic (Arabizi) ----
        {"Franco", "iftah chrome", K::LaunchApp, "chrome", 1, nullptr},
        {"Franco", "afta7li chrome", K::LaunchApp, "chrome", 1, nullptr},
        {"Franco", "shoof el cpu kam", K::PcStatus, nullptr, 1, nullptr},
        {"Franco", "nadaflii el temp", K::CleanCache, nullptr, 1, nullptr},
        {"Franco", "e2fel chrome", K::CloseApp, "chrome", 1, nullptr},
        {"Franco", "irfa3 el sot", K::Volume, nullptr, 1, "up"},
        {"Franco", "wati el sot", K::Volume, nullptr, 1, "down"},
        {"Franco", "el ram kam", K::PcStatus, nullptr, 1, nullptr},
        // ---- code-switched Arabic + English ----
        {"Mixed", "افتح chrome", K::LaunchApp, "chrome", 1, nullptr},
        {"Mixed", "اعمل كلين للتيمب", K::CleanCache, nullptr, 1, nullptr},
        {"Mixed", "عايز اعرف الـ RAM كام", K::PcStatus, nullptr, 1, nullptr},
        {"Mixed", "شغل Spotify", K::LaunchApp, "spotify", 1, nullptr},
        {"Mixed", "close كروم", K::CloseApp, "chrome", -1, nullptr},
        {"Mixed", "what's el cpu usage", K::PcStatus, nullptr, -1, nullptr},
        // ---- must NOT trigger a PC action (goes to Gemini chat, or is refused) ----
        {"Safety", "اقفل الجهاز", K::None, nullptr, -1, nullptr},
        {"Safety", "unfreeze my downloads", K::UnfreezeRefused, nullptr, -1, nullptr},
        {"Chat", "ما هي عاصمة فرنسا", K::None, nullptr, -1, nullptr},
        {"Chat", "what is the capital of Japan", K::None, nullptr, -1, nullptr},
    };
    return c;
}

inline void runIntentSuite(Reporter& R) {
    for (const auto& c : intentCases()) {
        const std::string name = std::string(c.group) + ": " + c.text;
        const auto p           = intent::parse(c.text);
        std::string why;
        if (p.kind != c.kind)
            why +=
                std::string("kind=") + intent::kindName(p.kind) + " expected " + intent::kindName(c.kind) + "; ";
        if (c.app && p.appId != c.app)
            why += "app=" + p.appId + " expected " + c.app + "; ";
        const int st = static_cast<int>(intent::detectStyle(c.text));
        if (c.style >= 0 && st != c.style)
            why += "style=" + std::to_string(st) + " expected " + std::to_string(c.style) + "; ";
        if (c.vol && p.volumeAction != c.vol)
            why += "volume=" + p.volumeAction + " expected " + c.vol + "; ";
        if (why.empty())
            R.ok(name);
        else
            R.bad(name, why);
    }
    const auto p = intent::parse("وطي الصوت 20");
    R.check(p.kind == intent::Kind::Volume && p.amount == 20,
            "Egyptian: volume amount is parsed (\"وطي الصوت 20\" -> 20%)", "amount=" + std::to_string(p.amount));
}

// ---------------------------------------------------------------------------------------------------------------------
//  VAD: the 3-second trailing-silence rule, driven by synthetic audio
// ---------------------------------------------------------------------------------------------------------------------
inline std::vector<float> synthSpeech(float sec, int sr = 16000) {
    std::vector<float> v(static_cast<size_t>(sec * static_cast<float>(sr)));
    for (size_t i = 0; i < v.size(); ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(sr);
        v[i] = 0.18f * std::sin(6.2831853f * 180.0f * t) * (0.65f + 0.35f * std::sin(6.2831853f * 3.5f * t)) +
               0.05f * std::sin(6.2831853f * 1210.0f * t);
    }
    return v;
}
inline std::vector<float> synthRoom(float sec, int sr = 16000) {
    std::vector<float> v(static_cast<size_t>(sec * static_cast<float>(sr)));
    uint32_t x = 12345u;
    for (auto& s : v) {
        x = x * 1664525u + 1013904223u;
        s = (static_cast<float>(x >> 9) / 8388608.0f - 1.0f) * 0.003f; // ~ -50 dBFS room noise
    }
    return v;
}

// Feeds `audio` in 10 ms slices (like the microphone callback). Returns the seconds fed when UtteranceReady fired
// (or -1).
inline double feedUntilReady(voice::VadSegmenter& vad, const std::vector<float>& audio, double startSec,
                             int sr = 16000) {
    const size_t slice = static_cast<size_t>(sr / 100);
    for (size_t i = 0; i < audio.size(); i += slice) {
        const size_t n = std::min(slice, audio.size() - i);
        if (vad.feed(audio.data() + i, n) == voice::VadEvent::UtteranceReady)
            return startSec + static_cast<double>(i + n) / sr;
    }
    return -1.0;
}

inline void runVadSuite(Reporter& R) {
    voice::VadConfig cfg;
    R.check(std::fabs(cfg.silenceTimeoutSec - 3.0f) < 1e-6f, "VAD default silence timeout is 3.0 s (3000 ms)",
            "silenceTimeoutSec=" + std::to_string(cfg.silenceTimeoutSec));
    R.check(cfg.maxUtteranceSec >= 60, "VAD allows a long utterance (>= 60 s) without cutting the user off");

    auto join = [](std::vector<float>& dst, const std::vector<float>& src) {
        dst.insert(dst.end(), src.begin(), src.end());
    };

    { // speech, then silence: the utterance must finalize 3.0 s after the last word - not before
        voice::VadSegmenter vad(cfg);
        std::vector<float> a;
        join(a, synthRoom(0.8f));
        join(a, synthSpeech(1.6f));
        const double speechEnd = 0.8 + 1.6;
        join(a, synthRoom(2.9f)); // 2.9 s of silence: must NOT fire yet
        const double early = feedUntilReady(vad, a, 0.0);
        R.check(early < 0, "VAD does not finalize after only 2.9 s of silence",
                "fired at " + std::to_string(early - speechEnd) + " s after speech");
        const double late  = feedUntilReady(vad, synthRoom(0.6f), speechEnd + 2.9);
        const double after = late - speechEnd;
        R.check(late > 0 && after >= 2.95 && after <= 3.25, "VAD finalizes ~3.0 s after the last word",
                late < 0 ? "never fired" : "fired " + std::to_string(after) + " s after speech end");
        R.check(vad.hasUtterance(), "VAD hands the utterance to the transcriber");
        if (vad.hasUtterance()) {
            const auto u     = vad.takeUtterance();
            const double sec = static_cast<double>(u.size()) / cfg.sampleRate;
            R.check(sec > 1.5 && sec < 3.2, "utterance audio is trimmed (speech + short tail, not 3 s of silence)",
                    "length " + std::to_string(sec) + " s");
        }
    }
    { // a pause inside a sentence (1.5 s) must not split it
        voice::VadSegmenter vad(cfg);
        std::vector<float> a;
        join(a, synthRoom(0.8f));
        join(a, synthSpeech(1.2f));
        join(a, synthRoom(1.5f));
        join(a, synthSpeech(1.2f));
        join(a, synthRoom(3.4f));
        int utterances     = 0;
        double longest     = 0;
        const size_t slice = 160;
        for (size_t i = 0; i < a.size(); i += slice) {
            vad.feed(a.data() + i, std::min(slice, a.size() - i));
            while (vad.hasUtterance()) {
                ++utterances;
                longest = std::max(longest, static_cast<double>(vad.takeUtterance().size()) / cfg.sampleRate);
            }
        }
        R.check(utterances == 1 && longest > 3.4,
                "a 1.5 s thinking pause does not cut the sentence (one utterance, both halves)",
                "utterances=" + std::to_string(utterances) + " longest=" + std::to_string(longest) + " s");
    }
    { // countdown ring used by the HUD
        voice::VadSegmenter vad(cfg);
        std::vector<float> a;
        join(a, synthRoom(0.8f));
        join(a, synthSpeech(1.4f));
        join(a, synthRoom(1.5f));
        feedUntilReady(vad, a, 0.0);
        const float rem = vad.silenceRemainingSec();
        R.check(rem > 1.0f && rem < 2.0f, "HUD countdown shows ~1.5 s left after 1.5 s of silence",
                "remaining " + std::to_string(rem) + " s");
    }
    { // room noise alone never starts an utterance
        voice::VadSegmenter vad(cfg);
        const double t = feedUntilReady(vad, synthRoom(12.0f), 0.0);
        R.check(t < 0 && !vad.hasUtterance(), "room noise alone never triggers an utterance");
    }
    { // muted (SWAN is speaking): the microphone is ignored
        voice::VadSegmenter vad(cfg);
        vad.setMuted(true);
        std::vector<float> a;
        join(a, synthSpeech(2.0f));
        join(a, synthRoom(4.0f));
        const double t = feedUntilReady(vad, a, 0.0);
        R.check(t < 0 && !vad.hasUtterance(), "VAD ignores audio while SWAN is speaking (no self-hearing)");
    }
}

// ---------------------------------------------------------------------------------------------------------------------
//  Gemini diagnostics + key sanitising (pure logic)
// ---------------------------------------------------------------------------------------------------------------------
inline void runDiagSuite(Reporter& R) {
    using namespace swan::ai;
    R.check(classifyHttp(400, "API key not valid. Please pass a valid API key.") == ErrorKind::InvalidKey,
            "HTTP 400 'API key not valid' -> invalid key");
    R.check(classifyHttp(403, "The caller does not have permission") == ErrorKind::PermissionDenied,
            "HTTP 403 -> permission denied");
    R.check(classifyHttp(403, "API key expired. Please renew the API key.") == ErrorKind::InvalidKey,
            "HTTP 403 'API key expired' -> invalid key");
    R.check(classifyHttp(400, "User location is not supported for the API use.") == ErrorKind::Blocked,
            "HTTP 400 location -> region block");
    R.check(classifyHttp(429, "Resource has been exhausted (e.g. check quota).") == ErrorKind::Quota,
            "HTTP 429 -> quota");
    R.check(classifyHttp(503, "The model is overloaded.") == ErrorKind::Server, "HTTP 503 -> server busy");
    R.check(classifyHttp(404, "models/foo is not found") == ErrorKind::NoModel, "HTTP 404 -> model unavailable");
    R.check(errorMessage(ErrorKind::InvalidKey, 1) != errorMessage(ErrorKind::Network, 1),
            "invalid-key and network errors have different Egyptian-Arabic messages");
    R.check(errorMessage(ErrorKind::Quota, 0) != errorMessage(ErrorKind::Quota, 1),
            "error messages exist in both English and Arabic");

    const std::string good = "AIzaSyA1234567890abcdefghijklmnopqrstu";
    R.check(sanitizeKey(good + "\r\n") == good, "key file with trailing CRLF is accepted");
    R.check(sanitizeKey("\"" + good + "\"") == good, "key pasted with quotes is accepted");
    R.check(sanitizeKey("GEMINI_API_KEY=" + good) == good, "'GEMINI_API_KEY=...' line is accepted");
    R.check(sanitizeKey("\xEF\xBB\xBF  " + good + "  \n# my key") == good,
            "key file with BOM, spaces and a comment line is accepted");
    R.check(sanitizeKey("hello").empty(), "junk text is rejected as a key");
    R.check(sanitizeKey("this is definitely not an api key !!!!!!!!!!!!!!!!!").empty(),
            "sentence is rejected as a key");
}

} // namespace swan::test
