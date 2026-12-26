// SPDX-License-Identifier: GPL-2.0-only
/* Minimal MMS PDU codec (OMA-TS-MMS-ENC v1.2).
 *
 * Encodes Send.req PDUs for outgoing messages with optional single
 * attachment; decodes NotificationInd (WAP push) and RetrieveConf
 * (incoming MMS) PDUs.
 *
 * Wire format: WAP-209 Binary XML / WSP multipart.
 * Reference: AOSP PduComposer / PduParser (Google / LineageOS).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <arpa/inet.h>

/* Shared hex decoder for modemd_mms.c and modemd_mms_http.c */
int mms_hexval_public(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

#include "modemd.h"

/* ---------- MMS PDU constants ---------- */

/* X-Mms-Message-Type values */
#define MMS_MT_SEND_REQ		0x80
#define MMS_MT_SEND_CONF		0x81
#define MMS_MT_NOTIFICATION_IND	0x82
#define MMS_MT_NOTIFYRESP_IND		0x83
#define MMS_MT_RETRIEVE_CONF		0x84
#define MMS_MT_ACKNOWLEDGE_IND		0x85
#define MMS_MT_DELIVERY_IND		0x86
#define MMS_MT_READ_REC_IND		0x87
#define MMS_MT_READ_ORIG_IND		0x88
#define MMS_MT_FORWARD_REQ		0x89
#define MMS_MT_FORWARD_CONF		0x8A
#define MMS_MT_MBOX_STORE_REQ		0x8B
#define MMS_MT_MBOX_STORE_CONF		0x8C
#define MMS_MT_MBOX_VIEW_REQ		0x8D
#define MMS_MT_MBOX_VIEW_CONF		0x8E
#define MMS_MT_MBOX_UPLOAD_REQ		0x8F
#define MMS_MT_MBOX_UPLOAD_CONF		0x90
#define MMS_MT_MBOX_DELETE_REQ		0x91
#define MMS_MT_MBOX_DELETE_CONF		0x92

/* X-Mms-MMS-Version */
#define MMS_VERSION_1_0	0x90
#define MMS_VERSION_1_1	0x91
#define MMS_VERSION_1_2	0x92
#define MMS_VERSION_1_3	0x93

/* Header field ID bytes (from PduHeaders.java) */
#define HDR_BCC			0x81
#define HDR_CC			0x82
#define HDR_CONTENT_LOCATION	0x83
#define HDR_CONTENT_TYPE	0x84
#define HDR_DATE		0x85
#define HDR_DELIVERY_REPORT	0x86
#define HDR_DELIVERY_TIME	0x87
#define HDR_EXPIRY		0x88
#define HDR_FROM		0x89
#define HDR_MESSAGE_CLASS	0x8A
#define HDR_MESSAGE_ID		0x8B
#define HDR_MESSAGE_TYPE	0x8C
#define HDR_MMS_VERSION		0x8D
#define HDR_MESSAGE_SIZE	0x8E
#define HDR_PRIORITY		0x8F
#define HDR_READ_REPORT		0x90
#define HDR_READ_REPORT		0x90
#define HDR_REPORT_ALLOWED	0x91
#define HDR_RESPONSE_STATUS	0x92
#define HDR_RESPONSE_TEXT	0x93
#define HDR_SENDER_VISIBILITY	0x94
#define HDR_STATUS		0x95
#define HDR_SUBJECT		0x96
#define HDR_TO			0x97
#define HDR_TRANSACTION_ID	0x98
#define HDR_RETRIEVE_STATUS	0x99
#define HDR_RETRIEVE_TEXT	0x9A
#define HDR_READ_STATUS		0x9B
#define HDR_REPLY_CHARGING	0x9C
#define HDR_REPLY_CHARGING_DEADLINE 0x9D
#define HDR_REPLY_CHARGING_ID	0x9E
#define HDR_REPLY_CHARGING_SIZE	0x9F
#define HDR_PREVIOUSLY_SENT_BY	0xA0
#define HDR_PREVIOUSLY_SENT_DATE 0xA1
#define HDR_STORE		0xA2
#define HDR_MM_STATE		0xA3
#define HDR_MM_FLAGS		0xA4
#define HDR_STORE_STATUS	0xA5
#define HDR_STORE_STATUS_TEXT	0xA6
#define HDR_STORED		0xA7
#define HDR_ATTRIBUTES		0xA8
#define HDR_TOTALS		0xA9
#define HDR_MBOX_TOTALS		0xAA
#define HDR_QUOTAS		0xAB
#define HDR_MBOX_QUOTAS		0xAC
#define HDR_MESSAGE_COUNT	0xAD
#define HDR_CONTENT		0xAE
#define HDR_START		0xAF
#define HDR_ADDITIONAL_HEADERS	0xB0
#define HDR_DISTRIBUTION_INDICATOR 0xB1
#define HDR_ELEMENT_DESCRIPTOR	0xB2
#define HDR_LIMIT		0xB3
#define HDR_RECOMMENDED_RETRIEVAL_MODE 0xB4
#define HDR_RECOMMENDED_RETRIEVAL_MODE_TEXT 0xB5
#define HDR_STATUS_TEXT		0xB6
#define HDR_APPLIC_ID		0xB7
#define HDR_REPLY_APPLIC_ID	0xB8
#define HDR_AUX_APPLIC_ID	0xB9
#define HDR_CONTENT_CLASS	0xBA
#define HDR_DRM_CONTENT		0xBB
#define HDR_ADAPTATION_ALLOWED	0xBC
#define HDR_REPLACE_ID		0xBD
#define HDR_CANCEL_ID		0xBE
#define HDR_CANCEL_STATUS	0xBF

/* Value types for HDR_FROM */
#define FROM_ADDRESS_PRESENT_TOKEN		0x80
#define FROM_INSERT_ADDRESS_TOKEN		0x81

/* Message class values */
#define MCLASS_PERSONAL		0x80
#define MCLASS_ADVERTISMENT	0x81
#define MCLASS_INFORMATIONAL	0x82
#define MCLASS_AUTO		0x83

/* X-Mms-Content-Class */
#define CONTENT_CLASS_TEXT	0x80
#define CONTENT_CLASS_IMAGE_BASIC 0x81
#define CONTENT_CLASS_IMAGE_RICH	0x82
#define CONTENT_CLASS_VIDEO_BASIC 0x83
#define CONTENT_CLASS_VIDEO_RICH	0x84
#define CONTENT_CLASS_MEGAPIXEL	0x85
#define CONTENT_CLASS_CONTENT_BASIC 0x86
#define CONTENT_CLASS_CONTENT_RICH 0x87

/* WAP content types (PduContentTypes.java well-known values) */
#define CT_UNSPECIFIED		0x00
#define CT_TEXT_PLAIN		0x03
#define CT_IMAGE_JPEG		0x1E
#define CT_IMAGE_GIF		0x1D
#define CT_IMAGE_PNG		0x20
#define CT_APPLICATION_OCTET_STREAM 0x2E /* not well-known: encoded as text */
#define CT_APPLICATION_VND_WAP_MULTIPART_RELATED 0x33
#define CT_APPLICATION_VND_WAP_MULTIPART_MIXED 0xB1
#define CT_APPLICATION_VND_WAP_MULTIPART_ALTERNATIVE 0xB2
#define CT_APPLICATION_VND_WAP_WMLC 0xC0
#define CT_APPLICATION_WML_XML	0xC1
#define CT_TEXT_VCARD		0xC2
#define CT_TEXT_VNOTE		0xC3
#define CT_TEXT_VCALENDAR	0xC4
#define CT_APPLICATION_VND_WAP_LOCATION 0xC5
#define CT_APPLICATION_VND_WAP_CONNECTIVITY_WBXML 0xC6

/* Short int header values for Content-Type well-known types array index
 * (PduContentTypes.java: CONTENT_TYPE_TOKEN arrays) */
static const char *ct_strings[] = {
    [CT_TEXT_PLAIN] = "text/plain",
    [CT_IMAGE_JPEG] = "image/jpeg",
    [CT_IMAGE_GIF] = "image/gif",
    [CT_IMAGE_PNG] = "image/png",
    [CT_APPLICATION_OCTET_STREAM] = "application/octet-stream",
};
#define CT_STR(t) ((size_t)(t) < sizeof(ct_strings)/sizeof(ct_strings[0]) && ct_strings[t] ? ct_strings[t] : "application/octet-stream")

/* ---------- helpers ---------- */

static void wleb(unsigned char *out, size_t *off, unsigned long val)
{
    /* Write unsigned variable-length integer (as in WSP).
     * The value fits in 1-5 bytes by keeping the high bit set
     * on continuation bytes. */
    if (val < 0x80) {
        out[(*off)++] = (unsigned char)val;
    } else if (val < 0x4000) {
        out[(*off)++] = (unsigned char)((val >> 7) | 0x80);
        out[(*off)++] = (unsigned char)(val & 0x7f);
    } else if (val < 0x200000) {
        out[(*off)++] = (unsigned char)((val >> 14) | 0x80);
        out[(*off)++] = (unsigned char)(((val >> 7) & 0x7f) | 0x80);
        out[(*off)++] = (unsigned char)(val & 0x7f);
    } else if (val < 0x10000000) {
        out[(*off)++] = (unsigned char)((val >> 21) | 0x80);
        out[(*off)++] = (unsigned char)(((val >> 14) & 0x7f) | 0x80);
        out[(*off)++] = (unsigned char)(((val >> 7) & 0x7f) | 0x80);
        out[(*off)++] = (unsigned char)(val & 0x7f);
    } else {
        out[(*off)++] = (unsigned char)((val >> 28) | 0x80);
        out[(*off)++] = (unsigned char)(((val >> 21) & 0x7f) | 0x80);
        out[(*off)++] = (unsigned char)(((val >> 14) & 0x7f) | 0x80);
        out[(*off)++] = (unsigned char)(((val >> 7) & 0x7f) | 0x80);
        out[(*off)++] = (unsigned char)(val & 0x7f);
    }
}

static unsigned long rwleb(const unsigned char *in, size_t *off, size_t max)
{
    unsigned long val = 0;
    
    if (*off >= max) return 0;
    do {
        unsigned char b = in[(*off)++];
        val = (val << 7) | (unsigned long)(b & 0x7f);
        if (!(b & 0x80))
            break;
    } while (*off < max);
    return val;
}

static void length_value(unsigned char *out, size_t *off, size_t len)
{
    /* WSP length-value: if len<30, single byte; else 0x1F+variable-length */
    if (len < 30)
        out[(*off)++] = (unsigned char)len;
    else {
        out[(*off)++] = 31;
        wleb(out, off, (unsigned long)len);
    }
}

/* ---------- encode ---------- */
static int read_msisdn(char *out, size_t len)
{
    FILE *f = fopen("/var/lib/fplus-t800-modem/msisdn", "r");

    if (!f)
        return 0;
    if (!fgets(out, (int)len, f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    size_t n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
        out[--n] = 0;
    if (out[0] != '+' || n < 7)
        return 0;
    for (size_t i = 1; i < n; i++)
        if (out[i] < '0' || out[i] > '9')
            return 0;
    return 1;
}



struct pdu_b {
    unsigned char *d;
    size_t pos;
    size_t cap;
    int err;
};

static void pb_put(struct pdu_b *b, const void *src, size_t n)
{
    if (b->err)
        return;
    if (n > b->cap - b->pos) {
        b->err = 1;
        return;
    }
    memcpy(b->d + b->pos, src, n);
    b->pos += n;
}

static void pb_byte(struct pdu_b *b, unsigned char v)
{
    pb_put(b, &v, 1);
}

static void pb_short(struct pdu_b *b, unsigned int v)
{
    pb_byte(b, (unsigned char)((v | 0x80) & 0xff));
}

static void pb_uintvar(struct pdu_b *b, unsigned long v)
{
    unsigned char tmp[5];
    int n = 0;

    do {
        tmp[n++] = (unsigned char)(v & 0x7f);
        v >>= 7;
    } while (v && n < 5);
    while (n > 0) {
        n--;
        pb_byte(b, (unsigned char)(tmp[n] | (n ? 0x80 : 0)));
    }
}

static void pb_lenval(struct pdu_b *b, size_t len)
{
    if (len < 31)
        pb_byte(b, (unsigned char)len);
    else {
        pb_byte(b, 31);
        pb_uintvar(b, (unsigned long)len);
    }
}

static void pb_long(struct pdu_b *b, unsigned long v)
{
    unsigned char tmp[8];
    int n = 0;

    while (v) {
        tmp[n++] = (unsigned char)(v & 0xff);
        v >>= 8;
    }
    pb_byte(b, (unsigned char)n);
    while (n > 0)
        pb_byte(b, tmp[--n]);
}

static void pb_text(struct pdu_b *b, const char *s)
{
    pb_put(b, s, strlen(s));
    pb_byte(b, 0);
}

static void pb_encoded(struct pdu_b *b, const char *s)
{
    size_t n = strlen(s);

    /* Encoded-string-value = Value-length Char-set Text-string.
     * Char-set is a short-integer: UTF-8 MIBenum 106 (0x6A) -> 0xEA;
     * Text-string is NUL-terminated. */
    pb_lenval(b, 1 + n + 1);
    pb_short(b, 0x6A);
    pb_put(b, s, n);
    pb_byte(b, 0);
}

static void pb_quoted(struct pdu_b *b, const char *s)
{
    pb_byte(b, 0x22);
    pb_put(b, s, strlen(s));
    pb_byte(b, 0);
}

int modemd_mms_encode_submit(const char *to, const char *text,
                             const unsigned char *attachment, size_t att_len,
                             const char *mmsc,
                             const char *mmssubject,
                             char *out_pdu, size_t out_len)
{
    (void)mmsc;
    struct pdu_b b;
    unsigned char *buf;
    size_t text_len, to_len, subj_len, cap;
    char tid[24], addr[160];
    unsigned long now = (unsigned long)time(NULL);
    unsigned int r = (unsigned int)(now & 0xffffffffUL) ^ 0x1234u;
    int nparts;

    if (!to || !text || !out_pdu || !out_len)
        return -1;
    out_pdu[0] = 0;
    text_len = strlen(text);
    to_len = strlen(to);
    subj_len = mmssubject ? strlen(mmssubject) : 0;
    cap = att_len + text_len + to_len + subj_len + 4096;
    if (cap < att_len)
        return -1;
    buf = malloc(cap);
    if (!buf)
        return -1;
    b.d = buf;
    b.pos = 0;
    b.cap = cap;
    b.err = 0;

    snprintf(tid, sizeof(tid), "M%08X", r);

    /* X-Mms-Message-Type: m-send-req */
    pb_byte(&b, HDR_MESSAGE_TYPE);
    pb_byte(&b, MMS_MT_SEND_REQ);

    /* X-Mms-Transaction-ID: Text-string */
    pb_byte(&b, HDR_TRANSACTION_ID);
    pb_text(&b, tid);

    /* X-Mms-MMS-Version: 1.2 (short-integer 0x12 -> 0x92) */
    pb_byte(&b, HDR_MMS_VERSION);
    pb_short(&b, 0x12);

    /* Date: Long-integer */
    pb_byte(&b, HDR_DATE);
    pb_long(&b, now);

    /* From: use the learned own MSISDN when available (Beeline's MMSC
     * rejects cross-operator delivery with insert-address-token), else
     * fall back to the standard insert-address-token. */
    pb_byte(&b, HDR_FROM);
    {
        char msisdn[64];

        if (read_msisdn(msisdn, sizeof(msisdn))) {
            char frombuf[96];
            snprintf(frombuf, sizeof(frombuf), "%s/TYPE=PLMN", msisdn);
            pb_lenval(&b, 1 + strlen(frombuf) + 1);
            pb_byte(&b, FROM_ADDRESS_PRESENT_TOKEN);
            pb_text(&b, frombuf);
        } else {
            pb_lenval(&b, 1);
            pb_byte(&b, FROM_INSERT_ADDRESS_TOKEN);
        }
    }

    /* To: Encoded-String-Value with phone address type */
    if (strchr(to, '/'))
        snprintf(addr, sizeof(addr), "%s", to);
    else
        snprintf(addr, sizeof(addr), "%s/TYPE=PLMN", to);
    pb_byte(&b, HDR_TO);
    pb_encoded(&b, addr);

    /* X-Mms-Subject (optional) */
    if (mmssubject && *mmssubject) {
        pb_byte(&b, HDR_SUBJECT);
        pb_encoded(&b, mmssubject);
    }

    /* X-Mms-Message-Class: personal */
    pb_byte(&b, HDR_MESSAGE_CLASS);
    pb_byte(&b, MCLASS_PERSONAL);

    /* X-Mms-Priority: normal */
    pb_byte(&b, HDR_PRIORITY);
    pb_byte(&b, 0x81);

    /* Content-Type + multipart body.
     * Content-Type value = Value-length(
     *   short-int multipart.related
     *   parameter start = "<text0>"
     *   parameter type  = "text/plain" )
     */
    pb_byte(&b, HDR_CONTENT_TYPE);
    {
        const char *cid0 = "<text0>";
        const char *root_ct = "text/plain";
        size_t ctlen = 1 + (1 + strlen(cid0) + 1) +
                       (1 + strlen(root_ct) + 1);

        pb_lenval(&b, ctlen);
        pb_short(&b, CT_APPLICATION_VND_WAP_MULTIPART_RELATED);
        pb_byte(&b, 0x8A); /* P_DEP_START */
        pb_text(&b, cid0);
        pb_byte(&b, 0x89); /* P_CT_MR_TYPE */
        pb_text(&b, root_ct);
    }

    nparts = (attachment && att_len > 0) ? 2 : 1;
    pb_uintvar(&b, (unsigned long)nparts);

    /* Part 1: text/plain (UTF-8), named text.txt, Content-ID <text0> */
    {
        unsigned char htmp[512];
        struct pdu_b h = { htmp, 0, sizeof(htmp), 0 };
        const char *name = "text.txt";
        size_t ctlen = 1 + (1 + strlen(name) + 1) + 1 + 1;

        pb_lenval(&h, ctlen);
        pb_short(&h, CT_TEXT_PLAIN);
        pb_byte(&h, 0x85); /* P_DEP_NAME */
        pb_text(&h, name);
        pb_byte(&h, 0x81); /* P_CHARSET */
        pb_short(&h, 0x6A); /* UTF-8 106 -> 0xEA */
        pb_byte(&h, 0xC0); /* P_CONTENT_ID */
        pb_quoted(&h, "<text0>");
        pb_byte(&h, 0x8E); /* P_CONTENT_LOCATION */
        pb_text(&h, name);
        if (h.err) {
            b.err = 1;
        } else {
            pb_uintvar(&b, (unsigned long)h.pos);
            pb_uintvar(&b, (unsigned long)text_len);
            pb_put(&b, htmp, h.pos);
            pb_put(&b, text, text_len);
        }
    }

    /* Part 2: optional attachment */
    if (nparts == 2) {
        unsigned char htmp[512];
        struct pdu_b h = { htmp, 0, sizeof(htmp), 0 };
        int known = 1;
        unsigned int ct_id = CT_APPLICATION_OCTET_STREAM;
        const char *mime = "application/octet-stream";
        const char *name = "attachment.bin";

        if (att_len >= 3 && attachment[0] == 0xFF && attachment[1] == 0xD8) {
            ct_id = CT_IMAGE_JPEG;
            mime = "image/jpeg";
            name = "image.jpg";
        } else if (att_len >= 8 && attachment[0] == 0x89 &&
                   attachment[1] == 0x50 && attachment[2] == 0x4E &&
                   attachment[3] == 0x47) {
            ct_id = CT_IMAGE_PNG;
            mime = "image/png";
            name = "image.png";
        } else if (att_len >= 3 && attachment[0] == 'G' &&
                   attachment[1] == 'I' && attachment[2] == 'F') {
            ct_id = CT_IMAGE_GIF;
            mime = "image/gif";
            name = "image.gif";
        } else {
            known = 0;
            (void)ct_id;
            (void)mime;
        }

        if (known) {
            size_t ctlen = 1 + (1 + strlen(name) + 1);
            pb_lenval(&h, ctlen);
            pb_short(&h, ct_id);
            pb_byte(&h, 0x85);
            pb_text(&h, name);
        } else {
            size_t ctlen = strlen(mime) + 1 + (1 + strlen(name) + 1);
            pb_lenval(&h, ctlen);
            pb_text(&h, mime);
            pb_byte(&h, 0x85);
            pb_text(&h, name);
        }
        pb_byte(&h, 0xC0);
        pb_quoted(&h, "<image1>");
        pb_byte(&h, 0x8E);
        pb_text(&h, name);
        if (h.err) {
            b.err = 1;
        } else {
            pb_uintvar(&b, (unsigned long)h.pos);
            pb_uintvar(&b, (unsigned long)att_len);
            pb_put(&b, htmp, h.pos);
            pb_put(&b, attachment, att_len);
        }
    }

    if (b.err || b.pos * 2 + 1 > out_len) {
        free(buf);
        out_pdu[0] = 0;
        return -1;
    }
    {
        static const char hex[] = "0123456789ABCDEF";
        size_t i;

        for (i = 0; i < b.pos; i++) {
            out_pdu[i * 2] = hex[buf[i] >> 4];
            out_pdu[i * 2 + 1] = hex[buf[i] & 0x0f];
        }
        out_pdu[i * 2] = 0;
    }
    free(buf);
    return 0;
}

/* ---------- decode ---------- */

static size_t pdu_uintvar(const unsigned char *b, size_t n, size_t *off)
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

static int pdu_value_length(const unsigned char *b, size_t n, size_t *off,
                            size_t *len)
{
    if (*off >= n)
        return -1;
    unsigned char first = b[*off];

    if (first <= 30) {
        (*off)++;
        *len = first;
        return 0;
    }
    if (first == 31) {
        (*off)++;
        *len = pdu_uintvar(b, n, off);
        return 0;
    }
    return -1;
}

/* WSP Text-string (and Quoted-string): optional quote, NUL terminated. */
static int pdu_text_string(const unsigned char *b, size_t n, size_t *off,
                           char *out, size_t out_len)
{
    if (*off >= n)
        return -1;
    if (b[*off] == 0x7f || b[*off] == 0x22)
        (*off)++;
    size_t start = *off;

    while (*off < n && b[*off] != 0)
        (*off)++;
    size_t len = *off - start;

    if (out && out_len) {
        if (len >= out_len)
            len = out_len - 1;
        memcpy(out, b + start, len);
        out[len] = 0;
    }
    if (*off < n && b[*off] == 0)
        (*off)++;
    return 0;
}

static int pdu_encoded_string(const unsigned char *b, size_t n, size_t *off,
                              char *out, size_t out_len)
{
    if (*off >= n)
        return -1;
    if (out && out_len)
        out[0] = 0;
    if (b[*off] == 0) {
        (*off)++;
        return 0;
    }
    if (b[*off] < 32) {
        size_t vlen, vend;

        if (pdu_value_length(b, n, off, &vlen) < 0)
            return -1;
        vend = *off + vlen;
        if (vend > n)
            vend = n;
        if (*off < vend && b[*off] > 127)
            (*off)++; /* charset short-integer */
        pdu_text_string(b, vend, off, out, out_len);
        *off = vend;
    } else {
        pdu_text_string(b, n, off, out, out_len);
    }
    if (out) {
        char *slash = strchr(out, '/');

        if (slash)
            *slash = 0;
    }
    return 0;
}

static const char *pdu_ct_name(int id)
{
    switch (id) {
    case 0x03: return "text/plain";
    case 0x1D: return "image/gif";
    case 0x1E: return "image/jpeg";
    case 0x20: return "image/png";
    case 0x33: return "application/vnd.wap.multipart.related";
    case 0x23: return "application/vnd.wap.multipart.mixed";
    case 0x26: return "application/vnd.wap.multipart.alternative";
    case 0x3E: return "application/vnd.wap.mms-message";
    default: return NULL;
    }
}

/* Parse Content-type-value at *off; returns MIME string in mime if non-NULL. */
static int pdu_parse_content_type(const unsigned char *b, size_t n,
                                  size_t *off, char *mime, size_t mime_len)
{
    size_t end = n;

    if (*off >= n)
        return -1;
    if (b[*off] < 32) {
        size_t len;

        if (pdu_value_length(b, n, off, &len) < 0)
            return -1;
        end = *off + len;
        if (end > n)
            end = n;
    }
    if (*off >= end)
        return -1;
    if (b[*off] > 127) {
        int id = b[(*off)++] & 0x7f;
        const char *s = pdu_ct_name(id);

        if (mime && mime_len)
            snprintf(mime, mime_len, "%s", s ? s : "application/octet-stream");
    } else {
        pdu_text_string(b, end, off, mime, mime_len);
    }
    while (*off < end) {
        unsigned char p = b[(*off)++];

        if (p == 0)
            continue;
        if (p == 0x81 || p == 0x82 || p == 0x88 || p == 0x8E ||
            p == 0x90 || p == 0x96) {
            if (*off < end) {
                if (b[*off] > 127) {
                    (*off)++;
                } else {
                    size_t tmp;

                    pdu_value_length(b, end, off, &tmp);
                }
            }
        } else {
            pdu_text_string(b, end, off, NULL, 0);
        }
    }
    *off = end;
    return 0;
}

int modemd_mms_decode_notification(const char *pdu_hex,
                                   char *location_url, size_t url_len,
                                   char *subject, size_t subj_len,
                                   char *from, size_t from_len)
{
    unsigned char buf[4096];
    size_t blen = 0, off = 0;
    int got_type = 0, got_location = 0;

    if (!pdu_hex || !location_url || !url_len)
        return -1;
    location_url[0] = 0;
    if (subject && subj_len)
        subject[0] = 0;
    if (from && from_len)
        from[0] = 0;
    while (pdu_hex[0] && pdu_hex[1] && blen < sizeof(buf)) {
        buf[blen++] = (unsigned char)((mms_hexval_public((unsigned char)pdu_hex[0]) << 4) |
                                      mms_hexval_public((unsigned char)pdu_hex[1]));
        pdu_hex += 2;
    }
    while (off < blen) {
        unsigned char id = buf[off++];

        switch (id) {
        case HDR_MESSAGE_TYPE:
            if (off >= blen || buf[off++] != MMS_MT_NOTIFICATION_IND)
                return -1;
            got_type = 1;
            break;
        case HDR_TRANSACTION_ID:
        case HDR_MESSAGE_ID:
        case HDR_RETRIEVE_TEXT:
            if (pdu_text_string(buf, blen, &off, NULL, 0) < 0)
                return -1;
            break;
        case HDR_MMS_VERSION:
        case HDR_PRIORITY:
        case HDR_MESSAGE_CLASS:
        case HDR_DELIVERY_REPORT:
        case HDR_READ_REPORT:
        case HDR_SENDER_VISIBILITY:
        case HDR_STORE:
        case HDR_MM_STATE:
            if (off >= blen)
                return -1;
            off++;
            break;
        case HDR_FROM: {
            size_t vlen, vend;

            if (pdu_value_length(buf, blen, &off, &vlen) < 0)
                return -1;
            vend = off + vlen;
            if (vend > blen)
                return -1;
            if (off < vend && buf[off++] == FROM_ADDRESS_PRESENT_TOKEN)
                pdu_encoded_string(buf, vend, &off, from, from_len);
            off = vend;
            break;
        }
        case HDR_SUBJECT:
            if (pdu_encoded_string(buf, blen, &off, subject, subj_len) < 0)
                return -1;
            break;
        case HDR_CONTENT_LOCATION:
            if (pdu_text_string(buf, blen, &off, location_url, url_len) < 0)
                return -1;
            got_location = 1;
            break;
        case HDR_MESSAGE_SIZE: {
            size_t l;

            if (off >= blen)
                return -1;
            l = buf[off++];
            off += l;
            if (off > blen)
                return -1;
            break;
        }
        case HDR_EXPIRY:
        case HDR_DELIVERY_TIME: {
            size_t vlen;

            if (pdu_value_length(buf, blen, &off, &vlen) < 0)
                return -1;
            off += vlen;
            if (off > blen)
                return -1;
            break;
        }
        case HDR_CONTENT_TYPE:
            if (pdu_parse_content_type(buf, blen, &off, NULL, 0) < 0)
                return -1;
            break;
        default:
            return -1;
        }
    }
    return (got_type && got_location) ? 0 : -1;
}

int modemd_mms_decode_retrieve_pdu(const unsigned char *b, size_t n,
                                   char *text_out, size_t text_len,
                                   unsigned char *att_out, size_t *att_len,
                                   char *att_mime, size_t mime_len)
{
    size_t off = 0, count, i, att_cap;
    int got_type = 0;

    if (!b || !n || !text_out || !text_len || !att_len)
        return -1;
    att_cap = *att_len;
    text_out[0] = 0;
    *att_len = 0;
    if (att_mime && mime_len)
        att_mime[0] = 0;

    while (off < n) {
        unsigned char id = b[off++];

        switch (id) {
        case HDR_MESSAGE_TYPE:
            if (off >= n || b[off++] != MMS_MT_RETRIEVE_CONF)
                return -1;
            got_type = 1;
            break;
        case HDR_TRANSACTION_ID:
        case HDR_MESSAGE_ID:
        case HDR_CONTENT_LOCATION:
            if (pdu_text_string(b, n, &off, NULL, 0) < 0)
                return -1;
            break;
        case HDR_MMS_VERSION:
        case HDR_PRIORITY:
        case HDR_MESSAGE_CLASS:
        case HDR_DELIVERY_REPORT:
        case HDR_READ_REPORT:
        case HDR_SENDER_VISIBILITY:
            if (off >= n)
                return -1;
            off++;
            break;
        case HDR_DATE: {
            size_t l;

            if (off >= n)
                return -1;
            l = b[off++];
            off += l;
            if (off > n)
                return -1;
            break;
        }
        case HDR_EXPIRY:
        case HDR_DELIVERY_TIME: {
            size_t vlen;

            if (pdu_value_length(b, n, &off, &vlen) < 0)
                return -1;
            off += vlen;
            if (off > n)
                return -1;
            break;
        }
        case HDR_FROM: {
            size_t vlen, vend;

            if (pdu_value_length(b, n, &off, &vlen) < 0)
                return -1;
            vend = off + vlen;
            if (vend > n)
                return -1;
            if (off < vend && b[off++] == FROM_ADDRESS_PRESENT_TOKEN)
                pdu_encoded_string(b, vend, &off, NULL, 0);
            off = vend;
            break;
        }
        case HDR_TO:
        case HDR_CC:
        case HDR_BCC:
        case HDR_SUBJECT:
            if (pdu_encoded_string(b, n, &off, NULL, 0) < 0)
                return -1;
            break;
        case HDR_RETRIEVE_TEXT:
        case HDR_RESPONSE_TEXT:
            if (pdu_encoded_string(b, n, &off, NULL, 0) < 0)
                return -1;
            break;
        case HDR_CONTENT_TYPE:
            if (pdu_parse_content_type(b, n, &off, NULL, 0) < 0)
                return -1;
            goto body;
        default:
            return -1;
        }
    }
    return -1;

body:
    if (!got_type)
        return -1;
    count = pdu_uintvar(b, n, &off);
    size_t text_used = 0;

    for (i = 0; i < count && off < n; i++) {
        size_t hlen = pdu_uintvar(b, n, &off);
        size_t dlen = pdu_uintvar(b, n, &off);
        size_t hend = off + hlen;
        size_t dend = hend + dlen;
        char mime[128] = { };

        if (dend > n || hend > n)
            break;
        if (pdu_parse_content_type(b, hend, &off, mime, sizeof(mime)) < 0)
            break;
        while (off < hend) {
            unsigned char id = b[off++];

            if (id == 0xC0 || id == 0x8E || id == 0xAE || id == 0xC5) {
                pdu_text_string(b, hend, &off, NULL, 0);
            } else {
                off = hend;
                break;
            }
        }
        off = hend;
        if (!strncmp(mime, "text/", 5)) {
            size_t cp = dlen;

            if (text_used + cp >= text_len)
                cp = text_len - 1 - text_used;
            if (cp > 0) {
                memcpy(text_out + text_used, b + off, cp);
                text_used += cp;
                text_out[text_used] = 0;
            }
        } else if (dlen > 0 && *att_len == 0 && att_out &&
                   strncmp(mime, "application/smil", 16) != 0 &&
                   strncmp(mime, "application/vnd.wap.smil", 24) != 0) {
            size_t cp = dlen;

            if (cp > att_cap)
                cp = att_cap;
            memcpy(att_out, b + off, cp);
            *att_len = cp;
            if (att_mime && mime_len)
                snprintf(att_mime, mime_len, "%s", mime[0] ? mime : "application/octet-stream");
        }
        off = dend;
    }
    return 0;
}
