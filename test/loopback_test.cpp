/**
    loopback_test.cpp — real-time RTP/Opus loopback check for rtpopus_core.

    Plays the role of Max: streams 64-frame blocks of a 1 kHz sine through
    rtpopus::Sender on 127.0.0.1, reads them back through rtpopus::Receiver at
    the DAC rate, and reports level, pitch, buffer depth and dropouts.

    usage: loopback_test [seconds] [port] [samplerate] [channels] [buffer_ms]
                         [jitter_ms] [sender_clock_ppm]

    sender_clock_ppm simulates a sender whose clock differs from the local DAC
    clock: the sine is generated (and sent) at 1 + ppm/1e6 times the rate at
    which the receiver is consumed.  This exercises the drift resampler in both
    directions, which is what happens between two real audio interfaces.

    Build: see README ("Testing the transport on the command line").
*/

#include "../source/common/rtpopus_core.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#ifndef M_PI // MSVC does not define it without _USE_MATH_DEFINES
#define M_PI 3.14159265358979323846
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

int main(int argc, char** argv)
{
    const int seconds = argc > 1 ? atoi(argv[1]) : 5;
    const int port = argc > 2 ? atoi(argv[2]) : 5004;
    const int samplerate = argc > 3 ? atoi(argv[3]) : 48000;
    const int channels = argc > 4 ? atoi(argv[4]) : 2;
    const int buffer_ms = argc > 5 ? atoi(argv[5]) : 60;
    const int jitter_ms = argc > 6 ? atoi(argv[6]) : 60;
    const double ppm = argc > 7 ? atof(argv[7]) : 0.0;
    const double gen_ratio = 1.0 + ppm / 1e6;
    const int block = 64;

    rtpopus::Config cfg;
    cfg.port = port;
    cfg.payload = 96;
    cfg.samplerate = samplerate;
    cfg.jitter_latency_ms = jitter_ms;
    cfg.buffer_ms = buffer_ms;
    cfg.channels = channels;
    cfg.bitrate_kbps = 128;
    cfg.host = "127.0.0.1";

    rtpopus::Receiver receiver;
    if (!receiver.start(cfg)) {
        fprintf(stderr, "receiver failed to start\n");
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    rtpopus::Sender sender;
    if (!sender.start(cfg)) {
        fprintf(stderr, "sender failed to start\n");
        return 1;
    }

    std::vector<float> in(static_cast<size_t>(block * 2 + 8) * channels);
    std::vector<float> out(static_cast<size_t>(block) * 2);
    double gen_frac = 0.0;

    double phase = 0.0;
    const double inc = 2.0 * M_PI * 1000.0 / samplerate;

    const int warmup_blocks = samplerate / block; // 1 s for the buffers to settle
    const int total_blocks = seconds * samplerate / block;

    double sum_sq = 0.0;
    long long measured = 0;
    int zero_crossings = 0;
    int silent_blocks = 0;
    int clipped = 0;
    float peak = 0.0f;
    float prev = 0.0f;
    int fifo_min_ms = 1 << 30;
    int fifo_max_ms = 0;

    auto t0 = Clock::now();
    for (int b = 0; b < total_blocks; ++b) {
        gen_frac += block * gen_ratio;
        int ngen = static_cast<int>(gen_frac);
        gen_frac -= ngen;
        if (ngen > 0) {
            for (int i = 0; i < ngen; ++i) {
                float s = static_cast<float>(0.5 * sin(phase));
                phase += inc;
                if (phase > 2.0 * M_PI) {
                    phase -= 2.0 * M_PI;
                }
                for (int c = 0; c < channels; ++c) {
                    in[i * channels + c] = (c == 0) ? s : 0.5f * s;
                }
            }
            sender.write(in.data(), ngen);
        }
        receiver.read(out.data(), block);

        if (b >= warmup_blocks) {
            bool all_zero = true;
            for (int i = 0; i < block; ++i) {
                float l = out[i * 2];
                sum_sq += static_cast<double>(l) * l;
                peak = std::max(peak, std::fabs(l));
                if (l != 0.0f) {
                    all_zero = false;
                }
                if (std::fabs(l) > 1.0f) {
                    ++clipped;
                }
                if ((l >= 0.0f) != (prev >= 0.0f)) {
                    ++zero_crossings;
                }
                prev = l;
                ++measured;
            }
            if (all_zero) {
                ++silent_blocks;
            }
            int fill_ms = receiver.buffer_ms();
            if (fill_ms > 0) {
                fifo_min_ms = std::min(fifo_min_ms, fill_ms);
                fifo_max_ms = std::max(fifo_max_ms, fill_ms);
            }
        }

        auto target = t0 + std::chrono::microseconds(
                               static_cast<long long>((b + 1) * block) * 1000000LL / samplerate);
        std::this_thread::sleep_until(target);
    }

    std::string kind, text;
    int value = 0;
    while (receiver.status().pop(kind, text, value)) {
        if (kind == "error" || kind == "warning") {
            printf("[receiver] %-9s %s\n", kind.c_str(), text.c_str());
        }
    }
    while (sender.status().pop(kind, text, value)) {
        if (kind == "error" || kind == "warning") {
            printf("[sender]   %-9s %s\n", kind.c_str(), text.c_str());
        }
    }

    const double seconds_measured = measured ? static_cast<double>(measured) / samplerate : 1.0;
    const double rms = measured ? sqrt(sum_sq / measured) : 0.0;
    const double freq = zero_crossings / 2.0 / seconds_measured;

    printf("\n== loopback %d Hz, %d ch, buffer %d ms, jitter %d ms ==\n", samplerate, channels,
           buffer_ms, jitter_ms);
    printf("  rms             : %.4f   (sine rms = 0.3536)\n", rms);
    printf("  peak            : %.4f\n", peak);
    printf("  frequency       : %.1f Hz (expected 1000.0)\n", freq);
    printf("  fifo depth      : %d..%d ms (target %d)\n", fifo_min_ms == (1 << 30) ? -1 : fifo_min_ms,
           fifo_max_ms, buffer_ms);
    printf("  silent blocks   : %d / %d\n", silent_blocks, total_blocks - warmup_blocks);
    printf("  clipped samples : %d\n", clipped);
    printf("  underruns       : %d\n", receiver.underruns());
    printf("  sender drops    : %d frames\n", sender.dropped_frames());

    bool ok = rms > 0.15 && rms < 0.45 && clipped == 0 && freq > 995.0 && freq < 1005.0 &&
              silent_blocks < 3 && receiver.underruns() < 3;

    sender.stop();
    receiver.stop();

    printf("  verdict         : %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
