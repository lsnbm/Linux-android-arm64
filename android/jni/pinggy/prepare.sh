#!/usr/bin/env bash
set -euo pipefail

directory=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
jobs=${1:-12}
ndk=${2:-${ANDROID_NDK_ROOT:-${ANDROID_NDK_HOME:-/opt/kernelsu-ndk/android-ndk-r29}}}
sdk_hash=a317cdef960a01620603f5b2e7f3a535da65d2e1a3efb05166e49fae902a8d25
openssl_hash=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
deps="$directory/.deps"
downloads="$directory/.build/downloads"
mkdir -p "$deps" "$downloads"

download() {
    local url=$1 destination=$2 expected=$3
    if [[ ! -f "$destination" ]]; then
        curl --fail --location --retry 2 --connect-timeout 15 --max-time 300 "$url" -o "$destination.download"
        printf '%s  %s\n' "$expected" "$destination.download" | sha256sum --check --status
        mv "$destination.download" "$destination"
    fi
    printf '%s  %s\n' "$expected" "$destination" | sha256sum --check --status
}

sdk_archive="$downloads/libpinggy-0.4.1.tar.gz"
download https://codeload.github.com/Pinggy-io/libpinggy/tar.gz/refs/tags/v0.4.1 "$sdk_archive" "$sdk_hash"
if [[ ! -f "$deps/libpinggy/.source-sha256" ]] || [[ $(cat "$deps/libpinggy/.source-sha256") != "$sdk_hash" ]]; then
    mkdir -p "$deps/libpinggy"
    tar -xzf "$sdk_archive" --strip-components=1 -C "$deps/libpinggy"
    printf '%s\n' "$sdk_hash" > "$deps/libpinggy/.source-sha256"
fi
if patch --silent --force --fuzz=0 --dry-run --reverse -p1 -d "$deps/libpinggy" < "$directory/tls-verify.patch" > /dev/null 2>&1; then
    printf 'Pinggy TLS verification patch already applied\n'
else
    patch --batch --fuzz=0 --forward -p1 -d "$deps/libpinggy" < "$directory/tls-verify.patch"
fi

openssl_archive="$downloads/openssl-3.5.10.tar.gz"
download https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz "$openssl_archive" "$openssl_hash"
if [[ ! -s "$deps/openssl/lib/libssl.a" || ! -s "$deps/openssl/lib/libcrypto.a" || ! -f "$deps/openssl/.source-sha256" ]] || [[ $(cat "$deps/openssl/.source-sha256" 2>/dev/null) != "$openssl_hash" ]]; then
    if [[ ! -x "$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
        printf 'Linux NDK not found: %s. Set ANDROID_NDK_ROOT or pass it as argument 2.\n' "$ndk" >&2
        exit 1
    fi
    work=$(mktemp -d /tmp/ls-pinggy-openssl.XXXXXX)
    trap 'rm -rf "$work"' EXIT
    tar -xzf "$openssl_archive" -C "$work"
    export ANDROID_NDK_ROOT="$ndk"
    export PATH="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin:/usr/bin:/bin"
    (
        cd "$work/openssl-3.5.10"
        perl Configure android-arm64 -D__ANDROID_API__=26 no-shared no-tests
        if ! make -j"$jobs" build_libs > "$directory/.build/openssl-build.log" 2>&1; then
            tail -n 60 "$directory/.build/openssl-build.log" >&2
            exit 1
        fi
        mkdir -p "$deps/openssl/lib" "$deps/openssl/include"
        cp libssl.a libcrypto.a "$deps/openssl/lib/"
        cp -R include/openssl "$deps/openssl/include/"
        cp LICENSE.txt "$deps/openssl/"
        printf '%s\n' "$openssl_hash" > "$deps/openssl/.source-sha256"
    )
fi
printf 'Pinggy SDK 0.4.1 + OpenSSL 3.5.10 ready for Android arm64-v8a/API26\n'