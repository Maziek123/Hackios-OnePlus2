#!/usr/bin/env python3
"""Build the minimal Apple Device Tree (ADT) for OnePlus 2 (MSM8994).

Target: OnePlus 2 (ONE A2003 / MSM8994) booting Darwin/XNU (xnu-4903 generation).
Identity: iPhone 6 Plus (iPhone7,1 / N56AP) matching iOS 12.5.7 userland.
All MMIO addresses come from the OnePlus 2 live FDT and iomem dump.

Usage:
  python3 tools/mkadt.py OUT.adt [--dump] [--qemu] [--nvram]
"""
import hashlib, os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adt  # noqa: E402

# Kernel-managed RAM:
# Live FDT / iomem: low bank carve-outs end at 0x10200000.
# High bank has Ramoops at 0xac000000.
# Usable continuous DRAM: 0x10200000 to 0xabffffff (~2.44 GiB).
PHYS_BASE = 0x10200000
MEM_SIZE  = 0x9be00000  # 2494 MiB

# Panic log buffer: 1 MiB carved off the top of DRAM
PANIC_LOG_SIZE = 0x100000

# /arm-io children are relative to this parent base (must not be 0)
SOC_BASE = 0x01000000

# GICv2 on MSM8994
GICD, GICD_SIZE = 0xf9000000, 0x1000
GICC, GICC_SIZE = 0xf9002000, 0x1000

# Ramoops debug console buffer
RAMOOPS_BASE, RAMOOPS_SIZE = 0xac0be000, 0x40000  # 256 KiB console
FB_W, FB_H, FB_STRIDE = 1080, 1920, 1080 * 4

# Internal eMMC host (sdhci@f9824900)
SDHCI, SDHCI_SIZE = 0xf9824900, 0x1a0
SDHCI_CORE, SDHCI_CORE_SIZE = 0xf9824000, 0x800

TIMEBASE = 19200000  # 19.2 MHz generic timer
VTIMER_INTID = 20    # PPI 4 = 16 + 4 = 20

# QEMU virt (-M virt -cpu cortex-a57): GICv2 / CNTFRQ
QEMU_GICD, QEMU_GICD_SIZE = 0x08000000, 0x10000
QEMU_GICC, QEMU_GICC_SIZE = 0x08010000, 0x10000
QEMU_TIMEBASE = 62500000
QEMU_VTIMER_INTID = 27

BOOT_MANIFEST_HASH = hashlib.sha384(b'oneplus2 boot manifest').digest()
OP2_ECID = 0x4F50320000000001  # 'OP2\0' + 1

N56AP_ADT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../research/ipsw-12/n56ap.adt')
N66AP_ADT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../research/ipsw-15/n66ap.adt')


def sanitize_n56ap_node(name, ph, path=N56AP_ADT):
    """Extract an entire node (with all props and children) from real N56AP device tree,
    filtering out placeholder flags (bit 31) and assigning valid sequential phandles."""
    if not os.path.exists(path):
        return None
    root, _ = adt.parse(open(path, 'rb').read())
    def _clean(src):
        n = adt.Node()
        for k, f, v in src.props:
            if k == 'AAPL,phandle' or f:
                continue
            n.props.append((k, 0, v))
        n.props.insert(1, ('AAPL,phandle', 0, ph()[1]))
        for ch in src.children:
            n.children.append(_clean(ch))
        return n
    for c in root.children:
        n = dict((k, v) for k, f, v in c.props).get('name')
        if n == (name.encode() + b'\0'):
            return _clean(c)
    return None


u32 = lambda *v: struct.pack('<%dI' % len(v), *v)
u64 = lambda *v: struct.pack('<%dQ' % len(v), *v)
cstr = lambda s: s.encode() + b'\0'


def node(name, props=(), children=()):
    n = adt.Node()
    n.props = [('name', 0, cstr(name))] + [(k, 0, v) for k, v in props]
    n.children = list(children)
    return n


def nvram_bank(size=0x2000, generation=1):
    """An empty Apple NVRAM bank (CHRP, version 1), as iBoot passes it in /chosen nvram-proxy-data.
    xnu-8020 (iokit/Kernel/IONVRAMCHRPHandler.cpp) needs it: without it IODTNVRAM::start() dereferences a NULL
    _format in PE_init_iokit (first iOS 15 boot, 2026-12-01). Layout: 32-byte Apple header "nvram" (CHRP checksum,
    adler32 over everything from the generation field on), then empty "common" and "system" partitions."""
    def chrp(sig, name, length):
        hdr = bytearray(struct.pack('<BBH12s', sig, 0, length // 16, name.encode()))
        total = hdr[0] + sum(hdr[2:16])
        while total > 0xff:
            total = (total & 0xff) + (total >> 8)
        hdr[1] = total
        return bytes(hdr)
    half = size // 2
    img = bytearray(size)
    img[0:16] = chrp(0x5a, 'nvram', 32)
    struct.pack_into('<I', img, 20, generation)
    img[32:48] = chrp(0x70, 'common', half - 32)
    img[half:half + 16] = chrp(0x70, 'system', half)
    lo, hi = 1, 0
    for b in img[20:]:
        lo = (lo + b) % 65521
        hi = (hi + lo) % 65521
    struct.pack_into('<I', img, 16, (hi << 16) | lo)
    return bytes(img)


def build(seed=None, qemu=False, nvram=False):
    if qemu:
        phys_base, mem_size = 0x40000000, 0x40000000  # 1 GiB DRAM in QEMU virt
    else:
        phys_base, mem_size = PHYS_BASE, MEM_SIZE
    panic_base = phys_base + mem_size - PANIC_LOG_SIZE
    mem_size -= PANIC_LOG_SIZE

    timebase = QEMU_TIMEBASE if qemu else TIMEBASE
    vtimer_intid = QEMU_VTIMER_INTID if qemu else VTIMER_INTID

    seed = seed if seed is not None else os.urandom(64)
    phandle = iter(range(1, 1000))
    ph = lambda: ('AAPL,phandle', u32(next(phandle)))

    chosen = node('chosen', [
        ph(),
        ('dram-base', u64(phys_base)),
        ('dram-size', u64(mem_size)),
        ('random-seed', seed),
        ('debug-enabled', u32(1)),
        ('embedded-panic-log-size', u32(PANIC_LOG_SIZE)),
        ('firmware-version', cstr('oneplus2-shim')),
        ('system-firmware-version', cstr('oneplus2-shim')),
        ('boot-manifest-hash', BOOT_MANIFEST_HASH),
        ('crypto-hash-method', cstr('sha1')),
        ('display-scale', u32(3)),
        ('unique-chip-id', struct.pack('<Q', OP2_ECID)),
        ('chip-id', u32(0x7000)),  # Apple A8 (T7000)
        ('certificate-production-status', u32(0)),
        ('effective-production-status-ap', u32(0)),
        ('certificate-security-mode', u32(1)),
        ('effective-security-mode-sep', u32(1)),
        # iBoot puts the radios' MAC addresses here (from syscfg). Without them MobileGestalt's WifiAddress waits for
        # an IONetworkController that never appears and times out, per query: installd's app scan (iOS 15 data
        # migration) crawled (IOK trace 2026-12-04). Fixed, locally administered addresses, like serial-number below.
        ('mac-address-wifi0', bytes([0x02, 0x4f, 0x50, 0x32, 0x00, 0x01])),
        ('mac-address-bluetooth0', bytes([0x02, 0x4f, 0x50, 0x32, 0x00, 0x02])),
    ] + ([('nvram-bank-size', u32(0x2000)), ('nvram-proxy-data', nvram_bank(0x2000))] if nvram else []), [
        node('memory-map', [ph()]),
        node('asmb', [ph(), ('lp-sip0', u64(0x6f)), ('lp-sip1', u32(1))])
    ])

    # CPUs: cpu0 (boot) + cpu1 (SMP step 1). Extra cores are gated by the
    # `cpus=N` boot-arg (ml_parse_cpu_topology caps avail_cpus), so cpus=1
    # keeps single-core behavior with this ADT.
    # 2026-12-19: the 4th node is the first A57 (big cluster, MPIDR 0x100), so cpus=4 is three A53s and one A57;
    # OP2CPU.cpp powers the big cluster up for it. The 4th A53 (0x3) is no longer listed (MAX_CPUS 4).
    def _cpu_node(idx, mpidr=None):
        big = mpidr is not None and mpidr >= 0x100
        mpidr = idx if mpidr is None else mpidr
        return node('cpu%d' % idx, [
            ph(),
            ('device_type', cstr('cpu')),
            ('compatible', (cstr('arm,cortex-a57') if big else b'') + cstr('arm,cortex-a53') + cstr('ARM,v8')),   # OP2CPU matches a53
            ('reg', u32(mpidr)),
            ('cpu-id', u32(idx)),
            ('cluster-id', u32(0)),
            ('cluster-type', u32(0)),
            ('die-cluster-id', u32(0)),
            ('cluster-core-id', u32(idx)),
            ('l2-cache-id', u32(0)),
            ('l3-cache-id', u32(0)),
            ('state', cstr('running' if idx == 0 else 'off')),
            ('timebase-frequency', u32(timebase)),
            ('clock-frequency', u32(1555200000)),
            ('bus-frequency', u32(100000000)),
            ('memory-frequency', u32(1600000000)),
            ('peripheral-frequency', u32(timebase)),
            ('fixed-frequency', u32(timebase)),
        ])
    cpu_nodes = [_cpu_node(0), _cpu_node(1), _cpu_node(2), _cpu_node(3, 0x100)]
    cpus = node('cpus', [ph(), ('#address-cells', u32(1)),
                         ('#size-cells', u32(0))], cpu_nodes)

    if qemu:
        gic_reg = u64(QEMU_GICD - SOC_BASE, QEMU_GICD_SIZE,
                      QEMU_GICC - SOC_BASE, QEMU_GICC_SIZE)
    else:
        gic_reg = u64(GICD - SOC_BASE, GICD_SIZE,
                      GICC - SOC_BASE, GICC_SIZE)

    gic = node('gic', [
        ph(),
        ('compatible', cstr('arm,cortex-a15-gic') + cstr('arm,gic-400') + cstr('arm,gic-v2')),
        ('interrupt-controller', b''),
        ('virtual-timer-intid', u32(vtimer_intid)),
        ('reg', gic_reg),
    ])

    arm_io_children = [
        gic,
        node('wdt', [ph(), ('no-pmu', u32(1))]),
        node('disp0', [
            ph(),
            ('device_type', cstr('display-subsystem')),
            ('compatible', cstr('op2,display') + cstr('adbe0,t7000')),
            ('canvas-width', u32(1080)),
            ('canvas-height', u32(1920)),
        ])
    ]

    if qemu:
        arm_io_children.append(
            node('uart0', [
                ph(),
                ('compatible', cstr('arm,pl011')),
                ('reg', u64(0x08000000, 0x1000)),
            ])
        )
    else:
        arm_io_children.append(
            node('sdhci', [
                ph(),
                ('compatible', cstr('qcom,sdhci-msm')),
                ('reg', u64(SDHCI - SOC_BASE, SDHCI_SIZE,
                            SDHCI_CORE - SOC_BASE, SDHCI_CORE_SIZE)),
            ])
        )
        arm_io_children.append(
            node('i2c2', [
                ph(),
                ('compatible', cstr('op2,i2c2') + cstr('qcom,i2c-msm-v2')),
                ('reg', u64(0xf9924000 - SOC_BASE, 0x1000)),
            ])
        )
        # OP2_ADT_BT=1 (opt-in): bluetoothd looks up IODeviceTree services "marconi-bt" and "bluetooth" and reads
        # local-mac-address before opening /dev/uart.bluetooth. This is the QCA6174's own BD_ADDR from
        # HCI_Read_BD_ADDR (bt=3 probe), so bluetoothd's address matches the controller's NVM.
        if os.environ.get('OP2_ADT_BT') == '1':
            bt_addr = bytes([0x00, 0xad, 0x5a, 0x00, 0x00, 0x00])
            for bt_name in ('marconi-bt', 'bluetooth'):
                arm_io_children.append(
                    node(bt_name, [
                        ph(),
                        ('compatible', cstr('marconi-bt') + cstr('bluetooth')),
                        ('local-mac-address', bt_addr),
                    ])
                )

    arm_io = node('arm-io', [
        ph(),
        ('device_type', cstr('op2-io')),
        ('compatible', cstr('op2-io') + cstr('arm-io')),
        ('soc-generation', cstr('H7')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
        ('ranges', u64(0, SOC_BASE, 0x100000000 - SOC_BASE)),
    ], arm_io_children)

    # Ramoops debug console / Framebuffer descriptor for kernel kprintf
    fbcon = node('op2-fbcon', [
        ph(),
        ('reg', u64(RAMOOPS_BASE, RAMOOPS_SIZE)),
        ('width', u32(FB_W)),
        ('height', u32(FB_H)),
        ('stride', u32(FB_STRIDE)),
    ])

    defaults = node('defaults', [ph(), ('no-effaceable-storage', u32(1))])

    buttons = node('buttons', [
        ph(),
        ('button-names', cstr('volup') + cstr('voldown') + cstr('hold') + cstr('menu')),
        ('opposed-power-vol-buttons', u32(1)),
    ])

    real_product = sanitize_n56ap_node('product', ph)
    if real_product is None:
        # iOS 15 (2026-12-08): research/ipsw-12/n56ap.adt is not on this Mac, so the device tree had no product node at
        # all. UIKit reads its graphics level from it (ui-background-quality, graphics-featureset-class, artwork-*):
        # without them Setup's Hello and the materials took the low-quality fallback (flat grey, also on the CPU
        # renderer). The node of the iPhone 6s Plus (iOS 15.6 IPSW, DeviceTree.n66ap.im4p, LZFSE) instead; flagged
        # (syscfg) properties are dropped as for N56AP.
        real_product = sanitize_n56ap_node('product', ph, path=N66AP_ADT)
        if real_product is not None and os.environ.get('OP2_ADT_FULLPRODUCT') != '1':
            # 2026-12-08: the whole node turns on features this port cannot back. graphics-featureset-class and
            # `assistant` made SpringBoard preload the Siri orb (SiriUICore: Metal + Metal Performance Shaders) and abort
            # in MPSLibrary (logs/daily-20261208-145626.log, -150740.log); gps-capable crashed locationd (SIGTRAP). Only
            # the UI-quality and artwork settings (what UIKit reads to choose full backgrounds/materials over the flat
            # fallback); no children (camera, facetime, maps, haptics, audio). OP2_ADT_FULLPRODUCT=1: the whole node.
            # The GPU family (graphics-featureset-*) is kept: both MPS aborts had `assistant` (Siri) on as well.
            keep = ('name', 'AAPL,phandle', 'product-name', 'product-description', 'artwork-device-idiom',
                    'artwork-scale-factor', 'artwork-device-subtype', 'artwork-display-gamut',
                    'artwork-dynamic-displaymode', 'ui-background-quality', 'ui-weather-quality',
                    'device-perf-memory-class', 'large-format-phone', 'compatible-device-fallback',
                    'compatible-app-variant', 'graphics-featureset-class', 'graphics-featureset-fallbacks')
            real_product.props = [(k, f, v) for k, f, v in real_product.props if k in keep]
            # OP2_ADT_CAMERA_CHILD=1 keeps only product/camera (its `flash` property is what MobileGestalt
            # reads for camera-flash, which Control Center's flashlight button and lock-screen torch require).
            real_product.children = ([c for c in real_product.children
                                      if dict((k, v) for k, f, v in c.props).get('name') == b'camera\0']
                                     if os.environ.get('OP2_ADT_CAMERA_CHILD') == '1' else [])
    product = [real_product] if real_product is not None else []

    options = [node('options', [ph()])]

    pram = node('pram', [ph(), ('reg', u64(panic_base) + u64(PANIC_LOG_SIZE))])

    # Factory identity props (run102 post-mortem): real N56AP carries these as
    # syscfg refs resolved by iBoot; OP2 has no syscfg, so ship literals.
    # Missing serial-number made MGCopyAnswer(@"SerialNumber") return nil,
    # crashing ndoagent (registerDefaults objects[4]) and friends in a
    # SIGABRT loop. Values are synthetic but shape-correct.
    return node('device-tree', [
        ph(),
        ('compatible', cstr('N56AP') + cstr('iPhone7,1') + cstr('oneplus,oneplus2') + cstr('qcom,msm8994') + cstr('AppleARM')),
        ('model', cstr('iPhone7,1')),
        ('target-type', cstr('N56')),
        ('target-sub-type', cstr('N56AP')),
        ('manufacturer', cstr('Apple Inc.')),
        ('serial-number', cstr('OP2IOS120400')),
        ('mlb-serial-number', cstr('OP2IOS120400MLB01')),
        ('region-info', cstr('LL')),
        ('model-number', cstr('MGA82LL/A')),
        ('regulatory-model-number', cstr('A1522')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
    ], [chosen, defaults, cpus, arm_io, fbcon, buttons, pram] + product + options)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} OUT.adt [--dump] [--qemu] [--nvram]", file=sys.stderr)
        sys.exit(1)

    out_file = sys.argv[1]
    is_qemu = '--qemu' in sys.argv
    do_dump = '--dump' in sys.argv

    # --nvram: an empty NVRAM bank in /chosen for xnu-8020 (branch ios15); off for xnu-4903, which reads it too
    tree = build(qemu=is_qemu, nvram='--nvram' in sys.argv)
    blob = adt.serialize(tree)
    with open(out_file, 'wb') as f:
        f.write(blob)

    print(f"Generated {out_file}: {len(blob)} bytes (qemu={is_qemu})", file=sys.stderr)

    if do_dump:
        parsed_root, _ = adt.parse(blob)
        adt.dump(parsed_root)
