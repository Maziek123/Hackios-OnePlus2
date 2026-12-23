# iOS 15 on the OnePlus 2: context for Claude Code

Branch `ios15`. iOS 15.6 (19G71) on xnu-8020.140.41, OnePlus 2 (MSM8994, Adreno 430).

- **Read first:** `docs/HANDOVER-IOS15.md` (state, test round, tools, lessons, next steps), and `docs/CHECKLIST.md`
  (works / to do at a glance, linked to the details).
- **Speed and graphics:** `docs/ARCTURUS-PORT.md`.
- `oldios15` = this branch before the clean-up of 2026-12-14. `main` = the iOS 12 port: leave it alone from here.

## Hard safety rules

- Never `fastboot flash`. Boot only with `fastboot boot`, through `tools/boot-daily.sh` or `setup.sh`.
- Keep the recovery (BCB) cookie armed, so every reset lands in TWRP. Both scripts do it.
- Every boot image needs `op2_deadline`. It is the only way out of a hang: the hardware watchdog strands the phone.
- Volume and Power buttons are broken on our unit. Never rely on them.
- CPU voltage never above the stock values (APC0 1.145 V). Above 70 C the CPU stays below 800 MHz.
- Never write the whole userdata partition: it holds the iOS 15 install. Single files only, with `tools/op2hfsw.py`.
- Ask before each boot and before each write to the phone. One yes covers one action.
- Never patch or inject code into SpringBoard.
- Wi-Fi, shell and phone tools here are from iOS 12 and untried on iOS 15 (handover, section 4). The other iOS 12 tools are on
  `main` and `oldios15`. Never run their `rootfs-journal.sh`: it overwrites iOS 15.

## Working rules

- Back up a source file before editing it: `kernel-backup/<change>/pre/`. After restoring one, `touch` it, or make skips it.
- One kernel change per boot. If a boot gets worse, offer the last good image before chasing the problem.
- Snapshot every tested image: `tools/snapshot.sh <label> "what changed"`.
- No serial, e-mail, Wi-Fi name, MAC or home path in tracked files. Scripts take `SERIAL=<serial>`; docs write `<serial>`.
- No Apple binaries, Wi-Fi firmware or logs in git. Commit and push only when asked.
- New hardware register writes need the user's OK. The MDP SMMU's global space (0xfd9cc000) must not be read.
- `gpu_wc=3` and `gpu_clean=0` hang the GPU.

## Build

- Kernel and image: `./setup.sh --full-build --no-boot ...`, the full line is in the handover, section 3.
- Driver: `bash tools/mesa-ios15.sh` (op2mtl.dylib), `bash userland/OP2Metal/build-ios15.sh` (OP2Metal).
- The command line must stay under 250 bytes. The build refuses more and leaves the OLD image in `out/xnu-boot.img`.
- `printf`/`IOLog` with interrupts off panic xnu-8020: use `kprintf` there.

## Where things are

| Subject | Files |
|---|---|
| Our kernel drivers | `xnu/xnu-8020.140.41/iokit/Kernel/arm/OP2*.cpp`, `bsd/dev/op2_*.c`, `bsd/op2_hfs/` |
| Metal driver | `userland/OP2Metal/OP2Metal.m` (Metal API), `userland/op2mtl/op2mtl.c` (Mesa side), `tools/mesa-op2/*.patch` |
| OpenGL ES bridge | `userland/op2gles/` (EAGL bridge prototype) |
| Tested IPAs | `ipa/` (`SystemCheck.ipa` 1.8 build 58, `FlappyBird.ipa` 4.5, `TrollStore.ipa` 2.1.1), `ipa/licenses/`, root `LICENSE`, `out/systemcheck/` |
| Video and HEIC | `userland/op2video/` |
| Boot shim, device tree | `shim/`, `tools/mkadt.py` |
| Kept from iOS 12 for later | `userland/op2netd`, `op2shell`, `op2tools`, `op2gpu`, `tools/wifi-sim`, `docs/HANDOVER_KNOWLEDGE_BASE.md` |
| Remote control | `tools/op2remote.py`, kernel side `bsd/dev/op2_usb.c`, boot setting `op2remote=1` (also `watch`, `lines`, `mdp`, `stack NAME`: display and freeze checks) |
