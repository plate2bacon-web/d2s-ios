#!/bin/bash
# Build unified Galaxy Note10+ (d2s / Exynos 9825, MACHINE_CONFIGS=A5XELTE) XNU 8796 kernel on Ubuntu Linux
# using Scion-Project's xnu-deps cross-toolchain (clang + cctools ld64 + iPhoneOS16.5.sdk).
set -eo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/xnu-env.sh"
cd "$XNU_SRC" || exit 1

if [ "$XNU_HOST_OS" = Darwin ]; then
    HOSTCC=clang
else
    HOSTCC="clang -include $XNUDEPS/hostinc/hostcompat.h -I$XNUDEPS/hostinc -Wno-unused-command-line-argument -Wno-error=implicit-function-declaration"
    mkdir -p "$XNUDEPS/hostinc/mach-o"
    for f in loader.h nlist.h fat.h; do
        [ -f "$XNUDEPS/hostinc/mach-o/$f" ] || cp EXTERNAL_HEADERS/mach-o/$f "$XNUDEPS/hostinc/mach-o/"
    done
fi

export XNU_CLANG_TAVI_FLAG=$(/usr/bin/clang -enable-trivial-auto-var-init-zero-knowing-it-will-be-removed-from-clang -fsyntax-only -x c /dev/null >/dev/null 2>&1 && echo 1 || echo 0)

exec make \
    PLATFORM=MacOSX \
    SDKVERSION="${XNU_SDK_VERSION:-13.3}" \
    SDKROOT="$XNU_SDK_PATH" \
    FAKEROOT_DIR="$XNU_SDK_PATH" \
    MIG="$XNUDEPS/host/bin/mig" \
    MIGCOM="$XNUDEPS/host/bin/migcom" \
    XCRUN="$XNUDEPS/host/bin/xcrun" \
    ARCH_CONFIGS=ARM64 \
    MACHINE_CONFIGS="${MACHINE:-A5XELTE}" \
    KERNEL_CONFIGS="${KERNEL_CONFIG:-DEVELOPMENT}" \
    ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64 \
    OTHER_CFLAGS="-mkernel -nostdinc -Wno-packed -mcpu=cortex-a53 -march=armv8-a+crypto" \
    BUILD_WERROR=0 BUILD_LTO=0 DO_CTFMERGE=0 BUILD_DSYM=0 UBSAN_MINIMAL_RUNTIME="" \
    HOST_CC="$HOSTCC" HOST_FLEX=flex HOST_BISON=bison HOST_GM4=m4 \
    CC=xnu-clang CXX=xnu-clang++ LOGCOLORS=n "$@"
