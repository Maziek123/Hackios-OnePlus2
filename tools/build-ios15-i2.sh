#!/usr/bin/env bash
# Branch ios15, milestone I2: the xnu-8020 kernel for MSM8994 as a RAM-boot image. Nothing but the kernel runs yet
# (no eMMC, no root file system, one CPU); it writes its log to ramoops and the deadline restarts it into TWRP.
#   tools/build-ios15-i2.sh              # kernel (tools/build-ios15.sh MSM8994) + out/xnu-boot.img
#   tools/build-ios15-i2.sh --no-xnu     # repackage only
#   DEADLINE=60 tools/build-ios15-i2.sh  # op2_deadline in seconds (default 300, as setup.sh; CPUS default 4)
#   EXTRA="kt=6" tools/build-ios15-i2.sh # extra boot-args
#   RAMDISK=out/ios15-test-rd.img tools/build-ios15-i2.sh   # root image as md0 (+ rd=md0); tools/mk-ios15-test-rd.sh
# Boot it like every image, from TWRP (arms the BCB cookie, then fastboot boot; never flashes):
#   SERIAL=<serial> bash tools/boot-daily.sh
# then, back in TWRP: SERIAL=<serial> bash tools/pull-log.sh (the ramoops console, logs/daily-*.log).
set -euo pipefail
cd "$(dirname "$0")/.."

# -enable_kprintf_spam: xnu-8020 DEVELOPMENT kernels drop kprintf without it. debug=0x8 (DB_KPRT) sends kprintf to
# the console; startup_debug=1 prints each startup step; cpus=${CPUS:-4} (I9 D6: the secondary-CPU entry is ported; default 4).
# KFLAGS (2026-12-05): the debug part, overridable for speed tests (KFLAGS="-v debug=0x8 serial=3 startup_debug=1"
# drops kprintf: per-frame and per-call kernel traces stop costing CPU).
KFLAGS="${KFLAGS:--v debug=0x8 serial=3 -enable_kprintf_spam startup_debug=1}"
CMDLINE="$KFLAGS cpus=${CPUS:-4} keepsyms=1 op2_deadline=${DEADLINE:-300}${RAMDISK:+ rd=md0}${EXTRA:+ $EXTRA}"
if [ ${#CMDLINE} -ge 250 ]; then
  echo "cmdline is ${#CMDLINE} bytes; the payload holds 255. Trim it." >&2; exit 1
fi

if [ "${1:-}" != "--no-xnu" ]; then
  bash tools/build-ios15.sh MSM8994
fi
KERNEL=xnu/xnu-8020.140.41/BUILD/obj/DEVELOPMENT_ARM64_MSM8994/mach.development.msm8994
[ -f "$KERNEL" ] || { echo "missing $KERNEL (build it first)" >&2; exit 1; }

# --nvram: /chosen nvram-bank-size + nvram-proxy-data (an empty NVRAM bank, as iBoot passes it); xnu-8020's
# IODTNVRAM crashes in PE_init_iokit without it. Off for xnu-4903 (main), which reads it too.
python3 tools/mkadt.py out/op2-hardware.adt --nvram
# RAMDISK: mkpayload puts the image right after the kernel and records it in /chosen/memory-map "RAMDisk";
# IOFindBSDRoot turns that into /dev/md0, which rd=md0 makes the root device.
if [ -n "${RAMDISK:-}" ]; then
  [ -f "$RAMDISK" ] || { echo "missing RAMDISK image $RAMDISK (tools/mk-ios15-test-rd.sh)" >&2; exit 1; }
fi
python3 tools/mkpayload.py "$KERNEL" out/op2-hardware.adt out/op2-hardware-payload.bin --cmdline "$CMDLINE" \
  ${RAMDISK:+--ramdisk "$RAMDISK"}
python3 shim/build.py --payload out/op2-hardware-payload.bin --output out/xnu-boot.img
echo "Built out/xnu-boot.img (cmdline ${#CMDLINE} bytes):"
echo "  $CMDLINE"
