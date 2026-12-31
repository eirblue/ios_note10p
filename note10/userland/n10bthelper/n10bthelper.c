/*
 * n10bthelper: stands in for /usr/sbin/BlueTool on the Note10+ port (the kernel runs this file for launchd's job com.apple.BlueTool,
 * only when it exists). It answers bluetoothd's XPC requests and, for RunBuiltinScript "boot", brings the Bluetooth chip up over the
 * kernel control "com.apple.uart.bluetooth": HCI Reset, Read_Local_Version, Write_BD_ADDR. No file writes,
 * nothing else on the system is touched. The Bluetooth address only arrives in the request.
 *
 * v606, user approved: (P) if the private blob in __DATA,__n10bt was filled at packaging, a volatile patchram download into chip RAM
 * (FC2E, FC4C records, FC4E), then HCI Reset, version check, and the device's own address (FC01). This repository holds no patch bytes
 * and no address. (S) a child process runs four bluetoothd inquiry scans and reports hashes and classes only.
 */
#include <CommonCrypto/CommonDigest.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioccom.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <xpc/xpc.h>

#include "n10gputest.h"

/* sys/kern_control.h and sys/sys_domain.h are private (not in the iOS SDK): the layouts below are copied from xnu bsd/sys/kern_control.h and
 * bsd/sys/sys_domain.h (struct names are prefixed so they cannot clash with an SDK definition; the kernel checks sa_len == sizeof(struct sockaddr_ctl) == 32) */
#ifndef AF_SYSTEM
#define AF_SYSTEM 32
#endif
#ifndef PF_SYSTEM
#define PF_SYSTEM AF_SYSTEM
#endif
#ifndef SYSPROTO_CONTROL
#define SYSPROTO_CONTROL 2
#endif
#ifndef AF_SYS_CONTROL
#define AF_SYS_CONTROL 2
#endif
#define N10_MAX_KCTL_NAME 96

struct n10_ctl_info {
	u_int32_t ctl_id;
	char ctl_name[N10_MAX_KCTL_NAME];
};

struct n10_sockaddr_ctl {
	u_char sc_len;
	u_char sc_family;
	u_int16_t ss_sysaddr;
	u_int32_t sc_id;
	u_int32_t sc_unit;
	u_int32_t sc_reserved[5];
};

#ifndef CCTS_OFLOW
#define CCTS_OFLOW 0x00010000
#endif
#ifndef CRTS_IFLOW
#define CRTS_IFLOW 0x00020000
#endif

#define N10_CTLIOCGINFO _IOWR('N', 3, struct n10_ctl_info)

_Static_assert(sizeof(struct n10_ctl_info) == 100 && sizeof(struct n10_sockaddr_ctl) == 32, "kernel control ABI");

#ifndef POSIX_SPAWN_SETSID
#define POSIX_SPAWN_SETSID 0x0400
#endif

#define CTL_NAME "com.apple.uart.bluetooth"
#define STEP_TIMEOUT_MS 2000

static void say(const char *step, int rc, const char *extra)
{
	fprintf(stderr, "n10bthelper: step=%s rc=%d %s\n", step, rc, extra != NULL ? extra : "");
}

/* one report line = one write() to stderr; the kernel copies lines starting "N606" into its log */
static void n606(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void n606(const char *fmt, ...)
{
	char b[150];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(b, sizeof(b) - 1, fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(b) - 2) {
		n = (int)sizeof(b) - 2;
	}
	b[n++] = '\n';
	(void)write(2, b, (size_t)n);
}

/*
 * Private blob, filled after the build (never in this repository): [0] magic "N10BTFW1", [8] u32 version 1, [12] u32 filled,
 * [16] u32 patch length, [20] sha256 of the patch, [52] address (6 bytes, HCI order), [58] address valid, [64] the patch as HCI command
 * records (u16 opcode LE, u8 length, parameters).
 */
#define N606_BT_SIZE 262144u
#define N606_BT_HDR 64u
__attribute__((used, section("__DATA,__n10bt"))) static volatile uint8_t n606_bt[N606_BT_SIZE] = {
	'N', '1', '0', 'B', 'T', 'F', 'W', '1', 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	[N606_BT_HDR ... N606_BT_SIZE - 1u] = 0xa5
};

static uint32_t n606_u32(uint32_t at)
{
	return (uint32_t)n606_bt[at] | ((uint32_t)n606_bt[at + 1] << 8) | ((uint32_t)n606_bt[at + 2] << 16) | ((uint32_t)n606_bt[at + 3] << 24);
}

/* wait for the Command Complete of opcode; copies the return parameters (after the status byte position 0 = status) into out */
static int hci_cmd(int fd, uint16_t opcode, const uint8_t *param, uint8_t plen, uint8_t *ret, size_t retmax, size_t *retlen)
{
	uint8_t cmd[260], ev[300];
	size_t evn = 0;
	int tries;

	cmd[0] = 0x01;
	cmd[1] = (uint8_t)(opcode & 0xff);
	cmd[2] = (uint8_t)(opcode >> 8);
	cmd[3] = plen;
	if (plen != 0) {
		memcpy(&cmd[4], param, plen);
	}
	if (write(fd, cmd, (size_t)plen + 4u) != (ssize_t)plen + 4) {
		return -1;
	}
	for (tries = 0; tries < 16; tries++) {
		struct pollfd pf = { .fd = fd, .events = POLLIN };
		ssize_t n;
		size_t off = 0;

		if (poll(&pf, 1, STEP_TIMEOUT_MS) <= 0) {
			return -2;
		}
		n = read(fd, ev + evn, sizeof(ev) - evn);
		if (n <= 0) {
			return -3;
		}
		evn += (size_t)n;
		/* H4 events: 04 code len params; scan what we have */
		while (evn - off >= 3 && ev[off] == 0x04) {
			size_t len = ev[off + 2];

			if (evn - off < 3 + len) {
				break;
			}
			if (ev[off + 1] == 0x0e && len >= 4 && ev[off + 4] == (opcode & 0xff) && ev[off + 5] == (opcode >> 8)) {
				size_t rl = len - 3;

				if (rl > retmax) {
					rl = retmax;
				}
				memcpy(ret, &ev[off + 6], rl);
				*retlen = rl;
				return 0;
			}
			off += 3 + len;
		}
		if (off != 0) {
			memmove(ev, ev + off, evn - off);
			evn -= off;
		}
		if (evn != 0 && ev[0] != 0x04) {
			evn = 0;                        /* not an event: drop */
		}
	}
	return -4;
}

static int parse_addr(const char *s, uint8_t out[6])
{
	unsigned v[6];

	if (s == NULL || sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
		return -1;
	}
	for (int i = 0; i < 6; i++) {
		out[5 - i] = (uint8_t)v[i];             /* HCI order: least significant byte first */
	}
	return 0;
}

/* one command of the patch sequence: Command Complete with status 0 */
static int n606_cc(int fd, uint16_t opcode, const uint8_t *param, uint8_t plen, uint8_t *ret, size_t retmax, size_t *retlen)
{
	int rc = hci_cmd(fd, opcode, param, plen, ret, retmax, retlen);

	if (rc != 0) {
		return rc;
	}
	return *retlen >= 1 && ret[0] == 0 ? 0 : -5;
}

/* every record 0xFC4C except the last one, which is 0xFC4E; the records end exactly at len. Returns the record count, or 0 */
static uint32_t n606_check(const uint8_t *hcd, uint32_t len)
{
	uint32_t at = 0, n = 0;

	while (at + 3u <= len) {
		uint16_t op = (uint16_t)(hcd[at] | (hcd[at + 1] << 8));
		uint32_t next = at + 3u + hcd[at + 2];

		if (next > len || op != (next == len ? 0xfc4e : 0xfc4c)) {
			return 0;
		}
		at = next;
		n++;
	}
	return at == len ? n : 0;
}

/* v639, DESIGN 217 D1: the device's own address from the blob (0xFC01), read back (0x1009) and compared. The log has a hash and the match flag only.
 * boot() writes bluetoothd's address first on every bluetoothd start, so this runs after every one of them. 0 = done or not wanted */
static int n606_set_addr(int fd, uint32_t addr_ok, const char *what)
{
	uint8_t h[CC_SHA256_DIGEST_LENGTH], addr[6], ret[64];
	size_t rl = 0;
	uint32_t i;
	int rc, match;

	if (addr_ok != 1u) {
		return 0;
	}
	for (i = 0; i < 6; i++) {
		addr[i] = n606_bt[52 + i];
	}
	rc = n606_cc(fd, 0xfc01, addr, 6, ret, sizeof(ret), &rl);
	if (rc != 0) {
		return rc;
	}
	rc = n606_cc(fd, 0x1009, NULL, 0, ret, sizeof(ret), &rl);
	if (rc != 0 || rl < 7) {
		return rc != 0 ? rc : -5;
	}
	match = memcmp(&ret[1], addr, 6) == 0;
	CC_SHA256(addr, 6, h);
	n606("N606P addr %s h=%02x%02x%02x%02x match=%d", what, h[0], h[1], h[2], h[3], match);
	return 0;
}

#define N669_BAUD 1000000u              /* v669 (DESIGN 246 H): the kernel has the same value (n10_ufs.c); 0 = no change */

/* v669: Update_UART_Baud_Rate after the patch; its Command Complete still arrives at 115200, then the host follows (the kernel accepts one new speed) */
static void n669_baud(int fd)
{
	uint8_t p[6] = { 0, 0, (uint8_t)N669_BAUD, (uint8_t)(N669_BAUD >> 8), (uint8_t)(N669_BAUD >> 16), (uint8_t)(N669_BAUD >> 24) };
	uint8_t ret[64];
	struct termios t;
	size_t rl = 0;
	int rc, st = 1;

	if (N669_BAUD == 0u) {
		return;
	}
	rc = n606_cc(fd, 0xfc18, p, sizeof(p), ret, sizeof(ret), &rl);
	if (rc == 0) {
		st = 2;
		memset(&t, 0, sizeof(t));
		cfmakeraw(&t);
		cfsetspeed(&t, N669_BAUD);
		t.c_cflag |= CS8 | CREAD | CLOCAL | CCTS_OFLOW | CRTS_IFLOW;
		rc = setsockopt(fd, SYSPROTO_CONTROL, TIOCSETA, &t, sizeof(t)) != 0 ? -6 : 0;
	}
	if (rc == 0) {
		st = 3;
		usleep(50000);
		rc = n606_cc(fd, 0x1001, NULL, 0, ret, sizeof(ret), &rl);      /* the first command at the new speed */
	}
	n606("N606B baud=%u st=%d rc=%d", N669_BAUD, rc == 0 ? 0 : st, rc);
}

/* section 172: the patch is loaded once per process, after the normal boot init, on the same connection. Failures stop at that step; no retry.
 * v639: a later call runs the address step only (no second download). */
static void n606_patch(int fd)
{
	static int done;
	static uint8_t hcd[N606_BT_SIZE - N606_BT_HDR];
	uint8_t sum[CC_SHA256_DIGEST_LENGTH], ret[64], cmd[260];
	uint32_t len, i, n, at, addr_ok, step = 0;
	size_t rl = 0;
	uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	int rc;

	if (done != 0) {
		rc = n606_set_addr(fd, n606_bt[58], "again");
		if (rc != 0) {
			n606("N606P addr again rc=%d", rc);
		}
		return;
	}
	done = 1;
	if (n606_u32(12) != 1u) {
		n606("N606P skip unfilled");
		return;
	}
	len = n606_u32(16);
	if (n606_u32(8) != 1u || len == 0 || len > sizeof(hcd)) {
		n606("N606P skip header len=%u", len);
		return;
	}
	for (i = 0; i < len; i++) {
		hcd[i] = n606_bt[N606_BT_HDR + i];
	}
	CC_SHA256(hcd, (CC_LONG)len, sum);
	for (i = 0; i < sizeof(sum); i++) {
		if (sum[i] != n606_bt[20 + i]) {
			n606("N606P skip sha");
			return;
		}
	}
	n = n606_check(hcd, len);
	if (n == 0) {
		n606("N606P skip records");
		return;
	}
	addr_ok = n606_bt[58];
	n606("N606P start len=%u records=%u addr_ok=%u", len, n, addr_ok);

	step = 1;                                                       /* download minidriver */
	rc = n606_cc(fd, 0xfc2e, NULL, 0, ret, sizeof(ret), &rl);
	if (rc != 0) {
		goto fail;
	}
	usleep(50000);
	step = 2;                                                       /* write RAM records, as they are */
	for (at = 0, i = 0; i + 1u < n; i++) {
		rc = n606_cc(fd, 0xfc4c, &hcd[at + 3], hcd[at + 2], ret, sizeof(ret), &rl);
		if (rc != 0) {
			n606("N606P write record=%u", i);
			goto fail;
		}
		at += 3u + hcd[at + 2];
	}
	step = 3;                                                       /* launch RAM: no Command Complete required */
	cmd[0] = 0x01;
	cmd[1] = 0x4e;
	cmd[2] = 0xfc;
	cmd[3] = hcd[at + 2];
	memcpy(&cmd[4], &hcd[at + 3], hcd[at + 2]);
	rc = write(fd, cmd, 4u + cmd[3]) == (ssize_t)(4u + cmd[3]) ? 0 : -1;
	if (rc != 0) {
		goto fail;
	}
	usleep(250000);
	for (i = 0; i < 8; i++) {                                       /* drop whatever the launch sent */
		struct pollfd pf = { .fd = fd, .events = POLLIN };

		if (poll(&pf, 1, 50) <= 0 || read(fd, ret, sizeof(ret)) <= 0) {
			break;
		}
	}
	step = 4;
	rc = n606_cc(fd, 0x0c03, NULL, 0, ret, sizeof(ret), &rl);
	if (rc != 0) {
		goto fail;
	}
	step = 5;
	rc = n606_cc(fd, 0x1001, NULL, 0, ret, sizeof(ret), &rl);
	if (rc != 0 || rl < 9) {
		goto fail;
	}
	n606("N606P version hci%02x rev%04x lmp%04x", ret[1], ret[2] | (ret[3] << 8), ret[7] | (ret[8] << 8));
	step = 6;
	rc = n606_set_addr(fd, addr_ok, "set");
	if (rc != 0) {
		goto fail;
	}
	n606("N606P done st=0 ms=%llu", (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000u));
	n669_baud(fd);
	return;
fail:
	n606("N606P done st=%u rc=%d ms=%llu", step, rc, (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000u));
}

/*
 * Section 173: the inquiry scan, a normal bluetoothd client in its own process (libdispatch and XPC cannot be used in a forked child,
 * so the helper spawns itself in a new session). Private MobileBluetooth calls, layouts read from the IPSW's copy of the framework:
 * session callbacks = one function (session, event, result, context); discovery callbacks = status (agent, status, device, result, context)
 * and discovery (agent, event, device, result, context); start scan (agent, mode 0, service mask of BluetoothManager's own scan).
 */
#define N606_SERVICES 0xffffd7bfu
#define N606_DEVS 64u

typedef void (*n606_session_cb)(void *session, int event, int result, void *context);
struct n606_session_cbs {
	n606_session_cb event;
};
typedef void (*n606_agent_cb)(void *agent, int status, void *device, int result, void *context);
struct n606_agent_cbs {
	n606_agent_cb status;
	n606_agent_cb discovery;
};

static int (*n606_attach)(const char *, const struct n606_session_cbs *, void *, dispatch_queue_t);
static int (*n606_create)(void *, const struct n606_agent_cbs *, void *, void **);
static int (*n606_start)(void *, int, uint32_t);
static int (*n606_stop)(void *);
static int (*n606_name)(void *, char *, size_t);
static int (*n606_class)(void *, uint32_t *);
static int (*n606_addr)(void *, char *, size_t);

static void *n606_session;
static dispatch_semaphore_t n606_attached;
static uint32_t n606_seen[N606_DEVS], n606_found, n606_buds;

static void n606_on_session(void *session, int event, int result, void *context)
{
	(void)context;
	n606("N606S session event=%d result=%d", event, result);
	if (event == 0 && result == 0 && n606_session == NULL) {
		n606_session = session;
		dispatch_semaphore_signal(n606_attached);
	}
}

static void n606_on_status(void *agent, int status, void *device, int result, void *context)
{
	(void)agent;
	(void)device;
	(void)context;
	n606("N606S status=%d result=%d", status, result);
}

static void n606_on_device(void *agent, int event, void *device, int result, void *context)
{
	char name[96] = "", addr[32] = "";
	uint8_t h[CC_SHA256_DIGEST_LENGTH];
	uint32_t cod = 0, id, i;
	int buds;

	(void)agent;
	(void)result;
	(void)context;
	if (device == NULL || n606_addr(device, addr, sizeof(addr)) != 0) {
		return;
	}
	CC_SHA256(addr, (CC_LONG)strnlen(addr, sizeof(addr)), h);
	id = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | h[3];
	for (i = 0; i < n606_found && i < N606_DEVS; i++) {
		if (n606_seen[i] == id) {
			return;                                 /* already reported */
		}
	}
	if (n606_found >= N606_DEVS) {
		return;
	}
	n606_seen[n606_found++] = id;
	(void)n606_name(device, name, sizeof(name));
	name[sizeof(name) - 1] = 0;
	(void)n606_class(device, &cod);
	buds = strstr(name, "Buds") != NULL;
	n606_buds += (uint32_t)buds;
	n606("N606S dev h=%08x cod=%06x ev=%d buds=%d", id, cod, event, buds);
}

/* seconds since boot */
static void n606_until(uint64_t sec)
{
	while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < sec * 1000000000ull) {
		sleep(1);
	}
}

static int n606_scan(void)
{
	static const struct n606_session_cbs scbs = { n606_on_session };
	static const struct n606_agent_cbs acbs = { n606_on_status, n606_on_device };
	static const uint32_t at[4] = { 150, 330, 450, 540 };    /* v607: two late scans (DESIGN 177 A) */
	void *lib = dlopen("/System/Library/PrivateFrameworks/MobileBluetooth.framework/MobileBluetooth", RTLD_NOW);
	dispatch_queue_t q = dispatch_queue_create("n10bthelper.scan", DISPATCH_QUEUE_SERIAL);
	__block void *agent = NULL;
	__block int rc = 0;
	int i;

	if (lib == NULL) {
		n606("N606S no framework");
		return 1;
	}
	n606_attach = (int (*)(const char *, const struct n606_session_cbs *, void *, dispatch_queue_t))dlsym(lib, "BTSessionAttachWithQueue");
	n606_create = (int (*)(void *, const struct n606_agent_cbs *, void *, void **))dlsym(lib, "BTDiscoveryAgentCreate");
	n606_start = (int (*)(void *, int, uint32_t))dlsym(lib, "BTDiscoveryAgentStartScan");
	n606_stop = (int (*)(void *))dlsym(lib, "BTDiscoveryAgentStopScan");
	n606_name = (int (*)(void *, char *, size_t))dlsym(lib, "BTDeviceGetName");
	n606_class = (int (*)(void *, uint32_t *))dlsym(lib, "BTDeviceGetDeviceClass");
	n606_addr = (int (*)(void *, char *, size_t))dlsym(lib, "BTDeviceGetAddressString");
	if (n606_attach == NULL || n606_create == NULL || n606_start == NULL || n606_stop == NULL || n606_name == NULL ||
	    n606_class == NULL || n606_addr == NULL) {
		n606("N606S missing symbol");
		return 1;
	}
	n606_attached = dispatch_semaphore_create(0);
	n606_until(at[0]);
	dispatch_sync(q, ^{
		rc = n606_attach("n10bthelper", &scbs, NULL, q);
	});
	if (rc != 0 || dispatch_semaphore_wait(n606_attached, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) != 0) {
		n606("N606S attach failed rc=%d", rc);
		return 1;
	}
	dispatch_sync(q, ^{
		rc = n606_create(n606_session, &acbs, NULL, &agent);
	});
	if (rc != 0 || agent == NULL) {
		n606("N606S agent failed rc=%d", rc);
		return 1;
	}
	for (i = 0; i < 4; i++) {
		n606_until(at[i]);
		dispatch_sync(q, ^{
			rc = n606_start(agent, 0, N606_SERVICES);
		});
		n606("N606S start n=%d rc=%d", i, rc);
		sleep(60);
		dispatch_sync(q, ^{
			rc = n606_stop(agent);
		});
		n606("N606S stop n=%d rc=%d", i, rc);
	}
	dispatch_sync(q, ^{
		n606("N606S sum found=%u buds=%u", n606_found, n606_buds);
	});
	return 0;                                           /* process exit ends the session */
}

/* start the scan process once, in its own session so it does not share the helper job's process group */
static void n606_spawn_scan(void)
{
	static int done;
	char *const argv[] = { "n10bthelper", "scan", NULL };
	char *const envp[] = { NULL };
	posix_spawnattr_t attr;
	pid_t pid = 0;
	int rc;

	if (done != 0) {
		return;
	}
	done = 1;
	if (posix_spawnattr_init(&attr) != 0) {
		n606("N606S spawn attr");
		return;
	}
	(void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
	rc = posix_spawn(&pid, "/usr/libexec/n10bthelper", NULL, &attr, argv, envp);
	posix_spawnattr_destroy(&attr);
	n606("N606S spawn rc=%d pid=%d", rc, (int)pid);
}

static int boot(const char *btaddress, int64_t *manuf, char *fw, size_t fwmax)
{
	struct n10_ctl_info ci;
	struct n10_sockaddr_ctl sc;
	struct termios t;
	uint8_t ret[64], addr[6];
	size_t rl = 0;
	int fd, rc = -1, tries;
	char ex[48];

	fd = socket(PF_SYSTEM, SOCK_STREAM, SYSPROTO_CONTROL);
	if (fd < 0) {
		say("socket", errno, NULL);
		return -1;
	}
	memset(&ci, 0, sizeof(ci));
	strlcpy(ci.ctl_name, CTL_NAME, sizeof(ci.ctl_name));
	if (ioctl(fd, N10_CTLIOCGINFO, &ci) != 0) {
		say("ctliocginfo", errno, NULL);
		goto out;
	}
	memset(&sc, 0, sizeof(sc));
	sc.sc_len = sizeof(sc);
	sc.sc_family = AF_SYSTEM;
	sc.ss_sysaddr = AF_SYS_CONTROL;
	sc.sc_id = ci.ctl_id;
	sc.sc_unit = 0;
	if (connect(fd, (struct sockaddr *)&sc, sizeof(sc)) != 0) {
		say("connect", errno, NULL);
		goto out;
	}
	memset(&t, 0, sizeof(t));
	cfmakeraw(&t);
	cfsetspeed(&t, 115200);
	t.c_cflag |= CS8 | CREAD | CLOCAL | CCTS_OFLOW | CRTS_IFLOW;
	if (setsockopt(fd, SYSPROTO_CONTROL, TIOCSETA, &t, sizeof(t)) != 0) {
		say("tiocseta", errno, NULL);
		goto out;
	}
	for (tries = 0; tries < 3; tries++) {
		rc = hci_cmd(fd, 0x0c03, NULL, 0, ret, sizeof(ret), &rl);
		snprintf(ex, sizeof(ex), "reset try=%d st=%02x", tries, rl != 0 ? ret[0] : 0xff);
		say("hci_reset", rc, ex);
		if (rc == 0 && rl >= 1 && ret[0] == 0) {
			break;
		}
		rc = -1;
	}
	if (rc != 0) {
		goto out;
	}
	rc = hci_cmd(fd, 0x1001, NULL, 0, ret, sizeof(ret), &rl);
	if (rc != 0 || rl < 9 || ret[0] != 0) {
		say("read_local_version", rc, NULL);
		rc = -1;
		goto out;
	}
	/* status, hci_version, hci_revision(2), lmp_version, manufacturer(2), lmp_subversion(2) */
	*manuf = (int64_t)(ret[5] | (ret[6] << 8));
	snprintf(fw, fwmax, "hci%02x rev%04x lmp%04x", ret[1], ret[2] | (ret[3] << 8), ret[7] | (ret[8] << 8));
	say("read_local_version", 0, fw);
	if (parse_addr(btaddress, addr) == 0) {
		rc = hci_cmd(fd, 0xfc01, addr, 6, ret, sizeof(ret), &rl);
		say("write_bd_addr", rc, NULL);
		if (rc != 0 || rl < 1 || ret[0] != 0) {
			rc = -1;
			goto out;
		}
	}
	rc = 0;
	n606_patch(fd);                                     /* v606: the boot result stays that of the init above */
out:
	close(fd);
	return rc;
}

static void handle(xpc_object_t msg)
{
	xpc_object_t reply = xpc_dictionary_create_reply(msg);
	const char *id = xpc_dictionary_get_string(msg, "kMsgId");
	xpc_object_t args = xpc_dictionary_get_value(msg, "kMsgArgs");
	int64_t result = 1, manuf = 0;
	char fw[48] = "";

	if (reply == NULL) {
		return;
	}
	say("msg", 0, id != NULL ? id : "(none)");
	if (id != NULL && strcmp(id, "RunBuiltinScript") == 0) {
		const char *script = args != NULL ? xpc_dictionary_get_string(args, "script") : NULL;

		say("script", 0, script != NULL ? script : "(none)");
		if (script != NULL && strcmp(script, "boot") == 0) {
			const char *addr = xpc_dictionary_get_string(args, "btaddress");

			result = boot(addr, &manuf, fw, sizeof(fw)) == 0 ? 0 : 1;
			n606_spawn_scan();                      /* v606: after the UART connection is closed */
			xpc_dictionary_set_int64(reply, "manufacturer", manuf);
			xpc_dictionary_set_string(reply, "firmware", fw);
		} else {
			result = 0;
		}
	} else if (id != NULL && strcmp(id, "RunCommand") == 0) {
		const char *cmd = args != NULL ? xpc_dictionary_get_string(args, "command") : NULL;

		say("command", 0, cmd != NULL ? cmd : "(none)");
		xpc_dictionary_set_string(reply, "output", "");
		result = 0;
	} else if (id != NULL && strcmp(id, "RunExternalScript") == 0) {
		result = 0;
	}
	xpc_dictionary_set_int64(reply, "result", result);
	xpc_connection_send_message(xpc_dictionary_get_remote_connection(msg), reply);
}

/* v668: the GPU test once per start of the helper, in its own session (the kernel's run token allows one run per boot) */
static void n668_spawn_gpu(void)
{
	char *const argv[] = { "n10bthelper", "gpu", NULL };
	char *const envp[] = { NULL };
	posix_spawnattr_t attr;
	pid_t pid = 0;
	int rc;

	if (posix_spawnattr_init(&attr) != 0) {
		return;
	}
	(void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
	rc = posix_spawn(&pid, "/usr/libexec/n10bthelper", NULL, &attr, argv, envp);
	posix_spawnattr_destroy(&attr);
	say("gpu spawn", rc, NULL);
}

/* the iOS SDK header marks xpc_connection_create_mach_service unavailable; libxpc exports it, so it is looked up at run time */
#ifndef XPC_CONNECTION_MACH_SERVICE_LISTENER
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1 << 0)
#endif
typedef xpc_connection_t (*n10_create_mach_service_fn)(const char *, dispatch_queue_t, uint64_t);

int main(int argc, char **argv)
{
	n10_create_mach_service_fn create = (n10_create_mach_service_fn)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
	xpc_connection_t l;

	if (fcntl(2, F_GETFD) < 0) {                        /* the report lines need fd 2 */
		int nul = open("/dev/null", O_WRONLY);

		if (nul >= 0 && nul != 2) {
			(void)dup2(nul, 2);
			close(nul);
		}
	}
	if (argc > 1 && strcmp(argv[1], "scan") == 0) {
		return n606_scan();
	}
	if (argc > 1 && strcmp(argv[1], "gpu") == 0) {
		return n10gpu_test();
	}
	if (argc > 1 && strcmp(argv[1], "gpup") == 0) {
		return n10gpu_probe_llvm();
	}
	if (argc > 1 && strcmp(argv[1], "gpul") == 0) {                  /* v669: gpul <start> */
		return n10gpu_load(argc > 2 ? (uint32_t)atoi(argv[2]) : 1u);
	}
	if (argc > 1 && strcmp(argv[1], "gpud") == 0) {                  /* v673: gpud <first> <last> */
		return n10gpu_d(argc > 2 ? (uint32_t)atoi(argv[2]) : 1u, argc > 3 ? (uint32_t)atoi(argv[3]) : 0u);
	}
	if (argc > 1 && strcmp(argv[1], "gpux") == 0) {                  /* v669: gpux <start> <last> <how> */
		return n10t_verdict(n10gpu_x(argc > 2 ? (uint32_t)atoi(argv[2]) : 1u, argc > 3 ? (uint32_t)atoi(argv[3]) : 5u, argc > 4 ? (uint32_t)atoi(argv[4]) : 2u,
		    argc > 5 ? (uint32_t)atoi(argv[5]) : 0u));
	}
	if (argc > 1 && strcmp(argv[1], "gpum") == 0) {                  /* v674: Mesa's compiler (design 43.4) */
		return n10gpu_m();
	}
	if (argc > 1 && strcmp(argv[1], "gpug") == 0) {                  /* v676: gallium draws (GPU design 50, part B) */
		return n10gpu_g(argc > 2 ? (uint32_t)atoi(argv[2]) : 0u);
	}
	if (argc > 1 && strcmp(argv[1], "gpuc") == 0) {                  /* v676: the first Metal draw (parts C1, C2) */
		return n10t_verdict(n10gpu_c(argc > 2 ? (uint32_t)atoi(argv[2]) : 2u));
	}
	if (create == NULL) {
		say("xpc_connection_create_mach_service missing", 1, NULL);
		return 1;
	}
	l = create("com.apple.BlueTool", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);

	if (l == NULL) {
		say("listener", 1, NULL);
		return 1;
	}
	xpc_connection_set_event_handler(l, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
			return;
		}
		xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t m) {
			if (xpc_get_type(m) == XPC_TYPE_DICTIONARY) {
				handle(m);
			}
		});
		xpc_connection_resume((xpc_connection_t)peer);
	});
	n668_spawn_gpu();                                   /* v719: before the listener can open a socket, so the child inherits none */
	xpc_connection_resume(l);
	dispatch_main();
}
