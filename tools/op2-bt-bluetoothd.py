#!/usr/bin/env python3
"""Patch Apple's iOS 15.6 bluetoothd so it runs on the OnePlus 2 (QCA6174 / H4 UART).

Why: bluetoothd+0x244840 calls 0x100266270 (the "ACI BT" config singleton getter) and
immediately reads [x0, #0x224]. On our ADT, MGIsDeviceOneOfType() matches no iPhone model,
so the singleton is never created, the getter returns NULL, and bluetoothd crashes at
+0x244844 in a launchd respawn loop (the Settings Bluetooth icon stays greyed out).

Manually setting BT_CHIP="ACI BT" makes bluetoothd take the ACI BT config path in
0x1002662b0 and reach "Server attached, going into msg loop". iOS 15's launchd uses a
signed validated cache (/System/Library/xpc/launchd.plist), so adding EnvironmentVariables
to /System/Library/LaunchDaemons/com.apple.bluetoothd.plist has no effect. Instead we make
the getter itself lazily create the same 904-byte ACI BT singleton, using the dead body of
0x1002662b0 as a code cave:

    0x100266270: b 0x1002662b0
    0x1002662b0: if global[0x100764aa8] != NULL: return it
                 p = malloc(904); init(p, 2000); global[0x100764aa8] = p; return p

Usage:
    python3 tools/op2-bt-bluetoothd.py ORIGINAL OUTPUT [--entitlements FILE]
    codesign -s - --force --entitlements FILE OUTPUT   # ad-hoc re-sign (or pass --entitlements)

Only the 17 instructions above change; the rest of the 7,913,808-byte Mach-O is untouched.
"""
import argparse
import struct
import sys

BASE = 0x1002662b0          # repurposed dead function body (code cave)
GETTER = 0x100266270        # ACI BT config singleton getter
GLOBALS = 0x100764000       # global page: +2728 = singleton, +2736 = init flag
ALLOC = 0x1005c6670         # malloc(size in w0)
INIT = 0x10021f22c          # init(ptr in x0, size in w1)
SIZE = 904                  # same allocation as the ACI BT branch (0x100266394)
INIT_SIZE = 2000            # same second argument as 0x1002663a0
TRANSPORT_GETENV = 0x10012b06c  # bl getenv("BT_HCI_TRANSPORT")
TRANSPORT_CONT = 0x10012b070    # cbz x0, plist fallback
H4_STRING = 0x10064b970          # "H4\0" in __cstring
H4_CAVE = 0x1002662f0            # right after the lazy-singleton trampoline
EXPECTED_SIZE = 7913808     # iOS 15.6 19G71 /usr/sbin/bluetoothd


def br(op, pc, target):
    return op | ((((target - pc) // 4) & 0x7ffff) << 5)


def bl(pc, target):
    return 0x94000000 | (((target - pc) // 4) & 0x3ffffff)


def b(pc, target):
    return 0x14000000 | (((target - pc) // 4) & 0x3ffffff)


def adrp(pc, page, rd=8):
    delta = (page - (pc & ~0xfff)) // 0x1000
    return 0x90000000 | ((delta & 3) << 29) | (((delta >> 2) & 0x7ffff) << 5) | rd


def movz(dst, imm):
    return 0x52800000 | ((imm & 0xffff) << 5) | dst


def ldr_u64(imm12, rn, rt):
    return 0xf9400000 | (imm12 << 10) | (rn << 5) | rt


def str_u64(imm12, rn, rt):
    return 0xf9000000 | (imm12 << 10) | (rn << 5) | rt


def patch(data):
    if len(data) != EXPECTED_SIZE:
        sys.exit('op2-bt-bluetoothd: unexpected input size %d (expected %d)' % (len(data), EXPECTED_SIZE))
    if struct.unpack_from('<I', data, GETTER - 0x100000000)[0] != 0xa9bf7bfd:
        sys.exit('op2-bt-bluetoothd: getter does not match the expected iOS 15.6 binary')
    ld = BASE + 56
    seq = [
        0xa9bf7bfd, 0x910003fd,                   # stp x29, x30, [sp, #-16]! ; mov x29, sp
        adrp(BASE + 8, GLOBALS), ldr_u64(341, 8, 0),   # ldr x0, [x8, #2728]
        br(0xb5000000, BASE + 16, ld),            # cbnz x0, done
        movz(0, SIZE), bl(BASE + 24, ALLOC),      # x0 = malloc(904)
        br(0xb4000000, BASE + 32, ld),            # cbz x0, done
        0xaa0003f3, movz(1, INIT_SIZE), bl(BASE + 40, INIT),   # init(x19, 2000)
        adrp(BASE + 44, GLOBALS), str_u64(341, 8, 19), 0xaa1303e0,   # global = x19; x0 = x19
        0xa8c17bfd, 0xd65f03c0,                   # ldp x29, x30, [sp], #16 ; ret
    ]
    out = bytearray(data)
    for i, w in enumerate(seq):
        struct.pack_into('<I', out, BASE - 0x100000000 + 4 * i, w)
    struct.pack_into('<I', out, GETTER - 0x100000000, b(GETTER, BASE))
    # Force H4 UART transport: iOS 15's default AppleBTMgmt/AppleBTHci client needs
    # IOBluetoothFamily.kext, which this port does not have. Returning "H4" from
    # getenv("BT_HCI_TRANSPORT") makes bluetoothd open /dev/uart.bluetooth instead.
    h4 = [
        adrp(H4_CAVE, H4_STRING & ~0xfff, 0),          # adrp x0, 0x10064b000
        0x91000000 | ((H4_STRING & 0xfff) << 10),       # add x0, x0, #0x970  ("H4")
        b(H4_CAVE + 8, TRANSPORT_CONT),                # continue with x0 = "H4"
    ]
    for i, w in enumerate(h4):
        struct.pack_into('<I', out, H4_CAVE - 0x100000000 + 4 * i, w)
    struct.pack_into('<I', out, TRANSPORT_GETENV - 0x100000000, b(TRANSPORT_GETENV, H4_CAVE))
    return bytes(out)


def main():
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument('src')
    a.add_argument('dst')
    x = a.parse_args()
    out = patch(open(x.src, 'rb').read())
    open(x.dst, 'wb').write(out)
    print('op2-bt-bluetoothd: %d -> %d bytes (17 instructions + 1 branch)' % (len(out), len(out)))


if __name__ == '__main__':
    main()
