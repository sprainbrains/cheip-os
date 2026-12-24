// SPDX-License-Identifier: GPL-2.0-only
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "modemd.h"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

int main(int argc, char **argv)
{
	struct modemd m;
	const char *sock_path = MODEMD_SOCKET_DEFAULT;
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--socket") && i + 1 < argc)
			sock_path = argv[++i];
		else if (!strcmp(argv[i], "--help")) {
			fprintf(stderr, "usage: %s [--socket PATH]\n", argv[0]);
			return 0;
		}
	}
	modemd_init(&m);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	fprintf(stderr, "fplus-t800-modemd: at=%s socket=%s\n",
		m.at_ok ? "ok" : "unavailable", sock_path);
	return modemd_server_run(&m, sock_path) < 0 ? 1 : 0;
}
