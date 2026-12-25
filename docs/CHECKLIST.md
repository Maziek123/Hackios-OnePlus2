# iOS 15 on the OnePlus 2: checklist

Status at a glance, **20 December 2026**. This is the written, linked version of the checklist kept beside the
[handover](HANDOVER-IOS15.md) and the [README](../README.md): every line points to the code or document that
covers it. Items still open are in the same order as the original to-do list (most important first).

## Works

- [x] **Screen and graphics** — 1080×1920 through OP2Metal and Mesa on the Adreno 430
  ([ARCTURUS-PORT.md](ARCTURUS-PORT.md), [HANDOVER §1](HANDOVER-IOS15.md#1-state)). SystemCheck was updated to
  **1.8 (build 58, `c71696e`)** on 23 December ([out/systemcheck/README.md](../out/systemcheck/README.md)).
- [x] **Touch** — Synaptics S3320 through `OP2I2C.cpp` / `OP2Digitizer.cpp`
  ([HANDOVER §5](HANDOVER-IOS15.md#5-what-is-in-the-kernel-all-on-ios15)).
- [x] **Brightness slider** — `AppleARMBacklight` service and the WLED4 brightness registers in
  `OP2Framebuffer.cpp` ([HANDOVER §7](HANDOVER-IOS15.md#7-what-was-learned-do-not-repeat)).
- [x] **Battery level and charging** — PMI8994 fuel gauge and charger as an `IOPMPowerSource`, in `OP2Battery.cpp`
  ([HANDOVER §5](HANDOVER-IOS15.md#5-what-is-in-the-kernel-all-on-ios15)).
- [x] **Storage: full 59 GB, fast writes** — volume grown with `tools/op2hfsgrow.py`; multi-block DMA writes in
  `bsd/dev/op2_emmc.c` (`op2_emmc_wdma=0` turns them off)
  ([HANDOVER, Start time](HANDOVER-IOS15.md#start-time-15-december)).
- [x] **Wi-Fi: joins by itself, internet in apps** — boot setting `wifi=12`; see
  [IOS15-WIFI.md](IOS15-WIFI.md) and [HANDOVER §1](HANDOVER-IOS15.md#1-state).
- [x] **HEIC wallpapers** — decoded by our own decoder in `userland/op2video`; can be set in Settings.
- [x] **TrollStore opens** — TrollStore 2.1.1 installed with `tools/op2addapp.py`; packaged in
  `ipa/TrollStore.ipa` ([LICENSE](../LICENSE)). Installing an IPA is still to be tested (below).
- [x] **Power and volume buttons** — PM8994 buttons read by `OP2Buttons.cpp`; see
  [HANDOVER §7](HANDOVER-IOS15.md#7-what-was-learned-do-not-repeat).
- [x] **Notification light** — `OP2Light.cpp` (`op2light=0` turns it off); see
  [HANDOVER §7](HANDOVER-IOS15.md#7-what-was-learned-do-not-repeat).
- [x] **Custom boot menu** — `shim/menu.c`, `shim/menu_hw.c`, saved choices with `tools/op2menu.py`; see
  [HANDOVER §5](HANDOVER-IOS15.md#5-what-is-in-the-kernel-all-on-ios15).
- [x] **Screen sleep: really turn the screen off** — `op2screenoff` in `OP2Framebuffer.cpp`; see
  [HANDOVER §7](HANDOVER-IOS15.md#7-what-was-learned-do-not-repeat).
- [x] **Faster start (boot menu → kernel → userspace → lock screen)** — 61 s (71 s including the 10 s boot-menu
  countdown) as of this checklist; the boot-menu delay is `op2menu=N` in `shim/menu.c`
  ([HANDOVER, Start time](HANDOVER-IOS15.md#start-time-15-december)).
- [x] **Sound** — works through the speaker (quiet; amplifier voltage booster off). The ADSP start leaves a shared
  VDD_CX vote at corner 6 that is never lowered after `votes-done` (costs heat). ~~One panel froze at ~3.5 min with sound
  and notification light on (iOS and GPU kept running at 54 fps); cause unproven, sound and light not tested apart.~~ (fixed)
  The audio path (ADSP + TFA9890 amplifier, `OP2NullAudio` / `VirtualAudio`) is described in
  [SOUND-PLAN.md](SOUND-PLAN.md) (speaker-protection risk there); the heat investigation is in
  [HANDOVER §7](HANDOVER-IOS15.md#7-what-was-learned-do-not-repeat).
- [x] **Edge swipes: Control Center, Notification Center, back swipe** — FromEdgeTip in `OP2Digitizer.cpp`
  (`op2edge=<px>`); see [HANDOVER, Findings of 17 December](HANDOVER-IOS15.md#findings-of-17-december-tried-on-the-phone-only-where-it-says-so).
- [x] **SSH** — root over USB with `op2ssh=1` (`userland/op2ssh/`); see
  [USB-CONSOLE-PLAN.md, SSH on iOS 15](USB-CONSOLE-PLAN.md#ssh-on-ios-15-works-17-december-2026-1635-boot-snapshot-ssh1).
- [x] **Clock chip and time zone** — checked by 20 December. The PM8994 RTC counter is read only (`OP2Battery.cpp`);
  `bsd/dev/op2_clock.c` saves the offset in `/private/var/db/op2clock` and restores it on boot, so after the
  first Wi-Fi time sync the clock keeps advancing across reboots (`op2clock=0` turns it off). The time zone was
  set to the Mac's (`/private/var/db/timezone/localtime`); see
  [HANDOVER §5](HANDOVER-IOS15.md#5-what-is-in-the-kernel-all-on-ios15) and
  [Findings of 17 December](HANDOVER-IOS15.md#findings-of-17-december-tried-on-the-phone-only-where-it-says-so).
- [x] **OnePlus 2 own alert slider:** Top - normal, middle - silent mode on, bottom - focus mode on.

## To do, most important first

- [ ] **Fingerprint:** because why not? + fits as iphone 6s plus have touch id
- [ ] **Wi-Fi leftovers: switch, forget a network, other networks, speed** — see
  [IOS15-WIFI.md, what iOS 15 userland still needs](IOS15-WIFI.md#what-ios-15-userland-still-needs).
- [ ] **TrollStore: test installing an app** — packaged in `ipa/TrollStore.ipa`; installing an IPA is untested
  ([HANDOVER §4](HANDOVER-IOS15.md#4-tools)).
- [ ] **Keychain: real password protection** — `OP2KeyStore.cpp` now stores class keys, but with a constant mask
  and no protection ([IOS15-WIFI.md](IOS15-WIFI.md#what-ios-15-userland-still-needs)). https://github.com/UniXNU/AppleAuthStore <- Planning to use this
- [ ] **Mobile network and calls (maybe)** — not started; cellular is still missing
  ([HANDOVER §1](HANDOVER-IOS15.md#1-state)).
- [ ] **Camera** — not started (`docs/HANDOVER-IOS15.md`, "Missing").
- [ ] **Bluetooth** — QCA6174 BT is listed as not ported to iOS 15 ([IOS15-DRIVERS.md](IOS15-DRIVERS.md)).
- [ ] **fix photos service crash** — `assetsd` crashes at start because it is refused access to the photos
  ([HANDOVER §8](HANDOVER-IOS15.md#8-next-steps)).
- [ ] **Steady 60 fps (best average 57)** — speed work and open limits are in
  [ARCTURUS-PORT.md](ARCTURUS-PORT.md); latest notes in
  [HANDOVER §8](HANDOVER-IOS15.md#8-next-steps).
- [ ] **Vibration** — not started.
- [ ] **GPS** — not started.
- [ ] **Motion sensors** — not started.
- [x] **Flashlight** — works on OnePlus 2: Control Center torch button and brightness slider turn the QPNP flash LED
  on/off and set brightness (25 December). Kernel driver `/dev/op2torch` (`bsd/dev/op2_torch.c`, default max 180 s on)
  plus `libop2video.dylib` hooks (`userland/op2video/op2torchhook.m`) in SpringBoard (`AVFlashlight hasFlashlight`) and
  `mediaserverd` (`FigFlashlight` callers get an `OP2TorchVendor` via `BWFigCaptureDeviceVendor`).
  Requires `FlashlightModule.bundle/Info.plist` `UIRequiredDeviceCapabilities` removed on rootfs (MobileGestalt
  `camera-flash` is 0 without camera). Camera itself is still not ported.
- [ ] **App Library background** — the black background was fixed on 17 December; the blur is still lighter than
  on an iPhone ([ARCTURUS-PORT.md](ARCTURUS-PORT.md#app-library-background-fixed-17-december-2026)).
- [ ] **Wallpaper colours and previews** — the two Settings > Wallpaper previews are grey; the colour workaround
  is `tools/colorboxes.py` ([HANDOVER §8](HANDOVER-IOS15.md#8-next-steps)).
- [ ] **Maps widget** — shows only its background ([HANDOVER §8](HANDOVER-IOS15.md#8-next-steps)).
- [ ] **The 4 fast processor cores** — the Cortex-A57s: one ran once on 19 December, parked off by default
  (`op2big=0`); see
  [ARCTURUS-PORT.md, The big cores](ARCTURUS-PORT.md#the-big-cores-19-december-afternoon-parked-op2big-off-by-default).
- [ ] **The phone's own Home key (blocked by the security chip)** — the FPC1150 line stays latched; only TrustZone
  can clear it ([HANDOVER §8](HANDOVER-IOS15.md#8-next-steps)).
- [ ] **Clean-up: remove the extra logging files from the phone** — not started.

## See also

- [HANDOVER-IOS15.md](HANDOVER-IOS15.md) — full state, rules, tools and next steps.
- [SCREENSHOTS.md](SCREENSHOTS.md) — what it looks like.
- [../README.md](../README.md) — project overview.
