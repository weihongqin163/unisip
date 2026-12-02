#!/usr/bin/env bash
# unisip - build pjproject for Linux with the features unisip needs.
#
# Usage:
#   ./tools/build_pjproject.sh [pjproject-dir]
#
# The script is idempotent: re-running reconfigures and rebuilds.
#
# Why a script and not just a configure line: three of the flags below are not
# optional for unisip. Getting them wrong produces a library that links but
# silently has no video, or a build that fails halfway with confusing errors.
# See docs/architecture.md section 10 for the full postmortem.
set -euo pipefail

# pjproject version is pinned here and nowhere else - the tree itself is
# gitignored (158 MB, host-specific build output).
PJ_VERSION="${PJ_VERSION:-2.15.1}"
PJ_REPO_SSH="${PJ_REPO_SSH:-git@github.com:pjsip/pjproject.git}"
PJ_REPO_HTTPS="${PJ_REPO_HTTPS:-https://github.com/pjsip/pjproject.git}"

PJDIR="${1:-$(cd "$(dirname "$0")/.." && pwd)/third_party/pjproject}"

if [ ! -d "$PJDIR" ]; then
    echo "==> pjproject not found at $PJDIR, cloning $PJ_VERSION"
    mkdir -p "$(dirname "$PJDIR")"

    # Try SSH first: many corporate / build servers allow outbound 22 but block
    # 443 to github.com, and a https clone then hangs for minutes before
    # failing. Fall back to https only if SSH is unavailable.
    cloned=0
    for repo in "$PJ_REPO_SSH" "$PJ_REPO_HTTPS"; do
        echo "==> trying $repo"
        # Always clean a partial tree: an interrupted clone leaves a directory
        # that exists but has no checked-out files, which then trips the
        # sanity check below with a confusing message.
        rm -rf "$PJDIR"
        if git clone --depth 1 --branch "$PJ_VERSION" "$repo" "$PJDIR"; then
            cloned=1
            break
        fi
        rm -rf "$PJDIR"
    done

    if [ "$cloned" -ne 1 ]; then
        echo "error: could not clone pjproject $PJ_VERSION" >&2
        echo "       clone it manually into $PJDIR, then re-run this script" >&2
        exit 1
    fi
fi

# Sanity check that the tree is complete. Deliberately probes several entries
# instead of just aconfigure: on some filesystems a single entry can end up
# with a directory record that no longer resolves by absolute path (observed
# on an Ubuntu 24.04 box where `ls $DIR/aconfigure` failed while `ls $DIR`
# happily listed it). Requiring two independent files makes the check robust
# against that without weakening it in any meaningful way.
if ! ls "$PJDIR/aconfigure.ac" >/dev/null 2>&1 ||
   ! ls "$PJDIR/build.mak.in" >/dev/null 2>&1; then
    echo "error: $PJDIR does not look like a complete pjproject tree" >&2
    echo "       expected aconfigure.ac and build.mak.in to be readable" >&2
    echo "       delete the directory and re-run this script" >&2
    exit 1
fi

# ---------------------------------------------------------------------------
# 0. local patches - applied to the pristine source before anything is built.
# ---------------------------------------------------------------------------
# pjmedia downscales our encoder to the H.264 level declared in the *remote* SDP
# (pjmedia_vid_codec_h264_apply_fmtp). Gateways often advertise a conservative
# level -- 47.94.100.64 says 3.0, max-fs 1620 -- while decoding 720p fine, so we
# carry a patch that makes that downscale optional. The build script applies it
# itself, because it is the only thing standing between a fresh checkout and a
# working build: a hand edit inside third_party/pjproject would silently vanish
# on the next clone.
PATCHES="$(cd "$(dirname "$0")/.." && pwd)/patches/pjproject"
if [ -d "$PATCHES" ]; then
    for p in "$PATCHES"/*.patch; do
        [ -f "$p" ] || continue
        name="$(basename "$p")"
        if git -C "$PJDIR" apply --reverse --check "$p" >/dev/null 2>&1; then
            echo "==> $name already applied"
        elif git -C "$PJDIR" apply --check "$p" >/dev/null 2>&1; then
            echo "==> applying $name"
            git -C "$PJDIR" apply "$p"
        elif patch -d "$PJDIR" -p1 --forward --dry-run <"$p" >/dev/null 2>&1; then
            echo "==> applying $name (patch -p1, not a git checkout)"
            patch -d "$PJDIR" -p1 --forward <"$p"
        else
            echo "error: $name does not apply cleanly to $PJDIR" >&2
            echo "       the checkout is dirty, or was hand-edited" >&2
            exit 1
        fi
    done
fi

# ---------------------------------------------------------------------------
# 1. config_site.h - enables video. Without this PJMEDIA_HAS_VIDEO stays 0 and
#    every video device object compiles to an empty stub.
# ---------------------------------------------------------------------------
# Copy the shipped templates rather than embedding their content here. One
# copy cannot drift, which previously shipped a stale V4L2 define.
#
# Note the trap this replaces: `configure` *creates* an empty config_site.h
# when none exists, and an empty file makes `grep -q MARKER` fail. A
# marker-based "already written?" test therefore re-ran at the wrong moment
# and could leave the video defines out entirely -- producing a silent
# 9 KB libpjmedia-videodev.a with zero symbols. Always overwrite: it is
# idempotent and verified below.
TEMPLATES="$(cd "$(dirname "$0")" && pwd)"

SITE="$PJDIR/pjlib/include/pj/config_site.h"
echo "==> writing $SITE"
cp "$TEMPLATES/config_site.h.template" "$SITE"
if ! grep -q "PJMEDIA_HAS_VIDEO 1" "$SITE"; then
    echo "error: $SITE does not enable PJMEDIA_HAS_VIDEO" >&2
    exit 1
fi

USERMAK="$PJDIR/user.mak"
if [ -f "$TEMPLATES/user.mak.template" ]; then
    echo "==> writing $USERMAK"
    cp "$TEMPLATES/user.mak.template" "$USERMAK"
fi

# ---------------------------------------------------------------------------
# 3. configure
# ---------------------------------------------------------------------------
cd "$PJDIR"

CONFIG_ARGS=(
    --disable-sdl          # no windowing on a server
    --disable-libwebrtc    # AEC not needed for a mixer bridge
)

# H.264 support: prefer OpenH264 (small, bundled-friendly), fall back to ffmpeg.
if pkg-config --exists openh264 2>/dev/null; then
    CONFIG_ARGS+=(--with-openh264="$(pkg-config --variable=prefix openh264)")
elif pkg-config --exists libavcodec 2>/dev/null; then
    CONFIG_ARGS+=(--with-ffmpeg="$(pkg-config --variable=prefix libavcodec)")
else
    echo "warning: neither openh264 nor ffmpeg found; H.264 will be unavailable" >&2
    echo "         install one of: libopenh264-dev, libavcodec-dev" >&2
fi

# TLS is needed if the meeting gateway requires sip over TLS.
if pkg-config --exists openssl 2>/dev/null; then
    CONFIG_ARGS+=(--with-ssl="$(pkg-config --variable=prefix openssl)")
else
    CONFIG_ARGS+=(--disable-ssl)
fi

echo "==> configure ${CONFIG_ARGS[*]}"
./configure "${CONFIG_ARGS[@]}" \
    CPPFLAGS="-I/usr/local/include" \
    LDFLAGS="-L/usr/local/lib"

# ---------------------------------------------------------------------------
# 4. build. Always clean: incremental builds keep stale empty .o files from a
#    previous PJMEDIA_HAS_VIDEO=0 configuration.
# ---------------------------------------------------------------------------
echo "==> make clean"
make clean >/dev/null 2>&1 || true

echo "==> make -j$(nproc 2>/dev/null || echo 4)"
make -j"$(nproc 2>/dev/null || echo 4)"

# ---------------------------------------------------------------------------
# 5. verify video really got compiled in
# ---------------------------------------------------------------------------
VDEV=$(ls pjmedia/lib/libpjmedia-videodev-*.a 2>/dev/null | head -1)
if [ -z "$VDEV" ]; then
    echo "error: libpjmedia-videodev not produced" >&2
    exit 1
fi
SYMS=$(nm -g "$VDEV" 2>/dev/null | grep -c " T " || true)
if [ "$SYMS" -eq 0 ]; then
    echo "error: $VDEV contains no code - PJMEDIA_HAS_VIDEO was not enabled" >&2
    echo "       check pjlib/include/pj/config_site.h" >&2
    exit 1
fi
echo "==> ok: $VDEV has $SYMS symbols"

# Count matches rather than using `grep -q`. On the filesystem where this was
# debugged, a bare `grep -q SYMBOL` inside a pipeline returned a non-zero status
# even when the symbol was present, which produced a false "video is disabled"
# error after a fully successful build. Counting is immune to that.
FMT_SYMS=$(nm -g pjmedia/lib/libpjmedia-*.a 2>/dev/null | grep -c pjmedia_format_init_video || true)
if [ "${FMT_SYMS:-0}" -lt 1 ]; then
    echo "error: pjmedia_format_init_video missing - video is disabled" >&2
    exit 1
fi
echo "==> ok: video format helpers present"
echo
echo "pjproject is ready. Now build unisip:"
echo "  cmake -S . -B build && cmake --build build -j"