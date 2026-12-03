// Unit test for SwanVad.h (pure C++, runs anywhere).  Exit 0 = pass.
#include "SwanVad.h"
#include <cmath>
#include <cstdio>
#include <random>
using namespace swan::voice;

static int g_fail = 0;
#define CHECK(c)                                                                                                  \
    do {                                                                                                          \
        if (!(c)) {                                                                                               \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                      \
            ++g_fail;                                                                                             \
        }                                                                                                         \
    } while (0)

struct Sim {
    VadSegmenter vad;
    std::mt19937 rng{42};
    double t       = 0; // seconds of audio fed so far
    double readyAt = -1;
    int ready = 0, discarded = 0, started = 0;
    const int sr = 16000;

    void feed(double sec, float speechAmp) {
        const size_t n = static_cast<size_t>(sec * sr);
        std::vector<float> buf(n);
        std::normal_distribution<float> noise(0.f, 0.002f);
        for (size_t i = 0; i < n; ++i) {
            const double ph = 2 * 3.14159265358979 * 220.0 * (t + double(i) / sr);
            buf[i]          = noise(rng) + speechAmp * static_cast<float>(std::sin(ph));
        }
        // feed in awkward 30 ms chunks to exercise partial-frame handling
        for (size_t off = 0; off < n; off += 480) {
            const size_t k   = std::min<size_t>(480, n - off);
            const VadEvent e = vad.feed(buf.data() + off, k);
            const double now = t + double(off + k) / sr;
            if (e == VadEvent::UtteranceReady) {
                ++ready;
                readyAt = now;
            }
            if (e == VadEvent::UtteranceDiscarded)
                ++discarded;
            if (e == VadEvent::SpeechStarted)
                ++started;
        }
        t += sec;
    }
};

int main() {
    { // speech -> 4 s silence -> finalizes at ~4.0 s after the last word
        Sim s;
        s.feed(1.0, 0);
        s.feed(2.0, 0.2f);
        const double speechEnd = s.t;
        s.feed(3.8, 0);
        CHECK(s.ready == 0); // not yet
        CHECK(s.vad.speaking());
        CHECK(s.vad.countdownFraction() < 0.1f); // ring almost empty
        s.feed(0.6, 0);
        CHECK(s.ready == 1);
        CHECK(std::fabs((s.readyAt - speechEnd) - 4.0) < 0.12);
        CHECK(s.vad.hasUtterance());
        auto u            = s.vad.takeUtterance();
        const double secs = double(u.size()) / 16000; // pre-roll .3 + speech 2 + tail .4
        CHECK(secs > 2.4 && secs < 3.1);
        CHECK(!s.vad.speaking());
    }
    { // 3.5 s pauses mid-sentence must NOT split the utterance
        Sim s;
        s.feed(1.0, 0);
        s.feed(1.5, 0.2f);
        s.feed(3.5, 0);
        s.feed(1.5, 0.2f);
        CHECK(s.ready == 0 && s.started == 1);
        s.feed(4.2, 0);
        CHECK(s.ready == 1);
        CHECK(s.vad.takeUtterance().size() > size_t(16000 * 4.5));
    }
    { // click (40 ms) never starts; 250 ms blip is discarded, not transcribed
        Sim s;
        s.feed(1.0, 0);
        s.feed(0.04, 0.5f);
        s.feed(1.0, 0);
        CHECK(s.started == 0);
        s.feed(0.25, 0.2f);
        s.feed(4.5, 0);
        CHECK(s.ready == 0 && s.discarded == 1);
    }
    { // muted (SWAN is speaking) => nothing is heard
        Sim s;
        s.feed(1.0, 0);
        s.vad.setMuted(true);
        s.feed(3.0, 0.3f);
        s.feed(5.0, 0);
        CHECK(s.started == 0 && s.ready == 0);
        s.vad.setMuted(false);
        s.feed(0.5, 0);
        s.feed(2.0, 0.2f);
        s.feed(4.3, 0);
        CHECK(s.ready == 1);
    }
    { // loud room noise raises the floor instead of triggering forever
        Sim s;
        s.feed(0.5, 0);
        for (int i = 0; i < 100; ++i)
            s.feed(0.1, 0.004f);
        CHECK(s.started == 0);
    }
    { // SPSC ring round trip + overflow protection
        SpscRing r(8);
        float in[12], out[12];
        for (int i = 0; i < 12; ++i)
            in[i] = float(i);
        CHECK(r.push(in, 12) == 8);
        CHECK(r.pop(out, 5) == 5 && out[4] == 4.f);
        CHECK(r.push(in, 12) == 5);
        CHECK(r.pop(out, 12) == 8);
    }
    std::printf(g_fail ? "FAILED (%d)\n" : "swan_vad_test: ALL PASS\n", g_fail);
    return g_fail;
}
