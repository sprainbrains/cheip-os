// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static int network_registered(struct modemd *m)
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
	m->data_state[0] = 0;
	snprintf(m->data_state, sizeof(m->data_state), "connecting");
	if (!m->at_ok || m->at.fd < 0) {
		snprintf(m->data_state, sizeof(m->data_state), "down");
		return -1;
	}
	/*
	 * Auto mode may spend up to a minute on LTE/WCDMA before falling back
	 * to GSM.  Wait for registration/PS attach here, but modemd serves
	 * each client in its own thread and holds the AT lock only per
	 * command, so UI status polling stays responsive during this wait.
	 */
	for (i = 0; i < 60 && !network_registered(m); i++)
		usleep(1000000);
	if (!network_registered(m)) {
		snprintf(m->data_state, sizeof(m->data_state), "down");
		return -1;
	}
	/*
	 * Stock MD1 data path: data allow must be enabled before bearer
	 * activation; legacy CGDCONT + CGACT works without EAPNACT.
	 */
	modemd_at_cmd(&m->at, "AT+EDALLOW=1", resp, sizeof(resp), 3000);
	snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
	modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000);
	if (user && *user) {
		/* 27.007 CGAUTH: PAP/CHAP credentials for the PDP context. */
		snprintf(cmd, sizeof(cmd), "AT+CGAUTH=1,1,\"%s\",\"%s\"",
			 user, pass ? pass : "");
		modemd_at_cmd(&m->at, cmd, resp, sizeof(resp), 5000);
	}
	/*
	 * On stock MD1 firmware AT+CGACT can return ERROR while the
	 * bearer is still activated asynchronously.  Poll CGPADDR for a
	 * non-zero IPv4 address instead of trusting the CGACT reply.
	 */
	for (i = 0; i < 20 && !ok; i++) {
		if (i == 0 || i == 6) {
			if (i == 6)
				modemd_at_cmd(&m->at, "AT+EDALLOW=1", resp,
					      sizeof(resp), 3000);
			modemd_at_cmd(&m->at, "AT+CGACT=1,1", resp,
				      sizeof(resp), 15000);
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
	modemd_data_plan(apn, body, sizeof(body));
	snprintf(cmd, sizeof(cmd),
		 "ip link set ccmni0 up; ip addr flush dev ccmni0; ip addr add %s/32 dev ccmni0; ip route replace default dev ccmni0",
		 ip);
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
	run_shell("ip link set ccmni0 down 2>/dev/null; ip route del default dev ccmni0 2>/dev/null");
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
