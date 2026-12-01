/**
    lifecycle_test.cpp — start/stop/restart and error-path checks for the
    transport core, i.e. the paths the Max externals drive from messages,
    dsp64 callbacks and object destruction.
*/

#include "../source/common/rtpopus_core.h"

#include <chrono>
#include <cmath>

#ifndef M_PI // MSVC does not define it without _USE_MATH_DEFINES
#define M_PI 3.14159265358979323846
#endif
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

static int failures = 0;

static void check(bool cond, const char* what)
{
    printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    if (!cond) {
        ++failures;
    }
}

static bool wait_status(rtpopus::Status& status, const char* want, int timeout_ms)
{
    auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    std::string kind, text;
    int value = 0;
    while (Clock::now() < deadline) {
        while (status.pop(kind, text, value)) {
            if (kind == want) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

int main()
{
    rtpopus::Config cfg;
    cfg.port = 5310;
    cfg.samplerate = 48000;
    cfg.jitter_latency_ms = 40;
    cfg.buffer_ms = 40;

    printf("== lifecycle ==\n");

    // 1. start / stop / start again
    {
        rtpopus::Receiver r;
        check(r.start(cfg), "receiver starts");
        check(wait_status(r.status(), "started", 2000), "receiver reports 'started'");
        r.stop();
        check(!r.running(), "receiver stops");
        check(r.start(cfg), "receiver restarts after stop");
        r.stop();
    }

    // 2. calling start() twice is safe (it tears down first)
    {
        rtpopus::Receiver r;
        check(r.start(cfg), "start #1");
        check(r.start(cfg), "start #2 without stop");
        check(r.running(), "still running after double start");
        r.stop();
    }

    // 3. invalid multicast group: element fails, the error reaches the status queue
    {
        rtpopus::Config bad_mc = cfg;
        bad_mc.port = 5311;
        bad_mc.multicast = "239.0.0.999";
        rtpopus::Receiver r;
        bool started = r.start(bad_mc);
        bool errored = wait_status(r.status(), "error", 3000);
        check(!started || errored, "invalid multicast group reports an error");
        r.stop();
    }

    // 4. unresolvable destination: must not hang or crash (GStreamer treats a
    //    missing UDP client as a log-level warning, so no bus error here)
    {
        rtpopus::Config bad = cfg;
        bad.host = "no-such-host.invalid";
        bad.channels = 1;
        rtpopus::Sender s;
        check(s.start(bad), "sender accepts an unresolvable host");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        float block[64] = {0};
        s.write(block, 64);
        check(s.running(), "sender keeps running with an unresolvable host");
        s.stop();
        check(!s.running(), "sender stops cleanly afterwards");
    }

    // 5. rapid create/destroy churn (what closing a patcher repeatedly does)
    {
        bool ok = true;
        for (int i = 0; i < 12; ++i) {
            rtpopus::Sender s;
            rtpopus::Receiver r;
            ok = ok && s.start(cfg) && r.start(cfg);
            float block[64 * 2] = {0};
            s.write(block, 64);
            r.read(block, 64);
            s.stop();
            r.stop();
        }
        check(ok, "12 start/stop cycles complete");
    }

    // 6. audio still flows after all of the above
    {
        rtpopus::Receiver r;
        rtpopus::Sender s;
        check(r.start(cfg) && s.start(cfg), "final pair starts");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        std::vector<float> in(64 * 2), out(64 * 2);
        double phase = 0.0;
        double sumsq = 0.0;
        long long count = 0;
        auto t0 = Clock::now();
        for (int b = 0; b < 200; ++b) { // ~0.26 s
            for (int i = 0; i < 64; ++i) {
                float v = (float)(0.5 * sin(phase));
                phase += 2.0 * M_PI * 1000.0 / 48000.0;
                in[i * 2] = in[i * 2 + 1] = v;
            }
            s.write(in.data(), 64);
            r.read(out.data(), 64);
            if (b > 80) {
                for (int i = 0; i < 64; ++i) {
                    sumsq += (double)out[i * 2] * out[i * 2];
                    ++count;
                }
            }
            std::this_thread::sleep_until(t0 + std::chrono::microseconds((b + 1) * 64LL * 1000000LL / 48000));
        }
        double rms = count ? sqrt(sumsq / count) : 0.0;
        check(rms > 0.1, "audio flows after lifecycle churn");
        s.stop();
        r.stop();
    }

    printf("  result: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
