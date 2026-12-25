CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
CPPFLAGS += -D_GNU_SOURCE -I.
LDFLAGS ?=
STATIC ?=

SRV_SRCS = modemd_server.c modemd_at.c modemd_sms.c modemd_call.c modemd_data.c modemd_ril.c modemd_mms.c modemd_mms_http.c
OBJS = $(SRV_SRCS:.c=.o)
BIN = fplus-t800-modemd fplus-t800-modem-ctl

all: $(BIN)

fplus-t800-modemd: $(OBJS) modemd_main.o
	$(CC) $(LDFLAGS) $(STATIC) -o $@ $^ $(LDLIBS)

fplus-t800-modem-ctl: modemd_ctl.o
	$(CC) $(LDFLAGS) $(STATIC) -o $@ $^ $(LDLIBS)

%.o: %.c modemd.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

test_protocol: tests/test_protocol.c modemd_server.c modemd.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/test_protocol.c modemd_server.c

test_at_parser: tests/test_at_parser.c modemd_at.c modemd.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/test_at_parser.c modemd_at.c

test_sms_pdu: tests/test_sms_pdu.c modemd_sms.c modemd.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/test_sms_pdu.c modemd_sms.c

test_call_state: tests/test_call_state.c modemd_call.c modemd.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/test_call_state.c modemd_call.c

test_data_plan: tests/test_data_plan.c modemd_data.c modemd.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/test_data_plan.c modemd_data.c

test_mms_pdu: tests/test_mms_pdu.c modemd_mms.c modemd.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/test_mms_pdu.c modemd_mms.c

test_mms_http: tests/test_mms_http.c modemd_mms.c modemd_mms_http.c modemd.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/test_mms_http.c modemd_mms.c modemd_mms_http.c

test: test_protocol test_at_parser test_sms_pdu test_call_state test_data_plan test_mms_pdu test_mms_http
	./test_protocol && ./test_at_parser && ./test_sms_pdu && ./test_call_state && ./test_data_plan && ./test_mms_pdu && ./test_mms_http

clean:
	rm -f $(OBJS) modemd_main.o modemd_ctl.o $(BIN) test_protocol test_at_parser test_sms_pdu test_call_state test_data_plan test_mms_pdu

.PHONY: all test clean
