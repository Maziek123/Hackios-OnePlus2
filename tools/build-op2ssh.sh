#!/usr/bin/env bash
# Build SSH over USB for iOS 15: dash, op2box, dropbear + scp, all carried by one program, out/op2ssh/op2ssh.
# Sources (not in git), unpacked in out/shell: dash-0.5.12 and dropbear-2026.94; checksums below are of their archives.
#   6a474ac46e8b0b32916c4c60df694c82058d3297d8b385b74508030ca4a8f28a  dash-0.5.12.tar.gz (gondor.apana.org.au/~herbert/dash)
#   e098034a843699200c8c977a991fff73159735bf795d5f72ef672c41a6b1ae81  dropbear-2026.94.tar.bz2 (matt.ucc.asn.au/dropbear)
# The public key let in: OP2_SSH_PUB, default ~/.ssh/op2_ios15.pub. Builds only unless --install is passed.
#   SERIAL=<serial> bash tools/build-op2ssh.sh --install   # also write /usr/local/bin/op2ssh in place (phone in TWRP)
# HOST_TEST=1: builds dropbear and dash for this Mac instead, into out/op2ssh/host (the test on 127.0.0.1).
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/env.sh
op2_require_xcode || exit 1
PUB="${OP2_SSH_PUB:-$HOME/.ssh/op2_ios15.pub}"
[ "$(wc -l < "$PUB")" -eq 1 ] && grep -q '^ssh-ed25519 ' "$PUB" || { echo "$PUB: not one ed25519 public key" >&2; exit 1; }
if [ "${HOST_TEST:-0}" = 1 ]; then
  CC="clang"; HOST=(); DASHVARS=(); OUT=$PWD/out/op2ssh/host; SHELLPATH=$OUT/dash; W=out/shell/host
else
  CC="clang -target arm64-apple-ios12.0 -isysroot $IPHONEOS_SDK"; HOST=(--host=aarch64-apple-darwin)
  DASHVARS=(ac_cv_func_stat64=no ac_cv_func_open64=no)   # the iOS SDK has neither
  OUT=$PWD/out/op2ssh; SHELLPATH=/usr/local/bin/dash; W=out/shell/ios
fi
mkdir -p "$OUT" "$W"
for s in dash-0.5.12 dropbear-2026.94; do
  [ -d "out/shell/$s" ] || { echo "missing out/shell/$s" >&2; exit 1; }
  [ -d "$W/$s" ] || cp -R "out/shell/$s" "$W/$s"
done
(
  cd "$W/dash-0.5.12"
  [ -f Makefile ] || ./configure ${HOST[@]+"${HOST[@]}"} --without-libedit "CC=$CC" CC_FOR_BUILD=clang CFLAGS=-O2 \
    ${DASHVARS[@]+"${DASHVARS[@]}"}
  make -j4
)
(
  cd "$W/dropbear-2026.94"
  [ -f .op2-patched ] || { patch -p1 < "$REPO_ROOT/tools/op2ssh-dropbear.patch"; touch .op2-patched; }
  cat > localoptions.h <<EOF
/* OnePlus 2, iOS 15 (tools/build-op2ssh.sh): root over the USB cable with one ed25519 key, nothing else */
#define OP2_SHELL "$SHELLPATH"
#define DROPBEAR_SVR_PASSWORD_AUTH 0
#define DROPBEAR_SVR_DROP_PRIVS 0   /* iOS has no setresgid(); stream forwarding needs it, so that is off too */
#define DROPBEAR_SVR_LOCALSTREAMFWD 0
#define DROPBEAR_SVR_REMOTESTREAMFWD 0
#define DROPBEAR_SVR_LOCALTCPFWD 0
#define DROPBEAR_SVR_REMOTETCPFWD 0
#define DROPBEAR_SVR_AGENTFWD 0
#define DROPBEAR_X11FWD 0
#define DROPBEAR_RSA 0
#define DROPBEAR_ECDSA 0
#define DROPBEAR_SFTPSERVER 0
#define DO_MOTD 0
#define ED25519_PRIV_FILENAME "/usr/local/etc/op2ssh/host_ed25519"
#define DEFAULT_PATH "/usr/local/bin:/usr/bin:/bin"
#define DEFAULT_ROOT_PATH "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
EOF
  [ -f Makefile ] || ./configure ${HOST[@]+"${HOST[@]}"} "CC=$CC" CC_FOR_BUILD=clang CFLAGS=-O2 --disable-zlib --disable-lastlog \
    --disable-utmp --disable-utmpx --disable-wtmp --disable-wtmpx --disable-pututline --disable-pututxline --disable-shadow
  make -j4 PROGRAMS="dropbear scp dropbearkey"
)
cp "$W/dash-0.5.12/src/dash" "$OUT/dash"
for b in dropbear scp dropbearkey; do cp "$W/dropbear-2026.94/$b" "$OUT/$b"; done
[ "${HOST_TEST:-0}" = 1 ] && { echo "built for this Mac: $OUT"; exit 0; }
rm -f "$OUT/dropbearkey"
$CC -O2 -Wall -Wextra -o "$OUT/op2box" userland/op2ssh/op2box.c
for b in dash dropbear scp op2box; do strip -x "$OUT/$b"; codesign -s - --force "$OUT/$b"; done
cp "$PUB" "$OUT/authorized_keys"
$CC -O2 -Wall -Wextra -DDASH_BIN="\"$OUT/dash\"" -DBOX_BIN="\"$OUT/op2box\"" -DDROPBEAR_BIN="\"$OUT/dropbear\"" \
  -DSCP_BIN="\"$OUT/scp\"" -DAUTHKEYS_BIN="\"$OUT/authorized_keys\"" -o "$OUT/op2ssh" userland/op2ssh/op2ssh.c
strip -x "$OUT/op2ssh"; codesign -s - -i com.op2.ssh --force "$OUT/op2ssh"
ls -l "$OUT" | awk '{print $5, $9}'
if [ "${1:-}" = "--install" ]; then
  : "${SERIAL:?set SERIAL=<serial>, the phone serial from adb devices}"
  SLOT=/usr/local/bin/op2ssh
  python3 -I tools/op2hfsw.py --adb "$SERIAL" replay
  python3 -I tools/op2hfsw.py --adb "$SERIAL" write "$SLOT" 0 "$OUT/op2ssh"
  n=$(stat -f %z "$OUT/op2ssh")
  python3 -I tools/op2hfsw.py --adb "$SERIAL" read "$SLOT" 0 "$n" "$OUT/op2ssh.check"
  cmp "$OUT/op2ssh" "$OUT/op2ssh.check" && rm -f "$OUT/op2ssh.check" && echo "installed $SLOT ($n bytes), verified"
fi
