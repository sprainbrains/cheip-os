// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

#include "modemd.h"

static long long call_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int modemd_call_dial(struct modemd *m, const char *number)
{
	char cmd[128], resp[512];

	if (!m || !number || !*number)
		return -1;
	if (!m->at_ok)
		return -1;
	snprintf(cmd, sizeof(cmd), "ATD%s;", number);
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

	if (!m)
		return -1;
	if (!m->at_ok)
		return -1;
	if (modemd_at_cmd(&m->at, "ATA", resp, sizeof(resp), 15000) < 0)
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

int modemd_call_handle_event(struct modemd *m, const char *event)
{
	if (!m || !event)
		return -1;
	if (strstr(event, "+CLCC:")) {
		/* +CLCC: <id>,<dir>,<stat>,... */
		const char *p = strchr(event, ':');
		int id = 0, dir = 0, stat = -1;

		if (p && sscanf(p + 1, "%d,%d,%d", &id, &dir, &stat) >= 3) {
			(void)id;
			if (stat == 0)
				m->call_state = MODEMD_CALL_ACTIVE;
			else if (stat == 1)
				m->call_state = MODEMD_CALL_ACTIVE;
			else if (stat == 2 || stat == 3)
				m->call_state = MODEMD_CALL_DIALING;
			else if (stat == 4 || stat == 5) {
				m->call_state = MODEMD_CALL_RINGING;
				m->call_incoming = dir ? 1 : 0;
			}
		}
		return 0;
	}
	if (strstr(event, "RING") || strstr(event, "CRING")) {
		if (m->call_state == MODEMD_CALL_IDLE) {
			m->call_state = MODEMD_CALL_RINGING;
			m->call_incoming = 1;
			m->call_started_ms = call_now_ms();
		}
		return 0;
	}
	if (strstr(event, "NO CARRIER") || strstr(event, "BUSY") ||
	    strstr(event, "NO ANSWER") || strstr(event, "NO DIALTONE") ||
	    strstr(event, "HANGUP")) {
		m->call_state = MODEMD_CALL_IDLE;
		m->call_incoming = 0;
		return 0;
	}
	return 0;
}

/* Poll AT+CLCC; returns state=dialing|ringing-in|ringing-out|active|held|idle */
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
	rc = modemd_at_cmd(&m->at, "AT+CLCC", resp, sizeof(resp), 4000);
	if (rc == 0 || strstr(resp, "+CLCC:"))
		valid = 1;
	line = resp;
	while (line && *line && !found) {
		end = strchr(line, '\n');
		if (!strncmp(line, "+CLCC:", 6)) {
			int id = 0, dir = 0, stat = -1, mode = 0, mpty = 0;
			char num[64] = { };

			if (sscanf(line + 6, "%d,%d,%d,%d,%d", &id, &dir, &stat,
				   &mode, &mpty) >= 3) {
				const char *q = strchr(line + 6, '"');
				if (q) {
					const char *qe = strchr(q + 1, '"');
					size_t n = qe ? (size_t)(qe - q - 1) : 0;
					if (n >= sizeof(num))
						n = sizeof(num) - 1;
					memcpy(num, q + 1, n);
					num[n] = 0;
				}
				m->call_incoming = dir ? 1 : 0;
				if (num[0])
					snprintf(m->call_number, sizeof(m->call_number),
						 "%s", num);
				switch (stat) {
				case 0:
				case 1:
					m->call_state = MODEMD_CALL_ACTIVE;
					break;
				case 2:
				case 3:
					m->call_state = MODEMD_CALL_DIALING;
					break;
				case 4:
				case 5:
					m->call_state = MODEMD_CALL_RINGING;
					break;
				default:
					break;
				}
				m->call_started_ms = call_now_ms();
				found = 1;
			}
		}
		line = end ? end + 1 : NULL;
	}
	if (!found && valid) {
		long long now = call_now_ms();
		if ((m->call_state == MODEMD_CALL_DIALING ||
		     m->call_state == MODEMD_CALL_ACTIVE ||
		     m->call_state == MODEMD_CALL_RINGING) &&
		    now - m->call_started_ms < 5000) {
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
