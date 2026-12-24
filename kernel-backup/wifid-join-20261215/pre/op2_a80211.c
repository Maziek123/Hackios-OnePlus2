/*
 * op2_a80211.c: Apple's 802.11 requests on wl0, answered for Apple's wifid (Settings' Wi-Fi page, the status-bar icon).
 *
 * wifid talks to a Wi-Fi driver through two ioctls on a socket, SIOCGA80211 / SIOCSA80211, with a 40-byte request:
 * interface name[16], type, value, length, 4 bytes, user address of the data. Types are Apple80211's
 * APPLE80211_IOC_* numbers. The layouts below were read from wifid of iOS 15.6 (docs/IOS15-WIFI.md):
 *
 *   type                     answer
 *   12 card capabilities     12 bytes, one bit per capability. "Not supported" here makes wifid look for Apple's newer
 *                            driver interface (IO80211SkywalkInterface) instead, and it gives up
 *   19 power                 version, radio count, state per radio (1 = on)
 *   13 state, 15 mode, 28    in the request's value field
 *   27, 207 channels         the channels our scan visits
 *   106 signal limits        version, minimum, maximum, threshold (dBm)
 *   43, 44 driver, chip      text
 *   10 (set) scan            our manager's listen-only scan; then kernel event 10 (vendor Apple, class 802.11,
 *                            subclass 1) with the interface name
 *   11 scan result           1164 bytes, one network per request, EIO after the last
 *
 * Everything about a connection (name, access point, signal) answers ENXIO while not connected. Joining (20) is not
 * supported yet. Every distinct request is logged once ("OP2 A80211:" lines, console and kept log).
 */
#if defined(ARM64_BOARD_CONFIG_MSM8994)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <sys/kern_event.h>
#include <kern/locks.h>
#include <kern/clock.h>

void op2_keep(const char *fmt, ...) __printflike(1, 2);   /* bsd/dev/op2_keeplog.c */
#define KLOG(...) do { printf(__VA_ARGS__); op2_keep(__VA_ARGS__); } while (0)

int op2_a80211_ioctl(int set, void *data);
int op2_a80211_take_scan(void);
void op2_a80211_scan_begin(void);
void op2_a80211_scan_net(const uint8_t bssid[6], const uint8_t *ssid, uint32_t ssid_len, uint32_t chan, int32_t dbm,
    uint32_t cap, uint32_t bintval, const uint8_t *ie, uint32_t ie_len);
void op2_a80211_scan_end(void);

#define A_LINES     160
#define A_NETS      40
#define A_IE_MAX    1024
#define A_IFNAME    "wl0"

#define IOC_SSID            1
#define IOC_AUTH_TYPE       2
#define IOC_CIPHER_KEY      3
#define IOC_CHANNEL         4
#define IOC_POWERSAVE       5
#define IOC_BSSID           9
#define IOC_SCAN_REQ        10
#define IOC_SCAN_RESULT     11
#define IOC_CAPABILITIES    12
#define IOC_STATE           13
#define IOC_PHY_MODE        14
#define IOC_OP_MODE         15
#define IOC_RSSI            16
#define IOC_NOISE           17
#define IOC_POWER           19
#define IOC_ASSOCIATE       20
#define IOC_SUP_CHANNELS    27
#define IOC_LOCALE          28
#define IOC_DRIVER_VERSION  43
#define IOC_HW_VERSION      44
#define IOC_COUNTRY_CODE    51
#define IOC_PMK_CACHE       83
#define IOC_RSSI_BOUNDS     106
#define IOC_HW_SUP_CHANNELS 207

#define EV_POWER_CHANGED    1
#define EV_SCAN_DONE        10

/* channel flags (APPLE80211_C_FLAG_*) */
#define CF_20MHZ  0x002u
#define CF_2GHZ   0x008u
#define CF_5GHZ   0x010u
#define CF_ACTIVE 0x080u
#define CF_DFS    0x100u

struct a_req {
	char     ifname[16];
	uint32_t type;
	uint32_t val;
	uint32_t len;
	uint32_t pad;
	uint64_t data;   /* user address (wifid is 64-bit) */
};
_Static_assert(sizeof(struct a_req) == 40, "apple80211req is 40 bytes (IOCPARM_LEN of the ioctl)");

struct a_scan_result {
	uint32_t version;
	uint32_t chan_version;
	uint32_t chan;
	uint32_t chan_flags;
	uint16_t noise_valid;    /* not 0: noise and snr are used */
	int16_t  noise;
	int16_t  snr;
	int16_t  rssi;
	uint16_t beacon_int;
	uint16_t cap;
	uint8_t  bssid[6];
	uint8_t  nrates;
	uint8_t  pad1;
	uint32_t rates[15];
	uint8_t  ssid_len;
	uint8_t  ssid[32];
	uint8_t  pad2[3];
	uint32_t age_ms;
	uint16_t pad3;
	uint16_t ie_len;         /* in: room; out: used */
	uint8_t  ie[A_IE_MAX];
};
_Static_assert(__offsetof(struct a_scan_result, rates) == 36, "scan result: rates");
_Static_assert(__offsetof(struct a_scan_result, ssid_len) == 96, "scan result: ssid");
_Static_assert(__offsetof(struct a_scan_result, age_ms) == 132, "scan result: age");
_Static_assert(__offsetof(struct a_scan_result, ie_len) == 138, "scan result: ie length");
_Static_assert(__offsetof(struct a_scan_result, ie) == 140, "scan result: ie");
_Static_assert(sizeof(struct a_scan_result) == 1164, "scan result: size");

struct a_net {
	uint8_t  bssid[6];
	uint8_t  ssid_len;
	uint8_t  ssid[32];
	uint32_t chan;
	int32_t  dbm;
	uint16_t cap, bintval, ie_len;
	uint8_t  ie[600];
};

static const uint8_t kChans[] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128,
	132, 136, 140, 149, 153, 157, 161, 165,
};
#define N_CHANS ((uint32_t)sizeof(kChans))

static lck_mtx_t *a_lock;                  /* everything below */
static struct a_net a_nets[A_NETS], a_new[A_NETS];
static uint32_t a_nnets, a_nnew, a_next;   /* a_next: the network the next scan-result request gets */
static uint64_t a_scan_time;               /* absolute time of the list */
static uint32_t a_power = 1;
static char a_country[4] = "XZ";
static union {
	uint8_t b[2184];
	uint32_t w[2184 / 4];
	struct a_scan_result sr;
} a_buf;                                   /* one answer at a time, under a_lock */

static volatile uint32_t a_scan_wanted;    /* wifid asked for a scan the driver has not started */
static volatile uint32_t a_scan_waiting;   /* wifid waits for the scan-done event */
static uint32_t a_lines, a_seen[A_LINES], a_scans, a_results;

static void
a_init(void)
{
	if (a_lock == NULL) {   /* first caller: op2_a80211_scan_begin, from the driver's thread, before wl0 is published */
		lck_grp_t *grp = lck_grp_alloc_init("op2-a80211", LCK_GRP_ATTR_NULL);
		a_lock = lck_mtx_alloc_init(grp, LCK_ATTR_NULL);
	}
}

static uint32_t
chan_flags(uint32_t c)
{
	uint32_t f = CF_20MHZ | (c <= 14u ? CF_2GHZ : CF_5GHZ);
	if (c >= 52u && c <= 144u) {
		f |= CF_DFS;
	} else if (c <= 11u) {
		f |= CF_ACTIVE;
	}
	return f;
}

/* a kernel event as IO80211Family posts them: vendor Apple, class 802.11, subclass 1, the interface's name, data */
static void
a_event(uint32_t code, const void *data, uint32_t len)
{
	struct kev_msg ev;
	char name[16];

	bzero(&ev, sizeof(ev));
	bzero(name, sizeof(name));
	strlcpy(name, A_IFNAME, sizeof(name));
	ev.vendor_code = KEV_VENDOR_APPLE;
	ev.kev_class = KEV_IEEE80211_CLASS;
	ev.kev_subclass = 1;
	ev.event_code = code;
	ev.dv[0].data_ptr = name;
	ev.dv[0].data_length = sizeof(name);
	if (len != 0) {
		ev.dv[1].data_ptr = __DECONST(void *, data);
		ev.dv[1].data_length = len;
	}
	(void)kev_post_msg(&ev);
}

/* one answer in a_buf: n bytes, at most what the caller has room for; 0 or an errno */
static int
a_out(struct a_req *rq, uint32_t n)
{
	uint32_t c = n < rq->len ? n : rq->len;

	if (rq->data == 0) {
		return EINVAL;
	}
	rq->len = c;
	return copyout(&a_buf, (user_addr_t)rq->data, c);
}

static int
a_scan_result(struct a_req *rq)
{
	struct a_scan_result *r = &a_buf.sr;
	uint64_t ns = 0;

	if (rq->len < sizeof(*r)) {
		return EINVAL;
	}
	if (a_next >= a_nnets) {
		a_next = 0;        /* the next reader starts over */
		return EIO;        /* the end of the list, as wifid expects it */
	}
	const struct a_net *n = &a_nets[a_next++];
	bzero(r, sizeof(*r));
	absolutetime_to_nanoseconds(mach_absolute_time() - a_scan_time, &ns);
	r->version = 1;
	r->chan_version = 1;
	r->chan = n->chan;
	r->chan_flags = chan_flags(n->chan);
	r->rssi = (int16_t)n->dbm;
	r->beacon_int = n->bintval;
	r->cap = n->cap;
	memcpy(r->bssid, n->bssid, 6);
	r->ssid_len = n->ssid_len;
	memcpy(r->ssid, n->ssid, n->ssid_len);
	r->age_ms = (uint32_t)(ns / NSEC_PER_MSEC);
	for (uint32_t o = 0; o + 2u <= n->ie_len && o + 2u + n->ie[o + 1u] <= n->ie_len; o += 2u + n->ie[o + 1u]) {
		if (n->ie[o] != 1u && n->ie[o] != 50u) {   /* (extended) supported rates, in 0.5 Mbit/s */
			continue;
		}
		for (uint32_t k = 0; k < n->ie[o + 1u] && r->nrates < 15u; k++) {
			r->rates[r->nrates++] = (n->ie[o + 2u + k] & 0x7Fu) / 2u;
		}
	}
	r->ie_len = n->ie_len;
	memcpy(r->ie, n->ie, n->ie_len);
	a_results++;
	return a_out(rq, sizeof(*r));
}

static int
a_get(struct a_req *rq)
{
	uint32_t *w = a_buf.w;

	bzero(&a_buf, sizeof(a_buf));
	switch (rq->type) {
	case IOC_CAPABILITIES:
		/* TKIP 1, AES 2, AES-CCM 3, short slot 9, short preamble 10, TKIP MIC 12, WPA 13, WPA2 14 */
		a_buf.b[0] = (1u << 1) | (1u << 2) | (1u << 3);
		a_buf.b[1] = (1u << 1) | (1u << 2) | (1u << 4) | (1u << 5) | (1u << 6);
		return a_out(rq, 12u);
	case IOC_POWER:
		w[0] = 1;
		w[1] = 1;
		w[2] = a_power;
		return a_out(rq, 24u);
	case IOC_STATE:
		rq->val = 0;       /* APPLE80211_S_INIT: not connected */
		return 0;
	case IOC_OP_MODE:
		rq->val = 1;       /* station */
		return 0;
	case IOC_LOCALE:
		rq->val = 2;       /* ETSI */
		return 0;
	case IOC_POWERSAVE:
		rq->val = 0;
		return 0;
	case IOC_PHY_MODE:     /* version, supported, active: 11a 2, 11b 4, 11g 8 */
		w[0] = 1;
		w[1] = 2u | 4u | 8u;
		w[2] = 8u;
		return a_out(rq, 12u);
	case IOC_AUTH_TYPE:    /* version, 802.11 authentication, upper layer: open, none */
		w[0] = 1;
		w[1] = 1;
		return a_out(rq, 12u);
	case IOC_RSSI_BOUNDS:
		w[0] = 1;
		w[1] = (uint32_t)-100;
		w[2] = (uint32_t)-30;
		w[3] = (uint32_t)-80;
		return a_out(rq, 16u);
	case IOC_COUNTRY_CODE:
		memcpy(a_buf.b, a_country, 3);
		return a_out(rq, 3u);
	case IOC_DRIVER_VERSION:
		strlcpy((char *)a_buf.b, "OP2Ath10k 1.0 (QCA6174, WLAN.RM.4.4.1)", 256);
		return a_out(rq, 256u);
	case IOC_HW_VERSION:
		strlcpy((char *)a_buf.b, "QCA6174 hw3.2", 256);
		return a_out(rq, 256u);
	case IOC_SUP_CHANNELS: /* version, count, then version, channel, flags each */
		w[0] = 1;
		w[1] = N_CHANS;
		for (uint32_t i = 0; i < N_CHANS; i++) {
			w[2u + 3u * i] = 1;
			w[3u + 3u * i] = kChans[i];
			w[4u + 3u * i] = chan_flags(kChans[i]);
		}
		return a_out(rq, 1560u);
	case IOC_HW_SUP_CHANNELS: /* count at 12; 128-byte tables: channel 270, DFS 526, passive 654; flags 1552 */
		w[0] = 1;
		a_buf.b[12] = (uint8_t)N_CHANS;
		for (uint32_t i = 0; i < N_CHANS; i++) {
			uint32_t f = chan_flags(kChans[i]);
			a_buf.b[270u + i] = kChans[i];
			a_buf.b[526u + i] = (f & CF_DFS) != 0;
			a_buf.b[654u + i] = (f & CF_ACTIVE) == 0;
			memcpy(&a_buf.b[1552u + 4u * i], &f, 4);
		}
		return a_out(rq, 2064u);
	case IOC_SCAN_RESULT:
		return a_scan_result(rq);
	case IOC_SSID:
	case IOC_BSSID:
	case IOC_CHANNEL:
	case IOC_RSSI:
	case IOC_NOISE:
		return ENXIO;      /* not connected */
	default:
		return EOPNOTSUPP;
	}
}

static int
a_set(struct a_req *rq, uint32_t *event)
{
	switch (rq->type) {
	case IOC_SCAN_REQ:
		if (!a_power) {
			return ENXIO;
		}
		a_scans++;
		a_next = 0;
		a_scan_waiting = 1;
		a_scan_wanted = 1;
		return 0;
	case IOC_POWER: {          /* as the answer: version, count, state */
		uint32_t p[3] = { 0, 0, 0 };
		if (rq->len < sizeof(p) || rq->data == 0) {
			return EINVAL;
		}
		int err = copyin((user_addr_t)rq->data, p, sizeof(p));
		if (err != 0) {
			return err;
		}
		if (p[1] != 0 && (p[2] != 0) != (a_power != 0)) {
			a_power = p[2] != 0;   /* only what wifid is told: the radio stays as the manager has it */
			*event = EV_POWER_CHANGED;
		}
		return 0;
	}
	case IOC_COUNTRY_CODE: {
		uint8_t c[8];              /* version, then the code (seen: 01000000 "PL" 0 0); the answer has only the code */
		if (rq->data == 0 || rq->len < sizeof(c) || copyin((user_addr_t)rq->data, c, sizeof(c)) != 0) {
			return EINVAL;
		}
		memcpy(a_country, c + 4, 3);   /* the radio keeps its own (world) domain */
		return 0;
	}
	case IOC_POWERSAVE:
		return 0;                  /* never asleep here */
	default:
		return EOPNOTSUPP;
	}
}

/* from wl0's ioctl (op2_wlan.c): set 0 or 1, data the kernel's copy of the request */
int
op2_a80211_ioctl(int set, void *data)
{
	struct a_req *rq = (struct a_req *)data;
	uint32_t key = ((uint32_t)set << 31) | ((rq->type & 0x7fffu) << 16) | (rq->len & 0xffffu), event = 0, i;
	uint32_t in_len = rq->len, in_val = rq->val;
	bool log = false;
	int err;

	if (a_lock == NULL) {
		return ENXIO;
	}
	if (set && !kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	lck_mtx_lock(a_lock);
	err = set ? a_set(rq, &event) : a_get(rq);
	for (i = 0; i < a_lines && a_seen[i] != key; i++) {
	}
	if (i == a_lines && a_lines < A_LINES) {
		a_seen[a_lines++] = key;
		log = true;
	}
	lck_mtx_unlock(a_lock);
	if (event != 0) {
		a_event(event, NULL, 0);
	}
	if (log) {
		char who[MAXCOMLEN + 1], hex[65];
		uint8_t peek[32];
		uint32_t n = 0;
		hex[0] = '\0';
		/* what a Set carries, for the next stage; never keys (3, 83) or a join (20), which hold the password's key */
		if (set && rq->data != 0 && rq->type != IOC_CIPHER_KEY && rq->type != IOC_PMK_CACHE &&
		    rq->type != IOC_ASSOCIATE) {
			n = in_len < sizeof(peek) ? in_len : (uint32_t)sizeof(peek);
			if (copyin((user_addr_t)rq->data, peek, n) != 0) {
				n = 0;
			}
			for (i = 0; i < n; i++) {
				snprintf(hex + 2 * i, 3, "%02x", peek[i]);
			}
		}
		proc_selfname(who, sizeof(who));
		KLOG("OP2 A80211: %s %s type %u value %u length %u%s%s -> %d\n", who, set ? "set" : "get", rq->type, in_val,
		    in_len, n ? " data " : "", hex, err);
	}
	return err;
}

/* the driver's manager thread: 1 once for each scan wifid asked for */
int
op2_a80211_take_scan(void)
{
	if (a_scan_wanted) {
		a_scan_wanted = 0;
		return 1;
	}
	return 0;
}

/* the driver's list after a scan: begin, one call per network (strongest first), end */
void
op2_a80211_scan_begin(void)
{
	a_init();
	a_nnew = 0;
}

void
op2_a80211_scan_net(const uint8_t bssid[6], const uint8_t *ssid, uint32_t ssid_len, uint32_t chan, int32_t dbm,
    uint32_t cap, uint32_t bintval, const uint8_t *ie, uint32_t ie_len)
{
	if (a_nnew >= A_NETS) {
		return;
	}
	struct a_net *n = &a_new[a_nnew++];
	bzero(n, sizeof(*n));
	memcpy(n->bssid, bssid, 6);
	n->ssid_len = (uint8_t)(ssid_len > 32u ? 32u : ssid_len);
	memcpy(n->ssid, ssid, n->ssid_len);
	n->chan = chan;
	n->dbm = dbm;
	n->cap = (uint16_t)cap;
	n->bintval = (uint16_t)bintval;
	n->ie_len = (uint16_t)(ie_len > sizeof(n->ie) ? sizeof(n->ie) : ie_len);
	memcpy(n->ie, ie, n->ie_len);
}

void
op2_a80211_scan_end(void)
{
	uint32_t waiting;

	lck_mtx_lock(a_lock);
	memcpy(a_nets, a_new, sizeof(a_nets));
	a_nnets = a_nnew;
	a_next = 0;
	a_scan_time = mach_absolute_time();
	/* a scan wifid asked for while this one ran still comes: its event follows that one */
	waiting = a_scan_waiting && !a_scan_wanted;
	if (waiting) {
		a_scan_waiting = 0;
	}
	lck_mtx_unlock(a_lock);
	if (waiting) {
		uint32_t status = 0;
		a_event(EV_SCAN_DONE, &status, sizeof(status));
		KLOG("OP2 A80211: scan %u done: %u networks for wifid (%u results read so far)\n", a_scans, a_nnets, a_results);
	}
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
