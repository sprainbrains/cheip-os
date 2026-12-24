// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "modemd.h"

int main(int argc, char **argv)
{
	const char *sock = getenv("FPLUS_T800_MODEM_SOCKET");
	char line[MODEMD_LINE_MAX], resp[MODEMD_LINE_MAX];
	size_t off = 0;
	int fd, i, status = 0;
	struct sockaddr_un addr;

	if (!sock)
		sock = MODEMD_SOCKET_DEFAULT;
	if (argc < 2) {
		fprintf(stderr, "usage: %s <command> [args...]\n", argv[0]);
		return 2;
	}
	line[0] = 0;
	for (i = 1; i < argc; i++) {
		if (i > 1)
			strncat(line, " ", sizeof(line) - strlen(line) - 1);
		strncat(line, argv[i], sizeof(line) - strlen(line) - 1);
	}
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return 2;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("connect");
		close(fd);
		return 2;
	}
	if (write(fd, line, strlen(line)) != (ssize_t)strlen(line) ||
	    write(fd, "\n", 1) != 1) {
		perror("write");
		close(fd);
		return 2;
	}
	while (off + 1 < sizeof(resp)) {
		ssize_t n = read(fd, resp + off, sizeof(resp) - 1 - off);

		if (n <= 0)
			break;
		off += (size_t)n;
		resp[off] = 0;
		if (strstr(resp, "\n\n") || (off >= 1 && resp[0] == 'e' &&
					     strstr(resp, "\n"))) {
			if (strstr(resp, "\n\n"))
				break;
		}
	}
	close(fd);
	resp[off] = 0;
	fputs(resp, stdout);
	if (strncmp(resp, "ok\n", 3) != 0)
		status = 1;
	return status;
}
