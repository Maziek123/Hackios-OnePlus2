#!/usr/bin/env python3
"""
Build script for OnePlus 2 (MSM8994) Boot Shim & Payload Packager.
Compiles start.S, main.c, console.c, fdt.c, loader.c, sdhci.c, menu.c, menu_hw.c, menu_save.c with clang/lld,
injects LK DTB offset at 0x2C, appends stock DTBs, and packages out/shim-boot.img.

Usage:
  python3 shim/build.py [--payload PATH] [--output PATH]
"""

import argparse
import os
import struct
import subprocess
import sys
import glob
import shutil


def find_llvm_tool(name):
    """PATH first, then Homebrew's llvm, then MacPorts' llvm-NN (newest first)."""
    found = shutil.which(name)
    if found:
        return found
    candidates = ["/opt/homebrew/opt/llvm/bin/" + name, "/usr/local/opt/llvm/bin/" + name]
    ports = glob.glob("/opt/local/libexec/llvm-*/bin/" + name)
    ports.sort(key=lambda p: int(p.split("/llvm-")[1].split("/")[0]) if p.split("/llvm-")[1].split("/")[0].isdigit() else 0,
               reverse=True)
    for c in candidates + ports:
        if os.path.exists(c):
            return c
    sys.exit("shim/build.py: %s not found (MacPorts: sudo port install clang-15 llvm-15)" % name)


def main():
    parser = argparse.ArgumentParser(description="Build OnePlus 2 Boot Shim")
    parser.add_argument("--payload", help="Path to XNU payload binary to use as ramdisk")
    parser.add_argument("--output", default="out/shim-boot.img", help="Output boot.img path")
    args = parser.parse_args()

    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    shim_dir = os.path.join(repo_root, "shim")
    out_dir = os.path.join(repo_root, "out")
    os.makedirs(out_dir, exist_ok=True)

    start_s = os.path.join(shim_dir, "start.S")
    main_c = os.path.join(shim_dir, "main.c")
    console_c = os.path.join(shim_dir, "console.c")
    fdt_c = os.path.join(shim_dir, "fdt.c")
    loader_c = os.path.join(shim_dir, "loader.c")
    sdhci_c = os.path.join(shim_dir, "sdhci.c")
    menu_c = os.path.join(shim_dir, "menu.c")
    menu_hw_c = os.path.join(shim_dir, "menu_hw.c")
    menu_save_c = os.path.join(shim_dir, "menu_save.c")
    logo_dir = os.path.join(repo_root, "xnu", "xnu-8020.140.41", "iokit", "Kernel", "arm")   # apple_logo.h

    start_o = os.path.join(out_dir, "start.o")
    main_o = os.path.join(out_dir, "main.o")
    console_o = os.path.join(out_dir, "console.o")
    fdt_o = os.path.join(out_dir, "fdt.o")
    loader_o = os.path.join(out_dir, "loader.o")
    sdhci_o = os.path.join(out_dir, "sdhci.o")
    menu_o = os.path.join(out_dir, "menu.o")
    menu_hw_o = os.path.join(out_dir, "menu_hw.o")
    menu_save_o = os.path.join(out_dir, "menu_save.o")

    shim_ld = os.path.join(shim_dir, "shim.ld")
    shim_elf = os.path.join(out_dir, "shim.elf")
    shim_bin = os.path.join(out_dir, "shim.bin")
    dtb_blob = os.path.join(repo_root, "dtb", "control_exp", "dtbs.blob")
    kernel_out = os.path.join(out_dir, "shim_kernel.bin")

    ramdisk = args.payload
    if not ramdisk:
        for cand in ("out/op2-hardware-payload.bin", "dtb/boot_unpacked/ramdisk"):
            p = os.path.join(repo_root, cand)
            if os.path.isfile(p):
                ramdisk = p
                break
    if not ramdisk or not os.path.isfile(ramdisk):
        parser.error("no payload found: pass --payload out/op2-hardware-payload.bin (or build it via tools/build-ios15-i2.sh --no-xnu)")
    boot_img = os.path.join(repo_root, args.output)
    mkbootimg = os.path.join(repo_root, "tools", "mkbootimg.py")

    cflags = [
        "-O2", "-ffreestanding", "-nostdlib", "-fno-pic",
        "-mstrict-align", "-fno-stack-protector", "-mgeneral-regs-only",
        "-Wall", "-Wextra"
    ]

    print("[1/5] Compiling shim sources with clang...")
    subprocess.run(["clang", "-target", "aarch64-none-elf", "-c", start_s, "-o", start_o], check=True)
    subprocess.run(["clang", "-target", "aarch64-none-elf"] + cflags + ["-c", main_c, "-o", main_o], check=True)
    subprocess.run(["clang", "-target", "aarch64-none-elf"] + cflags + ["-c", console_c, "-o", console_o], check=True)
    subprocess.run(["clang", "-target", "aarch64-none-elf"] + cflags + ["-c", fdt_c, "-o", fdt_o], check=True)
    subprocess.run(["clang", "-target", "aarch64-none-elf"] + cflags + ["-c", loader_c, "-o", loader_o], check=True)
    subprocess.run(["clang", "-target", "aarch64-none-elf"] + cflags + ["-c", sdhci_c, "-o", sdhci_o], check=True)
    subprocess.run(["clang", "-target", "aarch64-none-elf"] + cflags + ["-I", logo_dir, "-c", menu_c, "-o", menu_o], check=True)
    subprocess.run(["clang", "-target", "aarch64-none-elf"] + cflags + ["-c", menu_hw_c, "-o", menu_hw_o], check=True)
    subprocess.run(["clang", "-target", "aarch64-none-elf"] + cflags + ["-c", menu_save_c, "-o", menu_save_o], check=True)

    print("[2/5] Linking shim.elf with ld.lld...")
    subprocess.run([
        find_llvm_tool("ld.lld"), "-T", shim_ld, start_o, main_o, console_o, fdt_o, loader_o, sdhci_o, menu_o, menu_hw_o, menu_save_o, "-o", shim_elf
    ], check=True)

    print("[3/5] Extracting raw binary with llvm-objcopy...")
    objcopy = find_llvm_tool("llvm-objcopy")
    subprocess.run([
        objcopy, "-O", "binary", shim_elf, shim_bin
    ], check=True)

    with open(shim_bin, "rb") as f:
        raw_shim = bytearray(f.read())

    # Pad to 4096-byte boundary
    rem = len(raw_shim) % 4096
    if rem != 0:
        raw_shim.extend(b"\x00" * (4096 - rem))
    shim_len = len(raw_shim)
    print(f"      Shim binary size: {shim_len} bytes (0x{shim_len:x})")

    # Inject Little Kernel DTB offset at 0x2C
    struct.pack_into("<I", raw_shim, 0x2C, shim_len)
    val_at_2c = struct.unpack_from("<I", raw_shim, 0x2C)[0]
    assert val_at_2c == shim_len, f"Offset 0x2C check failed: {val_at_2c} != {shim_len}"
    print(f"      Injected DTB offset at 0x2C: 0x{val_at_2c:08x} ({val_at_2c})")

    print("[4/5] Appending stock DTB blob (7 DTBs)...")
    with open(dtb_blob, "rb") as f:
        dtb_data = f.read()
    assert dtb_data[:4] == b"\xd0\x0d\xfe\xed", "DTB magic check failed!"

    with open(kernel_out, "wb") as f:
        f.write(raw_shim)
        f.write(dtb_data)
    total_kernel_size = os.path.getsize(kernel_out)
    print(f"      Combined kernel size: {total_kernel_size} bytes ({total_kernel_size // 1024} KB)")

    print(f"[5/5] Generating boot image with mkbootimg (ramdisk: {os.path.basename(ramdisk)})...")
    cmdline = (
        "androidboot.hardware=qcom user_debug=31 msm_rtb.filter=0x37 "
        "ehci-hcd.park=3 lpm_levels.sleep_disabled=1 boot_cpus=0-3 "
        "loop.max_part=7 androidboot.selinux=permissive buildvariant=userdebug"
    )
    subprocess.run([
        sys.executable, mkbootimg,
        "--header_version", "0",
        "--kernel", kernel_out,
        "--ramdisk", ramdisk,
        "--pagesize", "4096",
        "--base", "0x00000000",
        "--kernel_offset", "0x00080000",
        "--ramdisk_offset", "0x01000000",
        "--tags_offset", "0x00000100",
        "--cmdline", cmdline,
        "-o", boot_img
    ], check=True)

    boot_img_size = os.path.getsize(boot_img)
    print(f"\n[SUCCESS] Generated boot image: {boot_img} ({boot_img_size} bytes, {boot_img_size // 1024} KB)")

    # Verify boot image structure
    with open(boot_img, "rb") as f:
        hdr = f.read(4096)
        magic = hdr[:8]
        assert magic == b"ANDROID!", f"Invalid boot.img magic: {magic}"
        k_sz, k_addr, r_sz, r_addr = struct.unpack_from("<IIII", hdr, 8)
        print(f"  Header verification:")
        print(f"    Kernel size: {k_sz} bytes, Load address: 0x{k_addr:08x}")
        print(f"    Ramdisk size: {r_sz} bytes, Load address: 0x{r_addr:08x}")

        k_data = f.read(k_sz)
        app_dtb_off = struct.unpack_from("<I", k_data, 0x2C)[0]
        assert app_dtb_off == shim_len, f"DTB offset in boot.img mismatch: {app_dtb_off} != {shim_len}"
        fdt_magic = k_data[app_dtb_off:app_dtb_off + 4]
        assert fdt_magic == b"\xd0\x0d\xfe\xed", f"FDT magic not found at offset {app_dtb_off}!"
        print(f"    DTB offset at 0x2C: 0x{app_dtb_off:08x} -> FDT magic 0x{fdt_magic.hex()} verified!")


if __name__ == "__main__":
    main()
