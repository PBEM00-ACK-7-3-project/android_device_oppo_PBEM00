#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Relink a standalone vendor package with its staged runtime. Pass the compiler,
# objects and search flags, but omit shared libraries, runpath and output.
set -euo pipefail
export LC_ALL=C

if (( $# < 2 )); then
    printf 'Usage: %s VENDOR_STAGE CXX [LINK_ARGS...]\n' "$0" >&2
    exit 2
fi
vendor=$(realpath -e -- "$1")
shift
runtime=lib64/pbem00-audio-v4
service=$vendor/bin/hw/android.hardware.audio.service-aidl.tinyalsa
shopt -s nullglob
libs=("$vendor/$runtime"/*.so)
if (( ! ${#libs[@]} )); then
    printf 'Missing private audio libraries in %s\n' "$vendor/$runtime" >&2
    exit 1
fi

# DT_RUNPATH is not inherited by dependencies such as libaudioutils. Keep
# the private runtime directly reachable from the service, including DSOs
# referenced only by dynamically loaded effects.
# Keep the original symbol lookup order ahead of the additional dependencies.
needed() {
    "${READELF:-readelf}" -dW "$1" | sed -n 's/.*(NEEDED).*\[\([^]]*\)\].*/\1/p'
}
original=$(needed "$service")
[[ -n $original ]] || exit 1
mapfile -t direct <<< "$original"
tmp=$(mktemp "$service.XXXXXXXX")
trap 'rm -f -- "$tmp"' EXIT
"$@" "-Wl,--enable-new-dtags,-rpath,/vendor/$runtime" \
    -Wl,--push-state,--no-as-needed "${direct[@]/#/-l:}" "${libs[@]}" -Wl,--pop-state -o "$tmp"

"${READELF:-readelf}" -dW "$tmp" | grep -F '(RUNPATH)' | grep -F "[/vendor/$runtime]" >/dev/null
linked=$(needed "$tmp")
for lib in "${direct[@]}" "${libs[@]}"; do
    if ! grep -Fxq -- "${lib##*/}" <<< "$linked"; then
        printf 'Missing direct service dependency: %s\n' "${lib##*/}" >&2
        exit 1
    fi
done
chmod 0755 "$tmp"
mv -f -- "$tmp" "$service"
