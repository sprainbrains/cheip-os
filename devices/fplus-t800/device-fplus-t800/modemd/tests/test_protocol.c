#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../modemd.h"

static char g_num[64], g_text[256];

int modemd_at_open(const char *dev, int baud) { (void)dev; (void)baud; return -1; }
void modemd_at_close(struct modemd_at *at) { (void)at; }
int modemd_at_cmd(struct modemd_at *at, const char *cmd, char *resp, size_t len, int timeout_ms)
{ (void)at; (void)cmd; (void)timeout_ms; if (resp && len) resp[0] = 0; return -1; }
int modemd_at_cmd_prompt(struct modemd_at *at, const char *cmd, const char *payload, size_t payload_len, char eof, char *resp, size_t len, int timeout_ms)
{ (void)at; (void)cmd; (void)payload; (void)payload_len; (void)eof; (void)resp; (void)len; (void)timeout_ms; return -1; }
int modemd_at_expect(struct modemd_at *at, const char *prefix, char *out, size_t len)
{ (void)at; (void)prefix; (void)out; (void)len; return -1; }
int modemd_parse_cpin(const char *r, char *s, size_t l) { (void)r; snprintf(s, l, "ready"); return 0; }
int modemd_parse_reg(const char *r, char *s, size_t l) { (void)r; snprintf(s, l, "registered"); return 0; }
int modemd_parse_cops(const char *r, char *o, size_t ol, char *ra, size_t rl) { (void)r; snprintf(o, ol, "op"); snprintf(ra, rl, "lte"); return 0; }
int modemd_parse_csq(const char *r) { (void)r; return 20; }
int modemd_parse_cme(const char *r) { (void)r; return -1; }
int modemd_sim_status(struct modemd *m, char *body, size_t len) { snprintf(body, len, "sim=%s", m->sim_state); return 0; }
int modemd_sim_unlock(struct modemd *m, const char *pin, char *body, size_t len) { (void)m; (void)pin; snprintf(body, len, "sim=ready"); return 0; }
int modemd_sim_unlock_puk(struct modemd *m, const char *puk, const char *pin, char *body, size_t len) { (void)m; (void)puk; (void)pin; snprintf(body, len, "sim=ready"); return 0; }
int modemd_network_query(struct modemd *m, char *body, size_t len) { (void)m; snprintf(body, len, "state=registered\n"); return 0; }
int modemd_network_set_mode(struct modemd *m, const char *mode) { (void)m; (void)mode; return 0; }
int modemd_network_apply_mode(struct modemd *m, const char *mode) { (void)m; (void)mode; return 0; }
int modemd_network_registered(struct modemd *m) { (void)m; return 1; }
int modemd_mms_send_to_mmsc(const char *to, const char *text,
                            const unsigned char *att, size_t alen,
                            const char *mmsc, const char *proxy,
                            const char *subj) { (void)to; (void)text; (void)att; (void)alen; (void)mmsc; (void)proxy; (void)subj; return 0; }
int modemd_mms_data_up(struct modemd *m, const char *apn, const char *u, const char *p,
                       const char *proxy, char *ip, size_t ipl)
{ (void)m; (void)apn; (void)u; (void)p; (void)proxy; if (ip && ipl) snprintf(ip, ipl, "10.0.0.2"); return 0; }
int modemd_mms_get_config(struct modemd *m, char *apn, size_t al, char *u, size_t ul,
                          char *p, size_t pl, char *mmsc, size_t ml, char *proxy, size_t xl)
{ (void)m; (void)u; (void)ul; (void)p; (void)pl; (void)mmsc; (void)ml; (void)proxy; (void)xl;
  if (apn && al) apn[0] = 0; return -1; }
int modemd_mms_retrieve(const char *url, const char *proxy, unsigned char *out, size_t *len)
{ (void)url; (void)proxy; (void)out; (void)len; return -1; }
int modemd_mms_decode_retrieve_pdu(const unsigned char *pdu, size_t pdu_len,
                                   char *text_out, size_t text_len,
                                   unsigned char *att_out, size_t *att_len,
                                   char *att_mime, size_t mime_len)
{ (void)pdu; (void)pdu_len; (void)att_out; (void)att_mime; (void)mime_len;
  if (text_out && text_len) text_out[0] = 0; if (att_len) *att_len = 0; return 0; }
int modemd_call_status(struct modemd *m, char *body, size_t len) { (void)m; snprintf(body, len, "state=idle\nnumber=\nincoming=0"); return 0; }
int modemd_call_init(struct modemd *m) { (void)m; return 0; }
int modemd_saved_apn(char *out, size_t len) { if (out && len) out[0] = 0; return -1; }
int modemd_internet_apn(struct modemd *m, char *out, size_t len) { (void)m; if (out && len) out[0] = 0; return -1; }
int modemd_save_apn(const char *apn) { (void)apn; return 0; }
int modemd_sms_send(struct modemd_at *at, const char *number, const char *text)
{ (void)at; snprintf(g_num, sizeof(g_num), "%s", number); snprintf(g_text, sizeof(g_text), "%s", text); return 0; }
int modemd_sms_arm(struct modemd_at *at) { (void)at; return 0; }
int modemd_sms_list(struct modemd_at *at, struct modemd_sms **out, size_t *n) { (void)at; *out = NULL; *n = 0; return 0; }
int modemd_sms_delete(struct modemd_at *at, const char *id) { (void)at; (void)id; return 0; }
void modemd_sms_free(struct modemd_sms *items, size_t n) { (void)items; (void)n; }
int modemd_call_dial(struct modemd *m, const char *number) { (void)m; (void)number; return 0; }
int modemd_call_answer(struct modemd *m) { (void)m; return 0; }
int modemd_call_hangup(struct modemd *m) { (void)m; return 0; }
int modemd_call_dtmf(struct modemd *m, char digit) { (void)m; (void)digit; return 0; }
int modemd_data_up(struct modemd *m, const char *apn, const char *u, const char *p) { (void)m; (void)apn; (void)u; (void)p; return 0; }
int modemd_data_down(struct modemd *m) { (void)m; return 0; }
int modemd_data_status(struct modemd *m, char *out, size_t len) { (void)m; snprintf(out, len, "status=up\n"); return 0; }

int main(void)
{
	struct modemd m;
	char out[4096];
	int sv[2];
	char rbuf[256];

	modemd_init(&m);
	snprintf(m.md_state, sizeof(m.md_state), "ready");
	snprintf(m.sim_state, sizeof(m.sim_state), "ready");
	snprintf(m.net_state, sizeof(m.net_state), "registered");
	snprintf(m.data_state, sizeof(m.data_state), "down");

	assert(modemd_handle_line(&m, "status\n", out, sizeof(out)) > 0);
	assert(!strncmp(out, "ok\n", 3));
	assert(strstr(out, "sim=ready\n"));
	assert(strstr(out, "network=registered\n"));
	assert(strstr(out, "data=down\n"));
	assert(strstr(out, "modem=ready\n"));

	assert(modemd_handle_line(&m, "sms send +79001234567 hello world\n", out, sizeof(out)) > 0);
	assert(!strncmp(out, "ok\n", 3));
	assert(!strcmp(g_num, "+79001234567"));
	assert(!strcmp(g_text, "hello world"));

	assert(modemd_handle_line(&m, "bogus\n", out, sizeof(out)) > 0);
	assert(!strncmp(out, "err 2 unknown command\n", 22));

	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	assert(modemd_send_response(sv[0], 1, NULL, "sim=ready") == 0);
	{
		ssize_t n = read(sv[1], rbuf, sizeof(rbuf) - 1);
		assert(n > 0);
		rbuf[n] = 0;
		assert(!strcmp(rbuf, "ok\nsim=ready\n\n"));
	}
	close(sv[0]); close(sv[1]);
	puts("test_protocol: OK");
	return 0;
}
