/**
    rtpopus_core.h — transport layer for the max-rtpopus package.

    PortAudio-free, Max-free C++ used by both externals:

        rtpopus.send~     signal in  -> Opus -> RTP/UDP  (Sender)
        rtpopus.receive~  RTP/UDP -> Opus -> signal out   (Receiver)

    Threading contract (important):

        audio thread (Max perform64)
            Sender::write()    — non-blocking, lock free, never allocates
            Receiver::read()   — non-blocking, lock free, never allocates

        worker thread (owned by the class)
            pulls/pushes GStreamer buffers, runs the drift resampler

        main thread (Max)
            start()/stop(), pop_status()

    All GStreamer objects are created/destroyed on the calling (Max main)
    thread; the worker thread only pushes/pulls already-created elements.

    Copyright (c) 2026. MIT licence, see LICENSE.
*/

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace rtpopus {

struct Config {
    // Sender + receiver
    int port = 5004;
    int payload = 96;          // RTP dynamic payload type (96..127)
    int channels = 2;          // sender: wire channel count (1 or 2)
    int samplerate = 48000;    // Max DSP samplerate (device rate)

    // Sender
    std::string host = "127.0.0.1";
    int bitrate_kbps = 128;

    // Receiver
    std::string multicast;     // e.g. "239.1.2.3"; empty = unicast
    int jitter_latency_ms = 60;   // rtpjitterbuffer latency
    int buffer_ms = 60;           // target fill of the output FIFO
};

/*  Single-producer / single-consumer interleaved float FIFO.

    Producer and consumer touch different ends of a preallocated buffer and
    only share two atomic indices, so the audio thread never blocks and never
    allocates.  Overruns are dropped by the producer, underruns are the
    consumer's problem.
*/
class AudioFifo {
  public:
    void configure(int channels, int capacity_frames);
    void reset();

    /** Producer side. Returns frames accepted (may be < frames). */
    int write(const float* interleaved, int frames);

    /** Consumer side, never blocks. Returns frames read (may be < frames). */
    int read(float* interleaved, int frames);

    int available() const;   // frames readable
    int space() const;       // frames writable
    int channels() const { return channels_; }
    bool ready() const { return cap_samples_ > 0; }

  private:
    std::vector<float> buf_;
    std::atomic<uint64_t> rd_{0};
    std::atomic<uint64_t> wr_{0};
    uint64_t cap_samples_ = 0;
    int channels_ = 2;
};

/*  Status sink: the worker thread posts text, Max polls it from a clock on
    the main thread.  No Max calls are ever made from a non-main thread.
*/
class Status {
  public:
    struct Msg {
        std::string kind; // "started" "stopped" "error" "warning" "eos"
                          // "buffer" "underruns" "dropped"
        std::string text;
        int value = 0;
    };

    void post(const char* kind, const std::string& text = "", int value = 0);
    bool pop(std::string& kind, std::string& text, int& value);

  private:
    std::mutex mutex_;
    std::vector<Msg> queue_;
};

/* ---------------------------------------------------------------- Sender */

class Sender {
  public:
    Sender() = default;
    ~Sender();
    Sender(const Sender&) = delete;
    Sender& operator=(const Sender&) = delete;

    /** Build and start the pipeline. Main thread only. */
    bool start(const Config& cfg);
    /** Tear the pipeline down, joins the worker. Main thread only. */
    void stop();

    bool running() const { return running_.load(std::memory_order_acquire); }
    int channels() const { return channels_.load(std::memory_order_acquire); }
    int samplerate() const { return samplerate_.load(std::memory_order_acquire); }

    /** Audio thread. Non-blocking. */
    void write(const float* interleaved, int frames);

    Status& status() { return status_; }
    int dropped_frames() const { return dropped_frames_.load(); }

  private:
    void thread_main();

    Config cfg_;
    AudioFifo fifo_;
    Status status_;

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> quit_{false};
    std::atomic<int> channels_{2};
    std::atomic<int> samplerate_{48000};
    std::atomic<int> dropped_frames_{0};

    void* pipeline_ = nullptr;   // GstElement*
    void* appsrc_ = nullptr;     // GstElement*
    void* bus_ = nullptr;        // GstBus*
};

/* -------------------------------------------------------------- Receiver */

class Receiver {
  public:
    Receiver() = default;
    ~Receiver();
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;

    bool start(const Config& cfg);
    void stop();

    bool running() const { return running_.load(std::memory_order_acquire); }
    int channels() const { return channels_.load(std::memory_order_acquire); }
    int samplerate() const { return samplerate_.load(std::memory_order_acquire); }

    /** Audio thread. Non-blocking; always fills `frames` interleaved frames.
        Until the output FIFO reaches the configured target depth the output
        is silence (startup priming), and dropouts are faded to zero. */
    int read(float* interleaved, int frames);

    Status& status() { return status_; }
    int underruns() const { return underruns_.load(); }
    int buffer_ms() const { return buffer_ms_.load(); }

  private:
    void thread_main();
    int process_input(const float* interleaved, int frames);

    Config cfg_;
    AudioFifo out_fifo_;
    Status status_;

    // Drift resampler state, worker thread only.
    std::vector<float> ring_;
    uint64_t ring_mask_ = 0;
    uint64_t ring_rd_ = 0;
    uint64_t ring_count_ = 0;
    double phase_ = 0.0;
    double rate_scale_ = 1.0;
    int target_frames_ = 0;
    int prime_frames_ = 0;
    std::vector<float> scratch_;

    // Underrun fade, audio thread only.
    float fade_last_[2] = {0.0f, 0.0f};

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> quit_{false};
    std::atomic<int> channels_{2};
    std::atomic<int> samplerate_{48000};
    std::atomic<int> underruns_{0};
    std::atomic<int> buffer_ms_{0};
    std::atomic<bool> primed_{false};

    void* pipeline_ = nullptr;
    void* appsink_ = nullptr;
    void* bus_ = nullptr;
};

/** One-time gst_init(); safe to call from any thread. */
void init_gstreamer();

} // namespace rtpopus
