# iOS 15 on OnePlus 2

Apple **iOS 15.6** (`19G71`, the iPhone 6s Plus root filesystem) running on a **OnePlus 2** (`ONE A2003`, Qualcomm
Snapdragon 810 / MSM8994) on a port of Apple's open-source kernel, **xnu-8020.140.41**. Qualcomm's own bootloader starts a
small shim, the shim starts XNU, and XNU runs launchd, backboardd and SpringBoard from the phone's storage.

It boots to the lock screen in about 90 seconds. The home screen, Settings and a SpriteKit game run, drawn by the phone's Adreno
430 GPU. There is no network, sound or clock yet.

| Branch | What it is |
|---|---|
| **`ios15`** (this one) | The iOS 15 port |
| `oldios15` | `ios15` as it was before the clean-up of 14 December 2026, with the old plans and iOS 12 documents |
| `main` | The earlier iOS 12.5.7 port (xnu-4903), with Wi-Fi |

| Lock screen | Home screen | App Library |
|:---:|:---:|:---:|
| <img src="docs/img-ios15-lock.jpg" width="240" alt="iOS 15 lock screen on the OnePlus 2"> | <img src="docs/img-ios15-home.jpg" width="240" alt="iOS 15 home screen on the OnePlus 2, with the Calendar widget"> | <img src="docs/img-ios15-applibrary.jpg" width="240" alt="iOS 15 App Library on the OnePlus 2"> |

Screenshots taken by the kernel on 14 December 2026.

**The first boots, 5 December 2026:**

| Progress bar | Apple logo | Hello |
|:---:|:---:|:---:|
| <img src="docs/img-ios15-boot.jpg" width="240" alt="OnePlus 2 booting iOS 15: Apple logo and progress bar"> | <img src="docs/img-ios15-apple-logo.jpg" width="240" alt="OnePlus 2 booting iOS 15: Apple logo"> | <img src="docs/img-ios15-hello.jpg" width="240" alt="The welcome screen of iOS 15 on the OnePlus 2"> |

## What works (14 December 2026)

| Area | State |
|---|---|
| **Boot** | Lock screen after about 90 s |
| **Screen** | 1080x1920, timed to the panel's refresh signal, no CPU copy of the picture |
| **GPU** | Adreno 430 through our own Metal driver on Mesa. Best average in the Effects test: 52 fps. Flappy Bird: 47 to 58 fps |
| **Touch, Home** | Touch works. A strip at the bottom centre is the Home button |
| **CPU** | 3 or 4 of the small cores at 768 MHz. Peaks of 50 to 60 °C |
| **Storage** | iOS runs from the phone's own storage and keeps its changes |
| **Wallpapers** | HEIC wallpapers open and can be set |
| **Widgets** | The Calendar widget draws. The Maps widget stays empty |
| **USB** | Live kernel log. Taps, swipes and screenshots from the Mac |

**Not working yet**

- The App Library has a black background instead of a blurred one.
- The two previews in Settings > Wallpaper are grey.
- No Wi-Fi, Bluetooth, mobile network, sound, camera or clock chip. iOS starts with a fixed date.
- The phone's own Home key does not respond.

Details and the next steps: [docs/HANDOVER-IOS15.md](docs/HANDOVER-IOS15.md).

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
| [`userland/op2video/`](userland/op2video/) | Video and HEIC decoding |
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
