#!/usr/bin/env python3
"""Patch Apple's iOS 15.6 bluetoothd so it runs on the OnePlus 2 (QCA6174 / H4 UART).

Three patches, all inside the 7,913,808-byte Mach-O __TEXT (iOS 15.6 19G71):

1. ACI BT config singleton (0x100266270 -> 0x1002662b0).
   bluetoothd+0x244844 calls the "ACI BT" config getter and reads [x0, #0x224]. On our ADT
   MGIsDeviceOneOfType() matches no iPhone model, the singleton is never created, the getter
   returns NULL and bluetoothd dies at +0x244844 in a launchd respawn loop (the Settings
   Bluetooth row stays greyed out). iOS 15's launchd uses a signed validated cache
   (/System/Library/xpc/launchd.plist), so EnvironmentVariables in the launchd plist are
   ignored; instead the getter itself lazily creates the same 904-byte singleton:
       0x100266270: b 0x1002662b0
       0x1002662b0: if global[0x100764aa8] != NULL: return it
                    p = malloc(904); init(p, 2000); global[0x100764aa8] = p; return p

2. HCI transport selection (0x10012b030).
   With BT_HCI_TRANSPORT unset the daemon reads the transport from a plist (USB on our ADT).
   BT_HCI_TRANSPORT="H4" alone is not enough: "H4" names the transport, and the driver is
   looked up by the same token, but the driver table only has USB/POSIX/APPLEBT/VIRT/PCIE/
   PCIESW -> "HCI Driver H4 could not be matched" -> "no hci driver was found" -> exit(1).
   The plist H4 case (0x10012b1a0) pairs the H4 transport (0x10074d6d0) with the POSIX driver
   (0x10074d5f0). Force that case: 0x10012b064: b 0x10012b1a0 (the getenv block is skipped).

3. POSIX driver init (0x100054d58) -> plain /dev/uart.bluetooth fd.
   The stock POSIX driver opens the AppleUART skywalk kernel control
   ("com.apple.uart.sk.bluetooth": socket + CTLIOCGINFO + connect + os_channel_create), which
   this port does not have. The driver's read and write paths already have a plain-fd fallback
   when the os_channel pointer (0x100751a08) is NULL:
       write (0x100055780): write(fd at 0x10074d670, buf, len)
       RxLoop (0x100055a74): read(fd at 0x10074d670, buf 0x100751a50, 4096)
                             -> transport+64 (0x1000569d0, H4 receive parser)
   So only init is replaced: open("/dev/uart.bluetooth", O_RDWR), store the fd, clear the
   stop/done flags, pthread_cond_init, start RxLoop, pthread_setschedparam(63), and register
   the 4096-byte receive buffer with the H4 transport (0x1000c74ac(0x100750a08, 4096, 1216)).
   The rest of the old function body is zero-filled (nothing outside branches into it).

The kernel side must provide a blocking read on /dev/uart.bluetooth (OP2Wifi.cpp bt_dev_read):
RxLoop treats a read() result < 1 as fatal and returns from the thread.

Usage:
    python3 tools/op2-bt-bluetoothd.py ORIGINAL OUTPUT
    codesign -s - --force --entitlements ENT.plist OUTPUT   # ad-hoc re-sign

Run with --disasm to print the generated POSIX init code (for objdump comparison).
"""
import argparse
import struct
import sys

EXPECTED_SIZE = 7913808     # iOS 15.6 19G71 /usr/sbin/bluetoothd

# ---- 1. ACI BT singleton trampoline ---------------------------------------
BASE = 0x100002800          # header-to-__text zero padding cave (0x1000027c0..0x100003b94, no refs)
GETTER = 0x100266270        # ACI BT config singleton getter
GLOBALS = 0x100764000       # global page: +2728 = singleton, +2736 = init flag
ALLOC = 0x1005c6670         # malloc(size in w0)
INIT = 0x10021f22c          # init(ptr in x0, size in w1)
SIZE = 904                  # same allocation as the ACI BT branch (0x100266394)
INIT_SIZE = 2000            # same second argument as 0x1002663a0

# ---- 2. HCI transport selection -------------------------------------------
TRANSPORT_SELECT = 0x10012b030
TRANSPORT_GETENV = 0x10012b064   # adrp x0, "BT_HCI_TRANSPORT" (start of the getenv block)
TRANSPORT_H4_CASE = 0x10012b1a0  # "HCI Transport is set to H4": transport=H4, driver=POSIX

# ---- 4. Skip BlueTool (chip boot script runner) ----------------------------
# bluetoothd's chip boot loop calls 0x10023ceb4(adaptor, "boot"/"init"/"deepsleep"), which sends
# an XPC RunBuiltinScript message to com.apple.BlueTool. BlueTool opens the AppleUART skywalk
# kernel control ("com.apple.uart.bluetooth"), which this port does not have, so the script
# fails/times out and bluetoothd exits(1) ("timed out booting the chip, restarting") after ~16 s.
# The QCA6174 runs ROM firmware (no patch/NVM download needed: the kernel probe got HCI Reset,
# Read Local Version and Read BD_ADDR answers straight out of reset), so make the call a no-op
# that reports success (w0 = 0); bluetoothd then brings up its own H4/POSIX transport, whose
# init (patch 3) opens /dev/uart.bluetooth.
BLUETOOL_XPC = 0x10023ceb4

# ---- 5. Skip fatal failure on unsupported vendor command ----
# During OI_HCI init bluetoothd sends OI_HCICMD_WriteDefaultErroneousDataReporting (Apple/Broadcom vendor
# command). OI_HCICMD dispatcher 0x1000ebdb8 checks the controller's Supported Commands bitmask (from
# HCI_Read_Local_Supported_Commands) and returns 0x274 (unsupported) on QCA6174. Unlike other optional
# commands, its wrapper (0x1000eaffc) posts the error to init completion (0x1000eb068: mov x1, x19 ->
# 0x100193d3c -> completion handler w0=status), which sets OI_HCI state=3 and bluetoothd exits(1) with
# status 0x6c. Replace `mov x1, x19` on that failure path with `mov x1, #0` so the unsupported command
# is treated as skipped and initialization continues.
WRITE_ERR_DATA_CMD_FAIL = 0x1000eb068

# ---- 6. ByteStream_ReadU8 underflow tolerance ----
# Vendor command 0xfd3a is sent via raw HCI helper 0x10013b41c with the ByteStream adapter 0x10008fdf0
# as its CC response callback. QCA6174 does not support 0xfd3a and returns CC with HCI status 0x01 and
# plen=4 (6-byte packet "0e 04 01 3a fd 01"). The adapter reads one byte from the ByteStream and asserts
# ("ByteStream_NumReadBytesAvail(*pBs) >= 1", line 107 at 0x10008fe34) before calling the real completion
# callback through [x19]. NOP only the two AssertFail calls in 0x10008fdf0 so it reads the in-bounds buffer
# byte and still invokes the completion callback (0x10008feb8 blr x19) and releases HCI credits.
BS_READ_U8_ASSERTS = (0x10008fe34, 0x10008fe58)

# ---- 3. POSIX driver init --------------------------------------------------
POSIX_INIT = 0x100054d58
POSIX_INIT_END = 0x100055640     # next function (0x100055640 stop)
POSIX_CAVE = 0x100002900          # clean cave in header-to-__text padding (not POSIX_INIT+4.., which
                                # holds a second live function 0x100054fe0 with switch cases)
DEV_PATH = 0x100613bf7           # "/dev/uart.bluetooth"
FD_GLOBAL = 0x10074d670          # 0x10074d000 + 1648: fd used by write/RxLoop/stop
STATE = 0x100751000              # 0x100751a08 os_channel, +2576 stop, +2580 done, +2584 cond
RX_BUF = 0x100750a08             # 0x100750000 + 2568: buffer handed to H4 receive
RXLOOP = 0x100055a74             # POSIX RxLoop thread function
OPEN = 0x1005c7054               # _open stub
COND_INIT = 0x100080af0          # pthread_cond_init(ptr)
THREAD_CREATE = 0x100080964      # pthread_create(pthread_t *t, fn, arg)
SET_SCHEDPARAM = 0x100080a00     # pthread_setschedparam(t, 2, {63})
TRANSPORT_RX = 0x1000c74ac       # transport+56: H4 rx(0x100750a08, 4096, 1216)


def page_of(va):
    return va & ~0xfff


def off_of(va):
    return va & 0xfff


def adrp(pc, page, rd):
    delta = (page - (pc & ~0xfff)) // 0x1000
    return 0x90000000 | ((delta & 3) << 29) | (((delta >> 2) & 0x7ffff) << 5) | rd


def add_imm(rd, rn, imm):
    assert 0 <= imm < 4096
    return 0x91000000 | (imm << 10) | (rn << 5) | rd


def bl(pc, target):
    return 0x94000000 | (((target - pc) // 4) & 0x3ffffff)


def b(pc, target):
    return 0x14000000 | (((target - pc) // 4) & 0x3ffffff)


def bcond(cond, pc, target):
    return 0x54000000 | ((((target - pc) // 4) & 0x7ffff) << 5) | cond


def cbz_w(rt, pc, target):
    return 0x34000000 | ((((target - pc) // 4) & 0x7ffff) << 5) | rt


def movz_w(rd, imm):
    return 0x52800000 | ((imm & 0xffff) << 5) | rd


def movz_x(rd, imm):
    return 0xd2800000 | ((imm & 0xffff) << 5) | rd


def str_x_off(rt, rn, off):
    assert off % 8 == 0 and 0 <= off < 32768
    return 0xf9000000 | ((off // 8) << 10) | (rn << 5) | rt


def ldr_x_off(rt, rn, off):
    assert off % 8 == 0 and 0 <= off < 32768
    return 0xf9400000 | ((off // 8) << 10) | (rn << 5) | rt


def str_w_off(rt, rn, off):
    assert off % 4 == 0 and 0 <= off < 16384
    return 0xb9000000 | ((off // 4) << 10) | (rn << 5) | rt


def br(op, pc, target):
    return op | ((((target - pc) // 4) & 0x7ffff) << 5)


def ldr_u64(imm12, rn, rt):
    return 0xf9400000 | (imm12 << 10) | (rn << 5) | rt


def str_u64(imm12, rn, rt):
    return 0xf9000000 | (imm12 << 10) | (rn << 5) | rt


def singleton_patch(out):
    ld = BASE + 56
    seq = [
        0xa9bf7bfd, 0x910003fd,                   # stp x29, x30, [sp, #-16]! ; mov x29, sp
        adrp(BASE + 8, GLOBALS, 8), ldr_u64(341, 8, 0),   # ldr x0, [x8, #2728]
        br(0xb5000000, BASE + 16, ld),            # cbnz x0, done
        movz_w(0, SIZE), bl(BASE + 24, ALLOC),    # x0 = malloc(904)
        br(0xb4000000, BASE + 32, ld),            # cbz x0, done
        0xaa0003f3, movz_w(1, INIT_SIZE), bl(BASE + 40, INIT),   # init(x19, 2000)
        adrp(BASE + 44, GLOBALS, 8), str_u64(341, 8, 19), 0xaa1303e0,   # global = x19; x0 = x19
        0xa8c17bfd, 0xd65f03c0,                   # ldp x29, x30, [sp], #16 ; ret
    ]
    for i, w in enumerate(seq):
        struct.pack_into('<I', out, BASE - 0x100000000 + 4 * i, w)
    struct.pack_into('<I', out, GETTER - 0x100000000, b(GETTER, BASE))


def transport_patch(out):
    # 0x10012b064: adrp x0, "BT_HCI_TRANSPORT" ; 0x10012b068: add x0, x0, #2390 ; 0x10012b06c: bl getenv
    for i in range(3):
        struct.pack_into('<I', out, TRANSPORT_GETENV - 0x100000000 + 4 * i, 0xd503201f)   # nop
    struct.pack_into('<I', out, TRANSPORT_GETENV - 0x100000000, b(TRANSPORT_GETENV, TRANSPORT_H4_CASE))


def bluetool_bypass_patch(out):
    struct.pack_into('<I', out, BLUETOOL_XPC - 0x100000000, movz_w(0, 0))
    struct.pack_into('<I', out, BLUETOOL_XPC - 0x100000000 + 4, 0xd65f03c0)   # ret


def posix_init_code():
    """AArch64 for the replacement POSIX driver init; returns (words, labels, fixups)."""
    insns = []          # (word or ('fix', kind, label, extra))
    labels = {}

    def emit(w):
        insns.append(w)

    def label(name):
        labels[name] = POSIX_CAVE + 4 * len(insns)

    def emit_bl(target):
        insns.append(('bl', target))

    def emit_b(target):
        insns.append(('b', target))

    def emit_bcond(cond, target):
        insns.append(('bcond', cond, target))

    def emit_cbz(rt, target):
        insns.append(('cbz', rt, target))

    emit(0xa9be7bfd)                       # stp x29, x30, [sp, #-32]!
    emit(0x910003fd)                       # mov x29, sp
    emit(str_x_off(19, 31, 16))            # str x19, [sp, #16]

    # fd = open("/dev/uart.bluetooth", O_RDWR, 0)
    emit(adrp(POSIX_CAVE + 4 * len(insns), page_of(DEV_PATH), 0))
    emit(add_imm(0, 0, off_of(DEV_PATH)))
    emit(movz_w(1, 2))                     # O_RDWR
    emit(movz_w(2, 0))
    emit_bl(OPEN)
    emit(0x2a0003f3)                       # mov w19, w0
    emit(0x7100001f)                       # cmp w0, #0
    emit_bcond(0xb, 'fail')                # b.lt fail

    # global fd = w19
    emit(adrp(POSIX_CAVE + 4 * len(insns), page_of(FD_GLOBAL), 8))
    emit(str_w_off(19, 8, off_of(FD_GLOBAL)))

    # os_channel = NULL, stop = 0, done = 0
    emit(adrp(POSIX_CAVE + 4 * len(insns), STATE, 8))
    emit(str_w_off(31, 8, 2568))
    emit(str_w_off(31, 8, 2576))
    emit(str_w_off(31, 8, 2580))

    # pthread_cond_init(STATE + 2584, NULL)
    emit(add_imm(0, 8, 2584))
    emit_bl(COND_INIT)

    # pthread_create(STATE + 2632, RxLoop, NULL)
    emit(adrp(POSIX_CAVE + 4 * len(insns), STATE, 0))
    emit(add_imm(0, 0, 2632))
    emit(adrp(POSIX_CAVE + 4 * len(insns), page_of(RXLOOP), 1))
    emit(add_imm(1, 1, off_of(RXLOOP)))
    emit(movz_x(2, 0))
    emit_bl(THREAD_CREATE)
    emit_cbz(0, 'fail2')                   # cbz w0, fail2

    # pthread_setschedparam(thread, 2, {63})
    emit(adrp(POSIX_CAVE + 4 * len(insns), STATE, 8))
    emit(ldr_x_off(0, 8, 2632))
    emit(movz_w(1, 63))
    emit_bl(SET_SCHEDPARAM)

    # transport+56(rx buf, 4096, 1216)
    emit(adrp(POSIX_CAVE + 4 * len(insns), page_of(RX_BUF), 0))
    emit(add_imm(0, 0, off_of(RX_BUF)))
    emit(movz_w(1, 4096))
    emit(movz_w(2, 1216))
    emit_bl(TRANSPORT_RX)

    emit(movz_w(0, 0))
    emit_b('done')

    label('fail')
    emit(movz_w(0, 1201))
    emit_b('done')

    label('fail2')
    emit(movz_w(0, 104))

    label('done')
    emit(ldr_x_off(19, 31, 16))            # ldr x19, [sp, #16]
    emit(0xa8c27bfd)                       # ldp x29, x30, [sp], #32
    emit(0xd65f03c0)                       # ret
    return insns, labels


def posix_init_patch(out):
    insns, labels = posix_init_code()
    words = []
    for i, w in enumerate(insns):
        pc = POSIX_CAVE + 4 * i
        if isinstance(w, tuple):
            kind = w[0]
            if kind == 'bl':
                words.append(bl(pc, w[1]))
            elif kind == 'b':
                words.append(b(pc, labels[w[1]]))
            elif kind == 'bcond':
                words.append(bcond(w[1], pc, labels[w[2]]))
            elif kind == 'cbz':
                words.append(cbz_w(w[1], pc, labels[w[2]]))
            else:
                raise AssertionError(kind)
        else:
            words.append(w)
    for i, w in enumerate(words):
        struct.pack_into('<I', out, POSIX_CAVE - 0x100000000 + 4 * i, w)
    # Only branch from the entry point; leave the rest of 0x100054d58..0x100055640 stock
    # (0x100054fe0 is a separate live function with switch cases in this span).
    struct.pack_into('<I', out, POSIX_INIT - 0x100000000, b(POSIX_INIT, POSIX_CAVE))
    return words, labels


def patch(data):
    if len(data) != EXPECTED_SIZE:
        sys.exit('op2-bt-bluetoothd: unexpected input size %d (expected %d)' % (len(data), EXPECTED_SIZE))
    if struct.unpack_from('<I', data, GETTER - 0x100000000)[0] != 0xa9bf7bfd:
        sys.exit('op2-bt-bluetoothd: getter does not match the expected iOS 15.6 binary')
    if (struct.unpack_from('<I', data, TRANSPORT_GETENV - 0x100000000)[0] & 0x9f000000) != 0x90000000:
        sys.exit('op2-bt-bluetoothd: transport getenv block does not match the expected iOS 15.6 binary')
    if struct.unpack_from('<I', data, POSIX_INIT - 0x100000000)[0] != 0xa9ba6ffc:
        sys.exit('op2-bt-bluetoothd: POSIX init does not match the expected iOS 15.6 binary')
    if struct.unpack_from('<I', data, BLUETOOL_XPC - 0x100000000)[0] != 0xd103c3ff:
        sys.exit('op2-bt-bluetoothd: runBlueTool does not match the expected iOS 15.6 binary')
    out = bytearray(data)
    singleton_patch(out)
    transport_patch(out)
    posix_init_patch(out)
    bluetool_bypass_patch(out)
    if struct.unpack_from('<I', out, WRITE_ERR_DATA_CMD_FAIL - 0x100000000)[0] != 0xaa1303e1:
        sys.exit('op2-bt-bluetoothd: WriteDefaultErroneousDataReporting fail block mismatch')
    struct.pack_into('<I', out, WRITE_ERR_DATA_CMD_FAIL - 0x100000000, 0xd2800001)   # mov x1, #0
    for va in BS_READ_U8_ASSERTS:
        if struct.unpack_from('<I', out, va - 0x100000000)[0] != bl(va, 0x1000a2254):
            sys.exit('op2-bt-bluetoothd: ByteStream_ReadU8 assert call mismatch at 0x%x' % va)
        struct.pack_into('<I', out, va - 0x100000000, 0xd503201f)   # nop
    return bytes(out)


def main():
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument('src')
    a.add_argument('dst')
    a.add_argument('--disasm', action='store_true')
    x = a.parse_args()
    data = open(x.src, 'rb').read()
    out = patch(data)
    open(x.dst, 'wb').write(out)
    print('op2-bt-bluetoothd: %d -> %d bytes' % (len(out), len(out)))
    if x.disasm:
        insns, labels = posix_init_code()
        print('POSIX init at 0x%x, %d instructions, labels: %s' %
              (POSIX_INIT, len(insns), ', '.join('%s=0x%x' % (k, v) for k, v in labels.items())))


if __name__ == '__main__':
    main()
