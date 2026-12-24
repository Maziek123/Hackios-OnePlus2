/*
 * op2_wlan.c: wl0, the network interface for the QCA6174 Wi-Fi (Wi-Fi step 8, boot-arg wifi=11).
 *
 * The driver (iokit/Kernel/arm/OP2Ath10k.cpp) runs in its own polling kernel thread; this file is only the
 * BSD side, built the way ue0 is in op2_usb.c: an Ethernet-type ifnet whose output queues frames that the
 * driver's thread takes (op2_wlan_dequeue) and sends as 802.11 data frames, and op2_wlan_input for frames from
 * the network. op2_wlan_up gives wl0 the DHCP lease of step 7 and publishes it in the sysctl net.op2wlan
 * ("wl0 <address> <netmask> <router> <dns>", empty while down), from which op2shell makes the configd service
 * (State:/Network/Service/op2wifi) that gives iOS its default route and DNS.
 *
 * The Wi-Fi manager (boot-arg wifi=12) adds three more sysctls, for op2netd's page: net.op2wlan_state (read),
 * net.op2wlan_scan (read: the last scan, one network per line) and net.op2wlan_cmd (root writes "scan",
 * "join <name in hex> <PMK in hex | -> [static <address> <netmask> <router> <dns>]" (8 hex digits each: a manual
 * IPv4 setting, step 7 skips DHCP), "leave" or "off"; the driver's thread takes it with op2_wlan_take_cmd).
 *
 * iOS 15 port (xnu-8020.140.41, 2026-12-14): the ifnet, mbuf, socket and sysctl calls are main's, unchanged (op2_usb.c's
 * ue0 carried over the same way). New here: op2_shell_status(), which on main lived in bsd/kern/op2_shell_sync.c. The
 * iOS 15 kernel neither writes op2netd onto the phone nor starts it in place of wifid (main's op2_shell_sync.c and its
 * kern_exec.c hook are not ported), so the status only says whether a process named op2netd runs.
 */
#if defined(ARM64_BOARD_CONFIG_MSM8994)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/sockio.h>
#include <kern/locks.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/if_media.h>
#include <pexpert/pexpert.h>
#include <net/ethernet.h>
#include <net/if_ether.h>
#include <net/ether_if_module.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <netinet/in.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>   /* proc_iterate */

int op2_wlan_attach(const uint8_t mac[6]);
void op2_keep(const char *fmt, ...) __printflike(1, 2);   /* bsd/dev/op2_keeplog.c */
#define KLOG(...) do { printf(__VA_ARGS__); op2_keep(__VA_ARGS__); } while (0)   /* console + the kept log */
int op2_wlan_up(uint32_t ip, uint32_t mask, uint32_t router, uint32_t dns);
void op2_wlan_down(void);
uint32_t op2_wlan_dequeue(uint8_t *frame, uint32_t max);
void op2_wlan_input(const uint8_t *frame, uint32_t len);
uint32_t op2_wlan_drops(void);
void op2_wlan_set_state(const char *text);
void op2_wlan_set_scan(const char *text);
int op2_wlan_take_cmd(char *out, uint32_t n);
void op2_shell_status(char *out, size_t n);

#define WL_TXQ 64

static ifnet_t wl_ifp;
static lck_mtx_t *wl_lock;   /* the transmit queue */
static mbuf_t wl_txq[WL_TXQ];
static unsigned wl_txq_head, wl_txq_count;
static int wl_running;
static uint32_t wl_drops, wl_ip;

static char wl_lease[96];
SYSCTL_STRING(_net, OID_AUTO, op2wlan, CTLFLAG_RD | CTLFLAG_LOCKED, wl_lease, 0,
    "Wi-Fi wl0 lease: name address netmask router dns (empty while down)");

static char wl_state[200] = "off";
SYSCTL_STRING(_net, OID_AUTO, op2wlan_state, CTLFLAG_RD | CTLFLAG_LOCKED, wl_state, 0,
    "Wi-Fi manager: idle, scanning, joining <name>, connected <name> <address>, failed <name> <why>, off");
static char wl_scan[4096];
SYSCTL_STRING(_net, OID_AUTO, op2wlan_scan, CTLFLAG_RD | CTLFLAG_LOCKED, wl_scan, 0,
    "Wi-Fi manager: last scan, per line: BSSID channel dBm security name-in-hex");
static char wl_cmd[200];
static volatile uint32_t wl_cmd_seq, wl_cmd_taken;

static int
wl_sysctl_cmd(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char buf[sizeof(wl_cmd)];
	int err;

	buf[0] = '\0';
	err = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	memcpy(wl_cmd, buf, sizeof(wl_cmd));
	wl_cmd[sizeof(wl_cmd) - 1] = '\0';
	__sync_synchronize();
	wl_cmd_seq++;
	bzero(buf, sizeof(buf));
	return 0;
}
SYSCTL_PROC(_net, OID_AUTO, op2wlan_cmd, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, wl_sysctl_cmd, "A",
    "Wi-Fi manager command (root): scan, join <name hex> <PMK hex | ->, leave, off");

void
op2_wlan_set_state(const char *text)
{
	strlcpy(wl_state, text, sizeof(wl_state));
}

void
op2_wlan_set_scan(const char *text)
{
	strlcpy(wl_scan, text, sizeof(wl_scan));
}

int
op2_wlan_take_cmd(char *out, uint32_t n)
{
	uint32_t seq = wl_cmd_seq;
	if (seq == wl_cmd_taken || n == 0) {
		return 0;
	}
	wl_cmd_taken = seq;
	__sync_synchronize();
	strlcpy(out, wl_cmd, n);
	bzero(wl_cmd, sizeof(wl_cmd));   /* a PMK in it */
	return 1;
}

static errno_t
wl_if_output(ifnet_t ifp, mbuf_t m)
{
	lck_mtx_lock(wl_lock);
	if (wl_txq_count == WL_TXQ || !wl_running) {
		wl_drops++;
		lck_mtx_unlock(wl_lock);
		mbuf_freem(m);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		return 0;
	}
	ifnet_stat_increment_out(ifp, 1, mbuf_pkthdr_len(m), 0);
	wl_txq[(wl_txq_head + wl_txq_count) % WL_TXQ] = m;
	wl_txq_count++;
	lck_mtx_unlock(wl_lock);
	return 0;
}

/* wifi=12 (or op2wifid=2): wl0 looks like a Wi-Fi interface to Apple's wifid (OP2Wifid.cpp op2_wifid_on) */
int op2_wifid_on(void);
static int
wl_wifi_look(void)
{
	return op2_wifid_on();
}

/*
 * Apple's 802.11 requests (Apple80211Get/Set in wifid: ioctl SIOCGA80211 / SIOCSA80211 on a socket, with the
 * interface's name). Layout as wifid builds it (iOS 15.6, 2026-12-15): name[16], type, value, length, 4 bytes, then
 * the user address of the data. Type numbers as Apple80211 has them (APPLE80211_IOC_*; 2 = AUTH_TYPE confirmed in
 * wifid's WiFiDeviceGetAuthType).
 *
 * Trace stage (2026-12-15): every request is answered EOPNOTSUPP, nothing is read from or written to wifid's memory
 * except up to 32 bytes of a Set's data for the log. Each distinct (Get/Set, type, length) is logged once, at most
 * WL_A80211_LINES lines, as "OP2 A80211: ..." on the console and in the kept log; net.op2wlan_a80211 counts them all.
 */
#define OP2_SIOCSA80211 0x802869c8UL   /* _IOW('i', 200, 40 bytes) */
#define OP2_SIOCGA80211 0xc02869c9UL   /* _IOWR('i', 201, 40 bytes) */
#define WL_A80211_LINES 160

struct op2_a80211req {
	char     ifname[16];
	uint32_t type;
	uint32_t val;
	uint32_t len;
	uint32_t pad;
	uint64_t data;   /* user address (wifid is 64-bit) */
};
_Static_assert(sizeof(struct op2_a80211req) == 40, "apple80211req is 40 bytes (IOCPARM_LEN of the ioctl)");

static uint32_t wl_a80211_gets, wl_a80211_sets, wl_a80211_lines;
static uint32_t wl_a80211_seen[WL_A80211_LINES];
static char wl_a80211_stats[64];
SYSCTL_STRING(_net, OID_AUTO, op2wlan_a80211, CTLFLAG_RD | CTLFLAG_LOCKED, wl_a80211_stats, 0,
    "Apple80211 requests seen on wl0: gets sets distinct");

static int
wl_a80211(unsigned long cmd, void *data)
{
	struct op2_a80211req *rq = (struct op2_a80211req *)data;
	int set = cmd == OP2_SIOCSA80211, err = EOPNOTSUPP;
	uint32_t key = ((uint32_t)set << 31) | ((rq->type & 0x7fffu) << 16) | (rq->len & 0xffffu);
	char who[MAXCOMLEN + 1];
	uint8_t peek[32];
	uint32_t n = 0, i;

	if (set) {
		wl_a80211_sets++;
	} else {
		wl_a80211_gets++;
	}
	for (i = 0; i < wl_a80211_lines; i++) {
		if (wl_a80211_seen[i] == key) {
			break;
		}
	}
	if (i == wl_a80211_lines && wl_a80211_lines < WL_A80211_LINES) {
		char hex[2 * sizeof(peek) + 1];
		wl_a80211_seen[wl_a80211_lines++] = key;
		hex[0] = '\0';
		if (set && rq->data != 0 && rq->len != 0) {
			n = rq->len < sizeof(peek) ? rq->len : (uint32_t)sizeof(peek);
			if (copyin((user_addr_t)rq->data, peek, n) != 0) {
				n = 0;
			}
			for (i = 0; i < n; i++) {
				snprintf(hex + 2 * i, 3, "%02x", peek[i]);
			}
		}
		proc_selfname(who, sizeof(who));
		KLOG("OP2 A80211: %s %s type %u value %u length %u%s%s (%s) -> %d\n", who, set ? "set" : "get", rq->type,
		    rq->val, rq->len, n ? " data " : "", hex, rq->data ? "with data" : "no data", err);
	}
	snprintf(wl_a80211_stats, sizeof(wl_a80211_stats), "%u %u %u", wl_a80211_gets, wl_a80211_sets, wl_a80211_lines);
	return err;
}

static errno_t
wl_if_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	if (cmd == OP2_SIOCGA80211 || cmd == OP2_SIOCSA80211) {
		return wl_wifi_look() ? wl_a80211(cmd, data) : EOPNOTSUPP;
	}
	switch (cmd) {
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {   /* the fields used here sit at the same offsets in both layouts */
		struct ifmediareq32 *ifmr = (struct ifmediareq32 *)data;
		if (!wl_wifi_look()) {
			return EOPNOTSUPP;
		}
		ifmr->ifm_current = IFM_IEEE80211 | IFM_AUTO;
		ifmr->ifm_mask = 0;
		ifmr->ifm_status = IFM_AVALID | (wl_running ? IFM_ACTIVE : 0);
		ifmr->ifm_active = IFM_IEEE80211 | IFM_AUTO;
		ifmr->ifm_count = 0;
		return 0;
	}
	case SIOCSIFADDR:
	case SIOCAIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		return 0;
	case SIOCSIFFLAGS:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void
wl_if_detach(__unused ifnet_t ifp)
{
}

int
op2_wlan_attach(const uint8_t mac[6])
{
	struct ifnet_init_eparams init;
	lck_grp_t *grp;
	errno_t err;

	if (wl_ifp != NULL) {
		return 0;
	}
	grp = lck_grp_alloc_init("op2-wlan", LCK_GRP_ATTR_NULL);
	wl_lock = lck_mtx_alloc_init(grp, LCK_ATTR_NULL);
	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.flags = IFNET_INIT_LEGACY;
	init.uniqueid = "op2-wlan";
	init.uniqueid_len = sizeof("op2-wlan") - 1;
	init.name = "wl";
	init.unit = 0;
	init.family = IFNET_FAMILY_ETHERNET;
	if (wl_wifi_look()) {
		init.subfamily = IFNET_SUBFAMILY_WIFI;   /* functional type "Wi-Fi infrastructure" */
	}
	init.type = IFT_ETHER;
	init.output = wl_if_output;
	init.demux = ether_demux;
	init.add_proto = ether_add_proto;
	init.del_proto = ether_del_proto;
	init.check_multi = ether_check_multi;
	init.framer_extended = ether_frameout_extended;
	init.ioctl = wl_if_ioctl;
	init.detach = wl_if_detach;
	init.broadcast_addr = etherbroadcastaddr;
	init.broadcast_len = ETHER_ADDR_LEN;
	err = ifnet_allocate_extended(&init, &wl_ifp);
	if (err != 0) {
		KLOG("OP2 WIFI: 8: wl0: ifnet_allocate failed (%d)\n", err);
		wl_ifp = NULL;
		return err;
	}
	ifnet_set_addrlen(wl_ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(wl_ifp, sizeof(struct ether_header));
	ifnet_set_mtu(wl_ifp, ETHERMTU);
	ifnet_set_baudrate(wl_ifp, 54000000);
	ifnet_set_flags(wl_ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
	err = ifnet_attach(wl_ifp, NULL);
	if (err != 0) {
		KLOG("OP2 WIFI: 8: wl0: ifnet_attach failed (%d)\n", err);
		wl_ifp = NULL;
		return err;
	}
	ifnet_set_lladdr(wl_ifp, mac, ETHER_ADDR_LEN);
	err = proto_plumb(PF_INET, wl_ifp);
	if (err != 0 && err != EEXIST) {
		KLOG("OP2 WIFI: 8: wl0: proto_plumb(PF_INET) failed (%d)\n", err);
		return err;
	}
	return 0;
}

static void
sin_set(struct sockaddr_in *s, uint32_t a)
{
	bzero(s, sizeof(*s));
	s->sin_len = sizeof(*s);
	s->sin_family = AF_INET;
	s->sin_addr.s_addr = htonl(a);
}

static void
ip_text(char *out, size_t n, uint32_t a)
{
	snprintf(out, n, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xff, (a >> 8) & 0xff, a & 0xff);
}

int
op2_wlan_up(uint32_t ip, uint32_t mask, uint32_t router, uint32_t dns)
{
	struct ifaliasreq ifra;
	struct sockaddr_in a4;
	socket_t so = NULL;
	errno_t err;
	char t[4][16];

	if (wl_ifp == NULL) {
		return ENXIO;
	}
	if (mask == 0) {
		mask = 0xffffff00u;
	}
	/* running first: adding the address sends ARP announcements through wl_if_output at once */
	lck_mtx_lock(wl_lock);
	wl_running = 1;
	wl_ip = ip;
	lck_mtx_unlock(wl_lock);
	err = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	if (err == 0) {
		bzero(&ifra, sizeof(ifra));
		snprintf(ifra.ifra_name, sizeof(ifra.ifra_name), "wl0");
		sin_set(&a4, ip);
		memcpy(&ifra.ifra_addr, &a4, sizeof(a4));
		sin_set(&a4, mask);
		memcpy(&ifra.ifra_mask, &a4, sizeof(a4));
		sin_set(&a4, ip | ~mask);
		memcpy(&ifra.ifra_broadaddr, &a4, sizeof(a4));
		err = sock_ioctl(so, SIOCAIFADDR, &ifra);
		sock_close(so);
	}
	if (err != 0) {
		KLOG("OP2 WIFI: 8: wl0: SIOCAIFADDR failed (%d)\n", err);
		lck_mtx_lock(wl_lock);
		wl_running = 0;
		wl_ip = 0;
		lck_mtx_unlock(wl_lock);
		return err;
	}
	ifnet_set_flags(wl_ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	ip_text(t[0], sizeof(t[0]), ip);
	ip_text(t[1], sizeof(t[1]), mask);
	ip_text(t[2], sizeof(t[2]), router);
	ip_text(t[3], sizeof(t[3]), dns != 0 ? dns : router);
	snprintf(wl_lease, sizeof(wl_lease), "wl0 %s %s %s %s", t[0], t[1], t[2], t[3]);
	KLOG("OP2 WIFI: 8: wl0 up: net.op2wlan = \"%s\"\n", wl_lease);
	return 0;
}

void
op2_wlan_down(void)
{
	struct ifreq ifr;
	struct sockaddr_in a4;
	socket_t so = NULL;
	uint32_t ip;

	if (wl_ifp == NULL) {
		return;
	}
	wl_lease[0] = '\0';
	lck_mtx_lock(wl_lock);
	wl_running = 0;
	ip = wl_ip;
	wl_ip = 0;
	while (wl_txq_count > 0) {
		mbuf_freem(wl_txq[wl_txq_head]);
		wl_txq_head = (wl_txq_head + 1) % WL_TXQ;
		wl_txq_count--;
	}
	lck_mtx_unlock(wl_lock);
	ifnet_set_flags(wl_ifp, 0, IFF_RUNNING);
	if (ip != 0 && sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so) == 0) {
		bzero(&ifr, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "wl0");
		sin_set(&a4, ip);
		memcpy(&ifr.ifr_addr, &a4, sizeof(a4));
		(void)sock_ioctl(so, SIOCDIFADDR, &ifr);
		sock_close(so);
	}
	KLOG("OP2 WIFI: 8: wl0 down (address removed, net.op2wlan empty)\n");
}

uint32_t
op2_wlan_dequeue(uint8_t *frame, uint32_t max)
{
	mbuf_t m = NULL;
	size_t len;

	if (wl_ifp == NULL) {
		return 0;
	}
	for (;;) {
		lck_mtx_lock(wl_lock);
		if (wl_txq_count == 0) {
			lck_mtx_unlock(wl_lock);
			return 0;
		}
		m = wl_txq[wl_txq_head];
		wl_txq_head = (wl_txq_head + 1) % WL_TXQ;
		wl_txq_count--;
		lck_mtx_unlock(wl_lock);
		len = mbuf_pkthdr_len(m);
		if (len >= ETHER_HDR_LEN && len <= max && mbuf_copydata(m, 0, len, frame) == 0) {
			mbuf_freem(m);
			return (uint32_t)len;
		}
		mbuf_freem(m);
		lck_mtx_lock(wl_lock);
		wl_drops++;
		lck_mtx_unlock(wl_lock);
	}
}

void
op2_wlan_input(const uint8_t *frame, uint32_t len)
{
	/* single mbuf (maxchunks 1), as ue0: the header split below needs it all in the first mbuf */
	unsigned int one = 1;
	mbuf_t m = NULL;

	if (wl_ifp == NULL || !wl_running || len < ETHER_HDR_LEN || len > ETHER_MAX_LEN) {
		return;
	}
	if (mbuf_allocpacket(MBUF_DONTWAIT, len, &one, &m) == 0 &&
	    mbuf_copyback(m, 0, len, frame, MBUF_DONTWAIT) == 0 && mbuf_len(m) >= ETHER_HDR_LEN) {
		struct ifnet_stat_increment_param stats = { 0 };
		void *frame_header = mbuf_data(m);
		mbuf_pkthdr_setrcvif(m, wl_ifp);
		mbuf_pkthdr_setheader(m, frame_header);
		mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
		(void)mbuf_setdata(m, (char *)mbuf_data(m) + ETHER_HDR_LEN, mbuf_len(m) - ETHER_HDR_LEN);
		stats.packets_in = 1;
		stats.bytes_in = len;
		ifnet_input(wl_ifp, m, &stats);
		return;
	}
	if (m != NULL) {
		mbuf_freem(m);
	}
	ifnet_stat_increment_in(wl_ifp, 0, 0, 1);
}

uint32_t
op2_wlan_drops(void)
{
	return wl_drops;
}

struct wl_find_arg {
	const char *name;
	int pid;
};

static int
wl_find_proc(proc_t p, void *arg)
{
	struct wl_find_arg *f = (struct wl_find_arg *)arg;
	char name[MAXCOMLEN + 1];
	proc_name(proc_pid(p), name, sizeof(name));
	if (f->pid == 0 && strcmp(name, f->name) == 0) {
		f->pid = proc_pid(p);
	}
	return PROC_RETURNED;
}

static int
wl_running_pid(const char *name)
{
	struct wl_find_arg f = { name, 0 };
	proc_iterate(PROC_ALLPROCLIST, wl_find_proc, &f, NULL, NULL);
	return f.pid;
}

/*
 * For step 8 (OP2Ath10k.cpp logs it as "op2shell: ..."): who publishes wl0 to configd. On main this was
 * op2_shell_sync.c's report (op2shell and op2netd installed and started by the kernel); iOS 15 has neither, so only
 * whether op2netd or op2shell's publisher (op2-air-run) runs.
 */
void
op2_shell_status(char *out, size_t n)
{
	int nd = wl_running_pid("op2netd"), sh = wl_running_pid("op2-air-run");
	snprintf(out, n, "iOS 15 kernel: op2netd not installed or started by the kernel; op2netd %s, op2-air-run %s%s",
	    nd ? "running (publishes wl0 to configd)" : "NOT running", sh ? "running" : "NOT running",
	    (nd || sh) ? "" : ": wl0 is up but iOS has no route or DNS on it until one of them publishes it");
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
