// ============================================================================
//  SwanVoice.h  -  Project SWAN : hands-free voice call (mic -> VAD -> Whisper -> agent -> TTS)
//
//  What changed in this version
//   * Speech-to-text runs through swan::local_engine::WhisperRuntime: a resident whisper-server.exe
//     (model stays in RAM, Silero VAD, replies in ~1 s) with automatic fallback to whisper-cli.exe.
//   * Transcription is cancellable: pressing End / Alt+X never freezes the UI any more, and a timed-out
//     whisper process is killed instead of leaking.
//   * Self-healing, no "mic test" button: the Windows mic level is raised automatically when it is muted / too
//     low, a dead capture device is restarted by a watchdog, and a failing speech engine is restarted.
//   * Live speech subtitle (thread-safe): liveSubtitle() / liveSubtitleVersion() / setLiveSubtitleCallback().
//   * Global hotkey Alt+X (RegisterHotKey on its own message thread) toggles the call from anywhere in Windows.
//   * Voice gender is 100 % controlled by Settings: every TTS path (Gemini voice, Windows voice, web voice) is
//     gender-strict and none of them ever falls back to the opposite gender.
//
//  Save as UTF-8 with BOM (MSVC).
// ============================================================================
#pragma once

#include "SwanGemini.h"
#include "SwanIntent.h"
#include "SwanLicense.h"
#include "SwanVad.h"

#include "miniaudio.h"
#include "SwanLocalEngine.h"

#include <atomic>
#include <chrono>
#include <cctype>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace swan::voice {

enum class CallState : uint8_t { Off, Listening, Hearing, Transcribing, Thinking, Speaking, QuotaExhausted };

enum class VoiceGender : uint8_t { Female = 0, Male = 1 };

struct VoiceProfile {
    const char* name;
    const char* geminiVoice;
    bool male;
};
inline VoiceProfile profileFor(VoiceGender g) {
    static const VoiceProfile female{"Salma", "Kore", false};
    static const VoiceProfile male{"Shakir", "Charon", true};
    return g == VoiceGender::Male ? male : female;
}

// Mic / VAD tuning for the hands-free call: long pre-roll + tail so the first and last syllable are never cut.
inline VadConfig voiceVadConfig() {
    VadConfig c  = tunedCallConfig();
    c.preRollMs  = 700;
    c.tailKeepMs = 500;
    return c;
}

class VoiceEngine {
  public:
    using Handler     = std::function<std::string(const std::string& transcript, intent::Style style)>;
    using Notifier    = std::function<void(const std::string& en, const std::string& ar, intent::Style style)>;
    using Synthesizer = std::function<bool(const std::string& text, intent::Style, const VoiceProfile&,
                                           std::vector<int16_t>& pcm, uint32_t& rate, std::string& err)>;
    using Player      = std::function<bool(const std::vector<int16_t>& pcm, uint32_t rate,
                                           const std::function<bool()>& cancelled)>;
    // Called from the voice threads (NOT the UI thread) whenever the live subtitle changes. Keep it short /
    // thread-safe, or simply poll liveSubtitleVersion() from the UI thread.
    using SubtitleCallback = std::function<void(const std::string& text, bool isFinal)>;

    static VoiceEngine& instance() {
        static VoiceEngine v;
        return v;
    }
    VoiceEngine(const VoiceEngine&)            = delete;
    VoiceEngine& operator=(const VoiceEngine&) = delete;
    ~VoiceEngine() { shutdown(); }

    void setHandler(Handler h) {
        std::lock_guard<std::mutex> lk(mu_);
        handler_ = std::move(h);
    }
    void setNotifier(Notifier n) {
        std::lock_guard<std::mutex> lk(mu_);
        notifier_ = std::move(n);
    }
    void setSynthesizer(Synthesizer s) {
        std::lock_guard<std::mutex> lk(mu_);
        synth_ = std::move(s);
    }
    void setPlayer(Player p) {
        std::lock_guard<std::mutex> lk(mu_);
        player_ = std::move(p);
    }
    void setLiveSubtitleCallback(SubtitleCallback cb) {
        std::lock_guard<std::mutex> lk(liveMu_);
        subtitleCb_ = std::move(cb);
    }

    // ---- voice gender: the ONLY source of truth is the Settings radio buttons
    // ------------------------------------------
    VoiceGender voiceGender() const { return static_cast<VoiceGender>(gender_.load()); }
    VoiceProfile voiceProfile() const { return profileFor(voiceGender()); }
    void setVoiceGender(VoiceGender g, bool persist = true) {
        const uint8_t old                 = gender_.exchange(static_cast<uint8_t>(g));
        swan::local_engine::g_isMaleVoice = (g == VoiceGender::Male);
        if (persist)
            savePreferences(); // voice_prefs.txt is written immediately
        if (old != static_cast<uint8_t>(g))
            cancelSpeech(); // stop speaking in the old voice; the next sentence uses the new one
    }
    void loadPreferences() {
        std::vector<uint8_t> bytes;
        if (util::readWholeFile(util::dataDir() / L"voice_prefs.txt", bytes, 1024)) {
            std::string s(bytes.begin(), bytes.end());
            for (char& c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const bool female = s.find("female") != std::string::npos;
            gender_           = static_cast<uint8_t>(female ? VoiceGender::Female : VoiceGender::Male);
            swan::local_engine::g_isMaleVoice = !female;
        }
        startBackgroundServices();
    }
    void savePreferences() const {
        const std::string s = voiceGender() == VoiceGender::Male ? "gender=male\n" : "gender=female\n";
        util::atomicWriteFile(util::dataDir() / L"voice_prefs.txt", std::vector<uint8_t>(s.begin(), s.end()));
    }

    // Registers Alt+X at start-up; Whisper starts on-demand when a voice call begins to save RAM.
    void startBackgroundServices() { startGlobalHotkey(); }

    // ---- Alt+X global hotkey
    // ---------------------------------------------------------------------------------------------
    void startGlobalHotkey() {
        std::lock_guard<std::mutex> lk(hotkeyMu_);
        if (hotkeyThread_.joinable())
            return;
        hotkeyStop_   = false;
        hotkeyThread_ = std::thread([this] { hotkeyLoop(); });
    }
    void stopGlobalHotkey() {
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(hotkeyMu_);
            hotkeyStop_ = true;
            t           = std::move(hotkeyThread_);
        }
        if (t.joinable())
            t.join();
        hotkeyOk_ = false;
    }
    bool hotkeyActive() const { return hotkeyOk_.load(); }
    void setHotkeyBeep(bool on) { hotkeyBeep_ = on; }

    // Start the call, or stop it if it is running (what Alt+X does). Safe to call from any thread.
    void toggleCall() {
        if (inCall_.load()) {
            stopCall();
            if (hotkeyBeep_)
                Beep(700, 60);
            return;
        }
        std::string en, ar;
        if (startCall(&en, &ar)) {
            if (hotkeyBeep_)
                Beep(1100, 60);
        } else {
            setError(!en.empty() ? en : "Voice could not start.");
        }
    }

    bool startCall(std::string* errorEn = nullptr, std::string* errorAr = nullptr) {
        std::lock_guard<std::mutex> ctl(ctlMu_);
        if (inCall_)
            return true;
        joinWorkerLocked();
        if (!ai::Gemini().hasKey() && !swan::local_engine::hasWhisperEngine()) {
            const std::string en = "Voice needs a Gemini API key or the local Whisper engine (D:\\swan\\whisper).";
            setError(en);
            if (errorEn)
                *errorEn = en;
            if (errorAr)
                *errorAr = "الصوت محتاج مفتاح Gemini أو محرك Whisper المحلي (D:\\swan\\whisper).";
            return false;
        }
        if (Licenses().voiceSecondsRemainingToday() == 0) {
            if (errorEn)
                *errorEn = "You've used today's 5 free voice minutes. Upgrade to SWAN Pro for unlimited calls.";
            if (errorAr)
                *errorAr = "خلصت الـ 5 دقايق المجانية النهارده. رقّي لـ SWAN Pro عشان مكالمات بلا حدود.";
            state_ = CallState::QuotaExhausted;
            return false;
        }
        std::string err;
        if (!startMic(err)) {
            setError(err);
            if (errorEn)
                *errorEn = err;
            if (errorAr)
                *errorAr = "مفيش ميكروفون شغال. اتأكد من إعدادات الخصوصية للميكروفون في ويندوز.";
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(speechQueueMu_);
            speechQueue_.clear();
        }
        clearError();
        setSubtitle("", true);
        failStreak_ = quietStreak_ = 0;
        wantStop_                  = false;
        inCall_                    = true;
        state_                     = CallState::Listening;
        partialRun_                = true;
        worker_                    = std::thread([this] { workerLoop(); });
        partialThread_             = std::thread([this] { partialLoop(); });
        return true;
    }

    void stopCall() {
        wantStop_ = true;
        cancelSpeech();
        if (std::this_thread::get_id() == workerId_)
            return;
        std::lock_guard<std::mutex> ctl(ctlMu_);
        joinWorkerLocked();
        swan::local_engine::WhisperRuntime::get()
            .shutdown(); // hands-free is off: terminate whisper-server and free RAM immediately
    }

    void shutdown() {
        shuttingDown_ = true;
        wantStop_     = true;
        cancelSpeech();
        stopGlobalHotkey();
        {
            std::lock_guard<std::mutex> ctl(ctlMu_);
            joinWorkerLocked();
        }
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(speakMu_);
            t = std::move(speakThread_);
        }
        if (t.joinable())
            t.join();
        swan::local_engine::WhisperRuntime::get().shutdown();
        shuttingDown_ = false;
    }

    void cancelSpeech() { ++speakGen_; }

    void speak(const std::string& text, intent::Style style) {
        if (text.empty())
            return;
        if (inCall_ && !wantStop_) {
            std::lock_guard<std::mutex> lk(speechQueueMu_);
            speechQueue_.push_back({text, style});
            return;
        }
        std::lock_guard<std::mutex> lk(speakMu_);
        cancelSpeech();
        if (speakThread_.joinable())
            speakThread_.join();
        ++speakJobs_;
        speakThread_ = std::thread([this, text, style] {
            try {
                speakBlocking(text, style, /*vad=*/false);
            } catch (...) {
                setError("Could not speak the reply (internal error).");
            }
            --speakJobs_;
        });
    }

    bool waitUntilSilent(unsigned timeoutMs) const {
        const auto t0 = std::chrono::steady_clock::now();
        while (speakJobs_ > 0 || ttsActive_) {
            if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(timeoutMs))
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return true;
    }

    // ---- speech-to-text
    // ------------------------------------------------------------------------------------------------- Detailed
    // result (used by the call loop). Local Whisper first; Gemini only if Whisper is missing or failed.
    swan::local_engine::SttResult transcribeDetailed(const std::vector<float>& pcm,
                                                     const std::atomic<bool>* cancel) {
        swan::local_engine::SttResult r;
        if (swan::local_engine::hasWhisperEngine()) {
            r = swan::local_engine::WhisperRuntime::get().transcribe(pcm, false, cancel);
            if (r.ok || r.cancelled || !ai::Gemini().hasKey())
                return r;
        }
        if (!ai::Gemini().hasKey()) {
            r.err = "no speech engine (Whisper not found, no Gemini key)";
            return r;
        }
        const auto wav = ai::sttWavFromFloat(pcm, 16000);
        ai::json textPart;
        textPart["text"] = "Transcribe the speech in this audio exactly as spoken. Respond as JSON.";
        ai::json audioPart;
        audioPart["inline_data"]["mime_type"] = "audio/wav";
        audioPart["inline_data"]["data"]      = ai::base64Encode(wav.data(), wav.size());
        ai::json content;
        content["role"]  = "user";
        content["parts"] = ai::json::array({textPart, audioPart});
        ai::json body;
        body["contents"]                             = ai::json::array({content});
        body["generationConfig"]["responseMimeType"] = "application/json";
        body["generationConfig"]["responseSchema"]   = ai::json::parse(
            R"({"type":"OBJECT","properties":{"transcript":{"type":"STRING"}},"required":["transcript"]})");
        const auto g = ai::Gemini().generate(ai::Gemini().textModel, body, 25000, 1, cancel);
        if (!g.ok) {
            r.err = g.error;
            return r;
        }
        bool parsed = false;
        r.text      = parseTranscript(g.body, parsed);
        r.ok        = parsed;
        r.engine    = "gemini";
        if (!parsed)
            r.err = "unexpected response";
        return r;
    }

    bool transcribePcm(const std::vector<float>& pcm, std::string& text, std::string& err,
                       const std::atomic<bool>* cancel = nullptr) {
        const auto r = transcribeDetailed(pcm, cancel);
        text         = r.text;
        err          = r.ok ? std::string() : r.err;
        return r.ok;
    }

    // ---- text-to-speech
    // -------------------------------------------------------------------------------------------------
    bool synthesize(const std::string& text, intent::Style style, const VoiceProfile& vp,
                    std::vector<int16_t>& pcm, uint32_t& rate, std::string& err) {
        Synthesizer inj;
        {
            std::lock_guard<std::mutex> lk(mu_);
            inj = synth_;
        }
        if (inj)
            return inj(text, style, vp, pcm, rate, err);
        return synthGemini(text, style, vp, pcm, rate, err);
    }

    static std::string speechClean(const std::string& in) {
        std::string o;
        o.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            const char c = in[i];
            if (c == '*' || c == '_' || c == '#' || c == '`' || c == '~' || c == '|')
                continue;
            if (in.compare(i, 4, "http") == 0) {
                while (i < in.size() && !std::isspace(static_cast<unsigned char>(in[i])))
                    ++i;
                continue;
            }
            o.push_back(c == '\n' || c == '\r' || c == '\t' ? ' ' : c);
        }
        std::string r;
        bool sp = true;
        for (char c : o) {
            if (c == ' ') {
                if (!sp)
                    r.push_back(c);
                sp = true;
            } else {
                r.push_back(c);
                sp = false;
            }
        }
        while (!r.empty() && r.back() == ' ')
            r.pop_back();
        return r;
    }

    static std::vector<std::string> splitForSpeech(const std::string& text, size_t maxChars = 600) {
        std::vector<std::string> out;
        std::string cur;
        auto flush = [&] {
            while (!cur.empty() && cur.front() == ' ')
                cur.erase(cur.begin());
            if (!cur.empty())
                out.push_back(cur);
            cur.clear();
        };
        size_t i = 0;
        while (i < text.size()) {
            size_t e = i;
            while (e < text.size()) {
                const unsigned char c = static_cast<unsigned char>(text[e]);
                ++e;
                if (c == '.' || c == '!' || c == '?')
                    break;
                if (c == 0xD8 && e < text.size() && static_cast<unsigned char>(text[e]) == 0x9F) {
                    ++e;
                    break;
                }
            }
            std::string sent = text.substr(i, e - i);
            i                = e;
            while (sent.size() > maxChars) {
                size_t cut = sent.rfind(' ', maxChars);
                if (cut == std::string::npos || cut < maxChars / 2)
                    cut = maxChars;
                while (cut < sent.size() && (static_cast<unsigned char>(sent[cut]) & 0xC0) == 0x80)
                    ++cut;
                if (!cur.empty())
                    flush();
                cur = sent.substr(0, cut);
                flush();
                sent.erase(0, cut);
            }
            if (cur.size() + sent.size() > maxChars)
                flush();
            cur += sent;
        }
        flush();
        return out;
    }

    // ---- UI getters (thread-safe)
    // -----------------------------------------------------------------------------------------
    bool inCall() const { return inCall_; }
    CallState state() const { return state_; }
    float level() const { return vad_.level(); }
    float countdownFraction() const { return vad_.countdownFraction(); }
    float silenceRemainingSec() const { return vad_.silenceRemainingSec(); }
    bool userSpeaking() const { return vad_.speaking(); }
    float silenceTimeoutSec() const { return vad_.config().silenceTimeoutSec; }
    std::string lastTranscript() const {
        std::lock_guard<std::mutex> lk(mu_);
        return lastTranscript_;
    }
    std::string lastError() const {
        std::lock_guard<std::mutex> lk(mu_);
        return lastError_;
    }
    bool speakingNow() const { return state_ == CallState::Speaking || ttsActive_; }
    int playedCount() const { return playCount_; }
    std::string lastVoiceUsed() const {
        std::lock_guard<std::mutex> lk(mu_);
        return lastVoice_;
    }
    bool geminiTtsQuotaExhausted() const { return geminiQuotaOut_.load(); }
    void resetGeminiTtsQuota() {
        geminiQuotaOut_ = false;
        std::lock_guard<std::mutex> lk(ttsErrMu_);
        badModels_.clear();
    }
    // Live subtitle: partial text while the user is still talking, then the final transcript. The version number
    // changes on every update, so the UI can cheaply poll it once per frame.
    std::string liveSubtitle() const {
        std::lock_guard<std::mutex> lk(liveMu_);
        return liveText_;
    }
    bool liveSubtitleIsFinal() const {
        std::lock_guard<std::mutex> lk(liveMu_);
        return liveFinal_;
    }
    uint64_t liveSubtitleVersion() const { return liveVer_.load(); }
    // e.g. "loading speech model..." / "speech engine ready (Silero VAD)"
    std::string speechEngineStatus() const { return swan::local_engine::WhisperRuntime::get().status(); }

  private:
    VoiceEngine() : vad_(voiceVadConfig()), ring_(16000 * 30) {}

    struct Speech {
        std::string text;
        intent::Style style;
    };

    void setError(const std::string& e) {
        std::lock_guard<std::mutex> lk(mu_);
        lastError_ = e;
    }
    void clearError() {
        std::lock_guard<std::mutex> lk(mu_);
        lastError_.clear();
    }
    void notify(const std::string& en, const std::string& ar) {
        Notifier n;
        {
            std::lock_guard<std::mutex> lk(mu_);
            n = notifier_;
        }
        if (n)
            n(en, ar, static_cast<intent::Style>(lastStyle_.load()));
    }

    void setSubtitle(const std::string& text, bool isFinal) {
        SubtitleCallback cb;
        {
            std::lock_guard<std::mutex> lk(liveMu_);
            if (liveText_ == text && liveFinal_ == isFinal)
                return;
            liveText_  = text;
            liveFinal_ = isFinal;
            ++liveVer_;
            cb = subtitleCb_;
        }
        if (cb) {
            try {
                cb(text, isFinal);
            } catch (...) {
            }
        }
    }

    // ---- Alt+X
    // ------------------------------------------------------------------------------------------------------------
    void hotkeyLoop() {
        constexpr int kId = 0x5357;
        MSG msg;
        PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); // create this thread's message queue
        const bool ok = RegisterHotKey(nullptr, kId, MOD_ALT | MOD_NOREPEAT, 'X') != FALSE;
        hotkeyOk_     = ok;
        if (!ok)
            return; // another application owns Alt+X: main.cpp watches the keyboard state instead (hotkeyActive()
                    // == false)
        ULONGLONG lastFire = 0;
        while (!hotkeyStop_.load()) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 200, QS_ALLINPUT);
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_HOTKEY && msg.wParam == static_cast<WPARAM>(kId)) {
                    const ULONGLONG now = GetTickCount64();
                    if (now - lastFire < 350)
                        continue; // debounce
                    lastFire = now;
                    try {
                        toggleCall();
                    } catch (...) {
                        setError("Voice: unexpected error.");
                    }
                }
            }
        }
        UnregisterHotKey(nullptr, kId);
    }

    void joinWorkerLocked() {
        partialRun_ = false;
        if (worker_.joinable())
            worker_.join();
        if (partialThread_.joinable())
            partialThread_.join();
        stopMic();
        inCall_ = false;
        if (state_ != CallState::QuotaExhausted)
            state_ = CallState::Off;
    }

    // ---- microphone
    // ---------------------------------------------------------------------------------------------------------
    static void micCallback(ma_device* dev, void*, const void* input, ma_uint32 frames) {
        auto* self = static_cast<VoiceEngine*>(dev->pUserData);
        if (self && input) {
            self->ring_.push(static_cast<const float*>(input), frames);
            self->micFrames_.fetch_add(frames, std::memory_order_relaxed);
        }
    }

    bool startMic(std::string& err) {
        swan::local_engine::ensureMicUsable(); // un-mute + raise a very low Windows mic level (automatic
                                               // calibration)
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (attempt)
                Sleep(150);
            ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
            cfg.capture.format   = ma_format_f32;
            cfg.capture.channels = 1;
            cfg.sampleRate       = 16000;
            cfg.dataCallback     = &VoiceEngine::micCallback;
            cfg.pUserData        = this;
            micDev_              = std::make_unique<ma_device>();
            if (ma_device_init(nullptr, &cfg, micDev_.get()) != MA_SUCCESS) {
                micDev_.reset();
                err = "No microphone is available.";
                continue;
            }
            if (ma_device_start(micDev_.get()) != MA_SUCCESS) {
                ma_device_uninit(micDev_.get());
                micDev_.reset();
                err = "The microphone could not be started.";
                continue;
            }
            micFrames_ = 0;
            err.clear();
            return true;
        }
        return false;
    }
    void stopMic() {
        if (!micDev_)
            return;
        ma_device_uninit(micDev_.get());
        micDev_.reset();
    }
    void drainRing() {
        float tmp[4096];
        while (ring_.pop(tmp, 4096) > 0) {
        }
    }

    // ---- live subtitle bookkeeping (worker thread feeds, partial thread reads)
    // ---------------------------------------------------
    void feedLive(const float* s, size_t n, bool wasSpeaking, bool nowSpeaking) {
        std::lock_guard<std::mutex> lk(liveMu_);
        constexpr size_t kRoll = 16000 * 7 / 10;
        constexpr size_t kMax  = 16000 * 30;
        if (nowSpeaking) {
            if (!wasSpeaking) { // utterance just started: seed with the rolling pre-roll
                liveBuf_ = rollBuf_;
                rollBuf_.clear();
                livePartialAt_ = 0;
            }
            if (liveBuf_.size() + n <= kMax)
                liveBuf_.insert(liveBuf_.end(), s, s + n);
        } else {
            liveBuf_.clear();
            rollBuf_.insert(rollBuf_.end(), s, s + n);
            if (rollBuf_.size() > kRoll)
                rollBuf_.erase(rollBuf_.begin(),
                               rollBuf_.begin() + static_cast<std::ptrdiff_t>(rollBuf_.size() - kRoll));
        }
    }

    void partialLoop() {
        using namespace std::chrono_literals;
        while (partialRun_.load() && !wantStop_.load()) {
            std::this_thread::sleep_for(1000ms);
            if (state_.load() != CallState::Hearing || partialPause_.load())
                continue;
            if (!swan::local_engine::WhisperRuntime::get().serverReady())
                continue;
            std::vector<float> snap;
            {
                std::lock_guard<std::mutex> lk(liveMu_);
                if (liveBuf_.size() < 24000 || liveBuf_.size() < livePartialAt_ + 16000)
                    continue;
                const size_t keep = (std::min)(liveBuf_.size(), static_cast<size_t>(16000 * 8));
                snap.assign(liveBuf_.end() - static_cast<std::ptrdiff_t>(keep), liveBuf_.end());
                livePartialAt_ = liveBuf_.size();
            }
            if (partialPause_.load() || wantStop_.load())
                continue;
            const auto r = swan::local_engine::WhisperRuntime::get().transcribe(snap, true, &wantStop_);
            if (r.ok && !r.text.empty() && state_.load() == CallState::Hearing && !partialPause_.load())
                setSubtitle(r.text, false);
        }
    }

    // ---- the call loop
    // -----------------------------------------------------------------------------------------------------
    void restartMic() {
        stopMic();
        std::string err;
        if (!startMic(err))
            setError(err + " Retrying...");
        else
            clearError();
        drainRing();
        vad_.softReset();
    }

    void workerLoop() {
        workerId_ = std::this_thread::get_id();
        if (swan::local_engine::hasWhisperEngine())
            swan::local_engine::WhisperRuntime::get().warmup();
        vad_.reset();
        drainRing();
        {
            std::lock_guard<std::mutex> lk(liveMu_);
            liveBuf_.clear();
            rollBuf_.clear();
        }
        std::vector<float> buf(4096);
        using clock          = std::chrono::steady_clock;
        auto lastTick        = clock::now();
        auto lastFrameChange = clock::now();
        uint64_t lastFrames  = micFrames_.load();
        while (!wantStop_) {
            const size_t n = ring_.pop(buf.data(), buf.size());
            if (n == 0) {
                Sleep(8);
            } else {
                const bool was = vad_.speaking();
                vad_.feed(buf.data(), n);
                feedLive(buf.data(), n, was, vad_.speaking());
            }

            // watchdog: a capture device that stopped delivering audio (unplugged / driver reset) is restarted
            // automatically
            const uint64_t fr = micFrames_.load();
            if (fr != lastFrames) {
                lastFrames      = fr;
                lastFrameChange = clock::now();
            } else if (clock::now() - lastFrameChange > std::chrono::seconds(3) &&
                       (state_ == CallState::Listening || state_ == CallState::Hearing)) {
                restartMic();
                lastFrames      = micFrames_.load();
                lastFrameChange = clock::now();
            }

            while (clock::now() - lastTick >= std::chrono::seconds(1)) {
                lastTick += std::chrono::seconds(1);
                if (!Licenses().consumeVoiceSeconds(1)) {
                    state_    = CallState::QuotaExhausted;
                    wantStop_ = true;
                    break;
                }
            }
            if (wantStop_)
                break;

            if (state_ == CallState::Listening || state_ == CallState::Hearing)
                state_ = vad_.speaking() ? CallState::Hearing : CallState::Listening;

            Speech queued;
            bool haveQueued = false;
            {
                std::lock_guard<std::mutex> lk(speechQueueMu_);
                if (!speechQueue_.empty()) {
                    queued = speechQueue_.front();
                    speechQueue_.pop_front();
                    haveQueued = true;
                }
            }
            if (haveQueued) {
                try {
                    speakBlocking(queued.text, queued.style, true);
                } catch (...) {
                    setError("Could not speak the reply (internal error).");
                    resetListening();
                }
            }

            if (vad_.hasUtterance()) {
                try {
                    handleUtterance(vad_.takeUtterance());
                } catch (...) {
                    setError("Voice: unexpected error - listening again.");
                }
                if (!wantStop_)
                    resetListening();
                lastFrameChange = clock::now();
            }
        }
        {
            std::lock_guard<std::mutex> lk(speechQueueMu_);
            speechQueue_.clear();
        }
        stopMic();
        inCall_ = false;
        if (state_ != CallState::QuotaExhausted)
            state_ = CallState::Off;
        workerId_ = std::thread::id();
        swan::local_engine::WhisperRuntime::get()
            .shutdown(); // hands-free is off: terminate whisper-server and free RAM immediately
    }

    void resetListening() {
        drainRing();
        vad_.softReset();
        vad_.setMuted(false);
        partialPause_ = false;
        {
            std::lock_guard<std::mutex> lk(liveMu_);
            liveBuf_.clear();
            rollBuf_.clear();
        }
        if (!wantStop_)
            state_ = CallState::Listening;
    }

    // Repeated engine failures: restart the speech server and the capture device without any user action.
    void recoverEngines() {
        swan::local_engine::WhisperRuntime::get().restart();
        restartMic();
        failStreak_ = 0;
    }

    void handleUtterance(const std::vector<float>& pcm) {
        state_        = CallState::Transcribing;
        partialPause_ = true;
        const auto r  = transcribeDetailed(pcm, &wantStop_);
        if (wantStop_ || r.cancelled)
            return;

        if (!r.ok) {
            setError("Voice: could not transcribe (" + r.err + "). Trying again - please repeat.");
            setSubtitle("", true);
            if (++failStreak_ >= 2)
                recoverEngines();
            state_ = CallState::Listening;
            return;
        }
        failStreak_ = 0;
        if (r.tooQuiet) {
            setSubtitle("", true);
            if (++quietStreak_ >= 2) { // still (almost) silent: push the Windows mic level up automatically
                swan::local_engine::ensureMicUsable(0.9f, 0.95f);
                setError(
                    "Microphone input is very quiet - SWAN raised the Windows mic level. Please speak again.");
                quietStreak_ = 0;
            }
            state_ = CallState::Listening;
            return;
        }
        quietStreak_           = 0;
        const std::string text = r.text;
        if (text.empty()) { // only noise / breath: nothing to answer
            setSubtitle("", true);
            state_ = CallState::Listening;
            return;
        }
        clearError();
        setSubtitle(text, true);
        const intent::Style style = intent::detectStyle(text);
        lastStyle_                = static_cast<uint8_t>(style);
        Handler h;
        {
            std::lock_guard<std::mutex> lk(mu_);
            lastTranscript_ = text;
            h               = handler_;
        }
        std::string reply;
        if (h) {
            state_ = CallState::Thinking;
            reply  = h(text, style);
        }
        if (!reply.empty() && !wantStop_)
            speakBlocking(reply, style, true);
        if (!wantStop_)
            state_ = CallState::Listening;
    }

    static std::string parseTranscript(const ai::json& body, bool& parsed) {
        parsed = false;
        try {
            if (body.contains("promptFeedback") && body["promptFeedback"].contains("blockReason")) {
                parsed = true;
                return {};
            }
            if (!body.contains("candidates") || body["candidates"].empty())
                return {};
            const auto& cand = body["candidates"][0];
            std::string txt;
            if (cand.contains("content") && cand["content"].contains("parts"))
                for (const auto& p : cand["content"]["parts"])
                    if (p.contains("text") && !p.value("thought", false))
                        txt += p["text"].get<std::string>();
            if (txt.empty()) {
                parsed = cand.contains("finishReason");
                return {};
            }
            parsed = true;
            std::string t;
            const size_t a = txt.find('{'), b = txt.rfind('}');
            if (a != std::string::npos && b != std::string::npos && b > a) {
                try {
                    t = ai::json::parse(txt.substr(a, b - a + 1)).value("transcript", std::string());
                } catch (...) {
                    return {};
                }
            } else {
                t = txt;
            }
            while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back())))
                t.pop_back();
            size_t s = 0;
            while (s < t.size() && std::isspace(static_cast<unsigned char>(t[s])))
                ++s;
            t.erase(0, s);
            return t;
        } catch (...) {
            parsed = false;
            return {};
        }
    }

    // ---- speaking
    // -----------------------------------------------------------------------------------------------------------
    bool cancelled(uint32_t gen) const { return shuttingDown_ || speakGen_.load() != gen; }

    // Gender-strict fallback chain (the gender is re-read for EVERY reply, so a Settings change applies at once):
    //   1. Gemini TTS with the voice of the selected gender (Kore = female, Charon = male)  - natural, Arabic +
    //   English
    //   2. Arabic : web voice (pitch-shifted for Male)  -> Windows voice of the EXACT gender
    //      English: Windows voice of the EXACT gender   -> web voice (pitch-shifted for Male)
    //   A voice of the opposite gender is never used: if nothing of the right gender is available the reply stays
    //   text only.
    void speakBlocking(const std::string& rawText, intent::Style style, bool vad) {
        swan::local_engine::forceVolume100();
        const uint32_t gen = speakGen_.load();
        struct Guard {
            std::atomic<bool>& a;
            explicit Guard(std::atomic<bool>& x) : a(x) { a = true; }
            ~Guard() { a = false; }
        } active(ttsActive_);
        if (vad) {
            vad_.setMuted(true);
            state_ = CallState::Speaking;
        }
        const std::string text            = speechClean(rawText);
        const VoiceProfile vp             = voiceProfile();
        swan::local_engine::g_isMaleVoice = vp.male;

        std::string remaining             = text;
        if (!remaining.empty()) {
            const auto chunks  = splitForSpeech(text);
            size_t played      = 0;
            const bool stopped = speakChunks(chunks, style, vp, gen, played);
            if (stopped) {
                remaining.clear();
            } else {
                remaining.clear();
                for (size_t i = played; i < chunks.size(); ++i)
                    remaining += (remaining.empty() ? "" : " ") + chunks[i];
            }
        }
        if (!remaining.empty() && !cancelled(gen)) {
            const bool ar                        = hasArabic(remaining);
            const std::function<bool()> cancelFn = [this, gen] { return cancelled(gen); };
            bool ok                              = false;
            if (ar) {
                ok = ttsWindows(remaining, style, vp, gen);
                if (!ok && !vp.male && !cancelled(gen))
                    ok = swan::local_engine::speakWebFallback(remaining, "ar", false, cancelFn);
            } else {
                ok = ttsWindows(remaining, style, vp, gen);
                if (!ok && !cancelled(gen))
                    ok = swan::local_engine::speakWebFallback(remaining, "en", vp.male, cancelFn);
            }
            if (ok) {
                std::lock_guard<std::mutex> lk(mu_);
                if (lastError_.rfind("Could not speak", 0) == 0 || lastError_.rfind("Voice: rate", 0) == 0)
                    lastError_.clear();
            }
        }
        if (vad) {
            if (!cancelled(gen))
                Sleep(250);
            resetListening();
        }
    }

    struct Synthed {
        bool ok = false;
        std::vector<int16_t> pcm;
        uint32_t rate = 24000;
        std::string err;
    };

    // Returns true when playback was cancelled (nothing more to say). `played` = number of chunks fully spoken.
    bool speakChunks(const std::vector<std::string>& chunks, intent::Style style, const VoiceProfile& vp,
                     uint32_t gen, size_t& played) {
        played = 0;
        if (chunks.empty())
            return false;
        auto synthOne = [this, style, vp](const std::string& c) {
            Synthed s;
            s.ok = synthesize(c, style, vp, s.pcm, s.rate, s.err);
            return s;
        };
        std::future<Synthed> fut = std::async(std::launch::async, synthOne, chunks[0]);
        for (size_t i = 0; i < chunks.size(); ++i) {
            Synthed cur     = fut.get();
            const bool more = i + 1 < chunks.size();
            if (more && !cancelled(gen))
                fut = std::async(std::launch::async, synthOne, chunks[i + 1]);
            if (cancelled(gen)) {
                if (more && fut.valid())
                    fut.wait();
                return true;
            }
            if (!cur.ok) {
                setTtsError(cur.err);
                if (more && fut.valid())
                    fut.wait();
                return false; // the caller speaks chunks[i..] through the gender-matched fallbacks
            }
            if (!play(cur.pcm, cur.rate, gen)) {
                setTtsError("audio device could not play");
                if (more && fut.valid())
                    fut.wait();
                return false;
            }
            ++played;
            ++playCount_;
            std::lock_guard<std::mutex> lk(mu_);
            lastVoice_ = std::string("Gemini (") + vp.name + ")";
        }
        return false;
    }

    void setTtsError(const std::string& e) {
        std::lock_guard<std::mutex> lk(ttsErrMu_);
        ttsErr_ = e;
    }
    std::string ttsError() {
        std::lock_guard<std::mutex> lk(ttsErrMu_);
        return ttsErr_;
    }

    bool synthGemini(const std::string& text, intent::Style style, const VoiceProfile& vp,
                     std::vector<int16_t>& pcm, uint32_t& rate, std::string& err) {
        if (!ai::Gemini().hasKey()) {
            err = "no Gemini API key";
            return false;
        }
        static const char* models[] = {"gemini-2.5-flash-preview-tts", "gemini-3.1-flash-tts-preview"};
        const char* direction =
            style == intent::Style::Egyptian ? "Say the following in a warm, natural Egyptian Arabic accent "
                                               "(Cairo dialect), friendly and concise: "
            : style == intent::Style::ArabicMSA ? "Say the following in clear, natural Modern Standard Arabic: "
                                                : "Say the following in a friendly, casual, confident tone: ";
        std::string last = "no TTS model available";
        for (int mi = 0; mi < 2; ++mi) {
            const std::string model = models[mi];
            {
                std::lock_guard<std::mutex> lk(ttsErrMu_);
                if (badModels_.count(model))
                    continue;
            }
            ai::json part;
            part["text"] = (model.rfind("gemini-2.5", 0) == 0 ? std::string(direction) : std::string()) + text;
            ai::json content;
            content["parts"] = ai::json::array({part});
            ai::json body;
            body["contents"]                               = ai::json::array({content});
            body["generationConfig"]["responseModalities"] = ai::json::array({"AUDIO"});
            body["generationConfig"]["speechConfig"]["voiceConfig"]["prebuiltVoiceConfig"]["voiceName"] =
                vp.geminiVoice; // gender-strict
            for (int round = 0; round < 2; ++round) {
                const auto r = ai::Gemini().generate(model, body, 30000, 1, nullptr);
                if (r.ok) {
                    if (decodeAudio(r.body, pcm, rate)) {
                        geminiQuotaOut_ = false;
                        return true;
                    }
                    last = model + ": no audio in reply";
                    std::this_thread::sleep_for(std::chrono::milliseconds(400));
                    continue;
                }
                last = r.error;
                if (r.status == 429 || r.error.find("429") != std::string::npos ||
                    r.error.find("quota") != std::string::npos ||
                    r.error.find("RESOURCE_EXHAUSTED") != std::string::npos) {
                    geminiQuotaOut_ = true;
                }
                if (r.authFailed) {
                    err = r.error;
                    return false;
                }
                if (!r.transient && (r.status == 404 || r.status == 400)) {
                    std::lock_guard<std::mutex> lk(ttsErrMu_);
                    badModels_.insert(model);
                }
                break;
            }
        }
        err = last;
        return false;
    }

    static bool decodeAudio(const ai::json& body, std::vector<int16_t>& pcm, uint32_t& rate) {
        try {
            const auto& parts = body["candidates"][0]["content"]["parts"];
            for (const auto& part : parts) {
                const ai::json* inl = part.contains("inlineData")    ? &part["inlineData"]
                                      : part.contains("inline_data") ? &part["inline_data"]
                                                                     : nullptr;
                if (!inl || !inl->contains("data"))
                    continue;
                std::vector<uint8_t> raw;
                if (!ai::base64Decode((*inl)["data"].get<std::string>(), raw) || raw.size() < 4)
                    continue;
                rate                   = 24000;
                const std::string mime = inl->contains("mimeType")    ? (*inl)["mimeType"].get<std::string>()
                                         : inl->contains("mime_type") ? (*inl)["mime_type"].get<std::string>()
                                                                      : "";
                const size_t at        = mime.find("rate=");
                if (at != std::string::npos)
                    rate = static_cast<uint32_t>(std::atoi(mime.c_str() + at + 5));
                if (rate < 8000 || rate > 48000)
                    rate = 24000;
                size_t off = 0;
                if (raw.size() > 44 && std::memcmp(raw.data(), "RIFF", 4) == 0) {
                    off = 44;
                    for (size_t i = 12; i + 8 < raw.size();) {
                        const uint32_t sz = raw[i + 4] | (raw[i + 5] << 8) | (raw[i + 6] << 16) |
                                            (static_cast<uint32_t>(raw[i + 7]) << 24);
                        if (std::memcmp(&raw[i], "data", 4) == 0) {
                            off = i + 8;
                            break;
                        }
                        i += 8 + sz + (sz & 1);
                    }
                }
                pcm.assign((raw.size() - off) / 2, 0);
                if (pcm.empty())
                    continue;
                std::memcpy(pcm.data(), raw.data() + off, pcm.size() * 2);
                int peak = 0;
                for (int16_t v : pcm)
                    peak = (std::max)(peak, std::abs(static_cast<int>(v)));
                if (peak > 200 && peak < 20000) {
                    const float g = (std::min)(3.0f, 24000.0f / static_cast<float>(peak));
                    for (auto& v : pcm)
                        v = static_cast<int16_t>((std::max)(-32768.0f, (std::min)(32767.0f, v * g)));
                }
                return peak > 50;
            }
        } catch (...) {
        }
        return false;
    }

    struct PlayState {
        const int16_t* data = nullptr;
        size_t total        = 0;
        std::atomic<size_t> pos{0};
        std::atomic<bool> done{false};
    };
    static void playCallback(ma_device* dev, void* out, const void*, ma_uint32 frames) {
        auto* ps       = static_cast<PlayState*>(dev->pUserData);
        const size_t p = ps->pos.load();
        const size_t n = (std::min)(static_cast<size_t>(frames), ps->total > p ? ps->total - p : 0);
        if (n)
            std::memcpy(out, ps->data + p, n * sizeof(int16_t));
        if (n < frames)
            std::memset(static_cast<int16_t*>(out) + n, 0, (frames - n) * sizeof(int16_t));
        ps->pos = p + n;
        if (p + n >= ps->total)
            ps->done = true;
    }

    bool play(const std::vector<int16_t>& pcm, uint32_t rate, uint32_t gen) {
        Player inj;
        {
            std::lock_guard<std::mutex> lk(mu_);
            inj = player_;
        }
        const std::function<bool()> isCancelled = [this, gen] { return cancelled(gen); };
        if (inj)
            return inj(pcm, rate, isCancelled);
        return playMiniaudio(pcm, rate, isCancelled);
    }

    static bool playMiniaudio(const std::vector<int16_t>& pcmIn, uint32_t rate,
                              const std::function<bool()>& isCancelled) {
        if (pcmIn.empty())
            return false;
        std::vector<int16_t> pcm = pcmIn;
        pcm.insert(pcm.end(), rate / 5,
                   0); // 200 ms tail: the device buffer drains before teardown, the last word is never cut
        PlayState ps;
        ps.data               = pcm.data();
        ps.total              = pcm.size();
        ma_device_config cfg  = ma_device_config_init(ma_device_type_playback);
        cfg.playback.format   = ma_format_s16;
        cfg.playback.channels = 1;
        cfg.sampleRate        = rate;
        cfg.dataCallback      = &VoiceEngine::playCallback;
        cfg.pUserData         = &ps;
        auto dev              = std::make_unique<ma_device>();
        bool started          = false;
        for (int attempt = 0; attempt < 3 && !started; ++attempt) {
            if (attempt)
                Sleep(120);
            if (ma_device_init(nullptr, &cfg, dev.get()) != MA_SUCCESS)
                continue;
            if (ma_device_start(dev.get()) != MA_SUCCESS) {
                ma_device_uninit(dev.get());
                continue;
            }
            started = true;
        }
        if (!started)
            return false;
        swan::local_engine::forceVolume100();
        const ULONGLONG limit = GetTickCount64() + static_cast<ULONGLONG>(pcm.size() * 1000ull / rate) + 4000;
        while (!ps.done && !isCancelled() && GetTickCount64() < limit)
            Sleep(15);
        if (!isCancelled())
            Sleep(200);
        ma_device_uninit(dev.get());
        return true;
    }

    static std::wstring escapePs(const std::wstring& s) {
        std::wstring o;
        for (wchar_t c : s) {
            if (c == L'\'')
                o += L"''";
            else
                o.push_back(c);
        }
        return o;
    }
    static bool hasArabic(const std::string& s) {
        for (size_t i = 0; i + 1 < s.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c == 0xD8 || c == 0xD9 || c == 0xDA || c == 0xDB)
                return true;
        }
        return false;
    }

    // Windows (SAPI) voice of the EXACT selected gender. exit 3 = no voice for that language, exit 4 = none of
    // that gender: in both cases we return false - we never pick a voice of the other gender.
    bool ttsWindows(const std::string& text, intent::Style style, const VoiceProfile& vp, uint32_t gen) {
        (void)style;
        if (text.empty())
            return true;
        swan::local_engine::forceVolume100();
        const std::string idHex             = security::fsx::randomIdHex().substr(0, 12);
        const std::filesystem::path f       = util::dataDir() / (L"tts_" + util::fromUtf8(idHex) + L".txt");
        const std::filesystem::path wavPath = util::dataDir() / (L"tts_" + util::fromUtf8(idHex) + L".wav");
        {
            std::ofstream o(f, std::ios::binary);
            o << text;
        }
        const bool arabic     = hasArabic(text);
        const wchar_t* lang   = arabic ? L"ar" : L"en";
        const wchar_t* prefer = arabic ? L"ar-EG" : L"en-US";
        std::wstring script =
            L"$ErrorActionPreference='Stop'; $ProgressPreference='SilentlyContinue'; Add-Type -AssemblyName "
            L"System.Speech; "
            L"$s=New-Object System.Speech.Synthesis.SpeechSynthesizer; "
            L"$all=@($s.GetInstalledVoices() | Where-Object { $_.Enabled -and $_.VoiceInfo.Culture.Name -like '" +
            std::wstring(lang) +
            L"*' }); "
            L"if($all.Count -eq 0){exit 3}; "
            L"$g=@($all | Where-Object { $_.VoiceInfo.Gender -eq '" +
            std::wstring(vp.male ? L"Male" : L"Female") +
            L"' }); "
            L"if($g.Count -eq 0){exit 4}; "
            L"$pref=@($g | Where-Object { $_.VoiceInfo.Culture.Name -eq '" +
            std::wstring(prefer) +
            L"' }); "
            L"$pick=if($pref.Count -gt 0){$pref[0]}else{$g[0]}; "
            L"$s.SelectVoice($pick.VoiceInfo.Name); $s.Volume=100; $s.Rate=1; "
            L"$s.SetOutputToWaveFile('" +
            escapePs(wavPath.wstring()) +
            L"'); "
            L"$t=[IO.File]::ReadAllText('" +
            escapePs(f.wstring()) +
            L"',[Text.Encoding]::UTF8); $s.Speak($t); "
            L"$s.SetOutputToNull(); $s.Dispose(); Write-Output $pick.VoiceInfo.Name";
        std::atomic<bool> cancel{false}, finished{false};
        std::thread watcher([&] {
            while (!finished) {
                if (cancelled(gen))
                    cancel = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        });
        std::string out;
        const int rc = ai::runPowerShell(script, out, 90000, &cancel);
        finished     = true;
        watcher.join();
        std::error_code ec;
        std::filesystem::remove(f, ec);
        if (cancel.load()) {
            std::filesystem::remove(wavPath, ec);
            return true;
        }
        std::vector<uint8_t> wavBytes;
        bool played = false;
        if (rc == 0 && util::readWholeFile(wavPath, wavBytes, 16 * 1024 * 1024) && wavBytes.size() > 44) {
            uint32_t rate = 22050;
            std::memcpy(&rate, wavBytes.data() + 24, 4);
            if (rate < 8000 || rate > 48000)
                rate = 22050;
            size_t off = 44;
            for (size_t i = 12; i + 8 < wavBytes.size();) {
                const uint32_t sz = wavBytes[i + 4] | (wavBytes[i + 5] << 8) | (wavBytes[i + 6] << 16) |
                                    (static_cast<uint32_t>(wavBytes[i + 7]) << 24);
                if (std::memcmp(&wavBytes[i], "data", 4) == 0) {
                    off = i + 8;
                    break;
                }
                i += 8 + sz + (sz & 1);
            }
            if (wavBytes.size() > off + 2) {
                std::vector<int16_t> pcm((wavBytes.size() - off) / 2);
                std::memcpy(pcm.data(), wavBytes.data() + off, pcm.size() * 2);
                played = play(pcm, rate, gen);
            }
        }
        std::filesystem::remove(wavPath, ec);
        if (played) {
            while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' '))
                out.pop_back();
            std::lock_guard<std::mutex> lk(mu_);
            lastVoice_ = out.empty() ? "Windows Offline" : ("Offline: " + out);
            return true;
        }
        if (arabic && ttsError().empty())
            setTtsError("no Arabic voice of the selected gender installed for offline fallback");
        return false;
    }

    mutable std::mutex mu_, ctlMu_, speakMu_, speechQueueMu_, ttsErrMu_, liveMu_, hotkeyMu_;
    Handler handler_;
    Notifier notifier_;
    Synthesizer synth_;
    Player player_;
    SubtitleCallback subtitleCb_;
    std::string lastTranscript_, lastError_, lastVoice_, ttsErr_, liveText_;
    bool liveFinal_ = true;
    std::set<std::string> badModels_;
    std::deque<Speech> speechQueue_;
    std::vector<float> liveBuf_, rollBuf_;
    size_t livePartialAt_ = 0;

    VadSegmenter vad_;
    SpscRing ring_;
    std::unique_ptr<ma_device> micDev_;
    std::thread worker_, speakThread_, partialThread_, hotkeyThread_;
    std::atomic<std::thread::id> workerId_{};
    std::atomic<bool> inCall_{false}, wantStop_{false}, shuttingDown_{false}, ttsActive_{false},
        partialRun_{false}, partialPause_{false}, geminiQuotaOut_{false}, hotkeyStop_{false}, hotkeyOk_{false},
        hotkeyBeep_{true};
    std::atomic<uint32_t> speakGen_{0};
    std::atomic<uint64_t> micFrames_{0}, liveVer_{0};
    std::atomic<int> speakJobs_{0}, playCount_{0};
    int failStreak_ = 0, quietStreak_ = 0;
    std::atomic<uint8_t> gender_{static_cast<uint8_t>(VoiceGender::Male)},
        lastStyle_{static_cast<uint8_t>(intent::Style::English)};
    std::atomic<CallState> state_{CallState::Off};
};

inline VoiceEngine& Voice() {
    return VoiceEngine::instance();
}

} // namespace swan::voice
