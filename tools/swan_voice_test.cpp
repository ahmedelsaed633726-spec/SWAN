// ============================================================================
//  swan_voice_test.cpp  -  Project SWAN : voice pipeline self-test
//
//    swan_voice_test.exe            offline tests (no network, no speakers, no microphone) - used by ctest
//    swan_voice_test.exe --live     + online check with YOUR real key: auth ping, Gemini TTS for Female (Salma)
//                                   and Male (Shakir) in Arabic + English, and a TTS -> STT round trip
//    swan_voice_test.exe --live --play   same, and the voices are also played through the speakers
//
//  Exit code = number of failed checks (0 = all good).
// ============================================================================
#include "SwanVoice.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace swan;
using voice::VoiceGender;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                                                               \
    do {                                                                                                          \
        if (cond)                                                                                                 \
            ++g_pass;                                                                                             \
        else {                                                                                                    \
            ++g_fail;                                                                                             \
            std::printf("  FAIL  %s:%d  %s\n", __FILE__, __LINE__, #cond);                                        \
        }                                                                                                         \
    } while (0)
#define SECTION(name) std::printf("\n== %s\n", name)

// synthetic keys with the exact real-world lengths (NOT real keys)
static std::string fakeAIza() {
    return "AIza" + std::string(35, 'x') + "";
} // 39 chars
static std::string fakeAQ() {
    return "AQ." + std::string("Ab8RN6") + std::string(44, 'q');
} // 53 chars

static void writeBytes(const std::filesystem::path& p, const std::string& s) {
    std::ofstream o(p, std::ios::binary);
    o.write(s.data(), static_cast<std::streamsize>(s.size()));
}
static std::string utf16le(const std::string& ascii, bool bom = true) {
    std::string o;
    if (bom)
        o += "\xFF\xFE";
    for (char c : ascii) {
        o.push_back(c);
        o.push_back('\0');
    }
    return o;
}

// ---------------------------------------------------------------------------------------------
static void testKeys(const std::filesystem::path& dir) {
    SECTION("API keys: AIza (39) and AQ. (53)");
    CHECK(fakeAIza().size() == 39);
    CHECK(fakeAQ().size() == 53);
    CHECK(ai::sanitizeKey(fakeAIza()) == fakeAIza());
    CHECK(ai::sanitizeKey(fakeAQ()) == fakeAQ());
    CHECK(ai::checkKey(fakeAIza()).kind == "AIza");
    CHECK(ai::checkKey(fakeAQ()).kind == "AQ.");
    CHECK(ai::sanitizeKey("  \"" + fakeAQ() + "\"\r\n") == fakeAQ());            // quotes + CRLF
    CHECK(ai::sanitizeKey("GEMINI_API_KEY=" + fakeAIza() + "\n") == fakeAIza()); // .env style
    CHECK(ai::sanitizeKey("export GOOGLE_API_KEY='" + fakeAQ() + "'") == fakeAQ());
    CHECK(ai::sanitizeKey("\xEF\xBB\xBF" + fakeAIza()) == fakeAIza()); // UTF-8 BOM
    CHECK(ai::sanitizeKey(utf16le(fakeAQ())) == fakeAQ());             // PowerShell 5 '>' (UTF-16LE + BOM)
    CHECK(ai::sanitizeKey(fakeAIza().substr(0, 20) + "\xE2\x80\x8B" + fakeAIza().substr(20)) ==
          fakeAIza()); // zero-width space hidden in a copied key is removed
    CHECK(ai::sanitizeKey("").empty());
    CHECK(ai::sanitizeKey("hello world").empty());
    CHECK(ai::sanitizeKey(fakeAIza().substr(0, 30)).empty()); // truncated paste
    CHECK(!ai::checkKey(fakeAIza().substr(0, 30)).problem.empty());

    SECTION("API keys: load()/save() from %LOCALAPPDATA%\\SWAN files and environment");
    auto& g = ai::Gemini();
    SetEnvironmentVariableW(L"GEMINI_API_KEY", nullptr);
    SetEnvironmentVariableW(L"GOOGLE_API_KEY", nullptr);
    g.clearKey();
    CHECK(!g.hasKey());

    writeBytes(dir / L"gemini_key.txt", utf16le(fakeAQ())); // plain text file, UTF-16
    CHECK(g.load());
    CHECK(g.hasKey() && g.keyKind() == "AQ.");
    CHECK(g.lastLoadSource() == "gemini_key.txt");
    std::filesystem::remove(dir / L"gemini_key.txt");

    // load() migrated the key into the DPAPI file: a fresh process would find it there
    g.setKey(fakeAIza(), /*persist=*/false); // pretend memory was lost...
    g.clearKey();                            // ...and clear everything in memory
    CHECK(!g.hasKey());
    CHECK(g.save(fakeAIza())); // save() = DPAPI gemini.key
    CHECK(g.hasKey() && g.keyKind() == "AIza");
    CHECK(g.setKey("") == false && g.hasKey());                   // empty input must NOT wipe the key
    CHECK(g.save("not a key") == false && g.keyKind() == "AIza"); // junk must not replace a good key
    CHECK(g.load() && g.lastLoadSource() == "gemini.key" &&
          g.keyKind() == "AIza"); // reload (mid-session) keeps working

    writeBytes(dir / L"gemini_key.enc", "garbage-not-a-key"); // corrupt .enc is skipped, not fatal
    CHECK(g.load() && g.hasKey());
    std::filesystem::remove(dir / L"gemini_key.enc");

    g.clearKey();
    SetEnvironmentVariableW(L"GEMINI_API_KEY", util::fromUtf8(fakeAQ()).c_str());
    CHECK(g.load() && g.keyKind() == "AQ." && g.lastLoadSource() == "GEMINI_API_KEY");
    SetEnvironmentVariableW(L"GEMINI_API_KEY", nullptr);
    CHECK(g.load() && g.hasKey()); // env gone, key stays in memory (no mid-session drop)
    CHECK(g.maskedKey().find(fakeAQ().substr(10, 20)) == std::string::npos); // masked key never shows the middle
    g.clearKey();
}

// ---------------------------------------------------------------------------------------------
static uint32_t rd32(const std::vector<uint8_t>& w, size_t o) {
    return w[o] | (w[o + 1] << 8) | (w[o + 2] << 16) | (static_cast<uint32_t>(w[o + 3]) << 24);
}
static uint16_t rd16(const std::vector<uint8_t>& w, size_t o) {
    return static_cast<uint16_t>(w[o] | (w[o + 1] << 8));
}

static void checkWavHeader(const std::vector<uint8_t>& w, size_t expectDataBytes) {
    CHECK(w.size() == 44 + expectDataBytes);
    CHECK(std::memcmp(&w[0], "RIFF", 4) == 0 && std::memcmp(&w[8], "WAVEfmt ", 8) == 0 &&
          std::memcmp(&w[36], "data", 4) == 0);
    CHECK(rd32(w, 4) == 36 + expectDataBytes);
    CHECK(rd32(w, 16) == 16 && rd16(w, 20) == 1 && rd16(w, 22) == 1); // PCM, mono
    CHECK(rd32(w, 24) == 16000 && rd32(w, 28) == 32000);              // 16 kHz
    CHECK(rd16(w, 32) == 2 && rd16(w, 34) == 16);
    CHECK(rd32(w, 40) == expectDataBytes);
}

static void testWav() {
    SECTION("PCM WAV for Gemini STT: short / empty / quiet buffers");
    const size_t minBytes = 16000 * 8 / 10 * 2;               // 0.8 s floor
    checkWavHeader(ai::sttWavFromFloat({}, 16000), minBytes); // empty buffer is still a valid WAV
    checkWavHeader(ai::sttWavFromFloat(std::vector<float>(1, 0.5f), 16000), minBytes); // 1 sample
    checkWavHeader(ai::sttWavFromFloat(std::vector<float>(4800, 0.3f), 16000),
                   minBytes);                                                           // 300 ms = one short word
    checkWavHeader(ai::sttWavFromFloat(std::vector<float>(32000, 0.3f), 16000), 64000); // 2 s untouched length
    checkWavHeader(ai::wavFromFloat(std::vector<float>(100, 0.1f), 16000), 200);        // raw writer unchanged

    std::vector<float> quiet(16000, 0.0f);
    for (size_t i = 0; i < quiet.size(); ++i)
        quiet[i] = 0.05f * std::sin(i * 0.1f);
    const auto wq = ai::sttWavFromFloat(quiet, 16000);
    int16_t peak  = 0;
    for (size_t i = 44; i + 1 < wq.size(); i += 2)
        peak = std::max<int16_t>(peak, std::abs(static_cast<int16_t>(wq[i] | (wq[i + 1] << 8))));
    CHECK(peak > 12000 && peak < 20000); // lifted from 0.05 to ~0.5 (x8 cap -> 0.4)

    std::vector<float> clip = {2.0f, -2.0f};
    const auto wc           = ai::wavFromFloat(clip, 16000);
    CHECK(static_cast<int16_t>(wc[44] | (wc[45] << 8)) == 32767); // clipping is clamped, never wraps
}

// ---------------------------------------------------------------------------------------------
static std::vector<float> tone(float sec, float amp, float hz = 220.0f) {
    std::vector<float> v(static_cast<size_t>(sec * 16000));
    for (size_t i = 0; i < v.size(); ++i)
        v[i] = amp * std::sin(2.0f * 3.14159265f * hz * static_cast<float>(i) / 16000.0f);
    return v;
}
static std::vector<float> hiss(float sec, float amp) {
    std::vector<float> v(static_cast<size_t>(sec * 16000));
    uint32_t x = 12345;
    for (auto& s : v) {
        x = x * 1664525u + 1013904223u;
        s = amp * (static_cast<float>((x >> 8) & 0xFFFF) / 32768.0f - 1.0f);
    }
    return v;
}
static void feed(voice::VadSegmenter& v, const std::vector<float>& s) {
    v.feed(s.data(), s.size());
}

static void testVad() {
    SECTION("VAD: one-word commands are captured, not clipped, and the loop resets cleanly");
    const auto cfg = voice::tunedCallConfig();
    CHECK(cfg.silenceTimeoutSec <= 1.5f && cfg.preRollMs >= 500 && cfg.startSpeechMs <= 60 &&
          cfg.minUtteranceMs <= 200);

    voice::VadSegmenter v(cfg);
    feed(v, hiss(0.6f, 0.001f)); // calibration on room noise
    CHECK(!v.hasUtterance());
    feed(v, tone(0.30f, 0.20f)); // ONE short word (~300 ms)
    feed(v, hiss(1.6f, 0.001f)); // longer than the hang time
    CHECK(v.hasUtterance());
    auto u = v.takeUtterance();
    CHECK(u.size() >= static_cast<size_t>(0.30f * 16000));
    CHECK(u.size() < 16000 * 3); // trailing silence trimmed
    CHECK(!v.hasUtterance());

    // after SWAN spoke: softReset keeps the noise floor, so the very next word is heard immediately (no blind
    // window)
    v.setMuted(true);
    feed(v, tone(1.0f, 0.5f)); // SWAN's own voice while muted: ignored
    v.softReset();
    v.setMuted(false);
    CHECK(v.state() == voice::VadState::Idle);
    CHECK(!v.hasUtterance());
    feed(v, tone(0.25f, 0.2f));
    feed(v, hiss(1.6f, 0.001f));
    CHECK(v.hasUtterance());
    v.takeUtterance();

    // pre-roll: speech preceded by 300 ms of low noise keeps part of that lead-in (first syllable not clipped)
    voice::VadSegmenter w(cfg);
    feed(w, hiss(0.6f, 0.001f));
    feed(w, hiss(0.30f, 0.001f));
    feed(w, tone(0.5f, 0.25f));
    feed(w, hiss(1.6f, 0.001f));
    CHECK(w.hasUtterance());
    CHECK(w.takeUtterance().size() >= static_cast<size_t>((0.5f + 0.25f) * 16000));

    // a 40 ms click is not an utterance
    voice::VadSegmenter c(cfg);
    feed(c, hiss(0.6f, 0.001f));
    feed(c, tone(0.04f, 0.5f));
    feed(c, hiss(1.6f, 0.001f));
    CHECK(!c.hasUtterance());

    // default VadConfig (used by the older vad unit tests) is untouched
    voice::VadConfig d;
    CHECK(d.silenceTimeoutSec == 4.0f && d.minUtteranceMs == 400);
}

// ---------------------------------------------------------------------------------------------
static void testTextHelpers() {
    SECTION("speech text helpers");
    CHECK(voice::VoiceEngine::speechClean("**Hi**  there\n see https://x.y/z ok") == "Hi there see ok");
    const std::string ar = "أهلاً بيك يا معلم. عامل إيه النهارده؟ تمام كده!";
    const auto one       = voice::VoiceEngine::splitForSpeech(ar);
    CHECK(one.size() == 1 && one[0] == ar); // short reply = ONE tts request (free tier = 2/min)
    std::string longText;
    for (int i = 0; i < 40; ++i)
        longText += "هذه جملة طويلة نسبيا للاختبار رقم " + std::to_string(i) + ". ";
    const auto parts = voice::VoiceEngine::splitForSpeech(longText, 300);
    CHECK(parts.size() > 3);
    bool small = true;
    for (const auto& p : parts)
        small = small && p.size() <= 300 + 8;
    CHECK(small);
}

// ---------------------------------------------------------------------------------------------
struct Fake {
    std::mutex mu;
    std::vector<std::string> synthVoices, synthGemini;
    std::atomic<int> played{0};
    std::atomic<int> playMs{20};
};
static void installFakes(Fake& f) {
    auto& v = voice::Voice();
    v.setSynthesizer([&f](const std::string&, intent::Style, const voice::VoiceProfile& vp,
                          std::vector<int16_t>& pcm, uint32_t& rate, std::string&) {
        {
            std::lock_guard<std::mutex> lk(f.mu);
            f.synthVoices.push_back(vp.name);
            f.synthGemini.push_back(vp.geminiVoice);
        }
        rate = 24000;
        pcm.assign(2400, 8000);
        return true;
    });
    v.setPlayer([&f](const std::vector<int16_t>& pcm, uint32_t, const std::function<bool()>& cancelled) {
        if (pcm.empty())
            return false;
        for (int t = 0; t < f.playMs && !cancelled(); t += 5)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ++f.played;
        return true;
    });
}

static void testVoiceSwitching(const std::filesystem::path&) {
    SECTION("TTS: Female (Salma) <-> Male (Shakir) switching never silences the player");
    auto& v = voice::Voice();
    CHECK(std::string(voice::profileFor(VoiceGender::Female).name) == "Salma" &&
          std::string(voice::profileFor(VoiceGender::Female).geminiVoice) == "Kore");
    CHECK(std::string(voice::profileFor(VoiceGender::Male).name) == "Shakir" &&
          std::string(voice::profileFor(VoiceGender::Male).geminiVoice) == "Charon");
    CHECK(voice::profileFor(VoiceGender::Male).male && !voice::profileFor(VoiceGender::Female).male);

    Fake f;
    installFakes(f);
    v.setVoiceGender(VoiceGender::Female);
    CHECK(!v.speakingNow());

    const VoiceGender order[] = {VoiceGender::Female, VoiceGender::Male, VoiceGender::Female,
                                 VoiceGender::Male,   VoiceGender::Male, VoiceGender::Female};
    int expected              = 0;
    for (VoiceGender g : order) {
        v.setVoiceGender(g);
        CHECK(v.voiceGender() == g);
        v.speak("أهلاً، أنا سوان. إزيك؟", intent::Style::Egyptian);
        CHECK(v.waitUntilSilent(3000)); // state returns to idle after every reply
        ++expected;
        CHECK(f.played == expected); // audio was produced EVERY time
        CHECK(!v.speakingNow());
        CHECK(v.lastVoiceUsed() == voice::profileFor(g).name); // UI selection == synthesizer voice
    }
    CHECK(f.synthVoices.size() == 6);
    CHECK(f.synthVoices[0] == "Salma" && f.synthVoices[1] == "Shakir" && f.synthVoices[2] == "Salma" &&
          f.synthVoices[3] == "Shakir");
    CHECK(f.synthGemini[1] == "Charon" && f.synthGemini[2] == "Kore");

    // English as well
    v.setVoiceGender(VoiceGender::Male);
    v.speak("Hello, this is SWAN.", intent::Style::English);
    CHECK(v.waitUntilSilent(3000) && f.played == expected + 1);
    ++expected;

    // REGRESSION 1: the old code left stopSpeaking_/wantStop_ = true after a call ended -> every later reply was
    // cut to ~0 ms
    v.stopCall();
    v.cancelSpeech();
    v.speak("بعد إنهاء المكالمة", intent::Style::Egyptian);
    CHECK(v.waitUntilSilent(3000) && f.played == expected + 1);
    ++expected;
    v.shutdown(); // app shutdown, then a new session must still speak
    v.speak("after shutdown", intent::Style::English);
    CHECK(v.waitUntilSilent(3000) && f.played == expected + 1);
    ++expected;

    // REGRESSION 2: switch voice WHILE speaking: the newest reply must still be heard with the new voice
    f.playMs = 400;
    v.setVoiceGender(VoiceGender::Female);
    v.speak("first long reply", intent::Style::English);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    v.setVoiceGender(VoiceGender::Male);
    v.speak("second reply", intent::Style::English);
    CHECK(v.waitUntilSilent(5000));
    CHECK(v.lastVoiceUsed() == "Shakir");
    CHECK(f.played >= expected + 1);
    expected = f.played;
    f.playMs = 20;

    // rapid fire
    for (int i = 0; i < 8; ++i) {
        v.setVoiceGender((i & 1) ? VoiceGender::Male : VoiceGender::Female);
        v.speak("reply " + std::to_string(i), intent::Style::English);
    }
    CHECK(v.waitUntilSilent(8000));
    CHECK(f.played > expected);
    CHECK(!v.speakingNow());

    SECTION("voice choice is remembered");
    v.setVoiceGender(VoiceGender::Male, true);
    v.setVoiceGender(VoiceGender::Female, false);
    v.loadPreferences();
    CHECK(v.voiceGender() == VoiceGender::Male);
    v.setVoiceGender(VoiceGender::Female, true);
    v.setVoiceGender(VoiceGender::Male, false);
    v.loadPreferences();
    CHECK(v.voiceGender() == VoiceGender::Female);

    v.setSynthesizer({});
    v.setPlayer({});
}

static void testStrictOnlineStt() {
    SECTION("STT is strictly online: no key / no network => clear error, never invented text");
    ai::Gemini().clearKey();
    std::string text = "stale", err;
    const bool ok    = voice::Voice().transcribePcm(tone(0.5f, 0.2f), text, err);
    CHECK(!ok);
    CHECK(text.empty()); // nothing injected
    CHECK(err.find("key") != std::string::npos);
    std::string en, ar;
    CHECK(!voice::Voice().startCall(&en, &ar)); // cannot start a call without a key
    CHECK(en.find("API key") != std::string::npos && !ar.empty());
}

// ---------------------------------------------------------------------------------------------
static std::vector<float> to16k(const std::vector<int16_t>& pcm, uint32_t rate) {
    std::vector<float> o;
    const double step = static_cast<double>(rate) / 16000.0;
    for (double p = 0; p + 1 < pcm.size(); p += step)
        o.push_back(pcm[static_cast<size_t>(p)] / 32768.0f);
    return o;
}

static void testLive(bool play) {
    SECTION("LIVE: real Gemini key, real TTS (Female + Male), TTS -> STT round trip");
    util::dataDirOverride().clear(); // use the real %LOCALAPPDATA%\SWAN
    auto& g = ai::Gemini();
    g.load();
    if (!g.hasKey()) {
        std::printf(
            "  FAIL  no Gemini key found (gemini.key / gemini_key.txt / GEMINI_API_KEY) - cannot run --live\n");
        ++g_fail;
        return;
    }
    std::printf("  key: %s (%s) from %s, text model %s\n", g.maskedKey().c_str(), g.keyKind().c_str(),
                g.lastLoadSource().c_str(), g.textModel.c_str());
    const auto ping = g.ping();
    std::printf("  auth ping: %s\n", ping.ok ? "OK" : ping.error.c_str());
    CHECK(ping.ok);
    if (!ping.ok)
        return;

    auto& v = voice::Voice();
    struct Case {
        VoiceGender g;
        const char* text;
        intent::Style st;
    };
    const Case cases[] = {
        {VoiceGender::Female, "أهلاً بيك يا معلم، أنا سوان. تحب أفتحلك إيه؟", intent::Style::Egyptian},
        {VoiceGender::Male, "أهلاً بيك يا معلم، أنا سوان. تحب أفتحلك إيه؟", intent::Style::Egyptian},
        {VoiceGender::Female, "Hello, this is SWAN. How can I help you today?", intent::Style::English},
        {VoiceGender::Male, "Hello, this is SWAN. How can I help you today?", intent::Style::English}};
    for (const auto& c : cases) {
        std::vector<int16_t> pcm;
        uint32_t rate = 0;
        std::string err;
        const auto vp = voice::profileFor(c.g);
        const bool ok = v.synthesize(c.text, c.st, vp, pcm, rate, err);
        std::printf("  TTS %-6s %-8s : %s (%zu samples @ %u Hz) %s\n", vp.name,
                    c.st == intent::Style::English ? "English" : "Arabic", ok ? "OK" : "FAILED", pcm.size(), rate,
                    ok ? "" : err.c_str());
        CHECK(ok && pcm.size() > rate / 2);
        if (!ok)
            continue;
        if (play) {
            v.setVoiceGender(c.g, false);
            v.speak(c.text, c.st);
            CHECK(v.waitUntilSilent(60000));
        }
        std::string text, serr;
        const bool sok = v.transcribePcm(to16k(pcm, rate), text, serr);
        std::printf("  STT round trip: %s -> \"%s\"%s\n", sok ? "OK" : "FAILED", text.c_str(),
                    sok ? "" : (" (" + serr + ")").c_str());
        CHECK(sok && !text.empty());
        std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // be kind to free-tier requests-per-minute
    }
}

int main(int argc, char** argv) {
    bool live = false, play = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--live"))
            live = true;
        if (!std::strcmp(argv[i], "--play"))
            play = true;
    }
    const auto dir =
        std::filesystem::temp_directory_path() / (L"swan_voice_test_" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    util::dataDirOverride() = dir; // never touches the real key / prefs

    testKeys(dir);
    testWav();
    testVad();
    testTextHelpers();
    testVoiceSwitching(dir);
    testStrictOnlineStt();
    if (live)
        testLive(play);

    voice::Voice().shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::printf("\n%d passed, %d failed%s\n", g_pass, g_fail,
                live ? "" : "   (run with --live for the online check)");
    return g_fail;
}
