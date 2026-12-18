#!/usr/bin/env bash
# Check the phone's iOS volume without touching it: copies only the file system's own blocks (volume headers, bitmap,
# catalog, extents, attributes, journal) from TWRP into a sparse image on the Mac, replays the journal in the copy and
# runs fsck_hfs on it. The ranges come from the volume header AND from the journal's newest copy of it, because iOS may
# have grown the catalog since (2026-12-16: a fixed range missed its new piece and reported damage that was not there).
#
#   SERIAL=<serial> bash tools/op2fsck.sh
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
: "${SERIAL:?set SERIAL=<serial>}"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 - "$SERIAL" "$T/ranges" <<'P'
import sys, struct
sys.path.insert(0, 'tools')
import op2hfsw as h
dev = h.AdbDev(sys.argv[1], '/dev/null', True)
need = set()
def header():
    vh = dev.read(1024, 512)
    bs, total = struct.unpack_from('>II', vh, 40)
    assert bs == 4096, bs
    out = [(0, 1), (total - 1, 1)]
    for o in (112, 192, 272, 352, 432):
        ex = [struct.unpack_from('>II', vh, o + 16 + 8 * i) for i in range(8)]
        assert sum(e[1] for e in ex) == struct.unpack_from('>I', vh, o + 12)[0], 'a special file has overflow extents'
        out += [e for e in ex if e[1]]
    jib, = struct.unpack_from('>I', vh, 12)
    b = dev.read(jib * 4096, 4096)
    off, size = struct.unpack_from('>QQ', b, 36)
    out += [(jib, 1), (off // 4096, (size + 4095) // 4096)]
    return out, total
r, total = header(); need.update(r)
j = h.Volume(dev).journal()
if j is not None and not j.empty():
    for off, d in j.plan()[0]:
        dev.write(off, d, 3)   # only in this reader's memory (dry run)
        need.add((off // 4096, (len(d) + 4095) // 4096 + 1))
    need.update(header()[0])
m = []
for a, n in sorted(need):
    if m and a <= m[-1][0] + m[-1][1]:
        m[-1][1] = max(m[-1][1], a + n - m[-1][0])
    else:
        m.append([a, n])
with open(sys.argv[2], 'w') as f:
    f.write('%d\n' % total)
    for a, n in m:
        f.write('%d %d\n' % (a, min(n, total - a)))
P
TOTAL=$(head -1 "$T/ranges"); python3 -c "open('$T/disk.img','wb').truncate($TOTAL*4096)"
tail -n +2 "$T/ranges" | while read -r A N; do
	adb -s "$SERIAL" exec-out "dd if=/dev/block/bootdevice/by-name/userdata bs=4096 skip=$A count=$N 2>/dev/null" </dev/null > "$T/part"
	[ "$(stat -f %z "$T/part")" = $((N * 4096)) ] || { echo "op2fsck: short read at block $A" >&2; exit 1; }
	dd if="$T/part" of="$T/disk.img" bs=4096 seek="$A" conv=notrunc 2>/dev/null
done
echo "copied $(awk 'NR>1{n+=$2}END{print n*4096/1048576" MB in "NR-1" ranges"}' "$T/ranges")"
python3 tools/op2hfsw.py --image "$T/disk.img" replay 2>&1 | tail -1 | sed "s#$ROOT/##g"
DISK=$(hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount -readonly "$T/disk.img" | tail -1 | awk '{print $1}')
RC=0; fsck_hfs -fn "${DISK/disk/rdisk}" 2>&1 | tail -15 || RC=$?
hdiutil detach "$DISK" >/dev/null
exit $RC
