# Wi-Fi on iOS 15 (QCA6174): the port of main's driver

State of 14 December 2026. **Built, never booted.** Nothing here has run on the phone yet.

The iOS 12 port (branch `main`, its `docs/WIFI.md`) brought the QCA6174 up step by step and Safari used it. This is
that driver in the iOS 15 kernel, with the same steps, registers, values and timings. What changed is listed below,
and so is what iOS 15 userland still needs before Safari can use `wl0`.

## Files

| File | Lines | From main | Change for iOS 15 |
|---|---|---|---|
| `iokit/Kernel/arm/OP2Wifi.cpp` | ~1450 | power, PCIe RC1, chip registers | started by an IOService (below); Bluetooth part compiled out (`OP2_WIFI_BT 0`) |
| `iokit/Kernel/arm/OP2Ath10k.cpp` | 5949 | copy engines, firmware, WMI/HTT, scan, join, WPA2, DHCP, manager | none |
| `iokit/Kernel/arm/OP2Wifid.cpp` | 76 | `wlan` node, IO80211Controller and IO80211Interface stand-ins (`wifi=12`, or `op2wifid=2`) | none |
| `iokit/Kernel/arm/op2_ath10k.h` | 52 | shared declarations | comments |
| `bsd/dev/op2_a80211.c` | ~500 | answers Apple's `wifid` on `wl0` (new on iOS 15) | none |
| `bsd/dev/op2_wlan.c` | ~460 | `wl0` (ifnet), sysctls `net.op2wlan*` | `op2_shell_status()` added (main had it in `op2_shell_sync.c`, not ported) |
| `iokit/KernelConfigTables.cpp` | +7 | | `OP2Wifi` on `IOResources` |
| `iokit/conf/files.arm64`, `bsd/conf/files` | +4 | | the four files |
| `tools/build-ios15.sh`, `tools/gen-wifi-fw.py` | | | the firmware header is generated before each MSM8994 build, into the xnu-8020 tree |

The first commit of the port copies main's files byte for byte, the second has every change: `git diff` between them
is the whole port.

### API changes needed

Fewer than `IOS15-DRIVERS.md` expected. The driver allocates nothing with `kalloc`/`zalloc` and takes no locks of its
own; it runs in one polled kernel thread.

- `IOMallocContiguous(size, 4096, &phys)`: still in xnu-8020 (an `IOBufferMemoryDescriptor` with a physical mask
  below 4 GB, page-granular). OP2GPU.cpp uses it the same way on iOS 15.
- `ml_io_map_wcomb(phys)` of that RAM for the non-cacheable DMA view: in xnu-8020 `pmap_enter` takes the WIMG bits
  the caller gives for managed pages too, as xnu-4903 did. Kernel pages are 16 KB here (4 KB on main): the
  allocations are page-sized anyway, so the non-cacheable view covers only the driver's own pages.
- `ml_io_map` of 4 KB register windows maps the surrounding 16 KB page; only the same registers are accessed.
- ifnet/mbuf/socket/sysctl calls in `op2_wlan.c`: unchanged, as in `op2_usb.c`'s `ue0`. `proc_iterate` and
  `proc_name` for `op2_shell_status()` exist in xnu-8020 with main's signatures.
- `read_random`, `kernel_thread_start`, `IOSleep`, `clock_get_uptime`: unchanged.
- The start: main called `op2_wifi_start()` from `op2_snapshot.c`, which is not on ios15. Here the `OP2Wifi`
  IOService (matched on `IOResources`, like OP2Battery) calls it. Its `start()` fails when Wi-Fi is not armed, so
  without the boot-arg it leaves nothing in the registry.

## Boot-arg

`wifi=N`, **default 0 = off**: nothing touches the hardware. Same numbers as main:

| `wifi=` | Runs (each also runs the ones above it, stops at the first failure) |
|---|---|
| 1 | read-only probe: pins, PMIC supplies, PCIe clocks |
| 2 | step 1: chip power, PCIe link (`168c:003e`) |
| 3 | step 2a: BAR0, chip ID |
| 4 | step 2b: DMA, boot loader (BMI) |
| 5 | step 2c: firmware download and boot (needs the firmware built in) |
| 6 | step 3: HTC/WMI/HTT, MAC address |
| 7 | step 4: listen-only scan (the log lists the networks heard) |
| 8-10 | join, WPA2, DHCP + ping (need `firmware/qca6174/wifi-network.txt`) |
| 11 | `wl0` for iOS with the lease, stays connected |
| 12 | steps 1-4, then the Wi-Fi manager driven by op2netd |

From `wifi=10` up the test-only waits are skipped (15 December, booted, no join tried yet): no router pings in step 7, and
step 6 listens 1.2 s instead of 5 s. `wifi=9` keeps the 5 s. No step is left out: each one needs the one before.

`wifi=12` adds 8 bytes. With the 14 December command line (`--extra "gpu_wc=6 op2remote=1 op2caport=1"`) the line
is 237 bytes, 244 with `wifi=12`: under the 250 limit, 5 bytes left. `op2wifid=2` (11 bytes) does not fit without
dropping something.

`bt=N` is ignored on iOS 15 (one log line says so).

The thread waits 120 s after IOKit matches `OP2Wifi` (a few seconds into the boot), so Wi-Fi starts at about 125 s,
after the lock screen (about 90 s).

## Firmware (not in git)

As on main: `firmware/qca6174/firmware-6.bin` (linux-firmware, `ath10k/QCA6174/hw3.0`) and `bdwlan30.bin` (the
phone's own board data). The folder is in `.gitignore`, and so are the generated headers
`xnu/xnu-8020.140.41/iokit/Kernel/arm/op2_wifi_fw.h` and `op2_wifi_net.h`. `tools/build-ios15.sh` runs
`tools/gen-wifi-fw.py` before every MSM8994 build and prints `[wifi-fw] embedding firmware WLAN.RM.4.4.1-00309-...`.
Without the files the kernel still builds, and `wifi=5` and up report that no firmware is built in.
`OP2_WIFI_FW_DIR=<dir>` reads them from another folder (a worktree has no `firmware/`).

`firmware/qca6174/wifi-network.txt` (name, then password) is optional and only for `wifi=8` to `11` and the
manager's first join. It builds the network's key into the image: do not share such an image.

## Hardware it touches

Only with `wifi=2` and up. All of it is main's sequence, unchanged (taken by main from the OnePlus kernel's
`cnss.c` and `pci-msm.c`). `wifi=1` only reads.

| What | Where | Access |
|---|---|---|
| TLMM GPIO 35 (PCIe PERST) | 0xfd510000 + 0x1000 + 35*0x10 | output low, then high |
| TLMM GPIO 112 (bootstrap), 113 (WLAN_EN) | same block | output high, 16 mA |
| TLMM GPIO 37 (WAKE), 120, 121, 122, 124 (antenna switch) | same block | read only |
| PM8994 GPIO 9 (`bt_vreg`, the chip's vdd-wlan) | SPMI SID 0, 0xC800 + 0x40/0x45/0x46 | digital out high (through OP2Battery's SPMI lock) |
| PM8994 L30 (vdd-wlan-xtal) | RPM `ldoa` 30 | 1.8 V, enable |
| PM8994 L12 (PCIe vreg-1.8) | RPM `ldoa` 12 | 1.8 V, 14 mA, enable |
| PM8994 L28 (PCIe vreg-0.9) | RPM `ldoa` 28 | 1.0 V, 40 mA, enable (as the OnePlus kernel runs it) |
| PM8994 L12/L28/L30 status | SPMI SID 0, 0x4B00/0x5B00/0x5D00 | read only |
| RPM `clka` 8 (ln_bb_clk, PCIe 19.2 MHz reference) | RPM | enable |
| GCC PCIe 1 GDSC, AHB/AXI/aux/pipe clocks, aux and pipe RCGs, PHY BCRs, PHY LDO | 0xfc400000 + 0x1B44..0x1B98, 0x1E04 | power on, clocks on, resets pulsed |
| SCM `restore_sec_cfg(12)` | TrustZone call 0x02000C02 | once, result logged |
| PCIe 1 PARF | 0xfc528000 (+0x000, 0x040, 0x168, 0x1B0) | controller set-up, LTSSM enable |
| PCIe 1 QMP PHY | 0xfc52e000 | the 47-value init table of `pci-msm.c` |
| PCIe 1 DBI/ELBI (root port) | 0xf8800000 | bus numbers, memory window, command (memory; bus master during 2b-8, off at the end), iATU region 0, max read size |
| QCA6174 config space | 0xf8801000 (iATU CFG0) | BAR0 = 0xf8a00000, command, ASPM off |
| QCA6174 BAR0 (chip's own registers) | 0xf8a00000, 2 MB | SoC wake, interrupt enable/clear (no interrupt reaches the phone: INTx disabled), copy engines, firmware RAM window, CPU interrupt; through BMI the chip's PLL registers (48 MHz crystal) |
| Phone RAM for DMA | 128 KB + 256 KB (+ firmware host memory if asked) from `IOMallocContiguous` below 4 GB | the chip reads and writes it; never freed |

Not touched: the MDP SMMU (0xfd9cc000), any CPU voltage or clock, the Bluetooth UART and its clocks (compiled out),
PM8994 GPIO 19. No interrupt is registered: the driver polls.

## What iOS 15 userland still needs

Facts from main's iOS 12 work, and what could be checked here without the phone:

1. **A publisher for configd.** With `wl0` up and an address, iOS 12 sent almost nothing and Safari said "not
   connected" until something wrote the `State:/Network/Service/op2wifi/IPv4` and `/DNS` keys into configd
   (`SCDynamicStoreSetMultiple`): op2netd, `userland/op2shell/op2_publish.h`. iOS 15's shared cache
   (`out/ios15-cache`) still has `SCDynamicStoreCreate`, `SCDynamicStoreSetMultiple` and `State:/Network/Service/`,
   so the same keys are expected to work; not tried.
2. **op2netd on the phone.** `out/op2netd/op2netd` is the iOS 12 build (arm64, minos 12.0, ad-hoc signed). On main the
   kernel wrote it to `/usr/sbin/op2netd` at boot and ran it in place of `/usr/sbin/wifid` (`bsd/kern/op2_shell_sync.c`,
   a hook in `kern_exec.c`). **Neither is ported:** the kernel writing to the iOS volume would be a write to the phone
   on every boot. The way here: put the file with `tools/op2hfsw.py --adb <serial> put out/op2netd/op2netd
   /usr/sbin/op2netd --mode 755` (one write, the user's OK first), then start it. How it gets started on iOS 15 is
   open: a launchd job (`tools/op2shell-job.plist` is the pattern) in a folder iOS 15's launchd reads, or the exec
   redirect ported. Neither checked on iOS 15. It may need rebuilding with the iOS 15 SDK; `op2_amfi.c` marks signed
   code as platform, so an ad-hoc signature is expected to be enough, as for the GPU driver files.
3. **The Wi-Fi page** (`wifi=12`): op2netd serves `http://127.0.0.1:8080` and talks to the kernel through
   `net.op2wlan_cmd` / `_scan` / `_state` (all ported). Untried on iOS 15.
4. **First blocker for Settings (found 15 December): launchd never starts `wifid`.** Its job
   (`com.apple.wifid.plist`) has `_LimitLoadToDeviceTree` = `wlan` or `marconi-wifi`, and our device tree
   (`tools/mkadt.py`) has neither, so every client logs "bootstrap_look_up of WiFiManager server failed". A `wlan` node is
   the first step; after it `wifid` will want the 802.11 driver interface below.
   **Booted 15 December 18:04** (snapshot `wifid-hookup`, `wifi=12`): the kernel adds `/arm-io/wlan` at start
   (`OP2Wifid.cpp op2_wifi_dt_wlan`) and launchd starts `wifid`. No freeze, lock screen at the usual time, peak 50 C.
   `wifid` finds `wl0`, then stops: "WiFiDeviceCreate: Error: IOServiceGetMatchingService failed" (no
   `IO80211Controller` service). Settings > Wi-Fi opens, the switch is grey. One request came: type 12.
   **Booted 15 December 18:28** (snapshot `wifid-answers`): **Settings > Wi-Fi works as a list**: switch on, all 5 nearby
   networks with signal and lock. An `IO80211Controller` stand-in is the interface's parent, and `bsd/dev/op2_a80211.c`
   answers `wifid` on `wl0`. Each scan `wifid` asked for was run and read back (10 logged at the last look). No freeze,
   peak 52 C, reset by the 480 s deadline. Open points:
   - **Slow start, explained:** `wifid` (and everyone who calls `SCNetworkInterfaceCopyAll`) waits until configd's
     InterfaceNamer knows the interfaces. It needs a service `IONetworkStack`, which this kernel lacks, so it waits for its
     300 s timeout (`WaitStackTimeout`; measured 300.00 s, until 325 s after the kernel started). Found with the
     `OP2 TSTACK wifid` lines (`op2_psnap.c op2_psnap_task`) and configd's code.
   - The switch was not tried.
   - Set 51 (country) is version + code, 8 bytes; that boot stored it wrongly (fixed in `wifid-join`).
   - Refused without visible harm: Get 6, 8, 18, 57, 96, 115, 254; Set 25, 383.

   **Booted 15 December 18:54** (snapshot `wifid-join`): **a WPA2 network was joined from Settings**, password typed on the
   phone: handshake, DHCP lease, and the phone answered ARP from the Mac (ping from the Mac: no reply). Set 20 goes to the
   manager (`op2_a80211_take_join`, steps 5-8 with the driver's own DHCP); once `wl0` is up `wifid` gets events 2, 3, 4
   (link up) and 9 (join done). A failed join sends event 9 with -3924 (wrong key), -3905 (not heard) or -3906 (not tried
   on the phone). Set 22 and the switch disconnect; the radio stays on. WEP, WPA3-only and company logins are refused.
   Settings saved the network under My Networks but showed no check mark: `wifid` reads the current network with
   request 103, which was refused.
   **Booted 15 December 19:39** (snapshot `wifid-current`): request 103 (one scan result for the connected access point) and
   an `IONetworkStack` stand-in (`OP2Wifid.cpp`). The 300 s wait is gone: `wifid` scanned within two minutes, the Wi-Fi page
   was open at three. After the join Settings and SpringBoard know the current network and the phone answers ping from the
   Mac, but Settings shows a **spinner instead of the check mark**: probably because no IP service exists for `wl0`.
   `wifid` also tried to **join by itself** at start and failed only because the password was not in the keychain (-25300).
   **Why the password is lost:** not the full disk (it was lost again on the 59 GB volume, 19:58 boot). `OP2KeyStore.cpp`
   answered key wrap and unwrap (selectors 10, 11) with "done" but gave no key back: the keychain held six all-zero class
   keys. Fixed in snapshot `keystore-wrap` (booted 20:11, six real class keys stored): keys are stored with a mark and a constant mask (no
   protection), old blanks answer `kIOReturnError`, which makes `securityd` create new class keys. The password was
   typed once more there; at the next boot `wifid` **joined by itself**, about 2.5 minutes after the start.
   **For internet in apps and the check mark** (booted 20:23, snapshot `network-fast-writes`; not enough yet): configd and
   `SCNetworkInterfaceCopyAll` only know services of class `IONetworkInterface` (type 6, Wi-Fi when the provider is an
   `IO80211Controller`), so `IO80211Interface` now has that parent and those properties (`OP2Wifid.cpp`); `wl0` has bpf,
   which IPConfiguration's DHCP uses, and sends link on/off events (`op2_wlan.c`). The driver's own DHCP still runs first.
   Result: configd lists `wl0` as built-in Wi-Fi (`NetworkInterfaces.plist`), but `preferences.plist` has no network set.
   iOS makes the first set once, early in the start, when `wl0` does not exist yet; `wifid` only adds its service to
   existing sets (`InsertWiFiServiceToNetworkSetsIfNotPresent: commitChanges 0`). `tools/op2netprefs.py` writes that set
   and service into the file (on the phone since 20:41).
   **Booted 20:41 with that set:** `wifid` joins by itself, IPConfiguration and IPMonitor run on `wl0` and see the SSID,
   but "wl0 link ACTIVE" never comes: no DHCP, no address, no check mark. Cause: our `SIOCGIFMEDIA` answer had
   `ifm_count` 0, and both configd and IPConfiguration ignore `ifm_status` then. `op2_wlan.c` now reports one media type
   (snapshot `link-count`).
   **Booted 20:55, it works:** "wl0 link ACTIVE", iOS's own DHCP binds in 10 s, check mark, address and router in Settings,
   Wi-Fi symbol in the status bar, google.com loads in Safari, and the clock sets itself from the internet (time zone
   still US Pacific). iOS left the network once by itself, 28 s after the first join: its private-address check ("quick
   probe") ends in `WiFiDeviceManagerDisassociate`; it rejoined 20 s later and stayed. Not tested: the switch, forgetting a
   network, other networks, speed, long use. To read IPConfiguration's messages, `log show` needs a text file made from
   the bundle's program: the phone has none for it.
   The Wi-Fi switch is gray until `wl0` exists, about two minutes after the start.

   Requests (read from `wifid`'s code; 12, 19, 106, 207, 27, 10 and 11 were used in that boot): ioctl `0xc02869c9` Get /
   `0x802869c8` Set, name[16], type, value, length, 4 bytes, data address.

   | Type | Data |
   |---|---|
   | 12 capabilities | 12 bytes of bits; an error makes `wifid` look for `IO80211SkywalkInterface` and give up |
   | 19 power | version, radio count, state per radio (24 bytes) |
   | 106 signal limits | version, min, max, threshold |
   | 27 channels | version, count, then version/channel/flags each (1560 bytes) |
   | 207 hardware channels | 2064 bytes: count at 12, channel at 270, indoor 398, DFS 526, passive 654, flags 1552 |
   | 10 scan (Set, 2184 bytes) | then `wifid` waits for kernel event 10 (vendor 1, class 6, subclass 1; data = name[16]) |
   | 11 scan result | 1164 bytes per network, elements at 140; EIO after the last |
   | 20 join (Set) | 580 bytes: mode 4 (2 = normal), auth 6 and 8 (8 = WPA2-PSK), name length 12, name 16, BSSID 48, key length 60, key type 64 (6 = 32-byte key), key 72 |
   | 21 join status | value field: 0xffff joining, 1 joined, 2 failed, 9 timeout, 21 wrong key |
   | 22 disconnect (Set) | no data |
   | 103 current network | as 11, for the connected access point |
   | event 4 link | 32 bytes: down 0, signal 4, involuntary 16, reason 20 |
   | event 9 join done | 4 bytes: 0 or a negative error |
   | 4 channel, 9 BSSID, 1 SSID, 16/17 signal/noise | 16, 6, 32, 52 bytes; ENXIO while not connected |

5. **The status-bar icon and Settings' Wi-Fi switch** come from Apple's `wifid` and the MobileWiFi/WiFiManager
   frameworks, so both wait for item 4. On iOS 12 the same stand-in (`op2wifid=2`) froze a boot once; on iOS 15 the
   first boot with it did not freeze. Safari can use Wi-Fi without `wifid` once op2netd brings `wl0` up, as on iOS 12.

## Test plan (main session, one image)

Build once in the main checkout after merging this branch (the firmware is in `firmware/qca6174/` there):

```bash
./setup.sh --full-build --no-boot --yes --cpus 3 --deadline 480 --no-xfer --metal 3 --no-startup-debug \
  --psnap default --psnap1 default --extra "gpu_wc=6 op2remote=1 op2caport=1 wifi=7"
```

Check for `[wifi-fw] embedding firmware WLAN.RM.4.4.1-00309` in the output. Then the usual round (snapshot, boot,
`op2remote.py record`, pull the log). Other `wifi=` levels need no kernel rebuild: leave out `--full-build`.

1. **Boot 0, `wifi` left out** (same kernel). Must behave exactly as the last good boot: the driver is built in but
   idle. Log: no `OP2 WIFI` line at all.
2. **Boot 1, `wifi=7`** (steps 1-4, chip listens only, then idles). Expected lines (`grep -a 'OP2 WIFI'`):
   - `OP2 WIFI: armed, wifi=7 bt=0, runs 120 s from now` early in the boot;
   - at ~125 s: `mode 7 (steps 1-3 + 4 (listen-only scan))`, the pin/PMIC dump, `RPM L30 ... acked`, `RPM L12`,
     `RPM L28`, `SCM restore_sec_cfg(12): rc 0`, `RESULT: PASS: endpoint id 168c:003e class/rev 02800032`;
   - `STEP 2a PASS: chip id 00342aff (rev 10 ...)`, `STEP 2b PASS`, `STEP 2c PASS` (HTC ready),
     `STEP 3 PASS` (WMI ready with the MAC), `STEP 4 PASS` with a list of networks;
   - then `RESULT (repeat): ...` every 60 s.
   If one step fails, the next boot uses the number of the last step that passed (e.g. `wifi=2`), as main did.
3. **Boot 2, `wifi=12`**: the same, then `Wi-Fi manager up`, `op2netd's page: ...`, `mgr: manager: scanning/idle`
   every 30 s. Without op2netd nothing joins; that is expected.
4. **Data without iOS**: put a hotspot in `firmware/qca6174/wifi-network.txt`, rebuild the kernel (`--full-build`, the
   key is built in), boot with `wifi=10`: `STEP 7 PASS` with a DHCP lease and 3 pings. Then `wifi=11`:
   `STEP 8 PASS: wl0 up ...` and the `wl0 up N s:` lines; `op2shell: iOS 15 kernel: ... op2netd NOT running` is
   expected until op2netd is installed (userland item 2).

What could go wrong, and the way back:

- **A hang or panic around 125 s**: the deadline resets into TWRP. Boot the last good image again (no `wifi`), then
  try `wifi=1` (read-only) and `wifi=2` to find the step.
- **RPM not acked** (`FAIL: RPM did not ack L30`): the GPU or the CPU boost thread may hold the RPM channel; main saw
  this only as a start-up race. Nothing was switched on: retry once.
- **SPMI read fails** (`is OP2Battery running?`): OP2Battery did not start; nothing powered.
- **Heat or frame rate**: the scan and the connected loop poll (20 ms idle, 1-3 ms connected). Compare the THERM
  and FB lines with the last good boot; `wifi` off is the way back.
- **The chip stays powered** after a failing step until the reset. That is as on main.
- Everything is behind the boot-arg: leaving `wifi` out is a full back-out without rebuilding. To remove the code,
  revert the port commits (the files listed above).
