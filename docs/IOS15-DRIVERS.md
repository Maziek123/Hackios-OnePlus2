# iOS 15 port: which OP2 kernel parts carry over (2026-11-29)

Comparison of the OnePlus 2 changes in the iOS 12 kernel (`xnu/xnu-4903.270.47` on branch `main`) with the
interfaces of Apple's `xnu-8020.140.41` (this branch, `xnu/xnu-8020.140.41`). Read from source only: nothing was
compiled yet, so these are estimates. Core files were found by searching for "OP2"/"MSM8994"; changes without
that marker (e.g. the 4 KB page setup) are not listed, so the real list is somewhat longer.

Useful facts about xnu-8020:
- It still has the Raspberry Pi 3 board config (`ARM64_BOARD_CONFIG_BCM2837`, Cortex-A53, `pexpert/arm64/BCM2837.h`,
  `config/MASTER.arm64.bcm2837`), and `osfmk/arm64/proc_reg.h` still supports 4 KB pages (`ARM_PGSHIFT 12`).
  It is the template for the MSM8994 platform layer.
- `ml_io_map` / `ml_io_map_wcomb` still exist; `IOSharedDataQueue`, `IOInterruptController`,
  `IOUserClient::clientMemoryForType` still exist.
- Allocation changed: typed `kalloc_data` / `kalloc_type` / `kheap` calls replace plain `kalloc`/`kfree` in many
  places (mechanical change in every driver).
- `bsd/pthread/` now holds the work-queue half of pthread in the kernel; memory management moved to
  `osfmk/arm/pmap/` (pmap_data, pmap_cs, ...).

## 1. Likely to work with small fixes (hardware drivers)

| Driver (iOS 12 tree) | Why |
|---|---|
| `bsd/dev/op2_emmc.c` (1492 lines) | plain block device; that kernel interface barely changed |
| `bsd/dev/op2_rpm.c`, `iokit/Kernel/arm/OP2Battery.cpp` (with RTC) | register access only. OP2Battery ported 2026-12-14 |
| `OP2Ath10k.cpp`, `OP2Wifi.cpp` (~7300 lines) | hardware code. Ported 2026-12-14 with no API change needed (built, not booted yet): [IOS15-WIFI.md](IOS15-WIFI.md) |
| `bsd/dev/op2_wlan.c` | network-interface (ifnet) KPI is stable. Ported 2026-12-14 unchanged |
| `bsd/dev/op2_keeplog.c`, `OP2Watchdog.cpp`, `OP2CPU.cpp` (PSCI CPU_ON) | small, little dependence on iOS |
| `OP2I2C.cpp` | the touch chip's hardware part; the part feeding iOS is group 2 |
| `bsd/dev/op2_usb.c` | hardware plus tty and ifnet APIs; probably fine, may need small fixes |
| `OP2InterruptController.cpp` (GICv2) | base class unchanged; check against the BCM2837 interrupt path |

## 2. Need a real fix (drivers that imitate Apple's drivers for iOS)

iOS 15's programs use other method numbers, record layouts and properties: trace each again on the phone, as for
iOS 12.

| Driver | What it imitates / why |
|---|---|
| `OP2Framebuffer.cpp` (2611 lines) | AppleCLCD / IOMobileFramebuffer. Panel, TE and flip code carries over; the user-client side needs redoing |
| `OP2Surface.cpp` | IOSurface: plane record layout and method numbers changed between versions |
| `OP2Digitizer.cpp` (+ input side of `OP2I2C`) | touch and buttons as backboardd expects them |
| `OP2GPU.cpp` | GPU interface for OP2Metal; A430 hardware part carries over, OP2Metal is redone in userland anyway |
| `OP2KeyStore.cpp`, `OP2Scaler.cpp`, `OP2Wifid.cpp` | stubs of Apple's keystore, scaler, Wi-Fi services; iOS 15 expects more |
| `OP2PlatformExpert.cpp` | identity: N56 (iPhone 6 Plus) -> N66 (iPhone 6s Plus) |
| `osfmk/arm64/op2_snapshot.c`, `bsd/kern/op2_shell_sync.c` | depend on task/proc internals and VFS internals that changed |

## 3. Replace or rewrite

| Part | Why |
|---|---|
| `bsd/op2_hfs/` (81 files, hfs-627.100.6 + shims) | replace with Apple's iOS 15-era `hfs-583.100.10` (github.com/apple-oss-distributions/hfs; not downloaded yet) and redo the shims |
| `bsd/pthread/op2_libpthread/` (built-in libpthread-330) | work queues are in the kernel now; vendor the matching libpthread version for the rest (psynch) |
| `bsd/kern/op2_amfi.c` | code signing changed (trust caches, pmap_cs); rewrite |
| Core changes in ~53 patched files: `osfmk/arm64/start.s`, `osfmk/arm/arm_init.c`, `sleh.c`, pmap/VM, timer, early PL011/ramoops log, PS_HOLD reset, IPIs (GIC SGI), `config/MASTER.arm64.msm8994`, `pexpert/pexpert/arm64/MSM8994.h` | the CPU/VM layer changed most; re-port on top of the BCM2837 config. **Biggest single job; milestone 1 depends on it** |

Patched core files by area (iOS 12 tree): bsd/kern 8, osfmk/arm64 5, bsd/dev 4, pexpert/pexpert 3, osfmk/arm 3,
iokit/Kernel 3, pexpert/arm 2, osfmk/vm 2, osfmk/prng 2, osfmk/kern 2, bsd/vfs 2, bsd/net 2, bsd/conf 2, and one
each in security, makedefs, iokit/conf, iokit/bsddev, config, bsd/sys, bsd/pthread.

## Suggested order

1. Core CPU/VM port + early log + `op2_deadline` -> kernel prints on the USB console (milestone 1).
2. eMMC + HFS+ -> system disk mounted from userdata.
3. USB (console, network).
4. The imitation drivers (group 2), one at a time, as iOS 15's programs ask for them; then OP2Metal.
