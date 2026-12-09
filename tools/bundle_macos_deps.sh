#!/usr/bin/env bash
# bundle_macos_deps.sh — make the macOS Max package self-contained.
#
# Max loads the external with dlopen. The .mxo links Homebrew GStreamer by
# absolute path, so a package built against Homebrew refuses to load anywhere
# that prefix is missing. This script copies the transitive dylib closure of
# the externals and the GStreamer plugins they use into the package:
#
#     <package>/support/            dylibs + gst-plugin-scanner
#     <package>/lib/gstreamer-1.0/  plugins
#
# and rewrites every install name to @loader_path, so nothing points at
# /opt/homebrew any more. Files are then re-signed (install_name_tool
# invalidates signatures, and arm64 code must be signed).
#
# Usage:
#     tools/bundle_macos_deps.sh path/to/externals/rtpopus.send~.mxo [...]
#     tools/bundle_macos_deps.sh --identity "Developer ID Application: ..." <mxo>...
#
# The package root is derived from the .mxo paths (<package>/externals/foo.mxo).
# Dylib IDs are deliberately left unchanged: dyld then sees our copies and the
# Homebrew originals as the same image, so a plugin from either tree reuses the
# already-loaded copy instead of loading a second libgstreamer into Max.

set -u

# Elements the sender and receiver pipelines build. gst-inspect tells us which
# plugin file provides each one, so this stays correct across GStreamer builds.
ELEMENTS=(appsrc appsink capsfilter queue audioconvert audioresample \
          opusenc opusdec rtpopuspay rtpopusdepay udpsink udpsrc rtpjitterbuffer)

usage() {
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
}

die()  { printf 'error: %s\n' "$*" >&2; exit 1; }
warn() { printf 'warning: %s\n' "$*" >&2; }
step() { printf '==> %s\n' "$*"; }

identity="-"
mxos=()
pkg=""
while [ $# -gt 0 ]; do
    case "$1" in
        --identity)      identity="${2:?--identity needs a value}"; shift 2 ;;
        --identity=*)    identity="${1#*=}"; shift ;;
        --package-root)  pkg="${2:?--package-root needs a value}"; shift 2 ;;
        --package-root=*) pkg="${1#*=}"; shift ;;
        -h|--help)       usage; exit 0 ;;
        -*)              die "unknown option: $1" ;;
        *)               mxos+=("$1"); shift ;;
    esac
done

[ ${#mxos[@]} -gt 0 ] || die "pass at least one .mxo path (or --help)"
[ "$(uname -s)" = "Darwin" ] || die "this script only runs on macOS"

for tool in otool install_name_tool codesign; do
    command -v "$tool" >/dev/null 2>&1 || die "$tool not found in PATH"
done

# Homebrew may not link gst-inspect-1.0 into PATH when gstreamer is keg-only.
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
[ -n "$gst_inspect" ] || \
    die "gst-inspect-1.0 not found; brew install gstreamer (or add it to PATH)"

if [ -z "$pkg" ]; then
    first="$(cd "$(dirname "${mxos[0]}")" && pwd)"
    pkg="$(cd "$first/.." && pwd)"
fi
[ -d "$pkg" ] || die "package root does not exist: $pkg"
[ -f "$pkg/package-info.json" ] || \
    warn "$pkg has no package-info.json; Max may not register it as a package"

support="$pkg/support"
plugin_dir="$pkg/lib/gstreamer-1.0"
mkdir -p "$support" "$plugin_dir"

work="$(mktemp -d "${TMPDIR:-/tmp}/rtpopus-bundle.XXXXXX")" || die "mktemp failed"
trap 'rm -rf "$work"' EXIT INT TERM
mkdir -p "$work/dylibs" "$work/plugins"

# ---------------------------------------------------------------- GStreamer
libdir=""
prefix=""
if command -v pkg-config >/dev/null 2>&1; then
    libdir="$(pkg-config --variable=libdir gstreamer-1.0 2>/dev/null || true)"
    prefix="$(pkg-config --variable=prefix gstreamer-1.0 2>/dev/null || true)"
fi
if [ -z "$libdir" ] && command -v brew >/dev/null 2>&1; then
    prefix="$(brew --prefix gstreamer 2>/dev/null || brew --prefix 2>/dev/null || true)"
    [ -n "$prefix" ] && libdir="$prefix/lib"
fi
[ -n "$libdir" ] || warn "cannot determine GStreamer libdir; @rpath deps may not resolve"

step "locating GStreamer plugins"
plugins=()
plugin_src_dir=""
for element in "${ELEMENTS[@]}"; do
    path="$("$gst_inspect" "$element" 2>/dev/null \
            | awk '/^[[:space:]]*Filename[[:space:]]/{print $2; exit}')"
    if [ -z "$path" ]; then
        warn "no installed plugin provides '$element' (pipeline will fail at start)"
        continue
    fi
    [ -n "$plugin_src_dir" ] || plugin_src_dir="$(dirname "$path")"
    duplicate=0
    for seen in ${plugins[@]+"${plugins[@]}"}; do
        [ "$seen" = "$path" ] && duplicate=1 && break
    done
    [ $duplicate -eq 0 ] && plugins+=("$path")
done
[ ${#plugins[@]} -gt 0 ] || die "no GStreamer plugins found; install GStreamer first"

# ------------------------------------------------------------------ helpers
# Maps "where the file lives once shipped" to the @loader_path prefix that
# reaches <package>/support from there.
rewrite_prefix() {
    case "$1" in
        mxo)     printf '%s' '@loader_path/../../../../support/' ;;
        plugin)  printf '%s' '@loader_path/../../support/' ;;
        support) printf '%s' '@loader_path/' ;;
        *)       printf '%s' '' ;;
    esac
}

resolve_dep() {
    local loader dep once rest base
    loader="$1"
    dep="$2"
    case "$dep" in
        /usr/lib/*|/System/*)
            return 0 ;;
        /*)
            [ -e "$dep" ] && printf '%s\n' "$dep"
            return 0 ;;
        @loader_path/*)
            once="$(dirname "$loader")/${dep#@loader_path/}"
            [ -e "$once" ] && printf '%s\n' "$once"
            return 0 ;;
        @executable_path/*)
            once="$(dirname "$loader")/${dep#@executable_path/}"
            [ -e "$once" ] && printf '%s\n' "$once"
            return 0 ;;
        @rpath/*)
            rest="${dep#@rpath/}"
            for base in "$libdir" ${prefix:+"$prefix/lib"} \
                        "$plugin_src_dir" /opt/homebrew/lib /usr/local/lib \
                        /opt/homebrew/opt/*/lib /usr/local/opt/*/lib; do
                [ -n "$base" ] && [ -e "$base/$rest" ] && {
                    printf '%s\n' "$base/$rest"
                    return 0
                }
            done
            return 0 ;;
        *)
            [ -e "$dep" ] && printf '%s\n' "$dep"
            return 0 ;;
    esac
}

canonical_path() {
    local directory filename resolved_dir
    directory="$(dirname "$1")"
    filename="$(basename "$1")"
    resolved_dir="$(cd "$directory" 2>/dev/null && pwd -P)" || {
        printf '%s\n' "$1"
        return 0
    }
    printf '%s/%s\n' "$resolved_dir" "$filename"
}

# Collect a dylib into support/ unless we already have it. Records collisions
# (same basename from two different files) because one would shadow the other.
mark_and_copy() {
    local source_path base destination previous
    source_path="$(canonical_path "$1")"
    base="$(basename "$source_path")"
    destination="$support/$base"
    if [ -e "$work/dylibs/$base" ]; then
        previous="$(cat "$work/dylibs/$base")"
        [ "$previous" = "$source_path" ] || \
            warn "basename collision for $base: $previous vs $source_path"
        return 0
    fi
    printf '%s\n' "$source_path" > "$work/dylibs/$base"
    if [ ! -e "$destination" ] || [ ! "$source_path" -ef "$destination" ]; then
        cp -fL "$source_path" "$destination"
        chmod u+w "$destination"
    fi
    work_files+=("$destination")
    work_kinds+=("support")
}

# ------------------------------------------------------------------- inputs
work_files=()
work_kinds=()

for mxo in ${mxos[@]+"${mxos[@]}"}; do
    [ -d "$mxo" ] || die "not an .mxo bundle: $mxo"
    binary="$(find "$mxo/Contents/MacOS" -maxdepth 1 -type f 2>/dev/null | head -n 1)"
    [ -n "$binary" ] || die "no executable inside $mxo/Contents/MacOS"
    work_files+=("$binary")
    work_kinds+=("mxo")
done

for path in ${plugins[@]+"${plugins[@]}"}; do
    base="$(basename "$path")"
    destination="$plugin_dir/$base"
    cp -fL "$path" "$destination"
    chmod u+w "$destination"
    # Recorded separately so support dylibs with the same basename are not
    # mistaken for an already-copied plugin.
    printf '%s\n' "$path" > "$work/plugins/$base"
    work_files+=("$destination")
    work_kinds+=("plugin")
done

scanner=""
for candidate in \
    ${prefix:+"$prefix/libexec/gstreamer-1.0/gst-plugin-scanner"} \
    "$(dirname "$gst_inspect")/../libexec/gstreamer-1.0/gst-plugin-scanner" \
    /opt/homebrew/libexec/gstreamer-1.0/gst-plugin-scanner \
    /usr/local/libexec/gstreamer-1.0/gst-plugin-scanner; do
    if [ -n "$candidate" ] && [ -x "$candidate" ]; then
        scanner="$candidate"
        break
    fi
done
if [ -n "$scanner" ]; then
    cp -fL "$scanner" "$support/gst-plugin-scanner"
    chmod u+x "$support/gst-plugin-scanner"
    # gst_init spawns this helper; rtpopus_core points GST_PLUGIN_SCANNER here.
    work_files+=("$support/gst-plugin-scanner")
    work_kinds+=("support")
else
    warn "gst-plugin-scanner not found; bundled plugins need a system GStreamer to load"
fi

# ------------------------------------------------------- transitive closure
step "collecting dylib closure"
index=0
while [ $index -lt ${#work_files[@]} ]; do
    file="${work_files[$index]}"
    index=$((index + 1))
    [ -f "$file" ] || { warn "missing $file"; continue; }
    while IFS= read -r dep; do
        [ -n "$dep" ] || continue
        case "$dep" in
            /usr/lib/*|/System/*) continue ;;
            *.framework/*)
                warn "not bundling framework dependency: $dep"
                continue ;;
        esac
        resolved="$(resolve_dep "$file" "$dep")"
        if [ -z "$resolved" ]; then
            case "$dep" in
                @*|/*) warn "cannot resolve $dep (from $file)" ;;
            esac
            continue
        fi
        case "$resolved" in
            /usr/lib/*|/System/*) continue ;;
            *.framework/*)
                warn "not bundling framework dependency: $resolved"
                continue ;;
        esac
        # A plugin that another plugin links stays in lib/gstreamer-1.0.
        base="$(basename "$resolved")"
        [ -e "$work/plugins/$base" ] && continue
        mark_and_copy "$resolved"
    done < <(otool -L "$file" 2>/dev/null | tail -n +2 | awk 'NF{print $1}')
done

# ------------------------------------------------------------ rewrite names
step "rewriting install names"
index=0
while [ $index -lt ${#work_files[@]} ]; do
    file="${work_files[$index]}"
    kind="${work_kinds[$index]}"
    index=$((index + 1))
    lead="$(rewrite_prefix "$kind")"
    [ -n "$lead" ] || continue
    while IFS= read -r dep; do
        [ -n "$dep" ] || continue
        base="$(basename "$dep")"
        if [ -e "$work/dylibs/$base" ]; then
            new="$lead$base"
        elif [ "$kind" = "plugin" ] && [ -e "$work/plugins/$base" ]; then
            # Plugin-to-plugin dependency: same directory.
            new="@loader_path/$base"
        else
            continue
        fi
        if [ "$dep" != "$new" ]; then
            install_name_tool -change "$dep" "$new" "$file" 2>/dev/null || \
                warn "could not rewrite $dep in $file"
        fi
    done < <(otool -L "$file" 2>/dev/null | tail -n +2 | awk 'NF{print $1}')
done

# -------------------------------------------------------------------- sign
step "re-signing (identity: $identity)"
sign_file() {
    codesign --force --sign "$identity" --timestamp=none "$1" >/dev/null 2>&1 || \
        warn "codesign failed: $1"
}
for file in "$support"/* "$plugin_dir"/*; do
    [ -f "$file" ] && sign_file "$file"
done
for mxo in ${mxos[@]+"${mxos[@]}"}; do
    codesign --force --deep --sign "$identity" --timestamp=none "$mxo" >/dev/null 2>&1 || \
        warn "codesign failed: $mxo"
done

# ------------------------------------------------------------------ report
support_count="$(find "$support" -maxdepth 1 -type f | wc -l | tr -d ' ')"
plugin_count="$(find "$plugin_dir" -maxdepth 1 -type f | wc -l | tr -d ' ')"
printf '\nbundled %s dylibs into %s\n' "$support_count" "$support"
printf 'bundled %s plugins into %s\n' "$plugin_count" "$plugin_dir"

remaining=0
for mxo in ${mxos[@]+"${mxos[@]}"}; do
    binary="$(find "$mxo/Contents/MacOS" -maxdepth 1 -type f 2>/dev/null | head -n 1)"
    if otool -L "$binary" 2>/dev/null | tail -n +2 | awk '{print $1}' \
        | grep -Eq '^(/opt/homebrew|/usr/local/Cellar|/usr/local/opt)/'; then
        warn "absolute Homebrew dependency remains in $binary"
        remaining=$((remaining + 1))
    fi
done
[ $remaining -eq 0 ] && printf 'no absolute Homebrew paths remain in the externals\n'

if [ ! -f "$support/libgstreamer-1.0.0.dylib" ]; then
    warn "support/libgstreamer-1.0.0.dylib is missing; the bundle is incomplete"
fi
