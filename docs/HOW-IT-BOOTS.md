# How iOS 15 boots on the OnePlus 2

| Step | Runs | What it does |
|---|---|---|
| 1 | Qualcomm's bootloader | Loads `out/xnu-boot.img` into memory. Nothing is written to the phone |
| 2 | `shim/` | Unpacks the kernel, builds what XNU expects from an iPhone, jumps into it |
| 3 | XNU | Starts memory, interrupts, drivers, and mounts the iOS volume |
| 4 | launchd | Starts iOS's services, backboardd and SpringBoard |
| 5 | `op2_deadline` | After the time limit the kernel restarts the phone into TWRP |

---

## 1. Qualcomm's bootloader (LK)
- **Host Execution:** The developer or test harness issues `fastboot boot out/xnu-boot.img`. The boot image is pushed into DRAM without overwriting the on-flash `boot` partition.
- **Android Boot Header Parameters (Version 0):**
  - `page_size`: 4096 bytes
  - `kernel_addr`: `0x00080000` (512 KiB offset in physical RAM)
  - `ramdisk_addr`: `0x01000000` (LK relocates the initrd payload to `0x02000000`)
  - `tags_addr`: `0x00000100`
- **DTB Concatenation & Board Selection:**
  - Qualcomm's 64-bit Little Kernel reads 4 bytes at offset `0x2C` in the kernel binary to determine the offset of appended Device Tree Blobs (DTBs).
  - The build script (`shim/build.py`) calculates the exact padded size of `shim.bin` (aligned to 4 KB) and writes it into offset `0x2C`.
  - The stock OnePlus 2 multi-DTB blob (`dtbs.blob`) is concatenated immediately behind the shim.
  - LK detects magic `0xd00dfeed` at offset `0x2C`, selects the DTB matching `msm8994` hardware (`qcom,msm-id = <207 0x20001>`), appends `/chosen` properties (`linux,initrd-start` and `linux,initrd-end`), and places the DTB pointer in CPU register `x0`.
- **Handoff:** LK branches to `0x00080000` in AArch64 EL1 with `x0 = FDT_PA` (`0x01E00000`).

---

## 2. The shim (`shim/`)
The boot shim bridges the gap between Qualcomm's Linux/Android boot protocol and Apple's Darwin/XNU `boot_args` protocol.

1. **Stack & Recovery Cookie Setup (`shim/start.S`):**
   - Allocates a dedicated 64 KiB stack at `0x00078000`.
   - Immediately arms the Qualcomm IMEM restart reason register with the TWRP recovery cookie:
     ```asm
     ldr  x1, =0xfe87f65c        // Qualcomm IMEM restart reason address
     ldr  w2, =0x77665502        // RECOVERY_MODE cookie
     str  w2, [x1]
     ```
2. **Watchdog Management (`shim/main.c`):**
   - Disables the Snapdragon 810 hardware watchdog (`0xf9017000`) during early boot to prevent unrecoverable PMIC emergency shutdowns, relying instead on clean software panic resets.
3. **FDT Parsing (`shim/fdt.c`):**
   - Parses the flattened device tree passed in `x0` to locate the `OP2XNU01` payload in the ramdisk between `linux,initrd-start` (`0x02000000`) and `linux,initrd-end`.
4. **Mach-O Segment Relocation (`shim/loader.c`):**
   - Parses the 8 Mach-O segments contained in the `OP2XNU01` payload (`__TEXT`, `__DATA_CONST`, `__TEXT_EXEC`, `__LAST`, `__KLD`, `__DATA`, `__BOOTDATA`, `__LINKEDIT`).
   - Copies each segment into physical DRAM starting at `0x10200000` (`physBase`).
   - Places the serialized Apple Device Tree (ADT) immediately above the highest kernel segment.
   - Aligns to a 4 KB boundary and initializes Apple's `struct boot_args` after it.
5. **Console & Display Protection:**
   - Explicitly zeroes `ba->Video` (`v_baseAddr = 0`, `v_width = 0`, `v_height = 0`). This prevents XNU from allocating an 8 MB boot console surface over the physical Ramoops buffer at `0xAC0BE000`.
   - XNU switches cleanly to serial logging, directing `kprintf()` into the Ramoops ring buffer.
6. **Cache Invalidation & Kernel Handoff:**
   - Executes `dsb sy`, `ic iallu`, `isb sy`, loads `x0 = boot_args_pa`, and jumps to the kernel entry address `0x10200000`.

---

## 3. XNU

| Part | Where | Notes |
|---|---|---|
| Memory | `osfmk/arm64/`, `pexpert/pexpert/arm64/MSM8994.h` | 4 KB pages. Memory below `0x10200000` belongs to TrustZone and the modem and is never touched |
| Interrupts and timer | `OP2InterruptController`, `osfmk/arm64/sleh.c` | GICv2 at `0xf9000000` and `0xf9002000`, timer at 19.2 MHz |
| Device tree | `tools/mkadt.py`, `OP2PlatformExpert.cpp` | Made on the Mac, packed into the boot image |
| Other cores | `OP2CPU.cpp`, `osfmk/arm64/start.s` | Started through TrustZone calls: this phone has no PSCI `CPU_ON` |
| Storage | `bsd/dev/op2_emmc.c`, `bsd/op2_hfs/` | The iOS volume is HFS+ on the `userdata` partition |
| Code signing | `bsd/kern/op2_amfi.c`, `OP2Entitlements.cpp`, `OP2AMFIService.cpp` | Stand-ins for Apple's AMFI. They let programs run and answer entitlement questions |

Drivers without a path are in `xnu/xnu-8020.140.41/iokit/Kernel/arm/`.

## 4. iOS

launchd starts the services from the iOS volume. Three things are refused by default: `callservicesd`, `corespeechd`, and the
crash-report services (`@bg`), see `op2noexec`. backboardd loads OP2Metal and draws with the GPU. The lock screen is there
after about 90 s.

## 5. Back to TWRP

When `op2_deadline` runs out, the kernel writes a report to the log and panics on purpose. The recovery cookie makes the
bootloader start TWRP, where `tools/pull-log.sh` saves the log from memory.
