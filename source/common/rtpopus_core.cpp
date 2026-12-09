/**
    rtpopus_core.cpp — GStreamer RTP/Opus transport used by the externals.
    See rtpopus_core.h for the threading contract.

    Rate control in a nutshell:

        decoded frames arrive from the network at the sender's clock
        (nominally 48 kHz), Max consumes samples at its own DAC clock.
        Those clocks always differ by a few ppm, so a naive FIFO either
        drains (dropouts) or grows forever (latency creep).

        The receiver resamples while it forwards: it consumes every incoming
        frame and produces frames * rate_scale output frames, where
        rate_scale tracks the output FIFO depth.  If the FIFO is too full we
        consume input slightly faster (rate_scale > 1), if it is too empty we
        stretch (rate_scale < 1).  The correction is clipped to +/-0.3 %,
        i.e. at most ~5 cents of pitch, which is inaudible in practice.
*/

/* glib/GStreamer may pull in <windows.h> on Windows, whose min/max macros
   would break the std::min/std::max calls below. */
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cwchar>
#endif

#include "rtpopus_core.h"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>

#if defined(__APPLE__)
#include <dlfcn.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>

namespace rtpopus {

/* ------------------------------------------------------------------ utils */

static bool debug_enabled()
{
    static const bool enabled = std::getenv("RTPOPUS_DEBUG") != nullptr;
    return enabled;
}

/* Release zips carry a shared runtime next to externals/: dylibs/DLLs in
   <package>/support and plugins in <package>/lib/gstreamer-1.0 (see
   tools/bundle_macos_deps.sh and tools/collect_gstreamer_runtime.py). Find
   those from the loaded module, because Max may install the package anywhere
   and a relocated GStreamer cannot rely on its compiled-in prefix. */
static std::string g_packaged_plugin_dir;
#if defined(__APPLE__)
static std::string g_packaged_scanner;
#endif

static std::filesystem::path module_directory()
{
#if defined(_WIN32)
    static const int module_marker = 0; // any address inside this module
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_marker), &self)) {
        return {};
    }
    wchar_t path[MAX_PATH];
    const DWORD len = GetModuleFileNameW(self, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::filesystem::path(std::wstring(path, len)).parent_path();
#elif defined(__APPLE__)
    static const int module_marker = 0; // an address inside this image
    Dl_info info;
    if (dladdr(&module_marker, &info) && info.dli_fname) {
        return std::filesystem::path(info.dli_fname).parent_path();
    }
    return {};
#else
    return {};
#endif
}

static bool path_is_directory(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::is_directory(path, ec);
}

static bool path_is_regular_file(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

/* GStreamer takes UTF-8 paths; std::filesystem::path::string() is only UTF-8
   on Unix, so convert from wide on Windows. */
static std::string path_to_utf8(const std::filesystem::path& path)
{
#if defined(_WIN32)
    const std::wstring wide = path.wstring();
    gchar* utf8 = g_utf16_to_utf8(reinterpret_cast<const gunichar2*>(wide.c_str()), -1,
                                  nullptr, nullptr, nullptr);
    if (!utf8) {
        return {};
    }
    std::string out(utf8);
    g_free(utf8);
    return out;
#else
    return path.string();
#endif
}

/* Walk up from the module to the package root (the directory holding
   package-info.json), then note the packaged plugins and, on macOS, the plugin
   scanner. Leaves everything empty for a non-package build (e.g. the test
   binaries), which keeps GStreamer's normal search path. */
static void discover_package_runtime()
{
    std::filesystem::path dir = module_directory();
    std::filesystem::path root;
    while (!dir.empty()) {
        if (path_is_regular_file(dir / "package-info.json")) {
            root = dir;
            break;
        }
        const std::filesystem::path parent = dir.parent_path();
        if (parent == dir) {
            break;
        }
        dir = parent;
    }
    if (root.empty()) {
        return;
    }

    const std::filesystem::path plugins = root / "lib" / "gstreamer-1.0";
    if (path_is_directory(plugins)) {
        g_packaged_plugin_dir = path_to_utf8(plugins);
    }

#if defined(__APPLE__)
    const std::filesystem::path scanner = root / "support" / "gst-plugin-scanner";
    if (path_is_regular_file(scanner)) {
        g_packaged_scanner = path_to_utf8(scanner);
        // gst_init() decides where the helper lives, so set this first.
        g_setenv("GST_PLUGIN_SCANNER", g_packaged_scanner.c_str(), TRUE);
    }
#endif
}

/* True when the registry already knows the element. Used to avoid adding a
   second copy of a plugin that a system GStreamer already provides. */
static bool element_available(const char* name)
{
    GstPluginFeature* feature =
        gst_registry_find_feature(gst_registry_get(), name, GST_TYPE_ELEMENT_FACTORY);
    if (feature) {
        gst_object_unref(feature);
        return true;
    }
    return false;
}

void init_gstreamer()
{
    static std::once_flag once;
    std::call_once(once, [] {
        discover_package_runtime();
        gst_init(nullptr, nullptr);
        // Keep GStreamer's own chatter out of Max's console; real problems
        // arrive through the bus and are reported on the status outlet.
        gst_debug_set_default_threshold(GST_LEVEL_WARNING);
        if (!g_packaged_plugin_dir.empty()) {
            // Without a system GStreamer the compiled-in plugin path does not
            // exist, so the package must supply every element. If the system
            // already has them, leave its registry alone: registering the same
            // plugin names twice just spams the Max console.
            static const char* const needed[] = {
                "appsrc",        "appsink",       "capsfilter", "queue",
                "audioconvert",  "audioresample", "opusenc",    "opusdec",
                "rtpopuspay",    "rtpopusdepay",  "udpsink",    "udpsrc",
                "rtpjitterbuffer"};
            bool missing = false;
            for (const char* name : needed) {
                if (!element_available(name)) {
                    missing = true;
                    break;
                }
            }
            if (missing) {
                gst_registry_scan_path(gst_registry_get(), g_packaged_plugin_dir.c_str());
            }
        }
        if (debug_enabled()) {
            fprintf(stderr, "[rtpopus] plugins: %s\n",
                    g_packaged_plugin_dir.empty() ? "GStreamer defaults"
                                                  : g_packaged_plugin_dir.c_str());
#if defined(__APPLE__)
            if (!g_packaged_scanner.empty()) {
                fprintf(stderr, "[rtpopus] plugin scanner: %s\n",
                        g_packaged_scanner.c_str());
            }
#endif
        }
    });
}

static std::string pipeline_error_text(const char* side, const GError* err)
{
    std::string message = err ? err->message : "unknown";
    // A plugin that never loaded surfaces as "no element \"x\""; say where we
    // looked, because that is the only part the user can act on.
    if (message.find("no element") != std::string::npos) {
        message += "; plugins searched: ";
        message += g_packaged_plugin_dir.empty() ? "GStreamer defaults" : g_packaged_plugin_dir;
    }
    return std::string(side) + ": cannot build pipeline: " + message;
}

static std::string sanitize_host(const std::string& in)
{
    std::string out;
    for (char c : in) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == ':' || c == '_') {
            out.push_back(c);
        }
    }
    return out.empty() ? std::string("127.0.0.1") : out;
}

static std::string make_sender_pipeline(const Config& cfg)
{
    char buf[1024];
    snprintf(buf, sizeof(buf),
             "appsrc name=src is-live=true format=time block=false "
             "max-bytes=1000000 leaky-type=downstream ! "
             "audioresample ! audioconvert ! "
             "audio/x-raw,rate=48000,channels=%d ! "
             "opusenc bitrate=%d ! "
             "rtpopuspay pt=%d ! "
             "udpsink host=%s port=%d sync=false async=false",
             cfg.channels, cfg.bitrate_kbps * 1000, cfg.payload,
             sanitize_host(cfg.host).c_str(), cfg.port);
    return buf;
}

static std::string make_receiver_pipeline(const Config& cfg)
{
    char buf[1280];
    std::string udpsrc = "udpsrc port=" + std::to_string(cfg.port);
    if (!cfg.multicast.empty()) {
        udpsrc += " address=" + sanitize_host(cfg.multicast) + " auto-multicast=true";
    }
    snprintf(buf, sizeof(buf),
             "%s caps=\"application/x-rtp,media=(string)audio,"
             "encoding-name=(string)OPUS,clock-rate=(int)48000,payload=(int)%d\" ! "
             "rtpjitterbuffer latency=%d ! "
             "rtpopusdepay ! opusdec ! "
             "audioconvert ! audioresample ! "
             "audio/x-raw,format=F32LE,layout=interleaved,rate=%d,channels=2 ! "
             "appsink name=sink sync=false max-buffers=200 drop=false wait-on-eos=false",
             udpsrc.c_str(), cfg.payload, cfg.jitter_latency_ms, cfg.samplerate);
    return buf;
}

/* Drain bus messages without blocking. Returns false on a fatal error. */
static bool poll_bus(void* bus_void, Status& status, const char* who)
{
    if (!bus_void) {
        return true;
    }
    GstBus* bus = GST_BUS(bus_void);
    bool ok = true;
    while (GstMessage* msg = gst_bus_timed_pop_filtered(
               bus, 0, static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_WARNING | GST_MESSAGE_EOS))) {
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError* err = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(msg, &err, &debug);
            char text[512];
            snprintf(text, sizeof(text), "%s: %s", who, err ? err->message : "unknown error");
            status.post("error", text);
            if (err) {
                g_error_free(err);
            }
            g_free(debug);
            ok = false;
        }
        else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_WARNING) {
            GError* err = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_warning(msg, &err, &debug);
            char text[512];
            snprintf(text, sizeof(text), "%s: %s", who, err ? err->message : "warning");
            status.post("warning", text);
            if (err) {
                g_error_free(err);
            }
            g_free(debug);
        }
        else {
            status.post("eos", who);
        }
        gst_message_unref(msg);
    }
    return ok;
}

/* Destroy a pipeline together with the cached bus/appsrc/appsink. */
static void teardown(void*& pipeline, void*& element, void*& bus)
{
    if (pipeline) {
        gst_element_set_state(GST_ELEMENT(pipeline), GST_STATE_NULL);
    }
    if (bus) {
        gst_object_unref(GST_BUS(bus));
        bus = nullptr;
    }
    if (element) {
        gst_object_unref(GST_ELEMENT(element));
        element = nullptr;
    }
    if (pipeline) {
        gst_object_unref(GST_ELEMENT(pipeline));
        pipeline = nullptr;
    }
}

/* --------------------------------------------------------------- AudioFifo */

void AudioFifo::configure(int channels, int capacity_frames)
{
    int cap = 1;
    while (cap < capacity_frames) {
        cap <<= 1;
    }
    channels_ = channels > 0 ? channels : 1;
    cap_samples_ = static_cast<uint64_t>(cap) * channels_;
    buf_.assign(static_cast<size_t>(cap_samples_), 0.0f);
    reset();
}

void AudioFifo::reset()
{
    rd_.store(0, std::memory_order_relaxed);
    wr_.store(0, std::memory_order_relaxed);
}

int AudioFifo::write(const float* interleaved, int frames)
{
    if (!cap_samples_ || !interleaved || frames <= 0) {
        return 0;
    }
    const uint64_t ch = static_cast<uint64_t>(channels_);
    uint64_t w = wr_.load(std::memory_order_relaxed);
    uint64_t r = rd_.load(std::memory_order_acquire);
    uint64_t free_samples = cap_samples_ - (w - r);
    uint64_t want = static_cast<uint64_t>(frames) * ch;
    uint64_t n = std::min(want, free_samples);
    n -= n % ch;
    if (!n) {
        return 0;
    }
    uint64_t pos = w & (cap_samples_ - 1);
    uint64_t first = std::min(n, cap_samples_ - pos);
    std::memcpy(&buf_[pos], interleaved, static_cast<size_t>(first) * sizeof(float));
    if (n > first) {
        std::memcpy(&buf_[0], interleaved + first, static_cast<size_t>(n - first) * sizeof(float));
    }
    wr_.store(w + n, std::memory_order_release);
    return static_cast<int>(n / ch);
}

int AudioFifo::read(float* interleaved, int frames)
{
    if (!cap_samples_ || !interleaved || frames <= 0) {
        return 0;
    }
    const uint64_t ch = static_cast<uint64_t>(channels_);
    uint64_t r = rd_.load(std::memory_order_relaxed);
    uint64_t w = wr_.load(std::memory_order_acquire);
    uint64_t want = static_cast<uint64_t>(frames) * ch;
    uint64_t n = std::min(want, w - r);
    n -= n % ch;
    if (!n) {
        return 0;
    }
    uint64_t pos = r & (cap_samples_ - 1);
    uint64_t first = std::min(n, cap_samples_ - pos);
    std::memcpy(interleaved, &buf_[pos], static_cast<size_t>(first) * sizeof(float));
    if (n > first) {
        std::memcpy(interleaved + first, &buf_[0], static_cast<size_t>(n - first) * sizeof(float));
    }
    rd_.store(r + n, std::memory_order_release);
    return static_cast<int>(n / ch);
}

int AudioFifo::available() const
{
    if (!cap_samples_) {
        return 0;
    }
    return static_cast<int>((wr_.load(std::memory_order_acquire) - rd_.load(std::memory_order_acquire)) /
                            static_cast<uint64_t>(channels_));
}

int AudioFifo::space() const
{
    if (!cap_samples_) {
        return 0;
    }
    uint64_t used = wr_.load(std::memory_order_acquire) - rd_.load(std::memory_order_acquire);
    return static_cast<int>((cap_samples_ - used) / static_cast<uint64_t>(channels_));
}

/* ----------------------------------------------------------------- Status */

void Status::post(const char* kind, const std::string& text, int value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.size() > 32) {
        queue_.erase(queue_.begin(), queue_.begin() + 16);
    }
    queue_.push_back(Msg{kind ? kind : "info", text, value});
}

bool Status::pop(std::string& kind, std::string& text, int& value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.empty()) {
        return false;
    }
    kind = queue_.front().kind;
    text = queue_.front().text;
    value = queue_.front().value;
    queue_.erase(queue_.begin());
    return true;
}

/* ----------------------------------------------------------------- Sender */

Sender::~Sender()
{
    stop();
}

bool Sender::start(const Config& cfg)
{
    stop();
    init_gstreamer();

    cfg_ = cfg;
    cfg_.channels = (cfg_.channels == 1) ? 1 : 2;
    if (cfg_.payload < 96 || cfg_.payload > 127) {
        cfg_.payload = 96;
    }
    if (cfg_.samplerate < 8000) {
        cfg_.samplerate = 48000;
    }
    if (cfg_.bitrate_kbps < 6) {
        cfg_.bitrate_kbps = 6;
    }

    channels_.store(cfg_.channels, std::memory_order_release);
    samplerate_.store(cfg_.samplerate, std::memory_order_release);

    fifo_.configure(cfg_.channels, cfg_.samplerate); // up to 1 s of slack
    fifo_.reset();
    dropped_frames_.store(0);

    GError* err = nullptr;
    GstElement* pipeline = gst_parse_launch(make_sender_pipeline(cfg_).c_str(), &err);
    if (!pipeline || err) {
        const std::string text = pipeline_error_text("send", err);
        status_.post("error", text.c_str());
        if (err) {
            g_error_free(err);
        }
        if (pipeline) {
            gst_object_unref(pipeline);
        }
        return false;
    }

    GstElement* appsrc = gst_bin_get_by_name(GST_BIN(pipeline), "src");
    if (!appsrc) {
        status_.post("error", "send: appsrc missing from pipeline");
        gst_object_unref(pipeline);
        return false;
    }

    GstCaps* caps = gst_caps_new_simple("audio/x-raw", "format", G_TYPE_STRING, "F32LE", "layout",
                                        G_TYPE_STRING, "interleaved", "rate", G_TYPE_INT,
                                        cfg_.samplerate, "channels", G_TYPE_INT, cfg_.channels, nullptr);
    gst_app_src_set_caps(GST_APP_SRC(appsrc), caps);
    gst_caps_unref(caps);
    // Never block the feeder thread, never grow without bound: drop the
    // oldest audio if the network cannot keep up.
    g_object_set(appsrc, "block", FALSE, "leaky-type", 2 /* downstream */, nullptr);

    pipeline_ = pipeline;
    appsrc_ = appsrc;
    bus_ = gst_element_get_bus(pipeline);

    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        status_.post("error", "send: pipeline refused to start");
        teardown(pipeline_, appsrc_, bus_);
        return false;
    }

    quit_.store(false);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&Sender::thread_main, this);

    char text[200];
    snprintf(text, sizeof(text), "rtp://%s:%d opus %d ch @ %d Hz, %d kbps", cfg_.host.c_str(), cfg_.port,
             cfg_.channels, cfg_.samplerate, cfg_.bitrate_kbps);
    status_.post("started", text);
    return true;
}

void Sender::stop()
{
    if (!pipeline_) {
        return;
    }
    quit_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
    teardown(pipeline_, appsrc_, bus_);
    fifo_.reset();
    status_.post("stopped", "");
}

void Sender::write(const float* interleaved, int frames)
{
    if (!running_.load(std::memory_order_acquire) || !interleaved || frames <= 0) {
        return;
    }
    if (fifo_.channels() != channels_.load(std::memory_order_relaxed)) {
        return;
    }
    int wrote = fifo_.write(interleaved, frames);
    if (wrote < frames) {
        dropped_frames_.fetch_add(frames - wrote, std::memory_order_relaxed);
    }
}

void Sender::thread_main()
{
    const int ch = cfg_.channels;
    const int chunk = std::max(1, static_cast<int>(std::lround(cfg_.samplerate * 0.010))); // 10 ms
    const double ns_per_frame = 1e9 / static_cast<double>(cfg_.samplerate);
    std::vector<float> tmp(static_cast<size_t>(chunk) * ch);
    guint64 frames_pushed = 0;
    auto last_stats = std::chrono::steady_clock::now();
    int last_dropped = 0;
    int dbg_frames = 0;
    auto dbg_last = last_stats;

    while (!quit_.load(std::memory_order_acquire)) {
        if (!poll_bus(bus_, status_, "send")) {
            break;
        }
        int got = fifo_.read(tmp.data(), chunk);
        if (got <= 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        else {
            const gsize bytes = static_cast<gsize>(got) * ch * sizeof(float);
            GstBuffer* buffer = gst_buffer_new_allocate(nullptr, bytes, nullptr);
            gst_buffer_fill(buffer, 0, tmp.data(), bytes);
            GST_BUFFER_PTS(buffer) = static_cast<GstClockTime>(frames_pushed * ns_per_frame);
            GST_BUFFER_DURATION(buffer) = static_cast<GstClockTime>(got * ns_per_frame);
            frames_pushed += static_cast<guint64>(got);

            if (gst_app_src_push_buffer(GST_APP_SRC(appsrc_), buffer) != GST_FLOW_OK) {
                status_.post("error", "send: pipeline stopped accepting audio");
                break;
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (now - last_stats > std::chrono::seconds(2)) {
            last_stats = now;
            int dropped = dropped_frames_.load();
            if (dropped != last_dropped) {
                status_.post("dropped", "", dropped);
                last_dropped = dropped;
            }
        }
        if (debug_enabled() && got > 0) {
            dbg_frames += got;
            double secs = std::chrono::duration<double>(now - dbg_last).count();
            if (secs > 1.0) {
                fprintf(stderr, "[rtpopus send] %.0f frames/s pushed\n", dbg_frames / secs);
                dbg_frames = 0;
                dbg_last = now;
            }
        }
    }

    running_.store(false, std::memory_order_release);
    if (appsrc_) {
        gst_app_src_end_of_stream(GST_APP_SRC(appsrc_));
    }
}

/* --------------------------------------------------------------- Receiver */

Receiver::~Receiver()
{
    stop();
}

bool Receiver::start(const Config& cfg)
{
    stop();
    init_gstreamer();

    cfg_ = cfg;
    if (cfg_.samplerate < 8000) {
        cfg_.samplerate = 48000;
    }
    if (cfg_.payload < 96 || cfg_.payload > 127) {
        cfg_.payload = 96;
    }
    cfg_.jitter_latency_ms = std::max(10, cfg_.jitter_latency_ms);
    cfg_.buffer_ms = std::max(20, cfg_.buffer_ms);

    channels_.store(2, std::memory_order_release);
    samplerate_.store(cfg_.samplerate, std::memory_order_release);
    target_frames_ = cfg_.samplerate * cfg_.buffer_ms / 1000;
    prime_frames_ = target_frames_;
    buffer_ms_.store(0);

    out_fifo_.configure(2, cfg_.samplerate); // 1 s capacity
    out_fifo_.reset();
    underruns_.store(0);
    primed_.store(false, std::memory_order_release);

    uint64_t cap = 1;
    while (cap < static_cast<uint64_t>(cfg_.samplerate) / 2) {
        cap <<= 1;
    }
    ring_.assign(static_cast<size_t>(cap) * 2, 0.0f);
    ring_mask_ = cap - 1;
    ring_rd_ = 0;
    ring_count_ = 0;
    phase_ = 0.0;
    rate_scale_ = 1.0;
    fade_last_[0] = fade_last_[1] = 0.0f;

    GError* err = nullptr;
    GstElement* pipeline = gst_parse_launch(make_receiver_pipeline(cfg_).c_str(), &err);
    if (!pipeline || err) {
        const std::string text = pipeline_error_text("receive", err);
        status_.post("error", text.c_str());
        if (err) {
            g_error_free(err);
        }
        if (pipeline) {
            gst_object_unref(pipeline);
        }
        return false;
    }

    GstElement* appsink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    if (!appsink) {
        status_.post("error", "receive: appsink missing from pipeline");
        gst_object_unref(pipeline);
        return false;
    }
    g_object_set(appsink, "sync", FALSE, "max-buffers", 200, "drop", FALSE, nullptr);

    pipeline_ = pipeline;
    appsink_ = appsink;
    bus_ = gst_element_get_bus(pipeline);

    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        status_.post("error", "receive: pipeline failed to start (check port, payload type and multicast address)");
        teardown(pipeline_, appsink_, bus_);
        return false;
    }

    quit_.store(false);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&Receiver::thread_main, this);

    char text[200];
    snprintf(text, sizeof(text), "udp:%d opus, jitter %d ms, target %d ms", cfg_.port,
             cfg_.jitter_latency_ms, cfg_.buffer_ms);
    status_.post("started", text);
    return true;
}

void Receiver::stop()
{
    if (!pipeline_) {
        return;
    }
    quit_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
    teardown(pipeline_, appsink_, bus_);
    out_fifo_.reset();
    ring_count_ = 0;
    phase_ = 0.0;
    primed_.store(false, std::memory_order_release);
    status_.post("stopped", "");
}

int Receiver::read(float* interleaved, int frames)
{
    if (!interleaved || frames <= 0) {
        return 0;
    }
    const int ch = 2;
    int got = 0;

    if (running_.load(std::memory_order_acquire)) {
        // Startup / recovery gating: while the FIFO is below its target we
        // output silence instead of consuming, which lets the network buffer
        // build up to the configured depth before playback starts.
        if (!primed_.load(std::memory_order_acquire)) {
            if (out_fifo_.available() >= prime_frames_) {
                primed_.store(true, std::memory_order_release);
            }
        }
        if (primed_.load(std::memory_order_acquire)) {
            got = out_fifo_.read(interleaved, frames);
        }
    }

    if (got < frames) {
        // Fade the last sample to zero over ~0.7 ms so dropouts do not click.
        if (got > 0) {
            fade_last_[0] = interleaved[(got - 1) * ch + 0];
            fade_last_[1] = interleaved[(got - 1) * ch + 1];
        }
        float gain = 1.0f;
        const float step = 1.0f / 32.0f;
        for (int n = got; n < frames; ++n) {
            interleaved[n * ch + 0] = fade_last_[0] * gain;
            interleaved[n * ch + 1] = fade_last_[1] * gain;
            gain = gain > step ? gain - step : 0.0f;
        }
        if (got < frames && primed_.load(std::memory_order_acquire)) {
            underruns_.fetch_add(1, std::memory_order_relaxed);
            if (got == 0) {
                // Total starvation: refill to the target depth instead of
                // emitting a stream of micro-dropouts.
                primed_.store(false, std::memory_order_release);
            }
        }
    }
    return got;
}

int Receiver::process_input(const float* in, int frames)
{
    if (!ring_mask_ || frames <= 0) {
        return 0;
    }
    const int ch = 2;
    const uint64_t cap = ring_mask_ + 1;

    if (static_cast<uint64_t>(frames) > cap) {
        in += (frames - static_cast<int>(cap)) * ch;
        frames = static_cast<int>(cap);
    }
    if (ring_count_ + static_cast<uint64_t>(frames) > cap) { // overrun: keep newest
        uint64_t drop = ring_count_ + static_cast<uint64_t>(frames) - cap;
        ring_rd_ = (ring_rd_ + drop) & ring_mask_;
        ring_count_ -= drop;
    }
    for (int i = 0; i < frames; ++i) {
        uint64_t pos = (ring_rd_ + ring_count_) & ring_mask_;
        ring_[pos * ch + 0] = in[i * ch + 0];
        ring_[pos * ch + 1] = in[i * ch + 1];
        ++ring_count_;
    }

    // Drift correction.  The FIFO depth is the integral of the mismatch
    // between the network clock and the DAC clock, so steer it back to the
    // target: too full -> consume input faster, too empty -> stretch.
    int avail = out_fifo_.available();
    double err = static_cast<double>(avail - target_frames_) / static_cast<double>(target_frames_);
    err = std::max(-1.0, std::min(1.0, err));
    double want_scale = 1.0 - err * 0.0005;
    rate_scale_ += (want_scale - rate_scale_) * 0.05;
    rate_scale_ = std::max(0.997, std::min(1.003, rate_scale_));

    int want = static_cast<int>(std::llround(frames * rate_scale_));
    want = std::max(want, 1);
    want = std::min(want, out_fifo_.space());
    // Producing `want` frames at step = frames/want consumes exactly `frames`
    // input frames, so stretching (rate_scale > 1) can produce more output
    // frames than the ring holds without starving the interpolator.
    want = std::min(want, static_cast<int>(std::floor(ring_count_ * rate_scale_)));
    if (want <= 0) {
        return 0;
    }

    scratch_.resize(static_cast<size_t>(want) * ch);
    const double step = static_cast<double>(frames) / static_cast<double>(want);
    int produced = 0;
    for (int n = 0; n < want; ++n) {
        uint64_t i = static_cast<uint64_t>(phase_);
        if (i >= ring_count_) {
            break;
        }
        const double f = phase_ - static_cast<double>(i);
        // One frame of lookahead, holding the last frame at the block edge
        // (f is 0 there, so no audible artefact).
        const uint64_t j = (i + 1 < ring_count_) ? i + 1 : i;
        const float* a = &ring_[((ring_rd_ + i) & ring_mask_) * ch];
        const float* b = &ring_[((ring_rd_ + j) & ring_mask_) * ch];
        float* o = &scratch_[static_cast<size_t>(n) * ch];
        o[0] = static_cast<float>(a[0] + (b[0] - a[0]) * f);
        o[1] = static_cast<float>(a[1] + (b[1] - a[1]) * f);
        phase_ += step;
        ++produced;
    }
    if (produced <= 0) {
        return 0;
    }
    uint64_t consumed = static_cast<uint64_t>(phase_);
    consumed = std::min(consumed, ring_count_);
    ring_rd_ = (ring_rd_ + consumed) & ring_mask_;
    ring_count_ -= consumed;
    phase_ -= static_cast<double>(consumed);

    out_fifo_.write(scratch_.data(), produced);
    return produced;
}

void Receiver::thread_main()
{
    auto last_stats = std::chrono::steady_clock::now();
    int last_underruns = -1;
    int dbg_in = 0;
    int dbg_out = 0;
    auto dbg_last = last_stats;

    while (!quit_.load(std::memory_order_acquire)) {
        if (!poll_bus(bus_, status_, "receive")) {
            break;
        }

        GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(appsink_), 20 * GST_MSECOND);
        if (!sample) {
            continue;
        }
        GstBuffer* buffer = gst_sample_get_buffer(sample);
        GstMapInfo map;
        if (buffer && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            int frames = static_cast<int>(map.size / (sizeof(float) * 2));
            if (frames > 0) {
                int produced = process_input(reinterpret_cast<const float*>(map.data), frames);
                dbg_in += frames;
                dbg_out += produced;
            }
            gst_buffer_unmap(buffer, &map);
        }
        gst_sample_unref(sample);

        auto now = std::chrono::steady_clock::now();
        if (now - last_stats > std::chrono::seconds(2)) {
            last_stats = now;
            int ms = out_fifo_.available() * 1000 / cfg_.samplerate;
            buffer_ms_.store(ms, std::memory_order_relaxed);
            status_.post("buffer", "", ms);
            int under = underruns_.load();
            if (under != last_underruns) {
                status_.post("underruns", "", under);
                last_underruns = under;
            }
        }
        if (debug_enabled()) {
            double secs = std::chrono::duration<double>(now - dbg_last).count();
            if (secs > 1.0) {
                fprintf(stderr,
                        "[rtpopus receive] in %.0f/s out %.0f/s fifo %d ms (%d fr) ring %llu scale %.5f\n",
                        dbg_in / secs, dbg_out / secs, out_fifo_.available() * 1000 / cfg_.samplerate,
                        out_fifo_.available(), static_cast<unsigned long long>(ring_count_),
                        rate_scale_);
                dbg_in = dbg_out = 0;
                dbg_last = now;
            }
        }
    }

    running_.store(false, std::memory_order_release);
}

} // namespace rtpopus
