/**
    rtpopus.send~ — stream the incoming MSP signal as Opus over RTP/UDP.

    signal in (L, R)  ->  Opus (48 kHz)  ->  RTP  ->  UDP

    Attributes
        @host      destination address (default 127.0.0.1)
        @port      destination port    (default 5004)
        @payload   RTP payload type    (default 96, range 96..127)
        @bitrate   Opus bitrate in kbps (default 128; 6..510)
        @channels  1 or 2 to put on the wire (default 2; 1 = left inlet)
        @autostart start the pipeline when DSP starts (default 1)

    Messages
        start, stop

    Outlet (right): status messages — status started/stopped/eos, error <sym>,
                    warning <sym>, dropped <frames>

    Copyright (c) 2026. MIT licence, see license.md.
*/

/* ext.h includes <windows.h> on Windows, which defines min/max as macros and
   breaks std::min/std::max. Must come before every other include. */
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

// The C74 headers are C++-safe and declare ext_main with C linkage themselves
// (the SDK's own C++ examples include them unadorned), so no extern "C" block.
#include "ext.h"
#include "ext_obex.h"
#include "z_dsp.h"

#include "../common/rtpopus_core.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

/* --------------------------------------------------------------- object */

typedef struct _rtpopus_send {
    t_pxobject ob;
    t_symbol* host;
    long port;
    long payload;
    long bitrate;
    long channels;
    long autostart;
    void* status_outlet;
    void* poll_clock; // t_clock*
    struct SendImpl* impl;
} t_rtpopus_send;

struct SendImpl {
    rtpopus::Sender core;
    std::vector<float> scratch;
    int samplerate = 48000;
};

static t_class* s_send_class = nullptr;

/* ------------------------------------------------------------ prototypes */

static void* send_new(t_symbol* s, long argc, t_atom* argv);
static void send_free(t_rtpopus_send* x);
static void send_assist(t_rtpopus_send* x, void* b, long m, long a, char* s);
static void send_dsp64(t_rtpopus_send* x, t_object* dsp64, short* count, double samplerate,
                       long maxvectorsize, long flags);
static void send_perform64(t_rtpopus_send* x, t_object* dsp64, double** ins, long numins,
                           double** outs, long numouts, long sampleframes, long flags,
                           void* userparam);
static void send_start(t_rtpopus_send* x);
static void send_start_msg(t_rtpopus_send* x);
static void send_stop_msg(t_rtpopus_send* x);
static void send_tick(t_rtpopus_send* x);
static void send_restart(t_rtpopus_send* x);

static t_max_err send_host_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv);
static t_max_err send_port_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv);
static t_max_err send_payload_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv);
static t_max_err send_bitrate_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv);
static t_max_err send_channels_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv);

/* ------------------------------------------------------------- lifecycle */

void ext_main(void* r)
{
    rtpopus::init_gstreamer();

    t_class* c = class_new("rtpopus.send~", (method)send_new, (method)send_free,
                           (long)sizeof(t_rtpopus_send), 0L, A_GIMME, 0);

    class_addmethod(c, (method)send_start_msg, "start", 0);
    class_addmethod(c, (method)send_stop_msg, "stop", 0);
    class_addmethod(c, (method)send_dsp64, "dsp64", A_CANT, 0);
    class_addmethod(c, (method)send_assist, "assist", A_CANT, 0);

    CLASS_ATTR_SYM(c, "host", 0, t_rtpopus_send, host);
    CLASS_ATTR_ACCESSORS(c, "host", NULL, send_host_set);
    CLASS_ATTR_LONG(c, "port", 0, t_rtpopus_send, port);
    CLASS_ATTR_ACCESSORS(c, "port", NULL, send_port_set);
    CLASS_ATTR_LONG(c, "payload", 0, t_rtpopus_send, payload);
    CLASS_ATTR_ACCESSORS(c, "payload", NULL, send_payload_set);
    CLASS_ATTR_LONG(c, "bitrate", 0, t_rtpopus_send, bitrate);
    CLASS_ATTR_ACCESSORS(c, "bitrate", NULL, send_bitrate_set);
    CLASS_ATTR_LONG(c, "channels", 0, t_rtpopus_send, channels);
    CLASS_ATTR_ACCESSORS(c, "channels", NULL, send_channels_set);
    CLASS_ATTR_LONG(c, "autostart", 0, t_rtpopus_send, autostart);
    CLASS_ATTR_FILTER_CLIP(c, "channels", 1, 2);
    CLASS_ATTR_FILTER_CLIP(c, "payload", 96, 127);

    class_dspinit(c);
    class_register(CLASS_BOX, c);
    s_send_class = c;
}

static void* send_new(t_symbol* s, long argc, t_atom* argv)
{
    t_rtpopus_send* x = (t_rtpopus_send*)object_alloc(s_send_class);
    if (!x) {
        return nullptr;
    }

    x->impl = new SendImpl();
    x->host = gensym("127.0.0.1");
    x->port = 5004;
    x->payload = 96;
    x->bitrate = 128;
    x->channels = 2;
    x->autostart = 1;
    x->status_outlet = nullptr;
    x->poll_clock = nullptr;

    dsp_setup((t_pxobject*)x, 2); // signal inlets: L, R
    x->status_outlet = outlet_new(x, nullptr);
    x->poll_clock = clock_new(x, (method)send_tick);

    attr_args_process(x, argc, argv);
    return x;
}

static void send_free(t_rtpopus_send* x)
{
    if (x->poll_clock) {
        clock_unset((t_clock*)x->poll_clock);
        clock_free((t_clock*)x->poll_clock);
        x->poll_clock = nullptr;
    }
    if (x->impl) {
        // Null the pointer before deleting so a perform64 in flight during
        // teardown sees "no implementation" instead of a dangling pointer.
        struct SendImpl* impl = x->impl;
        x->impl = nullptr;
        impl->core.stop();
        delete impl;
    }
    dsp_free((t_pxobject*)x);
}

static void send_assist(t_rtpopus_send* x, void* b, long m, long a, char* s)
{
    if (m == ASSIST_INLET) {
        snprintf_zero(s, 256, "signal in (%s)", a == 0 ? "left" : "right");
    }
    else {
        snprintf_zero(s, 256, "status: status/error/warning/dropped");
    }
}

/* --------------------------------------------------------------- control */

static void send_restart(t_rtpopus_send* x)
{
    if (!x->impl || !x->impl->core.running()) {
        return;
    }
    x->impl->core.stop();
    send_start(x);
}

static void send_start(t_rtpopus_send* x)
{
    if (!x->impl || x->impl->core.running()) {
        return;
    }

    int sr = (int)std::lround(sys_getsr());
    if (sr < 8000) {
        sr = x->impl->samplerate;
    }

    rtpopus::Config cfg;
    cfg.host = (x->host && x->host->s_name) ? x->host->s_name : "127.0.0.1";
    cfg.port = (int)std::max(1L, std::min(65535L, x->port));
    cfg.payload = (int)std::max(96L, std::min(127L, x->payload));
    cfg.bitrate_kbps = (int)std::max(6L, std::min(510L, x->bitrate));
    cfg.channels = (x->channels == 1) ? 1 : 2;
    cfg.samplerate = sr;

    x->impl->core.start(cfg);
    if (x->poll_clock) {
        clock_delay((t_clock*)x->poll_clock, 0);
    }
}

static void send_start_msg(t_rtpopus_send* x)
{
    send_start(x);
}

static void send_stop_msg(t_rtpopus_send* x)
{
    if (x->impl) {
        x->impl->core.stop();
    }
}

/* Status is polled from a clock on the main thread: nothing in the network
   threads ever calls into Max, so there is no deferred-call lifetime risk. */
static void send_tick(t_rtpopus_send* x)
{
    if (!x->impl) {
        return;
    }
    std::string kind;
    std::string text;
    int value = 0;
    t_atom a;

    while (x->impl->core.status().pop(kind, text, value)) {
        if (kind == "error" || kind == "warning") {
            atom_setsym(&a, gensym(text.c_str()));
            outlet_anything(x->status_outlet, gensym(kind.c_str()), 1, &a);
        }
        else if (kind == "dropped") {
            atom_setlong(&a, value);
            outlet_anything(x->status_outlet, gensym("dropped"), 1, &a);
        }
        else {
            atom_setsym(&a, gensym(kind.c_str()));
            outlet_anything(x->status_outlet, gensym("status"), 1, &a);
        }
    }

    if (x->impl->core.running()) {
        clock_delay((t_clock*)x->poll_clock, 100);
    }
}

/* ------------------------------------------------------------ attributes */

static t_max_err send_host_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0 && atom_gettype(argv) == A_SYM) {
        x->host = atom_getsym(argv);
        send_restart(x);
    }
    return MAX_ERR_NONE;
}

static t_max_err send_port_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->port = (long)atom_getlong(argv);
        send_restart(x);
    }
    return MAX_ERR_NONE;
}

static t_max_err send_payload_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->payload = (long)atom_getlong(argv);
        send_restart(x);
    }
    return MAX_ERR_NONE;
}

static t_max_err send_bitrate_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->bitrate = (long)atom_getlong(argv);
        send_restart(x);
    }
    return MAX_ERR_NONE;
}

static t_max_err send_channels_set(t_rtpopus_send* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->channels = (long)atom_getlong(argv);
        send_restart(x);
    }
    return MAX_ERR_NONE;
}

/* ------------------------------------------------------------------- dsp */

static void send_dsp64(t_rtpopus_send* x, t_object* dsp64, short* count, double samplerate,
                       long maxvectorsize, long flags)
{
    if (x->impl) {
        int sr = (int)std::lround(samplerate);
        if (sr < 8000) {
            sr = 48000;
        }
        bool changed = (x->impl->samplerate != sr);
        x->impl->samplerate = sr;

        size_t need = (size_t)std::max(1L, maxvectorsize) * 2;
        if (x->impl->scratch.size() < need) {
            x->impl->scratch.assign(need, 0.0f);
        }

        if (x->impl->core.running()) {
            if (changed) {
                send_restart(x);
            }
        }
        else if (x->autostart) {
            send_start(x);
        }
    }

    dsp_add64(dsp64, (t_object*)x, (t_perfroutine64)send_perform64, 0, nullptr);
}

static void send_perform64(t_rtpopus_send* x, t_object* dsp64, double** ins, long numins,
                           double** outs, long numouts, long sampleframes, long flags,
                           void* userparam)
{
    SendImpl* impl = x->impl;
    if (!impl || !impl->core.running()) {
        return;
    }
    const long n = sampleframes;
    if (n <= 0 || impl->scratch.size() < (size_t)n * 2) {
        return;
    }

    const double* l = (numins > 0) ? ins[0] : nullptr;
    const double* r = (numins > 1) ? ins[1] : nullptr;
    if (!l) {
        l = r;
        r = nullptr;
    }

    float* s = impl->scratch.data();
    if (impl->core.channels() == 2) {
        if (l && r) {
            for (long i = 0; i < n; ++i) {
                s[2 * i] = (float)l[i];
                s[2 * i + 1] = (float)r[i];
            }
        }
        else if (l) { // mono patched, feed both wire channels
            for (long i = 0; i < n; ++i) {
                float v = (float)l[i];
                s[2 * i] = v;
                s[2 * i + 1] = v;
            }
        }
        else {
            std::memset(s, 0, (size_t)n * 2 * sizeof(float));
        }
    }
    else {
        if (l) {
            for (long i = 0; i < n; ++i) {
                s[i] = (float)l[i];
            }
        }
        else {
            std::memset(s, 0, (size_t)n * sizeof(float));
        }
    }

    impl->core.write(s, (int)n);
}
