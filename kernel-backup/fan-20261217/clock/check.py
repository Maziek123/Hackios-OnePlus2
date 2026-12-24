"""Syntax-check the patched copies with the kernel's own headers (writes nothing into the repo)."""
import os
import re
import shlex
import subprocess

R = '/Users/admin/ios-xnu-combo'
X = R + '/xnu/xnu-8020.140.41'
W = os.path.dirname(os.path.abspath(__file__))
N = W + '/b/xnu/xnu-8020.140.41'
B = X + '/BUILD/obj'
CC = '/Users/admin/xcode-13.4.1/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'
mk = open(B + '/DEVELOPMENT_ARM64_MSM8994/bsd/DEVELOPMENT/Makefile').read()
defs = shlex.split(re.search(r'export CONFIG_DEFINES = (.*)', mk)[1])
base = ('-arch arm64 -miphoneos-version-min=15.0 -nostdinc -ffreestanding -fno-builtin -fsyntax-only -mkernel -DKERNEL '
        '-DKERNEL_PRIVATE -DXNU_KERNEL_PRIVATE -DPRIVATE -D__MACHO__=1 -DAPPLE -DNeXT -DARM64_BOARD_CONFIG_MSM8994 -DARM64 '
        '-DDEVELOPMENT=1 -DDEBUG=0 -DXNU_TARGET_OS_IOS -D_KERNEL_BUILD -DKERNEL_BUILD -DMACH_KERNEL -DLP64_DEBUG=0').split() + defs
inc = ['-I%s/EXPORT_HDRS/%s' % (B, d) for d in 'bsd osfmk libkern iokit pexpert security libsa san'.split()]
inc += ['-I' + X, '-I' + X + '/EXTERNAL_HEADERS']
bsd = ['-DBSD_BUILD', '-DBSD_KERNEL_PRIVATE', '-I' + B + '/DEVELOPMENT_ARM64_MSM8994/bsd/DEVELOPMENT'] + inc + ['-I' + X + '/bsd']
io = ['-x', 'c++', '-std=gnu++1z', '-fapple-kext', '-fno-exceptions', '-fno-rtti', '-DIOKIT_KERNEL_PRIVATE',
      '-I' + B + '/DEVELOPMENT_ARM64_MSM8994/iokit/DEVELOPMENT'] + inc + ['-I' + X + '/iokit', '-I' + X + '/osfmk', '-I' + X + '/iokit/Kernel/arm']


def run(label, flags, f):
    p = subprocess.run([CC] + base + flags + [f], capture_output=True, text=True)
    bad = [l for l in p.stderr.split('\n') if 'error' in l or ('op2_clock' in l and 'warning' in l)]
    print(label, 'rc', p.returncode, *bad[:5], sep='\n   ' if bad else ' ')


run('op2_clock.c', bsd + ['-Wall'], N + '/bsd/dev/op2_clock.c')
for n, fl in (('bsd/kern/bsd_init.c', bsd), ('iokit/Kernel/arm/OP2PlatformExpert.cpp', io), ('iokit/Kernel/arm/OP2Battery.cpp', io)):
    run('original ' + n, fl, X + '/' + n)
    run('patched  ' + n, fl, N + '/' + n)

s = open(N + '/bsd/dev/op2_clock.c').read()
part = s[s.index('#define OP2_CLOCK_LEN'):s.index('static volatile UInt32 armed')]
part += s[s.index('static int\nin_range'):s.index('static int\nclock_file')]
open(W + '/hosttest.c', 'w').write('#include <stdio.h>\n#include <stdint.h>\n#include <string.h>\n' + part + r'''
int bad;
static void t(const char *n, const char *f, uint32_t rtc, int64_t w, int64_t wo)
{
	int64_t o, g = clock_from_file(f, rtc, &o);
	int ok = g == w && o == wo;
	bad |= !ok;
	printf("%s %s -> %lld offset %lld\n", ok ? "ok  " : "FAIL", n, (long long)g, (long long)o);
}
int main(void)
{
	char b[65], m[80];
	memset(b, ' ', 65);
	int n = snprintf(b, 65, "op2clock1 %lld %u %lld", 1795716325LL, 1806553u, 1797522878LL);
	b[n] = ' '; b[63] = '\n'; b[64] = 0;
	t("next day", b, 1806553 + 86400, 1797522878LL + 86400, 1795716325LL);
	t("same second", b, 1806553, 1797522878LL, 1795716325LL);
	t("counter reset", b, 500, 1797522878LL, 0);
	t("counter far ahead", b, 4294967295u, 0, 0);
	t("empty", "", 1806553, 0, 0);
	t("garbage", "op2clock1 x 3 4", 1806553, 0, 0);
	t("sum wrong", "op2clock1 1795716325 1806553 1797522879", 1806553, 0, 0);
	t("too old", "op2clock1 1000 5 1005", 6, 0, 0);
	printf("longest line %d of 64 bytes\n", snprintf(m, 80, "op2clock1 %lld %u %lld", -4294967295LL, 4294967295u, 2109931200LL));
	return bad;
}
''')
subprocess.run(['clang', '-Wall', '-fsanitize=address,undefined', '-o', W + '/hosttest', W + '/hosttest.c'], check=True)
print('host test rc', subprocess.run([W + '/hosttest']).returncode)
