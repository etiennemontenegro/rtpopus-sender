#!/usr/bin/env bash
# diagnose_macos.sh — why Max refuses to load the rtpopus externals on macOS.
#
# Usage:
#   tools/diagnose_macos.sh                       # auto-find the package
#   tools/diagnose_macos.sh /path/to/rtpopus.send~.mxo
#
# It reports, in order of what most often breaks a Max external load:
#   1. architecture of Max vs the .mxo
#   2. missing GStreamer dylibs (the macOS release does NOT bundle them)
#   3. code signature / quarantine
#   4. package layout and where Max looks
#   5. GStreamer elements needed at runtime
#
# Read-only: it changes nothing.

set -u

say()  { printf '\n== %s ==\n' "$*"; }
ok()   { printf '  ok    %s\n' "$*"; }
bad()  { printf '  FAIL  %s\n' "$*"; }
warn() { printf '  warn  %s\n' "$*"; }

MAX_APP="${MAX_APP:-/Applications/Max.app}"

mxo="${1:-}"
if [[ -z "$mxo" ]]; then
    mxo=$(find "$HOME/Documents" -maxdepth 6 -name 'rtpopus.send~.mxo' -type d 2>/dev/null | head -1)
fi

# ---------------------------------------------------------------- host / Max
say "host and Max"
printf '  macOS %s, %s\n' "$(sw_vers -productVersion 2>/dev/null || echo '?')" "$(uname -m)"
if [[ -d "$MAX_APP" ]]; then
    ver=$(defaults read "$MAX_APP/Contents/Info" CFBundleShortVersionString 2>/dev/null || echo '?')
    printf '  Max %s at %s\n' "$ver" "$MAX_APP"
    maxbin="$MAX_APP/Contents/MacOS/Max"
    if [[ -f "$maxbin" ]]; then
        printf '  Max architectures: %s\n' "$(lipo -archs "$maxbin" 2>/dev/null || file -b "$maxbin")"
    fi
    case "$ver" in
        8.0*|8.1*)
            warn "package-info.json requires Max >= 8.2; $ver cannot load this package" ;;
    esac
else
    warn "Max not found at $MAX_APP (set MAX_APP=/path/to/Max.app)"
fi

if [[ -z "$mxo" || ! -d "$mxo" ]]; then
    say "external"
    bad "no rtpopus.send~.mxo found under ~/Documents; pass its full path as the argument"
    exit 1
fi

# ------------------------------------------------------------------ external
say "external bundle"
printf '  %s\n' "$mxo"
bin=$(find "$mxo/Contents/MacOS" -maxdepth 1 -type f 2>/dev/null | head -1)
if [[ -z "$bin" ]]; then
    bad "no Mach-O binary inside $mxo/Contents/MacOS (bundle looks incomplete)"
    exit 1
fi
printf '  binary: %s\n' "$bin"

arches=$(lipo -archs "$bin" 2>/dev/null || true)
[[ -n "$arches" ]] || arches=$(file -b "$bin")
printf '  architectures: %s\n' "$arches"
host_arch=$(uname -m)
if printf '%s\n' "$arches" | tr ' ' '\n' | grep -qx "$host_arch"; then
    ok "contains a $host_arch slice"
else
    bad "no $host_arch slice. Max is native $host_arch, so an x86_64-only .mxo cannot load."
    warn "use the -macos-arm64 zip, or rebuild: cmake -B build -DCMAKE_OSX_ARCHITECTURES=$host_arch"
fi

minos=$(otool -l "$bin" 2>/dev/null | awk '/LC_BUILD_VERSION/{f=1} f&&/minos/{print $2; exit}')
[[ -n "$minos" ]] && printf '  minimum macOS: %s\n' "$minos"

# --------------------------------------------------------- linked libraries
say "linked libraries"
missing=0
loaded=0
while read -r dep; do
    case "$dep" in
        ''|/usr/lib/*|/System/*) continue ;;
        @loader_path/*)
            resolved="$(dirname "$bin")/${dep#@loader_path/}"
            ;;
        @executable_path/*)
            resolved="$(dirname "$bin")/${dep#@executable_path/}"
            ;;
        @rpath/*)
            # Bundled files use @loader_path, so a leftover @rpath is suspect.
            resolved=""
            ;;
        *) resolved="$dep" ;;
    esac
    if [ -n "$resolved" ] && [ -e "$resolved" ]; then
        loaded=$((loaded + 1))
    else
        bad "missing $dep"
        missing=$((missing + 1))
    fi
done < <(otool -L "$bin" 2>/dev/null | tail -n +2 | awk 'NF{print $1}')

if [ $missing -eq 0 ]; then
    ok "all $loaded non-system dylibs resolve"
else
    warn "$missing dylib(s) missing. A self-contained package keeps them in support/;"
    warn "a Homebrew build needs: brew install gstreamer"
fi

pkg_root="$(cd "$mxo/../.." 2>/dev/null && pwd || true)"
if [ -n "$pkg_root" ] && [ -d "$pkg_root/support" ]; then
    ok "bundled support/ present ($(find "$pkg_root/support" -maxdepth 1 -type f | wc -l | tr -d ' ') files)"
else
    warn "no support/ next to externals/; this .mxo depends on a system GStreamer"
fi

# ------------------------------------------------------- signature / quarantine
say "signature and quarantine"
if codesign --verify --deep --strict "$mxo" >/dev/null 2>&1; then
    ok "code signature valid"
else
    bad "code signature invalid: $(codesign --verify --deep --strict "$mxo" 2>&1 | head -1)"
    warn "fix: codesign --force --deep -s - \"$mxo\""
fi
quarantine=$(xattr -p com.apple.quarantine "$mxo" 2>/dev/null || true)
if [[ -n "$quarantine" ]]; then
    warn "quarantined ($quarantine)"
    warn "fix: xattr -dr com.apple.quarantine \"$mxo\""
else
    ok "not quarantined"
fi

# ------------------------------------------------------------- package layout
say "package layout"
pkg=$(cd "$mxo/../.." 2>/dev/null && pwd || true)
if [[ -n "$pkg" && -f "$pkg/package-info.json" ]]; then
    ok "package-info.json found at $pkg"
    case "$pkg" in
        "$HOME/Documents/Max 8/Packages/"*) ok "inside Max 8 Packages (Max 8 will find it)" ;;
        "$HOME/Documents/Max 9/Packages/"*) warn "inside Max 9 Packages; Max 8 does not search this. Move it to Max 8." ;;
        "$HOME/Documents/Max 8/"*|"$HOME/Documents/Max 9/"*) warn "not under .../Packages/<name>/; Max may not register it" ;;
        *) warn "outside ~/Documents/Max 8/Packages; add the folder to Max's search path or move it" ;;
    esac
else
    bad "no package-info.json above $mxo"
    warn "Max needs the whole package: package-info.json + externals/*.mxo, not a lone .mxo"
fi

# ------------------------------------------------------------------ GStreamer
say "GStreamer"
gst_inspect="$(command -v gst-inspect-1.0 2>/dev/null || true)"
if [ -z "$gst_inspect" ] && command -v brew >/dev/null 2>&1; then
    for candidate in \
        "$(brew --prefix gstreamer 2>/dev/null || true)/bin/gst-inspect-1.0" \
        "$(brew --prefix 2>/dev/null || true)/bin/gst-inspect-1.0"; do
        if [ -n "$candidate" ] && [ -x "$candidate" ]; then
            gst_inspect="$candidate"
            break
        fi
    done
fi
if [ -n "$gst_inspect" ]; then
    printf '  %s\n' "$("$gst_inspect" --version 2>/dev/null | head -1)"
    for e in opusenc opusdec rtpopuspay rtpopusdepay udpsink udpsrc \
             rtpjitterbuffer audioresample audioconvert appsrc appsink; do
        if "$gst_inspect" "$e" >/dev/null 2>&1; then
            ok "element $e"
        else
            bad "element $e missing"
        fi
    done
elif [ -n "$pkg_root" ] && [ -d "$pkg_root/support" ]; then
    ok "no system GStreamer, but this package bundles its runtime"
else
    bad "gst-inspect-1.0 not on PATH"
    warn "install GStreamer: brew install gstreamer"
fi
if command -v brew >/dev/null 2>&1; then
    printf '  Homebrew prefix: %s\n' "$(brew --prefix)"
fi

say "done"
printf '  Paste this whole output if you want the failure classified.\n'
