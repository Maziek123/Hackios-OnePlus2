# iOS 15 on OnePlus 2

Apple **iOS 15.6** (`19G71`, the iPhone 6s Plus root filesystem) running on a **OnePlus 2** (`ONE A2003`, Qualcomm
Snapdragon 810 / MSM8994) on a port of Apple's open-source kernel, **xnu-8020.140.41**. Qualcomm's own bootloader starts a
small shim, the shim starts XNU, and XNU runs launchd, backboardd and SpringBoard from the phone's storage.

It boots to the lock screen in about 90 seconds. The home screen, Settings and a SpriteKit game run, drawn by the phone's Adreno
430 GPU, with Wi-Fi and speaker sound. The clock starts at 13 November 2026 until Wi-Fi sets it, then keeps real time across
reboots.

## [See the screenshots](docs/SCREENSHOTS.md)

Lock screen, home screen, App Library, Settings, wallpapers, Flappy Bird and the first boots, each with a description.

## Branches

| Branch | What it is |
|---|---|
| **`ios15`** (this one) | The iOS 15 port |
| `oldios15` | `ios15` as it was before the clean-up of 14 December 2026, with the old plans and iOS 12 documents |
| `main` | The earlier iOS 12.5.7 port (xnu-4903), with Wi-Fi |

## What works (23 December 2026)

| Area | State |
|---|---|
| **Boot** | Lock screen after about 90 s |
| **Screen** | 1080x1920, timed to the panel's refresh signal (`op2tevsync`), GPU hold margin (`op2holdmargin`, default 2.7 ms), no CPU copy of the picture |
| **GPU** | Adreno 430 through our own Metal driver on Mesa (merged GPU jobs, GPU-side hold). Best average in the Effects test: 52 fps. Flappy Bird: 47 to 58 fps. SystemCheck Metal tab: 85 pass / 8 fail (19 Dec; SystemCheck 1.8 build 58 packaged 23 Dec) |
| **Touch, Home** | Touch works. Power and Volume buttons work. A strip at the bottom centre is the Home button. Edge swipes (Control Center, Notification Center, back swipe) work |
| **CPU** | 3 of the 4 small cores at 768 MHz, 0.9 V (`op2apc=900`). Peaks of 50 to 60 °C; thermal curve 55–70 °C mux duty at TURBO V |
| **Storage** | iOS runs from the phone's own storage (59.0 GB) and keeps its changes |
| **Wallpapers** | HEIC wallpapers open and can be set |
| **Widgets** | The Calendar widget draws. The Maps widget stays empty |
| **Wi-Fi** | Joins from Settings or by itself, about 3 minutes after the start, with internet in apps (boot setting `wifi=12`) |
| **Clock** | Starts at 04:01 on Friday 13 November 2026 until the internet sets it. After that it keeps real time across reboots: the PM8994 RTC counter runs while the phone is off and the saved offset (`/private/var/db/op2clock`) is restored on boot by `bsd/dev/op2_clock.c` |
| **Sound** | Ringtones and key clicks go through our driver to the speaker amplifier (quiet, volume buttons work; not yet confirmed by ear). No headphones, earpiece or microphones |
| **USB** | Live kernel log. Taps, swipes and screenshots from the Mac |

**Not working yet**

- The App Library blur is lighter than on an iPhone (its black background was fixed on 17 December).
- The two previews in Settings > Wallpaper are grey.
- No Bluetooth, mobile network, headphones/earpiece/microphones or camera.
- The phone's own Home key does not respond.

Details and the next steps: [docs/HANDOVER-IOS15.md](docs/HANDOVER-IOS15.md). Works / to do at a glance:
[docs/CHECKLIST.md](docs/CHECKLIST.md).

## Try it

You need a OnePlus 2 with TWRP, a Mac, Xcode 13.4.1 and Apple's iOS 15.6 file for the iPhone 6s Plus.
[docs/SETUP.md](docs/SETUP.md) goes through all of it. **Installing erases the phone's data partition.**

Once iOS is on the phone, one boot looks like this. The phone starts in TWRP:

```bash
./setup.sh                                # choose settings, build the boot image, boot it
SERIAL=<serial> bash tools/pull-log.sh    # after the phone is back in TWRP: save its log
```

`setup.sh` shows every setting and asks before it boots. `./setup.sh --help` lists its options.

Nothing is flashed: the image runs from memory, and the phone returns to TWRP by itself after the time limit.

### Control the phone from the Mac

With the boot setting `op2remote=1`:

```bash
python3 tools/op2remote.py record logs/usb.log 600            # keep this running: saves the log
python3 tools/op2remote.py send 'home; wait 4; shot'          # in a second window
```

Commands: `tap X Y`, `swipe X1 Y1 X2 Y2`, `home`, `shot`. Screenshots go to `logs/shots/`.

## Safety rules

The phone is hard to recover when these are ignored.

- **Boot with `fastboot boot` only.** Never flash a test image.
- **Keep the recovery cookie armed**, so that every reset ends in TWRP. `tools/boot-daily.sh` and `setup.sh` do it.
- **Every image needs `op2_deadline`**, the time limit. It is the only way out of a hang.
- **Never raise CPU voltages above stock.** Above 70 °C the CPU stays below 800 MHz.
- **Keep every tested image** with `tools/snapshot.sh`, to have a way back.

## What is where

| Folder | What is in it |
|---|---|
| [`xnu/xnu-8020.140.41/`](xnu/xnu-8020.140.41/) | The kernel. Our drivers are `iokit/Kernel/arm/OP2*.cpp` and `bsd/dev/op2_*.c` |
| [`shim/`](shim/) | The small program between Qualcomm's bootloader and XNU |
| [`userland/OP2Metal/`](userland/OP2Metal/), [`userland/op2mtl/`](userland/op2mtl/) | The Metal driver for iOS, and its half on top of Mesa |
| [`userland/op2gles/`](userland/op2gles/) | OpenGL ES EAGL bridge prototype |
| [`userland/op2video/`](userland/op2video/) | Video and HEIC decoding |
| [`ipa/`](ipa/), [`LICENSE`](LICENSE) | Tested IPAs (`SystemCheck.ipa` 1.8 build 58, `FlappyBird.ipa` 4.5, `TrollStore.ipa` 2.1.1), per-app licenses, and Apple ToS notes |
| [`tools/`](tools/) | Build, boot, log and file tools. The important ones are listed in the [handover](docs/HANDOVER-IOS15.md#4-tools) |
| [`docs/`](docs/) | [Index of the documents](docs/README.md) |
| `kernel-backup/` | Copies of source files from before a change |

Not in the repository: logs, backups, Wi-Fi firmware, Apple's files and most build output.

## Credits and licences

- **Apple**: XNU, under the Apple Public Source License 2.0.
- **[hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel)** and hakios-metal (MIT): the Metal shader front end for
  Mesa, and the libdrm stand-in.
- **[Mesa](https://mesa3d.org)** (MIT): freedreno, ir3 and NIR. Fetched and patched when building.
- **[FFmpeg](https://ffmpeg.org)** (LGPL): the H.264 and HEVC decoders in `userland/op2video`.
- **Linux and Qualcomm kernel sources** (GPL): read as references for register values. The code here is our own.
- **[ios-sweet](https://github.com/dipa-studio/ios-sweet)**: the method this port started from.

More: [docs/CREDITS.md](docs/CREDITS.md).
