# max-rtpopus

RTP/Opus audio streaming for Max/MSP, implemented as two MSP externals that use
[GStreamer](https://gstreamer.freedesktop.org) as the codec and transport layer.

```
   Max                      rtpopus.send~                              network
[adc~ 1 2] ──signal──▶ interleave → FIFO ─▶ appsrc → opusenc → rtpopuspay → udpsink ──▶ RTP/UDP
                                             (48 kHz, 20 ms frames)

   Max                     rtpopus.receive~                              network
[dac~ 1 2] ◀─signal── deinterleave ◀─ FIFO ◀─ drift resampler ◀─ appsink ◀─ opusdec ◀─ rtpopusdepay ◀─ rtpjitterbuffer ◀─ udpsrc
```

* `rtpopus.send~` — two signal inlets (L/R), Opus-encodes and sends RTP/UDP.
  Low-latency, tunable bitrate, mono or stereo.
* `rtpopus.receive~` — receives RTP/UDP, decodes Opus, two signal outlets (L/R).
  A jitter buffer absorbs the network, a slow drift corrector keeps the stream
  locked to Max's DAC clock so it can run for hours without dropouts or latency
  creep.

Both objects are plain MSP externals: no Java, no Node, no Python, no
intermediate patch cords. Any RTP/Opus endpoint can talk to them — GStreamer,
ffmpeg, VLC, `rtpopus` in WebRTC stacks, etc.

---

## Requirements

| | |
|---|---|
| Platforms | macOS 11+ (Intel and Apple Silicon), Windows 10+ x64 |
| Max | 8.2 or later (uses the 64-bit `dsp64` API); Max 9 supported |
| GStreamer | 1.20+, with `app`, `audio`, `rtp`, `udp`, `opus`, `audioconvert`, `audioresample` plugins |
| Build | CMake ≥ 3.25, a C++17 compiler, `pkg-config` |

Check the plugins before you build:

```bash
gst-inspect-1.0 opusenc >/dev/null && gst-inspect-1.0 rtpopuspay >/dev/null && echo ok
```

---

## Build

Both platforms build the same sources through `max-sdk-base`, which is fetched
by CMake and pinned to a commit. It ships the Max import libraries (Windows) and
the weak-undefined linker flags (macOS), so **a Max installation is not needed
to compile** — only Max to run the result.

The externals are plain `CMake MODULE` targets named `rtpopus.send_tilde` /
`rtpopus.receive_tilde`, which the SDK turns into `rtpopus.send~.mxo` (macOS) or
`rtpopus.send~.mxe64` (Windows). `ext_main` is exported automatically through the
`C74_EXPORT` declaration in `ext.h`, so no `.def` file or export list is needed
on Windows.

### macOS

```bash
brew install cmake pkg-config gstreamer
git clone <this repo> max-rtpopus && cd max-rtpopus
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

The externals land in `externals/rtpopus.send~.mxo` and
`externals/rtpopus.receive~.mxo`; the SDK ad-hoc signs them
(`MAX_SDK_CODESIGN_EXTERNS` is on by default — pass
`-DMAX_SDK_CODESIGN_IDENTITY="Developer ID Application: …"` to sign with a real
identity). The build also stages a **self-contained runtime**: `support/`
(dylibs and the plugin scanner) and `lib/gstreamer-1.0/` (plugins) next to
`externals/`, with every install name rewritten to `@loader_path`.

**Architecture.** The SDK forces `x86_64` when no architecture is given, which
cannot link an arm64 Homebrew GStreamer. This project therefore defaults
`CMAKE_OSX_ARCHITECTURES` to the architecture the compiler runs as (arm64
natively, x86_64 under Rosetta). A universal build works only if every
dependency is universal:

```bash
cmake -B build -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"
```

Homebrew ships single-architecture bottles, so that will normally fail on Apple
Silicon; use the official universal
[GStreamer.framework](https://gstreamer.freedesktop.org/download/) instead, or
build GStreamer yourself with `-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"`.

The default deployment target is 11.0 (the arm64 floor). If the linker warns
that a Homebrew dylib was built for a newer macOS than that, raise it:
`-DCMAKE_OSX_DEPLOYMENT_TARGET=14.0`.

**Runtime.** The macOS package is self-contained. `cmake --build` runs
`tools/bundle_macos_deps.sh`, which copies the transitive GStreamer dylib
closure and the plugins the pipelines use into `support/` and
`lib/gstreamer-1.0/`, rewrites install names to `@loader_path`, and re-signs
every file. The result loads on a Mac without GStreamer installed, as long as
the whole package folder (`package-info.json`, `externals/`, `support/`,
`lib/`) is kept together. Pass `-DRTPOPUS_BUNDLE_MACOS=OFF` to skip bundling,
or run the script by hand on a package that was copied elsewhere:

```bash
tools/bundle_macos_deps.sh \
  ~/Documents/Max\ 8/Packages/max-rtpopus/externals/rtpopus.send~.mxo
```

Bundling needs GStreamer on the build machine; the resulting package does not.
To sign with a real identity instead of ad-hoc, pass
`-DRTPOPUS_CODESIGN_IDENTITY="Developer ID Application: …"` to CMake, or
`--identity …` to the script.

### Windows

Max externals are built with **MSVC** (or clang-cl using the MSVC ABI). MinGW
builds use a different C++ runtime and are not supported by Max. GStreamer
publishes matching MSVC development packages.

1. Install the *GStreamer 1.x MSVC 64-bit (runtime and development)* installer.
   Current releases install per-machine under
   `C:\Program Files\gstreamer\1.0\msvc_x86_64`; older ones used
   `C:\gstreamer\1.0\msvc_x86_64`. Use whichever prefix holds `lib\pkgconfig`.
2. Install Visual Studio 2022 with the C++ workload, CMake, and MSYS2 (only for
   `pkg-config.exe`).
3. From a **PowerShell** window, keeping MSVC's generator but borrowing MSYS2's
   `pkg-config`:

```powershell
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
# Adjust this if your installer used the older C:\gstreamer prefix.
$env:GSTREAMER_ROOT = "C:\Program Files\gstreamer\1.0\msvc_x86_64"
# LIBDIR, not PATH: this hides MSYS2's own .pc files so the MinGW glib/GStreamer
# cannot leak into an MSVC link.
$env:PKG_CONFIG_LIBDIR = "$env:GSTREAMER_ROOT\lib\pkgconfig"

cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

If CMake cannot find `pkg-config`, pass it explicitly:
`-DPKG_CONFIG_EXECUTABLE="C:/msys64/ucrt64/bin/pkg-config.exe"`.

`externals\rtpopus.send~.mxe64` and `rtpopus.receive~.mxe64` are produced.
CMake's `FindPkgConfig` resolves GStreamer's `-lgstreamer-1.0` flags to the
`gstreamer-1.0.lib` import libraries, so the MSVC link is the same as any other
dependency.

**Runtime, release zip.** The `windows-x64` release zip is self-contained: a
pruned GStreamer runtime sits in `support/` and the plugins the externals use in
`lib/gstreamer-1.0/`. Max puts a package's `support/` folder on the Windows DLL
search path, and GStreamer finds plugins at `<dll folder>\..\lib\gstreamer-1.0`,
so there is nothing to install and nothing to add to `PATH`. Those DLLs are
LGPL-2.1; `LICENSES/` in the zip carries the notice and where to get the sources.

**Runtime, source build.** Builds you make yourself link against the GStreamer
you installed, so `C:\Program Files\gstreamer\1.0\msvc_x86_64\bin` (or the older
`C:\gstreamer\1.0\msvc_x86_64\bin`) must be on `PATH` **before Max starts**,
otherwise Max reports `error 126 loading external`. The installer only defines
`GSTREAMER_ROOT_X86_64`; GStreamer's own documentation leaves adding `bin` to
`PATH` to the application, so add it yourself (System Properties → Environment
Variables → `Path`) and then quit and relaunch Max: Max inherits the environment
from Explorer when it starts, so a Max that was already running never sees the
new entry. Nothing else has to be configured unless you moved the installation's
folders around (then set `GST_PLUGIN_PATH`).

**`error 126 loading external`.** Windows failed to find a DLL the `.mxe64`
imports: `gstreamer-1.0-0`, `gstapp-1.0-0`, `gobject-2.0-0`, `glib-2.0-0`
(`MaxAPI.dll` and `MaxAudio.dll` come from Max itself). A release zip should
never hit this — if it does, `support/` did not arrive next to `externals/`, or
Max did not put it on the search path. For source builds, check from a **fresh**
PowerShell window:

```powershell
'gstreamer-1.0-0','gstapp-1.0-0','gobject-2.0-0','glib-2.0-0' |
  ForEach-Object { "$_.dll -> " + ((where.exe "$_.dll" 2>$null) -join '; ') }
```

Every line must resolve to a path inside that MSVC GStreamer's `bin`. A MinGW
build (MSYS2 `pacman`) will not satisfy these imports: its DLLs are named
`libgstreamer-1.0-0.dll`, `libglib-2.0-0.dll`, and so on. If `where.exe` finds
the right files but Max still fails, Max is running with an older environment —
quit Max completely (check the tray/Task Manager) and start it again.

### Installing as a Max package

The repository is already laid out as a Max package (`package-info.json`,
`externals/`). Either symlink the repository folder into your Packages folder:

```bash
ln -s "$PWD" "$HOME/Documents/Max 9/Packages/max-rtpopus"
```

…or build a clean, source-free package tree and symlink *that*:

```bash
cmake -B build -DMAX_SDK_PACKAGE_OUT_OF_TREE=ON
cmake --build build -j
ln -s "$PWD/build/package" "$HOME/Documents/Max 9/Packages/max-rtpopus"
```

Then restart Max (or `Max → File → Refresh Packages`) and type
`rtpopus.send~` / `rtpopus.receive~` in an object box.

Alternatively, download a release zip and unpack it into your Packages folder
(see [Releases](#releases)); each zip already contains `max-rtpopus/` with
`package-info.json`, `externals/`, the docs, and the bundled GStreamer runtime
(`support/` and `lib/gstreamer-1.0/`) on macOS and Windows, so no separate
install is needed.

#### macOS Gatekeeper and quarantine

Release builds are ad-hoc signed, not notarized. If you download a zip with a
browser, macOS attaches the quarantine attribute to it and propagates it to the
files inside. When Max loads `support/libgstreamer-1.0.0.dylib` (or the bundled
`gst-plugin-scanner`), Gatekeeper may show:

> “libgstreamer-1.0.0.dylib” cannot be opened because macOS cannot confirm it
> is not malicious.

That is expected for a developer-signed build, not a damaged package. Remove the
attribute from the **installed** package, recursively, then relaunch Max:

```bash
PKG="$HOME/Documents/Max 8/Packages/max-rtpopus"   # Max 9: .../Max 9/Packages/...
xattr -dr com.apple.quarantine "$PKG"
```

`No such xattr: com.apple.quarantine` lines are harmless; they mean that file
was not quarantined. To list what is still marked:

```bash
xattr -r -p com.apple.quarantine "$PKG"
```

If the prompt has already appeared, close it with **Cancel** (not “Move to
Bin”), clear the attribute, and restart Max. A Max 9 copy that is a symlink
shares the Max 8 folder, so clearing the real path covers both. If you installed
from a GitHub **Actions artifact** (a zip inside a zip), clear the attribute
**after the final unzip** — extracting the inner zip again re-applies it.

You can avoid the prompt on later downloads by clearing the zip before
extracting it:

```bash
xattr -d com.apple.quarantine ~/Downloads/max-rtpopus-<version>-macos-arm64.zip
```

Newer macOS versions may also attach `com.apple.provenance`. If the prompt
persists after clearing quarantine, remove that too:

```bash
xattr -dr com.apple.provenance "$PKG"
```

Alternatively, after triggering the prompt once, allow the file in **System
Settings → Privacy & Security → Open Anyway**. Clearing these attributes does
not break the ad-hoc signature. To distribute the package without this step it
would need a Developer ID signature and notarization.

### Continuous integration

`.github/workflows/build.yml` builds and tests all three binaries on every push
and pull request:

| job | runner | artifact |
|---|---|---|
| macOS arm64 | `macos-15` | `max-rtpopus-<version>-macos-arm64.zip` |
| macOS x86_64 | `macos-15-intel` | `max-rtpopus-<version>-macos-x86_64.zip` |
| Windows x64 | `windows-2022` | `max-rtpopus-<version>-windows-x64.zip` |

Each job installs GStreamer (Homebrew on macOS, the MSVC installer on Windows),
checks that the required plugins exist, builds the externals, then runs
`loopback_test` and `lifecycle_test` on the runner. So the transport is exercised
on real macOS and Windows machines, not just compiled. The GStreamer version used
on Windows is pinned in the workflow; bump it together with the requirement
above.

The Windows job then bundles the runtime: `tools/collect_gstreamer_runtime.py`
walks the PE imports of the two externals and of the plugins the pipeline needs
(`appsrc`, `opusenc`, `rtpopuspay`, `udpsink`, `rtpjitterbuffer`, …), copies
everything GStreamer provides into `support/`, the plugins into
`lib/gstreamer-1.0/`, and re-verifies the staged tree so a file missing from the
zip fails the build instead of the user's Max.

### Releases

Releases are tag-driven, so a green build alone never publishes anything:

```bash
# 1. bump "version" in package-info.json and commit it
git tag v0.1.0
git push origin v0.1.0
```

The tag push reruns the three builds; if they pass, the `release` job checks that
the tag matches `package-info.json` (a mismatch fails the job rather than shipping
inconsistent assets) and attaches the three package zips to
`https://github.com/etiennemontenegro/rtpopus-sender/releases`. Re-running a tag
build replaces the assets instead of failing.

Max loads one architecture per package, so pick the zip for your machine:
Apple Silicon → `macos-arm64`, Intel Mac → `macos-x86_64`, Windows →
`windows-x64`.


---

## Using it

### Minimal patch

```
[adc~ 1 2]──▶[rtpopus.send~ @host 192.168.1.20 @port 5004]

[rtpopus.receive~ @port 5004]──▶[dac~ 1 2]
```

Start/stop explicitly if you prefer:

```
[rtpopus.send~ @autostart 0]     [start( → [rtpopus.send~]
```

### `rtpopus.send~`

Signal inlets: left, right. Status outlet on the right.

| attribute | default | meaning |
|---|---|---|
| `@host` | `127.0.0.1` | destination IP or hostname |
| `@port` | `5004` | destination UDP port |
| `@payload` | `96` | RTP dynamic payload type (96–127) |
| `@bitrate` | `128` | Opus bitrate in kbit/s (6–510) |
| `@channels` | `2` | channels on the wire; `1` sends the left inlet only |
| `@autostart` | `1` | start the pipeline when audio starts |

Messages: `start`, `stop`. Attributes can also be sent as messages
(`[bitrate 64(`), and changing one while running restarts the stream.

### `rtpopus.receive~`

Control inlet on the left, signal outlets (L, R), status outlet on the right.

| attribute | default | meaning |
|---|---|---|
| `@port` | `5004` | UDP port to listen on |
| `@payload` | `96` | RTP payload type, must match the sender |
| `@jitter` | `60` | jitter buffer latency in ms (10–2000) |
| `@buffer` | `60` | target depth of the output FIFO in ms (20–2000) |
| `@address` | — | multicast group to join, e.g. `239.1.2.3` |
| `@autostart` | `1` | start listening when audio starts |

Messages: `start`, `stop`.

### Status outlet

```
status started / status stopped / status eos
error <symbol>          GStreamer bus error (bad address, missing plugin, …)
warning <symbol>
dropped <frames>        sender: input overran the FIFO
buffer <ms>             receiver: current output FIFO depth, every 2 s
underruns <count>       receiver: dropouts since start
```

`buffer` and `underruns` are the two numbers worth putting on a meter when
tuning a network link.

---

## Interoperability

**Send from Max, receive with GStreamer:**

```bash
gst-launch-1.0 -v udpsrc port=5004 \
  caps="application/x-rtp,media=audio,encoding-name=OPUS,clock-rate=48000,payload=96" \
  ! rtpjitterbuffer latency=60 ! rtpopusdepay ! opusdec ! audioconvert \
  ! audioresample ! autoaudiosink
```

**Send from GStreamer, receive in Max:**

```bash
gst-launch-1.0 audiotestsrc is-live=true wave=sine \
  ! audioresample ! audioconvert ! "audio/x-raw,rate=48000,channels=2" \
  ! opusenc bitrate=128000 ! rtpopuspay pt=96 \
  ! udpsink host=127.0.0.1 port=5004 sync=false
```

**ffmpeg**

```bash
# receive
ffplay -protocol_whitelist file,udp,rtp -i rtpopus.sdp
# send
ffmpeg -re -f lavfi -i "sine=frequency=440:sample_rate=48000" -ac 2 \
       -c:a libopus -b:a 128k -f rtp rtp://127.0.0.1:5004
```

`rtpopus.sdp` for ffmpeg/VLC/receivers that require a session description:

```
v=0
o=- 0 0 IN IP4 127.0.0.1
s=Max RTP/Opus
c=IN IP4 127.0.0.1
t=0 0
m=audio 5004 RTP/AVP 96
a=rtpmap:96 opus/48000/2
a=fmtp:96 sprop-stereo=1
```

There is no SDP/RTCP negotiation: sender and receiver must agree on
port and payload type (both default to 5004 and 96, so the defaults work
together).

---

## Latency

Rough budget for the defaults, one direction:

| stage | ms |
|---|---|
| sender block accumulation | 10 |
| Opus frame | 20 |
| network | depends |
| `@jitter` (receiver) | 60 |
| `@buffer` (receiver FIFO) | 60 |
| **total** | **~150 + network** |

For LAN work, `@jitter 20 @buffer 20` gets you to roughly 70 ms. Below that,
packet loss and OS scheduling start to show up as clicks; the object fades
dropouts rather than producing hard clicks, and re-primes the FIFO after a
total starvation instead of stuttering.

Buffer depth is worth watching: `@buffer` too small on a congested link shows up
as `underruns` climbing; too large just adds delay.

---

## How it works

**Threads.** The audio thread only ever touches a lock-free single-producer /
single-consumer FIFO (`AudioFifo`), so `perform64` never allocates, never locks
and never calls GStreamer. A worker thread per object owns the GStreamer
push/pull loop and the bus polling; the Max main thread only creates and
destroys pipelines and drains a small status queue from a 100 ms clock. No Max
API is ever called from a foreign thread (in particular, no `defer()` lifetime
hazards).

**Sender.** `perform64` interleaves the two signal inlets into the FIFO. The
worker drains it in ~10 ms chunks and pushes timestamped buffers into `appsrc`
with `block=false` and `leaky-type=downstream`, so a stalled network drops the
oldest audio instead of growing memory or stalling the stream.

**Receiver.** `udpsrc → rtpjitterbuffer → rtpopusdepay → opusdec` delivers
interleaved F32 buffers. A resampler consumes every incoming frame and produces
slightly more or fewer output frames depending on how full the output FIFO is:

```
rate_scale = 1 - clamp((fifo_depth - target) / target) * 0.0005
```

clipped to ±0.3 %. That is at most ~5 cents of pitch error, and it is the only
way to reconcile two independent clocks (sender's ADC, Max's DAC) without
drifting. Because the correction is an integrator, residual clock error costs
a few milliseconds of buffer offset, not a dropout.

Dropouts fade the last sample to zero over 32 samples; a fully starved FIFO is
re-primed to the target depth before playback resumes.

**Why Opus at 48 kHz?** Opus only codes 48/24/16/12/8 kHz; `audioresample` in
the pipeline lets Max run at 44.1 kHz (or anything else) transparently.

---

## Testing the transport on the command line

The transport core has no Max dependency, so it can be tested on any machine
with GStreamer installed. This is how the streaming behaviour above was
verified on Linux (GStreamer 1.24):

```bash
g++ -std=c++17 -O2 -o /tmp/loopback_test test/loopback_test.cpp \
    source/common/rtpopus_core.cpp \
    $(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0) -pthread

/tmp/loopback_test 10 5004 48000 2 60 60    # 10 s, port, rate, ch, buffer, jitter
RTPOPUS_DEBUG=1 /tmp/loopback_test 5 5006   # per-second telemetry on stderr
/tmp/loopback_test 8 5004 48000 2 60 60 -3000   # sender clock 3000 ppm slower
/tmp/loopback_test 8 5004 48000 2 60 60 +3000   # sender clock 3000 ppm faster
```

The last argument fakes a sender whose converter runs on a different clock, so
the drift resampler is exercised in both directions — the realistic case when
Max and the far end use different audio interfaces. Results here at ±3000 ppm:
0 underruns, 0 silent blocks, FIFO staying between 58 and 105 ms without
drifting away.

The test streams a 1 kHz sine through the real RTP/Opus path at 64-sample blocks
and measures level, pitch, FIFO depth and dropouts. Expected output:

```
  rms             : 0.3540   (sine rms = 0.3536)
  frequency       : 1000.0 Hz (expected 1000.0)
  fifo depth      : 81..82 ms (target 60)   # sampled just after a decode
                                            # chunk, so ~one chunk above target
  silent blocks   : 0 / 6750
  underruns       : 0
  sender drops    : 0 frames
  verdict         : PASS
```

`test/lifecycle_test.cpp` exercises start/stop/restart, double-start, invalid
multicast groups, unresolvable destinations and 12 create/destroy cycles
(run it under `-fsanitize=address,undefined`; it is clean):

```bash
g++ -std=c++17 -g -fsanitize=address,undefined -o /tmp/lifecycle_test \
    test/lifecycle_test.cpp source/common/rtpopus_core.cpp \
    $(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0) -pthread
/tmp/lifecycle_test
```

`test/` is a standalone CMake project too (`cmake -B build-test test`).

---

## Limitations

* **No RTCP, no SRTP, no SDP.** The stream is plain RTP/Opus. Use it on trusted
  networks; for the open internet, put it in a VPN/WireGuard tunnel.
* **No renegotiation.** Payload type, channels and port must match on both
  ends; changing `@channels` mid-stream restarts the sender, so the receiver
  sees a gap of a few tens of ms.
* **Single sender per receiver port.** Two senders to the same port interleave
  and decode garbage; use different ports (or multicast groups).
* **Stereo out.** A mono stream is upmixed to both outlets; there is no
  per-channel routing.
* **DNS errors are only visible in GStreamer's log.** `udpsink` treats an
  unresolvable destination as a warning and keeps the pipeline alive, so the
  status outlet still says `started`. Check the address if you get silence.
* **Runtime dependencies.** Release zips bundle their GStreamer runtime. A
  source build with bundling disabled, or a Windows build whose DLLs are not on
  `PATH`, needs a system GStreamer. On macOS keep the whole package folder
  together: `support/` and `lib/` are part of it.

## Troubleshooting

| symptom | cause |
|---|---|
| `start` but no audio, `buffer 0` | nothing arriving: wrong port/payload, firewall, or sender not running |
| `underruns` climbing | link too jittery for `@jitter`; raise it, then raise `@buffer` |
| audio pitch wobbles slowly | `@buffer` is very small and the drift loop is working hard; use ≥ 40 ms |
| `status eos` | sender stopped (DSP turned off closes nothing, but `stop` does) |
| Max can't load the external | macOS: wrong architecture slice, quarantine (see [Gatekeeper and quarantine](#macos-gatekeeper-and-quarantine)), or `support/`+`lib/` not copied with the package; Windows: GStreamer `bin` not on `PATH` |
| clicks every ~20 ms at high bitrate | Wi-Fi MTU/fragmentation; lower `@bitrate` to 96 or 64 |

---

## Licence

MIT — see `license.md`. GStreamer itself is LGPL; the Opus, RTP and UDP
elements come from its base/good plugin sets. If you ship binaries, respect
their licences and make the GStreamer libraries replaceable.
