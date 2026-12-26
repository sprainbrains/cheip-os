// SPDX-License-Identifier: GPL-2.0-only
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "modemd.h"

/* GSM 03.38 basic alphabet (single septets). */
static const unsigned short gsm7_cp[128] = {
	0x40, 0xA3, 0x24, 0xA5, 0xE8, 0xE9, 0xF9, 0xEC,
	0xF2, 0xC7, 0xA, 0xD8, 0xF8, 0xD, 0xC5, 0xE5,
	0x394, 0x5F, 0x3A6, 0x393, 0x39B, 0x3A9, 0x3A0, 0x3A8,
	0x3A3, 0x398, 0x39E, 0x1B, 0xC6, 0xE6, 0xDF, 0xC9,
	0x20, 0x21, 0x22, 0x23, 0xA4, 0x25, 0x26, 0x27,
	0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F,
	0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
	0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
	0xA1, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
	0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F,
	0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,
	0x58, 0x59, 0x5A, 0xC4, 0xD6, 0xD1, 0xDC, 0xA7,
	0xBF, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67,
	0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6E, 0x6F,
	0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77,
	0x78, 0x79, 0x7A, 0xE4, 0xF6, 0xF1, 0xFC, 0xE0,
};

static int gsm7_lookup(unsigned int cp)
{
	int i;

	for (i = 0; i < 128; i++)
		if (i != 0x1b && gsm7_cp[i] == cp)
			return i;
	return -1;
}

static int gsm7_char_by_index(int idx, unsigned int *cp)
{
	if (idx < 0 || idx >= 128)
		return 0;
	*cp = gsm7_cp[idx];
	return 1;
}

static int utf8_next(const char **pp, unsigned int *cp)
{
	const unsigned char *p = (const unsigned char *)*pp;
	unsigned int c;

	if (!*p) return 0;
	if (p[0] < 0x80) { c = p[0]; *pp += 1; }
	else if ((p[0] & 0xe0) == 0xc0 && p[1]) {
		c = ((p[0] & 0x1f) << 6) | (p[1] & 0x3f);
		*pp += 2;
	} else if ((p[0] & 0xf0) == 0xe0 && p[1] && p[2]) {
		c = ((p[0] & 0x0f) << 12) | ((p[1] & 0x3f) << 6) |
		    (p[2] & 0x3f);
		*pp += 3;
	} else {
		c = '?';
		*pp += 1;
	}
	if (cp)
		*cp = c;
	return 1;
}

static int utf8_put(char **pp, char *end, unsigned int cp)
{
	char *p = *pp;

	if (cp < 0x80) {
		if (p < end) *p++ = (char)cp;
	} else if (cp < 0x800) {
		if (p + 1 < end) {
			*p++ = (char)(0xc0 | (cp >> 6));
			*p++ = (char)(0x80 | (cp & 0x3f));
		}
	} else {
		if (p + 2 < end) {
			*p++ = (char)(0xe0 | (cp >> 12));
			*p++ = (char)(0x80 | ((cp >> 6) & 0x3f));
			*p++ = (char)(0x80 | (cp & 0x3f));
		}
	}
	*pp = p;
	return 0;
}

static int text_is_gsm7(const char *text)
{
	const char *p = text;
	unsigned int cp;

	while (*p) {
		utf8_next(&p, &cp);
		if (gsm7_lookup(cp) < 0)
			return 0;
	}
	return 1;
}

static void utf16be_put(unsigned char *out, size_t *off, unsigned int cp)
{
	if (cp > 0xffff) {
		unsigned int v = cp - 0x10000;

		out[(*off)++] = (unsigned char)(0xd8 | (v >> 18));
		out[(*off)++] = (unsigned char)((v >> 10) & 0xff);
		out[(*off)++] = (unsigned char)(0xdc | ((v >> 8) & 0x03));
		out[(*off)++] = (unsigned char)(v & 0xff);
	} else {
		out[(*off)++] = (unsigned char)(cp >> 8);
		out[(*off)++] = (unsigned char)(cp & 0xff);
	}
}

static unsigned int utf16be_next(const unsigned char *in, size_t len,
				 size_t *off)
{
	unsigned int a, b;

	if (*off + 2 > len) { *off = len; return 0; }
	a = ((unsigned int)in[*off] << 8) | in[*off + 1];
	*off += 2;
	if (a >= 0xd800 && a <= 0xdbff && *off + 2 <= len) {
		b = ((unsigned int)in[*off] << 8) | in[*off + 1];
		if (b >= 0xdc00 && b <= 0xdfff) {
			*off += 2;
			return 0x10000 + ((a - 0xd800) << 10) + (b - 0xdc00);
		}
	}
	return a;
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static size_t hex_to_bytes(const char *hex, unsigned char *out, size_t cap)
{
	size_t n = 0;
	const char *p = hex;

	while (*p) {
		int a, b;

		while (*p && !isxdigit((unsigned char)*p)) p++;
		if (!*p) break;
		a = hexval((unsigned char)*p++);
		while (*p && !isxdigit((unsigned char)*p)) p++;
		if (!*p) break;
		b = hexval((unsigned char)*p++);
		if (n >= cap) break;
		out[n++] = (unsigned char)((a << 4) | b);
	}
	return n;
}

static void bytes_to_hex(const unsigned char *in, size_t n, char *out,
			 size_t cap)
{
	static const char hx[] = "0123456789ABCDEF";
	size_t i, pos = 0;

	for (i = 0; i < n && pos + 2 < cap; i++) {
		out[pos++] = hx[in[i] >> 4];
		out[pos++] = hx[in[i] & 0x0f];
	}
	out[pos] = 0;
}

static int encode_number(const char *number, int *intl, unsigned char *bcd,
			 size_t *nibbles)
{
	const char *p = number;
	size_t len, i;

	if (*p == '+') { *intl = 1; p++; }
	else *intl = 0;
	len = strlen(p);
	if (len > 40)
		return -1;
	*nibbles = len;
	memset(bcd, 0xff, 20);
	for (i = 0; i < len; i++) {
		int d = p[i] - '0';

		if (d < 0 || d > 9)
			return -1;
		if (i & 1)
			bcd[i / 2] = (bcd[i / 2] & 0x0f) |
				     (unsigned char)(d << 4);
		else
			bcd[i / 2] = (bcd[i / 2] & 0xf0) |
				     (unsigned char)d;
	}
	return (int)((len + 1) / 2);
}

int modemd_sms_encode_submit(const char *number, const char *text,
			     char *out, size_t out_len)
{
	unsigned char pdu[512];
	size_t pos = 0;
	unsigned char bcd[20];
	int intl = 0, alen;
	size_t slen;
	int use_gsm = text_is_gsm7(text);

	out[0] = 0;
	if (!number || !text)
		return -1;
	alen = encode_number(number, &intl, bcd, &slen);
	if (alen < 0)
		return -1;
	/* SMSC default (empty) */
	pdu[pos++] = 0x00;
	/* SMS-SUBMIT, no VP */
	pdu[pos++] = 0x01;
	pdu[pos++] = 0x00; /* MR */
	pdu[pos++] = (unsigned char)slen;
	pdu[pos++] = intl ? 0x91 : 0x81;
	memcpy(pdu + pos, bcd, (size_t)alen);
	pos += (size_t)alen;
	pdu[pos++] = 0x00; /* PID */
	if (use_gsm) {
		unsigned char packed[256];
		size_t bitpos, nbytes;
		const char *tp = text;

		pdu[pos++] = 0x00; /* DCS */
		slen = 0;
		memset(packed, 0, sizeof(packed));
		while (*tp) {
			unsigned int cp;
			int idx;

			utf8_next(&tp, &cp);
			idx = gsm7_lookup(cp);
			if (idx < 0) idx = gsm7_lookup('?');
			bitpos = slen * 7;
			packed[bitpos / 8] |= (unsigned char)((idx << (bitpos % 8)) & 0xff);
			if ((bitpos % 8) > 1)
				packed[bitpos / 8 + 1] |=
					(unsigned char)(idx >> (8 - (bitpos % 8)));
			slen++;
			if (slen >= 160)
				break;
		}
		nbytes = (slen * 7 + 7) / 8;
		pdu[pos++] = (unsigned char)slen;
		if (pos + nbytes > sizeof(pdu))
			return -1;
		memcpy(pdu + pos, packed, nbytes);
		pos += nbytes;
	} else {
		unsigned char u16[320];
		size_t u16len = 0;
		const char *tp = text;

		pdu[pos++] = 0x08; /* UCS2 */
		while (*tp) {
			unsigned int cp;

			utf8_next(&tp, &cp);
			utf16be_put(u16, &u16len, cp);
			if (u16len >= 280)
				break;
		}
		pdu[pos++] = (unsigned char)u16len;
		if (pos + u16len > sizeof(pdu))
			return -1;
		memcpy(pdu + pos, u16, u16len);
		pos += u16len;
	}
	if (out_len < pos * 2 + 1)
		return -1;
	bytes_to_hex(pdu, pos, out, out_len);
	return 0;
}


static size_t udh_uintvar(const unsigned char *b, size_t n, size_t *off)
{
	size_t v = 0;

	while (*off < n) {
		unsigned char c = b[(*off)++];

		v = (v << 7) | (c & 0x7f);
		if (!(c & 0x80))
			break;
	}
	return v;
}

/* WAP-push MMS notification: UDH with destination port 2948 (0x0B84),
 * WSP Push PDU (0x06) whose body is an MMS NotificationInd. */
static int try_wap_push_mms(const unsigned char *b, size_t n, size_t doff,
			    size_t dlen, struct modemd_sms *out)
{
	size_t ies, ie_end, udhl;
	int dest_port = 0, src_port = 0;
	size_t woff, hlen, moff, mlen;
	char hex[8192], url[512], subj[256], from[64];

	if (dlen < 2)
		return 0;
	udhl = b[doff];
	if (1 + udhl > dlen)
		return 0;
	ies = doff + 1;
	ie_end = ies + udhl;
	while (ies + 2 <= ie_end) {
		unsigned char iei = b[ies++];
		unsigned char ielen = b[ies++];

		if (ies + ielen > ie_end)
			break;
		if (iei == 0x05 && ielen == 4) {
			dest_port = (b[ies] << 8) | b[ies + 1];
			src_port = (b[ies + 2] << 8) | b[ies + 3];
		}
		ies += ielen;
	}
	if (dest_port != 2948 && src_port != 2948)
		return 0;

	woff = doff + 1 + udhl;
	if (woff + 4 > doff + dlen || b[woff + 1] != 0x06)
		return 0;
	{
		size_t ho = woff + 2;
		hlen = udh_uintvar(b, doff + dlen, &ho);
		moff = ho + hlen;
	}
	if (moff >= doff + dlen)
		return 0;
	mlen = doff + dlen - moff;
	if (mlen * 2 + 1 > sizeof(hex))
		return 0;
	for (size_t i = 0; i < mlen; i++)
		snprintf(hex + i * 2, 3, "%02X", b[moff + i]);
	hex[mlen * 2] = 0;
	if (modemd_mms_decode_notification(hex, url, sizeof(url),
					    subj, sizeof(subj),
					    from, sizeof(from)) < 0)
		return 0;
	out->is_mms = 1;
	snprintf(out->mms_url, sizeof(out->mms_url), "%s", url);
	snprintf(out->mms_from, sizeof(out->mms_from), "%s", from);
	snprintf(out->mms_subject, sizeof(out->mms_subject), "%s", subj);
	if (from[0])
		snprintf(out->number, sizeof(out->number), "%s", from);
	out->text = strdup("");
	return out->text ? 1 : 0;
}

int modemd_sms_decode_deliver(const char *pdu_hex, struct modemd_sms *out)
{
	unsigned char b[512];
	size_t n, off = 0, i;
	unsigned int first, addr_len, toa, pid, dcs, udl;
	char num[42];
	size_t numpos = 0;

	if (!pdu_hex || !out)
		return -1;
	memset(out, 0, sizeof(*out));
	n = hex_to_bytes(pdu_hex, b, sizeof(b));
	if (n < 12)
		return -1;
	/* SMSC */
	{
		size_t smsc_len = b[off++];

		if (off + smsc_len > n) return -1;
		off += smsc_len;
	}
	if (off >= n) return -1;
	first = b[off++];
	/* SMS-DELIVER (MTI=0) */
	if ((first & 0x03) != 0)
		return -1;
	if (off + 2 > n) return -1;
	addr_len = b[off++];
	toa = b[off++];
	if (toa & 0x70)
		num[numpos++] = '+';
	for (i = 0; i < (addr_len + 1) / 2 && off < n; i++) {
		unsigned char v = b[off++];
		int d1 = v & 0x0f, d2 = v >> 4;

		if (numpos + 2 < sizeof(num)) {
			if (i * 2 < addr_len && d1 <= 9) num[numpos++] = (char)('0' + d1);
			if (i * 2 + 1 < addr_len && d2 <= 9) num[numpos++] = (char)('0' + d2);
		}
	}
	num[numpos] = 0;
	snprintf(out->number, sizeof(out->number), "%s", num);
	if (off + 2 + 7 > n) return -1;
	pid = b[off++];
	(void)pid;
	dcs = b[off++];
	/* SCTS */
	{
		unsigned char y = b[off], mo = b[off + 1], d = b[off + 2];
		unsigned char h = b[off + 3], mi = b[off + 4], se = b[off + 5];

		snprintf(out->ts, sizeof(out->ts),
			 "%02u-%02u-%02u %02u:%02u:%02u",
			 (unsigned)((y & 15) * 10 + (y >> 4)),
			 (unsigned)((mo & 15) * 10 + (mo >> 4)),
			 (unsigned)((d & 15) * 10 + (d >> 4)),
			 (unsigned)((h & 15) * 10 + (h >> 4)),
			 (unsigned)((mi & 15) * 10 + (mi >> 4)),
			 (unsigned)((se & 15) * 10 + (se >> 4)));
		off += 7;
	}
	if (off >= n) return -1;
	udl = b[off++];
	if (off > n) return -1;
	{
		size_t udbytes = udl <= (n - off) ? udl : (n - off);
		int is_8bit = ((dcs & 0xf0) == 0xf0) || ((dcs & 0x0c) == 0x04);

		if ((first & 0x40) && is_8bit) {
			int r = try_wap_push_mms(b, n, off, udbytes, out);

			if (r > 0)
				return 0;
			if (r == 0 && udbytes && b[off] > 0 && b[off] <= udbytes) {
				/* UDH present but not an MMS notification: keep
				 * binary SMS out of the text UI. */
				out->text = strdup("[binary SMS]");
				return out->text ? 0 : -1;
			}
		}
	}
	{
		char text[1024];
		char *tp = text, *end = text + sizeof(text) - 1;

		text[0] = 0;
		if ((dcs & 0x0c) == 0x08) { /* UCS2 */
			size_t bytes = udl < (n - off) ? udl : (n - off);
			size_t uoff = 0;

			while (uoff + 2 <= bytes) {
				unsigned int cp = utf16be_next(b + off, bytes, &uoff);
				utf8_put(&tp, end, cp);
			}
		} else { /* GSM7 */
			size_t septets = udl;
			size_t bit = 0;

			for (i = 0; i < septets; i++) {
				size_t byte = bit / 8, shift = bit % 8;
				unsigned int val;
				unsigned int cp = '?';

				if (off + byte >= n) break;
				val = b[off + byte] >> shift;
				if (shift > 1 && off + byte + 1 < n)
					val |= (unsigned int)b[off + byte + 1] << (8 - shift);
				val &= 0x7f;
				if (!gsm7_char_by_index((int)val, &cp))
					cp = '?';
				utf8_put(&tp, end, cp);
				bit += 7;
			}
		}
		*tp = 0;
		out->text = strdup(text);
		if (!out->text)
			return -1;
	}
	return 0;
}

void modemd_sms_free(struct modemd_sms *items, size_t n)
{
	size_t i;

	if (!items)
		return;
	for (i = 0; i < n; i++)
		free(items[i].text);
	free(items);
}

int modemd_sms_send(struct modemd_at *at, const char *number, const char *text)
{
	char pdu[1024], cmd[64], resp[1024];
	size_t tpdu_len;
	int rc;

	if (!at || !number || !text)
		return -1;
	if (modemd_at_cmd(at, "AT+CMGF=0", resp, sizeof(resp), 3000) < 0)
		return -1;
	if (modemd_sms_encode_submit(number, text, pdu, sizeof(pdu)) < 0)
		return -1;
	/* pdu includes two SMSC hex chars; CMGS expects TPDU octet count */
	tpdu_len = (strlen(pdu) / 2) - 1;
	snprintf(cmd, sizeof(cmd), "AT+CMGS=%zu", tpdu_len);
	{
		/* The PDU-mode command still takes the complete PDU, including
		 * the SMSC address bytes (00 = SMSC from SIM).  Only the numeric
		 * <length> argument excludes the SMSC part. */
		size_t plen = strlen(pdu);

		rc = modemd_at_cmd_prompt(at, cmd, pdu, plen, 0x1a, resp,
					  sizeof(resp), 30000);
	}
	return rc < 0 ? -1 : 0;
}

int modemd_sms_parse_list_response(const char *resp, struct modemd_sms **out,
				   size_t *n)
{
	const char *p = resp;
	struct modemd_sms *items = NULL;
	size_t count = 0, cap = 0;

	*out = NULL;
	*n = 0;
	while (p && *p) {
		const char *line_end = strchr(p, '\n');
		size_t linelen = line_end ? (size_t)(line_end - p) : strlen(p);
		char line[512];

		if (linelen >= sizeof(line)) linelen = sizeof(line) - 1;
		memcpy(line, p, linelen);
		line[linelen] = 0;
		if (!strncmp(line, "+CMGL:", 6)) {
			char *comma = strchr(line, ',');
			char id[32];
			const char *next = line_end ? line_end + 1 : NULL;
			char pdu_line[512];
			size_t pl = 0;

			snprintf(id, sizeof(id), "%ld", strtol(line + 6, NULL, 10));
			(void)comma;
			/* skip possible blank lines to PDU */
			while (next && (*next == '\r' || *next == '\n')) next++;
			if (next) {
				const char *nl = strchr(next, '\n');
				size_t nlen = nl ? (size_t)(nl - next) : strlen(next);

				if (nlen >= sizeof(pdu_line)) nlen = sizeof(pdu_line) - 1;
				memcpy(pdu_line, next, nlen);
				pdu_line[nlen] = 0;
				pl = strlen(pdu_line);
			}
			if (pl > 2) {
				if (count == cap) {
					size_t ncap = cap ? cap * 2 : 8;
					struct modemd_sms *ni = realloc(items, ncap * sizeof(*ni));

					if (!ni) { modemd_sms_free(items, count); return -1; }
					items = ni;
					cap = ncap;
				}
				if (modemd_sms_decode_deliver(pdu_line, &items[count]) == 0) {
					snprintf(items[count].id, sizeof(items[count].id), "%s", id);
					count++;
				}
			}
		}
		p = line_end ? line_end + 1 : NULL;
	}
	*out = items;
	*n = count;
	return 0;
}

/* Put the AT channel in the incoming-SMS mode used by modemd: PDU mode,
 * SIM storage, store-and-notify (+CMTI) so the message survives until the
 * next sms list poll instead of being delivered as a direct +CMT URC. */
int modemd_sms_arm(struct modemd_at *at)
{
	char resp[512];

	if (!at || at->fd < 0)
		return -1;
	modemd_at_cmd(at, "AT+CMGF=0", resp, sizeof(resp), 3000);
	modemd_at_cmd(at, "AT+CPMS=\"SM\",\"SM\",\"SM\"", resp, sizeof(resp),
		      3000);
	modemd_at_cmd(at, "AT+CNMI=2,1,0,0,0", resp, sizeof(resp), 3000);
	return 0;
}

int modemd_sms_list(struct modemd_at *at, struct modemd_sms **out, size_t *n)
{
	char resp[8192];

	*out = NULL;
	*n = 0;
	if (!at)
		return -1;
	if (modemd_sms_arm(at) < 0)
		return -1;
	if (modemd_at_cmd(at, "AT+CMGL=4", resp, sizeof(resp), 5000) < 0)
		return -1;
	return modemd_sms_parse_list_response(resp, out, n);
}

int modemd_sms_delete(struct modemd_at *at, const char *id)
{
	char cmd[64], resp[256];

	if (!at || !id)
		return -1;
	snprintf(cmd, sizeof(cmd), "AT+CMGD=%ld", strtol(id, NULL, 10));
	return modemd_at_cmd(at, cmd, resp, sizeof(resp), 5000) < 0 ? -1 : 0;
}
