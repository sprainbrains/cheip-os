#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../modemd.h"

int modemd_at_cmd(struct modemd_at *a, const char *c, char *r, size_t l, int t)
{ (void)a; (void)c; if (r && l) r[0] = 0; (void)t; return 0; }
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
	modemd_call_handle_event(&m, "RING");
	assert(m.call_state == MODEMD_CALL_RINGING);
	modemd_call_handle_event(&m, "+CLCC: 1,1,0,0,0,\"123\",129");
	assert(m.call_state == MODEMD_CALL_ACTIVE);
	modemd_call_handle_event(&m, "NO CARRIER");
	assert(m.call_state == MODEMD_CALL_IDLE);
	assert(modemd_call_dial(&m, "12345") == 0);
	assert(m.call_state == MODEMD_CALL_DIALING);
	assert(modemd_call_hangup(&m) == 0);
	assert(m.call_state == MODEMD_CALL_IDLE);
	assert(modemd_call_hangup(&m) == 0);
	assert(m.call_state == MODEMD_CALL_IDLE);
	puts("test_call_state: OK");
	return 0;
}
