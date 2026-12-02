#!/usr/bin/env python3
"""Collect the GStreamer DLLs a bundle of Max externals needs at load time.

Max adds a package's ``support/`` folder to the Windows DLL search path, so a
release zip only needs the externals *and* the GStreamer runtime next to them;
without it Windows fails the load of the .mxe64 with error 126 (module not
found). The runtime that matters is the transitive import closure, not just the
handful of names the externals import directly: gstreamer-1.0-0.dll itself
pulls in libintl, pcre2, ffi, and friends.

Everything that can be resolved from --search is copied flat into --out.
Anything that cannot is a system DLL (kernel32, ucrtbase, ...) and is left
alone -- the runner's copy is the right one.

Plugins are copied into --plugins-out. Place that directory so that it is
``<package>/lib/gstreamer-1.0`` while ``--out`` is ``<package>/support``:
GStreamer looks for plugins in ``<folder of gstreamer-1.0-0.dll>/../lib/gstreamer-1.0``,
which is exactly that location.

Usage (from the repository root, on Windows):

    python tools/collect_gstreamer_runtime.py \
        --search "%GSTREAMER_ROOT%\\bin" \
        --search "%GSTREAMER_ROOT%\\lib\\gstreamer-1.0" \
        --out support --plugins-out lib\\gstreamer-1.0 \
        --plugin <path to gstopus.dll> ... \
        externals\\rtpopus.send~.mxe64 externals\\rtpopus.receive~.mxe64

``--verify`` re-checks an assembled tree instead of collecting, which is how
packaging catches a file that never made it into the zip.
"""

import argparse
import os
import shutil
import sys

try:
    import pefile
except ImportError:  # pragma: no cover - the CI step installs it
    sys.exit("pefile is required: python -m pip install pefile")

# Copied next to the core library when present: gst_init uses it for
# out-of-process plugin scanning, and looks for it beside gstreamer-1.0-0.dll.
EXTRA_FILES = ("gst-plugin-scanner.exe",)


def imported_dlls(path):
    """Names of the DLLs a PE file imports, including delay-loaded ones."""
    pe = pefile.PE(path)
    try:
        names = []
        for attr in ("DIRECTORY_ENTRY_IMPORT", "DIRECTORY_ENTRY_DELAY_IMPORT"):
            for entry in getattr(pe, attr, []) or []:
                if entry.dll:
                    names.append(entry.dll.decode("ascii", errors="replace"))
        return names
    finally:
        pe.close()


def index_search_paths(dirs):
    index = {}
    for directory in dirs:
        if not os.path.isdir(directory):
            sys.exit(f"--search is not a directory: {directory}")
        for name in os.listdir(directory):
            if name.lower().endswith(".dll"):
                index.setdefault(name.lower(), os.path.join(directory, name))
    return index


def collect(args):
    index = index_search_paths(args.search)
    os.makedirs(args.out, exist_ok=True)
    os.makedirs(args.plugins_out, exist_ok=True)

    copied = {}   # lower-case file name -> destination path
    pending = []  # files still to scan
    unresolved = set()

    def take(source, dest_dir):
        name = os.path.basename(source)
        key = name.lower()
        if key in copied:
            return
        dest = os.path.join(dest_dir, name)
        shutil.copy2(source, dest)
        copied[key] = dest
        pending.append(dest)

    for plugin in args.plugin:
        if not os.path.isfile(plugin):
            sys.exit(f"--plugin does not exist: {plugin}")
        take(plugin, args.plugins_out)

    for binary in args.binaries:
        if not os.path.isfile(binary):
            sys.exit(f"binary does not exist: {binary}")
        pending.append(os.path.abspath(binary))

    for extra in EXTRA_FILES:
        source = index.get(extra.lower())
        if source is not None:
            take(source, args.out)

    while pending:
        current = pending.pop()
        for name in imported_dlls(current):
            key = name.lower()
            if key in copied:
                continue
            source = index.get(key)
            if source is None:
                unresolved.add(name)
                continue
            take(source, args.out)

    print(f"bundled {len(copied)} files: {len(args.plugin)} plugins -> {args.plugins_out}, "
          f"{len(copied) - len(args.plugin)} runtime -> {args.out}")
    if unresolved:
        print("left to the system: " + ", ".join(sorted(unresolved)))

    core = os.path.join(args.out, "gstreamer-1.0-0.dll")
    if not os.path.isfile(core):
        sys.exit(f"{core} was not collected: is --search pointing at GStreamer's bin?")


def verify(args):
    """Check an assembled tree resolves completely; report what is missing."""
    present = set()
    for directory in (args.out, args.plugins_out):
        for name in os.listdir(directory):
            present.add(name.lower())

    scanned = 0
    missing = set()
    for directory in (args.out, args.plugins_out):
        for name in os.listdir(directory):
            if not name.lower().endswith((".dll", ".exe")):
                continue
            scanned += 1
            for dep in imported_dlls(os.path.join(directory, name)):
                if dep.lower() not in present:
                    missing.add(dep)

    # Only names that a GStreamer build provides can be supplied by the bundle;
    # everything else has to come from Windows.
    index = index_search_paths(args.search) if args.search else {}
    culprits = sorted(name for name in missing if name.lower() in index)
    for name in culprits:
        print(f"missing from the bundle: {name}")

    print(f"verified {scanned} files, {len(present)} bundled names")
    if culprits:
        return 1
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("binaries", nargs="*", help="externals that must load")
    parser.add_argument("--plugin", action="append", default=[], help="plugin DLL to bundle")
    parser.add_argument("--search", action="append", default=[], help="where imports resolve from")
    parser.add_argument("--out", required=True, help="flat runtime DLL directory")
    parser.add_argument("--plugins-out", required=True, help="plugin DLL directory")
    parser.add_argument("--verify", action="store_true",
                        help="check an assembled --out/--plugins-out instead of collecting")
    args = parser.parse_args()

    if args.verify:
        return verify(args)
    if not args.search:
        parser.error("--search is required when collecting")
    collect(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
