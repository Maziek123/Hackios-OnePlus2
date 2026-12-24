#!/usr/bin/env bash
# setup.sh: set up one iOS 15 boot of the OnePlus 2 (branch ios15).
#   1. warning + disclaimer ("yes" to go on)
#   1b. optional fresh install (--install): IPSW guide, drag-and-drop the IPSW, build the iOS root filesystem
#      (sudo tools/mkop2root15.py), and only after the typed phrase ERASE USERDATA write it to the phone's userdata
#      partition from TWRP (tools/flash_userdata.py)
#   2. choose boot-args (menu, or flags); the full command line and its length are shown (max 249 bytes)
#   3. build out/xnu-boot.img with tools/build-ios15-i2.sh (--no-xnu repackage by default; --full-build for the kernel)
#   4. only after confirmation: RAM-boot it the way tools/boot-daily.sh does (BCB cookie armed from TWRP over adb,
#      then `fastboot boot`), and optionally wait for the reset and pull the log with tools/pull-log.sh.
# It never uses `fastboot flash`, never erases or formats, writes the userdata partition only in the fresh-install step
# (flash_userdata.py from TWRP, after the typed phrase), never stores a serial and never changes voltages: for the boot
# it only chooses boot-args. Run ./setup.sh --help for the flags.
set -euo pipefail
cd "$(dirname "$0")"

IMG=out/xnu-boot.img
MAX_CMDLINE=249                    # build-ios15-i2.sh refuses 250 and more (the payload holds 255)
DEADLINE_MIN=30
DEADLINE_MAX=900
COOLDOWN_S=20                      # heat cooldown; deliberately not configurable
ROOTFS_IMG=out/ios15-userdata.dmg  # tools/mkop2root15.py's output
IPSW_NAME=iPhone_5.5_15.6_19G71_Restore.ipsw
IPSW_BYTES=5425754235              # Apple's file for iPhone8,2, iOS 15.6 (19G71)
ROOT_DMG=078-33950-077.dmg         # the root filesystem inside it (mkop2root15.py ROOT_DMG)
ROOTFS_BYTES=12884901888           # 12 GiB: mkop2root15.py's default SIZE_GB=12, fully allocated
ERASE_PHRASE="ERASE USERDATA"

# ---------------------------------------------------------------------------------------------------------------
# Defaults: the command line used today (2026-12-09)
# ---------------------------------------------------------------------------------------------------------------
FIXED_KFLAGS="-v debug=0x8 serial=3"
FIXED_ROOT="rd=emmcroot0 emmcroot=userdata emmcrw=1 rootrw=1"
set_defaults() {
	CPUS=4
	BOOST=0
	DEADLINE=300
	METAL=3
	DIRECT=auto                    # auto | 0 | 1  (op2fb_direct)
	KICK60=1
	DISPSIZE=1
	VSYNC_US=16667
	NOEXEC="callservicesd,corespeechd,@bg"
	PSNAP1=120
	PSNAP=60
	XFER=1
	NUDGE=0                        # today's line carries op2nudge=0
	STARTUP_DEBUG=1
	EXTRA_USER=""
	FULL_BUILD=0
}
set_defaults

ASSUME_YES=0
MODE=ask                           # ask | boot | install
IPSW=""
FLASH=ask                          # ask | 1 | 0
DRY_RUN=0
NO_BOOT=0
PULL=ask                           # ask | 1 | 0

# Keys the tool manages itself (refused in the free-text field so nothing is duplicated or overridden)
MANAGED_KEYS="-v debug serial startup_debug -enable_kprintf_spam cpus keepsyms op2_deadline rd emmcroot emmcrw rootrw"
MANAGED_KEYS="$MANAGED_KEYS op2psnap1 op2psnap op2dispsize op2vsync_us op2noexec metal op2nudge op2fb_direct op2kick60"
MANAGED_KEYS="$MANAGED_KEYS op2xfer op2_cpuboost"
# Keys that remove a safety net (the deadline, the thermal thread's 70 C throttle and 90 C cutoff): never accepted
FORBIDDEN_KEYS="op2_deadline op2_therm op2_thot op2_tcrit"

# ---------------------------------------------------------------------------------------------------------------
# Output helpers
# ---------------------------------------------------------------------------------------------------------------
if [ -t 1 ]; then
	B=$'\033[1m'; R=$'\033[31m'; Y=$'\033[33m'; G=$'\033[32m'; N=$'\033[0m'
else
	B=""; R=""; Y=""; G=""; N=""
fi
die()  { echo "${R}setup.sh: $*${N}" >&2; exit 1; }
note() { echo "${Y}$*${N}"; }

usage() {
	cat <<'EOF'
Usage: ./setup.sh [options]

Sets up one iOS 15 boot of the OnePlus 2: choose boot-args, build out/xnu-boot.img, and (only after you
confirm) RAM-boot it with `fastboot boot` after arming the TWRP recovery cookie. Never uses `fastboot flash`.
Without --yes an interactive menu lets you change every setting below.

Fresh install (first time, or a new iOS volume):
  --install            IPSW -> iOS root filesystem -> optional install to the phone -> boot (default: boot only)
  --ipsw PATH          Apple's iPhone_5.5_15.6_19G71_Restore.ipsw (implies --install; otherwise you drag it in)
  --flash / --no-flash write out/ios15-userdata.dmg to the phone's userdata partition (default: ask, answer NO).
                       ERASES the whole partition. Always needs the typed phrase ERASE USERDATA, even with --yes.

Boot-args (defaults = today's command line):
  --cpus N             cpus=N, 1..8 (default 4). This kernel starts only the 4 A53 cores: above 4 still gives 4.
  --boost / --no-boost op2_cpuboost=1: the 1536 MHz turbo step (default OFF: it was the heat source, 71-76 C)
  --deadline S         op2_deadline in seconds, 30..900 (default 300): reset into TWRP after S seconds
  --metal N            GPU level 0..3 (default 3): 0 CPU drawing, 2 backboardd on the GPU, 3 every process (512 MB pool)
  --direct auto|0|1    op2fb_direct: direct scanout (auto = on when metal>=2; 0 = off; 1 = forced on)
  --no-kick60          op2kick60=0: panel kicks not timed to the TE signal
  --no-dispsize        drop op2dispsize=1 (report the panel's 1080x1920 to iOS)
  --vsync-us N         op2vsync_us (default 16667 = 60 Hz; 4000..1000000; "default" = leave it out, the kernel
                       uses 16667 too: saves 18 bytes)
  --noexec LIST        op2noexec=LIST, programs refused at start (default callservicesd,corespeechd,@bg; "" = none)
  --psnap1 N           op2psnap1: first process snapshot N s before the deadline (default 120; 0 = skip;
                       "default" = leave it out, kernel default 240)
  --psnap N            op2psnap: second snapshot N s before the deadline (default 60; 0 = off;
                       "default" = leave it out, kernel default 120)
  --no-xfer            op2xfer=0: no MDP transfer probe on the first kicks
  --nudge / --no-nudge Setup idle nudge (default off: op2nudge=0 is emitted; --nudge drops it)
  --no-startup-debug   drop startup_debug=1
  --extra "ARGS"       more boot-args (free text; may not repeat a managed key nor touch the deadline/thermal args)

The whole command line must stay under 250 bytes (max 249); today's default line is 238, so most additions need
something dropped: the tool shows what (e.g. --no-startup-debug frees 16 bytes, --vsync-us default 18).

Build and boot:
  --full-build         build the kernel too (tools/build-ios15.sh MSM8994, slow); default: --no-xnu repackage only
  --no-boot            build the image, never touch adb/fastboot (so no --flash either)
  --dry-run            build nothing, touch nothing: print every command it would run (sudo, flash, build, boot)
  --pull / --no-pull   after booting, wait for the reset and pull the log (tools/pull-log.sh); default: ask
  --yes                accept the disclaimer and the confirmations; skip the menu (the heat cooldown and the
                       ERASE USERDATA phrase still apply; --yes never chooses to flash)
  -h, --help           this text

The phone serial comes from SERIAL=<serial> in the environment, or a prompt when booting. It is never stored.
Examples:
  ./setup.sh                                   # interactive
  ./setup.sh --dry-run --yes                   # show today's default command line and build command
  SERIAL=<serial> ./setup.sh --deadline 600 --yes --pull
  ./setup.sh --install --dry-run               # walk through the fresh install without running anything
EOF
}

# ---------------------------------------------------------------------------------------------------------------
# Arguments
# ---------------------------------------------------------------------------------------------------------------
need_arg() { [ $# -ge 2 ] || die "$1 needs a value (see --help)"; }
while [ $# -gt 0 ]; do
	case "$1" in
	--cpus)             need_arg "$@"; CPUS=$2; shift ;;
	--boost)            BOOST=1 ;;
	--no-boost)         BOOST=0 ;;
	--deadline)         need_arg "$@"; DEADLINE=$2; shift ;;
	--metal)            need_arg "$@"; METAL=$2; shift ;;
	--direct)           need_arg "$@"; DIRECT=$2; shift ;;
	--no-direct)        DIRECT=0 ;;
	--no-kick60)        KICK60=0 ;;
	--no-dispsize)      DISPSIZE=0 ;;
	--vsync-us)         need_arg "$@"; VSYNC_US=$2; [ "$2" = default ] && VSYNC_US=""; shift ;;
	--noexec)           need_arg "$@"; NOEXEC=$2; shift ;;
	--psnap1)           need_arg "$@"; PSNAP1=$2; [ "$2" = default ] && PSNAP1=""; shift ;;
	--psnap)            need_arg "$@"; PSNAP=$2; [ "$2" = default ] && PSNAP=""; shift ;;
	--no-xfer)          XFER=0 ;;
	--nudge)            NUDGE=1 ;;
	--no-nudge)         NUDGE=0 ;;
	--no-startup-debug) STARTUP_DEBUG=0 ;;
	--extra)            need_arg "$@"; EXTRA_USER=$2; shift ;;
	--full-build)       FULL_BUILD=1 ;;
	--install)          MODE=install ;;
	--ipsw)             need_arg "$@"; IPSW=$2; MODE=install; shift ;;
	--flash)            FLASH=1; MODE=install ;;
	--no-flash)         FLASH=0 ;;
	--no-boot)          NO_BOOT=1 ;;
	--dry-run)          DRY_RUN=1 ;;
	--pull)             PULL=1 ;;
	--no-pull)          PULL=0 ;;
	--yes|-y)           ASSUME_YES=1 ;;
	-h|--help)          usage; exit 0 ;;
	*)                  die "unknown option: $1 (see --help)" ;;
	esac
	shift
done

[ "$(id -u)" != 0 ] || die "run setup.sh as your own user, not with sudo: it asks sudo only for the root filesystem build."
[ "$NO_BOOT" = 0 ] || [ "$FLASH" != 1 ] || die "--no-boot never touches the phone, so it cannot be combined with --flash."

# ---------------------------------------------------------------------------------------------------------------
# Input (prompts read the terminal when there is one, else stdin)
# ---------------------------------------------------------------------------------------------------------------
if [ -t 0 ]; then INTERACTIVE=1; else INTERACTIVE=0; fi
ask() {   # ask "prompt" -> REPLY; end of input stops the tool
	REPLY=""
	printf '%s' "$1"
	if ! IFS= read -r REPLY; then
		echo
		die "end of input; stopped here."
	fi
	return 0
}
confirm() {   # confirm "question" -> 0 on y/yes; --yes answers yes
	if [ "$ASSUME_YES" = 1 ]; then
		echo "$1 [y/N] yes (--yes)"
		return 0
	fi
	ask "$1 [y/N] "
	case "$(printf '%s' "$REPLY" | tr '[:upper:]' '[:lower:]')" in
	y|yes) return 0 ;;
	*)     return 1 ;;
	esac
}
is_uint() { [[ "$1" =~ ^[0-9]+$ ]] && [ ${#1} -le 7 ]; }
q() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }

# ---------------------------------------------------------------------------------------------------------------
# 1. Warning and disclaimer
# ---------------------------------------------------------------------------------------------------------------
cat <<EOF
${B}${R}================================================================================
 WARNING: iOS 15 on the OnePlus 2 is an EXPERIMENTAL port
================================================================================${N}
 * The phone RAM-boots a test kernel. It can hang or freeze at any point; then it
   stays hung until the software deadline (op2_deadline) resets it into TWRP.
 * The phone gets warm. The kernel throttles the CPU below 800 MHz above 70 C and
   resets at 90 C, but watch it and do not leave it in a closed space or a case.
 * Volume/Power buttons doesn't work for now. The deadline and the TWRP
   recovery cookie (armed before every boot) are then the ONLY way back.
 * Never "fastboot flash" anything. This tool boots only with "fastboot boot" (a RAM
   boot) and never erases or formats. It writes the userdata partition ONLY in the
   fresh-install step, through tools/flash_userdata.py from TWRP, after you type
   "ERASE USERDATA". Otherwise it writes only the 14-byte recovery cookie in "misc",
   the same as tools/boot-daily.sh.

* I am not responsible for bricked devices, dead SD cards, thermonuclear war, 
or you getting fired because the alarm app failed.
* YOU are choosing to make these modifications, and if you point the finger 
at me for messing up your device, I will laugh at you.

EOF
if [ "$ASSUME_YES" = 1 ]; then
	echo "Type \"yes\" to continue: yes (--yes)"
else
	ask 'Type "yes" to continue: '
	[ "$REPLY" = "yes" ] || die "not confirmed; nothing done."
fi

# ---------------------------------------------------------------------------------------------------------------
# 1b. Fresh install: IPSW -> iOS root filesystem -> optional install to the phone
# ---------------------------------------------------------------------------------------------------------------
PARSED=""
parse_dropped() {   # one path as Terminal/iTerm paste a dropped file -> PARSED; 1 = none, several or unbalanced
	if parse_shell_word "$1"; then return 0; fi
	local raw=$1                                        # a path typed by hand, spaces unescaped: take it as is
	raw="${raw#"${raw%%[![:space:]]*}"}"; raw="${raw%"${raw##*[![:space:]]}"}"
	if [ -n "$raw" ] && [ -f "$raw" ]; then PARSED=$raw; return 0; fi
	return 1
}
parse_shell_word() {
	local s=$1 c i n=${#1} state=n out="" words=0 inword=0
	for ((i = 0; i < n; i++)); do
		c=${s:i:1}
		if [ "$state" = s ]; then                       # inside '...': everything literal
			if [ "$c" = "'" ]; then state=n; else out="$out$c"; fi
			continue
		fi
		if [ "$state" = d ]; then                       # inside "...": \" \\ \$ \` are escapes
			if [ "$c" = '"' ]; then
				state=n
			elif [ "$c" = '\' ] && [ $((i + 1)) -lt "$n" ] && [[ "${s:i+1:1}" == [\"\\\$\`] ]]; then
				i=$((i + 1)); out="$out${s:i:1}"
			else
				out="$out$c"
			fi
			continue
		fi
		case "$c" in
		' '|$'\t'|$'\r'|$'\n')                          # unescaped blank: ends a word (Terminal adds one at the end)
			if [ "$inword" = 1 ]; then words=$((words + 1)); inword=0; fi
			continue ;;
		esac
		if [ "$inword" = 0 ]; then
			[ "$words" -ge 1 ] && return 1              # a second word: more than one file dropped
			inword=1
		fi
		case "$c" in
		'\') if [ $((i + 1)) -lt "$n" ]; then i=$((i + 1)); out="$out${s:i:1}"; fi ;;
		"'") state=s ;;
		'"') state=d ;;
		*)   out="$out$c" ;;
		esac
	done
	[ "$state" = n ] || return 1
	[ "$inword" = 1 ] && words=$((words + 1))
	[ "$words" = 1 ] && [ -n "$out" ] || return 1
	case "$out" in
	"~")   out=$HOME ;;
	"~/"*) out="$HOME/${out#"~/"}" ;;
	file://*)
		out=${out#file://}; out=${out#localhost}
		out=$(python3 -I -c 'import sys, urllib.parse; print(urllib.parse.unquote(sys.argv[1]))' "$out") ;;
	esac
	PARSED=$out
	return 0
}

ROOTDMG_SIZE=0
check_ipsw() {   # $1 = path: reads the IPSW's zip directory and BuildManifest (read-only) -> ROOTDMG_SIZE
	local f=$1 out size base
	[ -f "$f" ] || { note "Not a file: $f"; return 1; }
	case "$(printf '%s' "$f" | tr '[:upper:]' '[:lower:]')" in
	*.ipsw) ;;
	*) note "Not an .ipsw file: $f"; return 1 ;;
	esac
	base=$(basename "$f")
	if [ "$base" != "$IPSW_NAME" ]; then
		note "The file is called '$base', not $IPSW_NAME (iOS 15.6, build 19G71, iPhone 6s Plus)."
		note "The root filesystem builder is made for that exact build; the contents are checked next."
		confirm "Use this file anyway?" || return 1
	fi
	size=$(stat -f %z "$f")
	if [ "$size" != "$IPSW_BYTES" ]; then
		note "Size: $size bytes; Apple's $IPSW_NAME is $IPSW_BYTES. An unfinished or different download?"
		confirm "Continue with this file?" || return 1
	fi
	out=$(python3 -I - "$f" "$ROOT_DMG" <<'PY' 2>&1
import sys, zipfile, plistlib
try:
    z = zipfile.ZipFile(sys.argv[1])
    m = plistlib.loads(z.read('BuildManifest.plist'))
    info = z.getinfo(sys.argv[2])
except Exception as e:
    sys.exit(f"cannot read it as an iOS 15.6 IPSW: {e}")
ver, build, types = m.get('ProductVersion'), m.get('ProductBuildVersion'), m.get('SupportedProductTypes') or []
if (ver, build) != ('15.6', '19G71') or 'iPhone8,2' not in types:
    sys.exit(f"this IPSW is iOS {ver} ({build}) for {', '.join(types)}; needed: iOS 15.6 (19G71) for iPhone8,2")
print(info.file_size)
PY
	) || { note "$out"; return 1; }
	ROOTDMG_SIZE=$out
	echo "${G}IPSW ok:${N} iOS 15.6 (19G71) for iPhone8,2, $size bytes; root filesystem $ROOT_DMG $ROOTDMG_SIZE bytes."
	return 0
}

ipsw_guide() {
	cat <<EOF

${B}Getting Apple's iOS 15.6 IPSW${N}
Apple's IPSW is NOT included in this repository: you download it yourself, from Apple's servers.
  1. Open https://ipsw.me in a browser.
  2. Choose iPhone, then iPhone 6s Plus.
  3. Choose iOS 15.6, build 19G71. This exact build is required: the root filesystem builder
     (tools/mkop2root15.py) is made for it and the kernel is its exact source (xnu-8020.140.41).
  4. Download $IPSW_NAME
     ($IPSW_BYTES bytes, about 5.4 GB). It may be listed as signed or unsigned; that does not matter here.
  5. ipsw.me shows a SHA1 checksum for the file: this tool can compute the file's SHA1 for you to compare.
EOF
}

GIB=1073741824
human_gb() { awk -v b="$1" 'BEGIN { printf "%.1f GB", b / 1e9 }'; }

fresh_install() {
	local reuse=0 need avail have cmd f
	echo
	echo "${B}Fresh install${N}: Apple's IPSW -> iOS root filesystem ($ROOTFS_IMG) -> optional install to the phone -> boot"

	# --- the root filesystem image: reuse or build ---
	if [ -z "$IPSW" ] && [ -f "$ROOTFS_IMG" ]; then
		echo "$ROOTFS_IMG already exists: $(stat -f '%z bytes, built %Sm' -t '%Y-%m-%d %H:%M' "$ROOTFS_IMG")."
		if [ "$ASSUME_YES" = 1 ]; then
			echo "Reuse it (no new build)? [Y/n] yes (--yes)"; reuse=1
		else
			ask "Reuse it (no new build)? [Y/n] "
			case "$(printf '%s' "$REPLY" | tr '[:upper:]' '[:lower:]')" in n|no) reuse=0 ;; *) reuse=1 ;; esac
		fi
	fi

	if [ "$reuse" = 0 ]; then
		if [ -n "$IPSW" ]; then
			parse_dropped "$IPSW" || die "cannot read the --ipsw path: $IPSW"
			IPSW=$PARSED
			check_ipsw "$IPSW" || die "not a usable IPSW; nothing built."
		else
			ipsw_guide
			while :; do
				echo
				ask "Drag the .ipsw file into this Terminal window and press Enter (q = quit): "
				[ "$REPLY" = q ] && { echo "nothing done."; exit 0; }
				if ! parse_dropped "$REPLY"; then
					note "Could not read one file path from that (drop a single file, or type its path)."
					continue
				fi
				check_ipsw "$PARSED" && { IPSW=$PARSED; break; }
			done
		fi
		echo "File: $IPSW"
		if [ "$ASSUME_YES" = 0 ] && confirm "Compute its SHA1 to compare with ipsw.me (reads the whole file, a minute or so)?"; then
			echo "  shasum -a 1 $(q "$IPSW")"
			shasum -a 1 "$IPSW" | awk '{ print "  SHA1: " $1 }'
			echo "  Compare it with the SHA1 on ipsw.me; if they differ, download the file again."
			confirm "Does it match?" || die "SHA1 not confirmed; nothing built."
		fi

		# --- prerequisites and free space ---
		[ -d out/op2audio-ios15/OP2NullAudio.driver ] || die "out/op2audio-ios15/OP2NullAudio.driver is missing: the builder
  installs this silent audio device and stops without it. Build it first: bash userland/op2audio/build-ios15.sh"
		[ -f out/op2metal-ios15/OP2Metal.bundle/OP2Metal ] && [ -f out/mesa-ios15/out/op2mtl.dylib ] || {
			note "Note: the GPU userland is not built (out/op2metal-ios15, out/mesa-ios15): its slots on the volume stay"
			note "      empty (zeros). Build it (userland/OP2Metal/build-ios15.sh, tools/mesa-ios15.sh) for metal>=2,"
			note "      or choose metal 0 below."
		}
		for f in hdiutil rsync diskutil sudo python3; do command -v "$f" >/dev/null || die "$f not found"; done
		mkdir -p out
		avail=$(( $(df -Pk out | awk 'NR == 2 { print $4 }') * 1024 ))
		have=0
		[ -f "$ROOTFS_IMG" ] && have=$(stat -f %z "$ROOTFS_IMG")      # the builder deletes the old image first
		need=$(( ROOTDMG_SIZE + ROOTFS_BYTES + 2 * GIB ))
		echo "Disk space: needs $(human_gb "$need") in out/ (extracted $ROOT_DMG + the 12 GiB image + 2 GiB margin);"
		echo "            free $(human_gb "$avail")$( [ "$have" -gt 0 ] && echo " + $(human_gb "$have") from the old image it replaces")."
		[ $(( avail + have )) -ge "$need" ] || die "not enough free disk space for the build; free $(human_gb $(( need - avail - have ))) more."

		# --- build ---
		cmd="sudo python3 tools/mkop2root15.py $(q "$IPSW")"
		cat <<EOF

${B}Build the iOS root filesystem${N}
  $cmd
  * runs as root (sudo asks for your Mac password itself; this tool never sees it): it mounts Apple's image
    and keeps Apple's file owners
  * extracts $ROOT_DMG ($(human_gb "$ROOTDMG_SIZE")) next to the output, creates a 12 GiB case-sensitive journaled
    HFS+ image, copies the whole root filesystem into it and applies the generic tweaks; several minutes or more
  * writes $ROOTFS_IMG$( [ "$have" -gt 0 ] && echo " (REPLACES the existing one)"); nothing on the phone changes
EOF
		if [ "$DRY_RUN" = 1 ]; then
			echo "--dry-run: not run."
		else
			confirm "Run it now?" || { echo "nothing built."; exit 0; }
			set +e
			sudo python3 tools/mkop2root15.py "$IPSW"
			rc=$?
			set -e
			[ "$rc" = 0 ] || die "the root filesystem build failed (exit $rc)."
			[ -f "$ROOTFS_IMG" ] || die "$ROOTFS_IMG is missing after the build."
		fi
	fi

	if [ "$DRY_RUN" = 0 ] || [ "$reuse" = 1 ]; then
		[ -f "$ROOTFS_IMG" ] || die "$ROOTFS_IMG is missing."
		local hx
		hx=$(dd if="$ROOTFS_IMG" bs=1 skip=1024 count=2 2>/dev/null || true)
		[ "$hx" = HX ] || die "$ROOTFS_IMG has no HFSX volume header (found '$hx'); not using it."
		echo "${G}$ROOTFS_IMG ok${N} ($(stat -f %z "$ROOTFS_IMG") bytes, HFSX header)."
	fi

	install_to_phone
	return 0
}

install_to_phone() {
	local dev size_cmd psize mounted tail_off flash_cmd rc tailhx
	if [ "$FLASH" = 0 ]; then
		echo "Not installing on the phone (--no-flash). Later: ./setup.sh --install --flash"
		return 0
	fi
	if [ "$NO_BOOT" = 1 ]; then
		echo "--no-boot: the phone is not touched, so nothing is installed on it."
		return 0
	fi
	cat <<EOF

${B}${R}################################################################################
##              INSTALL ON THE PHONE = ERASE THE USERDATA PARTITION           ##
################################################################################${N}${B}
  * This OVERWRITES the phone's whole userdata partition: all Android data in it
    (apps, photos, files on the internal storage) and any existing iOS install.
    It cannot be undone. Back up anything you want to keep first.
  * It writes about 13 GB ($ROOTFS_BYTES bytes) to the eMMC; that takes a long
    time. The phone must be in TWRP and stay connected the whole time.
  * The iOS volume needs room: the OnePlus 2 64 GB model has a 59 GB userdata
    partition, of which iOS uses the first 12.9 GB. The size is checked first.
  * It uses tools/flash_userdata.py from TWRP (adb + busybox nc + gunzip + dd).
    Never "fastboot flash", never erase or format.
${R}################################################################################${N}
EOF
	if [ "$FLASH" = ask ]; then
		if [ "$ASSUME_YES" = 1 ]; then
			echo "Install it on the phone now? [y/N] no (--yes never chooses to flash; use --flash)"
			FLASH=0
		else
			ask "Install it on the phone now? [y/N] "
			case "$(printf '%s' "$REPLY" | tr '[:upper:]' '[:lower:]')" in y|yes) FLASH=1 ;; *) FLASH=0 ;; esac
		fi
		if [ "$FLASH" = 0 ]; then
			echo "Not installing. Later: ./setup.sh --install --flash"
			return 0
		fi
	fi

	dev=/dev/block/bootdevice/by-name/userdata
	tail_off=$(( (ROOTFS_BYTES - 1024) / 512 ))
	flash_cmd="ANDROID_SERIAL=<serial> python3 tools/flash_userdata.py $ROOTFS_IMG"
	if [ "$DRY_RUN" = 1 ]; then
		echo
		echo "--dry-run: a real run would ask for SERIAL (unless set) and check, reading only:"
		echo "  adb -s <serial> get-state                                   # must be: recovery (TWRP)"
		echo "  adb -s <serial> shell blockdev --getsize64 $dev   # must be >= $ROOTFS_BYTES"
		echo "  adb -s <serial> shell grep ' /data ' /proc/mounts           # must be empty (else unmount /data in TWRP)"
		echo "then ask for the phrase below, and only then write and verify:"
		echo "  $flash_cmd"
		echo "  adb -s <serial> shell \"dd if=$dev bs=512 skip=$tail_off count=1 2>/dev/null | head -c 2\"   # must be HX"
		ask "Type \"$ERASE_PHRASE\" to erase userdata and install iOS: "
		[ "$REPLY" = "$ERASE_PHRASE" ] || die "phrase not typed; nothing installed."
		echo "--dry-run: nothing installed."
		return 0
	fi

	command -v adb >/dev/null || die "adb not found (Android platform-tools)."
	get_serial
	local state
	state=$(adb -s "$SERIAL" get-state 2>/dev/null || true)
	[ "$state" = "recovery" ] || die "the phone is not in TWRP over adb (get-state: '${state:-none}'). Boot TWRP first; nothing installed."
	psize=$(adb -s "$SERIAL" shell "blockdev --getsize64 $dev 2>/dev/null" | tr -d '\r' || true)
	is_uint_big "$psize" || die "could not read the size of the userdata partition ('$psize'); nothing installed."
	echo "userdata partition: $psize bytes ($(human_gb "$psize")); the image: $ROOTFS_BYTES bytes."
	[ "$psize" -ge "$ROOTFS_BYTES" ] || die "the userdata partition is smaller than the iOS volume; nothing installed."
	mounted=$(adb -s "$SERIAL" shell "grep ' /data ' /proc/mounts" | tr -d '\r' || true)
	if [ -n "$mounted" ]; then
		note "TWRP has /data mounted ($mounted)."
		note "Writing under a mounted file system lets TWRP write its metadata back over the new volume later."
		die "unmount it first: in TWRP, Mount, untick Data (and Internal Storage); then run this again. Nothing installed."
	fi

	echo
	echo "Will run: ANDROID_SERIAL=$SERIAL python3 tools/flash_userdata.py $ROOTFS_IMG"
	ask "Type \"$ERASE_PHRASE\" to erase userdata and install iOS: "
	[ "$REPLY" = "$ERASE_PHRASE" ] || die "phrase not typed; nothing installed."
	set +e
	ANDROID_SERIAL="$SERIAL" python3 tools/flash_userdata.py "$ROOTFS_IMG"
	rc=$?
	set -e
	[ "$rc" = 0 ] || die "flash_userdata.py failed (exit $rc). The phone stays in TWRP (cookie armed by it if it got that
  far). Do not boot iOS from a half-written volume: run the install again."
	# flash_userdata.py checks the header at the start; the alternate header at the end shows the whole stream landed
	tailhx=$(adb -s "$SERIAL" shell "dd if=$dev bs=512 skip=$tail_off count=1 2>/dev/null | head -c 2" | tr -d '\r' || true)
	[ "$tailhx" = HX ] || die "the end of the volume does not read back (alternate header '$tailhx', want HX). Not booting."
	echo "${G}Installed:${N} both HFSX volume headers read back from the phone."
	return 0
}
is_uint_big() { [[ "$1" =~ ^[0-9]+$ ]]; }

get_serial() {
	if [ -z "${SERIAL:-}" ]; then
		ask "Phone serial (from 'adb devices'; not stored anywhere): "
		SERIAL=$REPLY
	fi
	[[ "$SERIAL" =~ ^[A-Za-z0-9._:-]+$ ]] || die "no valid serial given; stopped."
	return 0
}

if [ "$MODE" = ask ]; then
	if [ "$ASSUME_YES" = 1 ] || [ "$INTERACTIVE" = 0 ]; then
		MODE=boot
	else
		echo
		echo "${B}What do you want to do?${N}"
		echo "  1) Boot only: choose boot-args, build the boot image, boot (the phone already has iOS 15)"
		echo "  2) Fresh install: IPSW -> iOS root filesystem -> optional install to the phone -> boot"
		ask "Choose 1 or 2 [1]: "
		case "$REPLY" in 2) MODE=install ;; ""|1) MODE=boot ;; *) die "no such choice: $REPLY" ;; esac
	fi
fi
[ "$MODE" = install ] && fresh_install

# ---------------------------------------------------------------------------------------------------------------
# 2. Boot-args
# ---------------------------------------------------------------------------------------------------------------
KFLAGS=""; EXTRA=""; CMDLINE=""; ERRORS=""

compose() {
	KFLAGS=$FIXED_KFLAGS
	[ "$STARTUP_DEBUG" = 1 ] && KFLAGS="$KFLAGS startup_debug=1"
	EXTRA=$FIXED_ROOT
	[ -n "$PSNAP1" ] && EXTRA="$EXTRA op2psnap1=$PSNAP1"
	[ -n "$PSNAP" ] && EXTRA="$EXTRA op2psnap=$PSNAP"
	[ "$DISPSIZE" = 1 ] && EXTRA="$EXTRA op2dispsize=1"
	[ -n "$VSYNC_US" ] && EXTRA="$EXTRA op2vsync_us=$VSYNC_US"
	[ -n "$NOEXEC" ] && EXTRA="$EXTRA op2noexec=$NOEXEC"
	EXTRA="$EXTRA metal=$METAL"
	[ "$NUDGE" = 0 ] && EXTRA="$EXTRA op2nudge=0"
	[ "$DIRECT" != auto ] && EXTRA="$EXTRA op2fb_direct=$DIRECT"
	[ "$KICK60" = 0 ] && EXTRA="$EXTRA op2kick60=0"
	[ "$XFER" = 0 ] && EXTRA="$EXTRA op2xfer=0"
	[ "$BOOST" = 1 ] && EXTRA="$EXTRA op2_cpuboost=1"
	[ -n "$EXTRA_USER" ] && EXTRA="$EXTRA $EXTRA_USER"
	# exactly as tools/build-ios15-i2.sh puts it together (RAMDISK is always cleared)
	CMDLINE="$KFLAGS cpus=$CPUS keepsyms=1 op2_deadline=$DEADLINE${EXTRA:+ $EXTRA}"
	return 0
}

room_hint() {   # what could be dropped, with the bytes each frees (each item costs its length + 1 space)
	[ "$STARTUP_DEBUG" = 1 ] && printf '\n    drop startup_debug=1 (16 bytes; --no-startup-debug, menu 13)'
	[ -n "$VSYNC_US" ] && printf '\n    drop op2vsync_us=%s (%d bytes; the kernel default is 16667: --vsync-us default, menu 8)' \
		"$VSYNC_US" $(( ${#VSYNC_US} + 13 ))
	[ "$NUDGE" = 0 ] && printf '\n    drop op2nudge=0 (11 bytes; the Setup idle nudge comes back on: --nudge, menu 12)'
	[ -n "$PSNAP1" ] && printf '\n    drop op2psnap1=%s (%d bytes; kernel default 240 s: --psnap1 default, menu 10)' \
		"$PSNAP1" $(( ${#PSNAP1} + 11 ))
	[ -n "$PSNAP" ] && printf '\n    drop op2psnap=%s (%d bytes; kernel default 120 s: --psnap default, menu 10)' \
		"$PSNAP" $(( ${#PSNAP} + 10 ))
	[ -n "$NOEXEC" ] && printf '\n    shorten op2noexec=%s (%d bytes in all: --noexec, menu 9)' "$NOEXEC" $(( ${#NOEXEC} + 11 ))
	[ -n "$EXTRA_USER" ] && printf '\n    shorten the extra boot-args (%d bytes: --extra, menu 14)' $(( ${#EXTRA_USER} + 1 ))
	return 0
}

validate() {   # fills ERRORS (one line each); empty = fine
	ERRORS=""
	local e="" tok key seen=" "
	is_uint "$CPUS" && [ "$CPUS" -ge 1 ] && [ "$CPUS" -le 8 ] || e="$e
cpus must be 1..8 (got '$CPUS')"
	if is_uint "$DEADLINE" && [ "$DEADLINE" -ge "$DEADLINE_MIN" ] && [ "$DEADLINE" -le "$DEADLINE_MAX" ]; then :; else
		e="$e
op2_deadline must be $DEADLINE_MIN..$DEADLINE_MAX seconds (got '$DEADLINE'); it is never 0 or empty"
	fi
	is_uint "$METAL" && [ "$METAL" -le 3 ] || e="$e
metal must be 0..3 (got '$METAL')"
	case "$DIRECT" in auto|0|1) ;; *) e="$e
op2fb_direct must be auto, 0 or 1 (got '$DIRECT')" ;; esac
	[ -z "$VSYNC_US" ] || { is_uint "$VSYNC_US" && [ "$VSYNC_US" -ge 4000 ] && [ "$VSYNC_US" -le 1000000 ]; } || e="$e
op2vsync_us must be 4000..1000000 or default (got '$VSYNC_US')"
	[ -z "$PSNAP1" ] || is_uint "$PSNAP1" || e="$e
op2psnap1 must be a number of seconds or default (got '$PSNAP1')"
	[ -z "$PSNAP" ] || is_uint "$PSNAP" || e="$e
op2psnap must be a number of seconds or default (got '$PSNAP')"
	if [ -n "$NOEXEC" ]; then
		[[ "$NOEXEC" =~ ^[A-Za-z0-9._@-]+(,[A-Za-z0-9._@-]+)*$ ]] || e="$e
op2noexec must be comma-separated program names (got '$NOEXEC')"
		[ ${#NOEXEC} -lt 128 ] || e="$e
op2noexec list is ${#NOEXEC} bytes; the kernel reads at most 127"
	fi
	local norm=""
	set -f                                       # no globbing of the free text
	for tok in $EXTRA_USER; do
		norm="${norm:+$norm }$tok"
		if ! [[ "$tok" =~ ^-?[A-Za-z0-9_.-]+(=[A-Za-z0-9_.,@:/+-]*)?$ ]]; then
			e="$e
extra boot-arg '$tok' has characters that are not allowed (letters, digits, _ . , @ : / + - only)"
			continue
		fi
		key=${tok%%=*}
		case " $FORBIDDEN_KEYS " in *" $key "*)
			e="$e
extra boot-arg '$key' is refused: it would weaken the deadline or the thermal protection"; continue ;; esac
		case " $MANAGED_KEYS " in *" $key "*)
			e="$e
extra boot-arg '$key' is already set by this tool: change it in the menu/flags instead"; continue ;; esac
		case "$seen" in *" $key "*) e="$e
extra boot-arg '$key' appears twice" ;; esac
		seen="$seen$key "
	done
	set +f
	EXTRA_USER=$norm                             # single spaces, as it goes into the command line
	compose
	[ ${#CMDLINE} -le "$MAX_CMDLINE" ] || e="$e
the command line is ${#CMDLINE} bytes, $(( ${#CMDLINE} - MAX_CMDLINE )) over the limit of $MAX_CMDLINE. Make room:$(room_hint)"
	ERRORS=${e#$'\n'}
	return 0
}

onoff() { if [ "$1" = 1 ]; then echo on; else echo off; fi; }
direct_desc() {
	case "$DIRECT" in
	auto) if [ "$METAL" -ge 2 ] 2>/dev/null; then echo "auto (on: metal>=2)"; else echo "auto (off: metal<2)"; fi ;;
	0)    echo "off (op2fb_direct=0)" ;;
	1)    echo "forced on (op2fb_direct=1)" ;;
	*)    echo "$DIRECT" ;;
	esac
}

show_settings() {
	compose
	local cpu_note=""
	is_uint "$CPUS" && [ "$CPUS" -gt 4 ] && cpu_note="  (this kernel starts only 4 cores)"
	cat <<EOF

${B}Boot settings${N}
   1) cpus .................. $CPUS$cpu_note
   2) CPU boost (1536 MHz) .. $(onoff "$BOOST")$( [ "$BOOST" = 1 ] && echo "  op2_cpuboost=1, runs hot")
   3) deadline .............. $DEADLINE s  (op2_deadline; reset into TWRP)
   4) metal (GPU level) ..... $METAL  (0 CPU drawing, 2 backboardd on the GPU, 3 every process)
   5) direct scanout ........ $(direct_desc)
   6) kicks timed to TE ..... $(onoff "$KICK60")  (op2kick60)
   7) report 1080x1920 ...... $(onoff "$DISPSIZE")  (op2dispsize=1)
   8) vsync period .......... ${VSYNC_US:-kernel default (16667)}$( [ -n "$VSYNC_US" ] && echo " us") (op2vsync_us)
   9) refused programs ...... ${NOEXEC:-(none)}  (op2noexec)
  10) process snapshots ..... ${PSNAP1:-default 240} s / ${PSNAP:-default 120} s before the deadline  (op2psnap1 / op2psnap)
  11) MDP transfer probe .... $(onoff "$XFER")  (op2xfer)
  12) Setup idle nudge ...... $(onoff "$NUDGE")  (op2nudge)
  13) startup_debug=1 ....... $(onoff "$STARTUP_DEBUG")
  14) extra boot-args ....... ${EXTRA_USER:-(none)}
  15) build ................. $( [ "$FULL_BUILD" = 1 ] && echo "FULL kernel build + image (slow)" || echo "repackage the existing kernel (--no-xnu, fast)")
  Always: $FIXED_KFLAGS keepsyms=1 $FIXED_ROOT

Command line (${#CMDLINE}/$MAX_CMDLINE bytes):
  $CMDLINE
EOF
}

edit_setting() {
	case "$1" in
	1)  ask "cpus (1..8; above 4 is not supported by this kernel and still gives 4 cores) [$CPUS]: "
	    [ -n "$REPLY" ] && CPUS=$REPLY ;;
	2)  if [ "$BOOST" = 1 ]; then BOOST=0; else BOOST=1; fi ;;
	3)  ask "deadline in seconds ($DEADLINE_MIN..$DEADLINE_MAX) [$DEADLINE]: "
	    [ -n "$REPLY" ] && DEADLINE=$REPLY ;;
	4)  ask "metal (0..3) [$METAL]: "
	    [ -n "$REPLY" ] && METAL=$REPLY ;;
	5)  ask "direct scanout: auto, 0 (off) or 1 (forced on) [$DIRECT]: "
	    [ -n "$REPLY" ] && DIRECT=$REPLY ;;
	6)  if [ "$KICK60" = 1 ]; then KICK60=0; else KICK60=1; fi ;;
	7)  if [ "$DISPSIZE" = 1 ]; then DISPSIZE=0; else DISPSIZE=1; fi ;;
	8)  ask "op2vsync_us (16667 = 60 Hz; \"-\" = leave out, kernel default 16667) [${VSYNC_US:--}]: "
	    if [ "$REPLY" = "-" ]; then VSYNC_US=""; elif [ -n "$REPLY" ]; then VSYNC_US=$REPLY; fi ;;
	9)  ask "op2noexec list, comma-separated (\"-\" = none) [${NOEXEC:-none}]: "
	    if [ "$REPLY" = "-" ]; then NOEXEC=""; elif [ -n "$REPLY" ]; then NOEXEC=$REPLY; fi ;;
	10) ask "op2psnap1, seconds before the deadline (0 = skip, \"-\" = leave out: 240) [${PSNAP1:--}]: "
	    if [ "$REPLY" = "-" ]; then PSNAP1=""; elif [ -n "$REPLY" ]; then PSNAP1=$REPLY; fi
	    ask "op2psnap, seconds before the deadline (0 = off, \"-\" = leave out: 120) [${PSNAP:--}]: "
	    if [ "$REPLY" = "-" ]; then PSNAP=""; elif [ -n "$REPLY" ]; then PSNAP=$REPLY; fi ;;
	11) if [ "$XFER" = 1 ]; then XFER=0; else XFER=1; fi ;;
	12) if [ "$NUDGE" = 1 ]; then NUDGE=0; else NUDGE=1; fi ;;
	13) if [ "$STARTUP_DEBUG" = 1 ]; then STARTUP_DEBUG=0; else STARTUP_DEBUG=1; fi ;;
	14) ask "extra boot-args (\"-\" = none) [${EXTRA_USER:-none}]: "
	    if [ "$REPLY" = "-" ]; then EXTRA_USER=""; elif [ -n "$REPLY" ]; then EXTRA_USER=$REPLY; fi ;;
	15) if [ "$FULL_BUILD" = 1 ]; then FULL_BUILD=0; else FULL_BUILD=1; fi ;;
	*)  note "no such item: $1" ;;
	esac
	return 0
}

if [ "$ASSUME_YES" = 0 ] && [ "$INTERACTIVE" = 1 ]; then
	while :; do
		show_settings
		validate
		[ -z "$ERRORS" ] || printf '%s\n' "$ERRORS" | sed "s/^/  ${R}! /;s/\$/${N}/"
		echo
		ask "Number to change, c = continue, d = defaults, q = quit: "
		case "$REPLY" in
		c|C) [ -z "$ERRORS" ] && break; note "fix the errors above first" ;;
		q|Q) echo "nothing done."; exit 0 ;;
		d|D) set_defaults ;;
		"")  ;;
		*)   edit_setting "$REPLY" ;;
		esac
	done
fi

validate
if [ -n "$ERRORS" ]; then
	printf '%s\n' "$ERRORS" | sed 's/^/  ! /' >&2
	die "invalid settings; nothing done."
fi

# ---------------------------------------------------------------------------------------------------------------
# Notes and heat warnings
# ---------------------------------------------------------------------------------------------------------------
echo
if [ "$CPUS" -gt 4 ]; then
	note "Note: cpus=$CPUS. The current kernel only starts the 4 A53 cores (OP2CPU.cpp refuses cpu > 3), so this"
	note "      still gives 4 cores. Allowed, but not supported by this kernel."
fi
if [ "$DEADLINE" -le 60 ]; then
	note "Note: with a deadline of 60 s or less the kernel does not sync the root volume before the reset."
fi
EFF_PSNAP=${PSNAP:-120}
if [ "$EFF_PSNAP" -gt 0 ] && [ "$DEADLINE" -le $((EFF_PSNAP + 30)) ]; then
	note "Note: op2psnap=$EFF_PSNAP needs a deadline above $((EFF_PSNAP + 30)) s; the process snapshots are skipped."
fi

if [ "$BOOST" = 1 ] && [ "$CPUS" -gt 4 ]; then
	cat <<EOF
${B}${R}
################################################################################
##                         !!!  HEAT WARNING  !!!                             ##
################################################################################${N}${B}
  You chose cpus=$CPUS AND the 1536 MHz CPU boost.
  * 4 cores with the boost reached 76 C (against 52-54 C without it, and no
    difference anyone could feel).
  * $CPUS cores with the boost is untested: every core past 4 (the A57 cluster,
    the hot one on the Snapdragon 810) adds heat. 8 would likely pass 90 C,
    the kernel's thermal cutoff, which panics the phone back into TWRP; 5 to 7
    sit between the measured 76 C and that.
  * Above 70 C the kernel throttles the CPU below 800 MHz regardless, so the
    boost buys nothing once it is hot.
  * The current kernel still starts only 4 cores, but treat this as the hot
    setting it is meant to be. Keep the phone out of cases and pockets, on a
    hard surface, and stay with it.
${R}################################################################################${N}

EOF
	echo "Cooldown: read the warning above. This wait cannot be skipped."
	for ((i = COOLDOWN_S; i > 0; i--)); do
		printf '\r  %2d s ' "$i"
		sleep 1
	done
	printf '\r  done.  \n'
	# drop anything typed during the countdown, so the phrase has to be typed now
	if [ "$INTERACTIVE" = 1 ]; then
		while IFS= read -r -t 1 _junk; do :; done || true
	fi
	ask 'Type "I understand the heat risk" to continue: '
	[ "$REPLY" = "I understand the heat risk" ] || die "heat risk not acknowledged; nothing done."
elif [ "$BOOST" = 1 ]; then
	note "Heat: the CPU boost (op2_cpuboost=1) is on. With 4 cores it reached 71-76 C (52-54 C without it) and"
	note "      no difference was felt; above 70 C the kernel throttles below 800 MHz anyway. Watch the phone."
fi

# ---------------------------------------------------------------------------------------------------------------
# 3. Build
# ---------------------------------------------------------------------------------------------------------------
BUILD_ARGS=""
[ "$FULL_BUILD" = 1 ] || BUILD_ARGS=" --no-xnu"
BUILD_CMD="KFLAGS=$(q "$KFLAGS") CPUS=$CPUS DEADLINE=$DEADLINE RAMDISK= EXTRA=$(q "$EXTRA") bash tools/build-ios15-i2.sh$BUILD_ARGS"

echo
echo "${B}Final command line${N} (${#CMDLINE}/$MAX_CMDLINE bytes):"
echo "  $CMDLINE"
echo "Image: $IMG ($( [ "$FULL_BUILD" = 1 ] && echo "full kernel build, then image" || echo "repackage the existing kernel" ))"
echo "Build command:"
echo "  $BUILD_CMD"
echo

if [ "$DRY_RUN" = 1 ]; then
	echo "${B}--dry-run:${N} nothing is built and adb/fastboot are not touched. A real run would:"
	echo "  1. run the build command above (overwrites $IMG), then check its exit code and that the image"
	echo "     carries exactly this command line (strings $IMG | grep -- \"-v debug=\")"
	if [ "$NO_BOOT" = 1 ]; then
		echo "  2. stop (--no-boot)"
	else
		echo "  2. ask for SERIAL (unless set in the environment) and for confirmation, check the phone is in TWRP"
		echo "     (adb -s <serial> get-state = recovery), arm the BCB cookie as tools/boot-daily.sh does:"
		echo "       adb -s <serial> shell \"printf 'boot-recovery\\0' | dd of=/dev/block/bootdevice/by-name/misc bs=14 count=1 conv=notrunc\""
		echo "     read it back (must be boot-recovery), then:"
		echo "       adb -s <serial> reboot bootloader"
		echo "       fastboot -s <serial> boot $IMG"
		echo "  3. optionally wait for the reset ($DEADLINE s) and run SERIAL=<serial> bash tools/pull-log.sh"
	fi
	exit 0
fi

confirm "Build $IMG now (overwrites the current image)?" || { echo "nothing done."; exit 0; }
set +e
env KFLAGS="$KFLAGS" CPUS="$CPUS" DEADLINE="$DEADLINE" RAMDISK= EXTRA="$EXTRA" bash tools/build-ios15-i2.sh$BUILD_ARGS
rc=$?
set -e
[ "$rc" = 0 ] || die "the build failed (exit $rc); $IMG may be the OLD image. Not booting."
[ -f "$IMG" ] || die "$IMG is missing after the build."
INIMG=$(strings "$IMG" | grep -m1 -- "-v debug=" || true)
[ "$INIMG" = "$CMDLINE" ] || die "the image's command line does not match (found: '$INIMG'). Not booting."
case " $INIMG " in *" op2_deadline=$DEADLINE "*) ;; *) die "no op2_deadline in the image. Not booting." ;; esac
echo "${G}Built $IMG; its command line matches (${#INIMG} bytes, op2_deadline=$DEADLINE).${N}"
echo "Tip: keep this image with: bash tools/snapshot.sh <label> \"what changed\""

if [ "$NO_BOOT" = 1 ]; then
	echo "--no-boot: not booting. Later: SERIAL=<serial> bash tools/boot-daily.sh (phone in TWRP)."
	exit 0
fi

# ---------------------------------------------------------------------------------------------------------------
# 4. Boot (the method of tools/boot-daily.sh, plus a read-back check of the cookie)
# ---------------------------------------------------------------------------------------------------------------
command -v adb >/dev/null || die "adb not found (Android platform-tools)."
command -v fastboot >/dev/null || die "fastboot not found (Android platform-tools)."
get_serial

echo
echo "${B}Ready to RAM-boot${N}"
echo "  image:        $IMG"
echo "  command line: $CMDLINE"
echo "  length:       ${#CMDLINE}/$MAX_CMDLINE bytes"
echo "  deadline:     $DEADLINE s, then the phone resets into TWRP"
echo "  method:       arm the TWRP recovery cookie over adb, reboot to the bootloader, fastboot boot (no flashing)"
confirm "Boot the phone now?" || { echo "Not booted. The image is built: $IMG"; exit 0; }

state=$(adb -s "$SERIAL" get-state 2>/dev/null || true)
[ "$state" = "recovery" ] || die "the phone is not in TWRP over adb (get-state: '${state:-none}'). Boot TWRP first; not booting."
adb -s "$SERIAL" shell "printf 'boot-recovery\0' | dd of=/dev/block/bootdevice/by-name/misc bs=14 count=1 conv=notrunc" 2>/dev/null
cookie=$(adb -s "$SERIAL" shell "dd if=/dev/block/bootdevice/by-name/misc bs=1 count=13 2>/dev/null" | tr -d '\r\0')
echo "BCB cookie: $cookie"
[ "$cookie" = "boot-recovery" ] || die "the recovery cookie did not read back as boot-recovery; not booting."
adb -s "$SERIAL" reboot bootloader
found=0
for _ in $(seq 1 60); do
	if fastboot devices 2>/dev/null | grep -q "$SERIAL"; then found=1; break; fi
	sleep 1
done
if [ "$found" != 1 ]; then
	die "the phone did not show up in fastboot within 60 s. Nothing was booted. The cookie is armed, so
  'fastboot -s <serial> reboot' (or a reset) lands in TWRP."
fi
fastboot -s "$SERIAL" boot "$IMG"
echo "${G}Booted.${N} The deadline resets the phone into TWRP after $DEADLINE s."

# ---------------------------------------------------------------------------------------------------------------
# 5. Log
# ---------------------------------------------------------------------------------------------------------------
if [ "$PULL" = ask ]; then
	if [ "$ASSUME_YES" = 1 ]; then PULL=0; else
		if confirm "Wait for the reset (about $DEADLINE s) and pull the log now?"; then PULL=1; else PULL=0; fi
	fi
fi
if [ "$PULL" = 1 ]; then
	echo "Waiting for TWRP (tools/pull-log.sh waits by itself)..."
	SERIAL="$SERIAL" bash tools/pull-log.sh
else
	echo "When the phone is back in TWRP: SERIAL=<serial> bash tools/pull-log.sh"
fi
