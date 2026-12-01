/**
    rtpopus.receive~ — receive an Opus stream over RTP/UDP as an MSP signal.

    RTP / UDP  ->  Opus decode  ->  drift-compensated FIFO  ->  signal out (L, R)

    Attributes
        @port      UDP port to listen on  (default 5004)
        @payload   RTP payload type       (default 96, range 96..127)
        @jitter    rtpjitterbuffer latency in ms (default 60)
        @buffer    target output FIFO depth in ms (default 60)
        @address   optional multicast group to join, e.g. 239.1.2.3
        @autostart start listening when DSP starts (default 1)

    Messages
        start, stop

    Inlet (left): control messages and attributes.
    Outlets: signal L, signal R, status.

    The drift controller resamples by at most +/-0.3 % so a sender clock
    that differs from the local DAC clock neither drains nor grows the
    buffer (that is a tempo-independent pitch error of a few cents at most).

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

typedef struct _rtpopus_receive {
    t_pxobject ob;
    t_symbol* address;
    long port;
    long payload;
    long jitter;
    long buffer;
    long autostart;
    void* outlet_l;
    void* outlet_r;
    void* status_outlet;
    void* poll_clock; // t_clock*
    struct ReceiveImpl* impl;
} t_rtpopus_receive;

struct ReceiveImpl {
    rtpopus::Receiver core;
    std::vector<float> scratch;
    int samplerate = 48000;
};

static t_class* s_receive_class = nullptr;

/* ------------------------------------------------------------ prototypes */

static void* receive_new(t_symbol* s, long argc, t_atom* argv);
static void receive_free(t_rtpopus_receive* x);
static void receive_assist(t_rtpopus_receive* x, void* b, long m, long a, char* s);
static void receive_dsp64(t_rtpopus_receive* x, t_object* dsp64, short* count, double samplerate,
                          long maxvectorsize, long flags);
static void receive_perform64(t_rtpopus_receive* x, t_object* dsp64, double** ins, long numins,
                              double** outs, long numouts, long sampleframes, long flags,
                              void* userparam);
static void receive_start(t_rtpopus_receive* x);
static void receive_start_msg(t_rtpopus_receive* x);
static void receive_stop_msg(t_rtpopus_receive* x);
static void receive_tick(t_rtpopus_receive* x);
static void receive_restart(t_rtpopus_receive* x);

static t_max_err receive_address_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv);
static t_max_err receive_port_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv);
static t_max_err receive_payload_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv);
static t_max_err receive_jitter_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv);
static t_max_err receive_buffer_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv);

/* ------------------------------------------------------------- lifecycle */

void ext_main(void* r)
{
    rtpopus::init_gstreamer();

    t_class* c = class_new("rtpopus.receive~", (method)receive_new, (method)receive_free,
                           (long)sizeof(t_rtpopus_receive), 0L, A_GIMME, 0);

    class_addmethod(c, (method)receive_start_msg, "start", 0);
    class_addmethod(c, (method)receive_stop_msg, "stop", 0);
    class_addmethod(c, (method)receive_dsp64, "dsp64", A_CANT, 0);
    class_addmethod(c, (method)receive_assist, "assist", A_CANT, 0);

    CLASS_ATTR_SYM(c, "address", 0, t_rtpopus_receive, address);
    CLASS_ATTR_ACCESSORS(c, "address", NULL, receive_address_set);
    CLASS_ATTR_LONG(c, "port", 0, t_rtpopus_receive, port);
    CLASS_ATTR_ACCESSORS(c, "port", NULL, receive_port_set);
    CLASS_ATTR_LONG(c, "payload", 0, t_rtpopus_receive, payload);
    CLASS_ATTR_ACCESSORS(c, "payload", NULL, receive_payload_set);
    CLASS_ATTR_LONG(c, "jitter", 0, t_rtpopus_receive, jitter);
    CLASS_ATTR_ACCESSORS(c, "jitter", NULL, receive_jitter_set);
    CLASS_ATTR_LONG(c, "buffer", 0, t_rtpopus_receive, buffer);
    CLASS_ATTR_ACCESSORS(c, "buffer", NULL, receive_buffer_set);
    CLASS_ATTR_LONG(c, "autostart", 0, t_rtpopus_receive, autostart);
    CLASS_ATTR_FILTER_CLIP(c, "payload", 96, 127);
    CLASS_ATTR_FILTER_CLIP(c, "jitter", 10, 2000);
    CLASS_ATTR_FILTER_CLIP(c, "buffer", 20, 2000);

    class_dspinit(c);
    class_register(CLASS_BOX, c);
    s_receive_class = c;
}

static void* receive_new(t_symbol* s, long argc, t_atom* argv)
{
    t_rtpopus_receive* x = (t_rtpopus_receive*)object_alloc(s_receive_class);
    if (!x) {
        return nullptr;
    }

    x->impl = new ReceiveImpl();
    x->address = gensym("");
    x->port = 5004;
    x->payload = 96;
    x->jitter = 60;
    x->buffer = 60;
    x->autostart = 1;
    x->outlet_l = nullptr;
    x->outlet_r = nullptr;
    x->status_outlet = nullptr;
    x->poll_clock = nullptr;

    // No signal inlets; one plain inlet for messages/attributes.
    dsp_setup((t_pxobject*)x, 0);
    inlet_new(x, nullptr);

    x->outlet_l = outlet_new(x, "signal");
    x->outlet_r = outlet_new(x, "signal");
    x->status_outlet = outlet_new(x, nullptr);
    x->poll_clock = clock_new(x, (method)receive_tick);

    attr_args_process(x, argc, argv);
    return x;
}

static void receive_free(t_rtpopus_receive* x)
{
    if (x->poll_clock) {
        clock_unset((t_clock*)x->poll_clock);
        clock_free((t_clock*)x->poll_clock);
        x->poll_clock = nullptr;
    }
    if (x->impl) {
        // Null the pointer before deleting so a perform64 in flight during
        // teardown sees "no implementation" instead of a dangling pointer.
        struct ReceiveImpl* impl = x->impl;
        x->impl = nullptr;
        impl->core.stop();
        delete impl;
    }
    dsp_free((t_pxobject*)x);
}

static void receive_assist(t_rtpopus_receive* x, void* b, long m, long a, char* s)
{
    if (m == ASSIST_INLET) {
        snprintf_zero(s, 256, "messages: start, stop, attributes");
    }
    else if (a == 0) {
        snprintf_zero(s, 256, "signal out (left)");
    }
    else if (a == 1) {
        snprintf_zero(s, 256, "signal out (right)");
    }
    else {
        snprintf_zero(s, 256, "status: status/error/warning/buffer/underruns");
    }
}

/* --------------------------------------------------------------- control */

static void receive_restart(t_rtpopus_receive* x)
{
    if (!x->impl || !x->impl->core.running()) {
        return;
    }
    x->impl->core.stop();
    receive_start(x);
}

static void receive_start(t_rtpopus_receive* x)
{
    if (!x->impl || x->impl->core.running()) {
        return;
    }

    int sr = (int)std::lround(sys_getsr());
    if (sr < 8000) {
        sr = x->impl->samplerate;
    }

    rtpopus::Config cfg;
    cfg.port = (int)std::max(1L, std::min(65535L, x->port));
    cfg.payload = (int)std::max(96L, std::min(127L, x->payload));
    cfg.jitter_latency_ms = (int)std::max(10L, std::min(2000L, x->jitter));
    cfg.buffer_ms = (int)std::max(20L, std::min(2000L, x->buffer));
    cfg.samplerate = sr;
    cfg.multicast = (x->address && x->address->s_name) ? x->address->s_name : "";

    x->impl->core.start(cfg);
    if (x->poll_clock) {
        clock_delay((t_clock*)x->poll_clock, 0);
    }
}

static void receive_start_msg(t_rtpopus_receive* x)
{
    receive_start(x);
}

static void receive_stop_msg(t_rtpopus_receive* x)
{
    if (x->impl) {
        x->impl->core.stop();
    }
}

static void receive_tick(t_rtpopus_receive* x)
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
        else if (kind == "buffer" || kind == "underruns") {
            atom_setlong(&a, value);
            outlet_anything(x->status_outlet, gensym(kind.c_str()), 1, &a);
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

static t_max_err receive_address_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->address = (atom_gettype(argv) == A_SYM) ? atom_getsym(argv) : gensym("");
        receive_restart(x);
    }
    return MAX_ERR_NONE;
}

static t_max_err receive_port_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->port = (long)atom_getlong(argv);
        receive_restart(x);
    }
    return MAX_ERR_NONE;
}

static t_max_err receive_payload_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->payload = (long)atom_getlong(argv);
        receive_restart(x);
    }
    return MAX_ERR_NONE;
}

static t_max_err receive_jitter_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->jitter = (long)atom_getlong(argv);
        receive_restart(x);
    }
    return MAX_ERR_NONE;
}

static t_max_err receive_buffer_set(t_rtpopus_receive* x, void* attr, long argc, t_atom* argv)
{
    if (argc > 0) {
        x->buffer = (long)atom_getlong(argv);
        receive_restart(x);
    }
    return MAX_ERR_NONE;
}

/* ------------------------------------------------------------------- dsp */

static void receive_dsp64(t_rtpopus_receive* x, t_object* dsp64, short* count, double samplerate,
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
                receive_restart(x);
            }
        }
        else if (x->autostart) {
            receive_start(x);
        }
    }

    dsp_add64(dsp64, (t_object*)x, (t_perfroutine64)receive_perform64, 0, nullptr);
}

static void receive_perform64(t_rtpopus_receive* x, t_object* dsp64, double** ins, long numins,
                              double** outs, long numouts, long sampleframes, long flags,
                              void* userparam)
{
    ReceiveImpl* impl = x->impl;
    const long n = sampleframes;
    double* l = (numouts > 0) ? outs[0] : nullptr;
    double* r = (numouts > 1) ? outs[1] : nullptr;

    if (!impl || n <= 0 || impl->scratch.size() < (size_t)n * 2) {
        if (l) {
            std::memset(l, 0, sizeof(double) * (size_t)std::max(0L, n));
        }
        if (r) {
            std::memset(r, 0, sizeof(double) * (size_t)std::max(0L, n));
        }
        return;
    }

    float* s = impl->scratch.data();
    impl->core.read(s, (int)n);

    for (long i = 0; i < n; ++i) {
        if (l) {
            l[i] = (double)s[2 * i];
        }
        if (r) {
            r[i] = (double)s[2 * i + 1];
        }
    }
}
