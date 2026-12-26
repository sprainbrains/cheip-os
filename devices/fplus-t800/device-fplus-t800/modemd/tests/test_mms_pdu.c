#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../modemd.h"

/* Real NotificationInd received from Beeline MMSC in a WAP push SMS. */
static const char *notif_hex =
    "8C82984E31416B775752634163008D928918802B37393131303836383233312F"
    "545950453D504C4D4E008A808E019D88058103093A8083687474703A2F2F6D"
    "6D73632F6D2F31416B77575263416300";

/* Real RetrieveConf returned by Beeline MMSC for a text MMS. */
static const unsigned char retrieve_conf[] = {
    0x8c,0x84,0x98,0x4e,0x31,0x41,0x6b,0x77,0x71,0x35,0x36,0x44,0x39,0x00,
    0x8d,0x92,0x8b,0x31,0x41,0x6b,0x77,0x71,0x35,0x36,0x44,0x39,0x00,
    0x85,0x04,0x6b,0x2f,0x06,0xb1,
    0x89,0x18,0x80,0x2b,0x37,0x39,0x31,0x31,0x30,0x38,0x36,0x38,0x32,0x33,
    0x31,0x2f,0x54,0x59,0x50,0x45,0x3d,0x50,0x4c,0x4d,0x4e,0x00,
    0x97,0x2b,0x37,0x39,0x31,0x31,0x30,0x38,0x36,0x38,0x32,0x33,0x31,0x2f,
    0x54,0x59,0x50,0x45,0x3d,0x50,0x4c,0x4d,0x4e,0x00,
    0x8a,0x80,0x8f,0x81,0x84,0x16,0xb3,0x89,0x74,0x65,0x78,0x74,0x2f,0x70,
    0x6c,0x61,0x69,0x6e,0x00,0x8a,0x3c,0x74,0x65,0x78,0x74,0x30,0x3e,0x00,
    0x01,0x2c,0x0d,0x17,0x83,0x81,0xea,0x86,0x74,0x65,0x78,0x74,0x2e,0x74,
    0x78,0x74,0x00,0x85,0x74,0x65,0x78,0x74,0x2e,0x74,0x78,0x74,0x00,
    0xc0,0x22,0x3c,0x74,0x65,0x78,0x74,0x30,0x3e,0x00,
    0x8e,0x74,0x65,0x78,0x74,0x2e,0x74,0x78,0x74,0x00,
    'r','e','t','r','i','e','v','e','_','t','e','s','t'
};

int main(void)
{
    char pdu[2048], url[512], subj[512], from[64], text[512], mime[128];
    unsigned char att[65536];
    size_t att_len;
    int rc;

    puts("=== MMS PDU Codec Tests ===");
    memset(pdu, 0, sizeof(pdu));
    rc = modemd_mms_encode_submit("+79214260189", "hello", NULL, 0,
                                  "http://mms.beeline.ru", NULL, pdu, sizeof(pdu));
    assert(rc == 0 && strlen(pdu) > 40);
    assert(strstr(pdu, "B3") != NULL);
    puts("PASS 1: encode Send.req");

    memset(pdu, 0, sizeof(pdu));
    assert(modemd_mms_encode_submit("+79214260189", "hello", NULL, 0,
                                    "http://mms.beeline.ru", "Hello", pdu, sizeof(pdu)) == 0);
    assert(strstr(pdu, "970018") == NULL);
    puts("PASS 2: encode Send.req with subject");

    assert(modemd_mms_decode_notification(notif_hex, url, sizeof(url), subj, sizeof(subj), from, sizeof(from)) == 0);
    printf("Notification URL='%s' subject='%s' from='%s'\n", url, subj, from);
    assert(!strcmp(url, "http://mmsc/m/1AkwWRcAc"));
    assert(!strcmp(from, "+79110868231"));
    puts("PASS 3: decode NotificationInd");

    memset(text, 0, sizeof(text));
    memset(mime, 0, sizeof(mime));
    att_len = sizeof(att);
    assert(modemd_mms_decode_retrieve_pdu(retrieve_conf, sizeof(retrieve_conf),
                                          text, sizeof(text), att, &att_len, mime, sizeof(mime)) == 0);
    printf("Retrieve text='%s' att_len=%zu mime='%s'\n", text, att_len, mime);
    assert(!strcmp(text, "retrieve_test"));
    assert(att_len == 0);
    puts("PASS 4: decode RetrieveConf");

    assert(modemd_mms_decode_notification("8C80980841424300", url, sizeof(url), subj, sizeof(subj), from, sizeof(from)) < 0);
    puts("PASS 5: reject non-notification PDU");
    puts("test_mms_pdu: OK");
    return 0;
}
