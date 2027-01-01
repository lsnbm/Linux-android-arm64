#!/usr/bin/env bash
set -euo pipefail

directory=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
jobs=${1:-12}
ndk=${2:-${ANDROID_NDK_ROOT:-${ANDROID_NDK_HOME:-/opt/kernelsu-ndk/android-ndk-r29}}}
source_hash=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
deps="$directory/.deps"
downloads="$directory/.build/downloads"
mkdir -p "$deps" "$downloads"

archive="$downloads/openssl-3.5.10.tar.gz"
if [[ ! -f "$archive" ]]; then
    curl --fail --location --retry 2 --connect-timeout 15 --max-time 300 \
        https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz -o "$archive.download"
    printf '%s  %s\n' "$source_hash" "$archive.download" | sha256sum --check --status
    mv "$archive.download" "$archive"
fi
printf '%s  %s\n' "$source_hash" "$archive" | sha256sum --check --status

if [[ ! -s "$deps/lib/libcrypto.a" || ! -f "$deps/.source-sha256" ]] || [[ $(cat "$deps/.source-sha256" 2>/dev/null) != "$source_hash" ]]; then
    if [[ ! -x "$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
        printf 'Linux NDK not found: %s. Set ANDROID_NDK_ROOT or pass it as argument 2.\n' "$ndk" >&2
        exit 1
    fi
    work=$(mktemp -d /tmp/ls-openssl.XXXXXX)
    trap 'rm -rf "$work"' EXIT
    tar -xzf "$archive" -C "$work"
    export ANDROID_NDK_ROOT="$ndk"
    export PATH="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin:/usr/bin:/bin"
    (
        cd "$work/openssl-3.5.10"
        perl Configure android-arm64 -D__ANDROID_API__=26 no-shared no-tests
        if ! make -j"$jobs" build_libs > "$directory/.build/openssl-build.log" 2>&1; then
            tail -n 60 "$directory/.build/openssl-build.log" >&2
            exit 1
        fi
        mkdir -p "$deps/lib" "$deps/include"
        cp libcrypto.a "$deps/lib/"
        cp -R include/openssl "$deps/include/"
        cp LICENSE.txt "$deps/"
        printf '%s\n' "$source_hash" > "$deps/.source-sha256"
    )
fi
printf 'OpenSSL 3.5.10 libcrypto ready for Android arm64-v8a/API26\n'