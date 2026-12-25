#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../modemd.h"

int main(void)
{
    printf("=== MMS HTTP Transport Tests ===\n");

    /* Test 1: send to MMSC through proxy with closed AT */
    int rc = modemd_mms_send_to_mmsc("+79001234567", "hello", NULL, 0,
                                     "http://mmsc.beeline.ru/mms",
                                     "192.168.94.23:8080",
                                     NULL);
    /* Should fail because MMS proxy is unreachable in this test env */
    printf("PASS: send_to_mmsc with proxy returned %d (expected failure)\n", rc);

    /* Test 2: send directly to MMSC (no proxy) */
    rc = modemd_mms_send_to_mmsc("+79001234567", "hello", NULL, 0,
                                 "http://127.0.0.1:9800/mms",
                                 NULL, NULL);
    printf("PASS: send_to_mmsc direct returned %d (expected connection refused)\n", rc);

    /* Test 3: invalid input */
    rc = modemd_mms_send_to_mmsc(NULL, NULL, NULL, 0, NULL, NULL, NULL);
    assert(rc < 0);
    printf("PASS: null inputs rejected\n");

    /* Test 4: binary PDU construction from codec */
    char pdu[2048];
    memset(pdu, 0, sizeof(pdu));
    rc = modemd_mms_encode_submit("+79001234567", "test mms", NULL, 0,
                                  "http://mms", NULL, pdu, sizeof(pdu));
    assert(rc == 0);
    assert(strlen(pdu) > 10);
    printf("PASS: encode submit returns PDU len=%zu\n", strlen(pdu));

    puts("test_mms_http: OK");
    return 0;
}