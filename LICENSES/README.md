# Third-party licences

Files here cover code that release zips redistribute alongside this package's
own `license.md`.

## `GStreamer-LICENSE.LGPL-2.1.txt`

The Windows release zip is self-contained: it carries a pruned GStreamer runtime
in `support/` and the plugins the externals use in `lib/gstreamer-1.0/`, so
nothing has to be installed or added to `PATH`. Those DLLs come unmodified from
the official MSVC build (`gstreamer-1.0-msvc-x86_64-<version>.exe`, version
pinned in `.github/workflows/build.yml`), which is licensed under the
**LGPL-2.1-or-later**. This file is that licence, copied from the GStreamer
release.

GStreamer sources: <https://gitlab.freedesktop.org/gstreamer/gstreamer>
Windows binaries: <https://gstreamer.freedesktop.org/download/>

The bundled DLLs are not modified, so relinking against another build of
GStreamer remains possible: replace the files in `support/` and
`lib/gstreamer-1.0/`, or build the externals yourself against any GStreamer
1.x and put its `bin` on `PATH` (see the README's Windows section).
