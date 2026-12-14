# Build and install

From nothing to iOS 15 on a OnePlus 2. Read the safety rules in the [README](../README.md#safety-rules) first.

**Installing erases everything on the phone's data partition.** Make a backup in TWRP before step 4.

## 1. What you need

| What | Details |
|---|---|
| Phone | OnePlus 2 `ONE A2003`, unlocked bootloader, TWRP as recovery |
| Mac | Tested on macOS Ventura 13.6 |
| Xcode 13.4.1 | In `~/xcode-13.4.1/Xcode.app`. Builds the kernel and the Metal driver. It does not have to start |
| Xcode 10.3 | In `~/xcode-10.3/Xcode.app`. The kernel build and the video decoder use its older SDK |
| MacPorts | `sudo port install clang-15 llvm-15`, for the boot shim |
| Android platform tools | `adb` and `fastboot` |
| iOS 15.6 for the iPhone 6s Plus | `iPhone_5.5_15.6_19G71_Restore.ipsw`, from Apple |
| hakios-xnu-kernel | Check it out in `reference/hakios-xnu-kernel`, see below |

Put the repository in a folder without spaces in its path. Other paths: see the top of `tools/env.sh`.

**hakios-xnu-kernel:** the Metal driver takes its shader front end from
[that project](https://github.com/oosexgang/hakios-xnu-kernel). Use commit `02a3784c`: our
patches were made for it, and newer versions moved the files. The build looks for them in `tools/mesa`, so add a link:

```bash
mkdir -p reference/hakios-xnu-kernel/tools && ln -s ../metal/tools/mesa reference/hakios-xnu-kernel/tools/mesa
```

## 2. Build the Metal driver and the other parts for iOS

```bash
bash tools/mesa-host.sh
```

```bash
bash tools/mesa-ios15.sh
```

```bash
bash userland/OP2Metal/build-ios15.sh
```

```bash
bash userland/op2audio/build-ios15.sh
```

```bash
bash userland/op2video/build-ffmpeg.sh && bash userland/op2video/build.sh
```

The first two download and build Mesa, which takes a while. The third makes the Metal bundle, the fourth a silent sound
device that iOS needs, the last the video and HEIC decoder.

## 3. Make the iOS volume

```bash
./setup.sh --install --no-boot --full-build
```

It asks for the IPSW, builds `out/ios15-userdata.dmg` (12 GB, asks for your Mac password) and then the kernel and the boot
image. It does not write to the phone.

## 4. Put it on the phone, once

Phone in TWRP. **This overwrites the data partition. There is no undo.**

```bash
python3 tools/flash_userdata.py out/ios15-userdata.dmg
```

Later changes go in file by file, with `tools/op2hfsw.py`. The video decoder is one of them, because step 3 does not include it:

```bash
python3 tools/op2hfsw.py --adb <serial> put out/op2video/libop2video.dylib /usr/local/lib/libop2video.dylib --mode 755
```

## 5. Boot

```bash
SERIAL=<serial> ./setup.sh
```

- The menu shows every setting, then asks before it boots.
- The lock screen takes about 90 seconds. The first boot takes much longer: iOS sets itself up and the driver compiles shaders.
- After the time limit the phone returns to TWRP. Then save the log: `SERIAL=<serial> bash tools/pull-log.sh`.

The settings in use now, and how to watch and control the phone during a boot: [handover, section 3](HANDOVER-IOS15.md#3-a-test-round).

## 6. When something goes wrong

| What you see | What to do |
|---|---|
| The phone hangs | Wait for the time limit. It resets into TWRP |
| `adb devices` is empty | `adb kill-server`, then `adb start-server`. Replug the cable if the Mac sees no USB device |
| No `/dev/cu.usbmodem*` during a boot | Allow the accessory when macOS asks, or replug |
| The build says the command line is too long | Drop a setting. The old image is still in `out/`, so do not boot it by mistake |
| You want Android back | [RESTORE.md](RESTORE.md) |
