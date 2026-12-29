#!/usr/bin/env bash
set -euo pipefail

TEST_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
KERNEL_DIR="${KERNEL_DIR:-/root/6.1-Android14}"
KERNEL_BUILD="${KERNEL_BUILD:-$(readlink -f "${KERNEL_DIR}/bazel-bin/common/kernel_aarch64")}"
KERNEL_IMAGE="${KERNEL_IMAGE:-/root/lsdriver-qemu/6.1-Android14/kernel/Image}"
CLANG_ROOT="${CLANG_ROOT:-${KERNEL_DIR}/prebuilts/clang/host/linux-x86/clang-r487747c}"
NDK_ROOT="${NDK_ROOT:-${KERNEL_DIR}/prebuilts/ndk-r23/toolchains/llvm/prebuilt/linux-x86_64}"
QEMU="${QEMU:-qemu-system-aarch64}"
LOG_FILE="${LOG_FILE:-${TEST_DIR}/qemu.log}"

test -f "${KERNEL_IMAGE}"
test -f "${KERNEL_BUILD}/.config"
test -x "${CLANG_ROOT}/bin/clang"
test -x "${NDK_ROOT}/bin/clang"
command -v "${QEMU}" >/dev/null
command -v cpio >/dev/null

export PATH="${CLANG_ROOT}/bin:${PATH}"
modpost=()
if [[ ! -f "${KERNEL_BUILD}/Module.symvers" ]]; then
    echo 'DRM_OVERLAY_BUILD_NOTE Module.symvers missing; guest loading must validate imports.'
    modpost+=(KBUILD_MODPOST_WARN=1)
fi
make -C "${KERNEL_DIR}/common" O="${KERNEL_BUILD}" M="${TEST_DIR}" \
    ARCH=arm64 LLVM=1 LLVM_IAS=1 CONFIG_DEBUG_INFO_BTF_MODULES= \
    "${modpost[@]}" modules -j"${JOBS:-8}"

work="$(mktemp -d)"
trap 'rm -rf -- "${work}"' EXIT
mkdir -p "${work}/rootfs/dev" "${work}/rootfs/proc"
cp "${TEST_DIR}/drm_overlay_test.ko" "${work}/rootfs/drm_overlay_test.ko"
"${NDK_ROOT}/bin/clang" --target=aarch64-linux-android23 --sysroot="${NDK_ROOT}/sysroot" \
    -std=gnu11 -O2 -Wall -Wextra -Werror -static -fno-stack-protector -Wl,--build-id=none \
    "${TEST_DIR}/test_init.c" -o "${work}/rootfs/init"
chmod 755 "${work}/rootfs/init"
mknod -m 600 "${work}/rootfs/dev/console" c 5 1
(
    cd "${work}/rootfs"
    find . -print0 | cpio --null --create --format=newc > "${work}/initramfs.cpio"
)

set +e
timeout "${QEMU_TIMEOUT:-60}s" "${QEMU}" \
    -machine virt,secure=off,gic-version=3 -nodefaults -cpu max -m 512 -smp 2 \
    -kernel "${KERNEL_IMAGE}" -initrd "${work}/initramfs.cpio" \
    -append 'console=ttyAMA0,115200 earlycon=pl011,mmio,0x09000000 loglevel=7 rdinit=/init panic=-1' \
    -display none -serial stdio -monitor none -no-reboot </dev/null > "${LOG_FILE}" 2>&1
result=$?
set -e
if [[ ${result} -ne 0 ]] || \
    ! grep -q 'DRM_OVERLAY_TEST_PASS cases=13 hardware=not_tested' "${LOG_FILE}" || \
   ! grep -q '^DRM_OVERLAY_GUEST_PASS loaded=1 unloaded=1' "${LOG_FILE}" || \
   grep -Eq 'Kernel panic|Internal error:|BUG:|Oops:|WARNING:|DRM_OVERLAY_.*FAIL' "${LOG_FILE}"; then
    tail -n 100 "${LOG_FILE}"
    echo "DRM_OVERLAY_SUITE_FAIL qemu_exit=${result} log=${LOG_FILE}" >&2
    exit 1
fi
grep -E 'DRM_OVERLAY_(CASE_PASS|TEST_PASS|GUEST_PASS)' "${LOG_FILE}"
echo "DRM_OVERLAY_SUITE_PASS log=${LOG_FILE}"