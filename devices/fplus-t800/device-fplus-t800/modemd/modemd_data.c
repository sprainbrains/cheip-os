// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>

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
