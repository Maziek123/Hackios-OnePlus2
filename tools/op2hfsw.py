#!/usr/bin/env python3
"""
op2hfsw.py: add files and folders to the OnePlus 2's iOS 15 HFSX userdata volume, in place (2026-12-05).

The phone's volume is never rebuilt or reflashed (the user's rule: no bulk eMMC rewrites). This writes only what one
new item needs: its data blocks, the allocation-bitmap blocks it marks, the catalog B-tree nodes it touches, the
parent folder's record and both volume headers. Every block is saved before it is first overwritten (undo), and all
writes of one run are staged, then applied in a safe order: data, bitmap, catalog, volume headers last.

The volume is journaled. Our boots end in a reset, so the journal usually still holds transactions that the kernel
would replay at its next mount -- and that replay could overwrite blocks changed here. So, first, the journal is
replayed exactly as xnu's replay_journal() does (bsd/op2_hfs/core/hfs_journal.c: same checksums, same walk past the
recorded end, same stop rules) and marked empty, and only then is anything else changed. Any surprise aborts.

Targets:   --image FILE           a local image of the partition (tests: a copy of the phone's userdata)
           --adb SERIAL           the phone in TWRP, /dev/block/bootdevice/by-name/userdata
Commands:  info                                  volume, journal and catalog summary (reads only)
           replay                                replay the journal and mark it empty
           mkdir PATH [--mode 755 --uid 0 --gid 0]
           put LOCALFILE PATH [--mode 644 --uid 0 --gid 0]   create PATH (must not exist)
           read PATH OFF LEN OUTFILE             copy bytes of a file to the Mac (journal applied in memory only)
           cat PATH [OFF [LEN]]                  the same to stdout
           write PATH OFF INFILE                 overwrite bytes of an existing file in place (a slot): only the
                                                 blocks it already has; the size grows up to them (the old
                                                 tools/op2hfs.py write, with backups, undo and the journal check)
           rewrite LOCALFILE PATH                new contents for a small existing file, inside its own blocks
                                                 (size, dates; owner, mode, xattrs kept); refuses hard links,
                                                 compressed files, resource forks, data that does not fit
           delete PATH                           remove a plain file (catalog file + thread record, its blocks);
                                                 refuses folders, hard links, xattrs, resource forks, >8 extents
           ls PATH
Options:   --dry-run   stage everything, print what would be written, write nothing
           --backup DIR   where original blocks are saved (default logs/hfsw-backup/<time>)
           undo DIR   write the saved original blocks back (newest run first)
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile
import time

BS = 4096
HFS_EPOCH = 2082844800          # 1904-01-01 -> 1970-01-01, seconds
JOURNAL_MAGIC = 0x4a4e4c78
ENDIAN_MAGIC = 0x12345678


def die(msg):
    sys.exit('op2hfsw: ' + msg)


def hfs_now():
    return int(time.time()) + HFS_EPOCH


# ---------------------------------------------------------------------------------------------------------------
# devices: byte-addressed reads; writes staged per 4 KiB block, applied by flush()
# ---------------------------------------------------------------------------------------------------------------
RUN = 1024      # blocks in one read (4 MiB). On the phone every read is an adb command of its own (~40 ms), so one per
                # block made an 8 MB file take five minutes (2026-12-14)


def runs(blocks):
    """sorted block numbers as (first, count), contiguous and at most RUN long"""
    out = []
    for b in blocks:
        if out and b == out[-1][0] + out[-1][1] and out[-1][1] < RUN:
            out[-1][1] += 1
        else:
            out.append([b, 1])
    return out


class Dev:
    def raw_blocks(self, blocks):
        """(block, its bytes on the device) for sorted block numbers, read in runs"""
        for first, n in runs(blocks):
            data = self._raw_read(first, n)
            for i in range(n):
                yield first + i, data[i * BS:(i + 1) * BS]

    def prefetch(self, blocks):
        for b, d in self.raw_blocks(sorted(b for b in set(blocks) if b not in self.staged and b not in self.cache)):
            self.cache[b] = d

    def __init__(self, backup_dir, dry):
        self.staged = {}        # block -> bytes (4096)
        self.order = {}         # block -> phase (0 data, 1 bitmap, 2 catalog, 3 journal replay, 4 headers)
        self.backup_dir = backup_dir
        self.dry = dry
        self.cache = {}

    def read(self, off, n):
        b0, b1 = off // BS, (off + n + BS - 1) // BS
        # read missing blocks in one run where possible
        missing = [b for b in range(b0, b1) if b not in self.staged and b not in self.cache]
        if missing:
            run_start = missing[0]
            prev = missing[0]
            for b in missing[1:] + [None]:
                if b is not None and b == prev + 1:
                    prev = b
                    continue
                data = self._raw_read(run_start, prev - run_start + 1)
                for i in range(prev - run_start + 1):
                    self.cache[run_start + i] = data[i * BS:(i + 1) * BS]
                if b is not None:
                    run_start = prev = b
        buf = b''.join(self.staged.get(b, self.cache.get(b)) for b in range(b0, b1))
        return buf[off - b0 * BS:off - b0 * BS + n]

    def write(self, off, data, phase):
        b0, b1 = off // BS, (off + len(data) + BS - 1) // BS
        cur = bytearray(self.read(b0 * BS, (b1 - b0) * BS))
        cur[off - b0 * BS:off - b0 * BS + len(data)] = data
        for i, b in enumerate(range(b0, b1)):
            self.staged[b] = bytes(cur[i * BS:(i + 1) * BS])
            self.order[b] = max(self.order.get(b, 0), phase)

    def flush(self, label):
        if not self.staged:
            print('op2hfsw: nothing to write')
            return
        blocks = sorted(self.staged)
        print('op2hfsw: %s: %d block(s) to write (%d KiB)' % (label, len(blocks), len(blocks) * 4))
        if self.dry:
            for ph in range(5):
                bl = [b for b in blocks if self.order[b] == ph]
                if bl:
                    print('   phase %d: %d blocks, first %s' % (ph, len(bl), bl[:8]))
            print('op2hfsw: --dry-run: nothing written')
            self.staged.clear()
            return
        os.makedirs(self.backup_dir, exist_ok=True)
        manifest = open(os.path.join(self.backup_dir, 'manifest.txt'), 'a')
        for b, orig in self.raw_blocks(blocks):   # originals first, all of them, before any write
            p = os.path.join(self.backup_dir, '%010d.blk' % b)
            if not os.path.exists(p):
                open(p, 'wb').write(orig)
                manifest.write('%d\n' % b)
        manifest.close()
        for ph in range(5):
            bl = [b for b in blocks if self.order[b] == ph]
            run = []
            for b in bl + [None]:
                if run and (b is None or b != run[-1] + 1):
                    self._raw_write(run[0], b''.join(self.staged[x] for x in run))
                    run = []
                if b is not None:
                    run.append(b)
        self._sync()
        for b, now in self.raw_blocks(blocks):   # read back
            if now != self.staged[b]:
                die('read-back mismatch at block %d (backup in %s)' % (b, self.backup_dir))
            self.cache[b] = self.staged[b]
        print('op2hfsw: %s: written and read back (%d blocks); originals in %s' % (label, len(blocks), self.backup_dir))
        self.staged.clear()
        self.order.clear()


class ImageDev(Dev):
    def __init__(self, path, backup_dir, dry):
        super().__init__(backup_dir, dry)
        self.f = open(path, 'rb' if dry else 'r+b')

    def _raw_read(self, blk, n):
        self.f.seek(blk * BS)
        d = self.f.read(n * BS)
        if len(d) != n * BS:
            die('short read at block %d' % blk)
        return d

    def _raw_write(self, blk, data):
        self.f.seek(blk * BS)
        self.f.write(data)

    def _sync(self):
        self.f.flush()
        os.fsync(self.f.fileno())


class AdbDev(Dev):
    DEVPATH = '/dev/block/bootdevice/by-name/userdata'

    def __init__(self, serial, backup_dir, dry):
        super().__init__(backup_dir, dry)
        self.serial = serial
        st = subprocess.run(['adb', '-s', serial, 'get-state'], capture_output=True, text=True).stdout.strip()
        mode = subprocess.run(['adb', '-s', serial, 'shell', 'getprop ro.twrp.version'], capture_output=True,
                              text=True).stdout.strip()
        if st != 'recovery' and not mode:
            die('phone %s is not in TWRP (state %r)' % (serial, st))

    def _raw_read(self, blk, n):
        p = subprocess.run(['adb', '-s', self.serial, 'exec-out',
                            'dd if=%s bs=%d skip=%d count=%d 2>/dev/null' % (self.DEVPATH, BS, blk, n)],
                           capture_output=True)
        if len(p.stdout) != n * BS:
            die('adb short read at block %d (%d of %d bytes)' % (blk, len(p.stdout), n * BS))
        return p.stdout

    def _raw_write(self, blk, data):
        with tempfile.NamedTemporaryFile(delete=False) as t:
            t.write(data)
            tmp = t.name
        try:
            r = subprocess.run(['adb', '-s', self.serial, 'push', tmp, '/tmp/op2hfsw.bin'], capture_output=True)
            if r.returncode != 0:
                die('adb push failed: %s' % r.stderr.decode(errors='replace'))
            r = subprocess.run(['adb', '-s', self.serial, 'shell',
                                'dd if=/tmp/op2hfsw.bin of=%s bs=%d seek=%d conv=notrunc 2>&1; rm -f /tmp/op2hfsw.bin'
                                % (self.DEVPATH, BS, blk)], capture_output=True, text=True)
            if 'records out' not in r.stdout:
                die('adb dd write failed at block %d: %s' % (blk, r.stdout))
        finally:
            os.unlink(tmp)

    def _sync(self):
        subprocess.run(['adb', '-s', self.serial, 'shell', 'sync'], capture_output=True)


# ---------------------------------------------------------------------------------------------------------------
# volume header
# ---------------------------------------------------------------------------------------------------------------
class VH:
    def __init__(self, raw):
        self.raw = bytearray(raw)
        if raw[0:2] not in (b'H+', b'HX'):
            die('no HFS+/HFSX volume header (signature %r)' % raw[0:2])

    def u32(self, o, v=None):
        if v is None:
            return struct.unpack_from('>I', self.raw, o)[0]
        struct.pack_into('>I', self.raw, o, v)

    def fork(self, o):
        ls, clump, tb = struct.unpack_from('>QII', self.raw, o)
        ext = [struct.unpack_from('>II', self.raw, o + 16 + 8 * i) for i in range(8)]
        return ls, tb, [e for e in ext if e[1]]

    attributes = property(lambda s: s.u32(4))
    journal_info_block = property(lambda s: s.u32(12))
    block_size = property(lambda s: s.u32(0x28))
    total_blocks = property(lambda s: s.u32(0x2c))


def fork_block(extents, fb):
    """device block of a fork's file block fb (the fork must fit in its eight extents)"""
    for s, c in extents:
        if fb < c:
            return s + fb
        fb -= c
    die('fork block beyond the volume header extents (extents overflow not supported)')


# ---------------------------------------------------------------------------------------------------------------
# journal replay: xnu's replay_journal(), in Python
# ---------------------------------------------------------------------------------------------------------------
def calc_checksum(b):
    c = 0
    for x in b:
        c = ((c << 8) ^ (c + x)) & 0xffffffff
    return (~c) & 0xffffffff


class Journal:
    def __init__(self, dev, vh):
        self.dev = dev
        jib = dev.read(vh.journal_info_block * BS, 512)
        flags, = struct.unpack_from('>I', jib, 0)
        if not (flags & 1):
            die('journal is not inside the file system (jib flags %#x): not supported' % flags)
        self.off, self.size = struct.unpack_from('>QQ', jib, 36)
        h = dev.read(self.off, 512)
        for e in ('<', '>'):
            m, en = struct.unpack_from(e + 'II', h, 0)
            if m == JOURNAL_MAGIC and en == ENDIAN_MAGIC:
                self.e = e
                break
        else:
            die('bad journal header magic')
        (_, _, self.start, self.end, jsize, self.blhdr_size, self.cksum, self.jhdr_size,
         self.seq) = struct.unpack_from(self.e + 'IIQQQIIII', h, 0)
        if jsize != self.size:
            die('journal size mismatch (%d vs %d)' % (jsize, self.size))
        hb = bytearray(h[:44])
        struct.pack_into(self.e + 'I', hb, 36, 0)   # the checksum field (journal_header.checksum)
        if calc_checksum(hb) != self.cksum:
            die('journal header checksum bad')
        self.hdr_raw = h

    def empty(self):
        s = self.jhdr_size if self.start == self.size else self.start
        e = self.jhdr_size if self.end == self.size else self.end
        return s == e

    def rd(self, joff, n):
        """read n bytes at journal offset joff, wrapping past the end (skipping the header block)"""
        out = b''
        while n > 0:
            if joff >= self.size:
                joff = self.jhdr_size + (joff - self.size)
            k = min(n, self.size - joff)
            out += self.dev.read(self.off + joff, k)
            joff += k
            n -= k
        return out, joff

    def plan(self):
        """the block writes the kernel would make, in order; and the new start/end"""
        start, end = self.start, self.end
        if start == self.size:
            start = self.jhdr_size
        if end == self.size:
            end = self.jhdr_size
        if start == end:
            return [], start
        orig_start = start
        writes = []
        check_past_end, uncharted, last_seq = True, False, 0
        while check_past_end or start != end:
            blhdr_off = start
            hdr, _ = self.rd(start, self.blhdr_size)
            hb = bytearray(hdr)
            orig_ck, = struct.unpack_from(self.e + 'I', hb, 8)
            struct.pack_into(self.e + 'I', hb, 8, 0)
            ck = calc_checksum(hb[:32])
            if ck != orig_ck:
                if check_past_end and uncharted:
                    check_past_end = False
                    end = blhdr_off
                    continue
                die('journal transaction at %d: header checksum bad (kernel would also stop; refusing)' % blhdr_off)
            max_blocks, num_blocks, bytes_used, _, flags = struct.unpack_from(self.e + 'HHiIi', hb, 0)
            binfo = lambda i: struct.unpack_from(self.e + 'qiI', hb, 16 + 16 * i)
            seq = binfo(0)[2]
            if last_seq != 0 and seq != 0 and seq != last_seq and seq != last_seq + 1:
                end = blhdr_off
                if check_past_end:
                    check_past_end = False
                    continue
                die('journal sequence break inside the recorded journal (%d after %d)' % (seq, last_seq))
            last_seq = seq
            if blhdr_off >= end and start <= end and last_seq == 0:
                check_past_end = False
                start = end
                continue
            if (max_blocks <= 0 or max_blocks > self.size // self.jhdr_size or num_blocks <= 0
                    or num_blocks > max_blocks):
                if check_past_end and uncharted:
                    check_past_end = False
                    end = blhdr_off
                    continue
                die('journal transaction at %d: bad block counts %d/%d' % (blhdr_off, max_blocks, num_blocks))
            off = blhdr_off + self.blhdr_size
            if off >= self.size:
                off = self.jhdr_size + (off - self.size)
            for i in range(1, num_blocks):
                bnum, bsize, bck = binfo(i)
                if bnum == -1:
                    off += bsize
                else:
                    data, _ = self.rd(off, bsize)
                    if (flags & 1) and bck != 0 and calc_checksum(data) != bck:
                        die('journal block %d of txn at %d: data checksum bad' % (i, blhdr_off))
                    writes.append((bnum * self.jhdr_size, data))
                    off += bsize
                if off >= self.size:
                    off = self.jhdr_size + (off - self.size)
            start += bytes_used
            if start >= self.size:
                start = (start % self.size) + self.jhdr_size
            if start == end:
                uncharted = True
        if start != end:
            end = start
        return writes, start

    def header_with(self, pos):
        h = bytearray(self.hdr_raw)
        struct.pack_into(self.e + 'QQ', h, 8, pos, pos)
        struct.pack_into(self.e + 'I', h, 36, 0)
        struct.pack_into(self.e + 'I', h, 36, calc_checksum(h[:44]))
        return bytes(h)


# ---------------------------------------------------------------------------------------------------------------
# catalog B-tree (binary-compare HFSX, big keys, variable-length index keys)
# ---------------------------------------------------------------------------------------------------------------
LEAF, INDEX, HEADER, MAP = -1, 0, 1, 2


class Node:
    def __init__(self, num, raw, ns):
        self.num, self.ns = num, ns
        self.flink, self.blink, self.kind, self.height, n = struct.unpack_from('>IIbBH', raw, 0)
        offs = [struct.unpack_from('>H', raw, ns - 2 * (i + 1))[0] for i in range(n + 1)]
        self.recs = [bytes(raw[offs[i]:offs[i + 1]]) for i in range(n)]

    def pack(self):
        b = bytearray(self.ns)
        struct.pack_into('>IIbBHH', b, 0, self.flink, self.blink, self.kind, self.height, len(self.recs), 0)
        pos, offs = 14, []
        for r in self.recs:
            offs.append(pos)
            b[pos:pos + len(r)] = r
            pos += len(r)
        offs.append(pos)
        if pos + 2 * len(offs) > self.ns:
            raise OverflowError
        for i, o in enumerate(offs):
            struct.pack_into('>H', b, self.ns - 2 * (i + 1), o)
        return bytes(b)

    def fits(self):
        return 14 + sum(len(r) for r in self.recs) + 2 * (len(self.recs) + 1) <= self.ns


def cat_key(parent, name):
    n = name.encode('utf-16-be')
    return struct.pack('>HIH', 6 + len(n), parent, len(n) // 2) + n


def key_of(rec):
    kl, = struct.unpack_from('>H', rec, 0)
    return rec[:2 + kl]


def key_cmp_tuple(key):
    pid, nl = struct.unpack_from('>IH', key, 2)
    chars = struct.unpack_from('>%dH' % nl, key, 8)
    return (pid, chars)


class Catalog:
    def __init__(self, dev, vh):
        self.dev = dev
        _, _, self.ext = vh.fork(0x110)
        hdr = dev.read(fork_block(self.ext, 0) * BS, 512)
        (self.depth, self.root, self.leaf_records, self.first_leaf, self.last_leaf, self.ns, self.max_key,
         self.total_nodes, self.free_nodes) = struct.unpack_from('>HIIIIHHII', hdr, 14)
        kct, = struct.unpack_from('>B', hdr, 14 + 37)
        attrs, = struct.unpack_from('>I', hdr, 14 + 38)
        if kct != 0xBC:
            die('catalog key compare %#x: only binary (0xBC) supported' % kct)
        if not (attrs & 4) or not (attrs & 2):
            die('catalog attributes %#x: expected big keys + variable index keys' % attrs)
        self.nodes = {}
        self.dirty = set()

    def node_off(self, n):
        per = self.ns // BS
        return fork_block(self.ext, n * per) * BS

    def node(self, n):
        if n not in self.nodes:
            per = self.ns // BS
            first = fork_block(self.ext, n * per)
            if fork_block(self.ext, n * per + per - 1) != first + per - 1:
                die('catalog node %d spans extents' % n)
            self.nodes[n] = Node(n, self.dev.read(first * BS, self.ns), self.ns)
        return self.nodes[n]

    def header_node(self):
        return self.node(0)

    def find_path(self, key):
        """root-to-leaf path of (node, index-in-parent) for key"""
        t = key_cmp_tuple(key)
        path = []
        n = self.root
        while True:
            nd = self.node(n)
            if nd.kind == LEAF:
                path.append((nd, None))
                return path
            if nd.kind != INDEX:
                die('unexpected node kind %d at %d' % (nd.kind, n))
            pick = 0
            for i, r in enumerate(nd.recs):
                if key_cmp_tuple(key_of(r)) <= t:
                    pick = i
                else:
                    break
            path.append((nd, pick))
            r = nd.recs[pick]
            n, = struct.unpack_from('>I', r, len(key_of(r)))

    def lookup(self, parent, name):
        key = cat_key(parent, name)
        leaf = self.find_path(key)[-1][0]
        for r in leaf.recs:
            if key_of(r) == key:
                return r[len(key):]
        return None

    def children(self, parent):
        key = cat_key(parent, '')
        leaf = self.find_path(key)[-1][0]
        out = []
        while True:
            for r in leaf.recs:
                k = key_of(r)
                pid, = struct.unpack_from('>I', k, 2)
                if pid > parent:
                    return out
                if pid == parent and len(k) > 8:
                    nl, = struct.unpack_from('>H', k, 6)
                    out.append((k[8:8 + 2 * nl].decode('utf-16-be'), r[len(k):]))
            if leaf.flink == 0:
                return out
            leaf = self.node(leaf.flink)

    # --- node allocation via the header node's map record (no map nodes on this volume) ---
    def alloc_node(self):
        h = self.header_node()
        bm = bytearray(h.recs[2])
        if len(bm) * 8 < self.total_nodes:
            die('catalog needs map nodes (not supported)')
        for i in range(self.total_nodes):
            if not (bm[i // 8] & (0x80 >> (i % 8))):
                bm[i // 8] |= 0x80 >> (i % 8)
                h.recs[2] = bytes(bm)
                self.free_nodes -= 1
                self.dirty.add(0)
                return i
        die('catalog full (no free node; extending it is not supported)')

    def new_node(self, kind, height):
        n = self.alloc_node()
        raw = bytearray(self.ns)
        struct.pack_into('>IIbBHH', raw, 0, 0, 0, kind, height, 0, 0)
        struct.pack_into('>H', raw, self.ns - 2, 14)
        nd = Node(n, raw, self.ns)
        self.nodes[n] = nd
        self.dirty.add(n)
        return nd

    def insert(self, rec):
        key = key_of(rec)
        path = self.find_path(key)
        leaf = path[-1][0]
        t = key_cmp_tuple(key)
        pos = 0
        for i, r in enumerate(leaf.recs):
            c = key_cmp_tuple(key_of(r))
            if c == t:
                die('catalog key already present')
            if c < t:
                pos = i + 1
        leaf.recs.insert(pos, rec)
        self.dirty.add(leaf.num)
        self.leaf_records += 1
        self._fix_up(path, len(path) - 1, pos)

    def _index_rec(self, nd):
        k = key_of(nd.recs[0])
        return k + struct.pack('>I', nd.num)

    def _split(self, nd, level):
        """move the upper half of nd to a new right sibling; a new root when nd was the root. Returns the sibling."""
        right = self.new_node(nd.kind, nd.height)
        acc, total, half = 0, sum(len(r) + 2 for r in nd.recs), 1
        for i, r in enumerate(nd.recs):
            acc += len(r) + 2
            if acc >= total // 2:
                half = i + 1
                break
        half = max(1, min(half, len(nd.recs) - 1))
        right.recs, nd.recs = nd.recs[half:], nd.recs[:half]
        right.flink, right.blink = nd.flink, nd.num
        if nd.flink:
            nx = self.node(nd.flink)
            nx.blink = right.num
            self.dirty.add(nx.num)
        elif nd.kind == LEAF:
            self.last_leaf = right.num
        nd.flink = right.num
        self.dirty.update((nd.num, right.num))
        if not nd.fits() or not right.fits():
            die('split did not make room (record too large?)')
        if level == 0:
            root = self.new_node(INDEX, nd.height + 1)
            root.recs = [self._index_rec(nd), self._index_rec(right)]
            self.root = root.num
            self.depth += 1
        return right

    def _fix_up(self, path, level, pos):
        """node at path[level] changed (record inserted at pos): split if full, then fix the parent's keys"""
        nd = path[level][0]
        right = self._split(nd, level) if not nd.fits() else None
        if level == 0:
            return
        parent, pi = path[level - 1]
        changed = None
        if pos == 0:   # nd's first key changed: the parent's index key for nd follows
            parent.recs[pi] = self._index_rec(nd)
            changed = pi
        if right is not None:
            parent.recs.insert(pi + 1, self._index_rec(right))
            changed = pi if changed is not None else pi + 1
        if changed is not None:
            self.dirty.add(parent.num)
            self._fix_up(path, level - 1, changed)

    def remove(self, key):
        """delete the leaf record with this key; refuses to empty a leaf (node freeing is not supported)"""
        path = self.find_path(key)
        leaf = path[-1][0]
        idx = [i for i, r in enumerate(leaf.recs) if key_of(r) == key]
        if not idx:
            die('catalog record to remove not found')
        if len(leaf.recs) == 1:
            die('removing the last record of leaf node %d is not supported' % leaf.num)
        del leaf.recs[idx[0]]
        self.dirty.add(leaf.num)
        self.leaf_records -= 1
        # the leaf's first key changed: the index keys that point at it follow, as far up as it was first
        level, pos = len(path) - 1, idx[0]
        while pos == 0 and level > 0:
            parent, pi = path[level - 1]
            parent.recs[pi] = self._index_rec(path[level][0])
            self.dirty.add(parent.num)
            level, pos = level - 1, pi

    def replace(self, key, data):
        leaf = self.find_path(key)[-1][0]
        for i, r in enumerate(leaf.recs):
            if key_of(r) == key:
                leaf.recs[i] = key + data
                self.dirty.add(leaf.num)
                return
        die('catalog record to replace not found')

    def stage(self):
        h = self.header_node()
        hr = bytearray(h.recs[0])
        struct.pack_into('>HIIIIHHII', hr, 0, self.depth, self.root, self.leaf_records, self.first_leaf,
                         self.last_leaf, self.ns, self.max_key, self.total_nodes, self.free_nodes)
        h.recs[0] = bytes(hr)
        self.dirty.add(0)
        for n in sorted(self.dirty):
            self.dev.write(self.node_off(n), self.nodes[n].pack(), 2)
        self.dirty.clear()


# ---------------------------------------------------------------------------------------------------------------
# allocation bitmap
# ---------------------------------------------------------------------------------------------------------------
class Bitmap:
    def __init__(self, dev, vh):
        self.dev, self.vh = dev, vh
        _, _, self.ext = vh.fork(0x70)

    def bit_loc(self, blk):
        byte = blk // 8
        return fork_block(self.ext, byte // BS) * BS + (byte % BS), 0x80 >> (blk % 8)

    def is_free(self, blk):
        o, m = self.bit_loc(blk)
        return not (self.dev.read(o, 1)[0] & m)

    def find_run(self, n, hint):
        total = self.vh.total_blocks
        chunk = BS * 8
        for base in list(range(hint - hint % chunk, total, chunk)) + list(range(0, hint, chunk)):
            fb = base // chunk
            data = self.dev.read(fork_block(self.ext, fb) * BS, BS)
            run = 0
            for i in range(min(chunk, total - base)):
                if data[i // 8] & (0x80 >> (i % 8)):
                    run = 0
                else:
                    run += 1
                    if run == n:
                        start = base + i - n + 1
                        if all(self.is_free(b) for b in range(start, start + n)):   # runs crossing a chunk edge
                            return start
                        run = 0
        die('no free run of %d blocks' % n)

    def mark(self, start, n):
        for b in range(start, start + n):
            o, m = self.bit_loc(b)
            cur = self.dev.read(o, 1)[0]
            if cur & m:
                die('block %d already allocated' % b)
            self.dev.write(o, bytes([cur | m]), 1)

    def free(self, start, n):
        for b in range(start, start + n):
            o, m = self.bit_loc(b)
            cur = self.dev.read(o, 1)[0]
            if not (cur & m):
                die('block %d already free' % b)
            self.dev.write(o, bytes([cur & ~m & 0xff]), 1)


# ---------------------------------------------------------------------------------------------------------------
# the volume
# ---------------------------------------------------------------------------------------------------------------
class Volume:
    def __init__(self, dev):
        self.dev = dev
        self.vh = VH(dev.read(1024, 512))
        if self.vh.block_size != BS:
            die('block size %d (expected 4096)' % self.vh.block_size)
        self.alt_off = self.vh.total_blocks * BS - 1024
        alt = dev.read(self.alt_off, 512)
        if alt[0:2] != self.vh.raw[0:2]:
            die('alternate volume header not found at %d' % self.alt_off)
        if self.vh.attributes & (1 << 11):
            die('volume marked inconsistent: refusing')

    def journal(self):
        if not (self.vh.attributes & (1 << 13)):
            return None
        return Journal(self.dev, self.vh)

    def require_clean_journal(self):
        j = self.journal()
        if j is not None and not j.empty():
            die('the journal holds transactions: run "replay" first')

    def resolve(self, path):
        cat = Catalog(self.dev, self.vh)
        pid = 2
        rec = None
        for part in [p for p in path.split('/') if p]:
            rec = cat.lookup(pid, part)
            if rec is None:
                return None
            t, = struct.unpack_from('>H', rec, 0)
            pid, = struct.unpack_from('>I', rec, 8)
        return pid, rec

    def stage_vh(self, dfiles, dfolders, dfree, next_cnid, next_alloc):
        vh = self.vh
        vh.u32(0x20, vh.u32(0x20) + dfiles)
        vh.u32(0x24, vh.u32(0x24) + dfolders)
        vh.u32(0x30, vh.u32(0x30) - dfree)
        if next_alloc is not None:
            vh.u32(0x34, next_alloc)
        vh.u32(0x40, next_cnid)
        vh.u32(0x44, vh.u32(0x44) + 1)
        vh.u32(0x14, hfs_now())                  # modifyDate
        self.dev.write(1024, bytes(vh.raw), 4)
        self.dev.write(self.alt_off, bytes(vh.raw), 4)

    def file_data(self, path):
        """(catalog, key, record, logical size, allocated blocks, extents) of a plain file's data fork. Refuses
        hard links, compressed files, resource forks and files whose extents overflow the catalog record."""
        parts = [p for p in path.split('/') if p]
        if not parts:
            die('empty path')
        par = self.resolve('/'.join(parts[:-1]))
        if par is None:
            die('parent folder missing')
        cat = Catalog(self.dev, self.vh)
        key = cat_key(par[0], parts[-1])
        rec = cat.lookup(par[0], parts[-1])
        if rec is None:
            die('/%s not found' % path.strip('/'))
        t, flags = struct.unpack_from('>HH', rec, 0)
        if t != 2:
            die('not a file')
        if flags & 0x20:
            die('a hard link: not supported')
        if rec[41] & 0x20:
            die('HFS-compressed (UF_COMPRESSED): not supported')
        if struct.unpack_from('>Q', rec, 168)[0] != 0:
            die('has a resource fork: not supported')
        size, _, tblocks = struct.unpack_from('>QII', rec, 88)
        exts = [struct.unpack_from('>II', rec, 88 + 16 + 8 * i) for i in range(8)]
        if sum(n for _, n in exts) != tblocks:
            die('extents overflow the catalog record: not supported')
        return cat, key, rec, size, tblocks, exts

    @staticmethod
    def _fblock(exts, fb):
        for s, n in exts:
            if fb < n:
                return s + fb
            fb -= n
        die('file block %d beyond the extents' % fb)

    def read_file(self, path, off, length):
        """bytes [off, off+length) of a file, clipped to its logical size (2026-12-08, op2hfs.py's read)"""
        _, _, _, size, _, exts = self.file_data(path)
        end = size if length is None else min(size, off + length)
        out = bytearray()
        pos = off
        if pos < end:
            self.dev.prefetch(self._fblock(exts, fb) for fb in range(pos // BS, (end + BS - 1) // BS))
        while pos < end:
            fb, o = divmod(pos, BS)
            n = min(BS - o, end - pos)
            out += self.dev.read(self._fblock(exts, fb) * BS + o, n)
            pos += n
        return bytes(out)

    def write_in_place(self, path, off, data):
        """write data at off inside the blocks the file already has (op2hfs.py's write, 2026-12-08): only the
        touched blocks; the logical size grows if the data ends past it (never past the allocation)"""
        self.require_clean_journal()
        cat, key, rec, size, tblocks, exts = self.file_data(path)
        if off + len(data) > tblocks * BS:
            die('%d bytes at %d do not fit in the file\'s %d block(s) (%d bytes)'
                % (len(data), off, tblocks, tblocks * BS))
        pos = 0
        if data:
            self.dev.prefetch(self._fblock(exts, fb) for fb in range(off // BS, (off + len(data) + BS - 1) // BS))
        while pos < len(data):
            fb, o = divmod(off + pos, BS)
            n = min(BS - o, len(data) - pos)
            dblk = self._fblock(exts, fb)
            blk = bytearray(self.dev.read(dblk * BS, BS))
            blk[o:o + n] = data[pos:pos + n]
            self.dev.write(dblk * BS, bytes(blk), 0)
            pos += n
        new = bytearray(rec)
        if off + len(data) > size:
            struct.pack_into('>Q', new, 88, off + len(data))
        now = hfs_now()
        struct.pack_into('>II', new, 16, now, now)      # contentModDate, attributeModDate
        cat.replace(key, bytes(new))
        cat.stage()
        self.stage_vh(0, 0, 0, self.vh.u32(0x40), None)
        return size, max(size, off + len(data))

    def rewrite(self, path, data):
        """replace a small file's contents inside the blocks it already has (2026-12-08): new data, new logical
        size, content/attribute dates; owner, mode, flags, extended attributes and the allocation stay as they are.
        Refuses hard links, compressed files, resource forks, overflow extents and data that does not fit."""
        self.require_clean_journal()
        cat, key, rec, size, tblocks, exts = self.file_data(path)
        if tblocks == 0 or tblocks > 16:
            die('%d allocated blocks: only small allocated files' % tblocks)
        if len(data) > tblocks * BS:
            die('%d bytes do not fit in the file\'s %d block(s)' % (len(data), tblocks))
        pad = data + b'\0' * (tblocks * BS - len(data))
        pos = 0
        for s, n in exts:
            if n:
                self.dev.write(s * BS, pad[pos:pos + n * BS], 0)
                pos += n * BS
        new = bytearray(rec)
        struct.pack_into('>Q', new, 88, len(data))
        now = hfs_now()
        struct.pack_into('>II', new, 16, now, now)      # contentModDate, attributeModDate
        cat.replace(key, bytes(new))
        cat.stage()
        self.stage_vh(0, 0, 0, self.vh.u32(0x40), None)
        return size, len(data), tblocks

    def add(self, path, mode, uid, gid, data=None):
        """create a folder (data None) or a file at path; the parent must exist; path must not"""
        self.require_clean_journal()
        parts = [p for p in path.split('/') if p]
        if not parts:
            die('empty path')
        name = parts[-1]
        if len(name) > 255 or not all(ord(c) < 0x80 for c in name):
            die('name must be ASCII, at most 255 characters: %r' % name)
        par = self.resolve('/'.join(parts[:-1]))
        if par is None:
            die('parent folder missing: /%s' % '/'.join(parts[:-1]))
        pid, prec = par
        if prec is not None and struct.unpack_from('>H', prec, 0)[0] != 1:
            die('parent is not a folder')
        cat = Catalog(self.dev, self.vh)
        if cat.lookup(pid, name) is not None:
            die('/%s already exists' % path.strip('/'))
        cnid = self.vh.u32(0x40)
        now = hfs_now()
        is_dir = data is None
        nblocks, start, next_alloc = 0, 0, None
        if not is_dir and len(data) > 0:
            nblocks = (len(data) + BS - 1) // BS
            bmp = Bitmap(self.dev, self.vh)
            start = bmp.find_run(nblocks, self.vh.u32(0x34))
            bmp.mark(start, nblocks)
            pad = data + b'\0' * (nblocks * BS - len(data))
            self.dev.write(start * BS, pad, 0)
            next_alloc = start + nblocks
        ftype = 0o040000 if is_dir else 0o100000
        perms = struct.pack('>IIBBHI', uid, gid, 0, 0, ftype | mode, 0)
        dates = struct.pack('>IIIII', now, now, now, now, 0)
        if is_dir:
            body = struct.pack('>HHII', 1, 0x10 if self._folder_counts(prec) else 0, 0, cnid) + dates + perms
            body += b'\0' * 32 + struct.pack('>II', 0, 0)
            assert len(body) == 88
        else:
            fork = struct.pack('>QII', len(data), 0, nblocks) + struct.pack('>II', start, nblocks) + b'\0' * 56
            body = struct.pack('>HHII', 2, 0x2, 0, cnid) + dates + perms + b'\0' * 32 + struct.pack('>II', 0, 0)
            body += fork + b'\0' * 80
            assert len(body) == 248
        thread_name = name.encode('utf-16-be')
        thread = struct.pack('>HHIH', 3 if is_dir else 4, 0, pid, len(thread_name) // 2) + thread_name
        cat.insert(cat_key(pid, name) + body)
        cat.insert(cat_key(cnid, '') + thread)
        # parent: valence (+ folder count), content-modified date
        if pid != 1:
            pkey = None
            pthread = cat.lookup(pid, '')
            if pthread is None:
                die('parent thread record missing')
            gp, nl = struct.unpack_from('>IH', pthread, 4)
            pname = pthread[10:10 + 2 * nl].decode('utf-16-be')
            pkey = cat_key(gp, pname)
            pr = bytearray(cat.lookup(gp, pname))
            struct.pack_into('>I', pr, 4, struct.unpack_from('>I', pr, 4)[0] + 1)
            struct.pack_into('>I', pr, 16, now)
            if is_dir and (struct.unpack_from('>H', pr, 2)[0] & 0x10):
                struct.pack_into('>I', pr, 84, struct.unpack_from('>I', pr, 84)[0] + 1)
            cat.replace(pkey, bytes(pr))
        cat.stage()
        self.stage_vh(0 if is_dir else 1, 1 if is_dir else 0, nblocks, cnid + 1, next_alloc)
        return cnid, start, nblocks

    def delete(self, path):
        """remove the plain file at path: file + thread records, its data blocks; parent valence and VH counts"""
        self.require_clean_journal()
        parts = [p for p in path.split('/') if p]
        if not parts:
            die('empty path')
        name = parts[-1]
        par = self.resolve('/'.join(parts[:-1]))
        if par is None:
            die('parent folder missing')
        pid = par[0]
        cat = Catalog(self.dev, self.vh)
        rec = cat.lookup(pid, name)
        if rec is None:
            die('/%s not found' % path.strip('/'))
        t, flags = struct.unpack_from('>HH', rec, 0)
        if t != 2:
            die('not a plain file (record type %d)' % t)
        cnid, = struct.unpack_from('>I', rec, 8)
        if flags & ~0x82:
            die('file flags %#x (locked, xattrs, security, link chain...): not supported' % flags)
        if rec[48:52] in (b'hlnk', b'slnk'):
            die('hard or symbolic link: not supported')
        lsize, _, total = struct.unpack_from('>QII', rec, 88)
        exts = [struct.unpack_from('>II', rec, 104 + 8 * i) for i in range(8)]
        if sum(c for _, c in exts) != total:
            die('file has extents in the overflow file: not supported')
        if struct.unpack_from('>Q', rec, 168)[0] or struct.unpack_from('>I', rec, 168 + 12)[0]:
            die('file has a resource fork: not supported')
        th = cat.lookup(cnid, '')
        if th is None or struct.unpack_from('>H', th, 0)[0] != 4 or struct.unpack_from('>I', th, 4)[0] != pid:
            die('thread record of CNID %d missing or wrong' % cnid)
        bmp = Bitmap(self.dev, self.vh)
        for s0, c in exts:
            if c:
                bmp.free(s0, c)
        cat.remove(cat_key(pid, name))
        cat.remove(cat_key(cnid, ''))
        now = hfs_now()
        if pid != 1:
            pthread = cat.lookup(pid, '')
            if pthread is None:
                die('parent thread record missing')
            gp, nl = struct.unpack_from('>IH', pthread, 4)
            pname = pthread[10:10 + 2 * nl].decode('utf-16-be')
            pr = bytearray(cat.lookup(gp, pname))
            v, = struct.unpack_from('>I', pr, 4)
            if v == 0:
                die('parent valence already 0')
            struct.pack_into('>I', pr, 4, v - 1)
            struct.pack_into('>I', pr, 16, now)
            cat.replace(cat_key(gp, pname), bytes(pr))
        cat.stage()
        self.stage_vh(-1, 0, -total, self.vh.u32(0x40), None)
        return cnid, lsize, exts, total

    def _folder_counts(self, prec):
        return prec is not None and bool(struct.unpack_from('>H', prec, 2)[0] & 0x10)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument('--image')
    g.add_argument('--adb')
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('--backup')
    ap.add_argument('--mode', default=None)
    ap.add_argument('--uid', type=int, default=0)
    ap.add_argument('--gid', type=int, default=0)
    ap.add_argument('cmd')
    ap.add_argument('args', nargs='*')
    a = ap.parse_args()
    backup = a.backup or os.path.join(os.path.dirname(__file__), '..', 'logs', 'hfsw-backup',
                                      time.strftime('%Y%m%d-%H%M%S'))
    if a.cmd == 'undo':
        d = a.args[0]
        dev = ImageDev(a.image, '/dev/null', False) if a.image else AdbDev(a.adb, '/dev/null', False)
        for line in reversed(open(os.path.join(d, 'manifest.txt')).read().split()):
            b = int(line)
            dev._raw_write(b, open(os.path.join(d, '%010d.blk' % b), 'rb').read())
        dev._sync()
        print('op2hfsw: restored the blocks saved in %s' % d)
        return
    dev = ImageDev(a.image, backup, a.dry_run) if a.image else AdbDev(a.adb, backup, a.dry_run)
    vol = Volume(dev)
    vh = vol.vh
    if a.cmd == 'info':
        print('signature %s, attributes %#x, %d of %d blocks free, files %d folders %d, next CNID %d, write count %d'
              % (vh.raw[0:2].decode(), vh.attributes, vh.u32(0x30), vh.total_blocks, vh.u32(0x20), vh.u32(0x24),
                 vh.u32(0x40), vh.u32(0x44)))
        j = vol.journal()
        if j:
            w, pos = j.plan()
            print('journal: start %d end %d size %d seq %d: %s; replay would write %d block(s) and end at %d'
                  % (j.start, j.end, j.size, j.seq, 'empty' if j.empty() else 'HAS TRANSACTIONS', len(w), pos))
        c = Catalog(dev, vh)
        print('catalog: depth %d root %d leaf records %d nodes %d free %d node size %d'
              % (c.depth, c.root, c.leaf_records, c.total_nodes, c.free_nodes, c.ns))
    elif a.cmd == 'replay':
        j = vol.journal()
        if j is None or j.empty():
            print('op2hfsw: journal empty, nothing to replay')
            return
        writes, pos = j.plan()
        for off, data in writes:
            dev.write(off, data, 3)
        dev.write(j.off, j.header_with(pos), 4)
        dev.flush('journal replay (%d blocks from the journal)' % len(writes))
    elif a.cmd in ('ls', 'read', 'cat'):
        # reads see what the kernel would see at its next mount: the journal's transactions are applied in memory
        # only (staged, never flushed)
        j = vol.journal()
        if j is not None and not j.empty():
            writes, _ = j.plan()
            for off, data in writes:
                dev.write(off, data, 3)
            vol = Volume(dev)
            vh = vol.vh
        if a.cmd == 'read':
            if len(a.args) != 4:
                die('read PATH OFF LEN OUTFILE')
            data = vol.read_file(a.args[0], int(a.args[1], 0), int(a.args[2], 0))
            open(a.args[3], 'wb').write(data)
            print('op2hfsw: read %d bytes of %s -> %s' % (len(data), a.args[0], a.args[3]))
            return
        if a.cmd == 'cat':
            off = int(a.args[1], 0) if len(a.args) > 1 else 0
            ln = int(a.args[2], 0) if len(a.args) > 2 else None
            sys.stdout.buffer.write(vol.read_file(a.args[0], off, ln))
            return
        r = vol.resolve(a.args[0])
        if r is None:
            die('not found')
        for name, rec in Catalog(dev, vh).children(r[0]):
            t, = struct.unpack_from('>H', rec, 0)
            mode, = struct.unpack_from('>H', rec, 42)
            size = struct.unpack_from('>Q', rec, 88)[0] if t == 2 else 0
            print('%s %06o %10d %s' % ('d' if t == 1 else 'f', mode, size, name))
    elif a.cmd == 'mkdir':
        mode = int(a.mode or '755', 8)
        cnid, _, _ = vol.add(a.args[0], mode, a.uid, a.gid)
        dev.flush('mkdir %s (CNID %d)' % (a.args[0], cnid))
    elif a.cmd == 'put':
        mode = int(a.mode or '644', 8)
        data = open(a.args[0], 'rb').read()
        cnid, start, n = vol.add(a.args[1], mode, a.uid, a.gid, data)
        dev.flush('put %s -> %s (%d bytes, CNID %d, blocks %d+%d)' % (a.args[0], a.args[1], len(data), cnid, start, n))
    elif a.cmd == 'write':
        if len(a.args) != 3:
            die('write PATH OFF INFILE')
        data = open(a.args[2], 'rb').read()
        old, new = vol.write_in_place(a.args[0], int(a.args[1], 0), data)
        dev.flush('write %s at %s <- %s (%d bytes; size %d -> %d)' % (a.args[0], a.args[1], a.args[2], len(data),
                                                                       old, new))
    elif a.cmd == 'rewrite':
        data = open(a.args[0], 'rb').read()
        old, new, n = vol.rewrite(a.args[1], data)
        dev.flush('rewrite %s <- %s (%d -> %d bytes in its %d block(s))' % (a.args[1], a.args[0], old, new, n))
    elif a.cmd == 'delete':
        cnid, size, exts, total = vol.delete(a.args[0])
        dev.flush('delete %s (CNID %d, %d bytes, %d block(s) freed: %s)'
                  % (a.args[0], cnid, size, total, ' '.join('%d+%d' % e for e in exts if e[1])))
    else:
        die('unknown command %s' % a.cmd)


if __name__ == '__main__':
    main()
