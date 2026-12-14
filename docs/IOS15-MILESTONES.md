# iOS 15 port: milestones, based on Veerhooda's iOS 12 order (2026-12-01)

The iOS 12 port went through these steps (reports on `main` and `oldios15`). Same order
here, with exit criteria that cannot be met by a scripted user (an audit on 2026-11-11 found that earlier "verified" claims
were partly driven by one, so only the ORDER is reused, not the old "verified" statements).
Target: xnu-8020.140.41 (iOS 15.4 era) + an iOS 15 root for iPhone 6s Plus (N66, A9, ARMv8.0 arm64 slice, no PAC).
Everything not marked NEW is carried over from `main` (docs/IOS15-DRIVERS.md has the per-file list).

**On 14 December 2026:** I0 to I10 are done. I11 (Wi-Fi, clock, Bluetooth, sound) and I12 are open.

| iOS 15 | Veer's iOS 12 step | What it is on 8020 | Exit criterion (evidence in the log) |
|---|---|---|---|
| I0 | M0 backups | nothing new: partitions already dumped (backup/, SHA256SUMS); Mac toolchain check | tools/ios15-toolchain-check.sh: only the known ptrauth line fails; stock BCM2837 build of xnu-8020 reaches the first real error |
| I1 | Config base | NEW: MSM8994 machine config on 8020 (MakeInc.def, MASTER.arm64.msm8994, MSM8994.h, board_config.h) | `make` for MSM8994 links a kernel image |
| I2 | Toolchain & bring-up: UART/ramoops log, PS_HOLD reset on panic, recovery cookie, 4 KB pages, early memory | re-port start.s, arm_init.c, machine_routines.c, proc_reg.h on 8020 + op2_deadline; the new pmap (osfmk/arm/pmap/) at 4 KB | kept log (ramoops) shows the first kernel lines after `fastboot boot`; deadline restart lands in TWRP |
| I3 | M4b GICv2 + virtual timer | OP2InterruptController + CNTV tick on 8020's interrupt path | scheduler ticks, kernel threads run (log) |
| I4 | USB console (ours, after Veer) | op2_usb.c: CDC-ACM console | live kernel log on /dev/cu.usbmodem* |
| I5 | M3 PlatformExpert, libpthread, early root | OP2PlatformExpert N66; pthread: keep kernel work queues, vendor the matching libpthread; root discovery | kernel reaches "root device" step with a RAM disk |
| I6 | M4 HFS + static RAM-disk root | NEW: replace our HFS with Apple's hfs-583.100.10 + shims; AMFI/pmap_cs/trust-cache stub (NEW, replaces op2_amfi.c) | RAM-disk root mounts; launchd is exec'd and runs (log of its first syscalls) |
| I7 | M5 eMMC + persistent root | op2_emmc.c (SDHCI) on 8020; iOS 15 userdata image for N66 | root mounted from eMMC; a file written and read back after a reboot |
| I8 | M6 keystore stubs, watchdog, launchd bootstrap | OP2KeyStore, OP2Watchdog re-traced for iOS 15's daemons | launchd, configd, logd stay up for 10 min (crash lines counted by the op2quiet logger, not assumed) |
| I9 | M9 SMP, buttons/HID, first display | PSCI CPU_ON, then OP2Framebuffer + OP2Digitizer redone for iOS 15's IOMobileFramebuffer/HID | cpus=4 stable; screen shows iOS 15 UI drawn by the CPU; a REAL touch moves it (no synthetic input) |
| I10 | M10+ Metal / GPU | OP2GPU + OP2Metal userland for iOS 15's QuartzCore (our Mesa/ir3 shim, same pins) | compositing on the GPU; the "not on the GPU" pipeline count printed and tracked |
| I11 | Later work (Wi-Fi, audio, RTC, Bluetooth) | Wi-Fi, op2netd, RTC steps as on `main` | same tests as `main` (`tools/wifi-sim` there, README rows) |
| I12 | (none: last step, new) | NEW: App Store / Apple-account signing via an on-device SAP signer (sapd, see below) | an App Store sign-in works on the phone, or the log shows `signer ready` and a successful `/sign` request |

## Differences from iOS 12 to plan for
- 8020 has no HFS-era VFS assumptions we can rely on; the pmap is rewritten (pmap_cs): I2 and I6 are the risky steps.
- iOS 15 userland imitations (IOSurface, AppleCLCD, keystore) must be traced again on the phone, as for iOS 12 (I8-I10).
- `main` keeps moving (RTC step 2, Bluetooth, blur shaders): do those on `main` first and carry the result over.

## I12: App Store signing (sapd), the last milestone
Lead: HakiOS `tools/sapd` (github.com/oosexgang/hakios-xnu-kernel, branch `common`, commit a5f7baeb, 2026-12-01).
It runs ipatool v2.7.0's SAP engine, i.e. the x86 code of Apple's macOS CoreFP/CommerceKit, in the Unicorn emulator,
and serves signatures on `127.0.0.1:8099/sign`; its setup handshake talks to Apple (fpinit.itunes.apple.com).
- Needs Wi-Fi (I11) for the handshake.
- Open: how the phone's signing requests reach `/sign`. HakiOS does not document its client; decide where to hook
  without patching Apple's apps (CLAUDE.md: never patch SpringBoard; same spirit for storeagent & co.).
- Build: port `build-ios.sh` (Linux) to the Mac (Go, CMake, Ninja, ldid; ld64 and SDKs are native); it targets an
  iPhoneOS 16.5 SDK, check it against iOS 15.
- Apple's CoreFP/CommerceKit assets stay local and are never committed (like the Wi-Fi firmware).
- Gray area under Apple's terms; Apple can block it server-side at any time.

## Rules
Branch `ios15` only for this work; boot only with `fastboot boot`; op2_deadline + BCB cookie on every image; never
`fastboot flash`; no commit or push without the user's explicit "yes"/"push"; private-data scan before every push.
