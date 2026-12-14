/*
 * n10bthelper: stands in for /usr/sbin/BlueTool on the Note10+ port (the kernel runs this file for launchd's job com.apple.BlueTool,
 * only when it exists). It answers bluetoothd's XPC requests and, for RunBuiltinScript "boot", brings the Bluetooth chip up over the
 * kernel control "com.apple.uart.bluetooth": HCI Reset, Read_Local_Version, Write_BD_ADDR. No firmware load, no baud change,
 * no file writes, nothing else on the system is touched. The Bluetooth address only arrives in the request.
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioccom.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>
#include <xpc/xpc.h>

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

#define CTL_NAME "com.apple.uart.bluetooth"
#define STEP_TIMEOUT_MS 2000

static void say(const char *step, int rc, const char *extra)
{
	fprintf(stderr, "n10bthelper: step=%s rc=%d %s\n", step, rc, extra != NULL ? extra : "");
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

/* the iOS SDK header marks xpc_connection_create_mach_service unavailable; libxpc exports it, so it is looked up at run time */
#ifndef XPC_CONNECTION_MACH_SERVICE_LISTENER
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1 << 0)
#endif
typedef xpc_connection_t (*n10_create_mach_service_fn)(const char *, dispatch_queue_t, uint64_t);

int main(void)
{
	n10_create_mach_service_fn create = (n10_create_mach_service_fn)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
	xpc_connection_t l;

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
	xpc_connection_resume(l);
	dispatch_main();
}
