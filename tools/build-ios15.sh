#!/usr/bin/env bash
# Branch ios15: build the xnu-8020 kernel (iOS 15) for one machine config with Xcode 13.4.1.
#   tools/build-ios15.sh BCM2837          # Apple's own arm64 config (plan phase A)
#   tools/build-ios15.sh MSM8994          # OnePlus 2 (from plan step B1 on)
# Options (environment):
#   KERNEL_CONFIG=DEVELOPMENT   kernel config (default DEVELOPMENT)
#   JOBS=n                      parallel jobs (default: all cores)
#   MAKE_ARGS=-k                extra make arguments; -k keeps going and collects every error
#   CLEAN=1                     delete xnu-8020's BUILD/ first (needed after a config/MASTER change)
#   WERROR=1                    warnings are errors (default off: Apple's own code warns)
# Output: logs/build-ios15-<machine>.log (logs/ is gitignored; the tracked build.log is not touched),
#   kernel in xnu/xnu-8020.140.41/BUILD/obj/<CONFIG>_ARM64_<MACHINE>/mach.<config>.<machine>.
# Toolchain: everything from Xcode 13.4.1, the generation Apple built 8020 with (Apple
# clang 13.1.6 has __builtin_xnu_type_*; its iig/mig match 8020's IORPC/MIG); SDK files from Xcode 10.3
# (iPhoneOS 12.4 for the kernel, which is built -nostdinc; MacOSX 10.14 for host tools). SDKROOT=iphoneos
# SDKVERSION=15.0 makes 8020 build an iOS kernel (XNU_TARGET_OS_IOS); a macOS SDKROOT builds its macOS kernel.
set -euo pipefail
cd "$(dirname "$0")/.."
REPO="$PWD"
MACHINE="${1:?usage: tools/build-ios15.sh MACHINE (BCM2837, MSM8994) [make args]}"
shift

XNU_SRC="$REPO/xnu/xnu-8020.140.41"
X13="$HOME/xcode-13.4.1/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain"
export XNU_TOOLCHAIN="${XNU_TOOLCHAIN:-$X13}"
export XNU_GEN_TOOLCHAIN="${XNU_GEN_TOOLCHAIN:-$XNU_TOOLCHAIN}"
export XCODE_ROOT="${XCODE_ROOT:-$HOME/xcode-10.3/Xcode.app/Contents/Developer}"
for t in "$XNU_TOOLCHAIN/usr/bin/clang" "$XNU_GEN_TOOLCHAIN/usr/bin/iig" "$XNU_GEN_TOOLCHAIN/usr/bin/mig"; do
  [ -x "$t" ] || { echo "missing $t (unpack Xcode_13.4.1.xip into ~/xcode-13.4.1; make cannot take paths with spaces)" >&2; exit 1; }
done
[ -d "$XCODE_ROOT/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS12.4.sdk" ] ||
  { echo "missing the iPhoneOS 12.4 SDK in $XCODE_ROOT (Xcode 10.3)" >&2; exit 1; }

# bsd/sys/make_symbol_aliasing.sh needs Apple's availability.pl, which public SDKs lack: AvailabilityVersions-113
# (iOS 15.6 era, Apple open source), fetched once outside the repo.
AV_DIR="$HOME/xnu-build-tools/AvailabilityVersions-113"
[ -x "$AV_DIR/availability.pl" ] || git clone -q --depth 1 --branch AvailabilityVersions-113 \
  https://github.com/apple-oss-distributions/AvailabilityVersions.git "$AV_DIR"
export AVAILABILITY_PL="$AV_DIR/availability.pl"

export PATH="$REPO/tools:$PATH"   # tools/xcrun answers Apple's makefiles
unset DEVELOPER_DIR

CONFIG="${KERNEL_CONFIG:-DEVELOPMENT}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu)}"
BUILD="$XNU_SRC/BUILD"
[ "${CLEAN:-0}" = 1 ] && rm -rf "$BUILD"
mkdir -p "$BUILD/obj" "$BUILD/dst" "$REPO/logs"
machine_lc="$(echo "$MACHINE" | tr 'A-Z' 'a-z')"
config_lc="$(echo "$CONFIG" | tr 'A-Z' 'a-z')"
LOG="$REPO/logs/build-ios15-$machine_lc.log"
KERNEL="$BUILD/obj/${CONFIG}_ARM64_${MACHINE}/mach.$config_lc.$machine_lc"

# Wi-Fi firmware (2026-12-14): embed firmware/qca6174/{firmware-6.bin,bdwlan30.bin} (and the optional wifi-network.txt)
# as the gitignored op2_wifi_fw.h / op2_wifi_net.h for OP2Ath10k.cpp; without them the kernel builds and Wi-Fi step 2c
# (boot-arg wifi=5 and up) says no firmware is built in. OP2_WIFI_FW_DIR=<dir> reads them from elsewhere.
if [ "$MACHINE" = MSM8994 ]; then
  python3 tools/gen-wifi-fw.py
fi

echo "[build-ios15] $CONFIG ARM64 $MACHINE, $JOBS jobs, log $LOG"
status=0
# shellcheck disable=SC2086  # MAKE_ARGS is a word list on purpose
make -C "$XNU_SRC" -j"$JOBS" MAKEJOBS="--jobs=$JOBS" ${MAKE_ARGS:-} \
  VERBOSE=YES \
  SRCROOT="$XNU_SRC" OBJROOT="$BUILD/obj" DSTROOT="$BUILD/dst" \
  SDKROOT=iphoneos SDKVERSION=15.0 HOST_OS_VERSION=10.14 \
  ARCH_CONFIGS=ARM64 KERNEL_CONFIGS="$CONFIG" MACHINE_CONFIGS="$MACHINE" \
  ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64 \
  XCRUN="$REPO/tools/xcrun" \
  BUILD_LTO=0 DO_CTFCONVERT=0 DO_CTFMERGE=0 BUILD_WERROR="${WERROR:-0}" \
  "$@" > "$LOG" 2>&1 || status=$?

# compiler/linker errors only (source lines quoted under warnings can contain "error:"; ld warnings are not errors)
ERR_RE=':[0-9]+:[0-9]+: (fatal )?error:|^(clang|ld|iig|mig): error|^ld: [^w]|Undefined symbols|No rule to make target|\*\*\* \['
if [ "$status" -ne 0 ] || grep -qE "$ERR_RE" "$LOG"; then
  echo "[build-ios15] FAILED (make exit $status). Errors:" >&2
  grep -nE "$ERR_RE" "$LOG" | grep -v 'Error 2' | head -40 >&2
  exit 1
fi
[ -f "$KERNEL" ] || { echo "[build-ios15] make succeeded but $KERNEL is missing" >&2; exit 1; }
echo "[build-ios15] OK: $KERNEL"
