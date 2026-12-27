// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "modemd.h"

/* Only one AT transaction may own /dev/ttyC0 at a time.  Calls are short
 * (seconds at most); data-up waits for registration outside this lock so
 * status queries keep being served by other client threads. */
static pthread_mutex_t at_mutex = PTHREAD_MUTEX_INITIALIZER;

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int write_all(int fd, const void *buf, size_t len, int timeout_ms)
{
	const char *p = buf;
	size_t off = 0;
	long long end = now_ms() + timeout_ms;

	while (off < len) {
		ssize_t n = write(fd, p + off, len - off);
		if (n > 0) { off += (size_t)n; continue; }
		if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
			long long left = end - now_ms();
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			if (left <= 0 || poll(&pfd, 1, (int)left) < 0)
				return -1;
			continue;
		}
		return -1;
	}
	return 0;
}

int modemd_at_open(const char *dev, int baud)
{
	struct termios tio;
	int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
	speed_t spd = B115200;

	if (fd < 0)
		return -1;
	if (baud == 9600) spd = B9600;
	else if (baud == 38400) spd = B38400;
#ifdef B230400
	else if (baud == 230400) spd = B230400;
#endif
#ifdef B460800
	else if (baud == 460800) spd = B460800;
#endif
	if (tcgetattr(fd, &tio) == 0) {
		cfmakeraw(&tio);
		cfsetispeed(&tio, spd);
		cfsetospeed(&tio, spd);
		tio.c_cflag |= CLOCAL | CREAD;
		tio.c_cc[VMIN] = 0;
		tio.c_cc[VTIME] = 0;
		tcsetattr(fd, TCSANOW, &tio);
	}
	tcflush(fd, TCIOFLUSH);
	return fd;
}

void modemd_at_close(struct modemd_at *at)
{
	if (at && at->fd >= 0) {
		close(at->fd);
		at->fd = -1;
	}
}

static void drain_input(struct modemd_at *at)
{
	char tmp[512];
	ssize_t n;

	while ((n = read(at->fd, tmp, sizeof(tmp) - 1)) > 0) {
		tmp[n] = 0;
		/*
		 * Incoming calls arrive as +EAIC URCs (with AT+EAIC=2); the
		 * modem needs an AT+EAIC=0,... approval before exposing the
		 * call in +CLCCS/+CLCC.  Never discard unsolicited bytes:
		 * feed them to the call state machine.
		 */
		if (at->owner)
			modemd_call_handle_event(at->owner, tmp);
	}
}

static int has_final(const char *s, int *is_err)
{
	const char *p;

	if (strstr(s, "+CME ERROR:") || strstr(s, "+CMS ERROR:")) {
		*is_err = 1;
		return !strstr(s, "\r\nOK\r\n") && !strstr(s, "\nOK\r\n");
	}
	p = s;
	while ((p = strstr(p, "OK")) != NULL) {
		int bol = (p == s) || p[-1] == '\n' || p[-1] == '\r';
		int eol = p[2] == '\0' || p[2] == '\r' || p[2] == '\n';
		if (bol && eol) { *is_err = 0; return 1; }
		p += 2;
	}
	p = s;
	while ((p = strstr(p, "ERROR")) != NULL) {
		int bol = (p == s) || p[-1] == '\n' || p[-1] == '\r';
		int eol = p[5] == '\0' || p[5] == '\r' || p[5] == '\n';
		if (bol && eol) { *is_err = 1; return 1; }
		p += 5;
	}
	return 0;
}

static int at_exchange_unlocked(struct modemd_at *at, const char *cmd,
				char *resp, size_t len, int timeout_ms)
{
	char tx[512];
	size_t clen, off = 0;
	long long end;
	int is_err = 0;

	clen = strnlen(cmd, sizeof(tx) - 3);
	memcpy(tx, cmd, clen);
	tx[clen++] = '\r';
	if (write_all(at->fd, tx, clen, timeout_ms) < 0)
		return -1;
	end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		struct pollfd pfd = { .fd = at->fd, .events = POLLIN };
		long long left = end - now_ms();
		int pr;

		pr = poll(&pfd, 1, left > 0 ? (int)left : 0);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			break;
		if (pfd.revents & POLLIN) {
			ssize_t n = read(at->fd, resp + off, len - 1 - off);

			if (n > 0) {
				off += (size_t)n;
				resp[off] = 0;
				if (has_final(resp, &is_err))
					return is_err ? -2 : 0;
				if (off >= len - 1)
					break;
			}
		}
	}
	return -3; /* timeout */
}

static void handle_pending_eaic_unlocked(struct modemd_at *at)
{
	struct modemd *m = at ? at->owner : NULL;
	int tries = 0;

	while (m && m->eaic_pending && tries < 4) {
		char cmd[64], resp[512];
		int f0 = m->eaic_f0, f4 = m->eaic_f4, rc;

		tries++;
		m->eaic_pending = 0;
		snprintf(cmd, sizeof(cmd), "AT+EAIC=0,%d,%d", f0, f4);
		resp[0] = 0;
		rc = at_exchange_unlocked(at, cmd, resp, sizeof(resp), 3000);
		modemd_call_handle_event(m, resp);
		if (rc < 0 && tries < 2) {
			m->eaic_pending = 1;
			m->eaic_f0 = f0;
			m->eaic_f4 = f4;
		}
	}
}

static int modemd_at_cmd_unlocked(struct modemd_at *at, const char *cmd,
				  char *resp, size_t len, int timeout_ms)
{
	int rc;

	if (!at || at->fd < 0)
		return -1;
	if (!resp || !len)
		return -1;
	resp[0] = 0;
	drain_input(at);
	handle_pending_eaic_unlocked(at);
	rc = at_exchange_unlocked(at, cmd, resp, len, timeout_ms);
	if (at->owner) {
		modemd_call_handle_event(at->owner, resp);
		handle_pending_eaic_unlocked(at);
	}
	return rc;
}

int modemd_at_cmd(struct modemd_at *at, const char *cmd, char *resp,
		  size_t len, int timeout_ms)
{
	int rc;

	pthread_mutex_lock(&at_mutex);
	rc = modemd_at_cmd_unlocked(at, cmd, resp, len, timeout_ms);
	pthread_mutex_unlock(&at_mutex);
	return rc;
}

static int modemd_at_cmd_prompt_unlocked(struct modemd_at *at,
					 const char *cmd,
					 const char *payload,
					 size_t payload_len,
					 char eof, char *resp, size_t len,
					 int timeout_ms)
{
	char tx[512];
	size_t clen, off = 0;
	long long end;
	int is_err = 0, got_prompt = 0;

	if (!at || at->fd < 0)
		return -1;
	if (!resp || !len)
		return -1;
	resp[0] = 0;
	drain_input(at);
	clen = strnlen(cmd, sizeof(tx) - 3);
	memcpy(tx, cmd, clen);
	tx[clen++] = '\r';
	if (write_all(at->fd, tx, clen, timeout_ms) < 0)
		return -1;
	end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		struct pollfd pfd = { .fd = at->fd, .events = POLLIN };
		long long left = end - now_ms();
		int pr = poll(&pfd, 1, left > 0 ? (int)left : 0);

		if (pr <= 0) {
			if (pr < 0 && errno == EINTR)
				continue;
			break;
		}
		if (pfd.revents & POLLIN) {
			ssize_t n = read(at->fd, resp + off, len - 1 - off);

			if (n > 0) {
				off += (size_t)n;
				resp[off] = 0;
				if (strchr(resp, '>')) {
					got_prompt = 1;
					break;
				}
				if (has_final(resp, &is_err))
					return -2;
			}
		}
	}
	if (!got_prompt)
		return -3;
	if (payload_len + (eof ? 1 : 0) > 0) {
		char *buf = malloc(payload_len + (eof ? 1 : 0));

		if (!buf)
			return -1;
		if (payload_len)
			memcpy(buf, payload, payload_len);
		if (eof)
			buf[payload_len] = eof;
		if (write_all(at->fd, buf, payload_len + (eof ? 1 : 0),
			      timeout_ms) < 0) {
			free(buf);
			return -1;
		}
		free(buf);
	}
	off = 0;
	end = now_ms() + timeout_ms;
	while (now_ms() < end) {
		struct pollfd pfd = { .fd = at->fd, .events = POLLIN };
		long long left = end - now_ms();
		int pr = poll(&pfd, 1, left > 0 ? (int)left : 0);

		if (pr <= 0) {
			if (pr < 0 && errno == EINTR)
				continue;
			break;
		}
		if (pfd.revents & POLLIN) {
			ssize_t n = read(at->fd, resp + off, len - 1 - off);

			if (n > 0) {
				off += (size_t)n;
				resp[off] = 0;
				if (has_final(resp, &is_err))
					return is_err ? -2 : 0;
			}
		}
	}
	return -3;
}

int modemd_at_cmd_prompt(struct modemd_at *at, const char *cmd,
			 const char *payload, size_t payload_len,
			 char eof, char *resp, size_t len, int timeout_ms)
{
	int rc;

	pthread_mutex_lock(&at_mutex);
	rc = modemd_at_cmd_prompt_unlocked(at, cmd, payload, payload_len,
					   eof, resp, len, timeout_ms);
	pthread_mutex_unlock(&at_mutex);
	return rc;
}

static int modemd_at_expect_unlocked(struct modemd_at *at, const char *prefix,
				     char *out, size_t len)
{
	long long end = now_ms() + 2000;
	size_t off = 0;

	if (!at || at->fd < 0 || !out || !len)
		return -1;
	out[0] = 0;
	while (now_ms() < end) {
		struct pollfd pfd = { .fd = at->fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 200);

		if (pr <= 0)
			continue;
		if (pfd.revents & POLLIN) {
			ssize_t n = read(at->fd, out + off, len - 1 - off);

			if (n > 0) {
				off += (size_t)n;
				out[off] = 0;
				if (strstr(out, prefix))
					return 0;
			}
		}
	}
	return -1;
}

int modemd_at_expect(struct modemd_at *at, const char *prefix, char *out,
		     size_t len)
{
	int rc;

	pthread_mutex_lock(&at_mutex);
	rc = modemd_at_expect_unlocked(at, prefix, out, len);
	pthread_mutex_unlock(&at_mutex);
	return rc;
}

/* -------- response parsers -------- */

static const char *find_line(const char *resp, const char *prefix)
{
	const char *p = resp;
	size_t plen = strlen(prefix);

	while (p && *p) {
		if (!strncmp(p, prefix, plen))
			return p;
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	return NULL;
}


int modemd_parse_cpin(const char *resp, char *state, size_t len)
{
	const char *p;

	if (!state || len < 8)
		return -1;
	snprintf(state, len, "unknown");
	if (!resp)
		return -1;
	p = find_line(resp, "+CPIN:");
	if (p) {
		p += 6;
		while (*p == ' ') p++;
		if (!strncmp(p, "READY", 5))
			snprintf(state, len, "ready");
		else if (strstr(p, "SIM PIN") || strstr(p, "PH-SIM PIN"))
			snprintf(state, len, "pin_required");
		else if (strstr(p, "SIM PUK") || strstr(p, "PH-SIM PUK"))
			snprintf(state, len, "puk_required");
		else if (strstr(p, "SIM") && strstr(p, "not inserted"))
			snprintf(state, len, "absent");
		return 0;
	}
	if (strstr(resp, "+CME ERROR: 10") || strstr(resp, "+CME ERROR: 13"))
		snprintf(state, len, "absent");
	else if (strstr(resp, "+CME ERROR: 14"))
		snprintf(state, len, "unknown");
	return 0;
}

int modemd_parse_reg(const char *resp, char *state, size_t len)
{
	const char *p;

	if (!state || len < 10)
		return -1;
	snprintf(state, len, "unknown");
	if (!resp)
		return -1;
	p = find_line(resp, "+CEREG:");
	if (!p) p = find_line(resp, "+CGREG:");
	if (!p) p = find_line(resp, "+CREG:");
	if (p) {
		const char *colon = strchr(p, ':');
		int n = 0, stat = -1;

		if (colon) {
			colon++;
			while (*colon == ' ') colon++;
			if (sscanf(colon, "%d,%d", &n, &stat) == 2) {
				if (stat == 1 || stat == 5)
					snprintf(state, len, "registered");
				else if (stat == 2)
					snprintf(state, len, "searching");
				else if (stat == 3)
					snprintf(state, len, "denied");
				else if (stat == 0)
					snprintf(state, len, "not_registered");
				else
					snprintf(state, len, "unknown");
				return 0;
			}
		}
	}
	return 0;
}

int modemd_parse_cops(const char *resp, char *op, size_t oplen,
		      char *rat, size_t ratlen)
{
	const char *p = find_line(resp, "+COPS:");

	if (op && oplen) op[0] = 0;
	if (rat && ratlen) snprintf(rat, ratlen, "unknown");
	if (!p)
		return -1;
	p = strchr(p, ':');
	if (!p)
		return -1;
	{
		int mode = 0, fmt = 0, act = -1;
		char name[64] = { };
		const char *q = p + 1;

		while (*q == ' ') q++;
		mode = atoi(q);
		(void)mode;
		/* find second comma then quoted operator, then act after last comma */
		q = strchr(q, ',');
		if (!q) return -1;
		q++;
		fmt = atoi(q);
		(void)fmt;
		{
			const char *a = strchr(q, '"');
			const char *b = a ? strchr(a + 1, '"') : NULL;

			if (a && b) {
				size_t n = (size_t)(b - a - 1);

				if (n >= sizeof(name)) n = sizeof(name) - 1;
				memcpy(name, a + 1, n);
				name[n] = 0;
				if (op) snprintf(op, oplen, "%s", name);
				b++;
				while (*b == ' ' || *b == ',') b++;
				act = atoi(b);
			}
		}
		if (rat && ratlen) {
			switch (act) {
			case 7: snprintf(rat, ratlen, "lte"); break;
			case 4: case 5: case 6: case 2:
				snprintf(rat, ratlen, "3g"); break;
			case 0: case 1: case 3:
				snprintf(rat, ratlen, "2g"); break;
			default: snprintf(rat, ratlen, "unknown"); break;
			}
		}
	}
	return 0;
}

int modemd_parse_csq(const char *resp)
{
	const char *p = find_line(resp, "+CSQ:");

	if (!p)
		return -1;
	p = strchr(p, ':');
	if (!p)
		return -1;
	return atoi(p + 1);
}

int modemd_parse_cme(const char *resp)
{
	const char *p = strstr(resp, "+CME ERROR:");

	if (!p)
		return -1;
	return atoi(p + 10);
}

/* AT+CIMI returns the IMSI as a bare digit line; the first 5 digits are
 * MCC+MNC used to pick the operator APN (dialer/data toggle). */
static void parse_imsi(const char *resp, char *out, size_t len)
{
	const char *p = resp;

	out[0] = 0;
	if (!resp)
		return;
	while (*p) {
		const char *e = strpbrk(p, "\r\n");
		size_t n = e ? (size_t)(e - p) : strlen(p);
		size_t i;
		int digits = n >= 6 && n < len;

		for (i = 0; digits && i < n; i++)
			if (p[i] < '0' || p[i] > '9')
				digits = 0;
		if (digits) {
			memcpy(out, p, n);
			out[n] = 0;
			return;
		}
		if (!e)
			break;
		p = e + 1;
	}
}

int modemd_sim_status(struct modemd *m, char *body, size_t len)
{
	char resp[1024];

	snprintf(body, len, "sim=%s", m->sim_state[0] ? m->sim_state : "unknown");
	if (!m->at_ok || !m->at.fd)
		return 0;
	if (modemd_at_cmd(&m->at, "AT+CPIN?", resp, sizeof(resp), 3000) < 0) {
		/* still parse CME error codes from response */
	}
	modemd_parse_cpin(resp, m->sim_state, sizeof(m->sim_state));
	snprintf(body, len, "sim=%s", m->sim_state);
	return 0;
}

int modemd_sim_unlock(struct modemd *m, const char *pin, char *body,
		      size_t len)
{
	char cmd[128], resp[512];

	if (!m->at_ok)
		return -1;
	snprintf(cmd, sizeof(cmd), "AT+CPIN=\"%s\"", pin);
	if (modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000) < 0)
		return -1;
	snprintf(m->sim_state, sizeof(m->sim_state), "ready");
	snprintf(body, len, "sim=ready");
	return 0;
}

int modemd_sim_unlock_puk(struct modemd *m, const char *puk, const char *pin,
			  char *body, size_t len)
{
	char cmd[160], resp[512];

	if (!m->at_ok)
		return -1;
	snprintf(cmd, sizeof(cmd), "AT+CPIN=\"%s\",\"%s\"", puk, pin);
	if (modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 8000) < 0)
		return -1;
	snprintf(m->sim_state, sizeof(m->sim_state), "ready");
	snprintf(body, len, "sim=ready");
	return 0;
}

int modemd_network_apply_mode(struct modemd *m, const char *mode)
{
	const char *cmd;
	char resp[512];

	if (!m || !m->at_ok || !mode)
		return -1;
	if (!strcmp(mode, "auto"))
		cmd = "AT+ERAT=6,4";
	else if (!strcmp(mode, "lte"))
		cmd = "AT+ERAT=3,0";
	else if (!strcmp(mode, "3g"))
		cmd = "AT+ERAT=1,0";
	else if (!strcmp(mode, "2g"))
		cmd = "AT+ERAT=0,0";
	else
		return -1;
	if (modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 8000) < 0)
		return -1;
	snprintf(m->net_mode, sizeof(m->net_mode), "%s", mode);
	return 0;
}

int modemd_network_set_mode(struct modemd *m, const char *mode)
{
	char resp[512], old[16], apn[64] = { };
	FILE *f;
	int tries;

	if (!m || !m->at_ok || !mode)
		return -1;
	snprintf(old, sizeof(old), "%s", m->net_mode[0] ? m->net_mode : "auto");
	if (modemd_network_apply_mode(m, mode) < 0)
		return -1;
	modemd_data_down(m);
	modemd_at_cmd(&m->at, "AT+EGTYPE=1", resp, sizeof(resp), 3000);
	modemd_at_cmd(&m->at, "AT+EIFCONFIG=3", resp, sizeof(resp), 3000);
	modemd_at_cmd(&m->at, "AT+EIAREG=1", resp, sizeof(resp), 3000);
	if (modemd_saved_apn(apn, sizeof(apn)) == 0 && apn[0]) {
		char cmd[128];

		snprintf(cmd, sizeof(cmd), "AT+EIAAPN=\"%s\",0", apn);
		modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000);
	}
	/*
	 * AT+ERAT only stores the preference; on this MD1 firmware the radio
	 * keeps using the old RAT until the radio is restarted.  Cycle CFUN
	 * here so switching 2G/3G/LTE/auto applies immediately, without a
	 * tablet reboot.  Keep EDALLOW before CFUN=1 as required by stock MD1.
	 */
	if (modemd_at_cmd(&m->at, "AT+CFUN=0", resp, sizeof(resp), 15000) < 0) {
		snprintf(m->net_mode, sizeof(m->net_mode), "%s", old);
		return -1;
	}
	usleep(300000);
	for (tries = 0; tries < 3; tries++) {
		modemd_at_cmd(&m->at, "AT+EDALLOW=1", resp, sizeof(resp),
			      3000);
		if (modemd_at_cmd(&m->at, "AT+CFUN=1", resp, sizeof(resp),
				  30000) == 0)
			break;
		usleep(1000000);
	}
	if (tries == 3) {
		snprintf(m->net_mode, sizeof(m->net_mode), "%s", old);
		return -1;
	}
	/* CFUN=0/1 restores the modem's default URC setup on MD1.  Restore
	 * the LTE attach setup and all call/SMS URCs immediately, otherwise
	 * the next incoming SMS is sent as a direct +CMT URC and lost
	 * between AT commands and calls lose their indication setup. */
	modemd_at_cmd(&m->at, "AT+EGTYPE=1", resp, sizeof(resp), 3000);
	modemd_at_cmd(&m->at, "AT+EIFCONFIG=3", resp, sizeof(resp), 3000);
	modemd_at_cmd(&m->at, "AT+EIAREG=1", resp, sizeof(resp), 3000);
	modemd_at_cmd(&m->at, "AT+EDALLOW=1", resp, sizeof(resp), 3000);
	if (modemd_internet_apn(m, apn, sizeof(apn)) == 0 && apn[0]) {
		char cmd[128];

		snprintf(cmd, sizeof(cmd), "AT+EIAAPN=\"%s\",0", apn);
		modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000);
	}
	modemd_sms_arm(&m->at);
	modemd_call_init(m);
	mkdir("/var/lib/fplus-t800-modem", 0755);
	f = fopen("/var/lib/fplus-t800-modem/netmode", "w");
	if (f) {
		fprintf(f, "%s\n", mode);
		fclose(f);
	}
	return 0;
}

int modemd_network_query(struct modemd *m, char *body, size_t len)
{
	char resp[1024], state[32], op[64], rat[32], imsi[32] = { };
	char cs[32] = { };
	int csq = -1;
	int pos = 0;

	if (!m->at_ok)
		return -1;
	resp[0] = 0;
	if (modemd_at_cmd(&m->at, "AT+CEREG?", resp, sizeof(resp), 3000) < 0 &&
	    !strstr(resp, "+CEREG"))
		memset(resp, 0, sizeof(resp));
	modemd_parse_reg(resp, state, sizeof(state));
	if (strcmp(state, "registered") != 0 &&
	    modemd_at_cmd(&m->at, "AT+CGREG?", resp, sizeof(resp), 3000) == 0) {
		char ps[32] = { };

		modemd_parse_reg(resp, ps, sizeof(ps));
		if (!strcmp(ps, "registered") || !strcmp(state, "unknown"))
			snprintf(state, sizeof(state), "%s", ps);
	}
	if (modemd_at_cmd(&m->at, "AT+CREG?", resp, sizeof(resp), 3000) == 0)
		modemd_parse_reg(resp, cs, sizeof(cs));
	if (!cs[0])
		snprintf(cs, sizeof(cs), "unknown");
	if (modemd_at_cmd(&m->at, "AT+COPS?", resp, sizeof(resp), 3000) == 0)
		modemd_parse_cops(resp, op, sizeof(op), rat, sizeof(rat));
	else { op[0] = 0; snprintf(rat, sizeof(rat), "unknown"); }
	if (modemd_at_cmd(&m->at, "AT+CSQ", resp, sizeof(resp), 3000) == 0)
		csq = modemd_parse_csq(resp);
	if (modemd_at_cmd(&m->at, "AT+CIMI", resp, sizeof(resp), 3000) == 0)
		parse_imsi(resp, imsi, sizeof(imsi));
	/*
	 * +ERAT? reports the current firmware RAT pair; older MD1 builds
	 * sometimes answer with a generic pair (5,4) that does not match the
	 * configured preference.  The mode shown in the UI is the preference
	 * we applied and persisted in m->net_mode, not that diagnostic value.
	 */
	if (!m->net_mode[0])
		snprintf(m->net_mode, sizeof(m->net_mode), "auto");
	snprintf(m->net_state, sizeof(m->net_state), "%s", state);
	snprintf(m->operator_name, sizeof(m->operator_name), "%s", op);
	snprintf(m->rat, sizeof(m->rat), "%s", rat);
	m->signal = csq;
	pos += snprintf(body + pos, pos < (int)len ? len - pos : 0,
			"state=%s\noperator=%s\nsignal=%d\nrat=%s\ncs=%s\nimsi=%s\nmode=%s\n",
			state, op, csq, rat, cs, imsi, m->net_mode);
	return 0;
}
