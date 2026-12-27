// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include "modemd.h"

int modemd_data_plan(const char *apn, char *out, size_t out_len)
{
	if (!out || !out_len)
		return -1;
	snprintf(out, out_len,
		 "apn=%s\niface=ccmni0\nroute=default dev ccmni0\ndns=8.8.8.8,1.1.1.1\n",
		 apn ? apn : "internet");
	return 0;
}

static int run_shell(const char *cmd)
{
	int rc = system(cmd);

	return rc == 0 ? 0 : -1;
}

static int extract_ip(const char *resp, char *ip, size_t ip_len)
{
	const char *p, *q;

	ip[0] = 0;
	if (!resp)
		return -1;
	p = strstr(resp, "+CGPADDR:");
	if (!p)
		p = strstr(resp, "+CGCONTRDP:");
	if (!p)
		return -1;
	q = strchr(p, '"');
	if (!q)
		return -1;
	q++;
	{
		size_t i = 0;

		while (q[i] && q[i] != '"' && i + 1 < ip_len) {
			if (q[i] == '.' || (q[i] >= '0' && q[i] <= '9') ||
			    q[i] == ':') {
				ip[i] = q[i];
				i++;
			} else break;
		}
		ip[i] = 0;
	}
	return (ip[0] && strcmp(ip, "0.0.0.0")) ? 0 : -1;
}

int modemd_network_registered(struct modemd *m)
{
	char resp[1024], state[32] = { };

	if (!m || !m->at_ok)
		return 0;
	if (modemd_at_cmd(&m->at, "AT+CEREG?", resp, sizeof(resp), 2000) == 0)
		modemd_parse_reg(resp, state, sizeof(state));
	if (strcmp(state, "registered") != 0 &&
	    modemd_at_cmd(&m->at, "AT+CGREG?", resp, sizeof(resp), 2000) == 0)
		modemd_parse_reg(resp, state, sizeof(state));
	if (strcmp(state, "registered") != 0 &&
	    modemd_at_cmd(&m->at, "AT+CREG?", resp, sizeof(resp), 2000) == 0)
		modemd_parse_reg(resp, state, sizeof(state));
	if (strcmp(state, "registered") != 0)
		return 0;
	/* PS attach must be done too: CEREG=1 with CGATT=0 makes a PDP
	 * context that gets an address but carries no data. */
	if (modemd_at_cmd(&m->at, "AT+CGATT?", resp, sizeof(resp), 2000) != 0)
		return 0;
	{
		const char *p = strstr(resp, "+CGATT:");

		return p && atoi(p + 7) == 1;
	}
}

static char *read_whole_file(const char *path, size_t *len_out)
{
	FILE *f = fopen(path, "rb");
	char *buf;
	long sz;

	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) <= 0 ||
	    sz > 8 * 1024 * 1024 || fseek(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return NULL;
	}
	buf = malloc((size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		free(buf);
		fclose(f);
		return NULL;
	}
	fclose(f);
	buf[sz] = 0;
	if (len_out)
		*len_out = (size_t)sz;
	return buf;
}

static int json_pref(const char *json, const char *key, char *out, size_t len)
{
	char pat[128];
	const char *p, *q;
	size_t n = 0;

	if (!json || !out || !len)
		return 0;
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(json, pat);
	if (!p)
		return 0;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p != ':')
		return 0;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p != '"')
		return 0;
	p++;
	q = p;
	while (*q && *q != '"' && *q != '\n' && n + 1 < len) {
		if (*q == '\\' && q[1])
			q++;
		out[n++] = *q++;
	}
	out[n] = 0;
	return n > 0;
}

static int attr_value(const char *block, const char *name, char *out, size_t len)
{
	char pat[64];
	const char *p, *q;
	size_t n = 0;

	snprintf(pat, sizeof(pat), "%s=\"", name);
	p = strstr(block, pat);
	if (!p)
		return 0;
	p += strlen(pat);
	q = strchr(p, '"');
	if (!q)
		return 0;
	while (p < q && n + 1 < len)
		out[n++] = *p++;
	out[n] = 0;
	return n > 0;
}

static int tag_value(const char *block, const char *name, char *out, size_t len)
{
	char open[64], close[64];
	const char *p, *q;
	size_t n = 0;

	snprintf(open, sizeof(open), "<%s>", name);
	snprintf(close, sizeof(close), "</%s>", name);
	p = strstr(block, open);
	if (!p)
		return 0;
	p += strlen(open);
	q = strstr(p, close);
	if (!q)
		return 0;
	while (p < q && n + 1 < len)
		out[n++] = *p++;
	out[n] = 0;
	return n > 0;
}

static int provider_mms_defaults(const char *imsi, char *apn, size_t apn_len,
				 char *user, size_t user_len, char *pass,
				 size_t pass_len, char *mmsc, size_t mmsc_len,
				 char *proxy, size_t proxy_len)
{
	char *xml, mcc[4], mnc[4];
	char tagpat[96], mncpat[32];
	size_t xml_len = 0, off = 0;
	int found = 0;

	if (!imsi || strlen(imsi) < 5)
		return 0;
	xml = read_whole_file("/usr/share/mobile-broadband-provider-info/serviceproviders.xml", &xml_len);
	if (!xml)
		return 0;
	memcpy(mcc, imsi, 3);
	mcc[3] = 0;
	mnc[0] = imsi[3];
	mnc[1] = imsi[4];
	mnc[2] = 0;
	snprintf(tagpat, sizeof(tagpat), "mcc=\"%s\"", mcc);
	snprintf(mncpat, sizeof(mncpat), "mnc=\"%s\"", mnc);
	while (off < xml_len && !found) {
		const char *nt = strstr(xml + off, "<network-id");
		const char *gt, *apn_block, *apn_end, *prov_end;
		char tag[256];
		size_t tl;

		if (!nt)
			break;
		gt = strchr(nt, '>');
		if (!gt)
			break;
		tl = (size_t)(gt - nt + 1);
		if (tl >= sizeof(tag))
			tl = sizeof(tag) - 1;
		memcpy(tag, nt, tl);
		tag[tl] = 0;
		off = (size_t)(gt - xml + 1);
		if (!strstr(tag, tagpat) || !strstr(tag, mncpat))
			continue;
		prov_end = strstr(gt, "</provider>");
		if (!prov_end)
			prov_end = xml + xml_len;
		apn_block = strstr(gt, "<apn ");
		while (apn_block && apn_block < prov_end) {
			char apn_attr[96] = { }, block[1024];
			const char *aend = strstr(apn_block, "</apn>");
			size_t bl;

			if (!aend || aend > prov_end)
				break;
			bl = (size_t)(aend + 6 - apn_block);
			if (bl >= sizeof(block))
				bl = sizeof(block) - 1;
			memcpy(block, apn_block, bl);
			block[bl] = 0;
			attr_value(apn_block, "value", apn_attr, sizeof(apn_attr));
			if (apn_attr[0] && strstr(block, "usage type=\"mms\"")) {
				snprintf(apn, apn_len, "%s", apn_attr);
				tag_value(block, "mmsc", mmsc, mmsc_len);
				tag_value(block, "mmsproxy", proxy, proxy_len);
				tag_value(block, "username", user, user_len);
				tag_value(block, "password", pass, pass_len);
				if (!strcmp(mcc, "250") && !strcmp(mnc, "99") &&
				    !strcmp(mmsc, "http://mms"))
					snprintf(mmsc, mmsc_len, "http://mms.beeline.ru");
				found = 1;
				break;
			}
			apn_block = strstr(aend + 6, "<apn ");
		}
	}
	free(xml);
	return found;
}

static int read_imsi_at(struct modemd *m, char *imsi, size_t imsi_len)
{
	char resp[512];
	const char *p;

	if (!m || !m->at_ok || !imsi || !imsi_len)
		return -1;
	imsi[0] = 0;
	if (modemd_at_cmd(&m->at, "AT+CIMI", resp, sizeof(resp), 3000) != 0)
		return -1;
	p = resp;
	while (*p) {
		if (*p >= '0' && *p <= '9') {
			const char *q = p;

			while (*q >= '0' && *q <= '9')
				q++;
			if ((size_t)(q - p) >= 5 &&
			    (size_t)(q - p) < imsi_len &&
			    (*q == '\r' || *q == '\n' || !*q)) {
				size_t n = (size_t)(q - p);

				memcpy(imsi, p, n);
				imsi[n] = 0;
				return 0;
			}
			p = q;
		} else {
			p++;
		}
	}
	return -1;
}

int modemd_saved_apn(char *out, size_t len)
{
	char *json;

	if (!out || !len)
		return -1;
	out[0] = 0;
	json = read_whole_file("/home/cheip/.local/share/cheip/data.json", NULL);
	if (json) {
		json_pref(json, "apn_internet", out, len);
		free(json);
		if (out[0])
			return 0;
	}
	{
		FILE *f = fopen("/var/lib/fplus-t800-modem/apn", "r");

		if (f) {
			if (fgets(out, (int)len, f)) {
				char *nl = strpbrk(out, "\r\n");
				char *e;

				if (nl)
					*nl = 0;
				while (*out == ' ' || *out == '\t')
					memmove(out, out + 1, strlen(out));
				e = out + strlen(out);
				while (e > out && (e[-1] == ' ' || e[-1] == '\t'))
					*--e = 0;
			}
			fclose(f);
		}
	}
	return out[0] ? 0 : -1;
}

int modemd_save_apn(const char *apn)
{
	FILE *f;

	if (!apn || !*apn)
		return -1;
	mkdir("/var/lib/fplus-t800-modem", 0755);
	f = fopen("/var/lib/fplus-t800-modem/apn", "w");
	if (!f)
		return -1;
	fprintf(f, "%s\n", apn);
	fclose(f);
	return 0;
}

static int provider_internet_defaults(const char *imsi, char *apn,
				      size_t apn_len)
{
	char *xml, mcc[4], mnc[4];
	char tagpat[64], mncpat[32];
	size_t xml_len = 0, off = 0;
	int ret = -1;

	if (!apn || !apn_len || !imsi || strlen(imsi) < 5)
		return -1;
	apn[0] = 0;
	memcpy(mcc, imsi, 3);
	mcc[3] = 0;
	mnc[0] = imsi[3];
	mnc[1] = imsi[4];
	mnc[2] = 0;
	xml = read_whole_file("/usr/share/mobile-broadband-provider-info/serviceproviders.xml",
			      &xml_len);
	if (!xml)
		return -1;
	snprintf(tagpat, sizeof(tagpat), "mcc=\"%s\"", mcc);
	snprintf(mncpat, sizeof(mncpat), "mnc=\"%s\"", mnc);
	while (off < xml_len && ret != 0) {
		const char *nt = strstr(xml + off, "<network-id");
		const char *gt, *prov_end, *apn_block, *aend;
		char tag[256], block[1024], first[96] = "";
		size_t tl, bl;

		if (!nt)
			break;
		gt = strchr(nt, '>');
		if (!gt)
			break;
		tl = (size_t)(gt - nt + 1);
		if (tl >= sizeof(tag))
			tl = sizeof(tag) - 1;
		memcpy(tag, nt, tl);
		tag[tl] = 0;
		off = (size_t)(gt - xml + 1);
		if (!strstr(tag, tagpat) || !strstr(tag, mncpat))
			continue;
		prov_end = strstr(gt, "</provider>");
		if (!prov_end)
			prov_end = xml + xml_len;
		apn_block = strstr(gt, "<apn ");
		while (apn_block && apn_block < prov_end) {
			char val[96] = "";

			aend = strstr(apn_block, "</apn>");
			if (!aend || aend > prov_end)
				break;
			bl = (size_t)(aend + 6 - apn_block);
			if (bl >= sizeof(block))
				bl = sizeof(block) - 1;
			memcpy(block, apn_block, bl);
			block[bl] = 0;
			attr_value(apn_block, "value", val, sizeof(val));
			if (val[0]) {
				if (!first[0])
					snprintf(first, sizeof(first), "%s", val);
				if (strstr(block, "usage type=\"internet\"")) {
					snprintf(apn, apn_len, "%s", val);
					ret = 0;
					break;
				}
			}
			apn_block = strstr(aend + 6, "<apn ");
		}
		if (ret != 0 && first[0]) {
			snprintf(apn, apn_len, "%s", first);
			ret = 0;
		}
	}
	free(xml);
	return ret;
}

int modemd_internet_apn(struct modemd *m, char *out, size_t len)
{
	char imsi[32] = { };

	if (!out || !len)
		return -1;
	out[0] = 0;
	if (modemd_saved_apn(out, len) == 0)
		return 0;
	if (read_imsi_at(m, imsi, sizeof(imsi)) == 0 &&
	    provider_internet_defaults(imsi, out, len) == 0)
		return 0;
	return -1;
}

static int parse_eif_up(const char *resp, int *ifid, char *ip, size_t ip_len)
{
	const char *p = resp;

	if (!resp)
		return -1;
	while ((p = strstr(p, "+EIF:")) != NULL) {
		char line[256], *fields[8];
		size_t n = 0;
		const char *q = p + 5;
		int nf = 0;
		char *s, *t;

		while (*q && *q != '\r' && *q != '\n' && n + 1 < sizeof(line))
			line[n++] = *q++;
		line[n] = 0;
		p = q;
		s = line;
		fields[nf++] = s;
		for (t = s; *t && nf < 8; t++) {
			if (*t == ',') {
				*t = 0;
				fields[nf++] = t + 1;
			}
		}
		if (nf < 4 || !strstr(fields[1], "ifup"))
			continue;
		s = fields[3];
		while (*s == ' ')
			s++;
		t = s + strlen(s);
		while (t > s && (t[-1] == ' ' || t[-1] == '"'))
			*--t = 0;
		if (!*s)
			continue;
		if (ifid)
			*ifid = atoi(fields[0]);
		if (ip && ip_len)
			snprintf(ip, ip_len, "%s", s);
		return 0;
	}
	return -1;
}

int modemd_mms_get_config(struct modemd *m, char *apn, size_t apn_len,
			  char *user, size_t user_len, char *pass, size_t pass_len,
			  char *mmsc, size_t mmsc_len, char *proxy,
			  size_t proxy_len)
{
	char resp[512], imsi[32] = { };
	char *json;

	if (!m || !apn || !apn_len)
		return -1;
	apn[0] = 0;
	if (user && user_len) user[0] = 0;
	if (pass && pass_len) pass[0] = 0;
	if (mmsc && mmsc_len) mmsc[0] = 0;
	if (proxy && proxy_len) proxy[0] = 0;
	if (m->at_ok && modemd_at_cmd(&m->at, "AT+CIMI", resp, sizeof(resp), 3000) == 0) {
		for (const char *p = resp; *p && !imsi[0]; p++) {
			if (*p >= '0' && *p <= '9') {
				size_t n = 0;

				while (p[n] >= '0' && p[n] <= '9' && n + 1 < sizeof(imsi))
					n++;
				if (n >= 5 && (p[n] == '\r' || p[n] == '\n' || !p[n])) {
					memcpy(imsi, p, n);
					imsi[n] = 0;
				}
			}
		}
	}
	if (imsi[0] && user && pass && mmsc && proxy)
		provider_mms_defaults(imsi, apn, apn_len, user, user_len,
				      pass, pass_len, mmsc, mmsc_len,
				      proxy, proxy_len);
	json = read_whole_file("/home/cheip/.local/share/cheip/data.json", NULL);
	if (json) {
		char tmp[256];

		if (json_pref(json, "apn_mms", tmp, sizeof(tmp)))
			snprintf(apn, apn_len, "%s", tmp);
		if (user && json_pref(json, "mms_user", tmp, sizeof(tmp)))
			snprintf(user, user_len, "%s", tmp);
		if (pass && json_pref(json, "mms_pass", tmp, sizeof(tmp)))
			snprintf(pass, pass_len, "%s", tmp);
		if (mmsc && json_pref(json, "mmsc", tmp, sizeof(tmp)))
			snprintf(mmsc, mmsc_len, "%s", tmp);
		if (proxy && json_pref(json, "mms_proxy", tmp, sizeof(tmp)))
			snprintf(proxy, proxy_len, "%s", tmp);
		free(json);
	}
	return apn[0] ? 0 : -1;
}

int modemd_data_up(struct modemd *m, const char *apn, const char *user,
		   const char *pass)
{
	char resp[2048], body[2048], ip[96];
	char cmd[512];
	int ok = 0;
	int i;

	if (!m || !apn || !*apn)
		return -1;
	snprintf(m->data_apn, sizeof(m->data_apn), "%s", apn);
	snprintf(m->data_iface, sizeof(m->data_iface), "ccmni0");
	m->data_ifid = 100;
	m->data_state[0] = 0;
	snprintf(m->data_state, sizeof(m->data_state), "connecting");
	if (!m->at_ok || m->at.fd < 0) {
		snprintf(m->data_state, sizeof(m->data_state), "down");
		return -1;
	}
	/*
	 * Stock MD1 data path: data allow must be enabled before bearer
	 * activation; legacy CGDCONT + CGACT works without EAPNACT.
	 * EIAAPN/EIFCONFIG/EIAREG are required for LTE networks.
	 */
	modemd_save_apn(apn);
	snprintf(cmd, sizeof(cmd), "AT+EIAAPN=\"%s\",0", apn);
	modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000);
	modemd_at_cmd(&m->at, "AT+EIFCONFIG=3", resp, sizeof(resp), 3000);
	modemd_at_cmd(&m->at, "AT+EIAREG=1", resp, sizeof(resp), 3000);
	modemd_at_cmd(&m->at, "AT+EDALLOW=1", resp, sizeof(resp), 3000);
	snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
	modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000);
	if (user && *user) {
		/* 27.007 CGAUTH: PAP/CHAP credentials for the PDP context. */
		snprintf(cmd, sizeof(cmd), "AT+CGAUTH=1,1,\"%s\",\"%s\"",
			 user, pass ? pass : "");
		modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000);
	}
	{
		int ifid = -1;
		char gact_resp[2048], eif_ip[96] = "";
		int got_ifid = 0;

		/*
		 * On stock MD1 firmware AT+CGACT can return ERROR while the
		 * bearer is still activated asynchronously.  Poll CGPADDR for a
		 * non-zero IPv4 address instead of trusting the CGACT reply.
		 * The +EIF URC tells which ccmni index the modem assigned.
		 */
		for (i = 0; i < 20 && !ok; i++) {
			if (i == 0 || i == 6) {
				if (i == 6)
					modemd_at_cmd(&m->at, "AT+EDALLOW=1",
						      resp, sizeof(resp), 3000);
				gact_resp[0] = 0;
				modemd_at_cmd(&m->at, "AT+CGACT=1,1",
					      gact_resp, sizeof(gact_resp), 15000);
				if (parse_eif_up(gact_resp, &ifid, eif_ip,
						 sizeof(eif_ip)) == 0) {
					if (eif_ip[0]) {
						snprintf(ip, sizeof(ip), "%s", eif_ip);
						ok = 1;
						got_ifid = 1;
						break;
					}
				}
			}
			if (modemd_at_cmd(&m->at, "AT+CGPADDR=1", resp,
					  sizeof(resp), 5000) == 0 &&
			    extract_ip(resp, ip, sizeof(ip)) == 0) {
				ok = 1;
				break;
			}
			if (modemd_at_cmd(&m->at, "AT+CGPADDR=0", resp,
					  sizeof(resp), 5000) == 0 &&
			    extract_ip(resp, ip, sizeof(ip)) == 0) {
				ok = 1;
				break;
			}
			usleep(500000);
		}
		if (!ok) {
			snprintf(m->data_state, sizeof(m->data_state), "down");
			return -1;
		}
		if (!got_ifid || ifid < 0)
			ifid = 100;
		{
			int idx = ifid % 100;

			if (idx < 0 || idx >= 8)
				idx = 0;
			snprintf(m->data_iface, sizeof(m->data_iface),
				 "ccmni%d", idx);
		}
		m->data_ifid = ifid;
		snprintf(cmd, sizeof(cmd), "AT+EIF=%d,\"ifst\",\"up\",1",
			 ifid);
		modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000);
	}
	modemd_data_plan(apn, body, sizeof(body));
	snprintf(cmd, sizeof(cmd),
		 "ip link set %s up; ip addr flush dev %s; ip addr add %s/32 dev %s; ip route replace default dev %s",
		 m->data_iface, m->data_iface, ip, m->data_iface, m->data_iface);
	if (run_shell(cmd) < 0) {
		snprintf(m->data_state, sizeof(m->data_state), "down");
		return -1;
	}
	{
		FILE *f = fopen("/run/fplus-t800-modem/resolv.conf", "w");

		if (f) {
			fprintf(f, "nameserver 8.8.8.8\nnameserver 1.1.1.1\n");
			fclose(f);
		}
		f = fopen("/etc/resolv.conf", "w");
		if (f) {
			fprintf(f, "nameserver 8.8.8.8\nnameserver 1.1.1.1\n");
			fclose(f);
		}
	}
	snprintf(m->data_state, sizeof(m->data_state), "up");
	return 0;
}

static int at_value_ok(const char *s)
{
	if (!s)
		return 1;
	for (; *s; s++)
		if (*s == '"' || *s == '\r' || *s == '\n' || *s == ',')
			return 0;
	return 1;
}

static int add_proxy_route(const char *proxy, const char *src)
{
	char host[128];
	const char *colon;
	size_t hlen;
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
	struct addrinfo *ai = NULL, *rp;

	if (!proxy || !*proxy)
		return 0;
	colon = strrchr(proxy, ':');
	if (colon && strchr(proxy, ':') == colon)
		hlen = (size_t)(colon - proxy);
	else
		hlen = strlen(proxy);
	if (hlen >= sizeof(host))
		return -1;
	memcpy(host, proxy, hlen);
	host[hlen] = 0;

	{
		struct in_addr in;

		if (inet_pton(AF_INET, host, &in) == 1) {
			char addr[INET_ADDRSTRLEN], cmd[256];

			inet_ntop(AF_INET, &in, addr, sizeof(addr));
			snprintf(cmd, sizeof(cmd),
				 "ip route replace %s/32 dev ccmni1 src %s", addr, src);
			return run_shell(cmd);
		}
	}

	if (getaddrinfo(host, NULL, &hints, &ai) != 0)
		return -1;
	for (rp = ai; rp; rp = rp->ai_next) {
		char addr[INET_ADDRSTRLEN], cmd[256];
		struct sockaddr_in *sin = (struct sockaddr_in *)rp->ai_addr;

		if (!inet_ntop(AF_INET, &sin->sin_addr, addr, sizeof(addr)))
			continue;
		snprintf(cmd, sizeof(cmd),
			 "ip route replace %s/32 dev ccmni1 src %s", addr, src);
		if (run_shell(cmd) < 0) {
			freeaddrinfo(ai);
			return -1;
		}
	}
	freeaddrinfo(ai);
	return 0;
}

/*
 * Dedicated MMS PDN: CID2 is the second CCMNI channel (ccmni1).
 * CID1/ccmni0 stays on the internet APN, so the MMS proxy gets a host
 * route through ccmni1 with the address assigned to CID2.
 */
int modemd_mms_data_up(struct modemd *m, const char *apn, const char *user,
		       const char *pass, const char *proxy, char *ip,
		       size_t ip_len)
{
	char resp[2048], cmd[512], got[96];
	int ok = 0, i;

	if (!m || !m->at_ok || m->at.fd < 0 || !apn || !*apn || !ip || !ip_len)
		return -1;
	if (!at_value_ok(apn) || !at_value_ok(user) || !at_value_ok(pass))
		return -1;
	ip[0] = 0;
	modemd_at_cmd(&m->at, "AT+EDALLOW=1", resp, sizeof(resp), 3000);
	snprintf(cmd, sizeof(cmd), "AT+CGDCONT=2,\"IP\",\"%s\"", apn);
	if (modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000) < 0 ||
	    strstr(resp, "ERROR"))
		return -1;
	if (user && *user) {
		snprintf(cmd, sizeof(cmd), "AT+CGAUTH=2,1,\"%s\",\"%s\"",
			 user, pass ? pass : "");
		if (modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000) < 0 ||
		    strstr(resp, "ERROR"))
			return -1;
	}
	for (i = 0; i < 20 && !ok; i++) {
		if (i == 0 || i == 6)
			modemd_at_cmd(&m->at, "AT+CGACT=1,2", resp,
				      sizeof(resp), 15000);
		if (modemd_at_cmd(&m->at, "AT+CGPADDR=2", resp,
				  sizeof(resp), 5000) == 0 &&
		    extract_ip(resp, got, sizeof(got)) == 0) {
			snprintf(ip, ip_len, "%s", got);
			ok = 1;
			break;
		}
		usleep(500000);
	}
	if (!ok)
		return -1;
	snprintf(cmd, sizeof(cmd),
		 "ip link set ccmni1 up; ip addr flush dev ccmni1; ip addr add %s/32 dev ccmni1",
		 ip);
	if (run_shell(cmd) < 0)
		return -1;
	if (add_proxy_route(proxy, ip) < 0)
		return -1;
	return 0;
}

int modemd_data_down(struct modemd *m)
{
	if (!m)
		return -1;
	/*
	 * Only take down the Linux interface and default route.  On stock MD1
	 * AT+CGACT=0,1 answers ERROR and leaves the bearer half-torn-down:
	 * the next activation reports the old address but no packets flow.
	 * Keeping the bearer lets the next data up reuse it cleanly.
	 */
	{
		char cmd[256];
		const char *iface = m->data_iface[0] ? m->data_iface : "ccmni0";

		snprintf(cmd, sizeof(cmd),
			 "ip link set %s down 2>/dev/null; ip route del default dev %s 2>/dev/null",
			 iface, iface);
		run_shell(cmd);
	}
	snprintf(m->data_state, sizeof(m->data_state), "down");
	return 0;
}

int modemd_data_status(struct modemd *m, char *out, size_t out_len)
{
	if (!m || !out || !out_len)
		return -1;
	snprintf(out, out_len, "status=%s\napn=%s\niface=%s\n",
		 m->data_state[0] ? m->data_state : "down",
		 m->data_apn, m->data_iface[0] ? m->data_iface : "ccmni0");
	return 0;
}
