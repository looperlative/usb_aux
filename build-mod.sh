#!/bin/bash
# Cross-compile USB Aux Out for the LoopPad MOD device and package the LV2
# bundle as a tarball.
#
#   ./build-mod.sh                      # build + validate + write the tarball
#   ./build-mod.sh --deploy root@HOST   # ...and install it on a running device
#   ./build-mod.sh --clean
#
# WHY A TARBALL: the bundle goes on the DATA partition, not into the image.
# /data/mod/lv2 is the only writable directory in LV2_PATH - both S65modhost and
# S66modui export LV2_PATH="/usr/lib/lv2:/data/mod/lv2" - so a pedal can be added
# or replaced without reflashing, and it survives an A/B upgrade.
#
# The tar is rooted the same way LoopPad_Unified/plugins/build-plugins.sh roots its
# deploy stream (entries are ./usb_aux.lv2/...), so the two are
# interchangeable at the receiving end:
#
#     tar xzf usb-aux-lv2-aarch64.tar.gz -C /data/mod/lv2
#
# THE TOOLCHAIN IS THE ROOTFS TOOLCHAIN, not a generic aarch64 cross-gcc. Linking
# through the same compiler that built the image makes the .so ABI-identical to
# it by construction. It is also where the headers come from: usb_aux.c
# includes <lv2/core/lv2.h> and the engine <alsa/asoundlib.h>, and the staging
# sysroot provides both, so nothing is vendored here.
#
# FOUR CHECKS BELOW GATE THE BUILD, because every one of these failure modes is
# silent at build time and only shows up on the device:
#
#   * A host-arch .so looks fine until mod-host refuses to load it, and the
#     plugin simply never appears in the browser with no error in the UI.
#   * A missing modgui is not an error either - mod-ui just falls back to generic
#     sliders.
#   * lilv verification catches a dropped lv2:enabled designation, which turns
#     every bypass toggle back into mod-host skipping run() - the USB device
#     starves, xruns and resyncs each time - while everything else still works.
#   * A NEEDED library the rootfs does not ship means mod-host's dlopen fails
#     and, again, the pedal is just not there.

# Copyright (C) 2026 Robert Amstadt
# SPDX-License-Identifier: GPL-3.0-only

set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"

# Override if LoopPad_Unified lives elsewhere.
LOOPPAD_ROOT="${LOOPPAD_ROOT:-${HOME}/Sources/LoopPad_Unified}"
OUT="${LOOPPAD_ROOT}/Buildroot/build/output"
SYSROOT="${OUT}/staging"
CC="${OUT}/host/bin/aarch64-buildroot-linux-gnu-gcc"
STRIP="${OUT}/host/bin/aarch64-buildroot-linux-gnu-strip"

BUNDLE_NAME="usb_aux.lv2"
SO_NAME="usb_aux.so"
SRC="${HERE}/usb_aux.c ${HERE}/aux_engine.c"

WORK="${HERE}/build-mod"
STAGE="${WORK}/lv2"
BUNDLE="${STAGE}/${BUNDLE_NAME}"
TARBALL="${HERE}/usb-aux-lv2-aarch64.tar.gz"

DEVICE_LV2_DIR="/data/mod/lv2"

# -std=gnu11 and not c99: the engine needs <stdatomic.h>, <pthread.h> and the
# __atomic builtins aux_engine.c is written against.
# -ffast-math is safe here: the resampler is a fixed Lagrange kernel over
# integer samples, clamped in C, and there is no NaN handling to preserve.
CFLAGS="-Wall -Wextra -std=gnu11 -fPIC -DPIC -O3 -ffast-math -fvisibility=hidden"
LDFLAGS="-shared -Wl,-z,nodelete -Wl,--no-undefined"

die() { echo "ERROR: $*" >&2; exit 1; }

DEPLOY_HOST=""
while [ $# -gt 0 ]; do
    case "$1" in
        --deploy) [ $# -ge 2 ] || die "--deploy needs a user@host"; DEPLOY_HOST="$2"; shift 2 ;;
        --clean)  rm -rf "${WORK}" "${TARBALL}"; echo "cleaned"; exit 0 ;;
        -h|--help) sed -n '2,12p' "$0" | sed 's/^# \?//'; exit 0 ;;
        *) die "unknown argument: $1" ;;
    esac
done

# --- preflight -------------------------------------------------------------
[ -x "${CC}" ]      || die "cross gcc not found: ${CC}
       Build the LoopPad rootfs first, or set LOOPPAD_ROOT."
[ -d "${SYSROOT}" ] || die "staging sysroot missing: ${SYSROOT}"
[ -f "${SYSROOT}/usr/include/lv2/core/lv2.h" ] \
    || die "LV2 headers not in staging: ${SYSROOT}/usr/include/lv2/core/lv2.h"
[ -f "${SYSROOT}/usr/include/alsa/asoundlib.h" ] \
    || die "ALSA headers not in staging: ${SYSROOT}/usr/include/alsa/asoundlib.h"
command -v file >/dev/null || die "missing host tool: file"

# --- compile ---------------------------------------------------------------
rm -rf "${WORK}"
mkdir -p "${BUNDLE}"

echo "Compiling ${SO_NAME} for aarch64..."
"${CC}" --sysroot="${SYSROOT}" ${CFLAGS} ${LDFLAGS} \
    -I"${SYSROOT}/usr/include" \
    -o "${WORK}/${SO_NAME}" ${SRC} -lm -lpthread -lasound
# The copy in ${WORK} keeps its symbols, for reading a crash report.
"${STRIP}" --strip-unneeded -o "${BUNDLE}/${SO_NAME}" "${WORK}/${SO_NAME}"

# --- assemble the bundle ---------------------------------------------------
# modgui/ is copied wholesale: modgui.ttl points modgui:resourcesDirectory at it
# and mod-ui serves anything inside over /resources/<path>?uri=...
install -m 644 "${HERE}/manifest.ttl" "${BUNDLE}/manifest.ttl"
install -m 644 "${HERE}/usb_aux.ttl"  "${BUNDLE}/usb_aux.ttl"
install -m 644 "${HERE}/modgui.ttl"   "${BUNDLE}/modgui.ttl"
cp -r "${HERE}/modgui" "${BUNDLE}/modgui"
chmod -R a+rX "${BUNDLE}/modgui"
# The GPL asks for its text to go along with the program.
install -m 644 "${HERE}/LICENSE" "${BUNDLE}/LICENSE"
chmod 644 "${BUNDLE}/${SO_NAME}"

# --- gate ------------------------------------------------------------------
echo
arch="$(file -b "${BUNDLE}/${SO_NAME}" | grep -o 'ARM aarch64' || echo 'NOT-aarch64')"
if [ -d "${BUNDLE}/modgui" ] && [ -f "${BUNDLE}/modgui.ttl" ]; then gui=yes; else gui=NO; fi

# Every plugin URI, not just the first. This bundle declares one; the count is
# still checked, because a stray extra subject in manifest.ttl points at a
# binary that does not export it and mod-host logs nothing about the difference.
uris="$(grep -v '^@prefix' "${BUNDLE}/manifest.ttl" \
        | grep -o '<https\?://[^>]*>' | tr -d '<>' | sort -u)"
n_uris="$(printf '%s\n' "${uris}" | grep -c . || true)"

printf '  %-24s %-11s %-7s %s\n' bundle arch modgui plugins
printf '  %-24s %-11s %-7s %s\n' "${BUNDLE_NAME}" "${arch}" "${gui}" "${n_uris}"
printf '%s\n' "${uris}" | sed 's/^/      /'

[ "${arch}" = "ARM aarch64" ] || die "wrong architecture - is ${CC} the rootfs compiler?"
# The compiler can leave the build machine's folder names in the .so.
if LC_ALL=C grep -aqF -e "${HERE}/" -e "${LOOPPAD_ROOT}/" "${BUNDLE}/${SO_NAME}"; then
    die "${SO_NAME} contains folder names of this computer"
fi
[ "${gui}" = yes ]            || die "bundle has no modgui - mod-ui would render generic sliders"
[ "${n_uris}" -eq 1 ]         || die "expected 1 plugin URI in manifest.ttl, found ${n_uris}"

# The real check: load the bundle with lilv, which is what mod-host and mod-ui
# each do at process start. This is where a Turtle typo, a wrong port range or a
# modgui path that does not resolve gets caught - all of which fail SILENTLY on
# the device (missing plugin, or generic sliders instead of the pedal).
echo
if command -v python3 >/dev/null; then
    python3 "${HERE}/tools/verify-bundle.py" "${BUNDLE}" \
        || die "the bundle did not pass lilv verification"
else
    echo "  lilv verification: skipped (no python3 on PATH)"
fi
echo

# Optional, but catches a Turtle typo that would otherwise strand the plugin.
# lv2_validate is only a shell wrapper around sord_validate, so check for the
# tool that does the work - otherwise a missing serd package reads as a warning
# about the TTL rather than as "nothing was checked".
if command -v sord_validate >/dev/null && command -v lv2_validate >/dev/null; then
    if lv2_validate "${BUNDLE}"/*.ttl >"${WORK}/validate.log" 2>&1; then
        echo "  lv2_validate: ok"
    else
        echo "  lv2_validate: FAILED" >&2
        sed 's/^/    /' "${WORK}/validate.log" >&2
        die "the bundle's Turtle did not validate"
    fi
else
    echo "  lv2_validate: skipped (sord_validate not installed - apt install lv2-dev serdi sordi)"
fi

# A GATE, not a listing. The sibling pedals only print this, because for them it
# is libc and libm and nothing can go wrong. This one links libasound, so it is
# the first pedal whose NEEDED list can name something the device lacks - and
# mod-host's dlopen then fails with the pedal simply missing from the browser.
#
# The allowed set is checked against the rootfs this build is linked against, not
# just a list: libasound.so.2 is only on the device because the image enables
# BR2_PACKAGE_ALSA_LIB, so it has to be in ${OUT}/target as well. libpthread is
# allowed for a toolchain that still splits it out of libc.
ALLOWED_LIBS="libc.so.6 libm.so.6 libpthread.so.0 libasound.so.2 ld-linux-aarch64.so.1"

echo
echo "  Shared library needs:"
needed="$("${OUT}/host/bin/aarch64-buildroot-linux-gnu-objdump" -p "${BUNDLE}/${SO_NAME}" \
    | awk '/NEEDED/ {print $2}')"
for lib in ${needed}; do
    case " ${ALLOWED_LIBS} " in
        *" ${lib} "*) ;;
        *) die "${SO_NAME} needs ${lib}, which is not in the allowed set: ${ALLOWED_LIBS}" ;;
    esac
    if [ -e "${OUT}/target/lib/${lib}" ] || [ -e "${OUT}/target/usr/lib/${lib}" ]; then
        echo "    ${lib}"
    else
        die "${SO_NAME} needs ${lib}, but the rootfs in ${OUT}/target does not ship it"
    fi
done

# --- package ---------------------------------------------------------------
tar czf "${TARBALL}" -C "${STAGE}" .
echo
echo "  ${TARBALL##*/}  ($(du -h "${TARBALL}" | cut -f1))"

# --- deploy ----------------------------------------------------------------
# Untar over the top; never rm -rf the target. mod-ui writes user presets into
# /data/mod/lv2 as new bundles, so wiping it would destroy them.
if [ -n "${DEPLOY_HOST}" ]; then
    echo
    echo "Deploying to ${DEPLOY_HOST}:${DEVICE_LV2_DIR} ..."
    ssh -n "${DEPLOY_HOST}" "mkdir -p ${DEVICE_LV2_DIR}"
    # Decompress with a separate gzip rather than `tar xzf -`: the device runs
    # BusyBox tar, which has no -z. Piping through gzip -dc works on both
    # BusyBox and GNU tar, so this does not depend on which one is over there.
    ssh "${DEPLOY_HOST}" "gzip -dc | tar xf - -C ${DEVICE_LV2_DIR}" < "${TARBALL}"
    echo "  installed ${DEVICE_LV2_DIR}/${BUNDLE_NAME}"
    echo
    echo "Restart both services so they rescan - mod-host FIRST, because S66modui"
    echo "refuses to start while mod-host is down, and each builds its lilv world"
    echo "once at process start:"
    echo
    echo "    ssh ${DEPLOY_HOST} '/etc/init.d/S65modhost restart && /etc/init.d/S66modui restart'"
else
    echo
    echo "Install on the device with:"
    echo
    # BusyBox tar on the device has no -z, hence the separate gzip.
    echo "    scp ${TARBALL##*/} root@HOST:/tmp/"
    echo "    ssh root@HOST 'mkdir -p ${DEVICE_LV2_DIR} && gzip -dc /tmp/${TARBALL##*/} | tar xf - -C ${DEVICE_LV2_DIR}'"
    echo "    ssh root@HOST '/etc/init.d/S65modhost restart && /etc/init.d/S66modui restart'"
    echo
    echo "Or let this script do it: ./build-mod.sh --deploy root@HOST"
fi
