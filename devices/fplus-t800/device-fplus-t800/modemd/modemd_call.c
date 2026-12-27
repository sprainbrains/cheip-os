// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>

#include "modemd.h"

static long long call_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static char *trim_ws(char *s)
{
	char *e;

	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
		s++;
	e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' ||
			 e[-1] == '\r' || e[-1] == '\n'))
		*--e = 0;
	return s;
}

static void set_call_number(struct modemd *m, const char *num)
{
	if (!num || !*num)
		return;
	snprintf(m->call_number, sizeof(m->call_number), "%s", num);
}

static void extract_quoted_number(const char *line, char *out, size_t len)
{
	const char *q = strchr(line, '"');
	const char *qe;
	size_t n;

	if (!out || !len)
		return;
	out[0] = 0;
	if (q) {
		qe = strchr(q + 1, '"');
		n = qe ? (size_t)(qe - q - 1) : strlen(q + 1);
		q++;
	} else {
		const char *p = strchr(line, ':');

		if (!p)
			return;
		p++;
		while (*p == ' ')
			p++;
		q = p;
		qe = strchr(p, ',');
		n = qe ? (size_t)(qe - p) : strlen(p);
	}
	if (n >= len)
		n = len - 1;
	memcpy(out, q, n);
	out[n] = 0;
	q = out;
	while (*q == ' ')
		q++;
	if (q != out)
		memmove(out, q, strlen(q) + 1);
}

static int parse_eaic(const char *line, int *f0, int *f4, char *num, size_t num_len)
{
	char buf[256], *fields[16];
	char *p;
	int nf = 0;
	const char *c = strchr(line, ':');

	if (!c)
		return -1;
	c++;
	while (*c == ' ')
		c++;
	snprintf(buf, sizeof(buf), "%s", c);
	p = buf;
	fields[nf++] = p;
	for (; *p && nf < 16; p++) {
		if (*p == ',') {
			*p = 0;
			fields[nf++] = p + 1;
		}
	}
	if (nf < 5)
		return -1;
	*f0 = atoi(fields[0]);
	*f4 = atoi(fields[4]);
	if (num && num_len) {
		char tmp[128];

		snprintf(tmp, sizeof(tmp), "%s", fields[1]);
		extract_quoted_number(tmp, num, num_len);
	}
	return 0;
}

static int parse_clccs(const char *line, int *dir, int *stat, char *num, size_t num_len)
{
	int id = 0, mpty = 0;

	if (sscanf(line + 7, "%d,%d,,,,%d,%d", &id, dir, &mpty, stat) < 4)
		return -1;
	(void)id;
	(void)mpty;
	if (num && num_len)
		extract_quoted_number(line, num, num_len);
	return 0;
}

static int parse_clcc(const char *line, int *dir, int *stat, char *num, size_t num_len)
{
	int id = 0, mode = 0, mpty = 0;

	if (sscanf(line + 6, "%d,%d,%d,%d,%d", &id, dir, stat, &mode, &mpty) < 3)
		return -1;
	(void)id;
	(void)mode;
	(void)mpty;
	if (num && num_len)
		extract_quoted_number(line, num, num_len);
	return 0;
}

static void apply_call_state(struct modemd *m, int dir, int stat)
{
	m->call_incoming = dir ? 1 : 0;
	switch (stat) {
	case 2:
	case 3:
		m->call_state = MODEMD_CALL_DIALING;
		break;
	case 4:
		m->call_state = MODEMD_CALL_RINGING;
		m->call_incoming = 0;
		break;
	case 5:
	case 12:
		m->call_state = MODEMD_CALL_RINGING;
		m->call_incoming = 1;
		break;
	case 6:
	case 13:
	case 14:
		m->call_state = MODEMD_CALL_ACTIVE;
		break;
	default:
		break;
	}
	m->call_started_ms = call_now_ms();
}

static void apply_clccs_line(struct modemd *m, const char *line)
{
	int dir = 0, stat = -1;
	char num[64] = { };

	if (parse_clccs(line, &dir, &stat, num, sizeof(num)) < 0)
		return;
	if (num[0])
		set_call_number(m, num);
	apply_call_state(m, dir, stat);
}

static void apply_clcc_line(struct modemd *m, const char *line)
{
	int dir = 0, stat = -1;
	char num[64] = { };

	if (parse_clcc(line, &dir, &stat, num, sizeof(num)) < 0)
		return;
	if (num[0])
		set_call_number(m, num);
	if (stat == 0 || stat == 1) {
		m->call_state = MODEMD_CALL_ACTIVE;
		m->call_incoming = dir ? 1 : 0;
		m->call_started_ms = call_now_ms();
	} else if (stat == 2 || stat == 3) {
		m->call_state = MODEMD_CALL_DIALING;
		m->call_incoming = 0;
		m->call_started_ms = call_now_ms();
	} else if (stat == 4 || stat == 5) {
		m->call_state = MODEMD_CALL_RINGING;
		m->call_incoming = stat == 5 ? 0 : 1;
		m->call_started_ms = call_now_ms();
	}
}

static void handle_urc_line(struct modemd *m, char *line)
{
	line = trim_ws(line);
	if (!*line)
		return;
	if (!strncmp(line, "+EAIC:", 6)) {
		int f0 = 0, f4 = 0;
		char num[64] = { };

		if (parse_eaic(line, &f0, &f4, num, sizeof(num)) == 0) {
			if (m->call_state == MODEMD_CALL_IDLE ||
			    m->call_state == MODEMD_CALL_RINGING) {
				m->call_state = MODEMD_CALL_RINGING;
				m->call_incoming = 1;
				m->call_started_ms = call_now_ms();
				set_call_number(m, num);
			}
			m->eaic_pending = 1;
			m->eaic_f0 = f0;
			m->eaic_f4 = f4;
		}
		return;
	}
	if (!strncmp(line, "+CLCCS:", 7)) {
		apply_clccs_line(m, line);
		return;
	}
	if (!strncmp(line, "+CLCC:", 6)) {
		apply_clcc_line(m, line);
		return;
	}
	if (strstr(line, "RING") || strstr(line, "CRING")) {
		if (m->call_state == MODEMD_CALL_IDLE) {
			m->call_state = MODEMD_CALL_RINGING;
			m->call_incoming = 1;
		}
		if (m->call_state == MODEMD_CALL_RINGING)
			m->call_started_ms = call_now_ms();
		return;
	}
	if (strstr(line, "+CLIP:")) {
		char num[64] = { };
		const char *q = strchr(line, '"');

		extract_quoted_number(line, num, sizeof(num));
		if (m->call_state == MODEMD_CALL_IDLE) {
			m->call_state = MODEMD_CALL_RINGING;
			m->call_incoming = 1;
		}
		if (m->call_state == MODEMD_CALL_RINGING && q && num[0]) {
			set_call_number(m, num);
			m->call_incoming = 1;
			m->call_started_ms = call_now_ms();
		}
		return;
	}
	if (!strncmp(line, "+CIEV:", 6)) {
		int ind = -1, val = -1;

		if (sscanf(line + 6, "%d,%d", &ind, &val) == 2 &&
		    ind == 5 && val == 0) {
			m->call_state = MODEMD_CALL_IDLE;
			m->call_incoming = 0;
			m->call_number[0] = 0;
		}
		return;
	}
	if (strstr(line, "NO CARRIER") || strstr(line, "BUSY") ||
	    strstr(line, "NO ANSWER") || strstr(line, "NO DIALTONE") ||
	    strstr(line, "HANGUP")) {
		m->call_state = MODEMD_CALL_IDLE;
		m->call_incoming = 0;
		m->call_number[0] = 0;
	}
}

int modemd_call_handle_event(struct modemd *m, const char *event)
{
	if (!m || !event)
		return -1;
	for (const char *p = event; *p; p++) {
		char c = *p;

		if (c == '\r')
			continue;
		if (c == '\n') {
			m->urc_line[m->urc_len] = 0;
			handle_urc_line(m, m->urc_line);
			m->urc_len = 0;
			continue;
		}
		if (m->urc_len + 1 < sizeof(m->urc_line))
			m->urc_line[m->urc_len++] = c;
		else
			m->urc_len = 0;
	}
	return 0;
}

static void normalize_dial_number(const char *in, char *out, size_t out_len)
{
	size_t len = strlen(in);
	int digits = 1;

	for (size_t i = 0; i < len; i++) {
		if (in[i] == '+' && i == 0)
			continue;
		if (!strchr("0123456789*#", in[i]))
			continue;
		if (!isdigit((unsigned char)in[i]))
			digits = 0;
	}
	if (in[0] == '+') {
		snprintf(out, out_len, "%s", in);
	} else if (len > 2 && in[0] == '0' && in[1] == '0') {
		snprintf(out, out_len, "+%s", in + 2);
	} else if (len == 11 && in[0] == '8' && digits) {
		/* Russian domestic trunk prefix: 8XXXXXXXXXX -> +7XXXXXXXXXX */
		snprintf(out, out_len, "+7%s", in + 1);
	} else if (len == 11 && in[0] == '7' && digits) {
		/* Caller ID / history numbers arrive as 7XXXXXXXXXX without + */
		snprintf(out, out_len, "+%s", in);
	} else {
		snprintf(out, out_len, "%s", in);
	}
}

int modemd_call_init(struct modemd *m)
{
	static const char *const cmds[] = {
		"AT+CLIP=1",
		"AT+COLP=1",
		"AT+CCWA=1",
		"AT+ECPI=4294967295",
		"AT+EAIC=2",
		"AT+EVOCD=1",
		"AT+ECCP=1",
		"AT+EECCFC=1",
		"AT+CSSN=1,1",
		"AT+CNAP=1",
		"AT+ESSP=1",
		"AT+CMER=1,0,0,2,0",
	};
	char resp[512];

	if (!m || !m->at_ok)
		return -1;
	for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
		modemd_at_cmd(&m->at, cmds[i], resp, sizeof(resp), 3000);
	return 0;
}

int modemd_call_dial(struct modemd *m, const char *number)
{
	char cmd[128], resp[512], dial[96];

	if (!m || !number || !*number)
		return -1;
	if (!m->at_ok)
		return -1;
	normalize_dial_number(number, dial, sizeof(dial));
	snprintf(cmd, sizeof(cmd), "ATD%s;", dial);
	if (modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 15000) < 0)
		return -1;
	m->call_state = MODEMD_CALL_DIALING;
	m->call_incoming = 0;
	m->call_started_ms = call_now_ms();
	snprintf(m->call_number, sizeof(m->call_number), "%s", number);
	return 0;
}

int modemd_call_answer(struct modemd *m)
{
	char resp[512];
	int rc = -1;

	if (!m)
		return -1;
	if (!m->at_ok)
		return -1;
	/*
	 * The MT6771 modem often answers the first immediate ATA with a
	 * transient +CME ERROR: 604 (and sometimes the second), then accepts
	 * the retry.  Keep the retries short so the call UI is not blocked for
	 * long if there really is no incoming call.
	 */
	for (int attempt = 1; attempt <= 6; attempt++) {
		resp[0] = 0;
		rc = modemd_at_cmd(&m->at, "ATA", resp, sizeof(resp), 8000);
		if (rc == 0)
			break;
		if (attempt < 6)
			usleep(500000);
	}
	if (rc < 0)
		return -1;
	m->call_state = MODEMD_CALL_ACTIVE;
	m->call_started_ms = call_now_ms();
	return 0;
}

int modemd_call_hangup(struct modemd *m)
{
	char resp[512];
	int rc = 0;

	if (!m)
		return -1;
	if (m->at_ok) {
		rc = modemd_at_cmd(&m->at, "AT+CHUP", resp, sizeof(resp), 10000);
		if (rc < 0)
			rc = modemd_at_cmd(&m->at, "ATH", resp, sizeof(resp), 10000);
	}
	m->call_state = MODEMD_CALL_IDLE;
	m->call_incoming = 0;
	m->call_number[0] = 0;
	return rc < 0 ? -1 : 0;
}

int modemd_call_dtmf(struct modemd *m, char digit)
{
	char cmd[64], resp[512];

	if (!m || !digit)
		return -1;
	if (!m->at_ok)
		return -1;
	snprintf(cmd, sizeof(cmd), "AT+VTS=%c", digit);
	if (modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000) < 0)
		return -1;
	return 0;
}

/* Poll AT+CLCCS (GSM) with AT+CLCC fallback; returns
 * state=dialing|ringing-in|ringing-out|active|held|idle */
int modemd_call_status(struct modemd *m, char *body, size_t len)
{
	char resp[2048];
	const char *line, *end;
	int found = 0, valid = 0, rc;

	if (!m || !body || !len)
		return -1;
	body[0] = 0;
	if (!m->at_ok)
		goto out;
	resp[0] = 0;
	rc = modemd_at_cmd(&m->at, "AT+CLCCS", resp, sizeof(resp), 4000);
	if (rc == 0 || strstr(resp, "+CLCCS:"))
		valid = 1;
	line = resp;
	while (line && *line && !found) {
		end = strchr(line, '\n');
		if (!strncmp(line, "+CLCCS:", 7)) {
			apply_clccs_line(m, line);
			found = 1;
		}
		line = end ? end + 1 : NULL;
	}
	if (!found && rc < 0) {
		resp[0] = 0;
		rc = modemd_at_cmd(&m->at, "AT+CLCC", resp, sizeof(resp), 4000);
		if (rc == 0 || strstr(resp, "+CLCC:"))
			valid = 1;
		line = resp;
		while (line && *line && !found) {
			end = strchr(line, '\n');
			if (!strncmp(line, "+CLCC:", 6)) {
				apply_clcc_line(m, line);
				found = 1;
			}
			line = end ? end + 1 : NULL;
		}
	}
	if (!found && valid) {
		long long now = call_now_ms();
		long long grace = (m->call_state == MODEMD_CALL_RINGING) ?
			15000 : 5000;

		if ((m->call_state == MODEMD_CALL_DIALING ||
		     m->call_state == MODEMD_CALL_ACTIVE ||
		     m->call_state == MODEMD_CALL_RINGING) &&
		    now - m->call_started_ms < grace) {
			/* keep the call until CLCC/network state catches up */
		} else {
			m->call_state = MODEMD_CALL_IDLE;
			m->call_incoming = 0;
			m->call_number[0] = 0;
		}
	}
	/* !valid: AT timeout/error; keep the last known call state */
out:
	if (m->call_state == MODEMD_CALL_IDLE) {
		snprintf(body, len, "state=idle\nnumber=\nincoming=0");
	} else {
		const char *st = "idle";
		if (m->call_state == MODEMD_CALL_ACTIVE)
			st = "active";
		else if (m->call_state == MODEMD_CALL_DIALING)
			st = "dialing";
		else if (m->call_state == MODEMD_CALL_RINGING)
			st = m->call_incoming ? "ringing-in" : "ringing-out";
		snprintf(body, len, "state=%s\nnumber=%s\nincoming=%d",
			 st, m->call_number, m->call_incoming ? 1 : 0);
	}
	return 0;
}
