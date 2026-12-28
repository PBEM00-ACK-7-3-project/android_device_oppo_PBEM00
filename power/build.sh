#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Standalone ARM64 build: Android 17 frozen APIs, SDK build-tools 36, NDK r27c.
set -euo pipefail

[[ $# == 5 ]] || { printf 'Usage: %s ANDROID_TOP AIDL NDK LIBBINDER_NDK_SO OUT_DIR\n' "$0" >&2; exit 2; }
src=$(dirname "$(realpath -- "${BASH_SOURCE[0]}")")
top=$(realpath -e -- "$1")
aidl=$(realpath -e -- "$2")
tools=$(realpath -e -- "$3/toolchains/llvm/prebuilt/linux-x86_64/bin")
binder_so=$(realpath -e -- "$4")
out=$(realpath -m -- "$5")
case "$out" in
    "${src%/*}"|"${src%/*}"/*|"$top"|"$top"/*) printf 'Use a separate output directory\n' >&2; exit 2 ;;
esac

api=$top/hardware/interfaces
power=$api/power/aidl/aidl_api/android.hardware.power/7
common=$api/common/aidl/aidl_api/android.hardware.common/2
fmq=$api/common/fmq/aidl/aidl_api/android.hardware.common.fmq/1
binder=$top/frameworks/native/libs/binder/ndk
service=android.hardware.power-service.schedutil
mkdir -p -- "$out"
work=$(mktemp -d "$out/.build.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
export TMPDIR="$work"

# Generate the whole frozen import chain. Never resolve IPower against the
# legacy version of android.hardware.power-V1-ndk.so in the old vendor image.
generate() {
    local root=$1 hash=$2
    shift 2
    local -a hashes
    mapfile -t hashes < "$root/.hash"
    [[ ${hashes[-1]} == "$hash" ]] || { printf 'Wrong AIDL hash: %s\n' "$root" >&2; exit 1; }
    "$aidl" --lang=ndk --structured --stability=vintf --min_sdk_version=33 \
        --version="${root##*/}" --hash="$hash" --omit_invocation \
        -I "$power" -I "$fmq" -I "$common" -h "$work/include" -o "$work/gen" "$@"
}
generate "$common" c32ddfdeb69c6e4a8a45519e6f9a39c4b66fd99f "$common"/android/hardware/common/*.aidl
generate "$fmq" 6a780550f6e6965d6969fd7964c3ca81b6b0ccdf "$fmq"/android/hardware/common/fmq/*.aidl
generate "$power" 4642211f44ad39c8c592b3611e62d29974b784b5 "$power"/android/hardware/power/*.aidl

cxx=("$tools/aarch64-linux-android33-clang++" -std=c++20 -O2 -fvisibility=hidden
     -fdata-sections -ffunction-sections -D__ANDROID_VENDOR__ -DBINDER_STABILITY_SUPPORT
     "-ffile-prefix-map=$work=out" "-ffile-prefix-map=$top=." "-ffile-prefix-map=$src=power"
     -I "$work/include" -isystem "$binder/include_cpp" -isystem "$binder/include_platform")
objects=()
for file in "$work"/gen/android/hardware/{common,common/fmq,power}/*.cpp; do
    [[ -f $file ]] || continue
    obj=$work/$(basename "${file%.cpp}").o
    "${cxx[@]}" -c "$file" -o "$obj"
    objects+=("$obj")
done
elf=$work/service
"${cxx[@]}" -Wall -Wextra -Werror -static-libstdc++ -Wl,--gc-sections,-z,defs,-z,now \
    "$src/service.cpp" "${objects[@]}" "$binder_so" -llog -o "$elf"
"$tools/llvm-strip" --strip-unneeded "$elf"
"$tools/llvm-readelf" -d "$elf" > "$elf.dynamic"
grep -q 'NEEDED.*\[libbinder_ndk.so\]' "$elf.dynamic"
! grep -Eq 'RPATH|RUNPATH|NEEDED.*\[(android.hardware|libc\+\+)' "$elf.dynamic" || exit 1
"$tools/llvm-readelf" --wide --dyn-syms "$work/service" > "$work/imports"
for symbol in AServiceManager_addService ABinderProcess_joinThreadPool AIBinder_markVintfStability; do
    grep -Eq "[[:space:]]UND[[:space:]]+${symbol}(@|[[:space:]]|$)" "$work/imports"
done
install -m 755 "$work/service" "$out/$service"
printf 'Built %s (IPower V7)\n' "$out/$service"
