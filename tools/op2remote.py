#!/usr/bin/env python3
"""Control the phone over the USB cable while iOS runs (kernel boot-arg op2remote=1, bsd/dev/op2_usb.c).

  op2remote.py record LOG SECONDS        keep the port: the phone's log goes to LOG, screenshots to logs/shots/
  op2remote.py send COMMAND [; COMMAND]  give commands to the running recorder and print the phone's answers

Commands: tap X Y [MS] | swipe X1 Y1 X2 Y2 [MS] | home | shot [DIV] | ping | wait SECONDS
Checks (answers are in the log): watch SECS | lines N [1] | mdp [smp|qos 1|0] | stack PROCESS | film SECS [1], then filmsend
(every page sent to the panel, small, to logs/film/), see docs/ARCTURUS-PORT.md
Coordinates are panel pixels, 1080x1920, 0,0 at the top left. Only one program can read the port, so the recorder
replaces the plain `cat` loop for these boots. It stops after SECONDS or when adb shows TWRP again.
"""
import base64, glob, os, select, socket, struct, subprocess, sys, termios, time, tty, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOCK = os.path.join(os.environ.get('TMPDIR', '/tmp'), 'op2remote.sock')


def png(path, w, h, rows):
    raw = bytearray()
    for r in rows:
        raw += b'\0'
        for (p,) in struct.iter_unpack('<H', r):
            raw += bytes(((p >> 11) * 255 // 31, ((p >> 5) & 63) * 255 // 63, (p & 31) * 255 // 31))

    def chunk(t, b):
        return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(bytes(raw), 6)) + chunk(b'IEND', b''))


class Shots:
    """Takes the screenshot lines out of the stream; every other line is the phone's log."""
    def __init__(self):
        self.shot = None
        self.raw = None       # lines of the film page being received
        self.pages = []       # film pages to decode later: decoding while the phone sends loses rows (2026-12-17)

    def film_page(self):
        """Decode one kept film page; its log line, or None."""
        if not self.pages:
            return None
        lines = self.pages.pop(0)
        s = Shots()
        s.film, s.decode = getattr(self, 'film', None), True
        for l in lines:
            t = s.line(l)
        self.film = s.film
        return t

    def line(self, l):
        """The text to log, or None for a picture line."""
        if not hasattr(self, 'decode'):
            if l.startswith(b'@S ') and len(l) < 40 and l.split()[1].isdigit() and int(l.split()[1]) >= 20000:
                self.raw = []
            if self.raw is not None and l.startswith((b'@S ', b'@R ', b'@E')):
                self.raw.append(l)
                if l.startswith(b'@E'):
                    self.pages.append(self.raw)
                    self.raw = None
                return None
        if l.startswith(b'@S '):
            try:
                _, i, w, h = l.split()
                self.shot = (int(i), int(w), int(h), {})
            except ValueError:
                return l
            return None
        if self.shot is None:
            return l
        i, w, h, rows = self.shot
        if l.startswith(b'@R '):
            p = l.split()
            try:
                y = int(p[1])
                if p[2] == b'=':
                    if y - 1 in rows:
                        rows[y] = rows[y - 1]
                else:
                    d = base64.b64decode(p[3])
                    s = 0
                    for b in d:
                        s = (s * 31 + b) & 0xffffffff
                    if len(d) == w * 2 and s == int(p[2], 16):
                        rows[y] = d
            except (ValueError, IndexError):
                pass   # a damaged row stays black and is counted below
            return None
        if l.startswith(b'@E'):
            if i >= 20000:             # a page of a film: 20000 + number x 100000 + ms
                n, ms = divmod(i - 20000, 100000)
                if n == 0 or not getattr(self, 'film', None):
                    self.film = os.path.join(ROOT, 'logs', 'film', time.strftime('%Y%m%d-%H%M%S'))
                    os.makedirs(self.film, exist_ok=True)
                png(os.path.join(self.film, '%03d-%05d.png' % (n, ms)), w, h,
                    [rows.get(y, b'\x1f\xf8' * w) for y in range(h)])     # a lost row is magenta, never black
                self.shot = None
                return b'OP2 FILM: page %d at %d ms, %d rows missing' % (n, ms, h - len(rows))
            os.makedirs(os.path.join(ROOT, 'logs', 'shots'), exist_ok=True)
            path = os.path.join(ROOT, 'logs', 'shots', time.strftime('%Y%m%d-%H%M%S.png'))
            png(path, w, h, [rows.get(y, bytes(w * 2)) for y in range(h)])
            self.shot = None
            return b'OP2 REMOTE: saved %s (surface %d, %dx%d, %d rows missing)' % (
                path.encode(), i, w, h, h - len(rows))
        return l


def in_twrp():
    try:
        out = subprocess.run(['adb', 'devices'], capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return False
    return any(l.endswith('recovery') for l in out.split('\n'))


def record(log, seconds):
    end = time.time() + seconds
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    srv = socket.socket(socket.AF_UNIX)
    srv.bind(SOCK)
    os.chmod(SOCK, 0o600)
    srv.listen(4)
    out, shots, fd, buf, clients = open(log, 'ab', 0), Shots(), -1, b'', []
    todo, not_before, checked = [], 0.0, time.time()
    while time.time() < end:
        if fd < 0:
            ports = glob.glob('/dev/cu.usbmodem*')
            if ports:
                try:
                    fd = os.open(ports[0], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                    tty.setraw(fd, termios.TCSANOW)   # no echo: the log must not come back to the phone as input
                    print('port open', flush=True)
                except (OSError, termios.error):
                    if fd >= 0:
                        os.close(fd)
                    fd = -1
            if fd < 0 and time.time() - checked > 5:
                checked = time.time()
                if in_twrp():
                    print('phone is back in recovery', flush=True)
                    break
        ready = select.select([srv] + ([fd] if fd >= 0 else []), [], [], 0.1)[0]
        if srv in ready:
            c = srv.accept()[0]
            c.settimeout(2)
            try:
                todo += [x.strip() for x in c.recv(4096).decode('ascii', 'replace').split(';') if x.strip()]
                clients.append(c)
            except OSError:
                c.close()
        if fd not in ready and shots.pages:      # the phone is quiet: decode one page
            out.write((shots.film_page() or b'OP2 FILM: a damaged page') + b'\n')
        if todo and fd >= 0 and time.time() >= not_before:
            cmd = todo.pop(0)
            if cmd.startswith('wait'):
                not_before = time.time() + float(cmd.split()[1])
            else:
                try:
                    os.write(fd, b'@op2 ' + cmd.encode('ascii', 'replace') + b'\n')
                except OSError as e:
                    print('send failed:', e, flush=True)
                not_before = time.time() + 0.15
        if fd in ready:
            try:
                d = os.read(fd, 65536)
            except BlockingIOError:
                continue
            except OSError:
                d = b''
            if not d:
                os.close(fd)
                fd = -1
                print('port closed', flush=True)
                continue
            buf += d
            *lines, buf = buf.split(b'\n')
            for l in lines:
                t = shots.line(l.rstrip(b'\r'))
                if t is None:
                    continue
                out.write(t + b'\n')
                if b'OP2 REMOTE' in t:
                    for c in clients[:]:
                        try:
                            c.sendall(t + b'\n')
                        except OSError:
                            clients.remove(c)
                            c.close()
    while shots.pages:
        out.write((shots.film_page() or b'OP2 FILM: a damaged page') + b'\n')
    out.write(buf)
    os.unlink(SOCK)
    print(log, os.path.getsize(log), 'bytes', flush=True)


def send(text):
    s = socket.socket(socket.AF_UNIX)
    try:
        s.connect(SOCK)
    except OSError:
        sys.exit('op2remote: no recorder is running')
    cmds = [c.strip() for c in text.split(';') if c.strip()]
    s.sendall(text.encode())
    want = sum(1 + c.startswith('shot') for c in cmds if not c.startswith('wait'))
    end = time.time() + 8 + sum(float(c.split()[1]) for c in cmds if c.startswith('wait')) + 4 * len(cmds)
    buf, got = b'', 0
    while got < want and time.time() < end:
        s.settimeout(max(0.1, end - time.time()))
        try:
            d = s.recv(65536)
        except socket.timeout:
            break
        if not d:
            break
        buf += d
        *lines, buf = buf.split(b'\n')
        for l in lines:
            got += 1
            print(l.decode('latin1'), flush=True)
    if got < want:
        sys.exit('op2remote: %d of %d answers' % (got, want))


if __name__ == '__main__':
    if len(sys.argv) == 4 and sys.argv[1] == 'record':
        record(sys.argv[2], float(sys.argv[3]))
    elif len(sys.argv) >= 3 and sys.argv[1] == 'send':
        send(' '.join(sys.argv[2:]))
    else:
        sys.exit(__doc__)
