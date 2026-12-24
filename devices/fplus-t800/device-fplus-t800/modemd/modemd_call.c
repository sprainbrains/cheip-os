// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "modemd.h"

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
	return 0;
}

int modemd_call_hangup(struct modemd *m)
{
	char resp[512];
	int rc = 0;

	if (!m)
		return -1;
	if (m->at_ok)
		rc = modemd_at_cmd(&m->at, "ATH", resp, sizeof(resp), 10000);
	m->call_state = MODEMD_CALL_IDLE;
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
			(void)id; (void)dir;
			if (stat == 0)
				m->call_state = MODEMD_CALL_ACTIVE;
			else if (stat == 2)
				m->call_state = MODEMD_CALL_DIALING;
			else if (stat == 3 || stat == 4 || stat == 5)
				m->call_state = MODEMD_CALL_RINGING;
		}
		return 0;
	}
	if (strstr(event, "RING") || strstr(event, "CRING")) {
		if (m->call_state == MODEMD_CALL_IDLE)
			m->call_state = MODEMD_CALL_RINGING;
		return 0;
	}
	if (strstr(event, "NO CARRIER") || strstr(event, "BUSY") ||
	    strstr(event, "NO ANSWER") || strstr(event, "NO DIALTONE") ||
	    strstr(event, "HANGUP")) {
		m->call_state = MODEMD_CALL_IDLE;
		return 0;
	}
	return 0;
}
