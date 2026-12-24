# iOS 15 on OnePlus 2

Apple **iOS 15.6** (`19G71`, the iPhone 6s Plus root filesystem, `iPhone8,2`) running on a **OnePlus 2**
(`ONE A2003`, Qualcomm Snapdragon 810 / MSM8994) through a port of Apple's open-source XNU kernel
**xnu-8020.140.41**, the exact kernel source of iOS 15.6. The phone boots from Qualcomm's own bootloader into a
small shim, XNU takes over, mounts a real HFS+ root on the eMMC userdata partition and runs launchd, backboardd and
SpringBoard to Setup Assistant's welcome screen.

This is the **`ios15` branch**. The earlier iOS 12.5.7 port (xnu-4903, lock screen, home screen, GPU compositing,
Wi-Fi bring-up) is on **`main`**; much of this branch's driver code was carried over from there.

The kernel tree is in this repository: `xnu/xnu-8020.140.41`. One clone is enough.

## Screenshots

Photographed from the phone's screen during test boots (2026-12-03 to 12-05):

| Boot, progress bar | Boot, Apple logo | iOS 15 Setup Assistant |
|:---:|:---:|:---:|
| <img src="docs/img-ios15-boot.jpg" width="240" alt="OnePlus 2 booting iOS 15: Apple logo and progress bar"> | <img src="docs/img-ios15-apple-logo.jpg" width="240" alt="OnePlus 2 booting iOS 15: Apple logo"> | <img src="docs/img-ios15-hello.jpg" width="240" alt="iOS 15 welcome screen on the OnePlus 2: hello, Press home to open"> |
| the kernel's boot screen, here during iOS 15's data migration (a normal boot's bar is shorter) | still booting, after the progress bar | iOS 15's welcome screen, drawn by CoreAnimation at 1080×1920 |

---

## Status (2026-12-05)

| Area | State |
|---|---|
| **Boot** | Bootloader → shim → XNU → launchd → backboardd/SpringBoard → Setup's welcome screen in **under 2 minutes** |
| **Display** | iOS 15's CoreAnimation drawn in software at the panel's native **1080×1920**; swap protocol, vsync and frame info as iOS 15 expects; tear check (TE) working; backlight level settable. Welcome screen ~**20–25 fps**, the boot progress screen up to 60 |
| **CPU** | **2 cores** (A53) at **1536 MHz** (stock TURBO voltage) with an idle governor; thermal thread holds the CPU at 768 MHz at 70 °C and above; peaks seen ~58–60 °C |
| **Touch** | Works (Synaptics S3320 over I2C); a bottom-centre strip acts as Home; a tap wakes the screen |
| **Buttons** | Home as a HID service for backboardd; the physical chin key (FPC1150 sensor) does not register yet (its interrupt line stays latched) |
| **Storage** | eMMC root, journaled HFS+ with Apple's file owners; in-place file tool for the phone's volume |
| **Audio** | No hardware audio; a silent HAL device, and mediaserverd no longer crash-loops |
| **GPU** | Adreno 430 kernel driver ported from `main` and building; **not yet tested on the phone**. Userland slots for the Metal driver are on the phone's userdata |
| **Network, Bluetooth, RTC** | Not ported to this branch yet (see `main`) |

Known issues:
* iOS asks to sleep the display after ~2 minutes; the kernel answers with a Home press (`op2nosleep`), which on the
  welcome screen turns it light grey. A Power press was tried and reverted (iOS took it as a held button).
* Software drawing is the frame-rate limit: one CoreAnimation thread on one A53 core, plus an 8 MB copy per frame
  into the panel buffer. 60 fps needs the GPU path.

Plans and results: [docs/IOS15-PLAN.md](docs/IOS15-PLAN.md), [docs/IOS15-MILESTONES.md](docs/IOS15-MILESTONES.md),
[docs/IOS15-I9-PLAN.md](docs/IOS15-I9-PLAN.md) (display, touch, SMP), [docs/IOS15-STATUS.md](docs/IOS15-STATUS.md).

---

## How a test round works

Every boot is a RAM boot of a freshly built image. A software deadline (`op2_deadline`) resets the phone into
TWRP, where the kernel log is pulled from ramoops.

```bash
bash tools/build-ios15.sh MSM8994                       # build the kernel
CPUS=2 DEADLINE=300 EXTRA="rd=emmcroot0 emmcroot=userdata emmcrw=1 rootrw=1 op2dispsize=1 op2vsync_us=16667" \
  bash tools/build-ios15-i2.sh --no-xnu                 # boot image out/xnu-boot.img (boot-args under 250 bytes)
bash tools/snapshot.sh <label> "what changed"           # keep this image in out/snapshots/ to go back to
SERIAL=<serial> bash tools/boot-daily.sh                # phone in TWRP: arm the recovery cookie, fastboot boot
SERIAL=<serial> bash tools/pull-log.sh                  # after the reset: logs/daily-*.log
```

* `build-ios15-i2.sh`: `CPUS=` sets `cpus=` (default 1), `DEADLINE=` the deadline in seconds, `EXTRA=` appends
  boot-args, `KFLAGS=` replaces the debug part (e.g. without `-enable_kprintf_spam`).
* Useful lines in the log: `OP2 FB TL min<n>` (frames, panel updates, content, TE, touch), `OP2 FB PERF`,
  `OP2 CRASH` (with the library crash messages), `OP2 THERM`, `OP2 PROF` (kernel profiler), `OP2 PSNAP`
  (per-process CPU and thread states before the reset).
* `tools/camgrab/grab.sh` records the phone's screen from an iPhone camera app on the Mac (Iriun, video only);
  `tools/camgrab/movframes` cuts a recording into frames.

### Common boot-args

| Boot-arg | Meaning |
|---|---|
| `op2_deadline=N` | reset into TWRP after N seconds (always set) |
| `cpus=N` | number of cores (via `CPUS=`) |
| `op2dispsize=1` | report the panel's 1080×1920 to iOS |
| `op2vsync_us=N` | vsync period (16667 = 60 Hz) |
| `op2noexec=a,b` | refuse to start these programs (testing) |
| `op2fb_direct=1` | direct scanout of iOS's surfaces (off by default: slower) |
| `op2nosleep=0` | do not answer iOS's display sleep with a Home press |
| `op2_cpuboost=0`, `op2_therm=0` | no boost / no thermal thread (and so no boost) |
| `op2aiav=0` | let mediaserverd see the audio-input listener requests again |
| `op2prof=0`, `op2psnap1=N`, `op2psnap=N` | profiler off / process snapshots |

### The userdata image

`sudo python3 tools/mkop2root15.py` builds `out/ios15-userdata.dmg` (12 GB, case-sensitive journaled HFS+) from
`iPhone_5.5_15.6_19G71_Restore.ipsw`: Apple's owners kept, the generic tweaks, a silent audio device, the
Accessibility preferences for a CPU-drawn UI, and zero-padded slots for the GPU userland. Writing it to the phone is
a full `fastboot flash userdata` (12.9 GB written to the eMMC), so it is done rarely and only deliberately.

For small changes, `tools/op2hfsw.py` adds folders and files to the phone's volume in place over adb (TWRP):
it replays the HFS journal exactly as the kernel would, inserts catalog records, marks the allocation bitmap,
updates both volume headers and saves every block it overwrites (`undo`). (`tools/op2hfs.py`, from `main`, overwrites
same-size files in place but has the iOS 12 volume's catalog position built in, so it does not work on the iOS 15
volume as it is.)

### Safety rules (the phone is hard to recover)

* Boot test images only with `fastboot boot` (via `tools/boot-daily.sh`); flashing userdata is a deliberate,
  separate step, never part of a test round.
* Keep the recovery (BCB) cookie armed so every reset lands in TWRP; `tools/boot-daily.sh` does it.
* Every boot image carries `op2_deadline`: the software deadline is the way out of a hang.
* Do not raise CPU voltages beyond the stock values used by `op2_cpu_boost`; above 70 °C the CPU stays below 800 MHz.
* Keep each tested image (`tools/snapshot.sh`) so a regression can be walked back to the last good one.

---

## Repository layout

* [`xnu/xnu-8020.140.41/`](xnu/xnu-8020.140.41/) — the iOS 15 kernel. The OnePlus 2 drivers are in
  `iokit/Kernel/arm/OP2*.cpp` (framebuffer, surfaces, scaler, touch, buttons, CPU, GPU, key store...), the eMMC
  driver in `bsd/dev/op2_emmc.c`, the code-signing/sandbox stand-in in `bsd/kern/op2_amfi.c`, diagnostics in
  `osfmk/kern/op2_psnap.c`, `osfmk/kern/op2_prof.c`, `bsd/kern/op2_sectrace.c`.
* The iOS 12 kernel, the source many of these drivers came from, is not on this branch: it is on `main`, at
  [`xnu/xnu-4903.270.47/`](https://github.com/Maziek123/ios-xnu-combo/tree/main/xnu/xnu-4903.270.47).
* [`shim/`](shim/) — bare-metal boot shim between Qualcomm LK and XNU.
* [`tools/`](tools/) — build, boot, log, image and test tools (`build-ios15*.sh`, `mkadt.py`, `mkop2root15.py`,
  `op2hfsw.py`, `snapshot.sh`, `camgrab/`).
* [`userland/`](userland/) — OP2Metal (Metal driver shell; `build-ios15.sh`), op2audio (silent HAL device), and the
  iOS 12 userland from `main`.
* [`docs/`](docs/) — iOS 15 plans and status (`IOS15-*.md`) and the iOS 12 documentation.
* `kernel-backup/` — copies of sources before each change.
* Not in the repository: `logs/`, `backup/`, `reference/`, firmware, build output (`out/`, `xnu/.../BUILD/`, boot
  images, userdata images, snapshots).

---

## Credits and licences

* **Apple** — XNU (`xnu-8020.140.41`, `xnu-4903.270.47`), under the Apple Public Source License 2.0.
* **[oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel)** and **hakios-metal** (MIT) —
  the AIR (Metal) front end for Mesa, the libdrm stand-in and the GPU layer `userland/op2gpu` is adapted from
  (licence kept as `userland/op2gpu/LICENSE-hakios`).
* **[Mesa](https://mesa3d.org)** (MIT) — freedreno, ir3, NIR. Fetched and patched at build time, not vendored.
* **Linux / Qualcomm kernel sources** (GPL, read as references; register values are facts, code is our own):
  KGSL (A430 bring-up), MDSS (panel, tear check), qpnp-wled (backlight), msm8974-tsens (thermal), the Synaptics
  S3320 and FPC1020 drivers (touch, fingerprint key), i2c-qup, clock-gcc-8994.
* **[dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet)** — the method this port started from.
