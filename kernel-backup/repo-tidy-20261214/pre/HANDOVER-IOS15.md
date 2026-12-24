# Handover: iOS 15 on the OnePlus 2 (branch `ios15`), state 2026-12-05 evening

Everything a person or an agent needs to pick this up: what works, how a round works, every tool, the rules, the
measured results, what failed and why, and what is next. Short README: [../README.md](../README.md). Plans:
[IOS15-PLAN.md](IOS15-PLAN.md), [IOS15-MILESTONES.md](IOS15-MILESTONES.md), [IOS15-I9-PLAN.md](IOS15-I9-PLAN.md).
The older iOS 12 handover, [HANDOVER_KNOWLEDGE_BASE.md](HANDOVER_KNOWLEDGE_BASE.md), was written by an earlier agent
and has some wrong claims; section 11 here lists what from it still holds.

---

## 1. One-paragraph state

iOS 15.6 (`19G71`, iPhone 6s Plus root filesystem) runs on a OnePlus 2 through xnu-8020.140.41. It boots to Setup
Assistant's welcome screen in under 2 minutes on a freshly flashed userdata (2026-12-05), 2 A53 cores at 1536 MHz
with a 70 °C thermal cap, touch works, CoreAnimation draws in software at 1080×1920 at ~20–26 fps. The Adreno 430
kernel driver is ported and passes its self-tests (G0 fences, hang recovery, G1 blits). The first `metal=2` boot
loads OP2Metal and Mesa (`op2mtl`) in backboardd, but iOS 15's Metal framework crashes inside
`MTLPipelineDescriptions` on our device object: that is the current work item (section 8).

---

## 2. The phone and the hard rules

* OnePlus 2 `ONE A2003`, MSM8994; JDI JD35695 command-mode panel 1080×1920; Synaptics S3320 touch; FPC1150 chin key;
  QCA6174 Wi-Fi/BT (not ported to iOS 15); eMMC with a 59 GB userdata partition (the iOS volume is the first 12.9 GB).
* Commands below use `SERIAL=<serial>`: your phone's adb/fastboot serial (`adb devices`). Never commit a real one.
* **Rules (the user's, all still in force):**
  * Test boots are RAM boots only: `fastboot boot` through `tools/boot-daily.sh`. Flashing userdata is a separate,
    deliberate decision by the user (done once, 2026-12-05). Never erase or format.
  * The recovery cookie (BCB) armed before every boot (boot-daily.sh does it) so every reset lands in TWRP.
    Exception allowed: RAM-booting a TWRP image for the OnePlus 2 (`fastboot boot <twrp>.img`) to get back to TWRP
    and re-arm the cookie.
  * Every image has `op2_deadline` (default 300 s; 30 min for long runs when asked). The hardware watchdog strands
    the phone; the software deadline is the way out.
  * No CPU voltage beyond the stock values in `op2_cpu_boost` (APC0 1.145 V TURBO). Above 70 °C the CPU must stay
    below 800 MHz (the thermal thread does it).
  * Back up a kernel file before editing it (`kernel-backup/<change>/pre/`). Keep driver behaviour and hardware
    values as on iOS 12 unless there is a reason; new hardware writes need the user's OK.
  * Kernel-only fixes are preferred; userdata writes are small and in place (`tools/op2hfsw.py`, `tools/op2hfs.py`),
    never bulk rewrites (eMMC wear).
  * Commit only when the user says so, in groups with descriptive messages; push only on "push". Check for private
    data (serials, emails, Wi-Fi names, MACs, home paths) before pushing.
  * Never type passwords or tokens. The camera records video only: no microphone, no audio.
  * Snapshot every tested boot image (`tools/snapshot.sh`) so a regression can be walked back.

---

## 3. A test round

```bash
bash tools/build-ios15.sh MSM8994                       # kernel (check rc and logs/build-ios15-msm8994.log)
set -o pipefail
KFLAGS="-v debug=0x8 serial=3 startup_debug=1" CPUS=2 DEADLINE=300 \
EXTRA="rd=emmcroot0 emmcroot=userdata emmcrw=1 rootrw=1 op2psnap1=180 op2psnap=60 op2dispsize=1 op2vsync_us=16667 op2noexec=callservicesd,corespeechd" \
  bash tools/build-ios15-i2.sh --no-xnu                 # boot image out/xnu-boot.img
bash tools/snapshot.sh <label> "what changed"           # out/snapshots/<time>-<label>/
SERIAL=<serial> bash tools/boot-daily.sh                # phone in TWRP: BCB cookie + fastboot boot
# wait for the deadline: the phone comes back to TWRP (adb devices shows "recovery")
SERIAL=<serial> bash tools/pull-log.sh                  # logs/daily-<time>.log
```

The baseline above is the best stable setup ("reverted-to-kprof"): full 1080p, copy path, double buffering,
kprintf spam off (KFLAGS), kernel profiler on.

Gotchas, all hit at least once:
* **Check the image build's exit code.** `build-ios15-i2.sh` refuses a cmdline of 250 bytes or more and leaves the
  old image in place; booting then tests the previous kernel. Verify the boot-args inside the image
  (`strings out/xnu-boot.img | grep -- "-v debug="`) and that the image is newer than the kernel.
* `pull-log.sh` defaults to an old serial: always pass `SERIAL=`.
* adb sometimes loses the phone (`adb devices` empty while the USB device is there): `adb kill-server; adb start-server`.
  If the Mac sees no USB device at all after a forced reset, replug the cable. **Do not reboot TWRP to fix it:
  that wipes the ramoops log** of the boot you wanted.
* The log is the ramoops console, ~260 KB: early-boot lines are gone by the end of a 5-minute run. Drivers that log
  at start-up need a replay (OP2GPU prints its start-up log again at 150 s: `OP2 GPU REPLAY:`). There are no
  kept-log record zones on iOS 15.
* `IOLog`/`printf` with interrupts disabled panics xnu-8020 ("Console I/O from interrupt-disabled context"); use
  `kprintf` there (secondary-CPU start, idle paths).
* A manual power-button reset sometimes loses the log too.

### Reading a log

| Line | Meaning |
|---|---|
| `OP2 FB TL min<n>: presents= kicks= panel_nz= te= homekey= touch=` | per minute: frames iOS handed over, panel updates (the real on-screen rate), how much of the screen is non-black (of 2000 samples), TE on, chin key level/changes, touch backboardd/events |
| `OP2 FB PERF: presents= avg= fps=` | present cost and rate |
| `OP2 CRASH: name[pid] sig … pc … lr … cache slide …` + `libc++abi/CoreFoundation message` | a userland crash with the library's own message |
| `OP2 THERM: max <t> C (peak), throttled?, cpu ~MHz` | thermal thread, once a minute |
| `OP2 GOV:` | governor: share of the minute at 1536 MHz |
| `OP2 PROF:` | kernel profiler: samples, kernel time per task, the 16 hottest kernel PCs (unslid; `atos -o BUILD/.../mach.development.msm8994 -arch arm64 <pc>`) |
| `OP2 PSNAP P …` / thread lines | process snapshot at 180 s and every 60 s: CPU since the last snapshot (`d`), thread states and wait hints |
| `OP2 CPU STATUS: cpuN online=` | SMP state at the deadline |
| `OP2 GPU REPLAY:` | the GPU driver's start-up log (power, TZ, ucode, G0/G1) |
| `OP2 GPU user: M/C backboardd:` | OP2Metal's own messages (M) and its crash reports (C) |
| `OP2 AUDIO:` | the mediaserverd 'aiav' rewrite firing |
| `OP2 Sandbox: container path for …` | widget containers answered |
| `OP2 Buttons:` / `OP2 FB: display sleep …` | Home service and the display-sleep answer |

---

## 4. Tools

| Tool | What it does |
|---|---|
| `tools/build-ios15.sh MSM8994` | builds xnu-8020 (needs Xcode 13.4.1 and its iPhoneOS 15.5 SDK; the path is set in the build scripts / `tools/env.sh`) |
| `tools/build-ios15-i2.sh --no-xnu` | boot image; env `CPUS=`, `DEADLINE=`, `EXTRA=`, `KFLAGS=` |
| `tools/boot-daily.sh` / `tools/pull-log.sh` | boot from TWRP / save the log (pass `SERIAL=`) |
| `tools/snapshot.sh <label> "text"` | saves boot image, kernel, cmdline, NOTE.txt, source.patch, new-files.tar.gz to `out/snapshots/` (gitignored, ~30 MB each) |
| `tools/mkop2root15.py` (sudo) | builds `out/ios15-userdata.dmg` from Apple's iOS 15.6 IPSW for the iPhone 6s Plus (`iPhone_5.5_15.6_19G71_Restore.ipsw`; give its path as the first argument) (owners, tweaks, silent audio, Accessibility prefs, GPU slots) |
| `tools/op2hfsw.py` | adds folders/files to the phone's HFSX volume in place (journal replay as xnu, catalog insert with splits, bitmap, both volume headers, block backups, `undo`); `--image` for copies, `--adb` for the phone, `--dry-run`. Tested on image copies only so far |
| `tools/op2hfs.py` | reads/overwrites same-size files in place; **its catalog block is hard-coded for the iOS 12 volume (23601)**. For the iOS 15 volume set `CAT_START` to the catalog fork's first block from the volume header (`op2hfsw.py info` prints the volume; the header is at byte 1024: catalog fork at +0x110, first extent at +0x120), or teach it to read the header as op2hfsw does. Its per-block writes are slow: for a contiguous file write the extent with one `dd` (section 8) |
| `tools/mkadt.py` | the device tree (includes `mac-address-wifi0/bluetooth0` in /chosen, which iOS 15's migration needs) |
| `tools/mesa-ios15.sh` | Mesa 25.0.7 + hakios's AIR front end + our patches for iOS 15 → `out/mesa-ios15/out/op2mtl.dylib` (needs `reference/hakios-xnu-kernel` and `tools/mesa-host.sh`'s venv) |
| `userland/OP2Metal/build-ios15.sh` | OP2Metal.bundle for iOS 15 → `out/op2metal-ios15/` |
| `tools/camgrab/grab.sh` | the phone's screen through an iPhone camera app on the Mac (below) |
| `tools/dsc15/` | iOS 15 shared-cache readers: address → image/function, disassembly ([tools/dsc15/README.md](../tools/dsc15/README.md)) |

### Camera (camgrab)

* An iPhone camera app shown to the Mac as a webcam: **Iriun Webcam** (1080p) works best, Camo is the fallback
  (720p in its free tier). Use whichever lens frames the screen without distortion in your setup. Iriun's exposure
  only ever rises (a bright screen ends up saturated): reset it on the iPhone.
* `bash tools/camgrab/grab.sh list` lists cameras; `grab.sh <dir> <count> <every_ms> "Iriun Camera"` saves frames;
  `grab.sh record logs/cam/run.mov <seconds>` records **video only** (AVAssetWriter, H.264, no audio input), ~15 fps.
* `tools/camgrab/movframes <mov> <outdir> <every_nth> <max_width>` cuts a recording into frames named by time
  (`fNNNNNN.jpg` = milliseconds); `tools/camgrab/bands` finds the frames that change. Frames are landscape: rotate
  with `sips -r 270`.
* Match video time to kernel time from the boot command's time and the return to TWRP (≈ video t − 6 s).
* Recordings and frames stay under `logs/` (gitignored). Check any frame for reflections before publishing it.
* A 15 fps camera cannot show millisecond tearing reliably; for that ask for a slow-motion clip.

---

## 5. What is in the kernel (all on `ios15`)

| Area | Where | State |
|---|---|---|
| Display | `iokit/Kernel/arm/OP2Framebuffer.cpp`, `OP2Surface.cpp/.h`, `OP2Scaler.cpp` | iOS 15 swap record (792 bytes, id at 0x50), vsync with interval, `op2dispsize=1` (1080×1920), SwapCancel/SwapWait, copy path + double buffering, TE tear check, WLED backlight (`op2bl`), display-sleep answered with a Home press (`op2nosleep`), per-minute TL line |
| Input | `OP2I2C.cpp`, `OP2Digitizer.cpp`, `OP2Buttons.cpp` | touch works; Home service (published from 150 s; earlier presses held); virtual Home strip; chin key polled but its line stays latched |
| CPU | `OP2Framebuffer.cpp` (thermal, boost, governor), `bsd/dev/op2_rpm.c`, `osfmk/arm64/start.s`, `osfmk/arm/arm_init.c`, `pexpert/arm/pe_identify_machine.c`, `OP2CPU.cpp` | 2 cores (`cpus=2`), 1536 MHz busy / 768 idle, thermal cap 70 °C, cutoff 90 °C |
| Storage | `bsd/dev/op2_emmc.c`, `bsd/op2_hfs/` | journaled HFS+, Apple owners kept; writes are single-block PIO (a profiler hot spot) |
| iOS compatibility | `bsd/kern/op2_amfi.c` (sandbox call 4), `osfmk/kern/work_interval.c`, `osfmk/ipc/ipc_kmsg.c` | widget containers, CA_CLIENT work interval soft-fail, mediaserverd 'aiav' rewrite |
| GPU | `iokit/Kernel/arm/OP2GPU.cpp`, `op2_a430_fw.h` | G0 + G1 pass; `metal>=1` publishes the accelerator naming OP2Metal |
| Diagnostics | `osfmk/kern/op2_psnap.c`, `op2_prof.c`, `bsd/kern/op2_sectrace.c`, `iokit/Kernel/IOUserClient.cpp` (`op2iolog`), `bsd/kern/kern_exec.c` (`op2noexec`) | see section 3 |

Userdata (flashed 2026-12-05 from `tools/mkop2root15.py`): Accessibility prefs (AssistiveTouch off, Reduce
Transparency on), `OP2NullAudio.driver`, VirtualAudio parked in `HAL.op2-off`, GPU slots:
`/System/Library/Extensions/OP2Metal.bundle/OP2Metal` (2 MiB) and `/usr/local/lib/op2mtl.dylib` (24 MiB), each one
contiguous extent; resolve where they are with op2hfs/op2hfsw on your volume. The volume is journaled and usually
holds unreplayed transactions after a deadline reset (op2hfsw replays them first; plain data overwrites are safe).

---

## 6. Results tables (one per day, 2026-12-05 to 2026-12-13)

The GPU speed boots of 2026-12-13 from 13:59 on are written up in docs/ARCTURUS-PORT.md, not here: cache cleaning removed
(boot-arg `gpu_wc=6`), direct scan-out, kicks timed to TE, the backboardd profiles (decoded with `tools/prof/`) and the
userland CPU fixes; SystemCheck's Effects test went from ~22 to 44-50 fps.

One row per boot. Times are when the boot started; each row was read from that boot's console log (the USB log when it
is complete, else the TWRP copy). "What changed" is the image's snapshot note in out/snapshots; "same image again" is
a repeat boot of the row above. Frames are the TL line's `presents` counter at minutes 2, 3 and 4 (it counts up through
the boot); "–" = that minute was not reached or not in the log. Best fps is the highest FB PERF window of 40+ frames.
Crash columns count OP2 CRASH lines (widgets: any process with "Widget" in its name). CPU: cores and clock (1536 MHz
= the boost step, on by default until 2026-12-09 16:50; 768 MHz = boost off).

### 5 December (43 boots)

| Boot | What changed | CPU | Frames min 2 / 3 / 4 | Best fps | mediaserverd | Widgets | SpringBoard | Peak °C |
|---|---|---|---|---|---|---|---|---|
| 09:54 | touch ported | 1 core, 768 MHz | 4 / 12 / 227 | 3.6 | 2 | 4 | 0 | – |
| 10:27 | + AssistiveTouch on | 1 core, 768 MHz | 3 / 35 / 61 | 0.4 | 3 | 13 | 1 | – |
| 10:43 | + boost (worst) | 1 core, 1536 MHz | 9 / 15 / 15 | 0 | 7 | 23 | 0 | 44 |
| 10:54 | AssistiveTouch off | 1 core, 1536 MHz | 106 / 584 / 1046 | 8.0 | 1 | 0 | 0 | 45 |
| 11:18 | 2 cores, 60 Hz | 2 cores, 1536 MHz | 3 / 5 / 1330 | 22 | 4 | 31 | 0 | 55 |
| 11:32 | + widget fix | 2 cores | 3 / 5 / 175 | 2.8 | 17 | 1 | 1 | 55 |
| 11:38 | + work-interval fix | 2 cores | 3 / 935 / 1466 | 15.5 | 22 | 1 | 0 | 57 |
| 11:51 | + mediaserverd fix | 2 cores | 479 / 1786 / – | 21.8 | 0 | 0 | 0 | 56 |
| 12:04 | + Reduce Transparency | 2 cores | 279 / 279 / 279 (sleep froze it) | 4.6 | 0 | 2 | 0 | 56 |
| 12:12 | + held Home press | 2 cores | 172 / 1391 / 2029 | 20.3 | 0 | 2 | 0 | 57 |
| 14:59 | new userdata, migration | 2 cores | 0 / 2836 / – | 47* | 0 | 0 | 0 | 56 |
| 15:05 | new userdata, migration | 2 cores | 4237 / 7805 / – | 59.5* | 0 | 0 | 0 | 58 |
| 15:37 | migration done | 2 cores | 16 / 886 / 886 (froze after 2nd sleep press) | 14.5 | 0 | 2 | 0 | 60 |
| 15:42 | Power-button wake (BAD) | 2 cores | power-off/SOS screen, then passcode | – | – | – | – | – |
| 15:51 | direct scanout | 2 cores | 97 / 580 / 580 | 8.1 | 0 | 0 | 0 | 59 |
| 15:57 | kprintf spam off | 2 cores | 246 / 1731 / 2260 | 24.8 | 0 | 0 | 0 | – |
| 16:06 | + kernel profiler | 2 cores | 318 / 318 / 318 (sleep froze it) | – | – | – | – | – |
| 16:14 | 750×1334, slow enlarge | 2 cores | 288 / 927 / 927 | 10.7 | 0 | 0 | 0 | – |
| 16:20 | 750×1334, faster enlarge | 2 cores | 265 / 1547 / 2303 | 21.4 | 0 | 0 | 0 | – |
| 16:29 | + triple buffering (BAD) | 2 cores | 424 / 1723 / 2378 (tearing, image shifted) | 21.6 | 0 | – | 0 | – |
| 17:22 | + GPU kernel driver | 2 cores | 305 / 1887 / – | 26.4 | 0 | 0 | 0 | 57 |
| 17:29 | + GPU start-up log replay | 2 cores | 308 / 995 / – | 11.5 (sleep cycle in min 2–3) | 0 | 0 | 0 | 59 |
| 17:50 | **metal=2** (first GPU userland boot) | 2 cores | 0 / 0 / 0 (backboardd crashes ×28 in Metal) | 0 | – | – | – | – |
| 20:06 | metal=2, pipeline library answered with nil | 2 cores, 1536 MHz | 0 / 0 / 0 | – | 12 | 0 | 0 | 61 |
| 20:20 | metal=2 + no pipeline library | 2 cores | 3 / 6 / 13 (GPU; 28/100 pipelines) | – | – | – | 0 crashes | 61 |
| 20:56 | + op2mtl: unused attributes skipped, XR/BGR5A1 formats | 2 cores | 3 / 6 / 6 (GPU; 43/43 pipelines) | – | – | – | 0 crashes | 60 |
| 21:05 | same, 600 s | 2 cores | 3 / 5 / 5, then **kernel panic at 295 s: iOS system sleep** (IOCPU.cpp:270) | – | – | – | 0 crashes | 62 |
| 21:19 | + system sleep refused (kernel), 600 s | 2 cores | 5 / 5 / 5 … 5 at min 9 (backboardd idle) | – | – | – | 0 crashes | 64 |
| 21:30 | + OP2Metal inherited-method trace | 2 cores | 3 / 6 / 12 (one thread at full CPU) | – | – | – | 0 crashes | 63 |
| 21:36 | + periodic stack samples | 2 cores | 3 / 6 / 13 (t6 = Mesa shader compiler until ~210 s; 327 commits at 250 s) | – | – | – | 0 crashes | 64 |
| 21:48 | same, 600 s | 2 cores | 3 / 5 / 12, **min 5: 1743, min 6: 2256** (GPU ~29 fps, 16 draws/frame, 0.3 ms GPU), then no new frames; screen kept the Apple logo + bar (presented surfaces read as empty) | ~29 (GPU) | – | – | 0 crashes | 65 |
| 21:52 | metal=2, empty-frame check fixed (cache invalidate) | 2 cores, 1536 MHz | 3 / 4 / 6 | 56.6* | 0 | 0 | 0 | 65 |
| 22:05 | metal=2, copyFromTexture on the GPU | 2 cores, 1536 MHz | 3 / 4 / 13 | – | 0 | 0 | 0 | 67 |
| 22:19 | metal=2, dense empty-frame check | 2 cores, 1536 MHz | 3 / 4 / 7 | – | 0 | 0 | 0 | 68 |
| 22:31 | same image again | 2 cores, 1536 MHz | 3 / 5 / 12 | – | 0 | 0 | 0 | 69 |
| 22:41 | same image again | 2 cores, 1536 MHz | 3 / 4 / 15 | 60.8* | 0 | 0 | 0 | 68 |
| 22:53 | same image again | 2 cores, 1536 MHz | 3 / 4 / 10 | – | 0 | 0 | 0 | 69 |
| 23:04 | same image again | 2 cores, 1536 MHz | 3 / 4 / 11 | 56.0* | 0 | 0 | 0 | 68 |
| 23:14 | metal=2, every buffer cleaned at submit | 2 cores, 1536 MHz | 3 / 4 / 10 | 22.1 | 0 | 0 | 0 | 67 |
| 23:26 | metal=2, 4-pixel readback after 24 passes | 2 cores, 1536 MHz | 3 / 4 / 11 | 55.7* | 0 | 0 | 0 | 66 |
| 23:32 | metal=2 + whole-frame draw trace | 2 cores, 1536 MHz | 3 / 4 / 8 | – | 0 | 0 | 0 | 68 |
| 23:39 | same image again | 2 cores, 1536 MHz | 3 / 4 / 8 | – | 0 | 0 | 0 | 67 |
| 23:48 | metal=2, function constants by name | 2 cores, 1536 MHz | – / 7 / 12 | 54.2* | 0 | 0 | 0 | 67 |

\* the boot progress screen (simple to draw), not the welcome screen. From 20:20 on the frame columns are the TL line's
`presents` counter as logged (it counts up through the boot: 2256 at min 6 = ~1730 frames in min 5). Frames are `presents`; the panel's own update
rate (kicks) on the welcome screen is ~19–22/s.
Rows from 20:06 (missing before) and from 21:52 on were added on 2026-12-13 from the logs, in the same way.

### 6 December (4 boots)

| Boot | What changed | CPU | Frames min 2 / 3 / 4 | Best fps | mediaserverd | Widgets | SpringBoard | Peak °C |
|---|---|---|---|---|---|---|---|---|
| 15:28 | metal=2 test, 180 s (image not recorded) | 2 cores, 1536 MHz | 3 / – / – | – | 0 | 0 | 0 | 56 |
| 21:03 | metal=2, display pass texture logging | 2 cores, 1536 MHz | 1098 / 1893 / – | 25.3 | 0 | 0 | 0 | 58 |
| 21:20 | same image again | 2 cores, 1536 MHz | 181 / 1716 / 2218 | 31.9 | 0 | 0 | 0 | 59 |
| 21:59 | same image again | 2 cores, 1536 MHz | 353 / 353 / 353 | 24.0 | 0 | 0 | 0 | 57 |

### 7 December (13 boots)

| Boot | What changed | CPU | Frames min 2 / 3 / 4 | Best fps | mediaserverd | Widgets | SpringBoard | Peak °C |
|---|---|---|---|---|---|---|---|---|
| 18:01 | 2 h image: did not start (8 KB log) |  | – | – | – | – | – | – |
| 18:05 | 2 h image: did not start (8 KB log) |  | – | – | – | – | – | – |
| 19:53 | same image again | 2 cores, 1536 MHz | 263 / 1050 / – | 23.3 | 0 | 0 | 2 | 56 |
| 21:22 | metal=3 redo, rebuilt kernel | 2 cores, 1536 MHz | 3 / 4 / 12 | – | 0 | 0 | 0 | 63 |
| 21:36 | metal=3 without framebuffer fetch | 2 cores, 1536 MHz | 3 / 4 / – | – | 0 | 0 | 0 | 63 |
| 21:43 | metal=3, all fragments magenta (test) | 2 cores, 1536 MHz | 3 / 4 / – | – | 0 | 0 | 0 | 64 |
| 21:49 | magenta + full viewport (test) | 2 cores, 1536 MHz | 3 / 4 / – | – | 0 | 0 | 0 | 64 |
| 21:56 | magenta + attachment log (test) | 2 cores, 1536 MHz | 3 / 4 / – | – | 0 | 0 | 0 | 64 |
| 22:05 | magenta + position from attribute 0 (test) | 2 cores, 1536 MHz | 3 / 4 / – | – | 0 | 0 | 0 | 64 |
| 22:12 | magenta + position by name (test) | 2 cores, 1536 MHz | 3 / 4 / – | – | 0 | 0 | 0 | 64 |
| 22:18 | magenta + position from vertex id (test) | 2 cores, 1536 MHz | 3 / 4 / – | – | 0 | 0 | 0 | 65 |
| 22:37 | metal=3, scratch -> registers (draws land) | 2 cores, 1536 MHz | 3 / 4 / – | – | 0 | 0 | 0 | 62 |
| 22:53 | metal=3, + attachment 1/2 fetch | 2 cores, 1536 MHz | 4 / 7 / 7 | – | 0 | 0 | 0 | 64 |

### 8 December (45 boots)

| Boot | What changed | CPU | Frames min 2 / 3 / 4 | Best fps | mediaserverd | Widgets | SpringBoard | Peak °C |
|---|---|---|---|---|---|---|---|---|
| 08:41 | metal=3, AIR global initialisers | 2 cores, 1536 MHz | 4 / 7 / 7 | – | 0 | 0 | 0 | 58 |
| 09:28 | metal=3, faster shader lowering | 2 cores, 1536 MHz | 4 / 12 / – | 26.0 | 0 | 0 | 0 | 56 |
| 09:40 | same image again | 2 cores, 1536 MHz | 17 / 1723 / – | 32.1 | 0 | 0 | 0 | 56 |
| 09:57 | logd heat fix, Home key record, sw damage copy | 2 cores, 1536 MHz | 8 / 353 / – | 30.5 | 0 | 0 | 1 | 56 |
| 10:04 | + work-interval privilege | 2 cores, 1536 MHz | 15 / 679 / – | 23.0 | 0 | 2 | 0 | 57 |
| 10:13 | 3 cores | 3 cores, 1536 MHz | 8 / 1081 / – | 28.8 | 0 | 0 | 0 | 68 |
| 10:36 | Home service published when the UI draws | 3 cores, 1536 MHz | 8 / 1953 / – | 30.7 | 0 | 1 | 0 | 67 |
| 11:09 | capacitive keys as Home | 3 cores, 1536 MHz | 8 / 78 / – | 19.3 | 0 | 0 | 0 | 63 |
| 11:16 | capkeys + failure details | 3 cores, 1536 MHz | 8 / 1824 / – | 26.0 | 0 | 0 | 0 | 69 |
| 11:22 | ir3 disk shader cache | 3 cores, 1536 MHz | 4 / 1817 / – | 30.7 | 0 | 0 | 0 | 70 |
| 11:31 | cache stores lowered NIR | 3 cores, 1536 MHz | 51 / 173 / – | 11.0 | 0 | 0 | 0 | 68 |
| 11:37 | same image again | 3 cores, 1536 MHz | 8 / 616 / – | 22.4 | 0 | 0 | 0 | 70 |
| 11:55 | direct scan-out + transfer probe | 3 cores, 1536 MHz | 12 / 1298 / – | 29.4 | 0 | 0 | 0 | 69 |
| 12:02 | no early display-sleep Home press | 3 cores, 1536 MHz | 8 / 1109 / – | 30.4 | 0 | 1 | 0 | 71 |
| 12:13 | colour probe (grey Hello) | 3 cores, 1536 MHz | 217 / 217 / – | 14.5 | 0 | 1 | 0 | 68 |
| 12:29 | same image again | 3 cores, 1536 MHz | 88 / 88 / – | – | 0 | 0 | 0 | 69 |
| 12:37 | same image again | 3 cores, 1536 MHz | 365 / 983 / – | 27.0 | 0 | 0 | 0 | 70 |
| 12:46 | same image again | 3 cores, 1536 MHz | 6 / 6 / – | 25.4 | 0 | 0 | 0 | 71 |
| 12:54 | same image again | 3 cores, 1536 MHz | 33 / 33 / – | 17.7 | 0 | 1 | 0 | 71 |
| 13:07 | same image again | 3 cores, 1536 MHz | 104 / 104 / – | – | 0 | 0 | 0 | 71 |
| 13:15 | keep-awake taps, Reduce Transparency off | 3 cores, 1536 MHz | 183 / 183 / – | 22.7 | 0 | 1 | 0 | 71 |
| 13:25 | metal=0 reference (CPU drawing) | 3 cores, 1536 MHz | 32 / 199 / – | 21.3 | 0 | 0 | 0 | 70 |
| 14:51 | iPhone 6s Plus product node | 3 cores, 1536 MHz | 3 / 3 / – | – | 0 | 0 | 11 | 69 |
| 15:02 | product node without GPU family | 3 cores, 1536 MHz | 3 / 3 / – | – | 0 | 0 | 10 | 70 |
| 15:10 | product node: UI quality only | 3 cores, 1536 MHz | 8 / 615 / – | 23.1 | 0 | 0 | 0 | 71 |
| 15:18 | UI quality + GPU family | 3 cores, 1536 MHz | 328 / 328 / – | 25.4 | 0 | 0 | 0 | 71 |
| 15:40 | H.264+HEVC decoder inserted | 3 cores, 1536 MHz | 82 / 82 / – | – | 0 | 0 | 0 | 71 |
| 15:48 | same image again | 3 cores, 1536 MHz | 278 / 278 / – | 24.0 | 0 | 0 | 0 | 71 |
| 15:58 | decoder lines in the kept log | 3 cores, 1536 MHz | 102 / 774 / – | 25.8 | 0 | 0 | 0 | 71 |
| 16:06 | same image again | 3 cores, 1536 MHz | 6 / 155 / – | 19.7 | 0 | 2 | 0 | 71 |
| 16:28 | same image again | 3 cores, 1536 MHz | 3 / 3 / – | – | 0 | 6 | 0 | 71 |
| 16:38 | wallpaper decode probe | 3 cores, 1536 MHz | 3 / 3 / 8 | – | 0 | 5 | 0 | 72 |
| 16:55 | HEIC self-test in SpringBoard | 3 cores, 1536 MHz | 3 / 3 / – | – | 0 | 3 | 0 | 71 |
| 17:14 | mediaserverd exit logging | 3 cores, 1536 MHz | 6 / 6 / – | – | 0 | 4 | 0 | 71 |
| 17:24 | VideoToolbox call trace | 3 cores, 1536 MHz | 11 / 11 / – | – | 0 | 3 | 0 | 72 |
| 17:33 | VideoToolbox trace, 600 s | 3 cores, 1536 MHz | – / – / – | 22.3 | 0 | 0 | 0 | 72 |
| 17:48 | HEIC tile decoder | 3 cores, 1536 MHz | 4 / 7 / 7 | – | 0 | 7 | 0 | 73 |
| 18:11 | self-test only on request, USB console | 3 cores, 1536 MHz | 7 / 7 / 7 | – | 0 | 3 | 0 | 72 |
| 19:40 | same image again | 3 cores, 1536 MHz | 7 / 7 / 7 | – | 0 | 3 | 0 | 72 |
| 19:51 | same image again | 3 cores, 1536 MHz | 90 / 93 / 787 | 30.6 | 0 | 1 | 0 | 72 |
| 20:21 | same image again | 3 cores, 1536 MHz | 3 / 3 / 350 | 27.3 | 0 | 4 | 0 | 72 |
| 20:35 | background daemons refused (@bg) | 3 cores, 1536 MHz | 431 / 885 / 2315 | 24.5 | 0 | 0 | 0 | 73 |
| 20:52 | @bg list split | 3 cores, 1536 MHz | 202 / 202 / 1580 | 21.8 | 0 | 0 | 0 | 72 |
| 21:49 | same image again | 3 cores, 1536 MHz | 8 / 149 / 567 | 29.6 | 0 | 0 | 0 | 73 |
| 22:36 | same image again | 3 cores, 1536 MHz | 8 / 253 / – | 10.0 | 0 | 0 | 0 | 72 |

### 9 December (26 boots)

| Boot | What changed | CPU | Frames min 2 / 3 / 4 | Best fps | mediaserverd | Widgets | SpringBoard | Peak °C |
|---|---|---|---|---|---|---|---|---|
| 04:15 | same image again | 3 cores, 1536 MHz | 8 / 8 / 8 | – | 0 | 0 | 0 | 69 |
| 04:23 | Metal compute, blits, views (System Check) | 3 cores, 1536 MHz | 11 / – / – | – | 0 | 0 | 0 | 70 |
| 04:27 | same image again | 3 cores, 1536 MHz | – / 11 / 45 | – | 0 | 0 | 0 | 71 |
| 04:32 | same image again | 3 cores, 1536 MHz | 10 / 147 / 1529 | 29.7 | 0 | 0 | 0 | 71 |
| 04:45 | same image again | 3 cores, 1536 MHz | 8 / 88 / 190 | 9.5 | 0 | 0 | 0 | 71 |
| 05:06 | same image again | 3 cores, 1536 MHz | 6 / 62 / 138 | 28.9 | 0 | 0 | 0 | 71 |
| 05:22 | same image again | 3 cores, 1536 MHz | 10 / 29 / 280 | – | 0 | 0 | 0 | 71 |
| 05:35 | 4 cores | 4 cores, 1536 MHz | 8 / 145 / 489 | 19.7 | 0 | 0 | 0 | 76 |
| 05:46 | boost off | 3 cores, 768 MHz | 8 / 8 / 8 | – | 0 | 0 | 0 | 54 |
| 05:53 | same image again | 3 cores, 768 MHz | – / – / 439 | 23.6 | 0 | 0 | 0 | 54 |
| 16:50 | direct scan-out with the GPU, 4 cores, boost off | 4 cores, 768 MHz | 12 / 362 / 1260 | 29.1 | 0 | 0 | 0 | 51 |
| 17:05 | kicks timed to TE | 4 cores, 768 MHz | 9 / 95 / 1931 | 30.2 | 0 | 4 | 0 | 53 |
| 17:12 | kick timing fixed | 4 cores, 768 MHz | 9 / 9 / 9 | 24.8 | 0 | 0 | 0 | 56 |
| 17:24 | GPU load statistics | 4 cores, 768 MHz | 10 / 10 / 238 | 17.3 | 0 | 0 | 0 | 56 |
| 17:35 | backboardd profiler | 4 cores, 768 MHz | 10 / 312 / 573 | 10.7 | 0 | 1 | 0 | 56 |
| 18:13 | backboardd profiler v2 | 4 cores, 768 MHz | 12 / 809 / 835 | 31.6 | 0 | 0 | 0 | 55 |
| 18:22 | dirty clean attempt (hung) | 4 cores, 768 MHz | 0 / 0 / 3 | – | 0 | 0 | 0 | 56 |
| 18:29 | write-combined GPU memory | 4 cores, 768 MHz | 0 / 0 / 0 | – | 0 | 0 | 0 | 58 |
| 18:42 | dirty-page GPU clean | 4 cores, 768 MHz | 9 / – / – | – | 0 | 0 | 0 | 58 |
| 20:32 | IOSurface port fix + 5 calls | 4 cores, 768 MHz | 9 / 437 / 639 | 55.8* | 0 | 0 | 0 | 56 |
| 20:41 | detach mode refused | 4 cores, 768 MHz | 9 / 280 / 3404 | 55.0* | 0 | 0 | 0 | 58 |
| 20:53 | port fix only | 4 cores, 768 MHz | 8 / 70 / 398 | 30.7 | 0 | 0 | 0 | 58 |
| 20:58 | dirty clean + FF_WIRED | 4 cores, 768 MHz | 10 / 195 / 779 | 10.1 | 0 | 0 | 0 | 59 |
| 21:05 | backboardd profiler v2 again (no touch) | 4 cores, 768 MHz | 6 / 6 / 6 | – | 0 | 0 | 0 | 60 |
| 21:14 | dirty-page GPU clean again | 4 cores, 768 MHz | 11 / 69 / 320 | 11.0 | 0 | 0 | 0 | 59 |
| 21:22 | dirty-page GPU clean + Reduce Transparency | 4 cores, 768 MHz | 7 / 246 / 759 | 57.1* | 0 | 0 | 0 | 61 |

### 13 December (2 boots)

| Boot | What changed | CPU | Frames min 2 / 3 / 4 | Best fps | mediaserverd | Widgets | SpringBoard | Peak °C |
|---|---|---|---|---|---|---|---|---|
| 13:19 | 8 Dec kernel rebuilt, boost off | 3 cores, 768 MHz | 6 / 275 / – | 26.9 | 0 | 0 | 0 | 50 |
| 13:31 | same image again, 900 s | 3 cores, 768 MHz | 6 / 6 / 6 (Home service only at 307 s, first press after 150 s; then 32 frames in 10 min with 11 more touches: frozen or still) | – | 0 | 0 | 0 | 52 |

\* in the later tables: a high frame rate that does not mean speed: a still screen redrawn (5 December evening,
the boot progress screen), or one buffer drawn while shown (9 December 20:32 and 20:41), or the power-off screen (21:22).

---

## 7. What was learned (do not repeat)

* **The UI's frame rate is limited by software drawing:** one CoreAnimation render thread in backboardd uses a full
  A53 core (~40 ms per 1080×1920 frame), plus ~18–24 ms per present for the 8 MB copy into the write-combined panel
  buffer (memory write bandwidth ~480 MB/s). More cores do not help that thread. 60 fps needs the GPU.
* **Most of `kernel_task`'s CPU time is the idle loop** (samples land at `ml_set_interrupts_enabled`). Real kernel
  costs: eMMC single-block PIO writes, mostly from logd.
* **Direct scanout** (`op2fb_direct=1`) works but is slower (~8 fps): CoreAnimation waits for buffers the panel holds.
* **Lower resolution** (750×1334 or 540×960 upscaled, removed) did not help: the copy cost stays; CPU nearest-neighbour
  from uncached memory was 27 ms, with row buffers 17.5 ms.
* **Triple buffering + 16.8 ms kick spacing** (removed; `op2fb_triple` still in the source, off) tore and shifted the
  image: a TE-synced transfer can take up to ~30 ms, so a flip every refresh rewrites SRC0 mid-transfer. Proper 60 Hz
  needs "transfer done" from the MDP (ping-pong done interrupt status), not a fixed delay.
* **Power-button wake** (reverted): iOS took a synthetic Power press as a held button (power-off / Medical ID /
  Emergency SOS screen, then "Enter passcode").
* **The grey/white welcome screen** is caused by the synthetic Home press that answers iOS's display-sleep request
  (camera proof: with `op2nosleep=0` it never happens; the screen just freezes as on a phone whose display is off).
  Still open.
* **AssistiveTouch** cuts frames to a third and its blur draws as grey blocks in software: keep it off.
* **Widget extensions** need sandbox call 4 (container path) to answer for themselves; **SpringBoard** needs the
  CA_CLIENT work-interval soft-fail; **mediaserverd** has no VAD (VirtualAudio crashes without audio ports), so
  'aiav' listener requests are rewritten.
* **The chin key** (FPC1150, GPIO 90) reads high whatever the pull, also after a power cycle: its interrupt is
  latched and only the TrustZone side clears it over SPI.
* **SMP** needed main's AP entry (`start.s`), the banked GIC/timer per core (`op2_secondary_cpu_init`) and kprintf
  in the per-CPU paths.
* The Iriun camera's exposure only rises; the TWRP brightness setting does not survive the bootloader; the kernel
  WLED write is unverified (string 0 read 0).

---

## 8. Next steps, in order

1. **GPU userland on iOS 15 (current).** `metal=2`: backboardd loads
   OP2Metal, creates `OP2MetalDevice`, makes a command queue, then crashes 28 times. The faulting frame is in Apple's
   Metal: `allocate_shared<MTLPipelineDescriptions>(device)` (Metal+0x82d68), called by
   `MTLPipelineLibraryBuilder::newLibraryWithFile` (Metal+0x29ae8) from `CA::OGL::new_metal_context`
   (QuartzCore+0x1dcbf4). (OP2Metal+0xb3f0 in its report is its own crash handler.) iOS 15's Metal reads our device as
   an Apple `_MTLDevice` (C++ / ivar layout, pipeline-library support) that iOS 12's never did. Next: disassemble
   Metal+0x82d3c onwards (`tools/dsc15`) to see which field or selector it uses, then give OP2MetalDevice what it
   needs (or make it a real `_MTLDevice` subclass), rebuild (`userland/OP2Metal/build-ios15.sh`), write it into its
   slot (one `dd`, as below) and boot `metal=2` again.
   *Writing a slot fast:* resolve the file's extent (op2hfs with your volume's catalog start), check it is one extent of the
   expected size, pad the new file to whole 4 KiB blocks, `adb push`, `dd of=/dev/block/bootdevice/by-name/userdata
   bs=4096 seek=<start> conv=notrunc`, then read the blocks back and compare sha256. The file size stays the same, so
   no metadata changes.
   **Update 2026-12-05 20:20:** fixed. OP2Metal now answers `newPipelineLibraryWithFilePath:error:` with nil
   (QuartzCore then builds its pipelines itself). Result (`metal=2`, log daily-20261205-202017): no backboardd
   crash, "GPU rendering through op2mtl (FD430)", but only 28 of 100 pipelines build and 0–13 frames a minute
   reach the panel (not yet at the welcome screen). Failures, all in `userland/op2mtl/op2mtl.c`:
   * 54× `attribute N out of range`: the index is fine (< 16), so the AIR front end's `driver_location` is
     ≥ PIPE_MAX_ATTRIBS for some attributes of iOS 15's shaders (`downsample_blur_vert_lph`, `std_vert0_lph`;
     e.g. attributes 0 and 3 only). Check what the front end sets for iOS 15's AIR (newer metallib).
   * 18× colour formats 550, 551, 554 and 4× texture format 43 missing from `pixel_format()`: find what these
     iOS 15 MTLPixelFormat values are (Metal headers of the 15.5 SDK) and map them (XR formats → 8-bit BGRA
     storage is an acceptable first step).
   * Blit `copyFromTexture:…` and `generateMipmapsForTexture:` are unimplemented in OP2Metal.
   op2mtl.c is built into op2mtl.dylib by `tools/mesa-ios15.sh`; write it into its 24 MiB slot as above.
   **Update 2026-12-05 21:55 (later boots, table rows 20:56–21:48).** Those op2mtl failures are fixed (unused
   attributes have `driver_location == ~0u` and are now skipped; formats 43 and 550–555 mapped, XR → 8-bit BGRA): all
   43 pipelines build, no backboardd crash. Then:
   * **iOS system sleep** at ~295 s panicked the kernel (`IOCPU.cpp:270 cpu_number() == master_cpu`, sleep ran on
     CPU 1). Fixed in the kernel as on `main`: `IOPMrootDomain.cpp` refuses system sleep on MSM8994
     (`gSleepDisabledFlag = 1`; boot-arg `syssleep=1` restores it). 300 s boots never reached that point.
   * **Shader compiling takes ~4 minutes** (Mesa's ir3 compile queue, `create_initial_variants_async`, one thread at
     full CPU until ~210 s; found with OP2Metal's periodic stack samples, symbolized with `nm` on
     `out/mesa-ios15/build/src/gallium/drivers/freedreno/op2mtl.dylib`). After that the GPU renders at ~29 fps
     (1743 presents in min 5, 16 draws/frame, 0.3 ms GPU per commit). Next: Mesa's shader disk cache (off:
     `-Dshader-cache=disabled` in `tools/mesa-ios15.sh`, and our patch returns early in `ir3_disk_cache_init` on
     Apple because there is no build id; the dylib's LC_UUID can stand in).
   * **GPU frames were read as empty** and the screen kept the Apple logo and bar: `op2_fb_sample_nz_fast` (the
     per-present "anything drawn?" check in OP2Framebuffer.cpp) read the surface through the cached mapping before
     the copy's clean+invalidate, so it saw stale zeros and "preserved" the boot splash. Fixed: it cleans+invalidates
     each sampled line first when `metal>=2`. **First boot with this fix: 21:52, result pending at the time of
     writing.**
   * No inherited Apple command-buffer method is called (OP2Metal's inherited-method trace: only device capability
     queries), so nothing hidden in Apple's base classes holds frames back.
   * Frames stopped after min 6 in the 21:48 boot (counter flat at 2256): check after the fix above; it may be the
     display-sleep Home press or the empty-frame path.
   The code for all of this is in `todo/` (not yet committed, see `todo/README.md`).
2. **GPU core clock reads 0 MHz** (`measureCoreMHz`): the RBBM perf counter is probably not enabled; fix before
   quoting GPU performance.
3. **Display-sleep answer without the Home press side effect** (grey welcome screen, freeze after the 2nd press):
   keep iOS from requesting sleep, or find an input that only wakes.
4. **Panel timing for 60 Hz:** kick on the MDP's "transfer done" (ping-pong done) instead of a fixed 33.4 ms; then
   triple buffering becomes safe.
5. **eMMC multi-block writes** (CMD25, DMA) to take logd's cost out of the kernel.
6. 4 cores (`cpus=4`, untested on iOS 15), the chin key (needs the TrustZone side), Wi-Fi/Bluetooth/RTC from `main`.

---

## 9. Snapshots

`tools/snapshot.sh <label> "what changed"` saves the current boot image under `out/snapshots/<date-time>-<label>/`
(gitignored, ~30 MB each): `xnu-boot.img`, the kernel, `cmdline.txt`, `NOTE.txt` (what changed; append a `RESULT:`
line after the boot), `source.patch` and `new-files.tar.gz` (the exact source, tracked changes and untracked files).
Rename a folder with `-BAD` when that change made things worse. To go back to one: arm the BCB cookie in TWRP and
`fastboot boot <folder>/xnu-boot.img` (or copy it to `out/xnu-boot.img` and use boot-daily.sh); to rebuild one, apply
its `source.patch` to the commit named in `NOTE.txt` and unpack `new-files.tar.gz`.

The boots in section 6 map to these states: kprintf spam off (best stable software run), kernel profiler (the state
the source was reverted to after the low-resolution and triple-buffer experiments), GPU driver with log replay (G0/G1
pass), first `metal=2`. The bad ones were the Power-button wake and triple buffering.

---

## 10. Repository and branches

* `ios15` (this branch): pushed to GitHub, including OP2GPU's log replay, `tools/mesa-ios15.sh`, `tools/dsc15/` and
  this handover. The GPU and sleep work of the evening of 2026-12-05 is not committed yet: it is in `todo/` (changed
  files, a patch against the last commit and the kernel-backup copies).
* `main`: the iOS 12 port; README tidied 2026-12-05 (Wi-Fi in `docs/WIFI.md`, Bluetooth/RTC in
  `docs/BLUETOOTH-AND-RTC.md`).
* Not in git: `logs/` (logs, camera recordings and frames), `out/` build output, snapshots and userdata images,
  `reference/` (the hakios checkout, see the README's credits), Apple's IPSW and a TWRP image (get your own).
* `.gitignore` covers snapshots, userdata image copies, test images, camera binaries and `.DS_Store`.

---

## 11. What still holds from the iOS 12 knowledge base

[HANDOVER_KNOWLEDGE_BASE.md](HANDOVER_KNOWLEDGE_BASE.md) is the previous agent's iOS 12 handover. A note at its top
lists its wrong and outdated claims. These parts still apply to iOS 15:

* **Hardware** (its section 2.1): MSM8994 v2.1, 4× A53 (MPIDR 0x0–0x3) and 4× A57 (0x100–0x103; never started),
  Adreno 430, 4 GB LPDDR4, GICv2 (distributor 0xf9000000, CPU interface 0xf9002000), generic timer at 19.2 MHz,
  touch on I2C bus 4 (0xf9927000, address 0x20).
* **Memory map** (2.2): the reserved regions below 0x10200000 (TrustZone, modem, peripherals, QSEE) must never be
  touched. ramoops is at 0xac000000 (1 MB) and MMIO from 0xf8000000.
* **Device memory and `dc zva`** (2.3): `bzero` uses `dc zva`, which faults on Device-nGnRnE memory (ESR 0x96000061).
  Never back surfaces or general buffers with memory mapped as Device; use cached or write-combined DRAM.
* **Boot chain** (3): LK → `shim/` (watchdog off, unpacks the OP2XNU01 payload from the ramdisk, places XNU at
  0x10200000+, builds boot_args and the ADT) → XNU. The payload's command line is a 256-byte field
  (`shim/loader.c`), which is why `build-ios15-i2.sh` refuses 250 bytes or more.
* **Secondary cores** (4.2): MSM8994's TrustZone has no PSCI `CPU_ON`. Cores are started through SCM calls (boot
  address, then the ACC power-up sequence). On iOS 15 this is in `OP2CPU.cpp` and `osfmk/arm64/start.s`.
* **Partitions** (5.1): `boot` is never written, `recovery` is TWRP, `misc` holds the BCB cookie
  (`boot-recovery\0`, 14 bytes) and `userdata` is the iOS root. Use the `/dev/block/bootdevice/by-name/` paths;
  the `mmcblk0pNN` numbers and sizes there are as read at the time.
* **The Home/consumer button rule** (8.2): only backboardd may register the buttons' notification port. Otherwise a
  SpringBoard restart takes Home presses away.
* **Wallpaper `.cpbitmap` format** (9.1): pixels, then a 28-byte trailer ending in magic 0xdcb543a2. It was worked out
  for iOS 12's AppSupport and has not been checked on iOS 15.
* **Crash causes worth checking first on iOS 15** (10): a missing serial number in MobileGestalt (ADT
  `serial-number` and similar, from `tools/mkadt.py`); a nil audio routing context in ControlCenter's now-playing
  module; `IOGLESBundleName` missing from the registry (libGFXShared); a missing `MediaLibrary.sqlitedb`; jetsam
  limits on daemons.

Not to take from it: the SpringBoard and shared-cache binary patches, the 1242×2208 display path and downsampler,
`metal=0` as the goal, the iOS 12 build commands (`build-xnu.sh`, `mkop2root.py`, `run-phase8.py`) and its
"verified" figures.
