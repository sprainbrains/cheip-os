// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pwd.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "modemd.h"

static int send_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

int modemd_format_response(int ok, const char *err, const char *body,
			   char *out, size_t out_len)
{
	int pos = 0;

	if (!out || !out_len)
		return -1;
	if (ok)
		pos += snprintf(out + pos, out_len - (size_t)pos, "ok\n");
	else
		pos += snprintf(out + pos, out_len - (size_t)pos, "err %s\n",
				(err && *err) ? err : "1 error");
	if (body && *body) {
		int n = snprintf(out + pos, out_len - (size_t)pos, "%s", body);

		if (n > 0)
			pos += n;
		if (pos > 0 && pos < (int)out_len &&
		    out[pos - 1] != '\n' && pos + 1 < (int)out_len) {
			out[pos++] = '\n';
			out[pos] = 0;
		}
	}
	if (pos + 1 < (int)out_len) {
		out[pos++] = '\n';
		out[pos] = 0;
	}
	return pos;
}

int modemd_send_response(int fd, int ok, const char *err, const char *body)
{
	char buf[MODEMD_LINE_MAX];
	int n = modemd_format_response(ok, err, body, buf, sizeof(buf));

	if (n < 0)
		return -1;
	return send_all(fd, buf, (size_t)n);
}

static char *next_tok(char **pp)
{
	char *p = *pp, *start;

	while (*p == ' ' || *p == '\t')
		p++;
	if (!*p) {
		*pp = p;
		return NULL;
	}
	start = p;
	while (*p && *p != ' ' && *p != '\t')
		p++;
	if (*p) {
		*p = 0;
		p++;
	}
	*pp = p;
	return start;
}

static char *rest_line(char **pp)
{
	char *p = *pp;

	while (*p == ' ' || *p == '\t')
		p++;
	return p;
}

static void read_md_state(char *out, size_t len)
{
	FILE *f = fopen("/sys/kernel/ccci/boot", "r");
	char line[128] = { };

	if (f) {
		if (fgets(line, sizeof(line), f) && strstr(line, "md1:4"))
			snprintf(out, len, "ready");
		else
			snprintf(out, len, "offline");
		fclose(f);
	} else {
		snprintf(out, len, "offline");
	}
}

void modemd_init(struct modemd *m)
{
	memset(m, 0, sizeof(*m));
	m->listen_fd = -1;
	m->at.fd = -1;
	m->at.owner = m;
	m->signal = -1;
	read_md_state(m->md_state, sizeof(m->md_state));
	snprintf(m->sim_state, sizeof(m->sim_state), "unknown");
	snprintf(m->net_state, sizeof(m->net_state), "unknown");
	m->operator_name[0] = 0;
	snprintf(m->rat, sizeof(m->rat), "unknown");
	snprintf(m->data_state, sizeof(m->data_state), "down");
	m->data_apn[0] = 0;
	snprintf(m->data_iface, sizeof(m->data_iface), "ccmni0");
	snprintf(m->net_mode, sizeof(m->net_mode), "auto");
	m->call_state = MODEMD_CALL_IDLE;
	m->call_incoming = 0;
	m->call_number[0] = 0;
	{
		int fd = modemd_at_open(MODEMD_AT_DEV_DEFAULT, 115200);

		if (fd >= 0) {
			char resp[1024];
			FILE *nf;
			char saved[16] = { };
			char pre_apn[64] = { };
			int have_pre_apn = 0;

			m->at.fd = fd;
			m->at_ok = 1;
			/* SIM/radio init sequence used by the stock RIL.
			 * ESIMS=1 enables the SIM interface before CFUN=1 and
			 * CMEE=1 keeps the error codes readable. */
			modemd_at_cmd(&m->at, "AT+ESIMS=1", resp, sizeof(resp),
				      3000);
			modemd_at_cmd(&m->at, "AT+CMEE=1", resp, sizeof(resp),
				      3000);
			/* Data allow must be set before CFUN=1 on stock MD1. */
			modemd_at_cmd(&m->at, "AT+EDALLOW=1", resp, sizeof(resp),
				      3000);
			/* LTE attach setup: always-attach plus the stock MTK
			 * IMS/interface configuration.  EIAAPN supplies the
			 * initial attach APN when it is already known. */
			modemd_at_cmd(&m->at, "AT+EGTYPE=1", resp,
				      sizeof(resp), 3000);
			modemd_at_cmd(&m->at, "AT+EIFCONFIG=3", resp,
				      sizeof(resp), 3000);
			modemd_at_cmd(&m->at, "AT+EIAREG=1", resp,
				      sizeof(resp), 3000);
			if (modemd_saved_apn(pre_apn, sizeof(pre_apn)) == 0 &&
			    pre_apn[0]) {
				char cmd[128];

				have_pre_apn = 1;
				snprintf(cmd, sizeof(cmd),
					 "AT+EIAAPN=\"%s\",0", pre_apn);
				modemd_at_cmd(&m->at, cmd, resp, sizeof(resp),
					      5000);
			}
			/* Apply the saved RAT preference before bringing the
			 * radio up so the initial registration uses it. */
			nf = fopen("/var/lib/fplus-t800-modem/netmode", "r");
			if (nf) {
				if (fgets(saved, sizeof(saved), nf)) {
					char *nl = strpbrk(saved, "\r\n");
					if (nl) *nl = 0;
				}
				fclose(nf);
			}
			if (!saved[0])
				snprintf(saved, sizeof(saved), "auto");
			modemd_network_apply_mode(m, saved);
			/* Bring radio to full functionality for standalone use.
			 * Retry so a startup timeout does not leave the radio off. */
			{
				int tries;

				for (tries = 0; tries < 3; tries++) {
					if (modemd_at_cmd(&m->at, "AT+CFUN=1",
							  resp, sizeof(resp),
							  30000) == 0)
						break;
					usleep(1000000);
					modemd_at_cmd(&m->at, "AT+EDALLOW=1",
						      resp, sizeof(resp), 3000);
				}
			}
			/* With the SIM up we can resolve the initial attach
			 * APN from prefs/provider DB.  Apply it before the
			 * radio starts its LTE attach, and cycle only once on
			 * first boot when no saved APN existed. */
			{
				char apn_after[64] = { };

				if (modemd_internet_apn(m, apn_after,
							sizeof(apn_after)) == 0 &&
				    apn_after[0]) {
					char cmd[160];

					snprintf(cmd, sizeof(cmd),
						 "AT+EIAAPN=\"%s\",0", apn_after);
					modemd_at_cmd(&m->at, cmd, resp,
						      sizeof(resp), 5000);
					modemd_save_apn(apn_after);
					if (!have_pre_apn) {
						int tries2;

						modemd_at_cmd(&m->at, "AT+CFUN=0",
							      resp, sizeof(resp), 15000);
						usleep(300000);
						for (tries2 = 0; tries2 < 3; tries2++) {
							modemd_at_cmd(&m->at, "AT+EDALLOW=1",
								      resp, sizeof(resp), 3000);
							if (modemd_at_cmd(&m->at, "AT+CFUN=1",
									  resp, sizeof(resp), 30000) == 0)
								break;
							usleep(1000000);
						}
					}
				}
			}
			modemd_at_cmd(&m->at, "AT+EGTYPE=1", resp, sizeof(resp), 3000);
			modemd_at_cmd(&m->at, "AT+EIFCONFIG=3", resp, sizeof(resp), 3000);
			modemd_at_cmd(&m->at, "AT+EIAREG=1", resp, sizeof(resp), 3000);
			modemd_at_cmd(&m->at, "AT+EDALLOW=1", resp, sizeof(resp), 3000);
			modemd_sms_arm(&m->at);
			modemd_call_init(m);
		}
	}
}

/* Refresh only when sysfs is there: keeps test runs (no CCCI in /sys) intact */
static void refresh_md_state(char *out, size_t len)
{
	FILE *f = fopen("/sys/kernel/ccci/boot", "r");
	char line[128] = { };

	if (!f)
		return;
	if (fgets(line, sizeof(line), f)) {
		if (strstr(line, "md1:4"))
			snprintf(out, len, "ready");
		else
			snprintf(out, len, "offline");
	}
	fclose(f);
}

static void build_status(struct modemd *m, char *body, size_t len)
{
	refresh_md_state(m->md_state, sizeof(m->md_state));
	snprintf(body, len,
		 "modem=%s\nsim=%s\nnetwork=%s\nstate=%s\ndata=%s\nmode=%s\n",
		 m->md_state[0] ? m->md_state : "unknown",
		 m->sim_state[0] ? m->sim_state : "unknown",
		 m->net_state[0] ? m->net_state : "unknown",
		 m->md_state[0] ? m->md_state : "unknown",
		 m->data_state[0] ? m->data_state : "down",
		 m->net_mode[0] ? m->net_mode : "auto");
}

static void srv_log(const char *fmt, ...)
{
	FILE *f = fopen("/var/log/fplus-t800-modem.log", "a");
	va_list ap;

	if (!f)
		return;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fclose(f);
}

static void save_mms_attachment(const char *id, const char *mime,
				const unsigned char *data, size_t len,
				char *out_path, size_t out_len)
{
	const char *dir = "/home/cheip/.local/share/cheip/mms";
	char path[256], ext[16] = "bin";
	FILE *f;

	if (out_path && out_len)
		out_path[0] = 0;
	if (!len)
		return;
	if (mime && strstr(mime, "jpeg"))
		snprintf(ext, sizeof(ext), "jpg");
	else if (mime && strstr(mime, "png"))
		snprintf(ext, sizeof(ext), "png");
	else if (mime && strstr(mime, "gif"))
		snprintf(ext, sizeof(ext), "gif");
	mkdir(dir, 0755);
	snprintf(path, sizeof(path), "%s/%s_%ld.%s", dir, id, (long)time(NULL), ext);
	f = fopen(path, "wb");
	if (!f)
		return;
	fwrite(data, 1, len, f);
	fclose(f);
	chmod(path, 0644);
	{
		struct passwd *pw = getpwnam("cheip");

		if (pw) {
			if (chown(path, pw->pw_uid, pw->pw_gid) != 0) { }
		}
	}
	if (out_path && out_len)
		snprintf(out_path, out_len, "%s", path);
}

int modemd_handle_line(struct modemd *m, const char *line, char *out,
		       size_t out_len)
{
	char buf[MODEMD_LINE_MAX], body[MODEMD_LINE_MAX];
	char *p;
	char *verb, *action, *arg1, *arg2;
	char mms_ip[64];

	if (!m || !line || !out || !out_len)
		return -1;
	body[0] = 0;
	snprintf(buf, sizeof(buf), "%s", line);
	{
		size_t n = strlen(buf);

		while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
			buf[--n] = 0;
	}
	p = buf;
	verb = next_tok(&p);
	if (!verb || !*verb)
		return modemd_format_response(0, "1 empty command", NULL, out, out_len);
	if (!strcmp(verb, "status")) {
		if (m->at_ok) {
			char tmp[256];

			modemd_network_query(m, tmp, sizeof(tmp));
			modemd_sim_status(m, tmp, sizeof(tmp));
		}
		build_status(m, body, sizeof(body));
		return modemd_format_response(1, NULL, body, out, out_len);
	}
	if (!strcmp(verb, "sim")) {
		action = next_tok(&p);
		if (action && !strcmp(action, "status")) {
			if (modemd_sim_status(m, body, sizeof(body)) < 0)
				return modemd_format_response(0, "5 at_failed", NULL,
							      out, out_len);
			return modemd_format_response(1, NULL, body, out, out_len);
		}
		if (action && !strcmp(action, "unlock")) {
			arg1 = next_tok(&p);
			if (!arg1)
				return modemd_format_response(0, "1 missing pin",
							      NULL, out, out_len);
			if (modemd_sim_unlock(m, arg1, body, sizeof(body)) < 0)
				return modemd_format_response(0, "5 sim_unlock_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, body, out, out_len);
		}
		if (action && !strcmp(action, "unlock-puk")) {
			arg1 = next_tok(&p);
			arg2 = next_tok(&p);
			if (!arg1 || !arg2)
				return modemd_format_response(0, "1 missing puk or pin",
							      NULL, out, out_len);
			if (modemd_sim_unlock_puk(m, arg1, arg2, body,
						  sizeof(body)) < 0)
				return modemd_format_response(0, "5 sim_unlock_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, body, out, out_len);
		}
		return modemd_format_response(0, "2 unknown command", NULL,
					      out, out_len);
	}
	if (!strcmp(verb, "network")) {
		action = next_tok(&p);
		if (action && !strcmp(action, "setmode")) {
			arg1 = next_tok(&p);
			if (!arg1)
				return modemd_format_response(0, "1 missing mode",
							      NULL, out, out_len);
			if (modemd_network_set_mode(m, arg1) < 0)
				return modemd_format_response(0, "6 mode_failed",
							      NULL, out, out_len);
			snprintf(body, sizeof(body), "mode=%s", m->net_mode);
			return modemd_format_response(1, NULL, body, out, out_len);
		}
		if (action && strcmp(action, "status"))
			return modemd_format_response(0, "2 unknown command", NULL,
						      out, out_len);
		if (modemd_network_query(m, body, sizeof(body)) < 0)
			return modemd_format_response(0, "5 at_failed", NULL,
						      out, out_len);
		return modemd_format_response(1, NULL, body, out, out_len);
	}
	if (!strcmp(verb, "sms")) {
		action = next_tok(&p);
		if (!action)
			return modemd_format_response(0, "1 missing sms action",
						      NULL, out, out_len);
		if (!strcmp(action, "list")) {
			struct modemd_sms *items = NULL;
			size_t n = 0, i;
			int pos = 0;
			char mms_apn[64], mms_user[64], mms_pass[64];
			char mms_mmsc[128], mms_proxy[64], mms_ip[64];
			int mms_cfg = 0, mms_pdp = 0;
			unsigned char *mmsbuf = NULL;

			if (modemd_sms_list(&m->at, &items, &n) < 0)
				return modemd_format_response(0, "3 sms_list_failed",
							      NULL, out, out_len);
			for (i = 0; i < n; i++) {
				char text[1024];
				char att_path[256] = "";
				size_t k = 0;

				if (items[i].is_mms) {
					int ok = 0;

					if (!mms_cfg) {
						mms_cfg = 1;
						if (modemd_mms_get_config(m, mms_apn,
							sizeof(mms_apn), mms_user,
							sizeof(mms_user), mms_pass,
							sizeof(mms_pass), mms_mmsc,
							sizeof(mms_mmsc), mms_proxy,
							sizeof(mms_proxy)) < 0)
							mms_apn[0] = 0;
						srv_log("modemd: mms config apn='%s' proxy='%s' mmsc='%s'\n",
							mms_apn, mms_proxy, mms_mmsc);
					}
					if (!mms_pdp && mms_apn[0]) {
						if (modemd_mms_data_up(m, mms_apn,
							mms_user, mms_pass, mms_proxy,
							mms_ip, sizeof(mms_ip)) == 0)
							mms_pdp = 1;
						srv_log("modemd: mms pdp %s ip=%s\n",
							mms_pdp ? "ok" : "FAILED", mms_ip);
					}
					srv_log("modemd: mms incoming url='%s' from='%s' pdp=%d\n",
						items[i].mms_url, items[i].mms_from, mms_pdp);
					if (mms_pdp && items[i].mms_url[0]) {
						if (!mmsbuf)
							mmsbuf = malloc(8 * 1024 * 1024);
						if (mmsbuf) {
							size_t len = 8 * 1024 * 1024;
							if (modemd_mms_retrieve(items[i].mms_url, mms_proxy,
										mmsbuf, &len) == 0) {
								FILE *rf = fopen("/run/fplus-t800-modem/last_mms_retrieve.bin", "wb");
								if (rf) { fwrite(mmsbuf, 1, len, rf); fclose(rf); }
								srv_log("modemd: mms retrieve ok len=%zu first=%02x%02x%02x%02x\n",
									len, mmsbuf[0], len > 1 ? mmsbuf[1] : 0,
									len > 2 ? mmsbuf[2] : 0, len > 3 ? mmsbuf[3] : 0);
								unsigned char *att = malloc(8 * 1024 * 1024);
								char mtext[1024] = { }, mime[128] = { };
								size_t attlen = att ? 8 * 1024 * 1024 : 0;
								int drc = att ? modemd_mms_decode_retrieve_pdu(mmsbuf, len,
									mtext, sizeof(mtext), att, &attlen,
									mime, sizeof(mime)) : -1;
								srv_log("modemd: mms decode rc=%d text='%s' att=%zu mime=%s\n",
									drc, mtext, attlen, mime);
								if (drc == 0) {
									free(items[i].text);
									items[i].text = strdup(mtext);
									ok = 1;
									if (attlen > 0)
										save_mms_attachment(items[i].id, mime, att, attlen, att_path, sizeof(att_path));
									if (items[i].text && !items[i].text[0]) {
										free(items[i].text);
										if (items[i].mms_subject[0])
											items[i].text = strdup(items[i].mms_subject);
										else if (!att_path[0])
											items[i].text = strdup("[MMS]");
										else
											items[i].text = strdup("");
									}
								}
								free(att);
							} else {
								srv_log("modemd: mms retrieve FAILED url='%s'\n", items[i].mms_url);
							}
						}
					}
					if (!ok) {
						free(items[i].text);
						items[i].text = strdup("[MMS] load failed");
					}
					if (items[i].mms_from[0])
						snprintf(items[i].number, sizeof(items[i].number), "%s", items[i].mms_from);
					else if (!items[i].number[0] || items[i].number[0] != '+')
						snprintf(items[i].number, sizeof(items[i].number), "MMS");
				}
				if (items[i].text) {
					for (k = 0; items[i].text[k] &&
					     k + 1 < sizeof(text); k++)
						text[k] = (items[i].text[k] == '\n' ||
							   items[i].text[k] == '\r') ? ' ' :
							   items[i].text[k];
				}
				text[k] = 0;
				pos += snprintf(body + pos, sizeof(body) - (size_t)pos,
					"sms.%s.number=%s\nsms.%s.text=%s\nsms.%s.ts=%s\n",
					items[i].id, items[i].number,
					items[i].id, text,
					items[i].id, items[i].ts);
				if (att_path[0])
					pos += snprintf(body + pos, sizeof(body) - (size_t)pos,
						"sms.%s.attachment=%s\n",
						items[i].id, att_path);
				if (pos >= (int)sizeof(body))
					pos = (int)sizeof(body) - 1;
			}
			free(mmsbuf);
			modemd_sms_free(items, n);
			return modemd_format_response(1, NULL, body, out, out_len);
		}
		if (!strcmp(action, "send")) {
			arg1 = next_tok(&p);
			arg2 = rest_line(&p);
			if (!arg1 || !arg2 || !*arg2)
				return modemd_format_response(0, "1 missing number or text",
							      NULL, out, out_len);
			if (modemd_sms_send(&m->at, arg1, arg2) < 0)
				return modemd_format_response(0, "3 sms_send_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, NULL, out, out_len);
		}
		if (!strcmp(action, "delete")) {
			arg1 = next_tok(&p);
			if (!arg1)
				return modemd_format_response(0, "1 missing sms id",
							      NULL, out, out_len);
			if (modemd_sms_delete(&m->at, arg1) < 0)
				return modemd_format_response(0, "3 sms_delete_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, NULL, out, out_len);
		}
		return modemd_format_response(0, "2 unknown command", NULL,
					      out, out_len);
	}
	if (!strcmp(verb, "mms")) {
		char *to, *apn, *user, *pass, *mmsc, *proxy, *att, *text;
		unsigned char *att_buf = NULL;
		size_t att_len = 0;

		action = next_tok(&p);
		if (!action)
			return modemd_format_response(0, "1 missing mms action",
						      NULL, out, out_len);
		if (!strcmp(action, "send")) {
			to = next_tok(&p);
			apn = next_tok(&p);
			user = next_tok(&p);
			pass = next_tok(&p);
			mmsc = next_tok(&p);
			proxy = next_tok(&p);
			att = next_tok(&p);
			text = rest_line(&p);
			if (!to || !apn || !mmsc || !att)
				return modemd_format_response(0, "1 missing mms arguments",
							      NULL, out, out_len);
			if (!strcmp(att, "-")) {
				att = NULL;
			} else {
				FILE *f = fopen(att, "rb");
				long sz;

				if (!f)
					return modemd_format_response(0, "4 attachment_open_failed",
								      NULL, out, out_len);
				if (fseek(f, 0, SEEK_END) != 0 ||
				    (sz = ftell(f)) < 0 || sz > 8 * 1024 * 1024 ||
				    fseek(f, 0, SEEK_SET) != 0) {
					fclose(f);
					return modemd_format_response(0, "4 attachment_too_big",
								      NULL, out, out_len);
				}
				att_len = (size_t)sz;
				att_buf = malloc(att_len ? att_len : 1);
				if (!att_buf || (att_len && fread(att_buf, 1, att_len, f) != att_len)) {
					free(att_buf);
					fclose(f);
					return modemd_format_response(0, "4 attachment_read_failed",
								      NULL, out, out_len);
				}
				fclose(f);
			}
			if (!text || !*text) {
				if (!att) {
					free(att_buf);
					return modemd_format_response(0, "1 missing number or text",
								      NULL, out, out_len);
				}
				text = "";
			}
			if (modemd_mms_data_up(m, apn,
					       !strcmp(user, "-") ? NULL : user,
					       !strcmp(pass, "-") ? NULL : pass,
					       !strcmp(proxy, "-") ? NULL : proxy,
					       mms_ip, sizeof(mms_ip)) < 0) {
				free(att_buf);
				return modemd_format_response(0, "4 mms_pdp_failed",
							      NULL, out, out_len);
			}
			{
				int had_from = access("/var/lib/fplus-t800-modem/msisdn", R_OK) == 0;

				if (modemd_mms_send_to_mmsc(to, text, att_buf, att_len,
							     mmsc,
							     !strcmp(proxy, "-") ? NULL : proxy,
							     NULL) < 0) {
					free(att_buf);
					return modemd_format_response(0, "3 mms_send_failed",
								      NULL, out, out_len);
				}
				/* The MMSC tells us the subscriber's own MSISDN in its
				 * response headers.  The first send had to use the
				 * insert-address-token; resend once with the explicit
				 * From so cross-operator delivery works. */
				if (!had_from &&
				    access("/var/lib/fplus-t800-modem/msisdn", R_OK) == 0) {
					if (modemd_mms_send_to_mmsc(to, text, att_buf, att_len,
								     mmsc,
								     !strcmp(proxy, "-") ? NULL : proxy,
								     NULL) < 0) {
						free(att_buf);
						return modemd_format_response(0, "3 mms_send_failed",
									      NULL, out, out_len);
					}
				}
			}
			free(att_buf);
			return modemd_format_response(1, NULL, NULL, out, out_len);
		}
		return modemd_format_response(0, "2 unknown command", NULL,
					      out, out_len);
	}
	if (!strcmp(verb, "call")) {
		action = next_tok(&p);
		if (!action)
			return modemd_format_response(0, "1 missing call action",
						      NULL, out, out_len);
		if (!strcmp(action, "dial")) {
			arg1 = next_tok(&p);
			if (!arg1)
				return modemd_format_response(0, "1 missing number",
							      NULL, out, out_len);
			if (modemd_call_dial(m, arg1) < 0)
				return modemd_format_response(0, "5 call_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, "call=dialing",
						      out, out_len);
		}
		if (!strcmp(action, "answer")) {
			if (modemd_call_answer(m) < 0)
				return modemd_format_response(0, "5 call_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, "call=active",
						      out, out_len);
		}
		if (!strcmp(action, "hangup")) {
			if (modemd_call_hangup(m) < 0)
				return modemd_format_response(0, "5 call_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, "call=idle",
						      out, out_len);
		}
		if (!strcmp(action, "dtmf")) {
			arg1 = next_tok(&p);
			if (!arg1 || strlen(arg1) != 1)
				return modemd_format_response(0, "1 bad digit",
							      NULL, out, out_len);
			if (modemd_call_dtmf(m, arg1[0]) < 0)
				return modemd_format_response(0, "5 call_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, NULL, out, out_len);
		}
		if (!strcmp(action, "status")) {
			if (modemd_call_status(m, body, sizeof(body)) < 0)
				return modemd_format_response(0, "5 call_failed",
							      NULL, out, out_len);
			return modemd_format_response(1, NULL, body, out, out_len);
		}
		return modemd_format_response(0, "2 unknown command", NULL,
					      out, out_len);
	}
	if (!strcmp(verb, "data")) {
		action = next_tok(&p);
		if (!action)
			return modemd_format_response(0, "1 missing data action",
						      NULL, out, out_len);
		if (!strcmp(action, "up")) {
			arg1 = next_tok(&p);
			if (!arg1)
				return modemd_format_response(0, "1 missing apn",
							      NULL, out, out_len);
			arg2 = next_tok(&p);
			{
				char *arg3 = next_tok(&p);

				if (modemd_data_up(m, arg1, arg2, arg3) < 0)
					return modemd_format_response(0, "4 pdp_failed",
								      NULL, out, out_len);
			}
			return modemd_format_response(1, NULL, NULL, out, out_len);
		}
		if (!strcmp(action, "down")) {
			modemd_data_down(m);
			return modemd_format_response(1, NULL, NULL, out, out_len);
		}
		if (!strcmp(action, "status")) {
			if (modemd_data_status(m, body, sizeof(body)) < 0)
				return modemd_format_response(0, "1 error", NULL,
							      out, out_len);
			return modemd_format_response(1, NULL, body, out, out_len);
		}
		return modemd_format_response(0, "2 unknown command", NULL,
					      out, out_len);
	}
	return modemd_format_response(0, "2 unknown command", NULL, out, out_len);
}

struct modemd_client_ctx {
	struct modemd *m;
	int fd;
};

/* All modem transactions except the waiting part of "data up" are
 * serialized; the AT lock alone is not enough for multi-command sequences
 * (mode switch, PDP activation, SMS submit) and shared struct updates. */
static pthread_mutex_t op_mutex = PTHREAD_MUTEX_INITIALIZER;

static int is_data_up_request(const char *req)
{
	return !strncmp(req, "data up", 7) &&
	       (req[7] == '\0' || req[7] == ' ' || req[7] == '\t');
}

static void *modemd_client_thread(void *arg)
{
	struct modemd_client_ctx *ctx = arg;
	struct modemd *m = ctx->m;
	int cfd = ctx->fd;
	char req[MODEMD_LINE_MAX], out[MODEMD_LINE_MAX];
	size_t off = 0;

	free(ctx);
	while (off + 1 < sizeof(req)) {
		ssize_t n = read(cfd, req + off, sizeof(req) - 1 - off);

		if (n <= 0)
			break;
		off += (size_t)n;
		req[off] = 0;
		if (strchr(req, '\n'))
			break;
	}
	if (off) {
		char *nl = strchr(req, '\n');

		if (nl)
			*nl = 0;
		if (is_data_up_request(req)) {
			int i;

			/* Auto mode may spend about a minute on LTE/3G before
			 * falling back to GSM.  Wait outside op_mutex so status
			 * polling stays responsive. */
			for (i = 0; i < 90; i++) {
				if (modemd_network_registered(m))
					break;
				usleep(1000000);
			}
		}
		pthread_mutex_lock(&op_mutex);
		modemd_handle_line(m, req, out, sizeof(out));
		pthread_mutex_unlock(&op_mutex);
		send_all(cfd, out, strlen(out));
	}
	close(cfd);
	return NULL;
}

int modemd_server_run(struct modemd *m, const char *sock_path)
{
	struct sockaddr_un addr;
	int s, one = 1;

	if (!m || !sock_path)
		return -1;
	signal(SIGPIPE, SIG_IGN);
	s = socket(AF_UNIX, SOCK_STREAM, 0);
	if (s < 0)
		return -1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
	unlink(sock_path);
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(s);
		return -1;
	}
	chmod(sock_path, 0660);
	/* The shell runs as the unprivileged "cheip" user and talks to this
	 * socket; hand it to that user's group (or open it up when we are not
	 * root, e.g. in tests) so the UI can read modem/SIM/network state. */
	{
		struct passwd *pw = getpwnam("cheip");

		if (pw && chown(sock_path, 0, pw->pw_gid) == 0)
			chmod(sock_path, 0660);
		else
			chmod(sock_path, 0666);
	}
	if (listen(s, 8) < 0) {
		close(s);
		return -1;
	}
	m->listen_fd = s;
	for (;;) {
		int cfd = accept(s, NULL, NULL);
		struct modemd_client_ctx *ctx;
		pthread_t tid;

		if (cfd < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		ctx = malloc(sizeof(*ctx));
		if (!ctx) {
			close(cfd);
			continue;
		}
		ctx->m = m;
		ctx->fd = cfd;
		if (pthread_create(&tid, NULL, modemd_client_thread, ctx) != 0) {
			close(cfd);
			free(ctx);
			continue;
		}
		pthread_detach(tid);
	}
	close(s);
	m->listen_fd = -1;
	return 0;
}
