# Handover: iOS 15 on the OnePlus 2

State of 23 December 2026 (section 1 and the next steps; older sections keep their dates), branch `ios15`. For a person or an
agent who picks this up.

| Read | For |
|---|---|
| This file | State, rules, test rounds, tools, results of every boot, lessons, next steps |
| [CHECKLIST.md](CHECKLIST.md) | Works / to do at a glance (20 December 2026), with links to the details |
| [ARCTURUS-PORT.md](ARCTURUS-PORT.md) | Speed, graphics problems and their fixes, the boot settings, the driver builds |
| [SETUP.md](SETUP.md) | Building and installing from nothing |
| [SOUND-PLAN.md](SOUND-PLAN.md) | Sound: the phone's parts, the plan, the risks. Works through the speaker (quiet); ADSP start leaves a VDD_CX vote at corner 6 never lowered after `votes-done`, and one panel froze at ~3.5 min with sound and light on (cause unproven; see [CHECKLIST.md](CHECKLIST.md)) |

The branch `oldios15` holds this branch as it was before the clean-up of 14 December 2026.

---

## 1. State

iOS 15.6 (`19G71`, iPhone 6s Plus root filesystem) runs on xnu-8020.140.41. Lock screen after about 90 s.

| Area | State |
|---|---|
| Screen and GPU | 1080x1920 through OP2Metal and Mesa on the Adreno 430. Best average in the Effects test: 52 fps. SystemCheck's Metal tab: 85 pass, 8 fail (19 December). On 23 December: TE-locked vsync (`op2tevsync`), `op2holdmargin` (2.7 ms default), FB PERF direct/copy split logging, Metal subgroup NIR intrinsics / PVRTC / buffer offsets / `initWithAcceleratorPort` stub, `op2gles` EAGL bridge prototype, and SystemCheck updated to 1.8 (build 58, `c71696e`) |
| Speed | Each frame's GPU jobs go to the kernel merged (driver `merge2`); a job that must wait for the panel waits on the GPU (`op2hold=2`, `op2holdmargin` 2700 µs default). Home-page swipes 15-25 % late frames, App Library 48-61 % (CPU-bound): ARCTURUS-PORT.md, 19 and 23 December sections |
| Games | Flappy Bird at 47 to 58 fps. Played for several minutes on 14 December without a freeze in the log |
| Input | Touch, Power and Volume buttons, Home strip at the bottom centre, edge swipes (Control Center, Notification Center, back swipe; since 17 December), and remote control over USB |
| CPU | 3 of the 4 small cores at 768 MHz, 0.9 V (`op2apc=900`). Peaks of 50 to 60 °C; thermal curve 55–70 °C mux duty at TURBO V (23 December). One big core (A57) ran once on 19 December; parked, off by default (ARCTURUS-PORT.md, "The big cores") |
| Wallpapers | HEIC wallpapers open and can be set |
| Widgets | The Calendar widget draws since the 19:46 boot. Maps shows only its background |
| Wi-Fi | Works since 15 December, 20:55 boot (`wifi=12`): joins by itself about 3 minutes after the start, internet in apps |
| Sound | Since 16 December, 19:50 boot (image `sound2`): ringtones and key clicks go through our driver to the speaker amplifier, quiet, volume buttons work. Not yet confirmed by ear. No headphones, earpiece or microphones. `docs/SOUND-PLAN.md` |
| Clock | Starts at 04:01 on Friday 13 November 2026 until the internet sets it. After that it keeps real time across reboots: the PM8994 RTC counter runs while the phone is off and the saved offset (`/private/var/db/op2clock`) is restored on boot by `bsd/dev/op2_clock.c`. Works without syncing again |
| Missing | Bluetooth, mobile network, camera. The RTC chip itself is read only (`qcom,qpnp-rtc-write = <0>`); if its counter resets (battery out), the clock starts at the last saved time |

---

## 2. The phone and the hard rules

* OnePlus 2 `ONE A2003`, MSM8994; JDI JD35695 command-mode panel 1080×1920; Synaptics S3320 touch; FPC1150 chin key;
  QCA6174 Wi-Fi/BT (not ported to iOS 15); eMMC with a 59 GB userdata partition (the iOS volume was the first 12.9 GB, since 15 December 59.0 GB).
* Commands below use `SERIAL=<serial>`: your phone's adb/fastboot serial (`adb devices`). Never commit a real one.
* **Rules (the user's, all still in force):**
  * Test boots are RAM boots only: `fastboot boot` through `tools/boot-daily.sh`. Flashing userdata is a separate,
    deliberate decision by the user (done once, 2026-12-05). Never erase or format.
  * The recovery cookie (BCB) armed before every boot (boot-daily.sh does it) so every reset lands in TWRP.
    Exception allowed: RAM-booting a TWRP image for the OnePlus 2 (`fastboot boot <twrp>.img`) to get back to TWRP
    and re-arm the cookie.
  * Every image has `op2_deadline` (300 s by default, 480 s when a boot needs more). The hardware watchdog strands
    the phone; the software deadline is the way out.
  * No CPU voltage beyond the stock values in `op2_cpu_boost` (APC0 1.145 V TURBO). Above 70 °C the CPU must stay
    below 800 MHz (the thermal thread does it).
  * Back up a kernel file before editing it (`kernel-backup/<change>/pre/`). Keep driver behaviour and hardware
    values as on iOS 12 unless there is a reason; new hardware writes need the user's OK.
  * Kernel-only fixes are preferred; userdata writes are small and in place (`tools/op2hfsw.py`),
    never bulk rewrites (eMMC wear).
  * Commit only when the user says so, in groups with descriptive messages; push only on "push". Check for private
    data (serials, emails, Wi-Fi names, MACs, home paths) before pushing.
  * Never type passwords or tokens. The camera records video only: no microphone, no audio.
  * Snapshot every tested boot image (`tools/snapshot.sh`) so a regression can be walked back.

---

## 3. A test round

The phone is in TWRP. Boot settings are chosen with `setup.sh`:

```bash
./setup.sh --full-build --no-boot --yes --cpus 3 --deadline 480 --no-xfer --metal 3 --no-startup-debug \
  --psnap default --psnap1 default --extra "gpu_wc=6 op2remote=1 op2caport=1 wifi=12"
```

That is the setup in use on 19 December (244 bytes of command line: there is room for about 6 more). The phone's saved boot
settings (`tools/op2menu.py <serial> show`) add `op2adsp=0 gpu_khz=390000 op2tick60=1 op2apc=900 op2ssh=1 op2light=0`.
**Last images (19 December):** kernel `out/snapshots/20261219-173618-waits` (as `gpuhold`, plus a log of the render thread's
GPU waits), driver on the phone `out/deploy-20261219-merge2` (op2mtl `b0941a9c`; the one before merging:
`out/deploy-20261219-nonuniform`). Leave out `--full-build` when the kernel source did not change. Then:

```bash
bash tools/snapshot.sh <label> "what changed"
SERIAL=<serial> bash tools/boot-daily.sh
# after the time limit the phone is back in TWRP:
SERIAL=<serial> bash tools/pull-log.sh
```

**Watch and control it while it runs.** Start this on the Mac about 40 s after the boot command:

```bash
python3 tools/op2remote.py record logs/usb.log 620
```

From a second window: `python3 tools/op2remote.py send 'home; wait 4; shot'`.

- The screen is ready when the log says `late Home press (backboardd`, after about 93 s.
- Only one program can read the USB port. Stop the recorder before using `screen`.
- Lines with `REPLAY` are old start-up lines printed again.

**Replace a file on the phone** (phone in TWRP). Always replay first, and read back what was written:

```bash
python3 tools/op2hfsw.py --adb <serial> replay
python3 tools/op2hfsw.py --adb <serial> write /usr/local/lib/op2mtl.dylib 0 <file>
```

### Traps

- **One kernel change per boot.** When a boot gets worse, go back to the last good image first.
- **The command line must stay under 250 bytes.** The build refuses more and leaves the old image in place.
- **`cp -p` keeps old dates**, so `make` skips a file that was put back. `touch` it.
- **A new driver build starts with an empty shader cache** and is slow in its first boot. Judge speed on the second.
- **Do not reboot TWRP** before the log is saved: that wipes it. When adb loses the phone: `adb kill-server`, `adb start-server`.
- **The log in memory holds about 260 KB.** Early lines are gone after some minutes; the USB log has them.
- **`IOLog` and `printf` with interrupts off panic xnu-8020.** Use `kprintf` there.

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
| `setup.sh` | Choose boot settings, build the image, boot it. `--help` lists everything |
| `tools/boot-daily.sh`, `tools/pull-log.sh` | Boot from TWRP, save the log |
| `tools/snapshot.sh` | Keeps the tested image with its source changes |
| `tools/op2remote.py` | Log, taps, swipes, Home and screenshots over USB (boot setting `op2remote=1`) |
| `tools/op2watch.py` | Watches the live log and names problems |
| `tools/op2hfsw.py` | Reads and writes files on the phone's iOS volume, with backups and `undo` |
| `tools/build-ios15.sh`, `tools/build-ios15-i2.sh` | The kernel, the boot image. `setup.sh` calls both |
| `tools/mesa-ios15.sh` | `op2mtl.dylib`: Mesa with our patches from `tools/mesa-op2/` |
| `userland/OP2Metal/build-ios15.sh` | The Metal driver bundle |
| `userland/op2video/build.sh` | The video and HEIC decoder |
| `tools/mkop2root15.py` | Makes the iOS volume from Apple's IPSW |
| `tools/mkadt.py` | The device tree XNU gets |
| `tools/colorboxes.py` | Computes a wallpaper's colours on the Mac, see ARCTURUS-PORT.md |
| `tools/op2cap-pull.sh` | Fetches captured GPU frames |
| `tools/scaler-test.sh` | Tests the picture scaler on the Mac |
| `tools/op2applist.py`, `tools/op2hfsgrow.py` | Lists installed apps; makes the iOS volume larger (12.9 to 59.0 GB). Run on the phone 15 December 19:36 (`op2hfsw.py replay` first), `fsck_hfs` clean, booted since. To make it bigger again it needs changes: it refuses a volume whose bitmap does not end exactly with the volume |
| `tools/op2addapp.py` | Puts an app folder into `/Applications`, then run `op2applist.py`. First use 15 December: TrollStore 2.1.1 (official release, kept in git-ignored `out/trollstore` and packaged in `ipa/TrollStore.ipa`); it opens, installing an IPA is untested |
| `ipa/`, `LICENSE`, `out/systemcheck/` | Tested IPA bundle (`SystemCheck.ipa` 1.8 build 58 / `c71696e`, `FlappyBird.ipa` 4.5, `TrollStore.ipa` 2.1.1), per-app license texts in `ipa/licenses/`, Apple ToS notes in root `LICENSE`, and the iOS 15 SystemCheck build setup in `out/systemcheck/` |
| `tools/op2fsck.sh` | Checks the phone's iOS volume from TWRP on a copy (writes nothing to the phone). Reads the block ranges from the volume itself: a fixed list missed the catalog's new piece on 16 December and reported damage that was not there |
| `tools/op2netprefs.py` | Adds the missing Wi-Fi network service to iOS's `preferences.plist` |
| `tools/dsc15/` | Reads iOS 15's shared library cache ([README](../tools/dsc15/README.md)) |
| `tools/prof/` | Turns profiler lines into function names |
| `tools/camgrab/` | Films the screen with an iPhone, see below |

### Kept from iOS 12, not used by iOS 15 yet

They come in when Wi-Fi, networking or a shell are ported. None of them has been tried on iOS 15.

| Files | What they are |
|---|---|
| `userland/op2netd/`, `tools/op2netd-test/` | The service with the Wi-Fi page, and its test on the Mac |
| `tools/wifi-sim/`, `tools/gen-wifi-fw.py` | A simulated Wi-Fi chip and access point, and the firmware headers. They now point at the iOS 15 copy of the driver (`OP2Wifi.cpp`, `OP2Ath10k.cpp`, ported 2026-12-14, see [IOS15-WIFI.md](IOS15-WIFI.md)); `build-ios15.sh` runs `gen-wifi-fw.py` |
| `userland/op2shell/`, `tools/build-op2shell.sh`, `build-toybox.sh`, `build-dropbear.sh`, `usb-console-watch.sh` | Root shell over USB, and SSH (iOS 12). iOS 15: `userland/op2ssh`, `tools/build-op2ssh.sh`, end of `USB-CONSOLE-PLAN.md` |
| `userland/op2tools/` | Small programs to run on the phone: thread stacks, network tests, opening a link |
| `userland/op2gpu/`, `tools/deploy-probe.sh` | The GPU self-test program |

The scripts that built them into the iOS 12 kernel and volume (`build-xnu.sh`, `rootfs_shell.py`) are on `main` and `oldios15`.
Never run `rootfs-journal.sh` from there on this phone: it overwrites iOS 15.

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
| Display | `iokit/Kernel/arm/OP2Framebuffer.cpp`, `OP2Surface.cpp/.h`, `OP2Scaler.cpp` | iOS 15 swap record (792 bytes, id at 0x50), vsync with interval, `op2dispsize=1` (1080×1920), SwapCancel/SwapWait, copy path + double buffering, TE tear check, WLED backlight (`op2bl`: wrong registers, see section 7), brightness slider service `AppleARMBacklight` (`op2blios`, works), display-sleep answered with a Home press (`op2nosleep`), per-minute TL line |
| Input | `OP2I2C.cpp`, `OP2Digitizer.cpp`, `OP2Buttons.cpp` | touch works; Home service (published from 150 s; earlier presses held); virtual Home strip; touches that start within 48 px of an edge carry FromEdgeTip (0x800, `op2edge=<px>`, 0 = off); chin key polled but its line stays latched |
| Boot menu | `shim/menu.c` (drawing, choices, boot-args), `shim/menu_hw.c` (panel, keys), `shim/menu_font.h` (made by `tools/mkmenufont.m`), `shim/menu_test.c` (the same menu on the Mac) | **Works on the phone (16 December, 17:38 boot: 79 presses, none misread).** Start, original settings, 6 options, recovery; Volume moves, Power chooses; starts by itself after 10 s (`op2menu=N`, 0 = no menu; 5 s was too short to reach the keys), 60 s after a key, 300 s at most. Choices are saved and used at the next start (`shim/menu_save.c`, `tools/op2menu.py`; 17:50 and 18:00 boots) |
| Boot logo | `OP2Framebuffer.cpp`, `apple_logo.h`, `tools/mklogo.py`, `tools/logo/` | Both boot stages show the hackios logo (14 December), green and grey on black. With the progress bar the kernel draws it (RGB in `apple_logo.h`, centred on the screen at y=960, bar at y=1145); without the bar iOS draws it from ProgressUI.framework/apple-logo@3x~iphone.png, which is replaced on the phone. iOS centres that picture at y=905, so the PNG has 110 clear rows on top and the logo lands at y=960 as well (measured: 959). No jump between the stages. `python3 tools/mklogo.py [SVG]` makes both from one SVG, plus a preview, in `out/logo/` |
| Battery and clock chip | `OP2Battery.cpp` (from `main`, 14 December), `bsd/dev/op2_clock.c` (17 December) | PMI8994 fuel gauge and charger as an `IOPMPowerSource`: the status bar shows level and charging. Charger checked every 2 s (a plug or unplug shows within 2 s), full reading every 30 s. Voltage and battery temperature from the fuel gauge's memory read only sometimes; otherwise voltage is estimated from the level and the temperature is the CPU's. The PM8994 RTC is read-only and counts 1 s/s; `op2_clock.c` saves the offset to `/private/var/db/op2clock` whenever the time is set (Wi-Fi sync), restores it before launchd on the next boot, and the counter keeps running while off, so it shows the right advancing time without a new sync (`op2clock=0` off; if the counter resets, the last saved time is used) |
| CPU | `OP2Framebuffer.cpp` (thermal, boost, governor), `bsd/dev/op2_rpm.c`, `osfmk/arm64/start.s`, `osfmk/arm/arm_init.c`, `pexpert/arm/pe_identify_machine.c`, `OP2CPU.cpp` | Up to 4 cores (`cpus=`), 768 MHz; the 1536 MHz step is off by default; thermal cap 70 °C, cutoff 90 °C |
| Storage | `bsd/dev/op2_emmc.c`, `bsd/op2_hfs/` | journaled HFS+, Apple owners kept; writes are single-block PIO (a profiler hot spot) |
| iOS compatibility | `bsd/kern/op2_amfi.c` (sandbox call 4), `osfmk/kern/work_interval.c`, `osfmk/ipc/ipc_kmsg.c` | widget containers, CA_CLIENT work interval soft-fail, mediaserverd 'aiav' rewrite |
| GPU | `iokit/Kernel/arm/OP2GPU.cpp`, `op2_a430_fw.h` | Draws the whole UI and apps with `metal=3` |
| Wi-Fi | `iokit/Kernel/arm/OP2Wifi.cpp`, `OP2Ath10k.cpp`, `OP2Wifid.cpp`, `bsd/dev/op2_wlan.c` (from `main`, 14 December) | **Steps 1-4 pass on iOS 15** (15 December, `wifi=7`): PCIe link, firmware boots (HTC ready, MAC read), listen-only scan finds the nearby networks in ~5.7 s; 56 C peak, lock screen as usual. Not tried: `wifi=8` and up. Off unless boot-arg `wifi=1..12` (main's step numbers). Firmware from the gitignored `firmware/qca6174/`. Hardware it touches, userland still missing and the test plan: [IOS15-WIFI.md](IOS15-WIFI.md) |
| Diagnostics | `osfmk/kern/op2_psnap.c`, `op2_prof.c`, `bsd/kern/op2_sectrace.c`, `iokit/Kernel/IOUserClient.cpp` (`op2iolog`), `bsd/kern/kern_exec.c` (`op2noexec`) | see section 3 |

Userdata (flashed 2026-12-05 from `tools/mkop2root15.py`): Accessibility prefs (AssistiveTouch off, Reduce
Transparency on), `OP2NullAudio.driver`, Apple's VirtualAudio in `HAL.op2-off`, loaded by our bundle in `HAL`, GPU slots:
`/System/Library/Extensions/OP2Metal.bundle/OP2Metal` (2 MiB) and `/usr/local/lib/op2mtl.dylib` (24 MiB), each one
contiguous extent; `op2hfsw.py` writes into them. The volume is journaled and usually
holds unreplayed transactions after a deadline reset (op2hfsw replays them first; plain data overwrites are safe).

On the phone since 14 December: `/System/Library/PrivateFrameworks/ProgressUI.framework/apple-logo@3x~iphone.png` is the hackios logo (a 256-colour PNG from `tools/mklogo.py`, 214x360 with the padding, written with `op2hfsw.py rewrite`, which needs it to fit the original's 2 blocks, 8 KB). Apple's file (5337 bytes) goes back the same way, from the iOS 15.6 IPSW or the mounted root image.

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

From the first days, when the CPU drew the screen. What the GPU work taught is in [ARCTURUS-PORT.md](ARCTURUS-PORT.md).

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
  CA_CLIENT work-interval soft-fail; **mediaserverd** had no VAD until 16 December (VirtualAudio was parked; now back, SOUND-PLAN.md, step 6),
  so 'aiav' listener requests are rewritten (still on).
* **Rare bug while boot testing images: blue screen** (seen once, 16 December, 20:02 boot; 1 of 150 logs).
  - **Looks like:** the boot menu flashes blue and jumps to the right at every redraw; then the panel stays solid blue.
    iOS runs underneath: remote screenshots are right, but only 8 to 9 fps, and touch is dead.
  - **What to do:** nothing is broken. Shut iOS down over USB (Settings > General > Shut Down, or wait for the time limit) and
    boot the same image again: the 20:12 boot of the same file was normal. Do not go looking in the GPU driver.
  - **How to recognise it in the log:** `OP2I2C: ... reset31 CFG=000003cd IO=00000000` (normal: `CFG=00000000 IO=00000001`)
    and thousands of `I2C_STATUS error` lines (normal: 1).
  - **Cause: not proven.** The touch reset pin (GPIO 31) was already wrong before our drivers started, and it is not TWRP's
    setting (there: output, high). So probably a bad start in the phone's bootloader, which also left the display
    controller without picture data (solid blue). Not the image (same file), the panel (TWRP's picture was normal) or the
    notification light alone (on in good boots too). "0 edges" on the TE pin means nothing: many good logs have it.
  - **Doubt, same evening:** in the next boot (20:12, menu and touch normal) the **panel froze** after about 3.5 minutes,
    while playing Flappy Bird with sound. iOS, GPU, touch and sound went on (54 fps in the log, remote taps worked, transfers
    to the panel ended on time, 1 I2C error, 67 C). So perhaps not a rare one-off: two display faults in two boots. New that
    evening: the sound processor (its VDD_CX vote, amplifier) and the notification light being on since 19:50. Not tested
    apart yet. The panel is cracked, so the hardware is not excluded either. Pressing Power proved nothing: our kernel was
    not seen to switch the panel itself off and on.
  - **Comparison, 20:25 boot:** same image, saved setting `op2adsp=0 op2light=0` (sound and light off): full 480 s, start
    clean (GPIO 31 high, 1 I2C error), 177 touches, 67 C, picture fine to the end (user). One run proves little: sound
    and light must still be tested one at a time. The owner says the crack is only in the glass; the LCD was fine before.
  - **Sound or light?** Sound is the stronger suspect for the freeze: it was playing then, while the light was steady orange,
    and the light was on in four boots that day without sound. But those ran no Flappy Bird, and the frozen boot is the only
    one with minutes of playback. Sound does not use the display's memory (ADSP 0x0ca00000, buffers 0xdf400000) or its pins
    (58 to 60). Shared: the VDD_CX supply, voted to level 6 and never lowered. Sound does not explain the blue boot menu,
    which comes before our sound code starts. Next test: sound on, light off (`op2light=0`), Flappy Bird for the full run.
  - **Possible fix:** the boot menu's shim could check GPIO 31 and the display registers at its start, log them and restart
    the phone when they are wrong. Not built.
* **Heat (16 December, from the logs; nothing fixed yet).** The user: Android plays the same game without getting warm.
  - **The hottest spots are the four small CPU cores**, not the GPU: TSENS 7 to 10 (Android's names cpu0 to cpu3) 65 to 67 C,
    GPU (sensor 12) 61 C after 4 minutes of Flappy Bird. The same sensors in TWRP: 50 to 53 C.
  - **The CPU never rests for long.** Timer interrupts: 1,400 a second at first, 8,800 in Flappy Bird (about 136 a frame on
    top of 1,500). Known: the USB loop woke every 1 ms always (`op2_usb_thread`); `waitForFence` spins 2 ms, then looks
    every 1 ms, because the GPU has no interrupt handler. Not explained: most of the 136 a frame.
  - **`OP2 PROF` counts timer interrupts, not time.** "95 % kernel" there does not mean 95 % load or 95 % idle. By CPU time
    (PSNAP 240 to 360 s, Game Over screen) all processes together use about 1.05 cores: game 54 %, backboardd 22 %.
  - **No deep sleep, no lower voltage, by the code:** idle is plain WFI. Android also has retention and power-down states for each
    core and the L2 (msm8994-v2-pm.dtsi). We keep the bootloader's 768 MHz and its voltage (about 1.0 V by our notes, not
    measured); Android's limit for its two lowest voltage steps is 0.9 V. The GPU clock is never switched off when idle.
  - **Fix 1 works** (`wake1`, 21:08 boot, GPU 390 MHz, `op2tick60=1`): USB loop 120 wake-ups a second instead of about 1,000,
    home screen down to 720 in all (1,400 at first when Wi-Fi connects, whose loop in `run8` looks every ms: 800 a second).
    fps: 56.5 (median) in play, 59.5 on a quiet game screen, the first real 60s. Not cooler: 56 to 58 C idle, 69 C after 8 min.
  - **The 136 a frame explained:** `IODelay(20)` is no spin in this kernel. `cpu_idle_latency` is 0, so `ml_delay_should_spin`
    says no, and every short delay becomes a timer and two thread switches. `waitForFence` did that 100 times a wait.
    Applies to every `IODelay` with interrupts on, so drivers' delays are longer and dearer than they look.
  - **Fix 2 works, but does not cool** (`wake2`, 21:22 boot): `waitForFence` looks 5 times after 20 us, then every 300 us.
    Timers in the game 9,000 -> 3,400 a second, 59.5 to 60.0 fps for 6 minutes (quiet game screen, nobody playing). The
    temperature rose as in the run before: 64 C, 67 C, 69 C after 0.4, 1.5, 2.5 minutes of game, 72 C after 5.5 (peak so far,
    over the 70 C line; the CPU was at 768 MHz all along). **So wake-ups cost frames, they are not the main heater.**
  - **The GPU step is not the main heater either** (21:34 boot, `wake2` at `gpu_khz=300000`, played for 2.5 minutes): 69 C after
    2.5 minutes of game, as at 390 MHz; peak 70 C. fps in play 54.4 (median), against 55.8 at 390 MHz.
  - **Our turbo voltage was 80 mV too high.** PM8994's S8 (small cores) and S11 set 80 mV + 5 mV a step, read in TWRP next to
    Linux's values: `0xCA` = 1.090 V, `0xB4` = 0.980 V (slave 1, 0x2941 and 0x3241). `op2_cpu_boost` took the steps to start at
    0 V: its `0xE5`, meant as 1.145 V, was 1.225 V, over the stock ceiling of 1.18 V. It ran in boots until 9 December; off
    since. Corrected to `0xD5` in `volt1`. "Returns to 1.0 V" was 1.08 V for the same reason.
  - **The small cores run at 1.000 V** (`OP2 VOLT`, `volt1`, 21:47 boot), the most Android allows at 768 MHz. Its floor there is
    0.825 V (msm8994-regulator.dtsi, corner 7). This chip's factory start value for the speeds up to 768 MHz is 0.895 V
    (TWRP: `dmesg | grep cpr_pvs_init`, third number); Android then goes lower by measuring (CPR), which we do not have.
  - **Fix 3 works: 0.900 V** (`volt2` with `op2apc=900`, 21:55 boot): 10 mV steps over the SAW, each confirmed, read back over
    SPMI as 0.900 V for the whole 480 s, no freeze, disk OK. Under 890 mV is refused; default 0 = LK's 1.000 V.
    Peak 65 C against 69 C in the 21:34 boot, same start temperature (53 to 56 C in TWRP). **Not a fair comparison:** played for half a
    minute instead of 2.5, then the Game Over screen's falling fps. Where both ran at about 35 fps: 65 C against 69 C.
  - **Fair test, 22:08 boot:** title screen, nobody touching, GPU 390 MHz, 59 to 60 fps in both: **70 C at 0.900 V, 72 C at
    1.000 V** (21:22 boot). So the core voltage is worth about 2 C. Use this load for heat tests, never the Game Over screen.
  - **The whole chip is warm, not just the cores:** in the 20:25 boot the sensors without a name and the unused A57 cores were at
    57 to 62 C, the A53 cores at 65 to 67. So look for something wider: supplies and blocks left on by the bootloader.
  - **The A57 cores' supply is off under iOS** (`OP2 RAILS`, 17 December, 16:35 boot, twice): S9, S10, S11 enable byte 00, with 80 in TWRP, which
    runs two of those cores. Not the heater. On under iOS: S1 to S6, S8, S12 and the GPU's pair on PMI8994, S2 and S3 (9d); off: S7, PMI S1.
  - **Four read-only studies (17 December), main claims checked against code and logs:**
    - **The heat follows how busy the GPU is, not the CPU.** Rise from the first to a later `OP2 THERM` line, boots of 13 to 16
      December: GPU under 5 % busy and processes over 100 % of a core: median 1 C (9 boots); GPU 50 % busy or more: median 9 C
      (12 boots). A correlation: kernels and start temperatures differ.
    - **The GPU core clock never stops** (`PWR0`: 305 MHz at 0 % busy; nothing in OP2GPU.cpp turns it off; Android gates it
      between jobs). Not the main heater: the cool boots checked ran it nonstop too.
    - **Every colour clear is a GPU job of its own** (op2mtl.c, `clear_render_target` in `pass_begin`): probably one of the game's
      two jobs of about 4.9 ms a frame. Fixed 17 December: GPU busy 70 -> 40 % on the title screen (ARCTURUS-PORT.md, last section); heat still to be measured.
    - **`gpuCommit` waits for the GPU** (OP2Metal.m): about 10 ms of each 16.7 ms frame. The main reason play drops under 60.
    - **Deeper idle is not worth it now:** 16 mW in the game, 35 to 45 mW at home by Android's own figures. Before trying it, fix
      OP2CPU.cpp: LDO CFG1/CFG2/VREF are written at 0x18/0x1c/0x20, Linux has them at 0x0c/0x10/0x04 (cpu_pwr_ctl.c).
    - **Black bars in remote shots are rows lost on USB** (checked on all saved shots, 17 December), not the page being redrawn. The panel
      itself could still get a mixed frame: SwapWait polls are told "free" even for a page still being sent. Not proven that it happens.
    - **The idle home screen is not idle:** iOS asked for display sleep 40 times in the 21:47 boot and `op2nosleep` answers with Home.
  - Later: deeper idle, a GPU interrupt (each needs the user's OK), the Wi-Fi loop (about 600 a second).
* **The chin key** (FPC1150, GPIO 90) reads high whatever the pull, also after a power cycle: its interrupt is
  latched and only the TrustZone side clears it over SPI.
* **Buttons after a start on the home screen:** the button service was only published at the first Home press; with no lock
  screen that automatic press never comes, so Volume and Power were dead until the user pressed Home (182 s, 19:18 boot on
  16 December). `OP2Buttons.cpp` now publishes it 10 s after iOS is up (image `sound2`: presses arrive without a Home press).
* **Power and Volume work on our unit** (15 December; older notes say they are broken). TWRP's `/proc/interrupts` counted
  every press. They are on the PM8994: Power is bit 0 of 0x810 (1 = pressed), Volume Down bit 0 of 0xc110 (GPIO 2) and
  Volume Up bit 0 of 0xc210 (GPIO 3), both 0 = pressed. `OP2Buttons.cpp` reads them and sends them to iOS (snapshot
  `hw-buttons`; `op2keys=0` = off). Booted 21:31: iOS shows the volume bar, a short Power press locks, a long one opens
  "slide to power off", and that shutdown lands in TWRP. The power chip's own long-press reset is on in TWRP (0x840:
  0f 06 07 80).
* **Screen really off** (`op2screenoff=0` = off): a Power press sets the WLED brightness to 0 (`OP2Framebuffer.cpp`) and
  sends no wake. The light returns after iOS's first new frame (Power, Home, a touch), or 2 s after a Power press that iOS
  does not answer. The panel itself stays on. Booted 21:39 (snapshot `screen-off`): works. Booted 21:52, works too (snapshot
  `screen-idle-light`): iOS's idle timer turns the screen off too once someone has touched the phone, and the
  touch keys' lights (PMI8994, slave 2, MPP4 0xa300, enable register 0x46) go off and on with it.
* **Notification light works** (`OP2Light.cpp`, booted 22:13, snapshot `light-sync`; `op2light=0` = off): PMI8994 slave 3, red
  0xb300, green 0xb200, blue 0xb100, switch 0xd046. Lesson: after the level, write 1 to channel register 0x47 (PWM sync,
  Linux `leds-qcom-lpg.c`). Without it the LED stays dark although every register reads back right.
  Blue, green, red in turn while starting, orange charging, green full, red blink below 15 %. White blink:
  iOS lit a dark screen without a key, a touch or the charger, taken as a notification (a guess, not iOS's own list). A
  timer was noticed at 22:17, but the blink waited for a dark screen and the alert kept it lit; since snapshot
  `light-notice` (booted 22:24, works) it blinks at once, until a touch or a key; orange stays on between the blinks.
* **SMP** needed main's AP entry (`start.s`), the banked GIC/timer per core (`op2_secondary_cpu_init`) and kprintf
  in the per-CPU paths.
* The Iriun camera's exposure only rises; the TWRP brightness setting does not survive the bootloader.
* **The `op2bl` WLED write uses the wrong registers** (found 14 December, from the code; not yet checked on the phone).
  PMI8994's WLED is a WLED4 (Linux `qcom-wled.c`). Per string n, brightness is at sink 0xd900 + 0x57/0x58 + 0x10 n.
  `op2bl` writes the WLED3 offsets 0x40/0x41 and 0x50/0x51, and 0x50/0x51 are string 0's modulator enable and sync
  delay. The "string1 1152" in every log is 0x480: MOD_EN 0x80 and SYNC_DLY 4 (800 us, as in the device tree). Do
  not use `op2bl`. Every boot now logs an `OP2 BL: WLED4 check` line (reads only) to confirm the layout.
* **iOS's brightness slider** (CoreBrightness in backboardd) looks for a service with `backlight-control` = true that
  conforms to `AppleARMBacklight`. It reads `IODisplayParameters` -> `brightness` {min, max, value} and, without
  `new-backlight-architecture`, sets `{brightness, FadePeriod, backlight-level}` with IORegistryEntrySetCFProperties
  (`__DisplaySetPhysicalBrightnessLegacyOnThread`, 0x1c7acd8d0). `OP2Framebuffer.cpp` publishes that service.
  `op2blios=2` (default) writes the WLED4 brightness registers, `op2blios=1` only logs (`OP2 BL: iOS ...`), and
  `op2blios=0` turns it off. `op2blmin` (default 200, at least 32) and
  `op2blmax` (default 4095) set the WLED range. Tested 15 December: backboardd finds the service and sends iOS's saved
  level, its dimming (0/18/28 when the screen sleeps) and every slider move; with `op2blios=2` the writes succeed
  (no SPMI failures) and follow the slider. WLED4 check on both strings: MOD_EN 0x80, SYNC_DLY 4, BRIGHT 767.
  Confirmed by eye the same day: the panel gets brighter and darker with the slider. Default since then:
  `op2blios=2` (in the source; first image with it is the next build).
* **iOS's own log can be read from TWRP.** Copy the newest `/private/var/db/diagnostics/Persist/*.tracev3` (plus `Special`,
  `timesync`, `version.plist`) and `/private/var/db/uuidtext/dsc/<shared cache UUID>` with `tools/op2hfsread.py` (reads only)
  into a `.logarchive` folder with an `Info.plist` (`OSArchiveVersion` 4), then `/usr/bin/log show --archive ... --info
  --debug`. Debug messages are kept only for categories named in `/private/var/preferences/Logging/Subsystems/<subsystem>.plist`.
  Since 15 December the phone has two such files (`com.apple.UIKit`, `com.apple.SpringBoard`) for the edge-swipe search:
  delete them when it is done.
* **Edge swipes, from that log (15 December):** UIKit prints each gesture's state only with `LogGesture`,
  `LogGestureEnvironment`, `LogTouch` = YES in `/private/var/mobile/Library/Preferences/com.apple.UIKit.plist` (set on the
  phone since 15 December, 161 bytes; the original 92 bytes are in `kernel-backup/uikit-loggesture-20261215/pre`: put it back
  with `op2hfsw.py rewrite` when done; it slows touches a lot). Seen with it:
  * SpringBoard's gesture gets the right positions (window 360x640 points, 639 -> 627 -> 615 -> 602 for a bottom swipe) and
    is not rejected at touch-down. By the code, a touch with edge type 0 would be, so the mark very likely reaches UIKit.
  * It is never approved on the moves either. Control Center's gesture (edge pan type 2) has an idle timer, which fails it
    about 0.5 s after touch-down. The top edge (type 1) and Settings' back swipe (25 moves) stay undecided until the lift.
  * By the code the approval needs, in this order: OrthogonalHysteresis (10 points), VelocityDirection, EdgeTypeRecognize
    (edge type 1 or 4). Factory 0x182aedd9c, All 0x182bc4ee8, Mux 0x182cfd87c. Which one waits is not known yet.
* **Read what iOS asks before guessing.** Most missing features were one unanswered or wrongly numbered call. iOS 15 changed
  numbers and layouts against iOS 12: swap record 792 bytes with its id at 0x50, `IOSurfaceCreateMachPort` 34/35 (was 33/34),
  plane records at 0x60 and 0x78 bytes apart.
* **The display copy needs `AppleM2ScalerCSCDriver`.** Without it CoreAnimation drew each frame and threw it away.
* **`op2noexec=mediaserverd` or `CommCenter` blocks SpringBoard's main thread.** Never refuse those two.
* **Apple's xnu-8020 release has holes** (headers, PPL and counter code, exports). Our fixes are in their own commits. No
  `corecrypto.kext` either: SHA-256 and random numbers use xnu's own code, the other ciphers are guarded, not working.
* **White pages in Safari: fixed (16 December, 06:28 boot: fast.com, google.com, apple.com draw completely).** Only floating parts and the bottom strip of
  a page were drawn; fast.com stayed white. Seen already in the 20:55 boot of 15 December, so not from the disabled
  services. `IOSurfaceGetPropertyMaximum` reads the answer to IOSurface selector 13: +8 bytes per row, +0xc width,
  +0x10 height. Our kernel left them 0. WebKit (`IOSurface::maximumSize`) then takes 1024x1024. `TileController`
  shrinks a tile's width to that (341 points = 1023 pixels) but not its fixed height of 512 points (1536 pixels), and
  `ImageBufferShareableMappedIOSurfaceBackend::create` gives up on it without a kernel call: no error in any log. Only
  the last row of tiles is short enough. The kernel now answers 8192x8192 (`OP2_SURFACE_REPORT_DIM`), image
  `20261216-060205-surface-limits`.
* **Heavy pages fill the 512 MB GPU pool: fixed** (17:03 boot, image `20261216-063711`). Before (06:28 boot, apple.com and then the keyboard; image `20261216-060205`). A 3.6 MB
  texture was refused (the keyboard's area stayed black until a touch), and a page tile in scattered memory was handed to
  the GPU as if it were one block: an SMMU fault, a 2 s stall, GPU recovery #5 (recoveries #1-#4 are the start's own
  tests). Now (`OP2GPU::mapWindow`) such buffers are mapped page by page at GPU
  addresses 0xB0000000-0xEFFFFFFF, where no memory is (DRAM ends at 0xac100000). Look for `OP2 GPU WINDOW` in the log.
* **Boot menu: what to know** (16 December, images `boot-menu`, then `boot-menu-10s`). launchd's `boot-args =` line in the log
  ends with `op2menu=shown,<ms>,<key presses>,<failed key reads>,<1 = original settings>,<0 nothing to write, 1 saved, 11+ error>`; without it the menu was skipped. The panel part repeats the kernel's own start: Little Kernel leaves
  VIG0 at 0x3400000, 24-bit; the menu switches it to 32-bit and kicks CTL0. With any other screen state it is skipped. An
  option only changes `cpus`, `wifi`, `metal`, `op2light`, `op2remote` or `op2_deadline` (5, 8 or 15 minutes, never off); the
  heat limits are not in it. The shim hands the kernel up to 607 characters, but the image's own line still holds 249.
  **Time in the menu**: the reset counts from the kernel's start, but the two syncs before it and the Home button's 150 s
  counted from power-on, so a minute in the menu would have put the last sync 75 s before the reset. All three now use
  `op2_kernel_secs()`.
* **Saved settings** (image `boot-menu-save`; works: light off chosen at 17:50, still off at 18:00 with no key pressed). One sector, the last of `misc` (1 MB, zeros before):
  magic, checksum, start count, and boot-args as text (`wifi=0 cpus=4`) that go over the image's own. Nothing is written
  until an option is changed; after that the shim writes before every start with saved settings (count + 1, read back) and
  passes `op2save=<sector>`; the kernel sets the count back to 0 (`op2_menu_clear_tries`) 15 s after
  iOS draws its first screen (works, 18:56 boot; before it hung on the automatic Home press, which can be missing,
  next point). A count left over: the menu says so and the original settings start by themselves. Refused words:
  heat limits, `op2_cpuboost`, `rd`, `emmcroot`, `op2menu`, and any `op2_deadline` outside 300 to 900. Other boot-args can be
  saved from the Mac in TWRP: `tools/op2menu.py <serial> show|set|clear` (set and clear write to the phone).
* **Touch dead for a whole boot** (fix of 16 December, image `early-touch`, also in `no-passcode`; booted 18:14: touch works, but no finger was early that time, so the case itself is untested). The HID queue tells backboardd only
  when it goes from empty to not empty. A finger on the glass before backboardd set its port left events nobody was told
  about, so no later touch was announced either; after 68 events the log says "queue full". All 3 logs with "queue full"
  have such a touch (3 others with one stopped before 68 events), none of the 80 or so without. Now the queue is emptied
  when backboardd connects, in `OP2Buttons` too.
* **"Enter Passcode" after the power-off slider** (fixed 16 December, image `no-passcode` = `early-touch` + this; 18:14 boot: slider, Power, Cancel: back to the app, no passcode).
  The key store's device state had `sls` = 0. MobileKeyBag passes it on as `ls`, and `-[SBFMobileKeyBag hasPasscodeSet]` is
  "`ls` is not 3": iOS believed in a passcode and the phone only looked unlocked. The slider's lock-out (Power while it
  shows runs `_forceBioLockout`, which asks `hasPasscodeSet`) then showed it. Now 3. Home leaves the screen on older images.
* **iOS can start on the home screen** (seen 16 December, 18:20 boot). `-[SBStartupTransitionFactory transitionForContext:]`:
  no passcode and the last power-off was the user's (slider) means home, anything else lock screen. Since `no-passcode`
  iOS knows there is none. No display-sleep request follows, so no automatic Home press either.
* **Start time, 16 December**: lock screen 61 to 68 s after power-on without the menu's own time (15 December: 69 to 101 s).
* **The first keyboard sat 20 points too far right: fixed 16 December** (`OP2Metal` on the phone since 18:20; log: "keyboard: 320 x 216 widened to 360"; first keyboard in Safari, typing and 123 right). Pressing 123 puts it
  right. iPhones are never 360 points wide: `+[UIKeyboardLayoutStar keyboardSizeForInputMode:screenTraits:keyboardType:]`
  answers with the 320-point layout, the keys are stretched to 360 later. The saved key image
  (`~mobile/Library/Caches/com.apple.keyboards/images`, 48-byte header) is right; it is centred in a view that is 40
  points too wide. That 320 comes from that method is read from the code; that the view grows by auto-resizing is a conclusion
  from the 20 points, not seen. Fix: `userland/OP2Metal/op2_keyboard.m` answers 360, in every program that loads our Metal
  bundle (Safari, Settings, Maps), never in SpringBoard, so Spotlight's keyboard keeps it.
* **WebKit's GPU process crashes when it is done** (15 December, 22:36 boot and 16 December, 06:28 boot): `-[OP2MetalDevice _purgeDevice]` is
  Apple's own method (`MTLIOAccelCommandBufferStoragePoolPurge`) on a pool we do not have. Not the cause of the white
  pages. To do: an empty `_purgeDevice` in `OP2Metal.m`.
* **Black bars in a remote screenshot** are rows lost on USB: compare with "rows missing" on its `OP2 REMOTE: saved` line.
* **Background services off (15 December, 22:36 boot):** 32 launchd services are disabled in
  `/private/var/db/com.apple.xpc.launchd/disabled.plist` (widgets, Siri, iCloud, Photos analysis, updates...; lists in
  `out/disabled/`). Lock screen at 69 s; programs other than the kernel used 319 s of processor time in the first
  4 minutes against about 520 s before; 156 programs instead of about 209; peak 59 C. One boot only.

---

## 8. Next steps

The speed and graphics items are explained in [ARCTURUS-PORT.md](ARCTURUS-PORT.md).

1. **Maps widget.** Empty, with only its background colour. Find out if it only misses a network and a location.
2. **Flappy Bird.** The flash and fade are fixed. In one start the bird rose less and fell slower than usual, cause unknown:
   see ARCTURUS-PORT.md. The silver medal (it was a red X) has not been seen by a player yet.
3. **App Library.** The black background is fixed since 17 December (row alignment, see ARCTURUS-PORT.md). Its blur is
   lighter than on an iPhone (parked: Metal before visuals).
   - **Control Center and Notification Center open since 17 December** (17:30 boot, snapshot `edge1`): the touch driver
     sent eventMask 7 on every move, so a swipe never got a length (section "Findings of 17 December"). The longer search
     before that fix is in git history (this file before 19 December).
   - The Maps widget turned solid yellow in the 20:47 boot (was dark). Cause unknown.
   - Wish (user): a Power command in `op2remote`, to end a boot early with iOS's power-off slider. The kernel reads no
     Power key today. Check first that a shutdown lands in TWRP.
4. **Wallpaper colours.** iOS computes magenta from its saved copy of the wallpaper. `tools/colorboxes.py` is a way round for
   one wallpaper only. The two previews in Settings are grey, which is a separate problem.
5. **`assetsd` crashes at start**: it is refused access to the photos.
6. **Steady 60 fps.** backboardd's render thread limits it (ARCTURUS-PORT.md, the 19 December sections):
   - Home-page swipes: the late frames' own work fits (12-14 ms), but backboardd's commits always wait for the GPU
     (OP2Metal, comment RUNNING AHEAD), and the GPU holds a job until the panel has the page. Two ways out: let backboardd's
     commit return before the GPU is done (the kernel already holds the scan-out for a page's fence), or a third page.
   - App Library: about 25 ms of CPU a frame (QuartzCore 35 %, our driver 22 %, the kernel a fifth). No single cost left
     to cut; the big core (A57) would help most, but starting it froze the phone once (parked, `a57wait2` untried).
7. **`VTMTSComputeFunction`** keeps the shader compiler busy for over 24 s. Switched off through a preference for now.
8. **Storage writes** go one block at a time. Multi-block writes would save kernel time.
9. **From `main`:** Bluetooth. [IOS15-DRIVERS.md](IOS15-DRIVERS.md) lists what each needs. Wi-Fi's kernel
   part is ported and steps 1-4 pass (15 December, `wifi=7`); next op2netd on the phone ([IOS15-WIFI.md](IOS15-WIFI.md)).
   The clock is kept across reboots since 17 December (`bsd/dev/op2_clock.c`: RTC counter + saved offset; fixed at 04:01 on
   13 November 2026 until the internet first sets it).
10. **The phone's Home key.** Its line stays latched; only TrustZone can clear it.
11. **Metal.** SystemCheck's Metal tab: 8 failures left (19 December): shader lane operations, SceneKit, PVRTC textures
    and others; see ARCTURUS-PORT.md. On 23 December: subgroup NIR intrinsics, PVRTC formats, buffer offsets, and
    `initWithAcceleratorPort` stub were committed alongside the `op2gles` EAGL bridge prototype; SystemCheck was
    updated to **1.8 (build 58, `c71696e`)** and installed for re-testing.

---

## 9. Snapshots

`tools/snapshot.sh <label> "what changed"` saves the current boot image under `out/snapshots/<date-time>-<label>/`
(gitignored, ~30 MB each): `xnu-boot.img`, the kernel, `cmdline.txt`, `NOTE.txt` (what changed; append a `RESULT:`
line after the boot), `source.patch` and `new-files.tar.gz` (the exact source, tracked changes and untracked files).
Rename a folder with `-BAD` when that change made things worse. To go back to one: arm the BCB cookie in TWRP and
`fastboot boot <folder>/xnu-boot.img` (or copy it to `out/xnu-boot.img` and use boot-daily.sh); to rebuild one, apply
its `source.patch` to the commit named in `NOTE.txt` and unpack `new-files.tar.gz`.

---

## 10. Repository and branches

| Branch | What it is |
|---|---|
| `ios15` | This port |
| `oldios15` | `ios15` before the clean-up: old plans, milestone reports, and the iOS 12 build and install tools |
| `main` | The iOS 12 port, with Wi-Fi (its `WIFI.md`) and the clock (its `BLUETOOTH-AND-RTC.md`) |

Not in git: `logs/`, `reference/` (the hakios checkout), `backup/`, Wi-Fi firmware, most of `out/`, and Apple's files.

---

## 11. Hardware facts and older lessons

From the iOS 12 port, still valid here. The old handover itself: [HANDOVER_KNOWLEDGE_BASE.md](HANDOVER_KNOWLEDGE_BASE.md).

* **Hardware**: MSM8994 v2.1, 4× A53 (MPIDR 0x0–0x3) and 4× A57 (0x100–0x103; one started once on 19 December, unreliable, parked: ARCTURUS-PORT.md, "The big cores"),
  Adreno 430, 4 GB LPDDR4, GICv2 (distributor 0xf9000000, CPU interface 0xf9002000), generic timer at 19.2 MHz,
  touch on I2C bus 4 (0xf9927000, address 0x20).
* **Memory map**: the reserved regions below 0x10200000 (TrustZone, modem, peripherals, QSEE) must never be
  touched. ramoops is at 0xac000000 (1 MB) and MMIO from 0xf8000000.
* **Device memory and `dc zva`**: `bzero` uses `dc zva`, which faults on Device-nGnRnE memory (ESR 0x96000061).
  Never back surfaces or general buffers with memory mapped as Device; use cached or write-combined DRAM.
* **Boot chain**: LK → `shim/` (watchdog off, unpacks the OP2XNU01 payload from the ramdisk, places XNU at
  0x10200000+, builds boot_args and the ADT) → XNU. The payload's command line is a 256-byte field
  (`shim/loader.c`), which is why `build-ios15-i2.sh` refuses 250 bytes or more.
* **Secondary cores**: MSM8994's TrustZone has no PSCI `CPU_ON`. Cores are started through SCM calls (boot
  address, then the ACC power-up sequence). On iOS 15 this is in `OP2CPU.cpp` and `osfmk/arm64/start.s`.
* **Partitions**: `boot` is never written, `recovery` is TWRP, `misc` holds the BCB cookie
  (`boot-recovery\0`, 14 bytes) and `userdata` is the iOS root. Use the `/dev/block/bootdevice/by-name/` paths;
  the `mmcblk0pNN` numbers and sizes there are as read at the time.
* **The Home/consumer button rule**: only backboardd may register the buttons' notification port. Otherwise a
  SpringBoard restart takes Home presses away.
* **Wallpaper `.cpbitmap` format**: pixels, then a 28-byte trailer ending in magic 0xdcb543a2. That is
  iOS 12. The copies iOS 15 saves in `MappedImageCache/Wallpaper` are ASTC: header `AAPL`, data from byte 16384.
* **Crash causes worth checking first on iOS 15**: a missing serial number in MobileGestalt (ADT
  `serial-number` and similar, from `tools/mkadt.py`); a nil audio routing context in ControlCenter's now-playing
  module; `IOGLESBundleName` missing from the registry (libGFXShared); a missing `MediaLibrary.sqlitedb`; jetsam
  limits on daemons.

## Storage full (found 15 December, 18:54 boot)

SpringBoard quit twice with "Exiting due to SQLITE_FULL": the iOS volume (12 GB) had about 123 MB free, and over 1,000
"No space left on device" errors were logged. The second SpringBoard then waited for `wifid` and showed the spinner until
about 330 s. The same exit (code 1) is in nine earlier logs of 14 and 15 December; their cause was not checked. Largest
removable item: iOS's own logs in `/private/var/db/diagnostics` (649 MB), fed by the extra UIKit and SpringBoard logging
of the edge-swipe search.

**Fixed 15 December 19:36:** the volume was grown to 59.0 GB (46.2 GB free) with `tools/op2hfsgrow.py`. Booted 19:39: iOS shows 59 GB,
no disk-full error, SpringBoard did not quit.

## Start time (15 December)

"Lock screen is drawing" comes at 78-101 s of uptime in nearly all boots (112 and 127 s once each). The boot after
`op2applist.py` needed 261 s: iOS rebuilds its app list once. Where a normal start goes, from the logs:
- **CPU at 768 MHz:** busy from about 40 to 100 s. Probably the largest cost; seconds not measured.
- **Disk:** busy 55 s of the first 81 s (measured 20:11): reads 33.8 s for 1051 MB, writes 21.2 s for only 24 MB, because
  they go out one 512-byte sector at a time.
- **mediaserverd:** a 9 s wait for an audio device that does not exist; backboardd, then SpringBoard, wait behind it.
- **Programs restarting:** analyticsd, bluetoothd, fairplayd, callservicesd, corespeechd, 8-10 times each. Cost not measured.
- **GPU self-tests:** about 1.2 s.

**Fixed (20:23, snapshot `network-fast-writes`): multi-block DMA writes** (`op2_emmc.c sdhc_write_dma`), on by default,
`op2_emmc_wdma=0` turns them off. 24 MB take 2.3 s instead of 21.2 s; lock screen at 89 s, and 73 s at the 20:41 boot (same image, Wi-Fi on). `fsck_hfs` clean after both.
Before the first real write they are tested 32 MB before the end of the partition, outside the volume, and stay off after
any difference; the first 64 real writes and then every 128th are read back.
Median start 13-15 December: 99 s with Wi-Fi on (7 boots), 88 s without (45 boots, best 78 s). Reads are next: 40 s.
Ideas: 1536 MHz only until the lock screen (needs the user's
OK), shorten the 9 s wait.

## Findings of 17 December (tried on the phone only where it says so)

Patches: `kernel-backup/fan-20261217/` (not in git). All apply to today's tree. One kernel change per boot; those marked "OK" write new
hardware registers or change the phone and need the user's OK.

| Subject | Found | Ready |
|---|---|---|
| Edge swipes | The touch driver sent eventMask 7 on every move; backboardd then gives each move a new touch identity, so a swipe never gets a length | **Works** (17:30 boot, snapshot `edge1`): Notification Center, Control Center, back swipe, by remote swipes |
| Heat | The GPU's hardware clock gating was never switched on; Linux does it for this chip | **In the `all1` image, on by default** (`gpu_init=17`: off); ran 480 s. Effect on heat not measured |
| Heat | `aggregated` used 54-70 s of CPU in 3 of 8 boots: check for it before comparing temperatures | `heat/2` (OK) |
| Heat | CPU time per program in the log | In `all1`: lines `OP2 LOAD` and `PSNAP K` |
| Torn strips | Polling SwapWait says "free" for a page still being sent. Unproven | In `all1`: overlaps **did** happen; **fixed in `hold1`** (0 of 953). See ARCTURUS-PORT.md |
| Clock | The PM8994 counter runs on: real time = counter + about 1795716330 s | In `all1` (`op2clock=0`: off); **works**: right from the start at the 18:01 boot; time zone set to the Mac's (`/private/var/db/timezone/localtime`, was US/Pacific) |

`all1` also has the calmer Wi-Fi polling (`op2wifipace=1`: old). Not done: `aggregated` off.

The phone's time zone link points to US/Pacific. Graphics: the last two sections of [ARCTURUS-PORT.md](ARCTURUS-PORT.md).
