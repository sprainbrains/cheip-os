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
#define CT_TEXT_PLAIN		0x0A
#define CT_IMAGE_JPEG		0x1C
#define CT_IMAGE_GIF		0x1F
#define CT_IMAGE_PNG		0x22
#define CT_APPLICATION_OCTET_STREAM 0x2E
#define CT_APPLICATION_VND_WAP_MULTIPART_RELATED 0xB0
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

int modemd_mms_encode_submit(const char *to, const char *text,
                             const unsigned char *attachment, size_t att_len,
                             const char *mmsc,
                             const char *mmssubject,
                             char *out_pdu, size_t out_len)
{
    (void)mmsc;
    unsigned char *buf;
    size_t pos = 0;
    unsigned char tid_buf[16];
    size_t tid_len;
    unsigned long now = (unsigned long)time(NULL);
    size_t text_str_len, to_str_len, subj_str_len, cap;

    if (!to || !text || !out_pdu || !out_len)
        return -1;
    out_pdu[0] = 0;
    text_str_len = strlen(text);
    to_str_len = strlen(to);
    subj_str_len = mmssubject ? strlen(mmssubject) : 0;
    /* Bounded encoder: attachment may be up to the daemon's MMS limit. */
    cap = att_len + text_str_len + to_str_len + subj_str_len + 4096;
    if (cap < att_len)
        return -1;
    buf = malloc(cap);
    if (!buf)
        return -1;

    /* --- MMS header part --- */

    /* X-Mms-Message-Type: m-send-req */
    buf[pos++] = HDR_MESSAGE_TYPE;
    buf[pos++] = MMS_MT_SEND_REQ;

    /* X-Mms-Transaction-ID */
    {
        unsigned int r = (unsigned int)(now & 0xffff) ^ 0x1234;
        
        snprintf((char*)tid_buf, sizeof(tid_buf), "M%08X", r);
        tid_len = strlen((char*)tid_buf);
        buf[pos++] = HDR_TRANSACTION_ID;
        buf[pos++] = (unsigned char)tid_len;
        memcpy(buf + pos, tid_buf, tid_len);
        pos += tid_len;
    }

    /* X-Mms-MMS-Version: 1.2 */
    buf[pos++] = HDR_MMS_VERSION;
    buf[pos++] = MMS_VERSION_1_2;

    /* Date: absolute token (0x00) + long integer */
    buf[pos++] = HDR_DATE;
    {
        unsigned char ts[7], i, n = 0;
        unsigned long v = now;
        
        /* Write long integer: big-endian, trimmed to bytes */
        for (i = 0; i < 7; i++)
            ts[i] = (unsigned char)((v >> ((6 - i) * 8)) & 0xff);
        /* Skip leading zero bytes */
        for (n = 0; n < 6 && ts[n] == 0; n++);
        buf[pos++] = 7 - n;
        while (n < 7)
            buf[pos++] = ts[n++];
    }

    /* From: insert-address-token (inserted by MMSC) */
    buf[pos++] = HDR_FROM;
    buf[pos++] = FROM_INSERT_ADDRESS_TOKEN;

    /* To (optional but MMS requires at least one recipient) */
    {
        size_t to_len = to_str_len;

        if (pos + to_len + 16 > cap)
            goto fail;
        buf[pos++] = HDR_TO;
        length_value(buf, &pos, to_len + 1); /* length includes char-set byte? 
                                                 No — EncodedStringValue: 
                                                 length = string length, 
                                                 charset is implicit UTF-8.
                                                 Actually the MMS spec encodes
                                                 length as: byte count of entire
                                                 value field including charset. */
        buf[pos++] = 0x00; /* charset = 0x00 (ASCII/UTF-8) — 0x00 is text/...? 
                              Actually it's 0x00 for no encoding, which means
                              the text is UTF-8. */
        memcpy(buf + pos, to, to_len);
        pos += to_len;
    }

    /* X-Mms-Delivery-Report: no */
    buf[pos++] = HDR_DELIVERY_REPORT;
    buf[pos++] = 0x81; /* No */

    /* X-Mms-Message-Class: personal */
    buf[pos++] = HDR_MESSAGE_CLASS;
    buf[pos++] = MCLASS_PERSONAL;

    /* X-Mms-Subject (if non-empty) */
    if (mmssubject && *mmssubject) {
        size_t slen = subj_str_len;

        if (pos + slen + 16 > cap)
            goto fail;
        buf[pos++] = HDR_SUBJECT;
        length_value(buf, &pos, slen + 1);
        buf[pos++] = 0x00; /* ASCII/UTF-8 charset */
        memcpy(buf + pos, mmssubject, slen);
        pos += slen;
    }

    /* X-Mms-Priority: normal */
    buf[pos++] = HDR_PRIORITY;
    buf[pos++] = 0x81; /* Normal (0x80 low, 0x81 normal, 0x82 high) */

    /* Content-Type: application/vnd.wap.multipart.related */
    {
        buf[pos++] = HDR_CONTENT_TYPE;
        buf[pos++] = CT_APPLICATION_VND_WAP_MULTIPART_RELATED;
        /* No 'start' parameter attached — older MMSCs interpret the first
         * part as the start automatically in related multi-part. */
    }

    /* --- Multipart body --- */
    /* WSP multipart format: for each part:
     *   2 bytes data_length (big-endian)
     *   2 bytes header_length (big-endian)
     *   header_length bytes of part headers (WSP content-type etc.)
     *   data_length - header_length bytes of part data
     */

    /* Part 1: text/plain */
    {
        size_t hdr_start, part_start = pos;
        size_t text_len = text_str_len;

        if (pos + text_len + 16 > cap)
            goto fail;
        /* Skip data_length and header_length for now */
        pos += 4;
        hdr_start = pos;
        
        /* Part header: Content-Type application/vnd.wap.multipart.related parts
         * use well-known content type short int (0x00???) 
         * Actually part content-type is: 0x00, then short-integer (0x0A for text/plain).
         * From PduComposer.java: for each part, write its content-type as:
         *   0x00 <content-type-value>
         * The 0x00 is the 'well-known content type' prefix.
         * Then optional charset parameter: 0x01 0x6C = charset=UTF-8 */
        buf[pos++] = 0x00; /* well-known content type prefix */
        buf[pos++] = CT_TEXT_PLAIN; /* text/plain */
        buf[pos++] = 0x01; /* parameter: charset */
        buf[pos++] = 0x6C; /* UTF-8 (from CharacterSets.java) */
        
        size_t hdr_len = pos - hdr_start;
        
        /* Part data: the text */
        memcpy(buf + pos, text, text_len);
        pos += text_len;
        
        /* Go back and fill data_length and header_length */
        size_t total_part_len = pos - part_start;
        buf[part_start + 0] = (unsigned char)((total_part_len >> 8) & 0xff);
        buf[part_start + 1] = (unsigned char)(total_part_len & 0xff);
        buf[part_start + 2] = (unsigned char)((hdr_len >> 8) & 0xff);
        buf[part_start + 3] = (unsigned char)(hdr_len & 0xff);
    }

    /* Part 2: optional attachment */
    if (attachment && att_len > 0) {
        size_t part_start = pos;
        size_t hdr_start;
        int ct_short = CT_APPLICATION_OCTET_STREAM;

        if (pos + att_len + 16 > cap)
            goto fail;
        
        /* Determine content-type from magic bytes */
        if (att_len >= 3 && attachment[0] == 0xFF && attachment[1] == 0xD8)
            ct_short = CT_IMAGE_JPEG;
        else if (att_len >= 8 && attachment[0] == 0x89 && attachment[1] == 0x50 &&
                 attachment[2] == 0x4E && attachment[3] == 0x47)
            ct_short = CT_IMAGE_PNG;
        else if (att_len >= 3 && attachment[0] == 'G' && attachment[1] == 'I' && attachment[2] == 'F')
            ct_short = CT_IMAGE_GIF;
        
        pos += 4; /* skip length fields */
        hdr_start = pos;
        buf[pos++] = 0x00; /* well-known content-type */
        buf[pos++] = (unsigned char)ct_short;
        size_t hdr_len = pos - hdr_start;
        
        /* Part data */
        memcpy(buf + pos, attachment, att_len);
        pos += att_len;
        
        size_t total_part_len = pos - part_start;
        buf[part_start + 0] = (unsigned char)((total_part_len >> 8) & 0xff);
        buf[part_start + 1] = (unsigned char)(total_part_len & 0xff);
        buf[part_start + 2] = (unsigned char)((hdr_len >> 8) & 0xff);
        buf[part_start + 3] = (unsigned char)(hdr_len & 0xff);
    }

    if (pos * 2 + 1 > out_len)
        goto fail;
    /* Convert to hex for AT+CMGS-coded PDU send (though actual MMS
     * goes via HTTP, not SMS; but keep the hex for uniformity with
     * the SMS codec interface; the transport layer may need binary. */
    {
        static const char hex[] = "0123456789ABCDEF";
        size_t i;

        for (i = 0; i < pos; i++) {
            out_pdu[i * 2] = hex[buf[i] >> 4];
            out_pdu[i * 2 + 1] = hex[buf[i] & 0x0f];
        }
        out_pdu[i * 2] = 0;
    }
    free(buf);
    return 0;

fail:
    free(buf);
    out_pdu[0] = 0;
    return -1;
}

/* ---------- decode ---------- */

int modemd_mms_decode_notification(const char *pdu_hex,
                                   char *location_url, size_t url_len,
                                   char *subject, size_t subj_len)
{
    unsigned char buf[2048];
    size_t blen = 0, off = 0;
    int got_location = 0, got_subject = 0;
    int got_type = 0;

    if (!pdu_hex || !location_url || !url_len)
        return -1;
    location_url[0] = 0;
    if (subject && subj_len)
        subject[0] = 0;

    /* Decode hex to binary */
    while (pdu_hex[0] && pdu_hex[1] && blen < sizeof(buf)) {
        int a = (unsigned char)pdu_hex[0];
        int b = (unsigned char)pdu_hex[1];
        
        buf[blen++] = (unsigned char)((mms_hexval_public(a) << 4) | mms_hexval_public(b));
        pdu_hex += 2;
    }
    if (blen < 4)
        return -1;

    /* Parse headers: each header is <id-byte> <value...> */
    while (off < blen) {
        unsigned char id = buf[off++];
        size_t remaining = blen - off;
        
        if (id == HDR_MESSAGE_TYPE) {
            unsigned char mt = buf[off++];
            if (mt != MMS_MT_NOTIFICATION_IND)
                return -1;
            got_type = 1;
        } else if (id == HDR_CONTENT_LOCATION) {
            /* TextString: length byte + chars */
            if (remaining < 1) return -1;
            size_t slen = buf[off++];
            if (slen > remaining - 1) return -1;
            if (slen >= url_len) slen = url_len - 1;
            memcpy(location_url, buf + off, slen);
            location_url[slen] = 0;
            off += slen;
            got_location = 1;
        } else if (id == HDR_SUBJECT) {
            /* EncodedStringValue: length + 1 byte charset + text */
            if (remaining < 1) return -1;
            size_t slen = buf[off++];
            if (slen > remaining) return -1;
            /* Skip charset byte */
            if (slen < 1) return -1;
            size_t txt_len = slen - 1;
            if (txt_len >= subj_len) txt_len = subj_len - 1;
            memcpy(subject, buf + off + 1, txt_len);
            subject[txt_len] = 0;
            off += slen;
            got_subject = 1;
        } else if (id == HDR_TRANSACTION_ID ||
                   id == HDR_MESSAGE_ID ||
                   id == HDR_RESPONSE_TEXT ||
                   id == HDR_RETRIEVE_TEXT ||
                   id == HDR_STATUS_TEXT ||
                   id == HDR_STORE_STATUS_TEXT) {
            /* TextString */
            if (remaining < 1) return -1;
            size_t slen = buf[off++];
            if (slen > remaining - 1) return -1;
            off += slen;
        } else if (id == HDR_FROM) {
            /* EncodedStringValue or insert-address-token */
            if (remaining < 1) return -1;
            if (buf[off] == FROM_INSERT_ADDRESS_TOKEN)
                off++;
            else {
                size_t slen = buf[off++];
                if (slen > remaining - 1) return -1;
                off += slen; /* skip the from string */
            }
        } else if (id == HDR_MESSAGE_SIZE || id == HDR_EXPIRY ||
                   id == HDR_DELIVERY_TIME || id == HDR_REPLY_CHARGING_SIZE ||
                   id == HDR_TOTALS || id == HDR_MBOX_TOTALS ||
                   id == HDR_QUOTAS || id == HDR_MBOX_QUOTAS ||
                   id == HDR_MESSAGE_COUNT || id == HDR_START ||
                   id == HDR_LIMIT || id == HDR_REPLY_CHARGING_DEADLINE ||
                   id == HDR_REPLY_CHARGING_ID) {
            /* Long-integer or encoded-string-value; skip length-prefixed */
            if (remaining < 1) return -1;
            if (id == HDR_START || id == HDR_REPLY_CHARGING_ID ||
                id == HDR_REPLY_CHARGING_DEADLINE) {
                /* These are EncodedStringValues: length byte first */
                size_t slen = buf[off++];
                if (slen > remaining - 1) return -1;
                off += slen;
            } else {
                /* Long-integer: first byte is length (1-7) */
                size_t ilen = buf[off++];
                if (ilen > remaining - 1) ilen = remaining - 1;
                off += ilen;
            }
        } else if (id == HDR_DELIVERY_REPORT || id == HDR_READ_REPORT ||
                   id == HDR_REPORT_ALLOWED || id == HDR_SENDER_VISIBILITY ||
                   id == HDR_STORE || id == HDR_RECOMMENDED_RETRIEVAL_MODE ||
                   id == HDR_ADAPTATION_ALLOWED ||
                   id == HDR_CONTENT_CLASS || id == HDR_PRIORITY ||
                   id == HDR_READ_STATUS || id == HDR_STATUS ||
                   id == HDR_RESPONSE_STATUS || id == HDR_RETRIEVE_STATUS ||
                   id == HDR_STORE_STATUS || id == HDR_CANCEL_STATUS ||
                   id == HDR_REPLY_CHARGING ||
                   id == HDR_DRM_CONTENT || id == HDR_DISTRIBUTION_INDICATOR ||
                   id == HDR_RECOMMENDED_RETRIEVAL_MODE_TEXT ||
                   id == HDR_MM_STATE ||
                   id == HDR_MMS_VERSION) {
            /* Octet: 1 byte value */
            if (remaining < 1) return -1;
            off++;
        } else if (id == HDR_TO || id == HDR_CC || id == HDR_BCC) {
            /* EncodedStringValues list */
            continue; /* skip for now */
        } else if (id == HDR_CONTENT_TYPE) {
            /* Content type value follows; skip remaining body */
            break;
        } else {
            /* Unknown header: try to skip by checking the type */
            break;
        }
    }
    return (got_type && got_location) ? 0 : -1;
}

int modemd_mms_decode_retrieve_pdu(const unsigned char *pdu, size_t pdu_len,
                                   char *text_out, size_t text_len,
                                   unsigned char *att_out, size_t *att_len,
                                   char *att_mime, size_t mime_len)
{
    size_t off = 0;
    int got_type = 0;
    int is_multipart = 0;
    size_t body_start = 0;

    if (!pdu || !pdu_len || !text_out || !text_len)
        return -1;
    text_out[0] = 0;
    if (att_out && att_len) *att_len = 0;
    if (att_mime && mime_len) att_mime[0] = 0;

    /* Parse headers until we hit Content-Type */
    while (off < pdu_len) {
        unsigned char id = pdu[off++];
        
        if (off >= pdu_len) return -1;
        
        if (id == HDR_MESSAGE_TYPE) {
            if (pdu[off++] != MMS_MT_RETRIEVE_CONF)
                return -1;
            got_type = 1;
        } else if (id == HDR_CONTENT_TYPE) {
            unsigned char ct = pdu[off++];
            
            if (ct == CT_APPLICATION_VND_WAP_MULTIPART_RELATED ||
                ct == CT_APPLICATION_VND_WAP_MULTIPART_MIXED ||
                ct == CT_APPLICATION_VND_WAP_MULTIPART_ALTERNATIVE)
                is_multipart = 1;
            body_start = off;
            break;
        } else if (id == HDR_TRANSACTION_ID || id == HDR_MESSAGE_ID ||
                   id == HDR_RESPONSE_TEXT || id == HDR_RETRIEVE_TEXT ||
                   id == HDR_STATUS_TEXT || id == HDR_STORE_STATUS_TEXT ||
                   id == HDR_CONTENT_LOCATION ||
                   id == HDR_SUBJECT || id == HDR_FROM ||
                   id == HDR_PREVIOUSLY_SENT_BY) {
            /* Skip TextString or EncodedStringValue */
            if (off >= pdu_len) return -1;
            size_t slen = pdu[off++];
            if (slen > pdu_len - off) return -1;
            off += slen;
        } else if (id == HDR_TO || id == HDR_CC || id == HDR_BCC) {
            /* Skip EncodedStringValues list (won't do full parsing) */
            break;
        } else if (id == HDR_DATE || id == HDR_DELIVERY_TIME ||
                   id == HDR_EXPIRY || id == HDR_REPLY_CHARGING_DEADLINE ||
                   id == HDR_PREVIOUSLY_SENT_DATE ||
                   id == HDR_MESSAGE_SIZE || id == HDR_REPLY_CHARGING_SIZE ||
                   id == HDR_TOTALS || id == HDR_MBOX_TOTALS ||
                   id == HDR_MESSAGE_COUNT) {
            /* Long-integer: length byte + value */
            if (off >= pdu_len) return -1;
            size_t ilen = pdu[off++];
            if (ilen > pdu_len - off) return -1;
            off += ilen;
        } else if (id == HDR_DELIVERY_REPORT || id == HDR_READ_REPORT ||
                   id == HDR_REPORT_ALLOWED || id == HDR_SENDER_VISIBILITY ||
                   id == HDR_STORE || id == HDR_RECOMMENDED_RETRIEVAL_MODE ||
                   id == HDR_ADAPTATION_ALLOWED ||
                   id == HDR_CONTENT_CLASS || id == HDR_PRIORITY ||
                   id == HDR_READ_STATUS || id == HDR_STATUS ||
                   id == HDR_RESPONSE_STATUS || id == HDR_RETRIEVE_STATUS ||
                   id == HDR_STORE_STATUS || id == HDR_CANCEL_STATUS ||
                   id == HDR_REPLY_CHARGING ||
                   id == HDR_DRM_CONTENT || id == HDR_DISTRIBUTION_INDICATOR ||
                   id == HDR_MM_STATE ||
                   id == HDR_RECOMMENDED_RETRIEVAL_MODE_TEXT ||
                   id == HDR_MM_FLAGS) {
            off++;
        } else if (id == HDR_ADDITIONAL_HEADERS ||
                   id == HDR_ELEMENT_DESCRIPTOR ||
                   id == HDR_ATTRIBUTES || id == HDR_CONTENT ||
                   id == HDR_STORED) {
            /* variable length; skip for now */
            break;
        } else {
            break;
        }
    }
    
    if (!got_type)
        return -1;
    
    if (!is_multipart) {
        /* Single part: body is directly at body_start */
        /* For now, copy as text */
        size_t remaining = pdu_len - body_start;
        if (remaining >= text_len) remaining = text_len - 1;
        memcpy(text_out, pdu + body_start, remaining);
        text_out[remaining] = 0;
        return 0;
    }
    
    /* Parse WSP multipart body.
     * Format: each part = {u16be total_len, u16be hdr_len, [headers], [data]}.
     * total_len includes the 4 header-bytes + hdr_len + data.
     * So: data = total_len - 4 - hdr_len.
     */
    off = body_start;
    
    while (off + 4 <= pdu_len) {
        unsigned int total_len = ((unsigned int)pdu[off] << 8) | pdu[off + 1];
        unsigned int hdr_len = ((unsigned int)pdu[off + 2] << 8) | pdu[off + 3];
        
        if (off + (size_t)total_len > pdu_len)
            return -1;
        
        off += 4;
        
        /* Scan part headers for a well-known content-type */
        int ct_short = -1;
        unsigned int hdr_off = 0;
        
        while (hdr_off < hdr_len && off + hdr_off < pdu_len) {
            unsigned char b = pdu[off + hdr_off];
            
            if (b == 0x00) {
                /* Well-known content type code follows */
                if (hdr_off + 1 < hdr_len) {
                    ct_short = pdu[off + hdr_off + 1];
                    hdr_off += 2;
                    continue;
                }
            } else if (b >= 0x60 && b <= 0x7F) {
                ct_short = b - 0x60;
                hdr_off += 2;
                continue;
            } else if (b == 0x01 || b == 0x03) {
                /* charset or content-length parameter */
                hdr_off++;
                if (hdr_off < hdr_len) hdr_off++;
            } else if (b >= 0x80) {
                hdr_off += 2;
            } else {
                hdr_off++;
            }
            break;
        }
        
        /* Skip remaining headers */
        off += hdr_len;
        
        /* Calculate data bytes: total_len includes the 8 header size fields */
        unsigned int part_data = total_len - 4 - hdr_len;
        if (off + part_data > pdu_len) part_data = (unsigned int)(pdu_len - off);
        
        /* Copy text or attachment */
        if (ct_short == CT_TEXT_PLAIN && text_out && text_len && part_data > 0) {
            unsigned int cp = part_data;
            if (cp >= (unsigned int)text_len) cp = (unsigned int)text_len - 1;
            memcpy(text_out, pdu + off, cp);
            text_out[cp] = 0;
        } else if ((ct_short == CT_IMAGE_JPEG || ct_short == CT_IMAGE_GIF ||
                    ct_short == CT_IMAGE_PNG) && att_out && att_len && part_data > 0) {
            unsigned int cp = part_data;
            if (*att_len < cp) cp = (unsigned int)*att_len;
            memcpy(att_out, pdu + off, cp);
            *att_len = cp;
            if (att_mime && mime_len) {
                const char *m = CT_STR(ct_short);
                snprintf(att_mime, mime_len, "%s", m);
            }
        }
        
        off += part_data;
    }
    
    return 0;
}