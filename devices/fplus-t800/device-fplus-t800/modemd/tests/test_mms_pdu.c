#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../modemd.h"

/* Correct NotificationInd PDU:
 *   MessageType=0x82, TID="notif1", MMSVer=1.2, From=insert-address-token,
 *   Content-Location="http://mmsc.beeline.ru/mms/1" (28 chars),
 *   Content-Type=multipart/related */
static const char *notif_hex =
    "8C8298066E6F746966318D928981831C687474703A2F2F"
    "6D6D73632E6265656C696E652E72752F6D6D732F3184B0";

static unsigned char known_retrieve[] = {
    0x8C, 0x84,  /* message-type = retrieve-conf */
    0x98, 0x07, 'R', 'E', 'T', '0', '0', '0', '1', /* transaction-id */
    0x8D, 0x92,  /* mms-version = 1.2 */
    0x84, 0xB0,  /* content-type = multipart/related */
    /* multipart part 1: text/plain "world" */
    0x00, 0x10,  /* total part length = 16 */
    0x00, 0x04,  /* header length = 4 */
    0x00, 0x0A,  /* content-type: text/plain */
    0x01, 0x6C,  /* charset: UTF-8 */
    'w', 'o', 'r', 'l', 'd', 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

int main(void)
{
    char pdu[2048];
    char url[512], subj[512];
    char text[512];
    unsigned char att[65536];
    size_t att_len;
    char mime[128];

    printf("=== MMS PDU Codec Tests ===\n");

    /* Test 1: Encode minimal send-req (no attachment, no subject) */
    memset(pdu, 0, sizeof(pdu));
    assert(modemd_mms_encode_submit("+79001234567", "hello", NULL, 0,
                                    "http://mms", NULL, pdu, sizeof(pdu)) == 0);
    assert(strlen(pdu) > 20);
    printf("PASS 1: encode send-req, PDU %zu bytes\n", strlen(pdu) / 2);
    
    /* Check message type byte at pos 1 after HDR_MESSAGE_TYPE */
    {
        char mt_hex[3] = { pdu[2], pdu[3], 0 };
        assert(strcmp(mt_hex, "80") == 0);
        printf("PASS 2: message type = SendReq\n");
    }
    
    /* Check content-type multipart marker B0 */
    {
        const char *ct = strstr(pdu, "B0");
        assert(ct != NULL);
        printf("PASS 3: content-type = multipart/related\n");
    }

    /* Test 2: Encode send-req with subject */
    memset(pdu, 0, sizeof(pdu));
    assert(modemd_mms_encode_submit("+79001234567", "hello", NULL, 0,
                                    "http://mms", "Hello", pdu, sizeof(pdu)) == 0);
    printf("PASS 4: encode send-req with subject, PDU %zu bytes\n", strlen(pdu) / 2);

    /* Test 3: Encode with small attachment */
    {
        unsigned char jpeg[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00 };
        memset(pdu, 0, sizeof(pdu));
        assert(modemd_mms_encode_submit("+79001234567", "photo", jpeg, sizeof(jpeg),
                                        "http://mms", NULL, pdu, sizeof(pdu)) == 0);
        printf("PASS 5: encode send-req with JPEG attachment, PDU %zu bytes\n", strlen(pdu) / 2);
    }

    /* Test 4: Decode NotificationInd */
    memset(url, 0, sizeof(url));
    memset(subj, 0, sizeof(subj));
    {
        int rc = modemd_mms_decode_notification(notif_hex, url, sizeof(url),
                                                subj, sizeof(subj));
        fprintf(stderr, "DEBUG: rc=%d url='%s' subj='%s'\n", rc, url, subj);
        assert(rc == 0);
    }
    printf("PASS 6: decode notification URL='%s' subj='%s'\n", url, subj);
    assert(strstr(url, "http://") != NULL);
    assert(strstr(url, "mmsc.beeline.ru") != NULL);

    /* Test 5: Decode RetrieveConf */
    memset(text, 0, sizeof(text));
    att_len = sizeof(att);
    memset(att, 0, att_len);
    memset(mime, 0, sizeof(mime));
    fprintf(stderr, "DEBUG retrieve: known_retrieve[0..4]=%02x%02x%02x%02x%02x...\n",
            known_retrieve[0],known_retrieve[1],known_retrieve[2],known_retrieve[3],known_retrieve[4]);
    {
        int rc = modemd_mms_decode_retrieve_pdu(known_retrieve, sizeof(known_retrieve),
                                                text, sizeof(text),
                                                att, &att_len, mime, sizeof(mime));
        fprintf(stderr, "DEBUG retrieve: rc=%d text='%s' att_len=%zu mime='%s'\n", rc, text, att_len, mime);
        if (rc != 0) fprintf(stderr, "DEBUG retrieve FAILED\n");
        assert(rc == 0);
    }

    /* Test 6: Reject invalid message types (SendReq is not Notification) */
    {
        char send_pdu[2048];
        memset(send_pdu, 0, sizeof(send_pdu));
        assert(modemd_mms_encode_submit("+79001234567", "hello", NULL, 0,
                                        "http://mms", NULL, send_pdu, sizeof(send_pdu)) == 0);
        assert(modemd_mms_decode_notification(send_pdu, url, sizeof(url),
                                              subj, sizeof(subj)) < 0);
        printf("PASS 8: reject non-notification PDU\n");
    }

    puts("test_mms_pdu: OK");
    return 0;
}