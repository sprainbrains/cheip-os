#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../modemd.h"

static char g_cmd[128], g_payload[512];
static char g_eof;

int modemd_mms_decode_notification(const char *hex, char *url, size_t url_len,
                                   char *subj, size_t subj_len,
                                   char *from, size_t from_len)
{ (void)hex; (void)subj; (void)subj_len; (void)from; (void)from_len;
  if (url && url_len) url[0] = 0; return -1; }

/* stubs for unresolved at functions in modemd_sms.c */
int modemd_at_open(const char *d, int b) { (void)d; (void)b; return -1; }
void modemd_at_close(struct modemd_at *a) { (void)a; }
int modemd_at_cmd(struct modemd_at *a, const char *c, char *r, size_t l, int t)
{ (void)a; (void)c; (void)r; (void)l; (void)t; return 0; }
int modemd_at_cmd_prompt(struct modemd_at *a, const char *c, const char *p, size_t pl, char e, char *r, size_t l, int t)
{
	(void)a; (void)r; (void)l; (void)t;
	snprintf(g_cmd, sizeof(g_cmd), "%s", c);
	if (pl >= sizeof(g_payload)) pl = sizeof(g_payload) - 1;
	memcpy(g_payload, p, pl);
	g_payload[pl] = 0;
	g_eof = e;
	return 0;
}
int modemd_at_expect(struct modemd_at *a, const char *p, char *o, size_t l)
{ (void)a; (void)p; (void)o; (void)l; return -1; }

int main(void)
{
	char pdu[1024];
	struct modemd_sms sms;
	struct modemd_sms *items = NULL;
	size_t n = 0;
	const char *ucs2_deliver =
		"00000B919700214365F70008622142214365000C041F04400438043204350442";
	const char *gsm7_deliver =
		"00000281210000621042214365000141";
	const char *cmgl =
		"AT+CMGL=4\r\r\n+CMGL: 7,0,,25\r\n"
		"00000B919700214365F70008622142214365000C041F04400438043204350442\r\n"
		"OK\r\n";

	assert(modemd_sms_encode_submit("1234", "Hello", pdu, sizeof(pdu)) == 0);
	assert(!strncmp(pdu, "0001000481", 10));
	assert(strstr(pdu, "0000") != NULL);

	assert(modemd_sms_encode_submit("+79001234567", "Привет", pdu, sizeof(pdu)) == 0);
	assert(!strncmp(pdu, "0001000B91", 10));
	assert(strstr(pdu, "08") != NULL);
	/* odd digit count: the unused high nibble of the last address byte is F */
	assert(!strncmp(pdu, "0001000B919700214365F7", 22));

	/* PDU mode command sends the complete PDU (SMSC prefix included) and
	 * only the numeric CMGS length excludes the SMSC byte. */
	assert(modemd_sms_encode_submit("+79214260189", "test", pdu, sizeof(pdu)) == 0);
	assert(!strcmp(pdu, "0001000B919712240681F9000004F4F29C0E"));
	{
		struct modemd_at at = { .fd = 0 };

		assert(modemd_sms_send(&at, "+79214260189", "test") == 0);
		assert(!strcmp(g_cmd, "AT+CMGS=17"));
		assert(!strcmp(g_payload, "0001000B919712240681F9000004F4F29C0E"));
		assert(g_eof == 0x1a);
	}

	memset(&sms, 0, sizeof(sms));
	assert(modemd_sms_decode_deliver(ucs2_deliver, &sms) == 0);
	assert(!strcmp(sms.number, "+79001234567"));
	assert(sms.text && !strcmp(sms.text, "Привет"));
	assert(strstr(sms.ts, "26-12-24 12:34:56") != NULL);
	free(sms.text);

	memset(&sms, 0, sizeof(sms));
	assert(modemd_sms_decode_deliver(gsm7_deliver, &sms) == 0);
	assert(!strcmp(sms.number, "12"));
	assert(sms.text && !strcmp(sms.text, "A"));
	free(sms.text);

	assert(modemd_sms_parse_list_response(cmgl, &items, &n) == 0);
	assert(n == 1);
	assert(!strcmp(items[0].id, "7"));
	assert(!strcmp(items[0].number, "+79001234567"));
	assert(!strcmp(items[0].text, "Привет"));
	modemd_sms_free(items, n);
	puts("test_sms_pdu: OK");
	return 0;
}
