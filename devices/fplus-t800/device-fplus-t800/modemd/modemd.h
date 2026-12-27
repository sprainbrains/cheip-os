/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef FPLUS_T800_MODEMD_H
#define FPLUS_T800_MODEMD_H

#include <stddef.h>
#include <stdint.h>

#define MODEMD_SOCKET_DEFAULT "/run/fplus-t800-modem.sock"
#define MODEMD_AT_DEV_DEFAULT "/dev/ttyC0"
#define MODEMD_LINE_MAX 4096

struct modemd;

struct modemd_at {
	int fd;
	struct modemd *owner;
	unsigned char buf[8192];
	size_t len;
};

enum modemd_call_state {
	MODEMD_CALL_IDLE = 0,
	MODEMD_CALL_DIALING,
	MODEMD_CALL_RINGING,
	MODEMD_CALL_ACTIVE,
};

struct modemd_sms {
	char id[32];
	char number[42];
	char ts[32];
	char *text;
	int is_mms;
	char mms_url[512];
	char mms_from[64];
	char mms_subject[256];
};

struct modemd {
	int listen_fd;
	int at_ok;
	struct modemd_at at;
	char md_state[32];
	char sim_state[32];
	char net_state[32];
	char operator_name[64];
	char rat[32];
	int signal;
	char data_state[32];
	char data_apn[64];
	char data_iface[32];
	int data_ifid;
	char net_mode[16];
	enum modemd_call_state call_state;
	int call_incoming;
	long long call_started_ms;
	char call_number[64];
	int eaic_pending;
	int eaic_f0;
	int eaic_f4;
	char urc_line[512];
	size_t urc_len;
	struct modemd_sms *sms;
	size_t sms_count;
};

int modemd_at_open(const char *dev, int baud);
void modemd_at_close(struct modemd_at *at);
int modemd_at_cmd(struct modemd_at *at, const char *cmd, char *resp,
		  size_t len, int timeout_ms);
int modemd_at_cmd_prompt(struct modemd_at *at, const char *cmd,
			 const char *payload, size_t payload_len,
			 char eof, char *resp, size_t len, int timeout_ms);
int modemd_at_expect(struct modemd_at *at, const char *prefix, char *out,
		     size_t len);
int modemd_parse_cpin(const char *resp, char *state, size_t len);
int modemd_parse_reg(const char *resp, char *state, size_t len);
int modemd_parse_cops(const char *resp, char *op, size_t oplen,
		      char *rat, size_t ratlen);
int modemd_parse_csq(const char *resp);
int modemd_parse_cme(const char *resp);
int modemd_sim_status(struct modemd *m, char *body, size_t body_len);
int modemd_sim_unlock(struct modemd *m, const char *pin, char *body,
		      size_t body_len);
int modemd_sim_unlock_puk(struct modemd *m, const char *puk, const char *pin,
			  char *body, size_t body_len);
int modemd_network_query(struct modemd *m, char *body, size_t body_len);
int modemd_network_set_mode(struct modemd *m, const char *mode);
int modemd_network_registered(struct modemd *m);

/* Apply an AT+ERAT preference without restarting the radio (used by init
 * before AT+CFUN=1 so the first registration already uses the saved mode). */
int modemd_network_apply_mode(struct modemd *m, const char *mode);

int modemd_sms_send(struct modemd_at *at, const char *number, const char *text);
int modemd_sms_arm(struct modemd_at *at);
int modemd_sms_list(struct modemd_at *at, struct modemd_sms **out, size_t *n);

/* MMS PDU codec */
int modemd_mms_encode_submit(const char *to, const char *text,
                             const unsigned char *attachment, size_t att_len,
                             const char *mmsc,
                             const char *mmssubject,
                             char *out_pdu, size_t out_len);
int modemd_mms_decode_notification(const char *pdu_hex,
                                   char *location_url, size_t url_len,
                                   char *subject, size_t subj_len,
                                   char *from, size_t from_len);
int mms_hexval_public(int c); /* shared hex decoder */
int modemd_mms_decode_retrieve_pdu(const unsigned char *pdu, size_t pdu_len,
                                   char *text_out, size_t text_len,
                                   unsigned char *att_out, size_t *att_len,
                                   char *att_mime, size_t mime_len);

/* MMS HTTP transport */
int modemd_mms_send_to_mmsc(const char *to, const char *text,
                            const unsigned char *attachment, size_t att_len,
                            const char *mmsc_url,
                            const char *proxy_addr,
                            const char *subject);
int modemd_mms_retrieve(const char *url, const char *proxy_addr,
                        unsigned char *out, size_t *out_len);
int modemd_sms_delete(struct modemd_at *at, const char *id);
void modemd_sms_free(struct modemd_sms *items, size_t n);
int modemd_sms_encode_submit(const char *number, const char *text,
			     char *out, size_t out_len);
int modemd_sms_decode_deliver(const char *pdu_hex, struct modemd_sms *out);
int modemd_sms_parse_list_response(const char *resp, struct modemd_sms **out,
				   size_t *n);

int modemd_call_init(struct modemd *m);
int modemd_call_dial(struct modemd *m, const char *number);
int modemd_call_answer(struct modemd *m);
int modemd_call_hangup(struct modemd *m);
int modemd_call_dtmf(struct modemd *m, char digit);
int modemd_call_handle_event(struct modemd *m, const char *event);
int modemd_call_status(struct modemd *m, char *body, size_t body_len);

int modemd_saved_apn(char *out, size_t len);
int modemd_internet_apn(struct modemd *m, char *out, size_t len);
int modemd_save_apn(const char *apn);

int modemd_data_up(struct modemd *m, const char *apn, const char *user, const char *pass);
/* Bring up the dedicated MMS PDP (CID2 -> ccmni1) and route the MMS proxy
 * through it; returns the assigned IPv4 address in ip. */
int modemd_mms_data_up(struct modemd *m, const char *apn, const char *user,
		       const char *pass, const char *proxy, char *ip,
		       size_t ip_len);
int modemd_mms_get_config(struct modemd *m, char *apn, size_t apn_len,
			  char *user, size_t user_len, char *pass, size_t pass_len,
			  char *mmsc, size_t mmsc_len, char *proxy,
			  size_t proxy_len);
int modemd_data_down(struct modemd *m);
int modemd_data_status(struct modemd *m, char *out, size_t out_len);
int modemd_data_plan(const char *apn, char *out, size_t out_len);
int modemd_ril_request(struct modemd *m, uint32_t request,
		       const void *payload, size_t payload_len,
		       void *reply, size_t *reply_len);

int modemd_handle_line(struct modemd *m, const char *line, char *out,
		       size_t out_len);
int modemd_send_response(int fd, int ok, const char *err, const char *body);
int modemd_format_response(int ok, const char *err, const char *body,
			   char *out, size_t out_len);
int modemd_server_run(struct modemd *m, const char *sock_path);
void modemd_init(struct modemd *m);

#endif
