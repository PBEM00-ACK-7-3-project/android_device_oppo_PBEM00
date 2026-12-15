#!/bin/bash
set -euo pipefail

fail() {
    printf '%s\n' "$*" >&2
    exit 1
}

[[ $# == 5 ]] || fail "Usage: $0 ANDROID_TOP AIDL NDK LIBBINDER_NDK_SO OUT_DIR"
src=$(dirname "$(realpath -- "${BASH_SOURCE[0]}")")
device=$(dirname "$src")
top=$(realpath -e -- "$1")
aidl=$(realpath -e -- "$2")
ndk=$(realpath -e -- "$3")
binder_so=$(realpath -e -- "$4")
out=$(realpath -m -- "$5")
case "$out" in
    "$device"|"$device"/*|"$top"|"$top"/*) fail "OUT_DIR must be outside the source trees" ;;
esac

version=3
api="$top/hardware/interfaces/light/aidl/aidl_api/android.hardware.light/$version"
binder="$top/frameworks/native/libs/binder/ndk"
tools="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin"
service=android.hardware.lights-service.sysfs
mapfile -t hashes < "$api/.hash"
hash=${hashes[-1]}
[[ $hash =~ ^[0-9a-f]{40}$ ]] || fail "Invalid frozen ILights V$version hash"

mkdir -p -- "$out"
work=$(mktemp -d "$out/.lights.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
export TMPDIR="$work"
elf="$work/$service"

"$aidl" --lang=ndk --structured --stability=vintf --min_sdk_version=30 \
    --version="$version" --hash="$hash" --omit_invocation -I "$api" \
    -h "$work/include" -o "$work/gen" "$api"/android/hardware/light/*.aidl

"$tools/aarch64-linux-android30-clang++" -std=c++17 -O2 -static-libstdc++ \
    -Wall -Wextra -Werror -D__ANDROID_VENDOR__ -DBINDER_STABILITY_SUPPORT \
    -I "$work/include" -I "$top/system/logging/liblog/include" \
    -I "$binder/include_cpp" -I "$binder/include_platform" \
    "$src/lights_main.cpp" "$work"/gen/android/hardware/light/*.cpp \
    "$binder_so" -llog -o "$elf"

# Require runtime Binder imports and reject local definitions, including hidden ones.
"$tools/llvm-readelf" --wide --dyn-syms "$elf" > "$work/dynsyms"
"$tools/llvm-nm" --defined-only --just-symbol-name "$elf" > "$work/defined"
for symbol in AServiceManager_addService ABinderProcess_joinThreadPool \
              ABinderProcess_setThreadPoolMaxThreadCount AIBinder_markVintfStability; do
    grep -E "[[:space:]]UND[[:space:]]+${symbol}(@|[[:space:]]|$)" "$work/dynsyms" \
        || fail "Missing Binder import: $symbol"
    if grep -Fxq "$symbol" "$work/defined"; then
        fail "Unexpected local Binder definition: $symbol"
    fi
done
"$tools/llvm-readelf" --dynamic "$elf" > "$work/dynamic"
grep -E '\(NEEDED\).*\[libbinder_ndk\.so\]' "$work/dynamic" \
    || fail "Missing direct dependency on libbinder_ndk.so"

mv -fT -- "$elf" "$out/$service"
printf 'Built %s (ILights V%s, %s)\n' "$out/$service" "$version" "$hash"
