#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../modemd.h"

int modemd_data_down(struct modemd *m) { (void)m; return 0; }
int modemd_sms_arm(struct modemd_at *at) { (void)at; return 0; }
int modemd_call_handle_event(struct modemd *m, const char *event) { (void)m; (void)event; return 0; }
int modemd_call_init(struct modemd *m) { (void)m; return 0; }
int modemd_saved_apn(char *out, size_t len) { if (out && len) out[0] = 0; return -1; }
int modemd_internet_apn(struct modemd *m, char *out, size_t len) { (void)m; if (out && len) out[0] = 0; return -1; }

int main(void)
{
	char s[64], op[64], rat[32];

	assert(modemd_parse_cpin("AT+CPIN?\r\r\n+CPIN: READY\r\n\r\nOK\r\n", s, sizeof(s)) == 0);
	assert(!strcmp(s, "ready"));
	modemd_parse_cpin("+CPIN: SIM PIN\r\nOK\r\n", s, sizeof(s));
	assert(!strcmp(s, "pin_required"));
	modemd_parse_cpin("+CPIN: SIM PUK\r\nOK\r\n", s, sizeof(s));
	assert(!strcmp(s, "puk_required"));
	modemd_parse_cpin("+CME ERROR: 10\r\n", s, sizeof(s));
	assert(!strcmp(s, "absent"));

	modemd_parse_reg("+CREG: 0,1\r\nOK\r\n", s, sizeof(s));
	assert(!strcmp(s, "registered"));
	modemd_parse_reg("+CEREG: 0,2\r\nOK\r\n", s, sizeof(s));
	assert(!strcmp(s, "searching"));

	assert(modemd_parse_cops("+COPS: 0,2,\"25002\",2\r\nOK\r\n", op, sizeof(op), rat, sizeof(rat)) == 0);
	assert(!strcmp(op, "25002"));
	assert(!strcmp(rat, "3g"));
	assert(modemd_parse_csq("+CSQ: 18,99\r\n") == 18);
	puts("test_at_parser: OK");
	return 0;
}
