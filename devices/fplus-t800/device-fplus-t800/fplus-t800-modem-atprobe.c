#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <termios.h>
#include <sys/select.h>

int main(int argc, char **argv)
{
    const char *dev = argc > 1 ? argv[1] : "/dev/ttyC0";
    static char cmdbuf[256];
    const char *arg = argc > 2 ? argv[2] : "AT";
    snprintf(cmdbuf, sizeof(cmdbuf), "%s", arg);
    size_t cl = strlen(cmdbuf);
    if (cl == 0 || cmdbuf[cl-1] != '\r') { if (cl < sizeof(cmdbuf)-2) { cmdbuf[cl++] = '\r'; cmdbuf[cl] = 0; } }
    const char *cmd = cmdbuf;
    int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) { perror(dev); return 2; }
    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        cfsetispeed(&tio, B115200);
        cfsetospeed(&tio, B115200);
        tio.c_cflag |= CLOCAL | CREAD;
        tcsetattr(fd, TCSANOW, &tio);
    } else {
        fprintf(stderr, "tcgetattr: %s\n", strerror(errno));
    }
    ssize_t w = write(fd, cmd, strlen(cmd));
    if (w < 0) fprintf(stderr, "write: %s\n", strerror(errno));
    fflush(stdout);
    char buf[4096];
    int total = 0;
    for (int i = 0; i < 12; i++) {
        fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
        struct timeval tv = { 1, 0 };
        int r = select(fd + 1, &rf, NULL, NULL, &tv);
        if (r <= 0) continue;
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        if (n <= 0) continue;
        buf[n] = 0;
        fputs(buf, stdout);
        total += n;
        if (strstr(buf, "OK") || strstr(buf, "ERROR")) break;
    }
    close(fd);
    return total ? 0 : 1;
}
