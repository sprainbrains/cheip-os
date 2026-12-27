#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../modemd.h"

static char last_at_cmd[128];

int modemd_at_cmd(struct modemd_at *a, const char *c, char *r, size_t l, int t)
{ (void)a; if (c) snprintf(last_at_cmd, sizeof(last_at_cmd), "%s", c); if (r && l) r[0] = 0; (void)t; return 0; }
int modemd_at_open(const char *d, int b) { (void)d; (void)b; return -1; }
void modemd_at_close(struct modemd_at *a) { (void)a; }
int modemd_at_cmd_prompt(struct modemd_at *a, const char *c, const char *p, size_t pl, char e, char *r, size_t l, int t)
{ (void)a; (void)c; (void)p; (void)pl; (void)e; (void)r; (void)l; (void)t; return -1; }
int modemd_at_expect(struct modemd_at *a, const char *p, char *o, size_t l)
{ (void)a; (void)p; (void)o; (void)l; return -1; }

int main(void)
{
	struct modemd m;
	memset(&m, 0, sizeof(m));
	m.at_ok = 1;
	m.call_state = MODEMD_CALL_IDLE;
	modemd_call_handle_event(&m, "\r\nRING\r\n");
	assert(m.call_state == MODEMD_CALL_RINGING);
	modemd_call_handle_event(&m, "\r\n+EAIC: 1,\"79214260189\",145,0,9,,,0\r\n");
	assert(m.eaic_pending == 1);
	assert(m.eaic_f0 == 1 && m.eaic_f4 == 9);
	assert(m.call_state == MODEMD_CALL_RINGING);
	assert(strcmp(m.call_number, "79214260189") == 0);
	modemd_call_handle_event(&m, "\r\n+CLCCS: 1,1,,,,1,5,0,2,145,\"79214260189\",,,0,0\r\n");
	assert(m.call_state == MODEMD_CALL_RINGING);
	modemd_call_handle_event(&m, "\r\n+CLCCS: 1,1,,,,1,6,0,2,145,\"79214260189\",,,1,0\r\n");
	assert(m.call_state == MODEMD_CALL_ACTIVE);
	modemd_call_handle_event(&m, "\r\n+CLCC: 1,1,0,0,0,\"123\",129\r\n");
	assert(m.call_state == MODEMD_CALL_ACTIVE);
	modemd_call_handle_event(&m, "\r\nNO CARRIER\r\n");
	assert(m.call_state == MODEMD_CALL_IDLE);
	assert(modemd_call_dial(&m, "12345") == 0);
	assert(strcmp(last_at_cmd, "ATD12345;") == 0);
	assert(m.call_state == MODEMD_CALL_DIALING);
	assert(modemd_call_hangup(&m) == 0);
	assert(modemd_call_dial(&m, "79214260189") == 0);
	assert(strcmp(last_at_cmd, "ATD+79214260189;") == 0);
	assert(modemd_call_hangup(&m) == 0);
	assert(modemd_call_dial(&m, "89214260189") == 0);
	assert(strcmp(last_at_cmd, "ATD+79214260189;") == 0);
	assert(modemd_call_hangup(&m) == 0);
	assert(modemd_call_dial(&m, "0079214260189") == 0);
	assert(strcmp(last_at_cmd, "ATD+79214260189;") == 0);
	assert(modemd_call_hangup(&m) == 0);
	assert(m.call_state == MODEMD_CALL_IDLE);
	assert(modemd_call_hangup(&m) == 0);
	assert(m.call_state == MODEMD_CALL_IDLE);
	puts("test_call_state: OK");
	return 0;
}
