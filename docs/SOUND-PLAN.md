# Sound on the OnePlus 2: what is there and the plan

Written 16 December 2026 from a read-only look in TWRP, the phone's own device tree (`research/hardware/live.dts`),
Android's sound files, and public Linux sources. Step 1 is done (below); steps 2 and 3 work in our kernel (below). No sound from it yet.

## The path to the loudspeaker

    iOS app -> mediaserverd -> OP2NullAudio plug-in -> (missing) our kernel driver -> (missing) ADSP
            -> quaternary MI2S -> TFA9890 amplifier -> loudspeaker

The headphone jack, earpiece and microphones use another chip (WCD9330 over SLIMbus). They are a later project.

| Part | Facts | Source |
|---|---|---|
| Amplifier | NXP TFA9890, I2C address 0x36 on `i2c@f9967000` (pins GPIO 83/84, function 3), 100 kHz, reset GPIO 106 | device tree |
| Amplifier data | `tfa98xx.cnt`: patch, speaker model, music/voice presets for 48 kHz | Android system partition |
| Sample link | quaternary MI2S, GPIO 58-61 (57 = master clock), function 1; 48 kHz, 16 bit, stereo, bit clock 1.536 MHz | device tree, LineageOS `msm8994.c` |
| Link select register | 0xfe037000, value 0 = I2S | device tree, LineageOS `msm8994.c` |
| Sound processor | Qualcomm ADSP; firmware `adsp.mdt` + `adsp.b00`-`b15` on the `modem` partition (mounted at `/firmware` in TWRP) | phone |
| Its memory | 0x0ca00000, 31 MB; below iOS's RAM (starts at 0x10200000), so it is free | device tree, `tools/mkadt.py` |
| Starting it | TrustZone loads and checks it: service 2, image id 1; commands 1 (header), 2 (memory), 5 (start), 6 (stop) | Linux `qcom_scm.h` |
| Talking to it | shared memory at 0x06a00000, SMD edge 1, doorbell bit 8 at 0xf900d008, interrupt SPI 156; APR messages | device tree, Linux `apr.h` |
| Speaker port | AFE port 0x1006 (quaternary MI2S out) | Linux `q6afe.c` |

The SMD channel name is `apr_audio_svc` (seen open in TWRP, 8 kB each way).

## Reference test in TWRP (16 December, one tone)

* `echo 1 > /sys/kernel/boot_adsp/boot`: the ADSP loads at 0x0ca00000 and reports ready 0.22 s later. The sound card
  registers 0.6 s after the command.
* One second of 1 kHz at 5 % level, 48 kHz stereo, through `tinyplay` with only "QUAT_MI2S_RX Audio Mixer MultiMedia1"
  switched on: exit code 0, stream running, no ADSP crash. **The user heard it.** Use a lower tone with a warning next time.
* Amplifier registers (status 0x00, control 0x09, calibration 0x80):

  | | 0x00 | 0x09 | 0x80 |
  |---|---|---|---|
  | asleep, before | 0bdd | 824d | 0000 |
  | playing | d05f | 827c | 0003 |
  | 6 s after | 025d | 8265 | 0003 |

  0x80 = 3 means calibrated once. It and its neighbours read 0 until the amplifier has been woken the first time.
* Kernel messages, mixer list and the register reader are in `out/sound/` (not in git).
* Setup: `tfa98xx.cnt` copied to `/etc/firmware/` (TWRP's memory) before starting, `system` mounted read-only at `/system`.

## What we already have

* The plug-in `userland/op2audio/OP2NullAudio.c` is loaded by mediaserverd on iOS 15 (seen in the 18:20 log). It offers
  48 kHz stereo and throws the samples away.
* `bsd/dev/op2_rpm.c` already speaks SMD over the same shared memory (to the RPM). The ADSP needs the same thing on
  another channel.
* `OP2I2C.cpp` drives the same kind of I2C controller for touch. `OP2GPU.cpp` already calls TrustZone.

## Steps

1. **Done: reference test in TWRP** (no iOS, no partition write): TWRP's kernel has the whole Android sound driver. Start the
   ADSP (`/sys/kernel/boot_adsp/boot`), wait for the sound card, play a short quiet tone with Android's `tinyplay`.
   This proves the phone's parts work and gives a log to compare ours with.
2. **Done: amplifier over I2C in our kernel:** read the revision register (0x03, expected 0x80). Read only.
3. **Done: start the ADSP from our kernel**, wait for its "ready" signal, list its channels.
4. **Tone from the kernel:** APR messages for the port, the clock and a stream; then switch the amplifier on.
5. **iOS sound:** hand the plug-in's samples to the kernel driver, take the time from the ADSP, add volume.
6. Later: the amplifier's own speaker protection, headphones, microphones.

### Steps 2 and 3 in our kernel: work (image `adsp-start`, 18:56 boot, 16 December)

* ADSP: header accepted at +216 ms, firmware copied at +638 ms, started at +740 ms, `apr_audio_svc` there at +820 ms.
  All 8 channels wait for us ("its side 1" = opening). iOS kept running; the user powered off cleanly a minute later.
* Amplifier: revision 0x0080, status 0x025d, over our own I2C code.
* The "ready" flag word stays empty: the ADSP only fills it after our side sets up its half (SMP2P), not done yet. The
  text "SFR Init: wdog or kernel error suspected." stood in the crash-text item. Probably the ADSP's start value, not a
  crash; compare with TWRP.
* Not shown yet: that the ADSP answers messages.

How it works:

* `bsd/dev/op2_adsp.c`: 25 s after iOS first draws its screen it syncs the disk, reads `/image/adsp.*` from the `modem`
  partition (read only, `op2_fat16.h`; same files as a copy made in TWRP, checked with `tools/fat16-test.c`), and goes
  through Android's order: power vote, crypto clock, TrustZone header check, memory, copy, start. Then it logs the
  "ready" flag and the channels for 10 s. Log lines: `OP2 ADSP:`; success = `result: ... apr_audio_svc present`.
* `OP2I2C.cpp` `ampProbe()`: reads the amplifier's revision (expected 0x0080) and status once at start, then turns its
  bus off again.
* Boot-arg `op2adsp=0` switches both off.
* Registers written for the first time: the RPM votes for VDD_CX (level 6 = Android's 7) and the crypto clock, the ADSP's
  memory, TrustZone service 2, the clock and pins (GPIO 83/84) of the amplifier's bus.
* The VDD_CX vote is left on for now. Android lowers it after "votes-done" (flag 4); costs some heat.

Live values from TWRP: flag word `slave-kernel` = 6 (2 ready + 4 votes done) in shared-memory item 443; channels to the
ADSP: IPCRTR, DIAG, DIAG_CNTL, sys_mon, fastrpcsmd-apps-dsp, **apr_audio_svc**, apr, apr_apps2.

### Steps 4 and 5: tone and iOS sound (image `sound2`, booted 16 December 19:30)

* 19:30 boot (image `sound2`): the 2 s test tone went through the ADSP to the amplifier without an error (610 buffers, 0
  failed, ran dry 0, amplifier status 0xd85f). **iOS itself never opened the device**: Flappy Bird silent. See step 6.

* 19:18 boot (image `sound`): the ADSP answered every command. No sound: **its answers have a header of 6 words, ours 5**
  (the length is in bits 4-7 of the first word), so each answer was read one word off and taken for a failure. It also
  said "not ready" (0) at first; `sound2` asks until it says 1. New iOS sound file on the phone since 19:17.

* `bsd/dev/op2_snd_core.h`: channel, messages, stream, loudspeaker protection. `tools/snd-test.c` runs it on the Mac against
  a pretend ADSP: tone 350 Hz, no gaps with blocks of 256 to 4096 frames, every command refused or unanswered, garbage.
* `bsd/dev/op2_audio.c`: the thread and `/dev/op2audio`. Stream and amplifier run only while something is written, and 4 s
  longer. 5 buffers of 10 ms. Log lines `OP2 SOUND:` (also in the kept log). Boot-arg `op2snd=0` = off.
* `OP2I2C.cpp` `op2_amp_on/off`: Linux's tfa989x sequence: the chip's own processor and booster off, checked by reading back
  before the output is switched on. The chip's permanent memory is never written.
* `userland/op2audio/OP2NullAudio.c`: passes iOS's samples to `/dev/op2audio`, reports 60 ms delay.
* Remote command `tone [ms]` (1000 to 5000): soft 350 Hz, half a second in and out. Warn the user first.
* **The ADSP may only read memory that TrustZone opened for it** (service 2, command 0xb). Android opens its `audio_heap`,
  0xdf400000 + 8 MB, at every start; so do we. iOS's RAM ends at 0xac000000, so nothing else uses it.
* Protection: mono, below 250 Hz cut twice, -12 dB, hard limit. Quieter than Android.

### Step 6: VirtualAudio back (on the phone since 16 December 19:49, works)

* 19:50 boot (image `sound2`): no crash. VirtualAudio took our device as the built-in speaker and set up software volume.
  A ringtone preview (2 x 12 s) and Safari's key clicks went to the amplifier: 4492 buffers, 0 failed, 0 frames skipped.
  Volume Down took the volume from 0.60 to 0.50. Peak 64 C.
* Flappy Bird stays silent for a reason of its own: it asks for `sounds/sfx_*.caf`, and the app on the phone has those files
  in its main folder, without a `sounds` folder. SpriteKit (`+[SKPlaySound _audioURLWithName:bundle:]`) then finds nothing.

* Apps reach a sound device only through Apple's `VirtualAudio.plugin` (routes, volume). It sits in
  `/Library/Audio/Plug-Ins/HAL.op2-off` since 2 December, because it crashed: it found no default device (`vdef`, +0x1b55c8).
* What its code (19G71) says: a device is known by its UID. `Speaker` gives the built-in speaker port; also known: `Codec`,
  `Voice`, `Actuator`, `Digital Mic`... Transport "built-in" alone gives nothing. Ours was called `OP2NullAudio_Device`.
* Its rules come from the phone model, `MGGetProductType()`: a lookup of the device tree's 20-byte `/product/product-id`.
  `tools/mkadt.py` leaves that out since 8 December, so the model is unknown. The iPhone 6s Plus is 0x0f16befd (its number 94).
* `userland/op2audio/virtualaudio/`: a small bundle for `HAL/VirtualAudio.plugin`. It loads Apple's unchanged file from
  `HAL.op2-off`, gives only that file the 6s Plus model, and writes its messages to the log (`OP2 GPU user: VA ...`, and
  `/private/var/tmp/op2va.log`). After two starts in one boot that did not last 60 s it stays out: silent, as before.
  Off by hand: delete the bundle's file, or create `/private/var/tmp/op2va.off`. Tests: `tools/va-shim-test.sh`,
  `tools/oslog-test.c`.
* `OP2NullAudio.c`: UID `Speaker`, no input streams, logs what is asked of it and missing.
* 2026-12-23: `Speaker` was rejected by `Device_Speaker_Aspen.cpp:589` (`TapStream is enabled by policy but not found`)
  and routes fell back to `pnul` (`Null_Device`). With the 6s Plus model `DeviceSupportsSiriBargeIn` is true, which turns
  on `expanseEnabled` (needs a tap/reference input stream on the speaker). The VA shim now also patches `MGGetBoolAnswer`
  (returns false only for `DeviceSupportsSiriBargeIn` and `DeviceSupportsStereoAudioRecording`) and
  `_os_feature_enabled_impl` (false only for `VirtualAudio`/`expanseEnabled`): TapStream policy off, our output-only
  device passes the check. All 6 imports land in `__got` (`imports changed 0x3f`).
* 2026-12-23 (later): with TapStream past, `Speaker` (ID 35) was created and its port `pspk` published, but every route to it
  failed with `AggregateDevice_Simple.cpp:95 PRECONDITION FAILURE` and fell back to `Null_Device` (`pnul`). Cause: model 94
  sets VA's policy word `0x674924` to 2, so its selector `0x29d0ac` returns 1 (SPP aggregate mode 1), which requires >= 1
  input stream on Speaker. The shim now runs VA's policy initialiser (`gBase + 0x4c548`) after `dlopen` and sets `0x674924`
  to 1: selector returns 0 (plain aggregate, mode 0, no input-stream requirement) and the effect fourcc is `sprt` (speaker)
  instead of `clsp` (speakerphone). `0x674938` stays non-zero so expanse stays off.
* Volume buttons (2026-12-23): sound routed, but VA threw `OutputVolumeControl_HAL_Common.cpp:834 EXCEPTION ... Volume Mode
  is HardwareOnly but physical device does not support HW volume` (`[volm/outp/0]`). VA's speaker VolumeMode is 0
  (`HardwareOnly`); its byte flag for "device supports HW volume" is `HasProperty('vdb#', 'outp', element)` on the
  physical device, and `'vdb#'` also returns the 16-byte `AudioValueRange` `{ min dB, max dB }`. With mode 0 and that flag
  set, VA skips its (empty here) DSP volume chain and calls `SetPropertyData`/`GetPropertyData` for `'vold'` (Float32 dB).
  `OP2NullAudio.c` now exposes `'vdb#'` (-60..0 dB), `'vold'` and `'volm'`, and multiplies samples by `10^(dB/20)` in
  `passOn` before writing `/dev/op2audio` (0 at -60 dB). Kernel's -12 dB / limiter protection is unchanged, and max 0 dB is
  the level already heard safely. Log: `speaker: volume ... dB (gain ...)`.
* Which of the two (UID or model) caused the old crash was not tested apart.
* VirtualAudio looks for its tunings under `iPhone7,1` (the model name in our device tree) and finds none: general sound only.

## Risks

* **The loudspeaker can be damaged.** The amplifier's built-in protection needs the data in `tfa98xx.cnt`. Linux's
  simple driver bypasses it. Until it is loaded: quiet levels only, boost off, short tones.
* **Never read `/sys/bus/i2c/devices/5-0036/calibra` in TWRP or Android.** In the LineageOS driver source, reading it
  resets the speaker calibration stored in the amplifier and measures again. No `cat` or `grep -r` over that folder.
* Normal playback with Android's driver writes to the amplifier's permanent memory only if its "calibrate once" bit is
  not set yet. It is set on this phone (read after the test tone).
* The driver asks for `tfa98xx.cnt` when the sound card appears, and starts the amplifier only after the sample clock runs.
* A wrong message to the ADSP can crash it. Whether that resets the phone is not known.
* Steps 2-4 write to hardware registers that this port has never touched: each needs the user's OK.

## Not known yet

* The topology ids for the ADM/ASM messages (the Linux header could not be read).
* Whether the power rails the ADSP needs are already on when our kernel runs.
* The exact interrupt and timing the plug-in should use for its clock.
