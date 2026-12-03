// ============================================================================
//  SwanVad.h  -  Project SWAN : hands-free utterance segmenter
//
//  Energy-based Voice Activity Detection with a configurable TRAILING-SILENCE
//  trigger (default 4.0 s):  while the user keeps talking SWAN keeps recording;
//  once speech has been absent for 4.0 consecutive seconds the utterance is
//  finalized and handed to the transcriber.
//
//  * Pure C++17, header-only, no Windows / miniaudio dependency (unit-testable).
//  * Input: mono float PCM in [-1,1] at cfg.sampleRate (16 kHz recommended; ask
//    miniaudio's capture device for ma_format_f32 / 1 channel / 16000 Hz).
//  * Adaptive noise floor (calibrates in the first 400 ms, then tracks room noise).
//  * Hysteresis: needs 120 ms of speech to start (clicks are ignored) and uses a
//    lower threshold to stay in speech, so soft word endings don't reset the timer.
//  * Pre-roll (300 ms) so the first syllable is never clipped; trailing silence is
//    trimmed to 400 ms before upload.
//  * UI getters are atomics: safe to read from the render thread while a worker
//    thread calls feed().  feed()/reset()/setMuted()/takeUtterance() themselves are
//    single-consumer (call them from ONE thread; use SpscRing to cross from the
//    audio callback).
//
//  Complexity: feed() is O(n) in samples, O(1) extra memory per frame.
// ============================================================================
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace swan::voice {

struct VadConfig {
    int sampleRate           = 16000;
    int frameMs              = 20;
    float silenceTimeoutSec  = 4.0f; // <<< the 4-second rule
    int startSpeechMs        = 120;  // consecutive speech needed to begin an utterance
    int minUtteranceMs       = 400;  // shorter bursts are discarded (coughs, door slams)
    int preRollMs            = 300;
    int tailKeepMs           = 400; // silence kept after the last word
    int maxUtteranceSec      = 60;  // hard cap: finalize even if the user never pauses
    int calibrationMs        = 400;
    float minRmsThreshold    = 0.010f; // absolute floor (about -40 dBFS)
    float speechToNoiseRatio = 3.0f;
    float stayRatio          = 0.7f;  // hysteresis: stay-in-speech threshold = 0.7 x start threshold
    float noiseAdaptRate     = 0.05f; // per idle frame
};

// Tuning used by the hands-free call (VadConfig's own defaults are unchanged for the unit tests):
//  * 60 ms of speech starts an utterance and 160 ms of voiced audio is enough to keep it, so one-word
//    commands ("افتح", "تمام", "status") are not discarded as clicks;
//  * 500 ms pre-roll so the first syllable is never clipped, 1.3 s hang time so SWAN answers quickly
//    but a natural mid-sentence breath does not cut the user off;
//  * lower absolute floor / ratio for quiet laptop microphones.
inline VadConfig tunedCallConfig() {
    VadConfig c;
    c.silenceTimeoutSec  = 1.3f;
    c.startSpeechMs      = 60;
    c.minUtteranceMs     = 160;
    c.preRollMs          = 500;
    c.tailKeepMs         = 350;
    c.calibrationMs      = 300;
    c.minRmsThreshold    = 0.006f;
    c.speechToNoiseRatio = 2.5f;
    c.stayRatio          = 0.6f;
    return c;
}

enum class VadState : uint8_t { Calibrating, Idle, Speaking };
enum class VadEvent : uint8_t { None, SpeechStarted, UtteranceDiscarded, UtteranceReady };

class VadSegmenter {
  public:
    explicit VadSegmenter(const VadConfig& cfg = {}) : cfg_(cfg) {
        frameSize_      = std::max(1, cfg_.sampleRate * cfg_.frameMs / 1000);
        startFrames_    = std::max(1, cfg_.startSpeechMs / cfg_.frameMs);
        preRollFrames_  = std::max(0, cfg_.preRollMs / cfg_.frameMs);
        tailKeepFrames_ = std::max(0, cfg_.tailKeepMs / cfg_.frameMs);
        timeoutFrames_ =
            std::max(1, static_cast<int>(std::lround(cfg_.silenceTimeoutSec * 1000.0f / cfg_.frameMs)));
        maxSamples_        = static_cast<size_t>(cfg_.maxUtteranceSec) * static_cast<size_t>(cfg_.sampleRate);
        calibFramesNeeded_ = std::max(1, cfg_.calibrationMs / cfg_.frameMs);
        reset();
    }

    void reset() {
        frame_.clear();
        preroll_.clear();
        utt_.clear();
        pending_.clear();
        state_       = VadState::Calibrating;
        calibFrames_ = 0;
        calibSum_    = 0.0f;
        speechRun_ = speechFrames_ = silenceFrames_ = 0;
        noise_                                      = 0.003f;
        pubNoise_.store(noise_, std::memory_order_relaxed);
        pubLevel_.store(0.0f, std::memory_order_relaxed);
        pubCountdown_.store(1.0f, std::memory_order_relaxed);
        pubSpeaking_.store(false, std::memory_order_relaxed);
    }

    // Clears every buffer and any partial utterance but KEEPS the calibrated noise floor, so the
    // mic is live immediately (no blind 400 ms re-calibration after SWAN finishes speaking - that
    // blind window used to swallow the first syllable of the user's next command).
    void softReset() {
        frame_.clear();
        preroll_.clear();
        utt_.clear();
        pending_.clear();
        speechRun_ = speechFrames_ = silenceFrames_ = 0;
        if (state_ != VadState::Calibrating)
            state_ = VadState::Idle;
        pubLevel_.store(0.0f, std::memory_order_relaxed);
        pubCountdown_.store(1.0f, std::memory_order_relaxed);
        pubSpeaking_.store(false, std::memory_order_relaxed);
    }

    // While SWAN itself is talking (TTS) the mic must not be heard. Muting drops input and
    // abandons any partial utterance; un-muting resumes in Idle with a clean pre-roll.
    void setMuted(bool m) {
        if (m == muted_)
            return;
        muted_ = m;
        frame_.clear();
        preroll_.clear();
        utt_.clear();
        speechRun_ = speechFrames_ = silenceFrames_ = 0;
        if (state_ == VadState::Speaking)
            state_ = VadState::Idle;
        pubSpeaking_.store(false, std::memory_order_relaxed);
        pubCountdown_.store(1.0f, std::memory_order_relaxed);
    }
    bool muted() const { return muted_; }

    // Feeds mono float PCM. Returns the most significant event produced by this call
    // (UtteranceReady > UtteranceDiscarded > SpeechStarted). Ready utterances queue up
    // and are fetched with takeUtterance().
    VadEvent feed(const float* samples, size_t n) {
        VadEvent best = VadEvent::None;
        if (muted_)
            return best;
        for (size_t i = 0; i < n; ++i) {
            frame_.push_back(samples[i]);
            if (static_cast<int>(frame_.size()) == frameSize_) {
                const VadEvent e = processFrame();
                frame_.clear();
                if (rank(e) > rank(best))
                    best = e;
            }
        }
        return best;
    }

    bool hasUtterance() const { return !pending_.empty(); }
    // 16 kHz mono float PCM, pre-roll included, trailing silence trimmed to tailKeepMs.
    std::vector<float> takeUtterance() {
        if (pending_.empty())
            return {};
        std::vector<float> u = std::move(pending_.front());
        pending_.pop_front();
        return u;
    }

    // ---- thread-safe UI getters ---------------------------------------------------
    VadState state() const { return state_; }
    bool speaking() const { return pubSpeaking_.load(std::memory_order_relaxed); }
    float level() const { return pubLevel_.load(std::memory_order_relaxed); } // RMS of last frame (0..1)
    float noiseFloor() const { return pubNoise_.load(std::memory_order_relaxed); }
    // 1.0 = not counting; falls linearly to 0.0 over silenceTimeoutSec once the user pauses.
    float countdownFraction() const { return pubCountdown_.load(std::memory_order_relaxed); }
    float silenceRemainingSec() const { return countdownFraction() * cfg_.silenceTimeoutSec; }
    const VadConfig& config() const { return cfg_; }

  private:
    static int rank(VadEvent e) {
        switch (e) {
        case VadEvent::UtteranceReady:
            return 3;
        case VadEvent::UtteranceDiscarded:
            return 2;
        case VadEvent::SpeechStarted:
            return 1;
        default:
            return 0;
        }
    }

    float startThreshold() const { return std::max(cfg_.minRmsThreshold, noise_ * cfg_.speechToNoiseRatio); }

    VadEvent processFrame() {
        double acc = 0.0;
        for (float s : frame_)
            acc += static_cast<double>(s) * s;
        const float rms = static_cast<float>(std::sqrt(acc / frame_.size()));
        pubLevel_.store(rms, std::memory_order_relaxed);

        if (state_ == VadState::Calibrating) {
            preroll_.push_back(frame_); // keep audio during calibration so an early first word is not lost
            while (static_cast<int>(preroll_.size()) > std::max(preRollFrames_, startFrames_))
                preroll_.pop_front();
            calibSum_ += rms;
            if (++calibFrames_ >= calibFramesNeeded_) {
                noise_ = std::min(calibSum_ / calibFrames_,
                                  0.02f); // speaking during calibration can't poison the floor
                pubNoise_.store(noise_, std::memory_order_relaxed);
                state_ = VadState::Idle;
            }
            return VadEvent::None;
        }

        if (state_ == VadState::Idle) {
            preroll_.push_back(frame_);
            while (static_cast<int>(preroll_.size()) > std::max(preRollFrames_, startFrames_))
                preroll_.pop_front();
            if (rms > startThreshold()) {
                if (++speechRun_ >= startFrames_) {
                    utt_.clear();
                    for (const auto& f : preroll_)
                        utt_.insert(utt_.end(), f.begin(), f.end());
                    preroll_.clear();
                    speechFrames_  = speechRun_;
                    silenceFrames_ = 0;
                    state_         = VadState::Speaking;
                    pubSpeaking_.store(true, std::memory_order_relaxed);
                    return VadEvent::SpeechStarted;
                }
            } else {
                speechRun_ = 0;
                noise_ += cfg_.noiseAdaptRate * (rms - noise_);
                pubNoise_.store(noise_, std::memory_order_relaxed);
            }
            return VadEvent::None;
        }

        // ---- Speaking ----
        utt_.insert(utt_.end(), frame_.begin(), frame_.end());
        if (rms > startThreshold() * cfg_.stayRatio) {
            ++speechFrames_;
            silenceFrames_ = 0;
            pubCountdown_.store(1.0f, std::memory_order_relaxed);
        } else {
            ++silenceFrames_;
            pubCountdown_.store(std::max(0.0f, 1.0f - static_cast<float>(silenceFrames_) / timeoutFrames_),
                                std::memory_order_relaxed);
        }
        const bool timedOut = silenceFrames_ >= timeoutFrames_;
        const bool tooLong  = utt_.size() >= maxSamples_;
        if (!timedOut && !tooLong)
            return VadEvent::None;
        return finalize();
    }

    VadEvent finalize() {
        state_ = VadState::Idle;
        pubSpeaking_.store(false, std::memory_order_relaxed);
        pubCountdown_.store(1.0f, std::memory_order_relaxed);
        const int speechMs   = speechFrames_ * cfg_.frameMs;
        const int dropFrames = std::max(0, silenceFrames_ - tailKeepFrames_);
        const size_t dropSamples =
            std::min(utt_.size(), static_cast<size_t>(dropFrames) * static_cast<size_t>(frameSize_));
        utt_.resize(utt_.size() - dropSamples);
        speechRun_ = speechFrames_ = silenceFrames_ = 0;
        preroll_.clear();
        if (speechMs < cfg_.minUtteranceMs) {
            utt_.clear();
            return VadEvent::UtteranceDiscarded;
        }
        pending_.push_back(std::move(utt_));
        utt_.clear();
        return VadEvent::UtteranceReady;
    }

    VadConfig cfg_;
    int frameSize_ = 320, startFrames_ = 6, preRollFrames_ = 15, tailKeepFrames_ = 20, timeoutFrames_ = 200,
        calibFramesNeeded_ = 20;
    size_t maxSamples_     = 0;

    std::vector<float> frame_, utt_;
    std::deque<std::vector<float>> preroll_;
    std::deque<std::vector<float>> pending_;
    VadState state_  = VadState::Calibrating;
    bool muted_      = false;
    int calibFrames_ = 0, speechRun_ = 0, speechFrames_ = 0, silenceFrames_ = 0;
    float calibSum_ = 0.0f, noise_ = 0.003f;

    std::atomic<float> pubLevel_{0.0f}, pubNoise_{0.003f}, pubCountdown_{1.0f};
    std::atomic<bool> pubSpeaking_{false};
};

// Single-producer / single-consumer lock-free ring for float samples:
// the miniaudio capture callback calls push(); the voice worker calls pop().
// Overflow drops the NEWEST samples (never blocks the real-time audio thread).
class SpscRing {
  public:
    explicit SpscRing(size_t capacitySamples = 16000 * 10)
        : buf_(roundPow2(capacitySamples)), mask_(buf_.size() - 1) {}

    size_t push(const float* d, size_t n) { // audio thread
        const size_t w         = w_.load(std::memory_order_relaxed);
        const size_t r         = r_.load(std::memory_order_acquire);
        const size_t freeSpace = buf_.size() - (w - r);
        const size_t k         = std::min(n, freeSpace);
        for (size_t i = 0; i < k; ++i)
            buf_[(w + i) & mask_] = d[i];
        w_.store(w + k, std::memory_order_release);
        return k;
    }
    size_t pop(float* out, size_t maxN) { // worker thread
        const size_t r = r_.load(std::memory_order_relaxed);
        const size_t w = w_.load(std::memory_order_acquire);
        const size_t k = std::min(maxN, w - r);
        for (size_t i = 0; i < k; ++i)
            out[i] = buf_[(r + i) & mask_];
        r_.store(r + k, std::memory_order_release);
        return k;
    }

  private:
    static size_t roundPow2(size_t v) {
        size_t p = 1;
        while (p < v)
            p <<= 1;
        return p;
    }
    std::vector<float> buf_;
    size_t mask_;
    std::atomic<size_t> w_{0}, r_{0};
};

} // namespace swan::voice
